#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>

enum class AudioLevelAction { Status, Help, Rx, Tx };

struct AudioLevelCommand {
    AudioLevelAction action = AudioLevelAction::Status;
    unsigned percent = 0;
};

inline bool parse_audio_level_command(const char *text, AudioLevelCommand &command)
{
    while (*text == ' ') {
        ++text;
    }
    if (std::strncmp(text, "audio", 5) != 0 || (text[5] && text[5] != ' ')) {
        return false;
    }
    text += 5;
    while (*text == ' ') {
        ++text;
    }
    if (!*text) {
        command = {};
        return true;
    }
    if (std::strncmp(text, "help", 4) == 0) {
        text += 4;
        while (*text == ' ') {
            ++text;
        }
        if (*text) {
            return false;
        }
        command = {AudioLevelAction::Help, 0};
        return true;
    }
    AudioLevelAction action;
    if (std::strncmp(text, "rx ", 3) == 0) {
        action = AudioLevelAction::Rx;
    } else if (std::strncmp(text, "tx ", 3) == 0) {
        action = AudioLevelAction::Tx;
    } else {
        return false;
    }
    text += 3;
    while (*text == ' ') {
        ++text;
    }
    if (*text < '0' || *text > '9') {
        return false;
    }
    unsigned percent = 0;
    while (*text >= '0' && *text <= '9') {
        percent = percent * 10 + static_cast<unsigned>(*text++ - '0');
        // RX is a software gain and may boost past 100% (DE-19 capture is
        // quiet even with G90 AUX OUT maxed); TX maps to USB volume 0-100.
        if (percent > (action == AudioLevelAction::Rx ? 800u : 100u)) {
            return false;
        }
    }
    while (*text == ' ') {
        ++text;
    }
    if (*text) {
        return false;
    }
    command = {action, percent};
    return true;
}

inline bool audio_volume_range_valid(int16_t minimum, int16_t maximum, int16_t resolution)
{
    return minimum < maximum && resolution > 0 &&
           (static_cast<int32_t>(maximum) - minimum) % resolution == 0;
}

inline int16_t audio_volume_target(unsigned percent, int16_t minimum,
                                   int16_t maximum, int16_t resolution)
{
    const int32_t steps = (static_cast<int32_t>(maximum) - minimum) / resolution;
    return static_cast<int16_t>(minimum +
        ((steps * static_cast<int32_t>(percent) + 50) / 100) * resolution);
}

inline float audio_rx_scale(unsigned percent)
{
    return static_cast<float>(percent) / 100.0f;
}

inline bool audio_tx_readback_valid(unsigned percent, int16_t db, bool muted,
                                     int16_t minimum, int16_t maximum)
{
    return percent <= 100 && db >= minimum && db <= maximum && muted == (percent == 0);
}

struct AudioSavedTx {
    unsigned percent = 0;
    int16_t db = 0;
    bool muted = false;
};

inline void encode_audio_saved_tx(const AudioSavedTx &setting, uint8_t (&bytes)[5])
{
    const uint16_t bits = static_cast<uint16_t>(setting.db);
    bytes[0] = 1;
    bytes[1] = static_cast<uint8_t>(setting.percent);
    bytes[2] = static_cast<uint8_t>(bits);
    bytes[3] = static_cast<uint8_t>(bits >> 8);
    bytes[4] = setting.muted ? 1 : 0;
}

inline bool decode_audio_saved_tx(const uint8_t *bytes, size_t length, AudioSavedTx &setting)
{
    if (length != 5 || bytes[0] != 1 || bytes[1] > 100 || bytes[4] > 1 ||
        (bytes[4] != 0) != (bytes[1] == 0)) {
        return false;
    }
    const uint16_t bits = static_cast<uint16_t>(bytes[2]) |
                          (static_cast<uint16_t>(bytes[3]) << 8);
    const int32_t db = bits < 32768 ? bits : static_cast<int32_t>(bits) - 65536;
    setting = {bytes[1], static_cast<int16_t>(db), bytes[4] != 0};
    return true;
}
