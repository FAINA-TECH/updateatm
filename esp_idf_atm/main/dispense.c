#include "dispense.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "atm_config.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modbus_meter.h"
#include "target_store.h"

static const char *TAG = "dispense";

#define COOPERATIVE_GRACE_S 15

static atomic_bool s_cancel[256];
static atomic_bool s_active;

void dispense_request_cancel(uint8_t addr) { atomic_store(&s_cancel[addr], true); }
void dispense_clear_cancel(uint8_t addr)   { atomic_store(&s_cancel[addr], false); }

/* ---- independent backstop (see meter.py's _dispense_watchdog_thread) ----
 * Timer callbacks never touch the UART: stage 1 only sets the cancel flag the
 * dispense task already polls; stage 2 resets the chip if that didn't work. */
static esp_timer_handle_t s_wd_deadline, s_wd_grace;
static uint8_t s_wd_addr;

static void wd_grace_cb(void *arg)
{
    if (atomic_load(&s_active)) {
        ESP_LOGE(TAG, "dispense did not honour cancel - forcing reset");
        esp_restart();
    }
}

static void wd_deadline_cb(void *arg)
{
    if (!atomic_load(&s_active)) return;
    ESP_LOGW(TAG, "dispense exceeded deadline - requesting cooperative close");
    atomic_store(&s_cancel[s_wd_addr], true);
    esp_timer_start_once(s_wd_grace, (uint64_t)COOPERATIVE_GRACE_S * 1000000ULL);
}

static void wd_create(void)
{
    if (s_wd_deadline) return;
    const esp_timer_create_args_t a1 = { .callback = wd_deadline_cb, .name = "disp_wd1" };
    const esp_timer_create_args_t a2 = { .callback = wd_grace_cb,    .name = "disp_wd2" };
    ESP_ERROR_CHECK(esp_timer_create(&a1, &s_wd_deadline));
    ESP_ERROR_CHECK(esp_timer_create(&a2, &s_wd_grace));
}

static void wd_arm(uint8_t addr, uint64_t deadline_s)
{
    wd_create();
    s_wd_addr = addr;
    atomic_store(&s_active, true);
    esp_timer_start_once(s_wd_deadline, deadline_s * 1000000ULL);
}

static void wd_disarm(void)
{
    atomic_store(&s_active, false);
    if (s_wd_deadline) { esp_timer_stop(s_wd_deadline); esp_timer_stop(s_wd_grace); }
}

static dispense_result_t make_result(dispense_status_t st, const char *reason, uint32_t dispensed)
{
    dispense_result_t r = { .status = st, .dispensed = dispensed };
    snprintf(r.reason, sizeof(r.reason), "%s", reason ? reason : "");
    return r;
}

dispense_result_t dispense_batch(uint8_t addr, double litres)
{
    uint32_t start_vol;
    if (!meter_get_volume(addr, &start_vol)) {
        return make_result(DISP_FAILED, "initial_read_error", 0);
    }

    uint32_t target_vol = start_vol + (uint32_t)ceil(litres);

    target_save(addr, target_vol);
    meter_open_valve(addr);
    vTaskDelay(pdMS_TO_TICKS(1000));

    /* deadline = time to deliver at the worst-case flow rate + flat grace */
    double min_flow_lpm = g_cfg.min_flow_lpm_x10 / 10.0;
    uint64_t deadline_s = (uint64_t)((litres / min_flow_lpm) * 60.0) + g_cfg.watchdog_grace_s;
    wd_arm(addr, deadline_s);

    uint32_t last_vol = start_vol;
    int consecutive_errors = 0;
    const int max_errors = 5;
    dispense_result_t result;

    for (;;) {
        esp_task_wdt_reset();

        if (atomic_exchange(&s_cancel[addr], false)) {
            meter_close_valve(addr);
            uint32_t cancelled_vol;
            if (!meter_read_flow(addr, &cancelled_vol)) cancelled_vol = last_vol;
            target_save(addr, cancelled_vol);
            ESP_LOGW(TAG, "batch cancelled");
            result = make_result(DISP_CANCELLED, "remote_cancel", cancelled_vol - start_vol);
            result.has_final = true;
            result.final_reading = cancelled_vol;
            break;
        }

        uint32_t current_vol;
        if (!meter_read_flow(addr, &current_vol)) {
            consecutive_errors++;
            ESP_LOGW(TAG, "read error %d/%d", consecutive_errors, max_errors);
            if (consecutive_errors >= max_errors) {
                meter_close_valve(addr);
                result = make_result(DISP_FAILED, "meter_timeout", last_vol - start_vol);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        consecutive_errors = 0;
        last_vol = current_vol;

        if (current_vol >= target_vol) {
            meter_close_valve(addr);
            target_save(addr, current_vol);
            ESP_LOGI(TAG, "batch complete");
            result = make_result(DISP_COMPLETED, "", current_vol - start_vol);
            result.has_final = true;
            result.final_reading = current_vol;
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    wd_disarm();
    return result;
}

bool dispense_cancel_pending(uint8_t addr, uint32_t *final_reading)
{
    dispense_clear_cancel(addr);
    uint32_t cur;
    if (!meter_get_volume(addr, &cur)) return false;
    target_save(addr, cur);
    *final_reading = cur;
    return true;
}
