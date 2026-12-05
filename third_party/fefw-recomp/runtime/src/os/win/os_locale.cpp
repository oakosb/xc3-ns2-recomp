// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend: region and locale. The time zone rule for a year, UTC -> local conversion, local time,
// the UI language and the BIOS strings (the registry).
#include "os_win.h"

#include <cstring>
#include <string>

namespace nxrt::os {
namespace {

void systemtime_to_rule_fields(const SYSTEMTIME& st, int* month, int* week, int* dow, int* hour) {
    *month = st.wMonth;
    *week = st.wDay;        // 1..5, 5 = the last week of the month
    *dow = st.wDayOfWeek;   // 0 = Sunday
    *hour = st.wHour;
}

}  // namespace

bool time_zone_rule(int year, TzRule* out) {
    if (!out) return false;
    *out = TzRule();
    DYNAMIC_TIME_ZONE_INFORMATION dtzi{};
    if (GetDynamicTimeZoneInformation(&dtzi) == TIME_ZONE_ID_INVALID) return false;
    out->name = narrow(std::wstring(dtzi.TimeZoneKeyName));
    TIME_ZONE_INFORMATION tzi{};
    if (!GetTimeZoneInformationForYear(WORD(year), &dtzi, &tzi)) return false;
    out->bias_minutes = tzi.Bias;
    out->has_daylight = tzi.DaylightDate.wMonth != 0 && tzi.StandardDate.wMonth != 0;
    // UTC = local + bias; the daylight bias is added on top while daylight time is on.
    out->daylight_bias_minutes = out->has_daylight ? tzi.DaylightBias : 0;
    if (out->has_daylight) {
        systemtime_to_rule_fields(tzi.DaylightDate, &out->dl_month, &out->dl_week, &out->dl_dow, &out->dl_hour);
        systemtime_to_rule_fields(tzi.StandardDate, &out->st_month, &out->st_week, &out->st_dow, &out->st_hour);
    }
    return true;
}

bool filetime_utc_to_local(uint64_t utc_100ns, uint64_t* local_100ns) {
    if (!local_100ns) return false;
    FILETIME utc{}, local{};
    utc.dwLowDateTime = DWORD(utc_100ns & 0xFFFFFFFFu);
    utc.dwHighDateTime = DWORD(utc_100ns >> 32);
    SYSTEMTIME st{}, lt{};
    if (!FileTimeToSystemTime(&utc, &st)) return false;
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &st, &lt)) return false;
    if (!SystemTimeToFileTime(&lt, &local)) return false;
    *local_100ns = (uint64_t(local.dwHighDateTime) << 32) | local.dwLowDateTime;
    return true;
}

void local_time(int* year, int* month, int* day, int* hour, int* minute, int* second, int* millisecond) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    if (year) *year = st.wYear;
    if (month) *month = st.wMonth;
    if (day) *day = st.wDay;
    if (hour) *hour = st.wHour;
    if (minute) *minute = st.wMinute;
    if (second) *second = st.wSecond;
    if (millisecond) *millisecond = st.wMilliseconds;
}

uint16_t user_ui_language() {
    const LANGID id = GetUserDefaultUILanguage();
    return id ? id : 0x0409;
}

std::string bios_string(const char* value) {
    if (!value) return std::string();
    char buf[256] = {};
    DWORD n = sizeof buf;
    const LSTATUS rc = RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", value, RRF_RT_REG_SZ, nullptr, buf, &n);
    if (rc != ERROR_SUCCESS) return std::string();
    return std::string(buf);
}

}  // namespace nxrt::os
