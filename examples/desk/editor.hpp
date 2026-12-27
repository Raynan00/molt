// The notepad: a plain-text editor on DirectWrite.
#pragma once
#include "gfx.hpp"
#include "spring.hpp"

#include <functional>
#include <string>
#include <vector>

class Editor {
public:
    std::function<void()> on_change;

    void set_text(const std::string& utf8);  // resets undo; doesn't call on_change
    std::string text() const;

    struct Colors { Color ink, faint, caret, selection; };
    // Returns true while something is still moving.
    bool paint(Gfx& gfx, Rect area, const Colors& colors, bool focused, bool still, float dt);

    bool key(HWND window, unsigned vk, bool ctrl, bool shift);  // true if it was ours
    void type(wchar_t c);
    // What has been said of the current sentence, which replaces what was said of it before. Starts a line of its own
    // after a line with something on it. Doesn't call on_change.
    void dictate(const std::string& utf8, bool finished);
    void mouse_down(float x, float y, int clicks, bool shift);
    void mouse_drag(float x, float y);
    void wheel(float pixels);
    void place_ime(HWND window) const;
    void wake() { blink_ = 0; }  // show the caret solid for a moment

private:
    struct State { std::wstring text; size_t caret = 0, anchor = 0; };
    enum class Edit { none, typing, deleting, other };

    void replace(size_t from, size_t to, std::wstring_view with, Edit kind);
    void move(size_t to, bool select, bool keep_goal = false);
    void restore(std::vector<State>& from, std::vector<State>& to);
    void copy(HWND window) const;
    void paste(HWND window);
    size_t from() const { return std::min(now_.caret, now_.anchor); }
    size_t to() const { return std::max(now_.caret, now_.anchor); }
    size_t previous(size_t at) const;  // whole characters, however many code units they take
    size_t next(size_t at) const;
    size_t word(size_t at, int direction) const;
    size_t at_point(float x, float y) const;  // in layout coordinates
    D2D1_POINT_2F caret_point(size_t at) const;
    void lay_out(Gfx& gfx, float width);

    State now_;
    std::vector<State> undo_, redo_;
    Edit last_ = Edit::none;
    ComPtr<IDWriteTextLayout> layout_;
    float layout_width_ = 0, content_height_ = 0;
    Rect area_, page_;           // page_: where the text itself goes
    float goal_x_ = -1;          // the column Up and Down aim for
    float scroll_ = 0;
    Spring scroll_spring_, caret_x_, caret_y_;
    bool caret_placed_ = false, reveal_ = true;
    float blink_ = 0;
    size_t word_from_ = 0, word_to_ = 0;  // what a double or triple click selected
    int clicks_ = 1;
    bool dictating_ = false;               // the caret is after a sentence that may still change
    size_t spoken_from_ = 0;
    std::wstring spoken_before_;           // what sets it apart from the text before it
};
