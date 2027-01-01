#include "ui/qr_code.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ui {
namespace {

// ISO/IEC 18004 ECC Level L parameters for Versions 1..8.
// Each entry: {version, totalDataCodewords, ecCodewordsPerBlock, numBlocksGroup1, dataPerBlock1}
// (For Versions 1..8 at Level L, all blocks are uniform in group 1!)
struct VersionSpec {
    int version;
    int totalDataBytes;
    int ecPerBlock;
    int blocks;
    int dataPerBlock;
};

constexpr VersionSpec kSpecs[] = {
    {1, 19, 7, 1, 19},
    {2, 34, 10, 1, 34},
    {3, 55, 15, 1, 55},
    {4, 80, 20, 1, 80},
    {5, 108, 26, 1, 108},
    {6, 136, 18, 2, 68},
    {7, 156, 20, 2, 78},
    {8, 194, 24, 2, 97},
};

// Alignment pattern center coordinates for Versions 2..8.
std::vector<int> alignmentCenters(int version) {
    switch (version) {
        case 2: return {6, 18};
        case 3: return {6, 22};
        case 4: return {6, 26};
        case 5: return {6, 30};
        case 6: return {6, 34};
        case 7: return {6, 22, 38};
        case 8: return {6, 24, 42};
        default: return {};
    }
}

// GF(256) multiply with primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11d).
std::uint8_t gfMul(std::uint8_t a, std::uint8_t b) {
    std::uint8_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) r ^= a;
        const bool hi = (a & 0x80u) != 0;
        a <<= 1u;
        if (hi) a ^= 0x1du;
        b >>= 1u;
    }
    return r;
}

std::vector<std::uint8_t> rsGenerator(int degree) {
    std::vector<std::uint8_t> poly(static_cast<std::size_t>(degree), 0);
    poly.back() = 1;
    std::uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            poly[j] = gfMul(poly[j], root);
            if (j + 1 < degree) poly[j] ^= poly[j + 1];
        }
        root = gfMul(root, 0x02u);
    }
    return poly;
}

std::vector<std::uint8_t> rsRemainder(const std::uint8_t* data, std::size_t len, int ecCount) {
    const std::vector<std::uint8_t> gen = rsGenerator(ecCount);
    std::vector<std::uint8_t> rem(static_cast<std::size_t>(ecCount), 0);
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t factor = data[i] ^ rem[0];
        for (int j = 0; j + 1 < ecCount; ++j) rem[j] = rem[j + 1];
        rem[ecCount - 1] = 0;
        for (int j = 0; j < ecCount; ++j) rem[j] ^= gfMul(gen[j], factor);
    }
    return rem;
}

void pushBits(std::vector<std::uint8_t>& bits, std::uint32_t value, int count) {
    for (int i = count - 1; i >= 0; --i)
        bits.push_back(static_cast<std::uint8_t>((value >> i) & 1u));
}

struct Matrix {
    int size = 0;
    std::vector<std::uint8_t> dark;
    std::vector<std::uint8_t> isFunc;

    explicit Matrix(int n)
        : size(n),
          dark(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0),
          isFunc(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0) {}

    std::size_t idx(int x, int y) const {
        return static_cast<std::size_t>(y) * static_cast<std::size_t>(size) +
               static_cast<std::size_t>(x);
    }

    void setFunc(int x, int y, bool d) {
        if (x < 0 || y < 0 || x >= size || y >= size) return;
        const std::size_t k = idx(x, y);
        dark[k] = d ? 1 : 0;
        isFunc[k] = 1;
    }

    void drawFinder(int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                const int x = cx + dx;
                const int y = cy + dy;
                if (x < 0 || y < 0 || x >= size || y >= size) continue;
                const int dist = std::max(std::abs(dx), std::abs(dy));
                setFunc(x, y, dist != 2 && dist != 4);
            }
        }
    }

    void drawAlignment(int cx, int cy) {
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                const int dist = std::max(std::abs(dx), std::abs(dy));
                setFunc(cx + dx, cy + dy, dist != 1);
            }
        }
    }

    void drawFormatBits(int mask) {
        // ECC Level L = 01 (bits 1..0 = 1)
        const int data = (1 << 3) | mask;
        int rem = data;
        for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
        const int bits = ((data << 10) | rem) ^ 0x5412;

        // First copy around top-left finder
        for (int i = 0; i <= 5; ++i) setFunc(8, i, ((bits >> i) & 1) != 0);
        setFunc(8, 7, ((bits >> 6) & 1) != 0);
        setFunc(8, 8, ((bits >> 7) & 1) != 0);
        setFunc(7, 8, ((bits >> 8) & 1) != 0);
        for (int i = 9; i < 15; ++i) setFunc(14 - i, 8, ((bits >> i) & 1) != 0);

        // Second copy along top-right & bottom-left finders
        for (int i = 0; i < 8; ++i) setFunc(size - 1 - i, 8, ((bits >> i) & 1) != 0);
        for (int i = 8; i < 15; ++i) setFunc(8, size - 15 + i, ((bits >> i) & 1) != 0);
        setFunc(8, size - 8, true); // dark module
    }

    void drawVersionBits(int version) {
        if (version < 7) return;
        int rem = version;
        for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) * 0x1f25);
        const int bits = (version << 12) | rem;
        for (int i = 0; i < 18; ++i) {
            const bool d = ((bits >> i) & 1) != 0;
            const int a = size - 11 + (i % 3);
            const int b = i / 3;
            setFunc(a, b, d);
            setFunc(b, a, d);
        }
    }

    void drawFunctionPatterns(int version) {
        // Timing patterns
        for (int i = 0; i < size; ++i) {
            setFunc(6, i, (i % 2) == 0);
            setFunc(i, 6, (i % 2) == 0);
        }
        // Three finder patterns + separators
        drawFinder(3, 3);
        drawFinder(size - 4, 3);
        drawFinder(3, size - 4);
        // Alignment patterns
        const std::vector<int> centers = alignmentCenters(version);
        for (std::size_t i = 0; i < centers.size(); ++i) {
            for (std::size_t j = 0; j < centers.size(); ++j) {
                const bool corner = (i == 0 && j == 0) ||
                                    (i == 0 && j + 1 == centers.size()) ||
                                    (i + 1 == centers.size() && j == 0);
                if (!corner) drawAlignment(centers[i], centers[j]);
            }
        }
        drawFormatBits(0); // reserve format area
        drawVersionBits(version);
    }

    void placeData(const std::vector<std::uint8_t>& codewords) {
        std::size_t bitIdx = 0;
        const std::size_t totalBits = codewords.size() * 8;
        for (int right = size - 1; right >= 1; right -= 2) {
            if (right == 6) right = 5;
            for (int vert = 0; vert < size; ++vert) {
                const bool upward = (((right + 1) & 2) == 0);
                const int y = upward ? (size - 1 - vert) : vert;
                for (int j = 0; j < 2; ++j) {
                    const int x = right - j;
                    const std::size_t k = idx(x, y);
                    if (isFunc[k]) continue;
                    bool bit = false;
                    if (bitIdx < totalBits) {
                        bit = ((codewords[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1u) != 0;
                        ++bitIdx;
                    }
                    dark[k] = bit ? 1 : 0;
                }
            }
        }
    }

    static bool maskBit(int mask, int x, int y) {
        switch (mask) {
            case 0: return ((x + y) % 2) == 0;
            case 1: return (y % 2) == 0;
            case 2: return (x % 3) == 0;
            case 3: return ((x + y) % 3) == 0;
            case 4: return (((y / 2) + (x / 3)) % 2) == 0;
            case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
            case 6: return (((x * y) % 2 + (x * y) % 3) % 2) == 0;
            case 7: return (((x + y) % 2 + (x * y) % 3) % 2) == 0;
            default: return false;
        }
    }

    void applyMask(int mask) {
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const std::size_t k = idx(x, y);
                if (!isFunc[k] && maskBit(mask, x, y)) dark[k] ^= 1u;
            }
        }
        drawFormatBits(mask);
    }

    int penaltyScore() const {
        int score = 0;
        // Rule 1: adjacent modules of same color in rows and columns
        for (int y = 0; y < size; ++y) {
            int run = 1;
            for (int x = 1; x < size; ++x) {
                if (dark[idx(x, y)] == dark[idx(x - 1, y)]) {
                    ++run;
                } else {
                    if (run >= 5) score += 3 + (run - 5);
                    run = 1;
                }
            }
            if (run >= 5) score += 3 + (run - 5);
        }
        for (int x = 0; x < size; ++x) {
            int run = 1;
            for (int y = 1; y < size; ++y) {
                if (dark[idx(x, y)] == dark[idx(x, y - 1)]) {
                    ++run;
                } else {
                    if (run >= 5) score += 3 + (run - 5);
                    run = 1;
                }
            }
            if (run >= 5) score += 3 + (run - 5);
        }
        // Rule 2: 2x2 blocks of same color
        for (int y = 0; y + 1 < size; ++y) {
            for (int x = 0; x + 1 < size; ++x) {
                const std::uint8_t c = dark[idx(x, y)];
                if (c == dark[idx(x + 1, y)] && c == dark[idx(x, y + 1)] &&
                    c == dark[idx(x + 1, y + 1)]) {
                    score += 3;
                }
            }
        }
        // Rule 4: balance of dark modules
        int darkCount = 0;
        for (std::uint8_t m : dark) darkCount += m;
        const int total = size * size;
        const int diff = std::abs(darkCount * 20 - total * 10);
        score += (diff / total) * 10;
        return score;
    }
};

} // namespace

std::optional<QrCode> encodeQrCode(std::string_view text) {
    if (text.empty()) return std::nullopt;
    const VersionSpec* spec = nullptr;
    for (const VersionSpec& candidate : kSpecs) {
        // Byte mode header: 4 bits mode + 8 bits length (for V1..V9) + 8*N bits
        const int neededBits = 4 + 8 + static_cast<int>(text.size()) * 8;
        if (neededBits <= candidate.totalDataBytes * 8) {
            spec = &candidate;
            break;
        }
    }
    if (!spec) return std::nullopt;

    std::vector<std::uint8_t> bits;
    bits.reserve(static_cast<std::size_t>(spec->totalDataBytes) * 8);
    pushBits(bits, 0x4u, 4); // Byte mode indicator
    pushBits(bits, static_cast<std::uint32_t>(text.size()), 8);
    for (unsigned char c : text) pushBits(bits, c, 8);

    const std::size_t capBits = static_cast<std::size_t>(spec->totalDataBytes) * 8;
    const std::size_t termBits = std::min<std::size_t>(4, capBits - bits.size());
    for (std::size_t i = 0; i < termBits; ++i) bits.push_back(0);
    while ((bits.size() & 7u) != 0) bits.push_back(0);

    std::vector<std::uint8_t> dataBytes;
    dataBytes.reserve(static_cast<std::size_t>(spec->totalDataBytes));
    for (std::size_t i = 0; i < bits.size(); i += 8) {
        std::uint8_t b = 0;
        for (int j = 0; j < 8; ++j) b = static_cast<std::uint8_t>((b << 1u) | bits[i + j]);
        dataBytes.push_back(b);
    }
    constexpr std::uint8_t kPad[2] = {0xECu, 0x11u};
    for (int p = 0; static_cast<int>(dataBytes.size()) < spec->totalDataBytes; ++p)
        dataBytes.push_back(kPad[p & 1]);

    // Split into blocks, compute Reed-Solomon EC codewords, and interleave.
    std::vector<std::vector<std::uint8_t>> dataBlocks(static_cast<std::size_t>(spec->blocks));
    std::vector<std::vector<std::uint8_t>> ecBlocks(static_cast<std::size_t>(spec->blocks));
    for (int b = 0; b < spec->blocks; ++b) {
        const std::size_t offset = static_cast<std::size_t>(b * spec->dataPerBlock);
        dataBlocks[b].assign(dataBytes.begin() + offset,
                             dataBytes.begin() + offset + spec->dataPerBlock);
        ecBlocks[b] = rsRemainder(dataBlocks[b].data(), dataBlocks[b].size(), spec->ecPerBlock);
    }

    std::vector<std::uint8_t> finalCodewords;
    finalCodewords.reserve(static_cast<std::size_t>(spec->totalDataBytes +
                                                    spec->blocks * spec->ecPerBlock));
    for (int i = 0; i < spec->dataPerBlock; ++i)
        for (int b = 0; b < spec->blocks; ++b)
            finalCodewords.push_back(dataBlocks[b][i]);
    for (int i = 0; i < spec->ecPerBlock; ++i)
        for (int b = 0; b < spec->blocks; ++b)
            finalCodewords.push_back(ecBlocks[b][i]);

    const int size = 17 + 4 * spec->version;
    Matrix base(size);
    base.drawFunctionPatterns(spec->version);
    base.placeData(finalCodewords);

    int bestMask = 0;
    int bestPenalty = 1 << 30;
    Matrix best(size);
    for (int mask = 0; mask < 8; ++mask) {
        Matrix candidate = base;
        candidate.applyMask(mask);
        const int score = candidate.penaltyScore();
        if (score < bestPenalty) {
            bestPenalty = score;
            bestMask = mask;
            best = std::move(candidate);
        }
    }
    (void)bestMask;

    QrCode out;
    out.size = size;
    out.modules = std::move(best.dark);
    return out;
}

std::shared_ptr<const Image> renderQrImage(const QrCode& qr, int targetPx, Rgb dark, Rgb light) {
    if (qr.size <= 0) return nullptr;
    constexpr int kQuiet = 4;
    const int totalModules = qr.size + 2 * kQuiet;
    const int scale = std::max(1, targetPx / totalModules);
    const int imgSize = totalModules * scale;

    auto img = std::make_shared<Image>();
    img->width = imgSize;
    img->height = imgSize;
    img->rgb.resize(static_cast<std::size_t>(imgSize) * static_cast<std::size_t>(imgSize) * 3u);

    for (int py = 0; py < imgSize; ++py) {
        const int my = (py / scale) - kQuiet;
        for (int px = 0; px < imgSize; ++px) {
            const int mx = (px / scale) - kQuiet;
            const Rgb c = qr.get(mx, my) ? dark : light;
            const std::size_t off =
                (static_cast<std::size_t>(py) * static_cast<std::size_t>(imgSize) +
                 static_cast<std::size_t>(px)) * 3u;
            img->rgb[off] = c.r;
            img->rgb[off + 1] = c.g;
            img->rgb[off + 2] = c.b;
        }
    }
    return img;
}

} // namespace ui
