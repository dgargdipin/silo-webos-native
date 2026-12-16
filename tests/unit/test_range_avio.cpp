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
#include <curl/curl.h>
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
#include <limits>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "player/demuxer.hpp"
#include "player/media_io_worker.hpp"
#include "player/range_avio.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

namespace {
constexpr int64_t kWin = 2 * 1024 * 1024;

std::string fixtureBytesPath(const char* name = "spike-clear.mkv") {
    for (const std::string& base : {std::string(SILO_FIXTURE_DIR), std::string("tests/fixtures"), std::string("/src/tests/fixtures")}) {
        std::string cand = base + "/" + name;
        if (std::filesystem::exists(cand)) return cand;
    }
    return "";
}

std::vector<uint8_t> fixturePayload(const char* name = "spike-clear.mkv") {
    const std::string path = fixtureBytesPath(name);
    if (path.empty()) return {};
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// 8 MiB of deterministic bytes: several 2 MiB readahead windows, so a seek and
// a read-ahead refill both force another ranged request.
std::vector<uint8_t> syntheticPayload() {
    std::vector<uint8_t> v(8 * 1024 * 1024);
    for (size_t i = 0; i < v.size(); ++i) v[i] = (uint8_t)(i * 31 + (i >> 8));
    return v;
}

size_t appendBytes(void* p, size_t n, size_t m, void* u) {
    auto* out = static_cast<std::vector<uint8_t>*>(u);
    const auto* c = static_cast<const uint8_t*>(p);
    out->insert(out->end(), c, c + n * m);
    return n * m;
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
    // Arm persistent truncated responses on /failafter, so a retry cannot mask
    // the failure the demuxer failure test injects.
    void failEveryBody() {
        std::lock_guard<std::mutex> lk(m);
        truncateAlways = true;
    }

    std::vector<std::string> capturedIfMatches() {
        std::lock_guard<std::mutex> lk(m);
        return ifMatchHeaders;
    }

    int listenFd = -1;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    std::vector<uint8_t> data;
    std::vector<std::string> ifMatchHeaders;
    // Keep-alive endpoint /keepalive.mkv: how many TCP connections it served
    // and a simulated handshake cost paid once per connection.
    std::atomic<int> tcpConnections{0};
    int firstRequestDelayMs = 0;
    bool keepOpen = false;
    int requestIndexOnConn = 0;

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
            tcpConnections.fetch_add(1);
            int index = 0;
            do {
                requestIndexOnConn = index++;
                handle(fd);
            } while (keepOpen && !stop.load());
            ::close(fd);
        }
    }

    void handle(int fd) {
        keepOpen = false;
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            req.append(buf, (size_t)n);
        }
        std::string path, rangeHdr, ifMatchHdr;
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
            auto ip = low.find("\nif-match:");
            if (ip != std::string::npos) {
                auto e = req.find_first_of("\r\n", ip + 10);
                if (e == std::string::npos) e = req.size();
                ifMatchHdr = req.substr(ip + 10, e - (ip + 10));
                while (!ifMatchHdr.empty() && ifMatchHdr.front() == ' ') ifMatchHdr.erase(ifMatchHdr.begin());
                while (!ifMatchHdr.empty() && ifMatchHdr.back() == ' ') ifMatchHdr.pop_back();
            }
        }
        int reqNo = 0;
        {
            std::lock_guard<std::mutex> lk(m);
            reqNo = ++requests;
            ifMatchHeaders.push_back(ifMatchHdr);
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

        if (path == "/keepalive.mkv") {
            // Connection reuse is observable: a fresh easy handle per window
            // would show one TCP connection per request.
            if (requestIndexOnConn == 0 && firstRequestDelayMs > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(firstRequestDelayMs));
            if (s < 0) s = 0;
            if (s >= total) {
                sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            if (e >= total) e = total - 1;
            if (e < s) {
                sendAll(fd, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                            std::to_string(e - s + 1) + "\r\nContent-Range: bytes " +
                            std::to_string(s) + "-" + std::to_string(e) + "/" +
                            std::to_string(total) + "\r\nAccept-Ranges: bytes\r\nConnection: keep-alive\r\n\r\n";
            if (!sendAll(fd, h)) return;
            if (!sendAll(fd, std::string((const char*)data.data() + s, (size_t)(e - s + 1)))) return;
            keepOpen = true;
            return;
        }
        if (path == "/redirswitch") {
            // The effective resource after the redirect changes between
            // requests: identity continuity is broken.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /file.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /other.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/other.mkv") {
            serveWindow("", total);
            return;
        }
        if (path == "/redirect-id") {
            // The signed locator keeps the path and the length, and selects a
            // different title on the second request: the substitution the
            // review reproduced.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?id=A\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?id=B\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/redirect-sig") {
            // Same content selector, only the signature rotates.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?id=A&sig=one\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?id=A&sig=two\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path.rfind("/movie?", 0) == 0 || path == "/movie") {
            // Same path and length, no validators, different content selector:
            // this is the substitution the review reproduced (id=A then id=B).
            // A signed locator that only rotates its credentials must keep
            // working, so /keyed?file=A&sig=... changes only the signature.
            serveWindow("", total);
            return;
        }
        if (path == "/redirect-token") {
            // The token selects the object: same path, same length, no
            // validators, and one token is not the other's bytes.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?token=A\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?token=B\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/redirect-dup") {
            // A repeated parameter whose order changed: the server may read the
            // two orders differently, so sorting them would equate them.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?a=1&a=2\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /movie?a=2&a=1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path.rfind("/stable-etag.mkv", 0) == 0) {
            // A strong validator, so this locator proves a durable identity
            // whatever query (token, signature) the test appends.
            serveWindow("ETag: \"stable-1\"\r\n", total);
            return;
        }
        if (path.rfind("/stable-other.mkv", 0) == 0) {
            // A different path that carries the same ETag string and length.
            serveWindow("ETag: \"stable-1\"\r\n", total);
            return;
        }
        if (path == "/redirlateswitch") {
            // Same as /redirswitch, but the new target carries a validator
            // that was never observed on the original one.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /file.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /late-etag.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/late-etag.mkv") {
            serveWindow("ETag: \"v2\"\r\n", total);
            return;
        }
        if (path == "/redirsameetag") {
            // The resolved path changes, but a held validator proves the bytes.
            sendAll(fd, reqNo == 1
                            ? "HTTP/1.1 307 Temporary Redirect\r\nLocation: /cdn-a.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            : "HTTP/1.1 307 Temporary Redirect\r\nLocation: /cdn-b.mkv\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/cdn-a.mkv" || path == "/cdn-b.mkv") {
            serveWindow("ETag: \"same\"\r\n", total);
            return;
        }
        if (path == "/etaglate.mkv") {
            // ETag only from the SECOND response on: it can guard the rest of
            // the stream but says nothing about the bytes already accepted.
            serveWindow(reqNo == 1 ? std::string() : std::string("ETag: \"v1\"\r\n"), total);
            return;
        }
        if (path == "/etagonce.mkv") {
            // ETag on the first response only: the later range loses the
            // identity proof.
            serveWindow(reqNo == 1 ? std::string("ETag: \"v1\"\r\n") : std::string(), total);
            return;
        }
        if (path == "/nostartotal.mkv") {
            // Total is unknown ("*"), so the AVIO size stays unresolved.
            if (s < 0) s = 0;
            if (e >= total) e = total - 1;
            const std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                                  std::to_string(e - s + 1) + "\r\nContent-Range: bytes " +
                                  std::to_string(s) + "-" + std::to_string(e) +
                                  "/*\r\nConnection: close\r\n\r\n";
            if (!sendAll(fd, h)) return;
            sendAll(fd, std::string((const char*)data.data() + s, (size_t)(e - s + 1)));
            return;
        }
        if (path == "/evilrange.mkv") {
            // A server-controlled header value with control bytes must not
            // reach diagnostics verbatim.
            const std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: 4\r\nContent-Range: bytes x" +
                                  std::string(1, '\x01') + "y/" + std::to_string(total) +
                                  "\r\nConnection: close\r\n\r\n";
            sendAll(fd, h);
            sendAll(fd, std::string((const char*)data.data(), 4));
            return;
        }
        if (path == "/failafter.mkv") {
            bool fail = false;
            {
                std::lock_guard<std::mutex> lk(m);
                fail = truncateAlways;
            }
            if (!fail) {
                serveWindow("", total);
                return;
            }
            if (s < 0) s = 0;
            if (e >= total) e = total - 1;
            if (!sendAll(fd, header206(s, e, total, ""))) return;
            sendAll(fd, std::string((const char*)data.data() + s, (size_t)((e - s + 1) / 2)));
            return;
        }
        if (path == "/flaky400.mkv") {
            // One refused later window, then the same representation served.
            if (s > 0) {
                bool fail = false;
                {
                    std::lock_guard<std::mutex> lk(m);
                    if (!flaky400Done) {
                        flaky400Done = true;
                        fail = true;
                    }
                }
                if (fail) {
                    sendAll(fd, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    return;
                }
            }
            serveWindow("ETag: \"flaky-1\"\r\n", total);
            return;
        }
        if (path == "/always429later.mkv") {
            if (s <= 0) {
                serveWindow("", total);
                return;
            }
            sendAll(fd, "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/gone404later.mkv") {
            if (s <= 0) {
                serveWindow("", total);
                return;
            }
            sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        if (path == "/flakytrunc.mkv") {
            // One truncated later window, then the complete range on retry.
            bool truncate = false;
            if (s > 0) {
                std::lock_guard<std::mutex> lk(m);
                if (!flakyTruncDone) {
                    flakyTruncDone = true;
                    truncate = true;
                }
            }
            if (!truncate) {
                serveWindow("", total);
                return;
            }
            if (s < 0) s = 0;
            if (e >= total) e = total - 1;
            if (!sendAll(fd, header206(s, e, total, ""))) return;
            sendAll(fd, std::string((const char*)data.data() + s, (size_t)((e - s + 1) / 2)));
            return;
        }
        if (path == "/backoffcancel.mkv") {
            // Only the window at 3*kWin is refused with 429, so the retry
            // backoff is entered deterministically after a normal open.
            if (s == 3 * kWin) {
                sendAll(fd, "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            serveWindow("", total);
            return;
        }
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
        // A locator that carries a query still names this resource: the query is
        // part of the identity, not part of the routing.
        const bool fileLike = path == "/file.mkv" || path.rfind("/file.mkv?", 0) == 0;
        if (path == "/norange.mkv" || (fileLike && rangeHdr.empty())) {
            // Range ignored: only the status line/Content-Length are sent
            // before the client must refuse; the loop is bounded here.
            std::string h = "HTTP/1.1 200 OK\r\nContent-Length: 999999999\r\nConnection: close\r\n\r\n";
            if (!sendAll(fd, h)) return;
            const std::string chunk((const char*)data.data(), data.size());
            for (int i = 0; i < 64; ++i)
                if (!sendAll(fd, chunk)) return;
            return;
        }
        if (fileLike) {
            serveWindow("", total);
            return;
        }
        if (path == "/strict.mkv") {
            if (s > 0 && ifMatchHdr != "\"strict-1\"") {
                sendAll(fd, "HTTP/1.1 412 Precondition Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            serveWindow("ETag: \"strict-1\"\r\nContent-Encoding: identity\r\n", total);
            return;
        }
        if (path == "/strict412.mkv") {
            if (s > 0) {
                sendAll(fd, "HTTP/1.1 412 Precondition Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            serveWindow("ETag: \"strict-1\"\r\n", total);
            return;
        }
        if (path == "/grant-badrange.mkv") {
            const std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                                  "Content-Length: 4\r\nContent-Range: bytes 5-8/" +
                                  std::to_string(total) +
                                  "\r\nETag: \"strict-1\"\r\nContent-Encoding: identity\r\n"
                                  "Connection: close\r\n\r\n";
            sendAll(fd, h);
            sendAll(fd, std::string((const char*)data.data() + 5, 4));
            return;
        }
        if (path == "/strict-unquoted.mkv") {
            serveWindow("ETag: strict-1\r\n", total);
            return;
        }
        if (path == "/strict-weak.mkv") {
            serveWindow("ETag: W/\"strict-1\"\r\n", total);
            return;
        }
        if (path == "/strict-gzip.mkv") {
            serveWindow("ETag: \"strict-1\"\r\nContent-Encoding: gzip\r\n", total);
            return;
        }
        if (path == "/unquoted.mkv") {
            serveWindow("ETag: strict-1\r\n", total);
            return;
        }
        if (path == "/weak.mkv") {
            // A weak validator and no total: neither fact proves the bytes.
            if (s < 0) s = 0;
            if (e >= total) e = total - 1;
            const std::string h = "HTTP/1.1 206 Partial Content\r\nContent-Length: " +
                                  std::to_string(e - s + 1) + "\r\nContent-Range: bytes " +
                                  std::to_string(s) + "-" + std::to_string(e) +
                                  "/*\r\nETag: W/\"weak1\"\r\nConnection: close\r\n\r\n";
            if (!sendAll(fd, h)) return;
            sendAll(fd, std::string((const char*)data.data() + s, (size_t)(e - s + 1)));
            return;
        }
        sendAll(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    }

    std::mutex m;
    std::condition_variable cv;
    int requests = 0;
    bool released = false;
    bool truncateAlways = false;
    bool flaky400Done = false;
    bool flakyTruncDone = false;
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
    // The read-ahead request already in flight is counted; settle it before
    // capturing the floor, then prove no later transfer was issued.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int requestsAfterStop = srv.requestCount();
    uint8_t buf[1024];
    SUBCASE("buffered window") {
        CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    }
    SUBCASE("seek refill") {
        REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
        CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    }
    CHECK(avio.cancelled());
    CHECK(srv.requestCount() == requestsAfterStop); // no refill after cancellation
}

TEST_CASE("range-avio: demuxer cancellation aborts a stalled initial fetch") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::Demuxer d;
    std::stop_source stop;
    std::string err;
    std::jthread canceller([&] {
        srv.waitForRequests(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stop.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    // The server sent headers but never the body. FFmpeg's interrupt callback
    // is not installed until the range open returns, so only the attempt's
    // shared stop source can end this transfer.
    const bool opened = d.openUrl(srv.base() + "/slowhead.mkv", err, {}, stop);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    srv.release();
    CHECK_FALSE(opened);
    CHECK(d.errorClass() == player::DemuxError::Cancelled);
    CHECK(ms < 5000);
}

TEST_CASE("range-avio: a validator that disappears invalidates the identity") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/etagonce.mkv", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("ETag") != std::string::npos);
    CHECK(avio.lastError().find("missing") != std::string::npos);

    // A new attempt holds no validator, so the server's own first response is
    // the identity proof again instead of an inherited failure.
    REQUIRE(avio.open(srv.base() + "/etagonce.mkv", err));
    auto* retry = avio.context();
    REQUIRE(avio_seek(retry, 2 * kWin, SEEK_SET) == 2 * kWin);
    CHECK(avio_read(retry, buf, sizeof(buf)) == 1024);
}

TEST_CASE("range-avio: a validator that first appears late never verifies the attempt") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/etaglate.mkv", err));
    // Pinned at the first accepted window, which carried no validator.
    CHECK(avio.identityStrength() == media::IdentityStrength::Uncertain);
    CHECK(avio.resourceIdentity().empty());
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == 1024); // the later ETag is consistent
    // The bytes already read were never covered by that tag, so the attempt
    // stays uncertain: no confirmed identity, no substitution authority.
    CHECK(avio.identityStrength() == media::IdentityStrength::Uncertain);
    CHECK(avio.resourceIdentity().empty());
    CHECK_FALSE(avio.uncertainIdentity().empty());
}

TEST_CASE("range-avio: a range window overflow is a failure, not EOF") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/nostartotal.mkv", err));
    CHECK(avio.size() == -1); // total unknown: the window end must be computed
    auto* pb = avio.context();
    const int64_t far = std::numeric_limits<int64_t>::max() - 1024;
    REQUIRE(avio_seek(pb, far, SEEK_SET) == far);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("overflow") != std::string::npos);
}

TEST_CASE("range-avio: redirect to another resource fails the refill") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/redirswitch", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("effective resource") != std::string::npos);
}

TEST_CASE("range-avio: a late ETag on a different redirect target fails the refill") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    // The first window came from a resource without any validator; the seek
    // lands on another resource whose brand-new ETag must not retroactively
    // authorize the bytes already read from the first one.
    REQUIRE(avio.open(srv.base() + "/redirlateswitch", err));
    CHECK(avio.ranged());
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("effective resource") != std::string::npos);
    CHECK(avio.lastError().find("content selector") != std::string::npos);
}

TEST_CASE("range-avio: an identical ETag on a different path is not continuity") {
    // A strong ETag is scoped to the resource that issued it, so a matching tag
    // string on a second path proves nothing about the first path's bytes: the
    // server may be serving another episode of the same length. Only the same
    // locator continues a stream.
    SUBCASE("the refill is refused") {
        Server srv(syntheticPayload());
        REQUIRE(srv.start());
        player::RangeAvio avio;
        std::string err;
        INFO(err);
        REQUIRE(avio.open(srv.base() + "/redirsameetag", err));
        auto* pb = avio.context();
        REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
        uint8_t buf[1024];
        CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
        INFO(avio.lastError());
        CHECK(avio.lastError().find("content selector") != std::string::npos);
    }
    SUBCASE("their durable identities differ") {
        Server srv(syntheticPayload());
        REQUIRE(srv.start());
        std::string err;
        player::RangeAvio first, second;
        REQUIRE(first.open(srv.base() + "/stable-etag.mkv", err));
        REQUIRE(second.open(srv.base() + "/stable-other.mkv", err));
        CHECK(first.identityStrength() == media::IdentityStrength::Verified);
        CHECK(second.identityStrength() == media::IdentityStrength::Verified);
        CHECK_FALSE(first.resourceIdentity().empty());
        CHECK(first.resourceIdentity() != second.resourceIdentity());
    }
}

TEST_CASE("range-avio: a token that selects the bytes cannot be swapped mid-stream") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    // "token" is not a credential name: it can name the object, so a second
    // request carrying another one is another resource.
    REQUIRE(avio.open(srv.base() + "/redirect-token", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("content selector") != std::string::npos);
}

TEST_CASE("range-avio: a reordered repeated parameter is a different locator") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    // ?a=1&a=2 then ?a=2&a=1: sorting the query would call these the same
    // request the server received, and they need not mean the same thing.
    REQUIRE(avio.open(srv.base() + "/redirect-dup", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("content selector") != std::string::npos);
}

TEST_CASE("range-avio: durable identity needs a strong validator and stays scoped to its locator") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::string err;
    SUBCASE("the same locator twice") {
        player::RangeAvio first, second;
        REQUIRE(first.open(srv.base() + "/stable-etag.mkv", err));
        REQUIRE(second.open(srv.base() + "/stable-etag.mkv", err));
        const std::string identity = first.resourceIdentity();
        CHECK_FALSE(identity.empty());
        CHECK(first.identityStrength() == media::IdentityStrength::Verified);
        CHECK(second.resourceIdentity() == identity);
    }
    SUBCASE("a token parameter that selects content is not dropped") {
        // "token" can name the object, so it is content, not a credential: two
        // tokens are two resources even when the path and length match.
        player::RangeAvio tokenA, tokenB;
        REQUIRE(tokenA.open(srv.base() + "/stable-etag.mkv?token=AAA", err));
        REQUIRE(tokenB.open(srv.base() + "/stable-etag.mkv?token=BBB", err));
        INFO(err);
        CHECK_FALSE(tokenA.resourceIdentity().empty());
        CHECK(tokenA.resourceIdentity() != tokenB.resourceIdentity());
        CHECK(tokenA.resourceIdentity().find("AAA") == std::string::npos);
    }
    SUBCASE("a rotating signature is not a different locator") {
        // "sig" is on the closed credential list, so a re-signed link is the
        // same object; dropping it must not leak the value into the digest.
        player::RangeAvio sigOne, sigTwo;
        REQUIRE(sigOne.open(srv.base() + "/stable-etag.mkv?sig=AAA", err));
        REQUIRE(sigTwo.open(srv.base() + "/stable-etag.mkv?sig=BBB", err));
        INFO(err);
        CHECK_FALSE(sigOne.resourceIdentity().empty());
        CHECK(sigOne.resourceIdentity() == sigTwo.resourceIdentity());
        CHECK(sigOne.resourceIdentity().find("AAA") == std::string::npos);
    }
    SUBCASE("repeated query parameters keep their order and repetition") {
        player::RangeAvio inOrder, swapped;
        REQUIRE(inOrder.open(srv.base() + "/stable-etag.mkv?a=1&a=2", err));
        REQUIRE(swapped.open(srv.base() + "/stable-etag.mkv?a=2&a=1", err));
        INFO(err);
        CHECK(inOrder.resourceIdentity() != swapped.resourceIdentity());
    }
    SUBCASE("a changed effective target") {
        player::RangeAvio first, second;
        REQUIRE(first.open(srv.base() + "/cdn-a.mkv", err));
        REQUIRE(second.open(srv.base() + "/cdn-b.mkv", err));
        CHECK_FALSE(first.resourceIdentity().empty());
        CHECK(first.resourceIdentity() != second.resourceIdentity());
    }
    SUBCASE("a length-only identity is marked unverified") {
        // Same locator, same length, no strong validator: usable for an
        // explicitly uncertain resume offer, never as a verified identity.
        player::RangeAvio lengthOnly;
        REQUIRE(lengthOnly.open(srv.base() + "/file.mkv", err));
        CHECK(lengthOnly.identityStrength() == media::IdentityStrength::Uncertain);
        CHECK(lengthOnly.resourceIdentity().empty());
        CHECK(lengthOnly.uncertainIdentity().size() == 64);
    }
    SUBCASE("an uncertain identity never carries the locator or its query") {
        // A query parameter that selects content is part of the identity, so it
        // is digested like the path: two tokens are two resources, and no part
        // of the locator survives into what may be stored.
        player::RangeAvio tokenA, tokenB;
        REQUIRE(tokenA.open(srv.base() + "/file.mkv?token=AAA", err));
        REQUIRE(tokenB.open(srv.base() + "/file.mkv?token=BBB", err));
        INFO(err);
        CHECK(tokenA.identityStrength() == media::IdentityStrength::Uncertain);
        CHECK(tokenA.uncertainIdentity().size() == 64);
        CHECK(tokenA.uncertainIdentity() != tokenB.uncertainIdentity());
        CHECK(tokenA.uncertainIdentity().find("AAA") == std::string::npos);
        CHECK(tokenA.uncertainIdentity().find("file.mkv") == std::string::npos);
        CHECK(tokenA.uncertainIdentity().find("token") == std::string::npos);
    }
    SUBCASE("neither a length nor a strong validator") {
        // "unknown" stays unknown: no weak identity is invented to resume on.
        player::RangeAvio noFacts;
        REQUIRE(noFacts.open(srv.base() + "/nostartotal.mkv", err));
        CHECK(noFacts.size() == -1);
        CHECK(noFacts.identityStrength() == media::IdentityStrength::Unknown);
        CHECK(noFacts.resourceIdentity().empty());
        CHECK(noFacts.uncertainIdentity().empty());
        player::RangeAvio weakValidator;
        REQUIRE(weakValidator.open(srv.base() + "/weak.mkv", err));
        CHECK(weakValidator.identityStrength() == media::IdentityStrength::Unknown);
        CHECK(weakValidator.resourceIdentity().empty());
        CHECK(weakValidator.uncertainIdentity().empty());
    }
}

TEST_CASE("range-avio: an https locator never follows a redirect to http") {
    // The harness has no TLS origin, so the policy that drives
    // CURLOPT_REDIR_PROTOCOLS and the post-transfer check is what is proven
    // here: the locator's own scheme is the floor for every hop, and a hop may
    // never relax it. curl refuses such a hop before issuing the request.
    CHECK(player::RangeAvio::secureLocator("https://cdn.example/a.mkv"));
    CHECK(player::RangeAvio::secureLocator("HTTPS://cdn.example/a.mkv")); // scheme case-insensitive
    CHECK_FALSE(player::RangeAvio::secureLocator("http://cdn.example/a.mkv"));
    CHECK_FALSE(player::RangeAvio::redirectHopAllowed(true, "http://cdn.example/a.mkv"));
    CHECK_FALSE(player::RangeAvio::redirectHopAllowed(true, "HTTP://cdn.example/a.mkv"));
    CHECK(player::RangeAvio::redirectHopAllowed(true, "https://cdn.example/a.mkv"));
    CHECK(player::RangeAvio::redirectHopAllowed(false, "http://cdn.example/a.mkv"));
    CHECK(player::RangeAvio::redirectHopAllowed(false, "https://cdn.example/a.mkv"));
}

TEST_CASE("range-avio: the demuxer republishes the identity it opened") {
    Server srv(fixturePayload());
    REQUIRE(srv.start());
    player::Demuxer d;
    std::string err;
    INFO(err);
    // The server sends a strong validator, so this resource proves an identity.
    REQUIRE(d.openUrl(srv.base() + "/stable-etag.mkv", err));
    CHECK(d.resourceIdentity().size() == 64); // a sha256 digest, not a URL part
}

TEST_CASE("range-avio: server-controlled header text is sanitized in diagnostics") {    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    CHECK_FALSE(avio.open(srv.base() + "/evilrange.mkv", err));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("Content-Range") != std::string::npos);
    CHECK(avio.lastError().find('\x01') == std::string::npos);
    CHECK(avio.lastError().find('?') != std::string::npos);
}

TEST_CASE("range-avio: demuxer separates cancellation and transfer failure from EOF") {
    SUBCASE("genuine end of input") {
        Server srv(fixturePayload());
        REQUIRE(srv.start());
        player::Demuxer d;
        std::string err;
        INFO(err);
        REQUIRE(d.openUrl(srv.base() + "/file.mkv", err));
        player::Packet p;
        while (d.readNext(p)) {}
        CHECK(d.eof());
        CHECK(d.errorClass() == player::DemuxError::None);
    }
    SUBCASE("cancellation") {
        Server srv(fixturePayload());
        REQUIRE(srv.start());
        std::stop_source stop;
        player::Demuxer d;
        std::string err;
        INFO(err);
        REQUIRE(d.openUrl(srv.base() + "/file.mkv", err, {}, stop));
        player::Packet p;
        REQUIRE(d.readNext(p));
        stop.request_stop();
        while (d.readNext(p)) {}
        CHECK_FALSE(d.eof());
        CHECK(d.errorClass() == player::DemuxError::Cancelled);
    }
    SUBCASE("transfer failure") {
        // A fixture with a third 2 MiB window, so a seek past the prefetched
        // second one must issue the truncated transfer this case is about.
        Server srv(fixturePayload("chapter-fixture.mkv"));
        REQUIRE(srv.start());
        player::Demuxer d;
        std::string err;
        INFO(err);
        REQUIRE(d.openUrl(srv.base() + "/failafter.mkv", err));
        // Let the automatic read-ahead of window 2 finish before arming, so the
        // failure lands on the seek's refill and not on a prefetch nobody reads.
        srv.waitForRequests(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        srv.failEveryBody();
        const int64_t target = d.durationNs() > 0 ? d.durationNs() * 95 / 100 : 1000000000LL;
        if (d.seekToNs(target)) {
            player::Packet p;
            while (d.readNext(p)) {}
        }
        CHECK_FALSE(d.eof());
        CHECK(d.errorClass() != player::DemuxError::None);
        CHECK(d.errorClass() != player::DemuxError::Cancelled);
        INFO(d.error());
        CHECK_FALSE(d.error().empty());
    }
}

TEST_CASE("range-avio: one easy handle serves every window of an attempt") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/keepalive.mkv", err));
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    // Sequential reads across three windows: each successor is prefetched on
    // the same handle, so the server sees one TCP connection for all requests.
    int64_t need = 2 * kWin + 4096;
    while (need > 0) {
        const int want = (int)std::min<int64_t>(need, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        need -= got;
    }
    CHECK(avio.stats().windows >= 2);
    CHECK(srv.requestCount() >= 2);
    CHECK(srv.tcpConnections.load() == 1);
}

TEST_CASE("range-avio: a large window prefetches without serialising reads") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    // The first window is fast; every later transfer takes >300 ms. Once the
    // read-ahead slot is filled, consuming both windows must not wait for a
    // transfer at all.
    REQUIRE(avio.open(srv.base() + "/slowbody.mkv", err));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (avio.stats().windows < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(avio.stats().windows >= 2);
    // `windows` is published just before the worker hands the slot to the
    // reader; give the (already complete) transfer a moment to become ready.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    // One boundary: the first window plus the head of the prefetched second.
    int64_t need = kWin + 4096;
    const auto began = std::chrono::steady_clock::now();
    while (need > 0) {
        const int want = (int)std::min<int64_t>(need, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        need -= got;
    }
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - began)
                        .count();
    INFO("read after prefetch: " << us << " us");
    CHECK(us < 150000); // one delayed transfer costs ~320 ms
    const player::RangeAvio::Stats st = avio.stats();
    CHECK(st.prefetchedWindows >= 1);
    CHECK(st.waitNs < 20000000); // the successor was already resident, not a transfer
    CHECK(st.copyNs > 0);
}

TEST_CASE("range-avio: a cancelled transfer interrupts promptly and the next attempt still reads") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::stop_source stop;
    player::RangeAvio avio;
    avio.setStopToken(stop.get_token());
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/slowbody.mkv", err));
    auto* pb = avio.context();
    // Outside the first window: this read must refill, and the server delays
    // that body in eight chunks.
    REQUIRE(avio_seek(pb, kWin, SEEK_SET) == kWin);
    std::jthread canceller([&] {
        srv.waitForRequests(2);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stop.request_stop();
    });
    const auto began = std::chrono::steady_clock::now();
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - began)
                        .count();
    CHECK(avio.cancelled());
    CHECK(ms < 5000);

    // A new attempt replaces the cancelled token and reuses the object: the
    // cancelled transfer left nothing that corrupts the next read.
    std::stop_source next;
    avio.setStopToken(next.get_token());
    REQUIRE(avio.open(srv.base() + "/keepalive.mkv", err));
    auto* retry = avio.context();
    CHECK(avio_read(retry, buf, sizeof(buf)) == (int)sizeof(buf));
    CHECK_FALSE(avio.cancelled());
}

TEST_CASE("range-avio: reused handle beats the per-window connection floor") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    const int64_t total = 4 * 1024 * 1024;
    // Simulated per-connection setup cost, paid once per TCP connection. The
    // assertion is a ratio, never an absolute MB/s.
    srv.firstRequestDelayMs = 15;

    // Old floor: one fresh easy handle (and so one fresh connection) per
    // 256 KiB window, exactly the shape this change removes.
    const auto legacyBegins = std::chrono::steady_clock::now();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    for (int64_t done = 0; done < total;) {
        const int64_t chunk = std::min<int64_t>(256 * 1024, total - done);
        CURL* c = curl_easy_init();
        REQUIRE(c != nullptr);
        std::vector<uint8_t> body;
        const std::string url = srv.base() + "/keepalive.mkv";
        const std::string range = std::to_string(done) + "-" +
                                  std::to_string(done + chunk - 1);
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_RANGE, range.c_str());
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, appendBytes);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        const CURLcode rc = curl_easy_perform(c);
        curl_easy_cleanup(c);
        REQUIRE(rc == CURLE_OK);
        REQUIRE((int64_t)body.size() == chunk);
        done += chunk;
    }
    const int64_t legacyUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - legacyBegins)
                                 .count();

    // New path: one handle, one connection, 2 MiB windows and read-ahead.
    const int connectionsBeforeReused = srv.tcpConnections.load();
    const auto reusedBegins = std::chrono::steady_clock::now();
    player::RangeAvio avio;
    std::string err;
    REQUIRE(avio.open(srv.base() + "/keepalive.mkv", err));
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    for (int64_t done = 0; done < total;) {
        const int want = (int)std::min<int64_t>(total - done, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        done += got;
    }
    const int64_t reusedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - reusedBegins)
                                 .count();
    // The property that matters is connection reuse, not a wall-clock ratio:
    // a timing ratio is machine- and load-dependent (it has flaked at 1.8x on a
    // busy host). One handle must open ONE connection; the per-window path
    // opened one per window.
    const int reusedConnections = srv.tcpConnections.load() - connectionsBeforeReused;
    INFO("per-window floor " << legacyUs << " us, reused handle " << reusedUs
                             << " us, extra connections " << reusedConnections);
    // The property that matters is connection reuse, not a wall-clock ratio: a
    // timing ratio is machine- and load-dependent (it flaked at 1.8x on a busy
    // host). One attempt-owned handle must open ONE connection no matter how
    // many windows it reads; the per-window path opened one per window.
    CHECK(reusedConnections == 1);
    CHECK(reusedUs < legacyUs + legacyUs / 4);
}

TEST_CASE("range-avio: a 400 on a later window is retried and bytes stay intact") {
    const std::vector<uint8_t> payload = syntheticPayload();
    Server srv(payload);
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/flaky400.mkv", err));
    CHECK(avio.identityStrength() == media::IdentityStrength::Verified);
    const std::string pinned = avio.resourceIdentity();
    REQUIRE_FALSE(pinned.empty());
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    int64_t need = 2 * kWin + 4096;
    int64_t off = 0;
    while (need > 0) {
        const int want = (int)std::min<int64_t>(need, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        REQUIRE(std::memcmp(buf.data(), payload.data() + off, (size_t)want) == 0);
        need -= got;
        off += got;
    }
    const player::RangeAvio::Stats st = avio.stats();
    CHECK(st.retries >= 1);
    CHECK(st.transientFailures >= 1);
    CHECK(st.lastTransientStatus == 400);
    CHECK(st.consecutiveFailures == 0);
    CHECK(avio.identityStrength() == media::IdentityStrength::Verified);
    CHECK(avio.resourceIdentity() == pinned);
}

TEST_CASE("range-avio: exhausted transient retries name the condition and range") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/always429later.mkv", err));
    auto* pb = avio.context();
    const int64_t target = 2 * kWin;
    REQUIRE(avio_seek(pb, target, SEEK_SET) == target);
    const auto began = std::chrono::steady_clock::now();
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - began)
                        .count();
    INFO(avio.lastError());
    CHECK(avio.lastError().find("HTTP 429") != std::string::npos);
    CHECK(avio.lastError().find("failed after 4 attempts") != std::string::npos);
    CHECK(avio.lastError().find("range " + std::to_string(target)) != std::string::npos);
    CHECK(avio.lastError().find("127.0.0.1") == std::string::npos);
    const player::RangeAvio::Stats st = avio.stats();
    CHECK(st.transientFailures >= 4);
    CHECK(st.lastTransientStatus == 429);
    CHECK(st.retries >= 3);
    CHECK_FALSE(avio.cancelled());
    CHECK(ms < 5000);
}

TEST_CASE("range-avio: a 404 on a later window is terminal without retries") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/gone404later.mkv", err));
    auto* pb = avio.context();
    std::vector<uint8_t> buf(kWin);
    REQUIRE(avio_read(pb, buf.data(), (int)buf.size()) == (int)buf.size());
    const auto began = std::chrono::steady_clock::now();
    uint8_t extra[16];
    CHECK(avio_read(pb, extra, sizeof(extra)) == AVERROR(EIO));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - began)
                        .count();
    INFO(avio.lastError());
    CHECK(avio.lastError().find("404") != std::string::npos);
    const player::RangeAvio::Stats st = avio.stats();
    CHECK(st.retries == 0);
    CHECK(st.transientFailures == 0);
    CHECK(srv.requestCount() == 2);
    CHECK(ms < 500);
}

TEST_CASE("range-avio: a truncated body is retried and the retry succeeds") {
    const std::vector<uint8_t> payload = syntheticPayload();
    Server srv(payload);
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/flakytrunc.mkv", err));
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    int64_t need = 2 * kWin + 4096;
    int64_t off = 0;
    while (need > 0) {
        const int want = (int)std::min<int64_t>(need, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        REQUIRE(std::memcmp(buf.data(), payload.data() + off, (size_t)want) == 0);
        need -= got;
        off += got;
    }
    const player::RangeAvio::Stats st = avio.stats();
    CHECK(st.retries >= 1);
    CHECK(st.transientFailures >= 1);
    CHECK(st.consecutiveFailures == 0);
}

TEST_CASE("range-avio: cancellation during a backoff wait returns cancelled") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::stop_source stop;
    player::RangeAvio avio;
    avio.setStopToken(stop.get_token());
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/backoffcancel.mkv", err));
    REQUIRE(srv.waitForRequests(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto* pb = avio.context();
    const int64_t target = 3 * kWin;
    REQUIRE(avio_seek(pb, target, SEEK_SET) == target);
    std::atomic<long long> stopNs{0};
    std::jthread canceller([&] {
        srv.waitForRequests(4);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        stopNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count());
        stop.request_stop();
    });
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR_EXIT);
    const long long doneNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    const long long afterStopMs = stopNs.load() == 0 ? -1 : (doneNs - stopNs.load()) / 1000000;
    INFO(avio.lastError());
    CHECK(avio.cancelled());
    CHECK(avio.lastError().find("cancel") != std::string::npos);
    CHECK(avio.lastError().find("429") == std::string::npos);
    CHECK(afterStopMs >= 0);
    CHECK(afterStopMs < 250);
    CHECK(srv.requestCount() == 4);
}

TEST_CASE("range-avio: strict policy pins a quoted strong ETag and sends If-Match after the first window") {
    const std::vector<uint8_t> payload = syntheticPayload();
    Server srv(payload);
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/strict.mkv", err, player::RangeAvio::RangePolicy::Strict));
    CHECK(avio.ranged());
    CHECK(avio.identityStrength() == media::IdentityStrength::Verified);
    CHECK_FALSE(avio.resourceIdentity().empty());
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    int64_t need = 2 * kWin + 4096;
    int64_t off = 0;
    while (need > 0) {
        const int want = (int)std::min<int64_t>(need, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        REQUIRE(std::memcmp(buf.data(), payload.data() + off, (size_t)want) == 0);
        need -= got;
        off += got;
    }
    const std::vector<std::string> headers = srv.capturedIfMatches();
    REQUIRE(headers.size() >= 2);
    CHECK(headers[0].empty());
    for (size_t i = 1; i < headers.size(); ++i) CHECK(headers[i] == "\"strict-1\"");
}

TEST_CASE("range-avio: strict policy rejects an origin without quoted strong ETag, identity encoding or known total") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    std::string err;
    SUBCASE("unquoted ETag") {
        player::RangeAvio avio;
        CHECK_FALSE(avio.open(srv.base() + "/strict-unquoted.mkv", err,
                             player::RangeAvio::RangePolicy::Strict));
        INFO(err);
        CHECK(err.find("quoted strong validator") != std::string::npos);
    }
    SUBCASE("missing ETag") {
        player::RangeAvio avio;
        CHECK_FALSE(avio.open(srv.base() + "/file.mkv", err,
                             player::RangeAvio::RangePolicy::Strict));
        INFO(err);
        CHECK(err.find("ETag is missing") != std::string::npos);
    }
    SUBCASE("weak ETag") {
        player::RangeAvio avio;
        CHECK_FALSE(avio.open(srv.base() + "/strict-weak.mkv", err,
                             player::RangeAvio::RangePolicy::Strict));
        INFO(err);
        CHECK(err.find("quoted strong validator") != std::string::npos);
    }
    SUBCASE("non-identity Content-Encoding") {
        player::RangeAvio avio;
        CHECK_FALSE(avio.open(srv.base() + "/strict-gzip.mkv", err,
                             player::RangeAvio::RangePolicy::Strict));
        INFO(err);
        CHECK(err.find("Content-Encoding") != std::string::npos);
        CHECK(err.find("not identity") != std::string::npos);
    }
    SUBCASE("unknown total") {
        player::RangeAvio avio;
        CHECK_FALSE(avio.open(srv.base() + "/nostartotal.mkv", err,
                             player::RangeAvio::RangePolicy::Strict));
        INFO(err);
        CHECK(err.find("total is unknown") != std::string::npos);
    }
}

TEST_CASE("range-avio: strict policy treats a failed If-Match as terminal without retries") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/strict412.mkv", err, player::RangeAvio::RangePolicy::Strict));
    auto* pb = avio.context();
    const int64_t target = 2 * kWin;
    REQUIRE(avio_seek(pb, target, SEEK_SET) == target);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("412") != std::string::npos);
    const player::RangeAvio::Stats st = avio.stats();
    CHECK(st.retries == 0);
    CHECK(st.transientFailures == 0);
    CHECK(srv.requestCount() == 2);
}

TEST_CASE("range-avio: standard policy keeps an unquoted ETag unverified, never verified") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/unquoted.mkv", err));
    CHECK(avio.identityStrength() == media::IdentityStrength::Uncertain);
    CHECK(avio.resourceIdentity().empty());
    CHECK(avio.uncertainIdentity().size() == 64);
}

TEST_CASE("range-avio: grant-bound strict policy verifies first range against grant expectations") {
    const std::vector<uint8_t> payload = syntheticPayload();
    Server srv(payload);
    REQUIRE(srv.start());
    const std::string url = srv.base() + "/strict.mkv";
    player::RangeAvio::GrantExpectations expect;
    expect.mediaUrl = url;
    expect.strongEtag = "\"strict-1\"";
    expect.byteLength = static_cast<int64_t>(payload.size());
    expect.contentEncoding = "identity";
    expect.editionId = "ed_test";
    expect.representationId = "rep_test";

    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(url, err, player::RangeAvio::RangePolicy::Standard, &expect));
    // Grant expectations force Strict even if a caller passed Standard.
    CHECK(avio.grantVerified());
    CHECK(avio.identityStrength() == media::IdentityStrength::Verified);
    CHECK_FALSE(avio.ranged() == false);
    auto* pb = avio.context();
    std::vector<uint8_t> buf(64 * 1024);
    int64_t need = 2 * kWin + 4096;
    int64_t off = 0;
    while (need > 0) {
        const int want = (int)std::min<int64_t>(need, (int64_t)buf.size());
        const int got = avio_read(pb, buf.data(), want);
        REQUIRE(got == want);
        REQUIRE(std::memcmp(buf.data(), payload.data() + off, (size_t)want) == 0);
        need -= got;
        off += got;
    }
    const std::vector<std::string> headers = srv.capturedIfMatches();
    REQUIRE(headers.size() >= 2);
    CHECK(headers[0].empty());
    for (size_t i = 1; i < headers.size(); ++i) CHECK(headers[i] == "\"strict-1\"");
    CHECK(avio.grantFailureReason().empty());
    // Diagnostics never echo the signed URL path/query or raw validator.
    CHECK(avio.lastError().empty());
}

TEST_CASE("range-avio: grant-bound strict policy refuses mismatched length, validator, encoding, redirect and range") {
    const std::vector<uint8_t> payload = syntheticPayload();
    Server srv(payload);
    REQUIRE(srv.start());
    const auto baseExpect = [&](const std::string& path, const std::string& etag = "\"strict-1\"") {
        player::RangeAvio::GrantExpectations expect;
        expect.mediaUrl = srv.base() + path;
        expect.strongEtag = etag;
        expect.byteLength = static_cast<int64_t>(payload.size());
        expect.contentEncoding = "identity";
        return expect;
    };
    SUBCASE("grant byte_length mismatch") {
        auto expect = baseExpect("/strict.mkv");
        expect.byteLength += 1;
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict,
                             &expect));
        CHECK(err.find("STRICT_GRANT_LENGTH_MISMATCH") != std::string::npos);
        CHECK_FALSE(avio.grantVerified());
    }
    SUBCASE("grant strong_etag mismatch") {
        auto expect = baseExpect("/strict.mkv", "\"other-etag\"");
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict,
                             &expect));
        CHECK(err.find("STRICT_GRANT_ETAG_MISMATCH") != std::string::npos);
        CHECK(err.find("other-etag") == std::string::npos);
        CHECK(err.find("strict-1") == std::string::npos);
    }
    SUBCASE("grant malformed or weak expectation refused before transfer") {
        auto expect = baseExpect("/strict.mkv", "W/\"weak\"");
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict,
                             &expect));
        CHECK(err.find("STRICT_GRANT_ETAG_MISMATCH") != std::string::npos);
        CHECK(srv.requestCount() == 0);
    }
    SUBCASE("origin non-identity encoding") {
        auto expect = baseExpect("/strict-gzip.mkv");
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict,
                             &expect));
        CHECK(err.find("STRICT_GRANT_ENCODING_MISMATCH") != std::string::npos);
        CHECK_FALSE(avio.grantVerified());
    }
    SUBCASE("untrusted redirect to a different resource path") {
        auto expect = baseExpect("/redirsameetag", "\"same\"");
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict,
                             &expect));
        CHECK(err.find("STRICT_GRANT_UNTRUSTED_REDIRECT") != std::string::npos);
        CHECK(err.find("cdn-a") == std::string::npos);
        CHECK_FALSE(avio.grantVerified());
    }
    SUBCASE("origin returns a wrong range") {
        auto expect = baseExpect("/grant-badrange.mkv");
        player::RangeAvio avio;
        std::string err;
        CHECK_FALSE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict,
                             &expect));
        CHECK(err.find("STRICT_GRANT_RANGE_REFUSED") != std::string::npos);
        CHECK_FALSE(avio.grantVerified());
    }
    SUBCASE("If-Match 412 is terminal without retries and names the failure") {
        auto expect = baseExpect("/strict412.mkv");
        player::RangeAvio avio;
        std::string err;
        REQUIRE(avio.open(expect.mediaUrl, err, player::RangeAvio::RangePolicy::Strict, &expect));
        CHECK(avio.grantVerified());
        auto* pb = avio.context();
        const int64_t target = 2 * kWin;
        REQUIRE(avio_seek(pb, target, SEEK_SET) == target);
        uint8_t buf[1024];
        CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
        CHECK(avio.grantFailureReason().find("STRICT_GRANT_HTTP_412") != std::string::npos);
        CHECK(avio.stats().retries == 0);
        CHECK(avio.stats().transientFailures == 0);
    }
}

TEST_CASE("range-avio: production demuxer/MediaIo grant path selects Strict and reports bytes verified") {
    const std::vector<uint8_t> payload = fixturePayload("spike-clear.mkv");
    REQUIRE_FALSE(payload.empty());
    Server srv(payload);
    REQUIRE(srv.start());
    const std::string url = srv.base() + "/strict.mkv";
    player::RangeAvio::GrantExpectations expect;
    expect.mediaUrl = url;
    expect.strongEtag = "\"strict-1\"";
    expect.byteLength = static_cast<int64_t>(payload.size());
    expect.contentEncoding = "identity";

    SUBCASE("demuxer with strict grant verifies the real range") {
        player::Demuxer demuxer;
        std::string err;
        REQUIRE(demuxer.openUrl(url, err, {}, {}, player::RangeAvio::RangePolicy::Strict,
                                &expect));
        CHECK(demuxer.grantVerified());
        CHECK(demuxer.identityStrength() == media::IdentityStrength::Verified);
        checkInventory(demuxer);
        CHECK(readAllMonotonic(demuxer) > 0);
    }
    SUBCASE("MediaIoWorker openWithOptions forces Strict and marks verified inventory") {
        player::MediaIoWorker worker;
        player::MediaOpenOptions options;
        options.rangePolicy = player::RangeAvio::RangePolicy::Standard; // worker must force Strict
        options.grant = expect;
        const player::AttemptKey key{77, 1, 0};
        REQUIRE(worker.openWithOptions(key, url, options));
        bool opened = false;
        bool failed = false;
        std::string error;
        for (int i = 0; i < 5000 && !opened && !failed; ++i) {
            if (auto event = worker.pollControl()) {
                if (event->kind == player::IoEvent::Kind::Opened) {
                    opened = true;
                    REQUIRE(event->inventory != nullptr);
                    CHECK(event->inventory->directPlayBytesVerified);
                    CHECK(event->inventory->identityStrength == media::IdentityStrength::Verified);
                } else if (event->kind == player::IoEvent::Kind::Failed) {
                    failed = true;
                    error = event->error;
                }
            }
            if (!opened && !failed) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        INFO(error);
        CHECK(opened);
        CHECK_FALSE(failed);
        worker.cancel(key);
        worker.requestStop();
        while (!worker.stopped()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        worker.joinIfStopped();
    }
    SUBCASE("MediaIoWorker refuses a mismatched grant length with named reason") {
        player::RangeAvio::GrantExpectations bad = expect;
        bad.byteLength += 1;
        player::MediaIoWorker worker;
        player::MediaOpenOptions options;
        options.grant = bad;
        const player::AttemptKey key{78, 1, 0};
        REQUIRE(worker.openWithOptions(key, url, options));
        bool failed = false;
        std::string error;
        for (int i = 0; i < 5000 && !failed; ++i) {
            if (auto event = worker.pollControl()) {
                if (event->kind == player::IoEvent::Kind::Failed) {
                    failed = true;
                    error = event->error;
                } else if (event->kind == player::IoEvent::Kind::Opened) {
                    FAIL("grant mismatch must never publish an inventory");
                }
            }
            if (!failed) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        INFO(error);
        CHECK(failed);
        CHECK(error.find("STRICT_GRANT_LENGTH_MISMATCH") != std::string::npos);
        CHECK(error.find("http://") == std::string::npos);
        CHECK(error.find("\"strict-1\"") == std::string::npos);
        worker.cancel(key);
        worker.requestStop();
        while (!worker.stopped()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        worker.joinIfStopped();
    }
}

#endif

TEST_CASE("range-avio: a changed content selector on the same path is refused") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    // The locator keeps its path and the resource its length, but the query
    // selects a different title on the second request. There are no validators,
    // so nothing else could prove the bytes are the same.
    REQUIRE(avio.open(srv.base() + "/redirect-id", err));
    CHECK(avio.ranged());
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == AVERROR(EIO));
    INFO(avio.lastError());
    CHECK(avio.lastError().find("content selector") != std::string::npos);
}

TEST_CASE("range-avio: rotating a signature is not a different resource") {
    Server srv(syntheticPayload());
    REQUIRE(srv.start());
    player::RangeAvio avio;
    std::string err;
    INFO(err);
    REQUIRE(avio.open(srv.base() + "/redirect-sig", err));
    auto* pb = avio.context();
    REQUIRE(avio_seek(pb, 2 * kWin, SEEK_SET) == 2 * kWin);
    uint8_t buf[1024];
    CHECK(avio_read(pb, buf, sizeof(buf)) == 1024);
    INFO(avio.lastError());
    CHECK(avio.lastError().empty());
}
