// NASDAQ TotalView-ITCH 5.0 decoding.
//
// The file format is a sequence of [2-byte big-endian length][message]. Every
// message starts with an 11-byte header: type (1), stock locate (2), tracking
// number (2), timestamp in nanoseconds since midnight (6). Field offsets below
// are from the ITCH 5.0 specification; `kLength` gives each message's size so the
// framing can be checked.
#pragma once

#include <cstdint>
#include <cstring>

namespace itch {

inline uint16_t be16(const uint8_t* p) noexcept { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t be32(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline uint64_t be64(const uint8_t* p) noexcept {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}
inline uint64_t be48(const uint8_t* p) noexcept {
    return uint64_t(be16(p)) << 32 | be32(p + 2);
}

// Expected length of each message type, 0 = unknown.
constexpr uint16_t length_of(uint8_t type) noexcept {
    switch (type) {
        case 'S': return 12;  case 'R': return 39;  case 'H': return 25;
        case 'Y': return 20;  case 'L': return 26;  case 'V': return 35;
        case 'W': return 12;  case 'K': return 28;  case 'J': return 35;
        case 'h': return 21;  case 'A': return 36;  case 'F': return 40;
        case 'E': return 31;  case 'C': return 36;  case 'X': return 23;
        case 'D': return 19;  case 'U': return 35;  case 'P': return 44;
        case 'Q': return 40;  case 'B': return 19;  case 'I': return 50;
        case 'N': return 20;  case 'O': return 48;
        default: return 0;
    }
}

inline uint8_t type_of(const uint8_t* m) noexcept { return m[0]; }
inline uint16_t locate_of(const uint8_t* m) noexcept { return be16(m + 1); }
inline uint64_t timestamp_of(const uint8_t* m) noexcept { return be48(m + 5); }

// Book-changing messages, decoded.
struct AddOrder {      // 'A' and 'F'
    uint64_t ref; char side; uint32_t shares; uint32_t price;
};
struct Executed {      // 'E' and 'C'
    uint64_t ref; uint32_t shares;
};
struct Cancel {        // 'X'
    uint64_t ref; uint32_t shares;
};
struct Replace {       // 'U'
    uint64_t old_ref, new_ref; uint32_t shares, price;
};

inline AddOrder decode_add(const uint8_t* m) noexcept {
    return {be64(m + 11), char(m[19]), be32(m + 20), be32(m + 32)};
}
inline Executed decode_exec(const uint8_t* m) noexcept { return {be64(m + 11), be32(m + 19)}; }
inline uint32_t exec_price_of_C(const uint8_t* m) noexcept { return be32(m + 32); }
inline Cancel decode_cancel(const uint8_t* m) noexcept { return {be64(m + 11), be32(m + 19)}; }
inline uint64_t decode_delete(const uint8_t* m) noexcept { return be64(m + 11); }
inline Replace decode_replace(const uint8_t* m) noexcept {
    return {be64(m + 11), be64(m + 19), be32(m + 27), be32(m + 31)};
}

// Stock directory ('R'): symbol is 8 bytes, space-padded, at offset 11.
inline void decode_symbol(const uint8_t* m, char out[9]) noexcept {
    std::memcpy(out, m + 11, 8);
    out[8] = 0;
    for (int i = 7; i >= 0 && out[i] == ' '; --i) out[i] = 0;
}

// Iterates a buffer of length-prefixed messages. Stops at the first frame that
// does not fit, which `remaining()` then reports.
class Reader {
public:
    Reader(const uint8_t* data, std::size_t size) noexcept : p_(data), end_(data + size) {}

    // Returns the next message, or nullptr at the end. `len` receives its length.
    const uint8_t* next(uint16_t& len) noexcept {
        if (end_ - p_ < 2) return nullptr;
        len = be16(p_);
        if (len == 0 || std::size_t(end_ - p_) < 2u + len) return nullptr;
        const uint8_t* m = p_ + 2;
        p_ += 2 + len;
        return m;
    }
    std::size_t remaining() const noexcept { return std::size_t(end_ - p_); }

private:
    const uint8_t* p_;
    const uint8_t* end_;
};

}  // namespace itch
