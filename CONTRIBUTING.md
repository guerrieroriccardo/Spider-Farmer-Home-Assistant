# Contributing — especially device schemas

This project is verified on the **GGS Controller (`pcode 1004`, firmware 3.2)**.
The GGS family shares the same BLE transport and JSON envelope (see
[docs/PROTOCOL.md](docs/PROTOCOL.md)), but each device class — AC5 / AC10 power
strips, standalone fans, the PRO, the S-station — has its own telemetry **schema**
(the `data` payload shape) that can't be known without the hardware.

If you own one of these, you can add support in about five minutes. You don't need
to reverse-engineer anything — the device broadcasts its schema in plaintext.

## Capture a schema (the easy way)

Set up a virtualenv and run the lab tool's capture mode:

```bash
python3 -m venv .venv
source .venv/bin/activate            # Windows: .venv\Scripts\activate
pip install bleak

# find your device's MAC
python3 tools/ggs_ble_lab.py --scan

# capture a redacted schema sample (~30s)
python3 tools/ggs_ble_lab.py <MAC> --capture --out my-device.json
```

`--capture` connects, collects one sample of each distinct message type, and
**automatically redacts** identifiers and location before writing the file:
`pid`, `uid`, `mac`, `bssid`, `ip`, `gw`, `mask`, `ssid`, `timezone`, `TZ`,
`localtime` are all replaced with `<redacted>`. The sensor/output structure and
values — the part we actually need — are preserved.

> Stop any running bridge (Docker/ESP32) first: the device accepts only one BLE
> central at a time.

## Before you post

1. **Open `my-device.json` and read it.** Confirm there's nothing identifying
   left. The redactor covers known keys, but your firmware may add new ones —
   scrub anything that looks like a serial, account id, SSID, or address.
2. Note your device: the printed `pcode`, and the product name (e.g. "GGS AC10").

## Open an issue

Title it `Schema: <device name> (pcode <N>)` and attach `my-device.json`, plus:

- product name / model
- `pcode` and firmware `ver` (both visible in the capture)
- which outputs the device has (e.g. "10 switchable sockets + temp/humidity sensor")

That's it. Each verified capture becomes a new section in the protocol docs and,
where it makes sense, a new parser in the bridge — every bit as solid as the
controller's, because it's real data rather than a guess.

## Code contributions

The transport layer (frame reassembly, envelope) is device-agnostic and lives in
`bridge/ggs_mqtt_bridge.py`. Device-specific logic is confined to `parse_devsta()`
and the `ENTITIES` discovery list. New device support should follow that split:
key new parsers off `pcode`, leave the transport untouched.

## A note on control

Control is intentionally unimplemented. The firmware acks *every* method (even
nonsense) and its internal control loop overrides live setpoint writes, so setters
can't be confirmed by reply or made to stick. If you capture the **official app**
issuing a config/manual-mode command that demonstrably changes a setpoint over BLE,
that capture would be a genuinely valuable contribution — see the protocol docs.
