#pragma once
#include <cstdint>

// Read-only Atlantic Naia entries from laberning/home_io_control#281 and
// #314. A marker mismatch, stopped target or unrecognized size is unavailable.
namespace IoHomeNaiaRead {
enum class Unit : uint8_t { TenthsCelsius, KWh, Mode, Period, ErrorCode, ZoneCount, ZoneMask, Switch, RawPower, Minutes };
struct Reading { int32_t value; Unit unit; };

inline uint16_t valueLength(uint16_t offset)
{
    switch (offset) {
        case 0x001D: case 0x001F: case 0x012C: return 5;
        case 0x01A6: return 193;
        case 0x01A7: case 0x01A8: return 13;
        case 0x0007: case 0x002F: case 0x005C: case 0x0063: case 0x0101:
        case 0x0102: case 0x0104: case 0x013D: case 0x01BC: case 0x01DD:
            return 2;
        case 0x0022: case 0x0024: case 0x0026: case 0x0089: case 0x009A:
        case 0x00F1: case 0x010A: case 0x018A: case 0x02DA: case 0x02DD:
            return 3;
        default: return 0;
    }
}

inline bool gasCounter(uint16_t offset)
{
    return offset == 0x0022 || offset == 0x0024 || offset == 0x0026;
}

inline bool zoneNames(uint16_t offset) { return offset >= 0x01A6 && offset <= 0x01A8; }

inline bool zoneName(uint16_t offset, const uint8_t *data, uint16_t length,
                     uint8_t index, char (&out)[13])
{
    if (!data || !zoneNames(offset) || length != valueLength(offset) || data[0] != 0x80 ||
        index >= (offset == 0x01A6 ? 16 : 1)) return false;
    const auto *name = data + 1U + index * 12U;
    for (uint8_t i = 0; i < 12; ++i)
        if (name[i] < 0x20 || name[i] > 0x7E) return false;
    uint8_t size = 12;
    while (size && name[size - 1] == ' ') --size;
    for (uint8_t i = 0; i < size; ++i) out[i] = name[i];
    out[size] = '\0';
    return true;
}

inline bool decode(uint16_t offset, const uint8_t *data, uint16_t length, Reading &out)
{
    if (!data || !length || length != valueLength(offset) || data[0] != 0x80 || zoneNames(offset))
        return false;
    const uint16_t raw = length == 3 ? uint16_t(data[1]) << 8 | data[2] : data[1];
    if (gasCounter(offset)) {
        out = {raw, Unit::KWh};
        return true;
    }
    switch (offset) {
        case 0x001D: case 0x001F:
            out = {data[1], Unit::RawPower};
            return true;
        case 0x012C: {
            const uint32_t minutes = uint32_t(data[1]) << 24U | uint32_t(data[2]) << 16U |
                                     uint32_t(data[3]) << 8U | data[4];
            if (minutes > 24U * 60U) return false;
            out = {int32_t(minutes), Unit::Minutes};
            return true;
        }
        case 0x0007:
            if (raw == 0 || raw > 16) return false;
            out = {raw, Unit::ZoneCount};
            return true;
        case 0x002F: case 0x005C: out = {raw, Unit::Mode}; return true;
        case 0x0063: out = {raw, Unit::Period}; return true;
        case 0x02DA: out = {raw, Unit::ErrorCode}; return true;
        case 0x02DD: out = {raw, Unit::ZoneMask}; return true;
        case 0x0101: case 0x0102:
            if (raw < 30 || raw > 65) return false;
            out = {raw * 10, Unit::TenthsCelsius};
            return true;
        case 0x013D: case 0x01BC: case 0x01DD:
            if (raw > 1) return false;
            out = {raw, Unit::Switch};
            return true;
        case 0x0104:
            if (raw == 0 || raw > 100) return false;
            out = {raw * 10, Unit::TenthsCelsius};
            return true;
        default: {
            const int32_t tenths = raw < 0x8000 ? int32_t(raw) : int32_t(raw) - 0x10000;
            if (offset != 0x018A && (tenths < 50 || tenths > 350)) return false;
            if (offset == 0x018A && (tenths < -400 || tenths > 850)) return false;
            out = {tenths, Unit::TenthsCelsius};
            return true;
        }
    }
}

inline const char *unitName(Unit unit)
{
    switch (unit) {
        case Unit::TenthsCelsius: return "tenths_C";
        case Unit::KWh: return "kWh";
        case Unit::Mode: return "mode";
        case Unit::Period: return "period";
        case Unit::ErrorCode: return "error_code";
        case Unit::ZoneCount: return "zones";
        case Unit::ZoneMask: return "zone_mask";
        case Unit::Switch: return "switch";
        case Unit::RawPower: return "raw_nominal_power";
        case Unit::Minutes: return "minutes";
    }
    return "unknown";
}
}
