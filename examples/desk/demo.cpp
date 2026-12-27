#include "demo.hpp"

#include "brains.hpp"
#define MOLT_NO_MAIN
#include "molt/sdk.hpp"
#include "ui.hpp"

#include <cctype>
#include <memory>
#include <random>

// ---- The scripted model --------------------------------------------------------------------------------

namespace {

std::vector<std::string> lines(const std::string& notes) {
    std::vector<std::string> out(1);
    for (size_t i = 0; i < notes.size(); ++i) {
        if (notes[i] == '\n' || notes.compare(i, 3, " / ") == 0) { out.emplace_back(); i += notes[i] == '\n' ? 0 : 2; }
        else if (!(out.back().empty() && notes[i] == ' ')) out.back() += notes[i];
    }
    return out;
}
bool digit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

// A name, then an amount with a currency sign or a k: "groceries 28k", "netflix $12".
bool is_expense(const std::string& line) {
    size_t space = line.find_last_of(' ');
    if (space == line.npos || space == 0 || digit(line[0])) return false;
    std::string word = line.substr(space + 1);
    size_t first = word.find_first_of("0123456789");
    if (first == word.npos || first > 3) return false;
    size_t end = word.find_first_not_of("0123456789.,", first);
    bool k = end != word.npos && end + 1 == word.size() && (word[end] == 'k' || word[end] == 'K');
    bool sign = first > 0 && !std::isalnum(static_cast<unsigned char>(word[0])) && word[0] != '-' && word[0] != '+' && word[0] != '#' && word[0] != '(';
    return (first == 0 && k) || (sign && (end == word.npos || k));
}
bool is_focus(const std::string& line) {  // "25m deep work"
    size_t n = 0;
    while (n < line.size() && digit(line[n])) ++n;
    if (!n || n > 3) return false;
    std::string unit = line.substr(n, line.find(' ') - n);
    return (unit == "m" || unit == "min" || unit == "mins") && line.find(' ') != line.npos;
}
bool is_task(const std::string& line) {
    bool date = line.size() > 11 && digit(line[0]) && line[4] == '-' && line[7] == '-' && line[10] == ' ';
    return date || line.starts_with("todo ") || line.starts_with("[ ] ") || line.starts_with("https://");
}

bool is_rate(const std::string& line) {  // "consulting $90/hr"
    for (auto& n : molt::parse_entry(line).numbers)
        if (n.unit.ends_with("/hr") || n.unit.ends_with("/h") || n.unit.ends_with("/hour")) return n.unit[0] != '/';
    return false;
}

struct Trick {
    const char *label, *mark;  // text only this version of the card has
    std::string_view source;
    bool (*matches)(const std::string&);
    int needed;                // lines before it counts as a habit
    const char* extends = "";  // the mark of the card it takes the place of
};

}  // namespace

molt::Model scripted_model() {
    return [](const molt::Habit& habit, std::stop_token) -> std::string {
        static const Trick tricks[] = {
            {"Expense Tracker", "static void expenses(", brains::expenses(), is_expense, 2},
            {"Focus Timer", "static void focus(", brains::focus(), is_focus, 1},
            {"Earnings", "\"Earned\"", brains::focus_earned(), is_rate, 1, "static void focus("},
            {"Up Next", "static void agenda(", brains::agenda(), is_task, 2},
        };
        if (!habit.error.empty()) return "NO_OP";
        for (auto& t : tricks) {
            int count = 0;
            for (auto& line : lines(habit.notes)) count += t.matches(line);
            if (count < t.needed || habit.source.contains(t.mark) || !habit.source.contains(t.extends) || habit.rejected.contains(t.label)) continue;
            std::string card(t.source);
            std::erase(card, '\r');
            return std::string("LABEL: ") + t.label + "\n```cpp\n" + card + "```\n";
        }
        return "NO_OP";
    };
}

// ---- The tour ------------------------------------------------------------------------------------------

void Autoplay::wait(double seconds) { steps_.push_back([=](double t) { return t >= seconds; }); }
void Autoplay::until(std::function<bool()> ready, double at_most) { steps_.push_back([=](double t) { return ready() || t > at_most; }); }

void Autoplay::type(std::wstring text) {
    auto next = std::make_shared<double>(0);
    auto random = std::make_shared<std::minstd_rand>(7u);
    for (wchar_t c : text)
        steps_.push_back([=, this](double t) {
            if (t < *next) return false;
            keys_.type(c);
            std::uniform_real_distribution<double> jitter(0.09, 0.17);
            *next = jitter(*random) + (c == L' ' ? 0.05 : c == L'\n' ? 0.35 : 0);
            return true;
        });
}

void Autoplay::glide(std::function<bool(float&, float&)> target, double seconds) {
    auto from = std::make_shared<D2D1_POINT_2F>();
    steps_.push_back([=, this](double t) {
        if (t <= 0) *from = {ui_.ghost.x, ui_.ghost.y};
        float x, y;
        if (!target(x, y)) return t > 3;  // not on screen (yet)
        float p = float(std::min(1.0, t / seconds));
        p = p * p * p * (p * (p * 6 - 15) + 10);  // eases in and out like a hand
        ui_.ghost.visible = true;
        ui_.ghost.x = from->x + (x - from->x) * p;
        ui_.ghost.y = from->y + (y - from->y) * p;
        ui_.mouse_move(ui_.ghost.x, ui_.ghost.y);
        return t >= seconds;
    });
}

void Autoplay::click(std::string id) {
    glide([=, this](float& x, float& y) {
        auto* r = ui_.find(id);
        if (r) { x = r->cx(); y = r->cy(); }
        return r != nullptr;
    }, 0.7);
    wait(0.15);
    steps_.push_back([=, this](double) {
        if (auto* r = ui_.find(id)) ui_.mouse_down(r->cx(), r->cy(), 1, false);
        return true;
    });
    wait(0.11);
    steps_.push_back([this](double) { ui_.mouse_up(); return true; });
}

Autoplay::Autoplay(Ui& ui, Keys keys) : ui_(ui), keys_(std::move(keys)) {
    auto live = [this](int version) { return [this, version] { return ui_.active == version && ui_.pill.version == version; }; };
    auto detent = [this](size_t index) {
        return [this, index](float& x, float& y) {
            auto* r = ui_.find("timeline");
            if (!r || ui_.versions.size() < 2) return false;
            x = r->x + 24 + (r->w - 48) * float(index) / float(ui_.versions.size() - 1);
            y = r->y + 22;
            return true;
        };
    };

    steps_.push_back([this](double) { ui_.ghost.x = 420; ui_.ghost.y = 420; return true; });
    until([this] { return ui_.active == 1; }, 30);
    wait(1.0);
    type(L"groceries 28k\nuber 4.5k\nnetflix $12\n");  // beat one: expenses
    until(live(2), 15);
    wait(1.8);
    click("pill/keep");
    wait(0.7);
    type(L"\n25m deep work");  // beat two: a timer
    until(live(3), 15);
    wait(1.3);
    click("focus-timer/toggle");
    wait(1.2);
    type(L"\nclient rate $120/hr");  // beat three: the timer that is running learns what an hour is worth
    until(live(4), 15);
    wait(3.0);
    glide(detent(3), 0.8);  // beat four: back through time, and forward again
    steps_.push_back([this](double) { ui_.mouse_down(ui_.ghost.x, ui_.ghost.y, 1, false); return true; });
    glide(detent(0), 1.7);
    wait(0.8);
    glide(detent(3), 1.5);
    steps_.push_back([this](double) { ui_.mouse_up(); return true; });
    until(live(4), 3);
    wait(0.9);
    click("pill/undo");
    wait(1.6);
}

bool Autoplay::step(double now) {
    if (at_ >= steps_.size()) { cancel(); return false; }
    if (started_ < 0) started_ = now;
    if (steps_[at_](now - started_)) { ++at_; started_ = -1; }
    return true;
}
void Autoplay::cancel() {
    at_ = steps_.size();
    if (ui_.ghost.visible) { ui_.mouse_up(); ui_.mouse_leave(); }
    ui_.ghost.visible = false;
}
