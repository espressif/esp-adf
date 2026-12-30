/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"

#include "esp_media_db.h"
#include "esp_playlist.h"

#include "adf_lang_core.h"
#include "adf_lang_player.h"

#define PLAYLIST_DEFAULT_NAME  "playlist"
#define PLAYLIST_DB_NAME       "adf_lang_playlist"
#define SCAN_EXT_MAX           8
#define SCAN_EXT_TEXT_MAX      64

/** @brief  A single player stream owns the list and its optional scan catalog. */
struct adf_lang_playlist {
    esp_playlist_handle_t  list;  /*!< Native queue */
    esp_media_db_handle_t  db;    /*!< Catalog referenced by scanned entries */
};

static const char *TAG = "ADF_LANG_PLAYLIST";

esp_err_t adf_lang_playlist_create(const adf_lang_playlist_cfg_t *cfg, adf_lang_playlist_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    struct adf_lang_playlist *h = calloc(1, sizeof(*h));
    ESP_RETURN_ON_FALSE(h != NULL, ESP_ERR_NO_MEM, TAG, "Create failed: no memory for handle");
    esp_playlist_cfg_t list_cfg = {
        .playlist_name = (cfg != NULL && cfg->name != NULL) ? cfg->name : PLAYLIST_DEFAULT_NAME,
    };
    esp_err_t ret = esp_playlist_new(&list_cfg, &h->list);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create '%s' failed: %s", list_cfg.playlist_name, esp_err_to_name(ret));
        free(h);
        return ret;
    }
    *out = h;
    return ESP_OK;
}

esp_err_t adf_lang_playlist_destroy(adf_lang_playlist_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: handle is NULL");

    if (handle->list != NULL) {
        ESP_RETURN_ON_ERROR(esp_playlist_del(handle->list), TAG, "Delete playlist");
        handle->list = NULL;
    }
    if (handle->db != NULL) {
        ESP_RETURN_ON_ERROR(esp_media_db_deinit(handle->db), TAG, "Delete scan catalog");
    }
    free(handle);
    return ESP_OK;
}

esp_err_t adf_lang_playlist_scan(adf_lang_playlist_handle_t handle, const char *dir, const char *extensions,
                                 uint8_t depth)
{
    ESP_RETURN_ON_FALSE(handle != NULL && dir != NULL, ESP_ERR_INVALID_ARG, TAG, "Scan failed: handle or dir is NULL");
    /* Each entry gets a leading '.', so the copy needs one extra byte per extension */
    char ext_text[SCAN_EXT_TEXT_MAX + SCAN_EXT_MAX] = {0};
    const char *exts[SCAN_EXT_MAX] = {0};
    uint8_t ext_num = 0;
    if (extensions != NULL) {
        char src[SCAN_EXT_TEXT_MAX];
        ESP_RETURN_ON_FALSE(strlcpy(src, extensions, sizeof(src)) < sizeof(src), ESP_ERR_INVALID_ARG, TAG,
                            "Scan failed: extension list longer than %d", SCAN_EXT_TEXT_MAX - 1);
        char *save = NULL;
        size_t used = 0;
        for (char *tok = strtok_r(src, ", ", &save); tok != NULL; tok = strtok_r(NULL, ", ", &save)) {
            ESP_RETURN_ON_FALSE(ext_num < SCAN_EXT_MAX, ESP_ERR_INVALID_ARG, TAG,
                                "Scan failed: more than %d extensions", SCAN_EXT_MAX);
            exts[ext_num++] = &ext_text[used];
            used += (size_t)snprintf(&ext_text[used], sizeof(ext_text) - used, ".%s", tok) + 1;
        }
    }
    esp_err_t ret = ESP_OK;
    if (handle->db == NULL) {
        esp_media_db_cfg_t db_cfg = {
            .storage_type = ESP_DB_STORAGE_RAM,
            .storage_path = PLAYLIST_DB_NAME,
        };
        ret = esp_media_db_init(&db_cfg, &handle->db);
        ESP_RETURN_ON_ERROR(ret, TAG, "Scan '%s' failed: catalog init returned %s", dir, esp_err_to_name(ret));
    }
    /* Items imported from the catalog point into it, so empty the list before the catalog */
    (void)esp_playlist_clean(handle->list);
    (void)esp_media_db_clean(handle->db);
    esp_media_db_scan_cfg_t scan_cfg = {
        .skip_duplicate = false,
        .path = dir,
        .scan_depth = depth,
        .file_extensions = ext_num > 0 ? exts : NULL,
        .file_extension_count = ext_num,
    };
    ret = esp_media_db_scan(handle->db, &scan_cfg);
    ESP_RETURN_ON_ERROR(ret, TAG, "Scan '%s' failed: %s", dir, esp_err_to_name(ret));
    ret = esp_playlist_import_media(handle->list, handle->db, NULL);
    if (ret == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Scan '%s': no matching file", dir);
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "Scan '%s' failed: import returned %s", dir, esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_add(adf_lang_playlist_handle_t handle, const char *url, const char *name)
{
    ESP_RETURN_ON_FALSE(handle != NULL && url != NULL, ESP_ERR_INVALID_ARG, TAG, "Add failed: handle or url is NULL");
    char auto_name[ESP_PLAYLIST_MEDIA_NAME_MAX];
    if (name == NULL) {
        strlcpy(auto_name, url, sizeof(auto_name));
        name = auto_name;
    }
    esp_err_t ret = esp_playlist_append(handle->list, name, url);
    ESP_RETURN_ON_ERROR(ret, TAG, "Add failed: append returned %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_clear(adf_lang_playlist_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Clear failed: handle is NULL");
    esp_err_t ret = esp_playlist_clean(handle->list);
    ESP_RETURN_ON_ERROR(ret, TAG, "Clear failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_load(adf_lang_playlist_handle_t handle, const char *path)
{
    ESP_RETURN_ON_FALSE(handle != NULL && path != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Load failed: handle or path is NULL");
    esp_err_t ret = esp_playlist_load(handle->list, path);
    ESP_RETURN_ON_ERROR(ret, TAG, "Load '%s' failed: %s", path, esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_save(adf_lang_playlist_handle_t handle, const char *path)
{
    ESP_RETURN_ON_FALSE(handle != NULL && path != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Save failed: handle or path is NULL");
    esp_err_t ret = esp_playlist_save(handle->list, path);
    ESP_RETURN_ON_ERROR(ret, TAG, "Save '%s' failed: %s", path, esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_import_json(adf_lang_playlist_handle_t handle, const char *json)
{
    ESP_RETURN_ON_FALSE(handle != NULL && json != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Import failed: handle or json is NULL");
    esp_err_t ret = esp_playlist_import_ram(handle->list, json, 0);
    ESP_RETURN_ON_ERROR(ret, TAG, "Import failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_export_json(adf_lang_playlist_handle_t handle, char **out_json)
{
    ESP_RETURN_ON_FALSE(handle != NULL && out_json != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Export failed: handle or out_json is NULL");
    esp_err_t ret = esp_playlist_export_ram(handle->list, out_json, NULL);
    ESP_RETURN_ON_ERROR(ret, TAG, "Export failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_get_count(adf_lang_playlist_handle_t handle, int *out_count)
{
    ESP_RETURN_ON_FALSE(handle != NULL && out_count != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Get count failed: handle or out_count is NULL");
    esp_err_t ret = esp_playlist_get_count(handle->list, out_count);
    ESP_RETURN_ON_ERROR(ret, TAG, "Get count failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_playlist_get_item(adf_lang_playlist_handle_t handle, int index, char *url, size_t url_size,
                                     char *name, size_t name_size)
{
    ESP_RETURN_ON_FALSE(handle != NULL && index >= 0, ESP_ERR_INVALID_ARG, TAG, "Get item failed: bad handle or index");
    ESP_RETURN_ON_FALSE((url == NULL && url_size == 0) || (url != NULL && url_size > 0),
                        ESP_ERR_INVALID_SIZE, TAG, "Get item %d failed: invalid URL buffer size", index);
    ESP_RETURN_ON_FALSE((name == NULL && name_size == 0) || (name != NULL && name_size > 0),
                        ESP_ERR_INVALID_SIZE, TAG, "Get item %d failed: invalid name buffer size", index);

    esp_playlist_info_t info = {0};
    esp_err_t ret = esp_playlist_get_info(handle->list, index, &info);
    if (ret == ESP_ERR_NOT_FOUND) {
        ESP_LOGE(TAG, "Get item %d failed: index out of range", index);
        ret = ESP_ERR_INVALID_ARG;
    } else if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get item %d failed: %s", index, esp_err_to_name(ret));
    } else {
        bool fits = true;
        if (url != NULL) {
            fits = strlcpy(url, info.media_url, url_size) < url_size;
        }
        if (name != NULL) {
            fits = (strlcpy(name, info.media_name, name_size) < name_size) && fits;
        }
        if (!fits) {
            ESP_LOGW(TAG, "Get item %d: buffer too small, copy truncated", index);
            ret = ESP_ERR_INVALID_SIZE;
        }
    }
    return ret;
}

void *adf_lang_playlist_native(adf_lang_playlist_handle_t handle)
{
    return handle != NULL ? handle->list : NULL;
}
