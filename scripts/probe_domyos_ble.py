#!/usr/bin/env python3
"""BLE GATT & FTMS Control Point probe for Domyos Training Bike 900.

Run via uv on macOS (no global pip install needed):
    uv run --python 3.12 --with bleak python3 scripts/probe_domyos_ble.py --scan-only
    uv run --python 3.12 --with bleak python3 scripts/probe_domyos_ble.py --read
    uv run --python 3.12 --with bleak python3 scripts/probe_domyos_ble.py --control
"""

from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import json
import struct
import sys
from pathlib import Path
from typing import Any

try:
    from bleak import BleakClient, BleakScanner
    from bleak.exc import BleakError
except ImportError:
    print(
        "ERROR: 'bleak' is not installed. Run with:\n"
        "  uv run --python 3.12 --with bleak python3 scripts/probe_domyos_ble.py --control",
        file=sys.stderr,
    )
    sys.exit(2)

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUT = REPO_ROOT / "docs" / "tb900-ble-probe.json"

UUID_FTMS = "00001826-0000-1000-8000-00805f9b34fb"
UUID_CHANGYOW = "49535343-fe7d-4ae5-8fa9-9fafd205e455"
UUID_DEVINFO = "0000180a-0000-1000-8000-00805f9b34fb"

UUID_FEATURE = "00002acc-0000-1000-8000-00805f9b34fb"
UUID_INDOOR_BIKE = "00002ad2-0000-1000-8000-00805f9b34fb"
UUID_TRAINING_STATUS = "00002ad3-0000-1000-8000-00805f9b34fb"
UUID_SPEED_RANGE = "00002ad4-0000-1000-8000-00805f9b34fb"
UUID_INCLINE_RANGE = "00002ad5-0000-1000-8000-00805f9b34fb"
UUID_RESISTANCE_RANGE = "00002ad6-0000-1000-8000-00805f9b34fb"
UUID_POWER_RANGE = "00002ad8-0000-1000-8000-00805f9b34fb"
UUID_CONTROL_POINT = "00002ad9-0000-1000-8000-00805f9b34fb"
UUID_STATUS = "00002ada-0000-1000-8000-00805f9b34fb"

DEVINFO_CHARS = {
    "00002a29-0000-1000-8000-00805f9b34fb": "manufacturer",
    "00002a24-0000-1000-8000-00805f9b34fb": "model",
    "00002a26-0000-1000-8000-00805f9b34fb": "firmware",
    "00002a28-0000-1000-8000-00805f9b34fb": "software",
    "00002a27-0000-1000-8000-00805f9b34fb": "hardware",
    "00002a25-0000-1000-8000-00805f9b34fb": "serial",
}

FTMS_MACHINE_BITS = {
    0: "average_speed",
    1: "cadence",
    2: "total_distance",
    3: "inclination",
    4: "elevation_gain",
    5: "pace",
    6: "step_count",
    7: "resistance_level",
    8: "stride_count",
    9: "expended_energy",
    10: "heart_rate",
    11: "metabolic_equivalent",
    12: "elapsed_time",
    13: "remaining_time",
    14: "power_measurement",
    15: "force_on_belt_and_power_output",
    16: "user_data_retention",
}

FTMS_TARGET_BITS = {
    0: "speed_target",
    1: "inclination_target",
    2: "resistance_target",
    3: "power_target",
    4: "heart_rate_target",
    5: "targeted_expended_energy",
    6: "targeted_step_number",
    7: "targeted_stride_number",
    8: "targeted_distance",
    9: "targeted_training_time",
    10: "targeted_time_two_hr_zones",
    11: "targeted_time_three_hr_zones",
    12: "targeted_time_five_hr_zones",
    13: "indoor_bike_simulation",
    14: "wheel_circumference",
    15: "spin_down_control",
    16: "targeted_cadence",
}

RESULT_CODES = {
    0x01: "SUCCESS",
    0x02: "OP_CODE_NOT_SUPPORTED",
    0x03: "INVALID_PARAMETER",
    0x04: "OPERATION_FAILED",
    0x05: "CONTROL_NOT_PERMITTED",
}


def hex_str(data: bytes | bytearray) -> str:
    return " ".join(f"{b:02X}" for b in data)


def decode_feature(data: bytes) -> dict[str, Any]:
    out: dict[str, Any] = {"rawHex": hex_str(data), "rawLen": len(data)}
    if len(data) >= 4:
        m = struct.unpack_from("<I", data, 0)[0]
        out["machineMask"] = f"0x{m:08X}"
        out["machineFeatures"] = [name for bit, name in FTMS_MACHINE_BITS.items() if m & (1 << bit)]
    if len(data) >= 8:
        t = struct.unpack_from("<I", data, 4)[0]
        out["targetMask"] = f"0x{t:08X}"
        out["targetSettings"] = [name for bit, name in FTMS_TARGET_BITS.items() if t & (1 << bit)]
    return out


def decode_range_s16_s16_u16(data: bytes, scale: float, unit: str) -> dict[str, Any]:
    out: dict[str, Any] = {"rawHex": hex_str(data), "rawLen": len(data)}
    if len(data) >= 6:
        mn, mx, inc = struct.unpack_from("<hhH", data, 0)
        out["raw"] = {"min": mn, "max": mx, "step": inc}
        out["scaled"] = {
            "min": round(mn * scale, 4),
            "max": round(mx * scale, 4),
            "step": round(inc * scale, 4),
            "unit": unit,
        }
    return out


def decode_range_u16_u16_u16(data: bytes, scale: float, unit: str) -> dict[str, Any]:
    out: dict[str, Any] = {"rawHex": hex_str(data), "rawLen": len(data)}
    if len(data) >= 6:
        mn, mx, inc = struct.unpack_from("<HHH", data, 0)
        out["raw"] = {"min": mn, "max": mx, "step": inc}
        out["scaled"] = {
            "min": round(mn * scale, 4),
            "max": round(mx * scale, 4),
            "step": round(inc * scale, 4),
            "unit": unit,
        }
    return out


def decode_indoor_bike(data: bytes) -> dict[str, Any]:
    out: dict[str, Any] = {"rawHex": hex_str(data)}
    if len(data) < 2:
        return out
    flags = struct.unpack_from("<H", data, 0)[0]
    out["flags"] = f"0x{flags:04X}"
    off = 2

    def take(fmt: str) -> Any | None:
        nonlocal off
        sz = struct.calcsize(fmt)
        if off + sz > len(data):
            return None
        val = struct.unpack_from(fmt, data, off)[0]
        off += sz
        return val

    if not (flags & (1 << 0)):
        v = take("<H")
        if v is not None:
            out["speed_kmh"] = round(v * 0.01, 2)
    if flags & (1 << 1):
        v = take("<H")
        if v is not None:
            out["avg_speed_kmh"] = round(v * 0.01, 2)
    if flags & (1 << 2):
        v = take("<H")
        if v is not None:
            out["cadence_rpm"] = round(v * 0.5, 1)
    if flags & (1 << 3):
        v = take("<H")
        if v is not None:
            out["avg_cadence_rpm"] = round(v * 0.5, 1)
    if flags & (1 << 4):
        if off + 3 <= len(data):
            dist = data[off] | (data[off + 1] << 8) | (data[off + 2] << 16)
            off += 3
            out["distance_m"] = dist
    if flags & (1 << 5):
        v = take("<h")
        if v is not None:
            out["resistance_raw"] = v
    if flags & (1 << 6):
        v = take("<h")
        if v is not None:
            out["power_w"] = v
    if flags & (1 << 7):
        v = take("<h")
        if v is not None:
            out["avg_power_w"] = v
    if flags & (1 << 8):
        te = take("<H")
        eh = take("<H")
        em = take("<B")
        if te is not None:
            out["total_energy_kcal"] = te
        if eh is not None:
            out["energy_per_hour_kcal"] = eh
        if em is not None:
            out["energy_per_min_kcal"] = em
    if flags & (1 << 9):
        v = take("<B")
        if v is not None:
            out["heart_rate_bpm"] = v
    if flags & (1 << 10):
        v = take("<B")
        if v is not None:
            out["met"] = round(v * 0.1, 1)
    if flags & (1 << 11):
        v = take("<H")
        if v is not None:
            out["elapsed_s"] = v
    if flags & (1 << 12):
        v = take("<H")
        if v is not None:
            out["remaining_s"] = v
    return out


def is_interesting(name: str | None, uuids: list[str]) -> bool:
    lname = (name or "").lower()
    luuids = [u.lower() for u in uuids]
    return (
        "domyos" in lname
        or "bike" in lname
        or "ftms" in lname
        or UUID_FTMS in luuids
        or UUID_CHANGYOW in luuids
    )


def print_bt_help(err: Exception) -> None:
    print(
        "\n[MACOS BLUETOOTH ERROR]",
        err,
        "\n\nIf macOS blocked Bluetooth access in this shell, run directly in Terminal.app:\n"
        f"  cd {REPO_ROOT}\n"
        "  uv run --python 3.12 --with bleak python3 scripts/probe_domyos_ble.py --control\n"
        "\n(When macOS prompts for Bluetooth permission for Terminal, click Allow.\n"
        f"The report will be saved to {DEFAULT_OUT}.)",
        file=sys.stderr,
    )


async def scan_devices(timeout: float) -> list[dict[str, Any]]:
    print(f"Scanning BLE for {timeout:.0f} s...")
    found = await BleakScanner.discover(timeout=timeout, return_adv=True)
    items: list[dict[str, Any]] = []
    for dev, adv in found.values():
        name = adv.local_name or dev.name or ""
        uuids = list(adv.service_uuids or [])
        items.append(
            {
                "name": name,
                "address": dev.address,
                "rssi": adv.rssi,
                "serviceUuids": uuids,
                "interesting": is_interesting(name, uuids),
            }
        )
    items.sort(key=lambda d: (not d["interesting"], -(d["rssi"] if d["rssi"] is not None else -999)))
    return items


def pick_target(items: list[dict[str, Any]], name_filter: str | None, addr_filter: str | None) -> dict[str, Any] | None:
    if addr_filter:
        for d in items:
            if d["address"].lower() == addr_filter.lower():
                return d
        return None
    if name_filter:
        needle = name_filter.lower()
        for d in items:
            if needle in (d["name"] or "").lower():
                return d
        return None
    for d in items:
        if "domyos" in (d["name"] or "").lower():
            return d
    for d in items:
        if UUID_FTMS in [u.lower() for u in d["serviceUuids"]]:
            return d
    for d in items:
        if UUID_CHANGYOW in [u.lower() for u in d["serviceUuids"]]:
            return d
    return None


async def run_probe(args: argparse.Namespace) -> int:
    try:
        items = await scan_devices(args.scan_timeout)
    except (BleakError, OSError, PermissionError) as err:
        print_bt_help(err)
        return 3

    relevant = [d for d in items if d["interesting"]]
    print(f"Total BLE devices found: {len(items)} (relevant: {len(relevant)})")
    for d in relevant or items[:15]:
        tag = "*" if d["interesting"] else " "
        svcs = ", ".join(d["serviceUuids"]) if d["serviceUuids"] else "—"
        print(f"  {tag} {d['name'] or '(unnamed)'} | {d['address']} | RSSI {d['rssi']} | svcs: {svcs}")

    if args.scan_only:
        return 0 if relevant else 1

    target = pick_target(items, args.name, args.address)
    if not target:
        print(
            "\nNo Domyos / FTMS bike found.\n"
            "• Pedal a few strokes to wake the console.\n"
            "• Close competing apps (Domyos/E-Connected, Kinomap, Zwift, MyWhoosh).\n"
            "• Run the script again.",
            file=sys.stderr,
        )
        return 1

    print(f"\nConnecting to {target['name'] or '(unnamed)'} ({target['address']})...")
    report: dict[str, Any] = {
        "timestamp": dt.datetime.now(dt.timezone.utc).isoformat(),
        "mode": "control" if args.control else "read",
        "device": target,
        "services": [],
        "hasFtms": False,
        "hasChangYowUart": False,
        "deviceInfo": {},
        "ftms": {},
        "indoorBikeSamples": [],
        "statusNotifications": [],
        "controlTests": [],
    }

    try:
        async with BleakClient(target["address"], timeout=20.0) as client:
            print(f"Connected: {client.is_connected}")
            svc_uuids = set()
            char_uuids = set()
            for svc in client.services:
                su = svc.uuid.lower()
                svc_uuids.add(su)
                s_entry = {"uuid": svc.uuid, "description": svc.description, "characteristics": []}
                print(f"\n[SVC] {svc.uuid} ({svc.description})")
                for ch in svc.characteristics:
                    cu = ch.uuid.lower()
                    char_uuids.add(cu)
                    props = list(ch.properties)
                    s_entry["characteristics"].append(
                        {"uuid": ch.uuid, "description": ch.description, "properties": props}
                    )
                    print(f"  [CHR] {ch.uuid} ({ch.description}) · {', '.join(props)}")
                report["services"].append(s_entry)

            report["hasFtms"] = UUID_FTMS in svc_uuids
            report["hasChangYowUart"] = UUID_CHANGYOW in svc_uuids
            print(
                f"\nService summary: FTMS (0x1826) = {report['hasFtms']} | "
                f"ChangYow UART = {report['hasChangYowUart']}"
            )

            # Read Device Info (0x180A)
            for cu, label in DEVINFO_CHARS.items():
                if cu in char_uuids:
                    try:
                        val = bytes(await client.read_gatt_char(cu))
                        text = val.decode("utf-8", errors="replace").strip("\x00 ")
                        report["deviceInfo"][label] = text
                        print(f"[DEVINFO] {label}: {text}")
                    except Exception as exc:
                        report["deviceInfo"][label] = f"ERROR: {exc}"

            # Read FTMS characteristics
            if UUID_FEATURE in char_uuids:
                try:
                    raw = bytes(await client.read_gatt_char(UUID_FEATURE))
                    dec = decode_feature(raw)
                    report["ftms"]["feature"] = dec
                    print(f"\n[0x2ACC Feature] {dec['rawHex']}")
                    print(f"  machine: {dec.get('machineFeatures', [])}")
                    print(f"  target : {dec.get('targetSettings', [])}")
                except Exception as exc:
                    report["ftms"]["feature"] = {"error": str(exc)}

            range_specs = [
                (UUID_RESISTANCE_RANGE, "resistanceRange", "0x2AD6", lambda b: decode_range_s16_s16_u16(b, 0.1, "res_0.1")),
                (UUID_POWER_RANGE, "powerRange", "0x2AD8", lambda b: decode_range_s16_s16_u16(b, 1.0, "W")),
                (UUID_INCLINE_RANGE, "inclineRange", "0x2AD5", lambda b: decode_range_s16_s16_u16(b, 0.1, "%")),
                (UUID_SPEED_RANGE, "speedRange", "0x2AD4", lambda b: decode_range_u16_u16_u16(b, 0.01, "km/h")),
            ]
            for cu, key, label, decoder in range_specs:
                if cu in char_uuids:
                    try:
                        raw = bytes(await client.read_gatt_char(cu))
                        dec = decoder(raw)
                        report["ftms"][key] = dec
                        print(f"[{label} {key}] {dec['rawHex']} -> raw={dec.get('raw')} scaled={dec.get('scaled')}")
                    except Exception as exc:
                        report["ftms"][key] = {"error": str(exc)}

            # Subscribe to Indoor Bike Data (0x2AD2) and Status (0x2ADA)
            latest_bike: dict[str, Any] = {}

            def on_bike(_sender: Any, data: bytearray) -> None:
                dec = decode_indoor_bike(bytes(data))
                latest_bike.clear()
                latest_bike.update(dec)
                if len(report["indoorBikeSamples"]) < 40:
                    report["indoorBikeSamples"].append(dec)

            def on_status(_sender: Any, data: bytearray) -> None:
                b = bytes(data)
                entry = {"time": dt.datetime.now(dt.timezone.utc).isoformat(), "rawHex": hex_str(b)}
                report["statusNotifications"].append(entry)
                print(f"  [STATUS 0x2ADA] {entry['rawHex']}")

            if UUID_INDOOR_BIKE in char_uuids:
                await client.start_notify(UUID_INDOOR_BIKE, on_bike)
            if UUID_STATUS in char_uuids:
                await client.start_notify(UUID_STATUS, on_status)

            print(f"\nCollecting 0x2AD2 samples for {args.sample_seconds:.0f} s...")
            await asyncio.sleep(args.sample_seconds)
            if report["indoorBikeSamples"]:
                print(f"Samples received: {len(report['indoorBikeSamples'])}")
                print(f"  Latest: {report['indoorBikeSamples'][-1]}")
            else:
                print("No samples received on 0x2AD2 (pedal a few strokes to generate data).")

            # Control Point tests
            if args.control and UUID_CONTROL_POINT in char_uuids:
                print("\n=== FTMS CONTROL POINT TESTS (0x2AD9) ===")
                cp_queue: asyncio.Queue[bytes] = asyncio.Queue()

                def on_cp(_sender: Any, data: bytearray) -> None:
                    cp_queue.put_nowait(bytes(data))

                await client.start_notify(UUID_CONTROL_POINT, on_cp)

                async def send_cp(label: str, payload: bytes, wait_after: float = 1.0) -> dict[str, Any]:
                    while not cp_queue.empty():
                        cp_queue.get_nowait()
                    before_res = latest_bike.get("resistance_raw")
                    try:
                        await client.write_gatt_char(UUID_CONTROL_POINT, payload, response=True)
                    except Exception as exc:
                        rec = {
                            "label": label,
                            "txHex": hex_str(payload),
                            "error": str(exc),
                            "resBefore": before_res,
                            "resAfter": latest_bike.get("resistance_raw"),
                        }
                        print(f"  [TX] {label}: {rec['txHex']} -> WRITE ERROR: {exc}")
                        report["controlTests"].append(rec)
                        return rec

                    rx: bytes | None = None
                    try:
                        rx = await asyncio.wait_for(cp_queue.get(), timeout=2.5)
                    except asyncio.TimeoutError:
                        rx = None

                    if wait_after > 0:
                        await asyncio.sleep(wait_after)
                    after_res = latest_bike.get("resistance_raw")
                    code = rx[2] if rx and len(rx) >= 3 and rx[0] == 0x80 else None
                    code_name = RESULT_CODES.get(code, f"UNKNOWN({code})") if code is not None else "NO_INDICATION"
                    rec = {
                        "label": label,
                        "txHex": hex_str(payload),
                        "rxHex": hex_str(rx) if rx is not None else None,
                        "resultCode": code,
                        "resultName": code_name,
                        "resBefore": before_res,
                        "resAfter": after_res,
                        "sampleAfter": dict(latest_bike) if latest_bike else None,
                    }
                    print(
                        f"  [CP] {label:<28} TX={rec['txHex']:<20} RX={str(rec['rxHex']):<10} "
                        f"({code_name}) | res: {before_res} -> {after_res}"
                    )
                    report["controlTests"].append(rec)
                    return rec

                async def ensure_control() -> None:
                    await send_cp("Request Control (00)", bytes([0x00]), wait_after=0.4)
                    await send_cp("Start / Resume (07)", bytes([0x07]), wait_after=0.6)

                async def send_cp_with_recovery(label: str, payload: bytes, wait_after: float = 1.6) -> dict[str, Any]:
                    rec = await send_cp(label, payload, wait_after=wait_after)
                    if rec.get("resultCode") == 0x05:
                        print("    -> CONTROL_NOT_PERMITTED (0x05); repeating 00 -> 07 and retrying...")
                        await ensure_control()
                        rec = await send_cp(label + " [retry]", payload, wait_after=wait_after)
                    return rec

                await ensure_control()

                # Format A: 2 bytes x1
                a10 = await send_cp_with_recovery("Res A 2B x1 lvl=10", bytes([0x04, 0x0A]))
                a20 = await send_cp_with_recovery("Res A 2B x1 lvl=20", bytes([0x04, 0x14]))
                fmt_a_ok = a10.get("resultCode") == 0x01 or a20.get("resultCode") == 0x01
                fmt_a_changed = (
                    (a10.get("resAfter") is not None and a10.get("resAfter") != a10.get("resBefore"))
                    or (a20.get("resAfter") is not None and a20.get("resAfter") != a20.get("resBefore"))
                )

                # Format B: 3 bytes SINT16 LE x10
                b10 = await send_cp_with_recovery("Res B 3B S16 x10 =10.0", bytes([0x04, 0x64, 0x00]))
                b20 = await send_cp_with_recovery("Res B 3B S16 x10 =20.0", bytes([0x04, 0xC8, 0x00]))
                b32 = await send_cp_with_recovery("Res B 3B S16 x10 =32.0", bytes([0x04, 0x40, 0x01]))
                fmt_b_ok = any(x.get("resultCode") == 0x01 for x in (b10, b20, b32))
                fmt_b_changed = any(
                    x.get("resAfter") is not None and x.get("resAfter") != x.get("resBefore")
                    for x in (b10, b20, b32)
                )

                # Format C: 2 bytes x0.1 (only if A and B failed or did not change resistance)
                fmt_c_ok = False
                if not ((fmt_a_ok and fmt_a_changed) or (fmt_b_ok and fmt_b_changed)):
                    c10 = await send_cp_with_recovery("Res C 2B x0.1 =10.0", bytes([0x04, 0x64]))
                    c20 = await send_cp_with_recovery("Res C 2B x0.1 =20.0", bytes([0x04, 0xC8]))
                    fmt_c_ok = c10.get("resultCode") == 0x01 or c20.get("resultCode") == 0x01

                # Native ERG 150 W (0x05 96 00)
                await send_cp_with_recovery("ERG 150W (05 96 00)", bytes([0x05, 0x96, 0x00]), wait_after=1.6)

                # Simulation test: wind=0, grade=+3.00% (300=0x012C LE -> 2C 01), crr=0, cw=0
                await send_cp_with_recovery(
                    "Sim grade +3% (11 ...)",
                    bytes([0x11, 0x00, 0x00, 0x2C, 0x01, 0x00, 0x00]),
                    wait_after=1.6,
                )

                # Gentle reset back to level 4
                if fmt_a_ok and fmt_a_changed:
                    await send_cp("Reset lvl 4 (A 2B)", bytes([0x04, 0x04]), wait_after=0.8)
                elif fmt_b_ok and fmt_b_changed:
                    await send_cp("Reset lvl 4 (B 3B)", bytes([0x04, 0x28, 0x00]), wait_after=0.8)
                elif fmt_c_ok:
                    await send_cp("Reset lvl 4 (C 2B)", bytes([0x04, 0x28]), wait_after=0.8)
                elif fmt_a_ok:
                    await send_cp("Reset lvl 4 (A 2B)", bytes([0x04, 0x04]), wait_after=0.8)
                elif fmt_b_ok:
                    await send_cp("Reset lvl 4 (B 3B)", bytes([0x04, 0x28, 0x00]), wait_after=0.8)

                await client.stop_notify(UUID_CONTROL_POINT)

            if UUID_INDOOR_BIKE in char_uuids:
                await client.stop_notify(UUID_INDOOR_BIKE)
            if UUID_STATUS in char_uuids:
                await client.stop_notify(UUID_STATUS)

    except (BleakError, OSError, PermissionError) as err:
        print_bt_help(err)
        return 3

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"\nReport saved to: {out_path}")
    return 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Probe Domyos Training Bike 900 over BLE on macOS.")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--scan-only", action="store_true", help="Only scan BLE devices and exit.")
    mode.add_argument("--read", action="store_true", help="Read GATT services, ranges, and 0x2AD2 samples (default).")
    mode.add_argument("--control", action="store_true", help="Run full GATT read + FTMS Control Point tests.")
    parser.add_argument("--name", help="Substring filter for device name.")
    parser.add_argument("--address", help="Exact device address/UUID (CoreBluetooth UUID on macOS).")
    parser.add_argument("--scan-timeout", type=float, default=8.0, help="BLE scan duration in seconds.")
    parser.add_argument("--sample-seconds", type=float, default=5.0, help="Seconds to collect 0x2AD2 samples.")
    parser.add_argument("--out", default=str(DEFAULT_OUT), help="Output JSON report path.")
    return parser.parse_args()


if __name__ == "__main__":
    raise SystemExit(asyncio.run(run_probe(parse_args())))
