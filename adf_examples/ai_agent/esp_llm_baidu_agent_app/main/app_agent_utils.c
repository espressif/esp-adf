/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "cJSON.h"
#include "esp_llm_baidu.h"
#include "esp_log.h"
#include "esp_player_service_playback.h"

#include "app_agent_utils.h"

static const char *TAG = "APP_AGENT_UTILS";

#define VOLUME_STEP  10
#define VOLUME_MIN   0
#define VOLUME_MAX   100

typedef enum {
    VOLUME_OP_NONE = 0,
    VOLUME_OP_UP,
    VOLUME_OP_DOWN,
    VOLUME_OP_SET,
} volume_op_t;

typedef struct {
    volume_op_t op;
    int         value;
} volume_cmd_t;

static bool parse_json_volume(const cJSON *value, int *out_volume)
{
    if (out_volume == NULL) {
        return false;
    }
    if (cJSON_IsNumber(value)) {
        *out_volume = value->valueint;
        return true;
    }
    if (!cJSON_IsString(value) || value->valuestring == NULL) {
        return false;
    }
    char *end = NULL;
    long parsed = strtol(value->valuestring, &end, 10);
    if (end == value->valuestring || end == NULL || *end != '\0') {
        return false;
    }
    *out_volume = (int)parsed;
    return true;
}

static bool parse_volume_command(const char *json_str, size_t json_len, volume_cmd_t *out_cmd)
{
    if (json_str == NULL || json_len == 0 || out_cmd == NULL) {
        return false;
    }
    *out_cmd = (volume_cmd_t) {.op = VOLUME_OP_NONE, .value = -1};

    cJSON *root = cJSON_ParseWithLength(json_str, json_len);
    if (root == NULL) {
        ESP_LOGW(TAG, "Parse volume adjust: invalid JSON");
        return false;
    }

    bool ok = false;
    do {
        cJSON *content = cJSON_GetObjectItem(root, "content");
        if (!cJSON_IsObject(content)) {
            break;
        }
        cJSON *func = cJSON_GetObjectItem(content, "function_name");
        if (!cJSON_IsString(func) || strcmp(func->valuestring, "adjust_volume") != 0) {
            break;
        }
        cJSON *plist = cJSON_GetObjectItem(content, "parameter_list");
        if (!cJSON_IsArray(plist)) {
            break;
        }

        const char *mode_str = NULL;
        int volume_value = -1;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, plist) {
            cJSON *mode = cJSON_GetObjectItem(item, "mode");
            if (cJSON_IsString(mode)) {
                mode_str = mode->valuestring;
            }
            cJSON *value = cJSON_GetObjectItem(item, "value");
            int parsed_volume = -1;
            if (parse_json_volume(value, &parsed_volume)) {
                volume_value = parsed_volume;
            }
        }
        if (mode_str == NULL) {
            break;
        }
        if (strcmp(mode_str, "up") == 0) {
            out_cmd->op = VOLUME_OP_UP;
            ok = true;
        } else if (strcmp(mode_str, "down") == 0) {
            out_cmd->op = VOLUME_OP_DOWN;
            ok = true;
        } else if (strcmp(mode_str, "set") == 0) {
            if (volume_value >= VOLUME_MIN && volume_value <= VOLUME_MAX) {
                out_cmd->op = VOLUME_OP_SET;
                out_cmd->value = volume_value;
                ok = true;
            } else {
                ESP_LOGW(TAG, "Adjust volume: invalid set value %d", volume_value);
            }
        }
    } while (0);

    cJSON_Delete(root);
    return ok;
}

static int read_player_volume(esp_player_service_t *player)
{
    uint8_t vol = 0;
    esp_err_t ret = esp_player_service_get_output_volume(player, &vol);
    if (ret == ESP_OK) {
        return vol;
    }
    ESP_LOGW(TAG, "Get output volume failed: %s; fallback to %d",
             esp_err_to_name(ret), CONFIG_BAIDU_OUTPUT_VOLUME);
    return CONFIG_BAIDU_OUTPUT_VOLUME;
}

static void apply_volume(esp_llm_service_t *llm, esp_player_service_t *player,
                         int new_vol, const char *tts_fmt)
{
    if (new_vol < VOLUME_MIN) {
        new_vol = VOLUME_MIN;
    } else if (new_vol > VOLUME_MAX) {
        new_vol = VOLUME_MAX;
    }

    esp_err_t ret = esp_player_service_set_output_volume(player, (uint8_t)new_vol);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Set output volume %d failed: %s", new_vol, esp_err_to_name(ret));
        return;
    }
    ESP_LOGI(TAG, "Set volume: %d", new_vol);

    char buf[24] = {0};
    snprintf(buf, sizeof(buf), tts_fmt, new_vol);
    ret = esp_llm_baidu_send_text_to_tts(llm, buf);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Speak volume prompt failed: %s", esp_err_to_name(ret));
    }
}

void app_agent_parse_fc_volume_adjust(esp_llm_service_t *llm,
                                      esp_player_service_t *player,
                                      const char *json_str,
                                      size_t json_len)
{
    if (llm == NULL || player == NULL) {
        ESP_LOGW(TAG, "Parse volume adjust: LLM or player is NULL");
        return;
    }
    if (json_str == NULL || json_len == 0) {
        ESP_LOGW(TAG, "Parse volume adjust: json_str is empty");
        return;
    }

    volume_cmd_t cmd = {0};
    if (!parse_volume_command(json_str, json_len, &cmd)) {
        return;
    }

    switch (cmd.op) {
        case VOLUME_OP_UP:
            apply_volume(llm, player, read_player_volume(player) + VOLUME_STEP, "音量已调大到%d");
            break;
        case VOLUME_OP_DOWN:
            apply_volume(llm, player, read_player_volume(player) - VOLUME_STEP, "音量已调小到%d");
            break;
        case VOLUME_OP_SET:
            apply_volume(llm, player, cmd.value, "音量已调到%d");
            break;
        default:
            break;
    }
}
