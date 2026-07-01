#!/usr/bin/env python3
"""
GGS -> MQTT bridge with Home Assistant auto-discovery.

Reads telemetry from a Spider Farmer GGS controller over BLE (no app, no cloud),
parses the auto-pushed getDevSta / getSysSta messages (handling the 0xAA 0xAA
fragmentation used by firmware 3.2), and publishes to MQTT. Home Assistant
entities are created automatically via MQTT discovery.

Configuration is via environment variables (see .env.example). Reads only:
control is intentionally not implemented because the controller's internal
control loop overrides live setpoint writes (see docs/PROTOCOL.md).
"""

import asyncio
import json
import logging
import os
import sys

try:
    from bleak import BleakClient
    import paho.mqtt.client as mqtt
except ImportError:
    sys.exit("Missing deps. Run:  pip install -r requirements.txt")


def env(name, default=None, required=False):
    v = os.environ.get(name, default)
    if required and not v:
        sys.exit(f"Required environment variable {name} is not set")
    return v


BLE_ADDRESS      = env("GGS_BLE_ADDRESS", required=True).lower()
MQTT_HOST        = env("MQTT_HOST", "127.0.0.1")
MQTT_PORT        = int(env("MQTT_PORT", "1883"))
MQTT_USER        = env("MQTT_USER", "")
MQTT_PASS        = env("MQTT_PASS", "")
DISCOVERY_PREFIX = env("DISCOVERY_PREFIX", "homeassistant")
DEVICE_ID        = env("DEVICE_ID", "ggs_" + BLE_ADDRESS.replace(":", ""))
DEVICE_NAME      = env("DEVICE_NAME", "Spider Farmer GGS")
RECONNECT_DELAY  = int(env("RECONNECT_DELAY", "5"))
LOG_LEVEL        = env("LOG_LEVEL", "INFO").upper()

UUID_NOTIFY = "0000ff01-0000-1000-8000-00805f9b34fb"

STATE_TOPIC = f"gssbridge/{DEVICE_ID}/state"
SYS_TOPIC   = f"gssbridge/{DEVICE_ID}/sys"
AVAIL_TOPIC = f"gssbridge/{DEVICE_ID}/availability"

logging.basicConfig(level=getattr(logging, LOG_LEVEL, logging.INFO),
                    format="%(asctime)s %(levelname)s %(message)s")
log = logging.getLogger("ggs")


# ----------------------- BLE frame reassembly -----------------------
class JsonStreamBuffer:
    """Brace-matched reassembly for raw single-packet JSON notifications."""
    def __init__(self):
        self.buf = bytearray()

    def feed(self, data: bytes):
        self.buf.extend(data)
        out = []
        while True:
            start = self.buf.find(b"{")
            if start == -1:
                self.buf.clear(); break
            if start > 0:
                del self.buf[:start]
            end = self._match(self.buf)
            if end is None:
                break
            chunk = bytes(self.buf[: end + 1]); del self.buf[: end + 1]
            try:
                out.append(json.loads(chunk.decode("utf-8", "replace")))
            except json.JSONDecodeError:
                pass
        return out

    @staticmethod
    def _match(buf):
        depth = 0; in_str = False; esc = False
        for i, b in enumerate(buf):
            c = chr(b)
            if in_str:
                if esc: esc = False
                elif c == "\\": esc = True
                elif c == '"': in_str = False
            elif c == '"': in_str = True
            elif c == "{": depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    return i
        return None


class Reassembler:
    """Handles raw single-packet JSON and 0xAA 0xAA framed/fragmented messages."""
    def __init__(self):
        self.frames = {}
        self.raw = JsonStreamBuffer()

    def feed(self, data: bytes):
        if len(data) >= 20 and data[0] == 0xAA and data[1] == 0xAA:
            return self._framed(data)
        return self.raw.feed(data)

    def _framed(self, data: bytes):
        msgid    = bytes(data[6:10])
        total    = int.from_bytes(data[10:14], "big")
        offset   = int.from_bytes(data[14:18], "big")
        chunklen = int.from_bytes(data[18:20], "big")
        payload  = data[20:20 + chunklen]
        e = self.frames.setdefault(msgid, {"total": total, "end": 0, "buf": bytearray(total)})
        e["buf"][offset:offset + len(payload)] = payload
        e["end"] = max(e["end"], offset + len(payload))
        if e["end"] >= e["total"]:
            whole = bytes(e["buf"]); del self.frames[msgid]
            try:
                return [json.loads(whole.decode("utf-8", "replace"))]
            except json.JSONDecodeError:
                return []
        return []


# ----------------------- parsing -----------------------
def parse_devsta(obj):
    d = obj.get("data", {})
    s = d.get("sensor", {}); li = d.get("light", {}); l2 = d.get("light2", {}); bl = d.get("blower", {})
    return {
        "temp": s.get("temp"), "humi": s.get("humi"), "vpd": s.get("vpd"),
        "is_day": s.get("isDaySensor"),
        "light_on": li.get("on"), "light_level": li.get("level"),
        "light2_level": l2.get("level"),
        "blower_on": bl.get("on"), "blower_level": bl.get("level"),
    }


def parse_syssta(obj):
    sysd = obj.get("data", {}).get("sys", {})
    wifi = sysd.get("wifi", {}); mq = sysd.get("mqtt", {})
    return {
        "rssi": wifi.get("rssi"), "wifi": wifi.get("isConnect"),
        "cloud": mq.get("isConnect"), "uptime": sysd.get("upTime"),
        "ver": sysd.get("ver"),
    }


# ----------------------- HA discovery -----------------------
DEVICE_BLOCK = {
    "identifiers": [DEVICE_ID], "name": DEVICE_NAME,
    "manufacturer": "Spider Farmer", "model": "GGS Controller",
}

ENTITIES = [
    ("sensor", "temp", "Temperature", STATE_TOPIC,
     {"unit_of_measurement": "°C", "device_class": "temperature", "state_class": "measurement"}),
    ("sensor", "humi", "Humidity", STATE_TOPIC,
     {"unit_of_measurement": "%", "device_class": "humidity", "state_class": "measurement"}),
    ("sensor", "vpd", "VPD", STATE_TOPIC,
     {"unit_of_measurement": "kPa", "state_class": "measurement", "icon": "mdi:water-percent"}),
    ("sensor", "light_level", "Light Level", STATE_TOPIC,
     {"unit_of_measurement": "%", "state_class": "measurement", "icon": "mdi:brightness-6"}),
    ("sensor", "light2_level", "Light 2 Level", STATE_TOPIC,
     {"unit_of_measurement": "%", "state_class": "measurement", "icon": "mdi:brightness-6"}),
    ("sensor", "blower_level", "Blower Level", STATE_TOPIC,
     {"unit_of_measurement": "%", "state_class": "measurement", "icon": "mdi:fan"}),
    ("binary_sensor", "light_on", "Light", STATE_TOPIC,
     {"device_class": "light", "payload_on": "1", "payload_off": "0"}),
    ("binary_sensor", "blower_on", "Blower", STATE_TOPIC,
     {"device_class": "running", "payload_on": "1", "payload_off": "0"}),
    ("binary_sensor", "is_day", "Day Period", STATE_TOPIC,
     {"payload_on": "1", "payload_off": "0", "icon": "mdi:weather-sunny"}),
    ("sensor", "rssi", "Wi-Fi Signal", SYS_TOPIC,
     {"unit_of_measurement": "dBm", "device_class": "signal_strength",
      "state_class": "measurement", "entity_category": "diagnostic"}),
    ("binary_sensor", "cloud", "Cloud Connected", SYS_TOPIC,
     {"device_class": "connectivity", "payload_on": "1", "payload_off": "0",
      "entity_category": "diagnostic"}),
    ("binary_sensor", "wifi", "Wi-Fi Connected", SYS_TOPIC,
     {"device_class": "connectivity", "payload_on": "1", "payload_off": "0",
      "entity_category": "diagnostic"}),
    ("sensor", "uptime", "Uptime", SYS_TOPIC,
     {"unit_of_measurement": "s", "device_class": "duration",
      "state_class": "total_increasing", "entity_category": "diagnostic"}),
]


def publish_discovery(client):
    for component, key, name, src_topic, extra in ENTITIES:
        cfg = {
            "name": name, "unique_id": f"{DEVICE_ID}_{key}", "object_id": f"{DEVICE_ID}_{key}",
            "state_topic": src_topic, "value_template": f"{{{{ value_json.{key} }}}}",
            "availability_topic": AVAIL_TOPIC, "payload_available": "online",
            "payload_not_available": "offline", "device": DEVICE_BLOCK,
        }
        cfg.update(extra)
        topic = f"{DISCOVERY_PREFIX}/{component}/{DEVICE_ID}/{key}/config"
        client.publish(topic, json.dumps(cfg), qos=1, retain=True)
    log.info("Published %d HA discovery configs", len(ENTITIES))


# ----------------------- MQTT -----------------------
def make_mqtt():
    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"{DEVICE_ID}_bridge")
    except (AttributeError, TypeError):
        client = mqtt.Client(client_id=f"{DEVICE_ID}_bridge")
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASS)
    client.will_set(AVAIL_TOPIC, "offline", qos=1, retain=True)

    def on_connect(c, userdata, flags, reason_code, properties=None):
        rc = getattr(reason_code, "value", reason_code)
        if rc == 0:
            log.info("MQTT connected to %s:%d", MQTT_HOST, MQTT_PORT)
            publish_discovery(c)
        else:
            log.error("MQTT connect failed rc=%s", rc)

    client.on_connect = on_connect
    client.connect_async(MQTT_HOST, MQTT_PORT, keepalive=60)
    client.loop_start()
    return client


# ----------------------- BLE loop -----------------------
async def run_ble(mqttc):
    reasm = Reassembler()

    def on_notify(_sender, data: bytearray):
        for obj in reasm.feed(bytes(data)):
            method = obj.get("method")
            if method == "getDevSta":
                mqttc.publish(STATE_TOPIC, json.dumps(parse_devsta(obj)), qos=0, retain=True)
            elif method == "getSysSta":
                mqttc.publish(SYS_TOPIC, json.dumps(parse_syssta(obj)), qos=0, retain=True)

    while True:
        try:
            log.info("Connecting BLE %s ...", BLE_ADDRESS)
            async with BleakClient(BLE_ADDRESS) as client:
                await client.start_notify(UUID_NOTIFY, on_notify)
                mqttc.publish(AVAIL_TOPIC, "online", qos=1, retain=True)
                log.info("BLE connected, streaming telemetry")
                while client.is_connected:
                    await asyncio.sleep(1)
                log.warning("BLE link dropped")
        except Exception as e:
            log.error("BLE error: %s", e)
        mqttc.publish(AVAIL_TOPIC, "offline", qos=1, retain=True)
        await asyncio.sleep(RECONNECT_DELAY)


def main():
    log.info("GGS->MQTT bridge starting (device=%s)", DEVICE_ID)
    mqttc = make_mqtt()
    try:
        asyncio.run(run_ble(mqttc))
    except KeyboardInterrupt:
        pass
    finally:
        mqttc.publish(AVAIL_TOPIC, "offline", qos=1, retain=True)
        mqttc.loop_stop()
        log.info("Stopped")


if __name__ == "__main__":
    main()
