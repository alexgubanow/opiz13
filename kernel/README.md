# Kernel

Our drivers and the device tree overlays that bind them. Drivers are GPL-2.0-only
(several start from upstream kernel code); overlays are GPL-2.0 OR MIT.

| Path | What it is |
| --- | --- |
| `drivers/opiz13-oled/` | DRM driver for the 1.3" SH1106 OLED on SPI1 CS1: `/dev/dri/card*`, `/dev/fb0`, contrast in `/sys/class/backlight` |
| `drivers/opiz13-fan/` | The two fans as one thermal cooling device (0 off, 1 fan 1, 2 both), switched by CPU temperature |
| `dts/opiz13.dts` | The board overlay: 3V3 rail as a regulator, SPI1 with the OLED on CS1 and a spidev for the 595 on CS0 (until `opiz13-595`), the fans and their trip points on the CPU thermal zone |

More drivers follow (`opiz13-pwr`, `leds-opiz13`, `opiz13-tone`, `opiz13-595`),
and the overlay grows with them.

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

## opiz13-fan

The fans as one cooling device: state 0 = both off, 1 = fan 1, 2 = both. The overlay
adds two active trips to the CPU thermal zone, below its passive trip at 60 °C where
the CPU starts to throttle:

| Trip | On at | Off below | State |
| --- | --- | --- | --- |
| `fan-trip-1` | 50 °C | 46 °C | 1: fan 1 |
| `fan-trip-2` | 57 °C | 53 °C | 2: both fans |

The kernel's thermal governor reads the CPU temperature and sets the state; the driver
only switches GPIOs. Tune the numbers in `dts/opiz13.dts`.

```sh
ls /proc/device-tree/thermal-zones/             # must list cpu-thermal, or U-Boot drops the overlay
cd ~/opiz13/kernel/drivers/opiz13-fan && make && sudo make install
sudo nano /boot/armbianEnv.txt                 # drop opiz13-oled from user_overlays= (opiz13 replaces it)
sudo rm -f /boot/overlay-user/opiz13-oled.dtbo
sudo armbian-add-overlay ~/opiz13/kernel/dts/opiz13.dts
sudo reboot
```

Checks:

1. Right after boot, both fans are off (below 50 °C). Fan 1 still blips for 1–2 s
   while U-Boot starts; that's before Linux.
2. `grep -l opiz13-fan /sys/class/thermal/cooling_device*/type` finds the device;
   its `cur_state` follows the CPU temperature (the zone whose `type` is `cpu-thermal`,
   usually `/sys/class/thermal/thermal_zone0/temp`).
3. Load the CPU (`stress-ng --cpu 4 --timeout 120`, or `yes > /dev/null &` four
   times): fan 1 starts at 50 °C, fan 2 at 57 °C, and they stop again 4 °C lower.
4. `echo 2 | sudo tee /sys/class/thermal/cooling_deviceN/cur_state` forces both on
   until the governor's next decision.
