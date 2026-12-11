// SPDX-License-Identifier: MIT
//
// The dashboard pages, drawn from plain data so they can be previewed off the
// board (tools/preview.cpp).

#pragma once

#include "display.hpp"
#include "sensors.hpp"
#include "sysinfo.hpp"

#include <deque>
#include <string>

namespace opiz13 {

constexpr int PAGES = 3;

struct DashData {
    EnvReading env;
    bool env_available = true;
    std::string env_error;
    bool ccs811_settling = false;     // first 20 minutes after power-up
    SysInfo sys;
    std::deque<double> temp_hist;     // BMP280 temperature trend
    std::deque<double> cpu_hist;      // CPU temperature trend
    std::string clock;                // HH:MM
};

void draw_page(Canvas& c, const Font& f, int page, const DashData& d);

}   // namespace opiz13
