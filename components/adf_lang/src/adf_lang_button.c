/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>

#include "esp_check.h"
#include "esp_log.h"

#include "esp_button_service.h"
#include "esp_service.h"

#include "adf_lang_button.h"
#include "adf_lang_core.h"

#define BUTTON_SERVICE_NAME  "adf_lang_button"

_Static_assert((int)ADF_LANG_BUTTON_EVT_PRESS_END == (int)ESP_BUTTON_SERVICE_EVT_PRESS_END, "Button events drifted");
_Static_assert(ADF_LANG_BUTTON_EVT_BIT(ADF_LANG_BUTTON_EVT_LONG_PRESS_UP) == ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_UP,
               "Button event bits drifted");

/**
 * @brief  Button binding handle
 */
struct adf_lang_button {
    esp_button_service_t     *svc;        /*!< Button service */
    adf_event_sub_token_t     event_sub;  /*!< Exact Event Hub subscription */
    uint32_t                  gen;        /*!< Service instance generation */
    adf_lang_cleanup_entry_t  cleanup;    /*!< Deferred rollback entry */
};

static const char *TAG = "ADF_LANG_BUTTON";

static void button_event_handler(const adf_event_t *event, void *ctx)
{
    struct adf_lang_button *h = (struct adf_lang_button *)ctx;
    if (h == NULL || event->event_id < ESP_BUTTON_SERVICE_EVT_PRESS_DOWN ||
        event->event_id > ESP_BUTTON_SERVICE_EVT_PRESS_END) {
        return;
    }
    const esp_button_service_payload_t *p = event->payload;
    const char *label = (p != NULL && event->payload_len >= sizeof(*p)) ? p->label : NULL;
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_BUTTON, h, h->gen, ADF_LANG_OP_INVALID,
                          (int32_t)event->event_id, -1, ESP_OK, 0, label, false);
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(button)

esp_err_t adf_lang_button_create(const adf_lang_button_cfg_t *cfg, adf_lang_button_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    adf_lang_button_cfg_t local = ADF_LANG_BUTTON_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    struct adf_lang_button *h = calloc(1, sizeof(*h));
    ESP_RETURN_ON_FALSE(h != NULL, ESP_ERR_NO_MEM, TAG, "Create failed: no memory for handle");
    esp_err_t ret = adf_lang_core_acquire_publisher(ADF_LANG_EVENT_SRC_BUTTON, h, &h->gen);
    if (ret != ESP_OK) {
        free(h);
        ESP_LOGE(TAG, "Create failed: acquire publisher returned %s", esp_err_to_name(ret));
        return ret;
    }
    esp_button_service_cfg_t svc_cfg = {
        .name = BUTTON_SERVICE_NAME,
        .event_mask = local.events,
    };
    ret = esp_button_service_create(&svc_cfg, &h->svc);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: button service returned %s", esp_err_to_name(ret));
    ret = adf_lang_core_subscribe_ex(ESP_SERVICE_BASE(h->svc), button_event_handler, h, &h->event_sub);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: event subscription rejected");
    *out = h;
    return ESP_OK;

fail:
    ADF_LANG_ROLLBACK_CREATE(button, h);
    return ret;
}

esp_err_t adf_lang_button_destroy(adf_lang_button_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: handle is NULL");
    esp_service_t *svc = ESP_SERVICE_BASE(handle->svc);
    esp_err_t ret = adf_lang_core_teardown_subscription(svc, &handle->event_sub, handle, handle->gen);
    ESP_RETURN_ON_ERROR(ret, TAG, "Destroy failed: event subscription teardown returned %s", esp_err_to_name(ret));
    if (handle->svc != NULL) {
        esp_err_t dret = esp_button_service_destroy(handle->svc);
        ESP_RETURN_ON_ERROR(dret, TAG, "Destroy failed: button service returned %s", esp_err_to_name(dret));
    }
    adf_lang_core_release_publisher(ADF_LANG_EVENT_SRC_BUTTON, handle);
    free(handle);
    return ESP_OK;
}

esp_err_t adf_lang_button_start(adf_lang_button_handle_t handle)
{
    return esp_service_start(adf_lang_button_native(handle));
}

esp_err_t adf_lang_button_stop(adf_lang_button_handle_t handle)
{
    return esp_service_stop(adf_lang_button_native(handle));
}

void *adf_lang_button_native(adf_lang_button_handle_t handle)
{
    return handle != NULL ? handle->svc : NULL;
}

uint32_t adf_lang_button_get_instance_gen(adf_lang_button_handle_t handle)
{
    return handle != NULL ? handle->gen : 0U;
}
