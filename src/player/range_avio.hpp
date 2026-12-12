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
// Range request. Redirects followed. If a server ignores Range
// (200 to a Range request), the whole body is downloaded into memory
// and served from there (explicit fallback, not silent streaming).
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
    bool ranged() const; // false = memory fallback
    int64_t size() const;
private:
    std::unique_ptr<RangeImpl> impl_;
    AVIOContext* ctx_ = nullptr;
};
} // namespace player
