#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"

#if CONFIG_DIGIBRIDGE_ICOM_LAN

esp_err_t start_icom_lan();
void icom_lan_set_enabled(bool enabled);
bool icom_lan_is_enabled();
void icom_lan_set_network_up(bool up, uint32_t ipv4_host_order);
void icom_lan_rx_audio(const uint8_t *pcm16_mono, size_t length);
bool icom_lan_client_active();
bool icom_lan_tx_active();
bool icom_lan_tx_confirm_pending();
uint32_t icom_lan_tx_generation();
void icom_lan_stop_tx();
void icom_lan_on_k3_reply(const char *reply, size_t len);
// Feed a G90 CI-V reply frame (FE FE E0 70 ... FD) into the cached state.
void icom_lan_on_civ_reply(const uint8_t *frame, size_t len);
// Feed an FT-991A CAT reply (without ';') into the cached state.
void icom_lan_on_ft991a_reply(const char *reply, size_t len);
void icom_lan_status(char *out, size_t out_size);
esp_err_t icom_lan_set_credentials(const char *user, const char *pass);
void icom_lan_get_username(char *out, size_t out_size);

#else

inline esp_err_t start_icom_lan() { return ESP_OK; }
inline void icom_lan_set_enabled(bool) {}
inline bool icom_lan_is_enabled() { return false; }
inline void icom_lan_set_network_up(bool, uint32_t) {}
inline void icom_lan_rx_audio(const uint8_t *, size_t) {}
inline bool icom_lan_client_active() { return false; }
inline bool icom_lan_tx_active() { return false; }
inline bool icom_lan_tx_confirm_pending() { return false; }
inline uint32_t icom_lan_tx_generation() { return 0; }
inline void icom_lan_stop_tx() {}
inline void icom_lan_on_k3_reply(const char *, size_t) {}
inline void icom_lan_on_civ_reply(const uint8_t *, size_t) {}
inline void icom_lan_on_ft991a_reply(const char *, size_t) {}
inline void icom_lan_status(char *out, size_t out_size) {
    if (out && out_size) out[0] = '\0';
}

#endif

// Raw K3 CAT command queue provided by main.cpp (e.g. "SQ128;SQ;").
esp_err_t cat_queue_raw(const char *cmd);
// Raw CI-V frame queue for the G90 profile (full FE FE 70 E0 ... FD frame).
esp_err_t cat_queue_civ(const uint8_t *frame, size_t len);
// Modem-line PTT request for the G90 profile (RTS via DE-19).
esp_err_t cat_queue_ptt(bool on);
