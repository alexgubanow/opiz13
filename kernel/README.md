# Kernel

Our drivers and the device tree overlays that bind them. Drivers are GPL-2.0-only
(several start from upstream kernel code); overlays are GPL-2.0 OR MIT.

| Path | What it is |
| --- | --- |
| `drivers/opiz13-oled/` | DRM driver for the 1.3" SH1106 OLED on SPI1 CS1: `/dev/dri/card*`, `/dev/fb0`, contrast in `/sys/class/backlight` |
| `dts/opiz13-oled.dts` | First-stage overlay: 3V3 rail as a regulator, SPI1, the OLED on CS1, a spidev for the 595 on CS0 (until `opiz13-595`) |

More drivers follow (`opiz13-pwr`, `leds-opiz13`, `opiz13-fan`, `opiz13-tone`,
`opiz13-595`), and the overlay grows with them.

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
sudo armbian-add-overlay kernel/dts/opiz13-oled.dts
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
