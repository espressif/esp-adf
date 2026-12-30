/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "esp_media_db.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Opaque handle for a playlist instance.
 */
typedef void *esp_playlist_handle_t;

/** @brief Maximum length of playlist name string (including NUL). Configurable via menuconfig. */
#define ESP_PLAYLIST_NAME_MAX  CONFIG_ESP_PLAYLIST_NAME_MAX

/** @brief Maximum length of media display name in esp_playlist_info_t (including NUL). Configurable via menuconfig. */
#define ESP_PLAYLIST_MEDIA_NAME_MAX  CONFIG_ESP_PLAYLIST_MEDIA_NAME_MAX

/** @brief Maximum length of media URL in esp_playlist_info_t (including NUL). Configurable via menuconfig. */
#define ESP_PLAYLIST_URL_MAX  CONFIG_ESP_PLAYLIST_URL_MAX

/**
 * @brief  Snapshot of one playlist entry for navigation APIs.
 *
 *         Caller supplies the structure; APIs copy strings into fixed buffers.
 *         Append and import APIs reject strings that do not fit these buffers.
 */
typedef struct {
    char  playlist_name[ESP_PLAYLIST_NAME_MAX];     /*!< Playlist name */
    char  media_name[ESP_PLAYLIST_MEDIA_NAME_MAX];  /*!< Media display name */
    char  media_url[ESP_PLAYLIST_URL_MAX];          /*!< Media URL */
    int   index;                                    /*!< Zero-based index in the list */
} esp_playlist_info_t;

/**
 * @brief  Repeat mode for esp_playlist_next() and esp_playlist_prev().
 */
typedef enum {
    ESP_PLAYLIST_REPEAT_NONE = 0,  /*!< Stop at list boundary (ESP_ERR_NOT_FOUND) */
    ESP_PLAYLIST_REPEAT_ONE,       /*!< Stay on current index */
    ESP_PLAYLIST_REPEAT_ALL,       /*!< Wrap at list ends */
    ESP_PLAYLIST_REPEAT_SHUFFLE,   /*!< Pick a random index on next/prev */
} esp_playlist_repeat_mode_t;

/**
 * @brief  Playlist creation configuration.
 */
typedef struct {
    const char *playlist_name;  /*!< Non-empty playlist name; copied internally */
} esp_playlist_cfg_t;

/**
 * @brief  Create an empty in-RAM playlist.
 *
 *         Populate with esp_playlist_append(), esp_playlist_import_media(),
 *         esp_playlist_import_ram() or esp_playlist_load(). RAM buffer export/import
 *         uses a separate format from the media DB three-file persistence.
 *
 * @param[in]   cfg     Configuration; playlist_name must be non-NULL and non-empty
 * @param[out]  handle  Receives the new handle on success
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If cfg, handle, or playlist_name is invalid
 *       - ESP_ERR_NO_MEM       If allocation fails
 */
esp_err_t esp_playlist_new(const esp_playlist_cfg_t *cfg, esp_playlist_handle_t *handle);

/**
 * @brief  Destroy a playlist handle and free its resources.
 *
 * @param[in]  handle  Playlist handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If handle is NULL
 */
esp_err_t esp_playlist_del(esp_playlist_handle_t handle);

/**
 * @brief  Import media entries from a catalog into the playlist.
 *
 *         Appends matching catalog rows without deduplication by media_id.
 *         Skips rows whose name or URL exceeds the configured limit.
 *         On failure, entries appended during this call are removed before returning.
 *         Binds the playlist to media_db_handle; a later import from a different handle
 *         returns ESP_ERR_INVALID_STATE until esp_playlist_clean(), esp_playlist_load() or
 *         esp_playlist_import_ram() has replaced the items and released the binding.
 *         The catalog handle is borrowed, not owned: keep it alive until this playlist
 *         is deleted or its catalog binding is released.
 *
 * @param[in]  handle           Playlist handle
 * @param[in]  media_db_handle  Source media catalog
 * @param[in]  filter           Optional filter; NULL appends all catalog rows
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If handle or media_db_handle is NULL, or filter is invalid
 *       - ESP_ERR_INVALID_STATE  If the playlist is bound to another media DB
 *       - ESP_ERR_NOT_FOUND      If no matching row fits the configured limits
 *       - ESP_ERR_NO_MEM         If allocation fails
 *       - ESP_FAIL               On other internal media lookup errors
 */
esp_err_t esp_playlist_import_media(esp_playlist_handle_t handle, esp_media_db_handle_t media_db_handle,
                                    const esp_media_filter_t *filter);

/**
 * @brief  Append one self-contained item without changing the current index.
 *
 *         The name and URL are copied. The append is transactional: allocation
 *         failure leaves every existing item, the item count, and navigation
 *         state unchanged.
 *
 * @param[in]  handle  Playlist handle
 * @param[in]  name    Non-NULL display name shorter than ESP_PLAYLIST_MEDIA_NAME_MAX
 * @param[in]  url     Non-NULL URL shorter than ESP_PLAYLIST_URL_MAX
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   If handle, name, or url is NULL
 *       - ESP_ERR_INVALID_SIZE  If name or url exceeds its configured limit
 *       - ESP_ERR_NO_MEM        If allocation fails
 */
esp_err_t esp_playlist_append(esp_playlist_handle_t handle, const char *name, const char *url);

/**
 * @brief  Replace the in-memory playlist from a JSON file.
 *
 *         Not append semantics. JSON playlist format matches esp_playlist_save(),
 *         esp_playlist_export_ram(), and esp_playlist_import_ram(). Independent of
 *         esp_media_db VFS catalog files. Parsed entries become inline items, and the media
 *         catalog bound by an earlier esp_playlist_import_media() is released.
 *
 * @param[in]  handle     Playlist handle
 * @param[in]  load_path  Path to JSON playlist file
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   If handle or load_path is NULL
 *       - ESP_ERR_NO_MEM        If allocation fails while parsing or building items
 *       - ESP_ERR_INVALID_SIZE  If an item name or URL exceeds its configured limit
 *       - ESP_FAIL              If the file cannot be read or JSON is invalid
 */
esp_err_t esp_playlist_load(esp_playlist_handle_t handle, const char *load_path);

/**
 * @brief  Write the current playlist to a JSON file.
 *
 *         JSON playlist format matches esp_playlist_export_ram(), esp_playlist_load(),
 *         and esp_playlist_import_ram(). The file is written to "<save_path>.tmp" first and
 *         renamed over save_path only after it is complete, so a failed save keeps the
 *         previous file. Where rename() cannot overwrite (FATFS), the old file is removed
 *         just before the rename; if that rename does not happen, the complete temporary
 *         file is kept and the next esp_playlist_load() or esp_playlist_save() of the same
 *         path installs it.
 *
 * @note  Unsupported temporary names return ESP_ERR_NOT_SUPPORTED without changing the
 *        original file; there is no in-place fallback. FATFS without long filenames requires
 *        an extensionless 8.3 save name so that "<name>.tmp" is valid. On SPIFFS, shorten
 *        the path or increase CONFIG_SPIFFS_OBJ_NAME_LEN if the temporary path is too long.
 *
 * @param[in]  handle     Playlist handle
 * @param[in]  save_path  Path to JSON playlist file
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If handle or save_path is NULL
 *       - ESP_ERR_NO_MEM         If JSON allocation fails
 *       - ESP_ERR_INVALID_SIZE   If the JSON would exceed CONFIG_ESP_PLAYLIST_FILE_SIZE_MAX,
 *                                which esp_playlist_load() refuses to read back; nothing is written
 *       - ESP_ERR_NOT_SUPPORTED  If the temporary filename is rejected by the filesystem
 *       - ESP_FAIL               If the file cannot be written
 */
esp_err_t esp_playlist_save(esp_playlist_handle_t handle, const char *save_path);

/**
 * @brief  Replace the in-memory playlist from a JSON buffer in RAM.
 *
 *         Same replace semantics as esp_playlist_load(). The buffer must contain JSON in
 *         the same playlist format as the file read by esp_playlist_load() (and as written
 *         by esp_playlist_save() / esp_playlist_export_ram()). Parsed entries become inline
 *         items with copied name and url strings, and the media catalog bound by an earlier
 *         esp_playlist_import_media() is released.
 *
 * @param[in]  handle   Playlist handle
 * @param[in]  buf      JSON playlist text buffer
 * @param[in]  buf_len  Byte length of buf; if 0, buf is treated as a NUL-terminated string
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   If handle or buf is NULL
 *       - ESP_ERR_NO_MEM        If allocation fails while parsing or building items
 *       - ESP_ERR_INVALID_SIZE  If an item name or URL exceeds its configured limit
 *       - ESP_FAIL              If buffer content is invalid or missing required fields
 */
esp_err_t esp_playlist_import_ram(esp_playlist_handle_t handle, const char *buf, size_t buf_len);

/**
 * @brief  Export the current playlist to a heap-allocated JSON buffer.
 *
 *         JSON uses the same playlist format as esp_playlist_save() writes to a file and
 *         as esp_playlist_load() / esp_playlist_import_ram() accept. The returned string is
 *         NUL-terminated. Caller must release it with free().
 *
 * @param[in]   handle   Playlist handle
 * @param[out]  out_buf  Receives the JSON buffer on success; set to NULL on failure
 * @param[out]  out_len  Optional; receives strlen(out_buf); may be NULL
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If handle or out_buf is NULL
 *       - ESP_ERR_NO_MEM       If allocation fails
 *       - ESP_FAIL             If serialization fails
 */
esp_err_t esp_playlist_export_ram(esp_playlist_handle_t handle, char **out_buf, size_t *out_len);

/**
 * @brief  Clear all items from the in-RAM playlist and unbind the media catalog.
 *
 *         Does not delete JSON or media DB files on disk. After clean the playlist can
 *         be bound to a different esp_media_db_handle_t via esp_playlist_import_media().
 *
 * @param[in]  handle  Playlist handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If handle is NULL
 */
esp_err_t esp_playlist_clean(esp_playlist_handle_t handle);

/**
 * @brief  Set repeat mode for navigation APIs.
 *
 * @param[in]  handle       Playlist handle
 * @param[in]  repeat_mode  Repeat behavior
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If handle is NULL or repeat_mode is out of range
 */
esp_err_t esp_playlist_set_repeat_mode(esp_playlist_handle_t handle, esp_playlist_repeat_mode_t repeat_mode);

/**
 * @brief  Set the current playback index without loading item info.
 *
 *         Default index after esp_playlist_new()
 *         is 0.
 *
 * @param[in]  handle  Playlist handle
 * @param[in]  index   Zero-based index; must be < item count
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If handle is NULL or index < 0
 *       - ESP_ERR_NOT_FOUND    If index >= item count
 */
esp_err_t esp_playlist_set_curr_index(esp_playlist_handle_t handle, int index);

/**
 * @brief  Advance to the next item and fill info.
 *
 *         Updates current index according to repeat_mode. REPEAT_ALL wraps at the end;
 *         REPEAT_NONE returns ESP_ERR_NOT_FOUND at the last item.
 *
 * @param[in]   handle  Playlist handle
 * @param[out]  info    Caller buffer; strings are copied on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If handle or info is NULL
 *       - ESP_ERR_NOT_FOUND      If the list is empty or the boundary is reached
 *       - ESP_ERR_INVALID_STATE  If a DB item has no bound media catalog
 *       - ESP_ERR_INVALID_SIZE   If a backing DB item exceeds its configured limit
 *       - ESP_FAIL               On internal media lookup failure
 */
esp_err_t esp_playlist_next(esp_playlist_handle_t handle, esp_playlist_info_t *info);

/**
 * @brief  Move to the previous item and fill info.
 *
 *         Updates current index according to repeat_mode. REPEAT_ALL wraps at the start;
 *         REPEAT_NONE returns ESP_ERR_NOT_FOUND at the first item.
 *
 * @param[in]   handle  Playlist handle
 * @param[out]  info    Caller buffer; strings are copied on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If handle or info is NULL
 *       - ESP_ERR_NOT_FOUND      If the list is empty or the boundary is reached
 *       - ESP_ERR_INVALID_STATE  If a DB item has no bound media catalog
 *       - ESP_ERR_INVALID_SIZE   If a backing DB item exceeds its configured limit
 *       - ESP_FAIL               On internal media lookup failure
 */
esp_err_t esp_playlist_prev(esp_playlist_handle_t handle, esp_playlist_info_t *info);

/**
 * @brief  Read the current item without changing the index.
 *
 *         Re-reads the bound media catalog on every call. Removed or changed rows are not
 *         served from an old playlist cache. Inline JSON items are read from the playlist.
 *
 * @param[in]   handle  Playlist handle
 * @param[out]  info    Caller buffer; strings are copied on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If handle or info is NULL
 *       - ESP_ERR_NOT_FOUND      If the list is empty
 *       - ESP_ERR_INVALID_STATE  If a DB item has no bound media catalog
 *       - ESP_ERR_INVALID_SIZE   If a backing DB item exceeds its configured limit
 *       - ESP_FAIL               On internal media lookup failure
 */
esp_err_t esp_playlist_curr(esp_playlist_handle_t handle, esp_playlist_info_t *info);

/**
 * @brief  Read one item by index without changing the current playback index.
 *
 * @param[in]   handle  Playlist handle
 * @param[in]   index   Zero-based index; must be < item count
 * @param[out]  info    Caller buffer; strings are copied on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If handle or info is NULL, or index < 0
 *       - ESP_ERR_NOT_FOUND      If index >= item count
 *       - ESP_ERR_INVALID_STATE  If a DB item has no bound media catalog
 *       - ESP_ERR_INVALID_SIZE   If a backing DB item exceeds its configured limit
 *       - ESP_FAIL               On internal media lookup failure
 */
esp_err_t esp_playlist_get_info(esp_playlist_handle_t handle, int index, esp_playlist_info_t *info);

/**
 * @brief  Get the number of items in the playlist.
 *
 * @param[in]   handle  Playlist handle
 * @param[out]  count   Receives item count on success
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If handle or count is NULL
 */
esp_err_t esp_playlist_get_count(esp_playlist_handle_t handle, int *count);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
