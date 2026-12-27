// Turns what was said into what one would have typed: "lunch fourteen dollars fifty" becomes "lunch $14.50".
// English only. Pure, so it can be tested without a microphone.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace spoken {

struct Word { std::string text, core, tail; };  // as said; in lower case; and the punctuation after it

struct Number {
    std::string text;    // in digits
    double value = 0;
    size_t end = 0;      // the first word after it
    bool small = false;  // a lone "one" to "nine", which prose spells out
};

inline std::optional<size_t> find(std::initializer_list<std::string_view> list, std::string_view word) {
    auto it = std::ranges::find(list, word);
    return it == list.end() ? std::nullopt : std::optional(size_t(it - list.begin()));
}
inline std::optional<size_t> digit(std::string_view w) {
    return find({"zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine"}, w);
}
inline std::optional<size_t> teen(std::string_view w) {
    return find({"ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen", "eighteen", "nineteen"}, w);
}
inline std::optional<size_t> tens(std::string_view w) {
    auto at = find({"twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"}, w);
    return at ? std::optional(*at + 2) : at;
}

inline std::vector<Word> words(std::string_view said) {
    std::vector<Word> out;
    auto lower = [](std::string_view s) {
        std::string l(s);
        for (char& c : l) c = char(std::tolower(static_cast<unsigned char>(c)));
        return l;
    };
    auto add = [&](std::string_view piece) {
        size_t end = piece.size();
        while (end && std::string_view(".,?!;:").contains(piece[end - 1])) --end;
        out.push_back({std::string(piece.substr(0, end)), lower(piece.substr(0, end)), std::string(piece.substr(end))});
    };
    for (size_t i = 0; i < said.size();) {
        if (std::isspace(static_cast<unsigned char>(said[i]))) { ++i; continue; }
        size_t end = i;
        while (end < said.size() && !std::isspace(static_cast<unsigned char>(said[end]))) ++end;
        std::string_view piece = said.substr(i, end - i);
        i = end;
        size_t dash = piece.find('-');
        if (dash != piece.npos && tens(lower(piece.substr(0, dash)))) {  // "twenty-eight" is two number words
            add(piece.substr(0, dash));
            piece.remove_prefix(dash + 1);
        }
        add(piece);
    }
    return out;
}

inline std::optional<Number> number(const std::vector<Word>& w, size_t at) {
    auto core = [&](size_t i) { return i < w.size() ? std::string_view(w[i].core) : std::string_view(); };
    auto joined = [&](size_t i) { return i < w.size() && i && w[i - 1].tail.empty(); };  // no comma in between
    auto figure = [&](size_t i) { return digit(core(i)) || teen(core(i)) || tens(core(i)); };
    Number n;
    if (!core(at).empty() && std::isdigit(static_cast<unsigned char>(core(at)[0]))) {  // in digits already
        if (core(at).find_first_not_of("0123456789.,") != std::string_view::npos) return {};
        std::string plain = w[at].core;
        std::erase(plain, ',');
        return Number{w[at].text, std::strtod(plain.c_str(), nullptr), at + 1};
    }
    long long total = 0, part = 0;
    enum { nothing, ones, teens, ties, hundred, thousand } last = nothing;
    size_t i = at;
    if (core(i) == "a" && find({"hundred", "thousand", "million"}, core(i + 1))) { part = 1; last = ones; ++i; }
    for (; i < w.size() && (i == at || joined(i)); ++i) {
        std::string_view c = core(i);
        bool open = last == nothing || last == hundred || last == thousand;
        if (c == "and" && (last == hundred || last == thousand) && joined(i + 1) && figure(i + 1)) continue;
        if (auto d = digit(c); d && (open || last == ties) && (*d || last == nothing)) {
            part += static_cast<long long>(*d);
            last = ones;
        } else if (auto t = teen(c); t && open) {
            part += 10 + static_cast<long long>(*t);
            last = teens;
        } else if (auto x = tens(c); x && open) {
            part += 10 * static_cast<long long>(*x);
            last = ties;
        } else if (c == "hundred" && part > 0 && part < 100) {
            part *= 100;
            last = hundred;
        } else if ((c == "thousand" || c == "million") && part > 0 && part < 1000) {
            total += part * (c == "thousand" ? 1000 : 1'000'000);
            part = 0;
            last = thousand;
        } else break;
    }
    if (last == nothing) return {};
    n.value = double(total + part);
    n.text = std::to_string(total + part);
    n.end = i;
    n.small = i == at + 1 && last == ones;
    if (core(i) == "point" && joined(i) && digit(core(i + 1))) {
        n.text += '.';
        for (++i; joined(i) && digit(core(i)); ++i) n.text += char('0' + *digit(core(i)));
        n.end = i;
        n.small = false;
        n.value = std::strtod(n.text.c_str(), nullptr);
    } else if (core(i) == "and" && core(i + 1) == "a" && core(i + 2) == "half") {
        n.text += ".5";
        n.value += 0.5;
        n.end = i + 3;
        n.small = false;
    }
    return n;
}

inline std::string written(std::string_view said) {
    const auto w = words(said);
    std::string out;
    auto core = [&](size_t i) { return i < w.size() ? std::string_view(w[i].core) : std::string_view(); };
    auto joined = [&](size_t i) { return i < w.size() && i && w[i - 1].tail.empty(); };
    auto put = [&](std::string_view text, std::string_view tail) {
        if (!out.empty() && out.back() != '\n') out += ' ';
        out += text;
        out += tail;
    };
    auto money = [&](size_t i) -> std::string {
        if (!joined(i)) return "";
        return find({"dollar", "dollars", "bucks"}, core(i)) ? "$" : find({"euro", "euros"}, core(i)) ? "€" : "";
    };
    auto whole = [](const Number& n) { return !n.text.contains('.'); };

    for (size_t i = 0; i < w.size();) {
        if (core(i) == "new" && core(i + 1) == "line") { out += '\n'; i += 2; continue; }
        if (core(i) == "wi" && core(i + 1) == "fi") { put("Wi-Fi", w[i + 1].tail); i += 2; continue; }
        if (core(i) == "half" && core(i + 1) == "an" && core(i + 2) == "hour") { put("30 min", w[i + 2].tail); i += 3; continue; }
        auto n = number(w, i);
        if (!n) { put(w[i].text, w[i].tail); ++i; continue; }

        std::string text = n->text;
        size_t next = n->end;
        bool prose = n->small;  // a word, until something shows it is a quantity

        // "fourteen fifty": two figures side by side are an amount, a time or a year.
        if (auto second = joined(next) && whole(*n) ? number(w, next) : std::nullopt; second && whole(*second) && second->value >= 10 && second->value < 100) {
            bool clock = i && n->value <= 24 && second->value < 60 && find({"at", "by", "until", "till", "from", "before", "after", "around"}, core(i - 1));
            std::string joiner = !money(second->end).empty() ? "." : clock ? ":" : n->value == 20 ? "" : second->end == w.size() ? "." : "?";
            if (joiner != "?") {
                text += joiner + second->text;
                next = second->end;
                prose = false;
            }
        }

        // "three by eight", "three sets of eight reps"
        if (joined(next) && next == n->end && whole(*n)) {
            bool sets = core(next) == "sets" && core(next + 1) == "of";
            size_t from = next + (sets ? 2 : 1);
            if (sets || find({"by", "x", "times"}, core(next)))
                if (auto each = joined(from) ? number(w, from) : std::nullopt) {
                    next = each->end;
                    if (joined(next) && core(next) == "reps") ++next;
                    put(text + "x" + each->text, w[next - 1].tail);
                    i = next;
                    continue;
                }
        }

        if (std::string sign = money(next); !sign.empty()) {
            text = sign + text;
            ++next;
            prose = false;
            size_t from = next + (core(next) == "and" ? 1 : 0);
            if (auto cents = joined(from) && !text.contains('.') ? number(w, from) : std::nullopt; cents && whole(*cents) && cents->value < 100) {
                bool named = find({"cent", "cents"}, core(cents->end)).has_value();
                if (named || (from == next && cents->value >= 10 && cents->end == w.size())) {  // "fourteen dollars fifty"
                    text += (cents->value < 10 ? ".0" : ".") + cents->text;
                    next = cents->end + (named ? 1 : 0);
                }
            }
            if (joined(next) && find({"a", "an", "per"}, core(next)))
                if (auto each = find({"hour", "day", "week", "month", "year"}, core(next + 1))) {
                    static constexpr std::string_view rates[] = {"/hr", "/day", "/week", "/month", "/year"};
                    text += rates[*each];
                    next += 2;
                }
        } else if (joined(next)) {
            struct Unit { std::string_view said, short_form; };
            static constexpr Unit units[] = {
                {"percent", "%"}, {"kilo", "kg"}, {"kilos", "kg"}, {"kilogram", "kg"}, {"kilograms", "kg"}, {"grams", "g"}, {"kilometer", "km"}, {"kilometers", "km"},
                {"kilometre", "km"}, {"kilometres", "km"}, {"minute", " min"}, {"minutes", " min"}, {"second", " sec"}, {"seconds", " sec"}, {"o'clock", ":00"}};
            if (auto unit = std::ranges::find(units, core(next), &Unit::said); unit != std::end(units)) {
                text += unit->short_form;
                ++next;
                prose = false;
            } else if (find({"cent", "cents"}, core(next)) && n->value < 100 && whole(*n)) {
                text = (n->value < 10 ? "$0.0" : "$0.") + n->text;
                ++next;
                prose = false;
            } else if (find({"hour", "hours", "day", "days", "week", "weeks", "mile", "miles", "pound", "pounds", "meters", "metres", "liters", "litres", "reps", "sets", "pages"}, core(next))) {
                prose = false;
            }
        }
        // "Client rate, ninety dollars": the pause between a name and its only figure is not a comma one would type.
        bool ends = next == w.size() || (core(next) == "new" && core(next + 1) == "line");
        if (!prose && ends && out.ends_with(',') && std::count(out.begin() + std::ptrdiff_t(out.rfind('\n') + 1), out.end(), ',') == 1) out.pop_back();
        put(prose ? w[i].text : text, w[next - 1].tail);
        i = next;
    }
    while (!out.empty() && std::string_view("., ").contains(out.back())) out.pop_back();  // a line in a list has no full stop
    return out;
}

}  // namespace spoken
