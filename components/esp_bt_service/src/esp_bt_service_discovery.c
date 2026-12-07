/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "esp_bt_service_priv.h"

static const char *TAG = "BT_SVC_DISCOVERY";

#define INQUIRY_UNIT_MS               1280
#define SCAN_INTERVAL                 0x10
#define SCAN_WINDOW                   0x10
#define ADV_TYPE_INCOMP_UUIDS16       0x02
#define ADV_TYPE_COMP_UUIDS16         0x03
#define ADV_TYPE_SHORT_NAME           0x08
#define ADV_TYPE_COMPLETE_NAME        0x09
#define ADV_TYPE_SVC_DATA_UUID16      0x16
#define ADV_TYPE_BROADCAST_NAME       0x30
#define ADV_UUID_BASS                 0x184FU
#define ADV_UUID_PACS                 0x1850U
#define ADV_UUID_BROADCAST_AUDIO      0x1852U
#define ADV_UUID_TMAS                 0x1855U
#define ADVERTISE_MAX_NAME_LEN        31

/**
 * @brief  Classic inquiry result queued with its discovery generation
 */
typedef struct {
    uint32_t                     gen;     /*!< Generation of the Classic discovery that queued the result */
    bt_service_inquiry_result_t  result;  /*!< Inquiry result copied from the GAP callback */
} bt_service_classic_result_msg_t;

_Static_assert(sizeof(bt_service_classic_result_msg_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "Classic discovery result does not fit in one event message");
_Static_assert(sizeof(bt_service_le_report_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "LE discovery report does not fit in one event message");

/**
 * @brief  Explicit discovery stop waiting for the event task
 */
struct bt_service_stop_note {
    struct bt_service_stop_note *next;            /*!< Next stop, in call order */
    esp_bt_service_tech_t        tech;            /*!< Technologies whose leases were released */
    esp_err_t                    classic_reason;  /*!< Reason published for Classic */
    esp_err_t                    le_reason;       /*!< Reason published for LE */
};

static void stop_notes_free(bt_service_stop_note_t *note)
{
    while (note != NULL) {
        bt_service_stop_note_t *next = note->next;
        free(note);
        note = next;
    }
}

static void classic_gap_cb(uint32_t event, void *param, void *ctx);
static void le_gap_cb(uint32_t event, void *param, void *ctx);
static void signal_done(esp_bt_service_t *service, uint8_t event, uint32_t gen);

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* Both run on the esp_timer task and must not block. */
static void classic_timer_cb(void *arg)
{
    esp_bt_service_t *service = arg;
    uint32_t gen = atomic_load_explicit(&service->classic_disc_gen, memory_order_acquire);

    signal_done(service, BT_SERVICE_CORE_CLASSIC_DONE, gen);
}

static void le_timer_cb(void *arg)
{
    esp_bt_service_t *service = arg;
    uint32_t gen = atomic_load_explicit(&service->le_disc_gen, memory_order_acquire);

    signal_done(service, BT_SERVICE_CORE_LE_DONE, gen);
}

#if !((ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)) || \
      (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 6) && ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)))
static void timer_barrier_cb(void *arg)
{
    xSemaphoreGive((SemaphoreHandle_t)arg);
}
#endif

static void stop_timer_quiescent(esp_timer_handle_t timer)
{
    if (timer == NULL) {
        return;
    }
#if (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)) || \
    (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 6) && ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0))
    esp_err_t ret = esp_timer_stop_blocking(timer, portMAX_DELAY);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Stop discovery timer failed: %s", esp_err_to_name(ret));
    }
#else
    esp_timer_stop(timer);
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (done == NULL) {
        ESP_LOGW(TAG, "Create timer barrier semaphore failed: no mem");
        return;
    }
    const esp_timer_create_args_t barrier_args = {
        .callback = timer_barrier_cb,
        .arg = done,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "bt_disc_sync",
    };
    esp_timer_handle_t barrier = NULL;
    esp_err_t ret = esp_timer_create(&barrier_args, &barrier);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Create timer barrier failed: %s", esp_err_to_name(ret));
        vSemaphoreDelete(done);
        return;
    }
    ret = esp_timer_start_once(barrier, 0);
    if (ret == ESP_OK) {
        xSemaphoreTake(done, portMAX_DELAY);
    } else {
        ESP_LOGW(TAG, "Start timer barrier failed: %s", esp_err_to_name(ret));
    }
    esp_timer_stop(barrier);
    esp_timer_delete(barrier);
    vSemaphoreDelete(done);
#endif
}

esp_err_t bt_service_discovery_init(esp_bt_service_t *service)
{
    const esp_timer_create_args_t classic_args = {
        .callback = classic_timer_cb,
        .arg = service,
        .name = "bt_disc_cls",
        .skip_unhandled_events = true,
    };
    const esp_timer_create_args_t le_args = {
        .callback = le_timer_cb,
        .arg = service,
        .name = "bt_disc_le",
        .skip_unhandled_events = true,
    };

    service->classic_timer = NULL;
    service->le_timer = NULL;
    service->disc_lock = NULL;
    esp_err_t ret = esp_timer_create(&classic_args, &service->classic_timer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create Classic discovery timer failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_timer_create(&le_args, &service->le_timer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create LE discovery timer failed: %s", esp_err_to_name(ret));
        bt_service_discovery_deinit(service);
        return ret;
    }
    service->disc_lock = xSemaphoreCreateMutex();
    if (service->disc_lock == NULL) {
        ESP_LOGE(TAG, "Create discovery lock failed: no mem");
        bt_service_discovery_deinit(service);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void bt_service_discovery_deinit(esp_bt_service_t *service)
{
    if (service->lock != NULL) {
        xSemaphoreTake(service->lock, portMAX_DELAY);
    }
    bt_service_stop_note_t *pending = service->stop_note_head;
    service->stop_note_head = NULL;
    service->stop_note_tail = NULL;
    if (service->lock != NULL) {
        xSemaphoreGive(service->lock);
    }
    stop_notes_free(pending);

    if (service->classic_timer != NULL) {
        stop_timer_quiescent(service->classic_timer);
        esp_timer_delete(service->classic_timer);
        service->classic_timer = NULL;
    }
    if (service->le_timer != NULL) {
        stop_timer_quiescent(service->le_timer);
        esp_timer_delete(service->le_timer);
        service->le_timer = NULL;
    }
    if (service->disc_lock != NULL) {
        vSemaphoreDelete(service->disc_lock);
        service->disc_lock = NULL;
    }
}

void bt_service_discovery_reset(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    memset(service->device, 0, sizeof(service->device));
    service->discovering = 0;
    atomic_store_explicit(&service->classic_disc_gen, 0, memory_order_release);
    atomic_store_explicit(&service->le_disc_gen, 0, memory_order_release);
    atomic_store_explicit(&service->classic_done_gen, 0, memory_order_release);
    atomic_store_explicit(&service->le_done_gen, 0, memory_order_release);
    bt_service_stop_note_t *pending = service->stop_note_head;
    service->stop_note_head = NULL;
    service->stop_note_tail = NULL;
    xSemaphoreGive(service->lock);
    stop_notes_free(pending);
}

esp_err_t bt_service_discovery_subscribe(esp_bt_service_t *service)
{
    const bt_service_backend_t *backend = service->backend;
    esp_err_t ret = ESP_OK;

    if (backend->classic_discovery_supported()) {
        ret = backend->gap_subscribe(ESP_BT_HUB_GAP_DOMAIN_CLASSIC, classic_gap_cb, service, &service->classic_sub);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Subscribe Classic GAP failed: %s", esp_err_to_name(ret));
            return ret;
        }
    }
    if (backend->le_scan_supported()) {
        ret = backend->gap_subscribe(ESP_BT_HUB_GAP_DOMAIN_BLE, le_gap_cb, service, &service->le_sub);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Subscribe LE GAP failed: %s", esp_err_to_name(ret));
            bt_service_discovery_unsubscribe(service);
        }
    }
    return ret;
}

esp_err_t bt_service_discovery_unsubscribe(esp_bt_service_t *service)
{
    const bt_service_backend_t *backend = service->backend;
    esp_err_t first = ESP_OK;
    esp_err_t ret;

    if (service->le_sub != NULL) {
        ret = backend->gap_unsubscribe(service->le_sub);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Unsubscribe LE GAP failed: %s", esp_err_to_name(ret));
            first = ret;
        } else {
            service->le_sub = NULL;
        }
    }
    if (service->classic_sub != NULL) {
        ret = backend->gap_unsubscribe(service->classic_sub);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Unsubscribe Classic GAP failed: %s", esp_err_to_name(ret));
            first = (first == ESP_OK) ? ret : first;
        } else {
            service->classic_sub = NULL;
        }
    }
    return first;
}

static uint32_t active_classic_gen(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    uint32_t gen = (service->discovering & ESP_BT_SERVICE_TECH_CLASSIC) != 0
                       ? atomic_load_explicit(&service->classic_disc_gen, memory_order_acquire)
                       : 0;
    xSemaphoreGive(service->lock);
    return gen;
}

static uint32_t active_le_gen(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    uint32_t gen = (service->discovering & ESP_BT_SERVICE_TECH_LE) != 0
                       ? atomic_load_explicit(&service->le_disc_gen, memory_order_acquire)
                       : 0;
    xSemaphoreGive(service->lock);
    return gen;
}

static void classic_gap_cb(uint32_t event, void *param, void *ctx)
{
    esp_bt_service_t *service = ctx;
    bt_service_inquiry_result_t result;

    switch (service->backend->classic_gap_result(event, param, &result)) {
        case BT_SERVICE_GAP_REPORT: {
            uint32_t gen = active_classic_gen(service);
            if (gen != 0) {
                bt_service_classic_result_msg_t msg = {
                    .gen = gen,
                    .result = result,
                };
                bt_service_post(service, BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_CLASSIC_RESULT, &msg, sizeof(msg));
            }
            break;
        }
        case BT_SERVICE_GAP_ENDED: {
            uint32_t gen = active_classic_gen(service);
            if (gen != 0) {
                signal_done(service, BT_SERVICE_CORE_CLASSIC_DONE, gen);
            }
            break;
        }
        default:
            break;
    }
}

static void le_gap_cb(uint32_t event, void *param, void *ctx)
{
    esp_bt_service_t *service = ctx;
    esp_bt_hub_le_adv_report_t report;
    bt_service_le_report_t msg = {0};

    if (service->backend->adv_report_parse(event, param, &report) != ESP_OK || report.data == NULL) {
        return;
    }
    memcpy(msg.addr, report.addr, sizeof(msg.addr));
    msg.addr_type = report.addr_type;
    msg.rssi = report.rssi;
    msg.data_len = (report.data_len < sizeof(msg.data)) ? (uint16_t)report.data_len : (uint16_t)sizeof(msg.data);
    memcpy(msg.data, report.data, msg.data_len);
    uint32_t gen = active_le_gen(service);
    if (gen == 0) {
        return;
    }
    msg.gen = gen;
    bt_service_post(service, BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_LE_RESULT, &msg,
                    offsetof(bt_service_le_report_t, data) + msg.data_len);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le24(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

/* The complete local name wins over the shortened one. */
static bool adv_parse(const uint8_t *data, size_t len, char out_name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN],
                      esp_bt_service_le_audio_info_t *out_le)
{
    const uint8_t *complete = NULL;
    const uint8_t *shortened = NULL;
    uint8_t complete_len = 0;
    uint8_t shortened_len = 0;
    size_t i = 0;

    memset(out_le, 0, sizeof(*out_le));
    out_le->broadcast_id = ESP_BT_SERVICE_BROADCAST_ID_INVALID;

    while (i + 1 < len) {
        uint8_t field_len = data[i];
        if (field_len == 0 || i + 1 + field_len > len) {
            break;
        }
        uint8_t type = data[i + 1];
        const uint8_t *val = &data[i + 2];
        uint8_t val_len = field_len - 1;
        if (type == ADV_TYPE_COMPLETE_NAME && complete == NULL) {
            complete = val;
            complete_len = val_len;
        } else if (type == ADV_TYPE_SHORT_NAME && shortened == NULL) {
            shortened = val;
            shortened_len = val_len;
        } else if (type == ADV_TYPE_BROADCAST_NAME && out_le->broadcast_name[0] == '\0') {
            size_t copy = (val_len < sizeof(out_le->broadcast_name) - 1)
                              ? val_len
                              : (sizeof(out_le->broadcast_name) - 1);
            memcpy(out_le->broadcast_name, val, copy);
            out_le->broadcast_name[copy] = '\0';
        } else if (type == ADV_TYPE_INCOMP_UUIDS16 || type == ADV_TYPE_COMP_UUIDS16) {
            for (uint8_t off = 0; off + 2 <= val_len; off += 2) {
                uint16_t uuid = read_le16(&val[off]);
                if (uuid == ADV_UUID_BASS) {
                    out_le->bass_included = true;
                } else if (uuid == ADV_UUID_PACS) {
                    out_le->pacs_included = true;
                }
            }
        } else if (type == ADV_TYPE_SVC_DATA_UUID16 && val_len >= 2) {
            uint16_t uuid = read_le16(val);
            if (uuid == ADV_UUID_BROADCAST_AUDIO && val_len >= 5) {
                out_le->broadcast_id = read_le24(&val[2]);
            } else if (uuid == ADV_UUID_BASS) {
                out_le->bass_included = true;
            } else if (uuid == ADV_UUID_TMAS && val_len >= 4) {
                out_le->tmap_role = read_le16(&val[2]);
            }
        }
        i += 1 + field_len;
    }
    out_le->is_le_audio = out_le->pacs_included || out_le->bass_included || out_le->tmap_role != 0
                          || out_le->broadcast_name[0] != '\0'
                          || out_le->broadcast_id != ESP_BT_SERVICE_BROADCAST_ID_INVALID;
    const uint8_t *name = (complete != NULL) ? complete : shortened;
    if (name == NULL) {
        return false;
    }
    size_t copy = (complete != NULL) ? complete_len : shortened_len;
    if (copy > ADVERTISE_MAX_NAME_LEN) {
        copy = ADVERTISE_MAX_NAME_LEN;
    }
    memcpy(out_name, name, copy);
    out_name[copy] = '\0';
    return true;
}

/* Runs under the lock. */
static void slot_reset(bt_service_device_t *dev, const char *addr)
{
    memset(dev, 0, sizeof(*dev));
    strlcpy(dev->info.addr, addr, sizeof(dev->info.addr));
    dev->info.rssi = INT8_MIN;
    dev->info.le_audio.broadcast_id = ESP_BT_SERVICE_BROADCAST_ID_INVALID;
}

/* Runs under the lock: the entry to drop when the table is full. */
static bt_service_device_t *evictable(esp_bt_service_t *service)
{
    bt_service_device_t *nameless = NULL;
    bt_service_device_t *named = NULL;

    for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES; i++) {
        bt_service_device_t *dev = &service->device[i];
        if (dev->info.addr[0] == '\0' || dev->info.connected) {
            continue;
        }
        bt_service_device_t **oldest = (dev->info.name[0] == '\0') ? &nameless : &named;
        if (*oldest == NULL || dev->seen_ms < (*oldest)->seen_ms) {
            *oldest = dev;
        }
    }
    /* An unnamed device without a connection is the least valuable entry. */
    return (nameless != NULL) ? nameless : named;
}

bt_service_device_t *bt_service_device_slot(esp_bt_service_t *service, const char *addr)
{
    for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES; i++) {
        bt_service_device_t *dev = &service->device[i];
        if (dev->info.addr[0] == '\0') {
            slot_reset(dev, addr);
            return dev;
        }
        if (strcmp(dev->info.addr, addr) == 0) {
            return dev;
        }
    }
    bt_service_device_t *oldest = evictable(service);
    if (oldest != NULL) {
        slot_reset(oldest, addr);
    }
    return oldest;
}

static void publish_found(esp_bt_service_t *service, const bt_service_device_t *dev, esp_bt_service_tech_t tech)
{
    esp_bt_service_device_found_payload_t payload = {0};

    payload.tech = tech;
    strlcpy(payload.addr, dev->info.addr, sizeof(payload.addr));
    strlcpy(payload.name, dev->info.name, sizeof(payload.name));
    payload.rssi = dev->info.rssi;
    payload.addr_type = dev->info.addr_type;
    payload.cod = dev->info.cod;
    payload.le_audio = dev->info.le_audio;
    bt_service_publish(service, ESP_BT_SERVICE_EVENT_DEVICE_FOUND, &payload, sizeof(payload));
}

/* Runs under the lock. Returns true when the device is to be announced. */
static bool table_update(esp_bt_service_t *service, esp_bt_service_tech_t tech, const char *addr, const char *name,
                         bool has_rssi, int8_t rssi, const esp_bt_service_le_audio_info_t *le_audio, uint32_t gen,
                         bt_service_device_t **out_dev)
{
    *out_dev = NULL;
    uint32_t active_gen = (tech == ESP_BT_SERVICE_TECH_CLASSIC)
                              ? atomic_load_explicit(&service->classic_disc_gen, memory_order_acquire)
                              : atomic_load_explicit(&service->le_disc_gen, memory_order_acquire);
    if ((service->discovering & tech) == 0 || gen == 0 || gen != active_gen) {
        /* The report belongs to another client, or to a discovery that already ended. */
        return false;
    }
    bt_service_device_t *dev = bt_service_device_slot(service, addr);
    if (dev == NULL) {
        return false;
    }
    *out_dev = dev;
    dev->info.tech |= tech;
    dev->seen_ms = now_ms();
    if (name[0] != '\0') {
        strlcpy(dev->info.name, name, sizeof(dev->info.name));
    }
    if (has_rssi) {
        dev->info.rssi = rssi;
    }
    if (le_audio != NULL) {
        if (le_audio->pacs_included) {
            dev->info.le_audio.pacs_included = true;
        }
        if (le_audio->bass_included) {
            dev->info.le_audio.bass_included = true;
        }
        if (le_audio->tmap_role != 0) {
            dev->info.le_audio.tmap_role |= le_audio->tmap_role;
        }
        if (le_audio->broadcast_id != ESP_BT_SERVICE_BROADCAST_ID_INVALID) {
            dev->info.le_audio.broadcast_id = le_audio->broadcast_id;
        }
        if (le_audio->broadcast_name[0] != '\0') {
            strlcpy(dev->info.le_audio.broadcast_name, le_audio->broadcast_name,
                    sizeof(dev->info.le_audio.broadcast_name));
        }
        dev->info.le_audio.is_le_audio = dev->info.le_audio.is_le_audio || le_audio->is_le_audio;
    }
    bool has_label = (dev->info.name[0] != '\0')
                     || (tech == ESP_BT_SERVICE_TECH_LE && dev->info.le_audio.broadcast_name[0] != '\0');
    /* A device is announced under its name or broadcast name, once per run and technology. */
    bool announce = has_label && ((dev->reported & tech) == 0);
    if (announce) {
        dev->reported |= tech;
    }
    return announce;
}

static void handle_classic_result(esp_bt_service_t *service, const bt_service_inquiry_result_t *result, uint32_t gen)
{
    char addr[ESP_BT_SERVICE_ADDR_LEN];
    bt_service_device_t *dev = NULL;
    bool announce;

    bt_service_addr_to_str(addr, result->addr, false);
    xSemaphoreTake(service->lock, portMAX_DELAY);
    announce = table_update(service, ESP_BT_SERVICE_TECH_CLASSIC, addr, result->name, result->has_rssi, result->rssi,
                            NULL, gen, &dev);
    if (dev != NULL && result->has_cod) {
        dev->info.cod = result->cod;
    }
    xSemaphoreGive(service->lock);
    if (announce) {
        publish_found(service, dev, ESP_BT_SERVICE_TECH_CLASSIC);
    }
}

static void handle_le_result(esp_bt_service_t *service, const bt_service_le_report_t *report)
{
    char addr[ESP_BT_SERVICE_ADDR_LEN];
    char name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN] = {0};
    esp_bt_service_le_audio_info_t le_audio = {0};
    bt_service_device_t *dev = NULL;
    bool announce;

    size_t data_len = (report->data_len < sizeof(report->data)) ? report->data_len : sizeof(report->data);
    bool has_name = adv_parse(report->data, data_len, name, &le_audio);
    /* The report address is in on-air order. */
    bt_service_addr_to_str(addr, report->addr, true);
    xSemaphoreTake(service->lock, portMAX_DELAY);
    announce = table_update(service, ESP_BT_SERVICE_TECH_LE, addr, has_name ? name : "", true, (int8_t)report->rssi,
                            &le_audio, report->gen, &dev);
    if (dev != NULL) {
        dev->info.addr_type = report->addr_type & 1;
    }
    xSemaphoreGive(service->lock);
    if (announce) {
        publish_found(service, dev, ESP_BT_SERVICE_TECH_LE);
    }
}

/* Takes the lease before the backend call so that only one task stops it. */
static esp_err_t stop_classic_lease(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    esp_bt_hub_discovery_handle_t discovery = service->classic_discovery;
    service->classic_discovery = NULL;
    xSemaphoreGive(service->lock);
    if (discovery == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = service->backend->classic_discovery_stop(discovery);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop Classic inquiry failed: %s", esp_err_to_name(ret));
        xSemaphoreTake(service->lock, portMAX_DELAY);
        if (service->classic_discovery == NULL) {
            service->classic_discovery = discovery;
        }
        xSemaphoreGive(service->lock);
    }
    return ret;
}

static esp_err_t stop_le_lease(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    esp_bt_hub_le_scan_handle_t scan = service->le_scan;
    service->le_scan = NULL;
    xSemaphoreGive(service->lock);
    if (scan == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = service->backend->le_ext_scan_stop(scan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop LE scan failed: %s", esp_err_to_name(ret));
    }
    esp_err_t release = service->backend->le_scan_release(scan);
    if (release != ESP_OK) {
        ESP_LOGE(TAG, "Release LE scan lease failed: %s", esp_err_to_name(release));
        xSemaphoreTake(service->lock, portMAX_DELAY);
        if (service->le_scan == NULL) {
            service->le_scan = scan;
        }
        xSemaphoreGive(service->lock);
        return release;
    }
    return ret;
}

static bool lease_held(esp_bt_service_t *service, esp_bt_service_tech_t tech)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    bool held = (tech == ESP_BT_SERVICE_TECH_CLASSIC) ? (service->classic_discovery != NULL) : (service->le_scan != NULL);
    xSemaphoreGive(service->lock);
    return held;
}

bool bt_service_discovering(esp_bt_service_t *service, esp_bt_service_tech_t tech)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    bool running = (service->discovering & tech) != 0;
    xSemaphoreGive(service->lock);
    return running;
}

/* Clears the bit of a running discovery when generation matches; false otherwise. */
static bool take_discovering(esp_bt_service_t *service, esp_bt_service_tech_t tech, uint32_t gen)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    bool running = (service->discovering & tech) != 0;
    uint32_t active_gen = (tech == ESP_BT_SERVICE_TECH_CLASSIC)
                              ? atomic_load_explicit(&service->classic_disc_gen, memory_order_acquire)
                              : atomic_load_explicit(&service->le_disc_gen, memory_order_acquire);
    bool match = running && (gen != 0) && (gen == active_gen);
    if (match) {
        service->discovering &= ~tech;
    }
    xSemaphoreGive(service->lock);
    return match;
}

static void publish_stopped(esp_bt_service_t *service, esp_bt_service_tech_t tech, esp_err_t reason)
{
    esp_bt_service_discovery_stopped_payload_t payload = {
        .tech = tech,
        .reason = reason,
    };

    bt_service_publish(service, ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED, &payload, sizeof(payload));
}

static void end_discovery(esp_bt_service_t *service, esp_bt_service_tech_t tech, uint32_t gen)
{
    xSemaphoreTake(service->disc_lock, portMAX_DELAY);
    if (!take_discovering(service, tech, gen)) {
        xSemaphoreGive(service->disc_lock);
        return;
    }
    stop_timer_quiescent((tech == ESP_BT_SERVICE_TECH_CLASSIC) ? service->classic_timer : service->le_timer);
    esp_err_t ret = (tech == ESP_BT_SERVICE_TECH_CLASSIC) ? stop_classic_lease(service) : stop_le_lease(service);
    xSemaphoreGive(service->disc_lock);
    publish_stopped(service, tech, ret);
}

static void signal_done(esp_bt_service_t *service, uint8_t event, uint32_t gen)
{
    if (event == BT_SERVICE_CORE_CLASSIC_DONE) {
        atomic_store_explicit(&service->classic_done_gen, gen, memory_order_release);
    } else if (event == BT_SERVICE_CORE_LE_DONE) {
        atomic_store_explicit(&service->le_done_gen, gen, memory_order_release);
    }
    atomic_fetch_or_explicit(&service->core_signals, (uint8_t)(1U << event), memory_order_release);
    bt_service_post(service, BT_SERVICE_MSG_CORE, event, &gen, sizeof(gen));
}

void bt_service_core_signal(esp_bt_service_t *service, uint8_t event)
{
    uint32_t gen = 0;

    if (event == BT_SERVICE_CORE_CLASSIC_DONE) {
        gen = atomic_load_explicit(&service->classic_disc_gen, memory_order_acquire);
    } else if (event == BT_SERVICE_CORE_LE_DONE) {
        gen = atomic_load_explicit(&service->le_disc_gen, memory_order_acquire);
    }
    signal_done(service, event, gen);
}

static void publish_queued_stops(esp_bt_service_t *service)
{
    xSemaphoreTake(service->lock, portMAX_DELAY);
    bt_service_stop_note_t *note = service->stop_note_head;
    service->stop_note_head = NULL;
    service->stop_note_tail = NULL;
    xSemaphoreGive(service->lock);

    while (note != NULL) {
        bt_service_stop_note_t *next = note->next;
        if ((note->tech & ESP_BT_SERVICE_TECH_CLASSIC) != 0) {
            publish_stopped(service, ESP_BT_SERVICE_TECH_CLASSIC, note->classic_reason);
        }
        if ((note->tech & ESP_BT_SERVICE_TECH_LE) != 0) {
            publish_stopped(service, ESP_BT_SERVICE_TECH_LE, note->le_reason);
        }
        free(note);
        note = next;
    }
}

static void enqueue_stop_note(esp_bt_service_t *service, bt_service_stop_note_t *note)
{
    note->next = NULL;
    xSemaphoreTake(service->lock, portMAX_DELAY);
    if (service->stop_note_tail != NULL) {
        service->stop_note_tail->next = note;
    } else {
        service->stop_note_head = note;
    }
    service->stop_note_tail = note;
    xSemaphoreGive(service->lock);
    bt_service_post(service, BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_WAKE, NULL, 0);
}

void bt_service_core_drain(esp_bt_service_t *service)
{
    publish_queued_stops(service);

    uint8_t signals = atomic_exchange_explicit(&service->core_signals, 0, memory_order_acq_rel);
    signals >>= BT_SERVICE_CORE_CLASSIC_DONE;

    for (uint8_t event = BT_SERVICE_CORE_CLASSIC_DONE; signals != 0; event++, signals >>= 1) {
        if ((signals & 1U) == 0) {
            continue;
        }
        if (event == BT_SERVICE_CORE_CLASSIC_DONE) {
            uint32_t gen = atomic_exchange_explicit(&service->classic_done_gen, 0, memory_order_acq_rel);
            if (gen != 0) {
                bt_service_core_dispatch(service, event, (const uint8_t *)&gen, sizeof(gen));
            }
        } else if (event == BT_SERVICE_CORE_LE_DONE) {
            uint32_t gen = atomic_exchange_explicit(&service->le_done_gen, 0, memory_order_acq_rel);
            if (gen != 0) {
                bt_service_core_dispatch(service, event, (const uint8_t *)&gen, sizeof(gen));
            }
        }
    }
}

void bt_service_core_dispatch(esp_bt_service_t *service, uint8_t event, const uint8_t *data, uint16_t size)
{
    switch (event) {
        case BT_SERVICE_CORE_CLASSIC_RESULT: {
            bt_service_classic_result_msg_t msg;

            if (size == sizeof(msg) && data != NULL) {
                memcpy(&msg, data, sizeof(msg));
                handle_classic_result(service, &msg.result, msg.gen);
            }
            break;
        }
        case BT_SERVICE_CORE_CLASSIC_DONE: {
            uint32_t gen = 0;
            if (size == sizeof(gen) && data != NULL) {
                memcpy(&gen, data, sizeof(gen));
            }
            end_discovery(service, ESP_BT_SERVICE_TECH_CLASSIC, gen);
            break;
        }
        case BT_SERVICE_CORE_LE_RESULT: {
            bt_service_le_report_t report = {0};
            size_t len = (size < sizeof(report)) ? size : sizeof(report);

            if (data == NULL) {
                break;
            }
            memcpy(&report, data, len);
            handle_le_result(service, &report);
            break;
        }
        case BT_SERVICE_CORE_LE_DONE: {
            uint32_t gen = 0;
            if (size == sizeof(gen) && data != NULL) {
                memcpy(&gen, data, sizeof(gen));
            }
            end_discovery(service, ESP_BT_SERVICE_TECH_LE, gen);
            break;
        }
        case BT_SERVICE_CORE_WAKE:
            break;
        default:
            break;
    }
}

void bt_service_peer_state(esp_bt_service_t *service, esp_bt_service_tech_t tech, const char *addr, uint32_t roles,
                           bool connected, esp_err_t reason)
{
    esp_bt_service_peer_payload_t payload = {0};
    bt_service_device_t *dev;
    bool was_connected;

    xSemaphoreTake(service->lock, portMAX_DELAY);
    dev = bt_service_device_slot(service, addr);
    if (dev != NULL) {
        was_connected = dev->info.connected;
        if (roles != 0) {
            if (connected) {
                dev->roles |= roles;
            } else {
                dev->roles &= ~roles;
            }
        } else {
            dev->le_connected = connected;
        }
        dev->info.connected = (dev->roles != 0) || dev->le_connected;
        dev->info.tech |= tech;
        dev->seen_ms = now_ms();
        /* A link that went down leaves the peer connected through its other roles. */
        connected = dev->info.connected;
    }
    xSemaphoreGive(service->lock);
    if (dev == NULL) {
        /* Its connection is still announced; a link that was never announced is not. */
        ESP_LOGW(TAG, "Peer %s is not tracked: the device table is full of connected peers", addr);
        if (!connected) {
            return;
        }
    } else if (connected == was_connected) {
        return;
    }
    payload.tech = tech;
    strlcpy(payload.addr, addr, sizeof(payload.addr));
    payload.roles = roles;
    payload.reason = reason;
    bt_service_publish(service, connected ? ESP_BT_SERVICE_EVENT_PEER_CONNECTED : ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED,
                       &payload, sizeof(payload));
}

static esp_err_t discovery_release_locked(esp_bt_service_t *service, esp_bt_service_tech_t tech)
{
    esp_err_t first = ESP_OK;
    esp_err_t ret;

    if (tech & ESP_BT_SERVICE_TECH_CLASSIC) {
        stop_timer_quiescent(service->classic_timer);
        ret = stop_classic_lease(service);
        if (ret != ESP_OK) {
            first = ret;
        }
    }
    if (tech & ESP_BT_SERVICE_TECH_LE) {
        stop_timer_quiescent(service->le_timer);
        ret = stop_le_lease(service);
        if (ret != ESP_OK && first == ESP_OK) {
            first = ret;
        }
    }
    xSemaphoreTake(service->lock, portMAX_DELAY);
    service->discovering &= ~tech;
    xSemaphoreGive(service->lock);
    return first;
}

esp_err_t bt_service_discovery_release(esp_bt_service_t *service, esp_bt_service_tech_t tech)
{
    xSemaphoreTake(service->disc_lock, portMAX_DELAY);
    esp_err_t ret = discovery_release_locked(service, tech);
    xSemaphoreGive(service->disc_lock);
    return ret;
}

static esp_err_t require_running(esp_bt_service_t *service, const char *what)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    esp_err_t ret = esp_service_get_state(ESP_SERVICE_BASE(service), &state);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(ret));
        return ret;
    }
    if (state != ESP_SERVICE_STATE_RUNNING) {
        ESP_LOGE(TAG, "%s failed: service is not running", what);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static bool tech_is_valid(esp_bt_service_tech_t tech)
{
    return (tech != 0) && ((tech & ~(uint32_t)ESP_BT_SERVICE_TECH_ALL) == 0);
}

static esp_err_t start_classic(esp_bt_service_t *service, uint32_t timeout_ms)
{
    esp_err_t ret = stop_classic_lease(service);

    if (ret != ESP_OK) {
        return ret;
    }
    uint32_t units = (timeout_ms + INQUIRY_UNIT_MS - 1) / INQUIRY_UNIT_MS;
    esp_bt_hub_discovery_handle_t discovery = NULL;
    ret = service->backend->classic_discovery_start(service->client, (uint8_t)units, &discovery);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start Classic inquiry failed: %s", esp_err_to_name(ret));
        return ret;
    }
    xSemaphoreTake(service->lock, portMAX_DELAY);
    atomic_store_explicit(&service->classic_done_gen, 0, memory_order_release);
    atomic_fetch_and_explicit(&service->core_signals, (uint8_t)~(1U << BT_SERVICE_CORE_CLASSIC_DONE),
                              memory_order_acq_rel);
    uint32_t gen = atomic_fetch_add_explicit(&service->classic_disc_gen, 1, memory_order_acq_rel) + 1;
    if (gen == 0) {
        gen = atomic_fetch_add_explicit(&service->classic_disc_gen, 1, memory_order_acq_rel) + 1;
    }
    service->classic_discovery = discovery;
    service->discovering |= ESP_BT_SERVICE_TECH_CLASSIC;
    xSemaphoreGive(service->lock);
    ret = esp_timer_start_once(service->classic_timer, (uint64_t)units * INQUIRY_UNIT_MS * 1000);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start Classic discovery timer failed: %s", esp_err_to_name(ret));
        return ret;
    }
    return ESP_OK;
}

static esp_err_t start_le(esp_bt_service_t *service, uint32_t timeout_ms)
{
    esp_err_t ret = stop_le_lease(service);

    if (ret != ESP_OK) {
        return ret;
    }
    /* The stack ends the scan at the same time, should this service not stop it. */
    esp_bt_hub_le_ext_scan_params_t params = {
        .passive = false,
        .filter_duplicates = false,
        .interval = SCAN_INTERVAL,
        .window = SCAN_WINDOW,
        .duration_ms = timeout_ms,
        .own_addr_type = 0,
        .phy_mask = 0,
    };
    esp_bt_hub_le_scan_handle_t scan = NULL;
    ret = service->backend->le_scan_acquire(service->client, &scan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Acquire LE scan lease failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = service->backend->le_ext_scan_start(scan, &params);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start LE scan failed: %s", esp_err_to_name(ret));
        esp_err_t release = service->backend->le_scan_release(scan);
        if (release != ESP_OK) {
            xSemaphoreTake(service->lock, portMAX_DELAY);
            service->le_scan = scan;
            xSemaphoreGive(service->lock);
        }
        return ret;
    }
    xSemaphoreTake(service->lock, portMAX_DELAY);
    atomic_store_explicit(&service->le_done_gen, 0, memory_order_release);
    atomic_fetch_and_explicit(&service->core_signals, (uint8_t)~(1U << BT_SERVICE_CORE_LE_DONE),
                              memory_order_acq_rel);
    uint32_t gen = atomic_fetch_add_explicit(&service->le_disc_gen, 1, memory_order_acq_rel) + 1;
    if (gen == 0) {
        gen = atomic_fetch_add_explicit(&service->le_disc_gen, 1, memory_order_acq_rel) + 1;
    }
    service->le_scan = scan;
    service->discovering |= ESP_BT_SERVICE_TECH_LE;
    xSemaphoreGive(service->lock);
    ret = esp_timer_start_once(service->le_timer, (uint64_t)timeout_ms * 1000);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start LE discovery timer failed: %s", esp_err_to_name(ret));
        return ret;
    }
    return ESP_OK;
}

esp_err_t esp_bt_service_start_discovery(esp_bt_service_t *service, const esp_bt_service_discovery_params_t *params)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Start discovery failed: service is NULL");

    esp_bt_service_discovery_params_t local = params ? *params : (esp_bt_service_discovery_params_t)ESP_BT_SERVICE_DISCOVERY_PARAMS_DEFAULT();
    ESP_RETURN_ON_FALSE(tech_is_valid(local.tech), ESP_ERR_INVALID_ARG, TAG, "Start discovery failed: tech is not a technology mask");
    ESP_RETURN_ON_FALSE(local.timeout_ms <= ESP_BT_SERVICE_DISCOVERY_MAX_MS, ESP_ERR_INVALID_ARG, TAG,
                        "Start discovery failed: timeout_ms is longer than ESP_BT_SERVICE_DISCOVERY_MAX_MS");
    if (local.timeout_ms == 0) {
        local.timeout_ms = ESP_BT_SERVICE_DISCOVERY_DEFAULT_MS;
    }
    esp_err_t ret = require_running(service, "Start discovery");
    if (ret != ESP_OK) {
        return ret;
    }
    const bt_service_backend_t *backend = service->backend;
    ESP_RETURN_ON_FALSE((local.tech & ESP_BT_SERVICE_TECH_CLASSIC) == 0 || backend->classic_discovery_supported(),
                        ESP_ERR_NOT_SUPPORTED, TAG, "Start discovery failed: the host cannot run a Classic inquiry");
    ESP_RETURN_ON_FALSE((local.tech & ESP_BT_SERVICE_TECH_LE) == 0 || backend->le_scan_supported(), ESP_ERR_NOT_SUPPORTED,
                        TAG, "Start discovery failed: the host cannot run an LE scan");

    xSemaphoreTake(service->disc_lock, portMAX_DELAY);
    xSemaphoreTake(service->lock, portMAX_DELAY);
    bool busy = (service->discovering & local.tech) != 0;
    if (!busy) {
        /* Every device is reported again in the new run. */
        for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES; i++) {
            service->device[i].reported &= ~local.tech;
        }
    }
    xSemaphoreGive(service->lock);
    if (busy) {
        xSemaphoreGive(service->disc_lock);
        ESP_LOGE(TAG, "Start discovery failed: a requested technology is already being discovered");
        return ESP_ERR_INVALID_STATE;
    }

    if (local.tech & ESP_BT_SERVICE_TECH_CLASSIC) {
        ret = start_classic(service, local.timeout_ms);
    }
    if (ret == ESP_OK && (local.tech & ESP_BT_SERVICE_TECH_LE)) {
        ret = start_le(service, local.timeout_ms);
    }
    if (ret != ESP_OK) {
        esp_err_t cleanup = discovery_release_locked(service, local.tech);
        if (cleanup != ESP_OK) {
            ESP_LOGE(TAG, "Start discovery failed: the rollback failed with %s", esp_err_to_name(cleanup));
        }
    }
    xSemaphoreGive(service->disc_lock);
    return ret;
}

esp_err_t esp_bt_service_stop_discovery(esp_bt_service_t *service, esp_bt_service_tech_t tech)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Stop discovery failed: service is NULL");
    ESP_RETURN_ON_FALSE(tech_is_valid(tech), ESP_ERR_INVALID_ARG, TAG, "Stop discovery failed: tech is not a technology mask");
    esp_err_t ret = require_running(service, "Stop discovery");
    if (ret != ESP_OK) {
        return ret;
    }

    xSemaphoreTake(service->disc_lock, portMAX_DELAY);
    xSemaphoreTake(service->lock, portMAX_DELAY);
    esp_bt_service_tech_t running = service->discovering & tech;
    xSemaphoreGive(service->lock);
    if (running == 0) {
        xSemaphoreGive(service->disc_lock);
        ESP_LOGE(TAG, "Stop discovery failed: none of the technologies is being discovered");
        return ESP_ERR_INVALID_STATE;
    }

    bt_service_stop_note_t *note = calloc(1, sizeof(*note));
    if (note == NULL) {
        xSemaphoreGive(service->disc_lock);
        ESP_LOGE(TAG, "Stop discovery failed: no mem");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t first = ESP_OK;
    if (running & ESP_BT_SERVICE_TECH_CLASSIC) {
        stop_timer_quiescent(service->classic_timer);
        ret = stop_classic_lease(service);
        if (lease_held(service, ESP_BT_SERVICE_TECH_CLASSIC)) {
            first = ret;
        } else {
            xSemaphoreTake(service->lock, portMAX_DELAY);
            service->discovering &= ~ESP_BT_SERVICE_TECH_CLASSIC;
            atomic_store_explicit(&service->classic_done_gen, 0, memory_order_release);
            atomic_fetch_and_explicit(&service->core_signals, (uint8_t)~(1U << BT_SERVICE_CORE_CLASSIC_DONE),
                                      memory_order_acq_rel);
            xSemaphoreGive(service->lock);
            note->tech |= ESP_BT_SERVICE_TECH_CLASSIC;
            note->classic_reason = ret;
        }
    }
    if (running & ESP_BT_SERVICE_TECH_LE) {
        stop_timer_quiescent(service->le_timer);
        ret = stop_le_lease(service);
        if (lease_held(service, ESP_BT_SERVICE_TECH_LE)) {
            first = (first == ESP_OK) ? ret : first;
        } else {
            first = (first == ESP_OK) ? ret : first;
            xSemaphoreTake(service->lock, portMAX_DELAY);
            service->discovering &= ~ESP_BT_SERVICE_TECH_LE;
            atomic_store_explicit(&service->le_done_gen, 0, memory_order_release);
            atomic_fetch_and_explicit(&service->core_signals, (uint8_t)~(1U << BT_SERVICE_CORE_LE_DONE),
                                      memory_order_acq_rel);
            xSemaphoreGive(service->lock);
            note->tech |= ESP_BT_SERVICE_TECH_LE;
            note->le_reason = ret;
        }
    }
    if (note->tech == 0) {
        free(note);
    } else {
        enqueue_stop_note(service, note);
    }
    xSemaphoreGive(service->disc_lock);
    return first;
}

esp_err_t esp_bt_service_set_visibility(esp_bt_service_t *service, bool connectable, bool discoverable)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Set visibility failed: service is NULL");
    esp_err_t ret = require_running(service, "Set visibility");
    if (ret != ESP_OK) {
        return ret;
    }

    bool was_connectable = false;
    bool was_discoverable = false;
    xSemaphoreTake(service->lock, portMAX_DELAY);
    was_connectable = service->setup.connectable;
    was_discoverable = service->setup.discoverable;
    xSemaphoreGive(service->lock);

    bool host_applied = false;
    size_t last_attempted = BT_SERVICE_MODULE_COUNT;
    ret = bt_service_host_set_visibility(service, connectable, discoverable);
    if (ret == ESP_OK) {
        host_applied = true;
        ret = bt_service_modules_set_visibility(service, connectable, discoverable, &last_attempted);
    }
    if (ret == ESP_OK) {
        xSemaphoreTake(service->lock, portMAX_DELAY);
        service->setup.connectable = connectable;
        service->setup.discoverable = discoverable;
        xSemaphoreGive(service->lock);
    } else {
        ESP_LOGE(TAG, "Set visibility failed: %s", esp_err_to_name(ret));
        if (host_applied) {
            if (last_attempted < BT_SERVICE_MODULE_COUNT) {
                bt_service_modules_restore_visibility(service, was_connectable, was_discoverable, last_attempted);
            }
            esp_err_t host_ret = bt_service_host_set_visibility(service, was_connectable, was_discoverable);
            if (host_ret != ESP_OK) {
                ESP_LOGE(TAG, "Rollback host visibility failed: %s", esp_err_to_name(host_ret));
            }
        }
    }
    return ret;
}

esp_err_t esp_bt_service_get_devices(esp_bt_service_t *service, esp_bt_service_device_info_t *devices, uint16_t max,
                                     uint16_t *out_count)
{
    ESP_RETURN_ON_FALSE(service != NULL && devices != NULL && out_count != NULL && max != 0, ESP_ERR_INVALID_ARG, TAG,
                        "Get devices failed: service, devices or out_count is NULL, or max is 0");

    /* Slot indexes ordered from the most recently seen device; at most ESP_BT_SERVICE_MAX_DEVICES entries. */
    uint8_t order[ESP_BT_SERVICE_MAX_DEVICES];
    uint16_t count = 0;

    xSemaphoreTake(service->lock, portMAX_DELAY);
    for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES; i++) {
        const bt_service_device_t *dev = &service->device[i];
        if (dev->info.addr[0] == '\0') {
            continue;
        }
        size_t pos = count;
        for (; pos > 0 && service->device[order[pos - 1]].seen_ms < dev->seen_ms; pos--) {
            order[pos] = order[pos - 1];
        }
        order[pos] = (uint8_t)i;
        count++;
    }
    if (count > max) {
        count = max;
    }
    for (uint16_t i = 0; i < count; i++) {
        devices[i] = service->device[order[i]].info;
    }
    xSemaphoreGive(service->lock);
    *out_count = count;
    return ESP_OK;
}
