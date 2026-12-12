// SPDX-License-Identifier: MIT
//
// Renders the dashboard pages with sample data to PBM images, off the board:
//   preview FONT.psf OUT_PREFIX     ->  OUT_PREFIX-1.pbm, -2.pbm, -3.pbm

#include "../src/pages.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>

using namespace opiz13;

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: preview FONT.psf OUT_PREFIX\n";
        return 1;
    }
    const Font font(argv[1]);
    DashData d;
    d.clock = "21:47";
    d.env.temp_c = 23.4;
    d.env.press_hpa = 1013.2;
    d.env.eco2_ppm = 612;
    d.env.tvoc_ppb = 31;
    d.ccs811_settling = true;
    d.sys.cpu_temp_c = 47.5;
    d.sys.load[0] = 0.12; d.sys.load[1] = 0.08; d.sys.load[2] = 0.03;
    d.sys.mem_used_mb = 231; d.sys.mem_total_mb = 985;
    d.sys.uptime_s = 3 * 86400 + 4 * 3600 + 12 * 60;
    d.sys.hostname = "opiz13";
    d.sys.ipv4 = {{"end0", "10.0.4.21"}, {"wlan0", "192.168.100.200"}};
    d.sys.users = 2;
    d.sys.fan_pct = {35, 0};
    for (int i = 0; i < 128; ++i) {
        d.temp_hist.push_back(23.0 + 0.6 * std::sin(i / 15.0));
        d.cpu_hist.push_back(45.0 + 3.0 * std::sin(i / 9.0) + (i > 100 ? 4.0 : 0.0));
    }
    Canvas c;
    for (int p = 0; p < PAGES; ++p) {
        draw_page(c, font, p, d);
        std::ofstream out(std::string(argv[2]) + "-" + std::to_string(p + 1) + ".pbm");
        out << "P1\n" << OLED_W << " " << OLED_H << "\n";
        for (int y = 0; y < OLED_H; ++y) {
            for (int x = 0; x < OLED_W; ++x) out << (c.get(x, y) ? "1 " : "0 ");
            out << "\n";
        }
    }
    return 0;
}
