# OPiZ13 case: brief for the redesign

Handoff for working on the 3D-printed case in its own session. The rest of the project
is in `STATUS.md` at the repo root; this covers only the case. Written 2026-12-12.

## The job

1. **Door hinges.** The current hinge design is poor and needs replacing. What exactly
   fails (sag, breaking, print orientation, fit) is to be asked, not assumed.
2. **Lit doors.** Transparent inserts in the doors, lit from behind by the face board's
   RGB LEDs, so the doors glow in the LED colours. The case already has light guides and
   covers for the left and right doors (below); whether those are this idea's start or
   something else is to be checked in the CAD before redesigning.

## Files

`hardware/case/`: the source is the Fusion 360 file, the STEP is its export, the STLs
are the printable parts.

| File | Size (mm) | Part |
| --- | --- | --- |
| `cad/z13_box.f3d` | | Fusion 360 source |
| `cad/z13_box.step` | | STEP export of the assembly |
| `stl/z13_box.stl` | 84.4 × 104.4 × 86.2 | main box |
| `stl/backplate.stl` | 84.4 × 104.4 × 8.0 | back plate |
| `stl/doorL.stl`, `doorR.stl` | 42.0 × 104.4 × 15.8 each | front doors |
| `stl/light_guideL.stl`, `light_guideR.stl` | 21.9 × 97.3 × 8.7 each | light guides |
| `stl/light_coverL.stl`, `light_coverR.stl` | 23.0 × 98.8 × 0.8 each | light covers |

Sizes are the STL bounding boxes, measured from the files.

## RGB LEDs on the face board

Ten WS2816B-2121 RGB LEDs, chained from LED_WIFI to LED_RAM; the driver (`leds-opiz13`,
not written yet) will set each one's colour. Positions are the LED centres in the PCB
file's own coordinates (`hardware/pcb/*.epro`, EasyEDA Pro), converted to mm; use them
relative to each other, and line them up with the board in the STEP.

| LED | x (mm) | y (mm) | Rotation |
| --- | --- | --- | --- |
| LED_WIFI | 70.6 | 73.3 | 0° |
| LED_ZBEE | 76.8 | 73.3 | 0° |
| LED_BT | 82.9 | 73.4 | 45° |
| LED_ETH | 83.4 | 86.1 | 90° |
| LED_E18 | 82.9 | 100.8 | 90° |
| LED_CCS811 | 83.1 | 125.4 | 90° |
| LED_BMP280 | 82.9 | 137.0 | 90° |
| LED_SD | 40.3 | 123.3 | 180° |
| LED_FLASH | 33.8 | 123.3 | 180° |
| LED_RAM | 27.2 | 123.3 | 180° |

The board also has single-colour status LEDs (LED1–LED14: activity, module power, E18
RUN/NWK, fans); `hardware/PINOUT.md` says what each shows.

## Printing

Printers: a Creality K1C (linear rails, BTT electronics; usually PA12+CF15 on FR4 with
Magigoo PA) and a Siboor Voron Trident AWD 300. Material for the transparent inserts is
open: ask.

## House rules that apply here

- No Python anywhere in the project, so no CadQuery or Python build scripts. Fusion 360
  is the source; OpenSCAD is fine for generated parts.
- Commit STLs, the updated `.f3d` and a fresh STEP export together, to branch `v2`, and
  check the push landed.

## To ask before starting

- What is wrong with the hinges, and which door(s)?
- Which LEDs should light which door, and should the inserts show individual LEDs or one
  even glow?
- Insert material and printer, and whether the existing light guides and covers have
  been printed and tried.
