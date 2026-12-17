#include "net_manager.h"

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netdb.h>
#include "atm_config.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_modem_api.h"
#include "esp_netif.h"
#include "esp_netif_ppp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "net";

#define BIT_GOT_IP  BIT0
#define BIT_LOST    BIT1

static EventGroupHandle_t s_ev;
static net_transport_t    s_current = NET_NONE;
static volatile bool      s_up;

/* ------------------------------------------------------------------ */
/* Reachability: link-up isn't enough, we need the broker specifically. */
static bool broker_reachable(void)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port[8];
    snprintf(port, sizeof(port), "%u", g_cfg.mqtt_port);
    if (getaddrinfo(g_cfg.mqtt_host, port, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "broker DNS failed");
        return false;
    }
    bool ok = false;
    int s = socket(res->ai_family, res->ai_socktype, 0);
    if (s >= 0) {
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
        connect(s, res->ai_addr, res->ai_addrlen);
        fd_set wr;
        FD_ZERO(&wr);
        FD_SET(s, &wr);
        struct timeval tv = { .tv_sec = 5 };
        if (select(s + 1, NULL, &wr, NULL, &tv) > 0) {
            int err = 0;
            socklen_t len = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
            ok = (err == 0);
        }
        close(s);
    }
    freeaddrinfo(res);
    if (!ok) ESP_LOGW(TAG, "broker unreachable");
    return ok;
}

/* ------------------------------------------------------------------ */
/* WiFi */
static esp_netif_t *s_sta_netif;
static bool s_wifi_inited, s_wifi_started;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_current == NET_WIFI) s_up = false;
        xEventGroupSetBits(s_ev, BIT_LOST);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_ev, BIT_GOT_IP);
    }
}

static void wifi_stop(void)
{
    if (s_wifi_started) {
        esp_wifi_disconnect();
        esp_wifi_stop();
        s_wifi_started = false;
    }
}

static bool wifi_up(void)
{
    if (!s_wifi_inited) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        s_wifi_inited = true;
    }

    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, g_cfg.wifi_ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, g_cfg.wifi_pass, sizeof(wc.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));

    xEventGroupClearBits(s_ev, BIT_GOT_IP | BIT_LOST);
    if (!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_wifi_started = true;
    }
    esp_wifi_connect();

    EventBits_t b = xEventGroupWaitBits(s_ev, BIT_GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));
    if (!(b & BIT_GOT_IP)) {
        ESP_LOGW(TAG, "WiFi association timed out");
        return false;
    }
    esp_netif_set_default_netif(s_sta_netif);
    return true;
}

/* ------------------------------------------------------------------ */
/* GSM / PPP over SIM800L */
static esp_netif_t *s_ppp_netif;
static esp_modem_dce_t *s_dce;

static void ppp_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_PPP_GOT_IP) {
        xEventGroupSetBits(s_ev, BIT_GOT_IP);
    } else if (base == IP_EVENT && id == IP_EVENT_PPP_LOST_IP) {
        if (s_current == NET_GSM) s_up = false;
        xEventGroupSetBits(s_ev, BIT_LOST);
    } else if (base == NETIF_PPP_STATUS && id != NETIF_PPP_ERRORNONE) {
        ESP_LOGW(TAG, "PPP status event %d", (int)id);
        if (s_current == NET_GSM) s_up = false;
    }
}

static void modem_power_cycle(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << CONFIG_ATM_MODEM_PWR_PIN) | (1ULL << CONFIG_ATM_MODEM_PWRKEY_PIN) |
                        (1ULL << CONFIG_ATM_MODEM_RST_PIN),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(CONFIG_ATM_MODEM_PWR_PIN, 1);
    gpio_set_level(CONFIG_ATM_MODEM_RST_PIN, 1);
    gpio_set_level(CONFIG_ATM_MODEM_PWRKEY_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_level(CONFIG_ATM_MODEM_PWRKEY_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(1000));
    gpio_set_level(CONFIG_ATM_MODEM_PWRKEY_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(3000));   /* let the SIM800L boot */
}

static void gsm_teardown(void)
{
    if (s_dce) {
        esp_modem_set_mode(s_dce, ESP_MODEM_MODE_COMMAND);
        esp_modem_destroy(s_dce);
        s_dce = NULL;
    }
    if (s_ppp_netif) {
        esp_netif_destroy(s_ppp_netif);
        s_ppp_netif = NULL;
    }
}

static bool gsm_up(void)
{
    gsm_teardown();
    modem_power_cycle();

    esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_PPP();
    s_ppp_netif = esp_netif_new(&ncfg);
    if (!s_ppp_netif) return false;
    if (g_cfg.gsm_user[0]) {
        esp_netif_ppp_set_auth(s_ppp_netif, NETIF_PPP_AUTHTYPE_PAP, g_cfg.gsm_user, g_cfg.gsm_pass);
    }

    esp_modem_dte_config_t dte = ESP_MODEM_DTE_DEFAULT_CONFIG();
    dte.uart_config.port_num   = UART_NUM_1;
    dte.uart_config.tx_io_num  = CONFIG_ATM_MODEM_TX_PIN;
    dte.uart_config.rx_io_num  = CONFIG_ATM_MODEM_RX_PIN;
    dte.uart_config.baud_rate  = 115200;
    dte.uart_config.flow_control = ESP_MODEM_FLOW_CONTROL_NONE;
    dte.uart_config.rx_buffer_size = 2048;
    dte.uart_config.tx_buffer_size = 1024;
    dte.uart_config.event_queue_size = 30;
    dte.task_stack_size = 4096;

    static char apn[32];
    strlcpy(apn, g_cfg.apn, sizeof(apn));
    esp_modem_dce_config_t dce_cfg = ESP_MODEM_DCE_DEFAULT_CONFIG(apn);

    s_dce = esp_modem_new_dev(ESP_MODEM_DCE_SIM800, &dte, &dce_cfg, s_ppp_netif);
    if (!s_dce) {
        ESP_LOGE(TAG, "esp_modem_new_dev failed");
        return false;
    }

    bool alive = false;
    for (int i = 0; i < 20 && !alive; i++) {
        alive = (esp_modem_sync(s_dce) == ESP_OK);
        if (!alive) vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (!alive) {
        ESP_LOGE(TAG, "modem not responding to AT");
        return false;
    }

    xEventGroupClearBits(s_ev, BIT_GOT_IP | BIT_LOST);

    /* Dialling fails until the modem has registered; retry for ~2 minutes. */
    for (int i = 0; i < 24; i++) {
        ESP_LOGI(TAG, "GSM: entering data mode (%d/24)", i + 1);
        if (esp_modem_set_mode(s_dce, ESP_MODEM_MODE_DATA) == ESP_OK) {
            EventBits_t b = xEventGroupWaitBits(s_ev, BIT_GOT_IP, pdFALSE, pdFALSE, pdMS_TO_TICKS(30000));
            if (b & BIT_GOT_IP) {
                esp_netif_set_default_netif(s_ppp_netif);
                esp_netif_dns_info_t dns;
                if (esp_netif_get_dns_info(s_ppp_netif, ESP_NETIF_DNS_MAIN, &dns) != ESP_OK ||
                    dns.ip.u_addr.ip4.addr == 0) {
                    dns.ip.type = ESP_IPADDR_TYPE_V4;
                    dns.ip.u_addr.ip4.addr = esp_ip4addr_aton("8.8.8.8");
                    esp_netif_set_dns_info(s_ppp_netif, ESP_NETIF_DNS_MAIN, &dns);
                }
                return true;
            }
            esp_modem_set_mode(s_dce, ESP_MODEM_MODE_COMMAND);
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    ESP_LOGE(TAG, "GSM never reached connected state");
    return false;
}

/* ------------------------------------------------------------------ */
void net_init(void)
{
    s_ev = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP, ppp_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP, ppp_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(NETIF_PPP_STATUS, ESP_EVENT_ANY_ID, ppp_event, NULL));
}

bool net_connect(void)
{
    s_up = false;
    s_current = NET_NONE;

    if (g_cfg.wifi_mode) {
        ESP_LOGI(TAG, "trying WiFi");
        if (wifi_up() && broker_reachable()) {
            gsm_teardown();   /* release the modem while on WiFi */
            s_current = NET_WIFI;
            s_up = true;
            ESP_LOGI(TAG, "WiFi OK");
            return true;
        }
        ESP_LOGW(TAG, "WiFi unavailable - falling back to GSM");
        wifi_stop();
    }

    if (gsm_up()) {
        s_current = NET_GSM;
        s_up = true;
        ESP_LOGI(TAG, "GSM OK");
        return true;
    }
    return false;
}

bool net_is_up(void)             { return s_up; }
net_transport_t net_current(void) { return s_current; }

const char *net_transport_name(net_transport_t t)
{
    switch (t) {
    case NET_WIFI: return "wifi";
    case NET_GSM:  return "gsm";
    default:       return "none";
    }
}
