#include "tci_audio_format.h"

#undef NDEBUG
#include <cassert>
#include <cstdio>

int main()
{
    // A client that never asks (WSJT-X, JTDX) must get float32 stereo.
    TciRxFormat format;
    assert(!format.int16 && format.channels == 2);
    const int16_t input[] = {16384, -32768, 100};
    uint8_t out[sizeof(input) * 4 + 1];
    out[sizeof(out) - 1] = 0xA5;
    const auto *pcm = reinterpret_cast<const uint8_t *>(input);
    assert(tci_encode_rx_audio(pcm, 3, 1.0f, format, out) == 24);
    float f[6];
    std::memcpy(f, out, sizeof(f));
    assert(f[0] == 0.5f && f[1] == 0.5f && f[2] == -1.0f && f[3] == -1.0f);
    assert(out[sizeof(out) - 1] == 0xA5);

    // Not ours: left for the caller, format untouched.
    assert(!tci_audio_format_command("audio_start:0", format));
    assert(!tci_audio_format_command("audio_stream_channelsX:1", format));
    assert(!format.int16 && format.channels == 2);

    // Solo: float32 mono.
    assert(!std::strcmp(tci_audio_format_command("audio_stream_sample_type:float32", format),
                        "audio_stream_sample_type:float32;"));
    assert(!std::strcmp(tci_audio_format_command("audio_stream_channels:1", format),
                        "audio_stream_channels:1;"));
    assert(tci_encode_rx_audio(pcm, 3, 1.0f, format, out) == 12);
    std::memcpy(f, out, 12);
    assert(f[0] == 0.5f && f[1] == -1.0f);

    // int16 mono: a quarter of the default, and gain saturates.
    assert(!std::strcmp(tci_audio_format_command("audio_stream_sample_type:int16", format),
                        "audio_stream_sample_type:int16;"));
    assert(tci_encode_rx_audio(pcm, 3, 8.0f, format, out) == 6);
    int16_t s[3];
    std::memcpy(s, out, sizeof(s));
    assert(s[0] == 32767 && s[1] == -32768 && s[2] == 800);

    // Unsupported values and queries report what is in use.
    assert(!std::strcmp(tci_audio_format_command("audio_stream_sample_type:int24", format),
                        "audio_stream_sample_type:int16;"));
    assert(!std::strcmp(tci_audio_format_command("audio_stream_channels:3", format),
                        "audio_stream_channels:1;"));
    assert(!std::strcmp(tci_audio_format_command("audio_stream_channels", format),
                        "audio_stream_channels:1;"));
    std::puts("TCI audio format tests passed");
}
