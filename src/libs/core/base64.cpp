//
//  base64.cpp
//  qrcode_detect_server
//
//  Created by king on 2024/3/29.
//

#include "base64.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace qrcode {
namespace common {
namespace base64 {

static constexpr std::string_view base64_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                                 "abcdefghijklmnopqrstuvwxyz"
                                                 "0123456789+/";

static constexpr std::array<uint8_t, 256> make_decode_table() {
    std::array<uint8_t, 256> table{};
    for (auto &entry : table) {
        entry = 0xFF;
    }
    for (uint8_t i = 0; i < 64; ++i) {
        table[static_cast<unsigned char>(base64_chars[i])] = i;
    }
    return table;
}

static constexpr std::array<uint8_t, 256> decode_table = make_decode_table();

std::string to_base64(std::string const &data) {
    const std::size_t n = data.size();
    if (n == 0) {
        return {};
    }

    std::string encoded(((n + 2) / 3) * 4, '\0');
    const auto *src = reinterpret_cast<const unsigned char *>(data.data());
    char *dst = encoded.data();

    std::size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        const uint32_t v = (static_cast<uint32_t>(src[i]) << 16) |
                           (static_cast<uint32_t>(src[i + 1]) << 8) |
                           static_cast<uint32_t>(src[i + 2]);
        *dst++ = base64_chars[(v >> 18) & 0x3F];
        *dst++ = base64_chars[(v >> 12) & 0x3F];
        *dst++ = base64_chars[(v >> 6) & 0x3F];
        *dst++ = base64_chars[v & 0x3F];
    }

    const std::size_t rem = n - i;
    if (rem == 1) {
        const uint32_t v = static_cast<uint32_t>(src[i]) << 16;
        *dst++ = base64_chars[(v >> 18) & 0x3F];
        *dst++ = base64_chars[(v >> 12) & 0x3F];
        *dst++ = '=';
        *dst++ = '=';
    } else if (rem == 2) {
        const uint32_t v = (static_cast<uint32_t>(src[i]) << 16) |
                           (static_cast<uint32_t>(src[i + 1]) << 8);
        *dst++ = base64_chars[(v >> 18) & 0x3F];
        *dst++ = base64_chars[(v >> 12) & 0x3F];
        *dst++ = base64_chars[(v >> 6) & 0x3F];
        *dst++ = '=';
    }

    return encoded;
}

std::string from_base64(std::string const &data) {
    const std::size_t n = data.size();
    if (n == 0) {
        return {};
    }

    const std::size_t max_out = (n / 4) * 3 + (n % 4 > 1 ? (n % 4 - 1) : 0);
    std::string decoded(max_out, '\0');
    const auto *src = reinterpret_cast<const unsigned char *>(data.data());
    char *dst = decoded.data();

    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        const uint8_t v0 = decode_table[src[i]];
        const uint8_t v1 = decode_table[src[i + 1]];
        const uint8_t v2 = decode_table[src[i + 2]];
        const uint8_t v3 = decode_table[src[i + 3]];

        if (((v0 | v1 | v2 | v3) & 0xC0) == 0) {
            const uint32_t triple = (static_cast<uint32_t>(v0) << 18) |
                                    (static_cast<uint32_t>(v1) << 12) |
                                    (static_cast<uint32_t>(v2) << 6) |
                                    static_cast<uint32_t>(v3);
            *dst++ = static_cast<char>((triple >> 16) & 0xFF);
            *dst++ = static_cast<char>((triple >> 8) & 0xFF);
            *dst++ = static_cast<char>(triple & 0xFF);
            continue;
        }

        if ((v0 == 0xFF && src[i] != '=') ||
            (v1 == 0xFF && src[i + 1] != '=') ||
            (v2 == 0xFF && src[i + 2] != '=') ||
            (v3 == 0xFF && src[i + 3] != '=')) {
            return {};
        }

        uint32_t triple = 0;
        if (v0 < 64) {
            triple |= static_cast<uint32_t>(v0) << 18;
        }
        if (v1 < 64) {
            triple |= static_cast<uint32_t>(v1) << 12;
            *dst++ = static_cast<char>((triple >> 16) & 0xFF);
        }
        if (v2 < 64) {
            triple |= static_cast<uint32_t>(v2) << 6;
            *dst++ = static_cast<char>((triple >> 8) & 0xFF);
        }
        if (v3 < 64) {
            triple |= static_cast<uint32_t>(v3);
            *dst++ = static_cast<char>(triple & 0xFF);
        }
    }

    const std::size_t rem = n - i;
    if (rem > 0) {
        uint32_t triple = 0;
        for (std::size_t k = 0; k < rem; ++k) {
            const unsigned char c = src[i + k];
            const uint8_t v = decode_table[c];
            if (v < 64) {
                triple |= static_cast<uint32_t>(v) << (18 - k * 6);
                if (k == 1) {
                    *dst++ = static_cast<char>((triple >> 16) & 0xFF);
                } else if (k == 2) {
                    *dst++ = static_cast<char>((triple >> 8) & 0xFF);
                }
            } else if (c != '=') {
                return {};
            }
        }
    }

    decoded.resize(static_cast<std::size_t>(dst - decoded.data()));
    return decoded;
}
};  // namespace base64
};  // namespace common
};  // namespace qrcode
