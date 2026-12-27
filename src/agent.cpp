// molt-agent: runs inside WSL, compiled by FTLC on first launch. One long-lived process that compiles
// brains, runs them sandboxed, and relays their pipes, so nothing pays the ~100 ms wsl.exe start-up twice.
//
// Every message, both ways: "<verb> <channel> <bytes>\n" then the payload.
//   in:  put <n>      "path\0contents"            out: ready 0      "<cache dir>\0<ftlc path>"
//        compile <n>  "output\0arg\0arg..."             compiled <n>  "<exit code> <microseconds>\n" stderr
//        spawn <n>    "path"                           data <n>      bytes from the brain
//        send <n>     bytes for the brain              exit <n>      "<wait status>"
//        kill <n>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// The slice of the kernel's seccomp ABI we use; FTLC doesn't ship <linux/filter.h>.
struct BpfInsn { uint16_t code; uint8_t jump_true, jump_false; uint32_t k; };
struct BpfProgram { unsigned short count; BpfInsn* insns; };
constexpr uint16_t kLoadWord = 0x20, kJumpEqual = 0x15, kReturn = 0x06;
constexpr uint32_t kOffsetNr = 0, kOffsetArch = 4;  // in struct seccomp_data
constexpr uint32_t kArchX86_64 = 0xC000003E;
constexpr uint32_t kKill = 0x80000000, kAllow = 0x7FFF0000, kErrno = 0x00050000;
constexpr int kSetSeccomp = 22, kSeccompFilter = 2;

// x86-64 system calls a brain may make. By number, because FTLC names only some of them.
constexpr int kAllowedCalls[] = {
    0 /*read*/, 1 /*write*/, 3 /*close*/, 5 /*fstat*/, 8 /*lseek*/, 9 /*mmap*/, 10 /*mprotect*/, 11 /*munmap*/,
    12 /*brk*/, 13 /*rt_sigaction*/, 14 /*rt_sigprocmask*/, 15 /*rt_sigreturn*/, 19 /*readv*/, 20 /*writev*/,
    24 /*sched_yield*/, 25 /*mremap*/, 28 /*madvise*/, 39 /*getpid*/, 59 /*execve*/, 60 /*exit*/, 96 /*gettimeofday*/,
    131 /*sigaltstack*/, 158 /*arch_prctl*/, 186 /*gettid*/, 201 /*time*/, 202 /*futex*/, 204 /*sched_getaffinity*/,
    218 /*set_tid_address*/, 228 /*clock_gettime*/, 231 /*exit_group*/, 273 /*set_robust_list*/, 318 /*getrandom*/,
    334 /*rseq*/,
};
constexpr int kIoctl = 16;

struct Child {
    pid_t pid = -1;
    int in = -1, out = -1;      // our ends of its stdin and its stdout (stderr for a compile)
    bool compile = false;
    long long started_us = 0;
    std::string pending;        // bytes not yet accepted by its stdin
    std::string output;         // a compile's stderr
    std::string target;         // a compile's final path, renamed into place so a running copy is never touched
};

std::map<int, Child> children;

long long now_us() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1'000'000LL + t.tv_nsec / 1000;
}

void write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        ssize_t n = write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) _exit(0);  // the host is gone
        data.remove_prefix(size_t(n));
    }
}

void reply(const char* verb, int channel, std::string_view payload = {}) {
    write_all(1, std::string(verb) + ' ' + std::to_string(channel) + ' ' + std::to_string(payload.size()) + '\n' +
                     std::string(payload));
}

// A brain may compute, allocate, and use the pipes it was given. It can't open files, reach the network,
// start processes or signal anything: every other system call kills it. execve stays allowed because the
// filter is installed just before exec; whatever it starts runs under this same filter.
bool sandbox() {
    std::vector<BpfInsn> f;
    f.push_back({kLoadWord, 0, 0, kOffsetArch});
    f.push_back({kJumpEqual, 1, 0, kArchX86_64});
    f.push_back({kReturn, 0, 0, kKill});
    f.push_back({kLoadWord, 0, 0, kOffsetNr});
    for (int nr : kAllowedCalls) {
        f.push_back({kJumpEqual, 0, 1, uint32_t(nr)});
        f.push_back({kReturn, 0, 0, kAllow});
    }
    // ioctl is only ever "is this a terminal?" here; refuse it without killing.
    f.push_back({kJumpEqual, 0, 1, uint32_t(kIoctl)});
    f.push_back({kReturn, 0, 0, kErrno | ENOTTY});
    f.push_back({kReturn, 0, 0, kKill});
    BpfProgram program{(unsigned short)f.size(), f.data()};
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && prctl(kSetSeccomp, kSeccompFilter, &program) == 0;
}

// The compiler reads model-written source, so the kernel holds it to the files a compile needs: itself, the SDK
// and the brain's own directory. Whatever gets past check_source() still can't pull in anything else.
// Landlock's ABI by number, like seccomp's above.
namespace landlock {
constexpr long kCreate = 444, kAddRule = 445, kRestrict = 446;
constexpr uint64_t kExecute = 1, kWriteFile = 2, kReadFile = 4, kReadDir = 8, kRemoveFile = 32, kMakeFile = 256;
constexpr uint64_t kEverything = (1 << 13) - 1, kTruncate = 1 << 14;  // truncate needs version 3
constexpr uint64_t kBindAndConnect = 3;                               // TCP; needs version 4
struct Ruleset { uint64_t files, network; };
struct __attribute__((packed)) Rule { uint64_t allowed; int32_t parent; };
}  // namespace landlock

bool confine_compiler(const std::string& compiler, const std::string& sdk, const std::string& directory) {
    using namespace landlock;
    long version = syscall(kCreate, nullptr, 0L, 1L);
    if (version < 1) return false;
    uint64_t truncate = version >= 3 ? kTruncate : 0;
    Ruleset ruleset{kEverything | truncate, kBindAndConnect};
    int rules = int(syscall(kCreate, &ruleset, version >= 4 ? sizeof ruleset : sizeof ruleset.files, 0L));
    if (rules < 0) return false;
    auto allow = [&](const std::string& path, uint64_t access) {
        int fd = open(path.c_str(), O_PATH | O_CLOEXEC);
        if (fd < 0) return false;
        Rule rule{access, fd};
        bool ok = syscall(kAddRule, long(rules), 1L, &rule, 0L) == 0;
        close(fd);
        return ok;
    };
    return allow(compiler, kExecute | kReadFile) && allow(sdk, kReadFile | kReadDir) &&
           allow(directory, kReadFile | kReadDir | kWriteFile | kMakeFile | kRemoveFile | truncate) &&
           prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && syscall(kRestrict, long(rules), 0L) == 0;
}

void limit(int what, rlim_t value) {
    rlimit r{value, value};
    setrlimit(what, &r);
}

void start(int channel, std::vector<std::string> args, bool compile) {
    std::string target;
    if (compile) {
        target = args[0];
        args.erase(args.begin());
        args.insert(args.end(), {"-o", target + ".tmp"});
    }
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) _exit(1);
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    Child child;
    child.compile = compile;
    child.target = target;
    child.started_us = now_us();
    child.pid = fork();
    if (child.pid == 0) {
        setpgid(0, 0);  // so that a kill takes anything it started too
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        signal(SIGPIPE, SIG_DFL);
        int null = open("/dev/null", O_RDWR);
        dup2(compile ? null : in[0], 0);
        dup2(compile ? null : out[1], 1);
        dup2(compile ? out[1] : null, 2);
        limit(RLIMIT_CORE, 0);
        char* env[] = {nullptr};
        if (compile) {
            limit(RLIMIT_AS, rlim_t(4) << 30);
            std::string sdk;
            for (size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == "-I") sdk = args[i + 1];
            if (confine_compiler(args[0], sdk, target.substr(0, target.rfind('/')))) execve(argv[0], argv.data(), env);
            else write_all(2, "molt could not confine the compiler. It needs a WSL kernel with Landlock: run `wsl --update`.\n");
        } else {
            limit(RLIMIT_AS, 512u << 20);
            if (sandbox()) execve(argv[0], argv.data(), env);
        }
        _exit(127);
    }
    setpgid(child.pid, child.pid);  // here too, in case a kill comes before the child has run
    close(in[0]);
    close(out[1]);
    child.out = out[0];
    if (compile) close(in[1]);
    else {
        child.in = in[1];
        fcntl(child.in, F_SETFL, O_NONBLOCK);
    }
    children[channel] = child;
}

void flush(Child& c) {
    while (c.in >= 0 && !c.pending.empty()) {
        ssize_t n = write(c.in, c.pending.data(), c.pending.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n <= 0) { c.pending.clear(); return; }  // it died; its exit is reported when its stdout closes
        c.pending.erase(0, size_t(n));
    }
}

void finish(int channel) {
    Child c = children[channel];
    children.erase(channel);
    int status = 0;
    if (!c.compile) kill(-c.pid, SIGKILL);  // it closed stdout, so it is no use even if still running
    while (waitpid(c.pid, &status, 0) < 0 && errno == EINTR) {}
    long long us = now_us() - c.started_us;
    close(c.out);
    if (c.in >= 0) close(c.in);
    if (c.compile) {
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (code == 0 && rename((c.target + ".tmp").c_str(), c.target.c_str())) code = 126;
        reply("compiled", channel, std::to_string(code) + ' ' + std::to_string(us) + '\n' + c.output);
    } else {
        reply("exit", channel, std::to_string(status));
    }
}

void put(std::string_view payload) {
    size_t nul = payload.find('\0');
    if (nul == payload.npos) return;
    std::string path(payload.substr(0, nul));
    for (size_t i = path.find('/', 1); i != path.npos; i = path.find('/', i + 1)) mkdir(path.substr(0, i).c_str(), 0700);
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;  // the compile that needs it will say so
    write_all(fd, payload.substr(nul + 1));
    close(fd);
}

void handle(const std::string& verb, int channel, std::string_view payload) {
    if (verb == "put") return put(payload);
    if (verb == "spawn") return start(channel, {std::string(payload)}, false);
    if (verb == "compile") {
        std::vector<std::string> args;
        while (!payload.empty()) {
            size_t nul = payload.find('\0');
            args.emplace_back(payload.substr(0, nul));
            payload.remove_prefix(nul == payload.npos ? payload.size() : nul + 1);
        }
        if (args.size() > 1) start(channel, args, true);
        return;
    }
    auto it = children.find(channel);
    if (it == children.end()) return;
    if (verb == "send") {
        it->second.pending += payload;
        flush(it->second);
    } else if (verb == "kill") {
        kill(-it->second.pid, SIGKILL);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    signal(SIGPIPE, SIG_IGN);
    reply("ready", 0, std::string(argv[1]) + '\0' + argv[2]);
    std::string input;
    std::vector<char> buffer(1 << 16);
    for (;;) {
        std::vector<pollfd> fds{{0, POLLIN, 0}};
        std::vector<int> channels{-1};
        for (auto& [channel, c] : children) {
            fds.push_back({c.out, POLLIN, 0});
            channels.push_back(channel);
            if (!c.pending.empty()) {
                fds.push_back({c.in, POLLOUT, 0});
                channels.push_back(channel);
            }
        }
        if (poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        for (size_t i = 1; i < fds.size(); ++i) {
            auto it = children.find(channels[i]);
            if (!fds[i].revents || it == children.end()) continue;
            Child& c = it->second;
            if (fds[i].events == POLLOUT) { flush(c); continue; }
            ssize_t n = read(c.out, buffer.data(), buffer.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) finish(channels[i]);
            else if (c.compile) c.output.append(buffer.data(), size_t(n));
            else reply("data", channels[i], {buffer.data(), size_t(n)});
        }
        if (!fds[0].revents) continue;
        ssize_t n = read(0, buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;  // host closed; PDEATHSIG takes the brains with us
        input.append(buffer.data(), size_t(n));
        for (;;) {
            size_t eol = input.find('\n');
            if (eol == input.npos) break;
            char verb[16] = "";
            int channel = 0;
            size_t size = 0;
            if (std::sscanf(input.c_str(), "%15s %d %zu", verb, &channel, &size) != 3) return 2;
            if (input.size() - eol - 1 < size) break;
            handle(verb, channel, std::string_view(input).substr(eol + 1, size));
            input.erase(0, eol + 1 + size);
        }
    }
}
