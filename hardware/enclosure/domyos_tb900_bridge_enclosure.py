from build123d import *

# === Parametric Dimensions (mm) ===
# Enclosure sized for Freenove ESP32-S3-WROOM Lite (FNK0099 N16R8: 57.2 x 28.2 x 15 mm)
# + LogiLink CU0100 90-deg USB-C->USB-A OTG cable + Coospo RC401 ANT+ stick (18 x 15 x 11 mm)
INNER_L = 108.0
INNER_W = 62.0
BASE_INNER_H = 26.0
WALL = 2.4
FLOOR = 2.4
LID_THK = 2.4
OUTER_R = 4.0

OUTER_L = INNER_L + 2.0 * WALL        # 112.8 mm
OUTER_W = INNER_W + 2.0 * WALL        # 66.8 mm
BASE_OUTER_H = FLOOR + BASE_INNER_H   # 28.4 mm
INNER_R = max(OUTER_R - WALL, 1.0)    # 1.6 mm

# Corner M3 screw bosses (4x)
BOSS_OD = 7.6
BOSS_PILOT_D = 2.7
BOSS_PILOT_DEPTH = 12.0
BOSS_INSET_X = INNER_L / 2.0 - 3.6    # 50.4 mm from center (fuses cleanly into wall)
BOSS_INSET_Y = INNER_W / 2.0 - 3.6    # 27.4 mm from center
LID_THRU_D = 3.4
LID_CBORE_D = 6.4
LID_CBORE_DEPTH = 1.2

# Lid inner locating lip
LIP_H = 1.6
LIP_THK = 1.5
LIP_CLEAR = 0.35

# Freenove FNK0099 PCB bay (USB-C edge faces -X with 16 mm bay for OTG bend)
PCB_L = 57.2
PCB_W = 28.2
PCB_X_MIN = -38.0
PCB_X_MAX = PCB_X_MIN + PCB_L         # +19.2 mm
PCB_Y_MIN = -8.0
PCB_Y_MAX = PCB_Y_MIN + PCB_W         # +20.2 mm
PCB_CY = (PCB_Y_MIN + PCB_Y_MAX) / 2.0
STANDOFF_H = 7.5                      # Clears bottom pin headers
STANDOFF_OD = 5.0

# UART USB-C cutout (-X wall)
UART_CUT_W = 13.0
UART_CUT_H = 8.5
UART_CUT_Y = PCB_CY + 5.5             # +11.6 mm
UART_CUT_Z = FLOOR + STANDOFF_H + 3.2 # 13.1 mm

# Coospo RC401 ANT+ RF window & internal cradle (+X / -Y)
RF_CUT_W = 18.0
RF_CUT_H = 12.5
RF_CUT_Y = -13.0
RF_CUT_Z = 14.5
CRADLE_X_MIN = 28.0
CRADLE_X_MAX = INNER_L / 2.0 + 0.2    # Fuses into +X wall
CRADLE_PAD_TOP = RF_CUT_Z - RF_CUT_H / 2.0  # 8.25 mm
CRADLE_INNER_W = 16.4
CRADLE_WALL_T = 1.8
CRADLE_WALL_H = 5.0

# Ventilation slots
SIDE_VENT_L = 14.0
SIDE_VENT_H = 2.5
SIDE_VENT_Z = 17.5
SIDE_VENT_XS = (-27.0, -9.0, 9.0, 27.0)

TOP_VENT_L = 26.0
TOP_VENT_W = 2.2
TOP_VENT_Y = 6.0
TOP_VENT_XS = (-26.0, -19.0, -12.0, -5.0, 2.0)

# External velcro strap loops (support-free vertical slots on +/-Y)
LOOP_L = 26.0
LOOP_PROTRUDE = 6.2
LOOP_H = 6.0
LOOP_SLOT_L = 20.0
LOOP_SLOT_W = 3.5
LOOP_XS = (-22.0, 22.0)

def rounded_box_solid(lx, ly, hz, radius, z0=0.0):
    with BuildPart() as bp:
        with BuildSketch(Plane.XY.offset(z0)):
            RectangleRounded(lx, ly, radius)
        extrude(amount=hz)
    return bp.part

def build_base():
    # 1. Outer shell
    base = rounded_box_solid(OUTER_L, OUTER_W, BASE_OUTER_H, OUTER_R, z0=0.0)

    # 2. Hollow interior cavity
    cavity = rounded_box_solid(INNER_L, INNER_W, BASE_INNER_H + 1.0, INNER_R, z0=FLOOR)
    base = base - cavity

    # 3. Four corner screw bosses (cylinder + corner gusset merged into inner walls)
    boss_positions = [
        (sx * BOSS_INSET_X, sy * BOSS_INSET_Y)
        for sx in (-1, 1) for sy in (-1, 1)
    ]
    for sx in (-1, 1):
        for sy in (-1, 1):
            bx = sx * BOSS_INSET_X
            by = sy * BOSS_INSET_Y
            with BuildPart() as b:
                with BuildSketch(Plane.XY.offset(FLOOR - 0.1)):
                    with Locations((bx, by)):
                        Circle(BOSS_OD / 2.0)
                    gx = bx + sx * 2.0
                    gy = by + sy * 2.0
                    with Locations((gx, gy)):
                        Rectangle(4.2, 4.2)
                extrude(amount=BASE_INNER_H + 0.1)
            boss_clipped = b.part & rounded_box_solid(OUTER_L, OUTER_W, BASE_OUTER_H, OUTER_R, z0=0.0)
            base = base + boss_clipped

    # 4. External velcro strap loops on +Y and -Y (zero overhang, vertical slot)
    for sy in (-1, 1):
        for lx in LOOP_XS:
            tab_cy = sy * (OUTER_W / 2.0 + LOOP_PROTRUDE / 2.0 - 0.5)
            slot_cy = sy * (OUTER_W / 2.0 + LOOP_PROTRUDE / 2.0 - 0.5)
            with BuildPart() as tab:
                with BuildSketch(Plane.XY.offset(0.0)):
                    with Locations((lx, tab_cy)):
                        RectangleRounded(LOOP_L, LOOP_PROTRUDE + 1.0, 1.5)
                extrude(amount=LOOP_H)
            with BuildPart() as slot:
                with BuildSketch(Plane.XY.offset(-0.5)):
                    with Locations((lx, slot_cy)):
                        RectangleRounded(LOOP_SLOT_L, LOOP_SLOT_W, 1.0)
                extrude(amount=LOOP_H + 1.0)
            base = base + (tab.part - slot.part)

    # 5. Four PCB standoffs inset inside long-edge header pin rows
    standoff_coords = [
        (PCB_X_MIN + 5.0, PCB_Y_MIN + 6.5),
        (PCB_X_MIN + 5.0, PCB_Y_MAX - 6.5),
        (PCB_X_MAX - 5.0, PCB_Y_MIN + 6.5),
        (PCB_X_MAX - 5.0, PCB_Y_MAX - 6.5),
    ]
    for sx, sy in standoff_coords:
        with BuildPart() as st:
            with BuildSketch(Plane.XY.offset(FLOOR - 0.1)):
                with Locations((sx, sy)):
                    Circle(STANDOFF_OD / 2.0)
            extrude(amount=STANDOFF_H + 0.1)
        base = base + st.part

    # PCB rear stop tab (+X side of PCB to resist USB-C insertion push)
    with BuildPart() as stop:
        with BuildSketch(Plane.XY.offset(FLOOR - 0.1)):
            with Locations((PCB_X_MAX + 1.1, PCB_CY)):
                Rectangle(2.0, 12.0)
        extrude(amount=STANDOFF_H + 2.2)
    base = base + stop.part

    # 6. Coospo RC401 ANT+ stick cradle (+X / -Y)
    cradle_cx = (CRADLE_X_MIN + CRADLE_X_MAX) / 2.0
    cradle_len = CRADLE_X_MAX - CRADLE_X_MIN
    cradle_pad_w = CRADLE_INNER_W + 2.0 * CRADLE_WALL_T
    with BuildPart() as pad:
        with BuildSketch(Plane.XY.offset(FLOOR - 0.1)):
            with Locations((cradle_cx, RF_CUT_Y)):
                Rectangle(cradle_len, cradle_pad_w)
        extrude(amount=(CRADLE_PAD_TOP - FLOOR) + 0.1)
    base = base + pad.part

    for wy_sign in (-1, 1):
        wy = RF_CUT_Y + wy_sign * (CRADLE_INNER_W / 2.0 + CRADLE_WALL_T / 2.0)
        with BuildPart() as cw:
            with BuildSketch(Plane.XY.offset(CRADLE_PAD_TOP - 0.1)):
                with Locations((cradle_cx, wy)):
                    Rectangle(cradle_len, CRADLE_WALL_T)
            extrude(amount=CRADLE_WALL_H + 0.1)
        base = base + cw.part

    # 7. Cut M3 pilot holes in the 4 corner bosses
    for bx, by in boss_positions:
        with BuildPart() as h:
            with BuildSketch(Plane.XY.offset(BASE_OUTER_H - BOSS_PILOT_DEPTH)):
                with Locations((bx, by)):
                    Circle(BOSS_PILOT_D / 2.0)
            extrude(amount=BOSS_PILOT_DEPTH + 0.5)
        base = base - h.part

    # 8. Cutouts: -X UART USB-C slot
    with BuildPart() as uart_cut:
        with BuildSketch(Plane.YZ.offset(-OUTER_L / 2.0 - 1.0)):
            with Locations((UART_CUT_Y, UART_CUT_Z)):
                RectangleRounded(UART_CUT_W, UART_CUT_H, 2.0)
        extrude(amount=WALL + 2.0)
    base = base - uart_cut.part

    # 9. Cutouts: +X ANT+ stick RF nose window
    with BuildPart() as rf_cut:
        with BuildSketch(Plane.YZ.offset(INNER_L / 2.0 - 1.0)):
            with Locations((RF_CUT_Y, RF_CUT_Z)):
                RectangleRounded(RF_CUT_W, RF_CUT_H, 2.0)
        extrude(amount=WALL + 2.0)
    base = base - rf_cut.part

    # 10. Side ventilation slots (+/-Y)
    for vx in SIDE_VENT_XS:
        with BuildPart() as vslot:
            with BuildSketch(Plane.XZ.offset(INNER_W / 2.0 - 1.0)):
                with Locations((vx, SIDE_VENT_Z)):
                    SlotOverall(SIDE_VENT_L, SIDE_VENT_H)
            extrude(amount=WALL + 2.0)
        base = base - vslot.part

        with BuildPart() as vslot2:
            with BuildSketch(Plane.XZ.offset(-OUTER_W / 2.0 - 1.0)):
                with Locations((vx, SIDE_VENT_Z)):
                    SlotOverall(SIDE_VENT_L, SIDE_VENT_H)
            extrude(amount=WALL + 2.0)
        base = base - vslot2.part

    base.label = "base"
    return base

def build_lid():
    lid = rounded_box_solid(OUTER_L, OUTER_W, LID_THK, OUTER_R, z0=BASE_OUTER_H)

    lip_ol = INNER_L - 2.0 * LIP_CLEAR
    lip_ow = INNER_W - 2.0 * LIP_CLEAR
    lip_il = lip_ol - 2.0 * LIP_THK
    lip_iw = lip_ow - 2.0 * LIP_THK
    lip_outer_r = max(INNER_R - LIP_CLEAR, 0.8)
    lip_inner_r = max(lip_outer_r - LIP_THK, 0.4)

    lip_ring = (
        rounded_box_solid(lip_ol, lip_ow, LIP_H, lip_outer_r, z0=BASE_OUTER_H - LIP_H)
        - rounded_box_solid(lip_il, lip_iw, LIP_H + 0.4, lip_inner_r, z0=BASE_OUTER_H - LIP_H - 0.2)
    )

    boss_positions = [
        (sx * BOSS_INSET_X, sy * BOSS_INSET_Y)
        for sx in (-1, 1) for sy in (-1, 1)
    ]
    for sx in (-1, 1):
        for sy in (-1, 1):
            with BuildPart() as keepout:
                with BuildSketch(Plane.XY.offset(BASE_OUTER_H - LIP_H - 0.3)):
                    with Locations((sx * (INNER_L / 2.0 - 5.5), sy * (INNER_W / 2.0 - 5.5))):
                        Rectangle(12.0, 12.0)
                extrude(amount=LIP_H + 0.3)
            lip_ring = lip_ring - keepout.part

    lid = lid + lip_ring

    for bx, by in boss_positions:
        with BuildPart() as thru:
            with BuildSketch(Plane.XY.offset(BASE_OUTER_H - LIP_H - 0.5)):
                with Locations((bx, by)):
                    Circle(LID_THRU_D / 2.0)
            extrude(amount=LID_THK + LIP_H + 1.0)
        lid = lid - thru.part

        with BuildPart() as cb:
            with BuildSketch(Plane.XY.offset(BASE_OUTER_H + LID_THK - LID_CBORE_DEPTH)):
                with Locations((bx, by)):
                    Circle(LID_CBORE_D / 2.0)
            extrude(amount=LID_CBORE_DEPTH + 0.5)
        lid = lid - cb.part

    for vx in TOP_VENT_XS:
        with BuildPart() as tv:
            with BuildSketch(Plane.XY.offset(BASE_OUTER_H - 0.5)):
                with Locations((vx, TOP_VENT_Y)):
                    SlotOverall(TOP_VENT_L, TOP_VENT_W, rotation=90)
            extrude(amount=LID_THK + 1.0)
        lid = lid - tv.part

    lid.label = "lid"
    return lid

base_part = build_base()
lid_part = build_lid()

base_part.color = Color("#94a3b8")
lid_part.color = Color("#38bdf8")

result = Compound(children=[base_part, lid_part], label="domyos_tb900_enclosure_assembly")
