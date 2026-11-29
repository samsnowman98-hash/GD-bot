#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <string_view>
#include <iterator>
#include <unordered_map>
#include <vector>
using namespace geode::prelude;
namespace bot {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
enum class Mode { Off, Record, Play };
constexpr uint32_t presets[]{60, 120, 240, 480, 960, 1000, 1440, 2000, 3000, 4000};
constexpr uint32_t limit = 10'000'000;
struct Input {
    uint32_t step;
    uint8_t button;
    bool down, p1;
    uint8_t held;
};
struct State {
    Mode mode = Mode::Off;
    uint32_t step = 0, tps = 240, measured = 0, ticks = 0;
    double remainder = 0;
    float recordSpeed = 1.f;
    std::vector<Input> macro;
    size_t idx = 0;
    uint8_t finger = 0, gameHeld = 0;
    bool sync = false, injecting = false, frozen = false, panelOpen = false, explicitRestart = false,
         loadedCP = false, handoff = false;
    unsigned resetDepth = 0;
    Clock::time_point until{}, measuredFrom = Clock::now();
    std::unordered_map<CheckpointObject *, uint32_t> checkpoints;
    std::string level, slot = "default";
};
State s;
uint8_t bit(bool p1, int b) { return b >= 0 && b < 4 ? uint8_t(1u << ((p1 ? 0 : 4) + b)) : 0; }
uint8_t change(uint8_t mask, uint8_t b, bool down) { return down ? mask | b : mask & ~b; }
uint8_t before(size_t i) { return i ? s.macro[i - 1].held : 0; }
void push(uint8_t b, bool down, bool p1) {
    auto m = before(s.macro.size()), next = change(m, bit(p1, b), down);
    if (next != m && s.macro.size() < limit)
        s.macro.push_back({s.step, b, down, p1, next});
}
void apply(GJBaseGameLayer *gl, uint8_t target, bool force = false) {
    bool old = s.injecting;
    s.injecting = true;
    for (bool down : {false, true})
        for (bool p1 : {true, false})
            for (int b = 0; b < 4; ++b) {
                auto m = bit(p1, b);
                if ((force && !down) || (bool(target & m) == down && bool(s.gameHeld & m) != down)) {
                    gl->handleButton(down, b, p1);
                    s.gameHeld = change(s.gameHeld, m, down);
                }
            }
    s.injecting = old;
}
void finishGrace() {
    if (!s.frozen)
        return;
    for (bool p1 : {true, false})
        for (int b = 0; b < 4; ++b)
            push(b, bool(s.finger & bit(p1, b)), p1);
    s.frozen = false;
}
void seek(uint32_t step) {
    s.step = step;
    s.idx = std::lower_bound(s.macro.begin(), s.macro.end(), step,
                             [](auto const &e, auto n) { return e.step < n; }) -
            s.macro.begin();
    s.sync = true;
    s.handoff = false;
    s.remainder = 0;
    if (s.mode == Mode::Record) {
        s.macro.resize(s.idx);
        s.frozen = true;
        s.until = Clock::now() + std::chrono::milliseconds(150);
    }
}
void replay(GJBaseGameLayer *gl) {
    if (s.handoff) {
        apply(gl, s.finger);
        s.handoff = false;
        return;
    }
    if (s.sync) {
        apply(gl, before(s.idx));
        s.sync = false;
    }
    while (s.idx < s.macro.size() && s.macro[s.idx].step <= s.step) {
        apply(gl, s.macro[s.idx++].held);
        if (s.idx == s.macro.size())
            s.handoff = true;
    }
}
void resetMeasure() {
    s.ticks = 0;
    s.measuredFrom = Clock::now();
}
void count() {
    ++s.ticks;
    double d = std::chrono::duration<double>(Clock::now() - s.measuredFrom).count();
    if (d >= .5) {
        s.measured = uint32_t(s.ticks / d + .5);
        resetMeasure();
    }
}
std::string clean(std::string n) {
    n.erase(std::remove_if(n.begin(), n.end(),
                           [](unsigned char c) {
                               return !(c < 128 && (std::isalnum(c) || c == ' ' || c == '_' ||
                                                    c == '-' || c == '.'));
                           }),
            n.end());
    n.erase(0, n.find_first_not_of(" ."));
    if (n.size() > 64)
        n.resize(64);
    n.erase(n.find_last_not_of(" .") + 1);
    return n;
}
bool valid(std::string const &n) { return !n.empty() && n == clean(n) && n.find("..") == n.npos; }
fs::path root() { return Mod::get()->getSaveDir() / "macros"; }
fs::path dir() { return root() / s.level; }
fs::path path(std::string const &n) { return dir() / (n + ".gdbm"); }
void put(char *p, uint32_t x) {
    for (int i = 0; i < 4; ++i)
        p[i] = char(x >> (8 * i));
}
uint32_t get(char const *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i)
        v |= uint32_t(uint8_t(p[i])) << (8 * i);
    return v;
}
struct Header {
    uint32_t n, tps;
};
std::optional<Header> header(std::ifstream &f, uintmax_t bytes) {
    char h[16]{};
    if (!f.read(h, 12) || std::string_view(h, 4) != "GDBM")
        return {};
    auto v = get(h + 4), n = get(h + 8);
    if (v < 1 || v > 3 || n > limit || bytes != (v == 1 ? 12u : 16u) + 6ull * n)
        return {};
    if (v != 1 && !f.read(h + 12, 4))
        return {};
    auto t = v == 1 ? 240 : get(h + 12);
    return Header{n, t >= 1 && t <= 100000 ? t : 240};
}
struct Job {
    fs::path dst;
    std::vector<Input> events;
    uint32_t tps;
};
bool write(Job const &j) {
    std::error_code ec;
    fs::create_directories(j.dst.parent_path(), ec);
    if (ec)
        return false;
    auto tmp = j.dst;
    tmp += ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    char h[16] = {'G', 'D', 'B', 'M'};
    put(h + 4, 3);
    put(h + 8, uint32_t(j.events.size()));
    put(h + 12, j.tps);
    f.write(h, 16);
    for (auto const &e : j.events) {
        char a[6];
        put(a, e.step);
        a[4] = char(e.button);
        a[5] = char(e.down | (e.p1 << 1));
        f.write(a, 6);
    }
    f.close();
    if (f)
        fs::rename(tmp, j.dst, ec);
    if (f && !ec)
        return true;
    fs::remove(tmp, ec);
    return false;
}
class Writer {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Job> jobs;
    bool active = false, closing = false;
    std::thread worker;
    void run() {
        std::unique_lock lk(mu);
        for (;;) {
            cv.wait(lk, [&] { return closing || !jobs.empty(); });
            if (jobs.empty())
                return;
            Job j = std::move(jobs.front());
            jobs.pop_front();
            active = true;
            lk.unlock();
            try {
                if (!write(j))
                    log::error("GDBot: failed to save {}", j.dst.filename().string());
            } catch (...) {
                log::error("GDBot: save failed");
            }
            lk.lock();
            active = false;
            cv.notify_all();
        }
    }

  public:
    Writer() : worker([this] { run(); }) {}
    ~Writer() {
        {
            std::lock_guard lk(mu);
            closing = true;
        }
        cv.notify_all();
        worker.join();
    }
    void add(Job j) {
        std::lock_guard lk(mu);
        auto it = std::find_if(jobs.begin(), jobs.end(), [&](auto const &x) { return x.dst == j.dst; });
        if (it == jobs.end())
            jobs.emplace_back(std::move(j));
        else
            *it = std::move(j);
        cv.notify_all();
    }
    bool busy() {
        std::lock_guard lk(mu);
        return active || !jobs.empty();
    }
    void wait() {
        std::unique_lock lk(mu);
        cv.wait(lk, [&] { return !active && jobs.empty(); });
    }
};
Writer &writer() {
    static Writer w;
    return w;
}
void save() {
    if (!s.level.empty() && valid(s.slot))
        writer().add({path(s.slot), s.macro, s.tps});
}
void stop() {
    if (s.mode == Mode::Record) {
        finishGrace();
        s.mode = Mode::Off;
        save();
    }
}
bool load(std::string name) {
    if (!valid(name))
        return false;
    writer().wait();
    auto p = path(name);
    std::error_code ec;
    auto bytes = fs::file_size(p, ec);
    if (ec)
        return false;
    std::ifstream f(p, std::ios::binary);
    auto h = header(f, bytes);
    if (!h)
        return false;
    std::vector<Input> events;
    events.reserve(h->n);
    uint32_t last = 0;
    uint8_t mask = 0;
    for (uint32_t i = 0; i < h->n; ++i) {
        char a[6];
        if (!f.read(a, 6))
            return false;
        auto step = get(a);
        uint8_t b = a[4], flags = a[5];
        if (step < last || b > 3 || flags > 3)
            return false;
        last = step;
        bool down = flags & 1, p1 = flags & 2;
        auto next = change(mask, bit(p1, b), down);
        if (mask != next)
            events.push_back({step, b, down, p1, next});
        mask = next;
    }
    s.macro = std::move(events);
    s.slot = std::move(name);
    s.tps = h->tps;
    s.idx = 0;
    s.sync = true;
    return true;
}
struct Slot {
    std::string name;
    Header h;
};
std::vector<Slot> slots() {
    std::vector<Slot> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir(), ec), end; !ec && it != end; it.increment(ec)) {
        auto p = it->path();
        auto n = p.stem().string();
        if (p.extension() != ".gdbm" || !valid(n))
            continue;
        std::error_code err;
        auto bytes = it->file_size(err);
        if (err)
            continue;
        std::ifstream f(p, std::ios::binary);
        if (auto h = header(f, bytes))
            out.push_back({n, *h});
    }
    std::sort(out.begin(), out.end(), [](auto const &a, auto const &b) { return a.name < b.name; });
    return out;
}
void enter(GJGameLevel *l) {
    s = State{};
    int id = l ? l->m_levelID.value() : 0;
    std::string n = l ? std::string(l->m_levelName) : "";
    for (auto &c : n)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_')
            c = '_';
    s.level = id > 0 ? std::to_string(id) : "local_" + (n.empty() ? "unnamed" : n.substr(0, 48));
    std::error_code ec;
    auto old = root() / (s.level + ".gdbm");
    if (fs::exists(old, ec) && !fs::exists(path("default"), ec)) {
        fs::create_directories(dir(), ec);
        if (!ec)
            fs::rename(old, path("default"), ec);
    }
    load("default");
}
bool isActiveLayer(GJBaseGameLayer const *layer, PlayLayer const *active = PlayLayer::get()) {
    return active && layer == static_cast<GJBaseGameLayer const *>(active);
}
void later(std::function<void()> fn) {
    Loader::get()->queueInMainThread([fn = std::move(fn)] { fn(); });
}
void alert(std::string const &msg) { FLAlertLayer::create("GD Bot", msg, "OK")->show(); }
}
class $modify(BotBaseLayer, GJBaseGameLayer) {
    void update(float dt) {
        auto &s = bot::s;
        if (bot::isActiveLayer(this) && s.mode == bot::Mode::Record) {
            if (s.frozen && bot::Clock::now() < s.until)
                return;
            dt *= s.recordSpeed;
        }
        GJBaseGameLayer::update(dt);
    }
    double getModifiedDelta(float dt) {
        auto d = GJBaseGameLayer::getModifiedDelta(dt);
        auto &s = bot::s;
        if (!bot::isActiveLayer(this) || s.mode == bot::Mode::Off || !(d > 0.) || !std::isfinite(d))
            return d;
        double total = d + s.remainder, ticks = std::floor(total * s.tps);
        if (ticks < 1 || ticks > 64) {
            s.remainder = 0;
            return total;
        }
        double emitted = ticks / s.tps;
        s.remainder = total - emitted;
        return emitted;
    }
    void processCommands(float dt, bool half, bool last) {
        auto &s = bot::s;
        auto pl = PlayLayer::get();
        bool running = bot::isActiveLayer(this, pl) && !pl->m_isPaused;
        if (running && s.mode == bot::Mode::Record && s.frozen && bot::Clock::now() >= s.until) {
            bot::finishGrace();
            bot::apply(this, s.finger, true);
        }
        if (running && s.mode == bot::Mode::Play)
            bot::replay(this);
        GJBaseGameLayer::processCommands(dt, half, last);
        if (running) {
            ++s.step;
            bot::count();
        }
    }
    void handleButton(bool down, int button, bool p1) {
        auto &s = bot::s;
        auto b = bot::bit(p1, button);
        if (bot::isActiveLayer(this) && b && !s.injecting) {
            if (!s.resetDepth) {
                s.finger = bot::change(s.finger, b, down);
                if (s.mode == bot::Mode::Play && (s.idx < s.macro.size() || s.sync || s.handoff))
                    return;
                if (s.mode == bot::Mode::Record) {
                    if (s.frozen)
                        return;
                    bot::push(uint8_t(button), down, p1);
                }
            }
            s.gameHeld = bot::change(s.gameHeld, b, down);
        }
        GJBaseGameLayer::handleButton(down, button, p1);
    }
};
class $modify(BotPlayLayer, PlayLayer) {
    bool init(GJGameLevel *level, bool replay, bool skip) {
        if (!PlayLayer::init(level, replay, skip))
            return false;
        bot::enter(level);
        return true;
    }
    void resetLevel() {
        auto &s = bot::s;
        bool outer = s.resetDepth++ == 0;
        if (outer)
            s.loadedCP = false;
        PlayLayer::resetLevel();
        --s.resetDepth;
        if (outer && !s.loadedCP) {
            if (!m_isPracticeMode && !s.explicitRestart)
                bot::stop();
            s.checkpoints.clear();
            s.gameHeld = 0;
            bot::seek(0);
        }
    }
    void resetLevelFromStart() {
        auto &s = bot::s;
        ++s.resetDepth;
        PlayLayer::resetLevelFromStart();
        --s.resetDepth;
        s.checkpoints.clear();
        s.gameHeld = 0;
        bot::seek(0);
    }
    void storeCheckpoint(CheckpointObject *cp) {
        PlayLayer::storeCheckpoint(cp);
        if (cp)
            bot::s.checkpoints[cp] = bot::s.step;
    }
    void loadFromCheckpoint(CheckpointObject *cp) {
        auto &s = bot::s;
        ++s.resetDepth;
        PlayLayer::loadFromCheckpoint(cp);
        --s.resetDepth;
        s.loadedCP = true;
        auto it = s.checkpoints.find(cp);
        bot::seek(it == s.checkpoints.end() ? 0 : it->second);
        if (s.mode == bot::Mode::Play)
            bot::apply(this, bot::before(s.idx), true);
    }
    void levelComplete() {
        bot::stop();
        PlayLayer::levelComplete();
    }
    void onQuit() {
        bot::stop();
        bot::writer().wait();
        bot::s.mode = bot::Mode::Off;
        PlayLayer::onQuit();
    }
};
namespace bot {
using Click = std::function<void()>;
CCMenuItemSpriteExtra *button(CCMenu *menu, std::string text, float x, float y, Click fn,
                              bool selected = false) {
    auto spr = ButtonSprite::create(text.c_str(), "bigFont.fnt",
                                    selected ? "GJ_button_01.png" : "GJ_button_04.png", .7f);
    spr->setScale(.6f);
    auto b = CCMenuItemExt::createSpriteExtra(spr, [fn = std::move(fn)](auto *) { fn(); });
    b->setPosition({x, y});
    menu->addChild(b);
    return b;
}
CCLabelBMFont *label(CCNode *node, float x, float y, float scale) {
    auto l = CCLabelBMFont::create("", "chatFont.fnt");
    l->setScale(scale);
    l->setPosition({x, y});
    node->addChild(l);
    return l;
}
void restart(PauseLayer *pause) {
    auto pl = PlayLayer::get();
    if (!pl || !pause)
        return;
    Ref<PlayLayer> level(pl);
    Ref<PauseLayer> menu(pause);
    later([level, menu] {
        if (PlayLayer::get() != level.operator->() || !menu->getParent() || !level->m_isPaused)
            return;
        s.explicitRestart = true;
        menu->onResume(nullptr);
        if (PlayLayer::get() == level.operator->())
            level->resetLevelFromStart();
        s.explicitRestart = false;
    });
}
class Prompt : public geode::Popup {
    TextInput *input = nullptr;
    bool init(bool numeric, std::function<void(std::string)> done) {
        float w = 340, h = numeric ? 164 : 132;
        if (!Popup::init(w, h))
            return false;
        setTitle(numeric ? "Custom TPS" : "Save current as...");
        input = TextInput::create(w - 42, numeric ? "1 - 100000" : "Slot name");
        if (numeric)
            input->setCommonFilter(CommonFilter::Uint);
        else
            input->setFilter("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 _-.");
        input->setMaxCharCount(numeric ? 6 : 64);
        input->setString(gd::string(numeric ? std::to_string(s.tps) : s.slot));
        input->setPosition({w / 2, h - 56});
        m_mainLayer->addChild(input);
        if (numeric) {
            int i = 0;
            for (uint32_t v : {60, 120, 240, 480, 1000, 2000, 4000, 10000}) {
                button(m_buttonMenu, std::to_string(v), 44.f + (i % 4) * 83, h - 88.f - (i / 4) * 25,
                       [this, v] { input->setString(gd::string(std::to_string(v))); });
                ++i;
            }
        }
        button(m_buttonMenu, "Cancel", w / 2 - 45, 22, [this] { onClose(nullptr); });
        button(m_buttonMenu, "OK", w / 2 + 45, 22, [this, done] {
            auto v = std::string(input->getString());
            onClose(nullptr);
            later([done, v] { done(v); });
        });
        return true;
    }

  public:
    static void open(bool numeric, std::function<void(std::string)> fn) {
        auto p = new Prompt;
        if (!p->init(numeric, std::move(fn))) {
            delete p;
            return;
        }
        p->autorelease();
        p->show();
        p->input->focus();
    }
};
class Macros : public geode::Popup {
    CCMenu *rows = nullptr;
    CCLabelBMFont *status = nullptr;
    CCLabelBMFont *pageText = nullptr;
    size_t page = 0;
    bool pending = false;
    std::function<void()> changed, restartLevel;
    void refresh() {
        rows->removeAllChildren();
        auto all = slots();
        auto pages = std::max<size_t>(1, (all.size() + 7) / 8);
        page = std::min(page, pages - 1);
        pageText->setString(fmt::format("Page {}/{}", page + 1, pages).c_str());
        pending = writer().busy();
        status->setString(fmt::format("{} | {} inp | {} TPS (measured {}){}", s.slot, s.macro.size(),
                                      s.tps, s.measured, pending ? " [saving...]" : "")
                              .c_str());
        for (size_t i = page * 8; i < std::min(all.size(), page * 8 + 8); ++i) {
            auto const &a = all[i];
            float y = m_size.height - 81.f - float(i % 8) * 20;
            auto l = label(rows, 16, y, .44f);
            l->setAnchorPoint({0, .5f});
            l->setString(fmt::format("{}{} ({} inp, {} tps)", a.name == s.slot ? "> " : "", a.name,
                                     a.h.n, a.h.tps)
                             .c_str());
            l->limitLabelWidth(m_size.width - 142, .44f, .15f);
            button(rows, "Load", m_size.width - 86, y, [this, n = a.name] {
                if (s.mode == Mode::Record) {
                    stop();
                    writer().wait();
                }
                if (!load(n)) {
                    alert("Cannot read macro.");
                    return;
                }
                auto cb = restartLevel;
                auto play = s.mode == Mode::Play;
                onClose(nullptr);
                if (play)
                    cb();
            });
            button(rows, "Del", m_size.width - 36, y, [this, n = a.name] {
                Ref<Macros> self(this);
                createQuickPopup("Delete macro", fmt::format("Delete '{}' ?", n), "No", "Yes",
                                 [self, n](FLAlertLayer *, bool yes) {
                                     if (!yes || !self->getParent())
                                         return;
                                     writer().wait();
                                     std::error_code ec;
                                     if (!fs::remove(path(n), ec)) {
                                         alert("Delete failed.");
                                         return;
                                     }
                                     if (s.slot == n)
                                         s.slot = "default";
                                     self->refresh();
                                 });
            });
        }
        if (all.empty())
            label(rows, m_size.width / 2, m_size.height / 2, .5f)
                ->setString("No saved macros for this level yet");
    }
    void tick(float) {
        if (pending != writer().busy())
            refresh();
    }
    void saveAs() {
        Ref<Macros> self(this);
        Prompt::open(false, [self](std::string raw) {
            if (!self->getParent())
                return;
            auto n = clean(raw);
            if (!valid(n)) {
                alert("Invalid slot name.");
                return;
            }
            auto commit = [self, n] {
                if (!self->getParent())
                    return;
                s.slot = n;
                save();
                self->refresh();
            };
            writer().wait();
            std::error_code ec;
            if (fs::exists(path(n), ec))
                createQuickPopup("Overwrite macro", fmt::format("Overwrite '{}' ?", n), "No", "Yes",
                                 [commit](FLAlertLayer *, bool yes) {
                                     if (yes)
                                         commit();
                                 });
            else
                commit();
        });
    }
    bool init() override {
        auto win = CCDirector::get()->getWinSize();
        float w = std::min(400.f, win.width - 12), h = std::min(275.f, win.height - 8);
        if (!Popup::init(w, h))
            return false;
        setTitle("GD Bot Macros");
        status = label(m_mainLayer, w / 2, h - 38, .45f);
        pageText = label(m_mainLayer, w / 2, h - 58, .5f);
        button(m_buttonMenu, "<", 28, h - 58, [this] {
            if (page)
                --page;
            refresh();
        });
        button(m_buttonMenu, ">", w - 28, h - 58, [this] {
            ++page;
            refresh();
        });
        rows = CCMenu::create();
        rows->setPosition({0, 0});
        m_mainLayer->addChild(rows);
        button(m_buttonMenu, "Save current as...", w / 2 - 55, 22, [this] { saveAs(); });
        button(m_buttonMenu, "Close", w / 2 + 74, 22, [this] { onClose(nullptr); });
        refresh();
        schedule(schedule_selector(Macros::tick), .12f);
        return true;
    }
    void onClose(CCObject *o) override {
        auto cb = std::move(changed);
        Popup::onClose(o);
        if (cb)
            cb();
    }

  public:
    static void open(Click change, Click restart) {
        auto p = new Macros;
        if (!p->init()) {
            delete p;
            return;
        }
        p->changed = std::move(change);
        p->restartLevel = std::move(restart);
        p->autorelease();
        p->show();
    }
};
}
class $modify(BotPauseLayer, PauseLayer) {
    struct Fields {
        CCMenu *panel = nullptr;
        CCLabelBMFont *info = nullptr;
        CCLabelBMFont *number = nullptr;
        CCMenuItemSpriteExtra *modes[3]{};
    };
    void refresh() {
        auto &s = bot::s;
        auto f = m_fields.operator->();
        f->panel->setVisible(s.panelOpen);
        f->number->setString(std::to_string(s.tps).c_str());
        char const *names[] = {"Off", "Record", "Play"};
        for (int i = 0; i < 3; ++i)
            f->modes[i]->setColor(i == int(s.mode) ? ccc3(120, 255, 140) : ccc3(255, 255, 255));
        f->info->setString(fmt::format("GD Bot: {}\nSlot: {} ({} inputs)\nTPS: {} (measured {})",
                                       names[int(s.mode)], s.slot, s.macro.size(), s.tps, s.measured)
                               .c_str());
    }
    void mode(bot::Mode next) {
        auto &s = bot::s;
        if (next == s.mode)
            return;
        if (next == bot::Mode::Play && s.macro.empty()) {
            bot::alert("Macro is empty.");
            return;
        }
        bot::stop();
        s.mode = next;
        s.frozen = false;
        s.sync = false;
        s.handoff = false;
        s.checkpoints.clear();
        s.remainder = 0;
        if (next == bot::Mode::Record) {
            s.recordSpeed = std::clamp(Mod::get()->getSettingValue<float>("record-speed"), .01f, 1.f);
            s.macro.clear();
        }
        if (next != bot::Mode::Off) {
            bot::seek(0);
            bot::restart(this);
        } else if (auto pl = PlayLayer::get())
            bot::apply(pl, s.finger);
        refresh();
    }
    void tps(uint32_t v) {
        bot::s.tps = v;
        bot::s.remainder = 0;
        bot::resetMeasure();
        refresh();
    }
    void customSetup() {
        PauseLayer::customSetup();
        float x = 90, y = CCDirector::get()->getWinSize().height * .68f;
        auto menu = CCMenu::create();
        menu->setPosition({0, 0});
        addChild(menu);
        bot::button(menu, "Bot", x, y, [this] {
            bot::s.panelOpen = !bot::s.panelOpen;
            refresh();
        });
        auto p = CCMenu::create();
        p->setPosition({0, 0});
        addChild(p);
        m_fields->panel = p;
        for (auto [m, text, offset] :
             {std::tuple{bot::Mode::Record, "Record", 1}, std::tuple{bot::Mode::Off, "Off", 2},
              std::tuple{bot::Mode::Play, "Play", 3}})
            m_fields->modes[int(m)] = bot::button(p, text, x, y - 23 * offset, [this, m] { mode(m); });
        bot::button(p, "-", x - 62, y - 92, [this] {
            auto &a = bot::presets;
            auto it = std::lower_bound(std::begin(a), std::end(a), bot::s.tps);
            tps(it == std::begin(a) ? a[0] : it[-1]);
        });
        bot::button(p, "+", x - 34, y - 92, [this] {
            auto &a = bot::presets;
            auto it = std::upper_bound(std::begin(a), std::end(a), bot::s.tps);
            tps(it == std::end(a) ? a[9] : *it);
        });
        m_fields->number = bot::label(p, x + 8, y - 92, .55f);
        bot::button(p, "Set", x + 58, y - 92, [this] {
            Ref<BotPauseLayer> self(this);
            bot::Prompt::open(true, [self](std::string n) {
                if (!self->getParent())
                    return;
                uint32_t v = 0;
                auto [end, ec] = std::from_chars(n.data(), n.data() + n.size(), v);
                if (ec != std::errc{} || end != n.data() + n.size() || v < 1 || v > 100000) {
                    bot::alert("Enter 1 - 100000.");
                    return;
                }
                self->tps(v);
            });
        });
        bot::button(p, "Macros...", x, y - 119, [this] {
            Ref<BotPauseLayer> self(this);
            bot::Macros::open(
                [self] {
                    if (self->getParent())
                        self->refresh();
                },
                [self] { bot::restart(self.operator->()); });
        });
        m_fields->info = bot::label(p, x, y - 148, .44f);
        refresh();
    }
    void onResume(CCObject *sender) {
        bot::resetMeasure();
        if (bot::s.frozen)
            bot::s.until = bot::Clock::now() + std::chrono::milliseconds(150);
        if (bot::s.mode == bot::Mode::Play && bot::s.idx < bot::s.macro.size())
            bot::s.sync = true;
        PauseLayer::onResume(sender);
    }
};
