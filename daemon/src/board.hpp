// SPDX-License-Identifier: MIT
//
// Face board access from userspace: GPIO lines (GPIO v2 uAPI), the 74AHCT595 on
// SPI1 CS0 (spidev) and the I2C3 bus (i2c-dev). Pins: hardware/PINOUT.md.
//
// Interim: once opiz13-595 is a gpiochip driver, the module power switches
// become plain GPIO lines and Shift595 goes away.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace opiz13 {

// H616 main pin controller line numbers (bank * 32 + pin).
constexpr unsigned LED_GATE = 70;    // PC6, header 11: 595 MR#
constexpr unsigned LATCH_595 = 79;   // PC15, header 16: 595 STCP
constexpr unsigned BUTTON = 232;     // PH8, header 21: push button to 3.3 V, R13 10k to GND

// 595 outputs.
constexpr int Q_E18_PWR = 1;
constexpr int Q_BMP280_PWR = 3;
constexpr int Q_CCS811_PWR = 4;

// One request for a set of output lines.
class OutputLines {
public:
    explicit OutputLines(const std::map<unsigned, bool>& lines, const char* consumer);
    OutputLines(const OutputLines&) = delete;
    OutputLines& operator=(const OutputLines&) = delete;
    ~OutputLines();
    void set(unsigned line, bool value);

private:
    int fd_ = -1;
    std::vector<unsigned> lines_;
};

// The 74AHCT595 behind SPI1 CS0. MR# (PC6) gates the shift register, so data
// for the OLED on CS1 never reaches it or the LED chain behind Q7S.
class Shift595 {
public:
    Shift595();
    Shift595(const Shift595&) = delete;
    Shift595& operator=(const Shift595&) = delete;
    ~Shift595();

    uint8_t state() const { return state_; }
    void write(uint8_t value);
    void set_bit(int q, bool on);

private:
    OutputLines gpio_;
    int spi_ = -1;
    uint8_t state_;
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
