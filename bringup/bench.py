#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""OPiZ13 face board bench tests, run from userspace on the Orange Pi.

Needs: python3-libgpiod (v2 API), python3-spidev, and the overlay
overlays/opiz13-bench-spi1.dts loaded. Run as root (or as a user in the
gpio and spi groups).

Each command takes the lines it needs, runs, and releases them. When the
script exits the 3V3 rail may switch off again; that's expected.
"""

import argparse
import glob
import os
import sys
import time

try:
    import gpiod
    from gpiod.line import Bias, Direction, Edge, Value
except ImportError:
    sys.exit("python3-libgpiod (v2) missing: sudo apt install python3-libgpiod")

try:
    import spidev
except ImportError:
    sys.exit("python3-spidev missing: sudo apt install python3-spidev")

# --- pin map (H616 line offset = bank * 32 + pin; PC = bank 2, PH = bank 7) --
FAN1 = 69       # PC5,  header 13
LED_GATE = 70   # PC6,  header 11, wired to 595 MR# after the bodge
BUZZ2 = 71      # PC7,  header 22
OLED_DC = 72    # PC8,  header 15
RAIL_3V3 = 73   # PC9,  header 7
BUZZ1 = 74      # PC10, header 26
FAN2 = 75       # PC11, header 12
OLED_RST = 78   # PC14, header 18
LATCH_595 = 79  # PC15, header 16, 595 STCP
BUTTON = 232    # PH8,  header 21, SPI1 MISO repurposed by the button bodge

# 595 outputs (byte bit n drives Qn)
Q_E18_PWR = 1
Q_E18_RST = 2   # lifted by the 5 V bodge, not connected any more
Q_BMP280_PWR = 3
Q_CCS811_PWR = 4

LED_NAMES = ["WIFI", "ZBEE", "BT", "ETH", "E18",
             "CCS811", "BMP280", "SD", "FLASH", "RAM"]
STATE_595 = "/tmp/opiz13-595.state"

OUT_LOW = gpiod.LineSettings(direction=Direction.OUTPUT,
                             output_value=Value.INACTIVE)
OUT_HIGH = gpiod.LineSettings(direction=Direction.OUTPUT,
                              output_value=Value.ACTIVE)


def main_chip():
    """Return the /dev/gpiochipN of the H616 main pin controller."""
    for path in sorted(glob.glob("/dev/gpiochip*")):
        try:
            with gpiod.Chip(path) as chip:
                if chip.get_info().label.startswith("300b000"):
                    return path
        except OSError:
            continue
    sys.exit("H616 main pinctrl (300b000.pinctrl) not found among /dev/gpiochip*")


def request(lines, consumer="opiz13-bench"):
    """lines: {offset: LineSettings}"""
    return gpiod.request_lines(main_chip(), consumer=consumer, config=lines)


def spi_bus():
    """Find the spidev bus that has both CS0 (OLED) and CS1 (panel)."""
    for dev1 in sorted(glob.glob("/dev/spidev*.1")):
        bus = int(dev1[len("/dev/spidev"):].split(".")[0])
        if os.path.exists(f"/dev/spidev{bus}.0"):
            return bus
    sys.exit("No /dev/spidevN.0 + N.1 pair. Is opiz13-bench-spi1.dts loaded?")


def open_spi(cs, speed_hz):
    spi = spidev.SpiDev()
    spi.open(spi_bus(), cs)
    spi.mode = 0
    spi.max_speed_hz = speed_hz
    if cs == 1:
        try:
            spi.no_cs = True   # CS1 isn't routed anyway; MR# is our gate
        except OSError:
            pass
    return spi


# --- 595 ---------------------------------------------------------------------

def load_595():
    try:
        with open(STATE_595) as f:
            return int(f.read().strip(), 0)
    except (OSError, ValueError):
        return 0


def write_595(req, spi, value):
    """MR# high, shift one byte, latch, MR# low. Q7S only shifts out zeros."""
    req.set_value(LED_GATE, Value.ACTIVE)
    spi.xfer2([value & 0xFF])
    req.set_value(LATCH_595, Value.ACTIVE)
    req.set_value(LATCH_595, Value.INACTIVE)
    req.set_value(LED_GATE, Value.INACTIVE)
    with open(STATE_595, "w") as f:
        f.write(f"0x{value & 0xFF:02x}\n")


# --- LEDs --------------------------------------------------------------------

COLOURS = {
    "off": (0, 0, 0),
    "red": (1, 0, 0),
    "green": (0, 1, 0),
    "blue": (0, 0, 1),
    "white": (1, 1, 1),
}


def led_frame(rgb_list, order="GRB"):
    """rgb_list: [(r, g, b)] with 16-bit values. 4 SPI bits per LED bit:
    1000 for 0, 1100 for 1, so one byte carries two LED bits."""
    bits = []
    for r, g, b in rgb_list:
        chan = {"R": r, "G": g, "B": b}
        for c in order:
            v = chan[c] & 0xFFFF
            bits.extend((v >> i) & 1 for i in range(15, -1, -1))
    out = []
    for i in range(0, len(bits), 2):
        hi = 0xC if bits[i] else 0x8
        lo = 0xC if bits[i + 1] else 0x8
        out.append((hi << 4) | lo)
    return out


def send_leds(req, spi, rgb_list, order):
    frame = led_frame(rgb_list, order) + [0x00]   # extra byte flushes Q7S
    req.set_value(LED_GATE, Value.ACTIVE)
    spi.xfer2(frame)
    req.set_value(LED_GATE, Value.INACTIVE)       # MR# low = LED reset
    time.sleep(0.001)


def pattern(name, level):
    if name == "rainbow":
        wheel = [(1, 0, 0), (1, 1, 0), (0, 1, 0), (0, 1, 1), (0, 0, 1), (1, 0, 1)]
        return [tuple(c * level for c in wheel[i % 6]) for i in range(10)]
    if name == "walk":
        return None
    r, g, b = COLOURS[name]
    return [(r * level, g * level, b * level)] * 10


# --- commands ----------------------------------------------------------------

def cmd_info(a):
    print("gpiochip:", main_chip())
    print("spi bus :", spi_bus())
    print("595 state (last written by this script):", hex(load_595()))


def cmd_rail(a):
    with request({RAIL_3V3: OUT_HIGH if a.state == "on" else OUT_LOW}):
        input(f"3V3 rail {a.state}. Press Enter to release... ")


def cmd_595(a):
    value = int(a.value, 0)
    spi = open_spi(1, a.speed)
    with request({RAIL_3V3: OUT_HIGH, LED_GATE: OUT_LOW, LATCH_595: OUT_LOW}) as req:
        write_595(req, spi, value)
        input(f"595 = 0x{value:02x}. Press Enter to release... ")


def cmd_modules(a):
    spi = open_spi(1, a.speed)
    steps = [(Q_E18_PWR, "E18 power LED (LED5)"),
             (Q_BMP280_PWR, "BMP280 power LED (LED11)"),
             (Q_CCS811_PWR, "CCS811 power LED (LED12)")]
    with request({RAIL_3V3: OUT_HIGH, LED_GATE: OUT_LOW, LATCH_595: OUT_LOW}) as req:
        for bit, what in steps:
            write_595(req, spi, 1 << bit)
            input(f"Q{bit} on: {what} should be lit, others off. Enter for next... ")
        write_595(req, spi, 0)
        print("All module outputs off.")


def cmd_leds(a):
    spi = open_spi(1, a.speed)
    level = a.level
    with request({RAIL_3V3: OUT_HIGH, LED_GATE: OUT_LOW}) as req:
        if a.pattern == "walk":
            for i, name in enumerate(LED_NAMES):
                frame = [(0, 0, 0)] * 10
                frame[i] = (level, level, level)
                send_leds(req, spi, frame, a.order)
                input(f"Only LED {i} ({name}) should be white. Enter for next... ")
            send_leds(req, spi, [(0, 0, 0)] * 10, a.order)
            return
        send_leds(req, spi, pattern(a.pattern, level), a.order)
        input(f"LEDs: {a.pattern}. Press Enter to release... ")


def cmd_scope(a):
    """Resend a frame every 10 ms: trigger on Q7S (595 pin 9)."""
    spi = open_spi(1, a.speed)
    frame = [(a.level, 0, 0)] + [(0, 0, 0)] * 9
    print("Sending a red frame to LED 0 every 10 ms. Ctrl-C to stop.")
    print("Expect at Q7S: 5 V pulses, ~1/4 bit period for 0 and ~1/2 for 1.")
    with request({RAIL_3V3: OUT_HIGH, LED_GATE: OUT_LOW}) as req:
        try:
            while True:
                send_leds(req, spi, frame, a.order)
                time.sleep(0.01)
        except KeyboardInterrupt:
            pass


def cmd_gate(a):
    """LEDs set once, then OLED and 595 traffic: the LEDs must not change."""
    panel = open_spi(1, a.speed)
    oled = open_spi(0, 8_000_000)
    lines = {RAIL_3V3: OUT_HIGH, LED_GATE: OUT_LOW, LATCH_595: OUT_LOW,
             OLED_DC: OUT_LOW, OLED_RST: OUT_HIGH}
    with request(lines) as req:
        send_leds(req, panel, pattern("blue", a.level), a.order)
        state = load_595()
        print("LEDs set to blue. Hammering SPI1 for 5 s: OLED NOPs + 595 rewrites.")
        end = time.monotonic() + 5
        n = 0
        while time.monotonic() < end:
            oled.xfer2([0xE3] * 256)   # SSD1306 NOP command, DC low
            write_595(req, panel, state)
            n += 1
        print(f"{n} rounds sent. Did any LED flicker or change colour? It shouldn't.")
        input("Press Enter to release... ")


def cmd_button(a):
    settings = gpiod.LineSettings(direction=Direction.INPUT, bias=Bias.DISABLED,
                                  edge_detection=Edge.BOTH)
    print(f"Watching PH8 for {a.seconds} s. Press the button a few times.")
    presses = edges = 0
    with request({BUTTON: settings}) as req:
        end = time.monotonic() + a.seconds
        last = None
        while (left := end - time.monotonic()) > 0:
            if not req.wait_edge_events(left):
                break
            for ev in req.read_edge_events():
                edges += 1
                rising = ev.event_type == gpiod.EdgeEvent.Type.RISING_EDGE
                gap = "" if last is None else f"  +{(ev.timestamp_ns - last) / 1e6:.2f} ms"
                last = ev.timestamp_ns
                if rising:
                    presses += 1
                print(("rise" if rising else "fall") + gap)
    print(f"{edges} edges, {presses} rising. More than 2 edges per press = bounce.")


def cmd_buzz(a):
    pin = BUZZ1 if a.which == 1 else BUZZ2
    with request({pin: OUT_LOW}) as req:
        print(f"Buzzer {a.which}: held high 0.7 s.")
        req.set_value(pin, Value.ACTIVE)
        time.sleep(0.7)
        req.set_value(pin, Value.INACTIVE)
        time.sleep(0.5)
        print(f"Buzzer {a.which}: 1 kHz square wave 0.7 s.")
        end = time.monotonic() + 0.7
        while time.monotonic() < end:
            req.set_value(pin, Value.ACTIVE)
            time.sleep(0.0005)
            req.set_value(pin, Value.INACTIVE)
            time.sleep(0.0005)
    print("Continuous tone on the first part = active buzzer.")
    print("Only a click, then a tone on the second part = passive buzzer.")


def cmd_fan(a):
    pin = FAN1 if a.which == 1 else FAN2
    with request({pin: OUT_HIGH}):
        print(f"Fan {a.which} on for {a.seconds} s (and its indicator LED).")
        time.sleep(a.seconds)


def cmd_e18(a):
    spi = open_spi(1, a.speed)
    state = load_595()
    with request({RAIL_3V3: OUT_HIGH, LED_GATE: OUT_LOW, LATCH_595: OUT_LOW}) as req:
        if a.action in ("off", "cycle"):
            state &= ~(1 << Q_E18_PWR)
            write_595(req, spi, state)
            print("E18 power off.")
            if a.action == "cycle":
                time.sleep(1)
        if a.action in ("on", "cycle"):
            state |= 1 << Q_E18_PWR
            write_595(req, spi, state)
            print("E18 power on. Talk to it on UART5 now (e.g. picocom -b 115200).")
        input("Press Enter to release (the rail may drop and power it off)... ")


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--speed", type=int, default=3_200_000,
                   help="SPI clock for the panel device, Hz (default 3.2 MHz)")
    p.add_argument("--order", default="GRB",
                   help="LED channel order, check the WS2816B datasheet (default GRB)")
    p.add_argument("--level", type=lambda s: int(s, 0), default=0x0800,
                   help="16-bit LED brightness per channel (default 0x0800)")
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("info", help="show detected gpiochip and spidev bus").set_defaults(fn=cmd_info)
    s = sub.add_parser("rail", help="switch the 3V3 rail")
    s.add_argument("state", choices=["on", "off"])
    s.set_defaults(fn=cmd_rail)
    s = sub.add_parser("595", help="write one byte to the 595 and latch it")
    s.add_argument("value", help="e.g. 0x08")
    s.set_defaults(fn=cmd_595)
    sub.add_parser("modules", help="step the module power switches").set_defaults(fn=cmd_modules)
    s = sub.add_parser("leds", help="send a frame through Q7S")
    s.add_argument("pattern", nargs="?", default="rainbow",
                   choices=list(COLOURS) + ["rainbow", "walk"])
    s.set_defaults(fn=cmd_leds)
    sub.add_parser("scope", help="repeat a frame for the scope").set_defaults(fn=cmd_scope)
    sub.add_parser("gate", help="check SPI traffic can't reach the LEDs").set_defaults(fn=cmd_gate)
    s = sub.add_parser("button", help="watch PH8 edges")
    s.add_argument("seconds", nargs="?", type=float, default=20)
    s.set_defaults(fn=cmd_button)
    s = sub.add_parser("buzz", help="tell active from passive buzzers")
    s.add_argument("which", type=int, choices=[1, 2])
    s.set_defaults(fn=cmd_buzz)
    s = sub.add_parser("fan", help="run a fan")
    s.add_argument("which", type=int, choices=[1, 2])
    s.add_argument("seconds", nargs="?", type=float, default=3)
    s.set_defaults(fn=cmd_fan)
    s = sub.add_parser("e18", help="switch the Zigbee module's power")
    s.add_argument("action", choices=["on", "off", "cycle"])
    s.set_defaults(fn=cmd_e18)

    a = p.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
