#include "modbus_meter.h"

#include <string.h>
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "meter";

#define RS485_UART      UART_NUM_2
#define RS485_BAUD      9600
#define RESP_TIMEOUT_MS 1500   /* original: 15 x 100 ms */

static SemaphoreHandle_t s_bus_lock;

static uint16_t crc16(const uint8_t *d, size_t n)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
        }
    }
    return crc;
}

static bool crc_ok(const uint8_t *f, size_t n)
{
    if (n < 3) return false;
    uint16_t rx = f[n - 2] | (f[n - 1] << 8);
    return crc16(f, n - 2) == rx;
}

void meter_init(void)
{
    s_bus_lock = xSemaphoreCreateMutex();

    uart_parity_t parity =
#if CONFIG_ATM_RS485_PARITY_ODD
        UART_PARITY_ODD;
#elif CONFIG_ATM_RS485_PARITY_EVEN
        UART_PARITY_EVEN;
#else
        UART_PARITY_DISABLE;
#endif
    const uart_config_t cfg = {
        .baud_rate = RS485_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = parity,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(RS485_UART, 256, 256, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(RS485_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(RS485_UART, CONFIG_ATM_RS485_TX_PIN, CONFIG_ATM_RS485_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
}

/* One request/response transaction. Serialised by a mutex so no two tasks can
 * ever interleave on the bus. */
static bool transact(const uint8_t *req, size_t req_len, uint8_t *resp, size_t exp_len)
{
    xSemaphoreTake(s_bus_lock, portMAX_DELAY);

    uart_flush_input(RS485_UART);
    vTaskDelay(pdMS_TO_TICKS(50));
    uart_write_bytes(RS485_UART, (const char *)req, req_len);
    uart_wait_tx_done(RS485_UART, pdMS_TO_TICKS(200));
    int n = uart_read_bytes(RS485_UART, resp, exp_len, pdMS_TO_TICKS(RESP_TIMEOUT_MS));

    xSemaphoreGive(s_bus_lock);

    return n == (int)exp_len && crc_ok(resp, exp_len) && resp[0] == req[0] && resp[1] == req[1];
}

static size_t build_read(uint8_t *f, uint8_t addr, uint16_t reg, uint16_t count)
{
    f[0] = addr; f[1] = 0x03;
    f[2] = reg >> 8; f[3] = reg & 0xFF;
    f[4] = count >> 8; f[5] = count & 0xFF;
    uint16_t c = crc16(f, 6);
    f[6] = c & 0xFF; f[7] = c >> 8;
    return 8;
}

static bool write_register(uint8_t addr, uint16_t reg, uint16_t value)
{
    uint8_t f[11];
    f[0] = addr; f[1] = 0x10;
    f[2] = reg >> 8; f[3] = reg & 0xFF;
    f[4] = 0x00; f[5] = 0x01; f[6] = 0x02;
    f[7] = value >> 8; f[8] = value & 0xFF;
    uint16_t c = crc16(f, 9);
    f[9] = c & 0xFF; f[10] = c >> 8;
    uint8_t resp[8];
    return transact(f, sizeof(f), resp, sizeof(resp));
}

bool meter_read_flow(uint8_t addr, uint32_t *litres)
{
    uint8_t req[8], resp[9];
    size_t n = build_read(req, addr, 0x000E, 2);
    if (!transact(req, n, resp, sizeof(resp))) return false;
    uint32_t low  = (resp[3] << 8) | resp[4];
    uint32_t high = (resp[5] << 8) | resp[6];
    *litres = (high << 16) | low;
    return true;
}

valve_state_t meter_read_valve(uint8_t addr)
{
    uint8_t req[8], resp[7];
    size_t n = build_read(req, addr, 0x0060, 1);
    if (!transact(req, n, resp, sizeof(resp))) return VALVE_UNKNOWN;
    switch (resp[4] & 0x03) {
    case 0x01: return VALVE_OPEN;
    case 0x02: return VALVE_CLOSED;
    default:   return VALVE_UNKNOWN;
    }
}

bool meter_read_health(uint8_t addr, meter_health_t *out)
{
    uint8_t req[8], resp[7];
    size_t n = build_read(req, addr, 0x0001, 1);
    if (!transact(req, n, resp, sizeof(resp))) return false;
    uint16_t st = (resp[3] << 8) | resp[4];
    out->known        = true;
    out->battery_low  = st & 0x0001;
    out->pipe_empty   = st & 0x0002;
    out->sensor_error = st & 0x0010;
    return true;
}

bool meter_get_volume(uint8_t addr, uint32_t *litres)
{
    for (int i = 0; i < 5; i++) {
        if (meter_read_flow(addr, litres)) return true;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

valve_state_t meter_get_valve(uint8_t addr, int retries)
{
    for (int i = 0; i < retries; i++) {
        valve_state_t s = meter_read_valve(addr);
        if (s != VALVE_UNKNOWN) return s;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return VALVE_UNKNOWN;
}

meter_health_t meter_get_health(uint8_t addr, int retries)
{
    meter_health_t h = {0};
    for (int i = 0; i < retries; i++) {
        if (meter_read_health(addr, &h)) return h;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    memset(&h, 0, sizeof(h));
    return h;   /* known == false */
}

bool meter_open_valve(uint8_t addr)
{
    bool ok = write_register(addr, 0x0060, 0x0001);
    vTaskDelay(pdMS_TO_TICKS(500));
    if (!ok) ESP_LOGW(TAG, "open valve addr %u: no ack", addr);
    return ok;
}

/* Closing is the safe direction: retry until the meter acknowledges. */
bool meter_close_valve(uint8_t addr)
{
    bool ok = false;
    for (int i = 0; i < 3 && !ok; i++) {
        ok = write_register(addr, 0x0060, 0x0002);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (!ok) ESP_LOGE(TAG, "close valve addr %u: NO ACK after 3 tries", addr);
    return ok;
}

const char *valve_state_str(valve_state_t s)
{
    switch (s) {
    case VALVE_OPEN:   return "Open";
    case VALVE_CLOSED: return "Closed";
    default:           return "Unknown";
    }
}
