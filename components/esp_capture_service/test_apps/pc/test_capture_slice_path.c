/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <assert.h>
#include <string.h>

#include "esp_capture_service_path.h"

int main(void)
{
    char path[96] = {0};
    const char *base = "/tmp/records.v1/session.WaV";

    assert(esp_capture_service_make_slice_url(base, "wav", 0, path, sizeof(path)) == 0);
    assert(strcmp(base, path) == 0);
    assert(esp_capture_service_make_slice_url(base, "wav", 1, path, sizeof(path)) == 0);
    assert(strcmp("/tmp/records.v1/session_1.WaV", path) == 0);
    assert(esp_capture_service_make_slice_url("/tmp/records.v1/.hidden", "wav", 2, path, sizeof(path)) == 0);
    assert(strcmp("/tmp/records.v1/.hidden_2.wav", path) == 0);
    assert(esp_capture_service_make_slice_url("session.", "wav", 4, path, sizeof(path)) == 0);
    assert(strcmp("session._4.wav", path) == 0);
    assert(esp_capture_service_make_slice_url("/tmp/session", "wav", 3, path, sizeof(path)) == 0);
    assert(strcmp("/tmp/session_3.wav", path) == 0);
    assert(esp_capture_service_make_slice_url(base, "wav", 10, path, 8) == -1);
    return 0;
}
