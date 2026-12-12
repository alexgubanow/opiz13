// SPDX-License-Identifier: MIT
//
// opiz13-leds: the face board's ten status LEDs, each showing its own part of the
// system, like the indicators on a mainframe service panel.
//
// One colour code on every LED:
//
//   off      the thing is absent, down or switched off
//   green    up and healthy; activity flashes it brighter (5 Hz at most)
//   amber    up but not ready or getting full
//   red      something is wrong
//
// | LED    | Shows                                                             |
// | ------ | ----------------------------------------------------------------- |
// | WIFI   | wireless interface up; flashes on packets                         |
// | ZBEE   | a program holds the E18's UART (a Zigbee stack); flashes on bytes |
// | BT     | Bluetooth adapter present and not blocked (rfkill)                |
// | ETH    | wired interface up; flashes on packets                            |
// | E18    | E18 module powered (595 Q1)                                       |
// | CCS811 | module powered and answering; amber for its 20-minute run-in      |
// | BMP280 | module powered and answering                                      |
// | SD     | SD card present; flashes on I/O                                   |
// | FLASH  | SPI NOR flash present; flashes on I/O                             |
// | RAM    | memory in use: green under 75 %, amber under 90 %, red above      |
//
// Everything is read from sysfs and procfs, ten times a second for activity and
// once a second for state, and written to the LED class devices of leds-opiz13
// (kernel/drivers/opiz13-595): multi_intensity for the colour, brightness for the
// level. Only changes are written, and the driver sends one frame per burst.
// Module power comes from opiz13-595's read-only `outputs` file: the power lines
// belong to whoever switches them (opiz13d for the sensors). The sensors are only
// probed on I2C3 while powered (power before bus).
//
// Usage: opiz13-leds [--max N] [--status]
//   --max N    brightest level, 1-255 (default 120); idle green is half of it
//   --status   print what each LED would show, once, and exit (LEDs untouched)
//
// On SIGINT/SIGTERM every LED goes dark. Run as root (opiz13-leds.service).

#include "../src/board.hpp"

#include <dirent.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

volatile sig_atomic_t g_stop = 0;
extern "C" void on_signal(int) { g_stop = 1; }

constexpr auto TICK = 100ms;          // activity
constexpr int SLOW_EVERY = 10;        // state, in ticks: once a second
constexpr auto CCS811_RUN_IN = 20min; // datasheet; opiz13d shows `~` as long
constexpr auto SENSOR_SETTLE = 1s;    // after power-on, before the first probe

// 595 outputs (hardware/PINOUT.md).
constexpr unsigned Q_E18 = 1, Q_BMP280 = 3, Q_CCS811 = 4;
constexpr const char* UART5_MMIO = "mmio:0x05001400";   // E18 host link
constexpr const char* UART5_NODE = "5001400.serial";
constexpr const char* SD_NODE = "4020000.mmc";          // H616 mmc0: the SD slot

// --- reading files ------------------------------------------------------------

std::optional<std::string> slurp(const fs::path& p) {
    std::ifstream f(p);
    if (!f) return std::nullopt;
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

std::string first_word(const std::optional<std::string>& s) {
    if (!s) return {};
    std::istringstream in(*s);
    std::string w;
    in >> w;
    return w;
}

std::optional<uint64_t> read_u64(const fs::path& p) {
    const auto w = first_word(slurp(p));
    if (w.empty()) return std::nullopt;
    return std::strtoull(w.c_str(), nullptr, 0);
}

bool present(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

// The resolved device path of a sysfs entry, or "" if it has none.
std::string device_of(const fs::path& entry) {
    std::error_code ec;
    const auto p = fs::canonical(entry / "device", ec);
    return ec ? std::string() : p.string();
}

// --- what an LED shows ----------------------------------------------------------

enum class State { Off, Ok, Warn, Error };

struct Look {
    State state = State::Off;
    bool flash = false;   // activity this tick
};

const char* name_of(State s) {
    switch (s) {
    case State::Off: return "off";
    case State::Ok: return "green";
    case State::Warn: return "amber";
    case State::Error: return "red";
    }
    return "?";
}

// A counter that moved since the last tick makes one flash; a counter that keeps
// moving blinks (flash, gap, flash...) instead of staying lit.
class Activity {
public:
    bool tick(std::optional<uint64_t> now) {
        const bool moved = now && last_ && *now != *last_;
        last_ = now;
        flashed_ = moved && !flashed_;
        return flashed_;
    }

private:
    std::optional<uint64_t> last_;
    bool flashed_ = false;
};

// --- the LEDs -----------------------------------------------------------------------

class Led {
public:
    Led(const std::string& name, int max) : dir_("/sys/class/leds/opiz13:rgb:" + name), max_(max) {
        if (!present(dir_))
            throw std::runtime_error(dir_.string() + " missing: are opiz13-595 and leds-opiz13 loaded?");
        put("trigger", "none");   // ours from now on
    }
    Led(const Led&) = delete;
    Led& operator=(const Led&) = delete;

    void show(Look l) {
        const char* colour = "0 255 0";
        int level = l.flash ? max_ : max_ / 2;
        switch (l.state) {
        case State::Off: level = 0; break;
        case State::Ok: break;
        case State::Warn: colour = "255 96 0"; level = max_; break;
        case State::Error: colour = "255 0 0"; level = max_; break;
        }
        if (level && colour_ != colour) {
            put("multi_intensity", colour);
            colour_ = colour;
        }
        if (level != level_) {
            put("brightness", std::to_string(level));
            level_ = level;
        }
    }

    void dark() noexcept {
        try {
            put("brightness", "0");
        } catch (...) {
        }
    }

private:
    void put(const char* file, const std::string& value) {
        std::ofstream f(dir_ / file);
        f << value << '\n';
        f.flush();
        if (!f) throw std::runtime_error("write " + (dir_ / file).string());
    }

    fs::path dir_;
    int max_;
    std::string colour_;
    int level_ = -1;
};

// --- network ------------------------------------------------------------------------

// The first physical interface of the kind asked for (virtual ones have no device).
std::optional<std::string> find_iface(bool wireless) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/net", ec)) {
        const auto name = e.path().filename().string();
        if (name == "lo" || !present(e.path() / "device")) continue;
        const bool w = present(e.path() / "wireless") || present(e.path() / "phy80211");
        if (w == wireless) return name;
    }
    return std::nullopt;
}

class NetLed {
public:
    explicit NetLed(bool wireless) : wireless_(wireless) {}

    void slow() {
        iface_ = find_iface(wireless_);
        up_ = iface_ && first_word(slurp("/sys/class/net/" + *iface_ + "/operstate")) == "up";
    }

    Look tick() {
        std::optional<uint64_t> packets;
        if (up_) {
            const fs::path st = "/sys/class/net/" + *iface_ + "/statistics";
            const auto rx = read_u64(st / "rx_packets"), tx = read_u64(st / "tx_packets");
            if (rx && tx) packets = *rx + *tx;
        }
        const bool f = act_.tick(packets);
        return {up_ ? State::Ok : State::Off, f};
    }

private:
    bool wireless_;
    std::optional<std::string> iface_;
    bool up_ = false;
    Activity act_;
};

// --- block devices ------------------------------------------------------------------

// Reads + writes completed, from /sys/block/<dev>/stat.
std::optional<uint64_t> block_ios(const std::string& dev) {
    const auto s = slurp("/sys/block/" + dev + "/stat");
    if (!s) return std::nullopt;
    std::istringstream in(*s);
    uint64_t f[5] = {};
    for (auto& v : f)
        if (!(in >> v)) return std::nullopt;
    return f[0] + f[4];
}

class SdLed {
public:
    void slow() {
        dev_.reset();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator("/sys/block", ec)) {
            const auto name = e.path().filename().string();
            if (name.rfind("mmcblk", 0) == 0 && device_of(e.path()).find(SD_NODE) != std::string::npos)
                dev_ = name;
        }
    }
    Look tick() {
        const bool f = act_.tick(dev_ ? block_ios(*dev_) : std::nullopt);
        return {dev_ ? State::Ok : State::Off, f};
    }

private:
    std::optional<std::string> dev_;
    Activity act_;
};

class FlashLed {
public:
    void slow() { present_ = present("/sys/class/mtd/mtd0"); }
    Look tick() {
        const bool f = act_.tick(present_ ? block_ios("mtdblock0") : std::nullopt);
        return {present_ ? State::Ok : State::Off, f};
    }

private:
    bool present_ = false;
    Activity act_;
};

// --- Bluetooth, RAM -----------------------------------------------------------------

State bluetooth() {
    if (!present("/sys/class/bluetooth/hci0")) return State::Off;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/rfkill", ec)) {
        if (first_word(slurp(e.path() / "type")) != "bluetooth") continue;
        if (first_word(slurp(e.path() / "soft")) == "1" || first_word(slurp(e.path() / "hard")) == "1")
            return State::Off;
    }
    return State::Ok;
}

State memory() {
    std::ifstream f("/proc/meminfo");
    std::string key;
    uint64_t v, total = 0, avail = 0;
    std::string unit;
    while (f >> key >> v) {
        if (key == "MemTotal:") total = v;
        if (key == "MemAvailable:") avail = v;
        std::getline(f, unit);
    }
    if (!total) return State::Off;
    const double used = 1.0 - double(avail) / double(total);
    return used < 0.75 ? State::Ok : used < 0.90 ? State::Warn : State::Error;
}

// --- the 595 and what hangs on it ---------------------------------------------------

std::optional<unsigned> outputs_595() {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/bus/spi/drivers/opiz13-595", ec))
        if (const auto v = read_u64(e.path() / "outputs")) return static_cast<unsigned>(*v);
    return std::nullopt;
}

// The E18's UART (UART5) as /dev/ttySn.
std::optional<std::string> e18_tty() {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/tty", ec))
        if (device_of(e.path()).find(UART5_NODE) != std::string::npos)
            return "/dev/" + e.path().filename().string();
    return std::nullopt;
}

// Does any process hold `path` open?
bool held_open(const std::string& path) {
    DIR* proc = ::opendir("/proc");
    if (!proc) return false;
    bool found = false;
    while (const dirent* p = ::readdir(proc)) {
        if (found) break;
        if (p->d_name[0] < '0' || p->d_name[0] > '9') continue;
        const std::string fd_dir = std::string("/proc/") + p->d_name + "/fd";
        DIR* fds = ::opendir(fd_dir.c_str());
        if (!fds) continue;
        while (const dirent* f = ::readdir(fds)) {
            char target[256];
            const auto link = fd_dir + "/" + f->d_name;
            const ssize_t n = ::readlink(link.c_str(), target, sizeof target - 1);
            if (n > 0 && path == std::string(target, static_cast<size_t>(n))) {
                found = true;
                break;
            }
        }
        ::closedir(fds);
    }
    ::closedir(proc);
    return found;
}

// UART5 bytes moved (tx + rx), from /proc/tty/driver/serial. Read only while the
// port is open: reading it powers a closed port up and down again.
std::optional<uint64_t> uart5_bytes() {
    std::ifstream f("/proc/tty/driver/serial");
    std::string line;
    while (std::getline(f, line)) {
        if (line.find(UART5_MMIO) == std::string::npos) continue;
        const auto tx = line.find(" tx:"), rx = line.find(" rx:");
        if (tx == std::string::npos || rx == std::string::npos) return std::nullopt;
        return std::strtoull(line.c_str() + tx + 4, nullptr, 10) +
               std::strtoull(line.c_str() + rx + 4, nullptr, 10);
    }
    return std::nullopt;
}

class ZigbeeLed {
public:
    void slow(bool e18_powered) {
        const auto tty = e18_tty();
        in_use_ = e18_powered && tty && held_open(*tty);
    }
    Look tick() {
        const bool f = act_.tick(in_use_ ? uart5_bytes() : std::nullopt);
        return {in_use_ ? State::Ok : State::Off, f};
    }

private:
    bool in_use_ = false;
    Activity act_;
};

// A sensor module: off while unpowered; once powered and settled it must answer
// on I2C3, or it turns red after two misses in a row.
class SensorLed {
public:
    using Probe = bool (*)(opiz13::I2cBus&);
    SensorLed(Probe probe, std::chrono::minutes run_in) : probe_(probe), run_in_(run_in) {}

    State slow(bool powered, opiz13::I2cBus* bus, Clock::time_point now) {
        if (!powered) {
            on_since_.reset();
            first_ok_.reset();
            misses_ = 0;
            return State::Off;
        }
        if (!on_since_) on_since_ = now;
        if (now - *on_since_ < SENSOR_SETTLE) return State::Ok;
        if (!bus) return State::Warn;   // powered, but no I2C3 to check it on
        if (probe_(*bus)) {
            misses_ = 0;
            if (!first_ok_) first_ok_ = now;
        } else {
            ++misses_;
        }
        if (misses_ >= 2) return State::Error;
        if (first_ok_ && now - *first_ok_ < run_in_) return State::Warn;
        return State::Ok;
    }

private:
    Probe probe_;
    std::chrono::minutes run_in_;
    std::optional<Clock::time_point> on_since_, first_ok_;
    int misses_ = 0;
};

bool bmp280_answers(opiz13::I2cBus& bus) {
    for (uint8_t a : {0x76, 0x77}) {
        const auto id = bus.reg8(a, 0xD0);   // chip ID
        if (id && (*id == 0x58 || *id == 0x60)) return true;
    }
    return false;
}

bool ccs811_answers(opiz13::I2cBus& bus) {
    const auto id = bus.reg8(0x5a, 0x20);   // HW_ID, readable in boot and app mode
    return id && *id == 0x81;
}

// --- the panel ----------------------------------------------------------------------

constexpr std::array<const char*, 10> NAMES = {
    "wifi", "zbee", "bt", "eth", "e18", "ccs811", "bmp280", "sd", "flash", "ram"};
enum { WIFI, ZBEE, BT, ETH, E18, CCS811, BMP280, SD, FLASH, RAM };

class Panel {
public:
    // Slow state: once a second.
    void slow(Clock::time_point now) {
        const auto q = outputs_595();
        const auto on = [&](unsigned bit) { return q && (*q >> bit & 1u); };

        wifi_.slow();
        eth_.slow();
        sd_.slow();
        flash_.slow();
        zbee_.slow(on(Q_E18));
        state_[BT] = bluetooth();
        state_[RAM] = memory();
        state_[E18] = on(Q_E18) ? State::Ok : State::Off;

        // I2C3 is opened only while a module is powered, and retried if missing.
        const bool any = on(Q_BMP280) || on(Q_CCS811);
        if (!any) {
            bus_.reset();
        } else if (!bus_) {
            try {
                bus_ = std::make_unique<opiz13::I2cBus>();
            } catch (const std::exception&) {
            }
        }
        state_[BMP280] = bmp_.slow(on(Q_BMP280), bus_.get(), now);
        state_[CCS811] = ccs_.slow(on(Q_CCS811), bus_.get(), now);
    }

    // Activity: every tick.
    std::array<Look, 10> tick() {
        std::array<Look, 10> l{};
        for (int i : {BT, RAM, E18, BMP280, CCS811}) l[i].state = state_[i];
        l[WIFI] = wifi_.tick();
        l[ETH] = eth_.tick();
        l[SD] = sd_.tick();
        l[FLASH] = flash_.tick();
        l[ZBEE] = zbee_.tick();
        return l;
    }

private:
    NetLed wifi_{true}, eth_{false};
    SdLed sd_;
    FlashLed flash_;
    ZigbeeLed zbee_;
    SensorLed bmp_{bmp280_answers, 0min}, ccs_{ccs811_answers, std::chrono::duration_cast<std::chrono::minutes>(CCS811_RUN_IN)};
    std::unique_ptr<opiz13::I2cBus> bus_;
    std::array<State, 10> state_{};
};

int usage(const char* argv0) {
    std::cerr << "usage: " << argv0 << " [--max N] [--status]\n"
              << "  --max N    brightest level 1-255 (default 120); idle green is half\n"
              << "  --status   print what each LED would show, once, and exit\n";
    return 2;
}

}   // namespace

int main(int argc, char** argv) {
    int max = 120;
    bool status = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--max" && i + 1 < argc) {
            max = std::atoi(argv[++i]);
            if (max < 1 || max > 255) return usage(argv[0]);
        } else if (a == "--status") {
            status = true;
        } else {
            return usage(argv[0]);
        }
    }

    Panel panel;
    if (status) {
        panel.slow(Clock::now());
        std::this_thread::sleep_for(SENSOR_SETTLE);   // let a just-powered sensor be probed
        panel.slow(Clock::now());
        const auto looks = panel.tick();
        for (size_t i = 0; i < NAMES.size(); ++i)
            std::printf("%-7s %s\n", NAMES[i], name_of(looks[i].state));
        return 0;
    }

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    std::vector<std::unique_ptr<Led>> leds;
    try {
        for (const char* n : NAMES) leds.push_back(std::make_unique<Led>(n, max));
    } catch (const std::exception& e) {
        std::cerr << "opiz13-leds: " << e.what() << "\n";
        return 1;
    }

    int rc = 0;
    try {
        auto next = Clock::now();
        for (int n = 0; !g_stop; ++n) {
            const auto now = Clock::now();
            if (n % SLOW_EVERY == 0) panel.slow(now);
            const auto looks = panel.tick();
            for (size_t i = 0; i < leds.size(); ++i) leds[i]->show(looks[i]);
            next += TICK;
            if (next < now) next = now;   // fell behind (suspend, load): don't catch up
            std::this_thread::sleep_until(next);
        }
    } catch (const std::exception& e) {
        std::cerr << "opiz13-leds: " << e.what() << "\n";
        rc = 1;
    }
    for (auto& l : leds) l->dark();
    return rc;
}
