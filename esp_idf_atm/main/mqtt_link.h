#pragma once
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

typedef struct {
    char    type[24];        /* "success", "valve_open", ... */
    uint8_t addr;
    bool    litres_is_number;
    double  litres;
} atm_cmd_t;

/* Starts the MQTT client. Parsed commands land on cmd_queue (atm_cmd_t items).
 * cancel_dispense / valve_close also set the immediate cancel flag so a running
 * batch stops without waiting for the queue. */
void mqtt_link_start(QueueHandle_t cmd_queue);

bool mqtt_link_connected(void);

/* Non-blocking, QoS 1, on the device's pub topic. */
void mqtt_link_publish(const char *json);
