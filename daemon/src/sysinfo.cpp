// SPDX-License-Identifier: MIT

#include "sysinfo.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>
#include <utmp.h>

#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace opiz13 {

namespace {

std::optional<double> hottest_zone() {
    std::optional<double> best;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/sys/class/thermal", ec)) {
        if (e.path().filename().string().rfind("thermal_zone", 0) != 0) continue;
        std::ifstream f(e.path() / "temp");
        long mc;
        if (f >> mc && (!best || mc / 1000.0 > *best)) best = mc / 1000.0;
    }
    return best;
}

int count_users() {
    int n = 0;
    setutent();
    while (const utmp* u = getutent())
        if (u->ut_type == USER_PROCESS) ++n;
    endutent();
    return n;
}

}   // namespace

SysInfo read_sysinfo() {
    SysInfo s;
    s.cpu_temp_c = hottest_zone();

    std::ifstream("/proc/loadavg") >> s.load[0] >> s.load[1] >> s.load[2];

    double up = 0;
    std::ifstream("/proc/uptime") >> up;
    s.uptime_s = static_cast<long>(up);

    // MemAvailable is what the kernel can give out without swapping.
    std::ifstream mem("/proc/meminfo");
    std::string key;
    long kb = 0, total = 0, avail = 0;
    std::string unit;
    while (mem >> key >> kb >> unit) {
        if (key == "MemTotal:") total = kb;
        if (key == "MemAvailable:") avail = kb;
    }
    s.mem_total_mb = total / 1024;
    s.mem_used_mb = (total - avail) / 1024;

    char host[64] = {};
    gethostname(host, sizeof host - 1);
    s.hostname = host;

    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) == 0) {
        for (ifaddrs* i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
            if (i->ifa_flags & IFF_LOOPBACK) continue;
            char a[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, a, sizeof a);
            s.ipv4.emplace_back(i->ifa_name, a);
        }
        freeifaddrs(ifs);   // the list head, not a cursor (see labs/archaeology)
    }

    s.users = count_users();
    return s;
}

}   // namespace opiz13
