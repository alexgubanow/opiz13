# Kernel

Our drivers and the device tree overlays that bind them. Drivers are GPL-2.0-only
(several start from upstream kernel code); overlays are GPL-2.0 OR MIT.

| Path | What it is |
| --- | --- |
| `drivers/opiz13-oled/` | DRM driver for the 1.3" SH1106 OLED on SPI1 CS1: `/dev/dri/card*`, `/dev/fb0`, contrast in `/sys/class/backlight` |
| `drivers/opiz13-fan/` | The two fans: software PWM, a speed curve per fan over the CPU temperature, hwmon interface |
| `drivers/opiz13-tone/` | The two buzzers as standard beepers (input devices with EV_SND): tones, the console bell; `opiz13-chime` plays tunes on them |
| `drivers/opiz13-595/` | Two modules. `opiz13-595`: the 74AHCT595 on SPI1 CS0 as gpiochip `opiz13-595` (module power switches). `leds-opiz13`: the WS2816B status LEDs behind its Q7S as LEDs in `/sys/class/leds`, with multicolor-style colour files |
| `dts/opiz13.dts` | The board overlay: 3V3 rail as a regulator, SPI1 with the 595 + LED chain on CS0 and the OLED on CS1, the fans and their curves, the buzzers |

More drivers follow (`opiz13-pwr` next), and the overlay grows with them.

## The rule every driver here keeps: power before bus

The face board 3V3 rail is off at boot. A line idling high into a part on that rail
feeds it through the part's input pin and leaves the rail half on. So a driver holds
its lines low until it has switched its supply on, and returns them low before
switching it off. `opiz13-oled` shows the pattern: `oled_power_on()` and
`oled_power_off()`.

## Build and try opiz13-oled on the box

```sh
sudo apt install linux-headers-current-sunxi64 build-essential

# swap the bench SPI overlay for this one (both claim SPI1)
sudo nano /boot/armbianEnv.txt        # drop opiz13-bench-spi1 from user_overlays=
sudo armbian-add-overlay kernel/dts/opiz13.dts
sudo reboot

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

`sudo make install` puts the module in place for autoload at boot. While this overlay
is loaded, `opiz13-bench oled` and `rail` can't run: the driver owns those lines.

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

Neither fan pin can do PWM, so the driver makes it in software: an hrtimer flips each
fan's GPIO, 50 Hz, speed 0–255. Every second it reads the `cpu-thermal` zone and sets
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

```sh
ls /proc/device-tree/thermal-zones/             # must list cpu-thermal
cd ~/opiz13/kernel/drivers/opiz13-fan && make && sudo make install
sudo nano /boot/armbianEnv.txt                 # drop opiz13-oled from user_overlays= (opiz13 replaces it)
sudo rm -f /boot/overlay-user/opiz13-oled.dtbo
sudo armbian-add-overlay ~/opiz13/kernel/dts/opiz13.dts
sudo reboot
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
temperature, fan 2 joins above 67 °C; the fan LEDs dim with the speed. Fan 1 still
blips for 1–2 s while U-Boot starts, before Linux.

## opiz13-tone

Both buzzers are passive: they only sound while their line is toggled, and the header
pins have no hardware PWM. So an hrtimer toggles each line at twice the tone frequency
(20 Hz to 10 kHz). Each buzzer is an input device with `EV_SND`, the interface of the PC
speaker driver: `SND_TONE <Hz>` starts a tone, `0` stops it, `SND_BELL` is the console
bell at 2 kHz. Every tone ends with the line low, transistor off.

Buzzer 1 is net BUZZ1 (PC10, header 26) and buzzer 2 is BUZZ2 (PC7, header 22). On the
schematic the parts cross over: BUZZ1 drives BUZZER2 (SFN-1207PA5.0) and BUZZ2 drives
BUZZER1 (YS-MBZ12085C05R42). Both run from 5 V, so there is no rail to switch on first.

```sh
cd ~/opiz13/kernel/drivers/opiz13-tone && make && sudo make install
sudo armbian-add-overlay ~/opiz13/kernel/dts/opiz13.dts
sudo reboot
```

Checks: `cat /proc/bus/input/devices` lists "OPiZ13 buzzer 1" and "OPiZ13 buzzer 2";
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

```sh
cd ~/opiz13/kernel/drivers/opiz13-595 && make && sudo make install
sudo armbian-add-overlay ~/opiz13/kernel/dts/opiz13.dts
sudo reboot
```

Lines (`gpioinfo` lists the chip as `opiz13-595`):

| Line | Name | Switches |
| --- | --- | --- |
| 1 | `E18_PWRON` | E18 module power, LED5 |
| 3 | `BMP280_PWRON` | BMP280 module power, LED11 |
| 4 | `CCS811_PWRON` | CCS811 module power, LED12 |
| 0, 2, 5–7 | `Q0`, `Q2`, `Q5`–`Q7` | nothing (Q2 cut in bodge 1) |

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
