#include "platform/frame_png.hpp"

#include <array>

namespace platform {
namespace {

void put32(std::string& s, uint32_t v) {
    s.push_back(char(v >> 24));
    s.push_back(char(v >> 16));
    s.push_back(char(v >> 8));
    s.push_back(char(v));
}

uint32_t crc32(const uint8_t* data, size_t len) {
    static constexpr auto table = [] {
        std::array<uint32_t, 256> entries{};
        for (uint32_t i = 0; i < entries.size(); ++i) {
            uint32_t word = i;
            for (int k = 0; k < 8; ++k)
                word = (word >> 1) ^ ((word & 1) ? 0xEDB88320u : 0u);
            entries[i] = word;
        }
        return entries;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
        crc = (crc >> 8) ^ table[(crc ^ data[i]) & 255];
    return crc ^ 0xFFFFFFFFu;
}

uint32_t adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

void putChunk(std::string& png, const char type[4], const std::string& payload) {
    put32(png, (uint32_t)payload.size());
    const size_t crcStart = png.size();
    png.append(type, 4);
    png += payload;
    put32(png, crc32((const uint8_t*)png.data() + crcStart, 4 + payload.size()));
}

} // namespace

std::string encodePng(const std::vector<uint8_t>& rgbaTopDown, int w, int h) {
    if (w <= 0 || h <= 0 || rgbaTopDown.size() < (size_t)w * h * 4) return {};
    std::string raw;
    raw.reserve((size_t)h * (1 + (size_t)w * 4));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0); // filter: none
        raw.append((const char*)&rgbaTopDown[(size_t)y * w * 4], (size_t)w * 4);
    }
    std::string z;
    z.push_back(char(0x78));
    z.push_back(char(0x01)); // zlib, no/low compression
    for (size_t off = 0; off < raw.size();) {
        const size_t n = raw.size() - off < 65535 ? raw.size() - off : 65535;
        z.push_back(off + n >= raw.size() ? char(1) : char(0)); // BFINAL, stored
        const uint16_t len = (uint16_t)n;
        z.push_back(char(len));
        z.push_back(char(len >> 8));
        const uint16_t nlen = (uint16_t)~len;
        z.push_back(char(nlen));
        z.push_back(char(nlen >> 8));
        z.append(raw, off, n);
        off += n;
    }
    put32(z, adler32((const uint8_t*)raw.data(), raw.size()));

    std::string png("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    put32(ihdr, (uint32_t)w);
    put32(ihdr, (uint32_t)h);
    ihdr.push_back(char(8));
    ihdr.push_back(char(6)); // RGBA8
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    putChunk(png, "IHDR", ihdr);
    putChunk(png, "IDAT", z);
    putChunk(png, "IEND", "");
    return png;
}

std::string encodeFramePng(std::span<const uint8_t> rgbaTopDown, int w, int h) {
    return encodePng(std::vector<uint8_t>(rgbaTopDown.begin(), rgbaTopDown.end()), w, h);
}

} // namespace platform
