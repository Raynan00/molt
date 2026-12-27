// Desk: a blank notepad that grows the widgets you turn out to need.
//
// Threads: the UI thread owns everything in App except the Supervisor, which is driven from one worker thread;
// the Observer has its own. Both report back through post().
#include "audio.hpp"
#include "brains.hpp"
#include "demo.hpp"
#include "spoken.hpp"
#include "ui.hpp"
#include "voice.hpp"

#include "json.hpp"  // molt's own

#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>

namespace fs = std::filesystem;

namespace {

constexpr UINT WM_POSTED = WM_APP + 1;

double clock_now() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
double unix_now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
std::string today() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char text[16];
    std::snprintf(text, sizeof text, "%04d-%02d-%02d", t.wYear, t.wMonth, t.wDay);
    return text;
}
std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
bool write_file(const fs::path& path, const std::string& text, bool durable = true) {  // all or nothing
    fs::path temporary = path;
    temporary += L".new";
    {
        std::ofstream out(temporary, std::ios::binary);
        out << text;
        if (!out.flush()) return false;
    }
    return MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | (durable ? MOVEFILE_WRITE_THROUGH : 0));
}

// Runs jobs one at a time, in order.
class Worker {
public:
    ~Worker() {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
    }
    void run(std::function<void()> job) {
        { std::lock_guard lock(mutex_); jobs_.push_back(std::move(job)); }
        wake_.notify_one();
    }

private:
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::deque<std::function<void()>> jobs_;
    std::jthread thread_{[this](std::stop_token stop) {
        std::unique_lock lock(mutex_);
        while (wake_.wait(lock, stop, [&] { return !jobs_.empty(); })) {
            if (stop.stop_requested()) return;
            auto job = std::move(jobs_.front());
            jobs_.pop_front();
            lock.unlock();
            job();
            lock.lock();
        }
    }};
};

struct Settings {
    fs::path data;
    fs::path inspect;  // where to describe what is on screen; empty: don't
    bool demo = false;
    std::optional<bool> dark;  // unset: follow Windows
    std::optional<float> zoom;
    fs::path voice;  // recordings to dictate from instead of the microphone, one each time; for demos and tests
};

class App {
public:
    explicit App(Settings settings);
    ~App();
    int run();

private:
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l);
    LRESULT handle(UINT message, WPARAM w, LPARAM l);
    LRESULT hit_test(LPARAM l);
    bool shortcut(unsigned vk, bool ctrl, bool shift, bool alt);
    Ui::Actions actions();
    void create_window();
    void apply_theme();
    void draw();
    void describe();

    void post(std::function<void()> job);
    void start_evolving();
    void started(molt::EvolveResult result);
    void evolved(const molt::EvolveResult& result);
    void rolled_back(int to);
    void refresh();
    void undo();
    void scrub(int version);
    void notes_changed();
    void send_notes();
    void toggle_voice();
    void stop_voice();  // at once, because the user went on by hand
    void heard(int session, const std::string& said, bool finished);
    void set_zoom(float zoom);
    void say(std::string title, std::string text);
    void check_timers();
    void start_demo();
    void user_input() { if (autoplay_) { autoplay_->cancel(); autoplay_.reset(); } }

    void load();
    void save();

    Settings settings_;
    HWND window_ = nullptr;
    std::unique_ptr<Gfx> gfx_;
    std::unique_ptr<Audio> audio_;
    Ui ui_;
    std::optional<Autoplay> autoplay_;
    bool dirty_ = true, tracking_ = false, ready_ = false, state_dirty_ = false;
    double drawn_ = 0, save_at_ = 0, described_at_ = 0;
    std::string described_;
    double last_click_ = -1;
    POINT last_point_{};
    int clicks_ = 0;
    wchar_t high_surrogate_ = 0;
    std::string day_ = today();
    std::map<std::string, std::string> state_;
    std::set<std::string> rejected_, said_;
    std::map<std::string, int> elapsed_;  // of each timer, as last told to the brain
    int listening_ = 0;                   // the voice session whose words we take; 0: none
    size_t next_recording_ = 0;

    std::mutex posted_mutex_;
    std::vector<std::function<void()>> posted_;

    // Destroyed bottom to top: the observer and worker first, since they use the rest.
    std::unique_ptr<molt::Toolchain> toolchain_;
    std::unique_ptr<molt::Timeline> timeline_;
    std::unique_ptr<molt::Supervisor> supervisor_;
    std::atomic<int> wanted_{0};
    int heading_ = 0;  // where the last scrub is going, until it gets there
    std::unique_ptr<Worker> worker_;
    std::unique_ptr<molt::Observer> observer_;
    std::unique_ptr<Voice> voice_;
};

// ---- Evolving ------------------------------------------------------------------------------------------

void App::post(std::function<void()> job) {
    { std::lock_guard lock(posted_mutex_); posted_.push_back(std::move(job)); }
    PostMessageW(window_, WM_POSTED, 0, 0);
}

void App::start_evolving() {
    molt::Inputs inputs{ui_.editor.text(), day_, static_cast<long long>(unix_now()), state_};
    worker_->run([this, inputs = std::move(inputs)]() mutable {
        try {
            toolchain_ = molt::Toolchain::detect();
            timeline_ = std::make_unique<molt::Timeline>(settings_.data / "timeline");
            molt::Supervisor::Callbacks callbacks;
            callbacks.on_tree = [this](int version, molt::Tree tree) {
                post([this, version, tree = std::move(tree)] {
                    ui_.show(tree, version);
                    if (version != ui_.active) refresh();
                });
            };
            callbacks.on_state = [this](std::string key, std::string value) {
                post([this, key = std::move(key), value = std::move(value)] { state_[key] = value; state_dirty_ = true; });
            };
            callbacks.on_rollback = [this](int, int to, std::string) { post([this, to] { rolled_back(to); }); };
            supervisor_ = std::make_unique<molt::Supervisor>(*toolchain_, *timeline_, std::move(callbacks));
            auto result = supervisor_->start(std::string(brains::seed_brain()), std::move(inputs));
            post([this, result] { started(result); });
        } catch (const std::exception& e) {
            post([this, error = std::string(e.what())] { say("Evolution is off", error); });
        }
    });
}

void App::started(molt::EvolveResult result) {
    if (!result.ok()) { say("Evolution is off", "The first brain didn't start: " + result.error); return; }
    refresh();
    ready_ = true;
    send_notes();

    molt::Model model;
    if (!settings_.demo) {
        try {
            model = molt::model_from_environment();
        } catch (const std::exception& e) {
            say("The model isn't set up", e.what());
            return;
        }
    }
    const char* allow = std::getenv("MOLT_ALLOW_UNSANDBOXED");
    if (model && !toolchain_->sandboxed() && !(allow && std::string_view(allow) == "1")) {
        say("The model is off", "Generated code can't be sandboxed with a native ftlc.exe. Use WSL2, or set MOLT_ALLOW_UNSANDBOXED=1 to run it anyway.");
        model = nullptr;
    }
    molt::Observer::Options options;
    options.rejected = rejected_;
    if (!model) {  // instant and free, so it can look more often
        model = scripted_model();
        options.min_gap = std::chrono::milliseconds(700);
        ui_.mode = "Scripted demo";
    }
    molt::Observer::Callbacks callbacks;
    callbacks.on_result = [this](const molt::EvolveResult& r) { post([this, r] { evolved(r); }); };
    callbacks.on_problem = [this](std::string problem) { post([this, problem] { say("Couldn't reach the model", problem); }); };
    observer_ = std::make_unique<molt::Observer>(*supervisor_, *timeline_, std::move(model), std::move(callbacks), options);
    observer_->notes_changed(ui_.editor.text());
}

void App::evolved(const molt::EvolveResult& result) {
    if (!result.ok()) return;  // it failed twice and was dropped; the user never needs to know
    refresh();
    ui_.swap_ms = result.swap_ms;
    ui_.pill = {Pill::evolved, result.version, "Evolved in " + std::to_string(int(result.compile_ms + 0.5)) + "ms", result.label, clock_now()};
    audio_->play(Sound::chime);
}

void App::rolled_back(int to) {
    refresh();
    if (!to) { say("Evolution is off", "No version of the app could be kept running. Your notes are safe."); return; }
    ui_.pill = {Pill::rolled_back, to, "Rolled back to v" + std::to_string(to), "That version crashed", clock_now()};
    audio_->play(Sound::pop);
}

void App::refresh() {
    if (!timeline_) return;
    ui_.versions = timeline_->all();
    ui_.active = timeline_->active();
}

void App::undo() {
    if (!ready_) return;
    auto current = timeline_->get(ui_.active);
    if (!current || !current->parent) return;
    ui_.pill.kind = Pill::none;
    rejected_.insert(current->label);
    state_dirty_ = true;
    if (observer_) { observer_->reject(current->label); observer_->action("undid \"" + current->label + "\""); }
    audio_->play(Sound::pop);
    worker_->run([this, version = current->version] {
        if (timeline_->active() == version) supervisor_->undo();
        post([this] { refresh(); });
    });
}

void App::scrub(int version) {
    wanted_ = heading_ = version;
    worker_->run([this] {
        int target = wanted_.exchange(0);  // the thumb may have moved on: skip to where it is now
        if (!target) return;
        supervisor_->activate(target);
        post([this, target] { if (heading_ == target) heading_ = 0; refresh(); });
    });
}

void App::notes_changed() {
    save_at_ = clock_now() + 0.6;
    send_notes();
}
void App::send_notes() {
    if (!ready_) return;
    std::string notes = ui_.editor.text();
    supervisor_->set_notes(notes, day_, static_cast<long long>(unix_now()));
    if (observer_) observer_->notes_changed(std::move(notes));
}

// ---- Dictation -----------------------------------------------------------------------------------------

void App::toggle_voice() {
    if (listening_) { voice_->stop(); return; }  // the last words are still to come
    if (!Voice::installed()) {
        ui_.notice_title = "Dictation isn't set up";
        ui_.notice = "Run tools\\setup-voice.ps1 once. It downloads a speech recogniser that works on this computer.";
        return;
    }
    fs::path recording;
    if (!settings_.voice.empty()) {
        std::set<fs::path> all;
        std::error_code ignored;
        for (auto& entry : fs::directory_iterator(settings_.voice, ignored)) if (entry.path().extension() == L".wav") all.insert(entry.path());
        if (all.empty()) { say("Nothing to dictate", "There are no .wav files in " + settings_.voice.string()); return; }
        recording = *std::next(all.begin(), std::ptrdiff_t(next_recording_++ % all.size()));
    }
    listening_ = voice_->start(recording);
}

void App::stop_voice() {
    if (!listening_) return;
    listening_ = 0;
    voice_->stop();
    send_notes();
}

// The widgets follow every word. The observer waits for the end of the sentence, since the rest may change what it means.
void App::heard(int session, const std::string& said, bool finished) {
    if (session != listening_) return;
    ui_.editor.dictate(spoken::written(said), finished);
    save_at_ = clock_now() + 0.6;
    if (finished) send_notes();
    else if (ready_) supervisor_->set_notes(ui_.editor.text(), day_, static_cast<long long>(unix_now()));
}

void App::set_zoom(float zoom) {
    ui_zoom = std::clamp(zoom, 0.5f, 3.f);
    state_dirty_ = true;
    if (gfx_) gfx_->resize();
}

void App::say(std::string title, std::string text) {
    if (!said_.insert(title + text).second) return;  // once is enough
    ui_.notice_title = std::move(title);
    ui_.notice = std::move(text);
}

void App::check_timers() {
    for (auto& [id, t] : ui_.timers) {
        if (t.ends && unix_now() >= t.ends) {
            t.ends = t.left = 0;
            t.finished = true;
            state_dirty_ = true;
            audio_->play(Sound::bell);
            FLASHWINFO flash{sizeof flash, window_, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
            FlashWindowEx(&flash);
        }
        if (t.finished && ready_ && ui_.shows_timer(id)) {  // wait for a brain that knows what it means
            t.finished = false;
            state_dirty_ = true;
            supervisor_->send_event(id);
        }
        int seconds = int(std::floor(t.total - (t.ends ? t.ends - unix_now() : t.left) + 0.001));
        if (int& told = elapsed_.try_emplace(id, -1).first->second; ready_ && told != seconds)
            supervisor_->set_state("elapsed:" + id, std::to_string(told = seconds));
    }
}

// ---- Saving --------------------------------------------------------------------------------------------

void App::load() {
    ui_.editor.set_text(read_file(settings_.data / "notes.txt"));
    molt::json::Value v;
    if (!molt::json::parse(read_file(settings_.data / "state.json"), v)) return;
    for (auto& [key, value] : v["state"].members) state_[key] = value.string;
    for (auto& label : v["rejected"].items) rejected_.insert(label.string);
    for (auto& [id, t] : v["timers"].members)
        ui_.timers[id] = {int(t["total"].number), t["left"].number, t["ends"].number, t["finished"].number != 0};
    ui_.muted = v["muted"].number != 0;
    if (double zoom = v["zoom"].number; zoom > 0) set_zoom(float(zoom));
}

void App::save() {
    auto retry = [this] {  // both files, in a moment
        save_at_ = clock_now() + 3;
        say("Your notes aren't saved", "Desk couldn't write to its folder and will keep trying. Is the disk full?");
    };
    if (save_at_ && !write_file(settings_.data / "notes.txt", ui_.editor.text())) return retry();
    save_at_ = 0;
    if (!state_dirty_) return;
    state_dirty_ = false;
    using molt::json::quote;
    std::string out = "{\"muted\": " + std::string(ui_.muted ? "true" : "false") + ", \"zoom\": " + std::to_string(ui_zoom) + ",\n\"state\": {", comma;
    for (auto& [key, value] : state_) { out += comma + quote(key) + ": " + quote(value); comma = ", "; }
    out += "},\n\"rejected\": [";
    comma.clear();
    for (auto& label : rejected_) { out += comma + quote(label); comma = ", "; }
    out += "],\n\"timers\": {";
    comma.clear();
    for (auto& [id, t] : ui_.timers) {
        char numbers[128];
        std::snprintf(numbers, sizeof numbers, "{\"total\": %d, \"left\": %.1f, \"ends\": %.1f, \"finished\": %s}", t.total, t.left, t.ends, t.finished ? "true" : "false");
        out += comma + quote(id) + ": " + numbers;
        comma = ", ";
    }
    if (!write_file(settings_.data / "state.json", out + "}}\n")) { state_dirty_ = true; retry(); }
}

// ---- The window ----------------------------------------------------------------------------------------

Ui::Actions App::actions() {
    Ui::Actions a;
    a.keep = [this] {
        ui_.pill.kind = Pill::none;
        if (observer_) observer_->action("kept \"" + ui_.pill.detail + "\"");
    };
    a.undo = [this] { undo(); };
    a.toggle_code = [this] { ui_.code_open = !ui_.code_open; };
    a.toggle_mute = [this] {
        ui_.muted = audio_->muted = !ui_.muted;
        state_dirty_ = true;
        audio_->play(Sound::tick);
    };
    a.toggle_voice = [this] { toggle_voice(); };
    a.minimize = [this] { ShowWindow(window_, SW_MINIMIZE); };
    a.maximize = [this] { ShowWindow(window_, IsZoomed(window_) ? SW_RESTORE : SW_MAXIMIZE); };
    a.close = [this] { PostMessageW(window_, WM_CLOSE, 0, 0); };
    a.dismiss_notice = [this] { ui_.notice.clear(); };
    a.scrub = [this](int version) { scrub(version); };
    a.event = [this](std::string id, std::string value) {
        if (!ready_) return;
        if (observer_) observer_->action("used \"" + id + "\"");
        supervisor_->send_event(std::move(id), std::move(value));
    };
    a.timer_toggle = [this](std::string id) {
        auto& t = ui_.timers[id];
        if (t.ends) { t.left = std::max(0.0, t.ends - unix_now()); t.ends = 0; }
        else { if (t.left <= 0) t.left = t.total; t.ends = unix_now() + t.left; }
        state_dirty_ = true;
        if (observer_) observer_->action(t.ends ? "started a timer" : "paused a timer");
    };
    a.timer_reset = [this](std::string id) {
        auto& t = ui_.timers[id];
        t = {t.total, double(t.total)};
        state_dirty_ = true;
    };
    a.tick = [this] { audio_->play(Sound::tick); };
    return a;
}

App::App(Settings settings) : settings_(std::move(settings)), ui_(actions()) {
    std::error_code ignored;
    fs::create_directories(settings_.data, ignored);
    load();
    if (settings_.zoom) set_zoom(*settings_.zoom);
    ui_.editor.on_change = [this] { notes_changed(); };
    audio_ = std::make_unique<Audio>();
    audio_->muted = ui_.muted;
    create_window();
    Voice::Callbacks callbacks;
    callbacks.on_text = [this](int session, std::string said, bool finished) { post([this, session, said = std::move(said), finished] { heard(session, said, finished); }); };
    callbacks.on_stopped = [this](int session) { post([this, session] { if (session == listening_) listening_ = 0; }); };
    callbacks.on_problem = [this](int session, std::string problem) {
        post([this, session, problem = std::move(problem)] {
            if (session == listening_) listening_ = 0;
            ui_.notice_title = "Dictation stopped";
            ui_.notice = problem;
        });
    };
    voice_ = std::make_unique<Voice>(std::move(callbacks));
    if (!settings_.voice.empty() && Voice::installed()) voice_->prepare();
    worker_ = std::make_unique<Worker>();
    start_evolving();
    if (settings_.demo) start_demo();
}

App::~App() {
    save();
    voice_.reset();
    observer_.reset();
    worker_.reset();
    supervisor_.reset();
}

void App::start_demo() {
    autoplay_.emplace(ui_, Autoplay::Keys{[this](wchar_t c) { ui_.editor.type(c); }});
}

void App::create_window() {
    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"MoltDesk";
    RegisterClassExW(&wc);

    MONITORINFO monitor{sizeof monitor};
    POINT cursor;
    GetCursorPos(&cursor);
    HMONITOR screen = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    GetMonitorInfoW(screen, &monitor);
    RECT work = monitor.rcWork;
    // DWM would draw its own caption buttons if there were a system menu; ours match the theme.
    window_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Desk", WS_OVERLAPPEDWINDOW & ~WS_SYSMENU, work.left, work.top, 400, 300,
                              nullptr, nullptr, wc.hInstance, this);
    if (!window_) throw std::runtime_error("Couldn't create a window");
    float scale = window_dpi(window_) / 96;
    int w = std::min(int(1160 * scale), int(work.right - work.left) - 40), h = std::min(int(740 * scale), int(work.bottom - work.top) - 40);
    SetWindowPos(window_, nullptr, work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h, SWP_NOZORDER | SWP_FRAMECHANGED);

    MARGINS everywhere{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(window_, &everywhere);
    int mica = DWMSBT_MAINWINDOW;
    DwmSetWindowAttribute(window_, DWMWA_SYSTEMBACKDROP_TYPE, &mica, sizeof mica);
    apply_theme();
    gfx_ = std::make_unique<Gfx>(window_);
    draw();  // so the first thing on screen is finished
    ShowWindow(window_, SW_SHOWNORMAL);
}

void App::apply_theme() {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    bool dark = settings_.dark.value_or(!light);
    ui_.theme = make_theme(dark);
    BOOL value = dark;
    DwmSetWindowAttribute(window_, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, sizeof value);
    BOOL animate = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
    ui_.reduced_motion = !animate;
}

void App::draw() {
    double now = clock_now();
    float dt = float(now - drawn_);
    drawn_ = now;
    if (dt > 0.1f) dt = 1.f / 120;  // we were idle; start moving from here
    if (autoplay_ && !autoplay_->step(now)) autoplay_.reset();
    if (ui_.pill.kind == Pill::rolled_back && now - ui_.pill.shown > 4) ui_.pill.kind = Pill::none;
    check_timers();
    ui_.maximized = IsZoomed(window_);
    ui_.listening = listening_ != 0;
    ui_.hearing = voice_ && voice_->ready();
    ui_.loudness = listening_ ? voice_->level() : 0;
    try {
        dirty_ = ui_.frame(*gfx_, dt, now, unix_now()) || autoplay_ || listening_;
    } catch (const std::exception&) {  // the GPU went away (driver update, sleep): start over once
        gfx_.reset();
        gfx_ = std::make_unique<Gfx>(window_);
        dirty_ = true;
    }
}

// For scripts and tests: the cards, and what can be clicked and where, in pixels from the top left of the client area.
void App::describe() {
    double now = clock_now();
    if (settings_.inspect.empty() || (dirty_ && now - described_at_ < 0.04)) return;
    using molt::json::quote;
    float scale = window_dpi(window_) / 96;
    std::string pill = ui_.pill.kind == Pill::evolved ? "evolved" : ui_.pill.kind == Pill::rolled_back ? "rolled back" : "";
    std::string out = "{\"ready\": " + std::string(observer_ ? "true" : "false") + ", \"active\": " + std::to_string(ui_.active) +
                      ", \"pill\": {\"kind\": " + quote(pill) + ", \"version\": " + std::to_string(ui_.pill.version) + ", \"text\": " + quote(ui_.pill.text) +
                      ", \"detail\": " + quote(ui_.pill.detail) + "}, \"notice\": " + quote(ui_.notice.empty() ? "" : ui_.notice_title + ": " + ui_.notice) +
                      ", \"code_open\": " + (ui_.code_open ? "true" : "false") +
                      ", \"listening\": " + (listening_ ? "true" : "false") + ", \"voice_ready\": " + (voice_ && voice_->ready() ? "true" : "false") + ",\n\"cards\": [", comma = "\n";
    for (auto& c : ui_.cards()) {
        if (c.gone) continue;
        out += comma + "{\"title\": " + quote(c.title) + ", \"column\": " + std::to_string(c.column) + ", \"shows\": [";
        for (auto& n : c.nodes) out += (&n == &c.nodes[0] ? "[" : ", [") + quote(n.kind) + ", " + quote(n.id) + ", " + quote(n.label) + ", " + quote(n.value) + "]";
        out += "]}";
        comma = ",\n";
    }
    out += "\n],\n\"controls\": [";
    comma = "\n";
    for (auto& c : ui_.controls()) {
        char box[96];
        std::snprintf(box, sizeof box, "[%.1f, %.1f, %.1f, %.1f]", c.rect.x * scale, c.rect.y * scale, c.rect.w * scale, c.rect.h * scale);
        out += comma + "{\"id\": " + quote(c.id) + ", \"kind\": " + quote(c.kind) + ", \"label\": " + quote(c.label) + ", \"value\": " + quote(c.value) + ", \"rect\": " + box + "}";
        comma = ",\n";
    }
    out += "\n]}\n";
    described_at_ = now;
    if (out == described_) return;
    if (write_file(settings_.inspect, out, false)) described_ = std::move(out);  // else someone is reading it: next time
}

int App::run() {
    MSG message;
    for (;;) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) return int(message.wParam);
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (IsIconic(window_)) {
            check_timers();
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 250, QS_ALLINPUT);
            continue;
        }
        if (dirty_) { draw(); describe(); }
        if (save_at_ && clock_now() > save_at_) save();
        else if (state_dirty_ && !save_at_) save();
        if (day_ != today()) { day_ = today(); send_notes(); }
        if (dirty_) continue;

        // Nothing is moving: sleep until input, the next blink, or the next second of a running timer.
        double wait = ui_.focused ? 0.25 : 1.0;
        for (auto& [id, t] : ui_.timers)
            if (t.ends) { double left = std::max(0.0, t.ends - unix_now()); wait = std::min(wait, left - std::floor(left) + 0.004); }
        if (MsgWaitForMultipleObjects(0, nullptr, FALSE, DWORD(wait * 1000) + 1, QS_ALLINPUT) == WAIT_TIMEOUT) dirty_ = true;
    }
}

LRESULT CALLBACK App::window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCCREATE) {
        auto* app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        app->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return app ? app->handle(message, w, l) : DefWindowProcW(window, message, w, l);
}

LRESULT App::hit_test(LPARAM l) {
    POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    LRESULT edge = DefWindowProcW(window_, WM_NCHITTEST, 0, l);
    if (edge != HTCLIENT) return edge;
    ScreenToClient(window_, &p);
    int border = GetSystemMetricsForDpi(SM_CYSIZEFRAME, GetDpiForWindow(window_));
    float scale = 96 / window_dpi(window_), x = float(p.x) * scale, y = float(p.y) * scale;
    if (ui_.maximize_button().contains(x, y)) return HTMAXBUTTON;  // brings up snap layouts
    if (!IsZoomed(window_) && p.y < border) {
        RECT client;
        GetClientRect(window_, &client);
        return p.x < border * 2 ? HTTOPLEFT : p.x > client.right - border * 2 ? HTTOPRIGHT : HTTOP;
    }
    return y < 44 && !ui_.over_control(x, y) ? HTCAPTION : HTCLIENT;
}

bool App::shortcut(unsigned vk, bool ctrl, bool shift, bool alt) {
    if (alt && !ctrl) {
        if (vk == VK_LEFT || vk == VK_RIGHT) {
            auto it = std::ranges::find(ui_.versions, heading_ ? heading_ : ui_.active, &molt::Snapshot::version);
            if (it == ui_.versions.end() || (vk == VK_LEFT ? it == ui_.versions.begin() : it + 1 == ui_.versions.end())) return true;
            audio_->play(Sound::tick);
            scrub((vk == VK_LEFT ? it - 1 : it + 1)->version);
            return true;
        }
        if (ui_.pill.kind != Pill::evolved) return false;
        if (vk == VK_RETURN) { audio_->play(Sound::tick); actions().keep(); return true; }
        if (vk == VK_BACK) { undo(); return true; }
        return false;
    }
    if (!ctrl || alt) return false;
    if (vk == 'D' && !shift) { if (ui_.versions.size() > 1) { audio_->play(Sound::tick); ui_.code_open = !ui_.code_open; } return true; }
    if (vk == VK_SPACE && !shift) { audio_->play(Sound::tick); toggle_voice(); return true; }
    if (vk == VK_OEM_PLUS || vk == VK_ADD) { set_zoom(ui_zoom * 1.1f); return true; }
    if (vk == VK_OEM_MINUS || vk == VK_SUBTRACT) { set_zoom(ui_zoom / 1.1f); return true; }
    if (vk == '0' || vk == VK_NUMPAD0) { set_zoom(1); return true; }
    if (vk == 'M' && !shift) { actions().toggle_mute(); return true; }
    if (vk == 'D' && shift) {  // the tour needs a blank page, so it runs in its own window
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        ShellExecuteW(nullptr, L"open", path, L"--demo", nullptr, SW_SHOWNORMAL);
        return true;
    }
    return false;
}

LRESULT App::handle(UINT message, WPARAM w, LPARAM l) {
    float scale = 96 / window_dpi(window_);
    float x = float(GET_X_LPARAM(l)) * scale, y = float(GET_Y_LPARAM(l)) * scale;
    auto down = [](int vk) { return GetKeyState(vk) < 0; };
    switch (message) {
    case WM_POSTED: {
        std::vector<std::function<void()>> jobs;
        { std::lock_guard lock(posted_mutex_); jobs.swap(posted_); }
        for (auto& job : jobs) job();
        dirty_ = true;
        return 0;
    }
    case WM_NCCALCSIZE:  // keep the resize borders, drop the title bar
        if (w) {
            auto& r = reinterpret_cast<NCCALCSIZE_PARAMS*>(l)->rgrc[0];
            LONG top = r.top;
            DefWindowProcW(window_, message, w, l);
            r.top = top;
            if (IsZoomed(window_)) r.top += GetSystemMetricsForDpi(SM_CYSIZEFRAME, GetDpiForWindow(window_)) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, GetDpiForWindow(window_));
            return 0;
        }
        break;
    case WM_NCHITTEST: return hit_test(l);
    case WM_NCMOUSEMOVE:
        if (w == HTMAXBUTTON) {
            Rect r = ui_.maximize_button();
            ui_.mouse_move(r.cx(), r.cy());
            TRACKMOUSEEVENT track{sizeof track, TME_LEAVE | TME_NONCLIENT, window_, 0};
            TrackMouseEvent(&track);
            dirty_ = true;
        }
        break;
    case WM_NCMOUSELEAVE: ui_.mouse_leave(); dirty_ = true; break;
    case WM_NCLBUTTONDOWN: if (w == HTMAXBUTTON) return 0; break;
    case WM_NCLBUTTONUP: if (w == HTMAXBUTTON) { ShowWindow(window_, IsZoomed(window_) ? SW_RESTORE : SW_MAXIMIZE); return 0; } break;
    case WM_GETMINMAXINFO: {
        auto& info = *reinterpret_cast<MINMAXINFO*>(l);
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &monitor);
        RECT& work = monitor.rcWork;  // it must fit, however far it is zoomed in
        info.ptMinTrackSize = {std::min(LONG(820 / scale), work.right - work.left), std::min(LONG(480 / scale), work.bottom - work.top)};
        return 0;
    }
    case WM_DPICHANGED: {
        auto& r = *reinterpret_cast<RECT*>(l);
        SetWindowPos(window_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        [[fallthrough]];
    }
    case WM_SIZE:
        if (gfx_ && !IsIconic(window_)) { gfx_->resize(); draw(); }  // Windows runs its own loop while resizing
        return 0;
    case WM_PAINT: ValidateRect(window_, nullptr); if (gfx_ && !dirty_) draw(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_ENTERSIZEMOVE: SetTimer(window_, 1, 15, nullptr); return 0;
    case WM_EXITSIZEMOVE: KillTimer(window_, 1); return 0;
    case WM_TIMER: if (dirty_) draw(); return 0;
    case WM_ACTIVATE: ui_.focused = LOWORD(w) != WA_INACTIVE; ui_.editor.wake(); dirty_ = true; break;
    case WM_SETTINGCHANGE: case WM_THEMECHANGED: apply_theme(); dirty_ = true; break;

    case WM_MOUSEMOVE:
        if (autoplay_) return 0;
        if (!tracking_) { TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, window_, 0}; tracking_ = TrackMouseEvent(&track); }
        ui_.mouse_move(x, y);
        dirty_ = true;
        return 0;
    case WM_MOUSELEAVE: tracking_ = false; if (!autoplay_) ui_.mouse_leave(); dirty_ = true; return 0;
    case WM_LBUTTONDOWN: {
        user_input();
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        bool again = clock_now() - last_click_ < double(GetDoubleClickTime()) / 1000 && std::abs(p.x - last_point_.x) < 5 && std::abs(p.y - last_point_.y) < 5;
        clicks_ = again ? clicks_ % 3 + 1 : 1;
        last_click_ = clock_now();
        last_point_ = p;
        SetCapture(window_);
        ui_.mouse_down(x, y, clicks_, down(VK_SHIFT));
        if (ui_.over_text()) stop_voice();
        dirty_ = true;
        return 0;
    }
    case WM_LBUTTONUP: ReleaseCapture(); ui_.mouse_up(); dirty_ = true; return 0;
    case WM_MOUSEWHEEL: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(window_, &p);
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        ui_.wheel(float(p.x) * scale, float(p.y) * scale, float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA * 28 * float(std::min(lines, 20u)));
        dirty_ = true;
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(l) != HTCLIENT) break;
        SetCursor(LoadCursorW(nullptr, ui_.over_text() ? IDC_IBEAM : IDC_ARROW));
        return TRUE;

    case WM_SYSKEYDOWN: case WM_KEYDOWN: {
        bool ctrl = down(VK_CONTROL), shift = down(VK_SHIFT), alt = down(VK_MENU);
        if (w != VK_SHIFT && w != VK_CONTROL && w != VK_MENU) user_input();
        dirty_ = true;
        if (shortcut(unsigned(w), ctrl, shift, alt)) return 0;
        if (!alt && ui_.editor.key(window_, unsigned(w), ctrl, shift)) { stop_voice(); return 0; }
        break;
    }
    case WM_SYSCHAR: if (w == VK_RETURN || w == VK_BACK) return 0; break;  // no error beep for our Alt shortcuts
    case WM_CHAR:
        if (w == VK_BACK || w == 127 || (w < 32 && w != '\r' && w != '\t')) return 0;  // WM_KEYDOWN dealt with these
        if (w == ' ' && down(VK_CONTROL) && !down(VK_MENU)) return 0;  // the dictation shortcut
        user_input();
        stop_voice();
        if (IS_HIGH_SURROGATE(w)) { high_surrogate_ = wchar_t(w); return 0; }
        if (IS_LOW_SURROGATE(w) && high_surrogate_) ui_.editor.type(std::exchange(high_surrogate_, wchar_t(0)));
        ui_.editor.type(wchar_t(w));
        dirty_ = true;
        return 0;
    case WM_IME_STARTCOMPOSITION: ui_.editor.place_ime(window_); break;

    case WM_ENDSESSION: if (w) save(); return 0;
    case WM_CLOSE: ShowWindow(window_, SW_HIDE); DestroyWindow(window_); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(window_, message, w, l);
}

Settings parse_arguments() {
    Settings s;
    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    for (int i = 1; i < count; ++i) {
        std::wstring_view a = arguments[i];
        if (a == L"--demo") s.demo = true;
        else if (a == L"--dark") s.dark = true;
        else if (a == L"--light") s.dark = false;
        else if (a == L"--data" && i + 1 < count) s.data = fs::absolute(arguments[++i]);
        else if (a == L"--voice" && i + 1 < count) s.voice = fs::absolute(arguments[++i]);
        else if (a == L"--zoom" && i + 1 < count && std::wcstof(arguments[i + 1], nullptr) > 0) s.zoom = std::wcstof(arguments[++i], nullptr);
        else if (a == L"--inspect" && i + 1 < count) s.inspect = fs::absolute(arguments[++i]);
        else throw std::runtime_error("Usage: desk [--demo] [--light | --dark] [--zoom 0.5-3] [--data DIR] [--voice DIR] [--inspect FILE]");
    }
    LocalFree(arguments);
    if (s.demo) {
        s.data = fs::temp_directory_path() / ("molt-desk-demo-" + std::to_string(GetCurrentProcessId()));
    } else if (s.data.empty()) {
        wchar_t* local = nullptr;
        if (SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local) != S_OK) throw std::runtime_error("Windows has no local app data folder");
        s.data = fs::path(local) / "molt" / "desk";
        CoTaskMemFree(local);
    }
    return s;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        Settings settings = parse_arguments();
        // Two windows writing the same notes would lose some, so a second start shows the first window instead.
        std::wstring name = L"molt-desk-" + std::to_wstring(std::hash<std::wstring>{}(settings.data.wstring()));
        HANDLE only = CreateMutexW(nullptr, FALSE, name.c_str());
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HWND open = FindWindowW(L"MoltDesk", nullptr)) { ShowWindow(open, IsIconic(open) ? SW_RESTORE : SW_SHOW); SetForegroundWindow(open); }
            return 0;
        }
        int code;
        {
            App app(settings);
            code = app.run();
        }
        if (settings.demo) { std::error_code ignored; fs::remove_all(settings.data, ignored); }
        CloseHandle(only);
        return code;
    } catch (const std::exception& e) {
        MessageBoxA(nullptr, e.what(), "Desk", MB_ICONERROR);
        return 1;
    }
}
