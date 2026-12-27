#include "editor.hpp"

#include <imm.h>

#include <algorithm>
#include <cwctype>

static constexpr float font_size = 17, line = 28, padding_x = 44, padding_y = 34, widest = 720;

static std::wstring wide(std::string_view s) {
    std::wstring w(size_t(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0)), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), int(w.size()));
    return w;
}
static std::wstring plain(std::wstring_view s) {  // \n only, and nothing invisible
    std::wstring out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\r') { if (i + 1 == s.size() || s[i + 1] != L'\n') out += L'\n'; }
        else if (s[i] == L'\n' || s[i] == L'\t' || s[i] >= 32) out += s[i];
    }
    return out;
}

void Editor::set_text(const std::string& utf8) {
    now_ = {plain(wide(utf8))};
    now_.caret = now_.anchor = now_.text.size();
    undo_.clear();
    redo_.clear();
    layout_.Reset();
    reveal_ = true;
}
std::string Editor::text() const {
    std::string s(size_t(WideCharToMultiByte(CP_UTF8, 0, now_.text.data(), int(now_.text.size()), nullptr, 0, nullptr, nullptr)), 0);
    WideCharToMultiByte(CP_UTF8, 0, now_.text.data(), int(now_.text.size()), s.data(), int(s.size()), nullptr, nullptr);
    return s;
}

// ---- Editing -------------------------------------------------------------------------------------------

void Editor::replace(size_t from, size_t to, std::wstring_view with, Edit kind) {
    dictating_ = false;
    if (from == to && with.empty()) return;
    bool new_word = kind == Edit::typing && !with.empty() && std::iswspace(with[0]);
    if (kind != last_ || kind == Edit::other || new_word) {  // undo goes a word at a time
        undo_.push_back(now_);
        if (undo_.size() > 300) undo_.erase(undo_.begin());
    }
    last_ = kind;
    redo_.clear();
    now_.text.replace(from, to - from, with);
    now_.caret = now_.anchor = from + with.size();
    layout_.Reset();
    goal_x_ = -1;
    blink_ = 0;
    reveal_ = true;
    if (on_change) on_change();
}

void Editor::restore(std::vector<State>& source, std::vector<State>& other) {
    if (source.empty()) return;
    other.push_back(std::move(now_));
    now_ = std::move(source.back());
    dictating_ = false;
    source.pop_back();
    last_ = Edit::none;
    layout_.Reset();
    blink_ = 0;
    reveal_ = true;
    if (on_change) on_change();
}

void Editor::move(size_t to, bool select, bool keep_goal) {
    dictating_ = false;
    now_.caret = std::min(to, now_.text.size());
    if (!select) now_.anchor = now_.caret;
    if (!keep_goal) goal_x_ = -1;
    last_ = Edit::none;
    blink_ = 0;
    reveal_ = true;
}

void Editor::type(wchar_t c) {
    if (c == L'\r') c = L'\n';
    if (c != L'\n' && c != L'\t' && (c < 32 || c == 127)) return;
    replace(from(), to(), {&c, 1}, Edit::typing);
}

void Editor::dictate(const std::string& utf8, bool finished) {
    std::wstring said = plain(wide(utf8));
    if (said.empty() && !dictating_) return;
    if (!dictating_) {
        dictating_ = true;
        undo_.push_back(now_);
        redo_.clear();
        last_ = Edit::other;
        spoken_from_ = from();
        now_.text.erase(from(), to() - from());
        wchar_t before = spoken_from_ ? now_.text[spoken_from_ - 1] : L'\n';
        bool line_ends = spoken_from_ == now_.text.size() || now_.text[spoken_from_] == L'\n';
        spoken_before_ = before == L'\n' ? L"" : line_ends ? L"\n" : std::iswspace(before) ? L"" : L" ";
        now_.caret = now_.anchor = spoken_from_;
    }
    if (said.empty()) {  // it was only a noise
        now_ = std::move(undo_.back());
        undo_.pop_back();
        dictating_ = false;
    } else {
        said.insert(0, spoken_before_);
        if (finished && now_.caret == now_.text.size()) said += L'\n';
        now_.text.replace(spoken_from_, now_.caret - spoken_from_, said);
        now_.caret = now_.anchor = spoken_from_ + said.size();
        if (finished) dictating_ = false;
    }
    layout_.Reset();
    goal_x_ = -1;
    blink_ = 0;
    reveal_ = true;
}

size_t Editor::previous(size_t at) const {
    if (!at) return 0;
    float x, y;
    DWRITE_HIT_TEST_METRICS m{};
    if (layout_ && SUCCEEDED(layout_->HitTestTextPosition(UINT32(at - 1), FALSE, &x, &y, &m)) && m.textPosition < at) return m.textPosition;
    return at - 1;
}
size_t Editor::next(size_t at) const {
    if (at >= now_.text.size()) return now_.text.size();
    float x, y;
    DWRITE_HIT_TEST_METRICS m{};
    if (layout_ && SUCCEEDED(layout_->HitTestTextPosition(UINT32(at), FALSE, &x, &y, &m)) && m.textPosition + m.length > at)
        return std::min<size_t>(m.textPosition + m.length, now_.text.size());
    return at + 1;
}

size_t Editor::word(size_t at, int direction) const {
    auto kind = [&](size_t i) { wchar_t c = now_.text[i]; return std::iswspace(c) ? 0 : std::iswalnum(c) || c == L'_' || c >= 0x80 ? 1 : 2; };
    if (direction < 0) {
        while (at && kind(at - 1) == 0) --at;
        if (at) for (int k = kind(at - 1); at && kind(at - 1) == k;) --at;
    } else {
        size_t n = now_.text.size();
        if (at < n) for (int k = kind(at); k && at < n && kind(at) == k;) ++at;
        while (at < n && kind(at) == 0) ++at;
    }
    return at;
}

void Editor::copy(HWND window) const {
    if (from() == to() || !OpenClipboard(window)) return;
    std::wstring text;
    for (wchar_t c : std::wstring_view(now_.text).substr(from(), to() - from())) (c == L'\n' ? text += L'\r' : text) += c;
    EmptyClipboard();
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
        std::copy_n(text.c_str(), text.size() + 1, static_cast<wchar_t*>(GlobalLock(memory)));
        GlobalUnlock(memory);
        if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
    }
    CloseClipboard();
}

void Editor::paste(HWND window) {
    if (!OpenClipboard(window)) return;
    std::wstring text;
    if (HANDLE memory = GetClipboardData(CF_UNICODETEXT))
        if (auto* data = static_cast<const wchar_t*>(GlobalLock(memory))) {
            text.assign(data, wcsnlen(data, std::min<size_t>(GlobalSize(memory) / sizeof(wchar_t), 1'000'000)));
            GlobalUnlock(memory);
        }
    CloseClipboard();
    replace(from(), to(), plain(text), Edit::other);
}

bool Editor::key(HWND window, unsigned vk, bool ctrl, bool shift) {
    auto& [text, caret, anchor] = now_;
    auto vertical = [&](float dy) {
        auto p = caret_point(caret);
        if (goal_x_ < 0) goal_x_ = p.x;
        float y = p.y + line / 2 + dy;
        move(y < 0 ? 0 : y > content_height_ ? text.size() : at_point(goal_x_, y), shift, true);
    };
    switch (vk) {
    case VK_LEFT: move(!shift && from() != to() && !ctrl ? from() : ctrl ? word(caret, -1) : previous(caret), shift); return true;
    case VK_RIGHT: move(!shift && from() != to() && !ctrl ? to() : ctrl ? word(caret, 1) : next(caret), shift); return true;
    case VK_UP: vertical(-line); return true;
    case VK_DOWN: vertical(line); return true;
    case VK_PRIOR: vertical(-page_.h + line); return true;
    case VK_NEXT: vertical(page_.h - line); return true;
    case VK_HOME: move(ctrl ? 0 : at_point(-1, caret_point(caret).y + line / 2), shift); return true;
    case VK_END: {
        size_t end = ctrl ? text.size() : at_point(1e6f, caret_point(caret).y + line / 2);
        move(end, shift);
        return true;
    }
    case VK_BACK:
        if (from() != to()) replace(from(), to(), L"", Edit::other);
        else replace(ctrl ? word(caret, -1) : previous(caret), caret, L"", Edit::deleting);
        return true;
    case VK_DELETE:
        if (from() != to()) { if (shift) copy(window); replace(from(), to(), L"", Edit::other); }
        else replace(caret, ctrl ? word(caret, 1) : next(caret), L"", Edit::deleting);
        return true;
    case VK_INSERT:
        if (ctrl) copy(window);
        else if (shift) paste(window);
        return ctrl || shift;
    }
    if (!ctrl) return false;
    switch (vk) {
    case 'A': anchor = 0; caret = text.size(); blink_ = 0; return true;
    case 'C': copy(window); return true;
    case 'X': copy(window); replace(from(), to(), L"", Edit::other); return true;
    case 'V': paste(window); return true;
    case 'Z': shift ? restore(redo_, undo_) : restore(undo_, redo_); return true;
    case 'Y': restore(redo_, undo_); return true;
    }
    return false;
}

// ---- Mouse ---------------------------------------------------------------------------------------------

void Editor::mouse_down(float x, float y, int clicks, bool shift) {
    size_t at = at_point(x - page_.x, y - page_.y + scroll_spring_.value);
    clicks_ = clicks;
    if (clicks == 1) { move(at, shift); word_from_ = word_to_ = now_.anchor; return; }
    if (clicks == 2) {
        word_to_ = at;
        while (word_to_ < now_.text.size() && !std::iswspace(now_.text[word_to_])) ++word_to_;
        word_from_ = at;
        while (word_from_ && !std::iswspace(now_.text[word_from_ - 1])) --word_from_;
    } else {
        size_t start = at ? now_.text.rfind(L'\n', at - 1) : std::wstring::npos, end = now_.text.find(L'\n', at);
        word_from_ = start == std::wstring::npos ? 0 : start + 1;
        word_to_ = end == std::wstring::npos ? now_.text.size() : end + 1;
    }
    move(word_from_, false);
    move(word_to_, true);
}
void Editor::mouse_drag(float x, float y) {
    size_t at = at_point(x - page_.x, y - page_.y + scroll_spring_.value);
    if (clicks_ > 1) {  // never lose what the double click took
        now_.anchor = at < word_from_ ? word_to_ : word_from_;
        at = at < word_from_ ? at : std::max(at, word_to_);
    }
    move(at, true);
}
void Editor::wheel(float pixels) {
    reveal_ = false;
    scroll_ = std::clamp(scroll_ - pixels, 0.f, std::max(0.f, content_height_ - page_.h));
}

// ---- Layout and painting -------------------------------------------------------------------------------

void Editor::lay_out(Gfx& gfx, float width) {
    if (layout_ && layout_width_ == width) return;
    layout_width_ = width;
    if (FAILED(gfx.dwrite()->CreateTextLayout(now_.text.data(), UINT32(now_.text.size()), gfx.format(Font::text, font_size), width, 1e6f, &layout_))) return;
    layout_->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    layout_->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line, line * 0.68f);
    DWRITE_TEXT_METRICS m{};
    layout_->GetMetrics(&m);
    content_height_ = std::max(m.height, line);
}

size_t Editor::at_point(float x, float y) const {
    if (!layout_) return now_.caret;
    BOOL trailing, inside;
    DWRITE_HIT_TEST_METRICS m{};
    layout_->HitTestPoint(x, y, &trailing, &inside, &m);
    size_t at = m.textPosition + (trailing ? m.length : 0);
    // Past the end of a line, stay on it rather than after its line break.
    if (trailing && at > 0 && at <= now_.text.size() && now_.text[at - 1] == L'\n' && y < m.top + m.height) --at;
    return std::min(at, now_.text.size());
}
D2D1_POINT_2F Editor::caret_point(size_t at) const {
    D2D1_POINT_2F p{};
    DWRITE_HIT_TEST_METRICS m{};
    if (layout_) layout_->HitTestTextPosition(UINT32(at), FALSE, &p.x, &p.y, &m);
    return p;
}

void Editor::place_ime(HWND window) const {
    HIMC context = ImmGetContext(window);
    if (!context) return;
    float scale = window_dpi(window) / 96;
    auto p = caret_point(now_.caret);
    COMPOSITIONFORM form{};
    form.dwStyle = CFS_POINT;
    form.ptCurrentPos = {LONG((page_.x + p.x) * scale), LONG((page_.y + p.y - scroll_spring_.value + 3) * scale)};
    ImmSetCompositionWindow(context, &form);
    LOGFONTW font{};
    font.lfHeight = -LONG(font_size * scale);
    wcscpy_s(font.lfFaceName, L"Segoe UI");
    ImmSetCompositionFontW(context, &font);
    ImmReleaseContext(window, context);
}

bool Editor::paint(Gfx& gfx, Rect area, const Colors& colors, bool focused, bool still, float dt) {
    area_ = area;
    page_ = {area.x + padding_x, area.y + padding_y, std::min(area.w - 2 * padding_x, widest), area.h - padding_y - 12};
    if (page_.w < 40 || page_.h < line) return false;
    lay_out(gfx, std::floor(page_.w));

    auto caret = caret_point(now_.caret);
    if (reveal_) {
        if (caret.y < scroll_) scroll_ = caret.y;
        if (caret.y + line > scroll_ + page_.h) scroll_ = caret.y + line - page_.h;
        reveal_ = false;
    }
    scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, content_height_ - page_.h));
    scroll_spring_.step(scroll_, snappy, dt);
    constexpr SpringConfig quick{2600, 102};
    if (!caret_placed_ || still || std::fabs(caret.y - caret_y_.value) > page_.h) {
        caret_x_ = {caret.x};
        caret_y_ = {caret.y};
        if (still || !caret_placed_) scroll_spring_ = {scroll_};
        caret_placed_ = true;
    }
    caret_x_.step(caret.x, quick, dt);
    caret_y_.step(caret.y, quick, dt);
    bool moving = !scroll_spring_.settled(scroll_, 0.1f) || !caret_x_.settled(caret.x, 0.1f) || !caret_y_.settled(caret.y, 0.1f);
    if (!moving) { scroll_spring_ = {scroll_}; caret_x_ = {caret.x}; caret_y_ = {caret.y}; }

    float top = page_.y - scroll_spring_.value;
    gfx.push(area.inset(1), 1, true);
    if (from() != to()) {
        UINT32 count = 0;
        layout_->HitTestTextRange(UINT32(from()), UINT32(to() - from()), page_.x, top, nullptr, 0, &count);
        std::vector<DWRITE_HIT_TEST_METRICS> boxes(count);
        if (count && SUCCEEDED(layout_->HitTestTextRange(UINT32(from()), UINT32(to() - from()), page_.x, top, boxes.data(), count, &count)))
            for (auto& b : boxes) gfx.fill({b.left, b.top, std::max(b.width, 6.f), b.height}, 0, colors.selection);
    }
    if (now_.text.empty()) gfx.text("Write anything", Font::text, font_size, colors.faint, page_.x, page_.y + (line - Gfx::line_height(font_size)) / 2);
    gfx.draw(layout_.Get(), page_.x, top, colors.ink);

    UINT period = GetCaretBlinkTime();
    blink_ += dt * 1000;
    bool lit = period == INFINITE || blink_ < 500 || int(blink_ / float(period)) % 2 == 0;
    if (focused && lit) gfx.fill({page_.x + caret_x_.value - 0.5f, top + caret_y_.value + 4, 2, line - 8}, 1, colors.caret);
    gfx.pop();
    return moving;
}
