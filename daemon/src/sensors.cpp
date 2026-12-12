// SPDX-License-Identifier: MIT

#include "sensors.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

using namespace std::chrono_literals;

namespace opiz13 {

// --- BMP280 (datasheet section 8.1, floating-point compensation) ---------------------

bool Bmp280::probe(I2cBus& bus) {
    for (uint8_t a : {0x76, 0x77}) {
        const auto id = bus.reg8(a, 0xD0);
        if (id && (*id == 0x58 || *id == 0x60)) {   // BMP280, BME280
            addr_ = a;
            break;
        }
    }
    if (!addr_) return false;

    uint8_t c[24];
    if (!bus.read(addr_, 0x88, c, sizeof c)) {
        addr_ = 0;
        return false;
    }
    auto u = [&](int i) { return static_cast<uint16_t>(c[i] | (c[i + 1] << 8)); };
    auto s = [&](int i) { return static_cast<int16_t>(u(i)); };
    t1_ = u(0); t2_ = s(2); t3_ = s(4);
    p1_ = u(6); p2_ = s(8); p3_ = s(10); p4_ = s(12); p5_ = s(14);
    p6_ = s(16); p7_ = s(18); p8_ = s(20); p9_ = s(22);
    return true;
}

// One forced measurement, x1 oversampling for both.
bool Bmp280::measure(I2cBus& bus, double& temp_c, double& press_hpa) {
    if (!bus.write(addr_, {0xF4, 0x25})) return false;
    std::this_thread::sleep_for(15ms);
    uint8_t d[6];
    if (!bus.read(addr_, 0xF7, d, sizeof d)) return false;
    const int32_t adc_p = (d[0] << 12) | (d[1] << 4) | (d[2] >> 4);
    const int32_t adc_t = (d[3] << 12) | (d[4] << 4) | (d[5] >> 4);

    double v1 = (adc_t / 16384.0 - t1_ / 1024.0) * t2_;
    double v2 = std::pow(adc_t / 131072.0 - t1_ / 8192.0, 2) * t3_;
    const double t_fine = v1 + v2;
    temp_c = t_fine / 5120.0;

    v1 = t_fine / 2.0 - 64000.0;
    v2 = v1 * v1 * p6_ / 32768.0;
    v2 = v2 + v1 * p5_ * 2.0;
    v2 = v2 / 4.0 + p4_ * 65536.0;
    v1 = (p3_ * v1 * v1 / 524288.0 + p2_ * v1) / 524288.0;
    v1 = (1.0 + v1 / 32768.0) * p1_;
    if (v1 == 0) return false;
    double p = 1048576.0 - adc_p;
    p = (p - v2 / 4096.0) * 6250.0 / v1;
    v1 = p9_ * p * p / 2147483648.0;
    v2 = p * p8_ / 32768.0;
    p = p + (v1 + v2 + p7_) / 16.0;
    press_hpa = p / 100.0;
    return true;
}

// --- CCS811 ----------------------------------------------------------------------------

bool Ccs811::probe(I2cBus& bus) {
    for (uint8_t a : {0x5A, 0x5B}) {
        const auto hw = bus.reg8(a, 0x20);   // HW_ID
        if (hw && *hw == 0x81) {
            addr_ = a;
            break;
        }
    }
    if (!addr_) return false;

    const auto st = bus.reg8(addr_, 0x00);
    if (!st || !(*st & 0x10)) {   // no valid application firmware
        addr_ = 0;
        return false;
    }
    if (!(*st & 0x80)) {           // still in boot mode
        if (!bus.write(addr_, {0xF4})) return addr_ = 0, false;   // APP_START
        std::this_thread::sleep_for(20ms);
    }
    if (!bus.write(addr_, {0x01, 0x10})) return addr_ = 0, false;   // MEAS_MODE: 1 s
    return true;
}

bool Ccs811::read(I2cBus& bus, int& eco2, int& tvoc, std::string& note) {
    const auto st = bus.reg8(addr_, 0x00);
    if (!st) {
        note = "no answer";
        return false;
    }
    if (*st & 0x01) {
        const auto err = bus.reg8(addr_, 0xE0);
        char b[16];
        std::snprintf(b, sizeof b, "error %02x", err ? *err : 0);
        note = b;
        return false;
    }
    if (!(*st & 0x08)) return false;   // no new sample yet
    uint8_t d[4];
    if (!bus.read(addr_, 0x02, d, sizeof d)) return false;
    eco2 = (d[0] << 8) | d[1];
    tvoc = (d[2] << 8) | d[3];
    note.clear();
    return true;
}

// --- both modules ---------------------------------------------------------------------

// Requesting the lines high switches both modules on; opiz13-595 switches the
// 3V3 rail on first if nothing else holds it.
EnvSensors::Power::Power()
    : lines(CHIP_595, {{Q_BMP280_PWR, true}, {Q_CCS811_PWR, true}}, "opiz13d-sensors") {}

// A released line keeps its value, so both go low before the request closes.
EnvSensors::Power::~Power() {
    try {
        lines.set(Q_BMP280_PWR, false);
        lines.set(Q_CCS811_PWR, false);
    } catch (...) {
    }
}

EnvSensors::EnvSensors() {
    // Power before bus: power_ is up by now; only then talk to the modules.
    std::this_thread::sleep_for(100ms);   // module LDOs and the CCS811's boot
    bmp_.probe(bus_);
    ccs_.probe(bus_);
    if (ccs_.present()) last_.ccs811_note = "warming up";
}

EnvReading EnvSensors::poll() {
    if (bmp_.present()) {
        double t, p;
        if (bmp_.measure(bus_, t, p)) {
            last_.temp_c = t;
            last_.press_hpa = p;
        }
    }
    if (ccs_.present()) {
        int eco2, tvoc;
        if (ccs_.read(bus_, eco2, tvoc, last_.ccs811_note)) {
            last_.eco2_ppm = eco2;
            last_.tvoc_ppb = tvoc;
        }
    }
    return last_;
}

}   // namespace opiz13
