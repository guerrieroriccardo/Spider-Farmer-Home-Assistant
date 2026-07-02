# ESP32 firmware path

Standalone bridge for setups without a Linux box near the controller. The ESP32
holds the BLE link and publishes to MQTT with Home Assistant auto-discovery.

The sketch lives in `ggs_bridge/ggs_bridge.ino` (Arduino requires the `.ino` to
sit in a folder of the same name).

## Build
1. Arduino IDE → install **ESP32 by Espressif** (Board Manager). Verified on core **3.3.10**.
2. Library Manager → install **PubSubClient** (Nick O'Leary) and **ArduinoJson** (Benoit Blanchon, **v7** — the sketch uses the v7 `JsonDocument` API).
3. Open `ggs_bridge/ggs_bridge.ino`, edit the `CONFIG` block (Wi-Fi, MQTT, `BLE_ADDRESS`, `DEVICE_ID`). Find the MAC with `tools/ggs_ble_lab.py --scan`.
4. Select your ESP32 board and flash.
   - **ESP32-S3:** enable *USB CDC On Boot* for serial; you may need to hold BOOT and tap RESET to enter download mode on the first flash.

## One-bridge rule (important)
The controller allows **one BLE central at a time**, and the ESP32 and the Docker
bridge derive the **same `device_id` (and therefore the same MQTT topics)** from
the MAC. Running both against one controller makes them **fight over BLE and
publish conflicting availability** — you'll see the entity flap `online/offline`
rapidly and telemetry stall. **Run either the ESP32 *or* the Docker bridge, never
both.** (Also close the phone app / turn off phone Bluetooth while the ESP32 owns
the link.)

## Device quirks this firmware works around
These are non-obvious and cost real time to rediscover — don't "simplify" them away:

- **Vendor service is `0x00FF`, not `0xFF00`.** `docs/PROTOCOL.md` originally said
  `FF00`; the real service is `000000ff-…`. We locate `FF01` by **iterating all
  services**, not by fetching the service UUID, so this can't bite again.
- **MTU must be raised via `BLEDevice::setMTU(517)` (the *static*/local one).** The
  per-connection `client->setMTU()` alone leaves the local MTU at the default and
  the link negotiates small. We set the local MTU in `setup()` **and** in the
  `onConnect` callback.
- **Notifications need an explicit CCCD write.** `registerForNotify()` does *not*
  reliably write `0x2902` on this core, so we write `0x0001` by hand (and read it
  back to confirm).
- **You must nudge `FF02`.** Reliable auto-push never materialized for the ESP32,
  so we write `{"method":"getDevSta"}` to `FF02` on connect and every 8 s. This is
  a *read* request (not a setter) — it stays within the read-only design.
- **`getDevSta` is pretty-printed (~290 B) and sent unframed.** It arrives as raw
  JSON starting with `{`; the framed `getSysSta` starts with `0xAA` and is ignored.
- **Disable Wi-Fi modem sleep (`WiFi.setSleep(false)`).** Under Wi-Fi+BLE
  coexistence, modem sleep caused MQTT to drop and the LWT to fire — the classic
  ESP32 flapping. We also re-assert `online` periodically so a transient MQTT blip
  can't leave HA stuck on the retained `offline`.
- **Set the MTU in `onConnect`, not right after `connect()` returned** — the latter
  was unreliable here.

## Known limitations / things that still need fixing
- **⚠️ `blower` is not published (MTU asymmetry, unresolved).** On the ESP32-S3
  tested here, `getMTU()` reports **500**, yet the controller still delivers only
  **~273 B** of `getDevSta` per notification — as if the MTU were 276 — so the
  trailing `blower` block never crosses the link. We confirmed it is **not** our
  parsing and **not** notification fragmentation: every callback is a fresh, whole
  273 B chunk, so there is no tail to reassemble. `bleak`/the Docker bridge pull
  the full ~290 B from the *same* device, so the device can send it — the ESP32
  side just won't get an effective MTU above ~276. We publish whatever arrives, so
  `temp`/`humi`/`vpd`/`light`/`light2` always come through; `blower_on` /
  `blower_level` stay blank.
  - **Consequence for growth:** any longer payload (more outputs, another device)
    loses whatever sits past ~byte 273.
  - **What we tried (none moved it off 273):** `BLEDevice::setMTU(517)` (local and
    per-connection), re-issuing the exchange after the link settled, explicit CCCD
    write, and negotiating the MTU *before* `WiFi.begin()` to dodge WiFi/BLE
    coexistence (shelved before a clean confirmation).
  - **Robust fix:** use the **Docker bridge** (BlueZ negotiates the MTU correctly
    and reassembles). A **non-S3 board** is worth trying next — the S3's USB stack
    plus WiFi/BLE coexistence is the prime suspect for the asymmetry.
- **`getSysSta` (system/network diagnostics) is not decoded** — the framed
  `0xAA 0xAA` transport is skipped here on purpose. The Docker bridge handles it.
- **Field parsing is heuristic, not a real JSON parser.** `extractAfter()` assumes
  each key appears once in `parent → key` order. It's robust for this firmware's
  shape and tolerant of truncation + pretty-print spaces, but a `{`/`}` inside a
  string value would confuse it (none occur in this telemetry).
- **BLE client is re-created on each reconnect without freeing the old one**
  (`BLEDevice::deleteClient` doesn't exist on core 3.x). Harmless while the link is
  stable (reconnects are rare); revisit if you see the heap trending down.
- **Debug serial is still on.** The sketch prints `[hb]` heartbeats, the CCCD
  readback, `-> requested getDevSta on FF02`, and `-> published: …`. Handy for now;
  strip for a "production" build.
- **Credentials are compiled into the `CONFIG` block.** They're gitignored-by-habit
  (don't commit real values), but the cleaner pattern is a gitignored `secrets.h` +
  a committed `secrets.h.example`. **Still TODO.**

## How it looks when working
```
BLE connecting to <mac>
>> BLE connected
negotiated ATT MTU = 500 (need >= ~293 for full getDevSta)
CCCD (0x2902) written; readback 2 byte(s): 01 00
-> requested getDevSta on FF02
BLE ready, streaming
WiFi 192.168.1.243
MQTT connecting... ok
  [rx] +273 bytes, first='{' -> buf=273
  -> published: {"temp":27.5,"humi":59.1,"vpd":1.5,"is_day":1,"light_on":1,"light_level":80,"light2_level":0}
[hb] ble=up heap=…
```
(BLE now connects *before* WiFi — see the coexistence note under quirks. The
`[rx]` line shows the raw notification size; `273` is the truncated blower case.)
Entities appear automatically in Home Assistant once the MQTT integration points at
the same broker; availability should sit steady on `online`.
