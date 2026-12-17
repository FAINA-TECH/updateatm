#pragma once
#include <stdbool.h>
#include <stdint.h>

#define ATM_MAX_SLAVES 8

/* Per-device configuration. Replaces the MicroPython globals.py /
 * device_configs/<id>_globals.py files. Loaded once at boot from the "devcfg"
 * NVS partition (see provision/), falling back to Kconfig defaults. */
typedef struct {
    char     device_id[32];
    uint8_t  slaves[ATM_MAX_SLAVES];
    uint8_t  n_slaves;

    char     mqtt_host[64];
    uint16_t mqtt_port;
    char     mqtt_user[32];
    char     mqtt_pass[48];
    char     pub_topic[96];
    char     sub_topics[ATM_MAX_SLAVES][96];

    char     apn[32];
    char     gsm_user[32];
    char     gsm_pass[32];

    bool     wifi_mode;
    char     wifi_ssid[33];
    char     wifi_pass[65];

    uint32_t upload_interval_s;     /* scheduled meter report */
    uint32_t min_flow_lpm_x10;      /* dispense watchdog: worst-case flow, L/min x10 */
    uint32_t watchdog_grace_s;      /* dispense watchdog: flat grace */
    uint32_t max_auto_resume_l;     /* boot-time auto-resume safety cap */

    char     update_url[128];
    char     config_version[16];
    bool     from_nvs;              /* false => running on Kconfig fallbacks */
} atm_config_t;

/* Loads config; always succeeds (falls back to defaults). */
void atm_config_load(atm_config_t *cfg);

/* The one global config instance, filled by atm_config_load() in app_main. */
extern atm_config_t g_cfg;

bool atm_slave_configured(uint8_t addr);
