#pragma once
#include "IoHomeFrame.h"

// Execute with FPI1 values in ascending index order, empty FPI2 and a
// two-byte rolling sequence. IoHomeFrame keeps the MAC outside data[].
struct IoHomeOneWayParameters
{
    uint16_t main = 0;
    uint16_t values[8]{};
    uint8_t present = 0;

    static bool decode(const IoHomeFrame &frame, IoHomeOneWayParameters &out)
    {
        if (!(frame.ctrlByte0 & IOHC_CTRL0_MODE_1W) || !frame.hasHmac ||
            frame.commandId != IoHomeCommand::Execute ||
            frame.dataLen < 8 || frame.dataLen > sizeof(frame.data))
            return false;

        IoHomeOneWayParameters parameters;
        parameters.main = uint16_t(frame.data[2]) << 8 | frame.data[3];
        parameters.present = frame.data[4];
        size_t cursor = 5;
        const size_t secondBitmap = frame.dataLen - 3U;
        for (uint8_t index = 0; index < 8; ++index)
        {
            if (!(parameters.present & (0x80U >> index))) continue;
            if (cursor + 2U > secondBitmap) return false;
            parameters.values[index] = uint16_t(frame.data[cursor]) << 8 | frame.data[cursor + 1U];
            cursor += 2U;
        }
        if (cursor != secondBitmap || frame.data[cursor] != 0)
            return false;
        out = parameters;
        return true;
    }
};
