// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

namespace Gow3 {
class Sha256Digest {
public:
    Sha256Digest() {
        if (context && av_sha_init(context.get(), 256) < 0) context.reset();
    }

    explicit operator bool() const { return bool(context); }

    void Add(const void* data, std::size_t size) {
        av_sha_update(context.get(), static_cast<const std::uint8_t*>(data), size);
    }

    std::array<std::uint8_t, 32> Final() {
        std::array<std::uint8_t, 32> bytes{};
        av_sha_final(context.get(), bytes.data());
        return bytes;
    }

    std::string FinalHex() {
        constexpr char digits[] = "0123456789abcdef";
        std::string hex;
        for (const auto byte : Final()) {
            hex += digits[byte >> 4];
            hex += digits[byte & 15];
        }
        return hex;
    }

private:
    std::unique_ptr<AVSHA, decltype(&av_free)> context{av_sha_alloc(), av_free};
};
} // namespace Gow3
