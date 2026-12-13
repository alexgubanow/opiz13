// SPDX-License-Identifier: MIT
//
// opiz13-ccflash: programs the E18's CC2530 through its debug interface,
// bit-banged from the Orange Pi with the GPIO character device v2 uAPI.
// No libraries, no Arduino, no CC Debugger.
//
// Temporary wires (only while flashing):
//   E18 pin 3  (P2.2, DC, debug clock)  -> header 15 (PC8,  OLED DC)
//   E18 pin 4  (P2.1, DD, debug data)   -> header 21 (PH8,  button line, 10k pull-down)
//   E18 pin 24 (RESET_N)                -> header 18 (PC14, OLED reset)
// The E18 is powered as usual: 3V3 rail on, then 595 Q1 (E18_PWRON).
//
// Protocol: TI SWRA410 (AN118, "Flash Programming of CC253x/4x devices") and
// the CC253x user's guide (SWRU191), debug interface chapter.
//   - debug mode: RESET_N low, two falling edges on DC, RESET_N high
//   - host drives DD while DC is high, chip samples on DC falling; MSB first
//   - after a command, DD turns around; the chip holds DD high while busy:
//     clock 8 bits and look again until DD is low, then read the reply
// Flash is written through DMA: debug burst -> SRAM (ch0), SRAM -> FWDATA (ch1).
//
// Run as root. Works with either overlay set:
//   - board overlay (opiz13.dts, our drivers): the E18 is powered through the
//     595 driver's E18_PWRON line and the OLED driver is unbound while the
//     wires are on. The wires go to face-board points on the same nets (OLED
//     pin 6, CN7 MISO, R19 pad 1 to OLED pin 5: BODGES.md step 8); the tool
//     pauses after power-up and before power-down for wires on plugs.
//   - bench overlay (opiz13-bench-spi1.dts): the tool drives the 595 itself.
// Ends with the E18 off and the three debug lines released, so nothing holds
// the module in reset afterwards.

#include <linux/gpio.h>
#include <linux/spi/spidev.h>

#include <fcntl.h>
#include <termios.h>
#include <signal.h>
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
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "boardmode.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

// --- pins (H616 line offset = bank * 32 + pin; PC = 2, PH = 7) --------------
constexpr unsigned LED_GATE = 70;   // PC6,  header 11, 595 MR#
constexpr unsigned PIN_DC = 72;     // PC8,  header 15 -> E18 pin 3  (P2.2)
constexpr unsigned RAIL_3V3 = 73;   // PC9,  header 7
constexpr unsigned PIN_RST = 78;    // PC14, header 18 -> E18 pin 24 (RESET_N)
constexpr unsigned LATCH_595 = 79;  // PC15, header 16
constexpr unsigned PIN_DD = 232;    // PH8,  header 21 -> E18 pin 4  (P2.1)

constexpr int Q_E18_PWR = 1;
constexpr const char* STATE_595 = "/tmp/opiz13-595.state";   // shared with opiz13-bench

// --- CC2530 -----------------------------------------------------------------
constexpr uint32_t FLASH_SIZE = 256 * 1024;   // CC2530F256 (E18-MS1)
constexpr uint32_t CHUNK = 1024;              // one burst + one flash write
constexpr uint32_t BANK = 32 * 1024;          // mapped at XDATA 0x8000
constexpr uint32_t LOCK_BITS = FLASH_SIZE - 16;   // last 16 bytes: lock bits

// debug commands
constexpr uint8_t CMD_CHIP_ERASE = 0x10;
constexpr uint8_t CMD_WR_CONFIG = 0x18;
constexpr uint8_t CMD_READ_STATUS = 0x30;
constexpr uint8_t CMD_HALT = 0x40;
constexpr uint8_t CMD_RESUME = 0x48;
constexpr uint8_t CMD_GET_PC = 0x28;
constexpr uint8_t CMD_DEBUG_INSTR = 0x50;     // | number of opcode bytes (1..3)
constexpr uint8_t CMD_GET_CHIP_ID = 0x68;
constexpr uint8_t CMD_BURST_WRITE = 0x80;     // | length bits 10:8

// READ_STATUS bits
constexpr uint8_t ST_CHIP_ERASE_BUSY = 0x80;
constexpr uint8_t ST_CPU_HALTED = 0x20;
constexpr uint8_t ST_DEBUG_LOCKED = 0x04;

// SFRs
constexpr uint8_t DMAIRQ = 0xD1, DMA1CFGL = 0xD2, DMA1CFGH = 0xD3, DMA0CFGL = 0xD4,
                  DMA0CFGH = 0xD5, DMAARM = 0xD6, MEMCTR = 0xC7;
// XDATA registers
constexpr uint16_t FCTL = 0x6270, FADDRL = 0x6271;
constexpr uint8_t FCTL_BUSY = 0x80, FCTL_ABORT = 0x20, FCTL_WRITE = 0x02;
// SRAM layout used for flashing
constexpr uint16_t BUF = 0x0000, DESC0 = 0x1000, DESC1 = 0x1008;
constexpr uint16_t INFO_IEEE = 0x780C;   // info page: primary IEEE address, LSB first

// --- Ctrl-C ------------------------------------------------------------------

volatile sig_atomic_t g_stop = 0;
extern "C" void on_signal(int) { g_stop = 1; }

void check_stop() {
    if (g_stop) throw std::runtime_error("interrupted");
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
    if (denied) throw std::runtime_error("no permission to open /dev/gpiochip*: run with sudo");
    throw std::runtime_error("H616 main pinctrl (300b000.pinctrl) not found");
}

// A request for some lines. Each line can be switched between output and input.
class Lines {
public:
    explicit Lines(const std::map<unsigned, bool>& outputs) {
        gpio_v2_line_request req{};
        for (auto [o, v] : outputs) {
            req.offsets[offs_.size()] = o;
            offs_.push_back(o);
            out_.push_back(true);
            val_.push_back(v);
        }
        req.num_lines = static_cast<uint32_t>(offs_.size());
        std::strncpy(req.consumer, "opiz13-ccflash", sizeof req.consumer - 1);
        req.config = config();
        int chip = ::open(main_chip().c_str(), O_RDWR | O_CLOEXEC);
        if (chip < 0) die("open gpiochip");
        int r = ::ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &req);
        ::close(chip);
        if (r < 0)
            die("request lines (busy? opiz13-bench, or the dashboard's button on header 21:\n"
                "  stop getty@tty1 or opiz13d first)");
        fd_ = req.fd;
    }
    Lines(const Lines&) = delete;
    ~Lines() { if (fd_ >= 0) ::close(fd_); }

    void set(unsigned offset, bool value) {
        const size_t i = index(offset);
        gpio_v2_line_values v{};
        v.mask = 1ULL << i;
        v.bits = value ? v.mask : 0;
        if (::ioctl(fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0) die("set line");
        val_[i] = value;
    }

    bool get(unsigned offset) {
        gpio_v2_line_values v{};
        v.mask = 1ULL << index(offset);
        if (::ioctl(fd_, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0) die("get line");
        return v.bits & v.mask;
    }

    // Switches one line's direction; an output starts at `value`.
    void direction(unsigned offset, bool output, bool value = false) {
        const size_t i = index(offset);
        if (out_[i] == output) return;   // already that way; set() changes the level
        out_[i] = output;
        val_[i] = value;
        auto cfg = config();
        if (::ioctl(fd_, GPIO_V2_LINE_SET_CONFIG_IOCTL, &cfg) < 0) die("set line direction");
    }

private:
    gpio_v2_line_config config() const {
        gpio_v2_line_config c{};
        uint64_t outs = 0, vals = 0;
        for (size_t i = 0; i < offs_.size(); ++i) {
            if (out_[i]) outs |= 1ULL << i;
            if (val_[i]) vals |= 1ULL << i;
        }
        c.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED;   // default
        uint32_t n = 0;
        if (outs) {
            c.attrs[n].attr.id = GPIO_V2_LINE_ATTR_ID_FLAGS;
            c.attrs[n].attr.flags = GPIO_V2_LINE_FLAG_OUTPUT;
            c.attrs[n].mask = outs;
            ++n;
            c.attrs[n].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
            c.attrs[n].attr.values = vals & outs;
            c.attrs[n].mask = outs;
            ++n;
        }
        c.num_attrs = n;
        return c;
    }

    size_t index(unsigned offset) const {
        auto it = std::find(offs_.begin(), offs_.end(), offset);
        if (it == offs_.end()) throw std::logic_error("line not in this request");
        return static_cast<size_t>(it - offs_.begin());
    }

    int fd_ = -1;
    std::vector<unsigned> offs_;
    std::vector<bool> out_, val_;
};

// --- 595 (E18 power switch) ---------------------------------------------------

std::string panel_spidev() {
    for (int bus = 0; bus < 8; ++bus) {
        const auto p = "/dev/spidev" + std::to_string(bus) + ".0";
        if (fs::exists(p) && fs::exists("/dev/spidev" + std::to_string(bus) + ".1")) return p;
    }
    throw std::runtime_error("no /dev/spidevN.0 + N.1 pair; is opiz13-bench-spi1.dts loaded?");
}

uint8_t load_595() {
    std::ifstream f(STATE_595);
    unsigned v = 0;
    if (f >> std::hex >> v) return static_cast<uint8_t>(v);
    return 0;
}

// Same sequence as opiz13-bench: MR# high, shift, latch, MR# low.
void write_595(Lines& g, uint8_t value) {
    const auto path = panel_spidev();
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) die("open " + path);
    uint32_t mode = SPI_MODE_0, hz = 3'200'000;
    uint32_t no_cs = mode | SPI_NO_CS;
    if (::ioctl(fd, SPI_IOC_WR_MODE32, &no_cs) < 0 && ::ioctl(fd, SPI_IOC_WR_MODE32, &mode) < 0) {
        ::close(fd);
        die("set SPI mode");
    }
    ::ioctl(fd, SPI_IOC_WR_MAX_SPEED_HZ, &hz);
    spi_ioc_transfer t{};
    t.tx_buf = reinterpret_cast<uintptr_t>(&value);
    t.len = 1;
    t.speed_hz = hz;
    t.bits_per_word = 8;
    g.set(LED_GATE, true);
    int r = ::ioctl(fd, SPI_IOC_MESSAGE(1), &t);
    ::close(fd);
    if (r < 0) die("SPI transfer");
    g.set(LATCH_595, true);
    g.set(LATCH_595, false);
    g.set(LED_GATE, false);
    std::ofstream(STATE_595) << std::hex << unsigned(value) << '\n';
}

// --- debug interface ------------------------------------------------------------

class CcDebug {
public:
    explicit CcDebug(Lines& io) : io_(io) {}

    // RESET_N low, two falling edges on DC, RESET_N high. CPU comes up halted.
    void enter() {
        io_.direction(PIN_DD, false);
        io_.set(PIN_DC, false);
        io_.set(PIN_RST, false);
        std::this_thread::sleep_for(2ms);
        for (int i = 0; i < 2; ++i) {
            io_.set(PIN_DC, true);
            io_.set(PIN_DC, false);
        }
        std::this_thread::sleep_for(1ms);
        io_.set(PIN_RST, true);
        std::this_thread::sleep_for(2ms);
    }

    // Normal reset: firmware runs afterwards.
    void reset_run() {
        io_.direction(PIN_DD, false);
        io_.set(PIN_DC, false);
        io_.set(PIN_RST, false);
        std::this_thread::sleep_for(2ms);
        io_.set(PIN_RST, true);
    }

    std::pair<uint8_t, uint8_t> chip_id() {
        auto r = command({CMD_GET_CHIP_ID}, 2);
        return {r[0], r[1]};
    }
    uint8_t status() { return command({CMD_READ_STATUS}, 1)[0]; }
    uint8_t halt() { return command({CMD_HALT}, 1)[0]; }
    uint8_t resume() { return command({CMD_RESUME}, 1)[0]; }
    uint16_t pc() {
        auto r = command({CMD_GET_PC}, 2);
        return static_cast<uint16_t>(r[0] << 8 | r[1]);
    }
    uint8_t wr_config(uint8_t c) { return command({CMD_WR_CONFIG, c}, 1)[0]; }
    uint8_t chip_erase() { return command({CMD_CHIP_ERASE}, 1)[0]; }

    // Runs one 8051 instruction (1-3 bytes) on the halted CPU; returns ACC.
    uint8_t instr(std::initializer_list<uint8_t> op) {
        std::vector<uint8_t> c{static_cast<uint8_t>(CMD_DEBUG_INSTR | op.size())};
        c.insert(c.end(), op);
        return command(c, 1)[0];
    }

    // 8051 helpers
    void sfr_write(uint8_t sfr, uint8_t v) { instr({0x75, sfr, v}); }   // MOV direct,#data
    uint8_t sfr_read(uint8_t sfr) { return instr({0xE5, sfr}); }        // MOV A,direct
    void dptr(uint16_t a) { instr({0x90, uint8_t(a >> 8), uint8_t(a)}); }   // MOV DPTR,#data16
    void xwrite(uint16_t addr, const std::vector<uint8_t>& data) {
        dptr(addr);
        for (uint8_t b : data) {
            instr({0x74, b});   // MOV A,#data
            instr({0xF0});      // MOVX @DPTR,A
            instr({0xA3});      // INC DPTR
        }
    }
    uint8_t xread1(uint16_t addr) {
        dptr(addr);
        return instr({0xE0});   // MOVX A,@DPTR
    }
    void xread(uint16_t addr, uint8_t* out, size_t n) {
        dptr(addr);
        for (size_t i = 0; i < n; ++i) {
            out[i] = instr({0xE0});
            instr({0xA3});
        }
    }

    // Streams up to 2047 bytes into DBGDATA (picked up by DMA channel 0).
    uint8_t burst_write(const uint8_t* data, size_t n) {
        if (n == 0 || n > 2047) throw std::logic_error("burst length");
        write_byte(static_cast<uint8_t>(CMD_BURST_WRITE | ((n >> 8) & 0x07)));
        write_byte(static_cast<uint8_t>(n & 0xFF));
        for (size_t i = 0; i < n; ++i) write_byte(data[i]);
        wait_ready();
        return read_byte();
    }

private:
    std::vector<uint8_t> command(const std::vector<uint8_t>& out, int nin) {
        for (uint8_t b : out) write_byte(b);
        wait_ready();
        std::vector<uint8_t> in;
        for (int i = 0; i < nin; ++i) in.push_back(read_byte());
        return in;
    }

    void write_byte(uint8_t b) {
        for (int i = 7; i >= 0; --i) {
            const bool bit = (b >> i) & 1;
            io_.direction(PIN_DD, true, bit);   // no-op unless DD was an input
            io_.set(PIN_DD, bit);
            io_.set(PIN_DC, true);
            io_.set(PIN_DC, false);
        }
    }

    uint8_t read_byte() {
        io_.direction(PIN_DD, false);
        uint8_t v = 0;
        for (int i = 0; i < 8; ++i) {
            io_.set(PIN_DC, true);
            v = static_cast<uint8_t>((v << 1) | (io_.get(PIN_DD) ? 1 : 0));
            io_.set(PIN_DC, false);
        }
        return v;
    }

    // The chip holds DD high until it has the answer ready.
    void wait_ready() {
        io_.direction(PIN_DD, false);
        for (int tries = 0; tries < 250; ++tries) {
            if (!io_.get(PIN_DD)) return;
            for (int i = 0; i < 8; ++i) {
                io_.set(PIN_DC, true);
                io_.set(PIN_DC, false);
            }
        }
        throw std::runtime_error("CC2530 never answered (DD stuck high): check the DD wire");
    }

    Lines& io_;
};

// --- images -------------------------------------------------------------------

struct Image {
    std::vector<uint8_t> data = std::vector<uint8_t>(FLASH_SIZE, 0xFF);
    uint32_t top = 0;   // highest address + 1 that the file filled
};

uint8_t hexbyte(const std::string& s, size_t pos) {
    if (pos + 2 > s.size()) throw std::runtime_error("short HEX line");
    return static_cast<uint8_t>(std::stoul(s.substr(pos, 2), nullptr, 16));
}

// Intel HEX (record types 00, 01, 02, 04; 03 and 05 are start addresses, ignored).
Image load_hex(const std::string& path) {
    std::ifstream f(path);
    if (!f) throw std::runtime_error("can't open " + path);
    Image img;
    uint32_t base = 0;
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        ++n;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) continue;
        if (line[0] != ':') throw std::runtime_error(path + ":" + std::to_string(n) + ": not Intel HEX");
        const uint8_t len = hexbyte(line, 1);
        const uint16_t addr = static_cast<uint16_t>(hexbyte(line, 3) << 8 | hexbyte(line, 5));
        const uint8_t type = hexbyte(line, 7);
        uint8_t sum = static_cast<uint8_t>(len + (addr >> 8) + (addr & 0xFF) + type);
        std::vector<uint8_t> d;
        for (int i = 0; i < len; ++i) d.push_back(hexbyte(line, 9 + 2 * i));
        for (uint8_t b : d) sum = static_cast<uint8_t>(sum + b);
        sum = static_cast<uint8_t>(sum + hexbyte(line, 9 + 2 * len));
        if (sum != 0) throw std::runtime_error(path + ":" + std::to_string(n) + ": bad checksum");
        if (type == 0x00) {
            for (int i = 0; i < len; ++i) {
                const uint32_t a = base + addr + i;
                if (a >= FLASH_SIZE) throw std::runtime_error(path + ": data beyond 256 KB");
                img.data[a] = d[i];
                img.top = std::max(img.top, a + 1);
            }
        } else if (type == 0x01) {
            break;
        } else if (type == 0x02) {
            base = static_cast<uint32_t>((d.at(0) << 8 | d.at(1)) << 4);
        } else if (type == 0x04) {
            base = static_cast<uint32_t>((d.at(0) << 8 | d.at(1)) << 16);
        }
    }
    return img;
}

Image load_image(const std::string& path) {
    const auto ext = fs::path(path).extension().string();
    if (ext == ".hex" || ext == ".ihx") return load_hex(path);
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("can't open " + path);
    Image img;
    f.read(reinterpret_cast<char*>(img.data.data()), FLASH_SIZE);
    img.top = static_cast<uint32_t>(f.gcount());
    if (f.peek() != EOF) throw std::runtime_error(path + ": larger than 256 KB");
    return img;
}

std::string hex5(uint32_t a) {
    char s[16];
    std::snprintf(s, sizeof s, "0x%05X", a);
    return s;
}

bool blank(const uint8_t* p, size_t n) {
    return std::all_of(p, p + n, [](uint8_t b) { return b == 0xFF; });
}

// --- flash operations -------------------------------------------------------------

void select_bank(CcDebug& cc, uint32_t bank) {
    const uint8_t m = cc.sfr_read(MEMCTR);
    cc.sfr_write(MEMCTR, static_cast<uint8_t>((m & 0xF8) | (bank & 0x07)));
}

void progress(const char* what, uint32_t done, uint32_t total) {
    std::printf("\r  %s %3u%% (%u / %u KB)", what, done * 100 / total, done / 1024, total / 1024);
    std::fflush(stdout);
}

// Reads [start, start+len) of flash, one MOVX per byte through the XDATA window.
void read_flash(CcDebug& cc, uint32_t start, uint32_t len, uint8_t* out, const char* what) {
    uint32_t done = 0;
    while (done < len) {
        check_stop();
        const uint32_t a = start + done;
        const uint32_t bank = a / BANK, off = a % BANK;
        const uint32_t n = std::min({len - done, BANK - off, 1024u});
        select_bank(cc, bank);
        cc.xread(static_cast<uint16_t>(0x8000 + off), out + done, n);
        done += n;
        progress(what, done, len);
    }
    std::printf("\n");
}

void setup_dma(CcDebug& cc) {
    cc.wr_config(0x22);   // SWRA410: clears PAUSE_DMA so DMA runs while halted
    const uint8_t lh = CHUNK >> 8, ll = CHUNK & 0xFF;
    // ch0: DBGDATA (0x6260) -> SRAM BUF, trigger DBG_BW (0x1F), dest increments
    cc.xwrite(DESC0, {0x62, 0x60, BUF >> 8, BUF & 0xFF, lh, ll, 0x1F, 0x19});
    // ch1: SRAM BUF -> FWDATA (0x6273), trigger FLASH (0x12), source increments, high priority
    cc.xwrite(DESC1, {BUF >> 8, BUF & 0xFF, 0x62, 0x73, lh, ll, 0x12, 0x42});
    cc.sfr_write(DMA0CFGH, DESC0 >> 8);
    cc.sfr_write(DMA0CFGL, DESC0 & 0xFF);
    cc.sfr_write(DMA1CFGH, DESC1 >> 8);
    cc.sfr_write(DMA1CFGL, DESC1 & 0xFF);
}

// Programs one CHUNK at `addr` (CHUNK aligned). The page must be erased.
void write_chunk(CcDebug& cc, uint32_t addr, const uint8_t* data) {
    // 1. debug interface -> SRAM
    cc.sfr_write(DMAIRQ, 0x00);
    cc.sfr_write(DMAARM, 0x01);
    cc.burst_write(data, CHUNK);
    bool got = false;
    for (int i = 0; i < 100 && !got; ++i) got = cc.sfr_read(DMAIRQ) & 0x01;
    if (!got) throw std::runtime_error("DMA ch0 (debug -> SRAM) never finished");

    // 2. SRAM -> flash. FADDR counts 32-bit words.
    const uint32_t word = addr >> 2;
    cc.xwrite(FADDRL, {static_cast<uint8_t>(word & 0xFF), static_cast<uint8_t>(word >> 8)});
    cc.sfr_write(DMAIRQ, 0x00);
    cc.sfr_write(DMAARM, 0x02);
    cc.xwrite(FCTL, {FCTL_WRITE});
    uint8_t f = FCTL_BUSY;
    for (int i = 0; i < 2000 && (f & FCTL_BUSY); ++i) f = cc.xread1(FCTL);
    if (f & FCTL_BUSY) throw std::runtime_error("flash write stuck busy at " + hex5(addr));
    if (f & FCTL_ABORT)
        throw std::runtime_error("flash write aborted (page not erased?) at " + hex5(addr));
}

// --- board power -------------------------------------------------------------------

// Power before bus: everything low, rail on, E18 on with RESET_N held low.
//
// Board mode (board overlay loaded, boardmode.hpp): the E18 goes on first, which
// takes the 3V3 rail with it; then the OLED driver lets go of the DC and reset
// lines; then the three lines go low. Wires on plugs go on only then: the OLED
// drives those lines from boot and would feed the unpowered E18 through them.
// Clean-up runs the same order backwards.
class Board {
public:
    Board() {
        if (const auto line = boardmode::find_line("E18_PWRON")) {
            board_ = true;
            e18_.emplace(*line, true, "opiz13-ccflash");
            std::this_thread::sleep_for(100ms);
            oled_.emplace("opiz13-oled");
            io_.emplace(std::map<unsigned, bool>{{PIN_DC, false}, {PIN_RST, false}, {PIN_DD, false}});
            io_->direction(PIN_DD, false);
            std::this_thread::sleep_for(50ms);
            if (!boardmode::wait_enter(
                    "Board overlay: E18 on, OLED unbound, DC, DD and RESET lines low.\n"
                    "Connect the wires now if they aren't on yet (DC: OLED pin 6, DD: CN7 MISO,\n"
                    "RESET: R19 pad 1 to OLED pin 5; BODGES.md step 8), then press Enter: "))
                std::cerr << "(no terminal: going on as if the wires are on)\n";
            return;
        }
        io_.emplace(std::map<unsigned, bool>{{RAIL_3V3, false}, {LED_GATE, false}, {LATCH_595, false},
                                             {PIN_DC, false}, {PIN_RST, false}, {PIN_DD, false}});
        io_->direction(PIN_DD, false);
        io_->set(RAIL_3V3, true);
        std::this_thread::sleep_for(50ms);
        write_595(*io_, static_cast<uint8_t>(load_595() | (1u << Q_E18_PWR)));
        std::this_thread::sleep_for(50ms);
    }
    ~Board() {
        try {
            io_->set(PIN_RST, false);
            io_->set(PIN_DC, false);
            io_->direction(PIN_DD, false);
            if (board_) {
                boardmode::wait_enter("Unplug the wires now if they are on plugs, then press Enter: ");
                io_.reset();         // lines released
                e18_->set(false);    // E18 off; the 595 driver lets the rail go later
                e18_.reset();
                oled_.reset();       // OLED bound again: it takes its lines and the rail
                std::cerr << "clean-up: lines released, E18 off, OLED bound again.\n";
                return;
            }
            write_595(*io_, 0);
            io_->set(RAIL_3V3, false);
            // Debug lines back to inputs: nothing may hold the E18 (or OLED) afterwards.
            io_->direction(PIN_DC, false);
            io_->direction(PIN_RST, false);
            std::cerr << "clean-up: E18 and 3V3 rail off, debug lines released.\n";
        } catch (const std::exception& e) {
            std::cerr << "clean-up failed: " << e.what() << "\n";
        }
    }
    Lines& io() { return *io_; }

private:
    bool board_ = false;
    std::optional<boardmode::OutputLine> e18_;   // destroyed last
    std::optional<boardmode::Unbound> oled_;
    std::optional<Lines> io_;                    // destroyed first
};

// --- commands ------------------------------------------------------------------------

void print_status(uint8_t s) {
    std::printf("  status 0x%02X:%s%s%s\n", s, (s & ST_CPU_HALTED) ? " cpu-halted" : "",
                (s & ST_DEBUG_LOCKED) ? " DEBUG-LOCKED" : "",
                (s & ST_CHIP_ERASE_BUSY) ? " erase-busy" : "");
}

// Enters debug mode and checks we're talking to a CC2530. Returns the status.
uint8_t connect(CcDebug& cc) {
    cc.enter();
    auto [id, rev] = cc.chip_id();
    std::printf("Chip ID 0x%02X rev 0x%02X", id, rev);
    if (id == 0xA5) {
        std::printf(" = CC2530\n");
    } else {
        std::printf("\n");
        if (id == 0x00 || id == 0xFF)
            throw std::runtime_error("no chip answering: check the DC (header 15), DD (header 21) "
                                     "and RESET (header 18) wires, and that the E18 is powered");
        throw std::runtime_error("not a CC2530 (expected chip ID 0xA5)");
    }
    const uint8_t s = cc.status();
    print_status(s);
    return s;
}

void cmd_id(CcDebug& cc) {
    const uint8_t s = connect(cc);
    if (s & ST_DEBUG_LOCKED) {
        std::cout << "Debug lock set: flash can't be read. `erase` still works (and clears it).\n";
        return;
    }
    cc.halt();
    std::array<uint8_t, 8> ieee{};
    cc.xread(INFO_IEEE, ieee.data(), ieee.size());
    std::printf("  primary IEEE address (info page): ");
    for (int i = 7; i >= 0; --i) std::printf("%02X%s", ieee[i], i ? ":" : "\n");
    std::array<uint8_t, 16> lock{};
    select_bank(cc, LOCK_BITS / BANK);
    cc.xread(static_cast<uint16_t>(0x8000 + LOCK_BITS % BANK), lock.data(), lock.size());
    std::printf("  lock bits: %s\n", blank(lock.data(), lock.size()) ? "none set" : "SOME SET");
}

void cmd_read(CcDebug& cc, const std::string& out_path) {
    if (connect(cc) & ST_DEBUG_LOCKED)
        throw std::runtime_error("debug lock set: Ebyte locked the flash, there is nothing to back up");
    cc.halt();
    std::vector<uint8_t> img(FLASH_SIZE);
    read_flash(cc, 0, FLASH_SIZE, img.data(), "reading");
    std::ofstream f(out_path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(img.data()), static_cast<std::streamsize>(img.size()));
    if (!f) throw std::runtime_error("can't write " + out_path);
    size_t used = FLASH_SIZE;
    while (used > 0 && img[used - 1] == 0xFF) --used;
    std::printf("Saved %s (256 KB; last non-blank byte at 0x%05zX).\n", out_path.c_str(),
                used ? used - 1 : 0);
}

void erase(CcDebug& cc) {
    // CHIP_ERASE must be the first command after entering debug mode
    // (only READ_STATUS may come before it), so re-enter.
    cc.enter();
    cc.chip_erase();
    for (int i = 0; i < 200; ++i) {
        check_stop();
        std::this_thread::sleep_for(10ms);
        if (!(cc.status() & ST_CHIP_ERASE_BUSY)) {
            std::cout << "Chip erased (flash and lock bits).\n";
            return;
        }
    }
    throw std::runtime_error("chip erase didn't finish within 2 s");
}

void cmd_erase(CcDebug& cc) {
    connect(cc);
    erase(cc);
}

std::vector<uint32_t> used_chunks(const Image& img) {
    std::vector<uint32_t> v;
    for (uint32_t a = 0; a < FLASH_SIZE; a += CHUNK)
        if (!blank(&img.data[a], CHUNK)) v.push_back(a);
    return v;
}

bool verify(CcDebug& cc, const Image& img, const std::vector<uint32_t>& chunks) {
    std::vector<uint8_t> buf(CHUNK);
    size_t bad = 0, done = 0;
    for (uint32_t a : chunks) {
        check_stop();
        select_bank(cc, a / BANK);
        cc.xread(static_cast<uint16_t>(0x8000 + a % BANK), buf.data(), CHUNK);
        for (uint32_t i = 0; i < CHUNK; ++i)
            if (buf[i] != img.data[a + i] && bad++ < 5)
                std::printf("\n  mismatch at 0x%05X: flash 0x%02X, image 0x%02X", a + i, buf[i],
                            img.data[a + i]);
        progress("verifying", static_cast<uint32_t>(++done * CHUNK),
                 static_cast<uint32_t>(chunks.size() * CHUNK));
    }
    std::printf("\n");
    if (bad) std::printf("  %zu byte(s) differ.\n", bad);
    return bad == 0;
}

void cmd_write(CcDebug& cc, const std::string& path, bool force) {
    const Image img = load_image(path);
    const auto chunks = used_chunks(img);
    std::printf("%s: %zu KB to program (%zu x 1 KB), top 0x%05X\n", path.c_str(), chunks.size(),
                chunks.size(), img.top);
    if (chunks.empty()) throw std::runtime_error("image is empty");
    // Lock bits: 16 bytes at the end of flash. Bit 7 of the last byte is DBGLOCK
    // (0 = debug interface locked); the rest are page write-protect bits that only
    // stop the firmware itself from rewriting those pages. A chip erase clears all.
    if (!(img.data[FLASH_SIZE - 1] & 0x80) && !force)
        throw std::runtime_error("image sets DBGLOCK: the chip could not be read back or verified. "
                                 "--force to write anyway");
    if (!blank(&img.data[LOCK_BITS], 15) || img.data[FLASH_SIZE - 1] != 0xFF) {
        std::printf("  image sets page write-protect lock bits:");
        for (uint32_t i = 0; i < 16; ++i) std::printf(" %02X", img.data[LOCK_BITS + i]);
        std::printf(" (normal for Z-Stack; erase clears them)\n");
    }

    connect(cc);
    erase(cc);
    cc.enter();   // fresh debug session after the erase
    cc.halt();
    setup_dma(cc);
    size_t done = 0;
    for (uint32_t a : chunks) {
        check_stop();
        write_chunk(cc, a, &img.data[a]);
        progress("writing  ", static_cast<uint32_t>(++done * CHUNK),
                 static_cast<uint32_t>(chunks.size() * CHUNK));
    }
    std::printf("\n");
    if (!verify(cc, img, chunks)) throw std::runtime_error("verify FAILED");
    std::cout << "Written and verified.\n";
}

void cmd_verify(CcDebug& cc, const std::string& path) {
    const Image img = load_image(path);
    if (connect(cc) & ST_DEBUG_LOCKED) throw std::runtime_error("debug lock set: can't read back");
    cc.halt();
    std::cout << (verify(cc, img, used_chunks(img)) ? "Flash matches the image.\n"
                                                     : "Flash does NOT match.\n");
}

// Moves Z-Stack ZNP's UART from USART0 location 1 (P0.2 RX, P0.3 TX) to location 2
// (P1.4 RX, P1.5 TX), where the E18 brings its UART out. The image configures the
// UART in two places, each with the same two instructions:
//   53 F1 FE   ANL PERCFG,#0xFE   (U0CFG = 0: location 1)  ->  43 F1 01   ORL PERCFG,#0x01
//   43 F3 0C   ORL P0SEL,#0x0C    (P0.2, P0.3 peripheral)  ->  43 F4 30   ORL P1SEL,#0x30
// Same length, so nothing else moves. Checked against Koenkk CC2530_DEFAULT_20211115
// (Z-Stack Home 1.2): nothing else writes PERCFG or claims P1.4/P1.5. Flow control
// stays off (the image sets U0UCR = 0x02), so P1.2/P1.3 (CTS/RTS at location 2) aren't used.
//
// It also forces the UART transport. At boot ZNP reads P2.0 (CFG1) into its config:
// high = SPI, low = UART. P2.0 is E18 pin 5, unconnected, and the internal pull-up makes
// it read high, so the stock image boots in SPI mode and ignores the UART:
//   A2 A0 E4 33 90 03 91 F0   MOV C,P2.0; CLR A; RLC A; MOV DPTR,#0391h; MOVX @DPTR,A
//   -> C3 00 ...              CLR C; NOP  (config stored as 0 = UART)
void patch_uart(Image& img) {
    const std::array<uint8_t, 6> from = {0x53, 0xF1, 0xFE, 0x43, 0xF3, 0x0C};
    const std::array<uint8_t, 6> to = {0x43, 0xF1, 0x01, 0x43, 0xF4, 0x30};
    std::vector<uint32_t> hits;
    for (uint32_t a = 0; a + from.size() <= FLASH_SIZE; ++a)
        if (std::equal(from.begin(), from.end(), img.data.begin() + a)) hits.push_back(a);
    if (hits.size() != 2)
        throw std::runtime_error("expected the UART init sequence twice, found it " +
                                 std::to_string(hits.size()) + " times: not an image this patch knows");
    for (uint32_t a : hits) {
        std::copy(to.begin(), to.end(), img.data.begin() + a);
        std::printf("  patched UART init at %s\n", hex5(a).c_str());
    }
    const std::array<uint8_t, 8> cfg = {0xA2, 0xA0, 0xE4, 0x33, 0x90, 0x03, 0x91, 0xF0};
    std::vector<uint32_t> cfg_hits;
    for (uint32_t a = 0; a + cfg.size() <= FLASH_SIZE; ++a)
        if (std::equal(cfg.begin(), cfg.end(), img.data.begin() + a)) cfg_hits.push_back(a);
    if (cfg_hits.size() != 1)
        throw std::runtime_error("expected the P2.0 transport select once, found it " +
                                 std::to_string(cfg_hits.size()) + " times");
    img.data[cfg_hits[0]] = 0xC3;       // CLR C
    img.data[cfg_hits[0] + 1] = 0x00;   // NOP
    std::printf("  forced UART transport (P2.0 read) at %s\n", hex5(cfg_hits[0]).c_str());
}

// Lets the firmware run, stops it and dumps what it set up. Shows whether it runs
// at all, which transport it chose and how USART0 is configured.
void cmd_inspect(CcDebug& cc, int seconds) {
    if (connect(cc) & ST_DEBUG_LOCKED) throw std::runtime_error("debug lock set");
    std::vector<uint16_t> pcs;
    for (int round = 0; round < 3; ++round) {
        cc.resume();
        for (int i = 0; i < seconds * 10; ++i) {
            check_stop();
            std::this_thread::sleep_for(100ms);
        }
        cc.halt();
        pcs.push_back(cc.pc());
    }
    std::printf("Ran %d s three times. PC when stopped: %04X %04X %04X%s\n", seconds, pcs[0], pcs[1],
                pcs[2], (pcs[0] == pcs[1] && pcs[1] == pcs[2]) ? "  (same spot: stuck in a loop?)" : "");
    print_status(cc.status());
    struct R { const char* name; uint8_t sfr; const char* note; };
    const R regs[] = {
        {"CLKCONSTA", 0x9E, "0x80 = 32 MHz crystal running"},
        {"PERCFG", 0xF1, "bit0 = USART0 at location 2 (P1.4/P1.5)"},
        {"P0SEL", 0xF3, "bits 2,3 = UART on P0.2/P0.3 (location 1)"},
        {"P1SEL", 0xF4, "bits 4,5 = UART on P1.4/P1.5"},
        {"P2SEL", 0xF5, "bit6 = USART1 wins P1 over USART0"},
        {"P1DIR", 0xFE, ""},
        {"P2", 0xA0, "bit0 = P2.0 (CFG1) level"},
        {"U0CSR", 0x86, "0xC0 = UART mode + receiver on"},
        {"U0UCR", 0xC4, "0x02 = 8N1, no flow control"},
        {"U0GCR", 0xC5, "low 5 bits = BAUD_E (11 for 115200)"},
        {"U0BAUD", 0xC2, "216 (0xD8) for 115200"},
        {"U1CSR", 0xF8, "nonzero = USART1 in use"},
        {"DMAARM", 0xD6, ""},
    };
    for (const auto& r : regs) std::printf("  %-9s 0x%02X  %s\n", r.name, cc.sfr_read(r.sfr), r.note);
    std::printf("  znpCfg    0x%02X  (XDATA 0x0391; 0 = UART, 1 = SPI)\n", cc.xread1(0x0391));
}

// --- UART5 (the E18 link) ----------------------------------------------------------

std::string uart5_path() {
    for (const auto& e : fs::directory_iterator("/sys/class/tty")) {
        std::error_code ec;
        const auto dev = fs::canonical(e.path() / "device", ec).string();
        if (!ec && dev.find("5001400.serial") != std::string::npos)
            return "/dev/" + e.path().filename().string();
    }
    throw std::runtime_error("UART5 not found; is opiz13-bench-uart5.dts loaded?");
}

class Tty {
public:
    explicit Tty(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd_ < 0) die("open " + path);
        termios t{};
        if (::tcgetattr(fd_, &t) < 0) die("tcgetattr");
        ::cfmakeraw(&t);
        ::cfsetispeed(&t, B115200);
        ::cfsetospeed(&t, B115200);
        t.c_cflag |= CLOCAL | CREAD;
        t.c_cflag &= ~CRTSCTS;
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 1;
        if (::tcsetattr(fd_, TCSANOW, &t) < 0) die("tcsetattr");
        ::tcflush(fd_, TCIOFLUSH);
    }
    Tty(const Tty&) = delete;
    ~Tty() { if (fd_ >= 0) ::close(fd_); }
    void send(const std::vector<uint8_t>& b) {
        if (::write(fd_, b.data(), b.size()) != static_cast<ssize_t>(b.size())) die("tty write");
        ::tcdrain(fd_);
    }
    void send(uint8_t b) {
        if (::write(fd_, &b, 1) != 1) die("tty write");
        ::tcdrain(fd_);
    }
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

// Splits "wires and pins" from "firmware": lets the firmware set up its clock and
// USART0, halts it, then drives the UART by hand through the debug port.
//   TX: the CC2530 sends "OPIZ13" from U0DBUF; the Pi should read it on UART5.
//   RX: the Pi sends 0x5A; U0CSR.RX_BYTE should rise and U0DBUF hold 0x5A.
void cmd_uarttest(CcDebug& cc) {
    constexpr uint8_t U0CSR = 0x86, U0DBUF = 0xC1;
    if (connect(cc) & ST_DEBUG_LOCKED) throw std::runtime_error("debug lock set");
    Tty tty(uart5_path());
    cc.resume();
    const auto boot = tty.collect(2000ms);   // also lets the firmware configure the UART
    cc.halt();
    std::printf("Firmware ran 2 s; UART5 heard %zu byte(s) from it on its own.\n", boot.size());
    for (uint8_t b : boot) std::printf(" %02X", b);
    if (!boot.empty()) std::printf("\n");
    std::printf("U0CSR 0x%02X, PERCFG 0x%02X, P1SEL 0x%02X\n", cc.sfr_read(U0CSR), cc.sfr_read(0xF1),
                cc.sfr_read(0xF4));

    // TX
    tty.collect(100ms);
    const std::string msg = "OPIZ13";
    for (char c : msg) {
        cc.sfr_write(U0DBUF, static_cast<uint8_t>(c));
        for (int i = 0; i < 50 && (cc.sfr_read(U0CSR) & 0x01); ++i) {}   // ACTIVE
    }
    const auto rx = tty.collect(300ms);
    std::printf("TX (E18 pin 10 -> Pi): sent \"%s\", Pi got %zu byte(s):", msg.c_str(), rx.size());
    for (uint8_t b : rx) std::printf(" %02X", b);
    std::printf("  -> %s\n", std::string(rx.begin(), rx.end()) == msg ? "PASS" : "FAIL");

    // RX
    cc.sfr_read(U0DBUF);   // clears RX_BYTE
    tty.send(0x5A);
    std::this_thread::sleep_for(20ms);
    const uint8_t csr = cc.sfr_read(U0CSR);
    const uint8_t got = cc.sfr_read(U0DBUF);
    std::printf("RX (Pi -> E18 pin 11): sent 5A, U0CSR 0x%02X (RX_BYTE %d, framing err %d), U0DBUF 0x%02X  -> %s\n",
                csr, (csr >> 2) & 1, (csr >> 4) & 1, got, ((csr & 0x04) && got == 0x5A) ? "PASS" : "FAIL");
}

// --- E18 radio activity LEDs ------------------------------------------------------------
//
// The CC2530 can put internal radio signals straight onto P1.0-P1.5 (SWRU191,
// "Packet Sniffing and Radio Test Output Signals"): RFC_OBS_CTRLn (XDATA 0x61EB-0x61ED)
// picks a signal for observation output n (bit 6 inverts, bits 5:0 select), and
// OBSSELn (XDATA 0x6243-0x6248) puts an observation output on P1.n (bit 7 enables,
// 0x7B/0x7C/0x7D = output 0/1/2). The face board has LED6 "RUN" on P1.3 and LED7 "NWK"
// on P1.2, both active high: RUN shows our own transmissions, NWK every frame on air.
// No CPU and no firmware change is needed: only registers.
constexpr uint16_t RFC_OBS_CTRL0 = 0x61EB, RFC_OBS_CTRL1 = 0x61EC, OBSSEL2 = 0x6245, OBSSEL3 = 0x6246;
// Signals worth an LED (RFC_OBS_CTRL values; 0x40 inverts).
struct ObsSignal { const char* name; uint8_t code; const char* what; };
constexpr ObsSignal OBS_SIGNALS[] = {
    {"tx", 0x10, "transmitting (tx_active)"},
    {"rx", 0x11, "receiver on (rx_active)"},
    {"sfd", 0x0F, "frame on air, start to end (sfd_sync)"},
    {"lock", 0x19, "synthesizer locked: radio up (lock_status)"},
    {"busy", 0x4E, "channel busy (sampled_cca, inverted)"},
    {"fifop", 0x13, "received frame waiting for the CPU (ffctrl_fifop)"},
    {"done", 0x14, "packet done (packet_done)"},
    {"rssi", 0x0C, "RSSI valid (rssi_valid)"},
};

const ObsSignal& obs_signal(const std::string& name) {
    for (const auto& s : OBS_SIGNALS)
        if (name == s.name) return s;
    std::string all;
    for (const auto& s : OBS_SIGNALS) all += std::string(" ") + s.name;
    throw std::invalid_argument("unknown signal \"" + name + "\"; one of:" + all);
}

void setup_radio_leds(CcDebug& cc, const ObsSignal& run, const ObsSignal& nwk) {
    cc.xwrite(RFC_OBS_CTRL0, {run.code});   // observation output 0
    cc.xwrite(RFC_OBS_CTRL1, {nwk.code});   // observation output 1
    cc.xwrite(OBSSEL3, {0xFB});             // P1.3 (LED6 RUN) = output 0
    cc.xwrite(OBSSEL2, {0xFC});             // P1.2 (LED7 NWK) = output 1
    std::printf("LED6 RUN = %s\nLED7 NWK = %s\n", run.what, nwk.what);
    std::printf("Radio LEDs: RFC_OBS_CTRL0 0x%02X, CTRL1 0x%02X, OBSSEL2 0x%02X, OBSSEL3 0x%02X\n",
                cc.xread1(RFC_OBS_CTRL0), cc.xread1(RFC_OBS_CTRL1), cc.xread1(OBSSEL2), cc.xread1(OBSSEL3));
}

// Z-Stack MT frame: FE len cmd0 cmd1 data... fcs (XOR of len..data).
std::vector<uint8_t> mt_frame(uint8_t cmd0, uint8_t cmd1, const std::vector<uint8_t>& data = {}) {
    std::vector<uint8_t> f{0xFE, static_cast<uint8_t>(data.size()), cmd0, cmd1};
    f.insert(f.end(), data.begin(), data.end());
    uint8_t fcs = 0;
    for (size_t i = 1; i < f.size(); ++i) fcs ^= f[i];
    f.push_back(fcs);
    return f;
}

// Prints every MT frame in `rx`; decodes beacons from ZDO_BEACON_NOTIFY_IND.
int print_frames(const std::vector<uint8_t>& rx) {
    int beacons = 0;
    size_t i = 0;
    while (i < rx.size()) {
        if (rx[i] != 0xFE || i + 5 > rx.size()) { ++i; continue; }
        const size_t len = rx[i + 1];
        if (i + 5 + len > rx.size()) break;
        const uint8_t c0 = rx[i + 2], c1 = rx[i + 3];
        const uint8_t* d = &rx[i + 4];
        std::printf("  MT %02X %02X len %zu:", c0, c1, len);
        for (size_t k = 0; k < len && k < 24; ++k) std::printf(" %02X", d[k]);
        std::printf(len > 24 ? " ...\n" : "\n");
        if (c0 == 0x45 && c1 == 0xC5 && len >= 1) {   // ZDO_BEACON_NOTIFY_IND
            const size_t n = d[0];
            for (size_t b = 0; b < n && 1 + (b + 1) * 21 <= len; ++b) {
                const uint8_t* e = d + 1 + b * 21;
                std::printf("    beacon: from 0x%04X, PAN 0x%04X, channel %u, permit join %u, LQI %u, "
                            "ext PAN %02X%02X%02X%02X%02X%02X%02X%02X\n",
                            e[0] | e[1] << 8, e[2] | e[3] << 8, e[4], e[5], e[10], e[20], e[19], e[18],
                            e[17], e[16], e[15], e[14], e[13]);
                ++beacons;
            }
        }
        i += 5 + len;
    }
    return beacons;
}

// Sets up the radio LEDs, starts Z-Stack and runs a network scan so both LEDs
// have something to show: beacon requests go out (RUN), beacons come back (NWK).
void cmd_radioleds(CcDebug& cc, const ObsSignal& run, const ObsSignal& nwk) {
    if (connect(cc) & ST_DEBUG_LOCKED) throw std::runtime_error("debug lock set");
    Tty tty(uart5_path());
    cc.wr_config(0x22);   // DMA not paused while in debug mode (Z-Stack's UART uses DMA)
    setup_radio_leds(cc, run, nwk);
    cc.resume();
    tty.collect(300ms);
    tty.send(uint8_t{0xEF});   // leave TI's serial bootloader
    std::cout << "Z-Stack starting:\n";
    print_frames(tty.collect(1500ms));

    // ZDO_NWK_DISCOVERY_REQ: all 16 channels (11-26), scan duration 4 (~250 ms a channel).
    std::cout << "Scanning channels 11-26 for networks:\n";
    tty.send(mt_frame(0x25, 0x26, {0x00, 0xF8, 0xFF, 0x07, 0x04}));
    const int n = print_frames(tty.collect(6000ms));
    std::printf("%d beacon(s) heard.\n", n);
    std::cout << "Scanning again in a loop so you can watch the LEDs; Ctrl-C to stop.\n";
    while (!g_stop) {
        tty.send(mt_frame(0x25, 0x26, {0x00, 0xF8, 0xFF, 0x07, 0x04}));
        tty.collect(6000ms);
    }
}

// Makes the E18's RUN/NWK radio LEDs permanent: Z-Stack itself writes the four
// observation registers at every reset, so no debug wires are needed afterwards.
//
// The application's reset vector at 0x2000 (TI's serial bootloader jumps there) is
// LJMP to the C startup. It now jumps to a 23-byte stub in the erased part of the
// vector table at 0x2006, which writes the registers using only A and DPTR (before
// the C startup has set anything up) and then jumps on to the C startup. The stub
// covers the slots of interrupt vectors 0x0B, 0x13, 0x1B (ADC, URX0, URX1); the
// image has no handlers there (all 0xFF), so it never enables those interrupts.
// Nothing else in the image writes RFC_OBS_CTRLn or OBSSELn.
void patch_leds(Image& img, const ObsSignal& run, const ObsSignal& nwk) {
    constexpr uint32_t VEC = 0x2000, STUB = 0x2006;
    if (img.data[VEC] != 0x02) throw std::runtime_error("no LJMP at the application reset vector 0x2000");
    const uint8_t start_hi = img.data[VEC + 1], start_lo = img.data[VEC + 2];
    const std::vector<uint8_t> stub = {
        0x90, 0x61, 0xEB,           // MOV DPTR,#RFC_OBS_CTRL0
        0x74, run.code,             // MOV A,#run signal
        0xF0,                       // MOVX @DPTR,A
        0xA3,                       // INC DPTR (RFC_OBS_CTRL1)
        0x74, nwk.code,             // MOV A,#nwk signal
        0xF0,                       // MOVX @DPTR,A
        0x90, 0x62, 0x45,           // MOV DPTR,#OBSSEL2 (P1.2, LED7 NWK)
        0x74, 0xFC,                 // MOV A,#0xFC (observation output 1)
        0xF0,                       // MOVX @DPTR,A
        0xA3,                       // INC DPTR (OBSSEL3, P1.3, LED6 RUN)
        0x74, 0xFB,                 // MOV A,#0xFB (observation output 0)
        0xF0,                       // MOVX @DPTR,A
        0x02, start_hi, start_lo,   // LJMP to the C startup
    };
    if (!blank(&img.data[STUB], stub.size()))
        throw std::runtime_error("vector table gap at 0x2006 is not empty: not an image this patch knows");
    std::copy(stub.begin(), stub.end(), img.data.begin() + STUB);
    img.data[VEC + 1] = STUB >> 8;
    img.data[VEC + 2] = STUB & 0xFF;
    std::printf("  radio LEDs at reset (stub at 0x%04X, then 0x%02X%02X): RUN = %s, NWK = %s\n", STUB,
                start_hi, start_lo, run.what, nwk.what);
}

void cmd_patch_e18(const std::string& in, const std::string& out, const ObsSignal& run,
                   const ObsSignal& nwk) {
    Image img = load_image(in);
    patch_uart(img);
    patch_leds(img, run, nwk);
    std::ofstream f(out, std::ios::binary);
    f.write(reinterpret_cast<const char*>(img.data.data()), FLASH_SIZE);
    if (!f) throw std::runtime_error("can't write " + out);
    std::printf("Wrote %s (256 KB flash image for the E18).\n", out.c_str());
}

void usage() {
    std::cout <<
        "opiz13-ccflash: program the E18 (CC2530) through its debug pins\n"
        "\n"
        "Temporary wires: E18 pin 3 (DC) -> header 15, pin 4 (DD) -> header 21,\n"
        "                 pin 24 (RESET) -> header 18. Run as root.\n"
        "\n"
        "  id                 chip ID, debug lock, IEEE address, lock bits\n"
        "  read FILE.bin      back up the whole 256 KB flash\n"
        "  erase              chip erase (also clears the debug lock)\n"
        "  write FILE [--force]  erase, program, verify (.hex Intel HEX or raw .bin)\n"
        "  verify FILE        compare flash with an image\n"
        "  inspect [SECONDS]  run the firmware, stop it, dump clock/UART registers\n"
        "  uarttest           drive the E18 UART by hand from the debug port (TX and RX)\n"
        "  radioleds [--run SIG] [--nwk SIG]\n"
        "                     route radio signals to E18 LED6 RUN (default lock) and LED7 NWK\n"
        "                     (default sfd), then scan in a loop. SIG: tx rx sfd lock busy\n"
        "                     fifop done rssi\n"
        "\n"
        "  patch-e18 IN.hex OUT.bin [--run SIG] [--nwk SIG]\n"
        "                     Z-Stack ZNP image for the E18: UART on P1.4/P1.5, UART forced over\n"
        "                     SPI, radio LEDs set at reset (default RUN lock, NWK sfd).\n"
        "                     No hardware needed. patch-uart is the old name.\n";
}

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    const bool force = std::erase(args, std::string("--force")) > 0;
    auto take_opt = [&](const std::string& opt, const std::string& def) {
        auto it = std::find(args.begin(), args.end(), opt);
        if (it == args.end()) return def;
        if (it + 1 == args.end()) throw std::invalid_argument(opt + " needs a signal name");
        std::string v = *(it + 1);
        args.erase(it, it + 2);
        return v;
    };
    std::string run_sig, nwk_sig;
    try {
        run_sig = take_opt("--run", "lock");
        nwk_sig = take_opt("--nwk", "sfd");
        obs_signal(run_sig);
        obs_signal(nwk_sig);
    } catch (const std::exception& e) {
        std::cerr << "opiz13-ccflash: " << e.what() << "\n";
        return 1;
    }
    if (args.empty() || args[0] == "-h" || args[0] == "--help") {
        usage();
        return args.empty() ? 1 : 0;
    }
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    const auto& cmd = args[0];
    auto need = [&](size_t n) {
        if (args.size() < n + 1) throw std::invalid_argument(cmd + ": missing file name");
        return args[n];
    };
    try {
        if (cmd == "patch-e18" || cmd == "patch-uart") {
            cmd_patch_e18(need(1), need(2), obs_signal(run_sig), obs_signal(nwk_sig));
            return 0;
        }
        // Check arguments and files before touching the hardware.
        if (cmd == "write" || cmd == "verify") load_image(need(1));
        else if (cmd == "read") need(1);
        else if (cmd != "id" && cmd != "erase" && cmd != "inspect" && cmd != "uarttest" && cmd != "radioleds") {
            usage();
            return 1;
        }
        const auto t0 = std::chrono::steady_clock::now();
        {
            Board board;
            CcDebug cc(board.io());
            if (cmd == "id") cmd_id(cc);
            else if (cmd == "read") cmd_read(cc, args[1]);
            else if (cmd == "erase") cmd_erase(cc);
            else if (cmd == "write") cmd_write(cc, args[1], force);
            else if (cmd == "verify") cmd_verify(cc, args[1]);
            else if (cmd == "uarttest") cmd_uarttest(cc);
            else if (cmd == "radioleds") cmd_radioleds(cc, obs_signal(run_sig), obs_signal(nwk_sig));
            else if (cmd == "inspect") cmd_inspect(cc, args.size() > 1 ? std::stoi(args[1]) : 2);
            cc.reset_run();
        }
        const auto s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("Done in %.1f s.\n", s);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\nopiz13-ccflash: " << e.what() << "\n";
        return 1;
    }
}
