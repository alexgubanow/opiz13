# OPiZ13

A miniature IBM z13 mainframe built around an Orange Pi Zero 2 (Allwinner H616).
It has a 3D-printed z13-style frame with opening doors, a custom front-panel ("face board")
extension PCB, and a Linux kernel driver for that board.

> **Status:** work in progress. Sections marked TODO are being filled in.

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
| `driver/` | Linux kernel module for the face board, plus build files |
| `pcb/` | Face board: schematic PDF, Gerbers, EasyEDA Pro source |
| `case/stl/` | Ready-to-print case parts |
| `case/cad/` | Editable case sources: STEP (any CAD) and Fusion 360 `.f3d` |
| `docs/` | Photos and assembly notes |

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

## Face board

Designed in EasyEDA Pro. Files in `pcb/`:

| File | Use |
|------|-----|
| `schematic_OPIzero2_z_1.pdf` | Schematic, readable on GitHub |
| `gerber_OPIzero2_z_1.zip` | Gerbers + drill files, upload as-is to JLCPCB or similar |
| `opiz13_faceboard.epro` | EasyEDA Pro project (open with File → Open → EasyEDA Pro project) |

What's on it (from the schematic):

- **Status LEDs:** 10 × WS2816B-2121 addressable LEDs, one chain on `WS_DI`, labelled
  WIFI, ZBEE, BT, ETH, E18, CCS811, BMP280, SD, FLASH, RAM.
- **Power:** JW5026 buck converter 5 V → 3.3 V, enabled by `3V3EN`.
- **Fans:** two fan outputs switched by AP2302B MOSFETs.
- **Buzzers:** two.
- **Expansion via 74HC595:** power/reset control for an Ebyte E18-MS1 Zigbee module (on UART5),
  a BMP280/BME680 and a CCS811 (CJMCU-811) air sensor (on I2C3).
- **OLED:** SPI display header.
- **USB:** two USB ports with USBLC6-2SC6 ESD protection.

TODO: BOM / pick-and-place CSV, assembly notes, which OLED and fans are used.

The driver uses these signals (`driver/src/gpio.h`):

| Signal | SoC pin | Function |
|--------|---------|----------|
| `_3V3EN` | PC9 | Switches 3.3 V power to the face board |
| `WS_DI` | PC6 | WS2812 addressable LED data |
| `FAN1`, `FAN2` | PC5, PC11 | Fan control |
| `_595_CS` | PC15 | 74HC595 shift register latch (SPI1) |
| `BUZZ1`, `BUZZ2` | PC10, PC7 | Buzzers |
| `OLED_RST`, `OLED_DC` | PC14, PC8 | SPI OLED display reset / data-command |
| `SPI1_CS` | CE_1 | SPI1 chip select |

TODO: schematic, BOM, and which OLED/LEDs/fans are fitted.

## Driver

Out-of-tree kernel module `opiz13.ko`. It creates a character device (major 100) that
user space controls via `ioctl`. It maps the H616 GPIO registers directly
(`0x0300B000`, `0x07022000` for port L).

Implemented ioctls (`driver/src/opiz13.h`):

| ioctl | Argument | Effect |
|-------|----------|--------|
| `SWITCH_3v3_PWR` | `unsigned char` (0/1) | Face board 3.3 V power off/on |

TODO: LEDs, fans, buzzer, shift register and OLED are defined but not yet exposed.

### Build and install

On the Orange Pi, with kernel headers for the running kernel installed:

```sh
cd driver
make opiz13_drv     # builds into ../bld
sudo make install   # modules_install + depmod
sudo modprobe opiz13
```

TODO: `test/` has a makefile for a user-space test program (`drv_test`) but no
sources yet. Also TODO: device node name/udev rule, autoload at boot.

## License

The driver is dual MIT/GPL (`MODULE_LICENSE` in `opiz13_main.c`; see `LICENSE`).
TODO: licence for the case and PCB (e.g. CERN-OHL-P / CC BY-SA).
