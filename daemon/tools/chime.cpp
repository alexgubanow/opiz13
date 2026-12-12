// SPDX-License-Identifier: MIT
//
// opiz13-chime: sounds on the face board buzzers, through opiz13-tone's input
// devices ("OPiZ13 buzzer 1" and "2", EV_SND). Two buzzers, two voices.
//
//   opiz13-chime boot|shutdown|logon|logoff|alarm   a built-in sound
//   opiz13-chime play FILE                          a tune file (format below)
//   opiz13-chime tone HZ [MS] [1|2]                 one tone, for testing
//   opiz13-chime print NAME|FILE                    what a tune plays, as text
//   opiz13-chime --pam                              from pam_exec: logon/logoff
//   opiz13-chime --watch [--alarm-at C] [--clear-at C]
//                                                   CPU temperature alarm
//
// Tune format, one statement per line; a # at the start of a word starts a comment:
//
//   tempo 120              quarter notes per minute (default 120)
//   v1: c7/8 e7/8 g7/4.    voice 1 (buzzer 1)
//   v2: r/8 c7/8 e7/4.     voice 2 (buzzer 2); v1:/v2: lines add up in order
//   buzzers both           play on both buzzers even when chime.conf picks one
//                          (the alarm: panic is never quiet)
//
// A note is a letter a-g, an optional # or b, an octave (a4 = 440 Hz), then
// /N for its length (1 whole, 2 half, 4 quarter, 8, 16, 32; default 4) and an
// optional dot for half as long again. r is a rest. Each note sounds for most
// of its length and leaves a short gap, so repeated notes stay separate. The
// buzzers are loudest around 2-4 kHz, octaves 6 and 7.
//
// Only one sound plays at a time: others wait their turn (a lock file in /run).
//
// Alternatives to audition live in a library (daemon/sounds): list, demo NAME,
// use NAME OPTION.

#include <fcntl.h>
#include <linux/input.h>
#include <signal.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

volatile sig_atomic_t g_stop = 0;
extern "C" void on_signal(int) { g_stop = 1; }

constexpr int VOICES = 2;
constexpr const char* LOCK = "/run/opiz13-chime.lock";

// --- the built-in sounds -----------------------------------------------------------

struct Builtin {
    const char* name;     // the sound: boot, shutdown, ...
    const char* option;   // its name among the options: play/use take it, like "builtin"
    const char* desc;
    const char* tune;
};

// Short and in the buzzers' loud range. Rising for coming up, falling for going
// away; where there is a second voice, it echoes the first a sixteenth later.
constexpr Builtin BUILTINS[] = {
    {"boot", "blip", "one short note: ready",
     "tempo 120\n"
     "v1: g7/16\n"},
    {"shutdown", "falling", "falling arpeggio",
     "tempo 120\n"
     "v1: g7/16 e7/16 c7/16 g6/4\n"
     "v2: r/16 g7/16 e7/16 c7/4\n"},
    {"logon", "up", "two notes up",
     "tempo 140\n"
     "v1: e7/16 a7/8\n"
     "v2: c7/16 e7/8\n"},
    {"logoff", "down", "two notes down",
     "tempo 140\n"
     "v1: a7/16 e7/8\n"
     "v2: e7/16 c7/8\n"},
    // Overheating: the buzzers take turns, low on buzzer 1, high on the loud
    // buzzer 2. Always both, whatever chime.conf says.
    {"alarm", "turns", "the buzzers take turns, low and high, on both always",
     "tempo 120\n"
     "buzzers both\n"
     "v1: e7/16 r/16 e7/16 r/16 e7/16 r/16 e7/16 r/16\n"
     "v2: r/16 a7/16 r/16 a7/16 r/16 a7/16 r/16 a7/16\n"},
    // Failed console password: two low buzzes, the buzzers a semitone apart so
    // they clash on purpose.
    {"err", "clash", "two low buzzes, a semitone apart on two buzzers",
     "tempo 120\n"
     "v1: c6/8 c6/8\n"
     "v2: c#6/8 c#6/8\n"},
};

constexpr const char* SOUND_DIR = "/etc/opiz13/sounds";

// A sound by name: /etc/opiz13/sounds/NAME.tune if it is there (edit sounds
// without rebuilding), else the built-in one.
std::optional<std::string> builtin(const std::string& name) {
    if (name.find('/') == std::string::npos) {
        std::ifstream f(std::string(SOUND_DIR) + "/" + name + ".tune");
        if (f) {
            std::stringstream s;
            s << f.rdbuf();
            return s.str();
        }
    }
    for (const auto& b : BUILTINS)
        if (name == b.name) return std::string(b.tune);
    return std::nullopt;
}

const Builtin* find_builtin(const std::string& name) {
    for (const auto& b : BUILTINS)
        if (name == b.name) return &b;
    return nullptr;
}

// "builtin" or the built-in's own option name (blip for boot).
bool is_builtin_option(const std::string& sound, const std::string& option) {
    const Builtin* b = find_builtin(sound);
    return b && (option == "builtin" || option == b->option);
}

// The compiled-in version, ignoring any override.
std::optional<std::string> compiled_in(const std::string& name) {
    for (const auto& b : BUILTINS)
        if (name == b.name) return std::string(b.tune);
    return std::nullopt;
}

// --- the sound library: alternatives to audition and pick ------------------------
//
// <sound>-<option>.tune files (daemon/sounds, installed to share/opiz13/sounds),
// each starting with a "# description" line. `use` copies one to
// /etc/opiz13/sounds/<sound>.tune, which builtin() then plays.

std::string read_file(const fs::path& p) {
    std::ifstream f(p);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

std::optional<fs::path> library_dir() {
    for (const char* d : {OPIZ13_SOUND_LIB, OPIZ13_SOUND_SRC})   // installed, else the checkout
        if (fs::is_directory(d)) return fs::path(d);
    return std::nullopt;
}

struct Option {
    std::string name;   // "sunrise"
    std::string desc;   // from the first "# " line
    fs::path file;
};

std::vector<Option> library(const std::string& sound) {
    std::vector<Option> out;
    const auto dir = library_dir();
    if (!dir) return out;
    const std::string prefix = sound + "-";
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(*dir, ec)) {
        const auto file = e.path().filename().string();
        if (e.path().extension() != ".tune" || file.rfind(prefix, 0) != 0) continue;
        std::string first;
        std::getline(std::ifstream(e.path()), first);
        out.push_back({e.path().stem().string().substr(prefix.size()),
                       first.rfind("# ", 0) == 0 ? first.substr(2) : "", e.path()});
    }
    std::sort(out.begin(), out.end(), [](const Option& a, const Option& b) { return a.name < b.name; });
    return out;
}

fs::path override_file(const std::string& sound) {
    return fs::path(SOUND_DIR) / (sound + ".tune");
}

// Which option the sound plays now: "builtin", a library option, or "custom".
std::string active(const std::string& sound) {
    const auto f = override_file(sound);
    if (!fs::exists(f)) return "builtin";
    const auto text = read_file(f);
    for (const auto& o : library(sound))
        if (read_file(o.file) == text) return o.name;
    return "custom";
}

// --- tunes -----------------------------------------------------------------------

struct Note {
    int hz;          // 0 = rest
    double beats;    // in quarter notes
};

struct Tune {
    double tempo = 120;
    bool both = false;   // "buzzers both": ignore the one-buzzer setting
    std::vector<Note> voice[VOICES];
};

int note_hz(const std::string& tok, size_t& i) {
    static constexpr int SEMI[] = {9, 11, 0, 2, 4, 5, 7};   // a b c d e f g
    const char letter = static_cast<char>(std::tolower(tok[i]));
    if (letter == 'r') {
        ++i;
        return 0;
    }
    if (letter < 'a' || letter > 'g') throw std::invalid_argument("bad note '" + tok + "'");
    int semi = SEMI[letter - 'a'];
    ++i;
    if (i < tok.size() && tok[i] == '#') ++semi, ++i;
    else if (i < tok.size() && tok[i] == 'b') --semi, ++i;
    if (i >= tok.size() || !std::isdigit(static_cast<unsigned char>(tok[i])))
        throw std::invalid_argument("note '" + tok + "' needs an octave");
    const int octave = tok[i++] - '0';
    const int midi = 12 * (octave + 1) + semi;
    return static_cast<int>(std::lround(440.0 * std::pow(2.0, (midi - 69) / 12.0)));
}

Note parse_note(const std::string& tok) {
    size_t i = 0;
    Note n{note_hz(tok, i), 1.0};
    if (i < tok.size() && tok[i] == '/') {
        size_t used = 0;
        const int len = std::stoi(tok.substr(i + 1), &used);
        if (len != 1 && len != 2 && len != 4 && len != 8 && len != 16 && len != 32)
            throw std::invalid_argument("length in '" + tok + "' is 1, 2, 4, 8, 16 or 32");
        n.beats = 4.0 / len;
        i += 1 + used;
    }
    if (i < tok.size() && tok[i] == '.') {
        n.beats *= 1.5;
        ++i;
    }
    if (i != tok.size()) throw std::invalid_argument("bad note '" + tok + "'");
    return n;
}

Tune parse_tune(const std::string& text) {
    Tune t;
    std::istringstream in(text);
    std::string line;
    for (int lineno = 1; std::getline(in, line); ++lineno) {
        try {
            // A comment starts at a # that begins a word (c#7 is a note).
            for (size_t h = line.find('#'); h != std::string::npos; h = line.find('#', h + 1))
                if (h == 0 || std::isspace(static_cast<unsigned char>(line[h - 1]))) {
                    line.erase(h);
                    break;
                }
            std::istringstream words(line);
            std::string head;
            if (!(words >> head)) continue;
            if (head == "tempo") {
                if (!(words >> t.tempo) || t.tempo < 20 || t.tempo > 400)
                    throw std::invalid_argument("tempo is 20-400");
                continue;
            }
            if (head == "buzzers") {
                std::string v;
                if (!(words >> v) || v != "both") throw std::invalid_argument("buzzers takes only both");
                t.both = true;
                continue;
            }
            int v = -1;
            if (head == "v1:") v = 0;
            else if (head == "v2:") v = 1;
            else throw std::invalid_argument("expected tempo, v1: or v2:, got '" + head + "'");
            std::string tok;
            while (words >> tok) t.voice[v].push_back(parse_note(tok));
        } catch (const std::exception& e) {
            throw std::invalid_argument("line " + std::to_string(lineno) + ": " + e.what());
        }
    }
    return t;
}

// --- the buzzers -------------------------------------------------------------------

// /dev/input/eventN whose device name is "OPiZ13 buzzer <n>".
std::optional<std::string> find_buzzer(int n) {
    const std::string want = "OPiZ13 buzzer " + std::to_string(n);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/input", ec)) {
        const auto name = e.path().filename().string();
        if (name.rfind("event", 0) != 0) continue;
        std::string dev;
        std::getline(std::ifstream(e.path() / "device" / "name"), dev);
        if (dev == want) return "/dev/input/" + name;
    }
    return std::nullopt;
}

// Which buzzers play, from /etc/opiz13/chime.conf ("buzzers both|1|2", set with
// `opiz13-chime buzzers`). Returns -1 for both, else the one buzzer (0 or 1).
// With one buzzer a tune plays its first voice there and drops the second.
constexpr const char* CONF = "/etc/opiz13/chime.conf";

int solo_buzzer() {
    std::ifstream f(CONF);
    for (std::string line; std::getline(f, line);) {
        std::istringstream in(line);
        std::string key, value;
        if (!(in >> key >> value) || key != "buzzers") continue;   // comment lines fail the key test
        if (value == "1") return 0;
        if (value == "2") return 1;
    }
    return -1;
}

class Buzzers {
public:
    Buzzers() {
        for (int v = 0; v < VOICES; ++v) {
            if (const auto path = find_buzzer(v + 1)) fd_[v] = ::open(path->c_str(), O_WRONLY | O_CLOEXEC);
            if (fd_[v] >= 0) any_ = true;
        }
        if (!any_) throw std::runtime_error("no OPiZ13 buzzer input devices; is opiz13-tone loaded?");
    }
    ~Buzzers() {
        for (int v = 0; v < VOICES; ++v) {
            if (fd_[v] < 0) continue;
            set(v, 0);
            ::close(fd_[v]);
        }
    }
    Buzzers(const Buzzers&) = delete;
    Buzzers& operator=(const Buzzers&) = delete;

    bool has(int v) const { return fd_[v] >= 0; }

    void set(int v, int hz) {
        if (fd_[v] < 0) return;
        input_event ev{};
        ev.type = EV_SND;
        ev.code = SND_TONE;
        ev.value = hz;
        (void)!::write(fd_[v], &ev, sizeof ev);
    }

private:
    int fd_[VOICES] = {-1, -1};
    bool any_ = false;
};

// Waits on the monotonic clock until `ns` after `start`. False if a signal
// asked to stop.
bool sleep_until(const timespec& start, int64_t ns) {
    timespec at = start;
    at.tv_sec += ns / 1000000000;
    at.tv_nsec += ns % 1000000000;
    if (at.tv_nsec >= 1000000000) {
        at.tv_sec += 1;
        at.tv_nsec -= 1000000000;
    }
    while (!g_stop) {
        const int r = ::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr);
        if (r == 0) return true;
        if (r != EINTR) return false;
    }
    return false;
}

struct Event {
    int64_t at_ns;
    int voice;
    int hz;   // 0 = silent
};

// Both voices as one list of tone changes in time order, each on the buzzer
// that plays it: voice 1 on buzzer 1 and voice 2 on buzzer 2, or with one buzzer
// (chime.conf) voice 1 there and voice 2 dropped, unless the tune says
// "buzzers both". Event::voice is the buzzer.
std::vector<Event> schedule(const Tune& t) {
    std::vector<Event> events;
    const double beat_ns = 60e9 / t.tempo;
    const int solo = t.both ? -1 : solo_buzzer();
    for (int v = 0; v < VOICES; ++v) {
        const int buzzer = solo < 0 ? v : (v == 0 ? solo : -1);
        if (buzzer < 0) continue;
        int64_t at = 0;
        for (const auto& n : t.voice[v]) {
            const auto len = static_cast<int64_t>(n.beats * beat_ns);
            // A short gap at the end of each note: 10 %, 10-40 ms.
            const auto gap = std::clamp<int64_t>(len / 10, 10'000'000, 40'000'000);
            if (n.hz) {
                events.push_back({at, buzzer, n.hz});
                events.push_back({at + std::max<int64_t>(len - gap, len / 2), buzzer, 0});
            }
            at += len;
        }
    }
    // Stable: at the same instant a stop comes before the next start.
    std::stable_sort(events.begin(), events.end(),
                     [](const Event& a, const Event& b) { return a.at_ns < b.at_ns; });
    return events;
}

// Plays both voices together, on one clock.
void play(Buzzers& bz, const Tune& t) {
    const auto events = schedule(t);
    timespec start{};
    ::clock_gettime(CLOCK_MONOTONIC, &start);
    for (const auto& e : events) {
        if (!sleep_until(start, e.at_ns)) break;
        bz.set(e.voice, e.hz);
    }
    for (int v = 0; v < VOICES; ++v) bz.set(v, 0);
}

// One sound at a time, system-wide: the lock waits for the one playing.
class PlayLock {
public:
    PlayLock() {
        fd_ = ::open(LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ >= 0) ::flock(fd_, LOCK_EX);
    }
    ~PlayLock() {
        if (fd_ >= 0) ::close(fd_);
    }
    PlayLock(const PlayLock&) = delete;
    PlayLock& operator=(const PlayLock&) = delete;

private:
    int fd_ = -1;
};

void play_text(const std::string& text) {
    const Tune t = parse_tune(text);
    PlayLock lock;
    Buzzers bz;
    play(bz, t);
}

// --- pam_exec ------------------------------------------------------------------------

// pam_exec runs us and waits for us: answer at once and play from a child in
// the background, so login is never held up. In /etc/pam.d/login:
//
//   auth [success=1 default=bad] substack common-auth
//   auth optional pam_exec.so quiet /usr/local/bin/opiz13-chime --pam
//   session optional pam_exec.so quiet /usr/local/bin/opiz13-chime --pam
//
// The auth line is only reached after a wrong password (success jumps over
// it), and the failure is already recorded, so nothing here can turn it into
// a success. PAM_TYPE says which: auth = err, open/close_session = logon/logoff.
int pam_mode() {
    const char* type = std::getenv("PAM_TYPE");
    const char* sound = nullptr;
    if (type && std::strcmp(type, "auth") == 0) sound = "err";
    else if (type && std::strcmp(type, "open_session") == 0) sound = "logon";
    else if (type && std::strcmp(type, "close_session") == 0) sound = "logoff";
    if (!sound) return 0;

    const pid_t pid = ::fork();
    if (pid != 0) return 0;   // parent (or fork failed): pam_exec carries on
    ::setsid();
    const int null = ::open("/dev/null", O_RDWR);
    if (null >= 0) {
        ::dup2(null, 0);
        ::dup2(null, 1);
        ::dup2(null, 2);
        if (null > 2) ::close(null);
    }
    try {
        play_text(*builtin(sound));
    } catch (...) {
    }
    ::_exit(0);
}

// --- temperature alarm ----------------------------------------------------------------

std::optional<fs::path> find_zone(const std::string& type) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/thermal", ec)) {
        if (e.path().filename().string().rfind("thermal_zone", 0) != 0) continue;
        std::string t;
        std::getline(std::ifstream(e.path() / "type"), t);
        if (t == type) return e.path() / "temp";
    }
    return std::nullopt;
}

void play_named(const char* name) {
    try {
        play_text(*builtin(name));
    } catch (const std::exception& e) {
        std::cerr << "opiz13-chime: " << e.what() << "\n";
    }
}

// Sounds the alarm when the CPU reaches `alarm_at`, again every 30 s while it
// stays hot, and stops once it is back under `clear_at`.
int watch_mode(double alarm_at, double clear_at) {
    using namespace std::chrono;
    const auto zone = find_zone("cpu-thermal");
    if (!zone) {
        std::cerr << "opiz13-chime: no cpu-thermal zone\n";
        return 1;
    }
    std::cerr << "opiz13-chime: watching " << zone->string() << ", alarm at " << alarm_at
              << " C, clear under " << clear_at << " C\n";
    bool hot = false;
    auto next_alarm = steady_clock::now();
    while (!g_stop) {
        long mc = 0;
        if (std::ifstream(*zone) >> mc) {
            const double c = mc / 1000.0;
            if (!hot && c >= alarm_at) {
                hot = true;
                next_alarm = steady_clock::now();
                std::cerr << "opiz13-chime: CPU at " << c << " C: alarm\n";
            } else if (hot && c < clear_at) {
                hot = false;
                std::cerr << "opiz13-chime: CPU back to " << c << " C\n";
            }
            if (hot && steady_clock::now() >= next_alarm) {
                play_named("alarm");
                next_alarm = steady_clock::now() + 30s;
            }
        }
        for (int i = 0; i < 20 && !g_stop; ++i) std::this_thread::sleep_for(100ms);   // 2 s
    }
    return 0;
}

// Steps a buzzer through frequencies, printing each, to find where it is
// loudest: a passive buzzer has a resonance, and notes near it sound fullest.
int sweep(int which, int from, int to, int step) {
    PlayLock lock;
    Buzzers bz;
    if (!bz.has(which - 1)) throw std::runtime_error("no buzzer " + std::to_string(which));
    timespec start{};
    ::clock_gettime(CLOCK_MONOTONIC, &start);
    int64_t at = 0;
    for (int hz = from; hz <= to && !g_stop; hz += step) {
        std::printf("%5d Hz\n", hz);
        std::fflush(stdout);
        bz.set(which - 1, hz);
        at += 350'000'000;
        if (!sleep_until(start, at)) break;
    }
    return 0;   // Buzzers' destructor stops the tone
}

void usage() {
    std::cout << "usage: opiz13-chime boot|shutdown|logon|logoff|alarm|err\n"
                 "       opiz13-chime buzzers [1|2|both]      which buzzers play (default both)\n"
                 "       opiz13-chime list                    sounds, their options, which plays\n"
                 "       opiz13-chime demo [NAME...]          hear every option, named\n"
                 "       opiz13-chime use NAME OPTION         pick one\n"
                 "       opiz13-chime play NAME OPTION|FILE|OPTION\n"
                 "       opiz13-chime tone HZ [MS] [1|2]\n"
                 "       opiz13-chime sweep [1|2] [FROM TO STEP]\n"
                 "       opiz13-chime print NAME|FILE\n"
                 "       opiz13-chime show NAME\n"
                 "       opiz13-chime --pam\n"
                 "       opiz13-chime --watch [--alarm-at C] [--clear-at C]\n"
                 "Sounds on the face board buzzers (opiz13-tone). A file\n"
                 "/etc/opiz13/sounds/NAME.tune replaces the built-in sound NAME (use writes it;\n"
                 "show prints the built-in one to start from). Tune format: see the source.\n";
}

}   // namespace

int main(int argc, char** argv) {
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    const std::vector<std::string> args(argv + 1, argv + argc);
    try {
        if (args.empty() || args[0] == "-h" || args[0] == "--help") {
            usage();
            return args.empty() ? 1 : 0;
        }
        const std::string& cmd = args[0];
        if (cmd == "--pam") return pam_mode();
        if (cmd == "--watch") {
            double alarm_at = 85, clear_at = 80;
            for (size_t i = 1; i < args.size(); ++i) {
                if (i + 1 >= args.size()) throw std::invalid_argument(args[i] + " needs a value");
                if (args[i] == "--alarm-at") alarm_at = std::stod(args[++i]);
                else if (args[i] == "--clear-at") clear_at = std::stod(args[++i]);
                else throw std::invalid_argument("unknown option " + args[i]);
            }
            if (clear_at >= alarm_at) throw std::invalid_argument("--clear-at must be under --alarm-at");
            return watch_mode(alarm_at, clear_at);
        }
        if (cmd == "play") {
            // play NAME OPTION | play FILE | play NAME-OPTION | play OPTION (if only
            // one sound has it). OPTION may be builtin or the built-in's name (blip).
            if (args.size() == 3) {
                if (is_builtin_option(args[1], args[2])) {
                    const auto t = compiled_in(args[1]);
                    if (!t) throw std::invalid_argument("no sound " + args[1]);
                    play_text(*t);
                    return 0;
                }
                for (const auto& o : library(args[1]))
                    if (o.name == args[2]) {
                        play_text(read_file(o.file));
                        return 0;
                    }
                throw std::invalid_argument("no option " + args[2] + " for " + args[1] +
                                            " (opiz13-chime list)");
            }
            if (args.size() != 2) throw std::invalid_argument("play NAME OPTION, or play FILE");
            if (std::ifstream f(args[1]); f) {
                std::stringstream text;
                text << f.rdbuf();
                play_text(text.str());
                return 0;
            }
            if (const auto dir = library_dir(); dir && fs::exists(*dir / (args[1] + ".tune"))) {
                play_text(read_file(*dir / (args[1] + ".tune")));
                return 0;
            }
            std::vector<std::string> found;   // the tunes
            std::string where;
            for (const auto& b : BUILTINS) {
                if (args[1] == b.option) {
                    found.push_back(b.tune);
                    where += std::string(where.empty() ? "" : ", ") + b.name;
                }
                for (const auto& o : library(b.name))
                    if (o.name == args[1]) {
                        found.push_back(read_file(o.file));
                        where += std::string(where.empty() ? "" : ", ") + b.name;
                    }
            }
            if (found.size() == 1) {
                play_text(found[0]);
                return 0;
            }
            if (found.size() > 1)
                throw std::invalid_argument(args[1] + " is an option of " + where +
                                            ": play NAME " + args[1]);
            throw std::runtime_error("no file, sound or option " + args[1] + " (opiz13-chime list)");
        }
        if (cmd == "buzzers") {
            if (args.size() == 1) {
                const int solo = solo_buzzer();
                std::printf("buzzers %s\n", solo < 0 ? "both" : solo == 0 ? "1" : "2");
                return 0;
            }
            if (args.size() != 2 || (args[1] != "1" && args[1] != "2" && args[1] != "both"))
                throw std::invalid_argument("buzzers [1|2|both]");
            fs::create_directories(fs::path(CONF).parent_path());
            std::ofstream out(CONF);
            out << "# opiz13-chime: which buzzers play. With one, tunes play their first voice there.\n"
                << "buzzers " << args[1] << "\n";
            if (!out) throw std::runtime_error(std::string("can't write ") + CONF + " (sudo?)");
            std::printf("buzzers %s\n", args[1].c_str());
            return 0;
        }
        if (cmd == "list") {
            for (const auto& b : BUILTINS) {
                const auto now = active(b.name);
                const std::string own = b.option;   // the built-in, by its name
                std::printf("%-9s %s", b.name, now == "builtin" ? ("[" + own + "]").c_str() : own.c_str());
                for (const auto& o : library(b.name))
                    std::printf("  %s", now == o.name ? ("[" + o.name + "]").c_str() : o.name.c_str());
                if (now == "custom") std::printf("  [custom]");
                std::printf("\n");
            }
            std::printf("[ ] = playing now. Hear them: opiz13-chime demo [NAME]; pick: opiz13-chime use NAME OPTION\n");
            return 0;
        }
        if (cmd == "demo") {
            // Every option of one sound (or of all), each named before it plays.
            std::vector<std::string> names;
            if (args.size() > 1) names.assign(args.begin() + 1, args.end());
            else
                for (const auto& b : BUILTINS) names.push_back(b.name);
            for (const auto& name : names) {
                const auto builtin_tune = compiled_in(name);
                if (!builtin_tune) throw std::invalid_argument("no sound " + name);
                const Builtin* b = find_builtin(name);
                std::vector<std::pair<Option, std::string>> all{{{b->option, b->desc, {}}, *builtin_tune}};
                for (const auto& o : library(name)) all.push_back({o, read_file(o.file)});
                for (const auto& [o, text] : all) {
                    if (g_stop) return 0;
                    std::printf("%-9s %-12s %s\n", name.c_str(), o.name.c_str(), o.desc.c_str());
                    std::fflush(stdout);
                    play_text(text);
                    timespec start{};
                    ::clock_gettime(CLOCK_MONOTONIC, &start);
                    if (!sleep_until(start, 1'200'000'000)) return 0;   // a pause between options
                }
            }
            return 0;
        }
        if (cmd == "use") {
            if (args.size() != 3) throw std::invalid_argument("use NAME OPTION (or builtin)");
            const std::string& name = args[1];
            if (!compiled_in(name)) throw std::invalid_argument("no sound " + name);
            const auto f = override_file(name);
            if (is_builtin_option(name, args[2])) {
                fs::remove(f);
                std::printf("%s: %s (built-in)\n", name.c_str(), find_builtin(name)->option);
                return 0;
            }
            for (const auto& o : library(name)) {
                if (o.name != args[2]) continue;
                const auto text = read_file(o.file);
                parse_tune(text);   // only a tune that plays
                fs::create_directories(f.parent_path());
                std::ofstream out(f);
                out << text;
                if (!out) throw std::runtime_error("can't write " + f.string() + " (sudo?)");
                std::printf("%s: %s\n", name.c_str(), o.name.c_str());
                return 0;
            }
            throw std::invalid_argument("no option " + args[2] + " for " + name + " (opiz13-chime list)");
        }
        if (cmd == "show") {
            if (args.size() != 2) throw std::invalid_argument("show needs a NAME");
            const auto t = compiled_in(args[1]);
            if (!t) throw std::invalid_argument("no built-in sound " + args[1]);
            std::cout << "# built-in " << args[1] << "; save as " << SOUND_DIR << "/" << args[1]
                      << ".tune to change it\n"
                      << *t;
            return 0;
        }
        if (cmd == "sweep") {
            const int which = args.size() > 1 ? std::stoi(args[1]) : 1;
            if (which != 1 && which != 2) throw std::invalid_argument("buzzer is 1 or 2");
            int from = 500, to = 5000, step = 100;
            if (args.size() > 2) {
                if (args.size() != 5) throw std::invalid_argument("sweep [1|2] [FROM TO STEP]");
                from = std::stoi(args[2]);
                to = std::stoi(args[3]);
                step = std::stoi(args[4]);
            }
            if (from < 20 || to > 10000 || from > to || step <= 0)
                throw std::invalid_argument("sweep runs 20-10000 Hz upwards, STEP > 0");
            return sweep(which, from, to, step);
        }
        if (cmd == "print") {
            if (args.size() != 2) throw std::invalid_argument("print needs a NAME or FILE");
            std::string text;
            const auto dir = library_dir();
            if (const auto b = builtin(args[1])) {
                text = *b;
            } else if (std::ifstream f(args[1]); f) {
                std::stringstream s;
                s << f.rdbuf();
                text = s.str();
            } else if (dir && fs::exists(*dir / (args[1] + ".tune"))) {
                text = read_file(*dir / (args[1] + ".tune"));
            } else {
                throw std::runtime_error("no sound, file or library sound " + args[1]);
            }
            for (const auto& e : schedule(parse_tune(text)))
                std::printf("%7.1f ms  buzzer %d  %s\n", e.at_ns / 1e6, e.voice + 1,
                            e.hz ? (std::to_string(e.hz) + " Hz").c_str() : "off");
            return 0;
        }
        if (cmd == "tone") {
            if (args.size() < 2) throw std::invalid_argument("tone needs HZ");
            const int hz = std::stoi(args[1]);
            const int ms = args.size() > 2 ? std::stoi(args[2]) : 500;
            const int which = args.size() > 3 ? std::stoi(args[3]) : 1;
            if (which != 1 && which != 2) throw std::invalid_argument("buzzer is 1 or 2");
            PlayLock lock;
            Buzzers bz;
            if (!bz.has(which - 1)) throw std::runtime_error("no buzzer " + std::to_string(which));
            bz.set(which - 1, hz);
            timespec start{};
            ::clock_gettime(CLOCK_MONOTONIC, &start);
            sleep_until(start, static_cast<int64_t>(ms) * 1000000);
            return 0;   // Buzzers' destructor stops the tone
        }
        if (const auto tune = builtin(cmd)) {
            play_text(*tune);
            return 0;
        }
        throw std::invalid_argument("unknown command " + cmd);
    } catch (const std::exception& e) {
        std::cerr << "opiz13-chime: " << e.what() << "\n";
        return 1;
    }
}
