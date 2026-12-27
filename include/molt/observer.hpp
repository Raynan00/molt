// Watches what the user does and asks a model whether the app should grow. It asks while they are still typing, keeps
// the answer compiled and running off screen, and shows it when they finish a line or pause.
#pragma once
#include "molt/host.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <thread>

namespace molt {

// What a model gets to see.
struct Habit {
    std::string notes;
    std::string source;              // the running brain.cpp
    std::deque<std::string> actions; // recent, oldest first
    std::set<std::string> rejected;  // labels the user has undone; don't offer them again
    std::string attempt, error;      // second try only: the code that failed, and why
};

// Returns "NO_OP", or "LABEL: Expense Tracker" followed by a ```cpp block holding either one card function
// (see add_card) or a whole brain.cpp.
// Runs on the observer's thread and may block; should give up when stop is requested, which also happens when the lines
// it was asked about are deleted. Throws if it can't answer.
using Model = std::function<std::string(const Habit&, std::stop_token)>;

// An LLM, from MOLT_API_KEY, MOLT_BASE_URL and MOLT_MODEL. Speaks the Anthropic and OpenAI-compatible APIs.
// Empty if neither a key nor a base URL is set.
Model model_from_environment();

struct Proposal { std::string label, source; };  // empty source: leave things as they are
Proposal parse_reply(std::string_view reply);
// Adds the last `static void name(...Context...)` in `card` to `brain`, and calls it at the end of render(). If `brain`
// has a function of that name already, the new one takes its place, so a card can grow where it stands. Models write only
// the new part, so an app with ten cards evolves as fast as an empty one. A whole brain.cpp is returned as it is.
std::string add_card(const std::string& brain, const std::string& card);

class Observer {
public:
    // Both run on the observer's thread.
    struct Callbacks {
        std::function<void(const EvolveResult&)> on_result;  // went live, or failed twice and was dropped
        std::function<void(std::string)> on_problem;         // the model couldn't be reached
    };
    struct Options {
        std::chrono::milliseconds pause{250};    // a card that is ready appears after a pause this long, or on Enter
        std::chrono::milliseconds rolling{400};  // between two looks while typing; each also needs something new to see
        std::chrono::milliseconds idle{500};     // look after a pause this long even if nothing stood out
        std::chrono::milliseconds min_gap{2000}; // between two of those
        std::set<std::string> rejected;          // from earlier sessions
    };

    Observer(Supervisor& supervisor, Timeline& timeline, Model model, Callbacks callbacks, Options options);
    ~Observer();

    // Return immediately.
    void notes_changed(std::string notes);
    void action(std::string what);
    void reject(std::string label);

private:
    enum class Outcome { nothing, live, dropped, stale };
    void run(std::stop_token stop);
    Outcome look(std::stop_token stop, std::stop_token cancelled, Habit habit);
    bool wait_for_a_break(std::stop_token stop);
    bool stands_out() const;
    bool is_rejected(const std::string& label);
    void learn(Outcome outcome, const std::string& notes);

    Supervisor& supervisor_;
    Timeline& timeline_;
    Model model_;
    Callbacks callbacks_;
    Options options_;

    std::mutex mutex_;
    std::condition_variable_any wake_;
    Habit habit_;
    std::string seen_;             // the notes at the last look
    std::set<std::string> known_;  // forms of line that have been dealt with, so typing more of them is no news
    std::optional<std::stop_source> asking_;  // set while the model is thinking about seen_
    int enters_ = 0;
    bool line_finished_ = false;   // the last change was Enter
    std::chrono::steady_clock::time_point changed_{}, looked_{};
    std::jthread thread_;
};

}  // namespace molt
