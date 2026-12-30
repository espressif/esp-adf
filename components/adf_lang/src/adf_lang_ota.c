/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"

#include "esp_ota_ops.h"
#include "esp_ota_service.h"
#include "esp_ota_service_checker_app.h"
#include "esp_ota_service_source_http.h"
#include "esp_ota_service_target_app.h"
#include "esp_service.h"

#include "adf_lang_core.h"
#include "adf_lang_ota.h"

#define OTA_SERVICE_NAME   "adf_lang_ota"
#define OTA_PERCENT_FULL   100
#define OTA_PROGRESS_TEXT  24

enum { OTA_PENDING,
       OTA_READY,
       OTA_NOT_UPDATED };

/**
 * @brief  OTA binding handle
 */
struct adf_lang_ota {
    esp_ota_service_t        *svc;            /*!< OTA service */
    adf_event_sub_token_t     event_sub;      /*!< Exact Event Hub subscription */
    uint32_t                  gen;            /*!< Service instance generation */
    char                     *cert_pem;       /*!< Owned copy of CA certificate */
    bool                      check_version;  /*!< Attach the app version checker to the upgrade item */
    bool                      armed;          /*!< An upgrade list is set */
    atomic_int                result;         /*!< Terminal outcome from SESSION_END */
    adf_lang_cleanup_entry_t  cleanup;        /*!< Deferred rollback entry */
};

static const char *TAG = "ADF_LANG_OTA";

static void ota_event_handler(const adf_event_t *event, void *ctx)
{
    struct adf_lang_ota *h = (struct adf_lang_ota *)ctx;
    const esp_ota_service_event_t *e = event->payload;
    if (h == NULL || e == NULL || event->payload_len < sizeof(*e)) {
        return;
    }
    switch (e->id) {
        case ESP_OTA_SERVICE_EVT_SESSION_BEGIN:
            adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_OTA, h, h->gen, ADF_LANG_OP_INVALID,
                                  ADF_LANG_OTA_EVT_BEGIN, -1, ESP_OK, 0, NULL, false);
            break;
        case ESP_OTA_SERVICE_EVT_ITEM_VER_CHECK:
            adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_OTA, h, h->gen, ADF_LANG_OP_INVALID,
                                  ADF_LANG_OTA_EVT_CHECKED, -1, e->error,
                                  e->ver_check.upgrade_available ? 1 : 0, NULL, false);
            break;
        case ESP_OTA_SERVICE_EVT_ITEM_BEGIN:
            adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_OTA, h, h->gen, ADF_LANG_OP_INVALID,
                                  ADF_LANG_OTA_EVT_DOWNLOAD, -1, ESP_OK, 0, e->item_label, false);
            break;
        case ESP_OTA_SERVICE_EVT_ITEM_PROGRESS: {
            uint32_t written = e->progress.bytes_written;
            uint32_t total = e->progress.total_bytes;
            bool known = total != UINT32_MAX && total > 0;
            char text[OTA_PROGRESS_TEXT];
            if (known) {
                snprintf(text, sizeof(text), "%u/%u", (unsigned)written, (unsigned)total);
            } else {
                snprintf(text, sizeof(text), "%u/?", (unsigned)written);
            }
            uint32_t percent = known ? (uint32_t)((uint64_t)written * OTA_PERCENT_FULL / total) : 0;
            adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_OTA, h, h->gen, ADF_LANG_OP_INVALID,
                                  ADF_LANG_OTA_EVT_PROGRESS, -1, ESP_OK, percent, text, true);
            break;
        }
        case ESP_OTA_SERVICE_EVT_ITEM_END:
            adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_OTA, h, h->gen, ADF_LANG_OP_INVALID,
                                  ADF_LANG_OTA_EVT_WRITTEN, -1, e->error,
                                  (uint32_t)e->item_end.status, e->item_label, false);
            break;
        case ESP_OTA_SERVICE_EVT_SESSION_END: {
            bool success = e->session_end.success_count > 0 && e->session_end.failed_count == 0;
            bool ready = success && !e->session_end.aborted;
            atomic_store(&h->result, ready ? OTA_READY : OTA_NOT_UPDATED);
            adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_OTA, h, h->gen, ADF_LANG_OP_INVALID,
                                  ADF_LANG_OTA_EVT_END, -1, e->error, ready ? 1 : 0, NULL, false);
            break;
        }
        default:
            break;
    }
}

static void ota_reap_finished_session(adf_lang_ota_handle_t handle)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    if (esp_service_get_state(ESP_SERVICE_BASE(handle->svc), &state) == ESP_OK &&
        ((state == ESP_SERVICE_STATE_RUNNING && atomic_load(&handle->result) != OTA_PENDING) ||
         state == ESP_SERVICE_STATE_ERROR) &&
        esp_service_stop(ESP_SERVICE_BASE(handle->svc)) == ESP_OK) {
        atomic_store(&handle->result, OTA_PENDING);
    }
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(ota)

esp_err_t adf_lang_ota_create(const adf_lang_ota_cfg_t *cfg, adf_lang_ota_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    adf_lang_ota_cfg_t local = ADF_LANG_OTA_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    struct adf_lang_ota *h = calloc(1, sizeof(*h));
    ESP_RETURN_ON_FALSE(h != NULL, ESP_ERR_NO_MEM, TAG, "Create failed: no memory for handle");
    esp_err_t ret = adf_lang_core_acquire_publisher(ADF_LANG_EVENT_SRC_OTA, h, &h->gen);
    if (ret != ESP_OK) {
        free(h);
        ESP_LOGE(TAG, "Create failed: acquire publisher returned %s", esp_err_to_name(ret));
        return ret;
    }
    atomic_init(&h->result, OTA_PENDING);
    h->check_version = local.check_version;
    esp_ota_service_cfg_t svc_cfg = ESP_OTA_SERVICE_CFG_DEFAULT();
    svc_cfg.name = OTA_SERVICE_NAME;
    ret = esp_ota_service_create(&svc_cfg, &h->svc);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: OTA service returned %s", esp_err_to_name(ret));
    ret = adf_lang_core_subscribe_ex(ESP_SERVICE_BASE(h->svc), ota_event_handler, h, &h->event_sub);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: event subscription rejected");
    *out = h;
    return ESP_OK;

fail:
    ADF_LANG_ROLLBACK_CREATE(ota, h);
    return ret;
}

esp_err_t adf_lang_ota_destroy(adf_lang_ota_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: handle is NULL");
    esp_service_t *svc = ESP_SERVICE_BASE(handle->svc);
    esp_err_t ret = adf_lang_core_teardown_subscription(svc, &handle->event_sub, handle, handle->gen);
    ESP_RETURN_ON_ERROR(ret, TAG, "Destroy failed: event subscription teardown returned %s", esp_err_to_name(ret));
    if (handle->svc != NULL) {
        /* On error the OTA service keeps its worker and list; only ESP_OK invalidates it. */
        esp_err_t dret = esp_ota_service_destroy(handle->svc);
        ESP_RETURN_ON_ERROR(dret, TAG, "Destroy failed: OTA service returned %s", esp_err_to_name(dret));
        handle->svc = NULL;
    }
    free(handle->cert_pem);
    adf_lang_core_release_publisher(ADF_LANG_EVENT_SRC_OTA, handle);
    free(handle);
    return ESP_OK;
}

esp_err_t adf_lang_ota_set_url(adf_lang_ota_handle_t handle, const char *url, const char *cert_pem)
{
    ESP_RETURN_ON_FALSE(handle != NULL && handle->svc != NULL && url != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Set URL failed: handle or url is NULL");
    ota_reap_finished_session(handle);
    char *cert_copy = NULL;
    if (cert_pem != NULL) {
        cert_copy = strdup(cert_pem);
        ESP_RETURN_ON_FALSE(cert_copy != NULL, ESP_ERR_NO_MEM, TAG, "Set URL failed: no memory for cert_pem");
    }
    esp_ota_upgrade_item_t item = {.uri = url};
    esp_ota_service_source_http_cfg_t http = {.cert_pem = cert_copy};
    esp_ota_service_target_app_cfg_t app = {.bulk_flash_erase = true};
    esp_err_t ret = esp_ota_service_source_http_create(&http, &item.source);
    if (ret == ESP_OK) {
        ret = esp_ota_service_target_app_create(&app, &item.target);
    }
    if (ret == ESP_OK && handle->check_version) {
        item.checker = esp_ota_service_checker_app_create(NULL);
        if (!item.checker) {
            ret = ESP_ERR_NO_MEM;
        }
    }
    if (ret != ESP_OK) {
        if (item.source && item.source->destroy) {
            item.source->destroy(item.source);
        }
        if (item.target && item.target->destroy) {
            item.target->destroy(item.target);
        }
        if (item.checker && item.checker->destroy) {
            item.checker->destroy(item.checker);
        }
    } else {
        ret = esp_ota_service_set_upgrade_list(handle->svc, &item, 1);
    }
    if (ret != ESP_OK) {
        free(cert_copy);
        ESP_LOGE(TAG, "Set URL failed: upgrade list rejected: %s", esp_err_to_name(ret));
        return ret;
    }
    free(handle->cert_pem);
    handle->cert_pem = cert_copy;
    handle->armed = true;
    return ESP_OK;
}

bool adf_lang_ota_has_update_slot(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    return running && next && next->address != running->address &&
           esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL) != NULL;
}

esp_err_t adf_lang_ota_start(adf_lang_ota_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL && handle->svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Start failed: bad handle");
    ESP_RETURN_ON_FALSE(handle->armed, ESP_ERR_INVALID_STATE, TAG, "Start failed: call adf_lang_ota_set_url() first");
    ESP_RETURN_ON_FALSE(adf_lang_ota_has_update_slot(), ESP_ERR_NOT_SUPPORTED, TAG,
                        "OTA requires otadata and an inactive app slot");
    ota_reap_finished_session(handle);
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    esp_err_t ret = esp_service_get_state(ESP_SERVICE_BASE(handle->svc), &state);
    ESP_RETURN_ON_ERROR(ret, TAG, "Start failed: get state returned %s", esp_err_to_name(ret));
    if (state == ESP_SERVICE_STATE_INITIALIZED) {
        atomic_store(&handle->result, OTA_PENDING);
    }
    ret = esp_service_start(ESP_SERVICE_BASE(handle->svc));
    ESP_RETURN_ON_ERROR(ret, TAG, "Start failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_ota_get_progress(adf_lang_ota_handle_t handle, adf_lang_ota_progress_t *out)
{
    ESP_RETURN_ON_FALSE(handle && out, ESP_ERR_INVALID_ARG, TAG, "Invalid OTA query");
    int result = atomic_load(&handle->result);
    out->done = result != OTA_PENDING;
    out->ready = result == OTA_READY;
    return esp_ota_service_get_progress(handle->svc, &out->written, &out->total, &out->percent);
}

esp_err_t adf_lang_ota_stop(adf_lang_ota_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL && handle->svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Stop failed: bad handle");
    return esp_service_stop(ESP_SERVICE_BASE(handle->svc));
}

esp_err_t adf_lang_ota_confirm(void)
{
    esp_err_t ret = esp_ota_service_confirm_update();
    if (ret == ESP_ERR_INVALID_STATE) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "Confirm failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_ota_rollback(void)
{
    esp_err_t ret = esp_ota_service_rollback();
    ESP_RETURN_ON_ERROR(ret, TAG, "Rollback failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_ota_is_pending(bool *out_pending)
{
    ESP_RETURN_ON_FALSE(out_pending != NULL, ESP_ERR_INVALID_ARG, TAG, "Is pending failed: out_pending is NULL");
    esp_err_t ret = esp_ota_service_is_pending_verify(out_pending);
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        *out_pending = false;
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "Is pending failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

void *adf_lang_ota_native(adf_lang_ota_handle_t handle)
{
    return handle != NULL ? handle->svc : NULL;
}

uint32_t adf_lang_ota_get_instance_gen(adf_lang_ota_handle_t handle)
{
    return handle != NULL ? handle->gen : 0U;
}
