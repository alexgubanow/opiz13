// SPDX-License-Identifier: MIT

#include "pages.hpp"

#include <algorithm>
#include <cstdio>

namespace opiz13 {

namespace {

// Layout for a 6x8 font: a 9-pixel inverted header, four text rows, a graph.
constexpr int HEADER_H = 9;
constexpr int ROW0 = 11, ROW_STEP = 9;
constexpr int GRAPH_Y = 47, GRAPH_H = OLED_H - GRAPH_Y;

std::string fmt(const char* f, double v) {
    char b[32];
    std::snprintf(b, sizeof b, f, v);
    return b;
}

std::string uptime_str(long s) {
    char b[24];
    std::snprintf(b, sizeof b, "%ldd %02ld:%02ld", s / 86400, s / 3600 % 24, s / 60 % 60);
    return b;
}

void header(Canvas& c, const Font& f, const std::string& title, int page, const std::string& clock) {
    // Text first, then flip the whole bar: white bar, dark text.
    c.text(f, 2, 1, title + " " + std::to_string(page + 1) + "/" + std::to_string(PAGES));
    c.text_right(f, OLED_W - 2, 1, clock);
    c.invert(0, 0, OLED_W, HEADER_H);
}

void row(Canvas& c, const Font& f, int n, const std::string& label, const std::string& value) {
    const int y = ROW0 + n * ROW_STEP;
    c.text(f, 0, y, label);
    c.text(f, 5 * f.width(), y, value);
}

// A trend line, scaled to the samples' own range (at least @min_span wide),
// newest sample on the right, over a dotted baseline.
void graph(Canvas& c, const std::deque<double>& h, double min_span) {
    for (int x = 0; x < OLED_W; x += 2) c.pixel(x, OLED_H - 1);
    if (h.size() < 2) return;
    double lo = *std::min_element(h.begin(), h.end());
    double hi = *std::max_element(h.begin(), h.end());
    if (hi - lo < min_span) {
        const double mid = (hi + lo) / 2;
        lo = mid - min_span / 2;
        hi = mid + min_span / 2;
    }
    const int x0 = OLED_W - static_cast<int>(h.size());
    int prev_y = -1;
    for (size_t i = 0; i < h.size(); ++i) {
        const double t = (h[i] - lo) / (hi - lo);
        const int y = GRAPH_Y + (GRAPH_H - 2) - static_cast<int>(t * (GRAPH_H - 2) + 0.5);
        const int x = x0 + static_cast<int>(i);
        if (prev_y < 0) c.pixel(x, y);
        else c.vline(x, prev_y, y);
        prev_y = y;
    }
}

void env_page(Canvas& c, const Font& f, const DashData& d) {
    if (!d.env_available) {
        // The reason, wrapped over the rows below (21 characters each).
        c.text(f, 0, ROW0, "no sensors:");
        for (int r = 0; r < 4; ++r) {
            const size_t at = static_cast<size_t>(r) * 21;
            if (at >= d.env_error.size()) break;
            c.text(f, 0, ROW0 + (r + 1) * ROW_STEP, d.env_error.substr(at, 21));
        }
        return;
    }
    const auto& e = d.env;
    row(c, f, 0, "TEMP", e.temp_c ? fmt("%.1f C", *e.temp_c) : "--");
    row(c, f, 1, "PRES", e.press_hpa ? fmt("%.1f hPa", *e.press_hpa) : "--");
    std::string co2 = e.eco2_ppm ? std::to_string(*e.eco2_ppm) + " ppm" : "--";
    if (!e.ccs811_note.empty()) co2 = e.ccs811_note;
    else if (d.ccs811_settling && e.eco2_ppm) co2 += " ~";   // still settling
    row(c, f, 2, "eCO2", co2);
    row(c, f, 3, "TVOC", e.tvoc_ppb ? std::to_string(*e.tvoc_ppb) + " ppb" : "--");
    graph(c, d.temp_hist, 1.0);
}

void sys_page(Canvas& c, const Font& f, const DashData& d) {
    const auto& s = d.sys;
    row(c, f, 0, "CPU", s.cpu_temp_c ? fmt("%.1fC", *s.cpu_temp_c) : "--");
    if (!s.fan_pct.empty()) {   // fan speeds, right-aligned: F 35/0%
        std::string fans = "F ";
        for (size_t i = 0; i < s.fan_pct.size(); ++i)
            fans += (i ? "/" : "") + std::to_string(s.fan_pct[i]);
        c.text_right(f, OLED_W, ROW0, fans + "%");
    }
    char load[32];
    std::snprintf(load, sizeof load, "%.2f %.2f %.2f", s.load[0], s.load[1], s.load[2]);
    row(c, f, 1, "LOAD", load);
    row(c, f, 2, "MEM", std::to_string(s.mem_used_mb) + "/" + std::to_string(s.mem_total_mb) + " MB");
    row(c, f, 3, "UP", uptime_str(s.uptime_s));
    graph(c, d.cpu_hist, 4.0);
}

void net_page(Canvas& c, const Font& f, const DashData& d) {
    const auto& s = d.sys;
    c.text(f, 0, ROW0, s.hostname.substr(0, 21));
    int n = 1;
    for (const auto& [ifname, addr] : s.ipv4) {
        if (n > 4) break;
        const int y = ROW0 + n++ * ROW_STEP;
        c.text(f, 0, y, ifname.substr(0, 5));
        c.text(f, 6 * f.width(), y, addr);
    }
    if (s.ipv4.empty()) c.text(f, 0, ROW0 + ROW_STEP, "no IPv4 address");
    c.text(f, 0, ROW0 + 5 * ROW_STEP, "USERS " + std::to_string(s.users));
}

}   // namespace

void draw_page(Canvas& c, const Font& f, int page, const DashData& d) {
    static const char* titles[PAGES] = {"ENV", "SYS", "NET"};
    c.clear();
    header(c, f, titles[page], page, d.clock);
    if (page == 0) env_page(c, f, d);
    else if (page == 1) sys_page(c, f, d);
    else net_page(c, f, d);
}

}   // namespace opiz13
