# Spider Farmer GGS → MQTT (local, cloud-free)

Read your **Spider Farmer GGS grow-room controller** into Home Assistant over
**local BLE** — no cloud, no account, no internet dependency. Ships with full
reverse-engineered [protocol docs](docs/PROTOCOL.md), a Docker bridge, and an
ESP32 firmware alternative.

> Tested against **firmware 3.2 / hardware 2.7** (`pcode 1004`). This firmware uses
> `blower` / `light` / `light2` fields — earlier community firmware that keyed on a
> `fan` field does **not** work on these units. See the protocol docs for the schema.

## What you get

Auto-discovered Home Assistant entities, updated every ~6 s:

- Temperature, Humidity, **VPD**
- Light + Light 2 brightness, light on/off
- Blower speed, blower on/off
- Day/night period
- Diagnostics: Wi-Fi signal, Wi-Fi connected, **Cloud connected**, uptime

**Read-only by design.** The controller's internal control loop (light schedule,
VPD/environment targets) overrides live setpoint writes, verified even with the
device fully offline. Control would require config/manual-mode commands that this
firmware hides (it acks *every* method, real or not), so they can't be guessed —
only captured from the official app. Details in [docs/PROTOCOL.md](docs/PROTOCOL.md).

## Device compatibility

The GGS family shares one BLE transport and JSON envelope, but each device class
has its own telemetry **schema**. Only the controller is verified here. If you own
another device, you can add it in minutes — no reverse-engineering needed, just a
capture. See [CONTRIBUTING.md](CONTRIBUTING.md).

| Device | Protocol (transport/envelope) | Schema (data fields) |
|--------|-------------------------------|----------------------|
| GGS Controller (`pcode 1004`, fw 3.2) | ✅ verified | ✅ verified |
| GGS AC5 Power Strip (5 sockets) | 🟡 likely shared | ❓ needs capture |
| GGS AC10 Power Strip (10 sockets) | 🟡 likely shared | ❓ needs capture |
| GGS standalone fan | 🟡 likely shared | ❓ needs capture |
| GGS PRO Controller | 🟡 likely shared | ❓ needs capture |
| GGS S-Station | 🟡 likely shared | ❓ needs capture |

```bash
# contribute a schema for a device you own (auto-redacted output):
python3 tools/ggs_ble_lab.py <MAC> --capture --out my-device.json
```

## Pick a deployment

### Option A — Docker (recommended if you have a Linux host with Bluetooth near the controller)

Full-featured: handles both raw and framed messages, publishes all diagnostics.

```bash
cd bridge
cp .env.example .env        # edit GGS_BLE_ADDRESS + MQTT settings
docker compose up -d --build
```

Requires host BlueZ access (the compose file uses host networking + the D-Bus
socket). You also need an MQTT broker — point `.env` at your existing one, or
uncomment the bundled Mosquitto service in `docker-compose.yml`.

### Option B — ESP32 (standalone, no Linux box needed)

Flash a cheap ESP32 that sits next to the tent. See [esp32/README.md](esp32/README.md).
Edit the config block in [`esp32/ggs_bridge.ino`](esp32/ggs_bridge.ino) and upload.

> The controller accepts **one BLE central at a time** — run Option A *or* B
> against a given controller, not both.

## Find your controller's MAC

Use a virtualenv so `bleak` doesn't touch your system Python:

```bash
python3 -m venv .venv
source .venv/bin/activate            # Windows: .venv\Scripts\activate
pip install bleak

python3 tools/ggs_ble_lab.py --scan  # look for SF-GGS-*
```

## Home Assistant

Configure the MQTT integration against your broker. Entities appear automatically
under a **Spider Farmer GGS** device — no YAML required.

## Going fully cloud-free (optional)

The device keeps its own Wi-Fi/cloud (MQTT) link alive independently of BLE. If you
want it truly local, block the controller's WAN access at your router/firewall. The
unit runs fine offline (verified: Wi-Fi/MQTT `isConnect:0`, BLE still serving
telemetry), and blocking it also prevents silent firmware updates that could change
the protocol. The **Cloud Connected** diagnostic entity lets you confirm the block.

## Repo layout

```
bridge/     Docker bridge (Python + bleak + paho-mqtt), .env configured
esp32/      Arduino firmware alternative
tools/      ggs_ble_lab.py — interactive BLE discovery / probing tool
docs/       PROTOCOL.md — full reverse-engineered protocol
CONTRIBUTING.md  how to add support for other GGS devices
```

## The discovery tool

`tools/ggs_ble_lab.py` is the instrument used to reverse-engineer this device:
connect to the controller, watch every notification as raw hex + decoded JSON
(framing reassembled), and fire arbitrary payloads at the command characteristic.
Useful if your firmware variant differs and you need to re-confirm the schema.

```bash
python3 -m venv .venv && source .venv/bin/activate    # Windows: .venv\Scripts\activate
pip install bleak

python3 tools/ggs_ble_lab.py <MAC>                    # interactive REPL
python3 tools/ggs_ble_lab.py <MAC> --capture          # redacted schema dump for an issue
```

## Credits & disclaimer

Built on the groundwork of
[cr0ssn0tice/Spider-Farmer-GGS-Controller-MQTT](https://github.com/cr0ssn0tice/Spider-Farmer-GGS-Controller-MQTT),
which first mapped the GGS BLE/MQTT protocol. This project re-verified and extended
that work through direct observation against newer firmware (3.2 / `pcode 1004`),
where the `fan` field is now `blower`.

Not affiliated with or endorsed by Spider Farmer. Protocol may change with firmware
updates. Use at your own risk. MIT licensed.
