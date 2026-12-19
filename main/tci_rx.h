#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "tci_control.h"

esp_err_t start_tci_rx();
void tci_rx_audio(const uint8_t *pcm, size_t length);
void tci_rx_frequency(uint32_t hz);
void tci_rx_mode(unsigned mode, unsigned data_mode);
void tci_rx_ptt(bool transmitting);
bool tci_control_session(uint32_t session);
bool tci_tx_active();
bool tci_tx_confirm_pending();
uint32_t tci_session();
uint32_t tci_tx_generation();
void tci_tx_request_audio();
inline constexpr unsigned tci_tx_packet_slots = 8;
void tci_tx_audio_consumed(uint32_t frames, uint32_t epoch);
void tci_stop_tx();
void tci_tx_watchdog();
void tci_audio_status();
void tci_console_exec(const char *command, char *reply, size_t reply_size);
esp_err_t cat_queue_control(const CatControl &control, uint32_t session);
void cat_cancel_tx();

enum class RigType : uint8_t {
    K3 = 0,
    G90 = 1,     // Xiegu G90 via DE-19 (was RigTBD placeholder)
    FT991A = 2,  // Yaesu FT-991A via its built-in USB (CP2105 + PCM2903B)
};

enum class ProtocolMode : uint8_t {
    Both = 0,
    Tci = 1,
    Icom = 2,
};

RigType digibridge_rig_type();
const char *digibridge_rig_name(RigType rig);
ProtocolMode digibridge_protocol_mode();
const char *digibridge_protocol_name(ProtocolMode mode);
