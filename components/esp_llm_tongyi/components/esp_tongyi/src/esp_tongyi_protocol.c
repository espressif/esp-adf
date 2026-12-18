/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"

#include "esp_tongyi_protocol.h"

static const char *TAG = "TONGYI_PROTO";

#define TONGYI_JSON_STREAMING_DEFAULT  "duplex"

const char *esp_tongyi_proto_directive_name(esp_tongyi_speech_action_t directive)
{
    switch (directive) {
        case ESP_TONGYI_SPEECH_ACTION_SEND:
            return "SendSpeech";
        case ESP_TONGYI_SPEECH_ACTION_STOP:
            return "StopSpeech";
        case ESP_TONGYI_SPEECH_ACTION_CANCEL:
            return "CancelSpeech";
        case ESP_TONGYI_SPEECH_ACTION_REQUEST_TO_SPEAK:
            return "RequestToSpeak";
        case ESP_TONGYI_SPEECH_ACTION_LOCAL_RESPONDING_STARTED:
            return "LocalRespondingStarted";
        case ESP_TONGYI_SPEECH_ACTION_LOCAL_RESPONDING_ENDED:
            return "LocalRespondingEnded";
        default:
            return NULL;
    }
}

static bool json_add_string(cJSON *obj, const char *key, const char *value)
{
    return obj != NULL && key != NULL && value != NULL &&
           cJSON_AddStringToObject(obj, key, value) != NULL;
}

static bool json_add_string_opt(cJSON *obj, const char *key, const char *value)
{
    return (value == NULL || value[0] == '\0') || json_add_string(obj, key, value);
}

static bool json_add_number_if_positive(cJSON *obj, const char *key, int value)
{
    return value <= 0 || (obj != NULL && cJSON_AddNumberToObject(obj, key, value) != NULL);
}

static cJSON *json_create_input(const char *action,
                                const char *task_id,
                                const char *directive,
                                const char *dialog_id,
                                cJSON **out_payload,
                                cJSON **out_input)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON *header = cJSON_AddObjectToObject(root, "header");
    cJSON *payload = cJSON_AddObjectToObject(root, "payload");
    cJSON *input = (payload != NULL) ? cJSON_AddObjectToObject(payload, "input") : NULL;
    if (header == NULL || input == NULL ||
        !json_add_string(header, "action", action) ||
        !json_add_string(header, "task_id", task_id) ||
        !json_add_string(header, "streaming", TONGYI_JSON_STREAMING_DEFAULT) ||
        !json_add_string(input, "directive", directive) ||
        !json_add_string_opt(input, "dialog_id", dialog_id)) {
        cJSON_Delete(root);
        return NULL;
    }
    if (out_payload != NULL) {
        *out_payload = payload;
    }
    if (out_input != NULL) {
        *out_input = input;
    }
    return root;
}

static char *json_print_and_free(cJSON *root)
{
    if (root == NULL) {
        return NULL;
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static bool json_add_object_from_string(cJSON *parent, const char *key, const char *json_str)
{
    if (json_str == NULL || json_str[0] == '\0') {
        return true;
    }
    cJSON *obj = cJSON_Parse(json_str);
    if (obj == NULL || !cJSON_IsObject(obj)) {
        ESP_LOGE(TAG, "Add JSON object failed: parse error for key '%s'", key);
        cJSON_Delete(obj);
        return false;
    }
    if (!cJSON_AddItemToObject(parent, key, obj)) {
        cJSON_Delete(obj);
        return false;
    }
    return true;
}

char *esp_tongyi_proto_build_start(const esp_tongyi_proto_start_cfg_t *cfg, const char *dialog_id)
{
    if (cfg == NULL || cfg->task_id == NULL || cfg->workspace_id == NULL || cfg->app_id == NULL) {
        return NULL;
    }

    cJSON *payload = NULL;
    cJSON *input = NULL;
    cJSON *root = json_create_input("run-task", cfg->task_id, "Start", dialog_id, &payload, &input);
    if (root == NULL) {
        return NULL;
    }

    cJSON *params = cJSON_AddObjectToObject(payload, "parameters");
    cJSON *upstream = (params != NULL) ? cJSON_AddObjectToObject(params, "upstream") : NULL;
    cJSON *client_info = (params != NULL) ? cJSON_AddObjectToObject(params, "client_info") : NULL;
    cJSON *downstream = (params != NULL) ? cJSON_AddObjectToObject(params, "downstream") : NULL;
    if (upstream == NULL || client_info == NULL || downstream == NULL) {
        cJSON_Delete(root);
        return NULL;
    }

    const char *user_id = (cfg->user_id != NULL && cfg->user_id[0] != '\0') ?
                          cfg->user_id : cfg->task_id;
    bool ok = json_add_string(payload, "task_group", "aigc") &&
              json_add_string(payload, "task", "multimodal-generation") &&
              json_add_string(payload, "function", "generation") &&
              json_add_string(payload, "model", "multimodal-dialog") &&
              json_add_string(input, "workspace_id", cfg->workspace_id) &&
              json_add_string(input, "app_id", cfg->app_id) &&
              json_add_string_opt(upstream, "type", cfg->up_type) &&
              json_add_string_opt(upstream, "mode", cfg->up_mode) &&
              json_add_string_opt(upstream, "audio_format", cfg->up_audio_format) &&
              json_add_number_if_positive(upstream, "sample_rate", cfg->up_sample_rate) &&
              json_add_string(client_info, "user_id", user_id) &&
              json_add_string_opt(downstream, "voice", cfg->down_voice) &&
              json_add_string_opt(downstream, "audio_format", cfg->down_audio_format) &&
              json_add_number_if_positive(downstream, "sample_rate", cfg->down_sample_rate) &&
              json_add_number_if_positive(downstream, "frame_size", cfg->down_frame_size) &&
              json_add_number_if_positive(downstream, "volume", cfg->down_volume) &&
              json_add_number_if_positive(downstream, "bit_rate", cfg->down_bit_rate) &&
              json_add_number_if_positive(downstream, "transmit_rate_limit", cfg->down_transmit_rate_limit) &&
              json_add_object_from_string(params, "biz_params", cfg->biz_params_json);

    if (ok && cfg->device_uuid != NULL && cfg->device_uuid[0] != '\0') {
        cJSON *device = cJSON_AddObjectToObject(client_info, "device");
        ok = device != NULL && json_add_string(device, "uuid", cfg->device_uuid);
    }
    if (!ok) {
        cJSON_Delete(root);
        return NULL;
    }
    return json_print_and_free(root);
}

static char *build_input_directive(const char *action, const char *task_id,
                                   const char *directive, const char *dialog_id)
{
    if (task_id == NULL || directive == NULL || dialog_id == NULL) {
        return NULL;
    }
    return json_print_and_free(json_create_input(action, task_id, directive, dialog_id, NULL, NULL));
}

char *esp_tongyi_proto_build_stop(const char *task_id, const char *dialog_id)
{
    return build_input_directive("finish-task", task_id, "Stop", dialog_id);
}

char *esp_tongyi_proto_build_directive(const char *task_id, const char *dialog_id, const char *directive)
{
    return build_input_directive("continue-task", task_id, directive, dialog_id);
}

char *esp_tongyi_proto_build_text(const char *task_id, const char *dialog_id,
                                  const char *text, bool is_transcript)
{
    if (task_id == NULL || dialog_id == NULL || text == NULL) {
        return NULL;
    }
    cJSON *input = NULL;
    cJSON *root = json_create_input("continue-task", task_id, "RequestToRespond", dialog_id, NULL, &input);
    if (root == NULL ||
        !json_add_string(input, "type", is_transcript ? "transcript" : "prompt") ||
        !json_add_string(input, "text", text)) {
        cJSON_Delete(root);
        return NULL;
    }
    return json_print_and_free(root);
}

char *esp_tongyi_proto_build_video_channel(const char *task_id, const char *dialog_id)
{
    if (task_id == NULL || dialog_id == NULL) {
        return NULL;
    }
    cJSON *payload = NULL;
    cJSON *input = NULL;
    cJSON *root = json_create_input("continue-task", task_id, "RequestToRespond", dialog_id, &payload, &input);
    if (root == NULL) {
        return NULL;
    }

    cJSON *params = cJSON_AddObjectToObject(payload, "parameters");
    cJSON *biz = (params != NULL) ? cJSON_AddObjectToObject(params, "biz_params") : NULL;
    cJSON *videos = (biz != NULL) ? cJSON_AddArrayToObject(biz, "videos") : NULL;
    cJSON *video = (videos != NULL) ? cJSON_CreateObject() : NULL;
    if (video == NULL || !cJSON_AddItemToArray(videos, video)) {
        cJSON_Delete(video);
        cJSON_Delete(root);
        return NULL;
    }
    if (!json_add_string(input, "type", "prompt") ||
        !json_add_string(input, "text", "") ||
        !json_add_string(video, "action", "connect") ||
        !json_add_string(video, "type", "voicechat_video_channel")) {
        cJSON_Delete(root);
        return NULL;
    }
    return json_print_and_free(root);
}

char *esp_tongyi_proto_build_image(const char *task_id, const char *dialog_id,
                                   const char *base64_image, const char *prompt,
                                   bool update_info)
{
    if (task_id == NULL || dialog_id == NULL || base64_image == NULL ||
        (!update_info && prompt == NULL)) {
        return NULL;
    }

    cJSON *payload = NULL;
    cJSON *input = NULL;
    cJSON *root = json_create_input("continue-task", task_id,
                                    update_info ? "UpdateInfo" : "RequestToRespond",
                                    dialog_id, &payload, &input);
    if (root == NULL) {
        return NULL;
    }

    if (!update_info &&
        (!json_add_string(input, "type", "prompt") || !json_add_string(input, "text", prompt))) {
        cJSON_Delete(root);
        return NULL;
    }

    cJSON *params = cJSON_AddObjectToObject(payload, "parameters");
    cJSON *imgs = (params != NULL) ? cJSON_AddArrayToObject(params, "images") : NULL;
    cJSON *img_item = (imgs != NULL) ? cJSON_CreateObject() : NULL;
    if (img_item == NULL || !cJSON_AddItemToArray(imgs, img_item)) {
        cJSON_Delete(img_item);
        cJSON_Delete(root);
        return NULL;
    }
    cJSON *value = cJSON_CreateStringReference(base64_image);
    if (!json_add_string(img_item, "type", "base64") ||
        value == NULL || !cJSON_AddItemToObject(img_item, "value", value)) {
        cJSON_Delete(value);
        cJSON_Delete(root);
        return NULL;
    }
    return json_print_and_free(root);
}

static const char *extract_asr_text(cJSON *output)
{
    static const char *const keys[] = {"content", "text"};
    for (size_t i = 0; i < 2; i++) {
        cJSON *txt = cJSON_GetObjectItem(output, keys[i]);
        if (cJSON_IsString(txt) && txt->valuestring != NULL && txt->valuestring[0] != '\0') {
            return txt->valuestring;
        }
    }
    return NULL;
}

static void handle_output_event(cJSON *root, const char *raw_message, esp_tongyi_proto_parse_handler_t *handler)
{
    cJSON *payload = cJSON_GetObjectItem(root, "payload");
    cJSON *output = cJSON_IsObject(payload) ? cJSON_GetObjectItem(payload, "output") : NULL;
    cJSON *event = cJSON_IsObject(output) ? cJSON_GetObjectItem(output, "event") : NULL;
    if (!cJSON_IsString(event) || event->valuestring == NULL) {
        return;
    }

    const char *ev = event->valuestring;
    if (strcmp(ev, "Started") == 0) {
        cJSON *did = cJSON_GetObjectItem(output, "dialog_id");
        if (cJSON_IsString(did) && handler->on_started != NULL) {
            handler->on_started(handler->ctx, did->valuestring);
        }
    } else if (strcmp(ev, "DialogStateChanged") == 0) {
        cJSON *st = cJSON_GetObjectItem(output, "state");
        if (cJSON_IsString(st) && handler->on_dialog_state_changed != NULL) {
            handler->on_dialog_state_changed(handler->ctx, st->valuestring);
        }
    } else if (strcmp(ev, "SpeechStarted") == 0) {
        if (handler->on_speech_started != NULL) {
            handler->on_speech_started(handler->ctx);
        }
    } else if (strcmp(ev, "RespondingContent") == 0) {
        if (handler->on_responding_content != NULL) {
            handler->on_responding_content(handler->ctx, raw_message);
        }
    } else if (strcmp(ev, "RespondingStarted") == 0) {
        if (handler->on_responding_started != NULL) {
            handler->on_responding_started(handler->ctx);
        }
    } else if (strcmp(ev, "RespondingEnded") == 0) {
        if (handler->on_responding_ended != NULL) {
            handler->on_responding_ended(handler->ctx);
        }
    } else if (strcmp(ev, "SpeechContent") == 0) {
        if (handler->on_speech_content != NULL) {
            handler->on_speech_content(handler->ctx, extract_asr_text(output));
        }
    } else if (strcmp(ev, "Error") == 0) {
        ESP_LOGW(TAG, "Parse message: server error event received, len=%u",
                 (unsigned)(raw_message ? strlen(raw_message) : 0));
        if (handler->on_error != NULL) {
            handler->on_error(handler->ctx, raw_message);
        }
    }
}

esp_err_t esp_tongyi_proto_parse_message(const char *message, esp_tongyi_proto_parse_handler_t *handler)
{
    if (message == NULL || handler == NULL) {
        ESP_LOGE(TAG, "Parse message failed: message or handler is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = cJSON_Parse(message);
    if (root == NULL) {
        ESP_LOGE(TAG, "Parse message failed: JSON parse error, len=%u", (unsigned)strlen(message));
        return ESP_FAIL;
    }

    cJSON *header = cJSON_GetObjectItem(root, "header");
    cJSON *event = header != NULL ? cJSON_GetObjectItem(header, "event") : NULL;
    if (cJSON_IsString(event) && event->valuestring != NULL) {
        if (strcmp(event->valuestring, "result-generated") == 0) {
            handle_output_event(root, message, handler);
        } else if (strcmp(event->valuestring, "task-failed") == 0) {
            ESP_LOGW(TAG, "Parse message: task-failed, len=%u", (unsigned)strlen(message));
            if (handler->on_task_failed != NULL) {
                handler->on_task_failed(handler->ctx, message);
            }
        }
    }

    cJSON_Delete(root);
    return ESP_OK;
}
