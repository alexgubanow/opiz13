# Bench bring-up

Userspace tests for the face board after the bodges ([BODGES.md](BODGES.md)), before any
driver exists.
Run them on the Orange Pi itself.

## Setup

1. Flash Armbian Debian 13 (trixie) Minimal for the Orange Pi Zero 2, boot on Ethernet, SSH in.
2. Install the tools:

   ```sh
   sudo apt update
   sudo apt install clang cmake ninja-build gpiod i2c-tools picocom
   ```

3. Install the overlays and reboot:

   ```sh
   sudo armbian-add-overlay overlays/opiz13-bench-spi1.dts
   sudo armbian-add-overlay overlays/opiz13-bench-i2c3.dts    # for `sensors`
   sudo armbian-add-overlay overlays/opiz13-bench-uart5.dts   # UART5: E18 and the CN8 debug UART
   sudo reboot
   ```

4. Build and install the tools with Clang (C++20, no libraries: it uses the kernel's GPIO v2 and spidev
   interfaces directly):

   ```sh
   make && sudo make install
   ```

5. Check: `ls /dev/spidev*` should show an `N.0` and `N.1` pair, and
   `sudo opiz13-bench info` should find both the gpiochip and the SPI bus.

The SPI1 overlay leaves MISO (PH8) out of SPI so the button can use it. Header pin 24
(PH9) is SPI1 **CS1**, so the OLED is `/dev/spidevN.1`. The 595 + LED chain is on CS0
(`/dev/spidevN.0`), which isn't routed to any pin: `opiz13-bench` drives MR# (PC6) and
the latch (PC15) itself.

## Tests

Run each with `sudo opiz13-bench <command>`.

| # | Command | Pass when |
| --- | --- | --- |
| 1 | (meter) | the step 1 meter table in BODGES.md; after boot pin 16 at 5 V, pins 9 and 10 low |
| 2 | `modules` | each step lights only the named module power LED |
| 3 | `leds walk`, then `leds rainbow` | one LED at a time, in order WIFI → RAM; then a rainbow |
| 3a | `scope` | at 595 pin 9: 5 V pulses, short for 0 and about twice as long for 1 |
| 4 | `gate` | LEDs stay blue and steady through 5 s of OLED and 595 traffic |
| 5 | `e18 ping` | E18 boot output shown; with Z-Stack ZNP firmware it answers ping and reports its version |
| 5a | `e18 check` | after the '1G08 bodge: silent while switched off (plus 3V3_E18 ~0 V on the meter), boots and answers when on |
| 6 | `button` | one rising and one falling edge per press, or a short burst if it bounces |
| 7 | `buzz 1`, `buzz 2` | tells active from passive (the tool says which sound means what) |
| 8 | `fan 1 on`, `fan 1 off 10`, same for 2 | fan and its indicator LED follow the gate |
| 9 | `oled` | step 0 (forced all-on), full white, border + X, checkerboard, inversion, contrast sweep. The panel is an SH1106 in SPI mode 0; clean up to 38 MHz, tears at 42 MHz, default 32 MHz |
| 9a | `oledfps --oled-hz N` | find the fastest clock: raise N until the sweeping bar tears, then back off |
| 10 | `sensors` | BMP280 temperature and pressure, CCS811 eCO2/TVOC, CPU temperatures, once a second |

Every command except `info` ends by switching everything off: LEDs dark, 595 cleared
(modules unpowered), OLED off, fans and buzzers off, 3V3 rail off. Ctrl-C ends a command
early and still does that. Add `--keep` to leave things as they are.

`sensors` needs the second overlay and the `i2c-dev` module: `sudo modprobe i2c-dev`
(add `i2c-dev` to `/etc/modules` to keep it).

If the colours come out swapped, try `--order RGB` (or another order) and note which one
the WS2816B uses. `--speed` changes the SPI clock if the timing needs adjusting:
the controller may round 3.2 MHz down, so check the real bit period on the scope.

After `modules` or `e18`, `i2cdetect -y 3` (with the second overlay) should show the
BMP280 at 0x76/0x77 and the CCS811 at 0x5a/0x5b while their power is on.

## Known gaps

- The 595 latch (PC15) floats whenever no program holds it. A stray rising edge would
  latch the cleared shift register and switch all modules off. Fine for the bench; the
  real overlay will hold it low.
- After the tool exits the GPIO lines are released. They usually keep their last (off)
  state, but nothing holds them there.

## Pins low from boot

The boot ROM and U-Boot leave some PC-bank pins in odd states (fan 1 runs from power-on
until the first test). `boot/pins-low.cmd` drives every face board control line low from
U-Boot's boot script, about a second after power-on:

```sh
sudo cp /boot/boot.cmd /boot/boot.cmd.orig
cat boot/pins-low.cmd /boot/boot.cmd.orig | sudo tee /boot/boot.cmd >/dev/null
sudo mkimage -C none -A arm -T script -d /boot/boot.cmd /boot/boot.scr
sudo reboot
```

`mkimage` is in the `u-boot-tools` package. Armbian can overwrite `boot.cmd` when its
board package updates; redo these steps if the fan starts running from boot again. If a
line fails with "unknown command", this U-Boot was built without the `gpio` command.

Before U-Boot's script runs, the pins belong to the boot ROM; nothing short of a custom
U-Boot changes that first second. Once the real drivers exist, they claim the pins and set
them at probe.

## UART5 and the E18

UART5 is the E18's UART and also a debug UART on CN8, so it stays enabled. Its activity
LED (via U4) belongs on TX: lift U4 pin 2 off UART5_RX and wire it to UART5_TX, and the
LED idles dark and blinks on every byte sent. On RX it stays lit whenever nothing drives
the line.

TX idles high from the Orange Pi's own 3.3 V and feeds the E18's RX pin, so a
switched-off E18 runs from it (and Q1's body diode passes it on to the face board 3V3
rail). Fix: a SN74LVC1G08 (partial power-down / Ioff, 5.5 V-tolerant inputs) powered
from 3V3_E18 in the TX line to the E18: cut the trace after the CN8/U4 tap, A = UART5_TX,
B = VCC, Y = E18 RX, 100 nF on VCC. Unpowered, the gate blocks both ways; powered, it
passes TX straight through.

## Flashing the E18 (opiz13-ccflash)

The CC2530 has no ROM bootloader, so new firmware goes in through its debug pins.
`opiz13-ccflash` bit-bangs the debug protocol (TI SWRA410) from the Orange Pi. Three
temporary wires, to the header pin or, with the face board on (the header sits under it),
to a face-board point on the same net:

| E18 pin | CC2530 | Header | Line it borrows | Face-board point |
| --- | --- | --- | --- | --- |
| 3 | P2.2, DC (debug clock) | 15 | PC8, OLED DC | OLED connector pin 6 |
| 4 | P2.1, DD (debug data) | 21 | PH8, button (10k pull-down) | CN7 pin 2 (MISO) |
| 24 | RESET_N | 18 | PC14, OLED reset | R19 pad 1 (E18 side) to OLED connector pin 5 |

```sh
sudo ./opiz13-ccflash id                  # chip ID 0xA5 = CC2530, debug lock, IEEE address
sudo ./opiz13-ccflash read ebyte.bin      # back up Ebyte's firmware first
sudo ./opiz13-ccflash write image.hex     # chip erase, program, verify
sudo ./opiz13-ccflash write ebyte.bin     # restore the backup
```

It works with either overlay set:

- **Board overlay** (`kernel/dts/opiz13.dts`, our drivers loaded, no overlay change):
  it powers the E18 through the 595 driver's `E18_PWRON` line, which also holds the 3V3
  rail, then unbinds the OLED driver to free the DC and reset lines, and pulls the
  three lines low before the wires are used. It pauses there, and again before
  switching the E18 off, for wires on plugs. Wires soldered to the face-board points
  are live from boot: the OLED drives DC and reset into the unpowered E18 through
  them (LED5 glows), so flash straight after boot and remove them after the check.
  Stop the dashboard login screen first if it runs (`sudo systemctl stop getty@tty1`):
  it holds the MISO line for the button.
- **Bench overlay** (`opiz13-bench-spi1.dts`): it drives the rail and the 595 itself,
  switches both off at the end and releases the three lines as inputs. The wires may be
  fitted before power-on; `opiz13-bench e18 ...` drives PC14 low while the E18 is off
  and high once it's on, so the reset wire can stay fitted.

`opiz13-bench e18`, `e18 ping`, `e18 scan` and `e18 check` power the E18 the same
way: through `E18_PWRON` with the board overlay, through the 595 by hand with the
bench overlay.

Standard CC2530 Z-Stack ZNP images use UART0 on P0.2 (RX) / P0.3 (TX), module pins
21 / 20. The face board wires the E18's P1.4 / P1.5 (pins 11 / 10), where Ebyte's
firmware talks. `patch-e18` moves the image's UART there instead (USART0 location 2),
so the board needs no change:

```sh
# Koenkk Z-Stack-firmware: coordinator/Z-Stack_Home_1.2/bin/default/CC2530_DEFAULT_20211115.zip
unzip CC2530_DEFAULT_20211115.zip
opiz13-ccflash patch-e18 CC2530ZNP-Prod.hex znp-e18.bin
sudo opiz13-ccflash write znp-e18.bin
sudo opiz13-bench e18 ping
```

The patch changes 4 bytes in each of the image's two UART init routines, and 2 bytes
at boot that read P2.0 (E18 pin 5, unconnected, pulled high) to choose SPI over UART:
it now always picks UART (see `patch_uart`). It also points the application's reset vector
at a 23-byte stub that routes radio signals to the E18 LEDs before Z-Stack starts:
LED6 RUN = synthesizer lock (radio up), LED7 NWK = frames on air (see `patch_leds`).
Pick other signals with `--run` / `--nwk`; `radioleds` tries them live through the debug
port first. Use the .hex from the zip: its .bin is not a flat flash image.

## Fan 1 always on

The fan stage is an AP2302B low-side MOSFET, gate on PC5 (header 13) with R6 10k to GND,
fan on CN12, LED3 + R7 from 5 V to the drain. Narrow it down:

1. `sudo opiz13-bench --keep fan 1 off 30`, then measure the gate (Q6 gate or
   header 13) against GND.
2. Gate near 0 V but the fan still runs: the MOSFET is shorted drain to source, there's a
   solder bridge on Q6 or CN12, or the fan is plugged across 5 V and GND instead of CN12.
   Does LED3 light too? Lit means the drain is pulled low, so it's Q6 or a bridge on it.
   Dark means the fan gets its ground some other way: check the CN12 wiring.
3. Gate high while the tool holds it low: something else drives PC5. Check
   `sudo cat /sys/kernel/debug/pinctrl/300b000.pinctrl/pinmux-pins | grep -i 'PC5'`
   and `sudo gpioinfo gpiochip1 | grep 'line  69'`.
4. Fan off with the face board unplugged from the header but still on 5 V? Then it's
   the face board.
