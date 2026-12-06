#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace chronostore::detail {

/// IEEE 802.3 CRC-32 (polynomial 0xEDB88320, reflected) for WAL and segment integrity.
class Crc32 {
public:
    static constexpr uint32_t kPolynomial = 0xEDB88320u;

    static constexpr std::array<uint32_t, 256> MakeTable() noexcept {
        std::array<uint32_t, 256> table{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1u) ? (kPolynomial ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        return table;
    }

    static uint32_t Update(uint32_t crc, const void* data, size_t size) noexcept {
        static constexpr auto kTable = MakeTable();
        const auto* bytes = static_cast<const uint8_t*>(data);
        uint32_t c = crc ^ 0xFFFFFFFFu;
        for (size_t i = 0; i < size; ++i) {
            c = kTable[(c ^ bytes[i]) & 0xFFu] ^ (c >> 8);
        }
        return c ^ 0xFFFFFFFFu;
    }

    static uint32_t Compute(const void* data, size_t size) noexcept {
        return Update(0u, data, size);
    }
};

} // namespace chronostore::detail
