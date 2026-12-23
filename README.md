# OPiZ13

A miniature IBM z13 mainframe built around an Orange Pi Zero 2 (Allwinner H616):
a 3D-printed z13-style frame with opening doors, a custom front-panel ("face board")
PCB, and the software that drives it. Version 2 turns the box into a learning platform:
flash an SD card, SSH in, and work up the Linux stack from sysfs to device trees,
kernel drivers and a userspace daemon.

> **Status:** v2 in progress on the `v2` branch. The hardware is brought up and checked
> (`bringup/`); drivers for the display, PWM, fans, buzzers, 595 and status LEDs exist, the
> dashboard runs; image and labs come next. Where each part stands: [`STATUS.md`](STATUS.md).

<p align="center">
  <img src="docs/opiz13_open_stack.jpg" width="420" alt="Two OPiZ13 units with doors open, showing the face board">
  <img src="docs/opiz13_closed.jpg" width="420" alt="OPiZ13 with doors closed">
</p>

The face board is laid out like a mainframe service panel: MEMORY, BMP280, CCS811, COOLING,
E18-MS1 (Zigbee), WIRED, WIRELESS, PWR UNIT and EXP UNIT sections, each with its own
status LEDs, plus an SPI OLED and two USB ports behind the doors.

## Repository layout

| Path | Contents |
|------|----------|
| `hardware/pcb/` | Face board: schematic PDF, Gerbers, EasyEDA Pro source |
| `hardware/case/` | Case: `stl/` ready to print, `cad/` STEP and Fusion 360 sources |
| `hardware/PINOUT.md` | Every pin, bus and signal the software uses |
| `bringup/` | `opiz13-bench` and `opiz13-ccflash` (C++), bench overlays, [bodge manual](bringup/BODGES.md) |
| `kernel/` | Our drivers (`opiz13-oled`, `opiz13-pwm`, `opiz13-fan`, `opiz13-tone`, `opiz13-595` + `leds-opiz13`) and the board overlay |
| `daemon/` | `opiz13d` (OLED dashboard), `opiz13-leds` (status LEDs), `opiz13-fancurve`, `opiz13-chime` (C++) |
| `image/` | Armbian build config for the SD card image, console fonts for the OLED |
| `labs/archaeology/` | The v1 kernel module, frozen: its bugs become "find the bug" labs |
| `docs/` | Photos |

Coming with the next milestones: the other drivers, `lib/`, `selector/` (boot menu),
`provision/`, and the rest of `labs/`.

## On the box: what is what

Three layers, each built from its own folder:

| Layer | What | Built from | Set up with |
| --- | --- | --- | --- |
| Overlays | tell the kernel what is on the face board, and which driver binds it | `kernel/dts/opiz13.dts` (+ two from `bringup/overlays/`) | `armbian-add-overlay`, reboot |
| Kernel modules | `opiz13-oled` (display), `opiz13-pwm` (H616 PWM) + `opiz13-fan`, `opiz13-tone` (buzzers), `opiz13-595` (module power switches) + `leds-opiz13` (status LEDs) | `kernel/drivers/*` | `make && sudo make install` |
| Programs | `opiz13d` (dashboard: service mode or console mode on tty1, never both), `opiz13-leds` (status LEDs, always on), `opiz13-fancurve`, `opiz13-chime` | `daemon/` | `make && sudo make install`, systemd units |

The bring-up tools in `bringup/` (`opiz13-bench`, `opiz13-ccflash`) are a fourth thing:
they drive the hardware directly, with their own SPI overlay in place of the board
overlay, so they don't run alongside the drivers.

Setup and "what to redo after a `git pull`": [`kernel/README.md`](kernel/README.md#setting-up-the-box),
then [`daemon/README.md`](daemon/README.md).

## Face board

Designed in EasyEDA Pro, files in `hardware/pcb/`:

| File | Use |
|------|-----|
| `schematic_OPIzero2_z_1.pdf` | Schematic, readable on GitHub |
| `gerber_OPIzero2_z_1.zip` | Gerbers + drill files, upload as-is to JLCPCB or similar |
| `opiz13_faceboard.epro` | EasyEDA Pro project (File → Open → EasyEDA Pro project) |

What's on it:

- **Status LEDs:** 10 × WS2816B-2121 (16-bit RGB) in one chain: WIFI, ZBEE, BT, ETH, E18,
  CCS811, BMP280, SD, FLASH, RAM. Fed from the 74AHCT595's Q7S over SPI1.
- **Power:** JW5026 buck converter 5 V → 3.3 V for the face board, enabled by `3V3EN`
  (off at boot).
- **Fans:** two outputs switched by AP2302B MOSFETs.
- **Buzzers:** two passive buzzers on S8050 drivers.
- **74AHCT595:** power switches for an Ebyte E18-MS1 Zigbee module (UART5), a BMP280
  module and a CCS811 (CJMCU-811) module (both I2C3).
- **OLED:** 1.3" 128×64 SH1106 on SPI1.
- **Activity LEDs:** 74LVC1G240 buffers light LEDs on SPI1 clock, UART5 TX and I2C3 clock.
- **USB:** two ports with USBLC6-2SC6 ESD protection.

Each unit needs the rework in [`bringup/BODGES.md`](bringup/BODGES.md) (eight steps,
including flashing the E18 with Z-Stack). Pins and signals: [`hardware/PINOUT.md`](hardware/PINOUT.md).

## Case

| File | Part | Qty |
|------|------|-----|
| `z13_box.stl` | Main frame | 1 |
| `backplate.stl` | Back plate | 1 |
| `doorL.stl`, `doorR.stl` | Front doors | 1 each |
| `light_coverL.stl`, `light_coverR.stl` | Light covers | 1 each |
| `light_guideL.stl`, `light_guideR.stl` | Light guides | 1 each |

Print settings: TODO (material, colours, light guides in clear/translucent?).
Hardware: TODO (door hinges/pins, screws, magnets).

## License

Software is MIT; the v1 kernel module in `labs/archaeology/` keeps its dual MIT/GPL
(see `LICENSE`). TODO: licence for the case and PCB (plan: CERN-OHL-P).
