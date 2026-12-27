// Compiles brains with FTLC and starts them. Knows where they live (WSL2 or native Windows); nothing else does.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace molt {

struct Diagnostic {
    std::string severity, message, help;
    int line = 0, column = 0;
};

struct CompileResult {
    bool ok = false;
    double ms = 0;        // FTLC process start to exit, measured next to the compiler
    std::string binary;   // where the executable is, in the toolchain's own filesystem
    std::vector<Diagnostic> diagnostics;
    std::string raw;      // whatever the compiler printed that wasn't a JSON diagnostic

    std::string errors() const;  // "brain.cpp:12:5: error: ..." one per line, for people and models
};

// Parses `--diagnostics-format=json` output into result.diagnostics and result.raw.
void parse_diagnostics(std::string_view text, CompileResult& result);

// Refuses source that reads other files at compile time (any directive but <std> and SDK includes).
// Returns "" if fine, else a compiler-style error the model can act on.
std::string check_source(std::string_view source);

class BrainProcess {
public:
    virtual ~BrainProcess() = default;  // kills it
    virtual void send(std::string bytes) = 0;
};

class Toolchain {
public:
    using OnData = std::function<void(std::string_view)>;
    using OnExit = std::function<void(std::string reason)>;  // empty: the toolchain went away, not the brain's fault

    virtual ~Toolchain() = default;

    CompileResult compile(const std::string& source);  // blocks; safe from any thread
    CompileResult compile_unchecked(const std::string& source) { return run_compiler(source); }  // skips check_source(); for tests
    // Callbacks run on a toolchain thread and may arrive before spawn() returns. Once the BrainProcess is
    // destroyed none is running or will run, so don't destroy it while holding a lock a callback takes.
    virtual std::unique_ptr<BrainProcess> spawn(const std::string& binary, OnData on_data, OnExit on_exit) = 0;
    virtual std::string describe() const = 0;
    virtual bool sandboxed() const = 0;

    // WSL2 if it has FTLC, else a native ftlc.exe on PATH. MOLT_TOOLCHAIN=wsl|native forces one.
    // Throws std::runtime_error with an actionable message if neither works.
    static std::unique_ptr<Toolchain> detect();

protected:
    virtual CompileResult run_compiler(const std::string& source) = 0;
};

}  // namespace molt
