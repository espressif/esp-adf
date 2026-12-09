/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP
#include "esp_ble_audio_tmap_api.h"
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP */

#include "esp_bt_service_audio.h"
#include "esp_bt_service_ops.h"
#include "esp_bt_service_priv.h"

static const char *TAG = "BT_SVC";

/* Start walks the table forwards; stop and deinit walk it backwards. */
static const bt_service_module_ops_t *const s_modules[BT_SERVICE_MODULE_COUNT] = {
    [BT_SERVICE_MODULE_AUDIO] = &esp_bt_service_audio_module,
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    [BT_SERVICE_MODULE_PAN] = &esp_bt_service_pan_module,
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
};

static _Atomic(esp_bt_service_t *) s_instance;

const char *bt_service_name(const esp_bt_service_t *service)
{
    return service->media.base.name ? service->media.base.name : ESP_BT_SERVICE_NAME;
}

static void release_payload(const void *payload, void *ctx)
{
    free((void *)payload);
}

esp_err_t bt_service_publish(esp_bt_service_t *service, uint16_t event, const void *payload, size_t size)
{
    void *copy = NULL;

    if (size != 0) {
        copy = malloc(size);
        if (copy == NULL) {
            ESP_LOGW(TAG, "Publish '%s'/%u failed: no mem", bt_service_name(service), (unsigned)event);
            return ESP_ERR_NO_MEM;
        }
        memcpy(copy, payload, size);
    }
    esp_err_t ret = esp_service_publish_event(ESP_SERVICE_BASE(service), event, copy, (uint16_t)size,
                                              (size != 0) ? release_payload : NULL, NULL);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Publish '%s'/%u failed: %s", bt_service_name(service), (unsigned)event, esp_err_to_name(ret));
        return ret;
    }
    if (service->observe != NULL) {
        service->observe(service, event, payload, size);
    }
    return ESP_OK;
}

uint32_t bt_service_classic_roles(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    uint32_t roles = service->setup.audio.classic.roles;
    xSemaphoreGive(service->lock);
    return roles;
}

bool bt_service_modules_use_classic(esp_bt_service_t *service)
{
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &service->module[i];
        if (slot->ops != NULL && slot->ops->uses_classic != NULL && slot->ops->uses_classic(slot->ctx)) {
            return true;
        }
    }
    return false;
}

void bt_service_modules_reset(esp_bt_service_t *service)
{
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &service->module[i];
        if (slot->ops != NULL && slot->ops->reset != NULL) {
            slot->ops->reset(slot->ctx);
        }
    }
}

static esp_err_t modules_init(esp_bt_service_t *service)
{
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        bt_service_module_slot_t *slot = &service->module[i];
        if (slot->ops == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->init(service, &slot->ctx);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Init module '%s' failed: %s", slot->ops->name, esp_err_to_name(ret));
            return ret;
        }
    }
    return ESP_OK;
}

static void modules_deinit(esp_bt_service_t *service)
{
    for (size_t i = BT_SERVICE_MODULE_COUNT; i > 0; i--) {
        bt_service_module_slot_t *slot = &service->module[i - 1];
        if (slot->ops != NULL && slot->ops->deinit != NULL && slot->ctx != NULL) {
            slot->ops->deinit(slot->ctx);
            slot->ctx = NULL;
        }
    }
}

static esp_err_t modules_start(esp_bt_service_t *service)
{
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        bt_service_module_slot_t *slot = &service->module[i];
        if (slot->ops == NULL || slot->ops->start == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->start(slot->ctx);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start module '%s' failed: %s", slot->ops->name, esp_err_to_name(ret));
            return ret;
        }
    }
    return ESP_OK;
}

static esp_err_t modules_stop(esp_bt_service_t *service)
{
    for (size_t i = BT_SERVICE_MODULE_COUNT; i > 0; i--) {
        bt_service_module_slot_t *slot = &service->module[i - 1];
        if (slot->ops == NULL || slot->ops->stop == NULL || !slot->ops->is_up(slot->ctx)) {
            continue;
        }
        esp_err_t ret = slot->ops->stop(slot->ctx);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    return ESP_OK;
}

esp_err_t bt_service_modules_set_visibility(esp_bt_service_t *service, bool connectable, bool discoverable,
                                            size_t *out_last_attempted)
{
    if (out_last_attempted != NULL) {
        *out_last_attempted = BT_SERVICE_MODULE_COUNT;
    }
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        bt_service_module_slot_t *slot = &service->module[i];
        if (slot->ops == NULL || slot->ops->apply_visibility == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->apply_visibility(slot->ctx, connectable, discoverable);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Apply visibility failed: module '%s' returned %s", slot->ops->name, esp_err_to_name(ret));
            if (out_last_attempted != NULL) {
                *out_last_attempted = i;
            }
            return ret;
        }
    }
    if (out_last_attempted != NULL && BT_SERVICE_MODULE_COUNT > 0) {
        *out_last_attempted = BT_SERVICE_MODULE_COUNT - 1;
    }
    return ESP_OK;
}

void bt_service_modules_restore_visibility(esp_bt_service_t *service, bool connectable, bool discoverable,
                                           size_t last_attempted)
{
    if (BT_SERVICE_MODULE_COUNT == 0 || last_attempted >= BT_SERVICE_MODULE_COUNT) {
        return;
    }
    for (size_t idx = last_attempted + 1; idx > 0; idx--) {
        bt_service_module_slot_t *slot = &service->module[idx - 1];
        if (slot->ops == NULL || slot->ops->apply_visibility == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->apply_visibility(slot->ctx, connectable, discoverable);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Rollback visibility failed: module '%s' returned %s",
                     slot->ops->name, esp_err_to_name(ret));
        }
    }
}

esp_err_t bt_service_modules_apply_visibility(esp_bt_service_t *service)
{
    bool connectable = false;
    bool discoverable = false;

    xSemaphoreTake(service->lock, portMAX_DELAY);
    connectable = service->setup.connectable;
    discoverable = service->setup.discoverable;
    xSemaphoreGive(service->lock);

    return bt_service_modules_set_visibility(service, connectable, discoverable, NULL);
}

static uint32_t modules_up(const esp_bt_service_t *service)
{
    uint32_t bits = 0;

    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &service->module[i];
        if (slot->ops != NULL && slot->ops->is_up != NULL && slot->ops->is_up(slot->ctx)) {
            bits |= 1UL << i;
        }
    }
    return bits;
}

static const char *event_to_name(uint16_t event_id)
{
    switch (event_id) {
        case ESP_BT_SERVICE_EVENT_DEVICE_FOUND:
            return "DEVICE_FOUND";
        case ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED:
            return "DISCOVERY_STOPPED";
        case ESP_BT_SERVICE_EVENT_PEER_CONNECTED:
            return "PEER_CONNECTED";
        case ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED:
            return "PEER_DISCONNECTED";
        default:
            break;
    }
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const char *name = NULL;
        if (s_modules[i] != NULL && s_modules[i]->event_to_name != NULL) {
            name = s_modules[i]->event_to_name(event_id);
        }
        if (name != NULL) {
            return name;
        }
    }
    return NULL;
}

/* The service produces the audio its roles receive and consumes what they send. */
static esp_err_t media_get_role(esp_service_t *base, esp_media_role_t *out_role)
{
    esp_bt_service_t *service = (esp_bt_service_t *)base;
    ESP_RETURN_ON_FALSE(service != NULL && out_role != NULL, ESP_ERR_INVALID_ARG, TAG, "Get role failed: invalid arg");

    xSemaphoreTake(service->lock, portMAX_DELAY);
    uint32_t classic = service->setup.audio.classic.roles;
    esp_bt_audio_le_cfg_t le_cfg = service->setup.audio.le;
    xSemaphoreGive(service->lock);

    uint32_t role = ESP_MEDIA_ROLE_NONE;
    if ((classic & (ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF
                    | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_AG))
        != 0) {
        role |= ESP_MEDIA_ROLE_SRC;
    }
    if ((classic & (ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF
                    | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_AG))
        != 0) {
        role |= ESP_MEDIA_ROLE_SINK;
    }
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP
    if (le_cfg.user_case == ESP_BT_AUDIO_LE_USER_CASE_TMAP) {
        if ((le_cfg.roles & (ESP_BLE_AUDIO_TMAP_ROLE_UMR | ESP_BLE_AUDIO_TMAP_ROLE_BMR)) != 0) {
            role |= ESP_MEDIA_ROLE_SRC;
        }
        if ((le_cfg.roles & (ESP_BLE_AUDIO_TMAP_ROLE_UMS | ESP_BLE_AUDIO_TMAP_ROLE_BMS)) != 0) {
            role |= ESP_MEDIA_ROLE_SINK;
        }
        if ((le_cfg.roles & (ESP_BLE_AUDIO_TMAP_ROLE_CT | ESP_BLE_AUDIO_TMAP_ROLE_CG)) != 0) {
            if (le_cfg.snk_cnt > 0 || le_cfg.pacs.sink_enabled || (le_cfg.src_cnt == 0 && !le_cfg.pacs.source_enabled)) {
                role |= ESP_MEDIA_ROLE_SRC;
            }
            if (le_cfg.src_cnt > 0 || le_cfg.pacs.source_enabled || (le_cfg.snk_cnt == 0 && !le_cfg.pacs.sink_enabled)) {
                role |= ESP_MEDIA_ROLE_SINK;
            }
        }
        *out_role = (esp_media_role_t)role;
        return ESP_OK;
    }
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP */
    if ((le_cfg.roles & (ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK)) != 0) {
        role |= ESP_MEDIA_ROLE_SRC;
    }
    if ((le_cfg.roles & (ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER | ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT
                         | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SOURCE))
        != 0) {
        role |= ESP_MEDIA_ROLE_SINK;
    }
    *out_role = (esp_media_role_t)role;
    return ESP_OK;
}

static esp_err_t service_teardown(esp_bt_service_t *service)
{
    esp_err_t ret = modules_stop(service);
    if (ret != ESP_OK) {
        return ret;
    }
    /* Discovery leases block the hub client from closing and the hub from stopping. */
    ret = bt_service_discovery_release(service, ESP_BT_SERVICE_TECH_ALL);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = bt_service_discovery_unsubscribe(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = bt_service_host_teardown(service);
    if (ret != ESP_OK) {
        return ret;
    }
    bt_service_event_stop(service);
    return ESP_OK;
}

static esp_err_t service_on_start(esp_service_t *base)
{
    esp_bt_service_t *service = (esp_bt_service_t *)base;
    esp_err_t ret;

    service->starting = true;
    ret = bt_service_event_start(service);
    if (ret == ESP_OK) {
        ret = bt_service_host_bringup(service);
    }
    if (ret == ESP_OK) {
        ret = modules_start(service);
    }
    if (ret == ESP_OK) {
        ret = bt_service_host_open_client(service);
    }
    if (ret == ESP_OK) {
        ret = bt_service_host_apply_visibility(service);
    }
    if (ret == ESP_OK) {
        ret = bt_service_modules_apply_visibility(service);
    }
    if (ret == ESP_OK) {
        ret = bt_service_discovery_subscribe(service);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start '%s' failed: %s", bt_service_name(service), esp_err_to_name(ret));
        service_teardown(service);
    }
    service->starting = false;
    return ret;
}

static esp_err_t service_on_stop(esp_service_t *base)
{
    return service_teardown((esp_bt_service_t *)base);
}

static esp_err_t service_on_deinit(esp_service_t *base)
{
    esp_bt_service_t *service = (esp_bt_service_t *)base;
    esp_bt_service_t *expected = service;

#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    bt_service_mcp_deinit(service);
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */
    modules_deinit(service);
    bt_service_discovery_deinit(service);
    bt_service_event_deinit(service);
    if (service->lock != NULL) {
        vSemaphoreDelete(service->lock);
        service->lock = NULL;
    }
    atomic_compare_exchange_strong(&s_instance, &expected, NULL);
    return ESP_OK;
}

static const esp_service_ops_t s_service_ops = {
    .on_start      = service_on_start,
    .on_stop       = service_on_stop,
    .on_deinit     = service_on_deinit,
    .event_to_name = event_to_name,
};

static esp_err_t media_get_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                    esp_media_provider_t *out_provider)
{
    esp_bt_service_t *bt = (esp_bt_service_t *)service;
    ESP_RETURN_ON_FALSE(bt != NULL && out_provider != NULL, ESP_ERR_INVALID_ARG, TAG, "Get provider failed: invalid arg");
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &bt->module[i];
        if (slot->ops == NULL || slot->ops->get_provider == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->get_provider(bt, slot->ctx, stream, out_provider);
        if (ret != ESP_ERR_NOT_SUPPORTED) {
            return ret;
        }
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t media_set_request(esp_service_t *service, esp_media_stream_id_t stream,
                                   const esp_media_service_request_t *request)
{
    esp_bt_service_t *bt = (esp_bt_service_t *)service;
    ESP_RETURN_ON_FALSE(bt != NULL && request != NULL, ESP_ERR_INVALID_ARG, TAG, "Set request failed: invalid arg");
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &bt->module[i];
        if (slot->ops == NULL || slot->ops->set_request == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->set_request(bt, slot->ctx, stream, request);
        if (ret != ESP_ERR_NOT_SUPPORTED) {
            return ret;
        }
    }
    return ESP_ERR_NOT_SUPPORTED;
}

/* The first module that does not answer ESP_ERR_NOT_SUPPORTED owns the stream. */
static esp_err_t media_set_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                    const esp_media_provider_t *provider)
{
    esp_bt_service_t *bt = (esp_bt_service_t *)service;
    ESP_RETURN_ON_FALSE(bt != NULL && (provider == NULL || provider->ops != NULL), ESP_ERR_INVALID_ARG, TAG,
                        "Set provider failed: invalid arg");
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &bt->module[i];
        if (slot->ops == NULL || slot->ops->set_provider == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->set_provider(bt, slot->ctx, stream, provider);
        if (ret != ESP_ERR_NOT_SUPPORTED) {
            return ret;
        }
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t media_get_request(esp_service_t *service, esp_media_stream_id_t stream,
                                   esp_media_service_request_t *out_request)
{
    esp_bt_service_t *bt = (esp_bt_service_t *)service;
    ESP_RETURN_ON_FALSE(bt != NULL && out_request != NULL, ESP_ERR_INVALID_ARG, TAG, "Get request failed: invalid arg");
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        const bt_service_module_slot_t *slot = &bt->module[i];
        if (slot->ops == NULL || slot->ops->get_request == NULL) {
            continue;
        }
        esp_err_t ret = slot->ops->get_request(bt, slot->ctx, stream, out_request);
        if (ret != ESP_ERR_NOT_SUPPORTED) {
            return ret;
        }
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static const esp_media_service_ops_t s_media_ops = {
    .get_role     = media_get_role,
    .get_provider = media_get_provider,
    .set_provider = media_set_provider,
    .set_request  = media_set_request,
    .get_request  = media_get_request,
};

esp_err_t esp_bt_service_create(const esp_bt_service_cfg_t *cfg, esp_bt_service_t **out_service)
{
    ESP_RETURN_ON_FALSE(out_service != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out_service is NULL");

    esp_bt_service_t *service = calloc(1, sizeof(*service));
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_NO_MEM, TAG, "Create failed: no mem");

    esp_bt_service_t *expected = NULL;
    if (!atomic_compare_exchange_strong(&s_instance, &expected, service)) {
        free(service);
        ESP_LOGE(TAG, "Create failed: a service instance already exists");
        return ESP_ERR_INVALID_STATE;
    }

    esp_bt_service_cfg_t local = cfg ? *cfg : (esp_bt_service_cfg_t)ESP_BT_SERVICE_CFG_DEFAULT();
    const char *name = (local.name != NULL) ? local.name : ESP_BT_SERVICE_NAME;
    service->host_mode = local.host_mode;
    service->hub_config = local.host_config;
#if SOC_BLE_ISO_SUPPORTED
    if (local.host_config.controller_config.ble.iso_config != NULL) {
        service->ble_iso_config = *local.host_config.controller_config.ble.iso_config;
        service->hub_config.controller_config.ble.iso_config = &service->ble_iso_config;
    }
#endif  /* SOC_BLE_ISO_SUPPORTED */
    service->setup = (esp_bt_service_setup_t)ESP_BT_SERVICE_SETUP_DEFAULT();
    service->backend = bt_service_backend_default();
    service->lock = xSemaphoreCreateMutex();
    for (size_t i = 0; i < BT_SERVICE_MODULE_COUNT; i++) {
        service->module[i].ops = s_modules[i];
    }

    esp_err_t ret = ESP_ERR_NO_MEM;
    if (service->lock != NULL) {
        ret = bt_service_discovery_init(service);
    }
    if (ret == ESP_OK) {
        esp_media_service_config_t media_cfg = ESP_MEDIA_SERVICE_CONFIG_DEFAULT();
        media_cfg.name = name;
        media_cfg.service_ops = &s_service_ops;
        media_cfg.media_ops = &s_media_ops;
        if (ret == ESP_OK) {
            ret = esp_media_service_init(&service->media, &media_cfg);
        }
    }
    if (ret == ESP_OK) {
        ret = bt_service_event_init(service);
        if (ret == ESP_OK) {
            ret = modules_init(service);
        }
        if (ret != ESP_OK) {
            esp_media_service_deinit(ESP_SERVICE_BASE(service));
        }
    } else {
        service_on_deinit(ESP_SERVICE_BASE(service));
    }
#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    if (ret == ESP_OK) {
        bt_service_mcp_init(service);
    }
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create '%s' failed: %s", name, esp_err_to_name(ret));
        free(service);
        return ret;
    }
    *out_service = service;
    ESP_LOGI(TAG, "Create '%s': service initialized", bt_service_name(service));
    return ESP_OK;
}

esp_err_t esp_bt_service_destroy(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: service is NULL");

    char name[32];
    strlcpy(name, bt_service_name(service), sizeof(name));
    esp_err_t ret = esp_media_service_deinit(ESP_SERVICE_BASE(service));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Destroy '%s' failed: %s", name, esp_err_to_name(ret));
        return ret;
    }
    free(service);
    ESP_LOGI(TAG, "Destroy '%s': service released", name);
    return ESP_OK;
}

esp_err_t esp_bt_service_apply_setup(esp_bt_service_t *service, const esp_bt_service_setup_t *setup)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Apply setup failed: service is NULL");

    esp_err_t ret = ESP_OK;
    xSemaphoreTake(service->lock, portMAX_DELAY);
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    if (service->starting || esp_service_get_state(ESP_SERVICE_BASE(service), &state) != ESP_OK ||
        state != ESP_SERVICE_STATE_INITIALIZED) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        service->setup = setup ? *setup : (esp_bt_service_setup_t)ESP_BT_SERVICE_SETUP_DEFAULT();
    }
    xSemaphoreGive(service->lock);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Apply setup failed: service '%s' is not stopped", bt_service_name(service));
    }
    return ret;
}

esp_err_t esp_bt_service_get_status(esp_bt_service_t *service, esp_bt_service_status_t *out_status)
{
    ESP_RETURN_ON_FALSE(service != NULL && out_status != NULL, ESP_ERR_INVALID_ARG, TAG, "Get status failed: invalid arg");

    memset(out_status, 0, sizeof(*out_status));
    esp_err_t ret = esp_service_get_state(ESP_SERVICE_BASE(service), &out_status->state);
    if (ret != ESP_OK) {
        return ret;
    }
    xSemaphoreTake(service->lock, portMAX_DELAY);
    out_status->host_mode = service->host_mode;
    out_status->connectable = service->setup.connectable;
    out_status->discoverable = service->setup.discoverable;
    out_status->discovering = service->discovering;
    for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES; i++) {
        if (service->device[i].info.addr[0] != '\0') {
            out_status->devices++;
        }
    }
    xSemaphoreGive(service->lock);
    out_status->modules_up = modules_up(service);
    return service->backend->hub_state_get(&out_status->host_state);
}
