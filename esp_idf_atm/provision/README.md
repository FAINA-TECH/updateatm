# Per-device provisioning

One firmware binary serves every device. Identity and connection settings live in the
`devcfg` NVS partition (0x12000, 0x6000 bytes), kept separate from `nvs` so re-provisioning
never wipes the saved dispense targets.

1. Copy `device_template.csv` to `device_<ID>.csv` and edit `dev_id`, `slaves`, etc.
   `slaves` is hex, one byte per Modbus address: `[23, 3, 46]` -> `17032e`, `[53]` -> `35`.
2. Generate and flash (from an IDF shell):

       python -m esp_idf_nvs_partition_gen generate device_FQX_SM_100023.csv devcfg.bin 0x6000
       esptool.py --chip esp32 -p COMx write_flash 0x12000 devcfg.bin

Keys: dev_id, slaves, mqtt_host, mqtt_port, apn, gsm_user, gsm_pass, wifi_en, wifi_ssid,
wifi_pass, upload_s, min_flow10 (L/min x10), wd_grace_s, max_resume, update_url, cfg_ver.

# OTA release

Build, then publish to the update repo (kept separate from the MicroPython `version.txt`):

    build/atm_idf.bin  ->  <update_url>/atm_idf.bin
    echo -n 1.0.1      ->  <update_url>/idf_version.txt     (must equal PROJECT_VER in CMakeLists.txt)
