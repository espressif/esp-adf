/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"

#include "adf_event_hub_port.h"
#include "esp_audio_dec_default.h"
#include "esp_extractor_defaults.h"
#if CONFIG_ADF_LANG_CAPTURE
#include "esp_audio_enc_default.h"
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_CAPTURE
#include "esp_muxer_default.h"
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_PLAYER_VIDEO
#include "esp_video_dec_default.h"
#include "esp_video_dec_reg.h"
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
#include "esp_video_enc_default.h"
#include "esp_video_enc_reg.h"
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
#if CONFIG_ADF_LANG_LIVE_PHOTO
#include "esp_live_photo_extractor.h"
#endif  /* CONFIG_ADF_LANG_LIVE_PHOTO */
#include "esp_service.h"

#if CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS
#include "media_lib_adapter.h"
#endif  /* CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS */

#include "adf_lang_core.h"
#include "adf_lang_event.h"

#define ADF_LANG_CODEC_NUM        7
#define ADF_LANG_PUBLISHER_COUNT  (ADF_LANG_EVENT_SRC_OTA - ADF_LANG_EVENT_SRC_RTSP + 1)

/**
 * @brief  Deferred destruction runs outside the lock and retries failed entries.
 */
typedef struct {
    pthread_mutex_t           lock;     /*!< Independent of codec and subscription operations */
    adf_lang_cleanup_entry_t *pending;  /*!< Failed handles awaiting another attempt */
    uint32_t                  count;    /*!< Includes entries currently being reaped */
    bool                      running;  /*!< Prevents recursive cleanup */
} cleanup_queue_t;

/**
 * @brief  Event hub subscription retained for synchronized removal
 */
typedef struct {
    adf_event_sub_token_t  token;     /*!< Token used for exact removal */
    adf_event_hub_t        sub_hub;   /*!< Event hub owning the subscription */
    char                  *domain;    /*!< Owned copy of the event domain */
    bool                   removing;  /*!< Unsubscribe is in progress */
} adf_lang_sub_entry_t;

/**
 * @brief  Process-wide runtime state
 */
typedef struct {
    pthread_mutex_t       lock;                              /*!< Serializes acquire and release */
    bool                  media_adapters_ready;              /*!< Adapters stay registered across handles */
    void                 *owners[ADF_LANG_PUBLISHER_COUNT];  /*!< One owner per shared domain */
    uint32_t              handles;                           /*!< Live binding handles */
    uint16_t              codec_refs[ADF_LANG_CODEC_NUM];    /*!< Holders per ADF_LANG_CODEC_* bit */
    uint32_t              codec_owned;                       /*!< Codec bits registered by adf_lang */
    uint32_t              codec_rate;                        /*!< Sample rate the board DAC / ADC share, 0 when idle */
    uint16_t              codec_rate_refs;                   /*!< Players and captures holding codec_rate */
    adf_lang_sub_entry_t *subs;                              /*!< Active token-tracked subscriptions */
    size_t                sub_count;                         /*!< Number of entries in subs */
    size_t                sub_cap;                           /*!< Allocated capacity of subs */
    uint32_t              next_sub_seq;                      /*!< Monotonic token and subscriber domain sequence */
} adf_lang_core_t;

static const char *TAG = "ADF_LANG";

static adf_lang_core_t *core_state(void)
{
    static adf_lang_core_t state = {.lock = PTHREAD_MUTEX_INITIALIZER};
    return &state;
}

static cleanup_queue_t *cleanup_queue(void)
{
    static cleanup_queue_t queue = {.lock = PTHREAD_MUTEX_INITIALIZER};
    return &queue;
}

static esp_err_t registration_status(int status, int success, int existing, bool *owned, const char *name)
{
    *owned = status != existing;
    ESP_RETURN_ON_FALSE(!*owned || status == success, ESP_FAIL, TAG, "Register %s failed: %d", name, status);
    return ESP_OK;
}

static esp_err_t codec_register(uint32_t bit, bool *out_owned)
{
    *out_owned = true;
    switch (bit) {
        case ADF_LANG_CODEC_EXTRACTOR:
            return registration_status(esp_extractor_register_default(), ESP_EXTRACTOR_ERR_OK,
                                       ESP_EXTRACTOR_ERR_ALREADY_EXIST, out_owned, "extractors");
        case ADF_LANG_CODEC_AUDIO_DEC:
            return registration_status(esp_audio_dec_register_default(), ESP_AUDIO_ERR_OK,
                                       ESP_AUDIO_ERR_ALREADY_EXIST, out_owned, "audio decoders");
#if CONFIG_ADF_LANG_CAPTURE
        case ADF_LANG_CODEC_AUDIO_ENC:
            return registration_status(esp_audio_enc_register_default(), ESP_AUDIO_ERR_OK,
                                       ESP_AUDIO_ERR_ALREADY_EXIST, out_owned, "audio encoders");
        case ADF_LANG_CODEC_MUXER: {
            *out_owned = false;
            esp_muxer_err_t ret = esp_muxer_register_default();
            ESP_RETURN_ON_FALSE(ret == ESP_MUXER_ERR_OK, ESP_FAIL, TAG, "Register muxers failed: %d", (int)ret);
            return ESP_OK;
        }
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_PLAYER_VIDEO
        case ADF_LANG_CODEC_VIDEO_DEC: {
            esp_video_codec_desc_t desc = {0};
            if (esp_video_dec_get_desc(0, &desc) == ESP_VC_ERR_OK) {
                *out_owned = false;
                return ESP_OK;
            }
            esp_vc_err_t ret = esp_video_dec_register_default();
            ESP_RETURN_ON_FALSE(ret == ESP_VC_ERR_OK, ESP_FAIL, TAG, "Register video decoders failed: %d", (int)ret);
            return ESP_OK;
        }
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
        case ADF_LANG_CODEC_VIDEO_ENC: {
            esp_video_codec_desc_t desc = {0};
            if (esp_video_enc_get_desc(0, &desc) == ESP_VC_ERR_OK) {
                *out_owned = false;
                return ESP_OK;
            }
            esp_vc_err_t ret = esp_video_enc_register_default();
            ESP_RETURN_ON_FALSE(ret == ESP_VC_ERR_OK, ESP_FAIL, TAG, "Register video encoders failed: %d", (int)ret);
            return ESP_OK;
        }
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
#if CONFIG_ADF_LANG_LIVE_PHOTO
        case ADF_LANG_CODEC_LIVE_PHOTO:
            return registration_status(esp_live_photo_extractor_register(), ESP_EXTRACTOR_ERR_OK,
                                       ESP_EXTRACTOR_ERR_ALREADY_EXIST, out_owned, "live photo extractor");
#endif  /* CONFIG_ADF_LANG_LIVE_PHOTO */
        default:
            ESP_LOGE(TAG, "Register codec failed: bit 0x%02x not enabled in menuconfig", (unsigned)bit);
            return ESP_ERR_NOT_SUPPORTED;
    }
}

static void codec_unregister(uint32_t bit)
{
    switch (bit) {
        case ADF_LANG_CODEC_EXTRACTOR:
            esp_extractor_unregister_default();
            break;
        case ADF_LANG_CODEC_AUDIO_DEC:
            esp_audio_dec_unregister_default();
            break;
#if CONFIG_ADF_LANG_CAPTURE
        case ADF_LANG_CODEC_AUDIO_ENC:
            esp_audio_enc_unregister_default();
            break;
        case ADF_LANG_CODEC_MUXER:
            esp_muxer_unregister_default();
            break;
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_PLAYER_VIDEO
        case ADF_LANG_CODEC_VIDEO_DEC:
            esp_video_dec_unregister_default();
            break;
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
        case ADF_LANG_CODEC_VIDEO_ENC:
            esp_video_enc_unregister_default();
            break;
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
#if CONFIG_ADF_LANG_LIVE_PHOTO
        case ADF_LANG_CODEC_LIVE_PHOTO:
            (void)esp_live_photo_extractor_unregister();
            break;
#endif  /* CONFIG_ADF_LANG_LIVE_PHOTO */
        default:
            break;
    }
}

static void codec_release_locked(uint32_t codec_mask)
{
    adf_lang_core_t *core = core_state();
    for (int i = 0; i < ADF_LANG_CODEC_NUM; i++) {
        uint32_t bit = 1U << i;
        if ((codec_mask & bit) == 0 || core->codec_refs[i] == 0) {
            continue;
        }
        core->codec_refs[i]--;
        if (core->codec_refs[i] == 0 && (core->codec_owned & bit)) {
            codec_unregister(bit);
            core->codec_owned &= ~bit;
        }
    }
}

static void release_handle_locked(adf_lang_core_t *core, uint32_t codec_mask)
{
    codec_release_locked(codec_mask);
    if (core->handles > 0) {
        core->handles--;
    }
}

static adf_lang_sub_entry_t *find_sub_entry_locked(adf_event_sub_token_t token)
{
    adf_lang_core_t *core = core_state();
    for (size_t i = 0; i < core->sub_count; i++) {
        if (core->subs[i].token == token) {
            return &core->subs[i];
        }
    }
    return NULL;
}

void adf_lang_core_defer_cleanup(adf_lang_cleanup_entry_t *entry, void *handle, adf_lang_cleanup_fn_t destroy)
{
    adf_lang_event_purge_handle(handle, 0);
    cleanup_queue_t *queue = cleanup_queue();
    pthread_mutex_lock(&queue->lock);
    if (!entry->queued) {
        entry->handle = handle;
        entry->destroy = destroy;
        entry->queued = true;
        entry->next = queue->pending;
        queue->pending = entry;
        queue->count++;
    }
    pthread_mutex_unlock(&queue->lock);
}

esp_err_t adf_lang_core_reap_cleanup(void)
{
    cleanup_queue_t *queue = cleanup_queue();
    pthread_mutex_lock(&queue->lock);
    if (queue->running) {
        pthread_mutex_unlock(&queue->lock);
        return ESP_ERR_INVALID_STATE;
    }
    adf_lang_cleanup_entry_t *pending = queue->pending;
    queue->pending = NULL;
    queue->running = true;
    pthread_mutex_unlock(&queue->lock);

    esp_err_t result = ESP_OK;
    uint32_t released = 0;
    adf_lang_cleanup_entry_t *failed = NULL;
    adf_lang_cleanup_entry_t *failed_tail = NULL;
    while (pending != NULL) {
        adf_lang_cleanup_entry_t *entry = pending;
        pending = entry->next;
        esp_err_t ret = entry->destroy(entry->handle);
        if (ret == ESP_OK) {
            released++;
        } else {
            if (result == ESP_OK) {
                result = ret;
            }
            entry->next = failed;
            failed = entry;
            if (failed_tail == NULL) {
                failed_tail = entry;
            }
        }
    }

    pthread_mutex_lock(&queue->lock);
    if (failed_tail != NULL) {
        failed_tail->next = queue->pending;
        queue->pending = failed;
    }
    queue->count -= released;
    queue->running = false;
    pthread_mutex_unlock(&queue->lock);
    return result;
}

uint32_t adf_lang_core_pending_cleanup_count(void)
{
    cleanup_queue_t *queue = cleanup_queue();
    pthread_mutex_lock(&queue->lock);
    uint32_t count = queue->count;
    pthread_mutex_unlock(&queue->lock);
    return count;
}

esp_err_t adf_lang_core_acquire(uint32_t codec_mask)
{
    adf_lang_core_t *core = core_state();
    esp_err_t ret = adf_lang_event_ensure_init();
    if (ret != ESP_OK) {
        return ret;
    }

    pthread_mutex_lock(&core->lock);
#if CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS
    if (!core->media_adapters_ready) {
        ret = media_lib_add_default_adapter();
        if (ret != ESP_OK) {
            pthread_mutex_unlock(&core->lock);
            return ret;
        }
        core->media_adapters_ready = true;
    }
#endif  /* CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS */
    uint32_t taken = 0;
    for (int i = 0; i < ADF_LANG_CODEC_NUM; i++) {
        uint32_t bit = 1U << i;
        if ((codec_mask & bit) == 0) {
            continue;
        }
        if (core->codec_refs[i] == 0) {
            bool owned = false;
            ret = codec_register(bit, &owned);
            if (ret != ESP_OK) {
                codec_release_locked(taken);
                pthread_mutex_unlock(&core->lock);
                return ret;
            }
            if (owned) {
                core->codec_owned |= bit;
            }
        }
        core->codec_refs[i]++;
        taken |= bit;
    }
    core->handles++;
    pthread_mutex_unlock(&core->lock);
    return ESP_OK;
}

void adf_lang_core_release(uint32_t codec_mask)
{
    adf_lang_core_t *core = core_state();
    pthread_mutex_lock(&core->lock);
    release_handle_locked(core, codec_mask);
    pthread_mutex_unlock(&core->lock);
}

esp_err_t adf_lang_core_acquire_publisher(adf_lang_event_src_t src, void *owner, uint32_t *gen)
{
    adf_lang_core_t *core = core_state();
    unsigned index = src - ADF_LANG_EVENT_SRC_RTSP;
    if (index >= ADF_LANG_PUBLISHER_COUNT || owner == NULL || gen == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&core->lock);
    if (core->owners[index] != NULL) {
        pthread_mutex_unlock(&core->lock);
        return ESP_ERR_INVALID_STATE;
    }
    core->owners[index] = owner;
    pthread_mutex_unlock(&core->lock);

    *gen = adf_lang_instance_next_gen();
    esp_err_t ret = adf_lang_core_acquire(0);
    if (ret != ESP_OK) {
        pthread_mutex_lock(&core->lock);
        core->owners[index] = NULL;
        pthread_mutex_unlock(&core->lock);
    }
    return ret;
}

void adf_lang_core_release_publisher(adf_lang_event_src_t src, void *owner)
{
    adf_lang_core_t *core = core_state();
    unsigned index = src - ADF_LANG_EVENT_SRC_RTSP;
    pthread_mutex_lock(&core->lock);
    if (index < ADF_LANG_PUBLISHER_COUNT && owner != NULL && core->owners[index] == owner) {
        core->owners[index] = NULL;
        release_handle_locked(core, 0);
    }
    pthread_mutex_unlock(&core->lock);
}

uint32_t adf_lang_core_handle_count(void)
{
    adf_lang_core_t *core = core_state();
    pthread_mutex_lock(&core->lock);
    uint32_t count = core->handles;
    pthread_mutex_unlock(&core->lock);
    return count;
}

uint32_t adf_lang_core_codec_rate_acquire(uint32_t wanted)
{
    adf_lang_core_t *core = core_state();
    pthread_mutex_lock(&core->lock);
    if (core->codec_rate_refs == 0) {
        core->codec_rate = wanted;
    }
    core->codec_rate_refs++;
    uint32_t rate = core->codec_rate;
    pthread_mutex_unlock(&core->lock);
    return rate;
}

void adf_lang_core_codec_rate_release(void)
{
    adf_lang_core_t *core = core_state();
    pthread_mutex_lock(&core->lock);
    if (core->codec_rate_refs > 0 && --core->codec_rate_refs == 0) {
        core->codec_rate = 0;
    }
    pthread_mutex_unlock(&core->lock);
}

esp_err_t adf_lang_core_subscribe_ex(esp_service_t *svc, adf_event_handler_t handler, void *ctx,
                                     adf_event_sub_token_t *out_token)
{
    adf_lang_core_t *core = core_state();
    if (svc == NULL || handler == NULL) {
        ESP_LOGE(TAG, "Subscribe failed: service or handler is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (svc->name == NULL || svc->name[0] == '\0' || svc->event_hub == NULL) {
        ESP_LOGE(TAG, "Subscribe failed: service has no active event hub");
        return ESP_ERR_INVALID_STATE;
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_domain = svc->name;
    info.event_id = ADF_EVENT_ANY_ID;
    info.handler = handler;
    info.handler_ctx = ctx;

    if (out_token == NULL) {
        esp_err_t ret = esp_service_event_subscribe(svc, &info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Subscribe failed: service event hub rejected handler");
        }
        return ret;
    }

    *out_token = ADF_EVENT_SUB_TOKEN_INVALID;
    char *domain_copy = strdup(svc->name);
    if (domain_copy == NULL) {
        return ESP_ERR_NO_MEM;
    }

    pthread_mutex_lock(&core->lock);
    core->next_sub_seq++;
    if (core->next_sub_seq == ADF_EVENT_SUB_TOKEN_INVALID) {
        core->next_sub_seq++;
    }
    uint32_t seq = core->next_sub_seq;
    pthread_mutex_unlock(&core->lock);

    char sub_domain[32];
    snprintf(sub_domain, sizeof(sub_domain), "_adf_lang_sub_%u", (unsigned)seq);

    adf_event_hub_t sub_hub = NULL;
    esp_err_t ret = adf_event_hub_create(sub_domain, &sub_hub);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Subscribe failed: cannot create subscriber hub (%d)", (int)ret);
        free(domain_copy);
        return ret;
    }

    ret = adf_event_hub_subscribe(sub_hub, &info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Subscribe failed: event hub rejected handler (%d)", (int)ret);
        (void)adf_event_hub_destroy(sub_hub);
        free(domain_copy);
        return ret;
    }

    pthread_mutex_lock(&core->lock);
    if (core->sub_count == core->sub_cap) {
        size_t new_cap = core->sub_cap == 0 ? 8U : core->sub_cap * 2U;
        adf_lang_sub_entry_t *new_subs = realloc(core->subs, new_cap * sizeof(*new_subs));
        if (new_subs == NULL) {
            pthread_mutex_unlock(&core->lock);
            (void)adf_event_hub_unsubscribe(sub_hub, domain_copy, ADF_EVENT_ANY_ID);
            (void)adf_event_hub_destroy(sub_hub);
            free(domain_copy);
            return ESP_ERR_NO_MEM;
        }
        core->subs = new_subs;
        core->sub_cap = new_cap;
    }
    core->subs[core->sub_count++] = (adf_lang_sub_entry_t) {
        .token = (adf_event_sub_token_t)seq,
        .sub_hub = sub_hub,
        .domain = domain_copy,
        .removing = false,
    };
    pthread_mutex_unlock(&core->lock);

    *out_token = (adf_event_sub_token_t)seq;
    return ESP_OK;
}

esp_err_t adf_lang_core_unsubscribe(esp_service_t *svc, adf_event_sub_token_t token)
{
    adf_lang_core_t *core = core_state();
    if (svc == NULL || token == ADF_EVENT_SUB_TOKEN_INVALID) {
        return ESP_OK;
    }

    pthread_mutex_lock(&core->lock);
    adf_lang_sub_entry_t *entry = find_sub_entry_locked(token);
    if (entry == NULL) {
        pthread_mutex_unlock(&core->lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (entry->removing) {
        pthread_mutex_unlock(&core->lock);
        return ESP_ERR_INVALID_STATE;
    }
    entry->removing = true;
    adf_event_hub_t sub_hub = entry->sub_hub;
    const char *domain = entry->domain;
    pthread_mutex_unlock(&core->lock);

    esp_err_t ret = adf_event_hub_unsubscribe(sub_hub, domain, ADF_EVENT_ANY_ID);
    if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
        pthread_mutex_lock(&core->lock);
        entry = find_sub_entry_locked(token);
        if (entry != NULL) {
            entry->removing = false;
        }
        pthread_mutex_unlock(&core->lock);
        return ret;
    }

    (void)adf_event_hub_destroy(sub_hub);

    pthread_mutex_lock(&core->lock);
    for (size_t i = 0; i < core->sub_count; i++) {
        if (core->subs[i].token == token) {
            free(core->subs[i].domain);
            core->subs[i] = core->subs[core->sub_count - 1];
            core->sub_count--;
            if (core->sub_count == 0) {
                free(core->subs);
                core->subs = NULL;
                core->sub_cap = 0;
            }
            break;
        }
    }
    pthread_mutex_unlock(&core->lock);
    return ESP_OK;
}

esp_err_t adf_lang_core_teardown_subscription(esp_service_t *svc,
                                              adf_event_sub_token_t *token,
                                              void *handle,
                                              uint32_t instance_gen)
{
    if (token != NULL && *token != ADF_EVENT_SUB_TOKEN_INVALID) {
        if (svc == NULL) {
            return ESP_ERR_INVALID_STATE;
        }
        esp_err_t ret = adf_lang_core_unsubscribe(svc, *token);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
            return ret;
        }
        *token = ADF_EVENT_SUB_TOKEN_INVALID;
    }
    adf_lang_event_purge_handle(handle, instance_gen);
    return ESP_OK;
}
