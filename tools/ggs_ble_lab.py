#!/usr/bin/env python3
"""
ggs_ble_lab.py — interactive BLE discovery lab for Spider Farmer GGS devices.

Two modes:
  * default  — interactive REPL: watch FF01 notifications (raw hex + decoded
               JSON, framing reassembled) and fire payloads at FF02 by hand.
  * --capture — connect, collect one sample of each message type, REDACT
               identifiers/location, and write a clean JSON file ready to paste
               into a GitHub issue (see CONTRIBUTING.md). Use this to add support
               for a device you own (AC5/AC10 power strips, fans, PRO, ...).

Setup (virtualenv recommended):
  python3 -m venv .venv
  source .venv/bin/activate            # Windows: .venv\\Scripts\\activate
  pip install bleak

Usage:
  python3 ggs_ble_lab.py --scan
  python3 ggs_ble_lab.py <MAC>
  python3 ggs_ble_lab.py <MAC> --capture            # 30s sanitized schema dump
  python3 ggs_ble_lab.py <MAC> --capture --capture-seconds 45 --out mycap.json

The controller accepts ONE BLE central at a time — stop the bridge (Docker/ESP32)
before running this against the same device.
"""

import argparse
import asyncio
import copy
import json
import sys
from datetime import datetime

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    sys.exit("bleak not installed.  Run:  pip install bleak")

UUID_NOTIFY = "0000ff01-0000-1000-8000-00805f9b34fb"   # device -> client
UUID_WRITE  = "0000ff02-0000-1000-8000-00805f9b34fb"   # client -> device

PRESETS = [
    '{"method":"getDevSta"}',
    '{"method":"getSysSta"}',
    '{"method":"setDevSta","data":{"blower":{"level":5}}}',
    '{"method":"setDevSta","data":{"blower":{"level":3}}}',
    '{"method":"setDevSta","data":{"blower":{"on":1}}}',
    '{"method":"setDevSta","data":{"blower":{"on":0}}}',
    '{"method":"setDevSta","data":{"light":{"level":50}}}',
    '{"method":"setDevSta","data":{"light":{"on":1}}}',
    '{"method":"setDevSta","data":{"light2":{"level":30}}}',
    '{"method":"setDevSta","data":{"light":{"level":70},"blower":{"level":25}}}',
]

# Keys whose VALUES are personally/locationally identifying. The schema (the keys
# themselves and the sensor/output values) is preserved; only these are scrubbed.
REDACT_KEYS = {
    "pid", "uid", "mac", "bssid", "ip", "gw", "mask", "ssid",
    "timezone", "TZ", "localtime",
}


def now():
    return datetime.now().strftime("%H:%M:%S.%f")[:-3]


# ----------------------- frame reassembly -----------------------
class JsonStreamBuffer:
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


# ----------------------- redaction -----------------------
def redact(obj):
    """Recursively replace identifying values with '<redacted>'. Schema preserved."""
    if isinstance(obj, dict):
        out = {}
        for k, v in obj.items():
            if k in REDACT_KEYS:
                out[k] = "<redacted>"
            else:
                out[k] = redact(v)
        return out
    if isinstance(obj, list):
        return [redact(v) for v in obj]
    return obj


# ----------------------- interactive REPL -----------------------
async def ainput(prompt=""):
    loop = asyncio.get_event_loop()
    return await loop.run_in_executor(None, lambda: input(prompt))


async def send(client, payload: bytes, use_response: bool):
    kind = "0x12 WriteReq" if use_response else "0x52 WriteCmd"
    print(f"[{now()}] TX ({kind}, {len(payload)}B): {payload.hex(' ')}   {payload.decode('utf-8','replace')}")
    await client.write_gatt_char(UUID_WRITE, payload, response=use_response)


def make_handler(reasm):
    def handler(_sender, data: bytearray):
        ts = now()
        framed = len(data) >= 2 and data[0] == 0xAA and data[1] == 0xAA
        print(f"\n[{ts}] RX {'framed' if framed else 'raw'} ({len(data)}B): {bytes(data).hex(' ')}")
        for obj in reasm.feed(bytes(data)):
            print(f"[{ts}] RX json [{obj.get('method','?')}]: {json.dumps(obj, separators=(',', ':'))}")
        print("> ", end="", flush=True)
    return handler


def print_presets():
    print("\nPresets (fire by number):")
    for i, p in enumerate(PRESETS):
        print(f"  {i}: {p}")
    print()


async def scan():
    print("Scanning 8s (look for SF-GGS-*)...")
    for d in sorted(await BleakScanner.discover(timeout=8.0), key=lambda x: (x.name or "zzz")):
        name = d.name or "(no name)"
        mark = "  <-- likely GGS" if "GGS" in name.upper() else ""
        print(f"  {d.address}   {name}{mark}")


async def run_repl(address, use_response):
    reasm = Reassembler()
    print(f"Connecting to {address} ...")
    async with BleakClient(address) as client:
        print("Connected. Enabling FF01 notifications.")
        await client.start_notify(UUID_NOTIFY, make_handler(reasm))
        print_presets()
        while True:
            try:
                line = (await ainput("> ")).strip()
            except (EOFError, KeyboardInterrupt):
                break
            if not line:
                continue
            low = line.lower()
            if low in ("q", "quit", "exit"):
                break
            elif low == "p":
                print_presets()
            elif low == "r":
                await send(client, PRESETS[0].encode(), use_response)
            elif low == "s":
                await send(client, PRESETS[1].encode(), use_response)
            elif low == "mode":
                use_response = not use_response
                print(f"mode -> {'0x12' if use_response else '0x52'}")
            elif low.startswith("raw "):
                try:
                    await send(client, bytes.fromhex(line[4:].replace(" ", "")), use_response)
                except ValueError:
                    print("  bad hex")
            elif line.startswith("{"):
                await send(client, line.encode(), use_response)
            elif line.isdigit() and int(line) < len(PRESETS):
                await send(client, PRESETS[int(line)].encode(), use_response)
            else:
                print("  ? type 'p' for presets or paste a {json} payload")
        try:
            await client.stop_notify(UUID_NOTIFY)
        except Exception:
            pass
    print("Disconnected.")


# ----------------------- capture mode -----------------------
async def run_capture(address, seconds, outpath):
    reasm = Reassembler()
    samples = {}   # method -> first full message seen

    def handler(_sender, data: bytearray):
        for obj in reasm.feed(bytes(data)):
            m = obj.get("method", "unknown")
            if m not in samples:
                samples[m] = obj
                print(f"[{now()}] captured: {m}")

    print(f"Connecting to {address} ...")
    async with BleakClient(address) as client:
        await client.start_notify(UUID_NOTIFY, handler)
        # nudge the device for both common message types, then listen
        for p in ('{"method":"getDevSta"}', '{"method":"getSysSta"}'):
            try:
                await client.write_gatt_char(UUID_WRITE, p.encode(), response=True)
            except Exception:
                pass
        print(f"Listening {seconds}s for distinct message types...")
        await asyncio.sleep(seconds)
        try:
            await client.stop_notify(UUID_NOTIFY)
        except Exception:
            pass

    if not samples:
        print("No messages captured. Is another client holding the BLE link?")
        return

    pcode = next((s.get("pcode") for s in samples.values() if s.get("pcode") is not None), "unknown")
    report = {
        "note": "Sanitized GGS capture for schema contribution. Identifiers/location redacted.",
        "pcode": pcode,
        "captured_methods": sorted(samples.keys()),
        "samples": {m: redact(copy.deepcopy(obj)) for m, obj in samples.items()},
    }
    with open(outpath, "w") as f:
        json.dump(report, f, indent=2, ensure_ascii=False)
    print(f"\nWrote {outpath}  (pcode={pcode}, methods={sorted(samples.keys())})")
    print("Review it, then attach it to a GitHub issue. See CONTRIBUTING.md.")


def main():
    ap = argparse.ArgumentParser(description="GGS BLE discovery lab")
    ap.add_argument("address", nargs="?")
    ap.add_argument("--scan", action="store_true", help="scan for devices and exit")
    ap.add_argument("--no-response", action="store_true", help="use Write Command (0x52)")
    ap.add_argument("--capture", action="store_true", help="dump a redacted schema sample and exit")
    ap.add_argument("--capture-seconds", type=int, default=30)
    ap.add_argument("--out", default=None, help="output path for --capture")
    args = ap.parse_args()

    if args.scan:
        asyncio.run(scan()); return
    if not args.address:
        ap.error("provide the device MAC, or use --scan")
    if args.capture:
        out = args.out or "ggs-capture.json"
        asyncio.run(run_capture(args.address.lower(), args.capture_seconds, out))
    else:
        asyncio.run(run_repl(args.address.lower(), not args.no_response))


if __name__ == "__main__":
    main()
