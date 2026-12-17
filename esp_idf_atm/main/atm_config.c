#include "atm_config.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#define CFG_PART "devcfg"
#define CFG_NS   "cfg"

static const char *TAG = "config";

atm_config_t g_cfg;

static void get_str(nvs_handle_t h, const char *key, char *dst, size_t dst_sz, const char *def)
{
    size_t len = dst_sz;
    if (!h || nvs_get_str(h, key, dst, &len) != ESP_OK) {
        snprintf(dst, dst_sz, "%s", def);
    }
}

static uint32_t get_u32(nvs_handle_t h, const char *key, uint32_t def)
{
    uint32_t v;
    if (h && nvs_get_u32(h, key, &v) == ESP_OK) return v;
    return def;
}

static void parse_slave_list(const char *s, atm_config_t *cfg)
{
    cfg->n_slaves = 0;
    while (*s && cfg->n_slaves < ATM_MAX_SLAVES) {
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s) break;
        if (v >= 1 && v <= 247) cfg->slaves[cfg->n_slaves++] = (uint8_t)v;
        s = (*end == ',') ? end + 1 : end;
    }
}

/* "FQX_SM_100010" -> "FQX_SM@100010" (replace last '_' with '@'), else unchanged. */
static void derive_mqtt_password(const char *id, char *dst, size_t sz)
{
    snprintf(dst, sz, "%s", id);
    char *us = strrchr(dst, '_');
    if (us) *us = '@';
}

void atm_config_load(atm_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    nvs_handle_t h = 0;
    esp_err_t err = nvs_flash_init_partition(CFG_PART);
    if (err == ESP_OK) {
        err = nvs_open_from_partition(CFG_PART, CFG_NS, NVS_READONLY, &h);
    }
    cfg->from_nvs = (err == ESP_OK);
    if (!cfg->from_nvs) {
        h = 0;
        ESP_LOGW(TAG, "devcfg partition not provisioned (%s) - using Kconfig defaults. "
                      "Flash a per-device config before deploying!", esp_err_to_name(err));
    }

    get_str(h, "dev_id", cfg->device_id, sizeof(cfg->device_id), CONFIG_ATM_DEFAULT_DEVICE_ID);

    size_t blen = ATM_MAX_SLAVES;
    if (h && nvs_get_blob(h, "slaves", cfg->slaves, &blen) == ESP_OK && blen > 0) {
        cfg->n_slaves = (uint8_t)blen;
    } else {
        parse_slave_list(CONFIG_ATM_DEFAULT_SLAVES, cfg);
    }

    get_str(h, "mqtt_host", cfg->mqtt_host, sizeof(cfg->mqtt_host), CONFIG_ATM_DEFAULT_BROKER_HOST);
    cfg->mqtt_port = (uint16_t)get_u32(h, "mqtt_port", CONFIG_ATM_DEFAULT_BROKER_PORT);

    get_str(h, "apn",      cfg->apn,      sizeof(cfg->apn),      CONFIG_ATM_DEFAULT_APN);
    get_str(h, "gsm_user", cfg->gsm_user, sizeof(cfg->gsm_user), "");
    get_str(h, "gsm_pass", cfg->gsm_pass, sizeof(cfg->gsm_pass), "");

    get_str(h, "wifi_ssid", cfg->wifi_ssid, sizeof(cfg->wifi_ssid), "");
    get_str(h, "wifi_pass", cfg->wifi_pass, sizeof(cfg->wifi_pass), "");
    cfg->wifi_mode = get_u32(h, "wifi_en", 0) != 0 && cfg->wifi_ssid[0] != '\0';

    cfg->upload_interval_s  = get_u32(h, "upload_s",   3600);
    cfg->min_flow_lpm_x10   = get_u32(h, "min_flow10", 10);   /* 1.0 L/min */
    cfg->watchdog_grace_s   = get_u32(h, "wd_grace_s", 300);
    cfg->max_auto_resume_l  = get_u32(h, "max_resume", 1000);
    if (cfg->min_flow_lpm_x10 == 0) cfg->min_flow_lpm_x10 = 10;

    get_str(h, "update_url", cfg->update_url, sizeof(cfg->update_url), CONFIG_ATM_DEFAULT_UPDATE_URL);
    get_str(h, "cfg_ver", cfg->config_version, sizeof(cfg->config_version), "idf-1");

    if (h) nvs_close(h);

    /* Auto-generated MQTT identity, same scheme as globals.py */
    snprintf(cfg->mqtt_user, sizeof(cfg->mqtt_user), "%s", cfg->device_id);
    derive_mqtt_password(cfg->device_id, cfg->mqtt_pass, sizeof(cfg->mqtt_pass));
    snprintf(cfg->pub_topic, sizeof(cfg->pub_topic),
             "smartmeter/%s/pub/controlcomm/message", cfg->device_id);
    for (int i = 0; i < cfg->n_slaves; i++) {
        snprintf(cfg->sub_topics[i], sizeof(cfg->sub_topics[i]),
                 "smartmeter/%s-%u/sub/controlcomm/message", cfg->device_id, cfg->slaves[i]);
    }

    ESP_LOGI(TAG, "device=%s slaves=%u broker=%s:%u wifi=%d upload=%us",
             cfg->device_id, cfg->n_slaves, cfg->mqtt_host, cfg->mqtt_port,
             cfg->wifi_mode, (unsigned)cfg->upload_interval_s);
}

bool atm_slave_configured(uint8_t addr)
{
    for (int i = 0; i < g_cfg.n_slaves; i++) {
        if (g_cfg.slaves[i] == addr) return true;
    }
    return false;
}
