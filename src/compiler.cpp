#include "molt/compiler.hpp"

#include "json.hpp"

#include <algorithm>
#include <cctype>

namespace molt {

std::string CompileResult::errors() const {
    std::string out;
    for (auto& d : diagnostics) {
        if (d.severity != "error") continue;
        out += "brain.cpp:" + std::to_string(d.line) + ':' + std::to_string(d.column) + ": error: " + d.message + '\n';
        if (!d.help.empty()) out += "    help: " + d.help + '\n';
    }
    return out.empty() ? raw : out;
}

void parse_diagnostics(std::string_view text, CompileResult& result) {
    while (!text.empty()) {
        size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == text.npos ? text.size() : end + 1);
        json::Value v;
        if (line.starts_with('{') && json::parse(line, v) && v["severity"]) {
            Diagnostic d{v["severity"].string, v["message"].string, v["help"].string, int(v["line"].number), int(v["col"].number)};
            if (d.help.empty()) d.help = v["label"].string;
            result.diagnostics.push_back(std::move(d));
        } else if (!line.empty()) {
            (result.raw += line) += '\n';
        }
    }
}

std::string check_source(std::string_view s) {
    int line = 1;
    bool line_start = true;  // only blanks and comments so far on this line
    auto error = [&](const char* what) { return "brain.cpp:" + std::to_string(line) + ":1: error: " + what + '\n'; };
    auto word_char = [](char c) { return std::isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; };

    // Rejecting splices, digraphs and raw strings keeps this small lexer in step with a real one.
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\n') ++line;
        if (s[i] != '\\') continue;
        // C++23 joins the lines even with blanks between the backslash and the end of the line.
        size_t next = s.find_first_not_of(" \t\v\f", i + 1);
        if (next != s.npos && (s[next] == '\n' || s[next] == '\r')) return error("line continuations are not allowed here");
    }
    line = 1;
    for (size_t i = 0; i < s.size();) {
        char c = s[i];
        std::string_view rest = s.substr(i);
        if (c == '\n') { ++line; ++i; line_start = true; continue; }
        if (std::isspace((unsigned char)c)) { ++i; continue; }
        if (rest.starts_with("//")) { i = std::min(s.find('\n', i), s.size()); continue; }
        if (rest.starts_with("/*")) {
            size_t end = s.find("*/", i + 2);
            if (end == s.npos) return error("unterminated comment");
            line += int(std::count(s.begin() + i, s.begin() + end, '\n'));
            i = end + 2;
            continue;
        }
        if (c == '#' || rest.starts_with("%:")) {
            std::string_view directive = rest.substr(0, std::min(rest.find('\n'), rest.size()));
            directive = directive.substr(0, directive.find("//"));
            while (!directive.empty() && std::isspace((unsigned char)directive.back())) directive.remove_suffix(1);
            bool fine = directive == "#include \"molt/sdk.hpp\"";
            if (directive.starts_with("#include <") && directive.ends_with('>')) {
                auto name = directive.substr(10, directive.size() - 11);
                fine = std::ranges::all_of(name, [](char n) { return std::islower((unsigned char)n) || std::isdigit((unsigned char)n) || n == '_'; });
            }
            if (!fine || !line_start) return error("only #include \"molt/sdk.hpp\" and standard headers like #include <map> are allowed; no other directives");
            i += directive.size();
            continue;
        }
        line_start = false;
        if (std::isdigit((unsigned char)c)) {
            while (i < s.size() && (word_char(s[i]) || s[i] == '.' || (s[i] == '\'' && i + 1 < s.size() && word_char(s[i + 1])))) ++i;
            continue;
        }
        if (word_char(c)) {
            size_t start = i;
            while (i < s.size() && word_char(s[i])) ++i;
            if (i < s.size() && s[i] == '"' && s[i - 1] == 'R' && i - start <= 3) return error("raw strings are not allowed here");
            auto word = s.substr(start, i - start);
            if (word == "asm" || word == "__asm__" || word == "__asm") return error("inline assembly is not allowed");
            continue;
        }
        if (c == '"' || c == '\'') {
            for (++i; i < s.size() && s[i] != c && s[i] != '\n'; ++i) if (s[i] == '\\') ++i;
            if (i >= s.size() || s[i] != c) return error("unterminated literal");
        }
        ++i;
    }
    return "";
}

CompileResult Toolchain::compile(const std::string& source) {
    CompileResult result;
    if (std::string error = check_source(source); !error.empty()) {
        result.raw = error;
        return result;
    }
    return run_compiler(source);
}

}  // namespace molt
