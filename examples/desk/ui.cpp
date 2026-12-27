#include "ui.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#define CLAY_IMPLEMENTATION
#include "clay.h"
#ifdef __clang__
#pragma clang diagnostic pop
#pragma clang diagnostic ignored "-Wmissing-designated-field-initializers"
#endif

static constexpr float card_width = 336, drawer_width = 404, margin = 14, title_height = 44;

Theme make_theme(bool dark) {
    Theme t{dark};
    constexpr unsigned light_ink[] = {0xfdfdfc, 0xf9f9f8, 0xf1f0ef, 0xe9e8e6, 0xe2e1de, 0xdad9d6, 0xcfceca, 0xbcbbb5, 0x8d8d86, 0x82827c, 0x63635e, 0x21201c};
    constexpr unsigned dark_ink[] = {0x111110, 0x191918, 0x222221, 0x2a2a28, 0x31312e, 0x3b3a37, 0x494844, 0x62605b, 0x6f6d66, 0x7c7b74, 0xb5b3ad, 0xeeeeec};
    for (int i = 0; i < 12; ++i) t.ink[size_t(i) + 1] = hex(dark ? dark_ink[i] : light_ink[i]);
    t.accent = hex(dark ? 0xf0764a : 0xd9532c);
    t.ground = dark ? hex(0x191918).with(0.80f) : hex(0xf6f5f3).with(0.74f);
    t.well = dark ? hex(0x10100f).with(0.86f) : hex(0xefeeec).with(0.80f);
    t.card = dark ? t.ink[3] : hex(0xffffff);
    return t;
}

static Clay_Color clay(Color c) { return {c.r * 255, c.g * 255, c.b * 255, c.a * 255}; }
static Rect rect(Clay_BoundingBox b) { return {b.x, b.y, b.width, b.height}; }
static constexpr float folded = 0.01f;  // Clay takes a fixed size of 0 to mean "no limit"
static uint16_t u16(float v) { return uint16_t(std::max(0.f, v)); }
static std::string ms(double v) { return std::to_string(int(v + 0.5)) + "ms"; }

Ui::Ui(Actions actions) : act_(std::move(actions)) {
    Clay_SetMaxElementCount(4096);
    size_t size = Clay_MinMemorySize();
    clay_memory_ = std::malloc(size);
    Clay_Initialize(Clay_CreateArenaWithCapacityAndMemory(size, clay_memory_), {800, 600}, {[](Clay_ErrorData e) {
        OutputDebugStringA((std::string(e.errorText.chars, size_t(e.errorText.length)) + "\n").c_str());
    }});
    Clay_SetCullingEnabled(false);  // it drops the start of an off-screen clip but not its end, which would unbalance ours
    Clay_SetMeasureTextFunction([](Clay_StringSlice s, Clay_TextElementConfig* c, void* self) -> Clay_Dimensions {
        auto m = static_cast<Ui*>(self)->gfx_->measure({s.chars, size_t(s.length)}, Font(c->fontId), float(c->fontSize) / 2);
        return {m.width, m.height};
    }, this);
}
Ui::~Ui() { std::free(clay_memory_); }

// ---- What to show --------------------------------------------------------------------------------------

void Ui::show(const molt::Tree& tree, int version) {
    std::vector<Card> next;
    bool inside = false;
    for (auto& node : tree) {
        if (node.kind == "end") { inside = false; continue; }
        bool opens = node.kind == "card";
        if (opens || !inside) {
            std::string id = opens ? node.id : "";
            while (std::ranges::any_of(next, [&](auto& c) { return c.id == id; })) id += "+";
            next.push_back({id, opens ? node.label : "", {}});
            inside = true;
        }
        if (!opens) next.back().nodes.push_back(node);
    }
    auto ids = [](const std::vector<Card>& cards) {
        std::vector<std::string> out;
        for (auto& c : cards) if (!c.gone && c.id != "\x01notice") out.push_back(c.id);
        return out;
    };
    auto before = ids(cards_);
    if (!cards_.empty())
        for (auto& c : next)
            if (std::ranges::none_of(cards_, [&](auto& old) { return old.id == c.id && !old.gone && old.nodes.size() >= c.nodes.size(); })) reveal_ = c.id, reveal_wait_ = 3;
    for (size_t i = 0; i < cards_.size(); ++i) {  // cards that went away stay until they have folded up
        if (std::ranges::any_of(next, [&](auto& c) { return c.id == cards_[i].id; })) continue;
        cards_[i].gone = true;
        next.insert(next.begin() + std::ptrdiff_t(std::min(i, next.size())), std::move(cards_[i]));
    }
    for (auto& c : next)
        for (auto& old : cards_) if (old.id == c.id) c.column = old.column;
    stay_ = before == ids(next) && (stay_ || version != shown_);
    shown_ = version;
    cards_ = std::move(next);
}

bool Ui::shows_timer(const std::string& id) const {
    for (auto& c : cards_)
        for (auto& n : c.nodes)
            if (!c.gone && n.kind == "timer" && n.id == id) return true;
    return false;
}

// ---- Input ---------------------------------------------------------------------------------------------

void Ui::hit(const std::string& id, Rect r, std::function<void()> click) {
    for (auto& c : clips_) {  // only what can be seen can be clicked
        float right = std::min(r.right(), c.rect.right()), bottom = std::min(r.bottom(), c.rect.bottom());
        r.x = std::max(r.x, c.rect.x);
        r.y = std::max(r.y, c.rect.y);
        r.w = right - r.x;
        r.h = bottom - r.y;
    }
    if (r.w > 0 && r.h > 0) next_hits_.push_back({id, r, std::move(click)});
}
const Ui::Hit* Ui::hit_at(float x, float y) const {
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it)
        if (it->rect.contains(x, y)) return &*it;
    return nullptr;
}
const Rect* Ui::find(const std::string& id) const {
    for (auto& h : hits_)
        if (h.id == id) return &h.rect;
    return nullptr;
}
std::vector<Ui::Control> Ui::controls() const {
    std::vector<Control> out;
    for (auto& h : hits_) {
        if (h.id == "panel" || h.id == "timeline") continue;
        Control c{h.id, "app", "", "", h.rect};
        for (auto& card : cards_)
            for (auto& n : card.nodes) {
                if (n.id.empty() || card.gone) continue;
                if (h.id == n.id) c.kind = n.kind, c.label = n.label, c.value = n.value;
                else if (n.kind == "steps" && h.id.starts_with(n.id + "/")) {
                    int step = std::atoi(h.id.c_str() + n.id.size() + 1);
                    c.kind = "step", c.label = n.label + " " + std::to_string(step), c.value = step <= std::atoi(n.value.c_str()) ? "on" : "off";
                }
                else if (n.kind == "timer" && (h.id == n.id + "/toggle" || h.id == n.id + "/reset")) {
                    auto t = timers.find(n.id);
                    c.kind = h.id.ends_with("/toggle") ? "timer" : "timer-reset";
                    c.label = n.label;
                    c.value = t != timers.end() && t->second.ends ? "running" : "stopped";
                }
            }
        out.push_back(std::move(c));
    }
    if (find("timeline"))
        for (size_t i = 0; i < versions.size(); ++i)
            out.push_back({"v" + std::to_string(versions[i].version), "version", versions[i].label, "",
                           Rect{track_.x + track_.w * float(i) / float(versions.size() - 1) - 9, track_.y - 9, 18, 18}});
    return out;
}
bool Ui::over_control(float x, float y) const { return hit_at(x, y) != nullptr; }
Rect Ui::maximize_button() const { auto* r = find("maximize"); return r ? *r : Rect{}; }

void Ui::mouse_move(float x, float y) {
    mouse_x_ = x;
    mouse_y_ = y;
    auto* h = hit_at(x, y);
    hover_ = h ? h->id : "";
    if (pressed_ == "editor") editor.mouse_drag(x, y);
    if (dragging_) scrub_to(x);
}
void Ui::mouse_leave() {
    mouse_x_ = mouse_y_ = -1;
    if (pressed_.empty()) hover_.clear();
}
void Ui::mouse_down(float x, float y, int clicks, bool shift) {
    mouse_move(x, y);
    pressed_ = hover_;
    if (pressed_ == "editor") editor.mouse_down(x, y, clicks, shift);
    else if (pressed_ == "timeline") { dragging_ = true; scrub_to(x); }
    else if (!pressed_.empty() && pressed_ != "panel" && pressed_ != "minimize" && pressed_ != "maximize" && pressed_ != "close") act_.tick();
}
void Ui::mouse_up() {
    std::string id = std::exchange(pressed_, "");
    dragging_ = false;
    if (id.empty() || id != hover_) return;
    for (auto& h : hits_)
        if (h.id == id && h.click) { auto click = h.click; click(); return; }
}
void Ui::wheel(float x, float y, float pixels) {
    auto scroll = [&](float& at, float content, float view) { at = std::clamp(at - pixels, 0.f, std::max(0.f, content - view)); };
    reveal_.clear();
    if (drawer_.contains(x, y)) scroll(code_scroll_, code_content_, drawer_.h - 70);
    else if (column_.contains(x, y)) scroll(column_scroll_, column_content_, column_view_);
    else editor.wheel(pixels);
}

// ---- Drawing helpers -----------------------------------------------------------------------------------

static Clay_String borrow(std::deque<std::string>& arena, std::string s) {
    auto& kept = arena.emplace_back(std::move(s));
    return {false, int32_t(kept.size()), kept.c_str()};
}
void Ui::text(const std::string& s, Font font, float size, Color c) {  // Clay sizes are whole numbers; ours go in halves
    CLAY_TEXT(borrow(strings_, s), CLAY_TEXT_CONFIG({.textColor = clay(c), .fontId = uint16_t(font), .fontSize = u16(size * 2)}));
}
void Ui::paint(float w, float h, std::function<void(Rect)> draw) {
    paints_.push_back(std::move(draw));
    CLAY({.layout = {.sizing = {w ? CLAY_SIZING_FIXED(w) : CLAY_SIZING_GROW(0), h ? CLAY_SIZING_FIXED(h) : CLAY_SIZING_GROW(0)}},
          .custom = {.customData = &paints_.back()}}) {}
}
std::string Ui::fit(const std::string& s, Font font, float size, float width) {
    if (gfx_->measure(s, font, size).width <= width) return s;
    std::string cut = s;
    while (!cut.empty() && gfx_->measure(cut + "…", font, size).width > width) {
        while (cut.size() > 1 && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80) cut.pop_back();
        cut.pop_back();
    }
    while (!cut.empty() && cut.back() == ' ') cut.pop_back();
    return cut + "…";
}

// Lifted off the page: tight drops and a hairline, no big blurs.
void Ui::raised(Rect r, float radius, Color fill, float opacity) {
    if (theme.dark) {
        gfx_->shadow(r, radius, 1, 2, hex(0).with(0.5f * opacity));
        gfx_->shadow(r, radius, 3, 6, hex(0).with(0.34f * opacity));
    } else {
        gfx_->shadow(r, radius, 1, 2, theme.ink[12].with(0.10f * opacity));
        gfx_->shadow(r, radius, 3, 6, theme.ink[12].with(0.07f * opacity));
    }
    gfx_->fill(r, radius, fill.with(opacity));
    gfx_->outline(theme.dark ? r : r.inset(-1), theme.dark ? radius : radius + 1, theme.dark ? theme.ink[6].with(0.8f * opacity) : theme.ink[12].with(0.075f * opacity));
}
// Pressed into it: a shadow inside the top edge.
void Ui::recessed(Rect r, float radius, Color fill) {
    gfx_->fill(r, radius, fill);
    Color shade = theme.dark ? hex(0) : theme.ink[12];
    gfx_->push({r.x, r.y, r.w, std::min(r.h, radius + 6)}, 1, true);  // which also hides the sides of these outlines
    for (int i = 0; i < 4; ++i) gfx_->outline({r.x - 2, r.y + float(i) * 0.9f, r.w + 4, r.h + 8}, radius + 2, shade.with((theme.dark ? 0.28f : 0.035f) * (1 - float(i) * 0.25f)));
    gfx_->pop();
    gfx_->outline(r, radius, theme.dark ? theme.ink[12].with(0.06f) : theme.ink[12].with(0.075f));
}
void Ui::scaled(Rect r, float scale, const std::function<void()>& draw) {
    auto before = gfx_->transform();
    gfx_->set_transform(D2D1::Matrix3x2F::Scale(scale, scale, {r.cx(), r.cy()}) * *D2D1::Matrix3x2F::ReinterpretBaseType(&before));
    draw();
    gfx_->set_transform(before);
}

void Ui::button(const std::string& id, const std::string& label, Style style, std::function<void()> click) {
    float width = gfx_->measure(label, Font::strong, 12.5f).width + 26;
    paint(std::ceil(width), 30, [=, this, click = std::move(click)](Rect r) {
        hit(id, r, click);
        float over = hover(id), down = press(id);
        scaled(r, 1 - 0.035f * down, [&] {
            Color ink = theme.ink[12];
            if (style == Style::primary) {
                gfx_->shadow(r, 8, 1, 2, hex(0).with(0.18f * (1 - down)));
                gfx_->fill(r, 8, mix(ink, theme.dark ? hex(0xffffff) : theme.ink[11], over * (theme.dark ? 0.8f : 0.35f)));
                ink = theme.ink[1];
            } else if (style == Style::raised) {
                raised(r, 8, mix(theme.dark ? theme.ink[5] : theme.card, theme.ink[theme.dark ? 6 : 3], std::max(over * 0.6f, down)));
            } else {
                gfx_->fill(r, 8, theme.ink[12].with(0.06f * over + 0.04f * down));
                ink = mix(theme.ink[11], theme.ink[12], over);
            }
            gfx_->text_centered(label, Font::strong, 12.5f, ink, r);
        });
    });
}
void Ui::icon_button(const std::string& id, const char* icon, bool lit, std::function<void()> click) {
    paint(32, 32, [=, this, click = std::move(click)](Rect r) {
        hit(id, r, click);
        float over = hover(id), down = press(id), on = springs_.to("lit:" + id, lit ? 1.f : 0.f);
        scaled(r, 1 - 0.06f * down, [&] {
            gfx_->fill(r, 8, theme.ink[12].with(0.06f * std::max(over, on) + 0.04f * down));
            gfx_->text_centered(icon, Font::icon, 15, mix(theme.ink[theme.dark ? 10 : 10], theme.ink[12], std::max(over, on)), r);
        });
    });
}

// ---- Layout --------------------------------------------------------------------------------------------

bool Ui::frame(Gfx& gfx, float dt, double now, double unix_now) {
    gfx_ = &gfx;
    dt_ = dt;
    now_ = now;
    again_ = false;
    springs_.reduced = reduced_motion;
    springs_.begin(dt);
    strings_.clear();
    paints_.clear();
    groups_.clear();
    next_hits_.clear();

    Clay_SetLayoutDimensions({gfx.width(), gfx.height()});
    Clay_BeginLayout();
    layout(unix_now);
    Clay_RenderCommandArray commands = Clay_EndLayout();

    gfx.begin();
    gfx.fill({0, 0, gfx.width(), gfx.height()}, 0, theme.ground);
    render(&commands);
    if (ghost.visible) {
        float down = springs_.to("ghost", pressed_.empty() ? 0.f : 1.f);
        Rect ring = Rect{ghost.x - 11, ghost.y - 11, 22, 22}.inset(3 * down);
        gfx.shadow(ring, ring.w / 2, 1, 4, hex(0).with(0.25f));
        gfx.fill(ring, ring.w / 2, hex(0xffffff).with(0.38f + 0.2f * down));
        gfx.outline(ring, ring.w / 2, hex(0x21201c).with(0.7f), 1.5f);
    }
    if (!gfx.end()) throw std::runtime_error("the graphics device was lost");

    std::erase_if(cards_, [&](Card& c) { return c.gone && springs_.to("card:" + c.id, 0, gentle) < 1; });
    hits_ = std::move(next_hits_);
    if (mouse_x_ >= 0 && pressed_.empty()) {  // things may have moved under a still pointer
        auto* h = hit_at(mouse_x_, mouse_y_);
        std::string over = h ? h->id : "";
        if (over != hover_) { hover_ = over; again_ = true; }
    }
    return again_ || springs_.moving();
}

void Ui::layout(double unix_now) {
    CLAY({.id = CLAY_ID("root"), .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)}, .layoutDirection = CLAY_TOP_TO_BOTTOM}}) {
        title_bar();
        CLAY({.id = CLAY_ID("body"), .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)}, .padding = {u16(margin), u16(margin), 0, 0}}}) {
            paint(0, 0, [this](Rect r) {
                well_ = r;
                hit("editor", r, nullptr);
                recessed(r, 12, theme.well);
                Editor::Colors colors{theme.ink[12], theme.ink[theme.dark ? 9 : 9], theme.accent, theme.accent.with(theme.dark ? 0.30f : 0.20f)};
                again_ |= editor.paint(*gfx_, r, colors, focused, reduced_motion, dt_);
            });
            card_column(unix_now);
            code_drawer();
        }
        footer();
    }
    pill_overlay();
}

void Ui::title_bar() {
    CLAY({.id = CLAY_ID("title"), .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(title_height)}, .padding = {u16(margin + 6), 0, 0, 0}, .childGap = 8, .childAlignment = {.y = CLAY_ALIGN_Y_CENTER}}}) {
        text("Desk", Font::strong, 12.5f, theme.ink[focused ? 12 : 10]);
        if (!mode.empty()) text(mode, Font::text, 12.5f, theme.ink[10]);
        CLAY({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)}}}) {}
        CLAY({.layout = {.sizing = {CLAY_SIZING_FIT(0), CLAY_SIZING_GROW(0)}}}) {
            auto caption = [&](const char* id, const char* icon, std::function<void()> click) {
                paint(46, 32, [=, this](Rect r) {
                    hit(id, r, click);
                    bool closes = std::string_view(id) == "close";
                    float over = hover(id), down = press(id);
                    gfx_->fill(r, 0, closes ? hex(0xc42b1c).with(over * (1 - 0.15f * down)) : theme.ink[12].with(0.07f * over + 0.04f * down));
                    gfx_->text_centered(icon, Font::icon, 10, closes ? mix(theme.ink[12], hex(0xffffff), over) : theme.ink[focused ? 12 : 10], r);
                });
            };
            caption("minimize", "", act_.minimize);
            caption("maximize", maximized ? "" : "", act_.maximize);
            caption("close", "", act_.close);
        }
    }
}

void Ui::card_column(double unix_now) {
    Card* own = nullptr;
    for (auto& c : cards_) if (c.id == "\x01notice") own = &c;
    if (!notice.empty() && !own) own = &*cards_.insert(cards_.begin(), {"\x01notice", "", {}});
    if (own) {
        own->gone = notice.empty();
        if (!own->gone) { own->title = notice_title; own->nodes = {{"text", "", notice, "", ""}, {"dismiss", "", "", "", ""}}; }
    }

    // Cards that don't fit under each other go on in a second column, if the window has room for one.
    // The first is filled before the second is begun; if both would overflow, they share what there is.
    std::vector<Card*> here;
    std::vector<float> below{0};  // how far down each card would end if they were all in one column
    for (auto& c : cards_) {
        if (c.gone) continue;
        auto inner = Clay_GetElementData(CLAY_SID(borrow(strings_, "in:card:" + c.id)));
        here.push_back(&c);
        below.push_back(below.back() + (inner.found ? inner.boundingBox.height : 0));
    }
    size_t split = here.size();
    float fits = column_view_ + margin - 8;
    if (gfx_->width() >= 1100 && column_view_ > 0 && below.back() > fits) {
        auto tallest = [&](size_t n) { return std::max({below[n], below.back() - below[n], fits}); };
        for (size_t n = here.size(); n-- > 1;) if (tallest(n) < tallest(split)) split = n;
    }
    if (stay_ && !std::ranges::is_sorted(here, {}, &Card::column)) stay_ = false;
    if (stay_) split = size_t(std::ranges::count(here, 0, &Card::column));  // it scrolls instead
    for (size_t i = 0; i < here.size(); ++i) here[i]->column = i >= split;
    int columns = here.empty() ? 0 : split < here.size() ? 2 : 1;
    float room = gfx_->width() - (code_open ? drawer_width + margin : 0);  // the code covers the second column first, then both
    int shown = std::min(columns, room >= 1100 ? 2 : room >= 680 ? 1 : 0);
    float width = std::max(folded, springs_.to("column", float(shown) * (card_width + margin), gentle));

    auto view = Clay_GetElementData(CLAY_ID("column")), content = Clay_GetElementData(CLAY_ID("cards"));
    column_ = view.found ? rect(view.boundingBox) : Rect{};
    column_view_ = column_.h;
    column_content_ = content.found ? content.boundingBox.height : 0;
    if (!reveal_.empty()) {  // follow a new card down as it opens, or one that grows
        auto box = Clay_GetElementData(CLAY_SID(borrow(strings_, "card:" + reveal_)));
        auto inner = Clay_GetElementData(CLAY_SID(borrow(strings_, "in:card:" + reveal_)));
        if (box.found && inner.found && content.found) {
            float top = box.boundingBox.y - content.boundingBox.y, bottom = top + inner.boundingBox.height - margin + 8;
            if (bottom > column_scroll_ + column_view_) column_scroll_ = bottom - column_view_;
            column_scroll_ = std::min(column_scroll_, top);
            if (--reveal_wait_ < 0 && std::fabs(box.boundingBox.height - inner.boundingBox.height) < 0.5f) reveal_.clear();
        }
        if (std::ranges::none_of(cards_, [&](auto& c) { return c.id == reveal_ && !c.gone; })) reveal_.clear();
    }
    float limit = std::max(0.f, column_content_ - margin + 8 - column_view_);
    column_scroll_ = std::clamp(column_scroll_, 0.f, limit);
    float scroll = springs_.to("column-scroll", column_scroll_);

    groups_.push_back({1, 1, std::clamp(scroll, 0.f, 28.f), std::clamp(limit - scroll, 0.f, 36.f)});
    CLAY({.id = CLAY_ID("column"), .layout = {.sizing = {CLAY_SIZING_FIXED(width), CLAY_SIZING_GROW(0)}, .padding = {u16(margin), 0, 1, 0}},
          .clip = {.horizontal = true, .vertical = true, .childOffset = {0, -scroll}}, .userData = &groups_.back()}) {
        CLAY({.id = CLAY_ID("cards"), .layout = {.sizing = {CLAY_SIZING_FIT(0), CLAY_SIZING_FIT(0)}, .childGap = u16(margin)}}) {
            for (int i = 0; i < 2; ++i)
                CLAY({.layout = {.sizing = {CLAY_SIZING_FIXED(card_width), CLAY_SIZING_FIT(0)}, .layoutDirection = CLAY_TOP_TO_BOTTOM}})
                    for (auto& c : cards_) if (c.column == i) card(c, unix_now);
        }
    }
}

// A card's height is a spring chasing its natural height, so arriving, growing, shrinking and leaving are one motion.
void Ui::card(Card& c, double unix_now) {
    std::string key = "card:" + c.id;
    auto inner_id = CLAY_SID(borrow(strings_, "in:" + key));
    auto inner = Clay_GetElementData(inner_id);
    float natural = inner.found ? inner.boundingBox.height : 0;
    float height = std::max(folded, springs_.to(key, c.gone ? 0 : natural, gentle, 0));
    float shown = std::clamp(springs_.to("fade:" + key, c.gone ? 0.f : 1.f, c.gone ? SpringConfig{420, 41} : gentle, 0), 0.f, 1.f);
    if (!inner.found) again_ = true;  // measured only now
    float last = springs_.to("natural:" + key, natural, {1e5f, 1e3f});
    if (std::fabs(last - natural) > 0.5f) again_ = true;

    groups_.push_back({shown, 0.96f + 0.04f * shown});
    CLAY({.id = CLAY_SID(borrow(strings_, key)), .layout = {.sizing = {CLAY_SIZING_FIXED(card_width), CLAY_SIZING_FIXED(height)}},
          .clip = {.vertical = true}, .userData = &groups_.back()}) {
        CLAY({.id = inner_id, .layout = {.sizing = {CLAY_SIZING_FIXED(card_width), CLAY_SIZING_FIT(0)}, .padding = {1, 1, 0, u16(margin)}}}) {
            paints_.push_back([this](Rect r) { hit("panel", r, nullptr); raised(r, 12, theme.card); });
            CLAY({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0)}, .padding = {18, 18, 15, 17}, .childGap = 12, .layoutDirection = CLAY_TOP_TO_BOTTOM},
                  .custom = {.customData = &paints_.back()}}) {
                if (!c.title.empty()) text(fit(c.title, Font::strong, 13, card_width - 38), Font::strong, 13, theme.ink[12]);
                bool first_stat = true;
                for (auto& node : c.nodes) {
                    widget(c, node, first_stat, unix_now);
                    if (node.kind == "stat") first_stat = false;
                }
            }
        }
    }
}

static std::vector<std::string> split(const std::string& s, char by) {  // every cell and row is terminated
    std::vector<std::string> out;
    for (size_t at = 0, end; (end = s.find(by, at)) != s.npos; at = end + 1) out.push_back(s.substr(at, end - at));
    return out;
}

void Ui::widget(const Card& c, const molt::Node& n, bool first_stat, double unix_now) {
    constexpr float inner = card_width - 38;
    auto& ink = theme.ink;
    if (n.kind == "text") {
        CLAY({.layout = {.sizing = {CLAY_SIZING_FIXED(inner), CLAY_SIZING_FIT(0)}}}) { text(n.label, Font::text, 12.5f, ink[11]); }
    } else if (n.kind == "dismiss") {
        button("notice/dismiss", "Dismiss", Style::raised, act_.dismiss_notice);
    } else if (n.kind == "stat") {
        float size = first_stat ? 32.f : 21.f;
        CLAY({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0)}, .layoutDirection = CLAY_TOP_TO_BOTTOM}}) {
            text(fit(n.label, Font::text, 12.5f, inner), Font::text, 12.5f, ink[11]);
            paint(0, Gfx::line_height(size) - 2, [=, this](Rect r) {
                std::string value = fit(n.value, Font::display, size, r.w);
                gfx_->text(value, Font::display, size, theme.ink[12], r.x - 1, r.y - 1);
                float used = gfx_->measure(value, Font::display, size).width + 10, room = r.w - used;
                if (!n.list.empty() && room > 30)
                    gfx_->text(fit(n.list, Font::text, 12.5f, room), Font::text, 12.5f, theme.ink[theme.dark ? 11 : 11], r.x + used, r.y + size * 1.08f - 13.5f);
            });
        }
    } else if (n.kind == "badge") {
        std::string label = fit(n.label, Font::text, 12, inner - 18);
        paint(std::ceil(gfx_->measure(label, Font::text, 12).width) + 18, 24, [=, this](Rect r) {
            gfx_->fill(r, 7, theme.ink[12].with(theme.dark ? 0.09f : 0.055f));
            gfx_->text_centered(label, Font::text, 12, theme.ink[11], r);
        });
    } else if (n.kind == "progress") {
        float target = std::clamp(float(std::atof(n.value.c_str())), 0.f, 1.f);
        CLAY({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0)}, .childGap = 7, .layoutDirection = CLAY_TOP_TO_BOTTOM}}) {
            if (!n.label.empty()) text(fit(n.label, Font::number, 12.5f, inner), Font::number, 12.5f, ink[11]);
            paint(0, 6, [=, this, key = "progress:" + c.id + ":" + std::to_string(&n - c.nodes.data())](Rect r) {
                float at = std::clamp(springs_.to(key, target, gentle, 0), 0.f, 1.f);
                gfx_->fill(r, 3, theme.ink[12].with(theme.dark ? 0.12f : 0.08f));
                if (at > 0.005f) gfx_->fill({r.x, r.y, std::max(6.f, r.w * at), r.h}, 3, theme.accent);
            });
        }
    } else if (n.kind == "sparkline") {
        std::vector<float> values;
        for (auto& cell : split(n.list, '\x1f')) values.push_back(float(std::atof(cell.c_str())));
        if (values.size() < 2) return;
        paint(0, 44, [=, this, key = "spark:" + c.id + ":" + std::to_string(&n - c.nodes.data()) + ":"](Rect r) {
            auto [low, high] = std::ranges::minmax(values);
            float base = std::min(0.f, low), range = std::max(high - base, 1e-6f);
            std::vector<D2D1_POINT_2F> points;
            for (size_t i = 0; i < values.size(); ++i) {
                float x = springs_.to(key + "x" + std::to_string(i), float(i) / float(values.size() - 1), gentle);
                float y = springs_.to(key + std::to_string(i), (values[i] - base) / range, gentle, 0);
                points.push_back({r.x + 3 + (r.w - 6) * x, r.bottom() - 4 - (r.h - 8) * y});
            }
            gfx_->polyline(points, theme.accent, 1.75f);
            gfx_->circle(points.back().x, points.back().y, 5, theme.card);
            gfx_->circle(points.back().x, points.back().y, 3, theme.accent);
        });
    } else if (n.kind == "table") {
        std::vector<std::vector<std::string>> rows;
        for (auto& row : split(n.list, '\x1e')) rows.push_back(split(row, '\x1f'));
        size_t columns = 0;
        for (auto& row : rows) columns = std::max(columns, row.size());
        if (!columns) return;
        paint(0, float(rows.size()) * 29, [=, this](Rect r) {
            float last = 0;  // the last column takes what it needs, the others share the rest
            for (auto& row : rows) if (row.size() == columns) last = std::max(last, gfx_->measure(row.back(), Font::number, 13).width);
            last = columns > 1 ? std::min(last, r.w * 0.6f) : r.w;
            float each = columns > 1 ? (r.w - last) / float(columns - 1) : 0;
            for (size_t y = 0; y < rows.size(); ++y) {
                float top = r.y + float(y) * 29;
                gfx_->fill({r.x, top, r.w, 1}, 0, theme.ink[12].with(theme.dark ? 0.08f : 0.07f));
                for (size_t x = 0; x < rows[y].size(); ++x) {
                    bool end = x + 1 == columns && columns > 1;
                    std::string cell = fit(rows[y][x], Font::number, 13, end ? last : (columns > 1 ? each : last) - 10);
                    float left = end ? r.right() - gfx_->measure(cell, Font::number, 13).width : r.x + each * float(x);
                    gfx_->text(cell, Font::number, 13, theme.ink[end ? 12 : 11], left, top + 5.5f);
                }
            }
        });
    } else if (n.kind == "button") {
        button(n.id, fit(n.label, Font::strong, 12.5f, inner - 26), Style::raised, [this, id = n.id] { act_.event(id, ""); });
    } else if (n.kind == "steps") {
        steps(n);
    } else if (n.kind == "timer") {
        timer(n, unix_now);
    } else if (n.kind == "check") {
        paint(0, 24, [=, this](Rect r) {
            hit(n.id, {r.x - 6, r.y - 4, r.w + 12, r.h + 8}, [this, id = n.id] { act_.event(id, ""); });
            float on = std::clamp(springs_.to("check:" + n.id, n.value == "1" ? 1.f : 0.f), 0.f, 1.f), over = hover(n.id), down = press(n.id);
            Rect box{r.x, r.y + 3, 18, 18};
            scaled(box, 1 - 0.1f * down, [&] {
                gfx_->fill(box, 5, mix(theme.dark ? theme.ink[2] : theme.ink[2], theme.ink[12], on));
                gfx_->outline(box, 5, mix(theme.ink[8], theme.ink[over > 0.5f ? 10 : 9], over).with(1 - on), 1.25f);
                if (on > 0.05f) {  // the tick draws itself: down the short arm, then up the long one
                    D2D1_POINT_2F a{box.x + 4.8f, box.y + 9.4f}, b{box.x + 7.8f, box.y + 12.3f}, e{box.x + 13.2f, box.y + 6.2f};
                    float s = std::min(1.f, on / 0.35f), l = std::clamp((on - 0.35f) / 0.65f, 0.f, 1.f);
                    std::vector<D2D1_POINT_2F> path{a, {a.x + (b.x - a.x) * s, a.y + (b.y - a.y) * s}};
                    if (l > 0) path.push_back({b.x + (e.x - b.x) * l, b.y + (e.y - b.y) * l});
                    gfx_->polyline(path, theme.ink[1], 1.75f);
                }
            });
            std::string label = fit(n.label, Font::text, 13.5f, r.w - 30);
            gfx_->text(label, Font::text, 13.5f, mix(theme.ink[12], theme.ink[10], on), r.x + 28, r.y + 2);
            if (on > 0) gfx_->fill({r.x + 28, r.y + 12.5f, gfx_->measure(label, Font::text, 13.5f).width * on, 1}, 0, theme.ink[10]);
        });
    }
}

// Numbered pills to tap off one after another: sets, glasses, chapters.
void Ui::steps(const molt::Node& n) {
    int done = std::atoi(n.value.c_str()), count = std::clamp(std::atoi(n.list.c_str()), 1, 12);
    paint(0, 54, [=, this, id = n.id, label = n.label](Rect r) {
        std::string tally = std::to_string(done) + " of " + std::to_string(count);
        float used = gfx_->measure(tally, Font::number, 12.5f).width;
        gfx_->text(fit(label, Font::text, 12.5f, r.w - used - 12), Font::text, 12.5f, theme.ink[11], r.x, r.y);
        gfx_->text(tally, Font::number, 12.5f, theme.ink[done ? 12 : 10], r.right() - used, r.y);
        float gap = count > 8 ? 4.f : 6.f, width = std::min(40.f, (r.w - gap * float(count - 1)) / float(count));
        for (int i = 1; i <= count; ++i) {
            std::string key = id + "/" + std::to_string(i);
            Rect pill{r.x + float(i - 1) * (width + gap), r.y + 24, width, 30};
            hit(key, {pill.x - gap / 2, pill.y, pill.w + gap, pill.h}, [this, id, i] { act_.event(id, std::to_string(i)); });
            float on = std::clamp(springs_.to("step:" + key, i <= done ? 1.f : 0.f), 0.f, 1.f), over = hover(key), down = press(key);
            scaled(pill, 1 - 0.06f * down, [&] {
                gfx_->fill(pill, 8, theme.ink[12].with((theme.dark ? 0.09f : 0.055f) + 0.05f * over));
                gfx_->fill(pill.inset(2 * (1 - on)), 8, theme.accent.with(on));
                gfx_->text_centered(std::to_string(i), Font::strong, 12.5f, mix(theme.ink[11], theme.dark ? theme.ink[1] : hex(0xffffff), on), pill);
            });
        }
    });
}

void Ui::timer(const molt::Node& n, double unix_now) {
    int total = std::clamp(std::atoi(n.value.c_str()), 1, 359'999);
    auto& t = timers[n.id];
    if (t.total != total) t = {total, double(total)};
    double left = t.ends ? std::max(0.0, t.ends - unix_now) : t.left;
    bool running = t.ends != 0, fresh = !running && left >= total;
    int whole = int(std::ceil(left - 0.001));
    char digits[32];
    if (total >= 3600) std::snprintf(digits, sizeof digits, "%d:%02d:%02d", whole / 3600, whole / 60 % 60, whole % 60);
    else std::snprintf(digits, sizeof digits, "%02d:%02d", whole / 60, whole % 60);

    CLAY({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0)}, .childGap = 10, .layoutDirection = CLAY_TOP_TO_BOTTOM}}) {
        paint(0, 78, [=, this, id = n.id, label = n.label, text = std::string(digits)](Rect r) {
            gfx_->text(fit(label, Font::text, 12.5f, r.w - 84), Font::text, 12.5f, theme.ink[11], r.x, r.y + 2);
            float size = text.size() > 5 ? 36.f : 44.f;
            gfx_->text(text, Font::display, size, theme.ink[12], r.x - 2, r.y + 19 + (44 - size) / 2);
            float x = r.right() - 34, y = r.y + 40, on = springs_.to("running:" + id, running ? 1.f : 0.f);
            float part = springs_.to("arc:" + id, float(left / total), gentle);
            gfx_->arc(x, y, 30, 1, 4, theme.ink[12].with(theme.dark ? 0.12f : 0.08f));
            gfx_->arc(x, y, 30, std::clamp(part, 0.f, 1.f), 4, mix(theme.ink[7], theme.accent, on));
        });
        CLAY({.layout = {.childGap = 6}}) {
            button(n.id + "/toggle", running ? "Pause" : left <= 0 ? "Again" : fresh ? "Start" : "Resume", running ? Style::raised : Style::primary,
                   [this, id = n.id] { act_.timer_toggle(id); });
            if (!fresh && left > 0) button(n.id + "/reset", "Reset", Style::ghost, [this, id = n.id] { act_.timer_reset(id); });
        }
    }
}

// ---- The code drawer -----------------------------------------------------------------------------------

void Ui::code_drawer() {
    float width = std::max(folded, springs_.to("drawer", code_open ? drawer_width + margin : 0.f, gentle));
    auto view = Clay_GetElementData(CLAY_ID("drawer"));
    drawer_ = view.found && width > 1 ? rect(view.boundingBox) : Rect{};
    groups_.push_back({std::clamp(width / drawer_width, 0.f, 1.f), 1});
    CLAY({.id = CLAY_ID("drawer"), .layout = {.sizing = {CLAY_SIZING_FIXED(width), CLAY_SIZING_GROW(0)}, .padding = {u16(margin), 0, 1, u16(margin)}},
          .clip = {.horizontal = true, .vertical = true}, .userData = &groups_.back()}) {
        if (width >= 1) paint(drawer_width - 1, 0, [this](Rect r) {
            auto it = std::ranges::find(versions, active, &molt::Snapshot::version);
            if (it == versions.end()) return;
            constexpr float size = 12, line = 18, left = 30;
            size_t columns = size_t(std::max(20.f, (r.w - left - 14) / gfx_->measure("0", Font::mono, size).width));
            if (code_version_ != active) {
                code_version_ = active;
                code_scroll_ = 0;
                code_.clear();
                bool diff = !it->diff.empty();
                std::string_view rest = diff ? it->diff : it->source;
                while (!rest.empty()) {
                    size_t end = std::min(rest.find('\n'), rest.size());
                    std::string text(rest.substr(0, end));
                    rest.remove_prefix(std::min(end + 1, rest.size()));
                    if (diff && (text.starts_with("--- ") || text.starts_with("+++ "))) continue;
                    char kind = !diff ? ' ' : text.empty() ? ' ' : text[0];
                    if (kind == '@') { if (!code_.empty()) code_.push_back({'@', ""}); continue; }
                    if (diff && !text.empty()) text.erase(0, 1);
                    // Wrap, so nothing is hidden: at a space if there is one, and indented under its own line.
                    std::string indent(std::min(std::min(text.find_first_not_of(' '), text.size()) + 4, columns / 2), ' ');
                    bool wrapped = false;
                    do {
                        size_t cut = text.size(), start = std::min(text.find_first_not_of(' '), text.size());
                        if (cut > columns) {
                            cut = text.rfind(' ', columns);
                            if (cut == text.npos || cut <= start) cut = columns;
                            while (cut > 1 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                        }
                        code_.push_back({kind, text.substr(0, cut), wrapped});
                        text.erase(0, std::min(text.find_first_not_of(' ', cut), text.size()));
                        if (!text.empty()) text.insert(0, indent);
                        wrapped = true;
                    } while (!text.empty());
                }
            }
            hit("panel", r, nullptr);
            raised(r, 12, theme.card);
            gfx_->text(fit("v" + std::to_string(it->version) + "  " + it->label, Font::strong, 13, r.w - 40), Font::strong, 13, theme.ink[12], r.x + 18, r.y + 14);
            std::string facts = "Compiled in " + ms(it->compile_ms) + " at -O3";
            if (swap_ms > 0 && it->version == versions.back().version) facts += ", swapped in " + ms(std::max(1.0, swap_ms));
            gfx_->text(facts, Font::number, 12, theme.ink[11], r.x + 18, r.y + 34);
            Rect body{r.x + 1, r.y + 62, r.w - 2, r.h - 70};
            gfx_->fill({r.x + 1, body.y - 1, r.w - 2, 1}, 0, theme.ink[12].with(0.08f));
            code_content_ = float(code_.size()) * line + 16;
            code_scroll_ = std::clamp(code_scroll_, 0.f, std::max(0.f, code_content_ - body.h));
            float scroll = springs_.to("code-scroll", code_scroll_);
            Color added = theme.dark ? hex(0x5bb98b) : hex(0x18794e), removed = theme.dark ? hex(0xec7a6c) : hex(0xb3372a);
            gfx_->push(body, 1, true);
            for (size_t i = size_t(std::max(0.f, (scroll - 8) / line)); i < code_.size(); ++i) {
                float y = body.y + 8 + float(i) * line - scroll;
                if (y > body.bottom()) break;
                auto& [kind, text, wrapped] = code_[i];
                Color c = kind == '+' ? added : kind == '-' ? removed : theme.ink[11];
                if (kind == '+' || kind == '-') {
                    gfx_->fill({body.x, y, body.w, line}, 0, c.with(0.10f));
                    if (!wrapped) gfx_->text(kind == '+' ? "+" : "−", Font::mono, size, c, r.x + 14, y);
                }
                if (kind == '@') gfx_->fill({r.x + 18, y + line / 2, r.w - 36, 1}, 0, theme.ink[12].with(0.10f));
                gfx_->text(text, Font::mono, size, kind == ' ' ? theme.ink[11] : theme.ink[12], r.x + left, y);
            }
            gfx_->pop();
        });
    }
}

// ---- The timeline --------------------------------------------------------------------------------------

void Ui::footer() {
    bool open = versions.size() > 1;
    float height = springs_.to("footer", open ? 76.f : 52.f, gentle);
    CLAY({.id = CLAY_ID("footer"), .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(height)}, .padding = {u16(margin), u16(margin), 0, 0}, .childGap = 4, .childAlignment = {.y = CLAY_ALIGN_Y_CENTER}}}) {
        CLAY({.layout = {.sizing = {CLAY_SIZING_FIXED(104), CLAY_SIZING_GROW(0)}}}) { voice_meter(); }  // as wide as the buttons, so the track is centred
        paint(0, 0, [this, open](Rect r) {
            float shown = springs_.to("timeline", open ? 1.f : 0.f, gentle);
            if (shown < 0.01f || versions.empty()) return;
            gfx_->push(r, std::clamp(shown, 0.f, 1.f), false);
            timeline(r);
            gfx_->pop();
        });
        CLAY({.layout = {.sizing = {CLAY_SIZING_FIXED(104), CLAY_SIZING_FIT(0)}, .childGap = 4, .childAlignment = {.x = CLAY_ALIGN_X_RIGHT}}}) {
            if (open) icon_button("code", "", code_open, act_.toggle_code);
            icon_button("voice", "\xEE\x9C\xA0", listening, act_.toggle_voice);
            icon_button("mute", muted ? "" : "", false, act_.toggle_mute);
        }
    }
}

void Ui::voice_meter() {
    paint(0, 0, [this](Rect r) {
        float shown = std::clamp(springs_.to("voice", listening ? 1.f : 0.f), 0.f, 1.f);
        if (shown < 0.01f) return;
        constexpr float weight[] = {0.55f, 1.f, 0.75f, 0.4f};
        for (int i = 0; i < 4; ++i) {
            float sway = reduced_motion ? 1.f : 0.8f + 0.2f * std::sin(float(now_) * (9 + 2 * float(i)) + float(i) * 1.7f);
            float height = 4 + 15 * springs_.to("voice:" + std::to_string(i), listening && hearing ? std::min(1.f, loudness * weight[i] * sway) : 0.f, {1200, 60});
            gfx_->fill({r.x + 6 + float(i) * 6, r.cy() - height / 2, 3, height}, 1.5f, (hearing ? theme.accent : theme.ink[8]).with(shown));
        }
        gfx_->text(hearing ? "Listening" : "Starting", Font::text, 12.5f, theme.ink[11].with(shown), r.x + 36, r.cy() - Gfx::line_height(12.5f) / 2);
    });
}

void Ui::timeline(Rect area) {
    size_t count = versions.size();
    if (!dragging_ && scrubbed_ != active) scrubbed_ = active;
    float span = count > 1 ? std::min(area.w - 60, 168.f * float(count - 1)) : 0;
    span = springs_.to("span", span, gentle);
    track_ = {area.cx() - span / 2, area.y + 26, span, 0};
    float gap = count > 1 ? span / float(count - 1) : 0;
    if (count > 1) hit("timeline", {track_.x - 24, area.y + 4, span + 48, area.h - 10}, nullptr);

    auto at = std::ranges::find(versions, scrubbed_, &molt::Snapshot::version);
    float index = at == versions.end() ? 0.f : float(at - versions.begin());
    float x = dragging_ ? thumb_x_ : track_.x + gap * index;
    // The thumb rides in track units, so it keeps its place while the track itself grows.
    float thumb = track_.x + span * springs_.to("thumb", span > 1 ? (x - track_.x) / span : 0.f, dragging_ ? SpringConfig{1400, 75} : snappy);

    Rect groove{track_.x - 3, track_.y - 2, span + 6, 4};
    gfx_->fill(groove, 2, theme.ink[12].with(theme.dark ? 0.13f : 0.10f));
    gfx_->fill({groove.x, groove.y, std::max(0.f, thumb - groove.x), 4}, 2, theme.accent.with(0.85f));
    for (size_t i = 0; i < count; ++i) {
        auto& v = versions[i];
        std::string key = "detent:" + std::to_string(v.version);
        float here = springs_.to(key, v.version == scrubbed_ ? 1.f : 0.f), born = springs_.to("born:" + key, 1, gentle, 0);
        float dx = track_.x + gap * float(i);
        if (v.healthy) gfx_->circle(dx, track_.y, 4 * born, dx <= thumb + 1 ? theme.accent : theme.ink[8]);
        else { gfx_->circle(dx, track_.y, 4.5f * born, theme.ink[8]); gfx_->circle(dx, track_.y, 3 * born, theme.ink[2]); }  // it crashed: hollow

        std::string number = "v" + std::to_string(v.version);
        float room = std::max(gap - 14, 40.f);
        std::string label = gap >= 84 ? fit(number + "  " + v.label, here > 0.5f ? Font::strong : Font::number, 12, room)
                          : v.version == scrubbed_ ? fit(number + "  " + v.label, Font::strong, 12, 220) : gap >= 30 && here < 0.05f ? number : "";
        if (gap < 84 && label != number && !label.empty() && gap >= 30 && here < 0.5f) label = number;
        auto width = gfx_->measure(label, here > 0.5f ? Font::strong : Font::number, 12).width;
        float lx = std::clamp(dx - width / 2, area.x, std::max(area.x, area.right() - width));
        // On a crowded track the current label needs its own line.
        float ly = gap >= 84 ? track_.y + 14 : v.version == scrubbed_ ? track_.y + 26 : track_.y + 10;
        gfx_->text(label, here > 0.5f ? Font::strong : Font::number, 12, mix(theme.ink[theme.dark ? 10 : 10], theme.ink[12], here).with(born), lx, ly);
    }
    float over = hover("timeline"), down = springs_.to("grab", dragging_ ? 1.f : 0.f);
    Rect knob = Rect{thumb - 9, track_.y - 9, 18, 18}.inset(-1.5f * over + 1.f * down);
    raised(knob, 9, theme.dark ? theme.ink[12] : theme.card);
    gfx_->circle(knob.cx(), knob.cy(), 3.5f + down, theme.accent);
}

// Magnetic detents: the thumb clings to each version, then lets go and jumps to the next.
void Ui::scrub_to(float x) {
    size_t count = versions.size();
    if (count < 2 || track_.w < 1) return;
    float gap = track_.w / float(count - 1);
    x = std::clamp(x, track_.x, track_.right());
    size_t nearest = std::min(count - 1, size_t(std::lround((x - track_.x) / gap)));
    float home = track_.x + gap * float(nearest), off = (x - home) / (gap / 2);  // -1..1 between midpoints
    thumb_x_ = home + off * std::fabs(off) * std::fabs(off) * gap / 2;
    int version = versions[nearest].version;
    if (version != scrubbed_) {
        scrubbed_ = version;
        act_.tick();
        act_.scrub(version);
    }
}

// ---- The pill ------------------------------------------------------------------------------------------

void Ui::pill_overlay() {
    bool wanted = pill.kind == Pill::evolved ? pill.version == active : pill.kind == Pill::rolled_back;
    float shown = springs_.to("pill", wanted ? 1.f : 0.f, wanted ? gentle : snappy, 0);
    if (shown < 0.01f && !wanted) return;
    float footer = springs_.to("footer", versions.size() > 1 ? 76.f : 52.f, gentle);
    auto box = Clay_GetElementData(CLAY_ID("pill"));  // centred on the page, so it never covers a card
    float half = box.found ? box.boundingBox.width / 2 : 0, middle = gfx_->width() / 2;
    float x = std::max(well_.cx(), margin + half) - middle;
    groups_.push_back({std::clamp(shown, 0.f, 1.f), 0.94f + 0.06f * shown});
    paints_.push_back([this](Rect r) { hit("panel", r, nullptr); raised(r, 13, theme.dark ? theme.ink[4] : theme.card); });
    CLAY({.id = CLAY_ID("pill"), .layout = {.sizing = {CLAY_SIZING_FIT(0), CLAY_SIZING_FIXED(46)}},
          .floating = {.offset = {x, -footer - 16 + 14 * (1 - shown)}, .attachPoints = {CLAY_ATTACH_POINT_CENTER_BOTTOM, CLAY_ATTACH_POINT_CENTER_BOTTOM}, .attachTo = CLAY_ATTACH_TO_ROOT},
          .clip = {.horizontal = true, .vertical = true}, .userData = &groups_.back()}) {
        CLAY({.layout = {.sizing = {CLAY_SIZING_FIT(0), CLAY_SIZING_FIXED(46)}, .padding = {16, 8, 0, 0}, .childGap = 8, .childAlignment = {.y = CLAY_ALIGN_Y_CENTER}},
              .custom = {.customData = &paints_.back()}}) {
            if (pill.kind == Pill::evolved) paint(10, 8, [this](Rect r) {
                float age = float(now_ - pill.shown);
                if (age < 4.2f && !reduced_motion) {  // three slow breaths, then it rests
                    float beat = std::fmod(age, 1.4f) / 1.4f;
                    gfx_->circle(r.cx(), r.cy(), 4 + 9 * (1 - (1 - beat) * (1 - beat)), theme.accent.with(0.32f * (1 - beat)));
                    again_ = true;
                }
                gfx_->circle(r.cx(), r.cy(), 4, theme.accent);
            });
            text(pill.text, Font::strong, 13, theme.ink[12]);
            if (!pill.detail.empty()) text(fit(pill.detail, Font::text, 13, 240), Font::text, 13, theme.ink[11]);
            CLAY({.layout = {.sizing = {CLAY_SIZING_FIXED(6), CLAY_SIZING_FIXED(1)}}}) {}
            if (pill.kind == Pill::evolved && wanted) {
                button("pill/undo", "Undo", Style::ghost, act_.undo);
                button("pill/keep", "Keep", Style::primary, act_.keep);
            }
        }
    }
}

// ---- Clay's draw list ----------------------------------------------------------------------------------

void Ui::render(void* list) {
    auto& commands = *static_cast<Clay_RenderCommandArray*>(list);
    for (int i = 0; i < commands.length; ++i) {
        auto& c = *Clay_RenderCommandArray_Get(&commands, i);
        Rect box = rect(c.boundingBox);
        switch (c.commandType) {
        case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START: {  // each clip is also a group that fades and scales as one
            auto& group = *static_cast<Group*>(c.userData);
            auto before = gfx_->transform();
            clips_.push_back({box.inset(-9), before});  // room for shadows
            gfx_->set_transform(D2D1::Matrix3x2F::Scale(group.scale, group.scale, {box.cx(), box.y}) * *D2D1::Matrix3x2F::ReinterpretBaseType(&before));
            gfx_->push(clips_.back().rect, group.opacity, true, group.fade_top, group.fade_bottom);
            break;
        }
        case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END:
            gfx_->pop();
            gfx_->set_transform(clips_.back().transform);
            clips_.pop_back();
            break;
        case CLAY_RENDER_COMMAND_TYPE_CUSTOM:
            (*static_cast<std::function<void(Rect)>*>(c.renderData.custom.customData))(box);
            break;
        case CLAY_RENDER_COMMAND_TYPE_TEXT: {
            auto& t = c.renderData.text;
            Color color{t.textColor.r / 255, t.textColor.g / 255, t.textColor.b / 255, t.textColor.a / 255};
            gfx_->text({t.stringContents.chars, size_t(t.stringContents.length)}, Font(t.fontId), float(t.fontSize) / 2, color, box.x, box.y);
            break;
        }
        default: break;
        }
    }
}
