/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "xiaozhi_display_priv.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if CONFIG_XIAOZHI_APP_DISPLAY_TEXT
#include "lvgl.h"
extern const lv_image_dsc_t emoji_1f609_32;
extern const lv_image_dsc_t emoji_1f60d_32;
extern const lv_image_dsc_t emoji_1f60e_32;
extern const lv_image_dsc_t emoji_1f618_32;
#endif  /* CONFIG_XIAOZHI_APP_DISPLAY_TEXT */

#define PLAYER_TASK_STACK  (8 * 1024)
#define PLAYER_TASK_PRIO   5
#define PLAYER_DONE_BIT    BIT0

static const char *TAG = "XZ_EMOTION";

typedef enum {
    PLAYER_CMD_PLAY = 0,
    PLAYER_CMD_STOP,
    PLAYER_CMD_QUIT,
} player_cmd_type_t;

typedef struct {
    player_cmd_type_t                    type;
    const xiaozhi_app_display_emotion_t *entry;
    uint32_t                             gen;
} player_cmd_t;

struct xiaozhi_player {
    xiaozhi_player_cfg_t                 cfg;
    QueueHandle_t                        cmds;
    EventGroupHandle_t                   done;
    TaskHandle_t                         task;
    xiaozhi_codec_t                     *codec;
    const xiaozhi_app_display_emotion_t *requested;
    const xiaozhi_app_display_emotion_t *active;
    uint32_t                             active_gen;
    uint32_t                             delay_ms;
};

static const xiaozhi_app_display_emotion_t s_default_emotions[] = {
    {"neutral", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/neutral.efc", "😶"},
    {"happy", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/happy.efc", "🙂"},
    {"laughing", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/laughing.efc", "😆"},
    {"funny", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/funny.efc", "😂"},
    {"sad", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/sad.efc", "😔"},
    {"angry", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/angry.efc", "😠"},
    {"crying", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/crying.efc", "😭"},
#if CONFIG_XIAOZHI_APP_DISPLAY_TEXT
    {"loving", XIAOZHI_APP_DISPLAY_EMOTION_IMAGE, &emoji_1f60d_32, "😍"},
#endif  /* CONFIG_XIAOZHI_APP_DISPLAY_TEXT */
    {"embarrassed", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/embarrassed.efc", "😳"},
    {"surprised", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/surprised.efc", "😯"},
    {"shocked", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/shocked.efc", "😱"},
    {"thinking", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/thinking.efc", "🤔"},
#if CONFIG_XIAOZHI_APP_DISPLAY_TEXT
    {"winking", XIAOZHI_APP_DISPLAY_EMOTION_IMAGE, &emoji_1f609_32, "😉"},
    {"cool", XIAOZHI_APP_DISPLAY_EMOTION_IMAGE, &emoji_1f60e_32, "😎"},
#endif  /* CONFIG_XIAOZHI_APP_DISPLAY_TEXT */
    {"relaxed", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/relaxed.efc", "😌"},
    {"delicious", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/delicious.efc", "🤤"},
#if CONFIG_XIAOZHI_APP_DISPLAY_TEXT
    {"kissy", XIAOZHI_APP_DISPLAY_EMOTION_IMAGE, &emoji_1f618_32, "😘"},
#endif  /* CONFIG_XIAOZHI_APP_DISPLAY_TEXT */
    {"confident", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/confident.efc", "😏"},
    {"sleepy", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/sleepy.efc", "😴"},
    {"silly", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/silly.efc", "😜"},
    {"confused", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/confused.efc", "🙄"},
};

const xiaozhi_app_display_emotion_t *xiaozhi_emotion_default_table(size_t *count)
{
    if (count != NULL) {
        *count = sizeof(s_default_emotions) / sizeof(s_default_emotions[0]);
    }
    return s_default_emotions;
}

esp_err_t xiaozhi_emotion_validate_table(const xiaozhi_app_display_emotion_t *table, size_t count)
{
    if (table == NULL || count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < count; ++i) {
        if (table[i].name == NULL || table[i].name[0] == '\0' || table[i].src == NULL ||
            table[i].kind > XIAOZHI_APP_DISPLAY_EMOTION_JPEG) {
            return ESP_ERR_INVALID_ARG;
        }
        if ((table[i].kind == XIAOZHI_APP_DISPLAY_EMOTION_EFC ||
             table[i].kind == XIAOZHI_APP_DISPLAY_EMOTION_MJPEG ||
             table[i].kind == XIAOZHI_APP_DISPLAY_EMOTION_JPEG)
            &&
            ((const char *)table[i].src)[0] == '\0') {
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(table[i].name, table[j].name) == 0) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    return ESP_OK;
}

const xiaozhi_app_display_emotion_t *xiaozhi_emotion_lookup(const xiaozhi_app_display_emotion_t *table,
                                                            size_t count, const char *name)
{
    if (table == NULL || count == 0) {
        return NULL;
    }
    if (name != NULL && name[0] != '\0') {
        for (size_t i = 0; i < count; ++i) {
            if (table[i].name != NULL && strcmp(table[i].name, name) == 0) {
                return &table[i];
            }
        }
    }
    return &table[0];
}

static void close_active(xiaozhi_player_t *p)
{
    xiaozhi_codec_close(p->codec);
    p->codec = NULL;
    p->active = NULL;
    p->delay_ms = 0;
}

static bool open_and_emit_first(xiaozhi_player_t *p, const xiaozhi_app_display_emotion_t *entry, uint32_t gen)
{
    close_active(p);
    if (xiaozhi_codec_open(entry, p->cfg.max_w, p->cfg.max_h, p->cfg.want_alpha, &p->codec) != ESP_OK) {
        return false;
    }
    xiaozhi_frame_t frame = {0};
    uint32_t delay_ms = 0;
    if (xiaozhi_codec_next(p->codec, &frame, &delay_ms) != ESP_OK) {
        close_active(p);
        return false;
    }
    frame.gen = gen;
    p->cfg.on_frame(&frame, p->cfg.ctx);
    p->active = entry;
    p->active_gen = gen;
    p->delay_ms = delay_ms;
    if (delay_ms == 0) {
        xiaozhi_codec_close(p->codec);
        p->codec = NULL;
    }
    return true;
}

static void start_entry(xiaozhi_player_t *p, const xiaozhi_app_display_emotion_t *entry, uint32_t gen)
{
    if (open_and_emit_first(p, entry, gen)) {
        return;
    }
    if (p->cfg.fallback_next) {
        ESP_LOGW(TAG, "Play emotion '%s': asset failed, trying fallback", entry->name);
        for (size_t i = 0; i < p->cfg.count; ++i) {
            if (&p->cfg.table[i] != entry && open_and_emit_first(p, &p->cfg.table[i], gen)) {
                return;
            }
        }
    } else if (p->cfg.on_error != NULL) {
        p->cfg.on_error(entry, gen, p->cfg.ctx);
    }
}

static void player_task(void *arg)
{
    xiaozhi_player_t *p = arg;
    player_cmd_t cmd;

    while (true) {
        TickType_t wait = portMAX_DELAY;
        if (p->codec != NULL && p->delay_ms > 0) {
            wait = pdMS_TO_TICKS(p->delay_ms);
            if (wait == 0) {
                wait = 1;
            }
        }
        if (xQueueReceive(p->cmds, &cmd, wait) == pdTRUE) {
            if (cmd.type == PLAYER_CMD_QUIT) {
                break;
            }
            if (cmd.type == PLAYER_CMD_STOP || cmd.entry == NULL) {
                close_active(p);
                p->requested = NULL;
                continue;
            }
            if (cmd.entry != p->requested || cmd.gen != p->active_gen || p->active == NULL) {
                p->requested = cmd.entry;
                start_entry(p, cmd.entry, cmd.gen);
            }
        } else if (p->codec != NULL) {
            TickType_t t0 = xTaskGetTickCount();
            xiaozhi_frame_t frame = {0};
            uint32_t delay_ms = 0;
            if (xiaozhi_codec_next(p->codec, &frame, &delay_ms) != ESP_OK) {
                const xiaozhi_app_display_emotion_t *failed = p->active;
                uint32_t failed_gen = p->active_gen;
                ESP_LOGW(TAG, "Play animation '%s': stopped", failed != NULL ? failed->name : "?");
                close_active(p);
                if (!p->cfg.fallback_next && p->cfg.on_error != NULL) {
                    p->cfg.on_error(failed, failed_gen, p->cfg.ctx);
                }
                continue;
            }
            frame.gen = p->active_gen;
            p->cfg.on_frame(&frame, p->cfg.ctx);
            if (delay_ms == 0) {
                xiaozhi_codec_close(p->codec);
                p->codec = NULL;
                p->delay_ms = 0;
            } else {
                uint32_t elapsed_ms = (uint32_t)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
                p->delay_ms = delay_ms > elapsed_ms ? (delay_ms - elapsed_ms) : 1;
            }
        }
    }

    close_active(p);
    xEventGroupSetBits(p->done, PLAYER_DONE_BIT);
    vTaskDelete(NULL);
}

esp_err_t xiaozhi_player_create(const xiaozhi_player_cfg_t *cfg, xiaozhi_player_t **out)
{
    if (cfg == NULL || out == NULL || cfg->table == NULL || cfg->count == 0 ||
        cfg->on_frame == NULL || cfg->max_w == 0 || cfg->max_h == 0) {
        ESP_LOGE(TAG, "Create emotion player failed: configuration is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    xiaozhi_player_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        ESP_LOGE(TAG, "Create emotion player failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    p->cfg = *cfg;
    p->cmds = xQueueCreate(1, sizeof(player_cmd_t));
    p->done = xEventGroupCreate();
    if (p->cmds == NULL || p->done == NULL ||
        xTaskCreatePinnedToCore(player_task, "xz_emotion", PLAYER_TASK_STACK, p,
                                PLAYER_TASK_PRIO, &p->task, 0) != pdPASS) {
        if (p->cmds != NULL) {
            vQueueDelete(p->cmds);
        }
        if (p->done != NULL) {
            vEventGroupDelete(p->done);
        }
        free(p);
        ESP_LOGE(TAG, "Create emotion player failed: no memory for the worker");
        return ESP_ERR_NO_MEM;
    }
    *out = p;
    return ESP_OK;
}

void xiaozhi_player_set(xiaozhi_player_t *player, const xiaozhi_app_display_emotion_t *entry, uint32_t gen)
{
    if (player == NULL) {
        return;
    }
    player_cmd_t cmd = {.type = PLAYER_CMD_PLAY, .entry = entry, .gen = gen};
    (void)xQueueOverwrite(player->cmds, &cmd);
}

void xiaozhi_player_stop(xiaozhi_player_t *player)
{
    if (player == NULL) {
        return;
    }
    player_cmd_t cmd = {.type = PLAYER_CMD_STOP};
    (void)xQueueOverwrite(player->cmds, &cmd);
}

void xiaozhi_player_destroy(xiaozhi_player_t *player)
{
    if (player == NULL) {
        return;
    }
    player_cmd_t cmd = {.type = PLAYER_CMD_QUIT};
    (void)xQueueOverwrite(player->cmds, &cmd);
    (void)xEventGroupWaitBits(player->done, PLAYER_DONE_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    vQueueDelete(player->cmds);
    vEventGroupDelete(player->done);
    free(player);
}
