#include "ota.h"

#include <string.h>
#include "atm_config.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "ota";

const char *ota_running_version(void)
{
    return esp_app_get_description()->version;
}

static bool fetch_server_version(char *out, size_t out_sz)
{
    char url[256];
    snprintf(url, sizeof(url), "%s/%s", g_cfg.update_url, CONFIG_ATM_OTA_VERSION_FILE);

    esp_http_client_config_t hc = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
    };
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    if (!c) return false;

    bool ok = false;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        int n = esp_http_client_read(c, out, out_sz - 1);
        if (status == 200 && n > 0) {
            out[n] = '\0';
            /* trim whitespace */
            while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) out[--n] = '\0';
            ok = n > 0;
        } else {
            ESP_LOGW(TAG, "version fetch: HTTP %d", status);
        }
    }
    esp_http_client_cleanup(c);
    return ok;
}

void ota_check_and_update(void)
{
    char server_ver[32] = {0};
    if (!fetch_server_version(server_ver, sizeof(server_ver))) {
        ESP_LOGW(TAG, "could not read server version - skipping OTA");
        return;
    }
    const char *local = ota_running_version();
    if (!strcmp(server_ver, local)) {
        ESP_LOGI(TAG, "firmware up to date (%s)", local);
        return;
    }

    /* Loop guard: if we already tried this exact version and are still not on
     * it (e.g. published binary's PROJECT_VER doesn't match idf_version.txt),
     * don't reboot-loop forever. */
    nvs_handle_t h;
    char tried[32] = {0};
    size_t tl = sizeof(tried);
    bool have_nvs = (nvs_open("ota", NVS_READWRITE, &h) == ESP_OK);
    if (have_nvs && nvs_get_str(h, "tried", tried, &tl) == ESP_OK && !strcmp(tried, server_ver)) {
        ESP_LOGW(TAG, "already attempted %s but still running %s - skipping", server_ver, local);
        nvs_close(h);
        return;
    }
    if (have_nvs) nvs_close(h);

    ESP_LOGW(TAG, "new firmware %s (running %s) - downloading", server_ver, local);

    char url[256];
    snprintf(url, sizeof(url), "%s/%s", g_cfg.update_url, CONFIG_ATM_OTA_FIRMWARE_FILE);
    esp_http_client_config_t hc = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 60000,       /* GSM is slow; per-read timeout */
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t oc = { .http_config = &hc };

    /* The download can take minutes over 2G - take this task off the TWDT. */
    bool was_subscribed = (esp_task_wdt_status(NULL) == ESP_OK);
    if (was_subscribed) esp_task_wdt_delete(NULL);
    esp_err_t err = esp_https_ota(&oc);
    if (was_subscribed) esp_task_wdt_add(NULL);

    if (err == ESP_OK) {
        /* Record only on success so failed downloads are retried, while a
         * version that installs but boots as something else can't loop. */
        if (nvs_open("ota", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "tried", server_ver);
            nvs_commit(h);
            nvs_close(h);
        }
        ESP_LOGW(TAG, "OTA written - rebooting into %s", server_ver);
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s - staying on %s", esp_err_to_name(err), local);
}
