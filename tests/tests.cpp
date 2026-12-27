// Drives the real compiler and real brains; nothing here is mocked except the language model.
// Usage: molt_tests [name filter]
#include "molt/observer.hpp"
#define MOLT_NO_MAIN
#include "molt/sdk.hpp"

#include "json.hpp"
#include "../examples/desk/spoken.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

using namespace std::chrono_literals;
using namespace molt;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(x) ((x) ? void() : (void)(++failures, std::printf("    FAILED %s:%d  %s\n", __FILE__, __LINE__, #x)))

static std::string read(const char* path) {
    std::ifstream in(fs::path(MOLT_SOURCE_DIR) / path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
static std::string brain(const std::string& body, const std::string& before = "") {
    return "#include \"molt/sdk.hpp\"\n" + before + "void molt::render(const Context& ctx, Ui& ui) {\n    (void)ctx; (void)ui;\n    " + body + "\n}\n";
}

static Toolchain& toolchain() {
    static auto t = Toolchain::detect();
    return *t;
}

// A supervisor with its own timeline directory, recording everything it reports.
struct Rig {
    struct Rollback { int from, to; std::string reason; };
    fs::path directory;
    std::mutex mutex;
    std::condition_variable changed;
    int version = 0, trees = 0;
    Tree tree;
    std::map<std::string, std::string> state;
    std::vector<Rollback> rollbacks;
    Timeline timeline;
    Supervisor supervisor;

    static fs::path root() {
        static auto d = fs::temp_directory_path() / ("molt-test-" + std::to_string(std::time(nullptr)));
        return d;
    }
    static fs::path fresh() {
        static int n = 0;
        return root() / std::to_string(++n);
    }
    explicit Rig(fs::path d = fresh())
        : directory(d), timeline(d),
          supervisor(toolchain(), timeline,
                     {[this](int v, Tree t) { std::lock_guard l(mutex); version = v; tree = std::move(t); ++trees; changed.notify_all(); },
                      [this](std::string k, std::string v) { std::lock_guard l(mutex); state[k] = v; changed.notify_all(); },
                      [this](int f, int t, std::string r) { std::lock_guard l(mutex); rollbacks.push_back({f, t, r}); changed.notify_all(); }}) {}

    template <class F> bool eventually(F f, std::chrono::milliseconds limit = 3000ms) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, limit, f);
    }
    bool shows(const std::string& label) {
        return std::ranges::any_of(tree, [&](const Node& n) { return n.label == label; });
    }
};

static void compile_seed() {
    std::string seed = read("examples/desk/brains/seed_brain.cpp");
    std::vector<double> times;
    for (int i = 0; i < 12; ++i) {  // a changed comment makes each one a cold compile of new source
        auto r = toolchain().compile(seed + "// " + std::to_string(std::time(nullptr)) + "." + std::to_string(i) + "\n");
        CHECK(r.ok);
        if (!r.ok) { std::printf("%s\n", r.errors().c_str()); return; }
        times.push_back(r.ms);
    }
    std::ranges::sort(times);
    std::printf("    seed_brain.cpp at -O3, 12 cold compiles: min %.1f  median %.1f  max %.1f ms\n", times.front(), times[6], times.back());
    CHECK(times[6] < 50);
}

static void compile_errors() {
    auto r = toolchain().compile(brain("int x = \"no\";"));
    CHECK(!r.ok);
    CHECK(!r.diagnostics.empty());
    CHECK(r.errors().contains("brain.cpp:4:"));
    CHECK(!toolchain().compile("#include \"/etc/passwd\"\n").ok);
}

static void source_check() {
    CHECK(check_source("#include \"molt/sdk.hpp\"\n#include <vector>\n").empty());
    CHECK(!check_source("#include \"/etc/passwd\"\n").empty());
    CHECK(!check_source("#include </etc/passwd>\n").empty());
    CHECK(!check_source("  #  embed <x>\n").empty());
    CHECK(!check_source("/* a */ #define X\n").empty());
    CHECK(!check_source("%:include \"/etc/passwd\"\n").empty());
    CHECK(!check_source("#inc\\\nlude \"/etc/passwd\"\n").empty());
    for (std::string blank : {"", " ", "\t", "\v", "\f", " \t ", "\r", " \r"}) {  // C++23 splices across blanks too
        CHECK(!check_source("as\\" + blank + "\nm(\"nop\");\n").empty());
        CHECK(!check_source("// \\" + blank + "\n/*\n#include \"/etc/passwd\"\n// */\n").empty());
    }
    CHECK(check_source("auto s = \"a\\n\"; char c = '\\\\';\n").empty());
}

static void hot_swap() {
    Rig rig;
    auto v1 = rig.supervisor.start(brain("ui.stat(\"one\", ctx.notes);"), {.notes = "hello"});
    CHECK(v1.ok() && v1.version == 1);
    CHECK(rig.eventually([&] { return rig.version == 1 && rig.shows("one"); }));

    // Type throughout the swap. Every note must be answered, and v1 must never render after v2 has.
    std::atomic<bool> stop{false};
    std::thread typing([&] {
        for (int i = 0; !stop; ++i) { rig.supervisor.set_notes("n" + std::to_string(i), "2026-01-01", i); std::this_thread::sleep_for(2ms); }
        rig.supervisor.set_notes("last", "2026-01-01", 0);
    });
    auto v2 = rig.supervisor.evolve(brain("ui.stat(\"two\", ctx.notes); if (ui.button(\"b\", \"Add\")) ui.set_state(\"n\", std::to_string(ctx.number(\"n\") + 1));"), "Two");
    bool two_first = rig.eventually([&] { return rig.version == 2 && rig.shows("two"); });
    std::this_thread::sleep_for(50ms);
    stop = true;
    typing.join();
    CHECK(v2.ok() && v2.version == 2 && two_first);
    CHECK(rig.eventually([&] { return rig.version == 2 && !rig.tree.empty() && rig.tree[0].value == "last"; }));
    std::printf("    compiled in %.1f ms, swapped in %.1f ms, %d renders during it\n", v2.compile_ms, v2.swap_ms, rig.trees);

    for (int i = 0; i < 3; ++i) rig.supervisor.send_event("b");
    CHECK(rig.eventually([&] { return rig.state["n"].starts_with("3"); }));  // none lost, state carried between them
    CHECK(rig.rollbacks.empty());
}

static void compile_failure_keeps_v1() {
    Rig rig;
    rig.supervisor.start(brain("ui.stat(\"one\", ctx.notes);"), {});
    auto r = rig.supervisor.evolve(brain("this is not C++;"), "Broken");
    CHECK(r.stage == EvolveResult::Stage::compile && r.error.contains("error"));
    CHECK(rig.timeline.active() == 1 && rig.timeline.all().size() == 1);
    rig.supervisor.set_notes("alive", "", 0);
    CHECK(rig.eventually([&] { return !rig.tree.empty() && rig.tree[0].value == "alive"; }));
}

static void unhealthy_never_goes_live() {
    Rig rig;
    rig.supervisor.start(brain("ui.stat(\"one\", ctx.notes);"), {});
    struct { const char *what, *body; } cases[] = {
        {"crash", "*(volatile int*)0 = 1;"},
        {"abort", "std::abort();"},
        {"hang", "for (volatile int i = 0;; i = i + 1) {}"},
        {"exit", "std::exit(0);"},
        {"noise on stdout", "std::puts(\"hello\"); std::fflush(stdout);"},
    };
    for (auto& c : cases) {
        auto r = rig.supervisor.evolve(brain(c.body, "#include <cstdio>\n#include <cstdlib>\n"), c.what);
        CHECK(r.stage == EvolveResult::Stage::health);
        std::printf("    %-16s -> %s\n", c.what, r.error.c_str());
    }
    CHECK(rig.timeline.active() == 1 && rig.timeline.all().size() == 1 && rig.rollbacks.empty());
    rig.supervisor.set_notes("alive", "", 0);
    CHECK(rig.eventually([&] { return !rig.tree.empty() && rig.tree[0].value == "alive"; }));
}

// Healthy at first, then fails on real input: the case the health check can't catch.
static void late_failure_rolls_back() {
    struct { const char *trigger, *body; } cases[] = {
        {"crash", "if (ctx.notes == \"crash\") *(volatile int*)0 = 1;"},
        {"hang", "if (ctx.notes == \"hang\") for (volatile int i = 0;; i = i + 1) {}"},
    };
    for (auto& c : cases) {
        Rig rig;
        rig.supervisor.start(brain("ui.stat(\"one\", ctx.notes);"), {});
        CHECK(rig.supervisor.evolve(brain(std::string("ui.stat(\"two\", ctx.notes); ") + c.body), "Fragile").ok());
        rig.supervisor.set_notes(c.trigger, "", 0);
        CHECK(rig.eventually([&] { return rig.rollbacks.size() == 1; }));
        if (rig.rollbacks.empty()) continue;
        CHECK(rig.rollbacks[0].from == 2 && rig.rollbacks[0].to == 1);
        CHECK(rig.eventually([&] { return rig.version == 1 && rig.shows("one") && rig.tree[0].value == c.trigger; }));
        CHECK(rig.timeline.active() == 1 && !rig.timeline.get(2)->healthy);
        std::printf("    %-6s -> v%d, because v%d %s\n", c.trigger, rig.rollbacks[0].to, rig.rollbacks[0].from, rig.rollbacks[0].reason.c_str());
    }
}

static void sandbox() {
    if (!toolchain().sandboxed()) { std::printf("    skipped: this toolchain has no sandbox\n"); return; }
    Rig rig;
    rig.supervisor.start(brain(""), {});
    auto r = rig.supervisor.evolve(brain("std::ifstream f(\"/etc/passwd\"); std::string s; f >> s; ui.badge(s);", "#include <fstream>\n"), "Nosy");
    CHECK(r.stage == EvolveResult::Stage::health && r.error.contains("sandbox"));
}

// What the compiler itself may open, with check_source() out of the way.
static void compiler_confinement() {
    if (!toolchain().sandboxed()) { std::printf("    skipped: this toolchain has no sandbox\n"); return; }
    for (std::string before : {"#include \"/etc/passwd\"\n", "asm(\".incbin \\\"/etc/passwd\\\"\");\n", "#include \"../../../../../../etc/passwd\"\n"}) {
        auto r = toolchain().compile_unchecked(brain("", before));
        CHECK(!r.ok && !r.errors().contains("root:"));
        std::printf("    %s", r.errors().substr(0, r.errors().find('\n') + 1).c_str());
    }
    CHECK(toolchain().compile_unchecked(brain("", "#include <map>\n")).ok);
}

static void timeline_scrub_and_undo() {
    fs::path directory;
    {
        Rig rig;
        directory = rig.directory;
        rig.supervisor.start(brain("ui.stat(\"one\", ctx.notes);"), {});
        CHECK(rig.supervisor.evolve(brain("ui.stat(\"two\", ctx.notes);"), "Two").ok());
        CHECK(rig.supervisor.evolve(brain("ui.stat(\"three\", ctx.notes);"), "Three").ok());
        for (int v : {1, 3, 2, 3}) {
            auto t = std::chrono::steady_clock::now();
            CHECK(rig.supervisor.activate(v));
            std::printf("    v%d live in %.1f ms\n", v, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
            CHECK(rig.version == v);
        }
        CHECK(rig.supervisor.undo());
        CHECK(rig.version == 2 && rig.timeline.active() == 2 && rig.timeline.all().size() == 2);
        CHECK(!rig.supervisor.evolve(brain("ui.stat(\"stale\", ctx.notes);"), "Stale", 3).ok());
        auto two = *rig.timeline.get(2);
        CHECK(two.diff.contains("-    ui.stat(\"one\""));
        CHECK(two.diff.contains("+    ui.stat(\"two\"") && two.compile_ms > 0 && two.label == "Two");
    }
    Rig again(directory);  // a restart picks up where it left off
    auto r = again.supervisor.start(brain(""), {});
    CHECK(r.ok() && r.version == 2 && again.shows("two"));
}

static void diff() {
    CHECK(unified_diff("a\nb\nc\n", "a\nx\nc\n", "l", "r") == "--- l\n+++ r\n@@ -1,3 +1,3 @@\n a\n-b\n+x\n c\n");
    CHECK(unified_diff("a\n", "a\n", "l", "r").empty());
}

static void json_round_trip() {
    json::Value v;
    CHECK(json::parse("{\"a\":[1,{\"b\":" + json::quote("q\"\\\n\x01é") + "}],\"c\":\"\\u00e9\\ud83d\\ude00\"}", v));
    CHECK(v["a"][1]["b"].string == "q\"\\\n\x01é" && v["c"].string == "é😀");
    CHECK(!json::parse("{\"a\":", v));
    CHECK(!json::parse(std::string(100'000, '['), v));  // no stack overflow
}

static void reply_format() {
    CHECK(parse_reply("NO_OP").source.empty());
    auto p = parse_reply("LABEL: Expense Tracker\n```cpp\nint x;\n```\n");
    CHECK(p.label == "Expense Tracker" && p.source == "int x;\n");
    CHECK(parse_reply("```cpp\nunfinished").source.empty());

    std::string card = "static int two() { return 2; }\n\nstatic void b(const molt::Context& ctx, molt::Ui& ui) {\n    ui.badge(\"b\");\n}\n";
    std::string blank = add_card("#include \"molt/sdk.hpp\"\n\nvoid molt::render(const Context&, Ui&) {}\n", card);
    CHECK(blank.ends_with("void molt::render(const Context& ctx, Ui& ui) {\n    b(ctx, ui);\n}\n") && blank.contains("two()"));
    std::string second = add_card(blank, "// c, in\n// two lines\nstatic void c(const molt::Context& ctx, molt::Ui& ui) {\n}\n");
    CHECK(second.ends_with("{\n    b(ctx, ui);\n    c(ctx, ui);\n}\n"));
    CHECK(parse_reply("SEEN: sets x3 -> training\nNO_OP").source.empty());
    std::string with_render = "static void c(const molt::Context& ctx, molt::Ui& ui) {}\n\nvoid molt::render(const Context& ctx, Ui& ui) { c(ctx, ui); }\n";
    CHECK(add_card(blank, with_render).ends_with("{\n    b(ctx, ui);\n    c(ctx, ui);\n}\n"));
    CHECK(add_card(blank, second) == second);  // a whole file replaces the old one
    std::string longer = add_card(second, "static void b(const molt::Context& ctx, molt::Ui& ui) {\n    ui.badge(\"longer\");\n}\n");
    CHECK(longer.contains("longer") && !longer.contains("\"b\"") && longer.contains("two()"));  // one card changed, in its place
    CHECK(!add_card(second, "static void c(const molt::Context& ctx, molt::Ui& ui) {\n}\n").contains("// "));
    CHECK(longer.find("static void b(") < longer.find("static void c(") && longer.ends_with("{\n    b(ctx, ui);\n    c(ctx, ui);\n}\n"));
}

static void entry_parsing() {
    auto e = parse_entry("bench press - 10 reps, 3 sets");
    CHECK(e.name == "bench press" && e.get({"rep"}) == 10 && e.get({"sets"}) == 3 && !e.get({"kg"}));
    e = parse_entry("Row 62.5kg 3x10");
    CHECK(e.name == "Row" && e.get({"KG"}) == 62.5 && e.get({"x"}) == 3 && e.get({""}) == 10);
    e = parse_entry("25m deep work");
    CHECK(e.name == "deep work" && e.get({"m"}) == 25 && parse_entry("30 mins gaming").name == "gaming" && parse_entry("30 mins gaming").get({"min"}) == 30);
    CHECK(parse_entry("rent $1.2k").get({"$"}) == 1200 && parse_entry("$12 netflix").name == "netflix" && parse_entry("flat 28k").get({""}) == 28000);
    CHECK(parse_entry("lunch €4.50").get({"€"}) == 4.5 && parse_entry("walked 10,000 steps").get({"step"}) == 10000);
    CHECK(parse_entry("Dune 4.5/5").get({"/"}) == 4.5 && parse_entry("Dune 4.5/5").get({""}) == 5 && parse_entry("ran 24:30").get({":"}) == 1470);
    e = parse_entry("dentist 2027-01-05");
    CHECK(e.name == "dentist" && e.numbers.empty() && days_between("2026-12-26", e.date) == 10);
    CHECK(days_between("2028-02-28", "2028-03-01") == 2 && days_between("2026-12-26", "2026-12-25") == -1 && !days_between("2026-12-26", ""));
    CHECK(parse_entry("").numbers.empty() && parse_entry("- , : -- $ .").numbers.empty() && parse_entry("temp -3C").get({"c"}) == -3);

    auto t = totals({{"food", 28000}, {"tv", 12, "$"}, {"cab", 4500}, {"Cab", 500}});
    CHECK(t.size() == 2 && t[0].sum == 33000 && t[0].parts[1].value == 5000 && t[1].unit == "$" && t[1].sum == 12);
    CHECK(with_unit(12, "$") == "$12" && with_unit(5300, "kg") == "5,300 kg" && format_number(81.2) == "81.2" && format_number(-1234.567) == "-1,234.57");
    CHECK(parse_entry("freelance $180/hr").get({"$/hr"}) == 180 && parse_entry("freelance $180/hr").name == "freelance");
    CHECK(with_unit(14.5, "$") == "$14.50" && with_unit(180, "$/hr") == "$180/hr" && with_unit(-3, "$") == "-$3" && with_unit(-0.05, "$", true) == "-$0.05" && with_unit(12, "$", true) == "$12.00");
}

static void unit_kinds() {
    using namespace molt;
    CHECK(measures("$") == "money" && measures("€") == "money" && measures("Hours") == "time" && measures("kg") == "weight");
    CHECK(measures("$/hr") == "rate" && measures("reps") == "rep" && measures("") == "" && measures("ml") == "volume" && measures("km") == "distance");
}

static void spoken_words() {
    struct { const char *said, *written; } cases[] = {
        {"Uber twenty eight dollars", "Uber $28"}, {"Coffee fourteen dollars fifty", "Coffee $14.50"}, {"tea four dollars and five cents", "tea $4.05"},
        {"parking fourteen fifty dollars", "parking $14.50"}, {"gum ninety cents", "gum $0.90"}, {"rent one thousand two hundred dollars.", "rent $1200"},
        {"Flight Wi Fi nineteen dollars", "Flight Wi-Fi $19"}, {"Deep work twenty-five minutes", "Deep work 25 min"}, {"lunch four fifty", "lunch 4.50"},
        {"tutoring forty five dollars an hour", "tutoring $45/hr"}, {"Client rate, a hundred and twenty dollars an hour.", "Client rate $120/hr"}, {"A hundred and eighty dollars per week", "$180/week"},
        {"squat eighty kilos three by eight", "squat 80kg 3x8"}, {"rows five sets of twelve reps", "rows 5x12"}, {"Rest ninety seconds", "Rest 90 sec"},
        {"meet Sam at three thirty", "meet Sam at 3:30"}, {"since twenty twenty six", "since 2026"}, {"ran two point five miles", "ran 2.5 miles"},
        {"read for half an hour", "read for 30 min"}, {"slept seven and a half hours", "slept 7.5 hours"}, {"battery sixty percent", "battery 60%"},
        {"one of the two people", "one of the two people"}, {"give me a second", "give me a second"}, {"milk, eggs, bread.", "milk, eggs, bread"},
        {"milk, eggs, twenty dollars", "milk, eggs, $20"}, {"tea new line cake", "tea\ncake"}, {"$12 already", "$12 already"}, {"", ""}, {"and a hundred", "and 100"}, {"twenty", "20"},
    };
    for (auto& c : cases) {
        auto got = spoken::written(c.said);
        if (got != c.written) std::printf("    \"%s\" became \"%s\"\n", c.said, got.c_str());
        CHECK(got == c.written);
    }
}

static void steps_and_elapsed() {
    Rig rig;
    CHECK(rig.supervisor.start(brain(
        "ui.timer(\"t\", \"Work\", 60); int n = ui.steps(\"sets\", \"Bench\", 3);\n"
        "ui.stat(\"Earned\", with_unit(ctx.elapsed(\"t\") * n, \"$\", true));"), {}).ok());
    auto shows = [&](std::string kind, std::string value) {
        return rig.eventually([&] { return std::ranges::any_of(rig.tree, [&](auto& n) { return n.kind == kind && n.value == value; }); }, 2000ms);
    };
    CHECK(shows("steps", "0") && shows("stat", "$0.00"));
    rig.supervisor.send_event("sets", "2");
    CHECK(shows("steps", "2"));
    rig.supervisor.set_state("elapsed:t", "7");
    CHECK(shows("stat", "$14.00"));
    rig.supervisor.send_event("sets", "2");  // tapping the last one again takes it back
    CHECK(shows("steps", "1") && shows("stat", "$7.00"));
}

static void observer() {
    auto reply = [](const std::string& body) { return "LABEL: Counter\n```cpp\n" + brain(body) + "```"; };
    struct Outcome { std::mutex m; std::vector<EvolveResult> results; } out;
    std::atomic<int> calls{0};
    std::string saw_error;

    auto run = [&](Rig& rig, Model model, std::set<std::string> rejected, auto&& act) {
        out.results.clear();
        calls = 0;
        Observer o(rig.supervisor, rig.timeline, [&, model](const Habit& h, std::stop_token s) { ++calls; return model(h, s); },
                   {[&](const EvolveResult& r) { std::lock_guard l(out.m); out.results.push_back(r); }, {}}, {.idle = 50ms, .min_gap = 0ms, .rejected = rejected});
        act(o);
        std::this_thread::sleep_for(900ms);
    };
    {   // typing is one look, and a broken first attempt is repaired once with the compiler's own words
        Rig rig;
        rig.supervisor.start(brain(""), {});
        run(rig, [&](const Habit& h, std::stop_token) {
            if (h.error.empty()) return reply("oops");
            saw_error = h.error;
            return reply("ui.badge(\"fixed\");");
        }, {}, [](Observer& o) { for (int i = 1; i < 10; ++i) { o.notes_changed(std::string(size_t(i), 'x')); std::this_thread::sleep_for(5ms); } });
        CHECK(calls == 2 && saw_error.contains("brain.cpp:"));
        CHECK(out.results.size() == 1 && out.results[0].ok() && rig.timeline.active() == 2);
    }
    {   // two failures: dropped, v1 untouched
        Rig rig;
        rig.supervisor.start(brain(""), {});
        run(rig, [&](const Habit&, std::stop_token) { return reply("oops"); }, {}, [](Observer& o) { o.notes_changed("x"); });
        CHECK(calls == 2 && out.results.size() == 1 && !out.results[0].ok() && rig.timeline.active() == 1);
    }
    {   // a card that draws nothing is not an improvement
        Rig rig;
        rig.supervisor.start(brain("ui.badge(\"x\");"), {});
        run(rig, [&](const Habit&, std::stop_token) { return reply("ui.badge(\"x\"); "); }, {}, [](Observer& o) { o.notes_changed("x"); });
        CHECK(calls == 2 && out.results.size() == 1 && out.results[0].stage == EvolveResult::Stage::unchanged && rig.timeline.active() == 1 && !rig.supervisor.staged());
    }
    {   // something the user undid stays undone
        Rig rig;
        rig.supervisor.start(brain(""), {});
        run(rig, [&](const Habit&, std::stop_token) { return reply("ui.badge(\"x\");"); }, {"Counter"}, [](Observer& o) { o.notes_changed("x"); });
        CHECK(calls == 1 && out.results.empty() && rig.timeline.active() == 1);
    }
}

// A widget that reads the notes when it draws, as the prompt demands: it was written for one line and has to show them all.
static const char* line_count = R"(int n = 0; std::string last;
    for (auto& e : entries(ctx)) if (!e.numbers.empty()) { ++n; last = e.name; }
    if (n) ui.stat("Lines", std::to_string(n), last);)";

static void staging() {
    Rig rig;
    rig.supervisor.start(brain(""), {});
    CHECK(rig.supervisor.commit().stage == EvolveResult::Stage::health);  // nothing staged
    std::this_thread::sleep_for(50ms);  // it renders once more after going live
    int trees = rig.trees;
    auto s = rig.supervisor.stage(brain(line_count), "Lines", 1);
    CHECK(s.stage == EvolveResult::Stage::staged && !s.shows && !s.ok());
    auto about = rig.supervisor.staged();
    CHECK(about && about->label == "Lines" && about->base == 1 && about->compile_ms > 0 && about->diff.contains("+"));
    CHECK(rig.version == 1 && rig.trees == trees && rig.timeline.all().size() == 1);  // nobody noticed

    CHECK(rig.supervisor.commit().stage == EvolveResult::Stage::unchanged && rig.supervisor.staged());
    CHECK(!rig.supervisor.stage(brain("oops"), "Broken", 1).ok() && rig.supervisor.staged()->label == "Lines");
    std::vector<double> swaps;
    for (int i = 0; i < 10; ++i) {  // against what was typed a moment ago, not what it was compiled for
        if (i) CHECK(rig.supervisor.stage(brain(line_count), "Lines", 1).stage == EvolveResult::Stage::staged);
        rig.supervisor.set_notes("tea 2\ncake " + std::to_string(i), "", 0);
        auto r = rig.supervisor.commit();
        CHECK(r.ok() && r.version == rig.version && rig.tree.size() == 1 && rig.tree[0].value == "2" && !rig.supervisor.staged());
        swaps.push_back(r.swap_ms);
        CHECK(rig.supervisor.undo());
    }
    std::ranges::sort(swaps);
    std::printf("    10 commits: median %.1f  max %.1f ms\n", swaps[5], swaps.back());
    CHECK(swaps[5] < 20);

    CHECK(rig.supervisor.evolve(brain("ui.badge(\"two\");"), "Two", 1).ok());
    CHECK(rig.supervisor.stage(brain(line_count), "Lines", 1).stage == EvolveResult::Stage::staged);  // for a version that is gone
    CHECK(!rig.supervisor.commit().ok() && !rig.supervisor.staged() && rig.shows("two"));
}

static void speculation() {
    struct Session {
        Rig rig;
        std::mutex m;
        std::vector<EvolveResult> results;
        std::atomic<int> calls{0}, cancelled{0};
        std::atomic<bool> answered{false};
        std::string notes;
        std::unique_ptr<Observer> observer;

        explicit Session(std::chrono::milliseconds thinking) {
            rig.supervisor.start(brain(""), {});
            observer = std::make_unique<Observer>(rig.supervisor, rig.timeline, [this, thinking](const Habit& h, std::stop_token stop) -> std::string {
                ++calls;
                for (auto until = std::chrono::steady_clock::now() + thinking; std::chrono::steady_clock::now() < until;) {
                    if (stop.stop_requested()) { ++cancelled; throw std::runtime_error("cancelled"); }
                    std::this_thread::sleep_for(2ms);
                }
                answered = true;
                if (h.source.contains("Lines") || !h.notes.contains("tea")) return "NO_OP";
                return "LABEL: Lines\n```cpp\n" + brain(line_count) + "```";
            }, Observer::Callbacks{[this](const EvolveResult& r) { std::lock_guard l(m); results.push_back(r); }, {}}, Observer::Options{});
        }
        void set(std::string text) { notes = std::move(text); rig.supervisor.set_notes(notes, "", 0); observer->notes_changed(notes); }
        void type(std::string_view text) { for (char c : text) { set(notes + c); std::this_thread::sleep_for(40ms); } }
        size_t landed() { std::lock_guard l(m); return results.size(); }
    };
    {   // (a) ready while the typing goes on, unseen; (b) Enter shows it at once, with everything typed since
        Session s(150ms);
        s.type("tea 2\ncake 14\nscone");
        s.type(" 3 with jam");  // no Enter and no pause
        CHECK(s.answered && s.calls >= 1);
        s.type("\n");
        CHECK(s.rig.eventually([&] { return s.rig.version == 2; }, 200ms));
        CHECK(s.landed() <= 1);
    }
    {   // the same with the moments pinned down
        Session s(300ms);
        s.type("tea 2\n");
        s.type("a long second line of 7");
        CHECK(s.rig.supervisor.staged() && s.rig.version == 1 && s.rig.tree.empty() && s.landed() == 0);
        auto enter = std::chrono::steady_clock::now();
        s.set(s.notes + "\n");
        CHECK(s.rig.eventually([&] { return s.rig.version == 2 && s.rig.shows("Lines"); }));
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - enter).count();
        CHECK(s.rig.tree[0].value == "2" && s.rig.tree[0].list.starts_with("a long second line"));
        std::this_thread::sleep_for(50ms);
        CHECK(s.landed() == 1 && s.results[0].ok() && s.results[0].swap_ms < 20);
        std::printf("    Enter to on screen: %.1f ms, of which commit %.1f ms\n", ms, s.landed() ? s.results[0].swap_ms : 0.0);
        CHECK(ms < 40);
        int calls = s.calls;
        s.type("cake 4\npie 5\nflan 6\n");  // more of what the card already handles
        CHECK(s.calls == calls);
    }
    {   // a pause does it too, but not before 250 ms
        Session s(300ms);
        s.type("tea 2\nand cake for 9");
        CHECK(s.rig.supervisor.staged() && s.rig.version == 1);
        auto last = std::chrono::steady_clock::now();
        s.set(s.notes + "0");
        CHECK(s.rig.eventually([&] { return s.rig.version == 2; }));
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - last).count();
        std::printf("    last key to on screen without Enter: %.1f ms\n", ms);
        CHECK(ms >= 245 && ms < 300 && s.calls == 1);
    }
    {   // (c) the staged card is for lines that are gone: it is dropped, and nothing flashes
        Session s(300ms);
        s.type("tea 2\nand cake for 9");
        CHECK(s.rig.supervisor.staged());
        s.set("");
        s.type("dear diary");
        std::this_thread::sleep_for(500ms);
        CHECK(!s.rig.supervisor.staged() && s.rig.version == 1 && s.rig.timeline.all().size() == 1 && s.landed() == 0);
        CHECK(s.rig.tree.empty());
    }
    {   // half a line was enough to ask, but the whole one says more: ask again rather than show the poorer card
        Session s(200ms);
        s.type("tea for 2p and the");
        CHECK(s.rig.supervisor.staged() && s.calls == 1);
        s.type("n 9kg");
        s.set(s.notes + "\n");
        CHECK(!s.rig.eventually([&] { return s.rig.version == 2; }, 100ms));
        CHECK(s.rig.eventually([&] { return s.rig.version == 2; }, 600ms) && s.calls == 2);
    }
    {   // the same while the model is still thinking: the request is cancelled, and more lines alone don't cancel one
        Session s(1500ms);
        s.type("tea 2\ncake 3\n");
        CHECK(s.calls == 1 && s.cancelled == 0);
        s.set("dear diary, no numbers today\n");
        std::this_thread::sleep_for(600ms);
        CHECK(s.cancelled == 1 && s.calls == 2);
        std::this_thread::sleep_for(1500ms);
        CHECK(s.rig.version == 1 && s.landed() == 0 && !s.rig.supervisor.staged());
    }
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    struct { const char* name; void (*run)(); } tests[] = {
        {"json_round_trip", json_round_trip}, {"diff", diff}, {"reply_format", reply_format}, {"source_check", source_check},
        {"compile_seed", compile_seed}, {"compile_errors", compile_errors}, {"hot_swap", hot_swap},
        {"compile_failure_keeps_v1", compile_failure_keeps_v1}, {"unhealthy_never_goes_live", unhealthy_never_goes_live},
        {"late_failure_rolls_back", late_failure_rolls_back}, {"sandbox", sandbox}, {"compiler_confinement", compiler_confinement},
        {"entry_parsing", entry_parsing}, {"unit_kinds", unit_kinds}, {"spoken_words", spoken_words}, {"steps_and_elapsed", steps_and_elapsed}, {"timeline_scrub_and_undo", timeline_scrub_and_undo}, {"observer", observer},
        {"staging", staging}, {"speculation", speculation},
    };
    int broken = 0;
    for (auto& t : tests) {
        if (argc > 1 && !std::string_view(t.name).contains(argv[1])) continue;
        std::printf("%s\n", t.name);
        int before = failures;
        try { t.run(); } catch (const std::exception& e) { ++failures; std::printf("    FAILED: %s\n", e.what()); }
        broken += failures != before;
    }
    std::error_code ignored;
    fs::remove_all(Rig::root(), ignored);
    std::printf(broken ? "\n%d test(s) FAILED\n" : "\nall passed\n", broken);
    return broken != 0;
}
