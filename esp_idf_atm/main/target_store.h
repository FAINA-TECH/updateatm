#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Persistent per-slave "target reading" - lets an interrupted batch resume
 * after a power loss. Replaces meter_storage.py (/flash/mem/target_N.json). */
void target_store_init(void);
bool target_load(uint8_t addr, uint32_t *value);   /* false if none stored */
void target_save(uint8_t addr, uint32_t value);
