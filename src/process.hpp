// A Windows child process with piped stdin and stdout, for the WSL agent, ftlc.exe and native brains.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace molt {

class PipeProcess {
public:
    struct Options {
        bool read_stderr = false;  // pipe stderr instead of stdout
        bool confined = false;     // may not start processes, use more than 512 MB, or touch the desktop
    };
    // Callbacks run on this process's reader thread. on_exit is the last one.
    // Throws std::runtime_error if it can't be started.
    PipeProcess(std::wstring command_line, Options options, std::function<void(std::string_view)> on_data,
                std::function<void(unsigned exit_code)> on_exit);
    ~PipeProcess();  // kills it; afterwards no callback is running or will run (unless called from one)
    void write(std::string bytes);  // queued, never blocks

private:
    struct State;
    std::shared_ptr<State> state_;
};

std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view wide);
std::string environment(const wchar_t* name);  // "" if unset

}  // namespace molt
