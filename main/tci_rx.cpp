#include "sdkconfig.h"

#if CONFIG_DIGIBRIDGE_TCI_RX

#include "tci_rx.h"
#include "tci_audio_format.h"
#include "audio_capture.h"
#include "board_config.h"
#include "icom_lan.h"
#include "web_ui.h"

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <strings.h>
#include <unistd.h>
#if CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_TEST
#include <cmath>
#endif

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "tci_rx";
static constexpr uint16_t kDefaultTciServerPort = 50001;
static std::atomic<uint16_t> tci_server_port{kDefaultTciServerPort};
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
static constexpr uint16_t receive_timeout_seconds = 5;
#endif
static std::atomic<httpd_handle_t> server{nullptr};
static std::atomic<int> client_fd{-1};
static portMUX_TYPE client_peer_mux = portMUX_INITIALIZER_UNLOCKED;
static char client_peer[64] = "none";
static std::atomic<uint32_t> generation{0};
static std::atomic<uint32_t> frequency{0};
static std::atomic<uint32_t> vfo_b_frequency{0};
static std::atomic<bool> split_enabled{false};
static std::atomic<bool> streaming{false};
static std::atomic<bool> frequency_pending{false};
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
static std::atomic<unsigned> mode{0};
static std::atomic<unsigned> data_mode{4};
static std::atomic<bool> transmitting{false};
static std::atomic<bool> ptt_requested{false};
static std::atomic<bool> tx_source{false};
static std::atomic<uint32_t> tx_generation{0};
static std::atomic<uint32_t> status_revision{0};
static std::atomic<bool> trx_status_dirty{false};
static std::atomic<bool> network_up{false};
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
static std::atomic<bool> chrono_pending{false};
static portMUX_TYPE tx_credit_mux = portMUX_INITIALIZER_UNLOCKED;
static TciTxWatchdog tx_watchdog;
static uint32_t chrono_credit = 0;
static uint32_t tx_pending_frames = 0;
static constexpr uint32_t tx_window_frames = tci_tx_packet_slots * 960;
static constexpr uint32_t tx_chrono_frames = 1920;
static_assert(tx_window_frames % tx_chrono_frames == 0,
              "TX lookahead must hold whole chrono requests");
static uint8_t ws_payload[64 + 4096 * 4 + 1];
#endif
#endif
static std::atomic<uint32_t> audio_drops{0};
static std::atomic<uint32_t> interval_captured{0};
static std::atomic<uint32_t> interval_sent{0};
static std::atomic<uint32_t> interval_dropped{0};
static std::atomic<uint32_t> interval_muted{0};
#if CONFIG_DIGIBRIDGE_TCI_MUTE_RX_DURING_TX
static bool rx_muted = false;
#endif
static std::atomic<uint32_t> interval_sends{0};
static std::atomic<uint32_t> interval_send_us{0};
static std::atomic<uint32_t> max_send_us{0};
static std::atomic<uint32_t> max_queue_us{0};

struct LastTciInterval {
    bool valid = false;
    uint32_t captured = 0;
    uint32_t sent = 0;
    uint32_t dropped = 0;
    uint32_t avg_send_ms = 0;
    uint32_t max_send_ms = 0;
    uint32_t max_queue_ms = 0;
    uint32_t muted = 0;
};
static portMUX_TYPE last_interval_mux = portMUX_INITIALIZER_UNLOCKED;
static LastTciInterval last_tci_interval;
static std::atomic<bool> wifi_tx_power_auto{true};
static std::atomic<bool> wifi_tx_power_reset{false};
static std::atomic<bool> wifi_auto_reconnect{true};
static std::atomic<bool> wifi_has_ip{false};
static SemaphoreHandle_t wifi_got_ip_sem = nullptr;

enum class LogPreset { Off, Error, Warn, Tci, Info };
static LogPreset current_log_preset = LogPreset::Info;

static const char *log_preset_name(LogPreset preset)
{
    switch (preset) {
    case LogPreset::Off:
        return "off";
    case LogPreset::Error:
        return "error";
    case LogPreset::Warn:
        return "warn";
    case LogPreset::Tci:
        return "tci";
    case LogPreset::Info:
    default:
        return "info";
    }
}

static void apply_log_preset(LogPreset preset)
{
    current_log_preset = preset;
    switch (preset) {
    case LogPreset::Off:
        esp_log_level_set("*", ESP_LOG_NONE);
        break;
    case LogPreset::Error:
        esp_log_level_set("*", ESP_LOG_ERROR);
        break;
    case LogPreset::Warn:
        esp_log_level_set("*", ESP_LOG_WARN);
        break;
    case LogPreset::Tci:
        esp_log_level_set("*", ESP_LOG_WARN);
        esp_log_level_set("tci_rx", ESP_LOG_INFO);
        break;
    case LogPreset::Info:
        esp_log_level_set("*", ESP_LOG_INFO);
        break;
    }
}

static constexpr const char *kWifiNvsNamespace = "wifi_cfg";
static constexpr const char *kWifiNvsSsidKey = "ssid";
static constexpr const char *kWifiNvsPassKey = "pass";
static constexpr const char *kWifiNvsTxPowerKey = "tx_qdbm";
static constexpr const char *kWifiNvsAutoTxPowerKey = "auto_qdbm";
static constexpr const char *kWifiNvsTciPortKey = "tci_port";
static constexpr const char *kWifiNvsIpStaticKey = "ip_static";
static constexpr const char *kWifiNvsIpAddrKey = "ip_addr";
static constexpr const char *kWifiNvsIpMaskKey = "ip_mask";
static constexpr const char *kWifiNvsIpGwKey = "ip_gw";
static constexpr const char *kWifiNvsBssidKey = "bssid";
static constexpr const char *kWifiNvsProtoKey = "proto";
static constexpr const char *kWifiNvsRigKey = "rig";
static std::atomic<bool> wifi_static_ip_enabled{false};
static std::atomic<bool> wifi_bssid_pinned{false};
static constexpr ProtocolMode kDefaultProtocolMode =
#if CONFIG_DIGIBRIDGE_ICOM_LAN
    ProtocolMode::Icom;
#else
    ProtocolMode::Tci;
#endif
static std::atomic<uint8_t> active_protocol{static_cast<uint8_t>(kDefaultProtocolMode)};
// DE-19 branch: G90 is the default rig; K3 remains selectable.
static std::atomic<uint8_t> active_rig{static_cast<uint8_t>(RigType::G90)};

RigType digibridge_rig_type()
{
    return static_cast<RigType>(active_rig.load());
}

const char *digibridge_rig_name(RigType rig)
{
    switch (rig) {
    case RigType::K3:
        return "K3";
    case RigType::G90:
        return "G90";
    case RigType::FT991A:
        return "FT991A";
    }
    return "K3";
}

ProtocolMode digibridge_protocol_mode()
{
    return static_cast<ProtocolMode>(active_protocol.load());
}

const char *digibridge_protocol_name(ProtocolMode mode)
{
    switch (mode) {
    case ProtocolMode::Both:
        return "both";
    case ProtocolMode::Tci:
        return "tci";
    case ProtocolMode::Icom:
        return "icom";
    }
    return "both";
}

static bool load_nvs_u8(const char *key, uint8_t &out)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint8_t stored = 0;
    const esp_err_t err = nvs_get_u8(handle, key, &stored);
    nvs_close(handle);
    if (err != ESP_OK) {
        return false;
    }
    out = stored;
    return true;
}

static esp_err_t save_nvs_u8(const char *key, uint8_t value)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static bool load_nvs_qdbm(const char *key, int8_t &qdbm)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    int8_t stored = 0;
    const esp_err_t err = nvs_get_i8(handle, key, &stored);
    nvs_close(handle);
    if (err != ESP_OK || stored < 8 || stored > 80) {
        return false;
    }
    qdbm = stored;
    return true;
}

static esp_err_t save_nvs_qdbm(const char *key, int8_t qdbm)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i8(handle, key, qdbm);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t clear_nvs_key(const char *key)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(handle, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static std::atomic<int8_t> wifi_auto_saved_qdbm{0};

static void maybe_adjust_wifi_tx_power(uint32_t captured, uint32_t dropped,
                                       uint32_t avg_send_ms, uint32_t max_send_ms,
                                       int8_t rssi)
{
    static constexpr int8_t kPowerStepsQdbm[] = {80, 56, 44, 32};  // 20, 14, 11, 8 dBm
    static constexpr int8_t kAutoStartQdbm = 56;                   // 14 dBm safe default
    static bool active_backoff = false;
    static bool gave_up = false;
    static int8_t orig_qdbm = kAutoStartQdbm;
    static int8_t floor_bad_intervals = 0;

    if (wifi_tx_power_reset.exchange(false)) {
        const int8_t saved = wifi_auto_saved_qdbm.load();
        active_backoff = (saved >= 8 && saved < kAutoStartQdbm);
        gave_up = false;
        orig_qdbm = kAutoStartQdbm;
        floor_bad_intervals = 0;
    }
    if (!wifi_tx_power_auto.load() || captured < 48000) {
        return;
    }

    int8_t cur_qdbm = 80;
    if (esp_wifi_get_max_tx_power(&cur_qdbm) != ESP_OK) {
        return;
    }

    const bool strong_rssi = (rssi >= -65);
    const bool severe_loss = (dropped * 5 >= captured);  // >= 20% dropped
    const bool send_stalled = (avg_send_ms >= 50);

    if (!gave_up && strong_rssi && severe_loss && send_stalled) {
        int8_t next_qdbm = 0;
        for (int8_t step : kPowerStepsQdbm) {
            if (step < cur_qdbm) {
                next_qdbm = step;
                break;
            }
        }
        if (next_qdbm >= 32) {
            if (!active_backoff) {
                orig_qdbm = cur_qdbm;
                active_backoff = true;
                floor_bad_intervals = 0;
            }
            if (esp_wifi_set_max_tx_power(next_qdbm) == ESP_OK) {
                ESP_LOGW(TAG,
                         "Wi-Fi auto TX power: %d.%02d -> %d.%02d dBm "
                         "(RSSI=%d dBm, dropped=%" PRIu32 "/%" PRIu32 ", send avg=%" PRIu32 " max=%" PRIu32 " ms)",
                         cur_qdbm / 4, (cur_qdbm % 4) * 25,
                         next_qdbm / 4, (next_qdbm % 4) * 25,
                         rssi, dropped, captured, avg_send_ms, max_send_ms);
            }
        } else if (active_backoff) {
            ++floor_bad_intervals;
            if (floor_bad_intervals >= 1) {
                if (esp_wifi_set_max_tx_power(orig_qdbm) == ESP_OK) {
                    ESP_LOGW(TAG,
                             "Wi-Fi auto TX power: backoff to 8 dBm did not clear stalls; "
                             "reverting to %d.%02d dBm",
                             orig_qdbm / 4, (orig_qdbm % 4) * 25);
                }
                active_backoff = false;
                gave_up = true;
            }
        }
        return;
    }

    if (active_backoff && !severe_loss && !send_stalled) {
        floor_bad_intervals = 0;
        if (wifi_auto_saved_qdbm.load() != cur_qdbm) {
            if (save_nvs_qdbm(kWifiNvsAutoTxPowerKey, cur_qdbm) == ESP_OK) {
                wifi_auto_saved_qdbm.store(cur_qdbm);
                ESP_LOGI(TAG, "Wi-Fi auto TX power: settled at %d.%02d dBm; saved for next boot",
                         cur_qdbm / 4, (cur_qdbm % 4) * 25);
            }
        }
    }

    if (rssi <= -70 && cur_qdbm < 80) {
        int8_t next_qdbm = 80;
        for (size_t i = sizeof(kPowerStepsQdbm) / sizeof(kPowerStepsQdbm[0]); i-- > 0;) {
            if (kPowerStepsQdbm[i] > cur_qdbm && kPowerStepsQdbm[i] <= 80) {
                next_qdbm = kPowerStepsQdbm[i];
                break;
            }
        }
        if (esp_wifi_set_max_tx_power(next_qdbm) == ESP_OK) {
            ESP_LOGI(TAG,
                     "Wi-Fi auto TX power: weak RSSI (%d dBm), raising %d.%02d -> %d.%02d dBm",
                     rssi, cur_qdbm / 4, (cur_qdbm % 4) * 25,
                     next_qdbm / 4, (next_qdbm % 4) * 25);
            if (next_qdbm >= kAutoStartQdbm) {
                active_backoff = false;
            }
            if (save_nvs_qdbm(kWifiNvsAutoTxPowerKey, next_qdbm) == ESP_OK) {
                wifi_auto_saved_qdbm.store(next_qdbm);
            }
        }
    }
}

struct AudioPacket {
    uint32_t generation;
    int fd;
    size_t length;
    int64_t queued_at;
    uint8_t pcm[1920];
};
struct AudioFrame {
    uint32_t header[16];
    uint8_t samples[1920 * sizeof(float)];  // largest format: 960 frames, stereo float32
};
static_assert(sizeof(float) == 4 && offsetof(AudioFrame, samples) == 64,
              "TCI audio requires a 64-byte header and float32 samples");
#if CONFIG_SPIRAM
static constexpr size_t kPsramAudioPacketSlots = 129;  // 128 usable FIFO slots (2560 ms)
static constexpr size_t kFallbackAudioPacketSlots = 21;
static AudioPacket *audio_packets = nullptr;
static size_t audio_packet_count = 0;

static void init_audio_packet_pool()
{
    if (audio_packets) {
        return;
    }
    void *mem = heap_caps_malloc(kPsramAudioPacketSlots * sizeof(AudioPacket),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t count = kPsramAudioPacketSlots;
    bool in_psram = (mem != nullptr);
    if (!mem) {
        count = kFallbackAudioPacketSlots;
        mem = heap_caps_malloc(count * sizeof(AudioPacket),
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!mem) {
        ESP_LOGE(TAG, "Cannot allocate TCI RX audio packet pool");
        return;
    }
    auto *pool = static_cast<AudioPacket *>(mem);
    for (size_t i = 0; i < count; ++i) {
        new (&pool[i]) AudioPacket();
    }
    audio_packets = pool;
    audio_packet_count = count;
    ESP_LOGI(TAG, "TCI RX audio buffer: %u slots (%u ms) in %s",
             static_cast<unsigned>(count - 1),
             static_cast<unsigned>((count - 1) * 20),
             in_psram ? "PSRAM" : "internal RAM");
}
#else
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
static AudioPacket audio_packets[21];
#else
static AudioPacket audio_packets[65];
#endif
static constexpr size_t audio_packet_count = sizeof(audio_packets) / sizeof(audio_packets[0]);
static void init_audio_packet_pool() {}
#endif
static std::atomic<size_t> audio_ring_head{0};
static std::atomic<size_t> audio_ring_tail{0};
static std::atomic<bool> audio_work_queued{false};
static AudioFrame audio_frame;
// Written and read only on the HTTP server task; reset for each client.
static TciRxFormat rx_format;

static void record_max(std::atomic<uint32_t> &maximum, uint32_t value)
{
    uint32_t previous = maximum.load();
    while (value > previous && !maximum.compare_exchange_weak(previous, value)) {
    }
}

static esp_err_t send_text(httpd_handle_t handle, int fd, const char *text)
{
    httpd_ws_frame_t frame = {};
    frame.type = HTTPD_WS_TYPE_TEXT;
    frame.payload = reinterpret_cast<uint8_t *>(const_cast<char *>(text));
    frame.len = std::strlen(text);
    return httpd_ws_send_frame_async(handle, fd, &frame);
}

static void format_peer_addr(int fd, char *out, size_t out_size)
{
    sockaddr_storage addr = {};
    socklen_t len = sizeof(addr);
    if (getpeername(fd, reinterpret_cast<sockaddr *>(&addr), &len) != 0) {
        std::snprintf(out, out_size, "unknown");
        return;
    }
    if (addr.ss_family == AF_INET) {
        const auto *in = reinterpret_cast<const sockaddr_in *>(&addr);
        char ip[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &in->sin_addr, ip, sizeof(ip))) {
            std::snprintf(out, out_size, "%s:%u", ip, ntohs(in->sin_port));
            return;
        }
    } else if (addr.ss_family == AF_INET6) {
        const auto *in6 = reinterpret_cast<const sockaddr_in6 *>(&addr);
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            in_addr v4 = {};
            std::memcpy(&v4, &in6->sin6_addr.un.u32_addr[3], sizeof(v4));
            char ip[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &v4, ip, sizeof(ip))) {
                std::snprintf(out, out_size, "%s:%u", ip, ntohs(in6->sin6_port));
                return;
            }
        }
        char ip[INET6_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET6, &in6->sin6_addr, ip, sizeof(ip))) {
            std::snprintf(out, out_size, "[%s]:%u", ip, ntohs(in6->sin6_port));
            return;
        }
    }
    std::snprintf(out, out_size, "unknown");
}

static void set_client_peer(const char *peer)
{
    portENTER_CRITICAL(&client_peer_mux);
    std::snprintf(client_peer, sizeof(client_peer), "%s", peer ? peer : "none");
    portEXIT_CRITICAL(&client_peer_mux);
}

static void get_client_peer(char *out, size_t out_size)
{
    portENTER_CRITICAL(&client_peer_mux);
    std::snprintf(out, out_size, "%s", client_peer);
    portEXIT_CRITICAL(&client_peer_mux);
}

// Identifies one client connection; unlike an fd or a server session slot, it
// is never reused.
static std::atomic<uint32_t> connection_id{0};

// Ends a client session, on the HTTP server task only. The server sees the
// socket end and calls close_client(). Do not use httpd_sess_trigger_close():
// it queues a pointer to the session slot, and when the server frees the slot
// first, the late close hits whichever client reconnected into it.
static void end_client(int fd)
{
    if (shutdown(fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        ESP_LOGW(TAG, "Cannot shut down TCI socket %d: errno=%d", fd, errno);
    }
}

static void end_client_work(void *arg)
{
    const int fd = client_fd.load();
    if (fd >= 0 && connection_id.load() == reinterpret_cast<uintptr_t>(arg)) {
        end_client(fd);
    }
}

// Ends the current client's session from any other task.
static esp_err_t request_end_client()
{
    return httpd_queue_work(server.load(), end_client_work,
                            reinterpret_cast<void *>(static_cast<uintptr_t>(connection_id.load())));
}

static void close_client(httpd_handle_t handle, int fd)
{
    if (fd == client_fd.load()) {
        char peer[sizeof(client_peer)];
        get_client_peer(peer, sizeof(peer));
        tci_stop_tx();
        streaming.store(false);
        client_fd.store(-1);
        set_client_peer("none");
        generation.fetch_add(1);
        ESP_LOGI(TAG, "TCI client %s disconnected", peer);
    }
    if (close(fd) != 0) {
        ESP_LOGW(TAG, "Closing HTTP socket %d failed", fd);
    }
}

static void send_audio_work(void *)
{
    // Drain a bounded batch per httpd work item so ctrl_sock never overflows
    // and control/chrono/WS-RX handlers interleave promptly between batches.
    static constexpr size_t kMaxBatch = 4;
    const auto handle = server.load();
    for (size_t sent_in_batch = 0; sent_in_batch < kMaxBatch; ++sent_in_batch) {
        const size_t head = audio_ring_head.load(std::memory_order_relaxed);
        const size_t tail = audio_ring_tail.load(std::memory_order_acquire);
        if (head == tail) {
            break;
        }
        const AudioPacket &packet = audio_packets[head];
        const bool live = packet.fd == client_fd.load() &&
            packet.generation == generation.load() && streaming.load();
        bool send_failed = false;
#if CONFIG_DIGIBRIDGE_TCI_MUTE_RX_DURING_TX
        if (live && tci_tx_active()) {
            interval_muted.fetch_add(packet.length / 2);
        } else
#endif
        if (live) {
            const int64_t send_started = esp_timer_get_time();
            record_max(max_queue_us, static_cast<uint32_t>(send_started - packet.queued_at));
            std::memset(audio_frame.header, 0, sizeof(audio_frame.header));
            audio_frame.header[1] = 48000;
            audio_frame.header[2] = rx_format.int16 ? tci_sample_int16 : tci_sample_float32;
            audio_frame.header[5] = packet.length / 2 * rx_format.channels;
            audio_frame.header[6] = 1;
            audio_frame.header[7] = rx_format.channels;
            const size_t payload = tci_encode_rx_audio(packet.pcm, packet.length / 2,
                                                       audio_rx_gain(), rx_format,
                                                       audio_frame.samples);
            httpd_ws_frame_t frame = {};
            frame.type = HTTPD_WS_TYPE_BINARY;
            frame.payload = reinterpret_cast<uint8_t *>(audio_frame.header);
            frame.len = sizeof(audio_frame.header) + payload;
            const esp_err_t err = httpd_ws_send_frame_async(handle, packet.fd, &frame);
            const uint32_t send_us = static_cast<uint32_t>(esp_timer_get_time() - send_started);
            record_max(max_send_us, send_us);
            interval_send_us.fetch_add(send_us);
            interval_sends.fetch_add(1);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "TCI audio send failed: %s", esp_err_to_name(err));
                end_client(packet.fd);
                send_failed = true;
            } else {
                interval_sent.fetch_add(packet.length / 2);
            }
        }
        audio_ring_head.store((head + 1) % audio_packet_count, std::memory_order_release);
        if (send_failed) {
            break;
        }
    }
    audio_work_queued.store(false, std::memory_order_release);
    if (handle &&
        audio_ring_head.load(std::memory_order_acquire) !=
            audio_ring_tail.load(std::memory_order_acquire)) {
        if (!audio_work_queued.exchange(true, std::memory_order_acq_rel)) {
            if (httpd_queue_work(handle, send_audio_work, nullptr) != ESP_OK) {
                audio_work_queued.store(false, std::memory_order_release);
            }
        }
    }
}

void tci_rx_audio(const uint8_t *pcm, size_t length)
{
    const auto handle = server.load();
    if (!streaming.load() || !handle || length == 0 || (length & 1) || length > 1920) {
        return;
    }
    interval_captured.fetch_add(length / 2);
    static int64_t next_report = 0;
    const int64_t now = esp_timer_get_time();
    if (now >= next_report) {
        const uint32_t captured = interval_captured.exchange(0);
        const uint32_t sent = interval_sent.exchange(0);
        const uint32_t dropped = interval_dropped.exchange(0);
        const uint32_t sends = interval_sends.exchange(0);
        const uint32_t send_us = interval_send_us.exchange(0);
        const uint32_t send_max = max_send_us.exchange(0);
        const uint32_t queue_max = max_queue_us.exchange(0);
        wifi_ap_record_t ap = {};
        const esp_err_t wifi_err = esp_wifi_sta_get_ap_info(&ap);
        char peer[sizeof(client_peer)];
        get_client_peer(peer, sizeof(peer));
        const uint32_t avg_send_ms = sends ? send_us / sends / 1000 : 0;
        const uint32_t max_send_ms = send_max / 1000;
        const uint32_t max_queue_ms = queue_max / 1000;
        const uint32_t muted = interval_muted.exchange(0);
        portENTER_CRITICAL(&last_interval_mux);
        last_tci_interval = {true, captured, sent, dropped, avg_send_ms, max_send_ms, max_queue_ms, muted};
        portEXIT_CRITICAL(&last_interval_mux);
        ESP_LOGI(TAG, "TCI interval: client=%s; captured=%" PRIu32 " sent=%" PRIu32
                 " dropped=%" PRIu32 " frames; send avg=%" PRIu32
                 " max=%" PRIu32 " ms; queue max=%" PRIu32 " ms; muted=%" PRIu32 " frames",
                 peer, captured, sent, dropped, avg_send_ms,
                 max_send_ms, max_queue_ms, muted);
        if (wifi_err == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi RSSI: %d dBm", ap.rssi);
            maybe_adjust_wifi_tx_power(captured, dropped, avg_send_ms, max_send_ms, ap.rssi);
        } else {
            ESP_LOGW(TAG, "Wi-Fi link status unavailable: %s", esp_err_to_name(wifi_err));
        }
        next_report = now + 10000000;
    }
#if CONFIG_DIGIBRIDGE_TCI_MUTE_RX_DURING_TX
    const bool mute = tci_tx_active();
    if (mute != rx_muted) {
        rx_muted = mute;
        ESP_LOGI(TAG, "TCI RX audio %s", mute ? "paused during TX" : "resumed after TX");
    }
    if (mute) {
        interval_muted.fetch_add(length / 2);
        return;
    }
#endif
    if (!audio_packets || audio_packet_count < 2) {
        return;
    }
    const size_t tail = audio_ring_tail.load(std::memory_order_relaxed);
    const size_t next_tail = (tail + 1) % audio_packet_count;
    if (next_tail == audio_ring_head.load(std::memory_order_acquire)) {
        interval_dropped.fetch_add(length / 2);
        const uint32_t dropped = audio_drops.fetch_add(1) + 1;
        if (dropped == 1 || dropped % 100 == 0) {
            ESP_LOGW(TAG, "TCI audio packets dropped: %" PRIu32, dropped);
        }
        return;
    }
    AudioPacket &packet = audio_packets[tail];
    packet.fd = client_fd.load();
    packet.generation = generation.load();
    packet.length = length;
    packet.queued_at = esp_timer_get_time();
    std::memcpy(packet.pcm, pcm, length);
    audio_ring_tail.store(next_tail, std::memory_order_release);
    if (!audio_work_queued.exchange(true, std::memory_order_acq_rel)) {
        const esp_err_t err = httpd_queue_work(handle, send_audio_work, nullptr);
        if (err != ESP_OK) {
            audio_work_queued.store(false, std::memory_order_release);
            ESP_LOGW(TAG, "Cannot queue TCI audio: %s", esp_err_to_name(err));
        }
    }
}

static void send_frequency_work(void *)
{
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    const uint32_t revision = status_revision.load();
#endif
    const uint32_t hz = frequency.load();
    const int fd = client_fd.load();
    const auto handle = server.load();
    if (fd >= 0) {
        if (hz == 0) {
            ESP_LOGW(TAG, "CAT disconnected; closing TCI client");
            end_client(fd);
        } else {
            char text[160];
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            const char *name = k3_mode_name(mode.load(), data_mode.load());
            const bool cur_tx = transmitting.load();
            const bool ptt_in_flight = (ptt_requested.load() != cur_tx);
            const bool emit_trx = !ptt_in_flight && trx_status_dirty.exchange(false);
            std::snprintf(text, sizeof(text), "vfo:0,0,%" PRIu32 ";%s%s%s%s"
                          "tx_enable:0,%s;", hz,
                          name ? "modulation:0," : "", name ? name : "", name ? ";" : "",
                          emit_trx ? (cur_tx ? "trx:0,true;" : "trx:0,false;") : "",
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                          audio_tx_ready() ? "true" : "false");
#else
#if CONFIG_DIGIBRIDGE_TCI_PTT
                          "true");
#else
                          "false");
#endif
#endif
#else
            std::snprintf(text, sizeof(text), "vfo:0,0,%" PRIu32 ";", hz);
#endif
            const esp_err_t err = send_text(handle, fd, text);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "TCI frequency send failed: %s", esp_err_to_name(err));
                end_client(fd);
            }
        }
    }
    frequency_pending.store(false);
    if (frequency.load() != hz
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
        || status_revision.load() != revision
#endif
    ) {
        tci_rx_frequency(frequency.load());
    }
}

void tci_rx_frequency(uint32_t hz)
{
    const uint32_t previous = frequency.exchange(hz);
    if (hz == 0) {
        tci_stop_tx();
    }
    if (hz != 0 && hz != previous) {
        ESP_LOGI(TAG, "K3 VFO A: %" PRIu32 " Hz", hz);
    }
    const auto handle = server.load();
    if (client_fd.load() < 0 || !handle || frequency_pending.exchange(true)) {
        return;
    }
    const esp_err_t err = httpd_queue_work(handle, send_frequency_work, nullptr);
    if (err != ESP_OK) {
        frequency_pending.store(false);
        ESP_LOGW(TAG, "Cannot queue TCI frequency: %s", esp_err_to_name(err));
    }
}

uint32_t tci_session()
{
    return generation.load();
}

bool tci_control_session(uint32_t session)
{
    return client_fd.load() >= 0 && generation.load() == session
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
           && network_up.load()
#endif
           ;
}

void tci_stop_tx()
{
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    portENTER_CRITICAL(&tx_credit_mux);
#endif
    ptt_requested.store(false);
    tx_source.store(false);
    tx_generation.fetch_add(1);
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    chrono_credit = 0;
    tx_pending_frames = 0;
    tx_watchdog.cancel();
    portEXIT_CRITICAL(&tx_credit_mux);
    audio_tx_flush();
#endif
    cat_cancel_tx();
#endif
}

uint32_t tci_tx_generation()
{
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    return tx_generation.load();
#else
    return 0;
#endif
}

bool tci_tx_active()
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    return ptt_requested.load() && tx_source.load() && transmitting.load() &&
           client_fd.load() >= 0;
#else
    return false;
#endif
}

bool tci_tx_confirm_pending()
{
#if CONFIG_DIGIBRIDGE_TCI_PTT
    return ptt_requested.load() && !transmitting.load() && client_fd.load() >= 0;
#else
    return false;
#endif
}

void tci_rx_mode(unsigned radio_mode, unsigned radio_data_mode)
{
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    const bool changed_mode = mode.exchange(radio_mode) != radio_mode;
    const bool changed_data = data_mode.exchange(radio_data_mode) != radio_data_mode;
    if (changed_mode || changed_data) {
        status_revision.fetch_add(1);
        tci_rx_frequency(frequency.load());
    }
#endif
}

void tci_rx_ptt(bool on)
{
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    portENTER_CRITICAL(&tx_credit_mux);
    if (on && ptt_requested.load() && tx_source.load()) {
        tx_watchdog.confirm(esp_timer_get_time());
    }
    // Publish confirmed TX only after starting its audio deadline.
    const bool previous = transmitting.exchange(on);
    portEXIT_CRITICAL(&tx_credit_mux);
#else
    const bool previous = transmitting.exchange(on);
#endif
    if (previous != on) {
        ESP_LOGI(TAG, "Radio reported TX %s", on ? "ON" : "OFF");
        if (!on && ptt_requested.load()) {
            tci_stop_tx();
        }
        trx_status_dirty.store(true);
        status_revision.fetch_add(1);
        tci_rx_frequency(frequency.load());
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        if (on && tci_tx_active()) {
            tci_tx_request_audio();
        }
#endif
    }
#endif
}

void tci_tx_watchdog()
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    portENTER_CRITICAL(&tx_credit_mux);
    const auto timeout = tx_watchdog.expired(esp_timer_get_time());
    const uint32_t pending = tx_pending_frames;
    const uint32_t credit = chrono_credit;
    portEXIT_CRITICAL(&tx_credit_mux);
    if (timeout != TciTxWatchdog::Timeout::None) {
        if (timeout == TciTxWatchdog::Timeout::Startup) {
            ESP_LOGE(TAG, "TCI transmit startup not confirmed within 2000 ms; requesting RX");
        } else {
            ESP_LOGE(TAG,
                     "TCI transmit audio stalled for 1500 ms (pending=%" PRIu32
                     " credit=%" PRIu32 " chrono_pending=%d); requesting RX",
                     pending, credit, chrono_pending.load() ? 1 : 0);
        }
        tci_stop_tx();
    }
#endif
}

void tci_audio_status()
{
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    status_revision.fetch_add(1);
    tci_rx_frequency(frequency.load());
#endif
}

#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
struct ChronoRequest {
    int fd;
    uint32_t session;
    uint32_t tx_epoch;
    int64_t queued_at;
};
static ChronoRequest chrono_request;
static uint32_t announced_tx_epoch = UINT32_MAX;

static esp_err_t send_chrono_request(const ChronoRequest &request, bool receive_assist)
{
    if (tci_control_session(request.session) && tci_tx_active() &&
        tci_tx_generation() == request.tx_epoch) {
        const int64_t started_at = esp_timer_get_time();
        if (!receive_assist && started_at - request.queued_at > 40000) {
            ESP_LOGW(TAG, "TX chrono work queue wait=%" PRId64 " ms",
                     (started_at - request.queued_at) / 1000);
        }
        if (announced_tx_epoch != request.tx_epoch) {
            const esp_err_t err = send_text(server.load(), request.fd, "trx:0,true;");
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Cannot announce confirmed TX before chrono: %s", esp_err_to_name(err));
                tci_stop_tx();
                end_client(request.fd);
                return err;
            }
            announced_tx_epoch = request.tx_epoch;
        }
        uint32_t header[16] = {};
        header[1] = 48000;
        header[2] = 3;
        header[5] = tx_chrono_frames * 2;
        header[6] = 3;
        header[7] = 2;
        httpd_ws_frame_t frame = {};
        frame.type = HTTPD_WS_TYPE_BINARY;
        frame.payload = reinterpret_cast<uint8_t *>(header);
        frame.len = sizeof(header);
        for (;;) {
            portENTER_CRITICAL(&tx_credit_mux);
            const bool reserve = tci_tx_active() &&
                tci_tx_generation() == request.tx_epoch &&
                tx_pending_frames <= tx_window_frames - tx_chrono_frames;
            if (reserve) {
                tx_pending_frames += tx_chrono_frames;
                chrono_credit += tx_chrono_frames;
            }
            portEXIT_CRITICAL(&tx_credit_mux);
            if (!reserve || !tci_control_session(request.session)) {
                break;
            }
            const esp_err_t err = httpd_ws_send_frame_async(server.load(), request.fd, &frame);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "TCI chrono send failed: %s", esp_err_to_name(err));
                tci_stop_tx();
                end_client(request.fd);
                return err;
            }
            if (receive_assist) {
                static uint32_t assist_epoch = UINT32_MAX;
                static uint32_t assisted_requests = 0;
                if (assist_epoch != request.tx_epoch) {
                    assist_epoch = request.tx_epoch;
                    assisted_requests = 0;
                }
                ++assisted_requests;
                if (assisted_requests <= 5 || assisted_requests % 50 == 0) {
                    ESP_LOGI(TAG, "TX chrono receive assist: requests=%" PRIu32,
                             assisted_requests);
                }
            }
        }
        const int64_t elapsed = esp_timer_get_time() - started_at;
        if (elapsed > 40000) {
            ESP_LOGW(TAG, "TX chrono send work elapsed=%" PRId64 " ms", elapsed / 1000);
        }
    }
    return ESP_OK;
}

static void send_chrono_work(void *)
{
    send_chrono_request(chrono_request, false);
    chrono_pending.store(false);
}

static int receive_socket_error(int error)
{
    ESP_LOGW(TAG, "TCI socket receive failed: errno=%d", error);
    switch (error) {
    case EAGAIN:
    case EINTR:
        return HTTPD_SOCK_ERR_TIMEOUT;
    case EINVAL:
    case EBADF:
    case EFAULT:
    case ENOTSOCK:
        return HTTPD_SOCK_ERR_INVALID;
    default:
        return HTTPD_SOCK_ERR_FAIL;
    }
}

static int receive_with_chrono(httpd_handle_t, int fd, char *buffer,
                               size_t length, int flags)
{
    if (!buffer) {
        return receive_socket_error(EINVAL);
    }
    if (!length) {
        return 0;
    }
    const int64_t deadline = esp_timer_get_time() + receive_timeout_seconds * 1000000LL;
    for (;;) {
        ChronoRequest request = {};
        portENTER_CRITICAL(&tx_credit_mux);
        const bool pending = chrono_pending.load();
        if (pending) {
            request = chrono_request;
        }
        portEXIT_CRITICAL(&tx_credit_mux);
        // Only the queued callback clears pending, so assistance cannot pile up wakeups.
        if (pending && request.fd == fd && send_chrono_request(request, true) != ESP_OK) {
            return HTTPD_SOCK_ERR_FAIL;
        }
        const int received = recv(fd, buffer, length, flags | MSG_DONTWAIT);
        if (received >= 0) {
            return received;
        }
        const int error = errno;
        if (error != EAGAIN || (flags & MSG_DONTWAIT)) {
            return receive_socket_error(error);
        }
        const int64_t remaining = deadline - esp_timer_get_time();
        if (remaining <= 0) {
            return receive_socket_error(EAGAIN);
        }
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        timeval wait = {};
        wait.tv_usec = static_cast<suseconds_t>(remaining < 10000 ? remaining : 10000);
        if (select(fd + 1, &readable, nullptr, nullptr, &wait) < 0) {
            return receive_socket_error(errno);
        }
    }
}
#endif

void tci_tx_request_audio()
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    portENTER_CRITICAL(&tx_credit_mux);
    const bool room = tci_tx_active() &&
        tx_pending_frames <= tx_window_frames - tx_chrono_frames;
    const bool queue = room && !chrono_pending.exchange(true);
    if (queue) {
        chrono_request = {client_fd.load(), tci_session(), tci_tx_generation(),
                          esp_timer_get_time()};
    }
    portEXIT_CRITICAL(&tx_credit_mux);
    if (!queue) {
        return;
    }
    const esp_err_t err = httpd_queue_work(server.load(), send_chrono_work, nullptr);
    if (err != ESP_OK) {
        chrono_pending.store(false);
        ESP_LOGE(TAG, "Cannot queue TCI chrono: %s", esp_err_to_name(err));
        tci_stop_tx();
    }
#endif
}

void tci_tx_audio_consumed(uint32_t frames, uint32_t epoch)
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    portENTER_CRITICAL(&tx_credit_mux);
    const bool current = epoch == tci_tx_generation();
    const bool invalid = current && frames > tx_pending_frames;
    if (current && !invalid) {
        tx_pending_frames -= frames;
    }
    portEXIT_CRITICAL(&tx_credit_mux);
    if (invalid) {
        ESP_LOGE(TAG, "USB output consumed more frames than requested");
        tci_stop_tx();
    }
#endif
}

static esp_err_t on_handshake(httpd_req_t *req)
{
    const uint32_t hz = frequency.load();
    if (hz == 0) {
        ESP_LOGW(TAG, "TCI connection refused: K3 VFO unavailable");
        return ESP_FAIL;
    }
    const int fd = httpd_req_to_sockfd(req);
    char peer[sizeof(client_peer)];
    format_peer_addr(fd, peer, sizeof(peer));
    const int old_fd = client_fd.load();
    if (old_fd >= 0) {
        char old_peer[sizeof(client_peer)];
        get_client_peer(old_peer, sizeof(old_peer));
        const char *new_colon = std::strchr(peer, ':');
        const char *old_colon = std::strchr(old_peer, ':');
        const size_t new_ip_len = new_colon ? static_cast<size_t>(new_colon - peer) : std::strlen(peer);
        const size_t old_ip_len = old_colon ? static_cast<size_t>(old_colon - old_peer) : std::strlen(old_peer);
        const bool same_host = (new_ip_len > 0 && new_ip_len == old_ip_len &&
                                std::strncmp(peer, old_peer, new_ip_len) == 0);
        const bool idle_rx =
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            !ptt_requested.load();
#else
            true;
#endif
        if (!same_host || !idle_rx) {
            ESP_LOGW(TAG, "TCI connection refused: client %s already connected", old_peer);
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "TCI client %s replacing previous session %s", peer, old_peer);
    }
    const int no_delay = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay)) != 0) {
        ESP_LOGE(TAG, "Cannot disable TCP coalescing for TCI client");
        return ESP_FAIL;
    }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    const esp_err_t receive_err = httpd_sess_set_recv_override(req->handle, fd, receive_with_chrono);
    if (receive_err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot install TCI chrono-aware receive: %s", esp_err_to_name(receive_err));
        return receive_err;
    }
#endif
    connection_id.fetch_add(1);
    client_fd.store(fd);
    set_client_peer(peer);
    if (old_fd >= 0 && old_fd != fd) {
        end_client(old_fd);
    }
    wifi_tx_power_reset.store(true);
    generation.fetch_add(1);
    streaming.store(false);
    rx_format = {};
    audio_drops.store(0);
    char burst[640];
    const uint32_t vfo_b_hz = vfo_b_frequency.load() ? vfo_b_frequency.load() : hz;
    std::snprintf(burst, sizeof(burst),
                  "protocol:ExpertSDR3,1.9;device:DigiBridge;receive_only:%s;"
                  "trx_count:1;channels_count:1;audio_samplerate:48000;"
                  "audio_stream_sample_type:float32;audio_stream_channels:2;"
                  "vfo:0,0,%" PRIu32 ";vfo:0,1,%" PRIu32 ";split_enable:0,%s;"
                  "rx_enable:0,true;tx_enable:0,%s;"
                  "trx:0,%s;%s%s%sstart;ready;",
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
#if CONFIG_DIGIBRIDGE_TCI_PTT
                  "false", hz, vfo_b_hz, split_enabled.load() ? "true" : "false",
#else
                  "true", hz, vfo_b_hz, "false",
#endif
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                  audio_tx_ready() ? "true" : "false",
#else
#if CONFIG_DIGIBRIDGE_TCI_PTT
                  "true",
#else
                  "false",
#endif
#endif
                  transmitting.load() ? "true" : "false",
                  mode.load() ? "modulation:0," : "",
                  mode.load() ? k3_mode_name(mode.load(), data_mode.load()) : "",
                  mode.load() ? ";" : "");
#else
                  "true", hz, vfo_b_hz, "false", "false", "false", "", "", "");
#endif
    httpd_ws_frame_t frame = {};
    frame.type = HTTPD_WS_TYPE_TEXT;
    frame.payload = reinterpret_cast<uint8_t *>(burst);
    frame.len = std::strlen(burst);
    ESP_LOGI(TAG, "TCI client %s connected; K3 VFO A %" PRIu32 " Hz", peer, hz);
    return httpd_ws_send_frame(req, &frame);
}

static esp_err_t on_message(httpd_req_t *req)
{
    httpd_ws_frame_t frame = {};
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK) {
        return err;
    }
    const size_t limit = frame.type == HTTPD_WS_TYPE_TEXT ? 512 :
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                         sizeof(ws_payload) - 1;
#else
                         512;
#endif
    if (frame.len > limit) {
        ESP_LOGW(TAG, "Rejecting oversized TCI frame");
        return ESP_FAIL;
    }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    uint8_t *payload = ws_payload;
#else
    uint8_t storage[513] = {};
    uint8_t *payload = storage;
#endif
    if (frame.len) {
        frame.payload = payload;
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        const int64_t receive_start = esp_timer_get_time();
#endif
        err = httpd_ws_recv_frame(req, &frame, limit);
        if (err != ESP_OK) {
            return err;
        }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        const uint32_t receive_elapsed = static_cast<uint32_t>(
            esp_timer_get_time() - receive_start);
        if (frame.type == HTTPD_WS_TYPE_BINARY) {
            if (receive_elapsed > 100000) {
                ESP_LOGW(TAG, "TX payload receive blocked for %" PRIu32 " ms",
                         receive_elapsed / 1000);
            }
            size_t length = 0;
            if (!decode_tci_tx(payload, frame.len, payload, sizeof(ws_payload), length)) {
                ESP_LOGE(TAG, "Invalid TCI transmit audio header or samples");
                tci_stop_tx();
                return ESP_FAIL;
            }
            if (!ptt_requested.load() || !tx_source.load()) {
                ESP_LOGW(TAG, "Ignoring TX audio outside TCI-source PTT");
                return ESP_OK;
            }
            const uint32_t epoch = tci_tx_generation();
            const uint32_t frames = static_cast<uint32_t>(length / 4);
            portENTER_CRITICAL(&tx_credit_mux);
            const bool active = epoch == tci_tx_generation() && tci_tx_active();
            const bool chrono_ready = active && announced_tx_epoch == epoch;
            const uint32_t available_credit = chrono_credit;
            uint32_t excess_frames = 0;
            bool credited = false;
            if (chrono_ready) {
                if (frames <= available_credit) {
                    chrono_credit -= frames;
                    credited = true;
                } else {
                    const uint32_t excess = frames - available_credit;
                    if (tx_pending_frames + excess <= tx_window_frames + tx_chrono_frames) {
                        chrono_credit = 0;
                        tx_pending_frames += excess;
                        excess_frames = excess;
                        credited = true;
                    }
                }
            }
            portEXIT_CRITICAL(&tx_credit_mux);
            if (!chrono_ready) {
                if (active) {
                    tci_tx_request_audio();
                }
                static uint32_t logged_early_epoch = UINT32_MAX;
                if (logged_early_epoch != epoch) {
                    logged_early_epoch = epoch;
                    ESP_LOGW(TAG, "Ignoring early TX audio before %s (%" PRIu32 " frames)",
                             active ? "TX_CHRONO grant" : "K3 TQ1 confirmation", frames);
                }
                return ESP_OK;
            }
            if (!credited) {
                static uint32_t logged_drop_epoch = UINT32_MAX;
                if (logged_drop_epoch != epoch) {
                    logged_drop_epoch = epoch;
                    ESP_LOGW(TAG, "Dropping excess TX audio over chrono window (%" PRIu32 " > %" PRIu32 " frames)",
                             frames, available_credit);
                }
                return ESP_OK;
            }
            if (excess_frames > 0) {
                ESP_LOGW(TAG, "Absorbed %" PRIu32 " TX frames over chrono credit during startup transition",
                         excess_frames);
            }
            const int64_t enqueue_start = esp_timer_get_time();
            err = audio_tx_enqueue(payload, length, epoch);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Cannot queue transmit audio: %s", esp_err_to_name(err));
                tci_stop_tx();
                return err;
            }
            const int64_t enqueue_end = esp_timer_get_time();
            const uint32_t enqueue_elapsed = static_cast<uint32_t>(enqueue_end - enqueue_start);
            portENTER_CRITICAL(&tx_credit_mux);
            if (epoch == tci_tx_generation() && tci_tx_active()) {
                tx_watchdog.audio(enqueue_end);
            }
            portEXIT_CRITICAL(&tx_credit_mux);
            static uint32_t stats_epoch = UINT32_MAX;
            static uint32_t packets = 0;
            static uint32_t receive_us = 0;
            static uint32_t maximum_us = 0;
            static uint64_t enqueue_us = 0;
            static uint32_t enqueue_maximum_us = 0;
            if (stats_epoch != epoch) {
                stats_epoch = epoch;
                packets = receive_us = maximum_us = 0;
                enqueue_us = enqueue_maximum_us = 0;
            }
            ++packets;
            receive_us += receive_elapsed;
            if (receive_elapsed > maximum_us) {
                maximum_us = receive_elapsed;
            }
            enqueue_us += enqueue_elapsed;
            if (enqueue_elapsed > enqueue_maximum_us) {
                enqueue_maximum_us = enqueue_elapsed;
            }
            if (packets <= 5 || packets % 50 == 0 ||
                receive_elapsed > 40000 || enqueue_elapsed > 20000) {
                ESP_LOGI(TAG, "TX network: packets=%" PRIu32 " payload recv avg=%" PRIu32
                         " max=%" PRIu32 " ms; this recv=%" PRIu32
                         " enqueue=%" PRIu32 " ms; enqueue avg=%" PRIu64
                         " max=%" PRIu32 " ms; heap=%u minimum=%u",
                         packets, receive_us / packets / 1000, maximum_us / 1000,
                         receive_elapsed / 1000, enqueue_elapsed / 1000,
                         enqueue_us / packets / 1000, enqueue_maximum_us / 1000,
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
                         static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT)));
            }
            return ESP_OK;
        }
#endif
    }
    if (std::memchr(payload, 0, frame.len)) {
        ESP_LOGW(TAG, "Rejecting embedded NUL in TCI text");
        return ESP_FAIL;
    }
    payload[frame.len] = 0;
    if (frame.type != HTTPD_WS_TYPE_TEXT) {
        ESP_LOGW(TAG, "Rejecting non-text TCI frame; transmit audio is disabled");
        return ESP_FAIL;
    }
    char *context = nullptr;
    char *cmd = strtok_r(reinterpret_cast<char *>(payload), ";", &context);
    while (cmd) {
        const char *response = nullptr;
        if (std::strcmp(cmd, "audio_samplerate:48000") == 0) {
            response = "audio_samplerate:48000;";
        } else if (const char *format = tci_audio_format_command(cmd, rx_format)) {
            response = format;
            ESP_LOGI(TAG, "TCI RX audio format: %s, %u channel(s)",
                     rx_format.int16 ? "int16" : "float32", rx_format.channels);
        } else if (std::strcmp(cmd, "audio_start:0") == 0) {
            streaming.store(true);
            response = "audio_start:0;";
        } else if (std::strcmp(cmd, "audio_stop:0") == 0) {
            streaming.store(false);
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            if (ptt_requested.load() || transmitting.load()) {
                tci_stop_tx();
            }
#else
            tci_stop_tx();
#endif
            response = "audio_stop:0;";
        } else if (std::strcmp(cmd, "rx_enable:0,true") == 0) {
            response = "rx_enable:0,true;";
        } else if (std::strcmp(cmd, "split_enable:0") == 0) {
            response = split_enabled.load() ? "split_enable:0,true;" : "split_enable:0,false;";
        } else if (std::strcmp(cmd, "split_enable:0,true") == 0 ||
                   std::strcmp(cmd, "split_enable:0,false") == 0) {
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            const bool want_split = (cmd[15] == 't');
            if (want_split != split_enabled.exchange(want_split)) {
                cat_queue_raw(want_split ? "FT1;FT;" : "FT0;FT;");
                ESP_LOGI(TAG, "TCI requested K3 split %s", want_split ? "ON" : "OFF");
            }
            response = want_split ? "split_enable:0,true;" : "split_enable:0,false;";
#else
            response = "split_enable:0,false;";
#endif
        } else if (std::strcmp(cmd, "vfo:0,1") == 0 ||
                   std::strncmp(cmd, "vfo:0,1,", 8) == 0) {
            char vfo_b_reply[48];
            uint32_t b_hz = vfo_b_frequency.load();
            if (b_hz == 0) b_hz = frequency.load();
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            if (cmd[7] == ',') {
                uint32_t parsed_hz = 0;
                if (!parse_decimal(cmd + 8, parsed_hz) || parsed_hz == 0) {
                    ESP_LOGW(TAG, "Invalid TCI VFO B frequency: %s", cmd);
                    return ESP_FAIL;
                }
                if (parsed_hz != vfo_b_frequency.exchange(parsed_hz)) {
                    char cat[32];
                    std::snprintf(cat, sizeof(cat), "FB%011" PRIu32 ";", parsed_hz);
                    cat_queue_raw(cat);
                    ESP_LOGI(TAG, "TCI requested VFO B %" PRIu32 " Hz", parsed_hz);
                }
                b_hz = parsed_hz;
            }
#endif
            std::snprintf(vfo_b_reply, sizeof(vfo_b_reply), "vfo:0,1,%" PRIu32 ";", b_hz);
            err = send_text(req->handle, httpd_req_to_sockfd(req), vfo_b_reply);
            if (err != ESP_OK) {
                return err;
            }
        } else if (std::strncmp(cmd, "trx:", 4) == 0 ||
                   std::strncmp(cmd, "vfo:", 4) == 0 ||
                   std::strncmp(cmd, "modulation:", 11) == 0) {
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            CatControl control = {};
            if (!parse_tci_control(cmd, control)) {
                ESP_LOGW(TAG, "Invalid or unsupported TCI control: %s", cmd);
                tci_stop_tx();
                return ESP_FAIL;
            }
            if (control.kind == CatControlKind::Mode) {
                const char *mapped_mode = k3_mode_name(control.value, 0);
                if (mapped_mode && std::strcmp(cmd + 13, mapped_mode) != 0) {
                    ESP_LOGW(TAG, "TCI mode %s mapped to K3 %s (MD%" PRIu32 ")",
                             cmd + 13, mapped_mode, control.value);
                }
            }
            if (control.kind == CatControlKind::Ptt && control.value) {
                if (ptt_requested.load() && tx_source.load() == control.tci_audio) {
                    control.kind = CatControlKind::Query;
                }
            }
            if (control.kind == CatControlKind::Ptt && control.value) {
                if (control.tci_audio &&
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                    !audio_tx_ready()
#else
                    true
#endif
                ) {
                    ESP_LOGE(TAG, "TCI-source PTT rejected: USB transmit audio unavailable");
                    return ESP_FAIL;
                }
            }
            const uint32_t session = tci_session();
            const uint32_t tx_epoch = tci_tx_generation();
            if (control.kind == CatControlKind::Query) {
                if (std::strncmp(cmd, "trx:", 4) == 0) {
                    trx_status_dirty.store(true);
                }
                tci_audio_status();
                err = ESP_OK;
            } else if (control.kind == CatControlKind::Ptt && !control.value) {
                if (ptt_requested.load() || transmitting.load()) {
                    err = cat_queue_control(control, session);
                } else {
                    err = ESP_OK;
                }
                response = "trx:0,false;";
            } else {
                err = cat_queue_control(control, session);
            }
            if (err != ESP_OK) {
                return err;
            }
            if (control.kind == CatControlKind::Ptt && control.value) {
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                portENTER_CRITICAL(&tx_credit_mux);
#endif
                const bool activate = tci_control_session(session) &&
                    tci_tx_generation() == tx_epoch;
                if (activate) {
                    tx_generation.fetch_add(1);
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                    chrono_credit = 0;
                    tx_pending_frames = 0;
                    if (control.tci_audio) {
                        tx_watchdog.request(esp_timer_get_time(), transmitting.load());
                    } else {
                        tx_watchdog.cancel();
                    }
#endif
                    tx_source.store(control.tci_audio);
                    ptt_requested.store(true);
                }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
                portEXIT_CRITICAL(&tx_credit_mux);
#endif
                if (!activate) {
                    ESP_LOGW(TAG, "PTT request cancelled before activation");
                    tci_stop_tx();
                    return ESP_FAIL;
                }
            }
#else
            ESP_LOGW(TAG, "TCI transmit request rejected");
            if (std::strncmp(cmd, "trx:", 4) == 0) {
                response = "trx:0,false;";
            } else {
                char status[48];
                std::snprintf(status, sizeof(status), "vfo:0,0,%" PRIu32 ";", frequency.load());
                err = send_text(req->handle, httpd_req_to_sockfd(req), status);
                if (err != ESP_OK) {
                    return err;
                }
            }
#endif
        }
        if (response) {
            err = send_text(req->handle, httpd_req_to_sockfd(req), response);
            if (err != ESP_OK) {
                return err;
            }
        }
        cmd = strtok_r(nullptr, ";", &context);
    }
    return ESP_OK;
}

static esp_err_t start_server()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = tci_server_port.load();
    config.close_fn = close_client;
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    config.recv_wait_timeout = receive_timeout_seconds;
#endif
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    config.keep_alive_enable = true;
    config.keep_alive_idle = 5;
    config.keep_alive_interval = 2;
    config.keep_alive_count = 3;
#endif
    httpd_handle_t handle = nullptr;
    esp_err_t err = httpd_start(&handle, &config);
    if (err != ESP_OK) {
        return err;
    }
    httpd_uri_t uri = {};
    uri.uri = "/";
    uri.method = HTTP_GET;
    uri.handler = on_message;
    uri.is_websocket = true;
    uri.ws_post_handshake_cb = on_handshake;
    err = httpd_register_uri_handler(handle, &uri);
    if (err != ESP_OK) {
        httpd_stop(handle);
    } else {
        server.store(handle);
    }
    return err;
}

static bool read_line(char *out, size_t capacity, bool echo = true)
{
    static bool skip_lf = false;
    size_t length = 0;
    bool invalid = false;
    for (;;) {
        const int c = std::getchar();
        if (c == EOF) {
            clearerr(stdin);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (skip_lf) {
            skip_lf = false;
            if (c == '\n') {
                continue;
            }
        }
        if (c == '\r' || c == '\n') {
            skip_lf = (c == '\r');
            out[length] = '\0';
            if (echo) {
                std::printf("\n");
                std::fflush(stdout);
            }
            return !invalid;
        }
        if (c == '\b' || c == 127) {
            if (length > 0) {
                --length;
                if (echo) {
                    std::printf("\b \b");
                    std::fflush(stdout);
                }
            }
        } else if (c >= 32 && c <= 126) {
            if (length + 1 < capacity) {
                out[length++] = static_cast<char>(c);
                if (echo) {
                    std::putchar(c);
                    std::fflush(stdout);
                }
            } else {
                invalid = true;
            }
        } else {
            invalid = true;
        }
    }
}

#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
struct ConsoleSink {
    char *buf = nullptr;
    size_t cap = 0;
    size_t len = 0;
};
static SemaphoreHandle_t console_exec_mux = nullptr;
static SemaphoreHandle_t console_done_sem = nullptr;
static ConsoleSink *active_console_sink = nullptr;

static void console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void console_printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    if (active_console_sink && active_console_sink->buf && active_console_sink->cap > 0) {
        if (active_console_sink->len + 1 < active_console_sink->cap) {
            const int n = std::vsnprintf(active_console_sink->buf + active_console_sink->len,
                                         active_console_sink->cap - active_console_sink->len,
                                         fmt, args);
            if (n > 0) {
                const size_t added = static_cast<size_t>(n);
                active_console_sink->len =
                    (active_console_sink->len + added < active_console_sink->cap)
                        ? (active_console_sink->len + added)
                        : (active_console_sink->cap - 1);
            }
        }
    } else {
        std::vprintf(fmt, args);
    }
    va_end(args);
}

static void reboot_timer_cb(void *)
{
    esp_restart();
}

static void schedule_reboot()
{
    tci_stop_tx();
    streaming.store(false);
    static esp_timer_handle_t reboot_timer = nullptr;
    if (!reboot_timer) {
        esp_timer_create_args_t args = {};
        args.callback = reboot_timer_cb;
        args.name = "digibridge_reboot";
        if (esp_timer_create(&args, &reboot_timer) != ESP_OK) {
            esp_restart();
            return;
        }
    }
    esp_timer_start_once(reboot_timer, 300000);
}

struct AudioLevelRequest {
    AudioLevelCommand command;
    AudioLevelState state;
    esp_err_t result = ESP_FAIL;
    SemaphoreHandle_t done;
};

static void audio_level_work(void *arg)
{
    auto *request = static_cast<AudioLevelRequest *>(arg);
    // The HTTP server also owns TCI PTT requests, so they cannot start during a change.
    request->result = audio_level_control(request->command, request->state);
    xSemaphoreGive(request->done);
}

static void print_tci_status()
{
    if (digibridge_protocol_mode() == ProtocolMode::Icom) {
        console_printf("TCI server: disabled (use 'proto tci' or 'proto both').\n");
        const uint32_t hz = frequency.load();
        console_printf("K3 VFO A: %" PRIu32 " Hz.\n", hz);
        return;
    }
    const int fd = client_fd.load();
    char peer[sizeof(client_peer)];
    get_client_peer(peer, sizeof(peer));
    console_printf("TCI server: %s; port: %u; client: %s (%s); RX streaming: %s.\n",
                   server.load() ? "running" : "stopped", tci_server_port.load(),
                   fd >= 0 ? peer : "none",
                   fd >= 0 ? "occupied" : "available",
                   streaming.load() ? "enabled" : "disabled");
    const uint32_t hz = frequency.load();
    if (hz) {
        console_printf("K3 VFO A: %" PRIu32 " Hz.\n", hz);
    } else {
        console_printf("K3 VFO unavailable; new TCI connections will be refused.\n");
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) {
        console_printf("Cannot find Wi-Fi station interface for TCI status.\n");
        return;
    }
    esp_netif_ip_info_t info = {};
    const esp_err_t err = esp_netif_get_ip_info(netif, &info);
    if (err != ESP_OK) {
        console_printf("Cannot read TCI IP address: %s.\n", esp_err_to_name(err));
        return;
    }
    if (!esp_netif_is_netif_up(netif) || info.ip.addr == 0) {
        console_printf("TCI endpoint unavailable: Wi-Fi has no active IPv4 address.\n");
        return;
    }
    console_printf("TCI endpoint: ws://" IPSTR ":%u/\n", IP2STR(&info.ip), tci_server_port.load());
#if CONFIG_DIGIBRIDGE_WEB_UI
    char web_user[33] = {};
    if (web_ui_auth_username(web_user, sizeof(web_user))) {
        console_printf("Web UI: http://" IPSTR ":%u/ (login user: %s)\n",
                       IP2STR(&info.ip), static_cast<unsigned>(CONFIG_DIGIBRIDGE_WEB_PORT), web_user);
    } else {
        console_printf("Web UI: http://" IPSTR ":%u/ (LOCKED — run 'web auth' on USB serial console)\n",
                       IP2STR(&info.ip), static_cast<unsigned>(CONFIG_DIGIBRIDGE_WEB_PORT));
    }
#endif
}

static void disconnect_tci_client()
{
    const auto handle = server.load();
    const int fd = client_fd.load();
    if (!handle || fd < 0) {
        console_printf("No TCI client connected.\n");
        return;
    }
    char peer[sizeof(client_peer)];
    get_client_peer(peer, sizeof(peer));
    tci_stop_tx();
    streaming.store(false);
    generation.fetch_add(1);
    const esp_err_t err = request_end_client();
    if (err != ESP_OK) {
        console_printf("Cannot disconnect TCI client %s: %s\n", peer, esp_err_to_name(err));
        return;
    }
    console_printf("Disconnecting TCI client %s.\n", peer);
}

static bool load_wifi_credentials(char *ssid, size_t ssid_size,
                                  char *password, size_t password_size)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t ssid_len = ssid_size;
    size_t pass_len = password_size;
    const esp_err_t s_err = nvs_get_str(handle, kWifiNvsSsidKey, ssid, &ssid_len);
    const esp_err_t p_err = nvs_get_str(handle, kWifiNvsPassKey, password, &pass_len);
    nvs_close(handle);
    if (s_err != ESP_OK || p_err != ESP_OK ||
        std::strlen(ssid) == 0 || std::strlen(password) < 8) {
        std::memset(password, 0, password_size);
        return false;
    }
    return true;
}

static esp_err_t save_wifi_credentials(const char *ssid, const char *password)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, kWifiNvsSsidKey, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, kWifiNvsPassKey, password);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t clear_wifi_credentials()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    esp_err_t e1 = nvs_erase_key(handle, kWifiNvsSsidKey);
    if (e1 == ESP_ERR_NVS_NOT_FOUND) {
        e1 = ESP_OK;
    }
    esp_err_t e2 = nvs_erase_key(handle, kWifiNvsPassKey);
    if (e2 == ESP_ERR_NVS_NOT_FOUND) {
        e2 = ESP_OK;
    }
    err = (e1 != ESP_OK) ? e1 : e2;
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static bool load_wifi_tx_power_qdbm(int8_t &qdbm)
{
    return load_nvs_qdbm(kWifiNvsTxPowerKey, qdbm);
}

static esp_err_t save_wifi_tx_power_qdbm(int8_t qdbm)
{
    return save_nvs_qdbm(kWifiNvsTxPowerKey, qdbm);
}

static esp_err_t clear_wifi_tx_power_qdbm()
{
    return clear_nvs_key(kWifiNvsTxPowerKey);
}

static bool load_tci_port(uint16_t &port)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint16_t stored = 0;
    const esp_err_t err = nvs_get_u16(handle, kWifiNvsTciPortKey, &stored);
    nvs_close(handle);
    if (err != ESP_OK || stored == 0) {
        return false;
    }
    port = stored;
    return true;
}

static esp_err_t save_tci_port(uint16_t port)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u16(handle, kWifiNvsTciPortKey, port);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static bool load_static_ip_config(esp_netif_ip_info_t &info)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint8_t enabled = 0;
    uint32_t ip = 0;
    uint32_t mask = 0;
    uint32_t gw = 0;
    const bool ok = (nvs_get_u8(handle, kWifiNvsIpStaticKey, &enabled) == ESP_OK && enabled == 1 &&
                     nvs_get_u32(handle, kWifiNvsIpAddrKey, &ip) == ESP_OK && ip != 0 &&
                     nvs_get_u32(handle, kWifiNvsIpMaskKey, &mask) == ESP_OK && mask != 0 &&
                     nvs_get_u32(handle, kWifiNvsIpGwKey, &gw) == ESP_OK);
    nvs_close(handle);
    if (!ok) {
        return false;
    }
    info.ip.addr = ip;
    info.netmask.addr = mask;
    info.gw.addr = gw;
    return true;
}

static esp_err_t save_static_ip_config(const esp_netif_ip_info_t &info)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, kWifiNvsIpStaticKey, 1);
    if (err == ESP_OK) err = nvs_set_u32(handle, kWifiNvsIpAddrKey, info.ip.addr);
    if (err == ESP_OK) err = nvs_set_u32(handle, kWifiNvsIpMaskKey, info.netmask.addr);
    if (err == ESP_OK) err = nvs_set_u32(handle, kWifiNvsIpGwKey, info.gw.addr);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

static esp_err_t clear_static_ip_config()
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, kWifiNvsIpStaticKey, 0);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t apply_ip_config(esp_netif_t *netif, bool is_static,
                                 const esp_netif_ip_info_t *info)
{
    if (!netif) {
        return ESP_ERR_INVALID_STATE;
    }
    if (is_static) {
        esp_err_t err = esp_netif_dhcpc_stop(netif);
        if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
            return err;
        }
        err = esp_netif_set_ip_info(netif, info);
        if (err == ESP_OK) {
            wifi_static_ip_enabled.store(true);
        }
        return err;
    }
    esp_err_t err = esp_netif_dhcpc_start(netif);
    if (err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        wifi_static_ip_enabled.store(false);
    }
    return err;
}

static void set_tci_port_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    uint16_t new_port = kDefaultTciServerPort;
    bool reset_default = false;
    if (std::strcmp(arg, "default") == 0) {
        reset_default = true;
    } else {
        char *end = nullptr;
        const long parsed = std::strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || parsed < 1 || parsed > 65535) {
            console_printf("Invalid port; use 'tci port <1-65535|default>'.\n");
            return;
        }
        new_port = static_cast<uint16_t>(parsed);
    }
    const esp_err_t save_err = reset_default ? clear_nvs_key(kWifiNvsTciPortKey)
                                             : save_tci_port(new_port);
    if (save_err != ESP_OK) {
        console_printf("Could not save TCI port to NVS: %s\n", esp_err_to_name(save_err));
        return;
    }
    if (new_port == tci_server_port.load()) {
        console_printf("TCI port already %u (saved).\n", new_port);
        return;
    }
    tci_stop_tx();
    streaming.store(false);
    generation.fetch_add(1);
    const int fd = client_fd.exchange(-1);
    set_client_peer("none");
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
    }
    httpd_handle_t old_handle = server.exchange(nullptr);
    if (old_handle) {
        httpd_stop(old_handle);
    }
    tci_server_port.store(new_port);
    if (digibridge_protocol_mode() == ProtocolMode::Icom) {
        console_printf("TCI port set to %u and saved to NVS (TCI server currently disabled by 'proto icom').\n",
                       new_port);
        return;
    }
    const esp_err_t start_err = start_server();
    if (start_err != ESP_OK) {
        console_printf("TCI port %u saved, but server restart failed: %s (reboot to apply).\n",
                       new_port, esp_err_to_name(start_err));
        return;
    }
    console_printf("TCI port set to %u, saved to NVS, and server restarted.\n", new_port);
}

static void stop_tci_server()
{
    tci_stop_tx();
    streaming.store(false);
    generation.fetch_add(1);
    const int fd = client_fd.exchange(-1);
    set_client_peer("none");
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
    }
    httpd_handle_t old_handle = server.exchange(nullptr);
    if (old_handle) {
        httpd_stop(old_handle);
    }
}

static void handle_proto_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    if (*arg == '\0') {
        console_printf("Protocol mode: %s (options: tci | icom | both).\n",
                       digibridge_protocol_name(digibridge_protocol_mode()));
        return;
    }
    ProtocolMode next = ProtocolMode::Both;
    if (strcasecmp(arg, "tci") == 0) {
        next = ProtocolMode::Tci;
    } else if (strcasecmp(arg, "icom") == 0 || strcasecmp(arg, "icom-net") == 0 ||
               strcasecmp(arg, "icomnet") == 0 || strcasecmp(arg, "icom-lan") == 0) {
        next = ProtocolMode::Icom;
    } else if (strcasecmp(arg, "both") == 0) {
        next = ProtocolMode::Both;
    } else {
        console_printf("Invalid protocol '%s'. Use: proto [tci|icom|both]\n", arg);
        return;
    }
#if !CONFIG_DIGIBRIDGE_ICOM_LAN
    if (next == ProtocolMode::Icom) {
        console_printf("Icom LAN is disabled at build time (CONFIG_DIGIBRIDGE_ICOM_LAN=n).\n");
        return;
    }
#endif
    const esp_err_t save_err = save_nvs_u8(kWifiNvsProtoKey, static_cast<uint8_t>(next));
    if (save_err != ESP_OK) {
        console_printf("Could not save protocol mode to NVS: %s\n", esp_err_to_name(save_err));
        return;
    }
    active_protocol.store(static_cast<uint8_t>(next));
    const bool want_tci = (next != ProtocolMode::Icom);
    const bool want_icom = (next != ProtocolMode::Tci);
    icom_lan_set_enabled(want_icom);
    if (!want_tci) {
        stop_tci_server();
    } else if (!server.load()) {
        const esp_err_t start_err = start_server();
        if (start_err != ESP_OK) {
            console_printf("Protocol '%s' saved, but TCI server start failed: %s\n",
                           digibridge_protocol_name(next), esp_err_to_name(start_err));
            return;
        }
    }
    console_printf("Protocol mode set to %s (saved to NVS; applied live).\n",
                   digibridge_protocol_name(next));
}

static void handle_rig_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    if (*arg == '\0') {
        console_printf("Rig profile: %s (options: K3 | G90 | FT991A).\n",
                       digibridge_rig_name(digibridge_rig_type()));
        return;
    }
    RigType next = RigType::K3;
    if (strcasecmp(arg, "k3") == 0) {
        next = RigType::K3;
    } else if (strcasecmp(arg, "g90") == 0 || strcasecmp(arg, "xiegu") == 0) {
        next = RigType::G90;
    } else if (strcasecmp(arg, "ft991a") == 0 || strcasecmp(arg, "991a") == 0 ||
               strcasecmp(arg, "yaesu") == 0) {
        next = RigType::FT991A;
    } else {
        console_printf("Invalid rig '%s'. Use: rig [K3|G90|FT991A]\n", arg);
        return;
    }
    const esp_err_t save_err = save_nvs_u8(kWifiNvsRigKey, static_cast<uint8_t>(next));
    if (save_err != ESP_OK) {
        console_printf("Could not save rig profile to NVS: %s\n", esp_err_to_name(save_err));
        return;
    }
    if (digibridge_rig_type() != next) {
        tci_stop_tx();
        icom_lan_stop_tx();
    }
    active_rig.store(static_cast<uint8_t>(next));
    console_printf("Rig profile set to %s (saved to NVS; applied live).\n",
                   digibridge_rig_name(next));
}

static bool parse_ipv4(const char *text, esp_ip4_addr_t &out)
{
    in_addr addr = {};
    if (inet_pton(AF_INET, text, &addr) != 1) {
        return false;
    }
    out.addr = addr.s_addr;
    return true;
}

static void set_wifi_ip_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) {
        console_printf("Wi-Fi station interface not available.\n");
        return;
    }
    if (std::strcmp(arg, "dhcp") == 0) {
        const esp_err_t clear_err = clear_static_ip_config();
        if (clear_err != ESP_OK) {
            console_printf("Could not save DHCP mode to NVS: %s\n", esp_err_to_name(clear_err));
            return;
        }
        const esp_err_t err = apply_ip_config(netif, false, nullptr);
        if (err != ESP_OK) {
            console_printf("DHCP mode saved, but failed to apply live: %s (reboot to apply).\n",
                           esp_err_to_name(err));
            return;
        }
        console_printf("Wi-Fi IP set to DHCP and saved to NVS.\n");
        return;
    }
    char ip_str[20] = {};
    char mask_str[20] = {};
    char gw_str[20] = {};
    const int count = std::sscanf(arg, "%19s %19s %19s", ip_str, mask_str, gw_str);
    if (count < 1) {
        console_printf("Usage: wifi ip <ip> [netmask] [gateway] | wifi ip dhcp\n");
        return;
    }
    esp_netif_ip_info_t info = {};
    if (!parse_ipv4(ip_str, info.ip) || info.ip.addr == 0) {
        console_printf("Invalid IPv4 address '%s'.\n", ip_str);
        return;
    }
    esp_netif_ip_info_t current = {};
    const bool have_current = (esp_netif_get_ip_info(netif, &current) == ESP_OK &&
                               current.netmask.addr != 0);
    if (count >= 2) {
        if (!parse_ipv4(mask_str, info.netmask) || info.netmask.addr == 0) {
            console_printf("Invalid netmask '%s'.\n", mask_str);
            return;
        }
    } else if (have_current) {
        info.netmask = current.netmask;
    } else {
        parse_ipv4("255.255.255.0", info.netmask);
    }
    if (count >= 3) {
        if (!parse_ipv4(gw_str, info.gw)) {
            console_printf("Invalid gateway '%s'.\n", gw_str);
            return;
        }
    } else if (have_current && current.gw.addr != 0) {
        info.gw = current.gw;
    } else {
        info.gw.addr = (info.ip.addr & info.netmask.addr) | htonl(1);
    }

    const esp_err_t save_err = save_static_ip_config(info);
    if (save_err != ESP_OK) {
        console_printf("Could not save static IP to NVS: %s\n", esp_err_to_name(save_err));
        return;
    }
    const esp_err_t err = apply_ip_config(netif, true, &info);
    if (err != ESP_OK) {
        console_printf("Static IP saved to NVS, but failed to apply live: %s (reboot to apply).\n",
                       esp_err_to_name(err));
        return;
    }
    console_printf("Static IP set and saved: " IPSTR " mask " IPSTR " gw " IPSTR ".\n",
                   IP2STR(&info.ip), IP2STR(&info.netmask), IP2STR(&info.gw));
}

static bool load_wifi_bssid(uint8_t bssid[6])
{
    nvs_handle_t handle = 0;
    if (nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t len = 6;
    const esp_err_t err = nvs_get_blob(handle, kWifiNvsBssidKey, bssid, &len);
    nvs_close(handle);
    return (err == ESP_OK && len == 6);
}

static esp_err_t save_wifi_bssid(const uint8_t bssid[6])
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, kWifiNvsBssidKey, bssid, 6);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static bool parse_mac(const char *text, uint8_t out[6])
{
    unsigned int b[6] = {};
    int consumed = 0;
    if (std::sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x%n",
                    &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &consumed) != 6 ||
        text[consumed] != '\0') {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        out[i] = static_cast<uint8_t>(b[i]);
    }
    return true;
}

static esp_err_t apply_live_wifi_config(wifi_config_t *cfg)
{
    wifi_auto_reconnect.store(false);
    (void)esp_wifi_disconnect();
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 5; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(100));
        err = esp_wifi_set_config(WIFI_IF_STA, cfg);
        if (err == ESP_OK) {
            break;
        }
    }
    wifi_auto_reconnect.store(true);
    // Always reconnect even if set_config failed so Wi-Fi is never left stranded disconnected.
    (void)esp_wifi_connect();
    return err;
}

static void set_wifi_bssid_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    wifi_config_t cfg = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) {
        console_printf("Cannot read current Wi-Fi config.\n");
        return;
    }
    if (std::strcmp(arg, "auto") == 0) {
        (void)clear_nvs_key(kWifiNvsBssidKey);
        const bool was_pinned = cfg.sta.bssid_set || wifi_bssid_pinned.load();
        cfg.sta.bssid_set = false;
        std::memset(cfg.sta.bssid, 0, sizeof(cfg.sta.bssid));
        wifi_bssid_pinned.store(false);
        if (!was_pinned) {
            std::memset(&cfg, 0, sizeof(cfg));
            console_printf("Wi-Fi BSSID is already set to auto.\n");
            return;
        }
        const esp_err_t err = apply_live_wifi_config(&cfg);
        std::memset(&cfg, 0, sizeof(cfg));
        if (err != ESP_OK) {
            console_printf("Cleared BSSID in NVS, but live update failed: %s (reboot to apply).\n",
                           esp_err_to_name(err));
            return;
        }
        console_printf("Wi-Fi BSSID set to auto (saved); reconnecting...\n");
        return;
    }
    uint8_t bssid[6] = {};
    if (!parse_mac(arg, bssid)) {
        std::memset(&cfg, 0, sizeof(cfg));
        console_printf("Invalid BSSID '%s'; use 'wifi bssid aa:bb:cc:dd:ee:ff' or 'wifi bssid auto'.\n", arg);
        return;
    }
    const esp_err_t save_err = save_wifi_bssid(bssid);
    if (save_err != ESP_OK) {
        std::memset(&cfg, 0, sizeof(cfg));
        console_printf("Could not save BSSID to NVS: %s\n", esp_err_to_name(save_err));
        return;
    }
    wifi_ap_record_t ap = {};
    const bool already_on_ap =
        (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && std::memcmp(ap.bssid, bssid, 6) == 0);
    if ((cfg.sta.bssid_set && std::memcmp(cfg.sta.bssid, bssid, 6) == 0) || already_on_ap) {
        wifi_bssid_pinned.store(true);
        std::memset(&cfg, 0, sizeof(cfg));
        console_printf("Wi-Fi BSSID pinned to %02x:%02x:%02x:%02x:%02x:%02x (saved; already associated with this AP).\n",
                       bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
        return;
    }
    cfg.sta.bssid_set = true;
    std::memcpy(cfg.sta.bssid, bssid, 6);
    wifi_bssid_pinned.store(true);
    const esp_err_t err = apply_live_wifi_config(&cfg);
    std::memset(&cfg, 0, sizeof(cfg));
    if (err != ESP_OK) {
        console_printf("BSSID saved to NVS, but live update failed: %s (reboot to apply).\n", esp_err_to_name(err));
        return;
    }
    console_printf("Wi-Fi BSSID pinned to %02x:%02x:%02x:%02x:%02x:%02x (saved); reconnecting...\n",
                   bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
}

static void print_wifi_status()
{
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        console_printf("Wi-Fi SSID: %s; BSSID: %02x:%02x:%02x:%02x:%02x:%02x (%s); ch: %u; RSSI: %d dBm.\n",
                       reinterpret_cast<const char *>(ap.ssid),
                       ap.bssid[0], ap.bssid[1], ap.bssid[2],
                       ap.bssid[3], ap.bssid[4], ap.bssid[5],
                       wifi_bssid_pinned.load() ? "pinned" : "auto",
                       ap.primary, ap.rssi);
    } else {
        console_printf("Wi-Fi: not associated (%s).\n",
                       wifi_bssid_pinned.load() ? "BSSID pinned" : "BSSID auto");
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {};
    if (netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
        console_printf("IP (%s): " IPSTR " mask " IPSTR " gw " IPSTR ".\n",
                       wifi_static_ip_enabled.load() ? "static" : "DHCP",
                       IP2STR(&info.ip), IP2STR(&info.netmask), IP2STR(&info.gw));
    } else {
        console_printf("IP (%s): none.\n", wifi_static_ip_enabled.load() ? "static" : "DHCP");
    }
    int8_t qdbm = 0;
    if (esp_wifi_get_max_tx_power(&qdbm) == ESP_OK) {
        console_printf("Wi-Fi max TX power: %d.%02d dBm (%s; raw=%d quarter-dBm; PHY cap=%d dBm).\n",
                       qdbm / 4, (qdbm % 4) * 25,
                       wifi_tx_power_auto.load() ? "auto" : "manual, saved",
                       qdbm, CONFIG_ESP_PHY_MAX_WIFI_TX_POWER);
    }
    console_printf("Note: ESP32-S3 has no software Wi-Fi RX attenuation control (internal AGC only).\n");
}

static void set_wifi_tx_power_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    if (std::strcmp(arg, "auto") == 0) {
        wifi_tx_power_auto.store(true);
        wifi_auto_saved_qdbm.store(0);
        wifi_tx_power_reset.store(true);
        const esp_err_t clear_err = clear_wifi_tx_power_qdbm();
        if (clear_err != ESP_OK) {
            ESP_LOGW(TAG, "Could not clear saved Wi-Fi TX power: %s", esp_err_to_name(clear_err));
        }
        (void)clear_nvs_key(kWifiNvsAutoTxPowerKey);
        const esp_err_t err = esp_wifi_set_max_tx_power(56);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Could not set Wi-Fi TX power to 14 dBm: %s", esp_err_to_name(err));
        }
        console_printf("Wi-Fi TX power set to auto (starting at 14.00 dBm; steps down 14->11->8 dBm on stalls, up to 20 dBm if RSSI <= -70 dBm).\n");
        return;
    }
    char *end = nullptr;
    const long dbm = std::strtol(arg, &end, 10);
    if (end == arg || *end != '\0' || dbm < 2 || dbm > 20) {
        console_printf("Invalid TX power; use 'wifi txpower <2-20|auto>'.\n");
        return;
    }
    const int8_t requested = static_cast<int8_t>(dbm * 4);
    const esp_err_t err = esp_wifi_set_max_tx_power(requested);
    if (err != ESP_OK) {
        console_printf("Failed to set Wi-Fi TX power: %s\n", esp_err_to_name(err));
        return;
    }
    wifi_tx_power_auto.store(false);
    int8_t actual = 0;
    esp_wifi_get_max_tx_power(&actual);
    const esp_err_t save_err = save_wifi_tx_power_qdbm(requested);
    if (save_err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi TX power applied but not saved to NVS: %s", esp_err_to_name(save_err));
    }
    console_printf("Wi-Fi max TX power set to %d.%02d dBm (manual, saved; requested %ld dBm).\n",
                   actual / 4, (actual % 4) * 25, dbm);
}

static void print_audio_state(const AudioLevelState &state)
{
    console_printf("RX software: %u%%. TX USB: %s; ready: %s; controls: %s.\n",
                   state.rx_percent,
                   state.tx_connected ? "connected" : "disconnected",
                   state.tx_ready ? "true" : "false",
                   state.tx_controls_available ? "available" : "unavailable");
    if (state.tx_connected && state.tx_controls_available) {
        console_printf("TX last verified: %.4f dB, mute=%s; range %.4f..%.4f dB, step %.4f dB.\n",
                       state.tx_db / 256.0, state.tx_muted ? "true" : "false",
                       state.tx_min / 256.0, state.tx_max / 256.0,
                       state.tx_res / 256.0);
        if (state.tx_percent >= 0) {
            console_printf("TX requested/saved: %d%% (not a measured percentage).\n",
                           state.tx_percent);
        } else {
            console_printf("TX hardware unchanged; no saved level request.\n");
        }
    }
}

static void print_full_status(SemaphoreHandle_t done)
{
    const uint64_t uptime_s = static_cast<uint64_t>(esp_timer_get_time() / 1000000);
    console_printf("--- DigiBridge Status ---\n");
    console_printf("Board: %s; uptime: %" PRIu64 " s; heap: %" PRIu32 " (largest %" PRIu32 "); log: %s.\n",
                   digibridge::kBoardName, uptime_s,
                   esp_get_free_heap_size(),
                   static_cast<uint32_t>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
                   log_preset_name(current_log_preset));
    console_printf("Protocol: %s; Rig: %s.\n",
                   digibridge_protocol_name(digibridge_protocol_mode()),
                   digibridge_rig_name(digibridge_rig_type()));
    print_wifi_status();
    print_tci_status();
#if CONFIG_DIGIBRIDGE_ICOM_LAN
    {
        char icom_buf[160];
        icom_lan_status(icom_buf, sizeof(icom_buf));
        console_printf("%s\n", icom_buf);
    }
#endif
    LastTciInterval snap = {};
    portENTER_CRITICAL(&last_interval_mux);
    snap = last_tci_interval;
    portEXIT_CRITICAL(&last_interval_mux);
    if (snap.valid) {
        console_printf("Last TCI interval: captured=%" PRIu32 " sent=%" PRIu32
                       " dropped=%" PRIu32 " frames (total drops=%" PRIu32 " pkts); "
                       "send avg=%" PRIu32 " max=%" PRIu32 " ms; queue max=%" PRIu32
                       " ms; muted=%" PRIu32 " frames.\n",
                       snap.captured, snap.sent, snap.dropped, audio_drops.load(),
                       snap.avg_send_ms, snap.max_send_ms, snap.max_queue_ms, snap.muted);
    } else {
        console_printf("Last TCI interval: none yet.\n");
    }
    AudioLevelRequest req = {};
    req.command.action = AudioLevelAction::Status;
    req.done = done;
    const auto handle = server.load();
    if (handle && done && httpd_queue_work(handle, audio_level_work, &req) == ESP_OK) {
        xSemaphoreTake(done, portMAX_DELAY);
        if (req.result == ESP_OK) {
            print_audio_state(req.state);
        } else {
            console_printf("Audio status unavailable: %s.\n", esp_err_to_name(req.result));
        }
    } else if (!handle) {
        req.result = audio_level_control(req.command, req.state);
        if (req.result == ESP_OK) {
            print_audio_state(req.state);
        } else {
            console_printf("Audio status unavailable: %s.\n", esp_err_to_name(req.result));
        }
    } else {
        console_printf("Audio status unavailable.\n");
    }
    console_printf("-------------------------\n");
}

static void print_console_help()
{
    console_printf(
        "--- DigiBridge Console Help ---\n"
        "  help | ?                    Show this help menu\n"
        "  status                      Show rolled-up system, Wi-Fi, TCI, and audio status\n"
        "  log [off|error|warn|tci|info]\n"
        "                              Show or set log output (current: %s)\n"
        "                              off=none, error=errors, warn=warnings+errors,\n"
        "                              tci=TCI stats + warnings, info=all\n"
        "  tci                         Show TCI endpoint, client IP, streaming, VFO A\n"
        "  tci port <1-65535|default>  Set/save TCI server port and restart server\n"
        "  tci disconnect              Disconnect the active TCI client immediately\n"
        "  proto [tci|icom|both]       Show or switch network protocol (current: %s)\n"
        "  rig [K3|G90|FT991A]         Show or switch rig CAT profile (current: %s)\n"
        "  icom                        Show Icom LAN (IC-705) server status\n"
        "  icom auth                   Set/save Icom LAN username/password (USB serial only)\n"
        "  wifi                        Show AP SSID, BSSID, channel, RSSI, IP, TX power\n"
        "  wifi set                    Change/save Wi-Fi SSID and password live (USB serial only)\n"
        "  wifi ip <ip> [mask] [gw]    Set/save static IPv4 (or 'wifi ip dhcp')\n"
        "  wifi bssid <mac|auto>       Pin/save AP BSSID (aa:bb:cc:dd:ee:ff) or auto\n"
        "  wifi txpower <2-20|auto>    Pin/save TX power (dBm) or enable auto backoff\n"
        "  wifi clear                  Erase saved Wi-Fi SSID/password from NVS\n"
        "  audio                       Show RX software level and TX USB codec state\n"
        "  audio rx <0-800>            Set/save RX software gain (0 mute, 100 unity, >100 boost)\n"
        "  audio tx <0-100>            Set/save TX USB codec volume (0 mute, 1-100 range)\n"
        "  web                         Show Web UI login status\n"
        "  web auth                    Set or reset Web UI username/password (USB serial only)\n"
        "  web clear                   Lock Web UI by clearing saved login (USB serial only)\n"
        "  reboot                      Stop TX and restart DigiBridge\n"
        "Tip: run 'log off' or 'log error' to keep menus from scrolling off screen.\n",
        log_preset_name(current_log_preset),
        digibridge_protocol_name(digibridge_protocol_mode()),
        digibridge_rig_name(digibridge_rig_type()));
}

static void handle_log_cmd(const char *arg)
{
    while (*arg == ' ') {
        ++arg;
    }
    if (*arg == '\0') {
        console_printf("Log level: %s (options: off | error | warn | tci | info).\n",
                       log_preset_name(current_log_preset));
        return;
    }
    if (std::strcmp(arg, "off") == 0) {
        apply_log_preset(LogPreset::Off);
    } else if (std::strcmp(arg, "error") == 0) {
        apply_log_preset(LogPreset::Error);
    } else if (std::strcmp(arg, "warn") == 0) {
        apply_log_preset(LogPreset::Warn);
    } else if (std::strcmp(arg, "tci") == 0) {
        apply_log_preset(LogPreset::Tci);
    } else if (std::strcmp(arg, "info") == 0) {
        apply_log_preset(LogPreset::Info);
    } else {
        console_printf("Invalid log level '%s'. Use: log [off|error|warn|tci|info]\n", arg);
        return;
    }
    console_printf("Log level set to %s.\n", log_preset_name(current_log_preset));
}

static void prompt_web_auth_serial()
{
    esp_log_level_set("*", ESP_LOG_NONE);
    char user[33] = {};
    char pass1[64] = {};
    char pass2[64] = {};
    std::printf("\nWeb UI username (1-32 chars, no ':'): ");
    std::fflush(stdout);
    const bool u_ok = read_line(user, sizeof(user), true);
    std::printf("Web UI password (not echoed; 6-63 chars): ");
    std::fflush(stdout);
    const bool p1_ok = read_line(pass1, sizeof(pass1), false);
    std::printf("\nConfirm Web UI password (not echoed): ");
    std::fflush(stdout);
    const bool p2_ok = read_line(pass2, sizeof(pass2), false);
    std::printf("\n");
    apply_log_preset(current_log_preset);

    if (!u_ok || !p1_ok || !p2_ok) {
        std::printf("Invalid input; Web UI credentials unchanged.\n");
    } else if (std::strcmp(pass1, pass2) != 0) {
        std::printf("Passwords did not match; Web UI credentials unchanged.\n");
    } else {
        const esp_err_t err = web_ui_set_auth(user, pass1);
        if (err == ESP_OK) {
            std::printf("Web UI credentials saved for user '%s' (salted hash in NVS).\n", user);
        } else {
            std::printf("Invalid username/password (user 1-32 chars without ':', password 6-63 chars) or NVS error: %s\n",
                        esp_err_to_name(err));
        }
    }
    std::memset(pass1, 0, sizeof(pass1));
    std::memset(pass2, 0, sizeof(pass2));
}

static bool prompt_wifi_credentials(char *ssid, size_t ssid_size,
                                    char *password, size_t password_size,
                                    bool allow_empty_ssid);

static void set_wifi_credentials_live()
{
    char new_ssid[33] = {};
    char new_pass[64] = {};
    if (!prompt_wifi_credentials(new_ssid, sizeof(new_ssid), new_pass, sizeof(new_pass), true)) {
        std::printf("Wi-Fi credentials unchanged.\n");
        return;
    }
    wifi_config_t cfg = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) {
        std::memset(new_pass, 0, sizeof(new_pass));
        std::printf("Saved to NVS, but could not read active Wi-Fi config; reboot to apply.\n");
        return;
    }
    std::memset(cfg.sta.ssid, 0, sizeof(cfg.sta.ssid));
    std::memset(cfg.sta.password, 0, sizeof(cfg.sta.password));
    std::memcpy(cfg.sta.ssid, new_ssid, std::strlen(new_ssid));
    std::memcpy(cfg.sta.password, new_pass, std::strlen(new_pass));
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    std::memset(new_pass, 0, sizeof(new_pass));
    const esp_err_t err = apply_live_wifi_config(&cfg);
    std::memset(&cfg, 0, sizeof(cfg));
    if (err != ESP_OK) {
        std::printf("Saved to NVS, but live update failed: %s (reboot to apply).\n",
                    esp_err_to_name(err));
        return;
    }
    std::printf("Wi-Fi credentials updated for '%s'; reconnecting live...\n", new_ssid);
}

static void execute_console_command(const char *raw_command, SemaphoreHandle_t done)
{
    const bool from_web = (active_console_sink != nullptr);
    char buf[96] = {};
    std::snprintf(buf, sizeof(buf), "%s", raw_command ? raw_command : "");
    char *command = buf;
    while (*command == ' ' || *command == '\t' || *command == '\r' || *command == '\n') {
        ++command;
    }
    size_t length = std::strlen(command);
    while (length && (command[length - 1] == ' ' || command[length - 1] == '\t' ||
                      command[length - 1] == '\r' || command[length - 1] == '\n')) {
        command[--length] = '\0';
    }
    if (length == 0) {
        return;
    }
    if (std::strcmp(command, "help") == 0 || std::strcmp(command, "?") == 0) {
        print_console_help();
        return;
    }
    if (std::strcmp(command, "status") == 0) {
        print_full_status(done);
        return;
    }
    if (std::strcmp(command, "reboot") == 0) {
        console_printf("Rebooting DigiBridge...\n");
        schedule_reboot();
        return;
    }
    if (std::strcmp(command, "web") == 0) {
        char web_user[33] = {};
        if (web_ui_auth_username(web_user, sizeof(web_user))) {
            console_printf("Web UI login: configured (user: %s); set/reset via USB serial 'web auth'.\n", web_user);
        } else {
            console_printf("Web UI login: NOT configured (Web UI locked; run 'web auth' on USB serial console).\n");
        }
        return;
    }
    if (std::strcmp(command, "web auth") == 0) {
        if (from_web) {
            console_printf("Refused: 'web auth' is only allowed on the USB serial console.\n");
            return;
        }
        prompt_web_auth_serial();
        return;
    }
    if (std::strcmp(command, "web clear") == 0) {
        if (from_web) {
            console_printf("Refused: 'web clear' is only allowed on the USB serial console.\n");
            return;
        }
        const esp_err_t err = web_ui_clear_auth();
        if (err == ESP_OK) {
            console_printf("Web UI credentials cleared; Web UI is now locked until 'web auth' is run.\n");
        } else {
            console_printf("Cannot clear Web UI credentials: %s\n", esp_err_to_name(err));
        }
        return;
    }
    if (std::strcmp(command, "log") == 0) {
        handle_log_cmd("");
        return;
    }
    if (std::strncmp(command, "log ", 4) == 0) {
        handle_log_cmd(command + 4);
        return;
    }
    if (std::strcmp(command, "tci") == 0) {
        print_tci_status();
        return;
    }
    if (std::strcmp(command, "proto") == 0) {
        handle_proto_cmd("");
        return;
    }
    if (std::strncmp(command, "proto ", 6) == 0) {
        handle_proto_cmd(command + 6);
        return;
    }
    if (std::strcmp(command, "rig") == 0) {
        handle_rig_cmd("");
        return;
    }
    if (std::strncmp(command, "rig ", 4) == 0) {
        handle_rig_cmd(command + 4);
        return;
    }
#if CONFIG_DIGIBRIDGE_ICOM_LAN
    if (std::strcmp(command, "icom") == 0) {
        char icom_buf[160];
        icom_lan_status(icom_buf, sizeof(icom_buf));
        console_printf("%s\n", icom_buf);
        return;
    }
    if (std::strcmp(command, "icom auth") == 0) {
        if (from_web) {
            console_printf("Refused over HTTP; run 'icom auth' on USB serial.\n");
            return;
        }
        esp_log_level_set("*", ESP_LOG_NONE);
        char new_user[24] = {};
        char new_pass[24] = {};
        std::printf("\nIcom LAN username (1-16 chars, empty to cancel): ");
        std::fflush(stdout);
        const bool u_ok = read_line(new_user, sizeof(new_user), true);
        if (!u_ok || !new_user[0]) {
            apply_log_preset(current_log_preset);
            std::printf("Cancelled.\n");
            return;
        }
        std::printf("Icom LAN password (1-16 chars, not echoed): ");
        std::fflush(stdout);
        const bool p_ok = read_line(new_pass, sizeof(new_pass), false);
        std::printf("\n");
        apply_log_preset(current_log_preset);
        if (!p_ok || !new_pass[0]) {
            std::memset(new_pass, 0, sizeof(new_pass));
            std::printf("Cancelled.\n");
            return;
        }
        const esp_err_t err = icom_lan_set_credentials(new_user, new_pass);
        std::memset(new_pass, 0, sizeof(new_pass));
        if (err == ESP_OK) {
            std::printf("Icom LAN credentials saved for user '%s'.\n", new_user);
        } else {
            std::printf("Failed to save Icom LAN credentials: %s\n", esp_err_to_name(err));
        }
        return;
    }
#endif
    if (std::strncmp(command, "tci port ", 9) == 0) {
        set_tci_port_cmd(command + 9);
        return;
    }
    if (std::strcmp(command, "tci disconnect") == 0) {
        disconnect_tci_client();
        return;
    }
    if (std::strcmp(command, "wifi") == 0) {
        print_wifi_status();
        return;
    }
    if (std::strcmp(command, "wifi set") == 0) {
        if (from_web) {
            console_printf("Refused: 'wifi set' is only allowed on the USB serial console.\n");
            return;
        }
        set_wifi_credentials_live();
        return;
    }
    if (std::strncmp(command, "wifi ip ", 8) == 0) {
        set_wifi_ip_cmd(command + 8);
        return;
    }
    if (std::strncmp(command, "wifi bssid ", 11) == 0) {
        set_wifi_bssid_cmd(command + 11);
        return;
    }
    if (std::strncmp(command, "wifi txpower ", 13) == 0) {
        set_wifi_tx_power_cmd(command + 13);
        return;
    }
    if (std::strncmp(command, "wifi tx ", 8) == 0) {
        set_wifi_tx_power_cmd(command + 8);
        return;
    }
    if (std::strcmp(command, "wifi clear") == 0) {
        if (from_web) {
            console_printf("Refused: 'wifi clear' is only allowed on the USB serial console.\n");
            return;
        }
        const esp_err_t clear_err = clear_wifi_credentials();
        if (clear_err == ESP_OK) {
            console_printf("Saved Wi-Fi credentials cleared from NVS; reboot to enter new SSID/password.\n");
        } else {
            console_printf("Cannot clear Wi-Fi credentials: %s\n", esp_err_to_name(clear_err));
        }
        return;
    }
    AudioLevelRequest request = {};
    request.done = done;
    if (!parse_audio_level_command(command, request.command)) {
        console_printf("Unknown command '%s'; type 'help' for commands.\n", command);
        return;
    }
    if (request.command.action == AudioLevelAction::Help) {
        print_console_help();
        return;
    }
    const auto handle = server.load();
    if (handle && done) {
        esp_err_t err = httpd_queue_work(handle, audio_level_work, &request);
        if (err != ESP_OK) {
            console_printf("Cannot queue audio command: %s\n", esp_err_to_name(err));
            return;
        }
        xSemaphoreTake(done, portMAX_DELAY);
    } else if (!handle) {
        request.result = audio_level_control(request.command, request.state);
    } else {
        console_printf("Audio command unavailable.\n");
        return;
    }
    if (request.result != ESP_OK) {
        console_printf("Audio command failed: %s; check logs before retrying.\n",
                       esp_err_to_name(request.result));
        return;
    }
    if (request.command.action == AudioLevelAction::Rx ||
        request.command.action == AudioLevelAction::Tx) {
        console_printf("Audio level applied and saved.\n");
    }
    print_audio_state(request.state);
}

void tci_console_exec(const char *command, char *reply, size_t reply_size)
{
    if (!reply || reply_size == 0) {
        return;
    }
    reply[0] = '\0';
    if (!console_exec_mux || !console_done_sem) {
        std::snprintf(reply, reply_size, "Console not initialized yet.\n");
        return;
    }
    if (xSemaphoreTake(console_exec_mux, pdMS_TO_TICKS(5000)) != pdTRUE) {
        std::snprintf(reply, reply_size, "Console busy; try again.\n");
        return;
    }
    ConsoleSink sink{reply, reply_size, 0};
    active_console_sink = &sink;
    execute_console_command(command, console_done_sem);
    active_console_sink = nullptr;
    xSemaphoreGive(console_exec_mux);
}

static void audio_console()
{
    std::printf("Console ready. Type 'help' for commands (use 'log off' to pause log scrolling).\n");
    if (!console_exec_mux || !console_done_sem) {
        ESP_LOGE(TAG, "Console synchronization primitives not initialized");
        return;
    }
    for (;;) {
        char line[96];
        std::printf("> ");
        std::fflush(stdout);
        if (!read_line(line, sizeof(line))) {
            std::printf("Invalid console input; type 'help' for commands.\n");
            continue;
        }
        xSemaphoreTake(console_exec_mux, portMAX_DELAY);
        active_console_sink = nullptr;
        execute_console_command(line, console_done_sem);
        xSemaphoreGive(console_exec_mux);
    }
}
#else
void tci_console_exec(const char *, char *reply, size_t reply_size)
{
    if (reply && reply_size > 0) {
        std::snprintf(reply, reply_size, "Console commands require CONFIG_DIGIBRIDGE_TCI_TX_AUDIO.\n");
    }
}
#endif

static void wifi_event(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (wifi_auto_reconnect.load()) {
            ESP_ERROR_CHECK(esp_wifi_connect());
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_has_ip.store(false);
        icom_lan_set_network_up(false, 0);
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
        network_up.store(false);
        generation.fetch_add(1);
#endif
        tci_stop_tx();
        icom_lan_stop_tx();
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
        const int fd = client_fd.load();
        if (fd >= 0) {
            (void)request_end_client();
        }
#endif
        if (wifi_auto_reconnect.load()) {
            ESP_LOGW(TAG, "Wi-Fi disconnected; retrying");
            const esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Wi-Fi reconnect failed: %s", esp_err_to_name(err));
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        wifi_has_ip.store(true);
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
        network_up.store(true);
#endif
        if (wifi_got_ip_sem) {
            xSemaphoreGive(wifi_got_ip_sem);
        }
        const auto *event = static_cast<ip_event_got_ip_t *>(data);
        icom_lan_set_network_up(true, ntohl(event->ip_info.ip.addr));
        ESP_LOGI(TAG, "TCI endpoint ws://" IPSTR ":%u/",
                 IP2STR(&event->ip_info.ip), tci_server_port.load());
#if CONFIG_DIGIBRIDGE_WEB_UI
        ESP_LOGI(TAG, "Web UI http://" IPSTR ":%u/ (trusted LAN only)",
                 IP2STR(&event->ip_info.ip), static_cast<unsigned>(CONFIG_DIGIBRIDGE_WEB_PORT));
#endif
        int8_t tx_power = 0;
        const esp_err_t power_err = esp_wifi_get_max_tx_power(&tx_power);
        if (power_err == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi TX ceiling: driver=%d.%02d dBm (raw=%d quarter-dBm); PHY=%d dBm",
                     tx_power / 4, (tx_power % 4) * 25, tx_power,
                     CONFIG_ESP_PHY_MAX_WIFI_TX_POWER);
        } else {
            ESP_LOGW(TAG, "Wi-Fi TX ceiling unavailable: %s", esp_err_to_name(power_err));
        }
    }
}

static bool prompt_wifi_credentials(char *ssid, size_t ssid_size,
                                    char *password, size_t password_size,
                                    bool allow_empty_ssid)
{
    esp_log_level_set("*", ESP_LOG_NONE);
    for (;;) {
        if (allow_empty_ssid) {
            std::printf("\nWi-Fi SSID (saved to NVS; press Enter to keep retrying): ");
        } else {
            std::printf("\nWi-Fi SSID (serial input; saved to NVS): ");
        }
        std::fflush(stdout);
        const bool ssid_ok = read_line(ssid, ssid_size);
        if (allow_empty_ssid && ssid_ok && std::strlen(ssid) == 0) {
            std::printf("\n");
            apply_log_preset(current_log_preset);
            return false;
        }
        std::printf("\nWi-Fi WPA2 password (not echoed; saved to NVS): ");
        std::fflush(stdout);
        const bool password_ok = read_line(password, password_size, false);
        std::printf("\n");
        if (ssid_ok && password_ok && std::strlen(ssid) > 0 &&
            std::strlen(password) >= 8) {
            const esp_err_t save_err = save_wifi_credentials(ssid, password);
            apply_log_preset(current_log_preset);
            if (save_err != ESP_OK) {
                ESP_LOGW(TAG, "Could not save Wi-Fi credentials to NVS: %s",
                         esp_err_to_name(save_err));
            } else {
                ESP_LOGI(TAG, "Saved Wi-Fi credentials for '%s' to NVS", ssid);
            }
            return true;
        }
        std::memset(password, 0, password_size);
        std::printf("Invalid ASCII input or SSID/password length (password >= 8 chars); try again.\n");
    }
}

static void network_task(void *)
{
    if (!uart_is_driver_installed(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM))) {
        const esp_err_t uart_err = uart_driver_install(
            static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), 256, 0, 0, nullptr, 0);
        if (uart_err == ESP_OK) {
            uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
        } else {
            ESP_LOGW(TAG, "UART RX driver install failed (%s); using polling stdin",
                     esp_err_to_name(uart_err));
        }
    }
    if (uart_vfs_dev_port_set_rx_line_endings(CONFIG_ESP_CONSOLE_UART_NUM,
                                               ESP_LINE_ENDINGS_LF) != 0) {
        ESP_LOGE(TAG, "Cannot configure serial input line endings");
        vTaskDelete(nullptr);
        return;
    }
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    uint8_t saved_proto = static_cast<uint8_t>(kDefaultProtocolMode);
    if (load_nvs_u8(kWifiNvsProtoKey, saved_proto) && saved_proto <= static_cast<uint8_t>(ProtocolMode::Icom)) {
        active_protocol.store(saved_proto);
    }
    uint8_t saved_rig = static_cast<uint8_t>(RigType::G90);
    if (load_nvs_u8(kWifiNvsRigKey, saved_rig) && saved_rig <= static_cast<uint8_t>(RigType::FT991A)) {
        active_rig.store(saved_rig);
    }
    icom_lan_set_enabled(digibridge_protocol_mode() != ProtocolMode::Tci);
    ESP_LOGI(TAG, "Active protocol: %s; rig profile: %s",
             digibridge_protocol_name(digibridge_protocol_mode()),
             digibridge_rig_name(digibridge_rig_type()));

    wifi_got_ip_sem = xSemaphoreCreateBinary();
    if (!wifi_got_ip_sem) {
        ESP_LOGE(TAG, "Cannot create Wi-Fi connect semaphore");
        vTaskDelete(nullptr);
        return;
    }

    char ssid[33] = {};
    char password[64] = {};
    if (load_wifi_credentials(ssid, sizeof(ssid), password, sizeof(password))) {
        ESP_LOGI(TAG, "Restored Wi-Fi SSID '%s' from NVS (use 'wifi clear' to change)", ssid);
    } else {
        prompt_wifi_credentials(ssid, sizeof(ssid), password, sizeof(password), false);
    }

    uint16_t saved_port = kDefaultTciServerPort;
    if (load_tci_port(saved_port)) {
        tci_server_port.store(saved_port);
        ESP_LOGI(TAG, "Restored TCI port %u from NVS", saved_port);
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    if (!sta_netif) {
        ESP_LOGE(TAG, "Cannot create Wi-Fi station interface");
        vTaskDelete(nullptr);
        return;
    }
    esp_netif_ip_info_t static_info = {};
    if (load_static_ip_config(static_info)) {
        const esp_err_t ip_err = apply_ip_config(sta_netif, true, &static_info);
        if (ip_err == ESP_OK) {
            ESP_LOGI(TAG, "Restored static IP " IPSTR " mask " IPSTR " gw " IPSTR " from NVS",
                     IP2STR(&static_info.ip), IP2STR(&static_info.netmask), IP2STR(&static_info.gw));
        } else {
            ESP_LOGW(TAG, "Could not apply saved static IP: %s", esp_err_to_name(ip_err));
        }
    }
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, nullptr));
    wifi_config_t config = {};
    std::memcpy(config.sta.ssid, ssid, std::strlen(ssid));
    std::memcpy(config.sta.password, password, std::strlen(password));
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    uint8_t saved_bssid[6] = {};
    if (load_wifi_bssid(saved_bssid)) {
        config.sta.bssid_set = true;
        std::memcpy(config.sta.bssid, saved_bssid, 6);
        wifi_bssid_pinned.store(true);
        ESP_LOGI(TAG, "Pinning Wi-Fi to BSSID %02x:%02x:%02x:%02x:%02x:%02x from NVS",
                 saved_bssid[0], saved_bssid[1], saved_bssid[2],
                 saved_bssid[3], saved_bssid[4], saved_bssid[5]);
    }
    std::memset(password, 0, sizeof(password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    std::memset(&config, 0, sizeof(config));
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    console_exec_mux = xSemaphoreCreateMutex();
    console_done_sem = xSemaphoreCreateBinary();
#endif
    if (digibridge_protocol_mode() != ProtocolMode::Icom) {
        const esp_err_t server_err = start_server();
        if (server_err != ESP_OK) {
            ESP_LOGE(TAG, "TCI server startup failed: %s", esp_err_to_name(server_err));
            vTaskDelete(nullptr);
            return;
        }
    } else {
        ESP_LOGI(TAG, "TCI server disabled by saved 'proto icom' setting");
    }
#if CONFIG_DIGIBRIDGE_WEB_UI
    if (start_web_ui() != ESP_OK) {
        ESP_LOGW(TAG, "Continuing without web UI");
    }
#endif
    wifi_auto_reconnect.store(true);
    ESP_ERROR_CHECK(esp_wifi_start());
    int8_t saved_qdbm = 0;
    if (load_wifi_tx_power_qdbm(saved_qdbm)) {
        wifi_tx_power_auto.store(false);
        const esp_err_t pwr_err = esp_wifi_set_max_tx_power(saved_qdbm);
        if (pwr_err == ESP_OK) {
            ESP_LOGI(TAG, "Restored manual Wi-Fi max TX power %d.%02d dBm from NVS",
                     saved_qdbm / 4, (saved_qdbm % 4) * 25);
        } else {
            ESP_LOGW(TAG, "Could not apply saved Wi-Fi TX power: %s", esp_err_to_name(pwr_err));
        }
    } else {
        wifi_tx_power_auto.store(true);
        int8_t auto_qdbm = 0;
        if (load_nvs_qdbm(kWifiNvsAutoTxPowerKey, auto_qdbm)) {
            wifi_auto_saved_qdbm.store(auto_qdbm);
            wifi_tx_power_reset.store(true);
            const esp_err_t pwr_err = esp_wifi_set_max_tx_power(auto_qdbm);
            if (pwr_err == ESP_OK) {
                ESP_LOGI(TAG, "Wi-Fi TX power mode: auto (restored last resolved %d.%02d dBm from NVS)",
                         auto_qdbm / 4, (auto_qdbm % 4) * 25);
            } else {
                ESP_LOGW(TAG, "Could not apply saved auto Wi-Fi TX power: %s", esp_err_to_name(pwr_err));
            }
        } else {
            const esp_err_t pwr_err = esp_wifi_set_max_tx_power(56);
            if (pwr_err == ESP_OK) {
                ESP_LOGI(TAG, "Wi-Fi TX power mode: auto (starting at 14.00 dBm; steps down 14->11->8 on stalls, up to 20 if RSSI <= -70 dBm)");
            } else {
                ESP_LOGW(TAG, "Could not set initial auto Wi-Fi TX power to 14 dBm: %s", esp_err_to_name(pwr_err));
            }
        }
    }

    // Verify initial Wi-Fi connection; if it fails within 15 s, prompt for new credentials.
    while (!wifi_has_ip.load()) {
        if (xSemaphoreTake(wifi_got_ip_sem, pdMS_TO_TICKS(15000)) == pdTRUE || wifi_has_ip.load()) {
            break;
        }
        wifi_auto_reconnect.store(false);
        esp_wifi_disconnect();
        std::printf("\nWi-Fi did not connect to '%s' within 15 s.\n", ssid);
        char new_ssid[33] = {};
        if (!prompt_wifi_credentials(new_ssid, sizeof(new_ssid), password, sizeof(password), true)) {
            std::printf("Continuing Wi-Fi reconnect to '%s' in background...\n", ssid);
            wifi_auto_reconnect.store(true);
            esp_wifi_connect();
            break;
        }
        std::snprintf(ssid, sizeof(ssid), "%s", new_ssid);
        wifi_config_t new_cfg = {};
        std::memcpy(new_cfg.sta.ssid, ssid, std::strlen(ssid));
        std::memcpy(new_cfg.sta.password, password, std::strlen(password));
        new_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        std::memset(password, 0, sizeof(password));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &new_cfg));
        std::memset(&new_cfg, 0, sizeof(new_cfg));
        xSemaphoreTake(wifi_got_ip_sem, 0);
        wifi_auto_reconnect.store(true);
        ESP_ERROR_CHECK(esp_wifi_connect());
    }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    audio_console();
#endif
    vTaskDelete(nullptr);
}

#if CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_TEST
static void synthetic_audio_task(void *)
{
    uint8_t pcm[1920];
    for (size_t i = 0; i < sizeof(pcm) / 2; ++i) {
        const int16_t sample = static_cast<int16_t>(
            4096.0 * std::sin(6.283185307179586 * static_cast<double>(i % 48) / 48.0));
        const uint16_t bits = static_cast<uint16_t>(sample);
        pcm[2 * i] = static_cast<uint8_t>(bits);
        pcm[2 * i + 1] = static_cast<uint8_t>(bits >> 8);
    }
    ESP_LOGW(TAG, "Synthetic 1 kHz receive tone; USB audio workload %s",
#if CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_USB_LOAD
             "enabled");
#else
             "disabled");
#endif
    TickType_t wake = xTaskGetTickCount();
    int64_t previous = esp_timer_get_time();
    int64_t report_at = previous + 10000000;
    uint32_t max_period_us = 0;
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
        const int64_t now = esp_timer_get_time();
        const uint32_t period_us = static_cast<uint32_t>(now - previous);
        if (period_us > max_period_us) {
            max_period_us = period_us;
        }
        previous = now;
        tci_rx_audio(pcm, sizeof(pcm));
        if (now >= report_at) {
            ESP_LOGI(TAG, "Synthetic producer maximum period: %" PRIu32 " us", max_period_us);
            max_period_us = 0;
            report_at = now + 10000000;
        }
    }
}
#endif

esp_err_t start_tci_rx()
{
    init_audio_packet_pool();
#if CONFIG_DIGIBRIDGE_ICOM_LAN
    const esp_err_t icom_err = start_icom_lan();
    if (icom_err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot start Icom LAN server: %s", esp_err_to_name(icom_err));
    }
#endif
#if CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_TEST
    if (xTaskCreate(synthetic_audio_task, "tci_synthetic", 4096, nullptr, 5, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#endif
    if (xTaskCreate(network_task, "tci_network", 6144, nullptr, 5, nullptr) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#endif
