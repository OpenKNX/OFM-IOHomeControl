#pragma once
#include <cstdint>

namespace IoHomeApplianceReadings {
enum class Model : uint8_t { Off, Malicio, Calypso, Split, Alfea, Naia };
enum Field : uint8_t {
    Water, Top, Air, Evaporator, AvailableLitres, CapacityLitres, HeatSource, PumpHours,
    ElementHours, CycleSetting, FaultTuple, Room, Target, Comfort, Eco, OverrideMinutes,
    OverrideMask, HeatingMode, HeatingPeriod, ZoneCount, FieldCount
};
static_assert(FieldCount <= 32);

struct Read {
    uint16_t offset;
    Field field;
};

inline Read readAt(Model model, uint8_t index)
{
    static constexpr Read malicio[] = {{0x17, Water}, {0x45, Top}, {1, AvailableLitres},
        {2, FaultTuple}, {3, PumpHours}, {0x0C, CycleSetting}, {0x47, Target}};
    static constexpr Read calypso[] = {{0x17, Water}, {0x1A, Air}, {0x1B, Evaporator},
        {8, CapacityLitres}, {0x21, HeatSource}, {3, PumpHours}, {0x0C, CycleSetting}};
    static constexpr Read split[] = {{0x17, Water}, {0x18, Top}, {0x1A, Air},
        {8, CapacityLitres}, {0x21, HeatSource}, {3, PumpHours}, {0x0C, CycleSetting}};
    static constexpr Read alfea[] = {{0x18A, Room}, {0x104, Target}, {0x101, Comfort}, {0x102, Eco}};
    static constexpr Read naia[] = {{0x18A, Room}, {0x00F1, Target}, {0x101, Comfort},
        {0x102, Eco}, {0x012C, OverrideMinutes}, {0x02DD, OverrideMask}, {0x002F, HeatingMode},
        {0x0063, HeatingPeriod}, {0x0007, ZoneCount}};
    const auto select = [index](const auto &reads) -> Read {
        return index < sizeof(reads) / sizeof(reads[0]) ? reads[index] : Read{0, FieldCount};
    };
    switch (model) {
    case Model::Malicio: return select(malicio);
    case Model::Calypso: return select(calypso);
    case Model::Split: return select(split);
    case Model::Alfea: return select(alfea);
    case Model::Naia: return select(naia);
    default: return {0, FieldCount};
    }
}

inline bool objectModel(Model model) { return model == Model::Alfea || model == Model::Naia; }
inline bool temperature(Field field)
{
    return field <= Evaporator || (field >= Room && field <= Eco);
}
inline bool byteValue(Field field)
{
    return field == HeatSource || field == CycleSetting || field == HeatingMode ||
        field == HeatingPeriod || field == ZoneCount;
}
}
