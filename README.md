# SmartFitness Bridge — Domyos Training Bike 900 Fork (`domyos-tb900`)

> [!IMPORTANT]
> **Upstream Attribution:** This repository is a fork of
> [`hubwerk/smartfitness-bridge`](https://github.com/hubwerk/smartfitness-bridge)
> (licensed under **GPL-3.0-or-later**, branched from upstream commit `2755dfe`).
> Full credit goes to the upstream authors for the ESP32-S3 bridge architecture,
> BLE protocol decoders, ANT+ USB/UART stack, and Web/HMI firmware base.
> Vendor protocol ports also build on
> [`cagnulein/qdomyos-zwift`](https://github.com/cagnulein/qdomyos-zwift) (GPL-3.0).

An autonomous, wireless ESP32-S3 bridge designed to sit behind a **Domyos
Training Bike 900** (`8806819`, FW `2.5.0`, 32 resistance levels). It connects
to the bike over Bluetooth LE FTMS and simultaneously broadcasts live telemetry
and trainer control to:

- **Garmin watches & bike computers (`ANT+ FE-C`)** — direct resistance, ERG
  mode, and simulated grade verified on the bike motor (**Fenix 9 Pro**,
  **Venu 4 41mm** + iPhone Live Activity).
- **Indoor cycling apps (`BLE FTMS + CPS + CSC`)** — verified with **MyWhoosh**
  on iPad and compatible with **Zwift** and **Rouvy**.
- **Web Dashboard & iOS PWA (`HTTPS`)** — real-time power, cadence, speed,
  active cycling calories, HR-zone charts, and customizable **`Profile 1 | Profile 2`**
  rider presets.

---

## What Changed in This Fork (`domyos-tb900` vs Upstream `2755dfe`)

1. **Hardware-Verified Domyos TB900 32-Level Control & Emulated ERG / Grade:**
   - Auto-detects `Domyos-Bike-*` / `Domyos-EB*` BLE advertisements (excluding
     `DomyosBridge*`) and scales `0x2AD6` Supported Resistance Range as `1..32`
     (step `1`).
   - Sends **2-byte `0x04 <UINT8>`** resistance writes on Control Point `0x2AD9`
     (the TB900 rejects standard 3-byte `SINT16×10` writes with `0x03 INVALID_PARAMETER`).
   - **Software-emulated ERG (Target Power):** 32-level power curve fitted from
     real bike sweeps (`RMSE 1.04 W`, `46.3 W`–`715.1 W` at 80 rpm, cadence
     exponent `1.39`) with `9 W` deadband, `2000 ms` debounce, `1500 ms` write
     pacing, `±2` level slew-limit, and an anti-death-spiral guard (`< 50 rpm`
     blocks resistance increases).
   - **Software-emulated Grade (Sim / Incline):** maps grade via
     `level = round(8.0 + gradePercent * 1.5)` clamped to `1..32`.
   - **Automatic `0x05 CONTROL_NOT_PERMITTED` recovery:** backs off `1500 ms`,
     re-runs `0x00 Request Control` → `0x07 Start/Resume` (up to 3 retries), and
     resends the last requested level.
2. **Simultaneous Dual Output (`OutputProtocol::Both` / `"both"`):**
   - Runs **BLE `FTMS + CPS + CSC`** and **ANT+ FE-C** at the same time (upstream
     supports only one active output protocol at a time).
   - Suppresses ANT+ FE-C Page 18 metabolic energy fields for `IndoorBike` so
     Garmin head units do not double-count calories.
3. **Hands-Free Idle Auto-Sleep:**
   - Releases the BLE connection after **3 minutes (`180 s`)** at `0 km/h · 0 rpm · 0 W`
     so the Domyos console enters standby (~2 min later), waits a **2m30s (`150 s`)**
     cooldown, and reconnects automatically when you start pedaling again.
4. **Accurate Active Cycling Calories:**
   - Integrates mechanical work from power (`1 kJ ≈ 1 kcal`), overrides
     `TotalEnergy`, and suppresses inflated console `EnergyPerHour`,
     `EnergyPerMinute`, and `MetabolicEquivalent` fields.
5. **Apple iOS 13+ HTTPS Compatibility & PWA:**
   - Built-in self-signed cert validity shortened from `9999` to `< 825` days
     (Apple HT210176).
   - Adds `POST /api/tls-cert` (stored in NVS `sftls`), `GET /ca.crt` served on
     plain HTTP port 80 *before* the HTTPS redirect, PWA endpoints
     (`/manifest.webmanifest`, `/icon-180.png`), Screen Wake Lock, and WebSocket
     auto-reconnect.
6. **Redesigned Web Dashboard (`Workout`, `Connections`, `System`):**
   - Live device badges, expanding 5-minute dual SVG charts (Power + HR zones),
     and a top-bar **`Profile 1 | Profile 2`** rider switcher.
7. **Hardware CAD, STLs & Tooling:**
   - Parametric Build123d enclosure source, ISO-10303 STEP assembly, and
     support-free 3D-printable STLs in [`hardware/enclosure/`](hardware/enclosure/README.md).
   - BLE probe/calibration scripts (`scripts/probe_domyos_ble.py`,
     `scripts/calibrate_domyos_ble.py`), iOS TLS helper (`scripts/setup_ios_tls.sh`),
     and standalone mock UI dev server (`scripts/web_dev_server.py`).

---

## System Architecture & Flows

### 1. System & Dual-Output Architecture

```mermaid
flowchart LR
    HRM["Garmin HRM 600<br/>(Open BLE HR)"] -->|"BLE HR"| BIKE["Domyos TB900 Console<br/>(Model 8806819, FW 2.5.0)"]
    BIKE <-->|"BLE Central (FTMS)<br/>0x2AD2 Telemetry / 0x2AD9 2-byte 0x04"| ESP["ESP32-S3 Bridge<br/>(Freenove FNK0099 N16R8)"]

    subgraph OUT["Simultaneous Outputs (OutputProtocol::Both)"]
        direction TB
        BLE_OUT["BLE Peripheral<br/>FTMS + CPS + CSC (HR OFF)"]
        ANT_OUT["USB-OTG → Coospo RC401<br/>ANT+ FE-C (Page 18 Suppressed)"]
        WEB_OUT["Wi-Fi HTTPS / WSS + HTTP :80 /ca.crt<br/>Web Dashboard & iOS PWA"]
        HMI_OUT["Optional HMI Variant<br/>CrowPanel 1.28 in LVGL (No Wi-Fi/ANT+)"]
    end

    ESP --> BLE_OUT
    ESP --> ANT_OUT
    ESP --> WEB_OUT
    ESP -.->|"Alternative build"| HMI_OUT

    BLE_OUT <-->|"Telemetry & ERG/Grade"| APP["MyWhoosh / Zwift / Rouvy<br/>(iPad / Apple TV / Mac)"]
    ANT_OUT <-->|"Telemetry & ERG/Grade"| GARMIN["Garmin Fenix 9 Pro / Venu 4<br/>(Smart Trainer ANT+ FE-C)"]
    WEB_OUT <-->|"4 Hz /ws + REST /api/*"| PWA["Desktop Browser / iPhone Safari PWA<br/>(Workout / Connections / System)"]
```

*Detailed hardware wiring & RF placement diagram:
[`docs/diagrams/bridge-architecture.svg`](docs/diagrams/bridge-architecture.svg).*

### 2. Control, Emulated ERG & Auto-Sleep Flow

```mermaid
flowchart TD
    CMD["Incoming Target<br/>(Garmin ANT+ FE-C or App BLE FTMS)"] --> TYPE{"Control Mode"}
    TYPE -->|"Direct Resistance"| RES["Clamp Level 1..32"]
    TYPE -->|"Target Power (ERG)"| ERG["32-Level Calibrated Solver<br/>(RMSE 1.04 W, 9 W deadband,<br/>2 s debounce, ±2 slew-limit)"]
    TYPE -->|"Sim Grade (%)"| GRADE["Emulated Grade<br/>level = round(8.0 + grade * 1.5)"]

    ERG --> SPIRAL{"Cadence < 50 rpm<br/>and level increasing?"}
    SPIRAL -->|"Yes (Anti-Death-Spiral)"| HOLD["Hold Current Level"]
    SPIRAL -->|"No"| PACE["1500 ms Write Pacing"]
    RES --> PACE
    GRADE --> PACE

    PACE --> WRITE["Write 2-byte 0x04 UINT8<br/>to FTMS 0x2AD9"]
    WRITE --> RESP{"Console Response"}
    RESP -->|"0x01 SUCCESS"| DONE["Motor Resistance Updated"]
    RESP -->|"0x05 CONTROL_NOT_PERMITTED"| REC["Backoff 1500 ms →<br/>0x00 Request Control → 0x07 Start<br/>(up to 3 retries)"] --> WRITE

    subgraph SLEEP["Hands-Free Idle Auto-Sleep"]
        direction LR
        IDLE["0 km/h, 0 rpm, 0 W<br/>for 180 s (3 min)"] --> DISC["Release BLE Link"]
        DISC --> COOL["Console Standby (~2 min)<br/>Bridge Cooldown 150 s"]
        COOL --> PROBE["Resume Auto-Probe →<br/>Reconnect When Pedaling"]
    end
```

### 3. Quick-Start Installation & Pairing Flow

```mermaid
flowchart LR
    S1["1. Flash ESP32-S3<br/>via UART USB-C"] --> S2["2. Plug OTG + ANT+ Stick<br/>into USB/OTG Port"]
    S2 --> S3["3. Join SoftAP<br/>SmartFitness-XXXX<br/>Configure Wi-Fi in System"]
    S3 --> S4["4. Wake Bike & Pair<br/>Connections → Scan →<br/>Domyos-Bike-*"]
    S4 --> S5["5. Set Output: Both<br/>BLE: FTMS+CPS+CSC<br/>(Keep HR 0x180D OFF)"]
    S5 --> S6["6. Pair Devices<br/>Garmin ANT+ FE-C<br/>HRM 600 → Bike Console<br/>MyWhoosh/Zwift BLE"]
    S6 --> S7["7. Optional iOS PWA<br/>setup_ios_tls.sh +<br/>Trust /ca.crt"]
```

---

## Options Overview

### Hardware & Firmware Variants

| Variant / Component | Model / Target | Status | Key Notes |
|---|---|---|---|
| **Web + ANT+ Variant** (`esp32s3dev`, default) | **Freenove `FNK0099 N16R8`** (16 MB Flash, 8 MB PSRAM, **red PCB**) | **Verified** | Native 5 V OTG without soldering; always flash & power via **`UART`** (CH343) |
| **Web + ANT+ Variant** (alternative board) | Diymore ESP32-S3 DevKitC-1 `N16R8` | Compatible (upstream) | Requires soldering rear OTG jumper for 5 V VBUS |
| **Incompatible Board** | Freenove `FNK0099 N8R8` (**8 MB Flash**, black PCB) | **Incompatible** | Does not fit `partitions_16MB.csv` |
| **HMI Variant** (`crowpanel128`) | ELECROW CrowPanel 1.28" ESP32-S3 Rotary Display | Upstream HMI | Local 240×240 LVGL touch/knob UI + 5-LED ring; **no Wi-Fi, Web UI, OTA, or USB ANT+** |
| **ANT+ USB Stick** | **Coospo RC401** (`0fcf:1008`, 8 ch) | **Verified** | Alternative: Garmin USB ANT Stick (`010-01058-00`) |
| **USB-C OTG Cable** | **LogiLink `CU0100`** (90° flexible, 0.2 m) | **Verified** | Alternatives: LogiLink `AU0055` (rigid 90°), `CU0106` |
| **Bike** | **Domyos Training Bike 900** (`8806819`, FW `2.5.0`) | **Verified** | 32 levels; upstream also includes unverified decoders in [`docs/supported-devices.md`](docs/supported-devices.md) |

### Output Protocol & Service Options

Configure these in the Web UI under **Connections** (persisted in NVS config schema v6):

| Setting | Options | Recommended TB900 Setting | Notes |
|---|---|---|---|
| **Output format** (`outputProtocol`) | `off` · `ble-ftms` · `ant-fec` · **`both`** | **`both`** (`Bluetooth FTMS + ANT+ FE-C`) | Runs BLE and ANT+ concurrently (requires detected ANT+ radio for ANT+) |
| **BLE services** (`ftmsOutputServices`) | Bitmask: `1` FTMS (`0x1826`), `2` CPS (`0x1818`), `4` HR (`0x180D`), `8` CSC (`0x1816`), `16` RSC (`0x1814`) | **`11` (`FTMS + CPS + CSC`)** | **`HR (0x180D)` MUST stay OFF!** See caution below |
| **ANT+ channels** (`antOutputServices`) | `0` Auto (FE-C only) · `1` FE-C · `2` Power · `4` HR · `8` Speed/Cadence · `16` SDM | **`0` (`Auto` — FE-C only)** | Prevents HR duplication on Garmin watches |
| **FTMS output profile** (`ftmsOutputProfile`) | `auto` · `bike` · `treadmill` · `cross-trainer` · `rower` · `step-climber` · `stair-climber` | **`auto`** | Automatically selects `bike` for Domyos TB900 |

> [!CAUTION]
> **Never enable BLE `HR (0x180D)` on the bridge with a Domyos TB900.**
> The Domyos console continuously scans for nearby BLE heart-rate straps and
> auto-connects back to the bridge as a client, triggering the anti-loop guard
> (`refusing to connect to the bridge itself or its FTMS client`). Instead, pair
> your heart-rate strap (e.g. **Garmin HRM 600** in *Open Connection* mode)
> directly to the **Domyos console** — BPM flows automatically through `0x2AD2`
> to the bridge and web dashboard.

### PlatformIO Build Environments & Optional Flags

| Environment / Target | Command | Description & Optional Flags |
|---|---|---|
| `esp32s3dev` *(default)* | `pio run -e esp32s3dev -t upload` | Web + HTTPS + BLE + USB ANT+ variant (`-DSF_VARIANT_WEB`). Optional flags in `platformio.ini`: `-DDEBUG_WEB` (diagnostics panel + 512 KB log), `-DDEBUG_WEB_IDF_LEVEL=1..5`, or UART ANT+ pins (`-DSF_ANT_UART_TX/RX/BAUD/RTS/RESET`, hardware unverified). |
| `crowpanel128` | `pio run -e crowpanel128 -t upload` | Local LVGL rotary HMI variant (`-DSF_VARIANT_HMI`, `upload_speed = 115200`). Set `-DSF_HMI_LED_RING=0` to disable the 5-LED ring. |
| Host unit tests | `make host-tests` | Runs C++17 protocol, BLE, ANT+, HMI, and web tests on macOS/Linux. On macOS Apple Clang, pass `CXXFLAGS="-std=c++17 -Wall -Wextra -Werror -Wno-unused-private-field -pthread"`. |

### Enclosure Options

<p align="center">
  <img src="hardware/enclosure/enclosure-preview.png" alt="3D-printable enclosure CAD preview" width="420">
</p>

| Option | Dimensions | Status | Details |
|---|---|---|---|
| **Custom 3D-Printable Enclosure** (`hardware/enclosure/`) | `112.8 × 79.2 × 30.8 mm` | **CAD & FDM DFM verified** | Support-free PETG/PLA STLs (`domyos_tb900_base.stl`, `domyos_tb900_lid.stl`), STEP assembly, and parametric Build123d source. Fits `FNK0099` + `CU0100` + `RC401` + velcro strap loops. |
| **Miratic IP65 ABS Box** | `120 × 80 × 50 mm` | **Hardware-verified** | Off-the-shelf box with generous space for the OTG cable; requires manual cutouts for `UART` USB-C, RC401 antenna tip (5–8 mm exposed), and vents. |
| **Gainta G407 IP54 ABS Box** | `120 × 60 × 30 mm` | Compatible | Compact off-the-shelf alternative; same manual cutouts. |

See [`hardware/enclosure/README.md`](hardware/enclosure/README.md) and the
dimensioned schematic
[`docs/diagrams/enclosure-layout.svg`](docs/diagrams/enclosure-layout.svg) for
print settings, BOM, and cutout measurements.

### Web UI & iOS HTTPS PWA Options

| Feature | Behavior & Configuration |
|---|---|
| **HTTPS / HTTP** | HTTPS on port `443` is enabled by default (`httpsEnabled = true`). Plain HTTP on port `80` serves `GET /ca.crt` directly and redirects all other paths to HTTPS. Can be toggled to plain HTTP in **System** (requires restart). |
| **Custom Local CA (iOS 13+)** | Built-in self-signed cert is valid `< 825` days (until `2027-03-01`). For trusted Safari HTTPS + Home Screen PWA without warnings, generate and upload a private local CA via [`scripts/setup_ios_tls.sh`](scripts/setup_ios_tls.sh) (`POST /api/tls-cert`, stored in NVS `sftls`). |
| **Rider Profiles (`Profile 1 \| Profile 2`)** | Top-bar switch persists in browser `localStorage` (`tb900_rider`) and swaps 5 HR zones + watch badge icon. Customize zone thresholds in `RIDER_PROFILES` inside `src/variants/web/assets/index.html` and rebuild. |
| **Local UI Dev Server** | Preview and edit the dashboard without hardware: `python3 scripts/web_dev_server.py --port 8765`. |

---

## Step-by-Step Installation Guide

### Prerequisites

- **Git**, **Python 3.8+**, and **[PlatformIO Core](https://platformio.org/install/cli)** (`pio`)
- **USB-C data cable** (plugged into the **`UART`** port on Freenove `FNK0099`, not `USB`)
- **CH343 / CP210x USB-UART driver** (if your OS does not enumerate `/dev/cu.wchusbserial*` or `COMx` automatically)
- **OpenSSL** & **curl** (only needed for the optional iOS HTTPS certificate script)

### Step 1: Clone the `domyos-tb900` Branch

```sh
git clone -b domyos-tb900 https://github.com/pereiraru/smartfitness-bridge.git
cd smartfitness-bridge
```

### Step 2: Build & Flash the Firmware

Plug your ESP32-S3 board into your computer using the **`UART`** USB-C port:

```sh
# Web + ANT+ variant (default)
pio run -e esp32s3dev -t upload

# Optional: specify serial port explicitly on macOS
pio run -e esp32s3dev -t upload --upload-port /dev/cu.wchusbserial*
```

*(For the CrowPanel 1.28" HMI variant instead, run `pio run -e crowpanel128 -t upload`.)*

### Step 3: Connect Power & Optional ANT+ Hardware

- **Power (`UART` port):** Connect a `5 V ≥ 2 A` USB-C power supply to the **`UART`** port.
- **ANT+ USB Stick (`USB/OTG` port, optional):** Connect the **Coospo RC401** (or Garmin ANT+ stick) to the native **`USB`** port via a 90° OTG cable (e.g., LogiLink `CU0100`). Leave **5–8 mm of the stick's plastic antenna tip** exposed outside the enclosure to avoid RF shielding from the bike frame.
- **ANT+ UART (advanced, hardware unverified):** Define `-DSF_ANT_UART_TX` and `-DSF_ANT_UART_RX` (plus optional `BAUD`/`RTS`/`RESET`) in `platformio.ini` for an external 3.3 V ANT serial processor.

### Step 4: First-Boot Wi-Fi AP Setup

1. On your phone or computer, connect to the bridge's Wi-Fi access point:
   - **SSID:** `SmartFitness-XXXX`
   - **Password:** `smartfitness`
2. Open `https://192.168.4.1/` and accept the initial self-signed certificate.
3. Open the **System** tab, enter your home Wi-Fi SSID and password, save, and restart the bridge.
4. *(Recommended)* Assign a static DHCP lease on your router so the bridge always gets the same `<bridge-ip>` (or use `https://smartfitness.local/`).

### Step 5: Pair the Domyos TB900 & Configure Outputs

1. Open `https://<bridge-ip>/` in your browser.
2. Pedal the Domyos TB900 briefly to wake the console.
3. Go to **Connections → Add device → Scan → Pair** and select `Domyos-Bike-*` (adapter `ftms`).
4. Apply the verified settings under **Connections**:
   - **Output format:** `Bluetooth FTMS + ANT+ FE-C` (`both`) — or `Bluetooth FTMS` if you are not using an ANT+ stick
   - **BLE services:** `FTMS + CPS + CSC` (**keep `HR (0x180D)` OFF**)
   - **ANT+ channels:** `Auto` (FE-C only)
5. Save and restart the bridge if prompted.

### Step 6: Optional iOS HTTPS Certificate & PWA Setup (One-Time)

iOS 13+ rejects self-signed certificates longer than 825 days and requires a trusted local CA for seamless Safari HTTPS and Home Screen PWA mode. Run the helper script on your Mac/Linux machine (private keys are stored outside Git in `~/.config/domyos-tb900-tls/`):

```sh
./scripts/setup_ios_tls.sh --ip <bridge-ip> --host smartfitness.local
```

Then on your **iPhone / iPad**:
1. Open `http://<bridge-ip>/ca.crt` in Safari → tap **Allow** → **Settings → Profile Downloaded → Install**.
2. Go to **Settings → General → About → Certificate Trust Settings** and enable full trust for **Domyos TB900 Bridge Local CA**.
3. Open `https://<bridge-ip>/` (or `https://smartfitness.local/`) → **Share → Add to Home Screen**.

### Step 7: Connect Your Fitness Apps & Watches

- **Garmin Watch (Fenix 9 Pro, Venu 4, etc.):**
  `Sensors & Accessories → Add New → Smart Trainer (ANT+)` — pairs as ANT+ FE-C for speed, cadence, power, resistance, ERG, and grade.
- **Heart-Rate Strap (Garmin HRM 600):**
  Pair directly to the **Domyos console** (*Open Connection* mode). BPM is forwarded via `0x2AD2` to the bridge and web dashboard without duplicating HR channels on Garmin.
- **MyWhoosh / Zwift / Rouvy (iPad / Apple TV / Mac):**
  Select the bridge for **Power**, **Cadence**, and **Controllable** (BLE `FTMS + CPS + CSC`). Pair your heart-rate strap directly to the app or watch if needed.

---

## Pros & Cons vs Upstream (`hubwerk/smartfitness-bridge`)

| Dimension | This Fork (`domyos-tb900`) | Upstream (`hubwerk/smartfitness-bridge`) |
|---|---|---|
| **Domyos TB900 support** | **Hardware-verified:** 2-byte `0x04` control, calibrated 32-level ERG (`RMSE 1.04 W`) & grade, `0x05` recovery | Standard FTMS only (3-byte `0x04` rejected by TB900; no calibrated ERG/grade emulation) |
| **Dual BLE + ANT+ output** | **Simultaneous `Both` mode** (Garmin ANT+ FE-C + MyWhoosh/Zwift BLE at once) | Single output active at a time (`BLE` *or* `ANT+` *or* `Off`) |
| **Idle auto-sleep** | **Built-in** (disconnects BLE after 3 min idle so bike console sleeps) | Keeps BLE link open while powered (console stays awake) |
| **Cycling calories** | Real mechanical active kcal (`1 kJ ≈ 1 kcal`) + ANT+ FE-C Page 18 suppressed | Forwards raw console energy fields |
| **iOS 13+ HTTPS & PWA** | `< 825`-day cert, `POST /api/tls-cert`, HTTP `/ca.crt`, PWA manifest/icon, Wake Lock | Built-in cert valid until `9999` (blocked by iOS 13+ Safari) |
| **Web UI focus** | Customized for Domyos TB900 (rider `Profile 1 \| Profile 2`, HR-zone charts, device badges) | General-purpose multi-device UI for bikes, treadmills, rowers, and ellipticals |
| **RAM / BLE headroom** | Tighter NimBLE (`MAX_CONNECTIONS=3`) & heap budget when running `Both` mode + HTTPS | Lighter resource usage in single-output mode |
| **Maintenance & updates** | Diverged from upstream `2755dfe`; upstream updates require manual merge | Active upstream development and multi-device fixes |

**When to choose this fork:** You own a **Domyos Training Bike 900**, want **simultaneous ANT+ FE-C + BLE** output, need **hands-free console auto-sleep**, or want **iOS 13+ Safari HTTPS PWA** support and 3D-printable enclosure files out of the box.

**When to choose upstream:** You are bridging a **treadmill, rower, elliptical, or non-Domyos FTMS trainer** that already supports native ERG/Sim, you only need one output protocol at a time, or you want a general-purpose UI without TB900-specific auto-sleep or custom branding.

---

## Critical Gotchas & Troubleshooting

| Symptom | Confirmed Cause | Fix |
|---|---|---|
| Computer does not detect Freenove `FNK0099` | USB-C cable plugged into `USB` instead of `UART` | Move cable to the **`UART`** (CH343) port |
| MyWhoosh does not list Power Source | Only `FTMS` enabled; MyWhoosh expects `CPS` | Enable `FTMS + CPS + CSC` (`ftmsOutputServices = 11`, **`HR` OFF**) |
| Log shows `refusing to connect to the bridge itself` | `BLE HR (0x180D)` enabled → console looped back | Turn **`HR` OFF** under **Connections → BLE services** and restart |
| iOS Safari blocks HTTPS with no bypass button | Cert > 825 days or CA not trusted | Run [`scripts/setup_ios_tls.sh`](scripts/setup_ios_tls.sh), install `/ca.crt`, and enable full trust in *Certificate Trust Settings* |
| Wi-Fi OTA times out at 120–300 s | ~6 KB/s throughput behind the bike (~5m40s for 2 MB) | Use `curl -H "Expect:" --max-time 600` or flash via USB-C `UART` (~25 s) |
| Bike console never sleeps after a ride | Active BLE connection prevents standby | Stop pedaling for **3 min**; the bridge releases BLE and the console sleeps ~2 min later |
| Weak or missing ANT+ signal on Garmin | Metal bike frame RF shadow | Leave **5–8 mm** of the Coospo RC401 plastic tip protruding outside the enclosure |

---

## Documentation

- **Complete Domyos TB900 Guide:** [`docs/domyos-tb900-guide.md`](docs/domyos-tb900-guide.md) — BOM, real BLE probe & 32-level calibration data, setup, and troubleshooting.
- **Enclosure & 3D-Print Guide:** [`hardware/enclosure/README.md`](hardware/enclosure/README.md) — Build123d STLs/STEP, FDM print settings, and Miratic/Gainta cutout guide.
- **Developer Guide (Upstream Reference):** [`docs/developer-guide.md`](docs/developer-guide.md) — Firmware architecture, API reference, OTA, ANT+ transport, and serial console.
- **Hardware Decisions (Upstream ADRs):** [`docs/hardware-decisions.md`](docs/hardware-decisions.md) — Architectural decision records (`HD-001`–`HD-006`).
- **Supported Input Devices (Upstream Catalogue):** [`docs/supported-devices.md`](docs/supported-devices.md) — All upstream BLE/vendor protocol decoders.

---

## License & Credits

This firmware is licensed under **GPL-3.0-or-later**; see [`LICENSE`](LICENSE)
and [`docs/developer-guide.md`](docs/developer-guide.md#license-and-attribution).

Full credit to [`hubwerk/smartfitness-bridge`](https://github.com/hubwerk/smartfitness-bridge)
and its contributors for the core ESP32-S3 bridge, BLE protocol decoders, ANT+
USB stack, and Web/HMI architecture.
