/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"

#include "esp_service.h"
#if CONFIG_ADF_LANG_RTSP
#include "esp_rtsp_service.h"
#include "esp_rtsp_service_ops.h"
#endif  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
#include "esp_rtmp_service.h"
#include "esp_rtmp_service_ops.h"
#endif  /* CONFIG_ADF_LANG_RTMP */
#if CONFIG_ADF_LANG_SIP
#include "esp_sip_service.h"
#include "esp_sip_service_ops.h"
#endif  /* CONFIG_ADF_LANG_SIP */

#include "adf_lang_capture.h"
#include "adf_lang_core.h"
#include "adf_lang_player.h"
#include "esp_media_service.h"
#include "adf_lang_stream.h"

#if CONFIG_ADF_LANG_RTSP
/* adf_lang RTSP event ids are the service ids minus this offset */
#define RTSP_EVENT_BASE  (ESP_RTSP_SERVICE_EVENT_OPTIONS - ADF_LANG_RTSP_EVT_OPTIONS)

_Static_assert(ESP_RTSP_SERVICE_EVENT_TEARDOWN - RTSP_EVENT_BASE == ADF_LANG_RTSP_EVT_TEARDOWN, "RTSP events drifted");
_Static_assert((int)ADF_LANG_RTSP_ROLE_SINK == (int)ESP_RTSP_SERVICE_ROLE_SINK, "RTSP roles drifted");
#endif  /* CONFIG_ADF_LANG_RTSP */

#if CONFIG_ADF_LANG_RTMP
/* adf_lang RTMP event ids are the service ids minus this offset */
#define RTMP_EVENT_BASE  (ESP_RTMP_SERVICE_EVENT_PEER_CLOSED - ADF_LANG_RTMP_EVT_PEER_CLOSED)

_Static_assert(ESP_RTMP_SERVICE_EVENT_SERVER_PULLER_STOPPED - RTMP_EVENT_BASE == ADF_LANG_RTMP_EVT_PULLER_STOPPED,
               "RTMP events drifted");
_Static_assert((int)ADF_LANG_RTMP_ROLE_SINK == (int)ESP_RTMP_SERVICE_ROLE_SINK, "RTMP roles drifted");
#endif  /* CONFIG_ADF_LANG_RTMP */

#if CONFIG_ADF_LANG_SIP
/* adf_lang SIP event ids are the service ids minus this offset */
#define SIP_EVENT_BASE         (ESP_SIP_SERVICE_EVENT_REGISTERED - ADF_LANG_SIP_EVT_REGISTERED)
#define SIP_DTMF_VOLUME        10
#define SIP_DTMF_DURATION_MS   160
#define SIP_DTMF_EVENT_STAR    10
#define SIP_DTMF_EVENT_HASH    11
#define SIP_DTMF_EVENT_LETTER  12

_Static_assert(ESP_SIP_SERVICE_EVENT_DTMF_RECEIVED - SIP_EVENT_BASE == ADF_LANG_SIP_EVT_DTMF, "SIP events drifted");
_Static_assert(ADF_LANG_SIP_STREAM_UPLINK == ESP_SIP_SERVICE_STREAM_UPLINK, "SIP streams drifted");
_Static_assert(ADF_LANG_SIP_STREAM_DOWNLINK == ESP_SIP_SERVICE_STREAM_DOWNLINK, "SIP streams drifted");
#endif  /* CONFIG_ADF_LANG_SIP */

/**
 * @brief  Shared media endpoint
 */
struct adf_lang_stream {
    struct adf_lang_node       node;       /*!< Media node; must stay first */
    adf_event_sub_token_t      event_sub;  /*!< Exact Event Hub subscription */
    adf_lang_capture_handle_t  mic;        /*!< Optional SIP microphone */
    adf_lang_player_handle_t   speaker;    /*!< Optional SIP playback */
    adf_lang_cleanup_entry_t   cleanup;    /*!< Deferred rollback entry */
};

static const char *TAG = "ADF_LANG_STREAM";

static esp_err_t stream_new(adf_lang_event_src_t src, adf_lang_stream_handle_t *out)
{
    adf_lang_stream_handle_t h = calloc(1, sizeof(*h));
    ESP_RETURN_ON_FALSE(h != NULL, ESP_ERR_NO_MEM, TAG, "Allocate stream");
    h->node.src = src;
    esp_err_t ret = adf_lang_core_acquire_publisher(src, h, &h->node.gen);
    if (ret != ESP_OK) {
        free(h);
        return ret;
    }
    *out = h;
    return ESP_OK;
}

static esp_err_t stream_finish(adf_lang_stream_handle_t h, esp_err_t ret, adf_event_handler_t handler,
                               adf_lang_stream_handle_t *out)
{
    if (ret == ESP_OK) {
        ret = adf_lang_core_subscribe_ex(h->node.svc, handler, h, &h->event_sub);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create stream %d failed: %s", h->node.src, esp_err_to_name(ret));
        ADF_LANG_ROLLBACK_CREATE(stream, h);
        return ret;
    }
    *out = h;
    return ESP_OK;
}

#if CONFIG_ADF_LANG_RTSP
static void rtsp_event_handler(const adf_event_t *event, void *ctx)
{
    adf_lang_stream_handle_t h = ctx;
    if (h == NULL || event->event_id < ESP_RTSP_SERVICE_EVENT_OPTIONS ||
        event->event_id > ESP_RTSP_SERVICE_EVENT_TEARDOWN) {
        return;
    }
    const esp_rtsp_service_event_payload_t *p = event->payload;
    bool valid = p != NULL && event->payload_len >= sizeof(*p);
    uint32_t state = valid ? (uint32_t)p->state : 0;
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_RTSP, h, h->node.gen, ADF_LANG_OP_INVALID,
                          (int32_t)(event->event_id - RTSP_EVENT_BASE), -1,
                          valid ? p->err : ESP_OK, state, NULL, false);
}
#endif  /* CONFIG_ADF_LANG_RTSP */

#if CONFIG_ADF_LANG_RTMP
static void rtmp_event_handler(const adf_event_t *event, void *ctx)
{
    adf_lang_stream_handle_t h = ctx;
    if (h == NULL || event->event_id < ESP_RTMP_SERVICE_EVENT_PEER_CLOSED ||
        event->event_id > ESP_RTMP_SERVICE_EVENT_SERVER_PULLER_STOPPED) {
        return;
    }
    const esp_rtmp_service_event_payload_t *p = event->payload;
    const char *stream = (p != NULL && event->payload_len >= sizeof(*p)) ? p->stream_name : NULL;
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_RTMP, h, h->node.gen, ADF_LANG_OP_INVALID,
                          (int32_t)(event->event_id - RTMP_EVENT_BASE), -1, ESP_OK, 0, stream, false);
}
#endif  /* CONFIG_ADF_LANG_RTMP */

#if CONFIG_ADF_LANG_SIP
static void sip_event_handler(const adf_event_t *event, void *ctx)
{
    adf_lang_stream_handle_t h = ctx;
    if (h == NULL || event->event_id < ESP_SIP_SERVICE_EVENT_REGISTERED ||
        event->event_id > ESP_SIP_SERVICE_EVENT_DTMF_RECEIVED) {
        return;
    }
    int32_t type = (int32_t)(event->event_id - SIP_EVENT_BASE);
    const void *payload = event->payload;
    esp_err_t err = ESP_OK;
    uint32_t value = 0;
    const char *text = NULL;
    switch (event->event_id) {
        case ESP_SIP_SERVICE_EVENT_INCOMING:
        case ESP_SIP_SERVICE_EVENT_CALLING:
        case ESP_SIP_SERVICE_EVENT_CALL_ANSWERED:
            if (payload != NULL && event->payload_len >= sizeof(esp_sip_service_call_payload_t)) {
                const esp_sip_service_call_payload_t *p = payload;
                text = p->peer;
                value = p->srtp_active ? 1 : 0;
            }
            break;
        case ESP_SIP_SERVICE_EVENT_HANGUP:
            if (payload != NULL && event->payload_len >= sizeof(esp_sip_service_hangup_payload_t)) {
                text = ((const esp_sip_service_hangup_payload_t *)payload)->reason;
            }
            break;
        case ESP_SIP_SERVICE_EVENT_ERROR:
            err = ESP_FAIL;
            if (payload != NULL && event->payload_len >= sizeof(esp_sip_service_error_payload_t)) {
                const esp_sip_service_error_payload_t *p = payload;
                text = p->reason;
                value = (uint32_t)p->reject_reason;
            }
            break;
        case ESP_SIP_SERVICE_EVENT_MESSAGE:
            if (payload != NULL && event->payload_len >= sizeof(esp_sip_service_message_payload_t)) {
                text = ((const esp_sip_service_message_payload_t *)payload)->body;
            }
            break;
        case ESP_SIP_SERVICE_EVENT_DTMF_RECEIVED:
            if (payload != NULL && event->payload_len >= sizeof(esp_sip_service_dtmf_payload_t)) {
                text = ((const esp_sip_service_dtmf_payload_t *)payload)->dtmf;
            }
            break;
        default:
            break;
    }
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_SIP, h, h->node.gen, ADF_LANG_OP_INVALID,
                          type, -1, err, value, text, false);
}

#if CONFIG_ADF_LANG_CAPTURE && CONFIG_ADF_LANG_PLAYER
static esp_err_t release_audio(adf_lang_stream_handle_t h)
{
    if (h->mic) {
        ESP_RETURN_ON_ERROR(adf_lang_capture_destroy(h->mic), TAG, "Release SIP microphone");
        h->mic = NULL;
    }
    if (h->speaker) {
        ESP_RETURN_ON_ERROR(adf_lang_player_destroy(h->speaker), TAG, "Release SIP speaker");
        h->speaker = NULL;
    }
    return ESP_OK;
}

static esp_err_t prepare_audio(adf_lang_stream_handle_t h, uint8_t volume, bool video)
{
    adf_lang_capture_cfg_t mic = ADF_LANG_CAPTURE_CFG_DEFAULT();
    mic.format = ADF_LANG_CAPTURE_FMT_G711A;
    mic.sample_rate = 8000;
    mic.link_output = true;
    mic.open_sdcard = false;
    mic.video = video ? ADF_LANG_CAPTURE_VIDEO_H264 : ADF_LANG_CAPTURE_VIDEO_NONE;
    adf_lang_player_cfg_t speaker = ADF_LANG_PLAYER_CFG_DEFAULT();
    speaker.open_sdcard = false;
    speaker.volume = volume;
    speaker.video = video;
    ESP_RETURN_ON_ERROR(adf_lang_capture_create(&mic, &h->mic), TAG, "Open SIP microphone");
    ESP_RETURN_ON_ERROR(adf_lang_player_create(&speaker, &h->speaker), TAG, "Open SIP speaker");
    ESP_RETURN_ON_ERROR(adf_lang_player_start(h->speaker), TAG, "Start SIP speaker");
    ESP_RETURN_ON_ERROR(adf_lang_media_link(adf_lang_capture_node(h->mic), 0, &h->node, ADF_LANG_SIP_STREAM_UPLINK),
                        TAG, "Link SIP microphone");
    adf_lang_node_handle_t sink = adf_lang_player_node(h->speaker);
    ESP_RETURN_ON_ERROR(adf_lang_media_link(&h->node, ADF_LANG_SIP_STREAM_DOWNLINK, sink, 0),
                        TAG, "Link SIP speaker");
    return adf_lang_capture_start(h->mic);
}
#endif  /* CONFIG_ADF_LANG_CAPTURE && CONFIG_ADF_LANG_PLAYER */
#endif  /* CONFIG_ADF_LANG_SIP */

static esp_err_t close_node(adf_lang_node_handle_t node, adf_event_sub_token_t *subscription, const char *tag)
{
    esp_err_t ret;
    if (subscription != NULL) {
        ret = adf_lang_core_teardown_subscription(node->svc, subscription, node, node->gen);
        ESP_RETURN_ON_ERROR(ret, tag, "Destroy failed: event subscription teardown returned %s", esp_err_to_name(ret));
    }
    ret = adf_lang_media_unlink_node(node);
    ESP_RETURN_ON_ERROR(ret, tag, "Destroy failed: unlink returned %s", esp_err_to_name(ret));
    node->closing = true;
    if (node->svc != NULL) {
        /* A failed deinit leaves the service borrowing its owner until a retry succeeds. */
        ret = esp_media_service_deinit(node->svc);
        ESP_RETURN_ON_ERROR(ret, tag, "Destroy failed: media deinit returned %s", esp_err_to_name(ret));
        free(node->svc);
        node->svc = NULL;
    }
    return ESP_OK;
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(stream)

#if CONFIG_ADF_LANG_RTSP
esp_err_t adf_lang_rtsp_create(const adf_lang_rtsp_cfg_t *cfg, adf_lang_rtsp_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    adf_lang_rtsp_cfg_t local = ADF_LANG_RTSP_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    ESP_RETURN_ON_FALSE(local.role <= ADF_LANG_RTSP_ROLE_SINK, ESP_ERR_INVALID_ARG, TAG, "Create failed: role %d",
                        (int)local.role);
    adf_lang_stream_handle_t h = NULL;
    ESP_RETURN_ON_ERROR(stream_new(ADF_LANG_EVENT_SRC_RTSP, &h), TAG, "Acquire RTSP publisher");
    esp_rtsp_service_cfg_t svc_cfg = ESP_RTSP_SERVICE_CFG_DEFAULT((esp_rtsp_service_role_t)local.role);
    esp_rtsp_service_t *svc = NULL;
    esp_err_t ret = esp_rtsp_service_create(&svc_cfg, &svc);
    if (ret == ESP_OK) {
        h->node.svc = ESP_SERVICE_BASE(svc);
        esp_rtsp_service_setup_t setup = ESP_RTSP_SERVICE_SETUP_DEFAULT();
        if (local.role == ADF_LANG_RTSP_ROLE_SRC && local.video_only) {
            setup.audio_enable = false;
        } else if (local.role == ADF_LANG_RTSP_ROLE_SRC) {
            /* Interleaved TCP can deliver a burst of G.711 after retransmission.
             * Keep room for queued audio and frame headers while video catches up. */
            setup.audio_cache_size = (local.tcp ? 64 : 32) * 1024;
        }
        setup.live_h264 = local.role == ADF_LANG_RTSP_ROLE_SRC;
        setup.transport = local.tcp ? RTSP_TRANSPORT_TCP : RTSP_TRANSPORT_UDP;
        if (local.local_port != 0) {
            setup.local_port = local.local_port;
        }
        ret = esp_rtsp_service_setup(svc, &setup);
    }
    return stream_finish(h, ret, rtsp_event_handler, out);
}
#endif  /* CONFIG_ADF_LANG_RTSP */

#if CONFIG_ADF_LANG_RTMP
esp_err_t adf_lang_rtmp_create(const adf_lang_rtmp_cfg_t *cfg, adf_lang_rtmp_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    adf_lang_rtmp_cfg_t local = ADF_LANG_RTMP_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    ESP_RETURN_ON_FALSE(local.role <= ADF_LANG_RTMP_ROLE_SINK, ESP_ERR_INVALID_ARG, TAG, "Create failed: role %d",
                        (int)local.role);
    adf_lang_stream_handle_t h = NULL;
    ESP_RETURN_ON_ERROR(stream_new(ADF_LANG_EVENT_SRC_RTMP, &h), TAG, "Acquire RTMP publisher");
    esp_rtmp_service_cfg_t svc_cfg = ESP_RTMP_SERVICE_CFG_DEFAULT((esp_rtmp_service_role_t)local.role);
    esp_rtmp_service_t *svc = NULL;
    esp_err_t ret = esp_rtmp_service_create(&svc_cfg, &svc);
    if (ret == ESP_OK) {
        h->node.svc = ESP_SERVICE_BASE(svc);
        esp_rtmp_service_setup_t setup;
        if (local.role == ADF_LANG_RTMP_ROLE_SERVER) {
            setup = (esp_rtmp_service_setup_t)ESP_RTMP_SERVICE_SERVER_SETUP_DEFAULT();
        } else if (local.role == ADF_LANG_RTMP_ROLE_SRC) {
            setup = (esp_rtmp_service_setup_t)ESP_RTMP_SERVICE_SRC_SETUP_DEFAULT();
        } else {
            setup = (esp_rtmp_service_setup_t)ESP_RTMP_SERVICE_SINK_SETUP_DEFAULT();
        }
        ret = esp_rtmp_service_setup(svc, &setup);
    }
    return stream_finish(h, ret, rtmp_event_handler, out);
}
#endif  /* CONFIG_ADF_LANG_RTMP */

#if CONFIG_ADF_LANG_SIP
esp_err_t adf_lang_sip_create(const adf_lang_sip_cfg_t *cfg, adf_lang_sip_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    adf_lang_sip_cfg_t local = ADF_LANG_SIP_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    adf_lang_stream_handle_t h = NULL;
    ESP_RETURN_ON_ERROR(stream_new(ADF_LANG_EVENT_SRC_SIP, &h), TAG, "Acquire SIP publisher");
    esp_sip_service_cfg_t svc_cfg = ESP_SIP_SERVICE_CFG_DEFAULT();
    esp_sip_service_t *svc = NULL;
    esp_err_t ret = esp_sip_service_create(&svc_cfg, &svc);
    if (ret == ESP_OK) {
        h->node.svc = ESP_SERVICE_BASE(svc);
        esp_sip_service_setup_t setup = ESP_SIP_SERVICE_SETUP_DEFAULT();
        setup.p2p_mode = local.p2p;
        ret = esp_sip_service_setup(svc, &setup);
    }
    return stream_finish(h, ret, sip_event_handler, out);
}

esp_err_t adf_lang_sip_set_uri(adf_lang_sip_handle_t handle, const char *uri)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL && uri != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Set URI failed: handle or uri is NULL");
    esp_err_t ret = esp_sip_service_set_uri(svc, uri);
    /* The URI carries the password, so it is never logged */
    ESP_RETURN_ON_ERROR(ret, TAG, "Set URI failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_sip_start(adf_lang_sip_handle_t handle)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Start failed: bad handle");
    // Refresh Via/Contact on each start, including after DHCP changes.
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_netif_ip_info_t info = {0};
    ESP_RETURN_ON_FALSE(netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr,
                        ESP_ERR_INVALID_STATE, TAG, "Connect the network before starting SIP");
    char ip[16];
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    ESP_RETURN_ON_ERROR(esp_sip_service_set_local_addr(svc, ip), TAG, "Set local SIP address");
    return esp_service_start(handle->node.svc);
}

esp_err_t adf_lang_sip_start_audio(adf_lang_sip_handle_t handle, uint8_t volume, bool video)
{
#if CONFIG_ADF_LANG_CAPTURE && CONFIG_ADF_LANG_PLAYER
    ESP_RETURN_ON_FALSE(handle && handle->node.src == ADF_LANG_EVENT_SRC_SIP && volume <= 100,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid SIP audio arguments");
    esp_service_state_t state;
    ESP_RETURN_ON_ERROR(esp_service_get_state(handle->node.svc, &state), TAG, "Check SIP state");
    ESP_RETURN_ON_FALSE(!handle->node.closing && !handle->mic && !handle->speaker &&
                            state != ESP_SERVICE_STATE_RUNNING &&
                            !adf_lang_media_is_sink_linked(&handle->node, ADF_LANG_SIP_STREAM_UPLINK) &&
                            !adf_lang_media_is_src_linked(&handle->node, ADF_LANG_SIP_STREAM_DOWNLINK),
                        ESP_ERR_INVALID_STATE, TAG, "SIP media already in use");
    esp_err_t ret = prepare_audio(handle, volume, video);
    if (ret != ESP_OK) {
        (void)release_audio(handle);
        return ret;
    }
    ret = adf_lang_sip_start(handle);
    if (ret != ESP_OK) {
        (void)adf_lang_stream_stop(handle);
    }
    return ret;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ADF_LANG_CAPTURE && CONFIG_ADF_LANG_PLAYER */
}

esp_err_t adf_lang_sip_call(adf_lang_sip_handle_t handle, const char *user)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL && user != NULL, ESP_ERR_INVALID_ARG, TAG, "Call failed: handle or user is NULL");
    esp_err_t ret = esp_sip_service_call(svc, user);
    ESP_RETURN_ON_ERROR(ret, TAG, "Call '%s' failed: %s", user, esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_sip_answer(adf_lang_sip_handle_t handle)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Answer failed: bad handle");
    esp_err_t ret = esp_sip_service_answer(svc);
    ESP_RETURN_ON_ERROR(ret, TAG, "Answer failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_sip_hangup(adf_lang_sip_handle_t handle)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Hangup failed: bad handle");
    esp_err_t ret = esp_sip_service_bye(svc);
    ESP_RETURN_ON_ERROR(ret, TAG, "Hangup failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_sip_send_dtmf(adf_lang_sip_handle_t handle, char digit)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Send DTMF failed: bad handle");
    int event = -1;
    if (digit >= '0' && digit <= '9') {
        event = digit - '0';
    } else if (digit == '*') {
        event = SIP_DTMF_EVENT_STAR;
    } else if (digit == '#') {
        event = SIP_DTMF_EVENT_HASH;
    } else if (digit >= 'A' && digit <= 'D') {
        event = SIP_DTMF_EVENT_LETTER + (digit - 'A');
    }
    ESP_RETURN_ON_FALSE(event >= 0, ESP_ERR_INVALID_ARG, TAG, "Send DTMF failed: '%c' is not a DTMF digit", digit);
    esp_sip_service_dtmf_t dtmf = {
        .event = (uint8_t)event,
        .volume = SIP_DTMF_VOLUME,
        .duration_ms = SIP_DTMF_DURATION_MS,
    };
    esp_err_t ret = esp_sip_service_send_dtmf(svc, &dtmf);
    ESP_RETURN_ON_ERROR(ret, TAG, "Send DTMF '%c' failed: %s", digit, esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_sip_send_message(adf_lang_sip_handle_t handle, const char *text)
{
    esp_sip_service_t *svc = adf_lang_sip_native(handle);
    ESP_RETURN_ON_FALSE(svc != NULL && text != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Send message failed: handle or text is NULL");
    esp_sip_service_msg_t msg = {
        .content_type = NULL,
        .body = text,
        .body_len = 0,
        .peer_uri = NULL,
    };
    esp_err_t ret = esp_sip_service_send_message(svc, &msg);
    ESP_RETURN_ON_ERROR(ret, TAG, "Send message failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}
#endif  /* CONFIG_ADF_LANG_SIP */

esp_err_t adf_lang_stream_destroy(adf_lang_stream_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: handle is NULL");
    if (handle->node.svc && (handle->node.src == ADF_LANG_EVENT_SRC_RTSP || handle->mic || handle->speaker)) {
        esp_err_t stop_ret = adf_lang_stream_stop(handle);
        ESP_RETURN_ON_ERROR(stop_ret, TAG, "Destroy failed: stop returned %s; handle kept for retry",
                            esp_err_to_name(stop_ret));
    }
    esp_err_t ret = close_node(&handle->node, &handle->event_sub, TAG);
    if (ret != ESP_OK) {
        return ret;
    }
    adf_lang_core_release_publisher(handle->node.src, handle);
    free(handle);
    return ESP_OK;
}

esp_err_t adf_lang_stream_set_url(adf_lang_stream_handle_t handle, const char *url)
{
    void *svc = adf_lang_stream_native(handle);
    ESP_RETURN_ON_FALSE(svc && url, ESP_ERR_INVALID_ARG, TAG, "Missing stream or URL");
    switch (handle->node.src) {
#if CONFIG_ADF_LANG_RTSP
        case ADF_LANG_EVENT_SRC_RTSP:
            return esp_rtsp_service_set_url(svc, url);
#endif  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
        case ADF_LANG_EVENT_SRC_RTMP:
            return esp_rtmp_service_set_url(svc, url);
#endif  /* CONFIG_ADF_LANG_RTMP */
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
}

esp_err_t adf_lang_stream_start(adf_lang_stream_handle_t handle)
{
    return esp_service_start(adf_lang_stream_native(handle));
}

esp_err_t adf_lang_stream_stop(adf_lang_stream_handle_t handle)
{
    ESP_RETURN_ON_ERROR(esp_service_stop(adf_lang_stream_native(handle)), TAG, "Stop stream");
#if CONFIG_ADF_LANG_SIP && CONFIG_ADF_LANG_CAPTURE && CONFIG_ADF_LANG_PLAYER
    return release_audio(handle);
#else
    return ESP_OK;
#endif  /* CONFIG_ADF_LANG_SIP && CONFIG_ADF_LANG_CAPTURE && CONFIG_ADF_LANG_PLAYER */
}

adf_lang_node_handle_t adf_lang_stream_node(adf_lang_stream_handle_t handle)
{
    return (handle != NULL && !handle->node.closing) ? &handle->node : NULL;
}

uint32_t adf_lang_stream_get_instance_gen(adf_lang_stream_handle_t handle)
{
    return (handle != NULL && !handle->node.closing) ? handle->node.gen : 0U;
}

void *adf_lang_stream_native(adf_lang_stream_handle_t handle)
{
    return handle != NULL ? handle->node.svc : NULL;
}
