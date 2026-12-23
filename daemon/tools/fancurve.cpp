// SPDX-License-Identifier: MIT
//
// opiz13-fancurve: a terminal UI for the opiz13-fan curves. No libraries: raw
// terminal mode and ANSI escape codes.
//
//   sudo opiz13-fancurve            edit live (changes apply as you type)
//   sudo opiz13-fancurve --apply    load /etc/opiz13/fan-curves.conf into the driver
//
// The driver (kernel/drivers/opiz13-fan) exposes each fan's curve as hwmon
// attributes pwmN_auto_pointM_temp (millidegrees C) and _pwm (0-255), plus
// pwmN_enable (0 full, 1 manual, 2 curve) and pwmN (current speed). This tool
// only reads and writes those files. They reset at reboot, so `s` saves the
// curves and opiz13-fancurve.service applies them at boot.

#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr int POINTS = 5;
constexpr int PWM_MAX = 255;
constexpr const char* CONF = "/etc/opiz13/fan-curves.conf";

// --- the driver's files ------------------------------------------------------

struct Point {
    int temp = 0;   // millidegrees C
    int pwm = 0;    // 0-255
};

struct Fan {
    Point pts[POINTS];
    int pwm = 0;      // current speed
    int mode = 2;     // 0 full, 1 manual, 2 curve
    int hz = 0;       // PWM frequency; 0 = the driver has no pwmN_freq
};

std::optional<fs::path> find_hwmon() {
    // A fake hwmon folder for trying the tool without the driver.
    if (const char* fake = std::getenv("OPIZ13_FAN_HWMON")) return fs::path(fake);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/hwmon", ec)) {
        std::string name;
        std::ifstream(e.path() / "name") >> name;
        if (name == "opiz13_fan") return e.path();
    }
    return std::nullopt;
}

std::optional<long> read_long(const fs::path& p) {
    std::ifstream f(p);
    long v;
    if (f >> v) return v;
    return std::nullopt;
}

bool write_long(const fs::path& p, long v) {
    std::ofstream f(p);
    f << v << '\n';
    f.flush();
    return static_cast<bool>(f);
}

std::string pfile(int fan, const char* what) {
    return "pwm" + std::to_string(fan + 1) + what;
}

std::string point_file(int fan, int pt, const char* what) {
    return "pwm" + std::to_string(fan + 1) + "_auto_point" + std::to_string(pt + 1) + what;
}

int count_fans(const fs::path& hw) {
    int n = 0;
    while (fs::exists(hw / ("pwm" + std::to_string(n + 1)))) ++n;
    return n;
}

void load(const fs::path& hw, std::vector<Fan>& fans) {
    for (int f = 0; f < static_cast<int>(fans.size()); ++f) {
        auto& fan = fans[f];
        fan.pwm = static_cast<int>(read_long(hw / pfile(f, "")).value_or(0));
        fan.mode = static_cast<int>(read_long(hw / pfile(f, "_enable")).value_or(2));
        fan.hz = static_cast<int>(read_long(hw / pfile(f, "_freq")).value_or(0));
        for (int p = 0; p < POINTS; ++p) {
            fan.pts[p].temp = static_cast<int>(read_long(hw / point_file(f, p, "_temp")).value_or(0));
            fan.pts[p].pwm = static_cast<int>(read_long(hw / point_file(f, p, "_pwm")).value_or(0));
        }
    }
}

// The driver refuses a point temperature outside its neighbours, so a whole new
// curve may need a few passes before every point lands.
bool write_curve(const fs::path& hw, int f, const Point (&pts)[POINTS]) {
    for (int pass = 0; pass < POINTS; ++pass) {
        bool all = true;
        for (int p = 0; p < POINTS; ++p)
            if (!write_long(hw / point_file(f, p, "_temp"), pts[p].temp)) all = false;
        if (all) break;
    }
    bool ok = true;
    for (int p = 0; p < POINTS; ++p) {
        ok &= write_long(hw / point_file(f, p, "_pwm"), pts[p].pwm);
        ok &= read_long(hw / point_file(f, p, "_temp")).value_or(-1) == pts[p].temp;
    }
    return ok;
}

// Same arithmetic as the driver's curve_lookup(), so the graph is what the
// fan does.
int lookup(const Point (&c)[POINTS], int temp) {
    if (temp <= c[0].temp) return c[0].pwm;
    for (int i = 1; i < POINTS; ++i) {
        if (temp <= c[i].temp) {
            const int dt = c[i].temp - c[i - 1].temp;
            const int dp = c[i].pwm - c[i - 1].pwm;
            if (dt <= 0) return c[i].pwm;
            return c[i - 1].pwm + dp * (temp - c[i - 1].temp) / dt;
        }
    }
    return c[POINTS - 1].pwm;
}

int to_pct(int pwm) { return (pwm * 100 + 127) / 255; }
int to_pwm(int pct) { return std::clamp((pct * 255 + 50) / 100, 0, PWM_MAX); }

// --- saved curves ------------------------------------------------------------

// One line per fan: "fan1 44000:0 45000:90 50000:140 55000:200 60000:255 hz=50"
// (hz= optional: the PWM frequency)
bool save(const std::vector<Fan>& fans, std::string& msg) {
    std::error_code ec;
    fs::create_directories(fs::path(CONF).parent_path(), ec);
    std::ofstream f(CONF);
    f << "# opiz13-fancurve: fan curves, <millidegrees C>:<speed 0-255>, hz=<PWM frequency>\n";
    for (size_t i = 0; i < fans.size(); ++i) {
        f << "fan" << i + 1;
        for (const auto& p : fans[i].pts) f << ' ' << p.temp << ':' << p.pwm;
        if (fans[i].hz) f << " hz=" << fans[i].hz;
        f << '\n';
    }
    msg = f ? std::string("saved to ") + CONF : std::string("can't write ") + CONF + " (sudo?)";
    return static_cast<bool>(f);
}

int apply_saved() {
    std::ifstream f(CONF);
    if (!f) {
        std::cerr << "opiz13-fancurve: no " << CONF << ", keeping the device tree curves\n";
        return 0;
    }
    // The module may load a little after us at boot: wait up to 30 s.
    std::optional<fs::path> hw;
    for (int i = 0; i < 60 && !(hw = find_hwmon()); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (!hw) {
        std::cerr << "opiz13-fancurve: no opiz13_fan hwmon device\n";
        return 1;
    }
    const int nfans = count_fans(*hw);
    int bad = 0;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream in(line);
        std::string name;
        in >> name;
        if (name.rfind("fan", 0) != 0) continue;
        const int fi = std::stoi(name.substr(3)) - 1;
        if (fi < 0 || fi >= nfans) continue;
        Point pts[POINTS];
        int n = 0;
        std::string tok;
        while (n < POINTS && in >> tok) {
            const auto colon = tok.find(':');
            if (colon == std::string::npos) break;
            pts[n].temp = std::stoi(tok.substr(0, colon));
            pts[n].pwm = std::clamp(std::stoi(tok.substr(colon + 1)), 0, PWM_MAX);
            ++n;
        }
        int hz = 0;
        if (in >> tok && tok.rfind("hz=", 0) == 0) hz = std::stoi(tok.substr(3));
        if (n != POINTS) {
            std::cerr << "opiz13-fancurve: " << name << ": need " << POINTS << " points\n";
            ++bad;
            continue;
        }
        if (!write_curve(*hw, fi, pts)) {
            std::cerr << "opiz13-fancurve: " << name << ": driver refused the curve\n";
            ++bad;
            continue;
        }
        if (hz && !write_long(*hw / pfile(fi, "_freq"), hz)) {
            std::cerr << "opiz13-fancurve: " << name << ": driver refused " << hz << " Hz\n";
            ++bad;
        }
        write_long(*hw / pfile(fi, "_enable"), 2);
        std::cout << "opiz13-fancurve: " << name << " curve applied\n";
    }
    return bad ? 1 : 0;
}

// --- terminal ------------------------------------------------------------------

termios g_saved;
volatile sig_atomic_t g_resized = 0;

extern "C" void on_winch(int) { g_resized = 1; }

void term_restore() {
    std::fputs("\x1b[0m\x1b[?25h\x1b[?1049l", stdout);
    std::fflush(stdout);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved);
}

void term_raw() {
    tcgetattr(STDIN_FILENO, &g_saved);
    termios t = g_saved;
    t.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
    t.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    std::fputs("\x1b[?1049h\x1b[?25l", stdout);   // alternate screen, no cursor
}

enum Key { K_NONE, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_PGUP, K_PGDN, K_OTHER };

struct Input {
    Key key = K_NONE;
    char ch = 0;
};

Input read_key() {
    char b[16];
    const ssize_t n = ::read(STDIN_FILENO, b, sizeof b);
    if (n <= 0) return {};
    if (b[0] == 0x1b && n >= 3 && b[1] == '[') {
        switch (b[2]) {
        case 'A': return {K_UP, 0};
        case 'B': return {K_DOWN, 0};
        case 'C': return {K_RIGHT, 0};
        case 'D': return {K_LEFT, 0};
        case '5': return {K_PGUP, 0};
        case '6': return {K_PGDN, 0};
        }
        return {K_OTHER, 0};
    }
    return {K_OTHER, b[0]};
}

// --- drawing --------------------------------------------------------------------

struct Cell {
    std::string ch = " ";
    const char* style = "";
};

constexpr const char* RESET = "\x1b[0m";
constexpr const char* DIM = "\x1b[2m";
constexpr const char* SEL = "\x1b[1;32m";        // selected fan's curve
constexpr const char* OTHER = "\x1b[36m";        // the other fan's curve
constexpr const char* PT = "\x1b[1;33m";         // points
constexpr const char* PT_SEL = "\x1b[1;30;43m";  // the point being edited
constexpr const char* NOW = "\x1b[1;31m";        // operating point

const char* MODE_NAMES[] = {"full speed", "manual", "curve"};

struct Ui {
    fs::path hw;
    std::vector<Fan> fans;
    int temp = 0;        // source temperature, millidegrees
    int fan = 0;         // selected fan
    int point = 0;       // selected point
    std::string msg;
};

void draw(const Ui& ui) {
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0) {   // not a terminal
        ws.ws_col = static_cast<unsigned short>(std::atoi(std::getenv("COLUMNS") ? std::getenv("COLUMNS") : "80"));
        ws.ws_row = static_cast<unsigned short>(std::atoi(std::getenv("LINES") ? std::getenv("LINES") : "24"));
    }
    const int cols = std::max<int>(ws.ws_col, 40), rows = std::max<int>(ws.ws_row, 16);
    const int left = 5;                 // "100% " axis labels
    const int gw = cols - left - 1;     // graph width
    const int gh = rows - 7;            // graph height (title, axis, status, help)

    const Fan& sel = ui.fans[ui.fan];

    // Temperature range: all points and the current temperature, 5 C margins.
    int lo = ui.temp, hi = ui.temp;
    for (const auto& f : ui.fans) {
        lo = std::min(lo, f.pts[0].temp);
        hi = std::max(hi, f.pts[POINTS - 1].temp);
    }
    const int tmin = static_cast<int>(std::floor((lo / 1000.0 - 5) / 5) * 5);
    const int tmax = static_cast<int>(std::ceil((hi / 1000.0 + 5) / 5) * 5);
    auto col_temp = [&](int x) { return (tmin * 1000) + static_cast<long>(tmax - tmin) * 1000 * x / (gw - 1); };
    auto temp_col = [&](int t) {
        return static_cast<int>(std::lround((t / 1000.0 - tmin) * (gw - 1) / (tmax - tmin)));
    };
    auto pct_row = [&](int pct) { return gh - 1 - static_cast<int>(std::lround(pct * (gh - 1) / 100.0)); };

    std::vector<std::vector<Cell>> g(gh, std::vector<Cell>(gw));

    // Grid: every 25 %, dotted.
    for (int pct = 25; pct <= 100; pct += 25)
        for (int x = 0; x < gw; x += 2) g[pct_row(pct)][x] = {"·", DIM};

    // Current temperature: a vertical line.
    const int now_x = temp_col(ui.temp);
    if (now_x >= 0 && now_x < gw)
        for (int y = 0; y < gh; ++y) g[y][now_x] = {"┊", NOW};

    // Curves: the other fan first, the selected one on top.
    auto plot = [&](const Fan& f, const char* style, const char* dot) {
        int prev = -1;
        for (int x = 0; x < gw; ++x) {
            const int y = pct_row(to_pct(lookup(f.pts, static_cast<int>(col_temp(x)))));
            if (prev >= 0)
                for (int yy = std::min(prev, y) + 1; yy < std::max(prev, y); ++yy) g[yy][x] = {"│", style};
            g[y][x] = {dot, style};
            prev = y;
        }
    };
    for (size_t i = 0; i < ui.fans.size(); ++i)
        if (static_cast<int>(i) != ui.fan) plot(ui.fans[i], OTHER, "•");
    plot(sel, SEL, "█");

    // Points of the selected fan, numbered.
    for (int p = 0; p < POINTS; ++p) {
        const int x = temp_col(sel.pts[p].temp), y = pct_row(to_pct(sel.pts[p].pwm));
        if (x >= 0 && x < gw) g[y][x] = {std::to_string(p + 1), p == ui.point ? PT_SEL : PT};
    }

    // Operating point: current temperature and the fan's current speed.
    const int now_y = pct_row(to_pct(sel.pwm));
    if (now_x >= 0 && now_x < gw) g[now_y][now_x] = {"◆", NOW};

    std::string out = "\x1b[H";
    char b[256];

    // Title: fan tabs.
    out += " opiz13-fancurve   ";
    for (size_t i = 0; i < ui.fans.size(); ++i) {
        if (ui.fans[i].hz)
            std::snprintf(b, sizeof b, " fan%zu: %s %d Hz ", i + 1, MODE_NAMES[std::clamp(ui.fans[i].mode, 0, 2)],
                          ui.fans[i].hz);
        else
            std::snprintf(b, sizeof b, " fan%zu: %s ", i + 1, MODE_NAMES[std::clamp(ui.fans[i].mode, 0, 2)]);
        out += static_cast<int>(i) == ui.fan ? std::string("\x1b[7m") + b + RESET : std::string(b);
        out += "  ";
    }
    out += "\x1b[K\r\n";

    for (int y = 0; y < gh; ++y) {
        std::snprintf(b, sizeof b, "     ");
        for (int pct = 0; pct <= 100; pct += 25)   // labels on the grid rows
            if (pct_row(pct) == y) std::snprintf(b, sizeof b, "%3d%% ", pct);
        out += DIM;
        out += b;
        out += RESET;
        for (const auto& c : g[y]) {
            out += c.style;
            out += c.ch;
            if (*c.style) out += RESET;
        }
        out += "\x1b[K\r\n";
    }

    // X axis: a label every 5 or 10 C, whichever fits.
    std::string axis(static_cast<size_t>(cols - 1), ' ');
    const int step = (tmax - tmin) * 4 > gw ? 10 : 5;
    for (int t = tmin; t <= tmax; t += step) {
        const std::string s = std::to_string(t) + "C";
        const int x = left + temp_col(t * 1000) - static_cast<int>(s.size()) / 2;
        if (x >= 0 && x + static_cast<int>(s.size()) <= cols - 1) axis.replace(static_cast<size_t>(x), s.size(), s);
    }
    out += DIM + axis + RESET + "\x1b[K\r\n";

    // Status.
    const Point& p = sel.pts[ui.point];
    std::snprintf(b, sizeof b,
                  " %.1f C now, fan%d at %d%%   point %d: %.1f C -> %d%%   ",
                  ui.temp / 1000.0, ui.fan + 1, to_pct(sel.pwm), ui.point + 1, p.temp / 1000.0, to_pct(p.pwm));
    out += b;
    out += std::string(NOW) + ui.msg + RESET + "\x1b[K\r\n";
    // Two help lines, each cut to the terminal width so nothing wraps.
    std::string keys = sel.mode == 1
        ? std::string(" manual: up/down speed 1%  pgup/pgdn 10%")
        : std::string(" left/right point  up/down speed 1%  pgup/pgdn 10%  [ ] { } point 1/5C");
    std::string more = sel.mode == 1
        ? std::string(" f F freq  m mode  tab fan  s save  q quit")
        : std::string(" , . < > curve 1/5C  c clone +5C  f F freq  m mode  tab fan  s save  q quit");
    const size_t w = static_cast<size_t>(cols - 1);
    keys.resize(std::min(keys.size(), w));
    more.resize(std::min(more.size(), w));
    out += DIM + keys + "\x1b[K\r\n" + more + RESET;
    out += "\x1b[K\x1b[J";

    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
}

// --- editing --------------------------------------------------------------------

void edit_speed(Ui& ui, int dpct) {
    Fan& f = ui.fans[ui.fan];
    if (f.mode == 1) {   // manual: the fan's speed itself
        const int v = to_pwm(std::clamp(to_pct(f.pwm) + dpct, 0, 100));
        if (!write_long(ui.hw / pfile(ui.fan, ""), v)) ui.msg = "write refused";
        return;
    }
    Point& p = f.pts[ui.point];
    const int v = to_pwm(std::clamp(to_pct(p.pwm) + dpct, 0, 100));
    if (!write_long(ui.hw / point_file(ui.fan, ui.point, "_pwm"), v)) ui.msg = "write refused";
}

void edit_temp(Ui& ui, int dmc) {
    Fan& f = ui.fans[ui.fan];
    if (f.mode == 1) return;
    const int i = ui.point;
    // Keep points in order: between the neighbours, as the driver insists.
    const int lo = i > 0 ? f.pts[i - 1].temp : 0;
    const int hi = i < POINTS - 1 ? f.pts[i + 1].temp : 125000;
    const int v = std::clamp(f.pts[i].temp + dmc, lo, hi);
    if (!write_long(ui.hw / point_file(ui.fan, i, "_temp"), v)) ui.msg = "write refused";
}

// Moves the whole curve, shape kept. The driver keeps every point between its
// neighbours, so write from the leading end: the last point first when moving up,
// the first point first when moving down.
void shift_curve(Ui& ui, int dmc) {
    Fan& f = ui.fans[ui.fan];
    if (f.mode == 1) return;
    dmc = std::clamp(dmc, -f.pts[0].temp, 125000 - f.pts[POINTS - 1].temp);
    if (dmc == 0) {
        ui.msg = "curve at the limit";
        return;
    }
    for (int k = 0; k < POINTS; ++k) {
        const int i = dmc > 0 ? POINTS - 1 - k : k;
        if (!write_long(ui.hw / point_file(ui.fan, i, "_temp"), f.pts[i].temp + dmc)) {
            ui.msg = "write refused";
            return;
        }
    }
}

// Copies the other fan's curve onto the selected one, 5 C later: a second fan
// that follows the first and joins a little after it.
void clone_curve(Ui& ui) {
    if (ui.fans.size() < 2) return;
    Fan& f = ui.fans[ui.fan];
    const Fan& src = ui.fans[(ui.fan + 1) % ui.fans.size()];
    const int dmc = std::min(5000, 125000 - src.pts[POINTS - 1].temp);
    Point pts[POINTS];
    for (int i = 0; i < POINTS; ++i) pts[i] = {src.pts[i].temp + dmc, src.pts[i].pwm};
    if (f.mode == 1) f.mode = 2;
    if (!write_curve(ui.hw, ui.fan, pts)) {
        ui.msg = "write refused";
        return;
    }
    write_long(ui.hw / pfile(ui.fan, "_enable"), 2);
    char b[64];
    std::snprintf(b, sizeof b, "fan%zu curve +%d C", (ui.fan + 1) % ui.fans.size() + 1, dmc / 1000);
    ui.msg = b;
}

// Steps the selected fan's PWM frequency through common values. The driver takes
// 5-500 Hz on a software-PWM fan and up to 100 kHz on a hardware one; it refuses
// the rest.
void step_freq(Ui& ui, int dir) {
    static constexpr int STEPS[] = {5,    10,   15,    20,    25,    30,    40,    50,    60,
                                    75,   100,  150,   200,   300,   500,   1000,  2000,  5000,
                                    10000, 20000, 25000, 30000, 40000, 50000, 100000};
    Fan& f = ui.fans[ui.fan];
    if (!f.hz) {
        ui.msg = "driver has no pwm_freq (update opiz13-fan)";
        return;
    }
    int next = f.hz;
    if (dir > 0) {
        for (int s : STEPS)
            if (s > f.hz) { next = s; break; }
    } else {
        for (int s : STEPS)
            if (s < f.hz) next = s;
    }
    if (next == f.hz) return;
    if (!write_long(ui.hw / pfile(ui.fan, "_freq"), next))
        ui.msg = "write refused (software PWM: 5-500 Hz)";
}

void cycle_mode(Ui& ui) {
    Fan& f = ui.fans[ui.fan];
    const int next = f.mode == 2 ? 1 : f.mode == 1 ? 0 : 2;   // curve -> manual -> full -> curve
    if (!write_long(ui.hw / pfile(ui.fan, "_enable"), next)) ui.msg = "write refused";
}

}   // namespace

int main(int argc, char** argv) {
    const std::string arg = argc > 1 ? argv[1] : "";
    if (arg == "--apply") return apply_saved();
    if (!arg.empty() && arg != "--snapshot") {
        std::cout << "usage: opiz13-fancurve [--apply]\n"
                     "  no option: edit the opiz13-fan curves live (run with sudo)\n"
                     "  --apply:   load " << CONF << " into the driver\n";
        return arg == "-h" || arg == "--help" ? 0 : 1;
    }

    Ui ui;
    const auto hw = find_hwmon();
    if (!hw) {
        std::cerr << "opiz13-fancurve: no opiz13_fan hwmon device; is opiz13-fan loaded?\n";
        return 1;
    }
    ui.hw = *hw;
    ui.fans.resize(static_cast<size_t>(count_fans(ui.hw)));
    if (ui.fans.empty()) {
        std::cerr << "opiz13-fancurve: the driver reports no fans\n";
        return 1;
    }
    if (::access((ui.hw / pfile(0, "_enable")).c_str(), W_OK) != 0)
        ui.msg = "read-only: run with sudo to edit";

    if (arg == "--snapshot") {   // one frame to stdout, for checking the layout
        load(ui.hw, ui.fans);
        ui.temp = static_cast<int>(read_long(ui.hw / "temp1_input").value_or(0));
        draw(ui);
        std::fputs("\n", stdout);
        return 0;
    }

    struct sigaction sa{};
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, nullptr);

    term_raw();
    bool quit = false;
    auto next_refresh = std::chrono::steady_clock::now();
    while (!quit) {
        const auto now = std::chrono::steady_clock::now();
        load(ui.hw, ui.fans);
        ui.temp = static_cast<int>(read_long(ui.hw / "temp1_input").value_or(0));
        draw(ui);
        next_refresh = now + std::chrono::seconds(1);

        // Wait for a key or the next refresh.
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                            next_refresh - std::chrono::steady_clock::now()).count());
        if (::poll(&pfd, 1, std::max(ms, 0)) <= 0) continue;

        const Input in = read_key();
        if (in.key != K_NONE) ui.msg.clear();
        switch (in.key) {
        case K_LEFT: ui.point = std::max(ui.point - 1, 0); break;
        case K_RIGHT: ui.point = std::min(ui.point + 1, POINTS - 1); break;
        case K_UP: edit_speed(ui, +1); break;
        case K_DOWN: edit_speed(ui, -1); break;
        case K_PGUP: edit_speed(ui, +10); break;
        case K_PGDN: edit_speed(ui, -10); break;
        case K_OTHER:
            switch (in.ch) {
            case 'q': case 'Q': case 3: quit = true; break;   // 3 = Ctrl-C
            case '\t': ui.fan = (ui.fan + 1) % static_cast<int>(ui.fans.size()); break;
            case '1': case '2': ui.fan = std::min(in.ch - '1', static_cast<int>(ui.fans.size()) - 1); break;
            case '[': edit_temp(ui, -1000); break;
            case ']': edit_temp(ui, +1000); break;
            case '{': edit_temp(ui, -5000); break;
            case '}': edit_temp(ui, +5000); break;
            case ',': shift_curve(ui, -1000); break;
            case '.': shift_curve(ui, +1000); break;
            case '<': shift_curve(ui, -5000); break;
            case '>': shift_curve(ui, +5000); break;
            case 'c': case 'C': clone_curve(ui); break;
            case 'f': step_freq(ui, +1); break;
            case 'F': step_freq(ui, -1); break;
            case 'm': case 'M': cycle_mode(ui); break;
            case 's': case 'S': load(ui.hw, ui.fans); save(ui.fans, ui.msg); break;
            }
            break;
        default: break;
        }
    }
    term_restore();
    return 0;
}
