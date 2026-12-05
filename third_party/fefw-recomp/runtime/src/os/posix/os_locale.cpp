// SPDX-License-Identifier: GPL-3.0-or-later
// Linux backend: region and locale. The time zone rule for a year, UTC -> local conversion, local time, the UI
// language and the DMI strings.
#include "os_posix.h"

#include <fcntl.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace nxrt::os {
namespace {

constexpr int64_t kSecondsPerDay = 86400;

// UTC seconds of January 1 and July 1 of `year`.
time_t jan1(int year) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = 0;
    tm.tm_mday = 1;
    return timegm(&tm);
}
time_t jul1(int year) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = 6;
    tm.tm_mday = 1;
    return timegm(&tm);
}

// The UTC offset in seconds of the local rule at UTC time `t`, and whether daylight time is on then.
int offset_at(time_t t, bool* is_dst) {
    std::tm lt{};
    if (!localtime_r(&t, &lt)) {
        if (is_dst) *is_dst = false;
        return 0;
    }
    if (is_dst) *is_dst = lt.tm_isdst > 0;
    return int(lt.tm_gmtoff);
}

}  // namespace

bool time_zone_rule(int year, TzRule* out) {
    if (!out) return false;
    *out = TzRule();
    tzset();   // reads TZ / /etc/localtime once per the process
    // The zone's name: the IANA name behind /etc/localtime when it is a link into zoneinfo.
    char buf[512];
    const ssize_t n = readlink("/etc/localtime", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        std::string link(buf);
        const size_t zi = link.find("zoneinfo/");
        if (zi != std::string::npos) out->name = link.substr(zi + 9);
    }
    if (out->name.empty() && tzname[0] && *tzname[0]) out->name = tzname[0];
    if (out->name.empty()) out->name = "UTC";

    // Standard and daylight offsets from the rule at mid-winter and mid-summer (which is which depends on the
    // hemisphere: the daylight offset is the one that is further from its standard time).
    bool jan_dst = false, jul_dst = false;
    const int jan_off = offset_at(jan1(year), &jan_dst);
    const int jul_off = offset_at(jul1(year), &jul_dst);
    const int std_off = jan_dst ? jul_off : jan_off;
    const int dst_off = jan_dst ? jan_off : jul_off;
    const bool has_dst = jan_dst || jul_dst || dst_off != std_off;
    out->has_daylight = has_dst;
    out->bias_minutes = -std_off / 60;
    out->daylight_bias_minutes = has_dst ? -(dst_off - std_off) / 60 : 0;

    // The transition times in the Windows layout. The northern rules start in March / April and end in
    // September / November; the southern ones are the other way round. Which one applies is read from the
    // rule itself: the month in which the offset changes.
    int dl_month = 3, dl_week = 2, dl_dow = 0, dl_hour = 2;
    int st_month = 11, st_week = 1, st_dow = 0, st_hour = 2;
    if (has_dst) {
        // Scan the year's days for the two changes (a rule changes at most a few times a year).
        time_t prev = jan1(year);
        bool prev_dst = jan_dst;
        int first_month = 0, second_month = 0;
        for (int day = 0; day < 366; ++day) {
            const time_t t = prev + kSecondsPerDay;
            bool d = false;
            offset_at(t, &d);
            if (d != prev_dst) {
                std::tm lt{};
                localtime_r(&t, &lt);
                if (!first_month) first_month = lt.tm_mon + 1;
                else if (!second_month) second_month = lt.tm_mon + 1;
                prev_dst = d;
            }
            prev = t;
        }
        if (first_month && second_month) {
            // northern: daylight starts in the first month; southern: it ends there
            const bool northern = first_month < 7;
            dl_month = northern ? first_month : second_month;
            st_month = northern ? second_month : first_month;
            dl_week = dl_month == 3 ? 5 : 2;     // last Sunday of March (EU) / second Sunday (US)
            st_week = st_month == 10 ? 5 : 1;    // last Sunday of October (EU) / first Sunday (US)
            dl_hour = 2;
            st_hour = 2;
            if (dl_month == 3) dl_hour = 1;      // 01:00 UTC is the EU rule; the local hour follows the offset
            if (st_month == 10) st_hour = 1;
        }
    }
    out->dl_month = dl_month;
    out->dl_week = dl_week;
    out->dl_dow = dl_dow;
    out->dl_hour = dl_hour;
    out->st_month = st_month;
    out->st_week = st_week;
    out->st_dow = st_dow;
    out->st_hour = st_hour;
    return true;
}

bool filetime_utc_to_local(uint64_t utc_100ns, uint64_t* local_100ns) {
    if (!local_100ns) return false;
    // UTC -> seconds since the epoch -> local seconds (the same instant, written in the local rule) -> filetime.
    const uint64_t unix_ns = (utc_100ns - posix_detail::kUnixEpochFiletime) * 100;
    time_t t = time_t(unix_ns / 1000000000ull);
    std::tm lt{};
    if (!localtime_r(&t, &lt)) {
        *local_100ns = utc_100ns;
        return false;
    }
    const int64_t local = int64_t(timegm(&lt)) * 10000000ll + int64_t(unix_ns % 10000000ull);
    *local_100ns = uint64_t(local) + posix_detail::kUnixEpochFiletime;
    return true;
}

void local_time(int* year, int* month, int* day, int* hour, int* minute, int* second, int* millisecond) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm lt{};
    localtime_r(&ts.tv_sec, &lt);
    if (year) *year = lt.tm_year + 1900;
    if (month) *month = lt.tm_mon + 1;
    if (day) *day = lt.tm_mday;
    if (hour) *hour = lt.tm_hour;
    if (minute) *minute = lt.tm_min;
    if (second) *second = lt.tm_sec;
    if (millisecond) *millisecond = int(ts.tv_nsec / 1000000);
}

uint16_t user_ui_language() {
    // The Win32 LANGID of the desktop language, from the POSIX locale (LC_ALL, then LC_MESSAGES, then LANG).
    const char* loc = std::getenv("LC_ALL");
    if (!loc || !*loc) loc = std::getenv("LC_MESSAGES");
    if (!loc || !*loc) loc = std::getenv("LANG");
    if (!loc || !*loc) loc = "en_US.UTF-8";
    std::string s(loc);
    std::string lang, terr;
    const size_t under = s.find('_');
    const size_t dot = s.find('.');
    if (under != std::string::npos) {
        lang = s.substr(0, under);
        const size_t end = dot != std::string::npos ? dot : s.size();
        terr = s.substr(under + 1, end - under - 1);
    } else {
        lang = s.substr(0, dot != std::string::npos ? dot : s.size());
    }
    for (char& c : lang) c = char(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : terr) c = char(std::toupper(static_cast<unsigned char>(c)));
    // LANGID = SUBLANG << 10 | LANG (Win32 values).
    const std::string key = lang + "_" + terr;
    if (lang == "en") return terr == "GB" || terr == "AU" || terr == "NZ" || terr == "IE" ? 0x0809 : 0x0409;
    if (lang == "ja") return 0x0411;
    if (lang == "fr") return terr == "CA" ? 0x0c0c : 0x040c;
    if (lang == "de") return 0x0407;
    if (lang == "it") return 0x0410;
    if (lang == "es") return terr == "MX" ? 0x080a : 0x0c0a;
    if (lang == "ko") return 0x0412;
    if (lang == "zh") return terr == "CN" || terr == "SG" ? 0x0804 : 0x0404;
    if (lang == "nl") return 0x0413;
    if (lang == "pt") return terr == "BR" ? 0x0416 : 0x0816;
    if (lang == "ru") return 0x0419;
    if (lang == "zh_TW" || key == "zh_TW") return 0x0404;
    (void)key;
    return 0x0409;
}

std::string bios_string(const char* value) {
    if (!value) return std::string();
    // HKLM\HARDWARE\DESCRIPTION\System\BIOS values -> the DMI files the kernel exposes.
    const char* file = nullptr;
    if (!std::strcmp(value, "SystemManufacturer")) file = "sys_vendor";
    else if (!std::strcmp(value, "SystemProductName")) file = "product_name";
    else if (!std::strcmp(value, "BIOSVersion")) file = "bios_version";
    else if (!std::strcmp(value, "BaseBoardProduct")) file = "board_name";
    else if (!std::strcmp(value, "SystemFamily")) file = "product_family";
    else if (!std::strcmp(value, "BIOSReleaseDate")) file = "bios_date";
    if (!file) return std::string();
    char path[128];
    std::snprintf(path, sizeof path, "/sys/class/dmi/id/%s", file);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::string();
    char buf[256] = {};
    ssize_t n;
    do {
        n = read(fd, buf, sizeof buf - 1);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return std::string();
    buf[n] = 0;
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

}  // namespace nxrt::os
