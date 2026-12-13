// SPDX-License-Identifier: MIT
//
// Board mode for the bring-up tools: the box runs the board overlay (kernel/dts/
// opiz13.dts), so our drivers own the 595, the 3V3 rail and the OLED lines.
//
// The 595 belongs to the opiz13-595 driver there, and its Q1 is a GPIO line named
// E18_PWRON. Setting it powers the E18, and the driver holds the 3V3 rail on while
// any of its outputs is set. The OLED driver owns PC8 and PC14 (header 15 and 18),
// which the E18 debug wires use, so the flasher unbinds it while it works.
//
// Without the line (bench overlay, bring-up), the tools drive the 595 themselves
// as before.

#pragma once

#include <fcntl.h>
#include <linux/gpio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace boardmode {

struct NamedLine {
    std::string chip;   // /dev/gpiochipN
    unsigned offset;
};

// The GPIO line called `name` on any chip, if there is one.
inline std::optional<NamedLine> find_line(const char* name) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/dev", ec)) {
        const auto file = e.path().filename().string();
        if (file.rfind("gpiochip", 0) != 0) continue;
        const int fd = ::open(e.path().c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        gpiochip_info chip{};
        if (::ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &chip) == 0) {
            for (unsigned i = 0; i < chip.lines; ++i) {
                gpio_v2_line_info info{};
                info.offset = i;
                if (::ioctl(fd, GPIO_V2_GET_LINEINFO_IOCTL, &info) == 0 &&
                    std::strcmp(info.name, name) == 0) {
                    ::close(fd);
                    return NamedLine{e.path().string(), i};
                }
            }
        }
        ::close(fd);
    }
    return std::nullopt;
}

// One output line, held until destroyed. The 595 keeps the value after release,
// so callers set what they want to leave behind before letting go.
class OutputLine {
public:
    OutputLine(const NamedLine& line, bool value, const char* consumer) {
        gpio_v2_line_request req{};
        req.offsets[0] = line.offset;
        req.num_lines = 1;
        req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
        req.config.num_attrs = 1;
        req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        req.config.attrs[0].attr.values = value ? 1 : 0;
        req.config.attrs[0].mask = 1;
        std::strncpy(req.consumer, consumer, sizeof req.consumer - 1);
        const int chip = ::open(line.chip.c_str(), O_RDWR | O_CLOEXEC);
        if (chip < 0) throw std::system_error(errno, std::generic_category(), "open " + line.chip);
        const int r = ::ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &req);
        const int err = errno;
        ::close(chip);
        if (r < 0) throw std::system_error(err, std::generic_category(), "request E18_PWRON (busy?)");
        fd_ = req.fd;
    }
    ~OutputLine() {
        if (fd_ >= 0) ::close(fd_);
    }
    OutputLine(const OutputLine&) = delete;
    OutputLine& operator=(const OutputLine&) = delete;

    void set(bool value) {
        gpio_v2_line_values v{};
        v.mask = 1;
        v.bits = value ? 1 : 0;
        if (::ioctl(fd_, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0)
            throw std::system_error(errno, std::generic_category(), "set E18_PWRON");
    }

private:
    int fd_ = -1;
};

// Unbinds every device of an SPI driver, and binds them back when destroyed.
class Unbound {
public:
    explicit Unbound(const std::string& driver) : dir_("/sys/bus/spi/drivers/" + driver) {
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(dir_, ec)) {
            const auto name = e.path().filename().string();
            if (name.rfind("spi", 0) != 0) continue;   // devices are spiB.C links
            std::ofstream f(dir_ + "/unbind");
            f << name;
            f.flush();
            if (!f) throw std::runtime_error("can't unbind " + name + " from " + driver);
            dev_ = name;
            break;
        }
    }
    ~Unbound() {
        if (dev_.empty()) return;
        std::ofstream f(dir_ + "/bind");
        f << dev_;
    }
    Unbound(const Unbound&) = delete;
    Unbound& operator=(const Unbound&) = delete;

    const std::string& device() const { return dev_; }

private:
    std::string dir_;
    std::string dev_;
};

// Waits for Enter on the terminal; returns false when there is no terminal.
inline bool wait_enter(const char* prompt) {
    if (!::isatty(STDIN_FILENO)) return false;
    std::fputs(prompt, stdout);
    std::fflush(stdout);
    std::string line;
    std::getline(std::cin, line);
    return true;
}

}   // namespace boardmode
