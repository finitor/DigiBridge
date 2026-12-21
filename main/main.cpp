#include "sdkconfig.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>
#if CONFIG_DIGIBRIDGE_TCI_RX
#include <atomic>
#endif

#include "board_config.h"
#include "ft991a_cat.h"
#include "g90_civ.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"
#include "usb/vcp.hpp"
#include "usb/vcp_ch34x.hpp"
#include "usb/vcp_cp210x.hpp"

#if CONFIG_DIGIBRIDGE_TCI_RX
#include "icom_lan.h"
#include "tci_rx.h"
static std::atomic<TickType_t> last_k3_reply{0};
static std::atomic<bool> k3_reply_seen{false};
static constexpr uint32_t cat_poll_ms = 500;
static std::atomic<uint32_t> cat_rx_bytes{0};
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
struct QueuedControl {
    CatControl control;
    uint32_t session;
    uint32_t cancel_epoch;
    TickType_t queued_at;
};
static QueueHandle_t control_queue;
struct PendingFrequency {
    bool pending = false;
    uint32_t hz = 0;
    uint32_t session = 0;
    TickType_t queued_at = 0;
};
static portMUX_TYPE pending_freq_mux = portMUX_INITIALIZER_UNLOCKED;
static PendingFrequency pending_freq;
static std::atomic<uint32_t> cancel_epoch{0};
static std::atomic<bool> stop_tx{
#if CONFIG_DIGIBRIDGE_TCI_PTT
    true
#else
    false
#endif
};
static std::atomic<bool> rx_query_sent{false};
static std::atomic<uint32_t> rx_query_epoch{0};
static std::atomic<unsigned> radio_mode{0};
static std::atomic<unsigned> data_mode{4};
static std::atomic<TickType_t> last_mode_reply{0};
static std::atomic<TickType_t> last_ptt_reply{0};
static std::atomic<bool> awaiting_tx_reply{false};
static std::atomic<TickType_t> tx_requested_at{0};

void cat_cancel_tx()
{
    cancel_epoch.fetch_add(1);
    rx_query_sent.store(false);
    stop_tx.store(
#if CONFIG_DIGIBRIDGE_TCI_PTT
        true
#else
        false
#endif
    );
    awaiting_tx_reply.store(false);
    if (control_queue) {
        xQueueReset(control_queue);
    }
}

esp_err_t cat_queue_control(const CatControl &control, uint32_t session)
{
    if (!control_queue || !tci_control_session(session)) {
        ESP_LOGW("digibridge", "CAT control rejected: no live TCI session");
        return ESP_ERR_INVALID_STATE;
    }
    if (control.kind == CatControlKind::Ptt && control.value == 0) {
#if CONFIG_DIGIBRIDGE_TCI_PTT
        tci_stop_tx();
        return ESP_OK;
#else
        ESP_LOGW("digibridge", "CAT PTT disabled in this build");
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
#if !CONFIG_DIGIBRIDGE_TCI_PTT
    if (control.kind == CatControlKind::Ptt) {
        ESP_LOGW("digibridge", "CAT PTT disabled in this build");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif
    const TickType_t now = xTaskGetTickCount();
    if (!k3_reply_seen.load() || now - last_k3_reply.load() > pdMS_TO_TICKS(2000) ||
        radio_mode.load() == 0 || now - last_mode_reply.load() > pdMS_TO_TICKS(2000)
#if CONFIG_DIGIBRIDGE_TCI_PTT
        || now - last_ptt_reply.load() > pdMS_TO_TICKS(2000)
#endif
        ) {
        ESP_LOGW("digibridge", "CAT control rejected: radio status missing or stale");
        return ESP_ERR_INVALID_STATE;
    }
    if (control.kind == CatControlKind::Frequency) {
        portENTER_CRITICAL(&pending_freq_mux);
        pending_freq = {true, control.value, session, now};
        portEXIT_CRITICAL(&pending_freq_mux);
        return ESP_OK;
    }
    QueuedControl command{control, session, cancel_epoch.load(), now};
    if (xQueueSend(control_queue, &command, 0) != pdTRUE) {
        ESP_LOGE("digibridge", "CAT control queue full");
        tci_stop_tx();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
#endif
#endif

using esp_usb::CH34x;
using esp_usb::CP210x;
using esp_usb::VCP;

static const char *TAG = "digibridge";
static QueueHandle_t disconnect_queue;

#if CONFIG_DIGIBRIDGE_AUDIO_RX_TEST
esp_err_t start_audio_capture_diagnostic();
#endif

static void print_audio_descriptors(const usb_config_desc_t *config)
{
    const auto *bytes = reinterpret_cast<const uint8_t *>(config);
    const size_t total = config->wTotalLength;
    bool audio_stream = false;
    for (size_t pos = 0; pos + 2 <= total;) {
        const uint8_t length = bytes[pos];
        const uint8_t type = bytes[pos + 1];
        if (length < 2 || length > total - pos) {
            ESP_LOGE(TAG, "Invalid descriptor at offset %u", static_cast<unsigned>(pos));
            return;
        }
        const uint8_t *d = bytes + pos;
        if (type == 4 && length >= 9) {
            audio_stream = d[5] == 1 && d[6] == 2;
            if (d[5] == 1) {
                ESP_LOGI(TAG, "Audio interface %u alt %u subclass %u", d[2], d[3], d[6]);
            }
        } else if (audio_stream && (type == 0x24 || type == 0x25)) {
            std::printf("Audio descriptor:");
            for (unsigned i = 0; i < length; ++i) {
                std::printf(" %02x", d[i]);
            }
            std::printf("\n");
            if (type == 0x24 && length >= 8 && d[2] == 2 && d[3] == 1) {
                ESP_LOGI(TAG, "UAC1 format: %u channels, %u-bit, %u-byte samples",
                         d[4], d[6], d[5]);
                const uint8_t count = d[7];
                const unsigned entries = count == 0 ? 2 : count;
                if (length < 8 + entries * 3) {
                    ESP_LOGW(TAG, "Incomplete UAC1 sample-rate descriptor");
                } else {
                    for (unsigned i = 0; i < entries; ++i) {
                        const unsigned offset = 8 + 3 * i;
                        const uint32_t rate = d[offset] | (d[offset + 1] << 8) |
                                              (d[offset + 2] << 16);
                        ESP_LOGI(TAG, "%s rate: %" PRIu32 " Hz",
                                 count == 0 ? (i == 0 ? "Minimum" : "Maximum") : "Supported",
                                 rate);
                    }
                }
            }
        }
        pos += length;
    }
}

static void on_new_device(usb_device_handle_t device)
{
    const usb_device_desc_t *descriptor = nullptr;
    esp_err_t err = usb_host_get_device_descriptor(device, &descriptor);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read device descriptor: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "USB device VID:PID %04x:%04x", descriptor->idVendor, descriptor->idProduct);

    const usb_config_desc_t *config = nullptr;
    err = usb_host_get_active_config_descriptor(device, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read configuration: %s", esp_err_to_name(err));
        return;
    }
    print_audio_descriptors(config);
}

static QueueHandle_t raw_cat_queue = nullptr;

enum class RawCatKind : uint8_t { Text, CivFrame, PttOn, PttOff };

struct RawCatCmd {
    RawCatKind kind = RawCatKind::Text;
    char text[32] = {};
    uint8_t frame[g90::kMaxFrame] = {};
    uint8_t frame_len = 0;
};

esp_err_t cat_queue_raw(const char *cmd)
{
    if (!raw_cat_queue || !cmd || !cmd[0]) {
        return ESP_ERR_INVALID_STATE;
    }
    RawCatCmd item = {};
    item.kind = RawCatKind::Text;
    std::snprintf(item.text, sizeof(item.text), "%s", cmd);
    return xQueueSend(raw_cat_queue, &item, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t cat_queue_civ(const uint8_t *frame, size_t len)
{
    if (!raw_cat_queue || !frame || len == 0 || len > g90::kMaxFrame) {
        return ESP_ERR_INVALID_STATE;
    }
    RawCatCmd item = {};
    item.kind = RawCatKind::CivFrame;
    std::memcpy(item.frame, frame, len);
    item.frame_len = static_cast<uint8_t>(len);
    return xQueueSend(raw_cat_queue, &item, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t cat_queue_ptt(bool on)
{
    if (!raw_cat_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    RawCatCmd item = {};
    item.kind = on ? RawCatKind::PttOn : RawCatKind::PttOff;
    return xQueueSend(raw_cat_queue, &item, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

#if CONFIG_DIGIBRIDGE_TCI_RX
// One complete G90 CI-V frame. Echoes of our own TX frames (to 0x70, from
// 0xE0) are skipped; only replies (to 0xE0, from 0x70) update state.
static void on_g90_frame(const uint8_t *frame, size_t length)
{
    if (length < 6 || frame[2] != g90::kController || frame[3] != g90::kAddress) {
        return;
    }
    icom_lan_on_civ_reply(frame, length);
    const uint8_t cmd = frame[4];
    const uint8_t *payload = frame + 5;
    const size_t payload_len = length - 6;
    if (cmd == 0x03 || cmd == 0x00) {  // frequency reply / transceive
        uint32_t hz = 0;
        if (g90::decode_freq_bcd(payload, payload_len, hz)) {
            last_k3_reply.store(xTaskGetTickCount());
            k3_reply_seen.store(true);
            tci_rx_frequency(hz);
        }
    }
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    else if (cmd == 0x26 && payload_len >= 4 && payload[0] == 0x00) {
        const unsigned mode = g90::civ_to_k3_mode(payload[1], payload[2] != 0);
        if (mode != 0) {
            radio_mode.store(mode);
            data_mode.store(0);
            last_mode_reply.store(xTaskGetTickCount());
            tci_rx_mode(mode, 0);
        } else {
            ESP_LOGW(TAG, "Unsupported G90 mode reply %02x", payload[1]);
        }
    } else if (cmd == 0x04 && payload_len >= 1) {
        const unsigned mode = g90::civ_to_k3_mode(payload[0], false);
        if (mode != 0 && radio_mode.load() != 6 && radio_mode.load() != 9) {
            radio_mode.store(mode);
            data_mode.store(0);
            last_mode_reply.store(xTaskGetTickCount());
            tci_rx_mode(mode, 0);
        }
    } else if (cmd == 0x1C && payload_len >= 2 && payload[0] == 0x00) {
        // G90 quirk (verified Dec 20, 2026): 1C 00 always replies 00 00,
        // even while RTS-keyed. It is not a PTT status read on this radio.
        // RTS assertion is the confirmation; see RtsOn/RtsOff dispatch.
        last_ptt_reply.store(xTaskGetTickCount());
        if (rx_query_sent.exchange(false) &&
            rx_query_epoch.load() == cancel_epoch.load()) {
            stop_tx.store(false);
        }
    } else if (cmd == 0xFA) {
        ESP_LOGE(TAG, "G90 rejected a CI-V command (NG)");
        tci_stop_tx();
    }
#endif
}

static void on_g90_serial_data(const uint8_t *data, size_t length)
{
    static uint8_t frame[g90::kMaxFrame];
    static size_t used = 0;
    for (size_t i = 0; i < length; ++i) {
        const uint8_t b = data[i];
        if (used == 0) {
            if (b == 0xFE) {
                frame[used++] = b;
            }
        } else if (used == 1) {
            if (b == 0xFE) {
                frame[used++] = b;
            } else {
                used = 0;
            }
        } else if (used < sizeof(frame)) {
            frame[used++] = b;
            if (b == 0xFD) {
                on_g90_frame(frame, used);
                used = 0;
            }
        } else {
            used = 0;  // overlong frame; resync on next FE FE
        }
    }
}
#endif

static bool on_serial_data(const uint8_t *data, size_t length, void *)
{
#if CONFIG_DIGIBRIDGE_TCI_RX
    cat_rx_bytes.fetch_add(length);
    if (digibridge_rig_type() == RigType::G90) {
        on_g90_serial_data(data, length);
        return true;
    }
    const bool is_ft991a = digibridge_rig_type() == RigType::FT991A;
    static char reply[64];
    static size_t used = 0;
    static bool overflow = false;
    for (size_t i = 0; i < length; ++i) {
        const char c = static_cast<char>(data[i]);
        if (c == ';') {
            reply[used] = '\0';
            if (!overflow && used >= 3) {
                if (is_ft991a) {
                    icom_lan_on_ft991a_reply(reply, used);
                } else {
                    icom_lan_on_k3_reply(reply, used);
                }
            }
#if CONFIG_DIGIBRIDGE_CAT_ISOLATION_TEST
            if (!overflow && ((used == 13 && reply[0] == 'F' && reply[1] == 'A') ||
                (used == 3 && ((reply[0] == 'M' && reply[1] == 'D') ||
                              (reply[0] == 'D' && reply[1] == 'T') ||
                              (reply[0] == 'T' && reply[1] == 'Q'))))) {
                ESP_LOGI(TAG, "CAT isolation reply: %s;", reply);
            }
#endif
            if (!overflow && ((used == 13 && !is_ft991a) || (used == 11 && is_ft991a)) &&
                reply[0] == 'F' && reply[1] == 'A') {
                uint64_t hz = 0;
                bool valid = true;
                for (size_t j = 2; j < used; ++j) {
                    if (reply[j] < '0' || reply[j] > '9') {
                        valid = false;
                        break;
                    }
                    hz = hz * 10 + static_cast<unsigned>(reply[j] - '0');
                }
                if (valid && hz > 0 && hz <= UINT32_MAX) {
                    last_k3_reply.store(xTaskGetTickCount());
                    k3_reply_seen.store(true);
                    tci_rx_frequency(static_cast<uint32_t>(hz));
                }
            }
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            else if (!overflow && is_ft991a && used == 4 && reply[0] == 'M' &&
                     reply[1] == 'D' && reply[2] == '0') {
                const unsigned mode = ft991a::cat_to_k3_mode(reply[3]);
                if (mode != 0) {
                    radio_mode.store(mode);
                    data_mode.store(0);
                    last_mode_reply.store(xTaskGetTickCount());
                    tci_rx_mode(mode, 0);
                } else {
                    ESP_LOGW(TAG, "Unsupported FT-991A mode reply %c", reply[3]);
                }
            } else if (!overflow && is_ft991a && used == 3 && reply[0] == 'T' &&
                       reply[1] == 'X' && reply[2] >= '0' && reply[2] <= '2') {
                const bool tx = reply[2] != '0';
                last_ptt_reply.store(xTaskGetTickCount());
                if (tx) {
                    awaiting_tx_reply.store(false);
                }
                if (!tx && rx_query_sent.exchange(false) &&
                    rx_query_epoch.load() == cancel_epoch.load()) {
                    stop_tx.store(false);
                }
                tci_rx_ptt(tx);
            } else if (!overflow && used == 3 && reply[0] == 'M' && reply[1] == 'D') {
                const unsigned mode = static_cast<unsigned>(reply[2] - '0');
                if (k3_mode_name(mode, data_mode.load())) {
                    radio_mode.store(mode);
                    last_mode_reply.store(xTaskGetTickCount());
                    tci_rx_mode(mode, data_mode.load());
                } else {
                    ESP_LOGW(TAG, "Unsupported K3 mode reply");
                }
            } else if (!overflow && used == 3 && reply[0] == 'D' && reply[1] == 'T' &&
                       reply[2] >= '0' && reply[2] <= '3') {
                data_mode.store(static_cast<unsigned>(reply[2] - '0'));
                tci_rx_mode(radio_mode.load(), data_mode.load());
            } else if (!overflow && used == 3 && reply[0] == 'T' && reply[1] == 'Q' &&
                       (reply[2] == '0' || reply[2] == '1')) {
                last_ptt_reply.store(xTaskGetTickCount());
                if (reply[2] == '1') {
                    awaiting_tx_reply.store(false);
                }
                if (reply[2] == '0' && rx_query_sent.exchange(false) &&
                    rx_query_epoch.load() == cancel_epoch.load()) {
                    stop_tx.store(false);
                }
                tci_rx_ptt(reply[2] == '1');
            } else if (!overflow && used == 1 && reply[0] == '?') {
                ESP_LOGE(TAG, "Radio rejected a CAT command (?;)");
                tci_stop_tx();
            }
#endif
            used = 0;
            overflow = false;
        } else if (!overflow && used < sizeof(reply) - 1) {
            reply[used++] = c;
        } else {
            overflow = true;
        }
    }
#else
    ESP_LOGI(TAG, "Received %u serial bytes", static_cast<unsigned>(length));
    ESP_LOG_BUFFER_HEX(TAG, data, length);
#endif
    return true;
}

static void on_serial_event(const cdc_acm_host_dev_event_data_t *event, void *)
{
    if (event->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGW(TAG, "DE-19 CH34x disconnected");
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
        tci_stop_tx();
        radio_mode.store(0);
#endif
        const bool disconnected = true;
        if (xQueueSend(disconnect_queue, &disconnected, 0) != pdTRUE) {
            ESP_LOGE(TAG, "Disconnect notification queue full");
        }
    } else if (event->type == CDC_ACM_HOST_ERROR) {
        ESP_LOGE(TAG, "DE-19 CH34x USB error: %d", event->data.error);
    }
}

static void usb_events(void *)
{
    for (;;) {
        uint32_t flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "USB host event error: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

#if CONFIG_DIGIBRIDGE_TCI_CONTROL
// A short sequence of G90 CI-V frames (and modem-line PTT actions) to send
// one per 40 ms tick, mirroring the K3 text sequence mechanism.
struct CivStep {
    enum class Action : uint8_t { Send, RtsOn, RtsOff };
    Action action = Action::Send;
    uint8_t frame[g90::kMaxFrame] = {};
    uint8_t frame_len = 0;
};
struct CivSeq {
    CivStep steps[8];
    int count = 0;
    int idx = 0;
    bool active() const { return idx < count; }
    void clear() { count = 0; idx = 0; }
    void push_frame(const uint8_t *body, size_t body_len)
    {
        if (count >= 8) return;
        CivStep &step = steps[count];
        step.action = CivStep::Action::Send;
        step.frame_len = static_cast<uint8_t>(
            g90::build_frame(body, body_len, step.frame, sizeof(step.frame)));
        if (step.frame_len) ++count;
    }
    void push_raw_frame(const uint8_t *frame, size_t len)
    {
        if (count >= 8 || len > g90::kMaxFrame) return;
        CivStep &step = steps[count];
        step.action = CivStep::Action::Send;
        std::memcpy(step.frame, frame, len);
        step.frame_len = static_cast<uint8_t>(len);
        ++count;
    }
    void push_action(CivStep::Action action)
    {
        if (count >= 8) return;
        steps[count].action = action;
        steps[count].frame_len = 0;
        ++count;
    }
};
#endif

extern "C" void app_main()
{
#if CONFIG_DIGIBRIDGE_TCI_RX
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
    ESP_LOGI(TAG, "TCI K3 tuning/mode enabled; CAT polling every %" PRIu32 " ms; PTT %s",
             cat_poll_ms,
#if CONFIG_DIGIBRIDGE_TCI_PTT
             "enabled");
#else
             "disabled");
#endif
    control_queue = xQueueCreate(8, sizeof(QueuedControl));
    if (!control_queue) {
        ESP_LOGE(TAG, "Cannot create CAT control queue");
        return;
    }
    raw_cat_queue = xQueueCreate(8, sizeof(RawCatCmd));
    if (!raw_cat_queue) {
        ESP_LOGE(TAG, "Cannot create raw CAT queue");
        return;
    }
#else
    ESP_LOGI(TAG, "Receive-only TCI mode: K3 FA; queries, no TX or tuning writes");
#endif
#elif CONFIG_DIGIBRIDGE_K3_CAT_TEST
    ESP_LOGI(TAG, "CAT diagnostic: one K3 FA; read query per connection");
#else
    ESP_LOGI(TAG, "USB host idle mode: no CAT commands or audio are transmitted");
#endif
    digibridge::board_init_usb_host(TAG);
    disconnect_queue = xQueueCreate(1, sizeof(bool));
    if (!disconnect_queue) {
        ESP_LOGE(TAG, "Could not create disconnect queue");
        return;
    }

    usb_host_config_t host_config = {};
    host_config.intr_flags = ESP_INTR_FLAG_LEVEL1;
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    ESP_ERROR_CHECK(cdc_acm_host_install(nullptr));
    ESP_ERROR_CHECK(cdc_acm_host_register_new_dev_callback(on_new_device));
#if CONFIG_DIGIBRIDGE_TCI_RX
    ESP_ERROR_CHECK(start_tci_rx());
#endif
#if CONFIG_DIGIBRIDGE_AUDIO_RX_TEST && \
    (!CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_TEST || CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_USB_LOAD)
    ESP_ERROR_CHECK(start_audio_capture_diagnostic());
#endif
    VCP::register_driver<CH34x>();
    VCP::register_driver<CP210x>();
    if (xTaskCreate(usb_events, "usb_events", 4096, nullptr, 10, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Could not create USB host event task");
        return;
    }

    cdc_acm_host_device_config_t config = {};
    config.connection_timeout_ms = 3000;
    config.in_buffer_size = 512;
    config.out_buffer_size = 512;
    config.event_cb = on_serial_event;
    config.data_cb = on_serial_data;

    for (;;) {
#if CONFIG_DIGIBRIDGE_TCI_RX
        const RigType open_rig = digibridge_rig_type();
#else
        const RigType open_rig = RigType::G90;
#endif
        // G90: DE-19 CH34x. FT-991A: built-in CP2105. K3: DigiRig CP2102.
        const uint16_t open_vid = open_rig == RigType::G90 ? 0x1a86 : 0x10c4;
        const uint16_t open_pid = open_rig == RigType::G90 ? 0x7523
                                  : open_rig == RigType::FT991A ? 0xea70 : 0xea60;
        ESP_LOGI(TAG, "Waiting for %s serial %04x:%04x", digibridge_rig_name(open_rig),
                 open_vid, open_pid);
        std::unique_ptr<CdcAcmDevice> serial(VCP::open(open_vid, open_pid, &config));
        if (!serial) {
            ESP_LOGW(TAG, "%s serial not opened; retrying", digibridge_rig_name(open_rig));
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        ESP_LOGI(TAG, "%s serial opened", digibridge_rig_name(open_rig));
#if CONFIG_DIGIBRIDGE_K3_CAT_TEST || CONFIG_DIGIBRIDGE_TCI_RX
        cdc_acm_line_coding_t line_coding = {};
        // G90 19200 8N2; FT-991A 38400 8N2; K3 38400 8N1.
        line_coding.dwDTERate = open_rig == RigType::G90 ? 19200 : 38400;
        line_coding.bCharFormat = open_rig == RigType::K3 ? 0 : 2;
        line_coding.bParityType = 0;
        line_coding.bDataBits = 8;
        esp_err_t err = serial->line_coding_set(&line_coding);
#if CONFIG_DIGIBRIDGE_TCI_CONTROL || CONFIG_DIGIBRIDGE_CAT_ISOLATION_TEST
        if (err == ESP_OK) {
            err = serial->set_control_line_state(false, false);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Cannot deassert CAT DTR/RTS: %s", esp_err_to_name(err));
            } else {
                ESP_LOGI(TAG, "CAT DTR/RTS explicitly deasserted; no modem-line PTT");
            }
        }
#endif
        if (err == ESP_OK) {
#if !CONFIG_DIGIBRIDGE_TCI_RX
            uint8_t query[] = {'F', 'A', ';'};
            err = serial->tx_blocking(query, sizeof(query), 1000);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Sent K3 VFO A query FA;");
            } else {
                ESP_LOGE(TAG, "CAT query failed: %s", esp_err_to_name(err));
            }
#endif
        } else {
            ESP_LOGE(TAG, "Cannot configure CAT line coding: %s", esp_err_to_name(err));
        }
#else
        ESP_LOGI(TAG, "No baud, DTR, or RTS settings changed");
#endif
        bool disconnected = false;
#if CONFIG_DIGIBRIDGE_TCI_RX
        if (err == ESP_OK) {
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            radio_mode.store(0);
            data_mode.store(4);
            tci_stop_tx();
#endif
            TickType_t next_poll = 0;
            TickType_t next_cat_report = xTaskGetTickCount() + pdMS_TO_TICKS(10000);
            uint32_t poll_count = 0;
            RigType last_rig = digibridge_rig_type();
            ESP_LOGI(TAG, "Rig profile: %s", digibridge_rig_name(last_rig));
#if CONFIG_DIGIBRIDGE_CAT_ISOLATION_TEST
            const TickType_t isolation_start = xTaskGetTickCount();
            unsigned last_phase = UINT32_MAX;
#endif
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
            uint32_t serviced_cancel = UINT32_MAX;
            char sequence[64] = {};
            CivSeq civ_seq;
            uint32_t sequence_session = 0;
            bool receive_sequence = false;
            TickType_t next_command = 0;
            auto sequence_active = [&]() { return sequence[0] != '\0' || civ_seq.active(); };
#endif
            while (xQueueReceive(disconnect_queue, &disconnected, 0) != pdTRUE) {
                tci_tx_watchdog();
                const RigType cur_rig = digibridge_rig_type();
                const bool is_g90 = cur_rig == RigType::G90;
                const bool is_ft991a = cur_rig == RigType::FT991A;
                if (cur_rig != last_rig) {
                    const RigType prev_rig = last_rig;
                    last_rig = cur_rig;
                    ESP_LOGI(TAG, "Rig profile switched to '%s'", digibridge_rig_name(cur_rig));
                    if (prev_rig == RigType::FT991A) {
                        const char *rx = "TX0;";
                        serial->tx_blocking(reinterpret_cast<uint8_t *>(const_cast<char *>(rx)), 4, 200);
                    }
                    if (cur_rig != open_rig) {
                        // Different USB serial device: close and reopen.
                        tci_stop_tx();
                        break;
                    }
                    // Safe state first: drop modem-line PTT, clear queued work
                    // and stale status, then match the new rig's line coding.
                    serial->set_control_line_state(false, false);
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                    sequence[0] = '\0';
                    civ_seq.clear();
                    sequence_session = 0;
                    radio_mode.store(0);
                    data_mode.store(4);
                    if (control_queue) {
                        QueuedControl discard = {};
                        while (xQueueReceive(control_queue, &discard, 0) == pdTRUE) {}
                    }
#endif
                    if (raw_cat_queue) {
                        RawCatCmd discard = {};
                        while (xQueueReceive(raw_cat_queue, &discard, 0) == pdTRUE) {}
                    }
                    k3_reply_seen.store(false);
                    tci_rx_frequency(0);
                    cdc_acm_line_coding_t coding = {};
                    coding.dwDTERate = is_g90 ? 19200 : 38400;
                    coding.bCharFormat = cur_rig == RigType::K3 ? 0 : 2;
                    coding.bParityType = 0;
                    coding.bDataBits = 8;
                    const esp_err_t coding_err = serial->line_coding_set(&coding);
                    if (coding_err != ESP_OK) {
                        ESP_LOGE(TAG, "Cannot set line coding for %s: %s",
                                 digibridge_rig_name(cur_rig), esp_err_to_name(coding_err));
                    }
                    next_poll = 0;
                }
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                if (awaiting_tx_reply.load() &&
                    xTaskGetTickCount() - tx_requested_at.load() > pdMS_TO_TICKS(1500)) {
                    ESP_LOGE(TAG, "Radio did not confirm PTT within 1500 ms; requesting RX");
                    tci_stop_tx();
                }
#endif
                if (k3_reply_seen.load() &&
                    xTaskGetTickCount() - last_k3_reply.load() > pdMS_TO_TICKS(6000)) {
                    ESP_LOGW(TAG, "Radio VFO reply timed out");
                    k3_reply_seen.store(false);
                    tci_rx_frequency(0);
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                    tci_stop_tx();
#endif
                }
                char command[64] = {};
                const TickType_t now = xTaskGetTickCount();
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                if (radio_mode.load() != 0 &&
                    (now - last_mode_reply.load() > pdMS_TO_TICKS(6000)
#if CONFIG_DIGIBRIDGE_TCI_PTT
                     || now - last_ptt_reply.load() > pdMS_TO_TICKS(6000)
#endif
                     )) {
                    ESP_LOGE(TAG, "Radio mode/PTT status timed out; requesting RX");
                    radio_mode.store(0);
                    tci_rx_frequency(0);
                    tci_stop_tx();
                }
                if (sequence_session && !tci_control_session(sequence_session)) {
                    sequence[0] = '\0';
                    civ_seq.clear();
                    sequence_session = 0;
                }
                if (stop_tx.load() && serviced_cancel != cancel_epoch.load()) {
                    serviced_cancel = cancel_epoch.load();
                    sequence[0] = '\0';
                    civ_seq.clear();
                    if (is_g90) {
                        // RTS off is the unkey; then confirm RX via PTT read.
                        civ_seq.push_action(CivStep::Action::RtsOff);
                        const uint8_t ptt_read[] = {0x1C, 0x00};
                        civ_seq.push_frame(ptt_read, sizeof(ptt_read));
                    } else if (is_ft991a) {
                        std::strcpy(sequence, "TX0;TX;");
                    } else {
                        std::strcpy(sequence, "RX;TQ;");
                    }
                    sequence_session = 0;
                    receive_sequence = true;
                    next_command = now;
                }
                if (!sequence_active() && !stop_tx.load()) {
                    // Service latest-wins frequency requests before control_queue so
                    // split/repeater key-down tunes VFO A before TX; and key-up
                    // restores RX frequency immediately after RX; completes.
                    PendingFrequency pf = {};
                    portENTER_CRITICAL(&pending_freq_mux);
                    if (pending_freq.pending) {
                        pf = pending_freq;
                        pending_freq.pending = false;
                    }
                    portEXIT_CRITICAL(&pending_freq_mux);
                    if (pf.pending) {
                        if (!tci_control_session(pf.session) ||
                            now - pf.queued_at > pdMS_TO_TICKS(2000)) {
                            ESP_LOGW(TAG, "Discarding stale CAT frequency request");
                        } else {
                            if (is_g90) {
                                uint8_t body[6] = {0x05};
                                g90::encode_freq_bcd(pf.hz, body + 1);
                                civ_seq.push_frame(body, sizeof(body));
                                const uint8_t read[] = {0x03};
                                civ_seq.push_frame(read, sizeof(read));
                            } else if (is_ft991a) {
                                std::snprintf(sequence, sizeof(sequence), "FA%09" PRIu32 ";FA;", pf.hz);
                            } else {
                                std::snprintf(sequence, sizeof(sequence), "FA%011" PRIu32 ";FA;", pf.hz);
                            }
                            ESP_LOGI(TAG, "TCI requested VFO A %" PRIu32 " Hz", pf.hz);
                            sequence_session = pf.session;
                            receive_sequence = false;
                        }
                    } else {
                        RawCatCmd raw_cmd = {};
                        if (raw_cat_queue && xQueueReceive(raw_cat_queue, &raw_cmd, 0) == pdTRUE) {
                            if (raw_cmd.kind == RawCatKind::CivFrame) {
                                if (is_g90) {
                                    civ_seq.push_raw_frame(raw_cmd.frame, raw_cmd.frame_len);
                                } else {
                                    ESP_LOGW(TAG, "CI-V frame queued while K3 profile active; dropped");
                                }
                            } else if (raw_cmd.kind == RawCatKind::PttOn ||
                                       raw_cmd.kind == RawCatKind::PttOff) {
                                if (is_g90) {
                                    civ_seq.push_action(raw_cmd.kind == RawCatKind::PttOn
                                                            ? CivStep::Action::RtsOn
                                                            : CivStep::Action::RtsOff);
                                    const uint8_t ptt_read[] = {0x1C, 0x00};
                                    civ_seq.push_frame(ptt_read, sizeof(ptt_read));
                                    ESP_LOGW(TAG, "Modem-line PTT %s requested",
                                             raw_cmd.kind == RawCatKind::PttOn ? "ON" : "OFF");
                                } else if (is_ft991a) {
                                    std::strcpy(sequence, raw_cmd.kind == RawCatKind::PttOn
                                                               ? "TX1;TX;" : "TX0;TX;");
                                } else {
                                    std::strcpy(sequence, raw_cmd.kind == RawCatKind::PttOn
                                                               ? "TX;TQ;" : "RX;TQ;");
                                }
                            } else if (is_g90) {
                                // Translate the few K3 text commands other
                                // modules still emit; drop the rest loudly.
                                if (std::strcmp(raw_cmd.text, "FT1;FT;") == 0 ||
                                    std::strcmp(raw_cmd.text, "FT0;FT;") == 0) {
                                    const uint8_t body[] = {0x0F,
                                        static_cast<uint8_t>(raw_cmd.text[2] == '1' ? 1 : 0)};
                                    civ_seq.push_frame(body, sizeof(body));
                                    const uint8_t read[] = {0x0F};
                                    civ_seq.push_frame(read, sizeof(read));
                                } else {
                                    ESP_LOGW(TAG, "K3 text CAT '%s' not supported on G90; dropped",
                                             raw_cmd.text);
                                }
                            } else if (is_ft991a) {
                                // Translate K3-dialect raw commands from the
                                // Icom LAN / TCI modules into Yaesu CAT.
                                const char *t = raw_cmd.text;
                                unsigned v = 0;
                                if (std::sscanf(t, "FA%u;", &v) == 1 && v != 0) {
                                    std::snprintf(sequence, sizeof(sequence), "FA%09u;FA;", v);
                                } else if (std::sscanf(t, "FB%u;", &v) == 1 && v != 0) {
                                    std::snprintf(sequence, sizeof(sequence), "FB%09u;FB;", v);
                                } else if (std::sscanf(t, "MD%u;", &v) == 1 &&
                                           ft991a::k3_mode_to_cat(v) != '\0') {
                                    std::snprintf(sequence, sizeof(sequence), "MD0%c;MD0;",
                                                  ft991a::k3_mode_to_cat(v));
                                } else if (std::strcmp(t, "FT1;FT;") == 0) {
                                    std::strcpy(sequence, "FT3;FT;");  // TX on VFO B = split
                                } else if (std::strcmp(t, "FT0;FT;") == 0) {
                                    std::strcpy(sequence, "FT2;FT;");  // TX on VFO A
                                } else if (std::sscanf(t, "PC%u;", &v) == 1) {
                                    std::snprintf(sequence, sizeof(sequence), "PC%03u;PC;",
                                                  v > 100 ? 100 : v);
                                } else if (std::sscanf(t, "RG%u;", &v) == 1) {
                                    std::snprintf(sequence, sizeof(sequence), "RG0%03u;RG0;",
                                                  v > 255 ? 255 : v);
                                } else if (std::strcmp(t, "RA01;RA;") == 0 ||
                                           std::strcmp(t, "RA00;RA;") == 0) {
                                    std::snprintf(sequence, sizeof(sequence), "%s", t);
                                } else if (std::strcmp(t, "PA1;PA;") == 0) {
                                    std::strcpy(sequence, "PA01;PA;");
                                } else if (std::strcmp(t, "PA0;PA;") == 0) {
                                    std::strcpy(sequence, "PA00;PA;");
                                } else {
                                    ESP_LOGW(TAG, "K3 text CAT '%s' not supported on FT-991A; dropped", t);
                                }
                            } else {
                                std::snprintf(sequence, sizeof(sequence), "%s", raw_cmd.text);
                            }
                            sequence_session = 0;
                            receive_sequence = false;
                        } else {
                            QueuedControl request = {};
                            if (xQueueReceive(control_queue, &request, 0) == pdTRUE) {
                            if (!tci_control_session(request.session) ||
                                now - request.queued_at > pdMS_TO_TICKS(2000) ||
                                (request.control.kind == CatControlKind::Ptt &&
                                 request.cancel_epoch != cancel_epoch.load())) {
                                ESP_LOGW(TAG, "Discarding stale CAT control request");
                            } else if (request.control.kind == CatControlKind::Frequency) {
                                if (is_g90) {
                                    uint8_t body[6] = {0x05};
                                    g90::encode_freq_bcd(request.control.value, body + 1);
                                    civ_seq.push_frame(body, sizeof(body));
                                    const uint8_t read[] = {0x03};
                                    civ_seq.push_frame(read, sizeof(read));
                                } else if (is_ft991a) {
                                    std::snprintf(sequence, sizeof(sequence), "FA%09" PRIu32 ";FA;",
                                                  request.control.value);
                                } else {
                                    std::snprintf(sequence, sizeof(sequence), "FA%011" PRIu32 ";FA;",
                                                  request.control.value);
                                }
                                ESP_LOGI(TAG, "TCI requested VFO A %" PRIu32 " Hz", request.control.value);
                            } else if (request.control.kind == CatControlKind::Mode) {
                                const bool data_needed =
                                    request.control.value == 6 || request.control.value == 9;
                                if (radio_mode.load() == request.control.value &&
                                    (!data_needed || data_mode.load() == 0)) {
                                    // Already in the requested mode; skip redundant round-trip.
                                } else if (is_g90) {
                                    uint8_t civ_mode = 0;
                                    bool data_on = false;
                                    if (g90::k3_mode_to_civ(request.control.value, civ_mode, data_on)) {
                                        const uint8_t body[] = {0x26, 0x00, civ_mode,
                                            static_cast<uint8_t>(data_on ? 1 : 0), 0x01};
                                        civ_seq.push_frame(body, sizeof(body));
                                        const uint8_t read[] = {0x26, 0x00};
                                        civ_seq.push_frame(read, sizeof(read));
                                    } else {
                                        ESP_LOGW(TAG, "Unsupported mode request %" PRIu32,
                                                 request.control.value);
                                    }
                                } else if (is_ft991a) {
                                    const char code = ft991a::k3_mode_to_cat(request.control.value);
                                    if (code != '\0') {
                                        std::snprintf(sequence, sizeof(sequence), "MD0%c;MD0;", code);
                                    } else {
                                        ESP_LOGW(TAG, "Unsupported mode request %" PRIu32,
                                                 request.control.value);
                                    }
                                } else {
                                    std::snprintf(sequence, sizeof(sequence), "MD%" PRIu32 ";%sMD;DT;",
                                                  request.control.value,
                                                  data_needed ? "DT0;" : "");
                                }
                            } else if (request.control.kind == CatControlKind::Ptt) {
#if CONFIG_DIGIBRIDGE_TCI_PTT
                                if ((radio_mode.load() == 6 || radio_mode.load() == 9) &&
                                    data_mode.load() >= 2) {
                                    ESP_LOGE(TAG, "CAT PTT not supported in FSK-D or PSK-D; select DATA A");
                                    tci_stop_tx();
                                } else if (is_g90) {
                                    civ_seq.push_action(CivStep::Action::RtsOn);
                                    const uint8_t ptt_read[] = {0x1C, 0x00};
                                    civ_seq.push_frame(ptt_read, sizeof(ptt_read));
                                    ESP_LOGW(TAG, "TCI requested G90 PTT ON (RTS)");
                                } else if (is_ft991a) {
                                    std::strcpy(sequence, "TX1;TX;");
                                    ESP_LOGW(TAG, "TCI requested FT-991A PTT ON (CAT)");
                                } else {
                                    std::strcpy(sequence, "TX;TQ;");
                                    ESP_LOGW(TAG, "TCI requested K3 PTT ON");
                                }
#else
                                ESP_LOGE(TAG, "Discarding disabled CAT PTT request");
#endif
                            } else if (is_g90) {
                                const uint8_t freq[] = {0x03};
                                const uint8_t mode[] = {0x26, 0x00};
                                const uint8_t ptt[] = {0x1C, 0x00};
                                civ_seq.push_frame(freq, sizeof(freq));
                                civ_seq.push_frame(mode, sizeof(mode));
                                civ_seq.push_frame(ptt, sizeof(ptt));
                            } else if (is_ft991a) {
                                std::strcpy(sequence, "FA;MD0;TX;");
                            } else {
                                std::strcpy(sequence, "FA;MD;DT;TQ;");
                            }
                            if (sequence_active()) {
                                sequence_session = request.session;
                                receive_sequence = false;
                            }
                            }
                        }
                    }
                }
                if (!sequence_active() && !stop_tx.load() &&
                    (tci_tx_confirm_pending() || icom_lan_tx_confirm_pending()) &&
                    now >= next_command) {
                    if (is_g90) {
                        const uint8_t ptt_read[] = {0x1C, 0x00};
                        civ_seq.push_frame(ptt_read, sizeof(ptt_read));
                    } else if (is_ft991a) {
                        std::strcpy(sequence, "TX;");
                    } else {
                        std::strcpy(sequence, "TQ;");
                    }
                    sequence_session = 0;
                    receive_sequence = false;
                }
                if (!sequence_active() && now >= next_poll &&
                    !tci_tx_confirm_pending() && !icom_lan_tx_confirm_pending()) {
                    if (is_g90) {
                        const uint8_t freq[] = {0x03};
                        const uint8_t mode[] = {0x26, 0x00};
                        civ_seq.push_frame(freq, sizeof(freq));
                        civ_seq.push_frame(mode, sizeof(mode));
#if CONFIG_DIGIBRIDGE_TCI_PTT
                        const uint8_t ptt[] = {0x1C, 0x00};
                        const uint8_t smeter[] = {0x15, 0x02};
                        civ_seq.push_frame(ptt, sizeof(ptt));
                        civ_seq.push_frame(smeter, sizeof(smeter));
                        if (icom_lan_client_active()) {
                            if ((poll_count & 1u) == 0) {
                                const uint8_t power[] = {0x14, 0x0A};
                                civ_seq.push_frame(power, sizeof(power));
                            } else {
                                const uint8_t split[] = {0x0F};
                                civ_seq.push_frame(split, sizeof(split));
                            }
                        }
#endif
                    } else if (is_ft991a) {
#if CONFIG_DIGIBRIDGE_TCI_PTT
                        if (icom_lan_client_active()) {
                            std::strcpy(sequence, (poll_count & 1u) == 0
                                                      ? "FA;MD0;TX;PC;"
                                                      : "FA;MD0;TX;FT;RG0;");
                        } else {
                            std::strcpy(sequence, "FA;MD0;TX;");
                        }
#else
                        std::strcpy(sequence, "FA;MD0;");
#endif
                    } else {
#if CONFIG_DIGIBRIDGE_TCI_PTT
                        if (icom_lan_client_active()) {
                            if ((poll_count & 1u) == 0) {
                                std::strcpy(sequence, "FA;MD;DT;TQ;SQ;PC;SM;AN;AR;");
                            } else {
                                std::strcpy(sequence, "FA;MD;DT;TQ;SM;FT;RG;PA;RA;");
                            }
                        } else {
                            std::strcpy(sequence, "FA;MD;DT;TQ;SM;");
                        }
#else
                        std::strcpy(sequence, "FA;MD;DT;");
#endif
                    }
                    sequence_session = 0;
                    receive_sequence = false;
                    next_poll = now + pdMS_TO_TICKS(cat_poll_ms);
                    ++poll_count;
                }
                if (sequence[0] && now >= next_command) {
                    if (!pop_k3_command(sequence, command, sizeof(command))) {
                        ESP_LOGE(TAG, "Invalid internal CAT command sequence");
                        sequence[0] = '\0';
                        tci_stop_tx();
                    } else {
                        next_command = now + pdMS_TO_TICKS(40);
                    }
                }
                if (civ_seq.active() && now >= next_command) {
                    const CivStep step = civ_seq.steps[civ_seq.idx++];
                    if (!civ_seq.active()) {
                        civ_seq.clear();
                    }
                    next_command = now + pdMS_TO_TICKS(40);
                    if (step.action == CivStep::Action::RtsOn) {
                        tx_requested_at.store(now);
                        awaiting_tx_reply.store(true);
                        const esp_err_t rts_err = serial->set_control_line_state(false, true);
                        if (rts_err != ESP_OK) {
                            ESP_LOGE(TAG, "Cannot assert RTS PTT: %s", esp_err_to_name(rts_err));
                            awaiting_tx_reply.store(false);
                            tci_stop_tx();
                        } else {
                            ESP_LOGW(TAG, "RTS PTT asserted (DTR off)");
                            // G90 1C read never reports TX; RTS assert is
                            // the confirmation for TCI and Icom cache.
                            awaiting_tx_reply.store(false);
                            last_ptt_reply.store(now);
                            const uint8_t fake[] = {0xFE, 0xFE, g90::kController,
                                                    g90::kAddress, 0x1C, 0x00, 0x01, 0xFD};
                            icom_lan_on_civ_reply(fake, sizeof(fake));
                            tci_rx_ptt(true);
                        }
                    } else if (step.action == CivStep::Action::RtsOff) {
                        const esp_err_t rts_err = serial->set_control_line_state(false, false);
                        if (rts_err != ESP_OK) {
                            ESP_LOGE(TAG, "Cannot drop RTS PTT: %s", esp_err_to_name(rts_err));
                        } else {
                            ESP_LOGW(TAG, "RTS PTT dropped");
                            const uint8_t fake[] = {0xFE, 0xFE, g90::kController,
                                                    g90::kAddress, 0x1C, 0x00, 0x00, 0xFD};
                            icom_lan_on_civ_reply(fake, sizeof(fake));
                            tci_rx_ptt(false);
                        }
                    } else if (step.frame_len) {
                        if (receive_sequence && step.frame_len >= 6 &&
                            step.frame[4] == 0x1C && step.frame[5] == 0x00) {
                            rx_query_epoch.store(serviced_cancel);
                            rx_query_sent.store(true);
                            receive_sequence = false;
                        }
                        const esp_err_t tx_err = serial->tx_blocking(
                            const_cast<uint8_t *>(step.frame), step.frame_len, 200);
                        if (tx_err != ESP_OK) {
                            ESP_LOGE(TAG, "CI-V command failed: %s", esp_err_to_name(tx_err));
                            civ_seq.clear();
                            tci_stop_tx();
                        }
                    }
                }
#else
                if (now >= next_poll) {
#if CONFIG_DIGIBRIDGE_CAT_ISOLATION_TEST
                    const char *queries[] = {"FA;", "MD;", "DT;", "TQ;", "RX;"};
                    const unsigned phase = (now - isolation_start) / pdMS_TO_TICKS(10000);
                    const char *query = phase < 5 ? queries[phase] : "FA;";
                    if (phase != last_phase && (phase < 5 || last_phase < 5)) {
                        ESP_LOGW(TAG, "CAT isolation phase %u: %s%s", phase, query,
                                 phase >= 5 ? " (complete; FA only)" : "");
                        last_phase = phase;
                    }
                    std::strcpy(command, query);
#else
                    std::strcpy(command, "FA;");
#endif
                    next_poll = now + pdMS_TO_TICKS(cat_poll_ms);
                    ++poll_count;
                }
#endif
                if (command[0]) {
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                    if (stop_tx.load() && serviced_cancel != cancel_epoch.load()) {
                        serviced_cancel = cancel_epoch.load();
                        civ_seq.clear();
                        if (is_g90) {
                            command[0] = '\0';
                            civ_seq.push_action(CivStep::Action::RtsOff);
                            const uint8_t ptt_read[] = {0x1C, 0x00};
                            civ_seq.push_frame(ptt_read, sizeof(ptt_read));
                            next_command = now;
                        } else if (is_ft991a) {
                            std::strcpy(command, "TX0;");
                            std::strcpy(sequence, "TX;");
                        } else {
                            std::strcpy(command, "RX;");
                            std::strcpy(sequence, "TQ;");
                        }
                        sequence_session = 0;
                        receive_sequence = true;
                    }
                    if (receive_sequence && (std::strcmp(command, "TQ;") == 0 ||
                                             std::strcmp(command, "TX;") == 0)) {
                        rx_query_epoch.store(serviced_cancel);
                        rx_query_sent.store(true);
                        receive_sequence = false;
                    }
                    if (std::strcmp(command, "TX;") == 0 && !is_ft991a) {
                        tx_requested_at.store(now);
                        awaiting_tx_reply.store(true);
                    }
                    if (std::strcmp(command, "TX1;") == 0) {
                        tx_requested_at.store(now);
                        awaiting_tx_reply.store(true);
                    }
#endif
                    const esp_err_t query_err = serial->tx_blocking(
                        reinterpret_cast<uint8_t *>(command), std::strlen(command), 200);
                    if (query_err != ESP_OK) {
                        ESP_LOGE(TAG, "CAT command failed: %s", esp_err_to_name(query_err));
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                        sequence[0] = '\0';
                        civ_seq.clear();
                        tci_stop_tx();
#endif
                    }
#if CONFIG_DIGIBRIDGE_TCI_CONTROL
                    else if (std::strcmp(command, "RX;") == 0 || std::strcmp(command, "TX;") == 0 ||
                             std::strcmp(command, "TX1;") == 0 || std::strcmp(command, "TX0;") == 0) {
                        ESP_LOGW(TAG, "CAT PTT command sent: %s", command);
                    }
#endif
                }
                if (now >= next_cat_report) {
                    ESP_LOGI(TAG, "CAT interval: polls=%" PRIu32 " rx_bytes=%" PRIu32
                             " reply_seen=%d; heap=%u largest=%u",
                             poll_count, cat_rx_bytes.exchange(0), k3_reply_seen.load(),
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
                             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
                    poll_count = 0;
                    next_cat_report = now + pdMS_TO_TICKS(10000);
                }
                if (xQueueReceive(disconnect_queue, &disconnected, pdMS_TO_TICKS(20)) == pdTRUE) {
                    break;
                }
            }
        } else {
            xQueueReceive(disconnect_queue, &disconnected, portMAX_DELAY);
        }
        k3_reply_seen.store(false);
        tci_rx_frequency(0);
        serial->set_control_line_state(false, false);  // never leave RTS keyed
        serial.reset();
#else
        if (xQueueReceive(disconnect_queue, &disconnected, portMAX_DELAY) == pdTRUE) {
            serial.reset();
        }
#endif
    }
}
