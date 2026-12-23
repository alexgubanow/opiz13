# OPiZ13 v2: status and handoff

Where the rewrite stands, for picking the work up in a new session. Read this first,
then the plan doc and the READMEs it points to. Last updated 2026-12-12.

## Where things are

- **Repo:** github.com/alexgubanow/opiz13. Branch **`v2`** has all the rewrite work and is
  where new work goes; `main` is the bring-up merge (178fbb8); `v2-bringup` is the
  bring-up branch, merged.
- **Plan doc:** "OPiZ13 v2 — rewrite plan", https://claude.ai/artifact/A3cxsFA7GbFV4GCKP2rBnu.
  Goal, architecture, milestones M0–M6, labs, open decisions, and the bodge manual with
  per-board progress.
- **Hardware truth:** `hardware/PINOUT.md` (every pin, checked against the schematic and
  the PCB file), `hardware/pcb/` (schematic PDF, EasyEDA Pro project `.epro`; its `.epcb`
  lists every component, pad net and track, the way to settle a wiring question).
- **Board rework:** `bringup/BODGES.md`, eight steps, with checks.
- **Case:** `hardware/case/BRIEF.md`, the brief for the door hinge redesign and the lit door
  inserts (worked on in its own session).

## House rules

- C and C++ only, never Python, anywhere: tools, scripts, build steps. C++20, CMake +
  Ninja presets, clang; `make` / `sudo make install` front every build.
- Kernel drivers are GPL-2.0-only and may start from upstream driver code; upstream
  drivers stay the labs' answer key, never copied out of tree as a shortcut.
- Check every pin and bus setting against the schematic, the PCB file and the existing
  code before changing it. The board has net and designator crossovers (below).
- Power before bus: the 3V3 rail is off at boot, and lines to the face board stay low
  until it is up.
- Board rework cuts traces; it never lifts legs or pads.
- Commit and push to `v2`, then check `git show --stat` and that the push landed before
  saying it did.

## Hardware state

- **Board 1:** fully brought up. All bodges done, E18 flashed with the patched Z-Stack
  ZNP and scanning.
- **Boards 2–4:** to do. Steps 1 and 2 now use the C13 footprint (tested, the official
  method, photo in `bringup/photos/`).
- **Open:** no flyback diodes across the fan connectors CN12/CN13; waiting on which diodes
  are on hand (1N4148, 1N400x or a small Schottky, cathode to 5 V).
- **Crossovers found:** the fans' device-tree nodes came out reversed after U-Boot applied
  the overlay, so drivers number children by `reg`, never node order. Buzzer nets and
  parts cross: net BUZZ1 (PC10) drives part BUZZER2, BUZZ2 (PC7) drives BUZZER1.
- **Buzzer 2 is very loud:** normal sounds play on buzzer 1 only (`opiz13-chime buzzers 1`);
  the overheat alarm always uses both.
- **Camera banding on the OLED** came from a flickering room lamp, not the panel. Panel
  timing stays at the bring-up values 0x80 / 0xf1.

## Software

| Part | Where | State |
| --- | --- | --- |
| OLED driver `opiz13-oled` (DRM, SH1106, console) | `kernel/drivers/opiz13-oled` | works; live `panel_clock` / `panel_precharge` in sysfs |
| Fan driver `opiz13-fan` (hardware or soft PWM, curves, hwmon) | `kernel/drivers/opiz13-fan` | works on soft PWM; hardware PWM mode (`pwms`) written, not yet built or tried; curves to retune at 25 kHz |
| H616 PWM driver `opiz13-pwm` (fans at 25 kHz on PH0/PH1, bodge 9) | `kernel/drivers/opiz13-pwm` | written against the H616 register map, not yet built or tried |
| Tone driver `opiz13-tone` (buzzers as EV_SND beepers) | `kernel/drivers/opiz13-tone` | works |
| 595 driver `opiz13-595` (gpiochip, gate/latch, rail hold) | `kernel/drivers/opiz13-595` | written, not yet built or tried on the board |
| LED driver `leds-opiz13` (WS2816B chain as LEDs with multicolor-style colour files) | `kernel/drivers/opiz13-595` | written, not yet built or tried on the board (first build hit the missing multicolor class; moved to the plain LED class) |
| Board overlay (rail, OLED, fans, buzzers, 595 + LEDs, PWM block, UART0 off) | `kernel/dts/opiz13.dts` | works; the PWM node, fans on `pwms` and UART0 off not yet tried; needs `console=display` |
| Dashboard `opiz13d` (ENV/SYS/NET, 5 Hz, pages every 8 s) | `daemon/` | works; sensor power now via the `opiz13-595` lines, not yet tried on the board |
| Dashboard modes: service (`opiz13d.service`) or console (tty1 login screen, `opiz13-console.conf`) | `daemon/` | works; the two now conflict in systemd (only one runs), not yet confirmed on the board; fix for stale pixels on the right edge not yet confirmed |
| Fan curve editor `opiz13-fancurve` | `daemon/tools/fancurve.cpp` | works; clone/shift and frequency keys not yet confirmed |
| Sounds `opiz13-chime` (tunes, library, demo/use/list) | `daemon/tools/chime.cpp`, `daemon/sounds/` | works; picks so far: boot = morse-r |
| Status LEDs `opiz13-leds` (each LED shows its domain, max 120; service) | `daemon/tools/leds.cpp`, `daemon/opiz13-leds.service` | written, `--status` tried off the board only; needs the 595 `outputs` file (driver change, not yet built) |
| Console logon/logoff/err sounds (PAM) and the overheat alarm service | `daemon/README.md` | set-up steps written, not yet confirmed on the board |
| Console fonts (6×8 PSF default), kernel config for the image | `image/` | works with setfont; FONT_6x8 built-in needs the image kernel |
| Bring-up tools `opiz13-bench`, `opiz13-ccflash` | `bringup/` | done |

Install steps for each part are in `kernel/README.md`, `daemon/README.md` and
`bringup/README.md`.

## Next

1. **LED chain on the board:** build `kernel/drivers/opiz13-595`, load the new
   overlay, run the checks in `kernel/README.md` (rail hold and release, LED places
   and colour order, steady LEDs through OLED traffic, opiz13d sensors on the new
   lines, rmmod leaves everything dark).
2. **`opiz13-pwr`** for the 3V3 rail (now the generic fixed regulator), then the
   answer-key overlay on upstream drivers (milestone M1).
3. **Daemon:** QR page to the labs site, plugin API (M4).
4. **Image (M3):** 4-partition card, reference/playground selector, `opiz13-mode`,
   per-user accounts with audited sudo, CI-built `.img.xz`.
5. **Labs and going public (M5)**, then the **3270 console (M6)**.

## Resuming

Start the new session with: "Continue OPiZ13 v2 from STATUS.md in alexgubanow/opiz13
(branch v2); next up: …". Update this file when a part changes state.
