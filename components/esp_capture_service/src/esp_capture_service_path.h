/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/* Ignore dots in parent directories, hidden file names and trailing dots. */
static inline const char *esp_capture_service_path_extension(const char *path)
{
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    const char *dot = strrchr(name, '.');
    return dot && dot != name && dot[1] != '\0' ? dot : NULL;
}

static inline int esp_capture_service_make_slice_url(const char *base,
                                                     const char *fallback_extension,
                                                     int slice_index,
                                                     char *out,
                                                     size_t out_len)
{
    if (base == NULL || out == NULL || out_len == 0 || slice_index < 0) {
        return -1;
    }
    int written = 0;
    if (slice_index == 0) {
        written = snprintf(out, out_len, "%s", base);
    } else {
        const char *dot = esp_capture_service_path_extension(base);
        if (dot) {
            int prefix_len = (int)(dot - base);
            written = snprintf(out, out_len, "%.*s_%d%s",
                               prefix_len, base, slice_index, dot);
        } else {
            if (fallback_extension == NULL || fallback_extension[0] == '\0') {
                return -1;
            }
            written = snprintf(out, out_len, "%s_%d.%s",
                               base, slice_index, fallback_extension);
        }
    }
    return written >= 0 && (size_t)written < out_len ? 0 : -1;
}

#ifdef __cplusplus
}
#endif  /* __cplusplus */
