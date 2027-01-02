# Enclosures — Domyos Training Bike 900 Bridge

This directory contains the **parametric 3D CAD files (Build123d / STEP / STL)**
and the cutout guide for off-the-shelf enclosures (**Miratic IP65** and **Gainta
G407**), sized to mount behind the bike and house:

- **Freenove ESP32-S3-WROOM Lite (`FNK0099 N16R8`)**: `57.2 × 28.2 × 15 mm` (red PCB, dual USB-C)
- **90° OTG Cable LogiLink `CU0100`**: USB-C M 90° → USB-A F (`0.2 m`)
- **ANT+ USB Stick Coospo `RC401`**: `18 × 15 × 11 mm` (`0fcf:1008`, 8 channels)

![3D preview of the parametric enclosure](enclosure-preview.png)

![Cross-section of the 3D enclosure](enclosure-section.png)

![Dimensioned schematic — off-the-shelf boxes and 3D enclosure](../../docs/diagrams/enclosure-layout.svg)

---

## Included Files

| File | Description | Dimensions / Notes |
|---|---|---|
| [`domyos_tb900_base.stl`](domyos_tb900_base.stl) | Print-ready base (PCB standoffs, RC401 cradle, ventilation slots, and velcro strap loops) | `112.8 × 79.2 × 28.4 mm` (incl. strap loops) |
| [`domyos_tb900_lid.stl`](domyos_tb900_lid.stl) | Print-ready lid (**pre-rotated 180° with flat top facing down**, no supports needed) | `112.8 × 66.8 × 4.0 mm` |
| [`domyos_tb900_enclosure_assembly.step`](domyos_tb900_enclosure_assembly.step) | ISO-10303 B-Rep assembly (`base` + `lid`) for editing in FreeCAD, Fusion, SolidWorks, etc. | `112.8 × 79.2 × 30.8 mm` |
| [`domyos_tb900_bridge_enclosure.py`](domyos_tb900_bridge_enclosure.py) | Parametric **Build123d** source (all dimensions defined as top-level variables) | `WALL = 2.4 mm`, `FLOOR = 2.4 mm` |

---

## CAD / DFM Verification (OpenCASCADE)

Verified with `gemcad_check_step` (`checks=["dfm"], process="fdm"`):

- **Valid B-Rep:** 2/2 valid solids, 0 open shells, `interference_free = true`, `mechanically_connected = true`
- **Base:** minimum wall thickness `1.8 mm` (median `2.4 mm`), overhangs `0.86%` (`≤ 5%`), 0 knife edges (`knife_edge_count = 0`)
- **Lid (top-down print orientation):** verified in print orientation (`domyos_tb900_lid.stl`), ready to print **without supports**

---

## Recommended 3D Print Settings (FDM)

- **Material:** **PETG** (recommended for thermal resistance near the USB-C charger/board) or **PLA**
- **Layer height:** `0.20 mm`
- **Perimeters / Walls:** `3` (`~1.2 mm` with a `0.4 mm` nozzle)
- **Infill:** `20%` gyroid
- **Supports:** **Disabled (not required)** — velcro loops have vertical slots with no overhangs, and the lid STL is already flipped flat-top down.
- **Additional hardware (BOM):**
  - `4×` **M3 × 10 mm** socket-head cap screws (self-tap directly into the `Ø 2.7 mm` pilot holes in the 4 corner bosses)
  - `2×` **150 × 16 mm velcro straps** (up to `20 mm` wide) to strap the enclosure to the rear Domyos frame without drilling
  - *Optional:* thin double-sided tape or `2 mm` EVA foam to cushion the PCB on the 4 standoffs (`H = 7.5 mm`)

---

## No 3D Printer? Off-the-Shelf Boxes (IP54 / IP65)

Any ABS junction box with at least `110 × 60 × 30 mm` of internal space will work:

1. **Miratic IP65 (`120 × 80 × 50 mm`) — verified on real hardware in this project:**
   - Plenty of internal room to route the `CU0100` OTG cable without straining the USB-C plug.
2. **Gainta G407 IP54 (`120 × 60 × 30 mm`, ABS UL94V-0):**
   - More compact and widely available at electronics suppliers (e.g., Mauser PT `095-1675`).

**Manual cutouts to make (see dimensioned schematic above):**
- **Left side (`-X`):** `~13 × 9 mm` slot aligned with the **`UART`** port (5 V USB-C power).
- **Right side (`+X`):** `~18 × 13 mm` slot so **5–8 mm of the Coospo RC401 plastic tip** protrudes outside the box (improves ANT+ range and avoids metal frame RF shielding).
- **Rear / top wall:** `4×` ventilation holes (`Ø 4 mm`).
- **Interior floor:** line with `2–3 mm` EVA foam to insulate pins and dampen vibration.

---

## Community Alternatives (Free STLs)

> *Note:* slim cases only protect the ESP32-S3 board and do not have internal space for the OTG cable and ANT+ USB stick.

- **ESP32-S3 DevKitC-1 N16R8 (dual USB-C):** [Thingiverse — `thing:7284377`](https://www.thingiverse.com/thing:7284377) *(verify dimensions against `FNK0099` `57.2 × 28.2 mm` before printing)*
- **Freenove ESP32-S3-WROOM (reference/remix for `FNK0099`):** [Printables — `model/1201384`](https://www.printables.com/model/1201384)
