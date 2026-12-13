#pragma once
#include <cstdint>

struct IoHomeAttemptPlan
{
    static constexpr uint8_t hardCap = 9;

    // Initial planning bounds from laberning/home_io_control ADR 0149.
    // OpenKNX driver timing still requires measurement under load.
    struct RadioCost { uint8_t channelCheckMs; uint8_t txSetupMs; };
    static constexpr RadioCost sx1276{16, 7};
    static constexpr RadioCost sx1262{17, 10};

    uint32_t requestAirMs;
    uint32_t firstWindowMs;
    uint32_t authAirMs;
    uint32_t finalWindowMs;
    RadioCost radio;

    bool fits(uint32_t elapsed, uint32_t budget, bool needsChannelCheck) const
    {
        const uint64_t needed = uint64_t(requestAirMs) + firstWindowMs + authAirMs +
                                finalWindowMs + 2U * radio.txSetupMs +
                                (needsChannelCheck ? radio.channelCheckMs : 0U);
        return elapsed <= budget && needed <= uint64_t(budget - elapsed);
    }
};
