#!/usr/bin/env python3
"""Automated BLE power calibration sweep for Domyos Training Bike 900.

Uses the verified 2-byte FTMS resistance command (0x04 <level 1..32>) to step
through resistance levels while you pedal at a steady cadence, recording median
(level, rpm, power_w, speed_kmh) into docs/tb900-calibration.json.

Examples:
    uv run --python 3.12 --with bleak python3 scripts/calibrate_domyos_ble.py --sweep 1
    uv run --python 3.12 --with bleak python3 scripts/calibrate_domyos_ble.py --sweep 2 --speak
    uv run --python 3.12 --with bleak python3 scripts/calibrate_domyos_ble.py --sweep all --speak
"""

from __future__ import annotations

import argparse
import asyncio
import datetime as dt
import json
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from probe_domyos_ble import (  # noqa: E402
    BleakClient,
    BleakError,
    REPO_ROOT,
    RESULT_CODES,
    UUID_CONTROL_POINT,
    UUID_INDOOR_BIKE,
    UUID_STATUS,
    decode_indoor_bike,
    hex_str,
    pick_target,
    print_bt_help,
    scan_devices,
)

DEFAULT_OUT = REPO_ROOT / "docs" / "tb900-calibration.json"

SWEEP_PRESETS: dict[str, dict[str, Any]] = {
    "1": {
        "name": "sweep1_low_cadence",
        "targetRpm": "70-75",
        "levels": [2, 6, 10, 14, 18, 22, 26],
    },
    "2": {
        "name": "sweep2_high_cadence",
        "targetRpm": "85-90",
        "levels": [2, 6, 10, 14, 18, 22],
    },
}


def speak_async(enabled: bool, text: str) -> None:
    if not enabled:
        return
    try:
        subprocess.Popen(
            ["say", text],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    except FileNotFoundError:
        pass


def load_existing(path: Path) -> dict[str, Any]:
    if path.exists():
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                return data
        except (OSError, json.JSONDecodeError):
            pass
    return {"device": None, "sweeps": {}}


def save_report(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")


async def run_calibration(args: argparse.Namespace) -> int:
    if args.levels:
        levels_override = [int(x.strip()) for x in args.levels.split(",") if x.strip()]
        for lv in levels_override:
            if not (1 <= lv <= 32):
                print(f"ERROR: invalid level {lv} (must be 1..32)", file=sys.stderr)
                return 2
        plan = [{"key": "custom", "name": "custom", "targetRpm": "steady", "levels": levels_override}]
    elif args.sweep == "all":
        plan = [
            {"key": "1", **SWEEP_PRESETS["1"]},
            {"key": "2", **SWEEP_PRESETS["2"]},
        ]
    else:
        plan = [{"key": args.sweep, **SWEEP_PRESETS[args.sweep]}]

    try:
        items = await scan_devices(args.scan_timeout)
    except (BleakError, OSError, PermissionError) as err:
        print_bt_help(err)
        return 3

    target = pick_target(items, args.name, args.address)
    if not target:
        print(
            "No Domyos / FTMS bike found. Pedal to wake the console and try again.",
            file=sys.stderr,
        )
        return 1

    print(f"Connecting to {target['name'] or '(unnamed)'} ({target['address']})...")
    out_path = Path(args.out)
    report = load_existing(out_path)
    report["device"] = target
    report["updatedAt"] = dt.datetime.now(dt.timezone.utc).isoformat()
    report.setdefault("sweeps", {})

    try:
        async with BleakClient(target["address"], timeout=20.0) as client:
            latest: dict[str, Any] = {}
            samples_buf: list[dict[str, Any]] = []
            recording = False
            cp_queue: asyncio.Queue[bytes] = asyncio.Queue()

            def on_bike(_sender: Any, data: bytearray) -> None:
                dec = decode_indoor_bike(bytes(data))
                dec["mono"] = time.monotonic()
                latest.clear()
                latest.update(dec)
                if recording:
                    samples_buf.append(dec)

            def on_status(_sender: Any, data: bytearray) -> None:
                b = bytes(data)
                if len(b) >= 2 and b[0] == 0x07:
                    return
                print(f"  [STATUS] {hex_str(b)}", flush=True)

            def on_cp(_sender: Any, data: bytearray) -> None:
                cp_queue.put_nowait(bytes(data))

            await client.start_notify(UUID_INDOOR_BIKE, on_bike)
            try:
                await client.start_notify(UUID_STATUS, on_status)
            except Exception:
                pass
            await client.start_notify(UUID_CONTROL_POINT, on_cp)

            async def send_cp(payload: bytes) -> int | None:
                while not cp_queue.empty():
                    cp_queue.get_nowait()
                await client.write_gatt_char(UUID_CONTROL_POINT, payload, response=True)
                try:
                    rx = await asyncio.wait_for(cp_queue.get(), timeout=2.5)
                    return rx[2] if len(rx) >= 3 and rx[0] == 0x80 else None
                except asyncio.TimeoutError:
                    return None

            async def ensure_control() -> None:
                c0 = await send_cp(bytes([0x00]))
                await asyncio.sleep(0.3)
                c7 = await send_cp(bytes([0x07]))
                await asyncio.sleep(0.3)
                print(
                    f"FTMS control: 00->{RESULT_CODES.get(c0, c0)} | 07->{RESULT_CODES.get(c7, c7)}",
                    flush=True,
                )

            async def set_level(level: int) -> int | None:
                code = await send_cp(bytes([0x04, level]))
                if code == 0x05:
                    print(f"  [0x05] Control revoked at level {level}; recovering...", flush=True)
                    await ensure_control()
                    code = await send_cp(bytes([0x04, level]))
                return code

            async def reset_gentle() -> None:
                try:
                    code = await set_level(4)
                    print(f"\nGentle reset -> level 4 ({RESULT_CODES.get(code, code)})", flush=True)
                except Exception as exc:
                    print(f"\nWarning while resetting to level 4: {exc}", flush=True)

            await ensure_control()

            try:
                for idx_s, sweep_cfg in enumerate(plan):
                    if idx_s > 0:
                        print("\nPausing 15 s at level 4 before the next sweep...", flush=True)
                        speak_async(args.speak, "Fifteen second pause. Increase cadence to eighty five to ninety r p m.")
                        await set_level(4)
                        await asyncio.sleep(15.0)

                    print(
                        f"\n=== {sweep_cfg['name']} (target cadence: {sweep_cfg['targetRpm']} rpm | "
                        f"levels: {sweep_cfg['levels']}) ===",
                        flush=True,
                    )
                    print(
                        f"{'Level':>5} | {'OK':>4} | {'RPM med':>7} | {'W med':>6} | "
                        f"{'W min–max':>11} | {'km/h':>5} | {'N':>3}",
                        flush=True,
                    )
                    print("-" * 60, flush=True)

                    rows: list[dict[str, Any]] = []
                    stopped_early = False

                    for lv in sweep_cfg["levels"]:
                        speak_async(args.speak, f"Level {lv}")
                        code = await set_level(lv)
                        ok_flag = code == 0x01

                        # Settle phase: monitor safety min-rpm cutoff
                        settle_end = time.monotonic() + args.settle
                        while time.monotonic() < settle_end:
                            await asyncio.sleep(0.25)

                        # Measure phase
                        samples_buf.clear()
                        recording = True
                        meas_end = time.monotonic() + args.measure
                        low_rpm_hits = 0
                        while time.monotonic() < meas_end:
                            await asyncio.sleep(0.25)
                            cur_rpm = latest.get("cadence_rpm")
                            if cur_rpm is not None and cur_rpm < args.min_rpm and lv >= 14:
                                low_rpm_hits += 1
                                if low_rpm_hits >= 8:  # ~2 s below min_rpm
                                    print(
                                        f"  [SAFETY] Cadence ({cur_rpm} rpm) below {args.min_rpm} rpm "
                                        f"at level {lv}. Ending sweep early.",
                                        flush=True,
                                    )
                                    stopped_early = True
                                    break
                            else:
                                low_rpm_hits = 0
                        recording = False

                        # Prefer samples at the requested resistance level and moving cadence
                        valid = [
                            s for s in samples_buf
                            if s.get("cadence_rpm", 0) >= 30
                            and s.get("power_w") is not None
                            and s.get("resistance_raw") == lv
                        ]
                        if len(valid) < 3:
                            valid = [
                                s for s in samples_buf
                                if s.get("cadence_rpm", 0) >= 30
                                and s.get("power_w") is not None
                            ]

                        if valid:
                            rpms = [float(s["cadence_rpm"]) for s in valid]
                            watts = [float(s["power_w"]) for s in valid]
                            speeds = [float(s["speed_kmh"]) for s in valid if s.get("speed_kmh") is not None]
                            rpm_med = round(statistics.median(rpms), 1)
                            w_med = round(statistics.median(watts), 1)
                            w_min = int(round(min(watts)))
                            w_max = int(round(max(watts)))
                            spd_med = round(statistics.median(speeds), 1) if speeds else None
                        else:
                            rpm_med = w_med = spd_med = None
                            w_min = w_max = None

                        row = {
                            "level": lv,
                            "controlCode": code,
                            "controlName": RESULT_CODES.get(code, str(code)),
                            "rpmMedian": rpm_med,
                            "powerMedianW": w_med,
                            "powerMinW": w_min,
                            "powerMaxW": w_max,
                            "speedMedianKmh": spd_med,
                            "sampleCount": len(valid),
                            "rawSamples": len(samples_buf),
                        }
                        rows.append(row)

                        rng_txt = f"{w_min}–{w_max}" if w_min is not None else "—"
                        print(
                            f"{lv:>5} | {'OK' if ok_flag else str(code):>4} | "
                            f"{str(rpm_med) if rpm_med is not None else '—':>7} | "
                            f"{str(w_med) if w_med is not None else '—':>6} | "
                            f"{rng_txt:>11} | "
                            f"{str(spd_med) if spd_med is not None else '—':>5} | "
                            f"{len(valid):>3}",
                            flush=True,
                        )

                        if stopped_early:
                            break

                    report["sweeps"][sweep_cfg["name"]] = {
                        "timestamp": dt.datetime.now(dt.timezone.utc).isoformat(),
                        "targetRpm": sweep_cfg["targetRpm"],
                        "settleSeconds": args.settle,
                        "measureSeconds": args.measure,
                        "stoppedEarly": stopped_early,
                        "rows": rows,
                    }
                    report["updatedAt"] = dt.datetime.now(dt.timezone.utc).isoformat()
                    save_report(out_path, report)
                    print(f"Sweep saved to: {out_path}", flush=True)
                    speak_async(args.speak, "End of sweep. Level four.")
            finally:
                recording = False
                await reset_gentle()
                for uuid in (UUID_CONTROL_POINT, UUID_INDOOR_BIKE, UUID_STATUS):
                    try:
                        await client.stop_notify(uuid)
                    except Exception:
                        pass
    except (BleakError, OSError, PermissionError) as err:
        print_bt_help(err)
        return 3

    return 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Calibrate Domyos Training Bike 900 power curve over BLE.")
    parser.add_argument("--sweep", choices=["1", "2", "all"], default="1", help="Which calibration sweep to run.")
    parser.add_argument("--levels", help="Optional comma-separated levels (1..32), overrides --sweep.")
    parser.add_argument("--settle", type=float, default=4.0, help="Seconds to settle after each level change.")
    parser.add_argument("--measure", type=float, default=8.0, help="Seconds to record samples per level.")
    parser.add_argument("--min-rpm", type=float, default=45.0, help="Safety cutoff cadence for levels >= 14.")
    parser.add_argument("--speak", action="store_true", help="Announce level changes using macOS 'say'.")
    parser.add_argument("--name", help="Substring filter for BLE device name.")
    parser.add_argument("--address", help="Exact BLE device address/UUID.")
    parser.add_argument("--scan-timeout", type=float, default=8.0, help="BLE scan duration in seconds.")
    parser.add_argument("--out", default=str(DEFAULT_OUT), help="Output JSON path.")
    return parser.parse_args()


if __name__ == "__main__":
    raise SystemExit(asyncio.run(run_calibration(parse_args())))
