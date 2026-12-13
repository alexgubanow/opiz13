// SPDX-License-Identifier: MIT
//
// OPiZ13 face board bench tests, run on the Orange Pi.
//
// Talks straight to the kernel: the GPIO character device v2 uAPI
// (linux/gpio.h), spidev (linux/spi/spidev.h) and i2c-dev (linux/i2c-dev.h).
// No libraries. Needs overlays/opiz13-bench-spi1.dts (and, for `sensors`,
// overlays/opiz13-bench-i2c3.dts) loaded. Run as root.
//
// Every command except `info` ends by switching the board off: LEDs dark,
// 595 outputs cleared, OLED off, fans and buzzers off, 3V3 rail off. Ctrl-C
// ends a command early and still runs that clean-up. --keep skips it.

#include <linux/gpio.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/spi/spidev.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "boardmode.hpp"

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

// SPI1 chip selects. Header pin 24 (PH9) is CS1: the OLED. CS0 isn't routed;
// the 595 + LED chain sits there and is gated by MR# instead.
constexpr int PANEL_CS = 0;
constexpr int OLED_CS = 1;
constexpr const char* I2C3_NODE = "5002c00.i2c";   // H616 I2C3 base address
constexpr const char* UART5_NODE = "5001400.serial"; // H616 UART5 base address

// --- Ctrl-C ------------------------------------------------------------------

volatile sig_atomic_t g_stop = 0;

extern "C" void on_signal(int) { g_stop = 1; }

void install_signals() {
    struct sigaction sa{};
    sa.sa_handler = on_signal;   // no SA_RESTART: blocking reads return EINTR
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

// Sleeps in small steps so Ctrl-C ends it. Returns false if interrupted.
bool nap(std::chrono::milliseconds total) {
    const auto end = std::chrono::steady_clock::now() + total;
    while (!g_stop) {
        const auto left = end - std::chrono::steady_clock::now();
        if (left <= 0ms) return true;
        std::this_thread::sleep_for(std::min<std::chrono::nanoseconds>(left, 50ms));
    }
    return false;
}

void wait_enter(const std::string& prompt) {
    if (g_stop) return;
    std::cout << prompt << std::flush;
    std::string line;
    if (!std::getline(std::cin, line)) std::cin.clear();   // EOF or Ctrl-C
    if (g_stop) std::cout << "\n";
}

[[noreturn]] void die(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// --- GPIO --------------------------------------------------------------------

std::string main_chip() {
    bool denied = false;
    for (const auto& e : fs::directory_iterator("/dev")) {
        const auto name = e.path().filename().string();
        if (name.rfind("gpiochip", 0) != 0) continue;
        int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            if (errno == EACCES || errno == EPERM) denied = true;
            continue;
        }
        gpiochip_info info{};
        bool match = ::ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) == 0 &&
                     std::string(info.label).rfind("300b000", 0) == 0;
        ::close(fd);
        if (match) return e.path().string();
    }
    if (denied)
        throw std::runtime_error("no permission to open /dev/gpiochip*: run with sudo");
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

    // Waits up to `timeout` for one edge. Returns false on timeout or Ctrl-C.
    bool wait_edge(std::chrono::milliseconds timeout, gpio_v2_line_event& ev) {
        pollfd p{fd_, POLLIN, 0};
        int r = ::poll(&p, 1, static_cast<int>(timeout.count()));
        if (r < 0 && errno == EINTR) return false;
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
    throw std::runtime_error("no /dev/spidevN.0 (panel) + N.1 (OLED) pair; is opiz13-bench-spi1.dts loaded?");
}

class Spi {
public:
    Spi(int cs, uint32_t speed_hz, uint8_t spi_mode = 0) : speed_(speed_hz) {
        const auto path = "/dev/spidev" + std::to_string(spi_bus()) + "." + std::to_string(cs);
        fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd_ < 0) die("open " + path);
        uint32_t mode = spi_mode == 3 ? SPI_MODE_3 : SPI_MODE_0;
        // CS0 isn't routed to any pin; MR# is the real gate for the panel.
        // Ask for no CS if the controller supports it; otherwise the
        // unrouted CS0 is harmless.
        if (cs == PANEL_CS) {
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

// --- I2C ---------------------------------------------------------------------

std::string i2c3_path() {
    if (!fs::exists("/sys/class/i2c-dev"))
        throw std::runtime_error("no /sys/class/i2c-dev: run sudo modprobe i2c-dev");
    for (const auto& e : fs::directory_iterator("/sys/class/i2c-dev")) {
        std::error_code ec;
        const auto dev = fs::canonical(e.path() / "device", ec).string();
        if (!ec && dev.find(I2C3_NODE) != std::string::npos)
            return "/dev/" + e.path().filename().string();
    }
    throw std::runtime_error("I2C3 not found; is opiz13-bench-i2c3.dts loaded?");
}

class I2c {
public:
    I2c() {
        const auto path = i2c3_path();
        fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd_ < 0) die("open " + path);
    }
    I2c(const I2c&) = delete;
    ~I2c() { if (fd_ >= 0) ::close(fd_); }

    bool read(uint8_t addr, uint8_t reg, uint8_t* buf, uint16_t len) {
        i2c_msg msgs[2] = {
            {addr, 0, 1, &reg},
            {addr, I2C_M_RD, len, buf}};
        i2c_rdwr_ioctl_data d{msgs, 2};
        return ::ioctl(fd_, I2C_RDWR, &d) >= 0;
    }
    bool write(uint8_t addr, std::vector<uint8_t> bytes) {
        i2c_msg m{addr, 0, static_cast<uint16_t>(bytes.size()), bytes.data()};
        i2c_rdwr_ioctl_data d{&m, 1};
        return ::ioctl(fd_, I2C_RDWR, &d) >= 0;
    }
    std::optional<uint8_t> reg8(uint8_t addr, uint8_t reg) {
        uint8_t v;
        if (!read(addr, reg, &v, 1)) return std::nullopt;
        return v;
    }

private:
    int fd_ = -1;
};

std::string uart5_path();   // defined with the E18 code below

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
    bool keep = false;
    // Verified on the board: the 1.3" OLED is an SH1106 (2-column offset).
    // oledfps in SPI mode 0: clean at 32 and 38 MHz, tearing at 42 MHz.
    // Default 32 MHz leaves a step of margin.
    int oled_col_offset = 2;
    uint32_t oled_hz = 32'000'000;
    uint8_t oled_mode = 0;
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

// --- OLED (SH1106 on this board; page addressing also suits SSD1306) -------

using Fb = std::array<uint8_t, 128 * 8>;   // 8 pages of 128 columns, LSB = top row

class Oled {
public:
    Oled(Lines& gpio, int col_offset, uint32_t hz, uint8_t mode)
        : g_(gpio), spi_(OLED_CS, hz, mode), off_(col_offset) {}

    void cmd(std::vector<uint8_t> c) { g_.set(OLED_DC, false); spi_.write(c); }

    void init() {
        g_.set(OLED_RST, false);
        std::this_thread::sleep_for(10ms);
        g_.set(OLED_RST, true);
        std::this_thread::sleep_for(10ms);
        cmd({0xAE,               // display off
             0xD5, 0x80,         // clock divide
             0xA8, 0x3F,         // multiplex 64
             0xD3, 0x00,         // display offset 0
             0x40,               // start line 0
             0x8D, 0x14,         // SSD1306 charge pump on
             0xA1, 0xC8,         // segment remap, COM scan reversed
             0xDA, 0x12,         // COM pins
             0x81, 0xCF,         // contrast
             0xD9, 0xF1,         // pre-charge
             0xDB, 0x40,         // VCOMH
             0xA4, 0xA6});       // show RAM, normal (not inverted)
        if (off_) cmd({0xAD, 0x8B});   // SH1106 DC-DC on
        cmd({0xAF});             // display on
    }

    void show(const Fb& fb) {
        for (int page = 0; page < 8; ++page) {
            const int col = off_;
            cmd({static_cast<uint8_t>(0xB0 | page),
                 static_cast<uint8_t>(col & 0x0F),
                 static_cast<uint8_t>(0x10 | (col >> 4))});
            g_.set(OLED_DC, true);
            spi_.write(std::vector<uint8_t>(fb.begin() + page * 128, fb.begin() + (page + 1) * 128));
        }
    }

    static void pixel(Fb& fb, int x, int y) {
        if (x >= 0 && x < 128 && y >= 0 && y < 64)
            fb[static_cast<size_t>((y / 8) * 128 + x)] |= static_cast<uint8_t>(1u << (y % 8));
    }

private:
    Lines& g_;
    Spi spi_;
    int off_;
};

// --- clean-up ----------------------------------------------------------------

// Everything off, in an order that needs the least power on: LEDs and 595
// (both on 5 V) first, then the OLED (on 3V3), then the rail itself.
void shutdown_all(const Options& o) {
    if (o.keep) return;
    // Board overlay: our drivers own all of these and switch them off themselves.
    if (boardmode::find_line("E18_PWRON")) return;
    const std::map<unsigned, bool> all_off = {
        {RAIL_3V3, false}, {LED_GATE, false}, {LATCH_595, false}, {OLED_DC, false},
        {OLED_RST, false}, {FAN1, false}, {FAN2, false}, {BUZZ1, false}, {BUZZ2, false}};
    try {
        auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false},
                                 {OLED_DC, false}, {OLED_RST, true}, {FAN1, false},
                                 {FAN2, false}, {BUZZ1, false}, {BUZZ2, false}});
        try {
            Spi panel(PANEL_CS, o.speed);
            send_leds(g, panel, pattern("off", 0), o.order);
            write_595(g, panel, 0);
            Spi oled(OLED_CS, o.oled_hz, o.oled_mode);
            oled.write({0xAE});   // display off
        } catch (const std::exception& e) {
            std::cerr << "clean-up: SPI part skipped (" << e.what() << ")\n";
        }
        for (auto [line, v] : all_off) g.set(line, v);
        std::cerr << "clean-up: everything off.\n";
    } catch (const std::exception& e) {
        std::cerr << "clean-up failed: " << e.what() << "\n";
    }
}

// --- sensors -----------------------------------------------------------------

struct Bmp280 {
    uint8_t addr = 0;
    uint8_t id = 0;
    uint16_t t1 = 0, p1 = 0;
    int16_t t2 = 0, t3 = 0, p2 = 0, p3 = 0, p4 = 0, p5 = 0, p6 = 0, p7 = 0, p8 = 0, p9 = 0;

    bool find(I2c& bus) {
        for (uint8_t a : {0x76, 0x77}) {
            auto v = bus.reg8(a, 0xD0);   // chip id
            if (v) { addr = a; id = *v; return true; }
        }
        return false;
    }
    std::string name() const {
        switch (id) {
            case 0x58: return "BMP280";
            case 0x60: return "BME280";
            case 0x61: return "BME680 (not decoded by this tool)";
            default: return "unknown chip id";
        }
    }
    bool load_calibration(I2c& bus) {
        uint8_t c[24];
        if (!bus.read(addr, 0x88, c, sizeof c)) return false;
        auto u = [&](int i) { return static_cast<uint16_t>(c[i] | (c[i + 1] << 8)); };
        auto s = [&](int i) { return static_cast<int16_t>(u(i)); };
        t1 = u(0); t2 = s(2); t3 = s(4);
        p1 = u(6); p2 = s(8); p3 = s(10); p4 = s(12); p5 = s(14);
        p6 = s(16); p7 = s(18); p8 = s(20); p9 = s(22);
        return true;
    }
    // Forced mode, x1 oversampling. Datasheet floating-point compensation.
    bool measure(I2c& bus, double& temp_c, double& press_hpa) {
        if (!bus.write(addr, {0xF4, 0x25})) return false;
        std::this_thread::sleep_for(15ms);
        uint8_t d[6];
        if (!bus.read(addr, 0xF7, d, sizeof d)) return false;
        const int32_t adc_p = (d[0] << 12) | (d[1] << 4) | (d[2] >> 4);
        const int32_t adc_t = (d[3] << 12) | (d[4] << 4) | (d[5] >> 4);

        double v1 = (adc_t / 16384.0 - t1 / 1024.0) * t2;
        double v2 = std::pow(adc_t / 131072.0 - t1 / 8192.0, 2) * t3;
        const double t_fine = v1 + v2;
        temp_c = t_fine / 5120.0;

        v1 = t_fine / 2.0 - 64000.0;
        v2 = v1 * v1 * p6 / 32768.0;
        v2 = v2 + v1 * p5 * 2.0;
        v2 = v2 / 4.0 + p4 * 65536.0;
        v1 = (p3 * v1 * v1 / 524288.0 + p2 * v1) / 524288.0;
        v1 = (1.0 + v1 / 32768.0) * p1;
        if (v1 == 0) return false;
        double p = 1048576.0 - adc_p;
        p = (p - v2 / 4096.0) * 6250.0 / v1;
        v1 = p9 * p * p / 2147483648.0;
        v2 = p * p8 / 32768.0;
        p = p + (v1 + v2 + p7) / 16.0;
        press_hpa = p / 100.0;
        return true;
    }
};

struct Ccs811 {
    uint8_t addr = 0;

    bool find(I2c& bus) {
        for (uint8_t a : {0x5A, 0x5B}) {
            auto v = bus.reg8(a, 0x20);   // HW_ID, 0x81 expected
            if (v && *v == 0x81) { addr = a; return true; }
        }
        return false;
    }
    // Boot mode -> app mode, then a measurement every second.
    std::string start(I2c& bus) {
        auto st = bus.reg8(addr, 0x00);
        if (!st) return "STATUS read failed";
        if (!(*st & 0x10)) return "no valid application firmware (STATUS 0x" + hex(*st) + ")";
        if (!(*st & 0x80)) {
            if (!bus.write(addr, {0xF4})) return "APP_START failed";
            std::this_thread::sleep_for(20ms);
        }
        if (!bus.write(addr, {0x01, 0x10})) return "MEAS_MODE write failed";
        return "";
    }
    bool read(I2c& bus, int& eco2, int& tvoc, uint8_t& status) {
        auto st = bus.reg8(addr, 0x00);
        if (!st) return false;
        status = *st;
        if (!(status & 0x08)) return false;   // no new data yet
        uint8_t d[4];
        if (!bus.read(addr, 0x02, d, sizeof d)) return false;
        eco2 = (d[0] << 8) | d[1];
        tvoc = (d[2] << 8) | d[3];
        return true;
    }
    static std::string hex(uint8_t v) {
        char b[3];
        std::snprintf(b, sizeof b, "%02x", v);
        return b;
    }
};

void print_cpu_temps() {
    for (const auto& e : fs::directory_iterator("/sys/class/thermal")) {
        if (e.path().filename().string().rfind("thermal_zone", 0) != 0) continue;
        std::ifstream type(e.path() / "type"), temp(e.path() / "temp");
        std::string t;
        long mc = 0;
        if (type >> t && temp >> mc) std::printf("  %-14s %.1f C\n", t.c_str(), mc / 1000.0);
    }
}

// --- commands ----------------------------------------------------------------

void cmd_info() {
    const auto chip = main_chip();
    std::cout << "gpiochip: " << chip << "\n";
    try { std::cout << "spi bus : " << spi_bus() << "\n"; }
    catch (const std::exception& e) { std::cout << "spi bus : " << e.what() << "\n"; }
    try { std::cout << "i2c3    : " << i2c3_path() << "\n"; }
    catch (const std::exception& e) { std::cout << "i2c3    : " << e.what() << "\n"; }
    try { std::cout << "uart5   : " << uart5_path() << "\n"; }
    catch (const std::exception& e) { std::cout << "uart5   : " << e.what() << "\n"; }
    std::cout << "595 state (last written by this tool): 0x" << std::hex
              << unsigned(load_595()) << std::dec << "\n";
}

void cmd_rail(bool on) {
    auto g = Lines::outputs({{RAIL_3V3, on}});
    wait_enter(std::string("3V3 rail ") + (on ? "on" : "off") + ". Enter to finish... ");
}

void cmd_595(const Options& o, uint8_t value) {
    Spi spi(PANEL_CS, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}});
    write_595(g, spi, value);
    char buf[64];
    std::snprintf(buf, sizeof buf, "595 = 0x%02x. Enter to finish... ", value);
    wait_enter(buf);
}

void cmd_modules(const Options& o) {
    Spi spi(PANEL_CS, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}});
    const std::pair<int, const char*> steps[] = {
        {Q_E18_PWR, "E18 power LED (LED5)"},
        {Q_BMP280_PWR, "BMP280 power LED (LED11)"},
        {Q_CCS811_PWR, "CCS811 power LED (LED12)"}};
    for (auto [bit, what] : steps) {
        if (g_stop) break;
        write_595(g, spi, static_cast<uint8_t>(1u << bit));
        wait_enter("Q" + std::to_string(bit) + " on: " + what +
                   " should be lit, others off. Enter for next... ");
    }
}

void cmd_leds(const Options& o, const std::string& name) {
    Spi spi(PANEL_CS, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}});
    if (name == "walk") {
        for (size_t i = 0; i < LED_NAMES.size() && !g_stop; ++i) {
            std::vector<Rgb> f(10, Rgb{0, 0, 0});
            f[i] = {o.level, o.level, o.level};
            send_leds(g, spi, f, o.order);
            wait_enter("Only LED " + std::to_string(i) + " (" + LED_NAMES[i] +
                       ") should be white. Enter for next... ");
        }
        return;
    }
    send_leds(g, spi, pattern(name, o.level), o.order);
    wait_enter("LEDs: " + name + ". Enter to finish... ");
}

void cmd_scope(const Options& o) {
    Spi spi(PANEL_CS, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}});
    std::vector<Rgb> f(10, Rgb{0, 0, 0});
    f[0] = {o.level, 0, 0};
    std::cout << "Sending a red frame to LED 0 every 10 ms. Trigger on Q7S (595 pin 9).\n"
                 "Expect 5 V pulses: about 1/4 of the bit period for 0, 1/2 for 1. Ctrl-C to stop.\n";
    while (!g_stop) {
        send_leds(g, spi, f, o.order);
        nap(10ms);
    }
}

void cmd_gate(const Options& o) {
    Spi panel(PANEL_CS, o.speed);
    Spi oled(OLED_CS, o.oled_hz, o.oled_mode);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false},
                             {OLED_DC, false}, {OLED_RST, true}});
    send_leds(g, panel, pattern("blue", o.level), o.order);
    const uint8_t state = load_595();
    const std::vector<uint8_t> nops(256, 0xE3);   // NOP command (SSD1306 and SH1106), DC low
    std::cout << "LEDs set to blue. Hammering SPI1 for 5 s: OLED NOPs + 595 rewrites.\n";
    const auto end = std::chrono::steady_clock::now() + 5s;
    int n = 0;
    while (!g_stop && std::chrono::steady_clock::now() < end) {
        oled.write(nops);
        write_595(g, panel, state);
        ++n;
    }
    std::cout << n << " rounds sent. Did any LED flicker or change colour? It shouldn't.\n";
    wait_enter("Enter to finish... ");
}

void cmd_oled(const Options& o) {
    auto g = Lines::outputs({{RAIL_3V3, true}, {OLED_DC, false}, {OLED_RST, true}});
    std::this_thread::sleep_for(50ms);   // let the rail settle
    std::printf("OLED on /dev/spidev%d.%d, SPI mode %u, %u Hz, column offset %d\n",
                spi_bus(), OLED_CS, unsigned(o.oled_mode), o.oled_hz, o.oled_col_offset);
    Oled d(g, o.oled_col_offset, o.oled_hz, o.oled_mode);
    d.init();

    // 0xA5 lights every pixel from the controller itself, ignoring display RAM.
    // If this stays dark, the problem is power, reset or the SPI link, not drawing.
    d.cmd({0xA5});
    wait_enter("Step 0: entire display forced on (0xA5). Anything lit? Enter... ");
    d.cmd({0xA4});

    Fb fb{};
    fb.fill(0xFF);
    d.show(fb);
    wait_enter("All pixels on. A 2-pixel band at one edge = wrong controller, try --ssd1306. Enter... ");

    fb.fill(0x00);
    for (int x = 0; x < 128; ++x) { Oled::pixel(fb, x, 0); Oled::pixel(fb, x, 63); }
    for (int y = 0; y < 64; ++y) { Oled::pixel(fb, 0, y); Oled::pixel(fb, 127, y); }
    for (int x = 0; x < 128; ++x) { Oled::pixel(fb, x, x / 2); Oled::pixel(fb, x, 63 - x / 2); }
    d.show(fb);
    wait_enter("Border on all four edges and an X through the middle. Enter... ");

    for (int col = 0; col < 128; ++col)   // 8x8 checkerboard
        for (int page = 0; page < 8; ++page)
            fb[static_cast<size_t>(page * 128 + col)] = ((col / 8 + page) % 2) ? 0xFF : 0x00;
    d.show(fb);
    wait_enter("8x8 checkerboard, no stuck rows or columns. Enter... ");

    d.cmd({0xA7});
    wait_enter("Inverted. Enter... ");
    d.cmd({0xA6});
    for (int c = 0; c <= 255 && !g_stop; c += 15) {
        d.cmd({0x81, static_cast<uint8_t>(c)});
        nap(80ms);
    }
    d.cmd({0x81, 0xCF});
    wait_enter("Contrast swept dark to bright. Enter to finish... ");
}

// Full-screen redraws as fast as possible for `seconds`, alternating a moving
// bar pattern so any corruption is visible. Prints frames per second.
void cmd_oledfps(const Options& o, int seconds) {
    auto g = Lines::outputs({{RAIL_3V3, true}, {OLED_DC, false}, {OLED_RST, true}});
    std::this_thread::sleep_for(50ms);
    std::printf("OLED on /dev/spidev%d.%d, SPI mode %u, requested %u Hz\n",
                spi_bus(), OLED_CS, unsigned(o.oled_mode), o.oled_hz);
    Oled d(g, o.oled_col_offset, o.oled_hz, o.oled_mode);
    d.init();
    Fb fb{};
    int frames = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const auto end = t0 + std::chrono::seconds(seconds);
    while (!g_stop && std::chrono::steady_clock::now() < end) {
        fb.fill(0x00);
        const int x0 = frames % 128;
        for (int x = x0; x < x0 + 16; ++x)
            for (int y = 0; y < 64; ++y) Oled::pixel(fb, x % 128, y);
        for (int x = 0; x < 128; ++x) { Oled::pixel(fb, x, 0); Oled::pixel(fb, x, 63); }
        d.show(fb);
        ++frames;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%d frames in %.2f s = %.1f fps. The bar should sweep cleanly with the\n"
                "top and bottom lines solid; tearing or junk = clock too high.\n",
                frames, secs, frames / secs);
    wait_enter("Enter to finish... ");
}

void cmd_button(int seconds) {
    auto g = Lines::input_edges(BUTTON);
    std::cout << "Watching PH8 for " << seconds << " s. Press the button a few times.\n";
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    int edges = 0, presses = 0;
    uint64_t last = 0;
    while (!g_stop) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            end - std::chrono::steady_clock::now());
        if (left <= 0ms) break;
        gpio_v2_line_event ev{};
        if (!g.wait_edge(left, ev)) continue;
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
    nap(700ms);
    g.set(pin, false);
    nap(500ms);
    std::cout << "Buzzer " << which << ": 1 kHz square wave 0.7 s.\n";
    const auto end = std::chrono::steady_clock::now() + 700ms;
    while (!g_stop && std::chrono::steady_clock::now() < end) {
        g.set(pin, true);
        std::this_thread::sleep_for(500us);
        g.set(pin, false);
        std::this_thread::sleep_for(500us);
    }
    std::cout << "Continuous tone on the first part = active buzzer.\n"
                 "Only a click, then a tone on the second part = passive buzzer.\n";

    // Sweep: a passive transducer is loudest near its resonance, which is the tone
    // the driver should default to. Busy-waits for steadier edges than sleep_for.
    const int freqs[] = {500, 1000, 1500, 2000, 2500, 2700, 3000, 3500, 4000, 5000};
    std::cout << "Sweep, 0.6 s per step with a gap. Note the loudest step:\n";
    for (int f : freqs) {
        if (g_stop) break;
        std::cout << "  " << f << " Hz" << std::flush;
        const auto half = std::chrono::nanoseconds(500'000'000 / f);
        auto t = std::chrono::steady_clock::now();
        const auto stop = t + 600ms;
        bool level = false;
        while (!g_stop && t < stop) {
            level = !level;
            g.set(pin, level);
            t += half;
            while (std::chrono::steady_clock::now() < t) {}
        }
        g.set(pin, false);
        std::cout << "\n";
        nap(300ms);
    }
}

void cmd_fan(int which, bool on, int seconds) {
    const unsigned pin = which == 1 ? FAN1 : FAN2;
    auto g = Lines::outputs({{pin, on}});
    std::cout << "Fan " << which << " gate held " << (on ? "HIGH" : "LOW") << " for "
              << seconds << " s. Fan and its indicator LED should be " << (on ? "on" : "off")
              << ".\n";
    nap(std::chrono::seconds(seconds));
}

// E18 power either way (boardmode.hpp): through the 595 driver's E18_PWRON line
// with the board overlay, or by shifting the 595 here with the bench overlay.
// In bench mode header 18 doubles as E18 RESET while the flashing wire is on, so
// it goes low before the module goes off and high only after it is on.
class E18Power {
public:
    E18Power(const Options& o, bool initial) {
        if (const auto l = boardmode::find_line("E18_PWRON")) {
            line_.emplace(*l, initial, "opiz13-bench");
            return;
        }
        spi_.emplace(PANEL_CS, o.speed);
        g_.emplace(Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}, {OLED_RST, false}}));
        state_ = load_595();
    }

    void set(bool on) {
        if (line_) {
            line_->set(on);
            return;
        }
        if (!on) g_->set(OLED_RST, false);   // never high into an unpowered module
        state_ = on ? static_cast<uint8_t>(state_ | (1u << Q_E18_PWR))
                    : static_cast<uint8_t>(state_ & ~(1u << Q_E18_PWR));
        write_595(*g_, *spi_, state_);
        if (on) g_->set(OLED_RST, true);
    }

private:
    std::optional<boardmode::OutputLine> line_;
    std::optional<Spi> spi_;
    std::optional<Lines> g_;
    uint8_t state_ = 0;
};

void cmd_e18(const Options& o, const std::string& action) {
    E18Power power(o, action == "on");
    if (action == "off" || action == "cycle") {
        power.set(false);
        std::cout << "E18 power off.\n";
        if (action == "cycle") nap(1s);
    }
    if (action == "on" || action == "cycle") {
        power.set(true);
        std::cout << "E18 power on. Talk to it on UART5 now (e.g. picocom -b 115200).\n";
    }
    wait_enter("Enter to finish (this powers it off again)... ");
    power.set(false);
}

// --- E18 (CC2530) over UART5 ---------------------------------------------------

std::string uart5_path() {
    for (const auto& e : fs::directory_iterator("/sys/class/tty")) {
        std::error_code ec;
        const auto dev = fs::canonical(e.path() / "device", ec).string();
        if (!ec && dev.find(UART5_NODE) != std::string::npos)
            return "/dev/" + e.path().filename().string();
    }
    throw std::runtime_error("UART5 not found; is opiz13-bench-uart5.dts loaded?");
}

class Tty {
public:
    explicit Tty(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd_ < 0) die("open " + path);
    }
    Tty(const Tty&) = delete;
    ~Tty() { if (fd_ >= 0) ::close(fd_); }

    void baud(speed_t b) {
        termios t{};
        if (::tcgetattr(fd_, &t) < 0) die("tcgetattr");
        ::cfmakeraw(&t);
        ::cfsetispeed(&t, b);
        ::cfsetospeed(&t, b);
        t.c_cflag |= CLOCAL | CREAD;
        t.c_cflag &= ~CRTSCTS;
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 1;   // 100 ms read timeout
        if (::tcsetattr(fd_, TCSANOW, &t) < 0) die("tcsetattr");
        ::tcflush(fd_, TCIOFLUSH);
    }
    void send(const std::vector<uint8_t>& b) {
        if (::write(fd_, b.data(), b.size()) != static_cast<ssize_t>(b.size())) die("tty write");
        ::tcdrain(fd_);
    }
    // Collects whatever arrives within `window`.
    std::vector<uint8_t> collect(std::chrono::milliseconds window) {
        std::vector<uint8_t> out;
        const auto end = std::chrono::steady_clock::now() + window;
        uint8_t buf[256];
        while (!g_stop && std::chrono::steady_clock::now() < end) {
            ssize_t n = ::read(fd_, buf, sizeof buf);
            if (n > 0) out.insert(out.end(), buf, buf + n);
        }
        return out;
    }

private:
    int fd_ = -1;
};

std::string hexdump(const std::vector<uint8_t>& v) {
    if (v.empty()) return "(nothing)";
    std::string s;
    char b[4];
    for (auto c : v) { std::snprintf(b, sizeof b, "%02x ", c); s += b; }
    return s;
}

// Z-Stack ZNP (MT) frame: FE len cmd0 cmd1 data... fcs, fcs = XOR of len..data.
std::vector<uint8_t> mt_frame(uint8_t cmd0, uint8_t cmd1, const std::vector<uint8_t>& data = {}) {
    std::vector<uint8_t> f{0xFE, static_cast<uint8_t>(data.size()), cmd0, cmd1};
    f.insert(f.end(), data.begin(), data.end());
    uint8_t fcs = 0;
    for (size_t i = 1; i < f.size(); ++i) fcs ^= f[i];
    f.push_back(fcs);
    return f;
}

// Finds an MT response frame with the given cmd0/cmd1 and returns its data.
std::optional<std::vector<uint8_t>> mt_find(const std::vector<uint8_t>& rx, uint8_t cmd0, uint8_t cmd1) {
    for (size_t i = 0; i + 4 < rx.size(); ++i) {
        if (rx[i] != 0xFE) continue;
        const size_t len = rx[i + 1];
        if (i + 5 + len > rx.size()) continue;
        if (rx[i + 2] != cmd0 || rx[i + 3] != cmd1) continue;
        uint8_t fcs = 0;
        for (size_t k = i + 1; k < i + 4 + len; ++k) fcs ^= rx[k];
        if (fcs != rx[i + 4 + len]) continue;
        return std::vector<uint8_t>(rx.begin() + static_cast<long>(i + 4), rx.begin() + static_cast<long>(i + 4 + len));
    }
    return std::nullopt;
}

void cmd_e18_ping(const Options& o) {
    const auto path = uart5_path();
    E18Power power(o, false);
    Tty tty(path);
    tty.baud(B115200);

    // Power-cycle the module and record what it says while booting.
    power.set(false);
    nap(500ms);
    tty.baud(B115200);
    power.set(true);
    std::cout << "E18 powered on, " << path << " at 115200 8N1. Boot output (2 s):\n  "
              << hexdump(tty.collect(2000ms)) << "\n";

    // Koenkk's CC2530 images start in TI's serial bootloader, which waits silently on
    // the UART until the host sends 0xEF ("skip bootloader", same as force-run 0x07),
    // then starts Z-Stack. Zigbee2MQTT sends the same byte. Harmless for other firmware.
    tty.baud(B115200);
    tty.send({0xEF});
    std::cout << "Sent 0xEF (skip bootloader). Next 1.5 s: " << hexdump(tty.collect(1500ms)) << "\n";

    // ZNP SYS_PING (0x21 0x01) and SYS_VERSION (0x21 0x02) at the usual rates.
    const std::pair<speed_t, const char*> rates[] = {
        {B115200, "115200"}, {B57600, "57600"}, {B38400, "38400"}, {B9600, "9600"}};
    for (auto [rate, name] : rates) {
        if (g_stop) break;
        tty.baud(rate);
        tty.send(mt_frame(0x21, 0x01));
        auto rx = tty.collect(500ms);
        tty.send(mt_frame(0x21, 0x02));
        auto rx2 = tty.collect(500ms);
        rx.insert(rx.end(), rx2.begin(), rx2.end());
        std::cout << name << " baud, ZNP ping + version -> " << hexdump(rx) << "\n";
        auto ping = mt_find(rx, 0x61, 0x01);
        auto ver = mt_find(rx, 0x61, 0x02);
        if (ping && ping->size() >= 2)
            std::printf("  ZNP answers. Capabilities 0x%04x\n", (*ping)[0] | ((*ping)[1] << 8));
        if (ver && ver->size() >= 5) {
            std::printf("  Z-Stack: transport %u, product %u, version %u.%u.%u",
                        (*ver)[0], (*ver)[1], (*ver)[2], (*ver)[3], (*ver)[4]);
            if (ver->size() >= 9)
                std::printf(", build %u", (*ver)[5] | ((*ver)[6] << 8) | ((*ver)[7] << 16) | ((*ver)[8] << 24));
            std::printf("\n");
        }
        if (ping || ver) {
            std::cout << "  -> Z-Stack ZNP firmware. Usable as a Zigbee coordinator on " << path
                      << " at " << name << " baud.\n";
            return;
        }
    }
    std::cout << "No ZNP answer at any rate. If the boot output above is empty too, the module\n"
                 "is silent (blank or non-UART firmware); otherwise it runs something else.\n";
}

// Network scan over UART5 only (no debug wires): starts Z-Stack, then runs ZDO
// network discovery on channels 11-26 in a loop until Ctrl-C, printing each beacon.
// With a patch-e18 image the E18 LEDs follow: RUN = radio up, NWK = frames on air.
void cmd_e18_scan(const Options& o) {
    const auto path = uart5_path();
    E18Power power(o, false);
    Tty tty(path);
    tty.baud(B115200);
    power.set(false);
    nap(500ms);
    power.set(true);
    tty.collect(300ms);
    tty.send({0xEF});   // leave TI's serial bootloader (it answers 0x00)
    // Z-Stack announces itself with SYS_RESET_IND (41 80) a few seconds later.
    std::vector<uint8_t> boot;
    for (int i = 0; i < 12 && !g_stop && !mt_find(boot, 0x41, 0x80); ++i) {
        const auto rx = tty.collect(500ms);
        boot.insert(boot.end(), rx.begin(), rx.end());
    }
    if (!mt_find(boot, 0x41, 0x80)) {
        std::cout << "No Z-Stack reset indication within 6 s of 0xEF: " << hexdump(boot)
                  << "\nIs the E18 flashed with Z-Stack (BODGES.md step 8)?\n";
        return;
    }
    std::cout << "Z-Stack up. Scanning channels 11-26 every ~6 s; Ctrl-C to stop.\n";
    const auto req = mt_frame(0x25, 0x26, {0x00, 0xF8, 0xFF, 0x07, 0x04});   // ZDO_NWK_DISCOVERY_REQ
    for (int round = 1; !g_stop; ++round) {
        tty.send(req);
        const auto rx = tty.collect(6000ms);
        std::map<uint16_t, std::vector<std::string>> nets;   // PAN -> routers seen
        std::map<uint16_t, unsigned> chan;
        for (size_t i = 0; i + 5 <= rx.size();) {
            if (rx[i] != 0xFE) { ++i; continue; }
            const size_t len = rx[i + 1];
            if (i + 5 + len > rx.size()) break;
            const uint8_t* d = &rx[i + 4];
            if (rx[i + 2] == 0x45 && rx[i + 3] == 0xC5 && len >= 1)   // ZDO_BEACON_NOTIFY_IND
                for (size_t b = 0; b < d[0] && 1 + (b + 1) * 21 <= len; ++b) {
                    const uint8_t* e = d + 1 + b * 21;
                    const uint16_t pan = static_cast<uint16_t>(e[2] | e[3] << 8);
                    char s[32];
                    std::snprintf(s, sizeof s, "0x%04X lqi %u%s", e[0] | e[1] << 8, e[10],
                                  e[5] ? " JOIN" : "");
                    nets[pan].push_back(s);
                    chan[pan] = e[4];
                }
            i += 5 + len;
        }
        std::printf("scan %d: %zu network(s)\n", round, nets.size());
        for (const auto& [pan, devs] : nets) {
            std::printf("  PAN 0x%04X ch %u:", pan, chan[pan]);
            for (const auto& s : devs) std::printf("  %s", s.c_str());
            std::printf("\n");
        }
    }
}

// Checks the SN74LVC1G08 isolation bodge on E18 RX (bodge manual step 5).
// Off: UART5 TX idles high, but the E18 must stay dead (no reply, LED5 dark,
// 3V3_E18 ~0 V). On: the module boots and answers, proving TX gets through.
void cmd_e18_check(const Options& o) {
    const auto path = uart5_path();
    E18Power power(o, false);
    Tty tty(path);
    tty.baud(B115200);
    const std::vector<uint8_t> at = {'A', 'T', '\r', '\n'};

    // 1. E18 switched off, UART5 active.
    power.set(false);
    std::cout << "Step 1: 3V3 rail on, E18 switched off, UART5 TX idling high.\n";
    nap(2000ms);
    tty.collect(200ms);   // drop anything left over
    tty.send(at);
    const auto off_rx = tty.collect(1000ms);
    std::cout << "  Sent AT, reply: " << hexdump(off_rx) << "\n";
    wait_enter("  Measure 3V3_E18 (E18 pin 2) to GND, should be ~0 V; LED5 should be dark.\n"
               "  Enter when done... ");

    // 2. E18 switched on.
    power.set(true);
    const auto boot = tty.collect(2000ms);
    std::cout << "Step 2: E18 switched on. Boot output: " << hexdump(boot) << "\n";
    tty.send(at);
    const auto on_rx = tty.collect(1000ms);
    std::cout << "  Sent AT, reply: " << hexdump(on_rx) << "\n";

    const bool off_quiet = off_rx.empty();
    const bool on_talks = !boot.empty() && !on_rx.empty();
    std::cout << "\nResult:\n"
              << "  off: " << (off_quiet ? "PASS, no reply (not back-powered)"
                                         : "FAIL, it answered while switched off (still back-powered)")
              << "\n"
              << "  on : " << (on_talks ? "PASS, boots and answers (TX passes the gate)"
                                        : (boot.empty() ? "FAIL, no boot output (power or E18 TX path)"
                                                        : "FAIL, boots but no reply (TX blocked: check the gate wiring)"))
              << "\n"
              << "  plus your meter reading from step 1.\n";
}

void cmd_sensors(const Options& o, int count) {
    Spi spi(PANEL_CS, o.speed);
    auto g = Lines::outputs({{RAIL_3V3, true}, {LED_GATE, false}, {LATCH_595, false}});
    write_595(g, spi, static_cast<uint8_t>(load_595() | (1u << Q_BMP280_PWR) | (1u << Q_CCS811_PWR)));
    nap(100ms);   // module power-up

    I2c bus;
    Bmp280 bmp;
    Ccs811 ccs;
    const bool have_bmp = bmp.find(bus) && bmp.load_calibration(bus);
    const bool have_ccs = ccs.find(bus);
    std::cout << "BMP module: " << (have_bmp ? bmp.name() : std::string("not found at 0x76/0x77"))
              << (have_bmp ? " at 0x" + Ccs811::hex(bmp.addr) : "") << "\n";
    std::cout << "CCS811    : " << (have_ccs ? "found at 0x" + Ccs811::hex(ccs.addr)
                                             : std::string("not found at 0x5a/0x5b")) << "\n";
    if (have_ccs) {
        const auto err = ccs.start(bus);
        if (!err.empty()) std::cout << "CCS811    : " << err << "\n";
        else std::cout << "CCS811    : running, 1 s mode. Needs ~20 min to settle; "
                          "first readings sit at 400 ppm / 0 ppb.\n";
    }
    std::cout << "CPU:\n";
    print_cpu_temps();

    for (int i = 0; i < count && !g_stop; ++i) {
        if (!nap(1s)) break;
        std::printf("[%2d]", i + 1);
        if (have_bmp && bmp.id != 0x61) {
            double t = 0, p = 0;
            if (bmp.measure(bus, t, p)) std::printf("  %.2f C  %.2f hPa", t, p);
            else std::printf("  BMP read failed");
        }
        if (have_ccs) {
            int eco2 = 0, tvoc = 0;
            uint8_t st = 0;
            if (ccs.read(bus, eco2, tvoc, st))
                std::printf("  eCO2 %d ppm  TVOC %d ppb", eco2, tvoc);
            else
                std::printf("  CCS811 no new data (STATUS 0x%02x)", st);
        }
        std::printf("\n");
    }
}

void usage() {
    std::cout <<
        "usage: opiz13-bench COMMAND [ARGS] [OPTIONS]\n"
        "\n"
        "  info                     detected gpiochip, spidev bus and I2C3\n"
        "  rail on|off              switch the 3V3 rail\n"
        "  595 BYTE                 write one byte to the 595 and latch it (e.g. 0x08)\n"
        "  modules                  step the module power switches\n"
        "  leds [PATTERN]           off|red|green|blue|white|rainbow|walk (default rainbow)\n"
        "  scope                    repeat a frame until Ctrl-C, scope on Q7S\n"
        "  gate                     check SPI traffic can't reach the LEDs\n"
        "  oled                     OLED test patterns, inversion and contrast\n"
        "  oledfps [SECONDS]        full-screen redraw rate at --oled-hz (default 5 s)\n"
        "  sensors [COUNT]          power the modules, read BMP280 + CCS811 (default 10 s)\n"
        "  button [SECONDS]         watch PH8 edges (default 20 s)\n"
        "  buzz 1|2                 tell active from passive buzzers\n"
        "  fan 1|2 [on|off] [SEC]   hold a fan gate high or low (default on, 3 s)\n"
        "  e18 on|off|cycle         switch the Zigbee module's power\n"
        "  e18 ping                 power-cycle the E18, show boot output, probe for Z-Stack ZNP\n"
        "  e18 check                verify the E18 RX isolation bodge (off = silent, on = answers)\n"
        "  e18 scan                 Z-Stack network scan in a loop (needs BODGES.md step 8)\n"
        "\n"
        "  --speed HZ               SPI clock for the panel device (default 3200000)\n"
        "  --order ORDER            LED channel order (default GRB)\n"
        "  --level N                16-bit LED brightness per channel (default 0x0800)\n"
        "  --ssd1306                OLED is an SSD1306 (no column offset; default SH1106)\n"
        "  --oled-mode 0|3          SPI mode for the OLED (default 0)\n"
        "  --oled-hz HZ             SPI clock for the OLED (default 32000000)\n"
        "  --keep                   don't switch everything off at the end\n";
}

int run(std::vector<std::string> argv) {
    Options o;
    // Options may come before or after the command.
    std::vector<std::string> args;
    for (size_t i = 0; i < argv.size(); ++i) {
        const auto& a = argv[i];
        if (a.rfind("--", 0) != 0) { args.push_back(a); continue; }
        if (a == "--keep") { o.keep = true; continue; }
        if (a == "--sh1106") { o.oled_col_offset = 2; continue; }
        if (a == "--ssd1306") { o.oled_col_offset = 0; continue; }
        if (i + 1 >= argv.size()) { usage(); return 2; }
        const auto& val = argv[++i];
        if (a == "--speed") o.speed = static_cast<uint32_t>(std::stoul(val, nullptr, 0));
        else if (a == "--order") o.order = val;
        else if (a == "--level") o.level = static_cast<uint16_t>(std::stoul(val, nullptr, 0));
        else if (a == "--oled-mode") o.oled_mode = static_cast<uint8_t>(std::stoul(val));
        else if (a == "--oled-hz") o.oled_hz = static_cast<uint32_t>(std::stoul(val, nullptr, 0));
        else { usage(); return 2; }
    }
    if (args.empty()) { usage(); return 2; }
    const auto cmd = args[0];
    auto arg = [&](size_t i, const std::string& def = "") {
        return i < args.size() ? args[i] : def;
    };

    if (cmd == "info") { cmd_info(); return 0; }

    int rc = 0;
    try {
        if (cmd == "rail") cmd_rail(arg(1) == "on");
        else if (cmd == "595") cmd_595(o, static_cast<uint8_t>(std::stoul(arg(1, "0"), nullptr, 0)));
        else if (cmd == "modules") cmd_modules(o);
        else if (cmd == "leds") cmd_leds(o, arg(1, "rainbow"));
        else if (cmd == "scope") cmd_scope(o);
        else if (cmd == "gate") cmd_gate(o);
        else if (cmd == "oled") cmd_oled(o);
        else if (cmd == "oledfps") cmd_oledfps(o, std::stoi(arg(1, "5")));
        else if (cmd == "sensors") cmd_sensors(o, std::stoi(arg(1, "10")));
        else if (cmd == "button") cmd_button(std::stoi(arg(1, "20")));
        else if (cmd == "buzz") cmd_buzz(std::stoi(arg(1, "1")));
        else if (cmd == "fan") cmd_fan(std::stoi(arg(1, "1")), arg(2, "on") != "off",
                                       std::stoi(arg(3, "3")));
        else if (cmd == "e18" && arg(1) == "ping") cmd_e18_ping(o);
        else if (cmd == "e18" && arg(1) == "check") cmd_e18_check(o);
        else if (cmd == "e18" && arg(1) == "scan") cmd_e18_scan(o);
        else if (cmd == "e18") cmd_e18(o, arg(1, "cycle"));
        else { usage(); return 2; }
    } catch (const std::exception& e) {
        std::cerr << "opiz13-bench: " << e.what() << "\n";
        rc = 1;
    }
    shutdown_all(o);
    return rc;
}

int main(int argc, char** argv) {
    install_signals();
    try {
        return run(std::vector<std::string>(argv + 1, argv + argc));
    } catch (const std::exception& e) {
        std::cerr << "opiz13-bench: " << e.what() << "\n";
        return 1;
    }
}
