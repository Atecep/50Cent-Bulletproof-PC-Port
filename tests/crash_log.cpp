#include "core/crash_signal.h"
#include "core/log.h"

#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>

namespace fs = std::filesystem;

static void Check(bool ok, const char* message) {
    if (!ok) { std::cerr << message << '\n'; std::exit(1); }
}

static std::string Read(const fs::path& path) {
    std::ifstream input(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

static bool Has(const std::string& log, const char* text) {
    return log.find(text) != std::string::npos;
}

int main() {
    char scratch[] = "/tmp/bulletproof-crash-log-XXXXXX";
    Check(mkdtemp(scratch) != nullptr, "create temporary log directory");
    const fs::path dir = scratch;
    const auto log = dir / "bulletproof.log";
    const auto previous = dir / "bulletproof.prev.log";
    std::ofstream(log) << "previous session\n";
    fs::create_directory(previous);
    std::ofstream(previous / "keep") << "rotation collision\n";

    pid_t child = fork();
    Check(child >= 0, "fork crash probe");
    if (child == 0) {
        const rlimit limit{0, 0};
        if (setrlimit(RLIMIT_CORE, &limit) != 0) _exit(2);
        logx::Init(dir.string(), "bulletproof");
        crash_signal::log_fd.store(logx::Fd(), std::memory_order_relaxed);
        crash_signal::Install();

        // The worker flushes the log file, then blocks on stderr while still
        // holding the logger mutex. The handler must get past both locks.
        flockfile(stderr);
        alarm(5);
        std::thread writer([] { LOGW("current session"); });
        while (!Has(Read(log), "current session")) usleep(1000);

        const void* fault = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (fault == MAP_FAILED) _exit(3);
        (void)*static_cast<const volatile char*>(fault);
        _exit(1);
    }
    int status = 0;
    Check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV,
          "crash handler preserves fatal signal termination");
    const auto preserved = Read(log);
    Check(preserved.starts_with("previous session\n") &&
              Has(preserved, "current session") && Has(preserved, "FATAL signal ") &&
              Has(preserved, " code=") && Has(preserved, " addr=0x"),
          "failed rotation keeps the old log and appends crash diagnostics");
#if defined(__x86_64__)
    Check(Has(preserved, " ip=0x") && Has(preserved, " sp=0x"),
          "crash output captures the host instruction and stack pointers");
#endif
    Check(Read(previous / "keep") == "rotation collision\n", "failed rotation leaves destination alone");

    fs::remove(previous / "keep");
    fs::remove(previous);
    std::ofstream(previous) << "older session\n";
    logx::Init(dir.string(), "bulletproof");
    LOGW("fresh session");
    Check(Read(previous) == preserved && Has(Read(log), "fresh session"),
          "successful rotation replaces the previous log and starts a new one");
    fs::remove_all(dir);
}
