/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/unistd.h>

#include "freertos/FreeRTOS.h"
#include "esp_vfs.h"

#include "player_fake_wav.h"

#define FAKE_WAV_MOUNT_POINT   "/ut_wav"
#define FAKE_WAV_MAX_FDS       4
#define FAKE_WAV_HEADER_SIZE   44
#define FAKE_WAV_DURATION_SEC  10

typedef struct {
    bool     in_use;
    size_t   pos;
    size_t   total_size;
    uint8_t  hdr[FAKE_WAV_HEADER_SIZE];
} fake_wav_fd_t;

static portMUX_TYPE s_wav_lock = portMUX_INITIALIZER_UNLOCKED;
static fake_wav_fd_t s_wav_fds[FAKE_WAV_MAX_FDS];
static bool s_wav_mounted;

static void put_le16(uint8_t *dst, uint16_t val)
{
    dst[0] = (uint8_t)(val & 0xFF);
    dst[1] = (uint8_t)((val >> 8) & 0xFF);
}

static void put_le32(uint8_t *dst, uint32_t val)
{
    dst[0] = (uint8_t)(val & 0xFF);
    dst[1] = (uint8_t)((val >> 8) & 0xFF);
    dst[2] = (uint8_t)((val >> 16) & 0xFF);
    dst[3] = (uint8_t)((val >> 24) & 0xFF);
}

static void build_wav_header(uint8_t hdr[FAKE_WAV_HEADER_SIZE], uint32_t sample_rate,
                             uint16_t channels, uint32_t data_bytes)
{
    uint16_t block_align = (uint16_t)(channels * 2U);
    uint32_t byte_rate = sample_rate * (uint32_t)block_align;

    memcpy(&hdr[0], "RIFF", 4);
    put_le32(&hdr[4], 36U + data_bytes);
    memcpy(&hdr[8], "WAVE", 4);
    memcpy(&hdr[12], "fmt ", 4);
    put_le32(&hdr[16], 16U);
    put_le16(&hdr[20], 1U);
    put_le16(&hdr[22], channels);
    put_le32(&hdr[24], sample_rate);
    put_le32(&hdr[28], byte_rate);
    put_le16(&hdr[32], block_align);
    put_le16(&hdr[34], 16U);
    memcpy(&hdr[36], "data", 4);
    put_le32(&hdr[40], data_bytes);
}

static int fake_wav_open(void *ctx, const char *path, int flags, int mode)
{
    (void)ctx;
    (void)flags;
    (void)mode;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    if (path != NULL && strcmp(path, "/stereo48k.wav") == 0) {
        sample_rate = 48000;
        channels = 2;
    } else if (path != NULL && strcmp(path, "/stereo16k.wav") == 0) {
        sample_rate = 16000;
        channels = 2;
    } else if (path != NULL && strcmp(path, "/mono16k.wav") == 0) {
        sample_rate = 16000;
        channels = 1;
    } else {
        errno = ENOENT;
        return -1;
    }

    uint32_t data_bytes = sample_rate * (uint32_t)channels * 2U * FAKE_WAV_DURATION_SEC;
    portENTER_CRITICAL(&s_wav_lock);
    for (int i = 0; i < FAKE_WAV_MAX_FDS; i++) {
        if (!s_wav_fds[i].in_use) {
            s_wav_fds[i].in_use = true;
            s_wav_fds[i].pos = 0;
            s_wav_fds[i].total_size = FAKE_WAV_HEADER_SIZE + data_bytes;
            build_wav_header(s_wav_fds[i].hdr, sample_rate, channels, data_bytes);
            portEXIT_CRITICAL(&s_wav_lock);
            return i;
        }
    }
    portEXIT_CRITICAL(&s_wav_lock);
    errno = ENFILE;
    return -1;
}

static ssize_t fake_wav_read(void *ctx, int fd, void *dst, size_t size)
{
    (void)ctx;
    if (fd < 0 || fd >= FAKE_WAV_MAX_FDS || dst == NULL) {
        errno = EBADF;
        return -1;
    }
    uint8_t *out = (uint8_t *)dst;
    uint8_t hdr_copy[FAKE_WAV_HEADER_SIZE];
    size_t pos = 0;
    size_t to_read = 0;

    portENTER_CRITICAL(&s_wav_lock);
    if (!s_wav_fds[fd].in_use) {
        portEXIT_CRITICAL(&s_wav_lock);
        errno = EBADF;
        return -1;
    }
    pos = s_wav_fds[fd].pos;
    if (pos < s_wav_fds[fd].total_size) {
        size_t avail = s_wav_fds[fd].total_size - pos;
        to_read = size < avail ? size : avail;
        s_wav_fds[fd].pos += to_read;
    }
    memcpy(hdr_copy, s_wav_fds[fd].hdr, sizeof(hdr_copy));
    portEXIT_CRITICAL(&s_wav_lock);

    size_t written = 0;
    if (pos < FAKE_WAV_HEADER_SIZE && to_read > 0) {
        size_t hdr_chunk = FAKE_WAV_HEADER_SIZE - pos;
        if (hdr_chunk > to_read) {
            hdr_chunk = to_read;
        }
        memcpy(out, &hdr_copy[pos], hdr_chunk);
        written += hdr_chunk;
    }
    if (written < to_read) {
        memset(out + written, 0x10, to_read - written);
    }
    return (ssize_t)to_read;
}

static off_t fake_wav_lseek(void *ctx, int fd, off_t offset, int mode)
{
    (void)ctx;
    if (fd < 0 || fd >= FAKE_WAV_MAX_FDS) {
        errno = EBADF;
        return (off_t)-1;
    }
    portENTER_CRITICAL(&s_wav_lock);
    if (!s_wav_fds[fd].in_use) {
        portEXIT_CRITICAL(&s_wav_lock);
        errno = EBADF;
        return (off_t)-1;
    }
    off_t base = 0;
    if (mode == SEEK_CUR) {
        base = (off_t)s_wav_fds[fd].pos;
    } else if (mode == SEEK_END) {
        base = (off_t)s_wav_fds[fd].total_size;
    } else if (mode != SEEK_SET) {
        portEXIT_CRITICAL(&s_wav_lock);
        errno = EINVAL;
        return (off_t)-1;
    }
    off_t next = base + offset;
    if (next < 0 || (size_t)next > s_wav_fds[fd].total_size) {
        portEXIT_CRITICAL(&s_wav_lock);
        errno = EINVAL;
        return (off_t)-1;
    }
    s_wav_fds[fd].pos = (size_t)next;
    portEXIT_CRITICAL(&s_wav_lock);
    return next;
}

static int fake_wav_fstat(void *ctx, int fd, struct stat *st)
{
    (void)ctx;
    if (fd < 0 || fd >= FAKE_WAV_MAX_FDS || st == NULL) {
        errno = EBADF;
        return -1;
    }
    portENTER_CRITICAL(&s_wav_lock);
    if (!s_wav_fds[fd].in_use) {
        portEXIT_CRITICAL(&s_wav_lock);
        errno = EBADF;
        return -1;
    }
    size_t total_size = s_wav_fds[fd].total_size;
    portEXIT_CRITICAL(&s_wav_lock);

    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_size = (off_t)total_size;
    return 0;
}

static int fake_wav_close(void *ctx, int fd)
{
    (void)ctx;
    if (fd < 0 || fd >= FAKE_WAV_MAX_FDS) {
        errno = EBADF;
        return -1;
    }
    portENTER_CRITICAL(&s_wav_lock);
    s_wav_fds[fd].in_use = false;
    portEXIT_CRITICAL(&s_wav_lock);
    return 0;
}

esp_err_t player_fake_wav_mount(void)
{
    if (s_wav_mounted) {
        return ESP_OK;
    }
    static const esp_vfs_t s_fake_wav_vfs = {
        .flags = ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_READONLY_FS,
        .open_p = fake_wav_open,
        .read_p = fake_wav_read,
        .lseek_p = fake_wav_lseek,
        .fstat_p = fake_wav_fstat,
        .close_p = fake_wav_close,
    };
    esp_err_t ret = esp_vfs_register(FAKE_WAV_MOUNT_POINT, &s_fake_wav_vfs, NULL);
    if (ret != ESP_OK) {
        return ret;
    }
    s_wav_mounted = true;

    /* Pre-warm newlib FILE glue pool before Unity records leak baselines. */
    FILE *warmup = fopen(FAKE_WAV_MOUNT_POINT "/stereo48k.wav", "rb");
    if (warmup != NULL) {
        fclose(warmup);
    }
    return ESP_OK;
}
