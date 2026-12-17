#include "target_store.h"
#include <stdio.h>
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "storage";
static nvs_handle_t s_h;
static bool s_ok;

void target_store_init(void)
{
    s_ok = (nvs_open("targets", NVS_READWRITE, &s_h) == ESP_OK);
    if (!s_ok) ESP_LOGE(TAG, "failed to open targets namespace");
}

static void key_for(uint8_t addr, char *key, size_t sz)
{
    snprintf(key, sz, "t%u", addr);
}

bool target_load(uint8_t addr, uint32_t *value)
{
    if (!s_ok) return false;
    char key[8];
    key_for(addr, key, sizeof(key));
    if (nvs_get_u32(s_h, key, value) != ESP_OK) return false;
    ESP_LOGI(TAG, "loaded target addr %u: %u", addr, (unsigned)*value);
    return true;
}

void target_save(uint8_t addr, uint32_t value)
{
    if (!s_ok) return;
    char key[8];
    key_for(addr, key, sizeof(key));
    if (nvs_set_u32(s_h, key, value) == ESP_OK && nvs_commit(s_h) == ESP_OK) {
        ESP_LOGI(TAG, "saved target addr %u: %u", addr, (unsigned)value);
    } else {
        ESP_LOGE(TAG, "save failed addr %u", addr);
    }
}
