# opiz13d

The OPiZ13 status daemon. This first version is the OLED dashboard: three pages
that rotate every 5 seconds.

<img src="preview.png" width="264" alt="ENV, SYS and NET pages">

| Page | Shows |
| --- | --- |
| ENV | BMP280 temperature and pressure, CCS811 eCO2 and TVOC (`~` during the CCS811's first 20 minutes), temperature trend over the last 21 minutes |
| SYS | hottest CPU thermal zone, load average, memory in use, uptime, CPU temperature trend |
| NET | hostname, IPv4 address per interface, logged-in users |

How it works:

- **Display:** kernel modesetting on our `opiz13-oled` driver with plain DRM ioctls
  (`src/display.cpp`): a dumb buffer, `SETCRTC`, and `DIRTYFB` after each changed
  frame. While opiz13d holds the display the console stays off it; when it exits,
  the console comes back.
- **Font:** `image/fonts/opiz13-6x8.psf`, 21 × 8 characters.
- **Sensors:** powered through the 595 (Q3, Q4) once the display has the 3V3 rail
  up, read over I2C3 (`src/sensors.cpp`, same code as `opiz13-bench sensors`), and
  switched off again on exit before the display lets the rail go.
- **Pages:** `src/pages.cpp` draws from plain data, so `opiz13d-preview` renders them
  off the board (that's `preview.png`).

## Needs

- `kernel/drivers/opiz13-oled` loaded, with `kernel/dts/opiz13-oled.dts` (OLED on
  SPI1 CS1, a spidev for the 595 on CS0).
- `bringup/overlays/opiz13-bench-i2c3.dts` for the sensors' I2C bus.
- The font in `/usr/share/consolefonts`, `/usr/local/share/opiz13`, or the repo.

## Build and run

```sh
sudo apt install clang cmake ninja-build linux-libc-dev
cd ~/opiz13/daemon
cmake --preset default && cmake --build --preset default
sudo ./build/opiz13d                 # Ctrl-C to stop
sudo ./build/opiz13d --page 1        # stay on ENV
```

Options: `--page 1|2|3`, `--interval SECONDS`, `--font PATH`, `--no-sensors`.

Start at boot:

```sh
sudo cmake --install build           # /usr/local/bin/opiz13d, font, systemd unit
sudo systemctl daemon-reload
sudo systemctl enable --now opiz13d
```

opiz13d and `opiz13-bench` share the 595, I2C3 and the GPIO lines: stop the
service before running bench tests.
