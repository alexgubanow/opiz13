// SPDX-License-Identifier: MIT
//
// opiz13d: the OPiZ13 status daemon. This first version is the OLED dashboard:
// three pages that rotate every few seconds (pages.cpp).
//
//   ENV  BMP280 temperature and pressure, CCS811 eCO2 and TVOC, temperature trend
//   SYS  CPU temperature, load, memory, uptime, CPU temperature trend
//   NET  hostname, IPv4 address per interface, logged-in users
//
// Needs: the opiz13-oled driver (kernel/drivers/opiz13-oled) and the overlay
// kernel/dts/opiz13-oled.dts, plus opiz13-bench-i2c3 for the sensors. Run as root.

#include "board.hpp"
#include "display.hpp"
#include "pages.hpp"
#include "sensors.hpp"
#include "sysinfo.hpp"

#include <signal.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace opiz13;

namespace {

volatile sig_atomic_t g_stop = 0;
extern "C" void on_signal(int) { g_stop = 1; }

constexpr size_t HISTORY = OLED_W;          // one trend sample per pixel column
constexpr auto SAMPLE_EVERY = 10s;           // 128 samples = 21 min of trend
constexpr auto CCS811_SETTLE = 20min;        // CCS811 datasheet: run-in after power-up

struct Options {
    std::string font;
    int page = -1;        // -1: rotate
    int interval = 5;     // seconds per page
    bool sensors = true;
};

std::string find_font() {
    const std::vector<std::string> places = {
        "/usr/share/consolefonts/opiz13-6x8.psf",
        "/usr/local/share/opiz13/opiz13-6x8.psf",
        OPIZ13_FONT_DIR "/opiz13-6x8.psf",
    };
    for (const auto& p : places)
        if (fs::exists(p)) return p;
    throw std::runtime_error("opiz13-6x8.psf not found; pass --font PATH");
}

std::string clock_hhmm() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char b[8];
    std::strftime(b, sizeof b, "%H:%M", &tm);
    return b;
}

void push(std::deque<double>& h, std::optional<double> v) {
    if (!v) return;
    h.push_back(*v);
    if (h.size() > HISTORY) h.pop_front();
}

void usage() {
    std::cout << "usage: opiz13d [--font PATH] [--page 1|2|3] [--interval SECONDS] [--no-sensors]\n"
                 "OLED dashboard: ENV, SYS and NET pages, rotating. Run as root.\n";
}

}   // namespace

int main(int argc, char** argv) {
    Options o;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) throw std::invalid_argument(a + " needs a value");
                return argv[++i];
            };
            if (a == "--font") o.font = next();
            else if (a == "--page") o.page = std::stoi(next()) - 1;
            else if (a == "--interval") o.interval = std::max(1, std::stoi(next()));
            else if (a == "--no-sensors") o.sensors = false;
            else if (a == "-h" || a == "--help") return usage(), 0;
            else throw std::invalid_argument("unknown option " + a);
        }
        if (o.page < -1 || o.page >= PAGES) throw std::invalid_argument("--page is 1, 2 or 3");
    } catch (const std::exception& e) {
        std::cerr << "opiz13d: " << e.what() << "\n";
        usage();
        return 1;
    }

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    try {
        const Font font(o.font.empty() ? find_font() : o.font);
        Display display;   // enabling the display switches the 3V3 rail on

        // Sensors are optional: without them the ENV page says why. Declared
        // after the display, so they are switched off before the rail goes.
        DashData d;
        std::unique_ptr<Shift595> sr;
        std::unique_ptr<EnvSensors> env;
        auto start = std::chrono::steady_clock::now();   // sensors powered since
        auto next_try = start;
        if (!o.sensors) d.env_error = "--no-sensors";
        auto next_sample = start;
        Canvas c;

        for (long tick = 0; !g_stop; ++tick) {
            const auto now = std::chrono::steady_clock::now();

            // Sensors: (re)try every 10 s until they come up, so a bus or
            // overlay that is not ready yet at start does not disable them.
            if (o.sensors && !env && now >= next_try) {
                next_try = now + 10s;
                try {
                    if (!sr) sr = std::make_unique<Shift595>();
                    env = std::make_unique<EnvSensors>(*sr);
                    start = now;
                    d.env_error.clear();
                    std::cerr << "opiz13d: sensors on\n";
                } catch (const std::exception& e) {
                    sr.reset();
                    if (d.env_error != e.what()) std::cerr << "opiz13d: sensors off: " << e.what() << "\n";
                    d.env_error = e.what();
                }
            }
            d.env_available = env != nullptr;
            if (env) d.env = env->poll();
            d.ccs811_settling = now - start < CCS811_SETTLE;
            d.sys = read_sysinfo();
            d.clock = clock_hhmm();
            if (now >= next_sample) {
                push(d.temp_hist, d.env.temp_c);
                push(d.cpu_hist, d.sys.cpu_temp_c);
                next_sample += SAMPLE_EVERY;
            }

            const int page = o.page >= 0 ? o.page : static_cast<int>(tick / o.interval % PAGES);
            draw_page(c, font, page, d);
            display.show(c);

            // Wait for the next second, waking early on a signal.
            const auto wake = now + 1s;
            while (!g_stop && std::chrono::steady_clock::now() < wake) std::this_thread::sleep_for(50ms);
        }
        // Destructors run in reverse: sensors off, then the display is released
        // (the console comes back, and the rail goes off if nothing else uses it).
    } catch (const std::exception& e) {
        std::cerr << "opiz13d: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
