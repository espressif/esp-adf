/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef ESP_PLATFORM
#define ESP_PLATFORM  1
#endif  /* ESP_PLATFORM */

#include "py/obj.h"
#include "py/mpthread.h"
#include "py/runtime.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#ifndef NO_QSTR
#include "esp_board_manager.h"
#endif  /* NO_QSTR */

#include "adf_lang.h"
#include "adf_mp_port.h"
#include "adf_mp_sd.h"

#if CONFIG_ADF_LANG_AGENT && (CONFIG_APP_EXCLUDE_PROJECT_NAME_VAR || CONFIG_APP_EXCLUDE_PROJECT_VER_VAR ||  \
                              CONFIG_XIAOZHI_SYNC_SYSTEM_TIME_FROM_SERVER)
#error "Xiaozhi needs the app descriptor and ntptime must own the RTC. Rebuild with ADF defaults in a clean directory."
#endif  /* CONFIG_ADF_LANG_AGENT && (CONFIG_APP_EXCLUDE_PROJECT_NAME_VAR || CONFIG_APP_EXCLUDE_PROJECT_VER_VAR ||  \ */

#define MP_ADF_MAX_LIVE_OBJS       16
#define MP_ADF_MAX_ORPHAN_HANDLES  32
#define MP_ADF_MAX_OPEN_DEVICES    16
#define MP_ADF_WAIT_SLICE_MS       20U

#define ADF_MP_OBJECT(name)  typedef struct {  \
    mp_obj_base_t               base;          \
    adf_lang_##name##_handle_t  handle;        \
} adf_##name##_obj_t

#if CONFIG_ADF_LANG_PLAYER
ADF_MP_OBJECT(player);
#endif  /* CONFIG_ADF_LANG_PLAYER */

#if CONFIG_ADF_LANG_CAPTURE
typedef struct _adf_recorder_obj_t {
    mp_obj_base_t               base;
    adf_lang_recorder_handle_t  handle;
    uint8_t                     in_flight;
} adf_recorder_obj_t;
#endif  /* CONFIG_ADF_LANG_CAPTURE */

#if CONFIG_ADF_LANG_RTSP
ADF_MP_OBJECT(rtsp);
#endif  /* CONFIG_ADF_LANG_RTSP */

#if CONFIG_ADF_LANG_RTMP
ADF_MP_OBJECT(rtmp);
#endif  /* CONFIG_ADF_LANG_RTMP */

#if CONFIG_ADF_LANG_AGENT
ADF_MP_OBJECT(agent);
#endif  /* CONFIG_ADF_LANG_AGENT */

#if CONFIG_ADF_LANG_SIP
ADF_MP_OBJECT(sip);
#endif  /* CONFIG_ADF_LANG_SIP */

#if CONFIG_ADF_LANG_WIFI
typedef struct _adf_wifi_obj_t {
    mp_obj_base_t           base;
    adf_lang_wifi_handle_t  handle;
    bool                    busy;
} adf_wifi_obj_t;
#endif  /* CONFIG_ADF_LANG_WIFI */

#if CONFIG_ADF_LANG_BUTTON
ADF_MP_OBJECT(button);
#endif  /* CONFIG_ADF_LANG_BUTTON */

#if CONFIG_ADF_LANG_OTA
ADF_MP_OBJECT(ota);
#endif  /* CONFIG_ADF_LANG_OTA */

#undef ADF_MP_OBJECT

typedef esp_err_t (*adf_destroy_fn_t)(void *handle);

/**
 * @brief  Native cleanup retained independently of the VM heap
 */
typedef struct {
    void             *handle;      /*!< Owned until the destructor succeeds */
    adf_destroy_fn_t  destroy_fn;  /*!< Type-specific cleanup */
    bool              ready;       /*!< No active native call needs the handle */
} adf_orphan_handle_t;

/**
 * @brief  Explicit opens retained by the VM until close or soft reset
 */
typedef struct {
    char      name[sizeof(((adf_lang_board_lease_t *)0)->dev_name)];  /*!< Full board device name */
    uint16_t  refs;                                                   /*!< Opens owned by the VM */
} adf_open_dev_entry_t;

/**
 * @brief  Tracked objects are non-owning. Failed teardown retains the native handle for retry.
 */
typedef struct {
    unsigned              active_calls;                        /*!< GIL-released native calls, counted under the GIL */
    adf_orphan_handle_t   orphans[MP_ADF_MAX_ORPHAN_HANDLES];  /*!< Handles awaiting cleanup after a VM reset */
    adf_open_dev_entry_t  devices[MP_ADF_MAX_OPEN_DEVICES];    /*!< Explicit device opens and reference counts */
#if CONFIG_ADF_LANG_PLAYER
    void *players[MP_ADF_MAX_LIVE_OBJS];  /*!< Live player objects */
#endif                                    /* CONFIG_ADF_LANG_PLAYER */
#if CONFIG_ADF_LANG_CAPTURE
    void *recorders[MP_ADF_MAX_LIVE_OBJS];  /*!< Live recorder objects */
#endif                                      /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_RTSP
    void *rtsps[MP_ADF_MAX_LIVE_OBJS];  /*!< Live RTSP objects */
#endif                                  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
    void *rtmps[MP_ADF_MAX_LIVE_OBJS];  /*!< Live RTMP objects */
#endif                                  /* CONFIG_ADF_LANG_RTMP */
#if CONFIG_ADF_LANG_AGENT
    void *agents[MP_ADF_MAX_LIVE_OBJS];  /*!< Live agent objects */
#endif                                   /* CONFIG_ADF_LANG_AGENT */
#if CONFIG_ADF_LANG_SIP
    void *sips[MP_ADF_MAX_LIVE_OBJS];  /*!< Live SIP objects */
#endif                                 /* CONFIG_ADF_LANG_SIP */
#if CONFIG_ADF_LANG_WIFI
    void *wifis[MP_ADF_MAX_LIVE_OBJS];  /*!< Live Wi-Fi objects */
#endif                                  /* CONFIG_ADF_LANG_WIFI */
#if CONFIG_ADF_LANG_BUTTON
    void *buttons[MP_ADF_MAX_LIVE_OBJS];  /*!< Live button objects */
#endif                                    /* CONFIG_ADF_LANG_BUTTON */
#if CONFIG_ADF_LANG_OTA
    void *otas[MP_ADF_MAX_LIVE_OBJS];  /*!< Live OTA objects */
#endif                                 /* CONFIG_ADF_LANG_OTA */
} adf_mp_registry_t;

static void adf_raise(esp_err_t err, const char *what)
{
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s failed: %d"), what, (int)err);
    }
}

static long long adf_get_int_range(mp_obj_t value, long long minimum, long long maximum, const char *name)
{
    if (!mp_obj_is_int(value)) {
        mp_raise_msg_varg(&mp_type_TypeError, MP_ERROR_TEXT("%s must be an integer"), name);
    }
    if (!mp_obj_is_small_int(value) &&
        (mp_obj_is_true(mp_binary_op(MP_BINARY_OP_LESS, value, mp_obj_new_int_from_ll(minimum))) ||
         mp_obj_is_true(mp_binary_op(MP_BINARY_OP_MORE, value, mp_obj_new_int_from_ll(maximum))))) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s out of range"), name);
    }
    long long number = mp_obj_get_ll(value);
    if (number < minimum || number > maximum) {
        if (minimum >= INT_MIN && maximum <= INT_MAX) {
            mp_raise_msg_varg(&mp_type_ValueError,
                              MP_ERROR_TEXT("%s must be between %d and %d"),
                              name, (int)minimum, (int)maximum);
        }
        mp_raise_msg_varg(&mp_type_ValueError,
                          MP_ERROR_TEXT("%s out of range"),
                          name);
    }
    return number;
}

static float adf_get_float_range(mp_obj_t value, float minimum, float maximum, const char *name)
{
    if (!mp_obj_is_float(value) && !mp_obj_is_int(value)) {
        mp_raise_msg_varg(&mp_type_TypeError, MP_ERROR_TEXT("%s must be a number"), name);
    }
    float number = mp_obj_get_float(value);
    if (!(number >= minimum && number <= maximum)) {
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s out of range"), name);
    }
    return number;
}

static uint8_t adf_get_u8_range(mp_obj_t value, uint8_t minimum, uint8_t maximum, const char *name)
{
    return (uint8_t)adf_get_int_range(value, minimum, maximum, name);
}

static uint16_t adf_get_u16_range(mp_obj_t value, uint16_t minimum, uint16_t maximum, const char *name)
{
    return (uint16_t)adf_get_int_range(value, minimum, maximum, name);
}

static uint32_t adf_get_u32_range(mp_obj_t value, uint32_t minimum, uint32_t maximum, const char *name)
{
    return (uint32_t)adf_get_int_range(value, minimum, maximum, name);
}

static int adf_get_enum_range(mp_obj_t value, int minimum, int maximum, const char *name)
{
    return (int)adf_get_int_range(value, minimum, maximum, name);
}

static size_t utf8_valid_len(const char *s)
{
    if (s == NULL) {
        return 0;
    }
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (p[i] != '\0') {
        unsigned char b0 = p[i];
        if (b0 <= 0x7FU) {
            i++;
        } else if (b0 >= 0xC2U && b0 <= 0xDFU) {
            if ((p[i + 1] & 0xC0U) != 0x80U) {
                break;
            }
            i += 2;
        } else if (b0 >= 0xE0U && b0 <= 0xEFU) {
            unsigned char b1 = p[i + 1];
            if ((b1 & 0xC0U) != 0x80U || (b0 == 0xE0U && b1 < 0xA0U) || (b0 == 0xEDU && b1 >= 0xA0U) ||
                (p[i + 2] & 0xC0U) != 0x80U) {
                break;
            }
            i += 3;
        } else if (b0 >= 0xF0U && b0 <= 0xF4U) {
            unsigned char b1 = p[i + 1];
            if ((b1 & 0xC0U) != 0x80U || (b0 == 0xF0U && b1 < 0x90U) || (b0 == 0xF4U && b1 >= 0x90U) ||
                (p[i + 2] & 0xC0U) != 0x80U || (p[i + 3] & 0xC0U) != 0x80U) {
                break;
            }
            i += 4;
        } else {
            break;
        }
    }
    return i;
}

static adf_mp_registry_t *registry(void)
{
    static adf_mp_registry_t objects;
    return &objects;
}

static bool track_ptr_add(void **table, void *self)
{
    for (int i = 0; i < MP_ADF_MAX_LIVE_OBJS; i++) {
        if (table[i] == self) {
            return true;
        }
    }
    for (int i = 0; i < MP_ADF_MAX_LIVE_OBJS; i++) {
        if (table[i] == NULL) {
            table[i] = self;
            return true;
        }
    }
    return false;
}

static void track_ptr_remove(void **table, void *self)
{
    for (int i = 0; i < MP_ADF_MAX_LIVE_OBJS; i++) {
        if (table[i] == self) {
            table[i] = NULL;
        }
    }
}

static void orphan_handle_add(void *handle, adf_destroy_fn_t destroy_fn, bool ready)
{
    adf_orphan_handle_t *orphans = registry()->orphans;
    if (handle == NULL || destroy_fn == NULL) {
        return;
    }
    for (int i = 0; i < MP_ADF_MAX_ORPHAN_HANDLES; i++) {
        if (orphans[i].handle == handle) {
            orphans[i].ready |= ready;
            return;
        }
    }
    for (int i = 0; i < MP_ADF_MAX_ORPHAN_HANDLES; i++) {
        if (orphans[i].handle == NULL) {
            orphans[i].handle = handle;
            orphans[i].destroy_fn = destroy_fn;
            orphans[i].ready = ready;
            return;
        }
    }
}

static void orphan_handle_mark_ready(void *handle)
{
    adf_orphan_handle_t *orphans = registry()->orphans;
    for (int i = 0; i < MP_ADF_MAX_ORPHAN_HANDLES; i++) {
        if (orphans[i].handle == handle) {
            orphans[i].ready = true;
            return;
        }
    }
}

static void orphan_handles_reap(void)
{
    adf_orphan_handle_t *orphans = registry()->orphans;
    for (int i = 0; i < MP_ADF_MAX_ORPHAN_HANDLES; i++) {
        adf_orphan_handle_t *entry = &orphans[i];
        if (entry->handle != NULL && entry->destroy_fn != NULL && entry->ready &&
            entry->destroy_fn(entry->handle) == ESP_OK) {
            *entry = (adf_orphan_handle_t) {0};
        }
    }
}

/* Use an empty slot only after checking the entire table for an existing owner. */
static adf_open_dev_entry_t *find_open_device(const char *name, bool allocate)
{
    adf_open_dev_entry_t *devices = registry()->devices;
    adf_open_dev_entry_t *empty = NULL;
    if (!name || !name[0] || strlen(name) >= sizeof(devices[0].name)) {
        return NULL;
    }
    for (int i = 0; i < MP_ADF_MAX_OPEN_DEVICES; i++) {
        if (devices[i].refs && strcmp(devices[i].name, name) == 0) {
            return &devices[i];
        }
        if (!devices[i].refs && !empty) {
            empty = &devices[i];
        }
    }
    return allocate ? empty : NULL;
}

static bool open_device_track_add(const char *name)
{
    adf_open_dev_entry_t *entry = find_open_device(name, true);
    if (!entry) {
        return false;
    }
    if (!entry->refs) {
        memcpy(entry->name, name, strlen(name) + 1);
    }
    entry->refs++;
    return true;
}

static esp_err_t open_device_track_close(adf_open_dev_entry_t *entry)
{
    if (!entry) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = adf_lang_board_close(entry->name);
    if (ret == ESP_OK && --entry->refs == 0) {
        entry->name[0] = '\0';
    }
    return ret;
}

/* Optional positional arguments keep the native config default when omitted. */
#define ADF_MP_OPT_INT(index, config, field, low, high)  do {                    \
    if (n_args > (index)) {                                                      \
        (config).field = adf_get_int_range(args[index], (low), (high), #field);  \
    }                                                                            \
} while (0)

#define ADF_MP_OPT_BOOL(index, config, field)  do {    \
    if (n_args > (index)) {                            \
        (config).field = mp_obj_is_true(args[index]);  \
    }                                                  \
} while (0)

/* These adapters preserve the native handle types without casting function pointers. */
#define ADF_MP_DESTROY(service)                       \
    static esp_err_t destroy_##service(void *handle)  \
    {                                                 \
        return adf_lang_##service##_destroy(handle);  \
    }

#define ADF_MP_NEW(name)                                                                          \
    static mp_obj_t adf_##name##_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,  \
                                          const mp_obj_t *args)                                   \
    {                                                                                             \
        mp_arg_check_num(n_args, n_kw, 0, 0, false);                                              \
        (void)args;                                                                               \
        adf_##name##_obj_t *self = mp_obj_malloc_with_finaliser(adf_##name##_obj_t, type);        \
        self->handle = NULL;                                                                      \
        return MP_OBJ_FROM_PTR(self);                                                             \
    }

/* A failed create never publishes its handle, even if the rollback itself must be retried. */
#define ADF_MP_TRACK(self, table, destroy, label)  do {  \
    if (!track_ptr_add(registry()->table, self)) {       \
        void *handle = (self)->handle;                   \
        (self)->handle = NULL;                           \
        destroy_or_retain(handle, destroy);              \
        adf_raise(ESP_ERR_NO_MEM, label " tracking");    \
    }                                                    \
} while (0)

/* Explicit close keeps the object live on error. A finalizer must always untrack it. */
#define ADF_MP_CLOSE(name, label)                                                \
    static mp_obj_t adf_##name##_end(mp_obj_t self_in)                           \
    {                                                                            \
        adf_##name##_obj_t *self = MP_OBJ_TO_PTR(self_in);                       \
        if (self->handle != NULL) {                                              \
            adf_raise(adf_lang_##name##_destroy(self->handle), label " close");  \
            self->handle = NULL;                                                 \
        }                                                                        \
        track_ptr_remove(registry()->name##s, self);                             \
        return mp_const_none;                                                    \
    }                                                                            \
    static MP_DEFINE_CONST_FUN_OBJ_1(adf_##name##_end_obj, adf_##name##_end)

#define ADF_MP_FINALIZER(name)                                \
    static mp_obj_t adf_##name##_del(mp_obj_t self_in)        \
    {                                                         \
        adf_##name##_obj_t *self = MP_OBJ_TO_PTR(self_in);    \
        orphan_handles_reap();                                \
        track_ptr_remove(registry()->name##s, self);          \
        if (self->handle != NULL) {                           \
            destroy_or_retain(self->handle, destroy_##name);  \
            self->handle = NULL;                              \
        }                                                     \
        return mp_const_none;                                 \
    }                                                         \
    static MP_DEFINE_CONST_FUN_OBJ_1(adf_##name##_del_obj, adf_##name##_del)

/* Keep the method tables explicit so QSTR discovery and feature guards remain local to each type. */
#define ADF_MP_TYPE(name, qstr)                                                             \
    static MP_DEFINE_CONST_DICT(adf_##name##_locals_dict, adf_##name##_locals_dict_table);  \
    static MP_DEFINE_CONST_OBJ_TYPE(adf_##name##_type, qstr, MP_TYPE_FLAG_NONE,             \
                                    make_new,                                               \
                                    adf_##name##_make_new,                                  \
                                    locals_dict,                                            \
                                    &adf_##name##_locals_dict)

#define ADF_MP_UINT_METHOD(name, method, value)               \
    static mp_obj_t adf_##name##_##method(mp_obj_t self_in)   \
    {                                                         \
        adf_##name##_obj_t *self = MP_OBJ_TO_PTR(self_in);    \
        return mp_obj_new_int_from_uint((uintptr_t)(value));  \
    }                                                         \
    static MP_DEFINE_CONST_FUN_OBJ_1(adf_##name##_##method##_obj, adf_##name##_##method)

#define ADF_MP_ACTION(name, method, call, label)             \
    static mp_obj_t adf_##name##_##method(mp_obj_t self_in)  \
    {                                                        \
        adf_##name##_obj_t *self = MP_OBJ_TO_PTR(self_in);   \
        adf_raise(call(self->handle), label);                \
        return mp_const_none;                                \
    }                                                        \
    static MP_DEFINE_CONST_FUN_OBJ_1(adf_##name##_##method##_obj, adf_##name##_##method)

#define ADF_MP_STRING_ACTION(name, method, call, label)                      \
    static mp_obj_t adf_##name##_##method(mp_obj_t self_in, mp_obj_t value)  \
    {                                                                        \
        adf_##name##_obj_t *self = MP_OBJ_TO_PTR(self_in);                   \
        adf_raise(call(self->handle, mp_obj_str_get_str(value)), label);     \
        return mp_const_none;                                                \
    }                                                                        \
    static MP_DEFINE_CONST_FUN_OBJ_2(adf_##name##_##method##_obj, adf_##name##_##method)

static void destroy_or_retain(void *handle, adf_destroy_fn_t destroy)
{
    if (destroy(handle) != ESP_OK) {
        orphan_handle_add(handle, destroy, true);
    }
}

/* ── Player object ─────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_PLAYER
ADF_MP_DESTROY(player)
ADF_MP_NEW(player)

static mp_obj_t adf_player_begin(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (adf_lang_player_node(self->handle) != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "begin");
    }
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    ADF_MP_OPT_INT(1, cfg, stream_num, 1, ADF_LANG_PLAYER_MAX_STREAMS);
    ADF_MP_OPT_INT(2, cfg, volume, 0, 100);
    ADF_MP_OPT_BOOL(3, cfg, open_sdcard);
    ADF_MP_OPT_BOOL(4, cfg, video);
    ADF_MP_OPT_INT(6, cfg, out_sample_rate, 0, UINT32_MAX);
    bool start_now = (n_args >= 6) ? mp_obj_is_true(args[5]) : true;
    adf_raise(adf_lang_player_open(&cfg, &self->handle),
              cfg.open_sdcard ? "player create (check SD mount, power and busy devices)"
                              : "player create");
    if (start_now) {
        esp_err_t ret = adf_lang_player_start(self->handle);
        if (ret != ESP_OK) {
            adf_lang_player_handle_t h = self->handle;
            self->handle = NULL;
            track_ptr_remove(registry()->players, self);
            destroy_or_retain(h, destroy_player);
            adf_raise(ret, "player start");
        }
    }
    ADF_MP_TRACK(self, players, destroy_player, "player");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_begin_obj, 1, 7, adf_player_begin);
ADF_MP_ACTION(player, start_svc, adf_lang_player_start, "player start");

static mp_obj_t adf_player_set_mix(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = adf_get_u16_range(args[1], 0, ADF_LANG_PLAYER_MAX_STREAMS - 1, "stream");
    adf_lang_player_mix_t mix = ADF_LANG_PLAYER_MIX_DEFAULT();
    ADF_MP_OPT_INT(2, mix, priority, ADF_LANG_PLAYER_PRIO_BACKGROUND, ADF_LANG_PLAYER_PRIO_URGENT);
    ADF_MP_OPT_BOOL(3, mix, exclusive);
    ADF_MP_OPT_BOOL(4, mix, drop_on_preempt);
    ADF_MP_OPT_INT(5, mix, gain, 1, 100);
    ADF_MP_OPT_INT(6, mix, duck_gain, 0, 100);
    ADF_MP_OPT_INT(7, mix, transition_ms, 0, UINT16_MAX);
    adf_raise(adf_lang_player_set_mix(self->handle, stream, &mix), "set_mix");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_mix_obj, 2, 8, adf_player_set_mix);

static uint16_t player_stream(size_t n_args, const mp_obj_t *args, size_t index)
{
    return n_args > index ? adf_get_u16_range(args[index], 0, ADF_LANG_PLAYER_MAX_STREAMS - 1, "stream") : 0U;
}

static mp_obj_t adf_player_play(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle == NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "play");
    }
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_play_url(self->handle, stream, mp_obj_str_get_str(args[1])), "play");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_play_obj, 2, 3, adf_player_play);

static mp_obj_t adf_player_play_async(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle == NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "play_async");
    }
    uint16_t stream = player_stream(n_args, args, 2);
    adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
    adf_raise(adf_lang_player_play_url_op(self->handle, stream, mp_obj_str_get_str(args[1]), &op), "play_async");
    return mp_obj_new_int_from_ull(op);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_play_async_obj, 2, 3, adf_player_play_async);

/* Player commands taking just an optional stream number. */
#define ADF_MP_STREAM_ACTION(method, call)                                       \
    static mp_obj_t adf_player_##method(size_t n_args, const mp_obj_t *args)     \
    {                                                                            \
        adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);                         \
        adf_raise(call(self->handle, player_stream(n_args, args, 1)), #method);  \
        return mp_const_none;                                                    \
    }                                                                            \
    static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_##method##_obj, 1, 2, adf_player_##method)

ADF_MP_STREAM_ACTION(pause, adf_lang_player_pause);
ADF_MP_STREAM_ACTION(resume, adf_lang_player_resume);
ADF_MP_STREAM_ACTION(stop, adf_lang_player_stop_stream);

static mp_obj_t adf_player_seek(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint32_t ms = adf_get_u32_range(args[1], 0, UINT32_MAX, "position_ms");
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_seek(self->handle, stream, ms), "seek");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_seek_obj, 2, 3, adf_player_seek);

static mp_obj_t adf_player_set_speed(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    float speed = (float)adf_get_u32_range(args[1], 1, UINT32_MAX, "speed_percent") / 100.0f;
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_set_speed(self->handle, stream, speed), "set_speed");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_speed_obj, 2, 3, adf_player_set_speed);

static mp_obj_t adf_player_position_ms(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    uint32_t ms = ADF_LANG_UNKNOWN_U32;
    adf_raise(adf_lang_player_get_position(self->handle, stream, &ms), "position_ms");
    return (ms == ADF_LANG_UNKNOWN_U32) ? mp_const_none : mp_obj_new_int_from_uint(ms);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_position_ms_obj, 1, 2, adf_player_position_ms);

static mp_obj_t adf_player_duration_ms(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    uint32_t ms = ADF_LANG_UNKNOWN_U32;
    adf_raise(adf_lang_player_get_duration(self->handle, stream, &ms), "duration_ms");
    return (ms == ADF_LANG_UNKNOWN_U32) ? mp_const_none : mp_obj_new_int_from_uint(ms);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_duration_ms_obj, 1, 2, adf_player_duration_ms);

static mp_obj_t adf_player_state(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    adf_lang_player_state_t st = ADF_LANG_PLAYER_STATE_ERROR;
    adf_raise(adf_lang_player_get_state(self->handle, stream, &st), "state");
    return mp_obj_new_int(st);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_state_obj, 1, 2, adf_player_state);

static mp_obj_t adf_player_info(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    adf_lang_player_info_t inf = {0};
    adf_raise(adf_lang_player_get_info(self->handle, stream, &inf), "info");
    mp_obj_t items[14] = {
        mp_obj_new_int(inf.state),
        mp_obj_new_int(inf.input_type),
        mp_obj_new_bool(inf.seekable),
        mp_obj_new_bool(inf.preempted),
        inf.position_ms == ADF_LANG_UNKNOWN_U32 ? mp_const_none : mp_obj_new_int_from_uint(inf.position_ms),
        inf.duration_ms == ADF_LANG_UNKNOWN_U32 ? mp_const_none : mp_obj_new_int_from_uint(inf.duration_ms),
        mp_obj_new_int_from_uint(inf.sample_rate),
        mp_obj_new_int(inf.channels),
        mp_obj_new_int(inf.bits),
        mp_obj_new_int(inf.video_width),
        mp_obj_new_int(inf.video_height),
        mp_obj_new_int(inf.video_fps),
        mp_obj_new_int(inf.audio_tracks),
        mp_obj_new_int(inf.video_tracks),
    };
    return mp_obj_new_tuple(14, items);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_info_obj, 1, 2, adf_player_info);

static mp_obj_t adf_player_enable_track(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    adf_lang_player_track_t type = (adf_lang_player_track_t)adf_get_enum_range(
        args[1], ADF_LANG_PLAYER_TRACK_AUDIO, ADF_LANG_PLAYER_TRACK_VIDEO, "track_type");
    uint16_t idx = adf_get_u16_range(args[2], 0, UINT16_MAX, "track_index");
    bool enable = (n_args >= 4) ? mp_obj_is_true(args[3]) : true;
    uint16_t stream = player_stream(n_args, args, 4);
    adf_raise(adf_lang_player_enable_track(self->handle, stream, type, idx, enable), "enable_track");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_enable_track_obj, 3, 5, adf_player_enable_track);

static mp_obj_t adf_player_enable_id3(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    bool enable = (n_args >= 2) ? mp_obj_is_true(args[1]) : true;
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_enable_id3(self->handle, stream, enable), "enable_id3");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_enable_id3_obj, 1, 3, adf_player_enable_id3);

static mp_obj_t adf_player_id3(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    adf_lang_player_id3_t id3 = {0};
    adf_raise(adf_lang_player_get_id3(self->handle, stream, &id3), "id3");
    mp_obj_t tup[3] = {
        mp_obj_new_str(id3.title, utf8_valid_len(id3.title)),
        mp_obj_new_str(id3.artist, utf8_valid_len(id3.artist)),
        mp_obj_new_str(id3.album, utf8_valid_len(id3.album)),
    };
    return mp_obj_new_tuple(3, tup);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_id3_obj, 1, 2, adf_player_id3);

static mp_obj_t adf_player_set_sync_mode(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    adf_lang_player_sync_t mode = (adf_lang_player_sync_t)adf_get_enum_range(
        args[1], ADF_LANG_PLAYER_SYNC_SYSTEM, ADF_LANG_PLAYER_SYNC_NONE, "sync_mode");
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_set_sync_mode(self->handle, stream, mode), "set_sync_mode");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_sync_mode_obj, 2, 3, adf_player_set_sync_mode);

#if CONFIG_ADF_LANG_PLAYER_VIDEO
static mp_obj_t adf_player_write_video_frame(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    adf_lang_player_vcodec_t codec = (adf_lang_player_vcodec_t)adf_get_enum_range(
        args[1], ADF_LANG_PLAYER_VCODEC_H264, ADF_LANG_PLAYER_VCODEC_MJPEG, "video_codec");
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(args[2], &bufinfo, MP_BUFFER_READ);
    uint32_t pts = adf_get_u32_range(args[3], 0, UINT32_MAX, "pts_ms");
    uint16_t w = adf_get_u16_range(args[4], 1, UINT16_MAX, "width");
    uint16_t h = adf_get_u16_range(args[5], 1, UINT16_MAX, "height");
    uint8_t fps = (n_args >= 7) ? adf_get_u8_range(args[6], 1, UINT8_MAX, "fps") : 25U;
    uint16_t stream = player_stream(n_args, args, 7);
    adf_raise(adf_lang_player_write_video_frame(self->handle, stream, codec, bufinfo.buf, bufinfo.len, pts, w, h, fps),
              "write_video_frame");
    return mp_obj_new_int_from_uint(bufinfo.len);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_write_video_frame_obj, 6, 8, adf_player_write_video_frame);
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */

static mp_obj_t adf_player_set_volume(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint8_t vol = adf_get_u8_range(args[1], 0, 100, "volume");
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_set_volume(self->handle, stream, vol), "set_volume");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_volume_obj, 2, 3, adf_player_set_volume);

static mp_obj_t adf_player_volume(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    uint8_t vol = 0;
    adf_raise(adf_lang_player_get_volume(self->handle, stream, &vol), "volume");
    return mp_obj_new_int(vol);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_volume_obj, 1, 2, adf_player_volume);

static mp_obj_t adf_player_set_mute(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_set_mute(self->handle, stream, mp_obj_is_true(args[1])), "set_mute");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_mute_obj, 2, 3, adf_player_set_mute);

static mp_obj_t adf_player_is_muted(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = player_stream(n_args, args, 1);
    bool muted = false;
    adf_raise(adf_lang_player_get_mute(self->handle, stream, &muted), "is_muted");
    return mp_obj_new_bool(muted);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_is_muted_obj, 1, 2, adf_player_is_muted);

static mp_obj_t adf_player_write_pcm(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(args[1], &bufinfo, MP_BUFFER_READ);
    uint32_t rate = (n_args >= 3) ? adf_get_u32_range(args[2], 1, UINT32_MAX, "sample_rate") : 16000U;
    uint8_t ch = (n_args >= 4) ? adf_get_u8_range(args[3], 1, UINT8_MAX, "channels") : 1U;
    uint8_t bits = (n_args >= 5) ? adf_get_u8_range(args[4], 1, UINT8_MAX, "bits") : 16U;
    uint16_t stream = player_stream(n_args, args, 5);
    adf_raise(adf_lang_player_write_pcm(self->handle, stream, bufinfo.buf, bufinfo.len, rate, ch, bits), "write_pcm");
    return mp_obj_new_int_from_uint(bufinfo.len);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_write_pcm_obj, 2, 6, adf_player_write_pcm);

static mp_obj_t adf_player_write_frame(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    adf_lang_player_codec_t codec = (adf_lang_player_codec_t)adf_get_enum_range(
        args[1], ADF_LANG_PLAYER_CODEC_PCM, ADF_LANG_PLAYER_CODEC_G711U, "codec");
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(args[2], &bufinfo, MP_BUFFER_READ);
    uint32_t pts = (n_args >= 4) ? adf_get_u32_range(args[3], 0, UINT32_MAX, "pts_ms") : 0U;
    uint32_t rate = (n_args >= 5) ? adf_get_u32_range(args[4], 0, UINT32_MAX, "sample_rate") : 0U;
    uint8_t ch = (n_args >= 6) ? adf_get_u8_range(args[5], 0, UINT8_MAX, "channels") : 0U;
    uint8_t bits = (n_args >= 7) ? adf_get_u8_range(args[6], 0, UINT8_MAX, "bits") : 0U;
    uint16_t stream = player_stream(n_args, args, 7);
    adf_raise(adf_lang_player_write_frame(self->handle, stream, codec, bufinfo.buf, bufinfo.len, pts, rate, ch, bits),
              "write_frame");
    return mp_obj_new_int_from_uint(bufinfo.len);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_write_frame_obj, 3, 8, adf_player_write_frame);

#if CONFIG_ADF_LANG_PLAYLIST
static adf_lang_playlist_handle_t player_playlist(mp_obj_t obj, mp_obj_t stream_obj)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(obj);
    uint16_t stream = adf_get_u16_range(stream_obj, 0, ADF_LANG_PLAYER_MAX_STREAMS - 1, "stream");
    adf_lang_playlist_handle_t list = NULL;
    adf_raise(adf_lang_player_playlist(&self->handle, stream, &list), "prepare playlist");
    ADF_MP_TRACK(self, players, destroy_player, "player");
    return list;
}

static mp_obj_t adf_player_scan_folder(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    const char *dir = mp_obj_str_get_str(args[1]);
    const char *ext = args[2] != mp_const_none ? mp_obj_str_get_str(args[2]) : NULL;
    uint8_t depth = adf_get_u8_range(args[3], 0, UINT8_MAX, "depth");
    adf_raise(adf_lang_playlist_scan(player_playlist(args[0], args[4]), dir, ext, depth), "scan folder");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_scan_folder_obj, 5, 5, adf_player_scan_folder);

static mp_obj_t adf_player_add_track(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    const char *url = mp_obj_str_get_str(args[1]);
    const char *name = args[2] != mp_const_none ? mp_obj_str_get_str(args[2]) : NULL;
    adf_raise(adf_lang_playlist_add(player_playlist(args[0], args[3]), url, name), "add track");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_add_track_obj, 4, 4, adf_player_add_track);

static mp_obj_t adf_player_clear_playlist(mp_obj_t self, mp_obj_t stream)
{
    adf_raise(adf_lang_playlist_clear(player_playlist(self, stream)), "clear playlist");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_player_clear_playlist_obj, adf_player_clear_playlist);

static mp_obj_t adf_player_load_playlist(mp_obj_t self, mp_obj_t path, mp_obj_t stream)
{
    adf_raise(adf_lang_playlist_load(player_playlist(self, stream), mp_obj_str_get_str(path)), "load playlist");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_player_load_playlist_obj, adf_player_load_playlist);

static mp_obj_t adf_player_save_playlist(mp_obj_t self, mp_obj_t path, mp_obj_t stream)
{
    adf_raise(adf_lang_playlist_save(player_playlist(self, stream), mp_obj_str_get_str(path)), "save playlist");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_player_save_playlist_obj, adf_player_save_playlist);

static mp_obj_t adf_player_playlist_size(mp_obj_t self, mp_obj_t stream)
{
    int count = 0;
    adf_raise(adf_lang_playlist_get_count(player_playlist(self, stream), &count), "playlist size");
    return mp_obj_new_int(count);
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_player_playlist_size_obj, adf_player_playlist_size);

static mp_obj_t adf_player_track(mp_obj_t self, mp_obj_t idx, mp_obj_t stream)
{
    char url[ADF_LANG_PLAYLIST_URL_MAX] = {0};
    char name[ADF_LANG_PLAYLIST_MEDIA_NAME_MAX] = {0};
    int index = (int)adf_get_int_range(idx, 0, INT_MAX, "index");
    adf_raise(adf_lang_playlist_get_item(player_playlist(self, stream), index, url, sizeof(url), name, sizeof(name)),
              "playlist item");
    mp_obj_t item[] = {mp_obj_new_str(url, strlen(url)), mp_obj_new_str(name, strlen(name))};
    return mp_obj_new_tuple(2, item);
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_player_track_obj, adf_player_track);

static mp_obj_t adf_player_set_repeat(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    adf_lang_player_repeat_t mode = (adf_lang_player_repeat_t)adf_get_enum_range(
        args[1], ADF_LANG_PLAYER_REPEAT_NONE, ADF_LANG_PLAYER_REPEAT_SHUFFLE, "repeat_mode");
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_set_repeat(self->handle, stream, mode), "set_repeat");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_repeat_obj, 2, 3, adf_player_set_repeat);

static mp_obj_t adf_player_play_index(size_t n_args, const mp_obj_t *args)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    int idx = (int)adf_get_int_range(args[1], 0, INT_MAX, "index");
    uint16_t stream = player_stream(n_args, args, 2);
    adf_raise(adf_lang_player_play_index(self->handle, stream, idx), "play_index");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_play_index_obj, 2, 3, adf_player_play_index);

ADF_MP_STREAM_ACTION(next, adf_lang_player_next);
ADF_MP_STREAM_ACTION(prev, adf_lang_player_prev);
#endif  /* CONFIG_ADF_LANG_PLAYLIST */

ADF_MP_CLOSE(player, "player");
ADF_MP_FINALIZER(player);
ADF_MP_UINT_METHOD(player, handle_id, adf_lang_player_node(self->handle) ? self->handle : NULL);
ADF_MP_UINT_METHOD(player, generation, self->handle ? adf_lang_player_get_instance_gen(self->handle) : 0U);
ADF_MP_UINT_METHOD(player, node_ptr, adf_lang_player_node(self->handle));
ADF_MP_ACTION(player, stop_all, adf_lang_player_stop, "stop_all");

static mp_obj_t adf_player_set_output_volume(mp_obj_t self_in, mp_obj_t volume)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint8_t v = adf_get_u8_range(volume, 0, 100, "volume");
    adf_raise(adf_lang_player_set_output_volume(self->handle, v), "set_output_volume");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_player_set_output_volume_obj, adf_player_set_output_volume);

static mp_obj_t adf_player_output_volume(mp_obj_t self_in)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint8_t volume;
    adf_raise(adf_lang_player_get_output_volume(self->handle, &volume), "output_volume");
    return MP_OBJ_NEW_SMALL_INT(volume);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_player_output_volume_obj, adf_player_output_volume);

static mp_obj_t adf_player_set_buffer_config(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    adf_player_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = adf_get_u16_range(args[1], 0, ADF_LANG_PLAYER_MAX_STREAMS - 1, "stream");
    adf_lang_player_buf_cfg_t cfg = {
        .extractor_pool_size = adf_get_u32_range(args[2], 0, UINT32_MAX, "extractor_pool_size"),
        .http_read_buf_size = adf_get_u32_range(args[3], 0, UINT32_MAX, "http_read_buf_size"),
        .prebuffer_resume_ms = adf_get_u32_range(args[4], 0, UINT32_MAX, "prebuffer_resume_ms"),
        .rebuffer_enter_ms = adf_get_u32_range(args[5], 0, UINT32_MAX, "rebuffer_enter_ms"),
        .rebuffer_resume_ms = adf_get_u32_range(args[6], 0, UINT32_MAX, "rebuffer_resume_ms"),
        .rebuffer_grace_ms = adf_get_u32_range(args[7], 0, UINT32_MAX, "rebuffer_grace_ms"),
        .disable_network_buffering = mp_obj_is_true(args[8]),
    };
    adf_raise(adf_lang_player_set_buffer_config(self->handle, stream, &cfg), "buffer config");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_player_set_buffer_config_obj, 9, 9, adf_player_set_buffer_config);

#if CONFIG_ADF_LANG_BT_AUDIO
static mp_obj_t adf_player_bluetooth(mp_obj_t self_in, mp_obj_t name)
{
    adf_player_obj_t *self = MP_OBJ_TO_PTR(self_in);
    const char *dev_name = name == mp_const_none ? NULL : mp_obj_str_get_str(name);
    adf_raise(adf_lang_player_bluetooth(self->handle, dev_name), "bluetooth");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_player_bluetooth_obj, adf_player_bluetooth);
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */

static const mp_rom_map_elem_t adf_player_locals_dict_table[] = {
#if CONFIG_ADF_LANG_BT_AUDIO
    {MP_ROM_QSTR(MP_QSTR_bluetooth), MP_ROM_PTR(&adf_player_bluetooth_obj)},
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */
    {MP_ROM_QSTR(MP_QSTR_stop_all), MP_ROM_PTR(&adf_player_stop_all_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_output_volume), MP_ROM_PTR(&adf_player_set_output_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_output_volume), MP_ROM_PTR(&adf_player_output_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_buffer_config), MP_ROM_PTR(&adf_player_set_buffer_config_obj)},
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_player_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_player_start_svc_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_mix), MP_ROM_PTR(&adf_player_set_mix_obj)},
    {MP_ROM_QSTR(MP_QSTR_play), MP_ROM_PTR(&adf_player_play_obj)},
    {MP_ROM_QSTR(MP_QSTR_play_async), MP_ROM_PTR(&adf_player_play_async_obj)},
    {MP_ROM_QSTR(MP_QSTR_pause), MP_ROM_PTR(&adf_player_pause_obj)},
    {MP_ROM_QSTR(MP_QSTR_resume), MP_ROM_PTR(&adf_player_resume_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_player_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_seek), MP_ROM_PTR(&adf_player_seek_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_speed), MP_ROM_PTR(&adf_player_set_speed_obj)},
    {MP_ROM_QSTR(MP_QSTR_position_ms), MP_ROM_PTR(&adf_player_position_ms_obj)},
    {MP_ROM_QSTR(MP_QSTR_duration_ms), MP_ROM_PTR(&adf_player_duration_ms_obj)},
    {MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&adf_player_state_obj)},
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&adf_player_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_enable_track), MP_ROM_PTR(&adf_player_enable_track_obj)},
    {MP_ROM_QSTR(MP_QSTR_enable_id3), MP_ROM_PTR(&adf_player_enable_id3_obj)},
    {MP_ROM_QSTR(MP_QSTR_id3), MP_ROM_PTR(&adf_player_id3_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_sync_mode), MP_ROM_PTR(&adf_player_set_sync_mode_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_volume), MP_ROM_PTR(&adf_player_set_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_volume), MP_ROM_PTR(&adf_player_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_mute), MP_ROM_PTR(&adf_player_set_mute_obj)},
    {MP_ROM_QSTR(MP_QSTR_is_muted), MP_ROM_PTR(&adf_player_is_muted_obj)},
    {MP_ROM_QSTR(MP_QSTR_write_pcm), MP_ROM_PTR(&adf_player_write_pcm_obj)},
    {MP_ROM_QSTR(MP_QSTR_write_frame), MP_ROM_PTR(&adf_player_write_frame_obj)},
#if CONFIG_ADF_LANG_PLAYER_VIDEO
    {MP_ROM_QSTR(MP_QSTR_write_video_frame), MP_ROM_PTR(&adf_player_write_video_frame_obj)},
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
#if CONFIG_ADF_LANG_PLAYLIST
    {MP_ROM_QSTR(MP_QSTR_scan_folder), MP_ROM_PTR(&adf_player_scan_folder_obj)},
    {MP_ROM_QSTR(MP_QSTR_add_track), MP_ROM_PTR(&adf_player_add_track_obj)},
    {MP_ROM_QSTR(MP_QSTR_clear_playlist), MP_ROM_PTR(&adf_player_clear_playlist_obj)},
    {MP_ROM_QSTR(MP_QSTR_load_playlist), MP_ROM_PTR(&adf_player_load_playlist_obj)},
    {MP_ROM_QSTR(MP_QSTR_save_playlist), MP_ROM_PTR(&adf_player_save_playlist_obj)},
    {MP_ROM_QSTR(MP_QSTR_playlist_size), MP_ROM_PTR(&adf_player_playlist_size_obj)},
    {MP_ROM_QSTR(MP_QSTR_track), MP_ROM_PTR(&adf_player_track_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_repeat), MP_ROM_PTR(&adf_player_set_repeat_obj)},
    {MP_ROM_QSTR(MP_QSTR_play_index), MP_ROM_PTR(&adf_player_play_index_obj)},
    {MP_ROM_QSTR(MP_QSTR_next), MP_ROM_PTR(&adf_player_next_obj)},
    {MP_ROM_QSTR(MP_QSTR_prev), MP_ROM_PTR(&adf_player_prev_obj)},
#endif  /* CONFIG_ADF_LANG_PLAYLIST */
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_player_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_player_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_player_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_player_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_player_generation_obj)},
    {MP_ROM_QSTR(MP_QSTR__node_ptr), MP_ROM_PTR(&adf_player_node_ptr_obj)},
};
ADF_MP_TYPE(player, MP_QSTR_Player);
#endif  /* CONFIG_ADF_LANG_PLAYER */

/* ── Recorder / Capture / Voice object ─────────────────────────── */

#if CONFIG_ADF_LANG_CAPTURE
ADF_MP_DESTROY(capture)
static esp_err_t destroy_capture_abandoned(void *handle)
{
    return adf_lang_capture_destroy_abandoned(handle);
}

static mp_obj_t adf_recorder_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 0, 0, false);
    (void)args;
    adf_recorder_obj_t *self = mp_obj_malloc_with_finaliser(adf_recorder_obj_t, type);
    self->handle = NULL;
    self->in_flight = 0;
    return MP_OBJ_FROM_PTR(self);
}

static void recorder_create(adf_recorder_obj_t *self, const adf_lang_recorder_cfg_t *cfg)
{
    adf_raise(adf_lang_capture_create(cfg, &self->handle),
              cfg->open_sdcard ? "recorder create (check SD mount, power and busy devices)"
                               : "recorder create");
    ADF_MP_TRACK(self, recorders, destroy_capture, "recorder");
}

static mp_obj_t adf_recorder_begin(size_t n_args, const mp_obj_t *args)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL || self->in_flight > 0) {
        adf_raise(ESP_ERR_INVALID_STATE, "begin");
    }
    adf_lang_recorder_cfg_t cfg = ADF_LANG_RECORDER_CFG_DEFAULT();
    ADF_MP_OPT_INT(1, cfg, format, ADF_LANG_CAPTURE_FMT_AAC, ADF_LANG_CAPTURE_FMT_G711U);
    ADF_MP_OPT_INT(2, cfg, sample_rate, 1, UINT32_MAX);
    ADF_MP_OPT_INT(3, cfg, channels, 1, ADF_LANG_CAPTURE_MAX_STREAMS);
    ADF_MP_OPT_INT(4, cfg, bits, 1, UINT8_MAX);
    ADF_MP_OPT_INT(5, cfg, bitrate, 1, UINT32_MAX);
    ADF_MP_OPT_INT(6, cfg, ai_features, 0,
                   ADF_LANG_CAPTURE_AI_AEC | ADF_LANG_CAPTURE_AI_NS | ADF_LANG_CAPTURE_AI_VAD |
                       ADF_LANG_CAPTURE_AI_WAKENET | ADF_LANG_CAPTURE_AI_DOA);
    ADF_MP_OPT_BOOL(7, cfg, link_output);
    ADF_MP_OPT_BOOL(8, cfg, open_sdcard);
    if (n_args >= 10) {
        cfg.mic_gain_db = adf_get_float_range(args[9], -1.0f, 60.0f, "mic_gain_db");
        if (cfg.mic_gain_db < 0.0f && cfg.mic_gain_db != -1.0f) {
            mp_raise_ValueError(MP_ERROR_TEXT("mic_gain_db must be -1 or 0..60"));
        }
    }
    ADF_MP_OPT_INT(10, cfg, slice_ms, 0, UINT32_MAX);
    ADF_MP_OPT_INT(11, cfg, video, ADF_LANG_CAPTURE_VIDEO_NONE, ADF_LANG_CAPTURE_VIDEO_H264);
    /* None keeps ADF_LANG_RECORDER_CFG_DEFAULT width/height/fps (320/240/10). */
    if (n_args >= 13 && args[12] != mp_const_none) {
        cfg.width = adf_get_u16_range(args[12], 1, UINT16_MAX, "width");
    }
    if (n_args >= 14 && args[13] != mp_const_none) {
        cfg.height = adf_get_u16_range(args[13], 1, UINT16_MAX, "height");
    }
    if (n_args >= 15 && args[14] != mp_const_none) {
        cfg.fps = adf_get_u8_range(args[14], 1, UINT8_MAX, "fps");
    }
    ADF_MP_OPT_INT(15, cfg, stream_num, 1, ADF_LANG_CAPTURE_MAX_STREAMS);
    cfg.overlay_enable = n_args >= 17 && mp_obj_is_true(args[16]);
    if (cfg.video != ADF_LANG_CAPTURE_VIDEO_NONE &&
        (cfg.width == 0 || cfg.height == 0 || cfg.fps == 0)) {
        adf_raise(ESP_ERR_INVALID_ARG, "recorder video size");
    }
    recorder_create(self, &cfg);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_recorder_begin_obj, 1, 17, adf_recorder_begin);

static mp_obj_t recorder_start(size_t n_args, const mp_obj_t *args, bool async)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->in_flight > 0) {
        adf_raise(ESP_ERR_INVALID_STATE, async ? "record start_async" : "capture start");
    }
    if (self->handle == NULL) {
        adf_lang_recorder_cfg_t cfg = ADF_LANG_RECORDER_CFG_DEFAULT();
        recorder_create(self, &cfg);
    }
    if (!async && (n_args == 1 || args[1] == mp_const_none)) {
        adf_raise(adf_lang_capture_start(self->handle), "capture start");
        return mp_const_none;
    }
    const char *path = mp_obj_str_get_str(args[1]);
    uint32_t duration_ms = (n_args >= 3 && args[2] != mp_const_none)
                               ? adf_get_u32_range(args[2], 0, UINT32_MAX, "duration_ms")
                               : 0U;
    if (async) {
        adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
        adf_raise(adf_lang_capture_record_start_op(self->handle, path, duration_ms, &op), "record start_async");
        return mp_obj_new_int_from_ull(op);
    }
    adf_raise(adf_lang_capture_record_start_op(self->handle, path, duration_ms, NULL), "record start");
    return mp_const_none;
}

static mp_obj_t adf_recorder_start(size_t n_args, const mp_obj_t *args)
{
    return recorder_start(n_args, args, false);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_recorder_start_obj, 1, 3, adf_recorder_start);

static mp_obj_t adf_recorder_start_async(size_t n_args, const mp_obj_t *args)
{
    return recorder_start(n_args, args, true);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_recorder_start_async_obj, 2, 3, adf_recorder_start_async);
ADF_MP_ACTION(recorder, pause, adf_lang_capture_record_pause, "record_pause");
ADF_MP_ACTION(recorder, resume, adf_lang_capture_record_resume, "record_resume");

static mp_obj_t adf_recorder_stop(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    bool recording;
    esp_err_t ret = adf_lang_capture_stop_active(self->handle, &recording);
    adf_raise(ret, recording ? "record_stop" : "capture_stop");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_stop_obj, adf_recorder_stop);

static mp_obj_t adf_recorder_record_size(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint32_t size = 0;
    adf_raise(adf_lang_capture_get_record_size(self->handle, &size), "record_size");
    return mp_obj_new_int_from_uint(size);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_record_size_obj, adf_recorder_record_size);

static mp_obj_t adf_recorder_last_file_info(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_capture_file_info_t info = {0};
    adf_raise(adf_lang_capture_get_last_file_info(self->handle, &info), "last_file_info");
    mp_obj_t tup[3] = {
        mp_obj_new_str(info.path, utf8_valid_len(info.path)),
        mp_obj_new_int_from_uint(info.size),
        mp_obj_new_int_from_ll(info.mtime),
    };
    return mp_obj_new_tuple(3, tup);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_last_file_info_obj, adf_recorder_last_file_info);

static mp_obj_t adf_recorder_one_shot(size_t n_args, const mp_obj_t *args)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    uint16_t stream = (n_args >= 2)
                          ? adf_get_u16_range(args[1], 0, ADF_LANG_CAPTURE_MAX_STREAMS - 1, "stream")
                          : 0U;
    adf_raise(adf_lang_capture_one_shot(self->handle, stream), "one_shot");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_recorder_one_shot_obj, 1, 2, adf_recorder_one_shot);

/* Only the video binding requests timestamps. Nonblocking reads must not release the GIL. */
static esp_err_t adf_read_frame(adf_lang_recorder_handle_t handle, void *buf, size_t size, size_t *bytes,
                                uint32_t *pts_ms, uint32_t timeout_ms)
{
    return pts_ms ? adf_lang_capture_read_video(handle, buf, size, bytes, pts_ms, timeout_ms)
                  : adf_lang_capture_read_pcm(handle, buf, size, bytes, timeout_ms);
}

static esp_err_t adf_read_interruptible(adf_recorder_obj_t *self, void *buf, size_t size, size_t *bytes,
                                        uint32_t *pts_ms, uint32_t remaining_ms)
{
    adf_lang_recorder_handle_t handle = self->handle;
    if (handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (remaining_ms == 0) {
        return adf_read_frame(handle, buf, size, bytes, pts_ms, 0);
    }
    for (;;) {
        mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
        if (self->handle != handle) {
            return ESP_ERR_INVALID_STATE;
        }
        uint32_t chunk_ms = MIN(remaining_ms, MP_ADF_WAIT_SLICE_MS);
        self->in_flight++;
        registry()->active_calls++;
        esp_err_t ret;
        MP_THREAD_GIL_EXIT();
        ret = adf_read_frame(handle, buf, size, bytes, pts_ms, chunk_ms);
        MP_THREAD_GIL_ENTER();
        registry()->active_calls--;
        self->in_flight--;
        if (self->in_flight == 0 && self->handle != handle) {
            orphan_handle_mark_ready(handle);
            orphan_handles_reap();
        }
        if (ret != ESP_ERR_TIMEOUT || remaining_ms <= chunk_ms) {
            return ret;
        }
        if (remaining_ms != ADF_LANG_WAIT_FOREVER) {
            remaining_ms -= chunk_ms;
        }
    }
}

static mp_obj_t adf_recorder_state(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_recorder_state_t st = ADF_LANG_RECORDER_STATE_ERROR;
    adf_raise(adf_lang_capture_get_state(self->handle, &st), "state");
    return mp_obj_new_int(st);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_state_obj, adf_recorder_state);

static mp_obj_t adf_recorder_set_gain(mp_obj_t self_in, mp_obj_t gain_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    float gain = adf_get_float_range(gain_in, 0.0f, 60.0f, "gain_db");
    adf_raise(adf_lang_capture_set_gain(self->handle, gain), "set_gain");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_recorder_set_gain_obj, adf_recorder_set_gain);

static mp_obj_t adf_recorder_level(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_capture_pcm_level_t lvl = {0};
    adf_raise(adf_lang_capture_get_level(self->handle, &lvl), "level");
    mp_obj_t tup[3] = {
        mp_obj_new_int(lvl.peak),
        mp_obj_new_int(lvl.rms),
        mp_obj_new_bool(lvl.clipping),
    };
    return mp_obj_new_tuple(3, tup);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_level_obj, adf_recorder_level);

static mp_obj_t adf_recorder_readinto(size_t n_args, const mp_obj_t *args)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(args[1], &bufinfo, MP_BUFFER_WRITE);
    uint32_t timeout_ms = (n_args >= 3)
                              ? adf_get_u32_range(args[2], 0, UINT32_MAX, "timeout_ms")
                              : 100U;
    size_t bytes_read = 0;
    adf_raise(adf_read_interruptible(self, bufinfo.buf, bufinfo.len, &bytes_read, NULL, timeout_ms), "readinto");
    return mp_obj_new_int_from_uint(bytes_read);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_recorder_readinto_obj, 2, 3, adf_recorder_readinto);
ADF_MP_ACTION(recorder, trigger_wakeup, adf_lang_capture_trigger_wakeup, "trigger_wakeup");
ADF_MP_ACTION(recorder, trigger_sleep, adf_lang_capture_trigger_sleep, "trigger_sleep");

static mp_obj_t adf_recorder_keep_awake(mp_obj_t self_in, mp_obj_t en_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_raise(adf_lang_capture_keep_awake(self->handle, mp_obj_is_true(en_in)), "keep_awake");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_recorder_keep_awake_obj, adf_recorder_keep_awake);

static mp_obj_t adf_recorder_end(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    orphan_handles_reap();
    if (self->in_flight > 0) {
        adf_raise(ESP_ERR_INVALID_STATE, "recorder close");
    }
    if (self->handle != NULL) {
        adf_raise(adf_lang_capture_destroy(self->handle), "recorder close");
        self->handle = NULL;
    }
    track_ptr_remove(registry()->recorders, self);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_end_obj, adf_recorder_end);

static mp_obj_t adf_recorder_del(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    orphan_handles_reap();
    track_ptr_remove(registry()->recorders, self);
    if (self->handle != NULL) {
        adf_lang_recorder_handle_t h = self->handle;
        self->handle = NULL;
        if (self->in_flight > 0) {
            orphan_handle_add(h, destroy_capture, false);
        } else {
            destroy_or_retain(h, destroy_capture);
        }
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_del_obj, adf_recorder_del);
ADF_MP_UINT_METHOD(recorder, handle_id, self->handle);
ADF_MP_UINT_METHOD(recorder, generation, self->handle ? adf_lang_capture_get_instance_gen(self->handle) : 0U);
ADF_MP_UINT_METHOD(recorder, node_ptr, adf_lang_capture_node(self->handle));

static mp_obj_t adf_recorder_enable_stream(mp_obj_t self_in, mp_obj_t stream, mp_obj_t enable)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint16_t id = adf_get_u16_range(stream, 0, ADF_LANG_CAPTURE_MAX_STREAMS - 1, "stream");
    adf_raise(adf_lang_capture_enable_stream(self->handle, id, mp_obj_is_true(enable)), "enable_stream");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_recorder_enable_stream_obj, adf_recorder_enable_stream);

#if CONFIG_ADF_LANG_CAPTURE_VIDEO
static mp_obj_t adf_recorder_read_video_into(size_t n_args, const mp_obj_t *args)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(args[1], &bufinfo, MP_BUFFER_WRITE);
    uint32_t timeout_ms = (n_args >= 3)
                              ? adf_get_u32_range(args[2], 0, UINT32_MAX, "timeout_ms")
                              : 200U;
    size_t bytes_read = 0;
    uint32_t pts_ms = 0;
    adf_raise(adf_read_interruptible(self, bufinfo.buf, bufinfo.len, &bytes_read, &pts_ms, timeout_ms),
              "read_video_into");
    mp_obj_t tup[2] = {
        mp_obj_new_int_from_uint(bytes_read),
        mp_obj_new_int_from_uint(pts_ms),
    };
    return mp_obj_new_tuple(2, tup);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_recorder_read_video_into_obj, 2, 3, adf_recorder_read_video_into);

static mp_obj_t adf_recorder_set_overlay_redraw(mp_obj_t self_in, mp_obj_t enable)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_raise(adf_lang_capture_set_overlay_redraw(self->handle, mp_obj_is_true(enable)), "set_overlay_redraw");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_recorder_set_overlay_redraw_obj, adf_recorder_set_overlay_redraw);

static mp_obj_t adf_recorder_camera_format(mp_obj_t self_in)
{
    adf_recorder_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint16_t width, height;
    uint8_t fps;
    adf_raise(adf_lang_capture_get_camera_format(self->handle, &width, &height, &fps), "camera format");
    mp_obj_t fields[] = {MP_OBJ_NEW_SMALL_INT(width), MP_OBJ_NEW_SMALL_INT(height), MP_OBJ_NEW_SMALL_INT(fps)};
    return mp_obj_new_tuple(3, fields);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_recorder_camera_format_obj, adf_recorder_camera_format);
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */

static const mp_rom_map_elem_t adf_recorder_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_enable_stream), MP_ROM_PTR(&adf_recorder_enable_stream_obj)},
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
    {MP_ROM_QSTR(MP_QSTR_read_video_into), MP_ROM_PTR(&adf_recorder_read_video_into_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_overlay_redraw), MP_ROM_PTR(&adf_recorder_set_overlay_redraw_obj)},
    {MP_ROM_QSTR(MP_QSTR_camera_format), MP_ROM_PTR(&adf_recorder_camera_format_obj)},
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_recorder_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_recorder_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_record), MP_ROM_PTR(&adf_recorder_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_start_async), MP_ROM_PTR(&adf_recorder_start_async_obj)},
    {MP_ROM_QSTR(MP_QSTR_record_async), MP_ROM_PTR(&adf_recorder_start_async_obj)},
    {MP_ROM_QSTR(MP_QSTR_pause), MP_ROM_PTR(&adf_recorder_pause_obj)},
    {MP_ROM_QSTR(MP_QSTR_resume), MP_ROM_PTR(&adf_recorder_resume_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_recorder_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_record_stop), MP_ROM_PTR(&adf_recorder_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_record_size), MP_ROM_PTR(&adf_recorder_record_size_obj)},
    {MP_ROM_QSTR(MP_QSTR_last_file_info), MP_ROM_PTR(&adf_recorder_last_file_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&adf_recorder_state_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_gain), MP_ROM_PTR(&adf_recorder_set_gain_obj)},
    {MP_ROM_QSTR(MP_QSTR_level), MP_ROM_PTR(&adf_recorder_level_obj)},
    {MP_ROM_QSTR(MP_QSTR_one_shot), MP_ROM_PTR(&adf_recorder_one_shot_obj)},
    {MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&adf_recorder_readinto_obj)},
    {MP_ROM_QSTR(MP_QSTR_trigger_wakeup), MP_ROM_PTR(&adf_recorder_trigger_wakeup_obj)},
    {MP_ROM_QSTR(MP_QSTR_trigger_sleep), MP_ROM_PTR(&adf_recorder_trigger_sleep_obj)},
    {MP_ROM_QSTR(MP_QSTR_keep_awake), MP_ROM_PTR(&adf_recorder_keep_awake_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_recorder_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_recorder_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_recorder_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_recorder_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_recorder_generation_obj)},
    {MP_ROM_QSTR(MP_QSTR__node_ptr), MP_ROM_PTR(&adf_recorder_node_ptr_obj)},
};
ADF_MP_TYPE(recorder, MP_QSTR_Recorder);
#endif  /* CONFIG_ADF_LANG_CAPTURE */

/* ── RTSP object ───────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_RTSP
ADF_MP_DESTROY(rtsp)
ADF_MP_NEW(rtsp)

static mp_obj_t adf_rtsp_begin(size_t n_args, const mp_obj_t *args)
{
    adf_rtsp_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "rtsp begin");
    }
    orphan_handles_reap();
    adf_lang_rtsp_cfg_t cfg = ADF_LANG_RTSP_CFG_DEFAULT();
    ADF_MP_OPT_INT(1, cfg, role, ADF_LANG_RTSP_ROLE_SERVER, ADF_LANG_RTSP_ROLE_SINK);
    ADF_MP_OPT_BOOL(2, cfg, tcp);
    ADF_MP_OPT_INT(3, cfg, local_port, 0, UINT16_MAX);
    ADF_MP_OPT_BOOL(4, cfg, video_only);
    adf_raise(adf_lang_rtsp_create(&cfg, &self->handle), "rtsp create");
    ADF_MP_TRACK(self, rtsps, destroy_rtsp, "rtsp");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_rtsp_begin_obj, 1, 5, adf_rtsp_begin);
ADF_MP_STRING_ACTION(rtsp, set_url, adf_lang_rtsp_set_url, "rtsp set_url");
ADF_MP_ACTION(rtsp, start, adf_lang_rtsp_start, "rtsp start");
ADF_MP_ACTION(rtsp, stop, adf_lang_rtsp_stop, "rtsp stop");

ADF_MP_CLOSE(rtsp, "rtsp");
ADF_MP_FINALIZER(rtsp);
ADF_MP_UINT_METHOD(rtsp, handle_id, self->handle);
ADF_MP_UINT_METHOD(rtsp, generation, self->handle ? adf_lang_rtsp_get_instance_gen(self->handle) : 0U);
ADF_MP_UINT_METHOD(rtsp, node_ptr, adf_lang_rtsp_node(self->handle));

static const mp_rom_map_elem_t adf_rtsp_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_rtsp_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_url), MP_ROM_PTR(&adf_rtsp_set_url_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_rtsp_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_rtsp_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_rtsp_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_rtsp_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_rtsp_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_rtsp_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_rtsp_generation_obj)},
    {MP_ROM_QSTR(MP_QSTR__node_ptr), MP_ROM_PTR(&adf_rtsp_node_ptr_obj)},
};
ADF_MP_TYPE(rtsp, MP_QSTR_Rtsp);
#endif  /* CONFIG_ADF_LANG_RTSP */

/* ── RTMP object ───────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_RTMP
ADF_MP_DESTROY(rtmp)
ADF_MP_NEW(rtmp)

static mp_obj_t adf_rtmp_begin(size_t n_args, const mp_obj_t *args)
{
    adf_rtmp_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "rtmp begin");
    }
    orphan_handles_reap();
    adf_lang_rtmp_cfg_t cfg = ADF_LANG_RTMP_CFG_DEFAULT();
    ADF_MP_OPT_INT(1, cfg, role, ADF_LANG_RTMP_ROLE_SERVER, ADF_LANG_RTMP_ROLE_SINK);
    adf_raise(adf_lang_rtmp_create(&cfg, &self->handle), "rtmp create");
    ADF_MP_TRACK(self, rtmps, destroy_rtmp, "rtmp");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_rtmp_begin_obj, 1, 2, adf_rtmp_begin);
ADF_MP_STRING_ACTION(rtmp, set_url, adf_lang_rtmp_set_url, "rtmp set_url");
ADF_MP_ACTION(rtmp, start, adf_lang_rtmp_start, "rtmp start");
ADF_MP_ACTION(rtmp, stop, adf_lang_rtmp_stop, "rtmp stop");

ADF_MP_CLOSE(rtmp, "rtmp");
ADF_MP_FINALIZER(rtmp);
ADF_MP_UINT_METHOD(rtmp, handle_id, self->handle);
ADF_MP_UINT_METHOD(rtmp, generation, self->handle ? adf_lang_rtmp_get_instance_gen(self->handle) : 0U);
ADF_MP_UINT_METHOD(rtmp, node_ptr, adf_lang_rtmp_node(self->handle));

static const mp_rom_map_elem_t adf_rtmp_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_rtmp_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_url), MP_ROM_PTR(&adf_rtmp_set_url_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_rtmp_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_rtmp_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_rtmp_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_rtmp_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_rtmp_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_rtmp_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_rtmp_generation_obj)},
    {MP_ROM_QSTR(MP_QSTR__node_ptr), MP_ROM_PTR(&adf_rtmp_node_ptr_obj)},
};
ADF_MP_TYPE(rtmp, MP_QSTR_Rtmp);
#endif  /* CONFIG_ADF_LANG_RTMP */

#if CONFIG_ADF_LANG_AGENT
ADF_MP_DESTROY(agent)
ADF_MP_NEW(agent)

static mp_obj_t adf_agent_begin(size_t n_args, const mp_obj_t *args)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "agent already open");
    }
    orphan_handles_reap();
    const char *key = mp_obj_str_get_str(args[1]);
    const char *workspace = mp_obj_str_get_str(args[2]);
    const char *app = mp_obj_str_get_str(args[3]);
    adf_lang_agent_cfg_t cfg = {
        .key = key,
        .workspace = workspace,
        .app = app,
        .vision = mp_obj_is_true(args[4]),
        .backend = n_args > 5 ? mp_obj_get_int(args[5]) : ADF_LANG_AGENT_TONGYI,
        .lite = n_args > 6 && mp_obj_is_true(args[6]),
        .vad = n_args > 7 && mp_obj_is_true(args[7]),
        .wakeword = n_args > 8 && mp_obj_is_true(args[8]),
        .volume_tool = n_args > 10 && mp_obj_is_true(args[10]),
        .subtitles = n_args > 9 && mp_obj_is_true(args[9]),
        .downlink_cache_size = n_args > 11 ? adf_get_u32_range(args[11], 0, UINT32_MAX, "downlink_cache_size") : 0,
    };
    adf_lang_agent_audio_cfg_t audio;
    if (n_args > 12) {
        audio = adf_lang_agent_audio_defaults(cfg.backend, cfg.lite);
        if (args[12] != mp_const_none) {
            audio.volume = adf_get_u8_range(args[12], 0, 100, "volume");
        }
        if (n_args > 13 && args[13] != mp_const_none) {
            audio.mic_gain_db = adf_get_int_range(args[13], -1, 60, "mic_gain_db");
        }
        cfg.audio = &audio;
    }
    adf_raise(adf_lang_agent_open(&cfg, &self->handle), "agent prepare");
    ADF_MP_TRACK(self, agents, destroy_agent, "agent");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_agent_begin_obj, 5, 14, adf_agent_begin);

static mp_obj_t adf_agent_activate(mp_obj_t self_in)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    char code[32];
    esp_err_t ret = adf_lang_agent_activate(self->handle, code, sizeof(code));
    if (ret == ESP_ERR_NOT_FINISHED) {
        return mp_obj_new_str(code, strlen(code));
    }
    adf_raise(ret, "Xiaozhi activation");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_agent_activate_obj, adf_agent_activate);
ADF_MP_ACTION(agent, start, adf_lang_agent_start, "agent start");

static mp_obj_t adf_agent_state(mp_obj_t self_in)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return MP_OBJ_NEW_SMALL_INT(adf_lang_agent_state(self->handle));
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_agent_state_obj, adf_agent_state);

static mp_obj_t adf_agent_is_listening(mp_obj_t self_in)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_obj_new_bool(adf_lang_agent_is_listening(self->handle));
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_agent_is_listening_obj, adf_agent_is_listening);
ADF_MP_ACTION(agent, cancel, adf_lang_agent_cancel, "agent cancel");
ADF_MP_STRING_ACTION(agent, snap, adf_lang_agent_snap, "agent snapshot");

ADF_MP_CLOSE(agent, "agent");
ADF_MP_FINALIZER(agent);
ADF_MP_UINT_METHOD(agent, handle_id, self->handle);
ADF_MP_UINT_METHOD(agent, generation, adf_lang_agent_get_instance_gen(self->handle));

static mp_obj_t adf_agent_capabilities(mp_obj_t self_in)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_obj_new_int_from_uint(adf_lang_agent_capabilities(self->handle));
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_agent_capabilities_obj, adf_agent_capabilities);

static mp_obj_t adf_agent_stream_info(mp_obj_t self_in, mp_obj_t uplink)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_agent_stream_info_t info;
    adf_raise(adf_lang_agent_get_stream_info(self->handle, mp_obj_is_true(uplink), &info), "stream_info");
    mp_obj_t items[] = {
        mp_obj_new_int_from_uint(info.codec),
        mp_obj_new_int_from_uint(info.sample_rate),
        mp_obj_new_int_from_uint(info.bitrate),
        mp_obj_new_int_from_uint(info.channels),
        mp_obj_new_int_from_uint(info.bits_per_sample),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(items), items);
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_agent_stream_info_obj, adf_agent_stream_info);
ADF_MP_ACTION(agent, register_tools, adf_lang_agent_register_tools, "register tools");

static mp_obj_t adf_agent_invoke_tool(mp_obj_t self_in, mp_obj_t name, mp_obj_t args)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    vstr_t result;
    vstr_init_len(&result, 1024);
    esp_err_t ret = adf_lang_agent_invoke(self->handle, mp_obj_str_get_str(name), mp_obj_str_get_str(args),
                                          result.buf, result.len);
    if (ret != ESP_OK) {
        vstr_clear(&result);
        adf_raise(ret, "invoke tool");
    }
    result.len = strnlen(result.buf, result.len);
    return mp_obj_new_str_from_vstr(&result);
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_agent_invoke_tool_obj, adf_agent_invoke_tool);

static mp_obj_t adf_agent_command(mp_obj_t self_in, mp_obj_t op, mp_obj_t value)
{
    adf_agent_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_agent_command_t command = mp_obj_get_int(op);
    const char *text = mp_obj_is_str(value) ? mp_obj_str_get_str(value) : NULL;
    adf_raise(adf_lang_agent_command(self->handle, command, text, mp_obj_is_true(value)), "agent command");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_agent_command_obj, adf_agent_command);

static const mp_rom_map_elem_t adf_agent_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_agent_generation_obj)},
    {MP_ROM_QSTR(MP_QSTR_capabilities), MP_ROM_PTR(&adf_agent_capabilities_obj)},
    {MP_ROM_QSTR(MP_QSTR_stream_info), MP_ROM_PTR(&adf_agent_stream_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_activate), MP_ROM_PTR(&adf_agent_activate_obj)},
    {MP_ROM_QSTR(MP_QSTR_register_tools), MP_ROM_PTR(&adf_agent_register_tools_obj)},
    {MP_ROM_QSTR(MP_QSTR_invoke_tool), MP_ROM_PTR(&adf_agent_invoke_tool_obj)},
    {MP_ROM_QSTR(MP_QSTR_command), MP_ROM_PTR(&adf_agent_command_obj)},
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_agent_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_agent_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_cancel), MP_ROM_PTR(&adf_agent_cancel_obj)},
    {MP_ROM_QSTR(MP_QSTR_snap), MP_ROM_PTR(&adf_agent_snap_obj)},
    {MP_ROM_QSTR(MP_QSTR_state), MP_ROM_PTR(&adf_agent_state_obj)},
    {MP_ROM_QSTR(MP_QSTR_is_listening), MP_ROM_PTR(&adf_agent_is_listening_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_agent_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_agent_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_agent_handle_id_obj)},
};
ADF_MP_TYPE(agent, MP_QSTR_Agent);
#endif  /* CONFIG_ADF_LANG_AGENT */

/* ── SIP object ────────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_SIP
ADF_MP_DESTROY(sip)
ADF_MP_NEW(sip)

static mp_obj_t adf_sip_begin(size_t n_args, const mp_obj_t *args)
{
    adf_sip_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "sip begin");
    }
    orphan_handles_reap();
    adf_lang_sip_cfg_t cfg = ADF_LANG_SIP_CFG_DEFAULT();
    const char *uri = (n_args >= 2 && args[1] != mp_const_none) ? mp_obj_str_get_str(args[1]) : NULL;
    ADF_MP_OPT_BOOL(2, cfg, p2p);
    adf_raise(adf_lang_sip_create(&cfg, &self->handle), "sip create");
    if (uri != NULL) {
        esp_err_t ret = adf_lang_sip_set_uri(self->handle, uri);
        if (ret != ESP_OK) {
            adf_lang_sip_handle_t h = self->handle;
            self->handle = NULL;
            destroy_or_retain(h, destroy_sip);
            adf_raise(ret, "sip set_uri");
        }
    }
    ADF_MP_TRACK(self, sips, destroy_sip, "sip");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_sip_begin_obj, 1, 3, adf_sip_begin);
ADF_MP_STRING_ACTION(sip, set_uri, adf_lang_sip_set_uri, "sip set_uri");
ADF_MP_ACTION(sip, start, adf_lang_sip_start, "sip start");
ADF_MP_ACTION(sip, stop, adf_lang_sip_stop, "sip stop");
ADF_MP_STRING_ACTION(sip, call, adf_lang_sip_call, "sip call");
ADF_MP_ACTION(sip, answer, adf_lang_sip_answer, "sip answer");
ADF_MP_ACTION(sip, hangup, adf_lang_sip_hangup, "sip hangup");

static mp_obj_t adf_sip_start_audio(mp_obj_t self_in, mp_obj_t volume, mp_obj_t video)
{
    adf_sip_obj_t *self = MP_OBJ_TO_PTR(self_in);
    uint8_t level = adf_get_u8_range(volume, 0, 100, "volume");
    adf_raise(adf_lang_sip_start_audio(self->handle, level, mp_obj_is_true(video)), "sip start_audio");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_sip_start_audio_obj, adf_sip_start_audio);

static mp_obj_t adf_sip_send_dtmf(mp_obj_t self_in, mp_obj_t digit_in)
{
    adf_sip_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    const char *s = mp_obj_str_get_data(digit_in, &len);
    if (len != 1) {
        mp_raise_ValueError(MP_ERROR_TEXT("digit must be a single character"));
    }
    adf_raise(adf_lang_sip_send_dtmf(self->handle, s[0]), "sip send_dtmf");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_sip_send_dtmf_obj, adf_sip_send_dtmf);
ADF_MP_STRING_ACTION(sip, send_message, adf_lang_sip_send_message, "sip send_message");

ADF_MP_CLOSE(sip, "sip");
ADF_MP_FINALIZER(sip);
ADF_MP_UINT_METHOD(sip, handle_id, self->handle);
ADF_MP_UINT_METHOD(sip, generation, self->handle ? adf_lang_sip_get_instance_gen(self->handle) : 0U);
ADF_MP_UINT_METHOD(sip, node_ptr, adf_lang_sip_node(self->handle));

static const mp_rom_map_elem_t adf_sip_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_sip_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_uri), MP_ROM_PTR(&adf_sip_set_uri_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_sip_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_start_audio), MP_ROM_PTR(&adf_sip_start_audio_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_sip_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_call), MP_ROM_PTR(&adf_sip_call_obj)},
    {MP_ROM_QSTR(MP_QSTR_answer), MP_ROM_PTR(&adf_sip_answer_obj)},
    {MP_ROM_QSTR(MP_QSTR_hangup), MP_ROM_PTR(&adf_sip_hangup_obj)},
    {MP_ROM_QSTR(MP_QSTR_send_dtmf), MP_ROM_PTR(&adf_sip_send_dtmf_obj)},
    {MP_ROM_QSTR(MP_QSTR_send_message), MP_ROM_PTR(&adf_sip_send_message_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_sip_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_sip_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_sip_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_sip_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_sip_generation_obj)},
    {MP_ROM_QSTR(MP_QSTR__node_ptr), MP_ROM_PTR(&adf_sip_node_ptr_obj)},
};
ADF_MP_TYPE(sip, MP_QSTR_Sip);
#endif  /* CONFIG_ADF_LANG_SIP */

/* ── Wi-Fi object ──────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_WIFI
ADF_MP_DESTROY(wifi)
static esp_err_t destroy_wifi_abandoned(void *handle)
{
    return adf_lang_wifi_destroy_abandoned(handle);
}

static mp_obj_t adf_wifi_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    mp_arg_check_num(n_args, n_kw, 0, 0, false);
    (void)args;
    adf_wifi_obj_t *self = mp_obj_malloc_with_finaliser(adf_wifi_obj_t, type);
    self->handle = NULL;
    self->busy = false;
    return MP_OBJ_FROM_PTR(self);
}

static mp_obj_t adf_wifi_begin(size_t n_args, const mp_obj_t *args)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL || self->busy) {
        adf_raise(ESP_ERR_INVALID_STATE, "wifi begin");
    }
    orphan_handles_reap();
    adf_lang_wifi_cfg_t cfg = ADF_LANG_WIFI_CFG_DEFAULT();
    ADF_MP_OPT_INT(1, cfg, max_profiles, 1, 16);
    bool start_now = (n_args >= 3) ? mp_obj_is_true(args[2]) : true;
    if (n_args >= 4 && args[3] != mp_const_none) {
        cfg.provision_password = mp_obj_str_get_str(args[3]);
    }
    adf_raise(adf_lang_wifi_create(&cfg, &self->handle), "wifi create");
    if (start_now) {
        esp_err_t ret = adf_lang_wifi_start(self->handle);
        if (ret != ESP_OK) {
            adf_lang_wifi_handle_t h = self->handle;
            self->handle = NULL;
            destroy_or_retain(h, destroy_wifi);
            adf_raise(ret, "wifi start");
        }
    }
    ADF_MP_TRACK(self, wifis, destroy_wifi, "wifi");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_wifi_begin_obj, 1, 4, adf_wifi_begin);
ADF_MP_ACTION(wifi, start, adf_lang_wifi_start, "wifi start");
ADF_MP_ACTION(wifi, stop, adf_lang_wifi_stop, "wifi stop");

static mp_obj_t adf_wifi_connect(size_t n_args, const mp_obj_t *args)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle == NULL || self->busy) {
        adf_raise(ESP_ERR_INVALID_STATE, "wifi connect");
    }
    const char *ssid = mp_obj_str_get_str(args[1]);
    const char *password = (n_args >= 3 && args[2] != mp_const_none) ? mp_obj_str_get_str(args[2]) : NULL;
    uint32_t wait_s = (n_args >= 4) ? adf_get_u32_range(args[3], 0, UINT32_MAX, "wait_s") : 15U;
    adf_lang_wifi_handle_t h = self->handle;
    esp_err_t ret;
    self->busy = true;
    registry()->active_calls++;
    MP_THREAD_GIL_EXIT();
    ret = adf_lang_wifi_connect(h, ssid, password, wait_s);
    MP_THREAD_GIL_ENTER();
    registry()->active_calls--;
    self->busy = false;
    if (self->handle != h) {
        orphan_handle_mark_ready(h);
    }
    orphan_handles_reap();
    adf_raise(ret, "wifi connect");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_wifi_connect_obj, 2, 4, adf_wifi_connect);

static mp_obj_t adf_wifi_end(mp_obj_t self_in)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->busy) {
        adf_raise(ESP_ERR_INVALID_STATE, "wifi close");
    }
    if (self->handle != NULL) {
        adf_raise(adf_lang_wifi_destroy(self->handle), "wifi close");
        self->handle = NULL;
    }
    track_ptr_remove(registry()->wifis, self);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_wifi_end_obj, adf_wifi_end);

static mp_obj_t adf_wifi_del(mp_obj_t self_in)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    orphan_handles_reap();
    track_ptr_remove(registry()->wifis, self);
    if (self->handle != NULL) {
        if (self->busy) {
            orphan_handle_add(self->handle, destroy_wifi, false);
        } else if (adf_lang_wifi_destroy(self->handle) != ESP_OK) {
            orphan_handle_add(self->handle, destroy_wifi, true);
        }
        self->handle = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_wifi_del_obj, adf_wifi_del);
ADF_MP_UINT_METHOD(wifi, handle_id, self->handle);
ADF_MP_UINT_METHOD(wifi, generation, self->handle ? adf_lang_wifi_get_instance_gen(self->handle) : 0U);
ADF_MP_ACTION(wifi, scan, adf_lang_wifi_scan, "scan");

static mp_obj_t adf_wifi_profiles(mp_obj_t self_in)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_wifi_profile_t profiles[16];
    size_t count;
    adf_raise(adf_lang_wifi_profiles(self->handle, profiles, 16, &count), "profiles");
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < count; ++i) {
        mp_obj_t fields[] = {
            mp_obj_new_str(profiles[i].ssid, utf8_valid_len(profiles[i].ssid)),
            mp_obj_new_bool(profiles[i].enabled),
            MP_OBJ_NEW_SMALL_INT(profiles[i].priority),
        };
        mp_obj_list_append(list, mp_obj_new_tuple(3, fields));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_wifi_profiles_obj, adf_wifi_profiles);

static mp_obj_t adf_wifi_enable_profile(mp_obj_t self_in, mp_obj_t ssid, mp_obj_t enable)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    esp_err_t err = adf_lang_wifi_enable_profile(self->handle, mp_obj_str_get_str(ssid), mp_obj_is_true(enable));
    adf_raise(err, "enable_profile");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_3(adf_wifi_enable_profile_obj, adf_wifi_enable_profile);
ADF_MP_STRING_ACTION(wifi, forget, adf_lang_wifi_forget, "forget");

static mp_obj_t adf_wifi_provision(mp_obj_t self_in, mp_obj_t enable)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_raise(adf_lang_wifi_provision(self->handle, mp_obj_is_true(enable)), "provision");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_wifi_provision_obj, adf_wifi_provision);

static mp_obj_t adf_wifi_is_provisioning(mp_obj_t self_in)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    bool running;
    adf_raise(adf_lang_wifi_is_provisioning(self->handle, &running), "is_provisioning");
    return mp_obj_new_bool(running);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_wifi_is_provisioning_obj, adf_wifi_is_provisioning);
ADF_MP_ACTION(wifi, request_reevaluation, adf_lang_wifi_request_reeval, "request_reevaluation");

static mp_obj_t adf_wifi_info(mp_obj_t self_in)
{
    adf_wifi_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_wifi_info_t v;
    adf_raise(adf_lang_wifi_get_info(self->handle, &v), "wifi info");
    mp_obj_t items[] = {
        mp_obj_new_str(v.ip, strlen(v.ip)), mp_obj_new_str(v.ap_ssid, strlen(v.ap_ssid)),
        mp_obj_new_str(v.ap_ip, strlen(v.ap_ip)),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(items), items);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_wifi_info_obj, adf_wifi_info);

static const mp_rom_map_elem_t adf_wifi_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&adf_wifi_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_scan), MP_ROM_PTR(&adf_wifi_scan_obj)},
    {MP_ROM_QSTR(MP_QSTR_profiles), MP_ROM_PTR(&adf_wifi_profiles_obj)},
    {MP_ROM_QSTR(MP_QSTR_enable_profile), MP_ROM_PTR(&adf_wifi_enable_profile_obj)},
    {MP_ROM_QSTR(MP_QSTR_forget), MP_ROM_PTR(&adf_wifi_forget_obj)},
    {MP_ROM_QSTR(MP_QSTR_provision), MP_ROM_PTR(&adf_wifi_provision_obj)},
    {MP_ROM_QSTR(MP_QSTR_is_provisioning), MP_ROM_PTR(&adf_wifi_is_provisioning_obj)},
    {MP_ROM_QSTR(MP_QSTR_request_reevaluation), MP_ROM_PTR(&adf_wifi_request_reevaluation_obj)},
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_wifi_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_wifi_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_wifi_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_connect), MP_ROM_PTR(&adf_wifi_connect_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_wifi_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_wifi_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_wifi_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_wifi_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_wifi_generation_obj)},
};
ADF_MP_TYPE(wifi, MP_QSTR_Wifi);
#endif  /* CONFIG_ADF_LANG_WIFI */

/* ── Buttons object ────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_BUTTON
ADF_MP_DESTROY(button)
ADF_MP_NEW(button)

static mp_obj_t adf_button_begin(size_t n_args, const mp_obj_t *args)
{
    adf_button_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "buttons begin");
    }
    orphan_handles_reap();
    adf_lang_button_cfg_t cfg = ADF_LANG_BUTTON_CFG_DEFAULT();
    ADF_MP_OPT_INT(1, cfg, events, 0, UINT32_MAX);
    bool start_now = (n_args >= 3) ? mp_obj_is_true(args[2]) : true;
    adf_raise(adf_lang_button_create(&cfg, &self->handle), "buttons create");
    if (start_now) {
        esp_err_t ret = adf_lang_button_start(self->handle);
        if (ret != ESP_OK) {
            adf_lang_button_handle_t h = self->handle;
            self->handle = NULL;
            destroy_or_retain(h, destroy_button);
            adf_raise(ret, "buttons start");
        }
    }
    ADF_MP_TRACK(self, buttons, destroy_button, "buttons");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_button_begin_obj, 1, 3, adf_button_begin);
ADF_MP_ACTION(button, start, adf_lang_button_start, "buttons start");
ADF_MP_ACTION(button, stop, adf_lang_button_stop, "buttons stop");

ADF_MP_CLOSE(button, "buttons");
ADF_MP_FINALIZER(button);
ADF_MP_UINT_METHOD(button, handle_id, self->handle);
ADF_MP_UINT_METHOD(button, generation, self->handle ? adf_lang_button_get_instance_gen(self->handle) : 0U);

static const mp_rom_map_elem_t adf_button_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_button_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_button_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_button_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_button_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_button_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_button_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_button_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_button_generation_obj)},
};
ADF_MP_TYPE(button, MP_QSTR_Buttons);
#endif  /* CONFIG_ADF_LANG_BUTTON */

/* ── OTA object ────────────────────────────────────────────────── */

#if CONFIG_ADF_LANG_OTA
ADF_MP_DESTROY(ota)
ADF_MP_NEW(ota)

static mp_obj_t adf_ota_begin(size_t n_args, const mp_obj_t *args)
{
    adf_ota_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    if (self->handle != NULL) {
        adf_raise(ESP_ERR_INVALID_STATE, "ota begin");
    }
    orphan_handles_reap();
    adf_lang_ota_cfg_t cfg = ADF_LANG_OTA_CFG_DEFAULT();
    ADF_MP_OPT_BOOL(1, cfg, check_version);
    adf_raise(adf_lang_ota_create(&cfg, &self->handle), "ota create");
    ADF_MP_TRACK(self, otas, destroy_ota, "ota");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_ota_begin_obj, 1, 2, adf_ota_begin);

static mp_obj_t adf_ota_set_url(size_t n_args, const mp_obj_t *args)
{
    adf_ota_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    const char *url = mp_obj_str_get_str(args[1]);
    const char *cert_pem = (n_args >= 3 && args[2] != mp_const_none) ? mp_obj_str_get_str(args[2]) : NULL;
    adf_raise(adf_lang_ota_set_url(self->handle, url, cert_pem), "ota set_url");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_ota_set_url_obj, 2, 3, adf_ota_set_url);

static mp_obj_t adf_ota_start(mp_obj_t self_in)
{
    adf_ota_obj_t *self = MP_OBJ_TO_PTR(self_in);
    esp_err_t ret = adf_lang_ota_start(self->handle);
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("OTA requires otadata and an inactive app slot"));
    }
    adf_raise(ret, "ota start");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_ota_start_obj, adf_ota_start);

static mp_obj_t adf_ota_update(size_t n_args, const mp_obj_t *args)
{
    adf_ota_set_url(n_args, args);
    return adf_ota_start(args[0]);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_ota_update_obj, 2, 3, adf_ota_update);
ADF_MP_ACTION(ota, stop, adf_lang_ota_stop, "ota stop");

ADF_MP_CLOSE(ota, "ota");
ADF_MP_FINALIZER(ota);
ADF_MP_UINT_METHOD(ota, handle_id, self->handle);
ADF_MP_UINT_METHOD(ota, generation, self->handle ? adf_lang_ota_get_instance_gen(self->handle) : 0U);

static mp_obj_t adf_ota_confirm_fn(void)
{
    adf_raise(adf_lang_ota_confirm(), "ota confirm");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_ota_confirm_obj, adf_ota_confirm_fn);

static mp_obj_t adf_ota_rollback_fn(void)
{
    adf_raise(adf_lang_ota_rollback(), "ota rollback");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_ota_rollback_obj, adf_ota_rollback_fn);

static mp_obj_t adf_ota_available(void)
{
    return mp_obj_new_bool(adf_lang_ota_has_update_slot());
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_ota_available_obj, adf_ota_available);

static mp_obj_t adf_ota_is_pending_fn(void)
{
    bool pending = false;
    adf_raise(adf_lang_ota_is_pending(&pending), "ota is_pending");
    return mp_obj_new_bool(pending);
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_ota_is_pending_obj, adf_ota_is_pending_fn);

static mp_obj_t adf_ota_progress(mp_obj_t self_in)
{
    adf_ota_obj_t *self = MP_OBJ_TO_PTR(self_in);
    adf_lang_ota_progress_t v;
    adf_raise(adf_lang_ota_get_progress(self->handle, &v), "ota progress");
    mp_obj_t items[] = {
        mp_obj_new_int_from_uint(v.written), mp_obj_new_int_from_uint(v.total), mp_obj_new_int(v.percent),
        mp_obj_new_bool(v.done), mp_obj_new_bool(v.ready),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(items), items);
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_ota_progress_obj, adf_ota_progress);

static const mp_rom_map_elem_t adf_ota_locals_dict_table[] = {
    {MP_ROM_QSTR(MP_QSTR_progress), MP_ROM_PTR(&adf_ota_progress_obj)},
    {MP_ROM_QSTR(MP_QSTR_begin), MP_ROM_PTR(&adf_ota_begin_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_url), MP_ROM_PTR(&adf_ota_set_url_obj)},
    {MP_ROM_QSTR(MP_QSTR_start), MP_ROM_PTR(&adf_ota_start_obj)},
    {MP_ROM_QSTR(MP_QSTR_update), MP_ROM_PTR(&adf_ota_update_obj)},
    {MP_ROM_QSTR(MP_QSTR_stop), MP_ROM_PTR(&adf_ota_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_abort), MP_ROM_PTR(&adf_ota_stop_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&adf_ota_end_obj)},
    {MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&adf_ota_end_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&adf_ota_del_obj)},
    {MP_ROM_QSTR(MP_QSTR__handle_id), MP_ROM_PTR(&adf_ota_handle_id_obj)},
    {MP_ROM_QSTR(MP_QSTR__generation), MP_ROM_PTR(&adf_ota_generation_obj)},
};
ADF_MP_TYPE(ota, MP_QSTR_Ota);
#endif  /* CONFIG_ADF_LANG_OTA */

static mp_obj_t adf_mod_init(void)
{
    adf_raise(adf_lang_event_ensure_init(), "init");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_mod_init_obj, adf_mod_init);

static esp_err_t cleanup_bindings(bool soft_reset);

static mp_obj_t adf_mod_check_idle(void)
{
    if (registry()->active_calls != 0) {
        adf_raise(ESP_ERR_INVALID_STATE, "deinit while a native call is active");
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_mod_check_idle_obj, adf_mod_check_idle);

static mp_obj_t adf_mod_deinit(void)
{
    adf_mod_check_idle();
    adf_raise(cleanup_bindings(false), "deinit");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_mod_deinit_obj, adf_mod_deinit);

/* Keep native poll and operation lookup under the GIL. Sleep without holding
   a native waiter so a VM soft reset can safely delete the waiting task. */
static esp_err_t adf_wait_interruptible(uint32_t wait_ms, adf_lang_event_t *event,
                                        adf_lang_op_id_t op, adf_lang_op_result_t *result)
{
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        esp_err_t ret = event ? adf_lang_event_poll(event, 0) : adf_lang_op_wait(op, 0, result);
        if (ret != ESP_ERR_TIMEOUT || wait_ms == 0) {
            return ret;
        }
        uint32_t delay_ms = MP_ADF_WAIT_SLICE_MS;
        if (wait_ms != ADF_LANG_WAIT_FOREVER) {
            uint32_t elapsed = pdTICKS_TO_MS(xTaskGetTickCount() - start);
            if (elapsed >= wait_ms) {
                return ESP_ERR_TIMEOUT;
            }
            delay_ms = MIN(delay_ms, wait_ms - elapsed);
        }
        mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
        TickType_t ticks = pdMS_TO_TICKS(delay_ms);
        registry()->active_calls++;
        MP_THREAD_GIL_EXIT();
        vTaskDelay(ticks ? ticks : 1);
        MP_THREAD_GIL_ENTER();
        registry()->active_calls--;
    }
}

static mp_obj_t adf_poll(size_t n_args, const mp_obj_t *args)
{
    uint32_t wait_ms = (n_args >= 1) ? adf_get_u32_range(args[0], 0, UINT32_MAX, "wait_ms") : 0U;
    adf_lang_event_t ev;
    esp_err_t ret = adf_wait_interruptible(wait_ms, &ev, ADF_LANG_OP_INVALID, NULL);
    if (ret == ESP_ERR_TIMEOUT) {
        return mp_const_none;
    }
    adf_raise(ret, "poll");
    mp_obj_t items[] = {
        mp_obj_new_int(ev.src),
        mp_obj_new_int(ev.type),
        mp_obj_new_int(ev.stream),
        mp_obj_new_int(ev.err),
        mp_obj_new_int_from_uint(ev.value),
        mp_obj_new_str(ev.text, utf8_valid_len(ev.text)),
        mp_obj_new_int_from_ull(ev.op_id),
        mp_obj_new_int_from_uint((uintptr_t)ev.handle),
        mp_obj_new_int_from_uint(ev.instance_gen),
    };
    return mp_obj_new_tuple(9, items);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_poll_obj, 0, 1, adf_poll);

static mp_obj_t adf_event_stats(void)
{
    adf_lang_event_stats_t stats;
    adf_raise(adf_lang_event_get_stats(&stats), "event_stats");
    mp_obj_t items[] = {
        mp_obj_new_int_from_uint(stats.queued),
        mp_obj_new_int_from_uint(stats.high_watermark),
        mp_obj_new_int_from_uint(stats.delivered_count),
        mp_obj_new_int_from_uint(stats.dropped_count),
        mp_obj_new_int_from_uint(stats.coalesced_count),
        mp_obj_new_int_from_uint(stats.max_latency_us),
        mp_obj_new_int_from_uint(stats.active_handles),
        mp_obj_new_int_from_uint(stats.retained_ops),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(items), items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_event_stats_obj, adf_event_stats);

static mp_obj_t adf_reset_event_stats(void)
{
    adf_lang_event_reset_stats();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_reset_event_stats_obj, adf_reset_event_stats);

static mp_obj_t adf_wait_finished(size_t n_args, const mp_obj_t *args)
{
    adf_lang_op_id_t op = (adf_lang_op_id_t)adf_get_int_range(args[0], 1, LLONG_MAX, "operation");
    uint32_t timeout_ms = (n_args >= 2 && args[1] != mp_const_none)
                              ? adf_get_u32_range(args[1], 0, UINT32_MAX, "timeout_ms")
                              : ADF_LANG_WAIT_FOREVER;
    adf_lang_op_result_t res = {0};
    esp_err_t ret = adf_wait_interruptible(timeout_ms, NULL, op, &res);
    if (ret == ESP_ERR_TIMEOUT) {
        return mp_const_none;
    }
    adf_raise(ret, "wait_finished");
    mp_obj_t items[] = {
        mp_obj_new_int_from_ull(res.op_id),
        mp_obj_new_int(res.state),
        mp_obj_new_int(res.err),
        mp_obj_new_int_from_uint(res.bytes),
        mp_obj_new_int_from_uint(res.duration_ms),
        mp_obj_new_str(res.text, utf8_valid_len(res.text)),
    };
    return mp_obj_new_tuple(6, items);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_wait_finished_obj, 1, 2, adf_wait_finished);

static mp_obj_t adf_release_op(mp_obj_t op_in)
{
    adf_lang_op_id_t op = (adf_lang_op_id_t)adf_get_int_range(op_in, 1, LLONG_MAX, "operation");
    (void)adf_lang_op_release(op);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_release_op_obj, adf_release_op);

#if CONFIG_ADF_LANG_CAPTURE_VIDEO && CONFIG_ADF_LANG_PLAYER_VIDEO
static mp_obj_t adf_camera_preview(mp_obj_t count)
{
    uint16_t frames = adf_get_u16_range(count, 1, UINT16_MAX, "frames");
    esp_err_t ret = adf_lang_camera_preview(frames);
    if (ret == ESP_ERR_TIMEOUT) {
        adf_raise(ret, "camera_preview timeout, check sensor clock and ribbon");
    } else if (ret == ESP_ERR_INVALID_ARG || ret == ESP_ERR_NOT_FOUND) {
        adf_raise(ret, "camera_preview unavailable, check sensor ID, power and LCD");
    } else {
        adf_raise(ret, "camera_preview");
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_camera_preview_obj, adf_camera_preview);
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO && CONFIG_ADF_LANG_PLAYER_VIDEO */

static mp_obj_t adf_set_verbose(mp_obj_t enabled)
{
    esp_log_level_set("*", mp_obj_is_true(enabled) ? ESP_LOG_INFO : ESP_LOG_WARN);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_set_verbose_obj, adf_set_verbose);

static mp_obj_t adf_board_info(void)
{
    const adf_lang_build_info_t *info = adf_lang_board_build_info();
    mp_obj_t items[] = {
        mp_obj_new_str(info->board, strlen(info->board)),
        mp_obj_new_str(info->version, strlen(info->version)),
        mp_obj_new_str(info->revision, strlen(info->revision)),
        mp_obj_new_str(info->idf, strlen(info->idf)),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(items), items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_board_info_obj, adf_board_info);

static mp_obj_t adf_has_device(mp_obj_t name_in)
{
    size_t len;
    const char *name = mp_obj_str_get_data(name_in, &len);
    return mp_obj_new_bool(len && !memchr(name, '\0', len) && esp_board_manager_check_name(name));
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_has_device_obj, adf_has_device);

static mp_obj_t adf_set_master_volume(mp_obj_t vol_in)
{
    uint8_t vol = adf_get_u8_range(vol_in, 0, 100, "volume");
    adf_raise(adf_lang_board_set_dac_volume(vol), "set_master_volume");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_set_master_volume_obj, adf_set_master_volume);

static mp_obj_t adf_master_volume(void)
{
    uint8_t vol = 0;
    adf_raise(adf_lang_board_get_dac_volume(&vol), "master_volume");
    return mp_obj_new_int(vol);
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_master_volume_obj, adf_master_volume);

static mp_obj_t adf_open_device(mp_obj_t name_in)
{
    const char *name = mp_obj_str_get_str(name_in);
    adf_raise(adf_lang_board_open(name), "open_device");
    if (!open_device_track_add(name)) {
        (void)adf_lang_board_close(name);
        adf_raise(ESP_ERR_NO_MEM, "open_device");
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_open_device_obj, adf_open_device);

static mp_obj_t adf_close_device(mp_obj_t name_in)
{
    const char *name = mp_obj_str_get_str(name_in);
    adf_raise(open_device_track_close(find_open_device(name, false)), "close_device");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(adf_close_device_obj, adf_close_device);

static mp_obj_t adf_mark_borrowed(mp_obj_t name_in, mp_obj_t borrowed_in)
{
    adf_raise(adf_lang_board_mark_borrowed(mp_obj_str_get_str(name_in), mp_obj_is_true(borrowed_in)), "mark_borrowed");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(adf_mark_borrowed_obj, adf_mark_borrowed);

static mp_obj_t adf_sdcard_path(void)
{
    char buf[32] = {0};
    if (adf_lang_board_get_mount_point(buf, sizeof(buf)) != ESP_OK) {
        return mp_const_none;
    }
    return mp_obj_new_str(buf, strlen(buf));
}
static MP_DEFINE_CONST_FUN_OBJ_0(adf_sdcard_path_obj, adf_sdcard_path);

static adf_lang_node_handle_t adf_get_live_node(mp_obj_t obj, const char *role, uint16_t *stream_limit)
{
#if CONFIG_ADF_LANG_PLAYER
    if (mp_obj_is_type(obj, &adf_player_type)) {
        adf_player_obj_t *player = MP_OBJ_TO_PTR(obj);
        if (player->handle == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s player is closed"), role);
        }
        *stream_limit = ADF_LANG_PLAYER_MAX_STREAMS;
        adf_lang_node_handle_t node = adf_lang_player_node(player->handle);
        if (node == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s player has no live node"), role);
        }
        return node;
    }
#endif  /* CONFIG_ADF_LANG_PLAYER */
#if CONFIG_ADF_LANG_CAPTURE
    if (mp_obj_is_type(obj, &adf_recorder_type)) {
        adf_recorder_obj_t *recorder = MP_OBJ_TO_PTR(obj);
        if (recorder->handle == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s recorder is closed"), role);
        }
        *stream_limit = ADF_LANG_CAPTURE_MAX_STREAMS;
        adf_lang_node_handle_t node = adf_lang_capture_node(recorder->handle);
        if (node == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s recorder has no live node"), role);
        }
        return node;
    }
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_RTSP
    if (mp_obj_is_type(obj, &adf_rtsp_type)) {
        adf_rtsp_obj_t *rtsp = MP_OBJ_TO_PTR(obj);
        if (rtsp->handle == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s rtsp is closed"), role);
        }
        *stream_limit = 1;
        return adf_lang_rtsp_node(rtsp->handle);
    }
#endif  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
    if (mp_obj_is_type(obj, &adf_rtmp_type)) {
        adf_rtmp_obj_t *rtmp = MP_OBJ_TO_PTR(obj);
        if (rtmp->handle == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s rtmp is closed"), role);
        }
        *stream_limit = 1;
        return adf_lang_rtmp_node(rtmp->handle);
    }
#endif  /* CONFIG_ADF_LANG_RTMP */
#if CONFIG_ADF_LANG_SIP
    if (mp_obj_is_type(obj, &adf_sip_type)) {
        adf_sip_obj_t *sip = MP_OBJ_TO_PTR(obj);
        if (sip->handle == NULL) {
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s sip is closed"), role);
        }
        *stream_limit = 2;
        return adf_lang_sip_node(sip->handle);
    }
#endif  /* CONFIG_ADF_LANG_SIP */
    mp_raise_msg_varg(&mp_type_TypeError, MP_ERROR_TEXT("%s must be a live media service object"), role);
    return NULL;
}

static mp_obj_t adf_change_link(const mp_obj_t *args, bool connect)
{
    uint16_t src_limit = 0;
    uint16_t sink_limit = 0;
    adf_lang_node_handle_t src = adf_get_live_node(args[0], "source", &src_limit);
    adf_lang_node_handle_t sink = adf_get_live_node(args[2], "sink", &sink_limit);
    uint16_t src_stream = adf_get_u16_range(args[1], 0, src_limit - 1, "source stream");
    uint16_t sink_stream = adf_get_u16_range(args[3], 0, sink_limit - 1, "sink stream");
    if (connect) {
        adf_raise(adf_lang_media_link(src, src_stream, sink, sink_stream), "link");
    } else {
        adf_raise(adf_lang_media_unlink(src, src_stream, sink, sink_stream), "unlink");
    }
    return mp_const_none;
}

static mp_obj_t adf_link(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    return adf_change_link(args, true);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_link_obj, 4, 4, adf_link);

static mp_obj_t adf_unlink(size_t n_args, const mp_obj_t *args)
{
    (void)n_args;
    return adf_change_link(args, false);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(adf_unlink_obj, 4, 4, adf_unlink);

static const mp_rom_map_elem_t adf_module_globals_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR__adf)},
#if CONFIG_ADF_LANG_PLAYER
    {MP_ROM_QSTR(MP_QSTR_Player), MP_ROM_PTR(&adf_player_type)},
#endif  /* CONFIG_ADF_LANG_PLAYER */
#if CONFIG_ADF_LANG_CAPTURE
    {MP_ROM_QSTR(MP_QSTR_Recorder), MP_ROM_PTR(&adf_recorder_type)},
    {MP_ROM_QSTR(MP_QSTR_Capture), MP_ROM_PTR(&adf_recorder_type)},
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_RTSP
    {MP_ROM_QSTR(MP_QSTR_Rtsp), MP_ROM_PTR(&adf_rtsp_type)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_ROLE_SERVER), MP_ROM_INT(ADF_LANG_RTSP_ROLE_SERVER)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_ROLE_SRC), MP_ROM_INT(ADF_LANG_RTSP_ROLE_SRC)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_ROLE_SINK), MP_ROM_INT(ADF_LANG_RTSP_ROLE_SINK)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_OPTIONS), MP_ROM_INT(ADF_LANG_RTSP_EVT_OPTIONS)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_ANNOUNCE), MP_ROM_INT(ADF_LANG_RTSP_EVT_ANNOUNCE)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_DESCRIBING), MP_ROM_INT(ADF_LANG_RTSP_EVT_DESCRIBING)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_DESCRIBE), MP_ROM_INT(ADF_LANG_RTSP_EVT_DESCRIBE)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_SETUP), MP_ROM_INT(ADF_LANG_RTSP_EVT_SETUP)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_PLAY), MP_ROM_INT(ADF_LANG_RTSP_EVT_PLAY)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_RECORD), MP_ROM_INT(ADF_LANG_RTSP_EVT_RECORD)},
    {MP_ROM_QSTR(MP_QSTR_RTSP_EVT_TEARDOWN), MP_ROM_INT(ADF_LANG_RTSP_EVT_TEARDOWN)},
#endif  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
    {MP_ROM_QSTR(MP_QSTR_Rtmp), MP_ROM_PTR(&adf_rtmp_type)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_ROLE_SERVER), MP_ROM_INT(ADF_LANG_RTMP_ROLE_SERVER)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_ROLE_SRC), MP_ROM_INT(ADF_LANG_RTMP_ROLE_SRC)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_ROLE_SINK), MP_ROM_INT(ADF_LANG_RTMP_ROLE_SINK)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_EVT_PEER_CLOSED), MP_ROM_INT(ADF_LANG_RTMP_EVT_PEER_CLOSED)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_EVT_CLIENT_CONNECTED), MP_ROM_INT(ADF_LANG_RTMP_EVT_CLIENT_CONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_EVT_PULLER_STARTED), MP_ROM_INT(ADF_LANG_RTMP_EVT_PULLER_STARTED)},
    {MP_ROM_QSTR(MP_QSTR_RTMP_EVT_PULLER_STOPPED), MP_ROM_INT(ADF_LANG_RTMP_EVT_PULLER_STOPPED)},
#endif  /* CONFIG_ADF_LANG_RTMP */
#if CONFIG_ADF_LANG_SIP
    {MP_ROM_QSTR(MP_QSTR_Sip), MP_ROM_PTR(&adf_sip_type)},
    {MP_ROM_QSTR(MP_QSTR_SIP_STREAM_UPLINK), MP_ROM_INT(ADF_LANG_SIP_STREAM_UPLINK)},
    {MP_ROM_QSTR(MP_QSTR_SIP_STREAM_DOWNLINK), MP_ROM_INT(ADF_LANG_SIP_STREAM_DOWNLINK)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_REGISTERED), MP_ROM_INT(ADF_LANG_SIP_EVT_REGISTERED)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_UNREGISTERED), MP_ROM_INT(ADF_LANG_SIP_EVT_UNREGISTERED)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_INCOMING), MP_ROM_INT(ADF_LANG_SIP_EVT_INCOMING)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_CALLING), MP_ROM_INT(ADF_LANG_SIP_EVT_CALLING)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_ANSWERED), MP_ROM_INT(ADF_LANG_SIP_EVT_ANSWERED)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_HANGUP), MP_ROM_INT(ADF_LANG_SIP_EVT_HANGUP)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_ERROR), MP_ROM_INT(ADF_LANG_SIP_EVT_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_MESSAGE), MP_ROM_INT(ADF_LANG_SIP_EVT_MESSAGE)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_MESSAGE_SENT), MP_ROM_INT(ADF_LANG_SIP_EVT_MESSAGE_SENT)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_AUDIO_BEGIN), MP_ROM_INT(ADF_LANG_SIP_EVT_AUDIO_BEGIN)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_AUDIO_END), MP_ROM_INT(ADF_LANG_SIP_EVT_AUDIO_END)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_VIDEO_BEGIN), MP_ROM_INT(ADF_LANG_SIP_EVT_VIDEO_BEGIN)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_VIDEO_END), MP_ROM_INT(ADF_LANG_SIP_EVT_VIDEO_END)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_KEEPALIVE), MP_ROM_INT(ADF_LANG_SIP_EVT_KEEPALIVE)},
    {MP_ROM_QSTR(MP_QSTR_SIP_EVT_DTMF), MP_ROM_INT(ADF_LANG_SIP_EVT_DTMF)},
#endif  /* CONFIG_ADF_LANG_SIP */
#if CONFIG_ADF_LANG_WIFI
    {MP_ROM_QSTR(MP_QSTR_Wifi), MP_ROM_PTR(&adf_wifi_type)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_SCAN_RESULT), MP_ROM_INT(ADF_LANG_WIFI_EVT_SCAN_RESULT)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_SCAN_DONE), MP_ROM_INT(ADF_LANG_WIFI_EVT_SCAN_DONE)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_PROV_STARTED), MP_ROM_INT(ADF_LANG_WIFI_EVT_PROV_STARTED)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_PROV_STOPPED), MP_ROM_INT(ADF_LANG_WIFI_EVT_PROV_STOPPED)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_PROV_ERROR), MP_ROM_INT(ADF_LANG_WIFI_EVT_PROV_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_CONNECTED), MP_ROM_INT(ADF_LANG_WIFI_EVT_CONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_DISCONNECTED), MP_ROM_INT(ADF_LANG_WIFI_EVT_DISCONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_GOT_IP), MP_ROM_INT(ADF_LANG_WIFI_EVT_GOT_IP)},
    {MP_ROM_QSTR(MP_QSTR_WIFI_EVT_LOST_IP), MP_ROM_INT(ADF_LANG_WIFI_EVT_LOST_IP)},
#endif  /* CONFIG_ADF_LANG_WIFI */
#if CONFIG_ADF_LANG_BUTTON
    {MP_ROM_QSTR(MP_QSTR_Buttons), MP_ROM_PTR(&adf_button_type)},
    {MP_ROM_QSTR(MP_QSTR_Button), MP_ROM_PTR(&adf_button_type)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_PRESS_DOWN), MP_ROM_INT(ADF_LANG_BUTTON_EVT_PRESS_DOWN)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_PRESS_UP), MP_ROM_INT(ADF_LANG_BUTTON_EVT_PRESS_UP)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_SINGLE_CLICK), MP_ROM_INT(ADF_LANG_BUTTON_EVT_SINGLE_CLICK)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_DOUBLE_CLICK), MP_ROM_INT(ADF_LANG_BUTTON_EVT_DOUBLE_CLICK)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_LONG_PRESS_START), MP_ROM_INT(ADF_LANG_BUTTON_EVT_LONG_PRESS_START)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_LONG_PRESS_HOLD), MP_ROM_INT(ADF_LANG_BUTTON_EVT_LONG_PRESS_HOLD)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_LONG_PRESS_UP), MP_ROM_INT(ADF_LANG_BUTTON_EVT_LONG_PRESS_UP)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_PRESS_REPEAT), MP_ROM_INT(ADF_LANG_BUTTON_EVT_PRESS_REPEAT)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_PRESS_REPEAT_DONE), MP_ROM_INT(ADF_LANG_BUTTON_EVT_PRESS_REPEAT_DONE)},
    {MP_ROM_QSTR(MP_QSTR_BUTTON_EVT_PRESS_END), MP_ROM_INT(ADF_LANG_BUTTON_EVT_PRESS_END)},
#endif  /* CONFIG_ADF_LANG_BUTTON */
#if CONFIG_ADF_LANG_OTA
    {MP_ROM_QSTR(MP_QSTR_Ota), MP_ROM_PTR(&adf_ota_type)},
    {MP_ROM_QSTR(MP_QSTR_ota_confirm), MP_ROM_PTR(&adf_ota_confirm_obj)},
    {MP_ROM_QSTR(MP_QSTR_ota_rollback), MP_ROM_PTR(&adf_ota_rollback_obj)},
    {MP_ROM_QSTR(MP_QSTR_ota_available), MP_ROM_PTR(&adf_ota_available_obj)},
    {MP_ROM_QSTR(MP_QSTR_ota_is_pending), MP_ROM_PTR(&adf_ota_is_pending_obj)},
    {MP_ROM_QSTR(MP_QSTR_OTA_EVT_BEGIN), MP_ROM_INT(ADF_LANG_OTA_EVT_BEGIN)},
    {MP_ROM_QSTR(MP_QSTR_OTA_EVT_CHECKED), MP_ROM_INT(ADF_LANG_OTA_EVT_CHECKED)},
    {MP_ROM_QSTR(MP_QSTR_OTA_EVT_DOWNLOAD), MP_ROM_INT(ADF_LANG_OTA_EVT_DOWNLOAD)},
    {MP_ROM_QSTR(MP_QSTR_OTA_EVT_PROGRESS), MP_ROM_INT(ADF_LANG_OTA_EVT_PROGRESS)},
    {MP_ROM_QSTR(MP_QSTR_OTA_EVT_WRITTEN), MP_ROM_INT(ADF_LANG_OTA_EVT_WRITTEN)},
    {MP_ROM_QSTR(MP_QSTR_OTA_EVT_END), MP_ROM_INT(ADF_LANG_OTA_EVT_END)},
#endif  /* CONFIG_ADF_LANG_OTA */
    {MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&adf_mod_init_obj)},
    {MP_ROM_QSTR(MP_QSTR__check_idle), MP_ROM_PTR(&adf_mod_check_idle_obj)},
    {MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&adf_mod_deinit_obj)},
    {MP_ROM_QSTR(MP_QSTR_poll), MP_ROM_PTR(&adf_poll_obj)},
    {MP_ROM_QSTR(MP_QSTR_event_stats), MP_ROM_PTR(&adf_event_stats_obj)},
    {MP_ROM_QSTR(MP_QSTR_reset_event_stats), MP_ROM_PTR(&adf_reset_event_stats_obj)},
    {MP_ROM_QSTR(MP_QSTR_wait_finished), MP_ROM_PTR(&adf_wait_finished_obj)},
    {MP_ROM_QSTR(MP_QSTR_release_op), MP_ROM_PTR(&adf_release_op_obj)},
#if CONFIG_ADF_LANG_CAPTURE_VIDEO && CONFIG_ADF_LANG_PLAYER_VIDEO
    {MP_ROM_QSTR(MP_QSTR_camera_preview), MP_ROM_PTR(&adf_camera_preview_obj)},
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO && CONFIG_ADF_LANG_PLAYER_VIDEO */
#if CONFIG_ADF_LANG_AGENT
    {MP_ROM_QSTR(MP_QSTR_Agent), MP_ROM_PTR(&adf_agent_type)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CONNECTED), MP_ROM_INT(ADF_LANG_AGENT_CONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_WAKEUP), MP_ROM_INT(ADF_LANG_AGENT_EVT_WAKEUP)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_VAD), MP_ROM_INT(ADF_LANG_AGENT_EVT_VAD)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_CONNECTED), MP_ROM_INT(ADF_LANG_AGENT_EVT_CONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_DISCONNECTED), MP_ROM_INT(ADF_LANG_AGENT_EVT_DISCONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_MEDIA_READY), MP_ROM_INT(ADF_LANG_AGENT_EVT_MEDIA_READY)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_TEXT), MP_ROM_INT(ADF_LANG_AGENT_EVT_TEXT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_ERROR), MP_ROM_INT(ADF_LANG_AGENT_EVT_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_FINISHED), MP_ROM_INT(ADF_LANG_AGENT_EVT_FINISHED)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_VOLUME), MP_ROM_INT(ADF_LANG_AGENT_EVT_VOLUME)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_EVT_SPEAKING), MP_ROM_INT(ADF_LANG_AGENT_EVT_SPEAKING)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_TEXT_INPUT), MP_ROM_INT(ADF_LANG_AGENT_CAP_TEXT_INPUT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_AUDIO_INPUT), MP_ROM_INT(ADF_LANG_AGENT_CAP_AUDIO_INPUT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_VIDEO_INPUT), MP_ROM_INT(ADF_LANG_AGENT_CAP_VIDEO_INPUT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_TEXT_OUTPUT), MP_ROM_INT(ADF_LANG_AGENT_CAP_TEXT_OUTPUT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_AUDIO_OUTPUT), MP_ROM_INT(ADF_LANG_AGENT_CAP_AUDIO_OUTPUT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_VIDEO_OUTPUT), MP_ROM_INT(ADF_LANG_AGENT_CAP_VIDEO_OUTPUT)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_CANCEL_RESPONSE), MP_ROM_INT(ADF_LANG_AGENT_CAP_CANCEL_RESPONSE)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_FUNCTION_CALL), MP_ROM_INT(ADF_LANG_AGENT_CAP_FUNCTION_CALL)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_VISION), MP_ROM_INT(ADF_LANG_AGENT_CAP_VISION)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CAP_CUSTOM_DATA), MP_ROM_INT(ADF_LANG_AGENT_CAP_CUSTOM_DATA)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_TEXT), MP_ROM_INT(ADF_LANG_AGENT_TEXT)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_CUSTOM), MP_ROM_INT(ADF_LANG_AGENT_CUSTOM)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_VOICE), MP_ROM_INT(ADF_LANG_AGENT_VOICE)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_LISTEN), MP_ROM_INT(ADF_LANG_AGENT_LISTEN)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_HANGUP), MP_ROM_INT(ADF_LANG_AGENT_HANGUP)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_UPLINK), MP_ROM_INT(ADF_LANG_AGENT_UPLINK)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_WAKE), MP_ROM_INT(ADF_LANG_AGENT_WAKE)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_KEEP_AWAKE), MP_ROM_INT(ADF_LANG_AGENT_KEEP_AWAKE)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_TONE), MP_ROM_INT(ADF_LANG_AGENT_TONE)},
    {MP_ROM_QSTR(MP_QSTR__AGENT_PLAYBACK), MP_ROM_INT(ADF_LANG_AGENT_PLAYBACK)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_IDLE), MP_ROM_INT(ADF_LANG_AGENT_IDLE)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_CONNECTING), MP_ROM_INT(ADF_LANG_AGENT_CONNECTING)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_READY), MP_ROM_INT(ADF_LANG_AGENT_READY)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_DISCONNECTED), MP_ROM_INT(ADF_LANG_AGENT_DISCONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_AGENT_ERROR), MP_ROM_INT(ADF_LANG_AGENT_ERROR)},
#endif  /* CONFIG_ADF_LANG_AGENT */
    {MP_ROM_QSTR(MP_QSTR_set_verbose), MP_ROM_PTR(&adf_set_verbose_obj)},
    {MP_ROM_QSTR(MP_QSTR_board_info), MP_ROM_PTR(&adf_board_info_obj)},
    {MP_ROM_QSTR(MP_QSTR_has_device), MP_ROM_PTR(&adf_has_device_obj)},
    {MP_ROM_QSTR(MP_QSTR_set_master_volume), MP_ROM_PTR(&adf_set_master_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_master_volume), MP_ROM_PTR(&adf_master_volume_obj)},
    {MP_ROM_QSTR(MP_QSTR_open_device), MP_ROM_PTR(&adf_open_device_obj)},
    {MP_ROM_QSTR(MP_QSTR_close_device), MP_ROM_PTR(&adf_close_device_obj)},
    {MP_ROM_QSTR(MP_QSTR_mark_borrowed), MP_ROM_PTR(&adf_mark_borrowed_obj)},
    {MP_ROM_QSTR(MP_QSTR_sdcard_path), MP_ROM_PTR(&adf_sdcard_path_obj)},
    {MP_ROM_QSTR(MP_QSTR__sd_open), MP_ROM_PTR(&adf_sd_open_obj)},
    {MP_ROM_QSTR(MP_QSTR__sd_list), MP_ROM_PTR(&adf_sd_list_obj)},
    {MP_ROM_QSTR(MP_QSTR__sd_stat), MP_ROM_PTR(&adf_sd_stat_obj)},
    {MP_ROM_QSTR(MP_QSTR__sd_remove), MP_ROM_PTR(&adf_sd_remove_obj)},
    {MP_ROM_QSTR(MP_QSTR__sd_rename), MP_ROM_PTR(&adf_sd_rename_obj)},
    {MP_ROM_QSTR(MP_QSTR__sd_close_files), MP_ROM_PTR(&adf_sd_close_files_obj)},
    {MP_ROM_QSTR(MP_QSTR_link), MP_ROM_PTR(&adf_link_obj)},
    {MP_ROM_QSTR(MP_QSTR_unlink), MP_ROM_PTR(&adf_unlink_obj)},
    {MP_ROM_QSTR(MP_QSTR_OP_STATE_COMPLETED), MP_ROM_INT(ADF_LANG_OP_STATE_COMPLETED)},
    {MP_ROM_QSTR(MP_QSTR_OP_STATE_CANCELLED), MP_ROM_INT(ADF_LANG_OP_STATE_CANCELLED)},
    {MP_ROM_QSTR(MP_QSTR_OP_STATE_FAILED), MP_ROM_INT(ADF_LANG_OP_STATE_FAILED)},
#if CONFIG_ADF_LANG_PLAYER
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_TRACK_INFO), MP_ROM_INT(ADF_LANG_PLAYER_EVT_TRACK_INFO)},
    {MP_ROM_QSTR(MP_QSTR_TRACK_AUDIO), MP_ROM_INT(ADF_LANG_PLAYER_TRACK_AUDIO)},
    {MP_ROM_QSTR(MP_QSTR_TRACK_VIDEO), MP_ROM_INT(ADF_LANG_PLAYER_TRACK_VIDEO)},
    {MP_ROM_QSTR(MP_QSTR_SYNC_SYSTEM), MP_ROM_INT(ADF_LANG_PLAYER_SYNC_SYSTEM)},
    {MP_ROM_QSTR(MP_QSTR_SYNC_AUDIO), MP_ROM_INT(ADF_LANG_PLAYER_SYNC_AUDIO)},
    {MP_ROM_QSTR(MP_QSTR_SYNC_VIDEO), MP_ROM_INT(ADF_LANG_PLAYER_SYNC_VIDEO)},
    {MP_ROM_QSTR(MP_QSTR_SYNC_NONE), MP_ROM_INT(ADF_LANG_PLAYER_SYNC_NONE)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_PLAYED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_PLAYED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_PAUSED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_PAUSED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_SEEK_DONE), MP_ROM_INT(ADF_LANG_PLAYER_EVT_SEEK_DONE)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_STOPPED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_STOPPED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_FINISHED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_FINISHED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_BUFFERING), MP_ROM_INT(ADF_LANG_PLAYER_EVT_BUFFERING)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_BUFFERED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_BUFFERED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_TRACK_CHANGED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_TRACK_CHANGED)},
#if CONFIG_ADF_LANG_PLAYER_VIDEO
    {MP_ROM_QSTR(MP_QSTR_VCODEC_H264), MP_ROM_INT(ADF_LANG_PLAYER_VCODEC_H264)},
    {MP_ROM_QSTR(MP_QSTR_VCODEC_MJPEG), MP_ROM_INT(ADF_LANG_PLAYER_VCODEC_MJPEG)},
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
#if CONFIG_ADF_LANG_BT_AUDIO
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_BT_CONNECTED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_BT_CONNECTED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_BT_DISCONNECTED), MP_ROM_INT(ADF_LANG_PLAYER_EVT_BT_DISCONNECTED)},
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */
    {MP_ROM_QSTR(MP_QSTR_PLAYER_EVT_ERROR), MP_ROM_INT(ADF_LANG_PLAYER_EVT_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_IDLE), MP_ROM_INT(ADF_LANG_PLAYER_STATE_IDLE)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_PREPARING), MP_ROM_INT(ADF_LANG_PLAYER_STATE_PREPARING)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_PLAYING), MP_ROM_INT(ADF_LANG_PLAYER_STATE_PLAYING)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_PAUSED), MP_ROM_INT(ADF_LANG_PLAYER_STATE_PAUSED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_STOPPED), MP_ROM_INT(ADF_LANG_PLAYER_STATE_STOPPED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_FINISHED), MP_ROM_INT(ADF_LANG_PLAYER_STATE_FINISHED)},
    {MP_ROM_QSTR(MP_QSTR_PLAYER_STATE_ERROR), MP_ROM_INT(ADF_LANG_PLAYER_STATE_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_INPUT_NONE), MP_ROM_INT(ADF_LANG_PLAYER_INPUT_NONE)},
    {MP_ROM_QSTR(MP_QSTR_INPUT_LOCAL_FILE), MP_ROM_INT(ADF_LANG_PLAYER_INPUT_LOCAL_FILE)},
    {MP_ROM_QSTR(MP_QSTR_INPUT_HTTP_VOD), MP_ROM_INT(ADF_LANG_PLAYER_INPUT_HTTP_VOD)},
    {MP_ROM_QSTR(MP_QSTR_INPUT_LIVE_STREAM), MP_ROM_INT(ADF_LANG_PLAYER_INPUT_LIVE_STREAM)},
    {MP_ROM_QSTR(MP_QSTR_INPUT_FEED), MP_ROM_INT(ADF_LANG_PLAYER_INPUT_FEED)},
    {MP_ROM_QSTR(MP_QSTR_INPUT_LINK), MP_ROM_INT(ADF_LANG_PLAYER_INPUT_LINK)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_PCM), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_PCM)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_MP3), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_MP3)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_AAC), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_AAC)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_OPUS), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_OPUS)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_FLAC), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_FLAC)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_G711A), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_G711A)},
    {MP_ROM_QSTR(MP_QSTR_CODEC_G711U), MP_ROM_INT(ADF_LANG_PLAYER_CODEC_G711U)},
    {MP_ROM_QSTR(MP_QSTR_PRIO_BACKGROUND), MP_ROM_INT(ADF_LANG_PLAYER_PRIO_BACKGROUND)},
    {MP_ROM_QSTR(MP_QSTR_PRIO_NOTIFY), MP_ROM_INT(ADF_LANG_PLAYER_PRIO_NOTIFY)},
    {MP_ROM_QSTR(MP_QSTR_PRIO_URGENT), MP_ROM_INT(ADF_LANG_PLAYER_PRIO_URGENT)},
#if CONFIG_ADF_LANG_PLAYLIST
    {MP_ROM_QSTR(MP_QSTR_REPEAT_NONE), MP_ROM_INT(ADF_LANG_PLAYER_REPEAT_NONE)},
    {MP_ROM_QSTR(MP_QSTR_REPEAT_ONE), MP_ROM_INT(ADF_LANG_PLAYER_REPEAT_ONE)},
    {MP_ROM_QSTR(MP_QSTR_REPEAT_ALL), MP_ROM_INT(ADF_LANG_PLAYER_REPEAT_ALL)},
    {MP_ROM_QSTR(MP_QSTR_REPEAT_SHUFFLE), MP_ROM_INT(ADF_LANG_PLAYER_REPEAT_SHUFFLE)},
#endif  /* CONFIG_ADF_LANG_PLAYLIST */
#endif  /* CONFIG_ADF_LANG_PLAYER */
#if CONFIG_ADF_LANG_CAPTURE
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_VAD), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_VAD)},
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_WAKEUP), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_WAKEUP)},
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_DOA), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_DOA)},
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_STARTED), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_STARTED)},
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_FINALIZING), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_FINALIZING)},
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_COMPLETED), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_COMPLETED)},
    {MP_ROM_QSTR(MP_QSTR_CAPTURE_EVT_ERROR), MP_ROM_INT(ADF_LANG_CAPTURE_EVT_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_RECORDER_STATE_IDLE), MP_ROM_INT(ADF_LANG_RECORDER_STATE_IDLE)},
    {MP_ROM_QSTR(MP_QSTR_RECORDER_STATE_RECORDING), MP_ROM_INT(ADF_LANG_RECORDER_STATE_RECORDING)},
    {MP_ROM_QSTR(MP_QSTR_RECORDER_STATE_FINALIZING), MP_ROM_INT(ADF_LANG_RECORDER_STATE_FINALIZING)},
    {MP_ROM_QSTR(MP_QSTR_RECORDER_STATE_COMPLETED), MP_ROM_INT(ADF_LANG_RECORDER_STATE_COMPLETED)},
    {MP_ROM_QSTR(MP_QSTR_RECORDER_STATE_ERROR), MP_ROM_INT(ADF_LANG_RECORDER_STATE_ERROR)},
    {MP_ROM_QSTR(MP_QSTR_RECORDER_STATE_PAUSED), MP_ROM_INT(ADF_LANG_RECORDER_STATE_PAUSED)},
    {MP_ROM_QSTR(MP_QSTR_FMT_AAC), MP_ROM_INT(ADF_LANG_CAPTURE_FMT_AAC)},
    {MP_ROM_QSTR(MP_QSTR_FMT_OPUS), MP_ROM_INT(ADF_LANG_CAPTURE_FMT_OPUS)},
    {MP_ROM_QSTR(MP_QSTR_FMT_PCM), MP_ROM_INT(ADF_LANG_CAPTURE_FMT_PCM)},
    {MP_ROM_QSTR(MP_QSTR_FMT_G711A), MP_ROM_INT(ADF_LANG_CAPTURE_FMT_G711A)},
    {MP_ROM_QSTR(MP_QSTR_FMT_G711U), MP_ROM_INT(ADF_LANG_CAPTURE_FMT_G711U)},
    {MP_ROM_QSTR(MP_QSTR_VIDEO_NONE), MP_ROM_INT(ADF_LANG_CAPTURE_VIDEO_NONE)},
#if CONFIG_ADF_LANG_CAPTURE_VIDEO
    {MP_ROM_QSTR(MP_QSTR_VIDEO_MJPEG), MP_ROM_INT(ADF_LANG_CAPTURE_VIDEO_MJPEG)},
    {MP_ROM_QSTR(MP_QSTR_VIDEO_H264), MP_ROM_INT(ADF_LANG_CAPTURE_VIDEO_H264)},
#endif  /* CONFIG_ADF_LANG_CAPTURE_VIDEO */
    {MP_ROM_QSTR(MP_QSTR_AI_AEC), MP_ROM_INT(ADF_LANG_CAPTURE_AI_AEC)},
    {MP_ROM_QSTR(MP_QSTR_AI_NS), MP_ROM_INT(ADF_LANG_CAPTURE_AI_NS)},
    {MP_ROM_QSTR(MP_QSTR_AI_VAD), MP_ROM_INT(ADF_LANG_CAPTURE_AI_VAD)},
    {MP_ROM_QSTR(MP_QSTR_AI_WAKENET), MP_ROM_INT(ADF_LANG_CAPTURE_AI_WAKENET)},
    {MP_ROM_QSTR(MP_QSTR_AI_DOA), MP_ROM_INT(ADF_LANG_CAPTURE_AI_DOA)},
#endif  /* CONFIG_ADF_LANG_CAPTURE */
};
static MP_DEFINE_CONST_DICT(adf_module_globals, adf_module_globals_table);

const mp_obj_module_t mp_module__adf = {
    .base    = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&adf_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR__adf, mp_module__adf);

/* Detach before destroy. A failed handle must survive the VM heap reset. */
#define RESET_TRACKED(table, obj_type, destroy)  do {  \
    for (int i = 0; i < MP_ADF_MAX_LIVE_OBJS; i++) {   \
        obj_type *self = (table)[i];                   \
        (table)[i] = NULL;                             \
        if (self != NULL && self->handle != NULL) {    \
            void *handle = self->handle;               \
            self->handle = NULL;                       \
            destroy_or_retain(handle, destroy);        \
        }                                              \
    }                                                  \
} while (0)

static esp_err_t cleanup_bindings(bool soft_reset)
{
    adf_mp_registry_t *live = registry();
    esp_err_t result = ESP_OK;
    if (soft_reset) {
        /* The port has already deleted the other VM tasks. */
        live->active_calls = 0;
    }
#if CONFIG_ADF_LANG_AGENT
    RESET_TRACKED(live->agents, adf_agent_obj_t, destroy_agent);
#endif  /* CONFIG_ADF_LANG_AGENT */
    adf_mp_sd_close_all();
    orphan_handles_reap();
#if CONFIG_ADF_LANG_CAPTURE
    for (int i = 0; i < MP_ADF_MAX_LIVE_OBJS; i++) {
        adf_recorder_obj_t *self = live->recorders[i];
        live->recorders[i] = NULL;
        if (self != NULL && self->handle != NULL) {
            /* mp_thread_deinit() already deleted other threads, so an in_flight
             * reader can never finish. Clear the stuck admit count and destroy. */
            adf_lang_recorder_handle_t h = self->handle;
            bool abandoned = soft_reset && self->in_flight > 0;
            self->handle = NULL;
            destroy_or_retain(h, abandoned ? destroy_capture_abandoned : destroy_capture);
        }
    }
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#if CONFIG_ADF_LANG_PLAYER
    RESET_TRACKED(live->players, adf_player_obj_t, destroy_player);
#endif  /* CONFIG_ADF_LANG_PLAYER */
#if CONFIG_ADF_LANG_RTSP
    RESET_TRACKED(live->rtsps, adf_rtsp_obj_t, destroy_rtsp);
#endif  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
    RESET_TRACKED(live->rtmps, adf_rtmp_obj_t, destroy_rtmp);
#endif  /* CONFIG_ADF_LANG_RTMP */
#if CONFIG_ADF_LANG_SIP
    RESET_TRACKED(live->sips, adf_sip_obj_t, destroy_sip);
#endif  /* CONFIG_ADF_LANG_SIP */
#if CONFIG_ADF_LANG_WIFI
    for (int i = 0; i < MP_ADF_MAX_LIVE_OBJS; i++) {
        adf_wifi_obj_t *self = live->wifis[i];
        live->wifis[i] = NULL;
        if (self != NULL && self->handle != NULL) {
            adf_lang_wifi_handle_t h = self->handle;
            self->handle = NULL;
            destroy_or_retain(h, soft_reset && self->busy ? destroy_wifi_abandoned : destroy_wifi);
        }
    }
#endif  /* CONFIG_ADF_LANG_WIFI */
#if CONFIG_ADF_LANG_BUTTON
    RESET_TRACKED(live->buttons, adf_button_obj_t, destroy_button);
#endif  /* CONFIG_ADF_LANG_BUTTON */
#if CONFIG_ADF_LANG_OTA
    RESET_TRACKED(live->otas, adf_ota_obj_t, destroy_ota);
#endif  /* CONFIG_ADF_LANG_OTA */
    orphan_handles_reap();
    for (int i = 0; i < MP_ADF_MAX_OPEN_DEVICES; i++) {
        while (live->devices[i].refs > 0) {
            esp_err_t ret = open_device_track_close(&live->devices[i]);
            if (ret != ESP_OK) {
                if (result == ESP_OK) {
                    result = ret;
                }
                break;
            }
        }
    }
    esp_err_t ret = adf_lang_event_deinit();
    return result != ESP_OK ? result : ret;
}

void adf_mp_soft_reset_cleanup(void)
{
    (void)cleanup_bindings(true);
}

#undef RESET_TRACKED
