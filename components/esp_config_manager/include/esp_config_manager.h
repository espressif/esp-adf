/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "esp_config_storage.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Opaque handle to a configuration manager instance
 */
typedef struct esp_config_manager *esp_config_manager_handle_t;

/**
 * @brief  Merge persisted payload with current defaults (e.g. new fields)
 *
 * @note  Also called on the defaults path (both slots invalid) with @p loaded == NULL and @p loaded_len == 0;
 *        it must then produce the initial configuration from @p defaults.
 *
 * @param[in]   user_ctx      User context from esp_config_manager_cfg_t::merge_ctx
 * @param[in]   loaded        Payload from storage, or NULL on the defaults path. May be shorter or longer
 *                            than @p default_size (e.g. after the struct grew or shrank)
 * @param[in]   loaded_len    Length of @p loaded in bytes
 * @param[in]   loaded_schema_version  Schema version stored with @p loaded (written from
 *                                     esp_config_manager_cfg_t::schema_version at save time); compare it with
 *                                     the current version to migrate layout or semantic changes. When @p loaded
 *                                     is NULL this is the current schema version
 * @param[in]   defaults      Default struct/image to merge against
 * @param[in]   default_size  Size of @p defaults and @p out in bytes
 * @param[out]  out           Merged output buffer, capacity @p default_size
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Application-defined merge failure
 */
typedef esp_err_t (*esp_config_merge_fn)(void *user_ctx, const void *loaded, size_t loaded_len,
                                         uint32_t loaded_schema_version, const void *defaults,
                                         size_t default_size, void *out);

/**
 * @brief  Encrypt plaintext before storing
 *
 * @param[in]   ctx       User context from esp_config_crypto_ops_t::ctx
 * @param[in]   in        Plaintext input
 * @param[in]   in_len    Length of @p in
 * @param[out]  out       Output buffer for ciphertext
 * @param[in]   out_size  Capacity of @p out
 * @param[out]  out_len   Actual ciphertext length written
 *
 * @return
 *       - ESP_OK          On success
 *       - ESP_ERR_NO_MEM  If @p out_size is too small
 *       - Others          Application-defined error
 */
typedef esp_err_t (*esp_config_crypto_encrypt_fn)(void *ctx, const uint8_t *in, size_t in_len, uint8_t *out,
                                                  size_t out_size, size_t *out_len);

/**
 * @brief  Decrypt ciphertext after loading
 *
 * @param[in]   ctx       User context from esp_config_crypto_ops_t::ctx
 * @param[in]   in        Ciphertext input
 * @param[in]   in_len    Length of @p in
 * @param[out]  out       Output buffer for plaintext
 * @param[in]   out_size  Capacity of @p out
 * @param[out]  out_len   Actual plaintext length written
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_NO_MEM       If @p out_size is too small
 *       - ESP_ERR_INVALID_CRC  If authentication / integrity of @p in fails (e.g. AEAD tag mismatch); the slot is
 *                              then treated as corrupt, like a CRC failure
 *       - Others               Application-defined error; the slot is treated as unreadable (the other slot
 *                              is still tried, but defaults are not persisted over it)
 */
typedef esp_err_t (*esp_config_crypto_decrypt_fn)(void *ctx, const uint8_t *in, size_t in_len, uint8_t *out,
                                                  size_t out_size, size_t *out_len);

/**
 * @brief  Optional encryption hooks (identity pass-through is valid)
 */
typedef struct esp_config_crypto_ops {
    esp_config_crypto_encrypt_fn  encrypt;  /*!< Encrypt record before storage; NULL if unused */
    esp_config_crypto_decrypt_fn  decrypt;  /*!< Decrypt record after load; NULL if unused */
    void                         *ctx;      /*!< User context for @p encrypt / @p decrypt */
} esp_config_crypto_ops_t;

/**
 * @brief  Parameters to create a configuration manager
 *
 * @note  When @p merge_fn is NULL: output starts as @p default_config, then the first min(loaded_len,
 *         default_size) bytes are overwritten from storage. The built-in merge does not look at the stored
 *         schema version, so a layout or semantic change of the same size must use a custom @p merge_fn that
 *         checks its @c loaded_schema_version argument. New trailing fields keep defaults only if the stored
 *         payload is shorter than the current struct. If old and new @c sizeof match, trailing padding in the old
 *         blob can overwrite new fields — use a packed layout or a custom @p merge_fn.
 *         Internal plaintext capacity is the record header plus @p default_size; the store buffer adds
 *         @p crypto_extra_size for ciphertext expansion. A stored record larger than that (written with a larger
 *         @p default_size or @p crypto_extra_size) is still loaded: the buffers grow to the size reported by the
 *         storage backend and @p merge_fn receives the full old payload (the built-in merge truncates it).
 *         When @p crypto is NULL,
 *         @p crypto_extra_size must be @c 0. Maximum @c esp_config_manager_save() length is @p default_size.
 */
typedef struct esp_config_manager_config {
    esp_config_storage_t           storage;            /*!< Storage backend; must outlive handle */
    const void                    *default_config;     /*!< Default image; must outlive handle */
    size_t                         default_size;       /*!< Bytes: @p default_config and runtime config */
    uint32_t                       schema_version;     /*!< Stored in record; given back to @p merge_fn on load */
    esp_config_merge_fn            merge_fn;           /*!< NULL: built-in POD merge (prefix overlay) */
    void                          *merge_ctx;          /*!< User context for @p merge_fn */
    const esp_config_crypto_ops_t *crypto;             /*!< NULL: plaintext record except private metadata */
    size_t                         crypto_extra_size;  /*!< Extra bytes crypto may add to the profile store */
    bool                           defaults_no_persist;  /*!< true: when both slots are invalid, load returns
                                                              defaults without writing them, keeping the old
                                                              blobs (e.g. after a crypto change) until the next
                                                              esp_config_manager_save(); false: persist them */
} esp_config_manager_cfg_t;

/**
 * @brief  Which storage path supplied the configuration last loaded
 */
typedef enum {
    ESP_CONFIG_LOAD_SOURCE_NONE     = 0,  /*!< No successful load yet */
    ESP_CONFIG_LOAD_SOURCE_PRIMARY  = 1,  /*!< Valid record from primary slot */
    ESP_CONFIG_LOAD_SOURCE_BACKUP   = 2,  /*!< Primary failed; valid record from backup */
    ESP_CONFIG_LOAD_SOURCE_DEFAULTS = 3,  /*!< Both slots invalid; merged defaults (may be persisted) */
} esp_config_load_source_t;

/**
 * @brief  Extra information from esp_config_manager_load()
 */
typedef struct esp_config_load_info {
    esp_config_load_source_t  source;                    /*!< Source of the active configuration */
    bool                      primary_repair_scheduled;  /*!< Backup used; primary repair completed synchronously */
} esp_config_load_info_t;

/**
 * @brief  Create manager and allocate internal buffers
 *
 * @param[in]   cfg         Configuration; storage and default_config must outlive handle
 * @param[out]  out_handle  Receives new handle on success
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If @p cfg or @p out_handle is NULL, or fields invalid (including a @p crypto with
 *                              only one of @c encrypt / @c decrypt set)
 *       - ESP_ERR_NO_MEM       On allocation failure
 */
esp_err_t esp_config_manager_init(const esp_config_manager_cfg_t *cfg, esp_config_manager_handle_t *out_handle);

/**
 * @brief  Destroy manager and free buffers
 *
 * @note  Not synchronized: the caller must ensure no esp_config_manager_load() / esp_config_manager_save() on
 *        @p handle is running or can start, otherwise they may use freed memory.
 *
 * @param[in]  handle  Handle from esp_config_manager_init(), or NULL (no-op)
 */
void esp_config_manager_deinit(esp_config_manager_handle_t handle);

/**
 * @brief  Load configuration: try primary, then backup, then defaults (with CRC)
 *
 *         Any primary failure (missing, CRC/magic, storage read or decrypt error) makes load try the backup.
 *         If backup succeeds, it is used and copied back to primary before returning. If primary succeeds, the
 *         backup is checked as well and rewritten from primary when it is invalid or holds a different record.
 *         Only if both slots are missing (@c ESP_ERR_NOT_FOUND) or corrupt (@c ESP_ERR_INVALID_CRC) are defaults
 *         merged and written to primary and backup (not written if
 *         esp_config_manager_cfg_t::defaults_no_persist is set). If a slot failed with any other error, defaults
 *         are not persisted (that slot may still hold valid data) and the first such error is returned.
 *
 * @param[in]   handle        Valid manager handle
 * @param[out]  config_out    Output buffer, size must be default_size from init
 * @param[out]  info_out_opt  Optional; if non-NULL, load source and repair flags
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If @p handle or @p config_out is NULL
 *       - ESP_FAIL             If persisting defaults after dual failure fails at a slot write
 *       - Others               From @p merge_fn or storage/crypto callbacks. If a slot holds a readable record
 *                              but @p merge_fn fails, that error is returned (not masked by the defaults path).
 *                              Storage/decrypt errors are returned only when neither slot could be loaded.
 *                              Persisting defaults can also fail with an encrypt error (e.g. ESP_ERR_NO_MEM if
 *                              @c crypto_extra_size is too small, ESP_ERR_INVALID_SIZE for a bad out_len).
 *
 *         When persisting defaults fails (ESP_FAIL or an encrypt error), @p config_out already holds the merged
 *         defaults and @p info_out_opt->source is ESP_CONFIG_LOAD_SOURCE_DEFAULTS: the configuration is usable,
 *         it just was not stored. For every other error, @p config_out content is unspecified and
 *         @p info_out_opt->source is ESP_CONFIG_LOAD_SOURCE_NONE (@p info_out_opt is not written on
 *         ESP_ERR_INVALID_ARG).
 *
 * @note  Thread-safe with respect to load/save on the same handle (but not esp_config_manager_deinit()).
 *        @p merge_fn, the crypto hooks and the storage ops are called with the handle's non-recursive lock held,
 *        so they must not call esp_config_manager_load() / esp_config_manager_save() on the same handle (that
 *        deadlocks). Different handles that share one NVS key, file path or flash partition are not serialized
 *        against each other; the application must do that.
 */
esp_err_t esp_config_manager_load(esp_config_manager_handle_t handle, void *config_out,
                                  esp_config_load_info_t *info_out_opt);

/**
 * @brief  Serialize an image, CRC, optional encrypt, write primary then backup
 *
 * @param[in]  handle  Valid manager handle
 * @param[in]  img     Configuration image to persist
 * @param[in]  len     Image length in bytes; must be > 0 and <= default_size from init
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If @p handle or @p img is NULL, or @p len is invalid
 *       - ESP_FAIL             If either slot write fails. If the primary write fails, the backup is not
 *                              written, so it keeps the previous valid record
 *       - Others               From pack, crypto, or storage
 *
 * @note  Same locking rules as esp_config_manager_load(): the crypto hooks and storage ops must not re-enter
 *        the same handle, and esp_config_manager_deinit() must not run concurrently.
 */
esp_err_t esp_config_manager_save(esp_config_manager_handle_t handle, const void *img, size_t len);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
