// SPDX-License-Identifier: MIT
//
// opiz13d: the OPiZ13 status daemon. This first version is the OLED dashboard:
// three pages that rotate every few seconds (pages.cpp).
//
//   ENV  BMP280 temperature and pressure, CCS811 eCO2 and TVOC, temperature trend
//   SYS  CPU temperature, load, memory, uptime, CPU temperature trend
//   NET  hostname, IPv4 address per interface, logged-in users
//
// --console: a login screen. The dashboard shows until a key is pressed on the
// terminal (Ctrl-C included) or the face-board button; then the display goes
// back to the console and, with --exec, opiz13d becomes that program (agetty).
// It runs the program even if the dashboard fails, so a console login always
// comes up. See opiz13-console.conf.
//
// Needs: the opiz13-oled driver (kernel/drivers/opiz13-oled) and the overlay
// kernel/dts/opiz13.dts, plus opiz13-bench-i2c3 for the sensors. Run as root.

#include "board.hpp"
#include "display.hpp"
#include "pages.hpp"
#include "sensors.hpp"
#include "sysinfo.hpp"

#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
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

volatile sig_atomic_t g_stop = 0;   // signal: stop and exit
extern "C" void on_signal(int) { g_stop = 1; }
bool g_quit = false;                // --console: key or button, go on to --exec

constexpr size_t HISTORY = OLED_W;          // one trend sample per pixel column
constexpr auto FRAME = 200ms;                 // redraw and graph point every 200 ms
constexpr auto SAMPLE_EVERY = FRAME;         // 128 samples = the last 25.6 s
constexpr auto CCS811_SETTLE = 20min;        // CCS811 datasheet: run-in after power-up

struct Options {
    std::string font;
    int page = -1;        // -1: rotate
    int interval = 8;     // seconds per page
    bool sensors = true;
    bool console = false;               // quit on a key or the button
    std::vector<std::string> exec;      // program to become after the dashboard
};

// The terminal for --console: no echo, no line editing, and no signal keys, so
// Ctrl-C arrives as a byte like any other key. Restored, with typed-ahead input
// dropped, before the next program gets the terminal.
class RawTerminal {
public:
    RawTerminal() {
        if (!::isatty(STDIN_FILENO) || ::tcgetattr(STDIN_FILENO, &saved_) != 0) return;
        termios t = saved_;
        t.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        active_ = ::tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0;
    }
    ~RawTerminal() {
        if (!active_) return;
        ::tcflush(STDIN_FILENO, TCIFLUSH);
        ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
    }
    RawTerminal(const RawTerminal&) = delete;
    RawTerminal& operator=(const RawTerminal&) = delete;
    bool active() const { return active_; }

private:
    termios saved_{};
    bool active_ = false;
};

// Sleeps until `wake`. With --console, a key or a button press ends it early and
// sets g_quit.
void wait_until(std::chrono::steady_clock::time_point wake, bool keys, Button* button) {
    while (!g_stop && !g_quit) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            wake - std::chrono::steady_clock::now());
        if (left.count() <= 0) return;
        pollfd fds[2];
        nfds_t n = 0;
        if (keys) fds[n++] = {STDIN_FILENO, POLLIN, 0};
        if (button) fds[n++] = {button->fd(), POLLIN, 0};
        const int r = ::poll(fds, n, static_cast<int>(std::min<long long>(left.count(), 1000)));
        if (r <= 0) continue;   // timeout, or a signal (EINTR): loop checks g_stop
        for (nfds_t i = 0; i < n; ++i) {
            if (!fds[i].revents) continue;
            if (fds[i].fd == STDIN_FILENO) {
                char b[32];
                (void)!::read(STDIN_FILENO, b, sizeof b);   // any key; hangup reads 0
                g_quit = true;
            } else if (button->pressed()) {
                g_quit = true;
            }
        }
    }
}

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
                 "               [--console [--exec PROGRAM ARGS...]]\n"
                 "OLED dashboard: ENV, SYS and NET pages, rotating. Run as root.\n"
                 "  --console  run until a key on this terminal or the face-board button\n"
                 "  --exec     then become PROGRAM (must be last; e.g. agetty for a login)\n";
}

// The dashboard until a signal, or with --console until a key or the button.
// Returns 0, or 1 after an error it reported.
int run_dashboard(const Options& o) {
    try {
        const Font font(o.font.empty() ? find_font() : o.font);
        Display display;   // enabling the display switches the 3V3 rail on

        // The button is a convenience: without it, keys still work.
        std::unique_ptr<Button> button;
        if (o.console) {
            try {
                button = std::make_unique<Button>();
            } catch (const std::exception& e) {
                std::cerr << "opiz13d: no button: " << e.what() << "\n";
            }
        }
        const bool keys = o.console && ::isatty(STDIN_FILENO);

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

        const auto t0 = std::chrono::steady_clock::now();
        while (!g_stop && !g_quit) {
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

            // Pages rotate by time (--interval s each), whatever the frame rate.
            const auto shown = std::chrono::duration_cast<std::chrono::seconds>(now - t0).count();
            const int page = o.page >= 0 ? o.page : static_cast<int>(shown / o.interval % PAGES);
            draw_page(c, font, page, d);
            display.show(c);

            // Wait for the next frame; a signal, key or button press ends it early.
            wait_until(now + FRAME, keys, button.get());
        }
        // Destructors run in reverse: button released, sensors off, then the
        // display (the console comes back, and the rail goes off if nothing
        // else uses it).
    } catch (const std::exception& e) {
        std::cerr << "opiz13d: " << e.what() << "\n";
        return 1;
    }
    return 0;
}

}   // namespace

int main(int argc, char** argv) {
    Options o;
    bool options_ok = true;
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
            else if (a == "--console") o.console = true;
            else if (a == "--exec") {
                o.exec.assign(argv + i + 1, argv + argc);   // the rest is the program
                if (o.exec.empty()) throw std::invalid_argument("--exec needs a program");
                break;
            }
            else if (a == "-h" || a == "--help") return usage(), 0;
            else throw std::invalid_argument("unknown option " + a);
        }
        if (o.page < -1 || o.page >= PAGES) throw std::invalid_argument("--page is 1, 2 or 3");
        if (!o.exec.empty() && !o.console) throw std::invalid_argument("--exec needs --console");
    } catch (const std::exception& e) {
        std::cerr << "opiz13d: " << e.what() << "\n";
        usage();
        // A login screen must still give a login: skip the dashboard, run the program.
        if (o.exec.empty()) return 1;
        options_ok = false;
    }

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);

    int ret;
    {
        // Raw terminal only for --console, restored before the next program starts.
        std::unique_ptr<RawTerminal> term;
        if (o.console && options_ok) term = std::make_unique<RawTerminal>();
        ret = options_ok ? run_dashboard(o) : 1;
    }

    // The console redraws only its character cells when it gets the display
    // back, and the OLED's two right-hand columns are outside them (21 x 6 px =
    // 126 of 128), so stale pixels stay there. What `clear` sends fixes it: the
    // erase-scrollback (CSI 3 J) makes the console repaint everything, edges too.
    if (o.console && ::isatty(STDOUT_FILENO)) {
        static constexpr char CLEAR[] = "\x1b[H\x1b[2J\x1b[3J";
        (void)!::write(STDOUT_FILENO, CLEAR, sizeof CLEAR - 1);
    }

    // Stopped by a signal (systemd stopping the unit): just exit. Otherwise,
    // after a key, the button or an error, become the next program.
    if (o.exec.empty() || g_stop) return ret;
    std::vector<char*> args;
    for (auto& s : o.exec) args.push_back(s.data());
    args.push_back(nullptr);
    ::execv(args[0], args.data());
    std::cerr << "opiz13d: exec " << o.exec[0] << ": " << std::strerror(errno) << "\n";
    return 1;
}
