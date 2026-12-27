#include "json.hpp"

#include <charconv>
#include <cstdio>

namespace molt::json {
namespace {

const Value kNull;

struct Parser {
    std::string_view s;
    size_t i = 0;

    void space() { while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i; }
    bool eat(char c) { space(); return i < s.size() && s[i] == c && ++i; }
    bool word(std::string_view w) { return s.substr(i).starts_with(w) && (i += w.size()); }

    bool hex4(unsigned& code) {
        if (i + 4 > s.size()) return false;
        auto [end, error] = std::from_chars(s.data() + i, s.data() + i + 4, code, 16);
        i += 4;
        return error == std::errc{} && end == s.data() + i;
    }
    static void utf8(std::string& out, unsigned c) {
        if (c < 0x80) out += char(c);
        else if (c < 0x800) (out += char(0xC0 | c >> 6)) += char(0x80 | (c & 63));
        else if (c < 0x10000) ((out += char(0xE0 | c >> 12)) += char(0x80 | (c >> 6 & 63))) += char(0x80 | (c & 63));
        else (((out += char(0xF0 | c >> 18)) += char(0x80 | (c >> 12 & 63))) += char(0x80 | (c >> 6 & 63))) += char(0x80 | (c & 63));
    }
    bool text(std::string& out) {
        if (!eat('"')) return false;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) return false;
            switch (c = s[i++]) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    unsigned code = 0, low = 0;
                    if (!hex4(code)) return false;
                    if (code >= 0xD800 && code < 0xDC00 && word("\\u")) {
                        if (!hex4(low)) return false;
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    }
                    utf8(out, code);
                    break;
                }
                default: out += c;
            }
        }
        return false;
    }
    bool value(Value& v, int depth) {
        if (depth > 64) return false;
        space();
        if (i >= s.size()) return false;
        if (s[i] == '"') { v.type = Value::Type::string; return text(v.string); }
        if (eat('[')) {
            v.type = Value::Type::array;
            if (eat(']')) return true;
            do if (!value(v.items.emplace_back(), depth + 1)) return false; while (eat(','));
            return eat(']');
        }
        if (eat('{')) {
            v.type = Value::Type::object;
            if (eat('}')) return true;
            do {
                auto& [key, member] = v.members.emplace_back();
                if (!text(key) || !eat(':') || !value(member, depth + 1)) return false;
            } while (eat(','));
            return eat('}');
        }
        if (word("null")) return true;
        if (word("true")) { v.type = Value::Type::boolean; v.number = 1; return true; }
        if (word("false")) { v.type = Value::Type::boolean; return true; }
        v.type = Value::Type::number;
        auto [end, error] = std::from_chars(s.data() + i, s.data() + s.size(), v.number);
        i = size_t(end - s.data());
        return error == std::errc{};
    }
};

}  // namespace

const Value& Value::operator[](std::string_view key) const {
    for (auto& [name, value] : members) if (name == key) return value;
    return kNull;
}
const Value& Value::operator[](size_t index) const { return index < items.size() ? items[index] : kNull; }

bool parse(std::string_view text, Value& out) {
    Parser p{text};
    out = {};
    if (!p.value(out, 0)) return false;
    p.space();
    return p.i == text.size();
}

std::string quote(std::string_view text) {
    std::string out = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\') (out += '\\') += c;
        else if (c == '\n') out += "\\n";
        else if ((unsigned char)c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
            out += buffer;
        } else out += c;
    }
    return out + '"';
}

}  // namespace molt::json
