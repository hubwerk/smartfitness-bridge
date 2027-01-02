# Complete Guide — Domyos Training Bike 900 Bridge (Garmin ANT+ FE-C + MyWhoosh/Zwift BLE + HTTPS PWA)

> **Status: 100% verified on real hardware** (branch `domyos-tb900`).
> Autonomous wireless ESP32-S3 bridge mounted in an enclosure behind the bike.
> Reads the **Domyos Training Bike 900 (`8806819`, FW `2.5.0`, 32 levels)** over
> BLE FTMS and broadcasts simultaneously to **Garmin Fenix 9 Pro / Venu 4
> (`ANT+ FE-C`)**, **MyWhoosh / Zwift on iPad (`BLE FTMS + CPS + CSC`)**, and an
> **HTTPS Web Dashboard / iOS PWA**.

![Bridge system architecture](diagrams/bridge-architecture.svg)

---

## 1. Full Compatibility Matrix (Hardware & Ecosystem)

| Category | Model / Component | Interface / Protocol | Status | Critical Notes |
|---|---|---|---|---|
| **Bike** | **Domyos Training Bike 900** (`Domyos-Bike-XXXX`, model `8806819`, FW `2.5.0`) | BLE FTMS (`0x1826`), `0x2AD2` + `0x2AD9`, **32 levels** | **Hardware-verified** | 2-byte `0x04` (`UINT8`, 1..32) resistance writes; software-emulated ERG and grade (`RMSE 1.04 W`) |
| **Other equipment** | Devices listed in [`supported-devices.md`](supported-devices.md) | BLE FTMS / UART / vendor GATT | Implemented (upstream) | See upstream protocol table for unverified decoders |
| **ESP32-S3 board** | **Freenove ESP32-S3-WROOM Lite `FNK0099 N16R8`** (16 MB Flash, 8 MB PSRAM, **red PCB**) | Dual USB-C (`UART` CH343 + native `USB` OTG) | **Hardware-verified** | Supplies 5 V on USB-OTG **without soldering**. Always use the `UART` port for power and flashing |
| **ESP32-S3 board** | Diymore ESP32-S3 DevKitC-1 `N16R8` | Dual USB-C | Compatible (upstream) | Requires soldering the rear OTG jumper to power 5 V on USB-C |
| **ESP32-S3 board** | Freenove `FNK0099 N8R8` (**8 MB Flash**, black PCB) | — | **INCOMPATIBLE** | Does not fit `partitions_16MB.csv` |
| **ANT+ USB stick** | **Coospo RC401 ANT+ USB Stick** | USB `0fcf:1008`, 8 channels (`#XXXXX`) | **Hardware-verified** | Keep 5–8 mm of the plastic tip outside the enclosure to avoid RF shielding from the bike frame |
| **ANT+ USB stick** | Garmin USB ANT Stick (`010-01058-00`) | USB `0fcf:1008` / `1009` | Compatible | Alternative if the Coospo RC401 is unavailable |
| **OTG cable / adapter** | **LogiLink `CU0100`** (USB-C M 90° → USB-A F, 0.2 m) | USB-OTG 5 V | **Hardware-verified** | Flexible cable — easy to route neatly inside the enclosure |
| **OTG cable / adapter** | LogiLink `AU0055` (rigid 90°) / `CU0106` (straight 0.15 m) | USB-OTG 5 V | Compatible | Compact alternatives |
| **Watch (Profile 1)** | **Garmin Fenix 9 Pro** | ANT+ FE-C (`#XXXXX`, `Auto`) | **Hardware-verified** | Direct resistance, ERG, and simulated grade verified on the motor; + iPhone Live Activity (Garmin Connect+) |
| **Watch (Profile 2)** | **Garmin Venu 4 41mm** (`010-03013-01`) | ANT+ / dashboard profile | Configured in dashboard | Top-bar **`Profile 1 \| Profile 2`** switch swaps HR zones and watch icon |
| **Heart-rate strap** | **Garmin HRM 600** | *Open Connection* → Domyos console | **Hardware-verified** | BPM flows through console → ESP32 → dashboard; zero HR duplication on Fenix |
| **Training app** | **MyWhoosh (iPad)** | BLE `FTMS + CPS + CSC` (`ftmsOutputServices = 11`) | **Hardware-verified** | **KEEP BLE `HR (0x180D)` OFF!** See critical warning in Section 7 |
| **Training app** | Zwift / Rouvy (iPad / Apple TV / Mac) | BLE `FTMS + CPS + CSC` | Compatible (same profile) | Keep `HR (0x180D)` OFF on Domyos bikes |
| **Web / PWA client** | **iPhone Safari** (HTTPS + Add to Home Screen) | HTTPS TLS (`< 825` days, local CA) | **Hardware-verified** | Requires `/ca.crt` installation + enabling trust in *Certificate Trust Settings* |
| **Web client** | macOS / Desktop (Safari, Chrome) | HTTPS / WebSocket | **Hardware-verified** | Static LAN IP recommended (e.g., `https://<bridge-ip>/` or `https://smartfitness.local/`) |
| **Enclosure** | **Miratic IP65 (`120 × 80 × 50 mm`)** | ABS with `UART`, RF, and vent cutouts | **Hardware-verified** | Clean installation with EVA foam + velcro straps |
| **Enclosure** | Gainta G407 IP54 (`120 × 60 × 30 mm`) | ABS UL94V-0 | Compatible | More compact off-the-shelf alternative |
| **3D-printed enclosure** | **Parametric Build123d enclosure** (`112.8 × 66.8 × 30.8 mm`) | Support-free FDM (PETG/PLA) | **CAD & DFM verified** | STLs/STEP in [`hardware/enclosure/`](../hardware/enclosure/README.md) |

---

## 2. Bill of Materials (EU Reference) & Mounting

| Component | Product / Reference | Dimensions / Critical Note | Approx. Price | Links |
|---|---|---|---:|---|
| **ESP32-S3 board** | **Freenove `FNK0099 N16R8`** (16 MB Flash, 8 MB PSRAM, red PCB) | `57.2 × 28.2 × 15 mm`, WCH CH343 bridge | **€15.50–€22** | [Freenove](https://store.freenove.com/products/fnk0099) · [Docs](https://docs.freenove.com/projects/fnk0099/en/latest/) |
| **ANT+ USB stick** | **Coospo RC401** (`0fcf:1008`, 8 channels) | `~18 × 15 × 11 mm` | **€13.40** | [Ridewill](https://www.ridewill.com/p/es/coospo-cs135-receptor-usb-ant-para-pc-rc401/1833881/) |
| **90° OTG cable** | **LogiLink CU0100** (USB-C M 90° → USB-A F, 0.2 m) | Mauser REF `047-5278` | **€4.94** | [Mauser PT](https://www.mauser.pt/catalog/product_info.php?products_id=047-5278) |
| **Off-the-shelf box** | **Miratic IP65** (`120 × 80 × 50 mm`) *or* **Gainta G407** (`120 × 60 × 30 mm`) | See schematics in [`enclosure-layout.svg`](diagrams/enclosure-layout.svg) | **€7–€10** | [Gainta G407 Mauser](https://www.mauser.pt/catalog/product_info.php?products_id=095-1675) |
| **Mounting straps** | Velcro cable ties `150 × 16 mm` (Mauser REF `820-0101`) | Mounts to the bike frame without drilling | **€3.75** | [Mauser PT](https://www.mauser.pt/catalog/product_info.php?products_id=820-0101) |
| **5 V power supply** | USB-C charger `5 V ≥ 2 A` (e.g., Raspberry Pi 15.3 W `035-3401`) | **Always** plug into the `UART` port | **€7.59** | [Mauser PT](https://www.mauser.pt/catalog/product_info.php?products_id=035-3401) |

> **3D printing instead of an off-the-shelf box:** download
> `domyos_tb900_base.stl` and `domyos_tb900_lid.stl` from
> [`hardware/enclosure/`](../hardware/enclosure/README.md) (PETG or PLA,
> `0.20 mm` layer height, **no supports required**).

---

## 3. Measured BLE Protocol & 32-Level Calibration

Real data captured on macOS with [`scripts/probe_domyos_ble.py`](../scripts/probe_domyos_ble.py)
→ [`docs/tb900-ble-probe.json`](tb900-ble-probe.json) and
[`scripts/calibrate_domyos_ble.py`](../scripts/calibrate_domyos_ble.py)
→ [`docs/tb900-calibration.json`](tb900-calibration.json):

### 3.1 BLE Probe Results (`Domyos-Bike-XXXX`)

- **Device Information (`0x180A`):** `DECATHLON` · model `8806819` · FW `2.5.0` · SW `2.1.0` · HW `1.3.0`.
- **FTMS Feature (`0x2ACC`):** `87 56 00 00 04 00 00 00` — advertises `resistance_target` only (no native ERG or incline/grade).
- **Supported Resistance Range (`0x2AD6`):** `01 00 20 00 01 00` (raw `1..32`, step `1`; standard FTMS scaling would read `0.1..3.2`).
- **Control Point (`0x2AD9`):**
  - `00` (*Request Control*) → `80 00 01` **SUCCESS**
  - `07` (*Start / Resume*) → `80 07 01` **SUCCESS**
  - `04 0A` / `04 14` (**2-byte `UINT8` ×1**) → `80 04 01` **SUCCESS** (`res 3 → 10 → 20`)
  - `04 64 00` (3-byte `SINT16×10`) → `80 04 03` **INVALID_PARAMETER**
  - `05 96 00` (native ERG) → `80 05 02` **OP_CODE_NOT_SUPPORTED**
  - `11 ...` (native Grade / Sim) → `80 11 02` **OP_CODE_NOT_SUPPORTED**

### 3.2 Measured Calibration Table (Median Readings)

| Domyos Level | Cadence ~70–75 rpm (W) | Speed (km/h) | Cadence ~85–90 rpm (W) | Speed (km/h) |
|---:|---:|---:|---:|---:|
| **2** | 50 W @ 75 rpm | 17.2 | 60 W @ 87 rpm | 18.5 |
| **6** | 69 W @ 69 rpm | 19.5 | 94 W @ 86 rpm | 22.1 |
| **10** | 105 W @ 72 rpm | 23.1 | 136 W @ 85 rpm | 25.6 |
| **14** | 161 W @ 71 rpm | 27.4 | 210 W @ 85 rpm | 30.5 |
| **18** | 228 W @ 72 rpm | 31.5 | 287 W @ 85 rpm | 34.6 |
| **22** | 308 W @ 73 rpm | 35.6 | 384 W @ 86 rpm | 38.9 |
| **26** | 387 W @ 67 rpm | 39.0 | *(not tested — high load)* | — |

All 32 levels (`1..32`) are fitted into the firmware's ERG/grade lookup model
(`RMSE = 1.04 W`, cadence exponent `1.39`), with a `9 W` deadband, `2000 ms`
debounce, `1500 ms` write pacing, `±2` level slew-limit, and `< 50 rpm`
anti-death-spiral guard.

---

## 4. Features Implemented in This Branch (`domyos-tb900`)

1. **Simultaneous dual output (`OutputProtocol::Both`):** broadcasts concurrently
   to **ANT+ FE-C** (Garmin Fenix 9 Pro, `#XXXXX`) and **BLE `FTMS + CPS + CSC`**
   (MyWhoosh / Zwift on iPad).
2. **Full 32-level motor control:** direct resistance, **emulated ERG**, and
   **emulated grade** over 2-byte `0x04` (`UINT8`), physically verified on the
   bike motor from a Garmin Fenix 9 Pro. Includes automatic `0x05
   CONTROL_NOT_PERMITTED` recovery.
3. **Hands-free idle auto-sleep (hardware-verified):**
   - While the ESP32 holds an active BLE connection, the Domyos console refuses
     to power down.
   - After **3 minutes (`180,000 ms`)** at `0 km/h · 0 rpm · 0 W`, the bridge
     disconnects BLE; the console turns off its screen and stops BLE advertising
     about **2 minutes later**.
   - A **2m30s (`150,000 ms`)** cooldown prevents accidental reconnects during
     shutdown. Pedaling again triggers automatic reconnection.
4. **Accurate active cycling calories + FE-C Page 18 suppression:**
   - Strips inflated console energy fields (`EnergyPerHour`, `EnergyPerMinute`,
     `MET`) and computes **active cycling calories** (`1 kJ ≈ 1 kcal` from power).
   - Suppresses ANT+ FE-C **Page 18** for `IndoorBike` so Garmin head units do
     not double-count calories.
5. **Web Dashboard & iOS PWA (`Workout`, `Connections`, `System`):**
   - Top-bar **`Profile 1 | Profile 2`** switcher automatically swaps 5 HR zones
     and the watch badge icon (editable in `RIDER_PROFILES` inside
     `src/variants/web/assets/index.html`):
     - **Profile 1:** configurable zones (example `max 185 bpm`) · **Garmin Fenix** badge.
     - **Profile 2:** configurable zones (example `max 175 bpm`) · **Garmin Venu** badge.
   - Dynamic session charts (5-minute initial window that expands automatically
     during the ride), session averages, WebSocket auto-reconnect, and Screen
     Wake Lock.
   - **Apple iOS 13+ compliant HTTPS (`< 825` days):** `POST /api/tls-cert`
     (expects JSON keys `cert`, `key`, optional `ca`, followed by `POST /api/restart`),
     `GET /ca.crt` served on HTTP port 80 before redirect, and PWA endpoints
     (`/manifest.webmanifest`, `/icon-180.png`).

---

## 5. iPhone HTTPS & PWA Setup (Reproducible)

Upstream's built-in self-signed certificate is valid until `9999`, which **iOS 13+
Safari blocks without a bypass option** (Apple HT210176, max `825` days). Use
the included helper script (which stores private keys outside Git in
`~/.config/domyos-tb900-tls/`):

```sh
./scripts/setup_ios_tls.sh --ip <bridge-ip> --host smartfitness.local
```

Then on your **iPhone** (one-time setup, replacing `<bridge-ip>` with your
bridge's static LAN IP):
1. In Safari, open `http://<bridge-ip>/ca.crt` → **Allow** → **Settings → Profile Downloaded → Install**.
2. Go to **Settings → General → About → Certificate Trust Settings** and enable
   full trust for **Domyos TB900 Bridge Local CA**.
3. Open `https://<bridge-ip>/` (or `https://smartfitness.local/`) → **Share → Add to Home Screen**.

---

## 6. Build, Flash & OTA

```sh
# Build + flash over USB-C (ALWAYS plug into the UART / CH343 port — ~25 s)
pio run -e esp32s3dev -t upload --upload-port /dev/cu.wchusbserial*

# Host unit tests on macOS (Apple Clang)
make CXXFLAGS="-std=c++17 -Wall -Wextra -Werror -Wno-unused-private-field -pthread" host-tests
```

- **Wi-Fi OTA:** behind the bike with BLE and modem sleep active, upload speed
  settles around `~6 KB/s` (`~5m40s` for `2.07 MB`). When using `curl`, include
  `-H "Expect:" --max-time 600`.

---

## 7. Critical Gotchas & Verified Troubleshooting

> [!CAUTION]
> **NEVER enable the BLE `HR (0x180D)` service on the bridge with a Domyos TB900!**
> The Domyos console continuously scans for nearby BLE heart-rate straps and
> auto-connects back to the bridge itself, consuming a BLE slot and triggering
> the anti-loop guard (`"refusing to connect to the bridge itself or its FTMS client"`).
> **Correct setting:** `BLE services = FTMS + CPS + CSC` (`ftmsOutputServices = 11`,
> **`HR` OFF**). Pair the **HRM 600** directly to the Domyos console (*Open
> Connection* mode) so BPM reaches the bridge via `0x2AD2`.

| Symptom | Confirmed Root Cause | Solution |
|---|---|---|
| Mac / PC does not detect Freenove `FNK0099` | USB-C cable plugged into `USB` instead of `UART` | Switch to the **`UART`** port (CH343 → `/dev/cu.wchusbserial*`) |
| MyWhoosh (iPad) does not list the bridge under *Power Source* | Only `FTMS` enabled; MyWhoosh requires `CPS (0x1818)` | Enable `FTMS + CPS + CSC` (`ftmsOutputServices = 11`, **`HR` OFF**) |
| Log shows `refusing to connect to the bridge itself` | `BLE HR (0x180D)` enabled → console looped back | Turn `HR` OFF under **Connections → BLE services** and restart |
| iOS Safari shows *This Connection Is Not Private* with no bypass | Certificate > 825 days or CA not fully trusted | Run `./scripts/setup_ios_tls.sh` and enable the CA under *Certificate Trust Settings* |
| Wi-Fi OTA fails with timeout at 120 s / 300 s | Real throughput `~6 KB/s` (~340 s for 2.07 MB) | Use `curl -H "Expect:" --max-time 600` or flash via USB-C `UART` (~25 s) |
| Bike screen never turns off after a workout | Active BLE connection blocks console standby | Wait **3 min** idle; the bridge releases BLE and the console sleeps ~2 min later |
| Garmin watch receives weak or no ANT+ signal | RF shadowing from the metal bike frame | Leave **5–8 mm** of the Coospo RC401 plastic tip protruding outside the enclosure (`+X`) |
