#include <doctest.h>
#if defined(SILO_HAVE_FFMPEG) && defined(SILO_HAVE_LIBCURL)
// Range-backed AVIO (M1 task 12 / packet N). Tiny POSIX-socket HTTP server
// in a thread: 206+Content-Range on /file.mkv, 307 /redir -> /file.mkv,
// 200-only (Range-ignoring) /norange.mkv: refused with an actionable
// error (bounded transfer; no whole-body download). Strict validation and
// cancellation cases run against RangeAvio directly so the classified
// failure is observable.
#define __STDC_CONSTANT_MACROS
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "player/demuxer.hpp"
#include "player/range_avio.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {
constexpr int64_t kWin = 256 * 1024;

std::string fixtureBytesPath() {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/spike-clear.mkv";
        if (std::filesystem::exists(cand)) return cand;
    }
    return "";
}

std::vector<uint8_t> fixturePayload() {
    const std::string path = fixtureBytesPath();
    if (path.empty()) return {};
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// 600KB of deterministic bytes: larger than one 256KB readahead window so a
// seek forces a second ranged request.
std::vector<uint8_t> syntheticPayload() {
    std::vector<uint8_t> v(600 * 1024);
    for (size_t i = 0; i < v.size(); ++i) v[i] = (uint8_t)(i * 31 + (i >> 8));
    return v;
}

bool sendAll(int fd, const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
        // MSG_NOSIGNAL: the client aborts bounded transfers on purpose.
        ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

struct Server {
    explicit Server(std::vector<uint8_t> payload) : data(std::move(payload)) {}
    ~Server() {
        stop.store(true);
        if (th.joinable()) th.join();
        if (listenFd >= 0) ::close(listenFd);
    }
    bool start() {
        if (data.empty()) return false;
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
    std::string base() const { return "http://127.0.0.1:" + std::to_string(port); }

    // Request count + pause/release barrier for the cancellation tests.
    int requestCount() {
        std::lock_guard<std::mutex> lk(m);
        return requests;
    }
    bool waitForRequests(int n, int timeoutMs = 10000) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return requests >= n; });
    }
    void release() {
        std::lock_guard<std::mutex> lk(m);
        released = true;
        cv.notify_all();
    }

    int listenFd = -1;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    std::vector<uint8_t> data;

private:
    void loop() {
        while (!stop.load()) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(listenFd, &rf);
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
        int reqNo = 0;
        {
            std::lock_guard<std::mutex> lk(m);
            reqNo = ++requests;
            cv.notify_all();
        }
        const int64_t total = (int64_t)data.size();
        int64_t s = 0, e = total - 1;
        if (!rangeHdr.empty()) std::sscanf(rangeHdr.c_str(), "bytes=%lld-%lld", (long long*)&s, (long long*)&e);

        const auto header206 = [&](int64_t rs, int64_t re, int64_t tot, const std::string& extra) {
            return "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                   std::to_string(re - rs + 1) + "\r\nContent-Range: bytes " + std::to_string(rs) + "-" +
                   std::to_string(re) + "/" + std::to_string(tot) + "\r\nAccept-Ranges: bytes\r\n" + extra +
                   "Connection: close\r\n\r\n";
        };
        const auto serveWindow = [&](const std::string& extra, int64_t tot) {
            if (s < 0) s = 0;
            if (s >= total) {
                sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            if (e >= tot) e = tot - 1;
            if (e >= total) e = total - 1;
            if (e < s) {
                sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            if (!sendAll(fd, header206(s, e, tot, extra))) return;
            sendAll(fd, std::string((const char*)data.data() + s, (size_t)(e - s + 1)));
        };
        const auto pauseUntilReleased = [&] {
            std::unique_lock<std::mutex> wait(m);
            cv.wait_for(wait, std::chrono::seconds(10), [&] { return released; });
        };

        if (path == "/redir") {
            sendAll(fd, "HTTP/1.1 307 Temporary Redirect\r\nLocation: /file.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/redirloop") {
            sendAll(fd, "HTTP/1.1 302 Found\r\nLocation: /redirloop\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/redirmeta") {
            // A redirect hop that carries range/identity metadata: only the
            // final response may be validated.
            sendAll(fd, "HTTP/1.1 302 Found\r\nLocation: /nometa.mkv\r\nContent-Range: bytes 0-0/1\r\n"
                        "ETag: \"hop\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/nometa.mkv") {
            serveWindow("", total);
            return;
        }
        if (path == "/missing.mkv") {
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/badrange.mkv") {
            std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nContent-Range: bytes 5-8/" + std::to_string(total) +
                            "\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            sendAll(fd, std::string((const char*)data.data() + 5, 4));
            return;
        }
        if (path == "/overflowrange.mkv") {
            std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nContent-Range: bytes 0-99999999999999999999999/" +
                            std::to_string(total) + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            sendAll(fd, std::string((const char*)data.data(), 4));
            return;
        }
        if (path == "/malformedrange.mkv") {
            std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nContent-Range: bytes zero-ninety/" +
                            std::to_string(total) + "\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            sendAll(fd, std::string((const char*)data.data(), 4));
            return;
        }
        if (path == "/shortwindow.mkv") {
            // Declares a valid start but ends the window early without EOF.
            const int64_t re = std::min<int64_t>(1023, total - 1);
            sendAll(fd, header206(0, re, total, ""));
            sendAll(fd, std::string((const char*)data.data(), (size_t)(re + 1)));
            return;
        }
        if (path == "/truncated.mkv") {
            const int64_t re = std::min<int64_t>(kWin - 1, total - 1);
            sendAll(fd, header206(0, re, total, ""));
            sendAll(fd, std::string((const char*)data.data(), (size_t)((re + 1) / 2)));
            return;
        }
        if (path == "/etag.mkv") {
            serveWindow(std::string("ETag: ") + (reqNo == 1 ? "\"v1\"" : "\"v2\"") + "\r\n", total);
            return;
        }
        if (path == "/total.mkv") {
            serveWindow("", reqNo == 1 ? total : total + 1);
            return;
        }
        if (path == "/slowhead.mkv") {
            const int64_t re = std::min<int64_t>(kWin - 1, total - 1);
            if (!sendAll(fd, header206(0, re, total, ""))) return;
            pauseUntilReleased();
            sendAll(fd, std::string((const char*)data.data(), (size_t)(re + 1)));
            return;
        }
        if (path == "/slowbody.mkv") {
            if (s < 0) s = 0;
            if (e >= total) e = total - 1;
            if (!sendAll(fd, header206(s, e, total, ""))) return;
            const size_t len = (size_t)(e - s + 1);
            if (reqNo == 1) {
                sendAll(fd, std::string((const char*)data.data() + s, len));
                return;
            }
            const size_t chunk = len / 8;
            for (int i = 0; i < 8; ++i) {
                if (!sendAll(fd, std::string((const char*)data.data() + s + (size_t)i * chunk, chunk))) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            sendAll(fd, std::string((const char*)data.data() + s + 8 * chunk, len - 8 * chunk));
            return;
        }
        if (path == "/norange.mkv" || (path == "/file.mkv" && rangeHdr.empty())) {
            // Range ignored: only the status line/Content-Length are sent
            // before the client must refuse; the loop is bounded here.
            std::string h = "HTTP/1.1 200 OK\r\nContent-Length: 999999999\r\nConnection: close\r\n\r\n";
            if (!sendAll(fd, h)) return;
            const std::string chunk((const char*)data.data(), data.size());
            for (int i = 0; i < 64; ++i)
                if (!sendAll(fd, chunk)) return;
            return;
        }
        if (path == "/file.mkv") {
            serveWindow("", total);
            return;
        }
        sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    }

    std::mutex m;
    std::condition_variable cv;
    int requests = 0;
    bool released = false;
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
    Server srv(fixturePayload());
    REQUIRE(srv.start());
    std::string err;
    player::Demuxer d;
    INFO(err);
    REQUIRE(d.openUrl(srv.base() + "/redir", err));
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
    Server srv(fixturePayload());
    REQUIRE(srv.start());
    std::string err;
    player::Demuxer d;
    // A Range-ignoring server must never trigger an unbounded whole-body
    // download; the failure names the reason.
    CHECK_FALSE(d.openUrl(srv.base() + "/norange.mkv", err));
    CHECK(err.find("Range") != std::string::npos);
    CHECK(err.find("http") == std::string::npos); // no URL echo (may carry secrets)
}

TEST_CASE("range-avio: mismatched Content-Range is rejected") {
    Server srv(fixturePayload());
    REQUIRE(srv.start());
    std::string err;
    player::Demuxer d;
    CHECK_FALSE(d.openUrl(srv.base() + "/badrange.mkv", err));
    CHECK(err.find("Content-Range") != std::string::npos);
}

TEST_CASE("range-avio: HTTP 404 surfaces in error") {
    Server srv(fixturePayload());
    REQUIRE(srv.start());
    std::string err;
    player::Demuxer d;
    CHECK_FALSE(d.openUrl(srv.base() + "/missing.mkv", err));
    CHECK(err.find("404") != std::string::npos);
}

TEST_CASE("range-avio: truncated body is classified, not served short") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    CHECK_FALSE(avio.open(srv.base() + "/truncated.mkv", err));
    CHECK(err.find("truncat") != std::string::npos);
    CHECK_FALSE(avio.cancelled());
}

TEST_CASE("range-avio: oversized non-range 200 is refused while bounded") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    const auto t0 = std::chrono::steady_clock::now();
    std::string err;
    CHECK_FALSE(avio.open(srv.base() + "/norange.mkv", err));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    CHECK(err.find("Range") != std::string::npos);
    CHECK(avio.httpCode() == 200);
    CHECK(ms < 5000); // aborted on the status line, not after the body
}

TEST_CASE("range-avio: malformed and overflowing Content-Range are rejected") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    SUBCASE("overflowing numbers") {
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(srv.base() + "/overflowrange.mkv", err));
        CHECK(err.find("Content-Range") != std::string::npos);
    }
    SUBCASE("non-numeric range") {
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(srv.base() + "/malformedrange.mkv", err));
        CHECK(err.find("Content-Range") != std::string::npos);
    }
    SUBCASE("short window without EOF") {
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(srv.base() + "/shortwindow.mkv", err));
        INFO(err);
        CHECK(err.find("window end") != std::string::npos);
    }
}

TEST_CASE("range-avio: changed ETag mid-stream fails the refill") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/etag.mkv", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    CHECK(avio.lastError().find("ETag") != std::string::npos);
}

TEST_CASE("range-avio: changed total mid-stream fails the refill") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/total.mkv", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    CHECK(avio.lastError().find("total changed") != std::string::npos);
}

TEST_CASE("range-avio: redirect metadata never leaks into the final response") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/redirmeta", err));
    CHECK(avio.ranged());
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == 1024);
    CHECK(avio.lastError().empty());
}

TEST_CASE("range-avio: redirect limit is capped") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    CHECK_FALSE(avio.open(srv.base() + "/redirloop", err));
    CHECK(err.find("redirect") != std::string::npos);
    CHECK(err.find("127.0.0.1") == std::string::npos); // no URL echo
}

TEST_CASE("range-avio: error strings never echo the URL") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    const std::string url = "http://alice:hunter2@127.0.0.1:" + std::to_string(srv.port) +
                            "/missing.mkv?token=SECRETSIG";
    player::RangeAvio avio;
    std::string err;
    CHECK_FALSE(avio.open(url, err));
    CHECK(err.find("hunter2") == std::string::npos);
    CHECK(err.find("SECRETSIG") == std::string::npos);
    CHECK(err.find("alice") == std::string::npos);
}

TEST_CASE("range-avio: cancellation during the initial response returns promptly") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::stop_source stop;
    player::RangeAvio avio;
    avio.setStopToken(stop.get_token());
    std::jthread canceller([&] {
        srv.waitForRequests(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        stop.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    std::string err;
    CHECK_FALSE(avio.open(srv.base() + "/slowhead.mkv", err));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    srv.release();
    CHECK(avio.cancelled());
    CHECK(err.find("cancel") != std::string::npos);
    CHECK(ms < 5000);
}

TEST_CASE("range-avio: cancellation during body transfer returns promptly") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::stop_source stop;
    player::RangeAvio avio;
    avio.setStopToken(stop.get_token());
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/slowbody.mkv", err)); // first window fast
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    std::jthread canceller([&] {
        srv.waitForRequests(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stop.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    CHECK(avio.cancelled());
    CHECK(ms < 5000);
}

TEST_CASE("range-avio: no successful read survives cancellation") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::stop_source stop;
    player::RangeAvio avio;
    avio.setStopToken(stop.get_token());
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/file.mkv", err));
    auto* pb = avio.context();
    stop.request_stop();
    uint8_t buf[1024];
    SUBCASE("buffered window") {
        CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    }
    SUBCASE("seek refill") {
        REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
        CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    }
    CHECK(avio.cancelled());
    CHECK(srv.requestCount() == 1); // no refill was issued after cancellation
}
#endif
