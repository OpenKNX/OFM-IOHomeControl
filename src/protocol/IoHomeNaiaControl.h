#pragma once
#include <cstdint>

namespace IoHomeNaiaControl {
enum class Request : uint8_t { StartOverride, CancelOverride, Mode };
enum class Status : uint8_t { Idle, Pending, Verified, Refused, Unverified };
enum class Phase : uint8_t {
    Mode, Period, Zones, Mask, TargetWrite, DurationWrite, RecheckMode, RecheckPeriod, RecheckZones, RecheckMask,
    MaskWrite, MaskRead, TargetRead, MinutesRead, PeriodRead, ModeWrite, ModeRead
};

inline bool scheduled(int32_t mode) { return mode >= 3 && mode <= 5; }
inline bool allowedMode(uint8_t mode) { return mode == 1 || mode == 3 || mode == 7; }

inline uint8_t writeValue(Phase phase, uint16_t tenths, uint8_t duration, uint8_t mode, bool cancel,
                          uint16_t &offset, uint8_t (&payload)[2])
{
    switch (phase) {
    case Phase::TargetWrite:
        if (tenths < 50 || tenths > 350 || tenths % 5) return 0;
        offset = 0x010A;
        payload[0] = tenths >> 8U;
        payload[1] = tenths & 0xFF;
        return 2;
    case Phase::DurationWrite:
        if (!duration || duration > 24) return 0;
        offset = 0x011B;
        payload[0] = 0;
        payload[1] = duration;
        return 2;
    case Phase::MaskWrite:
        offset = 0x02DD;
        payload[0] = 0;
        payload[1] = cancel ? 0 : 1;
        return 2;
    case Phase::ModeWrite:
        if (!allowedMode(mode)) return 0;
        offset = 0x002F;
        payload[0] = mode;
        return 1;
    default: return 0;
    }
}

inline uint16_t readOffset(Phase phase)
{
    switch (phase) {
    case Phase::Mode: case Phase::RecheckMode: case Phase::ModeRead: return 0x002F;
    case Phase::Zones: case Phase::RecheckZones: return 0x0007;
    case Phase::Mask: case Phase::RecheckMask: case Phase::MaskRead: return 0x02DD;
    case Phase::TargetRead: return 0x00F1;
    case Phase::MinutesRead: return 0x012C;
    case Phase::Period: case Phase::RecheckPeriod: case Phase::PeriodRead: return 0x0063;
    default: return 0;
    }
}
}
