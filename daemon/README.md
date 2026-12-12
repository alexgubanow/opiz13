# opiz13d

The OPiZ13 status daemon. This first version is the OLED dashboard: three pages
that rotate every 8 seconds.

<img src="preview.png" width="264" alt="ENV, SYS and NET pages">

| Page | Shows |
| --- | --- |
| ENV | BMP280 temperature and pressure, CCS811 eCO2 and TVOC (`~` during the CCS811's first 20 minutes), temperature trend over the last 25 seconds, a new point every 200 ms |
| SYS | hottest CPU thermal zone, load average, memory in use, uptime, CPU temperature trend, same 25 seconds |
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

- `kernel/drivers/opiz13-oled` loaded, with `kernel/dts/opiz13.dts` (OLED on
  SPI1 CS1, a spidev for the 595 on CS0).
- `bringup/overlays/opiz13-bench-i2c3.dts` for the sensors' I2C bus.
- The font in `/usr/share/consolefonts`, `/usr/local/share/opiz13`, or the repo.

## Build and run

```sh
sudo apt install clang cmake ninja-build linux-libc-dev
cd ~/opiz13/daemon
make && sudo make install
sudo opiz13d                         # Ctrl-C to stop
sudo opiz13d --page 1                # stay on ENV
```

Options: `--page 1|2|3`, `--interval SECONDS`, `--font PATH`, `--no-sensors`,
`--console [--exec PROGRAM ARGS...]` (the login screen, below).

`sudo make install` puts opiz13d and opiz13-fancurve in /usr/local/bin, the font in
/usr/local/share/opiz13 and the systemd units in /usr/local/lib/systemd/system;
`sudo make uninstall` takes them out again.

There are two ways to run it at boot; pick one, since only one program can drive
the display.

**Always on** (the console never shows on the OLED):

```sh
sudo systemctl enable --now opiz13d
```

**As the login screen** on tty1: the dashboard shows until any key (Ctrl-C too) or
the face-board button, then the normal login prompt. After logout, or a minute at
the prompt with nothing typed, the dashboard comes back. If the dashboard can't
start, the login prompt comes up straight away.

```sh
sudo systemctl disable --now opiz13d          # if it was on
sudo install -D -m 644 opiz13-console.conf /etc/systemd/system/getty@tty1.service.d/opiz13-console.conf
sudo systemctl daemon-reload
sudo systemctl restart getty@tty1
```

To go back to the plain login prompt, delete that file, then `daemon-reload` and
restart `getty@tty1` again.

opiz13d and `opiz13-bench` share the 595, I2C3 and the GPIO lines: stop the
service before running bench tests.

# opiz13-fancurve

A terminal editor for the fan curves of `kernel/drivers/opiz13-fan`. No libraries.

```sh
sudo opiz13-fancurve
```

It draws both fans' curves over temperature (the selected one bold, its points
numbered), the current CPU temperature as a vertical line, and ◆ where the selected
fan runs right now. Changes go straight to the driver, so you hear them at once.

| Key | Does |
| --- | --- |
| ← → | select a point |
| ↑ ↓ / PgUp PgDn | point speed ±1 % / ±10 % (in manual mode: the fan's speed) |
| `[` `]` / `{` `}` | point temperature ±1 °C / ±5 °C (stays between its neighbours) |
| `,` `.` / `<` `>` | move the whole curve ±1 °C / ±5 °C, shape kept |
| `c` | clone the other fan's curve onto this one, 5 °C later (then adjust with `,` `.` `<` `>`) |
| `f` / `F` | PWM frequency up / down: 5, 10, 15, 20, 25, 30, 40, 50, 60, 75, 100, 150, 200, 300, 500 Hz (saved with the curve) |
| Tab, `1`, `2` | select fan |
| `m` | mode: curve → manual → full speed → curve |
| `s` | save to `/etc/opiz13/fan-curves.conf` |
| `q` | quit (the curves stay in the driver) |

Curves in the driver reset at reboot. `opiz13-fancurve.service` loads the saved file at
boot (`opiz13-fancurve --apply`):

```sh
sudo systemctl enable opiz13-fancurve    # after make && sudo make install
```

`OPIZ13_FAN_HWMON=<folder>` points it at a fake hwmon folder, and `--snapshot` draws one
frame to stdout: handy for working on the tool off the board.

# opiz13-chime

Sounds on the two buzzers, through `kernel/drivers/opiz13-tone` (each buzzer is a
standard Linux beeper there, so the console bell beeps too). Two buzzers, two voices.

```sh
sudo opiz13-chime boot              # also shutdown, logon, logoff, alarm
sudo opiz13-chime tone 2700 500 1   # 2.7 kHz for 0.5 s on buzzer 1
sudo opiz13-chime play my.tune
opiz13-chime print boot             # what a tune plays, as text (no buzzers needed)
```

A tune is plain text: `tempo 120`, then `v1:` and `v2:` lines of notes such as
`c7/8` (letter, `#` or `b`, octave with a4 = 440 Hz, `/` length, `.` for dotted) and
`r/4` rests. The buzzers are loudest in octaves 6 and 7. The format is described at the
top of `tools/chime.cpp`; `print` shows exactly when each buzzer starts and stops.

Turn the sounds on (after `make && sudo make install`):

```sh
# boot and shutdown/reboot
sudo systemctl enable opiz13-chime

# CPU temperature alarm: 85 C, repeated every 30 s while hot, quiet under 80 C
sudo systemctl enable --now opiz13-chime-watch

# logon and logoff on the console only (login's PAM stack; SSH uses its own, so stays quiet)
echo 'session optional pam_exec.so quiet /usr/local/bin/opiz13-chime --pam' | sudo tee -a /etc/pam.d/login
```

`--pam` answers pam_exec at once and plays in the background, so a login never waits
for the sound. To stop the logon sounds, delete that line from `/etc/pam.d/login`.
