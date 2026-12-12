// SPDX-License-Identifier: MIT

#include "board.hpp"

#include <linux/gpio.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace fs = std::filesystem;

namespace opiz13 {

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// The gpiochip whose label starts with `label`.
std::string find_gpiochip(const char* label) {
    for (const auto& e : fs::directory_iterator("/dev")) {
        const auto name = e.path().filename().string();
        if (name.rfind("gpiochip", 0) != 0) continue;
        const int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        gpiochip_info info{};
        const bool match = ::ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) == 0 &&
                           std::string(info.label).rfind(label, 0) == 0;
        ::close(fd);
        if (match) return e.path().string();
    }
    throw std::runtime_error(std::string("no gpiochip ") + label +
                             (std::string(label) == CHIP_595 ? " (opiz13-595 loaded?)" : " (run as root?)"));
}

std::string i2c3() {
    for (const auto& e : fs::directory_iterator("/sys/class/i2c-dev")) {
        std::error_code ec;
        const auto dev = fs::canonical(e.path() / "device", ec).string();
        if (!ec && dev.find("5002c00.i2c") != std::string::npos)
            return "/dev/" + e.path().filename().string();
    }
    throw std::runtime_error("I2C3 not found; is opiz13-bench-i2c3.dts loaded?");
}

}   // namespace

// --- GPIO -----------------------------------------------------------------------

OutputLines::OutputLines(const char* chip_label, const std::map<unsigned, bool>& lines,
                         const char* consumer) {
    gpio_v2_line_request req{};
    auto& vals = req.config.attrs[0];
    vals.attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
    for (auto [line, value] : lines) {
        const auto i = lines_.size();
        req.offsets[i] = line;
        vals.mask |= 1ULL << i;
        if (value) vals.attr.values |= 1ULL << i;
        lines_.push_back(line);
    }
    req.num_lines = static_cast<uint32_t>(lines_.size());
    req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
    req.config.num_attrs = 1;
    std::strncpy(req.consumer, consumer, sizeof req.consumer - 1);

    const int chip = ::open(find_gpiochip(chip_label).c_str(), O_RDWR | O_CLOEXEC);
    if (chip < 0) fail("open gpiochip");
    const int r = ::ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &req);
    ::close(chip);
    if (r < 0) fail("request GPIO lines (busy: another opiz13d, service or tty1 console, or opiz13-bench?)");
    fd_ = req.fd;
}

OutputLines::~OutputLines() {
    if (fd_ >= 0) ::close(fd_);
}

void OutputLines::set(unsigned line, bool value) {
    const auto it = std::find(lines_.begin(), lines_.end(), line);
    if (it == lines_.end()) throw std::logic_error("line not requested");
    gpio_v2_line_values v{};
    v.mask = 1ULL << (it - lines_.begin());
    v.bits = value ? v.mask : 0;
    if (::ioctl(fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0) fail("set GPIO line");
}

// --- Button -------------------------------------------------------------------------

Button::Button() {
    gpio_v2_line_request req{};
    req.offsets[0] = BUTTON;
    req.num_lines = 1;
    // R13 is the pull-down: no internal bias. Only presses (rising edges), with
    // 20 ms debounce (gpiolib does it in software where the pin controller cannot).
    req.config.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED |
                       GPIO_V2_LINE_FLAG_EDGE_RISING;
    req.config.num_attrs = 1;
    req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_DEBOUNCE;
    req.config.attrs[0].attr.debounce_period_us = 20000;
    req.config.attrs[0].mask = 1;
    std::strncpy(req.consumer, "opiz13d-button", sizeof req.consumer - 1);

    const int chip = ::open(find_gpiochip(CHIP_MAIN).c_str(), O_RDWR | O_CLOEXEC);
    if (chip < 0) fail("open gpiochip");
    const int r = ::ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &req);
    ::close(chip);
    if (r < 0) fail("request the button line (PH8)");
    fd_ = req.fd;
}

Button::~Button() {
    if (fd_ >= 0) ::close(fd_);
}

bool Button::pressed() {
    gpio_v2_line_event ev[16];
    const ssize_t n = ::read(fd_, ev, sizeof ev);
    if (n <= 0) return false;
    for (size_t i = 0; i < static_cast<size_t>(n) / sizeof ev[0]; ++i)
        if (ev[i].id == GPIO_V2_LINE_EVENT_RISING_EDGE) return true;
    return false;
}

// --- I2C -------------------------------------------------------------------------

I2cBus::I2cBus() {
    const auto path = i2c3();
    fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) fail("open " + path);
}

I2cBus::~I2cBus() {
    if (fd_ >= 0) ::close(fd_);
}

bool I2cBus::read(uint8_t addr, uint8_t reg, uint8_t* buf, uint16_t len) {
    i2c_msg msgs[2] = {{addr, 0, 1, &reg}, {addr, I2C_M_RD, len, buf}};
    i2c_rdwr_ioctl_data d{msgs, 2};
    return ::ioctl(fd_, I2C_RDWR, &d) >= 0;
}

bool I2cBus::write(uint8_t addr, std::vector<uint8_t> bytes) {
    i2c_msg m{addr, 0, static_cast<uint16_t>(bytes.size()), bytes.data()};
    i2c_rdwr_ioctl_data d{&m, 1};
    return ::ioctl(fd_, I2C_RDWR, &d) >= 0;
}

std::optional<uint8_t> I2cBus::reg8(uint8_t addr, uint8_t reg) {
    uint8_t v;
    if (!read(addr, reg, &v, 1)) return std::nullopt;
    return v;
}

}   // namespace opiz13
