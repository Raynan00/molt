// The Evolution Timeline: every version of the brain that ever went live, on disk.
#pragma once
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace molt {

struct Snapshot {
    int version = 0;
    int parent = 0;          // the version it evolved from; 0 for the seed
    std::string label;       // "Expense Tracker"
    std::string source;      // brain_vN.cpp
    std::string diff;        // unified, against parent
    std::string binary;      // toolchain path; rebuilt from source if it has gone missing
    double compile_ms = 0;
    long long created = 0;   // unix seconds
    bool healthy = true;     // false once it has crashed in use
};

std::string unified_diff(const std::string& before, const std::string& after, const std::string& before_name,
                         const std::string& after_name, int context = 3);

// Thread-safe. Writes through to its directory: brain_vN.cpp, brain_vN.diff and timeline.json.
class Timeline {
public:
    explicit Timeline(std::filesystem::path directory);

    int add(int parent, std::string label, std::string source, std::string binary, double compile_ms);
    void remove(int version);  // its children move to its parent
    void set_active(int version);
    void set_healthy(int version, bool healthy);
    void set_binary(int version, std::string binary);

    std::optional<Snapshot> get(int version) const;
    std::vector<Snapshot> all() const;
    int active() const;

private:
    Snapshot* find(int version);
    void save() const;

    mutable std::mutex mutex_;
    std::filesystem::path directory_;
    std::vector<Snapshot> snapshots_;
    int active_ = 0;
};

}  // namespace molt
