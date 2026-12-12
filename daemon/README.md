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
- **Sensors:** powered by setting lines 3 and 4 (`BMP280_PWRON`, `CCS811_PWRON`) on the
  `opiz13-595` gpiochip, which brings the 3V3 rail up if nothing holds it yet; read
  over I2C3 (`src/sensors.cpp`, same code as `opiz13-bench sensors`); switched off
  again on exit. If they can't come up, the ENV page shows why and opiz13d retries
  every 10 s.
- **Pages:** `src/pages.cpp` draws from plain data, so `opiz13d-preview` renders them
  off the board (that's `preview.png`).

## Needs

| What | For | Where |
| --- | --- | --- |
| `opiz13-oled` module | the display | `kernel/drivers/opiz13-oled` |
| `opiz13-595` module | sensor power (ENV page) | `kernel/drivers/opiz13-595` |
| `opiz13.dts` overlay | binds both drivers | `kernel/dts/opiz13.dts` |
| `opiz13-bench-i2c3.dts` overlay | the sensors' I2C bus, until I2C3 moves into `opiz13.dts` | `bringup/overlays/` |
| font | text | `/usr/share/consolefonts`, `/usr/local/share/opiz13`, or the repo |

## Build and try

```sh
sudo apt install clang cmake ninja-build linux-libc-dev
cd ~/opiz13/daemon
make && sudo make install
sudo opiz13d                         # in the foreground; Ctrl-C to stop
sudo opiz13d --page 1                # stay on ENV
```

Stop whichever mode is running (below) before trying it in the foreground: only one
opiz13d can hold the display and the sensor lines.

Options: `--page 1|2|3`, `--interval SECONDS`, `--font PATH`, `--no-sensors`,
`--console [--exec PROGRAM ARGS...]` (console mode, below).

`sudo make install` puts opiz13d, opiz13-leds, opiz13-fancurve and opiz13-chime in /usr/local/bin,
the font and sounds in /usr/local/share/opiz13 and the systemd units in
/usr/local/lib/systemd/system; `sudo make uninstall` takes them out again.

## Running it at boot: two modes, pick one

| | Service mode | Console mode |
| --- | --- | --- |
| What you see | the dashboard, always | the dashboard until a key or the button, then the tty1 login; back after logout or a minute idle |
| Unit | `opiz13d.service` | `getty@tty1` with the drop-in `opiz13-console.conf` |
| Errors in | `journalctl -u opiz13d` | `journalctl -u getty@tty1` |
| Restart after `make install` | `sudo systemctl restart opiz13d` | `sudo systemctl restart getty@tty1` |

Both run the same `/usr/local/bin/opiz13d`, and only one may run. The drop-in declares
`Conflicts=opiz13d.service`, so starting either one stops the other; what's left is
to keep the service from starting at boot when you use console mode.

**Service mode:**

```sh
sudo rm -f /etc/systemd/system/getty@tty1.service.d/opiz13-console.conf   # if console mode was set up
sudo systemctl daemon-reload && sudo systemctl restart getty@tty1
sudo systemctl enable --now opiz13d
```

**Console mode:**

```sh
sudo systemctl disable --now opiz13d
sudo install -D -m 644 opiz13-console.conf /etc/systemd/system/getty@tty1.service.d/opiz13-console.conf
sudo systemctl daemon-reload && sudo systemctl restart getty@tty1
```

Which one is on:

```sh
systemctl is-enabled opiz13d                                    # enabled = service mode
ls /etc/systemd/system/getty@tty1.service.d/opiz13-console.conf # present = console mode
```

If the console dashboard doesn't appear and tty1 goes straight to the login prompt,
the dashboard failed to start: `journalctl -u getty@tty1 -b | grep opiz13d` says why
(a `display in use` error means the service is running too).

## opiz13d and opiz13-bench

The bench tools drive the hardware directly through spidev, so they need the bench
SPI overlay in place of `opiz13.dts` (see `bringup/README.md`), and they share I2C3
and the GPIO lines with opiz13d. Stop both modes before bench tests.

# opiz13-leds

The ten status LEDs (`kernel/drivers/opiz13-595`, `leds-opiz13`), each showing its part
of the system, like the indicators on a mainframe service panel. A service of its own,
not part of opiz13d: in console mode opiz13d turns into agetty at the first key, and
the LEDs must keep going. It runs in either dashboard mode.

One colour code on every LED:

| Colour | Means |
| --- | --- |
| off | absent, down or switched off |
| green | up and healthy; activity flashes it brighter (blinks at 5 Hz while busy) |
| amber | up but not ready, or getting full |
| red | something is wrong |

| LED | Shows |
| --- | --- |
| WIFI | wireless interface up; flashes on packets |
| ZBEE | a program holds the E18's UART (a Zigbee stack); flashes on bytes |
| BT | Bluetooth adapter present and not blocked (rfkill) |
| ETH | wired interface up; flashes on packets |
| E18 | E18 module powered (595 Q1) |
| CCS811 | module powered and answering on I2C3; amber for its 20-minute run-in |
| BMP280 | module powered and answering on I2C3 |
| SD | SD card present; flashes on I/O |
| FLASH | SPI NOR flash present; flashes on I/O |
| RAM | memory in use: green under 75 %, amber under 90 %, red above |

Brightness: 120 of 255 at most (`--max`), idle green at half that. The driver's
`max_level` scales all of it.

It reads sysfs and procfs only (state once a second, activity ten times a second) and
writes `multi_intensity` and `brightness` only when they change. Module power comes from
the 595 driver's read-only `outputs` file, since the power lines belong to whoever
switches them (opiz13d, for the sensors). The sensors are probed on I2C3 only while
powered, and only by reading their ID registers.

```sh
sudo opiz13-leds --status                 # what each LED would show, once; LEDs untouched
sudo systemctl enable --now opiz13-leds   # after make && sudo make install
journalctl -u opiz13-leds                 # errors
```

While it runs, it owns the LEDs: it sets every trigger to `none`. To try LEDs by hand
(`kernel/README.md`), `sudo systemctl stop opiz13-leds` first; stopping it leaves every
LED dark.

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
sudo opiz13-chime boot              # also shutdown, logon, logoff, alarm, err
sudo opiz13-chime tone 2700 500 1   # 2.7 kHz for 0.5 s on buzzer 1
sudo opiz13-chime play my.tune
opiz13-chime print boot             # what a tune plays, as text (no buzzers needed)
```

A tune is plain text: `tempo 120`, then `v1:` and `v2:` lines of notes such as
`c7/8` (letter, `#` or `b`, octave with a4 = 440 Hz, `/` length, `.` for dotted) and
`r/4` rests, and optionally `buzzers both` to play on both buzzers even when only one
is set. The buzzers are loudest in octaves 6 and 7. The format is described at the
top of `tools/chime.cpp`; `print` shows exactly when each buzzer starts and stops.

Turn the sounds on (after `make && sudo make install`):

```sh
# boot and shutdown/reboot
sudo systemctl enable opiz13-chime

# CPU temperature alarm: 85 C, repeated every 30 s while hot, quiet under 80 C
sudo systemctl enable --now opiz13-chime-watch
```

Logon, logoff and a wrong password, on the console only. These go in the console
login's own PAM file, so SSH and sudo (their own PAM files) stay quiet. Keep an SSH
session open while you edit it: a typo here can stop console logins, never SSH ones.

```sh
sudo nano /etc/pam.d/login
```

Replace the line `@include common-auth` with the first two lines, and add the third at
the end of the file:

```
auth [success=1 default=bad] substack common-auth
auth optional pam_exec.so quiet /usr/local/bin/opiz13-chime --pam
session optional pam_exec.so quiet /usr/local/bin/opiz13-chime --pam
```

The password check runs as before. When it fails, `default=bad` keeps the failure (with
its original error) and PAM goes on to the next line, which plays `err`; when it passes,
`success=1` skips that line. A line after a failure can't make it a success, so this
can't let a wrong password in. Then test: log out on the console, type a wrong
password (err), then the right one (logon), then log out (logoff).

`--pam` answers pam_exec at once and plays in the background, so a login never waits
for the sound. To undo, put `@include common-auth` back and delete the other lines.

## One buzzer or both

All sounds play on both buzzers by default, two voices. If one buzzer sounds bad, play
on the other only: each tune then plays its first voice there and drops the second.
The setting is in `/etc/opiz13/chime.conf` and holds for the boot, shutdown and PAM sounds.
The alarm is the exception: its tunes say `buzzers both`, so it always plays on both,
the buzzers taking turns, and an overheating box is never quiet. Any tune can carry
that line.

```sh
sudo opiz13-chime tone 2700 500 1   # compare: buzzer 1 ...
sudo opiz13-chime tone 2700 500 2   # ... and buzzer 2
sudo opiz13-chime buzzers 1         # only buzzer 1 from now on; also 2, or both
opiz13-chime buzzers                # which is set
```

`tone` and `sweep` always use the buzzer you name, so they still test either one.

## Working on the sounds

Every sound has alternatives in `sounds/` (installed to `/usr/local/share/opiz13/sounds`):
25 of them, each with a one-line description. Hear them on the box and pick:

```sh
opiz13-chime list                  # each sound, its options, [the one playing now]; the first is the built-in
sudo opiz13-chime demo boot        # every boot option, named as it plays; no NAME = all sounds
sudo opiz13-chime play boot tada   # just one (or: play tada, when only one sound has it)
sudo opiz13-chime use boot ipl     # boot plays ipl from now on
sudo opiz13-chime use boot blip    # back to the built-in one (each built-in has a name: list shows it)
```

`use` writes `/etc/opiz13/sounds/<sound>.tune`; edit that file to tweak a sound
further, no rebuild needed (`opiz13-chime show NAME` prints the compiled-in one to start
from). To add an idea to the library, drop a `<sound>-<option>.tune` file into `sounds/`
with a `# description` first line, then `make && sudo make install`.

To find the notes each buzzer plays loudest, step it through frequencies and note
where it gets loud:

```sh
sudo opiz13-chime sweep 1              # 500-5000 Hz in 100 Hz steps; also: sweep 2
sudo opiz13-chime sweep 1 2000 4000 50 # a closer look
```
