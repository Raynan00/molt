#include "molt/host.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <utility>

namespace molt {
namespace {

using Clock = std::chrono::steady_clock;
using Fields = std::vector<std::string>;

double ms_since(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

// The other half of the wire format in sdk.hpp.
std::string frame(const Fields& fields) {
    std::string data;
    for (auto& f : fields) (data += std::to_string(f.size()) + ':') += f;
    return std::to_string(data.size()) + '\n' + data;
}

// Takes one whole frame off the front of `buffer`. nullopt: need more bytes. Throws if it isn't a frame.
std::optional<Fields> take_frame(std::string& buffer) {
    // Returns past `stop`, or `begin` if the number may continue in bytes still to come.
    auto number = [](const char* begin, const char* end, char stop, size_t& out) {
        auto [at, error] = std::from_chars(begin, end, out);
        if (at == end && end - begin < 12 && (begin == end || error == std::errc{})) return begin;
        if (error != std::errc{} || at == end || *at != stop) throw std::runtime_error("sent something that isn't a frame");
        return at + 1;
    };
    const char *begin = buffer.data(), *end = begin + buffer.size();
    size_t size = 0;
    const char* p = number(begin, end, '\n', size);
    if (p == begin) return std::nullopt;
    if (size > (16u << 20)) throw std::runtime_error("sent an oversized frame");
    if (size_t(end - p) < size) return std::nullopt;
    const char* last = p + size;
    Fields fields;
    while (p < last) {
        size_t n = 0;
        const char* text = number(p, last, ':', n);
        if (text == p || size_t(last - text) < n) throw std::runtime_error("sent a malformed frame");
        fields.emplace_back(text, n);
        p = text + n;
    }
    buffer.erase(0, size_t(last - begin));
    return fields;
}

struct Reply {
    Tree tree;
    std::vector<std::pair<std::string, std::string>> sets;
};

Reply parse_ui(Fields& f) {
    static constexpr std::string_view kinds[] = {"card", "end", "stat", "badge", "progress", "sparkline", "table", "button", "timer", "check", "steps"};
    if (f.size() < 3 || f.size() > 10'000) throw std::runtime_error("sent a malformed UI tree");
    size_t sets = std::strtoull(f[2].c_str(), nullptr, 10), rest = f.size() - 3;
    if (sets % 2 || sets > rest || (rest - sets) % 5) throw std::runtime_error("sent a malformed UI tree");
    Reply reply;
    size_t i = 3;
    for (; i < 3 + sets; i += 2) reply.sets.emplace_back(std::move(f[i]), std::move(f[i + 1]));
    int depth = 0;
    for (; i < f.size(); i += 5) {
        Node n{std::move(f[i]), std::move(f[i + 1]), std::move(f[i + 2]), std::move(f[i + 3]), std::move(f[i + 4])};
        if (std::ranges::find(kinds, n.kind) == std::end(kinds)) throw std::runtime_error("sent an unknown widget");
        depth += n.kind == "card" ? 1 : n.kind == "end" ? -1 : 0;
        if (depth < 0 || depth > 1) throw std::runtime_error("nested one card inside another");
        reply.tree.push_back(std::move(n));
    }
    if (depth) throw std::runtime_error("sent an unclosed card");
    return reply;
}

constexpr const char* nothing_new = "it ran, but drew nothing new for the current notes";

}  // namespace

// Guarded by Supervisor::mutex_. `process` is set before a render can be in flight.
struct Supervisor::Brain {
    int version = 0;
    std::unique_ptr<BrainProcess> process;
    std::string buffer;
    bool alive = true, blameless = false;
    std::string death;
    bool pong = false;
    std::optional<Tree> first;     // its trial render
    Tree last;                     // what it shows now
    bool waiting = false;          // a render is in flight
    bool answering_event = false;  // ...and it carries an event
    Clock::time_point sent;
};

Supervisor::Supervisor(Toolchain& t, Timeline& l, Callbacks c) : Supervisor(t, l, std::move(c), Options{}) {}
Supervisor::Supervisor(Toolchain& toolchain, Timeline& timeline, Callbacks callbacks, Options options)
    : toolchain_(toolchain), timeline_(timeline), callbacks_(std::move(callbacks)), options_(options), watcher_([this] { watch(); }) {}

Supervisor::~Supervisor() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    watcher_.join();
    BrainPtr last;
    std::optional<Candidate> spare;
    std::lock_guard lock(mutex_);
    last.swap(active_);
    spare.swap(staged_);
    // Unlocks before these go: destroying a process waits for its callbacks, which take mutex_.
}

EvolveResult Supervisor::start(const std::string& seed, Inputs inputs) {
    {
        std::lock_guard lock(mutex_);
        inputs_ = std::move(inputs);
    }
    {
        std::lock_guard operation(operation_);
        for (int v = timeline_.active(); v;) {
            auto snapshot = timeline_.get(v);
            if (!snapshot) break;
            std::string error;
            if (launch_version(v, error)) return {EvolveResult::Stage::live, v, snapshot->label, snapshot->compile_ms, 0, ""};
            timeline_.set_healthy(v, false);
            v = snapshot->parent;
        }
    }
    return evolve(seed, "Blank page");
}

EvolveResult Supervisor::evolve(const std::string& source, const std::string& label, int base) {
    EvolveResult result;
    result.label = label;
    CompileResult compiled = toolchain_.compile(source);
    result.compile_ms = compiled.ms;
    if (!compiled.ok) {
        result.error = compiled.errors();
        return result;
    }

    std::lock_guard operation(operation_);
    result.stage = EvolveResult::Stage::health;
    if (base && timeline_.active() != base) {
        result.error = "the active version changed while this one was being written";
        return result;
    }
    auto started = Clock::now();
    Candidate candidate{{label, source, "", compiled.ms, base}, compiled.binary, launch(compiled.binary, result.error)};
    if (!candidate.brain) return result;
    if (base) {
        std::unique_lock lock(mutex_);
        result.shows = shows_more(lock, candidate.brain, result.error);
        if (!result.shows) {
            if (result.error.empty()) result.error = nothing_new;
            return result;
        }
    }
    go_live(candidate, result);
    result.swap_ms = ms_since(started);
    return result;
}

EvolveResult Supervisor::stage(const std::string& source, const std::string& label, int base) {
    EvolveResult result;
    result.label = label;
    CompileResult compiled = toolchain_.compile(source);
    result.compile_ms = compiled.ms;
    if (!compiled.ok) {
        result.error = compiled.errors();
        return result;
    }
    // Not under operation_: nothing here touches the live brain, so an undo needn't wait for it.
    result.stage = EvolveResult::Stage::health;
    auto parent = timeline_.get(base);
    std::string diff = parent ? unified_diff(parent->source, source, "brain_v" + std::to_string(base) + ".cpp", "staged") : "";
    std::optional<Candidate> candidate;  // destroyed after the lock is released, whichever one it then holds
    candidate.emplace(StagedEvolution{label, source, std::move(diff), compiled.ms, base}, compiled.binary, launch(compiled.binary, result.error));
    if (!candidate->brain) return result;
    std::unique_lock lock(mutex_);
    result.shows = shows_more(lock, candidate->brain, result.error);
    if (!result.error.empty()) return result;
    staged_.swap(candidate);
    result.stage = EvolveResult::Stage::staged;
    return result;
}

EvolveResult Supervisor::commit() {
    auto started = Clock::now();
    std::optional<Candidate> candidate;
    std::lock_guard operation(operation_);
    EvolveResult result;
    result.stage = EvolveResult::Stage::health;
    {
        std::unique_lock lock(mutex_);
        candidate.swap(staged_);
        if (!candidate) {
            result.error = "nothing is staged";
            return result;
        }
        result.label = candidate->about.label;
        result.compile_ms = candidate->about.compile_ms;
        if (timeline_.active() != candidate->about.base) {
            result.error = "the active version changed while this one was waiting";
            return result;
        }
        result.shows = shows_more(lock, candidate->brain, result.error);
        if (!result.error.empty()) return result;
        if (!result.shows) {
            result.error = nothing_new;
            result.stage = EvolveResult::Stage::unchanged;
            if (!staged_) staged_.swap(candidate);  // unless a newer one arrived meanwhile
            return result;
        }
    }
    go_live(*candidate, result);
    result.swap_ms = ms_since(started);
    return result;
}

void Supervisor::discard() {
    std::optional<Candidate> dropped;
    std::lock_guard lock(mutex_);
    dropped.swap(staged_);
}

std::optional<StagedEvolution> Supervisor::staged() const {
    std::lock_guard lock(mutex_);
    return staged_ ? std::optional(staged_->about) : std::nullopt;
}

// operation_ is held.
void Supervisor::go_live(Candidate& c, EvolveResult& result) {
    result.version = timeline_.add(timeline_.active(), c.about.label, c.about.source, c.binary, c.about.compile_ms);
    adopt(c.brain, result.version);
    result.stage = EvolveResult::Stage::live;
}

// Has a brain that isn't live render exactly what the live one last rendered, and compares. `error` says if it failed to.
bool Supervisor::shows_more(std::unique_lock<std::mutex>& lock, const BrainPtr& brain, std::string& error) {
    // The live brain may be a keystroke behind. It catches up in about a millisecond; never wait long for it.
    changed_.wait_for(lock, options_.health, [&] { return !active_ || !active_->alive || (!active_->waiting && !dirty_ && events_.empty()); });
    BrainPtr live = active_;
    Tree now = live ? live->last : Tree{};
    brain->first.reset();
    if (brain->alive) send_render(*brain, "", "");
    changed_.wait_for(lock, options_.health, [&] { return !brain->alive || brain->first; });
    if (brain->alive && brain->first) return !live || *brain->first != now;
    error = !brain->alive ? brain->death : "didn't respond within " + std::to_string(options_.health.count()) + " ms";
    return false;
}

bool Supervisor::activate(int version) {
    std::lock_guard operation(operation_);
    if (std::lock_guard lock(mutex_); active_ && active_->alive && active_->version == version) return true;
    std::string error;
    return launch_version(version, error);
}

bool Supervisor::undo() {
    std::lock_guard operation(operation_);
    auto current = timeline_.get(timeline_.active());
    std::string error;
    if (!current || !current->parent || !launch_version(current->parent, error)) return false;
    timeline_.remove(current->version);
    return true;
}

void Supervisor::set_notes(std::string notes, std::string today, long long now) {
    std::lock_guard lock(mutex_);
    inputs_.notes = std::move(notes);
    inputs_.today = std::move(today);
    inputs_.now = now;
    dirty_ = true;
    pump();
}

void Supervisor::set_state(std::string key, std::string value) {
    std::lock_guard lock(mutex_);
    auto& stored = inputs_.state[std::move(key)];
    if (stored == value) return;
    stored = std::move(value);
    dirty_ = true;
    pump();
}

void Supervisor::send_event(std::string id, std::string value) {
    std::lock_guard lock(mutex_);
    events_.emplace_back(std::move(id), std::move(value));
    pump();
}

// Starts a brain and proves it healthy: it must answer a ping and render the current notes in time.
Supervisor::BrainPtr Supervisor::launch(const std::string& binary, std::string& error) {
    auto brain = std::make_shared<Brain>();
    std::weak_ptr<Brain> weak = brain;
    try {
        brain->process = toolchain_.spawn(
            binary, [this, weak](std::string_view bytes) { if (auto b = weak.lock()) receive(b, bytes); },
            [this, weak](std::string reason) {
                auto b = weak.lock();
                if (!b) return;
                {
                    std::lock_guard lock(mutex_);
                    if (b->alive) {
                        b->alive = false;
                        b->blameless = reason.empty();
                        b->death = reason.empty() ? "lost its connection" : reason;
                    }
                }
                changed_.notify_all();
            });
    } catch (const std::exception& e) {
        error = e.what();
        return nullptr;
    }
    {
        std::unique_lock lock(mutex_);
        brain->process->send(frame({"ping", "1"}));
        send_render(*brain, "", "");
        changed_.wait_for(lock, options_.health, [&] { return !brain->alive || (brain->pong && brain->first); });
        if (brain->alive && brain->pong && brain->first) return brain;
        error = !brain->alive ? brain->death : "didn't respond within " + std::to_string(options_.health.count()) + " ms";
        brain->alive = false;
    }
    return nullptr;
}

bool Supervisor::launch_version(int version, std::string& error) {
    auto snapshot = timeline_.get(version);
    if (!snapshot) return false;
    BrainPtr brain = snapshot->binary.empty() ? nullptr : launch(snapshot->binary, error);
    if (!brain) {  // the cached binary may be gone; the source is what counts
        CompileResult compiled = toolchain_.compile(snapshot->source);
        if (!compiled.ok) { error = compiled.errors(); return false; }
        timeline_.set_binary(version, compiled.binary);
        brain = launch(compiled.binary, error);
    }
    if (!brain) return false;
    adopt(brain, version);
    return true;
}

void Supervisor::adopt(BrainPtr brain, int version) {
    BrainPtr old;  // declared first, so it is destroyed after every lock is released
    {
        std::lock_guard delivery(delivery_);
        Tree tree;
        {
            std::lock_guard lock(mutex_);
            brain->version = version;
            tree = std::move(*brain->first);
            brain->last = tree;
            old = std::exchange(active_, brain);
            dirty_ = true;  // notes may have changed since the trial render
        }
        timeline_.set_active(version);
        if (callbacks_.on_tree) callbacks_.on_tree(version, std::move(tree));
    }
    {
        std::lock_guard lock(mutex_);
        pump();
    }
    changed_.notify_all();
}

void Supervisor::receive(const BrainPtr& brain, std::string_view bytes) {
    std::vector<Reply> replies;
    {
        std::lock_guard lock(mutex_);
        if (!brain->alive) return;
        try {
            brain->buffer += bytes;
            while (auto fields = take_frame(brain->buffer)) {
                if (fields->empty()) continue;
                if (fields->front() == "pong") { brain->pong = true; continue; }
                if (fields->front() != "ui") throw std::runtime_error("sent an unknown message");
                Reply reply = parse_ui(*fields);
                brain->waiting = false;
                // A trial render's state changes are dropped: until it is adopted a brain has no effects.
                if (brain != active_) { brain->first = std::move(reply.tree); continue; }
                for (auto& [key, value] : reply.sets) inputs_.state[key] = value;
                if (brain->answering_event && !reply.sets.empty()) dirty_ = true;  // let every widget see the new state
                brain->last = reply.tree;
                replies.push_back(std::move(reply));
            }
        } catch (const std::exception& e) {
            brain->alive = false;
            brain->death = e.what();
        }
        if (brain == active_) pump();
    }
    changed_.notify_all();
    if (replies.empty()) return;

    std::lock_guard delivery(delivery_);
    for (auto& reply : replies)
        if (callbacks_.on_state) for (auto& [key, value] : reply.sets) callbacks_.on_state(key, value);
    int version = 0;
    {
        std::lock_guard lock(mutex_);
        if (brain == active_) version = brain->version;
    }
    if (version && callbacks_.on_tree) callbacks_.on_tree(version, std::move(replies.back().tree));
}

void Supervisor::send_render(Brain& brain, std::string event, std::string value) {
    Fields fields{"render", std::to_string(++sequence_), inputs_.notes, inputs_.today, std::to_string(inputs_.now), event, value};
    for (auto& [key, stored] : inputs_.state) { fields.push_back(key); fields.push_back(stored); }
    brain.waiting = true;
    brain.answering_event = !event.empty();
    brain.sent = Clock::now();
    brain.process->send(frame(fields));
}

// Sends the next render if the brain is free. mutex_ is held.
void Supervisor::pump() {
    if (!active_ || !active_->alive || active_->waiting) return;
    if (!events_.empty()) {
        auto [id, value] = std::move(events_.front());
        events_.pop_front();
        send_render(*active_, std::move(id), std::move(value));
    } else if (dirty_) {
        dirty_ = false;
        send_render(*active_, "", "");
    } else {
        return;
    }
    changed_.notify_all();  // the watcher has a new deadline
}

void Supervisor::watch() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (active_ && active_->alive && active_->waiting && Clock::now() - active_->sent > options_.hang) {
            active_->alive = false;
            active_->death = "stopped responding";
        }
        if (active_ && !active_->alive) {
            BrainPtr failed = active_;
            lock.unlock();
            recover(failed);
            failed.reset();
            lock.lock();
        } else if (active_ && active_->waiting) {
            changed_.wait_until(lock, active_->sent + options_.hang + std::chrono::milliseconds(1));
        } else {
            changed_.wait(lock);
        }
    }
}

void Supervisor::recover(const BrainPtr& failed) {
    std::lock_guard operation(operation_);
    int from = 0;
    std::string reason, error;
    bool blameless = false;
    {
        std::lock_guard lock(mutex_);
        if (active_ != failed) return;  // already replaced
        from = failed->version;
        reason = failed->death;
        blameless = failed->blameless;
    }
    auto snapshot = timeline_.get(from);
    if (blameless && launch_version(from, error)) return;
    if (!blameless) timeline_.set_healthy(from, false);
    int to = snapshot ? snapshot->parent : 0;
    while (to && !launch_version(to, error)) {
        auto next = timeline_.get(to);
        to = next ? next->parent : 0;
    }
    if (!to && !blameless && launch_version(from, error)) to = from;  // nothing older: give it one more go
    if (!to) {
        std::lock_guard lock(mutex_);
        active_.reset();  // the caller still holds `failed`, so nothing is destroyed under the lock
    }
    if (callbacks_.on_rollback) callbacks_.on_rollback(from, to, reason);
}

}  // namespace molt
