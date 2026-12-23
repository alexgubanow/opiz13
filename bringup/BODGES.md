# OPiZ13 face board: bodge manual

Seven bodges per unit (six on the face board, one on the Orange Pi), then the E18
firmware flash, then the fans onto hardware PWM (step 9), done in this order: later steps rely on earlier ones (step 2 needs the
595 on 5 V, step 5 taps the same TX point as step 4). After each step, run its check
with `opiz13-bench` (see [README.md](README.md)) before moving on. Pin numbers are from
schematic OPIzero2_z_1 rev 1.0 ([`hardware/pcb/schematic_OPIzero2_z_1.pdf`](../hardware/pcb/schematic_OPIzero2_z_1.pdf); pin map in [`hardware/PINOUT.md`](../hardware/PINOUT.md)).

Rework is done by cutting traces, at the pin wherever the step says so, never by lifting
pins or pads.

**Parts per board:** 1× SN74LVC1G08 (SOT-23-5), 2× 100 nF (one can be C13, removed in step 1), 1× 10k, 2× 24k (Orange Pi,
step 7), 1× push button with a 2-pin plug for the RST connector, thin wire (30 AWG),
Kapton tape, glue for the dead-bugged gate, 2× DS32W Schottky (step 9). Step 8 needs
three temporary wires; step 9 two permanent ones.
Spares: SN74LVC1G240 for U3/U4/U5.

## Pinouts you will need

| Part | Pins |
| --- | --- |
| 74AHCT595 (16-pin) | 1 Q1 · 2 Q2 · 3 Q3 · 4 Q4 · 5 Q5 · 6 Q6 · 7 Q7 · 8 GND · 9 Q7S · 10 MR# · 11 SHCP · 12 STCP · 13 OE# · 14 DS · 15 Q0 · 16 VCC |
| SN74LVC1G240 (U4, SOT-23-5) | 1 OE# (GND) · 2 A · 3 GND · 4 Y · 5 VCC |
| SN74LVC1G08 (SOT-23-5) | 1 A · 2 B · 3 GND · 4 Y · 5 VCC (check your reel's datasheet) |
| E18-MS1 | 1 GND · 2 VCC (3V3_E18) · 3 P2.2 debug clock · 4 P2.1 debug data · 10 P1.5 = its TX (UART5_RX) · 11 P1.4 = its RX (UART5_TX) · 12 P1.3 LED6 RUN · 13 P1.2 LED7 NWK · 24 RESET |
| BMP280 module header | 1 VCC (3V3_BMP280) · 2 GND · 3 SCL · 4 SDA · 5 CSB · 6 SDO |
| Orange Pi header | 1, 17 Pi 3.3 V (unused by the board) · 2, 4 5 V · 8 UART5_TX · 10 UART5_RX · 11 PC6 · 15 PC8 · 18 PC14 · 21 SPI1 MISO (PH8) |

## 1. 595 onto 5 V

Why: the 74AHCT595 is specified for 4.5–5.5 V only, and it sits on 3V3. At 5 V its TTL
inputs still read the 3.3 V SPI lines, and Q7S comes out at 5 V for step 2.

The work sits around C13, the 595's 3V3 decoupling capacitor. On the board, C13's 3V3
pad, a via beside it, pin 10 (MR#) and pin 16 (VCC) form one small node, fed from the
3V3 net by a single diagonal track. Cut free, that node becomes MR# for step 2, and
C13's footprint carries both new parts. It is also the hub for every wire of steps 1
and 2 that touches MR# or the new 5 V feed, and no leg is lifted.

![Steps 1 and 2 done: all wires meet at the C13 footprint, next to U1](photos/bodges-1-2-c13.jpg)

1. Cut the trace from **595 pin 16 (VCC)** right at the pin.
2. Cut the diagonal 3V3 track that leaves the via next to C13, running away from the
   595, just past the via. Now C13's 3V3 pad, the via and pin 10 connect to nothing
   else.
3. Remove C13 and solder a **10k** in its place. It runs from C13's GND pad (the one on
   the 595 side) to the cut-free node: MR#'s pull-down for step 2, so the LED gate stays
   shut at boot.
4. Stand a **100 nF** upright on the 10k's GND-pad end (the removed C13 will do). Wire
   5 V from C10's 5 V pad to the top of the 100 nF, and on from there to pin 16: the
   capacitor decouples the 595's new 5 V supply.
5. Cut the trace from **595 pin 2 (Q2, E18_RST)** right at the pin, so Q2 drives nothing.
   At 5 V it would overdrive the CC2530's 3.3 V RESET pin; R19 keeps RESET pulled up,
   and the driver resets the E18 by power-cycling it.

Check, power off, with a meter:

| Measure | Expect | If not |
| --- | --- | --- |
| pin 10 ↔ any 3V3 point | open | the diagonal track isn't fully cut |
| pin 10 ↔ GND | about 10k | the 10k isn't seated |
| pin 16 ↔ pin 10 | open | pin 16 isn't cut at the pin: 5 V would hold MR# high |
| pin 16 ↔ 5 V | 0 Ω | the wire joint |
| pin 16 ↔ GND | not 0 Ω | a short at the 100 nF joint |

Then power on: pin 16 reads 5 V, and `sudo opiz13-bench modules` lights LED5, LED11,
LED12 one at a time.

## 2. Status LEDs from the 595's Q7S

Why: hardware timing for the WS2816B chain with no interrupts disabled, at 5 V levels.
Q7S repeats the SPI1 MOSI stream 8 clocks late; MR# held low keeps it quiet so OLED
traffic never reaches the LEDs.

1. Cut the WS_DI trace between header pin 11 and the first LED (LED_WIFI DI). Check
   with a meter that they no longer connect.
2. Wire 595 pin 9 (Q7S) to LED_WIFI DI.
3. Wire the MR# node from step 1 to **header pin 11 (PC6)**. C13's former 3V3 pad is the
   easy spot. The 10k from step 1 holds MR# low until the driver opens the gate.

Check: pin 10 ↔ header pin 11 reads 0 Ω. `leds walk` lights one LED at a time in order
WIFI → RAM. `gate` keeps them steady through 5 s of OLED and 595 traffic. Optional:
`scope` at pin 9 shows clean 5 V pulses.

## 3. Button on SPI1 MISO

Why: the board has no input to the CPU. Nothing on the board uses MISO (the OLED and
the 595 only listen), so header pin 21 (PH8) is free. Gives the interrupt lab and a
boot-mode key.

1. Wire CN7 pin 2 (SPI1 MISO) to RST connector pin 2 (it already has R13, 10k to GND).
2. Wire RST connector pin 1 to header pin 17 (the Pi's own 3.3 V, so the button works
   with the face board rail off).
3. Plug the button into the RST connector.

Check: `button` shows one rise and one fall per press (a short burst = bounce, fine).

## 4. UART activity LED onto TX

Why: U4 inverts UART5_RX onto LED9. RX floats low when nothing drives it, so LED9
stayed lit. TX idles high, so on TX the LED is dark at idle and blinks on every byte
the Pi sends, CN8 debug output included.

1. Cut the trace from **U4 pin 2 (A)** to UART5_RX, right at the pin. It is the middle
   pin and both neighbours are GND, so keep the cut clear of them. The far side stays
   on UART5_RX.
2. Wire pin 2 to **header pin 8 (UART5_TX)**. Use header pin 8, not CN8: it is certainly
   on the Pi side of the cut in step 5.

Check: power off first. U4 pin 2 beeps to header pin 8 and does **not** beep to header
pin 10. Then, with the UART5 overlay loaded and `sudo opiz13-bench --keep 595 0x00`
(rail on, E18 and sensors off), header pin 8 reads 3.3 V and LED9 is dark;
`echo hello | sudo tee /dev/ttyS1` makes it blink. Keep the E18 off for this: switched
on, it answers on RX and an LED still wired to RX blinks too.

## 5. Isolate the E18's RX with a SN74LVC1G08

Why: UART5 TX idles high from the Pi's own 3.3 V and back-powers a switched-off E18
through its RX pin (and the 3V3 rail through Q1's body diode). The '1G08 has partial
power-down (Ioff) and 5.5 V-tolerant inputs: unpowered it blocks both ways, powered it
passes TX through.

1. Cut the UART5_TX trace right at E18 pin 11. Check with a meter: pin 11 must no
   longer connect to header pin 8.
2. Glue the '1G08 upside down next to the E18 and wire it:
   - 5 VCC → 3V3_E18 (E18 pin 2), with 100 nF from pin 5 to pin 3 at the chip.
   - 3 GND → E18 pin 1.
   - 1 A → header pin 8 (UART5_TX, same point as step 4).
   - 2 B → pin 5 (tied high, so the gate is a plain buffer).
   - 4 Y → E18 pin 11.

Check: with the UART5 overlay loaded, `sudo opiz13-bench e18 check`. Switched
off, the E18 must not answer AT, LED5 stays dark and 3V3_E18 reads about 0 V (the tool
pauses for the meter). Switched on, it prints `No network` at boot and answers AT. This
check needs Ebyte's firmware: after step 8, use `e18 ping` instead.

## 6. BMP280 module orientation

Why: a module fitted mirrored puts its pins on the wrong header pads: the BMP280 never
answers, and it can hold the whole I2C3 bus low (every scan crawls, the CCS811
disappears too). CSB and SDO stay unconnected as in the schematic: with the module the
right way round it answers on I2C (verified on board 1).

1. Check the module's silkscreen against the header: 1 VCC, 2 GND, 3 SCL, 4 SDA, 5 CSB, 6 SDO.
2. If it is mirrored, desolder it and refit it the right way round. No jumpers needed.

Check: `--keep 595 0x18` then `sudo i2cdetect -y 1` answers fast with 0x5a and 0x77
(or 0x76). `sensors` prints temperature, pressure, eCO2 and TVOC.

## 7. Orange Pi: weaken the I2C3 pull-ups (R151, R152 to 24k)

Why: the Orange Pi Zero 2 has its own pull-ups on header pins 3 and 5 (I2C3), always on.
With the modules switched off they held the bus at about 2.2 V and fed the BMP280
module through its pull-ups, so 3V3_BMP280 sat at 2.2 V and LED11 glowed. The H616
pins have no pull enabled (checked in pinconf), so it is these resistors.

1. On the **Orange Pi**, not the face board: replace **R151 and R152** with **24k**,
   next to header pin 1. Removed outright, the bus floats while both sensors are off
   and LED10 (I2C activity) glows; 24k holds it high and the sensors still work
   (checked on board 1).

Check: with all modules off (`--keep 595 0x00`), SDA and SCL read about 3.3 V and LED10
(I2C activity) is dark. `sensors` still reads both modules.

## 8. E18 firmware: Z-Stack ZNP coordinator

Why: Ebyte's firmware is debug-locked and has no usable host protocol. Z-Stack ZNP
turns the E18 into a Zigbee coordinator the Pi drives over UART5 (TI MT protocol). The
CC2530 has no ROM bootloader, so the first flash goes through its debug pins. Erasing
destroys Ebyte's firmware for good; the lock means it can't be backed up.

On a box running the board overlay (our drivers, as for boards 2–4 on the same Orange
Pi), no overlay change is needed: `opiz13-ccflash` powers the E18 through the 595
driver and frees the OLED's DC and reset lines from the OLED driver while it works.
The Pi header sits under the face board, so the wires go to points on the face board
on the same nets:

| E18 | Signal | Solder to | Net (header pin) |
| --- | --- | --- | --- |
| pin 3 (P2.2) | DC, debug clock | OLED connector pin 6 | OLED_DC (15, PC8) |
| pin 4 (P2.1) | DD, debug data | CN7 pin 2 (MISO) | SPI1_MISO (21, PH8; bodge 3 puts the button here) |
| pin 24, via R19 pad 1 | RESET | OLED connector pin 5 | OLED_RST (18, PC14) |

R19 is the RESET pull-up: pad 1 is E18_RST (it beeps to E18 pin 24), pad 2 is 3V3_E18.
The wire goes on pad 1; on pad 2 the OLED's reset line would feed the E18's supply.

These nets are live from boot: the OLED drives DC and reset into the still-unpowered
E18 through the wires (LED5 glows), so keep the wires on only as long as needed.

1. Power off. Solder the three wires as in the table.
2. Get Koenkk's `CC2530_DEFAULT_20211115.zip` (github.com/Koenkk/Z-Stack-firmware,
   `coordinator/Z-Stack_Home_1.2/bin/default`; the plain CC2530 build, not
   CC2591/CC2592) and unzip it. Use the `.hex`: the zip's `.bin` is not a flat flash image.
3. `opiz13-ccflash patch-e18 CC2530ZNP-Prod.hex znp-e18.bin` moves the UART to
   the E18's P1.4/P1.5, forces UART over SPI, and sets the E18 LEDs at every reset:
   LED6 RUN = radio up (synthesizer lock), LED7 NWK = frames on air. It must report three
   UART sites and the LED stub. The `znp-e18.bin` from an earlier board works as well.
4. Boot. If the dashboard runs as the login screen, stop it, since it holds the MISO
   line for the button: `sudo systemctl stop getty@tty1`.
5. `sudo opiz13-ccflash write znp-e18.bin`, straight after boot. It switches the E18 on,
   unbinds the OLED and pulls the three lines low; press Enter at its prompt (the wires
   are on already). It checks for chip ID 0xA5, erases, programs and verifies (about
   100 s), then switches the E18 off and binds the OLED again.
6. Check, wires still on: `sudo opiz13-bench e18 ping` sends 0xEF to leave TI's serial
   bootloader, then shows `Z-Stack: ... version 2.6.3, build 20211115`, and LED6 RUN
   lights once Z-Stack is up.
   - It reads back exactly what it sent (`ef`, then `fe 00 21 01 20 ...`): UART5 TX is
     joined to RX. Usually the step 4 cut at U4 pin 2 is missing.
   - Silent: `sudo opiz13-ccflash uarttest` drives the UART by hand through the debug
     port to split wiring from firmware (needs the wires).
7. Power off and remove the three wires; none may stay, since the OLED uses those nets.
   Start the login screen again: `sudo systemctl start getty@tty1`.

## 9. Fans onto hardware PWM (the Pi's UART0 pins)

Why: the fan gates sit on PC5 and PC11, which have no PWM function, so `opiz13-fan`
made PWM in software at 50 Hz. Every cycle switches the 2-pin fan hard on and off, and
the motor buzzes at that rate: a recording of board 1 shows the motor noise pulsing at
exactly 50.00 Hz and its harmonics. On the Orange Pi Zero 2 the only H616 PWM pins
that leave the board apart from UART5's (the E18 link) are **PH0 (pwm3) and PH1
(pwm4)**, UART0 on the 3-pin debug header. The price is the serial console.

What it ended up as, on board 1: **hardware PWM at 5 Hz.** The plan was 25 kHz,
above hearing, but these 2-pin fans don't take fast PWM:

| PWM | Result on board 1 |
| --- | --- |
| 50 Hz (software, before this step) | runs at every curve speed, buzzes at 50 Hz |
| above about 1 kHz | stalls at the curve's low speeds |
| above about 5 kHz | runs at 100 %, stalls already at 95 % |
| **5 Hz (hardware, the overlay default)** | runs, quiet enough; the one kept |

A 2-pin fan has its own driver chip inside, powered through the same two wires.
Chopping that supply faster than the chip can ride through restarts it every cycle,
so the rotor never gets going; that's why 25 kHz (the figure for 4-pin fans, which
have a separate PWM wire) fails here. Slow PWM is what motherboards do with fans that
have no PWM wire, and at 5 Hz the motor coasts through each off phase instead of
buzzing. The hardware block still helps over the old software PWM: exact timing, no
timer interrupts, and any frequency from 5 Hz to 100 kHz live in `pwmN_freq`.

Silent at fast PWM needs one of these, not fitted (worth it on a face board rev 2):
- **4-pin PWM fans** (5 V, e.g. 40 mm): fan power straight on 5 V and GND, its PWM
  wire on CN pin 2 (the MOSFET drain, used as an open-drain output), the overlay's
  `pwms` flag cell set to 1 (inverted), 25 kHz.
- **An LC filter per fan** (a step-down converter with the DS32W): a power inductor
  (47–470 µH, ≥ 0.5 A; a ferrite bead is no use) in series in the black wire, 47–100 µF
  across the fan on the fan side; with 47 µH run at 100 kHz.
- **Not a bare capacitor across the fan:** it charges to 5 V at any duty (no speed
  control) and hits the MOSFET with a current surge every cycle.

1. On the **face board's bottom side** (the side with Q4/Q6/R6/R8), cut each fan net
   between the via its trace comes down through and the MOSFET gate, so the
   pull-down stays on the gate side:
   - **FAN1:** the short diagonal trace from the via next to Q6 to Q6 pin 1 (gate).
     About 3.6 mm long with about 1.2 mm to the nearest other copper.
   - **FAN2:** the straight trace from the via next to Q4 to Q4 pin 1 (gate), before
     R8's trace joins it. About 3.5 mm long, about 1.1 mm clearance.
   The top-layer runs of the two nets are only 0.5 mm apart: don't cut there.
   Header pins 12 (PC11) and 13 (PC5) are now spare; they keep a stub of trace.
2. **Remove R8** (FAN2's 10k gate pull-down), or cut its short trace to Q4's gate.
   PH1 is UART0's RX: R8 would hold it low, U-Boot reads that as a key press, stops
   autoboot and the box never comes up. Without R8, U-Boot's internal pull-up holds RX
   (and so FAN2's gate) high: FAN2 runs at full speed until `opiz13-pwm` takes the
   pin, which is the safe way round for a fan. R6 on FAN1 stays: PH0 is TX, driven.
3. Wire the Pi's debug header to the gate side of the cuts (30 AWG):
   - **TX (PH0) → Q6 pin 1** (or R6's FAN1 pad): FAN1.
   - **RX (PH1) → Q4 pin 1**: FAN2.
4. A **DS32W** (Schottky, 20 V, 3 A, SOD-123FL) across each fan connector as the
   flyback diode the board lacks: cathode (band) to **pin 1 (5 V)**, anode to **pin 2
   (drain)**, on CN12 and on CN13. Reversed, it shorts 5 V whenever the MOSFET is on.
5. On the Orange Pi, in `/boot/armbianEnv.txt`: `console=display` (the kernel must not
   use ttyS0), then the board overlay, which turns UART0 off and the PWM on
   (`kernel/README.md`).

Check: the box boots (FAN1 flutters and FAN2 runs full while U-Boot runs, then both
drop to their curves). `sudo dmesg | grep -i 'opiz13.*fan'` shows `hardware PWM at
5 Hz` for both fans. `echo 0 | sudo tee /sys/class/hwmon/hwmon*/pwm1_enable` runs
FAN1 at full speed, `echo 2 | ...` back to its curve; the 50 Hz buzz is gone. If the
box hangs at boot with R8 removed: a 10k from Q4's gate to the Pi's 3.3 V (header pin
1) holds RX high instead.

If `/etc/opiz13/fan-curves.conf` (saved by `opiz13-fancurve`) has `hz=` on a fan line,
that frequency replaces the overlay's at every boot: remove it, or save again at 5 Hz.

`opiz13-bench fan 1` / `fan 2` drive the old pins (PC5, PC11) and do nothing after this
step.

## Final inspection

- LED12 (CCS811 power) dark while the CCS811 answers: reflow R25. Board 1 had a cold
  joint there. Measure each node to GND to find an open: all at 3.3 V = open to GND;
  R25 input at 0 V = open before R25.
- Run the full set once more: `modules`, `leds walk`, `gate`, `oled`, `button`,
  `buzz 1`, `buzz 2`, `sensors`, `e18 ping`; the fans by step 9's check.

**Not worth bodging:** hardware PWM for the buzzers (no PWM pins left once the fans have
UART0's), and wiring out the unused 595 outputs Q0, Q5–Q7 (optional, four more outputs
for the gpiochip lab).

Progress per board is tracked in the plan doc, not here.
