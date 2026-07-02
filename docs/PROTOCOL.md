# Spider Farmer GGS Controller — BLE Protocol

Reverse-engineered from a **firmware 3.2 / hardware 2.7** unit (`pcode 1004`,
built Aug 29 2025). This builds on
[cr0ssn0tice/Spider-Farmer-GGS-Controller-MQTT](https://github.com/cr0ssn0tice/Spider-Farmer-GGS-Controller-MQTT),
whose earlier reverse-engineering targeted an older variant that used a `fan`
field; this firmware uses `blower`, `light`, `light2`. If your unit reports a
different `pcode` / `ver`, field names may differ — capture with
`tools/ggs_ble_lab.py` and compare.

Everything here was obtained by direct observation, not from any vendor source.

## 1. Transport

BLE GATT, vendor service `00FF`:

| UUID | Role | Direction |
|------|------|-----------|
| `000000ff-0000-1000-8000-00805f9b34fb` | GGS service (0x**00FF**) | — |
| `0000ff01-0000-1000-8000-00805f9b34fb` | Status notifications | device → client |
| `0000ff02-0000-1000-8000-00805f9b34fb` | Command write | client → device |

* ⚠️ **The enclosing service is `0x00FF`, not `0xFF00`.** It's easy to assume
  `FF00` from the `FF01`/`FF02` characteristics, and clients that address the
  *characteristic* directly (e.g. `bleak`) never notice. But a client that fetches
  the *service* by UUID first (e.g. the ESP32 `getService`) must use `0x00FF`, or
  discovery silently fails. Confirmed against a device service dump.
* Set the ATT MTU to **517** after connecting. This matters more than it looks:
  `getDevSta` is pretty-printed (spaces) and ≈290 B, and the device sends it
  **unframed** — if the negotiated MTU is smaller than the payload it is
  **truncated, not fragmented**, and the tail fields are lost. Constrained stacks
  that can't negotiate a large MTU (some ESP32 builds cap near ~276) therefore
  lose the fields at the end (`blower`). Raise the *local* MTU, not just the
  per-connection request.
* The CCCD (`0x2902`) on `FF01` must be written to enable notifications. On some
  ESP32 cores `registerForNotify()` doesn't actually write it — write `0x0001`
  explicitly.
* The controller accepts **one BLE central at a time**. While a client is
  connected, the phone app falls back to its Wi-Fi/cloud path.
* BLE operates independently of the device's Wi-Fi/cloud link — both can be
  connected simultaneously, and the device works fully with Wi-Fi/MQTT down.

## 2. Message model

JSON request/response with a JSON-RPC-ish shape. Requests are written to `FF02`;
replies and unsolicited telemetry arrive as `FF01` notifications.

Every reply echoes the `method` and carries a standard envelope:

```json
{ "method":"getDevSta", "pid":"AABBCCDDEEFF", "pcode":1004,
  "uid":"168177", "UTC":1782843524, "code":200, "msg":"ok", "data":{ ... } }
```

* `pid` — device id (the MAC without separators)
* `pcode` — product code (1004 on this unit)
* `UTC` — device clock, unix seconds
* `code` / `msg` — `200` / `"ok"` on success

### ⚠️ The firmware acks unknown methods

**This firmware returns `code:200, msg:"ok"` to *any* method name, including
nonsense.** A request `{"method":"qwertyNonsense123"}` is echoed back with
`200 ok`. Therefore a `200 ok` reply does **not** confirm a method exists — only
the presence of a meaningful `data` block (or an observable hardware effect)
does. Blind method-name guessing yields no usable signal on this device.

## 3. Auto-push behaviour

Once a client subscribes to `FF01`, the device pushes telemetry on its own:

* `getDevSta` (environment + outputs) roughly every **6 s**
* `getSysSta` (system/network status) roughly every **10 s**

No polling is required to read state. You *may* also send `{"method":"getDevSta"}`
to `FF02` for an on-demand refresh; it replies in kind.

## 4. getDevSta — environment & outputs

Arrives as **raw JSON, no framing** — but it's **pretty-printed with spaces** and
≈290 B, so it only fits in "one packet" if the negotiated ATT MTU is large enough.
Because it is unframed, a too-small MTU **truncates** it (the device does not
fragment it the way it fragments `getSysSta`), and the trailing `blower` block is
the first casualty. See §1 on raising the MTU. Field order (front → back):
`sensor` → `light` → `light2` → `blower`; whatever exceeds the MTU is simply gone.

```json
{ "method":"getDevSta", ...,
  "data":{
    "sensor":{ "temp":28.8, "humi":58.4, "vpd":1.65,
               "isDayEnvTarget":0, "isDaySensor":1 },
    "light":{ "on":1, "level":70 },
    "light2":{ "level":0 },
    "blower":{ "on":1, "level":25 } } }
```

| Field | Meaning |
|-------|---------|
| `sensor.temp` | temperature °C |
| `sensor.humi` | relative humidity % |
| `sensor.vpd` | vapour pressure deficit, kPa |
| `sensor.isDaySensor` | 1 = day detected, 0 = night |
| `sensor.isDayEnvTarget` | day/night environment-target flag |
| `light.on` / `light.level` | primary light on/off and brightness % |
| `light2.level` | second light channel brightness % |
| `blower.on` / `blower.level` | inline blower on/off and speed % |

## 5. getSysSta — system & network status

Larger than one MTU, so it uses the **framed/fragmented** transport (§7).
Reassembled payload:

```json
{ "method":"getSysSta", ...,
  "data":{ "sys":{
    "ver":"3.2", "hwcode":1, "hwver":"2.7",
    "buildTime":"Aug 29 2025 09:03:25",
    "localtime":"...", "timezone":"Europe/Rome", "upTime":82877, "mem":1187,
    "wifi":{ "isConnect":1, "rssi":-61, "ip":"192.168.1.72", "mac":"...", ... },
    "eth":{ "isConnect":0 },
    "mqtt":{ "isConnect":1, "connectTime":2278 },
    "bluetooth":{ "isConnect":1, "connectTime":10 } } } }
```

`mqtt.isConnect` reveals whether the device currently holds its **cloud** link —
useful for confirming a firewall block is effective.

## 6. setDevSta — and why writes don't stick

The setter mirrors the reader's schema:

```json
{ "method":"setDevSta", "data":{ "blower":{ "level":40 } } }
```

The device replies `200 ok` and momentarily applies the value — but the next
`getDevSta` (within ~2 s) shows the **original** value restored. This was verified
with the device fully offline (Wi-Fi and MQTT both `isConnect:0`), so it is **not**
a cloud conflict: the firmware runs an internal control loop (light schedule,
environment/VPD targets) that owns the output registers and re-asserts its
computed setpoint, overwriting any live `setDevSta`.

**Consequence:** live setpoint writes cannot hold while the control loop runs.
Real control would require changing the loop's *configuration* (schedule /
targets) or a *manual-mode* command. Those command names are **not known** — and
because the firmware acks everything (§2), they cannot be found by guessing. The
only reliable way to learn them is to capture the official app driving the device
over BLE. This project therefore implements **read-only** integration.

## 7. Framed / fragmented transport (0xAA 0xAA)

Messages larger than one notification (e.g. `getSysSta`) are wrapped in a binary
frame and split across notifications. Short messages (e.g. `getDevSta`) skip the
frame entirely and are sent as raw JSON.

### Header (20 bytes, big-endian)

```
offset  size  field
0       2     preamble        0xAA 0xAA
2       2     type            0x00 0x03
4       2     body length     bytes from offset 6 up to (excl.) the checksum
6       4     message id      constant across all fragments of one message
10      4     total payload   full JSON length, summed over fragments
14      4     fragment offset  where this fragment's bytes go in the payload
18      2     fragment length  this fragment's JSON byte count
20      N     JSON payload chunk
20+N    2     checksum         2 bytes, trailing (CRC16-class; see note)
```

Reassemble by writing each fragment's `payload` at `fragment offset` into a
buffer of size `total payload`; the message is complete when coverage reaches
`total payload`. Drop the trailing 2-byte checksum.

### Worked example

Fragment 1 (422 B):
```
aa aa 00 03 01 9e 00 01 2c 8a 00 00 02 e7 00 00 00 00 01 90 7b 22 ...  fe a0
                  |id=00012c8a| total=0x2e7=743 | off=0 | len=0x190=400 | ...
```
Fragment 2 (365 B):
```
aa aa 00 03 01 65 00 01 2c 8a 00 00 02 e7 00 00 01 90 01 57 33 34 ...  b2 af
                  |same id     | total=743     | off=400 | len=0x157=343 | ...
```
`400 + 343 = 743 = total`. Frame body length checks: `422 - 6 - 2 = 414 = 0x19e`
and `365 - 6 - 2 = 357 = 0x165`. ✔

### Checksum note

The trailing 2 bytes vary per fragment and look like a CRC16 over the frame.
Because all **commands** are short (raw, un-framed) and the device accepts them
without a checksum, you never need to compute it for control — only large
*replies* are framed, and those you only read.

## 8. Summary of what's known / unknown

| Capability | Status |
|------------|--------|
| Read environment (temp/humi/vpd) | ✅ confirmed |
| Read light / light2 / blower state | ✅ confirmed |
| Read system/network status | ✅ confirmed (framed) |
| Auto-push cadence | ✅ ~6 s dev, ~10 s sys |
| Frame/fragment format | ✅ fully decoded |
| `setDevSta` accepted | ✅ but overridden by control loop |
| Manual-mode / config-write commands | ❌ unknown (app capture needed) |
