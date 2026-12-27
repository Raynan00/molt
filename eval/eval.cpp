// Runs the real model on a file of notes and prints every card it makes, failures included. See README.md here.
#include "molt/host.hpp"
#include "molt/observer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>

using namespace molt;
namespace fs = std::filesystem;

struct Step { std::string notes; bool card = true, extends = false; };
struct Case { std::string name; std::vector<Step> steps; };

// "# name", then the notes, then "=> card", "=> extends" (a card that is there already grows) or "=> none". More notes and another "=>" continue the same page.
static std::vector<Case> load(const char* path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error(std::string("can't open ") + path);
    std::vector<Case> cases;
    std::string line, notes;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("# ")) { cases.push_back({line.substr(2), {}}); notes.clear(); }
        else if (line.starts_with("=> ")) cases.back().steps.push_back({notes, line != "=> none", line == "=> extends"});
        else if (!cases.empty() && !line.empty()) notes += line + "\n";
    }
    return cases;
}

// Whether `after` has the cards and controls of `before`, and nothing but more inside them.
static bool extends(const Tree& before, const Tree& after) {
    auto cards = [](const Tree& t) { return std::ranges::count(t, "card", &Node::kind); };
    return cards(before) == cards(after) && std::ranges::all_of(before, [&](auto& n) {
        return n.id.empty() || std::ranges::any_of(after, [&](auto& m) { return m.kind == n.kind && m.id == n.id && (n.kind != "timer" || m.value == n.value); });
    });
}

static void print(const Tree& tree) {
    for (auto& n : tree) {
        if (n.kind == "end") continue;
        std::string value = n.value, list;
        if (n.kind == "progress") value = std::to_string(int(std::stod(value) * 100 + 0.5)) + "%";
        if (n.kind == "timer") value = std::to_string(std::stoi(value) / 60) + ":" + (std::stoi(value) % 60 < 10 ? "0" : "") + std::to_string(std::stoi(value) % 60);
        for (char c : n.list) list += c == '\x1f' ? "  " : c == '\x1e' ? "| " : std::string(1, c);
        std::printf("    %-10s %s%s%s%s%s\n", n.kind.c_str(), n.label.c_str(), n.label.empty() || value.empty() ? "" : ": ", value.c_str(),
                    list.empty() ? "" : "  ", list.c_str());
    }
}

// Types each page at a person's pace with the Observer watching, as in an app, and times how long after a line was
// finished its card appeared. Never longer than `patience` after the last key.
static void type_out(const std::vector<Case>& cases, int runs, const Model& model, Toolchain& toolchain, const fs::path& scratch, const std::string& today, const std::string& blank) {
    using Clock = std::chrono::steady_clock;
    constexpr auto patience = std::chrono::seconds(12);
    std::minstd_rand random(7);
    int looks = 0, wanted = 0, landed = 0, early = 0, unwanted = 0;
    std::vector<double> waits;
    for (int run = 1; run <= runs; ++run) for (size_t i = 0; i < cases.size(); ++i) {
        std::printf("\n%s (run %d)\n", cases[i].name.c_str(), run);
        Timeline timeline(scratch / ("typed-" + std::to_string(run) + "-" + std::to_string(i)));
        std::mutex mutex;
        std::condition_variable changed;
        Tree tree;
        std::vector<std::pair<Clock::time_point, EvolveResult>> cards;
        std::atomic<int> asked{0};
        Supervisor supervisor(toolchain, timeline, {[&](int, Tree t) { std::lock_guard lock(mutex); tree = std::move(t); }, [](auto, auto) {}, [](int, int, auto) {}});
        supervisor.start(blank, {.today = today, .now = 1798300000});
        Observer observer(supervisor, timeline, [&](const Habit& h, std::stop_token stop) {
            ++asked;
            auto began = Clock::now();
            auto report = [&](const std::string& what) {
                std::printf("  look at \"...%s\"%s: %.1f s, %s\n", h.notes.substr(h.notes.rfind('\n', h.notes.size() - 2) + 1).c_str(), h.error.empty() ? "" : " (repair)",
                            std::chrono::duration<double>(Clock::now() - began).count(), what.c_str());
            };
            try {
                std::string reply = model(h, stop);
                Proposal p = parse_reply(reply);
                report(p.source.empty() ? "NO_OP" : p.label);
                return reply;
            } catch (...) { report(stop.stop_requested() ? "cancelled" : "failed"); throw; }
        }, {[&](const EvolveResult& r) { if (!r.ok()) std::printf("  gave up: %s\n", r.error.substr(0, 300).c_str()); { std::lock_guard lock(mutex); cards.emplace_back(Clock::now(), r); } changed.notify_all(); },
            [](std::string why) { std::printf("  problem: %s\n", why.c_str()); }}, {});
        std::string notes;
        for (auto& step : cases[i].steps) {
            size_t before;
            Tree was;
            { std::lock_guard lock(mutex); before = cards.size(); was = tree; }
            std::string text = step.notes.substr(notes.empty() ? 0 : notes.size() + 1);
            text.pop_back();  // stops at the end of the last line, without Enter
            if (!notes.empty()) text = "\n" + text;
            for (char c : text) {
                double pause = std::uniform_real_distribution<double>(90, 170)(random) + (c == ' ' ? 40 : c == '\n' ? 250 : 0);
                notes += c;
                supervisor.set_notes(notes, today, 1798300000);
                observer.notes_changed(notes);
                std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(pause));
            }
            auto last = Clock::now();
            std::unique_lock lock(mutex);
            changed.wait_until(lock, last + patience, [&] { return cards.size() > before && cards.back().second.ok(); });
            wanted += step.card;
            bool any = cards.size() > before && cards.back().second.ok();
            if (any && step.extends && !extends(was, tree)) std::puts("  not extended: it changed or added something else");
            if (any) {
                double wait = std::chrono::duration<double>(cards.back().first - last).count();
                std::printf("  %s: %s, %.1f s %s the last key\n", step.card ? "ok" : "MISS", cards.back().second.label.c_str(), std::abs(wait), wait < 0 ? "before" : "after");
                print(tree);
                if (step.card) { ++landed; early += wait <= 0.3; waits.push_back(std::max(0.0, wait)); } else ++unwanted;
            } else std::printf("  %s\n", step.card ? "MISS: no card" : "ok: left alone");
        }
        looks += asked;
        std::printf("  %d looks\n", int(asked));
    }
    std::sort(waits.begin(), waits.end());
    std::printf("\n%d of %d cards appeared, %d of them by the time typing stopped; %d unwanted; %d looks", landed, wanted, early, unwanted, looks);
    if (!waits.empty()) std::printf("; wait after the last key %.1f s median, %.1f s at worst", waits[waits.size() / 2], waits.back());
    std::puts(".");
}

int main(int argc, char** argv) try {
    bool typing = argc > 1 && std::string_view(argv[1]) == "--typing";
    if (typing) { --argc; ++argv; }
    if (argc < 2) { std::puts("Usage: molt_eval [--typing] CASES.txt [runs] [today]"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Model model = model_from_environment();
    if (!model) throw std::runtime_error("set MOLT_API_KEY first");
    int runs = argc > 2 ? std::atoi(argv[2]) : 1, wanted = 0, passed = 0, repaired = 0;
    std::string today = argc > 3 ? argv[3] : "2026-12-26";
    const std::string blank = "#include \"molt/sdk.hpp\"\n\nvoid molt::render(const Context&, Ui&) {}\n";
    auto toolchain = Toolchain::detect();
    if (!toolchain) throw std::runtime_error("FTLC was not found");
    fs::path scratch = fs::temp_directory_path() / ("molt-eval-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::vector<double> waits;

    auto cases = load(argv[1]);
    if (typing) {
        type_out(cases, runs, model, *toolchain, scratch, today, blank);
        std::error_code ignored;
        fs::remove_all(scratch, ignored);
        return 0;
    }
    for (int run = 1; run <= runs; ++run) for (size_t i = 0; i < cases.size(); ++i) {
        std::printf("\n%s (run %d)\n", cases[i].name.c_str(), run);
        Timeline timeline(scratch / (std::to_string(run) + "-" + std::to_string(i)));
        Tree tree;
        std::mutex mutex;
        Supervisor supervisor(*toolchain, timeline, {[&](int, Tree t) { std::lock_guard lock(mutex); tree = std::move(t); }, [](auto, auto) {}, [](int, int, auto) {}});
        supervisor.start(blank, {.today = today, .now = 1798300000});
        for (auto& step : cases[i].steps) {
            std::istringstream shown(step.notes);
            for (std::string line; std::getline(shown, line);) std::printf("  > %s\n", line.c_str());
            supervisor.set_notes(step.notes, today, 1798300000);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            Habit habit{.notes = step.notes, .source = timeline.get(timeline.active())->source};
            Tree before;
            { std::lock_guard lock(mutex); before = tree; }
            auto began = std::chrono::steady_clock::now();
            EvolveResult result;
            bool quiet = false, retried = false;
            for (int attempt = 0; attempt < 2 && !result.ok() && !quiet; ++attempt) {
                std::string reply = model(habit, {});
                Proposal p = parse_reply(reply);
                if (!p.source.empty()) {  // the plan it made first
                    std::istringstream plan(reply.substr(0, reply.find("LABEL:")));
                    for (std::string line; std::getline(plan, line);) if (!line.empty()) std::printf("  | %s\n", line.c_str());
                }
                p.source = add_card(habit.source, p.source);
                quiet = p.source.empty();
                if (quiet) break;
                retried = attempt > 0;
                result = supervisor.evolve(p.source, p.label, timeline.active());
                if (!result.ok()) std::printf("  attempt failed: %s\n", result.error.substr(0, 300).c_str());
                habit.attempt = p.source;
                habit.error = result.error;
            }
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
            if (result.ok()) waits.push_back(seconds);
            if (step.extends && result.ok()) {  // a minute and a half on every timer, to see what is made of it
                for (auto& n : before) if (n.kind == "timer") supervisor.set_state("elapsed:" + n.id, "90");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            bool grown = true;
            if (std::lock_guard lock(mutex); step.extends) grown = extends(before, tree);
            bool good = step.card ? result.ok() && grown : quiet;
            if (!grown) std::puts("  not extended: it changed or added something else");
            ++wanted; passed += good; repaired += good && retried;
            std::printf("  %s in %.1f s%s: %s\n", good ? "ok" : "MISS", seconds, retried ? ", second try" : "", result.ok() ? result.label.c_str() : quiet ? "left alone" : "nothing usable");
            std::lock_guard lock(mutex);
            if (result.ok() || (quiet && !tree.empty())) print(tree);  // left alone, a card should still have taken in what is new
        }
    }
    std::sort(waits.begin(), waits.end());
    std::printf("\n%d of %d as expected, %d of them on the second try", passed, wanted, repaired);
    if (!waits.empty()) std::printf("; cards took %.1f s median, %.1f s at worst", waits[waits.size() / 2], waits.back());
    std::puts(".");
    std::error_code ignored;
    fs::remove_all(scratch, ignored);
} catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 1; }
