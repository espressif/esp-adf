/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

// Share the IDF FAT volume already owned by Board Manager. Mounting the same
// card as a second MicroPython block device would create two FAT caches.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "py/runtime.h"
#include "py/stream.h"
#include "py/mperrno.h"
#include "extmod/vfs.h"
#include "adf_lang_board.h"
#include "adf_mp_sd.h"

#define MP_ADF_SD_MAX_OPEN_FILES  16

typedef struct {
    mp_obj_base_t  base;
    int            fd;
} sd_file_t;

static sd_file_t **open_files(void)
{
    static sd_file_t *files[MP_ADF_SD_MAX_OPEN_FILES];
    return files;
}

static void sd_path(mp_obj_t name, char *path, size_t size)
{
    size_t len;
    const char *suffix = mp_obj_str_get_data(name, &len);
    if (adf_lang_board_get_mount_point(path, size) != ESP_OK) {
        mp_raise_OSError(MP_ENODEV);
    }
    size_t prefix = strlen(path);
    if (len == 0 || suffix[0] != '/' || len >= size - prefix ||
        strlen(suffix) != len || strstr(suffix, "/../") || strchr(suffix, '\\') ||
        (len >= 3 && strcmp(suffix + len - 3, "/..") == 0)) {
        mp_raise_OSError(MP_EINVAL);
    }
    memcpy(path + prefix, suffix, len + 1);
}

static int sd_close(sd_file_t *file)
{
    if (file->fd < 0) {
        return 0;
    }
    int fd = file->fd;
    file->fd = -1;
    sd_file_t **files = open_files();
    for (size_t i = 0; i < MP_ADF_SD_MAX_OPEN_FILES; ++i) {
        if (files[i] == file) {
            files[i] = NULL;
            break;
        }
    }
    return close(fd);
}

static mp_obj_t sd_close_files(void)
{
    adf_mp_sd_close_all();
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_0(adf_sd_close_files_obj, sd_close_files);

static mp_uint_t sd_read(mp_obj_t obj, void *buf, mp_uint_t size, int *errcode)
{
    sd_file_t *file = MP_OBJ_TO_PTR(obj);
    if (file->fd < 0) {
        *errcode = MP_EBADF;
        return MP_STREAM_ERROR;
    }
    ssize_t n = read(file->fd, buf, size);
    if (n < 0) {
        *errcode = errno;
        return MP_STREAM_ERROR;
    }
    return n;
}

static mp_uint_t sd_write(mp_obj_t obj, const void *buf, mp_uint_t size, int *errcode)
{
    sd_file_t *file = MP_OBJ_TO_PTR(obj);
    if (file->fd < 0) {
        *errcode = MP_EBADF;
        return MP_STREAM_ERROR;
    }
    ssize_t n = write(file->fd, buf, size);
    if (n < 0 || (n == 0 && size)) {
        *errcode = n < 0 ? errno : MP_ENOSPC;
        return MP_STREAM_ERROR;
    }
    return n;
}

static mp_uint_t sd_ioctl(mp_obj_t obj, mp_uint_t request, uintptr_t arg, int *errcode)
{
    sd_file_t *file = MP_OBJ_TO_PTR(obj);
    int ret;
    if (request == MP_STREAM_CLOSE) {
        ret = sd_close(file);
    } else if (file->fd < 0) {
        *errcode = MP_EBADF;
        return MP_STREAM_ERROR;
    } else if (request == MP_STREAM_FLUSH) {
        ret = fsync(file->fd);
    } else if (request == MP_STREAM_SEEK) {
        struct mp_stream_seek_t *seek = (struct mp_stream_seek_t *)arg;
        off_t pos = lseek(file->fd, seek->offset, seek->whence);
        if (pos >= 0) {
            seek->offset = pos;
            return 0;
        }
        ret = -1;
    } else {
        *errcode = MP_EINVAL;
        return MP_STREAM_ERROR;
    }
    if (ret < 0) {
        *errcode = errno;
        return MP_STREAM_ERROR;
    }
    return 0;
}

static const mp_rom_map_elem_t sd_methods[] = {
    {MP_ROM_QSTR(MP_QSTR_read), MP_ROM_PTR(&mp_stream_read_obj)},
    {MP_ROM_QSTR(MP_QSTR_readinto), MP_ROM_PTR(&mp_stream_readinto_obj)},
    {MP_ROM_QSTR(MP_QSTR_readline), MP_ROM_PTR(&mp_stream_unbuffered_readline_obj)},
    {MP_ROM_QSTR(MP_QSTR_readlines), MP_ROM_PTR(&mp_stream_unbuffered_readlines_obj)},
    {MP_ROM_QSTR(MP_QSTR_write), MP_ROM_PTR(&mp_stream_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_tell), MP_ROM_PTR(&mp_stream_tell_obj)},
    {MP_ROM_QSTR(MP_QSTR_seek), MP_ROM_PTR(&mp_stream_seek_obj)},
    {MP_ROM_QSTR(MP_QSTR_flush), MP_ROM_PTR(&mp_stream_flush_obj)},
    {MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&mp_stream_close_obj)},
    {MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&mp_identity_obj)},
    {MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&mp_stream___exit___obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&mp_stream_close_obj)},
};
static MP_DEFINE_CONST_DICT(sd_locals, sd_methods);
static const mp_stream_p_t sd_binary = {.read = sd_read, .write = sd_write, .ioctl = sd_ioctl};
static const mp_stream_p_t sd_text = {.read = sd_read, .write = sd_write, .ioctl = sd_ioctl, .is_text = true};
static MP_DEFINE_CONST_OBJ_TYPE(sd_binary_type, MP_QSTR_FileIO, MP_TYPE_FLAG_ITER_IS_STREAM,
                                protocol, &sd_binary, locals_dict, &sd_locals);
static MP_DEFINE_CONST_OBJ_TYPE(sd_text_type, MP_QSTR_TextIOWrapper, MP_TYPE_FLAG_ITER_IS_STREAM,
                                protocol, &sd_text, locals_dict, &sd_locals);

static mp_obj_t sd_open(mp_obj_t name, mp_obj_t mode_in)
{
    char path[MICROPY_ALLOC_PATH_MAX];
    sd_path(name, path, sizeof(path));
    const char *mode = mp_obj_str_get_str(mode_in);
    int flags;
    switch (*mode) {
        case 'r':
            flags = 0;
            break;
        case 'w':
            flags = O_CREAT | O_TRUNC;
            break;
        case 'a':
            flags = O_CREAT | O_APPEND;
            break;
        case 'x':
            flags = O_CREAT | O_EXCL;
            break;
        default:
            mp_raise_ValueError(MP_ERROR_TEXT("invalid file mode"));
    }
    bool update = false;
    char format = 0;
    for (const char *p = mode + 1; *p; ++p) {
        if (*p == '+' && !update) {
            update = true;
        } else if ((*p == 'b' || *p == 't') && !format) {
            format = *p;
        } else {
            mp_raise_ValueError(MP_ERROR_TEXT("invalid file mode"));
        }
    }
    flags |= update ? O_RDWR : (*mode == 'r' ? O_RDONLY : O_WRONLY);
    const mp_obj_type_t *type = format == 'b' ? &sd_binary_type : &sd_text_type;
    sd_file_t *file = mp_obj_malloc_with_finaliser(sd_file_t, type);
    file->fd = -1;
    sd_file_t **files = open_files();
    for (size_t i = 0; i < MP_ADF_SD_MAX_OPEN_FILES; ++i) {
        if (!files[i]) {
            file->fd = open(path, flags, 0666);
            if (file->fd < 0) {
                mp_raise_OSError(errno);
            }
            files[i] = file;
            return MP_OBJ_FROM_PTR(file);
        }
    }
    mp_raise_OSError(MP_EMFILE);
}
MP_DEFINE_CONST_FUN_OBJ_2(adf_sd_open_obj, sd_open);

static mp_obj_t sd_stat(mp_obj_t name)
{
    char path[MICROPY_ALLOC_PATH_MAX];
    sd_path(name, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        mp_raise_OSError(errno);
    }
    mp_obj_t fields[] = {
        mp_obj_new_int(st.st_mode), mp_obj_new_int(st.st_ino), mp_obj_new_int(st.st_dev),
        mp_obj_new_int(st.st_nlink), mp_obj_new_int(st.st_uid), mp_obj_new_int(st.st_gid),
        mp_obj_new_int_from_ll(st.st_size), mp_obj_new_int_from_ll(st.st_atime),
        mp_obj_new_int_from_ll(st.st_mtime), mp_obj_new_int_from_ll(st.st_ctime),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(fields), fields);
}
MP_DEFINE_CONST_FUN_OBJ_1(adf_sd_stat_obj, sd_stat);

static mp_obj_t sd_remove(mp_obj_t name)
{
    char path[MICROPY_ALLOC_PATH_MAX];
    sd_path(name, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) {
        mp_raise_OSError(errno);
    }
    // FAT f_unlink also accepts empty directories. Keep os.remove file-only.
    if (S_ISDIR(st.st_mode)) {
        mp_raise_OSError(MP_EISDIR);
    }
    if (unlink(path) != 0) {
        mp_raise_OSError(errno);
    }
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_1(adf_sd_remove_obj, sd_remove);

static mp_obj_t sd_rename(mp_obj_t src, mp_obj_t dst)
{
    char old_path[MICROPY_ALLOC_PATH_MAX];
    char new_path[MICROPY_ALLOC_PATH_MAX];
    sd_path(src, old_path, sizeof(old_path));
    sd_path(dst, new_path, sizeof(new_path));
    if (rename(old_path, new_path) != 0) {
        mp_raise_OSError(errno);
    }
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_2(adf_sd_rename_obj, sd_rename);

static mp_obj_t sd_list(mp_obj_t name)
{
    char path[MICROPY_ALLOC_PATH_MAX];
    sd_path(name, path, sizeof(path));
    mp_obj_t entries = mp_obj_new_list(0, NULL);
    DIR *dir = opendir(path);
    if (dir == NULL) {
        mp_raise_OSError(errno);
    }
    nlr_buf_t nlr;
    if (nlr_push(&nlr) != 0) {
        closedir(dir);
        nlr_jump(nlr.ret_val);
    }
    while (true) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) {
                mp_raise_OSError(errno);
            }
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) {
            continue;
        }
        size_t len = strlen(entry->d_name);
        const char *file_name = entry->d_name;
        mp_obj_t item[] = {
            mp_obj_is_str(name) ? mp_obj_new_str(file_name, len) : mp_obj_new_bytes((const byte *)file_name, len),
            mp_obj_new_int(entry->d_type == DT_DIR ? MP_S_IFDIR : MP_S_IFREG), MP_OBJ_NEW_SMALL_INT(0),
        };
        mp_obj_list_append(entries, mp_obj_new_tuple(MP_ARRAY_SIZE(item), item));
    }
    nlr_pop();
    closedir(dir);
    return entries;
}
MP_DEFINE_CONST_FUN_OBJ_1(adf_sd_list_obj, sd_list);

void adf_mp_sd_close_all(void)
{
    sd_file_t **files = open_files();
    for (size_t i = 0; i < MP_ADF_SD_MAX_OPEN_FILES; ++i) {
        if (files[i]) {
            sd_close(files[i]);
        }
    }
}
