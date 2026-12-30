#include "platform/crash_handler.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <ucontext.h>
#include <unistd.h>

#if defined(__linux__) && (defined(__GLIBC__) || defined(__UCLIBC__))
#define SILO_HAVE_BACKTRACE 1
#include <execinfo.h>
#endif

namespace platform::crash {
namespace {

constexpr std::size_t kRingSize = 16;
constexpr std::size_t kTagLen = 64;
constexpr std::size_t kPathLen = 512;

char g_logPathBuf[kPathLen]{};
std::string g_logPathStr;

std::atomic<uint32_t> g_seq{0};
char g_crumbs[kRingSize][kTagLen]{};
char g_route[64]{};
char g_focus[64]{};
std::atomic<bool> g_handling{false};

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

void writeInt(int fd, int val) noexcept {
    char buf[24];
    int pos = 0;
    if (val < 0) {
        buf[pos++] = '-';
        val = -val;
    }
    char rev[20];
    int rlen = 0;
    do {
        rev[rlen++] = char('0' + (val % 10));
        val /= 10;
    } while (val > 0 && rlen < 20);
    while (rlen > 0) buf[pos++] = rev[--rlen];
    buf[pos] = '\0';
    writeStr(fd, buf);
}

const char* signalName(int sig) noexcept {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        case SIGBUS: return "SIGBUS";
        case SIGFPE: return "SIGFPE";
        case SIGILL: return "SIGILL";
        default: return "SIGNAL";
    }
}

void dumpReport(int fd, const char* kind, int sig, const void* faultAddr,
                const char* detail, const void* uctx = nullptr) noexcept {
    writeStr(fd, "=== SILO CRASH REPORT ===\nkind: ");
    writeStr(fd, kind);
    writeStr(fd, "\nsignal: ");
    writeStr(fd, signalName(sig));
    writeStr(fd, " (");
    writeInt(fd, sig);
    writeStr(fd, ")\nfault_addr: ");
    writeHex(fd, reinterpret_cast<std::uintptr_t>(faultAddr));
#if defined(__linux__) && defined(__arm__)
    if (uctx) {
        const auto* uc = static_cast<const ucontext_t*>(uctx);
        writeStr(fd, "\narm_pc: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_pc));
        writeStr(fd, "\narm_lr: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.arm_lr));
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
        // Dump top 12 stack words to aid frame recovery if LR is clobbered.
        writeStr(fd, "\nstack:\n");
        const auto* sp = reinterpret_cast<const std::uintptr_t*>(uc->uc_mcontext.arm_sp);
        for (int i = 0; i < 12; ++i) {
            writeStr(fd, "  +");
            writeInt(fd, i * 4);
            writeStr(fd, ": ");
            writeHex(fd, sp[i]);
            writeStr(fd, "\n");
        }
    }
#elif defined(__linux__) && defined(__x86_64__)
    if (uctx) {
        const auto* uc = static_cast<const ucontext_t*>(uctx);
        writeStr(fd, "\nrip: ");
        writeHex(fd, static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]));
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
    writeStr(fd, "\nbreadcrumbs (oldest -> newest):\n");
    const uint32_t total = g_seq.load(std::memory_order_relaxed);
    const uint32_t count = total < kRingSize ? total : kRingSize;
    const uint32_t start = total >= kRingSize ? (total - kRingSize) : 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t idx = (start + i) % kRingSize;
        writeStr(fd, "  ");
        writeInt(fd, int(i));
        writeStr(fd, ": ");
        writeStr(fd, g_crumbs[idx]);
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
        ::close(fd);
    }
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
    const char* what = "std::terminate";
    char buf[256]{};
    try {
        if (const auto ep = std::current_exception()) {
            std::rethrow_exception(ep);
        }
    } catch (const std::exception& e) {
        copyTrunc(buf, sizeof(buf), e.what());
        what = buf;
    } catch (...) {
        what = "unknown C++ exception";
    }
    writeCrashFile("terminate", SIGABRT, nullptr, what);
    std::abort();
}

} // namespace

void install(std::string_view logPath) {
    g_logPathStr = std::string(logPath);
    copyTrunc(g_logPathBuf, sizeof(g_logPathBuf), g_logPathStr.c_str());

    struct sigaction sa{};
    sa.sa_sigaction = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) {
        ::sigaction(sig, &sa, nullptr);
    }
    std::set_terminate(terminateHandler);
    breadcrumb("app:crash-handler-installed");
}

void breadcrumb(const char* tag) noexcept {
    const uint32_t idx = g_seq.fetch_add(1, std::memory_order_relaxed) % kRingSize;
    copyTrunc(g_crumbs[idx], kTagLen, tag);
}

void setContext(const char* route, const char* focus) noexcept {
    if (route) copyTrunc(g_route, sizeof(g_route), route);
    if (focus) copyTrunc(g_focus, sizeof(g_focus), focus);
}

void writeDiagnostic(const char* kind, const char* detail) noexcept {
    writeCrashFile(kind ? kind : "diagnostic", 0, nullptr, detail, nullptr);
}

const std::string& logPath() { return g_logPathStr; }

std::string readLastReport() {
    if (g_logPathStr.empty()) return {};
    std::ifstream in(g_logPathStr, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void clearLastReport() {
    if (g_logPathStr.empty()) return;
    ::unlink(g_logPathStr.c_str());
}

} // namespace platform::crash
