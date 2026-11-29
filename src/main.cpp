// FermBot v1.1.2 — real physics TPS + macro engine
//
// Key design notes:
//  * GD 2.2 computes its own step count from the frame delta
//    (stepCount = max(1, round(delta * 240 / timewarp))), and every step always
//    advances exactly delta/stepCount seconds of game time.  That means you can
//    NOT get more than 240 physics steps per simulated second by touching the
//    delta — messing with `getModifiedDelta` only warps time and makes the game
//    run in slow motion.
//  * To get a *real* TPS we run the base update in a fixed-step loop:
//    each call advances 1/tps seconds of game time, which makes vanilla's own
//    formula produce exactly one physics step of 1/tps.  N = tps/fps calls per
//    frame therefore give tps real physics steps per real second.
//  * TPS <= 240 is left completely untouched (vanilla path, zero overhead),
//    because vanilla already runs a true 240 Hz.
//  * Macro steps are derived from accumulated game time, not from call counts,
//    so half-ticks / split steps can never desync record vs. playback.

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/NineSlice.hpp>
#include <Geode/ui/TextInput.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;
namespace fs = std::filesystem;

namespace bot {

enum class Mode : uint8_t { Off, Record, Play };

inline char const* modeName(Mode m) {
    switch (m) {
        case Mode::Record: return "Recording";
        case Mode::Play:   return "Playing";
        default:           return "Off";
    }
}

struct Input {
    uint32_t step = 0;
    uint8_t mask = 0;
};

struct Macro {
    std::string level;
    std::string slot = "default";
    uint32_t tps = 240;
    std::vector<Input> inputs;
};

struct State {
    bool on = false;
    Mode mode = Mode::Off;

    uint32_t tps = 240;
    float speed = 1.f;

    // one macro step == one processCommands() call, so steps are counted, not
    // derived from a float clock. Record and playback are then in the same
    // units by construction and no rounding can shift an input by a tick.
    uint32_t tick = 0;   // next tick that will be simulated
    uint32_t step = 0;   // tick currently being simulated

    std::vector<Input> list;
    size_t idx = 0;

    uint8_t finger = 0;   // physical keys / mouse
    uint8_t held = 0;     // last mask we pushed into the game
    bool injecting = false;

    // 0 = nothing, 1 = resync to the macro state, 2 = resync to the keyboard
    int sync = 0;
    bool reload = false;
    bool done = false;

    double accum = 0.0;

    uint32_t measured = 0;
    uint32_t stepAt = 0;
    double tpsTimer = 0.0;

    std::unordered_map<intptr_t, uint32_t> cps;

    std::string level;
    std::string slot = "default";

    // tps the loaded macro was recorded at: playback has to run the physics at
    // that rate, otherwise the same tick indices mean a different amount of time
    uint32_t listTps = 240;

    uint32_t live = 0;   // inputs captured this attempt

    // the player is dead and the game is playing the death animation: the bot
    // must not advance game time or inject anything until the level restarts
    bool dead = false;
    // set by loadFromCheckpoint while a resetLevel() is in progress
    bool resumedFromCp = false;
    // inside PlayLayer::resetLevel(): checkpoint steps must not be clamped
    bool resetting = false;
    // a restart happened in record mode: the old attempt is cut on the first
    // new input instead of right away, so a checkpoint resume can still win
    bool recFresh = false;

    // statics used by the writer
    bool savePending = false;
};

inline State& st() {
    static State s;
    return s;
}

// ---------------------------------------------------------------------------
// steps
// ---------------------------------------------------------------------------

inline uint32_t nowStep() {
    return st().tick;
}

inline uint8_t maskAt(size_t idx) {
    auto& s = st();
    return idx == 0 || s.list.empty() ? 0 : s.list[std::min(idx, s.list.size()) - 1].mask;
}

inline size_t lowerBound(uint32_t step) {
    auto& s = st();
    return (size_t)(std::lower_bound(s.list.begin(), s.list.end(), step,
        [](Input const& a, uint32_t b) { return a.step < b; }) - s.list.begin());
}

inline void truncateFrom(uint32_t step) {
    auto& s = st();
    s.list.erase(s.list.begin() + (std::ptrdiff_t)lowerBound(step), s.list.end());
}

inline void dropAfter(size_t idx) {
    auto& s = st();
    if (idx < s.list.size()) s.list.resize(idx);
}

// ---------------------------------------------------------------------------
// input injection
// ---------------------------------------------------------------------------

inline void applyMask(GJBaseGameLayer* gl, uint8_t mask) {
    auto& s = st();
    uint8_t diff = (uint8_t)(mask ^ s.held);
    if (!diff) return;

    s.injecting = true;
    for (int b = 0; b < 4; ++b) {
        if (diff & (1u << b)) gl->handleButton(((mask >> b) & 1u) != 0, b, true);
        if (diff & (1u << (b + 4))) gl->handleButton(((mask >> (b + 4)) & 1u) != 0, b, false);
    }
    s.injecting = false;
    s.held = mask;
}

inline void releaseAll(GJBaseGameLayer* gl) {
    auto& s = st();
    s.injecting = true;
    for (int b = 0; b < 4; ++b) {
        gl->handleButton(false, b, true);
        gl->handleButton(false, b, false);
    }
    s.injecting = false;
    s.held = 0;
}

inline void recordInput(uint8_t mask) {
    auto& s = st();
    uint32_t step = s.tick;

    if (s.recFresh) {
        // first input of a fresh attempt: everything from here on belongs to
        // the previous (failed) run and has to go
        s.recFresh = false;
        truncateFrom(step);
    }

    if (!s.list.empty() && s.list.back().step == step) {
        s.list.back().mask = mask;
        return;
    }
    s.list.push_back({ step, mask });
    s.live++;
}

// ---------------------------------------------------------------------------
// serialisation (kept compatible with the older versions of the mod)
// ---------------------------------------------------------------------------

inline std::string toText(Macro const& m) {
    std::ostringstream out;
    out << "tps=" << m.tps << '\n';
    out << "level=" << m.level << '\n';
    out << "slot=" << m.slot << '\n';

    uint8_t prev = 0;
    for (auto const& in : m.inputs) {
        if (in.mask == prev) continue;
        prev = in.mask;
        out << "input=" << in.step << ','
            << ((in.mask >> 4) & 1u) << ','
            << (in.mask & 1u) << ','
            << ((in.mask >> 1) & 1u) << ','
            << ((in.mask >> 2) & 1u) << ','
            << ((in.mask >> 3) & 1u) << '\n';
    }
    return out.str();
}

inline bool fromText(std::string const& data, Macro& out) {
    out = Macro{};
    std::istringstream in(data);
    std::string line;
    bool any = false;

    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) continue;

        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        if (key == "tps") {
            long v = std::atol(val.c_str());
            if (v > 0) out.tps = (uint32_t)std::clamp<long>(v, 1, 20000);
        }
        else if (key == "level") out.level = val;
        else if (key == "slot") out.slot = val;
        else if (key == "input") {
            std::vector<long> f;
            std::stringstream ss(val);
            std::string tok;
            while (std::getline(ss, tok, ',')) f.push_back(std::atol(tok.c_str()));
            if (f.size() < 6) continue;

            uint8_t mask = 0;
            if (f[1]) mask |= 1u << 4;   // player 2
            if (f[2]) mask |= 1u << 0;   // jump
            if (f[3]) mask |= 1u << 1;   // left
            if (f[4]) mask |= 1u << 2;   // right
            if (f[5]) mask |= 1u << 3;   // down

            auto step = (uint32_t)std::max<long>(f[0], 0);
            if (!out.inputs.empty() && out.inputs.back().step > step) continue;  // unsorted
            out.inputs.push_back({ step, mask });
            any = true;
        }
    }
    return any;
}

// ---------------------------------------------------------------------------
// paths / background writer
// ---------------------------------------------------------------------------

inline fs::path macroDir() {
    fs::path p = Mod::get()->getConfigDir() / "macros";
    std::error_code ec;
    fs::create_directories(p, ec);
    return p;
}

inline std::string sanitize(std::string name) {
    if (name.empty()) return "default";
    for (auto& c : name) {
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')) c = '_';
    }
    return name;
}

inline fs::path macroPath(std::string const& slot) {
    return macroDir() / (sanitize(slot) + ".txt");
}

class Writer {
public:
    static Writer& get() {
        static Writer w;
        return w;
    }

    void push(fs::path path, std::string data) {
        {
            std::lock_guard lock(m_mutex);
            m_queue.emplace_back(std::move(path), std::move(data));
            m_pending = true;
        }
        start();
        m_cv.notify_one();
    }

    bool busy() const { return m_pending.load(); }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::pair<fs::path, std::string>> m_queue;
    std::thread m_thread;
    bool m_started = false;
    bool m_stop = false;
    std::atomic<bool> m_pending{ false };

    void start() {
        std::lock_guard lock(m_mutex);
        if (m_started) return;
        m_started = true;
        m_thread = std::thread([this] {
            for (;;) {
                std::pair<fs::path, std::string> job;
                {
                    std::unique_lock lock(m_mutex);
                    m_cv.wait(lock, [this] { return m_stop || !m_queue.empty(); });
                    if (m_queue.empty()) return;
                    job = std::move(m_queue.front());
                    m_queue.pop_front();
                }
                std::ofstream out(job.first, std::ios::binary | std::ios::trunc);
                if (out) out.write(job.second.data(), (std::streamsize)job.second.size());

                std::lock_guard lock(m_mutex);
                if (m_queue.empty()) m_pending = false;
            }
        });
        m_thread.detach();
    }
};

inline void saveAsync(Macro const& m) {
    Writer::get().push(macroPath(m.slot), toText(m));
}

inline void saveCurrent() {
    auto& s = st();
    Macro m;
    m.level = s.level;
    m.slot = s.slot;
    m.tps = s.tps;
    m.inputs = s.list;
    saveAsync(m);
    s.savePending = true;
}

inline bool loadSlot(std::string const& slot, Macro& out) {
    std::ifstream in(macroPath(slot), std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    return fromText(ss.str(), out);
}

inline std::vector<std::pair<std::string, uint32_t>> listSlots() {
    std::vector<std::pair<std::string, uint32_t>> res;
    std::error_code ec;
    for (auto const& e : fs::directory_iterator(macroDir(), ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".txt") continue;
        Macro m;
        std::ifstream in(e.path(), std::ios::binary);
        if (!in) continue;
        std::stringstream ss;
        ss << in.rdbuf();
        if (!fromText(ss.str(), m)) continue;
        res.emplace_back(e.path().stem().string(), (uint32_t)m.inputs.size());
    }
    std::sort(res.begin(), res.end());
    return res;
}

// ---------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------

inline void sample(double realDt) {
    auto& s = st();
    s.tpsTimer += realDt;
    if (s.tpsTimer >= 0.25) {
        double v = (double)(s.tick - s.stepAt) / s.tpsTimer;
        s.measured = (uint32_t)std::llround(std::max(0.0, v));
        s.stepAt = s.tick;
        s.tpsTimer = 0.0;
    }
}

inline void enterLevel(std::string const& level) {
    auto& s = st();

    // re-entering the same level keeps the armed mode: record / play must
    // survive leaving to the menu and coming back
    bool same = !level.empty() && s.level == level;
    Mode keep = same ? s.mode : Mode::Off;

    s.on = true;
    s.level = level;
    s.tick = 0;
    s.step = 0;
    s.stepAt = 0;
    s.measured = 0;
    s.tpsTimer = 0.0;
    s.accum = 0.0;
    s.cps.clear();
    s.idx = 0;
    s.live = 0;
    s.done = false;
    s.reload = false;
    s.dead = false;
    s.resumedFromCp = false;
    s.resetting = false;
    s.recFresh = false;
    s.finger = 0;
    s.held = 0;
    s.injecting = false;
    s.tps = Mod::get()->getSavedValue<uint32_t>("tps", 240);
    s.slot = Mod::get()->getSavedValue<std::string>("slot", "default");
    s.speed = Mod::get()->getSettingValue<float>("record-speed");

    if (keep == Mode::Play) {
        s.list.clear();
        Macro m;
        if (loadSlot(s.slot, m)) {
            s.list = m.inputs;
            s.listTps = m.tps;
            if (m.tps) {
                s.tps = m.tps;
                Mod::get()->setSavedValue("tps", s.tps);
            }
        }
        s.sync = 1;
        s.reload = true;
    }
    else if (keep == Mode::Record) {
        s.recFresh = true;   // keep the take, cut it on the first new input
        s.listTps = s.tps;
        s.sync = 2;
    }
    else {
        s.list.clear();
        s.sync = 2;
    }
    s.mode = keep;
}

inline void stop(GJBaseGameLayer* gl) {
    auto& s = st();
    if (gl) releaseAll(gl);
    if (s.mode == Mode::Record && !s.list.empty()) saveCurrent();
    s.mode = Mode::Off;
    s.idx = s.list.size();
    s.sync = 2;
    s.accum = 0.0;
    s.done = false;
}

// called on death only: the mode survives, so the level restart resumes the
// same recording / replay instead of dropping back to idle
inline void onDeath(GJBaseGameLayer* gl) {
    auto& s = st();
    if (gl) releaseAll(gl);
    s.dead = true;
    s.finger = 0;
    s.accum = 0.0;
    if (s.mode == Mode::Record && !s.list.empty()) saveCurrent();
}

} // namespace bot

// ---------------------------------------------------------------------------
// ui toolkit — everything is sized from one proportional factor `k`
// ---------------------------------------------------------------------------

namespace ui {

inline void fitHeight(cocos2d::CCLabelBMFont* l, float px) {
    if (!l) return;
    float h = l->getContentSize().height;
    if (h > 0.f) l->setScale(l->getScale() * px / h);
}

inline void fitWidth(cocos2d::CCLabelBMFont* l, float px) {
    if (!l) return;
    float w = l->getContentSize().width;
    if (w > px && w > 0.f) l->setScale(l->getScale() * px / w);
}

inline CCLabelBMFont* label(CCNode* parent, std::string const& text, float px, cocos2d::CCPoint pos,
                            char const* font = "bigFont.fnt", cocos2d::CCPoint anchor = { 0.5f, 0.5f }) {
    auto l = CCLabelBMFont::create(text.c_str(), font);
    fitHeight(l, px);
    l->setAnchorPoint(anchor);
    l->setPosition(pos);
    parent->addChild(l);
    return l;
}

inline NineSlice* card(CCNode* parent, cocos2d::CCSize size, cocos2d::CCPoint center,
                       cocos2d::ccColor3B col = { 16, 16, 20 }, uint8_t opacity = 240) {
    auto bg = NineSlice::createWithSpriteFrameName("GJ_square01.png", { 12.f, 12.f, 12.f, 12.f });
    bg->setContentSize(size);
    bg->setAnchorPoint({ 0.5f, 0.5f });
    bg->setPosition(center);
    bg->setColor(col);
    bg->setOpacity(opacity);
    parent->addChild(bg);
    return bg;
}

inline CCMenuItemSpriteExtra* button(CCMenu* menu, std::string const& text, float w, float h, float px,
                                     cocos2d::ccColor3B col, std::function<void(CCMenuItemSpriteExtra*)> cb) {
    auto bg = NineSlice::createWithSpriteFrameName("GJ_square01.png", { 10.f, 10.f, 10.f, 10.f });
    bg->setContentSize({ w, h });
    bg->setColor(col);
    bg->setOpacity(255);

    auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    fitHeight(l, px);
    fitWidth(l, w - 8.f);
    l->setPosition({ w * 0.5f, h * 0.5f });
    bg->addChild(l);

    auto item = CCMenuItemExt::createSpriteExtra(bg, std::move(cb));
    menu->addChild(item);
    return item;
}

inline cocos2d::ccColor3B tint(CCMenuItemSpriteExtra* item, cocos2d::ccColor3B col) {
    if (item) {
        if (auto spr = typeinfo_cast<CCSprite*>(item->getNormalImage())) spr->setColor(col);
    }
    return col;
}

inline constexpr cocos2d::ccColor3B C_DARK   = { 46, 48, 58 };
inline constexpr cocos2d::ccColor3B C_MID    = { 62, 66, 80 };
inline constexpr cocos2d::ccColor3B C_GREEN  = { 40, 150, 92 };
inline constexpr cocos2d::ccColor3B C_RED    = { 168, 62, 62 };
inline constexpr cocos2d::ccColor3B C_BLUE   = { 58, 96, 158 };

} // namespace ui

// ---------------------------------------------------------------------------
// in-game pause panel
// ---------------------------------------------------------------------------

void openMacroPopup();
void showTpsPrompt();
void refreshPanel();

class BotPanel : public cocos2d::CCNode {
public:
    static BotPanel* create(cocos2d::CCSize const& win) {
        auto p = new BotPanel();
        if (p && p->initPanel(win)) {
            p->autorelease();
            return p;
        }
        CC_SAFE_DELETE(p);
        return nullptr;
    }

    bool initPanel(cocos2d::CCSize const& win) {
        if (!CCNode::init()) return false;

        m_k = std::clamp(std::min(win.width / 480.f, win.height / 320.f), 0.8f, 1.9f);
        float w = 252.f * m_k;
        float h = 178.f * m_k;

        this->setContentSize({ w, h });
        this->setAnchorPoint({ 0.f, 0.f });
        this->setPosition({ 12.f * m_k, 12.f * m_k });

        ui::card(this, { w, h }, { w * 0.5f, h * 0.5f }, { 14, 15, 20 }, 245);

        float pad = 11.f * m_k;
        float y = h - 15.f * m_k;

        // header -------------------------------------------------------------
        auto title = ui::label(this, "FermBot", 14.f * m_k, { pad, y }, "bigFont.fnt", { 0.f, 0.5f });
        float tx = pad + title->getContentSize().width + 6.f * m_k;
        auto ver = ui::label(this, "v1.1.2", 9.f * m_k, { tx, y }, "chatFont.fnt", { 0.f, 0.5f });
        ver->setOpacity(120);

        m_dot = ui::label(this, "", 10.f * m_k, { w - pad, y }, "chatFont.fnt", { 1.f, 0.5f });
        m_dot->setString("idle");
        m_dot->setOpacity(150);

        // mode row -----------------------------------------------------------
        y -= 21.f * m_k;
        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        this->addChild(menu);

        float bw = (w - pad * 2.f - 4.f * m_k) / 3.f;
        float bh = 19.f * m_k;
        float bx = pad;

        m_modeY = y;
        menu->setPosition({ 0.f, y });

        auto mkMode = [this, menu, bh, bw, pad](std::string const& text, float x, bot::Mode mode, cocos2d::ccColor3B col) {
            auto item = ui::button(menu, text, bw, bh, 10.f * m_k, col, [mode](CCMenuItemSpriteExtra*) {
                auto& s = bot::st();
                auto gl = static_cast<GJBaseGameLayer*>(PlayLayer::get());
                uint32_t progressed = s.tick;
                if (s.mode == mode) {
                    bot::stop(gl);
                }
                else {
                    if (gl) bot::releaseAll(gl);
                    s.mode = mode;
                    s.done = false;
                    s.sync = 2;
                    if (mode == bot::Mode::Record) {
                        s.list.clear();
                        s.live = 0;
                        s.idx = 0;
                        s.tick = 0;
                        s.step = 0;
                        s.dead = false;
                        s.recFresh = false;
                        s.listTps = s.tps;
                        if (s.finger) s.list.push_back({ 0, s.finger });
                        s.sync = 2;          // keep whatever the player is holding
                    }
                    else if (mode == bot::Mode::Play) {
                        if (s.list.empty()) { // nothing in memory yet - pull the selected slot
                            bot::Macro m;
                            if (bot::loadSlot(s.slot, m)) {
                                s.list = m.inputs;
                                s.listTps = m.tps;
                            }
                        }
                        if (s.list.empty()) {
                            Notification::create("nothing to play", NotificationIcon::Error)->show();
                            s.mode = bot::Mode::Off;
                            refreshPanel();
                            return;
                        }
                        s.idx = 0;
                        s.tick = 0;
                        s.step = 0;
                        s.done = false;
                        s.dead = false;
                        s.recFresh = false;
                        s.reload = true;
                        s.sync = 1;          // start from the exact state the macro expects
                        if (s.listTps) {
                            s.tps = s.listTps;
                            Mod::get()->setSavedValue("tps", s.tps);
                        }
                    }

                    // a macro is indexed from the attempt start, so arming in the
                    // middle of a run would shift every input
                    if (progressed > 2) {
                        if (auto pl = PlayLayer::get()) pl->resetLevel();
                    }
                }
                refreshPanel();
            });
            item->setPosition({ x + bw * 0.5f, 0.f });
            item->setPositionY(0.f);
            return item;
        };

        m_off  = mkMode("off",  bx, bot::Mode::Off, ui::C_DARK);   bx += bw + 2.f * m_k;
        m_rec  = mkMode("rec",  bx, bot::Mode::Record, ui::C_DARK); bx += bw + 2.f * m_k;
        m_play = mkMode("play", bx, bot::Mode::Play, ui::C_DARK);

        // tps row ------------------------------------------------------------
        y -= 24.f * m_k;
        auto menu2 = CCMenu::create();
        menu2->setPosition({ 0.f, y });
        this->addChild(menu2);

        auto minus = ui::button(menu2, "-", 19.f * m_k, 18.f * m_k, 12.f * m_k, ui::C_MID, [](CCMenuItemSpriteExtra*) {
            auto& s = bot::st();
            uint32_t t = s.tps;
            t = t > 240 ? std::max<uint32_t>(240, t / 2) : (t > 60 ? std::max<uint32_t>(60, t / 2) : 60);
            s.tps = t;
            Mod::get()->setSavedValue("tps", s.tps);
            refreshPanel();
        });
        minus->setPosition({ pad + 9.5f * m_k, 0.f });

        m_tps = ui::label(this, "240", 15.f * m_k, { pad + 19.f * m_k + (w - pad * 2.f - 4.f * m_k) * 0.32f, y });

        auto plus = ui::button(menu2, "+", 19.f * m_k, 18.f * m_k, 12.f * m_k, ui::C_MID, [](CCMenuItemSpriteExtra*) {
            auto& s = bot::st();
            uint32_t t = s.tps < 240 ? 240 : std::min<uint32_t>(s.tps * 2, 4000);
            s.tps = t;
            Mod::get()->setSavedValue("tps", s.tps);
            refreshPanel();
        });
        plus->setPosition({ pad + 19.f * m_k + (w - pad * 2.f - 4.f * m_k) * 0.64f, 0.f });

        auto set = ui::button(menu2, "set", 30.f * m_k, 18.f * m_k, 10.f * m_k, ui::C_BLUE, [](CCMenuItemSpriteExtra*) {
            showTpsPrompt();
        });
        set->setPosition({ w - pad - 15.f * m_k, 0.f });


        // status -------------------------------------------------------------
        y -= 15.f * m_k;
        m_slot = ui::label(this, "", 9.f * m_k, { pad, y }, "chatFont.fnt", { 0.f, 0.5f });
        m_slot->setOpacity(165);

        y -= 12.f * m_k;
        m_info = ui::label(this, "", 9.f * m_k, { pad, y }, "chatFont.fnt", { 0.f, 0.5f });
        m_info->setOpacity(120);

        // bottom buttons -----------------------------------------------------
        auto menu3 = CCMenu::create();
        menu3->setPosition({ 0.f, 0.f });
        this->addChild(menu3);

        float fw = (w - pad * 2.f - 6.f * m_k) * 0.56f;
        auto macros = ui::button(menu3, "macros", fw, 20.f * m_k, 11.f * m_k, ui::C_MID, [](CCMenuItemSpriteExtra*) {
            openMacroPopup();
        });
        macros->setPosition({ pad + fw * 0.5f, pad + 10.f * m_k });

        auto reset = ui::button(menu3, "reset", w - pad * 2.f - fw - 6.f * m_k, 20.f * m_k, 11.f * m_k, ui::C_DARK, [](CCMenuItemSpriteExtra*) {
            if (auto gl = PlayLayer::get()) {
                auto& s = bot::st();
                if (gl) bot::releaseAll(gl);
                s.list.clear();
                s.live = 0;
                s.idx = 0;
                s.tick = 0;
                s.step = 0;
                s.dead = false;
                s.recFresh = false;
                s.mode = bot::Mode::Off;
                gl->resetLevel();
            }
            refreshPanel();
        });
        reset->setPosition({ pad + fw + 6.f * m_k + (w - pad * 2.f - fw - 6.f * m_k) * 0.5f, pad + 10.f * m_k });

        refresh();
        return true;
    }

    void tick(float) {
        refresh();
    }

    void refresh() {
        auto& s = bot::st();
        if (!m_tps) return;

        ui::tint(m_off,  s.mode == bot::Mode::Off  ? ui::C_MID : ui::C_DARK);
        ui::tint(m_rec,  s.mode == bot::Mode::Record ? ui::C_RED : ui::C_DARK);
        ui::tint(m_play, s.mode == bot::Mode::Play ? ui::C_GREEN : ui::C_DARK);

        m_tps->setString(std::to_string(s.tps).c_str());
        ui::fitWidth(m_tps, 60.f * m_k);

        m_slot->setString(("slot " + s.slot + "  |  " + std::to_string(s.list.size()) + " inputs").c_str());
        ui::fitWidth(m_slot, this->getContentSize().width - 22.f * m_k);

        std::string info = std::string("real ") + std::to_string(s.measured) + " tps";
        if (s.mode == bot::Mode::Record) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "  |  speed %.2fx", (double)s.speed);
            info += buf;
        }
        if (s.mode == bot::Mode::Play) info += "  |  " + std::to_string(s.idx) + "/" + std::to_string(s.list.size());
        if (s.mode == bot::Mode::Play && s.done) info += "  |  done";
        if (s.dead) info += "  |  restarting";
        if (bot::Writer::get().busy()) info += "  |  saving";
        m_info->setString(info.c_str());
        ui::fitWidth(m_info, this->getContentSize().width - 22.f * m_k);

        m_dot->setString(bot::modeName(s.mode));
        m_dot->setColor(s.mode == bot::Mode::Off ? cocos2d::ccColor3B{ 150, 150, 150 }
                      : s.mode == bot::Mode::Record ? cocos2d::ccColor3B{ 255, 120, 120 }
                                                    : cocos2d::ccColor3B{ 120, 255, 170 });
    }

private:
    float m_k = 1.f;
    float m_modeY = 0.f;
    cocos2d::CCLabelBMFont* m_tps = nullptr;
    cocos2d::CCLabelBMFont* m_slot = nullptr;
    cocos2d::CCLabelBMFont* m_info = nullptr;
    cocos2d::CCLabelBMFont* m_dot = nullptr;
    CCMenuItemSpriteExtra* m_off = nullptr;
    CCMenuItemSpriteExtra* m_rec = nullptr;
    CCMenuItemSpriteExtra* m_play = nullptr;
};

// ---------------------------------------------------------------------------
// tps prompt
// ---------------------------------------------------------------------------

class TpsPopup : public Popup {
public:
    static TpsPopup* open() {
        auto p = new TpsPopup();
        if (p && p->init(215.f, 108.f)) {
            p->autorelease();
            p->show();
            return p;
        }
        CC_SAFE_DELETE(p);
        return nullptr;
    }

    bool init(float w, float h) {
        if (!Popup::init(w, h)) return false;
        m_title->setString("physics tps");

        auto input = TextInput::create(w * 0.62f, "1 - 20000", "chatFont.fnt");
        input->setString(std::to_string(bot::st().tps).c_str());
        input->setMaxCharCount(5);
        input->setPosition({ w * 0.5f, h * 0.56f });
        m_mainLayer->addChild(input);

        auto menu = CCMenu::create();
        menu->setPosition({ w * 0.5f, h * 0.26f });
        m_mainLayer->addChild(menu);

        ui::button(menu, "apply", 74.f, 24.f, 12.f, ui::C_BLUE, [this, input](CCMenuItemSpriteExtra*) {
            auto& s = bot::st();
            long v = std::atol(input->getString().c_str());
            s.tps = (uint32_t)std::clamp<long>(v, 1, 20000);
            Mod::get()->setSavedValue("tps", s.tps);
            refreshPanel();
            this->onClose(nullptr);
        });
        return true;
    }
};

void showTpsPrompt() {
    TpsPopup::open();
}

void refreshPanel() {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    if (auto panel = typeinfo_cast<BotPanel*>(scene->getChildByIDRecursive("fermbot-panel"))) panel->refresh();
}

// ---------------------------------------------------------------------------
// macro browser
// ---------------------------------------------------------------------------

class MacroPopup : public Popup {
public:
    static MacroPopup* create() {
        auto win = CCDirector::get()->getWinSize();
        auto p = new MacroPopup();
        if (p && p->init(std::min(342.f, win.width - 16.f), std::min(236.f, win.height - 16.f))) {
            p->autorelease();
            p->show();
            return p;
        }
        CC_SAFE_DELETE(p);
        return nullptr;
    }

    bool init(float w, float h) {
        if (!Popup::init(w, h)) return false;

        m_w = w;
        m_h = h;
        m_k = std::min(w / 342.f, h / 236.f);
        m_title->setString("macros");

        m_list = CCNode::create();
        m_list->setContentSize({ w, h });
        m_mainLayer->addChild(m_list);

        m_page = ui::label(m_mainLayer, "", 9.f * m_k, { w - 14.f * m_k, h - 26.f * m_k }, "chatFont.fnt", { 1.f, 0.5f });
        m_page->setOpacity(130);

        // footer
        float py = 15.f * m_k;
        m_input = TextInput::create(w * 0.44f, "slot name", "chatFont.fnt");
        m_input->setString(bot::st().slot.c_str());
        m_input->setMaxCharCount(24);
        m_input->setPosition({ w * 0.29f, py });
        m_mainLayer->addChild(m_input);

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        m_mainLayer->addChild(menu);

        float bh = 20.f * m_k;
        float px = 10.f * m_k;

        auto save = ui::button(menu, "save", 62.f * m_k, bh, px, ui::C_GREEN, [this](CCMenuItemSpriteExtra*) {
            auto& s = bot::st();
            std::string name = m_input->getString();
            if (name.empty()) name = "default";
            s.slot = name;
            Mod::get()->setSavedValue<std::string>("slot", s.slot);
            bot::saveCurrent();
            Notification::create("saved " + std::to_string(s.list.size()) + " inputs to " + name, NotificationIcon::Success)->show();
            this->rebuild();
        });
        save->setPosition({ w * 0.60f, py });

        auto prev = ui::button(menu, "<", 22.f * m_k, bh, px, ui::C_MID, [this](CCMenuItemSpriteExtra*) {
            if (m_cur > 0) { --m_cur; this->rebuild(); }
        });
        prev->setPosition({ w * 0.74f, py });

        auto next = ui::button(menu, ">", 22.f * m_k, bh, px, ui::C_MID, [this](CCMenuItemSpriteExtra*) {
            ++m_cur;
            this->rebuild();
        });
        next->setPosition({ w * 0.855f, py });

        auto close = ui::button(menu, "x", 22.f * m_k, bh, px, ui::C_RED, [this](CCMenuItemSpriteExtra*) {
            this->onClose(nullptr);
        });
        close->setPosition({ w - 24.f * m_k, py });

        this->rebuild();
        return true;
    }

    void rebuild() {
        m_list->removeAllChildren();

        auto slots = bot::listSlots();
        float k = m_k;
        float rowH = 20.f * k;
        float top = m_h - 30.f * k;
        float bottom = 32.f * k;

        int perPage = std::max(1, (int)std::floor((top - bottom) / rowH));
        int pages = std::max(1, (int)std::ceil((double)slots.size() / (double)perPage));
        m_cur = std::clamp(m_cur, 0, pages - 1);
        m_perPage = perPage;

        m_page->setString(("page " + std::to_string(m_cur + 1) + "/" + std::to_string(pages)).c_str());

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        m_list->addChild(menu);

        if (slots.empty()) {
            auto l = ui::label(m_list, "no macros yet - record one first", 10.f * k, { m_w * 0.5f, (top + bottom) * 0.5f }, "chatFont.fnt");
            l->setOpacity(140);
            return;
        }

        for (int i = 0; i < perPage; ++i) {
            int idx = m_cur * perPage + i;
            if (idx >= (int)slots.size()) break;

            auto const& name = slots[idx].first;
            auto count = slots[idx].second;
            float y = top - rowH * (i + 0.5f);

            auto bg = NineSlice::createWithSpriteFrameName("GJ_square01.png", { 10.f, 10.f, 10.f, 10.f });
            bg->setContentSize({ m_w - 22.f * k, rowH - 2.f * k });
            bg->setColor(i % 2 ? cocos2d::ccColor3B{ 30, 32, 40 } : cocos2d::ccColor3B{ 40, 43, 54 });
            bg->setOpacity(255);

            auto nameLabel = CCLabelBMFont::create(name.c_str(), "chatFont.fnt");
            ui::fitHeight(nameLabel, 11.f * k);
            ui::fitWidth(nameLabel, bg->getContentSize().width - 78.f * k);
            nameLabel->setAnchorPoint({ 0.f, 0.5f });
            nameLabel->setPosition({ 9.f * k, bg->getContentSize().height * 0.5f });
            bg->addChild(nameLabel);

            auto cnt = CCLabelBMFont::create((std::to_string(count) + " in").c_str(), "chatFont.fnt");
            ui::fitHeight(cnt, 9.f * k);
            cnt->setAnchorPoint({ 1.f, 0.5f });
            cnt->setPosition({ bg->getContentSize().width - 34.f * k, bg->getContentSize().height * 0.5f });
            cnt->setOpacity(140);
            bg->addChild(cnt);

            std::string slotName = name;
            auto item = CCMenuItemExt::createSpriteExtra(bg, [this, slotName](CCMenuItemSpriteExtra*) {
                this->load(slotName);
            });
            item->setPosition({ m_w * 0.5f, y });
            menu->addChild(item);

            auto del = ui::button(menu, "x", 16.f * k, 16.f * k, 9.f * k, ui::C_RED, [this, slotName](CCMenuItemSpriteExtra*) {
                std::error_code ec;
                fs::remove(bot::macroPath(slotName), ec);
                this->rebuild();
            });
            del->setPosition({ m_w - 22.f * k, y });
        }
    }

    void load(std::string const& name) {
        bot::Macro m;
        if (!bot::loadSlot(name, m) || m.inputs.empty()) {
            Notification::create("could not read " + name, NotificationIcon::Error)->show();
            return;
        }
        auto& s = bot::st();
        s.list = m.inputs;
        s.slot = name;
        s.idx = 0;
        s.tick = 0;
        s.step = 0;
        s.done = false;
        s.sync = 1;
        s.reload = true;
        if (m.tps) {
            s.listTps = m.tps;
            s.tps = m.tps;
            Mod::get()->setSavedValue("tps", s.tps);
        }
        Mod::get()->setSavedValue<std::string>("slot", s.slot);

        Notification::create("loaded " + name + " (" + std::to_string(m.inputs.size()) + ")", NotificationIcon::Success)->show();
        this->rebuild();
        refreshPanel();
    }

private:
    float m_w = 0.f, m_h = 0.f, m_k = 1.f;
    int m_cur = 0;
    int m_perPage = 8;
    cocos2d::CCNode* m_list = nullptr;
    TextInput* m_input = nullptr;
    cocos2d::CCLabelBMFont* m_page = nullptr;
};

void openMacroPopup() {
    MacroPopup::create();
}

// ---------------------------------------------------------------------------
// hooks
// ---------------------------------------------------------------------------

class $modify(BotPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::resetLevel", Priority::Early);
        (void)self.setHookPriority("PlayLayer::destroyPlayer", Priority::Early);
        (void)self.setHookPriority("PlayLayer::loadFromCheckpoint", Priority::Early);
    }

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

        std::string id = "level";
        if (level) {
            if (level->m_levelID > 0) id = std::to_string(level->m_levelID);
            else if (!level->m_levelName.empty()) id = std::string(level->m_levelName);
        }
        bot::enterLevel(id);
        return true;
    }

    ~BotPlayLayer() {
        auto& s = bot::st();
        if (s.mode == bot::Mode::Record && !s.list.empty()) bot::saveCurrent();
    }

    void resetLevel() {
        auto& s = bot::st();
        s.tick = 0;
        s.step = 0;
        s.stepAt = 0;
        s.accum = 0.0;
        s.tpsTimer = 0.0;
        s.measured = 0;
        s.done = false;
        s.dead = false;
        s.finger = 0;
        s.held = 0;
        s.resumedFromCp = false;
        s.reload = true;

        s.resetting = true;
        PlayLayer::resetLevel();
        s.resetting = false;

        if (s.mode == bot::Mode::Record) {
            // the mode stays armed: the next input starts a new take, and the
            // old data past that point is dropped as soon as it lands
            s.recFresh = true;
            s.live = 0;
            s.idx = s.list.size();
            s.sync = 2;
        }
        else if (s.mode == bot::Mode::Play) {
            if (!s.resumedFromCp) s.idx = 0;
            s.done = false;
            s.sync = 1;
        }
        else {
            s.sync = 2;
        }

        s.resumedFromCp = false;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        auto mode = bot::st().mode;
        PlayLayer::destroyPlayer(player, object);
        if (mode == bot::Mode::Record || mode == bot::Mode::Play) {
            bot::onDeath(this);
        }
    }

    void storeCheckpoint(CheckpointObject* cp) {
        if (cp) bot::st().cps[(intptr_t)cp] = bot::nowStep();
        PlayLayer::storeCheckpoint(cp);
    }

    void loadFromCheckpoint(CheckpointObject* cp) {
        auto& s = bot::st();
        if (cp && s.on && s.mode != bot::Mode::Off) {
            auto it = s.cps.find((intptr_t)cp);
            uint32_t at = it != s.cps.end() ? it->second : 0;
            if (!s.resetting && at > s.step) at = s.step;

            s.resumedFromCp = true;
            s.dead = false;
            s.recFresh = false;

            if (s.mode == bot::Mode::Record) {
                bot::truncateFrom(at);      // the failed part after the checkpoint is discarded
                s.idx = s.list.size();
            }
            else {
                s.idx = bot::lowerBound(at); // resume the macro exactly at the checkpoint
            }

            s.tick = at;
            s.step = at;
            s.accum = 0.0;
            s.done = false;
            s.reload = true;
            s.sync = (s.mode == bot::Mode::Play) ? 1 : 2;
        }
        PlayLayer::loadFromCheckpoint(cp);
    }
};

class $modify(BotBaseLayer, GJBaseGameLayer) {
    void update(float dt) {
        auto& s = bot::st();
        auto pl = PlayLayer::get();
        bool live = s.on && s.mode != bot::Mode::Off && !s.dead && pl &&
                    this == static_cast<GJBaseGameLayer*>(pl) && !pl->m_isPaused;

        if (!live || dt <= 0.f) {
            GJBaseGameLayer::update(dt);
            return;
        }

        float eff = dt * (s.mode == bot::Mode::Record ? std::max(0.05f, s.speed) : 1.f);

        if (s.tps <= 240) {
            // vanilla already runs a true 240 Hz - no reason to touch anything
            GJBaseGameLayer::update(eff);
        }
        else {
            double spt = 1.0 / (double)s.tps;
            s.accum += (double)eff;
            if (s.accum > 0.20) s.accum = 0.20;    // never chase more than 200 ms of backlog

            uint32_t cap = std::min<uint32_t>(s.tps, 300u);
            uint32_t n = 0;
            while (s.accum >= spt && n < cap) {
                GJBaseGameLayer::update((float)spt);
                s.accum -= spt;
                ++n;
            }
            if (s.accum >= spt) {
                s.accum = 0.0;                     // too slow: drop time instead of freezing
            }
            if (n == 0) GJBaseGameLayer::update(eff);
        }

        bot::sample((double)dt);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        auto& s = bot::st();
        auto pl = PlayLayer::get();
        bool live = s.on && s.mode != bot::Mode::Off && !s.dead && pl &&
                    this == static_cast<GJBaseGameLayer*>(pl) && !pl->m_isPaused;

        if (live) {
            s.step = s.tick;

            if (s.reload) {
                bot::releaseAll(this);
                s.reload = false;
            }

            if (s.sync == 1) {
                bot::applyMask(this, bot::maskAt(s.idx));
                s.sync = 0;
            }
            else if (s.sync == 2) {
                bot::applyMask(this, s.finger);
                s.sync = 0;
            }

            if (s.mode == bot::Mode::Play) {
                while (s.idx < s.list.size() && s.list[s.idx].step <= s.step) {
                    bot::applyMask(this, s.list[s.idx++].mask);
                }
                if (s.idx >= s.list.size() && !s.done) {
                    // macro finished: hand control back to the player, but stay
                    // armed so a restart replays it from the top
                    s.done = true;
                    bot::applyMask(this, s.finger);
                    s.sync = 0;
                }
            }

            ++s.tick;
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto& s = bot::st();

        if (s.on && !s.injecting && button >= 0 && button < 4) {
            uint8_t bit = (uint8_t)(1u << (button + (isPlayer1 ? 0 : 4)));
            if (down) s.finger |= bit;
            else s.finger &= (uint8_t)~bit;

            if (s.mode == bot::Mode::Record) {
                if (!s.dead) {
                    uint8_t cur = s.list.empty() ? 0 : s.list.back().mask;
                    if (cur != s.finger) bot::recordInput(s.finger);
                }
            }
            else if (s.mode == bot::Mode::Play && !s.done) {
                return;   // physical input must not reach the game while replaying
            }
        }

        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(BotPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        if (this->getChildByID("fermbot-panel")) return;

        auto win = CCDirector::get()->getWinSize();
        auto panel = BotPanel::create(win);
        if (!panel) return;
        panel->setID("fermbot-panel");
        this->addChild(panel, 50);
        panel->schedule(schedule_selector(BotPanel::tick), 0.1f);
    }
};
