#include "molt/compiler.hpp"

#include "embedded.hpp"
#include "process.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace molt {
namespace {

std::string hash(std::string_view text) {  // FNV-1a; names cache files, nothing more
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : text) h = (h ^ c) * 1099511628211ull;
    char out[17];
    std::snprintf(out, sizeof out, "%016llx", (unsigned long long)h);
    return out;
}

// ---- WSL2 ----------------------------------------------------------------------------------------------
// One wsl.exe running molt-agent (src/agent.cpp), which does all the work on the Linux side.

class WslToolchain final : public Toolchain {
public:
    WslToolchain() { connect(); }

    std::string describe() const override { return "FTLC in WSL2"; }
    bool sandboxed() const override { return true; }

    std::unique_ptr<BrainProcess> spawn(const std::string& binary, OnData on_data, OnExit on_exit) override {
        auto link = connect();
        auto route = std::make_shared<Route>();
        route->on_data = std::move(on_data);
        route->on_exit = std::move(on_exit);
        int channel = next_channel_++;
        if (link->add(channel, route)) link->send("spawn", channel, binary);
        else route->finish("");
        return std::make_unique<Brain>(link, channel, route);
    }

protected:
    CompileResult run_compiler(const std::string& source) override {
        CompileResult result;
        std::shared_ptr<Link> link;
        try { link = connect(); } catch (const std::exception& e) { result.raw = e.what(); return result; }

        std::string directory = link->home + "/brains/" + hash(sdk_directory(*link) + source);
        std::string file = directory + "/brain.cpp";
        int channel = next_channel_++;
        auto route = std::make_shared<Route>();
        std::promise<std::string> promise;
        auto future = promise.get_future();
        std::string output;
        route->on_data = [&](std::string_view data) { output += data; };
        route->on_exit = [&](std::string) { promise.set_value(std::move(output)); };
        if (!link->add(channel, route)) { result.raw = "lost the connection to WSL\n"; return result; }
        link->send("put", 0, file + '\0' + source);
        std::string args;
        for (auto& a : {directory + "/brain", link->ftlc, std::string("-O3"), std::string("-std=c++23"),
                        std::string("--diagnostics-format=json"), std::string("-I"), sdk_directory(*link), file})
            (args += a) += '\0';
        link->send("compile", channel, args);

        // A hung compiler must not hang us. Killing the channel makes the agent report it.
        if (future.wait_for(std::chrono::seconds(20)) == std::future_status::timeout) link->send("kill", channel, "");
        std::string reply = future.get();
        { std::lock_guard wait(route->mutex); }  // the callback that woke us still refers to our locals

        int code = -1;
        long long us = 0;
        if (std::sscanf(reply.c_str(), "%d %lld", &code, &us) != 2) { result.raw = "lost the connection to WSL\n"; return result; }
        parse_diagnostics(std::string_view(reply).substr(reply.find('\n') + 1), result);
        result.ok = code == 0;
        result.ms = double(us) / 1000;
        result.binary = directory + "/brain";
        if (!result.ok && result.errors().empty()) result.raw = "ftlc failed with exit code " + std::to_string(code) + "\n";
        return result;
    }

private:
    // Where one channel's messages go.
    struct Route {
        std::recursive_mutex mutex;  // held during callbacks
        bool open = true;
        OnData on_data;
        OnExit on_exit;
        void data(std::string_view bytes) {
            std::lock_guard lock(mutex);
            if (open) on_data(bytes);
        }
        void finish(std::string reason) {
            std::lock_guard lock(mutex);
            if (std::exchange(open, false)) on_exit(std::move(reason));
        }
    };

    struct Link {
        std::string home, ftlc;           // on the Linux side
        std::promise<std::string> ready;  // "" once the agent is up, else what went wrong
        std::string input;                // reader thread only
        bool greeted = false;             // reader thread only

        std::mutex mutex;
        std::map<int, std::shared_ptr<Route>> routes;
        bool dead = false;

        std::unique_ptr<PipeProcess> process;  // last, so it stops before anything its callbacks touch goes

        void send(const char* verb, int channel, std::string_view payload) {
            process->write(std::string(verb) + ' ' + std::to_string(channel) + ' ' + std::to_string(payload.size()) + '\n' +
                           std::string(payload));
        }
        bool add(int channel, std::shared_ptr<Route> route) {
            std::lock_guard lock(mutex);
            if (dead) return false;
            routes[channel] = std::move(route);
            return true;
        }
        std::shared_ptr<Route> route(int channel, bool take) {
            std::lock_guard lock(mutex);
            auto it = routes.find(channel);
            if (it == routes.end()) return nullptr;
            auto found = it->second;
            if (take) routes.erase(it);
            return found;
        }
        void greet(std::string problem) {
            if (!std::exchange(greeted, true)) ready.set_value(std::move(problem));
        }
        void receive(std::string_view bytes) {
            input += bytes;
            size_t at = 0;
            for (;;) {
                size_t eol = input.find('\n', at);
                if (eol == input.npos) break;
                char verb[16] = "";
                int channel = 0;
                size_t size = 0;
                if (std::sscanf(input.c_str() + at, "%15s %d %zu", verb, &channel, &size) != 3) { at = eol + 1; continue; }
                if (input.size() - eol - 1 < size) break;
                handle(verb, channel, std::string_view(input).substr(eol + 1, size));
                at = eol + 1 + size;
            }
            input.erase(0, at);
        }
        void handle(std::string_view verb, int channel, std::string_view payload) {
            if (verb == "ready") {
                size_t nul = payload.find('\0');
                home = payload.substr(0, nul);
                ftlc = payload.substr(nul + 1);
                greet("");
            } else if (verb == "fatal") {
                greet(std::string(payload));
            } else if (verb == "data") {
                if (auto r = route(channel, false)) r->data(payload);
            } else if (verb == "compiled") {
                if (auto r = route(channel, true)) { r->data(payload); r->finish(""); }
            } else if (verb == "exit") {
                if (auto r = route(channel, true)) {
                    int status = std::atoi(std::string(payload).c_str()), signal = status & 127;
                    r->finish(signal == 31 ? "was stopped by the sandbox"
                              : signal     ? "crashed (signal " + std::to_string(signal) + ")"
                                           : "exited (code " + std::to_string(status >> 8 & 255) + ")");
                }
            }
        }
        void lost() {
            greet("WSL closed the connection. Does `wsl -e true` work?");
            std::map<int, std::shared_ptr<Route>> orphans;
            {
                std::lock_guard lock(mutex);
                dead = true;
                orphans.swap(routes);
            }
            for (auto& [channel, r] : orphans) r->finish("");
        }
    };

    struct Brain final : BrainProcess {
        std::shared_ptr<Link> link;
        int channel;
        std::shared_ptr<Route> route;
        Brain(std::shared_ptr<Link> l, int c, std::shared_ptr<Route> r) : link(std::move(l)), channel(c), route(std::move(r)) {}
        ~Brain() override {
            link->route(channel, true);
            link->send("kill", channel, "");
            std::lock_guard lock(route->mutex);
            route->open = false;
        }
        void send(std::string bytes) override { link->send("send", channel, bytes); }
    };

    static std::string sdk_directory(const Link& link) { return link.home + "/sdk-" + hash(embedded::sdk()); }

    // The live link, or a new one if WSL was shut down. The first ever run also compiles the agent.
    std::shared_ptr<Link> connect() {
        std::lock_guard lock(connecting_);
        if (link_) {
            std::lock_guard inner(link_->mutex);
            if (!link_->dead) return link_;
        }
        auto link = std::make_shared<Link>();
        auto ready = link->ready.get_future();
        std::string distro = environment(L"MOLT_WSL_DISTRO");
        std::wstring command = L"wsl.exe " + (distro.empty() ? L"" : L"-d \"" + widen(distro) + L"\" ") + L"-e bash";
        std::weak_ptr<Link> weak = link;
        link->process = std::make_unique<PipeProcess>(
            command, PipeProcess::Options{},
            [weak](std::string_view data) { if (auto l = weak.lock()) l->receive(data); },
            [weak](unsigned) { if (auto l = weak.lock()) l->lost(); });

        // bash reads a piped script a byte at a time, so after `exec` the agent gets the rest of stdin.
        link->process->write(
            "home=\"${XDG_CACHE_HOME:-$HOME/.cache}/molt\"; mkdir -p \"$home\"\n"
            "fatal() { printf 'fatal 0 %d\\n%s' \"${#1}\" \"$1\"; exit 1; }\n"
            "ftlc=$(command -v ftlc || echo \"$HOME/.ftlc/bin/ftlc\")\n"
            "[ -x \"$ftlc\" ] || fatal 'FTLC is not installed in WSL. Run: wsl -e bash -c \"curl -fsSL https://ftlc.sh | bash\"'\n"
            "agent=\"$home/agent-" + hash(embedded::agent()) + "\"\n"
            "if [ ! -x \"$agent\" ]; then\ncat > \"$agent.$$.cpp\" <<'MOLT_END_OF_AGENT'\n" + std::string(embedded::agent()) +
            "\nMOLT_END_OF_AGENT\n"
            "\"$ftlc\" -O3 -o \"$agent.$$\" \"$agent.$$.cpp\" </dev/null >/dev/null 2>&1 || fatal 'FTLC could not compile the molt agent.'\n"
            "mv -f \"$agent.$$\" \"$agent\"; rm -f \"$agent.$$.cpp\"\nfi\n"
            "exec \"$agent\" \"$home\" \"$ftlc\"\n");
        if (ready.wait_for(std::chrono::seconds(60)) == std::future_status::timeout)
            throw std::runtime_error("WSL did not start within 60 seconds.");
        if (std::string problem = ready.get(); !problem.empty()) throw std::runtime_error(problem);
        link->send("put", 0, sdk_directory(*link) + "/molt/sdk.hpp" + '\0' + std::string(embedded::sdk()));
        return link_ = link;
    }

    std::mutex connecting_;
    std::shared_ptr<Link> link_;
    std::atomic<int> next_channel_{1};
};

// ---- Native ftlc.exe -----------------------------------------------------------------------------------
// FTLC's Windows target is experimental. Brains run in a job object (no child processes, capped memory) but
// with the user's own file and network access, so sandboxed() is false.

class NativeToolchain final : public Toolchain {
public:
    explicit NativeToolchain(std::wstring ftlc) : ftlc_(std::move(ftlc)) {
        cache_ = std::filesystem::path(widen(environment(L"LOCALAPPDATA"))) / "molt" / "native";
        sdk_ = cache_ / ("sdk-" + hash(embedded::sdk()));
        std::filesystem::create_directories(sdk_ / "molt");
        std::ofstream(sdk_ / "molt" / "sdk.hpp", std::ios::binary) << embedded::sdk();
    }
    std::string describe() const override { return "native FTLC"; }
    bool sandboxed() const override { return false; }

    std::unique_ptr<BrainProcess> spawn(const std::string& binary, OnData on_data, OnExit on_exit) override {
        struct Brain final : BrainProcess {
            std::unique_ptr<PipeProcess> process;
            void send(std::string bytes) override { process->write(std::move(bytes)); }
        };
        auto brain = std::make_unique<Brain>();
        brain->process = std::make_unique<PipeProcess>(
            L'"' + widen(binary) + L'"', PipeProcess::Options{.confined = true}, std::move(on_data),
            [on_exit = std::move(on_exit)](unsigned code) {
                char text[48];
                std::snprintf(text, sizeof text, code >= 0xC0000000 ? "crashed (0x%08X)" : "exited (code %u)", code);
                on_exit(text);
            });
        return brain;
    }

protected:
    CompileResult run_compiler(const std::string& source) override {
        CompileResult result;
        // A fresh name every time: Windows won't replace an executable that is running.
        auto directory = cache_ / "brains" / (hash(source) + "-" + std::to_string(GetTickCount64()));
        std::filesystem::create_directories(directory);
        std::ofstream(directory / "brain.cpp", std::ios::binary) << source;
        auto binary = directory / "brain.exe";
        std::wstring command = L'"' + ftlc_ + L"\" -O3 -std=c++23 --diagnostics-format=json -I \"" + sdk_.wstring() +
                               L"\" -o \"" + binary.wstring() + L"\" \"" + (directory / "brain.cpp").wstring() + L'"';
        std::string output;
        std::promise<unsigned> exited;
        auto future = exited.get_future();
        auto started = std::chrono::steady_clock::now();
        try {
            PipeProcess process(command, {.read_stderr = true}, [&](std::string_view data) { output += data; },
                                [&](unsigned code) { exited.set_value(code); });
            if (future.wait_for(std::chrono::seconds(20)) == std::future_status::timeout) { result.raw = "ftlc timed out\n"; return result; }
        } catch (const std::exception& e) { result.raw = e.what(); return result; }
        result.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        unsigned code = future.get();
        parse_diagnostics(output, result);
        result.ok = code == 0;
        result.binary = narrow(binary.wstring());
        if (!result.ok && result.errors().empty()) result.raw = "ftlc failed with exit code " + std::to_string(code) + "\n";
        return result;
    }

private:
    std::wstring ftlc_;
    std::filesystem::path cache_, sdk_;
};

}  // namespace

std::unique_ptr<Toolchain> Toolchain::detect() {
    std::string wanted = environment(L"MOLT_TOOLCHAIN"), problem;
    if (wanted != "native") {
        try { return std::make_unique<WslToolchain>(); }
        catch (const std::exception& e) { problem = e.what(); }
        if (wanted == "wsl") throw std::runtime_error(problem);
    }
    wchar_t path[MAX_PATH * 4];
    if (SearchPathW(nullptr, L"ftlc.exe", nullptr, DWORD(std::size(path)), path, nullptr)) return std::make_unique<NativeToolchain>(path);
    throw std::runtime_error(problem.empty() ? "ftlc.exe is not on PATH." : problem);
}

}  // namespace molt
