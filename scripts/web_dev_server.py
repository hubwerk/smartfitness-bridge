#!/usr/bin/env python3
"""Local dev server for the SmartFitness Bridge web UI.

Serves src/variants/web/assets/index.html directly from disk on every GET /
request (no firmware compile or ESP32 needed) with realistic mocked REST and
WebSocket (RFC 6455) endpoints so UI edits show up on a browser refresh.

Usage:
    python3 scripts/web_dev_server.py [--host 127.0.0.1] [--port 8765] [--no-debug-web]
"""

import argparse
import base64
import copy
import hashlib
import json
import math
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from embed_web_assets import web_content  # noqa: E402

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

GATT = {
    "ftms": ("1826", [
        ("2acc", "Fitness Machine Feature", "read"),
        ("2ad2", "Indoor Bike Data", "notify"),
        ("2ad3", "Training Status", "read/notify"),
        ("2ad5", "Supported Inclination Range", "read"),
        ("2ad4", "Supported Speed Range", "read"),
        ("2ad6", "Supported Resistance Level Range", "read"),
        ("2ad8", "Supported Power Range", "read"),
        ("2ad9", "Fitness Machine Control Point", "write/indicate"),
        ("2ada", "Fitness Machine Status", "notify"),
    ]),
    "cps": ("1818", [
        ("2a63", "Cycling Power Measurement", "notify"),
        ("2a65", "Cycling Power Feature", "read"),
        ("2a5d", "Sensor Location", "read"),
    ]),
    "hr": ("180d", [
        ("2a37", "Heart Rate Measurement", "notify"),
    ]),
    "csc": ("1816", [
        ("2a5b", "CSC Measurement", "notify"),
        ("2a5c", "CSC Feature", "read"),
        ("2a5d", "Sensor Location", "read"),
        ("2a55", "SC Control Point", "write/indicate"),
    ]),
    "rsc": ("1814", [
        ("2a53", "RSC Measurement", "notify"),
        ("2a54", "RSC Feature", "read"),
    ]),
}


def make_ble_services(mask, active_client):
    bits = [
        (1, "ftms", "Fitness Machine (FTMS)", True),
        (2, "cps", "Cycling Power (CPS)", True),
        (4, "hr", "Heart Rate", True),
        (8, "csc", "Cycling Speed/Cadence (CSC)", True),
        (16, "rsc", "Running Speed/Cadence (RSC)", False),
    ]
    out = []
    for bit, ident, name, available in bits:
        enabled = (mask == 0 and ident == "ftms") or bool(mask & bit)
        out.append({
            "id": ident,
            "name": name,
            "enabled": enabled,
            "available": available,
            "active": bool(enabled and available and active_client),
            "uuid": GATT[ident][0],
            "characteristics": [
                {"uuid": uuid, "name": char_name, "properties": props}
                for uuid, char_name, props in GATT[ident][1]
            ],
        })
    return out


def make_ant_channels(mask, stick_open):
    bits = [
        (1, "fec", "FE-C", 17, True),
        (2, "power", "Power", 11, True),
        (4, "hr", "HR", 120, True),
        (8, "speed-cadence", "Speed / cadence", 121, True),
        (16, "sdm", "Footpod", 124, False),
    ]
    out = []
    for bit, ident, name, device_type, available in bits:
        enabled = (mask == 0 and ident == "fec") or bool(mask & bit)
        out.append({
            "id": ident,
            "name": name,
            "deviceType": device_type,
            "enabled": enabled,
            "open": bool(enabled and available and stick_open),
            "available": available,
        })
    return out


class BridgeState:
    def __init__(self, debug_web=True):
        self.lock = threading.Lock()
        self.debug_web = debug_web
        self.clients = set()
        self.clients_lock = threading.Lock()
        self.next_id = 1
        self.results = {}
        self.debug_enabled = True
        self.debug_buf = bytearray()
        self.debug_end = 0
        self.tick_count = 0
        self.hr_override = None
        self.energy_kj = 243.0

        self.paired = {
            "name": "Domyos-Bike-XXXX",
            "address": "c4:8e:8f:12:34:56",
            "addressType": "public",
            "adapter": "ftms",
            "advertisedServices": ["1826", "180d", "49535343-fe7d-4ae5-8fa9-9fafd205e455"],
            "advertisedServiceNames": {
                "1826": "FTMS",
                "180d": "HR",
                "49535343-fe7d-4ae5-8fa9-9fafd205e455": "ChangYow UART",
            },
            "subscriptions": [
                {
                    "service": "00001826-0000-1000-8000-00805f9b34fb",
                    "characteristic": "00002ad2-0000-1000-8000-00805f9b34fb",
                    "characteristicName": "Indoor Bike Data",
                    "name": "FTMS",
                    "state": "ok",
                    "indicate": False,
                    "reason": "",
                },
                {
                    "service": "00001826-0000-1000-8000-00805f9b34fb",
                    "characteristic": "00002ad9-0000-1000-8000-00805f9b34fb",
                    "characteristicName": "Fitness Machine Control Point",
                    "name": "FTMS",
                    "state": "ok",
                    "indicate": True,
                    "reason": "",
                },
            ],
        }

        self.config = {
            "type": "config",
            "version": "1.0.0-dev",
            "ftmsName": "Domyos-TB900-Bridge",
            "outputProtocol": "both",
            "ftmsOutputProfile": "auto",
            "ftmsInput": True,
            "antAvailable": True,
            "ftmsOutputServices": 11,
            "antOutputServices": 0,
            "simulatedTrainer": False,
            "wifiSsid": "HomeWiFi_IoT",
            "wifiPasswordSet": True,
            "apPasswordDefault": True,
            "https": True,
            "unsaved": False,
            "networkRestartPending": False,
        }

        self.status = {
            "type": "status",
            "version": "1.0.0-dev",
            "devSimulator": True,
            "devices": {
                "bike": "connected",
                "watch": "connected",
                "hrm": "connected",
                "app": "connected",
            },
            "state": "control-ready",
            "telemetry": {
                "power": 185,
                "cadence": 86,
                "speed": 31.8,
                "heartRate": 142,
                "incline": 2.0,
                "resistance": 14,
                "distance": 12400,
                "elapsed": 1380,
                "totalEnergy": 243,
            },
            "deviceName": "Domyos Training Bike 900",
            "trainer": True,
            "canControl": True,
            "controls": ["power", "resistance", "incline"],
            "target": {"control": "power", "value": 185},
            "input": {
                "source": "ble",
                "profile": "bike",
                "bleAvailable": True,
                "link": "connected",
                "protocol": "ftms",
                "stale": False,
                "scanning": False,
                "error": "",
                "reconnectAttempts": 0,
                "nextAttemptMs": 0,
                "autoConnect": True,
                "paired": copy.deepcopy(self.paired),
                "dropped": {"scans": 0, "events": 0, "notifications": 0, "commands": 0},
            },
            "ftmsOutput": {
                "enabled": True,
                "profile": "bike",
                "override": "auto",
                "name": "Domyos-TB900-Bridge",
                "advertising": True,
                "client": True,
                "control": False,
                "clientAddress": "",
                "clientAddressType": "",
                "restartRequired": False,
                "services": make_ble_services(self.config["ftmsOutputServices"], True),
            },
            "outputProtocol": "both",
            "antOutput": {
                "enabled": True,
                "available": True,
                "link": "open",
                "stick": True,
                "open": True,
                "deviceNumber": 4660,
                "profile": "bike",
                "display": True,
                "control": True,
                "hardware": "USB 0fcf:1008",
                "channels": make_ant_channels(self.config["antOutputServices"], True),
                "error": "",
                "channelLimit": 8,
            },
            "unsaved": False,
            "network": {
                "mode": "sta",
                "ssid": "HomeWiFi_IoT",
                "ip": "127.0.0.1",
                "hostname": "smartfitness",
                "stations": 0,
            },
        }

        self.scan = {
            "type": "scan",
            "scanning": False,
            "bleAvailable": True,
            "dropped": 0,
            "devices": [
                {**copy.deepcopy(self.paired), "rssi": -46, "connectable": True, "services": ["0x1826", "0x180d"]},
                {
                    "name": "HRM-Pro",
                    "address": "d0:11:22:33:44:55",
                    "addressType": "random",
                    "adapter": "hrs",
                    "rssi": -62,
                    "connectable": True,
                    "services": ["0x180d"],
                },
            ],
            "adapters": [
                {"id": "ftms", "label": "FTMS fitness machine", "controllable": True, "advertisementOnly": False},
                {"id": "domyos", "label": "Domyos ChangYow bike", "controllable": True, "advertisementOnly": False},
                {"id": "hrs", "label": "Heart rate monitor", "controllable": False, "advertisementOnly": False},
            ],
        }

        self.firmware = {
            "type": "firmware",
            "version": "1.0.0-dev",
            "variant": "web",
            "build": "dev",
            "repository": "pereiraru/smartfitness-bridge",
            "running": {"slot": "app0", "state": "valid", "bootable": True, "version": "1.0.0-dev", "variant": "web"},
            "other": {"slot": "app1", "state": "valid", "bootable": True, "version": "0.9.0", "variant": "web"},
            "pendingVerify": False,
            "rolledBack": False,
            "online": {"state": "idle"},
            "update": {"state": "idle", "received": 0, "total": 0},
        }

        self.wifi_scan = {
            "type": "wifi-scan",
            "scanning": False,
            "networks": [
                {"ssid": "HomeWiFi_IoT", "rssi": -42, "secure": True},
                {"ssid": "HomeWiFi_5G", "rssi": -49, "secure": True},
                {"ssid": "Guest", "rssi": -72, "secure": False},
            ],
        }

        self.append_debug("[BOOT] SmartFitness Bridge dev simulator ready\n")
        self.append_debug("[ANT] USB stick USB 0fcf:1008 attached\n")
        self.append_debug("[BLE] Connected to Domyos-Bike-900 (FTMS 0x1826)\n")
        self.append_debug("[FTMS] Control granted (0x00 -> 80 00 01, 0x07 -> 80 07 01)\n")

    def append_debug(self, line):
        if not self.debug_enabled:
            return None
        data = line.encode("utf-8")
        start = self.debug_end
        self.debug_buf.extend(data)
        if len(self.debug_buf) > 128 * 1024:
            del self.debug_buf[: len(self.debug_buf) - 128 * 1024]
        self.debug_end += len(data)
        return {
            "type": "debug",
            "start": start,
            "end": self.debug_end,
            "reset": False,
            "data": base64.b64encode(data).decode("ascii"),
        }

    def sync_outputs_locked(self):
        proto = self.config["outputProtocol"]
        ble_on = proto in ("ble-ftms", "both")
        ant_on = proto in ("ant-fec", "both")
        self.status["outputProtocol"] = proto
        self.status["ftmsOutput"]["name"] = self.config["ftmsName"]
        self.status["ftmsOutput"]["enabled"] = ble_on
        self.status["ftmsOutput"]["advertising"] = ble_on
        self.status["ftmsOutput"]["client"] = ble_on
        self.status["ftmsOutput"]["control"] = ble_on
        self.status["ftmsOutput"]["services"] = make_ble_services(
            self.config.get("ftmsOutputServices", 1), ble_on
        )
        self.status["antOutput"]["enabled"] = ant_on
        self.status["antOutput"]["open"] = ant_on
        self.status["antOutput"]["display"] = ant_on
        self.status["antOutput"]["control"] = ant_on
        self.status["antOutput"]["link"] = "open" if ant_on else "disabled"
        self.status["antOutput"]["channels"] = make_ant_channels(
            self.config.get("antOutputServices", 0), ant_on
        )
        self.status["network"]["ssid"] = self.config["wifiSsid"]

    def snapshot_status(self):
        with self.lock:
            return copy.deepcopy(self.status)

    def snapshot_config(self):
        with self.lock:
            return copy.deepcopy(self.config)

    def snapshot_scan(self):
        with self.lock:
            return copy.deepcopy(self.scan)

    def snapshot_firmware(self):
        with self.lock:
            return copy.deepcopy(self.firmware)

    def record_result(self, ok, message):
        with self.lock:
            ident = self.next_id
            self.next_id += 1
            result = {
                "type": "result",
                "id": ident,
                "done": True,
                "ok": ok,
                "message": message,
            }
            self.results[ident] = result
            if len(self.results) > 100:
                oldest = min(self.results)
                del self.results[oldest]
            return ident, result

    def add_client(self, ws):
        with self.clients_lock:
            self.clients.add(ws)

    def remove_client(self, ws):
        with self.clients_lock:
            self.clients.discard(ws)

    def broadcast(self, payload):
        text = json.dumps(payload)
        with self.clients_lock:
            targets = list(self.clients)
        dead = []
        for ws in targets:
            if not ws.send_text(text):
                dead.append(ws)
        if dead:
            with self.clients_lock:
                for ws in dead:
                    self.clients.discard(ws)

    def telemetry_step(self):
        debug_msg = None
        with self.lock:
            self.tick_count += 1
            t = self.tick_count
            if self.status["input"]["link"] == "connected":
                tel = self.status["telemetry"]
                tgt = self.status["target"]
                current_p = float(tel["power"])
                if tgt["control"] == "power":
                    goal = float(tgt["value"])
                    next_p = current_p + (goal - current_p) * 0.35 + math.sin(t * 0.5) * 3.0
                elif tgt["control"] == "resistance":
                    goal = 30.0 + float(tgt["value"]) * 3.2
                    next_p = current_p + (goal - current_p) * 0.3 + math.sin(t * 0.5) * 2.5
                else:
                    goal = 150.0 + float(tgt["value"]) * 12.0
                    next_p = current_p + (goal - current_p) * 0.3 + math.sin(t * 0.5) * 2.5
                tel["power"] = max(0, int(round(next_p)))
                tel["cadence"] = int(round(86 + math.sin(t * 0.33) * 2.0))
                # Sweep smoothly through Garmin HR_RESERVE zones Z1..Z5 (124..184 bpm) over ~50 s
                if self.hr_override is not None:
                    tel["heartRate"] = max(50, min(200, int(round(self.hr_override + math.sin(t * 0.7) * 1.5))))
                else:
                    tel["heartRate"] = int(round(154 + math.sin(t * 0.125) * 30.0))
                tel["speed"] = round(31.8 + math.sin(t * 0.27) * 1.1, 1)
                if tgt["control"] == "resistance":
                    tel["resistance"] = max(1, min(32, int(round(1 + float(tgt["value"]) * 31.0 / 100.0))))
                else:
                    tel["resistance"] = max(1, min(32, int(round(1 + (tel["power"] - 35.0) / 11.5))))
                tel["elapsed"] += 1
                tel["distance"] = int(tel["distance"] + tel["speed"] / 3.6)
                # Real cycling mechanical work: 1 kJ ≈ 1 kcal (~23.9% efficiency)
                self.energy_kj += max(0.0, float(tel["power"])) / 1000.0
                tel["totalEnergy"] = int(round(self.energy_kj))
                if t % 5 == 0:
                    debug_msg = self.append_debug(
                        f"[DATA] P={tel['power']}W CAD={tel['cadence']}rpm SPD={tel['speed']}km/h HR={tel['heartRate']}bpm\n"
                    )
            snapshot = copy.deepcopy(self.status)
        self.broadcast(snapshot)
        if debug_msg and self.debug_web:
            self.broadcast(debug_msg)


class WsClient:
    def __init__(self, rfile, wfile, sock):
        self.rfile = rfile
        self.wfile = wfile
        self.sock = sock
        self.write_lock = threading.Lock()
        self.closed = False

    def _send_frame(self, opcode, payload):
        if self.closed:
            return False
        length = len(payload)
        header = bytearray([0x80 | (opcode & 0x0F)])
        if length < 126:
            header.append(length)
        elif length < 65536:
            header.append(126)
            header.extend(struct.pack("!H", length))
        else:
            header.append(127)
            header.extend(struct.pack("!Q", length))
        with self.write_lock:
            if self.closed:
                return False
            try:
                self.wfile.write(bytes(header) + payload)
                self.wfile.flush()
                return True
            except OSError:
                self.closed = True
                return False

    def send_text(self, text):
        return self._send_frame(0x1, text.encode("utf-8"))

    def send_pong(self, payload):
        return self._send_frame(0xA, payload)

    def read_loop(self):
        try:
            while not self.closed:
                head = self.rfile.read(2)
                if len(head) < 2:
                    break
                opcode = head[0] & 0x0F
                masked = bool(head[1] & 0x80)
                length = head[1] & 0x7F
                if length == 126:
                    ext = self.rfile.read(2)
                    if len(ext) < 2:
                        break
                    length = struct.unpack("!H", ext)[0]
                elif length == 127:
                    ext = self.rfile.read(8)
                    if len(ext) < 8:
                        break
                    length = struct.unpack("!Q", ext)[0]
                mask = self.rfile.read(4) if masked else b""
                if masked and len(mask) < 4:
                    break
                data = self.rfile.read(length) if length else b""
                if len(data) < length:
                    break
                if masked:
                    data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
                if opcode == 0x8:  # close
                    self._send_frame(0x8, b"")
                    break
                if opcode == 0x9:  # ping
                    self.send_pong(data)
        except OSError:
            pass
        finally:
            self.closed = True


def make_handler(state):
    class DevHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            # Keep dev server logs quiet except errors and explicit status lines.
            return

        def _send_bytes(self, body, content_type, status=200, extra_headers=None):
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            if extra_headers:
                for key, value in extra_headers.items():
                    self.send_header(key, str(value))
            self.end_headers()
            self.wfile.write(body)

        def _send_json(self, obj, status=200):
            body = json.dumps(obj).encode("utf-8")
            self._send_bytes(body, "application/json; charset=utf-8", status=status)

        def _read_json(self):
            length = int(self.headers.get("Content-Length", "0") or "0")
            if length <= 0:
                return {}
            raw = self.rfile.read(length)
            if not raw:
                return {}
            try:
                return json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                return {}

        def _handle_ws(self):
            key = self.headers.get("Sec-WebSocket-Key")
            if not key:
                self._send_json({"error": "missing Sec-WebSocket-Key"}, status=400)
                return
            accept = base64.b64encode(
                hashlib.sha1((key.strip() + WS_GUID).encode("ascii")).digest()
            ).decode("ascii")
            self.send_response(101, "Switching Protocols")
            self.send_header("Upgrade", "websocket")
            self.send_header("Connection", "Upgrade")
            self.send_header("Sec-WebSocket-Accept", accept)
            self.end_headers()
            self.wfile.flush()

            ws = WsClient(self.rfile, self.wfile, self.connection)
            state.add_client(ws)
            try:
                ws.send_text(json.dumps(state.snapshot_status()))
                ws.send_text(json.dumps(state.snapshot_scan()))
                ws.read_loop()
            finally:
                state.remove_client(ws)

        def do_GET(self):
            parsed = urlparse(self.path)
            path = parsed.path

            if path == "/ws":
                self._handle_ws()
                return

            if path == "/":
                html_str = web_content(debug_web=state.debug_web)
                q = parse_qs(parsed.query)
                tab = q.get("tab", [""])[0]
                seed = q.get("seed", [""])[0]
                injects = []
                if seed == "1":
                    injects.append(
                        "<script>window.addEventListener('load',()=>{setTimeout(()=>{"
                        "const now=Date.now(),n=180;history=[];hrHistory=[];hrSum=0;hrCount=0;"
                        "for(let i=n;i>=0;i--){const t=now-i*1500,ph=(n-i)/14;"
                        "const p=Math.round(165+32*Math.sin(ph*0.45)+12*Math.sin(ph*1.3));"
                        "const h=Math.round(138+24*(1-Math.exp(-(n-i)/55))+4*Math.sin(ph*0.6));"
                        "history.push({time:t,value:p,target:185});"
                        "hrHistory.push({time:t,value:h});hrSum+=h;hrCount++;}"
                        "lastHistory=now;renderTraining();renderHistory();renderHeroHr(161);"
                        "},650);});</script>"
                    )
                if tab in ("dev", "set"):
                    injects.append(
                        f"<script>window.addEventListener('load',()=>setTimeout(()=>"
                        f"document.getElementById('tab-{tab}')?.click(),400));</script>"
                    )
                if injects:
                    html_str = html_str.replace("</body>", "".join(injects) + "</body>", 1)
                self._send_bytes(html_str.encode("utf-8"), "text/html; charset=utf-8")
                return

            if path == "/iphone":
                self._send_bytes(IPHONE_PREVIEW_HTML.encode("utf-8"), "text/html; charset=utf-8")
                return

            if path == "/api/status":
                self._send_json(state.snapshot_status())
                return

            if path == "/api/config":
                self._send_json(state.snapshot_config())
                return

            if path == "/api/scan/results":
                self._send_json(state.snapshot_scan())
                return

            if path == "/api/firmware":
                self._send_json(state.snapshot_firmware())
                return

            if path == "/api/wifi-scan/results":
                with state.lock:
                    payload = copy.deepcopy(state.wifi_scan)
                self._send_json(payload)
                return

            if path == "/api/result":
                params = parse_qs(parsed.query)
                try:
                    ident = int(params.get("id", ["0"])[0])
                except ValueError:
                    self._send_json({"error": "invalid id"}, status=400)
                    return
                with state.lock:
                    result = state.results.get(ident)
                if result is None:
                    self._send_bytes(b"", "application/json", status=204)
                else:
                    self._send_json(result)
                return

            if path == "/debug/log":
                with state.lock:
                    body = bytes(state.debug_buf)
                    headers = {
                        "X-Debug-End": state.debug_end,
                        "X-Debug-Logging": "on" if state.debug_enabled else "off",
                    }
                self._send_bytes(body, "text/plain; charset=utf-8", extra_headers=headers)
                return

            self._send_json({"error": "not found", "path": path}, status=404)

        def do_POST(self):
            parsed = urlparse(self.path)
            path = parsed.path

            if path == "/api/wifi-scan":
                with state.lock:
                    payload = copy.deepcopy(state.wifi_scan)
                self._send_json({"scanning": True}, status=202)
                threading.Timer(0.4, lambda: state.broadcast(payload)).start()
                return

            if path == "/api/firmware/check":
                with state.lock:
                    state.firmware["online"] = {
                        "state": "ok",
                        "latest": "v1.0.0-dev",
                        "url": "https://github.com/pereiraru/smartfitness-bridge",
                        "published": "2026-12-30T11:00:00Z",
                        "asset": "smartfitness-bridge-esp32s3dev.bin",
                        "assetAvailable": False,
                        "assetSize": 0,
                        "newer": False,
                    }
                    payload = copy.deepcopy(state.firmware)
                self._send_json(payload, status=202)
                return

            if path == "/api/firmware/install":
                with state.lock:
                    payload = copy.deepcopy(state.firmware)
                self._send_json(payload, status=202)
                return

            if path == "/api/firmware/upload":
                length = int(self.headers.get("Content-Length", "0") or "0")
                if length > 0:
                    self.rfile.read(length)
                self._send_json({"error": "dev simulator: upload disabled"}, status=422)
                return

            if path == "/debug/logging":
                body = self._read_json()
                with state.lock:
                    state.debug_enabled = bool(body.get("enabled", True))
                    enabled = state.debug_enabled
                self._send_json({"enabled": enabled})
                return

            if path == "/api/dev/hr":
                body = self._read_json()
                bpm = body.get("bpm")
                with state.lock:
                    if bpm is None:
                        state.hr_override = None
                    else:
                        try:
                            val = max(50.0, min(200.0, float(bpm)))
                        except (TypeError, ValueError):
                            self._send_json({"error": "invalid bpm"}, status=400)
                            return
                        state.hr_override = val
                        state.status["telemetry"]["heartRate"] = int(round(val))
                    snapshot = copy.deepcopy(state.status)
                    debug_msg = state.append_debug(
                        f"[DEV] hr_override -> {'auto' if state.hr_override is None else int(round(state.hr_override))}\n"
                    )
                self._send_json(snapshot)
                state.broadcast(snapshot)
                if debug_msg and state.debug_web:
                    state.broadcast(debug_msg)
                return

            if path == "/api/dev/device-state":
                body = self._read_json()
                device = body.get("device")
                order = ["connected", "connecting", "disconnected"]
                if device not in ("bike", "watch", "hrm", "app"):
                    self._send_json({"error": "invalid device"}, status=400)
                    return
                with state.lock:
                    devs = state.status.setdefault(
                        "devices",
                        {"bike": "connected", "watch": "disconnected", "hrm": "disconnected", "app": "disconnected"},
                    )
                    cur = devs.get(device, "disconnected")
                    nxt = body.get("state")
                    if nxt not in order:
                        nxt = order[(order.index(cur) + 1) % len(order)] if cur in order else "connected"
                    devs[device] = nxt
                    if device == "bike":
                        if nxt == "connected":
                            state.status["input"]["link"] = "connected"
                            state.status["state"] = "control-ready"
                            state.status["canControl"] = True
                        elif nxt == "connecting":
                            state.status["input"]["link"] = "reconnecting"
                            state.status["state"] = "reconnecting"
                            state.status["canControl"] = False
                        else:
                            state.status["input"]["link"] = "disconnected"
                            state.status["state"] = "disconnected"
                            state.status["canControl"] = False
                    snapshot = copy.deepcopy(state.status)
                    debug_msg = state.append_debug(f"[DEV] {device} -> {nxt}\n")
                self._send_json(snapshot)
                state.broadcast(snapshot)
                if debug_msg and state.debug_web:
                    state.broadcast(debug_msg)
                return

            if path.startswith("/api/"):
                endpoint = path[len("/api/"):]
                body = self._read_json()
                self._handle_api_command(endpoint, body)
                return

            self._send_json({"error": "not found", "path": path}, status=404)

        def _handle_api_command(self, endpoint, body):
            debug_msg = None
            status_push = None
            config_push = None
            scan_push = None
            ok = True
            message = "applied"

            with state.lock:
                if endpoint == "control":
                    control = body.get("control", state.status["target"]["control"])
                    value = body.get("value", state.status["target"]["value"])
                    state.status["target"] = {"control": control, "value": value}
                    if control == "incline":
                        state.status["telemetry"]["incline"] = float(value)
                    elif control == "resistance":
                        state.status["telemetry"]["resistance"] = int(round(float(value)))
                    status_push = copy.deepcopy(state.status)
                    debug_msg = state.append_debug(f"[CTRL] {control} -> {value}\n")
                elif endpoint == "config":
                    for key, val in body.items():
                        if key in ("save", "wifiPassword", "apPassword"):
                            if key == "wifiPassword" and val:
                                state.config["wifiPasswordSet"] = True
                            if key == "apPassword" and val:
                                state.config["apPasswordDefault"] = False
                            continue
                        state.config[key] = val
                    state.config["unsaved"] = False if body.get("save") else False
                    state.sync_outputs_locked()
                    config_push = copy.deepcopy(state.config)
                    status_push = copy.deepcopy(state.status)
                    debug_msg = state.append_debug(
                        f"[CFG] outputProtocol={state.config['outputProtocol']} name={state.config['ftmsName']}\n"
                    )
                elif endpoint == "connect":
                    state.status["input"]["link"] = "connected"
                    state.status["state"] = "control-ready"
                    state.status["canControl"] = True
                    status_push = copy.deepcopy(state.status)
                    debug_msg = state.append_debug("[BLE] Reconnected to Domyos-Bike-900\n")
                elif endpoint == "disconnect":
                    state.status["input"]["link"] = "disconnected"
                    state.status["state"] = "disconnected"
                    state.status["canControl"] = False
                    status_push = copy.deepcopy(state.status)
                    debug_msg = state.append_debug("[BLE] Disconnected from Domyos-Bike-900\n")
                elif endpoint in ("scan/start", "scan"):
                    state.scan["scanning"] = True
                    scan_push = copy.deepcopy(state.scan)
                    message = "scan started"
                elif endpoint == "scan/stop":
                    state.scan["scanning"] = False
                    scan_push = copy.deepcopy(state.scan)
                    message = "scan stopped"
                elif endpoint == "pair":
                    state.status["input"]["link"] = "connected"
                    state.status["state"] = "control-ready"
                    state.status["canControl"] = True
                    status_push = copy.deepcopy(state.status)
                    message = "paired (simulated)"
                elif endpoint == "unpair":
                    state.status["input"]["link"] = "disconnected"
                    state.status["state"] = "disconnected"
                    state.status["canControl"] = False
                    status_push = copy.deepcopy(state.status)
                    message = "unpaired (simulated)"
                elif endpoint == "restart":
                    message = "restart simulated"
                    debug_msg = state.append_debug("[SYS] Restart requested (simulated)\n")
                else:
                    message = f"{endpoint} (simulated)"
                    debug_msg = state.append_debug(f"[API] POST /api/{endpoint} {json.dumps(body)}\n")

            ident, result = state.record_result(ok, message)
            self._send_json({"id": ident}, status=202)
            state.broadcast(result)
            if config_push:
                state.broadcast(config_push)
            if scan_push:
                state.broadcast(scan_push)
                if scan_push["scanning"]:
                    def finish_scan():
                        with state.lock:
                            state.scan["scanning"] = False
                            done_scan = copy.deepcopy(state.scan)
                        state.broadcast(done_scan)
                    threading.Timer(1.2, finish_scan).start()
            if status_push:
                state.broadcast(status_push)
            if debug_msg and state.debug_web:
                state.broadcast(debug_msg)

    return DevHandler


IPHONE_PREVIEW_HTML = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Domyos TB900 · iPhone Preview</title>
<style>
:root{color-scheme:dark;--bg:#070d16;--card:#0e1928;--line:#22354a;--fg:#f1f6fc;--muted:#93adc5;--acc:#3982f6;--ok:#22c55e;--warn:#f59e0b;--bad:#ef4444}
*{box-sizing:border-box}
body{margin:0;min-height:100vh;background:radial-gradient(900px 600px at 75% -10%,#15304d66,transparent 70%),var(--bg);color:var(--fg);font:13px/1.4 -apple-system,BlinkMacSystemFont,Inter,system-ui,sans-serif;display:flex;align-items:flex-start;justify-content:center;gap:28px;padding:24px;flex-wrap:wrap}
.stage{display:flex;flex-direction:column;align-items:center;gap:12px}
.bezel{position:relative;background:#111317;border:3px solid #2b313c;border-radius:52px;padding:12px;box-shadow:0 30px 70px #000b,inset 0 0 0 1px #ffffff14;transform-origin:top center;transition:transform .2s ease}
.bezel.se{border-radius:36px;padding:54px 12px 62px}
.bezel.se::after{content:"";position:absolute;bottom:13px;left:50%;transform:translateX(-50%);width:40px;height:40px;border-radius:50%;border:2px solid #2f3744;background:#0a0c0f}
.screen{position:relative;overflow:hidden;border-radius:40px;background:#07111d;display:flex;flex-direction:column}
.bezel.se .screen{border-radius:4px}
.ios-top{position:relative;display:flex;align-items:center;justify-content:space-between;height:38px;padding:0 22px;background:#091521;color:#fff;font-size:12px;font-weight:600;flex:none;letter-spacing:-.2px}
.bezel.se .ios-top{height:22px;padding:0 10px;font-size:11px}
.island{position:absolute;left:50%;top:9px;transform:translateX(-50%);width:96px;height:24px;border-radius:999px;background:#000}
.bezel.se .island{display:none}
.ios-icons{display:flex;align-items:center;gap:5px;font-size:10px;opacity:.92}
.frame-wrap{position:relative;flex:1;min-height:0;background:#07111d}
iframe{display:block;border:0;width:100%;height:100%;background:#07111d}
.safari-bar{display:flex;flex-direction:column;align-items:center;gap:6px;padding:7px 14px 8px;background:rgba(12,18,28,.96);border-top:1px solid #ffffff14;flex:none}
.safari-pill{width:100%;display:flex;align-items:center;justify-content:space-between;padding:7px 14px;border-radius:12px;background:#1a2433;color:#dce7f2;font-size:12px}
.safari-pill span.lock{opacity:.6;font-size:11px}
.safari-pill span.url{font-weight:500}
.home-bar{width:128px;height:4px;border-radius:999px;background:#ffffffaa;flex:none}
.pwa-bottom{display:flex;align-items:center;justify-content:center;height:18px;background:#07111d;flex:none}
.panel{width:300px;max-width:100%;background:var(--card);border:1px solid var(--line);border-radius:16px;padding:18px;display:flex;flex-direction:column;gap:14px;box-shadow:0 18px 40px #0004}
.panel h1{margin:0;font-size:16px;letter-spacing:-.2px}
.sub{color:var(--muted);font-size:12px;margin:2px 0 0}
.group{display:flex;flex-direction:column;gap:7px;padding-top:12px;border-top:1px solid var(--line)}
.glabel{font-size:11px;font-weight:600;color:var(--muted);text-transform:uppercase;letter-spacing:.6px}
.btn-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:6px}
.btn-grid.zones{grid-template-columns:repeat(3,minmax(0,1fr))}
button,a.btn{appearance:none;border:1px solid #2e465f;background:#132336;color:var(--fg);border-radius:9px;padding:8px 10px;font:inherit;font-size:12px;font-weight:600;cursor:pointer;text-align:center;text-decoration:none;transition:border-color .15s,background .15s}
button:hover,a.btn:hover{background:#1b3149}
button.active{background:#214b85;border-color:#69a6ff;color:#fff}
button.zone{padding:7px 4px}
button.zone[data-z="Z1"].active{border-color:#94a3b8;background:#334155}
button.zone[data-z="Z2"].active{border-color:#3b82f6;background:#1d4ed8}
button.zone[data-z="Z3"].active{border-color:#22c55e;background:#15803d}
button.zone[data-z="Z4"].active{border-color:#f97316;background:#c2410c}
button.zone[data-z="Z5"].active{border-color:#ef4444;background:#b91c1c}
.fit-box{border-radius:10px;padding:10px 12px;font-size:12px;font-weight:600;border:1px solid var(--line);background:#091421;display:flex;flex-direction:column;gap:3px}
.fit-box.ok{border-color:#1f6f44;background:#0b2418;color:#86efac}
.fit-box.warn{border-color:#8a561a;background:#261a0b;color:#fcd34d}
.fit-meta{font-size:11px;font-weight:400;color:var(--muted);font-variant-numeric:tabular-nums}
.row{display:flex;gap:6px}
.row>*{flex:1}
.scale-meta{font-size:11px;color:var(--muted);text-align:center}
</style>
</head>
<body>
<div class="stage">
  <div id="bezel" class="bezel">
    <div id="screen" class="screen">
      <div class="ios-top">
        <span>9:41</span>
        <div class="island" aria-hidden="true"></div>
        <div class="ios-icons" aria-hidden="true"><span>5G</span><span>Wi‑Fi</span><span>100%</span></div>
      </div>
      <div class="frame-wrap">
        <iframe id="phone-frame" src="/" title="SmartFitness Bridge Dashboard (iPhone)"></iframe>
      </div>
      <div id="safari-bar" class="safari-bar">
        <div class="safari-pill"><span class="lock">AA</span><span class="url">smartfitness.local</span><span class="lock">↻</span></div>
        <div class="home-bar" aria-hidden="true"></div>
      </div>
      <div id="pwa-bottom" class="pwa-bottom" hidden>
        <div class="home-bar" aria-hidden="true"></div>
      </div>
    </div>
  </div>
  <div id="scale-meta" class="scale-meta"></div>
</div>

<aside class="panel">
  <div>
    <h1>iPhone Preview · TB900</h1>
    <p class="sub">Loads the live <code>index.html</code> over WebSocket.</p>
  </div>

  <div id="fit-box" class="fit-box">
    <span id="fit-status">Measuring screen…</span>
    <span id="fit-meta" class="fit-meta">–</span>
  </div>

  <div class="group">
    <span class="glabel">Model</span>
    <div class="btn-grid" id="models"></div>
  </div>

  <div class="group">
    <span class="glabel">Mode</span>
    <div class="row">
      <button type="button" id="mode-safari" class="active">Safari</button>
      <button type="button" id="mode-pwa">PWA / Home Screen</button>
    </div>
  </div>

  <div class="group">
    <span class="glabel">Scale</span>
    <div class="row">
      <button type="button" data-scale="fit" class="active">Auto-fit</button>
      <button type="button" data-scale="0.85">85%</button>
      <button type="button" data-scale="1">100%</button>
    </div>
  </div>

  <div class="group">
    <span class="glabel">Quick Simulator · HR Zones</span>
    <div class="btn-grid zones" id="zones">
      <button type="button" class="zone active" data-bpm="" data-z="auto">Auto</button>
      <button type="button" class="zone" data-bpm="130" data-z="Z1">Z1 · 130</button>
      <button type="button" class="zone" data-bpm="143" data-z="Z2">Z2 · 143</button>
      <button type="button" class="zone" data-bpm="156" data-z="Z3">Z3 · 156</button>
      <button type="button" class="zone" data-bpm="170" data-z="Z4">Z4 · 170</button>
      <button type="button" class="zone" data-bpm="183" data-z="Z5">Z5 · 183</button>
    </div>
  </div>

  <div class="group">
    <span class="glabel">Quick Simulator · Connections</span>
    <div class="btn-grid" id="devices">
      <button type="button" data-dev="bike">Cycle Bike 900</button>
      <button type="button" data-dev="watch">Cycle Fenix</button>
      <button type="button" data-dev="hrm">Cycle HRM 600</button>
      <button type="button" data-dev="app">Cycle MyWhoosh</button>
    </div>
  </div>

  <div class="group">
    <div class="row">
      <button type="button" id="btn-reload">Reload</button>
      <a class="btn" href="/" target="_blank" rel="noopener">Open /</a>
    </div>
  </div>
</aside>

<script>
"use strict";
const MODELS = {
  "15": { label: "iPhone 15 / 16", w: 390, safariH: 664, pwaH: 785, se: false },
  "16p": { label: "iPhone 16 Pro", w: 402, safariH: 680, pwaH: 815, se: false },
  "16pm": { label: "iPhone 16 Pro Max", w: 440, safariH: 760, pwaH: 897, se: false },
  "se": { label: "iPhone SE", w: 375, safariH: 553, pwaH: 647, se: true }
};
let modelKey = "15";
let mode = "safari";
let scalePref = "fit";

const bezel = document.getElementById("bezel");
const screenEl = document.getElementById("screen");
const frame = document.getElementById("phone-frame");
const safariBar = document.getElementById("safari-bar");
const pwaBottom = document.getElementById("pwa-bottom");
const scaleMeta = document.getElementById("scale-meta");
const fitBox = document.getElementById("fit-box");
const fitStatus = document.getElementById("fit-status");
const fitMeta = document.getElementById("fit-meta");

const modelsHost = document.getElementById("models");
for (const [k, m] of Object.entries(MODELS)) {
  const b = document.createElement("button");
  b.type = "button";
  b.textContent = m.label;
  b.dataset.model = k;
  b.onclick = () => { modelKey = k; applyLayout(); };
  modelsHost.append(b);
}

function applyLayout() {
  const m = MODELS[modelKey];
  const frameH = mode === "safari" ? m.safariH : m.pwaH;
  const topH = m.se ? 22 : 38;
  const botH = mode === "safari" ? 56 : 18;
  bezel.classList.toggle("se", m.se);
  safariBar.hidden = mode !== "safari";
  pwaBottom.hidden = mode === "safari";
  screenEl.style.width = m.w + "px";
  screenEl.style.height = (frameH + topH + botH) + "px";

  document.querySelectorAll("[data-model]").forEach(b => b.classList.toggle("active", b.dataset.model === modelKey));
  document.getElementById("mode-safari").classList.toggle("active", mode === "safari");
  document.getElementById("mode-pwa").classList.toggle("active", mode === "pwa");
  document.querySelectorAll("[data-scale]").forEach(b => b.classList.toggle("active", b.dataset.scale === scalePref));

  const bezelPadV = m.se ? 116 : 24;
  const totalH = frameH + topH + botH + bezelPadV + 6;
  const availH = Math.max(360, window.innerHeight - 68);
  const s = scalePref === "fit" ? Math.min(1, availH / totalH) : Number(scalePref);
  bezel.style.transform = `scale(${s.toFixed(3)})`;
  bezel.style.marginBottom = `${Math.round(totalH * (s - 1))}px`;
  scaleMeta.textContent = `${m.label} · ${mode === "safari" ? "Safari" : "PWA"} · viewport ${m.w}×${frameH} px · scale ${Math.round(s * 100)}%`;
  measureFit();
}

function measureFit() {
  try {
    const doc = frame.contentDocument;
    if (!doc || !doc.documentElement) return;
    const root = doc.documentElement;
    const body = doc.body;
    const vOver = Math.max(root.scrollHeight, body ? body.scrollHeight : 0) - root.clientHeight;
    const hOver = Math.max(root.scrollWidth, body ? body.scrollWidth : 0) - root.clientWidth;
    const fitsV = vOver <= 1;
    const fitsH = hOver <= 1;
    fitBox.className = "fit-box " + (fitsV && fitsH ? "ok" : "warn");
    if (fitsV && fitsH) {
      fitStatus.textContent = "✓ Fits on one page (0 px scroll)";
    } else if (!fitsV && fitsH) {
      fitStatus.textContent = `⚠ Vertical scroll: +${Math.ceil(vOver)} px`;
    } else if (fitsV && !fitsH) {
      fitStatus.textContent = `⚠ Horizontal overflow: +${Math.ceil(hOver)} px`;
    } else {
      fitStatus.textContent = `⚠ Scroll +${Math.ceil(vOver)} px · horiz +${Math.ceil(hOver)} px`;
    }
    fitMeta.textContent = `scrollHeight ${Math.round(Math.max(root.scrollHeight, body ? body.scrollHeight : 0))} px / viewport ${Math.round(root.clientHeight)} px · width ${Math.round(root.scrollWidth)}/${Math.round(root.clientWidth)} px`;
  } catch (e) {
    fitBox.className = "fit-box";
    fitStatus.textContent = "Waiting for page load…";
  }
}

document.getElementById("mode-safari").onclick = () => { mode = "safari"; applyLayout(); };
document.getElementById("mode-pwa").onclick = () => { mode = "pwa"; applyLayout(); };
document.querySelectorAll("[data-scale]").forEach(b => {
  b.onclick = () => { scalePref = b.dataset.scale; applyLayout(); };
});
document.getElementById("btn-reload").onclick = () => frame.contentWindow.location.reload();
frame.addEventListener("load", () => setTimeout(measureFit, 150));
window.addEventListener("resize", applyLayout);
setInterval(measureFit, 500);

document.querySelectorAll("#zones button").forEach(b => {
  b.onclick = async () => {
    const raw = b.dataset.bpm;
    const bpm = raw === "" ? null : Number(raw);
    document.querySelectorAll("#zones button").forEach(x => x.classList.toggle("active", x === b));
    await fetch("/api/dev/hr", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ bpm }) });
  };
});

document.querySelectorAll("#devices button").forEach(b => {
  b.onclick = async () => {
    await fetch("/api/dev/device-state", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ device: b.dataset.dev }) });
  };
});

applyLayout();
</script>
</body>
</html>
"""


def main():
    parser = argparse.ArgumentParser(description="Local dev server for SmartFitness Bridge web UI.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--no-debug-web", action="store_true")
    args = parser.parse_args()

    debug_web = not args.no_debug_web
    state = BridgeState(debug_web=debug_web)
    ThreadingHTTPServer.allow_reuse_address = True
    ThreadingHTTPServer.daemon_threads = True
    server = ThreadingHTTPServer((args.host, args.port), make_handler(state))

    stop_event = threading.Event()

    def ticker():
        while not stop_event.wait(1.0):
            state.telemetry_step()

    thread = threading.Thread(target=ticker, daemon=True)
    thread.start()

    print(
        f"SmartFitness Web UI dev server listening on http://{args.host}:{args.port} (debug_web={debug_web})",
        flush=True,
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop_event.set()
        server.server_close()


if __name__ == "__main__":
    main()
