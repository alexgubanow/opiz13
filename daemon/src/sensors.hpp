// SPDX-License-Identifier: MIT
//
// The two I2C3 modules, read straight over i2c-dev (as opiz13-bench does).
// Once the IIO drivers are bound by the overlay, these read sysfs instead.

#pragma once

#include "board.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace opiz13 {

struct EnvReading {
    std::optional<double> temp_c;
    std::optional<double> press_hpa;
    std::optional<int> eco2_ppm;
    std::optional<int> tvoc_ppb;
    std::string ccs811_note;   // e.g. "warming up", "error 0x.."
};

class Bmp280 {
public:
    bool probe(I2cBus& bus);   // finds it at 0x76/0x77 and loads calibration
    bool measure(I2cBus& bus, double& temp_c, double& press_hpa);
    bool present() const { return addr_ != 0; }

private:
    uint8_t addr_ = 0;
    uint16_t t1_ = 0, p1_ = 0;
    int16_t t2_ = 0, t3_ = 0, p2_ = 0, p3_ = 0, p4_ = 0, p5_ = 0, p6_ = 0, p7_ = 0, p8_ = 0, p9_ = 0;
};

class Ccs811 {
public:
    bool probe(I2cBus& bus);   // finds it at 0x5a/0x5b and starts 1 s measurements
    // Returns true with fresh values; false when nothing new (note says why).
    bool read(I2cBus& bus, int& eco2, int& tvoc, std::string& note);
    bool present() const { return addr_ != 0; }

private:
    uint8_t addr_ = 0;
};

// Powers both modules (595 Q3 and Q4, lines on the opiz13-595 gpiochip), probes
// them, and reads them. Both go off again when it is destroyed, or when a later
// member fails to construct.
class EnvSensors {
public:
    EnvSensors();
    EnvReading poll();

private:
    // On while it lives. Declared first: powered before the bus is touched,
    // switched off after everything else.
    struct Power {
        Power();
        ~Power();
        OutputLines lines;
    };

    Power power_;
    I2cBus bus_;
    Bmp280 bmp_;
    Ccs811 ccs_;
    EnvReading last_;
};

}   // namespace opiz13
