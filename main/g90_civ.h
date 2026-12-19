#pragma once

// Xiegu G90 CI-V helpers (DE-19 interface, 19200 8N2).
// Verified against Tim's G90 on 2026-12-19: address 0x70 answers, TX frames
// are echoed back before the reply, 0x26 mode/data/filter read works, and
// S-meter (0x15 02) / RF power (0x14 0A) reads reply with BCD values.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace g90 {

inline constexpr uint8_t kAddress = 0x70;
inline constexpr uint8_t kController = 0xE0;
inline constexpr size_t kMaxFrame = 24;

// Build FE FE 70 E0 <body...> FD. Returns frame length, 0 if body too long.
inline size_t build_frame(const uint8_t *body, size_t body_len, uint8_t *out,
                          size_t out_capacity)
{
    if (body_len + 5 > out_capacity || body_len + 5 > kMaxFrame) {
        return 0;
    }
    out[0] = 0xFE;
    out[1] = 0xFE;
    out[2] = kAddress;
    out[3] = kController;
    std::memcpy(out + 4, body, body_len);
    out[4 + body_len] = 0xFD;
    return body_len + 5;
}

// 5-byte little-endian BCD frequency (1 Hz resolution), as used by 0x03/0x05.
inline void encode_freq_bcd(uint32_t hz, uint8_t out[5])
{
    uint32_t v = hz;
    for (size_t i = 0; i < 5; ++i) {
        const uint8_t lo = static_cast<uint8_t>(v % 10);
        v /= 10;
        const uint8_t hi = static_cast<uint8_t>(v % 10);
        v /= 10;
        out[i] = static_cast<uint8_t>(lo | (hi << 4));
    }
}

inline bool decode_freq_bcd(const uint8_t *b, size_t len, uint32_t &hz_out)
{
    if (len < 5) {
        return false;
    }
    uint64_t hz = 0;
    for (size_t i = 5; i-- > 0;) {
        const uint8_t hi = (b[i] >> 4) & 0x0F;
        const uint8_t lo = b[i] & 0x0F;
        if (hi > 9 || lo > 9) {
            return false;
        }
        hz = hz * 100 + hi * 10 + lo;
    }
    if (hz == 0 || hz > UINT32_MAX) {
        return false;
    }
    hz_out = static_cast<uint32_t>(hz);
    return true;
}

// Two-byte BCD level 0..255 (first byte is the hundreds digit), e.g. 0x15 02.
inline bool decode_level_bcd(const uint8_t *b, size_t len, uint16_t &value_out)
{
    if (len < 2) {
        return false;
    }
    const uint8_t h = b[0] & 0x0F;
    const uint8_t t = (b[1] >> 4) & 0x0F;
    const uint8_t o = b[1] & 0x0F;
    if (h > 9 || t > 9 || o > 9) {
        return false;
    }
    uint16_t v = static_cast<uint16_t>(h * 100 + t * 10 + o);
    if (v > 255) {
        v = 255;
    }
    value_out = v;
    return true;
}

// Internal mode representation across DigiBridge is the K3 MD digit:
// 1=LSB 2=USB 3=CW 4=FM 5=AM 6=DATA(U-D) 7=CW-R 9=DATA-R(L-D).
// G90 CI-V mode bytes: 00=LSB 01=USB 02=AM 03=CW 04=RTTY 05=FM 07=CW-R
// 08=RTTY-R, with a separate data flag (0x26). ACC audio needs U-D/L-D.
inline unsigned civ_to_k3_mode(uint8_t civ_mode, bool data_on)
{
    if (data_on) {
        return civ_mode == 0x00 ? 9 : 6;
    }
    switch (civ_mode) {
    case 0x00: return 1;
    case 0x01: return 2;
    case 0x02: return 5;
    case 0x03: return 3;
    case 0x04: return 9;  // RTTY is lower-sideband data on the G90
    case 0x05: return 4;
    case 0x07: return 7;
    case 0x08: return 6;
    default: return 0;
    }
}

inline bool k3_mode_to_civ(unsigned k3_mode, uint8_t &civ_mode, bool &data_on)
{
    data_on = false;
    switch (k3_mode) {
    case 1: civ_mode = 0x00; return true;
    case 2: civ_mode = 0x01; return true;
    case 3: civ_mode = 0x03; return true;
    case 4: civ_mode = 0x05; return true;
    case 5: civ_mode = 0x02; return true;
    case 6: civ_mode = 0x01; data_on = true; return true;   // U-D
    case 7: civ_mode = 0x07; return true;
    case 9: civ_mode = 0x00; data_on = true; return true;   // L-D
    default: return false;
    }
}

}  // namespace g90
