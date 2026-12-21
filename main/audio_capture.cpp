#include "sdkconfig.h"
#include "audio_capture.h"

#if CONFIG_DIGIBRIDGE_AUDIO_RX_TEST
#include <cinttypes>
#include <cstdint>
#include <atomic>
#include <cstring>
#include <mutex>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/uac_host.h"
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
#include "nvs.h"
#include "nvs_flash.h"
#endif
#if CONFIG_DIGIBRIDGE_TCI_RX
#include "icom_lan.h"
#include "tci_rx.h"
#endif

static const char *TAG = "audio_test";
#if CONFIG_DIGIBRIDGE_UAC_PRIORITY_TEST
static constexpr size_t uac_event_task_priority = CONFIG_DIGIBRIDGE_UAC_TEST_PRIORITY;
#else
static constexpr size_t uac_event_task_priority = 12;
#endif
static_assert(uac_event_task_priority > 0 && uac_event_task_priority < configMAX_PRIORITIES);
static QueueHandle_t events;
// RX and TX share the driver's physical USB device registration.
static std::mutex audio_lifecycle_mutex;
static std::atomic<unsigned> rx_level{100};
#if CONFIG_DIGIBRIDGE_AUDIO_TX_SILENCE_TEST || CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
static QueueHandle_t output_events;
#endif
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
struct TxPacket {
    uint32_t epoch;
    size_t length;
    uint8_t pcm[3840];
};
static QueueHandle_t tx_packets;
static std::atomic<bool> output_ready{false};
static std::atomic<bool> output_streaming{false};
// Half-duplex USB channel swap: the S3 DWC host cannot claim hub + RX isoc
// + TX isoc + DE-19 serial at once (HCD channels exhausted; whichever
// claims last fails). TX opens lazily on key-up after RX yields its
// channel, and closes on unkey so RX can reopen. Serial stays claimed.
static std::atomic<bool> rx_yield_requested{false};
static std::atomic<bool> rx_yielded{false};
static std::atomic<uint32_t> output_refill_events{0};
static uac_host_device_handle_t tx_level_device = nullptr;
static AudioLevelState tx_level_state;
static int saved_tx_level = -1;
static bool saved_tx_actual = false;
static AudioSavedTx saved_tx_setting;

extern "C" esp_err_t digibridge_uac_volume_range(uac_host_device_handle_t handle,
                                                 int16_t *minimum, int16_t *maximum,
                                                 int16_t *resolution);

static esp_err_t load_audio_levels()
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        return err;
    }
    nvs_handle_t storage;
    err = nvs_open("audio_levels", NVS_READONLY, &storage);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    uint16_t value = 0;
    err = nvs_get_u16(storage, "rx", &value);
    if (err == ESP_ERR_NVS_TYPE_MISMATCH) {  // legacy u8 record
        uint8_t legacy = 0;
        err = nvs_get_u8(storage, "rx", &legacy);
        value = legacy;
    }
    if (err == ESP_OK && value <= 800) {
        rx_level.store(value);
        ESP_LOGI(TAG, "Restored RX software level: %u%%", value);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Invalid saved RX level: %s (value=%u)",
                 esp_err_to_name(err), value);
        nvs_close(storage);
        return err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
    }
    uint8_t bytes[5];
    size_t length = sizeof(bytes);
    err = nvs_get_blob(storage, "tx_state", bytes, &length);
    if (err == ESP_OK) {
        if (!decode_audio_saved_tx(bytes, length, saved_tx_setting)) {
            ESP_LOGE(TAG, "Invalid saved TX level record");
            nvs_close(storage);
            return ESP_ERR_INVALID_RESPONSE;
        }
        saved_tx_actual = true;
        saved_tx_level = static_cast<int>(saved_tx_setting.percent);
        nvs_close(storage);
        return ESP_OK;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Cannot read saved TX level record: %s", esp_err_to_name(err));
        nvs_close(storage);
        return err;
    }
    // Preserve settings from the first percentage-only prototype.
    uint8_t tx_value = 0;
    err = nvs_get_u8(storage, "tx", &tx_value);
    value = tx_value;
    if (err == ESP_OK && value <= 100) {
        saved_tx_level = value;
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Invalid saved TX level: %s (value=%u)",
                 esp_err_to_name(err), value);
        nvs_close(storage);
        return err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
    }
    nvs_close(storage);
    return ESP_OK;
}

static esp_err_t save_audio_level(const char *key, unsigned percent)
{
    nvs_handle_t storage;
    esp_err_t err = nvs_open("audio_levels", NVS_READWRITE, &storage);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u16(storage, key, static_cast<uint16_t>(percent));
    if (err == ESP_OK) {
        err = nvs_commit(storage);
    }
    nvs_close(storage);
    return err;
}

static esp_err_t read_tx_level(uac_host_device_handle_t device)
{
    int16_t db = 0;
    bool muted = false;
    esp_err_t err = uac_host_device_get_volume_db(device, &db);
    if (err == ESP_OK) {
        err = uac_host_device_get_mute(device, &muted);
    }
    if (err == ESP_OK) {
        tx_level_state.tx_db = db;
        tx_level_state.tx_muted = muted;
    }
    return err;
}

static esp_err_t save_tx_level(unsigned percent)
{
    uint8_t bytes[5];
    const AudioSavedTx setting{percent, tx_level_state.tx_db, tx_level_state.tx_muted};
    encode_audio_saved_tx(setting, bytes);
    nvs_handle_t storage;
    esp_err_t err = nvs_open("audio_levels", NVS_READWRITE, &storage);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(storage, "tx_state", bytes, sizeof(bytes));
    if (err == ESP_OK) {
        err = nvs_commit(storage);
    }
    nvs_close(storage);
    return err;
}

static esp_err_t restore_tx_hardware(uac_host_device_handle_t device,
                                      int16_t db, bool muted)
{
    esp_err_t err = uac_host_device_set_volume_db(device, db);
    if (err == ESP_OK) {
        err = uac_host_device_set_mute(device, muted);
    }
    if (err == ESP_OK) {
        err = read_tx_level(device);
    }
    if (err == ESP_OK &&
        (tx_level_state.tx_db != db || tx_level_state.tx_muted != muted)) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err != ESP_OK) {
        output_ready.store(false);
        ESP_LOGE(TAG, "TX hardware state verification failed; TX disabled: %s", esp_err_to_name(err));
        tci_audio_status();
    }
    return err;
}

static esp_err_t apply_tx_level(uac_host_device_handle_t device, unsigned percent,
                                bool persist)
{
    esp_err_t err = read_tx_level(device);
    if (err != ESP_OK) {
        return err;
    }
    const int16_t previous_db = tx_level_state.tx_db;
    const bool previous_mute = tx_level_state.tx_muted;
    const int16_t target = percent == 0 ? previous_db :
        audio_volume_target(percent, tx_level_state.tx_min,
                            tx_level_state.tx_max, tx_level_state.tx_res);
    if (percent != 0) {
        err = uac_host_device_set_volume_db(device, target);
    }
    if (err == ESP_OK) {
        err = uac_host_device_set_mute(device, percent == 0);
    }
    if (err == ESP_OK) {
        err = read_tx_level(device);
    }
    if (err == ESP_OK && !audio_tx_readback_valid(percent, tx_level_state.tx_db,
                                                 tx_level_state.tx_muted,
                                                 tx_level_state.tx_min, tx_level_state.tx_max)) {
        ESP_LOGE(TAG, "Invalid TX level readback: target=%d actual=%d mute=%s",
                 target, tx_level_state.tx_db, tx_level_state.tx_muted ? "true" : "false");
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK && tx_level_state.tx_db != target) {
        ESP_LOGW(TAG, "TX codec adjusted volume: requested=%.4f dB actual=%.4f dB",
                 target / 256.0, tx_level_state.tx_db / 256.0);
    }
    if (err == ESP_OK) {
        // Confirm the measured setting is stable and can be restored exactly.
        err = restore_tx_hardware(device, tx_level_state.tx_db, tx_level_state.tx_muted);
    }
    if (err == ESP_OK && persist) {
        err = save_tx_level(percent);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TX level change failed; restoring previous hardware level: %s",
                 esp_err_to_name(err));
        restore_tx_hardware(device, previous_db, previous_mute);
        return err;
    }
    tx_level_state.tx_percent = static_cast<int>(percent);
    saved_tx_level = static_cast<int>(percent);
    saved_tx_setting = {percent, tx_level_state.tx_db, tx_level_state.tx_muted};
    saved_tx_actual = true;
    return ESP_OK;
}

static esp_err_t prepare_tx_levels(uac_host_device_handle_t device)
{
    tx_level_state = {};
    tx_level_state.tx_connected = true;
    tx_level_device = device;
    esp_err_t err = digibridge_uac_volume_range(device, &tx_level_state.tx_min,
                                               &tx_level_state.tx_max, &tx_level_state.tx_res);
    if (err == ESP_OK && !audio_volume_range_valid(tx_level_state.tx_min,
                                                  tx_level_state.tx_max, tx_level_state.tx_res)) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        err = read_tx_level(device);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TX codec level controls unavailable: %s", esp_err_to_name(err));
        return saved_tx_level >= 0 ? err : ESP_OK;
    }
    tx_level_state.tx_controls_available = true;
    if (saved_tx_level >= 0) {
        if (saved_tx_actual) {
            if (!audio_tx_readback_valid(saved_tx_setting.percent, saved_tx_setting.db,
                                         saved_tx_setting.muted, tx_level_state.tx_min,
                                         tx_level_state.tx_max)) {
                err = ESP_ERR_INVALID_RESPONSE;
            } else {
                err = restore_tx_hardware(device, saved_tx_setting.db, saved_tx_setting.muted);
                tx_level_state.tx_percent = saved_tx_level;
            }
        } else {
            err = apply_tx_level(device, static_cast<unsigned>(saved_tx_level), false);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot restore saved TX level; TX startup rejected");
            return err;
        }
        ESP_LOGI(TAG, "Restored TX codec level: %d%%, %.4f dB, mute=%s",
                 saved_tx_level, tx_level_state.tx_db / 256.0,
                 tx_level_state.tx_muted ? "true" : "false");
    }
    return ESP_OK;
}
#endif

float audio_rx_gain()
{
    return audio_rx_scale(rx_level.load());
}

esp_err_t audio_level_control(const AudioLevelCommand &command, AudioLevelState &state)
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    const std::lock_guard<std::mutex> lock(audio_lifecycle_mutex);
    esp_err_t err = ESP_OK;
    if (command.action == AudioLevelAction::Rx || command.action == AudioLevelAction::Tx) {
        if (tci_tx_active() || output_streaming.load()) {
            ESP_LOGW(TAG, "Audio level changes rejected during TX");
            return ESP_ERR_INVALID_STATE;
        }
        if (command.percent > (command.action == AudioLevelAction::Rx ? 800u : 100u)) {
            return ESP_ERR_INVALID_ARG;
        }
        if (command.action == AudioLevelAction::Rx) {
            err = save_audio_level("rx", command.percent);
            if (err == ESP_OK) {
                rx_level.store(command.percent);
            }
        } else if (!tx_level_device || !tx_level_state.tx_controls_available ||
                   !output_ready.load()) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            err = apply_tx_level(tx_level_device, command.percent, true);
        }
    } else if (tx_level_device && tx_level_state.tx_controls_available &&
               !tci_tx_active() && !output_streaming.load()) {
        err = read_tx_level(tx_level_device);
    }
    state = tx_level_state;
    state.rx_percent = rx_level.load();
    state.tx_ready = output_ready.load();
    return err;
#else
    (void)command;
    (void)state;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool audio_tx_ready()
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    return output_ready.load();
#else
    return false;
#endif
}

void audio_tx_flush()
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    if (tx_packets) {
        xQueueReset(tx_packets);
    }
#endif
}

#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
static bool any_tx_active() {
    return tci_tx_active() || icom_lan_tx_active();
}
static uint32_t active_tx_generation() {
    return (icom_lan_tx_active() || icom_lan_tx_confirm_pending())
        ? icom_lan_tx_generation()
        : tci_tx_generation();
}
#endif

esp_err_t audio_tx_enqueue(const uint8_t *pcm, size_t length, uint32_t epoch)
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    if (!pcm || !length || (length % 4) || length > 8192) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!output_ready.load() || !tx_packets || epoch != active_tx_generation()) {
        return ESP_ERR_INVALID_STATE;
    }
    static TxPacket packet;
    packet.epoch = epoch;
    for (size_t offset = 0; offset < length; offset += packet.length) {
        if (epoch != active_tx_generation()) {
            return ESP_ERR_INVALID_STATE;
        }
        packet.length = length - offset;
        if (packet.length > sizeof(packet.pcm)) {
            packet.length = sizeof(packet.pcm);
        }
        std::memcpy(packet.pcm, pcm + offset, packet.length);
        if (xQueueSend(tx_packets, &packet, pdMS_TO_TICKS(100)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

struct AudioEvent {
    bool connected;
    uint8_t address;
    uint8_t interface_number;
    uac_host_device_handle_t handle;
    uac_host_device_event_t event;
};

static void on_driver_event(uint8_t address, uint8_t interface_number,
                            uac_host_driver_event_t event, void *)
{
    AudioEvent message = {};
    message.connected = true;
    message.address = address;
    message.interface_number = interface_number;
    QueueHandle_t destination = nullptr;
    if (event == UAC_HOST_DRIVER_EVENT_RX_CONNECTED) {
        destination = events;
    }
#if CONFIG_DIGIBRIDGE_AUDIO_TX_SILENCE_TEST || CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    else if (event == UAC_HOST_DRIVER_EVENT_TX_CONNECTED) {
        destination = output_events;
    }
#endif
    if (destination && xQueueSend(destination, &message, 0) != pdTRUE) {
        ESP_LOGE(TAG, "Audio connection event queue full");
    }
}

static void on_device_event(uac_host_device_handle_t handle,
                            uac_host_device_event_t event, void *arg)
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    if (event == UAC_HOST_DEVICE_EVENT_TX_DONE && arg == output_events) {
        output_refill_events.fetch_add(1);
        return;
    }
#endif
    if (event != UAC_HOST_DRIVER_EVENT_DISCONNECTED &&
        event != UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR) {
        return;
    }
    AudioEvent message = {};
    message.handle = handle;
    message.event = event;
    if (xQueueSend(static_cast<QueueHandle_t>(arg), &message, 0) != pdTRUE) {
        ESP_LOGE(TAG, "Audio device event queue full");
    }
}

static esp_err_t open_audio(const AudioEvent &event, unsigned channels,
                            QueueHandle_t destination, uac_host_device_handle_t *device)
{
    const std::lock_guard<std::mutex> lock(audio_lifecycle_mutex);
    uac_host_device_config_t config = {};
    config.addr = event.address;
    config.iface_num = event.interface_number;
    config.buffer_size = 19200;
    config.buffer_threshold = 4800;
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    if (channels == 2) {
        config.buffer_size = 12288;
        config.buffer_threshold = 3840;
    }
#endif
    config.callback = on_device_event;
    config.callback_arg = destination;
    esp_err_t err = uac_host_device_open(&config, device);
    if (err != ESP_OK) {
        return err;
    }
    uac_host_dev_info_t info = {};
    uac_host_dev_alt_param_t format = {};
    err = uac_host_get_device_info(*device, &info);
    // DE-19/DigiRig C-Media codecs, or the FT-991A's TI PCM2903B.
    const bool known_codec = (info.VID == 0x0d8c && (info.PID == 0x013c || info.PID == 0x0012)) ||
                             (info.VID == 0x08bb && info.PID == 0x29b3);
    if (err == ESP_OK && !known_codec) {
        ESP_LOGW(TAG, "Ignoring unrelated audio device %04x:%04x", info.VID, info.PID);
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err == ESP_OK) {
        err = uac_host_get_device_alt_param(*device, 1, &format);
    }
    bool supports_48k = false;
    if (err == ESP_OK) {
        if (format.sample_freq_type == 0) {
            supports_48k = format.sample_freq_lower <= 48000 && format.sample_freq_upper >= 48000;
        } else {
            for (unsigned i = 0; i < format.sample_freq_type && i < UAC_FREQ_NUM_MAX; ++i) {
                supports_48k |= format.sample_freq[i] == 48000;
            }
        }
        if (format.format != 1 || format.channels != channels || format.subframe_size != 2 ||
            format.bit_resolution != 16 || !supports_48k) {
            err = ESP_ERR_NOT_SUPPORTED;
        }
    }
    if (err == ESP_OK) {
        uac_host_stream_config_t stream = {};
        stream.channels = channels;
        stream.bit_resolution = 16;
        stream.sample_freq = 48000;
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        if (channels == 2) {
            stream.flags = FLAG_STREAM_SUSPEND_AFTER_START;
        }
#endif
        err = uac_host_device_start(*device, &stream);
    }
#if CONFIG_DIGIBRIDGE_USB_CODEC_VOLUME_CHECK
    if (err == ESP_OK) {
        const char *direction = channels == 1 ? "RX" : "TX";
        int16_t volume_db = 0;
        const esp_err_t volume_err = uac_host_device_get_volume_db(*device, &volume_db);
        if (volume_err == ESP_OK) {
            ESP_LOGI(TAG, "USB codec %s volume: iface=%u current=%.4f dB raw=%d",
                     direction, event.interface_number, volume_db / 256.0, volume_db);
        } else {
            ESP_LOGW(TAG, "USB codec %s volume read failed: %s",
                     direction, esp_err_to_name(volume_err));
        }
        bool muted = false;
        const esp_err_t mute_err = uac_host_device_get_mute(*device, &muted);
        if (mute_err == ESP_OK) {
            ESP_LOGI(TAG, "USB codec %s mute: iface=%u muted=%s",
                     direction, event.interface_number, muted ? "true" : "false");
        } else {
            ESP_LOGW(TAG, "USB codec %s mute read failed: %s",
                     direction, esp_err_to_name(mute_err));
        }
    }
#endif
    if (err == ESP_OK && channels == 1) {
        int16_t volume_db = 0;
        const esp_err_t volume_err = uac_host_device_get_volume_db(*device, &volume_db);
        bool muted = false;
        const esp_err_t mute_err = uac_host_device_get_mute(*device, &muted);
        ESP_LOGI(TAG, "USB codec RX volume: iface=%u current=%.4f dB raw=%d err=%s mute=%s mute_err=%s",
                 event.interface_number, volume_db / 256.0, volume_db,
                 esp_err_to_name(volume_err), muted ? "true" : "false",
                 esp_err_to_name(mute_err));
        if (mute_err == ESP_OK && muted) {
            ESP_LOGI(TAG, "USB codec RX unmute: %s",
                     esp_err_to_name(uac_host_device_set_mute(*device, false)));
        }
        bool agc = false;
        const esp_err_t agc_err = uac_host_device_get_agc(*device, 10, &agc);
        ESP_LOGI(TAG, "USB codec RX AGC FU10: %s err=%s", agc ? "on" : "off",
                 esp_err_to_name(agc_err));
        if (agc_err == ESP_OK && !agc) {
            ESP_LOGI(TAG, "USB codec RX AGC on: %s",
                     esp_err_to_name(uac_host_device_set_agc(*device, 10, true)));
        }
        int16_t vol_min = 0, vol_max = 0, vol_res = 0;
        const esp_err_t range_err = uac_host_device_get_volume_range_db(*device, &vol_min, &vol_max, &vol_res);
        ESP_LOGI(TAG, "USB codec RX volume range: min=%.2f max=%.2f res=%.4f dB err=%s",
                 vol_min / 256.0, vol_max / 256.0, vol_res / 256.0, esp_err_to_name(range_err));
    }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    if (err == ESP_OK && channels == 2) {
        err = prepare_tx_levels(*device);
    }
#endif
    return err;
}

static void close_audio(uac_host_device_handle_t device)
{
    const std::lock_guard<std::mutex> lock(audio_lifecycle_mutex);
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    if (device && device == tx_level_device) {
        tx_level_device = nullptr;
        tx_level_state.tx_connected = false;
        tx_level_state.tx_controls_available = false;
    }
#endif
    if (device) {
        esp_err_t err = uac_host_device_close(device);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot close audio interface: %s", esp_err_to_name(err));
        }
    }
}

static void capture_audio(const AudioEvent &event)
{
    uac_host_device_handle_t device = nullptr;
    esp_err_t err = open_audio(event, 1, events, &device);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot start 48 kHz mono input: %s", esp_err_to_name(err));
    } else {
#if CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_TEST
        ESP_LOGI(TAG, "Capturing and discarding USB input during synthetic TCI test");
#elif CONFIG_DIGIBRIDGE_TCI_RX
        ESP_LOGI(TAG, "Streaming 48000 Hz mono input to TCI when subscribed");
#else
        ESP_LOGI(TAG, "Capturing 10 seconds: 48000 Hz, mono, 16-bit");
#endif
        uint8_t buffer[1920];
        uint64_t total = 0;
        uint32_t peak = 0;
        uint32_t timeouts = 0;
        const int64_t start = esp_timer_get_time();
        const int64_t report_interval =
#if CONFIG_DIGIBRIDGE_TCI_RX
            10000000;
#else
            1000000;
#endif
        int64_t next_report = start + report_interval;
        while (
#if CONFIG_DIGIBRIDGE_TCI_RX
            true
#else
            esp_timer_get_time() - start < 10000000
#endif
        ) {
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
            if (rx_yield_requested.load()) {
                ESP_LOGI(TAG, "RX yielding USB channel for TX audio");
                close_audio(device);
                device = nullptr;
                rx_yielded.store(true);
                while (rx_yield_requested.load()) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                rx_yielded.store(false);
                err = open_audio(event, 1, events, &device);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Cannot reopen RX audio after TX: %s", esp_err_to_name(err));
                    break;
                }
                ESP_LOGI(TAG, "RX audio reopened after TX");
                continue;
            }
#endif
            AudioEvent pending = {};
            if (xQueueReceive(events, &pending, 0) == pdTRUE) {
                if (!pending.connected && pending.handle == device) {
                    ESP_LOGE(TAG, "Audio %s", pending.event == UAC_HOST_DRIVER_EVENT_DISCONNECTED ?
                             "disconnected" : "transfer error");
                    break;
                }
                ESP_LOGW(TAG, "Unexpected audio event during capture");
            }
            uint32_t count = 0;
            err = uac_host_device_read(device, buffer, sizeof(buffer), &count, pdMS_TO_TICKS(40));
            if (err == ESP_ERR_TIMEOUT) {
                ++timeouts;
            } else if (err != ESP_OK) {
                ESP_LOGE(TAG, "Audio read failed: %s", esp_err_to_name(err));
                break;
            } else {
                total += count;
                if ((count & 1) != 0) {
                    ESP_LOGE(TAG, "Audio read returned an incomplete sample");
                    break;
                }
#if CONFIG_DIGIBRIDGE_TCI_RX && !CONFIG_DIGIBRIDGE_TCI_SYNTHETIC_TEST
                tci_rx_audio(buffer, count);
                icom_lan_rx_audio(buffer, count);
#endif
                for (uint32_t i = 0; i < count; i += 2) {
                    const int32_t sample = static_cast<int16_t>(
                        static_cast<uint16_t>(buffer[i]) | (static_cast<uint16_t>(buffer[i + 1]) << 8));
                    const uint32_t magnitude = sample < 0 ? -sample : sample;
                    if (magnitude > peak) {
                        peak = magnitude;
                    }
                }
            }
            if (esp_timer_get_time() >= next_report) {
                ESP_LOGI(TAG, "Captured %" PRIu64 " bytes; peak=%" PRIu32 "; timeouts=%" PRIu32,
                         total, peak, timeouts);
                next_report += report_interval;
            }
        }
        const int64_t elapsed = esp_timer_get_time() - start;
        ESP_LOGI(TAG, "Capture ended: %" PRIu64 " bytes in %" PRId64 " ms; peak=%" PRIu32
                 "; timeouts=%" PRIu32, total, elapsed / 1000, peak, timeouts);
    }
    close_audio(device);
}

#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
static void output_task(void *)
{
    static TxPacket packet;
    uint8_t silence[3840] = {};
    for (;;) {
        AudioEvent event = {};
        if (xQueueReceive(output_events, &event, portMAX_DELAY) != pdTRUE || !event.connected) {
            continue;
        }
        uac_host_device_handle_t device = nullptr;
        esp_err_t err = ESP_OK;
        bool active = false;
        uint32_t epoch = 0;
        uint64_t total = 0;
        uint64_t network_total = 0;
        uint32_t underruns = 0;
        uint32_t startup_underruns = 0;
        uint32_t buffered_waits = 0;
        uint32_t refill_event = 0;
        int64_t priming_at = 0;
        int64_t started_at = 0;
        int64_t last_network_at = 0;
        int64_t report_at = esp_timer_get_time() + 10000000;
        // Lazy open: claiming TX at connect starves RX or serial of HCD
        // channels. Wait for key-up, yield RX, then open (see rx_yield_*).
        output_ready.store(true);
        tci_audio_status();
        ESP_LOGI(TAG, "TCI transmit output present: 48000 Hz stereo PCM16 (lazy open on TX)");
        while (!any_tx_active()) {
            AudioEvent pending = {};
            if (xQueueReceive(output_events, &pending, pdMS_TO_TICKS(50)) == pdTRUE &&
                !pending.connected) {
                ESP_LOGE(TAG, "TCI output disconnected before TX");
                output_ready.store(false);
                tci_audio_status();
                goto next_output_event;
            }
        }
        rx_yield_requested.store(true);
        for (int waited = 0; !rx_yielded.load() && waited < 3000; waited += 20) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (!rx_yielded.load()) {
            ESP_LOGW(TAG, "RX did not yield USB channel; trying TX open anyway");
        }
        err = open_audio(event, 2, output_events, &device);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot prepare 48 kHz stereo output: %s", esp_err_to_name(err));
            close_audio(device);
            rx_yield_requested.store(false);
            // Wait for unkey, then re-arm lazy open for the next session.
            while (any_tx_active()) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            xQueueSendToFront(output_events, &event, 0);
            goto next_output_event;
        }
        ESP_LOGI(TAG, "TCI transmit output opened for TX session");
        for (;;) {
            AudioEvent pending = {};
            if (xQueueReceive(output_events, &pending, 0) == pdTRUE) {
                if (!pending.connected && pending.handle == device) {
                    ESP_LOGE(TAG, "TCI output %s",
                             pending.event == UAC_HOST_DRIVER_EVENT_DISCONNECTED ?
                             "disconnected" : "transfer error");
                    break;
                }
                ESP_LOGW(TAG, "Unexpected TCI output event");
            }
            if (active && (!any_tx_active() || epoch != active_tx_generation())) {
                err = uac_host_device_suspend(device);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Cannot flush/suspend TCI output: %s", esp_err_to_name(err));
                    break;
                }
                active = false;
                output_streaming.store(false);
                close_audio(device);
                device = nullptr;
                rx_yield_requested.store(false);
                ESP_LOGI(TAG, "TCI output closed; RX channel released");
                ESP_LOGI(TAG, "TCI output accepted %" PRIu64 " bytes (network=%" PRIu64
                         "); underruns=%" PRIu32 " startup=%" PRIu32 " stream=%" PRIu32
                         " buffered_waits=%" PRIu32 " uac_priority=%zu",
                         total, network_total, underruns, startup_underruns,
                         underruns - startup_underruns, buffered_waits, uac_event_task_priority);
                ESP_LOGI(TAG, "TCI output suspended; queued USB audio flushed");
                // Re-arm lazy open for the next TX session.
                xQueueSendToFront(output_events, &event, 0);
                goto next_output_event;
            }
            if (!any_tx_active()) {
                priming_at = 0;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (!active) {
                if (!priming_at || epoch != active_tx_generation()) {
                    epoch = active_tx_generation();
                    priming_at = esp_timer_get_time();
                }
                if (tci_tx_active()) {
                    tci_tx_request_audio();
                }
                const UBaseType_t queued = uxQueueMessagesWaiting(tx_packets);
                const UBaseType_t min_blocks = icom_lan_tx_active() ? 12 : tci_tx_packet_slots;
                if (!queued || (queued < min_blocks &&
                                esp_timer_get_time() - priming_at < 200000)) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                if (!any_tx_active() || epoch != active_tx_generation()) {
                    continue;
                }
                err = uac_host_device_resume(device);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Cannot resume TCI output: %s", esp_err_to_name(err));
                    break;
                }
                active = true;
                output_streaming.store(true);
                total = 0;
                network_total = 0;
                underruns = 0;
                startup_underruns = 0;
                buffered_waits = 0;
                started_at = priming_at;
                last_network_at = 0;
                report_at = esp_timer_get_time() + 10000000;
                ESP_LOGI(TAG, "TCI output prebuffered %u blocks at=%" PRId64 " ms",
                         static_cast<unsigned>(queued),
                         (esp_timer_get_time() - priming_at) / 1000);
            }
            if (tci_tx_active()) {
                tci_tx_request_audio();
            }
            const bool received = xQueueReceive(tx_packets, &packet, pdMS_TO_TICKS(10)) == pdTRUE;
            if (!any_tx_active() || epoch != active_tx_generation()) {
                continue;
            }
            if (received && packet.epoch != epoch) {
                continue;
            }
            if (!received && output_refill_events.load() == refill_event) {
                ++buffered_waits;
                continue;
            }
            if (!received) {
                ++underruns;
                if (!network_total) {
                    ++startup_underruns;
                }
                if (underruns <= 10 || underruns % 25 == 0) {
                    const int64_t now = esp_timer_get_time();
                    ESP_LOGW(TAG, "TCI output underrun=%" PRIu32 " %s at=%" PRId64
                             " ms since_audio=%" PRId64 " ms network=%" PRIu64 " bytes",
                             underruns, network_total ? "stream" : "startup",
                             (now - started_at) / 1000,
                             (now - (last_network_at ? last_network_at : started_at)) / 1000,
                             network_total);
                }
            }
            uint8_t *pcm = received ? packet.pcm : silence;
            const size_t length = received ? packet.length : sizeof(silence);
            // Preserve low-buffer notifications raised during the write itself.
            refill_event = output_refill_events.load();
            err = uac_host_device_write(device, pcm, length, pdMS_TO_TICKS(100));
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "TCI output write failed: %s", esp_err_to_name(err));
                break;
            }
            total += length;
            if (received) {
                last_network_at = esp_timer_get_time();
                if (!network_total) {
                    ESP_LOGI(TAG, "TCI first network audio accepted at=%" PRId64 " ms",
                             (last_network_at - started_at) / 1000);
                }
                network_total += length;
                if (tci_tx_active()) {
                    tci_tx_audio_consumed(static_cast<uint32_t>(length / 4), epoch);
                }
            }
            if (esp_timer_get_time() >= report_at) {
                ESP_LOGI(TAG, "TCI output accepted %" PRIu64 " bytes (network=%" PRIu64
                         "); underruns=%" PRIu32 " startup=%" PRIu32 " stream=%" PRIu32
                         " buffered_waits=%" PRIu32,
                         total, network_total, underruns, startup_underruns,
                         underruns - startup_underruns, buffered_waits);
                report_at += 10000000;
            }
        }
        output_streaming.store(false);
        output_ready.store(false);
        tci_stop_tx();
        tci_audio_status();
        close_audio(device);
        rx_yield_requested.store(false);
        next_output_event:
        ;
    }
}
#elif CONFIG_DIGIBRIDGE_AUDIO_TX_SILENCE_TEST
static void output_task(void *)
{
    for (;;) {
        AudioEvent event = {};
        if (xQueueReceive(output_events, &event, portMAX_DELAY) != pdTRUE || !event.connected) {
            continue;
        }
        uac_host_device_handle_t device = nullptr;
        esp_err_t err = open_audio(event, 2, output_events, &device);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot start 48 kHz stereo output: %s", esp_err_to_name(err));
            close_audio(device);
            continue;
        }
        ESP_LOGI(TAG, "Sending silent 48000 Hz stereo audio for 10 seconds");
        uint8_t silence[3840] = {};
        uint64_t total = 0;
        const int64_t start = esp_timer_get_time();
        int64_t next_report = start + 1000000;
        while (esp_timer_get_time() - start < 10000000) {
            AudioEvent pending = {};
            if (xQueueReceive(output_events, &pending, 0) == pdTRUE) {
                if (!pending.connected && pending.handle == device) {
                    ESP_LOGE(TAG, "Audio output %s", pending.event == UAC_HOST_DRIVER_EVENT_DISCONNECTED ?
                             "disconnected" : "transfer error");
                    break;
                }
                ESP_LOGW(TAG, "Unexpected audio output event");
            }
            err = uac_host_device_write(device, silence, sizeof(silence), pdMS_TO_TICKS(100));
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Audio output write failed: %s", esp_err_to_name(err));
                break;
            }
            total += sizeof(silence);
            if (esp_timer_get_time() >= next_report) {
                ESP_LOGI(TAG, "Output accepted %" PRIu64 " silent bytes", total);
                next_report += 1000000;
            }
        }
        const int64_t elapsed = esp_timer_get_time() - start;
        ESP_LOGI(TAG, "Output ended: %" PRIu64 " silent bytes accepted in %" PRId64 " ms",
                 total, elapsed / 1000);
        close_audio(device);
    }
}
#endif

static void audio_task(void *)
{
    for (;;) {
        AudioEvent event = {};
        if (xQueueReceive(events, &event, portMAX_DELAY) == pdTRUE && event.connected) {
            capture_audio(event);
        }
    }
}

esp_err_t start_audio_capture_diagnostic()
{
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    const esp_err_t levels_err = load_audio_levels();
    if (levels_err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot load audio level settings: %s", esp_err_to_name(levels_err));
        return levels_err;
    }
#endif
    events = xQueueCreate(8, sizeof(AudioEvent));
    if (!events) {
        return ESP_ERR_NO_MEM;
    }
    TaskHandle_t capture_task = nullptr;
    if (xTaskCreate(audio_task, "audio_capture", 12288, nullptr, 5, &capture_task) != pdPASS) {
        vQueueDelete(events);
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_DIGIBRIDGE_AUDIO_TX_SILENCE_TEST || CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
    output_events = xQueueCreate(8, sizeof(AudioEvent));
    if (!output_events) {
        vTaskDelete(capture_task);
        vQueueDelete(events);
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
#if CONFIG_SPIRAM
    tx_packets = xQueueCreateWithCaps(16, sizeof(TxPacket), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tx_packets) {
        tx_packets = xQueueCreate(tci_tx_packet_slots, sizeof(TxPacket));
    }
#else
    tx_packets = xQueueCreate(tci_tx_packet_slots, sizeof(TxPacket));
#endif
    if (!tx_packets) {
        vTaskDelete(capture_task);
        vQueueDelete(output_events);
        vQueueDelete(events);
        return ESP_ERR_NO_MEM;
    }
#endif
    TaskHandle_t playback_task = nullptr;
    if (xTaskCreatePinnedToCore(output_task, "audio_output", 12288, nullptr, 7, &playback_task, 1) != pdPASS) {
        vTaskDelete(capture_task);
        vQueueDelete(output_events);
        vQueueDelete(events);
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        vQueueDelete(tx_packets);
#endif
        return ESP_ERR_NO_MEM;
    }
#endif
    uac_host_driver_config_t config = {};
    config.create_background_task = true;
    config.task_priority = uac_event_task_priority;
    config.stack_size = 4096;
    config.core_id = 1;
    config.callback = on_driver_event;
    esp_err_t err = uac_host_install(&config);
    if (err != ESP_OK) {
        vTaskDelete(capture_task);
#if CONFIG_DIGIBRIDGE_AUDIO_TX_SILENCE_TEST || CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        vTaskDelete(playback_task);
        vQueueDelete(output_events);
#if CONFIG_DIGIBRIDGE_TCI_TX_AUDIO
        vQueueDelete(tx_packets);
#endif
#endif
        vQueueDelete(events);
    }
    return err;
}
#endif
