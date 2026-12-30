/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_check.h"
#include "esp_timer.h"

#include "adf_event_hub_port.h"
#include "esp_audio_capture_service.h"
#include "esp_audio_capture_service_setup.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_capture_defaults.h"
#include "esp_capture_service.h"
#include "esp_audio_capture_ai_src.h"
#include "esp_capture_service_ops.h"
#include "esp_codec_dev.h"
#include "esp_muxer.h"
#include "esp_service.h"
#include "dev_audio_codec.h"
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
#include "esp_video_capture_service.h"
#include "esp_video_capture_service_setup.h"
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */

#include "adf_lang_board.h"
#include "adf_lang_capture.h"
#include "adf_lang_core.h"
#include "adf_lang_event.h"

#define CAPTURE_STREAM       0
#define CAPTURE_MAX_CHANNEL  2
#define CAPTURE_VOICE_AI     (ADF_LANG_CAPTURE_AI_VAD | ADF_LANG_CAPTURE_AI_WAKENET | ADF_LANG_CAPTURE_AI_DOA)
#define CAPTURE_AI_ALL       (ADF_LANG_CAPTURE_AI_AEC | ADF_LANG_CAPTURE_AI_NS | CAPTURE_VOICE_AI)
#define CAPTURE_TIMER_STACK  3072
#define CAPTURE_TIMER_PRIO   5

_Static_assert((int)ADF_LANG_CAPTURE_AI_DOA == (int)ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA,
               "AI feature bitmask drifted");
_Static_assert(ADF_LANG_CAPTURE_MAX_STREAMS <= ESP_AUDIO_CAPTURE_SERVICE_MAX_STREAM_NUM,
               "ADF_LANG_CAPTURE_MAX_STREAMS exceeds audio capture service limit");
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
_Static_assert(ADF_LANG_CAPTURE_MAX_STREAMS <= ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM,
               "ADF_LANG_CAPTURE_MAX_STREAMS exceeds video capture service limit");
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */

/**
 * @brief  Capture service, recording state and outstanding device leases
 */
struct adf_lang_capture {
    struct adf_lang_node          node;                                  /*!< Linkable media node, must remain first */
    esp_capture_service_t        *svc;                                   /*!< Native service owned by this handle */
    pthread_mutex_t               lock;                                  /*!< Protects shared state */
    pthread_cond_t                idle_cond;                             /*!< Signals that active calls have drained */
    pthread_mutex_t               op_lock;                               /*!< Serializes recording control operations */
    uint32_t                      active_calls;                          /*!< Calls in progress during teardown */
    adf_lang_capture_cfg_t        cfg;                                   /*!< Effective capture settings */
    adf_lang_recorder_state_t     rec_state;                             /*!< Primary recorder state */
    adf_lang_capture_pcm_level_t  level;                                 /*!< Most recent audio levels */
    adf_lang_op_id_t              current_op;                            /*!< Active operation ID */
    bool                          op_owned_by_caller;                    /*!< Caller must release the operation */
    char                          record_path[ADF_LANG_EVENT_TEXT_LEN];  /*!< Destination of the current recording */
    uint32_t                      last_record_size;                      /*!< Last recorded file size in bytes */
    uint32_t                      record_session;                        /*!< Generation checked by the stop timer */
    int64_t                       record_start_us;                       /*!< Active interval start in microseconds */
    int64_t                       record_paused_elapsed_us;              /*!< Elapsed microseconds before pause */
    atomic_bool                   started;                               /*!< Start requested by the caller */
    bool                          service_running;                       /*!< Native service is running */
    bool                          record_armed;                          /*!< File output is ready to accept data */
    bool                          record_keep_service;                   /*!< Keep service running after record */
    bool                          record_stream_paused;                  /*!< Recording stream paused by binding */
    uint8_t                       caller_disabled_streams;               /*!< Streams disabled by the caller */
    bool                          timer_running;                         /*!< Recording timer task is active */
    bool                          timer_cancel;                          /*!< Cancellation requested by the owner */
    SemaphoreHandle_t             timer_stop_sem;                        /*!< Wakes the timer when stopping early */
    SemaphoreHandle_t             timer_done_sem;                        /*!< Signals timer task completion */
    uint32_t                      codec_mask;                            /*!< Codec registrations held by the handle */
    bool                          rate;                                  /*!< Shared codec clock reference held */
    adf_lang_board_lease_t        adc_lease;                             /*!< Microphone lease */
    adf_lang_board_lease_t        sd_lease;                              /*!< SD card lease */
    adf_lang_board_lease_t        cam_lease;                             /*!< Camera lease */
    adf_lang_cleanup_entry_t      cleanup;                               /*!< Deferred rollback entry */
};

/**
 * @brief  Recording deadline passed to the timer task
 */
typedef struct {
    adf_lang_capture_handle_t  handle;       /*!< Recording handle */
    uint32_t                   duration_ms;  /*!< Recording limit in milliseconds */
    uint32_t                   session;      /*!< Recording generation at timer creation */
} record_timer_arg_t;

static const char *TAG = "ADF_LANG_CAPTURE";

static bool recording_active(adf_lang_capture_handle_t handle)
{
    return handle->rec_state == ADF_LANG_RECORDER_STATE_RECORDING ||
           handle->rec_state == ADF_LANG_RECORDER_STATE_PAUSED ||
           handle->rec_state == ADF_LANG_RECORDER_STATE_FINALIZING;
}

static bool capture_admit(adf_lang_capture_handle_t handle)
{
    if (handle == NULL) {
        return false;
    }
    pthread_mutex_lock(&handle->lock);
    if (handle->node.closing || handle->svc == NULL) {
        pthread_mutex_unlock(&handle->lock);
        return false;
    }
    handle->active_calls++;
    pthread_mutex_unlock(&handle->lock);
    return true;
}

static void capture_release(adf_lang_capture_handle_t handle)
{
    pthread_mutex_lock(&handle->lock);
    if (handle->active_calls > 0) {
        handle->active_calls--;
    }
    if (handle->active_calls == 0) {
        pthread_cond_broadcast(&handle->idle_cond);
    }
    pthread_mutex_unlock(&handle->lock);
}

static const char *record_path_ext(const char *path)
{
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    const char *dot = strrchr(name, '.');
    return dot && dot != name && dot[1] != '\0' ? dot : NULL;
}

static void resolve_last_slice_path(adf_lang_capture_handle_t handle, char *path, size_t path_len)
{
    /* The muxer can still report the previous recording until its first file opens. */
    char last_url[ADF_LANG_EVENT_TEXT_LEN] = {0};
    if (path[0] != '\0' &&
        esp_capture_service_copy_last_storage_url(handle->svc, CAPTURE_STREAM, last_url, sizeof(last_url)) == ESP_OK &&
        last_url[0] != '\0' && esp_capture_service_is_storage_slice(path, last_url)) {
        strncpy(path, last_url, path_len - 1);
        path[path_len - 1] = '\0';
    }
}

static void update_pcm_level(adf_lang_capture_handle_t handle, const void *buf, size_t bytes)
{
    adf_lang_capture_pcm_level_t level;
    if (adf_lang_capture_measure_pcm16(buf, bytes / sizeof(int16_t), &level.peak, &level.rms) == ESP_OK) {
        level.clipping = level.peak >= 32760U;
        pthread_mutex_lock(&handle->lock);
        handle->level = level;
        pthread_mutex_unlock(&handle->lock);
    }
}

static esp_err_t capture_apply_mic_gain(float gain_db)
{
    if (gain_db < 0.0f) {
        return ESP_ERR_INVALID_ARG;
    }
    dev_audio_codec_handles_t *adc = NULL;
    esp_err_t err = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&adc);
    if (err != ESP_OK || adc == NULL || adc->codec_dev == NULL) {
        return err != ESP_OK ? err : ESP_ERR_INVALID_STATE;
    }
    int ret = esp_codec_dev_set_in_gain(adc->codec_dev, gain_db);
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Mic gain %.0f dB rejected: %d", gain_db, ret);
        return ret == ESP_CODEC_DEV_NOT_SUPPORT ? ESP_ERR_NOT_SUPPORTED : ESP_FAIL;
    }
    ESP_LOGI(TAG, "Mic gain %.0f dB", gain_db);
    return ESP_OK;
}

static esp_err_t capture_start_service(adf_lang_capture_handle_t handle)
{
    esp_err_t ret = esp_service_start(handle->node.svc);
    if (ret != ESP_OK) {
        // A failed on_start leaves the service in ERROR until stop resets it.
        esp_service_state_t state;
        if (esp_service_get_state(handle->node.svc, &state) == ESP_OK && state == ESP_SERVICE_STATE_ERROR) {
            (void)esp_service_stop(handle->node.svc);
        }
        return ret;
    }
    handle->service_running = true;
    if (handle->cfg.mic_gain_db >= 0.0f) {
        (void)capture_apply_mic_gain(handle->cfg.mic_gain_db);
    }
    return ESP_OK;
}

static esp_err_t capture_stop_service(adf_lang_capture_handle_t handle)
{
    esp_err_t ret = handle->service_running ? esp_service_stop(handle->node.svc) : ESP_OK;
    if (ret == ESP_OK) {
        handle->service_running = false;
        handle->started = false;
    }
    return ret;
}

static void emit_voice_event(adf_lang_capture_handle_t h, adf_lang_capture_evt_t event,
                             uint32_t value, bool coalescible)
{
    if (!capture_admit(h)) {
        return;
    }
    pthread_mutex_lock(&h->lock);
    adf_lang_op_id_t op_id = h->current_op;
    pthread_mutex_unlock(&h->lock);
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_CAPTURE, h, h->node.gen, op_id,
                          event, 0, ESP_OK, value, NULL, coalescible);
    capture_release(h);
}

static void capture_vad_cb(int state, void *ctx)
{
    emit_voice_event(ctx, ADF_LANG_CAPTURE_EVT_VAD, state != 0, true);
}

static void capture_wakeup_cb(int state, int trigger_ch, void *ctx)
{
    if (state != 0) {
        emit_voice_event(ctx, ADF_LANG_CAPTURE_EVT_WAKEUP, (uint32_t)trigger_ch, false);
    }
}

static void capture_doa_cb(float angle, void *ctx)
{
    uint32_t degrees = angle > 0.0f ? (uint32_t)(angle + 0.5f) : 0;
    emit_voice_event(ctx, ADF_LANG_CAPTURE_EVT_DOA, degrees, true);
}

static esp_media_codec_fourcc_t audio_codec(adf_lang_capture_fmt_t format)
{
    switch (format) {
        case ADF_LANG_CAPTURE_FMT_OPUS:
            return ESP_CAPTURE_FMT_ID_OPUS;
        case ADF_LANG_CAPTURE_FMT_PCM:
            return ESP_CAPTURE_FMT_ID_PCM;
        case ADF_LANG_CAPTURE_FMT_G711A:
            return ESP_CAPTURE_FMT_ID_G711A;
        case ADF_LANG_CAPTURE_FMT_G711U:
            return ESP_CAPTURE_FMT_ID_G711U;
        case ADF_LANG_CAPTURE_FMT_AAC:
        default:
            return ESP_CAPTURE_FMT_ID_AAC;
    }
}

static esp_muxer_type_t default_muxer_type(adf_lang_capture_fmt_t format)
{
    switch (format) {
        case ADF_LANG_CAPTURE_FMT_OPUS:
            return ESP_MUXER_TYPE_OGG;
        case ADF_LANG_CAPTURE_FMT_PCM:
        case ADF_LANG_CAPTURE_FMT_G711A:
        case ADF_LANG_CAPTURE_FMT_G711U:
            return ESP_MUXER_TYPE_WAV;
        case ADF_LANG_CAPTURE_FMT_AAC:
        default:
            return ESP_MUXER_TYPE_MP4;
    }
}

static esp_err_t setup_ai(adf_lang_capture_handle_t h, uint32_t features)
{
    esp_capture_service_ai_audio_src_feature_cfg_t feature_cfg = {0};
    esp_err_t ret = esp_capture_service_ai_audio_src_set_feature(h->svc, features, &feature_cfg);
    ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: AI features 0x%02x rejected: %s", (unsigned)features,
                        esp_err_to_name(ret));
    if (features & ADF_LANG_CAPTURE_AI_VAD) {
        ESP_RETURN_ON_ERROR(esp_capture_service_ai_audio_src_set_vad_cb(h->svc, capture_vad_cb, h),
                            TAG, "Create failed: VAD callback rejected");
    }
    if (features & ADF_LANG_CAPTURE_AI_WAKENET) {
        ESP_RETURN_ON_ERROR(esp_capture_service_ai_audio_src_set_wn_cb(h->svc, capture_wakeup_cb, h),
                            TAG, "Create failed: wake word callback rejected");
    }
    if (features & ADF_LANG_CAPTURE_AI_DOA) {
        ESP_RETURN_ON_ERROR(esp_capture_service_ai_audio_src_set_doa_cb(h->svc, capture_doa_cb, h),
                            TAG, "Create failed: DOA callback rejected");
    }
    return ESP_OK;
}

static esp_err_t create_service(adf_lang_capture_handle_t h, const adf_lang_capture_cfg_t *cfg, uint32_t src_rate)
{
    esp_media_audio_info_t audio = {
        .codec = audio_codec(cfg->format),
        .sample_rate = cfg->sample_rate,
        .bits_per_sample = cfg->bits,
        .channel = cfg->channels,
        .bitrate = cfg->bitrate,
    };
    esp_err_t ret = ESP_OK;
    if (cfg->video != ADF_LANG_CAPTURE_VIDEO_NONE) {
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
        esp_video_capture_service_cfg_t svc_cfg = ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT();
        svc_cfg.audio_dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
        svc_cfg.video_dev_name = ESP_BOARD_DEVICE_NAME_CAMERA;
        svc_cfg.max_stream_num = h->cfg.stream_num;
        ret = esp_video_capture_service_create(&svc_cfg, &h->svc);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: video capture service returned %s", esp_err_to_name(ret));
        h->node.svc = ESP_SERVICE_BASE(h->svc);
        if (cfg->ai_features != 0) {
            ESP_RETURN_ON_ERROR(setup_ai(h, cfg->ai_features), TAG, "Create failed: AI front end not set");
        }
        esp_video_capture_service_setup_t setup = {
            .stream_num = h->cfg.stream_num,
            .fixed_src_sample_rate = src_rate,
            .overlay = {
                .enabled = cfg->overlay_enable,
                .show_camera_type = cfg->overlay_enable,
                .show_datetime = cfg->overlay_enable,
            },
        };
        for (uint8_t i = 0; i < h->cfg.stream_num; i++) {
            setup.streams[i].enabled = true;
            setup.streams[i].audio_info = audio;
            bool h264 = cfg->video == ADF_LANG_CAPTURE_VIDEO_H264;
            setup.streams[i].video_info.codec = h264 ? ESP_CAPTURE_FMT_ID_H264 : ESP_CAPTURE_FMT_ID_MJPEG;
            setup.streams[i].video_info.width = cfg->width;
            setup.streams[i].video_info.height = cfg->height;
            setup.streams[i].video_info.fps = cfg->fps;
            setup.streams[i].muxer_info.muxer_type = default_muxer_type(cfg->format);
            setup.streams[i].muxer_info.slice_duration = cfg->slice_ms;
        }
        ret = esp_video_capture_service_apply_setup(h->svc, &setup);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: video stream setup returned %s", esp_err_to_name(ret));
#if CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3
        // Keep native YUYV through scaling. The S3 scaler cannot resize planar YUV420.
        if (cfg->video == ADF_LANG_CAPTURE_VIDEO_H264) {
            esp_capture_video_info_t source = {
                .format_id = ESP_CAPTURE_FMT_ID_YUV422,
                .width = cfg->width,
                .height = cfg->height,
                .fps = cfg->fps,
            };
            ret = esp_capture_service_set_video_src_fixed_caps(h->svc, &source);
            ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: cannot set camera source format");
        }
#endif  /* CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 */
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
    } else {
        esp_audio_capture_service_cfg_t svc_cfg = ESP_AUDIO_CAPTURE_SERVICE_CFG_DEFAULT();
        svc_cfg.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
        svc_cfg.max_stream_num = h->cfg.stream_num;
        ret = esp_audio_capture_service_create(&svc_cfg, &h->svc);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: audio capture service returned %s", esp_err_to_name(ret));
        h->node.svc = ESP_SERVICE_BASE(h->svc);
        if (cfg->ai_features != 0) {
            ESP_RETURN_ON_ERROR(setup_ai(h, cfg->ai_features), TAG, "Create failed: AI front end not set");
        }
        esp_audio_capture_service_setup_t setup = {
            .stream_num = h->cfg.stream_num,
            .fixed_src_sample_rate = src_rate,
        };
        for (uint8_t i = 0; i < h->cfg.stream_num; i++) {
            setup.streams[i].enabled = true;
            setup.streams[i].audio_info = audio;
            setup.streams[i].muxer.muxer_type = default_muxer_type(cfg->format);
            setup.streams[i].muxer.slice_duration = cfg->slice_ms;
        }
        ret = esp_audio_capture_service_apply_setup(h->svc, &setup);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: audio stream setup returned %s", esp_err_to_name(ret));
    }
    if (!cfg->link_output) {
        ret = esp_capture_service_enable_track(h->svc, CAPTURE_STREAM, ESP_MEDIA_TRACK_TYPE_AUDIO, false);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: disabling unlinked audio track returned %s",
                            esp_err_to_name(ret));
    }
    return ESP_OK;
}

static esp_err_t record_stop_internal(adf_lang_capture_handle_t handle, uint32_t expected_session, bool join_timer);

static void record_timer_task(void *arg)
{
    // Creation can preempt the caller before it has committed the recording state.
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    record_timer_arg_t *ta = (record_timer_arg_t *)arg;
    adf_lang_capture_handle_t h = ta->handle;
    uint32_t dur = ta->duration_ms;
    uint32_t session = ta->session;
    free(ta);

    int64_t duration_us = (int64_t)dur * 1000LL;
    while (true) {
        pthread_mutex_lock(&h->lock);
        if (h->timer_cancel || session != h->record_session || !recording_active(h)) {
            pthread_mutex_unlock(&h->lock);
            break;
        }
        bool paused = h->record_stream_paused;
        int64_t elapsed_us = paused ? h->record_paused_elapsed_us
                                    : (h->record_paused_elapsed_us + (esp_timer_get_time() - h->record_start_us));
        if (!paused && elapsed_us >= duration_us) {
            pthread_mutex_unlock(&h->lock);
            (void)record_stop_internal(h, session, false);
            break;
        }
        TickType_t ticks = portMAX_DELAY;
        if (!paused) {
            uint32_t remaining_ms = (uint32_t)((duration_us - elapsed_us + 999LL) / 1000LL);
            ticks = pdMS_TO_TICKS(remaining_ms);
            if (ticks == 0) {
                ticks = 1;
            }
        }
        pthread_mutex_unlock(&h->lock);
        (void)xSemaphoreTake(h->timer_stop_sem, ticks);
    }
    xSemaphoreGive(h->timer_done_sem);
    vTaskDelete(NULL);
}

static void join_record_timer(adf_lang_capture_handle_t handle)
{
    /* Call without op_lock. The timer may need it to finish an in-flight auto-stop. */
    pthread_mutex_lock(&handle->lock);
    if (!handle->timer_running) {
        pthread_mutex_unlock(&handle->lock);
        return;
    }
    handle->timer_cancel = true;
    pthread_mutex_unlock(&handle->lock);

    xSemaphoreGive(handle->timer_stop_sem);
    (void)xSemaphoreTake(handle->timer_done_sem, portMAX_DELAY);

    pthread_mutex_lock(&handle->lock);
    handle->timer_running = false;
    handle->timer_cancel = false;
    pthread_mutex_unlock(&handle->lock);
}

static esp_err_t record_stop_internal(adf_lang_capture_handle_t handle, uint32_t expected_session, bool join_timer)
{
    if (join_timer) {
        join_record_timer(handle);
    }

    pthread_mutex_lock(&handle->op_lock);
    pthread_mutex_lock(&handle->lock);
    if (!recording_active(handle) || (expected_session != 0 && expected_session != handle->record_session)) {
        pthread_mutex_unlock(&handle->lock);
        pthread_mutex_unlock(&handle->op_lock);
        return ESP_ERR_INVALID_STATE;
    }
    adf_lang_op_id_t op_id = handle->current_op;
    bool caller_owns_op = handle->op_owned_by_caller;
    bool paused = handle->record_stream_paused;
    bool keep_service = handle->record_keep_service;
    int64_t elapsed_us = paused ? handle->record_paused_elapsed_us
                                : (handle->record_paused_elapsed_us + (esp_timer_get_time() - handle->record_start_us));
    uint32_t duration_ms = elapsed_us > 0 ? (uint32_t)(elapsed_us / 1000LL) : 0;
    uint32_t gen = handle->node.gen;
    char path_copy[ADF_LANG_EVENT_TEXT_LEN];
    strncpy(path_copy, handle->record_path, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';
    handle->rec_state = ADF_LANG_RECORDER_STATE_FINALIZING;
    pthread_mutex_unlock(&handle->lock);

    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_CAPTURE, handle, gen, op_id,
                          ADF_LANG_CAPTURE_EVT_FINALIZING, 0, ESP_OK, 0, path_copy, false);

    esp_err_t ret = esp_capture_service_stop_record(handle->svc, CAPTURE_STREAM);
    if (paused) {
        esp_err_t resume_ret = esp_capture_service_enable_stream(handle->svc, CAPTURE_STREAM, true);
        if (ret == ESP_OK && resume_ret != ESP_OK) {
            ret = resume_ret;
        }
    }
    if (!keep_service) {
        esp_err_t stop_ret = capture_stop_service(handle);
        if (ret == ESP_OK) {
            ret = stop_ret;
        }
    }

    uint32_t final_size = 0;
    if (ret == ESP_OK) {
        /* A sliced recording writes past the record path: report the last slice, the
           same file adf_lang_capture_get_last_file_info() resolves. */
        resolve_last_slice_path(handle, path_copy, sizeof(path_copy));
        esp_capture_service_storage_file_info_t sinfo = {0};
        if (esp_capture_service_get_storage_file_info(handle->svc, CAPTURE_STREAM, path_copy, &sinfo) == ESP_OK) {
            final_size = (uint32_t)sinfo.size;
        } else {
            struct stat st;
            if (stat(path_copy, &st) == 0 && S_ISREG(st.st_mode)) {
                final_size = (uint32_t)st.st_size;
            }
        }
        const char *ext = record_path_ext(path_copy);
        uint32_t min_bytes = ext && strcasecmp(ext, ".wav") == 0 ? 45U : 1U;
        if (final_size < min_bytes) {
            ret = ESP_FAIL;
        }
    }

    pthread_mutex_lock(&handle->lock);
    handle->record_stream_paused = false;
    if ((handle->caller_disabled_streams & (1U << CAPTURE_STREAM)) == 0U) {
        handle->node.disabled_streams &= (uint8_t) ~(1U << CAPTURE_STREAM);
    }
    if (ret == ESP_OK) {
        handle->last_record_size = final_size;
        handle->rec_state = ADF_LANG_RECORDER_STATE_COMPLETED;
    } else {
        handle->rec_state = ADF_LANG_RECORDER_STATE_ERROR;
    }
    if (handle->current_op == op_id) {
        handle->current_op = ADF_LANG_OP_INVALID;
        handle->op_owned_by_caller = false;
    }
    pthread_mutex_unlock(&handle->lock);

    if (ret == ESP_OK) {
        (void)adf_lang_core_complete_op(op_id, ADF_LANG_OP_STATE_COMPLETED, ESP_OK, final_size, duration_ms,
                                        path_copy, ADF_LANG_EVENT_SRC_CAPTURE, handle, gen,
                                        ADF_LANG_CAPTURE_EVT_COMPLETED, 0, ESP_OK, final_size);
    } else {
        (void)adf_lang_core_complete_op(op_id, ADF_LANG_OP_STATE_FAILED, ret, 0, duration_ms, path_copy,
                                        ADF_LANG_EVENT_SRC_CAPTURE, handle, gen,
                                        ADF_LANG_CAPTURE_EVT_ERROR, 0, ret, 0);
    }
    if (!caller_owns_op && op_id != ADF_LANG_OP_INVALID) {
        (void)adf_lang_op_release(op_id);
    }
    pthread_mutex_unlock(&handle->op_lock);
    return ret;
}

static esp_err_t record_set_paused(adf_lang_capture_handle_t handle, bool paused)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    adf_lang_recorder_state_t expected = paused ? ADF_LANG_RECORDER_STATE_RECORDING : ADF_LANG_RECORDER_STATE_PAUSED;
    pthread_mutex_lock(&handle->op_lock);
    pthread_mutex_lock(&handle->lock);
    bool ready = handle->rec_state == expected;
    pthread_mutex_unlock(&handle->lock);

    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ready) {
        ret = esp_capture_service_enable_stream(handle->svc, CAPTURE_STREAM, !paused);
    }
    if (ret == ESP_OK) {
        pthread_mutex_lock(&handle->lock);
        handle->record_stream_paused = paused;
        if (paused) {
            handle->record_paused_elapsed_us += esp_timer_get_time() - handle->record_start_us;
            handle->rec_state = ADF_LANG_RECORDER_STATE_PAUSED;
            handle->node.disabled_streams |= (uint8_t)(1U << CAPTURE_STREAM);
        } else {
            handle->record_start_us = esp_timer_get_time();
            handle->rec_state = ADF_LANG_RECORDER_STATE_RECORDING;
            if ((handle->caller_disabled_streams & (1U << CAPTURE_STREAM)) == 0U) {
                handle->node.disabled_streams &= (uint8_t) ~(1U << CAPTURE_STREAM);
            }
        }
        pthread_mutex_unlock(&handle->lock);
        xSemaphoreGive(handle->timer_stop_sem);
    }
    pthread_mutex_unlock(&handle->op_lock);
    capture_release(handle);
    return ret;
}

static esp_err_t capture_read_frame(adf_lang_capture_handle_t handle, bool video, void *buf, size_t buf_size,
                                    size_t *out_bytes, uint32_t *out_pts_ms, uint32_t timeout_ms)
{
    if (out_bytes != NULL) {
        *out_bytes = 0;
    }
    if (out_pts_ms != NULL) {
        *out_pts_ms = 0;
    }
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    if (buf == NULL || buf_size == 0) {
        ret = ESP_ERR_INVALID_ARG;
    } else if (video ? handle->cfg.video == ADF_LANG_CAPTURE_VIDEO_NONE
                     : handle->cfg.format != ADF_LANG_CAPTURE_FMT_PCM) {
        ret = ESP_ERR_NOT_SUPPORTED;
    } else if ((!video && !handle->cfg.link_output) || !handle->started) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        esp_media_frame_t frame = {
            .type = video ? ESP_MEDIA_TRACK_TYPE_VIDEO : ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = (uint8_t *)buf,
            .size = buf_size,
        };
        ret = esp_capture_service_read_frame(handle->svc, CAPTURE_STREAM, &frame, timeout_ms);
        if (ret == ESP_OK) {
            if (!video) {
                update_pcm_level(handle, buf, frame.size);
            }
            if (out_bytes != NULL) {
                *out_bytes = frame.size;
            }
            if (out_pts_ms != NULL) {
                *out_pts_ms = (uint32_t)frame.pts;
            }
        }
    }
    capture_release(handle);
    return ret;
}

static esp_err_t capture_admit_ai(adf_lang_capture_handle_t handle)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (handle->cfg.ai_features == 0) {
        capture_release(handle);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!handle->started) {
        capture_release(handle);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(capture)

esp_err_t adf_lang_capture_measure_pcm16(const int16_t *samples, size_t count, uint16_t *peak, uint16_t *rms)
{
    if (!samples || !count || !peak || !rms) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t maximum = 0;
    uint64_t sum_sq = 0;
    for (size_t i = 0; i < count; i++) {
        int32_t v = samples[i];
        uint32_t mag = (uint32_t)(v < 0 ? -v : v);
        uint16_t a = (uint16_t)(mag > INT16_MAX ? INT16_MAX : mag);
        if (a > maximum) {
            maximum = a;
        }
        sum_sq += (uint64_t)a * (uint64_t)a;
    }
    uint32_t op = (uint32_t)(sum_sq / count);
    uint32_t res = 0;
    uint32_t one = 1uL << 30;
    while (one > op) {
        one >>= 2;
    }
    while (one != 0) {
        if (op >= res + one) {
            op -= res + one;
            res += one << 1;
        }
        res >>= 1;
        one >>= 2;
    }
    *rms = (uint16_t)res;
    *peak = maximum;
    return ESP_OK;
}

esp_err_t adf_lang_capture_create(const adf_lang_capture_cfg_t *cfg, adf_lang_capture_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    if (out == NULL) {
        ESP_LOGE(TAG, "Create failed: null output");
        return ESP_ERR_INVALID_ARG;
    }
    adf_lang_capture_cfg_t local = ADF_LANG_CAPTURE_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    uint8_t snum = (local.stream_num == 0) ? 1U : local.stream_num;
    if (local.sample_rate < 8000 || local.sample_rate > 48000 ||
        local.channels < 1 || local.channels > CAPTURE_MAX_CHANNEL ||
        !(local.mic_gain_db == -1.0f || (local.mic_gain_db >= 0.0f && local.mic_gain_db <= 60.0f)) ||
        local.bits != 16 || local.format > ADF_LANG_CAPTURE_FMT_G711U ||
        snum > ADF_LANG_CAPTURE_MAX_STREAMS ||
        (local.ai_features & ~CAPTURE_AI_ALL) != 0 ||
        local.video > ADF_LANG_CAPTURE_VIDEO_H264) {
        ESP_LOGE(TAG, "Create failed: invalid capture settings");
        return ESP_ERR_INVALID_ARG;
    }
    local.stream_num = snum;
#if !CONFIG_ADF_LANG_CAPTURE_VIDEO
    if (local.video != ADF_LANG_CAPTURE_VIDEO_NONE) {
        ESP_LOGE(TAG, "Create failed: video capture is disabled");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_ADF_LANG_CAPTURE_VIDEO */

    struct adf_lang_capture *h = calloc(1, sizeof(*h));
    if (h == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for handle");
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&h->started, false);
    int err = pthread_mutex_init(&h->lock, NULL);
    if (err != 0) {
        goto fail_sync;
    }
    err = pthread_cond_init(&h->idle_cond, NULL);
    if (err != 0) {
        goto fail_lock;
    }
    err = pthread_mutex_init(&h->op_lock, NULL);
    if (err != 0) {
        goto fail_cond;
    }
    h->node.src = ADF_LANG_EVENT_SRC_CAPTURE;
    h->node.gen = adf_lang_instance_next_gen();
    h->cfg = local;
    h->rec_state = ADF_LANG_RECORDER_STATE_IDLE;
    h->timer_stop_sem = xSemaphoreCreateBinary();
    h->timer_done_sem = xSemaphoreCreateBinary();
    if (h->timer_stop_sem == NULL || h->timer_done_sem == NULL) {
        ESP_LOGE(TAG, "Create failed: timer semaphore allocation failed");
        (void)adf_lang_capture_destroy(h);
        return ESP_ERR_NO_MEM;
    }

    uint32_t codec_mask = ADF_LANG_CODEC_AUDIO_ENC | ADF_LANG_CODEC_MUXER;
    if (local.video != ADF_LANG_CAPTURE_VIDEO_NONE) {
        codec_mask |= ADF_LANG_CODEC_VIDEO_ENC;
    }
    esp_err_t ret;
    ESP_GOTO_ON_ERROR(adf_lang_core_acquire(codec_mask), fail, TAG, "Register codecs");
    h->codec_mask = codec_mask;

    ESP_GOTO_ON_ERROR(adf_lang_board_acquire_lease("audio_adc", false, &h->adc_lease), fail, TAG, "Open ADC");
    if (local.open_sdcard) {
        ESP_GOTO_ON_ERROR(adf_lang_board_acquire_lease("fs_sdcard", false, &h->sd_lease), fail, TAG, "Open SD card");
    }
    if (local.video != ADF_LANG_CAPTURE_VIDEO_NONE) {
        ESP_GOTO_ON_ERROR(adf_lang_board_acquire_lease("camera", false, &h->cam_lease), fail, TAG, "Open camera");
    }

    uint32_t src_rate = adf_lang_core_codec_rate_acquire(local.sample_rate);
    h->rate = true;
    if (src_rate != local.sample_rate) {
        ESP_LOGW(TAG, "Create: ADC follows running player at %u Hz, stream resampled to %u Hz",
                 (unsigned)src_rate, (unsigned)local.sample_rate);
    }

    ESP_GOTO_ON_ERROR(create_service(h, &local, src_rate), fail, TAG, "Create service");

    *out = h;
    return ESP_OK;

fail:
    ADF_LANG_ROLLBACK_CREATE(capture, h);
    return ret;

fail_cond:
    pthread_cond_destroy(&h->idle_cond);
fail_lock:
    pthread_mutex_destroy(&h->lock);
fail_sync:
    ESP_LOGE(TAG, "Create failed: capture synchronization init returned %d", err);
    free(h);
    return (err == ENOMEM || err == EAGAIN) ? ESP_ERR_NO_MEM : ESP_FAIL;
}

esp_err_t adf_lang_capture_destroy(adf_lang_capture_handle_t handle)
{
    if (handle == NULL) {
        ESP_LOGE(TAG, "Destroy failed: null handle");
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->lock);
    if (handle->node.closing) {
        pthread_mutex_unlock(&handle->lock);
        ESP_LOGE(TAG, "Destroy failed: already closing");
        return ESP_ERR_INVALID_STATE;
    }
    handle->node.closing = true;
    while (handle->active_calls > 0) {
        pthread_cond_wait(&handle->idle_cond, &handle->lock);
    }
    pthread_mutex_unlock(&handle->lock);

    esp_err_t ret;
    ESP_GOTO_ON_ERROR(adf_lang_media_unlink_node(&handle->node), retry, TAG, "Destroy failed: unlink");
    (void)record_stop_internal(handle, 0, true);
    adf_lang_op_cancel_by_owner(handle, handle->node.gen, false);
    adf_lang_event_purge_handle(handle, handle->node.gen);

    if (handle->svc != NULL) {
        /* The service retains the AI callback context and device leases until destroy succeeds. */
        ESP_GOTO_ON_ERROR(esp_capture_service_destroy(handle->svc), retry, TAG, "Destroy failed: capture service");
        handle->svc = NULL;
        handle->node.svc = NULL;
    }
    adf_lang_board_lease_t *leases[] = {&handle->cam_lease, &handle->sd_lease, &handle->adc_lease};
    ESP_GOTO_ON_ERROR(adf_lang_board_release_leases(leases, sizeof(leases) / sizeof(leases[0])), retry, TAG,
                      "Release capture devices");
    if (handle->rate) {
        adf_lang_core_codec_rate_release();
    }
    if (handle->codec_mask != 0) {
        adf_lang_core_release(handle->codec_mask);
    }
    if (handle->timer_stop_sem != NULL) {
        vSemaphoreDelete(handle->timer_stop_sem);
    }
    if (handle->timer_done_sem != NULL) {
        vSemaphoreDelete(handle->timer_done_sem);
    }
    pthread_mutex_destroy(&handle->op_lock);
    pthread_cond_destroy(&handle->idle_cond);
    pthread_mutex_destroy(&handle->lock);
    free(handle);
    return ESP_OK;

retry:
    pthread_mutex_lock(&handle->lock);
    handle->node.closing = false;
    pthread_mutex_unlock(&handle->lock);
    return ret;
}

esp_err_t adf_lang_capture_destroy_abandoned(adf_lang_capture_handle_t handle)
{
    if (handle == NULL) {
        ESP_LOGE(TAG, "Abandoned capture cleanup failed: null handle");
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->lock);
    if (handle->active_calls > 0) {
        ESP_LOGW(TAG, "Destroy abandoned: clearing %u stuck active_calls", (unsigned)handle->active_calls);
        handle->active_calls = 0;
        pthread_cond_broadcast(&handle->idle_cond);
    }
    pthread_mutex_unlock(&handle->lock);
    return adf_lang_capture_destroy(handle);
}

esp_err_t adf_lang_capture_start(adf_lang_capture_handle_t handle)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    pthread_mutex_lock(&handle->op_lock);
    if (handle->started) {
        ret = ESP_ERR_INVALID_STATE;
        goto out;
    }
    if (!handle->cfg.link_output && !handle->record_armed && handle->cfg.ai_features == 0 &&
        handle->cfg.video == ADF_LANG_CAPTURE_VIDEO_NONE) {
        handle->started = true;
        goto out;
    }
    ret = capture_start_service(handle);
    if (ret == ESP_OK) {
        handle->started = true;
    }
out:
    pthread_mutex_unlock(&handle->op_lock);
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_stop(adf_lang_capture_handle_t handle)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    (void)record_stop_internal(handle, 0, true);

    pthread_mutex_lock(&handle->op_lock);
    esp_err_t ret = capture_stop_service(handle);
    pthread_mutex_unlock(&handle->op_lock);
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_stop_active(adf_lang_capture_handle_t handle, bool *was_recording)
{
    adf_lang_recorder_state_t state = ADF_LANG_RECORDER_STATE_IDLE;
    (void)adf_lang_capture_get_state(handle, &state);
    bool recording = state == ADF_LANG_RECORDER_STATE_RECORDING || state == ADF_LANG_RECORDER_STATE_PAUSED;
    if (was_recording != NULL) {
        *was_recording = recording;
    }
    if (!recording) {
        return adf_lang_capture_stop(handle);
    }
    esp_err_t ret = adf_lang_capture_record_stop(handle);
    if (ret == ESP_ERR_INVALID_STATE) {
        /* The recording timer can finish between the state check and the stop. */
        (void)adf_lang_capture_get_state(handle, &state);
        if (state == ADF_LANG_RECORDER_STATE_FINALIZING || state == ADF_LANG_RECORDER_STATE_COMPLETED) {
            return ESP_OK;
        }
    }
    return ret;
}

esp_err_t adf_lang_capture_record_start_op(adf_lang_capture_handle_t handle,
                                           const char *path,
                                           uint32_t duration_ms,
                                           adf_lang_op_id_t *out_op)
{
    if (out_op != NULL) {
        *out_op = ADF_LANG_OP_INVALID;
    }
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (path == NULL || path[0] == '\0') {
        capture_release(handle);
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(path) >= sizeof(handle->record_path)) {
        capture_release(handle);
        ESP_LOGE(TAG, "Record start failed: path exceeds fixed event storage");
        return ESP_ERR_INVALID_SIZE;
    }
    const char *ext = record_path_ext(path);
    adf_lang_capture_fmt_t fmt = handle->cfg.format;
    bool ext_ok = false;
    if (ext != NULL) {
        if (strcasecmp(ext, ".wav") == 0) {
            ext_ok = fmt == ADF_LANG_CAPTURE_FMT_PCM || fmt == ADF_LANG_CAPTURE_FMT_G711A ||
                     fmt == ADF_LANG_CAPTURE_FMT_G711U;
        } else if (strcasecmp(ext, ".ogg") == 0) {
            ext_ok = fmt == ADF_LANG_CAPTURE_FMT_OPUS;
        } else if (strcasecmp(ext, ".m4a") == 0) {
            ext_ok = fmt == ADF_LANG_CAPTURE_FMT_AAC;
        } else if (strcasecmp(ext, ".mp4") == 0 || strcasecmp(ext, ".ts") == 0) {
            ext_ok = fmt == ADF_LANG_CAPTURE_FMT_AAC || fmt == ADF_LANG_CAPTURE_FMT_PCM;
        }
    }
    if (!ext_ok) {
        capture_release(handle);
        return ESP_ERR_NOT_SUPPORTED;
    }

    join_record_timer(handle);
    pthread_mutex_lock(&handle->op_lock);

    if (recording_active(handle)) {
        pthread_mutex_unlock(&handle->op_lock);
        capture_release(handle);
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t auto_dur = duration_ms > 0 ? duration_ms : handle->cfg.max_duration_ms;
    TaskHandle_t timer_task = NULL;
    record_timer_arg_t *timer_arg = NULL;
    if (auto_dur > 0) {
        timer_arg = malloc(sizeof(*timer_arg));
        if (timer_arg == NULL) {
            pthread_mutex_unlock(&handle->op_lock);
            capture_release(handle);
            return ESP_ERR_NO_MEM;
        }
    }

    adf_lang_op_id_t op_id = ADF_LANG_OP_INVALID;
    esp_err_t ret = adf_lang_op_start(ADF_LANG_EVENT_SRC_CAPTURE, handle, handle->node.gen, path, &op_id);
    if (ret != ESP_OK) {
        free(timer_arg);
        pthread_mutex_unlock(&handle->op_lock);
        capture_release(handle);
        return ret;
    }

    bool service_was_running = handle->service_running;
    bool record_started = false;

    if (service_was_running && !handle->record_armed) {
        ESP_GOTO_ON_ERROR(capture_stop_service(handle), fail, TAG, "Stop capture");
    }

    ESP_GOTO_ON_ERROR(esp_capture_service_set_storage_url(handle->svc, CAPTURE_STREAM, path),
                      fail, TAG, "Set recording path");
    handle->record_armed = true;

    ESP_GOTO_ON_ERROR(esp_capture_service_start_record(handle->svc, CAPTURE_STREAM), fail, TAG, "Start recording");
    record_started = true;

    if (!handle->service_running) {
        ESP_GOTO_ON_ERROR(capture_start_service(handle), fail, TAG, "Start capture");
    }

    pthread_mutex_lock(&handle->lock);
    handle->record_session++;
    if (handle->record_session == 0) {
        handle->record_session++;
    }
    if (timer_arg != NULL) {
        (void)xSemaphoreTake(handle->timer_stop_sem, 0);
        (void)xSemaphoreTake(handle->timer_done_sem, 0);
        timer_arg->handle = handle;
        timer_arg->duration_ms = auto_dur;
        timer_arg->session = handle->record_session;
        if (xTaskCreate(record_timer_task, "adf_rec_tmr", CAPTURE_TIMER_STACK, timer_arg,
                        CAPTURE_TIMER_PRIO, &timer_task) != pdPASS) {
            pthread_mutex_unlock(&handle->lock);
            ret = ESP_ERR_NO_MEM;
            goto fail;
        }
        handle->timer_running = true;
        handle->timer_cancel = false;
    }
    strncpy(handle->record_path, path, sizeof(handle->record_path) - 1);
    handle->record_path[sizeof(handle->record_path) - 1] = '\0';
    handle->last_record_size = 0;
    handle->current_op = op_id;
    handle->op_owned_by_caller = (out_op != NULL);
    handle->record_stream_paused = false;
    handle->rec_state = ADF_LANG_RECORDER_STATE_RECORDING;
    handle->record_start_us = esp_timer_get_time();
    handle->record_paused_elapsed_us = 0;
    bool has_video = handle->cfg.video != ADF_LANG_CAPTURE_VIDEO_NONE;
    bool has_output = handle->cfg.link_output || handle->cfg.ai_features != 0;
    handle->record_keep_service = service_was_running || has_output || has_video;
    handle->started = true;
    uint32_t gen = handle->node.gen;
    if (out_op != NULL) {
        *out_op = op_id;
    }
    pthread_mutex_unlock(&handle->lock);

    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_CAPTURE, handle, gen, op_id,
                          ADF_LANG_CAPTURE_EVT_STARTED, 0, ESP_OK, 0, path, false);
    pthread_mutex_unlock(&handle->op_lock);
    if (timer_task != NULL) {
        xTaskNotifyGive(timer_task);
    }
    capture_release(handle);
    return ESP_OK;

fail:
    free(timer_arg);
    if (record_started) {
        (void)esp_capture_service_stop_record(handle->svc, CAPTURE_STREAM);
    }
    if (handle->service_running && !service_was_running) {
        (void)capture_stop_service(handle);
    } else if (service_was_running && !handle->service_running) {
        (void)capture_start_service(handle);
    }
    // A file-only start can remain deferred only until storage is armed.
    if (service_was_running || handle->record_armed) {
        handle->started = handle->service_running;
    }
    pthread_mutex_lock(&handle->lock);
    handle->rec_state = ADF_LANG_RECORDER_STATE_ERROR;
    pthread_mutex_unlock(&handle->lock);
    (void)adf_lang_core_complete_op(op_id, ADF_LANG_OP_STATE_FAILED, ret, 0, 0, path,
                                    ADF_LANG_EVENT_SRC_CAPTURE, handle, handle->node.gen,
                                    ADF_LANG_CAPTURE_EVT_ERROR, 0, ret, 0);
    (void)adf_lang_op_release(op_id);
    pthread_mutex_unlock(&handle->op_lock);
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_record_start(adf_lang_capture_handle_t handle, const char *path)
{
    return adf_lang_capture_record_start_op(handle, path, 0, NULL);
}

esp_err_t adf_lang_capture_record_pause(adf_lang_capture_handle_t handle)
{
    return record_set_paused(handle, true);
}

esp_err_t adf_lang_capture_record_resume(adf_lang_capture_handle_t handle)
{
    return record_set_paused(handle, false);
}

esp_err_t adf_lang_capture_record_stop(adf_lang_capture_handle_t handle)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = record_stop_internal(handle, 0, true);
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_get_record_size(adf_lang_capture_handle_t handle, uint32_t *out_size)
{
    if (out_size == NULL || !capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->lock);
    if (!recording_active(handle) && handle->last_record_size > 0) {
        *out_size = handle->last_record_size;
        pthread_mutex_unlock(&handle->lock);
        capture_release(handle);
        return ESP_OK;
    }
    char path_copy[ADF_LANG_EVENT_TEXT_LEN];
    strncpy(path_copy, handle->record_path, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';
    pthread_mutex_unlock(&handle->lock);

    resolve_last_slice_path(handle, path_copy, sizeof(path_copy));
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    if (path_copy[0] != '\0') {
        struct stat st;
        if (stat(path_copy, &st) == 0 && S_ISREG(st.st_mode)) {
            *out_size = (uint32_t)st.st_size;
            ret = ESP_OK;
        }
    }
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_get_last_file_info(adf_lang_capture_handle_t handle,
                                              adf_lang_capture_file_info_t *out_info)
{
    if (out_info == NULL || !capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));
    pthread_mutex_lock(&handle->lock);
    bool recording = recording_active(handle);
    snprintf(out_info->path, sizeof(out_info->path), "%.*s", (int)sizeof(out_info->path) - 1, handle->record_path);
    out_info->size = handle->last_record_size;
    pthread_mutex_unlock(&handle->lock);

    if (!recording) {
        resolve_last_slice_path(handle, out_info->path, sizeof(out_info->path));
    }
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    if (out_info->path[0] != '\0') {
        esp_capture_service_storage_file_info_t sinfo = {0};
        if (esp_capture_service_get_storage_file_info(handle->svc, CAPTURE_STREAM, out_info->path, &sinfo) == ESP_OK) {
            out_info->size = (uint32_t)sinfo.size;
            out_info->mtime = sinfo.mtime;
            ret = ESP_OK;
        } else {
            struct stat st;
            if (stat(out_info->path, &st) == 0 && S_ISREG(st.st_mode)) {
                out_info->size = (uint32_t)st.st_size;
                out_info->mtime = (int64_t)st.st_mtime;
                ret = ESP_OK;
            } else if (out_info->size > 0) {
                ret = ESP_OK;
            }
        }
    }
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_get_state(adf_lang_capture_handle_t handle, adf_lang_recorder_state_t *out_state)
{
    if (out_state == NULL || !capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->lock);
    *out_state = handle->rec_state;
    pthread_mutex_unlock(&handle->lock);
    capture_release(handle);
    return ESP_OK;
}

esp_err_t adf_lang_capture_set_gain(adf_lang_capture_handle_t handle, float gain_db)
{
    if (!(gain_db >= 0.0f && gain_db <= 60.0f) || !capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->op_lock);
    handle->cfg.mic_gain_db = gain_db;
    esp_err_t ret = handle->service_running ? capture_apply_mic_gain(gain_db) : ESP_OK;
    pthread_mutex_unlock(&handle->op_lock);
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_get_level(adf_lang_capture_handle_t handle, adf_lang_capture_pcm_level_t *out_level)
{
    if (out_level == NULL || !capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->lock);
    *out_level = handle->level;
    pthread_mutex_unlock(&handle->lock);
    capture_release(handle);
    return ESP_OK;
}

esp_err_t adf_lang_capture_enable_stream(adf_lang_capture_handle_t handle, uint16_t stream, bool enable)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stream >= handle->cfg.stream_num) {
        capture_release(handle);
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&handle->op_lock);
    esp_err_t ret = ESP_OK;
    if (stream == CAPTURE_STREAM && handle->record_stream_paused) {
        pthread_mutex_lock(&handle->lock);
        if (enable) {
            handle->caller_disabled_streams &= (uint8_t) ~(1U << stream);
        } else {
            handle->caller_disabled_streams |= (uint8_t)(1U << stream);
        }
        handle->node.disabled_streams |= (uint8_t)(1U << stream);
        pthread_mutex_unlock(&handle->lock);
    } else {
        ret = esp_capture_service_enable_stream(handle->svc, stream, enable);
        if (ret == ESP_OK && stream < 8U) {
            pthread_mutex_lock(&handle->lock);
            if (enable) {
                handle->caller_disabled_streams &= (uint8_t) ~(1U << stream);
                handle->node.disabled_streams &= (uint8_t) ~(1U << stream);
            } else {
                handle->caller_disabled_streams |= (uint8_t)(1U << stream);
                handle->node.disabled_streams |= (uint8_t)(1U << stream);
            }
            pthread_mutex_unlock(&handle->lock);
        }
    }
    pthread_mutex_unlock(&handle->op_lock);
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_one_shot(adf_lang_capture_handle_t handle, uint16_t stream)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    if (stream >= handle->cfg.stream_num) {
        ret = ESP_ERR_INVALID_ARG;
    } else if (!handle->started) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        ret = esp_capture_service_one_shot(handle->svc, stream);
    }
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_read_pcm(adf_lang_capture_handle_t handle, void *buf, size_t buf_size,
                                    size_t *out_bytes, uint32_t timeout_ms)
{
    return capture_read_frame(handle, false, buf, buf_size, out_bytes, NULL, timeout_ms);
}

esp_err_t adf_lang_capture_read_video(adf_lang_capture_handle_t handle, void *buf, size_t buf_size,
                                      size_t *out_bytes, uint32_t *out_pts_ms, uint32_t timeout_ms)
{
    return capture_read_frame(handle, true, buf, buf_size, out_bytes, out_pts_ms, timeout_ms);
}

esp_err_t adf_lang_capture_get_camera_format(adf_lang_capture_handle_t handle, uint16_t *out_width,
                                             uint16_t *out_height, uint8_t *out_fps)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_ERR_NOT_SUPPORTED;
    if (handle->cfg.video != ADF_LANG_CAPTURE_VIDEO_NONE) {
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
        esp_capture_video_info_t fmt = {0};
        ret = esp_video_capture_service_get_default_format(handle->svc, &fmt);
        if (ret == ESP_OK) {
            if (out_width != NULL) {
                *out_width = fmt.width;
            }
            if (out_height != NULL) {
                *out_height = fmt.height;
            }
            if (out_fps != NULL) {
                *out_fps = fmt.fps;
            }
        }
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
    }
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_set_overlay_redraw(adf_lang_capture_handle_t handle, bool enable)
{
    if (!capture_admit(handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_ERR_NOT_SUPPORTED;
    if (handle->cfg.video != ADF_LANG_CAPTURE_VIDEO_NONE && handle->cfg.overlay_enable) {
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
        ret = esp_video_capture_service_overlay_enable_redraw(handle->svc, enable);
#else
        (void)enable;
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
    }
    capture_release(handle);
    return ret;
}

esp_err_t adf_lang_capture_trigger_wakeup(adf_lang_capture_handle_t handle)
{
    esp_err_t ret = capture_admit_ai(handle);
    if (ret == ESP_OK) {
        ret = esp_capture_service_ai_audio_src_trigger_wakeup(handle->svc);
        capture_release(handle);
    }
    return ret;
}

esp_err_t adf_lang_capture_trigger_sleep(adf_lang_capture_handle_t handle)
{
    esp_err_t ret = capture_admit_ai(handle);
    if (ret == ESP_OK) {
        ret = esp_capture_service_ai_audio_src_trigger_sleep(handle->svc);
        capture_release(handle);
    }
    return ret;
}

esp_err_t adf_lang_capture_keep_awake(adf_lang_capture_handle_t handle, bool enable)
{
    esp_err_t ret = capture_admit_ai(handle);
    if (ret == ESP_OK) {
        ret = esp_capture_service_ai_audio_src_keep_awake(handle->svc, enable);
        capture_release(handle);
    }
    return ret;
}

adf_lang_op_id_t adf_lang_capture_get_current_op(adf_lang_capture_handle_t handle)
{
    if (!capture_admit(handle)) {
        return ADF_LANG_OP_INVALID;
    }
    pthread_mutex_lock(&handle->lock);
    adf_lang_op_id_t op = handle->current_op;
    pthread_mutex_unlock(&handle->lock);
    capture_release(handle);
    return op;
}

uint32_t adf_lang_capture_get_instance_gen(adf_lang_capture_handle_t handle)
{
    if (!capture_admit(handle)) {
        return 0U;
    }
    uint32_t gen = handle->node.gen;
    capture_release(handle);
    return gen;
}

adf_lang_node_handle_t adf_lang_capture_node(adf_lang_capture_handle_t handle)
{
    return (handle != NULL && !handle->node.closing && handle->svc != NULL) ? &handle->node : NULL;
}

void *adf_lang_capture_native(adf_lang_capture_handle_t handle)
{
    return (handle != NULL && !handle->node.closing) ? handle->svc : NULL;
}
