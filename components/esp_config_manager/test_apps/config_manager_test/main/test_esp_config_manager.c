/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_vfs.h"

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "unity.h"

#include "esp_config_manager.h"
#include "esp_config_storage.h"

#define MOCK_CAP  512

typedef struct {
    uint8_t  blob[2][MOCK_CAP];
    size_t   len[2];
    bool     fail_write_primary;
    bool     fail_write_backup;
    bool     fail_read_primary;
    bool     fail_read_backup;
} mock_ram_ctx_t;

static mock_ram_ctx_t s_mock_ram;
static uint8_t s_blob_copy[2][MOCK_CAP];

static void mock_ram_reset(mock_ram_ctx_t *m)
{
    memset(m, 0, sizeof(*m));
}

/** One BSS copy: a stack mock_ram_ctx_t is 1 KB and overflows the default main task. */
static mock_ram_ctx_t *test_mock_ram(void)
{
    mock_ram_reset(&s_mock_ram);
    return &s_mock_ram;
}

static esp_err_t mock_ram_read(void *ctx, esp_config_slot_t slot, uint8_t *buf, size_t *inout_len)
{
    mock_ram_ctx_t *m = (mock_ram_ctx_t *)ctx;
    int idx = (slot == ESP_CONFIG_SLOT_PRIMARY) ? 0 : 1;
    if ((idx == 0 && m->fail_read_primary) || (idx == 1 && m->fail_read_backup)) {
        return ESP_FAIL;
    }
    if (m->len[idx] == 0) {
        *inout_len = 0;
        return ESP_ERR_NOT_FOUND;
    }
    if (*inout_len < m->len[idx]) {
        *inout_len = m->len[idx];
        return ESP_ERR_NO_MEM;
    }
    memcpy(buf, m->blob[idx], m->len[idx]);
    *inout_len = m->len[idx];
    return ESP_OK;
}

static esp_err_t mock_ram_write(void *ctx, esp_config_slot_t slot, const uint8_t *buf, size_t len)
{
    mock_ram_ctx_t *m = (mock_ram_ctx_t *)ctx;
    int idx = (slot == ESP_CONFIG_SLOT_PRIMARY) ? 0 : 1;
    if ((idx == 0 && m->fail_write_primary) || (idx == 1 && m->fail_write_backup)) {
        return ESP_FAIL;
    }
    TEST_ASSERT_LESS_OR_EQUAL(MOCK_CAP, len);
    memcpy(m->blob[idx], buf, len);
    m->len[idx] = len;
    return ESP_OK;
}

static esp_err_t mock_ram_erase(void *ctx, esp_config_slot_t slot)
{
    mock_ram_ctx_t *m = (mock_ram_ctx_t *)ctx;
    int idx = (slot == ESP_CONFIG_SLOT_PRIMARY) ? 0 : 1;
    m->len[idx] = 0;
    return ESP_OK;
}

static const esp_config_storage_ops_t s_mock_ram_ops = {
    .read  = mock_ram_read,
    .write = mock_ram_write,
    .erase = mock_ram_erase,
};

static esp_err_t test_ram_storage_open(mock_ram_ctx_t *ram, esp_config_storage_t *out)
{
    return esp_config_storage_init(&s_mock_ram_ops, (void *)ram, out);
}

typedef struct __attribute__((packed)) {
    uint32_t  u32;
    uint16_t  u16;
    uint8_t   pad[10];
} test_pod_t;

static const test_pod_t s_test_defaults = {.u32 = 0x11223344, .u16 = 0xAABB, .pad = {0x11}};

typedef struct {
    uint8_t  key;
} xor_crypto_ctx_t;

static esp_err_t xor_encrypt(void *ctx, const uint8_t *in, size_t in_len, uint8_t *out, size_t out_size,
                             size_t *out_len)
{
    xor_crypto_ctx_t *x = (xor_crypto_ctx_t *)ctx;
    if (out_size < in_len) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < in_len; i++) {
        out[i] = (uint8_t)(in[i] ^ x->key);
    }
    *out_len = in_len;
    return ESP_OK;
}

static esp_err_t xor_decrypt(void *ctx, const uint8_t *in, size_t in_len, uint8_t *out, size_t out_size,
                             size_t *out_len)
{
    return xor_encrypt(ctx, in, in_len, out, out_size, out_len);
}

static esp_err_t merge_always_fail(void *user_ctx, const void *loaded, size_t loaded_len, uint32_t loaded_ver,
                                   const void *defaults, size_t default_size, void *out)
{
    (void)user_ctx;
    (void)loaded;
    (void)loaded_len;
    (void)loaded_ver;
    (void)defaults;
    (void)default_size;
    (void)out;
    return ESP_ERR_INVALID_STATE;
}

/** Succeeds for fresh defaults merge (no stored payload); fails once a stored payload is present. */
static esp_err_t merge_reject_nonempty_loaded(void *user_ctx, const void *loaded, size_t loaded_len,
                                              uint32_t loaded_ver, const void *defaults, size_t default_size,
                                              void *out)
{
    (void)user_ctx;
    (void)loaded_ver;
    if (loaded_len > 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    memcpy(out, defaults, default_size);
    return ESP_OK;
}

static esp_err_t merge_count_prefix(void *user_ctx, const void *loaded, size_t loaded_len, uint32_t loaded_ver,
                                    const void *defaults, size_t default_size, void *out)
{
    (void)loaded_ver;
    int *ctr = (int *)user_ctx;
    (*ctr)++;
    memcpy(out, defaults, default_size);
    if (loaded && loaded_len > 0) {
        size_t n = loaded_len < default_size ? loaded_len : default_size;
        memcpy(out, loaded, n);
    }
    return ESP_OK;
}

TEST_CASE("esp_config_manager init rejects invalid arguments", "[esp_config_manager]")
{
    esp_config_manager_handle_t h = NULL;
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);

    esp_config_storage_t store = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &store));

    esp_config_manager_cfg_t cfg = {
        .storage = store,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 1,
    };

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(NULL, &h));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&cfg, NULL));

    esp_config_manager_cfg_t bad = cfg;
    bad.storage = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&bad, &h));

    static const esp_config_storage_ops_t s_ops_no_read = {
        .read = NULL,
        .write = mock_ram_write,
    };
    esp_config_storage_t junk = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_storage_init(&s_ops_no_read, (void *)ram, &junk));
    TEST_ASSERT_NULL(junk);

    bad = cfg;
    bad.default_config = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&bad, &h));

    bad = cfg;
    bad.default_size = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&bad, &h));

    bad = cfg;
    bad.crypto_extra_size = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&bad, &h));

    TEST_ASSERT_NULL(h);
    esp_config_storage_deinit(store);
}

TEST_CASE("esp_config_manager deinit NULL is safe", "[esp_config_manager]")
{
    esp_config_manager_deinit(NULL);
}

TEST_CASE("esp_config_manager load rejects NULL output", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_load(h, NULL, NULL));
    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager save rejects invalid image", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 3,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_save(h, NULL, sizeof(s_test_defaults)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_save(h, &s_test_defaults, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_save(h, &s_test_defaults, (size_t)-1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_save(h, &s_test_defaults,
                                                                   sizeof(s_test_defaults) + 1));
    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager defaults path persists and reloads", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 4,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t out = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &out, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_DEFAULTS, info.source);
    TEST_ASSERT_EQUAL(0, info.primary_repair_scheduled);
    TEST_ASSERT_EQUAL_MEMORY(&s_test_defaults, &out, sizeof(out));
    TEST_ASSERT(ram->len[0] > 0 && ram->len[1] > 0);
    TEST_ASSERT_TRUE(ram->len[0] > cfg.default_size);

    memset(&out, 0, sizeof(out));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &out, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&s_test_defaults, &out, sizeof(out));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager save load roundtrip on RAM mock", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 5,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t w = s_test_defaults;
    w.u32 = 0xDEADBEEF;
    w.u16 = 3;
    memset(w.pad, 0xCC, sizeof(w.pad));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager uses backup when primary missing", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 6,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t w = s_test_defaults;
    w.u32 = 7;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    TEST_ASSERT_EQUAL(ESP_OK, mock_ram_erase(ram, ESP_CONFIG_SLOT_PRIMARY));
    TEST_ASSERT_EQUAL(0, ram->len[0]);
    TEST_ASSERT(ram->len[1] > 0);

    test_pod_t r = {0};
    esp_config_load_info_t info;
    memset(&info, 0, sizeof(info));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_BACKUP, info.source);
    TEST_ASSERT_TRUE(info.primary_repair_scheduled);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager backup when primary CRC corrupt then repair", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 7,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t w = s_test_defaults;
    w.u32 = 99;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    if (ram->len[0] > 4) {
        ram->blob[0][4] ^= 0xFF;
    }

    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_BACKUP, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));
    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager default merge keeps tail when stored payload shorter", "[esp_config_manager]")
{
    typedef struct __attribute__((packed)) {
        uint8_t  head[4];
        uint8_t  tail[12];
    } wide_t;

    const wide_t defs = {.head = {1, 2, 3, 4}, .tail = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9}};
    uint8_t old_partial[2] = {0xAA, 0xBB};

    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_cfg_t old_cfg = {
        .storage = st,
        .default_config = old_partial,
        .default_size = sizeof(old_partial),
        .schema_version = 8,
    };
    esp_config_manager_handle_t old_h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&old_cfg, &old_h));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(old_h, old_partial, sizeof(old_partial)));
    esp_config_manager_deinit(old_h);

    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &defs,
        .default_size = sizeof(defs),
        .schema_version = 8,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    wide_t out;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &out, NULL));
    TEST_ASSERT_EQUAL(0xAA, out.head[0]);
    TEST_ASSERT_EQUAL(0xBB, out.head[1]);
    TEST_ASSERT_EQUAL(3, out.head[2]);
    TEST_ASSERT_EQUAL(4, out.head[3]);
    TEST_ASSERT_EQUAL_MEMORY(defs.tail, out.tail, sizeof(out.tail));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager merge_fn failure on defaults path", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 9,
        .merge_fn = merge_always_fail,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_config_manager_load(h, &out, NULL));
    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager merge_fn failure after valid stored record", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));

    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 10,
    };

    esp_config_manager_handle_t h1 = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h1));
    test_pod_t w = s_test_defaults;
    w.u32 = 0xCAFEBABE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h1, &w, sizeof(w)));
    esp_config_manager_deinit(h1);

    esp_config_manager_handle_t h2 = NULL;
    esp_config_manager_cfg_t cfg2 = cfg;
    cfg2.merge_fn = merge_reject_nonempty_loaded;
    cfg2.merge_ctx = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg2, &h2));

    test_pod_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_RESPONSE, esp_config_manager_load(h2, &out, NULL));
    esp_config_manager_deinit(h2);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager custom merge_fn is invoked", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    int merges = 0;
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 11,
        .merge_fn = merge_count_prefix,
        .merge_ctx = &merges,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t out;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &out, NULL));
    TEST_ASSERT_EQUAL(1, merges);
    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager XOR crypto roundtrip", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    xor_crypto_ctx_t x = {.key = 0x5A};
    esp_config_crypto_ops_t cry = {.encrypt = xor_encrypt, .decrypt = xor_decrypt, .ctx = &x};

    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 12,
        .crypto = &cry,
        .crypto_extra_size = 0,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t w = s_test_defaults;
    w.u32 = 0x01020304;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    test_pod_t r = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, NULL));
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager save fails if any slot write fails", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 13,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t w1 = s_test_defaults;
    w1.u32 = 0x11110001;
    test_pod_t w2 = s_test_defaults;
    w2.u32 = 0x22220002;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w1, sizeof(w1)));
    size_t backup_len_before = ram->len[1];
    memcpy(s_blob_copy[0], ram->blob[1], backup_len_before);

    /* Primary write fails: backup must keep the previous valid record and must not be written */
    ram->fail_write_primary = true;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_manager_save(h, &w2, sizeof(w2)));
    ram->fail_write_primary = false;
    TEST_ASSERT_EQUAL(backup_len_before, ram->len[1]);
    TEST_ASSERT_EQUAL_MEMORY(s_blob_copy[0], ram->blob[1], backup_len_before);
    test_pod_t r = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, NULL));
    TEST_ASSERT_EQUAL_MEMORY(&w1, &r, sizeof(r));

    /* Backup write fails: primary already holds the new record */
    ram->fail_write_backup = true;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_manager_save(h, &w2, sizeof(w2)));
    ram->fail_write_backup = false;
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w2, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager repeated init deinit load save", "[esp_config_manager]")
{
    for (int i = 0; i < 15; i++) {
        mock_ram_ctx_t *ram = test_mock_ram();
        mock_ram_reset(ram);
        esp_config_storage_t st = NULL;
        TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
        esp_config_manager_handle_t h = NULL;
        esp_config_manager_cfg_t cfg = {
            .storage = st,
            .default_config = &s_test_defaults,
            .default_size = sizeof(s_test_defaults),
            .schema_version = 15 + (uint32_t)i,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
        test_pod_t buf;
        TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &buf, NULL));
        buf.u32 = (uint32_t)i;
        TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &buf, sizeof(buf)));
        esp_config_manager_deinit(h);
        esp_config_storage_deinit(st);
    }
}

TEST_CASE("esp_config_manager defaults persist fails when storage write fails", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    ram->fail_write_primary = true;
    ram->fail_write_backup = true;

    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 20,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_manager_load(h, &out, NULL));
    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager NVS storage smoke", "[esp_config_manager]")
{
    const esp_config_storage_nvs_t nvs_cfg = {
        .nvs_namespace = "cfg_mgr_ut",
        .key_primary = "p",
        .key_backup = "b",
    };

    nvs_handle_t nh;
    TEST_ASSERT_EQUAL(ESP_OK, nvs_open(nvs_cfg.nvs_namespace, NVS_READWRITE, &nh));
    nvs_erase_all(nh);
    nvs_commit(nh);
    nvs_close(nh);

    esp_config_storage_t nvs_store = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_storage_init_nvs(&nvs_cfg, &nvs_store));

    esp_config_manager_handle_t h = NULL;
    esp_config_manager_cfg_t cfg = {
        .storage = nvs_store,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 100,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t one;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &one, NULL));
    TEST_ASSERT_EQUAL_MEMORY(&s_test_defaults, &one, sizeof(one));

    test_pod_t two = s_test_defaults;
    two.u32 = 0x600DF00D;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &two, sizeof(two)));

    esp_config_manager_deinit(h);
    h = NULL;

    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    test_pod_t three;
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &three, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&two, &three, sizeof(three));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(nvs_store);
}

/** Record magic of the private wire format (see esp_config_manager.c) */
#define TEST_RECORD_MAGIC  0x30666765u

static void test_open_mgr(mock_ram_ctx_t *ram, esp_config_storage_t *st, esp_config_manager_handle_t *h,
                          uint32_t schema_version)
{
    mock_ram_reset(ram);
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, st));
    esp_config_manager_cfg_t cfg = {
        .storage = *st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = schema_version,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, h));
}

TEST_CASE("esp_config_manager rejects wrapping payload_len and falls back to backup", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    esp_config_storage_t st = NULL;
    esp_config_manager_handle_t h = NULL;
    test_open_mgr(ram, &st, &h, 30);

    test_pod_t w = s_test_defaults;
    w.u32 = 0x0BADF00D;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    /* Header-only primary record: valid magic, payload_len close to UINT32_MAX (hdr + len wraps on 32-bit) */
    const uint32_t forged[4] = {TEST_RECORD_MAGIC, 30, 0xFFFFFFF8u, 0};
    memcpy(ram->blob[0], forged, sizeof(forged));
    ram->len[0] = sizeof(forged);

    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_BACKUP, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager primary read error falls back to backup", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    esp_config_storage_t st = NULL;
    esp_config_manager_handle_t h = NULL;
    test_open_mgr(ram, &st, &h, 31);

    test_pod_t w = s_test_defaults;
    w.u32 = 0x5EED0001;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    ram->fail_read_primary = true;
    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_BACKUP, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    /* Both slots unreadable: error is returned and storage is not overwritten with defaults */
    size_t before_len[2] = {ram->len[0], ram->len[1]};
    memcpy(s_blob_copy, ram->blob, sizeof(s_blob_copy));
    ram->fail_read_backup = true;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(before_len[0], ram->len[0]);
    TEST_ASSERT_EQUAL(before_len[1], ram->len[1]);
    TEST_ASSERT_EQUAL_MEMORY(s_blob_copy, ram->blob, sizeof(s_blob_copy));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

typedef struct {
    uint8_t  key;
    int      fail_calls;  /*!< Number of next decrypt calls that fail with ESP_FAIL */
} xor_flaky_ctx_t;

static esp_err_t xor_flaky_encrypt(void *ctx, const uint8_t *in, size_t in_len, uint8_t *out, size_t out_size,
                                   size_t *out_len)
{
    xor_flaky_ctx_t *x = (xor_flaky_ctx_t *)ctx;
    xor_crypto_ctx_t k = {.key = x->key};
    return xor_encrypt(&k, in, in_len, out, out_size, out_len);
}

static esp_err_t xor_flaky_decrypt(void *ctx, const uint8_t *in, size_t in_len, uint8_t *out, size_t out_size,
                                   size_t *out_len)
{
    xor_flaky_ctx_t *x = (xor_flaky_ctx_t *)ctx;
    if (x->fail_calls > 0) {
        x->fail_calls--;
        return ESP_FAIL;
    }
    return xor_flaky_encrypt(ctx, in, in_len, out, out_size, out_len);
}

TEST_CASE("esp_config_manager primary decrypt error falls back to backup", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    xor_flaky_ctx_t x = {.key = 0x3C};
    esp_config_crypto_ops_t cry = {.encrypt = xor_flaky_encrypt, .decrypt = xor_flaky_decrypt, .ctx = &x};
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 32,
        .crypto = &cry,
    };
    esp_config_manager_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    test_pod_t w = s_test_defaults;
    w.u32 = 0x5EED0002;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    x.fail_calls = 1;  /* Primary decrypt fails, backup decrypt succeeds */
    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_BACKUP, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager loads record written with larger default_size", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));

    uint8_t big_defaults[32] = {0};
    uint8_t big[32];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(0xA0 + i);
    }
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = big_defaults,
        .default_size = sizeof(big_defaults),
        .schema_version = 33,
    };
    esp_config_manager_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, big, sizeof(big)));
    esp_config_manager_deinit(h);

    /* New firmware: struct shrank to 16 bytes */
    uint8_t small_defaults[16] = {0};
    cfg.default_config = small_defaults;
    cfg.default_size = sizeof(small_defaults);
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    uint8_t out[16] = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, out, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(big, out, sizeof(out));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

typedef struct {
    int       calls;
    uint32_t  last_loaded_ver;
    size_t    last_loaded_len;
} merge_ver_probe_t;

static esp_err_t merge_record_version(void *user_ctx, const void *loaded, size_t loaded_len, uint32_t loaded_ver,
                                      const void *defaults, size_t default_size, void *out)
{
    merge_ver_probe_t *p = (merge_ver_probe_t *)user_ctx;
    p->calls++;
    p->last_loaded_ver = loaded_ver;
    p->last_loaded_len = loaded_len;
    memcpy(out, defaults, default_size);
    return ESP_OK;
}

TEST_CASE("esp_config_manager merge_fn receives stored schema version", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    esp_config_storage_t st = NULL;
    esp_config_manager_handle_t h = NULL;
    test_open_mgr(ram, &st, &h, 1);
    test_pod_t w = s_test_defaults;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));
    esp_config_manager_deinit(h);

    merge_ver_probe_t probe = {0};
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 2,
        .merge_fn = merge_record_version,
        .merge_ctx = &probe,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    test_pod_t r;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, NULL));
    TEST_ASSERT_EQUAL(1, probe.calls);
    TEST_ASSERT_EQUAL_UINT32(1, probe.last_loaded_ver);
    TEST_ASSERT_EQUAL(sizeof(w), probe.last_loaded_len);

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager valid primary repairs corrupt backup", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    esp_config_storage_t st = NULL;
    esp_config_manager_handle_t h = NULL;
    test_open_mgr(ram, &st, &h, 34);

    test_pod_t w = s_test_defaults;
    w.u32 = 0x5EED0006;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));
    ram->blob[1][ram->len[1] - 1] ^= 0xFF;  /* Corrupt backup payload */

    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL(ram->len[0], ram->len[1]);
    TEST_ASSERT_EQUAL_MEMORY(ram->blob[0], ram->blob[1], ram->len[0]);

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager defaults_no_persist keeps invalid slots", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 35,
        .defaults_no_persist = true,
    };
    esp_config_manager_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));

    static const uint8_t junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    memcpy(ram->blob[0], junk, sizeof(junk));
    memcpy(ram->blob[1], junk, sizeof(junk));
    ram->len[0] = sizeof(junk);
    ram->len[1] = sizeof(junk);

    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_DEFAULTS, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&s_test_defaults, &r, sizeof(r));
    TEST_ASSERT_EQUAL(sizeof(junk), ram->len[0]);
    TEST_ASSERT_EQUAL(sizeof(junk), ram->len[1]);
    TEST_ASSERT_EQUAL_MEMORY(junk, ram->blob[0], sizeof(junk));
    TEST_ASSERT_EQUAL_MEMORY(junk, ram->blob[1], sizeof(junk));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

TEST_CASE("esp_config_manager init rejects unpaired crypto and duplicate slots", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    mock_ram_reset(ram);
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, test_ram_storage_open(ram, &st));
    xor_crypto_ctx_t x = {.key = 0x11};
    esp_config_crypto_ops_t enc_only = {.encrypt = xor_encrypt, .ctx = &x};
    esp_config_crypto_ops_t dec_only = {.decrypt = xor_decrypt, .ctx = &x};
    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 36,
        .crypto = &enc_only,
    };
    esp_config_manager_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&cfg, &h));
    cfg.crypto = &dec_only;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_manager_init(&cfg, &h));
    TEST_ASSERT_NULL(h);
    esp_config_storage_deinit(st);

    esp_config_storage_t bad = NULL;
    const esp_config_storage_nvs_t nvs_same = {.nvs_namespace = "cfg_ut", .key_primary = "k", .key_backup = "k"};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_storage_init_nvs(&nvs_same, &bad));
    const esp_config_storage_nvs_t nvs_long = {
        .nvs_namespace = "cfg_ut", .key_primary = "key_longer_than_15", .key_backup = "b"};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_storage_init_nvs(&nvs_long, &bad));
    const esp_config_storage_fs_t fs_same = {.path_primary = "/x/cfg.bin", .path_backup = "/x/cfg.bin"};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_storage_init_fs(&fs_same, &bad));
    const esp_config_storage_flash_t flash_same = {.label_primary = "cfg", .label_backup = "cfg"};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_config_storage_init_flash(&flash_same, &bad));
    TEST_ASSERT_NULL(bad);
}

typedef struct {
    esp_config_manager_handle_t  h;
    SemaphoreHandle_t            done;
    int                          save_errors;
} concurrent_save_ctx_t;

#define CONCURRENT_ITERATIONS  50
#define CONCURRENT_VAL_A       0xAAAA0001u
#define CONCURRENT_VAL_B       0xBBBB0002u

static void concurrent_save_task(void *arg)
{
    concurrent_save_ctx_t *c = (concurrent_save_ctx_t *)arg;
    for (int i = 0; i < CONCURRENT_ITERATIONS; i++) {
        test_pod_t w = s_test_defaults;
        w.u32 = (i & 1) ? CONCURRENT_VAL_B : CONCURRENT_VAL_A;
        if (esp_config_manager_save(c->h, &w, sizeof(w)) != ESP_OK) {
            c->save_errors++;
        }
        vTaskDelay(1);
    }
    xSemaphoreGive(c->done);
    vTaskDelete(NULL);
}

TEST_CASE("esp_config_manager concurrent load and save on one handle", "[esp_config_manager]")
{
    mock_ram_ctx_t *ram = test_mock_ram();
    esp_config_storage_t st = NULL;
    esp_config_manager_handle_t h = NULL;
    test_open_mgr(ram, &st, &h, 37);
    test_pod_t w = s_test_defaults;
    w.u32 = CONCURRENT_VAL_A;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));

    concurrent_save_ctx_t c = {.h = h, .done = xSemaphoreCreateBinary()};
    TEST_ASSERT_NOT_NULL(c.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(concurrent_save_task, "cfg_save", 4096, &c, uxTaskPriorityGet(NULL),
                                          NULL));
    for (int i = 0; i < CONCURRENT_ITERATIONS; i++) {
        test_pod_t r = {0};
        esp_config_load_info_t info;
        TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
        TEST_ASSERT_TRUE(r.u32 == CONCURRENT_VAL_A || r.u32 == CONCURRENT_VAL_B);
        TEST_ASSERT_NOT_EQUAL(ESP_CONFIG_LOAD_SOURCE_DEFAULTS, info.source);
        vTaskDelay(1);
    }
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(c.done, pdMS_TO_TICKS(10000)));
    TEST_ASSERT_EQUAL(0, c.save_errors);
    /* Give happens just before vTaskDelete(NULL). Yield so the idle task can free the
     * worker TCB and 4096-byte stack; otherwise tearDown's leak check reports ~4 KB. */
    vTaskDelay(pdMS_TO_TICKS(50));
    vSemaphoreDelete(c.done);

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
}

#if CONFIG_VFS_SUPPORT_IO && CONFIG_VFS_SUPPORT_DIR

#define RAMFS_FILES  6
#define RAMFS_FDS    4
#define RAMFS_NAME   24
#define RAMFS_CAP    256
#define RAMFS_BASE   "/cfgut"

typedef struct {
    bool     used;
    char     name[RAMFS_NAME];
    uint8_t  data[RAMFS_CAP];
    size_t   len;
} ramfs_file_t;

typedef struct {
    bool          used;
    ramfs_file_t *file;
    size_t        pos;
} ramfs_fd_t;

typedef struct {
    ramfs_file_t  files[RAMFS_FILES];
    ramfs_fd_t    fds[RAMFS_FDS];
    int           fail_open_errno;  /*!< Next open fails once with this errno, then the field is cleared */
    bool          fail_write;       /*!< write() returns EIO until cleared */
    bool          fail_rename;      /*!< rename() returns EIO until cleared */
} ramfs_t;

static ramfs_file_t *ramfs_find(ramfs_t *fs, const char *path)
{
    for (int i = 0; i < RAMFS_FILES; i++) {
        if (fs->files[i].used && strcmp(fs->files[i].name, path) == 0) {
            return &fs->files[i];
        }
    }
    return NULL;
}

static int ramfs_open(void *ctx, const char *path, int flags, int mode)
{
    (void)mode;
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fs->fail_open_errno != 0) {
        errno = fs->fail_open_errno;
        fs->fail_open_errno = 0;
        return -1;
    }
    if (!path || strlen(path) >= RAMFS_NAME) {
        errno = ENAMETOOLONG;
        return -1;
    }

    ramfs_file_t *file = ramfs_find(fs, path);
    if (!file) {
        if ((flags & O_CREAT) == 0) {
            errno = ENOENT;
            return -1;
        }
        for (int i = 0; i < RAMFS_FILES; i++) {
            if (!fs->files[i].used) {
                file = &fs->files[i];
                break;
            }
        }
        if (!file) {
            errno = ENOSPC;
            return -1;
        }
        memset(file, 0, sizeof(*file));
        file->used = true;
        snprintf(file->name, sizeof(file->name), "%s", path);
    }
    if ((flags & O_TRUNC) != 0) {
        file->len = 0;
    }

    for (int i = 0; i < RAMFS_FDS; i++) {
        if (!fs->fds[i].used) {
            fs->fds[i].used = true;
            fs->fds[i].file = file;
            fs->fds[i].pos = 0;
            return i;
        }
    }
    errno = EMFILE;
    return -1;
}

static ssize_t ramfs_write(void *ctx, int fd, const void *data, size_t size)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fs->fail_write) {
        errno = EIO;
        return -1;
    }
    if (fd < 0 || fd >= RAMFS_FDS || !fs->fds[fd].used) {
        errno = EBADF;
        return -1;
    }
    ramfs_fd_t *slot = &fs->fds[fd];
    if (slot->pos + size > RAMFS_CAP) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(slot->file->data + slot->pos, data, size);
    slot->pos += size;
    if (slot->pos > slot->file->len) {
        slot->file->len = slot->pos;
    }
    return (ssize_t)size;
}

static ssize_t ramfs_read(void *ctx, int fd, void *dst, size_t size)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fd < 0 || fd >= RAMFS_FDS || !fs->fds[fd].used) {
        errno = EBADF;
        return -1;
    }
    ramfs_fd_t *slot = &fs->fds[fd];
    size_t avail = (slot->pos < slot->file->len) ? (slot->file->len - slot->pos) : 0;
    if (size > avail) {
        size = avail;
    }
    memcpy(dst, slot->file->data + slot->pos, size);
    slot->pos += size;
    return (ssize_t)size;
}

static off_t ramfs_lseek(void *ctx, int fd, off_t offset, int whence)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fd < 0 || fd >= RAMFS_FDS || !fs->fds[fd].used) {
        errno = EBADF;
        return -1;
    }
    ramfs_fd_t *slot = &fs->fds[fd];
    off_t next = (off_t)slot->pos;
    if (whence == SEEK_SET) {
        next = offset;
    } else if (whence == SEEK_CUR) {
        next = (off_t)slot->pos + offset;
    } else if (whence == SEEK_END) {
        next = (off_t)slot->file->len + offset;
    } else {
        errno = EINVAL;
        return -1;
    }
    if (next < 0) {
        errno = EINVAL;
        return -1;
    }
    slot->pos = (size_t)next;
    return next;
}

static int ramfs_close(void *ctx, int fd)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fd < 0 || fd >= RAMFS_FDS || !fs->fds[fd].used) {
        errno = EBADF;
        return -1;
    }
    fs->fds[fd].used = false;
    fs->fds[fd].file = NULL;
    return 0;
}

static int ramfs_fstat(void *ctx, int fd, struct stat *st)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fd < 0 || fd >= RAMFS_FDS || !fs->fds[fd].used || !st) {
        errno = EBADF;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG;
    st->st_size = (off_t)fs->fds[fd].file->len;
    return 0;
}

static int ramfs_unlink(void *ctx, const char *path)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    ramfs_file_t *file = ramfs_find(fs, path);
    if (!file) {
        errno = ENOENT;
        return -1;
    }
    file->used = false;
    return 0;
}

static int ramfs_rename(void *ctx, const char *src, const char *dst)
{
    ramfs_t *fs = (ramfs_t *)ctx;
    if (fs->fail_rename) {
        errno = EIO;
        return -1;
    }
    ramfs_file_t *from = ramfs_find(fs, src);
    if (!from) {
        errno = ENOENT;
        return -1;
    }
    if (strlen(dst) >= RAMFS_NAME) {
        errno = ENAMETOOLONG;
        return -1;
    }
    ramfs_file_t *to = ramfs_find(fs, dst);
    if (to && to != from) {
        to->used = false;
    }
    snprintf(from->name, sizeof(from->name), "%s", dst);
    return 0;
}

/* esp_vfs_t is the registration API present on ESP-IDF 5.4 and 5.5. */
static const esp_vfs_t s_ramfs_vfs = {
    .flags   = ESP_VFS_FLAG_CONTEXT_PTR,
    .write_p = ramfs_write,
    .lseek_p = ramfs_lseek,
    .read_p  = ramfs_read,
    .open_p  = ramfs_open,
    .close_p = ramfs_close,
    .fstat_p = ramfs_fstat,
#ifdef CONFIG_VFS_SUPPORT_DIR
    .unlink_p = ramfs_unlink,
    .rename_p = ramfs_rename,
#endif
};

static ramfs_t *ramfs_mount(void)
{
    ramfs_t *fs = calloc(1, sizeof(*fs));
    TEST_ASSERT_NOT_NULL(fs);
    TEST_ASSERT_EQUAL(ESP_OK, esp_vfs_register(RAMFS_BASE, &s_ramfs_vfs, fs));
    return fs;
}

static void ramfs_unmount(ramfs_t *fs)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_vfs_unregister(RAMFS_BASE));
    free(fs);
}

/**
 * @brief  Real FS adapter on an in-memory VFS: errno mapping, short write, rename, tmp fallback
 */
TEST_CASE("esp_config_manager fs adapter on ram vfs", "[esp_config_manager]")
{
    ramfs_t *fs = ramfs_mount();
    const esp_config_storage_fs_t paths = {
        .path_primary = RAMFS_BASE "/pri.bin",
        .path_backup  = RAMFS_BASE "/bak.bin",
    };
    esp_config_storage_t st = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_storage_init_fs(&paths, &st));

    uint8_t buf[64] = {0};
    size_t n = sizeof(buf);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_config_storage_read(st, ESP_CONFIG_SLOT_PRIMARY, buf, &n));

    FILE *raw = fopen(RAMFS_BASE "/pri.bin", "wb");
    TEST_ASSERT_NOT_NULL(raw);
    uint8_t blob[40];
    memset(blob, 0x5A, sizeof(blob));
    TEST_ASSERT_EQUAL(sizeof(blob), fwrite(blob, 1, sizeof(blob), raw));
    TEST_ASSERT_EQUAL(0, fclose(raw));
    uint8_t small[4];
    n = sizeof(small);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_config_storage_read(st, ESP_CONFIG_SLOT_PRIMARY, small, &n));
    TEST_ASSERT_EQUAL(sizeof(blob), n);

    fs->fail_open_errno = EIO;
    n = sizeof(buf);
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_storage_read(st, ESP_CONFIG_SLOT_PRIMARY, buf, &n));

    TEST_ASSERT_EQUAL(ESP_OK, esp_config_storage_erase(st, ESP_CONFIG_SLOT_PRIMARY));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_config_storage_erase(st, ESP_CONFIG_SLOT_PRIMARY));

    esp_config_manager_cfg_t cfg = {
        .storage = st,
        .default_config = &s_test_defaults,
        .default_size = sizeof(s_test_defaults),
        .schema_version = 40,
    };
    esp_config_manager_handle_t h = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_init(&cfg, &h));
    test_pod_t w = s_test_defaults;
    w.u32 = 0xF5000001;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_save(h, &w, sizeof(w)));
    test_pod_t r = {0};
    esp_config_load_info_t info;
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    ramfs_file_t *bak = ramfs_find(fs, "/bak.bin");
    TEST_ASSERT_NOT_NULL(bak);
    uint8_t bak_copy[RAMFS_CAP];
    size_t bak_len = bak->len;
    memcpy(bak_copy, bak->data, bak_len);

    /* Primary open fails with EIO (not ENOENT): load must use backup and not treat the slot as empty */
    fs->fail_open_errno = EIO;
    memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_BACKUP, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    /* A failed flush must not replace the previous file or the backup */
    fs->fail_write = true;
    test_pod_t w2 = s_test_defaults;
    w2.u32 = 0xF5000002;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_manager_save(h, &w2, sizeof(w2)));
    fs->fail_write = false;
    bak = ramfs_find(fs, "/bak.bin");
    TEST_ASSERT_NOT_NULL(bak);
    TEST_ASSERT_EQUAL(bak_len, bak->len);
    TEST_ASSERT_EQUAL_MEMORY(bak_copy, bak->data, bak_len);
    TEST_ASSERT_NOT_NULL(ramfs_find(fs, "/pri.bin"));
    memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL_MEMORY(&w, &r, sizeof(r));

    /* Both renames fail: the new blob stays in pri.bin.tmp and load reads it back */
    fs->fail_rename = true;
    test_pod_t w3 = s_test_defaults;
    w3.u32 = 0xF5000003;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_config_manager_save(h, &w3, sizeof(w3)));
    fs->fail_rename = false;
    TEST_ASSERT_NULL(ramfs_find(fs, "/pri.bin"));
    TEST_ASSERT_NOT_NULL(ramfs_find(fs, "/pri.bin.tmp"));
    bak = ramfs_find(fs, "/bak.bin");
    TEST_ASSERT_EQUAL(bak_len, bak->len);
    TEST_ASSERT_EQUAL_MEMORY(bak_copy, bak->data, bak_len);
    memset(&r, 0, sizeof(r));
    TEST_ASSERT_EQUAL(ESP_OK, esp_config_manager_load(h, &r, &info));
    TEST_ASSERT_EQUAL(ESP_CONFIG_LOAD_SOURCE_PRIMARY, info.source);
    TEST_ASSERT_EQUAL_MEMORY(&w3, &r, sizeof(r));

    esp_config_manager_deinit(h);
    esp_config_storage_deinit(st);
    ramfs_unmount(fs);
}

#else

TEST_CASE("esp_config_manager fs adapter on ram vfs", "[esp_config_manager]")
{
    TEST_FAIL_MESSAGE("RAM VFS test needs CONFIG_VFS_SUPPORT_IO and CONFIG_VFS_SUPPORT_DIR");
}

#endif
