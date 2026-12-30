/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_audio_capture_ai_src.h"
#include "esp_lite_audio_service.h"
#include "esp_llm_tongyi.h"
#include "esp_llm_xiaozhi.h"
#include "esp_xiaozhi_info.h"
#include "esp_llm_coze.h"
#include "esp_mcp_tool.h"
#include "esp_service_manager.h"
#if CONFIG_ESP_LLM_SERVICE_MCP_ENABLE
#include "esp_llm_service_mcp.h"
#endif  /* CONFIG_ESP_LLM_SERVICE_MCP_ENABLE */
#include "esp_media_service.h"
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
#include "esp_board_manager.h"
#include "esp_video_capture_service_setup.h"
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */

#include "adf_lang_agent.h"
#include "adf_lang_board.h"
#include "adf_lang_capture.h"
#include "adf_lang_core.h"
#include "adf_lang_player.h"

#define LITE_CODECS  (ADF_LANG_CODEC_AUDIO_ENC | ADF_LANG_CODEC_AUDIO_DEC | ADF_LANG_EXTRACTORS)

/**
 * @brief  Xiaozhi half-duplex turn, shared by the adapter, DAC and application
 */
enum {
    TURN_PAUSED,
    TURN_LISTENING,
    TURN_SPEAKING,
    TURN_PLAYED,
};

/**
 * @brief  Active duplex session and resources held until teardown
 */
struct adf_lang_agent {
    esp_mcp_t                   *mcp;               /*!< Opt-in Xiaozhi tool engine */
    esp_service_manager_t       *tools;             /*!< Local MCP registry */
    esp_lite_audio_service_t    *lite;              /*!< Optional duplex endpoint */
    esp_service_t               *source;            /*!< Borrowed microphone service */
    esp_service_t               *sink;              /*!< Borrowed playback service */
    esp_media_stream_id_t        sink_id;           /*!< Playback stream */
    uint32_t                     gen;               /*!< Callback generation */
    adf_lang_agent_backend_t     backend;           /*!< Selected backend */
    bool                         subtitles;         /*!< Deliver text to the application */
    adf_lang_board_lease_t       adc;               /*!< Lite Audio microphone lease */
    adf_lang_board_lease_t       dac;               /*!< Lite Audio speaker lease */
    bool                         codecs;            /*!< Lite codec registration held */
    bool                         audio_started;     /*!< Playback or duplex audio started */
    bool                         rollback_pending;  /*!< Retry incomplete startup cleanup on destroy */
    esp_llm_service_t           *llm;               /*!< Language model service */
    adf_lang_capture_handle_t    capture;           /*!< Microphone capture handle */
    adf_lang_player_handle_t     player;            /*!< Playback handle for responses */
    adf_event_sub_token_t        subscription;      /*!< Event hub subscription token */
    adf_event_sub_token_t        playback;          /*!< Lite Audio playback subscription */
    atomic_int                   turn;              /*!< Only the application may restart listening */
    adf_lang_cleanup_entry_t     cleanup;           /*!< Deferred rollback entry */
    atomic_int                   state;             /*!< Session state shared with the event handler */
    bool                         vision;            /*!< Whether image input is enabled */
    adf_lang_media_connection_t  uplink;            /*!< Microphone linked to the session */
    adf_lang_media_connection_t  downlink;          /*!< Session linked to playback */
    bool                         started;           /*!< Service has started */
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
    adf_lang_board_lease_t  camera;       /*!< Camera device lease */
    esp_capture_service_t  *jpeg;         /*!< Capture service producing JPEG frames */
    bool                    video_codec;  /*!< Video codec registration held */
#endif                                    /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
};

static const char *TAG = "ADF_AGENT";

static adf_lang_agent_handle_t *active_agent(void)
{
    static adf_lang_agent_handle_t instance;
    return &instance;
}

static void playback_finished(adf_lang_agent_handle_t h)
{
    int expected = TURN_SPEAKING;
    if (atomic_compare_exchange_strong(&h->turn, &expected, TURN_PLAYED)) {
        adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_AGENT, h, h->gen, ADF_LANG_OP_INVALID,
                              ADF_LANG_AGENT_EVT_FINISHED, -1, ESP_OK, 0, NULL, false);
    }
}

static void playback_event(const adf_event_t *ev, void *ctx)
{
    if (ev->event_id == ESP_LITE_AUDIO_EVENT_STREAM_FINISHED) {
        playback_finished(ctx);
    }
}

static void agent_event(const adf_event_t *ev, void *ctx)
{
    adf_lang_agent_handle_t h = ctx;
    const esp_llm_event_t *event = ev->payload;
    if (!event || ev->payload_len < sizeof(*event)) {
        return;
    }
    int value = 0;
    int id = ev->event_id;
    char text[ADF_LANG_EVENT_TEXT_LEN] = {0};
    switch (id) {
        case ESP_LLM_EVENT_BACKEND_RAW:
            if (h->backend != ADF_LANG_AGENT_XIAOZHI || !event->backend_event_name) {
                return;
            }
            if (!strcmp(event->backend_event_name, "TTS_START")) {
                int expected = TURN_LISTENING;
                if (!atomic_compare_exchange_strong(&h->turn, &expected, TURN_SPEAKING)) {
                    return;
                }
                esp_llm_service_enable_uplink_track(h->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false);
                id = ADF_LANG_AGENT_EVT_SPEAKING;
                break;
            }
            if (strcmp(event->backend_event_name, "AUDIO_CHANNEL_CLOSED") != 0) {
                return;
            }
            atomic_store(&h->turn, TURN_PAUSED);
            id = ESP_LLM_EVENT_CONNECTED;
            atomic_store(&h->state, ADF_LANG_AGENT_CONNECTED);
            break;
        case ESP_LLM_EVENT_CONNECTED:
            if (h->backend == ADF_LANG_AGENT_XIAOZHI) {
                atomic_store(&h->state, ADF_LANG_AGENT_CONNECTED);
            }
            break;
        case ESP_LLM_EVENT_MEDIA_READY:
            if (h->backend == ADF_LANG_AGENT_XIAOZHI) {
                atomic_store(&h->turn, TURN_LISTENING);
                esp_llm_service_enable_uplink_track(h->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, true);
            }
            atomic_store(&h->state, ADF_LANG_AGENT_READY);
            break;
        case ESP_LLM_EVENT_DISCONNECTED:
            atomic_store(&h->turn, TURN_PAUSED);
            atomic_store(&h->state, ADF_LANG_AGENT_DISCONNECTED);
            break;
        case ESP_LLM_EVENT_ERROR:
            atomic_store(&h->turn, TURN_PAUSED);
            atomic_store(&h->state, ADF_LANG_AGENT_ERROR);
            break;
        case ESP_LLM_EVENT_WAKEUP:
        case ESP_LLM_EVENT_VAD:
            if (event->payload && event->payload_len >= sizeof(value)) {
                memcpy(&value, event->payload, sizeof(value));
            }
            break;
        case ESP_LLM_EVENT_TEXT: {
            if (!h->subtitles || !event->payload || event->payload_type != ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT) {
                return;
            }
            const char *bytes = event->payload;
            size_t left = event->payload_len;
            while (left > 0) {
                size_t n = left < sizeof(text) ? left : sizeof(text) - 1;
                while (n && n < left && (bytes[n] & 0xc0) == 0x80) {
                    --n;
                }
                if (!n) {
                    return;
                }
                memcpy(text, bytes, n);
                text[n] = 0;
                left -= n;
                bytes += n;
                adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_AGENT, h, h->gen, ADF_LANG_OP_INVALID, id,
                                      event->role, ESP_OK, !left && event->last_payload, text, false);
            }
            return;
        }
        case ESP_LLM_EVENT_FINISHED:
            break;
        default:
            return;
    }
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_AGENT, h, h->gen, ADF_LANG_OP_INVALID, id, -1,
                          id == ESP_LLM_EVENT_ERROR ? ESP_FAIL : ESP_OK, value, NULL, false);
}

static esp_err_t prepare_audio(adf_lang_agent_handle_t h, const adf_lang_agent_cfg_t *options)
{
    static const uint32_t rates[] = {
        [ADF_LANG_AGENT_TONGYI] = CONFIG_ESP_LLM_TONGYI_SAMPLE_RATE,
        [ADF_LANG_AGENT_XIAOZHI] = ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE,
        [ADF_LANG_AGENT_COZE] = ESP_LLM_COZE_DEFAULT_SAMPLE_RATE,
    };
    uint32_t rate = rates[h->backend];
    adf_lang_agent_audio_cfg_t audio = options->audio ? *options->audio
                                                      : adf_lang_agent_audio_defaults(h->backend, options->lite);
    if (options->lite) {
        ESP_RETURN_ON_ERROR(adf_lang_core_acquire(LITE_CODECS), TAG, "Register codecs");
        h->codecs = true;
        uint32_t negotiated = adf_lang_core_codec_rate_acquire(rate);
        if (negotiated != rate) {
            return ESP_ERR_INVALID_STATE;
        }
        ESP_RETURN_ON_ERROR(adf_lang_board_acquire_lease("audio_adc", true, &h->adc), TAG, "Acquire microphone");
        ESP_RETURN_ON_ERROR(adf_lang_board_acquire_lease("audio_dac", true, &h->dac), TAG, "Acquire speaker");
        esp_lite_audio_service_cfg_t cfg = ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT();
        cfg.audio_info.sample_rate = rate;
        cfg.record.audio_info.codec = ESP_AUDIO_TYPE_OPUS;
        cfg.record.audio_info.bitrate = CONFIG_ESP_LLM_TONGYI_CAPTURE_UPLINK_BITRATE;
        cfg.record.mic_gain_db = audio.mic_gain_db;
        cfg.playback.volume = audio.volume;
        if (h->backend == ADF_LANG_AGENT_XIAOZHI) {
            cfg.record.frame_ms = ESP_LLM_XIAOZHI_UPLINK_FRAME_SIZE_MS;
        }
#if CONFIG_SPIRAM_BOOT_INIT && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
        // Reserve internal RAM for TLS when the duplex codec and network run together.
        cfg.codec_task.is_ext = true;
#endif  /* CONFIG_SPIRAM_BOOT_INIT && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM */
        ESP_RETURN_ON_ERROR(esp_lite_audio_service_create(&cfg, &h->lite), TAG, "Prepare duplex audio");
        h->source = ESP_SERVICE_BASE(h->lite);
        h->sink = h->source;
        h->sink_id = ESP_LITE_AUDIO_STREAM_PLAYBACK;
        return ESP_OK;
    }
    adf_lang_capture_cfg_t mic = ADF_LANG_CAPTURE_CFG_DEFAULT();
    mic.open_sdcard = false;
    mic.link_output = true;
    mic.format = ADF_LANG_CAPTURE_FMT_OPUS;
    mic.sample_rate = rate;
    mic.mic_gain_db = audio.mic_gain_db;
    mic.bitrate = CONFIG_ESP_LLM_TONGYI_CAPTURE_UPLINK_BITRATE;
    ESP_RETURN_ON_ERROR(adf_lang_capture_create(&mic, &h->capture), TAG, "Prepare microphone");
    adf_lang_player_cfg_t speaker = ADF_LANG_PLAYER_CFG_DEFAULT();
    speaker.open_sdcard = false;
    speaker.out_sample_rate = rate;
    speaker.volume = audio.volume;
    ESP_RETURN_ON_ERROR(adf_lang_player_create(&speaker, &h->player), TAG, "Prepare speaker");
    if (h->backend == ADF_LANG_AGENT_XIAOZHI) {
        // Match Lite playback: control volume at the DAC, keeping the voice stream at 0 dB.
        ESP_RETURN_ON_ERROR(adf_lang_player_set_volume(h->player, 0, 100), TAG, "Set voice stream gain");
    }
    h->source = adf_lang_capture_native(h->capture);
    h->sink = adf_lang_player_native(h->player);
    return ESP_OK;
}

static esp_err_t set_volume(const esp_mcp_property_list_t *properties, const esp_mcp_request_context_t *request,
                            esp_mcp_tool_result_t *result, void *ctx)
{
    adf_lang_agent_handle_t h = ctx;
    int volume = esp_mcp_property_list_get_property_int(properties, "volume");
    if (volume < 0 || volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = h->lite ? esp_lite_audio_service_set_volume(h->lite, volume)
                            : adf_lang_player_set_output_volume(h->player, volume);
    if (ret != ESP_OK) {
        return ret;
    }
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_AGENT, h, h->gen, ADF_LANG_OP_INVALID,
                          ADF_LANG_AGENT_EVT_VOLUME, -1, ESP_OK, volume, NULL, false);
    char reply[32];
    snprintf(reply, sizeof(reply), "Volume set to %d", volume);
    return esp_mcp_tool_result_add_text(result, reply);
}

static esp_err_t create_volume_tool(adf_lang_agent_handle_t h)
{
    ESP_RETURN_ON_ERROR(esp_mcp_create(&h->mcp), TAG, "Create Xiaozhi MCP");
    esp_mcp_tool_t *tool = esp_mcp_tool_create_with_context(
        "self.audio_speaker.set_volume", "Set speaker volume to the exact requested integer (0-100)", set_volume, h);
    if (!tool) {
        return ESP_ERR_NO_MEM;
    }
    esp_mcp_property_t *volume = esp_mcp_property_create_with_range("volume", 0, 100);
    esp_err_t ret = volume ? esp_mcp_tool_add_property(tool, volume) : ESP_ERR_NO_MEM;
    if (ret == ESP_OK) {
        ret = esp_mcp_add_tool(h->mcp, tool);
    } else if (volume) {
        esp_mcp_property_destroy(volume);
    }
    if (ret != ESP_OK) {
        esp_mcp_tool_destroy(tool);
    }
    return ret;
}

static esp_err_t create_backend(adf_lang_agent_handle_t h, const adf_lang_agent_cfg_t *options)
{
    uint32_t features = options->vad ? ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD : 0;
    if (options->wakeword) {
        features |= ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN;
    }
    esp_llm_audio_ai_cfg_t ai = {
        .capture = h->lite ? NULL : (esp_capture_service_t *)h->source,
        .feature_mask = features,
    };
    if (h->backend == ADF_LANG_AGENT_XIAOZHI) {
        esp_llm_xiaozhi_cfg_t cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
        if (options->volume_tool) {
            ESP_RETURN_ON_ERROR(create_volume_tool(h), TAG, "Register volume tool");
            cfg.mcp_engine = h->mcp;
        }
        cfg.service.audio_ai_cfg = ai;
        cfg.service.audio_downlink_cache_size = options->downlink_cache_size;
        return esp_llm_xiaozhi_create(&cfg, &h->llm);
    }
    if (h->backend == ADF_LANG_AGENT_COZE) {
        esp_llm_coze_cfg_t cfg = ESP_LLM_COZE_CFG_DEFAULT();
        cfg.access_token = options->key;
        cfg.bot_id = options->app;
        cfg.enable_subtitle = options->subtitles;
        cfg.service.audio_ai_cfg = ai;
        cfg.service.audio_downlink_cache_size = options->downlink_cache_size;
        return esp_llm_coze_create(&cfg, &h->llm);
    }
    esp_llm_tongyi_cfg_t cfg = ESP_LLM_TONGYI_CFG_DEFAULT();
    cfg.api_key = options->key;
    cfg.workspace_id = options->workspace;
    cfg.app_id = options->app;
    cfg.service.audio_ai_cfg = ai;
    cfg.service.audio_downlink_cache_size = options->downlink_cache_size;
    if (h->vision) {
        cfg.upstream.type = ESP_TONGYI_UPSTREAM_TYPE_AUDIO_VIDEO;
    }
    return esp_llm_tongyi_create(&cfg, &h->llm);
}

static esp_err_t prepare(adf_lang_agent_handle_t h, const adf_lang_agent_cfg_t *cfg)
{
    ESP_RETURN_ON_ERROR(prepare_audio(h, cfg), TAG, "Prepare audio");
    ESP_RETURN_ON_ERROR(create_backend(h, cfg), TAG, "Prepare session");
    if (cfg->wakeword) {
        ESP_RETURN_ON_ERROR(esp_llm_service_set_wakeup_cancel_response(h->llm, true), TAG, "Wake interrupt");
    }
    esp_service_t *svc = ESP_SERVICE_BASE(h->llm);
    ESP_RETURN_ON_ERROR(adf_lang_core_subscribe_ex(svc, agent_event, h, &h->subscription), TAG, "Subscribe");
    if (h->lite && h->backend == ADF_LANG_AGENT_XIAOZHI) {
        ESP_RETURN_ON_ERROR(adf_lang_core_subscribe_ex(h->sink, playback_event, h, &h->playback),
                            TAG, "Watch playback");
    }
    ESP_RETURN_ON_ERROR(adf_lang_media_connect(&h->uplink, h->source, 0, svc, ESP_LLM_MEDIA_STREAM_AUDIO_UP),
                        TAG, "Link microphone");
    return adf_lang_media_connect(&h->downlink, svc, ESP_LLM_MEDIA_STREAM_AUDIO_DN, h->sink, h->sink_id);
}

#if CONFIG_ADF_LANG_CAPTURE_VIDEO
static esp_err_t close_camera(adf_lang_agent_handle_t h)
{
    if (h->jpeg) {
        ESP_RETURN_ON_ERROR(esp_capture_service_destroy(h->jpeg), TAG, "Close JPEG capture");
        h->jpeg = NULL;
    }
    ESP_RETURN_ON_ERROR(adf_lang_board_release_lease(&h->camera), TAG, "Release camera");
    if (h->video_codec) {
        adf_lang_core_release(ADF_LANG_CODEC_VIDEO_ENC);
        h->video_codec = false;
    }
    return ESP_OK;
}

static esp_err_t send_snapshot(adf_lang_agent_handle_t h, const char *prompt)
{
    ESP_RETURN_ON_ERROR(adf_lang_core_acquire(ADF_LANG_CODEC_VIDEO_ENC), TAG, "Video codec");
    h->video_codec = true;
    ESP_RETURN_ON_ERROR(adf_lang_board_acquire_lease(ESP_BOARD_DEVICE_NAME_CAMERA, true, &h->camera), TAG, "Camera");
    esp_video_capture_service_cfg_t cfg = ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT();
    cfg.video_only = true;
    ESP_RETURN_ON_ERROR(esp_video_capture_service_create(&cfg, &h->jpeg), TAG, "JPEG capture");
    esp_video_capture_service_setup_t setup = {.stream_num = 1, .fb_num = 3};
    setup.streams[0].enabled = true;
    setup.streams[0].video_info = (esp_media_video_info_t) {
        .codec = ESP_CAPTURE_FMT_ID_MJPEG,
        .width = 320,
        .height = 240,
        .fps = 10,
    };
    ESP_RETURN_ON_ERROR(esp_video_capture_service_apply_setup(h->jpeg, &setup), TAG, "JPEG setup");
    ESP_RETURN_ON_ERROR(esp_service_start(ESP_SERVICE_BASE(h->jpeg)), TAG, "Start camera");
    esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
    ESP_RETURN_ON_ERROR(esp_capture_service_acquire_frame(h->jpeg, 0, &frame, 3000), TAG, "Read camera");
    // The capture service retains ownership of the original frame and user_data.
    esp_media_frame_t request = frame;
    request.user_data = (void *)prompt;
    esp_err_t ret = esp_llm_service_send_frame(h->llm, &request);
    esp_err_t released = esp_capture_service_release_frame(h->jpeg, 0, &frame);
    return ret == ESP_OK ? released : ret;
}
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */

static esp_err_t rollback_start(adf_lang_agent_handle_t h)
{
    /* A failed service start can leave the native service in ERROR before its wrapper marks it running. */
    esp_service_t *svc = ESP_SERVICE_BASE(h->llm);
    esp_err_t ret = adf_lang_core_teardown_subscription(svc, &h->subscription, h, h->gen);
    if (h->capture && h->started) {
        ESP_RETURN_ON_ERROR(esp_service_stop(h->source), TAG, "Stop failed microphone start");
    }
    if (h->audio_started) {
        ESP_RETURN_ON_ERROR(esp_service_stop(svc), TAG, "Disconnect");
        h->started = false;
    }
    if (h->player && h->audio_started) {
        ESP_RETURN_ON_ERROR(adf_lang_player_stop(h->player), TAG, "Stop playback");
    } else {
        ESP_RETURN_ON_ERROR(esp_service_stop(h->sink), TAG, "Stop audio");
    }
    h->audio_started = false;
    return ret;
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(agent)

esp_err_t adf_lang_agent_start(adf_lang_agent_handle_t handle)
{
    if (!handle || !handle->downlink.source || !handle->subscription ||
        adf_lang_agent_state(handle) != ADF_LANG_AGENT_IDLE) {
        ESP_LOGE(TAG, "Start failed: agent is not prepared or not idle");
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&handle->state, ADF_LANG_AGENT_CONNECTING);
    esp_err_t ret = handle->lite ? esp_service_start(handle->source) : adf_lang_player_start(handle->player);
    handle->audio_started = ret == ESP_OK;
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(handle->llm));
        handle->started = ret == ESP_OK;
    }
    if (ret == ESP_OK && handle->capture) {
        ret = adf_lang_capture_start(handle->capture);
    }
    if (ret != ESP_OK) {
        handle->rollback_pending = rollback_start(handle) != ESP_OK;
        if (handle->rollback_pending) {
            ESP_LOGW(TAG, "Startup cleanup incomplete, retry on destroy");
        }
        atomic_store(&handle->state, ADF_LANG_AGENT_ERROR);
    }
    return ret;
}

uint32_t adf_lang_agent_get_instance_gen(adf_lang_agent_handle_t handle)
{
    return handle ? handle->gen : 0;
}

adf_lang_agent_audio_cfg_t adf_lang_agent_audio_defaults(adf_lang_agent_backend_t backend, bool lite)
{
    if (backend == ADF_LANG_AGENT_XIAOZHI) {
        return (adf_lang_agent_audio_cfg_t) {.volume = 80, .mic_gain_db = 30};
    }
    return (adf_lang_agent_audio_cfg_t) {.volume = 35, .mic_gain_db = lite ? -1 : 36};
}

esp_err_t adf_lang_agent_create(const char *key, const char *workspace, const char *app,
                                bool vision, adf_lang_agent_handle_t *out)
{
    adf_lang_agent_cfg_t cfg = {.key = key, .workspace = workspace, .app = app, .vision = vision};
    return adf_lang_agent_open(&cfg, out);
}

esp_err_t adf_lang_agent_open(const adf_lang_agent_cfg_t *cfg, adf_lang_agent_handle_t *out)
{
    if (!out || !cfg || (unsigned)cfg->backend > ADF_LANG_AGENT_COZE) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (cfg->audio && (cfg->audio->volume > 100 || cfg->audio->mic_gain_db < -1 || cfg->audio->mic_gain_db > 60)) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((cfg->backend != ADF_LANG_AGENT_XIAOZHI && (!cfg->key || !*cfg->key || !cfg->app || !*cfg->app)) ||
        (cfg->backend == ADF_LANG_AGENT_TONGYI && (!cfg->workspace || !*cfg->workspace))) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((cfg->volume_tool && cfg->backend != ADF_LANG_AGENT_XIAOZHI) ||
        (cfg->vision && cfg->backend != ADF_LANG_AGENT_TONGYI) || (cfg->lite && (cfg->vad || cfg->wakeword)) ||
        (cfg->backend == ADF_LANG_AGENT_COZE && ESP_LLM_COZE_DEFAULT_AUDIO_CODEC != ESP_FOURCC_OPUS)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#if !CONFIG_ADF_LANG_CAPTURE_VIDEO
    if (cfg->vision) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_ADF_LANG_CAPTURE_VIDEO */
    (void)adf_lang_core_reap_cleanup();
    adf_lang_agent_handle_t *active = active_agent();
    if (*active != NULL) {
        ESP_LOGE(TAG, "Create failed: agent already active");
        return ESP_ERR_INVALID_STATE;
    }
    adf_lang_agent_handle_t h = calloc(1, sizeof(*h));
    if (!h) {
        ESP_LOGE(TAG, "Create failed: no memory for agent");
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&h->state, ADF_LANG_AGENT_IDLE);
    atomic_init(&h->turn, TURN_PAUSED);
    *active = h;
    h->gen = adf_lang_instance_next_gen();
    h->backend = cfg->backend;
    h->vision = cfg->vision;
    h->subtitles = cfg->subtitles;
    esp_err_t ret = prepare(h, cfg);
    if (ret != ESP_OK) {
        if (adf_lang_agent_destroy(h) != ESP_OK) {
            adf_lang_agent_defer_destroy(h);
        }
        return ret;
    }
    *out = h;
    return ESP_OK;
}

adf_lang_agent_state_t adf_lang_agent_state(adf_lang_agent_handle_t handle)
{
    if (!handle) {
        return ADF_LANG_AGENT_IDLE;
    }
    return handle->rollback_pending ? ADF_LANG_AGENT_ERROR : atomic_load(&handle->state);
}

bool adf_lang_agent_is_listening(adf_lang_agent_handle_t handle)
{
    return adf_lang_agent_state(handle) == ADF_LANG_AGENT_READY && atomic_load(&handle->turn) == TURN_LISTENING;
}

esp_err_t adf_lang_agent_activate(adf_lang_agent_handle_t handle, char *code, size_t size)
{
    if (!code || !size) {
        return ESP_ERR_INVALID_ARG;
    }
    code[0] = 0;
    if (!handle || handle->backend != ADF_LANG_AGENT_XIAOZHI || adf_lang_agent_state(handle) != ADF_LANG_AGENT_IDLE) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_xiaozhi_chat_info_t info = {0};
    esp_err_t ret = esp_xiaozhi_chat_get_info(&info);
    if (ret == ESP_OK && (info.has_activation_code || info.has_activation_challenge)) {
        ret = ESP_ERR_NOT_FINISHED;
        if (info.activation_code && strlcpy(code, info.activation_code, size) >= size) {
            ret = ESP_ERR_INVALID_SIZE;
        } else if (info.has_activation_challenge) {
            ret = esp_xiaozhi_chat_activate(&info, NULL);
            if (ret == ESP_ERR_TIMEOUT) {
                ret = ESP_ERR_NOT_FINISHED;
            }
        }
    }
    esp_xiaozhi_chat_free_info(&info);
    return ret;
}

uint32_t adf_lang_agent_capabilities(adf_lang_agent_handle_t handle)
{
    esp_llm_capability_t caps;
    if (!handle || !handle->llm || esp_llm_service_get_capabilities(handle->llm, &caps) != ESP_OK) {
        return 0;
    }
    return handle->vision ? caps : (caps & ~ESP_LLM_CAP_VISION);
}

esp_err_t adf_lang_agent_get_stream_info(adf_lang_agent_handle_t handle, bool uplink, adf_lang_agent_stream_info_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle || !handle->llm) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_media_track_info_t track;
    esp_llm_media_stream_t stream = uplink ? ESP_LLM_MEDIA_STREAM_AUDIO_UP : ESP_LLM_MEDIA_STREAM_AUDIO_DN;
    ESP_RETURN_ON_ERROR(esp_llm_service_get_stream_info(handle->llm, stream, &track), TAG, "Read audio format");
    *out = (adf_lang_agent_stream_info_t) {
        .codec = track.info.audio.codec,
        .sample_rate = track.info.audio.sample_rate,
        .bitrate = track.info.audio.bitrate,
        .channels = track.info.audio.channel,
        .bits_per_sample = track.info.audio.bits_per_sample,
    };
    return ESP_OK;
}

void adf_lang_agent_poll(const adf_lang_event_t *event)
{
    adf_lang_agent_handle_t h = *active_agent();
    if (!h || h->backend != ADF_LANG_AGENT_XIAOZHI || adf_lang_agent_state(h) != ADF_LANG_AGENT_READY) {
        return;
    }
    /* The full player reports local drain through the binding inbox, Lite via its service callback. */
    if (event->src == ADF_LANG_EVENT_SRC_PLAYER && event->type == ADF_LANG_PLAYER_EVT_FINISHED &&
        h->player && event->handle == h->player && event->instance_gen == adf_lang_player_get_instance_gen(h->player)) {
        playback_finished(h);
    }
    int expected = TURN_PLAYED;
    if (!atomic_compare_exchange_strong(&h->turn, &expected, TURN_LISTENING)) {
        return;
    }
    esp_err_t ret = esp_llm_xiaozhi_start_listening(h->llm);
    expected = ADF_LANG_AGENT_READY;
    if (ret == ESP_OK && atomic_load(&h->turn) == TURN_LISTENING) {
        esp_llm_service_enable_uplink_track(h->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, true);
    } else if (ret != ESP_OK && atomic_compare_exchange_strong(&h->state, &expected, ADF_LANG_AGENT_ERROR)) {
        atomic_store(&h->turn, TURN_PAUSED);
        adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_AGENT, h, h->gen, ADF_LANG_OP_INVALID,
                              ADF_LANG_AGENT_EVT_ERROR, -1, ret, 0, NULL, false);
    }
}

esp_err_t adf_lang_agent_command(adf_lang_agent_handle_t handle, adf_lang_agent_command_t command,
                                 const char *text, bool enable)
{
    if (!handle || !handle->started || !handle->subscription || handle->rollback_pending) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_llm_service_t *llm = handle->llm;
    if (command >= ADF_LANG_AGENT_VOICE && command <= ADF_LANG_AGENT_HANGUP &&
        handle->backend != ADF_LANG_AGENT_XIAOZHI) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if ((command == ADF_LANG_AGENT_TEXT || command == ADF_LANG_AGENT_CUSTOM ||
         command == ADF_LANG_AGENT_VOICE || command == ADF_LANG_AGENT_TONE)
        && (!text || !*text)) {
        return ESP_ERR_INVALID_ARG;
    }
    switch (command) {
        case ADF_LANG_AGENT_TEXT:
            return esp_llm_service_send_text(llm, text);
        case ADF_LANG_AGENT_CUSTOM:
            return esp_llm_service_send_custom_data(llm, text);
        case ADF_LANG_AGENT_VOICE:
            return esp_llm_xiaozhi_begin_voice_session(llm, text);
        case ADF_LANG_AGENT_LISTEN:
            if (enable) {
                return esp_llm_xiaozhi_start_listening(llm);
            }
            atomic_store(&handle->turn, TURN_PAUSED);
            return esp_llm_xiaozhi_stop_listening(llm);
        case ADF_LANG_AGENT_HANGUP:
            atomic_store(&handle->turn, TURN_PAUSED);
            return esp_llm_xiaozhi_close_audio_channel(llm);
        case ADF_LANG_AGENT_UPLINK:
            return handle->lite ? esp_lite_audio_service_enable_record(handle->lite, enable) :
                                esp_llm_service_enable_uplink_track(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, enable);
        case ADF_LANG_AGENT_WAKE:
            return enable ? esp_llm_service_trigger_wakeup(llm) : esp_llm_service_trigger_sleep(llm);
        case ADF_LANG_AGENT_KEEP_AWAKE:
            return esp_llm_service_keep_awake(llm, enable);
        case ADF_LANG_AGENT_TONE:
            return handle->lite ? esp_lite_audio_service_play_tone(handle->lite, text) : ESP_ERR_NOT_SUPPORTED;
        case ADF_LANG_AGENT_PLAYBACK:
            return handle->lite ? esp_lite_audio_service_enable_playback(handle->lite, enable) : ESP_ERR_NOT_SUPPORTED;
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

esp_err_t adf_lang_agent_register_tools(adf_lang_agent_handle_t handle)
{
#if CONFIG_ESP_LLM_SERVICE_MCP_ENABLE
    if (!handle || !handle->llm || handle->tools) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_service_registration_t reg = {
        .service = ESP_SERVICE_BASE(handle->llm),
        .category = "llm",
        .tool_invoke = esp_llm_service_tool_invoke,
    };
    ESP_RETURN_ON_ERROR(esp_llm_service_mcp_schema_get(&reg.tool_desc), TAG, "Read schema");
    esp_service_manager_config_t cfg = ESP_SERVICE_MANAGER_CONFIG_DEFAULT();
    cfg.max_services = 1;
    ESP_RETURN_ON_ERROR(esp_service_manager_create(&cfg, &handle->tools), TAG, "Create registry");
    esp_err_t ret = esp_service_manager_register(handle->tools, &reg);
    if (ret != ESP_OK && esp_service_manager_destroy(handle->tools) == ESP_OK) {
        handle->tools = NULL;
    }
    return ret;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ESP_LLM_SERVICE_MCP_ENABLE */
}

esp_err_t adf_lang_agent_invoke(adf_lang_agent_handle_t handle, const char *name, const char *args,
                                char *result, size_t size)
{
    if (!handle || !handle->tools) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!name || !args || !result || !size) {
        return ESP_ERR_INVALID_ARG;
    }
    // Lifecycle belongs to the whole graph, not a single registered endpoint.
    if (!strcmp(name, "esp_llm_service_start") || !strcmp(name, "esp_llm_service_stop")) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return esp_service_manager_invoke_tool(handle->tools, name, args, result, size);
}

esp_err_t adf_lang_agent_cancel(adf_lang_agent_handle_t handle)
{
    if (adf_lang_agent_state(handle) != ADF_LANG_AGENT_READY) {
        ESP_LOGE(TAG, "Cancel failed: agent is not ready");
        return ESP_ERR_INVALID_STATE;
    }
    return esp_llm_service_cancel_response(handle->llm);
}

esp_err_t adf_lang_agent_snap(adf_lang_agent_handle_t handle, const char *prompt)
{
    if (!prompt || !*prompt) {
        ESP_LOGE(TAG, "Snapshot failed: empty prompt");
        return ESP_ERR_INVALID_ARG;
    }
    if (adf_lang_agent_state(handle) != ADF_LANG_AGENT_READY || !handle->vision) {
        ESP_LOGE(TAG, "Snapshot failed: vision session is not ready");
        return ESP_ERR_INVALID_STATE;
    }
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
    ESP_RETURN_ON_ERROR(close_camera(handle), TAG, "Retry camera release");
    esp_err_t ret = send_snapshot(handle, prompt);
    esp_err_t close_ret = close_camera(handle);
    return ret == ESP_OK ? close_ret : ret;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
}

esp_err_t adf_lang_agent_destroy(adf_lang_agent_handle_t handle)
{
    if (!handle) {
        ESP_LOGE(TAG, "Destroy failed: null handle");
        return ESP_ERR_INVALID_ARG;
    }
    if (handle->tools) {
        ESP_RETURN_ON_ERROR(esp_service_manager_destroy(handle->tools), TAG, "Release tools");
        handle->tools = NULL;
    }
    if (handle->rollback_pending) {
        ESP_RETURN_ON_ERROR(rollback_start(handle), TAG, "Retry startup cleanup");
        handle->rollback_pending = false;
    }
    if (handle->playback) {
        ESP_RETURN_ON_ERROR(adf_lang_core_teardown_subscription(handle->sink, &handle->playback, handle, handle->gen),
                            TAG, "Unsubscribe playback");
        atomic_store(&handle->turn, TURN_PAUSED);
    }
    if (handle->lite && handle->audio_started) {
        ESP_RETURN_ON_ERROR(esp_service_stop(handle->source), TAG, "Stop duplex audio");
        handle->audio_started = false;
    }
    if (handle->capture && handle->llm) {
        ESP_RETURN_ON_ERROR(adf_lang_capture_stop(handle->capture), TAG, "Stop microphone");
    }
    if (handle->llm) {
        esp_service_t *svc = ESP_SERVICE_BASE(handle->llm);
        ESP_RETURN_ON_ERROR(adf_lang_core_teardown_subscription(svc, &handle->subscription, handle, handle->gen),
                            TAG, "Unsubscribe");
        atomic_store(&handle->state, ADF_LANG_AGENT_DISCONNECTED);
        if (handle->started) {
            ESP_RETURN_ON_ERROR(esp_service_stop(svc), TAG, "Disconnect");
            handle->started = false;
        }
        if (handle->player && handle->audio_started) {
            ESP_RETURN_ON_ERROR(adf_lang_player_stop(handle->player), TAG, "Stop playback");
            handle->audio_started = false;
        }
        ESP_RETURN_ON_ERROR(adf_lang_media_disconnect(&handle->downlink), TAG, "Unlink speaker");
        ESP_RETURN_ON_ERROR(adf_lang_media_disconnect(&handle->uplink), TAG, "Unlink microphone");
        ESP_RETURN_ON_ERROR(esp_llm_service_destroy(&handle->llm), TAG, "Destroy session");
    }
    if (handle->mcp) {
        ESP_RETURN_ON_ERROR(esp_mcp_destroy(handle->mcp), TAG, "Destroy Xiaozhi MCP");
        handle->mcp = NULL;
    }
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
    ESP_RETURN_ON_ERROR(close_camera(handle), TAG, "Close camera");
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
    if (handle->player) {
        ESP_RETURN_ON_ERROR(adf_lang_player_destroy(handle->player), TAG, "Close speaker");
        handle->player = NULL;
    }
    if (handle->capture) {
        ESP_RETURN_ON_ERROR(adf_lang_capture_destroy(handle->capture), TAG, "Close microphone");
        handle->capture = NULL;
    }
    if (handle->lite) {
        ESP_RETURN_ON_ERROR(esp_lite_audio_service_destroy(&handle->lite), TAG, "Close duplex audio");
    }
    if (handle->codecs) {
        ESP_RETURN_ON_ERROR(adf_lang_board_release_lease(&handle->dac), TAG, "Release speaker");
        ESP_RETURN_ON_ERROR(adf_lang_board_release_lease(&handle->adc), TAG, "Release microphone");
        adf_lang_core_codec_rate_release();
        adf_lang_core_release(LITE_CODECS);
    }
    *active_agent() = NULL;
    free(handle);
    return ESP_OK;
}
