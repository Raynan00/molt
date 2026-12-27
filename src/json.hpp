// Just enough JSON for compiler diagnostics, the timeline index and LLM APIs.
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace molt::json {

struct Value {
    enum class Type { null, boolean, number, string, array, object };
    Type type = Type::null;
    double number = 0;  // booleans too
    std::string string;
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> members;

    const Value& operator[](std::string_view key) const;  // null if absent
    const Value& operator[](size_t index) const;
    explicit operator bool() const { return type != Type::null; }
};

bool parse(std::string_view text, Value& out);
std::string quote(std::string_view text);  // with the surrounding "

}  // namespace molt::json
