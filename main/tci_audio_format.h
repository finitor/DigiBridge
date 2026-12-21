#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Per-client TCI RX audio format. Clients that ask for nothing keep TCI's
// 48 kHz float32 stereo: WSJT-X and JTDX assume it and never read the header.
struct TciRxFormat {
    bool int16 = false;
    uint8_t channels = 2;
};

inline constexpr uint32_t tci_sample_int16 = 0;
inline constexpr uint32_t tci_sample_float32 = 3;

// Handles audio_stream_sample_type / audio_stream_channels. An unsupported
// value leaves the format alone, and the reply says which one is in use.
// Returns nullptr when `command` is neither.
inline const char *tci_audio_format_command(const char *command, TciRxFormat &format)
{
    static constexpr char type[] = "audio_stream_sample_type";
    static constexpr char channels[] = "audio_stream_channels";
    const auto value_of = [command](const char *name, size_t length) -> const char * {
        if (std::strncmp(command, name, length) != 0) {
            return nullptr;
        }
        const char next = command[length];
        return next == ':' ? command + length + 1 : next == '\0' ? command + length : nullptr;
    };
    if (const char *value = value_of(type, sizeof(type) - 1)) {
        if (std::strcmp(value, "int16") == 0) {
            format.int16 = true;
        } else if (std::strcmp(value, "float32") == 0) {
            format.int16 = false;
        }
        return format.int16 ? "audio_stream_sample_type:int16;"
                            : "audio_stream_sample_type:float32;";
    }
    if (const char *value = value_of(channels, sizeof(channels) - 1)) {
        if (std::strcmp(value, "1") == 0) {
            format.channels = 1;
        } else if (std::strcmp(value, "2") == 0) {
            format.channels = 2;
        }
        return format.channels == 1 ? "audio_stream_channels:1;" : "audio_stream_channels:2;";
    }
    return nullptr;
}

// Writes `frames` mono little-endian PCM16 samples to `out` in `format` and
// returns the bytes written: at most frames * 8.
inline size_t tci_encode_rx_audio(const uint8_t *pcm, size_t frames, float gain,
                                  const TciRxFormat &format, uint8_t *out)
{
    uint8_t *cursor = out;
    for (size_t i = 0; i < frames; ++i) {
        const uint16_t bits = static_cast<uint16_t>(
            pcm[2 * i] | (static_cast<uint16_t>(pcm[2 * i + 1]) << 8));
        const float sample = static_cast<int16_t>(bits) * gain;
        uint8_t encoded[4];
        size_t size;
        if (format.int16) {
            const float clamped = sample > 32767.0f ? 32767.0f
                                : sample < -32768.0f ? -32768.0f : sample;
            const auto value = static_cast<int16_t>(clamped);
            size = sizeof(value);
            std::memcpy(encoded, &value, size);
        } else {
            const float value = sample / 32768.0f;
            size = sizeof(value);
            std::memcpy(encoded, &value, size);
        }
        for (uint8_t channel = 0; channel < format.channels; ++channel) {
            std::memcpy(cursor, encoded, size);
            cursor += size;
        }
    }
    return static_cast<size_t>(cursor - out);
}
