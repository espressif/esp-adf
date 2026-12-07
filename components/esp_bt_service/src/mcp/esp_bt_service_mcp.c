/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "cJSON.h"
#include "esp_log.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_mcp.h"
#include "esp_bt_service_ops.h"
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#include "esp_bt_service_pan.h"
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#include "esp_bt_service_priv.h"

static const char *TAG = "BT_SVC_MCP";

/* Tools that are not built in are left out of the embedded descriptions. */
#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE || CONFIG_ESP_BT_SERVICE_PAN_SUPPORT || (CONFIG_BT_AUDIO && CONFIG_BT_ISO)
#define BT_SERVICE_MCP_FRAGMENTS  1
#else
#define BT_SERVICE_MCP_FRAGMENTS  0
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE || CONFIG_ESP_BT_SERVICE_PAN_SUPPORT || (CONFIG_BT_AUDIO && CONFIG_BT_ISO) */

#if BT_SERVICE_MCP_FRAGMENTS
static bool append_fragment(cJSON *tools, const uint8_t *text);
#endif  /* BT_SERVICE_MCP_FRAGMENTS */

#define EVENT_MAX          16   /*!< Events kept for esp_bt_service_get_events */
#define EVENT_TEXT_MAX     256  /*!< Longest text kept for one event */
#define LIST_TAIL_MAX      40   /*!< Bytes a tool keeps for the end of its result */
#define METADATA_TEXT_MAX  64   /*!< Longest metadata text kept for one event */
#define VOLUME_MAX         100  /*!< Maximum volume level */
#define COUNT_OF(array)    (sizeof(array) / sizeof((array)[0]))

#define CALL_URI_MASK_PREFIX  "****"  /*!< Prefix written before revealed call URI digits */
#define CALL_URI_MASK_HIDE    2       /*!< Minimum leading digits hidden from a call URI */
#define CALL_URI_MASK_TAIL    4       /*!< Maximum trailing digits revealed from a call URI */

extern const uint8_t esp_bt_service_mcp_json_start[] asm("_binary_esp_bt_service_mcp_json_start");
#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
extern const uint8_t esp_bt_service_mcp_dial_json_start[] asm("_binary_esp_bt_service_mcp_dial_json_start");
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
extern const uint8_t esp_bt_service_mcp_pan_json_start[] asm("_binary_esp_bt_service_mcp_pan_json_start");
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
extern const uint8_t esp_bt_service_mcp_le_audio_json_start[] asm("_binary_esp_bt_service_mcp_le_audio_json_start");
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */

static const char *const s_hub_state[] = {
    "stopped", "initializing", "initialized", "starting", "running", "stopping", "deinitializing", "fault",
};
static const char *const s_audio_tech[]      = {"unknown", "classic", "le"};
static const char *const s_profile_state[]   = {"disconnected", "connecting", "connected", "disconnecting"};
static const char *const s_le_peer_state[]   = {"connecting", "acl_connected", "secured", "disconnected", "failed"};
static const char *const s_le_disc_state[]   = {"idle", "discovering", "resolved", "failed"};
static const char *const s_le_cap_state[]    = {"discovering", "available", "unavailable", "failed", "skipped"};
static const char *const s_mic_mute[]        = {"unmuted", "muted", "disabled"};
static const char *const s_media_cmd[]       = {"unknown", "play", "pause", "stop", "next", "prev"};
static const char *const s_playback_status[] = {"stopped", "playing", "paused", "forward_seek", "reverse_seek"};
static const char *const s_call_state[]      = {
    "inactive", "incoming", "dialing", "alerting", "active", "locally_held", "remotely_held", "held",
};
static const char *const s_tel_type[]     = {"battery", "signal", "roaming", "network", "operator"};
static const char *const s_stream[]       = {"dl_media", "dl_voice", "ul_voice", "ul_media"};
static const char *const s_tech_names[]   = {"classic", "le"};
static const char *const s_module_names[] = {"audio", "pan"};

static const struct {
    const char *name;
    uint32_t    role;
} s_classic_roles[] = {
    {"a2dp_src", ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC},
    {"a2dp_snk", ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK},
    {"hfp_hf", ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF},
    {"hfp_ag", ESP_BT_AUDIO_CLASSIC_ROLE_HFP_AG},
    {"avrc_ct", ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT},
    {"avrc_tg", ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG},
    {"pbap_pce", ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE},
};

/* The profiles esp_bt_audio connects on request; AVRCP follows A2DP. */
#define CLASSIC_CONNECT_ROLES  (ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC | ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_AG | ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE)

static const struct {
    const char *name;
    uint32_t    bit;
} s_metadata_fields[] = {
    {"title", ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE},
    {"artist", ESP_BT_AUDIO_PLAYBACK_METADATA_ARTIST},
    {"album", ESP_BT_AUDIO_PLAYBACK_METADATA_ALBUM},
    {"track_number", ESP_BT_AUDIO_PLAYBACK_METADATA_TRACK_NUM},
    {"track_count", ESP_BT_AUDIO_PLAYBACK_METADATA_NUM_TRACKS},
    {"genre", ESP_BT_AUDIO_PLAYBACK_METADATA_GENRE},
    {"playing_time", ESP_BT_AUDIO_PLAYBACK_METADATA_PLAYING_TIME},
    {"player_name", ESP_BT_AUDIO_PLAYBACK_METADATA_PLAYER_NAME},
};

#define METADATA_DEFAULT_MASK  (ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE | ESP_BT_AUDIO_PLAYBACK_METADATA_ARTIST)

static const struct {
    const char                    *name;
    esp_bt_audio_media_ctrl_cmd_t  cmd;
} s_media_commands[] = {
    {"play", ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY},
    {"pause", ESP_BT_AUDIO_MEDIA_CTRL_CMD_PAUSE},
    {"stop", ESP_BT_AUDIO_MEDIA_CTRL_CMD_STOP},
    {"next", ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT},
    {"prev", ESP_BT_AUDIO_MEDIA_CTRL_CMD_PREV},
};

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
static const char *const s_pan_state[] = {
    "uninit", "init_submitted", "profile_ready", "role_ready", "deinit_submitted", "fault",
};

static const char *const s_pan_role_names[] = {"panu", "gn", "nap"};
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

/**
 * @brief  MCP state of a service: its tool descriptions and the event journal
 *
 *         The journal is filled on the event task and read by esp_bt_service_get_events.
 */
typedef struct {
    SemaphoreHandle_t  lock;                             /*!< Guards the journal and tool schema */
    char              *schema;                           /*!< Tool descriptions, built on the first request */
    uint8_t            oldest;                           /*!< Slot of the oldest event */
    uint8_t            count;                            /*!< Events in the journal */
    char               text[EVENT_MAX][EVENT_TEXT_MAX];  /*!< One JSON object per event */
} bt_service_mcp_t;

/* ── JSON helpers ─────────────────────────────────────────── */

static const char *name_at(const char *const *names, size_t count, uint32_t value)
{
    return (value < count) ? names[value] : "unknown";
}

static bool add_string(cJSON *item, const char *key, const char *value)
{
    return cJSON_AddStringToObject(item, key, value) != NULL;
}

static bool add_number(cJSON *item, const char *key, double value)
{
    return cJSON_AddNumberToObject(item, key, value) != NULL;
}

static bool add_bool(cJSON *item, const char *key, bool value)
{
    return cJSON_AddBoolToObject(item, key, value) != NULL;
}

static bool add_rssi(cJSON *item, int8_t rssi)
{
    return (rssi == INT8_MIN) ? (cJSON_AddNullToObject(item, "rssi") != NULL) : add_number(item, "rssi", rssi);
}

static bool add_names(cJSON *item, const char *key, const char *const *names, uint32_t count, uint32_t bits)
{
    cJSON *list = cJSON_AddArrayToObject(item, key);

    if (list == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        if ((bits & (1UL << i)) && !cJSON_AddItemToArray(list, cJSON_CreateString(names[i]))) {
            return false;
        }
    }
    return true;
}

static bool append_text(char *result, size_t result_size, size_t *used, const char *text)
{
    size_t len = strlen(text);

    if (*used + len >= result_size) {
        return false;
    }
    memcpy(&result[*used], text, len);
    *used += len;
    result[*used] = '\0';
    return true;
}

static esp_err_t write_json(const cJSON *json, char *result, size_t result_size)
{
    char *text = cJSON_PrintUnformatted(json);

    if (text == NULL) {
        return ESP_ERR_NO_MEM;
    }
    size_t len = strlen(text);
    if (len >= result_size) {
        cJSON_free(text);
        return ESP_ERR_NO_MEM;
    }
    memcpy(result, text, len + 1);
    cJSON_free(text);
    return ESP_OK;
}

/* Result of a tool that reports nothing but whether the call worked. */
static esp_err_t write_outcome(const char *operation, esp_err_t error, char *result, size_t result_size)
{
    cJSON *root = cJSON_CreateObject();

    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(root, "operation", operation);
    cJSON_AddBoolToObject(root, "ok", error == ESP_OK);
    cJSON_AddNumberToObject(root, "error", error);
    cJSON_AddStringToObject(root, "error_name", esp_err_to_name(error));
    esp_err_t ret = write_json(root, result, result_size);
    cJSON_Delete(root);
    return ret;
}

/* ── Event journal ────────────────────────────────────────── */

/**
 * @brief  Writes JSON text into a fixed buffer; sets `truncated` when it does not fit
 */
typedef struct {
    char   *text;       /*!< Buffer of the text */
    size_t  size;       /*!< Size of the buffer, including the terminator */
    size_t  used;       /*!< Bytes written */
    bool    truncated;  /*!< The text did not fit */
} json_writer_t;

static void json_put(json_writer_t *writer, const char *fmt, ...)
{
    va_list args;

    if (writer->truncated) {
        return;
    }
    va_start(args, fmt);
    int written = vsnprintf(&writer->text[writer->used], writer->size - writer->used, fmt, args);
    va_end(args);
    if (written < 0 || (size_t)written >= writer->size - writer->used) {
        writer->text[writer->used] = '\0';
        writer->truncated = true;
        return;
    }
    writer->used += (size_t)written;
}

static void json_put_char(json_writer_t *writer, char c)
{
    if (writer->truncated) {
        return;
    }
    if (writer->used + 1 >= writer->size) {
        writer->text[writer->used] = '\0';
        writer->truncated = true;
        return;
    }
    writer->text[writer->used++] = c;
}

/* The object starts with '{', so every field but the first needs a comma. */
static void json_key(json_writer_t *writer, const char *key)
{
    if (writer->truncated) {
        return;
    }
    if (writer->used > 1) {
        json_put_char(writer, ',');
    }
    json_put_char(writer, '"');
    for (const char *p = key; *p != '\0'; p++) {
        json_put_char(writer, *p);
    }
    json_put_char(writer, '"');
    json_put_char(writer, ':');
}

/* Numbers are written digit by digit: the journal runs on the service event task for every event. */
static void json_number(json_writer_t *writer, long value)
{
    char digits[12];
    size_t i = sizeof(digits);
    bool negative = value < 0;
    unsigned long rest = negative ? -(unsigned long)value : (unsigned long)value;

    do {
        digits[--i] = (char)('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    if (negative) {
        digits[--i] = '-';
    }
    for (; i < sizeof(digits) && !writer->truncated; i++) {
        json_put_char(writer, digits[i]);
    }
}

static size_t utf8_sequence_len(const unsigned char *text)
{
    unsigned char c0 = text[0];

    if (c0 < 0x80) {
        return 1;
    }
    if (c0 >= 0xC2 && c0 <= 0xDF) {
        unsigned char c1 = text[1];
        return (c1 >= 0x80 && c1 <= 0xBF) ? 2 : 0;
    }
    if (c0 >= 0xE0 && c0 <= 0xEF) {
        unsigned char c1 = text[1];
        if (c0 == 0xE0) {
            if (c1 < 0xA0 || c1 > 0xBF) {
                return 0;
            }
        } else if (c0 == 0xED) {
            if (c1 < 0x80 || c1 > 0x9F) {
                return 0;
            }
        } else if (c1 < 0x80 || c1 > 0xBF) {
            return 0;
        }
        unsigned char c2 = text[2];
        return (c2 >= 0x80 && c2 <= 0xBF) ? 3 : 0;
    }
    if (c0 >= 0xF0 && c0 <= 0xF4) {
        unsigned char c1 = text[1];
        if (c0 == 0xF0) {
            if (c1 < 0x90 || c1 > 0xBF) {
                return 0;
            }
        } else if (c0 == 0xF4) {
            if (c1 < 0x80 || c1 > 0x8F) {
                return 0;
            }
        } else if (c1 < 0x80 || c1 > 0xBF) {
            return 0;
        }
        unsigned char c2 = text[2];
        if (c2 < 0x80 || c2 > 0xBF) {
            return 0;
        }
        unsigned char c3 = text[3];
        return (c3 >= 0x80 && c3 <= 0xBF) ? 4 : 0;
    }
    return 0;
}

static void utf8_copy(char *dst, size_t size, const char *src)
{
    if (dst == NULL || size == 0) {
        return;
    }
    const unsigned char *p = (const unsigned char *)((src != NULL) ? src : "");
    size_t used = 0;

    while (*p != '\0') {
        size_t len = utf8_sequence_len(p);
        if (len == 0) {
            if (used + 1 >= size) {
                break;
            }
            dst[used++] = '?';
            p++;
        } else {
            if (used + len >= size) {
                break;
            }
            memcpy(&dst[used], p, len);
            used += len;
            p += len;
        }
    }
    dst[used] = '\0';
}

static void json_string(json_writer_t *writer, const char *text)
{
    json_put_char(writer, '"');
    const unsigned char *p = (const unsigned char *)((text != NULL) ? text : "");

    while (*p != '\0' && !writer->truncated) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            json_put(writer, "\\%c", c);
            p++;
        } else if (c < 0x20) {
            json_put(writer, "\\u%04x", c);
            p++;
        } else {
            size_t len = utf8_sequence_len(p);
            if (len == 0) {
                json_put_char(writer, '?');
                p++;
            } else if (writer->used + len >= writer->size) {
                writer->text[writer->used] = '\0';
                writer->truncated = true;
                break;
            } else {
                for (size_t i = 0; i < len; i++) {
                    json_put_char(writer, (char)p[i]);
                }
                p += len;
            }
        }
    }
    json_put_char(writer, '"');
}

static void json_field_string(json_writer_t *writer, const char *key, const char *text)
{
    json_key(writer, key);
    json_string(writer, text);
}

static void json_field_number(json_writer_t *writer, const char *key, long value)
{
    json_key(writer, key);
    json_number(writer, value);
}

static void json_field_bool(json_writer_t *writer, const char *key, bool value)
{
    json_key(writer, key);
    json_put(writer, value ? "true" : "false");
}

static void json_field_names(json_writer_t *writer, const char *key, const char *const *names, size_t count,
                             uint32_t bits)
{
    json_key(writer, key);
    json_put_char(writer, '[');
    for (size_t i = 0; i < count && !writer->truncated; i++) {
        if ((bits & (1UL << i)) != 0) {
            json_put(writer, "%s\"%s\"", (writer->text[writer->used - 1] == '[') ? "" : ",", names[i]);
        }
    }
    json_put_char(writer, ']');
}

static void json_field_classic_roles(json_writer_t *writer, const char *key, uint32_t roles)
{
    json_key(writer, key);
    json_put_char(writer, '[');
    for (size_t i = 0; i < COUNT_OF(s_classic_roles) && !writer->truncated; i++) {
        if ((roles & s_classic_roles[i].role) != 0) {
            json_put(writer, "%s\"%s\"", (writer->text[writer->used - 1] == '[') ? "" : ",", s_classic_roles[i].name);
        }
    }
    json_put_char(writer, ']');
}

static void json_field_rssi(json_writer_t *writer, int8_t rssi)
{
    if (rssi == INT8_MIN) {
        json_key(writer, "rssi");
        json_put(writer, "null");
    } else {
        json_field_number(writer, "rssi", rssi);
    }
}

static void json_field_codec(json_writer_t *writer, uint32_t fourcc)
{
    char text[5] = {(char)(fourcc & 0xff), (char)((fourcc >> 8) & 0xff), (char)((fourcc >> 16) & 0xff),
                    (char)((fourcc >> 24) & 0xff), '\0'};
    for (size_t i = 0; i < 4; i++) {
        if ((uint8_t)text[i] < 0x20 || (uint8_t)text[i] > 0x7e) {
            text[i] = '?';
        }
    }
    json_field_string(writer, "codec", text);
}

static void mask_call_uri(const char *src, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }

    size_t digits = 0;
    char tail[CALL_URI_MASK_TAIL] = {0};

    if (src != NULL) {
        for (const char *p = src; *p != '\0'; p++) {
            if (*p >= '0' && *p <= '9') {
                tail[digits % CALL_URI_MASK_TAIL] = *p;
                digits++;
            }
        }
    }

    size_t visible = 0;
    if (digits > CALL_URI_MASK_HIDE) {
        visible = digits - CALL_URI_MASK_HIDE;
        if (visible > CALL_URI_MASK_TAIL) {
            visible = CALL_URI_MASK_TAIL;
        }
    }

    char masked[sizeof(CALL_URI_MASK_PREFIX) + CALL_URI_MASK_TAIL] = CALL_URI_MASK_PREFIX;
    size_t prefix_len = sizeof(CALL_URI_MASK_PREFIX) - 1;
    for (size_t i = 0; i < visible; i++) {
        masked[prefix_len + i] = tail[(digits - visible + i) % CALL_URI_MASK_TAIL];
    }
    masked[prefix_len + visible] = '\0';
    strlcpy(dst, masked, dst_size);
}

/* Writes the fields of one event after its name; false when the event is not kept. */
static bool describe_event(json_writer_t *writer, uint16_t event, const void *payload, size_t size)
{
    switch (event) {
        case ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE: {
            const esp_bt_service_audio_profile_state_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_classic_roles(writer, "profiles", p->role);
            json_field_string(writer, "state", name_at(s_profile_state, COUNT_OF(s_profile_state), p->state));
            json_field_string(writer, "addr", p->addr);
            json_field_number(writer, "reason", p->reason);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE: {
            const esp_bt_service_audio_le_peer_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_string(writer, "state", name_at(s_le_peer_state, COUNT_OF(s_le_peer_state), p->state));
            json_field_string(writer, "addr", p->addr);
            json_field_number(writer, "reason", p->reason);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED:
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED: {
            const esp_bt_service_audio_stream_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_string(writer, "stream", name_at(s_stream, COUNT_OF(s_stream), p->stream));
            json_field_number(writer, "profile", p->profile);
            json_field_number(writer, "context", p->context);
            json_field_codec(writer, p->codec);
            json_field_number(writer, "sample_rate", p->sample_rate);
            json_field_number(writer, "channels", p->channels);
            json_field_number(writer, "locations", p->locations);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_DEVICE_FOUND: {
            const esp_bt_service_device_found_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_names(writer, "tech", s_tech_names, COUNT_OF(s_tech_names), p->tech);
            json_field_string(writer, "addr", p->addr);
            json_field_string(writer, "name", p->name);
            json_field_rssi(writer, p->rssi);
            json_field_number(writer, "addr_type", p->addr_type);
            json_field_number(writer, "class", p->cod);
            if (p->le_audio.is_le_audio) {
                json_field_bool(writer, "le_audio", true);
                if (p->le_audio.broadcast_name[0] != '\0') {
                    json_field_string(writer, "broadcast_name", p->le_audio.broadcast_name);
                }
                if (p->le_audio.broadcast_id != ESP_BT_SERVICE_BROADCAST_ID_INVALID) {
                    json_field_number(writer, "broadcast_id", (long)p->le_audio.broadcast_id);
                }
            }
            return true;
        }
        case ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED: {
            const esp_bt_service_discovery_stopped_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_names(writer, "tech", s_tech_names, COUNT_OF(s_tech_names), p->tech);
            json_field_number(writer, "error", p->reason);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_PEER_CONNECTED:
        case ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED: {
            const esp_bt_service_peer_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_names(writer, "tech", s_tech_names, COUNT_OF(s_tech_names), p->tech);
            json_field_string(writer, "addr", p->addr);
            json_field_classic_roles(writer, "profiles", p->roles);
            json_field_number(writer, "error", p->reason);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD: {
            const esp_bt_service_audio_media_cmd_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_string(writer, "cmd", name_at(s_media_cmd, COUNT_OF(s_media_cmd), p->cmd));
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS: {
            const esp_bt_service_audio_playback_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "change", p->event);
            json_field_string(writer, "status", name_at(s_playback_status, COUNT_OF(s_playback_status), p->status));
            json_field_number(writer, "position_ms", p->position_ms);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA: {
            const esp_bt_service_audio_metadata_payload_t *p = payload;
            char value[METADATA_TEXT_MAX];
            if (size != sizeof(*p)) {
                return false;
            }
            strlcpy(value, p->value, sizeof(value));
            json_field_number(writer, "type", p->type);
            json_field_string(writer, "value", value);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME: {
            const esp_bt_service_audio_volume_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "context", p->context);
            json_field_bool(writer, "mute", p->mute);
            json_field_number(writer, "volume", p->volume);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP: {
            const esp_bt_service_audio_volume_step_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "context", p->context);
            json_field_bool(writer, "up", p->up);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE: {
            const esp_bt_service_audio_call_payload_t *p = payload;
            char uri[sizeof(CALL_URI_MASK_PREFIX) + CALL_URI_MASK_TAIL];
            if (size != sizeof(*p)) {
                return false;
            }
            mask_call_uri(p->uri, uri, sizeof(uri));
            json_field_string(writer, "tech", name_at(s_audio_tech, COUNT_OF(s_audio_tech), p->tech));
            json_field_number(writer, "index", p->index);
            json_field_number(writer, "direction", p->direction);
            json_field_string(writer, "state", name_at(s_call_state, COUNT_OF(s_call_state), p->state));
            json_field_string(writer, "uri", uri);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS: {
            const esp_bt_service_audio_tel_status_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_string(writer, "type", name_at(s_tel_type, COUNT_OF(s_tel_type), p->type));
            json_field_number(writer, "battery", p->battery);
            json_field_number(writer, "signal", p->signal);
            json_field_bool(writer, "active", p->active);
            json_field_string(writer, "operator", p->operator);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY: {
            const esp_bt_service_audio_le_service_discovery_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "conn_handle", p->conn_handle);
            json_field_string(writer, "state", name_at(s_le_disc_state, COUNT_OF(s_le_disc_state), p->state));
            json_field_number(writer, "status", p->status);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY: {
            const esp_bt_service_audio_le_remote_capability_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "conn_handle", p->conn_handle);
            json_field_number(writer, "capability", p->capability);
            json_field_string(writer, "state", name_at(s_le_cap_state, COUNT_OF(s_le_cap_state), p->state));
            json_field_number(writer, "status", p->status);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE: {
            const esp_bt_service_audio_le_remote_capabilities_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "conn_handle", p->conn_handle);
            json_field_number(writer, "available", (long)p->available);
            json_field_number(writer, "tmap_role", (long)p->tmap_role_mask);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST:
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST:
            return size == 0;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED: {
            const esp_bt_service_audio_le_unicast_rejected_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_number(writer, "conn_handle", p->conn_handle);
            json_field_number(writer, "reason", p->reason);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE: {
            const esp_bt_service_audio_mic_mute_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_string(writer, "mute", name_at(s_mic_mute, COUNT_OF(s_mic_mute), p->mute));
            return true;
        }
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
        case ESP_BT_SERVICE_EVENT_PAN_STATE: {
            const esp_bt_service_pan_state_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_string(writer, "state", name_at(s_pan_state, COUNT_OF(s_pan_state), p->state));
            json_field_number(writer, "error", p->reason);
            return true;
        }
        case ESP_BT_SERVICE_EVENT_PAN_LINK: {
            const esp_bt_service_pan_link_payload_t *p = payload;
            if (size != sizeof(*p)) {
                return false;
            }
            json_field_bool(writer, "opened", p->opened);
            json_field_bool(writer, "rejected", p->rejected);
            json_field_number(writer, "handle", p->handle);
            json_field_names(writer, "local_role", s_pan_role_names, COUNT_OF(s_pan_role_names), p->local_role);
            json_field_names(writer, "peer_role", s_pan_role_names, COUNT_OF(s_pan_role_names), p->peer_role);
            json_field_string(writer, "addr", p->addr);
            json_field_number(writer, "error", p->status);
            return true;
        }
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
        /* Congestion, dropped packets and phonebook entries are not kept for a model. */
        default:
            return false;
    }
}

static void on_service_event(esp_bt_service_t *service, uint16_t event, const void *payload, size_t size)
{
    bt_service_mcp_t *mcp = service->mcp;
    const char *name = NULL;

    if (mcp == NULL || (size != 0 && payload == NULL) ||
        esp_service_get_event_name(ESP_SERVICE_BASE(service), event, &name) != ESP_OK) {
        return;
    }
    char text[EVENT_TEXT_MAX];
    json_writer_t writer = {.text = text, .size = sizeof(text)};
    json_put_char(&writer, '{');
    json_field_string(&writer, "event", name);
    if (!describe_event(&writer, event, payload, size)) {
        return;
    }
    json_put_char(&writer, '}');
    if (writer.truncated) {
        /* Escaped fields or long metadata can exhaust EVENT_TEXT_MAX; keep the event name only. */
        snprintf(text, sizeof(text), "{\"event\":\"%s\"}", name);
    } else {
        text[writer.used] = '\0';
    }

    xSemaphoreTake(mcp->lock, portMAX_DELAY);
    if (mcp->count == EVENT_MAX) {
        mcp->oldest = (mcp->oldest + 1) % EVENT_MAX;
        mcp->count--;
    }
    strlcpy(mcp->text[(mcp->oldest + mcp->count) % EVENT_MAX], text, EVENT_TEXT_MAX);
    mcp->count++;
    xSemaphoreGive(mcp->lock);
}

void bt_service_mcp_init(esp_bt_service_t *service)
{
    bt_service_mcp_t *mcp = calloc(1, sizeof(*mcp));

    service->mcp = NULL;
    service->observe = NULL;
    if (mcp == NULL) {
        ESP_LOGW(TAG, "Init failed: no mem for the event journal; esp_bt_service_get_events stays empty");
        return;
    }
    mcp->lock = xSemaphoreCreateMutex();
    if (mcp->lock == NULL) {
        ESP_LOGW(TAG, "Init failed: no mem for the journal lock; esp_bt_service_get_events stays empty");
        free(mcp);
        return;
    }
    service->mcp = mcp;
    service->observe = on_service_event;
}

void bt_service_mcp_deinit(esp_bt_service_t *service)
{
    bt_service_mcp_t *mcp = service->mcp;

    service->observe = NULL;
    service->mcp = NULL;
    if (mcp != NULL) {
        vSemaphoreDelete(mcp->lock);
        free(mcp->schema);
        free(mcp);
    }
}

static const char *tool_schema(esp_bt_service_t *service)
{
    bt_service_mcp_t *mcp = service->mcp;

    if (mcp == NULL) {
        return NULL;
    }
    xSemaphoreTake(mcp->lock, portMAX_DELAY);
    if (mcp->schema == NULL) {
        cJSON *tools = cJSON_Parse((const char *)esp_bt_service_mcp_json_start);
        bool ok = (tools != NULL) && cJSON_IsArray(tools);
#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
        ok = ok && append_fragment(tools, esp_bt_service_mcp_dial_json_start);
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
        ok = ok && append_fragment(tools, esp_bt_service_mcp_pan_json_start);
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
        ok = ok && append_fragment(tools, esp_bt_service_mcp_le_audio_json_start);
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */
        if (ok) {
            mcp->schema = cJSON_PrintUnformatted(tools);
        }
        cJSON_Delete(tools);
    }
    const char *schema = mcp->schema;
    xSemaphoreGive(mcp->lock);
    return schema;
}

/* ── Argument helpers ─────────────────────────────────────── */

/* An absent technology keeps the value the caller passed in. */
static bool tech_arg(const cJSON *args, esp_bt_service_tech_t *tech)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, "tech");

    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsString(item)) {
        return false;
    }
    if (strcmp(item->valuestring, "classic") == 0) {
        *tech = ESP_BT_SERVICE_TECH_CLASSIC;
    } else if (strcmp(item->valuestring, "le") == 0) {
        *tech = ESP_BT_SERVICE_TECH_LE;
    } else if (strcmp(item->valuestring, "all") == 0) {
        *tech = ESP_BT_SERVICE_TECH_ALL;
    } else {
        return false;
    }
    return true;
}

/* An absent number keeps the value the caller passed in. */
static bool uint_arg(const cJSON *args, const char *name, uint32_t max, uint32_t *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, name);

    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > max ||
        (double)(uint32_t)item->valuedouble != item->valuedouble) {
        return false;
    }
    *value = (uint32_t)item->valuedouble;
    return true;
}

/* An absent flag keeps the value the caller passed in. */
static bool bool_arg(const cJSON *args, const char *name, bool *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, name);

    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsBool(item)) {
        return false;
    }
    *value = cJSON_IsTrue(item);
    return true;
}

static const char *string_arg(const cJSON *args, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, name);

    return (cJSON_IsString(item) && item->valuestring[0] != '\0') ? item->valuestring : NULL;
}

/* An absent list selects the profiles of the setup, limited to those esp_bt_audio connects. */
static bool roles_arg(const cJSON *args, esp_bt_service_t *service, uint32_t *roles)
{
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(args, "roles");
    const cJSON *item = NULL;
    uint32_t mask = 0;

    *roles = bt_service_classic_roles(service) & CLASSIC_CONNECT_ROLES;
    if (list == NULL) {
        return true;
    }
    if (!cJSON_IsArray(list)) {
        return false;
    }
    cJSON_ArrayForEach(item, list)
    {
        bool found = false;
        if (!cJSON_IsString(item)) {
            return false;
        }
        for (size_t i = 0; i < COUNT_OF(s_classic_roles); i++) {
            /* Only a profile esp_bt_audio connects is accepted; AVRCP follows A2DP. */
            if ((s_classic_roles[i].role & CLASSIC_CONNECT_ROLES) &&
                strcasecmp(item->valuestring, s_classic_roles[i].name) == 0) {
                mask |= s_classic_roles[i].role;
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    *roles = mask;
    return true;
}

/* ── Tools ────────────────────────────────────────────────── */

typedef esp_err_t (*tool_fn_t)(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size);

static esp_err_t tool_get_status(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    esp_bt_service_status_t status;
    esp_err_t ret = esp_bt_service_get_status(service, &status);
    if (ret != ESP_OK) {
        return ret;
    }
    const char *state = NULL;
    ret = esp_service_state_to_str(status.state, &state);
    if (ret != ESP_OK) {
        return ret;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    bool ok = add_bool(root, "ok", true) && add_string(root, "state", state) && add_string(root, "host_mode", (status.host_mode == ESP_BT_SERVICE_HOST_OWNED) ? "owned" : "external") && add_string(root, "host_state", name_at(s_hub_state, COUNT_OF(s_hub_state), status.host_state)) && add_bool(root, "connectable", status.connectable) && add_bool(root, "discoverable", status.discoverable) && add_names(root, "modules", s_module_names, COUNT_OF(s_module_names), status.modules_up) && add_names(root, "discovering", s_tech_names, COUNT_OF(s_tech_names), status.discovering) && add_number(root, "devices", status.devices);
    ret = ok ? write_json(root, result, result_size) : ESP_ERR_NO_MEM;
    cJSON_Delete(root);
    return ret;
}

static esp_err_t tool_get_devices(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    esp_bt_service_device_info_t *devices = malloc(sizeof(*devices) * ESP_BT_SERVICE_MAX_DEVICES);
    if (devices == NULL) {
        return ESP_ERR_NO_MEM;
    }
    uint16_t count = 0;
    esp_err_t ret = esp_bt_service_get_devices(service, devices, ESP_BT_SERVICE_MAX_DEVICES, &count);
    size_t used = (size_t)snprintf(result, result_size, "{\"ok\":true,\"devices\":[");
    uint16_t listed = 0;
    if (ret == ESP_OK && used >= result_size) {
        ret = ESP_ERR_NO_MEM;
    }
    for (uint16_t i = 0; ret == ESP_OK && i < count; i++) {
        const esp_bt_service_device_info_t *dev = &devices[i];
        char name[sizeof(dev->name)];
        utf8_copy(name, sizeof(name), dev->name);
        cJSON *item = cJSON_CreateObject();
        char *text = NULL;
        if (item != NULL && add_string(item, "addr", dev->addr) && add_string(item, "name", name) &&
            add_rssi(item, dev->rssi) && add_number(item, "addr_type", dev->addr_type) &&
            add_number(item, "class", dev->cod) &&
            add_names(item, "tech", s_tech_names, COUNT_OF(s_tech_names), dev->tech) &&
            add_bool(item, "connected", dev->connected)) {
            bool ok = true;
            if (dev->le_audio.is_le_audio) {
                ok = add_bool(item, "le_audio", true)
                     && add_bool(item, "pacs", dev->le_audio.pacs_included)
                     && add_bool(item, "bass", dev->le_audio.bass_included)
                     && add_number(item, "tmap_role", dev->le_audio.tmap_role);
                if (ok && dev->le_audio.broadcast_id != ESP_BT_SERVICE_BROADCAST_ID_INVALID) {
                    ok = add_number(item, "broadcast_id", dev->le_audio.broadcast_id);
                }
                if (ok && dev->le_audio.broadcast_name[0] != '\0') {
                    char broadcast_name[sizeof(dev->le_audio.broadcast_name)];
                    utf8_copy(broadcast_name, sizeof(broadcast_name), dev->le_audio.broadcast_name);
                    ok = add_string(item, "broadcast_name", broadcast_name);
                }
            }
            if (ok) {
                text = cJSON_PrintUnformatted(item);
            }
        }
        cJSON_Delete(item);
        /* Whatever does not fit any more is left out and reported as truncated. */
        if (text == NULL) {
            ret = ESP_ERR_NO_MEM;
            break;
        }
        size_t need = strlen(text) + LIST_TAIL_MAX;
        if (used + need >= result_size) {
            cJSON_free(text);
            break;
        }
        append_text(result, result_size, &used, (listed > 0) ? "," : "");
        append_text(result, result_size, &used, text);
        cJSON_free(text);
        listed++;
    }
    if (ret == ESP_OK) {
        char tail[LIST_TAIL_MAX];
        snprintf(tail, sizeof(tail), "],\"truncated\":%s}", (listed < count) ? "true" : "false");
        if (!append_text(result, result_size, &used, tail)) {
            ret = ESP_ERR_NO_MEM;
        }
    }
    free(devices);
    return ret;
}

static esp_err_t tool_get_events(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    bt_service_mcp_t *mcp = service->mcp;
    size_t used = (size_t)snprintf(result, result_size, "{\"ok\":true,\"events\":[");
    uint16_t taken = 0;

    if (used >= result_size) {
        return ESP_ERR_NO_MEM;
    }
    uint8_t left = 0;
    if (mcp != NULL) {
        xSemaphoreTake(mcp->lock, portMAX_DELAY);
        while (mcp->count > 0 && used + strlen(mcp->text[mcp->oldest]) + LIST_TAIL_MAX < result_size) {
            append_text(result, result_size, &used, (taken > 0) ? "," : "");
            append_text(result, result_size, &used, mcp->text[mcp->oldest]);
            mcp->oldest = (mcp->oldest + 1) % EVENT_MAX;
            mcp->count--;
            taken++;
        }
        left = mcp->count;
        xSemaphoreGive(mcp->lock);
    }
    char tail[LIST_TAIL_MAX];
    snprintf(tail, sizeof(tail), "],\"remaining\":%u}", (unsigned)left);
    return append_text(result, result_size, &used, tail) ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t tool_start_discovery(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    esp_bt_service_discovery_params_t params = ESP_BT_SERVICE_DISCOVERY_PARAMS_DEFAULT();

    if (!tech_arg(args, &params.tech) ||
        !uint_arg(args, "timeout_ms", ESP_BT_SERVICE_DISCOVERY_MAX_MS, &params.timeout_ms)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_start_discovery(service, &params);
}

static esp_err_t tool_stop_discovery(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    esp_bt_service_tech_t tech = ESP_BT_SERVICE_TECH_ALL;

    if (!tech_arg(args, &tech)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_stop_discovery(service, tech);
}

static esp_err_t tool_set_visibility(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    esp_bt_service_status_t status;
    esp_err_t ret = esp_bt_service_get_status(service, &status);
    if (ret != ESP_OK) {
        return ret;
    }
    bool connectable = status.connectable;
    bool discoverable = status.discoverable;
    if (!bool_arg(args, "connectable", &connectable) || !bool_arg(args, "discoverable", &discoverable)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_set_visibility(service, connectable, discoverable);
}

static esp_err_t tool_audio_connect(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    const char *addr = string_arg(args, "addr");
    esp_bt_service_tech_t tech = ESP_BT_SERVICE_TECH_CLASSIC;
    uint32_t addr_type = 0;
    uint32_t timeout_ms = 0;
    uint32_t roles = 0;

    if (addr == NULL || !tech_arg(args, &tech) || tech == ESP_BT_SERVICE_TECH_ALL ||
        !uint_arg(args, "addr_type", 1, &addr_type) || !uint_arg(args, "timeout_ms", UINT32_MAX, &timeout_ms) ||
        !roles_arg(args, service, &roles)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tech == ESP_BT_SERVICE_TECH_LE) {
        return esp_bt_service_audio_connect_le(service, addr, (uint8_t)addr_type, timeout_ms);
    }
    return esp_bt_service_audio_connect_classic(service, addr, roles);
}

static esp_err_t tool_audio_disconnect(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    const char *addr = string_arg(args, "addr");
    esp_bt_service_tech_t tech = ESP_BT_SERVICE_TECH_CLASSIC;
    uint32_t roles = 0;

    if (addr == NULL || !tech_arg(args, &tech) || tech == ESP_BT_SERVICE_TECH_ALL ||
        !roles_arg(args, service, &roles)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tech == ESP_BT_SERVICE_TECH_LE) {
        return esp_bt_service_audio_disconnect_le(service, addr);
    }
    return esp_bt_service_audio_disconnect_classic(service, addr, roles);
}

static esp_err_t tool_audio_playback(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    const char *cmd = string_arg(args, "cmd");

    if (cmd == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < COUNT_OF(s_media_commands); i++) {
        if (strcmp(cmd, s_media_commands[i].name) == 0) {
            return esp_bt_service_audio_playback_cmd(service, s_media_commands[i].cmd);
        }
    }
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t tool_audio_request_metadata(esp_bt_service_t *service, const cJSON *args, char *result,
                                             size_t result_size)
{
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(args, "fields");
    const cJSON *item = NULL;
    uint32_t mask = 0;

    if (list == NULL) {
        return esp_bt_service_audio_request_metadata(service, METADATA_DEFAULT_MASK);
    }
    if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON_ArrayForEach(item, list)
    {
        bool found = false;
        if (!cJSON_IsString(item)) {
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < COUNT_OF(s_metadata_fields); i++) {
            if (strcasecmp(item->valuestring, s_metadata_fields[i].name) == 0) {
                mask |= s_metadata_fields[i].bit;
                found = true;
            }
        }
        if (!found) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    return esp_bt_service_audio_request_metadata(service, mask);
}

static esp_err_t tool_audio_set_volume(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    uint32_t volume = 0;

    if (cJSON_GetObjectItemCaseSensitive(args, "volume") == NULL || !uint_arg(args, "volume", VOLUME_MAX, &volume)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_audio_set_volume(service, volume);
}

static esp_err_t tool_audio_step_volume(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    bool up = false;

    if (cJSON_GetObjectItemCaseSensitive(args, "up") == NULL || !bool_arg(args, "up", &up)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_audio_step_volume(service, up);
}

static esp_err_t tool_audio_answer_call(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    uint32_t index = 0;

    if (!uint_arg(args, "index", UINT8_MAX, &index)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_audio_answer_call(service, (uint8_t)index);
}

static esp_err_t tool_audio_reject_call(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    uint32_t index = 0;

    if (!uint_arg(args, "index", UINT8_MAX, &index)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_audio_reject_call(service, (uint8_t)index);
}

#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
static esp_err_t tool_audio_dial(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, "number");

    if (item != NULL && !cJSON_IsString(item)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Without a number the audio module redials. */
    const char *number = (item != NULL && item->valuestring[0] != '\0') ? item->valuestring : NULL;
    return esp_bt_service_audio_dial(service, number);
}
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
static esp_err_t tool_pan_get_status(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;
    esp_bt_pan_stats_t stats = {0};
    esp_err_t ret = esp_bt_service_pan_get_state(service, &state);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_bt_service_pan_get_stats(service, &stats);
    if (ret != ESP_OK) {
        return ret;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    bool ok = add_bool(root, "ok", true) && add_string(root, "state", name_at(s_pan_state, COUNT_OF(s_pan_state), state)) && add_number(root, "dropped_rx_packets", stats.dropped_rx_packets) && add_number(root, "dropped_control_events", stats.dropped_control_events) && add_number(root, "rejected_links", stats.rejected_links);
    ret = ok ? write_json(root, result, result_size) : ESP_ERR_NO_MEM;
    cJSON_Delete(root);
    return ret;
}

/* An absent role keeps the value the caller passed in. */
static bool pan_role_arg(const cJSON *args, const char *name, esp_pan_role_t *role)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, name);

    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsString(item)) {
        return false;
    }
    for (size_t i = 0; i < COUNT_OF(s_pan_role_names); i++) {
        if (strcmp(item->valuestring, s_pan_role_names[i]) == 0) {
            *role = (esp_pan_role_t)(1U << i);
            return true;
        }
    }
    return false;
}

static esp_err_t tool_pan_connect(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    const char *addr = string_arg(args, "addr");
    esp_pan_role_t local_role = ESP_PAN_ROLE_PANU;
    esp_pan_role_t peer_role = ESP_PAN_ROLE_NAP;

    if (addr == NULL || !pan_role_arg(args, "local_role", &local_role) ||
        !pan_role_arg(args, "peer_role", &peer_role)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_pan_connect(service, addr, local_role, peer_role);
}

static esp_err_t tool_pan_disconnect(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    uint32_t handle = 0;

    if (cJSON_GetObjectItemCaseSensitive(args, "handle") == NULL || !uint_arg(args, "handle", UINT16_MAX, &handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_pan_disconnect(service, (uint16_t)handle);
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
static esp_err_t tool_audio_le_unicast_start(esp_bt_service_t *service, const cJSON *args, char *result,
                                             size_t result_size)
{
    return esp_bt_service_audio_le_unicast_start(service);
}

static esp_err_t tool_audio_le_unicast_stop(esp_bt_service_t *service, const cJSON *args, char *result,
                                            size_t result_size)
{
    return esp_bt_service_audio_le_unicast_stop(service);
}

static esp_err_t tool_audio_le_broadcast_source_start(esp_bt_service_t *service, const cJSON *args, char *result,
                                                      size_t result_size)
{
    return esp_bt_service_audio_le_broadcast_source_start(service);
}

static esp_err_t tool_audio_le_broadcast_source_stop(esp_bt_service_t *service, const cJSON *args, char *result,
                                                     size_t result_size)
{
    return esp_bt_service_audio_le_broadcast_source_stop(service);
}

static esp_err_t tool_audio_le_broadcast_sync(esp_bt_service_t *service, const cJSON *args, char *result,
                                              size_t result_size)
{
    esp_bt_service_audio_le_broadcast_sync_cfg_t cfg = ESP_BT_SERVICE_AUDIO_LE_BROADCAST_SYNC_CFG_DEFAULT();
    const cJSON *name_item = cJSON_GetObjectItemCaseSensitive(args, "broadcast_name");
    const cJSON *code_item = cJSON_GetObjectItemCaseSensitive(args, "broadcast_code");

    if (name_item != NULL) {
        if (!cJSON_IsString(name_item)) {
            return ESP_ERR_INVALID_ARG;
        }
        cfg.broadcast_name = (name_item->valuestring[0] != '\0') ? name_item->valuestring : NULL;
    }
    if (code_item != NULL) {
        if (!cJSON_IsString(code_item) || strlen(code_item->valuestring) > sizeof(cfg.broadcast_code)) {
            return ESP_ERR_INVALID_ARG;
        }
        if (code_item->valuestring[0] != '\0') {
            cfg.encrypted = true;
            memcpy(cfg.broadcast_code, code_item->valuestring, strlen(code_item->valuestring));
        }
    }
    if (!uint_arg(args, "bis_sync", UINT32_MAX, &cfg.bis_sync)
        || !uint_arg(args, "timeout_ms", UINT32_MAX, &cfg.timeout_ms)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_bt_service_audio_le_broadcast_sync(service, &cfg);
}

static esp_err_t tool_audio_le_broadcast_sync_stop(esp_bt_service_t *service, const cJSON *args, char *result,
                                                   size_t result_size)
{
    return esp_bt_service_audio_le_broadcast_sync_stop(service);
}

static esp_err_t tool_audio_mic_mute(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, "mute");

    if (item != NULL) {
        bool mute = false;
        if (!bool_arg(args, "mute", &mute)) {
            return ESP_ERR_INVALID_ARG;
        }
        return esp_bt_service_audio_mic_set_mute(service, mute);
    }

    esp_bt_audio_mic_mute_state_t state = ESP_BT_AUDIO_MIC_UNMUTED;
    esp_err_t ret = esp_bt_service_audio_mic_get_mute(service, &state);
    if (ret != ESP_OK) {
        return ret;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    bool ok = add_bool(root, "ok", true) && add_string(root, "mute", name_at(s_mic_mute, COUNT_OF(s_mic_mute), state));
    ret = ok ? write_json(root, result, result_size) : ESP_ERR_NO_MEM;
    cJSON_Delete(root);
    return ret;
}
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */

static esp_err_t tool_start(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    return esp_service_start(ESP_SERVICE_BASE(service));
}

static esp_err_t tool_stop(esp_bt_service_t *service, const cJSON *args, char *result, size_t result_size)
{
    return esp_service_stop(ESP_SERVICE_BASE(service));
}

static const struct {
    const char *name;
    tool_fn_t   run;
} s_tools[] = {
    {"esp_bt_service_get_status", tool_get_status},
    {"esp_bt_service_start", tool_start},
    {"esp_bt_service_stop", tool_stop},
    {"esp_bt_service_get_devices", tool_get_devices},
    {"esp_bt_service_start_discovery", tool_start_discovery},
    {"esp_bt_service_stop_discovery", tool_stop_discovery},
    {"esp_bt_service_set_visibility", tool_set_visibility},
    {"esp_bt_service_get_events", tool_get_events},
    {"esp_bt_service_audio_connect", tool_audio_connect},
    {"esp_bt_service_audio_disconnect", tool_audio_disconnect},
    {"esp_bt_service_audio_playback", tool_audio_playback},
    {"esp_bt_service_audio_request_metadata", tool_audio_request_metadata},
    {"esp_bt_service_audio_set_volume", tool_audio_set_volume},
    {"esp_bt_service_audio_step_volume", tool_audio_step_volume},
    {"esp_bt_service_audio_answer_call", tool_audio_answer_call},
    {"esp_bt_service_audio_reject_call", tool_audio_reject_call},
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
    {"esp_bt_service_audio_le_unicast_start", tool_audio_le_unicast_start},
    {"esp_bt_service_audio_le_unicast_stop", tool_audio_le_unicast_stop},
    {"esp_bt_service_audio_le_broadcast_source_start", tool_audio_le_broadcast_source_start},
    {"esp_bt_service_audio_le_broadcast_source_stop", tool_audio_le_broadcast_source_stop},
    {"esp_bt_service_audio_le_broadcast_sync", tool_audio_le_broadcast_sync},
    {"esp_bt_service_audio_le_broadcast_sync_stop", tool_audio_le_broadcast_sync_stop},
    {"esp_bt_service_audio_mic_mute", tool_audio_mic_mute},
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */
#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
    {"esp_bt_service_audio_dial", tool_audio_dial},
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    {"esp_bt_service_pan_get_status", tool_pan_get_status},
    {"esp_bt_service_pan_connect", tool_pan_connect},
    {"esp_bt_service_pan_disconnect", tool_pan_disconnect},
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
};

#if BT_SERVICE_MCP_FRAGMENTS
/* Appends the tools of one embedded fragment to `tools`; every fragment is a JSON array. */
static bool append_fragment(cJSON *tools, const uint8_t *text)
{
    cJSON *part = cJSON_Parse((const char *)text);
    cJSON *tool = NULL;

    if (part == NULL) {
        return false;
    }
    if (cJSON_IsArray(part)) {
        while ((tool = cJSON_DetachItemFromArray(part, 0)) != NULL) {
            cJSON_AddItemToArray(tools, tool);
        }
    } else {
        cJSON_AddItemToArray(tools, part);
        part = NULL;
    }
    cJSON_Delete(part);
    return true;
}
#endif  /* BT_SERVICE_MCP_FRAGMENTS */

esp_err_t esp_bt_service_mcp_schema_get(esp_bt_service_t *service, const char **out_schema)
{
    if (service == NULL || out_schema == NULL) {
        ESP_LOGE(TAG, "Schema get failed: service or out_schema is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    const char *schema = tool_schema(service);
    if (schema == NULL) {
        ESP_LOGE(TAG, "Schema get failed: the tool descriptions could not be combined");
        return ESP_ERR_NO_MEM;
    }
    *out_schema = schema;
    return ESP_OK;
}

esp_err_t esp_bt_service_tool_invoke(esp_service_t *base, const esp_service_tool_t *tool, const char *args,
                                     char *result, size_t result_size)
{
    esp_bt_service_t *service = (esp_bt_service_t *)base;
    if (service == NULL || tool == NULL || tool->name == NULL || result == NULL || result_size == 0) {
        ESP_LOGE(TAG, "Tool invoke failed: service, tool or result is NULL, or the result buffer is empty");
        return ESP_ERR_INVALID_ARG;
    }
    result[0] = '\0';
    tool_fn_t run = NULL;
    for (size_t i = 0; i < COUNT_OF(s_tools); i++) {
        if (strcmp(tool->name, s_tools[i].name) == 0) {
            run = s_tools[i].run;
            break;
        }
    }
    if (run == NULL) {
        ESP_LOGW(TAG, "Tool invoke failed: '%s' is not a tool of this build", tool->name);
        write_outcome(tool->name, ESP_ERR_NOT_SUPPORTED, result, result_size);
        return ESP_ERR_NOT_SUPPORTED;
    }

    const char *json = (args != NULL && args[0] != '\0') ? args : "{}";
    cJSON *root = cJSON_Parse(json);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        ESP_LOGW(TAG, "Tool invoke '%s' failed: the arguments are not a JSON object", tool->name);
        write_outcome(tool->name, ESP_ERR_INVALID_ARG, result, result_size);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = run(service, root, result, result_size);
    cJSON_Delete(root);

    if (ret != ESP_OK || result[0] == '\0') {
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Tool invoke '%s' failed: %s", tool->name, esp_err_to_name(ret));
        }
        esp_err_t written = write_outcome(tool->name, ret, result, result_size);
        if (ret == ESP_OK) {
            ret = written;
        }
    }
    return ret;
}
