/*
 * Spider Farmer GGS Controller -> MQTT bridge (ESP32)
 *
 * Standalone alternative to the Docker bridge for those without a Linux box
 * near the controller. Connects to the GGS over BLE, parses the auto-pushed
 * getDevSta telemetry (firmware 3.2 schema: blower / light / light2 / sensor),
 * and publishes to MQTT with Home Assistant auto-discovery.
 *
 * Read-only. See ../docs/PROTOCOL.md for why control is not implemented.
 *
 * Board:    ESP32 (WROOM-32, NodeMCU-32, or ESP32-S3). NOT ESP8266 (no BLE).
 * Libraries (Library Manager):
 *   - PubSubClient (Nick O'Leary)
 *   - ArduinoJson  (Benoit Blanchon, v6 or v7)
 *   BLE libs ship with the ESP32 core.
 *
 * S3 note: enable "USB CDC On Boot" for serial output.
 *
 * This sketch parses only the raw (un-framed) getDevSta messages. The framed
 * getSysSta diagnostics (0xAA 0xAA) are skipped here for simplicity; the Docker
 * bridge handles them. With MTU 517 a getDevSta arrives in a single notification.
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <BLEDevice.h>
#include <ArduinoJson.h>

// ====================== CONFIG ======================
static const char* WIFI_SSID = "YOUR_WIFI_SSID";
static const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

static const char* MQTT_HOST = "192.168.1.100";
static const int   MQTT_PORT = 1883;
static const char* MQTT_USER = "mqtt-user";
static const char* MQTT_PASS = "changeme";

// Controller BLE MAC (lowercase). Find it with tools/ggs_ble_lab.py --scan
static const char* BLE_ADDRESS = "xx:xx:xx:xx:xx:xx";

static const char* DEVICE_ID    = "ggs_xxxxxxxxxxxx";   // stable id for topics
static const char* DEVICE_NAME  = "Spider Farmer GGS";
static const char* DISC_PREFIX  = "homeassistant";
// ====================================================

static BLEUUID SVC_UUID   ("0000ff00-0000-1000-8000-00805f9b34fb");
static BLEUUID NOTIFY_UUID ("0000ff01-0000-1000-8000-00805f9b34fb");

WiFiClient   wifiClient;
PubSubClient mqtt(wifiClient);

static BLEAddress*               bleAddr   = nullptr;
static BLERemoteCharacteristic*  notifyChr = nullptr;
static BLEClient*                bleClient = nullptr;
static bool                      bleReady  = false;

String stateTopic, availTopic;

// ---- publish one HA discovery config ----
void publishDisc(const char* comp, const char* key, const char* name,
                 const char* unit, const char* devClass, const char* extra) {
  StaticJsonDocument<512> d;
  d["name"] = name;
  d["uniq_id"] = String(DEVICE_ID) + "_" + key;
  d["obj_id"]  = String(DEVICE_ID) + "_" + key;
  d["stat_t"]  = stateTopic;
  d["val_tpl"] = String("{{ value_json.") + key + " }}";
  d["avty_t"]  = availTopic;
  if (unit && unit[0])         d["unit_of_meas"] = unit;
  if (devClass && devClass[0]) d["dev_cla"] = devClass;
  if (extra && extra[0]) {     // crude on/off payloads for binary_sensors
    d["pl_on"] = "1"; d["pl_off"] = "0";
  }
  JsonObject dev = d.createNestedObject("dev");
  JsonArray ids = dev.createNestedArray("ids"); ids.add(DEVICE_ID);
  dev["name"] = DEVICE_NAME; dev["mf"] = "Spider Farmer"; dev["mdl"] = "GGS Controller";

  String topic = String(DISC_PREFIX) + "/" + comp + "/" + DEVICE_ID + "/" + key + "/config";
  String out; serializeJson(d, out);
  mqtt.publish(topic.c_str(), out.c_str(), true);
}

void publishAllDiscovery() {
  publishDisc("sensor","temp","Temperature","°C","temperature","");
  publishDisc("sensor","humi","Humidity","%","humidity","");
  publishDisc("sensor","vpd","VPD","kPa","","");
  publishDisc("sensor","light_level","Light Level","%","","");
  publishDisc("sensor","light2_level","Light 2 Level","%","","");
  publishDisc("sensor","blower_level","Blower Level","%","","");
  publishDisc("binary_sensor","light_on","Light","","light","x");
  publishDisc("binary_sensor","blower_on","Blower","","running","x");
  publishDisc("binary_sensor","is_day","Day Period","","","x");
}

// ---- BLE notify callback ----
void onNotify(BLERemoteCharacteristic* c, uint8_t* data, size_t len, bool isNotify) {
  if (len < 2) return;
  if (data[0] == 0xAA && data[1] == 0xAA) return;   // skip framed getSysSta
  if (data[0] != '{') return;                       // expect raw JSON

  StaticJsonDocument<512> doc;
  if (deserializeJson(doc, data, len)) return;
  if (strcmp(doc["method"] | "", "getDevSta") != 0) return;

  JsonObject dd = doc["data"];
  StaticJsonDocument<256> out;
  out["temp"]         = dd["sensor"]["temp"];
  out["humi"]         = dd["sensor"]["humi"];
  out["vpd"]          = dd["sensor"]["vpd"];
  out["is_day"]       = dd["sensor"]["isDaySensor"];
  out["light_on"]     = dd["light"]["on"];
  out["light_level"]  = dd["light"]["level"];
  out["light2_level"] = dd["light2"]["level"];
  out["blower_on"]    = dd["blower"]["on"];
  out["blower_level"] = dd["blower"]["level"];

  String s; serializeJson(out, s);
  mqtt.publish(stateTopic.c_str(), s.c_str(), true);
}

bool connectBLE() {
  Serial.printf("BLE connecting to %s\n", BLE_ADDRESS);
  bleClient = BLEDevice::createClient();
  if (!bleClient->connect(*bleAddr)) { Serial.println("BLE connect failed"); return false; }
  bleClient->setMTU(517);

  BLERemoteService* svc = bleClient->getService(SVC_UUID);
  if (!svc) { Serial.println("FF00 service not found"); bleClient->disconnect(); return false; }
  notifyChr = svc->getCharacteristic(NOTIFY_UUID);
  if (!notifyChr || !notifyChr->canNotify()) { Serial.println("FF01 notify missing"); bleClient->disconnect(); return false; }

  notifyChr->registerForNotify(onNotify);   // writes CCCD 0x2902 automatically
  Serial.println("BLE ready, streaming");
  return true;
}

void ensureMQTT() {
  while (!mqtt.connected()) {
    Serial.print("MQTT connecting... ");
    String cid = String(DEVICE_ID) + "_esp32";
    if (mqtt.connect(cid.c_str(), MQTT_USER, MQTT_PASS,
                     availTopic.c_str(), 0, true, "offline")) {
      Serial.println("ok");
      mqtt.publish(availTopic.c_str(), "online", true);
      publishAllDiscovery();
    } else {
      Serial.printf("rc=%d, retry in 3s\n", mqtt.state());
      delay(3000);
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  stateTopic = String("gssbridge/") + DEVICE_ID + "/state";
  availTopic = String("gssbridge/") + DEVICE_ID + "/availability";

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(400); Serial.print("."); }
  Serial.printf(" %s\n", WiFi.localIP().toString().c_str());

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(768);   // discovery configs exceed the 256B default

  BLEDevice::init("");
  bleAddr = new BLEAddress(BLE_ADDRESS);

  ensureMQTT();
  bleReady = connectBLE();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { WiFi.reconnect(); delay(500); return; }
  if (!mqtt.connected()) ensureMQTT();
  mqtt.loop();

  if (!bleClient || !bleClient->isConnected()) {
    mqtt.publish(availTopic.c_str(), "offline", true);
    bleReady = connectBLE();
    if (bleReady) mqtt.publish(availTopic.c_str(), "online", true);
    else delay(5000);
  }
  delay(50);
}
