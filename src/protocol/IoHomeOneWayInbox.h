#pragma once
#include "IoHomeForeignActivity.h"
#include "IoHomeOneWayMode.h"
#include "IoHomeOneWayParameters.h"
#include <cstring>

// Physical copies, distinct wire commands and actionable Execute sequences
// are observations. A button gesture or motor outcome cannot be reconstructed
// reliably from them alone.
struct IoHomeOneWayInbox {
    struct Entry {IoHomeFrame frame;uint32_t receivedMs=0;int16_t rssi=0;uint8_t frequency=0;};
    struct Seen {
        uint32_t source=0, receivedMs=0, signature=0;
        uint16_t sequence=0;
        bool actionable=false, valid=false;
        uint8_t authenticator[IOHC_HMAC_SIZE]{};
    };
    Entry entries[4]{};
    Seen seen[8]{};
    uint8_t head=0,count=0,nextSeen=0;
    uint32_t physical=0,commands=0,logical=0,duplicates=0,dropped=0;

    static bool veluxPrivateOpen(const IoHomeFrame &frame) {
        return validBody(frame) && frame.commandId == IoHomeCommand::WritePrivate &&
               frame.getDestNodeId() == 0x00003F && frame.dataLen == 5 &&
               frame.data[0] == 0x01 && frame.data[1] == 0x0E && frame.data[2] == 0x03;
    }

    // Signed detent count, or zero for any other ACTIVATE_MODE shape.
    static int16_t lightWheelStep(const IoHomeFrame &frame) {
        if (!validBody(frame) || frame.commandId != IoHomeCommand::ActivateMode ||
            frame.getDestNodeId() != 0x00003F || frame.dataLen != 7 ||
            frame.data[0] != 0x01 || frame.data[1] != 0x43)
            return 0;
        const int16_t detents = int16_t(frame.data[3]) + 1;
        return frame.data[2] == 0x11 ? detents : frame.data[2] == 0x10 ? -detents : 0;
    }

    static bool amyTemperatureReport(const IoHomeFrame &frame) {
        return validBody(frame) && frame.commandId == IoHomeCommand(0x80) &&
               frame.dataLen == 8 && frame.data[0] == 0xD1 && frame.data[1] == 0x7F &&
               frame.data[2] == 0x01 && frame.data[3] == 0x0F;
    }

    enum class ExteriorBlindAction : uint8_t { None, Stop, AbsoluteTilt, RelativeTilt };
    static ExteriorBlindAction exteriorBlindAction(const IoHomeFrame &frame) {
        // Current main position with FP3 only and no second parameter block.
        // Leave mixed parameter frames on the existing path.
        IoHomeOneWayParameters parameters;
        if (frame.getDestNodeId() != 0x00003F ||
            !IoHomeOneWayParameters::decode(frame, parameters) ||
            parameters.main != 0xD200 || parameters.present != 0x20)
            return ExteriorBlindAction::None;
        const uint16_t tilt = parameters.values[2];
        if (tilt == 0xD200) return ExteriorBlindAction::Stop;
        if (tilt <= 0xC800) return ExteriorBlindAction::AbsoluteTilt;
        if (tilt >= 0xC900 && tilt <= 0xD0D0) return ExteriorBlindAction::RelativeTilt;
        return ExteriorBlindAction::None;
    }

    static bool requiresLinkedProof(const IoHomeFrame &frame) {
        return veluxPrivateOpen(frame) || lightWheelStep(frame) != 0 ||
               exteriorBlindAction(frame) != ExteriorBlindAction::None;
    }

    static bool accepts(const IoHomeFrame &frame) {
        return validBody(frame) && (ioHomeForeignKind(frame) == IoHomeForeignKind::Write ||
            ioHomeDecodeOneWayMode(frame).mode!=IoHomeOneWayMode::None || requiresLinkedProof(frame));
    }

    bool observe(const IoHomeFrame &frame, uint32_t at) {
        if (!validBody(frame))
            return false;
        const bool actionable = accepts(frame);
        const bool needsProof = requiresLinkedProof(frame);
        const auto command = frame.commandId;
        if (!actionable && command != IoHomeCommand::WritePrivate &&
            command != IoHomeCommand::RemoveController && command != IoHomeCommand::SendKey1W)
            return false;

        const uint16_t sequence = uint16_t(frame.data[frame.dataLen-2]) << 8 | frame.data[frame.dataLen-1];
        const uint32_t source = frame.getSrcNodeId();
        uint32_t signature = frame.getDestNodeId() << 8 | uint8_t(command);
        for (uint8_t i = 0; i < frame.dataLen - 2; ++i)
            signature = (signature ^ frame.data[i]) * 16777619U;

        ++physical;
        bool alreadyActionable = false;
        for (const auto &previous : seen) {
            if (!previous.valid || previous.source != source || previous.sequence != sequence ||
                uint32_t(at - previous.receivedMs) >= 2000U)
                continue;
            // For proof-gated frames the inbox cannot tell which copy has the
            // valid MAC. Give different authenticators independent candidates
            // and let the linked remote's verified sequence decide at delivery.
            if (previous.signature == signature &&
                (!needsProof || !std::memcmp(previous.authenticator, frame.hmac, IOHC_HMAC_SIZE))) {
                ++duplicates;
                return false;
            }
            alreadyActionable |= previous.actionable;
        }
        auto &slot = seen[nextSeen];
        slot = {source, at, signature, sequence, actionable, true};
        if (needsProof) std::memcpy(slot.authenticator, frame.hmac, IOHC_HMAC_SIZE);
        nextSeen = (nextSeen + 1) % 8;
        ++commands;
        if (!actionable || (alreadyActionable && !needsProof))
            return false;
        ++logical;
        return true;
    }

    void push(const Entry &e) {
        if(count==4){++dropped;return;}
        entries[(head+count)%4]=e;++count;
    }
    bool pop(Entry &e){if(!count)return false;e=entries[head];head=(head+1)%4;--count;return true;}

private:
    static bool validBody(const IoHomeFrame &frame) {
        if (!(frame.ctrlByte0 & IOHC_CTRL0_MODE_1W) ||
            frame.dataLen < 2 || frame.dataLen > sizeof(frame.data))
            return false;
        if (frame.commandId == IoHomeCommand::SendKey1W)
            return frame.dataLen == 20;
        return frame.hasHmac;
    }
};
