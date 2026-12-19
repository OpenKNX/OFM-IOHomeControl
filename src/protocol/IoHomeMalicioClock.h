#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>

namespace IoHomeMalicioClock {
struct CivilTime {
    uint16_t year = 0;
    uint8_t month = 0, day = 0, hour = 0, minute = 0, second = 0;
};

inline bool leapYear(uint16_t year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }

inline uint8_t daysInMonth(uint16_t year, uint8_t month)
{
    constexpr uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) return 0;
    return days[month - 1] + (month == 2 && leapYear(year) ? 1 : 0);
}

inline bool valid(const CivilTime &time)
{
    return time.year >= 2000 && time.year <= 2099 && time.day >= 1 &&
        time.day <= daysInMonth(time.year, time.month) && time.hour < 24 && time.minute < 60 && time.second < 60;
}

// January 1, 2000 was Saturday. The heater counts weekdays from Monday.
inline uint32_t daysSince2000(const CivilTime &time)
{
    const uint32_t years = time.year - 2000;
    uint32_t days = years * 365 + (years + 3) / 4;
    for (uint8_t month = 1; month < time.month; ++month) days += daysInMonth(time.year, month);
    return days + time.day - 1;
}

inline uint32_t civilSeconds(const CivilTime &time)
{
    return daysSince2000(time) * 86400U + time.hour * 3600U + time.minute * 60U + time.second;
}

inline bool encode(const CivilTime &time, uint8_t reg, uint8_t (&out)[12])
{
    if (!valid(time) || (reg != 0x0F && reg != 0x62 && reg != 0x63)) return false;
    out[0] = 0x0C; out[1] = 0x61; out[2] = 0; out[3] = reg;
    out[4] = time.second; out[5] = time.minute; out[6] = time.hour; out[7] = time.day;
    out[8] = (daysSince2000(time) + 5U) % 7U;
    out[9] = time.month; out[10] = time.year & 0xFFU; out[11] = time.year >> 8U;
    return true;
}

inline bool decode(const uint8_t *data, size_t length, CivilTime &out, bool allowMissingWeekday = false)
{
    if (!data || length != 8) return false;
    const CivilTime time{uint16_t(uint16_t(data[7]) << 8U | data[6]), data[5], data[3], data[2], data[1], data[0]};
    if (!valid(time) || (data[4] != (daysSince2000(time) + 5U) % 7U &&
                         !(allowMissingWeekday && data[4] == 0xFF))) return false;
    out = time;
    return true;
}

inline bool parseHour(const char *text, CivilTime &out)
{
    if (!text || std::strlen(text) != 16 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        std::strcmp(text + 13, ":00") != 0) return false;
    for (unsigned index : {0U, 1U, 2U, 3U, 5U, 6U, 8U, 9U, 11U, 12U})
        if (text[index] < '0' || text[index] > '9') return false;
    const auto two = [text](unsigned index) -> uint8_t { return (text[index] - '0') * 10U + text[index + 1] - '0'; };
    const CivilTime time{uint16_t(two(0) * 100U + two(2)), two(5), two(8), two(11), 0, 0};
    if (!valid(time)) return false;
    out = time;
    return true;
}

// A wall time skipped or repeated by the configured timezone cannot safely
// identify a unique start or end on a heater that has no timezone field.
inline bool localEpoch(const CivilTime &time, std::time_t &epoch)
{
    const char *timezone = std::getenv("TZ");
    if (!timezone || !*timezone || !valid(time)) return false;
    bool found = false;
    for (int dst = 0; dst <= 1; ++dst)
    {
        std::tm input{};
        input.tm_year = time.year - 1900; input.tm_mon = time.month - 1; input.tm_mday = time.day;
        input.tm_hour = time.hour; input.tm_min = time.minute; input.tm_sec = time.second; input.tm_isdst = dst;
        const auto candidate = std::mktime(&input);
        std::tm checked{};
        if (candidate == std::time_t(-1) || !localtime_r(&candidate, &checked) ||
            checked.tm_year != time.year - 1900 || checked.tm_mon != time.month - 1 || checked.tm_mday != time.day ||
            checked.tm_hour != time.hour || checked.tm_min != time.minute || checked.tm_sec != time.second) continue;
        if (found && candidate != epoch) return false;
        epoch = candidate;
        found = true;
    }
    return found;
}

inline bool inSync(const CivilTime &device, const CivilTime &local)
{
    if (!valid(device) || !valid(local)) return false;
    const auto difference = int64_t(civilSeconds(device)) - int64_t(civilSeconds(local));
    return difference >= -60 && difference <= 60;
}

inline bool validWindow(const CivilTime &start, const CivilTime &end, const CivilTime &now)
{
    std::time_t first = 0, last = 0, present = 0;
    return !start.minute && !start.second && !end.minute && !end.second &&
        localEpoch(start, first) && localEpoch(end, last) && localEpoch(now, present) && present < first && first < last;
}

inline bool dateMatches(const uint8_t *data, size_t length, const CivilTime &expected)
{
    CivilTime received;
    return decode(data, length, received) && valid(expected) && civilSeconds(received) == civilSeconds(expected);
}

enum class Ack : uint8_t { None, RegisterOnly, MatchingClock };
inline Ack ack(const uint8_t *data, size_t length, const uint8_t (&request)[12])
{
    if (!data || length < 4 || data[0] != 0x0C || data[1] != 0x61 || data[2] != request[2] || data[3] != request[3] || request[3] != 0x0F)
        return Ack::None;
    if (length == 4) return Ack::RegisterOnly;
    CivilTime received, sent;
    if (!decode(data + 4, length - 4, received) || !decode(request + 4, 8, sent)) return Ack::None;
    const auto difference = int64_t(civilSeconds(received)) - int64_t(civilSeconds(sent));
    return difference >= -10 && difference <= 10 ? Ack::MatchingClock : Ack::None;
}

inline uint32_t nextSyncDelay(Ack proof, uint8_t &misses)
{
    constexpr uint32_t hour = 3600000, nextPoll = 300000;
    if (proof != Ack::None) { misses = 0; return hour; }
    if (misses < 3) ++misses;
    return misses >= 3 ? hour : nextPoll;
}

}
