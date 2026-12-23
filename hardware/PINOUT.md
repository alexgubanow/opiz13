# OPiZ13 pinout

Every pin and signal the software touches, as built and after the bodges in
[`bringup/BODGES.md`](../bringup/BODGES.md). Checked against schematic OPIzero2_z_1 rev 1.0
([`pcb/schematic_OPIzero2_z_1.pdf`](pcb/schematic_OPIzero2_z_1.pdf)) and on the bench with
`opiz13-bench` (board 1).

Linux GPIO line numbers are on the H616 main pin controller (`300b000.pinctrl`, usually
`gpiochip1`): line = bank × 32 + pin, with PC = 2 and PH = 7. Check with `gpioinfo`.

## Orange Pi Zero 2, 26-pin header

| Pin | H616 | Line | Signal | Face board | Notes |
| --- | --- | --- | --- | --- | --- |
| 1 | – | – | 3.3 V (Pi) | not connected | |
| 2 | – | – | 5 V | 595 VCC (bodge 1) | |
| 3 | PH5 | 229 | I2C3 SDA | BMP280, CCS811 | Pi pull-up (R151/R152) 24k (bodge 7) |
| 4 | – | – | 5 V | | |
| 5 | PH4 | 228 | I2C3 SCK | BMP280, CCS811, U5 → LED10 | Pi pull-up (R151/R152) 24k (bodge 7) |
| 6 | – | – | GND | | |
| 7 | PC9 | 73 | 3V3EN | JW5026 buck enable, face board 3V3 rail | off at boot |
| 8 | PH2 | 226 | UART5 TX | SN74LVC1G08 → E18 RX (bodge 5), U4 → LED9 (bodge 4), CN8 | idles high |
| 9 | – | – | GND | | |
| 10 | PH3 | 227 | UART5 RX | E18 TX, CN8 | |
| 11 | PC6 | 70 | LED gate | 595 MR#, 10k to GND on the C13 footprint (bodges 1, 2) | was WS_DI |
| 12 | PC11 | 75 | spare (was FAN2) | trace stub only: cut at Q4 (bodge 9) | free GPIO |
| 13 | PC5 | 69 | spare (was FAN1) | trace stub only: cut at Q6 (bodge 9) | free GPIO; blips on for 1–2 s while U-Boot starts |
| 14 | – | – | GND | | |
| 15 | PC8 | 72 | OLED DC | OLED | E18 debug clock while flashing (bodge 8) |
| 16 | PC15 | 79 | 595 latch | 74AHCT595 STCP | |
| 17 | – | – | 3.3 V (Pi) | push button (bodge 3) | always on, so the button works with the rail off |
| 18 | PC14 | 78 | OLED reset | OLED; E18 RESET wire | E18 wire optional after flashing |
| 19 | PH7 | 231 | SPI1 MOSI | OLED, 74AHCT595 DS | |
| 20 | – | – | GND | | |
| 21 | PH8 | 232 | SPI1 MISO → button | push button, R13 10k to GND (bodge 3), CN7 pin 2 | E18 debug data while flashing (bodge 8) |
| 22 | PC7 | 71 | BUZZ2 | R33, Q8 S8050 → BUZZER1 YS-MBZ12085C05R42 (5 V) | passive; net and part numbers cross over (BUZZ2 drives BUZZER1) |
| 23 | PH6 | 230 | SPI1 CLK | OLED, 74AHCT595 SHCP, U3 → LED8 | |
| 24 | PH9 | 233 | SPI1 CS1 | OLED CS | native CS1, not a GPIO chip select |
| 25 | – | – | GND | | |
| 26 | PC10 | 74 | BUZZ1 | R35, Q9 S8050 → BUZZER2 SFN-1207PA5.0 (5 V) | passive; net and part numbers cross over (BUZZ1 drives BUZZER2) |

The Orange Pi's 3-pin debug header (UART0) drives the fans since bodge 9:

| Debug pin | H616 | Line | Function | Face board | Notes |
| --- | --- | --- | --- | --- | --- |
| TX | PH0 | 224 | pwm3 → FAN1 | Q6 gate (AP2302B), R6 10k to GND, CN12 | U-Boot prints here: FAN1 flutters until the kernel takes the pin |
| RX | PH1 | 225 | pwm4 → FAN2 | Q4 gate (AP2302B), CN13; R8 removed | U-Boot's pull-up holds it high: FAN2 full speed until opiz13-pwm |
| GND | – | – | – | | |

UART0 is disabled in the overlay: no serial console (`console=display`).

SPI1 CS0 is not routed to any pin. The 595 + LED chain sits on CS0 and is gated by MR#
instead, so OLED traffic on CS1 never reaches it.

## Power before bus

The face board 3V3 rail is off at boot. While it is off, any line idling high into a
part on that rail back-powers it. Drivers keep SPI1, I2C3 and the OLED lines low or
unconfigured until the rail is up, and return them there before switching it off.
UART5 stays enabled (CN8 debug console); the E18 is protected by the '1G08 in bodge 5.

## 74AHCT595 (SPI1 CS0, latch PC15, on 5 V)

| Output | Signal | Effect |
| --- | --- | --- |
| Q0 | – | unused |
| Q1 | E18_PWRON | E18 power (SI2301 Q1 + AP2302B Q2), LED5 |
| Q2 | – | cut (bodge 1); was E18_RST |
| Q3 | BMP280_PWRON | BMP280 module power (Q5 + Q7), LED11 |
| Q4 | CCS811_PWRON | CCS811 module power (Q3 + Q10), LED12 |
| Q5–Q7 | – | unused |
| Q7S | LED chain data | WS2816B chain DI (bodge 2), 5 V, MR# low keeps it quiet |

Write sequence: MR# (PC6) high, shift one byte on SPI1 CS0, pulse the latch (PC15), MR#
low. Nothing shifted with MR# low reaches the LEDs. Driver: `opiz13-595`, gpiochip
`opiz13-595`, line n = Qn (`kernel/README.md`).

## Status LEDs: WS2816B-2121 chain

Order from the first LED: WIFI, ZBEE, BT, ETH, E18, CCS811, BMP280, SD, FLASH, RAM; the
chain continues on CN9. 48 bits per LED (16-bit G, R, B), sent on SPI1 CS0 at 3.2 MHz,
4 SPI bits per LED bit (1000 = 0, 1100 = 1), mode 0, plus one byte to flush Q7S
(`opiz13-595` uses its own state byte, then latches). Driver: `leds-opiz13`,
`/sys/class/leds/opiz13:rgb:*`.

## Hardware activity LEDs (no software)

| LED | Driven by | Lights when |
| --- | --- | --- |
| LED8 | U3 74LVC1G240 on SPI1 CLK | SPI1 clock low (traffic) |
| LED9 | U4 74LVC1G240 on UART5 TX | TX low: every byte the Pi sends (bodge 4) |
| LED10 | U5 74LVC1G240 on I2C3 SCK | SCL low (traffic, or the bus held low) |
| LED5, LED11, LED12 | module rails | E18, BMP280, CCS811 powered |

## OLED

1.3" 128×64, SH1106 controller (2-column offset). SPI1 CS1, mode 0, clean up to 38 MHz,
tears at 42 MHz; run it at 32 MHz. DC = PC8, reset = PC14.

## I2C3 (bus 1 on the Armbian image)

| Address | Part |
| --- | --- |
| 0x76 / 0x77 | BMP280 module (CSB, SDO unconnected) |
| 0x5a | CCS811 (CJMCU-811) |

Each module has its own 10k pull-ups to its switched supply.

## E18-MS1 (CC2530F256)

| Module pin | CC2530 | Use |
| --- | --- | --- |
| 1 | GND | |
| 2 | VCC | 3V3_E18, switched by 595 Q1 |
| 3 | P2.2 | debug clock (DC) |
| 4 | P2.1 | debug data (DD) |
| 5 | P2.0 | not connected; Z-Stack ZNP reads it as CFG1 (patched to UART) |
| 10 | P1.5 | UART0 TX (location 2) → UART5 RX |
| 11 | P1.4 | UART0 RX (location 2) ← '1G08 ← UART5 TX |
| 12 | P1.3 | LED6 RUN, active high: radio synthesizer lock |
| 13 | P1.2 | LED7 NWK, active high: frames on air |
| 24 | RESET_N | R19 10k pull-up |

Firmware: Koenkk's Z-Stack Home 1.2 CC2530 ZNP coordinator (2.6.3, build 20211115),
patched with `opiz13-ccflash patch-e18`. Host link: UART5 at 115200 8N1, no flow
control, TI MT protocol. TI's serial bootloader runs first; send 0xEF to start Z-Stack.

## BMP280 module header

1 VCC (3V3_BMP280) · 2 GND · 3 SCL · 4 SDA · 5 CSB · 6 SDO
