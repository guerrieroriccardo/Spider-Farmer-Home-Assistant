# CLAUDE.md

Guidance for AI agents (and humans) working in this repo. Read the "hard
constraints" before changing protocol or device logic — they encode
reverse-engineering findings that are expensive to rediscover and easy to
accidentally fight.

## What this is

A local, cloud-free bridge that reads a **Spider Farmer GGS** grow controller
over BLE and publishes to MQTT with Home Assistant auto-discovery. Two
deployments: a Python/Docker service (`bridge/`) and an ESP32 firmware
(`esp32/`). Full protocol in `docs/PROTOCOL.md`. **Read-only by design.**

## Hard constraints (do not violate)

1. **The firmware acks EVERY method**, including nonsense like
   `{"method":"qwertyNonsense123"}` → it returns `code:200,"msg":"ok"`. A `200 ok`
   reply therefore proves nothing. Only a `data` block or an observed hardware
   change confirms a method is real. **Never add command discovery that treats
   `200 ok` as success**, and don't "verify" guessed methods by their reply.

2. **Control is impossible via live writes — do not implement setters.**
   `setDevSta` is accepted and momentarily applied, then the controller's
   internal control loop (light schedule / VPD targets) overwrites it within ~2s.
   Verified with the device fully offline (Wi-Fi+MQTT down), so it is NOT a cloud
   conflict — it's the firmware's own loop. Real control would need
   config/manual-mode commands that are unknown and unguessable (see #1). Keep
   this project read-only unless someone contributes an app-captured command that
   demonstrably changes a setpoint.

3. **One BLE central at a time.** The device accepts a single BLE connection.
   The bridge holds it; the phone app then falls back to cloud. Don't design
   anything assuming concurrent BLE clients.

4. **No polling needed.** Once subscribed to FF01, the device auto-pushes
   `getDevSta` (~6s) and `getSysSta` (~10s). Listening is sufficient.

5. **Schema is per-`pcode`/firmware.** Verified ONLY on `pcode 1004`, fw 3.2.
   Fields are `blower` / `light` / `light2` / `sensor` — **NOT `fan`** (older
   community firmware used `fan` and does not work here). Don't generalize the
   schema to other devices without a real capture (`CONTRIBUTING.md`).

## Transport (don't break this; it's device-agnostic)

- Short messages (`getDevSta`, <1 MTU) are **raw JSON**, no header, no checksum.
- Large messages (`getSysSta`) use a **0xAA 0xAA framed/fragmented** transport
  (20-byte big-endian header: preamble, type, body-len, msg-id, total, offset,
  chunk-len; 2-byte trailing checksum). Reassemble by offset into a buffer of
  `total` size; drop the checksum. See `docs/PROTOCOL.md` §7 for the byte layout.
- The `Reassembler` class (duplicated in `bridge/` and `tools/`) handles both.
  Changes to framing must be mirrored in both copies.
- Set ATT MTU 517 so `getDevSta` arrives in one notification.

## Architecture / where to change things

- **Transport + envelope = device-agnostic.** `Reassembler`, `JsonStreamBuffer`.
  Leave alone when adding device support.
- **Device-specific = two places only:** `parse_devsta()` and the `ENTITIES`
  discovery list in `bridge/ggs_mqtt_bridge.py`. New devices should branch on
  `pcode`, not replace existing logic.
- **Config = env vars** (`bridge/.env`, gitignored). Never hardcode MACs,
  hosts, or secrets in committed files. The ESP32 is the exception (compiled
  firmware → `#define` block); call that out, don't "fix" it.

## Repo layout

```
bridge/   Docker bridge (Python: bleak + paho-mqtt), .env-configured
esp32/    Arduino firmware alternative (raw getDevSta only; skips framed sys)
tools/    ggs_ble_lab.py — interactive probe + --capture (redacted schema dump)
docs/     PROTOCOL.md — full reverse-engineered protocol
```

## Running / checking

```bash
# lab tool (needs a BLE adapter + the device; one central at a time)
python3 -m venv .venv && source .venv/bin/activate
pip install bleak
python3 tools/ggs_ble_lab.py --scan

# bridge
cd bridge && cp .env.example .env   # edit, then:
docker compose up -d --build

# minimal static check (no hardware/network in CI)
python3 -m py_compile bridge/ggs_mqtt_bridge.py tools/ggs_ble_lab.py
```

There is no automated test suite: the logic is I/O-bound against real BLE
hardware. `py_compile` is the basic sanity gate.

## Common pitfalls

- Don't assume a `fan` field (it's `blower` on this firmware).
- Don't add speculative schemas for AC5/AC10/PRO/etc. — require a capture.
- Don't commit `.env`; `.env.example` ships `changeme` placeholders only.
- Keep `--capture` redaction (`REDACT_KEYS`) in sync if new identifying fields
  appear; the tool scrubs `pid/uid/mac/bssid/ip/gw/mask/ssid/timezone/TZ/localtime`.
