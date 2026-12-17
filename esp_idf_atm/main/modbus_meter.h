#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { VALVE_UNKNOWN = 0, VALVE_OPEN, VALVE_CLOSED } valve_state_t;

typedef struct {
    bool known;            /* false => read failed ("Unknown") */
    bool battery_low;
    bool pipe_empty;
    bool sensor_error;
} meter_health_t;

void meter_init(void);

/* Single attempts */
bool meter_read_flow(uint8_t addr, uint32_t *litres);          /* 0x000E, 2 regs, low word first */
valve_state_t meter_read_valve(uint8_t addr);                  /* 0x0060 */
bool meter_read_health(uint8_t addr, meter_health_t *out);     /* 0x0001 */

/* Retrying wrappers (same defaults as the MicroPython code) */
bool meter_get_volume(uint8_t addr, uint32_t *litres);         /* 5 tries, 1 s apart */
valve_state_t meter_get_valve(uint8_t addr, int retries);
meter_health_t meter_get_health(uint8_t addr, int retries);

/* Valve control. close retries until the meter acknowledges (safety). */
bool meter_open_valve(uint8_t addr);
bool meter_close_valve(uint8_t addr);

const char *valve_state_str(valve_state_t s);
