// FermBot v1.3.0 — fixed-step physics TPS + macro engine
//
// Architecture (single source of truth):
//
//   PlayLayer::update(realDt)          <-- ONE fixed-step driver
//     accumulator += realDt * speed
//     while (accumulator >= 1/tps) {
//         PlayLayer::update(1/tps)     <-- everything under PlayLayer steps at 1/tps
//     }
//
//   GJBaseGameLayer::processCommands() <-- ONE macro tick per full (non-half) tick
//
// Consequences:
//  * Physics step size is always exactly 1/tps; speed never changes it.
//  * Speed scales the time reaching the whole PlayLayer subtree: player,
//    particles, actions, animations, camera. The pause menu is a sibling of
//    PlayLayer, so it is never affected.
//  * processCommands is invoked by the game, once per physics step; the bot only
//    reads isHalfTick to avoid counting a half tick as a macro tick.
//  * The original processCommands runs BEFORE injection, so an injected press is
//    consumed on the next tick - the same latency a real key press has, which is
//    what makes record and playback line up.
//  * Backlog is never dropped: a slow device slows the game down and catches up.
//  * tps < 240 is clamped to 240 because vanilla subdivides smaller steps itself.

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/NineSlice.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;
namespace fs = std::filesystem;

namespace bot {

using Tick = uint64_t;

constexpr uint32_t MIN_TPS = 240;
constexpr uint32_t MAX_TPS = 20000;
constexpr uint32_t MAX_STEPS_PER_FRAME = 2048;
constexpr double MAX_BACKLOG_SECONDS = 5.0;

enum class Mode : uint8_t { Off, Record, Play };

inline char const* modeName(Mode m) {
    switch (m) {
        case Mode::Record: return "Recording";
        case Mode::Play:   return "Playing";
        default:           return "Off";
    }
}

struct Input {
    Tick step = 0;
    uint8_t mask = 0;
};

struct SpeedEvent {
    Tick step = 0;
    float speed = 1.f;
};

struct Macro {
    std::string level;
    std::string slot = "default";
    uint32_t tps = MIN_TPS;
    float speed = 1.f;
    std::vector<Input> inputs;
    std::vector<SpeedEvent> speedEvents;
};

struct State {
    bool on = false;
    Mode mode = Mode::Off;
    PlayLayer* layer = nullptr;

    uint32_t tps = MIN_TPS;

    float speed = 1.f;       // current simulation speed
    float baseSpeed = 1.f;   // speed at macro tick 0

    Tick tick = 0;           // next macro tick
    Tick step = 0;           // macro tick being simulated

    std::vector<Input> list;
    size_t idx = 0;

    std::vector<SpeedEvent> speedEvents;
    size_t speedIdx = 0;

    uint8_t finger = 0;      // physical keys / mouse
    uint8_t held = 0;        // last mask pushed into the game
    bool injecting = false;

    // 0 = nothing, 1 = resync to macro state, 2 = resync to keyboard
    int sync = 0;

    bool reload = false;
    bool done = false;
    bool dead = false;
    bool resetting = false;
    bool resumedFromCp = false;
    bool recFresh = false;

    // true only while a fixed step is being executed
    bool inFixedUpdate = false;

    double accumulator = 0.0;
    bool overloaded = false;

    Tick measuredAt = 0;
    double measuredTimer = 0.0;
    uint32_t measured = 0;

    std::unordered_map<intptr_t, Tick> cps;

    std::string level;
    std::string slot = "default";
    uint32_t listTps = MIN_TPS;
    std::string macroLevel;

    uint32_t live = 0;
};

inline State& st() {
    static State s;
    return s;
}

inline uint32_t clampTps(uint32_t t) {
    return std::clamp<uint32_t>(t, MIN_TPS, MAX_TPS);
}

inline float clampSpeed(float v) {
    if (!std::isfinite(v)) return 1.f;
    return std::clamp(v, 0.05f, 20.f);
}

inline bool isCurrent(GJBaseGameLayer* gl) {
    auto& s = st();
    return s.layer && gl && static_cast<GJBaseGameLayer*>(s.layer) == gl;
}

inline Tick nowStep() { return st().tick; }

// ---------------------------------------------------------------------------
// timeline
// ---------------------------------------------------------------------------

inline size_t lowerBound(Tick step) {
    auto& s = st();
    return (size_t)(std::lower_bound(s.list.begin(), s.list.end(), step,
        [](Input const& a, Tick b) { return a.step < b; }) - s.list.begin());
}

inline size_t speedLowerBound(Tick step) {
    auto& s = st();
    return (size_t)(std::lower_bound(s.speedEvents.begin(), s.speedEvents.end(), step,
        [](SpeedEvent const& a, Tick b) { return a.step < b; }) - s.speedEvents.begin());
}

// first speed event strictly after `step`
inline size_t speedUpperBound(Tick step) {
    auto& s = st();
    return (size_t)(std::upper_bound(s.speedEvents.begin(), s.speedEvents.end(), step,
        [](Tick a, SpeedEvent const& b) { return a < b.step; }) - s.speedEvents.begin());
}

inline uint8_t maskAt(size_t idx) {
    auto& s = st();
    if (idx == 0 || s.list.empty()) return 0;
    return s.list[std::min(idx, s.list.size()) - 1].mask;
}

inline float speedAt(Tick step) {
    auto& s = st();
    float v = s.baseSpeed;
    for (auto const& e : s.speedEvents) {
        if (e.step > step) break;
        v = e.speed;
    }
    return v;
}

inline void truncateFrom(Tick step) {
    auto& s = st();
    s.list.erase(s.list.begin() + (std::ptrdiff_t)lowerBound(step), s.list.end());
    s.speedEvents.erase(s.speedEvents.begin() + (std::ptrdiff_t)speedLowerBound(step), s.speedEvents.end());
}

// A restart in record mode keeps the old take until the first new event lands,
// so a checkpoint resume can still win the race.
inline void cutIfFresh(Tick step) {
    auto& s = st();
    if (!s.recFresh) return;
    s.recFresh = false;
    truncateFrom(step);
    s.idx = s.list.size();
    s.speedIdx = s.speedEvents.size();
}

inline void recordInput(uint8_t mask) {
    auto& s = st();
    Tick step = s.tick;
    cutIfFresh(step);

    if (!s.list.empty() && s.list.back().step == step) {
        s.list.back().mask = mask;
        return;
    }
    s.list.push_back({ step, mask });
    s.live++;
}

inline void recordSpeedEvent(float v) {
    auto& s = st();
    if (s.mode != Mode::Record || s.dead || s.resetting) return;

    v = clampSpeed(v);
    Tick step = s.tick;
    cutIfFresh(step);

    if (!s.speedEvents.empty() && s.speedEvents.back().step == step) {
        s.speedEvents.back().speed = v;
        return;
    }
    s.speedEvents.push_back({ step, v });
}

// Live speed change from the UI / settings. Applied immediately, never deferred
// to a level re-entry. Playback speed is owned by the macro and is not editable
// by hand.
inline void setSpeedLive(float v) {
    auto& s = st();
    v = clampSpeed(v);

    if (s.mode == Mode::Play) return;

    if (std::abs(s.speed - v) < 0.0001f) return;

    s.speed = v;

    if (s.mode == Mode::Record) recordSpeedEvent(v);
}

// ---------------------------------------------------------------------------
// injection
// ---------------------------------------------------------------------------

inline void applyMask(GJBaseGameLayer* gl, uint8_t mask) {
    if (!gl) return;
    auto& s = st();

    uint8_t diff = (uint8_t)(mask ^ s.held);
    if (!diff) return;

    s.injecting = true;
    for (int b = 0; b < 4; ++b) {
        if (diff & (1u << b)) {
            gl->handleButton(((mask >> b) & 1u) != 0, b, true);
        }
        if (diff & (1u << (b + 4))) {
            gl->handleButton(((mask >> (b + 4)) & 1u) != 0, b, false);
        }
    }
    s.injecting = false;
    s.held = mask;
}

inline void releaseAll(GJBaseGameLayer* gl) {
    if (!gl) return;
    auto& s = st();

    s.injecting = true;
    for (int b = 0; b < 4; ++b) {
        gl->handleButton(false, b, true);
        gl->handleButton(false, b, false);
    }
    s.injecting = false;
    s.held = 0;
}

// ---------------------------------------------------------------------------
// serialisation (older files stay readable)
// ---------------------------------------------------------------------------

inline bool parseU64(std::string const& t, uint64_t& out) {
    if (t.empty()) return false;
    char* end = nullptr;
    unsigned long long v = std::strtoull(t.c_str(), &end, 10);
    if (!end || end == t.c_str() || *end != '\0') return false;
    out = (uint64_t)v;
    return true;
}

inline bool parseF(std::string const& t, float& out) {
    if (t.empty()) return false;
    char* end = nullptr;
    float v = std::strtof(t.c_str(), &end);
    if (!end || end == t.c_str() || *end != '\0' || !std::isfinite(v)) return false;
    out = clampSpeed(v);
    return true;
}

inline std::vector<std::string> splitCsv(std::string const& v) {
    std::vector<std::string> r;
    std::stringstream ss(v);
    std::string tok;
    while (std::getline(ss, tok, ',')) r.push_back(tok);
    return r;
}

inline std::string toText(Macro const& m) {
    std::ostringstream out;
    out << "version=2\n";
    out << "tps=" << m.tps << '\n';
    out << "speed=" << std::setprecision(9) << m.speed << '\n';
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

    for (auto const& e : m.speedEvents) {
        out << "speed-event=" << e.step << ','
            << std::setprecision(9) << e.speed << '\n';
    }

    return out.str();
}

inline bool fromText(std::string const& data, Macro& out) {
    out = Macro{};

    std::istringstream in(data);
    std::string line;
    bool any = false;

    while (std::getline(in, line)) {
        while (!line.empty() &&
               (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        if (line.empty()) continue;

        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        if (key == "tps") {
            uint64_t v = 0;
            if (parseU64(val, v) && v > 0) {
                out.tps = clampTps((uint32_t)std::min<uint64_t>(v, MAX_TPS));
            }
        }
        else if (key == "speed") {
            float v = 1.f;
            if (parseF(val, v)) out.speed = v;
        }
        else if (key == "level") {
            out.level = val;
        }
        else if (key == "slot") {
            out.slot = val;
        }
        else if (key == "input") {
            auto f = splitCsv(val);
            if (f.size() < 6) continue;

            uint64_t step = 0, p2 = 0, jump = 0, left = 0, right = 0, down = 0;
            if (!parseU64(f, step) || !parseU64(f, p2) || !parseU64(f, jump) ||
                !parseU64(f, left) || !parseU64(f, right) || !parseU64(f, down)) {
                continue;
            }

            uint8_t mask = 0;
            if (p2)    mask |= 1u << 4;
            if (jump)  mask |= 1u << 0;
            if (left)  mask |= 1u << 1;
            if (right) mask |= 1u << 2;
            if (down)  mask |= 1u << 3;

            if (!out.inputs.empty() && step < out.inputs.back().step) continue;
            if (!out.inputs.empty() && step == out.inputs.back().step) {
                out.inputs.back().mask = mask;
            }
            else {
                out.inputs.push_back({ (Tick)step, mask });
            }
            any = true;
        }
        else if (key == "speed-event") {
            auto f = splitCsv(val);
            if (f.size() < 2) continue;

            uint64_t step = 0;
            float sp = 1.f;
            if (!parseU64(f, step) || !parseF(f, sp)) continue;

            if (!out.speedEvents.empty() && step < out.speedEvents.back().step) continue;
            if (!out.speedEvents.empty() && step == out.speedEvents.back().step) {
                out.speedEvents.back().speed = sp;
            }
            else {
                out.speedEvents.push_back({ (Tick)step, sp });
            }
        }
    }

    return any;
}

// ---------------------------------------------------------------------------
// paths / writer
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
        if (!(std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.')) {
            c = '_';
        }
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

    Writer(Writer const&) = delete;
    Writer& operator=(Writer const&) = delete;

    ~Writer() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
    }

    void push(fs::path path, std::string data) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_started) {
                m_started = true;
                m_thread = std::thread([this] { worker(); });
            }
            m_queue.emplace_back(std::move(path), std::move(data));
            m_pending = true;
        }
        m_cv.notify_one();
    }

    bool busy() const { return m_pending.load(); }

private:
    Writer() = default;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::pair<fs::path, std::string>> m_queue;
    std::thread m_thread;
    bool m_started = false;
    bool m_stop = false;
    std::atomic<bool> m_pending{ false };

    void worker() {
        for (;;) {
            std::pair<fs::path, std::string> job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this] { return m_stop || !m_queue.empty(); });
                if (m_queue.empty()) {
                    if (m_stop) return;
                    continue;
                }
                job = std::move(m_queue.front());
                m_queue.pop_front();
            }

            {
                std::ofstream out(job.first, std::ios::binary | std::ios::trunc);
                if (out) {
                    out.write(job.second.data(), (std::streamsize)job.second.size());
                }
            }

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_queue.empty()) m_pending = false;
            }
        }
    }
};

inline void saveCurrent() {
    auto& s = st();
    if (s.list.empty()) return;

    Macro m;
    m.level = s.level;
    m.slot = s.slot;
    m.tps = clampTps(s.tps);
    m.speed = s.baseSpeed;
    m.inputs = s.list;
    m.speedEvents = s.speedEvents;

    Writer::get().push(macroPath(m.slot), toText(m));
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
        if (ec) break;
        if (!e.is_regular_file() || e.path().extension() != ".txt") continue;
        std::ifstream in(e.path(), std::ios::binary);
        if (!in) continue;
        std::stringstream ss;
        ss << in.rdbuf();
        Macro m;
        if (!fromText(ss.str(), m)) continue;
        res.emplace_back(e.path().stem().string(), (uint32_t)m.inputs.size());
    }
    std::sort(res.begin(), res.end());
    return res;
}

// ---------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------

inline void resetCounters() {
    auto& s = st();
    s.tick = 0;
    s.step = 0;
    s.idx = 0;
    s.speedIdx = 0;
    s.accumulator = 0.0;
    s.overloaded = false;
    s.measuredAt = 0;
    s.measuredTimer = 0.0;
    s.measured = 0;
    s.inFixedUpdate = false;
    s.dead = false;
    s.resetting = false;
    s.resumedFromCp = false;
    s.done = false;
    s.reload = true;
    s.finger = 0;
    s.held = 0;
    s.injecting = false;
}

inline void loadIntoState(Macro const& m) {
    auto& s = st();
    s.list = m.inputs;
    s.speedEvents = m.speedEvents;
    s.listTps = clampTps(m.tps);
    s.baseSpeed = clampSpeed(m.speed);
    s.macroLevel = m.level;
}

inline void enterLevel(PlayLayer* layer, std::string const& level) {
    auto& s = st();

    bool same = !level.empty() && s.level == level;
    Mode keep = same ? s.mode : Mode::Off;

    s.layer = layer;
    s.on = true;
    s.level = level;

    s.tps = clampTps(Mod::get()->getSavedValue<uint32_t>("tps", MIN_TPS));
    s.slot = Mod::get()->getSavedValue<std::string>("slot", "default");
    s.speed = clampSpeed(Mod::get()->getSavedValue<float>("speed", 1.f));
    s.baseSpeed = s.speed;

    s.list.clear();
    s.speedEvents.clear();
    s.cps.clear();
    s.listTps = s.tps;
    s.live = 0;
    s.recFresh = false;
    s.macroLevel.clear();

    resetCounters();

    if (keep == Mode::Play) {
        Macro m;
        if (loadSlot(s.slot, m)) {
            loadIntoState(m);
            s.tps = s.listTps;
            s.speed = s.baseSpeed;
            Mod::get()->setSavedValue("tps", s.tps);
        }
        s.sync = 1;
    }
    else if (keep == Mode::Record) {
        s.recFresh = true;
        s.sync = 2;
    }
    else {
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
    s.accumulator = 0.0;
    s.done = false;
}

inline void onDeath(GJBaseGameLayer* gl) {
    auto& s = st();
    if (gl) releaseAll(gl);
    s.dead = true;
    s.finger = 0;
    s.accumulator = 0.0;
    if (s.mode == Mode::Record && !s.list.empty()) saveCurrent();
}

inline void sample(double realDt) {
    auto& s = st();
    s.measuredTimer += realDt;
    if (s.measuredTimer >= 0.25) {
        double v = (double)(s.tick - s.measuredAt) / s.measuredTimer;
        s.measured = (uint32_t)std::llround(std::max(0.0, v));
        s.measuredAt = s.tick;
        s.measuredTimer = 0.0;
    }
}

} // namespace bot

// ---------------------------------------------------------------------------
// ui toolkit
// ---------------------------------------------------------------------------

namespace ui {

inline void fitHeight(cocos2d::CCLabelBMFont* l, float px) {
    if (!l) return;
    float h = l->getContentSize().height;
    if (h > 0.f) l->setScale(px / h);
}

inline void fitWidth(cocos2d::CCLabelBMFont* l, float px) {
    if (!l) return;
    float w = l->getContentSize().width * l->getScale();
    if (w > px && w > 0.f) l->setScale(l->getScale() * px / w);
}

inline CCLabelBMFont* label(CCNode* parent, std::string const& text, float px, cocos2d::CCPoint pos,
                            char const* font = "bigFont.fnt",
                            cocos2d::CCPoint anchor = { 0.5f, 0.5f }) {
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
                                     cocos2d::ccColor3B col,
                                     std::function<void(CCMenuItemSpriteExtra*)> cb) {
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

inline void tint(CCMenuItemSpriteExtra* item, cocos2d::ccColor3B col) {
    if (!item) return;
    if (auto spr = typeinfo_cast<CCSprite*>(item->getNormalImage())) {
        spr->setColor(col);
    }
}

inline constexpr cocos2d::ccColor3B C_DARK  = { 46, 48, 58 };
inline constexpr cocos2d::ccColor3B C_MID   = { 62, 66, 80 };
inline constexpr cocos2d::ccColor3B C_GREEN = { 40, 150, 92 };
inline constexpr cocos2d::ccColor3B C_RED   = { 168, 62, 62 };
inline constexpr cocos2d::ccColor3B C_BLUE  = { 58, 96, 158 };

} // namespace ui

// ---------------------------------------------------------------------------
// forward declarations
// ---------------------------------------------------------------------------

void openMacroPopup();
void showTpsPrompt();
void refreshPanel();

namespace {

void setTpsValue(uint32_t v) {
    auto& s = bot::st();
    s.tps = bot::clampTps(v);
    Mod::get()->setSavedValue("tps", s.tps);
}

void restartAttempt() {
    if (auto pl = PlayLayer::get()) pl->resetLevel();
}

} // namespace

// ---------------------------------------------------------------------------
// pause panel
// ---------------------------------------------------------------------------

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
        float h = 196.f * m_k;

        this->setContentSize({ w, h });
        this->setAnchorPoint({ 0.f, 0.f });
        this->setPosition({ 12.f * m_k, 12.f * m_k });

        ui::card(this, { w, h }, { w * 0.5f, h * 0.5f }, { 14, 15, 20 }, 245);

        float pad = 11.f * m_k;
        float y = h - 15.f * m_k;
        float span = w - pad * 2.f - 4.f * m_k;

        // header -------------------------------------------------------------
        auto title = ui::label(this, "FermBot", 14.f * m_k, { pad, y }, "bigFont.fnt", { 0.f, 0.5f });
        float tx = pad + title->getContentSize().width * title->getScale() + 6.f * m_k;
        auto ver = ui::label(this, "v1.3.0", 9.f * m_k, { tx, y }, "chatFont.fnt", { 0.f, 0.5f });
        ver->setOpacity(120);

        m_dot = ui::label(this, "idle", 10.f * m_k, { w - pad, y }, "chatFont.fnt", { 1.f, 0.5f });
        m_dot->setOpacity(150);

        // mode row -----------------------------------------------------------
        y -= 21.f * m_k;
        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, y });
        this->addChild(menu);

        float bw = (w - pad * 2.f - 4.f * m_k) / 3.f;
        float bh = 19.f * m_k;
        float bx = pad;

        auto mkMode = [this, menu, bh, bw](std::string const& text, float x, bot::Mode mode) {
            auto item = ui::button(menu, text, bw, bh, 10.f * m_k, ui::C_DARK,
                [mode](CCMenuItemSpriteExtra*) { BotPanel::onMode(mode); });
            item->setPosition({ x + bw * 0.5f, 0.f });
            return item;
        };

        m_off  = mkMode("off",  bx, bot::Mode::Off);    bx += bw + 2.f * m_k;
        m_rec  = mkMode("rec",  bx, bot::Mode::Record); bx += bw + 2.f * m_k;
        m_play = mkMode("play", bx, bot::Mode::Play);

        // tps row ------------------------------------------------------------
        y -= 23.f * m_k;
        auto menuT = CCMenu::create();
        menuT->setPosition({ 0.f, y });
        this->addChild(menuT);

        auto minus = ui::button(menuT, "-", 19.f * m_k, 18.f * m_k, 12.f * m_k, ui::C_MID,
            [](CCMenuItemSpriteExtra*) {
                uint32_t t = bot::st().tps;
                setTpsValue(t > 240 ? std::max<uint32_t>(240, t / 2) : 240);
                refreshPanel();
            });
        minus->setPosition({ pad + 9.5f * m_k, 0.f });

        m_tps = ui::label(this, "240", 15.f * m_k, { pad + 19.f * m_k + span * 0.32f, y });

        auto plus = ui::button(menuT, "+", 19.f * m_k, 18.f * m_k, 12.f * m_k, ui::C_MID,
            [](CCMenuItemSpriteExtra*) {
                uint32_t t = bot::st().tps;
                setTpsValue(std::min<uint32_t>(t * 2, 4000));
                refreshPanel();
            });
        plus->setPosition({ pad + 19.f * m_k + span * 0.64f, 0.f });

        auto set = ui::button(menuT, "set", 30.f * m_k, 18.f * m_k, 10.f * m_k, ui::C_BLUE,
            [](CCMenuItemSpriteExtra*) { showTpsPrompt(); });
        set->setPosition({ w - pad - 15.f * m_k, 0.f });

        // speed row ----------------------------------------------------------
        y -= 22.f * m_k;
        auto menuS = CCMenu::create();
        menuS->setPosition({ 0.f, y });
        this->addChild(menuS);

        float sw = (w - pad * 2.f - 3.f * m_k) / 4.f;

        auto mkSpeed = [this, menuS, sw, pad](std::string const& text, float x, float mult) {
            auto item = ui::button(menuS, text, sw, 16.f * m_k, 9.f * m_k, ui::C_MID,
                [mult](CCMenuItemSpriteExtra*) {
                    bot::setSpeedLive(mult);
                    Mod::get()->setSavedValue("speed", bot::st().speed);
                    refreshPanel();
                });
            item->setPosition({ x + sw * 0.5f, 0.f });
            return item;
        };

        mkSpeed("0.25", pad, 0.25f);
        mkSpeed("0.5",  pad + sw + 1.f * m_k, 0.5f);
        mkSpeed("1x",   pad + (sw + 1.f * m_k) * 2.f, 1.f);
        mkSpeed("2x",   pad + (sw + 1.f * m_k) * 3.f, 2.f);

        // status -------------------------------------------------------------
        y -= 14.f * m_k;
        m_slot = ui::label(this, "", 9.f * m_k, { pad, y }, "chatFont.fnt", { 0.f, 0.5f });
        m_slot->setOpacity(165);

        y -= 11.f * m_k;
        m_info = ui::label(this, "", 9.f * m_k, { pad, y }, "chatFont.fnt", { 0.f, 0.5f });
        m_info->setOpacity(120);

        // bottom -------------------------------------------------------------
        auto menu3 = CCMenu::create();
        menu3->setPosition({ 0.f, 0.f });
        this->addChild(menu3);

        float fw = (w - pad * 2.f - 6.f * m_k) * 0.56f;
        auto macros = ui::button(menu3, "macros", fw, 20.f * m_k, 11.f * m_k, ui::C_MID,
            [](CCMenuItemSpriteExtra*) { openMacroPopup(); });
        macros->setPosition({ pad + fw * 0.5f, pad + 10.f * m_k });

        float rw = w - pad * 2.f - fw - 6.f * m_k;
        auto reset = ui::button(menu3, "reset", rw, 20.f * m_k, 11.f * m_k, ui::C_DARK,
            [](CCMenuItemSpriteExtra*) {
                if (auto pl = PlayLayer::get()) {
                    auto& s = bot::st();
                    bot::releaseAll(static_cast<GJBaseGameLayer*>(pl));
                    s.list.clear();
                    s.speedEvents.clear();
                    s.cps.clear();
                    s.live = 0;
                    s.idx = 0;
                    s.speedIdx = 0;
                    s.recFresh = false;
                    s.mode = bot::Mode::Off;
                    s.baseSpeed = s.speed;
                    pl->resetLevel();
                }
                refreshPanel();
            });
        reset->setPosition({ pad + fw + 6.f * m_k + rw * 0.5f, pad + 10.f * m_k });

        refresh();
        return true;
    }

    static void onMode(bot::Mode mode) {
        auto& s = bot::st();
        auto pl = PlayLayer::get();
        auto gl = pl ? static_cast<GJBaseGameLayer*>(pl) : nullptr;
        bot::Tick progressed = s.tick;

        if (s.mode == mode) {
            bot::stop(gl);
            refreshPanel();
            return;
        }

        if (gl) bot::releaseAll(gl);

        if (mode == bot::Mode::Off) {
            bot::stop(gl);
            refreshPanel();
            return;
        }

        if (mode == bot::Mode::Record) {
            s.mode = mode;
            s.list.clear();
            s.speedEvents.clear();
            s.live = 0;
            s.idx = 0;
            s.speedIdx = 0;
            s.tick = 0;
            s.step = 0;
            s.dead = false;
            s.done = false;
            s.recFresh = false;
            s.listTps = s.tps;
            s.baseSpeed = s.speed;
            s.macroLevel = s.level;
            s.sync = 2;
        }
        else {
            if (s.list.empty()) {
                bot::Macro m;
                if (bot::loadSlot(s.slot, m)) bot::loadIntoState(m);
            }
            if (s.list.empty()) {
                Notification::create("nothing to play", NotificationIcon::Error)->show();
                s.mode = bot::Mode::Off;
                refreshPanel();
                return;
            }
            if (!s.macroLevel.empty() && s.macroLevel != s.level) {
                Notification::create("warning: macro was recorded on another level",
                                     NotificationIcon::Warning)->show();
            }

            s.mode = mode;
            s.idx = 0;
            s.speedIdx = 0;
            s.tick = 0;
            s.step = 0;
            s.done = false;
            s.dead = false;
            s.recFresh = false;
            s.sync = 1;
            s.tps = bot::clampTps(s.listTps);
            s.speed = s.baseSpeed;
            Mod::get()->setSavedValue("tps", s.tps);
        }

        s.reload = true;
        s.accumulator = 0.0;

        // macro is indexed from the attempt start
        if (progressed > 2) restartAttempt();
        refreshPanel();
    }

    void tick(float) { refresh(); }

    void refresh() {
        auto& s = bot::st();
        if (!m_tps) return;

        ui::tint(m_off,  s.mode == bot::Mode::Off ? ui::C_MID : ui::C_DARK);
        ui::tint(m_rec,  s.mode == bot::Mode::Record ? ui::C_RED : ui::C_DARK);
        ui::tint(m_play, s.mode == bot::Mode::Play ? ui::C_GREEN : ui::C_DARK);

        m_tps->setString(std::to_string(s.tps).c_str());
        ui::fitHeight(m_tps, 15.f * m_k);
        ui::fitWidth(m_tps, 60.f * m_k);

        float maxW = this->getContentSize().width - 22.f * m_k;

        m_slot->setString(("slot " + s.slot + "  |  " + std::to_string(s.list.size()) + " inputs").c_str());
        ui::fitHeight(m_slot, 9.f * m_k);
        ui::fitWidth(m_slot, maxW);

        char buf;
        std::snprintf(buf, sizeof(buf), "real %u tps  |  %.2fx", s.measured, (double)s.speed);
        std::string info = buf;

        if (s.mode == bot::Mode::Play) {
            info += "  |  " + std::to_string(s.idx) + "/" + std::to_string(s.list.size());
        }
        if (s.mode == bot::Mode::Play && s.done) info += "  |  done";
        if (s.overloaded) info += "  |  lag";
        if (s.dead) info += "  |  dead";
        if (bot::Writer::get().busy()) info += "  |  saving";

        m_info->setString(info.c_str());
        ui::fitHeight(m_info, 9.f * m_k);
        ui::fitWidth(m_info, maxW);

        m_dot->setString(bot::modeName(s.mode));
        m_dot->setColor(s.mode == bot::Mode::Off ? cocos2d::ccColor3B{ 150, 150, 150 }
                      : s.mode == bot::Mode::Record ? cocos2d::ccColor3B{ 255, 120, 120 }
                                                    : cocos2d::ccColor3B{ 120, 255, 170 });
    }

private:
    float m_k = 1.f;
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

        auto input = TextInput::create(w * 0.62f, "240 - 20000", "chatFont.fnt");
        input->setString(std::to_string(bot::st().tps).c_str());
        input->setMaxCharCount(5);
        input->setPosition({ w * 0.5f, h * 0.56f });
        m_mainLayer->addChild(input);

        auto menu = CCMenu::create();
        menu->setPosition({ w * 0.5f, h * 0.26f });
        m_mainLayer->addChild(menu);

        ui::button(menu, "apply", 74.f, 24.f, 12.f, ui::C_BLUE,
            [this, input](CCMenuItemSpriteExtra*) {
                long v = std::atol(input->getString().c_str());
                if (v < (long)bot::MIN_TPS) v = bot::MIN_TPS;
                if (v > (long)bot::MAX_TPS) v = bot::MAX_TPS;
                setTpsValue((uint32_t)v);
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
    if (auto panel = typeinfo_cast<BotPanel*>(scene->getChildByIDRecursive("fermbot-panel"))) {
        panel->refresh();
    }
}

// ---------------------------------------------------------------------------
// macro browser
// ---------------------------------------------------------------------------

class MacroPopup : public Popup {
public:
    static MacroPopup* create() {
        auto win = CCDirector::get()->getWinSize();
        auto p = new MacroPopup();
        if (p && p->init(std::min(342.f, win.width - 16.f),
                         std::min(236.f, win.height - 16.f))) {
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

        m_page = ui::label(m_mainLayer, "", 9.f * m_k,
                           { w - 14.f * m_k, h - 26.f * m_k },
                           "chatFont.fnt", { 1.f, 0.5f });
        m_page->setOpacity(130);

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

        auto save = ui::button(menu, "save", 62.f * m_k, bh, px, ui::C_GREEN,
            [this](CCMenuItemSpriteExtra*) {
                auto& s = bot::st();
                std::string name = m_input->getString();
                if (name.empty()) name = "default";
                s.slot = name;
                Mod::get()->setSavedValue<std::string>("slot", s.slot);
                bot::saveCurrent();
                Notification::create(
                    "saved " + std::to_string(s.list.size()) + " inputs to " + name,
                    NotificationIcon::Success)->show();
                this->rebuild();
                refreshPanel();
            });
        save->setPosition({ w * 0.60f, py });

        auto prev = ui::button(menu, "<", 22.f * m_k, bh, px, ui::C_MID,
            [this](CCMenuItemSpriteExtra*) {
                if (m_cur > 0) { --m_cur; this->rebuild(); }
            });
        prev->setPosition({ w * 0.74f, py });

        auto next = ui::button(menu, ">", 22.f * m_k, bh, px, ui::C_MID,
            [this](CCMenuItemSpriteExtra*) { ++m_cur; this->rebuild(); });
        next->setPosition({ w * 0.855f, py });

        auto close = ui::button(menu, "x", 22.f * m_k, bh, px, ui::C_RED,
            [this](CCMenuItemSpriteExtra*) { this->onClose(nullptr); });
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

        m_page->setString(("page " + std::to_string(m_cur + 1) + "/" + std::to_string(pages)).c_str());

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        m_list->addChild(menu);

        if (slots.empty()) {
            auto l = ui::label(m_list, "no macros yet - record one first", 10.f * k,
                               { m_w * 0.5f, (top + bottom) * 0.5f }, "chatFont.fnt");
            l->setOpacity(140);
            return;
        }

        for (int i = 0; i < perPage; ++i) {
            int idx = m_cur * perPage + i;
            if (idx >= (int)slots.size()) break;

            std::string name = slots[idx].first;
            auto count = slots[idx].second;
            float y = top - rowH * (i + 0.5f);

            auto bg = NineSlice::createWithSpriteFrameName("GJ_square01.png", { 10.f, 10.f, 10.f, 10.f });
            bg->setContentSize({ m_w - 22.f * k, rowH - 2.f * k });
            bg->setColor(i % 2 ? cocos2d::ccColor3B{ 30, 32, 40 }
                               : cocos2d::ccColor3B{ 40, 43, 54 });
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
            cnt->setPosition({ bg->getContentSize().width - 34.f * k,
                               bg->getContentSize().height * 0.5f });
            cnt->setOpacity(140);
            bg->addChild(cnt);

            auto item = CCMenuItemExt::createSpriteExtra(bg,
                [this, name](CCMenuItemSpriteExtra*) { this->load(name); });
            item->setPosition({ m_w * 0.5f, y });
            menu->addChild(item);

            auto del = ui::button(menu, "x", 16.f * k, 16.f * k, 9.f * k, ui::C_RED,
                [this, name](CCMenuItemSpriteExtra*) {
                    std::error_code ec;
                    fs::remove(bot::macroPath(name), ec);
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
        bot::loadIntoState(m);

        s.slot = name;
        s.idx = 0;
        s.speedIdx = 0;
        s.tick = 0;
        s.step = 0;
        s.done = false;
        s.dead = false;
        s.sync = 1;
        s.reload = true;
        s.tps = bot::clampTps(m.tps);
        s.speed = s.baseSpeed;
        s.accumulator = 0.0;

        Mod::get()->setSavedValue("tps", s.tps);
        Mod::get()->setSavedValue<std::string>("slot", s.slot);

        if (!m.level.empty() && m.level != s.level) {
            Notification::create("loaded " + name + " (recorded on another level)",
                                 NotificationIcon::Warning)->show();
        }
        else {
            Notification::create("loaded " + name + " (" + std::to_string(m.inputs.size()) + ")",
                                 NotificationIcon::Success)->show();
        }

        this->rebuild();
        refreshPanel();
    }

private:
    float m_w = 0.f;
    float m_h = 0.f;
    float m_k = 1.f;
    int m_cur = 0;
    cocos2d::CCNode* m_list = nullptr;
    TextInput* m_input = nullptr;
    cocos2d::CCLabelBMFont* m_page = nullptr;
};

void openMacroPopup() {
    MacroPopup::create();
}

// ---------------------------------------------------------------------------
// PlayLayer — the ONLY fixed-step driver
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

        bot::enterLevel(this, id);
        return true;
    }

    ~BotPlayLayer() {
        auto& s = bot::st();
        if (s.layer == this) {
            if (s.mode == bot::Mode::Record && !s.list.empty()) bot::saveCurrent();
            s.layer = nullptr;
            s.on = false;
            s.dead = false;
            s.resetting = false;
            s.inFixedUpdate = false;
            s.injecting = false;
        }
    }

    // -----------------------------------------------------------------------
    // fixed-step driver: scales the time reaching the whole PlayLayer subtree
    // (player, particles, actions, animations, camera) and never touches the
    // pause menu, which lives outside PlayLayer.
    // -----------------------------------------------------------------------
    void update(float dt) {
        auto& s = bot::st();

        bool ours = s.on && s.mode != bot::Mode::Off && s.layer == this;

        // a step we are already driving: pass straight through
        if (!ours || s.inFixedUpdate) {
            PlayLayer::update(dt);
            return;
        }

        // pause / death / reset: normal game time, no macro advance
        if (m_isPaused || s.dead || s.resetting) {
            PlayLayer::update(dt);
            return;
        }

        if (!(dt > 0.f) || !std::isfinite(dt)) {
            PlayLayer::update(dt);
            return;
        }

        s.tps = bot::clampTps(s.tps);
        s.speed = bot::clampSpeed(s.speed);

        const double step = 1.0 / (double)s.tps;

        // speed scales the *time*, never the step size
        s.accumulator += (double)dt * (double)s.speed;

        if (s.accumulator > bot::MAX_BACKLOG_SECONDS) {
            s.accumulator = bot::MAX_BACKLOG_SECONDS;
        }

        uint32_t n = 0;

        while (s.accumulator >= step && n < bot::MAX_STEPS_PER_FRAME) {
            if (!s.on || s.layer != this || s.dead || s.resetting) {
                s.accumulator = 0.0;
                break;
            }

            s.inFixedUpdate = true;
            PlayLayer::update((float)step);
            s.inFixedUpdate = false;

            s.accumulator -= step;
            ++n;
        }

        // backlog is kept, never dropped
        s.overloaded = s.accumulator >= step;

        bot::sample((double)dt);
    }

    void resetLevel() {
        auto& s = bot::st();

        s.resetting = true;

        s.tick = 0;
        s.step = 0;
        s.measuredAt = 0;
        s.measuredTimer = 0.0;
        s.measured = 0;
        s.accumulator = 0.0;
        s.overloaded = false;
        s.done = false;
        s.dead = false;
        s.finger = 0;
        s.held = 0;
        s.reload = true;
        s.resumedFromCp = false;

        // a fresh run from tick 0: checkpoints of the previous run are stale
        s.cps.clear();

        PlayLayer::resetLevel();

        s.resetting = false;

        if (s.mode == bot::Mode::Record) {
            s.recFresh = true;
            s.live = 0;
            s.idx = s.list.size();
            s.speedIdx = s.speedEvents.size();
            s.sync = 2;
        }
        else if (s.mode == bot::Mode::Play) {
            if (!s.resumedFromCp) {
                s.idx = 0;
                s.speedIdx = 0;
                s.speed = s.baseSpeed;
            }
            s.done = false;
            s.sync = 1;
        }
        else {
            s.sync = 2;
        }

        s.resumedFromCp = false;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        auto& s = bot::st();

        bool armed = (s.mode == bot::Mode::Record || s.mode == bot::Mode::Play);
        bool ignore = s.resetting || s.dead || s.layer != this;

        PlayLayer::destroyPlayer(player, object);

        if (armed && !ignore) bot::onDeath(this);
    }

    void storeCheckpoint(CheckpointObject* cp) {
        if (cp) bot::st().cps[(intptr_t)cp] = bot::nowStep();
        PlayLayer::storeCheckpoint(cp);
    }

    void loadFromCheckpoint(CheckpointObject* cp) {
        auto& s = bot::st();

        if (cp && s.on && s.mode != bot::Mode::Off) {
            auto it = s.cps.find((intptr_t)cp);
            bot::Tick at = it != s.cps.end() ? it->second : 0;
            if (!s.resetting && at > s.step) at = s.step;

            s.resumedFromCp = true;
            s.dead = false;
            s.recFresh = false;

            if (s.mode == bot::Mode::Record) {
                bot::truncateFrom(at);
                s.idx = s.list.size();
                s.speedIdx = s.speedEvents.size();
            }
            else {
                s.idx = bot::lowerBound(at);
                s.speed = bot::speedAt(at);
                s.speedIdx = bot::speedUpperBound(at);
            }

            s.tick = at;
            s.step = at;
            s.accumulator = 0.0;
            s.done = false;
            s.reload = true;
            s.sync = (s.mode == bot::Mode::Play) ? 1 : 2;
        }

        PlayLayer::loadFromCheckpoint(cp);
    }
};

// ---------------------------------------------------------------------------
// GJBaseGameLayer — macro ticks + input capture only. No fixed stepping here.
// ---------------------------------------------------------------------------

class $modify(BotBaseLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        // original first: an injected press is then consumed on the next tick,
        // exactly like a real key press captured during recording
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        auto& s = bot::st();

        bool active = s.on && s.mode != bot::Mode::Off && !s.dead && !s.resetting &&
                      s.inFixedUpdate && bot::isCurrent(this);

        // a half tick is not a macro tick
        if (!active || isHalfTick) return;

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
                bot::applyMask(this, s.list[s.idx].mask);
                ++s.idx;
            }

            if (s.idx >= s.list.size() && !s.done) {
                s.done = true;
                bot::applyMask(this, s.finger);
                s.sync = 0;
            }
        }

        ++s.tick;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        auto& s = bot::st();

        if (s.on && !s.injecting && button >= 0 && button < 4 && bot::isCurrent(this)) {
            uint8_t bit = (uint8_t)(1u << (button + (isPlayer1 ? 0 : 4)));
            if (down) s.finger |= bit;
            else s.finger &= (uint8_t)~bit;

            if (s.mode == bot::Mode::Record) {
                if (!s.dead && !s.resetting) {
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

// ---------------------------------------------------------------------------
// pause layer
// ---------------------------------------------------------------------------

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
