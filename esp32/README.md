# ESP32 firmware path

Standalone bridge for setups without a Linux box near the controller. The ESP32
holds the BLE link and publishes to MQTT with Home Assistant auto-discovery.

## Build
1. Arduino IDE → install **ESP32 by Espressif** (Board Manager).
2. Library Manager → install **PubSubClient** and **ArduinoJson** (v6 or v7).
3. Open `ggs_bridge.ino`, edit the `CONFIG` block (Wi-Fi, MQTT, `BLE_ADDRESS`,
   `DEVICE_ID`). Find the MAC with `tools/ggs_ble_lab.py --scan`.
4. Select your ESP32 board and flash.
   - **ESP32-S3:** enable *USB CDC On Boot* for serial; you may need to hold BOOT
     and tap RESET to enter download mode on the first flash.

## Notes
- The controller allows **one BLE central**; run either the ESP32 *or* the Docker
  bridge against a given controller, not both.
- This sketch parses the raw `getDevSta` telemetry only; the framed `getSysSta`
  diagnostics are skipped here (the Docker bridge handles them).
- Entities appear automatically in Home Assistant once the MQTT integration is
  configured against the same broker.
