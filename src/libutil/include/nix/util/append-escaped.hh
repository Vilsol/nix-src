#pragma once
///@file

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace nix {

/**
 * Append `s` to `res`, with a backslash and `escape(c)` in place of each
 * character `c` for which that isn't zero. This may only be the case for
 * `"`, `\` and control characters.
 */
inline void appendEscaped(std::string & res, std::string_view s, auto escape)
{
    /* Most text has few such characters, so look for them in many
       characters at once, in a way that compilers can vectorise. */
    using Block = std::array<char, 16>;

    const auto start = res.size();
    res.resize_and_overwrite(start + 2 * s.size() + sizeof(Block), [&](char * buf, size_t) {
        char * out = buf + start;
        while (!s.empty()) {
            Block block;
            const auto size = std::min(s.size(), block.size());
            if (size == block.size())
                std::memcpy(block.data(), s.data(), block.size());
            else {
                block.fill(' ');
                std::memcpy(block.data(), s.data(), size);
            }

            std::array<uint8_t, block.size()> special;
            for (size_t i = 0; i < block.size(); i++) {
                auto c = (unsigned char) block[i];
                special[i] = (c < 0x20) | (c == '"') | (c == '\\');
            }

            auto halves = std::bit_cast<std::array<uint64_t, 2>>(special);
            if constexpr (std::endian::native == std::endian::big)
                for (auto & half : halves)
                    half = std::byteswap(half);
            const size_t plain = (halves[0]   ? std::countr_zero(halves[0])
                                  : halves[1] ? 64 + std::countr_zero(halves[1])
                                              : 128)
                                 / 8;

            std::memcpy(out, block.data(), block.size());
            if (plain >= size) {
                out += size;
                s.remove_prefix(size);
            } else {
                out += plain;
                if (char escaped = escape(block[plain])) {
                    *out++ = '\\';
                    *out++ = escaped;
                } else
                    out++;
                s.remove_prefix(plain + 1);
            }
        }
        return out - buf;
    });
}

} // namespace nix
