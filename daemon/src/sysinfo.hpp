// SPDX-License-Identifier: MIT
//
// System figures for the dashboard, from /proc and /sys.

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace opiz13 {

struct SysInfo {
    std::optional<double> cpu_temp_c;     // hottest thermal zone
    double load[3] = {0, 0, 0};
    long mem_total_mb = 0, mem_used_mb = 0;
    long uptime_s = 0;
    std::string hostname;
    std::vector<std::pair<std::string, std::string>> ipv4;   // interface, address
    int users = 0;                        // distinct logged-in users (logind)
    std::vector<int> fan_pct;             // opiz13-fan speeds, 0-100; empty without the driver
};

SysInfo read_sysinfo();

}   // namespace opiz13
