#include "mqtt_link.h"

#include <stdlib.h>
#include <string.h>
#include "atm_config.h"
#include "cJSON.h"
#include "dispense.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt";

#define MQTT_QOS 1
#define RX_MAX   512

static esp_mqtt_client_handle_t s_client;
static QueueHandle_t s_cmd_q;
static volatile bool s_connected;

/* "FQX_SM_100014-53" -> 53 ; 0 if invalid */
static int addr_from_device_id(const char *id)
{
    const char *dash = strrchr(id, '-');
    if (!dash || !dash[1]) return 0;
    char *end;
    long v = strtol(dash + 1, &end, 10);
    if (*end != '\0' || v < 1 || v > 247) return 0;
    return (int)v;
}

static void handle_payload(const char *data, int len)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    if (!root) { ESP_LOGW(TAG, "bad JSON"); return; }

    const cJSON *msg = cJSON_GetObjectItem(root, "message");
    const cJSON *lit = cJSON_GetObjectItem(root, "litres");
    const cJSON *did = cJSON_GetObjectItem(root, "deviceID");

    if (!cJSON_IsString(msg) || !cJSON_IsString(did)) {
        ESP_LOGW(TAG, "missing message/deviceID");
        cJSON_Delete(root);
        return;
    }
    int addr = addr_from_device_id(did->valuestring);
    if (!addr) {
        ESP_LOGW(TAG, "invalid device id '%s'", did->valuestring);
        cJSON_Delete(root);
        return;
    }
    if (!atm_slave_configured((uint8_t)addr)) {
        ESP_LOGW(TAG, "command for unconfigured slave %d ignored", addr);
        cJSON_Delete(root);
        return;
    }

    /* Immediate stop: don't wait behind a running batch in the queue. */
    if (!strcmp(msg->valuestring, "cancel_dispense") || !strcmp(msg->valuestring, "valve_close")) {
        dispense_request_cancel((uint8_t)addr);
        ESP_LOGW(TAG, "cancel requested addr %d via %s", addr, msg->valuestring);
    }

    atm_cmd_t cmd = { .addr = (uint8_t)addr };
    snprintf(cmd.type, sizeof(cmd.type), "%s", msg->valuestring);
    if (cJSON_IsNumber(lit)) {
        cmd.litres_is_number = true;
        cmd.litres = lit->valuedouble;
    }
    if (xQueueSend(s_cmd_q, &cmd, 0) != pdTRUE) {
        ESP_LOGE(TAG, "command queue full - dropped %s", cmd.type);
    } else {
        ESP_LOGI(TAG, "queued: %s", cmd.type);
    }
    cJSON_Delete(root);
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t ev = data;
    static char rx[RX_MAX];

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "connected");
        for (int i = 0; i < g_cfg.n_slaves; i++) {
            esp_mqtt_client_subscribe(s_client, g_cfg.sub_topics[i], MQTT_QOS);
            ESP_LOGI(TAG, "subscribed %s", g_cfg.sub_topics[i]);
        }
        /* Healthy network + broker session: the running image is good, so
         * cancel the pending rollback (no-op if already valid). */
        esp_ota_mark_app_valid_cancel_rollback();
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "disconnected (auto-reconnect pending)");
        break;
    case MQTT_EVENT_DATA:
        /* Messages can arrive fragmented; reassemble into a bounded buffer. */
        if (ev->total_data_len > RX_MAX - 1) {
            ESP_LOGW(TAG, "oversized message (%d) dropped", ev->total_data_len);
            break;
        }
        memcpy(rx + ev->current_data_offset, ev->data, ev->data_len);
        if (ev->current_data_offset + ev->data_len == ev->total_data_len) {
            rx[ev->total_data_len] = '\0';
            ESP_LOGI(TAG, "rx: %s", rx);
            handle_payload(rx, ev->total_data_len);
        }
        break;
    default:
        break;
    }
}

void mqtt_link_start(QueueHandle_t cmd_queue)
{
    s_cmd_q = cmd_queue;

    const esp_mqtt_client_config_t cfg = {
        .broker.address.hostname  = g_cfg.mqtt_host,
        .broker.address.port      = g_cfg.mqtt_port,
        .broker.address.transport = MQTT_TRANSPORT_OVER_TCP,
        .credentials.username     = g_cfg.mqtt_user,
        .credentials.client_id    = g_cfg.device_id,
        .credentials.authentication.password = g_cfg.mqtt_pass,
        .session.disable_clean_session = true,    /* persistent session, same as cleansession=False */
        .session.keepalive        = 60,
        .network.reconnect_timeout_ms = 5000,
        .network.timeout_ms       = 10000,
    };
    s_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_client));
}

bool mqtt_link_connected(void) { return s_connected; }

void mqtt_link_publish(const char *json)
{
    if (!s_client) return;
    /* enqueue(): never blocks the dispense/monitor task on a bad link */
    int id = esp_mqtt_client_enqueue(s_client, g_cfg.pub_topic, json, 0, MQTT_QOS, 0, true);
    if (id < 0) ESP_LOGW(TAG, "publish enqueue failed");
}
