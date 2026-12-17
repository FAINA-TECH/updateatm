/*
 * ATM water dispenser controller - ESP-IDF port of the MicroPython firmware.
 *
 * Flow (mirrors main.py):
 *   boot -> force all valves closed -> bring up network (WiFi, else GSM)
 *        -> OTA check -> start MQTT -> resume interrupted batches
 *        -> monitor loop (commands, scheduled report, reconnect)
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "atm_config.h"
#include "cJSON.h"
#include "dispense.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "modbus_meter.h"
#include "mqtt_link.h"
#include "net_manager.h"
#include "nvs_flash.h"
#include "ota.h"
#include "sdkconfig.h"
#include "target_store.h"

static const char *TAG = "atm";

#define LED_PIN CONFIG_ATM_LED_PIN

static QueueHandle_t s_cmd_q;

/* ------------------------------------------------------------------ */
/* Reporting helpers */

static void publish_json(cJSON *obj)
{
    char *s = cJSON_PrintUnformatted(obj);
    if (s) {
        mqtt_link_publish(s);
        cJSON_free(s);
    }
    cJSON_Delete(obj);
}

static void publish_simple(const char *status)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "device_report");
    cJSON_AddStringToObject(o, "device", g_cfg.device_id);
    cJSON_AddStringToObject(o, "status", status);
    publish_json(o);
}

/* Every dispense outcome - completed, cancelled or failed - goes through
 * here so no path can finish silently. */
static void publish_dispense_report(const char *status_msg, uint32_t dispensed,
                                    bool has_final, uint32_t final_reading, const char *reason)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "device_report");
    cJSON_AddStringToObject(o, "device", g_cfg.device_id);
    cJSON_AddStringToObject(o, "status", status_msg);
    cJSON_AddNumberToObject(o, "dispensed", dispensed);
    if (has_final) cJSON_AddNumberToObject(o, "final_reading", final_reading);
    else           cJSON_AddNullToObject(o, "final_reading");
    if (reason && reason[0]) cJSON_AddStringToObject(o, "reason", reason);
    else                     cJSON_AddNullToObject(o, "reason");
    publish_json(o);
}

static void report_result(const dispense_result_t *r)
{
    const char *st = r->status == DISP_COMPLETED ? "dispense_complete"
                   : r->status == DISP_CANCELLED ? "dispense_cancelled"
                                                 : "dispense_failed";
    publish_dispense_report(st, r->dispensed, r->has_final, r->final_reading, r->reason);
}

static void report_meters(void)
{
    for (int i = 0; i < g_cfg.n_slaves; i++) {
        uint8_t addr = g_cfg.slaves[i];
        uint32_t cum;
        if (!meter_get_volume(addr, &cum)) continue;

        uint32_t target = 0;
        bool have_target = target_load(addr, &target);
        bool interrupted = have_target && target > 0 && target > cum;

        valve_state_t valve = meter_get_valve(addr, 2);
        meter_health_t h = meter_get_health(addr, 2);

        const char *mode = (valve == VALVE_OPEN) ? "dispensing" : interrupted ? "interrupted" : "idle";

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "type", "device_report");
        cJSON_AddNumberToObject(o, "device", addr);
        cJSON_AddNumberToObject(o, "cumulative_flow_L", cum);
        if (have_target) cJSON_AddNumberToObject(o, "target_reading", target);
        else             cJSON_AddNullToObject(o, "target_reading");
        cJSON_AddStringToObject(o, "mode", mode);
        cJSON_AddStringToObject(o, "status", interrupted ? "interrupted_batch_detected" : "idle");
        cJSON_AddStringToObject(o, "valve_status", valve_state_str(valve));
        cJSON_AddStringToObject(o, "battery", !h.known ? "Unknown" : h.battery_low ? "Low" : "Good");
        cJSON_AddStringToObject(o, "pipe", !h.known ? "Unknown" : h.pipe_empty ? "EMPTY (No Water)" : "Full (Normal)");
        cJSON_AddStringToObject(o, "software_version", ota_running_version());
        cJSON_AddStringToObject(o, "globals_version", g_cfg.config_version);
        cJSON_AddStringToObject(o, "transport", net_transport_name(net_current()));
        publish_json(o);
    }
}

/* ------------------------------------------------------------------ */
/* Startup safety */

static void close_all_valves_on_boot(void)
{
    ESP_LOGI(TAG, "securing valves (force close)");
    for (int i = 0; i < g_cfg.n_slaves; i++) {
        meter_close_valve(g_cfg.slaves[i]);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* Resumes interrupted batches on boot. A leftover above max_auto_resume stays
 * closed until a remote resume_dispense / cancel_dispense. */
static void check_for_interrupted_jobs(void)
{
    ESP_LOGI(TAG, "checking interrupted jobs");
    for (int i = 0; i < g_cfg.n_slaves; i++) {
        uint8_t addr = g_cfg.slaves[i];
        esp_task_wdt_reset();

        uint32_t saved, curr;
        bool have_saved = target_load(addr, &saved);
        bool have_curr  = meter_get_volume(addr, &curr);

        if (!have_saved) {
            if (have_curr) target_save(addr, curr);
            continue;
        }
        if (have_curr && saved > curr) {
            uint32_t rem = saved - curr;
            if (rem > g_cfg.max_auto_resume_l) {
                ESP_LOGW(TAG, "large interrupted batch (%u L) on addr %u - awaiting remote confirmation",
                         (unsigned)rem, addr);
                continue;
            }
            ESP_LOGW(TAG, "resuming batch: %u L", (unsigned)rem);
            dispense_result_t r = dispense_batch(addr, rem);
            report_result(&r);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Command handling */

static void handle_command(const atm_cmd_t *c)
{
    ESP_LOGI(TAG, "CMD: %s (addr %u)", c->type, c->addr);

    if (!strcmp(c->type, "success")) {
        if (!c->litres_is_number || !(c->litres > 0) || !isfinite(c->litres)) {
            ESP_LOGE(TAG, "invalid litres in 'success' cmd");
            publish_dispense_report("dispense_failed", 0, false, 0, "invalid_litres");
            return;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "type", "device_report");
        cJSON_AddStringToObject(o, "device", g_cfg.device_id);
        cJSON_AddStringToObject(o, "status", "dispense_started");
        cJSON_AddNumberToObject(o, "amount", c->litres);
        publish_json(o);

        dispense_result_t r = dispense_batch(c->addr, c->litres);
        report_result(&r);

    } else if (!strcmp(c->type, "check_status")) {
        report_meters();

    } else if (!strcmp(c->type, "check_update")) {
        ota_check_and_update();

    } else if (!strcmp(c->type, "valve_open")) {
        meter_open_valve(c->addr);
        publish_simple("valve_force_open");

    } else if (!strcmp(c->type, "valve_close")) {
        meter_close_valve(c->addr);
        /* Drop a cancel flag left over from this same message if no batch was
         * active to consume it - otherwise it would abort the next dispense. */
        dispense_clear_cancel(c->addr);
        publish_simple("valve_force_closed");

    } else if (!strcmp(c->type, "cancel_dispense")) {
        uint32_t fin = 0;
        bool ok = dispense_cancel_pending(c->addr, &fin);
        publish_dispense_report("dispense_cancelled", 0, ok, fin, "idle_reset");

    } else if (!strcmp(c->type, "resume_dispense")) {
        uint32_t saved, curr;
        if (target_load(c->addr, &saved) && meter_get_volume(c->addr, &curr) && saved > curr) {
            dispense_result_t r = dispense_batch(c->addr, (double)(saved - curr));
            report_result(&r);
        } else {
            publish_simple("resume_nothing_pending");
        }
    } else {
        ESP_LOGW(TAG, "unknown command '%s'", c->type);
    }
}

/* ------------------------------------------------------------------ */

static void monitor_loop(void)
{
    ESP_LOGI(TAG, "monitor loop started");
    int64_t last_upload_us = esp_timer_get_time();
    const int64_t upload_us = (int64_t)g_cfg.upload_interval_s * 1000000LL;

    check_for_interrupted_jobs();

    for (;;) {
        esp_task_wdt_reset();

        /* 1. Commands - waiting on the queue doubles as the 1 s loop tick */
        atm_cmd_t cmd;
        while (xQueueReceive(s_cmd_q, &cmd, pdMS_TO_TICKS(1000)) == pdTRUE) {
            esp_task_wdt_reset();
            handle_command(&cmd);
        }

        /* 2. Scheduled report */
        if (esp_timer_get_time() - last_upload_us >= upload_us) {
            if (mqtt_link_connected() && net_is_up()) {
                ESP_LOGI(TAG, "scheduled upload");
                report_meters();
            }
            last_upload_us = esp_timer_get_time();
        }

        /* 3. Connectivity */
        if (!net_is_up()) {
            ESP_LOGW(TAG, "connection lost - reconnecting");
            esp_task_wdt_delete(NULL);          /* reconnect can take minutes */
            bool ok = net_connect();
            esp_task_wdt_add(NULL);
            if (!ok) {
                ESP_LOGE(TAG, "reconnect failed - rebooting");
                vTaskDelay(pdMS_TO_TICKS(5000));
                esp_restart();
            }
            ESP_LOGI(TAG, "reconnected via %s", net_transport_name(net_current()));
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "booting ATM, firmware %s", ota_running_version());

    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);

    atm_config_load(&g_cfg);
    target_store_init();
    meter_init();

    gpio_config_t led = { .pin_bit_mask = 1ULL << LED_PIN, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&led);
    gpio_set_level(LED_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(2000));
    gpio_set_level(LED_PIN, 0);

    s_cmd_q = xQueueCreate(16, sizeof(atm_cmd_t));

    close_all_valves_on_boot();

    net_init();
    ESP_LOGI(TAG, "connecting (WiFi first if enabled, else GSM)");
    if (!net_connect()) {
        ESP_LOGE(TAG, "no connectivity - rebooting");
        vTaskDelay(pdMS_TO_TICKS(10000));
        esp_restart();
    }
    ESP_LOGI(TAG, "connected via %s", net_transport_name(net_current()));
    gpio_set_level(LED_PIN, 1);

    ota_check_and_update();

    mqtt_link_start(s_cmd_q);

    esp_task_wdt_add(NULL);   /* monitor loop must keep feeding this */
    vTaskDelay(pdMS_TO_TICKS(2000));
    monitor_loop();
}
