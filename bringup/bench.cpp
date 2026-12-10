// SPDX-License-Identifier: MIT
//
// OPiZ13 face board bench tests, run on the Orange Pi.
//
// Talks straight to the kernel: the GPIO character device v2 uAPI
// (linux/gpio.h) and spidev (linux/spi/spidev.h). No libraries.
// Needs the overlay overlays/opiz13-bench-spi1.dts loaded. Run as root.
//
// Each command takes the lines it needs, runs, and releases them. When the
// program exits the 3V3 rail may switch off again; that's expected.

#include <linux/gpio.h>
#include <linux/spi/spidev.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

// --- pin map (H616 line offset = bank * 32 + pin; PC = bank 2, PH = bank 7) --
constexpr unsigned FAN1 = 69;       // PC5,  header 13
constexpr unsigned LED_GATE = 70;   // PC6,  header 11, wired to 595 MR# after the bodge
constexpr unsigned BUZZ2 = 71;      // PC7,  header 22
constexpr unsigned OLED_DC = 72;    // PC8,  header 15
constexpr unsigned RAIL_3V3 = 73;   // PC9,  header 7
constexpr unsigned BUZZ1 = 74;      // PC10, header 26
constexpr unsigned FAN2 = 75;       // PC11, header 12
constexpr unsigned OLED_RST = 78;   // PC14, header 18
constexpr unsigned LATCH_595 = 79;  // PC15, header 16, 595 STCP
constexpr unsigned BUTTON = 232;    // PH8,  header 21, SPI1 MISO repurposed

// 595 outputs (byte bit n drives Qn)
constexpr int Q_E18_PWR = 1;
constexpr int Q_BMP280_PWR = 3;
constexpr int Q_CCS811_PWR = 4;

constexpr std::array<const char*, 10> LED_NAMES = {
    "WIFI", "ZBEE", "BT", "ETH", "E18", "CCS811", "BMP280", "SD", "FLASH", "RAM"};
constexpr const char* STATE_595 = "/tmp/opiz13-595.state";

[[noreturn]] void die(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

void wait_enter(const std::string& prompt) {
    std::cout << prompt << std::flush;
    std::string line;
    std::getline(std::cin, line);
}

// --- GPIO --------------------------------------------------------------------

std::string main_chip() {
    for (const auto& e : fs::directory_iterator("/dev")) {
        const auto name = e.path().filename().string();
        if (name.rfind("gpiochip", 0) != 0) continue;
        int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        gpiochip_info info{};
        bool match = ::ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) == 0 &&
                     std::string(info.label).rfind("300b000", 0) == 0;
        ::close(fd);
        if (match) return e.path().string();
    }
    throw std::runtime_error("H616 main pinctrl (300b000.pinctrl) not found");
}

// One request for a set of lines that share direction flags.
class Lines {
public:
    // outputs: offset -> initial value
    static Lines outputs(const std::map<unsigned, bool>& lines) {
        std::vector<unsigned> offs;
        std::vector<bool> init;
        for (auto [o, v] : lines) { offs.push_back(o); init.push_back(v); }
        return Lines(offs, GPIO_V2_LINE_FLAG_OUTPUT, init);
    }
    static Lines input_edges(unsigned offset) {
        return Lines({offset}, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED |
                                   GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING,
                     {});
    }

    Lines(Lines&& o) noexcept : fd_(std::exchange(o.fd_, -1)), offs_(std::move(o.offs_)) {}
    Lines(const Lines&) = delete;
    ~Lines() { if (fd_ >= 0) ::close(fd_); }

    void set(unsigned offset, bool value) {
        gpio_v2_line_values v{};
        const uint64_t bit = 1ULL << index(offset);
        v.mask = bit;
        v.bits = value ? bit : 0;
        if (::ioctl(fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0) die("set line value");
    }

    // Waits up to `timeout` for one edge. Returns false on timeout.
    bool wait_edge(std::chrono::milliseconds timeout, gpio_v2_line_event& ev) {
        pollfd p{fd_, POLLIN, 0};
        int r = ::poll(&p, 1, static_cast<int>(timeout.count()));
        if (r < 0) die("poll");
        if (r == 0) return false;
        if (::read(fd_, &ev, sizeof ev) != sizeof ev) die("read edge event");
        return true;
    }

private:
    Lines(const std::vector<unsigned>& offs, uint64_t flags, const std::vector<bool>& init)
        : offs_(offs) {
        gpio_v2_line_request req{};
        for (size_t i = 0; i < offs.size(); ++i) req.offsets[i] = offs[i];
        req.num_lines = static_cast<uint32_t>(offs.size());
        std::strncpy(req.consumer, "opiz13-bench", sizeof req.consumer - 1);
        req.config.flags = flags;
        if (!init.empty()) {
            auto& a = req.config.attrs[0];
            a.attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
            for (size_t i = 0; i < init.size(); ++i) {
                a.mask |= 1ULL << i;
                if (init[i]) a.attr.values |= 1ULL << i;
            }
            req.config.num_attrs = 1;
        }
        int chip = ::open(main_chip().c_str(), O_RDWR | O_CLOEXEC);
        if (chip < 0) die("open gpiochip");
        int r = ::ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &req);
        ::close(chip);
        if (r < 0) die("request lines (busy? another program or the overlay may own them)");
        fd_ = req.fd;
    }

    size_t index(unsigned offset) const {
        auto it = std::find(offs_.begin(), offs_.end(), offset);
        if (it == offs_.end()) throw std::logic_error("line not in this request");
        return static_cast<size_t>(it - offs_.begin());
    }

    int fd_ = -1;
    std::vector<unsigned> offs_;
};

// --- SPI ---------------------------------------------------------------------

int spi_bus() {
    for (int bus = 0; bus < 8; ++bus)
        if (fs::exists("/dev/spidev" + std::to_string(bus) + ".0") &&
            fs::exists("/dev/spidev" + std::to_string(bus) + ".1"))
            return bus;
    throw std::runtime_error("no /dev/spidevN.0 + N.1 pair; is opiz13-bench-spi1.dts loaded?");
}

class Spi {
public:
    Spi(int cs, uint32_t speed_hz) : speed_(speed_hz) {
        const auto path = "/dev/spidev" + std::to_string(spi_bus()) + "." + std::to_string(cs);
        fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd_ < 0) die("open " + path);
        uint32_t mode = SPI_MODE_0;
        // CS1 isn't routed to any pin; MR# is the real gate. Ask for no CS if
        // the controller supports it, otherwise the unrouted CS1 is harmless.
        if (cs == 1) {
            uint32_t no_cs = mode | SPI_NO_CS;
            if (::ioctl(fd_, SPI_IOC_WR_MODE32, &no_cs) == 0) mode = no_cs;
        }
        if (::ioctl(fd_, SPI_IOC_WR_MODE32, &mode) < 0) die("set SPI mode");
        if (::ioctl(fd_, SPI_IOC_WR_MAX_SPEED_HZ, &speed_) < 0) die("set SPI speed");
    }
    Spi(const Spi&) = delete;
    ~Spi() { if (fd_ >= 0) ::close(fd_); }

    void write(const std::vector<uint8_t>& buf) {
        spi_ioc_transfer t{};
        t.tx_buf = reinterpret_cast<uintptr_t>(buf.data());
        t.len = static_cast<uint32_t>(buf.size());
        t.speed_hz = speed_;
        t.bits_per_word = 8;
        if (::ioctl(fd_, SPI_IOC_MESSAGE(1), &t) < 0) die("SPI transfer");
    }

private:
    int fd_ = -1;
    uint32_t speed_;
};

// --- 595 ---------------------------------------------------------------------

uint8_t load_595() {
    std::ifstream f(STATE_595);
    unsigned v = 0;
    if (f >> std::hex >> v) return static_cast<uint8_t>(v);
    return 0;
}

// MR# high, shift one byte, latch, MR# low. The shift register starts at zero
// (MR# held it cleared), so Q7S only ever shifts out zeros: LEDs see nothing.
void write_595(Lines& gpio, Spi& spi, uint8_t value) {
    gpio.set(LED_GATE, true);
    spi.write({value});
    gpio.set(LATCH_595, true);
    gpio.set(LATCH_595, false);
    gpio.set(LED_GATE, false);
    std::ofstream(STATE_595) << std::hex << unsigned(value) << '\n';
}

// --- LEDs --------------------------------------------------------------------

struct Rgb { uint16_t r, g, b; };

struct Options {
    uint32_t speed = 3'200'000;
    std::string order = "GRB";
    uint16_t level = 0x0800;
};

// 4 SPI bits per LED bit: 1000 for 0, 1100 for 1. One byte carries two LED bits.
std::vector<uint8_t> led_frame(const std::vector<Rgb>& leds, const std::string& order) {
    std::vector<int> bits;
    for (const auto& led : leds)
        for (char c : order) {
            const uint16_t v = c == 'R' ? led.r : c == 'G' ? led.g : led.b;
            for (int i = 15; i >= 0; --i) bits.push_back((v >> i) & 1);
        }
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < bits.size(); i += 2)
        out.push_back(static_cast<uint8_t>(((bits[i] ? 0xC : 0x8) << 4) | (bits[i + 1] ? 0xC : 0x8)));
    return out;
}

void send_leds(Lines& gpio, Spi& spi, const std::vector<Rgb>& leds, const std::string& order) {
    auto frame = led_frame(leds, order);
    frame.push_back(0x00);           // pushes the last 8 bits out of Q7S
    gpio.set(LED_GATE, true);
    spi.write(frame);
    gpio.set(LED_GATE, false);       // MR# low: Q7S low = LED reset
    std::this_thread::sleep_for(1ms);
}

std::vector<Rgb> pattern(const std::string& name, uint16_t l) {
    if (name == "rainbow") {
        const std::array<Rgb, 6> wheel = {{{l, 0, 0}, {l, l, 0}, {0, l, 0},
                                            {0, l, l}, {0, 0, l}, {l, 0, l}}};
        std::vector<Rgb> v;
        for (int i = 0; i < 10; ++i) v.push_back(wheel[i % 6]);
        return v;
    }
    const std::map<std::string, Rgb> colours = {
        {"off", {0, 0, 0}}, {"red", {l, 0, 0}}, {"green", {0, l, 0}},
        {"blue", {0, 0, l}}, {"white", {l, l, l}}};
    auto it = colours.find(name);
    if (it == colours.end()) throw std::invalid_argument("unknown pattern: " + name);
    return std::vector<Rgb>(10, it->second);
}

// --- commands ----------------------------------------------------------------

void cmd_info() {
    std::cout << "gpiochip: " << main_chip() << "\n"
              << "spi bus : " << spi_bus() << "\n"
              << "595 state (last written by this tool): 0x" << std::hex
              << unsigned(load_595()) << std::dec << "\n";
}

void cmd_rail(bool on) {
    auto g = Lines::outputs({{RAIL_3V3, on}});
    wait_enter(std::string("3V3 rail ") + (on ? "on" : "off") + ". Enter to release... ");
}

void cmd_595(const Options& o, uint8_t value) {
    Spi spi(1, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}});
    write_595(g, spi, value);
    char buf[64];
    std::snprintf(buf, sizeof buf, "595 = 0x%02x. Enter to release... ", value);
    wait_enter(buf);
}

void cmd_modules(const Options& o) {
    Spi spi(1, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}});
    const std::pair<int, const char*> steps[] = {
        {Q_E18_PWR, "E18 power LED (LED5)"},
        {Q_BMP280_PWR, "BMP280 power LED (LED11)"},
        {Q_CCS811_PWR, "CCS811 power LED (LED12)"}};
    for (auto [bit, what] : steps) {
        write_595(g, spi, static_cast<uint8_t>(1u << bit));
        wait_enter("Q" + std::to_string(bit) + " on: " + what +
                   " should be lit, others off. Enter for next... ");
    }
    write_595(g, spi, 0);
    std::cout << "All module outputs off.\n";
}

void cmd_leds(const Options& o, const std::string& name) {
    Spi spi(1, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}});
    if (name == "walk") {
        for (size_t i = 0; i < LED_NAMES.size(); ++i) {
            std::vector<Rgb> f(10, Rgb{0, 0, 0});
            f[i] = {o.level, o.level, o.level};
            send_leds(g, spi, f, o.order);
            wait_enter("Only LED " + std::to_string(i) + " (" + LED_NAMES[i] +
                       ") should be white. Enter for next... ");
        }
        send_leds(g, spi, pattern("off", 0), o.order);
        return;
    }
    send_leds(g, spi, pattern(name, o.level), o.order);
    wait_enter("LEDs: " + name + ". Enter to release... ");
}

void cmd_scope(const Options& o) {
    Spi spi(1, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}});
    std::vector<Rgb> f(10, Rgb{0, 0, 0});
    f[0] = {o.level, 0, 0};
    std::cout << "Sending a red frame to LED 0 every 10 ms for 60 s. Trigger on Q7S (595 pin 9).\n"
                 "Expect 5 V pulses: about 1/4 of the bit period for 0, 1/2 for 1.\n";
    const auto end = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < end) {
        send_leds(g, spi, f, o.order);
        std::this_thread::sleep_for(10ms);
    }
}

void cmd_gate(const Options& o) {
    Spi panel(1, o.speed);
    Spi oled(0, 8'000'000);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false},
                             {OLED_DC, false}, {OLED_RST, true}});
    send_leds(g, panel, pattern("blue", o.level), o.order);
    const uint8_t state = load_595();
    const std::vector<uint8_t> nops(256, 0xE3);   // SSD1306 NOP command, DC low
    std::cout << "LEDs set to blue. Hammering SPI1 for 5 s: OLED NOPs + 595 rewrites.\n";
    const auto end = std::chrono::steady_clock::now() + 5s;
    int n = 0;
    while (std::chrono::steady_clock::now() < end) {
        oled.write(nops);
        write_595(g, panel, state);
        ++n;
    }
    std::cout << n << " rounds sent. Did any LED flicker or change colour? It shouldn't.\n";
    wait_enter("Enter to release... ");
}

void cmd_button(int seconds) {
    auto g = Lines::input_edges(BUTTON);
    std::cout << "Watching PH8 for " << seconds << " s. Press the button a few times.\n";
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    int edges = 0, presses = 0;
    uint64_t last = 0;
    for (;;) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            end - std::chrono::steady_clock::now());
        if (left <= 0ms) break;
        gpio_v2_line_event ev{};
        if (!g.wait_edge(left, ev)) break;
        ++edges;
        const bool rising = ev.id == GPIO_V2_LINE_EVENT_RISING_EDGE;
        if (rising) ++presses;
        std::printf("%s", rising ? "rise" : "fall");
        if (last) std::printf("  +%.2f ms", double(ev.timestamp_ns - last) / 1e6);
        std::printf("\n");
        last = ev.timestamp_ns;
    }
    std::cout << edges << " edges, " << presses << " rising. More than 2 edges per press = bounce.\n";
}

void cmd_buzz(int which) {
    const unsigned pin = which == 1 ? BUZZ1 : BUZZ2;
    auto g = Lines::outputs({{pin, false}});
    std::cout << "Buzzer " << which << ": held high 0.7 s.\n";
    g.set(pin, true);
    std::this_thread::sleep_for(700ms);
    g.set(pin, false);
    std::this_thread::sleep_for(500ms);
    std::cout << "Buzzer " << which << ": 1 kHz square wave 0.7 s.\n";
    const auto end = std::chrono::steady_clock::now() + 700ms;
    while (std::chrono::steady_clock::now() < end) {
        g.set(pin, true);
        std::this_thread::sleep_for(500us);
        g.set(pin, false);
        std::this_thread::sleep_for(500us);
    }
    std::cout << "Continuous tone on the first part = active buzzer.\n"
                 "Only a click, then a tone on the second part = passive buzzer.\n";
}

void cmd_fan(int which, int seconds) {
    auto g = Lines::outputs({{which == 1 ? FAN1 : FAN2, true}});
    std::cout << "Fan " << which << " on for " << seconds << " s (and its indicator LED).\n";
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
}

void cmd_e18(const Options& o, const std::string& action) {
    Spi spi(1, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}});
    uint8_t state = load_595();
    if (action == "off" || action == "cycle") {
        state &= static_cast<uint8_t>(~(1u << Q_E18_PWR));
        write_595(g, spi, state);
        std::cout << "E18 power off.\n";
        if (action == "cycle") std::this_thread::sleep_for(1s);
    }
    if (action == "on" || action == "cycle") {
        state |= static_cast<uint8_t>(1u << Q_E18_PWR);
        write_595(g, spi, state);
        std::cout << "E18 power on. Talk to it on UART5 now (e.g. picocom -b 115200).\n";
    }
    wait_enter("Enter to release (the rail may drop and power it off)... ");
}

void usage() {
    std::cout <<
        "usage: opiz13-bench [--speed HZ] [--order GRB] [--level 0x0800] COMMAND [ARGS]\n"
        "\n"
        "  info                     detected gpiochip and spidev bus\n"
        "  rail on|off              switch the 3V3 rail\n"
        "  595 BYTE                 write one byte to the 595 and latch it (e.g. 0x08)\n"
        "  modules                  step the module power switches\n"
        "  leds [PATTERN]           off|red|green|blue|white|rainbow|walk (default rainbow)\n"
        "  scope                    repeat a frame for 60 s, scope on Q7S\n"
        "  gate                     check SPI traffic can't reach the LEDs\n"
        "  button [SECONDS]         watch PH8 edges (default 20 s)\n"
        "  buzz 1|2                 tell active from passive buzzers\n"
        "  fan 1|2 [SECONDS]        run a fan (default 3 s)\n"
        "  e18 on|off|cycle         switch the Zigbee module's power\n"
        "\n"
        "  --speed HZ               SPI clock for the panel device (default 3200000)\n"
        "  --order ORDER            LED channel order (default GRB)\n"
        "  --level N                16-bit LED brightness per channel (default 0x0800)\n";
}

int run(std::vector<std::string> args) {
    Options o;
    while (!args.empty() && args.front().rfind("--", 0) == 0) {
        if (args.size() < 2) { usage(); return 2; }
        const auto key = args[0], val = args[1];
        args.erase(args.begin(), args.begin() + 2);
        if (key == "--speed") o.speed = static_cast<uint32_t>(std::stoul(val, nullptr, 0));
        else if (key == "--order") o.order = val;
        else if (key == "--level") o.level = static_cast<uint16_t>(std::stoul(val, nullptr, 0));
        else { usage(); return 2; }
    }
    if (args.empty()) { usage(); return 2; }
    const auto cmd = args[0];
    auto arg = [&](size_t i, const std::string& def = "") {
        return i < args.size() ? args[i] : def;
    };

    if (cmd == "info") cmd_info();
    else if (cmd == "rail") cmd_rail(arg(1) == "on");
    else if (cmd == "595") cmd_595(o, static_cast<uint8_t>(std::stoul(arg(1, "0"), nullptr, 0)));
    else if (cmd == "modules") cmd_modules(o);
    else if (cmd == "leds") cmd_leds(o, arg(1, "rainbow"));
    else if (cmd == "scope") cmd_scope(o);
    else if (cmd == "gate") cmd_gate(o);
    else if (cmd == "button") cmd_button(std::stoi(arg(1, "20")));
    else if (cmd == "buzz") cmd_buzz(std::stoi(arg(1, "1")));
    else if (cmd == "fan") cmd_fan(std::stoi(arg(1, "1")), std::stoi(arg(2, "3")));
    else if (cmd == "e18") cmd_e18(o, arg(1, "cycle"));
    else { usage(); return 2; }
    return 0;
}

int main(int argc, char** argv) {
    try {
        return run(std::vector<std::string>(argv + 1, argv + argc));
    } catch (const std::exception& e) {
        std::cerr << "opiz13-bench: " << e.what() << "\n";
        return 1;
    }
}
