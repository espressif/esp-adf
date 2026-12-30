/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "esp_log.h"
#include "adf_mem.h"
#include "esp_cli_service_internal.h"
#if CONFIG_IDF_TARGET_ESP32P4 && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "hal/usb_serial_jtag_ll.h"
#endif  /* CONFIG_IDF_TARGET_ESP32P4 && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG */

#define CLI_LOCK_TIMEOUT_MS          1000
#define CLI_STDIN_DRAIN_SETTLE_MS    100
#define CLI_STDIN_DRAIN_CHUNK_BYTES  32
#define CLI_STDIN_DRAIN_MAX_BYTES    1024
/* Name esp_console gives its REPL task (esp_console_repl_chip.c). */
#define CLI_REPL_TASK_NAME           "console_repl"

/* After zero-init defaults are applied in esp_cli_service_create. */
#define ESP_CLI_SERVICE_MAX_CMDLINE_LENGTH_MIN  32U
#define ESP_CLI_SERVICE_MAX_CMDLINE_LENGTH_MAX  8192U
#define ESP_CLI_SERVICE_TASK_STACK_MIN          2048U
#define ESP_CLI_SERVICE_TASK_STACK_MAX          (512U * 1024U)
#define ESP_CLI_SERVICE_TASK_PRIO_MIN           1U

static const char *TAG = "esp_cli_service";

static void cli_drain_console_input(void);
static esp_err_t cli_on_deinit(esp_service_t *base);
static esp_err_t cli_on_start(esp_service_t *base);
static esp_err_t cli_on_stop(esp_service_t *base);

static const esp_service_ops_t s_cli_ops = {
    .on_deinit = cli_on_deinit,
    .on_start  = cli_on_start,
    .on_stop   = cli_on_stop,
};

bool cli_token_is_empty(const char *s)
{
    return (s == NULL) || (s[0] == '\0');
}

esp_err_t cli_lock_take(esp_cli_service_t *svc)
{
    if (svc == NULL || svc->lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(svc->lock, pdMS_TO_TICKS(CLI_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

void cli_lock_give(esp_cli_service_t *svc)
{
    if (svc != NULL && svc->lock != NULL) {
        xSemaphoreGive(svc->lock);
    }
}

char *cli_dup_or_null(const char *s)
{
    if (s == NULL) {
        return NULL;
    }
    return adf_strdup(s);
}

char *cli_dup_or_empty(const char *s)
{
    if (s == NULL) {
        return adf_strdup("");
    }
    return adf_strdup(s);
}

void cli_free_tracked_entry(tracked_service_entry_t *e)
{
    if (e == NULL) {
        return;
    }
    adf_free(e->name);
    adf_free(e->category);
    e->name = NULL;
    e->category = NULL;
    e->service = NULL;
}

void cli_free_static_cmd_entry(static_cmd_entry_t *e)
{
    if (e == NULL) {
        return;
    }
    adf_free(e->command);
    adf_free(e->help);
    adf_free(e->hint);
    e->command = NULL;
    e->help = NULL;
    e->hint = NULL;
    memset(&e->cmd, 0, sizeof(e->cmd));
}

esp_err_t cli_manager_get(esp_cli_service_t *svc, esp_service_manager_t **out_mgr)
{
    if (svc == NULL || out_mgr == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_mgr = NULL;

    esp_err_t ret = cli_lock_take(svc);
    if (ret != ESP_OK) {
        return ret;
    }

    *out_mgr = svc->manager;
    cli_lock_give(svc);
    return ESP_OK;
}

esp_err_t cli_vec_err_to_esp_err(int vec_err)
{
    switch (vec_err) {
        case ADF_VEC_OK:
            return ESP_OK;
        case ADF_VEC_ERR_NO_MEM:
            return ESP_ERR_NO_MEM;
        case ADF_VEC_ERR_RANGE:
            return ESP_ERR_INVALID_SIZE;
        case ADF_VEC_ERR_ARG:
            return ESP_ERR_INVALID_ARG;
        default:
            return ESP_FAIL;
    }
}

static void cli_drain_console_input(void)
{
    int fd = fileno(stdin);
    if (fd < 0) {
        return;
    }

    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return;
    }

    /* Bounded so a peer that keeps sending data cannot stall esp_service_start(). */
    char buf[CLI_STDIN_DRAIN_CHUNK_BYTES];
    size_t drained = 0;
    while (drained < CLI_STDIN_DRAIN_MAX_BYTES) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        drained += (size_t)n;
    }

    (void)fcntl(fd, F_SETFL, flags);
}

/* esp_console keeps its command table, line buffer and console driver in process-wide state, so
 * only one esp_cli_service instance may own a REPL at a time. */
/* Process-wide claim. A boolean, not the instance pointer: destroy must not leave a
 * freed address that a later allocation can reuse and mistake for the owner. */
static bool s_repl_claimed = false;
static portMUX_TYPE s_repl_owner_mux = portMUX_INITIALIZER_UNLOCKED;

static bool cli_repl_owner_claim(esp_cli_service_t *svc)
{
    bool claimed = false;
    taskENTER_CRITICAL(&s_repl_owner_mux);
    if (!s_repl_claimed || svc->owns_repl) {
        s_repl_claimed = true;
        svc->owns_repl = true;
        claimed = true;
    }
    taskEXIT_CRITICAL(&s_repl_owner_mux);
    return claimed;
}

static void cli_repl_owner_release(esp_cli_service_t *svc)
{
    taskENTER_CRITICAL(&s_repl_owner_mux);
    if (svc->owns_repl) {
        svc->owns_repl = false;
        s_repl_claimed = false;
    }
    taskEXIT_CRITICAL(&s_repl_owner_mux);
}

/* Update REPL state under the lock. Clearing the REPL also forgets its task and marks every stored
 * static command as unregistered, in the same critical section, so a concurrent register call
 * either sees the live REPL or only queues its command. */
static esp_err_t cli_set_repl_state(esp_cli_service_t *svc, esp_console_repl_t *repl,
                                    TaskHandle_t repl_task, bool repl_starting)
{
    if (svc == NULL || svc->lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(svc->lock, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(TAG, "REPL state update failed: mutex take");
        return ESP_ERR_INVALID_STATE;
    }

    svc->repl = repl;
    svc->repl_task = (repl != NULL) ? repl_task : NULL;
    svc->repl_starting = repl_starting;
    svc->repl_stopping = false;
    if (repl == NULL) {
        size_t count = adf_vec_size(&svc->static_cmds);
        for (size_t i = 0; i < count; i++) {
            static_cmd_entry_t *entry = ADF_VEC_AT(static_cmd_entry_t, &svc->static_cmds, i);
            entry->registered = false;
        }
    }
    xSemaphoreGive(svc->lock);
    return ESP_OK;
}

/* esp_console_stop_repl() waits for the REPL task to leave its loop, so it must never run on the
 * REPL task itself (i.e. from a command handler); that would block forever. */
static bool cli_in_repl_task_locked(const esp_cli_service_t *svc)
{
    return svc->repl_task != NULL && svc->repl_task == xTaskGetCurrentTaskHandle();
}

/* esp_console_stop_repl() marks the REPL deinitialized before steps that can fail, so a second
 * stop cannot succeed on UART or older IDF backends. Always clear local tracking and drop the
 * process-wide claim so teardown can finish. The claim is not a pointer to this object. */
static void cli_finish_repl(esp_cli_service_t *svc, esp_console_repl_t *repl)
{
    if (repl != NULL) {
        esp_err_t ret = esp_console_stop_repl(repl);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "esp_console_stop_repl returned %s; local REPL state cleared",
                     esp_err_to_name(ret));
        }
    }
    (void)cli_set_repl_state(svc, NULL, NULL, false);
    cli_repl_owner_release(svc);
}

/* Claim the running REPL for teardown. Returns ESP_OK with *out_repl == NULL if nothing runs. */
static esp_err_t cli_begin_stop(esp_cli_service_t *svc, esp_console_repl_t **out_repl)
{
    *out_repl = NULL;
    esp_err_t ret = cli_lock_take(svc);
    if (ret != ESP_OK) {
        return ret;
    }
    if (svc->repl_starting || svc->repl_stopping) {
        cli_lock_give(svc);
        return ESP_ERR_INVALID_STATE;
    }
    if (svc->repl == NULL) {
        cli_lock_give(svc);
        return ESP_OK;
    }
    if (cli_in_repl_task_locked(svc)) {
        cli_lock_give(svc);
        return ESP_ERR_INVALID_STATE;
    }
    svc->repl_stopping = true;
    *out_repl = svc->repl;
    cli_lock_give(svc);
    return ESP_OK;
}

static esp_err_t cli_on_start(esp_service_t *base)
{
    esp_cli_service_t *svc = (esp_cli_service_t *)base;
    esp_err_t ret = cli_lock_take(svc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: mutex timeout");
        return ret;
    }
    if (svc->repl != NULL || svc->repl_starting || svc->repl_stopping) {
        cli_lock_give(svc);
        ESP_LOGE(TAG, "Start failed: REPL already started");
        return ESP_ERR_INVALID_STATE;
    }
    if (!cli_repl_owner_claim(svc)) {
        cli_lock_give(svc);
        return ESP_ERR_INVALID_STATE;
    }
    svc->repl_starting = true;
    cli_lock_give(svc);

    esp_console_repl_t *repl = NULL;
    /* max_cmdline_args is left at the IDF default (CLI_MAX_CMDLINE_ARGS); tool call rejects
     * lines that reach that limit instead of running with silently dropped arguments. */
    esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_cfg.prompt = svc->prompt ? svc->prompt : "cli>";
    repl_cfg.max_cmdline_length = svc->max_cmdline_length;
    repl_cfg.task_stack_size = svc->task_stack;
    repl_cfg.task_priority = svc->task_prio;

#if CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM
    esp_console_dev_uart_config_t uart_cfg = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ret = esp_console_new_repl_uart(&uart_cfg, &repl_cfg, &repl);
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t usbjtag_cfg =
        ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
#if CONFIG_IDF_TARGET_ESP32P4
    if (usb_serial_jtag_is_driver_installed()) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        /* On P4 the ROM can leave non-FIFO interrupts enabled. The console
         * driver only services FIFO events. Start with its interrupts masked
         * and let driver installation enable the sources it handles. */
        usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
        ret = esp_console_new_repl_usb_serial_jtag(&usbjtag_cfg, &repl_cfg, &repl);
    }
#else
    ret = esp_console_new_repl_usb_serial_jtag(&usbjtag_cfg, &repl_cfg, &repl);
#endif  /* CONFIG_IDF_TARGET_ESP32P4 */
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t cdc_cfg = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ret = esp_console_new_repl_usb_cdc(&cdc_cfg, &repl_cfg, &repl);
#else
    (void)cli_set_repl_state(svc, NULL, NULL, false);
    cli_repl_owner_release(svc);
    ESP_LOGE(TAG, "Start failed: no supported REPL backend enabled in sdkconfig");
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ESP_CONSOLE_UART_DEFAULT || CONFIG_ESP_CONSOLE_UART_CUSTOM */

    if (ret != ESP_OK) {
        (void)cli_set_repl_state(svc, NULL, NULL, false);
        cli_repl_owner_release(svc);
        ESP_LOGE(TAG, "Start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* Publish the REPL while still marked as starting: stop requests are rejected until start
     * completes, and static commands registered from other tasks from now on go straight to
     * esp_console under the lock, so a single registration pass below is enough. The REPL task
     * is looked up by the name esp_console gives it; the singleton above makes it unique. */
    TaskHandle_t repl_task = xTaskGetHandle(CLI_REPL_TASK_NAME);
    (void)cli_set_repl_state(svc, repl, repl_task, true);

    vTaskDelay(pdMS_TO_TICKS(CLI_STDIN_DRAIN_SETTLE_MS));
    cli_drain_console_input();

    const char *fail_op = NULL;

    ret = cli_register_core_commands(svc);
    if (ret != ESP_OK) {
        fail_op = "register core commands";
        goto cleanup;
    }

    ret = cli_register_static_commands(svc);
    if (ret != ESP_OK) {
        fail_op = "register static commands";
        goto cleanup;
    }

    cli_drain_console_input();
    ret = esp_console_start_repl(repl);
    if (ret != ESP_OK) {
        fail_op = "start REPL";
        goto cleanup;
    }

    (void)cli_set_repl_state(svc, repl, repl_task, false);

    ESP_LOGI(TAG, "Start 'esp_cli_service': REPL running");
    return ESP_OK;

cleanup:
    /* Mark the stop before esp_console_stop_repl(). A timed lock can fail and leave the flag
     * clear, and a concurrent static register would then touch the console being destroyed. */
    if (xSemaphoreTake(svc->lock, portMAX_DELAY) == pdTRUE) {
        svc->repl_stopping = true;
        xSemaphoreGive(svc->lock);
    }
    cli_finish_repl(svc, repl);
    ESP_LOGE(TAG, "Start failed: %s, %s", fail_op, esp_err_to_name(ret));
    return ret;
}

static esp_err_t cli_on_stop(esp_service_t *base)
{
    esp_cli_service_t *svc = (esp_cli_service_t *)base;
    esp_console_repl_t *repl = NULL;
    esp_err_t ret = cli_begin_stop(svc, &repl);
    if (ret != ESP_OK || repl == NULL) {
        return ret;
    }

    cli_finish_repl(svc, repl);
    ESP_LOGI(TAG, "Stop 'esp_cli_service': REPL stopped");
    return ESP_OK;
}

static esp_err_t cli_on_deinit(esp_service_t *base)
{
    esp_cli_service_t *svc = (esp_cli_service_t *)base;

    size_t tracked_count = adf_vec_size(&svc->tracked);
    for (size_t i = 0; i < tracked_count; i++) {
        cli_free_tracked_entry(ADF_VEC_AT(tracked_service_entry_t, &svc->tracked, i));
    }

    size_t static_count = adf_vec_size(&svc->static_cmds);
    for (size_t i = 0; i < static_count; i++) {
        cli_free_static_cmd_entry(ADF_VEC_AT(static_cmd_entry_t, &svc->static_cmds, i));
    }

    adf_vec_destroy(&svc->tracked);
    adf_vec_destroy(&svc->static_cmds);

    if (svc->lock != NULL) {
        vSemaphoreDelete(svc->lock);
        svc->lock = NULL;
    }

    adf_free(svc->prompt);
    svc->prompt = NULL;
    return ESP_OK;
}

int cli_tracked_index_by_name_locked(const esp_cli_service_t *svc, const char *name)
{
    if (svc == NULL || name == NULL) {
        return -1;
    }
    size_t tracked_count = adf_vec_size(&svc->tracked);
    for (size_t i = 0; i < tracked_count; i++) {
        tracked_service_entry_t *entry = ADF_VEC_AT(tracked_service_entry_t, &svc->tracked, i);
        if (entry->name != NULL && strcmp(entry->name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

esp_err_t esp_cli_service_create(const esp_cli_service_config_t *cfg, esp_cli_service_t **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (cfg == NULL || out == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg or out is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (cfg->struct_size != sizeof(esp_cli_service_config_t)) {
        ESP_LOGE(TAG, "Create failed: struct_size mismatch (got %u, expected %u)",
                 (unsigned)cfg->struct_size, (unsigned)sizeof(esp_cli_service_config_t));
        return ESP_ERR_INVALID_ARG;
    }

    if (cfg->reserved[0] != 0 || cfg->reserved[1] != 0) {
        ESP_LOGE(TAG, "Create failed: reserved fields must be zero");
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t max_cmdline = cfg->max_cmdline_length ? cfg->max_cmdline_length : 256;
    uint32_t task_stack = cfg->task_stack ? cfg->task_stack : 4096;
    uint32_t task_prio = cfg->task_prio ? cfg->task_prio : 2;

    if (max_cmdline < ESP_CLI_SERVICE_MAX_CMDLINE_LENGTH_MIN ||
        max_cmdline > ESP_CLI_SERVICE_MAX_CMDLINE_LENGTH_MAX) {
        ESP_LOGE(TAG, "Create failed: max_cmdline_length out of range (%u)", (unsigned)max_cmdline);
        return ESP_ERR_INVALID_ARG;
    }
    if (task_stack < ESP_CLI_SERVICE_TASK_STACK_MIN || task_stack > ESP_CLI_SERVICE_TASK_STACK_MAX) {
        ESP_LOGE(TAG, "Create failed: task_stack out of range (%lu)", (unsigned long)task_stack);
        return ESP_ERR_INVALID_ARG;
    }
    if (task_prio < ESP_CLI_SERVICE_TASK_PRIO_MIN || task_prio >= (uint32_t)configMAX_PRIORITIES) {
        ESP_LOGE(TAG, "Create failed: task_prio out of range (%lu)", (unsigned long)task_prio);
        return ESP_ERR_INVALID_ARG;
    }

    esp_cli_service_t *svc = adf_calloc(1, sizeof(*svc));
    if (svc == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for service object");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = ESP_OK;
    svc->lock = xSemaphoreCreateMutex();
    if (svc->lock == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for mutex");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }

    svc->prompt = cli_dup_or_null(cli_token_is_empty(cfg->prompt) ? "cli>" : cfg->prompt);
    if (svc->prompt == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for prompt copy");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }

    svc->max_cmdline_length = max_cmdline;
    svc->task_stack = task_stack;
    svc->task_prio = task_prio;
    svc->manager = cfg->manager;

    int vec_ret = adf_vec_init(&svc->tracked, sizeof(tracked_service_entry_t), 0);
    if (vec_ret != ADF_VEC_OK) {
        ret = cli_vec_err_to_esp_err(vec_ret);
        ESP_LOGE(TAG, "Create failed: init tracked list, %s", esp_err_to_name(ret));
        goto fail;
    }

    vec_ret = adf_vec_init(&svc->static_cmds, sizeof(static_cmd_entry_t), 0);
    if (vec_ret != ADF_VEC_OK) {
        ret = cli_vec_err_to_esp_err(vec_ret);
        ESP_LOGE(TAG, "Create failed: init static command list, %s", esp_err_to_name(ret));
        goto fail;
    }

    ret = cli_register_default_static_commands(svc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create failed: register default static commands, %s", esp_err_to_name(ret));
        goto fail;
    }

    esp_service_config_t base_cfg = cfg->base_cfg;
    if (cli_token_is_empty(base_cfg.name)) {
        base_cfg.name = "esp_cli_service";
    }

    ret = esp_service_init(&svc->base, &base_cfg, &s_cli_ops);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create failed: esp_service_init, %s", esp_err_to_name(ret));
        goto fail;
    }

    *out = svc;
    return ESP_OK;

fail:
    (void)cli_on_deinit(&svc->base);
    adf_free(svc);
    return ret;
}

esp_err_t esp_cli_service_destroy(esp_cli_service_t *svc)
{
    if (svc == NULL) {
        ESP_LOGE(TAG, "Destroy failed: svc is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (svc->lock != NULL && xSemaphoreTake(svc->lock, portMAX_DELAY) == pdTRUE) {
        bool in_repl_task = cli_in_repl_task_locked(svc);
        xSemaphoreGive(svc->lock);
        if (in_repl_task) {
            /* Stopping the REPL from its own task would block forever and then free the
             * context of the command that is still executing. */
            return ESP_ERR_INVALID_STATE;
        }
    }

    esp_err_t ret = esp_service_deinit(&svc->base);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Destroy 'esp_cli_service': esp_service_deinit returned %s", esp_err_to_name(ret));
        return ret;
    }
    cli_repl_owner_release(svc);
    adf_free(svc);
    return ESP_OK;
}

esp_err_t esp_cli_service_bind_manager(esp_cli_service_t *svc, esp_service_manager_t *mgr)
{
    if (svc == NULL) {
        ESP_LOGE(TAG, "Bind manager failed: svc is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = cli_lock_take(svc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Bind manager failed: mutex timeout");
        return ret;
    }

    svc->manager = mgr;
    cli_lock_give(svc);
    return ESP_OK;
}

esp_err_t esp_cli_service_track_service(esp_cli_service_t *svc, esp_service_t *service, const char *category)
{
    if (svc == NULL || service == NULL) {
        ESP_LOGE(TAG, "Track service failed: svc or service is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    const char *name = NULL;
    esp_err_t ret = esp_service_get_name(service, &name);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Track service failed: esp_service_get_name, %s", esp_err_to_name(ret));
        return ret;
    }
    if (cli_token_is_empty(name)) {
        ESP_LOGE(TAG, "Track service failed: service name is empty");
        return ESP_ERR_INVALID_ARG;
    }

    char *name_copy = cli_dup_or_null(name);
    char *category_copy = cli_dup_or_empty(category);
    if (name_copy == NULL || category_copy == NULL) {
        adf_free(name_copy);
        adf_free(category_copy);
        ESP_LOGE(TAG, "Track service failed: no memory for name or category copy");
        return ESP_ERR_NO_MEM;
    }

    ret = cli_lock_take(svc);
    if (ret != ESP_OK) {
        adf_free(name_copy);
        adf_free(category_copy);
        ESP_LOGE(TAG, "Track service failed: mutex timeout");
        return ret;
    }

    int idx = cli_tracked_index_by_name_locked(svc, name_copy);
    if (idx >= 0) {
        tracked_service_entry_t *entry = ADF_VEC_AT(tracked_service_entry_t, &svc->tracked, (size_t)idx);
        adf_free(entry->category);
        entry->category = category_copy;
        /* Borrowed pointer; see the lifetime contract of esp_cli_service_track_service(). */
        entry->service = service;
        adf_free(name_copy);
        cli_lock_give(svc);
        return ESP_OK;
    }

    tracked_service_entry_t entry = {
        .name = name_copy,
        .category = category_copy,
        .service = service,
    };
    int vec_ret = adf_vec_push(&svc->tracked, &entry);
    cli_lock_give(svc);

    if (vec_ret != ADF_VEC_OK) {
        adf_free(name_copy);
        adf_free(category_copy);
        ret = cli_vec_err_to_esp_err(vec_ret);
        ESP_LOGE(TAG, "Track service failed: push tracked entry, %s", esp_err_to_name(ret));
        return ret;
    }

    return ESP_OK;
}

esp_err_t esp_cli_service_untrack_service(esp_cli_service_t *svc, const char *name)
{
    if (svc == NULL || cli_token_is_empty(name)) {
        ESP_LOGE(TAG, "Untrack service failed: svc is NULL or name is empty");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = cli_lock_take(svc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Untrack service failed: mutex timeout");
        return ret;
    }

    int idx = cli_tracked_index_by_name_locked(svc, name);
    if (idx < 0) {
        cli_lock_give(svc);
        ESP_LOGE(TAG, "Untrack service failed: '%s' not in tracked list", name);
        return ESP_ERR_NOT_FOUND;
    }

    tracked_service_entry_t *entry = ADF_VEC_AT(tracked_service_entry_t, &svc->tracked, (size_t)idx);
    cli_free_tracked_entry(entry);

    int vec_ret = adf_vec_remove(&svc->tracked, (size_t)idx);
    cli_lock_give(svc);

    if (vec_ret != ADF_VEC_OK) {
        ret = cli_vec_err_to_esp_err(vec_ret);
        ESP_LOGE(TAG, "Untrack service failed: remove from list, %s", esp_err_to_name(ret));
        return ret;
    }

    return ESP_OK;
}
