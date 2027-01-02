#include "platform/crash_handler.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <typeinfo>
#include <ucontext.h>
#include <unistd.h>

#ifdef __linux__
#include <cxxabi.h>
#include <link.h>
#include <pthread.h>
#include <sys/syscall.h>
#endif

#if defined(__linux__) && (defined(__GLIBC__) || defined(__UCLIBC__))
#define SILO_HAVE_BACKTRACE 1
#include <execinfo.h>
#endif

#include "media/redact.hpp"

namespace platform::crash {
namespace {

constexpr std::size_t kRingSize = 64;
constexpr std::size_t kTagLen = 64;
constexpr std::size_t kPathLen = 512;
constexpr std::size_t kHistoryMaxBytes = 128 * 1024;
constexpr std::size_t kErrorLogMaxBytes = 64 * 1024;
constexpr std::size_t kAltStackBytes = 64 * 1024;
constexpr std::int64_t kHeartbeatIntervalMs = 5000;

struct CrumbSlot {
    std::int64_t ms = 0;
    int tid = 0;
    char tag[kTagLen]{};
};

char g_logPathBuf[kPathLen]{};
char g_historyPathBuf[kPathLen]{};
char g_errorLogPathBuf[kPathLen]{};
char g_alivePathBuf[kPathLen]{};
char g_aliveTmpPathBuf[kPathLen]{};
char g_uploadedPathBuf[kPathLen]{};
std::string g_logPathStr;
std::string g_historyPathStr;
std::string g_errorLogPathStr;
std::string g_alivePathStr;
std::string g_uploadedPathStr;

char g_build[96]{};
char g_route[64]{};
char g_focus[64]{};
char g_media[256]{};
std::uintptr_t g_elfBase = 0;
std::int64_t g_startMonoMs = 0;

std::atomic<uint32_t> g_seq{0};
CrumbSlot g_crumbs[kRingSize]{};
std::atomic<bool> g_handling{false};
std::atomic<std::int64_t> g_lastHeartbeatMs{0};
std::mutex g_ioMutex;

#ifdef __linux__
alignas(16) char g_altStackMem[kAltStackBytes];
#endif

std::int64_t monoMsNow() noexcept {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<std::int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

std::int64_t utcEpochNow() noexcept {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return static_cast<std::int64_t>(ts.tv_sec);
}

int currentTid() noexcept {
#ifdef __linux__
    return static_cast<int>(::syscall(SYS_gettid));
#else
    return static_cast<int>(::getpid());
#endif
}

void currentThreadName(char* out, std::size_t cap) noexcept {
    if (!out || cap == 0) return;
    out[0] = '\0';
#ifdef __linux__
    char name[32]{};
    if (::pthread_getname_np(::pthread_self(), name, sizeof(name)) == 0 && name[0] != '\0') {
        std::size_t i = 0;
        while (i + 1 < cap && name[i] != '\0') {
            out[i] = name[i];
            ++i;
        }
        out[i] = '\0';
    }
#endif
}

void copyTrunc(char* dst, std::size_t cap, const char* src) noexcept {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    std::size_t i = 0;
    while (i + 1 < cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

void copyTruncView(char* dst, std::size_t cap, std::string_view src) noexcept {
    if (!dst || cap == 0) return;
    const std::size_t n = src.size() + 1 < cap ? src.size() : (cap - 1);
    for (std::size_t i = 0; i < n; ++i) {
        const char c = src[i];
        dst[i] = (c == '\r' || c == '\n') ? ' ' : c;
    }
    dst[n] = '\0';
}

void writeStr(int fd, const char* s) noexcept {
    if (!s) return;
    std::size_t n = 0;
    while (s[n] != '\0') ++n;
    if (n > 0) {
        const ssize_t ignored = ::write(fd, s, n);
        (void)ignored;
    }
}

void writeHex(int fd, std::uintptr_t val) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    char buf[2 + sizeof(val) * 2 + 1];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = int(sizeof(val) * 2) - 1; i >= 0; --i) {
        buf[2 + (sizeof(val) * 2 - 1 - i)] = kHex[(val >> (i * 4)) & 0xf];
    }
    buf[sizeof(buf) - 1] = '\0';
    writeStr(fd, buf);
}

void writeInt64(int fd, std::int64_t val) noexcept {
    char buf[32];
    int pos = 0;
    std::uint64_t mag = 0;
    if (val < 0) {
        buf[pos++] = '-';
        mag = static_cast<std::uint64_t>(-(val + 1)) + 1ULL;
    } else {
        mag = static_cast<std::uint64_t>(val);
    }
    char rev[24];
    int rlen = 0;
    do {
        rev[rlen++] = char('0' + (mag % 10ULL));
        mag /= 10ULL;
    } while (mag > 0 && rlen < 24);
    while (rlen > 0) buf[pos++] = rev[--rlen];
    buf[pos] = '\0';
    writeStr(fd, buf);
}

// Async-signal-safe /proc/self/statm parser -> vm_kb & rss_kb.
bool readProcMemKb(std::int64_t& vmKb, std::int64_t& rssKb) noexcept {
    vmKb = 0;
    rssKb = 0;
#ifdef __linux__
    const int fd = ::open("/proc/self/statm", O_RDONLY);
    if (fd < 0) return false;
    char buf[128]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    std::int64_t vals[2]{0, 0};
    int idx = 0;
    const char* p = buf;
    while (*p && idx < 2) {
        while (*p == ' ' || *p == '\t') ++p;
        if (*p < '0' || *p > '9') break;
        std::int64_t v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            ++p;
        }
        vals[idx++] = v;
    }
    if (idx < 2) return false;
    const long pageSize = ::sysconf(_SC_PAGESIZE);
    const std::int64_t pageKb = pageSize > 0 ? (pageSize / 1024) : 4;
    vmKb = vals[0] * pageKb;
    rssKb = vals[1] * pageKb;
    return true;
#else
    return false;
#endif
}

const char* signalName(int sig) noexcept {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        case SIGBUS: return "SIGBUS";
        case SIGFPE: return "SIGFPE";
        case SIGILL: return "SIGILL";
#ifdef SIGTRAP
        case SIGTRAP: return "SIGTRAP";
#endif
#ifdef SIGSYS
        case SIGSYS: return "SIGSYS";
#endif
        default: return "SIGNAL";
    }
}

void dumpReport(int fd, const char* kind, int sig, const void* faultAddr,
                const char* detail, const void* uctx = nullptr) noexcept {
    std::int64_t vmKb = 0;
    std::int64_t rssKb = 0;
    const bool haveMem = readProcMemKb(vmKb, rssKb);
    const std::int64_t uptimeMs = g_startMonoMs > 0 ? (monoMsNow() - g_startMonoMs) : 0;
    char tname[32]{};
    currentThreadName(tname, sizeof(tname));

    writeStr(fd, "=== SILO CRASH REPORT ===\nkind: ");
    writeStr(fd, kind);
    if (g_build[0] != '\0') {
        writeStr(fd, "\nbuild: ");
        writeStr(fd, g_build);
    }
    writeStr(fd, "\nutc_epoch: ");
    writeInt64(fd, utcEpochNow());
    writeStr(fd, "\nuptime_ms: ");
    writeInt64(fd, uptimeMs);
    writeStr(fd, "\ntid: ");
    writeInt64(fd, currentTid());
    if (tname[0] != '\0') {
        writeStr(fd, " (");
        writeStr(fd, tname);
        writeStr(fd, ")");
    }
    writeStr(fd, "\nsignal: ");
    writeStr(fd, signalName(sig));
    writeStr(fd, " (");
    writeInt64(fd, sig);
    writeStr(fd, ")\nfault_addr: ");
    writeHex(fd, reinterpret_cast<std::uintptr_t>(faultAddr));
    if (g_elfBase != 0) {
        writeStr(fd, "\nelf_base: ");
        writeHex(fd, g_elfBase);
    }
    if (haveMem) {
        writeStr(fd, "\nrss_kb: ");
        writeInt64(fd, rssKb);
        writeStr(fd, "\nvm_kb: ");
        writeInt64(fd, vmKb);
    }
#if defined(__linux__) && defined(__arm__)
    if (uctx) {
        const auto* uc = static_cast<const ucontext_t*>(uctx);
        const std::uintptr_t pc = static_cast<std::uintptr_t>(uc->uc_mcontext.arm_pc);
        const std::uintptr_t lr = static_cast<std::uintptr_t>(uc->uc_mcontext.arm_lr);
        writeStr(fd, "\narm_pc: ");
        writeHex(fd, pc);
        if (g_elfBase != 0 && pc >= g_elfBase) {
            writeStr(fd, " (off=");
            writeHex(fd, pc - g_elfBase);
            writeStr(fd, ")");
        }
        writeStr(fd, "\narm_lr: ");
        writeHex(fd, lr);
        if (g_elfBase != 0 && lr >= g_elfBase) {
            writeStr(fd, " (off=");
            writeHex(fd, lr - g_elfBase);
            writeStr(fd, ")");
        }
        writeStr(fd, "\narm_sp: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_sp));
        writeStr(fd, "\narm_fp: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_fp));
        writeStr(fd, "\narm_r0: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_r0));
        writeStr(fd, "\narm_r1: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_r1));
        writeStr(fd, "\narm_r2: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_r2));
        writeStr(fd, "\narm_r3: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_r3));
        writeStr(fd, "\nstack:\n");
        const auto* sp = reinterpret_cast<const std::uintptr_t*>(uc->uc_mcontext.arm_sp);
        for (int i = 0; i < 16; ++i) {
            writeStr(fd, "  +");
            writeInt64(fd, i * 4);
            writeStr(fd, ": ");
            writeHex(fd, sp[i]);
            writeStr(fd, "\n");
        }
    }
#elif defined(__linux__) && defined(__x86_64__)
    if (uctx) {
        const auto* uc = static_cast<const ucontext_t*>(uctx);
        const std::uintptr_t rip = static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
        writeStr(fd, "\nrip: ");
        writeHex(fd, rip);
        if (g_elfBase != 0 && rip >= g_elfBase) {
            writeStr(fd, " (off=");
            writeHex(fd, rip - g_elfBase);
            writeStr(fd, ")");
        }
        writeStr(fd, "\nrsp: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]));
    }
#else
    (void)uctx;
#endif
    if (detail && detail[0] != '\0') {
        writeStr(fd, "\ndetail: ");
        writeStr(fd, detail);
    }
    writeStr(fd, "\nroute: ");
    writeStr(fd, g_route);
    writeStr(fd, "\nfocus: ");
    writeStr(fd, g_focus);
    if (g_media[0] != '\0') {
        writeStr(fd, "\nmedia: ");
        writeStr(fd, g_media);
    }
    writeStr(fd, "\nbreadcrumbs (oldest -> newest):\n");
    const uint32_t total = g_seq.load(std::memory_order_relaxed);
    const uint32_t count = total < kRingSize ? total : kRingSize;
    const uint32_t start = total >= kRingSize ? (total - kRingSize) : 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t idx = (start + i) % kRingSize;
        writeStr(fd, "  ");
        writeInt64(fd, int(i));
        writeStr(fd, ": +");
        writeInt64(fd, g_crumbs[idx].ms);
        writeStr(fd, "ms [tid=");
        writeInt64(fd, g_crumbs[idx].tid);
        writeStr(fd, "] ");
        writeStr(fd, g_crumbs[idx].tag);
        writeStr(fd, "\n");
    }
#ifdef SILO_HAVE_BACKTRACE
    writeStr(fd, "backtrace:\n");
    void* frames[48];
    const int n = ::backtrace(frames, 48);
    if (n > 0) ::backtrace_symbols_fd(frames, n, fd);
#else
    writeStr(fd, "backtrace: unavailable\n");
#endif
    writeStr(fd, "=== END CRASH REPORT ===\n");
}

void writeCrashFile(const char* kind, int sig, const void* faultAddr,
                    const char* detail, const void* uctx = nullptr) noexcept {
    if (g_logPathBuf[0] == '\0') {
        dumpReport(STDERR_FILENO, kind, sig, faultAddr, detail, uctx);
        return;
    }
    const int fd = ::open(g_logPathBuf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        dumpReport(fd, kind, sig, faultAddr, detail, uctx);
        ::fsync(fd);
        ::close(fd);
    }
    // Also append to rotating crash_history.log so a follow-up crash never
    // wipes earlier evidence.
    if (g_historyPathBuf[0] != '\0') {
        struct stat st{};
        int flags = O_WRONLY | O_CREAT | O_APPEND;
        if (::stat(g_historyPathBuf, &st) == 0 &&
            static_cast<std::size_t>(st.st_size) >= kHistoryMaxBytes) {
            flags = O_WRONLY | O_CREAT | O_TRUNC;
        }
        const int hfd = ::open(g_historyPathBuf, flags, 0600);
        if (hfd >= 0) {
            dumpReport(hfd, kind, sig, faultAddr, detail, uctx);
            ::fsync(hfd);
            ::close(hfd);
        }
    }
    // Clear uploaded marker so this fresh crash is uploaded on next startup.
    if (g_uploadedPathBuf[0] != '\0') ::unlink(g_uploadedPathBuf);
    dumpReport(STDERR_FILENO, kind, sig, faultAddr, detail, uctx);
}

void signalHandler(int sig, siginfo_t* info, void* uctx) noexcept {
    if (g_handling.exchange(true)) {
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        return;
    }
    const void* fault = info ? info->si_addr : nullptr;
    writeCrashFile("signal", sig, fault, nullptr, uctx);
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void terminateHandler() noexcept {
    if (g_handling.exchange(true)) std::abort();
    const char* what = "std::terminate (no active exception)";
    char buf[384]{};
    try {
        if (const auto ep = std::current_exception()) {
            std::rethrow_exception(ep);
        }
    } catch (const std::exception& e) {
        const char* typeName = typeid(e).name();
#ifdef __linux__
        int status = 0;
        char* demangled = abi::__cxa_demangle(typeName, nullptr, nullptr, &status);
        if (status == 0 && demangled) {
            std::snprintf(buf, sizeof(buf), "%s: %s", demangled, e.what() ? e.what() : "");
            std::free(demangled);
        } else {
            std::snprintf(buf, sizeof(buf), "%s: %s", typeName ? typeName : "std::exception",
                          e.what() ? e.what() : "");
        }
#else
        std::snprintf(buf, sizeof(buf), "%s: %s", typeName ? typeName : "std::exception",
                      e.what() ? e.what() : "");
#endif
        what = buf;
    } catch (...) {
        what = "unknown non-std::exception C++ throw";
    }
    writeCrashFile("terminate", SIGABRT, nullptr, what);
    std::abort();
}

std::string readWholeFile(const std::string& path) {
    if (path.empty()) return {};
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string fileSignature(const std::string& path) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) return {};
    return std::to_string(static_cast<long long>(st.st_size)) + ":" +
           std::to_string(static_cast<long long>(st.st_mtime));
}

void writeHeartbeatFileLocked() {
    if (g_alivePathBuf[0] == '\0' || g_aliveTmpPathBuf[0] == '\0') return;
    std::int64_t vmKb = 0;
    std::int64_t rssKb = 0;
    readProcMemKb(vmKb, rssKb);
    const std::int64_t uptimeMs = g_startMonoMs > 0 ? (monoMsNow() - g_startMonoMs) : 0;
    std::ostringstream ss;
    ss << "build: " << g_build << "\n"
       << "utc_epoch: " << utcEpochNow() << "\n"
       << "uptime_ms: " << uptimeMs << "\n"
       << "rss_kb: " << rssKb << "\n"
       << "vm_kb: " << vmKb << "\n"
       << "route: " << g_route << "\n"
       << "focus: " << g_focus << "\n";
    if (g_media[0] != '\0') ss << "media: " << g_media << "\n";
    const std::string body = ss.str();
    const int fd = ::open(g_aliveTmpPathBuf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        const ssize_t ignored = ::write(fd, body.data(), body.size());
        (void)ignored;
        ::close(fd);
        ::rename(g_aliveTmpPathBuf, g_alivePathBuf);
    }
}

} // namespace

void install(std::string_view logPath, std::string_view buildVersion) {
    g_handling.store(false);
    g_startMonoMs = monoMsNow();
    copyTruncView(g_build, sizeof(g_build), buildVersion);

    g_logPathStr = std::string(logPath);
    copyTrunc(g_logPathBuf, sizeof(g_logPathBuf), g_logPathStr.c_str());

    if (!g_logPathStr.empty()) {
        std::filesystem::path p(g_logPathStr);
        const std::filesystem::path dir = p.has_parent_path() ? p.parent_path() : std::filesystem::path(".");
        g_historyPathStr = (dir / "crash_history.log").string();
        g_errorLogPathStr = (dir / "player_errors.log").string();
        g_alivePathStr = (dir / "session_alive.log").string();
        g_uploadedPathStr = (dir / "last_crash.uploaded").string();
        copyTrunc(g_historyPathBuf, sizeof(g_historyPathBuf), g_historyPathStr.c_str());
        copyTrunc(g_errorLogPathBuf, sizeof(g_errorLogPathBuf), g_errorLogPathStr.c_str());
        copyTrunc(g_alivePathBuf, sizeof(g_alivePathBuf), g_alivePathStr.c_str());
        const std::string tmpAlive = g_alivePathStr + ".tmp";
        copyTrunc(g_aliveTmpPathBuf, sizeof(g_aliveTmpPathBuf), tmpAlive.c_str());
        copyTrunc(g_uploadedPathBuf, sizeof(g_uploadedPathBuf), g_uploadedPathStr.c_str());
    } else {
        g_historyPathStr.clear();
        g_errorLogPathStr.clear();
        g_alivePathStr.clear();
        g_uploadedPathStr.clear();
        g_historyPathBuf[0] = '\0';
        g_errorLogPathBuf[0] = '\0';
        g_alivePathBuf[0] = '\0';
        g_aliveTmpPathBuf[0] = '\0';
        g_uploadedPathBuf[0] = '\0';
    }

#ifdef __linux__
    // Capture main executable load base once so signalHandler can print
    // PIE-relative arm_pc/arm_lr offsets for addr2line without touching dl*
    // inside a signal context.
    g_elfBase = 0;
    ::dl_iterate_phdr(
        [](struct dl_phdr_info* info, size_t, void*) -> int {
            if (info && info->dlpi_name && info->dlpi_name[0] == '\0') {
                g_elfBase = static_cast<std::uintptr_t>(info->dlpi_addr);
                return 1;
            }
            return 0;
        },
        nullptr);

    // Dedicated alternate signal stack so stack overflows still write a report.
    stack_t ss{};
    ss.ss_sp = g_altStackMem;
    ss.ss_size = sizeof(g_altStackMem);
    ss.ss_flags = 0;
    (void)::sigaltstack(&ss, nullptr);
#endif

    // Never die silently on a closed TCP/HTTP/Wayland socket write.
    ::signal(SIGPIPE, SIG_IGN);

    struct sigaction sa{};
    sa.sa_sigaction = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_NODEFER
#ifdef SA_ONSTACK
                  | SA_ONSTACK
#endif
        ;
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL
#ifdef SIGTRAP
                    , SIGTRAP
#endif
#ifdef SIGSYS
                    , SIGSYS
#endif
         }) {
        ::sigaction(sig, &sa, nullptr);
    }
    std::set_terminate(terminateHandler);
    breadcrumb("app:crash-handler-installed");
}

void beginSession() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    if (g_alivePathStr.empty()) return;

    struct stat aliveSt{};
    if (::stat(g_alivePathStr.c_str(), &aliveSt) == 0) {
        // Prior run never reached endSession(). If no crash report was written
        // at or after the last heartbeat, webOS likely killed the app via
        // SIGKILL (OOM killer or firmware watchdog) where no signal handler runs.
        struct stat crashSt{};
        const bool haveNewerCrash =
            !g_logPathStr.empty() && ::stat(g_logPathStr.c_str(), &crashSt) == 0 &&
            crashSt.st_mtime >= aliveSt.st_mtime;
        if (!haveNewerCrash) {
            const std::string prevHeartbeat = readWholeFile(g_alivePathStr);
            std::ostringstream ss;
            ss << "=== SILO UNCLEAN EXIT REPORT ===\n"
               << "kind: unclean_exit_sigkill_or_oom\n"
               << "detected_utc_epoch: " << utcEpochNow() << "\n"
               << "note: Previous session never reached clean shutdown and no signal crash report was written (likely webOS OOM SIGKILL or system kill).\n"
               << "--- last heartbeat before exit ---\n"
               << prevHeartbeat
               << "=== END UNCLEAN EXIT REPORT ===\n";
            const std::string report = ss.str();
            if (!g_logPathStr.empty()) {
                const int fd = ::open(g_logPathBuf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                if (fd >= 0) {
                    const ssize_t ignored = ::write(fd, report.data(), report.size());
                    (void)ignored;
                    ::fsync(fd);
                    ::close(fd);
                }
            }
            if (!g_historyPathStr.empty()) {
                const int hfd = ::open(g_historyPathBuf, O_WRONLY | O_CREAT | O_APPEND, 0600);
                if (hfd >= 0) {
                    const ssize_t ignored = ::write(hfd, report.data(), report.size());
                    (void)ignored;
                    ::fsync(hfd);
                    ::close(hfd);
                }
            }
            if (g_uploadedPathBuf[0] != '\0') ::unlink(g_uploadedPathBuf);
        }
    }
    g_lastHeartbeatMs.store(monoMsNow(), std::memory_order_relaxed);
    writeHeartbeatFileLocked();
}

void updateSessionHeartbeat(bool force) {
    if (g_alivePathBuf[0] == '\0') return;
    const std::int64_t now = monoMsNow();
    const std::int64_t prev = g_lastHeartbeatMs.load(std::memory_order_relaxed);
    if (!force && now - prev < kHeartbeatIntervalMs) return;
    g_lastHeartbeatMs.store(now, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_ioMutex);
    writeHeartbeatFileLocked();
}

void endSession() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    if (g_alivePathBuf[0] != '\0') ::unlink(g_alivePathBuf);
    if (g_aliveTmpPathBuf[0] != '\0') ::unlink(g_aliveTmpPathBuf);
}

void breadcrumb(const char* tag) noexcept {
    const uint32_t idx = g_seq.fetch_add(1, std::memory_order_relaxed) % kRingSize;
    g_crumbs[idx].ms = g_startMonoMs > 0 ? (monoMsNow() - g_startMonoMs) : 0;
    g_crumbs[idx].tid = currentTid();
    copyTrunc(g_crumbs[idx].tag, kTagLen, tag);
}

void setContext(const char* route, const char* focus) noexcept {
    if (route) copyTrunc(g_route, sizeof(g_route), route);
    if (focus) copyTrunc(g_focus, sizeof(g_focus), focus);
}

void setMediaContext(std::string_view summary) noexcept {
    copyTruncView(g_media, sizeof(g_media), summary);
}

void writeDiagnostic(const char* kind, const char* detail) noexcept {
    writeCrashFile(kind ? kind : "diagnostic", 0, nullptr, detail, nullptr);
}

void logError(const char* category, std::string_view detail) {
    const char* cat = (category && category[0] != '\0') ? category : "error";
    breadcrumb(cat);
    const std::string safe = media::redactText(std::string(detail));
    std::int64_t vmKb = 0;
    std::int64_t rssKb = 0;
    readProcMemKb(vmKb, rssKb);

    std::ostringstream line;
    line << "[utc=" << utcEpochNow() << "]"
         << " [up=" << (g_startMonoMs > 0 ? (monoMsNow() - g_startMonoMs) : 0) << "ms]"
         << " [build=" << (g_build[0] ? g_build : "unknown") << "]"
         << " [route=" << (g_route[0] ? g_route : "?") << "]"
         << " [rss=" << (rssKb / 1024) << "MB]"
         << " [" << cat << "] " << safe;
    if (g_media[0] != '\0') line << " | media=" << g_media;
    line << "\n";
    const std::string out = line.str();

    std::lock_guard<std::mutex> lock(g_ioMutex);
    std::fwrite(out.data(), 1, out.size(), stderr);
    if (g_errorLogPathBuf[0] == '\0') return;
    struct stat st{};
    int flags = O_WRONLY | O_CREAT | O_APPEND;
    if (::stat(g_errorLogPathBuf, &st) == 0 &&
        static_cast<std::size_t>(st.st_size) >= kErrorLogMaxBytes) {
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    }
    const int fd = ::open(g_errorLogPathBuf, flags, 0600);
    if (fd >= 0) {
        const ssize_t ignored = ::write(fd, out.data(), out.size());
        (void)ignored;
        ::close(fd);
    }
}

const std::string& logPath() { return g_logPathStr; }

std::string readLastReport() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    return readWholeFile(g_logPathStr);
}

std::string readHistoryReport() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    return readWholeFile(g_historyPathStr);
}

std::string readErrorLog() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    return readWholeFile(g_errorLogPathStr);
}

bool hasPendingUpload() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    if (g_logPathStr.empty()) return false;
    const std::string sig = fileSignature(g_logPathStr);
    if (sig.empty()) return false;
    const std::string done = readWholeFile(g_uploadedPathStr);
    return done != sig;
}

std::string pendingUploadPayload() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    std::string report = readWholeFile(g_logPathStr);
    if (report.empty()) return {};
    const std::string errs = readWholeFile(g_errorLogPathStr);
    if (!errs.empty()) {
        report += "\n--- recent player_errors.log ---\n";
        constexpr std::size_t kTail = 8192;
        if (errs.size() > kTail) {
            report.append(errs.data() + (errs.size() - kTail), kTail);
        } else {
            report += errs;
        }
    }
    return report;
}

void markUploaded() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    if (g_logPathStr.empty() || g_uploadedPathStr.empty()) return;
    const std::string sig = fileSignature(g_logPathStr);
    if (sig.empty()) return;
    const int fd = ::open(g_uploadedPathBuf, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        const ssize_t ignored = ::write(fd, sig.data(), sig.size());
        (void)ignored;
        ::close(fd);
    }
}

void clearLastReport() {
    std::lock_guard<std::mutex> lock(g_ioMutex);
    if (g_logPathBuf[0] != '\0') ::unlink(g_logPathBuf);
    if (g_uploadedPathBuf[0] != '\0') ::unlink(g_uploadedPathBuf);
}

} // namespace platform::crash
