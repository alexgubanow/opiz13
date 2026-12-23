# Kernel

Our drivers and the device tree overlays that bind them. Drivers are GPL-2.0-only
(several start from upstream kernel code); overlays are GPL-2.0 OR MIT.

| Path | What it is |
| --- | --- |
| `drivers/opiz13-oled/` | DRM driver for the 1.3" SH1106 OLED on SPI1 CS1: `/dev/dri/card*`, `/dev/fb0`, contrast in `/sys/class/backlight` |
| `drivers/opiz13-fan/` | The two fans: hardware PWM (through `opiz13-pwm`, 5 Hz on the board) or software PWM, a speed curve per fan over the CPU temperature, hwmon interface |
| `drivers/opiz13-tone/` | The two buzzers as standard beepers (input devices with EV_SND): tones, the console bell; `opiz13-chime` plays tunes on them |
| `drivers/opiz13-pwm/` | The H616 PWM block as a standard PWM chip (`/sys/class/pwm`); drives the fans on PH0/PH1 (bodge 9) |
| `drivers/opiz13-595/` | Two modules. `opiz13-595`: the 74AHCT595 on SPI1 CS0 as gpiochip `opiz13-595` (module power switches). `leds-opiz13`: the WS2816B status LEDs behind its Q7S as LEDs in `/sys/class/leds`, with multicolor-style colour files |
| `dts/opiz13.dts` | The board overlay: 3V3 rail as a regulator, SPI1 with the 595 + LED chain on CS0 and the OLED on CS1, the PWM block, the fans and their curves, the buzzers; UART0 off |

More drivers follow (`opiz13-pwr` next), and the overlay grows with them.

## Setting up the box

Two sets of overlays exist, and they don't mix:

| Overlay | Set | Does |
| --- | --- | --- |
| `kernel/dts/opiz13.dts` | **board** | 3V3 rail, SPI1 (595 + LEDs on CS0, OLED on CS1), PWM block, fans, buzzers: binds all our drivers; turns UART0 off (its pins drive the fans) |
| `bringup/overlays/opiz13-bench-i2c3.dts` | both | I2C3 for the BMP280 and CCS811; still needed with the board overlay, until I2C3 moves into it |
| `bringup/overlays/opiz13-bench-uart5.dts` | both | UART5: the E18 and the CN8 debug console |
| `bringup/overlays/opiz13-bench-spi1.dts` | **bench** only | SPI1 as two spidevs for `opiz13-bench`; claims the same bus as `opiz13.dts`: never load both |

`/boot/armbianEnv.txt`, line `user_overlays=`, lists what is loaded; on a box running our
drivers it should read `opiz13 opiz13-bench-i2c3 opiz13-bench-uart5` (any order). Because the
fans use UART0's pins, the same file needs `console=display` (not `serial` or `both`):
the kernel must not put its console on ttyS0.

Everything, from a fresh checkout:

```sh
sudo apt install linux-headers-current-sunxi64 build-essential
for d in opiz13-oled opiz13-pwm opiz13-fan opiz13-tone opiz13-595; do
    make -C ~/opiz13/kernel/drivers/$d && make -C ~/opiz13/kernel/drivers/$d install
done
sudo armbian-add-overlay ~/opiz13/kernel/dts/opiz13.dts
sudo armbian-add-overlay ~/opiz13/bringup/overlays/opiz13-bench-i2c3.dts
sudo armbian-add-overlay ~/opiz13/bringup/overlays/opiz13-bench-uart5.dts
sudo nano /boot/armbianEnv.txt       # user_overlays=: no opiz13-bench-spi1; console=display
sudo reboot
```

`make install` puts the modules under `/lib/modules/$(uname -r)/updates` and runs
`depmod`, so they load at boot when the overlay's nodes appear. Then the userspace
side: `daemon/README.md`.

After a `git pull`, redo what changed:

| Changed | Redo |
| --- | --- |
| `kernel/drivers/<name>/` | `make && sudo make install` in that folder, then reboot (or `rmmod` + `modprobe`) |
| `kernel/dts/opiz13.dts` | `sudo armbian-add-overlay ~/opiz13/kernel/dts/opiz13.dts`, reboot |
| `daemon/` | `make && sudo make install` there, then restart the dashboard's mode (`daemon/README.md`) |

`git log -1 --stat` after the pull shows which. A new board overlay often goes with new
driver code, and the daemon follows both (the overlay switch to `opiz13-595`, for
example, needed all three).

Checks that the drivers are bound:

```sh
lsmod | grep opiz13                               # opiz13_oled, _pwm, _fan, _tone, _595, leds_opiz13
ls /sys/class/leds/ | grep opiz13                  # ten opiz13:rgb:* LEDs
gpioinfo | grep -A8 opiz13-595                     # the 595's eight lines
sudo dmesg | grep -iE 'opiz13|leds-opiz13'         # probe messages and errors
```

## The rule every driver here keeps: power before bus

The face board 3V3 rail is off at boot. A line idling high into a part on that rail
feeds it through the part's input pin and leaves the rail half on. So a driver holds
its lines low until it has switched its supply on, and returns them low before
switching it off. `opiz13-oled` shows the pattern: `oled_power_on()` and
`oled_power_off()`.

## opiz13-oled

Set up as above. To watch it come up by hand, unload it first
(`sudo rmmod opiz13-oled`, with both dashboard modes stopped), then:

```sh
cd ~/opiz13/kernel/drivers/opiz13-oled
make
sudo insmod opiz13-oled.ko
```

Checks:

1. Before `insmod`: the 3V3 rail and header pins 15 (DC) and 18 (reset) read 0 V.
2. After `insmod`: `dmesg | tail` shows the DRM device and `fb0`; the rail is up; the
   console appears on the OLED if the kernel has the framebuffer console.
3. `cat /dev/urandom | sudo tee /dev/fb0 > /dev/null` fills it with noise.
4. `echo 40 | sudo tee /sys/class/backlight/spi1.1/brightness` dims it (0–255).
5. `sudo rmmod opiz13-oled`: the display goes dark, then the rail, DC and reset all
   read 0 V again.

With the board overlay loaded, `opiz13-bench oled` and `rail` can't run: the driver
owns those lines.

### Frame rate and phone cameras

The panel scans its 64 rows itself, about 98 times a second with the defaults. If a phone
camera shows rolling bands on it, look at the room light first: a dimmed or cheap LED
lamp flickers, and the camera picks that up across the whole picture, panel included.
On this board that was the cause; with the lamp off the panel showed no bands at all.

The scan speed can still be tuned live, in the panel's sysfs folder (defaults in
`dts/opiz13.dts`):

| File | Command | Default | Meaning |
| --- | --- | --- | --- |
| `panel_clock` | D5h | `0x80` | oscillator in the high nibble (`0` = −25 %, `5` = nominal, `f` = +50 %), divide ratio − 1 in the low nibble |
| `panel_precharge` | D9h | `0xf1` | discharge and pre-charge periods per row, 1–15 clocks each; shorter = faster |
| `panel_frame_hz` | | 98 | read only: estimate from the datasheet's example (104 Hz at 360 kHz, divide 1) |

```sh
cd /sys/bus/spi/drivers/opiz13-oled/spi*/
cat panel_frame_hz
echo 0xf0 | sudo tee panel_clock         # fastest oscillator, ~127 Hz
echo 0x80 | sudo tee panel_clock         # back to the default
```

Shorter row periods (`0x22`, ~156 Hz with `0xf0`) made console text look worse on this
panel. A new value lasts until the next enable or reboot; to keep one, put it in
`opiz13,clock` / `opiz13,precharge` in the overlay.

## opiz13-fan

Each fan node picks how its MOSFET gate is driven. `pwms`: hardware PWM from
`opiz13-pwm`; that's the board overlay since bodge 9 moved the gates onto PH0/PH1, at
5 Hz: these 2-pin fans stall at kHz rates (their own driver chip restarts every time the
supply is chopped), so slow PWM it is, as motherboards do for fans without a PWM wire.
BODGES step 9 has what was tried and what silent fast PWM would need (4-pin fans or an
LC filter). `gpios`: software PWM, an hrtimer flipping a plain GPIO at 50 Hz
(`opiz13,pwm-period-us`), as the board was built on PC5/PC11; the 2-pin motors buzz at
that rate, which is why bodge 9 exists. `pwmN_freq` changes the rate live on either. Speed is 0–255 either way. Every second it reads the `cpu-thermal` zone and sets
each fan from its own curve, interpolating between points; on the way down it lags by
3 °C so a fan doesn't hunt around a point. A fan starting from standstill gets one
second at full speed first.

The curves in `dts/opiz13.dts` (speed in 0–255):

| °C | 59 | 60 | 65 | 68 | 70 | 74 | 75 | 80 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Fan 1 | off | 90 | 140 | 176 | 200 | 244 | 255 | 255 |
| Fan 2 | off | off | off | 90 | 116 | 170 | 184 | 255 |

Each curve goes from off straight to 90 (about 35 %) within one degree: below about a third
of full power a 2-pin fan tends to stall.

The H616 idles at 55–60 °C on its small heatsink, so both start above that: quiet at
rest, ramping up under load. The kernel's own critical trip (shutdown) is at 110 °C.

Set up as above; the curves read the `cpu-thermal` zone, so check it exists:

```sh
ls /proc/device-tree/thermal-zones/             # must list cpu-thermal
```

It shows up as a standard hwmon device:

```sh
sensors opiz13_fan-isa-0000                     # or: grep -l opiz13_fan /sys/class/hwmon/*/name
cd /sys/class/hwmon/hwmonN                     # the one whose name is opiz13_fan
cat temp1_input pwm1 pwm2                       # source temperature, current speeds
echo 1 | sudo tee pwm1_enable                   # manual: then echo 128 > pwm1
echo 2 | sudo tee pwm1_enable                   # back to the curve (0 = full speed)
echo 52000 | sudo tee pwm1_auto_point3_temp     # move a curve point, live
```

Checks: both fans still at idle (below 59 °C); under load (`yes > /dev/null &` four times)
fan 1 starts with a 1 s burst, then settles at its curve speed and rises with the
temperature, fan 2 joins above 67 °C; the fan LEDs dim with the speed; no 50 Hz buzz. While U-Boot runs, FAN1 flutters with its console output on PH0 and FAN2 runs
full (PH1 pulled up); both settle once the drivers load. `dmesg` shows `fan N: hardware
PWM at 5 Hz`. A `hz=` saved in `/etc/opiz13/fan-curves.conf` overrides that at boot.

## opiz13-pwm

The H616 has a 6-channel PWM block at `0x0300a000` that mainline 6.18 neither describes
nor drives (`pwm-sun4i` is for the older Allwinner block; a mainline driver is in review).
`opiz13-pwm` is ours: a standard PWM chip, channels in pairs (0/1, 2/3, 4/5) sharing a
clock. Every pair runs from the 24 MHz oscillator undivided, and each channel picks its
own prescaler K so the period fits the 16-bit counter: 25 kHz is K = 1, 960 cycles;
the fans' 5 Hz is K = 74, 64,864 cycles. Range about 1.4 Hz to 12 MHz.

On the Orange Pi Zero 2 only two of its pins reach a header without taking UART5 from
the E18: PH0 (pwm3) and PH1 (pwm4) on the debug header, normally UART0. Bodge 9 wires
the fans there, and the overlay turns UART0 off and muxes the pins to PWM.

```sh
cat /sys/class/pwm/pwmchip*/npwm                # 6
cat /sys/kernel/debug/pwm                       # fans on pwm-3 and pwm-4: period, duty
```

## opiz13-tone

Both buzzers are passive: they only sound while their line is toggled, and the header
pins have no hardware PWM. So an hrtimer toggles each line at twice the tone frequency
(20 Hz to 10 kHz). Each buzzer is an input device with `EV_SND`, the interface of the PC
speaker driver: `SND_TONE <Hz>` starts a tone, `0` stops it, `SND_BELL` is the console
bell at 2 kHz. Every tone ends with the line low, transistor off.

Buzzer 1 is net BUZZ1 (PC10, header 26) and buzzer 2 is BUZZ2 (PC7, header 22). On the
schematic the parts cross over: BUZZ1 drives BUZZER2 (SFN-1207PA5.0) and BUZZ2 drives
BUZZER1 (YS-MBZ12085C05R42). Both run from 5 V, so there is no rail to switch on first.

Set up as above. Checks: `cat /proc/bus/input/devices` lists "OPiZ13 buzzer 1" and "OPiZ13 buzzer 2";
`printf '\a'` on the console beeps both; `sudo opiz13-chime tone 2700 500 1` and
`... 2` beep one each: buzzer 1 is the SFN-1207PA5.0 (BUZZER2 on the board), buzzer 2
the YS-MBZ12085C05R42 (BUZZER1).

## opiz13-595 and leds-opiz13

The 74AHCT595 sits on SPI1 CS0, which is not routed to a pin; MR# (PC6) and the latch
(PC15) are plain GPIOs. `opiz13-595` owns all of it: SPI at 3.2 MHz, the gate and the
latch, and a hold on the 3V3 rail. Every write is one SPI message under the SPI bus
lock, so OLED traffic can't get in while the gate is open:

```
gate (MR#) high -> [LED frame] + 595 state byte -> latch pulse -> gate low
```

The state byte goes last: while it shifts in, Q7S sends out the frame's last byte
(the flush byte `opiz13-bench` sends as `0x00`), and then it is what gets latched. An
outputs-only write is just the state byte. One frame is one SPI transfer, never two:
every frame byte starts with a high bit, so a pause between transfers would stretch
an LED pulse.

The 595 itself runs on 5 V and keeps its outputs while the rail is off. Its clock and
data lines also run into the OLED, which is on the rail, so the driver only shifts
while it holds the rail. It holds the rail while any output is set or any LED is lit,
and lets go 3 s after the last one goes off, so a blinking LED trigger doesn't cycle
the rail. After a cold power-up the outputs are unknown, so the first time anything
switches the rail on (the OLED, say), the driver writes them all off straight away.

`leds-opiz13` is a child of the 595 in the overlay. It encodes each LED bit as 4 SPI
bits (`1000` = 0, `1100` = 1), 16 bits per colour in G, R, B order, and sends the whole
chain as one frame. LED changes only queue a work item, so a burst of them costs one
frame; after each frame it waits 300 µs (the WS2816B latches after 280 µs low).

Both modules build from one directory, since `leds-opiz13` calls into `opiz13-595`.
They need the Armbian 6.18 kernel headers (gpiochip `set` returning `int`).

Set up as above (one `make` in `drivers/opiz13-595` builds both).

Lines (`gpioinfo` lists the chip as `opiz13-595`):

| Line | Name | Switches |
| --- | --- | --- |
| 1 | `E18_PWRON` | E18 module power, LED5 |
| 3 | `BMP280_PWRON` | BMP280 module power, LED11 |
| 4 | `CCS811_PWRON` | CCS811 module power, LED12 |
| 0, 2, 5–7 | `Q0`, `Q2`, `Q5`–`Q7` | nothing (Q2 cut in bodge 1) |

The latched state is also readable, without requesting any line, in the driver's
`outputs` file (`0x18` = BMP280 and CCS811 on): `cat /sys/bus/spi/drivers/opiz13-595/*/outputs`.
`opiz13-leds` reads it to show module power.

In normal use `opiz13-leds` (daemon/README.md) drives them; stop it
(`sudo systemctl stop opiz13-leds`) before trying them by hand.

LEDs, in chain order: `opiz13:rgb:wifi`, `zbee`, `bt`, `eth`, `e18`, `ccs811`,
`bmp280`, `sd`, `flash`, `ram`. Each is an LED class device with the files of a
multicolor LED (the Armbian kernel has no `CONFIG_LEDS_CLASS_MULTICOLOR`, so it is a
plain LED underneath): `brightness` 0–255 (what triggers drive) and `multi_intensity`
as `R G B`, 0–255 each (white by default). A
component c becomes the 16-bit level c² × max_level / 255², capped by `max_level`
(default `0x1000` of `0xffff`, `opiz13,max-level` in the overlay, live in sysfs).

```sh
cd /sys/class/leds/opiz13:rgb:wifi
echo "0 255 0" | sudo tee multi_intensity
echo 255 | sudo tee brightness                  # green
echo heartbeat | sudo tee trigger               # any LED trigger works
cat /sys/bus/platform/drivers/leds-opiz13/*/max_level
echo 0x0800 | sudo tee /sys/bus/platform/drivers/leds-opiz13/*/max_level
```

Checks:

1. After boot with nothing lit: the 3V3 rail reads 0 V unless the OLED is on;
   `gpioinfo` shows `opiz13-595` with the line names above.
2. `sudo gpioset BMP280_PWRON=1` (held until Ctrl-C): the rail comes up, LED11
   lights; Ctrl-C, `sudo gpioset BMP280_PWRON=0` and Ctrl-C again: LED11 goes out
   and, with the OLED off, the rail drops 3 s later.
3. Light each LED in turn as above: the right place lights, in the right colour
   (red, green and blue one at a time catch a wrong `opiz13,color-order`).
4. With an LED lit, run the dashboard (`sudo opiz13d`): the LED stays steady through
   OLED traffic, and the sensors still power up (opiz13d now uses these lines).
5. `sudo rmmod leds-opiz13 opiz13-595`: every LED goes dark, then LED5/11/12, then
   the rail (if the OLED is off).
