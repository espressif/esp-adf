/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_ambient_led.h"
#include "esp_err.h"

#include "led_vision_web.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Allocate the pipeline and initialize board hardware, capture, and processing
 *
 *         The application owns one opaque context for its physical camera and LED strip.
 *         An occupied handle slot is rejected until close has released it.
 *         open/run/close must be serialized by the application control task. All
 *         direct runtime API users must finish before close; the application stops
 *         HTTP and joins its requests first. Processor/camera init/deinit are pipeline-private
 *         lifecycle operations. Runtime control APIs use their own locks.
 *
 * @param[in,out]  sys  Owned handle slot, initially NULL; receives the pipeline context
 *
 * @return
 *       - ESP_OK                 Pipeline resources initialized
 *       - ESP_ERR_INVALID_ARG    NULL handle slot or invalid startup geometry
 *       - ESP_ERR_INVALID_STATE  Handle slot occupied or Board Manager returned no strip handle/configuration
 *       - ESP_ERR_NO_MEM         Context, buffer, or synchronization allocation failed
 *       - ESP_ERR_INVALID_SIZE   Invalid calibration dimensions, default ROI count or strip capacity
 *       - ESP_FAIL               Capture setup or source opening failed
 *       - ESP_ERR_TIMEOUT        Startup sensor register lock timed out
 *
 * @note  Board Manager initialization/configuration and GPIO setup errors are
 *         propagated unchanged. LED buffers are allocated for the effective driver capacity.
 * @note  Setup failures attempt close and preserve the original startup error.
 *         If *sys remains non-NULL, rollback could not finish; retain the handle and retry close.
 */
esp_err_t led_vision_pipeline_open(led_vision_sys_t **sys);

/**
 * @brief  Start camera-to-LED processing and LED refresh tasks
 *
 * @param[in,out]  sys  Initialized shared runtime context
 *
 * @return
 *       - ESP_OK                 Pipeline tasks started
 *       - ESP_ERR_INVALID_ARG    sys is NULL
 *       - ESP_ERR_INVALID_STATE  Context is not open or is already running/closing
 *       - ESP_ERR_NO_MEM         Capture/task allocation failed
 *       - ESP_FAIL               Capture startup failed
 *
 * @note  Startup failures retain the owned context, including any partially started tasks.
 *         The caller must stop HTTP users and call close to release it; run never frees sys.
 */
esp_err_t led_vision_pipeline_run(led_vision_sys_t *sys);

/**
 * @brief  Start the configuration HTTP server for the running pipeline
 * @param[in,out]  sys   Borrowed pipeline context, valid until HTTP stop succeeds
 * @param[in,out]  http  Application-owned HTTP context created by led_vision_web_create()
 * @return
 *       - ESP_OK                        HTTP configuration server started
 *       - ESP_ERR_INVALID_ARG           A required argument or HTTP socket limit is invalid
 *       - ESP_ERR_INVALID_STATE         Pipeline unavailable, server running, or lifecycle operation in progress
 *       - ESP_ERR_HTTPD_ALLOC_MEM       Server or handler allocation failed
 *       - ESP_ERR_HTTPD_TASK            HTTP server task creation failed
 *       - ESP_FAIL                      HTTP socket startup failed
 *       - ESP_ERR_HTTPD_HANDLERS_FULL   HTTP handler table is full
 *       - ESP_ERR_HTTPD_HANDLER_EXISTS  A route is already registered
 *
 * @note  HTTP server and route errors are propagated; see led_vision_web_start().
 * @note  Called once by app_main. Stop/delete HTTP before closing its borrowed pipeline.
 *         Stopping HTTP alone leaves the camera and LED tasks running.
 */
esp_err_t led_vision_pipeline_start_http(led_vision_sys_t *sys, led_vision_web_handle_t http);

/**
 * @brief  Stop processing tasks and free pipeline resources
 *
 *         The application must stop HTTP and all direct API users first. A timeout retains owned
 *         resources and the context for a retry; no in-use strip handle is deleted.
 *         Do not discard the handle or reopen the example until close succeeds.
 *
 * @param[in,out]  sys  Owned handle slot; set to NULL only after successful release
 * @return
 *       - ESP_OK                 All owned resources released, including an already NULL handle
 *       - ESP_ERR_INVALID_ARG    Handle slot is NULL
 *       - ESP_ERR_INVALID_STATE  A close is already in progress
 *       - ESP_ERR_TIMEOUT        A processing task failed to stop
 *
 * @note  Board shutdown errors are propagated unchanged. Failed resources
 *         remain owned and the caller may retry close.
 */
esp_err_t led_vision_pipeline_close(led_vision_sys_t **sys);

/**
 * @brief  Replace the active esp_ambient_led configuration as one complete update
 *
 *         One updater builds and swaps the replacement at a time. A concurrent
 *         update returns ESP_ERR_TIMEOUT immediately. Camera processing continues
 *         during preparation; only the active processor swap requires its lock.
 *         Strips with fewer than eight ICs use two sampling zones per edge.
 *         The first frame processed with the new configuration supplies its LED colors.
 *
 * @param[in,out]  sys  Shared runtime context
 * @param[in]      cfg  Complete replacement configuration
 *
 * @return
 *       - ESP_OK                 Configuration replaced
 *       - ESP_ERR_INVALID_ARG    A required argument is invalid
 *       - ESP_ERR_INVALID_STATE  Context is not open, running, or is closing
 *       - ESP_ERR_INVALID_SIZE   ROI count does not fit the strip
 *       - ESP_ERR_NO_MEM         Replacement buffers or algorithm could not be allocated
 *       - ESP_ERR_TIMEOUT        Another update is in progress or the processor lock timed out
 *       - ESP_FAIL               Unexpected algorithm initialization failure
 */
esp_err_t led_vision_pipeline_apply_cfg(led_vision_sys_t *sys, const esp_ambient_led_cfg_t *cfg);

/**
 * @brief  Copy one JPEG frame from the on-demand capture sink
 *
 *         A snapshot-specific mutex serializes JPEG requests independently of
 *         algorithm updates. RGB565 processing continues while the JPEG sink handles one frame.
 *         The capture frame is returned before this function returns. The caller owns a PSRAM copy and
 *         must release it with led_vision_pipeline_snapshot_release().
 *
 * @param[in]   sys         Shared runtime context
 * @param[out]  snapshot    Copied frame descriptor and release token
 * @param[in]   timeout_ms  Maximum wait time for a frame
 *
 * @return
 *       - ESP_OK                 Snapshot copied
 *       - ESP_ERR_INVALID_ARG    NULL argument or zero timeout
 *       - ESP_ERR_INVALID_STATE  Pipeline is not running or is closing
 *       - ESP_ERR_NO_MEM         JPEG copy allocation failed
 *       - ESP_ERR_TIMEOUT        Snapshot mutex or JPEG frame wait timed out
 *       - ESP_ERR_INVALID_SIZE   Capture supplied an incomplete frame
 *       - ESP_FAIL               Capture acquire/release failed
 */
esp_err_t led_vision_pipeline_snapshot_acquire(led_vision_sys_t *sys,
                                               led_vision_snapshot_t *snapshot,
                                               uint32_t timeout_ms);

/**
 * @brief  Release a frame copy created by led_vision_pipeline_snapshot_acquire()
 *
 * @param[in]  sys       Shared runtime context
 * @param[in]  snapshot  Copied frame descriptor and release token
 */
void led_vision_pipeline_snapshot_release(led_vision_sys_t *sys, led_vision_snapshot_t *snapshot);

/**
 * @brief  Copy the most recent RGB command accepted by WS2811 refresh
 *
 * @param[in]   sys        Shared runtime context
 * @param[out]  out_rgb    Destination RGB byte array
 * @param[in]   capacity   Size of out_rgb in bytes
 * @param[out]  led_count  Number of LEDs represented by out_rgb
 * @param[out]  frame_seq  Sequence number of the published LED command
 *
 * @return
 *       - ESP_OK                 LED state copied
 *       - ESP_ERR_INVALID_ARG    A required argument is invalid
 *       - ESP_ERR_INVALID_SIZE   The output buffer is too small
 *       - ESP_ERR_INVALID_STATE  Pipeline is unavailable or has no successfully transmitted frame
 *       - ESP_ERR_TIMEOUT        LED-state mutex could not be acquired within 200 ms
 */
esp_err_t led_vision_pipeline_get_led_state(led_vision_sys_t *sys, uint8_t *out_rgb,
                                            size_t capacity, int *led_count,
                                            uint32_t *frame_seq);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
