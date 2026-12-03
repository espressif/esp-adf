/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include "adf_mem.h"
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdatomic.h>
#include "sys/queue.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "adf_vec.h"
#include "esp_button_service.h"
#include "esp_board_device.h"
#include "esp_board_manager_defs.h"
#include "dev_button.h"
#include "iot_button.h"

static const char *TAG = "BUTTON_SERVICE";

struct esp_button_service {
    esp_service_t  base;  /* must be first member */
};

struct btn_ctx_node;

/* Declared before btn_ctx_t: each context holds a btn_priv_t *. */
typedef struct btn_priv {
    esp_service_t *service;     /* back-pointer for esp_service_publish_event */
    _Atomic bool   running;     /* set by start/resume, cleared by stop/pause */
    _Atomic bool   lowpower;    /* set by lowpower_enter, cleared by lowpower_exit */
    _Atomic int    cb_ref;      /* 0: callback may enter. Non-zero: a hook holds it */
    uint32_t       event_mask;
    adf_vec_t      init_devs;   /* device names to deinit, in reverse order */

    STAILQ_HEAD(ctx_list, btn_ctx_node)  ctx_list;
} btn_priv_t;

typedef struct btn_ctx_node {
    const char                 *label;   /* static board-manager device name — not owned */
    button_handle_t             handle;  /* iot_button handle, for unregister on destroy */
    btn_priv_t                 *priv;    /* back-pointer to private state */
    STAILQ_ENTRY(btn_ctx_node)  entries;
} btn_ctx_t;

static btn_priv_t *button_priv_get(esp_service_t *service)
{
    void *ud = NULL;
    if (esp_service_get_user_data(service, &ud) != ESP_OK) {
        return NULL;
    }
    return (btn_priv_t *)ud;
}

static const struct {
    uint32_t        mask;
    button_event_t  iot_evt;
} s_evt_map[] = {
    {ESP_BUTTON_SERVICE_EVT_MASK_PRESS_DOWN, BUTTON_PRESS_DOWN},
    {ESP_BUTTON_SERVICE_EVT_MASK_PRESS_UP, BUTTON_PRESS_UP},
    {ESP_BUTTON_SERVICE_EVT_MASK_SINGLE_CLICK, BUTTON_SINGLE_CLICK},
    {ESP_BUTTON_SERVICE_EVT_MASK_DOUBLE_CLICK, BUTTON_DOUBLE_CLICK},
    {ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_START, BUTTON_LONG_PRESS_START},
    {ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_HOLD, BUTTON_LONG_PRESS_HOLD},
    {ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_UP, BUTTON_LONG_PRESS_UP},
    {ESP_BUTTON_SERVICE_EVT_MASK_PRESS_REPEAT, BUTTON_PRESS_REPEAT},
    {ESP_BUTTON_SERVICE_EVT_MASK_PRESS_REPEAT_DONE, BUTTON_PRESS_REPEAT_DONE},
    {ESP_BUTTON_SERVICE_EVT_MASK_PRESS_END, BUTTON_PRESS_END},
};

static void release_payload(const void *payload, void *ctx)
{
    (void)ctx;
    adf_free((void *)payload);
}

static esp_err_t adf_vec_err_to_esp_err(int vec_err)
{
    switch (vec_err) {
        case ADF_VEC_OK:
            return ESP_OK;
        case ADF_VEC_ERR_NO_MEM:
            return ESP_ERR_NO_MEM;
        case ADF_VEC_ERR_ARG:
            return ESP_ERR_INVALID_ARG;
        default:
            return ESP_FAIL;
    }
}

static uint16_t iot_event_to_btn_evt(button_event_t evt)
{
    switch (evt) {
        case BUTTON_PRESS_DOWN:
            return ESP_BUTTON_SERVICE_EVT_PRESS_DOWN;
        case BUTTON_PRESS_UP:
            return ESP_BUTTON_SERVICE_EVT_PRESS_UP;
        case BUTTON_SINGLE_CLICK:
            return ESP_BUTTON_SERVICE_EVT_SINGLE_CLICK;
        case BUTTON_DOUBLE_CLICK:
            return ESP_BUTTON_SERVICE_EVT_DOUBLE_CLICK;
        case BUTTON_LONG_PRESS_START:
            return ESP_BUTTON_SERVICE_EVT_LONG_PRESS_START;
        case BUTTON_LONG_PRESS_HOLD:
            return ESP_BUTTON_SERVICE_EVT_LONG_PRESS_HOLD;
        case BUTTON_LONG_PRESS_UP:
            return ESP_BUTTON_SERVICE_EVT_LONG_PRESS_UP;
        case BUTTON_PRESS_REPEAT:
            return ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT;
        case BUTTON_PRESS_REPEAT_DONE:
            return ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT_DONE;
        case BUTTON_PRESS_END:
            return ESP_BUTTON_SERVICE_EVT_PRESS_END;
        default:
            return 0;
    }
}

/* Take cb_ref and wait until this caller is the only holder, so no btn_iot_cb
 * is inside. Stop, pause, and low-power use this and leave the callback
 * registered. Do not call this from btn_iot_cb; the wait cannot finish while
 * that callback still holds the count. */
static void btn_cb_quiesce(btn_priv_t *priv)
{
    atomic_fetch_add(&priv->cb_ref, 1);
    while (atomic_load(&priv->cb_ref) != 1) {
        vTaskDelay(1);
    }
}

static void btn_iot_cb(void *button_handle, void *user_data)
{
    btn_ctx_t *ctx = (btn_ctx_t *)user_data;
    btn_priv_t *priv = ctx->priv;

    /* A non-zero count means stop, pause, low-power enter, or deinit already
     * holds cb_ref. Return without publishing. Otherwise hold the count until
     * leave so that hook can wait for this call to finish. */
    if (atomic_fetch_add(&priv->cb_ref, 1) != 0) {
        atomic_fetch_sub(&priv->cb_ref, 1);
        return;
    }
    if (!atomic_load_explicit(&priv->running, memory_order_relaxed)
        || atomic_load_explicit(&priv->lowpower, memory_order_relaxed)) {
        atomic_fetch_sub(&priv->cb_ref, 1);
        return;
    }
    button_event_t iot_evt = iot_button_get_event((button_handle_t)button_handle);
    uint16_t event_id = iot_event_to_btn_evt(iot_evt);
    if (event_id == 0) {
        atomic_fetch_sub(&priv->cb_ref, 1);
        return;
    }
    esp_button_service_payload_t *pl = adf_malloc(sizeof(*pl));
    if (pl == NULL) {
        ESP_LOGW(TAG, "Publish '%s'/%u: no memory for payload, event dropped",
                 ctx->label, (unsigned)event_id);
        atomic_fetch_sub(&priv->cb_ref, 1);
        return;
    }
    pl->label = ctx->label;
    esp_err_t ret = esp_service_publish_event(priv->service,
                                              event_id,
                                              pl, sizeof(*pl),
                                              release_payload, NULL);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Publish '%s'/%u: esp_service_publish_event failed, %s",
                 ctx->label, (unsigned)event_id, esp_err_to_name(ret));
    }
    atomic_fetch_sub(&priv->cb_ref, 1);
}

static esp_err_t register_button_handle(btn_priv_t *priv,
                                        button_handle_t handle,
                                        const char *label)
{
    btn_ctx_t *ctx = adf_calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Register callbacks failed: no memory for context ('%s')", label);
        return ESP_ERR_NO_MEM;
    }
    ctx->label = label;
    ctx->handle = handle;
    ctx->priv = priv;

    int registered = 0;
    esp_err_t ret = ESP_FAIL;
    for (int i = 0; i < (int)(sizeof(s_evt_map) / sizeof(s_evt_map[0])); i++) {
        if (!(priv->event_mask & s_evt_map[i].mask)) {
            continue;
        }
        ret = iot_button_register_cb(handle, s_evt_map[i].iot_evt, NULL, btn_iot_cb, ctx);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Skip event %d on '%s': %s",
                     (int)s_evt_map[i].iot_evt, label, esp_err_to_name(ret));
            continue;
        }
        registered++;
    }
    if (registered == 0) {
        adf_free(ctx);
        return ret;
    }
    STAILQ_INSERT_TAIL(&priv->ctx_list, ctx, entries);
    return ESP_OK;
}

static esp_err_t init_device(btn_priv_t *priv, const char *dev_name)
{
    esp_err_t ret = esp_board_device_init(dev_name);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init device failed: '%s', %s", dev_name, esp_err_to_name(ret));
        return ret;
    }

    dev_button_handles_t *handles = NULL;
    ret = esp_board_device_get_handle(dev_name, (void **)&handles);
    if (ret != ESP_OK || handles == NULL) {
        ESP_LOGE(TAG, "Get device handle failed: '%s', %s", dev_name, esp_err_to_name(ret));
        esp_board_device_deinit(dev_name);
        return (ret == ESP_OK) ? ESP_FAIL : ret;
    }

    dev_button_config_t *cfg = NULL;
    (void)esp_board_device_get_config(dev_name, (void **)&cfg);

    int vec_ret = adf_vec_push(&priv->init_devs, &dev_name);
    if (vec_ret != ADF_VEC_OK) {
        ESP_LOGE(TAG, "Init device failed: no memory recording '%s'", dev_name);
        esp_board_device_deinit(dev_name);
        return adf_vec_err_to_esp_err(vec_ret);
    }

    int registered = 0;
    for (int i = 0; i < handles->num_buttons; i++) {
        const char *button_label = dev_name;
        if (cfg
            && cfg->sub_type
            && (strcmp(cfg->sub_type, "adc_multi") == 0)
            && (i < cfg->sub_cfg.adc.multi.button_num)
            && cfg->sub_cfg.adc.multi.button_labels[i]) {
            button_label = cfg->sub_cfg.adc.multi.button_labels[i];
        }
        ret = register_button_handle(priv, handles->button_handles[i], button_label);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Skip button '%s': %s", button_label, esp_err_to_name(ret));
            continue;
        }
        registered++;
    }
    if (registered == 0) {
        adf_vec_pop(&priv->init_devs);
        esp_board_device_deinit(dev_name);
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

static esp_err_t button_on_init(esp_service_t *service, const esp_service_config_t *config)
{
    (void)config;
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    void *cursor = NULL;
    const char *dev_name = NULL;
    int vec_ret = adf_vec_init(&priv->init_devs, sizeof(const char *), 0);
    if (vec_ret != ADF_VEC_OK) {
        return adf_vec_err_to_esp_err(vec_ret);
    }
    bool saw_device = false;
    while (1) {
        esp_err_t ret = esp_board_device_iterate_name_by_type(ESP_BOARD_DEVICE_TYPE_BUTTON, &cursor, &dev_name);
        if (ret == ESP_BOARD_ERR_DEVICE_NOT_FOUND) {
            break;
        }
        if (ret != ESP_OK) {
            return ret;
        }
        saw_device = true;
        ret = init_device(priv, dev_name);
        if (ret == ESP_ERR_NO_MEM) {
            return ret;
        }
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Skip button device '%s': %s", dev_name, esp_err_to_name(ret));
        }
    }
    if (adf_vec_size(&priv->init_devs) == 0) {
        if (saw_device) {
            ESP_LOGE(TAG, "Init failed: every button device failed");
        } else {
            ESP_LOGE(TAG, "Init failed: no board-manager device of type '%s'", ESP_BOARD_DEVICE_TYPE_BUTTON);
        }
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

/* iot_button_unregister_cb() clears every callback of the event. Called only
 * from destroy, after cb_ref is held, so a press after this does not enter
 * btn_iot_cb. Stop leaves the registration in place. */
static void btn_unregister_ctx(btn_priv_t *priv, btn_ctx_t *ctx)
{
    for (int i = 0; i < (int)(sizeof(s_evt_map) / sizeof(s_evt_map[0])); i++) {
        esp_err_t ret;
        if (!(priv->event_mask & s_evt_map[i].mask)) {
            continue;
        }
        ret = iot_button_unregister_cb(ctx->handle, s_evt_map[i].iot_evt, NULL);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Unregister '%s' event %d: %s",
                     ctx->label, (int)s_evt_map[i].iot_evt, esp_err_to_name(ret));
        }
    }
}

static esp_err_t button_on_deinit(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    btn_ctx_t *ctx = NULL;
    if (priv == NULL) {
        return ESP_OK;
    }
    atomic_store_explicit(&priv->running, false, memory_order_relaxed);
    /* Hold the count, drop our callbacks, then wait until the call already
     * inside btn_iot_cb has left. Freeing ctx before that wait is a
     * use-after-free. The count stays held until priv is freed. */
    atomic_fetch_add(&priv->cb_ref, 1);
    STAILQ_FOREACH(ctx, &priv->ctx_list, entries) {
        btn_unregister_ctx(priv, ctx);
    }
    while (atomic_load(&priv->cb_ref) != 1) {
        vTaskDelay(1);
    }
    for (size_t i = adf_vec_size(&priv->init_devs); i > 0; i--) {
        const char *const *dev_name = ADF_VEC_AT(const char *, &priv->init_devs, i - 1);
        if (dev_name == NULL) {
            continue;
        }
        esp_err_t ret = esp_board_device_deinit(*dev_name);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Deinit device '%s': %s", *dev_name, esp_err_to_name(ret));
        }
    }
    adf_vec_destroy(&priv->init_devs);

    while ((ctx = STAILQ_FIRST(&priv->ctx_list)) != NULL) {
        STAILQ_REMOVE_HEAD(&priv->ctx_list, entries);
        adf_free(ctx);
    }

    adf_free(priv);
    (void)esp_service_set_user_data(service, NULL);
    return ESP_OK;
}

static esp_err_t button_on_start(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&priv->running, true, memory_order_relaxed);
    ESP_LOGI(TAG, "Start 'esp_button_service': forwarding events");
    return ESP_OK;
}

static esp_err_t button_on_stop(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&priv->running, false, memory_order_relaxed);
    btn_cb_quiesce(priv);
    atomic_fetch_sub(&priv->cb_ref, 1);
    ESP_LOGI(TAG, "Stop 'esp_button_service': forwarding disabled");
    return ESP_OK;
}

static esp_err_t button_on_pause(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&priv->running, false, memory_order_relaxed);
    btn_cb_quiesce(priv);
    atomic_fetch_sub(&priv->cb_ref, 1);
    ESP_LOGI(TAG, "Pause 'esp_button_service': forwarding suspended");
    return ESP_OK;
}

static esp_err_t button_on_resume(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&priv->running, true, memory_order_relaxed);
    ESP_LOGI(TAG, "Resume 'esp_button_service': forwarding events");
    return ESP_OK;
}

static esp_err_t button_on_lowpower_enter(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&priv->lowpower, true, memory_order_relaxed);
    btn_cb_quiesce(priv);
    atomic_fetch_sub(&priv->cb_ref, 1);
    ESP_LOGI(TAG, "Low-power enter 'esp_button_service': events suppressed");
    return ESP_OK;
}

static esp_err_t button_on_lowpower_exit(esp_service_t *service)
{
    btn_priv_t *priv = button_priv_get(service);
    if (priv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store_explicit(&priv->lowpower, false, memory_order_relaxed);
    ESP_LOGI(TAG, "Low-power exit 'esp_button_service': events resumed");
    return ESP_OK;
}

static const char *button_event_to_name(uint16_t event_id)
{
    switch (event_id) {
        case ESP_BUTTON_SERVICE_EVT_PRESS_DOWN:
            return "PRESS_DOWN";
        case ESP_BUTTON_SERVICE_EVT_PRESS_UP:
            return "PRESS_UP";
        case ESP_BUTTON_SERVICE_EVT_SINGLE_CLICK:
            return "SINGLE_CLICK";
        case ESP_BUTTON_SERVICE_EVT_DOUBLE_CLICK:
            return "DOUBLE_CLICK";
        case ESP_BUTTON_SERVICE_EVT_LONG_PRESS_START:
            return "LONG_PRESS_START";
        case ESP_BUTTON_SERVICE_EVT_LONG_PRESS_HOLD:
            return "LONG_PRESS_HOLD";
        case ESP_BUTTON_SERVICE_EVT_LONG_PRESS_UP:
            return "LONG_PRESS_UP";
        case ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT:
            return "PRESS_REPEAT";
        case ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT_DONE:
            return "PRESS_REPEAT_DONE";
        case ESP_BUTTON_SERVICE_EVT_PRESS_END:
            return "PRESS_END";
        default:
            return NULL;
    }
}

static const esp_service_ops_t s_btn_ops = {
    .on_init           = button_on_init,
    .on_deinit         = button_on_deinit,
    .on_start          = button_on_start,
    .on_stop           = button_on_stop,
    .on_pause          = button_on_pause,
    .on_resume         = button_on_resume,
    .on_lowpower_enter = button_on_lowpower_enter,
    .on_lowpower_exit  = button_on_lowpower_exit,
    .event_to_name     = button_event_to_name,
};

esp_err_t esp_button_service_create(const esp_button_service_cfg_t *cfg,
                                    esp_button_service_t **out_svc)
{
    if (out_svc != NULL) {
        *out_svc = NULL;
    }
    if (cfg == NULL || out_svc == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg or out_svc is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t event_mask = (cfg->event_mask != 0) ? cfg->event_mask : ESP_BUTTON_SERVICE_EVT_MASK_DEFAULT;
    uint32_t supported_mask = 0;
    for (int i = 0; i < (int)(sizeof(s_evt_map) / sizeof(s_evt_map[0])); i++) {
        supported_mask |= s_evt_map[i].mask;
    }
    if ((event_mask & supported_mask) == 0) {
        ESP_LOGE(TAG, "Create failed: event_mask 0x%" PRIx32 " selects no supported event", event_mask);
        return ESP_ERR_INVALID_ARG;
    }
    if (event_mask & ~supported_mask) {
        ESP_LOGW(TAG, "Create: ignoring unsupported event_mask bits 0x%" PRIx32, event_mask & ~supported_mask);
        event_mask &= supported_mask;
    }
    esp_button_service_t *btn = adf_calloc(1, sizeof(*btn));
    if (btn == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for service object");
        return ESP_ERR_NO_MEM;
    }

    btn_priv_t *priv = adf_calloc(1, sizeof(*priv));
    if (priv == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for private state");
        adf_free(btn);
        return ESP_ERR_NO_MEM;
    }
    STAILQ_INIT(&priv->ctx_list);
    priv->event_mask = event_mask;
    priv->service = &btn->base;
    atomic_init(&priv->running, false);
    atomic_init(&priv->lowpower, false);
    atomic_init(&priv->cb_ref, 0);

    esp_service_config_t base_cfg = ESP_SERVICE_CONFIG_DEFAULT();
    base_cfg.name = cfg->name ? cfg->name : "esp_button_service";
    base_cfg.user_data = priv;

    /* esp_service_init calls on_init synchronously but does NOT call on_deinit
     * when on_init (or its own setup) fails.  Once user_data is installed,
     * on_deinit deinits devices and frees priv.  If init
     * fails before that, priv is still only the local pointer. */
    esp_err_t ret = esp_service_init(&btn->base, &base_cfg, &s_btn_ops);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create failed: esp_service_init, %s", esp_err_to_name(ret));
        /* esp_service_init can fail before it stores user_data (for example
         * the lifecycle mutex). on_deinit only frees priv once it is installed. */
        if (button_priv_get(&btn->base) == NULL) {
            adf_free(priv);
        } else {
            (void)button_on_deinit(&btn->base);
        }
        adf_free(btn);
        return ret;
    }

    ESP_LOGI(TAG, "Create '%s': %u button device(s)", base_cfg.name, (unsigned)adf_vec_size(&priv->init_devs));
    *out_svc = btn;
    return ESP_OK;
}

esp_err_t esp_button_service_destroy(esp_button_service_t *svc)
{
    if (svc == NULL) {
        ESP_LOGE(TAG, "Destroy failed: svc is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_service_deinit(&svc->base);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Destroy failed: esp_service_deinit, %s", esp_err_to_name(ret));
        return ret;
    }
    adf_free(svc);
    ESP_LOGI(TAG, "Destroy 'esp_button_service': done");
    return ESP_OK;
}
