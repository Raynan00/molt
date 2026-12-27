#include "process.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace molt {

std::wstring widen(std::string_view s) {
    std::wstring out(size_t(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), int(out.size()));
    return out;
}
std::string narrow(std::wstring_view s) {
    std::string out(size_t(WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), int(out.size()), nullptr, nullptr);
    return out;
}
std::string environment(const wchar_t* name) {
    std::wstring value(GetEnvironmentVariableW(name, nullptr, 0), L'\0');
    if (value.empty()) return "";
    value.resize(GetEnvironmentVariableW(name, value.data(), DWORD(value.size())));
    return narrow(value);
}

struct PipeProcess::State {
    HANDLE process = nullptr, job = nullptr, in = nullptr, out = nullptr;
    std::function<void(std::string_view)> on_data;
    std::function<void(unsigned)> on_exit;
    std::recursive_mutex callback;  // held during callbacks; recursive so a callback may destroy us
    bool open = true;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::string> queue;
    bool closing = false;

    ~State() {
        for (HANDLE h : {process, job, in, out}) if (h) CloseHandle(h);
    }
};

PipeProcess::PipeProcess(std::wstring command, Options options, std::function<void(std::string_view)> on_data,
                         std::function<void(unsigned)> on_exit)
    : state_(std::make_shared<State>()) {
    State& s = *state_;
    s.on_data = std::move(on_data);
    s.on_exit = std::move(on_exit);

    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE child_in = nullptr, child_out = nullptr;
    CreatePipe(&child_in, &s.in, &inherit, 1 << 16);
    CreatePipe(&s.out, &child_out, &inherit, 1 << 16);
    HANDLE null = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

    s.job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (options.confined) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.BasicLimitInformation.ActiveProcessLimit = 1;
        limits.ProcessMemoryLimit = 512u << 20;
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui{JOB_OBJECT_UILIMIT_ALL};
        SetInformationJobObject(s.job, JobObjectBasicUIRestrictions, &ui, sizeof ui);
    }
    SetInformationJobObject(s.job, JobObjectExtendedLimitInformation, &limits, sizeof limits);

    // Hand over exactly these three handles, so pipes don't leak into processes started at the same time.
    HANDLE handed[] = {child_in, child_out, null};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> storage(size);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = child_in;
    startup.StartupInfo.hStdOutput = options.read_stderr ? null : child_out;
    startup.StartupInfo.hStdError = options.read_stderr ? child_out : null;
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handed, sizeof handed, nullptr, nullptr);

    PROCESS_INFORMATION info{};
    BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                  EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                                  &startup.StartupInfo, &info);
    DWORD error = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    for (HANDLE h : handed) CloseHandle(h);
    if (!started) throw std::runtime_error("could not start " + narrow(command) + " (error " + std::to_string(error) + ")");
    s.process = info.hProcess;
    AssignProcessToJobObject(s.job, info.hProcess);
    ResumeThread(info.hThread);
    CloseHandle(info.hThread);

    std::thread([state = state_] {
        std::vector<char> buffer(1 << 16);
        DWORD n = 0;
        while (ReadFile(state->out, buffer.data(), DWORD(buffer.size()), &n, nullptr) && n) {
            std::lock_guard lock(state->callback);
            if (!state->open) return;
            state->on_data({buffer.data(), n});
        }
        WaitForSingleObject(state->process, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(state->process, &code);
        std::lock_guard lock(state->callback);
        if (state->open) state->on_exit(code);
    }).detach();

    std::thread([state = state_] {
        for (;;) {
            std::unique_lock lock(state->mutex);
            state->wake.wait(lock, [&] { return state->closing || !state->queue.empty(); });
            if (state->closing) return;
            std::string bytes = std::move(state->queue.front());
            state->queue.pop_front();
            lock.unlock();
            for (size_t at = 0; at < bytes.size();) {
                DWORD n = 0;
                if (!WriteFile(state->in, bytes.data() + at, DWORD(bytes.size() - at), &n, nullptr)) return;
                at += n;
            }
        }
    }).detach();
}

PipeProcess::~PipeProcess() {
    TerminateJobObject(state_->job, 1);
    {
        std::lock_guard lock(state_->mutex);
        state_->closing = true;
    }
    state_->wake.notify_all();
    std::lock_guard lock(state_->callback);
    state_->open = false;
}

void PipeProcess::write(std::string bytes) {
    {
        std::lock_guard lock(state_->mutex);
        state_->queue.push_back(std::move(bytes));
    }
    state_->wake.notify_one();
}

}  // namespace molt
