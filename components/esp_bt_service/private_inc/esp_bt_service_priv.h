/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_timer.h"

#include "esp_bt_hub.h"
#include "esp_bt_hub_classic.h"
#include "esp_bt_hub_le.h"

#include "esp_bt_service.h"
#include "esp_bt_service_err.h"
#include "esp_bt_service_ops.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_BT_SERVICE_MSG_DATA_MAX  192   /*!< Bytes a module may queue for one event */
#define BT_SERVICE_MSG_CORE          0xFE  /*!< Module field of a message raised by the core itself */
#define BT_SERVICE_MSG_FLUSH         0xFD  /*!< Module field of the message that reports the queue as drained */

/**
 * @brief  Receives every service event that was published
 *
 *         Runs on the task that published the event, which is the service event task.
 *
 * @param[in]  service  Service handle
 * @param[in]  event    Service event
 * @param[in]  payload  Payload that was published
 * @param[in]  size     Size of the payload in bytes
 */
typedef void (*bt_service_event_observer_t)(esp_bt_service_t *service, uint16_t event, const void *payload,
                                            size_t size);

#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
/**
 * @brief  Attach the event journal of the MCP tools to a new service
 *
 *         Without the journal esp_bt_service_get_events returns no events.
 *
 * @param[in]  service  Service handle
 */
void bt_service_mcp_init(esp_bt_service_t *service);

/**
 * @brief  Release the event journal of the MCP tools
 *
 * @param[in]  service  Service handle
 */
void bt_service_mcp_deinit(esp_bt_service_t *service);
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */

/**
 * @brief  Core events carried by the event queue
 *
 *         RESULT events carry a payload. DONE events are signals: the sender also
 *         sets that bit in `core_signals` so a full queue does not drop the end.
 *         Classic events come first, then LE events; each side is RESULT then DONE.
 *         BT_SERVICE_CORE_WAKE has no payload. It only wakes the event task after
 *         an explicit stop has been linked, so the stop is published in order.
 *         Values stay within 8 bits for `core_signals`.
 */
typedef enum {
    BT_SERVICE_CORE_CLASSIC_RESULT = 0,  /*!< One Classic inquiry result with its discovery generation */
    BT_SERVICE_CORE_CLASSIC_DONE,        /*!< Inquiry ended by itself; data is the discovery generation */
    BT_SERVICE_CORE_LE_RESULT,           /*!< One LE advertising report; data is bt_service_le_report_t */
    BT_SERVICE_CORE_LE_DONE,             /*!< Scan ended by itself; data is the discovery generation */
    BT_SERVICE_CORE_WAKE,                /*!< Wake the event task; explicit stops are published from the side list */
} bt_service_core_event_t;

/**
 * @brief  One Classic inquiry result, the same on every host
 */
typedef struct {
    uint8_t   addr[6];                                /*!< Peer address, most significant byte first */
    char      name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];  /*!< Device name, empty when the result carries none */
    uint32_t  cod;                                    /*!< Class of device when `has_cod` is true */
    int8_t    rssi;                                   /*!< RSSI in dBm when `has_rssi` is true */
    bool      has_cod;                                /*!< True when the class of device was present */
    bool      has_rssi;                               /*!< True when the RSSI was present */
} bt_service_inquiry_result_t;

/**
 * @brief  What a native GAP event means for the discovery
 */
typedef enum {
    BT_SERVICE_GAP_IGNORED = 0,  /*!< Not an event of the discovery */
    BT_SERVICE_GAP_REPORT,       /*!< One device report; `out` is filled */
    BT_SERVICE_GAP_ENDED,        /*!< The stack ended the inquiry by itself */
} bt_service_gap_result_t;

/**
 * @brief  LE advertising report copied in the GAP callback
 */
typedef struct {
    uint32_t  gen;                                     /*!< Discovery generation that queued this report */
    uint8_t   addr[6];                                 /*!< On-air byte order */
    uint8_t   addr_type;                               /*!< Hub address type */
    int32_t   rssi;                                    /*!< Signal strength in dBm */
    uint16_t  data_len;                                /*!< Bytes of advertising data that were copied */
    uint8_t   data[ESP_BT_SERVICE_MSG_DATA_MAX - 20];  /*!< Advertising data, truncated to fit */
} bt_service_le_report_t;

/**
 * @brief  Modules in start order; stop and deinit walk the list backwards
 *
 *         The public esp_bt_service_module_t reports module `id` as `1UL << id`.
 */
typedef enum {
    BT_SERVICE_MODULE_AUDIO = 0,
    BT_SERVICE_MODULE_PAN,
    BT_SERVICE_MODULE_COUNT,
} bt_service_module_id_t;

/**
 * @brief  Item of the event queue: one module event with its copied payload
 */
typedef struct {
    uint8_t   module;                             /*!< bt_service_module_id_t */
    uint8_t   event;                              /*!< Event number as the module's source reports it */
    uint16_t  size;                               /*!< Valid bytes of data */
    uint8_t   data[ESP_BT_SERVICE_MSG_DATA_MAX];  /*!< Payload copied on the producer's task */
} bt_service_msg_t;

/**
 * @brief  Turn one queued module event into service events
 *
 *         Runs on the service event task.
 *
 * @param[in]  service  Service handle
 * @param[in]  ctx      Module state
 * @param[in]  event    Event number as the module's source reports it
 * @param[in]  data     Payload copied when the event was queued
 * @param[in]  size     Valid bytes of data
 */
typedef void (*bt_service_module_dispatch_t)(esp_bt_service_t *service, void *ctx, uint8_t event,
                                             const uint8_t *data, uint16_t size);

/**
 * @brief  Module interface; the core owns the lifecycle and the event task
 *
 *         `init` and `deinit` run at create and destroy, everything else in between.
 *         A failed `stop` keeps the module up: the core leaves the hub alone and
 *         calls `stop` again on the next stop or destroy.
 */
typedef struct {
    const char *name;                                                               /*!< Short name used in logs */
    esp_err_t (*init)(esp_bt_service_t *service, void **out_ctx);                   /*!< Allocate the module state */
    void (*deinit)(void *ctx);                                                      /*!< Free the module state */
    esp_err_t (*start)(void *ctx);                                                  /*!< Bring the module up once the hub runs */
    esp_err_t (*stop)(void *ctx);                                                   /*!< Bring the module down before the hub stops */
    bool (*is_up)(void *ctx);                                                       /*!< Module is started and has to be stopped */
    bool (*uses_classic)(void *ctx);                                                /*!< Module needs the Classic scan mode */
    esp_err_t (*apply_visibility)(void *ctx, bool connectable, bool discoverable);  /*!< Visibility the module owns */
    void (*reset)(void *ctx);                                                       /*!< Forget tracked state before the event task starts */
    bt_service_module_dispatch_t  dispatch;                                         /*!< Turns queued module events into service events */
    const char *(*event_to_name)(uint16_t event);                                   /*!< Name of one of the module's service events, NULL for others */
    esp_err_t (*get_provider)(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                              esp_media_provider_t *out_provider);  /*!< Provider of a source stream of the module */
    esp_err_t (*set_request)(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                             const esp_media_service_request_t *request);  /*!< Link request of the sink of a stream of the module */
    esp_err_t (*set_provider)(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                              const esp_media_provider_t *provider);  /*!< Provider of the sink of a stream of the module */
    esp_err_t (*get_request)(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                             esp_media_service_request_t *request);  /*!< Link request of a stream of the module */
} bt_service_module_ops_t;

/**
 * @brief  A module bound to a service instance
 */
typedef struct {
    const bt_service_module_ops_t *ops;  /*!< NULL when the module is not built in */
    void                          *ctx;  /*!< State allocated by the module */
} bt_service_module_slot_t;

/**
 * @brief  Operations backed by esp_bt_hub
 */
typedef struct {
    esp_err_t (*hub_init)(const esp_bt_hub_config_t *config);
    esp_err_t (*hub_start)(void);
    esp_err_t (*hub_stop)(void);
    esp_err_t (*hub_deinit)(void);
    esp_err_t (*hub_state_get)(esp_bt_hub_state_t *out_state);
    esp_err_t (*hub_is_initialized)(bool *out_initialized);
    esp_err_t (*client_open)(const char *name, esp_bt_hub_client_handle_t *out_client);
    esp_err_t (*client_close)(esp_bt_hub_client_handle_t client);
    esp_err_t (*classic_scan_mode_set)(esp_bt_hub_client_handle_t client, bool connectable,
                                       esp_bt_hub_discoverable_t discoverable);
    bool (*classic_discovery_supported)(void);
    bool (*le_scan_supported)(void);
    esp_err_t (*gap_subscribe)(esp_bt_hub_gap_domain_t domain, esp_bt_hub_gap_cb_t callback, void *user_ctx,
                               esp_bt_hub_gap_sub_handle_t *out_sub);
    esp_err_t (*gap_unsubscribe)(esp_bt_hub_gap_sub_handle_t sub);
    bt_service_gap_result_t (*classic_gap_result)(uint32_t event, const void *param, bt_service_inquiry_result_t *out);
    esp_err_t (*adv_report_parse)(uint32_t event, const void *param, esp_bt_hub_le_adv_report_t *out);
    esp_err_t (*classic_discovery_start)(esp_bt_hub_client_handle_t client, uint8_t inquiry_len,
                                         esp_bt_hub_discovery_handle_t *out_discovery);
    esp_err_t (*classic_discovery_stop)(esp_bt_hub_discovery_handle_t discovery);
    esp_err_t (*le_scan_acquire)(esp_bt_hub_client_handle_t client, esp_bt_hub_le_scan_handle_t *out_scan);
    esp_err_t (*le_ext_scan_start)(esp_bt_hub_le_scan_handle_t scan, const esp_bt_hub_le_ext_scan_params_t *params);
    esp_err_t (*le_ext_scan_stop)(esp_bt_hub_le_scan_handle_t scan);
    esp_err_t (*le_scan_release)(esp_bt_hub_le_scan_handle_t scan);
} bt_service_backend_t;

/**
 * @brief  One entry of the device table
 */
typedef struct {
    esp_bt_service_device_info_t  info;          /*!< Reported by esp_bt_service_get_devices() */
    int64_t                       seen_ms;       /*!< Last report; decides which entry is dropped when the table is full */
    uint32_t                      roles;         /*!< Connected Classic roles, as reported by the audio module */
    bool                          le_connected;  /*!< An LE link of this device is up, as reported by the audio module */
    uint8_t                       reported;      /*!< ESP_BT_SERVICE_TECH_* bits the device was already announced with in this run */
} bt_service_device_t;

/**
 * @brief  Explicit discovery stop waiting to be published on the event task
 */
typedef struct bt_service_stop_note bt_service_stop_note_t;

/**
 * @brief  Bluetooth service object
 */
struct esp_bt_service {
    esp_media_service_t            media;                               /*!< Embedded media service */
    esp_bt_service_host_mode_t     host_mode;                           /*!< Owner of the hub lifecycle */
    esp_bt_hub_config_t            hub_config;                          /*!< Hub configuration copied at create */
#if SOC_BLE_ISO_SUPPORTED
    esp_bt_ctrl_le_iso_config_t    ble_iso_config;                      /*!< Owned copy of the BLE ISO configuration */
#endif                                                                  /* SOC_BLE_ISO_SUPPORTED */
    esp_bt_service_setup_t         setup;                               /*!< Guarded by lock */
    const bt_service_backend_t    *backend;                             /*!< Operations backed by esp_bt_hub */
    SemaphoreHandle_t              lock;                                /*!< Guards setup, discovery and the devices */
    SemaphoreHandle_t              disc_lock;                           /*!< Serializes discovery; taken before lock */
    QueueHandle_t                  queue;                               /*!< Queue read by the event task */
    SemaphoreHandle_t              evt_done;                            /*!< Given when the event task has exited */
    SemaphoreHandle_t              flush_done;                          /*!< Signaled when an event flush completes */
    SemaphoreHandle_t              flush_lock;                          /*!< Serializes callers of event flush */
    _Atomic uint32_t               flush_seq;                           /*!< Sequence of the latest flush request */
    _Atomic uint32_t               flush_ack;                           /*!< Sequence of the latest completed flush */
    TaskHandle_t                   evt_task;                            /*!< Handle of the service event task */
    esp_bt_hub_client_handle_t     client;                              /*!< Hub client opened by this service */
    esp_bt_hub_gap_sub_handle_t    classic_sub;                         /*!< Classic GAP event subscription */
    esp_bt_hub_gap_sub_handle_t    le_sub;                              /*!< LE GAP event subscription */
    esp_bt_hub_le_scan_handle_t    le_scan;                             /*!< LE scan lease; NULL when none is held */
    esp_timer_handle_t             classic_timer;                       /*!< Timer that ends Classic discovery */
    esp_timer_handle_t             le_timer;                            /*!< Timer that ends LE discovery */
    esp_bt_service_tech_t          discovering;                         /*!< Guarded by lock */
    bt_service_device_t            device[ESP_BT_SERVICE_MAX_DEVICES];  /*!< Guarded by lock, filled by event task */
    bt_service_module_slot_t       module[BT_SERVICE_MODULE_COUNT];     /*!< Built-in modules in start order */
    _Atomic uint8_t                core_signals;                        /*!< Core events raised but maybe not queued */
    bt_service_event_observer_t    observe;                             /*!< MCP event journal; NULL if there is none */
    _Atomic bool                   starting;                            /*!< True while start is in progress */
    _Atomic bool                   hub_inited_here;                     /*!< Hub was initialized by this service */
    _Atomic bool                   hub_init_pending;                    /*!< Hub init started here awaiting cleanup */
    _Atomic bool                   hub_started_here;                    /*!< Hub was started by this service */
    _Atomic bool                   hub_start_pending;                   /*!< Hub start started here awaiting cleanup */
    _Atomic uint32_t               dropped_events;                      /*!< Events dropped when the queue is full */
    esp_bt_hub_discovery_handle_t  classic_discovery;                   /*!< Classic inquiry lease; NULL if none */
    _Atomic uint32_t               classic_disc_gen;                    /*!< Generation of the Classic discovery */
    _Atomic uint32_t               le_disc_gen;                         /*!< Generation of the LE discovery */
    _Atomic uint32_t               classic_done_gen;                    /*!< Pending Classic DONE signal generation */
    _Atomic uint32_t               le_done_gen;                         /*!< Pending LE DONE signal generation */
    bt_service_stop_note_t        *stop_note_head;                      /*!< Oldest explicit stop still unpublished */
    bt_service_stop_note_t        *stop_note_tail;                      /*!< Newest explicit stop still unpublished */
#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    void                          *mcp;                                 /*!< bt_service_mcp_t; NULL if create failed */
#endif                                                                  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */
};

extern const bt_service_module_ops_t esp_bt_service_audio_module;
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
extern const bt_service_module_ops_t esp_bt_service_pan_module;
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

/**
 * @brief  Service name as the event domain uses it
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - Name  of the service, never NULL
 */
const char *bt_service_name(const esp_bt_service_t *service);

/**
 * @brief  Tell whether any built-in module needs the Classic scan mode
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - true   At least one module uses Classic
 *       - false  No module uses Classic
 */
bool bt_service_modules_use_classic(esp_bt_service_t *service);

/**
 * @brief  Make every module forget what it tracked in an earlier run
 *
 *         Called once the event queue is drained and before the event task starts.
 *
 * @param[in]  service  Service handle
 */
void bt_service_modules_reset(esp_bt_service_t *service);

/**
 * @brief  Queue one module event for the event task
 *
 *         Runs on the task that raised the event and never blocks. When the
 *         queue is full the event is dropped and counted.
 *
 * @param[in]  service  Service handle
 * @param[in]  module   Module that raised the event
 * @param[in]  event    Event number as the module's source reports it
 * @param[in]  data     Payload to copy; NULL queues the event without one
 * @param[in]  size     Bytes to copy, at most ESP_BT_SERVICE_MSG_DATA_MAX
 *
 * @return
 *       - true   Event is queued
 *       - false  Queue is full, or the payload does not fit
 */
bool bt_service_post(esp_bt_service_t *service, uint8_t module, uint8_t event, const void *data, size_t size);

/**
 * @brief  Copy a payload and publish it as a service event
 *
 *         The copy is released by the event hub once every subscriber is done.
 *         A failure is logged as a warning.
 *
 * @param[in]  service  Service handle
 * @param[in]  event    Service event
 * @param[in]  payload  Payload to copy
 * @param[in]  size     Size of the payload in bytes
 *
 * @return
 *       - ESP_OK          Event is published
 *       - ESP_ERR_NO_MEM  Payload copy failed
 *       - Others          Error returned by esp_service_publish_event()
 */
esp_err_t bt_service_publish(esp_bt_service_t *service, uint16_t event, const void *payload, size_t size);

/**
 * @brief  Bring the hub to RUNNING
 *
 *         In OWNED mode the hub is initialized and started as needed and what was
 *         done here is remembered for bt_service_host_teardown(). In EXTERNAL mode
 *         the hub must already be running.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Hub is running
 *       - ESP_ERR_INVALID_STATE  EXTERNAL mode and the hub is not running, or OWNED mode in FAULT/transitional state
 *       - Others                 Error returned by the hub
 */
esp_err_t bt_service_host_bringup(esp_bt_service_t *service);

/**
 * @brief  Open the service's hub client
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK  Client is open
 *       - Others  Error returned by the hub
 */
esp_err_t bt_service_host_open_client(esp_bt_service_t *service);

/**
 * @brief  Vote for the Classic scan mode for the given visibility
 *
 *         The scan mode is voted through the service's client only when a module
 *         needs Classic.
 *
 * @param[in]  service       Service handle
 * @param[in]  connectable   Accept incoming connections
 * @param[in]  discoverable  Be discoverable by remote devices
 *
 * @return
 *       - ESP_OK  Visibility is applied
 *       - Others  Error returned by the hub
 */
esp_err_t bt_service_host_set_visibility(esp_bt_service_t *service, bool connectable, bool discoverable);

/**
 * @brief  Vote for the Classic scan mode using the visibility of the setup
 *
 *         The scan mode is voted through the service's client only when a module
 *         needs Classic.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK  Visibility is applied
 *       - Others  Error returned by the hub
 */
esp_err_t bt_service_host_apply_visibility(esp_bt_service_t *service);

/**
 * @brief  Close the hub client and undo what bt_service_host_bringup() did
 *
 *         Every step is retried on the next call when it fails, without repeating
 *         the steps that already succeeded.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK  Hub client is closed and the hub is back to its owner
 *       - Others  Error returned by the hub
 */
esp_err_t bt_service_host_teardown(esp_bt_service_t *service);

/**
 * @brief  Create the event queue and the completion semaphore
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK          On success
 *       - ESP_ERR_NO_MEM  Allocation failed; nothing is left behind
 */
esp_err_t bt_service_event_init(esp_bt_service_t *service);

/**
 * @brief  Start the event task after draining what a previous run left behind
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Task is running
 *       - ESP_ERR_INVALID_STATE  Not initialized or already running
 *       - ESP_ERR_NO_MEM         Task could not be created
 */
esp_err_t bt_service_event_start(esp_bt_service_t *service);

/**
 * @brief  Stop the event task once the events already queued are delivered
 *
 *         No-op when the task is not running.
 *
 * @param[in]  service  Service handle
 */
void bt_service_event_stop(esp_bt_service_t *service);

/**
 * @brief  Wait until the event task has handled every message queued before this call
 *
 *         The events of those messages are published as usual.
 *
 * @param[in]  service     Service handle
 * @param[in]  timeout_ms  How long to wait
 *
 * @return
 *       - ESP_OK           The queue was drained, or the task is not running
 *       - ESP_ERR_TIMEOUT  The event task did not reach the flush message; a handler may be blocked
 */
esp_err_t bt_service_event_flush(esp_bt_service_t *service, uint32_t timeout_ms);

/**
 * @brief  Release the event queue and the completion semaphore
 *
 * @param[in]  service  Service handle
 */
void bt_service_event_deinit(esp_bt_service_t *service);

/**
 * @brief  Start a task of the service with the settings the scheduler holds for its name
 *
 * @param[in]   service           Service handle
 * @param[in]   thread_name       ESP_BT_SERVICE_SCHED_TASK_* name the scheduler knows the task by
 * @param[in]   fn                Task function; returns when finished so bt_service_task_start() deletes the task
 * @param[in]   arg               Argument of the task function
 * @param[in]   default_stack     Stack size in bytes when the scheduler gives none
 * @param[in]   default_priority  Priority when the scheduler gives none
 * @param[in]   is_ext            Default is_ext passed to the scheduler; true to prefer PSRAM for the stack
 *                                (falling back to internal RAM) when external task stacks are enabled and no flash
 *                                operations run on the task
 * @param[out]  out_task          Receives the task handle
 *
 * @return
 *       - ESP_OK          Task is running
 *       - ESP_ERR_NO_MEM  Task could not be created
 */
esp_err_t bt_service_task_start(esp_bt_service_t *service, const char *thread_name, void (*fn)(void *), void *arg,
                                uint32_t default_stack, uint8_t default_priority, bool is_ext,
                                TaskHandle_t *out_task);

/**
 * @brief  Write an address as "AA:BB:CC:DD:EE:FF"
 *
 * @param[out]  out      Receives the text; ESP_BT_SERVICE_ADDR_LEN bytes
 * @param[in]   addr     Address bytes
 * @param[in]   reverse  Read the bytes from the last to the first
 */
void bt_service_addr_to_str(char out[ESP_BT_SERVICE_ADDR_LEN], const uint8_t addr[6], bool reverse);

/**
 * @brief  Parse an address written as "AA:BB:CC:DD:EE:FF"
 *
 * @param[in]   str   Text to parse
 * @param[out]  addr  Receives the six bytes in the order they are written
 *
 * @return
 *       - true   Address is parsed
 *       - false  Text is not an address
 */
bool bt_service_addr_from_str(const char *str, uint8_t addr[6]);

/**
 * @brief  Pass the given visibility to every module that owns one
 *
 * @param[in]   service             Service handle
 * @param[in]   connectable         Accept incoming connections
 * @param[in]   discoverable        Be discoverable by remote devices
 * @param[out]  out_last_attempted  Optional; on failure receives the failing module index,
 *                                  or the last module index on success when any modules exist
 *
 * @return
 *       - ESP_OK  Every module applied it
 *       - Others  First error returned by a module
 */
esp_err_t bt_service_modules_set_visibility(esp_bt_service_t *service, bool connectable, bool discoverable,
                                            size_t *out_last_attempted);

/**
 * @brief  Restore visibility on modules from `last_attempted` down to index 0
 *
 *         Logs an error for each module whose restoration fails and continues restoring
 *         the remaining modules.
 *
 * @param[in]  service         Service handle
 * @param[in]  connectable     Accept incoming connections
 * @param[in]  discoverable    Be discoverable by remote devices
 * @param[in]  last_attempted  Highest module index to restore
 */
void bt_service_modules_restore_visibility(esp_bt_service_t *service, bool connectable, bool discoverable,
                                           size_t last_attempted);

/**
 * @brief  Pass the visibility of the setup to every module that owns one
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK  Every module applied it
 *       - Others  First error returned by a module
 */
esp_err_t bt_service_modules_apply_visibility(esp_bt_service_t *service);

/**
 * @brief  Create the discovery timers and lock
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK          On success
 *       - ESP_ERR_NO_MEM  A timer or lock could not be created; nothing is left behind
 */
esp_err_t bt_service_discovery_init(esp_bt_service_t *service);

/**
 * @brief  Tell whether a discovery of the technology is running
 *
 * @param[in]  service  Service handle
 * @param[in]  tech     ESP_BT_SERVICE_TECH_* bits of the technologies to look for
 *
 * @return
 *       - true   At least one of these technologies is being discovered
 *       - false  None of them is
 */
bool bt_service_discovering(esp_bt_service_t *service, esp_bt_service_tech_t tech);

/**
 * @brief  Forget the device table and the discovery state of an earlier run
 *
 * @param[in]  service  Service handle
 */
void bt_service_discovery_reset(esp_bt_service_t *service);

/**
 * @brief  Subscribe to the GAP events of every technology the backend can discover with
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK  Subscribed
 *       - Others  Error returned by the hub; nothing stays subscribed
 */
esp_err_t bt_service_discovery_subscribe(esp_bt_service_t *service);

/**
 * @brief  Remove the GAP subscriptions
 *
 *         No-op when none is held.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK  Every subscription is removed
 *       - Others  Error returned by the hub; that subscription stays
 */
esp_err_t bt_service_discovery_unsubscribe(esp_bt_service_t *service);

/**
 * @brief  Stop the discovery of the given technologies without publishing events
 *
 *         Used when the service stops and to undo a partly started discovery. A lease
 *         whose stop fails is kept for the next call.
 *
 * @param[in]  service  Service handle
 * @param[in]  tech     ESP_BT_SERVICE_TECH_* bits of the technologies to release
 *
 * @return
 *       - ESP_OK  No lease of these technologies is held any more
 *       - Others  First error returned by the hub; that lease is kept
 */
esp_err_t bt_service_discovery_release(esp_bt_service_t *service, esp_bt_service_tech_t tech);

/**
 * @brief  Delete the discovery timers and lock
 *
 * @param[in]  service  Service handle
 */
void bt_service_discovery_deinit(esp_bt_service_t *service);

/**
 * @brief  Turn one queued core event into table updates and service events
 *
 *         Runs on the service event task.
 *
 * @param[in]  service  Service handle
 * @param[in]  event    bt_service_core_event_t
 * @param[in]  data     Payload copied when the event was queued
 * @param[in]  size     Valid bytes of data
 */
void bt_service_core_dispatch(esp_bt_service_t *service, uint8_t event, const uint8_t *data, uint16_t size);

/**
 * @brief  Raise a core signal
 *
 *         Sets the bit of the event and queues it with the active discovery generation
 *         (or 0 when no generation applies). Runs on the esp_timer task or in a GAP
 *         callback, and never blocks.
 *
 * @param[in]  service  Service handle
 * @param[in]  event    bt_service_core_event_t; one of the DONE signals
 */
void bt_service_core_signal(esp_bt_service_t *service, uint8_t event);

/**
 * @brief  Handle the core signals that were raised but not queued
 *
 *         Runs on the service event task after every message.
 *
 * @param[in]  service  Service handle
 */
void bt_service_core_drain(esp_bt_service_t *service);

/**
 * @brief  Find a device in the table, or make room for it
 *
 *         A missing device is added with every field cleared. When the table is
 *         full, the entry without a name or connection that was seen longest ago is
 *         reused; a device without a name goes before one with a name.
 *
 * @param[in]  service  Service handle. The caller holds the lock
 * @param[in]  addr     Device address as "AA:BB:CC:DD:EE:FF"
 *
 * @return
 *       - Entry  for `addr`, NULL when the table is full of connected peers
 */
bt_service_device_t *bt_service_device_slot(esp_bt_service_t *service, const char *addr);

/**
 * @brief  Record and publish a connection change of a peer
 *
 *         A peer that connects before it was discovered is added to the table.
 *         ESP_BT_SERVICE_EVENT_PEER_CONNECTED and ..._PEER_DISCONNECTED are published
 *         when the peer switches between no link and some link.
 *
 * @note  Runs on the service event task.
 *
 * @param[in]  service    Service handle
 * @param[in]  tech       Technology of the peer
 * @param[in]  addr       Peer address as "AA:BB:CC:DD:EE:FF"
 * @param[in]  roles      Classic roles of this change, ESP_BT_AUDIO_CLASSIC_ROLE_* bits; 0 for LE
 * @param[in]  connected  True when the link came up, false when it went down
 * @param[in]  reason     Disconnection reason, zero when unavailable
 */
void bt_service_peer_state(esp_bt_service_t *service, esp_bt_service_tech_t tech, const char *addr, uint32_t roles,
                           bool connected, esp_err_t reason);

/**
 * @brief  Copy the Classic roles of the audio setup
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_BT_AUDIO_CLASSIC_ROLE_*  bits in effect, 0 for none
 */
uint32_t bt_service_classic_roles(esp_bt_service_t *service);

/**
 * @brief  Real esp_bt_hub backend
 */
const bt_service_backend_t *bt_service_backend_default(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
