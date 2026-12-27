// Keeps exactly one healthy brain running, swaps in better ones, and falls back when one fails.
#pragma once
#include "molt/compiler.hpp"
#include "molt/timeline.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace molt {

// One widget from Ui: kind is "card", "end", "stat", "badge", "progress", "sparkline", "table", "button",
// "timer", "check" or "steps". In `list`, \x1f ends a cell and \x1e ends a row.
struct Node {
    std::string kind, id, label, value, list;
    bool operator==(const Node&) const = default;
};
using Tree = std::vector<Node>;

struct Inputs {
    std::string notes, today;
    long long now = 0;
    std::map<std::string, std::string> state;
};

struct EvolveResult {
    enum class Stage { live, staged, compile, health, unchanged };  // how far it got
    Stage stage = Stage::compile;
    int version = 0;         // set when live
    std::string label;
    double compile_ms = 0;
    double swap_ms = 0;      // spawn, health check and first render; for a staged one, commit() to on screen
    std::string error;       // compiler errors, or why the health check failed
    bool shows = false;      // it draws something the live brain doesn't, for the notes as they are now
    bool ok() const { return stage == Stage::live; }
};

// A brain that is compiled, healthy and running off screen, waiting for the right moment.
struct StagedEvolution {
    std::string label, source;
    std::string diff;        // against `base`
    double compile_ms = 0;
    int base = 0;            // the version it was written for; it can't replace any other
};

class Supervisor {
public:
    // All callbacks run on background threads and must not call back into the Supervisor.
    struct Callbacks {
        std::function<void(int version, Tree)> on_tree;
        std::function<void(std::string key, std::string value)> on_state;
        std::function<void(int from, int to, std::string reason)> on_rollback;  // to == 0: nothing left to run
    };
    struct Options {
        std::chrono::milliseconds health{200};  // a new brain must answer a ping and render within this
        std::chrono::milliseconds hang{1000};   // a live brain that takes longer than this is replaced
    };

    Supervisor(Toolchain& toolchain, Timeline& timeline, Callbacks callbacks);
    Supervisor(Toolchain& toolchain, Timeline& timeline, Callbacks callbacks, Options options);
    ~Supervisor();

    // Resumes the timeline's active version, or compiles `seed` as v1. Blocks.
    EvolveResult start(const std::string& seed, Inputs inputs);
    // Compile, health-check, swap, record. The old brain keeps running until the new one has rendered,
    // and stays if anything fails. If `base` is given and is no longer the active version, nothing happens:
    // the source was written against something the user has since left. With `base`, a brain that shows nothing
    // new for the current notes is refused too. Blocks; call it off the UI thread.
    EvolveResult evolve(const std::string& source, const std::string& label, int base = 0);

    // evolve() in two halves, so the slow one can happen before anyone is waiting. stage() compiles and health-checks,
    // and keeps the brain running off screen in place of whatever was staged before. A failure leaves that one alone.
    EvolveResult stage(const std::string& source, const std::string& label, int base);
    // Renders the notes as they are now with the staged brain and swaps it in: a few ms. `unchanged` means it has nothing
    // new to show for them; it stays staged. Any other failure drops it.
    EvolveResult commit();
    void discard();
    std::optional<StagedEvolution> staged() const;

    bool activate(int version);  // scrub to any version. Blocks for a few ms.
    bool undo();                 // back to the active version's parent, and drop the active version

    // These return immediately. Renders coalesce; events never do.
    void set_notes(std::string notes, std::string today, long long now);
    void send_event(std::string id, std::string value = "");
    void set_state(std::string key, std::string value);  // something the host knows, such as how far a timer has got

private:
    struct Brain;
    using BrainPtr = std::shared_ptr<Brain>;
    struct Candidate {
        StagedEvolution about;
        std::string binary;
        BrainPtr brain;
    };

    BrainPtr launch(const std::string& binary, std::string& error);
    bool shows_more(std::unique_lock<std::mutex>& lock, const BrainPtr& brain, std::string& error);
    void go_live(Candidate& candidate, EvolveResult& result);
    bool launch_version(int version, std::string& error);
    void adopt(BrainPtr brain, int version);
    void receive(const BrainPtr& brain, std::string_view bytes);
    void send_render(Brain& brain, std::string event, std::string value);
    void pump();
    void watch();
    void recover(const BrainPtr& failed);

    Toolchain& toolchain_;
    Timeline& timeline_;
    Callbacks callbacks_;
    Options options_;

    // Taken in this order.
    std::mutex operation_;  // one evolve/activate/recover at a time
    std::mutex delivery_;   // held while calling on_tree, so an old brain's tree never lands after a new one's
    mutable std::mutex mutex_;  // everything below
    std::condition_variable changed_;
    Inputs inputs_;
    BrainPtr active_;
    std::optional<Candidate> staged_;
    bool dirty_ = false;
    std::deque<std::pair<std::string, std::string>> events_;
    long long sequence_ = 0;
    bool stopping_ = false;
    std::thread watcher_;
};

}  // namespace molt
