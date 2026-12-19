#pragma once
#include "IoHomeObjectTransfer.h"

namespace IoHomeAlfeaRead {
constexpr uint16_t HeatingEnergy = 0x0023;
constexpr uint16_t HotWaterEnergy = 0x0025;
constexpr uint16_t OutdoorTemperature = 0x019B;

constexpr uint16_t ZoneTemperature = 0x018A;
constexpr uint16_t ZoneHeatingTarget = 0x00F1;
constexpr uint16_t HotWaterComfort = 0x0101;
constexpr uint16_t HotWaterEco = 0x0102;
constexpr uint16_t HotWaterTarget = 0x0104;

constexpr uint16_t Zone2Temperature = 0x018B;
constexpr uint16_t Zone2HeatingTarget = 0x00F2;
inline bool secondZone(uint16_t offset) {
    return offset == Zone2Temperature || offset == Zone2HeatingTarget;
}

inline uint16_t valueLength(uint16_t offset)
{
    switch (offset)
    {
        case HotWaterComfort: case HotWaterEco: case HotWaterTarget: return 2;
        case HeatingEnergy:
        case HotWaterEnergy:
        case OutdoorTemperature:
        case ZoneTemperature:
        case Zone2Temperature:
        case ZoneHeatingTarget:
        case Zone2HeatingTarget: return 3;
        default: return 0;
    }
}

enum class Unit : uint8_t { KWh, TenthsCelsius };
struct Reading {
    int32_t value;
    Unit unit;
};

// Read-only class 0x0C recipe. The caller owns scheduling and peer correlation.
inline bool open(IoHomeObjectTransfer &transfer, uint32_t peer, uint32_t token,
                 uint16_t offset, bool prepare, uint32_t now, uint32_t budget)
{
    const uint16_t length = valueLength(offset);
    if (!length)
        return false;
    return transfer.begin(IoHomeObjectTransfer::Direction::Read, peer, token,
                          0x0C, prepare ? 0x1001 : 0x1002, offset, prepare ? 0 : length,
                          now, budget, 0x08, 0, true);
}

inline bool decode(uint16_t offset, const uint8_t *data, uint16_t length, Reading &out)
{
    if (!data || length == 0 || length != valueLength(offset) || data[0] != 0x80)
        return false;
    if (offset == HotWaterComfort || offset == HotWaterEco || offset == HotWaterTarget)
    {
        if (!data[1] || (offset != HotWaterTarget && (data[1] < 30 || data[1] > 65)))
            return false;
        out = {int32_t(data[1]) * 10, Unit::TenthsCelsius};
        return true;
    }

    const uint16_t raw = uint16_t(data[1]) << 8 | data[2];
    if (offset == HeatingEnergy || offset == HotWaterEnergy)
        out = {raw, Unit::KWh};
    else
    {
        const int32_t temperature = raw < 0x8000 ? int32_t(raw) : int32_t(raw) - 0x10000;
        if ((offset == ZoneHeatingTarget || offset == Zone2HeatingTarget) &&
            (temperature < 50 || temperature > 350))
            return false;
        out = {temperature, Unit::TenthsCelsius};
    }
    return true;
}
}
