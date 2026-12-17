#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { DISP_COMPLETED, DISP_CANCELLED, DISP_FAILED } dispense_status_t;

typedef struct {
    dispense_status_t status;
    uint32_t dispensed;
    bool     has_final;
    uint32_t final_reading;
    char     reason[40];
} dispense_result_t;

/* Thread-safe: callable from the MQTT task. A running batch polls this flag
 * every iteration and closes the valve itself - the only task that ever drives
 * the valve is the one running dispense_batch(). */
void dispense_request_cancel(uint8_t addr);
void dispense_clear_cancel(uint8_t addr);

/* Blocking. Opens the valve, polls to target, closes. Never returns with the
 * valve intentionally left open; an independent esp_timer watchdog requests a
 * cancel on overrun and hard-resets the chip if that doesn't land. */
dispense_result_t dispense_batch(uint8_t addr, double litres);

/* Reset a stale target to the current reading. Returns false if unreadable. */
bool dispense_cancel_pending(uint8_t addr, uint32_t *final_reading);
