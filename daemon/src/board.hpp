// SPDX-License-Identifier: MIT
//
// Face board access from userspace: GPIO lines (GPIO v2 uAPI) on the H616 and on
// the 74AHCT595 (the opiz13-595 gpiochip), and the I2C3 bus (i2c-dev).
// Pins: hardware/PINOUT.md.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace opiz13 {

// gpiochips, found by the start of their label.
constexpr const char* CHIP_MAIN = "300b000";      // H616 main pin controller
constexpr const char* CHIP_595 = "opiz13-595";    // kernel/drivers/opiz13-595

// H616 main pin controller line numbers (bank * 32 + pin).
constexpr unsigned BUTTON = 232;     // PH8, header 21: push button to 3.3 V, R13 10k to GND

// 595 outputs = line offsets on the opiz13-595 chip: module power switches.
// While one is set, the driver holds the 3V3 rail on.
constexpr unsigned Q_E18_PWR = 1;
constexpr unsigned Q_BMP280_PWR = 3;
constexpr unsigned Q_CCS811_PWR = 4;

// One request for a set of output lines on one chip. A released line keeps
// its last value, so set lines low before letting go of them.
class OutputLines {
public:
    OutputLines(const char* chip, const std::map<unsigned, bool>& lines, const char* consumer);
    OutputLines(const OutputLines&) = delete;
    OutputLines& operator=(const OutputLines&) = delete;
    ~OutputLines();
    void set(unsigned line, bool value);

private:
    int fd_ = -1;
    std::vector<unsigned> lines_;
};

// The face-board push button. Pressed pulls PH8 to the Pi's 3.3 V (always on, so it
// works with the rail off); R13 holds it low otherwise. A press is a rising edge.
class Button {
public:
    Button();
    Button(const Button&) = delete;
    Button& operator=(const Button&) = delete;
    ~Button();

    int fd() const { return fd_; }   // readable when edges are waiting
    bool pressed();                  // reads the waiting edges; true if any was a press

private:
    int fd_ = -1;
};

class I2cBus {
public:
    I2cBus();   // finds I2C3 (5002c00.i2c)
    I2cBus(const I2cBus&) = delete;
    I2cBus& operator=(const I2cBus&) = delete;
    ~I2cBus();

    bool read(uint8_t addr, uint8_t reg, uint8_t* buf, uint16_t len);
    bool write(uint8_t addr, std::vector<uint8_t> bytes);
    std::optional<uint8_t> reg8(uint8_t addr, uint8_t reg);

private:
    int fd_ = -1;
};

}   // namespace opiz13
