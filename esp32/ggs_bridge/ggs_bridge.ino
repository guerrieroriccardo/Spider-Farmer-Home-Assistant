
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
 *   - ArduinoJson  (Benoit Blanchon, v7 — uses the JsonDocument API)
 *   BLE libs ship with the ESP32 core (verified on core 3.3.10).
 *
 * S3 note: enable "USB CDC On Boot" for serial output.
 *
 * getDevSta is raw JSON (starts with '{'); getSysSta is framed (0xAA) and ignored.
 * On the ESP32-S3 tested here, getMTU() reports 500 but the controller still only
 * delivers ~273 B of getDevSta per notification (as if the MTU were 276), so the
 * trailing "blower" block never arrives — an MTU asymmetry we could not beat from
 * the sketch (see esp32/README.md). We parse whatever bytes we get by scanning the
 * text, so temp/humi/vpd/light/light2 always publish; blower needs the Docker
 * bridge (BlueZ negotiates the MTU correctly) or possibly a non-S3 board.
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <BLEDevice.h>
#include <ArduinoJson.h>

// ====================== CONFIG ======================
// Secrets (Wi-Fi, MQTT, device MAC/id) live in secrets.h, which is gitignored so
// your network details never get committed. Copy secrets.h.example -> secrets.h
// and fill it in. WIFI_SSID / WIFI_PASS / MQTT_HOST / MQTT_PORT / MQTT_USER /
// MQTT_PASS / BLE_ADDRESS / DEVICE_ID all come from there. The rest is public.
#include "secrets.h"

static const char* DEVICE_NAME = "Spider Farmer GGS";
static const char* DISC_PREFIX = "homeassistant";
// ====================================================

// FF01 notify characteristic (device -> client). We locate it by scanning every
// service instead of hardcoding the parent service UUID — on this firmware
// (pcode 1004, fw 3.2) that service is 0x00FF, not the 0xFF00 the docs guessed.
static BLEUUID NOTIFY_UUID ("0000ff01-0000-1000-8000-00805f9b34fb");
static BLEUUID WRITE_UUID  ("0000ff02-0000-1000-8000-00805f9b34fb");   // client -> device requests

WiFiClient   wifiClient;
PubSubClient mqtt(wifiClient);

static BLEAddress*               bleAddr   = nullptr;
static BLERemoteCharacteristic*  notifyChr = nullptr;
static BLERemoteCharacteristic*  writeChr  = nullptr;
static BLEClient*                bleClient = nullptr;
static bool                      bleReady  = false;
static volatile bool             bleConnected = false;

String stateTopic, availTopic;

// Link-state callbacks. Setting the MTU here (once the link is actually up) is
// what the working reference firmware does; setting it right after connect()
// returned proved unreliable and left the subscription dead.
class ClientCB : public BLEClientCallbacks {
  void onConnect(BLEClient* c)    { c->setMTU(517); bleConnected = true;  Serial.println(">> BLE connected"); }
  void onDisconnect(BLEClient* c) { bleConnected = false; Serial.println(">> BLE disconnected"); }
};

// ---- publish one HA discovery config ----
void publishDisc(const char* comp, const char* key, const char* name,
                 const char* unit, const char* devClass, const char* extra) {
  JsonDocument d;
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
  JsonObject dev = d["dev"].to<JsonObject>();
  JsonArray ids = dev["ids"].to<JsonArray>(); ids.add(DEVICE_ID);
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

// ---- extract "key": <value> occurring after "parent": in the raw text ----
// Tolerant of MTU truncation and pretty-print spaces — no complete JSON required.
static String extractAfter(const String& s, const char* parent, const char* key) {
  int p = s.indexOf(String("\"") + parent + "\"");
  if (p < 0) return "";
  int k = s.indexOf(String("\"") + key + "\"", p);
  if (k < 0) return "";
  int c = s.indexOf(':', k);
  if (c < 0) return "";
  int i = c + 1;
  while (i < (int)s.length() && s[i] == ' ') i++;
  int j = i;
  while (j < (int)s.length() && s[j] != ',' && s[j] != '}' && s[j] != ']') j++;
  String v = s.substring(i, j);
  v.trim();
  return v;
}

// ---- build HA state from a (possibly MTU-truncated) getDevSta payload ----
// Fields near the front (temp/humi/vpd/light) always survive; blower sits at the
// tail and only appears if the whole payload arrives. Publish whatever we got.
void handleJson(const String& js) {
  if (js.indexOf("getDevSta") < 0 || js.indexOf("\"sensor\"") < 0) return;

  JsonDocument out;
  String v;
  v = extractAfter(js, "sensor", "temp");        if (v.length()) out["temp"]         = v.toFloat();
  v = extractAfter(js, "sensor", "humi");        if (v.length()) out["humi"]         = v.toFloat();
  v = extractAfter(js, "sensor", "vpd");         if (v.length()) out["vpd"]          = v.toFloat();
  v = extractAfter(js, "sensor", "isDaySensor"); if (v.length()) out["is_day"]       = v.toInt();
  v = extractAfter(js, "light",  "on");          if (v.length()) out["light_on"]     = v.toInt();
  v = extractAfter(js, "light",  "level");       if (v.length()) out["light_level"]  = v.toInt();
  v = extractAfter(js, "light2", "level");       if (v.length()) out["light2_level"] = v.toInt();
  v = extractAfter(js, "blower", "on");          if (v.length()) out["blower_on"]    = v.toInt();
  v = extractAfter(js, "blower", "level");       if (v.length()) out["blower_level"] = v.toInt();

  if (out.size() == 0) return;
  String s; serializeJson(out, s);
  mqtt.publish(stateTopic.c_str(), s.c_str(), true);
  Serial.printf("  -> published: %s\n", s.c_str());
}

// ---- BLE notify callback ----
// Bluedroid hands a long notification to us in SEVERAL callback chunks, not one.
// That's why getDevSta looked "truncated at 273 B" even with MTU 500 — 273 was
// just the FIRST fragment; the blower tail arrives in a later callback. So we
// accumulate printable bytes across callbacks (like the reference firmware) and
// only parse once the JSON object is complete (braces balanced). Framed getSysSta
// fragments start with 0xAA and are dropped so they can't pollute the buffer.
static String rxBuf;

void onNotify(BLERemoteCharacteristic* c, uint8_t* data, size_t len, bool isNotify) {
  if (len == 0 || data[0] == 0xAA) return;   // ignore empty + framed getSysSta

  // A fragment starting with '{' is the head of a fresh getDevSta. Flush any
  // leftover partial first (so temp/light still publish even if a previous tail
  // never arrived), then start clean. Continuation fragments start mid-JSON.
  if (data[0] == '{') { if (rxBuf.length()) handleJson(rxBuf); rxBuf = ""; }

  for (size_t i = 0; i < len; i++) { char ch = (char)data[i]; if (ch >= 32 && ch <= 126) rxBuf += ch; }
  Serial.printf("  [rx] +%u bytes, first='%c' -> buf=%u\n",
                (unsigned)len, (data[0] >= 32 && data[0] <= 126) ? (char)data[0] : '.',
                (unsigned)rxBuf.length());

  // Complete JSON object? (balanced braces; none appear inside string values here)
  int depth = 0; bool any = false;
  for (size_t i = 0; i < rxBuf.length(); i++) {
    char ch = rxBuf[i];
    if (ch == '{') { depth++; any = true; } else if (ch == '}') depth--;
  }
  if (any && depth == 0) { handleJson(rxBuf); rxBuf = ""; }
  else if (rxBuf.length() > 2000) rxBuf = "";   // overflow guard
}

// Ask the controller for fresh telemetry (a read request written to FF02).
void nudge() {
  if (!writeChr) { Serial.println("FF02 write characteristic missing — cannot request"); return; }
  const char* req = "{\"method\":\"getDevSta\"}";
  writeChr->writeValue((uint8_t*)req, strlen(req), true);
  Serial.println("-> requested getDevSta on FF02");
}

bool connectBLE() {
  Serial.printf("BLE connecting to %s\n", BLE_ADDRESS);
  bleClient = BLEDevice::createClient();
  bleClient->setClientCallbacks(new ClientCB());   // onConnect sets MTU + bleConnected
  if (!bleClient->connect(*bleAddr)) { Serial.println("BLE connect failed"); return false; }
  delay(100);   // let the link settle before service/characteristic discovery

  // Re-issue the ATT MTU exchange now that the link is fully up (onConnect can
  // race service discovery) and report what was actually negotiated. The single-
  // notification limit is MTU-3, so a whole ~290 B getDevSta needs MTU >= ~293.
  // If this prints ~276 the tail (blower) is being truncated — see esp32/README.md.
  bleClient->setMTU(517);
  Serial.printf("negotiated ATT MTU = %u (need >= ~293 for full getDevSta)\n",
                bleClient->getMTU());

  // Find FF01 by scanning every service (the vendor service UUID varies; the
  // characteristic UUID does not).
  notifyChr = nullptr; writeChr = nullptr;
  std::map<std::string, BLERemoteService*>* svcs = bleClient->getServices();
  for (auto const& kv : *svcs) {
    if (!notifyChr) notifyChr = kv.second->getCharacteristic(NOTIFY_UUID);
    if (!writeChr)  writeChr  = kv.second->getCharacteristic(WRITE_UUID);
  }
  if (!notifyChr) {
    Serial.println("FF01 notify characteristic not found. Services present:");
    for (auto const& kv : *svcs) Serial.printf("   %s\n", kv.first.c_str());
    bleClient->disconnect();
    return false;
  }
  if (!notifyChr->canNotify()) { Serial.println("FF01 cannot notify"); bleClient->disconnect(); return false; }

  notifyChr->registerForNotify(onNotify);

  // registerForNotify() is supposed to write the CCCD, but on several ESP32 core
  // versions it silently doesn't — leaving the device subscribed-but-silent. Do
  // it explicitly: 0x2902 = 0x0001 enables notifications.
  BLERemoteDescriptor* cccd = notifyChr->getDescriptor(BLEUUID((uint16_t)0x2902));
  if (cccd) {
    uint8_t on[2] = { 0x01, 0x00 };
    cccd->writeValue(on, 2, true);
    auto rb = cccd->readValue();     // read it back — confirms the device accepted the subscription
    Serial.printf("CCCD (0x2902) written; readback %u byte(s):", (unsigned)rb.length());
    for (size_t i = 0; i < rb.length(); i++) Serial.printf(" %02X", (uint8_t)rb[i]);
    Serial.println();
  } else {
    Serial.println("WARNING: CCCD (0x2902) not found on FF01");
  }

  nudge();   // kick off telemetry immediately (in case auto-push stays silent)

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
      mqtt.publish(availTopic.c_str(), bleConnected ? "online" : "offline", true);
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

  // --- BLE FIRST (experiment B) ---
  // Negotiate the ATT MTU while the WiFi radio is still OFF. WiFi+BLE coexistence
  // can corrupt the MTU exchange at connect time, leaving the device transmitting
  // as if the MTU were ~276 (getDevSta truncated to 273 B, blower lost) even though
  // getMTU() reports 500. Doing the exchange before WiFi powers on gives it a clean
  // shot; the MTU is negotiated once per connection, so a good value should survive
  // WiFi coming up afterward. Watch the "[rx]" size — ~290 = win, still 273 = no dice.
  BLEDevice::init("");
  BLEDevice::setMTU(517);   // raise the LOCAL ATT MTU before any radio contention
  bleAddr = new BLEAddress(BLE_ADDRESS);
  bleReady = connectBLE();  // MTU exchange happens here, WiFi still down

  // --- THEN WiFi + MQTT ---
  // (BLE notifications may start arriving before MQTT is up; those publishes are
  // no-ops until ensureMQTT() connects, then the loop's nudge keeps them flowing.)
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(400); Serial.print("."); }
  WiFi.setSleep(false);   // modem-sleep causes MQTT drops under WiFi+BLE coexistence
  Serial.printf(" %s\n", WiFi.localIP().toString().c_str());

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(768);   // discovery configs exceed the 256B default
  ensureMQTT();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { WiFi.reconnect(); delay(500); return; }
  if (!mqtt.connected()) ensureMQTT();
  mqtt.loop();

  // availability follows the BLE link state (published on change)
  static bool lastAvail = false;
  if (bleConnected != lastAvail) {
    lastAvail = bleConnected;
    mqtt.publish(availTopic.c_str(), bleConnected ? "online" : "offline", true);
  }

  // reconnect BLE when down, throttled to every 8s (like the reference firmware)
  if (!bleConnected) {
    static unsigned long lastTry = 0;
    if (millis() - lastTry > 8000) { lastTry = millis(); connectBLE(); }
  }

  // while connected: refresh telemetry and re-assert availability (guards against
  // a transient MQTT drop leaving HA stuck on the retained LWT "offline")
  if (bleConnected) {
    static unsigned long lastPoll = 0;
    if (millis() - lastPoll > 8000) {
      lastPoll = millis();
      nudge();
      mqtt.publish(availTopic.c_str(), "online", true);
    }
  }

  static unsigned long lastBeat = 0;
  if (millis() - lastBeat > 5000) {
    lastBeat = millis();
    Serial.printf("[hb] ble=%s heap=%u\n", bleConnected ? "up" : "down", (unsigned)ESP.getFreeHeap());
  }
  delay(50);
}
