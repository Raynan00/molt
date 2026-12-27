#include "molt/observer.hpp"
#define MOLT_NO_MAIN
#include "molt/sdk.hpp"

#include <algorithm>
#include <exception>
#include <map>

namespace molt {
namespace {

using Clock = std::chrono::steady_clock;

struct Lines {
    std::vector<std::string_view> finished;  // the ones followed by Enter that aren't blank
    std::string_view last;                   // still being typed
};
Lines split(std::string_view notes) {
    auto blank = [](std::string_view s) { return std::ranges::none_of(s, [](unsigned char c) { return c > ' '; }); };
    Lines lines;
    for (size_t at; (at = notes.find('\n')) != notes.npos; notes.remove_prefix(at + 1))
        if (auto line = notes.substr(0, at); !blank(line)) lines.finished.push_back(line);
    if (!blank(notes)) lines.last = notes;
    return lines;
}

// What kind of line it is, judged only by its form: "rent $900" and "lunch $12" are alike, "ran 5 km" is not.
std::string form(std::string_view line) {
    Entry e = parse_entry(line);
    std::set<std::string> units;
    for (auto& n : e.numbers) units.insert(lower(n.unit));
    std::string out = e.date.empty() ? "" : "date";
    for (auto& unit : units) out += '|' + unit;
    size_t start = line.find_first_not_of(" \t");
    if (out.empty() && start != line.npos && !std::isalnum((unsigned char)line[start]) && (unsigned char)line[start] < 0x80) out = line[start];  // "- milk"
    return out;
}

// Whether an answer about `before` is no use for `now`: a line it was about has gone. More lines are what it was for.
bool outdated(std::string_view before, std::string_view now) {
    Lines was = split(before), is = split(now);
    is.finished.push_back(is.last);
    if (was.finished.empty())
        return std::ranges::none_of(is.finished, [&](auto line) { return line.starts_with(was.last.substr(0, line.size())) && !line.empty(); });
    return std::ranges::any_of(was.finished, [&](auto line) { return std::ranges::find(is.finished, line) == is.finished.end(); });
}

// Whether the line that was still being typed in `before` has since turned into something else: "filled 38L" is one
// thing, "filled 38L $61 at 45210 km" makes for a better card. `paused`: count the last line of `now` as finished too.
bool filled_out(std::string_view before, std::string_view now, bool paused) {
    std::string_view last = split(before).last;
    Lines is = split(now);
    if (paused) is.finished.push_back(is.last);
    return !last.empty() && std::ranges::any_of(is.finished, [&](auto line) { return line.starts_with(last) && form(line) != form(last); });
}

}  // namespace

Proposal parse_reply(std::string_view reply) {
    size_t open = reply.find("```");
    if (open == reply.npos) return {};
    size_t start = reply.find('\n', open), close = reply.rfind("\n```");
    if (start == reply.npos || close == reply.npos || close <= start) return {};

    Proposal p;
    p.source = std::string(reply.substr(start + 1, close - start));
    size_t at = reply.substr(0, open).find("LABEL:");
    if (at != reply.npos) {
        std::string_view line = reply.substr(at + 6);
        line = line.substr(0, line.find_first_of("\r\n"));
        while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
        while (!line.empty() && line.back() == ' ') line.remove_suffix(1);
        p.label = std::string(line.substr(0, 40));
        while (!p.label.empty() && line.size() > 40 && (unsigned char)p.label.back() >= 0x80) p.label.pop_back();
    }
    if (p.label.empty()) p.label = "Update";
    return p;
}

std::string add_card(const std::string& brain, const std::string& reply) {
    if (reply.empty() || reply.contains("#include")) return reply;  // a whole file
    std::string card = reply.substr(0, reply.find("void molt::render("));  // some models add a render() of their own
    size_t render = brain.find("void molt::render("), end = brain.rfind('}');
    if (render == brain.npos || end == brain.npos || end < render) return card;

    constexpr std::string_view intro = "static void ";
    std::string name;
    for (size_t at = card.find(intro); at != card.npos; at = card.find(intro, at + 1)) {
        size_t start = at + intro.size(), open = card.find('(', start), close = card.find(')', start);
        if (open != card.npos && close != card.npos && card.substr(open, close - open).contains("Context") &&
            card.substr(open, close - open).contains("Ui"))
            name = card.substr(start, open - start);
    }
    if (name.empty()) return card;  // not a card: the compiler's error will say so

    // A card that is there already is replaced where it stands, and is being called from render() as it is.
    size_t old = brain.find("\n" + std::string(intro) + name + "("), old_end = old == brain.npos ? old : brain.find("\n}\n", old);
    if (old_end < render) {
        size_t start = old + 1;  // along with the comment above it
        for (size_t line; start > 1 && brain.compare(line = brain.rfind('\n', start - 2) + 1, 2, "//") == 0;) start = line;
        return brain.substr(0, start) + card + brain.substr(old_end + 3);
    }

    // The blank first version leaves its parameters unnamed.
    size_t body = brain.find('{', render);
    std::string before = brain.substr(0, render), calls = brain.substr(body + 1, end - body - 1);
    while (!calls.empty() && (unsigned char)calls.back() <= ' ') calls.pop_back();
    return before + card + "\nvoid molt::render(const Context& ctx, Ui& ui) {" + calls + "\n    " + name + "(ctx, ui);\n}\n";
}

Observer::Observer(Supervisor& supervisor, Timeline& timeline, Model model, Callbacks callbacks, Options options)
    : supervisor_(supervisor), timeline_(timeline), model_(std::move(model)), callbacks_(std::move(callbacks)), options_(std::move(options)) {
    habit_.rejected = options_.rejected;
    thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
}

Observer::~Observer() {
    thread_.request_stop();
    if (thread_.joinable()) thread_.join();
}

void Observer::notes_changed(std::string notes) {
    std::optional<std::stop_source> cancel;
    {
        std::lock_guard lock(mutex_);
        if (notes == habit_.notes) return;
        line_finished_ = notes.size() > habit_.notes.size() && std::ranges::count(notes, '\n') > std::ranges::count(habit_.notes, '\n');
        enters_ += line_finished_;
        habit_.notes = std::move(notes);
        changed_ = Clock::now();
        if (asking_ && (outdated(seen_, habit_.notes) || filled_out(seen_, habit_.notes, false))) cancel = asking_;
    }
    if (cancel) cancel->request_stop();
    wake_.notify_all();
}

void Observer::action(std::string what) {
    std::lock_guard lock(mutex_);
    habit_.actions.push_back(std::move(what));
    if (habit_.actions.size() > 20) habit_.actions.pop_front();
}

void Observer::reject(std::string label) {
    std::lock_guard lock(mutex_);
    habit_.rejected.insert(std::move(label));
}

bool Observer::is_rejected(const std::string& label) {
    std::lock_guard lock(mutex_);
    return habit_.rejected.contains(label);
}

// Whether what was typed since the last look is worth asking about before the user stops. mutex_ is held.
bool Observer::stands_out() const {
    size_t same = size_t(std::ranges::mismatch(habit_.notes, seen_).in1 - habit_.notes.begin()), typed = habit_.notes.size() - same;
    size_t start = same ? habit_.notes.rfind('\n', same - 1) + 1 : 0;  // npos + 1 is 0
    Lines fresh = split(std::string_view(habit_.notes).substr(start));
    auto news = [&](std::string_view line) { return !known_.contains(form(line)); };
    if (std::ranges::any_of(fresh.finished, news)) return true;
    if (fresh.last.empty() || !news(fresh.last)) return false;
    // "8 reps, 4 se" is on its way to being "8 reps, 4 sets".
    if (auto f = form(fresh.last); !f.empty() && std::ranges::any_of(known_, [&](auto& known) { return known.starts_with(f); })) return false;
    Entry entry = parse_entry(fresh.last);
    unsigned char end = (unsigned char)fresh.last[fresh.last.find_last_not_of(" \t")];
    if (std::isdigit(end) || end == '.' || end == ',' || end == '-' || end == '/') return false;  // in the middle of a number
    return typed >= 20 || (typed >= 8 && entry.name.size() >= 3 && !entry.numbers.empty());
}

// Remembers which forms of line need no more looks while they are being typed. A pause still gets one, because two
// habits can share a form. mutex_ is held.
void Observer::learn(Outcome outcome, const std::string& notes) {
    std::map<std::string, int> forms;
    Lines lines = split(notes);
    for (auto line : lines.finished) ++forms[form(line)];
    if (outcome == Outcome::nothing) {
        for (auto& [f, count] : forms) if (count > 1) known_.insert(f);  // one of a kind may become a habit yet
    } else if (outcome == Outcome::live) {
        if (!lines.last.empty()) ++forms[form(lines.last)];
        std::erase_if(forms, [&](auto& f) { return known_.contains(f.first); });
        if (forms.size() != 1) return;  // it made one card, and can't say for which
        known_.insert(forms.begin()->first);
        Lines now = split(habit_.notes);
        now.finished.push_back(now.last);
        if (std::ranges::all_of(now.finished, [&](auto line) { return line.empty() || known_.contains(form(line)); })) seen_ = habit_.notes;
    }
}

void Observer::run(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (!stop.stop_requested()) {
        if (habit_.notes == seen_) {
            wake_.wait(lock, stop, [&] { return habit_.notes != seen_; });
            continue;
        }
        bool first = looked_ == Clock::time_point{};
        auto due = std::max(changed_ + options_.idle, first ? changed_ : looked_ + options_.min_gap);
        if (stands_out()) due = std::min(due, first ? changed_ : looked_ + options_.rolling);
        if (Clock::now() < due) {
            auto before = changed_;
            wake_.wait_until(lock, stop, due, [&] { return changed_ != before; });
            continue;
        }
        seen_ = habit_.notes;
        looked_ = Clock::now();
        if (std::ranges::none_of(seen_, [](unsigned char c) { return c > ' '; })) continue;
        Habit habit = habit_;
        std::string notes = seen_;
        std::stop_source source;
        asking_ = source;
        lock.unlock();
        Outcome outcome;
        {
            std::stop_callback both(stop, [&] { source.request_stop(); });
            outcome = look(stop, source.get_token(), std::move(habit));
        }
        lock.lock();
        asking_.reset();
        learn(outcome, notes);
        if (outcome == Outcome::stale) seen_.clear();
    }
    lock.unlock();
    supervisor_.discard();
}

// Until the user finishes a line or pauses, so nothing moves in the middle of a word.
bool Observer::wait_for_a_break(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    asking_.reset();  // the answer is in; from here the card itself shows whether it still fits
    int enters = enters_;
    while (!stop.stop_requested() && !line_finished_ && enters_ == enters && Clock::now() < changed_ + options_.pause) {
        auto before = changed_;
        wake_.wait_until(lock, stop, changed_ + options_.pause, [&] { return changed_ != before; });
    }
    return !stop.stop_requested();
}

Observer::Outcome Observer::look(std::stop_token stop, std::stop_token cancelled, Habit habit) {
    try {
        int base = timeline_.active();
        auto current = timeline_.get(base);
        if (!current) return Outcome::dropped;
        habit.source = current->source;
        const std::string asked_about = habit.notes;

        EvolveResult result;
        for (int attempt = 0; attempt < 2; ++attempt) {  // one repair, then let it go
            Proposal proposal = parse_reply(model_(habit, cancelled));
            if (cancelled.stop_requested()) return Outcome::stale;
            proposal.source = add_card(habit.source, proposal.source);
            if (proposal.source.empty() || proposal.source == habit.source) {
                if (attempt) break;
                return Outcome::nothing;
            }
            if (is_rejected(proposal.label)) return Outcome::nothing;  // it may have been undone while the model was thinking
            result = supervisor_.stage(proposal.source, proposal.label, base);
            if (result.stage == EvolveResult::Stage::staged) {
                if (!wait_for_a_break(stop)) return Outcome::dropped;
                if (is_rejected(proposal.label)) { supervisor_.discard(); return Outcome::dropped; }
                if (std::unique_lock lock(mutex_); filled_out(asked_about, habit_.notes, true)) {
                    lock.unlock();
                    supervisor_.discard();
                    return Outcome::stale;
                }
                result = supervisor_.commit();
                if (result.stage == EvolveResult::Stage::unchanged) {
                    supervisor_.discard();
                    std::lock_guard lock(mutex_);
                    // Nothing to show because what it was for has gone: not the card's fault, so no repair and no complaint.
                    if (outdated(asked_about, habit_.notes)) return Outcome::stale;
                    habit.notes = habit_.notes;
                }
            }
            if (result.ok()) break;
            if (timeline_.active() != base) return Outcome::dropped;  // undone or scrubbed away from meanwhile
            habit.attempt = std::move(proposal.source);
            habit.error = result.error;
        }
        if (callbacks_.on_result) callbacks_.on_result(result);
        return result.ok() ? Outcome::live : Outcome::dropped;
    } catch (const std::exception& e) {
        if (cancelled.stop_requested()) return Outcome::stale;
        if (callbacks_.on_problem) callbacks_.on_problem(e.what());
        return Outcome::dropped;
    }
}

}  // namespace molt
