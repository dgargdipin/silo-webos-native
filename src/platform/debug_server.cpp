#include "debug_server.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>

namespace platform {
namespace {

bool sendAll(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(fd, data.data() + off, data.size() - off, 0);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

void respond(int fd, int code, const char* ctype, const std::string& body) {
    char head[256];
    int n = std::snprintf(head, sizeof(head),
                          "HTTP/1.1 %d X\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                          code, ctype, body.size());
    sendAll(fd, std::string(head, (size_t)n));
    sendAll(fd, body);
}

} // namespace

bool DebugServer::init() {
    const char* p = std::getenv("SILO_DEBUG_PORT");
    if (p && *p) port_ = std::atoi(p);
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;
    int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port_);
    if (bind(listenFd_, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(listenFd_, 4) != 0) {
        std::fprintf(stderr, "silo-debug: cannot bind port %d\n", port_);
        close(listenFd_); listenFd_ = -1;
        return false;
    }
    int flags = fcntl(listenFd_, F_GETFL, 0);
    fcntl(listenFd_, F_SETFL, flags | O_NONBLOCK);
    std::fprintf(stderr, "silo-debug: listening on port %d\n", port_);
    return true;
}

void DebugServer::poll(Surface& surface) {
    if (listenFd_ < 0) return;
    int fd = accept(listenFd_, nullptr, nullptr);
    if (fd < 0) return; // nothing pending (nonblocking)
    char buf[2048];
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    std::string req(n > 0 ? buf : "", n > 0 ? (size_t)n : 0);
    if (req.rfind("GET /screenshot", 0) == 0) {
        std::string png;
        if (surface.captureFramePNG(png)) respond(fd, 200, "image/png", png);
        else respond(fd, 500, "text/plain", "capture failed");
    } else if (req.rfind("GET /state", 0) == 0) {
        char body[512];
        int m = std::snprintf(body, sizeof(body),
            "{\"state\":\"hello\",\"width\":%d,\"height\":%d,\"frames\":%llu,\"presentErrors\":%llu}",
            surface.width(), surface.height(), (unsigned long long)surface.frames(),
            (unsigned long long)surface.presentErrors());
        respond(fd, 200, "application/json", std::string(body, (size_t)m));
    } else {
        respond(fd, 404, "text/plain", "not found: try /screenshot or /state\n");
    }
    close(fd);
}

} // namespace platform
