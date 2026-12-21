# Instrument a build-local copy; never modify the component-manager cache.
idf_component_get_property(uac_dir usb_host_uac COMPONENT_DIR)
idf_component_get_property(uac_lib usb_host_uac COMPONENT_LIB)
set(uac_source "${uac_dir}/uac_host.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${uac_source}")
file(READ "${uac_source}" uac_code)

function(usb_diag_replace variable before after)
    string(FIND "${${variable}}" "${before}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "USB diagnostic ${variable} anchor missing: ${before}")
    endif()
    string(REPLACE "${before}" "" remainder "${${variable}}")
    string(LENGTH "${${variable}}" original_length)
    string(LENGTH "${remainder}" remaining_length)
    string(LENGTH "${before}" anchor_length)
    math(EXPR removed_length "${original_length} - ${remaining_length}")
    if(NOT removed_length EQUAL anchor_length)
        message(FATAL_ERROR "USB diagnostic ${variable} anchor is not unique: ${before}")
    endif()
    string(REPLACE "${before}" "${after}" updated "${${variable}}")
    set(${variable} "${updated}" PARENT_SCOPE)
endfunction()

function(uac_diag_replace before after)
    usb_diag_replace(uac_code "${before}" "${after}")
    set(uac_code "${uac_code}" PARENT_SCOPE)
endfunction()

if(CONFIG_DIGIBRIDGE_USB_CODEC_VOLUME_CHECK)
    uac_diag_replace([=[    ESP_LOGD(TAG, "Volume range: min %.4fdb (0x%04X), max %.4fdb (0x%04X), res %.4fdb (0x%04X)", _volume_db_i16_2_f(volume_min), volume_min,
             _volume_db_i16_2_f(volume_max), volume_max, _volume_db_i16_2_f(volume_res), volume_res);]=]
        [=[    ESP_LOGI(TAG, "USB codec volume range: iface=%u min=%.4f dB raw=%d"
                 " max=%.4f dB raw=%d res=%.4f dB raw=%d",
                 (unsigned)iface->dev_info.iface_num,
                 _volume_db_i16_2_f(volume_min), volume_min,
                 _volume_db_i16_2_f(volume_max), volume_max,
                 _volume_db_i16_2_f(volume_res), volume_res);]=])
endif()

# Expose a fresh, validated range read without accessing private SDK structs in C++.
uac_diag_replace("esp_err_t uac_host_device_get_volume_db(" [=[
esp_err_t digibridge_uac_volume_range(uac_host_device_handle_t handle,
                                     int16_t *minimum, int16_t *maximum,
                                     int16_t *resolution)
{
    uac_iface_t *iface = get_iface_by_handle(handle);
    UAC_RETURN_ON_INVALID_ARG(iface);
    UAC_RETURN_ON_INVALID_ARG(minimum);
    UAC_RETURN_ON_INVALID_ARG(maximum);
    UAC_RETURN_ON_INVALID_ARG(resolution);
    UAC_RETURN_ON_ERROR(uac_host_interface_try_lock(iface, DEFAULT_CTRL_XFER_TIMEOUT_MS),
                        "Unable to lock UAC interface for volume range");
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (iface->state == UAC_INTERFACE_STATE_ACTIVE || iface->state == UAC_INTERFACE_STATE_READY) {
        ret = uac_cs_request_get_volume_range(iface, minimum, maximum, resolution);
        if (ret == ESP_OK) {
            iface->vol_min_db = *minimum;
            iface->vol_max_db = *maximum;
            iface->vol_res_db = *resolution;
        }
    }
    uac_host_interface_unlock(iface);
    return ret;
}

esp_err_t uac_host_device_get_volume_db(]=])

uac_diag_replace([=[#include "esp_log.h"]=] [=[#include "esp_log.h"
#include "esp_timer.h"
#include "uac_tx_timing.h"]=])

uac_diag_replace([=[                ep_desc = (const usb_ep_desc_t *)cs_desc;
]=] [=[                ep_desc = (const usb_ep_desc_t *)cs_desc;
                const uint8_t *endpoint_bytes = (const uint8_t *)ep_desc;
                ESP_LOGI(TAG, "UAC clock endpoint: iface=%u alt=%u ep=0x%02x"
                         " attr=0x%02x sync=%u usage=%u interval=%u"
                         " refresh=%d synch_ep=%d",
                         iface_desc->bInterfaceNumber, iface_alt->alt_idx,
                         ep_desc->bEndpointAddress, ep_desc->bmAttributes,
                         (ep_desc->bmAttributes >> 2) & 3,
                         (ep_desc->bmAttributes >> 4) & 3, ep_desc->bInterval,
                         ep_desc->bLength >= 9 ? endpoint_bytes[7] : -1,
                         ep_desc->bLength >= 9 ? endpoint_bytes[8] : -1);
                if (!(ep_desc->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) &&
                    ((ep_desc->bmAttributes >> 2) & 3) == 1) {
                    ESP_LOGW(TAG, "Asynchronous UAC OUT: feedback is not consumed by this driver");
                }
]=])

uac_diag_replace("typedef struct uac_interface {" [=[
typedef struct {
    uint32_t completed, failed, skipped, bad, short_packets;
    uint32_t submit_errors, starved, short_pops, anomalies;
} uac_tx_diag_t;

typedef struct uac_interface {
    uac_tx_diag_t tx_diag;
    uac_tx_timing_t tx_timing;
]=])

uac_diag_replace("static uint32_t _uac_fill_tx_xfer_packets" [=[
static void uac_tx_diag_done(uac_iface_t *iface, const usb_transfer_t *xfer,
                             int64_t completed_at_us)
{
    if (iface->state != UAC_INTERFACE_STATE_ACTIVE ||
        xfer->status == USB_TRANSFER_STATUS_CANCELED ||
        xfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
        return;
    }
    uint32_t skipped = 0, bad = 0, short_packets = 0;
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        for (int i = 0; i < xfer->num_isoc_packets; ++i) {
            const usb_isoc_packet_desc_t *packet = &xfer->isoc_packet_desc[i];
            if (packet->status == USB_TRANSFER_STATUS_SKIPPED) {
                ++skipped;
            } else if (packet->status != USB_TRANSFER_STATUS_COMPLETED) {
                ++bad;
            } else if (packet->actual_num_bytes != packet->num_bytes) {
                ++short_packets;
            }
        }
    }
    const bool anomaly = skipped || bad || short_packets ||
                         xfer->status != USB_TRANSFER_STATUS_COMPLETED;
    UAC_ENTER_CRITICAL();
    if (iface->state == UAC_INTERFACE_STATE_ACTIVE &&
        completed_at_us >= iface->tx_timing.start_us &&
        xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        uac_tx_timing_complete(&iface->tx_timing, completed_at_us);
    }
    iface->tx_diag.completed += xfer->status == USB_TRANSFER_STATUS_COMPLETED;
    iface->tx_diag.failed += xfer->status != USB_TRANSFER_STATUS_COMPLETED;
    iface->tx_diag.skipped += skipped;
    iface->tx_diag.bad += bad;
    iface->tx_diag.short_packets += short_packets;
    iface->tx_diag.anomalies += anomaly;
    const uac_tx_diag_t stats = iface->tx_diag;
    UAC_EXIT_CRITICAL();
    if (anomaly && (stats.anomalies <= 10 || stats.anomalies % 100 == 0)) {
        ESP_LOGW(TAG, "TX USB anomaly: status=%d skipped=%" PRIu32
                 " bad=%" PRIu32 " short=%" PRIu32 " event=%" PRIu32,
                 xfer->status, skipped, bad, short_packets, stats.anomalies);
    }
}

static uint32_t _uac_fill_tx_xfer_packets
]=])

uac_diag_replace([=[static void stream_tx_xfer_submit(usb_transfer_t *out_xfer)
{
    uac_iface_t *iface = out_xfer->context;
    assert(iface);
]=] [=[static void stream_tx_xfer_submit(usb_transfer_t *out_xfer,
                                  int64_t completed_at_us)
{
    uac_iface_t *iface = out_xfer->context;
    assert(iface);
    UAC_ENTER_CRITICAL();
    const int64_t stream_start_us = iface->tx_timing.start_us;
    UAC_EXIT_CRITICAL();
]=])
uac_diag_replace([=[        stream_tx_xfer_submit(out_xfer);]=]
                 [=[        stream_tx_xfer_submit(out_xfer, completed_at_us);]=])
uac_diag_replace([=[            stream_tx_xfer_submit(iface->xfer_list[i]);]=]
                 [=[            stream_tx_xfer_submit(iface->xfer_list[i], 0);]=])

uac_diag_replace([=[        if (unlikely(actual_num_bytes != urb_size)) {
]=] [=[        if (unlikely(actual_num_bytes != urb_size)) {
            UAC_ENTER_CRITICAL();
            ++iface->tx_diag.short_pops;
            UAC_EXIT_CRITICAL();
]=])

uac_diag_replace([=[        usb_host_transfer_submit(out_xfer);
]=] [=[        const int64_t submit_begin_us = esp_timer_get_time();
        const esp_err_t submit_result = usb_host_transfer_submit(out_xfer);
        const int64_t submit_end_us = esp_timer_get_time();
        if (submit_result == ESP_OK) {
            UAC_ENTER_CRITICAL();
            if (iface->state == UAC_INTERFACE_STATE_ACTIVE &&
                iface->tx_timing.start_us == stream_start_us) {
                uac_tx_timing_submit(&iface->tx_timing, submit_begin_us, submit_end_us,
                                     completed_at_us, data_len - actual_num_bytes);
            }
            UAC_EXIT_CRITICAL();
        } else {
            UAC_ENTER_CRITICAL();
            const uint32_t failures = ++iface->tx_diag.submit_errors;
            UAC_EXIT_CRITICAL();
            if (failures <= 10 || failures % 100 == 0) {
                ESP_LOGE(TAG, "TX USB submit failed: %s count=%" PRIu32,
                         esp_err_to_name(submit_result), failures);
            }
        }
]=])

uac_diag_replace([=[        iface->packet_frac_accum = saved_accum;
]=] [=[        UAC_ENTER_CRITICAL();
        ++iface->tx_diag.starved;
        UAC_EXIT_CRITICAL();
        iface->packet_frac_accum = saved_accum;
]=])

uac_diag_replace([=[    // If the iface is not active, cancel the transfer
]=] [=[    const int64_t completed_at_us = esp_timer_get_time();
    uac_tx_diag_done(iface, out_xfer, completed_at_us);
    // If the iface is not active, cancel the transfer
]=])

uac_diag_replace([=[    iface->state = UAC_INTERFACE_STATE_SUSPENDING;
]=] [=[    iface->state = UAC_INTERFACE_STATE_SUSPENDING;
    if (iface->dev_info.type == UAC_STREAM_TX) {
        UAC_ENTER_CRITICAL();
        const uac_tx_diag_t stats = iface->tx_diag;
        UAC_EXIT_CRITICAL();
        ESP_LOGI(TAG, "TX USB summary: completed=%" PRIu32 " failed=%" PRIu32
                 " skipped=%" PRIu32 " bad=%" PRIu32 " short=%" PRIu32
                 " submit_errors=%" PRIu32 " starved=%" PRIu32 " short_pops=%" PRIu32,
                 stats.completed, stats.failed, stats.skipped, stats.bad, stats.short_packets,
                 stats.submit_errors, stats.starved, stats.short_pops);
    }
]=])

uac_diag_replace([=[        // Reset accumulator so suspend/resume does not shift the fractional packet pattern.
]=] [=[        UAC_ENTER_CRITICAL();
        memset(&iface->tx_diag, 0, sizeof(iface->tx_diag));
uac_tx_timing_init(&iface->tx_timing, esp_timer_get_time(),
                   (uint32_t)iface->packet_num * 1000, 1000);
        UAC_EXIT_CRITICAL();
        // Reset accumulator so suspend/resume does not shift the fractional packet pattern.
]=])

uac_diag_replace([=[    iface->state = UAC_INTERFACE_STATE_READY;

    return ESP_OK;
}

/**
 * @brief Resume suspended interface]=] [=[    iface->state = UAC_INTERFACE_STATE_READY;
    if (iface->dev_info.type == UAC_STREAM_TX) {
        // The state mutex is held and timing writers exclude READY interfaces.
        const uac_tx_timing_t *timing = &iface->tx_timing;
        ESP_LOGI(TAG, "TX USB clock profile: attr=0x%02x sync=%u interval=%u"
                 " rate=%" PRIu32 " frame_bytes=%" PRIu32 " packet_bytes=%" PRIu32
                 " remainder=%" PRIu32 " urbs=%u packets=%u freq_set=%u",
                 iface->iface_alt[iface->cur_alt].ep_attr,
                 (iface->iface_alt[iface->cur_alt].ep_attr >> 2) & 3,
                 iface->iface_alt[iface->cur_alt].interval,
                 iface->iface_alt[iface->cur_alt].cur_sampling_freq,
                 iface->packet_frame_size, iface->packet_size, iface->packet_size_frac,
                 iface->xfer_num, iface->packet_num, iface->ep_freq_set);
        ESP_LOGI(TAG, "TX USB timing: start_us=%" PRId64 " first_submit_us=%" PRId64
                 " first_complete_us=%" PRId64 " last_complete_us=%" PRId64
                 " submitted=%" PRIu32 " completed=%" PRIu32
                 " urb_us=%" PRIu32 " frame_us=%" PRIu32,
                 timing->start_us, timing->first_submit_us, timing->first_complete_us,
                 timing->last_complete_us, timing->submitted, timing->completed,
                 timing->urb_us, timing->frame_us);
        ESP_LOGI(TAG, "TX USB timing maxima: complete_gap_us=%" PRId64
                 " submit_gap_us=%" PRId64 " resubmit_delay_us=%" PRId64
                 " submit_call_us=%" PRId64 " complete_gaps=%" PRIu32
                 " submit_gaps=%" PRIu32 " resubmit_delays=%" PRIu32
                 " slow_calls=%" PRIu32 " events=%" PRIu32 " dropped=%" PRIu32
                 " reordered_submits=%" PRIu32,
                 timing->max_complete_gap_us, timing->max_submit_gap_us,
                 timing->max_resubmit_delay_us, timing->max_submit_call_us,
                 timing->complete_gaps, timing->submit_gaps, timing->resubmit_delays,
                 timing->slow_submit_calls, timing->event_count, timing->dropped_events,
                 timing->reordered_submits);
        if (iface->iface_alt[iface->cur_alt].interval != 1) {
            ESP_LOGW(TAG, "TX USB timing budgets assume Full-Speed one-ms packets");
        }
#if CONFIG_DIGIBRIDGE_UAC_TX_VERBOSE_DUMP
        for (uint32_t i = 0; i < timing->event_count; ++i) {
            const uac_tx_timing_event_t *event = &timing->events[i];
            ESP_LOGI(TAG, "TX USB timing event: kind=%u at_us=%" PRId64
                     " delta_us=%" PRId64 " sequence=%" PRIu32 " ring_bytes=%" PRIu32,
                     event->kind, event->at_us, event->delta_us,
                     event->sequence, event->ring_bytes);
        }
        ESP_LOGI(TAG, "TX USB timing windows: width_us=%" PRId64
                 " capacity=%u range_us=%" PRId64 " used=%" PRIu32
                 " out_of_range=%" PRIu32,
                 UAC_TX_TIMING_WINDOW_US, UAC_TX_TIMING_WINDOW_CAPACITY,
                 UAC_TX_TIMING_WINDOW_US * UAC_TX_TIMING_WINDOW_CAPACITY,
                 timing->window_count, timing->window_overflow_events);
        for (uint32_t i = 0; i < timing->window_count; ++i) {
            const uac_tx_timing_window_t *window = &timing->windows[i];
            for (uint32_t kind = 0; kind < UAC_TX_TIMING_KIND_COUNT; ++kind) {
                if (!window->counts[kind]) {
                    continue;
                }
                const uac_tx_timing_event_t *event = &window->worst[kind];
                ESP_LOGI(TAG, "TX USB timing window: index=%" PRIu32
                         " kind=%" PRIu32 " count=%" PRIu32 " at_us=%" PRId64
                         " delta_us=%" PRId64 " sequence=%" PRIu32 " ring_bytes=%" PRIu32,
                         i, kind, window->counts[kind], event->at_us, event->delta_us,
                         event->sequence, event->ring_bytes);
            }
        }
#endif
        if (timing->window_overflow_events) {
            ESP_LOGW(TAG, "TX USB timing window range exceeded; later events are not retained");
        }
    }

    return ESP_OK;
}

/**
 * @brief Resume suspended interface]=])

idf_component_get_property(timer_lib esp_timer COMPONENT_LIB)
target_link_libraries("${uac_lib}" PRIVATE "${timer_lib}")
target_include_directories("${uac_lib}" PRIVATE "${CMAKE_CURRENT_LIST_DIR}")

if(CONFIG_DIGIBRIDGE_USB_HCD_TIMING)
    include("${CMAKE_CURRENT_LIST_DIR}/usb_hcd_tx_diagnostics.cmake")
endif()

set(uac_generated "${CMAKE_CURRENT_BINARY_DIR}/uac_host_diagnostics.c")
file(WRITE "${uac_generated}" "${uac_code}")
get_target_property(uac_sources "${uac_lib}" SOURCES)
list(FIND uac_sources "${uac_source}" uac_index)
if(uac_index EQUAL -1)
    message(FATAL_ERROR "Cannot find UAC host source on ${uac_lib}")
endif()
list(REMOVE_AT uac_sources ${uac_index})
list(APPEND uac_sources "${uac_generated}")
set_property(TARGET "${uac_lib}" PROPERTY SOURCES "${uac_sources}")
