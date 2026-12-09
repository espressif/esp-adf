/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_bt_hub.h"
#include "esp_check.h"
#include "esp_cli_service.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_service.h"
#include "esp_service_manager.h"

#include "esp_bt_service.h"
#include "esp_bt_service_mcp.h"
#include "esp_bt_service_ops.h"
#include "esp_bt_service_pan.h"

#include "bt_pan_demo.h"

#define DISCOVERY_MARGIN_MS  5000

/**
 * @brief  PAN demo context
 */
struct bt_pan_demo {
    esp_bt_service_t            *bt;            /*!< Bluetooth service handle */
    esp_service_manager_t       *manager;       /*!< MCP tool registry */
    esp_cli_service_t           *cli;           /*!< Interactive serial terminal */
    esp_event_handler_instance_t ip_evt_inst;   /*!< IP event registration */
    bool                         external_hub;  /*!< True when app initialized esp_bt_hub */
    volatile bool                disc_done;     /*!< Classic discovery completion flag */
};

static const char *TAG = "BT_PAN_DEMO";

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_ETH_GOT_IP) {
        const ip_event_got_ip_t *got = data;
        ESP_LOGI(TAG, "IP_EVENT_ETH_GOT_IP ip=" IPSTR " mask=" IPSTR " gw=" IPSTR,
                 IP2STR(&got->ip_info.ip), IP2STR(&got->ip_info.netmask), IP2STR(&got->ip_info.gw));
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        ESP_LOGI(TAG, "IP_EVENT_ETH_LOST_IP");
    } else if (id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        const ip_event_assigned_ip_to_client_t *assigned = data;
        ESP_LOGI(TAG, "IP_EVENT_ASSIGNED_IP_TO_CLIENT ip=" IPSTR, IP2STR(&assigned->ip));
    }
}

static void on_bt_event(const adf_event_t *event, void *ctx)
{
    bt_pan_demo_t *demo = ctx;
    const char *name = NULL;

    if (demo == NULL || event == NULL ||
        esp_service_get_event_name(ESP_SERVICE_BASE(demo->bt), event->event_id, &name) != ESP_OK) {
        return;
    }
    const void *payload = (event->payload_len > 0) ? event->payload : NULL;
    if (payload == NULL) {
        ESP_LOGI(TAG, "%s", name);
        return;
    }
    switch (event->event_id) {
        case ESP_BT_SERVICE_EVENT_DEVICE_FOUND: {
            const esp_bt_service_device_found_payload_t *found = payload;
            ESP_LOGI(TAG, "%s %s name='%s' rssi=%d", name, found->addr, found->name, found->rssi);
            break;
        }
        case ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED: {
            const esp_bt_service_discovery_stopped_payload_t *stopped = payload;
            ESP_LOGI(TAG, "%s tech=0x%x error=%s", name, (unsigned)stopped->tech, esp_err_to_name(stopped->reason));
            if ((stopped->tech & ESP_BT_SERVICE_TECH_CLASSIC) != 0) {
                demo->disc_done = true;
            }
            break;
        }
        case ESP_BT_SERVICE_EVENT_PEER_CONNECTED:
        case ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED: {
            const esp_bt_service_peer_payload_t *peer = payload;
            ESP_LOGI(TAG, "%s tech=0x%x addr=%s roles=0x%" PRIx32, name, (unsigned)peer->tech, peer->addr, peer->roles);
            break;
        }
        case ESP_BT_SERVICE_EVENT_PAN_STATE: {
            const esp_bt_service_pan_state_payload_t *pan = payload;
            ESP_LOGI(TAG, "%s state=%d reason=%s", name, (int)pan->state, esp_err_to_name(pan->reason));
            break;
        }
        case ESP_BT_SERVICE_EVENT_PAN_LINK: {
            const esp_bt_service_pan_link_payload_t *link = payload;
            ESP_LOGI(TAG, "%s opened=%d rejected=%d handle=%u local=%u peer=%u addr=%s status=%s", name,
                     (int)link->opened, (int)link->rejected, link->handle, (unsigned)link->local_role,
                     (unsigned)link->peer_role, link->addr, esp_err_to_name(link->status));
            break;
        }
        case ESP_BT_SERVICE_EVENT_PAN_CONGESTION: {
            const esp_bt_service_pan_congestion_payload_t *cong = payload;
            ESP_LOGI(TAG, "%s handle=%u congested=%d", name, cong->handle, (int)cong->congested);
            break;
        }
        case ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED: {
            const esp_bt_service_pan_rx_dropped_payload_t *drop = payload;
            ESP_LOGW(TAG, "%s dropped=%" PRIu32, name, drop->dropped_rx_packets);
            break;
        }
        default:
            ESP_LOGI(TAG, "%s", name);
            break;
    }
}

static int pan_command(void *ctx, int argc, char **argv)
{
    bt_pan_demo_t *demo = ctx;

    if (argc == 3 && strcmp(argv[1], "pan") == 0 && strcmp(argv[2], "stats") == 0) {
        esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;
        esp_bt_pan_stats_t stats = {0};
        esp_err_t ret = esp_bt_service_pan_get_state(demo->bt, &state);
        if (ret == ESP_OK) {
            ret = esp_bt_service_pan_get_stats(demo->bt, &stats);
        }
        if (ret == ESP_OK) {
            printf("pan: state=%d dropped_rx=%" PRIu32 " dropped_ctrl=%" PRIu32 " rejected=%" PRIu32 "\n",
                   (int)state, stats.dropped_rx_packets, stats.dropped_control_events, stats.rejected_links);
            return 0;
        }
        printf("bt pan stats: %s\n", esp_err_to_name(ret));
        return 1;
    }
    printf("bt: invalid arguments (use 'bt pan stats')\n");
    return 1;
}

static esp_err_t create_services(bt_pan_demo_t *demo)
{
    esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
    if (strlen(CONFIG_BT_PAN_EXAMPLE_DEVICE_NAME) >= sizeof(cfg.host_config.device_name)) {
        ESP_LOGE(TAG, "Create service failed: device name longer than %u characters",
                 (unsigned)sizeof(cfg.host_config.device_name) - 1);
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(cfg.host_config.device_name, CONFIG_BT_PAN_EXAMPLE_DEVICE_NAME, sizeof(cfg.host_config.device_name));
#if CONFIG_BT_PAN_EXAMPLE_EXTERNAL_HOST
    esp_bt_hub_config_t hub_cfg = ESP_BT_HUB_CONFIG_DEFAULT();
    strlcpy(hub_cfg.device_name, CONFIG_BT_PAN_EXAMPLE_DEVICE_NAME, sizeof(hub_cfg.device_name));
    ESP_RETURN_ON_ERROR(esp_bt_hub_init(&hub_cfg), TAG, "init external hub");
    esp_err_t hub_ret = esp_bt_hub_start();
    if (hub_ret != ESP_OK) {
        esp_bt_hub_deinit();
        return hub_ret;
    }
    demo->external_hub = true;
    cfg.host_mode = ESP_BT_SERVICE_HOST_EXTERNAL;
#endif  /* CONFIG_BT_PAN_EXAMPLE_EXTERNAL_HOST */
    ESP_RETURN_ON_ERROR(esp_bt_service_create(&cfg, &demo->bt), TAG, "create service");

    esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
#if CONFIG_BT_PAN_EXAMPLE_ROLE_NAP
    setup.pan.role = ESP_PAN_ROLE_NAP;
#elif CONFIG_BT_PAN_EXAMPLE_ROLE_GN
    setup.pan.role = ESP_PAN_ROLE_GN;
#else
    setup.pan.role = ESP_PAN_ROLE_PANU;
#endif  /* CONFIG_BT_PAN_EXAMPLE_ROLE_NAP */
    setup.pan.netif.mode = ESP_BT_PAN_NETIF_AUTO;
    ESP_RETURN_ON_ERROR(esp_bt_service_apply_setup(demo->bt, &setup), TAG, "apply setup");

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ADF_EVENT_ANY_ID;
    info.handler = on_bt_event;
    info.handler_ctx = demo;
    ESP_RETURN_ON_ERROR(esp_service_event_subscribe(ESP_SERVICE_BASE(demo->bt), &info), TAG, "subscribe");

    esp_service_manager_config_t manager_cfg = ESP_SERVICE_MANAGER_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_service_manager_create(&manager_cfg, &demo->manager), TAG, "create service manager");
#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    esp_service_registration_t reg = {
        .service = ESP_SERVICE_BASE(demo->bt),
        .category = "bluetooth",
        .flags = ESP_SERVICE_REG_FLAG_SKIP_BATCH_START | ESP_SERVICE_REG_FLAG_SKIP_BATCH_STOP,
        .tool_invoke = esp_bt_service_tool_invoke,
    };
    ESP_RETURN_ON_ERROR(esp_bt_service_mcp_schema_get(demo->bt, &reg.tool_desc), TAG, "get tool descriptions");
    ESP_RETURN_ON_ERROR(esp_service_manager_register(demo->manager, &reg), TAG, "register tools");
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */

    esp_cli_service_config_t cli_cfg = ESP_CLI_SERVICE_CONFIG_DEFAULT();
    cli_cfg.prompt = "pan>";
    cli_cfg.manager = demo->manager;
    ESP_RETURN_ON_ERROR(esp_cli_service_create(&cli_cfg, &demo->cli), TAG, "create terminal");
    ESP_RETURN_ON_ERROR(esp_cli_service_track_service(demo->cli, ESP_SERVICE_BASE(demo->bt), "bluetooth"), TAG,
                        "track service");
    esp_console_cmd_t cmd = {
        .command = "bt",
        .help = "PAN helpers: print PAN state and statistics",
        .hint = "pan stats",
        .func_w_context = pan_command,
        .context = demo,
    };
    ESP_RETURN_ON_ERROR(esp_cli_service_register_static_command(demo->cli, &cmd), TAG, "register bt cmd");
    return ESP_OK;
}

static void discover(bt_pan_demo_t *demo)
{
    esp_bt_service_discovery_params_t params = ESP_BT_SERVICE_DISCOVERY_PARAMS_DEFAULT();
    params.tech = ESP_BT_SERVICE_TECH_CLASSIC;
    params.timeout_ms = CONFIG_BT_PAN_EXAMPLE_DISCOVERY_MS;
    esp_err_t ret = esp_bt_service_start_discovery(demo->bt, &params);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Classic discovery failed: %s", esp_err_to_name(ret));
        demo->disc_done = true;
    }

    esp_bt_service_status_t status = {0};
    for (uint32_t waited = 0; waited < CONFIG_BT_PAN_EXAMPLE_DISCOVERY_MS + DISCOVERY_MARGIN_MS; waited += 100) {
        if (demo->disc_done) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (esp_bt_service_get_status(demo->bt, &status) == ESP_OK) {
        ESP_LOGI(TAG, "Discovery ended, %u device(s) found", (unsigned)status.devices);
    }
    ESP_LOGI(TAG, "BT_PAN_EXAMPLE_DISCOVERY_DONE");
}

static void stop_services(bt_pan_demo_t *demo)
{
    if (demo->ip_evt_inst != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, demo->ip_evt_inst);
    }
    if (demo->cli != NULL) {
        esp_service_stop(ESP_SERVICE_BASE(demo->cli));
    }
    if (demo->bt != NULL) {
        esp_service_stop(ESP_SERVICE_BASE(demo->bt));
    }
    if (demo->cli != NULL) {
        esp_cli_service_destroy(demo->cli);
    }
    if (demo->bt != NULL) {
        esp_bt_service_destroy(demo->bt);
    }
    if (demo->manager != NULL) {
        esp_service_manager_destroy(demo->manager);
    }
    if (demo->external_hub) {
        esp_bt_hub_stop();
        esp_bt_hub_deinit();
    }
    free(demo);
}

bt_pan_demo_t *bt_pan_demo_start(void)
{
    bt_pan_demo_t *demo = calloc(1, sizeof(*demo));
    if (demo == NULL) {
        ESP_LOGE(TAG, "Start failed: no memory");
        return NULL;
    }
    esp_err_t ret = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, demo,
                                                        &demo->ip_evt_inst);
    if (ret == ESP_OK) {
        ret = create_services(demo);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->bt));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start service failed: %s", esp_err_to_name(ret));
        }
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->cli));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start terminal failed: %s", esp_err_to_name(ret));
        }
    }
    if (ret != ESP_OK) {
        stop_services(demo);
        ESP_LOGE(TAG, "BT_PAN_EXAMPLE_FAILED: %s", esp_err_to_name(ret));
        return NULL;
    }

    ESP_LOGI(TAG, "BT_PAN_EXAMPLE_RUNNING");
    discover(demo);
#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    ESP_LOGI(TAG, "The terminal accepts 'svc', 'tool' and 'bt' commands, for example:");
    ESP_LOGI(TAG, "  tool call esp_bt_service_pan_get_status");
    ESP_LOGI(TAG, "  tool call esp_bt_service_pan_connect addr=AA:BB:CC:DD:EE:FF local_role=panu peer_role=nap");
    ESP_LOGI(TAG, "  bt pan stats");
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */
    return demo;
}
