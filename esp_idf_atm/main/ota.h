#pragma once
#include <stdbool.h>

/* Checks <update_url>/<version file>; if it differs from the running version,
 * downloads <update_url>/<firmware file> into the inactive OTA slot and
 * reboots into it. Returns only if no update was applied. The new image is
 * auto-rolled-back by the bootloader unless it reaches an MQTT connection and
 * marks itself valid. */
void ota_check_and_update(void);

const char *ota_running_version(void);
