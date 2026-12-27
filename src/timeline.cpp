#include "molt/timeline.hpp"

#include "json.hpp"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string_view>

namespace molt {
namespace fs = std::filesystem;
namespace {

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
// Through a temporary, so a crash or a full disk never leaves half a file.
void write_file(const fs::path& path, std::string_view data) {
    fs::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary);
        out.write(data.data(), std::streamsize(data.size()));
        if (!out.flush()) return;  // keep the old file
    }
    std::error_code ignored;
    fs::rename(temporary, path, ignored);
}
std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        size_t end = text.find('\n');
        lines.push_back(text.substr(0, end));
        text.remove_prefix(end == text.npos ? text.size() : end + 1);
    }
    return lines;
}

}  // namespace

std::string unified_diff(const std::string& before, const std::string& after, const std::string& before_name,
                         const std::string& after_name, int context) {
    auto a = split_lines(before), b = split_lines(after);
    // Longest common subsequence. Brains are a few hundred lines, so quadratic is fine.
    size_t n = a.size(), m = b.size();
    std::vector<int> lcs((n + 1) * (m + 1));
    auto at = [&](size_t i, size_t j) -> int& { return lcs[i * (m + 1) + j]; };
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;) at(i, j) = a[i] == b[j] ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));

    struct Line { char kind; std::string_view text; size_t i, j; };
    std::vector<Line> lines;
    for (size_t i = 0, j = 0; i < n || j < m;) {
        if (i < n && j < m && a[i] == b[j]) { lines.push_back({' ', a[i], i, j}); ++i, ++j; }
        else if (i < n && (j == m || at(i + 1, j) >= at(i, j + 1))) { lines.push_back({'-', a[i], i, j}); ++i; }
        else { lines.push_back({'+', b[j], i, j}); ++j; }
    }

    std::string out;
    for (size_t k = 0; k < lines.size();) {
        if (lines[k].kind == ' ') { ++k; continue; }
        size_t start = k - std::min(k, size_t(context)), end = k, quiet = 0;
        for (; end < lines.size() && quiet <= size_t(context) * 2; ++end) quiet = lines[end].kind == ' ' ? quiet + 1 : 0;
        if (quiet > size_t(context)) end -= quiet - size_t(context);
        size_t removed = 0, added = 0;
        for (size_t l = start; l < end; ++l) removed += lines[l].kind != '+', added += lines[l].kind != '-';
        if (out.empty()) out = "--- " + before_name + "\n+++ " + after_name + "\n";
        out += "@@ -" + std::to_string(lines[start].i + (removed > 0)) + ',' + std::to_string(removed) + " +" +
               std::to_string(lines[start].j + (added > 0)) + ',' + std::to_string(added) + " @@\n";
        for (size_t l = start; l < end; ++l) ((out += lines[l].kind) += lines[l].text) += '\n';
        k = end;
    }
    return out;
}

Timeline::Timeline(fs::path directory) : directory_(std::move(directory)) {
    fs::create_directories(directory_);
    json::Value index;
    if (!json::parse(read_file(directory_ / "timeline.json"), index)) return;
    for (auto& item : index["versions"].items) {
        Snapshot s;
        s.version = int(item["version"].number);
        s.parent = int(item["parent"].number);
        s.label = item["label"].string;
        s.binary = item["binary"].string;
        s.compile_ms = item["compile_ms"].number;
        s.created = (long long)item["created"].number;
        s.healthy = item["healthy"].number != 0;
        std::string stem = "brain_v" + std::to_string(s.version);
        s.source = read_file(directory_ / (stem + ".cpp"));
        s.diff = read_file(directory_ / (stem + ".diff"));
        if (s.version > 0 && !s.source.empty()) snapshots_.push_back(std::move(s));
    }
    active_ = int(index["active"].number);
    if (!find(active_)) active_ = snapshots_.empty() ? 0 : snapshots_.back().version;
}

Snapshot* Timeline::find(int version) {
    auto it = std::ranges::find(snapshots_, version, &Snapshot::version);
    return it == snapshots_.end() ? nullptr : &*it;
}

void Timeline::save() const {
    std::string out = "{\"active\":" + std::to_string(active_) + ",\"versions\":[";
    for (auto& s : snapshots_) {
        out += (&s == &snapshots_.front() ? "\n" : ",\n");
        out += "{\"version\":" + std::to_string(s.version) + ",\"parent\":" + std::to_string(s.parent) +
               ",\"label\":" + json::quote(s.label) + ",\"binary\":" + json::quote(s.binary) +
               ",\"compile_ms\":" + std::to_string(s.compile_ms) + ",\"created\":" + std::to_string(s.created) +
               ",\"healthy\":" + (s.healthy ? "true" : "false") + "}";
    }
    write_file(directory_ / "timeline.json", out + "\n]}\n");
}

int Timeline::add(int parent, std::string label, std::string source, std::string binary, double compile_ms) {
    std::lock_guard lock(mutex_);
    Snapshot s;
    s.version = snapshots_.empty() ? 1 : snapshots_.back().version + 1;
    s.parent = parent;
    s.label = std::move(label);
    s.source = std::move(source);
    s.binary = std::move(binary);
    s.compile_ms = compile_ms;
    s.created = std::time(nullptr);
    std::string stem = "brain_v" + std::to_string(s.version);
    if (const Snapshot* from = find(parent))
        s.diff = unified_diff(from->source, s.source, "brain_v" + std::to_string(parent) + ".cpp", stem + ".cpp");
    write_file(directory_ / (stem + ".cpp"), s.source);
    write_file(directory_ / (stem + ".diff"), s.diff);
    snapshots_.push_back(std::move(s));
    active_ = snapshots_.back().version;
    save();
    return active_;
}

void Timeline::remove(int version) {
    std::lock_guard lock(mutex_);
    const Snapshot* gone = find(version);
    if (!gone) return;
    int parent = gone->parent;
    std::erase_if(snapshots_, [&](const Snapshot& s) { return s.version == version; });
    for (auto& s : snapshots_) {
        if (s.parent != version) continue;
        s.parent = parent;
        std::string stem = "brain_v" + std::to_string(s.version);
        if (const Snapshot* from = find(parent))
            s.diff = unified_diff(from->source, s.source, "brain_v" + std::to_string(parent) + ".cpp", stem + ".cpp");
        write_file(directory_ / (stem + ".diff"), s.diff);
    }
    if (active_ == version) active_ = parent;
    save();
    std::error_code ignored;
    std::string stem = "brain_v" + std::to_string(version);
    fs::remove(directory_ / (stem + ".cpp"), ignored);
    fs::remove(directory_ / (stem + ".diff"), ignored);
}

void Timeline::set_active(int version) {
    std::lock_guard lock(mutex_);
    if (version != active_ && find(version)) { active_ = version; save(); }
}
void Timeline::set_healthy(int version, bool healthy) {
    std::lock_guard lock(mutex_);
    if (Snapshot* s = find(version)) { s->healthy = healthy; save(); }
}
void Timeline::set_binary(int version, std::string binary) {
    std::lock_guard lock(mutex_);
    if (Snapshot* s = find(version)) { s->binary = std::move(binary); save(); }
}

std::optional<Snapshot> Timeline::get(int version) const {
    std::lock_guard lock(mutex_);
    auto it = std::ranges::find(snapshots_, version, &Snapshot::version);
    return it == snapshots_.end() ? std::nullopt : std::optional(*it);
}
std::vector<Snapshot> Timeline::all() const { std::lock_guard lock(mutex_); return snapshots_; }
int Timeline::active() const { std::lock_guard lock(mutex_); return active_; }

}  // namespace molt
