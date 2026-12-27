// Everything on screen. Holds what is shown and turns input into Actions; knows nothing about compilers.
#pragma once
#include "editor.hpp"
#include "gfx.hpp"
#include "spring.hpp"

#include "molt/host.hpp"

#include <array>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct Theme {
    bool dark;
    std::array<Color, 13> ink;  // [1] is the page, [12] the strongest text
    Color accent, ground, well, card;
};
Theme make_theme(bool dark);

// A countdown the brain asked for. The host runs it, so it survives brain swaps and restarts.
struct Countdown {
    int total = 0;
    double left = 0;       // seconds, while paused
    double ends = 0;       // unix time, while running; 0 when paused
    bool finished = false; // reached zero, and the brain hasn't been told yet
};

struct Pill {
    enum Kind { none, evolved, rolled_back } kind = none;
    int version = 0;
    std::string text, detail;
    double shown = 0;  // when, on the clock passed to frame()
};

class Ui {
public:
    struct Actions {
        std::function<void()> keep, undo, toggle_code, toggle_mute, toggle_voice, minimize, maximize, close, dismiss_notice;
        std::function<void(int version)> scrub;
        std::function<void(std::string id, std::string value)> event;
        std::function<void(std::string id)> timer_toggle, timer_reset;
        std::function<void()> tick;  // a control was pressed
    };

    explicit Ui(Actions actions);
    ~Ui();

    // What to show. Change it freely between frames.
    Theme theme = make_theme(false);
    Editor editor;
    std::string mode;                      // a quiet word next to the title
    std::string notice_title, notice;      // a card from the app itself; empty hides it
    std::vector<molt::Snapshot> versions;
    int active = 0;
    double swap_ms = 0;                    // of the newest evolution
    std::map<std::string, Countdown> timers;
    Pill pill;
    bool code_open = false, muted = false, maximized = false, focused = true, reduced_motion = false;
    bool listening = false, hearing = false;  // dictation is on; and it has loaded what it needs
    float loudness = 0;                        // of the microphone, 0 to 1
    struct { bool visible = false; float x = 0, y = 0; } ghost;  // the demo's pointer

    void show(const molt::Tree& tree, int version = 0);
    bool shows_timer(const std::string& id) const;

    bool frame(Gfx& gfx, float dt, double now, double unix_now);  // true: draw another one right away

    void mouse_move(float x, float y);
    void mouse_leave();
    void mouse_down(float x, float y, int clicks, bool shift);
    void mouse_up();
    void wheel(float x, float y, float pixels);
    const Rect* find(const std::string& id) const;  // where a control was last drawn
    struct Control { std::string id, kind, label, value; Rect rect; };
    std::vector<Control> controls() const;          // everything that can be clicked right now, for scripts and tests
    struct Card { std::string id, title; molt::Tree nodes; bool gone = false; int column = 0; };
    const std::vector<Card>& cards() const { return cards_; }
    bool over_text() const { return hover_ == "editor" && pressed_ != "timeline"; }
    bool over_control(float x, float y) const;      // false on empty title bar, which drags the window
    Rect maximize_button() const;

private:
    struct Hit { std::string id; Rect rect; std::function<void()> click; };
    struct Group { float opacity, scale, fade_top = 0, fade_bottom = 0; };
    struct Clip { Rect rect; D2D1_MATRIX_3X2_F transform; };
    enum class Style { primary, ghost, raised };

    void layout(double unix_now);
    void render(void* commands);
    void title_bar();
    void card_column(double unix_now);
    void card(Card& card, double unix_now);
    void widget(const Card& card, const molt::Node& node, bool first_stat, double unix_now);
    void timer(const molt::Node& node, double unix_now);
    void code_drawer();
    void footer();
    void voice_meter();
    void steps(const molt::Node& node);
    void timeline(Rect area);
    void pill_overlay();
    void button(const std::string& id, const std::string& label, Style style, std::function<void()> click);
    void icon_button(const std::string& id, const char* icon, bool lit, std::function<void()> click);

    void paint(float w, float h, std::function<void(Rect)> draw);  // 0 grows to fit
    void text(const std::string& s, Font font, float size, Color c);
    std::string fit(const std::string& s, Font font, float size, float width);
    void hit(const std::string& id, Rect r, std::function<void()> click);
    const Hit* hit_at(float x, float y) const;
    float hover(const std::string& id) { return springs_.to("hover:" + id, hover_ == id && !ghost_hidden_ ? 1.f : 0.f); }
    float press(const std::string& id) { return springs_.to("press:" + id, pressed_ == id && hover_ == id ? 1.f : 0.f, {900, 60}); }
    void raised(Rect r, float radius, Color fill, float opacity = 1);
    void recessed(Rect r, float radius, Color fill);
    void scaled(Rect r, float scale, const std::function<void()>& draw);
    void scrub_to(float x);

    Actions act_;
    Springs springs_;
    Gfx* gfx_ = nullptr;
    void* clay_memory_ = nullptr;
    float dt_ = 0;
    double now_ = 0;
    bool again_ = false;

    std::vector<Card> cards_;
    float column_scroll_ = 0, column_content_ = 0, column_view_ = 0;
    int shown_ = 0;                                    // the version cards_ came from
    bool stay_ = false;                                // a card that was there already grew: leave the columns alone
    int reveal_wait_ = 0;                              // frames until its new height has been measured
    std::string reveal_;                               // a card that just arrived, to scroll to
    Rect well_{}, column_{}, drawer_{};
    float code_scroll_ = 0, code_content_ = 0;
    struct CodeLine { char kind; std::string text; bool wrapped = false; };
    std::vector<CodeLine> code_;
    int code_version_ = -1;

    std::deque<std::string> strings_;                  // alive for one frame; Clay only borrows text
    std::deque<std::function<void(Rect)>> paints_;
    std::deque<Group> groups_;
    std::vector<Clip> clips_;
    std::vector<Hit> hits_, next_hits_;

    float mouse_x_ = -1, mouse_y_ = -1;
    bool ghost_hidden_ = false;
    std::string hover_, pressed_;
    Rect track_{};
    float thumb_x_ = 0;
    bool dragging_ = false;
    int scrubbed_ = 0;  // where the thumb is, which leads `active` by a few ms
};
