#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "ui/element.hpp"

namespace ui {

// Minimal ISO/IEC 18004 QR Code (Byte mode, ECC Level L, Versions 1-8, up to
// 192 UTF-8 bytes) for TV device-code pairing.
struct QrCode {
    int size = 0; // module dimension (21..49)
    std::vector<std::uint8_t> modules; // 1 = dark, 0 = light

    bool get(int x, int y) const {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<std::size_t>(y) * static_cast<std::size_t>(size) +
                       static_cast<std::size_t>(x)] != 0;
    }
};

// Encodes UTF-8 bytes into a standard scannable QR code (ECC Level L).
// Returns std::nullopt if empty or longer than Version 8 capacity (192 bytes).
std::optional<QrCode> encodeQrCode(std::string_view text);

// Renders a QR code into a crisp RGB image with a 4-module white quiet zone
// suitable for direct GPU rendering via Decoration::Image.
std::shared_ptr<const Image> renderQrImage(const QrCode& qr, int targetPx = 296,
                                           Rgb dark = Rgb{11, 12, 16},
                                           Rgb light = Rgb{255, 255, 255});

} // namespace ui
