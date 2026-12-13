#pragma once
#include <cstdint>
#include <memory>
#include <string>
struct AVIOContext;
namespace player {
struct RangeImpl;
// libcurl-backed AVIOContext for HTTP range reads (FFmpeg built
// --disable-network, so no FFmpeg http protocol). 256KB readahead
// window; seek outside the window resets it and refills via a new
// Range request. Redirects are followed (HTTP/HTTPS only). Transfers are
// bounded to the requested window; a server that ignores Range (200) is
// refused with an actionable error instead of downloading the whole body,
// and a 206 response is validated against the requested offsets.
class RangeAvio {
public:
    RangeAvio();
    ~RangeAvio();
    RangeAvio(const RangeAvio&) = delete;
    RangeAvio& operator=(const RangeAvio&) = delete;
    bool open(const std::string& url, std::string& error);
    void close();
    void releaseContext(); // AVIOContext ownership transferred (FFmpeg owns/frees it)
    AVIOContext* context() { return ctx_; }
    int httpCode() const;
    const std::string& lastError() const;
    bool ranged() const; // true once a validated 206 window was served
    int64_t size() const;
private:
    std::unique_ptr<RangeImpl> impl_;
    AVIOContext* ctx_ = nullptr;
};
} // namespace player
