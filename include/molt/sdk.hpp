// molt SDK: everything a brain can use. Standard library only, no OS headers.
// A brain is one file that includes this and defines molt::render(). It is re-run on every change;
// keep it pure and put anything that must survive a restart in state.
#pragma once
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace molt {

using Strings = std::vector<std::string>;

struct Context {
    std::string notes;                         // the whole notepad
    std::string today;                         // local date, "2026-12-26"
    long long now = 0;                         // unix seconds
    std::map<std::string, std::string> state;  // what set_state() stored
    std::string event, event_value;            // the control the user just used, if any

    std::string get(const std::string& key, std::string fallback = "") const {
        auto it = state.find(key);
        return it == state.end() ? fallback : it->second;
    }
    double number(const std::string& key, double fallback = 0) const {
        auto it = state.find(key);
        return it == state.end() ? fallback : std::strtod(it->second.c_str(), nullptr);
    }
    // Seconds any card's timer has counted since it was last started from full. render() runs each second while one does.
    double elapsed(const std::string& timer_id) const { return number("elapsed:" + timer_id); }
    // Notes split on newlines and " / ", trimmed, blanks dropped.
    Strings items() const {
        Strings out;
        std::string_view rest = notes;
        while (!rest.empty()) {
            size_t line = rest.find('\n'), slash = rest.find(" / ");
            size_t end = std::min(line, slash), skip = slash < line ? 3 : 1;
            std::string_view part = rest.substr(0, end);
            rest = end == rest.npos ? std::string_view{} : rest.substr(end + skip);
            while (!part.empty() && (unsigned char)part.front() <= ' ') part.remove_prefix(1);
            while (!part.empty() && (unsigned char)part.back() <= ' ') part.remove_suffix(1);
            if (!part.empty()) out.emplace_back(part);
        }
        return out;
    }
};

inline Strings words(std::string_view text) {
    Strings out;
    for (size_t i = 0; i < text.size();) {
        size_t end = std::min(text.find_first_of(" \t\n", i), text.size());
        if (end > i) out.emplace_back(text.substr(i, end - i));
        i = end + 1;
    }
    return out;
}

inline std::string lower(std::string text) {
    for (char& c : text) c = (char)std::tolower((unsigned char)c);
    return text;
}
inline std::string plain_unit(std::string_view unit) {  // "Reps" -> "rep"
    std::string u = lower(std::string(unit));
    if (u.size() > 2 && u.back() == 's' && u[u.size() - 2] != 's') u.pop_back();
    return u;
}

// What a unit measures: "money", "time", "weight", "distance", "volume" or "rate" ("$/hr", "mph"). Any other unit is a
// kind of its own ("rep"), and no unit is "".
inline std::string measures(std::string_view unit) {
    static const std::pair<const char*, const char*> kinds[] = {
        {"money", " $ € £ ¥ ₦ ₹ ₩ ₽ ₺ usd eur gbp dollar euro pound cent buck naira rupee yen "},
        {"time", " s sec second m min mins minute h hr hour day week month year : "},
        {"weight", " g gram kg kilo kilogram lb lbs oz stone ton tonne "},
        {"distance", " mm cm metre meter km kilometre kilometer mi mile ft foot feet in inch yd yard "},
        {"volume", " ml cl l litre liter cup pint gal gallon "}, {"rate", " mph kph kmh bpm "}};
    std::string u = plain_unit(unit);
    if (u.empty()) return u;
    if (u.size() > 1 && u.find('/') != u.npos) return "rate";
    for (auto& [kind, units] : kinds) if (std::string_view(units).contains(" " + u + " ")) return kind;
    return u;
}

struct Number { double value = 0; std::string unit; };

// One line of notes, taken apart. Units are lower case and singular, and "" if there is none:
//   "deep sleep 1.5 hrs, woke 2 times"  name "deep sleep woke", numbers {1.5, "hr"} {2, "time"}
//   "rent $1.2k"   {1200, "$"}      "4x25"   {4, "x"} {25, ""}      "3/5"   {3, "/"} {5, ""}
//   "$45/hr"       {45, "$/hr"}
//   "7:30"         {450, ":"}       "dentist 2027-01-05"   no numbers, date "2027-01-05"
struct Entry {
    std::string text, name, date;
    std::vector<Number> numbers;
    // The first number with any of these units: get({"h", "hr", "hour"}).
    std::optional<double> get(std::initializer_list<std::string_view> units) const {
        for (auto& n : numbers)
            for (auto unit : units) if (n.unit == plain_unit(unit)) return n.value;
        return std::nullopt;
    }
};

inline Entry parse_entry(std::string_view text) {
    Entry e{std::string(text)};
    auto digit = [](std::string_view s, size_t i) { return i < s.size() && std::isdigit((unsigned char)s[i]); };
    auto symbol = [](char c) { return c == '$' || (unsigned char)c >= 0x80; };  // $ € £ ₦ °
    bool wants_unit = false;  // the last word was a bare number, so this one may be its unit
    std::string spare;
    for (std::string word : words(text)) {
        while (!word.empty() && std::string_view(",;:.!()*").contains(word.back())) word.pop_back();
        while (!word.empty() && std::string_view("(*").contains(word.front())) word.erase(0, 1);
        if (word.empty() || word == "-") continue;
        if (word.size() == 10 && digit(word, 0) && word[4] == '-' && word[7] == '-' && digit(word, 9)) { e.date = word; continue; }
        size_t i = 0;
        bool minus = word[0] == '-' || word[0] == '+';
        if (minus) ++i;
        while (i < word.size() && symbol(word[i])) ++i;
        std::string sign = word.substr(minus, i - minus);
        if (!digit(word, i)) {
            if (wants_unit) e.numbers.back().unit = spare = plain_unit(word);
            else e.name += (e.name.empty() ? "" : " ") + word;
            wants_unit = false;
            continue;
        }
        while (digit(word, i)) {
            std::string digits, unit;
            for (; digit(word, i) || (i < word.size() && (word[i] == '.' || word[i] == ',') && digit(word, i + 1)); ++i)
                if (word[i] != ',') digits += word[i];
            double value = std::strtod(digits.c_str(), nullptr) * (word[0] == '-' ? -1 : 1);
            while (i < word.size() && !digit(word, i)) unit += word[i++];
            if (unit == ":" && digit(word, i)) {
                value = value * 60 + std::atoi(word.c_str() + i);
                while (digit(word, i)) ++i;
                if (i < word.size()) i = word.size();
            } else if (unit == "k" || unit == "K") {
                value *= 1000;
                unit.clear();
            }
            wants_unit = unit.empty() && sign.empty() && digit(word, word.size() - 1);
            bool rate = unit.size() > 1 && unit[0] == '/';
            e.numbers.push_back({value, sign.empty() ? plain_unit(unit) : rate ? sign + plain_unit(unit) : sign});
        }
    }
    if (e.name.empty()) e.name = spare;
    return e;
}
inline std::vector<Entry> entries(const Context& ctx) {
    std::vector<Entry> out;
    for (auto& item : ctx.items()) out.push_back(parse_entry(item));
    return out;
}

// Adds things up without ever mixing units. One Total per unit, the one with most entries first.
// Parts with the same name are merged, ignoring case, and are largest first.
struct Item { std::string name; double value = 0; std::string unit; };
struct Total { std::string unit; double sum = 0; int count = 0; std::vector<Item> parts; };
inline std::vector<Total> totals(const std::vector<Item>& items) {
    std::vector<Total> out;
    for (auto& item : items) {
        auto t = std::find_if(out.begin(), out.end(), [&](auto& x) { return x.unit == item.unit; });
        if (t == out.end()) t = out.insert(out.end(), Total{item.unit});
        t->sum += item.value;
        ++t->count;
        auto part = std::find_if(t->parts.begin(), t->parts.end(), [&](auto& x) { return lower(x.name) == lower(item.name); });
        if (part == t->parts.end()) t->parts.push_back(item);
        else part->value += item.value;
    }
    for (auto& t : out) std::stable_sort(t.parts.begin(), t.parts.end(), [](auto& a, auto& b) { return a.value > b.value; });
    std::stable_sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.count > b.count; });
    return out;
}

// Whole days from one "2026-12-26" to another: days_between(ctx.today, entry.date). Negative if it has passed.
inline std::optional<int> days_between(const std::string& from, const std::string& to) {
    auto day = [](const std::string& text) -> std::optional<int> {
        int y = 0, m = 0, d = 0;
        if (std::sscanf(text.c_str(), "%4d-%2d-%2d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) return std::nullopt;
        if (m < 3) --y, m += 12;
        return 365 * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + d;
    };
    auto a = day(from), b = day(to);
    if (!a || !b) return std::nullopt;
    return *b - *a;
}

// 32500 -> "32,500"; 81.2 -> "81.2"; at most two decimals
inline std::string format_number(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.2f", value);
    std::string s = buffer;
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    if (s == "-0") s = "0";
    size_t end = std::min(s.find('.'), s.size()), start = s[0] == '-' ? 1 : 0;
    for (size_t i = end; i > start + 3; i -= 3) s.insert(i - 3, ",");
    return s;
}
// {12, "$"} -> "$12"; {4.5, "$"} -> "$4.50"; {45, "$/hr"} -> "$45/hr"; {5300, "kg"} -> "5,300 kg"
// For an amount that keeps changing, `cents` always shows both decimals, so it doesn't jump about.
inline std::string with_unit(double value, const std::string& unit, bool cents = false) {
    bool before = !unit.empty() && (unit[0] == '$' || ((unsigned char)unit[0] >= 0x80 && unit != "°"));
    std::string number = format_number(value);
    if (size_t dot = number.find('.'); cents || (before && dot != number.npos)) {
        if (dot == number.npos) number += ".00";
        else number.resize(dot + 3, '0');
    }
    if (unit.empty()) return number;
    if (!before) return number + (unit == "%" || unit == "°" ? "" : " ") + unit;
    size_t per = std::min(unit.find('/'), unit.size());
    std::string minus = number[0] == '-' ? "-" : "";
    return minus + unit.substr(0, per) + number.substr(minus.size()) + unit.substr(per);
}

class Ui {
public:
    explicit Ui(const Context& ctx) : ctx_(ctx) {}

    template <class Body> void card(const std::string& title, Body body) {
        node("card", title, title);
        body();
        node("end");
    }
    // The first stat in a card is drawn large: make it the answer. The caption sits beside the value, small.
    void stat(std::string label, std::string value, std::string caption = "") { node("stat", "", label, value, caption); }
    void badge(std::string text) { node("badge", "", text); }
    // A bar from 0 to 1 with its label above.
    void progress(std::string label, double fraction) { node("progress", "", label, std::to_string(fraction)); }
    void sparkline(const std::vector<double>& values) {
        std::string list;
        for (double v : values) list += std::to_string(v) + '\x1f';
        node("sparkline", "", "", "", list);
    }
    void table(const std::vector<Strings>& rows) {  // last column is right-aligned
        std::string list;
        for (auto& row : rows) {
            for (auto& cell : row) list += cell + '\x1f';
            list += '\x1e';
        }
        node("table", "", "", "", list);
    }
    // True once, in the render right after the user clicks it.
    bool button(std::string id, std::string label) { node("button", id, label); return ctx_.event == id; }
    // Countdown with start/pause, run by the host. True once, when it reaches zero.
    bool timer(std::string id, std::string label, int seconds) {
        node("timer", id, label, std::to_string(seconds));
        return ctx_.event == id;
    }
    // Remembers its own checked state. Returns whether it is checked.
    bool checklist_item(std::string id, std::string text) {
        std::string key = "check:" + id;
        bool on = ctx_.get(key) == "1";
        if (ctx_.event == id) set_state(key, (on = !on) ? "1" : "0");
        node("check", id, text, on ? "1" : "0");
        return on;
    }
    // A row of numbered pills, 1 to count, tapped off as each is done: sets, rounds, glasses, chapters. Returns how many are.
    int steps(std::string id, std::string label, int count) {
        std::string key = "steps:" + id;
        count = std::clamp(count, 1, 12);
        int done = std::clamp((int)ctx_.number(key), 0, count);
        if (ctx_.event == id) {
            int tapped = std::clamp(std::atoi(ctx_.event_value.c_str()), 1, count);
            set_state(key, std::to_string(done = tapped == done ? done - 1 : tapped));
        }
        node("steps", id, label, std::to_string(done), std::to_string(count));
        return done;
    }
    void set_state(std::string key, std::string value) { sets_.push_back(key); sets_.push_back(value); }

    Strings nodes_, sets_;  // read by the runtime below

private:
    void node(std::string kind, std::string id = "", std::string a = "", std::string b = "", std::string c = "") {
        for (auto* s : {&kind, &id, &a, &b, &c}) nodes_.push_back(std::move(*s));
    }
    const Context& ctx_;
};

void render(const Context& ctx, Ui& ui);  // you write this

// Wire format, both ways: "<bytes>\n" then that many bytes of netstrings ("5:hello").
inline bool read_frame(Strings& fields) {
    size_t size = 0;
    if (std::scanf("%zu", &size) != 1 || size > (64u << 20) || std::getchar() != '\n') return false;
    std::string data(size, '\0');
    if (std::fread(data.data(), 1, size, stdin) != size) return false;
    fields.clear();
    for (size_t i = 0; i < size;) {
        char* colon = nullptr;
        size_t n = std::strtoull(data.data() + i, &colon, 10), at = size_t(colon - data.data()) + 1;
        if (at > size || n > size - at) return false;
        fields.push_back(data.substr(at, n));
        i = at + n;
    }
    return true;
}
inline void write_frame(const Strings& fields) {
    std::string data;
    for (auto& f : fields) data += std::to_string(f.size()) + ':' + f;
    std::printf("%zu\n", data.size());
    std::fwrite(data.data(), 1, data.size(), stdout);
    std::fflush(stdout);
}

inline int run() {
    for (Strings in; read_frame(in);) {
        if (in.size() == 2 && in[0] == "ping") write_frame({"pong", in[1]});
        if (in.size() < 7 || in[0] != "render") continue;
        Context ctx{in[2], in[3], std::atoll(in[4].c_str()), {}, in[5], in[6]};
        for (size_t i = 7; i + 1 < in.size(); i += 2) ctx.state[in[i]] = in[i + 1];
        Ui ui(ctx);
        render(ctx, ui);
        Strings out{"ui", in[1], std::to_string(ui.sets_.size())};
        out.insert(out.end(), ui.sets_.begin(), ui.sets_.end());
        out.insert(out.end(), ui.nodes_.begin(), ui.nodes_.end());
        write_frame(out);
    }
    return 0;
}

}  // namespace molt

#ifndef MOLT_NO_MAIN
int main() { return molt::run(); }
#endif
