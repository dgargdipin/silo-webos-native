#include <doctest.h>
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_LIBCURL)
// Range-backed AVIO (M1 task 12). Tiny POSIX-socket HTTP server in a
// thread: 206+Content-Range on /file.mkv, 307 /redir -> /file.mkv,
// 200-only (Range-ignoring) /norange.mkv: refused with an actionable
// error (bounded transfer; no whole-body download).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "player/demuxer.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {
std::string fixtureBytesPath() {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) return cand;
    }
    return "";
}
bool sendAll(int fd, const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = ::send(fd, s.data() + off, s.size() - off, 0);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}
struct Server {
    int listenFd = -1;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    std::vector<uint8_t> data;
    bool start() {
        std::ifstream f(fixtureBytesPath(), std::ios::binary);
        if (!f) return false;
        data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd < 0) return false;
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (::bind(listenFd, (sockaddr*)&a, sizeof(a)) < 0 || ::listen(listenFd, 16) < 0) return false;
        socklen_t len = sizeof(a);
        ::getsockname(listenFd, (sockaddr*)&a, &len);
        port = ntohs(a.sin_port);
        th = std::thread([this] { loop(); });
        return true;
    }
    void loop() {
        while (!stop.load()) {
            fd_set rf; FD_ZERO(&rf); FD_SET(listenFd, &rf);
            timeval tv{0, 100000};
            if (::select(listenFd + 1, &rf, nullptr, nullptr, &tv) <= 0) continue;
            int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            handle(fd);
            ::close(fd);
        }
    }
    void handle(int fd) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            req.append(buf, (size_t)n);
        }
        std::string path, rangeHdr;
        {
            auto sp1 = req.find(' ');
            auto sp2 = req.find(' ', sp1 + 1);
            if (sp1 != std::string::npos) path = req.substr(sp1 + 1, sp2 - sp1 - 1);
            std::string low = req;
            for (auto& c : low) c = (char)std::tolower((unsigned char)c);
            auto rp = low.find("\nrange:");
            if (rp != std::string::npos) {
                auto e = req.find("\r", rp);
                rangeHdr = req.substr(rp + 7, e - (rp + 7));
                while (!rangeHdr.empty() && rangeHdr.front() == ' ') rangeHdr.erase(rangeHdr.begin());
            }
        }
        const std::string total = std::to_string(data.size());
        if (path == "/redir") {
            sendAll(fd, "HTTP/1.1 307 Temporary Redirect\r\nLocation: /file.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/missing.mkv") {
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/badrange.mkv") {
            std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nContent-Range: bytes 5-8/" + total +
                            "\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            ::send(fd, data.data() + 5, 4, 0);
            return;
        }
        if (path == "/norange.mkv" || (!rangeHdr.rfind("bytes=", 0) && path == "/file.mkv" && rangeHdr.empty())) {
            std::string h = "HTTP/1.1 200 OK\r\nContent-Length: " + total + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            ::send(fd, data.data(), data.size(), 0);
            return;
        }
        if (path == "/file.mkv" && !rangeHdr.empty()) {
            int64_t s = 0, e = (int64_t)data.size() - 1;
            std::sscanf(rangeHdr.c_str(), "bytes=%lld-%lld", (long long*)&s, (long long*)&e);
            if (s < 0) s = 0;
            if (e >= (int64_t)data.size()) e = (int64_t)data.size() - 1;
            if (e < s) { sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); return; }
            std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: " + std::to_string(e - s + 1) +
                            "\r\nContent-Range: bytes " + std::to_string(s) + "-" + std::to_string(e) + "/" + total +
                            "\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            ::send(fd, data.data() + s, (size_t)(e - s + 1), 0);
            return;
        }
        sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    }
    ~Server() {
        stop.store(true);
        if (th.joinable()) th.join();
        if (listenFd >= 0) ::close(listenFd);
    }
};

void checkInventory(player::Demuxer& d) {
    const auto* v = d.findStream(player::StreamKind::Video);
    REQUIRE(v != nullptr);
    CHECK(v->codecName == "h264");
    CHECK(v->width == 320);
    CHECK(v->height == 180);
    int audio = 0;
    for (const auto& s : d.streams()) if (s.kind == player::StreamKind::Audio) audio++;
    CHECK(audio >= 2);
}
int readAllMonotonic(player::Demuxer& d) {
    int packets = 0;
    int64_t last = -1;
    bool mono = true;
    player::Packet p;
    while (d.readNext(p)) {
        packets++;
        if (p.kind == player::StreamKind::Video && p.hasPts) {
            if (p.ptsNs < last) mono = false;
            last = p.ptsNs;
        }
    }
    CHECK(mono);
    return packets;
}
} // namespace

TEST_CASE("range-avio: redirect URL demux + seek") {
    REQUIRE_FALSE(fixtureBytesPath().empty());
    Server srv;
    REQUIRE(srv.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port);
    std::string err;
    player::Demuxer d;
    REQUIRE(d.openUrl(base + "/redir", err));
    checkInventory(d);
    CHECK(readAllMonotonic(d) > 0);
    REQUIRE(d.seekToNs(1200000000LL));
    bool landed = false;
    player::Packet p;
    for (int i = 0; i < 500 && d.readNext(p); ++i) {
        if (p.kind == player::StreamKind::Video) {
            landed = p.ptsNs < 1500000000LL;
            break;
        }
    }
    CHECK(landed);
}

TEST_CASE("range-avio: non-range server is refused with an actionable error") {
    Server srv;
    REQUIRE(srv.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port);
    std::string err;
    player::Demuxer d;
    // A Range-ignoring server must never trigger an unbounded whole-body
    // download; the failure names the reason.
    CHECK_FALSE(d.openUrl(base + "/norange.mkv", err));
    CHECK(err.find("Range") != std::string::npos);
    CHECK(err.find("http") == std::string::npos); // no URL echo (may carry secrets)
}

TEST_CASE("range-avio: mismatched Content-Range is rejected") {
    Server srv;
    REQUIRE(srv.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port);
    std::string err;
    player::Demuxer d;
    CHECK_FALSE(d.openUrl(base + "/badrange.mkv", err));
    CHECK(err.find("Content-Range") != std::string::npos);
}

TEST_CASE("range-avio: HTTP 404 surfaces in error") {
    Server srv;
    REQUIRE(srv.start());
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port);
    std::string err;
    player::Demuxer d;
    CHECK_FALSE(d.openUrl(base + "/missing.mkv", err));
    CHECK(err.find("404") != std::string::npos);
}
#endif
