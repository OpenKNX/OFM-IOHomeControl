#include <algorithm>
#include "../protocol/IoHomeProductBinding.h"
#include "../protocol/IoHomeAttemptEvidence.h"
#include "../protocol/IoHomeProfileObjects.h"
#include "../protocol/IoHomeRemainingTime.h"
#include "../protocol/IoHomeProductActivation.h"
#include "IoHomeController.h"
#include "../radio/IoHomeTransmitIntent.h"
#if defined(RADIO_SX1262) && !defined(TEST_NATIVE)
#include "../radio/sx1262Regs-Fsk.h"
#endif
#include "../protocol/IoHomeLogRedaction.h"
#include "../protocol/IoHomeProfileRegistry.h"
#include "../protocol/IoHomeStatusUpdate.h"

#ifdef TEST_NATIVE
#include "IoHomeControllerNativeStubs.h"
#include <assert.h>
#else
#include "../IoHomecontrol.h"
#include "../IoHomecontrolChannel.h"
#include "../IoHomecontrolHardware.h"
#include "knxprod.h"
#endif

#ifdef ESP32
#include <Arduino.h>
#if defined(BOARD_HAS_PSRAM) && !defined(TEST_NATIVE)
#include <esp_memory_utils.h>
#endif
#else
#ifdef TEST_NATIVE
static unsigned long millis() { return ioHomeTestMillis(); }
static unsigned long micros() { return ioHomeTestMicros(); }
#else
static unsigned long millis() { return 0; }
static unsigned long micros() { return 0; }
#endif
static void delay(unsigned long) {}
#endif

namespace
{
    uint8_t speDiscoveryFrequencyIndex(uint8_t iOrder)
    {
        static constexpr uint8_t kOrder[IOHC_NUM_FREQUENCIES] = {0, 2, 1};
        return kOrder[iOrder % IOHC_NUM_FREQUENCIES]; // CH2, CH1, CH3
    }

    constexpr uint8_t kPair1WFreqIdx = 1;
    constexpr uint32_t kNormal2WTxFreqHz = IOHC_FREQ_2;
    constexpr uint8_t kUnknownIohcChannel = 0;

    enum class TwoWaySenderRole : uint8_t
    {
        Controller,
        Device,
    };

    uint8_t frequencyIndexForHz(uint32_t iFreqHz)
    {
        for (uint8_t i = 0; i < IOHC_NUM_FREQUENCIES; i++)
        {
            if (IOHC_FREQUENCIES[i] == iFreqHz)
                return i;
        }
        return 0;
    }

    uint8_t iohcChannelNumberForFrequency(uint32_t iFreqHz)
    {
        switch (iFreqHz)
        {
        case IOHC_FREQ_1:
            return 1;
        case IOHC_FREQ_2:
            return 2;
        case IOHC_FREQ_3:
            return 3;
        default:
            return kUnknownIohcChannel;
        }
    }

    constexpr uint8_t kGatewayNameLen = 16;
    constexpr char kGatewayName[] = "MY_GATEWAY";
    constexpr uint8_t kGatewayDiscoverInfo = 0xCC;
    constexpr uint8_t kGatewayInfoSubtype = 0x01;
    constexpr uint16_t kGatewayInfoDeviceType = 0x0002;
    constexpr uint8_t kGatewayDiscoverManufacturer = static_cast<uint8_t>(IoHomeManufacturer::Overkiz);
    constexpr uint8_t kGatewayInfoManufacturer = static_cast<uint8_t>(IoHomeManufacturer::Somfy);
    constexpr uint16_t kExtractDeviceType = static_cast<uint16_t>(IoHomeDeviceType::RollerShutter);
    constexpr uint8_t kExtractDeviceSubtype = 0x00;
    constexpr uint8_t kExtractManufacturer = static_cast<uint8_t>(IoHomeManufacturer::Somfy);
#if defined(RADIO_SX1262) || defined(TEST_NATIVE)
    constexpr bool kIsSX1262Radio = true;
#else
    constexpr bool kIsSX1262Radio = false;
#endif

    uint32_t mixKeyExtractSeed(uint32_t iValue)
    {
        iValue ^= (iValue << 13);
        iValue ^= (iValue >> 17);
        iValue ^= (iValue << 5);
        return iValue;
    }

    bool isTrackedStatusPollCommand(const IoHomeQueueEntry &iCmd)
    {
        return iCmd.active &&
               iCmd.command == IoHomeCommand::Private &&
               iCmd.param == 0x03;
    }

    void notifyTrackedStatusPollFailure(IoHomecontrol *iModule,
                                        const IoHomeQueueEntry &iCmd,
                                        bool iAfterChallenge)
    {
        if (!iModule || !isTrackedStatusPollCommand(iCmd))
            return;

        if (!iCmd.trackedStatusPoll || !iCmd.statusPollRfStarted || iCmd.sourceChannelIndex>=IOHC_ChannelCount)
            return;
        auto *channel=iModule->getChannel(iCmd.sourceChannelIndex);
        if (channel && channel->isPaired() && channel->getNodeId()==iCmd.destNodeId &&
            channel->productContextRevision()==iCmd.productContextRevision &&
            channel->statusPollEpoch()==iCmd.statusPollEpoch &&
            !std::memcmp(channel->getEncryptionKey(),iCmd.managementKey,16))
            channel->onStatusPollFailed(iAfterChallenge,iCmd.maxAttempts==1);
    }

    std::string hexDump(const uint8_t *iData, uint8_t iLen)
    {
        static const char kHex[] = "0123456789ABCDEF";
        std::string lOut;
        lOut.reserve(static_cast<size_t>(iLen) * 2);
        for (uint8_t i = 0; i < iLen; i++)
        {
            lOut.push_back(kHex[(iData[i] >> 4) & 0x0F]);
            lOut.push_back(kHex[iData[i] & 0x0F]);
        }
        return lOut;
    }

    const char *pairing1WCommandSequence(Pairing1WMode iMode)
    {
        switch (iMode)
        {
        case Pairing1WMode::AnnounceOnly:
            return "0x2E";
        case Pairing1WMode::AddOnly:
            return "0x30";
        case Pairing1WMode::Remove:
            return "0x39";
        case Pairing1WMode::RemoveAdd:
            return "0x39,0x30";
        case Pairing1WMode::AnnounceAdd:
        default:
            return "0x2E,0x30";
        }
    }

    const char *oneWayEnrollPhaseName(IoHomeController::OneWayEnrollPhase iPhase)
    {
        switch (iPhase)
        {
        case IoHomeController::OneWayEnrollPhase::Remove: return "remove";
        case IoHomeController::OneWayEnrollPhase::Add: return "add";
        case IoHomeController::OneWayEnrollPhase::FinalizeStop: return "finalize-stop";
        case IoHomeController::OneWayEnrollPhase::FinalizeDown: return "finalize-down";
        case IoHomeController::OneWayEnrollPhase::Complete: return "complete";
        case IoHomeController::OneWayEnrollPhase::Failed: return "failed";
        }
        return "unknown";
    }

    bool build1WSendKey30(IoHomeFrame &oFrame,
                          const uint8_t iEncryptedKey[16],
                          uint8_t iManufacturer, uint16_t iSequence,
                          const uint8_t iControllerKey[16], bool iAppendTrailerMac)
    {
        if (!iEncryptedKey)
            return false;

        // 0x30 payload:
        // serial/wrappedControllerKey[16] + manufacturer + 0x01 + sequence[2].
        // The 16-byte value is the controller signing key wrapped with the
        // public 1W transfer key using the repeated controller NID as IV. On
        // some physical remotes it is also printed as the Data Matrix serial.
        // Never infer the controller NID from bytes 13..15: known remotes exist
        // both with and without that coincidental serial suffix.
        // The normal command is unauthenticated: no in-frame 1W HMAC.
        memcpy(oFrame.data, iEncryptedKey, 16);
        oFrame.data[16] = iManufacturer;
        oFrame.data[17] = 0x01;
        oFrame.data[18] = static_cast<uint8_t>((iSequence >> 8) & 0xFF);
        oFrame.data[19] = static_cast<uint8_t>(iSequence & 0xFF);
        oFrame.dataLen = 20;
        oFrame.hasHmac = false;
        oFrame.hasTrailerMac = false;
        if (iAppendTrailerMac)
        {
            if (!iControllerKey)
                return false;
            uint8_t lTranscript[17] = {static_cast<uint8_t>(IoHomeCommand::SendKey1W)};
            memcpy(lTranscript + 1, iEncryptedKey, 16);
            if (!IoHomeCrypto::createHmac1W(lTranscript, sizeof(lTranscript), iSequence,
                                             iControllerKey, oFrame.trailerMac))
                return false;
            oFrame.hasTrailerMac = true;
        }
        return true;
    }

    bool oneWayMainToRawClosedPercent(uint16_t iMain, uint8_t &oRawClosedPercent)
    {
        if (iMain > IOHC_POSITION_MAX)
            return false;

        // Standard 1W Execute main value is raw IOHC closedness percent × 2
        // in the high byte: 0x0000=open, 0x6400=50%, 0xC800=closed.
        const uint8_t lHigh = static_cast<uint8_t>((iMain >> 8) & 0xFF);
        const uint8_t lLow = static_cast<uint8_t>(iMain & 0xFF);
        if (lLow != 0 || (lHigh & 0x01) != 0)
            return false;

        oRawClosedPercent = static_cast<uint8_t>(lHigh / 2U);
        return oRawClosedPercent <= 100;
    }

    struct OneWayCommandProfile
    {
        uint8_t acei;
        uint8_t fp1;
        uint8_t fp2;
        uint8_t destinationType;
        bool rawPreferred;
    };

    OneWayCommandProfile oneWayCommandProfileForType(uint8_t iBroadcastType)
    {
        const uint8_t lType = iBroadcastType & 0x3F;
        switch (lType)
        {
        case 2: // shutter/blind default
            return {IOHC_ACEI_1W, 0x00, 0x00, 2, false};
        case 3: // awning default
            return {IOHC_ACEI_1W, 0x00, 0x00, 3, false};
        default: // light/unknown: keep typed destination, raw path remains available for deviations
            return {IOHC_ACEI_1W, 0x00, 0x00, lType, true};
        }
    }

    bool build1WExecute14(IoHomeFrame &oFrame, const OneWayCommandProfile &iProfile,
                          uint16_t iMain, uint8_t iFp1, uint8_t iFp2, uint16_t iSequence)
    {
        // Reference _p0x00_14 wire shape before HMAC:
        // origin + acei + main[2] + fp1 + fp2 + sequence[2].
        oFrame.data[0] = IOHC_ORIGINATOR_USER;
        oFrame.data[1] = iProfile.acei;
        oFrame.data[2] = static_cast<uint8_t>((iMain >> 8) & 0xFF);
        oFrame.data[3] = static_cast<uint8_t>(iMain & 0xFF);
        oFrame.data[4] = iFp1;
        oFrame.data[5] = iFp2;
        oFrame.data[6] = static_cast<uint8_t>((iSequence >> 8) & 0xFF);
        oFrame.data[7] = static_cast<uint8_t>(iSequence & 0xFF);
        oFrame.dataLen = 8;
        oFrame.hasHmac = true;
        return true;
    }

    bool build1WExecute(IoHomeFrame &oFrame, const OneWayCommandProfile &iProfile,
                        uint16_t iMain, uint8_t iFp1, uint8_t iFp2, uint16_t iSequence)
    {
        return build1WExecute14(oFrame, iProfile, iMain, iFp1, iFp2, iSequence);
    }

    bool build1WExecute16(IoHomeFrame &oFrame, const OneWayCommandProfile &iProfile,
                          uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                          uint8_t iData0, uint8_t iData1, uint16_t iSequence)
    {
        // Reference/diagnostic extended _p0x00_16 wire shape before HMAC:
        // origin + acei + main[2] + fp1 + fp2 + data[2] + sequence[2].
        oFrame.data[0] = IOHC_ORIGINATOR_USER;
        oFrame.data[1] = iProfile.acei;
        oFrame.data[2] = static_cast<uint8_t>((iMain >> 8) & 0xFF);
        oFrame.data[3] = static_cast<uint8_t>(iMain & 0xFF);
        oFrame.data[4] = iFp1;
        oFrame.data[5] = iFp2;
        oFrame.data[6] = iData0;
        oFrame.data[7] = iData1;
        oFrame.data[8] = static_cast<uint8_t>((iSequence >> 8) & 0xFF);
        oFrame.data[9] = static_cast<uint8_t>(iSequence & 0xFF);
        oFrame.dataLen = 10;
        oFrame.hasHmac = true;
        return true;
    }

    bool build1WActivateMode13(IoHomeFrame &oFrame, const OneWayCommandProfile &iProfile,
                               uint8_t iMain, uint8_t iFp1, uint8_t iFp2, uint16_t iSequence)
    {
        // Reference _p0x01_13 wire shape before HMAC:
        // origin + acei + main[1] + fp1 + fp2 + sequence[2].
        oFrame.data[0] = IOHC_ORIGINATOR_USER;
        oFrame.data[1] = iProfile.acei;
        oFrame.data[2] = iMain;
        oFrame.data[3] = iFp1;
        oFrame.data[4] = iFp2;
        oFrame.data[5] = static_cast<uint8_t>((iSequence >> 8) & 0xFF);
        oFrame.data[6] = static_cast<uint8_t>(iSequence & 0xFF);
        oFrame.dataLen = 7;
        oFrame.hasHmac = true;
        return true;
    }

    bool build1WPair2E(IoHomeFrame &oFrame, uint16_t iSequence)
    {
        oFrame.commandId = IoHomeCommand::Discover2ERequest;
        oFrame.data[0] = 0x00;
        oFrame.data[1] = static_cast<uint8_t>((iSequence >> 8) & 0xFF);
        oFrame.data[2] = static_cast<uint8_t>(iSequence & 0xFF);
        oFrame.dataLen = 3;
        oFrame.hasHmac = true;
        return true;
    }

    bool build1WRemove39(IoHomeFrame &oFrame, uint16_t iSequence)
    {
        oFrame.commandId = IoHomeCommand::RemoveController;
        oFrame.data[0] = 0x00;
        oFrame.data[1] = static_cast<uint8_t>((iSequence >> 8) & 0xFF);
        oFrame.data[2] = static_cast<uint8_t>(iSequence & 0xFF);
        oFrame.dataLen = 3;
        oFrame.hasHmac = true;
        return true;
    }

    bool build1WPairAuth(IoHomeFrame &oFrame, uint16_t iSequence)
    {
        return build1WPair2E(oFrame, iSequence);
    }

    bool build1WRemove(IoHomeFrame &oFrame, uint16_t iSequence)
    {
        return build1WRemove39(oFrame, iSequence);
    }

    bool build1WSendKey(IoHomeFrame &oFrame, const uint8_t iEncryptedKey[16],
                        uint8_t iManufacturer, uint16_t iSequence,
                        const uint8_t iControllerKey[16], bool iAppendTrailerMac)
    {
        return build1WSendKey30(oFrame, iEncryptedKey, iManufacturer, iSequence,
                                iControllerKey, iAppendTrailerMac);
    }

    const char *pairingModeName(Pairing2WMode iMode, ControllerState iState)
    {
        switch (iState)
        {
        case ControllerState::PairSend1WAnnounce:
        case ControllerState::PairWait1WAnnounce:
        case ControllerState::PairSend1WRemove:
        case ControllerState::PairWait1WRemove:
        case ControllerState::PairSend1WKeyTransfer:
        case ControllerState::PairWait1WKeyTransfer:
        case ControllerState::PairSend1WFinalizerStop:
        case ControllerState::PairWait1WFinalizerStop:
        case ControllerState::PairWait1WFinalizerGap:
        case ControllerState::PairSend1WFinalizerDown:
        case ControllerState::PairWait1WFinalizerDown:
            return "1w";
        default:
            break;
        }

        switch (iMode)
        {
        case Pairing2WMode::Normal:
            return "normal";
        case Pairing2WMode::DiscoveryConfirmation:
            return "discovery-confirmation";
        case Pairing2WMode::LaunchKeyTransfer:
            return "launch-key-transfer";
        case Pairing2WMode::AtlanticPull: return "AtlanticPull";
        case Pairing2WMode::PullKey:
            return "pull-key";
        default:
            return "unknown";
        }
    }

    bool isPairDiagnosticCommand(IoHomeCommand iCommand)
    {
        switch (iCommand)
        {
        case IoHomeCommand::DiscoverRequest:
        case IoHomeCommand::DiscoverResponse:
        case IoHomeCommand::DiscoverSPERequest:
        case IoHomeCommand::DiscoverSPEResponse:
        case IoHomeCommand::Discover2ERequest:
        case IoHomeCommand::Discover2EResponse:
        case IoHomeCommand::Confirmation:
        case IoHomeCommand::ConfirmationACK:
        case IoHomeCommand::SendKey1W:
        case IoHomeCommand::KeyInitTransfer:
        case IoHomeCommand::KeyTransfer:
        case IoHomeCommand::KeyTransferConfirmation:
        case IoHomeCommand::LaunchKeyTransfer:
        case IoHomeCommand::RemoveController:
        case IoHomeCommand::ChallengeRequest:
        case IoHomeCommand::ChallengeResponse:
        case IoHomeCommand::SetConfig1:
        case IoHomeCommand::SetConfig1Response:
        case IoHomeCommand::ErrorResponse:
            return true;
        default:
            return false;
        }
    }

    size_t buildHmacInput(const IoHomeFrame &iFrame, uint8_t *oBuffer, size_t iBufferLen)
    {
        const size_t lLen = static_cast<size_t>(iFrame.dataLen) + 1;
        if (iBufferLen < lLen)
            return 0;

        oBuffer[0] = static_cast<uint8_t>(iFrame.commandId);
        if (iFrame.dataLen > 0)
            memcpy(oBuffer + 1, iFrame.data, iFrame.dataLen);
        return lLen;
    }

    uint32_t passivePairNodeFromFrame(const IoHomeFrame &iFrame)
    {
        const uint32_t lDestNode = iFrame.getDestNodeId();
        if (getAddressClass(lDestNode) == IoHomeAddressClass::Unicast)
            return lDestNode;
        return iFrame.getSrcNodeId();
    }

    uint16_t readU16BE(const uint8_t *iData, uint8_t iOffset)
    {
        return ((uint16_t)iData[iOffset] << 8) | iData[iOffset + 1];
    }

    void dispatchProfileParameterFeedback(IoHomecontrolChannel *iChannel,
                                          uint8_t iIndex, uint16_t iRaw)
    {
        if (!iChannel)
            return;
        if (iRaw == IOHC_NO_FEEDBACK_VALUE)
        {
            logDebug("IoHC-Ctrl", "No feedback value for FP%u (raw=0xF7FF)",
                      static_cast<unsigned>(iIndex));
            return;
        }
        const IoHomeProfileDescriptor *lDescriptor =
            iChannel->getEffectiveProfileDescriptor();
        const ParameterSemantic lSemantic = ioHomeParameterSemantic(lDescriptor, iIndex);
        if (lDescriptor && (lSemantic == ParameterSemantic::Unsupported ||
                            lSemantic == ParameterSemantic::Unknown))
        {
            logDebug("IoHC-Ctrl", "Ignoring unsupported profile parameter %u raw=0x%04X",
                      static_cast<unsigned>(iIndex), static_cast<unsigned>(iRaw));
            return;
        }
        if (!lDescriptor && iChannel->getProtocolIdentity().valid)
        {
            logDebug("IoHC-Ctrl", "Unknown profile parameter %u raw=0x%04X",
                      static_cast<unsigned>(iIndex), static_cast<unsigned>(iRaw));
            return;
        }
        // Legacy channels have no discovered type; their captured FP3 value
        // remains an orientation until a profile is known.
        const ParameterSemantic lEffective = !lDescriptor && iIndex == 3
                                                 ? ParameterSemantic::SlatOrientation
                                                 : lSemantic;
        const ParameterPolarity lPolarity = ioHomeIsOrientationSemantic(lEffective)
                                                ? ParameterPolarity::Reversed
                                                : ParameterPolarity::Normal;
        float lPercent = 0.0f;
        if (!ioHomeRawToPercent(iRaw, lPolarity, lPercent))
            return;
        if (ioHomeIsOrientationSemantic(lEffective))
            iChannel->onSlatFeedback(lPercent);
        else if (ioHomeIsSpeedSemantic(lEffective))
            iChannel->onVelocityFeedback(lEffective, lPercent);
        else
            logDebug("IoHC-Ctrl", "Unrouted profile parameter %u semantic=%s raw=0x%04X",
                      static_cast<unsigned>(iIndex),
                      ioHomeParameterSemanticName(lEffective),
                      static_cast<unsigned>(iRaw));
    }

    bool dispatchPositionStatus(IoHomecontrolChannel *iChannel,
                                const uint8_t *iData,
                                uint8_t iDataLen,
                                bool iStopped,
                                uint8_t iTargetOffset,
                                uint8_t iCurrentOffset, bool iTrustedMotion=false)
    {
        if (!iChannel || !iData ||
            iDataLen < iTargetOffset + 2 ||
            iDataLen < iCurrentOffset + 2)
        {
            return false;
        }

        const IoHomeProfileDescriptor *lDescriptor =
            iChannel->getEffectiveProfileDescriptor();
        if (iChannel->getProtocolIdentity().valid && !lDescriptor)
        {
            logDebug("IoHC-Ctrl", "Unknown profile MP target/current raw=0x%04X/0x%04X",
                      static_cast<unsigned>(readU16BE(iData, iTargetOffset)),
                      static_cast<unsigned>(readU16BE(iData, iCurrentOffset)));
            return false;
        }
        const ParameterSemantic lMpSemantic =
            ioHomeParameterSemantic(lDescriptor, 0);
        if (lDescriptor && (lMpSemantic == ParameterSemantic::Unsupported ||
                            lMpSemantic == ParameterSemantic::Unknown))
            return false;
        // MP interpretation and polarity come from the discovered profile.
        logDebug("IoHC-Ctrl", "Status MP semantic=%s profile=%u/%u",
                  ioHomeParameterSemanticName(lMpSemantic),
                  lDescriptor ? static_cast<unsigned>(lDescriptor->profile) : 0U,
                  lDescriptor ? static_cast<unsigned>(lDescriptor->subProfile) : 0U);

        const uint16_t lTargetRaw = readU16BE(iData, iTargetOffset);
        const uint16_t lCurrentRaw = readU16BE(iData, iCurrentOffset);
        if (lTargetRaw == IOHC_NO_FEEDBACK_VALUE ||
            lCurrentRaw == IOHC_NO_FEEDBACK_VALUE)
            logDebug("IoHC-Ctrl", "MP no-feedback target=0x%04X current=0x%04X",
                      static_cast<unsigned>(lTargetRaw),
                      static_cast<unsigned>(lCurrentRaw));

        float lCurrentPercent = 0.0f;
        const ParameterPolarity lPolarity = lDescriptor
                                                ? lDescriptor->mpPolarity
                                                : ParameterPolarity::Normal;
        bool lHasCurrentPosition = ioHomeRawToPercent(lCurrentRaw, lPolarity, lCurrentPercent);

        float lTargetPercent = 0.0f;
        bool lHasTargetPosition = ioHomeRawToPercent(lTargetRaw, lPolarity, lTargetPercent);
        if (!lHasTargetPosition && lTargetRaw != IOHC_NO_FEEDBACK_VALUE &&
            iStopped && lHasCurrentPosition)
        {
            lTargetPercent = lCurrentPercent;
            lHasTargetPosition = true;
        }
        if (!lHasCurrentPosition && lCurrentRaw != IOHC_NO_FEEDBACK_VALUE &&
            iStopped && lHasTargetPosition)
        {
            lCurrentPercent = lTargetPercent;
            lHasCurrentPosition = true;
        }

        // Real VELUX SSL replies can be moving within 100 raw of target, or
        // stopped a little off target. Motion is reported explicitly by the peer.
        const bool lMoving = !iStopped;

        const bool lPosition = !lDescriptor || ioHomeIsPositionSemantic(lMpSemantic);
        if (lPosition && lHasTargetPosition)
            iChannel->onTargetPositionFeedback(lTargetPercent);
        if (lHasCurrentPosition)
        {
            if (lPosition)
                iChannel->onPositionFeedback(lCurrentPercent);
            else
                iChannel->onScalarFeedback(lCurrentPercent);
        }

        iChannel->onStatusUpdate(lMoving);
        if(iTrustedMotion&&lHasCurrentPosition&&lHasTargetPosition)iChannel->onTrustedMotionStatus(lMoving);
        iChannel->logStatusSummary(lCurrentPercent, lHasCurrentPosition,
                                   lTargetPercent, lHasTargetPosition,
                                   lMoving);
        return lPosition && lHasCurrentPosition && lHasTargetPosition;
    }

    void applyPrivateFpInfo(IoHomecontrolChannel *iChannel, const uint8_t *iData,
                            uint8_t iDataLen, uint8_t iFpIndex)
    {
        if (!iChannel || !iData || iDataLen < 15 || iFpIndex < 1 || iFpIndex > 3)
            return;
        const uint16_t lTiltRaw = readU16BE(iData, 13);
        dispatchProfileParameterFeedback(iChannel, iFpIndex, lTiltRaw);
    }

    void applyGeneralInfo2TiltInfo(IoHomecontrolChannel *iChannel, const uint8_t *iData, uint8_t iDataLen)
    {
        if (!iChannel || !iData || iDataLen < 15)
            return;
        if (iData[12] == 0x00)
            return;

        const uint16_t lTiltRaw = readU16BE(iData, 13);
        dispatchProfileParameterFeedback(iChannel, 3, lTiltRaw);
    }

    void initGatewayResponseFrame(IoHomeFrame &oFrame,
                                  uint32_t iGatewayNodeId,
                                  uint32_t iDeviceNodeId,
                                  IoHomeCommand iCommand)
    {
        oFrame.init();
        oFrame.ctrlByte0 = IOHC_CTRL0_END;
        oFrame.ctrlByte1 = 0x00; // version 0, matching real 2W box responses
        oFrame.setSrcNode(iGatewayNodeId);
        oFrame.setDestNode(iDeviceNodeId);
        oFrame.commandId = iCommand;
        oFrame.hasHmac = false;
    }

    bool buildGatewayEncryptedKey(const uint8_t iGatewayKey[16],
                                  const uint8_t iDeviceChallenge[6],
                                  uint8_t oEncryptedKey[16])
    {
        const uint8_t lKeyInitData[1] = {static_cast<uint8_t>(IoHomeCommand::KeyInitTransfer)};
        return IoHomeCrypto::crypt2WKeyXor(lKeyInitData, sizeof(lKeyInitData),
                                           iDeviceChallenge, iGatewayKey,
                                           IOHC_TRANSFER_KEY, oEncryptedKey);
    }

    uint8_t buildGatewayDiscoverAnswerFrame(uint8_t *oBuffer,
                                            uint8_t iBufferLen,
                                            uint32_t iGatewayNodeId,
                                            uint32_t iDeviceNodeId)
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::DiscoverResponse);
        lFrame.data[0] = 0xFF;
        lFrame.data[1] = 0xC0;
        lFrame.data[2] = (iGatewayNodeId >> 16) & 0xFF;
        lFrame.data[3] = (iGatewayNodeId >> 8) & 0xFF;
        lFrame.data[4] = iGatewayNodeId & 0xFF;
        lFrame.data[5] = kGatewayDiscoverManufacturer;
        lFrame.data[6] = kGatewayDiscoverInfo;
        lFrame.data[7] = 0x00;
        lFrame.data[8] = 0x00;
        lFrame.dataLen = 9;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildGatewayDiscoverActuatorAckFrame(uint8_t *oBuffer,
                                                 uint8_t iBufferLen,
                                                 uint32_t iGatewayNodeId,
                                                 uint32_t iDeviceNodeId)
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::ConfirmationACK);
        lFrame.dataLen = 0;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildGatewayKeyTransferFrame(uint8_t *oBuffer,
                                         uint8_t iBufferLen,
                                         uint32_t iGatewayNodeId,
                                         uint32_t iDeviceNodeId,
                                         const uint8_t iEncryptedKey[16])
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::KeyTransfer);
        memcpy(lFrame.data, iEncryptedKey, 16);
        lFrame.dataLen = 16;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildGatewayChallengeAnswerFrame(uint8_t *oBuffer,
                                             uint8_t iBufferLen,
                                             uint32_t iGatewayNodeId,
                                             uint32_t iDeviceNodeId,
                                             uint8_t iMemCmd,
                                             const uint8_t *iMemData,
                                             uint8_t iMemDataLen,
                                             const uint8_t iPeerChallenge[6],
                                             const uint8_t iGatewayKey[16])
    {
        if (iMemCmd == 0 || iMemData == nullptr || iMemDataLen == 0)
            return 0;

        uint8_t lHmacInput[1 + IOHC_FRAME_MAX_DATA] = {};
        lHmacInput[0] = iMemCmd;
        memcpy(lHmacInput + 1, iMemData, iMemDataLen);

        uint8_t lHmac[IOHC_HMAC_SIZE];
        if (!IoHomeCrypto::createHmac2W(lHmacInput, 1 + iMemDataLen,
                                        iPeerChallenge, iGatewayKey, lHmac))
        {
            return 0;
        }

        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::ChallengeResponse);
        lFrame.setLowPower(true);
        memcpy(lFrame.data, lHmac, sizeof(lHmac));
        lFrame.dataLen = sizeof(lHmac);
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildGatewayNameResponseFrame(uint8_t *oBuffer,
                                          uint8_t iBufferLen,
                                          uint32_t iGatewayNodeId,
                                          uint32_t iDeviceNodeId)
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::GetNameResponse);
        memset(lFrame.data, 0, kGatewayNameLen);
        memcpy(lFrame.data, kGatewayName, sizeof(kGatewayName) - 1);
        lFrame.dataLen = kGatewayNameLen;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildGatewaySetNameResponseFrame(uint8_t *oBuffer,
                                             uint8_t iBufferLen,
                                             uint32_t iGatewayNodeId,
                                             uint32_t iDeviceNodeId)
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::SetNameResponse);
        lFrame.dataLen = 0;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildGatewayGetGeneralInfo1ResponseFrame(uint8_t *oBuffer,
                                                     uint8_t iBufferLen,
                                                     uint32_t iGatewayNodeId,
                                                     uint32_t iDeviceNodeId)
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iGatewayNodeId, iDeviceNodeId,
                                 IoHomeCommand::GetGeneralInfo1Response);
        encodePackedProfile(kGatewayInfoDeviceType, kGatewayInfoSubtype,
                               lFrame.data[0], lFrame.data[1]);
        lFrame.data[2] = kGatewayInfoManufacturer;
        lFrame.dataLen = 3;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildExtractDiscoverAnswerFrame(uint8_t *oBuffer,
                                            uint8_t iBufferLen,
                                            uint32_t iExtractNodeId,
                                            uint32_t iHubNodeId,
                                            uint16_t iType,
                                            uint8_t iSubtype,
                                            uint8_t iManufacturer, const IoHomeFrame &iRequest)
    {
        IoHomeFrame lFrame;
        initGatewayResponseFrame(lFrame, iExtractNodeId, iHubNodeId,
                                 IoHomeCommand::DiscoverResponse);
        encodePackedProfile(iType, iSubtype, lFrame.data[0], lFrame.data[1]);
        lFrame.data[2] = static_cast<uint8_t>((iExtractNodeId >> 16) & 0xFF);
        lFrame.data[3] = static_cast<uint8_t>((iExtractNodeId >> 8) & 0xFF);
        lFrame.data[4] = static_cast<uint8_t>(iExtractNodeId & 0xFF);
        lFrame.data[5] = iManufacturer;
        lFrame.data[6] = 0xDD;
        lFrame.data[7] = 0x00;
        lFrame.data[8] = 0x0E;
        lFrame.dataLen = 9;
        if (!ioHomeNormalizeRecipientReply(lFrame, iRequest, iExtractNodeId))
            return 0;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildExtractChallengeRequestFrame(uint8_t *oBuffer,
                                              uint8_t iBufferLen,
                                              uint32_t iExtractNodeId,
                                              uint32_t iHubNodeId,
                                              const uint8_t iChallenge[6], const IoHomeFrame &iRequest)
    {
        if (iChallenge == nullptr)
            return 0;

        IoHomeFrame lFrame;
        lFrame.init();
        lFrame.ctrlByte0 = 0;
        lFrame.ctrlByte1 = 0x00;
        lFrame.setSrcNode(iExtractNodeId);
        lFrame.setDestNode(iHubNodeId);
        lFrame.commandId = IoHomeCommand::ChallengeRequest;
        memcpy(lFrame.data, iChallenge, 6);
        lFrame.dataLen = 6;
        lFrame.hasHmac = false;
        if (!ioHomeNormalizeRecipientReply(lFrame, iRequest, iExtractNodeId))
            return 0;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildExtractKeyConfirmFrame(uint8_t *oBuffer,
                                        uint8_t iBufferLen,
                                        uint32_t iExtractNodeId,
                                        uint32_t iHubNodeId, const IoHomeFrame &iRequest)
    {
        IoHomeFrame lFrame;
        lFrame.init();
        lFrame.ctrlByte0 = 0;
        lFrame.ctrlByte1 = 0x00;
        lFrame.setSrcNode(iExtractNodeId);
        lFrame.setDestNode(iHubNodeId);
        lFrame.commandId = IoHomeCommand::KeyTransferConfirmation;
        lFrame.dataLen = 0;
        lFrame.hasHmac = false;
        if (!ioHomeNormalizeRecipientReply(lFrame, iRequest, iExtractNodeId))
            return 0;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    uint8_t buildExtractConfirmationAckFrame(uint8_t *oBuffer,
                                             uint8_t iBufferLen,
                                             uint32_t iExtractNodeId,
                                             uint32_t iHubNodeId, const IoHomeFrame &iRequest)
    {
        IoHomeFrame lFrame;
        lFrame.init();
        lFrame.ctrlByte0 = 0;
        lFrame.ctrlByte1 = 0x00;
        lFrame.setSrcNode(iExtractNodeId);
        lFrame.setDestNode(iHubNodeId);
        lFrame.commandId = IoHomeCommand::ConfirmationACK;
        lFrame.dataLen = 0;
        lFrame.hasHmac = false;
        if (!ioHomeNormalizeRecipientReply(lFrame, iRequest, iExtractNodeId))
            return 0;
        return lFrame.serialize2W(oBuffer, iBufferLen);
    }

    bool buildExtractNodeVerifyResponseFrame(IoHomeFrame &oFrame,
                                             uint32_t iExtractNodeId,
                                             uint32_t iHubNodeId, const IoHomeFrame &iRequest)
    {
        oFrame.init();
        oFrame.ctrlByte0 = 0;
        oFrame.ctrlByte1 = 0x00;
        oFrame.setSrcNode(iExtractNodeId);
        oFrame.setDestNode(iHubNodeId);
        oFrame.commandId = IoHomeCommand::NodeVerifyResponse;
        oFrame.data[0] = static_cast<uint8_t>((iExtractNodeId >> 16) & 0xFF);
        oFrame.data[1] = static_cast<uint8_t>((iExtractNodeId >> 8) & 0xFF);
        oFrame.data[2] = static_cast<uint8_t>(iExtractNodeId & 0xFF);
        oFrame.dataLen = 3;
        oFrame.hasHmac = false;
        return ioHomeNormalizeRecipientReply(oFrame, iRequest, iExtractNodeId);
    }

    bool copy2WPayload(uint8_t *oData, uint8_t &oLen, const uint8_t *iTemplate, uint8_t iTemplateLen)
    {
        if (oData == nullptr || iTemplate == nullptr || iTemplateLen > IOHC_FRAME_MAX_DATA)
            return false;

        memcpy(oData, iTemplate, iTemplateLen);
        oLen = iTemplateLen;
        return true;
    }

    uint16_t executeMovementSpeed(uint8_t iProfile)
    {
        switch (iProfile) {
        case IOHC_EXECUTE_PROFILE_NORMAL: return IOHC_PARAMETER_DEFAULT;
        case IOHC_EXECUTE_PROFILE_SILENT: return 0xD805;
        case IOHC_EXECUTE_PROFILE_FAST: return IOHC_POSITION_MAX;
        default: return 0xD806; // Keep the original unspecified position payload.
        }
    }

    bool build2WExecuteMainOnlyPayload(uint8_t target, uint8_t acei, uint8_t *data, uint8_t &length)
    {
        if (!data) return false;
        data[0]=IOHC_ORIGINATOR_USER; data[1]=acei; data[2]=target;
        data[3]=0; data[4]=0; data[5]=0; length=6;
        return true;
    }

    bool build2WExecutePositionPayload(uint8_t iPositionPercent, uint8_t iMovementProfile, uint8_t iAcei,
                                       uint8_t *oData, uint8_t &oLen)
    {
        if (oData == nullptr || iPositionPercent > 100)
            return false;

        // Reference template: 01 <ACEI> <pos*2> 00 80 D8 <profile> 00
        oData[0] = IOHC_ORIGINATOR_USER;
        oData[1] = iAcei;
        oData[2] = static_cast<uint8_t>(iPositionPercent * 2U);
        oData[3] = 0x00;
        oData[4] = 0x80;
        const uint16_t speed = executeMovementSpeed(iMovementProfile);
        oData[5] = static_cast<uint8_t>(speed >> 8);
        oData[6] = static_cast<uint8_t>(speed);
        oData[7] = 0x00;
        oLen = 8;
        return true;
    }

    bool build2WExecuteSpecialPayload(uint8_t iSpecialPosition, uint8_t iMovementProfile, uint8_t iAcei,
                                      uint8_t *oData, uint8_t &oLen)
    {
        if (oData == nullptr)
            return false;

        // Special commands retain their short form. Favourite movement can
        // carry the selected FP1 speed in the same slot as position movement.
        oData[0] = IOHC_ORIGINATOR_USER;
        oData[1] = iAcei;
        oData[2] = iSpecialPosition;
        oData[3] = 0x00;
        if (iMovementProfile != 0xFF && iSpecialPosition == 0xD8)
        {
            oData[4] = 0x80;
            const uint16_t speed = executeMovementSpeed(iMovementProfile);
            oData[5] = static_cast<uint8_t>(speed >> 8);
            oData[6] = static_cast<uint8_t>(speed);
            oData[7] = 0x00;
            oLen = 8;
        }
        else
        {
            oData[4] = 0x00;
            oData[5] = 0x00;
            oLen = 6;
        }
        return true;
    }

    bool build2WExecuteFpPayload(uint8_t iFpIndex, uint16_t iRaw,
                                 uint8_t *oData, uint8_t &oLen)
    {
        if (oData == nullptr || iFpIndex < 1 || iFpIndex > 3 ||
            iRaw > IOHC_POSITION_MAX)
            return false;
        // The captured FP3 shape uses FPI1=0x20. The same FPI1 byte
        // selects FP1=0x80 and FP2=0x40 without changing the value slot.
        oData[0] = IOHC_ORIGINATOR_USER;
        oData[1] = 0xE7;
        oData[2] = 0xD4;
        oData[3] = 0x00;
        oData[4] = static_cast<uint8_t>(0x80U >> (iFpIndex - 1));
        oData[5] = static_cast<uint8_t>((iRaw >> 8) & 0xFF);
        oData[6] = static_cast<uint8_t>(iRaw & 0xFF);
        oData[7] = 0x00;
        oLen = 8;
        return true;
    }

    bool build2WPrivatePayload(uint8_t iParam, uint8_t iParam2, uint8_t iParam3,
                               uint8_t *oData, uint8_t &oLen)
    {
        static constexpr uint8_t kPrivateStatusPayload[] = {0x03, 0x00, 0x00};
        static constexpr uint8_t kPrivateTiltStatusPayload[] = {0x03, 0x20, 0x01, 0x00};

        if (iParam == 0x03 && iParam2 == 0xFF && iParam3 == 0xFF)
            return copy2WPayload(oData, oLen, kPrivateStatusPayload, static_cast<uint8_t>(sizeof(kPrivateStatusPayload)));

        if (iParam == 0x03 && iParam2 == 0x20 && iParam3 == 0x01)
            return copy2WPayload(oData, oLen, kPrivateTiltStatusPayload, static_cast<uint8_t>(sizeof(kPrivateTiltStatusPayload)));

        if (oData == nullptr)
            return false;

        // Preserve non-reference diagnostic/battery Private variants.
        oData[0] = iParam;
        oData[1] = (iParam2 != 0xFF) ? iParam2 : 0x00;
        oData[2] = (iParam3 != 0xFF) ? iParam3 : 0x00;
        oLen = (iParam2 != 0xFF || iParam3 != 0xFF) ? 4 : 3;
        if (oLen == 4)
            oData[3] = 0x00;
        return true;
    }

    const char *commandOriginatorName(uint8_t iOriginator)
    {
        switch (iOriginator)
        {
        case IOHC_ORIGINATOR_LOCAL: return "local";
        case IOHC_ORIGINATOR_USER: return "user-remote";
        case IOHC_ORIGINATOR_RAIN: return "rain";
        case IOHC_ORIGINATOR_TIMER: return "timer";
        case IOHC_ORIGINATOR_SCD: return "security-comfort";
        case IOHC_ORIGINATOR_SAAC: return "saac";
        case IOHC_ORIGINATOR_WIND: return "wind";
        case IOHC_ORIGINATOR_SELF: return "self";
        case IOHC_ORIGINATOR_EMERGENCY: return "emergency";
        default: return "unknown";
        }
    }

    bool build2WSetConfig1Payload(uint8_t *oData, uint8_t &oLen)
    {
        static constexpr uint8_t kSetConfig1Payload[] = {0xE0, 0x10, 0x0A, 0x08, 0x00};
        return copy2WPayload(oData, oLen, kSetConfig1Payload, static_cast<uint8_t>(sizeof(kSetConfig1Payload)));
    }

    bool build2WDiscoveryFrame(IoHomeFrame &oFrame,
                               uint32_t iSrcNodeId,
                               const TwoWayDiscoveryFrameOptions &iOptions,
                               const uint8_t iSystemKey[16],
                               const uint8_t iChallenge[6])
    {
        oFrame.init();
        oFrame.setStart2W();
        oFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);
        oFrame.setSrcNode(iSrcNodeId);
        oFrame.setDestNode(iOptions.destination);
        oFrame.setLowPower(iOptions.lowPower);
        oFrame.setAckCapable(iOptions.ackCapable);
        oFrame.hasHmac = false;
        oFrame.commandId = iOptions.command;

        if (iOptions.command == IoHomeCommand::DiscoverRequest || iOptions.command==IoHomeCommand::DiscoverSensorRequest)
        {
            oFrame.dataLen = 0;
            return true;
        }

        if (iOptions.command == IoHomeCommand::Discover2ERequest)
        {
            oFrame.data[0] = 0x00;
            oFrame.dataLen = 1;
            return true;
        }

        if (iOptions.command != IoHomeCommand::DiscoverSPERequest && iOptions.command!=IoHomeCommand::DiscoverSensorInSystemRequest)
            return false;

        if (iSystemKey == nullptr)
            return false;

        uint8_t lChallenge[6];
        if (iChallenge)
            memcpy(lChallenge, iChallenge, sizeof(lChallenge));
        else
            IoHomeCrypto::generateChallenge(lChallenge);
        memcpy(oFrame.data, lChallenge, sizeof(lChallenge));

        const uint8_t lTranscript[] = {static_cast<uint8_t>(iOptions.command)};
        uint8_t lHmac[IOHC_HMAC_SIZE];
        if (!IoHomeCrypto::createHmac2W(lTranscript, sizeof(lTranscript),
                                        lChallenge, iSystemKey, lHmac))
            return false;



        memcpy(oFrame.data + sizeof(lChallenge), lHmac, sizeof(lHmac));
        oFrame.dataLen = sizeof(lChallenge) + sizeof(lHmac);
        return true;
    }

    bool build2WKeyInit(IoHomeFrame &oFrame, uint32_t iSrcNodeId, uint32_t iDestNodeId)
    {
        oFrame.init();
        oFrame.setStart2W();
        oFrame.setLowPower(true);
        oFrame.setSrcNode(iSrcNodeId);
        oFrame.setDestNode(iDestNodeId);
        oFrame.commandId = IoHomeCommand::KeyInitTransfer;
        oFrame.dataLen = 0;
        oFrame.hasHmac = false;
        return true;
    }

    bool build2WKeyTransfer(IoHomeFrame &oFrame, uint32_t iSrcNodeId, uint32_t iDestNodeId,
                            const uint8_t iPairingChallenge[6], const uint8_t iSystemKey[16])
    {
        if (iPairingChallenge == nullptr || iSystemKey == nullptr)
            return false;

        uint8_t lEncryptedKey[16];
        const uint8_t lKeyInitTranscript[1] = {static_cast<uint8_t>(IoHomeCommand::KeyInitTransfer)};
        if (!IoHomeCrypto::crypt2WKeyXor(lKeyInitTranscript, sizeof(lKeyInitTranscript),
                                         iPairingChallenge, iSystemKey,
                                         IOHC_TRANSFER_KEY, lEncryptedKey))
            return false;

        oFrame.init();
        // KLR300 controller-role capture: continuation frame with START/END
        // clear and CTRL1=0x00.  Wake-up behavior belongs to the preamble of
        // START requests, not to this key-transfer continuation.
        oFrame.ctrlByte0 = 0;
        oFrame.ctrlByte1 = 0x00;
        oFrame.setSrcNode(iSrcNodeId);
        oFrame.setDestNode(iDestNodeId);
        oFrame.commandId = IoHomeCommand::KeyTransfer;
        memcpy(oFrame.data, lEncryptedKey, sizeof(lEncryptedKey));
        oFrame.dataLen = sizeof(lEncryptedKey);
        oFrame.hasHmac = false;
        return true;
    }

    bool build2WChallengeResponse(IoHomeFrame &oFrame, uint32_t iSrcNodeId, uint32_t iDestNodeId,
                                  TwoWaySenderRole iSenderRole, const IoHomeFrame &iAuthenticatedRequest,
                                  const uint8_t iChallenge[6], const uint8_t iKey[16])
    {
        if (iChallenge == nullptr || iKey == nullptr ||
            (iAuthenticatedRequest.ctrlByte0 & IOHC_CTRL0_MODE_1W) ||
            &oFrame == &iAuthenticatedRequest)
            return false;

        uint8_t lHmacInput[1 + IOHC_FRAME_MAX_DATA];
        const size_t lHmacInputLen = buildHmacInput(iAuthenticatedRequest, lHmacInput, sizeof(lHmacInput));
        if (lHmacInputLen == 0)
            return false;

        oFrame.init();
        // 0x3D carries the 6-byte HMAC as normal data in a 2W continuation
        // frame. Real KLR300 controller traffic uses CTRL1=0x00 here; target
        // sleep behavior must not leak into continuation flags.
        oFrame.ctrlByte0 = 0;
        // STM32 master builders call 0x0800EB9C, whose 0x0800EC00
        // branch inserts/removes the extension to match the source working
        // frame. Do not select version from an untrusted incoming challenge.
        // Ordinary working versions normalize to the existing version0 policy.
        oFrame.ctrlByte1 = (iAuthenticatedRequest.ctrlByte1 & IOHC_CTRL1_VER_MASK) == 3 ? 3 : 0;
        (void)iSenderRole;
        oFrame.setSrcNode(iSrcNodeId);
        oFrame.setDestNode(iDestNodeId);
        oFrame.commandId = IoHomeCommand::ChallengeResponse;
        if (!IoHomeCrypto::createHmac2W(lHmacInput, lHmacInputLen, iChallenge, iKey, oFrame.data))
            return false;
        oFrame.dataLen = IOHC_HMAC_SIZE;
        oFrame.hasHmac = false;
        return true;
    }

    bool build2WSetConfig1(IoHomeFrame &oFrame, uint32_t iSrcNodeId, uint32_t iDestNodeId)
    {
        oFrame.init();
        oFrame.setStart2W();
        oFrame.setLowPower(false);
        oFrame.setSrcNode(iSrcNodeId);
        oFrame.setDestNode(iDestNodeId);
        oFrame.commandId = IoHomeCommand::SetConfig1;
        if (!build2WSetConfig1Payload(oFrame.data, oFrame.dataLen))
            return false;
        oFrame.hasHmac = false;
        return true;
    }

#if defined(TEST_NATIVE)
    bool payloadEquals(const uint8_t *iActual, size_t iActualLen,
                       const uint8_t *iExpected, size_t iExpectedLen)
    {
        return iActualLen == iExpectedLen && memcmp(iActual, iExpected, iExpectedLen) == 0;
    }

    bool run2WPayloadTemplateSelfTest()
    {
        uint8_t lPayload[IOHC_FRAME_MAX_DATA] = {};
        uint8_t lLen = 0;

        static constexpr uint8_t kExecutePosition50[] = {0x01, 0x67, 0x64, 0x00, 0x80, 0xD8, 0x06, 0x00};
        if (!build2WExecutePositionPayload(50, 0xFF, IOHC_ACEI_DEFAULT, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kExecutePosition50, sizeof(kExecutePosition50)))
            return false;

        static constexpr uint8_t kExecuteStop[] = {0x01, 0x67, 0xD2, 0x00, 0x00, 0x00};
        if (!build2WExecuteSpecialPayload(0xD2, 0xFF, IOHC_ACEI_DEFAULT, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kExecuteStop, sizeof(kExecuteStop)))
            return false;

        static constexpr uint8_t kExecuteFavorite[] = {0x01, 0x67, 0xD8, 0x00, 0x00, 0x00};
        if (!build2WExecuteSpecialPayload(0xD8, 0xFF, IOHC_ACEI_DEFAULT, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kExecuteFavorite, sizeof(kExecuteFavorite)))
            return false;

        static constexpr uint8_t kExecutePosition50Silent[] = {0x01, 0x67, 0x64, 0x00, 0x80, 0xD8, 0x05, 0x00};
        if (!build2WExecutePositionPayload(50, IOHC_EXECUTE_PROFILE_SILENT, IOHC_ACEI_DEFAULT, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kExecutePosition50Silent, sizeof(kExecutePosition50Silent)))
            return false;

        static constexpr uint8_t kExecuteFavoriteSilent[] = {0x01, 0x67, 0xD8, 0x00, 0x80, 0xD8, 0x05, 0x00};
        if (!build2WExecuteSpecialPayload(0xD8, IOHC_EXECUTE_PROFILE_SILENT, IOHC_ACEI_DEFAULT, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kExecuteFavoriteSilent, sizeof(kExecuteFavoriteSilent)))
            return false;

        static constexpr uint8_t kExecuteTilt50[] = {0x01, 0xE7, 0xD4, 0x00, 0x20, 0x64, 0x00, 0x00};
        if (!build2WExecuteFpPayload(3, IOHC_POSITION_MAX / 2, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kExecuteTilt50, sizeof(kExecuteTilt50)))
            return false;

        static constexpr uint8_t kPrivateStatus[] = {0x03, 0x00, 0x00};
        if (!build2WPrivatePayload(0x03, 0xFF, 0xFF, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kPrivateStatus, sizeof(kPrivateStatus)))
            return false;

        static constexpr uint8_t kPrivateTiltStatus[] = {0x03, 0x20, 0x01, 0x00};
        if (!build2WPrivatePayload(0x03, 0x20, 0x01, lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kPrivateTiltStatus, sizeof(kPrivateTiltStatus)))
            return false;

        static constexpr uint8_t kSetConfig1[] = {0xE0, 0x10, 0x0A, 0x08, 0x00};
        if (!build2WSetConfig1Payload(lPayload, lLen) ||
            !payloadEquals(lPayload, lLen, kSetConfig1, sizeof(kSetConfig1)))
            return false;

        return true;
    }
#endif
}

TwoWayDiscoveryFrameOptions IoHomeController::referenceTwoWayDiscoveryOptions(IoHomeCommand iCommand)
{
    TwoWayDiscoveryFrameOptions lOptions;
    lOptions.command = iCommand;

    switch (iCommand)
    {
    case IoHomeCommand::Discover2ERequest:
        // Real KLR300 broadcast search: 0x2E -> 0x00003F, CTRL1=0x20.
        lOptions.destination = 0x00003F;
        lOptions.lowPower = true;
        lOptions.ackCapable = false;
        lOptions.preamble = IOHC_PREAMBLE_LONG;
        break;

    case IoHomeCommand::DiscoverSensorInSystemRequest:
    case IoHomeCommand::DiscoverSPERequest:
        // Authenticated post-extraction roll-call: 0x2A -> 0x00003B,
        // CTRL1=0x30.  Use the long wake-up preamble by default so one
        // broadcast can also reach sleeping solar/battery actuators.  The
        // diagnostic discovery-preamble override still permits captured
        // 32-symbol KLR300 shaping for controlled A/B tests.
        lOptions.destination = 0x00003B;
        lOptions.lowPower = true;
        lOptions.ackCapable = true;
        lOptions.preamble = IOHC_PREAMBLE_LONG;
        break;

    case IoHomeCommand::DiscoverSensorRequest:
    case IoHomeCommand::DiscoverRequest:
    default:
        // Generic cold pairing intentionally remains ACK-off until the
        // actuator-side requirement is hardware-proven.
        lOptions.command = iCommand==IoHomeCommand::DiscoverSensorRequest ? iCommand : IoHomeCommand::DiscoverRequest;
        lOptions.destination = 0x00003B;
        lOptions.lowPower = false;
        lOptions.ackCapable = false;
        lOptions.preamble = IOHC_PREAMBLE_LONG;
        break;
    }

    return lOptions;
}

TwoWayDiscoveryFrameOptions IoHomeController::klr300TwoWayDiscoveryOptions(IoHomeCommand iCommand)
{
    TwoWayDiscoveryFrameOptions lOptions = referenceTwoWayDiscoveryOptions(iCommand);
    if (lOptions.command == IoHomeCommand::DiscoverRequest)
        lOptions.ackCapable = true;
    return lOptions;
}

TwoWayDiscoverySettings IoHomeController::mergeTwoWayDiscoverySettings(
    const TwoWayDiscoverySettings &iBase,
    const TwoWayDiscoverySettings &iOverride)
{
    TwoWayDiscoverySettings lMerged = iBase;
    if (iOverride.command != TwoWayDiscoveryCommandMode::Automatic)
        lMerged.command = iOverride.command;
    if (iOverride.destination != TwoWayDiscoveryDestinationMode::Automatic)
        lMerged.destination = iOverride.destination;
    if (iOverride.ack != TwoWayDiscoveryFlagMode::Automatic)
        lMerged.ack = iOverride.ack;
    if (iOverride.lowPower != TwoWayDiscoveryFlagMode::Automatic)
        lMerged.lowPower = iOverride.lowPower;
    if (iOverride.preamble != TwoWayDiscoveryPreambleMode::Automatic)
        lMerged.preamble = iOverride.preamble;
    if (iOverride.listenChannels != TwoWayDiscoveryListenChannels::Automatic)
        lMerged.listenChannels = iOverride.listenChannels;
    return lMerged;
}

TwoWayDiscoveryFrameOptions IoHomeController::resolveTwoWayDiscoveryOptions(
    IoHomeCommand iRequestedCommand,
    const TwoWayDiscoverySettings &iSettings) const
{
    IoHomeCommand lCommand = iRequestedCommand;
    switch (iSettings.command)
    {
    case TwoWayDiscoveryCommandMode::Discover28:
        lCommand = IoHomeCommand::DiscoverRequest;
        break;
    case TwoWayDiscoveryCommandMode::Discover2E:
        lCommand = IoHomeCommand::Discover2ERequest;
        break;
    case TwoWayDiscoveryCommandMode::DiscoverSPE:
        lCommand = IoHomeCommand::DiscoverSPERequest;
        break;
    case TwoWayDiscoveryCommandMode::Automatic:
    default:
        break;
    }

    TwoWayDiscoveryFrameOptions lOptions = referenceTwoWayDiscoveryOptions(lCommand);
    switch (iSettings.destination)
    {
    case TwoWayDiscoveryDestinationMode::RemoteController:
        lOptions.command=IoHomeCommand::DiscoverRequest;
        lOptions.destination=0x00FFFB;
        break;
    case TwoWayDiscoveryDestinationMode::DiscoverAll:
        lOptions.destination = 0x00003B;
        break;
    case TwoWayDiscoveryDestinationMode::DiscoverAlt:
        lOptions.destination = 0x00003F;
        break;
    case TwoWayDiscoveryDestinationMode::LightingDiscoverAll:
        lOptions.destination = 0x0001BB;
        break;
    case TwoWayDiscoveryDestinationMode::LightingDiscoverAlt:
        lOptions.destination = 0x0001BF;
        break;
    default:
        break;
    }
    if (iSettings.ack != TwoWayDiscoveryFlagMode::Automatic)
        lOptions.ackCapable = iSettings.ack == TwoWayDiscoveryFlagMode::On;
    if (iSettings.lowPower != TwoWayDiscoveryFlagMode::Automatic)
        lOptions.lowPower = iSettings.lowPower == TwoWayDiscoveryFlagMode::On;
    switch (iSettings.preamble)
    {
    case TwoWayDiscoveryPreambleMode::Long:
        lOptions.preamble = IOHC_PREAMBLE_LONG;
        break;
    case TwoWayDiscoveryPreambleMode::Normal:
        lOptions.preamble = normal2WStartPreamble();
        break;
    case TwoWayDiscoveryPreambleMode::Short:
        lOptions.preamble = IOHC_PREAMBLE_SHORT;
        break;
    default:
        lOptions.preamble=lOptions.lowPower?mLowPower2WWakePreamble:normal2WStartPreamble();
        break;
    }
    lOptions.listenChannels = iSettings.listenChannels == TwoWayDiscoveryListenChannels::All
                                  ? TwoWayDiscoveryListenChannels::All
                                  : TwoWayDiscoveryListenChannels::PreferAlternateRecentAware;
    return lOptions;
}

bool IoHomeController::buildTwoWayDiscoveryFrame(
    IoHomeFrame &oFrame,
    uint32_t iSrcNodeId,
    const TwoWayDiscoveryFrameOptions &iOptions,
    const uint8_t iSystemKey[16],
    const uint8_t iChallenge[6])
{
    return ::build2WDiscoveryFrame(oFrame, iSrcNodeId, iOptions, iSystemKey, iChallenge);
}

bool IoHomeController::buildTwoWayDiscoveryConfirmationFrame(
    IoHomeFrame &oFrame, uint32_t iSrcNodeId, uint32_t iDestNodeId,
    bool iLowPower, PairingDiscoverConfirmMode iMode)
{
    if (iMode == PairingDiscoverConfirmMode::Skip)
        return false;

    oFrame.init();
    oFrame.setStart2W();
    oFrame.setLowPower(iLowPower);
    // Captured low-power receivers use CTRL1=0x20 even in SendWithAck mode.
    // Always-alive receivers can explicitly request ACK with CTRL1=0x10.
    oFrame.setAckCapable(!iLowPower && iMode == PairingDiscoverConfirmMode::SendWithAck);
    oFrame.setSrcNode(iSrcNodeId);
    oFrame.setDestNode(iDestNodeId);
    oFrame.commandId = IoHomeCommand::Confirmation;
    oFrame.dataLen = 0;
    oFrame.hasHmac = false;
    return true;
}

bool IoHomeController::buildTwoWayPrivateProbePayload(
    uint8_t *oData, uint8_t &oLen, PrivateProbeShape iShape,
    uint8_t iFunctionId, uint8_t iSelectorOrBlock)
{
    if (!oData)
        return false;

    oData[0] = iFunctionId;
    switch (iShape)
    {
    case PrivateProbeShape::Function:
        oData[1] = 0x00;
        oData[2] = 0x00;
        oLen = 3;
        return true;
    case PrivateProbeShape::FunctionSubIndex:
        oData[1] = iSelectorOrBlock;
        oData[2] = 0x00;
        oLen = 3;
        return true;
    case PrivateProbeShape::StatusExtended:
        oData[1] = 0x80;
        oData[2] = iSelectorOrBlock;
        oData[3] = 0x00;
        oLen = 4;
        return true;
    default:
        return false;
    }
}

bool IoHomeController::decodeStatusUpdateOriginator(const IoHomeFrame &iFrame, uint8_t &oOriginator)
{
    if (ioHomeStatusUpdateKind(iFrame) != IoHomeStatusUpdateKind::Position ||
        iFrame.dataLen <= IOHC_STATUS_UPDATE_ORIGINATOR_OFFSET)
        return false;
    oOriginator = iFrame.data[IOHC_STATUS_UPDATE_ORIGINATOR_OFFSET];
    return true;
}

IoHomeController::IoHomeController()
    : mModule(nullptr), mOwnNodeId(0),
      mState(ControllerState::Idle), mStateTimer(0),
      mCurrentFreqIdx(0), mQueueHead(0), mQueueTail(0),
      mPairingChannel(0), mDiscoveredNodeId(0), mPairingKnownNodeId(0),
      mPairKeyExchangeAttempts(0), mPairKeyExchangeStartTime(0),
      mPairingFreqIdx(frequencyIndexForHz(kNormal2WTxFreqHz)), mDiscoverySweep(0), mPairingStartTime(0),
      mDiscoverySendPhase(DiscoverySendPhase::SetFrequency),
      mDiscoveryTimingTrace{},
      mDiscoverySPE(false),
      mPairing1WStage(0),
      mRequestedPairing1WMode(Pairing1WMode::RemoveAdd),
      mPairing1WMode(Pairing1WMode::RemoveAdd),
      mPairing1WBroadcastType(0), mDefault1WBroadcastType(0),
      mAuthSrcNodeId(0), mAuthChannelIdx(0),
      mStatusAckDestNodeId(0), mStatusAckFreqIdx(0),
      mPassiveMode(false), mPassivePairNodeId(0),
      mPassiveChallengeValid(false),
      mPassiveKeySniffStatus(PassiveKeySniffStatus::Idle),
      mPassiveKeyResult{},
      mPassiveKeySniffStartedAt(0),
      mPassiveKeySniffTimeoutMs(0),
      mKeyExtractArmed(false), mKeyExtractThrowawayId(0),
      mKeyExtractCandidateHubNodeId(0),
      mKeyExtractHubNodeId(0),
      mKeyExtractState(ControllerState::ExtractIdle),
      mKeyExtractArmedAt(0), mKeyExtractTimeoutMs(0),
      mKeyExtractStatus(KeyExtractStatus::Idle),
      mKeyExtractResult{},
      mGatewayMode(false), mGatewayNodeId(0),
      mGatewayState(ControllerState::GatewayIdle),
      mGatewayPeerNodeId(0),
      mGatewayMemCmd(0), mGatewayMemDataLen(0),
      mGatewayDiscoverFreqIdx(0),
      mScanIndex(0), mScanTargetNode(0),
      mRxScanLastSwitch(0), mRxScanIntervalUs(IOHC_RX_SCAN_INTERVAL_US),
      mRxScanEnabled(true), mLastResponseFreqIdx(0),
      mPairDiagnosticTraceEnabled(false),
      mLastPairDiagnosticTraceState(ControllerState::Idle)
{
#if defined(TEST_NATIVE)
    const bool lPayloadTemplateSelfTestOk = run2WPayloadTemplateSelfTest();
    assert(lPayloadTemplateSelfTestOk);
    (void)lPayloadTemplateSelfTestOk;
#endif

    memset(mSystemKey, 0, sizeof(mSystemKey));
    mRxParseFailCount = 0;
    memset(mCmdQueue, 0, sizeof(mCmdQueue));
    memset(mPairingChallenge, 0, sizeof(mPairingChallenge));
    memset(mPairSetConfigChallenge, 0, sizeof(mPairSetConfigChallenge));
    memset(mPairKeyTransferChallenge, 0, sizeof(mPairKeyTransferChallenge));
    memset(mPairPulledKey, 0, sizeof(mPairPulledKey));
    memset(mPairPullAuthChallenge, 0, sizeof(mPairPullAuthChallenge));
    memset(&mCurrentCmd, 0, sizeof(mCurrentCmd));
    memset(mAuthChallenge, 0, sizeof(mAuthChallenge));
    memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));
    memset(&mPassiveKeyResult, 0, sizeof(mPassiveKeyResult));
    memset(mKeyExtractChallenge, 0, sizeof(mKeyExtractChallenge));
    memset(mKeyExtractKey, 0, sizeof(mKeyExtractKey));
    memset(&mKeyExtractResult, 0, sizeof(mKeyExtractResult));
    memset(mGatewayKey, 0, sizeof(mGatewayKey));
    clearGatewayPairedDevices();
    mPairSetConfigRequest.init();
    mPairLaunchKeyTransferFrame.init();
    mPairPulledKeyFrame.init();
    memset(mScanBuffer, 0, sizeof(mScanBuffer));
    mScanBufferHead = 0;
    mNetworkScanActive = false;
    memset(mNodeStats, 0, sizeof(mNodeStats));
}

const std::string IoHomeController::logPrefix() const
{
    return "IoHC-Ctrl";
}

void IoHomeController::init()
{
#if IOHC_TWO_WAY_TRACE_HEAP
    if (!mTwoWayTraceHeap && !mTwoWayTraceCount) {
        #if defined(ESP32) && defined(BOARD_HAS_PSRAM) && !defined(OPENKNX_DISABLE_PSRAM) && !defined(TEST_NATIVE)
        mTwoWayTraceHeap=ioHomeAllocateDiagnosticArray<TwoWayTracePoint,kTwoWayTraceCapacity>(ps_malloc);
        if(mTwoWayTraceHeap)
            logInfoP("2W trace storage=%s entries=%u bytes=%u",
                esp_ptr_external_ram(mTwoWayTraceHeap.get())?"psram":"internal_heap",
                unsigned(kTwoWayTraceCapacity),unsigned(sizeof(TwoWayTracePoint)*kTwoWayTraceCapacity));
#else
        mTwoWayTraceHeap=ioHomeAllocateDiagnosticArray<TwoWayTracePoint,kTwoWayTraceCapacity>(nullptr);
#endif
        if (!mTwoWayTraceHeap)
            logInfoP("2W trace allocation failed; retaining the latest event only");
    }
#endif
#if defined(RADIO_SX1262)
    logInfoP("SX1262 GPIOs: SCK=%d MISO=%d MOSI=%d NSS=%d RST=%d DIO1=%d BUSY=%d RF_SW=%d",
             IOHC_SPI_SCK, IOHC_SPI_MISO, IOHC_SPI_MOSI,
             IOHC_SPI_CS, IOHC_RADIO_RST, IOHC_RADIO_DIO1, IOHC_RADIO_BUSY,
#ifdef IOHC_RADIO_RF_SW
             IOHC_RADIO_RF_SW
#else
             -1
#endif
    );
    mRadio.init(IOHC_SPI_CS, IOHC_RADIO_RST, IOHC_RADIO_DIO1, IOHC_RADIO_BUSY);
#else
    logInfoP("SX1276 GPIOs: SCK=%d MISO=%d MOSI=%d NSS=%d RST=%d DIO0=%d DIO4=%d",
             IOHC_SPI_SCK, IOHC_SPI_MISO, IOHC_SPI_MOSI,
             IOHC_SPI_CS, IOHC_RADIO_RST, IOHC_RADIO_DIO0, IOHC_RADIO_DIO4);
#if defined(IOHC_RX_EDGE_TIMESTAMPS) && IOHC_RX_EDGE_TIMESTAMPS
#ifndef IOHC_RADIO_DIO2
#define IOHC_RADIO_DIO2 Radio::PIN_NOT_CONNECTED
#endif
    mRadio.init(IOHC_SPI_CS,IOHC_RADIO_RST,IOHC_RADIO_DIO0,IOHC_RADIO_DIO4,IOHC_RADIO_DIO2,true);
#else
    mRadio.init(IOHC_SPI_CS, IOHC_RADIO_RST, IOHC_RADIO_DIO0, IOHC_RADIO_DIO4);
#endif
#endif
    mState = ControllerState::Idle;
    mWaitingFinalResponse = false;
    mSawChallenge = false;
    mResponseTimeoutMs = IOHC_RX_TIMEOUT_MS;
    mRetryAtMs = 0;
    mExchangeStartMs = 0;
    mRfDutyBudget.advance(millis());
    resetDutyToBuildDefault(); // Debug defaults to bypass; release defaults to budget enforcement.
    logInfoP("2W wake belief: %s; normal directed START preamble: %s=%u",
             mDiagnostic2WWakeBelief ? "on" : "off",
             mDiagnostic2WStartPreamble == 0 ? "auto" : "override",
             static_cast<unsigned>(normal2WStartPreamble()));
}

void IoHomeController::setModule(IoHomecontrol *iModule)
{
    if (mModule != iModule) {
        clearInboundStatus("module_changed");
        mOneWayModes.reset();
        mAutomationLocks.reset();
        mFavorites.reset();
        for (auto &poll : mAutomationPriorityPolls) poll = {};
    }
    mModule = iModule;
}

void IoHomeController::setOwnNodeId(uint32_t iNodeId)
{
    if(iNodeId!=mOwnNodeId){clearInboundStatus("local_identity_changed");invalidateImmediateReply();}
    if(mOwnNodeId!=(iNodeId&0x00FFFFFF)) {
        mOneWayModes.reset();mAutomationLocks.reset();mFavorites.reset();
        for (auto &poll : mAutomationPriorityPolls) poll = {};
        mRfAccessPolicy.off();
        if(mKeyExtractArmed)stopKeyExtraction();
        if(mModule)for(uint8_t i=0;i<IOHC_ChannelCount;++i)
            if(auto *channel=mModule->getChannel(i))channel->clearLastDeviceEvent();
    }
    mOwnNodeId = iNodeId & 0x00FFFFFF;
}

uint32_t IoHomeController::getOwnNodeId() const
{
    return mOwnNodeId;
}

void IoHomeController::observeForeignController(uint32_t node)
{
    if(node&&node==mOwnNodeId&&!twoWayIdentityCollision()) {
        mRfAccessPolicy.off();mIdentityCollisionNode=node;
        if(!mCollisionFirst.valid) {
            mCollisionFirst.valid=true;mCollisionFirst.own=mOwnNodeId;mCollisionFirst.src=node;
            mCollisionFirst.timeMs=millis();mCollisionFirst.controllerState=uint8_t(mState);
            mCollisionFirst.boot=mModule?mModule->diagnosticBootId():0;
            mCollisionFirst.session=mModule?mModule->diagnosticSession():0;
        }
        printCollisionFirst(); // explicit known provisioning conflict; PHY provenance remains false
    }
}

RadioReceiveEvidence IoHomeController::receiveEvidence(uint8_t length) const
{
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    return mRadio.lastReceiveEvidence();
#else
    RadioReceiveEvidence e;e.length=length;e.rssiDbm=mRadio.lastRssi();e.irq=mRadio.lastIrqStatus();
    e.frequencyHz=mCurrentFreqIdx<IOHC_NUM_FREQUENCIES?IOHC_FREQUENCIES[mCurrentFreqIdx]:0;
    e.readTimestampUs=micros();e.timestampValid=true;e.controllerProtocolByteContract=true;
#ifdef TEST_NATIVE
    e.hardwareCrcChecked=mRadio.testRxCrcChecked;e.hardwareCrcValid=mRadio.testRxCrcValid;
    e.fifoOverrun=mRadio.testRxFifoOverrun;e.truncated=mRadio.testRxTruncated;
#else
    // SX1262 readPacket returns a software-CRC validated frame in soft-PHY,
    // or a hardware CRC/RX_DONE accepted frame. Do not claim unchecked RX valid.
    e.hardwareCrcEnabled=!mRadio.softwarePhyEnabled();
    e.hardwareCrcChecked=mRadio.softwarePhyEnabled() || (e.irq&SX1262_IRQ_RX_DONE);
    e.hardwareCrcValid=e.hardwareCrcChecked && !(e.irq&SX1262_IRQ_CRC_ERR);
#endif
    return e;
#endif
}

void IoHomeController::observeReceivedIdentity(const IoHomeFrame &frame,const RadioReceiveEvidence &rx,RadioState state)
{
    if((frame.ctrlByte0&IOHC_CTRL0_MODE_1W)||frame.getSrcNodeId()!=mOwnNodeId||!mOwnNodeId||twoWayIdentityCollision())return;
    if(!rx.admissible()||!rx.timestampValid||!rx.controllerProtocolByteContract||!rx.transportCrcValid()) {
        logInfoP("IOHC_COLLISION_REJECTED src=%06X reason=unqualified_RX checked=%u valid=%u fifo=%u truncated=%u",frame.getSrcNodeId(),rx.hardwareCrcChecked,rx.hardwareCrcValid,rx.fifoOverrun,rx.truncated);
        return;
    }
    mIdentityCollisionNode=mOwnNodeId;mRfAccessPolicy.off();
    if(!mCollisionFirst.valid) {
        auto &p=mCollisionFirst;p.valid=true;p.phyRx=true;p.timeMs=millis();p.own=mOwnNodeId;p.src=frame.getSrcNodeId();p.dst=frame.getDestNodeId();
        p.command=uint8_t(frame.commandId);p.ctrl0=frame.ctrlByte0;p.ctrl1=frame.ctrlByte1;p.frequency=rx.frequencyHz;p.rssi=rx.rssiDbm;p.length=rx.length;
        p.irq=rx.irq;p.rxReadUs=rx.readTimestampUs;p.crcChecked=rx.hardwareCrcChecked;p.crcValid=rx.hardwareCrcValid;p.fifoOverrun=rx.fifoOverrun;p.truncated=rx.truncated;
        p.radioState=uint8_t(state);p.controllerState=uint8_t(mState);p.localTransaction=mTwoWaySessionId;
        if (mAttemptTxDoneValid) {
            p.localTxIdLow = uint32_t(mTwoWayTxId);
            p.txEndToReadUs = uint32_t(rx.readTimestampUs - mAttemptTxDoneUs);
            p.recentOwnTx = p.txEndToReadUs < 100000U;
        }
        p.boot=mModule?mModule->diagnosticBootId():0;p.session=mModule?mModule->diagnosticSession():0;
#if defined(RADIO_SX1262) && !defined(TEST_NATIVE)
        p.softwarePhy=mRadio.softwarePhyEnabled();
#endif
    }
    printCollisionFirst(); // synchronous once, before the ordinary ring can overwrite this RX
}

void IoHomeController::printCollisionFirst() const
{
    const auto &p=mCollisionFirst;
    if(!p.valid){logInfoP("IOHC_COLLISION_FIRST available=0 collision=%u",twoWayIdentityCollision());return;}
    logInfoP("IOHC_COLLISION_FIRST boot=%lu session=%lu ms=%lu own=%06X src=%06X dst=%06X cmd=%02X ctrl=%02X/%02X RF=%lu RSSI=%d crc_checked=%u crc_valid=%u software_phy=%u irq=%04X fifo_overrun=%u truncated=%u len=%u radio_state=%u controller_state=%u recent_own_tx=%u transaction=%llu tx_id_low32=%lu tx_end_to_read_us=%lu rx_read_us=%lu is_phy_rx=%u origin=%s physical_sender=unresolved immutable=1 action=block_2W_no_autoclear",
        (unsigned long)p.boot,(unsigned long)p.session,(unsigned long)p.timeMs,p.own,p.src,p.dst,p.command,p.ctrl0,p.ctrl1,(unsigned long)p.frequency,p.rssi,p.crcChecked,p.crcValid,p.softwarePhy,p.irq,p.fifoOverrun,p.truncated,p.length,p.radioState,p.controllerState,p.recentOwnTx,(unsigned long long)p.localTransaction,(unsigned long)p.localTxIdLow,(unsigned long)p.txEndToReadUs,(unsigned long)p.rxReadUs,p.phyRx,p.phyRx?"rx_observed":"explicit_known_identity_conflict");
}

void IoHomeController::printVerificationEvidence() const
{
    const auto &v=mVerification;
    logInfoP("IOHC_VERIFY session=%lu node=%06X result=%s tx_start=%u tx_done=%u rx_ready=%u challenge=%u auth_tx=%u final_2f=%u peer_no_reply=%u transaction=%llu tx_id_low32=%lu frequency=%lu charged_airtime_own_ms=%lu duty_used_own_ms=%lu duty_limit_ms=%lu admission_mode=%u sinceMs=%lu",
        (unsigned long)(mModule?mModule->diagnosticSession():0),v.node,v.name(),!!(v.flags&1),!!(v.flags&2),!!(v.flags&4),!!(v.flags&8),!!(v.flags&16),!!(v.flags&32),v.peerNoReply(),(unsigned long long)v.transaction,(unsigned long)v.txIdLow,
        (unsigned long)v.frequency,(unsigned long)v.chargedMs,(unsigned long)v.usedMs,(unsigned long)v.limitMs,v.mode,(unsigned long)v.startMs);
}

void IoHomeController::setSystemKey(const uint8_t *iKey)
{
    if (std::memcmp(mSystemKey, iKey, 16)) {
        mOneWayModes.reset();
        mAutomationLocks.reset();
        mFavorites.reset();
        for (auto &poll : mAutomationPriorityPolls) poll = {};
        mRfAccessPolicy.off();
        if (mKeyExtractArmed) stopKeyExtraction();
    }
    memcpy(mSystemKey, iKey, 16);
}

const uint8_t *IoHomeController::getSystemKey() const
{
    return mSystemKey;
}

void IoHomeController::setOneWayBroadcastType(uint8_t iBroadcastType)
{
    mDefault1WBroadcastType = iBroadcastType & 0x3F;
}

uint8_t IoHomeController::getOneWayBroadcastType() const
{
    return mDefault1WBroadcastType;
}

uint32_t IoHomeController::oneWayBroadcastTarget(uint8_t iBroadcastType) const
{
    return static_cast<uint32_t>(((static_cast<uint16_t>(iBroadcastType & 0x3F) << 6) | 0x003F) & 0x00FFFF);
}

uint8_t IoHomeController::pairing1WAddDestinationCount() const
{
    const OneWayPairingProfile &lProfile = pairing1WProfile();
    if (mPairing1WEnrollmentDestinationPolicy != OneWayEnrollmentDestinationPolicy::Automatic)
        return 1U;
    if (lProfile.addClasses == nullptr)
        return 1U;
    if (mPairing1WEnrollmentClassMask == IOHC_1W_ENROLL_CLASS_INTERIOR)
        return 2U;

    uint8_t lCount = 0;
    for (uint8_t i = 0; i < lProfile.addClassCount; i++)
    {
        if ((mPairing1WEnrollmentClassMask & (1U << i)) != 0)
            lCount++;
    }
    return lCount > 0 ? lCount : lProfile.addClassCount;
}

uint32_t IoHomeController::pairing1WAddDestination() const
{
    const OneWayPairingProfile &lProfile = pairing1WProfile();
    if (mPairing1WEnrollmentDestinationPolicy == OneWayEnrollmentDestinationPolicy::All)
        return oneWayBroadcastTarget(0);
    if (mPairing1WEnrollmentDestinationPolicy == OneWayEnrollmentDestinationPolicy::Typed)
        return oneWayBroadcastTarget(mPairing1WBroadcastType);
    if (lProfile.fixedAddDestination != 0)
        return lProfile.fixedAddDestination;
    if (lProfile.addClasses == nullptr)
        return oneWayBroadcastTarget(mPairing1WBroadcastType);

    static constexpr IoHomeDeviceType kInteriorClasses[] = {
        IoHomeDeviceType::Blind, IoHomeDeviceType::VenetianBlind};
    if (mPairing1WEnrollmentClassMask == IOHC_1W_ENROLL_CLASS_INTERIOR)
        return oneWayBroadcastTarget(static_cast<uint8_t>(
            kInteriorClasses[mPairing1WAddDestinationIndex % 2U]));

    uint8_t lSelectedIndex = 0;
    for (uint8_t i = 0; i < lProfile.addClassCount; i++)
    {
        if ((mPairing1WEnrollmentClassMask & (1U << i)) == 0)
            continue;
        if (lSelectedIndex == mPairing1WAddDestinationIndex)
            return oneWayBroadcastTarget(static_cast<uint8_t>(lProfile.addClasses[i]));
        lSelectedIndex++;
    }
    return oneWayBroadcastTarget(static_cast<uint8_t>(lProfile.addClasses[0]));
}

const IoHomeController::OneWayPairingProfile &IoHomeController::oneWayPairingProfileGeneric()
{
    static const OneWayPairingProfile kGeneric = {
        "generic",
        0,        // remove destination follows the configured broadcast type
        0x00003F, // finalizer (only used when explicitly enabled)
        nullptr,  // add destination follows the configured broadcast type
        1,
        0,
    };
    return kGeneric;
}

const IoHomeController::OneWayPairingProfile &IoHomeController::oneWayPairingProfileVeluxKli()
{
    // Observed KLI 310 enrollment ring: REMOVE goes to All, then the same
    // logical ADD (and the same rolling sequence) is repeated to the three
    // captured product classes. A real KLI sends CTRL1=0x00 on both.
    static constexpr IoHomeDeviceType kAddClasses[] = {
        IoHomeDeviceType::RollerShutter,
        IoHomeDeviceType::Awning,
        IoHomeDeviceType::DualShutter,
    };
    static const OneWayPairingProfile kVeluxKli = {
        "velux-kli",
        0x00003F,
        0x00003F,
        kAddClasses,
        static_cast<uint8_t>(sizeof(kAddClasses) / sizeof(kAddClasses[0])),
        0,
    };
    return kVeluxKli;
}

const IoHomeController::OneWayPairingProfile &IoHomeController::oneWayPairingProfileSomfy()
{
    // Smoove corpus and laberning/home_io_control issue #147 both show
    // 0x39/0x30 to ALL (00003F), independent of the controlled device class.
    static const OneWayPairingProfile kSomfy = {
        "somfy-remote", 0x00003F, 0x00003F, nullptr, 1, 0x00003F,
    };
    return kSomfy;
}

const IoHomeController::OneWayPairingProfile &IoHomeController::pairing1WProfile() const
{
    switch (mPairing1WProfileId)
    {
    case OneWayPairingProfileId::VeluxKli: return oneWayPairingProfileVeluxKli();
    case OneWayPairingProfileId::SomfyRemote: return oneWayPairingProfileSomfy();
    default: return oneWayPairingProfileGeneric();
    }
}

uint32_t IoHomeController::pairing1WRemoveDestination() const
{
    if (mPairing1WEnrollmentDestinationPolicy == OneWayEnrollmentDestinationPolicy::All)
        return oneWayBroadcastTarget(0);
    if (mPairing1WEnrollmentDestinationPolicy == OneWayEnrollmentDestinationPolicy::Typed)
        return oneWayBroadcastTarget(mPairing1WBroadcastType);
    const OneWayPairingProfile &lProfile = pairing1WProfile();
    return lProfile.removeDestination != 0 ? lProfile.removeDestination
                                           : oneWayBroadcastTarget(mPairing1WBroadcastType);
}

uint32_t IoHomeController::pairing1WFinalizerDestination() const
{
    return pairing1WProfile().finalizerDestination;
}

IoHomeController::OneWayPairingDestinationPreview
IoHomeController::oneWayPairingDestinationPreview(IoHomecontrolChannel *iChannel) const
{
    const uint8_t lType = iChannel ? iChannel->getConfigured1WBroadcastType() : 0;
    IoHomecontrolChannel *lIdentity = oneWayProfileForChannel(iChannel);
    const uint8_t lManufacturer = lIdentity ? lIdentity->getOneWayControllerManufacturer() : 0;
    const OneWayPairingProfile &lProfile =
        lManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Velux)
            ? oneWayPairingProfileVeluxKli()
            : lManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Somfy)
                  ? oneWayPairingProfileSomfy() : oneWayPairingProfileGeneric();
    const OneWayEnrollmentDestinationPolicy lPolicy = iChannel
        ? iChannel->getConfigured1WEnrollmentDestinationPolicy()
        : OneWayEnrollmentDestinationPolicy::Automatic;
    if (lPolicy != OneWayEnrollmentDestinationPolicy::Automatic)
    {
        const uint32_t lDestination = oneWayBroadcastTarget(
            lPolicy == OneWayEnrollmentDestinationPolicy::All ? 0 : lType);
        return {lProfile.name, lDestination, lDestination, 1};
    }
    const uint32_t lRemove = lProfile.removeDestination != 0
                                 ? lProfile.removeDestination : oneWayBroadcastTarget(lType);
    if (lProfile.fixedAddDestination != 0)
        return {lProfile.name, lRemove, lProfile.fixedAddDestination, 1};
    if (lProfile.addClasses == nullptr)
        return {lProfile.name, lRemove, oneWayBroadcastTarget(lType), 1};
    const uint8_t lMask = effectiveOneWayEnrollmentClassMask(iChannel);
    if (lMask == IOHC_1W_ENROLL_CLASS_INTERIOR)
        return {lProfile.name, lRemove,
                oneWayBroadcastTarget(static_cast<uint8_t>(IoHomeDeviceType::Blind)), 2};
    uint8_t lFirst = 0xFF;
    uint8_t lCount = 0;
    for (uint8_t i = 0; i < lProfile.addClassCount; ++i)
    {
        if ((lMask & (1U << i)) == 0) continue;
        if (lFirst == 0xFF) lFirst = i;
        ++lCount;
    }
    if (lFirst == 0xFF)
        return {lProfile.name, lRemove,
                oneWayBroadcastTarget(static_cast<uint8_t>(lProfile.addClasses[0])),
                lProfile.addClassCount};
    return {lProfile.name, lRemove,
            oneWayBroadcastTarget(static_cast<uint8_t>(lProfile.addClasses[lFirst])), lCount};
}

uint8_t IoHomeController::oneWayBroadcastTypeForEtsDeviceType(uint8_t iEtsDeviceType)
{
    // The reference implementation sends to the protocol class passed by the
    // caller. Our ETS values describe application roles, so translate them
    // explicitly instead of treating them as protocol values.
    switch (iEtsDeviceType)
    {
    case 1:  return static_cast<uint8_t>(IoHomeDeviceType::RollerShutter);
    case 2:  return static_cast<uint8_t>(IoHomeDeviceType::WindowOpener);
    case 3:  return static_cast<uint8_t>(IoHomeDeviceType::Awning);
    case 4:  return static_cast<uint8_t>(IoHomeDeviceType::GarageOpener);
    case 5:  return static_cast<uint8_t>(IoHomeDeviceType::HeatingTempInterface);
    case 6:  return static_cast<uint8_t>(IoHomeDeviceType::Light);
    case 7:  return static_cast<uint8_t>(IoHomeDeviceType::GateOpener);
    case 8:  return static_cast<uint8_t>(IoHomeDeviceType::Lock);
    case 9:  return static_cast<uint8_t>(IoHomeDeviceType::HorizontalAwning);
    case 10: return static_cast<uint8_t>(IoHomeDeviceType::CurtainTrack);
    case 11: return static_cast<uint8_t>(IoHomeDeviceType::VentilationPoint);
    case 12: return static_cast<uint8_t>(IoHomeDeviceType::OnOffSwitch);
    case 0:
    default:
        return static_cast<uint8_t>(IoHomeDeviceType::Unknown); // type 0 = all
    }
}

uint8_t IoHomeController::oneWayAceiForManufacturer(uint8_t iManufacturer)
{
    return iManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Velux)
               ? IOHC_ACEI_1W_VELUX
               : IOHC_ACEI_1W;
}

uint16_t IoHomeController::oneWayRepeatPreambleForManufacturer(uint8_t iManufacturer)
{
    return iManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Velux)
               ? IOHC_PREAMBLE_SHORT
               : IOHC_PREAMBLE_LONG;
}

OneWayCopyShape IoHomeController::oneWayCopyShape(OneWayPowerClass iPowerClass,
                                                   uint8_t iManufacturer,
                                                   uint8_t iCopyIndex, uint16_t wakePreamble)
{
    const bool somfyLike = iManufacturer == uint8_t(IoHomeManufacturer::Somfy) ||
                           iManufacturer == uint8_t(IoHomeManufacturer::Unknown);
    if (wakePreamble && iPowerClass == OneWayPowerClass::Automatic && somfyLike)
        iPowerClass = OneWayPowerClass::LowPower;
    switch (iPowerClass)
    {
    case OneWayPowerClass::ShortBurst:
        return {IOHC_PREAMBLE_NORMAL_START, false};
    case OneWayPowerClass::WakeBurst:
        return iCopyIndex==0
            ? OneWayCopyShape{static_cast<uint16_t>(wakePreamble?wakePreamble:ioHomePreambleForDurationMs(515)),true}
            : OneWayCopyShape{IOHC_PREAMBLE_NORMAL_START,false};
    case OneWayPowerClass::AlwaysAlive:
        return {IOHC_PREAMBLE_NORMAL_START, false};
    case OneWayPowerClass::LowPower:
        return iCopyIndex == 0
                   ? OneWayCopyShape{static_cast<uint16_t>(wakePreamble ? wakePreamble : IOHC_PREAMBLE_LONG), true}
                   : OneWayCopyShape{IOHC_PREAMBLE_NORMAL_START, false};
    case OneWayPowerClass::Automatic:
    default:
        // Issue #74 provides the first confirmed KUX 110 enrollment: the
        // mains-powered VELUX receiver accepted 32/32/32/32 and had ignored
        // the legacy long-preamble shape. Use that proven profile by default;
        // solar/battery products remain explicitly selectable as LowPower.
        if (iManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Velux))
            return {IOHC_PREAMBLE_NORMAL_START, false};

        // Preserve the established shape for manufacturers without matching
        // hardware evidence.
        return {static_cast<uint16_t>(iCopyIndex == 0 ? IOHC_PREAMBLE_LONG
                                                      : oneWayRepeatPreambleForManufacturer(iManufacturer)),
                false};
    }
}

bool IoHomeController::somfyOneWayWakeWarning(OneWayPowerClass power, uint8_t manufacturer, uint16_t wakeMs)
{
    return manufacturer == static_cast<uint8_t>(IoHomeManufacturer::Somfy) && wakeMs >= 520 &&
        (power == OneWayPowerClass::Automatic || power == OneWayPowerClass::LowPower ||
         power == OneWayPowerClass::WakeBurst);
}

const char *IoHomeController::oneWayPowerClassName(OneWayPowerClass iPowerClass)
{
    switch (iPowerClass)
    {
    case OneWayPowerClass::ShortBurst: return "short-burst";
    case OneWayPowerClass::WakeBurst: return "wake-burst-515ms";
    case OneWayPowerClass::AlwaysAlive: return "always-alive";
    case OneWayPowerClass::LowPower: return "low-power";
    case OneWayPowerClass::Automatic:
    default: return "automatic";
    }
}

ControllerState IoHomeController::state() const
{
    return mState;
}

int16_t IoHomeController::lastRssi() const
{
    return mRadio.lastRssi();
}

Radio &IoHomeController::radio()
{
    return mRadio;
}

const Radio &IoHomeController::radio() const
{
    return mRadio;
}

RadioError IoHomeController::startReceive(bool iBlocking)
{
#if defined(RADIO_SX1262)
    const RadioError lError = iBlocking ? mRadio.startReceiveBlocking() : mRadio.startReceive();
#else
    (void)iBlocking;
    const RadioError lError = mRadio.startReceive();
#endif
    if (lError != RadioError::None && lError != RadioError::Busy)
        mRfAccessPolicy.off();
    if(lError==RadioError::None)mRxHold.reset();
    return lError;
}

uint8_t IoHomeController::uiOpenPercentToRawClosedPercent(uint8_t iUiOpenPercent)
{
    if (iUiOpenPercent > 100)
        iUiOpenPercent = 100;
    return static_cast<uint8_t>(100U - iUiOpenPercent);
}

uint16_t IoHomeController::rawClosedPercentToOneWayMain(uint8_t iRawClosedPercent)
{
    if (iRawClosedPercent > 100)
        iRawClosedPercent = 100;
    return static_cast<uint16_t>(static_cast<uint16_t>(iRawClosedPercent) * 2U) << 8;
}

void IoHomeController::sleep()
{
    clearInboundStatus("sleep");invalidateImmediateReply();
    if(mState==ControllerState::AuthSendChallenge || mState==ControllerState::AuthWaitResponse ||
       mState==ControllerState::StatusAckSend || mState==ControllerState::StatusAckTxWait)mState=ControllerState::Idle;
    mRadio.sleep();
}

// --- Command queue ---

bool IoHomeController::sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                   IoHomeCommand iCmd, uint8_t iParam)
{
    return sendCommand(iDestNodeId, iEncKey, iCmd, iParam, 0xFF, 0xFF);
}

bool IoHomeController::sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                   IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2)
{
    return sendCommand(iDestNodeId, iEncKey, iCmd, iParam, iParam2, 0xFF);
}

bool IoHomeController::sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                   IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2, uint8_t iParam3)
{
    return sendCommand(iDestNodeId, iEncKey, iCmd, iParam, iParam2, iParam3,
                       0);
}

bool IoHomeController::sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                   IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2, uint8_t iParam3,
                                   uint8_t iMaxAttempts)
{
    return sendCommandInternal(iDestNodeId, iEncKey, iCmd, iParam, iParam2,
                               iParam3, iMaxAttempts, false);
}

uint32_t IoHomeController::backgroundPollPauseRemaining() const
{
    const uint32_t now=millis();
    return mBackgroundPollPauseUntil&&int32_t(now-mBackgroundPollPauseUntil)<0?mBackgroundPollPauseUntil-now:0;
}
bool IoHomeController::pauseBackgroundPolls(uint32_t durationMs)
{
    if(durationMs>300000U)return false;
    if(!durationMs)mBackgroundPollPauseUntil=0;
    else if(durationMs>backgroundPollPauseRemaining())mBackgroundPollPauseUntil=millis()+durationMs;
    logInfoP("IOHC_POLL_PAUSE remaining_ms=%lu volatile=1 duty_budget_unchanged=1 resume=owner_epoch_revalidated",(unsigned long)backgroundPollPauseRemaining());
    return true;
}
bool IoHomeController::normalDutyMode() const {return !mRfAccessPolicy.bypass(millis());}
bool IoHomeController::debugRfLimitsBypassed() const {return mRfAccessPolicy.debugBypass(millis());}
bool IoHomeController::diagnosticRfAdmissionAllowed() const {return normalDutyMode() || debugRfLimitsBypassed();}

bool IoHomeController::sendBackgroundCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                             IoHomeCommand iCmd, uint8_t iParam,
                                             uint16_t iParam2, uint8_t iParam3,
                                             uint8_t iMaxAttempts)
{
    if(iCmd==IoHomeCommand::Private&&iParam==3&&backgroundPollPauseRemaining())return false;
    return sendCommandInternal(iDestNodeId, iEncKey, iCmd, iParam, iParam2,
                               iParam3, iMaxAttempts, true);
}

bool IoHomeController::sendStatusPoll(IoHomecontrolChannel *channel, bool tracked,
                                     uint16_t mask, uint8_t value, uint8_t attempts, uint8_t reason)
{
    if(channel&&IoHomePilotWire::identity(channel->getProtocolIdentity()))return false;
    if(reason==0xFF)reason=tracked?1:0;
    if(reason!=3&&backgroundPollPauseRemaining())return false;
    if (!channel || !channel->isPaired() || channel->is1W() || channelIndexFor(channel)>=IOHC_ChannelCount)
        return false;
    return sendCommandInternal(channel->getNodeId(), channel->getEncryptionKey(),
        IoHomeCommand::Private, 3, mask, value, attempts, true, 0xFF, channel, tracked,reason);
}

bool IoHomeController::verifyKnownNetworkNode(uint32_t iNodeId, const uint8_t *iKey,
                                               uint8_t iFrequencyIndex)
{
    mVerification=IoHomeVerificationEvidence{};mVerification.node=iNodeId;mVerification.startMs=millis();
    mVerification.result=IoHomeVerificationEvidence::Result::Queued;
    if(twoWayIdentityCollision()){mVerification.result=IoHomeVerificationEvidence::Result::Collision;return false;}
    const bool queued=sendCommandInternal(iNodeId, iKey, IoHomeCommand::Discover2ERequest,
                               0x02, 0xFF, 0xFF, 1, true, iFrequencyIndex);
    if(!queued)mVerification.result=IoHomeVerificationEvidence::Result::QueueBusy;
    return queued;
}

bool IoHomeController::sendCommandInternal(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                           IoHomeCommand iCmd, uint8_t iParam,
                                           uint16_t iParam2, uint8_t iParam3,
                                           uint8_t iMaxAttempts, bool iBackground,
                                           uint8_t iFrequencyIndex, IoHomecontrolChannel *pollOwner, bool tracked, uint8_t pollReason)
{
    if(iCmd==IoHomeCommand::SubscribeEvent)return false; // use the bound typed API
    if(iCmd==IoHomeCommand::WritePrivate){
        auto *channel=channelForNode(iDestNodeId);
        if(!channel||!iEncKey||std::memcmp(iEncKey,channel->getEncryptionKey(),16))return false;
        if(iParam==0x03)return requestHeatingRegister(channel,0x0103,true,iParam2/10.f,iBackground);
        if(iParam==0x04)return requestHeatingRegister(channel,0x0100,true,iParam2,iBackground);
        if(iParam==0x06)return requestHeatingRegister(channel,0x0106,true,iParam2,iBackground);
        if(iParam==0x0C)return requestHeatingRegister(channel,0x012C,false,0,iBackground);
        if(iParam==0x00)return requestHeatingRegister(channel,0x0130,false,0,iBackground);
        // Presence remains a separate legacy 0110 function. No capture qualifies
        // its write/readback here; never remap it to occupancy or window state.
        return false;
    }
    if (iCmd == IoHomeCommand::WritePrivate && iParam == 0x03)
    {
        if (iParam2 < IOHC_COZY_TEMP_MIN_TENTHS || iParam2 > IOHC_COZY_TEMP_MAX_TENTHS)
            return false;
    }
    else if (iParam2 > 0xFF)
    {
        return false;
    }

    const auto *targetChannel = channelForNode(iDestNodeId);
    if (iCmd == IoHomeCommand::Execute && targetChannel &&
        targetChannel->getProtocolIdentity().valid &&
        ioHomeRequiresQualifiedApplianceControls(targetChannel->getProtocolIdentity().profile)) return false;
    if (iCmd == IoHomeCommand::Execute && targetChannel && !targetChannel->is1W() &&
        !ioHomeGarageCommandAllowed(targetChannel->getEffectiveProfileDescriptor(),
                                   targetChannel->garageEndpointsOnly(), iParam)) return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId;
    lEntry.encKey = iEncKey;
    lEntry.command = iCmd;
    lEntry.param = iParam;
    lEntry.param2 = iParam2;
    lEntry.param3 = iParam3;
    lEntry.oneWayButton = false;
    lEntry.oneWayButtonCode = 0;
    lEntry.oneWayRawExecute = false;
    lEntry.oneWayRawLen = 0;
    lEntry.oneWayBroadcastType = oneWayBroadcastTypeForNode(iDestNodeId);
    const OneWayCommandProfile lOneWayProfile = oneWayCommandProfileForType(lEntry.oneWayBroadcastType);
    IoHomecontrolChannel *lOneWayChannel = channelForNode(iDestNodeId);
    lEntry.oneWayAcei = lOneWayChannel && lOneWayChannel->is1W()
                            ? effectiveOneWayAcei(lOneWayChannel)
                            : lOneWayProfile.acei;
    lEntry.oneWayFp1 = lOneWayProfile.fp1;
    lEntry.oneWayFp2 = lOneWayProfile.fp2;
    if (iCmd == IoHomeCommand::Execute && iParam3 == 0xFF)
    {
        // Use the standard 14-byte 1W Execute layout by default.
        // The low-level Execute parameter is raw IOHC closedness percent:
        //   rawClosed=0 -> main=0000 (open)
        //   rawClosed=100 -> main=C800 (closed)
        // If a caller has UI/Home-Assistant-style open percentage, convert at
        // that boundary via uiOpenPercentToRawClosedPercent() before queuing.
        // The flag is ignored for 2W channels.
        lEntry.oneWayStandardExecute = true;
        if (iParam <= 100)
        {
            const uint8_t lRawClosedPercent = iParam;
            lEntry.oneWayMain = rawClosedPercentToOneWayMain(lRawClosedPercent);
            if (iParam2 != 0xFF)
            {
                lEntry.oneWayFp1 = 0x80;
                lEntry.oneWayFp2 = iParam2 * 2U;
            }
        }
        else if (iParam == 0xD8 && iParam2 == 0x03)
        {
            lEntry.oneWayMain = IOHC_POSITION_VENT;
        }
        else
        {
            lEntry.oneWayMain = static_cast<uint16_t>(iParam) << 8;
        }
    }
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = (iCmd == IoHomeCommand::Execute && lOneWayChannel)
                                           ? effectiveOneWayDestinationMode(lOneWayChannel)
                                           : OneWayDestinationMode::ProfileTyped;
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex = 0xFF;
    if(((iCmd==IoHomeCommand::Private&&iParam==3&&iParam2==0xFF&&iParam3==0xFF)||
        (iCmd==IoHomeCommand::Execute&&iParam==0xD2))&&lOneWayChannel&&!lOneWayChannel->is1W()) {
        lEntry.sourceChannelIndex=channelIndexFor(lOneWayChannel);
        lEntry.productContextRevision=lOneWayChannel->productContextRevision();
        // Capture identity for battery evidence and short STOP ACKs without changing RF policy.
        std::memcpy(lEntry.managementKey,lOneWayChannel->getEncryptionKey(),16);
    }
    lEntry.twoWayTxFreqIdx = iFrequencyIndex;
    lEntry.retries = 0;
    lEntry.maxAttempts = iMaxAttempts;
    // A favourite/special Execute is not repeatable: a second "My" can undo
    // the first action. Repeatable movement and STOP commands keep the normal
    // operation-specific budget while there has been no response at all. Once a
    // challenge proves reception, the timeout state machine applies the much
    // stricter authenticated-but-unconfirmed resend policy below.
    if (iCmd == IoHomeCommand::Execute && iParam == 0xD8)
        lEntry.maxAttempts = 1;
    lEntry.retryReason = TwoWayRetryReason::Initial;
    if (pollOwner) {
        lEntry.pollReason=pollReason==0xFF?(tracked?1:0):pollReason;
        logInfoP("IOHC_POLL event=queued node=%06X poll_reason=%s epoch=%lu tx_started=0",pollOwner->getNodeId(),lEntry.pollReason==0?"scheduled":lEntry.pollReason==1?"tracking":lEntry.pollReason==2?"remote_followup":lEntry.pollReason==4?"predicted_end":lEntry.pollReason==5?"stop_settle":"manual",(unsigned long)pollOwner->statusPollEpoch());
        lEntry.sourceChannelIndex=channelIndexFor(pollOwner);
        lEntry.productContextRevision=pollOwner->productContextRevision();
        lEntry.ownedStatusPoll=true;
        lEntry.trackedStatusPoll=tracked;
        lEntry.statusPollEpoch=pollOwner->statusPollEpoch();
        std::memcpy(lEntry.managementKey,pollOwner->getEncryptionKey(),16);
        lEntry.encKey=pollOwner->getEncryptionKey();
    }
    lEntry.background = iBackground;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendChannelCommand(IoHomecontrolChannel *iChannel,
                                          IoHomeCommand iCmd, uint8_t iParam,
                                          uint8_t iParam2, uint8_t iParam3, uint8_t tiltAngle)
{
    if (!iChannel || !iChannel->is1W())
        return false;
    IoHomecontrolChannel *lProfileChannel = oneWayProfileForChannel(iChannel);
    if (!lProfileChannel || !lProfileChannel->hasOneWayControllerIdentity())
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iChannel->getNodeId(); // may be 0 for virtual/broadcast-only profiles
    lEntry.encKey = iChannel->getEncryptionKey();
    lEntry.command = iCmd;
    lEntry.param = iParam;
    lEntry.param2 = iParam2;
    lEntry.param3 = iParam3;
    lEntry.oneWayButton = false;
    lEntry.oneWayButtonCode = 0;
    lEntry.oneWayRawExecute = false;
    lEntry.oneWayRawLen = 0;
    lEntry.oneWayBroadcastType = iChannel->getConfigured1WBroadcastType();
    const OneWayCommandProfile lOneWayProfile = oneWayCommandProfileForType(lEntry.oneWayBroadcastType);
    lEntry.oneWayAcei = effectiveOneWayAcei(iChannel);
    lEntry.oneWayFp1 = lOneWayProfile.fp1;
    lEntry.oneWayFp2 = lOneWayProfile.fp2;
    if (iCmd == IoHomeCommand::Execute && iParam3 == 0xFF)
    {
        lEntry.oneWayStandardExecute = true;
        if (iParam <= 100)
        {
            const uint8_t lRawClosedPercent = iParam;
            lEntry.oneWayMain = rawClosedPercentToOneWayMain(lRawClosedPercent);
            if (iParam2 != 0xFF)
            {
                lEntry.oneWayFp1 = 0x80;
                lEntry.oneWayFp2 = iParam2 * 2U;
            }
        }
        else if (iParam == 0xD8 && iParam2 == 0x03)
        {
            lEntry.oneWayMain = IOHC_POSITION_VENT;
        }
        else
        {
            lEntry.oneWayMain = static_cast<uint16_t>(iParam) << 8;
        }
    }
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = iCmd == IoHomeCommand::Execute
                                           ? effectiveOneWayDestinationMode(iChannel)
                                           : OneWayDestinationMode::ProfileTyped;
    lEntry.oneWayExactDestination = 0;
    if (tiltAngle != 0xFF)
    {
        if (tiltAngle > 100 || iParam2 != 0xFF || !lEntry.oneWayStandardExecute ||
            (iParam > 100 && iParam != 0xD2) || !iChannel->oneWayExteriorTiltEnabled() ||
            oneWayDestinationForEntry(lEntry) != oneWayBroadcastTarget(static_cast<uint8_t>(IoHomeDeviceType::ExternalVenetianBlind)))
            return false;
        lEntry.oneWayExteriorTilt = true;
        lEntry.productContextRevision = iChannel->productContextRevision();
        lEntry.oneWayTiltAngle = tiltAngle;
    }
    lEntry.oneWayWhiteLedFast = !lEntry.oneWayExteriorTilt && lEntry.oneWayStandardExecute && iParam <= 100 && iParam2 == 0xFF &&
        iChannel->oneWayWhiteLedFastEnabled() &&
        oneWayDestinationForEntry(lEntry) == oneWayBroadcastTarget(static_cast<uint8_t>(IoHomeDeviceType::Light));
    lEntry.sourceChannelIndex = channelIndexFor(iChannel);
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendEstimatedStop(IoHomecontrolChannel *channel) {
    if(!sendChannelCommand(channel,IoHomeCommand::Execute,0xD2))return false;
    mCmdQueue[(mQueueHead+IOHC_CMD_QUEUE_SIZE-1)%IOHC_CMD_QUEUE_SIZE].estimatedStop=true;
    return true;
}

bool IoHomeController::sendOneWayButton(uint32_t iDestNodeId, const uint8_t *iEncKey, uint16_t iButtonCode)
{
    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId;
    lEntry.encKey = iEncKey;
    lEntry.command = IoHomeCommand::Execute;
    lEntry.param = 0xFF;
    lEntry.param2 = 0xFF;
    lEntry.param3 = 0xFF;
    lEntry.oneWayButton = true;
    lEntry.oneWayButtonCode = iButtonCode;
    lEntry.oneWayRawExecute = false;
    lEntry.oneWayRawLen = 0;
    lEntry.oneWayBroadcastType = oneWayBroadcastTypeForNode(iDestNodeId);
    const OneWayCommandProfile lOneWayProfile = oneWayCommandProfileForType(lEntry.oneWayBroadcastType);
    IoHomecontrolChannel *lOneWayChannel = channelForNode(iDestNodeId);
    lEntry.oneWayAcei = lOneWayChannel && lOneWayChannel->is1W()
                            ? effectiveOneWayAcei(lOneWayChannel)
                            : lOneWayProfile.acei;
    lEntry.oneWayFp1 = lOneWayProfile.fp1;
    lEntry.oneWayFp2 = lOneWayProfile.fp2;
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = lOneWayChannel && lOneWayChannel->is1W()
                                           ? effectiveOneWayDestinationMode(lOneWayChannel)
                                           : OneWayDestinationMode::ProfileTyped;
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex = 0xFF;
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendOneWayChannelButton(IoHomecontrolChannel *iChannel, uint16_t iButtonCode)
{
    if (!iChannel || !iChannel->is1W())
        return false;
    IoHomecontrolChannel *lProfileChannel = oneWayProfileForChannel(iChannel);
    if (!lProfileChannel || !lProfileChannel->hasOneWayControllerIdentity())
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iChannel->getNodeId();
    lEntry.encKey = iChannel->getEncryptionKey();
    lEntry.command = IoHomeCommand::Execute;
    lEntry.param = 0xFF;
    lEntry.param2 = 0xFF;
    lEntry.param3 = 0xFF;
    lEntry.oneWayButton = true;
    lEntry.oneWayButtonCode = iButtonCode;
    lEntry.oneWayRawExecute = false;
    lEntry.oneWayRawLen = 0;
    lEntry.oneWayBroadcastType = iChannel->getConfigured1WBroadcastType();
    const OneWayCommandProfile lOneWayProfile = oneWayCommandProfileForType(lEntry.oneWayBroadcastType);
    lEntry.oneWayAcei = effectiveOneWayAcei(iChannel);
    lEntry.oneWayFp1 = lOneWayProfile.fp1;
    lEntry.oneWayFp2 = lOneWayProfile.fp2;
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = effectiveOneWayDestinationMode(iChannel);
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex = channelIndexFor(iChannel);
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendOneWayRawExecute(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                            const uint8_t *iPayload, uint8_t iPayloadLen)
{
    if (iPayload == nullptr || iPayloadLen == 0 || iPayloadLen > IOHC_1W_RAW_EXEC_MAX_DATA)
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId;
    lEntry.encKey = iEncKey;
    lEntry.command = IoHomeCommand::Execute;
    lEntry.param = 0xFF;
    lEntry.param2 = 0xFF;
    lEntry.param3 = 0xFF;
    lEntry.oneWayButton = false;
    lEntry.oneWayButtonCode = 0;
    lEntry.oneWayRawExecute = true;
    lEntry.oneWayRawLen = iPayloadLen;
    lEntry.oneWayBroadcastType = oneWayBroadcastTypeForNode(iDestNodeId);
    const OneWayCommandProfile lOneWayProfile = oneWayCommandProfileForType(lEntry.oneWayBroadcastType);
    IoHomecontrolChannel *lOneWayChannel = channelForNode(iDestNodeId);
    lEntry.oneWayAcei = lOneWayChannel && lOneWayChannel->is1W()
                            ? effectiveOneWayAcei(lOneWayChannel)
                            : lOneWayProfile.acei;
    lEntry.oneWayFp1 = lOneWayProfile.fp1;
    lEntry.oneWayFp2 = lOneWayProfile.fp2;
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = lOneWayChannel && lOneWayChannel->is1W()
                                           ? effectiveOneWayDestinationMode(lOneWayChannel)
                                           : OneWayDestinationMode::ProfileTyped;
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex = 0xFF;
    memcpy(lEntry.oneWayRawData, iPayload, iPayloadLen);
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendOneWayChannelRawExecute(IoHomecontrolChannel *iChannel,
                                                   const uint8_t *iPayload, uint8_t iPayloadLen)
{
    if (!iChannel || !iChannel->is1W())
        return false;
    IoHomecontrolChannel *lProfileChannel = oneWayProfileForChannel(iChannel);
    if (!lProfileChannel || !lProfileChannel->hasOneWayControllerIdentity())
        return false;
    if (iPayload == nullptr || iPayloadLen == 0 || iPayloadLen > IOHC_1W_RAW_EXEC_MAX_DATA)
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iChannel->getNodeId();
    lEntry.encKey = iChannel->getEncryptionKey();
    lEntry.command = IoHomeCommand::Execute;
    lEntry.param = 0xFF;
    lEntry.param2 = 0xFF;
    lEntry.param3 = 0xFF;
    lEntry.oneWayButton = false;
    lEntry.oneWayButtonCode = 0;
    lEntry.oneWayRawExecute = true;
    lEntry.oneWayRawLen = iPayloadLen;
    lEntry.oneWayBroadcastType = iChannel->getConfigured1WBroadcastType();
    const OneWayCommandProfile lOneWayProfile = oneWayCommandProfileForType(lEntry.oneWayBroadcastType);
    lEntry.oneWayAcei = lOneWayProfile.acei;
    lEntry.oneWayFp1 = lOneWayProfile.fp1;
    lEntry.oneWayFp2 = lOneWayProfile.fp2;
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = effectiveOneWayDestinationMode(iChannel);
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex = channelIndexFor(iChannel);
    memcpy(lEntry.oneWayRawData, iPayload, iPayloadLen);
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

void IoHomeController::invalidateHeatingChannel(uint8_t channel)
{
    if(channel>=16)return;mHeating[channel].invalidate();
    if(mCurrentCmd.active&&mCurrentCmd.heatingToken&&mCurrentCmd.sourceChannelIndex==channel){mCurrentCmd.active=false;mRadio.standby();startReceive();mState=ControllerState::Idle;}
}
bool IoHomeController::requestHomeAway(IoHomecontrolChannel *channel,bool home)
{
    return requestHeatingRegister(channel,0x0110,true,home?1.f:0.f);
}
bool IoHomeController::cancelHomeAway(uint8_t c)
{
    if(c>=16)return false;auto &state=mHeating[c];
    if(!state.busy||state.pendingRegister!=0x0110)return false;
    state.busy=false;state.token=0;state.presenceResult=IoHomeHeating::PresenceResult::Cancelled;
    if(mCurrentCmd.active&&mCurrentCmd.sourceChannelIndex==c&&mCurrentCmd.heatingToken){mCurrentCmd.active=false;mRadio.standby();startReceive();mState=ControllerState::Idle;}
    auto *channel=mModule?mModule->getChannel(c):nullptr;if(channel)channel->onHomeAwayCommandStatus();return true;
}
bool IoHomeController::startAtlanticRegisterRead(IoHomecontrolChannel *channel,uint8_t family,uint8_t first,uint8_t count,IoHomeAtlanticRead::Model model)
{
    return startAtlanticRegisterJob(channel, family, first, count, model, false);
}
bool IoHomeController::startAtlanticRegisterJob(IoHomecontrolChannel *channel, uint8_t family, uint8_t first, uint8_t count,
                                               IoHomeAtlanticRead::Model model, bool urgentStop, bool scheduledAppliance)
{
    const uint8_t c=channelIndexFor(channel);const uint32_t now=millis();
    if(!channel||c>=16||!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||
       !channel->isPaired()||channel->is1W()||!channel->productContextRevision()||!count||count>16||uint16_t(first)+count>256||
       (!urgentStop&&!debugRfLimitsBypassed()&&mRegisterReadCooldown&&uint32_t(now-mRegisterReadLastStart)<(scheduledAppliance ? 10000U : 180000U))||mNextRegisterReadToken==UINT32_MAX)return false;
    const auto &id=channel->getProtocolIdentity();
    if(!id.valid||id.ioAddress!=channel->getNodeId()||id.manufacturerId!=0x0C||family>1)return false;
    if(family==0 ? (id.profile!=0x33||id.subProfile!=0) : !IoHomeHeating::actuator(id))return false;
    if(model==IoHomeAtlanticRead::Model::AdelisClassic&&(!qualifiedHeatingName(channel,IoHomeAdelis::HeatingModel::Adelis)||family!=1))return false;
    if(model==IoHomeAtlanticRead::Model::AdelisMixed&&
       (family!=1||first!=0x53||count!=1||!IoHomeAdelis::identity(id,channel->getNodeId())))return false;
    if (model == IoHomeAtlanticRead::Model::Tahual && (family != 1 || first != 0x16 || count != 1))
        return false;
    if (model == IoHomeAtlanticRead::Model::Guelma &&
        (family != 0 || count != 1 || !IoHomeAtlanticRead::guelmaReadable(first)))
        return false;
    if (model == IoHomeAtlanticRead::Model::Malicio &&
        (family != 0 || count != 1 || !IoHomeAtlanticRead::malicioReadable(first)))
        return false;
    if(model==IoHomeAtlanticRead::Model::Calypso&&family!=0)return false;
    if (model == IoHomeAtlanticRead::Model::CalypsoSplit &&
        (family != 0 || count != 1 || !IoHomeAtlanticRead::calypsoSplitReadable(first)))
        return false;
    if(model==IoHomeAtlanticRead::Model::HeaterWithLight&&family!=1)return false;
    if (model == IoHomeAtlanticRead::Model::Symphonik &&
        (family != 1 || count != 1 || (first != 0x3F && first != 0x40) ||
         !IoHomeAdelis::identity(id, channel->getNodeId()))) return false;
    if (model == IoHomeAtlanticRead::Model::Allure &&
        (family != 1 || first != 0x49 || count != 1 || !IoHomeAdelis::identity(id, channel->getNodeId()))) return false;
    std::unique_ptr<IoHomeAtlanticRead::State> state(new(std::nothrow) IoHomeAtlanticRead::State());
    if(!state)return false;
    if(model==IoHomeAtlanticRead::Model::Calypso&&mRegisterRead&&mRegisterRead->model==model&&mRegisterReadPeer==channel->getNodeId()&&
       mRegisterReadGateway==mOwnNodeId&&!std::memcmp(mRegisterReadSystemKey,mSystemKey,16)&&sampleIdentityMatches(c,mRegisterReadPeer,mRegisterReadKey,mRegisterReadRevision)){
        state->dhw=mRegisterRead->dhw;state->dhw.modeValid=false;state->dhw.targetValid=false;
    }
    mRegisterRead=std::move(state);mRegisterRead->active=true;mRegisterRead->channel=c;mRegisterRead->count=count;mRegisterRead->model=model;
    mRegisterRead->token=++mNextRegisterReadToken;mRegisterRead->modelSelection=uint8_t(channel->selectedHeatingModel());
    for(uint8_t i=0;i<count;++i)mRegisterRead->samples[i].reg=uint16_t(family)<<8|(first+i);
    if(model==IoHomeAtlanticRead::Model::AdelisMixed) {
        mRegisterRead->count=2;mRegisterRead->samples[0].reg=0x119;mRegisterRead->samples[1].reg=0x153;
    } else if (model == IoHomeAtlanticRead::Model::Allure) {
        mRegisterRead->count = 2;
        mRegisterRead->samples[0].reg = 0x0119;
        mRegisterRead->samples[1].reg = 0x0149;
    } else if (model == IoHomeAtlanticRead::Model::Tahual) {
        mRegisterRead->count = 2;
        mRegisterRead->samples[0].reg = 0x0119;
        mRegisterRead->samples[1].reg = 0x0116;
    } else if (model == IoHomeAtlanticRead::Model::Guelma || model == IoHomeAtlanticRead::Model::Malicio) {
        mRegisterRead->count = 2;
        mRegisterRead->samples[0].reg = 0x0040;
        mRegisterRead->samples[1].reg = first;
    }
    mRegisterReadPeer=channel->getNodeId();mRegisterReadRevision=channel->productContextRevision();mRegisterReadGateway=mOwnNodeId;
    std::memcpy(mRegisterReadKey,channel->getEncryptionKey(),16);std::memcpy(mRegisterReadSystemKey,mSystemKey,16);
    mRegisterReadStarted=now;mRegisterReadNext=now;mRegisterReadPending=false;mRegisterReadLastStart=now;mRegisterReadCooldown=true;
    return true;
}
bool IoHomeController::startAtlanticCrossRead(IoHomecontrolChannel *channel,uint16_t a,uint16_t b) {
    if(a==b||(a>>8)!=(b>>8)||(a>>8)>1||(a&255)>253)return false;
    if(!startAtlanticRegisterRead(channel,a>>8,a&255,3,IoHomeAtlanticRead::Model::Raw))return false;
    mRegisterRead->crossRead=true;mRegisterRead->samples[0].reg=a;mRegisterRead->samples[1].reg=b;mRegisterRead->samples[2].reg=a;
    return true;
}
bool IoHomeController::atlanticRegisterContextMatches(const IoHomeQueueEntry &e) const
{
    return e.registerReadToken&&registerReadActive()&&e.registerReadToken==mRegisterRead->token&&mRegisterReadGateway==mOwnNodeId&&
        !std::memcmp(mRegisterReadSystemKey,mSystemKey,16)&&e.sourceChannelIndex==mRegisterRead->channel&&mRegisterReadPeer==e.destNodeId&&
        sampleIdentityMatches(mRegisterRead->channel,mRegisterReadPeer,mRegisterReadKey,mRegisterReadRevision)&&
        mModule->getChannel(mRegisterRead->channel)->selectedHeatingModel()==static_cast<IoHomeAdelis::HeatingModel>(mRegisterRead->modelSelection);
}
bool IoHomeController::cancelAtlanticRegisterRead(uint32_t token)
{
    if(!registerReadActive()||token!=mRegisterRead->token)return false;
    mRegisterRead->samples[mRegisterRead->completed].result=IoHomeAtlanticRead::Result::Cancelled;mRegisterRead->active=false;return true;
}
void IoHomeController::serviceAtlanticRegisterRead()
{
    using R=IoHomeAtlanticRead::Result;
    if(!registerReadActive())return;
    auto &sample=mRegisterRead->samples[mRegisterRead->completed];const uint32_t now=millis();
    if(mRegisterReadGateway!=mOwnNodeId||std::memcmp(mRegisterReadSystemKey,mSystemKey,16)||!sampleIdentityMatches(mRegisterRead->channel,mRegisterReadPeer,mRegisterReadKey,mRegisterReadRevision)||
       uint8_t(mModule->getChannel(mRegisterRead->channel)->selectedHeatingModel())!=mRegisterRead->modelSelection) {
        sample.result=R::IdentityChanged;mRegisterRead->readbackVerified=false;mRegisterRead->dhw={};mRegisterRead->active=false;return;
    }
    if(uint32_t(now-mRegisterReadStarted)>=120000){sample.result=R::NoReply;mRegisterRead->active=false;return;}
    if(mRegisterReadPending||mState!=ControllerState::Idle||!queueEmpty()||mCurrentCmd.active||
       int32_t(now-mRegisterReadNext)<0||!mModule||!mModule->managementRequestsAllowed()||mPassiveMode||mGatewayMode||
       mOneWayKeyReceiveActive||mKeyExtractArmed||mNetworkScanActive||mObjectRead.active()||mReceiveConfiguration.active())return;
    IoHomeQueueEntry e{};e.destNodeId=mRegisterReadPeer;e.encKey=mRegisterReadKey;e.productContextRevision=mRegisterReadRevision;
    e.command=IoHomeCommand::WritePrivate;e.param2=e.param3=0xFF;e.sourceChannelIndex=mRegisterRead->channel;e.managementRead=true;e.twoWayTxFreqIdx=frequencyIndexForHz(kNormal2WTxFreqHz);
    std::memcpy(e.managementKey,mRegisterReadKey,16);e.registerReadToken=mRegisterRead->token;e.heatingLength=4;
    using A=IoHomeAtlanticRead::Action;auto &job=*mRegisterRead;
    if(job.model==IoHomeAtlanticRead::Model::AdelisClassic&&job.completed&&
       !IoHomeAdelis::modelName(IoHomeAdelis::HeatingModel::Adelis,job.samples[0].data,job.samples[0].length)){sample.result=R::Rejected;job.active=false;return;}
    if(job.model==IoHomeAtlanticRead::Model::AdelisMixed&&job.completed&&
       !IoHomeAdelis::modelName(IoHomeAdelis::HeatingModel::AdelisMixed,job.samples[0].data,job.samples[0].length)) {
        sample.result=R::Rejected;job.active=false;return;
    }
    if (job.model == IoHomeAtlanticRead::Model::Allure && job.completed &&
        !IoHomeAtlanticRead::exactModelName(job.samples[0], 0x0119, "ALLURE 3 G")) {
        sample.result = R::Rejected;
        job.active = false;
        return;
    }
    if (job.model == IoHomeAtlanticRead::Model::Tahual && job.completed &&
        !IoHomeAtlanticRead::exactModelName(job.samples[0], 0x0119, "TAHUAL"))
    {
        sample.result = R::Rejected;
        job.active = false;
        return;
    }
    const char *dhwModelName = job.model == IoHomeAtlanticRead::Model::Malicio ? "MALICIO" :
                               job.model == IoHomeAtlanticRead::Model::Guelma ? "GUELMA" : nullptr;
    if (dhwModelName && job.completed && !IoHomeAtlanticRead::exactModelName(job.samples[0], 0x0040, dhwModelName))
    {
        sample.result = R::Rejected;
        job.active = false;
        return;
    }
    if(job.writingCurrentSample()){
        if(job.action==A::AdelisWrite){
            const auto &name=job.samples[0];
            if(!IoHomeAdelis::modelName(IoHomeAdelis::HeatingModel::Adelis,name.data,name.length)||
               mModule->getChannel(job.channel)->selectedHeatingModel()!=IoHomeAdelis::HeatingModel::Adelis){sample.result=R::Rejected;job.active=false;return;}
            uint8_t payload[6]{};
            e.heatingLength=IoHomeAdelis::write(sample.reg,job.desired,payload);if(!e.heatingLength){job.active=false;return;}
            std::memcpy(e.heatingData, payload, e.heatingLength);
        } else if (job.action == A::DhwMode) {
            uint8_t payload[6]{};
            e.heatingLength = IoHomeDhwCodec::modeWrite(job.desired, payload);
            std::memcpy(e.heatingData, payload, e.heatingLength);
        }
        else if (job.action == A::AdelisMixedRun || job.action == A::AdelisMixedStop) {
            if (job.action == A::AdelisMixedRun && (uint32_t(now - job.samples[0].receivedMs) >= 30000U ||
                (job.completed == 6 && uint32_t(now - job.samples[5].receivedMs) >= 5000U))) {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            const uint8_t value = job.action == A::AdelisMixedStop ? 0 :
                job.completed == 3 ? uint8_t(job.targetRaw) : job.desired;
            const uint8_t payload[] = {0x0C, 0x61, 0x01, uint8_t(sample.reg), value};
            e.heatingLength = sizeof(payload);
            std::memcpy(e.heatingData, payload, sizeof(payload));
        }
        else if (job.action == A::RadiatorTarget) {
            if (uint32_t(now - job.samples[1].receivedMs) >= 10000U ||
                uint32_t(now - job.samples[6].receivedMs) >= 3000U ||
                IoHomeAtlanticRead::radiatorTargetRegister(job.samples[6], job.samples[1],
                                                          job.samples[3], job.samples[5]) != sample.reg) {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            const uint8_t payload[] = {0x0C, 0x61, 0x01, uint8_t(sample.reg), uint8_t(job.targetRaw),
                                       uint8_t(job.targetRaw >> 8U)};
            e.heatingLength = sizeof(payload);
            std::memcpy(e.heatingData, payload, sizeof(payload));
        }
        else if (job.action == A::AllureClock) {
            IoHomeMalicioClock::CivilTime device{};
            std::time_t epoch = 0;
            const auto local = malicioLocalTime();
            const auto &prior = job.samples[1];
            if (uint32_t(now - prior.receivedMs) >= 5000U ||
                !IoHomeMalicioClock::decode(prior.data, prior.length, device) ||
                !IoHomeMalicioClock::localEpoch(local, epoch)) {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            // Advance the read value by time spent waiting for the next radio slot.
            const auto difference = int64_t(IoHomeMalicioClock::civilSeconds(device)) +
                uint32_t(now - prior.receivedMs) / 1000U - IoHomeMalicioClock::civilSeconds(local);
            if (difference >= -60 && difference <= 60) {
                job.clockInSync = true;
                job.active = false;
                return;
            }
            if (!IoHomeMalicioClock::encode(local, 0x0F, e.heatingData)) {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            e.heatingData[2] = 1;
            e.heatingLength = sizeof(e.heatingData);
        }
        else if (job.action == A::AllureForecast) {
            if (uint32_t(now - job.samples[0].receivedMs) >= 30000U) {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            const uint8_t payload[] = {0x0C, 0x61, 0x01, uint8_t(sample.reg), job.forecast[(job.completed - 1) / 2]};
            e.heatingLength = sizeof(payload);
            std::memcpy(e.heatingData, payload, sizeof(payload));
        }
        else if (job.action == A::MalicioTarget) {
            uint8_t count = 0;
            if (uint32_t(now - job.samples[0].receivedMs) >= 30000U ||
                uint32_t(now - job.samples[2].receivedMs) >= 5000U ||
                uint32_t(now - job.samples[3].receivedMs) >= 5000U ||
                !IoHomeAtlanticRead::malicioTargetCount(job.desired, job.samples[1], job.samples[2], job.samples[3], count))
            {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            const uint8_t payload[] = {0x0C, 0x61, 0x00, 0x48, count};
            job.targetRaw = count;
            e.heatingLength = sizeof(payload);
            std::memcpy(e.heatingData, payload, sizeof(payload));
        }
        else if (job.model == IoHomeAtlanticRead::Model::Malicio && sample.reg == 0x0F) {
#ifndef TEST_NATIVE
            job.clock = malicioLocalTime();
#endif
            if (uint32_t(now - mRegisterReadStarted) > 10000U ||
                !IoHomeMalicioClock::encode(job.clock, 0x0F, e.heatingData)) {
                sample.result = R::Rejected;
                job.active = false;
                return;
            }
            e.heatingLength = sizeof(e.heatingData);
        }
        else if (job.action == A::MalicioAbsence || job.action == A::MalicioCancelAbsence) {
            if (sample.reg == 0x53) {
                const bool activate = job.action == A::MalicioAbsence;
                if (activate) {
#ifndef TEST_NATIVE
                    job.clock = malicioLocalTime();
#endif
                    if (!IoHomeMalicioClock::validWindow(job.absenceStart, job.absenceEnd, job.clock) ||
                        uint32_t(now - job.samples[0].receivedMs) >= 30000U) {
                        sample.result = R::Rejected;
                        job.active = false;
                        return;
                    }
                }
                const uint8_t payload[] = {0x0C, 0x61, 0, 0x53, uint8_t(activate ? 2 : 0)};
                e.heatingLength = sizeof(payload);
                std::memcpy(e.heatingData, payload, sizeof(payload));
            } else {
                const auto &date = sample.reg == 0x62 ? job.absenceStart : job.absenceEnd;
                if (!IoHomeMalicioClock::encode(date, sample.reg, e.heatingData)) {
                    sample.result = R::Rejected;
                    job.active = false;
                    return;
                }
                e.heatingLength = sizeof(e.heatingData);
            }
        }
        else if(job.action==A::DhwTarget){
            const auto &volume=job.samples[0],&mode=job.samples[1];
            if(volume.length!=2||volume.data[0]!=0||volume.data[1]!=200||mode.length!=1||mode.data[0]<1||mode.data[0]>2){sample.result=R::Rejected;job.active=false;return;}
            e.command=IoHomeCommand::Execute;e.param=0xFF;e.heatingLength=6;
            uint8_t payload[6]{};
            if(!IoHomeDhwCodec::executePayload(job.targetRaw,mModule->getChannel(job.channel)->getConfigured2WAcei(),payload)){job.active=false;return;}
            std::memcpy(e.heatingData, payload, sizeof(payload));
        }
    } else if(sample.reg==0xFFFF){e.command=IoHomeCommand::Private;e.param=3;e.heatingLength=3;e.heatingData[0]=3;e.heatingData[1]=e.heatingData[2]=0;}
    else IoHomeAtlanticRead::build(sample.reg>>8,sample.reg,e.heatingData);
    e.maxAttempts=1;e.active=true;e.background=true;
    if (queuePush(e)) {
        sample.result = R::Queued;
        mRegisterReadPending = true;
        if (job.action == A::AllureClock && job.writingCurrentSample()) {
            auto &sync = mAllureClockSync[job.channel];
            ++sync.misses;
            sync.dueMs = now + 3600000U;
        }
    }
}
void IoHomeController::finishAtlanticRegisterRead(const IoHomeQueueEntry &e,IoHomeCommandExchangeResult result)
{
    using R=IoHomeAtlanticRead::Result;
    if(!e.registerReadToken||!registerReadActive()||e.registerReadToken!=mRegisterRead->token)return;
    auto &sample=mRegisterRead->samples[mRegisterRead->completed];
    if(!atlanticRegisterContextMatches(e)){sample.result=R::IdentityChanged;mRegisterRead->active=false;return;}
    if(result==IoHomeCommandExchangeResult::AuthenticatedUnconfirmed&&mSawChallenge&&mAuthResponseSent&&
       mRegisterRead->writingCurrentSample() &&
       mRegisterRead->action != IoHomeAtlanticRead::Action::MalicioAbsence &&
       mRegisterRead->action != IoHomeAtlanticRead::Action::MalicioClock &&
       mRegisterRead->action != IoHomeAtlanticRead::Action::AdelisMixedRun){
        // Observe actual state after an unconfirmed typed write; never replay the write.
        sample.result=R::Unconfirmed;++mRegisterRead->completed;mRegisterReadPending=false;mRegisterReadNext=millis()+1000;return;
    }
    if(result!=IoHomeCommandExchangeResult::Completed) {
        sample.result=result==IoHomeCommandExchangeResult::ExplicitlyRejected?R::Rejected:
            (mSawChallenge&&mAuthResponseSent)?R::Unconfirmed:R::NoReply;
        mRegisterRead->active=false;mRegisterReadPending=false;return;
    }
    if(!decodeAtlanticJobReply(e,sample)) {
        sample.result=R::Failed;mRegisterRead->active=false;return;
    }
    sample.receivedMs=mLastRxReadMs;
    if(mRegisterRead->model==IoHomeAtlanticRead::Model::AdelisMixed&&sample.reg==0x153&&
       !(sample.length==1&&sample.data[0]<=1)) {sample.result=R::Rejected;mRegisterRead->active=false;return;}
#ifndef TEST_NATIVE
    auto *channel = channelForQueueEntry(e);
    const auto reading = IoHomeAtlanticRead::decode(mRegisterRead->model, sample);
    if (channel && IoHomeAtlanticRead::publishable(reading,*mRegisterRead)) {
        using Model = IoHomeDiagnosticStatus::Model;
        using Signal = IoHomeDiagnosticStatus::Signal;
        switch (mRegisterRead->model) {
        case IoHomeAtlanticRead::Model::Tahual:
            channel->publishDiagnosticStatus(Model::Tahual, Signal::EnergyWh, reading.scaled * 1000);
            break;
        case IoHomeAtlanticRead::Model::Guelma:
            switch (sample.reg) {
            case 0x0004:
                if (reading.scaled <= INT32_MAX)
                    channel->publishDiagnosticStatus(Model::Guelma, Signal::EnergyWh, reading.scaled);
                break;
            case 0x0032: channel->publishDiagnosticStatus(Model::Guelma, Signal::PowerW, reading.scaled); break;
            case 0x0049: channel->publishDiagnosticStatus(Model::Guelma, Signal::TargetTenths, reading.scaled); break;
            case 0x0052: channel->publishDiagnosticStatus(Model::Guelma, Signal::Boost, reading.scaled); break;
            case 0x0053: channel->publishDiagnosticStatus(Model::Guelma, Signal::Absence, reading.scaled); break;
            }
            break;
        case IoHomeAtlanticRead::Model::HeaterWithLight:
            if (sample.reg == 0x0101)
                channel->publishDiagnosticStatus(Model::Hekla, Signal::OccupancyDetection, reading.scaled);
            if (sample.reg == 0x0110)
                channel->publishDiagnosticStatus(Model::Hekla, Signal::Occupancy, reading.scaled);
            break;
        case IoHomeAtlanticRead::Model::AdelisMixed:
            channel->publishDiagnosticStatus(Model::AdelisMixed, Signal::CentralHeating, reading.scaled);
            break;
        default: break;
        }
    }
#endif
    if(sample.reg==0x119)recordHeatingModelName(channelForQueueEntry(e),sample.data,sample.length,sample.receivedMs);
    using A=IoHomeAtlanticRead::Action;auto &job=*mRegisterRead;
    if (job.model == IoHomeAtlanticRead::Model::Malicio && sample.reg == 0x0F && job.writingCurrentSample())
        job.clockAck = IoHomeMalicioClock::ack(mRxFrame.data, mRxFrame.dataLen, e.heatingData);
    if (job.action == A::AdelisMixedRun) {
        bool verified = true;
        IoHomeAdelis::RunRegisters run{};
        IoHomeAdelis::mixedRunRegisters(job.targetRaw, run);
        switch (job.completed) {
        case 1: verified = IoHomeAdelis::mixedRunLimit(sample.data, sample.length, job.desired, run.maximum); break;
        case 2:
            if (job.writeSteps & (1U << 3)) verified = sample.length == 1 && sample.data[0] == 0;
            else {
                verified = sample.length == 1 && sample.data[0] == job.targetRaw;
                if (verified) job.completed = 4;  // Adjustment never writes the preset.
            }
            break;
        case 4: verified = sample.length == 1 && sample.data[0] == job.targetRaw; break;
        case 5: verified = sample.length == 1 && sample.data[0] > 0 && sample.data[0] <= job.samples[1].data[1]; break;
        case 7:
            verified = sample.length == 1 && sample.data[0] > 0 && sample.data[0] <= job.desired &&
                sample.data[0] + 1U >= job.desired;
            job.readbackVerified = verified;
            break;
        }
        if (!verified) {
            sample.result = R::Rejected;
            job.active = false;
            mRegisterReadPending = false;
            return;
        }
    }
    if (job.action == A::RadiatorTarget && !job.writingCurrentSample()) {
        uint16_t read = 0;
        bool valid = true;
        if (sample.reg == 0x0119)
            valid = IoHomeAtlanticRead::exactModelName(sample, 0x0119, IoHomeAtlanticRead::radiatorName(job.model));
        else if (sample.reg == 0x0100)
            valid = sample.result == R::Value && sample.length == 1 && sample.data[0] <= 2;
        else {
            valid = IoHomeAtlanticRead::radiatorTemperature(sample, sample.reg, read);
            if (job.completed + 1 == job.count) {
                valid = valid && read == job.targetRaw;
                job.readbackVerified = valid;
            }
        }
        if (!valid) {
            sample.result = R::Rejected;
            job.active = false;
            mRegisterReadPending = false;
            return;
        }
    }
    if (job.action == A::AllureClock && job.completed == 3) {
        IoHomeMalicioClock::CivilTime reading{};
        job.readbackVerified = IoHomeMalicioClock::decode(sample.data, sample.length, reading) &&
            IoHomeMalicioClock::inSync(reading, malicioLocalTime());
        if (!job.readbackVerified) sample.result = R::Rejected;
        // A subsequent hourly observation resets the correction count if the time held.
    }
    if (job.action == A::AllureForecast && job.completed && !job.writingCurrentSample()) {
        const bool verified = sample.length == 1 && sample.data[0] == job.forecast[(job.completed - 1) / 2];
        if (!verified) {
            sample.result = R::Rejected;
            job.active = false;
            mRegisterReadPending = false;
            return;
        }
        job.readbackVerified = job.completed + 1 == job.count;
    }
    if (job.action == A::AdelisMixedStop && job.completed == 2) {
        job.readbackVerified = sample.length == 1 && sample.data[0] == 0;
        if (!job.readbackVerified) sample.result = R::Rejected;
    }
    if (job.action == A::MalicioAbsence) {
        bool verified = true;
        switch (job.completed) {
        case 1: verified = sample.length == 1 && sample.data[0] == 0; break;
        case 2: verified = job.clockAck == IoHomeMalicioClock::Ack::MatchingClock; break;
        case 4: verified = IoHomeMalicioClock::dateMatches(sample.data, sample.length, job.absenceStart); break;
        case 6: verified = IoHomeMalicioClock::dateMatches(sample.data, sample.length, job.absenceEnd); break;
        case 8:
            verified = sample.length == 1 && sample.data[0] == 2;
            job.readbackVerified = verified;
            break;
        }
        if (!verified) {
            sample.result = R::Rejected;
            job.active = false;
            mRegisterReadPending = false;
            return;
        }
    }
    if (job.action == A::MalicioAbsenceStatus && job.completed == 1 &&
        !(sample.length == 1 && (sample.data[0] == 1 || sample.data[0] == 2))) job.count = 2;
    if (job.action == A::MalicioCancelAbsence && job.completed == 2) {
        job.readbackVerified = sample.length == 1 && sample.data[0] == 0;
        if (!job.readbackVerified) sample.result = R::Rejected;
    }
    if(job.model==IoHomeAtlanticRead::Model::Calypso&&sample.reg==6&&sample.length==1)job.dhw.observeMode(sample.data[0]);
    if(job.model==IoHomeAtlanticRead::Model::Calypso&&sample.reg==4){uint32_t wh=0;if(IoHomeDhwCodec::energyWh(sample.data,sample.length,wh))job.dhw.observeEnergy(wh);}
    if(job.action==A::AdelisWrite&&job.completed==2){job.readbackVerified=sample.length==1&&sample.data[0]==job.desired;
        if(!job.readbackVerified){sample.result=R::Rejected;job.active=false;return;}}
    if(job.action==A::DhwMode&&job.completed==2){job.readbackVerified=sample.length==1&&sample.data[0]==job.desired;
        if(!job.readbackVerified){sample.result=R::Rejected;job.active=false;return;}job.dhw.observeMode(sample.data[0]);}
    if(job.action==A::DhwTarget&&job.completed==3){if(sample.length!=1||sample.data[0]<1||sample.data[0]>2){sample.result=R::Rejected;job.active=false;return;}job.dhw.observeMode(sample.data[0]);}
    if (job.action == A::MalicioTarget && job.completed == 6) {
        const auto &count = job.samples[5];
        const uint16_t target = uint16_t(sample.data[0]) << 8 | sample.data[1];
        job.readbackVerified = count.result == R::Value && count.length == 1 && count.data[0] == job.targetRaw &&
            sample.length == 2 && target == uint16_t(job.desired) * 10U;
        job.targetReadbackDiffers = !job.readbackVerified;
        if (!job.readbackVerified) sample.result = R::Rejected;
    }
    if(sample.reg==0xFFFF&&!job.writingCurrentSample()){IoHomeFrame frame=mRxFrame;uint16_t target=0;
        if(!IoHomeDhwCodec::statusTarget(frame,target)){sample.result=R::Failed;job.active=false;return;}
        job.dhw.targetRaw=target;job.dhw.targetValid=job.dhw.modeValid&&job.dhw.mode!=0;
        if(job.action==A::DhwTarget){job.readbackVerified=target==job.targetRaw;job.targetReadbackDiffers=!job.readbackVerified;}
    }
    ++mRegisterRead->completed;mRegisterReadPending=false;
    if(mRegisterRead->completed==mRegisterRead->count)mRegisterRead->active=false;
    else mRegisterReadNext=millis()+1000;
}
void IoHomeController::printAtlanticRegisterRead() const
{
    if(!mRegisterRead){logInfoP("Atlantic read none");return;}
    logInfoP("Atlantic job token=%lu active=%u completed=%u count=%u; inspect action/readback state, physical effect unknown",(unsigned long)mRegisterRead->token,registerReadActive(),mRegisterRead->completed,mRegisterRead->count);
    if(mRegisterRead->token&&(mRegisterReadGateway!=mOwnNodeId||std::memcmp(mRegisterReadSystemKey,mSystemKey,16)||!sampleIdentityMatches(mRegisterRead->channel,mRegisterReadPeer,mRegisterReadKey,mRegisterReadRevision)||
        uint8_t(mModule->getChannel(mRegisterRead->channel)->selectedHeatingModel())!=mRegisterRead->modelSelection)) {
        logInfoP("Atlantic read identity changed; values withheld");return;
    }
    if(mRegisterRead->crossRead)logInfoP("Atlantic A/B/A diagnostic=%u (0 insufficient, 1 stable distinct, 2 possible previous-value echo, 3 unstable baseline); equality alone is not proof of unsupported registers; no capability or KNX publication",
        unsigned(IoHomeAtlanticRead::crossReadResult(*mRegisterRead)));
    logInfoP("Atlantic action=%u readback_verified=%u dhw_target_valid=%u requested_raw=%u reported_raw=%u reported_target_differs=%u physical_effect=unknown",unsigned(mRegisterRead->action),mRegisterRead->readbackVerified,mRegisterRead->dhw.visibleTarget(),mRegisterRead->targetRaw,mRegisterRead->dhw.targetRaw,mRegisterRead->targetReadbackDiffers);
    if (mRegisterRead->action == IoHomeAtlanticRead::Action::MalicioAbsenceStatus)
        logInfoP("Malicio absence phase=%u (0 unknown, 1 inactive, 2 pending, 3 active with unknown schedule type)",
                 unsigned(IoHomeAtlanticRead::malicioAbsencePhase(*mRegisterRead)));
    if (mRegisterRead->action == IoHomeAtlanticRead::Action::MalicioClock)
        logInfoP("Malicio clock acknowledgement=%u (0 none, 1 register only, 2 matching clock); no clock readback",
                 unsigned(mRegisterRead->clockAck));
    if (mRegisterRead->action == IoHomeAtlanticRead::Action::AllureClock)
        logInfoP("Allure clock running within tolerance=%u correction readback verified=%u",
                 mRegisterRead->clockInSync, mRegisterRead->readbackVerified);
    if (mRegisterRead->action == IoHomeAtlanticRead::Action::AdelisMixedRun)
        logInfoP("Adelis 2 M run start acknowledgement=%u; duration readback verified=%u",
            mRegisterRead->samples[3].writeEcho != IoHomeAtlanticRead::Sample::WriteEcho::None,
            mRegisterRead->readbackVerified);
    if(mRegisterRead->model==IoHomeAtlanticRead::Model::AdelisMixed&&mRegisterRead->action==IoHomeAtlanticRead::Action::Read&&
       (uint32_t(millis()-mRegisterReadStarted)>=120000U||mRegisterRead->completed!=2||
        !IoHomeAdelis::modelName(IoHomeAdelis::HeatingModel::AdelisMixed,mRegisterRead->samples[0].data,mRegisterRead->samples[0].length))) {
        logInfoP("Mixed Adelis central_heating_selected=unknown read_only=1");return;
    }
    for(uint8_t i=0;i<mRegisterRead->count;++i) {
        const auto &sample=mRegisterRead->samples[i];const auto value=IoHomeAtlanticRead::decode(mRegisterRead->model,sample);
        if (mRegisterRead->model == IoHomeAtlanticRead::Model::Symphonik) {
            IoHomeAtlanticRead::RoomSensors sensors{};
            if (IoHomeAtlanticRead::symphonikRoomSensors(sample, sensors)) {
                logInfoP("Symphonik room sensors candidate light_raw=%u humidity_tenths=%u temperature_tenths=%d",
                         sensors.lightRaw, sensors.humidityTenths, sensors.temperatureTenths);
            }
        }
        using Echo = IoHomeAtlanticRead::Sample::WriteEcho;
        if (sample.writeEcho != Echo::None) {
            const char *description = sample.writeEcho == Echo::RegisterOnly ? "register_only" :
                sample.writeEcho == Echo::Matching ? "matches_request" : "differs_from_request";
            logInfoP("Atlantic write reg=%04X echo=%s raw=%s; independent readback is separate",
                     sample.reg, description, hexDump(sample.data, sample.length).c_str());
            continue;
        }
        const auto model = mRegisterRead->model;
        const bool calypso = model == IoHomeAtlanticRead::Model::Calypso ||
            model == IoHomeAtlanticRead::Model::CalypsoSplit;
        if (calypso && sample.reg == 0x000F && sample.result == IoHomeAtlanticRead::Result::Value) {
            IoHomeMalicioClock::CivilTime clock{};
            if (IoHomeMalicioClock::decode(sample.data, sample.length, clock, true)) {
                logInfoP("Calypso clock %04u-%02u-%02u %02u:%02u:%02u weekday_reported=%u",
                         clock.year, clock.month, clock.day, clock.hour, clock.minute, clock.second,
                         sample.data[4] != 0xFF);
                continue;
            }
        }
        if ((calypso || model == IoHomeAtlanticRead::Model::Malicio) && sample.reg == 0x000B &&
            sample.result == IoHomeAtlanticRead::Result::Value) {
            IoHomeDhwCodec::HeatingSlots slots{};
            if (IoHomeDhwCodec::heatingSlots(sample.data, sample.length, slots)) {
                logInfoP("Atlantic heating slots %02u:%02u-%02u:%02u (%u min), %02u:%02u-%02u:%02u (%u min)",
                         slots.first.start / 60U, slots.first.start % 60U,
                         slots.first.end / 60U, slots.first.end % 60U, slots.first.minutes(),
                         slots.second.start / 60U, slots.second.start % 60U,
                         slots.second.end / 60U, slots.second.end % 60U, slots.second.minutes());
                continue;
            }
        }
        if (sample.reg == 0x0021 && sample.result == IoHomeAtlanticRead::Result::Value) {
            IoHomeDhwCodec::Heating source{};
            const bool valid = model == IoHomeAtlanticRead::Model::CalypsoSplit ?
                IoHomeDhwCodec::splitHeating(sample.data, sample.length, source) :
                model == IoHomeAtlanticRead::Model::Calypso && IoHomeDhwCodec::heating(sample.data, sample.length, source);
            if (valid) {
                logInfoP("Calypso heat source heating=%u pump=%u element=%u",
                         source.heating, source.heatPump, source.element);
                continue;
            }
        }
        if (mRegisterRead->model == IoHomeAtlanticRead::Model::Allure && sample.reg == 0x010F &&
            sample.result == IoHomeAtlanticRead::Result::Value) {
            IoHomeMalicioClock::CivilTime time{};
            if (IoHomeMalicioClock::decode(sample.data, sample.length, time)) {
                logInfoP("Allure clock %04u-%02u-%02u %02u:%02u:%02u",
                         time.year, time.month, time.day, time.hour, time.minute, time.second);
                continue;
            }
        }
        IoHomeAtlanticRead::ShowerCountRange range{};
        if (IoHomeAtlanticRead::showerCountRange(mRegisterRead->model, sample, range)) {
            logInfoP("Atlantic shower count range min=%u max=%u read_only=1", unsigned(range.minimum), unsigned(range.maximum));
            continue;
        }
        if ((mRegisterRead->model == IoHomeAtlanticRead::Model::CalypsoSplit ||
             mRegisterRead->model == IoHomeAtlanticRead::Model::Calypso ||
             mRegisterRead->model == IoHomeAtlanticRead::Model::Malicio) &&
            sample.reg == 0x03 && sample.result == IoHomeAtlanticRead::Result::Value) {
            IoHomeDhwCodec::SplitOperatingHours hours{};
            if (IoHomeDhwCodec::splitOperatingHours(sample.data, sample.length, hours)) {
                logInfoP("Atlantic operating hours heat_pump=%u electric_backup=%u",
                         unsigned(hours.heatPump), unsigned(hours.backup));
                continue;
            }
        }
        logInfoP("Atlantic read reg=%04X result=%u len=%u received_ms=%lu raw=%s decoded=%u candidate=%u scaled=%lld unit=%s physical_effect=unknown",
            sample.reg,unsigned(sample.result),sample.length,(unsigned long)sample.receivedMs,hexDump(sample.data,sample.length).c_str(),value.known,value.candidate,(long long)value.scaled,value.unit);
    }
}

bool IoHomeController::requestHeatingRegister(IoHomecontrolChannel *channel,uint16_t reg,bool write,float value,bool background)
{
    const uint8_t c=channelIndexFor(channel);
    if(!channel||c>=16||!channel->isPaired()||channel->is1W()||
       !IoHomeHeating::actuator(channel->getProtocolIdentity())||channel->getProtocolIdentity().ioAddress!=channel->getNodeId()||!mModule||!mModule->managementRequestsAllowed())return false;
    if(channel->selectedHeatingModel()!=IoHomeAdelis::HeatingModel::Agilia)return false;
    if(reg==0x0110&&write&&!channel->agiliaHomeAwayEnabled()){
        mHeating[c].presenceResult=IoHomeHeating::PresenceResult::QualificationBlocked;channel->onHomeAwayCommandStatus();return false;
    }
    uint8_t data[6]{};const uint8_t length=IoHomeHeating::build(reg,write,value,data);if(!length)return false;
    if(!requestHeatingNameQualification(channel))return false;
    auto &state=mHeating[c];
    if(state.node && (state.node!=channel->getNodeId() || state.revision!=channel->productContextRevision() ||
        state.gateway!=mOwnNodeId || std::memcmp(state.key,channel->getEncryptionKey(),16)))state.invalidate();
    if(state.busy){if(reg==0x0110&&write){state.presenceResult=IoHomeHeating::PresenceResult::BusyBlocked;channel->onHomeAwayCommandStatus();}return false;}
    if (reg == 0x0103 && write) {
        const auto permission = IoHomeHeating::manualSetpoint(state.values[IoHomeHeating::index(0x0100)], millis());
        if (permission == IoHomeHeating::ManualSetpoint::Unknown)
            requestHeatingRegister(channel, 0x0100);
        if (permission != IoHomeHeating::ManualSetpoint::Allowed)
            return false;
    }
    // Estimate both local transmissions before admission. Only the debug bench
    // mode bypasses this quota; every accepted TX remains centrally accounted.
    const uint16_t requestPreamble=channel->getProtocolIdentity().powerSaveMode==IoHomePowerMode::AlwaysAlive?48:
        resolveLowPower2W(channel->getNodeId())?IOHC_PREAMBLE_LONG:normal2WStartPreamble();
    const uint32_t cost=estimatedTxAirtimeMs(9+length,requestPreamble)+estimatedTxAirtimeMs(15,authResponsePreamble());
    const uint8_t frequency=frequencyIndexForHz(kNormal2WTxFreqHz);
    mRfDutyBudget.advance(millis());
    if(!debugRfLimitsBypassed() && mRfDutyBudget.used(kNormal2WTxFreqHz)+cost>IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(kNormal2WTxFreqHz))) {
        state.result=IoHomeHeating::State::Result::QuotaDenied;state.nextPollMs=millis()+30000;
        if(reg==0x0110&&write){state.presenceResult=IoHomeHeating::PresenceResult::QuotaBlocked;channel->onHomeAwayCommandStatus();}return false;
    }
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.command=IoHomeCommand::WritePrivate;entry.sourceChannelIndex=c;entry.twoWayTxFreqIdx=frequency;
    entry.productContextRevision=channel->productContextRevision();entry.managementRead=true;
    std::memcpy(entry.managementKey,entry.encKey,16);entry.heatingLength=length;std::memcpy(entry.heatingData,data,length);
    if(++mNextHeatingToken==0)++mNextHeatingToken;entry.heatingToken=mNextHeatingToken;
    entry.maxAttempts=write?1:2;entry.active=true;entry.background=background;
    if(!queuePush(entry)){if(reg==0x0110&&write){state.presenceResult=IoHomeHeating::PresenceResult::QueueBlocked;channel->onHomeAwayCommandStatus();}return false;}
    state.node=channel->getNodeId();state.gateway=mOwnNodeId;state.revision=channel->productContextRevision();
    std::memcpy(state.key,entry.managementKey,16);state.token=entry.heatingToken;
    state.pendingRegister=reg;state.busy=true;state.initialRead=true;state.result=IoHomeHeating::State::Result::Queued;
    if(reg==0x0110&&write){state.presenceResult=IoHomeHeating::PresenceResult::Queued;channel->onHomeAwayCommandStatus();}
    if(write && IoHomeHeating::index(reg)>=0){
        state.values[IoHomeHeating::index(reg)]={};
        channel->onHeatingValue(reg,IoHomeHeating::Value{}); // clear validity, never publish the requested value
    }
    return true;
}

bool IoHomeController::heatingContextMatches(const IoHomeQueueEntry &entry) const
{
    if(!entry.heatingToken)return true;
    if(entry.sourceChannelIndex>=16)return false;
    const auto &state=mHeating[entry.sourceChannelIndex];
    const auto *ch=mModule?mModule->getChannel(entry.sourceChannelIndex):nullptr;
    if(entry.heatingData[1]==0x61 && entry.heatingData[3]==0x10 && (!ch||!ch->agiliaHomeAwayEnabled()))return false;
    return ch&&ch->selectedHeatingModel()==IoHomeAdelis::HeatingModel::Agilia&&
        qualifiedHeatingName(const_cast<IoHomecontrolChannel*>(ch),IoHomeAdelis::HeatingModel::Agilia)&&
        !ch->is1W()&&IoHomeHeating::actuator(ch->getProtocolIdentity())&&ch->getProtocolIdentity().ioAddress==entry.destNodeId&&
        state.busy&&state.token==entry.heatingToken&&state.gateway==mOwnNodeId&&
        state.node==entry.destNodeId&&state.revision==ch->productContextRevision()&&
        sampleIdentityMatches(entry.sourceChannelIndex,entry.destNodeId,entry.managementKey,state.revision);
}

void IoHomeController::finishHeating(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result)
{
    if(!entry.heatingToken||entry.sourceChannelIndex>=16)return;
    auto &state=mHeating[entry.sourceChannelIndex];if(state.token!=entry.heatingToken)return;
    auto *channel=channelForQueueEntry(entry);
    const bool presence=entry.heatingData[2]==1&&entry.heatingData[3]==0x10;
    const bool presenceWrite=presence&&entry.heatingData[1]==0x61;
    if(!heatingContextMatches(entry)){
        state.invalidate();state.result=IoHomeHeating::State::Result::IdentityChanged;
        if(presenceWrite){state.presenceResult=IoHomeHeating::PresenceResult::IdentityChanged;if(channel)channel->onHomeAwayCommandStatus();}return;
    }
    state.busy=false;
    if(result!=IoHomeCommandExchangeResult::Completed){
        state.result=mLastTxDutyDenied?IoHomeHeating::State::Result::QuotaDenied:
            result==IoHomeCommandExchangeResult::ExplicitlyRejected?IoHomeHeating::State::Result::Rejected:
            state.result==IoHomeHeating::State::Result::Invalid?IoHomeHeating::State::Result::Invalid:IoHomeHeating::State::Result::Timeout;
        state.nextPollMs=millis()+30000;
        if(presenceWrite){state.presenceResult=mLastTxDutyDenied?IoHomeHeating::PresenceResult::QuotaBlocked:
            result==IoHomeCommandExchangeResult::ExplicitlyRejected?IoHomeHeating::PresenceResult::Rejected:
            state.result==IoHomeHeating::State::Result::Invalid?IoHomeHeating::PresenceResult::Invalid:IoHomeHeating::PresenceResult::Timeout;
            if(channel)channel->onHomeAwayCommandStatus();}
        return;
    }
    const uint16_t reg=uint16_t(entry.heatingData[2])<<8|entry.heatingData[3];
    if(presenceWrite){
        IoHomeHeating::Value confirmed;
        if(!IoHomeHeating::decodeReply(entry.heatingData,entry.heatingLength,mRxFrame.data,mRxFrame.dataLen,confirmed)||!confirmed.valid){
            state.presenceResult=IoHomeHeating::PresenceResult::Invalid;
        }else{
            state.values[IoHomeHeating::index(0x0110)]={confirmed,static_cast<uint32_t>(millis()),entry.heatingToken,true};
            state.presenceResult=IoHomeHeating::PresenceResult::AcknowledgedEffectUnknown;state.result=IoHomeHeating::State::Result::CommandAcknowledged;
        }
        if(channel)channel->onHomeAwayCommandStatus();return; // no unproven automatic presence read/poll
    }
    if(entry.heatingData[1]==0x61){
        state.result=IoHomeHeating::State::Result::ReadbackPending;
        if(!requestHeatingRegister(channel,reg))state.result=IoHomeHeating::State::Result::Invalid;
        else state.result=IoHomeHeating::State::Result::ReadbackPending;
        return;
    }
    IoHomeHeating::Value value;
    if(!IoHomeHeating::decodeReply(entry.heatingData,entry.heatingLength,mRxFrame.data,mRxFrame.dataLen,value)) {
        state.result=IoHomeHeating::State::Result::Invalid;return;
    }
    if(reg==0x012A){state.result=IoHomeHeating::State::Result::Observed;
        logInfoP("Heating register=012A evidence=raw_read_not_setpoint_model bytes=%s",hexDump(value.bytes,value.length).c_str());return;} // opaque diagnostic, no extra per-channel slot
    if(presence){
        const auto &command=state.values[IoHomeHeating::index(0x0110)];
        if(command.observed&&command.decoded.valid&&value.valid){
            state.presenceResult=command.decoded.raw==value.raw?IoHomeHeating::PresenceResult::ReadbackVerifiedEffectUnknown:IoHomeHeating::PresenceResult::ReadbackDifferent;
            if(channel)channel->onHomeAwayCommandStatus();
        }
        return; // GET reports only raw register evidence; never an occupancy sensor
    }
    auto &observation=state.values[IoHomeHeating::index(reg)];
    observation={value,static_cast<uint32_t>(millis()),entry.heatingToken,true};
    state.result=value.sensorFault?IoHomeHeating::State::Result::SensorFault:IoHomeHeating::State::Result::Observed;
    if(channel)channel->onHeatingValue(reg,value);
}

bool IoHomeController::refreshHeating(uint8_t c)
{
    auto *ch=mModule&&c<16?mModule->getChannel(c):nullptr;
    if(!ch||ch->is1W()||!ch->isPaired()||!IoHomeHeating::actuator(ch->getProtocolIdentity()))return false;
    mHeating[c].refreshRemaining=7;mHeating[c].pollIndex=0;mHeating[c].nextPollMs=millis();return true;
}

bool IoHomeController::configureHeatingPoll(uint8_t c,uint16_t seconds)
{
    auto *ch=mModule&&c<16?mModule->getChannel(c):nullptr;
    if(!ch||ch->is1W()||!ch->isPaired()||!IoHomeHeating::actuator(ch->getProtocolIdentity())||(seconds&&seconds<60&&!debugRfLimitsBypassed()))return false;
    mHeating[c].pollIntervalMs=uint32_t(seconds)*1000;mHeating[c].nextPollMs=millis()+1000;return true;
}

void IoHomeController::serviceHeating()
{
    if(mAtlantic.status.stage==AtlanticStage::RollCall)return;
    if(!mModule||!mModule->managementRequestsAllowed())return;
    for(uint8_t slot=0;slot<16;++slot){
        const uint8_t c=(mHeatingNextChannel+slot)%16;
        auto &state=mHeating[c];auto *ch=mModule->getChannel(c);
        if(state.node&&(!ch||!IoHomeHeating::actuator(ch->getProtocolIdentity())||state.gateway!=mOwnNodeId||
            !sampleIdentityMatches(c,state.node,state.key,state.revision))) {state.invalidate();continue;}
        if(!ch||ch->selectedHeatingModel()!=IoHomeAdelis::HeatingModel::Agilia||ch->is1W()||!ch->isPaired()||!IoHomeHeating::actuator(ch->getProtocolIdentity())||ch->getProtocolIdentity().ioAddress!=ch->getNodeId())continue;
        if(state.busy||!idleForManagedOperation()||(!debugRfLimitsBypassed()&&mHeatingNextAdmissionMs&&int32_t(millis()-mHeatingNextAdmissionMs)<0))continue;
        if(!qualifiedHeatingName(ch,IoHomeAdelis::HeatingModel::Agilia)&&(state.pollIntervalMs||state.refreshRemaining)){
            requestHeatingNameQualification(ch);state.nextPollMs=millis()+10000U;mHeatingNextChannel=(c+1)%16;continue;
        }
        if((state.refreshRemaining || state.pollIntervalMs) &&
           (!state.nextPollMs || int32_t(millis()-state.nextPollMs)>=0)){
            const uint16_t reg=(!state.initialRead&&!state.refreshRemaining)?0x0115:IoHomeHeating::registers[state.pollIndex%7].reg;
            const bool queued=requestHeatingRegister(ch,reg,false,0,true);
            mHeatingNextAdmissionMs=millis()+10000;mHeatingNextChannel=(c+1)%16; // global spacing, including 16-channel startup
            if(queued){if(state.refreshRemaining)--state.refreshRemaining;state.pollIndex=(state.pollIndex+1)%7;state.nextPollMs=millis()+
                (state.refreshRemaining?(debugRfLimitsBypassed()?0:10000):state.pollIntervalMs?state.pollIntervalMs/7:30000);}
            return;
        }
    }
}

void IoHomeController::printHeatingStatus(uint8_t c) const
{
    if(c>=16)return;const auto &state=mHeating[c];
    logInfoP("HomeAway command_status=%s; last confirmed command is not measured occupancy or thermal effect",IoHomeHeating::presenceResultName(state.presenceResult));
    logInfoP("Heating channel=%u node=%06X result=%s busy=%u pollMs=%lu",c+1,state.node,
        IoHomeHeating::resultName(state.result),state.busy,(unsigned long)state.pollIntervalMs);
    for(uint8_t i=0;i<IoHomeHeating::count;++i){const auto &o=state.values[i];
        logInfoP("  register=%04X name=%s observed=%u valid=%u value=%s raw_length=%u token=%lu timestampMs=%lu",
            IoHomeHeating::registers[i].reg,IoHomeHeating::registers[i].name,o.observed,o.decoded.valid,
            o.decoded.valid?std::to_string(o.decoded.value).c_str():"unknown",o.decoded.length,(unsigned long)o.token,(unsigned long)o.timestampMs);
    }
}

bool IoHomeController::sendGarageStoredPartial(IoHomecontrolChannel *channel)
{
    if(!channel||!channel->isPaired()||channel->is1W()||!channel->allowsActuatorControls())return false;
    const auto &id=channel->getProtocolIdentity();const auto *profile=channel->getEffectiveProfileDescriptor();
    if(!id.valid||!id.fullMetadata||id.ioAddress!=channel->getNodeId()||id.nodeClass!=IoHomeNodeClass::Actuator||
       id.profile!=5||(id.subProfile!=0&&id.subProfile!=58)||!profile||profile->profile!=5||profile->subProfile!=id.subProfile)return false;
    // Stored selector, never a scalar target or a programming command. One attempt:
    // a repeated special selector may stop/toggle a movement after an ambiguous reply.
    const uint8_t body[]={1,0x63,0xD8,0x09,0,0};
    if(!sendRawTwoWayExecute(channel,body,sizeof(body),true))return false;
    auto &entry=mCmdQueue[(mQueueHead+IOHC_CMD_QUEUE_SIZE-1)%IOHC_CMD_QUEUE_SIZE];
    entry.twoWayProfileBoundExecute=true;entry.productContextRevision=channel->productContextRevision();
    std::memcpy(entry.managementKey,channel->getEncryptionKey(),16);return true;
}

bool IoHomeController::sendWindowTravelCommand(IoHomecontrolChannel *channel,uint8_t position,uint8_t speed)
{
    if(!channel||!channel->isPaired()||channel->is1W()||!channel->allowsActuatorControls()||speed<1||speed>3||
       (position>100&&position!=0xD8))return false;
    const auto &id=channel->getProtocolIdentity();const auto *profile=channel->getEffectiveProfileDescriptor();
    if(!id.valid||!id.fullMetadata||id.ioAddress!=channel->getNodeId()||id.manufacturerId!=1||id.profile!=4||id.subProfile>1||
       id.nodeClass!=IoHomeNodeClass::Actuator||!profile||profile->profile!=4||profile->subProfile!=id.subProfile)return false;
    if(channel->windowMainOnly()&&speed!=1)return false;
    const uint16_t main=position<=100?uint16_t(position)*512U:uint16_t(position)<<8;
    uint8_t body[]={1,channel->getConfigured2WAcei(),uint8_t(main>>8),uint8_t(main),0,0,0,0};
    const uint8_t length=speed==1?6:8;
    if(length==8){body[4]=0x80;body[5]=0xD8;body[6]=speed==2?5:6;}
    if(!sendRawTwoWayExecute(channel,body,length))return false;
    // Keep user-percent correlation for optimistic rollback; raw bytes stay frozen.
    auto &entry=mCmdQueue[(mQueueHead+IOHC_CMD_QUEUE_SIZE-1)%IOHC_CMD_QUEUE_SIZE];entry.param=position;
    entry.twoWayProfileBoundExecute=true;entry.productContextRevision=channel->productContextRevision();
    std::memcpy(entry.managementKey,channel->getEncryptionKey(),16);
    return true;
}

bool IoHomeController::sendRawTwoWayExecute(IoHomecontrolChannel *iChannel,
                                            const uint8_t *iPayload, uint8_t iPayloadLen,
                                            bool iSingleAttempt)
{
    if (!iChannel || iChannel->is1W() || !iChannel->isPaired() ||
        iPayload == nullptr ||
        (iPayloadLen != IOHC_2W_RAW_EXEC_SHORT_LEN &&
         iPayloadLen != IOHC_2W_RAW_EXEC_EXTENDED_LEN))
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iChannel->getNodeId();
    lEntry.encKey = iChannel->getEncryptionKey();
    lEntry.command = IoHomeCommand::Execute;
    // Preserve the main byte for the existing STOP/favourite result and retry
    // policies. The raw payload itself is stored independently and never
    // rebuilt from these decoded fields.
    lEntry.param = iPayload[2];
    lEntry.param2 = iPayload[3];
    lEntry.param3 = 0xFF;
    lEntry.twoWayRawExecute = true;
    lEntry.twoWayRawLen = iPayloadLen;
    memcpy(lEntry.twoWayRawData, iPayload, iPayloadLen);
    lEntry.sourceChannelIndex = channelIndexFor(iChannel);
    lEntry.retries = 0;
    lEntry.maxAttempts = (iSingleAttempt || iPayload[2] == 0xD8)
                             ? 1 : 0;
    lEntry.retryReason = TwoWayRetryReason::Initial;
    lEntry.background = false;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::buildRawTwoWayExecuteFrame(IoHomeFrame &oFrame,
                                                  uint32_t iSrcNodeId,
                                                  uint32_t iDestNodeId,
                                                  bool iLowPower,
                                                  const uint8_t *iPayload,
                                                  uint8_t iPayloadLen)
{
    if (iPayload == nullptr ||
        (iPayloadLen != IOHC_2W_RAW_EXEC_SHORT_LEN &&
         iPayloadLen != IOHC_2W_RAW_EXEC_EXTENDED_LEN))
        return false;

    oFrame.init();
    oFrame.setStart2W();
    oFrame.setSrcNode(iSrcNodeId);
    oFrame.setDestNode(iDestNodeId);
    oFrame.setLowPower(iLowPower);
    oFrame.commandId = IoHomeCommand::Execute;
    memcpy(oFrame.data, iPayload, iPayloadLen);
    oFrame.dataLen = iPayloadLen;
    oFrame.hasHmac = false;
    return true;
}

bool IoHomeController::sendOneWayExecuteWithType(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                                 uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                                 uint8_t iBroadcastType)
{
    return sendOneWayExecuteWithDestination(iDestNodeId, iEncKey, iMain, iFp1, iFp2,
                                            OneWayDestinationMode::ExplicitType,
                                            iBroadcastType, 0);
}

bool IoHomeController::sendOneWayChannelExecuteWithType(IoHomecontrolChannel *iChannel,
                                                        uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                                        uint8_t iBroadcastType)
{
    if (!iChannel || !iChannel->is1W())
        return false;
    IoHomecontrolChannel *lProfileChannel = oneWayProfileForChannel(iChannel);
    if (!lProfileChannel || !lProfileChannel->hasOneWayControllerIdentity())
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iChannel->getNodeId();
    lEntry.encKey = iChannel->getEncryptionKey();
    lEntry.command = IoHomeCommand::Execute;
    lEntry.oneWayStandardExecute = true;
    lEntry.oneWayMain = iMain;
    lEntry.oneWayAcei = effectiveOneWayAcei(iChannel);
    lEntry.oneWayFp1 = iFp1;
    lEntry.oneWayFp2 = iFp2;
    lEntry.oneWayBroadcastType = iBroadcastType & 0x3F;
    lEntry.oneWayBroadcastTypeExplicit = true;
    lEntry.oneWayDestinationMode = OneWayDestinationMode::ExplicitType;
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex = channelIndexFor(iChannel);
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendOneWayExecuteWithDestination(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                                        uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                                        OneWayDestinationMode iDestinationMode,
                                                        uint8_t iBroadcastType,
                                                        uint32_t iExactDestination)
{
    const uint8_t lResolvedType = (iDestinationMode == OneWayDestinationMode::ProfileTyped)
                                      ? oneWayBroadcastTypeForNode(iDestNodeId)
                                      : (iBroadcastType & 0x3F);
    const OneWayCommandProfile lProfile = oneWayCommandProfileForType(lResolvedType);
    IoHomecontrolChannel *lOneWayChannel = channelForNode(iDestNodeId);
    const uint8_t lAcei = lOneWayChannel && lOneWayChannel->is1W()
                              ? effectiveOneWayAcei(lOneWayChannel)
                              : lProfile.acei;
    return sendOneWayExecuteWithTemplate(iDestNodeId, iEncKey, lAcei, iMain, iFp1, iFp2,
                                         iDestinationMode, iBroadcastType, iExactDestination);
}

bool IoHomeController::sendOneWayExecuteWithTemplate(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                                     uint8_t iAcei, uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                                     OneWayDestinationMode iDestinationMode,
                                                     uint8_t iBroadcastType,
                                                     uint32_t iExactDestination)
{
    if (iEncKey == nullptr)
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId;
    lEntry.encKey = iEncKey;
    lEntry.command = IoHomeCommand::Execute;
    lEntry.oneWayStandardExecute = true;
    lEntry.oneWayMain = iMain;
    lEntry.oneWayAcei = iAcei;
    lEntry.oneWayFp1 = iFp1;
    lEntry.oneWayFp2 = iFp2;
    lEntry.oneWayBroadcastType = (iDestinationMode == OneWayDestinationMode::ProfileTyped)
                                     ? oneWayBroadcastTypeForNode(iDestNodeId)
                                     : (iBroadcastType & 0x3F);
    lEntry.oneWayBroadcastTypeExplicit = (iDestinationMode == OneWayDestinationMode::ExplicitType);
    lEntry.oneWayDestinationMode = iDestinationMode;
    lEntry.oneWayExactDestination = iExactDestination & 0x00FFFFFF;
    lEntry.sourceChannelIndex = 0xFF;
    lEntry.retries = 0;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendSetName(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                   const char *iName, uint8_t iNameLen)
{
    if (iNameLen > IOHC_NAME_MAX_SIZE)
        iNameLen = IOHC_NAME_MAX_SIZE;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId;
    lEntry.encKey = iEncKey;
    lEntry.command = IoHomeCommand::SetName;
    lEntry.retries = 0;
    lEntry.active = true;
    memcpy(lEntry.nameData, iName, iNameLen);
    lEntry.nameLen = iNameLen;
    return queuePush(lEntry);
}

bool IoHomeController::buildControllerChallengeResponse(IoHomeFrame &oFrame,
    uint32_t iSource, uint32_t iDestination, const IoHomeFrame &iWorkingRequest,
    const uint8_t iChallenge[6], const uint8_t iKey[16])
{
    return build2WChallengeResponse(oFrame, iSource, iDestination,
        TwoWaySenderRole::Controller, iWorkingRequest, iChallenge, iKey);
}

bool IoHomeController::sendIdentify(uint32_t node, const uint8_t *key, uint8_t duration)
{
    auto *channel=channelForNode(node);
    if(!channel||!channel->isPaired()||channel->is1W()||!key||
       std::memcmp(key,channel->getEncryptionKey(),16)||duration!=2)return false;
    const auto &id=channel->getProtocolIdentity();
    if(!id.valid||id.ioAddress!=node||id.manufacturerId!=1||id.profile!=4||id.subProfile!=1)return false;
    return sendCommand(node,key,IoHomeCommand::Identify,duration);
}

bool IoHomeController::sendBatteryStatusQuery(uint32_t iDestNodeId, const uint8_t *iEncKey)
{
    IoHomecontrolChannel *lCh = channelForNode(iDestNodeId);
    if (lCh && lCh->is1W())
        return false;
    return lCh&&iEncKey&&!std::memcmp(iEncKey,lCh->getEncryptionKey(),16)&&requestBatteryPrivate(lCh,6);
}

bool IoHomeController::sendBatteryStateQuery(uint32_t iDestNodeId, const uint8_t *iEncKey)
{
    IoHomecontrolChannel *lCh = channelForNode(iDestNodeId);
    if (lCh && lCh->is1W())
        return false;
    return lCh&&iEncKey&&!std::memcmp(iEncKey,lCh->getEncryptionKey(),16)&&requestBatteryPrivate(lCh,9);
}

bool IoHomeController::sendTiltStatusQuery(uint32_t iDestNodeId, const uint8_t *iEncKey)
{
    IoHomecontrolChannel *lCh = channelForNode(iDestNodeId);
    if (lCh && lCh->is1W())
        return false;
    return sendCommand(iDestNodeId, iEncKey, IoHomeCommand::Private, 0x03, 0x20, 0x01);
}

bool IoHomeController::requestBatteryPrivate(IoHomecontrolChannel *channel,uint8_t function) {
    if(!channel||channel->batteryMonitoring()!=2||!channel->isPaired()||channel->is1W()||(function!=6&&function!=9)||
       !mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation())return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.command=IoHomeCommand::Private;entry.param=function;entry.param2=0xFF;entry.param3=0xFF;
    entry.managementRead=true;std::memcpy(entry.managementKey,channel->getEncryptionKey(),16);
    entry.productContextRevision=channel->productContextRevision();entry.sourceChannelIndex=channelIndexFor(channel);
    entry.maxAttempts=1;entry.background=true;entry.active=true;entry.batteryDiagnostic=true;
    if(!queuePush(entry))return false;
    if(entry.sourceChannelIndex<16)mBatteryDiagnostics[entry.sourceChannelIndex].begin(entry.destNodeId,entry.managementKey,entry.productContextRevision,function,millis());
    return true;
}
bool IoHomeController::requestBatteryObjects(IoHomecontrolChannel *channel) {
    if(!channel||channel->batteryMonitoring()!=2||mBatterySequenceChannel<16||mDynamicSequenceChannel<16||!mModule||!mModule->managementRequestsAllowed())return false;
    const uint8_t index=channel->getProtocolIdentity().manufacturerId==2?0:3;
    const uint16_t objects[]={0xA601,0xA607,0xA60E,9,0x4003};
    if(!requestObjectRead(channel,index<3?2:0,objects[index],0,1024))return false;
    mBatterySequenceChannel=channelIndexFor(channel);mBatterySequenceIndex=index;mBatterySequenceToken=mObjectReadToken;
    mBatterySequenceNode=channel->getNodeId();mBatterySequenceRevision=channel->productContextRevision();std::memcpy(mBatterySequenceKey,channel->getEncryptionKey(),16);return true;
}
void IoHomeController::serviceBatteryObjects() {
    if(mObjectRead.stage()==IoHomeObjectTransfer::Stage::Done&&mObjectReadToken!=mBatteryObjectConsumedToken) {
        mBatteryObjectConsumedToken=mObjectReadToken;const auto *opening=mObjectRead.openingData();
        const uint16_t object=uint16_t(opening[3])<<8|opening[4];
        if(mModule&&objectReadIdentityValid()&&opening[5]==0&&opening[6]==0&&ioHomeBatteryObject(opening[1],object)) {
            auto *channel=mModule->getChannel(mObjectReadChannel);
            if(channel&&channel->batteryMonitoring()==2) {
                auto &d=mBatteryDiagnostics[mObjectReadChannel];
                if(d.token==mObjectReadToken){d.observe(IoHomeBatteryDiagnostic::State::ReplyReceived,millis());d.observe(IoHomeBatteryDiagnostic::State::Complete,millis());}
                channel->onBatteryObject(opening[1],object,mObjectRead.data(),mObjectRead.transferred());
            }
        }
    }
    if(mBatterySequenceChannel>=16)return;
    auto *channel=mModule?mModule->getChannel(mBatterySequenceChannel):nullptr;
    if(!channel||channel->batteryMonitoring()!=2||!sampleIdentityMatches(mBatterySequenceChannel,mBatterySequenceNode,mBatterySequenceKey,mBatterySequenceRevision)||mObjectReadToken!=mBatterySequenceToken) {
        cancelObjectRead(mBatterySequenceToken);mBatterySequenceChannel=0xFF;return;
    }
    if(mObjectRead.active())return;
    auto &diagnostic=mBatteryDiagnostics[mBatterySequenceChannel];
    if(diagnostic.result==IoHomeBatteryDiagnostic::State::DutyBlocked) {
        for(uint8_t i=mBatterySequenceIndex+1;i<5;++i)diagnostic.objects[i]=IoHomeBatteryDiagnostic::State::DutyBlocked;
        mBatterySequenceChannel=0xFF;return; // no repeated sends after exhausted quota
    }
    using S=IoHomeObjectTransfer::Stage;
    if(mObjectRead.stage()==S::Done||mObjectRead.stage()==S::Rejected)diagnostic.observe(IoHomeBatteryDiagnostic::State::ReplyReceived,millis());
    diagnostic.observe(mObjectRead.stage()==S::Done?IoHomeBatteryDiagnostic::State::Complete:
        mObjectRead.stage()==S::Rejected?IoHomeBatteryDiagnostic::State::Unsupported:
        mObjectRead.stage()==S::Timeout?IoHomeBatteryDiagnostic::State::Timeout:IoHomeBatteryDiagnostic::State::Failed,millis());
    if(mState!=ControllerState::Idle||!queueEmpty())return;
    if(++mBatterySequenceIndex>=5){mBatterySequenceChannel=0xFF;return;}
    const uint16_t objects[]={0xA601,0xA607,0xA60E,9,0x4003};
    if(!requestObjectRead(channel,mBatterySequenceIndex<3?2:0,objects[mBatterySequenceIndex],0,1024)){mBatterySequenceChannel=0xFF;return;}
    mBatterySequenceToken=mObjectReadToken;
}

const IoHomeController::DynamicActuatorState &IoHomeController::dynamicActuatorState(uint8_t channel)const {
    static const DynamicActuatorState empty{};
    if(channel>=16)return empty;
    const auto &state=mDynamicActuators[channel];
    return state.revision&&sampleIdentityMatches(channel,state.node,state.key,state.revision)?state:empty;
}
bool IoHomeController::requestDynamicCapabilities(IoHomecontrolChannel *channel) {
    if(!channel||!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||
       mDynamicSequenceChannel<16||mBatterySequenceChannel<16)return false;
    const auto &evidence=channel->getProductIdentityEvidence();
    const uint8_t index=channelIndexFor(channel);
    if(index>=16||channel->is1W()||!channel->isPaired()||!channel->hasProtocolIdentity()||
       channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Actuator||evidence.generalInfo1Len<=10||evidence.generalInfo1[10]<4)return false;
    if(!requestObjectRead(channel,0,0x8100,0,1024))return false;
    auto &state=mDynamicActuators[index];state={};state.node=channel->getNodeId();
    state.revision=channel->productContextRevision();std::memcpy(state.key,channel->getEncryptionKey(),16);
    state.attempted=true;mDynamicSequenceChannel=index;mDynamicSequenceIndex=0;mDynamicSequenceToken=mObjectReadToken;
    return true;
}
void IoHomeController::serviceDynamicActuators() {
    // Discard cached raw/normalized state after reassignment, key or profile change.
    for(uint8_t i=0;i<16;++i) {
        auto &state=mDynamicActuators[i];
        if(state.revision&&!sampleIdentityMatches(i,state.node,state.key,state.revision))state={};
    }
    if(mDynamicSequenceChannel<16) {
        auto &state=mDynamicActuators[mDynamicSequenceChannel];
        if(!state.revision||mObjectReadToken!=mDynamicSequenceToken||!mModule||!mModule->managementRequestsAllowed()) {
            cancelObjectRead(mDynamicSequenceToken);mDynamicSequenceChannel=0xFF;return;
        }
        if(mObjectRead.active())return;
        if(mObjectRead.stage()==IoHomeObjectTransfer::Stage::Done&&objectReadIdentityValid()&&!state.objectComplete[mDynamicSequenceIndex]) {
            const auto *opening=mObjectRead.openingData();
            const uint16_t expected=mDynamicSequenceIndex?0x8103:0x8100;
            if(opening[1]==0&&opening[3]==uint8_t(expected>>8)&&opening[4]==uint8_t(expected)&&opening[5]==0&&opening[6]==0) {
                state.rawObjects[mDynamicSequenceIndex].assign(mObjectRead.data(),mObjectRead.data()+mObjectRead.transferred());
                state.objectComplete[mDynamicSequenceIndex]=true;
                logInfoP("Dynamic object node=%06X object=%04X len=%u RAW / SCHEMA UNKNOWN data=%s",
                    state.node,expected,unsigned(mObjectRead.transferred()),hexDump(mObjectRead.data(),mObjectRead.transferred()).c_str());
            }
        }
        if(mState!=ControllerState::Idle||!queueEmpty())return;
        if(mDynamicSequenceIndex==0) {
            auto *channel=mModule?mModule->getChannel(mDynamicSequenceChannel):nullptr;
            // Always attempt both objects, even when 8100 timed out/rejected.
            if(requestObjectRead(channel,0,0x8103,0,1024)) {
                mDynamicSequenceIndex=1;mDynamicSequenceToken=mObjectReadToken;return;
            }
        }
        logInfoP("Dynamic capability enrichment node=%06X 8100=%u 8103=%u; decoder unavailable, normal controls retained",
            state.node,state.objectComplete[0],state.objectComplete[1]);
        mDynamicSequenceChannel=0xFF;return;
    }
    // Once per bound identity per boot. Never retry optional failures forever.
    if(!mModule||!mRadio.isInitialized()||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||mBatterySequenceChannel<16)return;
    for(uint8_t i=0;i<16;++i) {
        auto *channel=mModule->getChannel(i);
        if(channel&&!mDynamicActuators[i].attempted&&requestDynamicCapabilities(channel))return;
    }
}
void IoHomeController::printDynamicActuatorStatus(uint8_t channel) {
    const auto &state=dynamicActuatorState(channel);
    logInfoP("Dynamic node=%06X attempted=%u 8100=%u (%u bytes) 8103=%u (%u bytes)",state.node,state.attempted,
        state.objectComplete[0],unsigned(state.rawObjects[0].size()),state.objectComplete[1],unsigned(state.rawObjects[1].size()));
    logInfoP("Capability wire schema and event decoder unavailable; no subscriptions sent, no sensor or battery percent published");
    for(unsigned i=0;i<2;++i)if(state.objectComplete[i])logInfoP("  object=%04X raw=%s",i?0x8103:0x8100,
        hexDump(state.rawObjects[i].data(),state.rawObjects[i].size()).c_str());
}

bool IoHomeController::objectReadIdentityValid() const
{
    return sampleIdentityMatches(mObjectReadChannel,mObjectReadPeer,mObjectReadKey,mObjectReadRevision);
}
bool IoHomeController::enqueueObjectReadPart(bool opening)
{
    IoHomeQueueEntry entry{};entry.destNodeId=mObjectReadPeer;entry.encKey=mObjectReadKey;
    entry.managementRead=true;std::memcpy(entry.managementKey,mObjectReadKey,16);
    entry.objectReadToken=mObjectReadToken;entry.sourceChannelIndex=mObjectReadChannel;entry.productContextRevision=mObjectReadRevision;
    entry.batteryDiagnostic=mObjectReadChannel<16&&mBatteryDiagnostics[mObjectReadChannel].token==mObjectReadToken;
    entry.command = opening ? (mNaiaObjectWriting ? IoHomeCommand::NaiaWriteOpen : IoHomeCommand::Unknown46Request) :
        IoHomeCommand::Unknown4ARequest;
    if (mAtlanticObjectOffset) entry.twoWayTxFreqIdx = frequencyIndexForHz(kNormal2WTxFreqHz);
    entry.objectReadLength=opening?9:mObjectRead.pendingSize();
    std::memcpy(entry.objectReadData,opening?mObjectRead.openingData():mObjectRead.pendingData(),entry.objectReadLength);
    entry.maxAttempts=1;entry.active=true;return queuePush(entry);
}
bool IoHomeController::configureObjectReadTiming(IoHomecontrolChannel *channel,uint16_t gapMs,uint32_t budgetMs)
{
    const uint8_t index=channelIndexFor(channel);
    if(!channel||index>=16||!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||
       !channel->isPaired()||channel->is1W()||!channel->productContextRevision()||gapMs>2000||budgetMs<30000||budgetMs>120000)return false;
    if(!mObjectReadTiming)mObjectReadTiming.reset(new(std::nothrow) ObjectReadTiming[16]);
    if(!mObjectReadTiming)return false;
    auto &timing=mObjectReadTiming[index];timing.node=channel->getNodeId();timing.revision=channel->productContextRevision();
    std::memcpy(timing.key,channel->getEncryptionKey(),16);timing.gapMs=gapMs;timing.budgetMs=budgetMs;return true;
}
void IoHomeController::observeForeignObjectTransfer(const IoHomeFrame &frame, const RadioReceiveEvidence &evidence)
{
    const uint8_t command = uint8_t(frame.commandId);
    const uint32_t source = frame.getSrcNodeId(), destination = frame.getDestNodeId();
    if (command < 0x46 || command > 0x4B || !mModule ||
        source == mOwnNodeId || destination == mOwnNodeId ||
        getAddressClass(source) != IoHomeAddressClass::Unicast ||
        getAddressClass(destination) != IoHomeAddressClass::Unicast ||
        !evidence.admissible() || !evidence.transportCrcValid())
        return;

    const uint32_t now = millis();
    for (const auto node : {source, destination})
    {
        auto *channel = channelForNode(node);
        const uint8_t index = channelIndexFor(channel);
        if (index < 16 && channel && channel->isPaired() && !channel->is1W())
            mForeignObjectRead[index] = {node, now};
    }
}

bool IoHomeController::requestObjectRead(IoHomecontrolChannel *channel,uint8_t provider,uint16_t key,uint16_t offset,uint16_t span)
{
    return beginObjectRead(channel, provider, key, offset, span, AtlanticObjectModel::None);
}

bool IoHomeController::requestAlfeaReading(IoHomecontrolChannel *channel, uint16_t offset, bool secondZoneSelected)
{
    if (IoHomeAlfeaRead::secondZone(offset) && !secondZoneSelected)
        return false;
    if (!channel || !mModule || !mModule->managementRequestsAllowed() || !idleForManagedOperation())
        return false;
    const auto &id = channel->getProtocolIdentity();
    if (!id.valid || id.ioAddress != channel->getNodeId() || id.manufacturerId != 0x0C ||
        id.profile != 0x16 || id.subProfile != 1 || twoWayIdentityCollision())
        return false;
    return beginObjectRead(channel, 0x0C, 0x1001, offset, IoHomeAlfeaRead::valueLength(offset), AtlanticObjectModel::Alfea);
}

bool IoHomeController::alfeaReading(IoHomeAlfeaRead::Reading &reading) const
{
    return mAtlanticObjectModel == AtlanticObjectModel::Alfea && !mAtlanticPreparing &&
        !mAtlanticDataOpenPending && objectReadIdentityValid() &&
        uint32_t(millis() - mAtlanticCompletedMs) < 1800000U &&
        mObjectRead.stage() == IoHomeObjectTransfer::Stage::Done &&
        IoHomeAlfeaRead::decode(mAtlanticObjectOffset, mObjectRead.data(), mObjectRead.transferred(), reading);
}

bool IoHomeController::requestNaiaReading(IoHomecontrolChannel *channel, uint16_t offset)
{
    if (!channel || !mModule || !mModule->managementRequestsAllowed() ||
        !idleForManagedOperation() || twoWayIdentityCollision())
        return false;
    const auto &id = channel->getProtocolIdentity();
    if (!id.valid || id.ioAddress != channel->getNodeId() ||
        id.manufacturerId != 0x0C || id.profile != 0x16 || id.subProfile != 2)
        return false;
    return beginObjectRead(channel, 0x0C, 0x1001, offset, IoHomeNaiaRead::valueLength(offset), AtlanticObjectModel::Naia);
}

bool IoHomeController::naiaReadComplete() const
{
    return mAtlanticObjectModel == AtlanticObjectModel::Naia && !mAtlanticPreparing &&
        !mAtlanticDataOpenPending && objectReadIdentityValid() &&
        uint32_t(millis() - mAtlanticCompletedMs) < 1800000U &&
        mObjectRead.stage() == IoHomeObjectTransfer::Stage::Done;
}

bool IoHomeController::naiaReading(IoHomeNaiaRead::Reading &reading) const
{
    return naiaReadComplete() &&
        IoHomeNaiaRead::decode(mAtlanticObjectOffset, mObjectRead.data(), mObjectRead.transferred(), reading);
}

bool IoHomeController::naiaZoneName(uint8_t index, char (&name)[13]) const
{
    return naiaReadComplete() &&
        IoHomeNaiaRead::zoneName(mAtlanticObjectOffset, mObjectRead.data(), mObjectRead.transferred(), index, name);
}

bool IoHomeController::beginObjectRead(IoHomecontrolChannel *channel, uint8_t provider, uint16_t key,
                                      uint16_t offset, uint16_t span, AtlanticObjectModel model)
{
    const bool atlantic = model != AtlanticObjectModel::None;
    if(!channel||!channel->isPaired()||channel->is1W()||mState!=ControllerState::Idle||!queueEmpty()||
        mPassiveMode||mGatewayMode||mOneWayKeyReceiveActive||mKeyExtractArmed||mNetworkScanActive||mObjectRead.active()||mObjectReadToken==0xFFFFFFFF||!span)return false;
    // Metadata/database views plus explicit opt-in battery objects. A607 can
    // contain keys: its full buffer is blocked from ETS slice readback;
    // battery diagnostics only print non-key fields. No object writes.
    const bool allowed=(provider==0&&(key<=3||key==0x030A||key==0x8001||key==0x8002||key==0x8005||key==0x8100||key==0x8103||key==0x4300||key==0x4302))||(provider==0x0B&&key==0xC000);
    if(!atlantic&&!allowed&&!(channel->batteryMonitoring()==2&&ioHomeBatteryObject(provider,key)&&offset==0))return false;
    const uint8_t index=channelIndexFor(channel);if(index>=16)return false;
    const auto &foreign = mForeignObjectRead[index];
    if (foreign.node == channel->getNodeId() && uint32_t(millis() - foreign.heardMs) < 15000U)
        return false;
    const auto *timing=mObjectReadTiming?&mObjectReadTiming[index]:nullptr;
    const bool configured=timing&&timing->node==channel->getNodeId()&&timing->revision==channel->productContextRevision()&&
        !std::memcmp(timing->key,channel->getEncryptionKey(),16);
    const auto now = millis();
    const auto token = mObjectReadToken + 1;
    if (atlantic) {
        if (!mObjectRead.begin(IoHomeObjectTransfer::Direction::Read, channel->getNodeId(), token,
                               0x0C, 0x1001, offset, 0, now, 30000, 0x08, 0, true))
            return false;
    } else if (!mObjectRead.begin(IoHomeObjectTransfer::Direction::Read, channel->getNodeId(), token,
                                  provider, key, offset, span, now, configured ? timing->budgetMs : 30000)) {
        return false;
    }
    mNaiaObjectWriting = false;
    mAtlanticObjectModel = model;
    mAtlanticObjectOffset = atlantic ? offset : 0;
    mAtlanticPreparing = atlantic;
    mNaiaStatusRetried = false;
    mAtlanticObjectStartedMs = now;
    mAtlanticDataOpenPending = false;
    mAtlanticCompletedMs = 0;
    mObjectReadGapMs = atlantic ? 650 : configured ? timing->gapMs : 0;
    mObjectReadReadyMs = now;
    ++mObjectReadToken;mObjectReadPeer=channel->getNodeId();mObjectReadChannel=index;mObjectReadRevision=channel->productContextRevision();std::memcpy(mObjectReadKey,channel->getEncryptionKey(),16);
    if(ioHomeBatteryObject(provider,key)&&channel->batteryMonitoring()==2) {
        auto &d=mBatteryDiagnostics[index];
        if(mBatterySequenceChannel!=index||!d.matches(channel->getNodeId(),channel->getEncryptionKey(),channel->productContextRevision())||d.action)
            d.begin(channel->getNodeId(),channel->getEncryptionKey(),channel->productContextRevision(),0,millis());
        if(channel->getProtocolIdentity().manufacturerId!=2)for(uint8_t i=0;i<3;++i)d.objects[i]=IoHomeBatteryDiagnostic::State::NotApplicable;
        d.token=mObjectReadToken;d.objectSlot=key==0xA601?0:key==0xA607?1:key==0xA60E?2:key==9?3:4;
        d.observe(IoHomeBatteryDiagnostic::State::Queued,millis());
    }
    if(!enqueueObjectReadPart(true)){mObjectRead.fail();return false;}return true;
}
bool IoHomeController::cancelObjectRead(uint32_t token){return mObjectRead.cancel(token);}
void IoHomeController::serviceObjectRead()
{
    if(mObjectRead.active()) {
        if(!objectReadIdentityValid())mObjectRead.fail(true);
        mObjectRead.tick(millis());
    }
    if(!mObjectRead.active()) {
        if(!mObjectReadToken)return;
        // A local cancel/deadline cannot retract bytes already on air.
        if(mCurrentCmd.active&&mCurrentCmd.objectReadToken==mObjectReadToken) {
            if(mRadio.state()==RadioState::Transmitting&&!mRadio.isTxDone())return;
            mCurrentCmd.active=false;mState=ControllerState::Idle;
        }
        // Cancellation can be followed by newly admitted unrelated work before
        // this service runs. Remove only this transfer's queued parts, keeping
        // the ring's remaining entries in order (at most seven bounded copies).
        uint8_t write=mQueueTail;
        for(uint8_t read=mQueueTail;read!=mQueueHead;read=(read+1)%IOHC_CMD_QUEUE_SIZE) {
            if(mCmdQueue[read].objectReadToken==mObjectReadToken)continue;
            if(write!=read)mCmdQueue[write]=mCmdQueue[read];
            write=(write+1)%IOHC_CMD_QUEUE_SIZE;
        }
        mQueueHead=write;
        return;
    }
    const uint32_t dataOpenGap = !mAtlanticPreparing && mAtlanticObjectModel == AtlanticObjectModel::Naia &&
        IoHomeNaiaRead::gasCounter(mAtlanticObjectOffset) ? 2500U : mObjectReadGapMs;
    if (mAtlanticDataOpenPending && mState == ControllerState::Idle && queueEmpty() &&
        uint32_t(millis() - mObjectReadReadyMs) >= dataOpenGap) {
        const auto &foreign = mForeignObjectRead[mObjectReadChannel];
        if (foreign.node == mObjectReadPeer && uint32_t(millis() - foreign.heardMs) < 15000U)
            return;
        mAtlanticDataOpenPending = false;
        if (!enqueueObjectReadPart(true)) mObjectRead.fail();
    }
    if(mObjectRead.stage()==IoHomeObjectTransfer::Stage::Ready&&mState==ControllerState::Idle&&queueEmpty()) {
        if(uint32_t(millis()-mObjectReadReadyMs)<mObjectReadGapMs)return;
        bool prepared = false;
        if (mNaiaObjectWriting) {
            uint16_t offset = 0;
            uint8_t payload[2]{};
            const auto &job = mNaiaControl;
            const auto length = IoHomeNaiaControl::writeValue(job.phase, job.target, job.hours, job.mode,
                job.request == IoHomeNaiaControl::Request::CancelOverride, offset, payload);
            if (job.pending() && length && offset == mAtlanticObjectOffset) {
                prepared = mObjectRead.transferred() ? mObjectRead.next(0) : mObjectRead.next(1, payload, length);
            }
        } else {
            prepared = mObjectRead.nextRead();
        }
        if (!prepared || !enqueueObjectReadPart(false)) mObjectRead.fail();
    }
}

bool IoHomeController::requestPriority(IoHomecontrolChannel *channel,uint8_t priority)
{
    return enqueuePriority(channel, priority, false);
}

bool IoHomeController::enqueuePriority(IoHomecontrolChannel *channel, uint8_t priority, bool automationPoll)
{
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||priority>7)return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.productContextRevision=channel->productContextRevision();entry.managementRead=true;std::memcpy(entry.managementKey,channel->getEncryptionKey(),16);
    entry.command=IoHomeCommand::PriorityLevelRequest;entry.param=priority;entry.sourceChannelIndex=channelIndexFor(channel);
    entry.automationPriorityPoll = automationPoll;
    entry.maxAttempts=1;entry.background=true;entry.active=true;return queuePush(entry);
}

IoHomeController::RainState &IoHomeController::bindRainState(IoHomecontrolChannel *channel) {
    auto &state=mRainStates[channelIndexFor(channel)];
    if(!sampleIdentityMatches(channelIndexFor(channel),state.node,state.key,state.revision)||std::memcmp(state.systemKey,mSystemKey,16)) {
        state={};state.node=channel->getNodeId();state.revision=channel->productContextRevision();
        std::memcpy(state.key,channel->getEncryptionKey(),16);std::memcpy(state.systemKey,mSystemKey,16);
    }
    return state;
}
const IoHomeController::RainState &IoHomeController::rainState(uint8_t channel) const {
    static const RainState empty{};
    if(channel>=16)return empty;
    const auto &state=mRainStates[channel];
    return state.revision&&sampleIdentityMatches(channel,state.node,state.key,state.revision)&&!std::memcmp(state.systemKey,mSystemKey,16)?state:empty;
}
bool IoHomeController::requestRainOverride(IoHomecontrolChannel *channel)
{
    const uint8_t index = channelIndexFor(channel);
    if (!channel || index >= 16 || !mModule || !mModule->managementRequestsAllowed() || !idleForManagedOperation() ||
        !channel->rainOverrideQualified() || channel->isMoving() || mNextRainOverrideToken == UINT32_MAX ||
        !limitationValid(index) || mLimitations[index].snapshot.minimum.valueRaw != IOHC_POSITION_MAX ||
        mLimitations[index].snapshot.minimum.originator != 2 || !rainState(index).evidence.active(millis())) return false;
    auto &state = bindRainState(channel);
    if (state.overrideFollowUp || state.overrideStage == RainOverrideStage::Allowance) return false;
    state.overrideToken = ++mNextRainOverrideToken;
    state.overrideGateway = mOwnNodeId;
    state.overrideMoveCancelled = false;
    if (enqueueRainOverride(channel, false)) return true;
    state.overrideStage = RainOverrideStage::Failed;
    return false;
}

bool IoHomeController::enqueueRainOverride(IoHomecontrolChannel *channel, bool move)
{
    const uint8_t index = channelIndexFor(channel);
    auto &state = mRainStates[index];
    IoHomeQueueEntry entry{};
    entry.command = IoHomeCommand::Execute;
    entry.param = entry.param2 = entry.param3 = 0xFF;
    entry.sourceChannelIndex = index;
    entry.destNodeId = state.node;
    entry.productContextRevision = state.revision;
    entry.encKey = channel->getEncryptionKey();
    std::memcpy(entry.managementKey, state.key, sizeof(entry.managementKey));
    entry.rainOverrideToken = state.overrideToken;
    entry.rainOverrideMove = move;
    entry.twoWayTxFreqIdx = frequencyIndexForHz(kNormal2WTxFreqHz);
    entry.maxAttempts = 1;
    entry.active = true;
    if (!queuePush(entry)) return false;
    state.overrideStage = move ? RainOverrideStage::Move : RainOverrideStage::Allowance;
    return true;
}

bool IoHomeController::rainOverrideContext(const IoHomeQueueEntry &entry) const
{
    if (!entry.rainOverrideToken || entry.sourceChannelIndex >= 16 || !mModule ||
        !mModule->managementRequestsAllowed()) return false;
    auto *channel = mModule->getChannel(entry.sourceChannelIndex);
    const auto &state = rainState(entry.sourceChannelIndex);
    return channel && channel->rainOverrideQualified() && state.overrideToken == entry.rainOverrideToken &&
        state.node == entry.destNodeId && state.revision == entry.productContextRevision &&
        state.overrideGateway == mOwnNodeId && state.overrideStage == (entry.rainOverrideMove ? RainOverrideStage::Move : RainOverrideStage::Allowance);
}

void IoHomeController::finishRainOverride(const IoHomeQueueEntry &entry, IoHomeCommandExchangeResult result)
{
    if (!entry.rainOverrideToken || entry.sourceChannelIndex >= 16) return;
    auto &state = mRainStates[entry.sourceChannelIndex];
    if (state.overrideToken != entry.rainOverrideToken) return;
    if (!rainOverrideContext(entry)) { state.overrideStage = RainOverrideStage::Failed; return; }
    const bool accepted = result == IoHomeCommandExchangeResult::Completed && mSawChallenge && mAuthResponseSent &&
        mRxFrame.commandId == IoHomeCommand::PrivateResponse && mRxFrame.dataLen >= 6 &&
        (mRxFrame.ctrlByte0 & IOHC_CTRL0_END) && !(mRxFrame.ctrlByte0 & (IOHC_CTRL0_MODE_1W | IOHC_CTRL0_START)) &&
        ioHomeDecodeErrorResponse(mRxFrame.data[0]).code == 0;
    if (!entry.rainOverrideMove && (accepted || result == IoHomeCommandExchangeResult::AuthenticatedUnconfirmed))
    {
        state.overrideStartedMs = millis();
        state.overrideFollowUp = true;
    }
    if (accepted)
        state.overrideStage = entry.rainOverrideMove ? RainOverrideStage::Complete :
            state.overrideMoveCancelled ? RainOverrideStage::Failed : RainOverrideStage::MoveReady;
    else
        state.overrideStage = result == IoHomeCommandExchangeResult::AuthenticatedUnconfirmed ?
            RainOverrideStage::Unconfirmed : RainOverrideStage::Failed;
    if (entry.rainOverrideMove)
        if (auto *channel = channelForQueueEntry(entry)) channel->scheduleStatusPoll(1, true);
}

void IoHomeController::serviceRainOverrides()
{
    if (!mModule) return;
    for (uint8_t index = 0; index < 16; ++index)
    {
        auto &state = mRainStates[index];
        if (!state.overrideFollowUp) continue;
        const uint32_t age = millis() - state.overrideStartedMs;
        if (state.overrideGateway != mOwnNodeId) {
            state.overrideStage = RainOverrideStage::Failed;
            state.overrideFollowUp = false;
            continue;
        }
        if (state.overrideStage != RainOverrideStage::MoveReady && age < 900000U) continue;
        auto *channel = mModule->getChannel(index);
        if (!channel || rainState(index).overrideToken != state.overrideToken) continue;
        if (state.overrideStage == RainOverrideStage::MoveReady)
        {
            if (age >= 10000U || state.overrideMoveCancelled || !channel->rainOverrideQualified()) state.overrideStage = RainOverrideStage::Failed;
            else if (idleForManagedOperation() && mModule->managementRequestsAllowed()) enqueueRainOverride(channel, true);
        }
        if (age >= 900000U)
        {
            state.overrideFollowUp = false;
            if (channel->rainOverrideQualified()) channel->scheduleStatusPoll(1, true);
        }
    }
}

IoHomeLimitationDecision IoHomeController::limitationDecision(uint8_t channel) const {
    const auto &state=rainState(channel);const auto now=millis();
    return ioHomeMergeLimitation(limitationValid(channel),limitationState(channel).snapshot.limitationActive,
        state.errorValid&&uint32_t(now-state.errorMs)<IOHC_LIMITATION_FRESH_MS,state.evidence,now);
}
bool IoHomeController::statusProbeContextMatches(const IoHomeQueueEntry &entry) const {
    return entry.statusMpFpProbe&&entry.observationGeneration==mStatusProbeGeneration&&mStatusProbeOwner==mOwnNodeId&&
        !std::memcmp(mStatusProbeSystemKey,mSystemKey,16)&&managementIdentityMatches(entry);
}
bool IoHomeController::requestStatusFpHighRead(IoHomecontrolChannel *channel,uint8_t bitmap) {
    uint8_t data[10]{},length=0;
    return ioHomeBuildStatusFpHighRead(bitmap,data,length)&&requestStatusMpFpProbe(channel,bitmap);
}
bool IoHomeController::requestStatusMpFpProbe(IoHomecontrolChannel *channel,uint8_t highBitmap,StatusProbeInterpretation interpretation) {
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!channel||
       !channel->isPaired()||channel->is1W()||!channel->productContextRevision()||channelIndexFor(channel)>=16)return false;
    if(interpretation==StatusProbeInterpretation::AdelisPreset&&!qualifiedHeatingName(channel,IoHomeAdelis::HeatingModel::Adelis))return false;
    if (interpretation == StatusProbeInterpretation::CalypsoSplit200L &&
        (highBitmap || !IoHomeDhwCodec::identity(channel->getProtocolIdentity(), channel->getNodeId())))
        return false;
    if (interpretation == StatusProbeInterpretation::ExplorerV4) {
        if (!IoHomeDhwCodec::identity(channel->getProtocolIdentity(), channel->getNodeId()))
            return false;
        highBitmap = IoHomeDhwCodec::ExplorerBitmap;
    }
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.productContextRevision=channel->productContextRevision();entry.managementRead=true;
    std::memcpy(entry.managementKey,entry.encKey,16);entry.statusMpFpProbe=true;entry.statusFpHigh=highBitmap;
    entry.command=IoHomeCommand::Private;entry.twoWayTxFreqIdx=frequencyIndexForHz(kNormal2WTxFreqHz);entry.sourceChannelIndex=channelIndexFor(channel);
    entry.maxAttempts=1;entry.background=true;entry.active=true;
    if(!queuePush(entry))return false;
    mStatusProbeInterpretation=interpretation;
    mStatusProbeOwner=mOwnNodeId;mStatusProbeGeneration=mNextObservationGeneration;
    std::memcpy(mStatusProbeSystemKey,mSystemKey,16);return true;
}
void IoHomeController::observeRainStatus(IoHomecontrolChannel *channel) {
    if(!mTrustRxPosition||!channel||!channel->productContextRevision()||channel->is1W()||channelIndexFor(channel)>=16)return;
    if(mRxFrame.commandId==IoHomeCommand::PrivateResponse&&mCurrentCmd.privateProbe)return;
    if(mCurrentCmd.active&&mCurrentCmd.destNodeId==channel->getNodeId()&&
       mRxFrame.commandId==IoHomeCommand::PrivateResponse&&
       (!sampleIdentityMatches(mRainExchangeChannel,mRainExchangeNode,mRainExchangeKey,mRainExchangeRevision)||
        std::memcmp(mRainExchangeSystemKey,mSystemKey,16)))return;
    const auto *profile=channel->getEffectiveProfileDescriptor();
    if(!profile)return;
    const bool positionProfile=ioHomeIsPositionSemantic(ioHomeParameterSemantic(profile,0));
    auto &state=bindRainState(channel);const uint32_t now=millis();
    RainLimitationInput in;in.stopped=(mRxFrame.data[0]&1)!=0;
    const uint8_t offset=mRxFrame.commandId==IoHomeCommand::PrivateResponse?2:5;
    uint16_t raw=readU16BE(mRxFrame.data,offset);
    if(raw>IOHC_POSITION_MAX&&raw!=IOHC_NO_FEEDBACK_VALUE&&in.stopped)
        raw=readU16BE(mRxFrame.data,offset+2);
    in.observedTargetValid=positionProfile&&raw<=IOHC_POSITION_MAX;in.observedTarget=float(raw)*100/IOHC_POSITION_MAX;
    in.predictedTargetValid=positionProfile&&state.predictionValid&&uint32_t(now-state.predictionMs)<=IOHC_RAIN_EVIDENCE_HOLD_MS;
    in.predictedTarget=state.prediction;
    state.evidence.observe(ioHomeDecodeLastCommand(mRxFrame),in,now);
    state.errorValid=false; // an independent status supersedes a previous command error
    if(in.stopped)state.predictionValid=false;
}

const IoHomeController::LimitationState &IoHomeController::limitationState(uint8_t c) const {
    static const LimitationState empty{};return c<16?mLimitations[c]:empty;
}
bool IoHomeController::limitationValid(uint8_t c) const {
    if(c>=16)return false;
    const auto &s=mLimitations[c];
    return sampleIdentityMatches(c,s.snapshot.node,s.key,s.snapshot.revision)&&
        s.snapshot.fresh(millis(),s.snapshot.node,s.snapshot.revision);
}
bool IoHomeController::enqueueLimitation(IoHomecontrolChannel *channel,IoHomeLimitationType type) {
    const uint8_t c=channelIndexFor(channel);if(c>=16)return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.productContextRevision=channel->productContextRevision();entry.managementRead=true;
    std::memcpy(entry.managementKey,entry.encKey,16);entry.limitationToken=mLimitations[c].snapshot.refreshToken;
    entry.command=IoHomeCommand::LimitationStatusRequest;entry.param=uint8_t(type);
    entry.sourceChannelIndex=c;entry.maxAttempts=1;entry.background=true;entry.active=true;
    return queuePush(entry);
}
bool IoHomeController::requestLimitationEntry(IoHomecontrolChannel *channel, uint8_t selector)
{
    if (!ioHomeLimitationEntrySelector(selector) || !channel || !mModule ||
        !mModule->managementRequestsAllowed() || !idleForManagedOperation() ||
        !channel->isPaired() || channel->is1W() || !channel->productContextRevision() ||
        !channel->getProtocolIdentity().valid ||
        channel->getProtocolIdentity().nodeClass != IoHomeNodeClass::Actuator ||
        !channel->allowsActuatorControls())
        return false;

    const uint8_t index = channelIndexFor(channel);
    if (index >= 16) return false;
    IoHomeQueueEntry entry{};
    entry.destNodeId = channel->getNodeId();
    entry.encKey = channel->getEncryptionKey();
    entry.productContextRevision = channel->productContextRevision();
    std::memcpy(entry.managementKey, entry.encKey, sizeof(entry.managementKey));
    entry.managementRead = true;
    entry.limitationEntryRead = true;
    entry.command = IoHomeCommand::LimitationStatusRequest;
    entry.param = selector;
    entry.sourceChannelIndex = index;
    entry.maxAttempts = 1;
    entry.background = true;
    entry.active = true;
    return queuePush(entry);
}

bool IoHomeController::requestLimitationStatus(IoHomecontrolChannel *channel,IoHomeLimitationType type,uint8_t parameterId) {
    if(parameterId!=0||(type!=IoHomeLimitationType::Minimum&&type!=IoHomeLimitationType::Maximum)||
       !mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!channel||
       !channel->productContextRevision()||!channel->isPaired()||channel->is1W()||
       !channel->getProtocolIdentity().valid||channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Actuator||
       !channel->allowsActuatorControls()||mLimitationToken==0xFFFFFFFF)return false;
    const uint8_t c=channelIndexFor(channel);if(c>=16)return false;
    auto &s=mLimitations[c];s={};s.snapshot.begin(channel->getNodeId(),channel->productContextRevision(),++mLimitationToken);
    std::memcpy(s.key,channel->getEncryptionKey(),16);s.active=true;s.startedMs=millis();mLimitationOwner=c;
    if(enqueueLimitation(channel,type))return true;
    s.active=false;mLimitationOwner=0xFF;return false;
}
bool IoHomeController::refreshLimitationStatus(IoHomecontrolChannel *channel, bool recurring) {
    if (recurring && rainState(channelIndexFor(channel)).limitationPollingUnsupported) return false;
    if(!requestLimitationStatus(channel,IoHomeLimitationType::Minimum))return false;
    mLimitations[channelIndexFor(channel)].pair=true;return true;
}
void IoHomeController::finishLimitation(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result) {
    if(!entry.limitationToken||entry.sourceChannelIndex>=16)return;
    auto &s=mLimitations[entry.sourceChannelIndex];
    if(entry.limitationToken!=s.snapshot.refreshToken||!s.active)return;
    s.result=result;s.resultValid=true;
    if(result==IoHomeCommandExchangeResult::Completed&&s.pair&&entry.param==0x80&&s.snapshot.minimumValid) {
        s.nextMaximum=true;return;
    }
    if(result!=IoHomeCommandExchangeResult::Completed)s.snapshot.coherent=false;
    if (result == IoHomeCommandExchangeResult::ExplicitlyRejected && entry.hadPeerResponse &&
        mRxFrame.commandId == IoHomeCommand::ErrorResponse && mRxFrame.dataLen == 1 &&
        mRxFrame.data[0] == 0x08 && managementIdentityMatches(entry))
    {
        if (auto *channel = channelForQueueEntry(entry))
            bindRainState(channel).limitationPollingUnsupported = true;
    }
    if (s.pair && s.snapshot.fresh(millis(), entry.destNodeId, entry.productContextRevision) &&
        managementIdentityMatches(entry))
    {
        if (auto *channel = channelForQueueEntry(entry))
        {
            auto &state = bindRainState(channel);
            const uint16_t minimum = s.snapshot.minimum.valueRaw;
            const uint16_t maximum = s.snapshot.maximum.valueRaw;
            const bool changed = state.lastRangeValid &&
                (state.lastMinimum != minimum || state.lastMaximum != maximum);
            state.limitationPollingUnsupported = false;
            state.lastRangeValid = true;
            state.lastMinimum = minimum;
            state.lastMaximum = maximum;
            // A changed physical range warrants a read, not a motion or rain assertion.
            if (changed) channel->scheduleStatusPoll(1, true);
        }
    }
    s.active=false;s.nextMaximum=false;mLimitationOwner=0xFF;
}
void IoHomeController::serviceLimitationRefresh() {
    if(mLimitationOwner>=16)return;
    auto &s=mLimitations[mLimitationOwner];
    const bool invalid=!sampleIdentityMatches(mLimitationOwner,s.snapshot.node,s.key,s.snapshot.revision)||
        !mModule||!mModule->managementRequestsAllowed()||mPassiveMode||mGatewayMode||mReceiveConfiguration.active()||
        isKeyExtractionActive()||isNetworkScanActive()||uint32_t(millis()-s.startedMs)>IOHC_LIMITATION_PAIR_MS;
    if(invalid) {
        s.active=false;s.nextMaximum=false;s.snapshot.coherent=false;s.resultValid=true;
        s.result=IoHomeCommandExchangeResult::FailedBeforeAuthentication;mLimitationOwner=0xFF;return;
    }
    if(s.nextMaximum&&mState==ControllerState::Idle&&queueEmpty()&&!mCurrentCmd.active) {
        s.nextMaximum=false;
        if(!enqueueLimitation(mModule->getChannel(mLimitationOwner),IoHomeLimitationType::Maximum)) {
            s.active=false;s.snapshot.coherent=false;s.resultValid=true;
            s.result=IoHomeCommandExchangeResult::FailedBeforeAuthentication;mLimitationOwner=0xFF;
        }
    }
}

bool IoHomeController::requestSensorStatus(IoHomecontrolChannel *channel)
{
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||!channel->getProtocolIdentity().valid||channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Sensor)return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.productContextRevision=channel->productContextRevision();entry.managementRead=true;std::memcpy(entry.managementKey,channel->getEncryptionKey(),16);
    entry.command=IoHomeCommand::SensorStatusRequest;entry.sourceChannelIndex=channelIndexFor(channel);
    entry.maxAttempts=1;entry.background=true;entry.active=true;return queuePush(entry);
}

bool IoHomeController::requestSensorInformation(IoHomecontrolChannel *channel)
{
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||!channel->getProtocolIdentity().valid||channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Sensor)return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.productContextRevision=channel->productContextRevision();entry.managementRead=true;std::memcpy(entry.managementKey,channel->getEncryptionKey(),16);
    entry.command=IoHomeCommand::SensorSubscribeRequest;entry.param=0xFF;entry.sourceChannelIndex=channelIndexFor(channel);
    entry.maxAttempts=1;entry.background=true;entry.active=true;return queuePush(entry);
}

bool IoHomeController::requestDefaultSensorSubscription(IoHomecontrolChannel *channel,uint32_t backbone)
{
    // Explicit expert operation only: no guessed backbone, auto-subscription,
    // arbitrary pre-tail settings, retries or inferred physical units.
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!backbone||backbone>0xFFFFFF||!channel||!channel->isPaired()||channel->is1W()||
       !channel->productContextRevision()||!channel->getProtocolIdentity().valid||
       channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Sensor)return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.managementRead=true;std::memcpy(entry.managementKey,entry.encKey,16);
    entry.productContextRevision=channel->productContextRevision();entry.sensorSubscriptionBackbone=backbone;
    entry.command=IoHomeCommand::SensorSubscribeRequest;entry.sourceChannelIndex=channelIndexFor(channel);
    entry.maxAttempts=1;entry.active=true;return queuePush(entry);
}

bool IoHomeController::startSensorMonitor(IoHomecontrolChannel *channel,uint32_t intervalSeconds,uint32_t durationSeconds)
{
    // Host-selected limits, not inferred sensor timing or subscription semantics.
    const uint8_t c=channelIndexFor(channel);
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!channel||c>=16||
       intervalSeconds<1||intervalSeconds>600||durationSeconds<intervalSeconds||durationSeconds>3600||
       !channel->isPaired()||channel->is1W()||!channel->productContextRevision()||!channel->getProtocolIdentity().valid||
       channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Sensor)return false;
    auto &monitor=mSensorMonitors[c];monitor={};monitor.active=true;monitor.node=channel->getNodeId();
    monitor.contextRevision=channel->productContextRevision();monitor.startedMs=millis();
    monitor.intervalMs=intervalSeconds*1000;monitor.durationMs=durationSeconds*1000;
    monitor.lastQueuedMs=monitor.startedMs-monitor.intervalMs;std::memcpy(monitor.key,channel->getEncryptionKey(),16);return true;
}
bool IoHomeController::stopSensorMonitor(uint8_t channel)
{
    if(channel>=16)return false;
    mSensorMonitors[channel].active=false;return true; // an already queued read is not retracted
}
const IoHomeController::SensorMonitor *IoHomeController::sensorMonitor(uint8_t channel) const
{
    static const SensorMonitor empty{};return channel<16?&mSensorMonitors[channel]:&empty;
}
void IoHomeController::serviceSensorMonitors()
{
    const uint32_t now=millis();
    for(uint8_t c=0;c<16;c++) {
        auto &monitor=mSensorMonitors[c];if(!monitor.active)continue;
        if(uint32_t(now-monitor.startedMs)>=monitor.durationMs||
           !sampleIdentityMatches(c,monitor.node,monitor.key,monitor.contextRevision))monitor.active=false;
    }
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation())return;
    for(uint8_t offset=0;offset<16;offset++) {
        const uint8_t c=(mNextSensorMonitor+offset)%16;auto &monitor=mSensorMonitors[c];
        if(!monitor.active||uint32_t(now-monitor.lastQueuedMs)<monitor.intervalMs)continue;
        if(requestSensorStatus(mModule->getChannel(c))) {
            monitor.lastQueuedMs=now;monitor.requests++;mNextSensorMonitor=(c+1)%16;
        }
        return; // no burst catch-up and only one pending monitor read
    }
}

bool IoHomeController::sampleIdentityMatches(uint8_t channel,uint32_t node,const uint8_t *key,uint32_t contextRevision) const
{
    if(!mModule||channel>=16)return false;
    const auto *ch=mModule->getChannel(channel);
    return ch&&ch->isPaired()&&!ch->is1W()&&ch->getNodeId()==node&&!std::memcmp(ch->getEncryptionKey(),key,16)&&
        (!contextRevision||ch->productContextRevision()==contextRevision);
}

bool IoHomeController::managementIdentityMatches(const IoHomeQueueEntry &entry) const
{
    if(entry.sensorSubscriptionToken&&!solarEntryMatches(entry))return false;
    if(entry.registerReadToken&&!atlanticRegisterContextMatches(entry))return false;
    if(entry.productContextRevision) {
        const auto *channel=mModule?mModule->getChannel(entry.sourceChannelIndex):nullptr;
        if(!channel||channel->productContextRevision()!=entry.productContextRevision)return false;
    }
    return !entry.managementRead||sampleIdentityMatches(entry.sourceChannelIndex,entry.destNodeId,entry.managementKey);
}

const IoHomeController::PrioritySample *IoHomeController::prioritySample(uint8_t channel,uint8_t priority) const
{
    static const PrioritySample empty{};
    if(channel>=16||priority>=8)return &empty;
    const auto &s=mPrioritySamples[channel][priority];
    return s.valid&&sampleIdentityMatches(channel,s.node,s.key,s.contextRevision)?&s:&empty;
}
const IoHomeController::SensorSample *IoHomeController::sensorSample(uint8_t channel) const
{
    static const SensorSample empty{};
    if(channel>=16)return &empty;
    const auto &s=mSensorSamples[channel];
    return s.valid&&sampleIdentityMatches(channel,s.node,s.key,s.contextRevision)?&s:&empty;
}
const IoHomeController::SensorInformationSample *IoHomeController::sensorInformationSample(uint8_t channel) const
{
    static const SensorInformationSample empty{};
    if(channel>=16)return &empty;
    const auto &s=mSensorInformationSamples[channel];
    return s.valid&&sampleIdentityMatches(channel,s.node,s.key,s.contextRevision)?&s:&empty;
}

void IoHomeController::serviceAutomationPriorityPoll()
{
    if (!mModule || !idleForManagedOperation() || backgroundPollPauseRemaining()) return;
    using Phase = AutomationPriorityPoll::Phase;
    const uint32_t now = millis();
    for (uint8_t index = 0; index < 16; ++index)
    {
        auto *channel = mModule->getChannel(index);
        auto &poll = mAutomationPriorityPolls[index];
        const auto *profile = channel ? channel->getEffectiveProfileDescriptor() : nullptr;
        if (!channel || !channel->automationPriorityPollingEnabled() || !channel->isPaired() ||
            channel->is1W() || !channel->allowsActuatorControls() || !profile ||
            !ioHomeIsPositionSemantic(ioHomeParameterSemantic(profile, 0)))
        {
            poll = {};
            continue;
        }
        if (!sampleIdentityMatches(index, poll.node, poll.key, poll.revision))
        {
            poll = {};
            poll.node = channel->getNodeId();
            poll.revision = channel->productContextRevision();
            std::memcpy(poll.key, channel->getEncryptionKey(), sizeof(poll.key));
        }
        const uint32_t age = now - poll.sinceMs;
        const bool due = poll.phase == Phase::Initial ||
            (poll.phase == Phase::Retry && age >= 60000U) ||
            (poll.phase == Phase::Locked && age >= 3600000U);
        if (due && !channel->isMoving() && enqueuePriority(channel, 7, true))
        {
            poll.phase = Phase::Waiting;
            return;
        }
    }
}

void IoHomeController::finishAutomationPriorityPoll(const IoHomeQueueEntry &entry, IoHomeCommandExchangeResult result)
{
    if (!entry.automationPriorityPoll || entry.sourceChannelIndex >= 16) return;
    using Phase = AutomationPriorityPoll::Phase;
    auto &poll = mAutomationPriorityPolls[entry.sourceChannelIndex];
    if (poll.phase != Phase::Waiting || !managementIdentityMatches(entry)) return;
    poll.sinceMs = millis();
    if (result == IoHomeCommandExchangeResult::Completed)
    {
        const auto *sample = prioritySample(entry.sourceChannelIndex, 7);
        poll.phase = sample->valid && sample->state.lock == IoHomePriorityLock::Locked ? Phase::Locked : Phase::Done;
        poll.misses = 0;
    }
    else if (result == IoHomeCommandExchangeResult::ExplicitlyRejected && entry.hadPeerResponse &&
             mRxFrame.commandId == IoHomeCommand::ErrorResponse && mRxFrame.dataLen == 1 && mRxFrame.data[0] == 0x08)
        poll.phase = Phase::Done;
    else
    {
        if (result == IoHomeCommandExchangeResult::Unknown ||
            result == IoHomeCommandExchangeResult::AuthenticatedUnconfirmed ||
            result == IoHomeCommandExchangeResult::SessionExhausted ||
            result == IoHomeCommandExchangeResult::ExplicitlyRejected)
            ++poll.misses;
        poll.phase = poll.misses >= 3 ? Phase::Done : Phase::Retry;
    }
}

void IoHomeController::servicePriorityRefresh()
{
    if(!mModule)return;
    for(uint8_t c=0;c<16;c++)for(uint8_t level=0;level<8;level++) {
        auto &sample=mPrioritySamples[c][level];
        if(!sample.valid||!sample.refreshArmed||uint32_t(millis()-sample.receivedMs)<uint32_t(sample.state.seconds+20)*1000)continue;
        auto *ch=mModule->getChannel(c);
        if(!ch||!ch->isPaired()||ch->is1W()||ch->getNodeId()!=sample.node||std::memcmp(ch->getEncryptionKey(),sample.key,16)||ch->productContextRevision()!=sample.contextRevision){sample={};continue;}
        if (ch->isMoving()) continue;
        if(requestPriority(ch,level))sample.refreshArmed=false; // one refresh; a new valid reply re-arms it
        return;
    }
}

bool IoHomeController::requestProductRgb(IoHomecontrolChannel *channel,uint8_t red,uint8_t green,uint8_t blue)
{
    if(!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||mPassiveMode||mGatewayMode||mOneWayKeyReceiveActive||isKeyExtractionActive()||isNetworkScanActive())return false;
    const auto family=ioHomeBindProductFamily(channel->getProtocolIdentity(),channel->getProductIdentityEvidence());
    if(!ioHomeProductAccess(family,10).rfWrite||!ioHomeProductAccess(family,11).rfWrite)return false;
    IoHomeQueueEntry entry{};entry.productContextRevision=channel->productContextRevision();uint8_t length=0;
    if(!ioHomeBuildBoundRgbRepresentation(channel->getProtocolIdentity(),channel->getProductIdentityEvidence(),red,green,blue,
        entry.productActivation+2,sizeof(entry.productActivation)-2,length))return false;
    entry.productActivation[0]=IOHC_ORIGINATOR_USER;entry.productActivation[1]=channel->getConfigured2WAcei();entry.productActivationLength=length+2;entry.productActivationFamily=static_cast<uint8_t>(family);
    entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();entry.managementRead=true;std::memcpy(entry.managementKey,entry.encKey,16);
    entry.command=IoHomeCommand::Execute;entry.sourceChannelIndex=channelIndexFor(channel);entry.maxAttempts=1;entry.active=true;return queuePush(entry);
}
bool IoHomeController::requestProductWhite(IoHomecontrolChannel *channel,uint16_t kelvin)
{
    if(!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||mPassiveMode||mGatewayMode||mOneWayKeyReceiveActive||isKeyExtractionActive()||isNetworkScanActive())return false;
    const auto family=ioHomeBindProductFamily(channel->getProtocolIdentity(),channel->getProductIdentityEvidence());
    if(!ioHomeProductAccess(family,14).rfWrite)return false;
    IoHomeQueueEntry entry{};entry.productContextRevision=channel->productContextRevision();uint8_t length=0;
    if(!ioHomeBuildBoundWhiteRepresentation(channel->getProtocolIdentity(),channel->getProductIdentityEvidence(),kelvin,IOHC_PARAMETER_IGNORE,
        entry.productActivation+2,sizeof(entry.productActivation)-2,length))return false;
    entry.productActivation[0]=IOHC_ORIGINATOR_USER;entry.productActivation[1]=channel->getConfigured2WAcei();entry.productActivationLength=length+2;entry.productActivationFamily=static_cast<uint8_t>(family);
    entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();entry.managementRead=true;std::memcpy(entry.managementKey,entry.encKey,16);
    entry.command=IoHomeCommand::Execute;entry.sourceChannelIndex=channelIndexFor(channel);entry.maxAttempts=1;entry.active=true;return queuePush(entry);
}

bool IoHomeController::requestMpFpRead(IoHomecontrolChannel *channel,uint8_t index)
{
    if(index>16)return false;
    return requestMpFpMaskRead(channel,index?uint16_t(1)<<(index-1):0);
}

bool IoHomeController::requestProfileParameterRead(IoHomecontrolChannel *channel)
{
    // Standard profile reads need a paired, permitted actuator context and an
    // exact documented mapping, not a commercial product-family binding.
    if (!channel || !channel->productContextRevision() || !channel->isPaired() || channel->is1W() ||
        !channel->allowsActuatorControls() || !channel->getEffectiveProfileDescriptor() ||
        mPassiveMode || mGatewayMode || mOneWayKeyReceiveActive || isKeyExtractionActive() || isNetworkScanActive()) return false;
    IoHomeQueueEntry entry{};
    entry.productContextRevision=channel->productContextRevision();entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.managementRead=true;std::memcpy(entry.managementKey,entry.encKey,16);
    entry.command=IoHomeCommand::Private;entry.mpFpRead=true;
    entry.mpFpReadSelected=ioHomeProfileObjectReadMask(channel->getEffectiveProfileDescriptor());entry.mpFpReadMode=3;
    entry.sourceChannelIndex=channelIndexFor(channel);entry.maxAttempts=1;entry.background=true;entry.active=true;
    return queuePush(entry);
}

bool IoHomeController::requestMpFpMaskRead(IoHomecontrolChannel *channel,uint16_t selected)
{
    if(!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||!channel->getProtocolIdentity().valid||
       channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Actuator||mPassiveMode||mGatewayMode||
       mOneWayKeyReceiveActive||isKeyExtractionActive()||isNetworkScanActive())return false;
    IoHomeQueueEntry entry{};entry.productContextRevision=channel->productContextRevision();entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.managementRead=true;std::memcpy(entry.managementKey,entry.encKey,16);
    entry.command=IoHomeCommand::Private;entry.mpFpRead=true;entry.mpFpReadSelected=selected;entry.mpFpReadMode=3;
    entry.sourceChannelIndex=channelIndexFor(channel);entry.maxAttempts=1;entry.background=true;entry.active=true;
    return queuePush(entry);
}

bool IoHomeController::requestMpFpContext(IoHomecontrolChannel *channel,uint8_t mode)
{
    if(mode!=6&&mode!=7&&mode!=9)return false;
    // Same identity/ownership guards as standard GET, without enqueuing an
    // intermediate request. Context values are not physical temperature bounds.
    if(!channel||!channel->productContextRevision()||!channel->isPaired()||channel->is1W()||!channel->getProtocolIdentity().valid||
       channel->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Actuator||mPassiveMode||mGatewayMode||
       mOneWayKeyReceiveActive||isKeyExtractionActive()||isNetworkScanActive())return false;
    IoHomeQueueEntry entry{};entry.productContextRevision=channel->productContextRevision();entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.managementRead=true;std::memcpy(entry.managementKey,entry.encKey,16);
    entry.command=IoHomeCommand::Private;entry.mpFpRead=true;entry.mpFpReadMode=mode;
    entry.sourceChannelIndex=channelIndexFor(channel);entry.maxAttempts=1;entry.background=true;entry.active=true;
    return queuePush(entry);
}

bool IoHomeController::sendDiagnosticFpRead(IoHomecontrolChannel *iChannel,
                                            uint8_t iFpIndex)
{
    if (!iChannel || !iChannel->isPaired() || iChannel->is1W() ||
        iFpIndex < 1 || iFpIndex > 3)
        return false; // native Private selector only captured for FP1..FP3
    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iChannel->getNodeId();
    lEntry.encKey = iChannel->getEncryptionKey();
    lEntry.command = IoHomeCommand::Private;
    lEntry.param = 0x03;
    lEntry.param2 = ioHomeFpSelection(iFpIndex).fpi1;
    lEntry.param3 = 0x01;
    lEntry.diagnosticFpRead = true;
    lEntry.diagnosticFpReadIndex = iFpIndex;
    lEntry.sourceChannelIndex = channelIndexFor(iChannel);
    lEntry.maxAttempts = 1;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendPrivateProbe(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                        PrivateProbeShape iShape, uint8_t iFunctionId,
                                        uint8_t iSelectorOrBlock)
{
    IoHomecontrolChannel *lCh = channelForNode(iDestNodeId);
    if (lCh && lCh->is1W())
        return false;

    uint8_t lProbe[4] = {};
    uint8_t lProbeLen = 0;
    if (!buildTwoWayPrivateProbePayload(lProbe, lProbeLen, iShape,
                                        iFunctionId, iSelectorOrBlock))
        return false;

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId & 0x00FFFFFF;
    lEntry.encKey = iEncKey;
    lEntry.command = IoHomeCommand::Private;
    lEntry.param = 0xFF;
    lEntry.param2 = 0xFF;
    lEntry.param3 = 0xFF;
    lEntry.privateProbe = true;
    lEntry.privateProbeShape = iShape;
    lEntry.privateProbeFunction = iFunctionId;
    lEntry.privateProbeValue = iSelectorOrBlock;
    lEntry.sourceChannelIndex = channelIndexFor(lCh);
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::sendTiltCommand(uint32_t iDestNodeId, const uint8_t *iEncKey, uint8_t iTiltPercent)
{
    return sendProfileParameterCommand(iDestNodeId, iEncKey,
                                       ParameterSemantic::SlatOrientation,
                                       iTiltPercent);
}

bool IoHomeController::sendProfileParameterCommand(uint32_t iDestNodeId,
                                                    const uint8_t *iEncKey,
                                                    ParameterSemantic iSemantic,
                                                    uint8_t iPercent)
{
    IoHomecontrolChannel *lCh = channelForNode(iDestNodeId);
    if (lCh && lCh->is1W())
        return false;
    if (lCh && !lCh->allowsActuatorControls())
        return false;
    const IoHomeProfileDescriptor *lDescriptor = lCh
        ? lCh->getEffectiveProfileDescriptor() : nullptr;
    if (lCh && lCh->getProtocolIdentity().valid && !lDescriptor)
        return false;
    const uint8_t lIndex = lDescriptor
        ? ioHomeParameterIndex(lDescriptor, iSemantic)
        : (iSemantic == ParameterSemantic::SlatOrientation ? 3 : 0xFF);
    if (lIndex < 1 || lIndex > 3)
        return false;
    if (lDescriptor)
    {
        const IoHomeParameterDescriptor lParameter =
            ioHomeParameterDescriptor(lDescriptor, lIndex);
        if (!lParameter.writable || lParameter.encoding != ParameterEncoding::Relative)
            return false;
    }
    if (iPercent > 100)
        iPercent = 100;
    const bool lReversed = ioHomeIsOrientationSemantic(iSemantic);
    const uint16_t lRaw = ioHomePercentToRaw(
        iPercent, lReversed ? ParameterPolarity::Reversed
                            : ParameterPolarity::Normal);

    IoHomeQueueEntry lEntry;
    memset(&lEntry, 0, sizeof(lEntry));
    lEntry.destNodeId = iDestNodeId;
    lEntry.encKey = iEncKey;
    lEntry.command = IoHomeCommand::Execute;
    lEntry.param = 0xFF;
    lEntry.param2 = 0xFF;
    lEntry.param3 = 0xFF;
    lEntry.oneWayBroadcastType = oneWayBroadcastTypeForNode(iDestNodeId);
    lEntry.oneWayBroadcastTypeExplicit = false;
    lEntry.oneWayDestinationMode = OneWayDestinationMode::ProfileTyped;
    lEntry.oneWayExactDestination = 0;
    lEntry.sourceChannelIndex=channelIndexFor(lCh);
    lEntry.productContextRevision=lCh?lCh->productContextRevision():0;
    lEntry.twoWayFp = true;
    lEntry.twoWayFpIndex = lIndex;
    lEntry.twoWayFpRaw = lRaw;
    lEntry.retries = 0;
    lEntry.maxAttempts = 0;
    lEntry.retryReason = TwoWayRetryReason::Initial;
    lEntry.active = true;
    return queuePush(lEntry);
}

bool IoHomeController::setSessionSystemId(uint8_t systemId)
{
    if(!idleForManagedOperation())return false;
    mSessionSystemId=systemId;mSessionSystemIdKnown=true;std::memcpy(mSessionSystemKey,mSystemKey,16);return true;
}
int16_t IoHomeController::matchingBeaconNodeCount()const
{
    if(!mSessionSystemIdKnown || std::memcmp(mSessionSystemKey,mSystemKey,16))return -1;
    return matchingBeaconNodeCountForSystemId(mSessionSystemId);
}
int16_t IoHomeController::matchingBeaconNodeCountForSystemId(uint8_t systemId)const
{
    if(!mModule)return -1;
    // Include channel bindings before they appear in passive stats.
    for(uint8_t i=0;i<16;++i) {
        const auto *channel=mModule->getChannel(i);
        if(!channel || !channel->getNodeId() || channel->is1W())continue;
        bool found=false;
        for(const auto &node:mNodeStats)if(node.active&&node.nodeId==channel->getNodeId()&&
            node.beaconMarkerKnown&&node.beaconRevision==channel->productContextRevision())found=true;
        if(!found)return -1;
    }
    int16_t count=0;
    for(const auto &node:mNodeStats) {
        if(!node.active)continue;
        if(!node.beaconMarkerKnown)return -1;
        if(node.beaconMarked&&node.systemId==systemId)++count;
    }
    return count;
}

bool IoHomeController::receiveConfigurationTemporaryEvent(){return mReceiveConfiguration.event10(millis());}

bool IoHomeController::setBeaconDatabaseEntry(uint32_t node,uint8_t systemId,bool marked)
{
    if(!idleForManagedOperation())return false;
    const auto *boundChannel=channelForNode(node);
    if(!boundChannel || !boundChannel->productContextRevision() ||
       !boundChannel->getProtocolIdentity().fullMetadata)return false;
    auto *record=findOrAddNodeStats(node);
    if(!record)return false;
    if(!record->protocolIdentity.fullMetadata)record->protocolIdentity=boundChannel->getProtocolIdentity();
    record->beaconRevision=boundChannel->productContextRevision();
    record->beaconMarkerKnown=true;record->beaconMarked=marked;record->systemId=systemId;
    return true;
}

bool IoHomeController::startReceiveConfiguration(IoHomecontrolChannel *channel,uint8_t systemId)
{
    if(!channel || !channel->isPaired() || channel->is1W() || !mModule ||
       !mModule->managementRequestsAllowed() || !idleForManagedOperation() || mRcmToken==0xFFFFFFFF)return false;
    const int16_t count=matchingBeaconNodeCountForSystemId(systemId);
    if(count<0)return false;
    mRcmPeer=channel->getNodeId();mRcmRevision=channel->productContextRevision();
    mRcmChannel=channelIndexFor(channel);std::memcpy(mRcmKey,channel->getEncryptionKey(),16);
    std::memcpy(mRcmGlobalKey,mSystemKey,16);
    if(!mReceiveConfiguration.begin(count,mRcmPeer,mRcmKey,mRcmRevision,millis()))return false;
    ++mRcmToken;
    if(!count)return true;
    IoHomeQueueEntry entry{};entry.command=IoHomeCommand::NodeVerifyRequest;
    entry.destNodeId=mRcmPeer;entry.encKey=mRcmKey;entry.managementRead=true;
    std::memcpy(entry.managementKey,mRcmKey,16);entry.productContextRevision=mRcmRevision;
    entry.sourceChannelIndex=mRcmChannel;entry.rcmToken=mRcmToken;entry.maxAttempts=1;entry.active=true;
    if(!queuePush(entry)){mReceiveConfiguration.cancel();return false;}
    return true;
}

bool IoHomeController::startGetKeyOfNode(IoHomecontrolChannel *channel,bool authenticate)
{
    // Internal exact action 0x0A. ETS extraction/adoption remains a separate workflow.
    if(!channel||!channel->isPaired()||channel->is1W()||!channel->productContextRevision()||
       !channel->getProtocolIdentity().fullMetadata||!mModule||!mModule->managementRequestsAllowed()||
       !idleForManagedOperation()||mNextKeyPrimitiveToken==0xFFFFFFFF)return false;
    GetKeyOfNodeResult result;result.peer=channel->getNodeId();result.token=++mNextKeyPrimitiveToken;
    result.revision=channel->productContextRevision();result.authenticate=authenticate;result.stage=GetKeyStage::Waiting;
    std::memcpy(result.oldKey,mSystemKey,16);IoHomeCrypto::generateChallenge(result.challenge);
    IoHomeQueueEntry entry{};entry.command=IoHomeCommand::LaunchKeyTransfer;entry.destNodeId=result.peer;
    entry.encKey=channel->getEncryptionKey();entry.productContextRevision=result.revision;
    entry.sourceChannelIndex=channelIndexFor(channel);entry.keyPrimitiveToken=result.token;entry.maxAttempts=1;entry.active=true;
    mGetKeyOfNode=result;
    if(!queuePush(entry)){mGetKeyOfNode.stage=GetKeyStage::Failed;return false;}
    return true;
}

bool IoHomeController::cancelGetKeyOfNode()
{
    const bool waiting=mGetKeyOfNode.stage==GetKeyStage::Waiting;
    const bool authenticating=mGetKeyOfNode.authentication==GetKeyAuthentication::Pending;
    if(!waiting&&!authenticating)return false;
    if(waiting)mGetKeyOfNode.stage=GetKeyStage::Cancelled;
    if(authenticating)mGetKeyOfNode.authentication=GetKeyAuthentication::Cancelled;
    // Token remains for stale queued-entry rejection; imported key is never rolled back.
    return true;
}

const IoHomeFavorite::State &IoHomeController::favoriteState(uint8_t c)const {
    static const IoHomeFavorite::State empty{};
    if(c>=16||!mFavorites||!mModule)return empty;
    const auto &s=mFavorites[c];const auto *ch=mModule->getChannel(c);
    return ch&&ch->favoriteStoreQualified()&&(!s.allowEmpty||ch->favoriteSuneaQualified())&&
        sampleIdentityMatches(c,s.node,s.key,s.revision)?s:empty;
}
bool IoHomeController::favoriteContext(const IoHomeQueueEntry &e)const {
    if(!IoHomeFavorite::command(e.command))return false;
    const auto &s=favoriteState(e.sourceChannelIndex);
    return s.ticket&&s.ticket==e.observationGeneration&&s.node==e.destNodeId&&managementIdentityMatches(e);
}
bool IoHomeController::enqueueFavorite(uint8_t c,bool store,uint8_t percent) {
    auto *ch=mModule->getChannel(c);auto &s=mFavorites[c];IoHomeQueueEntry e{};
    e.destNodeId=s.node;e.encKey=ch->getEncryptionKey();e.productContextRevision=s.revision;
    e.sourceChannelIndex=c;e.managementRead=true;std::memcpy(e.managementKey,s.key,16);
    e.command=store?IoHomeCommand::SetStoredPosition:IoHomeCommand::Private2;e.param=percent;
    e.twoWayTxFreqIdx=frequencyIndexForHz(kNormal2WTxFreqHz);e.maxAttempts=1;e.active=true;
    if(!queuePush(e))return false;
    s.ticket=mNextObservationGeneration;s.status=store?IoHomeFavorite::Status::StoreQueued:IoHomeFavorite::Status::ReadQueued;return true;
}
bool IoHomeController::requestFavorite(IoHomecontrolChannel *ch,bool store,uint8_t percent,bool clear) {
    const uint8_t c=channelIndexFor(ch);
    if(!ch||c>=16||percent>100||!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||!ch->favoriteStoreQualified())return false;
    if (clear && (!store || !ch->favoriteSuneaQualified())) return false;
    if (favoriteState(c).status == IoHomeFavorite::Status::ReadNeeded) return false;
    if(!mFavorites)mFavorites.reset(new(std::nothrow) IoHomeFavorite::State[16]{});
    if(!mFavorites)return false;
    auto &s=mFavorites[c];s={};s.node=ch->getNodeId();s.revision=ch->productContextRevision();s.writing=store;s.requested=clear?IoHomeFavorite::Empty:uint16_t(percent)*512;std::memcpy(s.key,ch->getEncryptionKey(),16);
    s.allowEmpty = ch->favoriteSuneaQualified();
    s.clearing = clear;
    if(enqueueFavorite(c,store,percent))return true;
    s.status=IoHomeFavorite::Status::Failed;return false;
}
void IoHomeController::finishFavorite(const IoHomeQueueEntry &e,IoHomeCommandExchangeResult result) {
    if(!favoriteContext(e))return;auto &s=mFavorites[e.sourceChannelIndex];s.valid=false;
    uint16_t raw=0;
    if(result!=IoHomeCommandExchangeResult::Completed||!IoHomeFavorite::decode(mRxFrame,raw,s.allowEmpty)) {
        s.status=result==IoHomeCommandExchangeResult::ExplicitlyRejected?IoHomeFavorite::Status::Rejected:IoHomeFavorite::Status::Failed;return;
    }
    const bool authenticated = mSawChallenge && mAuthResponseSent;
    if (e.command == IoHomeCommand::SetStoredPosition) {
        if (s.clearing && (!authenticated || raw != IoHomeFavorite::Empty))
            s.status = authenticated ? IoHomeFavorite::Status::Rejected : IoHomeFavorite::Status::ObservedUnauthenticated;
        else
            s.status = IoHomeFavorite::Status::ReadNeeded;
        return;
    }
    s.observed = raw;
    if (raw == IoHomeFavorite::Empty) {
        s.status = !authenticated ? IoHomeFavorite::Status::ObservedUnauthenticated :
            (!s.writing || s.clearing) ? IoHomeFavorite::Status::VerifiedEmpty : IoHomeFavorite::Status::Rejected;
        return;
    }
    s.valid=authenticated&&!s.clearing&&(!s.writing||uint16_t((raw+256)/512)==uint16_t(s.requested/512));
    s.status=s.valid?IoHomeFavorite::Status::Verified:authenticated?IoHomeFavorite::Status::Rejected:IoHomeFavorite::Status::ObservedUnauthenticated;
}
void IoHomeController::serviceFavorites() {
    if(!mFavorites||!mModule)return;
    for(uint8_t c=0;c<16;++c)if(mFavorites[c].status==IoHomeFavorite::Status::ReadNeeded) {
        if(!favoriteState(c).ticket){mFavorites[c].valid=false;mFavorites[c].status=IoHomeFavorite::Status::Failed;continue;}
        if(idleForManagedOperation()&&!enqueueFavorite(c,false,0))mFavorites[c].status=IoHomeFavorite::Status::Failed;
    }
}

bool IoHomeController::sendAutomaticPosition(IoHomecontrolChannel *channel,uint8_t percent) {
    if(!channel||!channel->isPaired()||channel->is1W()||percent>100||!channel->allowsActuatorControls()||
       !channel->productContextRevision()||channelIndexFor(channel)>=16)return false;
    const auto *profile=channel->getEffectiveProfileDescriptor();
    if(!profile||!ioHomeIsPositionSemantic(ioHomeParameterSemantic(profile,0))||
       !ioHomeGarageCommandAllowed(profile,channel->garageEndpointsOnly(),percent)||
       ((profile->capabilityFlags&IoHomeCapabilityBinaryOnly)&&percent!=0&&percent!=100))return false;
    IoHomeQueueEntry entry{};entry.destNodeId=channel->getNodeId();entry.encKey=channel->getEncryptionKey();
    entry.command=IoHomeCommand::Execute;entry.param=percent;entry.param2=0xFF;entry.param3=0xFF;
    entry.sourceChannelIndex=channelIndexFor(channel);entry.productContextRevision=channel->productContextRevision();
    std::memcpy(entry.managementKey,entry.encKey,16);entry.automaticPosition=true;entry.twoWayTxFreqIdx=frequencyIndexForHz(kNormal2WTxFreqHz);entry.active=true;
    return queuePush(entry);
}
IoHomeAutomationLock IoHomeController::automationLock(uint8_t channel) const {
    if(channel>=16)return IoHomeAutomationLock::Unknown;
    const auto current=mAutomationLocks&&sampleIdentityMatches(channel,mAutomationLocks[channel].node,mAutomationLocks[channel].key,mAutomationLocks[channel].revision)?mAutomationLocks[channel].state:IoHomeAutomationLock::Unknown;
    // Fresh authenticated linked switch evidence can establish lock, never an unknown raw state.
    return ioHomeAutomationAfterMode(current,linkedOneWayMode(channel));
}

bool IoHomeController::sendProfileMovementCommand(uint32_t node,const uint8_t *key,uint8_t position,uint8_t speedIndex,uint16_t raw)
{
    auto *channel=channelForNode(node);
    if (!channel || !channel->isPaired() || channel->is1W() || !channel->allowsActuatorControls() || channel->windowMainOnly() ||
        (position>100 && position!=0xD8)) return false;
    const auto *profile=channel->getEffectiveProfileDescriptor();
    if (!profile || (profile->capabilityFlags&IoHomeCapabilityBinaryOnly) || speedIndex<1 || speedIndex>3 ||
        ioHomeParameterDescriptor(profile,0).encoding!=ParameterEncoding::Relative ||
        (position==0xD8 && !ioHomeIsPositionSemantic(profile->mp))) return false;
    const auto semantic=ioHomeParameterSemantic(profile,speedIndex);
    if (semantic!=ParameterSemantic::LinearSpeed && semantic!=ParameterSemantic::AngularSpeed &&
        semantic!=ParameterSemantic::LightIntensityGradient && semantic!=ParameterSemantic::EnergyGradient) return false;
    if (raw>IOHC_POSITION_MAX && raw!=IOHC_PARAMETER_DEFAULT && raw!=0xD805) return false;
    IoHomeQueueEntry entry{};
    entry.destNodeId=node;entry.encKey=key;entry.command=IoHomeCommand::Execute;
    entry.param=position;entry.param2=0xFF;entry.param3=0xFF;
    entry.twoWayMovementFp=true;entry.twoWayFpIndex=speedIndex;entry.twoWayFpRaw=raw;
    entry.sourceChannelIndex=channelIndexFor(channel);entry.productContextRevision=channel->productContextRevision();entry.active=true;
    return queuePush(entry);
}

static bool repeatSafeExecute(const IoHomeQueueEntry &entry)
{
    return entry.twoWayRawExecute ? ioHomeRepeatSafeRawExecute(entry.twoWayRawData,entry.twoWayRawLen)
                                  : ioHomeRepeatSafePercentExecute(entry.param);
}

bool IoHomeController::queuePush(const IoHomeQueueEntry &iEntry)
{
    if(const auto *channel=channelForNode(iEntry.destNodeId))
        if(iEntry.background&&IoHomePilotWire::suppressAutomaticRead(channel->getProtocolIdentity(),iEntry.command,iEntry.param))return false;

    if(const auto *channel=channelForNode(iEntry.destNodeId))
        if(IoHomePilotWire::identity(channel->getProtocolIdentity())&&
           (iEntry.command==IoHomeCommand::Execute||iEntry.command==IoHomeCommand::WritePrivate))return false;

    if(iEntry.command==IoHomeCommand::Identify) {
        const auto *channel=channelForNode(iEntry.destNodeId);
        if(!channel||!channel->isPaired()||channel->is1W()||iEntry.param!=2||!iEntry.encKey||
           std::memcmp(iEntry.encKey,channel->getEncryptionKey(),16))return false;
        const auto &id=channel->getProtocolIdentity();
        if(!id.valid||id.ioAddress!=iEntry.destNodeId||id.manufacturerId!=1||id.profile!=4||id.subProfile!=1)return false;
    }
    if(iEntry.command==IoHomeCommand::SubscribeEvent&&!solarEntryMatches(iEntry))return false;
    if (iEntry.command == IoHomeCommand::NaiaWriteOpen ||
        (mNaiaObjectWriting && iEntry.command == IoHomeCommand::Unknown4ARequest))
        if (!naiaWriteContext(iEntry)) return false;
    if((mGetKeyOfNode.stage==GetKeyStage::Waiting || mGetKeyOfNode.authentication==GetKeyAuthentication::Pending)&&
       iEntry.keyPrimitiveToken!=mGetKeyOfNode.token)return false;
    if(mReceiveConfiguration.active()&&iEntry.rcmToken!=mRcmToken)return false;
    if(mObjectRead.active()&&iEntry.objectReadToken!=mObjectReadToken)return false;
    uint8_t lNext = (mQueueHead + 1) % IOHC_CMD_QUEUE_SIZE;
    if (lNext == mQueueTail)
        return false; // queue full
    if(mNextObservationGeneration==0xFFFFFFFF)return false;
    mCmdQueue[mQueueHead] = iEntry;
    mCmdQueue[mQueueHead].observationGeneration=++mNextObservationGeneration;
    auto &queued=mCmdQueue[mQueueHead];
    queued.sessionPolicy=ioHomeSessionPolicy(queued.command,queued.param,matchingBeaconNodeCount());
    if (!queued.maxAttempts) queued.maxAttempts=queued.sessionPolicy.stateAttempts;
    auto *repeatChannel=channelForNode(queued.destNodeId);
    if(queued.command==IoHomeCommand::Execute&&(!repeatChannel||!repeatChannel->is1W())&&!repeatSafeExecute(queued))queued.maxAttempts=1;
    if(queued.command==IoHomeCommand::Identify) {
        queued.maxAttempts=1;queued.managementRead=true;
        queued.sourceChannelIndex=channelIndexFor(repeatChannel);
        queued.productContextRevision=repeatChannel->productContextRevision();
        std::memcpy(queued.managementKey,repeatChannel->getEncryptionKey(),16);
    }
    if(queued.maxAttempts>IoHomeAttemptPlan::hardCap)queued.maxAttempts=IoHomeAttemptPlan::hardCap;
    queued.sessionPolicy.stateAttempts=queued.maxAttempts; // explicit caller caps stay independent.
    queued.mediaAttempts=0;
    mQueueHead = lNext;
    if (queued.command == IoHomeCommand::Execute && !queued.rainOverrideToken)
    {
        const uint8_t index = channelIndexFor(repeatChannel);
        if (index < 16 && mRainStates[index].overrideToken) mRainStates[index].overrideMoveCancelled = true;
    }
    return true;
}

bool IoHomeController::queuePop(IoHomeQueueEntry &oEntry)
{
    if(mQueueTail==mQueueHead)return false;
    // Foreground FIFO is selected first by processIdle. Among background work,
    // the one predicted-end settling read precedes ordinary progress polls.
    uint8_t selected=mQueueTail;
    for(uint8_t i=mQueueTail;i!=mQueueHead;i=(i+1)%IOHC_CMD_QUEUE_SIZE)
        if(mCmdQueue[i].ownedStatusPoll&&mCmdQueue[i].pollReason==4){selected=i;break;}
    oEntry=mCmdQueue[selected];
    while(selected!=mQueueTail){
        const uint8_t previous=(selected+IOHC_CMD_QUEUE_SIZE-1)%IOHC_CMD_QUEUE_SIZE;
        mCmdQueue[selected]=mCmdQueue[previous];selected=previous;
    }
    mQueueTail=(mQueueTail+1)%IOHC_CMD_QUEUE_SIZE;return true;
}

bool IoHomeController::queuePopForeground(IoHomeQueueEntry &oEntry)
{
    uint8_t lIndex = mQueueTail;
    while (lIndex != mQueueHead && mCmdQueue[lIndex].background)
        lIndex = (lIndex + 1) % IOHC_CMD_QUEUE_SIZE;

    if (lIndex == mQueueHead)
        return false;

    oEntry = mCmdQueue[lIndex];
    while (lIndex != mQueueTail)
    {
        const uint8_t lPrevious =
            (lIndex + IOHC_CMD_QUEUE_SIZE - 1) % IOHC_CMD_QUEUE_SIZE;
        mCmdQueue[lIndex] = mCmdQueue[lPrevious];
        lIndex = lPrevious;
    }
    mQueueTail = (mQueueTail + 1) % IOHC_CMD_QUEUE_SIZE;
    return true;
}

bool IoHomeController::queueEmpty() const
{
    return mQueueTail == mQueueHead;
}

uint8_t IoHomeController::oneWayBroadcastTypeForNode(uint32_t iNodeId) const
{
    IoHomecontrolChannel *lCh = channelForNode(iNodeId);
    return lCh ? lCh->getConfigured1WBroadcastType() : mDefault1WBroadcastType;
}

uint32_t IoHomeController::oneWayDestinationForEntry(const IoHomeQueueEntry &iEntry) const
{
    switch (iEntry.oneWayDestinationMode)
    {
    case OneWayDestinationMode::All:
        return oneWayBroadcastTarget(0);
    case OneWayDestinationMode::Exact:
        return iEntry.oneWayExactDestination & 0x00FFFFFF;
    case OneWayDestinationMode::ExplicitType:
        return oneWayBroadcastTarget(iEntry.oneWayBroadcastType);
    case OneWayDestinationMode::ProfileTyped:
    default:
        // Default 1W behavior follows the rspaargaren forgePacket() target rule:
        //   dst = ((type << 6) | 0x3F).  Type 0 intentionally remains 0x00003F.
        return oneWayBroadcastTarget(iEntry.oneWayBroadcastType);
    }
}

IoHomecontrolChannel *IoHomeController::channelForNode(uint32_t iNodeId) const
{
    if (!mModule)
        return nullptr;

    const uint32_t lNodeId = iNodeId & 0x00FFFFFF;
    if (lNodeId == 0)
        return nullptr;

    for (uint8_t i = 0; i < IOHC_ChannelCount; i++)
    {
        IoHomecontrolChannel *lCh = mModule->getChannel(i);
        if (lCh && lCh->getNodeId() == lNodeId)
            return lCh;
    }
    return nullptr;
}

uint8_t IoHomeController::channelIndexFor(IoHomecontrolChannel *iChannel) const
{
    if (!mModule || !iChannel)
        return 0xFF;

    for (uint8_t i = 0; i < IOHC_ChannelCount; i++)
    {
        if (mModule->getChannel(i) == iChannel)
            return i;
    }
    return 0xFF;
}

IoHomecontrolChannel *IoHomeController::channelForQueueEntry(const IoHomeQueueEntry &iEntry) const
{
    if (mModule && iEntry.sourceChannelIndex < IOHC_ChannelCount)
    {
        IoHomecontrolChannel *lCh = mModule->getChannel(iEntry.sourceChannelIndex);
        if (lCh)
            return lCh;
    }
    return channelForNode(iEntry.destNodeId);
}

bool IoHomeController::resolveLowPower2W(uint32_t iNodeId) const
{
    IoHomecontrolChannel *lCh = channelForNode(iNodeId);
    if (lCh && lCh->is1W())
        return false;

    if (mDiagnostic2WPowerClass == TwoWayPowerClass::AlwaysAlive)
        return false;
    if (mDiagnostic2WPowerClass == TwoWayPowerClass::LowPower)
        return true;

    if (!lCh)
        return false;
    return lCh->effectiveLowPower2W();
}

bool IoHomeController::pairingLowPower2W() const
{
    if (!mModule)
        return false;

    IoHomecontrolChannel *lCh = mModule->getChannel(mPairingChannel);
    if (!lCh || lCh->is1W())
        return false;

    if (mDiagnostic2WPowerClass == TwoWayPowerClass::AlwaysAlive)
        return false;
    if (mDiagnostic2WPowerClass == TwoWayPowerClass::LowPower)
        return true;
    if(mPairDeclaredIdentity&&lCh->getConfigured2WPowerClass()==TwoWayPowerClass::Automatic&&mPairProtocolIdentity.valid)
        return mPairProtocolIdentity.powerSaveMode==IoHomePowerMode::LowPower;
    return lCh->effectiveLowPower2W();
}

TwoWayDiscoverySettings IoHomeController::pairingDiscoverySettings() const
{
    TwoWayDiscoverySettings lConfigured;
    if (mModule)
    {
        IoHomecontrolChannel *lChannel = mModule->getChannel(mPairingChannel);
        if (lChannel && !lChannel->is1W())
            lConfigured = lChannel->getConfigured2WDiscoverySettings();
    }
    auto settings=mergeTwoWayDiscoverySettings(lConfigured,mDiagnosticDiscoverySettings);
    if(mControllerImport.stage()==IoHomeControllerKeyImport::Stage::Pulling){
        settings.destination=TwoWayDiscoveryDestinationMode::RemoteController;
        settings.command=TwoWayDiscoveryCommandMode::Discover28;
    }
    return settings;
}

uint16_t IoHomeController::preambleFor2WRequest(const IoHomeFrame &iFrame) const
{
    if ((iFrame.ctrlByte0 & IOHC_CTRL0_START) == 0)
        return IOHC_PREAMBLE_SHORT;

    if (mDiagnostic2WStartPreamble != 0)
        return mDiagnostic2WStartPreamble;

    return (iFrame.ctrlByte1 & IOHC_CTRL1_LOW_POWER) != 0
               ? IOHC_PREAMBLE_LONG
               : normal2WStartPreamble();
}

uint16_t IoHomeController::normal2WStartPreamble() const
{
    return mDiagnostic2WStartPreamble != 0
               ? mDiagnostic2WStartPreamble
               : mRadio.defaultStartPreamble();
}

uint32_t IoHomeController::estimatedTxAirtimeMs(uint8_t iFrameLen,
                                                uint16_t iPreambleSymbols, IoHomeTxPhy phy)
{
    return ioHomeAirtime(iFrameLen, iPreambleSymbols, phy).budgetMs;
}

void IoHomeController::resolveTwoWayPreamblePlan(const IoHomeFrame &iFrame,
                                                  IoHomeQueueEntry &ioEntry) const
{
    TwoWayPreamblePlan &lPlan = ioEntry.twoWayPreamblePlan;
    lPlan = TwoWayPreamblePlan{};
    lPlan.valid = true;
    lPlan.normalPreamble = mRadio.defaultStartPreamble();
    lPlan.wakePreamble = mLowPower2WWakePreamble;
    lPlan.fixedPreamble = preambleFor2WRequest(iFrame);

    if ((iFrame.ctrlByte0 & IOHC_CTRL0_START) == 0 ||
        (iFrame.ctrlByte1 & IOHC_CTRL1_LOW_POWER) == 0)
    {
        lPlan.use = TwoWayWakeBeliefUse::NotLowPower;
        return;
    }
    if (mDiagnostic2WStartPreamble != 0)
    {
        lPlan.use = TwoWayWakeBeliefUse::ExplicitOverride;
        lPlan.fixedPreamble = mDiagnostic2WStartPreamble;
        return;
    }
    if (ioEntry.ownedStatusPoll && ioEntry.pollReason == 5) {
        lPlan.use = TwoWayWakeBeliefUse::Applied;
        lPlan.belief = TwoWayWakeBelief::Awake;
        if (const auto *channel = channelForQueueEntry(ioEntry))
            lPlan.movingEvidenceGeneration = channel->twoWayMovingEvidenceGeneration();
        return;
    }
    if(ioEntry.ownedStatusPoll&&ioEntry.pollReason==4) {
        lPlan.use=TwoWayWakeBeliefUse::Disabled;lPlan.fixedPreamble=lPlan.wakePreamble;
        return;
    }
    if (!mDiagnostic2WWakeBelief)
    {
        lPlan.use = TwoWayWakeBeliefUse::Disabled;
        lPlan.fixedPreamble = lPlan.wakePreamble;
        return;
    }

    IoHomecontrolChannel *lChannel = channelForQueueEntry(ioEntry);
    if (!lChannel)
    {
        lPlan.use = TwoWayWakeBeliefUse::NoChannel;
        lPlan.fixedPreamble = lPlan.wakePreamble;
        return;
    }

    const uint32_t lNow = millis();
    const bool lStop = ioEntry.command == IoHomeCommand::Execute && ioEntry.param == 0xD2;
    lPlan.use = TwoWayWakeBeliefUse::Applied;
    lPlan.belief = lChannel->twoWayWakeBeliefAt(lNow, lStop);
    lPlan.movingEvidenceGeneration = lChannel->twoWayMovingEvidenceGeneration();
    lPlan.hasLastHeard = lChannel->twoWayLastHeardAgeAt(lNow, lPlan.lastHeardAgeMs);
}

uint16_t IoHomeController::preambleForQueued2WAttempt(const IoHomeFrame &iFrame,
                                                       const IoHomeQueueEntry &iEntry) const
{
    const TwoWayPreamblePlan &lPlan = iEntry.twoWayPreamblePlan;
    const uint16_t lPreamble = lPlan.use == TwoWayWakeBeliefUse::Applied
                                   ? twoWayWakePreamble(lPlan.belief, iEntry.retries,
                                                       lPlan.normalPreamble, lPlan.wakePreamble)
                                   : lPlan.fixedPreamble;
    (void)iFrame;
    return lPreamble;
}

bool IoHomeController::learnPowerClassFromDiscovery(IoHomecontrolChannel *iChannel,
                                                     const IoHomeProtocolIdentity &iMetadata,
                                                     uint32_t iSourceNodeId,
                                                     const char *iSource)
{
    if (!iChannel || iChannel->is1W() ||
        iMetadata.powerSaveMode == IoHomePowerMode::Unknown)
        return false;

    const bool lLowPower =
        iMetadata.powerSaveMode == IoHomePowerMode::LowPower;
    const bool lChanged = !iChannel->hasLearnedLowPower2W() ||
                          iChannel->isLowPower2W() != lLowPower;
    iChannel->setLowPower2W(lLowPower);
    if (lChanged)
    {
        logInfoP("2W power class learned from %s for 0x%06X: %s",
                 iSource ? iSource : "discovery",
                 iSourceNodeId,
                 lLowPower ? "low-power" : "always-alive");
    }
    // Native-test logging macros discard their arguments entirely.
    (void)iSourceNodeId;
    return lChanged;
}

bool IoHomeController::captureProtocolIdentity(
    IoHomecontrolChannel *iChannel, const IoHomeFrame &iFrame,
    const char *iSource, IoHomeProtocolIdentity *oMetadata,
    uint8_t iFrequencyIndex, int16_t iRssi)
{
    if (iFrame.commandId != IoHomeCommand::DiscoverResponse &&
        iFrame.commandId != IoHomeCommand::DiscoverSPEResponse &&
        iFrame.commandId != IoHomeCommand::DiscoverSensorResponse &&
        iFrame.commandId != IoHomeCommand::DiscoverSensorInSystemResponse)
        return false;

    IoHomeProtocolIdentity lMetadata =
        decodeAcceptedDiscoveryIdentity(iFrame.data, iFrame.dataLen);
    lMetadata.ioAddress = iFrame.getSrcNodeId();
    if(iFrame.commandId==IoHomeCommand::DiscoverSensorResponse || iFrame.commandId==IoHomeCommand::DiscoverSensorInSystemResponse)
        lMetadata.nodeClass=IoHomeNodeClass::Sensor;
    if (iChannel)
    {
        const IoHomeProtocolIdentity &lPrevious = iChannel->getProtocolIdentity();
        if (lPrevious.valid && lPrevious.ioAddress == lMetadata.ioAddress &&
            lPrevious.nodeClass != IoHomeNodeClass::Unknown)
            lMetadata.nodeClass = lPrevious.nodeClass;
    }
    lMetadata.metadataSource =
        (iFrame.commandId == IoHomeCommand::DiscoverSPEResponse || iFrame.commandId==IoHomeCommand::DiscoverSensorInSystemResponse)
            ? IoHomeMetadataSource::DiscoverSpeResponse
            : IoHomeMetadataSource::DiscoverResponse;
    if (oMetadata)
        *oMetadata = lMetadata;

    const std::string lRaw = hexDump(iFrame.data, iFrame.dataLen);
    if (!lMetadata.valid)
    {
        logInfoP("Discovery metadata from %s: Node=%06X incomplete len=%u raw=%s",
                 iSource ? iSource : "discovery",
                 iFrame.getSrcNodeId(),
                 static_cast<unsigned>(iFrame.dataLen),
                 lRaw.c_str());
        return false;
    }

    // Register the complete model against the RF source before pairing can
    // advance into confirmation/key exchange. SPE discovery uses this exact
    // same path, so the inventory never acquires a second parser or schema.
    const IoHomeProtocolIdentity *lKnown =
        protocolIdentityForIoAddress(iFrame.getSrcNodeId());
    const bool lRegistryAccepted = !lKnown ||
        ioHomeShouldAcceptProtocolIdentity(*lKnown, lMetadata);
    const bool lNewDiscovery = lRegistryAccepted &&
        ioHomeDiscoveryRecordChanged(lKnown, lMetadata);
    rememberProtocolIdentity(iFrame.getSrcNodeId(), lMetadata);

    bool lPersistedMetadataChanged = false;
    bool lHadPreviousTimestamp = false;
    uint16_t lPreviousTimestamp = 0;
    if (iChannel)
    {
        const IoHomeProtocolIdentity &lPrevious = iChannel->getProtocolIdentity();
        lHadPreviousTimestamp = lPrevious.hasDiscoveryTimestamp;
        lPreviousTimestamp = lPrevious.discoveryTimestamp;
        const bool lChannelAccepted =
            ioHomeShouldAcceptProtocolIdentity(lPrevious, lMetadata);
        lPersistedMetadataChanged = lChannelAccepted && (
            iChannel->getIoAddress() != iFrame.getSrcNodeId() ||
            lPrevious.valid != lMetadata.valid ||
            lPrevious.fullMetadata != lMetadata.fullMetadata ||
            lPrevious.nodeClass != lMetadata.nodeClass ||
            lPrevious.profile != lMetadata.profile ||
            lPrevious.subProfile != lMetadata.subProfile ||
            lPrevious.hasIoBackboneAddress != lMetadata.hasIoBackboneAddress ||
            lPrevious.ioBackboneAddress != lMetadata.ioBackboneAddress ||
            lPrevious.manufacturerId != lMetadata.manufacturerId ||
            lPrevious.hasMib != lMetadata.hasMib ||
            lPrevious.multiInfoByte != lMetadata.multiInfoByte ||
            lPrevious.hasDiscoveryTimestamp != lMetadata.hasDiscoveryTimestamp ||
            lPrevious.discoveryTimestamp != lMetadata.discoveryTimestamp);
        if (lChannelAccepted)
            iChannel->onProtocolIdentity(iFrame.getSrcNodeId(), lMetadata);
        const bool lPowerClassChanged = lChannelAccepted &&
            learnPowerClassFromDiscovery(
                iChannel, lMetadata, iFrame.getSrcNodeId(), iSource);
        // The complete identity and learned wake policy are committed
        // together. During broadcast discovery, batch all replies until the
        // scan has left the RF-sensitive response windows.
        if (lPersistedMetadataChanged || lPowerClassChanged)
        {
            if (mState == ControllerState::DiscoveryListening ||
                mState == ControllerState::DiscoverySending)
                mDiscoveryMetadataDirty = true;
            else
                openknx.flash.save();
        }
    }

    if (lNewDiscovery)
    {
        if(ioHomeRequiresQualifiedApplianceControls(lMetadata.profile))
            logInfoP("DISCOVERED: ioAddress=%06X deviceType=%s profile=%u subtype=%u controls=unqualified",
                iFrame.getSrcNodeId(),ioHomeUnqualifiedApplianceTypeName(lMetadata.profile),
                unsigned(lMetadata.profile),unsigned(lMetadata.subProfile));
        const uint8_t lFreqIdx = iFrequencyIndex < IOHC_NUM_FREQUENCIES
                                     ? iFrequencyIndex : mLastResponseFreqIdx;
        const uint32_t lFreqHz = lFreqIdx < IOHC_NUM_FREQUENCIES
                                     ? IOHC_FREQUENCIES[lFreqIdx] : 0;
        logInfoP("DISCOVERED: ioAddress=%06X class=%s profile=%u subProfile=%u nodeType=0x%04X manufacturer=%s(%u) backbonePresent=%u backbone=%06X mibPresent=%u mib=0x%02X power=%s ioMember=%u rfSupport=%u responseTimeClass=%u timestampPresent=%u timestamp=%04X freq=%lu rssi=%d source=%s",
                 iFrame.getSrcNodeId(), ioHomeNodeClassName(lMetadata.nodeClass),
                 static_cast<unsigned>(lMetadata.profile),
                 static_cast<unsigned>(lMetadata.subProfile),
                 static_cast<unsigned>(lMetadata.nodeTypeSubType),
                 ioHomeManufacturerName(lMetadata.manufacturerId),
                 static_cast<unsigned>(lMetadata.manufacturerId),
                 lMetadata.hasIoBackboneAddress ? 1U : 0U, lMetadata.ioBackboneAddress,
                 lMetadata.hasMib ? 1U : 0U, static_cast<unsigned>(lMetadata.multiInfoByte),
                 ioHomePowerModeName(lMetadata.powerSaveMode),
                 lMetadata.ioMembershipFlag ? 1U : 0U,
                 lMetadata.rfSupportInNode ? 1U : 0U,
                 static_cast<unsigned>(lMetadata.responseTimeClass),
                 lMetadata.hasDiscoveryTimestamp ? 1U : 0U,
                 static_cast<unsigned>(lMetadata.discoveryTimestamp),
                 static_cast<unsigned long>(lFreqHz),
                 iFrequencyIndex < IOHC_NUM_FREQUENCIES ? iRssi : mRadio.lastRssi(),
                 ioHomeMetadataSourceName(lMetadata.metadataSource));
        if (!lMetadata.rfSupportInNode)
            logInfoP("Discovery metadata warning: ioAddress=%06X reports rfSupportInNode=0 but supplied an RF discovery response; raw MIB retained",
                     iFrame.getSrcNodeId());
    }
    if (mPairDiagnosticTraceEnabled)
        logInfoP("PairDiag: discovery raw source=%s ioAddress=%06X payload=%s",
                 iSource ? iSource : "discovery", iFrame.getSrcNodeId(), lRaw.c_str());
    if (mPairDiagnosticTraceEnabled && lMetadata.hasDiscoveryTimestamp)
    {
        if (lHadPreviousTimestamp)
            logInfoP("PairDiag: discovery timestamp previous=0x%04X current=0x%04X comparison=%s",
                     static_cast<unsigned>(lPreviousTimestamp),
                     static_cast<unsigned>(lMetadata.discoveryTimestamp),
                     lPreviousTimestamp == lMetadata.discoveryTimestamp ? "same" : "changed");
        else
            logInfoP("PairDiag: discovery timestamp previous=n/a current=0x%04X",
                     static_cast<unsigned>(lMetadata.discoveryTimestamp));
    }
    // Native-test logging macros discard their arguments entirely.
    (void)lPreviousTimestamp;
    return true;
}

IoHomecontrolChannel *IoHomeController::oneWayProfileForNode(uint32_t iNodeId) const
{
    return oneWayProfileForChannel(channelForNode(iNodeId));
}

IoHomecontrolChannel *IoHomeController::oneWayProfileForChannel(IoHomecontrolChannel *iChannel) const
{
    if (!iChannel || !mModule)
        return iChannel;

    IoHomecontrolChannel *lProfile = iChannel;
    bool lVisited[IOHC_ChannelCount] = {};
    for (uint8_t depth = 0; depth < IOHC_ChannelCount; depth++)
    {
        const uint8_t lRef = lProfile->getConfigured1WProfileChannel();
        if (lRef == 0xFF)
            break;
        if (lRef >= IOHC_ChannelCount || lVisited[lRef])
            return iChannel;
        lVisited[lRef] = true;
        IoHomecontrolChannel *lReferenced = mModule->getChannel(lRef);
        if (!lReferenced || !lReferenced->is1W() || lReferenced == lProfile)
            return iChannel;
        lProfile = lReferenced;
    }

    // Imported legacy/QR profiles with the same address and key represent the
    // same remote and must share one sequence counter even without an ETS link.
    if (lProfile->hasOneWayControllerIdentity())
    {
        for (uint8_t i = 0; i < IOHC_ChannelCount; i++)
        {
            IoHomecontrolChannel *lCandidate = mModule->getChannel(i);
            if (!lCandidate || !lCandidate->is1W() ||
                lCandidate->getConfigured1WProfileChannel() != 0xFF ||
                !lCandidate->hasOneWayControllerIdentity())
                continue;
            if (lCandidate->getOneWayControllerNodeId() == lProfile->getOneWayControllerNodeId() &&
                memcmp(lCandidate->getOneWayControllerKey(), lProfile->getOneWayControllerKey(), 16) == 0)
                return lCandidate;
        }
    }
    return lProfile;
}

uint8_t IoHomeController::effectiveOneWayAcei(IoHomecontrolChannel *iChannel) const
{
    if (!iChannel)
        return IOHC_ACEI_1W;

    const uint8_t lOverride = iChannel->getConfigured1WAcei();
    if (lOverride != 0)
        return lOverride;

    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(iChannel);
    return oneWayAceiForManufacturer(
        lProfile ? lProfile->getOneWayControllerManufacturer()
                 : static_cast<uint8_t>(IoHomeManufacturer::Unknown));
}

OneWayDestinationMode IoHomeController::effectiveOneWayDestinationMode(IoHomecontrolChannel *iChannel) const
{
    if (!iChannel)
        return OneWayDestinationMode::ProfileTyped;

    return iChannel->getConfigured1WExecuteDestinationPolicy() == OneWayExecuteDestinationPolicy::All
               ? OneWayDestinationMode::All
               : OneWayDestinationMode::ProfileTyped;
}

uint8_t IoHomeController::effectiveOneWayEnrollmentClassMask(IoHomecontrolChannel *iChannel) const
{
    if (!iChannel)
        return IOHC_1W_ENROLL_CLASS_ALL;
    const uint8_t lConfigured = iChannel->getConfigured1WEnrollmentClassMask();
    return lConfigured == 0 || lConfigured > IOHC_1W_ENROLL_CLASS_INTERIOR
               ? IOHC_1W_ENROLL_CLASS_ALL : lConfigured;
}

OneWayPowerClass IoHomeController::effectiveOneWayPowerClass(IoHomecontrolChannel *iChannel) const
{
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(iChannel);
    return lProfile ? lProfile->getConfigured1WPowerClass()
                    : OneWayPowerClass::Automatic;
}

// --- Pairing ---

bool IoHomeController::confirmOneWayProgWindow(uint8_t channel,bool confirmed) {
    if(!confirmed||!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation())return false;
    auto *owner=oneWayProfileForChannel(mModule->getChannel(channel));
    if(!owner||!owner->hasOneWayControllerIdentity())return false;
    if(!mOneWayProgPermit)mOneWayProgPermit.reset(new(std::nothrow) OneWayProgPermit{});
    if(!mOneWayProgPermit)return false;
    mOneWayProgPermit->node=owner->getOneWayControllerNodeId();std::memcpy(mOneWayProgPermit->key,owner->getOneWayControllerKey(),16);
    mOneWayProgPermit->until=millis()+30000;return true;
}
bool IoHomeController::oneWayProgPermitValid(uint8_t channel)const {
    auto *owner=mModule?oneWayProfileForChannel(mModule->getChannel(channel)):nullptr;
    return owner&&mOneWayProgPermit&&mOneWayProgPermit->node==owner->getOneWayControllerNodeId()&&
        !std::memcmp(mOneWayProgPermit->key,owner->getOneWayControllerKey(),16)&&int32_t(mOneWayProgPermit->until-millis())>0;
}
bool IoHomeController::oneWayEnrollmentNeedsConfirmation(uint8_t channel, Pairing1WMode mode) const
{
    const auto *target = mModule ? mModule->getChannel(channel) : nullptr;
    auto *owner = target ? oneWayProfileForChannel(mModule->getChannel(channel)) : nullptr;
    if (!owner || owner->getOneWayControllerManufacturer() != uint8_t(IoHomeManufacturer::Somfy) ||
        mode == Pairing1WMode::AnnounceOnly)
        return false;
    for (uint8_t i = 0; i < 16; ++i) {
        auto *candidate = mModule->getChannel(i);
        if (candidate && candidate->is1W() && candidate->isPaired() && oneWayProfileForChannel(candidate) == owner)
            return true;
    }
    return false;
}

bool IoHomeController::startPairing(uint8_t iChannelIndex, uint32_t iKnownNodeId)
{
    mLastPairStartStatus = PairStartStatus::Ok;
    mLastPairStartBlockedState = mState;
    if(mInboundActive) {
        mLastPairStartStatus=PairStartStatus::Busy;return false;
    }

    if (mKeyExtractArmed||mObjectRead.active())
    {
        mLastPairStartStatus = PairStartStatus::Busy;
        return false;
    }

    if (mState >= ControllerState::PairSendDiscovery &&
        mState <= ControllerState::PairFailed)
    {
        mLastPairStartStatus = PairStartStatus::Busy;
        return false;
    }

    auto *enrollChannel=mModule?mModule->getChannel(iChannelIndex):nullptr;
    auto *enrollOwner=enrollChannel&&enrollChannel->is1W()?oneWayProfileForChannel(enrollChannel):nullptr;
    const bool permit=oneWayProgPermitValid(iChannelIndex);
    if(enrollOwner&&enrollOwner->getOneWayControllerManufacturer()==uint8_t(IoHomeManufacturer::Somfy)&&enrollOwner->getConfigured1WEnrollmentMac()) {
        mLastPairStartStatus=PairStartStatus::Failed;logInfoP("Somfy enrollment MAC trailer is unsupported; disable the diagnostic trailer setting");return false;
    }
    if(enrollOwner&&enrollChannel->guardedOneWayEnrollment()&&mRequestedPairing1WMode!=Pairing1WMode::AnnounceOnly&&!permit&&!mConfirmExistingOneWayEnrollment) {
        mLastPairStartStatus=PairStartStatus::Failed;logInfoP("Confirm a fresh physical PROG window using iohc prog-window CH confirm; one operation within 30 seconds");return false;
    }
    if (!mConfirmExistingOneWayEnrollment && !permit && oneWayEnrollmentNeedsConfirmation(iChannelIndex, mRequestedPairing1WMode)) {
        mLastPairStartStatus = PairStartStatus::Failed;
        logInfoP("Existing Somfy 1W identity: enrollment can remove it from the receiver. Use pair1w with confirm-existing.");
        return false;
    }

    if(enrollOwner&&mRequestedPairing1WMode!=Pairing1WMode::AnnounceOnly)mOneWayProgPermit.reset();
    mPairing2WMode = Pairing2WMode::Normal;
    beginPairingTelemetry(iChannelIndex, iKnownNodeId);

    if (mState != ControllerState::Idle)
    {
        logInfoP("Pairing: aborting controller state %s before starting pairing", stateName(mState));
        mQueueTail = mQueueHead;
        memset(&mCurrentCmd, 0, sizeof(mCurrentCmd));
        mAuthResponseSent = false;
        mNetworkScanActive = false;
        mPassiveMode = false;
        mScanIndex = 0;
        mScanTargetNode = 0;
        mDiscoverySPE = false;
        mTx1WRepeatRemaining = 0;
        mTx1WRepeatTimer = 0;
        mRadio.standby();
        mState = ControllerState::Idle;
        startReceive();
    }

    mPairing1WStage = 0;
    mPairing1WBroadcastType = mDefault1WBroadcastType;
    mPairingChannel = iChannelIndex;
    mPairingFreqIdx = frequencyIndexForHz(kNormal2WTxFreqHz);
    mPairingStartTime = millis();
    mPairDirectedRxChannel=false;mPairDirectedRxFrequency=0xFF;
    mPairPushFrequency = 0xFF;
    mPairPullAttempts = 0;mPairPullLaunchAttempts=0;
    mPairLaunchChallengeValid=false;mPairProofChallengeValid=false;
    mPairRecoveryAttempts=0;mPairRecoveryAuthSent=false;
    mAtlanticPullOffer={};
    mPairKeyOwner = mOwnNodeId;
    memcpy(mPairSessionKey, mSystemKey, sizeof(mPairSessionKey));
    memset(mPairingChallenge, 0, sizeof(mPairingChallenge)); // will be filled by device's ChallengeRequest
    memset(mPairSetConfigChallenge, 0, sizeof(mPairSetConfigChallenge));
    memset(mPairKeyTransferChallenge, 0, sizeof(mPairKeyTransferChallenge));
    memset(mPairPulledKey, 0, sizeof(mPairPulledKey));
    memset(mPairPullAuthChallenge, 0, sizeof(mPairPullAuthChallenge));
    mPairLaunchKeyTransferFrame.init();
    mPairPulledKeyFrame.init();
    mDiscoverySPE = false;
    mDiscoveredNodeId = 0;
    mPairProtocolIdentity = IoHomeProtocolIdentity{};
    mPairDeclaredIdentity=false;
    mPairEnrichmentStep = PairEnrichmentStep::Name;
    mPairingKnownNodeId = iKnownNodeId & 0x00FFFFFF;
    mPairKeyExchangeAttempts = 0;
    mPairKeyExchangeStartTime = 0;
    mPairDiscoverConfirmAttempts = 0;
    mPairDiscoverConfirmMode = PairingDiscoverConfirmMode::Send;
    mPairKeyInitDelayMs = IOHC_PAIR_KEY_INIT_DELAY_DEFAULT_MS;
    resetPairingPreambleState();
    mTx1WRepeatRemaining = 0;
    mTx1WRepeatTimer = 0;
    mPairing1WAddDestinationIndex = 0;
    mPairing1WAddSequence = 0;
    mPairing1WEnrollmentOpenedAt = 0;
    mPairing1WStopStartedAt = 0;
    mPairing1WDownStartedAt = 0;

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(iChannelIndex) : nullptr;
    if (lCh)
    {
        // Preserve 2W channel metadata until an ordinary valid actuator is selected.
        // A discovered Atlantic pairing remote only offers a workflow, never a channel mutation.
        if(lCh->is1W()){lCh->clearProtocolIdentity();lCh->clearProductIdentityEvidence();}
        mPairDiscoverConfirmMode = lCh->getConfigured2WDiscoverConfirmMode();
        mPairKeyInitDelayMs = lCh->getConfigured2WKeyInitDelay();
    }
    if (mPairing2WMode == Pairing2WMode::DiscoveryConfirmation &&
        mPairDiscoverConfirmMode == PairingDiscoverConfirmMode::Skip)
        mPairDiscoverConfirmMode = PairingDiscoverConfirmMode::Send;
    if (lCh && lCh->is1W())
    {
        // A 1W remote can only build the authenticated 0x2E/0x30/0x39 frames
        // once it owns a controller identity (remote node id + key). On a
        // freshly ETS-configured channel that profile may still be empty, which
        // previously failed silently in PairSend1WKeyTransfer (remote=0 /
        // key=missing). Provision it on demand here, preserving the
        // ETS-configured manufacturer.
        if (mModule && !mModule->ensureOneWayControllerProfile(lCh))
        {
            mLastPairStartStatus = PairStartStatus::Failed;
            mLastPairStartBlockedState = mState;
            logInfoP("Pairing: 1W controller profile missing for ch%u and could not be generated; run 'iohc 1wnew %u' first",
                     static_cast<unsigned>(iChannelIndex + 1),
                     static_cast<unsigned>(iChannelIndex + 1));
            completePairingTelemetry(PairingOutcome::ConfigurationFailure);
            recordPairingDiagnostic(PairingOutcome::ConfigurationFailure,
                                    "Create or repair the 1W controller profile, then retry pairing.");
            return false;
        }

        IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
        const uint8_t lManufacturer = lProfile ? lProfile->getOneWayControllerManufacturer() : 0;
        mPairing1WProfileId = lManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Velux)
                                 ? OneWayPairingProfileId::VeluxKli
                                 : lManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Somfy)
                                       ? OneWayPairingProfileId::SomfyRemote
                                       : OneWayPairingProfileId::Generic;
        mPairing1WEnrollmentDestinationPolicy = lCh->getConfigured1WEnrollmentDestinationPolicy();
        mPairing1WEnrollmentClassMask = effectiveOneWayEnrollmentClassMask(lCh);
        mPairing1WFinalizer = resolveOneWayEnrollmentFinalizer(
            lCh->getConfigured1WEnrollmentFinalizer(), lManufacturer);
        resetOneWayEnrollmentTrace();

        mPairing1WBroadcastType = lCh->getConfigured1WBroadcastType();
        uint32_t lKnownNodeId = iKnownNodeId & 0x00FFFFFF;
        if (lKnownNodeId == 0)
        {
            if (lCh->isPaired())
                lKnownNodeId = lCh->getNodeId();
            else
                lKnownNodeId = lCh->getConfigured1WTargetNodeId();
        }
        // For 1W, the actuator node ID is not part of the on-air Add/SendKey
        // transaction. A zero target is a valid virtual/broadcast-only remote
        // profile: SendKey1W still carries remote src + typed/all broadcast dst.
        mDiscoveredNodeId = lKnownNodeId;
        // The default follows the captured handheld enrollment gesture:
        // 0x39 self-remove, then 0x30 add/send-key. Other modes remain
        // explicit diagnostics for device-family compatibility work.
        const Pairing1WMode lMode = mRequestedPairing1WMode;
        mPairing1WMode = lMode;
        mRequestedPairing1WMode = Pairing1WMode::RemoveAdd;
        switch (lMode)
        {
        case Pairing1WMode::Remove:
        case Pairing1WMode::RemoveAdd:
            mPairing1WStage = 2;
            mState = ControllerState::PairSend1WRemove;
            break;
        case Pairing1WMode::AddOnly:
            mPairing1WStage = 1;
            mState = ControllerState::PairSend1WKeyTransfer;
            break;
        case Pairing1WMode::AnnounceOnly:
        case Pairing1WMode::AnnounceAdd:
        default:
            mPairing1WStage = 0;
            mState = ControllerState::PairSend1WAnnounce;
            break;
        }

        logInfoP("Pairing: 1W mode=%s sequence=%s ch=%u target=%s0x%06X",
                 pairing1WModeName(lMode),
                 pairing1WCommandSequence(lMode),
                 static_cast<unsigned>(iChannelIndex + 1),
                 mDiscoveredNodeId == 0 ? "broadcast-only " : "",
                 mDiscoveredNodeId);
        logInfoP("Pairing: 1W dst-class type=%u dst=0x%06X; this is the telegram destination class, not proof of the physical actuator type",
                 static_cast<unsigned>(mPairing1WBroadcastType),
                 static_cast<unsigned>(oneWayBroadcastTarget(mPairing1WBroadcastType)));
        logInfoP("Pairing: 1W profile=%s manufacturer=0x%02X addDestinations=%u classMask=0x%02X configuredFinalizer=%s resolvedFinalizer=%s",
                 pairing1WProfile().name,
                 static_cast<unsigned>(lManufacturer),
                 static_cast<unsigned>(pairing1WAddDestinationCount()),
                 static_cast<unsigned>(mPairing1WEnrollmentClassMask),
                 oneWayEnrollmentFinalizerName(lCh->getConfigured1WEnrollmentFinalizer()),
                 oneWayEnrollmentFinalizerName(mPairing1WFinalizer));
        const OneWayCopyShape lFirstShape = pairingOneWayCopyShape(0);
        const OneWayCopyShape lRepeatShape = pairingOneWayCopyShape(1);
        logInfoP("Pairing: 1W remove dst=0x%06X add dst=0x%06X finalizer dst=0x%06X power=%s first=%u/lp%u repeat=%u/lp%u",
                 pairing1WRemoveDestination(),
                 pairing1WAddDestination(),
                 pairing1WFinalizerDestination(),
                 oneWayPowerClassName(pairingOneWayPowerClass()),
                 static_cast<unsigned>(lFirstShape.preamble), lFirstShape.lowPower ? 1U : 0U,
                 static_cast<unsigned>(lRepeatShape.preamble), lRepeatShape.lowPower ? 1U : 0U);
        if (mPairDiagnosticTraceEnabled)
        {
            logInfoP("PairDiag: starting 1W mode=%s sequence=%s state=%s",
                     pairing1WModeName(lMode),
                     pairing1WCommandSequence(lMode),
                     stateName(mState));
            tracePairDiagnosticStateChange();
        }
        return true;
    }

    mPairing1WMode = Pairing1WMode::RemoveAdd;
    mRequestedPairing1WMode = Pairing1WMode::RemoveAdd;
    mState = ControllerState::PairSendDiscovery;
    if (mPairDiagnosticTraceEnabled)
    {
        logInfoP("PairDiag: starting 2W pairing ch=%u known=0x%06X", static_cast<unsigned>(iChannelIndex + 1), iKnownNodeId & 0x00FFFFFF);
        tracePairDiagnosticStateChange();
    }
    return true;
}

bool IoHomeController::startDirectedPairing(uint8_t index,const IoHomeProtocolIdentity &declared,bool confirmed) {
    auto *channel=mModule&&index<16?mModule->getChannel(index):nullptr;
    if(!confirmed||!channel||channel->is1W()||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||
       !declared.valid||declared.nodeClass!=IoHomeNodeClass::Actuator||declared.profile==1023||
       declared.powerSaveMode==IoHomePowerMode::Unknown||getAddressClass(declared.ioAddress)!=IoHomeAddressClass::Unicast||
       declared.ioAddress==mOwnNodeId||(channel->isPaired()&&channel->getNodeId()!=declared.ioAddress))return false;
    const auto selected=declared;
    if(!startPairing(index,selected.ioAddress))return false;
    // Declared metadata is not a fabricated discovery frame. It grants no learned capabilities.
    mPairProtocolIdentity=selected;mDiscoveredNodeId=selected.ioAddress;mPairDeclaredIdentity=true;
    mState=ControllerState::PairSendKeyInit;return true;
}

bool IoHomeController::startPairingExperimental(uint8_t iChannelIndex, uint32_t iKnownNodeId, Pairing2WMode iMode)
{
    if (iMode == Pairing2WMode::Normal)
        return startPairing(iChannelIndex, iKnownNodeId);

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(iChannelIndex) : nullptr;
    if (lCh && lCh->is1W())
    {
        mLastPairStartStatus = PairStartStatus::Failed;
        mLastPairStartBlockedState = mState;
        return false;
    }

    const bool lOk = startPairing(iChannelIndex, iKnownNodeId);
    if (lOk)
    {
        mPairing2WMode = iMode;
        if (iMode == Pairing2WMode::DiscoveryConfirmation &&
            mPairDiscoverConfirmMode == PairingDiscoverConfirmMode::Skip)
            mPairDiscoverConfirmMode = PairingDiscoverConfirmMode::Send;
        logInfoP("Pairing: experimental 2W mode enabled: %u",
                 static_cast<unsigned>(mPairing2WMode));
    }
    return lOk;
}

bool IoHomeController::startPairing1W(uint8_t iChannelIndex, uint32_t iKnownNodeId, Pairing1WMode iMode, bool confirmExisting)
{
    mRequestedPairing1WMode = iMode;
    mConfirmExistingOneWayEnrollment = confirmExisting;
    const bool lOk = startPairing(iChannelIndex, iKnownNodeId);
    mConfirmExistingOneWayEnrollment = false;
    if (!lOk)
        mRequestedPairing1WMode = Pairing1WMode::RemoveAdd;
    return lOk;
}

bool IoHomeController::startPairing1WAnnounceOnly(uint8_t iChannelIndex, uint32_t iKnownNodeId)
{
    return startPairing1W(iChannelIndex, iKnownNodeId, Pairing1WMode::AnnounceOnly);
}

bool IoHomeController::startPairing1WAddOnly(uint8_t iChannelIndex, uint32_t iKnownNodeId)
{
    return startPairing1W(iChannelIndex, iKnownNodeId, Pairing1WMode::AddOnly);
}

bool IoHomeController::startPairing1WAnnounceAdd(uint8_t iChannelIndex, uint32_t iKnownNodeId)
{
    return startPairing1W(iChannelIndex, iKnownNodeId, Pairing1WMode::AnnounceAdd);
}

bool IoHomeController::startPairing1WRemove(uint8_t iChannelIndex, uint32_t iKnownNodeId)
{
    return startPairing1W(iChannelIndex, iKnownNodeId, Pairing1WMode::Remove);
}

bool IoHomeController::startPairingWithType(uint8_t iChannelIndex, uint32_t iKnownNodeId, uint8_t iBroadcastType, Pairing1WMode iMode)
{
    const bool lOk = startPairing1W(iChannelIndex, iKnownNodeId, iMode);
    if (lOk)
    {
        mPairing1WBroadcastType = iBroadcastType & 0x3F;
        logInfoP("Pairing: 1W mode=%s explicit type=%u target=0x%06X",
                 pairing1WModeName(mPairing1WMode),
                 static_cast<unsigned>(mPairing1WBroadcastType),
                 oneWayBroadcastTarget(mPairing1WBroadcastType));
    }
    return lOk;
}

IoHomeController::PairStartStatus IoHomeController::lastPairStartStatus() const
{
    return mLastPairStartStatus;
}

ControllerState IoHomeController::lastPairStartBlockedState() const
{
    return mLastPairStartBlockedState;
}

Pairing1WMode IoHomeController::lastPairing1WMode() const
{
    return mPairing1WMode;
}

void IoHomeController::cancelPairing()
{
    mOneWayProgPermit.reset();
    mPairDirectedRxChannel=false;mPairDirectedRxFrequency=0xFF;
    invalidateImmediateReply();
    if(mPairing2WMode==Pairing2WMode::AtlanticPull){mPairingTelemetry.pullResult=PullKeyResult::Cancelled;cancelAtlantic();}
    if (mState >= ControllerState::PairSendDiscovery &&
        mState <= ControllerState::PairFailed)
    {
        memset(mPairPulledKey, 0, sizeof(mPairPulledKey));
        mPairPulledKeyFrame.init();
        if(isPairKeyRecoveryState())mPairingTelemetry.keyRecovery=KeyRecoveryResult::Failed;
        mPairRecoveryAuthSent=false;
        completePairingTelemetry(PairingOutcome::Cancelled);
        resetPairingPreambleState();
        mState = ControllerState::Idle;
        startReceive();
        tracePairDiagnosticStateChange();
    }
}

const char *IoHomeController::pairingOutcomeName(PairingOutcome iOutcome)
{
    switch (iOutcome)
    {
    case PairingOutcome::PullDiagnosticComplete: return "pull-diagnostic-complete";
    case PairingOutcome::AtlanticPullSuggested: return "atlantic-pull-suggested";
    case PairingOutcome::None: return "none";
    case PairingOutcome::InProgress: return "in-progress";
    case PairingOutcome::Success: return "success";
    case PairingOutcome::NoResponse: return "no-response";
    case PairingOutcome::InvalidResponse: return "invalid-response";
    case PairingOutcome::KeyExchangeFailure: return "key-exchange-failure";
    case PairingOutcome::ConfigurationFailure: return "configuration-failure";
    case PairingOutcome::Cancelled: return "cancelled";
    case PairingOutcome::StartRejected: return "start-rejected";
    case PairingOutcome::OneWayEnrollmentTransmitted: return "1w-enrollment-transmitted";
    }
    return "unknown";
}

const IoHomeController::PairingTelemetry &IoHomeController::pairingTelemetry() const
{
    return mPairingTelemetry;
}

const IoHomeController::ExchangeDiagnostics &IoHomeController::exchangeDiagnostics() const
{
    return mExchangeDiagnostics;
}

const IoHomeController::ResponseTimingSample &IoHomeController::lastResponseTimingSample() const
{
    return mLastResponseTimingSample;
}

void IoHomeController::selectDirectedResponseTimeout(uint8_t ctrl1)
{
    const auto *channel = channelForQueueEntry(mCurrentCmd);
    const auto *identity = channel && channel->getProtocolIdentity().valid
        ? &channel->getProtocolIdentity() : protocolIdentityForIoAddress(mCurrentCmd.destNodeId);
    const auto selected = ioHomeDirectedTimeout(ctrl1, identity);
    mResponseTimeoutMs = selected.milliseconds;
    mLastResponseTimingSample.selectedTimeoutMs = selected.milliseconds;
    mLastResponseTimingSample.timeoutGroup = selected.group;
    mLastResponseTimingSample.timeoutFallback = selected.fallback;

}

void IoHomeController::beginResponseTimingAttempt()
{
    mExchangeRequestTxEndUs = 0;
    mExchangeAuthTxEndUs = 0;
    mExchangeRequestTxEndValid = false;
    mExchangeAuthTxEndValid = false;
    mLastResponseTimingSample = ResponseTimingSample{};
    mLastResponseTimingSample.ioAddress = mCurrentCmd.destNodeId & 0x00FFFFFF;
    mLastResponseTimingSample.command = mCurrentCmd.command;
    mLastResponseTimingSample.ctrl0=mTxBuffer[0];
    mLastResponseTimingSample.ctrl1=mTxBuffer[1];
    mLastResponseTimingSample.version=mTxFrame.ctrlByte1 & IOHC_CTRL1_VER_MASK;
    mLastResponseTimingSample.attempt=mCurrentCmd.retries+1;
    mLastResponseTimingSample.preambleBytes=mCurrentTxPreambleSymbols;
    mLastResponseTimingSample.frequencyHz=mCurrentFreqIdx<IOHC_NUM_FREQUENCIES?IOHC_FREQUENCIES[mCurrentFreqIdx]:0;
    mLastResponseTimingSample.sessionMode=mCurrentCmd.sessionPolicy.mode;
    mLastResponseTimingSample.stateRetries=mCurrentCmd.retries;
    mLastResponseTimingSample.mediaRetries=mCurrentCmd.mediaAttempts;
    logDebugP("Session mode=%u stateRetry=%u/%u wholeRetry=0/%u RFretry=%u/%u selector=%s",
        mCurrentCmd.sessionPolicy.mode,mCurrentCmd.retries,mCurrentCmd.maxAttempts,
        mCurrentCmd.sessionPolicy.wholeSessionAttempts,mCurrentCmd.mediaAttempts,mCurrentCmd.sessionPolicy.rfAttempts,
        mCurrentCmd.sessionPolicy.unresolvedExecuteSelector?"missing-topology-use-five":"known-selector-or-host-policy");

    const IoHomecontrolChannel *lChannel = channelForQueueEntry(mCurrentCmd);
    const IoHomeProtocolIdentity *lIdentity =
        lChannel && lChannel->getProtocolIdentity().valid
            ? &lChannel->getProtocolIdentity()
            : protocolIdentityForIoAddress(mCurrentCmd.destNodeId);
    if (lIdentity)
    {
        mLastResponseTimingSample.manufacturerId = lIdentity->manufacturerId;
        mLastResponseTimingSample.profile = lIdentity->profile;
        mLastResponseTimingSample.subProfile = lIdentity->subProfile;
        mLastResponseTimingSample.powerSaveModeRaw = lIdentity->powerSaveModeRaw;
        mLastResponseTimingSample.responseTimeClass = lIdentity->responseTimeClass;
    }
}

void IoHomeController::markResponseTimingTxEnd()
{
    const uint32_t lNowUs = micros();
    mRadioDiversity.activity(mCurrentFreqIdx,millis());
    if (mAuthResponseSent && mWaitingFinalResponse)
    {
        mExchangeAuthTxEndUs = lNowUs;
        mExchangeAuthTxEndValid = true;
    }
    else
    {
        mExchangeRequestTxEndUs = lNowUs;
        mExchangeRequestTxEndValid = true;
        mLastResponseTimingSample.valid = true;
        mLastResponseTimingSample.txEndUs=lNowUs;
    }
}

void IoHomeController::recordResponseTiming(bool iFinalResponse)
{
    if (!mExchangeRequestTxEndValid)
        return;

    const uint32_t lNowUs = micros();
    mLastResponseTimingSample.rssiDbm=mRadio.lastRssi();
    mLastResponseTimingSample.rxIrq=radioHealth().lastRxIrqStatus;
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    mLastResponseTimingSample.receiveEvidence=mRadio.lastReceiveEvidence();
    mLastResponseTimingSample.rxEvidenceAvailable=true;
#endif
    if (!mLastResponseTimingSample.hasFirstResponse)
    {
        mLastResponseTimingSample.hasFirstResponse = true;
        mLastResponseTimingSample.firstResponseUs=lNowUs;
        mLastResponseTimingSample.txEndToFirstResponseUs =
            lNowUs - mExchangeRequestTxEndUs;
        if (mPairDiagnosticTraceEnabled&&!mChallengeCritical)
            logInfoP("PairDiag: response timing first ioAddress=0x%06X manufacturerId=0x%02X profile=%u subProfile=%u powerSaveMode=%u responseTimeClass=%u delayUs=%lu",
                     mLastResponseTimingSample.ioAddress,
                     static_cast<unsigned>(mLastResponseTimingSample.manufacturerId),
                     static_cast<unsigned>(mLastResponseTimingSample.profile),
                     static_cast<unsigned>(mLastResponseTimingSample.subProfile),
                     static_cast<unsigned>(mLastResponseTimingSample.powerSaveModeRaw),
                     static_cast<unsigned>(mLastResponseTimingSample.responseTimeClass),
                     static_cast<unsigned long>(mLastResponseTimingSample.txEndToFirstResponseUs));
    }

    if (iFinalResponse)
    {
        mLastResponseTimingSample.hasFinalResponse = true;
        mLastResponseTimingSample.finalResponseUs=lNowUs;
        mLastResponseTimingSample.txEndToFinalResponseUs =
            lNowUs - mExchangeRequestTxEndUs;
        if (mPairDiagnosticTraceEnabled&&!mChallengeCritical)
            logInfoP("PairDiag: response timing final ioAddress=0x%06X manufacturerId=0x%02X profile=%u subProfile=%u powerSaveMode=%u responseTimeClass=%u requestTxEndDelayUs=%lu authTxEndDelayUs=%s%lu",
                     mLastResponseTimingSample.ioAddress,
                     static_cast<unsigned>(mLastResponseTimingSample.manufacturerId),
                     static_cast<unsigned>(mLastResponseTimingSample.profile),
                     static_cast<unsigned>(mLastResponseTimingSample.subProfile),
                     static_cast<unsigned>(mLastResponseTimingSample.powerSaveModeRaw),
                     static_cast<unsigned>(mLastResponseTimingSample.responseTimeClass),
                     static_cast<unsigned long>(mLastResponseTimingSample.txEndToFinalResponseUs),
                     mExchangeAuthTxEndValid ? "" : "n/a:",
                     static_cast<unsigned long>(mExchangeAuthTxEndValid
                                                    ? lNowUs - mExchangeAuthTxEndUs
                                                    : 0));
    }
}

const IoHomeController::OneWayEnrollmentTraceEntry *IoHomeController::oneWayEnrollmentTrace() const
{
    return mOneWayEnrollmentTrace;
}

uint8_t IoHomeController::oneWayEnrollmentTraceCount() const
{
    return mOneWayEnrollmentTraceCount;
}

OneWayEnrollmentFinalizer IoHomeController::resolveOneWayEnrollmentFinalizer(
    OneWayEnrollmentFinalizer iConfigured, uint8_t iManufacturer)
{
    if (iConfigured == OneWayEnrollmentFinalizer::StopDown)
        return OneWayEnrollmentFinalizer::StopDown;
    if (iConfigured == OneWayEnrollmentFinalizer::None)
        return OneWayEnrollmentFinalizer::None;
    return iManufacturer == static_cast<uint8_t>(IoHomeManufacturer::Velux)
               ? OneWayEnrollmentFinalizer::StopDown
               : OneWayEnrollmentFinalizer::None;
}

const char *IoHomeController::oneWayEnrollmentFinalizerName(OneWayEnrollmentFinalizer iFinalizer)
{
    switch (iFinalizer)
    {
    case OneWayEnrollmentFinalizer::Automatic: return "automatic";
    case OneWayEnrollmentFinalizer::StopDown: return "stop-down";
    case OneWayEnrollmentFinalizer::None: return "none";
    }
    return "unknown";
}

void IoHomeController::resetOneWayEnrollmentTrace()
{
    for (uint8_t i = 0; i < kOneWayEnrollmentTraceSize; ++i)
        mOneWayEnrollmentTrace[i] = OneWayEnrollmentTraceEntry{};
    mOneWayEnrollmentTraceCount = 0;
    mOneWayEnrollmentActiveTrace = -1;
}

void IoHomeController::observeUnknown86Frame()
{
    const uint32_t lNow = millis();
    const uint32_t lSrc = mRxFrame.getSrcNodeId();
    const uint32_t lDst = mRxFrame.getDestNodeId();

    if (mUnknown86Pending && lNow - mUnknown86ObservedAtMs > IOHC_UNKNOWN86_CORRELATION_WINDOW_MS)
        mUnknown86Pending = false;

    if (mRxFrame.commandId == IoHomeCommand::Unknown86)
    {
        if (mUnknown86Count != 0xFFFF)
            ++mUnknown86Count;
        const uint32_t lFreqHz = (mCurrentFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0;
        logInfoP("UNKNOWN_86(0x86): src=0x%06X dst=0x%06X ctrl0=0x%02X ctrl1=0x%02X len=%u freq=%luHz rssi=%ddBm seen=%u data=%s",
                 lSrc, lDst,
                 static_cast<unsigned>(mRxFrame.ctrlByte0),
                 static_cast<unsigned>(mRxFrame.ctrlByte1),
                 static_cast<unsigned>(mRxFrame.dataLen),
                 static_cast<unsigned long>(lFreqHz),
                 mRadio.lastRssi(),
                 static_cast<unsigned>(mUnknown86Count),
                 hexDump(mRxFrame.data, mRxFrame.dataLen).c_str());

        mUnknown86Pending = true;
        mUnknown86Source = lSrc;
        mUnknown86Dest = lDst;
        mUnknown86ObservedAtMs = lNow;
        return;
    }

    if (!mUnknown86Pending)
        return;

    const bool lSameNodePair = (lSrc == mUnknown86Source && lDst == mUnknown86Dest) ||
                               (lSrc == mUnknown86Dest && lDst == mUnknown86Source);
    if (!lSameNodePair)
        return;

    // Deliberately does not name this frame a response to 0x86: the pairing is
    // an open question and must be decided from real captures.
    const std::string lDataForLog = ioHomePayloadHexForLog(mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
    logInfoP("UNKNOWN_86 follow-up: +%lums src=0x%06X dst=0x%06X cmd=%s(0x%02X) len=%u data=%s",
             static_cast<unsigned long>(lNow - mUnknown86ObservedAtMs),
             lSrc, lDst,
             commandName(mRxFrame.commandId),
             static_cast<unsigned>(static_cast<uint8_t>(mRxFrame.commandId)),
             static_cast<unsigned>(mRxFrame.dataLen),
             lDataForLog.c_str());
}

void IoHomeController::recordOneWayEnrollmentPhase(OneWayEnrollPhase iPhase,
                                                    uint16_t iSequence,
                                                    uint32_t iDestination)
{
    if (mOneWayEnrollmentTraceCount >= kOneWayEnrollmentTraceSize)
        return;
    OneWayEnrollmentTraceEntry &lEntry = mOneWayEnrollmentTrace[mOneWayEnrollmentTraceCount];
    lEntry.phase = iPhase;
    lEntry.sequence = iSequence;
    lEntry.source = mTxFrame.getSrcNodeId();
    lEntry.destination = iDestination & 0x00FFFFFF;
    lEntry.timestampMs = millis();
    lEntry.elapsedMs = millis() - mPairingStartTime;
    lEntry.txSuccess = false;
    lEntry.valid = true;
    mOneWayEnrollmentActiveTrace = static_cast<int8_t>(mOneWayEnrollmentTraceCount);
    ++mOneWayEnrollmentTraceCount;

    logInfoP("1W enroll: controller=%02u source=0x%06X phase=%s seq=%u dst=0x%06X tx=pending",
             static_cast<unsigned>(mPairingChannel + 1),
             mTxFrame.getSrcNodeId(), oneWayEnrollPhaseName(iPhase),
             static_cast<unsigned>(iSequence), iDestination & 0x00FFFFFF);
}

void IoHomeController::completeOneWayEnrollmentPhase(bool iSuccess)
{
    if (mOneWayEnrollmentActiveTrace < 0 ||
        static_cast<uint8_t>(mOneWayEnrollmentActiveTrace) >= mOneWayEnrollmentTraceCount)
        return;
    OneWayEnrollmentTraceEntry &lEntry = mOneWayEnrollmentTrace[mOneWayEnrollmentActiveTrace];
    lEntry.txSuccess = iSuccess;
    logInfoP("1W enroll: controller=%02u phase=%s seq=%u dst=0x%06X tx=%s elapsed=%lums",
             static_cast<unsigned>(mPairingChannel + 1), oneWayEnrollPhaseName(lEntry.phase),
             static_cast<unsigned>(lEntry.sequence), lEntry.destination,
             iSuccess ? "success" : "failure",
             static_cast<unsigned long>(millis() - lEntry.timestampMs));
    mOneWayEnrollmentActiveTrace = -1;
}

void IoHomeController::failOneWayEnrollment(const char *iReason)
{
    completeOneWayEnrollmentPhase(false);
    recordOneWayEnrollmentPhase(OneWayEnrollPhase::Failed, 0, 0);
    completeOneWayEnrollmentPhase(false);
    logInfoP("1W enroll: failed controller=%02u phase-state=%s reason=%s",
             static_cast<unsigned>(mPairingChannel + 1), stateName(mState),
             iReason ? iReason : "transmission failure");
    completePairingTelemetry(PairingOutcome::ConfigurationFailure);
    recordPairingDiagnostic(PairingOutcome::ConfigurationFailure,
                            iReason ? iReason : "Retry 1W enrollment while the target remains in association mode.");
    mState = ControllerState::PairFailed;
}

void IoHomeController::beginPairingTelemetry(uint8_t iChannelIndex, uint32_t iKnownNodeId)
{
    mPairingTelemetry = {PairingOutcome::InProgress, PairingOutcome::None,
                         iChannelIndex, iKnownNodeId & 0x00FFFFFF, 0xFF, 0, 0};
    logInfoP("Pairing outcome: in-progress channel=%u peer=0x%06X",
             static_cast<unsigned>(iChannelIndex + 1), iKnownNodeId & 0x00FFFFFF);
}

void IoHomeController::recordPairingDiagnostic(PairingOutcome iOutcome, const char *iAction)
{
    mPairingTelemetry.diagnostic = iOutcome;
    if (iOutcome != PairingOutcome::StartRejected)
    {
        mPairingTelemetry.peerNodeId = mDiscoveredNodeId ? mDiscoveredNodeId : mPairingKnownNodeId;
        mPairingTelemetry.lastReceivedCommand = static_cast<uint8_t>(mRxFrame.commandId);
    }
    mPairingTelemetry.keyExchangeAttempts = mPairKeyExchangeAttempts;
    if (iOutcome == PairingOutcome::InvalidResponse && mPairingTelemetry.rejectedFrames != 0xFF)
        ++mPairingTelemetry.rejectedFrames;
    logInfoP("Pairing diagnostic: %s channel=%u peer=0x%06X rx=0x%02X retries=%u rejected=%u; action: %s",
             pairingOutcomeName(iOutcome),
             static_cast<unsigned>(mPairingTelemetry.channel + 1),
             mPairingTelemetry.peerNodeId,
             static_cast<unsigned>(mPairingTelemetry.lastReceivedCommand),
             static_cast<unsigned>(mPairingTelemetry.keyExchangeAttempts),
             static_cast<unsigned>(mPairingTelemetry.rejectedFrames),
             iAction);
}

void IoHomeController::completePairingTelemetry(PairingOutcome iOutcome)
{
    if (mPairingTelemetry.outcome != PairingOutcome::InProgress && iOutcome != PairingOutcome::StartRejected)
        return;
    logAttemptCounters("PairDiagCounters",mPairingTelemetry.counters);
    mPairingTelemetry.outcome = iOutcome;
    mPairingTelemetry.peerNodeId = mDiscoveredNodeId ? mDiscoveredNodeId : mPairingKnownNodeId;
    mPairingTelemetry.keyExchangeAttempts = mPairKeyExchangeAttempts;
    if (iOutcome == PairingOutcome::Success || iOutcome == PairingOutcome::OneWayEnrollmentTransmitted)
        mPairingTelemetry.diagnostic = PairingOutcome::None;
    else
        mPairingTelemetry.diagnostic = iOutcome;
    logInfoP("Pairing outcome: %s channel=%u peer=0x%06X retries=%u rejected=%u discoverConfirm=%u attempts=%u optionalConfig=%u",
             pairingOutcomeName(iOutcome),
             static_cast<unsigned>(mPairingTelemetry.channel + 1),
             mPairingTelemetry.peerNodeId,
             static_cast<unsigned>(mPairingTelemetry.keyExchangeAttempts),
             static_cast<unsigned>(mPairingTelemetry.rejectedFrames),
             static_cast<unsigned>(mPairingTelemetry.discoverConfirmResult),
             static_cast<unsigned>(mPairingTelemetry.discoverConfirmAttempts),
             static_cast<unsigned>(mPairingTelemetry.optionalConfig));
}

void IoHomeController::setPairingOptionalConfigResult(PairingOptionalConfigResult iResult)
{
    mPairingTelemetry.optionalConfig = iResult;
    if(mModule)mModule->onDiagnosticConfig(mDiscoveredNodeId,static_cast<uint8_t>(iResult));
    logInfoP("Pairing optional SetConfig1: result=%u peer=0x%06X",
             static_cast<unsigned>(iResult), mDiscoveredNodeId);
}

uint16_t IoHomeController::pairingStartPreamble(const IoHomeFrame &iFrame) const
{
    const uint16_t lNormal = preambleFor2WRequest(iFrame);
    if (mPairAcceptedDiscoveryPreamble == 0)
        return lNormal;
    return lNormal < mPairAcceptedDiscoveryPreamble ? lNormal : mPairAcceptedDiscoveryPreamble;
}

void IoHomeController::resetPairingPreambleState()
{
    mPairDiscoveryTxPreamble = 0;
    mPairAcceptedDiscoveryPreamble = 0;
}

IoHomeController::AttemptCounters *IoHomeController::activeAttemptCounters()
{
    if (mPairingTelemetry.outcome == PairingOutcome::InProgress && isPairDiagnosticState(mState))
        return &mPairingTelemetry.counters;
    const auto *channel=channelForQueueEntry(mCurrentCmd);
    if (mCurrentCmd.active && mCurrentCmd.command == IoHomeCommand::Execute &&
        (!channel || !channel->is1W()))
        return &mExchangeDiagnostics.counters;
    return nullptr;
}

void IoHomeController::logAttemptCounters(const char *scope, const AttemptCounters &c) const
{
    logInfoP("%s rx_wrong_peer=%lu rx_crc_valid=%lu rx_unmatched=%lu rf_tx_completed=%lu challenge_seen=%lu final_response_seen=%lu key_refused=%lu key_proven=%lu actuation_observed=%lu duty_rejected=%lu",
        scope,(unsigned long)c.rxWrongPeer,(unsigned long)c.rxCrcValid,(unsigned long)c.rxUnmatched,
        (unsigned long)c.rfTxCompleted,(unsigned long)c.challengeSeen,(unsigned long)c.finalResponseSeen,
        (unsigned long)c.keyRefused,(unsigned long)c.keyProven,(unsigned long)c.actuationObserved,(unsigned long)c.dutyRejected);
}

void IoHomeController::beginExchangeDiagnosticsWindow()
{
    if (mCurrentCmd.command==IoHomeCommand::Execute) {
        const auto *channel=channelForQueueEntry(mCurrentCmd);
        if (!channel || !channel->is1W()) mExchangeDiagnostics.counters = {};
    }
    const IoHomeRadioHealth lHealth = radioHealth();
    mExchangeStartRxDoneCount = lHealth.rxDoneCount;
    mExchangeStartCrcErrorCount = lHealth.crcErrorCount;
    mExchangeStartPreambleCount = lHealth.preambleIrqCount;
    mExchangeStartParseFailCount = lHealth.rxParseFailCount;
    mExchangeStartReadFailCount = lHealth.rxReadFailCount;
    mExchangeStartSyncCount = lHealth.syncWordIrqCount;
}

void IoHomeController::notifyCommandExchangeResult(const IoHomeQueueEntry &iEntry,
                                                   IoHomeCommandExchangeResult iResult)
{
    // A collision is terminal even when discovered during an active exchange.
    const auto *identityChannel=channelForQueueEntry(iEntry);
    if (twoWayIdentityCollision() && (!identityChannel || !identityChannel->is1W()) &&
        iResult!=IoHomeCommandExchangeResult::Completed)
        iResult=IoHomeCommandExchangeResult::IdentityCollision;
    if(iResult==IoHomeCommandExchangeResult::IdentityCollision)mLastTxDutyDenied=false;
    if(iEntry.sensorSubscriptionToken)finishSolarSensor(iEntry,iResult);
    if(iEntry.command==IoHomeCommand::Discover2ERequest&&iEntry.destNodeId==mVerification.node) {
        auto &v=mVerification;
        if(v.result!=IoHomeVerificationEvidence::Result::Authenticated&&v.result!=IoHomeVerificationEvidence::Result::DutyDenied&&v.result!=IoHomeVerificationEvidence::Result::CcaDenied&&v.result!=IoHomeVerificationEvidence::Result::Collision) {
            v.result=twoWayIdentityCollision()?IoHomeVerificationEvidence::Result::Collision:
                iResult==IoHomeCommandExchangeResult::MediaAccessFailed||iResult==IoHomeCommandExchangeResult::FailedBeforeAuthentication?IoHomeVerificationEvidence::Result::DriverError:
                (v.flags&IoHomeVerificationEvidence::ResponseSeen)?IoHomeVerificationEvidence::Result::ResponseUnverified:
                ((v.flags&(IoHomeVerificationEvidence::TxStarted|IoHomeVerificationEvidence::TxDone|IoHomeVerificationEvidence::RxReady))==(IoHomeVerificationEvidence::TxStarted|IoHomeVerificationEvidence::TxDone|IoHomeVerificationEvidence::RxReady))?IoHomeVerificationEvidence::Result::TxNoReply:IoHomeVerificationEvidence::Result::DriverError;
        }
    }
    // Local admission/driver failures are not evidence of a missing peer reply.
    // Requeue within the existing epoch without consuming moving grace/backoff.
    if(iEntry.ownedStatusPoll&&iEntry.trackedStatusPoll&&iEntry.sourceChannelIndex<IOHC_ChannelCount&&
       (iResult==IoHomeCommandExchangeResult::MediaAccessFailed||iResult==IoHomeCommandExchangeResult::FailedBeforeAuthentication)) {
        auto *ch=mModule?mModule->getChannel(iEntry.sourceChannelIndex):nullptr;
        if(ch&&ch->isPaired()&&ch->getNodeId()==iEntry.destNodeId&&ch->statusPollEpoch()==iEntry.statusPollEpoch&&
           ch->productContextRevision()==iEntry.productContextRevision&&!std::memcmp(ch->getEncryptionKey(),iEntry.managementKey,16))
            ch->onStatusPollDeferred(statusPollRetryAfterMs(),mLastTxDutyDenied||iResult==IoHomeCommandExchangeResult::MediaAccessFailed);
    }
    if (iEntry.command == IoHomeCommand::Execute) logAttemptCounters("MoveDiagCounters",mExchangeDiagnostics.counters);
    finishAtlanticProbe(iEntry,iResult);
    finishHeating(iEntry,iResult);
    finishAtlanticRegisterRead(iEntry,iResult);
    finishLimitation(iEntry,iResult);
    finishRainOverride(iEntry, iResult);
    finishAutomationPriorityPoll(iEntry, iResult);
    finishFavorite(iEntry,iResult);
    if(iEntry.batteryDiagnostic) {
        const auto state=iResult==IoHomeCommandExchangeResult::Completed?IoHomeBatteryDiagnostic::State::Complete:
            mLastTxDutyDenied?IoHomeBatteryDiagnostic::State::DutyBlocked:
            iResult==IoHomeCommandExchangeResult::ExplicitlyRejected?IoHomeBatteryDiagnostic::State::Unsupported:
            iResult==IoHomeCommandExchangeResult::SessionExhausted||iResult==IoHomeCommandExchangeResult::Unknown?IoHomeBatteryDiagnostic::State::Timeout:
            IoHomeBatteryDiagnostic::State::Failed;
        if(!iEntry.objectReadToken||state!=IoHomeBatteryDiagnostic::State::Complete)observeBatteryDiagnostic(iEntry,state);
    }
    if(iResult==IoHomeCommandExchangeResult::ExplicitlyRejected||iResult==IoHomeCommandExchangeResult::FailedBeforeAuthentication||
       iResult==IoHomeCommandExchangeResult::MediaAccessFailed) {
        auto *channel=channelForQueueEntry(iEntry);
        if(channel&&channelIndexFor(channel)<16&&iEntry.command==IoHomeCommand::Execute)
            mRainStates[channelIndexFor(channel)].predictionValid=false;
    }
    if (iResult == IoHomeCommandExchangeResult::FailedBeforeAuthentication &&
        iEntry.hadAuthenticatedAccept)
    {
        // A later local failure cannot erase evidence that an earlier copy was
        // authenticated by the actuator.
        iResult = IoHomeCommandExchangeResult::AuthenticatedUnconfirmed;
    }
    if(iEntry.keyPrimitiveToken && iEntry.keyPrimitiveToken==mGetKeyOfNode.token && iResult!=IoHomeCommandExchangeResult::Completed) {
        if(mGetKeyOfNode.stage==GetKeyStage::Waiting)mGetKeyOfNode.stage=GetKeyStage::Failed;
        if(mGetKeyOfNode.authentication==GetKeyAuthentication::Pending)mGetKeyOfNode.authentication=GetKeyAuthentication::Failed;
    }
    if(iEntry.objectReadToken==mObjectReadToken&&iEntry.objectReadToken&&iResult!=IoHomeCommandExchangeResult::Completed)
        mObjectRead.fail();
    const IoHomeRadioHealth lOutcomeHealth = radioHealth();
    const char *lFailure = iResult == IoHomeCommandExchangeResult::IdentityCollision ? "identity_collision" :
        iResult != IoHomeCommandExchangeResult::Completed && mLastTxDutyDenied ? "duty_budget_exceeded" :
        iResult == IoHomeCommandExchangeResult::MediaAccessFailed ? "media_access_failed" :
        iResult == IoHomeCommandExchangeResult::FailedBeforeAuthentication ? "local_radio_failure" :
        iResult == IoHomeCommandExchangeResult::AuthenticatedUnconfirmed ? "challenge_without_final" :
        iResult == IoHomeCommandExchangeResult::Limited ? "limited_by_device" :
        iResult == IoHomeCommandExchangeResult::ExplicitlyRejected ? "peer_rejected" :
        iResult == IoHomeCommandExchangeResult::Completed ? "none" :
        iEntry.sawUnexpectedResponse ? "no_final_unexpected_frame" :
        lOutcomeHealth.rxParseFailCount != mExchangeStartParseFailCount ||
        lOutcomeHealth.rxReadFailCount != mExchangeStartReadFailCount ||
        lOutcomeHealth.crcErrorCount != mExchangeStartCrcErrorCount ? "no_response_invalid_frame_observed" :
        iEntry.sawWrongPeer ? "no_response_wrong_peer_observed" : "no_response";
    if(auto *channel=channelForQueueEntry(iEntry))
        if(!channel->is1W()&&iEntry.command==IoHomeCommand::Execute&&iEntry.executeResent&&
           iResult==IoHomeCommandExchangeResult::AuthenticatedUnconfirmed)channel->markUnansweredExecuteResend();
    const auto *outcomeChannel=channelForQueueEntry(iEntry);
    if(!outcomeChannel||!outcomeChannel->is1W()) {
        mLastTwoWayOutcome={};mLastTwoWayOutcome.valid=true;
        mLastTwoWayOutcome.gateway=mOwnNodeId;mLastTwoWayOutcome.peer=iEntry.destNodeId;
        mLastTwoWayOutcome.command=iEntry.command;mLastTwoWayOutcome.result=iResult;
        mLastTwoWayOutcome.failureReason=lFailure;
        mLastTwoWayOutcome.transportComplete=iResult==IoHomeCommandExchangeResult::Completed||
            iResult==IoHomeCommandExchangeResult::Limited;
        mLastTwoWayOutcome.authenticatedExchange=iEntry.hadAuthenticatedAccept||(mSawChallenge&&mAuthResponseSent);
        if(iResult==IoHomeCommandExchangeResult::ExplicitlyRejected||iResult==IoHomeCommandExchangeResult::Limited)
            mLastTwoWayOutcome.deviceAccepted=Evidence::No;
    }
    if(mLastResponseTimingSample.ioAddress==iEntry.destNodeId && mLastResponseTimingSample.command==iEntry.command) {
        mLastResponseTimingSample.result=iResult;mLastResponseTimingSample.resultValid=true;
    }
    if (iResult == IoHomeCommandExchangeResult::Completed && iEntry.background &&
        iEntry.command == IoHomeCommand::Private && iEntry.param == 3) ++mRfCounters.completedStatusPolls;
    const bool terminalTimeout = iResult == IoHomeCommandExchangeResult::Unknown ||
        iResult == IoHomeCommandExchangeResult::SessionExhausted ||
        iResult == IoHomeCommandExchangeResult::AuthenticatedUnconfirmed;
    if (terminalTimeout && mAttemptTimeoutGeneration == iEntry.observationGeneration &&
        mAttemptTimeoutTrace && mAttemptTimeoutTrace >= std::max(mTwoWayTraceFirst, firstRetainedTwoWayTraceId()) &&
        twoWayTracePoint(mAttemptTimeoutTrace).id == mAttemptTimeoutTrace) {
        auto &snapshot = editTwoWayTracePoint(mAttemptTimeoutTrace);
        if (std::strcmp(snapshot.event, "damaged_first_reply")) snapshot.failureReason = lFailure;
    } else {
        recordTwoWayTrace(iResult == IoHomeCommandExchangeResult::Completed
                              ? (iEntry.background && iEntry.command == IoHomeCommand::Private && iEntry.param == 3
                                     ? "status_poll_completed" : "exchange_completed")
                              : iResult == IoHomeCommandExchangeResult::Limited ? "exchange_limited" : "exchange_failed",
                          mExchangeRequestWireLength && mExchangeRequestSessionId == mTwoWaySessionId ? mExchangeRequestFrame : mTxFrame,
                          mExchangeRequestWireLength && mExchangeRequestSessionId == mTwoWaySessionId ? mExchangeRequestWireLength : mTxLen);
        if (!(mTxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) && mTwoWayTraceCount)
            editTwoWayTracePoint(mTwoWayTraceCount).failureReason = lFailure;
    }
    IoHomecontrolChannel *lChannel = channelForQueueEntry(iEntry);
    if (lChannel && iEntry.twoWayPreamblePlan.use == TwoWayWakeBeliefUse::Applied &&
        iEntry.twoWayPreamblePlan.belief == TwoWayWakeBelief::Awake &&
        !iEntry.hadPeerResponse && !iEntry.hadAuthenticatedAccept &&
        !(iEntry.command == IoHomeCommand::Execute && iEntry.param == 0xD2) &&
        (iResult == IoHomeCommandExchangeResult::Unknown ||
         iResult == IoHomeCommandExchangeResult::SessionExhausted))
        lChannel->onUnanswered2WWake(mExchangeStartMs, iEntry.twoWayPreamblePlan.movingEvidenceGeneration);
    if (lChannel&&!iEntry.statusMpFpProbe&&!iEntry.registerReadToken)
        lChannel->onCommandExchangeResult(iEntry.command, iEntry.param, iResult,iEntry.observationGeneration);
    if (lChannel && lChannel->oneWayExteriorTiltEnabled() && iEntry.command == IoHomeCommand::Execute)
        lChannel->onOneWayTiltResult(iEntry.oneWayExteriorTilt && iResult == IoHomeCommandExchangeResult::Completed
            ? iEntry.oneWayTiltAngle : 0xFF);
    if(lChannel&&lChannel->is1W()&&iEntry.command==IoHomeCommand::Execute&&iResult==IoHomeCommandExchangeResult::Completed&&mModule) {
        auto *owner=oneWayProfileForChannel(lChannel);
        for(uint8_t i=0;i<IOHC_ChannelCount;++i)if(auto *other=mModule->getChannel(i))
            if(other!=lChannel&&other->is1W()&&oneWayProfileForChannel(other)==owner)other->onOtherOneWayCommand();
        if(owner)if(const auto *remote=mModule->remoteMap().findRemote(owner->getOneWayControllerNodeId()))
            for(uint8_t i=0;i<remote->linkCount;++i)if(auto *peer=channelForNode(remote->linkedDevices[i]))
                if(!peer->is1W()&&peer->isPaired())peer->scheduleStatusPoll(2000,true);
    }
}

void IoHomeController::recordExchangeFailure(const IoHomeQueueEntry &iEntry,
                                             bool iAuthenticatedUnconfirmed)
{
    finishLimitation(iEntry,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
    if(iEntry.objectReadToken==mObjectReadToken&&iEntry.objectReadToken)mObjectRead.fail();
    const bool lAuthenticatedUnconfirmed = iAuthenticatedUnconfirmed || iEntry.hadAuthenticatedAccept;
    IoHomecontrolChannel *lChannel = channelForQueueEntry(iEntry);
    if (lChannel&&!iEntry.statusMpFpProbe&&!iEntry.registerReadToken)
        lChannel->onExchangeTimeout(lAuthenticatedUnconfirmed);

    if (lAuthenticatedUnconfirmed)
    {
        if (mExchangeDiagnostics.unconfirmedCount != UINT16_MAX)
            ++mExchangeDiagnostics.unconfirmedCount;

        const IoHomeRadioHealth lHealth = radioHealth();
        ExchangeRadioSnapshot &lSnapshot = mExchangeDiagnostics.lastUnconfirmed;
        lSnapshot.valid = true;
        lSnapshot.nodeId = iEntry.destNodeId;
        lSnapshot.command = iEntry.command;
        lSnapshot.attempt = static_cast<uint8_t>(iEntry.retries + 1U);
        lSnapshot.sawChallenge = true;
        lSnapshot.frequencyHz = mCurrentFreqIdx < IOHC_NUM_FREQUENCIES
                                    ? IOHC_FREQUENCIES[mCurrentFreqIdx]
                                    : 0;
        lSnapshot.rxDone = lHealth.rxDoneCount > mExchangeStartRxDoneCount;
        lSnapshot.crcError = lHealth.crcErrorCount > mExchangeStartCrcErrorCount;
        lSnapshot.preambleDetected = lHealth.preambleIrqCount > mExchangeStartPreambleCount ||
                                     lHealth.preambleDetected;
        lSnapshot.syncDetected = lHealth.syncWordIrqCount > mExchangeStartSyncCount ||
                                 mRadio.isSyncDetected();
        lSnapshot.lastIrq = lHealth.lastIrqStatus;
        lSnapshot.lastLength = lHealth.lastRxLen;
        lSnapshot.rssi = lHealth.lastRssi;
        lSnapshot.preamble = preambleForQueued2WAttempt(mTxFrame, iEntry);
        lSnapshot.wakeBeliefUse = iEntry.twoWayPreamblePlan.use;
        lSnapshot.wakeBelief = iEntry.twoWayPreamblePlan.belief;
        lSnapshot.hasLastHeard = iEntry.twoWayPreamblePlan.hasLastHeard;
        lSnapshot.lastHeardAgeMs = iEntry.twoWayPreamblePlan.lastHeardAgeMs;

        logInfoP("Exchange unconfirmed: node=0x%06X cmd=0x%02X attempt=%u last_preamble=%u belief=%s freq=%lu rxDone=%u crcError=%u lastIrq=0x%04X lastLen=%u rssi=%d preambleDetected=%u syncDetected=%u",
                 lSnapshot.nodeId,
                 static_cast<unsigned>(static_cast<uint8_t>(lSnapshot.command)),
                 static_cast<unsigned>(lSnapshot.attempt),
                 static_cast<unsigned>(lSnapshot.preamble),
                 twoWayWakeBeliefName(lSnapshot.wakeBelief),
                 static_cast<unsigned long>(lSnapshot.frequencyHz),
                 lSnapshot.rxDone ? 1U : 0U,
                 lSnapshot.crcError ? 1U : 0U,
                 lSnapshot.lastIrq,
                 static_cast<unsigned>(lSnapshot.lastLength),
                 lSnapshot.rssi,
                 lSnapshot.preambleDetected ? 1U : 0U,
                 lSnapshot.syncDetected ? 1U : 0U);
        notifyCommandExchangeResult(iEntry, IoHomeCommandExchangeResult::AuthenticatedUnconfirmed);
        return;
    }

    if (mExchangeDiagnostics.timeoutCount != UINT16_MAX)
        ++mExchangeDiagnostics.timeoutCount;
    notifyCommandExchangeResult(iEntry,
        iEntry.maxAttempts>1 && (iEntry.retries+1>=iEntry.maxAttempts || uint32_t(millis()-mExchangeStartMs)>=iEntry.sessionPolicy.totalBudgetMs)
            ? IoHomeCommandExchangeResult::SessionExhausted : IoHomeCommandExchangeResult::Unknown);
}

bool IoHomeController::cancelDiscovery()
{
    invalidateImmediateReply();
    if(mState!=ControllerState::DiscoveryListening && mState!=ControllerState::DiscoverySending)return false;
    processPendingDiscoveryResponses();
    mDiscoverySession.completion=DiscoveryCompletion::Cancelled;
    mState=ControllerState::Idle;startReceive();return true;
}

bool IoHomeController::startDiscoveryFamily(IoHomeDiscoveryFamily family)
{
    if(uint8_t(family)>uint8_t(IoHomeDiscoveryFamily::PrivateSomfy) || !idleForManagedOperation() ||
       !mModule || !mModule->managementRequestsAllowed()) return false;
    startDiscovery(family==IoHomeDiscoveryFamily::ActuatorInSystem || family==IoHomeDiscoveryFamily::SensorInSystem);
    if(mState!=ControllerState::DiscoverySending)return false;
    mDiscoveryFamily=family;return true;
}

void IoHomeController::startDiscovery(bool iEncrypted)
{
    if(mAtlantic.keyProven)return; // explicit acquisition owns RF until assignment/cancel
    if(mObjectRead.active())return;
    if (mKeyExtractArmed)
        return;

    if (mNetworkScanActive)
        stopNetworkScan();
    else if (mState == ControllerState::PassiveListening)
        setPassiveMode(false);

    if (mState != ControllerState::Idle)
        return;

    if (mDiscoveryMetadataDirty)
    {
        openknx.flash.save();
        mDiscoveryMetadataDirty = false;
    }

    mPairingFreqIdx = 0;
    mDiscoveryLastTxFreqIdx = 0xFF;
    mDiscoverySweep = 0;
    mPendingDiscoveryCount = 0;
    mPendingDiscoveryHighWater = 0;
    mPendingDiscoveryOverflow = 0;
    mPendingDiscoveryOverflowReported = 0;
    mDiscoverySession={};mDiscoverySession.completion=DiscoveryCompletion::Collecting;mDiscoverySweepAccepted=0;
    mDiscoveryResponsesReceived = 0;
    mDiscoveryBroadcastsSent = 0;
    mDiscoveryDuplicates = 0;
    mDiscoveryUniqueNodes = 0;
    mDiscoveryParseFailures = 0;
    const IoHomeRadioHealth lHealth = radioHealth();
    mDiscoveryStartCrcErrors = lHealth.crcErrorCount;
    mDiscoveryStartPreambleDetections = lHealth.preambleIrqCount;
    mDiscoveryStartSyncDetections = lHealth.syncWordIrqCount;
    memset(mDiscoverySeenNodes, 0, sizeof(mDiscoverySeenNodes));
    mPairingStartTime = millis();
    mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
    resetDiscoveryTimingTrace();
    mDiscoveryFamily=iEncrypted?IoHomeDiscoveryFamily::ActuatorInSystem:IoHomeDiscoveryFamily::Actuator;
    mPrivateDiscoveryF8=false;mPrivateDiscoveryReply={};
    mDiscoverySPE = iEncrypted;
    mDiscoveryAltFrame = false;
    mState = ControllerState::DiscoverySending;
    if (mPairDiagnosticTraceEnabled)
    {
        logInfoP(iEncrypted ? "PairDiag: starting encrypted discovery broadcast"
                            : "PairDiag: starting discovery broadcast");
        tracePairDiagnosticStateChange();
    }
}

void IoHomeController::startCommandScan(uint32_t iNodeId)
{
    if(mObjectRead.active())return;
    if (mKeyExtractArmed)
        return;

    if (mState != ControllerState::Idle)
        return;

    mScanTargetNode = iNodeId;
    mScanIndex = 0;
    memset(mScanResult.bitmask, 0, sizeof(mScanResult.bitmask));
    mScanResult.targetNodeId = iNodeId;
    mScanResult.commandsScanned = IOHC_SCAN_COMMANDS_COUNT;
    mScanResult.responsesFound = 0;
    mState = ControllerState::ScanSending;
}

void IoHomeController::setPassiveMode(bool iEnabled)
{
    clearInboundStatus("mode_changed");
    if(mObjectRead.active())return;
    mPassiveMode = iEnabled;
    if (iEnabled)
    {
        mState = ControllerState::PassiveListening;
        startReceive();
    }
    else
    {
        mPassivePairNodeId = 0;
        mPassiveChallengeValid = false;
        memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));
        if (mPassiveKeySniffStatus == PassiveKeySniffStatus::Listening)
            mPassiveKeySniffStatus = PassiveKeySniffStatus::Idle;
        mState = ControllerState::Idle;
    }
}

bool IoHomeController::isPassiveMode() const
{
    return mPassiveMode;
}

bool IoHomeController::startPassiveKeySniff(uint32_t iTimeoutMs)
{
    if(mObjectRead.active())return false;
    if (mState != ControllerState::Idle && mState != ControllerState::PassiveListening)
        return false;

    clearPassiveKeyResult();
    mPassivePairNodeId = 0;
    mPassiveChallengeValid = false;
    memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));
    mPassiveKeySniffStartedAt = millis();
    mPassiveKeySniffTimeoutMs = iTimeoutMs;
    mPassiveKeySniffStatus = PassiveKeySniffStatus::Listening;
    setPassiveMode(true);
    return true;
}

void IoHomeController::stopPassiveKeySniff()
{
    if (mPassiveKeySniffStatus == PassiveKeySniffStatus::Listening ||
        mPassiveKeySniffStatus == PassiveKeySniffStatus::Timeout)
    {
        mPassiveKeySniffStatus = PassiveKeySniffStatus::Idle;
    }

    mPassivePairNodeId = 0;
    mPassiveChallengeValid = false;
    memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));

    if (mPassiveMode && !mNetworkScanActive)
        setPassiveMode(false);
}

void IoHomeController::clearPassiveKeyResult()
{
    memset(&mPassiveKeyResult, 0, sizeof(mPassiveKeyResult));
    if (mPassiveKeySniffStatus == PassiveKeySniffStatus::Captured ||
        mPassiveKeySniffStatus == PassiveKeySniffStatus::Timeout)
    {
        mPassiveKeySniffStatus = PassiveKeySniffStatus::Idle;
    }
}

IoHomeController::PassiveKeySniffStatus IoHomeController::passiveKeySniffStatus() const
{
    return mPassiveKeySniffStatus;
}

const IoHomeController::PassiveKeyResult &IoHomeController::passiveKeyResult() const
{
    return mPassiveKeyResult;
}

bool IoHomeController::startKeyExtraction(uint32_t iTimeoutMs)
{
    if(!idleForManagedOperation())return false;

    clearKeyExtractResult();
    mKeyExtractThrowawayId = generateKeyExtractNodeId();
    memset(mKeyExtractChallenge, 0, sizeof(mKeyExtractChallenge));
    memset(mKeyExtractKey, 0, sizeof(mKeyExtractKey));
    mKeyExtractCandidateHubNodeId = 0;
    mKeyExtractHubNodeId = 0;
    mKeyExtractKeyCaptured = false;
    mKeyExtractNodeVerificationSeen = false;
    mKeyExtractNodeVerificationAuthDone = false;
    mKeyExtractState = ControllerState::ExtractIdle;
    mKeyExtractArmedAt = millis();
    mKeyExtractTimeoutMs = iTimeoutMs;
    mKeyExtractGraceDeadlineMs = 0;
    mKeyExtractHoldDeadlineMs = 0;
    mKeyExtractReplyLen = 0;
    mKeyExtractReplyPhase = 0;
    mKeyExtractReplyFrequency=0xFF;mKeyExtractReplyDueMs=mKeyExtractSessionUntilMs=0;
    mKeyExtractStatus = KeyExtractStatus::Armed;
    mKeyExtractArmed = true;
    startReceive();
    logInfoP("KeyExtract: armed tempNode=0x%06X timeout=%lums",
             mKeyExtractThrowawayId, static_cast<unsigned long>(iTimeoutMs));
    return true;
}

void IoHomeController::stopKeyExtraction()
{
    mKeyExtractArmed = false;
    resetKeyExtractSessionState();
    if (mKeyExtractStatus == KeyExtractStatus::Armed)
    {
        mKeyExtractStatus = KeyExtractStatus::Idle;
    }
    startReceive();
}

void IoHomeController::clearKeyExtractResult()
{
    memset(&mKeyExtractResult, 0, sizeof(mKeyExtractResult));
    if (mKeyExtractStatus == KeyExtractStatus::Captured ||
        mKeyExtractStatus == KeyExtractStatus::Timeout)
    {
        mKeyExtractStatus = mKeyExtractArmed ? KeyExtractStatus::Armed : KeyExtractStatus::Idle;
    }
}

IoHomeController::KeyExtractStatus IoHomeController::keyExtractStatus() const
{
    return mKeyExtractStatus;
}

const IoHomeController::PassiveKeyResult &IoHomeController::keyExtractResult() const
{
    return mKeyExtractResult;
}

bool IoHomeController::isKeyExtractionActive() const
{
    return mKeyExtractArmed;
}

bool IoHomeController::keyExtractAwaitingReply() const
{
    return mKeyExtractArmed &&
           mKeyExtractState != ControllerState::ExtractIdle &&
           mKeyExtractHoldDeadlineMs != 0 &&
           static_cast<int32_t>(mKeyExtractHoldDeadlineMs - millis()) > 0;
}

uint32_t IoHomeController::keyExtractControllerNodeId() const
{
    return mKeyExtractThrowawayId;
}

uint32_t IoHomeController::keyExtractCandidateHubNodeId() const
{
    return mKeyExtractCandidateHubNodeId;
}

uint32_t IoHomeController::keyExtractHubNodeId() const
{
    return mKeyExtractHubNodeId;
}

bool IoHomeController::keyExtractKeyCaptured() const
{
    return mKeyExtractKeyCaptured;
}

bool IoHomeController::keyExtractNodeVerificationSeen() const
{
    return mKeyExtractNodeVerificationSeen;
}

bool IoHomeController::keyExtractNodeVerificationAuthDone() const
{
    return mKeyExtractNodeVerificationAuthDone;
}

ControllerState IoHomeController::keyExtractState() const
{
    return mKeyExtractState;
}

uint32_t IoHomeController::keyExtractHoldRemainingMs() const
{
    if (!keyExtractAwaitingReply())
        return 0;
    return mKeyExtractHoldDeadlineMs - millis();
}

void IoHomeController::setKeyExtractColdReplyPreamble(uint16_t iPreambleSymbols)
{
    mKeyExtractColdReplyPreambleOverride = iPreambleSymbols;
}

void IoHomeController::setKeyExtractResponsePreamble(uint16_t iPreambleSymbols)
{
    mKeyExtractResponsePreambleOverride = iPreambleSymbols;
}

uint16_t IoHomeController::keyExtractColdReplyPreambleOverride() const
{
    return mKeyExtractColdReplyPreambleOverride;
}

uint16_t IoHomeController::keyExtractResponsePreambleOverride() const
{
    return mKeyExtractResponsePreambleOverride;
}

uint16_t IoHomeController::keyExtractColdReplyPreamble() const
{
    return keyExtractReplyPreamble(true);
}

uint16_t IoHomeController::keyExtractResponsePreamble() const
{
    return keyExtractReplyPreamble(false);
}

bool IoHomeController::startOneWayKeyReceive(uint8_t iChannelIndex, uint32_t iTimeoutMs)
{
    if(mObjectRead.active())return false;
    if (mState != ControllerState::Idle && mState != ControllerState::PassiveListening)
        return false;

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(iChannelIndex) : nullptr;
    IoHomecontrolChannel *lProfile = lCh ? oneWayProfileForChannel(lCh) : nullptr;
    if (!lCh || !lCh->is1W() || !lProfile)
        return false;

    // Capturing a remote replaces the controller identity. Do not overwrite an
    // identity that is selected by another channel: cloning needs an own,
    // unshared profile.
    bool lProfileShared = lProfile != lCh;
    for (uint8_t i = 0; i < IOHC_ChannelCount; i++)
    {
        IoHomecontrolChannel *lCandidate = mModule->getChannel(i);
        if (lCandidate && lCandidate != lCh && lCandidate->is1W() &&
            oneWayProfileForChannel(lCandidate) == lProfile)
        {
            lProfileShared = true;
            break;
        }
    }
    if (lProfileShared)
    {
        mOneWayKeyReceiveCapturedNode = 0;
        mOneWayKeyReceiveStatus = OneWayKeyReceiveStatus::SharedProfile;
        const uint8_t lProfileIndex = channelIndexFor(lProfile);
        logInfoP("1W key receive: refused for ch%u because effective profile ch%u is shared; select an unshared own profile first",
                 static_cast<unsigned>(iChannelIndex + 1),
                 static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1));
        return false;
    }

    mOneWayKeyReceiveActive = true;
    mOneWayKeyReceiveChannel = iChannelIndex;
    mOneWayKeyReceiveStartedAt = millis();
    mOneWayKeyReceiveTimeoutMs = iTimeoutMs;
    mOneWayKeyReceiveCapturedNode = 0;
    mOneWayKeyReceiveStatus = OneWayKeyReceiveStatus::Listening;
    setPassiveMode(true);
    return true;
}

void IoHomeController::stopOneWayKeyReceive()
{
    if (!mOneWayKeyReceiveActive)
        return;

    mOneWayKeyReceiveActive = false;
    mOneWayKeyReceiveChannel = 0xFF;
    if (mOneWayKeyReceiveStatus == OneWayKeyReceiveStatus::Listening)
        mOneWayKeyReceiveStatus = OneWayKeyReceiveStatus::Idle;

    if (mPassiveMode && !mNetworkScanActive)
        setPassiveMode(false);
}

IoHomeController::OneWayKeyReceiveStatus IoHomeController::oneWayKeyReceiveStatus() const
{
    return mOneWayKeyReceiveStatus;
}

uint32_t IoHomeController::oneWayKeyReceiveCapturedNode() const
{
    return mOneWayKeyReceiveCapturedNode;
}

void IoHomeController::handleOneWayKeyReceiveFrame()
{
    // Incoming SendKey1W (0x30) carries the originating remote's serial/wrapped
    // controller signing key. It is wrapped with the public transfer key using
    // the independently received source NID as IV:
    //   data = serial/wrappedControllerKey[16] + manufacturer + 0x01 + sequence[2].
    // Do not derive the NID from the last three bytes of the 16-byte field.
    if ((mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) == 0 ||
        mRxFrame.commandId != IoHomeCommand::SendKey1W ||
        mRxFrame.dataLen != 20 || mRxFrame.data[17] != 0x01)
        return;

    const uint32_t lRemoteId = mRxFrame.getSrcNodeId() & 0x00FFFFFF;
    if (getAddressClass(lRemoteId) != IoHomeAddressClass::Unicast)
        return;

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mOneWayKeyReceiveChannel) : nullptr;
    IoHomecontrolChannel *lProfile = lCh ? oneWayProfileForChannel(lCh) : nullptr;
    if (!lCh || !lProfile)
    {
        stopOneWayKeyReceive();
        return;
    }

    const uint8_t lRemoteAddr[3] = {
        static_cast<uint8_t>((lRemoteId >> 16) & 0xFF),
        static_cast<uint8_t>((lRemoteId >> 8) & 0xFF),
        static_cast<uint8_t>(lRemoteId & 0xFF)};

    uint8_t lKey[16];
    if (!IoHomeCrypto::decrypt1WKey(mRxFrame.data, IOHC_TRANSFER_KEY, lRemoteAddr, lKey))
        return;

    const uint8_t lManufacturer = mRxFrame.data[16];
    const uint16_t lSequence = static_cast<uint16_t>((static_cast<uint16_t>(mRxFrame.data[18]) << 8) | mRxFrame.data[19]);
    if (mRxFrame.hasTrailerMac)
    {
        uint8_t lTranscript[17] = {static_cast<uint8_t>(IoHomeCommand::SendKey1W)};
        memcpy(lTranscript + 1, mRxFrame.data, 16);
        if (!IoHomeCrypto::verifyHmac1W(lTranscript, sizeof(lTranscript), lSequence,
                                        mRxFrame.trailerMac, lKey))
        {
            mOneWayKeyReceiveStatus = OneWayKeyReceiveStatus::TrailerMacInvalid;
            logInfoP("1W key receive: rejected SendKey1W trailer MAC from 0x%06X", lRemoteId);
            return;
        }
    }

    // Clone the originating remote's identity + key into the channel profile so
    // the module transmits as a true copy that the actuator already trusts.
    lProfile->setOneWayControllerNodeId(lRemoteId);
    lProfile->setOneWayControllerKey(lKey);
    lProfile->setOneWayControllerManufacturer(lManufacturer);
    lProfile->setSequence1W(lSequence);
    // Persist a future high-water mark before this identity can send. The next
    // command uses sequence + 1 and remains safe across a restart.
    lProfile->setReservedSequence1W(static_cast<uint16_t>(lSequence + IOHC_1W_SEQUENCE_RESERVE_WINDOW));
    lCh->setEncryptionKey(lKey);
    openknx.flash.save(true); // identity change is rare & critical: bypass write throttle

    mOneWayKeyReceiveCapturedNode = lRemoteId;
    mOneWayKeyReceiveStatus = mRxFrame.hasTrailerMac ? OneWayKeyReceiveStatus::CapturedTrailerMacVerified
                                                      : OneWayKeyReceiveStatus::Captured;
    logInfoP("1W key receive: cloned remote=0x%06X key=set mfg=0x%02X seq=0x%04X reserved=0x%04X trailer-mac=%s into channel %u",
             lRemoteId, static_cast<unsigned>(lManufacturer), static_cast<unsigned>(lSequence),
             static_cast<unsigned>(lProfile->getReservedSequence1W()),
             mRxFrame.hasTrailerMac ? "verified" : "absent",
             static_cast<unsigned>(mOneWayKeyReceiveChannel + 1));

    stopOneWayKeyReceive();
}

void IoHomeController::setGatewayMode(bool iEnabled)
{
    if(mObjectRead.active())return;
    mGatewayMode = iEnabled;
    resetGatewaySessionState();

    if (iEnabled && mState == ControllerState::Idle)
        startReceive();
}

bool IoHomeController::isGatewayMode() const
{
    return mGatewayMode;
}

void IoHomeController::setGatewayNodeId(uint32_t iNodeId)
{
    mGatewayNodeId = iNodeId & 0x00FFFFFF;
}

uint32_t IoHomeController::getGatewayNodeId() const
{
    return mGatewayNodeId;
}

void IoHomeController::setGatewayKey(const uint8_t *iKey)
{
    if (iKey != nullptr)
        memcpy(mGatewayKey, iKey, sizeof(mGatewayKey));
}

const uint8_t *IoHomeController::getGatewayKey() const
{
    return mGatewayKey;
}

uint8_t IoHomeController::getGatewayPairedDeviceCount() const
{
    return mGatewayDeviceCount;
}

uint32_t IoHomeController::getGatewayPairedNodeId(uint8_t iIndex) const
{
    if (iIndex >= mGatewayDeviceCount || iIndex >= kMaxGatewayPairedDevices)
        return 0;
    return mGatewayPairedNodeIds[iIndex];
}

void IoHomeController::clearGatewayPairedDevices()
{
    memset(mGatewayPairedNodeIds, 0, sizeof(mGatewayPairedNodeIds));
    mGatewayDeviceCount = 0;
    resetGatewaySessionState();
}

void IoHomeController::setPairDiagnosticTraceEnabled(bool iEnabled)
{
    mPairDiagnosticTraceEnabled = iEnabled;
    mLastPairDiagnosticTraceState = mState;
}

bool IoHomeController::isPairDiagnosticTraceEnabled() const
{
    return mPairDiagnosticTraceEnabled;
}

bool IoHomeController::setDiagnostic2WFrameVersion(uint8_t iVersion)
{
    if (iVersion != 0 && iVersion != 3) return false;
    mDiagnostic2WFrameVersion = iVersion;
    return true;
}

void IoHomeController::setDiagnostic2WPowerClass(TwoWayPowerClass iPowerClass)
{
    mDiagnostic2WPowerClass = iPowerClass <= TwoWayPowerClass::LowPower
                                  ? iPowerClass
                                  : TwoWayPowerClass::Automatic;
}

TwoWayPowerClass IoHomeController::diagnostic2WPowerClass() const
{
    return mDiagnostic2WPowerClass;
}

bool IoHomeController::setDiagnostic2WStartPreamble(uint16_t iPreambleSymbols)
{
    if (iPreambleSymbols > max2WPreamble())
    {
        logErrorP("Invalid 2W START preamble=%u; maximum=%u", iPreambleSymbols, max2WPreamble());
        return false;
    }
    mDiagnostic2WStartPreamble = iPreambleSymbols; // zero restores automatic
    return true;
}

bool IoHomeController::setOneWayWakeMs(uint16_t milliseconds)
{
    if (!idleForManagedOperation() || (milliseconds && (milliseconds < 300 || milliseconds > 1000)))
        return false;
    const auto preamble = ioHomePreambleBytesForMs(milliseconds);
    if (preamble > mRadio.maxPreambleLength())
        return false;
    mOneWayWakePreamble = static_cast<uint16_t>(preamble);
    if (mOneWayWakeMs != milliseconds) mSomfyWakeWarningLogged = false;
    mOneWayWakeMs = milliseconds;
    return true;
}

bool IoHomeController::setLowPower2WWakePreamble(uint16_t iPreambleBytes)
{
    if (iPreambleBytes == 0 || iPreambleBytes > max2WPreamble())
    {
        logErrorP("Invalid low-power wake preamble=%u; expected 1..%u", iPreambleBytes, max2WPreamble());
        return false;
    }
    mLowPower2WWakePreamble = iPreambleBytes;
    return true;
}

uint16_t IoHomeController::diagnostic2WStartPreamble() const
{
    return mDiagnostic2WStartPreamble;
}

void IoHomeController::setDiagnostic2WWakeBelief(bool iEnabled)
{
    mDiagnostic2WWakeBelief = iEnabled;
}

bool IoHomeController::diagnostic2WWakeBelief() const
{
    return mDiagnostic2WWakeBelief;
}

void IoHomeController::setDiagnosticDiscoverySettings(const TwoWayDiscoverySettings &iSettings)
{
    mDiagnosticDiscoverySettings = iSettings;
}

const TwoWayDiscoverySettings &IoHomeController::diagnosticDiscoverySettings() const
{
    return mDiagnosticDiscoverySettings;
}

bool IoHomeController::setDiagnosticDiscoveryListenMs(uint16_t iMilliseconds)
{
    if ((iMilliseconds && iMilliseconds < 100) || iMilliseconds > 20000 ||
        mState == ControllerState::DiscoverySending ||
        mState == ControllerState::DiscoveryListening)
        return false;
    mDiagnosticDiscoveryListenMs = iMilliseconds;
    return true;
}

uint16_t IoHomeController::diagnosticDiscoveryListenMs() const
{
    return mDiagnosticDiscoveryListenMs ? mDiagnosticDiscoveryListenMs : mDiscoveryBudgetMs;
}

void IoHomeController::setRxScanEnabled(bool iEnabled)
{
    mRxScanEnabled = iEnabled;
    if (iEnabled)
        mRxScanLastSwitch = micros();
}

bool IoHomeController::isRxScanEnabled() const
{
    return mRxScanEnabled;
}

uint8_t IoHomeController::lastResponseFreqIdx() const
{
    return mLastResponseFreqIdx;
}

// --- Command scan results ---

const IoHomeController::IoHomeCommandScanResult *
IoHomeController::commandScanResults() const
{
    return &mScanResult;
}

bool IoHomeController::commandHasResponse(uint8_t iCmdIndex) const
{
    if (iCmdIndex >= IOHC_SCAN_COMMANDS_COUNT)
        return false;
    uint8_t byteIdx = iCmdIndex / 8;
    uint8_t bitIdx = iCmdIndex % 8;
    return (mScanResult.bitmask[byteIdx] >> bitIdx) & 0x01;
}

bool IoHomeController::commandSupported(uint8_t iCmdCode) const
{
    uint8_t byteIdx = iCmdCode / 8;
    uint8_t bitIdx = iCmdCode % 8;
    if (byteIdx >= 32)
        return false;
    return (mScanResult.bitmask[byteIdx] >> bitIdx) & 0x01;
}

void IoHomeController::recordCommandScanResponse(uint8_t iCmdIndex)
{
    if (iCmdIndex >= IOHC_SCAN_COMMANDS_COUNT)
        return;
    uint8_t byteIdx = iCmdIndex / 8;
    uint8_t bitIdx = iCmdIndex % 8;
    uint8_t lBit = (mScanResult.bitmask[byteIdx] >> bitIdx) & 0x01;
    mScanResult.bitmask[byteIdx] |= (1 << bitIdx);
    if (!lBit)
        mScanResult.responsesFound++;
}

void IoHomeController::logCommandScanResults() const
{
    if (mScanResult.commandsScanned == 0)
        return;

    logInfoP("Command scan results for 0x%06X:", mScanResult.targetNodeId);
    logInfoP("  Commands: %u/%u responded", mScanResult.responsesFound, mScanResult.commandsScanned);
    logInfoP("  Supported commands:");

    for (uint8_t i = 0; i < mScanResult.commandsScanned; i++)
    {
        if (commandHasResponse(i))
        {
            uint8_t cmd = IOHC_SCAN_COMMANDS[i];
            logInfoP("    0x%02X (%s)", cmd, commandName(static_cast<IoHomeCommand>(cmd)));
        }
    }
}

// --- Network scan ---

void IoHomeController::startNetworkScan()
{
    if(mObjectRead.active())return;
    if (mKeyExtractArmed)
        return;

    mNetworkScanActive = true;
    mRxScanEnabled = true;
    setPassiveMode(true);
}

void IoHomeController::stopNetworkScan()
{
    mNetworkScanActive = false;
    setPassiveMode(false);
}

bool IoHomeController::isNetworkScanActive() const
{
    return mNetworkScanActive;
}

const IoHomeController::IoHomeScanEntry *IoHomeController::scanBuffer() const
{
    return mScanBuffer;
}

uint8_t IoHomeController::scanBufferHead() const
{
    return mScanBufferHead;
}

const IoHomeController::IoHomeNodeStats *IoHomeController::nodeStats() const
{
    return mNodeStats;
}

const IoHomeProtocolIdentity *IoHomeController::protocolIdentityForIoAddress(
    uint32_t iIoAddress) const
{
    iIoAddress &= 0x00FFFFFF;
    for (uint8_t i = 0; i < kMaxTrackedNodes; i++)
    {
        if (mNodeStats[i].active && mNodeStats[i].nodeId == iIoAddress &&
            mNodeStats[i].protocolIdentity.valid)
            return &mNodeStats[i].protocolIdentity;
    }
    return nullptr;
}

IoHomeController::IoHomeNodeStats *IoHomeController::findOrAddNodeStats(
    uint32_t iNodeId)
{
    iNodeId &= 0x00FFFFFF;
    if (iNodeId == 0)
        return nullptr;

    IoHomeNodeStats *lFreeSlot = nullptr;
    for (uint8_t i = 0; i < kMaxTrackedNodes; i++)
    {
        if (mNodeStats[i].active && mNodeStats[i].nodeId == iNodeId)
            return &mNodeStats[i];
        if (!mNodeStats[i].active && !lFreeSlot)
            lFreeSlot = &mNodeStats[i];
    }

    if (lFreeSlot)
    {
        *lFreeSlot = IoHomeNodeStats{};
        lFreeSlot->active = true;
        lFreeSlot->nodeId = iNodeId;
    }
    return lFreeSlot;
}

void IoHomeController::rememberProtocolIdentity(
    uint32_t iNodeId, const IoHomeProtocolIdentity &iMetadata)
{
    if (!iMetadata.valid)
        return;

    IoHomeNodeStats *lStats = findOrAddNodeStats(iNodeId);
    if (lStats)
    {
        IoHomeProtocolIdentity lIncoming = iMetadata;
        lIncoming.ioAddress = iNodeId & 0x00FFFFFF;
        if (!ioHomeShouldAcceptProtocolIdentity(lStats->protocolIdentity, lIncoming))
            return;
        const IoHomeNodeClass lPreviousClass =
            lStats->protocolIdentity.nodeClass;
        if(ioHomeProductSemanticIdentityChanged(lStats->protocolIdentity,lIncoming))lStats->beaconMarkerKnown=false;
        lStats->protocolIdentity = lIncoming;
        if (lStats->protocolIdentity.nodeClass == IoHomeNodeClass::Unknown)
            lStats->protocolIdentity.nodeClass = lPreviousClass;
    }
}

void IoHomeController::recordScanFrame(const IoHomeFrame &iFrame, const uint8_t *iRaw, uint8_t iRawLen, int16_t iRssi, uint8_t iFreqIdx)
{
    if (iRawLen > IOHC_FRAME_BUFFER_SIZE)
        iRawLen = IOHC_FRAME_BUFFER_SIZE;
    IoHomeScanEntry &lEntry = mScanBuffer[mScanBufferHead];
    lEntry.timestamp = millis();
    lEntry.frame = iFrame;
    memset(lEntry.raw, 0, sizeof(lEntry.raw));
    if (iRaw != nullptr && iRawLen > 0)
    {
        const uint8_t lStoredLen = ioHomeCommandCarriesLogSensitiveKeyMaterial(iFrame.commandId)
                                       ? static_cast<uint8_t>(iRawLen < IOHC_FRAME_MIN_SIZE ? iRawLen : IOHC_FRAME_MIN_SIZE)
                                       : iRawLen;
        memcpy(lEntry.raw, iRaw, lStoredLen);
    }
    if (ioHomeCommandCarriesLogSensitiveKeyMaterial(iFrame.commandId))
    {
        memset(lEntry.frame.data, 0, sizeof(lEntry.frame.data));
        memset(lEntry.frame.hmac, 0, sizeof(lEntry.frame.hmac));
        memset(lEntry.frame.trailerMac, 0, sizeof(lEntry.frame.trailerMac));
    }
    lEntry.rawLen = iRawLen;
    lEntry.rssi = iRssi;
    lEntry.freqIdx = iFreqIdx;
    lEntry.valid = true;
    mScanBufferHead = (mScanBufferHead + 1) % kScanBufferSize;

    // Live traces retain header metadata, but key-bearing payloads are masked.
    const uint32_t lFreqHz = (iFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[iFreqIdx] : 0;
    const std::string lHex = ioHomeFrameHexForLog(iRaw, iRawLen);
    logInfoP("Scan rx: cmd=%s(0x%02X) src=0x%06X dst=0x%06X freq=%u %luHz rssi=%d len=%u hex=%s",
             commandName(iFrame.commandId), static_cast<unsigned>(iFrame.commandId),
             iFrame.getSrcNodeId(), iFrame.getDestNodeId(),
             static_cast<unsigned>(iFreqIdx), static_cast<unsigned long>(lFreqHz),
             iRssi, static_cast<unsigned>(iRawLen), lHex.c_str());
}

void IoHomeController::updateNodeStats(uint32_t iNodeId, int16_t iRssi, IoHomeCommand iCmd)
{
    IoHomeNodeStats *lStats = findOrAddNodeStats(iNodeId);
    if (lStats)
    {
        if (lStats->packetCount != UINT16_MAX)
            ++lStats->packetCount;
        lStats->lastRssi = iRssi;
        lStats->lastCommand = iCmd;
    }
    // If full, drop the new entry (graceful degradation)
}

const char *IoHomeController::commandName(IoHomeCommand iCmd)
{
    switch (iCmd)
    {
    case IoHomeCommand::Execute:
        return "Execute";
    case IoHomeCommand::ActivateMode:
        return "ActivateMode";
    case IoHomeCommand::DirectCommand:
        return "DirectCommand";
    case IoHomeCommand::Private:
        return "Private";
    case IoHomeCommand::PrivateResponse:
        return "PrivateResponse";
    case IoHomeCommand::SetStoredPosition:
        return "SetStoredPosition";
    case IoHomeCommand::Private2:
        return "Private2";
    case IoHomeCommand::Private2Response:
        return "Private2Response";
    case IoHomeCommand::LimitationStatusRequest: return "LimitationStatusRequest";
    case IoHomeCommand::PriorityLevelRequest:
        return "PriorityLevelRequest";
    case IoHomeCommand::PriorityLevelResponse:
        return "PriorityLevelResponse";
    case IoHomeCommand::WritePrivate:
        return "WritePrivate";
    case IoHomeCommand::WritePrivateResponse:
        return "WritePrivateResponse";
    case IoHomeCommand::Identify:
        return "Identify";
    case IoHomeCommand::DiscoverRequest:
        return "DiscoverRequest";
    case IoHomeCommand::DiscoverResponse:
        return "DiscoverResponse";
    case IoHomeCommand::DiscoverSPERequest:
        return "DiscoverSPERequest";
    case IoHomeCommand::DiscoverSPEResponse:
        return "DiscoverSPEResponse";
    case IoHomeCommand::Confirmation:
        return "Confirmation";
    case IoHomeCommand::ConfirmationACK:
        return "ConfirmationACK";
    case IoHomeCommand::Discover2ERequest:
        return "Discover2ERequest";
    case IoHomeCommand::Discover2EResponse:
        return "Discover2EResponse";
    case IoHomeCommand::SendKey1W:
        return "SendKey1W";
    case IoHomeCommand::KeyInitTransfer:
        return "KeyInitTransfer";
    case IoHomeCommand::KeyTransfer:
        return "KeyTransfer";
    case IoHomeCommand::KeyTransferConfirmation:
        return "KeyTransferConfirmation";
    case IoHomeCommand::SensorEventDelegationRequest: return "SensorEventDelegationRequest";
    case IoHomeCommand::SensorEventDelegationResponse: return "SensorEventDelegationResponse";
    case IoHomeCommand::NodeVerifyRequest:
        return "NodeVerifyRequest";
    case IoHomeCommand::NodeVerifyResponse:
        return "NodeVerifyResponse";
    case IoHomeCommand::LaunchKeyTransfer:
        return "LaunchKeyTransfer";
    case IoHomeCommand::RemoveController:
        return "RemoveController";
    case IoHomeCommand::ChallengeRequest:
        return "ChallengeRequest";
    case IoHomeCommand::ChallengeResponse:
        return "ChallengeResponse";
    case IoHomeCommand::Unknown46Request:return "ObjectReadOpen";
    case IoHomeCommand::Unknown46Response:return "ObjectReadOpenResponse";
    case IoHomeCommand::Unknown4ARequest:return "ObjectContinuation";
    case IoHomeCommand::Unknown4AResponse:return "ObjectContinuationResponse";
    case IoHomeCommand::GetName:
        return "GetName";
    case IoHomeCommand::GetNameResponse:
        return "GetNameResponse";
    case IoHomeCommand::SetName:
        return "SetName";
    case IoHomeCommand::SetNameResponse:
        return "SetNameResponse";
    case IoHomeCommand::GetGeneralInfo1:
        return "GetGeneralInfo1";
    case IoHomeCommand::GetGeneralInfo1Response:
        return "GetGeneralInfo1Response";
    case IoHomeCommand::GetGeneralInfo2:
        return "GetGeneralInfo2";
    case IoHomeCommand::GetGeneralInfo2Response:
        return "GetGeneralInfo2Response";
    case IoHomeCommand::GetGeneralInfo3:
        return "GetGeneralInfo3";
    case IoHomeCommand::GetGeneralInfo3Response:
        return "GetGeneralInfo3Response";
    case IoHomeCommand::SetConfig1:
        return "SetConfig1";
    case IoHomeCommand::SetConfig1Response:
        return "SetConfig1Response";
    case IoHomeCommand::StatusUpdate:
        return "StatusUpdate";
    case IoHomeCommand::StatusUpdateResponse:
        return "StatusUpdateResponse";
    case IoHomeCommand::Unknown86:
        return "UNKNOWN_86";
    case IoHomeCommand::ObservedF0:
        return "OBSERVED_F0";
    case IoHomeCommand::ObservedF1:
        return "OBSERVED_F1";
    case IoHomeCommand::ObservedF2:
        return "OBSERVED_F2";
    case IoHomeCommand::ObservedF3:
        return "OBSERVED_F3";
    case IoHomeCommand::DiscoverSensorRequest:return "DiscoverSensorRequest";
    case IoHomeCommand::DiscoverSensorResponse:return "DiscoverSensorResponse";
    case IoHomeCommand::DiscoverSensorInSystemRequest:return "DiscoverSensorInSystemRequest";
    case IoHomeCommand::DiscoverSensorInSystemResponse:return "DiscoverSensorInSystemResponse";
    case IoHomeCommand::ErrorResponse:
        return "ErrorResponse";
    default:
        return "Unknown";
    }
}

const char *IoHomeController::pairing1WModeName(Pairing1WMode iMode)
{
    switch (iMode)
    {
    case Pairing1WMode::AnnounceOnly:
        return "announce-only";
    case Pairing1WMode::AddOnly:
        return "add-only";
    case Pairing1WMode::Remove:
        return "remove";
    case Pairing1WMode::RemoveAdd:
        return "remove-add";
    case Pairing1WMode::AnnounceAdd:
    default:
        return "announce-add";
    }
}

const char *IoHomeController::stateName(ControllerState iState)
{
    switch (iState)
    {
    case ControllerState::Idle:
        return "Idle";
    case ControllerState::TxPending:
        return "TxPending";
    case ControllerState::TxInProgress:
        return "TxInProgress";
    case ControllerState::Tx1WRepeat:
        return "Tx1WRepeat";
    case ControllerState::WaitResponse:
        return "WaitResponse";
    case ControllerState::ProcessResponse:
        return "ProcessResponse";
    case ControllerState::AtlanticRollCallWait: return "AtlanticRollCallWait";
    case ControllerState::PairSendDiscovery:
        return "PairSendDiscovery";
    case ControllerState::PairWaitDiscoveryResponse:
        return "PairWaitDiscoveryResponse";
    case ControllerState::PairSendDiscoveryConfirmation:
        return "PairSendDiscoveryConfirmation";
    case ControllerState::PairWaitDiscoveryConfirmationAck:
        return "PairWaitDiscoveryConfirmationAck";
    case ControllerState::PairWaitKeyInitDelay:
        return "PairWaitKeyInitDelay";
    case ControllerState::PairSendLaunchKeyTransfer:
        return "PairSendLaunchKeyTransfer";
    case ControllerState::PairWaitLaunchKeyTransfer:
        return "PairWaitLaunchKeyTransfer";
    case ControllerState::PairSendPullKeyChallenge:
        return "PairSendPullKeyChallenge";
    case ControllerState::PairWaitPullKeyChallengeResponse:
        return "PairWaitPullKeyChallengeResponse";
    case ControllerState::PairSend1WAnnounce:
        return "PairSend1WAnnounce";
    case ControllerState::PairWait1WAnnounce:
        return "PairWait1WAnnounce";
    case ControllerState::PairSend1WRemove:
        return "PairSend1WRemove";
    case ControllerState::PairWait1WRemove:
        return "PairWait1WRemove";
    case ControllerState::PairSend1WKeyTransfer:
        return "PairSend1WKeyTransfer";
    case ControllerState::PairWait1WKeyTransfer:
        return "PairWait1WKeyTransfer";
    case ControllerState::PairSend1WFinalizerStop:
        return "PairSend1WFinalizerStop";
    case ControllerState::PairWait1WFinalizerStop:
        return "PairWait1WFinalizerStop";
    case ControllerState::PairWait1WFinalizerGap:
        return "PairWait1WFinalizerGap";
    case ControllerState::PairSend1WFinalizerDown:
        return "PairSend1WFinalizerDown";
    case ControllerState::PairWait1WFinalizerDown:
        return "PairWait1WFinalizerDown";
    case ControllerState::PairSendKeyInit:
        return "PairSendKeyInit";
    case ControllerState::PairWaitDeviceChallenge:
        return "PairWaitDeviceChallenge";
    case ControllerState::PairSendKeyTransfer:
        return "PairSendKeyTransfer";
    case ControllerState::PairSendKeyTransferAuthResponse:
        return "PairSendKeyTransferAuthResponse";
    case ControllerState::PairWaitKeyTransferConfirmation:
        return "PairWaitKeyTransferConfirmation";
    case ControllerState::PairSendKeyRecoveryRead: return "PairSendKeyRecoveryRead";
    case ControllerState::PairWaitKeyRecoveryRead: return "PairWaitKeyRecoveryRead";
    case ControllerState::PairSendKeyRecoveryAuth: return "PairSendKeyRecoveryAuth";
    case ControllerState::PairWaitKeyRecoveryFinal: return "PairWaitKeyRecoveryFinal";
    case ControllerState::PairSendEnrichment:
        return "PairSendEnrichment";
    case ControllerState::PairWaitEnrichment:
        return "PairWaitEnrichment";
    case ControllerState::PairSendSetConfig1:
        return "PairSendSetConfig1";
    case ControllerState::PairWaitSetConfig1Response:
        return "PairWaitSetConfig1Response";
    case ControllerState::PairSendSetConfig1AuthResponse:
        return "PairSendSetConfig1AuthResponse";
    case ControllerState::PairWaitSetConfig1FinalResponse:
        return "PairWaitSetConfig1FinalResponse";
    case ControllerState::PairComplete:
        return "PairComplete";
    case ControllerState::PairFailed:
        return "PairFailed";
    case ControllerState::GatewayIdle:
        return "GatewayIdle";
    case ControllerState::GatewayWaitDiscoveryResponse:
        return "GatewayWaitDiscoveryResponse";
    case ControllerState::GatewayWaitKeyTransfer:
        return "GatewayWaitKeyTransfer";
    case ControllerState::GatewayWaitChallenge:
        return "GatewayWaitChallenge";
    case ControllerState::AuthSendChallenge:
        return "AuthSendChallenge";
    case ControllerState::AuthWaitResponse:
        return "AuthWaitResponse";
    case ControllerState::StatusAckSend:
        return "StatusAckSend";
    case ControllerState::StatusAckTxWait:
        return "StatusAckTxWait";
    case ControllerState::DiscoverySending:
        return "DiscoverySending";
    case ControllerState::DiscoveryListening:
        return "DiscoveryListening";
    case ControllerState::ScanSending:
        return "ScanSending";
    case ControllerState::ScanWaitResponse:
        return "ScanWaitResponse";
    case ControllerState::PassiveListening:
        return "PassiveListening";
    case ControllerState::ExtractIdle:
        return "ExtractIdle";
    case ControllerState::ExtractSentDiscoverResp:
        return "ExtractSentDiscoverResp";
    case ControllerState::ExtractSentConfirmAck:
        return "ExtractSentConfirmAck";
    case ControllerState::ExtractSentChallenge:
        return "ExtractSentChallenge";
    case ControllerState::Extracted:
        return "Extracted";
    case ControllerState::ExtractSentNodeVerifyResp:
        return "ExtractSentNodeVerifyResp";
    default:
        return "Unknown";
    }
}

bool IoHomeController::isPairDiagnosticState(ControllerState iState) const
{
    return (iState >= ControllerState::PairSendDiscovery && iState <= ControllerState::PairFailed) ||
           iState == ControllerState::DiscoverySending ||
           iState == ControllerState::DiscoveryListening;
}

void IoHomeController::tracePairDiagnosticFrame(const char *iPrefix, const IoHomeFrame &iFrame, uint8_t iFreqIdx, int16_t iRssi) const
{
    if (!mPairDiagnosticTraceEnabled)
        return;

    const uint32_t lFreqHz = (iFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[iFreqIdx] : 0;
    logInfoP("PairDiag: %s cmd=%s(0x%02X) src=0x%06X dst=0x%06X freq=%u %luHz rssi=%d len=%u hmac=%d",
             iPrefix,
             commandName(iFrame.commandId),
             static_cast<unsigned>(iFrame.commandId),
             iFrame.getSrcNodeId(),
             iFrame.getDestNodeId(),
             iFreqIdx,
             static_cast<unsigned long>(lFreqHz),
             iRssi,
             iFrame.dataLen,
             iFrame.hasHmac ? 1 : 0);

    if (strcmp(iPrefix, "rx") == 0 &&
        (mState == ControllerState::DiscoveryListening ||
         iFrame.commandId == IoHomeCommand::DiscoverResponse ||
         iFrame.commandId == IoHomeCommand::DiscoverSPEResponse))
        tracePairDiagnosticDiscoveryInterpretation(iFrame, iFreqIdx);
}

void IoHomeController::tracePairDiagnosticDiscoveryInterpretation(const IoHomeFrame &iFrame, uint8_t iFreqIdx) const
{
    const uint32_t lFreqHz = (iFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[iFreqIdx] : 0;

    switch (iFrame.commandId)
    {
    case IoHomeCommand::DiscoverResponse:
    case IoHomeCommand::DiscoverSPEResponse:
    {
        const IoHomeProtocolIdentity lMetadata =
            decodeProtocolIdentity(iFrame.data, iFrame.dataLen);
        const std::string lRaw = hexDump(iFrame.data, iFrame.dataLen);
        if (lMetadata.valid)
        {
            logInfoP("PairDiag: discovery ioAddress=%06X class=%s ioBackboneAddress=%s profile=%u subProfile=%u combined=0x%04X manufacturerId=%s(0x%02X) full=%s raw=%s",
                     iFrame.getSrcNodeId(),
                     ioHomeNodeClassName(lMetadata.nodeClass),
                     lMetadata.hasIoBackboneAddress ? "present" : "n/a",
                     static_cast<unsigned>(lMetadata.profile),
                     static_cast<unsigned>(lMetadata.subProfile),
                     static_cast<unsigned>(lMetadata.nodeTypeSubType),
                     ioHomeManufacturerName(lMetadata.manufacturerId),
                     static_cast<unsigned>(lMetadata.manufacturerId),
                     lMetadata.fullMetadata ? "yes" : "no", lRaw.c_str());
            if (lMetadata.hasIoBackboneAddress)
                logInfoP("PairDiag: discovery ioBackboneAddress value=%06X", lMetadata.ioBackboneAddress);
            if (lMetadata.hasMib)
                logInfoP("PairDiag: discovery MIB=0x%02X bits[1:0] powerSaveMode=%u(%s) bit2 ioMembershipFlag=%u bit3 rfSupportInNode=%u bit4=%u[unknown] bit5=%u[provisional SyncCtrlGrp candidate] bits[7:6] responseTimeClass=%u KLFHint=%ums VelocetHint=%us captureUnitConfirmed=%u",
                         static_cast<unsigned>(lMetadata.multiInfoByte),
                         static_cast<unsigned>(lMetadata.powerSaveModeRaw),
                         ioHomePowerModeName(lMetadata.powerSaveMode),
                         lMetadata.ioMembershipFlag ? 1U : 0U,
                         lMetadata.rfSupportInNode ? 1U : 0U,
                         (lMetadata.multiInfoByte & IOHC_DISCOVERY_UNKNOWN_BIT4_MASK) ? 1U : 0U,
                         lMetadata.syncControlGroupCandidate ? 1U : 0U,
                         static_cast<unsigned>(lMetadata.responseTimeClass),
                         static_cast<unsigned>(lMetadata.klfTurnaroundHintMs),
                         static_cast<unsigned>(lMetadata.klfTurnaroundHintMs),
                         lMetadata.responseTimeUnitConfirmed ? 1U : 0U);
            if (lMetadata.hasDiscoveryTimestamp)
                logInfoP("PairDiag: discovery timestamp: 0x%04X",
                         static_cast<unsigned>(lMetadata.discoveryTimestamp));
        }
        else
        {
            logInfoP("PairDiag: discovery metadata Node: %06X incomplete len=%u Raw: %s",
                     iFrame.getSrcNodeId(), static_cast<unsigned>(iFrame.dataLen),
                     lRaw.c_str());
        }
        break;
    }

    case IoHomeCommand::Discover2ERequest:
        logInfoP("PairDiag: discovery note 1W learn request src=0x%06X dst=0x%06X freq=%u %luHz",
                 iFrame.getSrcNodeId(),
                 iFrame.getDestNodeId(),
                 static_cast<unsigned>(iFreqIdx),
                 static_cast<unsigned long>(lFreqHz));
        break;

    case IoHomeCommand::RemoveController:
        logInfoP("PairDiag: discovery note 1W controller reset/removal src=0x%06X dst=0x%06X freq=%u %luHz",
                 iFrame.getSrcNodeId(),
                 iFrame.getDestNodeId(),
                 static_cast<unsigned>(iFreqIdx),
                 static_cast<unsigned long>(lFreqHz));
        break;

    case IoHomeCommand::SendKey1W:
        logInfoP("PairDiag: discovery note 1W key transfer already in progress src=0x%06X dst=0x%06X freq=%u %luHz",
                 iFrame.getSrcNodeId(),
                 iFrame.getDestNodeId(),
                 static_cast<unsigned>(iFreqIdx),
                 static_cast<unsigned long>(lFreqHz));
        break;

    default:
        break;
    }
}

void IoHomeController::tracePairDiagnosticStateChange()
{
    if (!mPairDiagnosticTraceEnabled || mState == mLastPairDiagnosticTraceState)
        return;

    const bool lRelevant = isPairDiagnosticState(mState) || isPairDiagnosticState(mLastPairDiagnosticTraceState);
    const ControllerState lPrevState = mLastPairDiagnosticTraceState;
    mLastPairDiagnosticTraceState = mState;
    if (!lRelevant)
        return;

    const uint8_t lTxFreqIdx = mDiscoveryLastTxFreqIdx < IOHC_NUM_FREQUENCIES
                                   ? mDiscoveryLastTxFreqIdx
                                   : (mDiscoverySPE ? speDiscoveryFrequencyIndex(mPairingFreqIdx) : mPairingFreqIdx);
    const uint32_t lTxFreqHz = lTxFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lTxFreqIdx] : 0;
    const uint32_t lRxFreqHz = mCurrentFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0;
    const unsigned long lElapsedMs = static_cast<unsigned long>(
        isPairDiagnosticState(mState) && mPairingStartTime != 0 ? (millis() - mPairingStartTime) : 0UL);

    logInfoP("PairDiag: state %s -> %s ch=%u node=0x%06X orderIndex=%u txFreqIdx=%u txFreq=%luHz rxFreqIdx=%u rxFreq=%luHz lastRespFreq=%u elapsed=%lums spe=%d rxScan=%d",
             stateName(lPrevState),
             stateName(mState),
             static_cast<unsigned>(mPairingChannel + 1),
             mDiscoveredNodeId,
             static_cast<unsigned>(mPairingFreqIdx),
             static_cast<unsigned>(lTxFreqIdx),
             static_cast<unsigned long>(lTxFreqHz),
             static_cast<unsigned>(mCurrentFreqIdx),
             static_cast<unsigned long>(lRxFreqHz),
             static_cast<unsigned>(mLastResponseFreqIdx),
             lElapsedMs,
             mDiscoverySPE ? 1 : 0,
             mRxScanEnabled ? 1 : 0);
    tracePairDiagnosticCompactPair();
}

void IoHomeController::tracePairDiagnosticCompactPair() const
{
    if (!mPairDiagnosticTraceEnabled)
        return;

    const uint8_t lTxFreqIdx = mDiscoveryLastTxFreqIdx < IOHC_NUM_FREQUENCIES
                                   ? mDiscoveryLastTxFreqIdx
                                   : (mDiscoverySPE ? speDiscoveryFrequencyIndex(mPairingFreqIdx) : mPairingFreqIdx);
    const uint32_t lPairFreqHz = lTxFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lTxFreqIdx] : 0;
    logInfoP("pair: mode=%s state=%s ch=%u freq=%lu node=0x%06X cmd=0x%02X",
             pairingModeName(mPairing2WMode, mState),
             stateName(mState),
             static_cast<unsigned>(mPairingChannel + 1),
             static_cast<unsigned long>(lPairFreqHz),
             mDiscoveredNodeId,
             static_cast<unsigned>(static_cast<uint8_t>(mTxFrame.commandId)));
}

void IoHomeController::tracePairDiagnosticCompactRx(const IoHomeRadioHealth &iHealth) const
{
    if (!mPairDiagnosticTraceEnabled)
        return;

    logInfoP("rx: dio0=%lu irqPoll=%lu overrun=%lu fifoEmpty=%lu parseFail=%lu crcFail=%lu lastLen=%u",
             static_cast<unsigned long>(iHealth.irqCount),
             static_cast<unsigned long>(iHealth.irqPollHitCount),
             static_cast<unsigned long>(iHealth.rxFifoOverrunCount),
             static_cast<unsigned long>(iHealth.rxFifoEmptyCount),
             static_cast<unsigned long>(iHealth.rxParseFailCount),
             static_cast<unsigned long>(iHealth.crcErrorCount),
             static_cast<unsigned>(iHealth.lastRxLen));
}

void IoHomeController::tracePairDiagnosticTx2W(const IoHomeFrame &iFrame, uint16_t iPreambleSymbols) const
{
    if (!mPairDiagnosticTraceEnabled || ((iFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) != 0))
        return;

    const uint32_t lFreqHz = (mCurrentFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0;
    logInfoP("tx2w: ch=%u freq=%lu cmd=0x%02X preamble=%u start=%u ack=%u lp=%u",
             static_cast<unsigned>(iohcChannelNumberForFrequency(lFreqHz)),
             static_cast<unsigned long>(lFreqHz),
             static_cast<unsigned>(static_cast<uint8_t>(iFrame.commandId)),
             static_cast<unsigned>(iPreambleSymbols),
             (iFrame.ctrlByte0 & IOHC_CTRL0_START) ? 1U : 0U,
             (iFrame.ctrlByte1 & IOHC_CTRL1_ACK) ? 1U : 0U,
             (iFrame.ctrlByte1 & IOHC_CTRL1_LOW_POWER) ? 1U : 0U);
}

void IoHomeController::trace1WRepeatPlan(const char *iContext,
                                         OneWayPowerClass iPowerClass,
                                         uint8_t iManufacturer) const
{
    if (!mPairDiagnosticTraceEnabled)
        return;

    const OneWayCopyShape lFirst = oneWayCopyShape(iPowerClass, iManufacturer, 0, mOneWayWakePreamble);
    const OneWayCopyShape lRepeat = oneWayCopyShape(iPowerClass, iManufacturer, 1, mOneWayWakePreamble);
    logInfoP("1w repeat: ctx=%s power=%s total=%u gap=%ums firstPre=%u firstLp=%u repeatPre=%u repeatLp=%u",
             iContext ? iContext : "1w",
             oneWayPowerClassName(iPowerClass),
             static_cast<unsigned>(IOHC_1W_REPEAT_COUNT + 1U),
             static_cast<unsigned>(IOHC_1W_REPEAT_INTERVAL_MS),
             static_cast<unsigned>(lFirst.preamble), lFirst.lowPower ? 1U : 0U,
             static_cast<unsigned>(lRepeat.preamble), lRepeat.lowPower ? 1U : 0U);
}

bool IoHomeController::createAndTraceHmac1W(const uint8_t *iTranscript, uint8_t iTranscriptLen,
                                            uint16_t iSequenceNum, const uint8_t iControllerKey[16],
                                            uint8_t oHmac[IOHC_HMAC_SIZE]) const
{
    uint8_t lIv[16];
    if (!IoHomeCrypto::createHmac1WWithIv(iTranscript, iTranscriptLen,
                                          iSequenceNum, iControllerKey,
                                          lIv, oHmac))
    {
        return false;
    }

    if (mPairDiagnosticTraceEnabled && iTranscript && iTranscriptLen > 0)
    {
        const std::string lTranscriptHex = hexDump(iTranscript, iTranscriptLen);
        const std::string lIvHex = hexDump(lIv, sizeof(lIv));
        const std::string lHmacHex = hexDump(oHmac, IOHC_HMAC_SIZE);
        logInfoP("1w crypto: cmd=0x%02X transcript=%s seq=0x%04X iv=%s hmac=%s",
                 static_cast<unsigned>(iTranscript[0]),
                 lTranscriptHex.c_str(),
                 static_cast<unsigned>(iSequenceNum),
                 lIvHex.c_str(),
                 lHmacHex.c_str());
    }

    return true;
}

RadioError IoHomeController::configureNormal2WTxRadio(uint16_t iPreambleSymbols)
{
    const uint32_t lTxFreq = pairingDirectedTxFrequency();
    return configureTxRadio(iPreambleSymbols, &lTxFreq);
}

bool IoHomeController::setDiagnosticScanCadenceMs(uint8_t ms)
{
    return setDiagnosticScanCadenceUs(uint32_t(ms)*1000U);
}

bool IoHomeController::setDiagnosticScanCadenceUs(uint32_t us)
{
    if(us<2700||us>20000||!idleForManagedOperation())return false;
    mRxScanIntervalUs=us;mRxScanCadenceOverride=true;mRxScanMeasurements={};return true;
}

void IoHomeController::serviceBackgroundRxScan()
{
    if (!mRxScanEnabled || mRadio.state() != RadioState::Receiving)
        return;

    const uint32_t lNow = micros();
    const uint32_t dwell=!mRxScanCadenceOverride&&mState==ControllerState::DiscoveryListening ?
        (kIsSX1262Radio?IOHC_RX_SCAN_INTERVAL_US_SX1262:IOHC_RX_SCAN_INTERVAL_US_SX1276):mRxScanIntervalUs;
    if (lNow - mRxScanLastSwitch < dwell)
        return;

    // Do not hop channels while a frame is arriving on the current frequency:
    // a detected preamble or matched sync word means a packet is in flight and
    // switching now would truncate it. Stay put until reception completes.
    if (holdIdleReceiveActivity(lNow,mRadio.isPreambleDetected(),mRadio.isSyncDetected()))
    {
        if(mRadio.isSyncDetected())++mRxScanMeasurements.syncHolds;else ++mRxScanMeasurements.preambleHolds;
        if (mState == ControllerState::DiscoveryListening)
        {
            if (mRadio.isSyncDetected())
            {
                ++mDiscoveryTimingTrace.syncHolds;
                if (mDiscoveryTimingTrace.firstSyncUs == 0)
                    mDiscoveryTimingTrace.firstSyncUs = lNow;
            }
            else
            {
                ++mDiscoveryTimingTrace.preambleHolds;
                if (mDiscoveryTimingTrace.firstPreambleUs == 0)
                    mDiscoveryTimingTrace.firstPreambleUs = lNow;
            }
        }
        return;
    }

    const uint8_t lNextFreqIdx = (mCurrentFreqIdx + 1) % IOHC_NUM_FREQUENCIES;
    const uint32_t retuneStart=micros();
    if (mRadio.setFrequency(IOHC_FREQUENCIES[lNextFreqIdx]) == RadioError::None)
    {
        mCurrentFreqIdx = lNextFreqIdx;
        if (startReceive() == RadioError::None)
        {
            mRxScanLastSwitch = lNow;++mRxScanMeasurements.retunes;
            mRxScanMeasurements.maxRetuneUs=std::max(mRxScanMeasurements.maxRetuneUs,uint32_t(micros()-retuneStart));
            if (mState == ControllerState::DiscoveryListening)
                ++mDiscoveryTimingTrace.rotations;
        } else ++mRxScanMeasurements.retuneFailures;
    } else ++mRxScanMeasurements.retuneFailures;
}

void IoHomeController::serviceBroadcastResponseScan(uint8_t iRequestFrequencyIndex,
                                                     TwoWayDiscoveryListenChannels iListenChannels)
{
    if (!mRxScanEnabled || mRadio.state() != RadioState::Receiving ||
        iRequestFrequencyIndex >= IOHC_NUM_FREQUENCIES)
        return;

    const uint32_t lNow = micros();
    const bool avoidRecent=iListenChannels!=TwoWayDiscoveryListenChannels::All;
    const bool lOnRecentRequestChannel = avoidRecent && mCurrentFreqIdx==iRequestFrequencyIndex &&
        mRadioDiversity.recent(iRequestFrequencyIndex,millis());
    const uint32_t dwell=mRxScanCadenceOverride?mRxScanIntervalUs:
        (kIsSX1262Radio?IOHC_RX_SCAN_INTERVAL_US_SX1262:IOHC_RX_SCAN_INTERVAL_US_SX1276);
    if (!lOnRecentRequestChannel && lNow - mRxScanLastSwitch < dwell)
        return;

    // Never retune during demodulation. Recent activity is a short-lived
    // diversity preference, not permanent request-channel exclusion. Normal
    // background scanning keeps all three channels eligible.
    if (holdIdleReceiveActivity(lNow,mRadio.isPreambleDetected(),mRadio.isSyncDetected()))
    {
        if(mRadio.isSyncDetected())++mRxScanMeasurements.syncHolds;else ++mRxScanMeasurements.preambleHolds;
        if (mRadio.isSyncDetected())
        {
            ++mDiscoveryTimingTrace.syncHolds;
            if (mDiscoveryTimingTrace.firstSyncUs == 0)
                mDiscoveryTimingTrace.firstSyncUs = lNow;
        }
        else
        {
            ++mDiscoveryTimingTrace.preambleHolds;
            if (mDiscoveryTimingTrace.firstPreambleUs == 0)
                mDiscoveryTimingTrace.firstPreambleUs = lNow;
        }
        return;
    }

    const uint8_t lNextFreqIdx=avoidRecent?mRadioDiversity.alternate(mCurrentFreqIdx,millis()):
        (mCurrentFreqIdx+1)%IOHC_NUM_FREQUENCIES;

    const uint32_t retuneStart=micros();
    if (mRadio.setFrequency(IOHC_FREQUENCIES[lNextFreqIdx]) == RadioError::None)
    {
        mCurrentFreqIdx = lNextFreqIdx;
        if (startReceive() == RadioError::None)
        {
            mRxScanLastSwitch = lNow;++mRxScanMeasurements.retunes;
            mRxScanMeasurements.maxRetuneUs=std::max(mRxScanMeasurements.maxRetuneUs,uint32_t(micros()-retuneStart));
            ++mDiscoveryTimingTrace.rotations;
        } else ++mRxScanMeasurements.retuneFailures;
    } else ++mRxScanMeasurements.retuneFailures;
}

void IoHomeController::logPairDiagnosticStatus() const
{
    const uint8_t lTxFreqIdx = mDiscoveryLastTxFreqIdx < IOHC_NUM_FREQUENCIES
                                   ? mDiscoveryLastTxFreqIdx
                                   : (mDiscoverySPE ? speDiscoveryFrequencyIndex(mPairingFreqIdx) : mPairingFreqIdx);
    const uint32_t lPairFreqHz = lTxFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lTxFreqIdx] : 0;
    const uint32_t lCurrentFreqHz = (mCurrentFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0;
    const unsigned long lElapsedMs = static_cast<unsigned long>(
        (isPairDiagnosticState(mState) && mPairingStartTime != 0) ? (millis() - mPairingStartTime) : 0UL);
    const IoHomeRadioHealth lHealth = radioHealth();

    if(atlanticPullOffered(mPairingChannel))logInfoP("Pairing: Atlantic pairing node %06X; offer iohc%02u pair2w-exp pull-atlantic %06X; explicit empty-channel selection required",mAtlanticPullOffer.node,mPairingChannel+1,mAtlanticPullOffer.node);
    logInfoP("PairDiag: pull_result=%s key_recovery=%s recovery_reads=%u", pullKeyResultName(mPairingTelemetry.pullResult),
             keyRecoveryResultName(mPairingTelemetry.keyRecovery),mPairingTelemetry.keyRecoveryReads);
    logInfoP("PairDiag: trace=%s state=%s ch=%u node=0x%06X orderIndex=%u txFreqIdx=%u txFreq=%luHz rxFreqIdx=%u rxFreq=%luHz lastRespFreq=%u elapsed=%lums spe=%d passive=%d rxScan=%d",
             mPairDiagnosticTraceEnabled ? "on" : "off",
             stateName(mState),
             static_cast<unsigned>(mPairingChannel + 1),
             mDiscoveredNodeId,
             static_cast<unsigned>(mPairingFreqIdx),
             static_cast<unsigned>(lTxFreqIdx),
             static_cast<unsigned long>(lPairFreqHz),
             static_cast<unsigned>(mCurrentFreqIdx),
             static_cast<unsigned long>(lCurrentFreqHz),
             static_cast<unsigned>(mLastResponseFreqIdx),
             lElapsedMs,
             mDiscoverySPE ? 1 : 0,
             mPassiveMode ? 1 : 0,
             mRxScanEnabled ? 1 : 0);
    logInfoP("PairDiag: discovery broadcasts=%lu responses=%lu unique=%lu duplicate=%lu pendingHigh=%u pendingOverflow=%lu parseFail=%lu crcFail=%lu preambleNoPacket=%lu syncNoPacket=%lu",
             static_cast<unsigned long>(mDiscoveryBroadcastsSent),
             static_cast<unsigned long>(mDiscoveryResponsesReceived),
             static_cast<unsigned long>(mDiscoveryUniqueNodes),
             static_cast<unsigned long>(mDiscoveryDuplicates),
             static_cast<unsigned>(mPendingDiscoveryHighWater),
             static_cast<unsigned long>(mPendingDiscoveryOverflow),
             static_cast<unsigned long>(mDiscoveryParseFailures),
             static_cast<unsigned long>(lHealth.crcErrorCount - mDiscoveryStartCrcErrors),
             static_cast<unsigned long>(lHealth.preambleIrqCount - mDiscoveryStartPreambleDetections > mDiscoveryResponsesReceived
                                            ? lHealth.preambleIrqCount - mDiscoveryStartPreambleDetections - mDiscoveryResponsesReceived : 0),
             static_cast<unsigned long>(lHealth.syncWordIrqCount - mDiscoveryStartSyncDetections > mDiscoveryResponsesReceived
                                            ? lHealth.syncWordIrqCount - mDiscoveryStartSyncDetections - mDiscoveryResponsesReceived : 0));
    logInfoP("PairDiag: outcome=%s diagnostic=%s optionalConfig=%u telemetryPeer=0x%06X lastRx=0x%02X rejected=%u keyAttempts=%u",
             pairingOutcomeName(mPairingTelemetry.outcome),
             pairingOutcomeName(mPairingTelemetry.diagnostic),
             static_cast<unsigned>(mPairingTelemetry.optionalConfig),
             mPairingTelemetry.peerNodeId,
             static_cast<unsigned>(mPairingTelemetry.lastReceivedCommand),
             static_cast<unsigned>(mPairingTelemetry.rejectedFrames),
             static_cast<unsigned>(mPairingTelemetry.keyExchangeAttempts));
    if (mPairProtocolIdentity.valid)
    {
        const std::string lRaw = hexDump(mPairProtocolIdentity.rawData,
                                         mPairProtocolIdentity.rawDataLen);
        logInfoP("PairDiag: discovery ioAddress=%06X class=%s ioBackboneAddress=%s profile=%u subProfile=%u combined=0x%04X manufacturerId=%s(0x%02X) source=%s raw=%s",
                 mDiscoveredNodeId,
                 ioHomeNodeClassName(mPairProtocolIdentity.nodeClass),
                 mPairProtocolIdentity.hasIoBackboneAddress ? "present" : "n/a",
                 static_cast<unsigned>(mPairProtocolIdentity.profile),
                 static_cast<unsigned>(mPairProtocolIdentity.subProfile),
                 static_cast<unsigned>(mPairProtocolIdentity.nodeTypeSubType),
                 ioHomeManufacturerName(mPairProtocolIdentity.manufacturerId),
                 static_cast<unsigned>(mPairProtocolIdentity.manufacturerId),
                 ioHomeMetadataSourceName(mPairProtocolIdentity.metadataSource),
                 lRaw.c_str());
        if (mPairProtocolIdentity.hasIoBackboneAddress)
            logInfoP("PairDiag: discovery ioBackboneAddress value=%06X",
                     mPairProtocolIdentity.ioBackboneAddress);
        if (mPairProtocolIdentity.hasMib)
            logInfoP("PairDiag: discovery MIB=0x%02X bits[1:0] powerSaveMode=%u(%s) bit2 ioMembershipFlag=%u bit3 rfSupportInNode=%u bit4=%u[unknown] bit5=%u[provisional SyncCtrlGrp candidate] bits[7:6] responseTimeClass=%u KLFHint=%ums VelocetHint=%us captureUnitConfirmed=%u",
                     static_cast<unsigned>(mPairProtocolIdentity.multiInfoByte),
                     static_cast<unsigned>(mPairProtocolIdentity.powerSaveModeRaw),
                     ioHomePowerModeName(mPairProtocolIdentity.powerSaveMode),
                     mPairProtocolIdentity.ioMembershipFlag ? 1U : 0U,
                     mPairProtocolIdentity.rfSupportInNode ? 1U : 0U,
                     (mPairProtocolIdentity.multiInfoByte & IOHC_DISCOVERY_UNKNOWN_BIT4_MASK) ? 1U : 0U,
                     mPairProtocolIdentity.syncControlGroupCandidate ? 1U : 0U,
                     static_cast<unsigned>(mPairProtocolIdentity.responseTimeClass),
                     static_cast<unsigned>(mPairProtocolIdentity.klfTurnaroundHintMs),
                     static_cast<unsigned>(mPairProtocolIdentity.klfTurnaroundHintMs),
                     mPairProtocolIdentity.responseTimeUnitConfirmed ? 1U : 0U);
        if (mPairProtocolIdentity.hasDiscoveryTimestamp)
            logInfoP("PairDiag: discovery timestamp: 0x%04X",
                     static_cast<unsigned>(mPairProtocolIdentity.discoveryTimestamp));
    }
    logInfoP("PairDiag: 1W mode=%s profile=%s addDestination=%u/%u finalizer=%s traceEntries=%u",
             pairing1WModeName(mPairing1WMode),
             pairing1WProfile().name,
             static_cast<unsigned>(mPairing1WAddDestinationIndex + 1U),
             static_cast<unsigned>(pairing1WAddDestinationCount()),
             oneWayEnrollmentFinalizerName(mPairing1WFinalizer),
             static_cast<unsigned>(mOneWayEnrollmentTraceCount));
    for (uint8_t i = 0; i < mOneWayEnrollmentTraceCount; ++i)
    {
        const OneWayEnrollmentTraceEntry &lEntry = mOneWayEnrollmentTrace[i];
        logInfoP("PairDiag: 1W trace[%u] phase=%s seq=%u src=0x%06X dst=0x%06X at=%lums tx=%s",
                 static_cast<unsigned>(i), oneWayEnrollPhaseName(lEntry.phase),
                 static_cast<unsigned>(lEntry.sequence), lEntry.source, lEntry.destination,
                 static_cast<unsigned long>(lEntry.elapsedMs),
                 lEntry.txSuccess ? "success" : "failure");
    }
    logInfoP("PairDiag: radio init=%d radioState=%d lastRssi=%d queue=%u duty=%u busyTO=%d irq=0x%04X txS=%lu txD=%lu rxS=%lu crc=%lu timeout=%lu",
             lHealth.initialized ? 1 : 0,
             static_cast<int>(lHealth.radioState),
             lHealth.lastRssi,
             lHealth.queueDepth,
             lHealth.dutyPermille,
             lHealth.busyTimedOut ? 1 : 0,
             lHealth.lastIrqStatus,
             static_cast<unsigned long>(lHealth.txStartCount),
             static_cast<unsigned long>(lHealth.txDoneCount),
             static_cast<unsigned long>(lHealth.rxStartCount),
             static_cast<unsigned long>(lHealth.crcErrorCount),
             static_cast<unsigned long>(lHealth.timeoutCount));
    tracePairDiagnosticCompactPair();
    tracePairDiagnosticCompactRx(lHealth);
}

void IoHomeController::resetDiscoveryTimingTrace()
{
    memset(&mDiscoveryTimingTrace, 0, sizeof(mDiscoveryTimingTrace));
    mDiscoveryTimingTrace.parseBefore=mRxParseFailCount;mDiscoveryTimingTrace.retunesBefore=mRxScanMeasurements.retunes;mDiscoveryTimingTrace.overflowBefore=mPendingDiscoveryOverflow;
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    mDiscoveryTimingTrace.crcBefore=mRadio.rxCrcFailCount();
#else
    mDiscoveryTimingTrace.crcBefore=mRadio.crcErrorCount();
#endif
}

void IoHomeController::enqueueDiscoveryResponse()
{
    const uint32_t lStartedUs = micros();
    if (mRxFrame.getDestNodeId() != mOwnNodeId ||
        getAddressClass(mRxFrame.getSrcNodeId()) != IoHomeAddressClass::Unicast)
        return;

    ++mDiscoveryResponsesReceived;
    if (!mDiscoveryTimingTrace.packets) mDiscoveryTimingTrace.firstPacketUs=lStartedUs;
    ++mDiscoveryTimingTrace.packets;
    mDiscoveryTimingTrace.lastPacketUs = lStartedUs;
    // Duplicate responses must not consume slots needed by distinct devices.
    // Keep the fuller payload, or the latest one when both are equally full.
    for (uint8_t i = 0; i < mPendingDiscoveryCount; ++i)
    {
        PendingDiscoveryResponse &lPending = mPendingDiscovery[i];
        if (lPending.source != mRxFrame.getSrcNodeId() ||
            lPending.frame.commandId != mRxFrame.commandId)
            continue;
        ++mDiscoveryDuplicates;++mDiscoverySession.duplicates;
        if (mRxFrame.dataLen >= lPending.frame.dataLen)
        {
            lPending.frame = mRxFrame;
            lPending.frequencyIndex = mCurrentFreqIdx;
            lPending.rssi = mRadio.lastRssi();
            lPending.receivedAtUs = lStartedUs;
            lPending.rawLength = mRxRawLen;
            memcpy(lPending.raw, mRxBuffer, mRxRawLen);
        }
        const uint32_t lElapsedUs = micros() - lStartedUs;
        if (lElapsedUs > mDiscoveryTimingTrace.maxRxHotPathUs)
            mDiscoveryTimingTrace.maxRxHotPathUs = lElapsedUs;
        return;
    }
    if (mPendingDiscoveryCount >= kPendingDiscoveryCapacity)
    {
        ++mPendingDiscoveryOverflow;
        const uint32_t lElapsedUs = micros() - lStartedUs;
        if (lElapsedUs > mDiscoveryTimingTrace.maxRxHotPathUs)
            mDiscoveryTimingTrace.maxRxHotPathUs = lElapsedUs;
        return;
    }

    PendingDiscoveryResponse &lPending = mPendingDiscovery[mPendingDiscoveryCount++];
    lPending.frame = mRxFrame;
    lPending.source = mRxFrame.getSrcNodeId();
    lPending.destination = mRxFrame.getDestNodeId();
    lPending.frequencyIndex = mCurrentFreqIdx;
    lPending.rssi = mRadio.lastRssi();
    lPending.receivedAtUs = lStartedUs;
    lPending.rawLength = mRxRawLen;
    memcpy(lPending.raw, mRxBuffer, mRxRawLen);
    if (mPendingDiscoveryCount > mPendingDiscoveryHighWater)
        mPendingDiscoveryHighWater = mPendingDiscoveryCount;
    const uint32_t lElapsedUs = micros() - lStartedUs;
    if (lElapsedUs > mDiscoveryTimingTrace.maxRxHotPathUs)
        mDiscoveryTimingTrace.maxRxHotPathUs = lElapsedUs;
}

void IoHomeController::processPendingDiscoveryResponses()
{
    if (mPendingDiscoveryOverflow > mPendingDiscoveryOverflowReported)
    {
        logInfoP("WARNING: discovery RX queue overflow; result may be incomplete (dropped=%lu)",
                 static_cast<unsigned long>(mPendingDiscoveryOverflow));
        mPendingDiscoveryOverflowReported = mPendingDiscoveryOverflow;
    }
    for (uint8_t i = 0; i < mPendingDiscoveryCount; ++i)
    {
        const PendingDiscoveryResponse &lPending = mPendingDiscovery[i];
        const uint32_t lStartedUs = micros();
        if(mDiscoveryFamily==IoHomeDiscoveryFamily::PrivateSomfy && lPending.frame.commandId==IoHomeCommand::WritePrivateResponse) {
            ++mDiscoverySession.accepted;++mDiscoverySweepAccepted;
            mPrivateDiscoveryReply.valid=true;mPrivateDiscoveryReply.node=lPending.source;
            mPrivateDiscoveryReply.selector=mPrivateDiscoveryF8?0xF8:0xF6;
            mPrivateDiscoveryReply.length=lPending.frame.dataLen;
            std::memcpy(mPrivateDiscoveryReply.data,lPending.frame.data,lPending.frame.dataLen);
            // Only the producer/response bridge is recovered here. Preserve the
            // body raw; do not treat unknown private fields as an identity.
            recordScanFrame(lPending.frame,lPending.raw,lPending.rawLength,lPending.rssi,lPending.frequencyIndex);
            continue;
        }
        IoHomeProtocolIdentity lMetadata;
        const bool pairingRemote=lPending.frame.commandId==IoHomeCommand::DiscoverResponse &&
            IoHomeHeating::pairingNode(decodeAcceptedDiscoveryIdentity(lPending.frame.data,lPending.frame.dataLen));
        const bool accepted=captureProtocolIdentity(pairingRemote || (mModule && mModule->diagnosticScanActive())?nullptr:channelForNode(lPending.source), lPending.frame,
                                "roll-call discovery", &lMetadata,
                                lPending.frequencyIndex, lPending.rssi);
        if(accepted) {
            if(lPending.frame.commandId==IoHomeCommand::DiscoverResponse && IoHomeHeating::pairingNode(lMetadata))
                offerAtlanticPull(lPending.source);
            ++mDiscoverySession.accepted;++mDiscoverySweepAccepted;
            bool seen=false;for(uint32_t node:mDiscoverySeenNodes)if(node==lPending.source){seen=true;break;}
            if(seen){++mDiscoveryDuplicates;++mDiscoverySession.duplicates;}
            else if(mDiscoveryUniqueNodes<kPendingDiscoveryCapacity)mDiscoverySeenNodes[mDiscoveryUniqueNodes++]=lPending.source;
        } else {++mDiscoveryParseFailures;++mDiscoverySession.malformed;}
        if (mModule && accepted)
        {
            mModule->onDiscoveryResponse(lPending.frame, lMetadata);
            mModule->remoteMap().observeAddress(lPending.source);
        }
        recordScanFrame(lPending.frame, lPending.raw, lPending.rawLength,
                        lPending.rssi, lPending.frequencyIndex);
        updateNodeStats(lPending.source, lPending.rssi, lPending.frame.commandId);
        logInfoP("Discovery: %s from 0x%06X rxFreqIdx=%u rxFreqHz=%lu rssi=%ddBm responseDeltaUs=%lu",
                 commandName(lPending.frame.commandId), lPending.source,
                 static_cast<unsigned>(lPending.frequencyIndex),
                 static_cast<unsigned long>(lPending.frequencyIndex < IOHC_NUM_FREQUENCIES
                                                ? IOHC_FREQUENCIES[lPending.frequencyIndex] : 0),
                 lPending.rssi,
                 static_cast<unsigned long>(mDiscoveryTimingTrace.txDoneUs != 0
                                                ? lPending.receivedAtUs - mDiscoveryTimingTrace.txDoneUs : 0));
        const uint32_t lProcessingUs = micros() - lStartedUs;
        if (lProcessingUs > mDiscoveryTimingTrace.maxProcessingUs)
            mDiscoveryTimingTrace.maxProcessingUs = lProcessingUs;
    }
    mPendingDiscoveryCount = 0;
}

void IoHomeController::recordTwoWayTrace(const char *event,const IoHomeFrame &frame,uint8_t wireLength)
{
    if(frame.ctrlByte0&IOHC_CTRL0_MODE_1W)return;
    if(!std::strcmp(event,"tx_started")||!std::strcmp(event,"tx_done_observed")||!std::strcmp(event,"rx_ready")||
       !std::strcmp(event,"rx_correlated")||!std::strcmp(event,"exchange_completed")||!std::strcmp(event,"exchange_failed")||!std::strcmp(event,"response_timeout")){
        mLastManagedRfMs=millis();mManagedRfObserved=true;
    }
    auto &p=editTwoWayTracePoint(++mTwoWayTraceCount);p={};
    p.id=mTwoWayTraceCount;p.event=event;
    p.trustedStatus=!std::strcmp(event,"status_local_correlated")||!std::strcmp(event,"status_inbound_authenticated");
    p.authenticatedStatus=p.trustedStatus&&(mInboundVerified||(mSawChallenge&&mAuthResponseSent));
    p.statusLayoutKnown=mStatusAttribution.valid&&mStatusAttribution.timeMs==millis()&&mStatusAttribution.transportSrc==frame.getSrcNodeId()&&mStatusAttribution.transportDst==frame.getDestNodeId()&&mStatusAttribution.layoutKnown;
    p.eventType=!std::strcmp(event,"tx_started")?"attempt_started":
        !std::strcmp(event,"response_timeout")?"response_timeout":
        !std::strcmp(event,"rx_correlated")?"response_received":
        (!std::strcmp(event,"exchange_completed")||!std::strcmp(event,"exchange_failed")||!std::strcmp(event,"status_poll_completed"))?"exchange_result":
        !std::strcmp(event,"tx_timeout")?"attempt_finished":"observation";
    p.attemptFinished=!std::strcmp(event,"response_timeout")||!std::strcmp(event,"tx_timeout")||
        (!std::strcmp(event,"rx_correlated")&&frame.commandId!=IoHomeCommand::ChallengeRequest);
    p.requestSnapshot=!std::strcmp(event,"exchange_completed")||!std::strcmp(event,"exchange_failed")||!std::strcmp(event,"status_poll_completed");
    const bool rxEvent=!std::strncmp(event,"rx_",3)||!std::strncmp(event,"status_",7);
    p.associated=!rxEvent || !std::strcmp(event,"rx_ready") || !std::strcmp(event,"rx_correlated") || p.trustedStatus;
    if (!std::strcmp(event,"tx_rejected")) p.associated=false;
    if (p.requestSnapshot && (!mExchangeRequestWireLength || mExchangeRequestSessionId!=mTwoWaySessionId))p.associated=false;
    if(p.associated){p.txId=mTwoWayTxId;p.sessionId=mTwoWaySessionId;}
    p.associationAmbiguous=!std::strcmp(event,"rx_correlated") &&
        (mCurrentCmd.retries>0 || mResponseTimeoutRecorded);
    p.timeMs=millis();p.timeUs=micros();p.src=frame.getSrcNodeId();p.dst=frame.getDestNodeId();p.gateway=mOwnNodeId;
    p.rxRssi=rxEvent?mRadio.lastRssi():0;
    p.ctrl0=frame.ctrlByte0;p.ctrl1=frame.ctrlByte1;p.command=uint8_t(frame.commandId);p.length=wireLength?wireLength:frame.dataLen;
    p.frequencyHz=mCurrentFreqIdx<IOHC_NUM_FREQUENCIES?IOHC_FREQUENCIES[mCurrentFreqIdx]:0;
    p.state=uint8_t(mState);p.sessionStartMs=mExchangeStartMs;p.attempt=mCurrentCmd.retries+1;
    p.preambleBytes=mCurrentTxPreambleSymbols;p.deadlineMs=mResponseTimeoutMs;
    p.replyRole=!std::strcmp(event,"tx_started") && mLastLbtQualifiedReply ? mReplyRole : IoHomeReplyRole::None;
    p.lbtAttempts=mLastLbtAttempts;p.lbtRssi=mLastLbtRssi;p.lbtBypassed=mLastLbtBypassed;
    p.lbtResult=mLastLbtQualifiedReply ? "qualified_reply" : mLastLbtAttempts==0 ? (mLastLbtBypassed?"policy_bypassed":"not_applied") :
        !mLastLbtRssiValid ? "unavailable" : mLastLbtBypassed ? "busy_bypassed" : "channel_clear";
    p.belief=mCurrentCmd.twoWayPreamblePlan.belief;
    p.beliefUse=mCurrentCmd.twoWayPreamblePlan.use;
    if (const auto *channel=channelForQueueEntry(mCurrentCmd))
        if (channel->getProtocolIdentity().valid)
            p.powerSaveMode=channel->getProtocolIdentity().powerSaveModeRaw;
    p.txDoneValid=p.associated && mAttemptTxDoneValid;
    p.txStartUs=p.associated?mAttemptTxStartUs:0;
    p.txDoneUs=p.txDoneValid?mAttemptTxDoneUs:0;
    p.rxReadyUs=p.associated?mAttemptRxReadyUs:0;
    p.dutyUsedMs=mRfDutyBudget.used(p.frequencyHz);
    p.dutyLimitMs=IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(p.frequencyHz));
    if (!p.associated) {
        p.sessionStartMs=0;p.attempt=0;p.preambleBytes=0;p.deadlineMs=0;
        p.powerSaveMode=0xFF;p.beliefUse=TwoWayWakeBeliefUse::NotLowPower;
        p.lbtAttempts=0;p.lbtRssi=0;p.lbtBypassed=false;p.lbtResult="not_applied";
    }
    if (!std::strcmp(event,"rx_ready") && p.txDoneValid)
        p.rxReadyDelayUs=p.timeUs-p.txDoneUs;
    if(mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Discover2ERequest&&mCurrentCmd.destNodeId==mVerification.node) {
        auto &v=mVerification;
        if(!std::strcmp(event,"tx_started")&&p.src==mOwnNodeId&&p.dst==v.node) {
            if(frame.commandId==IoHomeCommand::Discover2ERequest)v.flags|=IoHomeVerificationEvidence::TxStarted;
            if(frame.commandId==IoHomeCommand::ChallengeResponse)v.flags|=IoHomeVerificationEvidence::AuthTx;
            v.transaction=mTwoWaySessionId;v.txIdLow=uint32_t(mTwoWayTxId);v.frequency=p.frequencyHz;
            v.chargedMs+=estimatedTxAirtimeMs(p.length,p.preambleBytes);
        }
        if(!std::strcmp(event,"tx_done_observed"))v.flags|=IoHomeVerificationEvidence::TxDone;
        if(!std::strcmp(event,"rx_ready"))v.flags|=IoHomeVerificationEvidence::RxReady;
        if(!std::strcmp(event,"rx_observed")&&p.src==v.node&&p.dst==mOwnNodeId) {
            if(frame.commandId==IoHomeCommand::ChallengeRequest)v.flags|=IoHomeVerificationEvidence::ChallengeSeen;
            if(frame.commandId==IoHomeCommand::Discover2EResponse){v.flags|=IoHomeVerificationEvidence::ResponseSeen;v.result=IoHomeVerificationEvidence::Result::ResponseUnverified;}
        }
    }
    if(mCurrentCmd.ownedStatusPoll&&!std::strcmp(event,"tx_started"))
        logInfoP("IOHC_POLL event=tx_started node=%06X poll_reason=%s epoch=%lu transaction=%llu frequency=%lu airtime_own_ms=%lu admitted=1 collision_gate=%u",
            mCurrentCmd.destNodeId,mCurrentCmd.pollReason==0?"scheduled":mCurrentCmd.pollReason==1?"tracking":mCurrentCmd.pollReason==2?"remote_followup":mCurrentCmd.pollReason==4?"predicted_end":mCurrentCmd.pollReason==5?"stop_settle":"manual",(unsigned long)mCurrentCmd.statusPollEpoch,(unsigned long long)mTwoWaySessionId,(unsigned long)p.frequencyHz,(unsigned long)estimatedTxAirtimeMs(p.length,p.preambleBytes),twoWayIdentityCollision());
    // Cached observations only: no SPI/RSSI read or console output between
    // TX done and RX reentry.
    p.parseFailures=mRxParseFailCount;
#if defined(RADIO_SX1262) && !defined(TEST_NATIVE)
    p.preambleIrqs=mRadio.preambleIrqCount();p.syncIrqs=mRadio.syncWordIrqCount();
    p.crcErrors=mRadio.crcErrorCount();p.rxReadFailures=mRadio.rxReadFailCount();
    p.preambleEvidenceAvailable=true;p.syncEvidenceAvailable=true;
    p.irq=mRadio.lastIrqStatus();p.irqQueueOverflows=mRadio.irqQueueOverflowCount();
    p.softwarePhy=mRadio.softwarePhyEnabled();
    p.preambleUs=mRadio.lastPreambleIrqUs();p.syncUs=mRadio.lastSyncIrqUs();
    p.activityTimestampValid=mRadio.isPreambleDetected() && mRadio.isSyncDetected();
#elif defined(TEST_NATIVE)
    p.preambleIrqs=mRadio.preambleIrqCount();p.syncIrqs=mRadio.syncWordIrqCount();
    p.crcErrors=mRadio.crcErrorCount();p.irq=mRadio.lastIrqStatus();
#elif defined(RADIO_SX1276)
    p.crcErrors=mRadio.rxCrcFailCount();p.irq=mRadio.lastRxIrqStatus();
#endif
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    p.preambleEvidenceAvailable=mRadio.preambleEvidenceAvailable();
    p.syncEvidenceAvailable=mRadio.syncEvidenceAvailable();
    if(!std::strcmp(event,"rx_observed")||!std::strcmp(event,"rx_correlated")) {
        const auto &e=mRadio.lastReceiveEvidence();p.rxReadUs=e.readTimestampUs;p.rxTimestampValid=e.timestampValid;
        p.irq=e.irq;p.crcChecked=e.hardwareCrcChecked;p.crcValid=e.hardwareCrcValid;
        p.preambleUs=e.preambleTimestampUs;p.syncUs=e.syncTimestampUs;
        p.activityTimestampValid=e.preambleTimestampValid&&e.syncTimestampValid;
    }
#endif
    if(std::strcmp(event,"rx_observed") && std::strcmp(event,"rx_correlated")) {
        p.preambleUs=0;p.syncUs=0;p.activityTimestampValid=false;
    }
    if(rxEvent&&!std::strcmp(event,"rx_observed")) {
        const auto evidence=receiveEvidence(wireLength);p.crcChecked=evidence.hardwareCrcChecked;p.crcValid=evidence.hardwareCrcValid;p.rxReadUs=evidence.readTimestampUs;p.rxTimestampValid=evidence.timestampValid;
    }
    const bool critical=frame.commandId==IoHomeCommand::DiscoverSPERequest||frame.commandId==IoHomeCommand::DiscoverSPEResponse||frame.commandId==IoHomeCommand::Discover2ERequest||frame.commandId==IoHomeCommand::Discover2EResponse||frame.commandId==IoHomeCommand::ChallengeRequest||frame.commandId==IoHomeCommand::ChallengeResponse||frame.commandId==IoHomeCommand::PrivateResponse||frame.commandId==IoHomeCommand::StatusUpdate||frame.commandId==IoHomeCommand::StatusUpdateResponse;
    if(!mChallengeCritical&&mCriticalStream&&critical&&(!std::strcmp(event,"rx_observed")||!std::strcmp(event,"tx_started"))) {
        if(uint32_t(millis()-mCriticalWindowMs)>=1000U){mCriticalWindowMs=millis();mCriticalTokens=4;}
        if(mCriticalTokens) {
            --mCriticalTokens;
            logInfoP("IOHC_CRITICAL epoch=%lu event=%s ms=%lu src=%06X dst=%06X cmd=%02X ctrl=%02X/%02X RF=%lu len=%u dropped=%lu payload=redacted",
                (unsigned long)mDiagnosticFilterEpoch,event,(unsigned long)p.timeMs,p.src,p.dst,p.command,p.ctrl0,p.ctrl1,(unsigned long)p.frequencyHz,p.length,(unsigned long)mCriticalDropped);
        } else ++mCriticalDropped;
    }
    const auto timingEvent=ioHomeAttemptEvent(mCurrentCmd.command,event,mSawChallenge,mAuthResponseSent,
        frame.commandId,p.requestSnapshot ? mLastTwoWayOutcome.failureReason : "none");
    p.attemptOutcome=ioHomeAttemptOutcomeName(timingEvent);
    if(std::strcmp(p.attemptOutcome,"observation")) {
        recordRadioTiming(timingEvent);
        if(!mChallengeCritical)logInfoP("IOHC_ATTEMPT event=%s outcome=%s transaction=%llu attempt=%u tx_id=%llu request_src=%06X request_dst=%06X request_cmd=%02X request_param=%u preamble=%u frequency=%lu challenge_seen=%u answer_sent=%u state=%u irq=%04X crc_checked=%u crc_valid=%u physical_peer_tx=unknown physical_movement=unknown",
            event,p.attemptOutcome,(unsigned long long)mTwoWaySessionId,p.attempt,(unsigned long long)mTwoWayTxId,
            mOwnNodeId,mCurrentCmd.destNodeId,unsigned(mCurrentCmd.command),mCurrentCmd.param,p.preambleBytes,
            (unsigned long)p.frequencyHz,mSawChallenge,mAuthResponseSent,p.state,p.irq,p.crcChecked,p.crcValid);
    } else if(timingEvent==IoHomeTimingEvent::AttemptEnd) recordRadioTiming(timingEvent);
    // Allowlist functional evidence only: no challenges, HMACs, keys or object chunks.
    if(!std::strcmp(event,"tx_done_observed") || !std::strcmp(event,"rx_ready")) {
        std::memcpy(p.payload,mAttemptTxPayload,sizeof(p.payload));
    } else if((frame.commandId==IoHomeCommand::Private&&frame.dataLen==3&&frame.data[0]==3&&frame.data[1]==0&&frame.data[2]==0)||
       frame.commandId==IoHomeCommand::Execute||frame.commandId==IoHomeCommand::StatusUpdate||
       frame.commandId==IoHomeCommand::PrivateResponse||frame.commandId==IoHomeCommand::ErrorResponse) {
        const auto hex=ioHomeBytesToHexForLog(frame.data,frame.dataLen);
        std::snprintf(p.payload,sizeof(p.payload),"%s",hex.c_str());
    } else std::snprintf(p.payload,sizeof(p.payload),"[redacted]");
}

void IoHomeController::configureDiagnosticStream(bool enabled,uint32_t node,uint8_t command)
{
    mDiagnosticStream=enabled;mDiagnosticStreamNode=node;mDiagnosticStreamCommand=command;mDiagnosticStreamCursor=mTwoWayTraceCount;
    ++mDiagnosticFilterEpoch;if(!mDiagnosticFilterEpoch)++mDiagnosticFilterEpoch;
    mDiagnosticFiltered=0;mDiagnosticDropped=0;
    logInfoP("IOHC_CAPTURE_FILTER epoch=%lu enabled=%u node=%06X command=%02X replacement=1 additive=0 reporting_71=unknown",(unsigned long)mDiagnosticFilterEpoch,enabled,node,command);
}

void IoHomeController::observeStatusAttribution(const IoHomeFrame &frame,IoHomeStatusAttribution::Source source,bool layoutKnown)
{
    if(frame.commandId!=IoHomeCommand::PrivateResponse&&frame.commandId!=IoHomeCommand::StatusUpdate)return;
    auto &a=mStatusAttribution;a=IoHomeStatusAttribution{};a.valid=true;a.timeMs=millis();a.transportSrc=frame.getSrcNodeId();a.transportDst=frame.getDestNodeId();a.source=source;
    const uint8_t target=frame.commandId==IoHomeCommand::StatusUpdate?5:2,current=frame.commandId==IoHomeCommand::StatusUpdate?7:4;
    a.layoutKnown=layoutKnown&&frame.dataLen>=current+2&&
        (frame.commandId!=IoHomeCommand::StatusUpdate||ioHomeStatusUpdateKind(frame)==IoHomeStatusUpdateKind::Position);
    if(source==IoHomeStatusAttribution::Source::LocalCorrelated||source==IoHomeStatusAttribution::Source::Inbound71Authenticated)a.localTransaction=mTwoWaySessionId;
    a.authenticatedLocalCommand=source==IoHomeStatusAttribution::Source::LocalCorrelated&&mCurrentCmd.command==IoHomeCommand::Execute&&mSawChallenge&&mAuthResponseSent;
    if(a.layoutKnown) {
        a.stateFlags=frame.data[0];a.target=(uint16_t(frame.data[target])<<8)|frame.data[target+1];a.current=(uint16_t(frame.data[current])<<8)|frame.data[current+1];
        const auto last=ioHomeDecodeLastCommand(frame);a.lastController=last.node;a.originator=last.originator;a.lastControllerKnown=last.valid;
        if(frame.commandId==IoHomeCommand::PrivateResponse&&frame.dataLen>=8) {
            a.remaining=(uint16_t(frame.data[6])<<8)|frame.data[7];a.remainingKnown=a.remaining>0&&a.remaining<0xFFFE;
        }
    }
}
bool IoHomeController::configureRadioTiming(bool enabled)
{
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    return idleForManagedOperation() && mRadio.setTimingRecording(enabled);
#else
    (void)enabled;return false;
#endif
}
void IoHomeController::recordRadioTiming(IoHomeTimingEvent event)
{
#if defined(RADIO_SX1276) && IOHC_SX1276_TIMING && !defined(TEST_NATIVE)
    mRadio.timingEvent(event);
#else
    (void)event;
#endif
}
void IoHomeController::printRadioTiming()
{
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    if (!idleForManagedOperation()) {logInfoP("Radio timing dump requires idle ownership");return;}
    mRadio.setTimingRecording(false); // freeze before deferred formatting
    logInfoP("IOHC_TIMING compiled=%u enabled=0 bytes=%lu capacity=64 dropped=%lu ignored_scan_events=%lu capture_state=%u time_source=micros physical_edge=unavailable rx_acquisition=unavailable preamble_isr=%s sync_isr=%s packet_association=observational_only",
        mRadio.timingCompiled(),(unsigned long)mRadio.timingBufferBytes(),(unsigned long)mRadio.timingDrops(),(unsigned long)mRadio.timingIgnoredScans(),mRadio.timingCaptureState(),
        mRadio.timingPreambleAvailable()?"available":"not_available",mRadio.timingSyncAvailable()?"available":"not_available");
    logInfoP("IOHC_TIMING_HEADER us,window_transaction,tx_id,attempt,event,tx_hz,rx_hz,state,cached_irq");
    IoHomeRadioTiming::Entry entry;
    for (unsigned n=0;n<IoHomeRadioTiming::capacity && mRadio.popTiming(entry);++n)
        logInfoP("IOHC_TIMING_CSV %lu,%llu,%lu,%u,%u,%lu,%lu,%u,%u",(unsigned long)entry.us,
            (unsigned long long)entry.transaction,(unsigned long)entry.txId,entry.attempt,entry.event,
            (unsigned long)entry.txHz,(unsigned long)entry.rxHz,entry.state,entry.cachedIrq);
#else
    logInfoP("Radio timing unavailable: requires SX1276 and IOHC_SX1276_TIMING=1");
#endif
}

void IoHomeController::printStatusAttribution() const
{
    const auto &f=mForeignPollCounters;
    logInfoP("IOHC_FOREIGN read_ignored=%lu reply_ignored=%lu unknown_ignored=%lu write_scheduled=%lu coalesced=%lu linked=%lu backoff_preserved=%lu last_src=%06X last_dst=%06X cmd=%02X decision=%u",
        (unsigned long)f.readIgnored,(unsigned long)f.replyIgnored,(unsigned long)f.unknownIgnored,
        (unsigned long)f.scheduled,(unsigned long)f.coalesced,(unsigned long)f.linked,(unsigned long)f.backoffPreserved,
        f.source,f.destination,f.command,unsigned(f.decision));
    const auto &a=mStatusAttribution;
    logInfoP("IOHC_STATUSATTR valid=%u ms=%lu transport_src=%06X transport_dst=%06X last_command_controller=%06X last_controller_known=%u originator=%u authenticated_local_command=%u local_transaction=%llu status_source=%s layout_known=%u target_raw=%u current_raw=%u remaining_raw=%u remaining_known=%u reporting_71=unknown",
        a.valid,(unsigned long)a.timeMs,a.transportSrc,a.transportDst,a.lastController,a.lastControllerKnown,a.originator,a.authenticatedLocalCommand,(unsigned long long)a.localTransaction,a.sourceName(),a.layoutKnown,a.target,a.current,a.remaining,a.remainingKnown);
}

void IoHomeController::streamDiagnosticTrace()
{
    if(mChallengeCritical||!mDiagnosticStream || mDiagnosticStreamCursor>=mTwoWayTraceCount)return;
    const uint64_t first=firstRetainedTwoWayTraceId();
    if(mDiagnosticStreamCursor+1<first) {
        logInfoP("IOHC_CAPTURE droppedEvents=%llu reason=ring_overwrite",(unsigned long long)(first-mDiagnosticStreamCursor-1));
        mDiagnosticDropped+=uint32_t(first-mDiagnosticStreamCursor-1);
        mDiagnosticStreamCursor=first-1;
    }
    const auto &p=twoWayTracePoint(++mDiagnosticStreamCursor);
    if((mDiagnosticStreamNode&&p.src!=mDiagnosticStreamNode&&p.dst!=mDiagnosticStreamNode)||(mDiagnosticStreamCommand!=0xFF&&p.command!=mDiagnosticStreamCommand)){++mDiagnosticFiltered;return;}
    const bool phy=!std::strcmp(p.event,"rx_observed"),tx=!std::strcmp(p.event,"tx_started")||!std::strcmp(p.event,"tx_done_observed");
    const bool rearm=!std::strcmp(p.event,"rx_ready");
    const char *disposition=rearm?"radio_rearmed":tx?"local_tx":p.requestSnapshot?"request_snapshot":p.dst!=mOwnNodeId?"foreign_destination_passive_only":p.trustedStatus?"trusted_status":"observation_only";
    logInfoP("IOHC_CAPTURE filter_epoch=%lu filtered=%lu dropped_total=%lu is_local_tx=%u is_phy_rx=%u authenticated_trust=%u trusted_status=%u importSession=%lu id=%llu transaction=%llu event=%s ms=%lu RF=%lu RSSI=%d src=%06X dst=%06X cmd=%02X ctrl=%02X/%02X len=%u payload=%s disposition=%s crc_checked=%u crc_valid=%u parsed=yes state=%u rxReadyUs=%lu txStartUs=%lu txDoneUs=%lu preamble=%u duty=%lu/%lu",
        (unsigned long)mDiagnosticFilterEpoch,(unsigned long)mDiagnosticFiltered,(unsigned long)mDiagnosticDropped,tx,phy,p.authenticatedStatus,p.trustedStatus,(unsigned long)(mModule?mModule->diagnosticSession():0),(unsigned long long)p.id,(unsigned long long)p.sessionId,p.event,(unsigned long)p.timeMs,(unsigned long)p.frequencyHz,p.rxRssi,p.src,p.dst,p.command,p.ctrl0,p.ctrl1,p.length,p.payload,
        disposition,p.crcChecked,p.crcValid,p.state,
        (unsigned long)p.rxReadyUs,(unsigned long)p.txStartUs,(unsigned long)p.txDoneUs,p.preambleBytes,(unsigned long)p.dutyUsedMs,(unsigned long)p.dutyLimitMs);
    if((p.command==0x71||p.command==0x04) && p.payload[0]!='[') {
        // Diagnostic decoding only; trusted application remains behind inbound auth.
        IoHomeFrame frame;frame.init();frame.commandId=static_cast<IoHomeCommand>(p.command);
        const size_t length=std::strlen(p.payload)/2;
        for(size_t i=0;i<length && i<sizeof(frame.data);i++) {
            unsigned byte=0;if(std::sscanf(p.payload+2*i,"%2x",&byte)!=1)break;
            frame.data[frame.dataLen++]=uint8_t(byte);
        }
        const auto last=p.statusLayoutKnown?ioHomeDecodeLastCommand(frame):IoHomeLastCommand{};
        logInfoP("IOHC_STATUS_RECORD lastController=%06X originator=%u record_known=%u evidence=diagnostic_only_reporting_enablement_unknown",last.node,last.originator,last.valid);
    }
}

void IoHomeController::printTwoWayTrace() const
{
    logInfoP("RF counters since boot: transmitted_packets=%llu timeout_attempts=%llu correlated_replies=%llu completed_status_polls=%llu wrong_peer_frames=%llu damaged_first_replies=%llu repaired_challenges=%llu; trace clear/reset does not reset RF budget",
        (unsigned long long)mRfCounters.transmittedPackets,(unsigned long long)mRfCounters.timeoutAttempts,
        (unsigned long long)mRfCounters.correlatedReplies,(unsigned long long)mRfCounters.completedStatusPolls,
        (unsigned long long)mRfCounters.wrongPeerFrames,(unsigned long long)mRfCounters.damagedFirstReplies,
        (unsigned long long)mRfCounters.repairedChallenges);
    logInfoP("2W identity gateway=%06X origin=local-or-restored collision=%u state=%s; transport completion does not prove actuation",mOwnNodeId,twoWayIdentityCollision(),stateName(mState));
    [[maybe_unused]] const auto &outcome=mLastTwoWayOutcome;
    logInfoP("2W lastOutcome valid=%u cmd=%02X peer=%06X gateway=%06X result=%u transport_complete=%u authenticated_exchange=%u device_accepted=%s actuation_started=unknown target_reached=unknown",
        outcome.valid,unsigned(outcome.command),outcome.peer,outcome.gateway,unsigned(outcome.result),outcome.transportComplete,
        outcome.authenticatedExchange,outcome.deviceAccepted==Evidence::No?"no":"unknown");
    const uint64_t retainedFirst=firstRetainedTwoWayTraceId();
    const uint64_t first=retainedFirst>mTwoWayTraceFirst?retainedFirst:mTwoWayTraceFirst;
    for(uint64_t id=first;id<=mTwoWayTraceCount;++id) {
        [[maybe_unused]] const auto &p=twoWayTracePoint(id);
        logInfoP("2WTrace id=%llu localTX=%llu session=%llu association=%s frameRole=%s event=%s eventType=%s attempt_outcome=%s attempt_finished=%u ms=%lu us=%lu sessionMs=%lu src=%06X dst=%06X gateway=%06X cmd=%02X ctrl=%02X/%02X RF=%lu state=%u attempt=%u deadlineMs=%u payload=%s",
            (unsigned long long)p.id,(unsigned long long)p.txId,(unsigned long long)p.sessionId,p.associated?"attempt":"none",p.requestSnapshot?"request_snapshot":"event_frame",p.event,p.eventType,p.attemptOutcome,p.attemptFinished,(unsigned long)p.timeMs,(unsigned long)p.timeUs,(unsigned long)p.sessionStartMs,
            p.src,p.dst,p.gateway,p.command,p.ctrl0,p.ctrl1,(unsigned long)p.frequencyHz,p.state,p.attempt,p.deadlineMs,p.payload);
        [[maybe_unused]] const auto airtime=ioHomeAirtime(p.length,p.preambleBytes);
        [[maybe_unused]] char preambleCounter[16]="n/a",syncCounter[16]="n/a";
#if defined(RADIO_SX1262) || defined(TEST_NATIVE)
        std::snprintf(preambleCounter,sizeof(preambleCounter),"%lu",(unsigned long)p.preambleIrqs);
        std::snprintf(syncCounter,sizeof(syncCounter),"%lu",(unsigned long)p.syncIrqs);
#endif
        logInfoP("  configuredPreambleBytes=%u modeledPreambleBits=%lu estimatedPreambleUs=%lu estimatedPacketUs=%lu LBT=%s reply_role=%s LBTattempts=%u LBTrssi=%d bypass=%u RXreadUs=%lu RXtimestampValid=%u IRQ=%04X CRCchecked=%u CRCvalid=%u preambleUs=%lu syncUs=%lu activityTimestampValid=%u (MCU observations, not RF timestamps)",
            p.preambleBytes,(unsigned long)airtime.preambleBits,(unsigned long)airtime.preambleUs,
            (unsigned long)airtime.packetUs,p.lbtResult,ioHomeReplyRoleName(p.replyRole),
            p.lbtAttempts,p.lbtRssi,p.lbtBypassed,(unsigned long)p.rxReadUs,p.rxTimestampValid,p.irq,p.crcChecked,p.crcValid,
            (unsigned long)p.preambleUs,(unsigned long)p.syncUs,p.activityTimestampValid);
        logInfoP("  START=%u LOW_POWER=%u PowerSaveMode=%u belief=%s beliefUse=%u beliefReason=%s failure=%s TXdoneUs=%lu RXreadyDelayUs=%lu TXdoneValid=%u preambleEvidence=%s syncEvidence=%s preamble_irq=%s sync_irq=%s crc_errors=%lu rx_read_fail=%lu parse_fail=%lu irq_queue_overflow=%lu software_phy=%u",
            !!(p.ctrl0 & IOHC_CTRL0_START),!!(p.ctrl1 & IOHC_CTRL1_LOW_POWER),p.powerSaveMode,
            twoWayWakeBeliefName(p.belief),unsigned(p.beliefUse),
            p.beliefUse!=TwoWayWakeBeliefUse::Applied ? "policy_override_or_not_low_power" :
                p.belief==TwoWayWakeBelief::Awake ? "moving_status" : "no_fresh_moving_status",
            p.failureReason,(unsigned long)p.txDoneUs,(unsigned long)p.rxReadyDelayUs,p.txDoneValid,
            p.preambleEvidenceAvailable ? "available" : "not_available",p.syncEvidenceAvailable ? "available" : "not_available",
            preambleCounter,syncCounter,(unsigned long)p.crcErrors,
            (unsigned long)p.rxReadFailures,(unsigned long)p.parseFailures,(unsigned long)p.irqQueueOverflows,p.softwarePhy);
        logInfoP("  associationAmbiguous=%u tx_done_event_us=n/a tx_start_observed_us=%lu tx_done_observed_us=%lu rx_ready_us=%lu rx_observed_us=%lu rx_correlated_us=%lu dutyUsedMs=%lu dutyLimitMs=%lu timestampSource=MCU_service",
            p.associationAmbiguous,(unsigned long)p.txStartUs,(unsigned long)p.txDoneUs,(unsigned long)p.rxReadyUs,
            (unsigned long)(!std::strcmp(p.event,"rx_observed")?p.timeUs:0),
            (unsigned long)(!std::strcmp(p.event,"rx_correlated")?p.timeUs:0),
            (unsigned long)p.dutyUsedMs,(unsigned long)p.dutyLimitMs);
    }
}

void IoHomeController::clearTwoWayTrace()
{
    mTwoWayTraceFirst=mTwoWayTraceCount+1;
}

void IoHomeController::printTwoWayAttemptCsv() const
{
    logInfoP("2WAttemptCSV session_id,tx_id,try_index,device_node,ctrl0,ctrl1,command,preamble_bytes,frequency_hz,tx_start_us,tx_done_us,rx_ready_us,response_correlated,timeout,poll_completed,exchange_completed,challenge_seen,association_ambiguous,tx_done_valid,rx_ready_valid,failure_reason");
    const uint64_t first=firstRetainedTwoWayTraceId();
    for(uint64_t id=first;id<=mTwoWayTraceCount;++id) {
        const auto &start=twoWayTracePoint(id);
        if(id<mTwoWayTraceFirst || std::strcmp(start.event,"tx_started"))continue;
        uint32_t done=0,ready=0;bool reply=false,timeout=false,poll=false,complete=false,challenge=false,ambiguous=false,doneValid=false,readyValid=false;
        const char *failure="none";
        for(uint64_t next=id+1;next<=mTwoWayTraceCount;++next) {
            const auto &p=twoWayTracePoint(next);if(p.txId!=start.txId)continue;
            if(!std::strcmp(p.event,"tx_done_observed")){done=p.txDoneUs;doneValid=p.txDoneValid;}
            if(!std::strcmp(p.event,"rx_ready")){ready=p.rxReadyUs;readyValid=true;}
            reply|=!std::strcmp(p.event,"rx_correlated");
            challenge|=!std::strcmp(p.event,"rx_correlated")&&p.command==uint8_t(IoHomeCommand::ChallengeRequest);
            ambiguous|=p.associationAmbiguous;
            timeout|=!std::strcmp(p.event,"response_timeout");
            poll|=!std::strcmp(p.event,"status_poll_completed");
            complete|=!std::strcmp(p.event,"exchange_completed")||poll;
            if(std::strcmp(p.failureReason,"none"))failure=p.failureReason;
        }
        logInfoP("2WAttemptCSV %llu,%llu,%u,%06X,%02X,%02X,%02X,%u,%lu,%lu,%lu,%lu,%u,%u,%u,%u,%u,%u,%u,%u,%s",
            (unsigned long long)start.sessionId,(unsigned long long)start.txId,start.attempt?start.attempt-1:0,
            start.dst,start.ctrl0,start.ctrl1,start.command,start.preambleBytes,(unsigned long)start.frequencyHz,
            (unsigned long)start.txStartUs,(unsigned long)done,(unsigned long)ready,reply,timeout,poll,complete,challenge,ambiguous,doneValid,readyValid,failure);
    }
}

void IoHomeController::invalidateImmediateReply()
{
    mReplyGrant=false;
    mCcaWaiting=false;mCcaBusySamples=0;mCcaCandidateValid=false;
}

void IoHomeController::qualifyImmediateReply(IoHomeReplyRole role, ControllerState state, IoHomeCommand command)
{
    invalidateImmediateReply();
    mReplyRole=role;mReplyState=state;mReplyCommand=command;
    // A verified ACK starts a new grant only after successful HMAC proof.
    // Preparation retries keep this stored timestamp unchanged.
    mReplyReceivedMs=role==IoHomeReplyRole::VerifiedStatusAck?millis():mLastRxReadMs;
    mReplyPeer=mRxFrame.getSrcNodeId();mReplyOwner=mOwnNodeId;
    mReplySession=mTwoWaySessionId;mReplyFrequency=mLastResponseFreqIdx;
    auto *channel=role==IoHomeReplyRole::Pairing ? (mModule?mModule->getChannel(mPairingChannel):nullptr) :
        role==IoHomeReplyRole::OutboundAnswer ? channelForQueueEntry(mCurrentCmd) :
        (mModule?mModule->getChannel(mAuthChannelIdx):nullptr);
    mReplyChannel=channelIndexFor(channel);
    mReplyRevision=channel?channel->productContextRevision():0;
    mReplyChannelNode=channel?channel->getNodeId():0;
    mReplyChannelPaired=channel && channel->isPaired();
    const uint8_t *key=role==IoHomeReplyRole::Pairing ? mSystemKey :
        role==IoHomeReplyRole::OutboundAnswer ? (mCurrentCmd.managementRead?mCurrentCmd.managementKey:mCurrentCmd.encKey) :
        channel?channel->getEncryptionKey():nullptr;
    if(key)std::memcpy(mReplyKey,key,16);
    mReplyGrant=key && mReplyFrequency<IOHC_NUM_FREQUENCIES;
}

bool IoHomeController::replyIdentityValid() const
{
    if(mReplyOwner!=mOwnNodeId || mReplySession!=mTwoWaySessionId)return false;
    auto *channel=mModule && mReplyChannel<IOHC_ChannelCount?mModule->getChannel(mReplyChannel):nullptr;
    if(mReplyChannel<IOHC_ChannelCount && (!channel || channel->productContextRevision()!=mReplyRevision ||
        channel->getNodeId()!=mReplyChannelNode || channel->isPaired()!=mReplyChannelPaired))return false;
    if(mReplyRole==IoHomeReplyRole::Pairing)
        return isPairDiagnosticState(mState) && mDiscoveredNodeId==mReplyPeer && !std::memcmp(mReplyKey,mSystemKey,16);
    if(mReplyRole==IoHomeReplyRole::OutboundAnswer) {
        const uint8_t *key=mCurrentCmd.managementRead?mCurrentCmd.managementKey:mCurrentCmd.encKey;
        return mCurrentCmd.active && !mAuthResponseSent && mCurrentCmd.destNodeId==mReplyPeer && key &&
            !std::memcmp(mReplyKey,key,16) && (!channel || !channel->isPaired() || channel->getNodeId()==mReplyPeer);
    }
    return channel && channel->isPaired() && !channel->is1W() && channel->getNodeId()==mReplyPeer &&
        !std::memcmp(channel->getEncryptionKey(),mReplyKey,16);
}

bool IoHomeController::inboundStatusContextValid() const
{
    return mInboundActive && !mPassiveMode && !mCurrentCmd.active &&
        (mReplyRole==IoHomeReplyRole::InboundChallenge || mReplyRole==IoHomeReplyRole::VerifiedStatusAck) &&
        mAuthSrcNodeId==mReplyPeer && mAuthChannelIdx==mReplyChannel &&
        mInboundFrequency<IOHC_NUM_FREQUENCIES && replyIdentityValid();
}

void IoHomeController::clearInboundStatus(const char *reason)
{
    if(mInboundActive)logDebugP("Inbound status discarded reason=%s role=%s",reason,ioHomeReplyRoleName(mReplyRole));
    mInboundActive=false;mInboundVerified=false;
    mInboundReceivedMs=0;
    std::memset(mAuthChallenge,0,sizeof(mAuthChallenge));
    std::memset(mReplyKey,0,sizeof(mReplyKey));
    mPendingAuthFrame.init();
    invalidateImmediateReply();
}

uint8_t IoHomeController::statusAckFrequency() const
{
    // Preserve one copy per channel. The authenticated receive channel goes
    // first; the other two retain their existing scan order. RF qualification open.
    if(mStatusAckFreqIdx==0)return mInboundFrequency;
    uint8_t ordinal=1;
    for(uint8_t frequency=0;frequency<IOHC_NUM_FREQUENCIES;++frequency)
        if(frequency!=mInboundFrequency && ordinal++==mStatusAckFreqIdx)return frequency;
    return 0xFF;
}

RadioError IoHomeController::startControllerTransmit(const uint8_t *iData, uint8_t iLength, bool blocking, IoHomeReplyRole allowedRole,
                                                    const IoHomeAttemptPlan *iAttemptPlan)
{
    IoHomeFrame frame;
    const bool parsed=iData && iLength && frame.deserializeRawWithOptionalCrc(iData,iLength);
    const bool inboundRole=mReplyRole==IoHomeReplyRole::InboundChallenge || mReplyRole==IoHomeReplyRole::VerifiedStatusAck;
    const bool exchangeValid=mReplyGrant && allowedRole!=IoHomeReplyRole::None && allowedRole==mReplyRole &&
        mState==mReplyState && parsed && frame.commandId==mReplyCommand && replyIdentityValid() &&
        (!inboundRole || (inboundStatusContextValid() &&
            (mReplyRole!=IoHomeReplyRole::VerifiedStatusAck || mInboundVerified))) &&
        (mReplyRole!=IoHomeReplyRole::InboundChallenge || (frame.dataLen==6 && !std::memcmp(frame.data,mAuthChallenge,6)));
    const IoHomeReplyGrant grant{mReplyGrant,mReplyOwner,mReplyPeer,mReplyReceivedMs,mReplyFrequency,mReplySession};
    const bool qualified=parsed && ioHomeReplyQualified(frame,grant,millis(),mOwnNodeId,
                                                       mCurrentFreqIdx,mTwoWaySessionId,exchangeValid);
    if (allowedRole == IoHomeReplyRole::OutboundAnswer && !qualified)
    {
        invalidateImmediateReply();
        return RadioError::InvalidParam;
    }
    if(mReplyGrant && !exchangeValid)invalidateImmediateReply();
    const auto intent=ioHomeTransmitIntent(frame,parsed,qualified);
    if(intent==IoHomeTransmitIntent::Malformed) {invalidateImmediateReply();return RadioError::InvalidParam;}
    const bool twoWay=intent!=IoHomeTransmitIntent::OneWay;
    const bool ccaRequired=twoWay && intent!=IoHomeTransmitIntent::ImmediateReply;
    mLastLbtQualifiedReply=intent==IoHomeTransmitIntent::ImmediateReply;
    const bool lPrepared=mLbtPrepared;mLbtPrepared=false;
    if(!lPrepared) {
        mLastLbtAttempts=0; mLastLbtRssi=0; mLastLbtRssiValid=false;
        mLastLbtBypassed=false; mLastLbtAuthResponse=false;
    }
    if(iData&&iLength&&!(iData[0]&IOHC_CTRL0_MODE_1W)&&twoWayIdentityCollision()) {
        if(!mChallengeCritical)logInfoP("2W TX rejected: identity_collision gateway=%06X",mOwnNodeId);
        { invalidateImmediateReply();mRfAccessPolicy.off();mLastTxDutyDenied=false; return RadioError::IdentityCollision; }
    }
    if(mCurrentCmd.active&&mCurrentCmd.twoWayProfileBoundExecute&&!sampleIdentityMatches(mCurrentCmd.sourceChannelIndex,mCurrentCmd.destNodeId,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision))
        {invalidateImmediateReply();return RadioError::HardwareError;}
    if (mNaiaObjectWriting && mCurrentCmd.objectReadToken && !naiaWriteContext(mCurrentCmd))
        return RadioError::InvalidParam;
    if(mCurrentCmd.active&&mCurrentCmd.managementRead&&!managementIdentityMatches(mCurrentCmd))
        { invalidateImmediateReply();mRfAccessPolicy.off(); return RadioError::HardwareError; }
    if (parsed && frame.commandId == IoHomeCommand::WritePrivate &&
        mCurrentCmd.active && mCurrentCmd.heatingToken && mCurrentCmd.heatingData[1] == 0x61 &&
        mCurrentCmd.heatingData[3] == 0x03 &&
        IoHomeHeating::manualSetpoint(mHeating[mCurrentCmd.sourceChannelIndex].values[IoHomeHeating::index(0x0100)],
                                      millis()) != IoHomeHeating::ManualSetpoint::Allowed)
        return RadioError::InvalidParam;
    if (iData && iLength && (iData[0] & IOHC_CTRL0_MODE_1W) && mReservationFailed)
        { invalidateImmediateReply();mRfAccessPolicy.off(); return RadioError::HardwareError; }
#ifndef TEST_NATIVE
    if(iData&&iLength&&!(iData[0]&IOHC_CTRL0_MODE_1W)&&mModule&&!(mChallengeCritical?mModule->twoWayPersistenceReady():mModule->prepareTwoWayPersistence()))
        { invalidateImmediateReply();mRfAccessPolicy.off(); return RadioError::HardwareError; }
#endif
    if(mCurrentFreqIdx>=IOHC_NUM_FREQUENCIES) {invalidateImmediateReply();mRfAccessPolicy.off();return RadioError::HardwareError;}
    mLastTxDutyDenied=false;
    mRfDutyBudget.advance(millis());
    mRfAccessPolicy.advance(millis());
    [[maybe_unused]] const auto admittedMode=mRfAccessPolicy.mode(millis());
    const bool debugBypass=debugRfLimitsBypassed();
    const bool admittedBypass=debugBypass || (!mReadOnlyDiagnosticRf && mRfAccessPolicy.bypass(millis()));
    const uint32_t airtime = estimatedTxAirtimeMs(iLength, mCurrentTxPreambleSymbols);
    if(mCurrentFreqIdx<IOHC_NUM_FREQUENCIES)mRfNextAirtimeMs[IoHomeDutyBudget::band(IOHC_FREQUENCIES[mCurrentFreqIdx])]=airtime;
    const bool productionAtlantic=(mCurrentCmd.active&&mCurrentCmd.heatingToken&&mCurrentCmd.heatingData[2]==1&&mCurrentCmd.heatingData[3]==0x10) || (mPairing2WMode==Pairing2WMode::AtlanticPull && isPairDiagnosticState(mState)) ||
        (mCurrentCmd.active&&mCurrentCmd.atlanticToken) ||
        (mAtlantic.status.stage==AtlanticStage::RollCall && iLength>8 && iData[8]==uint8_t(IoHomeCommand::DiscoverSPERequest));
    if(mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Discover2ERequest&&mCurrentCmd.destNodeId==mVerification.node) {
        mVerification.frequency=IOHC_FREQUENCIES[mCurrentFreqIdx];mVerification.usedMs=mRfDutyBudget.used(mVerification.frequency);
        mVerification.limitMs=IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(mVerification.frequency));mVerification.mode=uint8_t(mReadOnlyDiagnosticRf&&!debugBypass?IoHomeRfAccessPolicy::Mode::DutyLimited:admittedMode);
    }
    if (!debugBypass && ((productionAtlantic || mReadOnlyDiagnosticRf) ? !mRfDutyBudget.admits(IOHC_FREQUENCIES[mCurrentFreqIdx],airtime) : !isDutyCycleOk(mCurrentFreqIdx, airtime))) {
        mLbtPrepared=false;
        mLastTxDutyDenied=true;
        if(mCurrentCmd.command==IoHomeCommand::Discover2ERequest&&mCurrentCmd.destNodeId==mVerification.node)mVerification.result=IoHomeVerificationEvidence::Result::DutyDenied;
        if (auto *counters=activeAttemptCounters()) ++counters->dutyRejected;
        if(mCurrentFreqIdx<IOHC_NUM_FREQUENCIES)++mRfBlockedTxCount[IoHomeDutyBudget::band(IOHC_FREQUENCIES[mCurrentFreqIdx])];
        if(!mChallengeCritical)logInfoP("RF TX denied: duty_budget_exceeded frequency=%lu usedMs=%lu nextMs=%lu limitMs=%lu",
            (unsigned long)IOHC_FREQUENCIES[mCurrentFreqIdx],
            (unsigned long)mRfDutyBudget.used(IOHC_FREQUENCIES[mCurrentFreqIdx]),
            (unsigned long)airtime,
            (unsigned long)IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(IOHC_FREQUENCIES[mCurrentFreqIdx])));
        if(!mChallengeCritical)logInfoP("RF access blocked mode=%s retryAfterMs=%lu reservedMs=0",
            IoHomeRfAccessPolicy::name(mRfAccessPolicy.mode(millis())),
            (unsigned long)mRfAccessPolicy.retryAfter(mRfDutyBudget,IOHC_FREQUENCIES[mCurrentFreqIdx],airtime,millis()));
        observeBatteryDiagnostic(mCurrentCmd,IoHomeBatteryDiagnostic::State::DutyBlocked);
        invalidateImmediateReply();
        return RadioError::DutyCycleExceeded; // no timing exemptions, including 0x3D
    }
    if(twoWay && mRadio.state()==RadioState::Transmitting && !mRadio.isTxDone())return RadioError::Busy;
    if(debugBypass) {
        mCcaWaiting=false;mCcaBusySamples=0;mCcaCandidateValid=false;
        if(!mLastLbtBypassed)++mLbtBypassCount;
        mLastLbtBypassed=true;
    }
    if(ccaRequired&&!debugBypass){
        uint64_t candidate=14695981039346656037ULL;
        const auto mix=[&candidate](uint64_t value){candidate^=value;candidate*=1099511628211ULL;};
        for(uint8_t i=0;i<iLength;++i)mix(iData[i]);
        mix(mCurrentFreqIdx);mix(mCurrentTxPreambleSymbols);mix(uint8_t(mState));mix(mTwoWaySessionId);mix(mOwnNodeId);
        if(!mCcaCandidateValid || candidate!=mCcaCandidate) {
            mCcaWaiting=false;mCcaBusySamples=0;mCcaCandidate=candidate;mCcaCandidateValid=true;
        }
        if(mCcaWaiting && int32_t(millis()-mCcaRetryMs)<0)return RadioError::Busy;
        mCcaWaiting=false;
        // SX1262 configuration enters standby; RSSI is valid only in RX on
        // both drivers. Never abort a TX that is still completing to sense.
        if(mRadio.state()==RadioState::Transmitting)return RadioError::Busy;
        if(mRadio.state()!=RadioState::Receiving){const auto rx=startReceive(true);if(rx!=RadioError::None)return rx;}
        delay(1); // bounded RX carrier-sense settling; physical qualification remains separate
        int16_t rssi=0;mLastLbtAttempts=1;mLastLbtBypassed=false;
        mLastLbtRssiValid=mRadio.currentRssi(rssi);mLastLbtRssi=rssi;
        if (!mLastLbtRssiValid || rssi > carrierSenseThreshold() ||
            (mAdaptiveCca && (mRadio.isPreambleDetected() || mRadio.isSyncDetected()))) {
            ++mLbtBusyCount;mCcaWaiting=true;mCcaRetryMs=millis()+5U;
            logDebugP("RF admission cca_required=1 cca_busy=1 cca_rssi_valid=%u rf_deferral_ms=5",mLastLbtRssiValid);
            // Bound direct/pairing callers too, which may have no queued
            // exchange deadline. Exhaustion never falls through to an unchecked send.
            if (++mCcaBusySamples>=5) {
                mCcaBusySamples=0;mCcaWaiting=false;
                if(mCurrentCmd.command==IoHomeCommand::Discover2ERequest&&mCurrentCmd.destNodeId==mVerification.node)mVerification.result=IoHomeVerificationEvidence::Result::CcaDenied;
                logInfoP("RF admission denied reason=cca_exhausted tx_hz=%lu",(unsigned long)IOHC_FREQUENCIES[mCurrentFreqIdx]);
                return RadioError::HardwareError;
            }
            return RadioError::Busy;
        }
        mCcaBusySamples=0;
        ++mLbtClearCount;
    }
    if (iAttemptPlan && !iAttemptPlan->fits(millis() - mExchangeStartMs,
                                            mCurrentCmd.sessionPolicy.totalBudgetMs, false))
        return RadioError::SessionBudgetExceeded;

#if defined(RADIO_SX1276) && IOHC_SX1276_TIMING && !defined(TEST_NATIVE)
    if (mRadio.state()!=RadioState::Transmitting)
        mRadio.setTimingContext(mCurrentCmd.active ? mTwoWaySessionId : 0,mCurrentCmd.active ? mCurrentCmd.retries+1 : 0);
#endif
#if defined(RADIO_SX1262)
    const auto result=blocking?mRadio.startTransmitBlocking(iData,iLength):mRadio.startTransmit(iData,iLength);
#else
    (void)blocking;
    const auto result=mRadio.startTransmit(iData,iLength);
#endif
    if (result == RadioError::None) {
        invalidateImmediateReply();
        logDebugP("RF admission frame_role=%u reply_role=%s cca_required=%u cca_skipped_reason=%s tx_hz=%lu duty_admission=accepted",
            unsigned(intent),ioHomeReplyRoleName(qualified?allowedRole:IoHomeReplyRole::None),ccaRequired,debugBypass?"debug_bench":intent==IoHomeTransmitIntent::ImmediateReply?"qualified_reply":"none",
            (unsigned long)IOHC_FREQUENCIES[mCurrentFreqIdx]);
        if (mCurrentCmd.active) mCurrentCmd.statusPollRfStarted=true;
        // Authoritative accounting event: charge at acceptance, never at TX_DONE.
        // Includes queued/direct/pairing/1W/continuations, lost IRQs and aborts.
        mRfDutyBudget.advance(millis()); // charge at acceptance even across a programming-time boundary
        mRfDutyBudget.charge(IOHC_FREQUENCIES[mCurrentFreqIdx], airtime);
        if(mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Discover2ERequest&&mCurrentCmd.destNodeId==mVerification.node)mVerification.usedMs=mRfDutyBudget.used(IOHC_FREQUENCIES[mCurrentFreqIdx]);
        if(admittedBypass&&!mChallengeCritical)logInfoP("RF TX benchBypass=%u simulationBypass=%u frequency=%lu preamble=%u frameSize=%u airtimeMs=%lu totalMs=%lu session=%lu",
            admittedMode==IoHomeRfAccessPolicy::Mode::BenchUnlimited,
            admittedMode==IoHomeRfAccessPolicy::Mode::SimulationUnlimited,
            (unsigned long)IOHC_FREQUENCIES[mCurrentFreqIdx],mCurrentTxPreambleSymbols,iLength,(unsigned long)airtime,
            (unsigned long)mRfDutyBudget.used(IOHC_FREQUENCIES[mCurrentFreqIdx]),(unsigned long)mRfAccessPolicy.sessionId());
        observeBatteryDiagnostic(mCurrentCmd,IoHomeBatteryDiagnostic::State::RfStarted);
        ++mRfCounters.transmittedPackets;
        mQueuedTxDoneObserved=false;
        mQueuedTxWireLength=iLength;
        mQueuedTxFrame=frame;
        if (twoWay) {
            ++mTwoWayTxId;
            if (!mCurrentCmd.active && (frame.ctrlByte0&IOHC_CTRL0_START)) ++mTwoWaySessionId;
            mResponseTimeoutRecorded=false;
            mAttemptTimeoutTrace=0;
            mDamagedFirstReply=false;
            mAttemptTxStartUs=micros(); mAttemptTxDoneUs=0; mAttemptRxReadyUs=0;
            mAttemptTxDoneValid=false;
            if (mCurrentCmd.active && !mAuthResponseSent && frame.commandId!=IoHomeCommand::ChallengeResponse) {
                mExchangeRequestFrame=frame; mExchangeRequestWireLength=iLength;
                mExchangeRequestSessionId=mTwoWaySessionId;
                mExchangeRequestFrequency=mCurrentFreqIdx;
                beginResponseTimingAttempt();
                selectDirectedResponseTimeout(frame.ctrlByte1);
            }
            recordTwoWayTrace("tx_started",frame,iLength);
            std::memcpy(mAttemptTxPayload,twoWayTracePoint(mTwoWayTraceCount).payload,sizeof(mAttemptTxPayload));
            if(!mChallengeCritical)logDebugP("2W accepted localTX=%llu session=%llu attempt=%u preamble=%u belief=%s TXfreq=%lu timeout=%u LBT=%s duty=%lu/%lu ms",
                (unsigned long long)mTwoWayTxId,(unsigned long long)mTwoWaySessionId,
                mCurrentCmd.retries+1,mCurrentTxPreambleSymbols,
                twoWayWakeBeliefName(mCurrentCmd.twoWayPreamblePlan.belief),
                (unsigned long)IOHC_FREQUENCIES[mCurrentFreqIdx],mResponseTimeoutMs,
                twoWayTracePoint(mTwoWayTraceCount).lbtResult,
                (unsigned long)mRfDutyBudget.used(IOHC_FREQUENCIES[mCurrentFreqIdx]),
                (unsigned long)IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(IOHC_FREQUENCIES[mCurrentFreqIdx])));
        }
    }
    if(result!=RadioError::None&&result!=RadioError::Busy){invalidateImmediateReply();mRfAccessPolicy.off();}
    // Rejected candidates have no new TX identity and no attempt snapshot.

    return result;
}

IoHomeController::OneWaySequenceDiagnostics IoHomeController::oneWaySequenceDiagnostics(uint8_t channel) const
{
    OneWaySequenceDiagnostics d{};
    if(channel>=16 || !mModule) return d;
    auto *profile=oneWayProfileForChannel(mModule->getChannel(channel));
    if(!profile || !profile->is1W()) return d;
    const uint8_t owner=channelIndexFor(profile);
    if(owner>=16)return d;
    d.valid=true;d.ownerChannel=owner;d.node=profile->getOneWayControllerNodeId();
    d.identityRevision=profile->productContextRevision();d.current=profile->getSequence1W();
    const bool sameIdentity=mReservationNodes[owner]==d.node&&
        !std::memcmp(mReservationKeys[owner],profile->getOneWayControllerKey(),16);
    d.durableKnown=sameIdentity&&mReservationDurableKnown[owner];
    d.durableHighWater=d.durableKnown?mReservationDurableWatermarks[owner]:0;
    const uint16_t unused=static_cast<uint16_t>(d.durableHighWater-d.current);
    d.reservedUnused=d.durableKnown&&unused<0x8000?unused:0;
    d.skippedOnRestore=sameIdentity?mReservationSkipped[owner]:0;
    d.possibleDesynchronization=sameIdentity&&mReservationPossibleDesync[owner];
    return d;
}

bool IoHomeController::resyncOneWayCounter(uint8_t channel,uint32_t expectedNode,uint16_t lastUsed,bool confirmed)
{
    if(!confirmed||!idleForManagedOperation()||!mModule||channel>=16||mReservationFailed||
       lastUsed>=UINT16_MAX-IOHC_1W_SEQUENCE_RESERVE_WINDOW)return false;
    auto *profile=oneWayProfileForChannel(mModule->getChannel(channel));
    if(!profile||!profile->is1W()||!profile->hasOneWayControllerIdentity()||
       profile->getOneWayControllerNodeId()!=expectedNode)return false;
    const uint8_t owner=channelIndexFor(profile);
    if(owner>=16||lastUsed<=profile->getSequence1W()||lastUsed<=profile->getReservedSequence1W())return false;
    const auto *key=profile->getOneWayControllerKey();uint16_t durable=0;
    const auto loaded=mReservationJournal.load(owner,expectedNode,key,durable);
    if(loaded!=IoHomeDurableReservation::Load::Empty&&loaded!=IoHomeDurableReservation::Load::Found)return false;
    if(loaded==IoHomeDurableReservation::Load::Found&&lastUsed<=durable)return false;
    const uint16_t reserved=lastUsed+IOHC_1W_SEQUENCE_RESERVE_WINDOW;
    if(!mReservationJournal.commit(owner,expectedNode,key,reserved)) {
        mReservationFailed=true;mOneWayRecovery=OneWayRecovery::CommitFailed;return false;
    }
    profile->setSequence1W(lastUsed);profile->setReservedSequence1W(reserved);
    mReservationNodes[owner]=expectedNode;std::memcpy(mReservationKeys[owner],key,16);
    mReservationLoaded[owner]=true;mReservationWatermarks[owner]=reserved;
    mReservationDurableKnown[owner]=true;mReservationDurableWatermarks[owner]=reserved;
    mReservationPossibleDesync[owner]=true; // motor acceptance still unconfirmed
    openknx.flash.save(true);
    return true;
}

bool IoHomeController::nextSequence1W(IoHomecontrolChannel *iProfile, bool iForceFlashSave, uint16_t &sequence)
{
    if (!iProfile || mReservationFailed)
        return false;

    const uint8_t lOwner = channelIndexFor(iProfile);
    if (lOwner >= 16) { mReservationFailed = true; mOneWayRecovery=OneWayRecovery::OwnerUnavailable; return false; }
    const uint32_t lNode = iProfile->getOneWayControllerNodeId();
    const uint8_t *lKey = iProfile->getOneWayControllerKey();
    const auto manufacturer = iProfile->getOneWayControllerManufacturer();
    const bool noWrap = manufacturer == uint8_t(IoHomeManufacturer::Somfy) ||
                        manufacturer == uint8_t(IoHomeManufacturer::Unknown);
    if (!mReservationLoaded[lOwner] || mReservationWatermarks[lOwner] != iProfile->getReservedSequence1W() ||
        mReservationNodes[lOwner] != lNode ||
        std::memcmp(mReservationKeys[lOwner], lKey, 16))
    {
        uint16_t lWatermark=0;
        const auto lLoad=mReservationJournal.load(lOwner,lNode,lKey,lWatermark);
        if (lLoad==IoHomeDurableReservation::Load::DifferentIdentity ||
            lLoad==IoHomeDurableReservation::Load::Corrupt ||
            lLoad==IoHomeDurableReservation::Load::Unavailable)
        { mReservationFailed=true;
          mOneWayRecovery=lLoad!=IoHomeDurableReservation::Load::Unavailable ?
              OneWayRecovery::JournalCorrupt : OneWayRecovery::StoreUnavailable;
          return false; }
        mReservationDurableKnown[lOwner]=lLoad==IoHomeDurableReservation::Load::Found;
        mReservationDurableWatermarks[lOwner]=mReservationDurableKnown[lOwner]?lWatermark:0;
        if (lLoad==IoHomeDurableReservation::Load::Found) {
            mReservationPossibleDesync[lOwner]=true;
            // A same-key reimport/reset cannot move below the durable floor.
            const uint16_t current=iProfile->getSequence1W();
            if (noWrap ? current < lWatermark : static_cast<uint16_t>(current-lWatermark)>=0x8000) {
                const uint16_t skipped=static_cast<uint16_t>(lWatermark-current);
                mReservationSkipped[lOwner]+=skipped;
                // Even a smaller gap can exceed an unknown receiver watermark.
                mReservationPossibleDesync[lOwner]=true;
                iProfile->setSequence1W(lWatermark);
            }
        }
        mReservationNodes[lOwner]=lNode; std::memcpy(mReservationKeys[lOwner],lKey,16);
        mReservationLoaded[lOwner]=true;
    }
    if (noWrap && iProfile->getSequence1W() == UINT16_MAX) {
        mOneWayRecovery = OneWayRecovery::SequenceExhausted;
        logInfoP("1W sequence_exhausted on owner ch%u. Create and explicitly enroll a new identity.", lOwner + 1);
        return false;
    }
    if (mOneWayRecovery == OneWayRecovery::SequenceExhausted)
        mOneWayRecovery = OneWayRecovery::Ready;
    bool lFlashSaveRequired = false;
    const uint16_t lUsedSequence = iProfile->incrementSequence1W(iForceFlashSave, lFlashSaveRequired, noWrap);
    const uint16_t lNextSequence = static_cast<uint16_t>(lUsedSequence + 1U);
    const uint16_t lReservedSequence = iProfile->getReservedSequence1W();
    mReservationWatermarks[lOwner]=lReservedSequence;

    if (lFlashSaveRequired) {
        if(!mReservationJournal.commit(lOwner,lNode,lKey,lReservedSequence)) {
            mReservationFailed=true;mOneWayRecovery=OneWayRecovery::CommitFailed;
        } else {
            mReservationDurableWatermarks[lOwner]=lReservedSequence;
            mReservationDurableKnown[lOwner]=true;
        }
    }
    // Sticky fail-closed; never transmit a RAM-only reservation.
    if (lFlashSaveRequired)
        // A suppressed save would make the new reservation RAM-only and allow
        // counter reuse after restart. Window renewal must bypass the throttle.
        openknx.flash.save(true);

    if (mPairDiagnosticTraceEnabled)
    {
        logInfoP("1w seq: used=0x%04X next=0x%04X reserved=0x%04X saved=%u",
                 static_cast<unsigned>(lUsedSequence),
                 static_cast<unsigned>(lNextSequence),
                 static_cast<unsigned>(lReservedSequence),
                 lFlashSaveRequired ? 1U : 0U);
    }

    sequence = lUsedSequence;
    return !mReservationFailed;
}

void IoHomeController::logDiscoveryTimingTrace(const char *iReason, unsigned long iListenElapsedMs) const
{
    if (!mPairDiagnosticTraceEnabled)
        return;

    const auto lDeltaUs = [](uint32_t iStartUs, uint32_t iEndUs) -> unsigned long
    {
        if (iStartUs == 0 || iEndUs == 0 || iEndUs < iStartUs)
            return 0UL;
        return static_cast<unsigned long>(iEndUs - iStartUs);
    };

#if defined(RADIO_SX1262)
    const unsigned long lTxBusyHits = static_cast<unsigned long>(mRadio.txBusyHighHitCount());
    const unsigned long lTxBusyTotalUs = static_cast<unsigned long>(mRadio.txBusyHighTotalUs());
    const unsigned long lTxBusyMaxUs = static_cast<unsigned long>(mRadio.txBusyHighMaxUs());
    const RadioSX1262TxBusyTrace lTxBusyTrace = mRadio.txBusyTrace();
#else
    const unsigned long lTxBusyHits = 0UL;
    const unsigned long lTxBusyTotalUs = 0UL;
    const unsigned long lTxBusyMaxUs = 0UL;
#endif

    const uint8_t lTxFreqIdx = mDiscoverySPE ? speDiscoveryFrequencyIndex(mPairingFreqIdx) : mPairingFreqIdx;
    logInfoP("PairDiag: discovery order=%u txFreqIdx=%u txFreq=%luHz rxFreqIdx=%u rxFreq=%luHz %s prepFreq=%luus prepPre=%luus txLaunch=%luus txDone=%luus rxReady=%luus listen=%lums overshoot=%lums rxBusy=%lu txBusyHits=%lu txBusyTotal=%luus txBusyMax=%luus",
             static_cast<unsigned>(mPairingFreqIdx),
             static_cast<unsigned>(lTxFreqIdx),
             static_cast<unsigned long>(IOHC_FREQUENCIES[lTxFreqIdx]),
             static_cast<unsigned>(mCurrentFreqIdx),
             static_cast<unsigned long>(IOHC_FREQUENCIES[mCurrentFreqIdx]),
             iReason,
             lDeltaUs(mDiscoveryTimingTrace.hopStartUs, mDiscoveryTimingTrace.freqReadyUs),
             lDeltaUs(mDiscoveryTimingTrace.freqReadyUs, mDiscoveryTimingTrace.preambleReadyUs),
             lDeltaUs(mDiscoveryTimingTrace.preambleReadyUs, mDiscoveryTimingTrace.txStartUs),
             lDeltaUs(mDiscoveryTimingTrace.txStartUs, mDiscoveryTimingTrace.txDoneUs),
             lDeltaUs(mDiscoveryTimingTrace.txDoneUs, mDiscoveryTimingTrace.rxReadyUs),
             iListenElapsedMs,
             (iListenElapsedMs > mDiscoveryBudgetMs)
                 ? (iListenElapsedMs - mDiscoveryBudgetMs) : 0UL,
             static_cast<unsigned long>(mDiscoveryTimingTrace.rxBusyCount),
             lTxBusyHits,
             lTxBusyTotalUs,
             lTxBusyMaxUs);
    logInfoP("PairDiag: SPE timing sweep=%u pass=%s rotations=%lu packets=%lu firstPreambleUs=%lu firstSyncUs=%lu lastPacketUs=%lu maxLoopUs=%lu maxRxHotPathUs=%lu maxDeferredProcessingUs=%lu preambleHold=%lu syncHold=%lu pendingOverflow=%lu",
             static_cast<unsigned>(mDiscoverySweep + 1U),
             (mDiscoverySweep & 1U) == 0 ? "low-power" : "always-alive",
             static_cast<unsigned long>(mDiscoveryTimingTrace.rotations),
             static_cast<unsigned long>(mDiscoveryTimingTrace.packets),
             static_cast<unsigned long>(mDiscoveryTimingTrace.firstPreambleUs),
             static_cast<unsigned long>(mDiscoveryTimingTrace.firstSyncUs),
             static_cast<unsigned long>(mDiscoveryTimingTrace.lastPacketUs),
             static_cast<unsigned long>(mDiscoveryTimingTrace.maxLoopUs),
             static_cast<unsigned long>(mDiscoveryTimingTrace.maxRxHotPathUs),
             static_cast<unsigned long>(mDiscoveryTimingTrace.maxProcessingUs),
             static_cast<unsigned long>(mDiscoveryTimingTrace.preambleHolds),
             static_cast<unsigned long>(mDiscoveryTimingTrace.syncHolds),
             static_cast<unsigned long>(mPendingDiscoveryOverflow));

#if defined(RADIO_SX1262)
    logInfoP("PairDiag: discovery busy hop=%u irq=%lu/%luus status=%lu/%luus clear=%lu/%luus standby=%lu/%luus rx=%lu/%luus other=%lu/%luus",
             static_cast<unsigned>(mPairingFreqIdx),
             static_cast<unsigned long>(lTxBusyTrace.irqHits),
             static_cast<unsigned long>(lTxBusyTrace.irqTotalUs),
             static_cast<unsigned long>(lTxBusyTrace.statusHits),
             static_cast<unsigned long>(lTxBusyTrace.statusTotalUs),
             static_cast<unsigned long>(lTxBusyTrace.clearIrqHits),
             static_cast<unsigned long>(lTxBusyTrace.clearIrqTotalUs),
             static_cast<unsigned long>(lTxBusyTrace.standbyHits),
             static_cast<unsigned long>(lTxBusyTrace.standbyTotalUs),
             static_cast<unsigned long>(lTxBusyTrace.rxHits),
             static_cast<unsigned long>(lTxBusyTrace.rxTotalUs),
             static_cast<unsigned long>(lTxBusyTrace.otherHits),
             static_cast<unsigned long>(lTxBusyTrace.otherTotalUs));
#endif
}

IoHomeController::IoHomeRadioHealth IoHomeController::radioHealth() const
{
    IoHomeRadioHealth lHealth = {};
    lHealth.initialized = mRadio.isInitialized();
    lHealth.radioState = mRadio.state();
    lHealth.controllerState = mState;
    lHealth.passiveMode = mPassiveMode;
    lHealth.networkScanActive = mNetworkScanActive;
    lHealth.rxScanEnabled = mRxScanEnabled;
    lHealth.preambleDetected = mRadio.isPreambleDetected();
    lHealth.currentFreqIdx = mCurrentFreqIdx;
    lHealth.lastResponseFreqIdx = mLastResponseFreqIdx;
    lHealth.lastRssi = mRadio.lastRssi();
    lHealth.currentRssi = 0;
    lHealth.currentRssiValid = const_cast<Radio &>(mRadio).currentRssi(lHealth.currentRssi);
    lHealth.initError = 0;
    lHealth.initStatusByte = 0;
    lHealth.initCommandStatus = 0;
    lHealth.initDeviceErrors = 0;
    lHealth.lastDeviceErrors = 0;
    lHealth.tcxoStartupDelayUs = 0;
    lHealth.tcxoStartupAttempts = 0;
    lHealth.rfSwitchConfig = 0;
    lHealth.busyTimedOut = false;
    lHealth.txStartCount = 0;
    lHealth.txDoneCount = 0;
    lHealth.rxStartCount = 0;
    lHealth.irqCount = 0;
    lHealth.preambleIrqCount = 0;
    lHealth.syncWordIrqCount = 0;
    lHealth.rxDoneCount = 0;
    lHealth.crcErrorCount = 0;
    lHealth.timeoutCount = 0;
    lHealth.irqPollHitCount = 0;
    lHealth.preambleOnlyIrqCount = 0;
    lHealth.rxReadFailCount = 0;
    lHealth.rxFifoOverrunCount = 0;
    lHealth.rxFifoEmptyCount = 0;
    lHealth.rxParseFailCount = mRxParseFailCount;
    lHealth.lastRxLen = 0;
    lHealth.lastRxIrqStatus = 0;
    lHealth.lastIrqStatus = 0;
    lHealth.lastOpStatusBefore = 0;
    lHealth.lastOpStatusAfter = 0;
    lHealth.lastTxSetStatus = 0;
    lHealth.lastTxIrqImmediate = 0;
#if defined(RADIO_SX1262) && !defined(TEST_NATIVE)
    lHealth.initError = static_cast<uint8_t>(mRadio.initError());
    lHealth.initStatusByte = mRadio.initStatusByte();
    lHealth.initCommandStatus = mRadio.initCommandStatus();
    lHealth.initDeviceErrors = mRadio.initDeviceErrors();
    lHealth.lastDeviceErrors = mRadio.lastDeviceErrors();
    lHealth.tcxoStartupDelayUs = mRadio.tcxoStartupDelayUs();
    lHealth.tcxoStartupAttempts = mRadio.tcxoStartupAttempts();
    lHealth.rfSwitchConfig = mRadio.rfSwitchConfig();
    lHealth.busyTimedOut = mRadio.busyTimedOut();
    lHealth.txStartCount = mRadio.txStartCount();
    lHealth.txDoneCount = mRadio.txDoneCount();
    lHealth.rxStartCount = mRadio.rxStartCount();
    lHealth.irqCount = mRadio.irqCount();
    lHealth.preambleIrqCount = mRadio.preambleIrqCount();
    lHealth.syncWordIrqCount = mRadio.syncWordIrqCount();
    lHealth.rxDoneCount = mRadio.rxDoneCount();
    lHealth.crcErrorCount = mRadio.crcErrorCount();
    lHealth.timeoutCount = mRadio.timeoutCount();
    lHealth.irqPollHitCount = mRadio.irqPollHitCount();
    lHealth.preambleOnlyIrqCount = mRadio.preambleOnlyIrqCount();
    lHealth.rxReadFailCount = mRadio.rxReadFailCount();
    lHealth.lastIrqStatus = mRadio.lastIrqStatus();
    lHealth.lastOpStatusBefore = mRadio.lastOpStatusBefore();
    lHealth.lastOpStatusAfter = mRadio.lastOpStatusAfter();
    lHealth.lastTxSetStatus = mRadio.lastTxSetStatus();
    lHealth.lastTxIrqImmediate = mRadio.lastTxIrqImmediate();
#elif defined(TEST_NATIVE)
    lHealth.txStartCount = mRadio.txStartCount();
    lHealth.txDoneCount = mRadio.txDoneCount();
    lHealth.rxStartCount = mRadio.rxStartCount();
    lHealth.irqCount = mRadio.irqCount();
    lHealth.preambleIrqCount = mRadio.preambleIrqCount();
    lHealth.syncWordIrqCount = mRadio.syncWordIrqCount();
    lHealth.rxDoneCount = mRadio.rxDoneCount();
    lHealth.crcErrorCount = mRadio.crcErrorCount();
    lHealth.lastIrqStatus = mRadio.lastIrqStatus();
    lHealth.lastRxLen = mRadio.testLastRxLen();
#elif defined(RADIO_SX1276)
    lHealth.txStartCount = mRadio.txStartCount();
    lHealth.txDoneCount = mRadio.txDoneCount();
    lHealth.rxStartCount = mRadio.rxStartCount();
    lHealth.irqCount = mRadio.irqCount();
    lHealth.irqPollHitCount = mRadio.rxPayloadReadyPollCount();
    lHealth.rxFifoOverrunCount = mRadio.rxFifoOverrunCount();
    lHealth.rxFifoEmptyCount = mRadio.rxFifoEmptyCount();
    lHealth.crcErrorCount = mRadio.rxCrcFailCount();
    lHealth.lastRxLen = mRadio.lastRxLen();
    lHealth.lastRxIrqStatus = mRadio.lastRxIrqStatus();
    lHealth.lastIrqStatus = mRadio.lastIrqStatus();
    lHealth.lastOpStatusBefore = mRadio.lastOpStatusBefore();
    lHealth.lastOpStatusAfter = mRadio.lastOpStatusAfter();
    lHealth.lastTxSetStatus = mRadio.lastTxSetStatus();
    lHealth.lastTxIrqImmediate = mRadio.lastTxIrqImmediate();
#endif

    uint8_t lDepth = 0;
    if (mQueueHead >= mQueueTail)
        lDepth = mQueueHead - mQueueTail;
    else
        lDepth = IOHC_CMD_QUEUE_SIZE - mQueueTail + mQueueHead;
    lHealth.queueDepth = lDepth;

    uint32_t lAccum = 0;
    for (uint8_t i = 0; i < IOHC_NUM_FREQUENCIES; i++)
        if (mRfDutyBudget.used(IOHC_FREQUENCIES[i]) > lAccum)
            lAccum = mRfDutyBudget.used(IOHC_FREQUENCIES[i]);
    const uint64_t dutyPermille=(uint64_t(lAccum)*1000U)/IOHC_DUTY_CYCLE_WINDOW_MS;
    lHealth.dutyPermille=static_cast<uint16_t>(dutyPermille>UINT16_MAX?UINT16_MAX:dutyPermille);
    return lHealth;
}

bool IoHomeController::configureCarrierSense(bool adaptive, int16_t fixed)
{
    if (!idleForManagedOperation() || fixed < -110 || fixed > -75)
        return false;
    if (adaptive && !mAdaptiveCca) {
        mAdaptiveCca.reset(new (std::nothrow) IoHomeAdaptiveCca);
        if (!mAdaptiveCca) return false;
    }
    if (!adaptive) mAdaptiveCca.reset();
    mFixedCcaThreshold = fixed;
    return true;
}

int16_t IoHomeController::carrierSenseThreshold() const
{
    return mAdaptiveCca ? mAdaptiveCca->threshold(millis(), mFixedCcaThreshold) : mFixedCcaThreshold;
}

// --- Main loop ---

void IoHomeController::loop()
{
    if(mState!=ControllerState::ProcessResponse&&mState!=ControllerState::TxInProgress)mChallengeCritical=false;
    if(mReplyGrant && mState!=mReplyState)invalidateImmediateReply();
    if(mInboundActive && (!inboundStatusContextValid() ||
        (mState!=ControllerState::AuthSendChallenge && mState!=ControllerState::AuthWaitResponse &&
         mState!=ControllerState::StatusAckSend && mState!=ControllerState::StatusAckTxWait))) {
        const bool owned=mState==ControllerState::AuthSendChallenge || mState==ControllerState::AuthWaitResponse ||
            mState==ControllerState::StatusAckSend || mState==ControllerState::StatusAckTxWait;
        clearInboundStatus("identity_or_state_changed");
        if(owned){mRadio.standby();mState=ControllerState::Idle;startReceive();}
    }
    serviceControllerKeyPull();
    serviceRemoteSettling();
    serviceAtlantic();
    if(mCurrentCmd.active&&(mCurrentCmd.atlanticToken||(mCurrentCmd.heatingToken&&mCurrentCmd.heatingData[3]==0x10))&&uint32_t(millis()-mExchangeStartMs)>=15000U){
        notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::SessionExhausted);
        mCurrentCmd.active=false;mState=ControllerState::Idle;
    }
    serviceFavorites();
    serviceHeating();
    serviceLimitationRefresh();
    serviceRainOverrides();
    for(uint8_t c=0;c<16;++c) {
        auto &state=mRainStates[c];
        if(!state.node)continue;
        if(!sampleIdentityMatches(c,state.node,state.key,state.revision)||std::memcmp(state.systemKey,mSystemKey,16)) {
            state={};continue;
        }
        if(!state.evidence.recent(millis())) {
            state.evidence.hasRainEvidence=false;state.evidence.limitedByRain=false;
            state.evidence.rule=RainLimitationRule::None;
        }
        if(state.errorValid&&uint32_t(millis()-state.errorMs)>=IOHC_LIMITATION_FRESH_MS)state.errorValid=false;
        if(state.predictionValid&&uint32_t(millis()-state.predictionMs)>IOHC_RAIN_EVIDENCE_HOLD_MS)state.predictionValid=false;
    }
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    if(idleForManagedOperation()&&(!mModule||mModule->managementRequestsAllowed())&&mRadio.superviseIdleReceive(millis())){
        mRxScanLastSwitch=micros();
    }
#endif
    if (mAdaptiveCca && mAdaptiveCca->due(mCurrentFreqIdx, millis()) &&
        idleForManagedOperation() && mRadio.state() == RadioState::Receiving &&
        uint32_t(micros() - mRxScanLastSwitch) >= 1000U &&
        !mRadio.isPreambleDetected() && !mRadio.isSyncDetected()) {
        int16_t rssi = 0;
        if (mRadio.currentRssi(rssi)) mAdaptiveCca->sample(mCurrentFreqIdx, millis(), rssi);
    }
    if(idleForManagedOperation()&&mRadio.state()==RadioState::Receiving&&mHostRadioPolicy.due(millis())){int16_t rssi=0;bool valid=mRadio.currentRssi(rssi);mHostRadioPolicy.sample(mCurrentFreqIdx,rssi,valid);}
    if(mReceiveConfiguration.active()) {
        const auto *channel=mModule?mModule->getChannel(mRcmChannel):nullptr;
        if(std::memcmp(mRcmGlobalKey,mSystemKey,16))mReceiveConfiguration.cancel();
        if(channel)mReceiveConfiguration.bound(channel->getNodeId(),channel->getEncryptionKey(),channel->productContextRevision());
        else mReceiveConfiguration.cancel();
        mReceiveConfiguration.tick(millis());
    }
    serviceObjectRead();
    serviceNaiaControl();
    if (!mNaiaControl.pending()) serviceAtlanticPolls();
#ifndef TEST_NATIVE
    if (!mNaiaControl.pending()) serviceApplianceReadings();
#endif
    serviceSolarSensors();
    serviceAtlanticRegisterRead();
    serviceMalicioClocks();
    serviceAllureClocks();
    serviceBatteryObjects();
    serviceDynamicActuators();
    if (!mRadio.isInitialized())
        return;

    if (mState == ControllerState::Idle && mDiscoveryMetadataDirty &&
        !mKeyExtractArmed)
    {
        openknx.flash.save();
        mDiscoveryMetadataDirty = false;
    }

    if (mState == ControllerState::DiscoveryListening)
    {
        const uint32_t lNowUs = micros();
        if (mDiscoveryLoopStartedUs != 0)
        {
            const uint32_t lLoopUs = lNowUs - mDiscoveryLoopStartedUs;
            if (lLoopUs > mDiscoveryTimingTrace.maxLoopUs)
                mDiscoveryTimingTrace.maxLoopUs = lLoopUs;
        }
        mDiscoveryLoopStartedUs = lNowUs;
    }

    mRfDutyBudget.advance(millis());
    mRfAccessPolicy.advance(millis());
    if(!mRadio.isInitialized())mRfAccessPolicy.off();

    if (mPassiveKeySniffStatus == PassiveKeySniffStatus::Listening &&
        mPassiveKeySniffTimeoutMs > 0 &&
        millis() - mPassiveKeySniffStartedAt >= mPassiveKeySniffTimeoutMs)
    {
        mPassiveKeySniffStatus = PassiveKeySniffStatus::Timeout;
        mPassivePairNodeId = 0;
        mPassiveChallengeValid = false;
        memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));
        if (mPassiveMode && !mNetworkScanActive)
        {
            mPassiveMode = false;
            mState = ControllerState::Idle;
            startReceive();
        }
    }

    if (mKeyExtractArmed &&
        mKeyExtractTimeoutMs > 0 &&
        millis() - mKeyExtractArmedAt >= mKeyExtractTimeoutMs)
    {
        logInfoP("KeyExtract: timeout state=%s", stateName(mKeyExtractState));
        mKeyExtractStatus = KeyExtractStatus::Timeout;
        stopKeyExtraction();
    }

    if (mKeyExtractArmed && mKeyExtractGraceDeadlineMs != 0 &&
        static_cast<int32_t>(millis() - mKeyExtractGraceDeadlineMs) >= 0)
    {
        logInfoP("KeyExtract: post-extraction grace elapsed state=%s", stateName(mKeyExtractState));
        stopKeyExtraction();
    }

    if (mKeyExtractArmed && mKeyExtractHoldDeadlineMs != 0 &&
        static_cast<int32_t>(millis() - mKeyExtractHoldDeadlineMs) >= 0)
    {
        logInfoP("KeyExtract: responder listen window elapsed state=%s", stateName(mKeyExtractState));
        mKeyExtractHoldDeadlineMs = 0;
    }

    if (mKeyExtractArmed && mKeyExtractReplyLen != 0)
    {
        serviceKeyExtractReply();
        if (mKeyExtractReplyLen != 0 && mKeyExtractReplyPhase != 0)
            return;
    }

    if (mOneWayKeyReceiveActive &&
        mOneWayKeyReceiveTimeoutMs > 0 &&
        millis() - mOneWayKeyReceiveStartedAt >= mOneWayKeyReceiveTimeoutMs)
    {
        mOneWayKeyReceiveStatus = OneWayKeyReceiveStatus::Timeout;
        logInfoP("1W key receive: timeout, no SendKey1W (0x30) captured");
        stopOneWayKeyReceive();
    }

    // Multi-frequency RX scanning: cycle through frequencies only while listening.
    // TX-side paths explicitly select their protocol channel before transmitting.
    if (mState == ControllerState::Idle)
    {
        if(mControllerImport.active()&&mControllerImport.stage()!=IoHomeControllerKeyImport::Stage::Pulling) { /* directed proof holds its received channel */ }
        else if (keyExtractAwaitingReply())
            serviceKeyExtractChannelHold();
        else
            serviceBackgroundRxScan();
    }
    else if (mState == ControllerState::PassiveListening)
    {
        serviceBackgroundRxScan();
    }

    if (isPairDiagnosticState(mState) &&
        mPairingTelemetry.outcome == PairingOutcome::InProgress &&
        (mPairKeyOwner != mOwnNodeId || memcmp(mPairSessionKey,mSystemKey,16)))
    {
        if (mPairing2WMode == Pairing2WMode::AtlanticPull || mPairing2WMode == Pairing2WMode::PullKey || mPairing2WMode == Pairing2WMode::LaunchKeyTransfer)
            finishPullKeyDiagnostic(PullKeyResult::Unproven);
        else {
            recordPairingDiagnostic(PairingOutcome::KeyExchangeFailure,"pairing-identity-or-key-changed");
            mState = ControllerState::PairFailed;
        }
    }

    // Check for incoming packets in any state
    if (mRadio.isPacketAvailable())
    {
        const auto receivedRadioState=mRadio.state();
#if defined(RADIO_SX1262) && defined(IOHC_SX1262_REPAIR_CHALLENGE) && !defined(TEST_NATIVE)
        const auto *repairChannel = mCurrentCmd.active ? channelForQueueEntry(mCurrentCmd) : nullptr;
        if (mState == ControllerState::WaitResponse && repairChannel && repairChannel->isPaired() &&
            !repairChannel->is1W() && repairChannel->getNodeId() == mCurrentCmd.destNodeId &&
            !mSawChallenge && !mWaitingFinalResponse && !mAuthResponseSent && !mCurrentCmd.hadAuthenticatedAccept &&
            mCurrentCmd.command == IoHomeCommand::Private && mCurrentCmd.param == 3 &&
            !mPassiveMode && !mGatewayMode && !mKeyExtractArmed && !mNetworkScanActive &&
            !mOneWayKeyReceiveActive && !mControllerImport.active() && !twoWayIdentityCollision() &&
            mRetryAtMs == 0 && mCurrentFreqIdx == mExchangeRequestFrequency &&
            uint32_t(millis() - mStateTimer) < mResponseTimeoutMs)
            mRadio.armChallengeRepair(mCurrentCmd.destNodeId, mOwnNodeId);
#endif
        uint8_t lLen = mRadio.readPacket(mRxBuffer, sizeof(mRxBuffer));
#if defined(RADIO_SX1262) && defined(IOHC_SX1262_REPAIR_CHALLENGE) && !defined(TEST_NATIVE)
        if (lLen && mRadio.lastRepairedChallengeBit() != 0xFF) {
            // Skip unsolicited observations and identity evidence entirely.
            // Only the already armed first-response path gets this challenge.
            if (mRxFrame.deserialize(mRxBuffer, lLen) &&
                mRxFrame.commandId == IoHomeCommand::ChallengeRequest &&
                mRxFrame.getSrcNodeId() == mCurrentCmd.destNodeId && mRxFrame.getDestNodeId() == mOwnNodeId) {
                ++mRfCounters.repairedChallenges;
                mRxRawLen = lLen;
                mLastRxReadUs = micros();
                mLastRxReadMs = millis();
                mLastResponseFreqIdx = mCurrentFreqIdx;
                mChallengeCritical = true;
                invalidateImmediateReply();
                recordTwoWayTrace("rx_repaired_challenge", mRxFrame, lLen);
                mState = ControllerState::ProcessResponse;
                processResponse();
            }
            return;
        }
#endif
#if defined(RADIO_SX1262) && defined(IOHC_SX1262_DAMAGED_REPLY_RETRY) && !defined(TEST_NATIVE)
        if (!lLen && mState == ControllerState::WaitResponse && mCurrentCmd.active &&
            !mSawChallenge && !mWaitingFinalResponse && !mAuthResponseSent &&
            mCurrentCmd.command == IoHomeCommand::Private && mCurrentCmd.param == 3 &&
            !mPassiveMode && !mGatewayMode && !mKeyExtractArmed && !mNetworkScanActive &&
            !mOneWayKeyReceiveActive && !mCurrentCmd.hadAuthenticatedAccept && mRetryAtMs == 0 &&
            mCurrentCmd.retries + 1U < mCurrentCmd.maxAttempts &&
            mCurrentFreqIdx == mExchangeRequestFrequency &&
            uint32_t(millis() - mStateTimer) < mResponseTimeoutMs &&
            mRadio.lastDamagedChallenge().matches(mCurrentCmd.destNodeId, mOwnNodeId)) {
            mDamagedFirstReply = true;
            processWaitResponse();
            return;
        }
#endif
        if (lLen && (mRxBuffer[0] & IOHC_CTRL0_MODE_1W) &&
            mState == ControllerState::ProcessResponse && mReplyRole == IoHomeReplyRole::OutboundAnswer) {
            // Retry preparation with the original challenge, its timestamps
            // and grant. A remote copy cannot replace that pending response.
            IoHomeFrame remote;
            if (remote.deserialize(mRxBuffer, lLen)) {
                const auto received = static_cast<uint32_t>(millis());
                if (mOneWayInbox.observe(remote, received))
                    mOneWayInbox.push({remote, received, mRadio.lastRssi(), mCurrentFreqIdx});
                else if (IoHomeOneWayInbox::accepts(remote) && !IoHomeOneWayInbox::requiresLinkedProof(remote))
                    settleRemoteActivity(remote.getSrcNodeId());
                processResponse();
                return;
            }
        }
        mLastRxReadUs=micros();
        mRxRawLen = lLen;
        mLastRxReadMs=millis();
        bool lParsed = (lLen > 0 && mRxFrame.deserialize(mRxBuffer, lLen));
        const bool oneWayFrame = lParsed && (mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W);
        const bool oneWayActivity = oneWayFrame && IoHomeOneWayInbox::accepts(mRxFrame);
        // An unrelated remote copy must not revoke a pending 3D/72 reply grant.
        if(!oneWayFrame) {
            invalidateImmediateReply();
            if(mInboundActive&&mState!=ControllerState::AuthWaitResponse) {
                clearInboundStatus("new_rx");mState=ControllerState::Idle;
            }
        }

        mChallengeCritical=lParsed&&mRxFrame.commandId==IoHomeCommand::ChallengeRequest&&
            !(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)&&mRxFrame.dataLen>=6&&mCurrentCmd.active&&!mAuthResponseSent&&
            mRxFrame.getSrcNodeId()==mCurrentCmd.destNodeId&&mRxFrame.getDestNodeId()==mOwnNodeId&&mState==ControllerState::WaitResponse;
        if(mChallengeCritical&&mChallengeTimings){auto &entry=mChallengeTimings[mChallengeTimingCount++%8];entry={};
            entry.peer=mRxFrame.getSrcNodeId();entry.rxReadUs=mLastRxReadUs;entry.frequency=mCurrentFreqIdx;}
        if(lParsed) recordRadioTiming(IoHomeTimingEvent::PacketParsed);
        if(!lParsed && mInboundActive) {clearInboundStatus("malformed_rx");mState=ControllerState::Idle;startReceive();}
        if (lLen > 0 && !lParsed)
        {
            mRxParseFailCount++;++mRxScanMeasurements.parseFailures;
            if (mState == ControllerState::DiscoveryListening)
                {++mDiscoveryParseFailures;++mDiscoverySession.malformed;}
        }
        if (lParsed)
        {
            if (!(mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W))
            {
                const auto evidence = receiveEvidence(lLen);
                observeReceivedIdentity(mRxFrame, evidence, receivedRadioState);
                observeForeignObjectTransfer(mRxFrame, evidence);
            }
            if(mDynamicEventTrace) {
                const auto atlantic21=ioHomeObserveAtlantic21(mRxFrame.commandId,mRxFrame.data,mRxFrame.dataLen);
                if(atlantic21.valid)
                    logInfoP("Atlantic unknown function=21 value_raw=%02X src=%06X dst=%06X ctrl0=%02X ctrl1=%02X freq=%lu raw=%s proof=unverified source_role=unknown action=observe_only",
                        unsigned(atlantic21.value),mRxFrame.getSrcNodeId(),mRxFrame.getDestNodeId(),
                        unsigned(mRxFrame.ctrlByte0),unsigned(mRxFrame.ctrlByte1),
                        static_cast<unsigned long>(mCurrentFreqIdx<IOHC_NUM_FREQUENCIES?IOHC_FREQUENCIES[mCurrentFreqIdx]:0),hexDump(mRxFrame.data,mRxFrame.dataLen).c_str());
            }
            if(mRxFrame.commandId==IoHomeCommand::Private&&mRxFrame.dataLen==3&&mRxFrame.data[0]==3&&mRxFrame.data[1]==0&&mRxFrame.data[2]==0&&mRxFrame.getSrcNodeId()!=mOwnNodeId) {
                mForeignPollController=mRxFrame.getSrcNodeId();mForeignPollNode=mRxFrame.getDestNodeId();mForeignPollAtMs=millis();
            }
            if(mRxFrame.commandId==IoHomeCommand::PrivateResponse||mRxFrame.commandId==IoHomeCommand::StatusUpdate) {
                const bool foreign=mRxFrame.getDestNodeId()!=mOwnNodeId;
                const bool known=foreign&&mRxFrame.commandId==IoHomeCommand::PrivateResponse&&mRxFrame.getSrcNodeId()==mForeignPollNode&&mRxFrame.getDestNodeId()==mForeignPollController&&uint32_t(millis()-mForeignPollAtMs)<=2000U;
                observeStatusAttribution(mRxFrame,foreign?IoHomeStatusAttribution::Source::ForeignPassive:IoHomeStatusAttribution::Source::Unknown,known);
            }
            recordTwoWayTrace("rx_observed",mRxFrame,lLen);
            if(mModule&&!mChallengeCritical)mModule->onDiagnosticFrame(mRxFrame,mCurrentFreqIdx,mRadio.lastRssi(),millis());
            ++mRxScanMeasurements.captures;
            mRadioDiversity.activity(mCurrentFreqIdx,millis());
            const ControllerState lPairingStateBeforeRx = mState;
            if (auto *counters=activeAttemptCounters()) {
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
                const auto evidence=mRadio.lastReceiveEvidence();
                if (evidence.transportCrcValid()) ++counters->rxCrcValid;
#elif defined(RADIO_SX1262) && !defined(TEST_NATIVE)
                // readPacket returns only the PHY-validated cache or a packet
                // accepted by the enabled hardware CRC engine.
                ++counters->rxCrcValid;
#endif
                // Native queue injection has no CRC evidence; do not count it.
                if (mPairingTelemetry.outcome==PairingOutcome::InProgress && mDiscoveredNodeId &&
                    (mRxFrame.getSrcNodeId()!=mDiscoveredNodeId || mRxFrame.getDestNodeId()!=mOwnNodeId))
                    ++counters->rxWrongPeer;
            }
            // Record which frequency the response came on
            mLastResponseFreqIdx = mCurrentFreqIdx;

            observeUnknown86Frame();

            if (mPairDiagnosticTraceEnabled && !mChallengeCritical &&
                mState != ControllerState::DiscoveryListening &&
                (isPairDiagnosticState(mState) || isPairDiagnosticCommand(mRxFrame.commandId)))
            {
                tracePairDiagnosticFrame("rx", mRxFrame, mLastResponseFreqIdx, mRadio.lastRssi());
            }

            // Pairing continuation frames carry no transaction ID. Bind them to
            // the current local identity/key, RF channel and receive deadline.
            // A late packet is observed but cannot revive an expired phase.
            const bool pushWait = mState == ControllerState::PairWaitDeviceChallenge ||
                                  mState == ControllerState::PairWaitKeyTransferConfirmation;
            const bool pullRetrySend=mState==ControllerState::PairSendLaunchKeyTransfer&&mPairPullLaunchAttempts>0;
            const bool pullWait = mState == ControllerState::PairWaitLaunchKeyTransfer || pullRetrySend ||
                                  mState == ControllerState::PairWaitPullKeyChallengeResponse;
            const uint32_t pairWindow = pushWait ? 5000U :
                (mState == ControllerState::PairWaitLaunchKeyTransfer ? 1000U : IOHC_RX_TIMEOUT_MS);
            const bool recovery=isPairKeyRecoveryState();
            const bool invalidKeyContext = recovery ? !pairKeyRecoveryContextValid() ||
                mLastResponseFreqIdx!=mPairPushFrequency || (mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) ||
                uint32_t(millis()-mStateTimer)>1500U : (pushWait || pullWait) &&
                ((mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) ||
                 mOwnNodeId != mPairKeyOwner || memcmp(mPairSessionKey,mSystemKey,16) ||
                 mLastResponseFreqIdx != (pushWait ? mPairPushFrequency : mPairPullFrequency) ||
                 (!pullRetrySend&&static_cast<uint32_t>(millis()-mStateTimer)>pairWindow) ||
                 (pullWait&&uint32_t(millis()-mPairingStartTime)>IOHC_PAIR_TIMEOUT_MS));
            const bool newRemoteSequence = oneWayFrame && mOneWayInbox.observe(mRxFrame, mLastRxReadMs);
            if(oneWayActivity) {
                if(newRemoteSequence) {
                    if(mCurrentCmd.active||mInboundActive||mState!=ControllerState::Idle)
                        mOneWayInbox.push({mRxFrame,mLastRxReadMs,mRadio.lastRssi(),mCurrentFreqIdx});
                    else dispatchRxFrame();
                } else if (!IoHomeOneWayInbox::requiresLinkedProof(mRxFrame))
                    settleRemoteActivity(mRxFrame.getSrcNodeId()); // duplicate still extends the quiet period
                if(mRadio.state()!=RadioState::Transmitting)startReceive();
            }
            else if (oneWayFrame && (mCurrentCmd.active || mInboundActive)) {
                // Unrelated one-way protocol traffic must not advance a 2W exchange.
            }
            else if (invalidKeyContext)
            {
                ++mPairingTelemetry.counters.rxUnmatched;
                logDebugP("Pairing: ignored response outside bound key/session/channel/deadline");
            }
            else if(mControllerImport.active()&&mControllerImport.stage()!=IoHomeControllerKeyImport::Stage::Pulling){processControllerKeyPullFrame();}
            else if(recovery){processPairKeyRecoveryFrame();}
            else if(mState==ControllerState::AtlanticRollCallWait){processAtlanticRollCallFrame();}
            else if (mState == ControllerState::WaitResponse)
            {
                mState = ControllerState::ProcessResponse;
            }
            else if (mState == ControllerState::PairWaitDiscoveryResponse)
            {
                if (mRxFrame.commandId == IoHomeCommand::DiscoverResponse)
                {
                    // Discovery is broadcast, but its response is not. Do not
                    // bind this pairing transaction to another controller's
                    // response while several devices are in learn mode.
                    const uint32_t lSource = mRxFrame.getSrcNodeId();
                    if (!(mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) &&
                        getAddressClass(lSource) == IoHomeAddressClass::Unicast &&
                        mRxFrame.getDestNodeId() == mOwnNodeId &&
                        (mPairingKnownNodeId == 0 || lSource == mPairingKnownNodeId))
                    {
                        // Capture and expose discovery metadata before moving
                        // into confirmation/key exchange. The RF source is the
                        // node ID; payload bytes 2..4 remain an independent
                        // backbone reference, including the valid value zero.
                        IoHomecontrolChannel *lPairChannel =
                            mModule ? mModule->getChannel(mPairingChannel) : nullptr;
                        const auto discovered=decodeAcceptedDiscoveryIdentity(mRxFrame.data,mRxFrame.dataLen);
                        if(mPairing2WMode==Pairing2WMode::Normal && IoHomeHeating::pairingNode(discovered)){
                            // Inventory-only observation: no push, pull, channel metadata or durable assignment.
                            if(!captureProtocolIdentity(nullptr,mRxFrame,"Atlantic pull offer",&mPairProtocolIdentity))return;
                            mDiscoveredNodeId=lSource;offerAtlanticPull(lSource,mPairingChannel);
                            completePairingTelemetry(PairingOutcome::AtlanticPullSuggested);
                            mState=ControllerState::PairComplete;return;
                        }
                        const bool controllerPull=mControllerImport.stage()==IoHomeControllerKeyImport::Stage::Pulling;
                        if(discovered.valid && lPairChannel && !controllerPull){
                            lPairChannel->clearProtocolIdentity();lPairChannel->clearProductIdentityEvidence();
                        }
                        if(!captureProtocolIdentity(controllerPull?nullptr:lPairChannel, mRxFrame,
                                                 "pairing discovery",
                                                 &mPairProtocolIdentity)) return;
                        mDiscoveredNodeId = lSource;
                        // Cap subsequent directed START preambles to the exact
                        // discovery request that produced this correlated 0x29.
                        mPairAcceptedDiscoveryPreamble = mPairDiscoveryTxPreamble;
                        mPairingFreqIdx = mLastResponseFreqIdx;
                        if(mPairDirectedRxChannel)mPairDirectedRxFrequency=mLastResponseFreqIdx;
                        mPairKeyExchangeAttempts = 0;
                        mPairKeyExchangeStartTime = 0;

                    // Capture-backed normal path:
                    // Fresh pairing accepts only 0x29; 0x2B belongs to an
                    // already-keyed SPE roll-call.
                    // 0x28 DiscoverRequest -> 0x29 DiscoverResponse
                    // -> 0x2C Confirmation -> optional 0x2D
                    // -> 0x31 KeyInitTransfer -> 0x3C -> 0x32 -> 0x33.
                        switch (mPairing2WMode)
                        {
                        case Pairing2WMode::DiscoveryConfirmation:
                            mState = ControllerState::PairSendDiscoveryConfirmation;
                            break;

                        case Pairing2WMode::LaunchKeyTransfer:
                            mState = ControllerState::PairSendLaunchKeyTransfer;
                            break;

                        case Pairing2WMode::AtlanticPull:
                            if(!IoHomeHeating::pairingNode(mPairProtocolIdentity)){
                                stopAtlantic(AtlanticStage::Failed,"wrong_pairing_profile");mState=ControllerState::PairFailed;
                            }else{
                                mAtlantic.status.stage=AtlanticStage::Discovered;
                                mAtlantic.status.pairingNode=mDiscoveredNodeId;
                                mAtlantic.revision=lPairChannel?lPairChannel->productContextRevision():0;
                                mPairDiscoverConfirmMode=PairingDiscoverConfirmMode::SendWithAck;
                                mState=ControllerState::PairSendDiscoveryConfirmation;
                            }
                            break;
                        case Pairing2WMode::PullKey:
                            mState = ControllerState::PairSendLaunchKeyTransfer;
                            break;

                        case Pairing2WMode::Normal:
                        default:
                            if (mPairDiscoverConfirmMode == PairingDiscoverConfirmMode::Skip)
                            {
                                mPairingTelemetry.discoverConfirmResult = PairingTelemetry::DiscoverConfirmResult::Skipped;
                                mState = ControllerState::PairSendKeyInit;
                            }
                            else
                            {
                                mState = ControllerState::PairSendDiscoveryConfirmation;
                            }
                            break;
                        }
                    }
                }
            }
            else if (mState == ControllerState::PairWaitDiscoveryConfirmationAck)
            {
                if (mRxFrame.commandId == IoHomeCommand::ConfirmationACK &&
                    mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                    mRxFrame.getDestNodeId() == mOwnNodeId)
                {
                    beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::Acknowledged);
                }
                else if (mRxFrame.commandId == IoHomeCommand::ErrorResponse &&
                         mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                         mRxFrame.getDestNodeId() == mOwnNodeId)
                {
                    logDebugP("Pairing: descriptor-accepted 0xFE after confirmation from 0x%06X; continuing with key-init", mDiscoveredNodeId);
                    beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::ErrorResponse);
                }
            }
            else if (mState == ControllerState::PairWaitLaunchKeyTransfer ||
                     (mState == ControllerState::PairSendLaunchKeyTransfer&&mPairPullLaunchAttempts>0) ||
                     mState == ControllerState::PairWaitPullKeyChallengeResponse)
            {
                const bool peer = mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                                  mRxFrame.getDestNodeId() == mOwnNodeId &&
                                  mLastResponseFreqIdx == mPairPullFrequency;
                if (peer && mRxFrame.commandId == IoHomeCommand::ErrorResponse)
                    finishPullKeyDiagnostic(PullKeyResult::Refused);
                else if (peer && (mState == ControllerState::PairWaitLaunchKeyTransfer ||
                         mState == ControllerState::PairSendLaunchKeyTransfer) && mPairLaunchChallengeValid &&
                         mRxFrame.commandId == IoHomeCommand::KeyTransfer && mRxFrame.dataLen == 16)
                {
                    uint8_t launchData[7] = {static_cast<uint8_t>(IoHomeCommand::LaunchKeyTransfer)};
                    memcpy(launchData + 1, mPairingChallenge, 6);
                    if (IoHomeCrypto::crypt2WKeyXor(launchData, sizeof(launchData),
                            mPairingChallenge, mRxFrame.data, IOHC_TRANSFER_KEY, mPairPulledKey)) {
                        mPairPulledKeyFrame = mRxFrame;
                        mPairingTelemetry.pullResult = PullKeyResult::Received;
                        qualifyImmediateReply(IoHomeReplyRole::Pairing,ControllerState::PairSendPullKeyChallenge,IoHomeCommand::ChallengeRequest);
                    mState = ControllerState::PairSendPullKeyChallenge;
                    } else finishPullKeyDiagnostic(PullKeyResult::Unproven);
                }
                else if(peer && mState==ControllerState::PairWaitPullKeyChallengeResponse &&
                        mRxFrame.commandId==IoHomeCommand::ChallengeResponse && mRxFrame.dataLen!=IOHC_HMAC_SIZE)
                    finishPullKeyDiagnostic(PullKeyResult::Unproven); // received invalid proof is not RF loss
                else if (peer && mState == ControllerState::PairWaitPullKeyChallengeResponse &&
                         mRxFrame.commandId == IoHomeCommand::ChallengeResponse &&
                         mRxFrame.dataLen == IOHC_HMAC_SIZE)
                {
                    uint8_t input[17] = {static_cast<uint8_t>(IoHomeCommand::KeyTransfer)};
                    uint8_t expected[IOHC_HMAC_SIZE]{};
                    memcpy(input + 1, mPairPulledKeyFrame.data, 16);
                    uint8_t diff = 0xFF;
                    if (IoHomeCrypto::createHmac2W(input, sizeof(input), mPairPullAuthChallenge,
                                                 mPairPulledKey, expected)) {
                        diff = 0;
                        for (uint8_t i=0; i<IOHC_HMAC_SIZE; ++i) diff |= expected[i] ^ mRxFrame.data[i];
                    }
                    finishPullKeyDiagnostic(diff ? PullKeyResult::Unproven :
                        (memcmp(mPairPulledKey, mSystemKey, 16) == 0
                            ? PullKeyResult::VerifiedSameKey : PullKeyResult::VerifiedOtherKey));
                }
            }
            else if (mState == ControllerState::PairWaitDeviceChallenge)
            {
                if (mRxFrame.commandId == IoHomeCommand::ChallengeRequest &&
                    mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                    mRxFrame.getDestNodeId() == mOwnNodeId &&
                    mRxFrame.dataLen >= sizeof(mPairingChallenge))
                {
                    // Device sends its challenge — extract and store for key transfer
                    ++mPairingTelemetry.counters.challengeSeen;
                    memcpy(mPairingChallenge, mRxFrame.data, sizeof(mPairingChallenge));
                    qualifyImmediateReply(IoHomeReplyRole::Pairing,ControllerState::PairSendKeyTransfer,IoHomeCommand::KeyTransfer);
                    mState = ControllerState::PairSendKeyTransfer;
                }
                else if (mRxFrame.commandId == IoHomeCommand::KeyTransferConfirmation &&
                         mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                         mRxFrame.getDestNodeId() == mOwnNodeId)
                {
                    // Some actuators skip the 0x3C challenge and confirm the key
                    // directly with 0x33. Treat that as successful pairing.
                    logInfoP("Pairing: device confirmed key without challenge (0x33)");
                    finalize2WPairingKey();
                }
            }
            else if (mState == ControllerState::PairWaitKeyTransferConfirmation)
            {
                if (mRxFrame.commandId == IoHomeCommand::ChallengeRequest &&
                    mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                    mRxFrame.getDestNodeId() == mOwnNodeId &&
                    mRxFrame.dataLen >= sizeof(mPairKeyTransferChallenge))
                {
                    ++mPairingTelemetry.counters.challengeSeen;
                    memcpy(mPairKeyTransferChallenge, mRxFrame.data, sizeof(mPairKeyTransferChallenge));
                    qualifyImmediateReply(IoHomeReplyRole::Pairing,ControllerState::PairSendKeyTransferAuthResponse,IoHomeCommand::ChallengeResponse);
                    mState = ControllerState::PairSendKeyTransferAuthResponse;
                }
                else if (mRxFrame.commandId == IoHomeCommand::KeyTransferConfirmation &&
                         mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                         mRxFrame.getDestNodeId() == mOwnNodeId)
                {
                    // Pairing successful — store system key as channel encryption key
                    finalize2WPairingKey();
                }
                else if (mRxFrame.commandId==IoHomeCommand::ErrorResponse &&
                         mRxFrame.getSrcNodeId()==mDiscoveredNodeId && mRxFrame.getDestNodeId()==mOwnNodeId) {
                    // Valid foldable response to 0x32, not proof of installed key.
                    // Preserve it and keep waiting for 0x3C/0x33; never publish pairing success from 0xFE alone.
                    mLastResponseTimingSample.disposition=IoHomeResponseDisposition::FoldedWithoutKeyProof;
                    mLastResponseTimingSample.peerResultLength=mRxFrame.dataLen;
                    std::memcpy(mLastResponseTimingSample.peerResult,mRxFrame.data,mRxFrame.dataLen);
                    const auto result = mRxFrame.dataLen ? ioHomeDecodeErrorResponse(mRxFrame.data[0])
                                                         : ioHomeDecodeErrorResponse(0);
                    logInfoP("Pairing: error command=32 phase=%s raw=%02X decoded=%s ambiguous=%u src=%06X dst=%06X challenged=1",
                             stateName(mState), result.raw, result.name, result.ambiguous,
                             mRxFrame.getSrcNodeId(), mRxFrame.getDestNodeId());
                    if (mRxFrame.dataLen == 1 && ioHomeKeyTransferDefinitivelyRefused(result.raw)) {
                        ++mPairingTelemetry.counters.keyRefused;
                        ++mPairingTelemetry.counters.finalResponseSeen;
                        recordPairingDiagnostic(PairingOutcome::KeyExchangeFailure,
                            result.raw == 0x18 || result.raw == 0x05 ? "key-authentication-failed" : "key-transfer-refused");
                        mState = ControllerState::PairFailed;
                    } else {
                        logDebugP("Pairing: accepted foldable 0xFE after key transfer; key proof pending");
                    }
                }
            }
            else if (mState == ControllerState::PairWaitEnrichment)
            {
                if (mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                    mRxFrame.getDestNodeId() == mOwnNodeId)
                {
                    if (mRxFrame.commandId == pairEnrichmentResponse())
                    {
                        IoHomecontrolChannel *lChannel =
                            mModule ? mModule->getChannel(mPairingChannel) : nullptr;
                        if (lChannel)
                        {
                            const bool lChanged = ioHomePersistableEnrichmentChanged(
                                lChannel->getProductIdentityEvidence(),
                                mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
                            lChannel->onPostPairEnrichmentResponse(
                                mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
                            if (lChanged)
                                openknx.flash.save();
                        }
                        if (mPairDiagnosticTraceEnabled)
                        {
                            logInfoP("PairDiag: enrichment rx cmd=%s(0x%02X) len=%u raw=%s",
                                     commandName(mRxFrame.commandId),
                                     static_cast<unsigned>(static_cast<uint8_t>(mRxFrame.commandId)),
                                     static_cast<unsigned>(mRxFrame.dataLen),
                                     hexDump(mRxFrame.data, mRxFrame.dataLen).c_str());
                            if (lChannel && mPairEnrichmentStep == PairEnrichmentStep::Name)
                                logInfoP("PairDiag: device name=%s", lChannel->getDeviceName());
                            else if (lChannel && mPairEnrichmentStep == PairEnrichmentStep::GeneralInfo1)
                            {
                                const IoHomeProductSignature lSignature =
                                    lChannel->getGeneralInfo1ProductSignature();
                                logInfoP("PairDiag: GI1 signature length=%u hex=%s printable=%s",
                                         static_cast<unsigned>(lSignature.length),
                                         ioHomeProductSignatureHex(lSignature).c_str(),
                                         ioHomeProductSignaturePrintable(lSignature).c_str());
                                logInfoP("PairDiag: product family=%s confidence=%s protocolProfile=%u/%u",
                                         lChannel->getProductIdentityEvidence().productFamilyLabel[0]
                                             ? lChannel->getProductIdentityEvidence().productFamilyLabel : "unmatched",
                                         ioHomeIdentificationConfidenceName(ioHomeIdentificationConfidence(
                                             lChannel->getProtocolIdentity(),
                                             lChannel->getProductIdentityEvidence())),
                                         static_cast<unsigned>(lChannel->getProtocolIdentity().profile),
                                         static_cast<unsigned>(lChannel->getProtocolIdentity().subProfile));
                            }
                            else if (lChannel && mPairEnrichmentStep == PairEnrichmentStep::GeneralInfo2)
                            {
                                const IoHomeProductIdentityEvidence &lEnrichment =
                                    lChannel->getProductIdentityEvidence();
                                if (lEnrichment.generalInfo2TypeValid)
                                    logInfoP("PairDiag: GI2 profile=%u subProfile=%u discovery=%s discoveryRaw=%s GI2Raw=%s",
                                             lEnrichment.generalInfo2Profile,
                                             static_cast<unsigned>(lEnrichment.generalInfo2SubProfile),
                                             lEnrichment.generalInfo2MatchesDiscovery ? "exact-match" : "mismatch",
                                             hexDump(lChannel->getProtocolIdentity().rawData,
                                                     lChannel->getProtocolIdentity().rawDataLen).c_str(),
                                             hexDump(lEnrichment.generalInfo2,
                                                     lEnrichment.generalInfo2Len).c_str());
                            }
                        }
                        advancePairEnrichment("response");
                    }
                    else if (mRxFrame.commandId == IoHomeCommand::ErrorResponse)
                    {
                        recordGeneralInfo3Failure(
                            IoHomeGeneralInfo3Outcome::ErrorResponse,
                            mRxFrame.data, mRxFrame.dataLen);
                        advancePairEnrichment("error-response");
                    }
                }
            }
            else if (mState == ControllerState::PairWaitSetConfig1Response)
            {
                if (mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                    mRxFrame.getDestNodeId() == mOwnNodeId)
                {
                    if (mRxFrame.commandId == IoHomeCommand::ChallengeRequest && mRxFrame.dataLen >= 6)
                    {
                        memcpy(mPairSetConfigChallenge, mRxFrame.data, sizeof(mPairSetConfigChallenge));
                        qualifyImmediateReply(IoHomeReplyRole::Pairing,ControllerState::PairSendSetConfig1AuthResponse,IoHomeCommand::ChallengeResponse);
                    mState = ControllerState::PairSendSetConfig1AuthResponse;
                    }
                    else if (mRxFrame.commandId == IoHomeCommand::SetConfig1Response ||
                             mRxFrame.commandId == IoHomeCommand::ErrorResponse)
                        interpretSetConfig1Result(false);
                }
            }
            else if (mState == ControllerState::PairWaitSetConfig1FinalResponse)
            {
                if (mRxFrame.getSrcNodeId() == mDiscoveredNodeId &&
                    mRxFrame.getDestNodeId() == mOwnNodeId &&
                    (mRxFrame.commandId == IoHomeCommand::SetConfig1Response ||
                     mRxFrame.commandId == IoHomeCommand::ErrorResponse))
                {
                    interpretSetConfig1Result(true);
                }
            }
            else if (mState == ControllerState::AuthWaitResponse)
            {
                const bool bound=inboundStatusContextValid() && mLastResponseFreqIdx==mInboundFrequency &&
                    mRxFrame.getDestNodeId()==mOwnNodeId && mRxFrame.getSrcNodeId()==mAuthSrcNodeId &&
                    !(mRxFrame.ctrlByte0&(IOHC_CTRL0_MODE_1W|IOHC_CTRL0_START)) &&
                    mRxFrame.commandId==IoHomeCommand::ChallengeResponse && mRxFrame.dataLen==IOHC_HMAC_SIZE &&
                    uint32_t(millis()-mStateTimer)<=IOHC_RX_TIMEOUT_MS;
                uint8_t transcript[1+IOHC_FRAME_MAX_DATA]{};
                const size_t length=bound?buildHmacInput(mPendingAuthFrame,transcript,sizeof(transcript)):0;
                if(length && IoHomeCrypto::verifyHmac(transcript,length,mRxFrame.data,mAuthChallenge,mReplyKey)) {
                    recordTwoWayTrace("rx_inbound_auth_pass",mPendingAuthFrame,mPendingAuthFrame.dataLen);
                    mInboundVerified=true;
                    static const uint8_t noChallenge[6]{};
                    mModule->getChannel(mAuthChannelIdx)->setLastChallenge(noChallenge);
                    std::memset(mAuthChallenge,0,sizeof(mAuthChallenge)); // proof is single-use
                    mRxFrame=mPendingAuthFrame;mRxFrame.hasHmac=false;
                    qualifyImmediateReply(IoHomeReplyRole::VerifiedStatusAck,ControllerState::StatusAckSend,IoHomeCommand::StatusUpdateResponse);
                    dispatchRxFrame();
                } else {
                    recordTwoWayTrace("rx_inbound_auth_fail",mPendingAuthFrame,mPendingAuthFrame.dataLen);
                    clearInboundStatus("invalid_or_unbound_proof");
                }
                if(mState==ControllerState::AuthWaitResponse) {
                    clearInboundStatus("status_not_dispatched");mState=ControllerState::Idle;startReceive();
                }
            }
            else if (mState == ControllerState::PassiveListening)
            {
                // Passive mode: observe pairing exchanges, extract keys
                processPassiveFrame();
            }
            else if (mKeyExtractArmed && mState == ControllerState::Idle)
            {
                processKeyExtractFrame();
            }
            else if (mGatewayMode && mState == ControllerState::Idle)
            {
                processGatewayFrame();
            }
            else
            {
                // Unsolicited frame (e.g., status update from device)
                dispatchRxFrame();
            }

            if (!invalidKeyContext && (pushWait || pullWait) && mState==lPairingStateBeforeRx &&
                !(pushWait && mRxFrame.commandId==IoHomeCommand::ErrorResponse && mRxFrame.dataLen==1 &&
                  mRxFrame.getSrcNodeId()==mDiscoveredNodeId && mRxFrame.getDestNodeId()==mOwnNodeId))
                ++mPairingTelemetry.counters.rxUnmatched;

            // Pairing accepts only strictly correlated frames. Preserve a
            // structured reason when a received frame leaves a response-wait
            // state unchanged, rather than hiding it in transition logs.
            if (mState == lPairingStateBeforeRx &&
                (lPairingStateBeforeRx == ControllerState::PairWaitDiscoveryResponse ||
                 lPairingStateBeforeRx == ControllerState::PairWaitDeviceChallenge ||
                 lPairingStateBeforeRx == ControllerState::PairWaitKeyTransferConfirmation ||
                 lPairingStateBeforeRx == ControllerState::PairWaitSetConfig1Response ||
                 lPairingStateBeforeRx == ControllerState::PairWaitSetConfig1FinalResponse))
            {
                recordPairingDiagnostic(PairingOutcome::InvalidResponse,
                                        "Check controller/device addresses, command phase, and learn mode; unrelated frames are ignored.");
            }
        }
    }

    tracePairDiagnosticStateChange();

    replayOneWayFrame();
    // State machine
    switch (mState)
    {
    case ControllerState::AtlanticRollCallWait:
        processAtlanticRollCall();
        break;
    case ControllerState::Idle:
        processIdle();
        break;
    case ControllerState::TxPending:
        processTxPending();
        break;
    case ControllerState::TxInProgress:
        processTxInProgress();
        break;
    case ControllerState::Tx1WRepeat:
        processTx1WRepeat();
        break;
    case ControllerState::WaitResponse:
        processWaitResponse();
        break;
    case ControllerState::ProcessResponse:
        processResponse();
        break;

    // Pairing
    case ControllerState::PairSendDiscovery:
        processPairSendDiscovery();
        break;
    case ControllerState::PairWaitDiscoveryResponse:
        processPairWaitDiscoveryResponse();
        break;
    case ControllerState::PairSendDiscoveryConfirmation:
        processPairSendDiscoveryConfirmation();
        break;
    case ControllerState::PairWaitDiscoveryConfirmationAck:
        processPairWaitDiscoveryConfirmationAck();
        break;
    case ControllerState::PairWaitKeyInitDelay:
        processPairWaitKeyInitDelay();
        break;
    case ControllerState::PairSendLaunchKeyTransfer:
        processPairSendLaunchKeyTransfer();
        break;
    case ControllerState::PairWaitLaunchKeyTransfer:
        processPairWaitLaunchKeyTransfer();
        break;
    case ControllerState::PairSendPullKeyChallenge:
        processPairSendPullKeyChallenge();
        break;
    case ControllerState::PairWaitPullKeyChallengeResponse:
        processPairWaitPullKeyChallengeResponse();
        break;
    case ControllerState::PairSend1WAnnounce:
        processPairSend1WAnnounce();
        break;
    case ControllerState::PairWait1WAnnounce:
        processPairWait1WAnnounce();
        break;
    case ControllerState::PairSend1WRemove:
        processPairSend1WRemove();
        break;
    case ControllerState::PairWait1WRemove:
        processPairWait1WRemove();
        break;
    case ControllerState::PairSend1WKeyTransfer:
        processPairSend1WKeyTransfer();
        break;
    case ControllerState::PairWait1WKeyTransfer:
        processPairWait1WKeyTransfer();
        break;
    case ControllerState::PairSend1WFinalizerStop:
        processPairSend1WFinalizerStop();
        break;
    case ControllerState::PairWait1WFinalizerStop:
        processPairWait1WFinalizerStop();
        break;
    case ControllerState::PairWait1WFinalizerGap:
        processPairWait1WFinalizerGap();
        break;
    case ControllerState::PairSend1WFinalizerDown:
        processPairSend1WFinalizerDown();
        break;
    case ControllerState::PairWait1WFinalizerDown:
        processPairWait1WFinalizerDown();
        break;
    case ControllerState::PairSendKeyInit:
        processPairSendKeyInit();
        break;
    case ControllerState::PairWaitDeviceChallenge:
        processPairWaitDeviceChallenge();
        break;
    case ControllerState::PairSendKeyTransfer:
        processPairSendKeyTransfer();
        break;
    case ControllerState::PairSendKeyTransferAuthResponse:
        processPairSendKeyTransferAuthResponse();
        break;
    case ControllerState::PairWaitKeyTransferConfirmation:
        processPairWaitKeyTransferConfirmation();
        break;
    case ControllerState::PairSendKeyRecoveryRead:
    case ControllerState::PairWaitKeyRecoveryRead:
    case ControllerState::PairSendKeyRecoveryAuth:
    case ControllerState::PairWaitKeyRecoveryFinal:
        processPairKeyRecovery();
        break;
    case ControllerState::PairSendEnrichment:
        processPairSendEnrichment();
        break;
    case ControllerState::PairWaitEnrichment:
        processPairWaitEnrichment();
        break;
    case ControllerState::PairSendSetConfig1:
        processPairSendSetConfig1();
        break;
    case ControllerState::PairWaitSetConfig1Response:
        processPairWaitSetConfig1Response();
        break;
    case ControllerState::PairSendSetConfig1AuthResponse:
        processPairSendSetConfig1AuthResponse();
        break;
    case ControllerState::PairWaitSetConfig1FinalResponse:
        processPairWaitSetConfig1FinalResponse();
        break;
    case ControllerState::PairFailed:
    {
        if(mPairingTelemetry.keyRecovery==KeyRecoveryResult::Checking)mPairingTelemetry.keyRecovery=KeyRecoveryResult::Failed;
        mPairRecoveryAuthSent=false;
        if(mPairing2WMode==Pairing2WMode::AtlanticPull &&
           (mAtlantic.status.stage==AtlanticStage::Discovering||mAtlantic.status.stage==AtlanticStage::Discovered))
            stopAtlantic(AtlanticStage::Failed,"discovery_or_confirmation_failed");
        // A failed 1W pairing attempt may have left a tentative target
        // address behind (set eagerly by the console command before the
        // attempt ran). Clear it so the channel status does not keep
        // showing a stale/misleading "device=0x..." for a pairing that
        // never actually completed.
        IoHomecontrolChannel *lFailedCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
        if (lFailedCh && lFailedCh->is1W() && !lFailedCh->isPaired() && mDiscoveredNodeId != 0 &&
            lFailedCh->getConfigured1WTargetNodeId() == mDiscoveredNodeId)
        {
            lFailedCh->setConfigured1WTargetNodeId(0);
            openknx.flash.save(true); // clearing a stale target is rare & critical: bypass write throttle
            logInfoP("Pairing: 1W mode=%s failed for channel %d - clearing stale target 0x%06X",
                     pairing1WModeName(mPairing1WMode),
                     mPairingChannel + 1,
                     mDiscoveredNodeId);
        }
        if (mPairingTelemetry.outcome == PairingOutcome::InProgress)
        {
            const PairingOutcome lOutcome = mPairingTelemetry.diagnostic == PairingOutcome::InvalidResponse
                                                ? PairingOutcome::InvalidResponse
                                                : (mPairKeyExchangeAttempts > 0
                                                       ? PairingOutcome::KeyExchangeFailure
                                                       : PairingOutcome::NoResponse);
            completePairingTelemetry(lOutcome);
            recordPairingDiagnostic(lOutcome,
                                    lOutcome == PairingOutcome::KeyExchangeFailure
                                        ? "Keep the actuator awake and in learn mode, then retry the 2W key exchange."
                                        : (lOutcome == PairingOutcome::InvalidResponse
                                               ? "Check the selected peer and controller identity; unrelated frames were ignored."
                                               : "Check power, RF range, frequency, and that the actuator is in learn mode."));
        }
        resetPairingPreambleState();
        mState = ControllerState::Idle;
        startReceive();
        break;
    }
    case ControllerState::PairComplete:
        if (mPairingTelemetry.outcome == PairingOutcome::InProgress)
        {
            IoHomecontrolChannel *lCompletedCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
            completePairingTelemetry(lCompletedCh && lCompletedCh->is1W()
                                         ? PairingOutcome::OneWayEnrollmentTransmitted
                                         : PairingOutcome::Success);
        }
        resetPairingPreambleState();
        mState = ControllerState::Idle;
        startReceive();
        break;

    case ControllerState::GatewayIdle:
    case ControllerState::GatewayWaitDiscoveryResponse:
    case ControllerState::GatewayWaitKeyTransfer:
    case ControllerState::GatewayWaitChallenge:
        mState = ControllerState::Idle;
        break;

    // Discovery
    case ControllerState::DiscoverySending:
    case ControllerState::DiscoveryListening:
        processDiscovery();
        break;

    // Command scanning
    case ControllerState::ScanSending:
        processScanSending();
        break;
    case ControllerState::ScanWaitResponse:
        processScanWaitResponse();
        break;

    // Receive-side authentication
    case ControllerState::AuthSendChallenge:
        processAuthSendChallenge();
        break;
    case ControllerState::AuthWaitResponse:
        processAuthWaitResponse();
        break;

    // StatusUpdate ACK broadcast
    case ControllerState::StatusAckSend:
        processStatusAckSend();
        break;
    case ControllerState::StatusAckTxWait:
        processStatusAckTxWait();
        break;

    // Passive mode — no state processing needed (all in RX dispatch)
    case ControllerState::PassiveListening:
        ensureReceiveAfterTransmit();
        break;
    }

    tracePairDiagnosticStateChange();
}

// --- State handlers ---

void IoHomeController::processIdle()
{
    if(mControllerImport.active())return;
    if (mPassiveMode)
        return; // passive mode: never transmit

    // Before key capture, extraction replies and their expected follow-up
    // frames have exclusive use of the radio for the bounded five-second
    // window. After capture, keep background polls queued during the 60-second
    // verification hold, but allow explicit KNX/user commands to pass them.
    const bool lExtractionHold = keyExtractAwaitingReply();
    const bool lPostCaptureHold =
        lExtractionHold && mKeyExtractStatus == KeyExtractStatus::Captured;
    if (lExtractionHold && !lPostCaptureHold)
        return;

    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr != RadioError::None)
        return;

    servicePriorityRefresh();
    serviceAutomationPriorityPoll();
    serviceSensorMonitors();

    if (!queueEmpty())
    {
        IoHomeQueueEntry lEntry;
        if (queuePopForeground(lEntry) || (!lPostCaptureHold && queuePop(lEntry)))
        {
            invalidateImmediateReply();
            mCurrentCmd = lEntry;
            mAuthResponseSent = false;
            mWaitingFinalResponse = false;
            mSawChallenge = false;
            mRetryAtMs = 0;
            mExchangeStartMs = millis();
            ++mTwoWaySessionId;
            if(mCurrentCmd.command==IoHomeCommand::Discover2ERequest&&mCurrentCmd.destNodeId==mVerification.node)mVerification.transaction=mTwoWaySessionId;
            mExchangeRequestWireLength = 0;
            mLastTxDutyDenied=false;
            beginExchangeDiagnosticsWindow();
            if (buildTxFrame(mCurrentCmd))
            {
                if ((mTxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) == 0)
                {
                    // Freeze the selected form in this working request so
                    // retries and authentication cannot change mid-exchange.
                    if (mDiagnostic2WFrameVersion == 3)
                        mTxFrame.ctrlByte1 = (mTxFrame.ctrlByte1 & ~IOHC_CTRL1_VER_MASK) | 3;
                    resolveTwoWayPreamblePlan(mTxFrame, mCurrentCmd);
                    if(mCurrentCmd.atlanticToken || (mCurrentCmd.heatingToken && channelForQueueEntry(mCurrentCmd) &&
                        channelForQueueEntry(mCurrentCmd)->getProtocolIdentity().powerSaveMode==IoHomePowerMode::AlwaysAlive)){
                        mCurrentCmd.twoWayPreamblePlan.fixedPreamble=48;mCurrentCmd.twoWayPreamblePlan.use=TwoWayWakeBeliefUse::NotLowPower;
                    }
                }
                mState = ControllerState::TxPending;
            }
            else
            {
                notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
                mCurrentCmd.active = false;
            }
        }
    }
}

void IoHomeController::processTxPending()
{
    if((mCurrentCmd.twoWayProfileBoundExecute||mCurrentCmd.automaticPosition)&&!sampleIdentityMatches(mCurrentCmd.sourceChannelIndex,mCurrentCmd.destNodeId,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision)) {
        notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active=false;mState=ControllerState::Idle;return;
    }
    if (!(mTxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) && twoWayIdentityCollision()) {
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::IdentityCollision);
        mCurrentCmd.active=false;mRetryAtMs=0;mState=ControllerState::Idle;
        return;
    }
    // Yield only before an RF attempt. Never interrupt TX or authentication.
    if(mCurrentCmd.background && !mCurrentCmd.hadAuthenticatedAccept) {
        bool foreground=false;
        for(uint8_t i=mQueueTail;i!=mQueueHead;i=(i+1)%IOHC_CMD_QUEUE_SIZE)
            foreground=foreground||!mCmdQueue[i].background;
        if(foreground) {
            auto *ch=channelForQueueEntry(mCurrentCmd);
            if(ch&&mCurrentCmd.ownedStatusPoll&&ch->statusPollEpoch()==mCurrentCmd.statusPollEpoch)
                ch->onStatusPollDeferred(1000,false);
            invalidateImmediateReply();mCurrentCmd.active=false;mRetryAtMs=0;
            mState=ControllerState::Idle;
            return;
        }
    }
    if(mCurrentCmd.ownedStatusPoll&&mCurrentCmd.pollReason!=3&&backgroundPollPauseRemaining()) {
        auto *ch=mModule?mModule->getChannel(mCurrentCmd.sourceChannelIndex):nullptr;
        if(ch&&ch->getNodeId()==mCurrentCmd.destNodeId&&ch->statusPollEpoch()==mCurrentCmd.statusPollEpoch&&
           ch->productContextRevision()==mCurrentCmd.productContextRevision&&!std::memcmp(ch->getEncryptionKey(),mCurrentCmd.managementKey,16))
            ch->onStatusPollDeferred(backgroundPollPauseRemaining(),false);
        mCurrentCmd.active=false;mState=ControllerState::Idle;return;
    }
    if(mCurrentCmd.estimatedStop) {
        auto *channel=mModule?mModule->getChannel(mCurrentCmd.sourceChannelIndex):nullptr;
        if(!channel||!channel->acceptsEstimatedStop(mCurrentCmd.observationGeneration)) {
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
    }
    if (mCurrentCmd.ownedStatusPoll) {
        auto *ch=mModule?mModule->getChannel(mCurrentCmd.sourceChannelIndex):nullptr;
        if (!ch || !ch->isPaired() || ch->getNodeId()!=mCurrentCmd.destNodeId ||
            ch->productContextRevision()!=mCurrentCmd.productContextRevision ||
            (mCurrentCmd.trackedStatusPoll &&
             (ch->statusPollEpoch()!=mCurrentCmd.statusPollEpoch ||
              int32_t(millis()-mCurrentCmd.statusPollEpoch)>=0)) ||
            std::memcmp(ch->getEncryptionKey(),mCurrentCmd.managementKey,16)) {
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
    }
    if(mCurrentCmd.heatingToken && !heatingContextMatches(mCurrentCmd)){
        notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active=false;mState=ControllerState::Idle;return;
    }
    if(mCurrentCmd.atlanticToken && !atlanticContextMatches()){
        notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active=false;mState=ControllerState::Idle;return;
    }
    if (mCurrentCmd.active && uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs) {
        notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::MediaAccessFailed);
        mCurrentCmd.active=false;mState=ControllerState::Idle;return;
    }
    if (mRetryAtMs && uint32_t(millis()-mRetryAtMs)>=0x80000000UL) return;
    mRetryAtMs=0;

    const bool lIs1WFrame = ((mTxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) != 0);
    if (lIs1WFrame)
    {
        // Queued 1W commands emulate a handheld one-way remote. Reference
        // implementations (rspaargaren/iohomecontrol) always transmit 1W
        // frames - including all repeats - on the fixed CH2 (868.95 MHz);
        // frequency hopping is disabled for 1W. Start on the canonical CH2
        // (the channel pairing already uses) instead of the random channel
        // the RX scan happened to leave the radio on, and stay there for the
        // repeats to match both the reference and our own 1W pairing paths.
        mCurrentFreqIdx = frequencyIndexForHz(kNormal2WTxFreqHz);
        mTx1WHopFrequencies = false;
    }

    OneWayCopyShape lOneWayFirstShape{IOHC_PREAMBLE_LONG, false};
    OneWayPowerClass lOneWayPowerClass = OneWayPowerClass::Automatic;
    uint8_t lOneWayManufacturer = static_cast<uint8_t>(IoHomeManufacturer::Unknown);
    if (lIs1WFrame)
    {
        IoHomecontrolChannel *lChannel = channelForQueueEntry(mCurrentCmd);
        IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lChannel);
        lOneWayPowerClass = effectiveOneWayPowerClass(lChannel);
        if (lProfile)
            lOneWayManufacturer = lProfile->getOneWayControllerManufacturer();
        lOneWayFirstShape = oneWayCopyShape(lOneWayPowerClass, lOneWayManufacturer, 0, mOneWayWakePreamble);
        mTxFrame.setLowPower(lOneWayFirstShape.lowPower);
    }

    mTxLen = mTxFrame.serialize(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
            logInfoP("KeyImport directed failure: candidate=%06X stage=tx_failed reason=serialize",
                     mCurrentCmd.destNodeId);
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
        return;
    }

    if (mPairDiagnosticTraceEnabled && lIs1WFrame)
    {
        const std::string lHex = ioHomeFrameHexForLog(mTxBuffer, mTxLen);
        logInfoP("PairDiag: tx1w cmd=0x%02X name=%s len=%u hasHmac=%u seq=%u src=0x%06X dst=0x%06X hex=%s",
                 static_cast<unsigned>(mTxFrame.commandId),
                 commandName(mTxFrame.commandId),
                 static_cast<unsigned>(mTxLen),
                 mTxFrame.hasHmac ? 1U : 0U,
                 static_cast<unsigned>(mTxFrame.dataLen >= 2 ? ((static_cast<uint16_t>(mTxFrame.data[mTxFrame.dataLen - 2]) << 8) | mTxFrame.data[mTxFrame.dataLen - 1])
                                                             : 0),
                 mTxFrame.getSrcNodeId(),
                 mTxFrame.getDestNodeId(),
                 lHex.c_str());
        trace1WRepeatPlan("tx1w", lOneWayPowerClass, lOneWayManufacturer);
    }

    // 1W has its own proven first-frame/repeat behaviour. For 2W, a START
    // frame needs a wake-up preamble only when its target is low-power.
    // Normal 2W controller-originated TX is always sent on CH2; RX scanning remains separate.
    const uint16_t lPreamble = lIs1WFrame ? lOneWayFirstShape.preamble
                                          : preambleForQueued2WAttempt(mTxFrame, mCurrentCmd);
    if (!lIs1WFrame)
    {
        mWaitingFinalResponse = false;
        mSawChallenge = false;
        selectDirectedResponseTimeout(mTxFrame.ctrlByte1);
        mRetryAtMs = 0;
    }
#if defined(RADIO_SX1262)
    constexpr auto lRadioCost = IoHomeAttemptPlan::sx1262;
#else
    constexpr auto lRadioCost = IoHomeAttemptPlan::sx1276;
#endif
    const auto *lAttemptChannel = channelForQueueEntry(mCurrentCmd);
    const auto *lAttemptIdentity = lAttemptChannel && lAttemptChannel->getProtocolIdentity().valid
        ? &lAttemptChannel->getProtocolIdentity() : protocolIdentityForIoAddress(mCurrentCmd.destNodeId);
    // Challenge responses use the group-zero deadline and retain version 3's extension.
    const uint8_t lAuthLength = IOHC_FRAME_MIN_SIZE + IOHC_HMAC_SIZE +
                               ((mTxFrame.ctrlByte1 & IOHC_CTRL1_VER_MASK) == 3 ? 2 : 0);
    const IoHomeAttemptPlan lAttemptPlan{
        estimatedTxAirtimeMs(mTxLen, lPreamble), mResponseTimeoutMs,
        estimatedTxAirtimeMs(lAuthLength, authResponsePreamble()),
        ioHomeDirectedTimeout(0, lAttemptIdentity).milliseconds, lRadioCost};
    if (!lIs1WFrame && !lAttemptPlan.fits(millis() - mExchangeStartMs,
                                         mCurrentCmd.sessionPolicy.totalBudgetMs,
                                         !debugRfLimitsBypassed()))
    {
        logInfoP("2W attempt skipped: complete authenticated windows exceed remaining session budget node=%06X preamble=%u",
                 mCurrentCmd.destNodeId, lPreamble);
        notifyCommandExchangeResult(mCurrentCmd,
            mCurrentCmd.retries ? IoHomeCommandExchangeResult::SessionExhausted
                                : IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        notifyTrackedStatusPollFailure(mModule, mCurrentCmd, mCurrentCmd.hadAuthenticatedAccept);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
        return;
    }
    const uint32_t l1WTxFreqHz = IOHC_FREQUENCIES[mCurrentFreqIdx];
    const uint32_t l2WTxFreqHz = mCurrentCmd.twoWayTxFreqIdx < IOHC_NUM_FREQUENCIES
                                     ? IOHC_FREQUENCIES[mCurrentCmd.twoWayTxFreqIdx]
                                     : kNormal2WTxFreqHz;
    const RadioError lPrepErr = lIs1WFrame ? configureTxRadio(lPreamble, &l1WTxFreqHz)
                                            : configureTxRadio(lPreamble, &l2WTxFreqHz);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
            logInfoP("KeyImport directed failure: candidate=%06X stage=tx_failed reason=radio_config err=%d",
                     mCurrentCmd.destNodeId, static_cast<int>(lPrepErr));
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
        return;
    }

    if (!lIs1WFrame)
        tracePairDiagnosticTx2W(mTxFrame, lPreamble);

    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen, false,
                                                      IoHomeReplyRole::None, lIs1WFrame ? nullptr : &lAttemptPlan);
    if (lErr == RadioError::SessionBudgetExceeded)
    {
        notifyCommandExchangeResult(mCurrentCmd,
            mCurrentCmd.retries ? IoHomeCommandExchangeResult::SessionExhausted
                                : IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        notifyTrackedStatusPollFailure(mModule, mCurrentCmd, mCurrentCmd.hadAuthenticatedAccept);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
        return;
    }
    if (lErr == RadioError::None)
    {
        if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
        {
            mDirectedRequestTxStartUs = micros();
            mDirectedRequestTxEndUs = 0;
            mDirectedRxReadyUs = 0;
            mDirectedFirstPreambleUs = 0;
            mDirectedFirstSyncUs = 0;
            mDirectedWrongSourceSeen = false;
            mDirectedWrongCommandSeen = false;
            const std::string lRaw = hexDump(mTxBuffer, mTxLen);
            logInfoP("KeyImport directed TX: candidate=%06X raw=%s len=%u ctrl0=%02X ctrl1=%02X src=%06X dst=%06X cmd=%02X payload=%02X freq=%lu preamble=%u lbt=not-applied txStartUs=%lu",
                     mCurrentCmd.destNodeId, lRaw.c_str(),
                     static_cast<unsigned>(mTxLen),
                     static_cast<unsigned>(mTxFrame.ctrlByte0),
                     static_cast<unsigned>(mTxFrame.ctrlByte1),
                     mTxFrame.getSrcNodeId(), mTxFrame.getDestNodeId(),
                     static_cast<unsigned>(static_cast<uint8_t>(mTxFrame.commandId)),
                     static_cast<unsigned>(mTxFrame.data[0]),
                     static_cast<unsigned long>(l2WTxFreqHz),
                     static_cast<unsigned>(lPreamble),
                     static_cast<unsigned long>(mDirectedRequestTxStartUs));
        }
        if (lIs1WFrame && !mSomfyWakeWarningLogged &&
            somfyOneWayWakeWarning(lOneWayPowerClass, lOneWayManufacturer, mOneWayWakeMs))
        {
            mSomfyWakeWarningLogged = true;
            logInfoP("Somfy 1W wake is %u ms. The Izymo bench test lost reception at 520 ms.",
                     unsigned(mOneWayWakeMs));
        }
        if(!lIs1WFrame&&mCurrentCmd.command==IoHomeCommand::Execute&&mCurrentCmd.retryReason==TwoWayRetryReason::NoClosingReply)
            mCurrentCmd.executeResent=true;
        if (!lIs1WFrame) {
            // Timing sample initialized before the accepted tx_started snapshot.
        }
        mStateTimer = millis();
        mState = ControllerState::TxInProgress;
    }
    else if (lErr == RadioError::Busy)
    {
        return;
    }
    else
    {
        if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
            logInfoP("KeyImport directed failure: candidate=%06X stage=tx_failed reason=radio_transmit err=%d",
                     mCurrentCmd.destNodeId, static_cast<int>(lErr));
        if (lErr != RadioError::DutyCycleExceeded && !lIs1WFrame && ++mCurrentCmd.mediaAttempts < mCurrentCmd.sessionPolicy.rfAttempts &&
            uint32_t(millis()-mExchangeStartMs)<mCurrentCmd.sessionPolicy.totalBudgetMs) {
            mRetryAtMs=millis()+IOHC_RETRY_GAP_MS;
            logInfoP("Session media access failed; RF retry=%u/%u mode=%u stateRetry=%u wholeRetry=0",
                mCurrentCmd.mediaAttempts,mCurrentCmd.sessionPolicy.rfAttempts,mCurrentCmd.sessionPolicy.mode,mCurrentCmd.retries);
            return;
        }
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::MediaAccessFailed);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
    }
}

void IoHomeController::processTxInProgress()
{
    recordRadioTiming(IoHomeTimingEvent::ControllerCheck);
    const bool lObservedDone=mRadio.isTxDone(); // consumes the hardware completion event only once
    const bool lDone = mRadio.state() != RadioState::Transmitting || lObservedDone;
    if (lDone)
    {
        if(auto *timing=activeChallengeTiming())if(mQueuedTxFrame.commandId==IoHomeCommand::ChallengeResponse&&lObservedDone){
            timing->txDoneObservedUs=micros();timing->txDoneObserved=true;timing->cachedIrq=radioHealth().lastIrqStatus;
        }
        // Keep logging suppressed until RX has actually been re-armed.
        recordRadioTiming(IoHomeTimingEvent::ControllerDone);
        if (!mQueuedTxDoneObserved)
        {
            mQueuedTxDoneObserved = true;
            mQueuedTxDoneMs = millis();
            if(lObservedDone) { if (auto *counters=activeAttemptCounters()) ++counters->rfTxCompleted; }
            if(lObservedDone)observeBatteryDiagnostic(mCurrentCmd,IoHomeBatteryDiagnostic::State::RfCompleted);
        if(mCurrentCmd.active&&mCurrentCmd.heatingToken&&mCurrentCmd.heatingData[1]==0x61&&mCurrentCmd.heatingData[3]==0x10&&
           lObservedDone&&mQueuedTxFrame.commandId==IoHomeCommand::WritePrivate){
            mHeating[mCurrentCmd.sourceChannelIndex].presenceResult=IoHomeHeating::PresenceResult::RfSent;
            auto *channel=channelForQueueEntry(mCurrentCmd);if(channel)channel->onHomeAwayCommandStatus();
        }

            if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest &&
                !mAuthResponseSent && mDirectedRequestTxEndUs == 0)
                mDirectedRequestTxEndUs = micros();
            if ((mTxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) == 0)
            {
                markResponseTimingTxEnd();
                mAttemptTxDoneUs = mExchangeAuthTxEndValid && mAuthResponseSent ? mExchangeAuthTxEndUs : mExchangeRequestTxEndUs;
                mAttemptTxDoneValid = true;
                recordTwoWayTrace("tx_done_observed", mQueuedTxFrame, mQueuedTxWireLength);
            }
        }
        if (mTxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W)
        {
            if (mTx1WRepeatRemaining > 0)
            {
                --mTx1WRepeatRemaining;
                mTx1WRepeatTimer = millis();
                mState = ControllerState::Tx1WRepeat;
            }
            else
            {
                notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::Completed);
                mCurrentCmd.active = false;
                mState = ControllerState::Idle;
            }
            return;
        }
        recordRadioTiming(IoHomeTimingEvent::ControllerRxBegin);
        const RadioError lRxErr = startReceive();
        recordRadioTiming(IoHomeTimingEvent::ControllerRxReturn);
        if (lRxErr == RadioError::Busy)
        {
            // RX reentry is bounded too; never reserve the owner indefinitely.
            if (static_cast<uint32_t>(millis() - mQueuedTxDoneMs) < mResponseTimeoutMs)
                return;
        }
        if (lRxErr != RadioError::None)
        {
            notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active = false;
            mState = ControllerState::Idle;
            return;
        }
        mRxScanLastSwitch = micros();
        mAttemptRxReadyUs = micros();
        if(mChallengeTimings&&mChallengeTimingCount&&mQueuedTxFrame.commandId==IoHomeCommand::ChallengeResponse){
            auto &timing=mChallengeTimings[(mChallengeTimingCount-1)%8];
            if(timing.txAccepted&&!timing.rxRearmed&&timing.peer==mCurrentCmd.destNodeId){timing.rxRearmedUs=mAttemptRxReadyUs;timing.rxRearmed=true;}
        }
        mChallengeCritical=false;
        recordTwoWayTrace("rx_ready", mQueuedTxFrame, mQueuedTxWireLength);
        if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest &&
            !mAuthResponseSent && mDirectedRxReadyUs == 0)
            mDirectedRxReadyUs = mRxScanLastSwitch;
        // Response timeout starts at observed TX end, never at TX start or an
        // arbitrarily delayed successful RX reopen. Selector stays unchanged.
        mStateTimer = mQueuedTxDoneMs;
        mState = ControllerState::WaitResponse;
    }
    else if (static_cast<uint32_t>(millis() - mStateTimer) > currentTxTimeoutMs())
    {
        // Airtime was already charged at acceptance, even if the done IRQ was lost.
        if (!mQueuedTxDoneObserved)
        {
            mQueuedTxDoneObserved = true;
        }
        recordTwoWayTrace("tx_timeout", mQueuedTxFrame, mQueuedTxWireLength);
        mRadio.standby();
        if (startReceive() == RadioError::None)
            mRxScanLastSwitch = micros();
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
    }
}

void IoHomeController::processTx1WRepeat()
{
    const auto power=effectiveOneWayPowerClass(channelForQueueEntry(mCurrentCmd));
    const uint32_t gap=power==OneWayPowerClass::ShortBurst||power==OneWayPowerClass::WakeBurst?0:IOHC_1W_REPEAT_INTERVAL_MS;
    if (uint32_t(millis() - mTx1WRepeatTimer) < gap)
        return;

    if (mTx1WHopFrequencies)
    {
        // Advance to the next io-homecontrol channel so the four transmissions
        // of a queued 1W command cover all three frequencies, matching the
        // frequency agility of a real one-way remote.
        const uint8_t lNextFreqIdx = (mCurrentFreqIdx + 1) % IOHC_NUM_FREQUENCIES;
        const RadioError lFreqErr = mRadio.setFrequency(IOHC_FREQUENCIES[lNextFreqIdx]);
        if (lFreqErr == RadioError::Busy)
            return; // radio busy: retry next loop without changing channel
        if (lFreqErr == RadioError::None)
            mCurrentFreqIdx = lNextFreqIdx;
    }

    const uint8_t lCopyIndex = static_cast<uint8_t>(IOHC_1W_REPEAT_COUNT - mTx1WRepeatRemaining);
    const OneWayCopyShape lShape = queuedOneWayCopyShape(lCopyIndex);
    mTxFrame.setLowPower(lShape.lowPower);
    mTxLen = mTxFrame.serialize(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
        return;
    }
    const RadioError lErr = startTransmitWithPreamble(mTxBuffer, mTxLen, lShape.preamble);
    if (lErr == RadioError::None)
    {
        if (mPairDiagnosticTraceEnabled)
        {
            const uint32_t lRepeatFreqHz = (mCurrentFreqIdx < IOHC_NUM_FREQUENCIES) ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0;
            logInfoP("PairDiag: 1W repeat tx remaining=%u len=%u pre=%u ch=%u freq=%lu",
                     static_cast<unsigned>(mTx1WRepeatRemaining),
                     static_cast<unsigned>(mTxLen),
                     static_cast<unsigned>(lShape.preamble),
                     static_cast<unsigned>(iohcChannelNumberForFrequency(lRepeatFreqHz)),
                     static_cast<unsigned long>(lRepeatFreqHz));
        }
        mStateTimer = millis();
        mState = ControllerState::TxInProgress;
    }
    else if (lErr == RadioError::Busy)
    {
        return;
    }
    else
    {
        notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active = false;
        mState = ControllerState::Idle;
    }
}

void IoHomeController::processWaitResponse()
{
    if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
    {
        if (mRadio.isPreambleDetected() && mDirectedFirstPreambleUs == 0)
            mDirectedFirstPreambleUs = micros();
        if (mRadio.isSyncDetected() && mDirectedFirstSyncUs == 0)
            mDirectedFirstSyncUs = micros();
    }
    // A persistent preamble may extend one RX window, never the complete
    // exchange budget. Otherwise a stuck/noisy preamble can hold this state forever.
    const bool budgetExpired=uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs;
    if(budgetExpired)mStateTimer=millis()-mResponseTimeoutMs;
    if (!budgetExpired && !mDamagedFirstReply && holdReceiveActivity(micros(),mRadio.isPreambleDetected(),mRadio.isSyncDetected(),
            kIsSX1262Radio ? 30000U : IoHomeRxHold::preambleUs(std::max<uint16_t>(IOHC_PREAMBLE_LONG,mLowPower2WWakePreamble)),
            kIsSX1262Radio ? 12000U : 20000U))
        return; // Never renew the caller's original response deadline on sticky IRQs.

    if (mSawChallenge && mWaitingFinalResponse && kIsSX1262Radio &&
        millis() - mStateTimer < IOHC_AUTH_DWELL_MS_SX1262)
    {
        // After sending 0x3D stay in RX on the same channel for a short dwell
        // before allowing RX scan/retry handling.
        return;
    }

    if (mDamagedFirstReply || millis() - mStateTimer >= mResponseTimeoutMs)
    {
        if (!mResponseTimeoutRecorded) {
            mResponseTimeoutRecorded = true;
            if (mDamagedFirstReply) ++mRfCounters.damagedFirstReplies;
            else ++mRfCounters.timeoutAttempts;
            const char *reason = mDamagedFirstReply ? "damaged_first_reply" : "response_timeout";
            recordTwoWayTrace(reason, mQueuedTxFrame, mQueuedTxWireLength);
            mAttemptTimeoutTrace = mTwoWayTraceCount;
            mAttemptTimeoutGeneration = mCurrentCmd.observationGeneration;
            editTwoWayTracePoint(mAttemptTimeoutTrace).failureReason=reason;
        }
        const auto failExchange = [this]() {
            const IoHomeQueueEntry lFailedCmd = mCurrentCmd;
            const bool lAfterChallenge = mSawChallenge && mWaitingFinalResponse;
            if (lFailedCmd.command == IoHomeCommand::Discover2ERequest)
            {
                const char *lStage = lAfterChallenge ? "no_final_2f" :
                    mDirectedWrongCommandSeen ? "valid_packet_wrong_command" :
                    mDirectedWrongSourceSeen ? "valid_packet_wrong_source" :
                    mDirectedFirstSyncUs != 0 ? "sync_no_valid_packet" :
                    mDirectedFirstPreambleUs != 0 ? "preamble_no_sync" :
                    mRadio.preambleEvidenceAvailable() ? "no_preamble_observed" : "preamble_not_available";
                logInfoP("KeyImport directed timeout: candidate=%06X stage=%s requestTx=%lu/%lu rxReady=%lu firstPreamble=%lu firstSync=%lu challenge=%u authTx=%u final2F=0",
                         lFailedCmd.destNodeId,
                         lStage,
                         static_cast<unsigned long>(mDirectedRequestTxStartUs),
                         static_cast<unsigned long>(mDirectedRequestTxEndUs),
                         static_cast<unsigned long>(mDirectedRxReadyUs),
                         static_cast<unsigned long>(mDirectedFirstPreambleUs),
                         static_cast<unsigned long>(mDirectedFirstSyncUs),
                         mSawChallenge ? 1U : 0U,
                         mAuthResponseSent ? 1U : 0U);
            }
            recordExchangeFailure(lFailedCmd, lAfterChallenge);
            mDamagedFirstReply = false;
            mCurrentCmd.active = false;
            mWaitingFinalResponse = false;
            mSawChallenge = false;
            mAuthResponseSent = false;
            mRetryAtMs = 0;
            mExchangeStartMs = 0;
            mResponseTimeoutMs = IOHC_RX_TIMEOUT_MS;
            mState = ControllerState::Idle;
            notifyTrackedStatusPollFailure(mModule, lFailedCmd,
                                           lAfterChallenge || lFailedCmd.hadAuthenticatedAccept);
        };

        const uint8_t lMaxRetries = mCurrentCmd.maxAttempts > 0
                                        ? static_cast<uint8_t>(mCurrentCmd.maxAttempts - 1U)
                                        : 0U;

        // An authenticated Execute may already be acting. Mirror the reference
        // policy: only a peer that has previously closed an Execute exchange,
        // only a repeatable absolute command, and only one resend after a
        // longer settle gap. Devices that normally stay silent are accepted as
        // unconfirmed without replaying the movement.
        if (mCurrentCmd.active && mCurrentCmd.command == IoHomeCommand::Execute &&
            mSawChallenge && mWaitingFinalResponse)
        {
            if (mRetryAtMs == 0)
            {
                mCurrentCmd.hadAuthenticatedAccept = true;
                if (mCurrentCmd.authenticatedUnconfirmedTries != UINT8_MAX)
                    ++mCurrentCmd.authenticatedUnconfirmedTries;

                IoHomecontrolChannel *lChannel = channelForQueueEntry(mCurrentCmd);
                const bool lRepeatable = repeatSafeExecute(mCurrentCmd);
                const bool lKnownConfirmer = lChannel && lChannel->mayConfirmExecute();
                const bool lRetrySafe = lKnownConfirmer && lRepeatable &&
                                        mCurrentCmd.authenticatedUnconfirmedTries <= 1U &&
                                        mCurrentCmd.retries < lMaxRetries &&
                                        millis() - mExchangeStartMs + IOHC_UNCONFIRMED_EXECUTE_RETRY_GAP_MS <
                                            mCurrentCmd.sessionPolicy.totalBudgetMs;
                if (!lRetrySafe)
                {
                    logInfoP("Command: Execute to 0x%06X authenticated but execution unconfirmed; no resend (confirms=%s repeatable=%s)",
                             mCurrentCmd.destNodeId,
                             lKnownConfirmer ? "yes" : "no",
                             lRepeatable ? "yes" : "no");
                    failExchange();
                    return;
                }

                mCurrentCmd.retryReason = TwoWayRetryReason::NoClosingReply;
                mCurrentCmd.previousChallengeSeen = true;
                mCurrentCmd.previousChallengeResponseSent = mAuthResponseSent;
                mCurrentCmd.previousFinalResponseSeen = false;
                mCurrentCmd.previousStatusSeen = false;
                mRetryAtMs = millis() + IOHC_UNCONFIRMED_EXECUTE_RETRY_GAP_MS;
                logInfoP("Command: Execute to 0x%06X authenticated but execution unconfirmed; one targeted resend in %u ms",
                         mCurrentCmd.destNodeId,
                         static_cast<unsigned>(IOHC_UNCONFIRMED_EXECUTE_RETRY_GAP_MS));
                return;
            }

            if (uint32_t(millis()-mRetryAtMs)>=0x80000000UL)
                return;
        }

        // Once any try was authenticated, a later silent retry must retain the
        // accepted-unconfirmed outcome and must never trigger a third copy.
        if (mCurrentCmd.hadAuthenticatedAccept && !mSawChallenge && mRetryAtMs == 0)
        {
            failExchange();
            return;
        }

        // EXCHANGE_MAX_ATTEMPTS counts the initial transmission. Do not add a
        // trailing retry gap when the last permitted attempt has timed out.
        if (!mCurrentCmd.active || mCurrentCmd.retries >= lMaxRetries ||
            millis() - mExchangeStartMs >= mCurrentCmd.sessionPolicy.totalBudgetMs)
        {
            failExchange();
            return;
        }

        if (mRetryAtMs == 0)
        {
            mCurrentCmd.retryReason = mDamagedFirstReply ? TwoWayRetryReason::DamagedFirstReply : TwoWayRetryReason::NoResponse;
            mCurrentCmd.previousChallengeSeen = mSawChallenge;
            mCurrentCmd.previousChallengeResponseSent = mAuthResponseSent;
            mCurrentCmd.previousFinalResponseSeen = false;
            mCurrentCmd.previousStatusSeen = false;
            mRetryAtMs = millis() + IOHC_RETRY_GAP_MS;
            return;
        }

        if (uint32_t(millis()-mRetryAtMs)>=0x80000000UL)
            return;

        mRetryAtMs = 0;

        // A long response window may consume the remaining wall-clock budget
        // while the retry gap is pending. In that case, do not start a new TX.
        if (millis() - mExchangeStartMs >= mCurrentCmd.sessionPolicy.totalBudgetMs)
        {
            failExchange();
            return;
        }

        // No response — retry the controller-originated 2W command on CH2.
        // RX may scan/hop while waiting, but TX must not be moved to CH1/CH3.
        if (mCurrentCmd.active && mCurrentCmd.retries < lMaxRetries)
        {
            const IoHomeQueueEntry lFailedCmd = mCurrentCmd;
            const bool lAfterChallenge = mSawChallenge;
            mCurrentCmd.retries++;
            mWaitingFinalResponse = false;
            mSawChallenge = false;
            mAuthResponseSent = false;
            mResponseTimeoutMs = IOHC_RX_TIMEOUT_MS;
            if (buildTxFrame(mCurrentCmd))
                mState = ControllerState::TxPending;
            else
            {
                recordExchangeFailure(lFailedCmd, lAfterChallenge);
                mCurrentCmd.active = false;
                mWaitingFinalResponse = false;
                mSawChallenge = false;
                mState = ControllerState::Idle;
                notifyTrackedStatusPollFailure(mModule, lFailedCmd, lAfterChallenge);
            }
        }
        else
        {
            failExchange();
        }
    }
}

void IoHomeController::processResponse()
{
    if(mCurrentCmd.automaticPosition&&(
       uint32_t(millis()-mStateTimer)>=mResponseTimeoutMs||
       uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs||
       mLastResponseFreqIdx!=mCurrentCmd.twoWayTxFreqIdx||(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W))) {
        mState=ControllerState::WaitResponse;return;
    }

    if(mCurrentCmd.twoWayProfileBoundExecute&&!sampleIdentityMatches(mCurrentCmd.sourceChannelIndex,mCurrentCmd.destNodeId,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision)) {
        notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
        mCurrentCmd.active=false;mState=ControllerState::Idle;return;
    }
    if (mCurrentCmd.ownedStatusPoll) {
        auto *ch=mModule?mModule->getChannel(mCurrentCmd.sourceChannelIndex):nullptr;
        if (!ch || !ch->isPaired() || ch->getNodeId()!=mCurrentCmd.destNodeId ||
            ch->productContextRevision()!=mCurrentCmd.productContextRevision ||
            (mCurrentCmd.trackedStatusPoll &&
             (ch->statusPollEpoch()!=mCurrentCmd.statusPollEpoch ||
              int32_t(millis()-mCurrentCmd.statusPollEpoch)>=0)) ||
            std::memcmp(ch->getEncryptionKey(),mCurrentCmd.managementKey,16)) {
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
    }
    // An active 2W exchange is unicast. An unrelated frame must neither answer
    // its challenge nor complete the queued command. Keep listening for the
    // expected peer until the normal timeout expires.
    if (!mCurrentCmd.active ||
        mRxFrame.getSrcNodeId() != mCurrentCmd.destNodeId ||
        mRxFrame.getDestNodeId() != mOwnNodeId)
    {
        if (mCurrentCmd.active)
        {
            mCurrentCmd.sawWrongPeer = true;
            ++mRfCounters.wrongPeerFrames;
            if (auto *counters=activeAttemptCounters()) ++counters->rxWrongPeer;
            recordTwoWayTrace("rx_wrong_peer", mRxFrame, mRxRawLen);
        }
        if (mCurrentCmd.active && mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
        {
            mDirectedWrongSourceSeen = true;
            logInfoP("KeyImport directed RX: candidate=%06X stage=valid_packet_wrong_source src=%06X dst=%06X cmd=%02X",
                     mCurrentCmd.destNodeId, mRxFrame.getSrcNodeId(),
                     mRxFrame.getDestNodeId(),
                     static_cast<unsigned>(static_cast<uint8_t>(mRxFrame.commandId)));
        }
        dispatchRxFrame();
        if (mState == ControllerState::ProcessResponse)
            mState = ControllerState::WaitResponse;
        return;
    }

    if (mExchangeRequestSessionId != mTwoWaySessionId ||
        mLastResponseFreqIdx != mExchangeRequestFrequency ||
        uint32_t(mLastRxReadMs - mStateTimer) >= mResponseTimeoutMs) {
        recordTwoWayTrace("rx_outside_exchange", mRxFrame, mRxRawLen);
        mState = ControllerState::WaitResponse;
        return;
    }

    if(mCurrentCmd.atlanticToken){
        if(!atlanticContextMatches()||mCurrentCmd.atlanticToken!=mAtlantic.status.session||mAtlantic.status.stage!=AtlanticStage::Probing){
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        const bool expired=uint32_t(millis()-mStateTimer)>=mResponseTimeoutMs;
        if(expired||mLastResponseFreqIdx!=mCurrentCmd.twoWayTxFreqIdx||(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)){mState=ControllerState::WaitResponse;return;}
        if(mRxFrame.commandId==IoHomeCommand::WritePrivateResponse){
            IoHomeHeating::Value value;
            if(!mSawChallenge||!mAuthResponseSent ||
               !IoHomeHeating::decodeReply(mCurrentCmd.heatingData,mCurrentCmd.heatingLength,mRxFrame.data,mRxFrame.dataLen,value)){
                mState=ControllerState::WaitResponse;return;
            }
        } else if(mRxFrame.commandId!=IoHomeCommand::ChallengeRequest&&mRxFrame.commandId!=IoHomeCommand::ErrorResponse){
            mState=ControllerState::WaitResponse;return;
        }
    }
    if(mCurrentCmd.heatingToken){
        if(!heatingContextMatches(mCurrentCmd)){
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        const bool expired=uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs ||
            uint32_t(millis()-mStateTimer)>=mResponseTimeoutMs;
        if(expired || mLastResponseFreqIdx!=mCurrentCmd.twoWayTxFreqIdx || (mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)){mState=ControllerState::WaitResponse;return;}
        if(mRxFrame.commandId==IoHomeCommand::WritePrivateResponse){
            IoHomeHeating::Value value;
            if(!mSawChallenge||!mAuthResponseSent ||
               !IoHomeHeating::decodeReply(mCurrentCmd.heatingData,mCurrentCmd.heatingLength,mRxFrame.data,mRxFrame.dataLen,value)){
                mHeating[mCurrentCmd.sourceChannelIndex].result=IoHomeHeating::State::Result::Invalid;
                mState=ControllerState::WaitResponse;return;
            }
        } else if(mRxFrame.commandId!=IoHomeCommand::ChallengeRequest && mRxFrame.commandId!=IoHomeCommand::ErrorResponse){
            mState=ControllerState::WaitResponse;return;
        }
    }

    if(mCurrentCmd.rcmToken) {
        if(mCurrentCmd.rcmToken!=mRcmToken || !mReceiveConfiguration.active()) {
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        if(mRxFrame.commandId==IoHomeCommand::NodeVerifyResponse && mRxFrame.dataLen>=3) {
            mReceiveConfiguration.prerequisite(mRcmPeer,mRcmKey,mRcmRevision,0x37,millis());
            recordResponseTiming(true);
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::Completed);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        if(mRxFrame.commandId==IoHomeCommand::ErrorResponse) {
            mReceiveConfiguration.cancel();
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::ExplicitlyRejected);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        mState=ControllerState::WaitResponse;return;
    }
    if(mCurrentCmd.keyPrimitiveToken && mCurrentCmd.keyPrimitiveToken==mGetKeyOfNode.token) {
        auto *channel=channelForQueueEntry(mCurrentCmd);
        const bool current=channel && channel->productContextRevision()==mGetKeyOfNode.revision &&
            channel->getNodeId()==mGetKeyOfNode.peer &&
            (mGetKeyOfNode.stage==GetKeyStage::Waiting ? !std::memcmp(mSystemKey,mGetKeyOfNode.oldKey,16) :
             !std::memcmp(mSystemKey,mGetKeyOfNode.importedKey,16));
        if(!current || (mGetKeyOfNode.stage!=GetKeyStage::Waiting && mGetKeyOfNode.authentication!=GetKeyAuthentication::Pending)) {
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        if(mCurrentCmd.command==IoHomeCommand::LaunchKeyTransfer && mRxFrame.commandId==IoHomeCommand::KeyTransfer && mRxFrame.dataLen==16) {
            uint8_t transcript[7]={0x38};std::memcpy(transcript+1,mGetKeyOfNode.challenge,6);
            if(!IoHomeCrypto::crypt2WKeyXor(transcript,7,mGetKeyOfNode.challenge,mRxFrame.data,IOHC_TRANSFER_KEY,mGetKeyOfNode.importedKey)) {
                notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
                mCurrentCmd.active=false;mState=ControllerState::Idle;return;
            }
            std::memcpy(mGetKeyOfNode.encryptedKey,mRxFrame.data,16);
            // Exact primitive commits before optional authentication. Never roll
            // back this imported key if later auth is absent, invalid or cancelled.
            setSystemKey(mGetKeyOfNode.importedKey);mGetKeyOfNode.stage=GetKeyStage::Committed;
#ifndef TEST_NATIVE
            mGetKeyOfNode.durable=mModule->prepareTwoWayPersistence();
#else
            mGetKeyOfNode.durable=true; // Durable journal is independently fault-tested.
#endif
            mCurrentCmd.active=false;mState=ControllerState::Idle;
            if(mGetKeyOfNode.authenticate && !mGetKeyOfNode.durable)mGetKeyOfNode.authentication=GetKeyAuthentication::Failed;
            if(mGetKeyOfNode.authenticate && mGetKeyOfNode.durable) {
                IoHomeCrypto::generateChallenge(mGetKeyOfNode.authChallenge);mGetKeyOfNode.authentication=GetKeyAuthentication::Pending;
                IoHomeQueueEntry entry{};entry.command=IoHomeCommand::ChallengeRequest;entry.destNodeId=mGetKeyOfNode.peer;
                entry.encKey=mGetKeyOfNode.importedKey;entry.sourceChannelIndex=channelIndexFor(channel);
                entry.keyPrimitiveToken=mGetKeyOfNode.token;entry.productContextRevision=mGetKeyOfNode.revision;entry.maxAttempts=1;entry.active=true;
                if(!queuePush(entry))mGetKeyOfNode.authentication=GetKeyAuthentication::Failed;
            }
            return;
        }
        if(mCurrentCmd.command==IoHomeCommand::ChallengeRequest && mRxFrame.commandId==IoHomeCommand::ChallengeResponse && mRxFrame.dataLen==6) {
            uint8_t transcript[17]={0x32},expected[6]{};std::memcpy(transcript+1,mGetKeyOfNode.encryptedKey,16);
            bool valid=IoHomeCrypto::createHmac2W(transcript,17,mGetKeyOfNode.authChallenge,mGetKeyOfNode.importedKey,expected);
            uint8_t diff=0;for(uint8_t i=0;i<6;++i)diff|=expected[i]^mRxFrame.data[i];
            mGetKeyOfNode.authentication=valid&&!diff?GetKeyAuthentication::Passed:GetKeyAuthentication::Failed;
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
    }

    if (mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
    {
        const bool lChallenge = mRxFrame.commandId == IoHomeCommand::ChallengeRequest &&
                                !mAuthResponseSent && mRxFrame.dataLen >= 6;
        const bool lFinal = mRxFrame.commandId == IoHomeCommand::Discover2EResponse &&
                            mRxFrame.dataLen == 1 && mRxFrame.data[0] == mCurrentCmd.param &&
                            (mRxFrame.ctrlByte0 & IOHC_CTRL0_END) != 0 &&
                            (mRxFrame.ctrlByte0 & IOHC_CTRL0_START) == 0 &&
                            mSawChallenge && mWaitingFinalResponse;
        if (!lChallenge && !lFinal && mRxFrame.commandId != IoHomeCommand::ErrorResponse)
        {
            mDirectedWrongCommandSeen = true;
            logInfoP("KeyImport directed RX: candidate=%06X stage=valid_packet_wrong_command cmd=%02X challenge=%u authTx=%u",
                     mCurrentCmd.destNodeId,
                     static_cast<unsigned>(static_cast<uint8_t>(mRxFrame.commandId)),
                     mSawChallenge ? 1U : 0U, mAuthResponseSent ? 1U : 0U);
            dispatchRxFrame();
            mState = ControllerState::WaitResponse;
            return;
        }
    }

    if(mCurrentCmd.sensorSubscriptionToken){
        if(!solarEntryMatches(mCurrentCmd)){
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        const auto *sensor=solarSensor(mCurrentCmd.sourceChannelIndex);
        bool valid=false;
        if(sensor&&mLastResponseFreqIdx==mCurrentCmd.twoWayTxFreqIdx&&uint32_t(millis()-mStateTimer)<mResponseTimeoutMs&&
           !(mRxFrame.ctrlByte0&(IOHC_CTRL0_MODE_1W|IOHC_CTRL0_START))&&(mRxFrame.ctrlByte0&IOHC_CTRL0_END)){
            if(mRxFrame.commandId==IoHomeCommand::ChallengeRequest)valid=mRxFrame.dataLen==6&&!mAuthResponseSent;
            else if(mRxFrame.commandId==IoHomeCommand::StatusUpdate&&mSawChallenge&&mAuthResponseSent&&mWaitingFinalResponse){
                IoHomeSensorSubscription::Sample decoded;valid=IoHomeSensorSubscription::decode(sensor->event,mRxFrame,decoded,mLastResponseFreqIdx,mLastRxReadMs,millis());
            }else if(mRxFrame.commandId==IoHomeCommand::ErrorResponse)valid=true;
        }
        if(!valid){mState=ControllerState::WaitResponse;return;}
    }
    auto disposition=ioHomeResponseDisposition(mCurrentCmd.command,mRxFrame);
    if(mCurrentCmd.command==IoHomeCommand::Identify&&mSawChallenge&&mAuthResponseSent&&
       mRxFrame.commandId==IoHomeCommand::ErrorResponse&&mRxFrame.dataLen==1&&mRxFrame.data[0]==3) {
        logInfoP("Identify raw_result=FE03 possible_jog_response=1 stopped_confirmation=required");
        disposition=IoHomeResponseDisposition::Accepted;
    }
    if(disposition==IoHomeResponseDisposition::Accepted&&mRxFrame.commandId==IoHomeCommand::StatusUpdate) {
        const auto last=ioHomeDecodeLastCommand(mRxFrame);
        if(last.valid&&last.node!=mOwnNodeId)disposition=IoHomeResponseDisposition::Ignore;
    }
    if(disposition==IoHomeResponseDisposition::Ignore) {if (auto *counters=activeAttemptCounters()) ++counters->rxUnmatched;mCurrentCmd.sawUnexpectedResponse=true;recordTwoWayTrace("rx_unexpected",mRxFrame,mRxRawLen);dispatchRxFrame();mState=ControllerState::WaitResponse;return;}
    if (!mCurrentCmd.registerReadToken && mCurrentCmd.background && mCurrentCmd.command == IoHomeCommand::Private &&
        mCurrentCmd.param == 3 && mRxFrame.commandId == IoHomeCommand::PrivateResponse &&
        mRxFrame.dataLen < 8)
    {
        mCurrentCmd.sawUnexpectedResponse = true;
        recordTwoWayTrace("rx_invalid_status", mRxFrame, mRxRawLen);
        mState = ControllerState::WaitResponse;
        return;
    }
    mLastResponseTimingSample.disposition=disposition;
    if(mRxFrame.commandId==IoHomeCommand::ErrorResponse) {
        mLastResponseTimingSample.peerResultLength=mRxFrame.dataLen;
        std::memcpy(mLastResponseTimingSample.peerResult,mRxFrame.data,mRxFrame.dataLen);
    }

    if(mCurrentCmd.limitationToken) {
        const uint8_t c=mCurrentCmd.sourceChannelIndex;IoHomeLimitationStatus sample;
        if(c>=16||!managementIdentityMatches(mCurrentCmd)||!mLimitations[c].active||
           mCurrentCmd.limitationToken!=mLimitations[c].snapshot.refreshToken) {
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        if (mRxFrame.commandId != IoHomeCommand::ChallengeRequest &&
            (!(mRxFrame.ctrlByte0 & IOHC_CTRL0_END) ||
             (mRxFrame.ctrlByte0 & (IOHC_CTRL0_START | IOHC_CTRL0_MODE_1W)) ||
             (mRxFrame.commandId == IoHomeCommand::ErrorResponse && mRxFrame.dataLen != 1)))
        {
            mState = ControllerState::WaitResponse;
            return;
        }
        // No authentication requirement inferred from an unrelated service.
        if(mRxFrame.commandId!=IoHomeCommand::ErrorResponse) {
            if(!ioHomeDecodeLimitationStatus(mRxFrame,sample)) {
                mState=ControllerState::WaitResponse;return;
            }
            auto &state=mLimitations[c];
            state.snapshot.accept(static_cast<IoHomeLimitationType>(mCurrentCmd.param),sample,millis());
        }
    }
    if (mCurrentCmd.limitationEntryRead)
    {
        if (!managementIdentityMatches(mCurrentCmd))
        {
            notifyCommandExchangeResult(mCurrentCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active = false;
            mState = ControllerState::Idle;
            return;
        }
        IoHomeLimitationEntry sample{};
        const bool valid = mRxFrame.commandId == IoHomeCommand::ChallengeRequest
            ? mRxFrame.dataLen == 6 && !(mRxFrame.ctrlByte0 & (IOHC_CTRL0_MODE_1W | IOHC_CTRL0_START))
            : mRxFrame.commandId == IoHomeCommand::ErrorResponse
                ? mRxFrame.dataLen == 1 && (mRxFrame.ctrlByte0 & IOHC_CTRL0_END) &&
                  !(mRxFrame.ctrlByte0 & (IOHC_CTRL0_MODE_1W | IOHC_CTRL0_START))
                : ioHomeDecodeLimitationEntry(mRxFrame, sample);
        if (!valid)
        {
            mState = ControllerState::WaitResponse;
            return;
        }
        if (mRxFrame.commandId == IoHomeCommand::LimitationStatusResponse)
        {
            const auto time = ioHomeDecodeLimitationTimer(sample.timeRaw);
            logInfoP("Limitation entry selector=%02X node=%06X code=%u state=%u value=%04X fp=%04X originator=%u time_raw=%u timer_kind=%u seconds=%u",
                     mCurrentCmd.param, mCurrentCmd.destNodeId, sample.code, sample.state,
                     sample.valueRaw, sample.fpRaw, sample.originator, sample.timeRaw,
                     unsigned(time.kind), time.seconds);
            (void)time;
        }
    }
    // These recovered read services cannot complete on an unrelated opcode
    // or the legacy descriptor's too-short Priority ACK.
    if(mCurrentCmd.statusMpFpProbe) {
        if(!statusProbeContextMatches(mCurrentCmd)){mCurrentCmd.active=false;mState=ControllerState::Idle;return;}
        const bool expired=uint32_t(millis()-mStateTimer)>=mResponseTimeoutMs||
            uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs;
        if(expired||mLastResponseFreqIdx!=mCurrentCmd.twoWayTxFreqIdx||(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)) {mState=ControllerState::WaitResponse;return;}
        if(mCurrentCmd.statusFpHigh&&mRxFrame.commandId==IoHomeCommand::PrivateResponse&&
           (!(mRxFrame.ctrlByte0&IOHC_CTRL0_END)||(mRxFrame.ctrlByte0&IOHC_CTRL0_START)||
            !ioHomeHighFpReplyMatches(mCurrentCmd.statusFpHigh,mRxFrame.data,mRxFrame.dataLen))) {mState=ControllerState::WaitResponse;return;}
    }
    if(IoHomeFavorite::command(mCurrentCmd.command)) {
        if(!favoriteContext(mCurrentCmd)){mCurrentCmd.active=false;mState=ControllerState::Idle;return;}
        const bool expired=uint32_t(millis()-mStateTimer)>=mResponseTimeoutMs||uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs;
        uint16_t raw=0;
        IoHomeFavorite::DiagnosticReply observation;
        if (!expired && mLastResponseFreqIdx == mCurrentCmd.twoWayTxFreqIdx &&
            IoHomeFavorite::decodeDiagnostic(mRxFrame, observation)) {
            logInfoP("Favorite reply code=%u state=%u main_raw=%04X fpi1=%02X fpi2=%02X",
                     observation.code, observation.state, observation.mainRaw, observation.fpi1, observation.fpi2);
            for (uint8_t i = 0; i < 8; ++i)
                if (observation.fpi1 & (0x80U >> i))
                    logInfoP("Favorite reply FP%u raw=%04X", unsigned(i + 1), observation.fpRaw[i]);
        }
        if(expired||mLastResponseFreqIdx!=mCurrentCmd.twoWayTxFreqIdx||(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)||
           (mRxFrame.commandId==IoHomeCommand::ErrorResponse?mRxFrame.dataLen!=1:
            mRxFrame.commandId==IoHomeCommand::ChallengeRequest?mRxFrame.dataLen!=6:
            !(mRxFrame.ctrlByte0&IOHC_CTRL0_END)||(mRxFrame.ctrlByte0&IOHC_CTRL0_START)||!IoHomeFavorite::decode(mRxFrame,raw,favoriteState(mCurrentCmd.sourceChannelIndex).allowEmpty))) {
            mState=ControllerState::WaitResponse;return;
        }
    }
    const bool lPriorityRead = mCurrentCmd.managementRead &&
                               mCurrentCmd.command == IoHomeCommand::PriorityLevelRequest;
    if (lPriorityRead && mRxFrame.commandId != IoHomeCommand::ChallengeRequest)
    {
        if ((mRxFrame.ctrlByte0 & (IOHC_CTRL0_MODE_1W | IOHC_CTRL0_START)) ||
            !(mRxFrame.ctrlByte0 & IOHC_CTRL0_END) ||
            (mRxFrame.commandId == IoHomeCommand::ErrorResponse && mRxFrame.dataLen != 1) ||
            (mRxFrame.commandId == IoHomeCommand::PriorityLevelResponse &&
             (mRxFrame.dataLen != 3 || mRxFrame.data[0] != 0x05)))
        {
            mState = ControllerState::WaitResponse;
            return;
        }
    }
    if(mCurrentCmd.managementRead&&!IoHomeFavorite::command(mCurrentCmd.command)&&!mCurrentCmd.sensorSubscriptionToken&&!mCurrentCmd.heatingToken&&!mCurrentCmd.registerReadToken&&!mCurrentCmd.statusMpFpProbe&&!mCurrentCmd.limitationToken&&!mCurrentCmd.limitationEntryRead&&!mCurrentCmd.objectReadToken&&!mCurrentCmd.mpFpRead&&!mCurrentCmd.productActivationLength) {
        if(!managementIdentityMatches(mCurrentCmd)) {
            const auto failed=mCurrentCmd;
            mCurrentCmd.active=false;mState=ControllerState::Idle;
            notifyCommandExchangeResult(failed,IoHomeCommandExchangeResult::FailedBeforeAuthentication);return;
        }
        const auto expected=mCurrentCmd.command==IoHomeCommand::Private?IoHomeCommand::PrivateResponse:mCurrentCmd.command==IoHomeCommand::PriorityLevelRequest?IoHomeCommand::PriorityLevelResponse:mCurrentCmd.command==IoHomeCommand::SensorStatusRequest?IoHomeCommand::SensorStatusResponse:IoHomeCommand::SensorInformationResponse;
        const uint8_t minimum=mCurrentCmd.command==IoHomeCommand::Private?0:mCurrentCmd.command==IoHomeCommand::PriorityLevelRequest?3:mCurrentCmd.command==IoHomeCommand::SensorStatusRequest?6:17;
        if(mRxFrame.commandId!=IoHomeCommand::ChallengeRequest&&mRxFrame.commandId!=IoHomeCommand::ErrorResponse&&
            (mRxFrame.commandId!=expected||mRxFrame.dataLen<minimum)) {mState=ControllerState::WaitResponse;return;}
        if(mRxFrame.commandId==IoHomeCommand::ChallengeRequest&&mRxFrame.dataLen<6){mState=ControllerState::WaitResponse;return;}
        if(mRxFrame.commandId==IoHomeCommand::SensorStatusResponse) {
            IoHomeSensorStatus decoded;if(!ioHomeDecodeSensorStatus(mRxFrame.data,mRxFrame.dataLen,decoded)){mState=ControllerState::WaitResponse;return;}
        }
    }
    if(mCurrentCmd.mpFpRead) {
        if(!managementIdentityMatches(mCurrentCmd)) {mCurrentCmd.active=false;mState=ControllerState::Idle;return;}
        if(mRxFrame.commandId!=IoHomeCommand::ChallengeRequest&&mRxFrame.commandId!=IoHomeCommand::ErrorResponse) {
            IoHomeMpFpReply reply;
            if(mRxFrame.commandId!=IoHomeCommand::PrivateResponse||
               (mCurrentCmd.mpFpReadMode==3&&!ioHomeDecodeMpFpReply(mRxFrame.data,mRxFrame.dataLen,reply))||
               (mCurrentCmd.mpFpReadMode!=3&&mRxFrame.dataLen<5)||
               ((reply.present&mCurrentCmd.mpFpReadSelected)!=mCurrentCmd.mpFpReadSelected)) {
                mState=ControllerState::WaitResponse;return;
            }
        }
        if(mRxFrame.commandId==IoHomeCommand::ChallengeRequest&&mRxFrame.dataLen<6){mState=ControllerState::WaitResponse;return;}
    }
    if(mCurrentCmd.registerReadToken) {
        const bool expired=uint32_t(millis()-mExchangeStartMs)>=mCurrentCmd.sessionPolicy.totalBudgetMs||
            uint32_t(millis()-mStateTimer)>=mResponseTimeoutMs;
        if(expired||mLastResponseFreqIdx!=mCurrentCmd.twoWayTxFreqIdx||(mRxFrame.ctrlByte0&(IOHC_CTRL0_MODE_1W|IOHC_CTRL0_START))||!(mRxFrame.ctrlByte0&IOHC_CTRL0_END)) {mState=ControllerState::WaitResponse;return;}
        if(!atlanticRegisterContextMatches(mCurrentCmd)) {
            notifyCommandExchangeResult(mCurrentCmd,IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        if(mRxFrame.commandId!=IoHomeCommand::ChallengeRequest&&mRxFrame.commandId!=IoHomeCommand::ErrorResponse) {
            IoHomeAtlanticRead::Sample sample;
            if(!mSawChallenge||!mAuthResponseSent||
               !decodeAtlanticJobReply(mCurrentCmd,sample)) {mState=ControllerState::WaitResponse;return;}
        }
    }
    if(mCurrentCmd.objectReadToken) {
        if(mCurrentCmd.objectReadToken!=mObjectReadToken||!mObjectRead.active()||!managementIdentityMatches(mCurrentCmd) ||
            (mNaiaObjectWriting && !naiaControlAllowed())) {
            mObjectRead.fail(true);mCurrentCmd.active=false;mState=ControllerState::Idle;return;
        }
        const bool atlantic = mAtlanticObjectModel != AtlanticObjectModel::None;
        if (atlantic) {
            const auto evidence = receiveEvidence(mRxRawLen);
            if (mLastResponseFreqIdx != mCurrentCmd.twoWayTxFreqIdx ||
                (mRxFrame.ctrlByte0 & (IOHC_CTRL0_MODE_1W | IOHC_CTRL0_START)) ||
                !(mRxFrame.ctrlByte0 & IOHC_CTRL0_END) ||
                !evidence.admissible() || !evidence.transportCrcValid()) {
                mState = ControllerState::WaitResponse;
                return;
            }
        }
        bool accepted=false;
        if(mRxFrame.commandId==IoHomeCommand::ChallengeRequest) {
            if((mCurrentCmd.command!=IoHomeCommand::Unknown46Request &&
                mCurrentCmd.command!=IoHomeCommand::NaiaWriteOpen) || mRxFrame.dataLen<6){
                mState=ControllerState::WaitResponse;return;
            }
            accepted=true;
        } else if(mRxFrame.commandId==IoHomeCommand::ErrorResponse) accepted=mObjectRead.peerError(mCurrentCmd.destNodeId,mObjectReadToken,mRxFrame.data,mRxFrame.dataLen);
        else if(mCurrentCmd.command==IoHomeCommand::Unknown46Request&&mRxFrame.commandId==IoHomeCommand::Unknown46Response&&
                ((mSawChallenge&&mAuthResponseSent)||(atlantic&&!mSawChallenge)))
            accepted=mObjectRead.acceptOpening(mCurrentCmd.destNodeId,mObjectReadToken,0x47,mRxFrame.data,mRxFrame.dataLen);
        else if (mNaiaObjectWriting && mCurrentCmd.command == IoHomeCommand::NaiaWriteOpen &&
                 mRxFrame.commandId == IoHomeCommand::NaiaWriteOpenResponse && (!mSawChallenge || mAuthResponseSent))
            accepted = mObjectRead.acceptOpening(mCurrentCmd.destNodeId, mObjectReadToken, 0x49, mRxFrame.data, mRxFrame.dataLen);
        else if (mCurrentCmd.command == IoHomeCommand::Unknown4ARequest && mRxFrame.commandId == IoHomeCommand::Unknown4AResponse)
            accepted = mNaiaObjectWriting ?
                mObjectRead.acceptFixedWriteChunk(mCurrentCmd.destNodeId, mObjectReadToken, mRxFrame.data, mRxFrame.dataLen) :
                mObjectRead.acceptReadChunk(mCurrentCmd.destNodeId, mObjectReadToken, mRxFrame.data, mRxFrame.dataLen);
        if(!accepted){mState=ControllerState::WaitResponse;return;}
        if (atlantic && mAtlanticPreparing && mObjectRead.stage() == IoHomeObjectTransfer::Stage::Done &&
            mCurrentCmd.command == IoHomeCommand::Unknown46Request) {
            const auto now = millis();
            const uint32_t elapsed = now - mAtlanticObjectStartedMs;
            const uint16_t span = mAtlanticObjectModel == AtlanticObjectModel::Naia
                ? IoHomeNaiaRead::valueLength(mAtlanticObjectOffset)
                : IoHomeAlfeaRead::valueLength(mAtlanticObjectOffset);
            if (elapsed < 30000 && span &&
                mObjectRead.begin(IoHomeObjectTransfer::Direction::Read, mObjectReadPeer, mObjectReadToken,
                                  0x0C, 0x1002, mAtlanticObjectOffset, span, now, 30000 - elapsed, 0x08, 0, true,
                                  mAtlanticObjectModel == AtlanticObjectModel::Naia)) {
                mAtlanticPreparing = false;
                mAtlanticDataOpenPending = true;
                mObjectReadReadyMs = now;
            }
        }
        if(mObjectRead.stage()==IoHomeObjectTransfer::Stage::Ready)mObjectReadReadyMs=millis();
        if (atlantic && !mNaiaObjectWriting && mCurrentCmd.command == IoHomeCommand::Unknown4ARequest &&
            mObjectRead.stage() == IoHomeObjectTransfer::Stage::Done) {
            const auto now = millis();
            mAtlanticCompletedMs = now;
            const auto elapsed = uint32_t(now - mAtlanticObjectStartedMs);
            // The first read after a write can be a single status byte. Close
            // that handle and repeat the complete read once within its budget.
            if (mAtlanticObjectModel == AtlanticObjectModel::Naia && !mNaiaStatusRetried &&
                mObjectRead.transferred() == 1 && mObjectRead.data()[0] == 0x40 && elapsed < 30000U &&
                mObjectRead.begin(IoHomeObjectTransfer::Direction::Read, mObjectReadPeer, mObjectReadToken,
                                  0x0C, 0x1001, mAtlanticObjectOffset, 0, now, 30000U - elapsed, 0x08, 0, true)) {
                mNaiaStatusRetried = true;
                mAtlanticPreparing = true;
                mAtlanticDataOpenPending = true;
                mObjectReadReadyMs = now;
            }
        }
#ifndef TEST_NATIVE
        if (mAtlanticObjectModel == AtlanticObjectModel::Alfea && mCurrentCmd.command == IoHomeCommand::Unknown4ARequest &&
            (mAtlanticObjectOffset == IoHomeAlfeaRead::HeatingEnergy || mAtlanticObjectOffset == IoHomeAlfeaRead::HotWaterEnergy ||
             mAtlanticObjectOffset == IoHomeAlfeaRead::OutdoorTemperature)) {
            IoHomeAlfeaRead::Reading reading{};
            auto *channel = channelForQueueEntry(mCurrentCmd);
            if (channel && alfeaReading(reading)) {
                using Signal = IoHomeDiagnosticStatus::Signal;
                const auto signal = mAtlanticObjectOffset == IoHomeAlfeaRead::HeatingEnergy ? Signal::EnergyWh :
                    mAtlanticObjectOffset == IoHomeAlfeaRead::HotWaterEnergy ? Signal::HotWaterWh : Signal::OutdoorTenths;
                channel->publishDiagnosticStatus(IoHomeDiagnosticStatus::Model::Alfea, signal,
                    reading.unit == IoHomeAlfeaRead::Unit::KWh ? reading.value * 1000 : reading.value);
            }
        }
#endif
    }
    if (auto *counters=activeAttemptCounters()) {
        if (mRxFrame.commandId==IoHomeCommand::ChallengeRequest) ++counters->challengeSeen;
        else ++counters->finalResponseSeen;
    }
    if (mDamagedFirstReply) {
        mDamagedFirstReply = false;
        mRetryAtMs = 0;
        mResponseTimeoutRecorded = false;
        mAttemptTimeoutTrace = 0;
    }
    mCurrentCmd.hadPeerResponse = true;
    ++mRfCounters.correlatedReplies;
    recordTwoWayTrace("rx_correlated",mRxFrame,mRxRawLen);
    recordResponseTiming(mRxFrame.commandId != IoHomeCommand::ChallengeRequest);

    // Check for challenge-response authentication (0x3C) for authenticated 2W commands
    if (mRxFrame.commandId == IoHomeCommand::ChallengeRequest &&
        mCurrentCmd.active && !mAuthResponseSent &&
        mRxFrame.dataLen >= 6)
    {
        if (!mChallengeCritical&&mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
            logInfoP("KeyImport directed RX: candidate=%06X stage=0x3C_received rxFreqIdx=%u rxFreqHz=%lu",
                     mCurrentCmd.destNodeId,
                     static_cast<unsigned>(mCurrentFreqIdx),
                     static_cast<unsigned long>(mCurrentFreqIdx < IOHC_NUM_FREQUENCIES
                                                    ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0));
        // Device challenges our authenticated command — build and send ChallengeResponse (0x3D).
        // The centralized builder keeps 0x3D as a continuation frame and puts
        // the HMAC bytes into data[], never as appended 2W HMAC.
        qualifyImmediateReply(IoHomeReplyRole::OutboundAnswer,ControllerState::ProcessResponse,IoHomeCommand::ChallengeResponse);
        uint8_t lChallenge[6];
        memcpy(lChallenge, mRxFrame.data, sizeof(lChallenge));

        auto *timing=activeChallengeTiming();
        if(timing)timing->hmacStartUs=micros();
        IoHomeFrame lFrame;
        if (!build2WChallengeResponse(lFrame, mOwnNodeId, mCurrentCmd.destNodeId,
                                      TwoWaySenderRole::Controller,
                                      mTxFrame, lChallenge, mCurrentCmd.managementRead?mCurrentCmd.managementKey:mCurrentCmd.encKey))
        {
            const IoHomeQueueEntry lFailedCmd = mCurrentCmd;
            notifyCommandExchangeResult(lFailedCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active = false;
            mState = ControllerState::Idle;
            return;
        }

        if(timing){timing->hmacEndUs=micros();timing->hmacRecorded=true;}
        lFrame.dataLen = IOHC_HMAC_SIZE;
        lFrame.hasHmac = false;

        uint8_t lLen = lFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
        if (lLen > 0)
        {
            const uint16_t lPreamble = authResponsePreamble();
            if(timing)timing->prepareStartUs=micros();
            const bool lSameFrequency = mCurrentFreqIdx == mExchangeRequestFrequency &&
                                        mCurrentFreqIdx < IOHC_NUM_FREQUENCIES;
            const RadioError lPrepErr = lSameFrequency ? configureTxRadio(lPreamble) : RadioError::InvalidParam;
            if(timing){timing->prepareEndUs=micros();timing->prepareResult=int8_t(lPrepErr);timing->prepareRecorded=true;}
            if (lPrepErr == RadioError::Busy)
                return;
            if (lPrepErr != RadioError::None)
            {
                const IoHomeQueueEntry lFailedCmd = mCurrentCmd;
                notifyCommandExchangeResult(lFailedCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
                mCurrentCmd.active = false;
                mState = ControllerState::Idle;
                return;
            }
            if(!mChallengeCritical)tracePairDiagnosticTx2W(lFrame, lPreamble);
            if(timing){timing->txRequestUs=micros();timing->txRequested=true;}
            const RadioError lErr = startControllerTransmit(mTxBuffer, lLen, false, IoHomeReplyRole::OutboundAnswer);
            if(timing){timing->txResult=int8_t(lErr);if(lErr==RadioError::None){timing->txAcceptedUs=micros();timing->txAccepted=true;}}
            if (lErr == RadioError::None)
            {
                if (!mChallengeCritical&&mCurrentCmd.command == IoHomeCommand::Discover2ERequest)
                    logInfoP("KeyImport directed TX: candidate=%06X stage=0x3D_sent txFreqHz=%lu preamble=%u",
                             mCurrentCmd.destNodeId,
                             static_cast<unsigned long>(IOHC_FREQUENCIES[mCurrentFreqIdx]),
                             static_cast<unsigned>(lPreamble));
                mAuthResponseSent = true;
                mWaitingFinalResponse = true;
                mSawChallenge = true;
                selectDirectedResponseTimeout(lFrame.ctrlByte1);
                mRetryAtMs = 0;
                mStateTimer = millis();
                mState = ControllerState::TxInProgress; // will transition to WaitResponse when TX done
            }
            else if (lErr == RadioError::Busy)
            {
                return;
            }
            else
            {
                const IoHomeQueueEntry lFailedCmd = mCurrentCmd;
                notifyCommandExchangeResult(lFailedCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
                mCurrentCmd.active = false;
                mState = ControllerState::Idle;
            }
        }
        else
        {
            const IoHomeQueueEntry lFailedCmd = mCurrentCmd;
            notifyCommandExchangeResult(lFailedCmd, IoHomeCommandExchangeResult::FailedBeforeAuthentication);
            mCurrentCmd.active = false;
            mState = ControllerState::Idle;
        }
        return;
    }

    const IoHomeQueueEntry lCompletedCmd = mCurrentCmd;
    const bool lAuthenticatedDirectedDiscovery =
        mCurrentCmd.command == IoHomeCommand::Discover2ERequest &&
        mRxFrame.commandId == IoHomeCommand::Discover2EResponse &&
        mRxFrame.dataLen == 1 && mRxFrame.data[0] == mCurrentCmd.param &&
        (mRxFrame.ctrlByte0 & IOHC_CTRL0_END) != 0 &&
        (mRxFrame.ctrlByte0 & IOHC_CTRL0_START) == 0 &&
        mSawChallenge && mWaitingFinalResponse;
    const bool lPriorityFree = lPriorityRead && lCompletedCmd.sourceChannelIndex < 16 &&
        lCompletedCmd.param < 8 && mRxFrame.commandId == IoHomeCommand::ErrorResponse &&
        mRxFrame.dataLen == 1 && mRxFrame.data[0] == 0x05;
    if (lPriorityFree)
    {
        auto &sample = mPrioritySamples[lCompletedCmd.sourceChannelIndex][lCompletedCmd.param];
        sample = {};
        sample.valid = true;
        sample.node = lCompletedCmd.destNodeId;
        sample.receivedMs = millis();
        sample.contextRevision = lCompletedCmd.productContextRevision;
        std::memcpy(sample.key, lCompletedCmd.managementKey, sizeof(sample.key));
        sample.state.priority = lCompletedCmd.param;
        sample.state.lock = IoHomePriorityLock::Free;
        logInfoP("Priority read node=%06X level=%u lock=free raw=FE05 code=0 state=5",
                 sample.node, sample.state.priority);
    }
    const bool lExplicitFailure = disposition == IoHomeResponseDisposition::Rejected && !lPriorityFree;
    const bool lLimited = lCompletedCmd.command == IoHomeCommand::Execute &&
        disposition == IoHomeResponseDisposition::Accepted &&
        (mRxFrame.commandId == IoHomeCommand::PrivateResponse ||
         ioHomeStatusUpdateKind(mRxFrame) == IoHomeStatusUpdateKind::Position) &&
        (mRxFrame.ctrlByte0 & IOHC_CTRL0_END) &&
        !(mRxFrame.ctrlByte0 & (IOHC_CTRL0_START | IOHC_CTRL0_MODE_1W)) &&
        mRxFrame.dataLen != 0 && (mRxFrame.data[0] & 0xF8U) == 0x48;
    const auto lResult = lExplicitFailure ? IoHomeCommandExchangeResult::ExplicitlyRejected :
        lLimited ? IoHomeCommandExchangeResult::Limited : IoHomeCommandExchangeResult::Completed;
    if(lCompletedCmd.automaticPosition&&lCompletedCmd.sourceChannelIndex<16&&
       sampleIdentityMatches(lCompletedCmd.sourceChannelIndex,lCompletedCmd.destNodeId,lCompletedCmd.managementKey,lCompletedCmd.productContextRevision)) {
        if(!mAutomationLocks)mAutomationLocks.reset(new(std::nothrow) AutomationEvidence[16]{});
        if(mAutomationLocks) {
        auto &e=mAutomationLocks[lCompletedCmd.sourceChannelIndex];
        const auto previous=automationLock(lCompletedCmd.sourceChannelIndex);
        e.state=ioHomeAutomationAfterAnswer(previous,lResult,mRxFrame.dataLen?mRxFrame.data[0]:0,mSawChallenge&&mAuthResponseSent);
        e.node=lCompletedCmd.destNodeId;e.revision=lCompletedCmd.productContextRevision;std::memcpy(e.key,lCompletedCmd.managementKey,16);
        // A later correlated answer supersedes earlier switch evidence; the physical cause stays unknown.
        if(e.state!=previous&&mOneWayModes)mOneWayModes[lCompletedCmd.sourceChannelIndex]={};
        }
    }

    if (lExplicitFailure)
        notifyTrackedStatusPollFailure(mModule,lCompletedCmd,mSawChallenge || mAuthResponseSent);
    const bool lPreviousTrustRxPosition = mTrustRxPosition;
    if (lCompletedCmd.command == IoHomeCommand::Execute)
    {
        // Command ACK positions may be stale, but its observed moving flag
        // outranks a blanket STOP reset. Do not publish its positions here.
        if ((mRxFrame.commandId == IoHomeCommand::PrivateResponse && mRxFrame.dataLen >= 8) ||
            (ioHomeStatusUpdateKind(mRxFrame) == IoHomeStatusUpdateKind::Position))
            if (auto *channel = channelForQueueEntry(lCompletedCmd))
            {
                const bool moving=(mRxFrame.data[0] & 0x01) == 0;
                channel->observe2WMovingStatus(moving);
                if (moving) ++mExchangeDiagnostics.counters.actuationObserved;
            }
        mTrustRxPosition = false;
    }
    mCorrelatedStatusReply=!lExplicitFailure;
    if(!lPriorityFree&&!lCompletedCmd.sensorSubscriptionToken&&!lCompletedCmd.registerReadToken)dispatchRxFrame();
    mCorrelatedStatusReply=false;
    mTrustRxPosition = lPreviousTrustRxPosition;
    if (lAuthenticatedDirectedDiscovery && mModule)
    {
        if(mVerification.node==lCompletedCmd.destNodeId)mVerification.result=IoHomeVerificationEvidence::Result::Authenticated;
        logInfoP("KeyImport directed RX: candidate=%06X stage=verified final2F=1 rxFreqIdx=%u rxFreqHz=%lu",
                 lCompletedCmd.destNodeId, static_cast<unsigned>(mCurrentFreqIdx),
                 static_cast<unsigned long>(mCurrentFreqIdx < IOHC_NUM_FREQUENCIES
                                                ? IOHC_FREQUENCIES[mCurrentFreqIdx] : 0));
        mModule->onAuthenticatedDirectedDiscovery(lCompletedCmd.destNodeId);
    }
    const bool lStatusSeen = ioHomeStatusUpdateKind(mRxFrame) == IoHomeStatusUpdateKind::Position ||
                             mRxFrame.commandId == IoHomeCommand::PrivateResponse;
    logInfoP("2W result cmd=0x%02X result=%s authenticated_exchange=%s challenge_response=%s final_response=yes status=%s device_accepted=%s actuation_started=unknown target_reached=unknown",
             static_cast<unsigned>(lCompletedCmd.command),
             lExplicitFailure ? "explicit_rejection" : lLimited ? "limited" : "transport_complete",
             mSawChallenge && mAuthResponseSent ? "yes" : "no",
             mAuthResponseSent ? "yes" : "no",
             lStatusSeen ? "yes" : "no",
             (lExplicitFailure || lLimited) ? "no" : "unknown");
    notifyCommandExchangeResult(lCompletedCmd, lResult);
    mCurrentCmd.active = false;
    mWaitingFinalResponse = false;
    mSawChallenge = false;
    mAuthResponseSent = false;
    mRetryAtMs = 0;
    mExchangeStartMs = 0;
    mResponseTimeoutMs = IOHC_RX_TIMEOUT_MS;
    if (mState == ControllerState::ProcessResponse)
        mState = ControllerState::Idle;
}

// --- Pairing state handlers ---

void IoHomeController::processPairSendDiscovery()
{
    // Check overall pairing timeout
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    // Resolve command, destination, CTRL1 and preamble independently.  The
    // channel's ETS choices are overlaid by runtime diagnostics, if any.
    const IoHomeCommand lRequestedCommand = mDiscoverySPE
                                                ? IoHomeCommand::DiscoverSPERequest
                                                : IoHomeCommand::DiscoverRequest;
    const TwoWayDiscoveryFrameOptions lDiscoveryOptions =
        resolveTwoWayDiscoveryOptions(lRequestedCommand, pairingDiscoverySettings());
    if (!buildTwoWayDiscoveryFrame(mTxFrame, mOwnNodeId, lDiscoveryOptions, mSystemKey))
    {
        mState = ControllerState::PairFailed;
        return;
    }

    const uint32_t lDiscoveryFreq = kNormal2WTxFreqHz;
#if defined(RADIO_SX1262)
    const RadioError lFreqErr = mRadio.setFrequencyBlocking(lDiscoveryFreq);
    if (lFreqErr != RadioError::None)
    {
        if (lFreqErr == RadioError::Busy)
            return;
        mState = ControllerState::PairFailed;
        return;
    }
    updateCurrentFrequencyIndex(lDiscoveryFreq);
    const RadioError lPrepErr = mRadio.setPreambleLengthBlocking(lDiscoveryOptions.preamble);
    if(lPrepErr==RadioError::None)mCurrentTxPreambleSymbols=lDiscoveryOptions.preamble;
#else
    const RadioError lPrepErr = configureTxRadio(lDiscoveryOptions.preamble, &lDiscoveryFreq);
#endif
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        tracePairDiagnosticTx2W(mTxFrame, lDiscoveryOptions.preamble);
#if defined(RADIO_SX1262)
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen, true);
#else
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
#endif
        if (lErr == RadioError::None)
        {
            mPairDiscoveryTxPreamble = lDiscoveryOptions.preamble;
            mStateTimer = millis();
            mState = ControllerState::PairWaitDiscoveryResponse;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            mState = ControllerState::PairFailed;
        }
    }
    else
    {
        mState = ControllerState::PairFailed;
    }
}

void IoHomeController::processPairWaitDiscoveryResponse()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    const TwoWayDiscoveryFrameOptions lOptions =
        resolveTwoWayDiscoveryOptions(IoHomeCommand::DiscoverRequest, pairingDiscoverySettings());
    serviceBroadcastResponseScan(frequencyIndexForHz(kNormal2WTxFreqHz), lOptions.listenChannels);

    if (millis() - mStateTimer > 2000) // retry cadence; TX stays on CH2
    {
        mPairingFreqIdx = frequencyIndexForHz(kNormal2WTxFreqHz);
        mState = ControllerState::PairSendDiscovery;
    }
}

void IoHomeController::processPairSendDiscoveryConfirmation()
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    const bool lLowPower = pairingLowPower2W();
    if (!buildTwoWayDiscoveryConfirmationFrame(mTxFrame, mOwnNodeId, mDiscoveredNodeId,
                                               lLowPower, mPairDiscoverConfirmMode))
    {
        beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::Skipped);
        return;
    }

    const uint32_t lConfirmationFreq = pairingDirectedTxFrequency();
    const uint16_t lPreamble = pairingStartPreamble(mTxFrame);
#if defined(RADIO_SX1262)
    const RadioError lFreqErr = mRadio.setFrequencyBlocking(lConfirmationFreq);
    if (lFreqErr != RadioError::None)
    {
        if (lFreqErr == RadioError::Busy)
            return;
        ++mPairDiscoverConfirmAttempts;
        mPairingTelemetry.discoverConfirmAttempts = mPairDiscoverConfirmAttempts;
        mState = mPairDiscoverConfirmAttempts < IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS
                     ? ControllerState::PairSendDiscoveryConfirmation
                     : ControllerState::PairWaitKeyInitDelay;
        if (mState == ControllerState::PairWaitKeyInitDelay)
            beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::NoReply);
        return;
    }
    updateCurrentFrequencyIndex(lConfirmationFreq);
    const RadioError lPrepErr = mRadio.setPreambleLengthBlocking(lPreamble);
    if(lPrepErr==RadioError::None)mCurrentTxPreambleSymbols=lPreamble;
#else
    const RadioError lPrepErr = configureTxRadio(lPreamble, &lConfirmationFreq);
#endif
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        ++mPairDiscoverConfirmAttempts;
        mPairingTelemetry.discoverConfirmAttempts = mPairDiscoverConfirmAttempts;
        if (mPairDiscoverConfirmAttempts < IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS)
            mState = ControllerState::PairSendDiscoveryConfirmation;
        else
            beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::NoReply);
        return;
    }

    mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        tracePairDiagnosticTx2W(mTxFrame, lPreamble);
#if defined(RADIO_SX1262)
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen, true);
#else
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
#endif
        if (lErr == RadioError::None)
        {
            ++mPairDiscoverConfirmAttempts;
            mPairingTelemetry.discoverConfirmAttempts = mPairDiscoverConfirmAttempts;
            mStateTimer = millis();
            mState = ControllerState::PairWaitDiscoveryConfirmationAck;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            ++mPairDiscoverConfirmAttempts;
            mPairingTelemetry.discoverConfirmAttempts = mPairDiscoverConfirmAttempts;
            if (mPairDiscoverConfirmAttempts < IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS)
                mState = ControllerState::PairSendDiscoveryConfirmation;
            else
                beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::NoReply);
        }
    }
    else
    {
        ++mPairDiscoverConfirmAttempts;
        mPairingTelemetry.discoverConfirmAttempts = mPairDiscoverConfirmAttempts;
        if (mPairDiscoverConfirmAttempts < IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS)
            mState = ControllerState::PairSendDiscoveryConfirmation;
        else
            beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::NoReply);
    }
}

void IoHomeController::processPairWaitDiscoveryConfirmationAck()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        if (mPairDiscoverConfirmAttempts < IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS)
            mState = ControllerState::PairSendDiscoveryConfirmation;
        else
            beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::NoReply);
        return;
    }

    // The middle attempt deliberately sweeps all three channels. The first and
    // last attempts remain on the request channel to maximize dwell time.
    if (mPairDiscoverConfirmAttempts == 2)
        serviceBackgroundRxScan();

    if (millis() - mStateTimer > IOHC_PAIR_DISCOVER_CONFIRM_TIMEOUT_MS)
    {
        if (mPairDiscoverConfirmAttempts < IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS)
        {
            logDebugP("Pairing: discovery confirmation reply timed out for 0x%06X (attempt %u/%u), retrying",
                      mDiscoveredNodeId, static_cast<unsigned>(mPairDiscoverConfirmAttempts),
                      static_cast<unsigned>(IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS));
            mState = ControllerState::PairSendDiscoveryConfirmation;
        }
        else
        {
            logDebugP("Pairing: no discovery confirmation reply from 0x%06X after %u attempts; continuing with key-init",
                      mDiscoveredNodeId, static_cast<unsigned>(mPairDiscoverConfirmAttempts));
            beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult::NoReply);
        }
    }
}

void IoHomeController::beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult iResult)
{
    mPairingTelemetry.discoverConfirmResult = iResult;
    mPairingTelemetry.discoverConfirmAttempts = mPairDiscoverConfirmAttempts;
    if(mPairing2WMode==Pairing2WMode::AtlanticPull){mState=ControllerState::PairSendLaunchKeyTransfer;return;}
    mStateTimer = millis();
    mState = mPairKeyInitDelayMs == 0
                 ? ControllerState::PairSendKeyInit
                 : ControllerState::PairWaitKeyInitDelay;
}

void IoHomeController::processPairWaitKeyInitDelay()
{
    if (millis() - mStateTimer >= mPairKeyInitDelayMs)
        mState = ControllerState::PairSendKeyInit;
}

const char *IoHomeController::pullKeyResultName(PullKeyResult result)
{
    switch (result) {
    case PullKeyResult::Cancelled: return "cancelled";
    case PullKeyResult::NotRun: return "not_run";
    case PullKeyResult::Received: return "received";
    case PullKeyResult::VerifiedSameKey: return "verified_same_key";
    case PullKeyResult::VerifiedOtherKey: return "verified_other_key";
    case PullKeyResult::Unproven: return "unproven";
    case PullKeyResult::Refused: return "refused";
    case PullKeyResult::Timeout: return "timeout";
    }
    return "unknown";
}

void IoHomeController::finishPullKeyDiagnostic(PullKeyResult result)
{
    if (result==PullKeyResult::VerifiedSameKey || result==PullKeyResult::VerifiedOtherKey) {
        ++mPairingTelemetry.counters.keyProven;
        ++mPairingTelemetry.counters.finalResponseSeen;
    }
    if (result==PullKeyResult::Refused) ++mPairingTelemetry.counters.keyRefused;
    const bool atlantic=mPairing2WMode==Pairing2WMode::AtlanticPull;
    const bool proven=result==PullKeyResult::VerifiedSameKey||result==PullKeyResult::VerifiedOtherKey;
    if(atlantic&&proven&&atlanticContextMatches()){
        std::memcpy(mAtlantic.key,mPairPulledKey,16);mAtlantic.keyProven=true;
        mAtlantic.status.stage=AtlanticStage::KeyVerified;
    } else if(atlantic){
        stopAtlantic(result==PullKeyResult::Refused?AtlanticStage::Refused:
            result==PullKeyResult::Timeout?AtlanticStage::Timeout:AtlanticStage::NotProven,pullKeyResultName(result));
    }
    if(mControllerImport.stage()==IoHomeControllerKeyImport::Stage::Pulling) {
        const bool candidateReceived=mPairPulledKeyFrame.commandId==IoHomeCommand::KeyTransfer&&mPairPulledKeyFrame.dataLen==16;
        if(controllerImportContextMatches()&&candidateReceived&&(proven||result==PullKeyResult::Timeout))
            mControllerImport.candidate(mPairPulledKey,millis());
        else if(result==PullKeyResult::Cancelled)mControllerImport.cancel();
        else mControllerImport.reject(); // bad giver MAC is terminal, never a fallback trigger
    }
    mPairingTelemetry.pullResult = result;
    logInfoP("Pairing pull: result=%s peer=%06X; no key stored", pullKeyResultName(result), mDiscoveredNodeId);
    // Verification is a diagnostic result only. The candidate is not handed to
    // pairing finalization, RAM system-key assignment, flash, ETS, or logs.
    memset(mPairPulledKey, 0, sizeof(mPairPulledKey));
    memset(mPairPullAuthChallenge, 0, sizeof(mPairPullAuthChallenge));
    mPairPulledKeyFrame.init();
    mPairPullFrequency = 0xFF;
    mPairLaunchChallengeValid=false;mPairProofChallengeValid=false;
    completePairingTelemetry(PairingOutcome::PullDiagnosticComplete);
    resetPairingPreambleState();
    mState = ControllerState::Idle;
    startReceive();
    if(atlantic&&proven&&mAtlantic.keyProven){
        uint32_t heater=0;
        if(IoHomeHeating::nextNode(mAtlantic.status.pairingNode,heater)){
            mAtlantic.status.heaterNode=heater;
            if(!queueAtlanticProbe(heater)){mAtlantic.status.stage=AtlanticStage::KeyVerified;mAtlantic.status.reason="direct_probe_deferred";}
        }else {mAtlantic.status.stage=AtlanticStage::RollCall;mAtlantic.status.reason="no_plus_one_candidate";}
    }
}

void IoHomeController::processPairSendLaunchKeyTransfer()
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mPairLaunchKeyTransferFrame.init();
    mPairLaunchKeyTransferFrame.setStart2W();
    mPairLaunchKeyTransferFrame.setLowPower(pairingLowPower2W());
    if(mPairing2WMode==Pairing2WMode::AtlanticPull)mPairLaunchKeyTransferFrame.ctrlByte1=0x04;
    mPairLaunchKeyTransferFrame.setSrcNode(mOwnNodeId);
    mPairLaunchKeyTransferFrame.setDestNode(mDiscoveredNodeId);
    mPairLaunchKeyTransferFrame.commandId = IoHomeCommand::LaunchKeyTransfer;
    if(!mPairLaunchChallengeValid){IoHomeCrypto::generateChallenge(mPairingChallenge);mPairLaunchChallengeValid=true;}
    memcpy(mPairLaunchKeyTransferFrame.data, mPairingChallenge, sizeof(mPairingChallenge));
    mPairLaunchKeyTransferFrame.dataLen = sizeof(mPairingChallenge);
    mPairLaunchKeyTransferFrame.hasHmac = false;

    const uint16_t lPreamble = mPairing2WMode==Pairing2WMode::AtlanticPull?48:preambleFor2WRequest(mPairLaunchKeyTransferFrame);
    const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        logDebugP("Pairing: failed to send launch key transfer to 0x%06X, diagnostic stopped", mDiscoveredNodeId);
        finishPullKeyDiagnostic(PullKeyResult::Unproven);
        return;
    }

    mTxLen = mPairLaunchKeyTransferFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        tracePairDiagnosticTx2W(mPairLaunchKeyTransferFrame, lPreamble);
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
            mPairPullFrequency = mCurrentFreqIdx;
            ++mPairPullLaunchAttempts;
            mState = ControllerState::PairWaitLaunchKeyTransfer;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            logDebugP("Pairing: failed to send launch key transfer to 0x%06X, diagnostic stopped", mDiscoveredNodeId);
            finishPullKeyDiagnostic(PullKeyResult::Unproven);
        }
    }
    else
    {
        logDebugP("Pairing: failed to send launch key transfer to 0x%06X, diagnostic stopped", mDiscoveredNodeId);
        finishPullKeyDiagnostic(PullKeyResult::Unproven);
    }
}

void IoHomeController::processPairWaitLaunchKeyTransfer()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        finishPullKeyDiagnostic(PullKeyResult::Unproven);
        return;
    }

    if (millis() - mStateTimer > 1000)
    {
        if(mPairPullLaunchAttempts<3 && uint32_t(millis()-mPairingStartTime)<IOHC_PAIR_TIMEOUT_MS &&
           (mPairing2WMode==Pairing2WMode::PullKey||mPairing2WMode==Pairing2WMode::AtlanticPull)) {
            mState=ControllerState::PairSendLaunchKeyTransfer;
            return; // same six-byte challenge, peer and original transaction
        }
        logDebugP("Pairing: pulled key transfer timed out for 0x%06X, diagnostic stopped", mDiscoveredNodeId);
        finishPullKeyDiagnostic(PullKeyResult::Timeout);
    }
}

void IoHomeController::processPairSendPullKeyChallenge()
{
    if(uint32_t(millis()-mPairingStartTime)>IOHC_PAIR_TIMEOUT_MS){finishPullKeyDiagnostic(PullKeyResult::Timeout);return;}
    IoHomeFrame lFrame;
    lFrame.init();
    lFrame.ctrlByte0 = 0;
    lFrame.ctrlByte1 = 0x00;
    lFrame.setLowPower(true);
    lFrame.setSrcNode(mOwnNodeId);
    lFrame.setDestNode(mDiscoveredNodeId);
    lFrame.commandId = IoHomeCommand::ChallengeRequest;
    if(!mPairProofChallengeValid){IoHomeCrypto::generateChallenge(mPairPullAuthChallenge);mPairProofChallengeValid=true;}
    memcpy(lFrame.data, mPairPullAuthChallenge, sizeof(mPairPullAuthChallenge));
    lFrame.dataLen = sizeof(mPairPullAuthChallenge);
    lFrame.hasHmac = false;

    uint8_t lLen = lFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (lLen > 0)
    {
        const uint16_t lPreamble = mPairPullAttempts ? IOHC_PREAMBLE_LONG : mRadio.defaultResponsePreamble();
        const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
        if (lPrepErr == RadioError::Busy)
            return;
        if (lPrepErr != RadioError::None)
        {
            logDebugP("Pairing: failed to challenge pulled key for 0x%06X, diagnostic stopped", mDiscoveredNodeId);
            finishPullKeyDiagnostic(PullKeyResult::Unproven);
            return;
        }
        tracePairDiagnosticTx2W(lFrame, lPreamble);
        const RadioError lErr = startControllerTransmit(mTxBuffer, lLen);
        if (lErr == RadioError::None)
        {
            ++mPairPullAttempts;
            if(mPairing2WMode==Pairing2WMode::AtlanticPull)mAtlantic.status.proofAttempts=mPairPullAttempts;
            mStateTimer = millis();
            mState = ControllerState::PairWaitPullKeyChallengeResponse;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            logDebugP("Pairing: failed to challenge pulled key for 0x%06X, diagnostic stopped", mDiscoveredNodeId);
            finishPullKeyDiagnostic(PullKeyResult::Unproven);
        }
    }
    else
    {
        logDebugP("Pairing: failed to challenge pulled key for 0x%06X, diagnostic stopped", mDiscoveredNodeId);
        finishPullKeyDiagnostic(PullKeyResult::Unproven);
    }
}

void IoHomeController::processPairWaitPullKeyChallengeResponse()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        finishPullKeyDiagnostic(PullKeyResult::Unproven);
        return;
    }

    if (millis() - mStateTimer > IOHC_RX_TIMEOUT_MS)
    {
        logDebugP("Pairing: pulled key auth timed out for 0x%06X, diagnostic stopped", mDiscoveredNodeId);
        if((mPairing2WMode==Pairing2WMode::AtlanticPull||mControllerImport.stage()==IoHomeControllerKeyImport::Stage::Pulling) && mPairPullAttempts<3){
            mState=ControllerState::PairSendPullKeyChallenge; // same challenge and original 32 transcript for delayed proof
        }else finishPullKeyDiagnostic(PullKeyResult::Timeout);
    }
}

void IoHomeController::processPairSend1WAnnounce()
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mCurrentFreqIdx = kPair1WFreqIdx;
    const uint32_t lPair1WFreq = IOHC_FREQ_2;
    const OneWayCopyShape lFirstShape = pairingOneWayCopyShape(0);
    const RadioError lPrepErr = configureTxRadio(lFirstShape.preamble, &lPair1WFreq);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
    if (!lCh || !lProfile || !lProfile->hasOneWayControllerIdentity())
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mTxFrame.init();
    mTxFrame.set1WMode();
    mTxFrame.setLowPower(lFirstShape.lowPower);
    mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);
    const bool lClassSweep = mPairing1WProfileId == OneWayPairingProfileId::VeluxKli &&
                             mPairing1WMode == Pairing1WMode::AnnounceOnly;
    mTxFrame.setDestNode(lClassSweep ? pairing1WAddDestination()
                                    : oneWayBroadcastTarget(mPairing1WBroadcastType));
    mTxFrame.setSrcNode(lProfile->getOneWayControllerNodeId());

    // 1W Pair/announce frame matching rspaargaren reference:
    //   cmd=0x2E, data=0x00, sequence[2], hmac[6]
    // HMAC input is cmd + data (2 bytes), sequence is supplied separately.
    uint16_t lSeq = 0;
    if (!nextSequence1W(lProfile, true, lSeq)) {
        failOneWayEnrollment("1W sequence allocation rejected");
        return;
    }
    build1WPairAuth(mTxFrame, lSeq);
    uint8_t lHmacInput[2] = {static_cast<uint8_t>(mTxFrame.commandId), 0x00};
    if (!createAndTraceHmac1W(lHmacInput, sizeof(lHmacInput), lSeq, lProfile->getOneWayControllerKey(), mTxFrame.hmac))
    {
        mState = ControllerState::PairFailed;
        return;
    }
    mTxFrame.hasHmac = true;

    mTxLen = mTxFrame.serialize1W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    if (mPairDiagnosticTraceEnabled)
    {
        tracePairDiagnosticCompactPair();
        const std::string lHex = ioHomeFrameHexForLog(mTxBuffer, mTxLen);
        logInfoP("PairDiag: 1W mode=%s announce tx cmd=%s(0x%02X) len=%u seq=%u src=0x%06X dst=0x%06X hex=%s",
                 pairing1WModeName(mPairing1WMode),
                 commandName(mTxFrame.commandId),
                 static_cast<unsigned>(static_cast<uint8_t>(mTxFrame.commandId)),
                 static_cast<unsigned>(mTxLen),
                 static_cast<unsigned>(lSeq),
                 mTxFrame.getSrcNodeId(),
                 mTxFrame.getDestNodeId(),
                 lHex.c_str());
        trace1WRepeatPlan("1w announce", pairingOneWayPowerClass(), pairingOneWayManufacturer());
    }

    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
    if (lErr == RadioError::None)
    {
        mStateTimer = millis();
        mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
        mTx1WRepeatTimer = 0;
        mTx1WHopFrequencies = false; // pairing announce stays on the fixed CH2
        // Arm the live 1W TX IRQ trace for the upcoming announce wait.
        mPairDiag1WTxPollTimer = 0;
        mPairDiag1WTxLastIrq = 0xFFFF;
        mPairDiag1WTxSampleCount = 0;
        mState = ControllerState::PairWait1WAnnounce;
    }
    else if (lErr != RadioError::Busy)
    {
        mState = ControllerState::PairFailed;
    }
}

void IoHomeController::processPairWait1WAnnounce()
{
    const ControllerState lNextState = (mPairing1WMode == Pairing1WMode::AnnounceOnly)
                                           ? ControllerState::PairComplete
                                           : ControllerState::PairSend1WKeyTransfer;
    if (!processPairWait1WBlind(lNextState))
        return;

    if (mState == ControllerState::PairComplete &&
        mPairing1WProfileId == OneWayPairingProfileId::VeluxKli &&
        mPairing1WMode == Pairing1WMode::AnnounceOnly &&
        mPairing1WAddDestinationIndex + 1 < pairing1WAddDestinationCount())
    {
        ++mPairing1WAddDestinationIndex;
        mState = ControllerState::PairSend1WAnnounce;
        return;
    }

    if (mState == ControllerState::PairSend1WKeyTransfer)
    {
        mPairing1WStage = 1;
    }
    else if (mState == ControllerState::PairComplete)
    {
        logInfoP("Pairing: 1W mode=%s complete for channel %d (0x30 SendKey not sent)",
                 pairing1WModeName(mPairing1WMode),
                 mPairingChannel + 1);
    }
}

void IoHomeController::processPairSend1WRemove()
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        failOneWayEnrollment("remove phase exceeded the enrollment time budget");
        return;
    }

    mCurrentFreqIdx = kPair1WFreqIdx;
    const uint32_t lPair1WFreq = IOHC_FREQ_2;
    const OneWayCopyShape lFirstShape = pairingOneWayCopyShape(0);
    const RadioError lPrepErr = configureTxRadio(lFirstShape.preamble, &lPair1WFreq);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        failOneWayEnrollment("radio preparation failed before 0x39 REMOVE");
        return;
    }

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
    if (!lCh || !lProfile || !lProfile->hasOneWayControllerIdentity())
    {
        failOneWayEnrollment("controller profile is unavailable for 0x39 REMOVE");
        return;
    }

    mTxFrame.init();
    mTxFrame.set1WMode();
    mTxFrame.setLowPower(lFirstShape.lowPower);
    mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);
    mTxFrame.setDestNode(pairing1WRemoveDestination());
    mTxFrame.setSrcNode(lProfile->getOneWayControllerNodeId());

    // Explicit 1W Remove frame only:
    //   cmd=0x39, data=0x00, sequence[2], hmac[6]
    // This state is never entered by the normal add/learn flow.
    uint16_t lSeq = 0;
    if (!nextSequence1W(lProfile, true, lSeq)) {
        failOneWayEnrollment("1W sequence allocation rejected");
        return;
    }
    build1WRemove(mTxFrame, lSeq);
    uint8_t lHmacInput[2] = {static_cast<uint8_t>(mTxFrame.commandId), 0x00};
    if (!createAndTraceHmac1W(lHmacInput, sizeof(lHmacInput), lSeq, lProfile->getOneWayControllerKey(), mTxFrame.hmac))
    {
        failOneWayEnrollment("HMAC generation failed for 0x39 REMOVE");
        return;
    }
    mTxFrame.hasHmac = true;

    mTxLen = mTxFrame.serialize1W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        failOneWayEnrollment("serialization failed for 0x39 REMOVE");
        return;
    }

    recordOneWayEnrollmentPhase(OneWayEnrollPhase::Remove, lSeq,
                                mTxFrame.getDestNodeId());

    if (mPairDiagnosticTraceEnabled)
    {
        tracePairDiagnosticCompactPair();
        const std::string lHex = ioHomeFrameHexForLog(mTxBuffer, mTxLen);
        logInfoP("PairDiag: 1W mode=%s remove tx cmd=%s(0x%02X) len=%u seq=%u src=0x%06X dst=0x%06X hex=%s",
                 pairing1WModeName(mPairing1WMode),
                 commandName(mTxFrame.commandId),
                 static_cast<unsigned>(static_cast<uint8_t>(mTxFrame.commandId)),
                 static_cast<unsigned>(mTxLen),
                 static_cast<unsigned>(lSeq),
                 mTxFrame.getSrcNodeId(),
                 mTxFrame.getDestNodeId(),
                 lHex.c_str());
        trace1WRepeatPlan("1w remove", pairingOneWayPowerClass(), pairingOneWayManufacturer());
    }

    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
    if (lErr == RadioError::None)
    {
        mStateTimer = millis();
        mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
        mTx1WRepeatTimer = 0;
        mTx1WHopFrequencies = false; // pairing remove stays on the fixed CH2
        mState = ControllerState::PairWait1WRemove;
    }
    else
        failOneWayEnrollment("radio rejected 0x39 REMOVE");
}

void IoHomeController::processPairWait1WRemove()
{
    const ControllerState lNextState = (mPairing1WMode == Pairing1WMode::RemoveAdd)
                                           ? ControllerState::PairSend1WKeyTransfer
                                           : ControllerState::PairComplete;
    if (!processPairWait1WBlind(lNextState))
        return;

    if (mState == ControllerState::PairWait1WRemove)
        return;
    if (mState == ControllerState::PairFailed)
    {
        failOneWayEnrollment("0x39 REMOVE burst did not complete");
        return;
    }
    completeOneWayEnrollmentPhase(true);

    if (mState == ControllerState::PairSend1WKeyTransfer)
    {
        mPairing1WStage = 1;
        return;
    }

    if (mState == ControllerState::PairComplete && mModule)
    {
        IoHomecontrolChannel *lCh = mModule->getChannel(mPairingChannel);
        if (lCh)
        {
            lCh->setNodeId(0);
            lCh->setOneWayEnrolled(false); // remove-only revokes this controller
            openknx.flash.save(true); // pairing is rare & critical: bypass write throttle
            logInfoP("Pairing: 1W mode=%s complete for channel %d (no 0x30 key transfer follows)",
                     pairing1WModeName(mPairing1WMode),
                     mPairingChannel + 1);
            recordOneWayEnrollmentPhase(OneWayEnrollPhase::Complete, 0, 0);
            completeOneWayEnrollmentPhase(true);
        }
    }
}

void IoHomeController::processPairSend1WKeyTransfer()
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        failOneWayEnrollment("add phase exceeded the enrollment time budget");
        return;
    }

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
    if (!lCh || !lProfile || !lProfile->hasOneWayControllerIdentity())
    {
        failOneWayEnrollment("controller profile is unavailable for 0x30 ADD_CONTROLLER");
        return;
    }

    mCurrentFreqIdx = kPair1WFreqIdx;
    const uint32_t lPair1WFreq = IOHC_FREQ_2;
    const OneWayCopyShape lFirstShape = pairingOneWayCopyShape(0);
    const RadioError lPrepErr = configureTxRadio(lFirstShape.preamble, &lPair1WFreq);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        failOneWayEnrollment("radio preparation failed before 0x30 ADD_CONTROLLER");
        return;
    }

    mTxFrame.init();
    mTxFrame.set1WMode();
    mTxFrame.setLowPower(lFirstShape.lowPower);
    mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);
    mTxFrame.commandId = IoHomeCommand::SendKey1W;

    // In 1W mode we emulate a handheld remote. The address in the 0x30 frame
    // is the REMOTE/controller address, not the actuator address.
    // Frame shape: <ctrl> <type broadcast> <remoteNode> 30 <encryptedKey> <manufacturer> 01 <seq>.
    // The 1W key encryption IV also uses that remote/controller address repeated
    // to 16 bytes. The actuator then stores "remoteNode + key" and accepts later
    // 1W commands from this source address.
    uint32_t lRemoteNodeId = lProfile->getOneWayControllerNodeId();
    if (lRemoteNodeId == 0 || (mDiscoveredNodeId != 0 && lRemoteNodeId == mDiscoveredNodeId))
    {
        logInfoP("Pairing: refusing 1W SendKey1W because remote/controller node is invalid remote=0x%06X device=0x%06X",
                 lRemoteNodeId,
                 mDiscoveredNodeId);
        failOneWayEnrollment("invalid controller identity for 0x30 ADD_CONTROLLER");
        return;
    }

    uint8_t lRemoteNodeAddr[3];
    lRemoteNodeAddr[0] = (lRemoteNodeId >> 16) & 0xFF;
    lRemoteNodeAddr[1] = (lRemoteNodeId >> 8) & 0xFF;
    lRemoteNodeAddr[2] = lRemoteNodeId & 0xFF;

    mTxFrame.setSrcNode(lRemoteNodeId);
    mTxFrame.setDestNode(pairing1WAddDestination());

    uint8_t lEncryptedKey[16];
    if (!IoHomeCrypto::encrypt1WKey(lProfile->getOneWayControllerKey(), IOHC_TRANSFER_KEY, lRemoteNodeAddr, lEncryptedKey))
    {
        failOneWayEnrollment("controller-key wrapping failed for 0x30 ADD_CONTROLLER");
        return;
    }

    if (mPairDiagnosticTraceEnabled)
        logInfoP("1w key: remote=0x%06X device=0x%06X ivAddr=remote encrypted-key=redacted",
                 lRemoteNodeId, mDiscoveredNodeId);

    if (mPairing1WAddDestinationIndex == 0 && !nextSequence1W(lProfile, true, mPairing1WAddSequence)) {
        failOneWayEnrollment("1W sequence allocation rejected");
        return;
    }
    const uint16_t lSeq = mPairing1WAddSequence;
    if (!build1WSendKey(mTxFrame, lEncryptedKey, lProfile->getOneWayControllerManufacturer(), lSeq,
                        lProfile->getOneWayControllerKey(), lProfile->getConfigured1WEnrollmentMac()))
    {
        failOneWayEnrollment("0x30 ADD_CONTROLLER payload generation failed");
        return;
    }

    mTxLen = mTxFrame.serialize1W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        if (mPairDiagnosticTraceEnabled)
        {
            tracePairDiagnosticCompactPair();
            logInfoP("PairDiag: mode=%s tx1w cmd=0x30 len=%u hasHmac=%u seq=%u remote=0x%06X device=0x%06X src=0x%06X dst=0x%06X type=%u mfg=0x%02X freq=%u %luHz",
                     pairing1WModeName(mPairing1WMode),
                     static_cast<unsigned>(mTxLen),
                     mTxFrame.hasHmac ? 1U : 0U,
                     static_cast<unsigned>(lSeq),
                     lRemoteNodeId,
                     mDiscoveredNodeId,
                     mTxFrame.getSrcNodeId(),
                     mTxFrame.getDestNodeId(),
                     static_cast<unsigned>(mPairing1WBroadcastType),
                     static_cast<unsigned>(lProfile->getOneWayControllerManufacturer()),
                     static_cast<unsigned>(mCurrentFreqIdx),
                     static_cast<unsigned long>(IOHC_FREQ_2));
            trace1WRepeatPlan("1w key", pairingOneWayPowerClass(), pairingOneWayManufacturer());
            logInfoP("PairDiag: 1W key tx payload=redacted");
        }

        recordOneWayEnrollmentPhase(OneWayEnrollPhase::Add, lSeq,
                                    mTxFrame.getDestNodeId());

        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
        if (lErr == RadioError::None)
        {
            // VELUX opens its enrollment window with the first 0x30. The
            // three-second finalizer deadline includes all later 0x30 copies
            // and destinations; it does not begin at the subsequent STOP.
            if (mPairing1WAddDestinationIndex == 0)
                mPairing1WEnrollmentOpenedAt = millis();
            mStateTimer = millis();
            mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
            mTx1WRepeatTimer = 0;
            mTx1WHopFrequencies = false; // pairing key transfer stays on the fixed CH2
            // Arm the live 0x30 TX IRQ trace for the upcoming wait.
            mPairDiag1WTxPollTimer = 0;
            mPairDiag1WTxLastIrq = 0xFFFF;
            mPairDiag1WTxSampleCount = 0;
            mState = ControllerState::PairWait1WKeyTransfer;
        }
        else
            failOneWayEnrollment("radio rejected 0x30 ADD_CONTROLLER");
    }
    else
        failOneWayEnrollment("serialization failed for 0x30 ADD_CONTROLLER");
}

void IoHomeController::processPairWait1WKeyTransfer()
{
    const bool lHasMoreAddDestinations =
        static_cast<uint8_t>(mPairing1WAddDestinationIndex + 1U) < pairing1WAddDestinationCount();
    const ControllerState lNextState = lHasMoreAddDestinations
                                           ? ControllerState::PairSend1WKeyTransfer
                                           : (mPairing1WFinalizer == OneWayEnrollmentFinalizer::StopDown
                                                  ? ControllerState::PairSend1WFinalizerStop
                                                  : ControllerState::PairComplete);
    if (!processPairWait1WBlind(lNextState))
        return;

    if (mState == ControllerState::PairWait1WKeyTransfer)
        return;
    if (mState == ControllerState::PairFailed)
    {
        failOneWayEnrollment("0x30 ADD_CONTROLLER burst did not complete");
        return;
    }

    completeOneWayEnrollmentPhase(true);
    if (mState == ControllerState::PairSend1WKeyTransfer)
    {
        ++mPairing1WAddDestinationIndex;
        return;
    }
    if (mState == ControllerState::PairSend1WFinalizerStop)
    {
        mPairing1WStage = 3;
        return;
    }
    if (mState == ControllerState::PairComplete)
        completeOneWayEnrollment();
}

bool IoHomeController::prepareOneWayEnrollmentExecute(uint16_t iMain,
                                                       uint16_t iSequence,
                                                       OneWayEnrollPhase iPhase)
{
    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
    if (!lCh || !lProfile || !lProfile->hasOneWayControllerIdentity())
        return false;

    mTxFrame.init();
    mTxFrame.set1WMode();
    mTxFrame.setLowPower(pairingOneWayCopyShape(0).lowPower);
    mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);
    mTxFrame.commandId = IoHomeCommand::Execute;
    mTxFrame.setSrcNode(lProfile->getOneWayControllerNodeId());
    mTxFrame.setDestNode(pairing1WFinalizerDestination());

    OneWayCommandProfile lCommandProfile = oneWayCommandProfileForType(mPairing1WBroadcastType);
    lCommandProfile.acei = effectiveOneWayAcei(lCh);
    if (!build1WExecute(mTxFrame, lCommandProfile, iMain, 0x00, 0x00, iSequence))
        return false;

    uint8_t lHmacInput[7] = {static_cast<uint8_t>(IoHomeCommand::Execute)};
    memcpy(lHmacInput + 1, mTxFrame.data, 6);
    if (!createAndTraceHmac1W(lHmacInput, sizeof(lHmacInput), iSequence,
                              lProfile->getOneWayControllerKey(), mTxFrame.hmac))
        return false;
    mTxFrame.hasHmac = true;

    mTxLen = mTxFrame.serialize1W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
        return false;

    recordOneWayEnrollmentPhase(iPhase, iSequence, mTxFrame.getDestNodeId());
    return true;
}

void IoHomeController::processPairSend1WFinalizerStop()
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        failOneWayEnrollment("STOP finalizer exceeded the enrollment time budget");
        return;
    }

    mCurrentFreqIdx = kPair1WFreqIdx;
    const uint32_t lPair1WFreq = IOHC_FREQ_2;
    const RadioError lPrepErr = configureTxRadio(pairingOneWayCopyShape(0).preamble, &lPair1WFreq);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        failOneWayEnrollment("radio preparation failed before finalizer STOP");
        return;
    }

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
    if (!lProfile)
    {
        failOneWayEnrollment("controller profile is unavailable for finalizer STOP");
        return;
    }
    uint16_t lSeq = 0;
    if (!nextSequence1W(lProfile, true, lSeq)) {
        failOneWayEnrollment("1W sequence allocation rejected");
        return;
    }
    if (!prepareOneWayEnrollmentExecute(IOHC_POSITION_STOP, lSeq,
                                        OneWayEnrollPhase::FinalizeStop))
    {
        failOneWayEnrollment("finalizer STOP frame generation failed");
        return;
    }

    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
    if (lErr != RadioError::None)
    {
        failOneWayEnrollment("radio rejected finalizer STOP; DOWN was suppressed");
        return;
    }

    mPairing1WStopStartedAt = millis();
    mStateTimer = millis();
    mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
    mTx1WRepeatTimer = 0;
    mTx1WHopFrequencies = false;
    mState = ControllerState::PairWait1WFinalizerStop;
}

void IoHomeController::processPairWait1WFinalizerStop()
{
    if (!processPairWait1WBlind(ControllerState::PairWait1WFinalizerGap))
        return;
    if (mState == ControllerState::PairWait1WFinalizerStop)
        return;
    if (mState == ControllerState::PairFailed)
    {
        failOneWayEnrollment("finalizer STOP burst failed; DOWN was suppressed");
        return;
    }
    completeOneWayEnrollmentPhase(true);
    mStateTimer = millis();
}

void IoHomeController::processPairWait1WFinalizerGap()
{
    if (millis() - mPairing1WEnrollmentOpenedAt >= IOHC_1W_ENROLL_FINALIZER_DEADLINE_MS)
    {
        failOneWayEnrollment("finalizer DOWN missed the three-second window opened by 0x30");
        return;
    }
    if (millis() - mStateTimer < IOHC_1W_ENROLL_FINALIZER_DELAY_MS)
        return;
    mPairing1WStage = 4;
    mState = ControllerState::PairSend1WFinalizerDown;
}

void IoHomeController::processPairSend1WFinalizerDown()
{
    if (millis() - mPairing1WEnrollmentOpenedAt >= IOHC_1W_ENROLL_FINALIZER_DEADLINE_MS)
    {
        failOneWayEnrollment("finalizer DOWN missed the three-second window opened by 0x30");
        return;
    }

    mCurrentFreqIdx = kPair1WFreqIdx;
    const uint32_t lPair1WFreq = IOHC_FREQ_2;
    const RadioError lPrepErr = configureTxRadio(pairingOneWayCopyShape(0).preamble, &lPair1WFreq);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        failOneWayEnrollment("radio preparation failed before finalizer DOWN");
        return;
    }

    IoHomecontrolChannel *lCh = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
    if (!lProfile)
    {
        failOneWayEnrollment("controller profile is unavailable for finalizer DOWN");
        return;
    }
    uint16_t lSeq = 0;
    if (!nextSequence1W(lProfile, true, lSeq)) {
        failOneWayEnrollment("1W sequence allocation rejected");
        return;
    }
    if (!prepareOneWayEnrollmentExecute(IOHC_POSITION_MAX, lSeq,
                                        OneWayEnrollPhase::FinalizeDown))
    {
        failOneWayEnrollment("finalizer DOWN frame generation failed");
        return;
    }

    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
    if (lErr != RadioError::None)
    {
        failOneWayEnrollment("radio rejected finalizer DOWN");
        return;
    }

    mPairing1WDownStartedAt = millis();
    mStateTimer = millis();
    mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
    mTx1WRepeatTimer = 0;
    mTx1WHopFrequencies = false;
    mState = ControllerState::PairWait1WFinalizerDown;
}

void IoHomeController::processPairWait1WFinalizerDown()
{
    if (!processPairWait1WBlind(ControllerState::PairComplete))
        return;
    if (mState == ControllerState::PairWait1WFinalizerDown)
        return;
    if (mState == ControllerState::PairFailed)
    {
        failOneWayEnrollment("finalizer DOWN burst failed");
        return;
    }
    completeOneWayEnrollmentPhase(true);
    completeOneWayEnrollment();
}

void IoHomeController::completeOneWayEnrollment()
{
    if (mModule)
    {
        IoHomecontrolChannel *lCh = mModule->getChannel(mPairingChannel);
        if (lCh)
        {
            IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lCh);
            if (mDiscoveredNodeId != 0)
                lCh->setNodeId(mDiscoveredNodeId);
            else
                lCh->setConfigured1WTargetNodeId(0);
            if (lProfile)
                lCh->setEncryptionKey(lProfile->getOneWayControllerKey());
            // 1W has no paired peer node, so the enrollment flag alone enables
            // KNX control for this channel.
            lCh->setOneWayEnrolled(true);
            openknx.flash.save(true);
        }
    }

    completePairingTelemetry(PairingOutcome::OneWayEnrollmentTransmitted);
    recordOneWayEnrollmentPhase(OneWayEnrollPhase::Complete, 0, 0);
    completeOneWayEnrollmentPhase(true);
    logInfoP("1W enroll: completed controller=%02u profile=%s finalizer=%s open-to-down=%lums stop-to-down=%lums",
             static_cast<unsigned>(mPairingChannel + 1),
             pairing1WProfile().name,
             oneWayEnrollmentFinalizerName(mPairing1WFinalizer),
             static_cast<unsigned long>(mPairing1WEnrollmentOpenedAt && mPairing1WDownStartedAt
                                            ? mPairing1WDownStartedAt - mPairing1WEnrollmentOpenedAt
                                            : 0),
             static_cast<unsigned long>(mPairing1WStopStartedAt && mPairing1WDownStartedAt
                                            ? mPairing1WDownStartedAt - mPairing1WStopStartedAt
                                            : 0));
    mState = ControllerState::PairComplete;
}

bool IoHomeController::processPairWait1WBlind(ControllerState iNextState)
{
    if (millis() - mPairingStartTime > IOHC_PAIR_TIMEOUT_MS)
    {
        mRadio.standby();
        if (startReceive() == RadioError::None)
            mRxScanLastSwitch = micros();
        mState = ControllerState::PairFailed;
        return true;
    }

    if (mTx1WRepeatTimer != 0)
    {
        const auto power=pairingOneWayPowerClass();
        const uint32_t gap=power==OneWayPowerClass::ShortBurst||power==OneWayPowerClass::WakeBurst?0:IOHC_1W_REPEAT_INTERVAL_MS;
        if (uint32_t(millis() - mTx1WRepeatTimer) < gap)
            return true;

        mTx1WRepeatTimer = 0;

        const uint8_t lCopyIndex = static_cast<uint8_t>(IOHC_1W_REPEAT_COUNT - mTx1WRepeatRemaining);
        const OneWayCopyShape lShape = pairingOneWayCopyShape(lCopyIndex);
        mTxFrame.setLowPower(lShape.lowPower);
        mTxLen = mTxFrame.serialize1W(mTxBuffer, sizeof(mTxBuffer));
        if (mTxLen == 0)
        {
            mState = ControllerState::PairFailed;
            return true;
        }
        RadioError lErr = startTransmitWithPreamble(mTxBuffer, mTxLen, lShape.preamble);
        if (mPairDiagnosticTraceEnabled && lErr == RadioError::None)
        {
            logInfoP("PairDiag: 1W pair repeat tx state=%s remaining=%u len=%u pre=%u",
                     stateName(mState),
                     static_cast<unsigned>(mTx1WRepeatRemaining),
                     static_cast<unsigned>(mTxLen),
                     static_cast<unsigned>(lShape.preamble));
        }

        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
        }
        else if (lErr == RadioError::Busy)
        {
            return true;
        }
        else
        {
            mState = ControllerState::PairFailed;
        }
        return true;
    }

    bool lTxDone = mRadio.isTxDone();
#if defined(RADIO_SX1262)
    // SX1262 may need one blocking IRQ/status read to complete the TX_DONE cleanup
    // before the controller can advance the blind 1W learn flow.
    if (!lTxDone)
        lTxDone = mRadio.isTxDoneBlocking();
#endif
    if (lTxDone)
    {

        if (mTx1WRepeatRemaining > 0)
        {
            mTx1WRepeatRemaining--;
            mTx1WRepeatTimer = millis();
        }
        else
        {
            mState = iNextState;
        }
        return true;
    }

    // Live IRQ/FIFO trace while a 1W blind TX (announce 0x2E / key 0x30 / remove
    // 0x39) is in flight. These frames intermittently stall (PacketSent never
    // asserts, the FIFO never drains) - notably under a heavy concurrent RX storm
    // from a device broadcasting 0x2E. Edge-log the SX1276 FSK status registers so
    // the on-hardware behaviour is visible. These are SX1276 FSK register
    // addresses/bits; on other radios debugReadRegister() returns 0, so the trace
    // is simply inert. This function only runs during the 1W blind waits.
    if (mPairDiagnosticTraceEnabled &&
        mTx1WRepeatTimer == 0 &&
        mPairDiag1WTxSampleCount < 32 &&
        (mPairDiag1WTxPollTimer == 0 || millis() - mPairDiag1WTxPollTimer >= 25))
    {
        constexpr uint8_t kRegOpMode = 0x01;
        constexpr uint8_t kRegIrqFlags1 = 0x3E;
        constexpr uint8_t kRegIrqFlags2 = 0x3F;
        constexpr uint8_t kIrq2FifoEmpty = 0x40;
        constexpr uint8_t kIrq2FifoLevel = 0x20;
        constexpr uint8_t kIrq2PacketSent = 0x08;
        // Command byte position in the serialized frame: ctrl0,ctrl1,dest[3],src[3],cmd.
        constexpr uint8_t kCmdOffset = 8;
        // TX-critical config registers (to catch a clobbered modem config).
        constexpr uint8_t kRegBitrateMsb = 0x02;
        constexpr uint8_t kRegBitrateLsb = 0x03;
        constexpr uint8_t kRegPayloadLength = 0x32;
        constexpr uint8_t kRegFifoThresh = 0x35;
        constexpr uint8_t kRegPacketConfig2 = 0x3D;

        mPairDiag1WTxPollTimer = millis();
        const uint8_t lIrq1 = mRadio.debugReadRegister(kRegIrqFlags1);
        const uint8_t lIrq2 = mRadio.debugReadRegister(kRegIrqFlags2);
        const uint16_t lIrq = (static_cast<uint16_t>(lIrq1) << 8) | lIrq2;
        if (lIrq != mPairDiag1WTxLastIrq)
        {
            mPairDiag1WTxLastIrq = lIrq;
            const uint8_t lOp = mRadio.debugReadRegister(kRegOpMode);
            const uint8_t lCmd = (mTxLen > kCmdOffset) ? mTxBuffer[kCmdOffset] : 0;
            const uint16_t lBitrate = (static_cast<uint16_t>(mRadio.debugReadRegister(kRegBitrateMsb)) << 8) |
                                      mRadio.debugReadRegister(kRegBitrateLsb);
            logInfoP("PairDiag: 1W tx poll state=%s cmd=0x%02X t=%lums op=0x%02X txSt=0x%02X irq1=0x%02X irq2=0x%02X (FifoEmpty=%u FifoLevel=%u PacketSent=%u) len=%u byte0=0x%02X br=0x%04X payLen=0x%02X fifoThr=0x%02X pc2=0x%02X",
                     stateName(mState),
                     static_cast<unsigned>(lCmd),
                     static_cast<unsigned long>(millis() - mStateTimer),
                     static_cast<unsigned>(lOp),
                     static_cast<unsigned>(mRadio.lastTxSetStatus()),
                     static_cast<unsigned>(lIrq1),
                     static_cast<unsigned>(lIrq2),
                     (lIrq2 & kIrq2FifoEmpty) ? 1U : 0U,
                     (lIrq2 & kIrq2FifoLevel) ? 1U : 0U,
                     (lIrq2 & kIrq2PacketSent) ? 1U : 0U,
                     static_cast<unsigned>(mTxLen),
                     static_cast<unsigned>(mTxBuffer[0]),
                     static_cast<unsigned>(lBitrate),
                     static_cast<unsigned>(mRadio.debugReadRegister(kRegPayloadLength)),
                     static_cast<unsigned>(mRadio.debugReadRegister(kRegFifoThresh)),
                     static_cast<unsigned>(mRadio.debugReadRegister(kRegPacketConfig2)));
            mPairDiag1WTxSampleCount++;
        }
    }

    const uint32_t lTxTimeoutMs = currentTxTimeoutMs();
    if (millis() - mStateTimer > lTxTimeoutMs)
    {
        if (mPairDiagnosticTraceEnabled && mState == ControllerState::PairWait1WKeyTransfer)
        {
            const IoHomeRadioHealth lHealth = radioHealth();
            logInfoP("PairDiag: 1W key tx timeout len=%u pre=%u timeout=%lums txS=%lu txD=%lu irq=%lu lastIrq=0x%04X txIrq=0x%04X txSt=0x%02X radioState=%d",
                     static_cast<unsigned>(mTxLen),
                     static_cast<unsigned>(mCurrentTxPreambleSymbols),
                     static_cast<unsigned long>(lTxTimeoutMs),
                     static_cast<unsigned long>(lHealth.txStartCount),
                     static_cast<unsigned long>(lHealth.txDoneCount),
                     static_cast<unsigned long>(lHealth.irqCount),
                     lHealth.lastIrqStatus,
                     lHealth.lastTxIrqImmediate,
                     static_cast<unsigned>(lHealth.lastTxSetStatus),
                     static_cast<int>(lHealth.radioState));
            logPairDiagnosticStatus();
        }

        mRadio.standby();
        if (startReceive() == RadioError::None)
            mRxScanLastSwitch = micros();
        mState = ControllerState::PairFailed;
        return true;
    }

    return false;
}

void IoHomeController::processPairSendKeyInit()
{
    // Send KeyInitTransfer (0x31) to discovered device to begin key exchange.
    // The directed START frame follows the learned/configured power class so
    // mains-powered devices receive the normal preamble while low-power
    // devices still get the long wake-up preamble.
    if (mPairKeyExchangeAttempts >= IOHC_PAIR_KEY_EXCHANGE_MAX_ATTEMPTS ||
        (mPairKeyExchangeAttempts > 0 &&
         millis() - mPairKeyExchangeStartTime >= IOHC_PAIR_KEY_EXCHANGE_TIMEOUT_MS))
    {
        mState = ControllerState::PairFailed;
        return;
    }

    if (!build2WKeyInit(mTxFrame, mOwnNodeId, mDiscoveredNodeId))
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mTxFrame.setLowPower(pairingLowPower2W());
    const uint16_t lPreamble = pairingStartPreamble(mTxFrame);

    const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        tracePairDiagnosticTx2W(mTxFrame, lPreamble);
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
        if (lErr == RadioError::None)
        {
            if (mPairKeyExchangeAttempts == 0)
                mPairKeyExchangeStartTime = millis();
            mPairPushFrequency = mCurrentFreqIdx;
            ++mPairKeyExchangeAttempts;
            mPairingTelemetry.keyExchangeAttempts=mPairKeyExchangeAttempts;
            mStateTimer = millis();
            mState = ControllerState::PairWaitDeviceChallenge;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            mState = ControllerState::PairFailed;
        }
    }
    else
    {
        mState = ControllerState::PairFailed;
    }
}

bool IoHomeController::retry2WKeyExchange()
{
    if (mPairKeyExchangeAttempts >= IOHC_PAIR_KEY_EXCHANGE_MAX_ATTEMPTS ||
        mPairKeyExchangeAttempts == 0 ||
        millis() - mPairKeyExchangeStartTime >= IOHC_PAIR_KEY_EXCHANGE_TIMEOUT_MS)
    {
        mState = ControllerState::PairFailed;
        return false;
    }

    // Restart at 0x31 instead of replaying 0x32: a slow device may have lost
    // the continuation and reply with either a direct 0x33 or a new 0x3C.
    // The normal receive path already accepts the former and replaces the
    // stored challenge for the latter.
    memset(mPairingChallenge, 0, sizeof(mPairingChallenge));
    memset(mPairKeyTransferChallenge, 0, sizeof(mPairKeyTransferChallenge));
    mState = ControllerState::PairSendKeyInit;
    return true;
}

void IoHomeController::finalize2WPairingKey(bool recovered)
{
    if(!recovered)++mPairingTelemetry.counters.finalResponseSeen;
    // 0x33 confirms installation; only a verified MAC increments keyProven.
    // Store the negotiated system key as the channel's encryption key and move
    // on to the optional SetConfig1 step. Pairing is rare and critical, so the
    // flash write bypasses the normal throttle.
    if (mModule)
    {
        IoHomecontrolChannel *lCh = mModule->getChannel(mPairingChannel);
        if (lCh)
        {
            if(!mModule->persistTwoWayAssignment(mPairingChannel,mDiscoveredNodeId,mSystemKey,mPairDeclaredIdentity?mPairProtocolIdentity:lCh->getProtocolIdentity())) {
                // Peer key acknowledgement cannot be rolled back. Record the
                // local persistence failure; do not advertise durable pairing.
                completePairingTelemetry(PairingOutcome::ConfigurationFailure);
                mState=ControllerState::PairFailed;return;
            }
            lCh->setNodeId(mDiscoveredNodeId);
            lCh->setEncryptionKey(mSystemKey);
            if(mPairDeclaredIdentity)lCh->onProtocolIdentity(mDiscoveredNodeId,mPairProtocolIdentity);
            openknx.flash.save(true);
        }
    }
    // A valid 0x33 or a challenged recovery read establishes success. Metadata enrichment and
    // SetConfig1 are optional post-key operations and cannot undo it.
    completePairingTelemetry(PairingOutcome::Success);
    mPairEnrichmentStep = PairEnrichmentStep::Name;
    mState = ControllerState::PairSendEnrichment;
}

void IoHomeController::processPairWaitDeviceChallenge()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    if (millis() - mStateTimer > 5000) // 5s timeout for device challenge
    {
        retry2WKeyExchange();
    }
    // ChallengeRequest response is handled in main loop RX dispatch
}

void IoHomeController::processPairSendKeyTransfer()
{
    // KeyTransfer (0x32) is the continuation frame after 0x31. The centralized
    // builder applies the captured controller-role flags and encrypts the system key
    // using the 0x31-only key-transfer transcript.
    if (!build2WKeyTransfer(mTxFrame, mOwnNodeId, mDiscoveredNodeId,
                            mPairingChallenge, mSystemKey))
    {
        mState = ControllerState::PairFailed;
        return;
    }

    mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        const uint16_t lPreamble = mRadio.defaultResponsePreamble();
        const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
        if (lPrepErr == RadioError::Busy)
            return;
        if (lPrepErr != RadioError::None)
        {
            mState = ControllerState::PairFailed;
            return;
        }
        tracePairDiagnosticTx2W(mTxFrame, lPreamble);
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen, false, IoHomeReplyRole::Pairing);
        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
            mState = ControllerState::PairWaitKeyTransferConfirmation;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            mState = ControllerState::PairFailed;
        }
    }
    else
    {
        mState = ControllerState::PairFailed;
    }
}

void IoHomeController::processPairSendKeyTransferAuthResponse()
{
    IoHomeFrame lFrame;
    // 2W ChallengeResponse (0x3D) is an authenticated continuation response.
    // Apply controller-role flags and use the radio driver's response preamble.
    if (!build2WChallengeResponse(lFrame, mOwnNodeId, mDiscoveredNodeId,
                                  TwoWaySenderRole::Controller,
                                  mTxFrame, mPairKeyTransferChallenge, mSystemKey))
    {
        mState = ControllerState::PairFailed;
        return;
    }

    lFrame.dataLen = IOHC_HMAC_SIZE;
    lFrame.hasHmac = false;

    mTxLen = lFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        const uint16_t lPreamble = authResponsePreamble();
        const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
        if (lPrepErr == RadioError::Busy)
            return;
        if (lPrepErr != RadioError::None)
        {
            mState = ControllerState::PairFailed;
            return;
        }
        tracePairDiagnosticTx2W(lFrame, lPreamble);
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen, false, IoHomeReplyRole::Pairing);
        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
            mState = ControllerState::PairWaitKeyTransferConfirmation;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            mState = ControllerState::PairFailed;
        }
    }
    else
    {
        mState = ControllerState::PairFailed;
    }
}

void IoHomeController::processPairWaitKeyTransferConfirmation()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        mState = ControllerState::PairFailed;
        return;
    }

    if (millis() - mStateTimer > 5000) // 5s timeout
    {
        if(mPairing2WMode==Pairing2WMode::Normal)beginPairKeyRecovery();
        else retry2WKeyExchange();
    }
    // Confirmation response and channel storage handled in main loop RX dispatch
}

const char *IoHomeController::keyRecoveryResultName(KeyRecoveryResult result)
{
    switch(result){
    case KeyRecoveryResult::NotRun:return "not_run";
    case KeyRecoveryResult::Checking:return "checking";
    case KeyRecoveryResult::AuthenticatedRead:return "authenticated_read";
    case KeyRecoveryResult::NotProven:return "not_proven";
    default:return "failed";
    }
}

bool IoHomeController::isPairKeyRecoveryState() const
{
    return mState>=ControllerState::PairSendKeyRecoveryRead && mState<=ControllerState::PairWaitKeyRecoveryFinal;
}
bool IoHomeController::pairKeyRecoveryContextValid() const
{
    auto *channel=mModule?mModule->getChannel(mPairingChannel):nullptr;
    return channel && !channel->is1W() && channel->getNodeId()==mPairRecoveryChannelNode &&
        channel->productContextRevision()==mPairRecoveryRevision &&
        !memcmp(channel->getEncryptionKey(),mPairRecoveryChannelKey,16) &&
        mPairKeyOwner==mOwnNodeId && !memcmp(mPairSessionKey,mSystemKey,16) &&
        uint32_t(millis()-mPairRecoveryStartedMs)<5000U;
}
void IoHomeController::beginPairKeyRecovery()
{
    auto *channel=mModule?mModule->getChannel(mPairingChannel):nullptr;
    if(!channel || channel->is1W()){mState=ControllerState::PairFailed;return;}
    mPairRecoveryStartedMs=millis();mPairRecoveryAttempts=0;mPairRecoveryAuthSent=false;
    mPairRecoveryChannelNode=channel->getNodeId();mPairRecoveryRevision=channel->productContextRevision();
    memcpy(mPairRecoveryChannelKey,channel->getEncryptionKey(),16);
    mPairingTelemetry.keyRecovery=KeyRecoveryResult::Checking;
    mStateTimer=millis();mState=ControllerState::PairSendKeyRecoveryRead;
    logInfoP("Pairing: missing 33 from %06X; checking key with challenged name read before another key-init",mDiscoveredNodeId);
}
void IoHomeController::finishPairKeyRecovery(bool success,bool retry)
{
    mPairRecoveryAuthSent=false;
    mPairingTelemetry.keyRecovery=success?KeyRecoveryResult::AuthenticatedRead:KeyRecoveryResult::NotProven;
    logInfoP("Pairing: key_recovery=%s peer=%06X",keyRecoveryResultName(mPairingTelemetry.keyRecovery),mDiscoveredNodeId);
    if(success){finalize2WPairingKey(true);return;}
    if(retry)retry2WKeyExchange();else mState=ControllerState::PairFailed;
}
void IoHomeController::processPairKeyRecoveryFrame()
{
    if(mRxFrame.getSrcNodeId()!=mDiscoveredNodeId || mRxFrame.getDestNodeId()!=mOwnNodeId){
        ++mPairingTelemetry.counters.rxUnmatched;return;
    }
    if(mState!=ControllerState::PairWaitKeyRecoveryRead && mState!=ControllerState::PairWaitKeyRecoveryFinal)return;
    if(mRxFrame.commandId==IoHomeCommand::KeyTransferConfirmation){
        // A delayed correlated confirmation remains valid in this bounded session.
        mPairingTelemetry.keyRecovery=KeyRecoveryResult::NotProven;
        finalize2WPairingKey();return;
    }
    if(mRxFrame.commandId==IoHomeCommand::ErrorResponse && mRxFrame.dataLen==1){
        // Explicit refusal is not packet loss; never repeat a challenged read or key-init after it.
        finishPairKeyRecovery(false,false);return;
    }
    if(mState==ControllerState::PairWaitKeyRecoveryRead && mRxFrame.commandId==IoHomeCommand::ChallengeRequest &&
       mRxFrame.dataLen==IOHC_HMAC_SIZE){
        memcpy(mPairRecoveryChallenge,mRxFrame.data,IOHC_HMAC_SIZE);
        ++mPairingTelemetry.counters.challengeSeen;qualifyImmediateReply(IoHomeReplyRole::Pairing,ControllerState::PairSendKeyRecoveryAuth,IoHomeCommand::ChallengeResponse);mState=ControllerState::PairSendKeyRecoveryAuth;return;
    }
    if(mState==ControllerState::PairWaitKeyRecoveryFinal && mPairRecoveryAuthSent &&
       mRxFrame.commandId==IoHomeCommand::GetNameResponse && mRxFrame.dataLen>0 && mRxFrame.dataLen<=IOHC_NAME_MAX_SIZE){
        // Acceptance of our challenged request, not a received peer-MAC proof.
        // Do not increment keyProven (reserved for MACs actually verified locally).
        finishPairKeyRecovery(true);return;
    }
    ++mPairingTelemetry.counters.rxUnmatched;
}
void IoHomeController::processPairKeyRecovery()
{
    if(!pairKeyRecoveryContextValid()){
        mPairingTelemetry.keyRecovery=KeyRecoveryResult::Failed;
        mState=ControllerState::PairFailed;return;
    }
    if(mState==ControllerState::PairWaitKeyRecoveryRead || mState==ControllerState::PairWaitKeyRecoveryFinal){
        const auto rx=ensureReceiveAfterTransmit();
        if(rx!=RadioError::None && rx!=RadioError::Busy){finishPairKeyRecovery(false,false);return;}
        if(uint32_t(millis()-mStateTimer)>1500U){
            if(mPairRecoveryAttempts<2){mPairRecoveryAuthSent=false;mState=ControllerState::PairSendKeyRecoveryRead;}
            else finishPairKeyRecovery(false);
        }
        return;
    }
    const bool read=mState==ControllerState::PairSendKeyRecoveryRead;
    IoHomeFrame frame;
    if(read){
        IoHomeQueueEntry entry{};entry.destNodeId=mDiscoveredNodeId;entry.command=IoHomeCommand::GetName;
        if(!buildTxFrame(entry)){finishPairKeyRecovery(false,false);return;}
        mTxFrame.setLowPower(pairingLowPower2W());mPairRecoveryRequest=mTxFrame;frame=mPairRecoveryRequest;
    }else{
        if(!build2WChallengeResponse(frame,mOwnNodeId,mDiscoveredNodeId,TwoWaySenderRole::Controller,
                                    mPairRecoveryRequest,mPairRecoveryChallenge,mPairSessionKey)){
            finishPairKeyRecovery(false,false);return;
        }
        frame.dataLen=IOHC_HMAC_SIZE;frame.hasHmac=false;
    }
    const uint16_t preamble=read?pairingStartPreamble(frame):authResponsePreamble();
    const auto prep=configureNormal2WTxRadio(preamble);
    if(prep==RadioError::Busy)return;
    if(prep!=RadioError::None){finishPairKeyRecovery(false,false);return;}
    mTxLen=frame.serialize2W(mTxBuffer,sizeof(mTxBuffer));
    if(!mTxLen){finishPairKeyRecovery(false,false);return;}
    const auto tx=startControllerTransmit(mTxBuffer,mTxLen,false,read?IoHomeReplyRole::None:IoHomeReplyRole::Pairing);
    if(tx==RadioError::Busy)return;
    if(tx!=RadioError::None){finishPairKeyRecovery(false,false);return;}
    tracePairDiagnosticTx2W(frame,preamble);mStateTimer=millis();mPairPushFrequency=mCurrentFreqIdx;
    if(read){++mPairRecoveryAttempts;++mPairingTelemetry.keyRecoveryReads;mPairRecoveryAuthSent=false;}
    else mPairRecoveryAuthSent=true;
    mState=read?ControllerState::PairWaitKeyRecoveryRead:ControllerState::PairWaitKeyRecoveryFinal;
}

IoHomeCommand IoHomeController::pairEnrichmentRequest() const
{
    switch (mPairEnrichmentStep)
    {
    case PairEnrichmentStep::Name:
        return IoHomeCommand::GetName;
    case PairEnrichmentStep::GeneralInfo1:
        return IoHomeCommand::GetGeneralInfo1;
    case PairEnrichmentStep::GeneralInfo2:
        return IoHomeCommand::GetGeneralInfo2;
    case PairEnrichmentStep::GeneralInfo3:
        return IoHomeCommand::GetGeneralInfo3;
    default:
        return IoHomeCommand::GetName;
    }
}

IoHomeCommand IoHomeController::pairEnrichmentResponse() const
{
    switch (mPairEnrichmentStep)
    {
    case PairEnrichmentStep::Name:
        return IoHomeCommand::GetNameResponse;
    case PairEnrichmentStep::GeneralInfo1:
        return IoHomeCommand::GetGeneralInfo1Response;
    case PairEnrichmentStep::GeneralInfo2:
        return IoHomeCommand::GetGeneralInfo2Response;
    case PairEnrichmentStep::GeneralInfo3:
        return IoHomeCommand::GetGeneralInfo3Response;
    default:
        return IoHomeCommand::GetNameResponse;
    }
}

void IoHomeController::advancePairEnrichment(const char *iResult)
{
    logInfoP("Pairing: enrichment %s for %s (0x%02X) from 0x%06X",
             iResult ? iResult : "complete",
             commandName(pairEnrichmentRequest()),
             static_cast<unsigned>(static_cast<uint8_t>(pairEnrichmentRequest())),
             mDiscoveredNodeId);

    if (mPairEnrichmentStep == PairEnrichmentStep::GeneralInfo3)
        mPairEnrichmentStep = PairEnrichmentStep::Complete;
    else
        mPairEnrichmentStep = static_cast<PairEnrichmentStep>(
            static_cast<uint8_t>(mPairEnrichmentStep) + 1U);

    mState = mPairEnrichmentStep == PairEnrichmentStep::Complete
                 ? ControllerState::PairSendSetConfig1
                 : ControllerState::PairSendEnrichment;
}

void IoHomeController::recordGeneralInfo3Failure(
    IoHomeGeneralInfo3Outcome iOutcome, const uint8_t *iData, uint8_t iDataLen)
{
    if (mPairEnrichmentStep != PairEnrichmentStep::GeneralInfo3)
        return;
    IoHomecontrolChannel *lChannel =
        mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    if (lChannel)
        lChannel->onGeneralInfo3Failure(iOutcome, iData, iDataLen);
}

void IoHomeController::processPairSendEnrichment()
{
    if(IoHomePilotWire::suppressAutomaticRead(mPairProtocolIdentity,pairEnrichmentRequest(),0))
        mPairEnrichmentStep=PairEnrichmentStep::Complete;

    if (mPairEnrichmentStep == PairEnrichmentStep::Complete)
    {
        mState = ControllerState::PairSendSetConfig1;
        return;
    }

    IoHomeQueueEntry lEntry{};
    lEntry.destNodeId = mDiscoveredNodeId;
    lEntry.command = pairEnrichmentRequest();
    if (!buildTxFrame(lEntry))
    {
        recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome::TransportFailure);
        advancePairEnrichment("build-failed");
        return;
    }

    mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome::TransportFailure);
        advancePairEnrichment("serialize-failed");
        return;
    }

    const uint16_t lPreamble = pairingStartPreamble(mTxFrame);
    const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome::TransportFailure);
        advancePairEnrichment("radio-setup-failed");
        return;
    }

    tracePairDiagnosticTx2W(mTxFrame, lPreamble);
    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
    if (lErr == RadioError::None)
    {
        if (mPairEnrichmentStep == PairEnrichmentStep::GeneralInfo3)
        {
            IoHomecontrolChannel *lChannel =
                mModule ? mModule->getChannel(mPairingChannel) : nullptr;
            if (lChannel)
                lChannel->onGeneralInfo3Requested();
        }
        mStateTimer = millis();
        mState = ControllerState::PairWaitEnrichment;
    }
    else if (lErr != RadioError::Busy)
    {
        recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome::TransportFailure);
        advancePairEnrichment("tx-failed");
    }
}

void IoHomeController::processPairWaitEnrichment()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome::TransportFailure);
        advancePairEnrichment("rx-setup-failed");
        return;
    }

    if (millis() - mStateTimer > kPairEnrichmentStepTimeoutMs)
    {
        recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome::Timeout);
        advancePairEnrichment("timeout");
    }
}

void IoHomeController::processPairSendSetConfig1()
{
    if (!build2WSetConfig1(mTxFrame, mOwnNodeId, mDiscoveredNodeId))
    {
        logDebugP("Pairing: failed to build SetConfig1 for 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
        return;
    }

    mTxFrame.setLowPower(pairingLowPower2W());

    mPairSetConfigRequest = mTxFrame;

    if (mPairDiagnosticTraceEnabled)
    {
        const std::string lPayloadHex = hexDump(mPairSetConfigRequest.data, mPairSetConfigRequest.dataLen);
        logInfoP("PairDiag: SetConfig1 payload=%s", lPayloadHex.c_str());
    }

    mTxLen = mPairSetConfigRequest.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        logDebugP("Pairing: failed to serialize SetConfig1 for 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
        return;
    }

    const uint16_t lPreamble = pairingStartPreamble(mPairSetConfigRequest);
    const RadioError lPrepErr = configureNormal2WTxRadio(lPreamble);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        logDebugP("Pairing: failed to send SetConfig1 to 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
        return;
    }

    tracePairDiagnosticTx2W(mPairSetConfigRequest, lPreamble);
    const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen);
    if (lErr == RadioError::None)
    {
        mStateTimer = millis();
        mState = ControllerState::PairWaitSetConfig1Response;
    }
    else if (lErr == RadioError::Busy)
    {
        return;
    }
    else
    {
        logDebugP("Pairing: failed to send SetConfig1 to 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
    }
}

void IoHomeController::processPairWaitSetConfig1Response()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        setPairingOptionalConfigResult(PairingOptionalConfigResult::NoReply);
        mState = ControllerState::PairComplete;
        return;
    }

    if (millis() - mStateTimer > 2000)
    {
        logDebugP("Pairing: SetConfig1 timed out for 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::NoReply);
        mState = ControllerState::PairComplete;
    }
}

void IoHomeController::interpretSetConfig1Result(bool iFinalResponse)
{
    if (mRxFrame.commandId == IoHomeCommand::SetConfig1Response)
    {
        setPairingOptionalConfigResult(PairingOptionalConfigResult::Accepted);
        if (mRxFrame.dataLen >= 1 && mRxFrame.data[0] == 0x05)
            logInfoP("Pairing: automatic status feedback enabled for 0x%06X", mDiscoveredNodeId);
        else
            logInfoP("Pairing: SetConfig1 accepted by 0x%06X", mDiscoveredNodeId);
    }
    else if (mRxFrame.commandId == IoHomeCommand::ErrorResponse)
    {
        const uint8_t lCode = mRxFrame.dataLen > 0 ? mRxFrame.data[0] : 0x00;
        logInfoP(iFinalResponse ? "Pairing: device 0x%06X rejected automatic status feedback: 0x%02X (%s): %s"
                                : "Pairing: device 0x%06X does not support automatic status feedback: 0x%02X (%s): %s",
                 mDiscoveredNodeId, static_cast<unsigned>(lCode), ioHomeCommandResultName(lCode),
                 ioHomeCommandResultDescription(lCode));
        setPairingOptionalConfigResult(PairingOptionalConfigResult::Rejected);
    }
    else
    {
        logDebugP(iFinalResponse ? "Pairing: unexpected final SetConfig1 response 0x%02X from 0x%06X"
                                 : "Pairing: unexpected SetConfig1 response 0x%02X from 0x%06X",
                  static_cast<uint8_t>(mRxFrame.commandId), mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::Rejected);
    }

    mState = ControllerState::PairComplete;
}

void IoHomeController::processPairSendSetConfig1AuthResponse()
{
    IoHomeFrame lFrame;

    uint8_t lHmacInput[1 + IOHC_FRAME_MAX_DATA];
    const size_t lHmacInputLen = buildHmacInput(mPairSetConfigRequest, lHmacInput, sizeof(lHmacInput));

    if (mPairDiagnosticTraceEnabled && lHmacInputLen > 0)
    {
        const std::string lTranscriptHex = hexDump(lHmacInput, static_cast<uint8_t>(lHmacInputLen));
        logInfoP("PairDiag: SetConfig1 auth transcript=%s", lTranscriptHex.c_str());
    }

    if (!build2WChallengeResponse(lFrame, mOwnNodeId, mDiscoveredNodeId,
                                  TwoWaySenderRole::Controller,
                                  mPairSetConfigRequest, mPairSetConfigChallenge, mSystemKey))
    {
        logDebugP("Pairing: failed to build SetConfig1 challenge response for 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
        return;
    }

    lFrame.dataLen = IOHC_HMAC_SIZE;
    lFrame.hasHmac = false;

    const uint16_t lPreamble = authResponsePreamble();
    const uint32_t lSetConfigFreq = IOHC_FREQ_2;
    const RadioError lPrepErr = configureTxRadio(lPreamble, &lSetConfigFreq);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        logDebugP("Pairing: failed to send SetConfig1 challenge response to 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
        return;
    }

    mTxLen = lFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        tracePairDiagnosticTx2W(lFrame, lPreamble);
        const RadioError lErr = startControllerTransmit(mTxBuffer, mTxLen, false, IoHomeReplyRole::Pairing);
        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
            mState = ControllerState::PairWaitSetConfig1FinalResponse;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            logDebugP("Pairing: failed to send SetConfig1 challenge response to 0x%06X", mDiscoveredNodeId);
            setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
            mState = ControllerState::PairComplete;
        }
    }
    else
    {
        logDebugP("Pairing: failed to send SetConfig1 challenge response to 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::TxFailure);
        mState = ControllerState::PairComplete;
    }
}

void IoHomeController::processPairWaitSetConfig1FinalResponse()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        setPairingOptionalConfigResult(PairingOptionalConfigResult::NoReply);
        mState = ControllerState::PairComplete;
        return;
    }

    if (millis() - mStateTimer > 2000)
    {
        logDebugP("Pairing: final SetConfig1 response timed out for 0x%06X", mDiscoveredNodeId);
        setPairingOptionalConfigResult(PairingOptionalConfigResult::NoReply);
        mState = ControllerState::PairComplete;
    }
}

void IoHomeController::processDiscovery()
{
    if (mState == ControllerState::DiscoverySending)
    {
        if (mDiscoverySendPhase == DiscoverySendPhase::SetFrequency && mDiscoveryTimingTrace.hopStartUs == 0)
            mDiscoveryTimingTrace.hopStartUs = micros();

        IoHomeCommand lRequestedCommand = mDiscoveryAltFrame
                                                    ? IoHomeCommand::Discover2ERequest
                                                : mDiscoverySPE
                                                    ? IoHomeCommand::DiscoverSPERequest
                                                    : IoHomeCommand::DiscoverRequest;
        if(mDiscoveryFamily==IoHomeDiscoveryFamily::Sensor)lRequestedCommand=IoHomeCommand::DiscoverSensorRequest;
        if(mDiscoveryFamily==IoHomeDiscoveryFamily::SensorInSystem)lRequestedCommand=IoHomeCommand::DiscoverSensorInSystemRequest;
        if(mDiscoveryFamily==IoHomeDiscoveryFamily::PrivateSomfy)lRequestedCommand=IoHomeCommand::WritePrivate;
        auto diagnosticSettings=mDiagnosticDiscoverySettings;
        if(mControllerImport.stage()==IoHomeControllerKeyImport::Stage::Pulling)diagnosticSettings.destination=TwoWayDiscoveryDestinationMode::RemoteController;
        if(mReadOnlyDiagnosticRf)diagnosticSettings.command=mDiscoverySPE?TwoWayDiscoveryCommandMode::DiscoverSPE:TwoWayDiscoveryCommandMode::Discover28;
        const TwoWayDiscoveryFrameOptions lDiscoveryOptions =
            resolveTwoWayDiscoveryOptions(lRequestedCommand, diagnosticSettings);
        TwoWayDiscoveryFrameOptions lEffectiveOptions = lDiscoveryOptions;
        if (mDiscoverySPE && (mDiscoverySweep & 1U) != 0)
        {
            lEffectiveOptions.lowPower = false;
            lEffectiveOptions.ackCapable = false;
            lEffectiveOptions.preamble = normal2WStartPreamble();
        }
        bool built=false;
        if(mDiscoveryFamily==IoHomeDiscoveryFamily::PrivateSomfy) {
            mTxFrame.init();mTxFrame.setStart2W();mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);
            mTxFrame.setSrcNode(mOwnNodeId);mTxFrame.setDestNode(0x3B);mTxFrame.commandId=IoHomeCommand::WritePrivate;
            built=ioHomeBuildPrivateDiscoveryPayload(mPrivateDiscoveryF8?IoHomePrivateProducer::DiscoverySomfyF8:
                IoHomePrivateProducer::DiscoverySomfyF6,mTxFrame.data,mTxFrame.dataLen);
        } else built=buildTwoWayDiscoveryFrame(mTxFrame,mOwnNodeId,lEffectiveOptions,mSystemKey);
        if (!built)
        {
            mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
            mDiscoveryAltFrame = false;
            resetDiscoveryTimingTrace();
            mState = ControllerState::Idle;
            return;
        }

        const uint8_t lTxFreqIdx = mDiscoverySPE ? speDiscoveryFrequencyIndex(mPairingFreqIdx) : mPairingFreqIdx;
        const uint32_t lDiscoveryFreq = IOHC_FREQUENCIES[lTxFreqIdx];
        const uint16_t lDiscoveryPreamble = lEffectiveOptions.preamble;
#if defined(RADIO_SX1262)
        RadioError lPrepErr = RadioError::None;
        if (mDiscoverySendPhase == DiscoverySendPhase::SetFrequency)
        {
            lPrepErr = mRadio.setFrequencyBlocking(lDiscoveryFreq);
            if (lPrepErr == RadioError::None)
            {
                mDiscoveryTimingTrace.freqReadyUs = micros();
                updateCurrentFrequencyIndex(lDiscoveryFreq);
                mDiscoverySendPhase = DiscoverySendPhase::SetPreamble;
                return;
            }
        }
        else if (mDiscoverySendPhase == DiscoverySendPhase::SetPreamble)
        {
            lPrepErr = mRadio.setPreambleLengthBlocking(lDiscoveryPreamble);
            if (lPrepErr == RadioError::None)
            {
                mCurrentTxPreambleSymbols=lDiscoveryPreamble;
                mDiscoveryTimingTrace.preambleReadyUs = micros();
                mDiscoverySendPhase = DiscoverySendPhase::StartTransmit;
                return;
            }
        }
        if (lPrepErr == RadioError::Busy)
            return;
        if (lPrepErr != RadioError::None)
        {
            mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
            mState = ControllerState::Idle;
            return;
        }
#else
        const RadioError lPrepErr = configureTxRadio(lDiscoveryPreamble, &lDiscoveryFreq);
        if (lPrepErr == RadioError::Busy)
            return;
        if (lPrepErr != RadioError::None)
        {
            mState = ControllerState::Idle;
            return;
        }
#endif

        mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
        if (mTxLen > 0)
        {
            RadioError lErr = RadioError::None;
#if defined(RADIO_SX1262)
            lErr = startControllerTransmit(mTxBuffer, mTxLen, true);
#else
            lErr = startControllerTransmit(mTxBuffer, mTxLen);
#endif
            if (lErr == RadioError::None)
            {
                ++mDiscoveryBroadcastsSent;
                mDiscoveryLastTxFreqIdx = lTxFreqIdx;
                if (mDiscoverySPE)
                {
                    logInfoP("KeyImport scan tx: cmd=0x%02X src=0x%06X dst=0x%06X ctrl1=0x%02X sweepOrder=%u txFreqIdx=%u txFreqHz=%lu preamble=%u sweep=%u pass=%s",
                             static_cast<unsigned>(static_cast<uint8_t>(mTxFrame.commandId)),
                             mTxFrame.getSrcNodeId(), mTxFrame.getDestNodeId(),
                             static_cast<unsigned>(mTxFrame.ctrlByte1),
                             static_cast<unsigned>(mPairingFreqIdx),
                             static_cast<unsigned>(lTxFreqIdx),
                             static_cast<unsigned long>(lDiscoveryFreq),
                             static_cast<unsigned>(lDiscoveryPreamble),
                             static_cast<unsigned>(mDiscoverySweep + 1U),
                             (mDiscoverySweep & 1U) == 0 ? "low-power" : "always-alive");
                }
                mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
                // Standard discovery sends the classic 0x28 frame first and then,
                // like a TaHoma box, the alternative 0x2E frame on the same
                // frequency before listening. SPE discovery keeps its single frame.
                const bool lAutomaticClassicAndAlt =
                    mDiscoveryFamily==IoHomeDiscoveryFamily::Actuator && !mDiscoverySPE &&
                    mDiagnosticDiscoverySettings.command == TwoWayDiscoveryCommandMode::Automatic;
                if (lAutomaticClassicAndAlt && !mDiscoveryAltFrame)
                {
                    mDiscoveryAltFrame = true;
                    resetDiscoveryTimingTrace();
                    // Stay in DiscoverySending to transmit the 0x2E frame next.
                }
                else
                {
                    mDiscoveryAltFrame = false;
                    mDiscoveryTimingTrace.txStartUs = micros();
                    mDiscoveryBudgetMs=mDiagnosticDiscoveryListenMs ? mDiagnosticDiscoveryListenMs :
                        ioHomeGroupTimeout(mTxFrame.getDestNodeId(),mTxFrame.ctrlByte1);
                    mDiscoveryRxWindowStarted=false;
                    mStateTimer = millis();
                    mState = ControllerState::DiscoveryListening;
                    mDiscoveryLoopStartedUs = 0;
                }
            }
            else if (lErr == RadioError::Busy)
            {
                return;
            }
            else
            {
                mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
                mDiscoveryAltFrame = false;
                resetDiscoveryTimingTrace();
                mState = ControllerState::Idle;
            }
        }
        else
        {
            mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
            mDiscoveryAltFrame = false;
            resetDiscoveryTimingTrace();
            mState = ControllerState::Idle;
        }
    }
    else if (mState == ControllerState::DiscoveryListening)
    {
        RadioError lRxErr = RadioError::None;
#if defined(RADIO_SX1262)
        if (mRadio.state() == RadioState::Transmitting)
        {
            if (!mRadio.isTxDone())
            {
                mDiscoveryTimingTrace.rxBusyCount++;
                return;
            }
            if (mDiscoveryTimingTrace.txDoneUs == 0) {
                mDiscoveryTimingTrace.txDoneUs = micros();
                mRadioDiversity.activity(mCurrentFreqIdx,millis());
            }
        }

        if (mRadio.state() == RadioState::Receiving)
        {
            if (mDiscoveryTimingTrace.rxReadyUs == 0)
                mDiscoveryTimingTrace.rxReadyUs = micros();
        }
        else
        {
            lRxErr = startReceive();
            if (lRxErr == RadioError::Busy)
            {
                mDiscoveryTimingTrace.rxBusyCount++;
                return;
            }
            if (lRxErr == RadioError::None && mDiscoveryTimingTrace.rxReadyUs == 0)
                mDiscoveryTimingTrace.rxReadyUs = micros();
        }
#else
        lRxErr = ensureReceiveAfterTransmit();
        if (lRxErr == RadioError::Busy)
            return;
        if (lRxErr == RadioError::None && mDiscoveryTimingTrace.txDoneUs == 0)
            mDiscoveryTimingTrace.txDoneUs = micros();
#endif
        if (lRxErr != RadioError::None)
        {
            processPendingDiscoveryResponses();
            resetDiscoveryTimingTrace();
            mState = ControllerState::Idle;
            return;
        }

        if (!mDiscoveryRxWindowStarted) {
            // Budget begins only after RF TX completion and successful RX restore.
            mStateTimer=millis();mDiscoveryRxWindowStarted=true;
        }

        if (mDiscoverySPE)
        {
            const uint8_t lRequestFreqIdx = speDiscoveryFrequencyIndex(mPairingFreqIdx);
            if ((mDiscoverySweep & 1U) == 0)
                serviceBackgroundRxScan();
            else
            {
                const TwoWayDiscoveryFrameOptions lOptions =
                    resolveTwoWayDiscoveryOptions(IoHomeCommand::DiscoverSPERequest,
                                                  mDiagnosticDiscoverySettings);
                serviceBroadcastResponseScan(lRequestFreqIdx, lOptions.listenChannels);
            }
        }

        const unsigned long lListenElapsedMs = static_cast<unsigned long>(millis() - mStateTimer);
        // Gate hopping: if a frame is currently arriving (preamble detected or
        // sync word matched), extend the listen window by a short grace period
        // so the in-flight response is not truncated by switching frequency.
        const bool lFrameArriving = mRadio.isPreambleDetected() || mRadio.isSyncDetected();
        const unsigned long lListenLimitMs = mDiscoveryBudgetMs +
            (lFrameArriving ? IOHC_DISCOVERY_ARRIVAL_GRACE_MS : 0UL);
        if (lListenElapsedMs > lListenLimitMs)
        {
            processPendingDiscoveryResponses();
            const bool lMoreFreqs = (mPairingFreqIdx + 1 < IOHC_NUM_FREQUENCIES);
            if(!lMoreFreqs && !mDiscoverySweepAccepted)++mDiscoverySession.silentSweeps;
            if(!lMoreFreqs)mDiscoverySweepAccepted=0;
            const uint8_t lSweepCount = mDiscoverySPE ? 2U : IOHC_DISCOVERY_MAX_SWEEPS;
            const bool lExtraSpeSweep = mDiscoverySPE && mDiscoverySweep == 1 &&
                mModule && mModule->hasKeyImportDevicesMissingSpeMetadata();
            const bool lMoreSweeps = (mDiscoverySweep + 1 < lSweepCount) || lExtraSpeSweep;
            if (!lMoreFreqs && lExtraSpeSweep)
                logInfoP("KeyImport scan: authenticated device metadata still pending; one extra SPE sweep");
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
            const uint32_t crcNow=mRadio.rxCrcFailCount();
#else
            const uint32_t crcNow=mRadio.crcErrorCount();
#endif
            logInfoP("IOHC_DISCOVERY_WINDOW session=%lu family=%s sweep=%u tx_cmd=%02X ctrl=%02X/%02X dst=%06X payload_len=%u auth_bytes=redacted requested_listen_override_ms=%u effective_listen_ms=%u elapsed_ms=%lu tx_done_us=%lu rx_ready_us=%lu rx_ready_gap_us=%lu RXorder=existing_family_policy dwell_us=%lu retunes=%lu first_preamble_us=%lu first_sync_us=%lu first_packet_us=%lu packets=%lu crc_rejected=%lu parse_rejected=%lu dropped=%lu close=deadline rx_missed_by_retune=unknown",
                (unsigned long)(mModule?mModule->diagnosticSession():0),mDiscoverySPE?"SPE_2A_2B":"standard_28_29",mDiscoverySweep,unsigned(mQueuedTxFrame.commandId),mQueuedTxFrame.ctrlByte0,mQueuedTxFrame.ctrlByte1,mQueuedTxFrame.getDestNodeId(),mQueuedTxFrame.dataLen,
                mDiagnosticDiscoveryListenMs,mDiscoveryBudgetMs,(unsigned long)lListenElapsedMs,(unsigned long)mDiscoveryTimingTrace.txDoneUs,(unsigned long)mDiscoveryTimingTrace.rxReadyUs,
                (unsigned long)(mDiscoveryTimingTrace.rxReadyUs-mDiscoveryTimingTrace.txDoneUs),(unsigned long)mRxScanIntervalUs,(unsigned long)(mRxScanMeasurements.retunes-mDiscoveryTimingTrace.retunesBefore),
                (unsigned long)mDiscoveryTimingTrace.firstPreambleUs,(unsigned long)mDiscoveryTimingTrace.firstSyncUs,(unsigned long)mDiscoveryTimingTrace.firstPacketUs,(unsigned long)mDiscoveryTimingTrace.packets,
                (unsigned long)(crcNow-mDiscoveryTimingTrace.crcBefore),(unsigned long)(mRxParseFailCount-mDiscoveryTimingTrace.parseBefore),(unsigned long)(mPendingDiscoveryOverflow-mDiscoveryTimingTrace.overflowBefore));
            logInfoP("Discovery window TXendUs=%lu firstReplyUs=%lu lastReplyUs=%lu closeUs=%lu budgetMs=%u graceMs=%u",
                static_cast<unsigned long>(mDiscoveryTimingTrace.txDoneUs),
                static_cast<unsigned long>(mDiscoveryTimingTrace.firstPacketUs),
                static_cast<unsigned long>(mDiscoveryTimingTrace.lastPacketUs),
                static_cast<unsigned long>(micros()),mDiscoveryBudgetMs,IOHC_DISCOVERY_ARRIVAL_GRACE_MS);
            logDiscoveryTimingTrace((lMoreFreqs || lMoreSweeps) ? "next" : "done", lListenElapsedMs);
            if(mDiscoveryFamily==IoHomeDiscoveryFamily::PrivateSomfy && !mPrivateDiscoveryF8) {
                mPrivateDiscoveryF8=true;mDiscoverySendPhase=DiscoverySendPhase::SetFrequency;
                resetDiscoveryTimingTrace();mState=ControllerState::DiscoverySending;return;
            }
            mPrivateDiscoveryF8=false;
            // Next frequency, next sweep, or done
            mPairingFreqIdx++;
            if (mPairingFreqIdx < IOHC_NUM_FREQUENCIES)
            {
                mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
                resetDiscoveryTimingTrace();
                mState = ControllerState::DiscoverySending;
            }
            else if (lMoreSweeps)
            {
                // Completed a full frequency sweep without finishing all retries:
                // restart the sweep to give devices another chance to respond.
                mDiscoverySweep++;
                mPairingFreqIdx = 0;
                mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
                resetDiscoveryTimingTrace();
                mState = ControllerState::DiscoverySending;
            }
            else
            {
                mDiscoverySendPhase = DiscoverySendPhase::SetFrequency;
                resetDiscoveryTimingTrace();
                mDiscoverySession.completion=DiscoveryCompletion::PostProcessing;
                // Pending returns have been delivered; module handlers enrich the
                // same candidate inventory. A silent sweep never removes peers.
                mDiscoverySession.completion=mDiscoverySession.accepted?DiscoveryCompletion::WithReturns:DiscoveryCompletion::Empty;
                logInfoP("Discovery complete returns=%lu duplicates=%lu malformed=%lu silentSweeps=%lu",
                    static_cast<unsigned long>(mDiscoverySession.accepted),static_cast<unsigned long>(mDiscoverySession.duplicates),
                    static_cast<unsigned long>(mDiscoverySession.malformed),static_cast<unsigned long>(mDiscoverySession.silentSweeps));
                mState = ControllerState::Idle;
                startReceive();
            }
        }
    }
}

void IoHomeController::processScanSending()
{
    if (mScanIndex >= IOHC_SCAN_COMMANDS_COUNT)
    {
        mState = ControllerState::Idle;
        return;
    }

    mTxFrame.init();
    mTxFrame.setStart2W();
    mTxFrame.setSrcNode(mOwnNodeId);
    mTxFrame.setDestNode(mScanTargetNode);
    mTxFrame.commandId = static_cast<IoHomeCommand>(IOHC_SCAN_COMMANDS[mScanIndex]);
    mTxFrame.dataLen = 0;
    mTxFrame.hasHmac = false;
    mTxFrame.setLowPower(resolveLowPower2W(mScanTargetNode));

    mTxLen = mTxFrame.serialize2W(mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen > 0)
    {
        // A capability scan is a directed START request and follows the same
        // power-class policy as normal device traffic.  In particular, a
        // configured/learned low-power target needs the 1024-symbol wake-up
        // preamble; an always-alive target uses the normal 32-symbol START.
        const uint16_t lPreamble = preambleFor2WRequest(mTxFrame);
        const RadioError lErr = startTransmitWithPreamble(mTxBuffer, mTxLen, lPreamble);
        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
            mState = ControllerState::ScanWaitResponse;
        }
        else if (lErr == RadioError::Busy)
        {
            return;
        }
        else
        {
            mState = ControllerState::Idle;
        }
    }
    else
    {
        mState = ControllerState::Idle;
    }
}

void IoHomeController::processScanWaitResponse()
{
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        mState = ControllerState::Idle;
        return;
    }

    // Check for response
    bool lGotResponse = false;
    if (mRadio.isPacketAvailable())
    {
        uint8_t lLen = mRadio.readPacket(mRxBuffer, sizeof(mRxBuffer));
        bool lParsed = (lLen > 0 && mRxFrame.deserialize(mRxBuffer, lLen));
        if(lParsed) recordRadioTiming(IoHomeTimingEvent::PacketParsed);
        if (lLen > 0 && !lParsed)
            mRxParseFailCount++;
        if (lParsed)
        {
            if (mRxFrame.getSrcNodeId() == mScanTargetNode)
            {
                recordCommandScanResponse(mScanIndex);
                logInfoP("Scan: cmd 0x%02X → response 0x%02X (%d bytes)",
                         IOHC_SCAN_COMMANDS[mScanIndex],
                         static_cast<uint8_t>(mRxFrame.commandId),
                         mRxFrame.dataLen);
                lGotResponse = true;
            }
        }
    }

    // Timeout: move to next command
    if (millis() - mStateTimer > IOHC_RX_TIMEOUT_MS)
    {
        if (!lGotResponse)
        {
            recordCommandScanResponse(mScanIndex);
        }

        mScanIndex++;
        if (mScanIndex < IOHC_SCAN_COMMANDS_COUNT)
        {
            mState = ControllerState::ScanSending;
        }
        else
        {
            // Scan complete — log summary and persist results
            logInfoP("Scan complete: %u/%u commands responded", mScanResult.responsesFound, mScanResult.commandsScanned);
            logInfoP("Scan: target=0x%06X", mScanResult.targetNodeId);

            // Persist discovered commands to remote map if available
            if (mModule)
            {
                IoHomeRemoteEntry *lEntry = mModule->remoteMap().findRemote(mScanResult.targetNodeId);
                if (lEntry)
                {
                    mModule->remoteMap().setRemoteSupportedCommands(mScanResult.targetNodeId,
                                                                    mScanResult.bitmask,
                                                                    sizeof(mScanResult.bitmask));
                    logInfoP("Scan: updated supported commands for 0x%06X", mScanResult.targetNodeId);
                }
            }

            mState = ControllerState::Idle;
            startReceive();
        }
    }
}

uint32_t IoHomeController::txTimeoutForAirtime(uint8_t iFrameLen, uint16_t iPreambleBytes)
{
    // Conservative per-chip RF estimate plus bounded scheduler/IRQ headroom.
    const uint32_t lEstimate = estimatedTxAirtimeMs(iFrameLen, iPreambleBytes);
    const uint32_t lMargin = iPreambleBytes >= IOHC_PREAMBLE_LONG ? 1300UL : 500UL;
    return lEstimate + lMargin;
}

uint32_t IoHomeController::currentTxTimeoutMs() const
{
    return txTimeoutForAirtime(mTxLen, mCurrentTxPreambleSymbols);
}

RadioError IoHomeController::configureTxRadio(uint16_t iPreambleSymbols, const uint32_t *iFrequencyHz)
{
    if (iFrequencyHz != nullptr)
    {
        const RadioError lFreqErr = mRadio.setFrequency(*iFrequencyHz);
        if (lFreqErr != RadioError::None) {
            if(lFreqErr!=RadioError::Busy){invalidateImmediateReply();mRfAccessPolicy.off();if(!mChallengeCritical)logInfoP("RF configure rejected: selectedTxHz=%lu frequency_error=%d",(unsigned long)*iFrequencyHz,int(lFreqErr));}
            return lFreqErr;
        }
        updateCurrentFrequencyIndex(*iFrequencyHz);
    }

    const RadioError lPreambleErr = mRadio.setPreambleLength(iPreambleSymbols);
    if (lPreambleErr == RadioError::None)
        mCurrentTxPreambleSymbols = iPreambleSymbols;
    if(lPreambleErr!=RadioError::None&&lPreambleErr!=RadioError::Busy){invalidateImmediateReply();mRfAccessPolicy.off();}
    return lPreambleErr;
}

bool IoHomeController::waitForLbtClear(LbtContext iContext)
{
    mLastLbtRssi = 0;
    mLastLbtRssiValid = false;
    mLastLbtAttempts = 0;
    mLastLbtBypassed = false;
    mLastLbtAuthResponse = (iContext == LbtContext::AuthResponse);

    if (debugRfLimitsBypassed() || iContext == LbtContext::Bypass || mHostRadioPolicy.tx()==IoHomeRadioPolicy::Tx::Forced)
    {
        mLbtBypassCount++;
        mLastLbtBypassed = true;
        return true;
    }

    const uint8_t lMaxAttempts = (iContext == LbtContext::AuthResponse) ? 1 : 5;

    for (uint8_t i = 0; i < lMaxAttempts; i++)
    {
        int16_t lRssi = 0;
        mLastLbtAttempts = static_cast<uint8_t>(i + 1);

        if (!mRadio.currentRssi(lRssi))
        {
            mLbtInvalidRssiCount++;
            if (mPairDiagnosticTraceEnabled)
                logInfoP("PairDiag: LBT RSSI unavailable before TX, bypassing carrier-sense");
            return mHostRadioPolicy.tx()!=IoHomeRadioPolicy::Tx::Strict;
        }

        mLastLbtRssi = lRssi;
        mLastLbtRssiValid = true;

        if (lRssi <= carrierSenseThreshold())
        {
            mLbtClearCount++;
            return true;
        }

        mLbtBusyCount++;
        if (i + 1 < lMaxAttempts)
            delay(5);
    }

    if(mHostRadioPolicy.tx()==IoHomeRadioPolicy::Tx::Strict)return false;
    // IOHC timing is tight, especially for 0x3D auth responses.  Treat LBT as
    // diagnostic/best-effort here: record the busy channel but do not deadlock
    // the protocol state machine or native tests when RSSI is high/stubbed.
    mLbtBypassCount++;
    mLastLbtBypassed = true;
    if (mPairDiagnosticTraceEnabled)
    {
        logInfoP("PairDiag: LBT busy before TX rssi=%d attempts=%u auth=%d - bypassing to preserve IOHC timing",
                 mLastLbtRssi,
                 static_cast<unsigned>(mLastLbtAttempts),
                 mLastLbtAuthResponse ? 1 : 0);
    }
    return true;
}

RadioError IoHomeController::startRadioTransmit(const uint8_t *iBuffer, uint8_t iLen, LbtContext iLbtContext)
{
    // 2W uses only central admission. Retain the specialized 1W wrapper.
    IoHomeFrame candidate;
    if (!iBuffer || !iLen || !candidate.deserializeRawWithOptionalCrc(iBuffer,iLen))
        return RadioError::InvalidParam;
    if (candidate.ctrlByte0 & IOHC_CTRL0_MODE_1W) {
        if (!waitForLbtClear(iLbtContext)) return RadioError::Busy;
        mLbtPrepared=true;
    }
    const auto result=startControllerTransmit(iBuffer,iLen);
    if(result==RadioError::None&&mLastLbtBypassed){IoHomeFrame frame;if(frame.deserializeRawWithOptionalCrc(iBuffer,iLen))mHostRadioPolicy.forced(uint8_t(frame.commandId));}
    return result;
}

RadioError IoHomeController::startShortPreambleTransmit(const uint8_t *iBuffer, uint8_t iLen,
                                                        bool iTrackDutyCycle,
                                                        LbtContext iLbtContext)
{
    return startTransmitWithPreamble(iBuffer, iLen, IOHC_PREAMBLE_SHORT, iTrackDutyCycle, iLbtContext);
}

OneWayCopyShape IoHomeController::queuedOneWayCopyShape(uint8_t iCopyIndex) const
{
    IoHomecontrolChannel *lChannel = channelForQueueEntry(mCurrentCmd);
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lChannel);
    const uint8_t lManufacturer = lProfile
                                      ? lProfile->getOneWayControllerManufacturer()
                                      : static_cast<uint8_t>(IoHomeManufacturer::Unknown);
    return oneWayCopyShape(effectiveOneWayPowerClass(lChannel), lManufacturer, iCopyIndex, mOneWayWakePreamble);
}

uint8_t IoHomeController::pairingOneWayManufacturer() const
{
    IoHomecontrolChannel *lChannel = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lChannel);
    return lProfile ? lProfile->getOneWayControllerManufacturer()
                    : static_cast<uint8_t>(IoHomeManufacturer::Unknown);
}

OneWayPowerClass IoHomeController::pairingOneWayPowerClass() const
{
    IoHomecontrolChannel *lChannel = mModule ? mModule->getChannel(mPairingChannel) : nullptr;
    return effectiveOneWayPowerClass(lChannel);
}

OneWayCopyShape IoHomeController::pairingOneWayCopyShape(uint8_t iCopyIndex) const
{
    return oneWayCopyShape(pairingOneWayPowerClass(), pairingOneWayManufacturer(), iCopyIndex, mOneWayWakePreamble);
}

uint16_t IoHomeController::authResponsePreamble() const
{
    return mRadio.defaultResponsePreamble();
}

RadioError IoHomeController::startTransmitWithPreamble(const uint8_t *iBuffer, uint8_t iLen,
                                                       uint16_t iPreambleSymbols,
                                                       bool iTrackDutyCycle,
                                                       LbtContext iLbtContext)
{
    const RadioError lPrepErr = configureTxRadio(iPreambleSymbols);
    if (lPrepErr != RadioError::None)
        return lPrepErr;

    const RadioError lTxErr = startRadioTransmit(iBuffer, iLen, iLbtContext);
    (void)iTrackDutyCycle; // all accepted transmissions are centrally accounted

    return lTxErr;
}

RadioError IoHomeController::ensureReceiveAfterTransmit()
{
    if (mRadio.state() == RadioState::Transmitting) {
        if(!mRadio.isTxDone())return RadioError::Busy;
        if (!mQueuedTxDoneObserved) {
            if (auto *counters=activeAttemptCounters()) ++counters->rfTxCompleted;
            mQueuedTxDoneObserved=true;
        }
        mRadioDiversity.activity(mCurrentFreqIdx,millis());
    }

    if (mRadio.state() == RadioState::Receiving)
        return RadioError::None;

    const RadioError lRxErr = startReceive();
    if (lRxErr == RadioError::None)
        mRxScanLastSwitch = micros();
    return lRxErr;
}

void IoHomeController::updateCurrentFrequencyIndex(uint32_t iFrequencyHz)
{
    for (uint8_t i = 0; i < IOHC_NUM_FREQUENCIES; i++)
    {
        if (IOHC_FREQUENCIES[i] == iFrequencyHz)
        {
            mCurrentFreqIdx = i;
            return;
        }
    }
}

// --- Helper methods ---

bool IoHomeController::buildTxFrame(const IoHomeQueueEntry &iEntry)
{
    if((iEntry.twoWayProfileBoundExecute||iEntry.automaticPosition)&&!sampleIdentityMatches(iEntry.sourceChannelIndex,iEntry.destNodeId,iEntry.managementKey,iEntry.productContextRevision))return false;
    if(!managementIdentityMatches(iEntry)||!heatingContextMatches(iEntry))return false;
    if(iEntry.atlanticToken && (!atlanticContextMatches()||mAtlantic.status.session!=iEntry.atlanticToken||
        mAtlantic.status.stage!=AtlanticStage::Probing))return false;
    if(iEntry.limitationToken && (iEntry.sourceChannelIndex>=16||!mLimitations[iEntry.sourceChannelIndex].active||
       iEntry.limitationToken!=mLimitations[iEntry.sourceChannelIndex].snapshot.refreshToken))return false;
    if(iEntry.rcmToken && (iEntry.rcmToken!=mRcmToken ||
       mReceiveConfiguration.stage()!=IoHomeReceiveConfiguration::Stage::Prerequisite ||
       !sampleIdentityMatches(mRcmChannel,mRcmPeer,mRcmKey)))return false;
    if(iEntry.keyPrimitiveToken && (iEntry.keyPrimitiveToken!=mGetKeyOfNode.token ||
       (mGetKeyOfNode.stage!=GetKeyStage::Waiting && mGetKeyOfNode.authentication!=GetKeyAuthentication::Pending)))return false;
    if(IoHomeFavorite::command(iEntry.command)&&!favoriteContext(iEntry))return false;
    mTxFrame.init();
    // A retry after no 2W response is a fresh attempt at the same request,
    // not the next frame in a multi-frame exchange. Keep the original
    // controller-originated request order independent of retry count so START
    // frames keep using the long preamble on every retry. True continuation
    // frames such as 0x32 KeyTransfer and 0x3D ChallengeResponse are built by
    // their dedicated protocol helpers and bypass this queued-command path.
    mTxFrame.setStart2W();
    mTxFrame.setSrcNode(mOwnNodeId);
    mTxFrame.setDestNode(iEntry.destNodeId);
    mTxFrame.setLowPower(resolveLowPower2W(iEntry.destNodeId));
    if(IoHomeFavorite::command(iEntry.command)) {
        auto *ch=channelForQueueEntry(iEntry);
        if (!ch || !favoriteContext(iEntry)) return false;
        const bool store = iEntry.command == IoHomeCommand::SetStoredPosition;
        const bool clear = store && favoriteState(iEntry.sourceChannelIndex).clearing;
        const uint8_t acei = !clear && ch->getConfigured2WAcei() == 0xE7 ? 0xE7 : 0x63;
        return IoHomeFavorite::build(mTxFrame, store, iEntry.param, acei, clear);
    }

    mTxFrame.commandId = iEntry.command;

    switch (iEntry.command)
    {
    case IoHomeCommand::Execute:
    {
        if (iEntry.rainOverrideToken)
        {
            if (!rainOverrideContext(iEntry)) return false;
            const uint8_t index = iEntry.sourceChannelIndex;
            const auto &state = rainState(index);
            if (state.overrideMoveCancelled || (iEntry.rainOverrideMove ?
                uint32_t(millis() - state.overrideStartedMs) >= 10000U :
                !limitationValid(index) || !state.evidence.active(millis()))) return false;
            const uint8_t allowance[] = {1, 0x63, 0xD4, 0, 0, 0x80, 0x03, 0x84};
            const uint8_t move[] = {1, 0x63, 0x64, 0, 0, 0};
            mTxFrame.dataLen = iEntry.rainOverrideMove ? sizeof(move) : sizeof(allowance);
            std::memcpy(mTxFrame.data, iEntry.rainOverrideMove ? move : allowance, mTxFrame.dataLen);
            mTxFrame.hasHmac = false;
            mAuthResponseSent = false;
            break;
        }
        // Check if the command was queued for a 1W channel. 1W virtual
        // remote profiles may have target node 0, so do not depend solely on
        // node-id lookup or isPaired() here.
        IoHomecontrolChannel *lTargetCh = channelForQueueEntry(iEntry);

        if(iEntry.productActivationLength) {
            if(!lTargetCh||lTargetCh->is1W()||iEntry.productActivationLength>sizeof(iEntry.productActivation))return false;
            const auto family=ioHomeBindProductFamily(lTargetCh->getProtocolIdentity(),lTargetCh->getProductIdentityEvidence());
            if(static_cast<uint8_t>(family)!=iEntry.productActivationFamily)return false;
            if((family==IoHomeBoundProductFamily::RgbLight&&(!ioHomeProductAccess(family,10).rfWrite||!ioHomeProductAccess(family,11).rfWrite))||
               (family==IoHomeBoundProductFamily::TunableWhiteLight&&!ioHomeProductAccess(family,14).rfWrite)||
               (family!=IoHomeBoundProductFamily::RgbLight&&family!=IoHomeBoundProductFamily::TunableWhiteLight))return false;
            std::memcpy(mTxFrame.data,iEntry.productActivation,iEntry.productActivationLength);mTxFrame.dataLen=iEntry.productActivationLength;
            mTxFrame.hasHmac=false;mAuthResponseSent=false;break;
        }

        if (lTargetCh && lTargetCh->is1W())
        {
            IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lTargetCh);
            if (!lProfile || !lProfile->hasOneWayControllerIdentity())
                return false;
            const uint8_t *lProfileKey = lProfile->getOneWayControllerKey();
            mTxFrame.setSrcNode(lProfile->getOneWayControllerNodeId());
            mTxFrame.setDestNode(oneWayDestinationForEntry(iEntry));
            mTxFrame.set1WMode();
            mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END); // START+END both set

            mTxFrame.data[0] = IOHC_ORIGINATOR_USER; // 0x01
            mTxFrame.data[1] = IOHC_ACEI_1W;         // 0x43

            if (iEntry.oneWayStandardExecute)
            {
                // Standard 1W Execute:
                // payload before sequence/HMAC = 01 43 main[2] fp1 fp2.
                // main[2] is raw IOHC closedness percent, not UI open percent:
                //   rawClosed=0   -> 0000 (fully open)
                //   rawClosed=50  -> 6400
                //   rawClosed=100 -> C800 (fully closed)
                //   STOP          -> D200
                uint8_t lRawClosedPercent = 0;
                if (mPairDiagnosticTraceEnabled && oneWayMainToRawClosedPercent(iEntry.oneWayMain, lRawClosedPercent))
                {
                    const uint8_t lUiOpenPercent = static_cast<uint8_t>(100U - lRawClosedPercent);
                    logInfoP("1w pos: uiOpen=%u rawClosed=%u main=%04X",
                             static_cast<unsigned>(lUiOpenPercent),
                             static_cast<unsigned>(lRawClosedPercent),
                             static_cast<unsigned>(iEntry.oneWayMain));
                }

                if (iEntry.oneWayWhiteLedFast && (!lTargetCh->oneWayWhiteLedFastEnabled() ||
                    mTxFrame.getDestNodeId() != oneWayBroadcastTarget(static_cast<uint8_t>(IoHomeDeviceType::Light))))
                    return false;

                if (iEntry.oneWayExteriorTilt && (!lTargetCh->oneWayExteriorTiltEnabled() ||
                    lTargetCh->productContextRevision() != iEntry.productContextRevision ||
                    lTargetCh->getConfigured1WBroadcastType() != static_cast<uint8_t>(IoHomeDeviceType::ExternalVenetianBlind) ||
                    mTxFrame.getDestNodeId() != oneWayBroadcastTarget(static_cast<uint8_t>(IoHomeDeviceType::ExternalVenetianBlind))))
                    return false;

                uint16_t lSeq = 0;
                if (!nextSequence1W(lProfile, false, lSeq)) return false;
                OneWayCommandProfile lProfileTemplate = oneWayCommandProfileForType(iEntry.oneWayBroadcastType);
                lProfileTemplate.acei = iEntry.oneWayAcei ? iEntry.oneWayAcei : lProfileTemplate.acei;
                if (!build1WExecute(mTxFrame, lProfileTemplate, iEntry.oneWayMain,
                                    iEntry.oneWayFp1, iEntry.oneWayFp2, lSeq))
                    return false;

                if (iEntry.oneWayWhiteLedFast || iEntry.oneWayExteriorTilt)
                {
                    // The single FP value precedes the empty FPI2 and sequence.
                    const uint16_t raw = iEntry.oneWayExteriorTilt ?
                        rawClosedPercentToOneWayMain(100 - iEntry.oneWayTiltAngle) : IOHC_POSITION_MAX;
                    mTxFrame.data[8] = mTxFrame.data[6];
                    mTxFrame.data[9] = mTxFrame.data[7];
                    mTxFrame.data[4] = iEntry.oneWayExteriorTilt ? 0x20 : 0x80;
                    mTxFrame.data[5] = raw >> 8;
                    mTxFrame.data[6] = raw & 0xFF;
                    mTxFrame.data[7] = 0;
                    mTxFrame.dataLen = 10;
                }
                const uint8_t parameterLength = mTxFrame.dataLen - 2;
                uint8_t lHmacIn[9];
                lHmacIn[0] = static_cast<uint8_t>(mTxFrame.commandId);
                memcpy(lHmacIn + 1, mTxFrame.data, parameterLength);
                if (!createAndTraceHmac1W(lHmacIn, 1 + parameterLength, lSeq, lProfileKey, mTxFrame.hmac))
                    return false;
                mTxFrame.hasHmac = true;
            }
            else if (iEntry.oneWayRawExecute)
            {
                // Exact raw 1W Execute payload. The payload is copied as-is and
                // the controller appends sequence + HMAC. Use this for reference
                // comparison and command discovery, e.g. 0000/00FE/0143....
                memcpy(mTxFrame.data, iEntry.oneWayRawData, iEntry.oneWayRawLen);

                uint16_t lSeq = 0;
                if (!nextSequence1W(lProfile, false, lSeq)) return false;
                mTxFrame.data[iEntry.oneWayRawLen] = (lSeq >> 8) & 0xFF;
                mTxFrame.data[iEntry.oneWayRawLen + 1] = lSeq & 0xFF;
                mTxFrame.dataLen = iEntry.oneWayRawLen + 2;

                uint8_t lHmacIn[1 + IOHC_1W_RAW_EXEC_MAX_DATA];
                lHmacIn[0] = static_cast<uint8_t>(mTxFrame.commandId);
                memcpy(lHmacIn + 1, mTxFrame.data, iEntry.oneWayRawLen);
                if (!createAndTraceHmac1W(lHmacIn, 1 + iEntry.oneWayRawLen, lSeq, lProfileKey, mTxFrame.hmac))
                    return false;
                mTxFrame.hasHmac = true;
            }
            else if (iEntry.oneWayButton)
            {
                // Raw 1W remote-style button command.
                // Known values from 1W remotes:
                //   0x0000 = Up, 0x0001 = Down, 0x0002 = Stop, 0x0003 = My/Prog
                //   0x00FE = Button Released, 0x00FF = alternative Stop
                // Payload before sequence/HMAC:
                //   origin(1) + acei(1) + buttonCode[2] + fp1(0) + fp2(0)
                uint16_t lSeq = 0;
                if (!nextSequence1W(lProfile, false, lSeq)) return false;
                OneWayCommandProfile lProfileTemplate = oneWayCommandProfileForType(iEntry.oneWayBroadcastType);
                lProfileTemplate.acei = iEntry.oneWayAcei ? iEntry.oneWayAcei : lProfileTemplate.acei;
                if (!build1WExecute(mTxFrame, lProfileTemplate, iEntry.oneWayButtonCode, 0x00, 0x00, lSeq))
                    return false;

                // 1W HMAC input excludes the appended sequence bytes and HMAC.
                uint8_t lHmacIn[7];
                lHmacIn[0] = static_cast<uint8_t>(mTxFrame.commandId);
                memcpy(lHmacIn + 1, mTxFrame.data, 6);
                if (!createAndTraceHmac1W(lHmacIn, sizeof(lHmacIn), lSeq, lProfileKey, mTxFrame.hmac))
                    return false;
                mTxFrame.hasHmac = true;
            }
            else if (iEntry.param3 != 0xFF)
            {
                // Extended 16-byte format (_p0x00_16):
                // origin(1)+acei(1)+main[2]+fp1(1)+fp2(1)+data[2]+seq(2)+hmac(6) = 16B
                uint16_t lSeq = 0;
                if (!nextSequence1W(lProfile, false, lSeq)) return false;
                OneWayCommandProfile lProfileTemplate = oneWayCommandProfileForType(iEntry.oneWayBroadcastType);
                lProfileTemplate.acei = iEntry.oneWayAcei ? iEntry.oneWayAcei : lProfileTemplate.acei;
                if (!build1WExecute16(mTxFrame, lProfileTemplate,
                                      static_cast<uint16_t>(iEntry.param) << 8,
                                      static_cast<uint8_t>(iEntry.param2), iEntry.param3, 0x00, 0x00, lSeq))
                    return false;

                // HMAC input: cmd(1) + origin+acei+main[2]+fp1+fp2+data[2] = 9 bytes
                uint8_t lHmacIn[9];
                lHmacIn[0] = static_cast<uint8_t>(mTxFrame.commandId);
                memcpy(lHmacIn + 1, mTxFrame.data, 8);
                if (!createAndTraceHmac1W(lHmacIn, 9, lSeq, lProfileKey, mTxFrame.hmac))
                    return false;
                mTxFrame.hasHmac = true;
            }
            else
            {
                // Standard 14-byte format (_p0x00_14):
                // origin(1)+acei(1)+main[2]+fp1(1)+fp2(1)+seq(2)+hmac(6) = 14B
                uint16_t lMain = 0;
                uint8_t lFp1 = 0x00;
                uint8_t lFp2 = 0x00;
                if (iEntry.param <= 100)
                {
                    lMain = rawClosedPercentToOneWayMain(iEntry.param);
                    if (iEntry.param2 != 0xFF)
                    {
                        lFp1 = 0x80;
                        lFp2 = static_cast<uint8_t>(iEntry.param2 * 2U);
                    }
                }
                else
                {
                    lMain = static_cast<uint16_t>(iEntry.param) << 8;
                }

                uint16_t lSeq = 0;
                if (!nextSequence1W(lProfile, false, lSeq)) return false;
                OneWayCommandProfile lProfileTemplate = oneWayCommandProfileForType(iEntry.oneWayBroadcastType);
                lProfileTemplate.acei = iEntry.oneWayAcei ? iEntry.oneWayAcei : lProfileTemplate.acei;
                if (!build1WExecute(mTxFrame, lProfileTemplate, lMain, lFp1, lFp2, lSeq))
                    return false;

                // 1W HMAC: input = cmd(1) + origin+acei+main[2]+fp1+fp2 = 7 bytes
                uint8_t lHmacIn[7];
                lHmacIn[0] = static_cast<uint8_t>(mTxFrame.commandId);
                memcpy(lHmacIn + 1, mTxFrame.data, 6);
                if (!createAndTraceHmac1W(lHmacIn, 7, lSeq, lProfileKey, mTxFrame.hmac))
                    return false;
                mTxFrame.hasHmac = true;
            }
            mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
        }
        else
        {
            const uint8_t configuredAcei=lTargetCh?lTargetCh->getConfigured2WAcei():IOHC_ACEI_DEFAULT;
            const uint8_t lTwoWayAcei=iEntry.automaticPosition?(configuredAcei&0x1FU)|0xE0U:configuredAcei;
            // 2W Execute: challenge-response authentication. Keep the
            // payload bytes in the central reference-template builders above.
            if(iEntry.registerReadToken){if(!atlanticRegisterContextMatches(iEntry)||iEntry.heatingLength!=6)return false;std::memcpy(mTxFrame.data,iEntry.heatingData,6);mTxFrame.dataLen=6;}
            else if (iEntry.twoWayRawExecute)
            {
                // Diagnostic path: only the payload is supplied raw. Rebuild
                // the complete request so the ordinary queue/exchange engine
                // still controls addressing, low-power flags, preambles,
                // frequency handling, challenge-response, retries and result
                // processing.
                if (!buildRawTwoWayExecuteFrame(mTxFrame,
                                                mOwnNodeId,
                                                iEntry.destNodeId,
                                                resolveLowPower2W(iEntry.destNodeId),
                                                iEntry.twoWayRawData,
                                                iEntry.twoWayRawLen))
                    return false;
            }
            // Opt-in KLR200 main-only form; explicit speed FP must never be silently dropped.
            // Source: https://github.com/laberning/home_io_control/issues/205
            else if(lTargetCh&&lTargetCh->windowMainOnly()&&!iEntry.twoWayFp) {
                if(iEntry.twoWayMovementFp)return false;
                if(!build2WExecuteMainOnlyPayload(iEntry.param<=100?iEntry.param*2U:iEntry.param,
                                                lTwoWayAcei,mTxFrame.data,mTxFrame.dataLen))return false;
            }
            else if (lTargetCh && ioHomeGarageMainOnly(lTargetCh->getEffectiveProfileDescriptor()) &&
                     !iEntry.twoWayFp)
            {
                if (!ioHomeGarageCommandAllowed(lTargetCh->getEffectiveProfileDescriptor(),
                                                lTargetCh->garageEndpointsOnly(), iEntry.param)) return false;
                // A speed FP is not supported by this wire form. Do not quietly
                // discard explicitly requested speed/gradient semantics.
                if (iEntry.twoWayMovementFp) return false;
                if (!build2WExecuteMainOnlyPayload(iEntry.param <= 100 ? iEntry.param * 2U : iEntry.param,
                                                  lTwoWayAcei, mTxFrame.data, mTxFrame.dataLen)) return false;
            }
            else if (iEntry.twoWayMovementFp)
            {
                if (!build2WExecutePositionPayload(iEntry.param<=100?iEntry.param:0,0xFF,lTwoWayAcei,mTxFrame.data,mTxFrame.dataLen)) return false;
                if (iEntry.param==0xD8) mTxFrame.data[2]=0xD8;
                mTxFrame.data[4]=static_cast<uint8_t>(0x80U>>(iEntry.twoWayFpIndex-1));
                mTxFrame.data[5]=static_cast<uint8_t>(iEntry.twoWayFpRaw>>8);
                mTxFrame.data[6]=static_cast<uint8_t>(iEntry.twoWayFpRaw);
            }
            else if (iEntry.twoWayFp)
            {
                if (!build2WExecuteFpPayload(iEntry.twoWayFpIndex,
                                             iEntry.twoWayFpRaw,
                                             mTxFrame.data, mTxFrame.dataLen))
                    return false;
            }
            else if (iEntry.param <= 100)
            {
                if (!build2WExecutePositionPayload(iEntry.param,
                                                   iEntry.param3,
                                                   lTwoWayAcei,
                                                   mTxFrame.data, mTxFrame.dataLen))
                    return false;
            }
            else
            {
                if (!build2WExecuteSpecialPayload(iEntry.param,
                                                  iEntry.param3,
                                                  lTwoWayAcei,
                                                  mTxFrame.data, mTxFrame.dataLen))
                    return false;
            }

            // 2W Execute: authenticated via challenge-response (per nicolas5000/rspaargaren)
            // Device will respond with ChallengeRequest (0x3C), processResponse() handles 0x3D
            mTxFrame.hasHmac = false;
            mAuthResponseSent = false;
        }
        break;
    }
    case IoHomeCommand::SubscribeEvent:
    {
        if(!solarEntryMatches(iEntry))return false;
        uint8_t payload[3];const auto *sensor=solarSensor(iEntry.sourceChannelIndex);
        if(!sensor||!IoHomeSensorSubscription::build(sensor->event,payload))return false;
        std::memcpy(mTxFrame.data,payload,3);mTxFrame.dataLen=3;mTxFrame.hasHmac=false;mAuthResponseSent=false;
        break;
    }
    case IoHomeCommand::Discover2ERequest:
        // A directed 0x2E probes a node already observed on the extracted
        // network. Real KLR/KIG controllers use payload 0x02 and complete the
        // normal 0x3C/0x3D authentication exchange before accepting 0x2F.
        mTxFrame.setLowPower(true);
        mTxFrame.data[0] = iEntry.param;
        mTxFrame.dataLen = 1;
        mTxFrame.hasHmac = false;
        mAuthResponseSent = false;
        break;

    case IoHomeCommand::Private:
        // Private reference templates and legacy variants are centralized in
        // build2WPrivatePayload(). Known reference forms:
        //   03 00 00       = status
        //   03 20 01 00    = tilt status
        if(iEntry.statusMpFpProbe) {
            if(!statusProbeContextMatches(iEntry))return false;
            if(!ioHomeBuildStatusMpFpProbe(mTxFrame,mOwnNodeId,iEntry.destNodeId,resolveLowPower2W(iEntry.destNodeId)))return false;
            if(iEntry.statusFpHigh&&!ioHomeBuildStatusFpHighRead(iEntry.statusFpHigh,mTxFrame.data,mTxFrame.dataLen))return false;
            logInfoP("status_mp_fp request cmd=03 node=%06X bytes=%s",iEntry.destNodeId,hexDump(mTxFrame.data,mTxFrame.dataLen).c_str());
        }
        else if(iEntry.mpFpRead) {
            if(iEntry.mpFpReadMode==3) {
                if(!ioHomeBuildMpFpMaskRead(iEntry.mpFpReadSelected,mTxFrame.data,mTxFrame.dataLen))return false;
            } else {
                if(iEntry.mpFpReadMode!=6&&iEntry.mpFpReadMode!=7&&iEntry.mpFpReadMode!=9)return false;
                mTxFrame.data[0]=iEntry.mpFpReadMode;mTxFrame.data[1]=0;mTxFrame.data[2]=0;mTxFrame.dataLen=3;
            }
        }
        else if (iEntry.privateProbe)
        {
            if (!buildTwoWayPrivateProbePayload(mTxFrame.data, mTxFrame.dataLen,
                                                iEntry.privateProbeShape,
                                                iEntry.privateProbeFunction,
                                                iEntry.privateProbeValue))
                return false;
        }
        else if (!build2WPrivatePayload(iEntry.param, static_cast<uint8_t>(iEntry.param2), iEntry.param3,
                                        mTxFrame.data, mTxFrame.dataLen))
            return false;
        mTxFrame.hasHmac = false;
        break;

    case IoHomeCommand::SetConfig1:
        // Pairing post-configuration command, built through the same 2W
        // command builder path as normal authenticated 2W commands. The
        // laberning reference sends 0x6F as a START frame with no LOW_POWER
        // flag and authenticates it by answering 0x3C with HMAC over
        // {0x6F, E0, 10, 0A, 08, 00}.
        mTxFrame.setLowPower(false);
        if (!build2WSetConfig1Payload(mTxFrame.data, mTxFrame.dataLen))
            return false;
        mTxFrame.hasHmac = false;
        mAuthResponseSent = false;
        break;

    case IoHomeCommand::Identify:
    {
        IoHomecontrolChannel *lTargetCh = channelForNode(iEntry.destNodeId);
        if (!lTargetCh || !lTargetCh->isPaired() || lTargetCh->is1W() || iEntry.param!=2)
            return false;
        const auto &id=lTargetCh->getProtocolIdentity();
        if(!id.valid||id.ioAddress!=iEntry.destNodeId||id.manufacturerId!=1||id.profile!=4||id.subProfile!=1)return false;

        // Explicit bounded VELUX 4/1 experiment, never an indefinite jog.
        mTxFrame.data[0] = IOHC_ORIGINATOR_USER;
        mTxFrame.data[1] = iEntry.param;
        mTxFrame.dataLen = 2;
        mTxFrame.hasHmac = false;
        mAuthResponseSent = false;
        break;
    }

    case IoHomeCommand::ActivateMode:
    {
        // Check if the command was queued for a 1W channel. 1W virtual
        // remote profiles may have target node 0, so do not depend solely on
        // node-id lookup or isPaired() here.
        IoHomecontrolChannel *lTargetChAM = channelForQueueEntry(iEntry);

        if (lTargetChAM && lTargetChAM->is1W())
        {
            IoHomecontrolChannel *lProfile = oneWayProfileForChannel(lTargetChAM);
            if (!lProfile || !lProfile->hasOneWayControllerIdentity())
                return false;
            mTxFrame.setSrcNode(lProfile->getOneWayControllerNodeId());
            // 1W ActivateMode (_p0x01_13): origin(1)+acei(1)+main(1)+fp1(1)+fp2(1)+seq(2)+hmac(6) = 13B
            // Note: main is 1 byte (not 2!) in _p0x01_13
            mTxFrame.setDestNode(oneWayDestinationForEntry(iEntry));
            mTxFrame.set1WMode();
            mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END);

            uint16_t lSeqAM = 0;
            if (!nextSequence1W(lProfile, false, lSeqAM)) return false;
            OneWayCommandProfile lProfileTemplate = oneWayCommandProfileForType(iEntry.oneWayBroadcastType);
            lProfileTemplate.acei = iEntry.oneWayAcei ? iEntry.oneWayAcei : lProfileTemplate.acei;
            const uint8_t lActivateFp1 = (iEntry.param2 != 0xFF)
                                             ? static_cast<uint8_t>(iEntry.param2)
                                             : 0x01;
            if (!build1WActivateMode13(mTxFrame, lProfileTemplate, iEntry.param, lActivateFp1, 0x00, lSeqAM))
                return false;

            // HMAC input: cmd(1) + origin+acei+main+fp1+fp2 = 6 bytes
            uint8_t lHmacInAM[6];
            lHmacInAM[0] = static_cast<uint8_t>(mTxFrame.commandId); // 0x01
            memcpy(lHmacInAM + 1, mTxFrame.data, 5);
            if (!createAndTraceHmac1W(lHmacInAM, 6, lSeqAM, lProfile->getOneWayControllerKey(), mTxFrame.hmac))
                return false;
            mTxFrame.hasHmac = true;
            mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
        }
        else
        {
            // 2W ActivateMode (0x01) payload format (from cridp reference):
            // Byte 0: originator (0x01 = user remote)
            // Byte 1: ACEI priority (0x67 = user remote, level 3)
            // Byte 2-3: FP1 main parameter (e.g., 0xD803 = vent, 0xD800 = favorite)
            // Byte 4-5: FP2 secondary parameter (0xD400 = ignore)
            // Byte 6-12: padding/flags
            // Total: 13 bytes

            mTxFrame.data[0] = IOHC_ORIGINATOR_USER;
            mTxFrame.data[1] = IOHC_ACEI_DEFAULT;
            // FP1: param as 16-bit value (high byte in param, low byte in param2 if != 0xFF)
            mTxFrame.data[2] = iEntry.param;
            mTxFrame.data[3] = (iEntry.param2 != 0xFF)
                                   ? static_cast<uint8_t>(iEntry.param2)
                                   : 0x00;
            // FP2: ignore
            mTxFrame.data[4] = (IOHC_PARAMETER_IGNORE >> 8) & 0xFF;
            mTxFrame.data[5] = IOHC_PARAMETER_IGNORE & 0xFF;
            // Remaining bytes: standard padding
            mTxFrame.data[6] = 0x00;
            mTxFrame.data[7] = 0x00;
            mTxFrame.data[8] = 0x00;
            mTxFrame.data[9] = 0x00;
            mTxFrame.data[10] = 0x00;
            mTxFrame.data[11] = 0x00;
            mTxFrame.data[12] = 0x00;
            mTxFrame.dataLen = 13;

            // 2W ActivateMode: authenticated via challenge-response (per nicolas5000)
            mTxFrame.hasHmac = false;
            mAuthResponseSent = false;
        }
        break;
    }

    case IoHomeCommand::NaiaWriteOpen:
    case IoHomeCommand::Unknown46Request:
    case IoHomeCommand::Unknown4ARequest:
        if (!iEntry.objectReadToken || iEntry.objectReadToken != mObjectReadToken || !mObjectRead.active()) return false;
        if (mNaiaObjectWriting) {
            if (!naiaWriteContext(iEntry)) return false;
        } else if (iEntry.command == IoHomeCommand::NaiaWriteOpen ||
                   iEntry.objectReadLength != (iEntry.command == IoHomeCommand::Unknown46Request ? 9 : 3)) {
            return false;
        }
        std::memcpy(mTxFrame.data, iEntry.objectReadData, iEntry.objectReadLength);
        mTxFrame.dataLen = iEntry.objectReadLength;
        mTxFrame.hasHmac = false;
        break;
    case IoHomeCommand::LimitationStatusRequest:
        if (iEntry.limitationEntryRead) {
            if (!ioHomeBuildLimitationEntryRequest(mTxFrame, mOwnNodeId, iEntry.destNodeId, iEntry.param,
                                                   resolveLowPower2W(iEntry.destNodeId))) return false;
            break;
        }
        if(!iEntry.limitationToken||!ioHomeBuildLimitationStatusRequest(mTxFrame,mOwnNodeId,iEntry.destNodeId,
            static_cast<IoHomeLimitationType>(iEntry.param),0,resolveLowPower2W(iEntry.destNodeId)))return false;
        break;
    case IoHomeCommand::PriorityLevelRequest:
        if (iEntry.automationPriorityPoll) {
            auto *channel = channelForQueueEntry(iEntry);
            if (!channel || !channel->automationPriorityPollingEnabled() || channel->isMoving()) return false;
        }
        if(iEntry.param>7)return false;
        mTxFrame.data[0]=iEntry.param;mTxFrame.dataLen=1;mTxFrame.hasHmac=false;break;
    case IoHomeCommand::SensorStatusRequest:
        mTxFrame.dataLen=0;mTxFrame.hasHmac=false;break;
    case IoHomeCommand::SensorSubscribeRequest:
        if(!iEntry.managementRead)return false;
        if(iEntry.sensorSubscriptionBackbone) {
            if(!ioHomeBuildDefaultSensorSubscription(iEntry.sensorSubscriptionBackbone,mTxFrame.data,mTxFrame.dataLen))return false;
        } else {
            if(iEntry.param!=0xFF)return false;
            mTxFrame.data[0]=0xFF;mTxFrame.dataLen=1;
        }
        mTxFrame.hasHmac=false;break;
    case IoHomeCommand::GetName:
    case IoHomeCommand::GetGeneralInfo1:
    case IoHomeCommand::GetGeneralInfo2:
    case IoHomeCommand::GetGeneralInfo3:
        mTxFrame.dataLen = 0;
        mTxFrame.hasHmac = false;
        break;

    case IoHomeCommand::SetName:
        // SetName (0x52) — authenticated via challenge-response (per nicolas5000)
        // Payload: 16 bytes zero-padded name (Latin-1)
        memcpy(mTxFrame.data, iEntry.nameData, IOHC_NAME_MAX_SIZE);
        mTxFrame.dataLen = IOHC_NAME_MAX_SIZE;
        mTxFrame.hasHmac = false;
        mAuthResponseSent = false; // reset auth state for new command
        break;

    case IoHomeCommand::WritePrivate:
    {
        if(iEntry.registerReadToken) {
            if(!atlanticRegisterContextMatches(iEntry)||iEntry.heatingLength<4||iEntry.heatingLength>sizeof(iEntry.heatingData))return false;
            const bool write=mRegisterRead->writingCurrentSample();
            if(iEntry.heatingData[0]!=0x0C||iEntry.heatingData[1]!=(write?0x61:0x60))return false;
            std::memcpy(mTxFrame.data,iEntry.heatingData,iEntry.heatingLength);mTxFrame.dataLen=iEntry.heatingLength;mTxFrame.hasHmac=false;mAuthResponseSent=false;break;
        }
        if(iEntry.heatingToken||iEntry.atlanticToken){
            if(!heatingContextMatches(iEntry)||iEntry.heatingLength<4||iEntry.heatingLength>6)return false;
            std::memcpy(mTxFrame.data,iEntry.heatingData,iEntry.heatingLength);mTxFrame.dataLen=iEntry.heatingLength;
            const auto *heatingChannel=channelForQueueEntry(iEntry);
            if(iEntry.atlanticToken || (heatingChannel&&heatingChannel->getProtocolIdentity().powerSaveMode==IoHomePowerMode::AlwaysAlive))
                mTxFrame.setLowPower(false);
            mTxFrame.hasHmac=false;mAuthResponseSent=false;break;
        }
        return false; // only typed, context-bound heating payloads are authorized
    }

    case IoHomeCommand::SendKey1W:
    {
        IoHomecontrolChannel *lChannel = channelForQueueEntry(iEntry);
        IoHomecontrolChannel *lProfile = lChannel ? oneWayProfileForChannel(lChannel) : oneWayProfileForNode(iEntry.destNodeId);
        if (!lProfile || !lProfile->hasOneWayControllerIdentity())
            return false;
        // 1W key transfer: 1W mode, 20-byte payload
        // Bytes 0-15: serial/wrapped controller key, byte 16: manufacturer,
        // byte 17: controller marker, bytes 18-19: sequence.
        mTxFrame.set1WMode();
        mTxFrame.setFrameOrder(IOHC_CTRL0_ORDER_END); // standalone 1W: START+END (per rspaargaren)

        // Encrypt the key with the transfer key. For 1W key push, the node address
        // is the remote/controller source address, not the actuator address.
        uint8_t lEncKey1W[16];
        uint32_t lRemoteNodeId = lProfile->getOneWayControllerNodeId();
        const uint32_t lDeviceNodeId = iEntry.destNodeId & 0x00FFFFFF;
        if (lRemoteNodeId == 0 || (lDeviceNodeId != 0 && lRemoteNodeId == lDeviceNodeId))
        {
            logInfoP("1W SendKey1W: refusing invalid key IV address remote=0x%06X device=0x%06X",
                     lRemoteNodeId,
                     lDeviceNodeId);
            return false;
        }
        uint8_t lRemoteNodeAddr[3] = {
            static_cast<uint8_t>((lRemoteNodeId >> 16) & 0xFF),
            static_cast<uint8_t>((lRemoteNodeId >> 8) & 0xFF),
            static_cast<uint8_t>(lRemoteNodeId & 0xFF)};
        mTxFrame.setSrcNode(lRemoteNodeId);
        mTxFrame.setDestNode(oneWayDestinationForEntry(iEntry));
        if (!IoHomeCrypto::encrypt1WKey(lProfile->getOneWayControllerKey(), IOHC_TRANSFER_KEY, lRemoteNodeAddr, lEncKey1W))
            return false;
        if (mPairDiagnosticTraceEnabled)
            logInfoP("1w key: remote=0x%06X device=0x%06X ivAddr=remote encrypted-key=redacted",
                     lRemoteNodeId, lDeviceNodeId);
        const uint16_t lSequence = (static_cast<uint16_t>((iEntry.param2 != 0xFF) ? iEntry.param2 : 0x00) << 8) |
                                   static_cast<uint16_t>((iEntry.param3 != 0xFF) ? iEntry.param3 : 0x00);
        if (!build1WSendKey(mTxFrame, lEncKey1W, lProfile->getOneWayControllerManufacturer(), lSequence,
                            lProfile->getOneWayControllerKey(), lProfile->getConfigured1WEnrollmentMac()))
            return false;
        mTx1WRepeatRemaining = IOHC_1W_REPEAT_COUNT;
        break;
    }

    case IoHomeCommand::NodeVerifyRequest:
        // Node/system verification request: empty payload, no HMAC.
        mTxFrame.dataLen = 0;
        mTxFrame.hasHmac = false;
        break;

    case IoHomeCommand::ChallengeRequest:
        if(!iEntry.keyPrimitiveToken || mGetKeyOfNode.authentication!=GetKeyAuthentication::Pending)return false;
        std::memcpy(mTxFrame.data,mGetKeyOfNode.authChallenge,6);mTxFrame.dataLen=6;mTxFrame.hasHmac=false;break;

    case IoHomeCommand::LaunchKeyTransfer:
    {
        // Launch key transfer: 6-byte challenge payload, no HMAC
        uint8_t lChallengeLKT[6];
        if(iEntry.keyPrimitiveToken)std::memcpy(lChallengeLKT,mGetKeyOfNode.challenge,6);
        else IoHomeCrypto::generateChallenge(lChallengeLKT);
        memcpy(mTxFrame.data, lChallengeLKT, 6);
        mTxFrame.dataLen = 6;
        mTxFrame.hasHmac = false;

        // Store challenge for subsequent key exchange
        memcpy(mPairingChallenge, lChallengeLKT, 6);
        break;
    }

    case IoHomeCommand::RemoveController:
    {
        // RemoveController (0x39): 2W authenticated controller removal
        mTxFrame.data[0] = IOHC_ORIGINATOR_USER;
        mTxFrame.data[1] = IOHC_ACEI_DEFAULT;
        mTxFrame.dataLen = 2;
        mTxFrame.hasHmac = false;
        mAuthResponseSent = false;
        break;
    }

    default:
        mTxFrame.dataLen = 0;
        mTxFrame.hasHmac = false;
        break;
    }
    auto *channel=channelForQueueEntry(iEntry);
    mRainExchangeChannel=0xFF;
    if(channel&&!channel->is1W()&&channelIndexFor(channel)<16) {
        mRainExchangeChannel=channelIndexFor(channel);mRainExchangeNode=channel->getNodeId();
        mRainExchangeRevision=channel->productContextRevision();
        std::memcpy(mRainExchangeKey,channel->getEncryptionKey(),16);std::memcpy(mRainExchangeSystemKey,mSystemKey,16);
    }
    if(channel&&!channel->is1W()&&channelIndexFor(channel)<16&&iEntry.command==IoHomeCommand::Execute&&
       !iEntry.twoWayFp&&!iEntry.productActivationLength&&!iEntry.twoWayRawExecute&&iEntry.param<=100) {
        auto &state=bindRainState(channel);state.predictionValid=true;state.prediction=iEntry.param;state.predictionMs=millis();
    }
    return true;
}

IoHomeOneWayMode IoHomeController::linkedOneWayMode(uint8_t channel) const {
    if(channel>=16||!mModule||!mOneWayModes)return IoHomeOneWayMode::None;
    const auto &e=mOneWayModes[channel];
    const auto *sender=mModule->remoteMap().findRemote(e.sender);
    if(!sender||std::memcmp(sender->key,e.senderKey,16)||
       !sampleIdentityMatches(channel,e.node,e.key,e.revision))return IoHomeOneWayMode::None;
    bool linked=false;for(uint8_t i=0;i<sender->linkCount;++i)linked|=sender->linkedDevices[i]==e.node;
    return linked?e.mode:IoHomeOneWayMode::None;
}

void IoHomeController::dispatchRxFrame()
{
    if (!mModule)
        return;

    uint32_t lSrcNode = mRxFrame.getSrcNodeId();
    uint32_t lDestNode = mRxFrame.getDestNodeId();
    // A duplicate direct sensor final must not open another inbound challenge/ACK.
    if(!mInboundVerified&&mRxFrame.commandId==IoHomeCommand::StatusUpdate&&lDestNode==mOwnNodeId&&!(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W))
        for(auto *n=mSolarSensors.get();n;n=n->next.get()){
            const auto &sensor=n->state;const auto &sample=sensor.event==0x2005?sensor.sun:sensor.battery;
            if(solarIdentityMatches(sensor)&&!sensor.pending&&sensor.outcome==2&&sensor.node==lSrcNode&&
               sample.frequency==mLastResponseFreqIdx&&uint32_t(millis()-sample.verifiedMs)<2000U&&
               sensor.lastReplyLength==mRxFrame.dataLen&&!std::memcmp(sensor.lastReply,mRxFrame.data,mRxFrame.dataLen))return;
        }


    if (mState == ControllerState::DiscoveryListening &&
        (mRxFrame.commandId == IoHomeCommand::DiscoverResponse ||
         mRxFrame.commandId == IoHomeCommand::DiscoverSPEResponse ||
         mRxFrame.commandId == IoHomeCommand::DiscoverSensorResponse ||
         mRxFrame.commandId == IoHomeCommand::DiscoverSensorInSystemResponse ||
         (mDiscoveryFamily==IoHomeDiscoveryFamily::PrivateSomfy && mRxFrame.commandId==IoHomeCommand::WritePrivateResponse)))
    {
        enqueueDiscoveryResponse();
        return;
    }

    if (mRxFrame.commandId == IoHomeCommand::Discover2EResponse)
    {
        recordScanFrame(mRxFrame, mRxBuffer, mRxRawLen, mRadio.lastRssi(), mCurrentFreqIdx);
        updateNodeStats(lSrcNode, mRadio.lastRssi(), mRxFrame.commandId);
        logInfoP("Discovery: passive addressed 0x2F response from 0x%06X to 0x%06X freq=%d rssi=%ddBm",
                 lSrcNode, lDestNode, mCurrentFreqIdx, mRadio.lastRssi());
        return;
    }

    const bool foreignSource=lSrcNode!=mOwnNodeId &&
        getAddressClass(lSrcNode)==IoHomeAddressClass::Unicast;
    const IoHomeRemoteEntry *lRemote=foreignSource ? mModule->remoteMap().findRemote(lSrcNode) : nullptr;
    // The value's encoding and trust are unqualified. This report has no
    // movement intent, so it must not feed remote follow-up or actuator state.
    if (IoHomeOneWayInbox::amyTemperatureReport(mRxFrame))
        return;
    const auto modeReport=ioHomeDecodeOneWayMode(mRxFrame);
    if(modeReport.mode!=IoHomeOneWayMode::None) {
        // Recognized layout is never a STOP or movement event, including unknown raw state.
        auto *remote=mModule->remoteMap().findRemote(lSrcNode);
        if(!remote||mPassiveMode||!mTrustRxPosition||modeReport.mode==IoHomeOneWayMode::Unknown)return;
        bool keyPresent=false;for(auto b:remote->key)keyPresent|=b!=0;
        const uint16_t sequence=uint16_t(mRxFrame.data[9])<<8|mRxFrame.data[10];
        uint8_t transcript[10]={uint8_t(IoHomeCommand::Execute)};std::memcpy(transcript+1,mRxFrame.data,9);
        if(!keyPresent||sequence<=remote->sequenceNum||
           !IoHomeCrypto::verifyHmac1W(transcript,sizeof(transcript),sequence,mRxFrame.hmac,remote->key))return;
        if(!mOneWayModes)mOneWayModes.reset(new(std::nothrow) OneWayModeEvidence[16]{});
        if(!mOneWayModes)return;
        remote->sequenceNum=sequence;
        for(uint8_t link=0;link<remote->linkCount;++link) {
            auto *channel=channelForNode(remote->linkedDevices[link]);const uint8_t index=channelIndexFor(channel);
            if(!channel||index>=16||!channel->isPaired()||!channel->allowsActuatorControls())continue;
            auto &e=mOneWayModes[index];e.mode=modeReport.mode;e.node=channel->getNodeId();
            e.revision=channel->productContextRevision();e.sender=lSrcNode;
            std::memcpy(e.key,channel->getEncryptionKey(),16);std::memcpy(e.senderKey,remote->key,16);
        }
        return;
    }

    const auto isDimmer = [](const IoHomecontrolChannel &channel) {
        const auto *profile = channel.getEffectiveProfileDescriptor();
        return profile && (profile->capabilityFlags & IoHomeCapabilityLight) &&
               !(profile->capabilityFlags & IoHomeCapabilityBinaryOnly);
    };
    const auto isExteriorBlind = [](const IoHomecontrolChannel &channel) {
        const auto *profile = channel.getEffectiveProfileDescriptor();
        return profile && profile->profile == (0x0440 >> 6) && profile->subProfile == 0;
    };
    const int16_t wheelStep = IoHomeOneWayInbox::lightWheelStep(mRxFrame);
    const auto blindAction = IoHomeOneWayInbox::exteriorBlindAction(mRxFrame);
    using BlindAction = IoHomeOneWayInbox::ExteriorBlindAction;
    const bool exteriorBlindFrame = blindAction != BlindAction::None;
    const bool needsLinkedProof = wheelStep || exteriorBlindFrame || IoHomeOneWayInbox::veluxPrivateOpen(mRxFrame);
    bool linkedProof = false;
    const bool ordinaryExecute = mRxFrame.commandId == IoHomeCommand::Execute &&
                                 mRxFrame.dataLen >= 8 && mRxFrame.dataLen <= 10;
    if(lRemote&&(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)&&mRxFrame.hasHmac&&
       (ordinaryExecute||needsLinkedProof)&&!mPassiveMode) {
        const uint8_t count=mRxFrame.dataLen-2;uint8_t transcript[11]={uint8_t(mRxFrame.commandId)};
        std::memcpy(transcript+1,mRxFrame.data,count);const uint16_t sequence=uint16_t(mRxFrame.data[count])<<8|mRxFrame.data[count+1];
        bool key=false;for(auto b:lRemote->key)key|=b!=0;
        if(key&&sequence>lRemote->sequenceNum&&IoHomeCrypto::verifyHmac1W(transcript,count+1,sequence,mRxFrame.hmac,lRemote->key)) {
            mModule->remoteMap().findRemote(lSrcNode)->sequenceNum=sequence;
            linkedProof = true;
            if (wheelStep)
                logDebugP("Linked light wheel node=%06X detents=%d", lSrcNode, int(wheelStep));
            for(uint8_t link=0;link<lRemote->linkCount;++link)
                if(auto *ch=channelForNode(lRemote->linkedDevices[link]))
                    if(ch->is1W() && (!wheelStep || isDimmer(*ch)) &&
                       (!exteriorBlindFrame || isExteriorBlind(*ch) || ch->oneWayExteriorTiltEnabled()))
                        ch->onLinkedOneWayPress();
        }
    }
    if (needsLinkedProof && !linkedProof)
        return;
    const auto kind = needsLinkedProof ? IoHomeForeignKind::Write : ioHomeForeignKind(mRxFrame);
    const bool oneWay = (mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W) != 0;
    const bool plainStop = kind == IoHomeForeignKind::Write && mRxFrame.commandId == IoHomeCommand::Execute &&
        mRxFrame.dataLen == (oneWay ? 8 : 6) && mRxFrame.data[2] == 0xD2 && mRxFrame.data[3] == 0;
    const bool remoteStop = (plainStop || blindAction == BlindAction::Stop) && (!oneWay || linkedProof);
    auto count=[](uint32_t &value){if(value!=UINT32_MAX)++value;};
    if (foreignSource && lDestNode!=mOwnNodeId) {
        mForeignPollCounters.source=lSrcNode; mForeignPollCounters.destination=lDestNode;
        mForeignPollCounters.command=uint8_t(mRxFrame.commandId);
        mForeignPollCounters.decision=IoHomeFollowUpDecision::Ignored;
        if (kind==IoHomeForeignKind::Read) count(mForeignPollCounters.readIgnored);
        else if (kind==IoHomeForeignKind::Reply) count(mForeignPollCounters.replyIgnored);
        else if (kind==IoHomeForeignKind::Unknown) count(mForeignPollCounters.unknownIgnored);
    }
    const auto schedule=[&](uint32_t node,bool linked) -> bool {
        auto *channel=channelForNode(node);
        if (!channel || !channel->isPaired() || channel->is1W()) return false;
        if (wheelStep && !isDimmer(*channel)) return false;
        if (exteriorBlindFrame && !isExteriorBlind(*channel)) return false;
        const uint8_t index=channelIndexFor(channel);
        if (index>=16) return false;
        // Ignore order/copy bits: repeated copies of one action are observations
        // of one write. Bounded per-channel cache uses wrap-safe elapsed time.
        uint32_t fingerprint=2166136261U;
        auto hash=[&](uint8_t b){fingerprint=(fingerprint^b)*16777619U;};
        for (uint8_t b:mRxFrame.srcNode) hash(b);
        for (uint8_t b:mRxFrame.destNode) hash(b);
        for (uint8_t i=0;i<mRxFrame.dataLen;++i) hash(mRxFrame.data[i]);
        auto &last=mForeignPollObservations[index];
        const uint32_t now=millis();
        const bool duplicate=last.valid && last.fingerprint==fingerprint && uint32_t(now-last.timeMs)<2000U;
        const uint32_t age=(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)?uint32_t(now-mLastRxReadMs):0;
        const uint32_t delay = age < 2000U ? 2000U - age : 1U;
        const auto decision = duplicate ? IoHomeFollowUpDecision::Coalesced :
            remoteStop ? channel->scheduleRemoteStopPoll(delay) : channel->scheduleStatusPoll(delay, true);
        if (!duplicate) last={fingerprint,now,true};
        mForeignPollCounters.decision=decision;
        if (decision==IoHomeFollowUpDecision::Scheduled) {
            count(mForeignPollCounters.scheduled);
            if (linked) count(mForeignPollCounters.linked);
            logDebugP("IOHC_FOREIGN decision=schedule_write node=%06X foreign_src=%06X cmd=%02X epoch=%lu",
                node,lSrcNode,uint8_t(mRxFrame.commandId),(unsigned long)channel->statusPollEpoch());
        } else if (decision==IoHomeFollowUpDecision::Coalesced) {
            count(mForeignPollCounters.coalesced); count(mForeignPollCounters.backoffPreserved);
        }
        return decision!=IoHomeFollowUpDecision::Ignored;
    };
    // A paired actuator is not a remote action originator. A 2W action must
    // target its actual paired destination; only mapped 1W group actions fan out.
    auto *sourceChannel=channelForNode(lSrcNode);
    if (foreignSource && kind==IoHomeForeignKind::Write &&
        !(sourceChannel && sourceChannel->isPaired())) {
        if (getAddressClass(lDestNode)==IoHomeAddressClass::Unicast) {
            // Opt-in linked catch-up also applies to a directed 1W press. A
            // random nearby remote cannot open the configured group's burst.
            bool mapped=false;
            if((mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)&&lRemote)
                for(uint8_t i=0;i<lRemote->linkCount;++i)mapped=mapped||lRemote->linkedDevices[i]==lDestNode;
            auto *destination=channelForNode(lDestNode);
            if(!remoteStop&&mapped&&destination&&destination->isPaired()&&!destination->is1W()&&destination->allowsActuatorControls()&&
               settleRemoteActivity(lSrcNode))return;
            if ((!remoteStop || !oneWay || mapped) && schedule(lDestNode,false)) return;
        } else if ((mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W) && lRemote &&
                   (lDestNode & 0x3FU)==0x3FU && lDestNode<=0xFFFFU) {
            if(!remoteStop && !wheelStep && !exteriorBlindFrame && settleRemoteActivity(lSrcNode)){
                // Explicit groups must not swallow ordinary follow-up for other links.
                for(uint8_t link=0;link<lRemote->linkCount;++link){bool covered=false;
                    for(uint8_t group=0;group<4;++group)for(uint8_t member=0;member<16;++member)
                        if(mRemoteSettling[group].mask&(1U<<member))covered=covered||mRemoteSettling[group].members[member].node==lRemote->linkedDevices[link];
                    if(!covered)schedule(lRemote->linkedDevices[link],true);
                }
                return;
            }
            bool scheduled=false;
            for (uint8_t i=0;i<lRemote->linkCount;++i)
                scheduled=schedule(lRemote->linkedDevices[i],true)||scheduled;
            if (scheduled) return;
        }
    }

    // Find the channel that matches this source node
    for (uint8_t i = 0; i < IOHC_ChannelCount; i++)
    {
        IoHomecontrolChannel *lCh = mModule->getChannel(i);
        if (lCh && lCh->isPaired() && lCh->getNodeId() == lSrcNode)
        {
            if (mCorrelatedStatusReply && mCurrentCmd.ownedStatusPoll &&
                i!=mCurrentCmd.sourceChannelIndex) continue;
            if (!mPassiveMode && mRxFrame.commandId==IoHomeCommand::StatusUpdate && !mInboundVerified)
            {
                if(mCurrentCmd.active || mState!=ControllerState::Idle || lCh->is1W() ||
                    (mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W) || lDestNode!=mOwnNodeId ||
                    (mRxFrame.dataLen<11&&ioHomeStatusUpdateKind(mRxFrame)!=IoHomeStatusUpdateKind::DeviceEvent) ||
                    getAddressClass(lSrcNode)!=IoHomeAddressClass::Unicast)
                    return;
                mPendingAuthFrame=mRxFrame;mAuthSrcNodeId=lSrcNode;mAuthChannelIdx=i;
                mInboundFrequency=mLastResponseFreqIdx;
                mInboundReceivedMs=mLastRxReadMs;
                ++mTwoWaySessionId;
                IoHomeCrypto::generateChallenge(mAuthChallenge);
                mInboundActive=true;mInboundVerified=false;
                mState=ControllerState::AuthSendChallenge;
                qualifyImmediateReply(IoHomeReplyRole::InboundChallenge,mState,IoHomeCommand::ChallengeRequest);
                return;
            }
            if(mInboundVerified && (!inboundStatusContextValid() || i!=mAuthChannelIdx))continue;

            // Point 1 — destination filter: a frame that is not addressed to us
            // cannot be a reply to a 2W challenge we issued. The peer's own 1W
            // Discover/Execute frames are broadcast to group addresses (e.g.
            // 0x0000BF / 0x00037F / 0x00003F), so silently ignore foreign-target
            // authenticated traffic instead of running it through the challenge
            // path and emitting a misleading "rejected" log. Non-authenticated
            // broadcasts still fall through to the command switch below.
            if (mRxFrame.hasHmac && lDestNode != mOwnNodeId)
                break;

            // Point 2 — 1W is one-way and has no challenge-response: a 1W channel's
            // frames are self-authenticated via their embedded sequence number, not
            // via a controller-issued challenge. Never apply the 2W challenge/HMAC
            // gate to a 1W channel; only 2W frames addressed to us reach this block.
            bool lVerifiedReplyMac=false;
            // Verify HMAC on authenticated frames before trusting data.
            if (mRxFrame.hasHmac && !lCh->is1W())
            {
                // Check that we have a pending challenge (not all zeros)
                // All-zero challenge means no command was sent — reject as potential replay
                const uint8_t *lChallenge = lCh->getLastChallenge();
                bool lHasPendingChallenge = false;
                for (int j = 0; j < 6; j++)
                {
                    if (lChallenge[j] != 0)
                    {
                        lHasPendingChallenge = true;
                        break;
                    }
                }

                if (!lHasPendingChallenge)
                {
                    logInfoP("HMAC frame rejected: no pending challenge for node 0x%06X (cmd=%s/0x%02X dst=0x%06X)",
                             lSrcNode, commandName(mRxFrame.commandId),
                             static_cast<unsigned>(mRxFrame.commandId), lDestNode);
                    break;
                }

                uint8_t lHmacInput[1 + IOHC_FRAME_MAX_DATA] = {0};
                const size_t lHmacInputLen = buildHmacInput(mRxFrame, lHmacInput, sizeof(lHmacInput));
                if (lHmacInputLen == 0 ||
                    !IoHomeCrypto::verifyHmac(lHmacInput, lHmacInputLen,
                                              mRxFrame.hmac, lChallenge, lCh->getEncryptionKey()))
                {
                    logInfoP("HMAC verification failed for node 0x%06X", lSrcNode);
                    break;
                }

                lVerifiedReplyMac=true;
                // Clear challenge after successful verification to prevent replay
                static const uint8_t sZeroChallenge[6] = {};
                lCh->setLastChallenge(sZeroChallenge);
            }

            // Trace owned-node traffic without inferring event IDs/subtypes from
            // arbitrary bytes. This does not authenticate or publish a scalar.
            if(mDynamicEventTrace&&lDestNode==mOwnNodeId) {
                const bool dynamicObject=mDynamicSequenceChannel<16&&mCurrentCmd.objectReadToken&&
                    mCurrentCmd.objectReadToken==mDynamicSequenceToken&&objectReadIdentityValid();
                logInfoP("Dynamic trace node=%06X cmd=%02X len=%u raw=%s rssi=%d CH=%u timestamp=%lu macVerified=%u event/subtype/scalar=UNKNOWN",
                    lSrcNode,unsigned(mRxFrame.commandId),unsigned(mRxFrame.dataLen),
                    ioHomeDynamicTracePayload(mRxFrame.commandId,mRxFrame.data,mRxFrame.dataLen,dynamicObject).c_str(),mRadio.lastRssi(),unsigned(mCurrentFreqIdx),
                    static_cast<unsigned long>(millis()),lVerifiedReplyMac);
            }
            if(mCurrentCmd.active&&mCurrentCmd.statusMpFpProbe&&statusProbeContextMatches(mCurrentCmd)&&(mCorrelatedStatusReply||mRxFrame.commandId==IoHomeCommand::ErrorResponse)&&mRxFrame.commandId!=IoHomeCommand::StatusUpdate&&mCurrentCmd.destNodeId==lSrcNode&&
               lDestNode==mOwnNodeId) {
                logInfoP("status_mp_fp reply cmd=%02X raw=%s rssi=%d CH=%u frequency=%lu timestamp=%lu",
                    unsigned(mRxFrame.commandId),hexDump(mRxFrame.data,mRxFrame.dataLen).c_str(),mRadio.lastRssi(),
                    unsigned(mCurrentFreqIdx),static_cast<unsigned long>(IOHC_FREQUENCIES[mCurrentFreqIdx]),static_cast<unsigned long>(millis()));
                if(mStatusProbeInterpretation==StatusProbeInterpretation::SmlExecution) {
                    const auto observation=IoHomeSmlExecution::decode(mRxFrame,lCh->getProtocolIdentity(),lSrcNode,mOwnNodeId,
                        mCurrentCmd.statusFpHigh==0&&mLastResponseFreqIdx==mCurrentCmd.twoWayTxFreqIdx);
                    logInfoP("sml_execution observation=%s layout_valid=%u authenticated=0 position_published=0 movement_published=0",
                        IoHomeSmlExecution::name(observation.state),observation.valid);
                }
                if(mStatusProbeInterpretation==StatusProbeInterpretation::AdelisPreset) {
                    const auto preset=IoHomeAdelis::observedPreset(mRxFrame,qualifiedHeatingName(lCh,IoHomeAdelis::HeatingModel::Adelis),
                        mCurrentCmd.statusFpHigh==0&&mLastResponseFreqIdx==mCurrentCmd.twoWayTxFreqIdx);
                    logInfoP("adelis_preset_observation=%s program_active=unverified effective_target=unknown knx_publish=0",IoHomeAdelis::presetName(preset));
                }
                if (mStatusProbeInterpretation == StatusProbeInterpretation::CalypsoSplit200L) {
                    uint16_t raw = 0;
                    uint8_t target = 0;
                    const bool matches = IoHomeDhwCodec::statusTarget(mRxFrame, raw) &&
                        IoHomeDhwCodec::splitManualTarget(raw, true, target);
                    if (matches)
                        logInfoP("Calypso Split 200 L: raw matches manual target %u C; mode unverified", unsigned(target));
                    else
                        logInfoP("Calypso Split 200 L: no known manual target in reply");
                }
                if (mStatusProbeInterpretation == StatusProbeInterpretation::ExplorerV4) {
                    const auto status = IoHomeDhwCodec::explorerStatus(mRxFrame);
#ifndef TEST_NATIVE
                    using Model = IoHomeDiagnosticStatus::Model;
                    using Signal = IoHomeDiagnosticStatus::Signal;
                    if (status.targetKnown)
                        lCh->publishDiagnosticStatus(Model::ExplorerV4, Signal::TargetTenths, status.targetTenths);
                    if (status.boostKnown)
                        lCh->publishDiagnosticStatus(Model::ExplorerV4, Signal::Boost, status.boost);
#endif
                    logInfoP("explorer_v4 layout_valid=%u target_known=%u target_tenths_C=%u boost_known=%u boost=%u",
                             status.valid, status.targetKnown, status.targetTenths, status.boostKnown, status.boost);
                }
                break; // raw only: no position, product cache, originator, rain or KNX changes
            }
            if(mRxFrame.commandId==IoHomeCommand::ErrorResponse&&mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Private&&
               (mCurrentCmd.param==6||mCurrentCmd.param==9)&&mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&managementIdentityMatches(mCurrentCmd))
                { observeBatteryDiagnostic(mCurrentCmd,IoHomeBatteryDiagnostic::State::ReplyReceived);
                  lCh->onBatteryPrivate(mCurrentCmd.param,mRxFrame,mRadio.lastRssi(),mCurrentFreqIdx,uint32_t(micros()-mExchangeRequestTxEndUs)); }
            if(mRxFrame.commandId==IoHomeCommand::ErrorResponse&&mRxFrame.dataLen&&mCurrentCmd.active&&
               mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&managementIdentityMatches(mCurrentCmd)&&
               ((mCurrentCmd.managementRead&&managementIdentityMatches(mCurrentCmd))||
                sampleIdentityMatches(mCurrentCmd.sourceChannelIndex,lSrcNode,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision)||
                (mRainExchangeChannel==channelIndexFor(lCh)&&sampleIdentityMatches(mRainExchangeChannel,mRainExchangeNode,mRainExchangeKey,mRainExchangeRevision))))
                lCh->onBatteryError(mRxFrame.data[0],uint8_t(mRxFrame.commandId));
            // Dispatch based on command type
            switch (mRxFrame.commandId)
            {
            case IoHomeCommand::StatusUpdate:
            {
                // Keep 0x71 battery candidates raw until its execute-status
                // placement is independently tied to the native status field.
                if(mTrustRxPosition&&lDestNode==mOwnNodeId)lCh->onBatteryEventRaw(mRxFrame);
                const bool lPositionEvent = ioHomeStatusUpdateKind(mRxFrame) == IoHomeStatusUpdateKind::Position;
                // Raw events never borrow position trust or an outbound exchange:
                // require the existing saved-frame inbound challenge proof.
                if(mTrustRxPosition&&mInboundVerified&&inboundStatusContextValid()&&lDestNode==mOwnNodeId&&
                   ioHomeStatusUpdateKind(mRxFrame)==IoHomeStatusUpdateKind::DeviceEvent)
                    if(lCh->onAuthenticatedDeviceEvent(mRxFrame,mInboundFrequency,mInboundReceivedMs,millis()))
                        logDebugP("Device event authenticated src=%06X event=%04X payloadLen=%u",lSrcNode,
                            unsigned(lCh->lastDeviceEvent().eventId),unsigned(mRxFrame.dataLen));
                // Position event 0x100A only; other events have opaque bodies.
                //   data[0]:    flags (bit 0 = stopped)
                //   data[1]:    flags (bit 7 = status-expected: device will auto-send updates)
                //   data[5:6]:  target position (16-bit BE)
                //   data[7:8]:  current position (16-bit BE)
                //   data[10]:   estimate / timer
                //   data[14]:   command originator when this optional field is present
                //   Position encoding: raw * 100 / IOHC_POSITION_MAX (0xC800)
                //   Minimum 11 bytes for full status
                if (mTrustRxPosition && lPositionEvent)
                {
                    const bool lStopped = (mRxFrame.data[0] & 0x01) != 0;
                    recordTwoWayTrace("status_received", mRxFrame, mRxRawLen);
                    observeRainStatus(lCh);
                    if(mInboundVerified) {
                        observeStatusAttribution(mRxFrame,IoHomeStatusAttribution::Source::Inbound71Authenticated,true);
                        recordTwoWayTrace("status_inbound_authenticated",mRxFrame,mRxRawLen);
                    }
                    dispatchPositionStatus(lCh, mRxFrame.data, mRxFrame.dataLen, lStopped, 5, 7,mInboundVerified);
                }
                // Status-expected flag: device will auto-send StatusUpdate
                if (mTrustRxPosition && lPositionEvent && (mRxFrame.data[1] & 0x80))
                    lCh->onStatusExpected();
                uint8_t lOriginator = 0;
                if (decodeStatusUpdateOriginator(mRxFrame, lOriginator))
                    logDebugP("StatusUpdate: originator=0x%02X (%s)",
                              static_cast<unsigned>(lOriginator),
                              commandOriginatorName(lOriginator));
                // Send StatusUpdateResponse ACK for unsolicited StatusUpdate
                // Only if addressed directly to us (not broadcast)
                {
                    uint32_t lDestNode = mRxFrame.getDestNodeId();
                    if (lDestNode == mOwnNodeId)
                        sendStatusUpdateResponse(lSrcNode);
                }
                break;
            }
            case IoHomeCommand::Execute: // response to execute
            {
                // Immediate Execute replies can contain the pre-command
                // position and target. They close/authenticate the exchange,
                // but the optimistic target remains in place until the next
                // independent StatusUpdate or PrivateResponse verifies state.
                break;
            }
            case IoHomeCommand::PrivateResponse:
            {
                if(mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Private&&(mCurrentCmd.param==6||mCurrentCmd.param==9)) {
                    if(mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&managementIdentityMatches(mCurrentCmd))
                        { observeBatteryDiagnostic(mCurrentCmd,IoHomeBatteryDiagnostic::State::ReplyReceived);
                  lCh->onBatteryPrivate(mCurrentCmd.param,mRxFrame,mRadio.lastRssi(),mCurrentFreqIdx,uint32_t(micros()-mExchangeRequestTxEndUs)); }
                    break; // raw battery probes never enter position/product/percentage publication
                }
                if(mCurrentCmd.mpFpRead) {
                    if(mCurrentCmd.mpFpReadMode!=3) {
                        if(mCurrentCmd.active&&mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&
                           managementIdentityMatches(mCurrentCmd)&&mRxFrame.dataLen>=5) {
                            const uint8_t index=mCurrentCmd.mpFpReadMode==6?17:mCurrentCmd.mpFpReadMode==7?18:19;
                            lCh->productRuntime().observe(lSrcNode,index,readU16BE(mRxFrame.data,2),mCurrentCmd.observationGeneration,millis(),
                                lVerifiedReplyMac?IoHomeProductRuntime::Trust::Authenticated:IoHomeProductRuntime::Trust::Correlated);
                        }
                        break;
                    }
                    IoHomeMpFpReply reply;
                    if(mCurrentCmd.active&&mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&
                       managementIdentityMatches(mCurrentCmd)&&ioHomeDecodeMpFpReply(mRxFrame.data,mRxFrame.dataLen,reply)&&
                       ((reply.present&mCurrentCmd.mpFpReadSelected)==mCurrentCmd.mpFpReadSelected)) {
                        lCh->productRuntime().observeReply(lSrcNode,reply,mCurrentCmd.observationGeneration,millis(),
                            lVerifiedReplyMac?IoHomeProductRuntime::Trust::Authenticated:IoHomeProductRuntime::Trust::Correlated);
                        lCh->onProfileParameterFeedback(0,reply.current);
                        for(uint8_t index=1;index<=16;++index)
                            if(reply.present&(uint16_t(1)<<(index-1))) lCh->onProfileParameterFeedback(index,reply.values[index-1]);
                    }
                    break; // standard product reads never enter legacy position publication
                }
#ifndef TEST_NATIVE
                if(mRxFrame.dataLen>=8&&mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Private&&mCurrentCmd.destNodeId==lSrcNode)
                    lCh->productRuntime().observe(lSrcNode,0,readU16BE(mRxFrame.data,4),
                        mCurrentCmd.observationGeneration,millis(),IoHomeProductRuntime::Trust::Correlated);
#endif
                if (mCurrentCmd.diagnosticFpRead)
                {
                    const std::string lRawPayload = hexDump(mRxFrame.data, mRxFrame.dataLen);
                    DiagnosticFpSample lSample;
                    lSample.valid = true;
                    lSample.ioAddress = lSrcNode;
                    lSample.fpIndex = mCurrentCmd.diagnosticFpReadIndex;
                    lSample.fpi1 = mCurrentCmd.param2;
                    lSample.fpi2 = 0; // captured native selector has FPI1 only
                    lSample.payloadLength = mRxFrame.dataLen;
                    const IoHomeProtocolIdentity &lIdentity = lCh->getProtocolIdentity();
                    if (lIdentity.valid)
                    {
                        lSample.packedProfile = encodeNodeTypeSubType(
                            lIdentity.profile, lIdentity.subProfile);
                        lSample.manufacturerId = lIdentity.manufacturerId;
                    }
                    if (mRxFrame.dataLen >= 15)
                    {
                        lSample.raw = readU16BE(mRxFrame.data, 13);
#ifndef TEST_NATIVE
                        if(mCurrentCmd.active&&mCurrentCmd.destNodeId==lSrcNode) lCh->productRuntime().observe(lSrcNode,lSample.fpIndex,lSample.raw,
                            mCurrentCmd.observationGeneration,millis(),IoHomeProductRuntime::Trust::Correlated);
#endif
                        lSample.kind = ioHomeClassifyRawParameterValue(
                            lSample.raw, lSample.packedProfile, lSample.fpIndex);
                    }
                    mLastDiagnosticFpSample = lSample;
                    logInfoP("FP diagnostic node=0x%06X profile=0x%04X manufacturer=0x%02X FP=%u FPI1=0x%02X FPI2=0x%02X len=%u raw=%s0x%04X kind=%s payload=%s",
                             static_cast<unsigned>(lSample.ioAddress),
                             static_cast<unsigned>(lSample.packedProfile),
                             static_cast<unsigned>(lSample.manufacturerId),
                             static_cast<unsigned>(lSample.fpIndex),
                             static_cast<unsigned>(lSample.fpi1),
                             static_cast<unsigned>(lSample.fpi2),
                             static_cast<unsigned>(lSample.payloadLength),
                             mRxFrame.dataLen >= 15 ? "" : "unavailable/",
                             static_cast<unsigned>(lSample.raw),
                             ioHomeRawParameterValueKindName(lSample.kind),
                             lRawPayload.c_str());
                    if (lSample.fpIndex == 1 && lIdentity.valid && mRxFrame.dataLen >= 15)
                    {
                        IoHomeWindowSecurityMode lMode;
                        if (ioHomeDecodeWindowSecurityMode(ioHomeProfileDescriptor(lIdentity), lSample.raw, lMode))
                            logInfoP("FP1 window-lock security mode: %s (OVPd read semantic)",
                                     ioHomeWindowSecurityModeName(lMode));
                    }
                    break; // diagnostic reads never publish KOs
                }
                // PR #157 proves current position in the short pergola STOP ACK.
                // Other short EXECUTE fields remain opaque; require the exact
                // profile and a correlated, identity-bound STOP transaction.
                const auto *lAckProfile=lCh->getEffectiveProfileDescriptor();
                if(mSawChallenge&&mAuthResponseSent&&mRxFrame.dataLen==6&&mRxFrame.data[0]==5&&mRxFrame.data[1]==0&&
                   lAckProfile&&lAckProfile->profile==0x1D&&lAckProfile->subProfile==0&&
                   mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Execute&&mCurrentCmd.param==0xD2&&
                   mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&
                   sampleIdentityMatches(mCurrentCmd.sourceChannelIndex,lSrcNode,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision)) {
                    const uint8_t lStopStatus[]={0xD2,0,mRxFrame.data[2],mRxFrame.data[3]};
                    dispatchPositionStatus(lCh,lStopStatus,sizeof(lStopStatus),true,0,2);
                }
                if (!mTrustRxPosition || !mCorrelatedStatusReply) {
                    logDebugP("remaining_time source=unsupported layout_available=0 remainingTimeKnown=0");
                    break;
                }
                // PrivateResponse (0x04) layout per reference:
                //   data[0]:    flags (bit 0 = stopped)
                //   data[1]:    flags (bit 7 = status-expected)
                //   data[2:3]:  target position (16-bit BE)
                //   data[4:5]:  current position (16-bit BE)
                //   data[6:7]: remaining seconds, only qualified native main-info status polls
                //   Minimum 8 bytes for full position+estimate payload
                // Freeze ownership before STOPPED feedback clears the channel epoch.
                const bool lRemainingPoll=mTrustRxPosition && mCorrelatedStatusReply &&
                    mCurrentCmd.active && mCurrentCmd.ownedStatusPoll &&
                    mCurrentCmd.command==IoHomeCommand::Private && mCurrentCmd.param==3 &&
                    mCurrentCmd.param2==0xFF && mCurrentCmd.param3==0xFF &&
                    mCurrentCmd.destNodeId==lSrcNode && lDestNode==mOwnNodeId &&
                    mCurrentCmd.sourceChannelIndex==i &&
                    mCurrentCmd.statusPollEpoch==lCh->statusPollEpoch() &&
                    sampleIdentityMatches(i,lSrcNode,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision);
                observeStatusAttribution(mRxFrame,IoHomeStatusAttribution::Source::LocalCorrelated,lRemainingPoll);
                recordTwoWayTrace("status_local_correlated",mRxFrame,mRxRawLen);
                bool lMeasuredStatus=false;
                if (mTrustRxPosition && mRxFrame.dataLen >= 8)
                {
                    const bool lStopped = IoHomeExecutionState::stopped(mRxFrame.data[0],lCh->getProtocolIdentity());
                    observeRainStatus(lCh);
                    if(mCurrentCmd.active&&mCurrentCmd.command==IoHomeCommand::Private&&mCurrentCmd.param==3&&
                       mCurrentCmd.param2==0xFF&&mCurrentCmd.param3==0xFF&&mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&
                       sampleIdentityMatches(mCurrentCmd.sourceChannelIndex,lSrcNode,mCurrentCmd.managementKey,mCurrentCmd.productContextRevision))
                        lCh->onBatteryStatus(mRxFrame.data[1],0x04);
                    lMeasuredStatus=dispatchPositionStatus(lCh, mRxFrame.data, mRxFrame.dataLen, lStopped, 2, 4,lRemainingPoll);
                }
                // Status-expected flag
                if (mRxFrame.dataLen >= 2 && !(mRxFrame.data[0]&1) && (mRxFrame.data[1] & 0x80))
                    lCh->onStatusExpected();
                // A length match alone cannot qualify EXECUTE ACKs, tilt/FP probes,
                // unsolicited updates or another channel's private transaction.
                const auto lRemaining=lRemainingPoll?IoHomeRemainingTime::decode(mRxFrame.data,mRxFrame.dataLen):IoHomeRemainingTime{};
                logDebugP("remaining_time node=%06X source=%s layout_available=%u rawRemainingTime=%u remainingTimeKnown=%u kind=%u",
                    lSrcNode,lRemainingPoll?"correlated_0x03_status_poll":"unsupported",lRemaining.kind!=IoHomeRemainingTime::Kind::Unavailable,
                    lRemaining.raw,lRemaining.known(),unsigned(lRemaining.kind));
                if(lRemainingPoll && lMeasuredStatus && mCurrentCmd.trackedStatusPoll && mRxFrame.dataLen>=8)
                    lCh->onEstimate(lRemaining.raw,IoHomeExecutionState::decode(mRxFrame.data[0],lCh->getProtocolIdentity()));
                // Execute-status bits 6:5 describe battery class, not RF power
                // class. Discovery MIB / explicit configuration owns power mode.
                uint8_t lPrivateFpIndex = 3;
                if (mCurrentCmd.command == IoHomeCommand::Private &&
                    mCurrentCmd.param == 0x03 && mCurrentCmd.param3 == 0x01)
                {
                    switch (mCurrentCmd.param2)
                    {
                    case 0x80: lPrivateFpIndex = 1; break;
                    case 0x40: lPrivateFpIndex = 2; break;
                    case 0x20: lPrivateFpIndex = 3; break;
                    default: lPrivateFpIndex = 0; break;
                    }
                }
                applyPrivateFpInfo(lCh, mRxFrame.data, mRxFrame.dataLen,
                                   lPrivateFpIndex);
                break;
            }
            case IoHomeCommand::GetNameResponse:
            {
                const bool lChanged = ioHomePersistableEnrichmentChanged(
                    lCh->getProductIdentityEvidence(), mRxFrame.commandId,
                    mRxFrame.data, mRxFrame.dataLen);
                lCh->onPostPairEnrichmentResponse(
                    mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
                if (lChanged)
                    openknx.flash.save();
                break;
            }
            case IoHomeCommand::SetNameResponse:
            {
                // Device confirmed SetName — no payload to process
                break;
            }
            case IoHomeCommand::GetGeneralInfo1Response:
            {
                // GI1 is vendor/model information. Captures contain ASCII-like
                // signatures here, not the discovery type/manufacturer layout.
                const bool lChanged = ioHomePersistableEnrichmentChanged(
                    lCh->getProductIdentityEvidence(), mRxFrame.commandId,
                    mRxFrame.data, mRxFrame.dataLen);
                lCh->onPostPairEnrichmentResponse(
                    mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
                if (lChanged)
                    openknx.flash.save();
                break;
            }
            case IoHomeCommand::GetGeneralInfo2Response:
            {
                // GI2 confirms profile/subProfile at bytes 10..11. The channel keeps
                // this secondary result beside, never over, the primary 0x29.
                const bool lChanged = ioHomePersistableEnrichmentChanged(
                    lCh->getProductIdentityEvidence(), mRxFrame.commandId,
                    mRxFrame.data, mRxFrame.dataLen);
                lCh->onPostPairEnrichmentResponse(
                    mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
                if (lChanged)
                    openknx.flash.save();
                applyGeneralInfo2TiltInfo(lCh, mRxFrame.data, mRxFrame.dataLen);
                break;
            }
            case IoHomeCommand::GetGeneralInfo3Response:
            {
                lCh->onPostPairEnrichmentResponse(
                    mRxFrame.commandId, mRxFrame.data, mRxFrame.dataLen);
                // GI3 semantics are not capture-confirmed. Preserve the raw
                // payload only; never feed its bytes into production state.
                break;
            }
            // --- Unused commands (documented for protocol completeness) ---
            case IoHomeCommand::PriorityLevelResponse:
            {
                if(!mCurrentCmd.active||mCurrentCmd.command!=IoHomeCommand::PriorityLevelRequest||mCurrentCmd.destNodeId!=lSrcNode||lDestNode!=mOwnNodeId)break;
                const uint8_t c=channelIndexFor(lCh);IoHomePriorityState state;
                if(c<16&&managementIdentityMatches(mCurrentCmd)&&ioHomeDecodePriority(mRxFrame.data,mRxFrame.dataLen,mCurrentCmd.param,state)) {
                    auto &sample=mPrioritySamples[c][state.priority];sample={true,state.refreshEnabled&&!mCurrentCmd.automationPriorityPoll,lSrcNode,static_cast<uint32_t>(millis()),state};
                    sample.contextRevision=mCurrentCmd.productContextRevision;std::memcpy(sample.key,mCurrentCmd.managementKey,16);
                }
                break;
            }
            case IoHomeCommand::SensorStatusResponse:
            {
                if(!mCurrentCmd.active||mCurrentCmd.command!=IoHomeCommand::SensorStatusRequest||mCurrentCmd.destNodeId!=lSrcNode||lDestNode!=mOwnNodeId)break;
                const uint8_t c=channelIndexFor(lCh);IoHomeSensorStatus state;
                if(c<16&&managementIdentityMatches(mCurrentCmd)&&ioHomeDecodeSensorStatus(mRxFrame.data,mRxFrame.dataLen,state)) {
                    auto &sample=mSensorSamples[c];sample={true,lSrcNode,static_cast<uint32_t>(millis()),state};
                    sample.contextRevision=mCurrentCmd.productContextRevision;std::memcpy(sample.key,mCurrentCmd.managementKey,16);
                }
                break;
            }
            case IoHomeCommand::SensorInformationResponse:
            {
                if(!mCurrentCmd.active||mCurrentCmd.command!=IoHomeCommand::SensorSubscribeRequest||!mCurrentCmd.managementRead||mCurrentCmd.destNodeId!=lSrcNode||lDestNode!=mOwnNodeId||!managementIdentityMatches(mCurrentCmd))break;
                const uint8_t c=channelIndexFor(lCh);IoHomeSensorInformation state;
                if(c<16&&mRxFrame.dataLen>=17&&ioHomeDecodeSensorInformation(mRxFrame.data,17,state)) {
                    auto &sample=mSensorInformationSamples[c];sample={true,lSrcNode,static_cast<uint32_t>(millis()),state};
                    sample.contextRevision=mCurrentCmd.productContextRevision;std::memcpy(sample.key,mCurrentCmd.managementKey,16);std::memcpy(sample.raw,mRxFrame.data,17);
                }
                break;
            }
            case IoHomeCommand::Private2Response:        // 0x0D — response to alternate private command (not used)
            case IoHomeCommand::ConfirmationACK:         // 0x2D — device ACKs discovery confirmation (consumed implicitly)
            case IoHomeCommand::Discover2EResponse:      // 0x2F — handled passively above
            case IoHomeCommand::KeyTransferConfirmation: // 0x33 — device confirms key storage (not parsed in reference)
            case IoHomeCommand::Unknown46Response:       // 0x47 — object read handled by pending exchange
            case IoHomeCommand::Unknown4AResponse:       // 0x4B — object read handled by pending exchange
            case IoHomeCommand::SetConfig1Response:      // 0x70 — handled during pairing post-configuration
            case IoHomeCommand::StatusUpdateResponse:    // 0x72 — we send this, shouldn't receive it
            case IoHomeCommand::ErrorResponse:           // 0xFE — error from device
                if(mRxFrame.commandId==IoHomeCommand::ErrorResponse&&mRxFrame.dataLen>0&&
                   mCurrentCmd.active&&!mCurrentCmd.managementRead&&mCurrentCmd.destNodeId==lSrcNode&&lDestNode==mOwnNodeId&&
                   channelIndexFor(lCh)<16&&mRainExchangeChannel==channelIndexFor(lCh)&&
                   sampleIdentityMatches(mRainExchangeChannel,mRainExchangeNode,mRainExchangeKey,mRainExchangeRevision)&&
                   !std::memcmp(mRainExchangeSystemKey,mSystemKey,16)&&ioHomeIsExplicitLimitationError(mRxFrame.data[0])) {
                    auto &state=bindRainState(lCh);state.errorValid=true;state.errorCode=mRxFrame.data[0];state.errorMs=millis();
                }
                if (mRxFrame.commandId == IoHomeCommand::ErrorResponse && mRxFrame.dataLen > 0)
                {
                    const auto result=ioHomeDecodeErrorResponse(mRxFrame.data[0]);
                    logInfoP("ErrorResponse command=%02X phase=%s raw=%02X decoded=%s code=%u state=%u ambiguous=%u src=%06X dst=%06X challenged=%u",
                             static_cast<unsigned>(mCurrentCmd.command), stateName(mState), result.raw,
                             result.name, result.code, result.state, result.ambiguous, lSrcNode, lDestNode,
                             mAuthResponseSent);
                }
                break;

            default:
                if(lDestNode==mOwnNodeId)lCh->onBatteryEventRaw(mRxFrame);
                break;
            }
            break; // found the channel
        }
    }
}

void IoHomeController::sendStatusUpdateResponse(uint32_t iDestNodeId)
{
    if (!mInboundVerified || !inboundStatusContextValid() || iDestNodeId!=mAuthSrcNodeId)
        return;
    if (mPassiveMode)
        return;

    if (mState != ControllerState::Idle &&
        mState != ControllerState::AuthWaitResponse &&
        mState != ControllerState::ProcessResponse)
        return;

    mStatusAckDestNodeId = iDestNodeId;
    mStatusAckFreqIdx = 0;
    mState = ControllerState::StatusAckSend;
}

uint8_t IoHomeController::buildStatusUpdateResponse(uint32_t iDestNodeId, uint8_t *oBuffer, uint8_t iBufferLen) const
{
    IoHomeFrame lFrame;
    lFrame.init();
    lFrame.ctrlByte0 = IOHC_CTRL0_END; // response: END only (per nicolas5000)
    lFrame.ctrlByte1 = 0x00;
    // Captured controller-role 0x72 acknowledgements always carry LOW_POWER.
    lFrame.setLowPower(true);
    lFrame.setSrcNode(mOwnNodeId);
    lFrame.setDestNode(iDestNodeId);
    lFrame.commandId = IoHomeCommand::StatusUpdateResponse;
    lFrame.data[0] = 0x05;
    lFrame.data[1] = 0x00;
    lFrame.dataLen = 2;
    lFrame.hasHmac = false;

    return lFrame.serialize2W(oBuffer, iBufferLen);
}

void IoHomeController::processStatusAckSend()
{
    if(!inboundStatusContextValid() || !mInboundVerified ||
        uint32_t(millis()-mReplyReceivedMs)>IOHC_RX_TIMEOUT_MS ||
        (mStatusAckFreqIdx==0 && (!mReplyGrant || uint32_t(millis()-mReplyReceivedMs)>25U))) {
        clearInboundStatus("ack_context_or_deadline");mState=ControllerState::Idle;startReceive();return;
    }
    if (mStatusAckFreqIdx >= IOHC_NUM_FREQUENCIES)
    {
        const RadioError lRxErr = startReceive();
        if (lRxErr == RadioError::Busy)
            return;
        clearInboundStatus("ack_copies_complete");
        mState = ControllerState::Idle;
        return;
    }

    const uint8_t frequency=statusAckFrequency();
    if (frequency>=IOHC_NUM_FREQUENCIES || !isDutyCycleOk(frequency))
    {
        if(mStatusAckFreqIdx==0){clearInboundStatus("first_ack_admission_failed");mState=ControllerState::Idle;startReceive();return;}
        mStatusAckFreqIdx++;
        return;
    }

    mTxLen = buildStatusUpdateResponse(mStatusAckDestNodeId, mTxBuffer, sizeof(mTxBuffer));
    if (mTxLen == 0)
    {
        const RadioError lRxErr = startReceive();
        if (lRxErr == RadioError::Busy)
            return;
        clearInboundStatus("ack_copies_complete");
        mState = ControllerState::Idle;
        return;
    }

    const uint32_t lAckFrequency = IOHC_FREQUENCIES[frequency];
    const uint16_t lAckPreamble = mRadio.defaultResponsePreamble();
    const RadioError lPrepErr = configureTxRadio(lAckPreamble, &lAckFrequency);
    if (lPrepErr == RadioError::Busy)
        return;
    if (lPrepErr != RadioError::None)
    {
        if(mStatusAckFreqIdx==0){clearInboundStatus("first_ack_admission_failed");mState=ControllerState::Idle;startReceive();return;}
        mStatusAckFreqIdx++;
        return;
    }

    const RadioError lTxErr = startControllerTransmit(mTxBuffer, mTxLen, false,
        mStatusAckFreqIdx==0?IoHomeReplyRole::VerifiedStatusAck:IoHomeReplyRole::None);
    if (lTxErr == RadioError::None)
    {
        mStateTimer = millis();
        mState = ControllerState::StatusAckTxWait;
    }
    else if (lTxErr != RadioError::Busy)
    {
        if(mStatusAckFreqIdx==0){clearInboundStatus("first_ack_tx_failed");mState=ControllerState::Idle;startReceive();return;}
        mStatusAckFreqIdx++;
    }
}

void IoHomeController::processStatusAckTxWait()
{
    if(!inboundStatusContextValid()) {
        mRadio.standby();clearInboundStatus("ack_identity_changed");mState=ControllerState::Idle;startReceive();return;
    }
    const bool done=mRadio.isTxDone();
    if(done) {
        ++mStatusAckFreqIdx;mState=ControllerState::StatusAckSend;
    } else if(mRadio.state()!=RadioState::Transmitting || uint32_t(millis()-mStateTimer)>currentTxTimeoutMs()) {
        mRadio.standby();clearInboundStatus("ack_tx_completion_missing");mState=ControllerState::Idle;startReceive();
    }
}

// --- Receive-side authentication ---

void IoHomeController::processAuthSendChallenge()
{
    if(!inboundStatusContextValid() || !mReplyGrant || uint32_t(millis()-mReplyReceivedMs)>25U) {
        clearInboundStatus("challenge_deadline");mState=ControllerState::Idle;startReceive();return;
    }
    // Build and send ChallengeRequest (0x3C) with 6-byte random challenge
    IoHomeFrame lFrame;
    lFrame.init();
    lFrame.ctrlByte0 = 0; // continuation frame: no START, no END (per nicolas5000)
    lFrame.ctrlByte1 = 0x00;
    lFrame.setLowPower(resolveLowPower2W(mAuthSrcNodeId));
    lFrame.setSrcNode(mOwnNodeId);
    lFrame.setDestNode(mAuthSrcNodeId);
    lFrame.commandId = IoHomeCommand::ChallengeRequest;
    memcpy(lFrame.data, mAuthChallenge, 6);
    lFrame.dataLen = 6;
    lFrame.hasHmac = false;

    uint8_t lBuf[IOHC_FRAME_BUFFER_SIZE];
    uint8_t lLen = lFrame.serialize2W(lBuf, sizeof(lBuf));
    if (lLen > 0)
    {
        const uint16_t lPreamble = mRadio.defaultResponsePreamble();
        const uint32_t frequency=IOHC_FREQUENCIES[mInboundFrequency];
        const auto prep=configureTxRadio(lPreamble,&frequency);
        if(prep==RadioError::Busy)return;
        const RadioError lErr=prep==RadioError::None ?
            startControllerTransmit(lBuf,lLen,false,IoHomeReplyRole::InboundChallenge):prep;
        if (lErr == RadioError::None)
        {
            mStateTimer = millis();
            mState = ControllerState::AuthWaitResponse;
            return;
        }
        if (lErr == RadioError::Busy)
            return;
    }
    // Failed to send — discard and go idle
    clearInboundStatus("challenge_tx_failed");
    mState = ControllerState::Idle;
    startReceive();
}

void IoHomeController::processAuthWaitResponse()
{
    if(uint32_t(millis()-mStateTimer)>IOHC_RX_TIMEOUT_MS) {
        mRadio.standby();clearInboundStatus("proof_timeout");mState=ControllerState::Idle;startReceive();return;
    }
    if(!inboundStatusContextValid()){clearInboundStatus("proof_context_lost");mState=ControllerState::Idle;startReceive();return;}
    const RadioError lRxErr = ensureReceiveAfterTransmit();
    if (lRxErr == RadioError::Busy)
        return;
    if (lRxErr != RadioError::None)
    {
        clearInboundStatus("proof_rx_fault_or_timeout");
        mState = ControllerState::Idle;
        return;
    }

    if (millis() - mStateTimer > IOHC_RX_TIMEOUT_MS)
    {
        // Timeout — discard pending frame, go idle
        clearInboundStatus("proof_rx_fault_or_timeout");
        mState = ControllerState::Idle;
        startReceive();
    }
    // ChallengeResponse arrival is handled in main loop() RX dispatch
}

// --- Passive mode ---

void IoHomeController::processPassiveFrame()
{
    // Passive mode: observe frames. Key extraction is only active while an
    // explicit passive key-sniff session is listening.
    // Flow: KeyInitTransfer (0x31) -> ChallengeRequest (0x3C) -> KeyTransfer (0x32)
    uint32_t lSrcNode = mRxFrame.getSrcNodeId();

    // Track all observed source addresses for remote management
    if (mModule)
        mModule->remoteMap().observeAddress(lSrcNode);

    // Record frame in scan buffer if network scan is active
    if (mNetworkScanActive)
    {
        recordScanFrame(mRxFrame, mRxBuffer, mRxRawLen, mRadio.lastRssi(), mCurrentFreqIdx);
        updateNodeStats(lSrcNode, mRadio.lastRssi(), mRxFrame.commandId);
    }

    // 1W key copy: capture an existing remote's key from its SendKey1W (0x30)
    // "copy remote" frame and clone it into the target channel's 1W profile.
    if (mOneWayKeyReceiveActive && mRxFrame.commandId == IoHomeCommand::SendKey1W)
    {
        handleOneWayKeyReceiveFrame();
        return;
    }

    if (mPassiveKeySniffStatus != PassiveKeySniffStatus::Listening)
    {
        dispatchRxFrame();
        return;
    }

    switch (mRxFrame.commandId)
    {
    case IoHomeCommand::KeyInitTransfer:
        // Save the init frame and note which device is pairing
        mPassiveKeyInit = mRxFrame;
        mPassivePairNodeId = passivePairNodeFromFrame(mRxFrame);
        mPassiveChallengeValid = false;
        memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));
        logInfoP("Passive sniff: KeyInitTransfer src=0x%06X dst=0x%06X peer=0x%06X",
                 lSrcNode, mRxFrame.getDestNodeId(), mPassivePairNodeId);
        break;

    case IoHomeCommand::ChallengeRequest:
        // Save challenge from the device being paired
        if (mRxFrame.dataLen >= 6)
        {
            if (mPassivePairNodeId == 0 || mPassivePairNodeId == lSrcNode)
            {
                mPassivePairNodeId = lSrcNode;
                memcpy(mPassiveChallenge, mRxFrame.data, 6);
                mPassiveChallengeValid = true;
                logInfoP("Passive sniff: ChallengeRequest from 0x%06X", lSrcNode);
            }
        }
        break;

    case IoHomeCommand::KeyTransfer:
    {
        // Decrypt the system key using TRANSFER_KEY + observed challenge
        const uint32_t lPairNodeId = passivePairNodeFromFrame(mRxFrame);
        if (mRxFrame.dataLen >= 16 &&
            mPassivePairNodeId != 0 &&
            mPassiveChallengeValid &&
            lPairNodeId == mPassivePairNodeId)
        {
            const uint8_t lKeyInitData[1] = {static_cast<uint8_t>(IoHomeCommand::KeyInitTransfer)};
            uint8_t lExtractedKey[16];
            if (IoHomeCrypto::crypt2WKeyXor(lKeyInitData, sizeof(lKeyInitData),
                                            mPassiveChallenge, mRxFrame.data,
                                            IOHC_TRANSFER_KEY, lExtractedKey))
            {
                mPassiveKeyResult.valid = true;
                mPassiveKeyResult.nodeId = mPassivePairNodeId;
                memcpy(mPassiveKeyResult.key, lExtractedKey, sizeof(mPassiveKeyResult.key));
                mPassiveKeyResult.capturedAt = millis();
                mPassiveKeyResult.freqIdx = mCurrentFreqIdx;
                mPassiveKeySniffStatus = PassiveKeySniffStatus::Captured;

                logInfoP("Passive sniff: captured system key for 0x%06X", mPassivePairNodeId);
                if (mModule)
                    mModule->onPassiveKeyCaptured(mPassiveKeyResult);

                if (!mNetworkScanActive)
                {
                    mPassiveMode = false;
                    mState = ControllerState::Idle;
                    startReceive();
                }
            }
            mPassivePairNodeId = 0;
            mPassiveChallengeValid = false;
            memset(mPassiveChallenge, 0, sizeof(mPassiveChallenge));
        }
        break;
    }
    default:
        // In passive mode, also dispatch to channels for status updates
        dispatchRxFrame();
        break;
    }
}

void IoHomeController::processGatewayFrame()
{
    if (!mGatewayMode)
    {
        dispatchRxFrame();
        return;
    }

    const uint32_t lSrcNode = mRxFrame.getSrcNodeId();

    if (mModule)
        mModule->remoteMap().observeAddress(lSrcNode);

    if (mNetworkScanActive)
    {
        recordScanFrame(mRxFrame, mRxBuffer, mRxRawLen, mRadio.lastRssi(), mCurrentFreqIdx);
        updateNodeStats(lSrcNode, mRadio.lastRssi(), mRxFrame.commandId);
    }

    switch (mRxFrame.commandId)
    {
    case IoHomeCommand::GetName:
        mTxLen = buildGatewayNameResponseFrame(mTxBuffer, sizeof(mTxBuffer),
                                               mGatewayNodeId, lSrcNode);
        break;
    case IoHomeCommand::SetName:
        mTxLen = buildGatewaySetNameResponseFrame(mTxBuffer, sizeof(mTxBuffer),
                                                  mGatewayNodeId, lSrcNode);
        break;
    case IoHomeCommand::GetGeneralInfo1:
        mTxLen = buildGatewayGetGeneralInfo1ResponseFrame(mTxBuffer, sizeof(mTxBuffer),
                                                          mGatewayNodeId, lSrcNode);
        break;
    default:
        mTxLen = 0;
        break;
    }

    if (mTxLen > 0)
    {
        if (startShortPreambleTransmit(mTxBuffer, mTxLen, true) != RadioError::None)
            return;
        return;
    }

    switch (mGatewayState)
    {
    case ControllerState::GatewayIdle:
        processGatewayIdle();
        break;
    case ControllerState::GatewayWaitDiscoveryResponse:
        processGatewayWaitDiscoveryResponse();
        break;
    case ControllerState::GatewayWaitKeyTransfer:
        processGatewayWaitKeyTransfer();
        break;
    case ControllerState::GatewayWaitChallenge:
        processGatewayWaitChallenge();
        break;
    default:
        mGatewayState = ControllerState::GatewayIdle;
        processGatewayIdle();
        break;
    }
}

void IoHomeController::processKeyExtractFrame()
{
    const uint32_t lSrcNode = mRxFrame.getSrcNodeId();
    const uint32_t lDstNode = mRxFrame.getDestNodeId();

    if (!mKeyExtractArmed || (mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)) return;
    if (mModule)
        mModule->remoteMap().observeAddress(lSrcNode);

    if (mModule && mKeyExtractHubNodeId != 0)
        mModule->onKeyImportPassiveFrame(mRxFrame, mCurrentFreqIdx,
                                         mRadio.lastRssi(), millis());

    if (mNetworkScanActive)
    {
        recordScanFrame(mRxFrame, mRxBuffer, mRxRawLen, mRadio.lastRssi(), mCurrentFreqIdx);
        updateNodeStats(lSrcNode, mRadio.lastRssi(), mRxFrame.commandId);
    }

    if (mRxFrame.commandId == IoHomeCommand::Discover2EResponse &&
        lSrcNode != 0 && lSrcNode != mKeyExtractHubNodeId &&
        (lDstNode == mKeyExtractHubNodeId || lDstNode == mKeyExtractCandidateHubNodeId))
    {
        logInfoP("KeyImport: observed existing network device 0x%06X via foreign hub traffic",
                 lSrcNode);
    }

    if (mRxFrame.commandId == IoHomeCommand::NodeVerifyRequest)
    {
        const bool lAccepted =
            lSrcNode == mKeyExtractHubNodeId &&
            lDstNode == mKeyExtractThrowawayId &&
            (mKeyExtractState == ControllerState::Extracted ||
             mKeyExtractState == ControllerState::ExtractSentNodeVerifyResp);
        logInfoP("KeyExtract: rx node verification 0x36 src=0x%06X dst=0x%06X temp=0x%06X %s",
                 lSrcNode, lDstNode, mKeyExtractThrowawayId,
                 lAccepted ? "accepted" : "ignored");
        (void)lAccepted;
    }
    else if (mRxFrame.commandId == IoHomeCommand::ChallengeRequest &&
             (mKeyExtractState == ControllerState::Extracted ||
              mKeyExtractState == ControllerState::ExtractSentNodeVerifyResp))
    {
        const bool lAccepted =
            lSrcNode == mKeyExtractHubNodeId &&
            lDstNode == mKeyExtractThrowawayId &&
            mKeyExtractState == ControllerState::ExtractSentNodeVerifyResp &&
            mRxFrame.dataLen >= IOHC_HMAC_SIZE;
        logInfoP("KeyExtract: rx node verification challenge 0x3C src=0x%06X dst=0x%06X temp=0x%06X %s",
                 lSrcNode, lDstNode, mKeyExtractThrowawayId,
                 lAccepted ? "accepted" : "ignored");
        (void)lAccepted;
    }

    // Once a hub has started this transaction, every subsequent response is
    // tied to it. The throwaway node ID is visible on air and must not let a
    // second nearby controller drive or prolong this recovery session.
    if (mKeyExtractHubNodeId != 0 && lSrcNode != mKeyExtractHubNodeId)
    {
        dispatchRxFrame();
        return;
    }

    switch (mRxFrame.commandId)
    {
    case IoHomeCommand::Discover2ERequest:
        // Nina's addressed 2E 02 is Config Close. Captures do not qualify the
        // responder authentication/2F DATA layout. Observe only in an armed,
        // already peer-bound import session; never turn it into key pull.
        if (mKeyExtractArmed && mKeyExtractHubNodeId != 0 &&
            lSrcNode == mKeyExtractHubNodeId && lDstNode == mKeyExtractThrowawayId &&
            !(mRxFrame.ctrlByte0 & IOHC_CTRL0_MODE_1W))
            logInfoP("KeyImport: config_state=%s len=%u peer=%06X response=withheld-unqualified-auth-layout",
                     ioHomeConfigStateName(mRxFrame.data,mRxFrame.dataLen),mRxFrame.dataLen,lSrcNode);
        return;

    case IoHomeCommand::DiscoverRequest:
    {
        logInfoP("KeyExtract: rx 0x28 hub=0x%06X freq=CH%u rssi=%d",
                 lSrcNode,
                 static_cast<unsigned>(iohcChannelNumberForFrequency(IOHC_FREQUENCIES[mCurrentFreqIdx])),
                 static_cast<int>(mRadio.lastRssi()));
        const bool lFreshAttemptAfterExtract =
            (mKeyExtractState == ControllerState::Extracted ||
             mKeyExtractState == ControllerState::ExtractSentNodeVerifyResp) &&
            mKeyExtractHubNodeId != 0 && lSrcNode == mKeyExtractHubNodeId;
        if (mKeyExtractState != ControllerState::ExtractIdle &&
            mKeyExtractState != ControllerState::ExtractSentDiscoverResp &&
            !lFreshAttemptAfterExtract)
        {
            dispatchRxFrame();
            return;
        }

        if (lFreshAttemptAfterExtract)
        {
            memset(mKeyExtractChallenge, 0, sizeof(mKeyExtractChallenge));
            memset(mKeyExtractKey, 0, sizeof(mKeyExtractKey));
            mKeyExtractNodeVerificationSeen = false;
            mKeyExtractNodeVerificationAuthDone = false;
            mKeyExtractGraceDeadlineMs = 0;
        }
        if(mKeyExtractReplyPhase!=0)return;
        mKeyExtractReplyLen=0;
        mKeyExtractCandidateHubNodeId = lSrcNode;
        // Selection is local to this request: a following open discovery cannot
        // inherit a type, and no persistent identity or manufacturer is changed.
        const uint16_t requestedType = ioHomeDiscoveryTargetType(lDstNode);
        mTxLen = buildExtractDiscoverAnswerFrame(mTxBuffer, sizeof(mTxBuffer),
                                                 mKeyExtractThrowawayId, lSrcNode,
                                                 requestedType ? requestedType : kExtractDeviceType,
                                                 requestedType ? 0 : kExtractDeviceSubtype,
                                                 kExtractManufacturer, mRxFrame);
        if (mTxLen == 0)
            return;
        // Discovery is the only cold reply. Keep enough preamble for a hub
        // which is still hopping, without occupying all three channels for
        // the 3 * 1024-symbol low-power wake-up duration.
        if (!queueKeyExtractReply(mTxBuffer, mTxLen, keyExtractReplyPreamble(true)))
            return;
        logInfoP("KeyExtract: tx 0x29 temp=0x%06X single_alternative_channel=1 preamble=%u",
                 mKeyExtractThrowawayId,
                 static_cast<unsigned>(keyExtractReplyPreamble(true)));
        mKeyExtractState = ControllerState::ExtractSentDiscoverResp;
        holdKeyExtractChannel(kKeyExtractMidAttemptHoldMs);
        return;
    }

    case IoHomeCommand::Confirmation:
        logInfoP("KeyExtract: rx 0x2C hub=0x%06X", lSrcNode);
        if (lDstNode != mKeyExtractThrowawayId ||
            (mKeyExtractState != ControllerState::ExtractSentDiscoverResp &&
             mKeyExtractState != ControllerState::ExtractSentConfirmAck))
        {
            dispatchRxFrame();
            return;
        }

        mKeyExtractHubNodeId=lSrcNode;
        mTxLen = buildExtractConfirmationAckFrame(mTxBuffer, sizeof(mTxBuffer),
                                                   mKeyExtractThrowawayId, lSrcNode, mRxFrame);
        if (mTxLen == 0 || !queueKeyExtractReply(mTxBuffer, mTxLen, keyExtractReplyPreamble(false)))
            return;
        mKeyExtractState = ControllerState::ExtractSentConfirmAck;
        logInfoP("KeyExtract: tx 0x2D hub=0x%06X preamble=%u",
                 lSrcNode, static_cast<unsigned>(keyExtractReplyPreamble(false)));
        holdKeyExtractChannel(kKeyExtractMidAttemptHoldMs);
        return;

    case IoHomeCommand::KeyInitTransfer:
        logInfoP("KeyExtract: rx 0x31 hub=0x%06X", lSrcNode);
        if (lDstNode != mKeyExtractThrowawayId)
        {
            dispatchRxFrame();
            return;
        }

        if (mKeyExtractState == ControllerState::ExtractSentDiscoverResp ||
            mKeyExtractState == ControllerState::ExtractSentConfirmAck)
        {
            IoHomeCrypto::generateChallenge(mKeyExtractChallenge);
            mKeyExtractHubNodeId = lSrcNode;
            mKeyExtractCandidateHubNodeId = lSrcNode;
            mKeyExtractState = ControllerState::ExtractSentChallenge;
            logInfoP("KeyExtract: hub locked to 0x%06X", lSrcNode);
        }
        else if (mKeyExtractState != ControllerState::ExtractSentChallenge)
        {
            dispatchRxFrame();
            return;
        }

        mTxLen = buildExtractChallengeRequestFrame(mTxBuffer, sizeof(mTxBuffer),
                                                   mKeyExtractThrowawayId, lSrcNode,
                                                   mKeyExtractChallenge, mRxFrame);
        if (mTxLen == 0)
            return;
        if (!queueKeyExtractReply(mTxBuffer, mTxLen, keyExtractReplyPreamble(false)))
            return;
        logInfoP("KeyExtract: tx 0x3C challenge hub=0x%06X preamble=%u",
                 lSrcNode, static_cast<unsigned>(keyExtractReplyPreamble(false)));
        holdKeyExtractChannel(kKeyExtractMidAttemptHoldMs);
        return;

    case IoHomeCommand::KeyTransfer:
        logInfoP("KeyExtract: rx 0x32 hub=0x%06X len=%u",
                 lSrcNode, static_cast<unsigned>(mRxFrame.dataLen));
        if (mKeyExtractState != ControllerState::ExtractSentChallenge ||
            lDstNode != mKeyExtractThrowawayId ||
            mRxFrame.dataLen < 16)
        {
            dispatchRxFrame();
            return;
        }

        {
            const uint8_t lKeyInitData[1] = {static_cast<uint8_t>(IoHomeCommand::KeyInitTransfer)};
            if (!IoHomeCrypto::crypt2WKeyXor(lKeyInitData, sizeof(lKeyInitData),
                                             mKeyExtractChallenge, mRxFrame.data,
                                             IOHC_TRANSFER_KEY, mKeyExtractKey))
            {
                return;
            }

            mTxLen = buildExtractKeyConfirmFrame(mTxBuffer, sizeof(mTxBuffer),
                                                 mKeyExtractThrowawayId, lSrcNode, mRxFrame);
            if (mTxLen == 0)
                return;
            if (!queueKeyExtractReply(mTxBuffer, mTxLen, keyExtractReplyPreamble(false)))
                return;
            logInfoP("KeyExtract: key captured; tx 0x33 hub=0x%06X preamble=%u",
                     lSrcNode, static_cast<unsigned>(keyExtractReplyPreamble(false)));

            memset(&mKeyExtractResult, 0, sizeof(mKeyExtractResult));
            mKeyExtractResult.valid = true;
            mKeyExtractResult.nodeId = lSrcNode;
            memcpy(mKeyExtractResult.key, mKeyExtractKey, sizeof(mKeyExtractResult.key));
            mKeyExtractResult.capturedAt = millis();
            mKeyExtractResult.freqIdx = mLastResponseFreqIdx;
            mKeyExtractStatus = KeyExtractStatus::Captured;
            mKeyExtractKeyCaptured = true;

            if (mModule)
                mModule->onPassiveKeyCaptured(mKeyExtractResult);

            // A KLR200 may verify the impersonated device immediately after
            // 0x33: 0x36 -> 0x37 -> 0x3C -> 0x3D. Keep this hub-bound session
            // alive long enough to finish that round instead of disarming.
            mKeyExtractState = ControllerState::Extracted;
            extendKeyExtractGrace();
            holdKeyExtractChannel(kKeyExtractPostExtractGraceMs);
            logInfoP("KeyExtract: post-extraction grace %lums; session channel then scan",
                     static_cast<unsigned long>(kKeyExtractPostExtractGraceMs));
            return;
        }

    case IoHomeCommand::NodeVerifyRequest:
        if ((mKeyExtractState != ControllerState::Extracted &&
             mKeyExtractState != ControllerState::ExtractSentNodeVerifyResp) ||
            lDstNode != mKeyExtractThrowawayId)
        {
            dispatchRxFrame();
            return;
        }

        {
            IoHomeFrame lNodeVerifyResponse;
            if (!buildExtractNodeVerifyResponseFrame(lNodeVerifyResponse, mKeyExtractThrowawayId, lSrcNode, mRxFrame))
                return;
            mTxLen = lNodeVerifyResponse.serialize2W(mTxBuffer, sizeof(mTxBuffer));
            if (mTxLen == 0 || !queueKeyExtractReply(mTxBuffer, mTxLen, keyExtractReplyPreamble(false)))
                return;
            mKeyExtractNodeVerificationSeen = true;
            mKeyExtractState = ControllerState::ExtractSentNodeVerifyResp;
            logInfoP("KeyExtract: tx node verification response 0x37 hub=0x%06X preamble=%u",
                     lSrcNode, static_cast<unsigned>(keyExtractReplyPreamble(false)));
            extendKeyExtractGrace();
            holdKeyExtractChannel(kKeyExtractPostExtractGraceMs);
            return;
        }

    case IoHomeCommand::ChallengeRequest:
        if (mKeyExtractState != ControllerState::ExtractSentNodeVerifyResp ||
            lDstNode != mKeyExtractThrowawayId || mRxFrame.dataLen < IOHC_HMAC_SIZE)
        {
            dispatchRxFrame();
            return;
        }

        {
            IoHomeFrame lNodeVerifyResponse;
            IoHomeFrame lChallengeResponse;
            if (!buildExtractNodeVerifyResponseFrame(lNodeVerifyResponse, mKeyExtractThrowawayId, lSrcNode, mRxFrame) ||
                !build2WChallengeResponse(lChallengeResponse, mKeyExtractThrowawayId, lSrcNode,
                                          TwoWaySenderRole::Device, lNodeVerifyResponse,
                                          mRxFrame.data, mKeyExtractKey))
                return;
            // Normalize against the received challenge, not the authenticated
            // 0x37 body. Its HMAC covers command/data, not routing/header bytes.
            if (!ioHomeNormalizeRecipientReply(lChallengeResponse, mRxFrame, mKeyExtractThrowawayId))
                return;
            mTxLen = lChallengeResponse.serialize2W(mTxBuffer, sizeof(mTxBuffer));
            if (mTxLen == 0 || !queueKeyExtractReply(mTxBuffer, mTxLen, keyExtractReplyPreamble(false)))
                return;
            mKeyExtractNodeVerificationAuthDone = true;
            logInfoP("KeyExtract: tx 0x3D hub=0x%06X preamble=%u",
                     lSrcNode, static_cast<unsigned>(keyExtractReplyPreamble(false)));
            extendKeyExtractGrace();
            holdKeyExtractChannel(kKeyExtractPostExtractGraceMs);
            return;
        }

    default:
        break;
    }

    dispatchRxFrame();
}

uint16_t IoHomeController::keyExtractReplyPreamble(bool iColdReply) const
{
    if (iColdReply)
        return mKeyExtractColdReplyPreambleOverride != 0
                   ? mKeyExtractColdReplyPreambleOverride
                   : IOHC_KEY_EXTRACT_COLD_REPLY_PREAMBLE;
    return mKeyExtractResponsePreambleOverride != 0
               ? mKeyExtractResponsePreambleOverride
               : mRadio.defaultResponsePreamble();
}

bool IoHomeController::queueKeyExtractReply(const uint8_t *buffer,uint8_t length,uint16_t preamble)
{
    if(!mKeyExtractArmed||!buffer||length<9||length>sizeof(mKeyExtractReplyBuffer)||
       mCurrentFreqIdx>=IOHC_NUM_FREQUENCIES||mKeyExtractReplyPhase!=0)return false;
    // At most one pending reply. A directed next step supersedes discovery.
    memcpy(mKeyExtractReplyBuffer,buffer,length);mKeyExtractReplyLen=length;
    mKeyExtractReplyPreamble=preamble;mKeyExtractReplyFrequency=mCurrentFreqIdx;
    mKeyExtractReplyDueMs=millis();
    if(buffer[8]==uint8_t(IoHomeCommand::DiscoverResponse)) {
        uint8_t random[6];IoHomeCrypto::generateChallenge(random);
        const uint8_t suffix=uint8_t(mRxFrame.getDestNodeId())&0x3F;
        const uint16_t slots=suffix==0x3C?64:suffix==0x3D?128:suffix==0x3E?255:32;
        const uint16_t draw=(uint16_t(random[0])<<8)|random[1];
        mKeyExtractReplyDueMs+=uint32_t(1+draw%slots)*41U;
        mKeyExtractReplyFrequency=(mCurrentFreqIdx+1+(random[2]&1))%IOHC_NUM_FREQUENCIES;
        mKeyExtractSessionUntilMs=0;
    }
    serviceKeyExtractReply();return true;
}

void IoHomeController::serviceKeyExtractReply()
{
    if(!mKeyExtractReplyLen)return;
    if(!mKeyExtractArmed){mKeyExtractReplyLen=0;return;}
    if(mRadio.state()==RadioState::Transmitting&&!mRadio.isTxDone())return;
    if(mKeyExtractReplyPhase) {
        mKeyExtractReplyLen=0;mKeyExtractReplyPhase=0;startReceive();return;
    }
    if(int32_t(millis()-mKeyExtractReplyDueMs)<0)return;
    if(mKeyExtractReplyBuffer[8]==uint8_t(IoHomeCommand::DiscoverResponse)&&
       uint32_t(millis()-mKeyExtractReplyDueMs)>=41U){mKeyExtractReplyLen=0;return;}
    // Scheduled discovery can overlap another arriving frame. A directed
    // reply answers the frame just consumed; its old sticky IRQ is not new RX.
    if(mKeyExtractReplyBuffer[8]==uint8_t(IoHomeCommand::DiscoverResponse)&&
       holdReceiveActivity(micros(),mRadio.isPreambleDetected(),mRadio.isSyncDetected(),
        IoHomeRxHold::preambleUs(std::max<uint16_t>(IOHC_PREAMBLE_LONG,mLowPower2WWakePreamble))))return;
    const auto prep=configureTxRadio(mKeyExtractReplyPreamble,&IOHC_FREQUENCIES[mKeyExtractReplyFrequency]);
    if(prep==RadioError::Busy)return;
    if(prep==RadioError::None) {
        const auto tx=startControllerTransmit(mKeyExtractReplyBuffer,mKeyExtractReplyLen);
        if(tx==RadioError::Busy)return;
        if(tx==RadioError::None){mKeyExtractReplyPhase=1;return;}
    }
    mKeyExtractReplyLen=0;startReceive();
}

void IoHomeController::extendKeyExtractGrace()
{
    mKeyExtractGraceDeadlineMs = millis() + kKeyExtractPostExtractGraceMs;
}

void IoHomeController::holdKeyExtractChannel(uint32_t duration)
{
    const bool discovery=mKeyExtractReplyBuffer[8]==uint8_t(IoHomeCommand::DiscoverResponse);
    const uint32_t pending=discovery?uint32_t(mKeyExtractReplyDueMs-millis()):0;
    mKeyExtractHoldDeadlineMs=millis()+duration+pending;
    // Conservative host affinity: directed frames hold briefly, then scan all
    // channels between sessions. Discovery itself does not park the receiver.
    mKeyExtractSessionUntilMs=discovery?0:millis()+200U;
}

void IoHomeController::serviceKeyExtractChannelHold()
{
    if(!mKeyExtractSessionUntilMs||int32_t(millis()-mKeyExtractSessionUntilMs)>=0) {
        serviceBackgroundRxScan();return;
    }
    if(mKeyExtractReplyFrequency>=IOHC_NUM_FREQUENCIES||mCurrentFreqIdx==mKeyExtractReplyFrequency)return;
    if(holdReceiveActivity(micros(),mRadio.isPreambleDetected(),mRadio.isSyncDetected(),
        IoHomeRxHold::preambleUs(std::max<uint16_t>(IOHC_PREAMBLE_LONG,mLowPower2WWakePreamble))))return;
    if(mRadio.setFrequency(IOHC_FREQUENCIES[mKeyExtractReplyFrequency])==RadioError::None){
        mCurrentFreqIdx=mKeyExtractReplyFrequency;startReceive();
    }
}

void IoHomeController::resetKeyExtractSessionState()
{
    mKeyExtractState = ControllerState::ExtractIdle;
    mKeyExtractThrowawayId = 0;
    mKeyExtractCandidateHubNodeId = 0;
    mKeyExtractHubNodeId = 0;
    mKeyExtractGraceDeadlineMs = 0;
    mKeyExtractHoldDeadlineMs = 0;
    mKeyExtractReplyLen = 0;
    mKeyExtractReplyPhase = 0;
    mKeyExtractReplyFrequency=0xFF;mKeyExtractReplyDueMs=mKeyExtractSessionUntilMs=0;
    memset(mKeyExtractChallenge, 0, sizeof(mKeyExtractChallenge));
    memset(mKeyExtractKey, 0, sizeof(mKeyExtractKey));
}

uint32_t IoHomeController::generateKeyExtractNodeId() const
{
    uint32_t lSeed = mixKeyExtractSeed(millis() ^ (micros() << 1) ^ mOwnNodeId ^ 0x5A11C3D2UL);
    uint32_t lLastCandidate = 0x010101;

    for (uint8_t i = 0; i < 16; i++)
    {
        lSeed = mixKeyExtractSeed(lSeed + 0x9E3779B9UL + i);
        uint32_t lCandidate = lSeed & 0x00FFFFFF;
        if (lCandidate == 0)
            lCandidate = 0x010000 | ((lSeed >> 8) & 0x00FFFF);
        lLastCandidate = lCandidate;

        if (getAddressClass(lCandidate) != IoHomeAddressClass::Unicast)
            continue;
        if (lCandidate == mOwnNodeId)
            continue;

        bool lCollision = false;
        if (mModule)
        {
            for (uint8_t ch = 0; ch < IOHC_ChannelCount; ch++)
            {
                IoHomecontrolChannel *lChannel = mModule->getChannel(ch);
                if (!lChannel)
                    continue;
                if (lChannel->getNodeId() == lCandidate ||
                    lChannel->getOneWayControllerNodeId() == lCandidate)
                {
                    lCollision = true;
                    break;
                }
            }
        }

        if (!lCollision)
            return lCandidate;
    }

    return lLastCandidate;
}

void IoHomeController::processGatewayIdle()
{
    const uint32_t lSrcNode = mRxFrame.getSrcNodeId();

    switch (mRxFrame.commandId)
    {
    case IoHomeCommand::DiscoverRequest:
        mGatewayPeerNodeId = lSrcNode;
        mGatewayDiscoverFreqIdx = mLastResponseFreqIdx;
        mTxLen = buildGatewayDiscoverAnswerFrame(mTxBuffer, sizeof(mTxBuffer),
                                                 mGatewayNodeId, lSrcNode);
        if (mTxLen == 0)
            return;
        if (startShortPreambleTransmit(mTxBuffer, mTxLen, true) != RadioError::None)
            return;
        mGatewayState = ControllerState::GatewayWaitDiscoveryResponse;
        return;

    case IoHomeCommand::Confirmation:
        mGatewayPeerNodeId = lSrcNode;
        mTxLen = buildGatewayDiscoverActuatorAckFrame(mTxBuffer, sizeof(mTxBuffer),
                                                      mGatewayNodeId, lSrcNode);
        if (mTxLen == 0)
            return;
        if (startShortPreambleTransmit(mTxBuffer, mTxLen, true) != RadioError::None)
            return;
        mGatewayState = ControllerState::GatewayWaitKeyTransfer;
        return;

    case IoHomeCommand::LaunchKeyTransfer:
        mGatewayPeerNodeId = lSrcNode;
        processGatewayWaitKeyTransfer();
        return;

    case IoHomeCommand::ChallengeRequest:
        if (mGatewayMemDataLen > 0)
        {
            mGatewayPeerNodeId = lSrcNode;
            processGatewayWaitChallenge();
            return;
        }
        break;

    default:
        break;
    }

    dispatchRxFrame();
}

void IoHomeController::processGatewayWaitDiscoveryResponse()
{
    const uint32_t lSrcNode = mRxFrame.getSrcNodeId();

    if (!precheckGatewayStateFrame(lSrcNode, false))
        return;

    if (mRxFrame.commandId == IoHomeCommand::Confirmation)
    {
        mTxLen = buildGatewayDiscoverActuatorAckFrame(mTxBuffer, sizeof(mTxBuffer),
                                                      mGatewayNodeId, lSrcNode);
        if (mTxLen == 0)
            return;
        if (startShortPreambleTransmit(mTxBuffer, mTxLen, true) != RadioError::None)
            return;
        mGatewayState = ControllerState::GatewayWaitKeyTransfer;
        return;
    }

    if (mRxFrame.commandId == IoHomeCommand::LaunchKeyTransfer)
    {
        processGatewayWaitKeyTransfer();
        return;
    }

    if (mRxFrame.commandId == IoHomeCommand::ChallengeRequest && mGatewayMemDataLen > 0)
    {
        processGatewayWaitChallenge();
        return;
    }

    dispatchRxFrame();
}

void IoHomeController::processGatewayWaitKeyTransfer()
{
    const uint32_t lSrcNode = mRxFrame.getSrcNodeId();

    if (!precheckGatewayStateFrame(lSrcNode, true))
        return;

    if (mRxFrame.commandId != IoHomeCommand::LaunchKeyTransfer || mRxFrame.dataLen < 6)
    {
        dispatchRxFrame();
        return;
    }

    mGatewayPeerNodeId = lSrcNode;
    if (!buildGatewayEncryptedKey(mGatewayKey, mRxFrame.data, mGatewayKeyEncrypted))
        return;

    mGatewayMemCmd = static_cast<uint8_t>(IoHomeCommand::KeyTransfer);
    memcpy(mGatewayMemData, mGatewayKeyEncrypted, sizeof(mGatewayKeyEncrypted));
    mGatewayMemDataLen = sizeof(mGatewayKeyEncrypted);

    mTxLen = buildGatewayKeyTransferFrame(mTxBuffer, sizeof(mTxBuffer),
                                          mGatewayNodeId, lSrcNode,
                                          mGatewayKeyEncrypted);
    if (mTxLen == 0)
        return;
    if (startShortPreambleTransmit(mTxBuffer, mTxLen, true) != RadioError::None)
        return;
    mGatewayState = ControllerState::GatewayWaitChallenge;
}

void IoHomeController::processGatewayWaitChallenge()
{
    const uint32_t lSrcNode = mRxFrame.getSrcNodeId();

    if (!precheckGatewayStateFrame(lSrcNode, true))
        return;

    if (mRxFrame.commandId != IoHomeCommand::ChallengeRequest || mRxFrame.dataLen < 6)
    {
        dispatchRxFrame();
        return;
    }

    memcpy(mGatewayPeerChallenge, mRxFrame.data, sizeof(mGatewayPeerChallenge));
    mTxLen = buildGatewayChallengeAnswerFrame(mTxBuffer, sizeof(mTxBuffer),
                                              mGatewayNodeId, lSrcNode,
                                              mGatewayMemCmd, mGatewayMemData,
                                              mGatewayMemDataLen,
                                              mGatewayPeerChallenge, mGatewayKey);
    if (mTxLen == 0)
        return;
    if (startShortPreambleTransmit(mTxBuffer, mTxLen, true) != RadioError::None)
        return;

    bool lKnownDevice = false;
    for (uint8_t i = 0; i < mGatewayDeviceCount; i++)
    {
        if (mGatewayPairedNodeIds[i] == lSrcNode)
        {
            lKnownDevice = true;
            break;
        }
    }

    if (!lKnownDevice && mGatewayDeviceCount < kMaxGatewayPairedDevices)
        mGatewayPairedNodeIds[mGatewayDeviceCount++] = lSrcNode;

    resetGatewaySessionState();
}

bool IoHomeController::precheckGatewayStateFrame(uint32_t iSrcNode, bool iResetSessionOnDiscover)
{
    if (mRxFrame.commandId == IoHomeCommand::DiscoverRequest)
    {
        if (iResetSessionOnDiscover)
            resetGatewaySessionState();
        else
            mGatewayState = ControllerState::GatewayIdle;

        processGatewayIdle();
        return false;
    }

    if (mGatewayPeerNodeId != 0 && iSrcNode != mGatewayPeerNodeId)
    {
        dispatchRxFrame();
        return false;
    }

    return true;
}

void IoHomeController::resetGatewaySessionState()
{
    mGatewayState = ControllerState::GatewayIdle;
    mGatewayPeerNodeId = 0;
    mGatewayMemCmd = 0;
    mGatewayMemDataLen = 0;
    memset(mGatewayKeyEncrypted, 0, sizeof(mGatewayKeyEncrypted));
    memset(mGatewayMemData, 0, sizeof(mGatewayMemData));
    memset(mGatewayPeerChallenge, 0, sizeof(mGatewayPeerChallenge));
}

void IoHomeController::logGatewayState(const char *iLabel) const
{
    logDebugP("Gateway: %s mode=%d state=%s peer=0x%06X paired=%u", iLabel,
              mGatewayMode ? 1 : 0,
              stateName(mGatewayState),
              mGatewayPeerNodeId,
              static_cast<unsigned>(mGatewayDeviceCount));
}

bool IoHomeController::hopFrequency()
{
    const uint8_t lNextFreqIdx = (mCurrentFreqIdx + 1) % IOHC_NUM_FREQUENCIES;
    if (mRadio.setFrequency(IOHC_FREQUENCIES[lNextFreqIdx]) != RadioError::None)
        return false;
    mCurrentFreqIdx = lNextFreqIdx;
    return true;
}

bool IoHomeController::isDutyCycleOk() const
{
    return isDutyCycleOk(mCurrentFreqIdx);
}

bool IoHomeController::isDutyCycleOk(uint8_t iFreqIdx, uint32_t nextAirtimeMs) const
{
    return iFreqIdx < IOHC_NUM_FREQUENCIES &&
        mRfAccessPolicy.admits(mRfDutyBudget,IOHC_FREQUENCIES[iFreqIdx],nextAirtimeMs,millis());
}

void IoHomeController::printDutyStatus()
{
    const uint32_t now=millis();mRfDutyBudget.advance(now);mRfAccessPolicy.advance(now);
    for(uint8_t b=0;b<3;++b) {
        [[maybe_unused]] const uint32_t hz=b==0?868250000U:b==1?868950000U:869850000U;
        [[maybe_unused]] const uint32_t next=mRfNextAirtimeMs[b]?mRfNextAirtimeMs[b]:1;
        logInfoP("RF duty band=%u mode=%s usedMs=%lu limitMs=%lu reservedMs=0 nextTxAirtimeMs=%lu blockedTxCount=%lu currentBucket=%lu previousBucket=%lu earliestEligibleMs=%lu session=%lu qualified=0",
            b,IoHomeRfAccessPolicy::name(mRfAccessPolicy.mode(now)),(unsigned long)mRfDutyBudget.used(hz),
            (unsigned long)IoHomeDutyBudget::allowance(b),(unsigned long)next,(unsigned long)mRfBlockedTxCount[b],
            (unsigned long)mRfDutyBudget.currentUsed(b),(unsigned long)mRfDutyBudget.previousUsed(b),
            (unsigned long)mRfAccessPolicy.retryAfter(mRfDutyBudget,hz,next,now),
            (unsigned long)mRfAccessPolicy.sessionId());
    }
}
uint32_t IoHomeController::statusPollRetryAfterMs()
{
    const uint32_t now=millis();mRfDutyBudget.advance(now);mRfAccessPolicy.advance(now);
    const uint32_t required=estimatedTxAirtimeMs(32,normal2WStartPreamble());
    return mRfAccessPolicy.retryAfter(mRfDutyBudget,IOHC_FREQ_2,required,now);
}

void IoHomeController::resetDutyToBuildDefault() {
    mRfAccessPolicy.resetToDefault();
#ifdef OPENKNX_DEBUG
    logInfoP("RF default=BenchUnlimited (debug build); duty/CCA/LBT/quotas always bypassed; accounting retained");
#endif
}
bool IoHomeController::enableBenchDuty(bool confirmed) {
    const bool enabled=mRfAccessPolicy.bench(millis(),confirmed);
    if(enabled)logInfoP("Debug build: RF limits always bypassed; accounting retained across policy resets");
    return enabled;
}

RadioError IoHomeController::startDiagnosticTransmit(const uint8_t *data,uint8_t len,uint16_t preamble,uint32_t hz,bool blocking)
{
    const auto prep=configureTxRadio(preamble,&hz);
    return prep==RadioError::None?startControllerTransmit(data,len,blocking):prep;
}

const IoHomeBatteryDiagnostic &IoHomeController::batteryDiagnostic(uint8_t channel)const
{
    static const IoHomeBatteryDiagnostic empty{};
    if(channel>=16)return empty;
    const auto &d=mBatteryDiagnostics[channel];
    return d.node&&sampleIdentityMatches(channel,d.node,d.key,d.revision)?d:empty;
}
void IoHomeController::observeBatteryDiagnostic(const IoHomeQueueEntry &entry,IoHomeBatteryDiagnostic::State state)
{
    if(!entry.active||!entry.batteryDiagnostic||entry.sourceChannelIndex>=16)return;
    auto &d=mBatteryDiagnostics[entry.sourceChannelIndex];
    if(!d.matches(entry.destNodeId,entry.managementKey,entry.productContextRevision)||
       (entry.objectReadToken&&entry.objectReadToken!=d.token))return;
    d.observe(state,millis());
    if(state==IoHomeBatteryDiagnostic::State::DutyBlocked) {
        d.requiredMs=mRfNextAirtimeMs[IoHomeDutyBudget::band(IOHC_FREQUENCIES[mCurrentFreqIdx])];
        const uint32_t hz=IOHC_FREQUENCIES[mCurrentFreqIdx],used=mRfDutyBudget.used(hz),limit=IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(hz));
        d.remainingMs=used<limit?limit-used:0;
        d.retryAfterMs=mRfAccessPolicy.retryAfter(mRfDutyBudget,hz,d.requiredMs,millis());
        logInfoP("Battery diagnostic reason=%s_duty_blocked requiredMs=%lu remainingMs=%lu retryAfterMs=%lu",
            d.action==6?"battery_probe06":d.action==9?"battery_probe09":"battery_objects",(unsigned long)d.requiredMs,(unsigned long)d.remainingMs,(unsigned long)d.retryAfterMs);
    }
    logInfoP("Battery diagnostic ch=%u action=%s state=%s rfAccepted=%lu requiredMs=%lu remainingMs=%lu retryAfterMs=%lu; queue acceptance is not RF completion",
        entry.sourceChannelIndex+1,d.action==6?"battery_probe06":d.action==9?"battery_probe09":"battery_objects",
        d.resultName(),(unsigned long)d.rfAcceptedCount,(unsigned long)d.requiredMs,
        (unsigned long)d.remainingMs,(unsigned long)d.retryAfterMs);
}
void IoHomeController::printBatteryDiagnostic(uint8_t channel)
{
    [[maybe_unused]] const auto &d=batteryDiagnostic(channel);
    logInfoP("Battery diagnostic ch=%u lastProbeResult=%s pending=%u lastProbeRfAttempt=%lu rfStarted=%u rfCompleted=%u replyReceived=%u rfAccepted=%lu retryAfterMs=%lu resultAgeMs=%lu",
        channel+1,d.resultName(),d.result==IoHomeBatteryDiagnostic::State::Queued||d.result==IoHomeBatteryDiagnostic::State::RfStarted,
        (unsigned long)d.lastRfAttemptMs,d.rfStarted,d.rfCompleted,d.replyReceived,(unsigned long)d.rfAcceptedCount,
        (unsigned long)d.retryAfterMs,d.node?(unsigned long)(millis()-d.resultMs):0);
    [[maybe_unused]] const uint16_t objects[]={0xA601,0xA607,0xA60E,9,0x4003};
    if(!d.action)for(unsigned i=0;i<5;++i)logInfoP("  object=%04X state=%s",objects[i],IoHomeBatteryDiagnostic::name(d.objects[i]));
}

bool IoHomeController::atlanticPullOffered(uint8_t channel) const
{
    const auto *target=mModule?mModule->getChannel(channel):nullptr;
    return target && !target->is1W() && !target->isPaired() && !target->getNodeId() &&
        mAtlanticPullOffer.node && mAtlanticPullOffer.owner==mOwnNodeId &&
        uint32_t(millis()-mAtlanticPullOffer.observedMs)<180000U &&
        (mAtlanticPullOffer.channel==0xFF || mAtlanticPullOffer.channel==channel);
}
void IoHomeController::offerAtlanticPull(uint32_t node,uint8_t channel)
{
    mAtlanticPullOffer.node=node;mAtlanticPullOffer.owner=mOwnNodeId;
    mAtlanticPullOffer.observedMs=millis();mAtlanticPullOffer.channel=channel;
    logInfoP("Pairing: Atlantic 1023/0 pairing node %06X detected; no key transfer or assignment. Select an empty 2W channel and explicitly run iohcNN pair2w-exp pull-atlantic %06X",node,node);
}

bool IoHomeController::startAtlanticPairing(uint8_t channel,uint32_t peer)
{
    auto *ch=mModule&&channel<16?mModule->getChannel(channel):nullptr;
    if(!ch||ch->is1W()||ch->isPaired()||peer>0xFFFFFF||!idleForManagedOperation()||
       !mModule->managementRequestsAllowed())return false;
    if(!startPairingExperimental(channel,peer,Pairing2WMode::AtlanticPull))return false;
    mAtlantic={};if(++mNextAtlanticSession==0)++mNextAtlanticSession;
    mAtlantic.status.session=mNextAtlanticSession;mAtlantic.status.channel=channel;
    mAtlantic.status.stage=AtlanticStage::Discovering;mAtlantic.gateway=mOwnNodeId;
    mAtlantic.startedMs=millis();mAtlantic.revision=ch->productContextRevision();
    mAtlantic.channelNode=ch->getNodeId();std::memcpy(mAtlantic.channelKey,ch->getEncryptionKey(),16);
    std::memcpy(mAtlantic.globalKey,mSystemKey,16);return true;
}

bool IoHomeController::atlanticContextMatches() const
{
    if(!mModule||!mAtlantic.status.session||mAtlantic.gateway!=mOwnNodeId||
       std::memcmp(mAtlantic.globalKey,mSystemKey,16)||uint32_t(millis()-mAtlantic.startedMs)>180000)return false;
    const auto *ch=mModule->getChannel(mAtlantic.status.channel);
    if(!ch||ch->is1W()||ch->productContextRevision()!=mAtlantic.revision)return false;
    if(mAtlantic.manualScan)return ch->isPaired()&&IoHomeHeating::actuator(ch->getProtocolIdentity())&&
        ch->getNodeId()==mAtlantic.status.heaterNode&&!std::memcmp(ch->getEncryptionKey(),mAtlantic.key,16);
    return !ch->isPaired() && ch->getNodeId()==mAtlantic.channelNode && !std::memcmp(ch->getEncryptionKey(),mAtlantic.channelKey,16); // no replacement during acquisition
}

void IoHomeController::stopAtlantic(AtlanticStage stage,const char *reason)
{
    mAtlantic.status.stage=stage;mAtlantic.status.reason=reason;mAtlantic.keyProven=false;
    std::memset(mAtlantic.key,0,sizeof(mAtlantic.key));
    if(mCurrentCmd.atlanticToken || mState==ControllerState::AtlanticRollCallWait ||
       (mPairing2WMode==Pairing2WMode::AtlanticPull && isPairDiagnosticState(mState))){
        mCurrentCmd.active=false;mRadio.standby();startReceive();mState=ControllerState::Idle;
        std::memset(mPairPulledKey,0,sizeof(mPairPulledKey));
    }
}
void IoHomeController::cancelAtlantic()
{
    invalidateImmediateReply();
    stopAtlantic(AtlanticStage::Cancelled,"cancelled");
    std::memset(mPairPulledKey,0,sizeof(mPairPulledKey));
    std::memset(mPairPullAuthChallenge,0,sizeof(mPairPullAuthChallenge));
    mPairPulledKeyFrame.init();
}

bool IoHomeController::queueAtlanticProbe(uint32_t node)
{
    if(!mAtlantic.keyProven||!atlanticContextMatches()||!node||node>0xFFFFFF)return false;
    const uint32_t cost=estimatedTxAirtimeMs(13,48)+estimatedTxAirtimeMs(15,authResponsePreamble());
    mRfDutyBudget.advance(millis());
    if(!debugRfLimitsBypassed() && mRfDutyBudget.used(kNormal2WTxFreqHz)+cost>IoHomeDutyBudget::allowance(IoHomeDutyBudget::band(kNormal2WTxFreqHz)))return false;
    IoHomeQueueEntry entry{};entry.destNodeId=node;entry.encKey=mAtlantic.key;
    entry.command=IoHomeCommand::WritePrivate;entry.atlanticToken=mAtlantic.status.session;
    entry.sourceChannelIndex=mAtlantic.status.channel;entry.heatingLength=IoHomeHeating::build(0x0102,false,0,entry.heatingData);
    entry.maxAttempts=1;entry.active=true;
    entry.twoWayTxFreqIdx=frequencyIndexForHz(kNormal2WTxFreqHz);
    if(!queuePush(entry))return false;
    mAtlantic.status.heaterNode=node;mAtlantic.status.stage=AtlanticStage::Probing;
    mAtlantic.status.reason="read_only_max_setpoint_probe";return true;
}

void IoHomeController::finishAtlanticProbe(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result)
{
    if(!entry.atlanticToken||entry.atlanticToken!=mAtlantic.status.session)return;
    if(!atlanticContextMatches()){stopAtlantic(AtlanticStage::Failed,"identity_changed");return;}
    if(result==IoHomeCommandExchangeResult::Completed){
        IoHomeHeating::Value value;
        if(IoHomeHeating::decodeReply(entry.heatingData,entry.heatingLength,mRxFrame.data,mRxFrame.dataLen,value)&&value.valid){
            if(!mAtlantic.identity.valid){
                // This scoped inference is supported by AGILIA's proven key
                // plus independently authenticated read-only +1 response.
                mAtlantic.identity.valid=true;mAtlantic.identity.fullMetadata=false;
                mAtlantic.identity.profile=52;mAtlantic.identity.subProfile=1;mAtlantic.identity.manufacturerId=12;
                mAtlantic.identity.powerSaveMode=IoHomePowerMode::AlwaysAlive;
                mAtlantic.identity.powerSaveModeRaw=IOHC_POWER_SAVE_ALWAYS_ALIVE;
            }
            mAtlantic.identity.ioAddress=entry.destNodeId;
            mAtlantic.status.stage=AtlanticStage::HeaterVerified;
            mAtlantic.status.reason="heater_address_verified_not_assigned";return;
        }
    }
    if(mLastTxDutyDenied){mAtlantic.status.stage=AtlanticStage::KeyVerified;mAtlantic.status.reason="quota_blocked";mAtlantic.nextActionMs=millis()+1000;return;}
    mAtlantic.identity={};mAtlantic.status.stage=AtlanticStage::RollCall;
    mAtlantic.status.reason=mAtlantic.status.rollcallAttempts?"candidate_read_not_verified":"no_heater_at_plus_one";
    mAtlantic.nextActionMs=millis()+100;
}

bool IoHomeController::assignAtlanticHeater(uint8_t channel,uint32_t session)
{
    if(channel>=16||channel!=mAtlantic.status.channel||session!=mAtlantic.status.session||
       mAtlantic.manualScan||!mAtlantic.keyProven||mAtlantic.status.stage!=AtlanticStage::HeaterVerified||
       !atlanticContextMatches()||!idleForManagedOperation()||!mModule->managementRequestsAllowed()||
       !IoHomeHeating::actuator(mAtlantic.identity))return false;
    auto *ch=mModule->getChannel(channel);
    if(!mModule->persistTwoWayAssignment(channel,mAtlantic.status.heaterNode,mAtlantic.key,mAtlantic.identity)){
        mAtlantic.status.reason="persistence_failed_not_assigned";return false;
    }
    ch->setNodeId(mAtlantic.status.heaterNode);ch->setEncryptionKey(mAtlantic.key);
    ch->clearProtocolIdentity();ch->onProtocolIdentity(mAtlantic.status.heaterNode,mAtlantic.identity);
    openknx.flash.save(true);
    stopAtlantic(AtlanticStage::Persisted,"persisted_after_explicit_channel_assignment");
    // First measured value is requested separately; no synthetic startup state.
    requestHeatingRegister(ch,0x0115);return true;
}

void IoHomeController::serviceAtlantic()
{
    const auto stage=mAtlantic.status.stage;
    if(stage==AtlanticStage::None||stage==AtlanticStage::Cancelled||stage==AtlanticStage::Persisted||
       stage==AtlanticStage::Refused||stage==AtlanticStage::NotProven||stage==AtlanticStage::Timeout||stage==AtlanticStage::Failed)return;
    if(!atlanticContextMatches()){
        const bool expired=uint32_t(millis()-mAtlantic.startedMs)>180000;
        const char *reason=expired?(!strcmp(mAtlantic.status.reason,"quota_blocked")?"session_expired_quota_blocked":"session_expired"):"identity_changed";
        stopAtlantic(expired?AtlanticStage::Timeout:AtlanticStage::Failed,reason);return;
    }
    if(mAtlantic.nextActionMs && int32_t(millis()-mAtlantic.nextActionMs)<0)return;
    if(mState!=ControllerState::Idle||mCurrentCmd.active||!queueEmpty())return;
    if(stage==AtlanticStage::KeyVerified){
        if(!queueAtlanticProbe(mAtlantic.status.heaterNode)){mAtlantic.status.reason="quota_blocked";mAtlantic.nextActionMs=millis()+1000;}
        return;
    }
    if(stage!=AtlanticStage::RollCall)return;
    // Drain discovered candidates one at a time, after a full RX window. Other
    // responders remain staged; a spoofed 2B cannot terminate the search.
    if(!mAtlantic.manualScan && mAtlantic.candidateNext<mAtlantic.candidateCount){
        const uint32_t node=mAtlantic.candidates[mAtlantic.candidateNext];
        const auto *identity=protocolIdentityForIoAddress(node);
        if(!identity||!IoHomeHeating::actuator(*identity)){++mAtlantic.candidateNext;return;}
        mAtlantic.identity=*identity;
        if(queueAtlanticProbe(node))++mAtlantic.candidateNext;
        else {mAtlantic.status.reason="quota_blocked";mAtlantic.nextActionMs=millis()+1000;}
        return;
    }
    const uint8_t attempt=mAtlantic.status.rollcallAttempts;
    if(attempt>=6){
        if(mAtlantic.manualScan&&selectSavedHeatingKey())return;
        stopAtlantic(mAtlantic.manualScan?AtlanticStage::None:AtlanticStage::Failed,
            mAtlantic.manualScan?"saved_key_scan_complete":mAtlantic.status.candidateOverflow?"candidate_capacity_exceeded":"silent_after_6_attempts");return;
    }
    static constexpr uint32_t channels[]={IOHC_FREQ_2,IOHC_FREQ_1,IOHC_FREQ_3};
    const uint32_t frequency=channels[attempt%3];const bool lowPower=attempt<3;
    const uint16_t preamble=lowPower?1024:48;
    TwoWayDiscoveryFrameOptions options;options.command=IoHomeCommand::DiscoverSPERequest;
    options.destination=0x00003B;options.lowPower=lowPower;options.ackCapable=lowPower;options.preamble=preamble;
    IoHomeFrame frame;if(!buildTwoWayDiscoveryFrame(frame,mOwnNodeId,options,mAtlantic.key)){
        stopAtlantic(AtlanticStage::Failed,"rollcall_build_error");return;
    }
    mTxLen=frame.serialize2W(mTxBuffer,sizeof(mTxBuffer));if(!mTxLen){stopAtlantic(AtlanticStage::Failed,"rollcall_build_error");return;}
    mRfDutyBudget.advance(millis());
    if(!debugRfLimitsBypassed() && !mRfDutyBudget.admits(frequency,estimatedTxAirtimeMs(mTxLen,preamble))){
        mAtlantic.status.reason="quota_blocked";mAtlantic.nextActionMs=millis()+1000;return;
    }
    const auto prepared=configureTxRadio(preamble,&frequency);
    if(prepared==RadioError::Busy){mAtlantic.status.reason="radio_busy";mAtlantic.nextActionMs=millis()+100;return;}
    if(prepared!=RadioError::None){stopAtlantic(AtlanticStage::Failed,"radio_error");return;}
    const auto sent=startControllerTransmit(mTxBuffer,mTxLen);
    if(sent==RadioError::Busy||sent==RadioError::DutyCycleExceeded){mAtlantic.status.reason=sent==RadioError::Busy?"lbt_or_radio_busy":"quota_blocked";mAtlantic.nextActionMs=millis()+100;return;}
    if(sent!=RadioError::None){stopAtlantic(AtlanticStage::Failed,"radio_error");return;}
    ++mAtlantic.status.rollcallAttempts;mAtlantic.status.txHz=frequency;mAtlantic.status.preamble=preamble;mAtlantic.status.ctrl1=frame.ctrlByte1;
    mAtlantic.rxStarted=false;mAtlantic.nextActionMs=0;mStateTimer=millis();mState=ControllerState::AtlanticRollCallWait;
    logInfoP("Atlantic evidence=local_tx pairing_node=%06X scan_pass=%c attempt=%u tx_hz=%lu preamble=%u ctrl1=%02X length=%u airtime_ms=%lu lbt=%s quota=admitted",
        mAtlantic.status.pairingNode,lowPower?'A':'B',attempt+1,(unsigned long)frequency,preamble,frame.ctrlByte1,mTxLen,
        (unsigned long)estimatedTxAirtimeMs(mTxLen,preamble),debugRfLimitsBypassed()?"debug_bypassed":"clear");
}
void IoHomeController::processAtlanticRollCall()
{
    if(!atlanticContextMatches()){stopAtlantic(AtlanticStage::Timeout,"scan_context_expired");return;}
    const auto rx=ensureReceiveAfterTransmit();
    if(rx==RadioError::Busy){
        if(uint32_t(millis()-mStateTimer)>currentTxTimeoutMs())stopAtlantic(AtlanticStage::Failed,"radio_tx_timeout");
        return;
    }
    if(rx!=RadioError::None){stopAtlantic(AtlanticStage::Failed,"radio_rx_error");return;}
    if(!mAtlantic.rxStarted){
        mAtlantic.rxStarted=true;mAtlantic.listenStartedMs=millis();mAtlantic.status.txEndMs=millis();
        mAttemptTxDoneUs=micros();mAttemptTxDoneValid=true;mAttemptRxReadyUs=micros();
        recordTwoWayTrace("tx_done_observed",mQueuedTxFrame,mQueuedTxWireLength);
        recordTwoWayTrace("rx_ready",mQueuedTxFrame,mQueuedTxWireLength);
        logInfoP("Atlantic evidence=local_tx_end_observed attempt=%u tx_end_ms=%lu rx_window_ms=1500 dwell_us=%lu",
            mAtlantic.status.rollcallAttempts,(unsigned long)mAtlantic.status.txEndMs,(unsigned long)mRxScanIntervalUs);
    }
    // An IRQ/packet arriving after the main RX check must be consumed before a retune.
    if(mRadio.isPacketAvailable())return;
    serviceBackgroundRxScan();
    if(uint32_t(millis()-mAtlantic.listenStartedMs)>=1500){mState=ControllerState::Idle;mAtlantic.nextActionMs=0;startReceive();}
}
void IoHomeController::processAtlanticRollCallFrame()
{
    if(!atlanticContextMatches()||!mAtlantic.rxStarted||uint32_t(millis()-mAtlantic.listenStartedMs)>1500||
       mRxFrame.commandId!=IoHomeCommand::DiscoverSPEResponse||
       (mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)||mRxFrame.getDestNodeId()!=mOwnNodeId||
       mRxFrame.getSrcNodeId()==mAtlantic.status.pairingNode)return;
    auto identity=decodeAcceptedDiscoveryIdentity(mRxFrame.data,mRxFrame.dataLen);
    if(!IoHomeHeating::actuator(identity)||getAddressClass(mRxFrame.getSrcNodeId())!=IoHomeAddressClass::Unicast)return;
    mAtlantic.status.lastRxHz=IOHC_FREQUENCIES[mLastResponseFreqIdx];mAtlantic.status.responseAgeMs=millis()-mAtlantic.listenStartedMs;
    logInfoP("Atlantic evidence=discovery_only pairing_node=%06X rollcall_heater=%06X scan_pass=%c attempt=%u tx_hz=%lu rx_hz=%lu response_age_ms=%lu rssi=%d",
        mAtlantic.status.pairingNode,mRxFrame.getSrcNodeId(),mAtlantic.status.rollcallAttempts<=3?'A':'B',mAtlantic.status.rollcallAttempts,
        (unsigned long)mAtlantic.status.txHz,(unsigned long)mAtlantic.status.lastRxHz,(unsigned long)mAtlantic.status.responseAgeMs,mRadio.lastRssi());
    if(mAtlantic.manualScan){
        if(mRxFrame.getSrcNodeId()==mAtlantic.status.heaterNode)mAtlantic.status.reason="saved_key_rollcall_reply";
        return;
    }
    identity.ioAddress=mRxFrame.getSrcNodeId();rememberProtocolIdentity(identity.ioAddress,identity);
    for(uint8_t i=0;i<mAtlantic.candidateCount;++i)if(mAtlantic.candidates[i]==identity.ioAddress)return;
    if(mAtlantic.candidateCount==16){if(mAtlantic.status.candidateOverflow<255)++mAtlantic.status.candidateOverflow;return;}
    mAtlantic.candidates[mAtlantic.candidateCount++]=identity.ioAddress;
    mAtlantic.status.reason="heater_discovered_read_proof_pending";
}

bool IoHomeController::selectSavedHeatingKey()
{
    for(uint8_t c=mAtlantic.scanNext;c<16;++c){
        mAtlantic.scanNext=c+1;auto *ch=mModule->getChannel(c);
        if(!ch||ch->is1W()||!ch->isPaired()||!IoHomeHeating::actuator(ch->getProtocolIdentity()))continue;
        bool duplicate=false;
        for(uint8_t previous=0;previous<c;++previous){auto *p=mModule->getChannel(previous);
            if(p&&!p->is1W()&&p->isPaired()&&IoHomeHeating::actuator(p->getProtocolIdentity())&&
               !std::memcmp(p->getEncryptionKey(),ch->getEncryptionKey(),16)){duplicate=true;break;}}
        if(duplicate)continue;
        mAtlantic.status.channel=c;mAtlantic.status.heaterNode=ch->getNodeId();mAtlantic.revision=ch->productContextRevision();
        std::memcpy(mAtlantic.key,ch->getEncryptionKey(),16);mAtlantic.status.rollcallAttempts=0;
        mAtlantic.status.stage=AtlanticStage::RollCall;mAtlantic.candidateCount=mAtlantic.candidateNext=0;mAtlantic.nextActionMs=0;return true;
    }
    return false;
}
bool IoHomeController::scanSavedHeatingKeys()
{
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation())return false;
    mAtlantic={};mAtlantic.manualScan=true;mAtlantic.gateway=mOwnNodeId;mAtlantic.startedMs=millis();
    if(++mNextAtlanticSession==0)++mNextAtlanticSession;mAtlantic.status.session=mNextAtlanticSession;
    std::memcpy(mAtlantic.globalKey,mSystemKey,16);
    if(selectSavedHeatingKey())return true;stopAtlantic(AtlanticStage::None,"no_saved_heating_keys");return false;
}
const char *IoHomeController::atlanticStageName(AtlanticStage stage)
{
    static const char *names[]={"none","discovering","discovered_pairing_node","key_verified","probing_heater","rollcall",
        "actuator_address_verified","assigned_and_persisted","refused","not_proven","timeout","cancelled","failed"};
    const auto i=static_cast<unsigned>(stage);return i<sizeof(names)/sizeof(names[0])?names[i]:"unknown";
}
void IoHomeController::printAtlanticStatus() const
{
    const auto &status=mAtlantic.status;
    logInfoP("Atlantic scan_pass=%c tx_hz=%lu rx_hz=%lu preamble=%u ctrl1=%02X tx_end_observed_ms=%lu response_age_ms=%lu candidate_overflow=%u evidence=local_observation",
        status.rollcallAttempts<=3?'A':'B',(unsigned long)status.txHz,(unsigned long)status.lastRxHz,status.preamble,status.ctrl1,
        (unsigned long)status.txEndMs,(unsigned long)status.responseAgeMs,status.candidateOverflow);
    logInfoP("Atlantic stage=%s session=%lu channel=%u pairingNode=%06X heaterNode=%06X proofAttempts=%u rollcallAttempts=%u reason=%s",
        atlanticStageName(status.stage),(unsigned long)status.session,unsigned(status.channel+1),status.pairingNode,status.heaterNode,
        status.proofAttempts,status.rollcallAttempts,status.reason);
}

// Issue #209: truncated scheduling observations, not complete RF captures.
// https://github.com/laberning/home_io_control/issues/209
bool IoHomeController::remoteSettleIdentityValid(const RemoteSettleGroup &g) const
{
    if(!g.mask||g.gateway!=mOwnNodeId||std::memcmp(g.systemKey,mSystemKey,16)||(g.linkedMap&&g.mappingHash!=linkedRemoteMapHash()))return false;
    for(uint8_t i=0;i<16;++i)if(g.mask&(1U<<i))
        if(!sampleIdentityMatches(i,g.members[i].node,g.members[i].key,g.members[i].revision))return false;
    return true;
}
bool IoHomeController::configureRemoteSettling(uint8_t index,uint16_t mask,uint16_t quietMs)
{
    if(index>=4||!mModule)return false;
    if(!mask){if(mRemoteSettling)mRemoteSettling[index]={};return true;}
    if((mask&(mask-1))==0||quietMs<500||quietMs>30000)return false;
    RemoteSettleGroup candidate;candidate.mask=mask;candidate.quietMs=quietMs;candidate.gateway=mOwnNodeId;
    std::memcpy(candidate.systemKey,mSystemKey,16);
    for(uint8_t i=0;i<16;++i)if(mask&(1U<<i)){
        auto *ch=mModule->getChannel(i);if(!ch||!ch->isPaired()||ch->is1W()||!ch->allowsActuatorControls())return false;
        candidate.members[i].node=ch->getNodeId();candidate.members[i].revision=ch->productContextRevision();
        std::memcpy(candidate.members[i].key,ch->getEncryptionKey(),16);
    }
    if(!mRemoteSettling)mRemoteSettling.reset(new(std::nothrow) RemoteSettleGroup[4]);
    if(!mRemoteSettling)return false;mRemoteSettling[index]=candidate;return true;
}
bool IoHomeController::settleRemoteActivity(uint32_t source)
{
    if(!mRemoteSettling||!mModule||mPassiveMode)return false;
    const auto *remote=mModule->remoteMap().findRemote(source);if(!remote)return false;
    bool matched=false;const uint32_t now=(mRxFrame.ctrlByte0&IOHC_CTRL0_MODE_1W)?mLastRxReadMs:uint32_t(millis());
    for(uint8_t g=0;g<4;++g){auto &group=mRemoteSettling[g];
        if(!group.mask)continue;if(!remoteSettleIdentityValid(group)){group={};continue;}
        bool linked=false;for(uint8_t i=0;i<16;++i)if(group.mask&(1U<<i))
            for(uint8_t j=0;j<remote->linkCount;++j)linked=linked||remote->linkedDevices[j]==group.members[i].node;
        if(!linked)continue;matched=true;
        if(!group.pending){group.firstMs=now;group.pending=true;}
        group.lastMs=now;
    }
    return matched;
}
void IoHomeController::serviceRemoteSettling()
{
    if(!mRemoteSettling)return;const uint32_t now=millis();
    for(uint8_t g=0;g<4;++g){auto &group=mRemoteSettling[g];if(!group.mask)continue;
        if(!remoteSettleIdentityValid(group)){group={};continue;}
        if(!group.pending)continue;
        if(mManagedRfObserved&&int32_t(mLastManagedRfMs-group.lastMs)>0)group.lastMs=mLastManagedRfMs;
        if(uint32_t(now-group.firstMs)>=600000U){group.pending=false;continue;}
        if((group.dispatched&&uint32_t(now-group.dispatchedMs)<60000U)||mPassiveMode||mRadio.isPacketAvailable()||mCurrentCmd.active||
           mState!=ControllerState::Idle||!queueEmpty()||uint32_t(now-group.lastMs)<group.quietMs)continue;
        group.pending=false;group.dispatched=true;group.dispatchedMs=now;
        // Reuse the channel's existing epoch/backoff/low-power policy and queue.
        // Include members whose own remote was NOT heard during half-duplex TX.
        for(uint8_t i=0;i<16;++i)if(group.mask&(1U<<i))mModule->getChannel(i)->scheduleStatusPoll(1,true);
    }
}

// https://github.com/laberning/home_io_control/issues/163#issuecomment-6662545548
bool IoHomeController::enableChallengeTiming(bool enabled)
{
    if(mState!=ControllerState::Idle||mCurrentCmd.active)return false;
    if(!enabled){mChallengeTimings.reset();mChallengeTimingCount=0;return true;}
    if(!mChallengeTimings)mChallengeTimings.reset(new(std::nothrow) ChallengeTiming[8]);
    if(!mChallengeTimings)return false;mChallengeTimingCount=0;return true;
}
void IoHomeController::printChallengeTiming()const
{
    if(!mChallengeTimings){logInfoP("Challenge timing disabled");return;}
    const uint32_t first=mChallengeTimingCount>8?mChallengeTimingCount-8:0;
    for(uint32_t i=first;i<mChallengeTimingCount;++i){const auto &t=mChallengeTimings[i%8];
        logInfoP("Challenge timing peer=%06lX freq_idx=%u rx_read_us=%lu hmac_start_us=%lu hmac_end_us=%lu prep_start_us=%lu prep_end_us=%lu prep_result=%d tx_request_us=%lu tx_accepted_us=%lu tx_result=%d tx_done_observed_us=%lu flags=%u/%u/%u/%u/%u cached_irq=%04X first_preamble_symbol=unknown busy_standby_cca_irq_edge_times=unknown",
            (unsigned long)t.peer,t.frequency,(unsigned long)t.rxReadUs,(unsigned long)t.hmacStartUs,(unsigned long)t.hmacEndUs,
            (unsigned long)t.prepareStartUs,(unsigned long)t.prepareEndUs,int(t.prepareResult),(unsigned long)t.txRequestUs,
            (unsigned long)t.txAcceptedUs,int(t.txResult),(unsigned long)t.txDoneObservedUs,t.hmacRecorded,t.prepareRecorded,t.txRequested,t.txAccepted,t.txDoneObserved,t.cachedIrq);
        logInfoP("Challenge answer_us_valid=%u answer_us=%lu rx_rearmed_us=%lu start=complete_packet_read_return end=successful_rx_rearm_return physical_edges=unknown",
            t.rxRearmed&&t.txDoneObserved,static_cast<unsigned long>(t.rxRearmed&&t.txDoneObserved?uint32_t(t.rxRearmedUs-t.rxReadUs):0),
            (unsigned long)t.rxRearmedUs);
    }
}

// https://github.com/laberning/home_io_control/issues/187#issuecomment-6655235183
bool IoHomeController::startPairingOnDiscoveryChannel(uint8_t channel,uint32_t peer)
{
    auto *ch=mModule?mModule->getChannel(channel):nullptr;
    if(!ch||ch->is1W()||ch->isPaired()||peer>0xFFFFFF||getAddressClass(peer)!=IoHomeAddressClass::Unicast)return false;
    if(!startPairing(channel,peer))return false;
    mPairDirectedRxChannel=true;mPairDirectedRxFrequency=0xFF;return true;
}
uint32_t IoHomeController::pairingDirectedTxFrequency()const
{
    return mPairDirectedRxChannel&&isPairDiagnosticState(mState)&&mPairingKnownNodeId&&
        mDiscoveredNodeId==mPairingKnownNodeId&&mPairDirectedRxFrequency<IOHC_NUM_FREQUENCIES?
        IOHC_FREQUENCIES[mPairDirectedRxFrequency]:kNormal2WTxFreqHz;
}

#include "IoHomeSolarSensors.inc"

#include "IoHomeAtlanticActions.inc"
#include "IoHomeApplianceReadings.inc"
#include "IoHomeNaiaControl.inc"

uint32_t IoHomeController::linkedRemoteMapHash()const {
    uint32_t value=2166136261U;if(!mModule)return value;
    const auto mix=[&](uint32_t input){for(uint8_t b=0;b<4;++b)value=(value^uint8_t(input>>(b*8)))*16777619U;};
    for(uint8_t i=0;i<IOHC_REMOTE_MAX_ENTRIES;++i)if(const auto *remote=mModule->remoteMap().entry(i)){
        mix(remote->address);mix(remote->linkCount);for(uint8_t b:remote->key)mix(b);
        for(uint8_t j=0;j<remote->linkCount;++j)mix(remote->linkedDevices[j]);
    }
    return value;
}
bool IoHomeController::configureLinkedRemoteSettling(uint16_t quietMs) {
    if(!quietMs)return configureRemoteSettling(0,0,0);if(!mModule)return false;uint16_t mask=0;
    for(uint8_t r=0;r<IOHC_REMOTE_MAX_ENTRIES;++r)if(const auto *remote=mModule->remoteMap().entry(r))
        for(uint8_t l=0;l<remote->linkCount;++l)for(uint8_t c=0;c<16;++c){auto *ch=mModule->getChannel(c);
            if(ch&&ch->isPaired()&&!ch->is1W()&&ch->allowsActuatorControls()&&ch->getNodeId()==remote->linkedDevices[l])mask|=1U<<c;
        }
    if(!mask||(mask&(mask-1))==0||!configureRemoteSettling(0,mask,quietMs))return false;
    mRemoteSettling[0].linkedMap=true;mRemoteSettling[0].mappingHash=linkedRemoteMapHash();return true;
}

bool IoHomeController::controllerImportContextMatches()const
{
    if(!mModule||mOwnNodeId!=mControllerImport.localNode()||twoWayIdentityCollision()||
       std::memcmp(mSystemKey,mControllerImportSystemKey,16))return false;
    const auto *channel=channelForNode(mControllerImport.memberNode());
    const auto *identity=channel?&channel->getProtocolIdentity():protocolIdentityForIoAddress(mControllerImport.memberNode());
    if(!identity||!identity->valid||ioHomeProductSemanticIdentityChanged(*identity,mControllerImportMemberIdentity))return false;
    if(mControllerImportMemberChannel<16) {
        const auto *bound=mModule->getChannel(mControllerImportMemberChannel);
        if(!bound||bound->getNodeId()!=mControllerImport.memberNode()||bound->productContextRevision()!=mControllerImportRevision)return false;
    }
    return true;
}

bool IoHomeController::startControllerKeyPull(uint8_t spare,uint32_t hub,uint32_t member,const IoHomeProtocolIdentity *declaredController,bool confirmed)
{
    const auto selected=declaredController?*declaredController:IoHomeProtocolIdentity{};
    if(declaredController&&(!confirmed||!declaredController->valid||declaredController->ioAddress!=hub||
       declaredController->nodeClass!=IoHomeNodeClass::Controller||declaredController->profile!=1023||
       declaredController->powerSaveMode==IoHomePowerMode::Unknown))return false;
    if(!mModule||!mModule->managementRequestsAllowed()||!idleForManagedOperation()||mControllerImportNext==UINT32_MAX||
       getAddressClass(hub)!=IoHomeAddressClass::Unicast||getAddressClass(member)!=IoHomeAddressClass::Unicast||
       !mOwnNodeId||twoWayIdentityCollision()||hub==member||hub==mOwnNodeId||member==mOwnNodeId)return false;
    auto *channel=channelForNode(member);
    const auto *identity=channel?&channel->getProtocolIdentity():protocolIdentityForIoAddress(member);
    if(!identity||!identity->valid||identity->ioAddress!=member||identity->profile==1023)return false;
    const auto *empty=mModule->getChannel(spare);
    if(!empty||empty->getNodeId()||empty->isPaired()||empty->is1W())return false;
    if(!startPairingExperimental(spare,hub,Pairing2WMode::PullKey))return false;
    mControllerImportMemberIdentity=*identity;mControllerImportMemberChannel=channel?channelIndexFor(channel):0xFF;
    mControllerImportRevision=channel?channel->productContextRevision():0;
    std::memcpy(mControllerImportSystemKey,mSystemKey,16);mControllerImportTxPending=false;
    if(!mControllerImport.begin(++mControllerImportNext,mOwnNodeId,hub,member,millis())){cancelPairing();return false;}
    if(declaredController){mPairProtocolIdentity=selected;mPairDeclaredIdentity=true;mDiscoveredNodeId=hub;mState=ControllerState::PairSendLaunchKeyTransfer;}
    logInfoP("Controller key pull session=%lu peer=%06X member=%06X candidate_temporary=1 assignment=none",(unsigned long)mControllerImport.token(),hub,member);
    return true;
}

void IoHomeController::cancelControllerKeyPull()
{
    const bool active=mControllerImport.active();
    if(mControllerImport.stage()==IoHomeControllerKeyImport::Stage::Pulling)cancelPairing();
    mControllerImport.cancel();
    if(active){mRadio.standby();mControllerImportTxPending=false;startReceive();}
    std::memset(mControllerImportSystemKey,0,16);
}

bool IoHomeController::commitControllerKeyPull(uint32_t session)
{
    uint8_t key[16]{};
    if(!controllerImportContextMatches()||mControllerImport.expired(millis())||session!=mControllerImport.token()||
       !mControllerImport.copyVerifiedKey(key))return false;
    const bool durable=mModule->persistVerifiedControllerKey(mControllerImport,session);
    if(durable){mControllerImport.committed();setSystemKey(key);}
    else mControllerImport.fail();
    std::memset(key,0,16);std::memset(mControllerImportSystemKey,0,16);
    return durable;
}

void IoHomeController::printControllerKeyPull()const
{
    logInfoP("Controller key pull session=%lu stage=%u gateway=%06X peer=%06X member=%06X key_display=disabled assignment=none",
        (unsigned long)mControllerImport.token(),unsigned(mControllerImport.stage()),mOwnNodeId,
        mControllerImport.peerNode(),mControllerImport.memberNode());
}

void IoHomeController::serviceControllerKeyPull()
{
    using Stage=IoHomeControllerKeyImport::Stage;
    const auto stage=mControllerImport.stage();
    if(!mControllerImport.active()&&stage!=Stage::Verified)return;
    if(!controllerImportContextMatches()||mControllerImport.expired(millis())) {
        if(stage==Stage::Pulling)cancelPairing();
        mControllerImport.timeout();mRadio.standby();mControllerImportTxPending=false;startReceive();return;
    }
    if(stage==Stage::Pulling)return;
    // A foreground movement/STOP cancels commissioning before its next RF leg.
    for(uint8_t i=mQueueTail;i!=mQueueHead;i=(i+1)%IOHC_CMD_QUEUE_SIZE)
        if(!mCmdQueue[i].background){cancelControllerKeyPull();return;}
    if(stage==Stage::Verified)return;
    if(mControllerImportTxPending) {
        if(mRadio.state()==RadioState::Transmitting&&!mRadio.isTxDone())return;
        const auto rx=startReceive();if(rx==RadioError::Busy)return;
        mControllerImportTxPending=false;
        if(rx!=RadioError::None)mControllerImport.fail();
        return;
    }
    if(uint32_t(millis()-mControllerImport.phaseTime())>1500U){mControllerImport.timeout();return;}
    if(stage!=Stage::MemberRequest&&stage!=Stage::MemberChallenge)return;
    IoHomeFrame request;request.init();request.setSrcNode(mOwnNodeId);request.setDestNode(mControllerImport.memberNode());
    uint8_t frequency=frequencyIndexForHz(IOHC_FREQ_2);uint16_t preamble=normal2WStartPreamble();
    if(stage==Stage::MemberRequest) {
        request.setStart2W();request.commandId=IoHomeCommand::NodeVerifyRequest;
        const bool low=mControllerImportMemberIdentity.powerSaveMode!=IoHomePowerMode::AlwaysAlive;
        request.setLowPower(low);if(low)preamble=mLowPower2WWakePreamble;
    } else {
        request.commandId=IoHomeCommand::ChallengeRequest;request.dataLen=6;
        const auto *challenge=mControllerImport.challenge();if(!challenge){mControllerImport.fail();return;}
        std::memcpy(request.data,challenge,6);frequency=mControllerImport.channel();preamble=mRadio.defaultResponsePreamble();
    }
    if(frequency>=IOHC_NUM_FREQUENCIES){mControllerImport.fail();return;}
    const auto prep=configureTxRadio(preamble,&IOHC_FREQUENCIES[frequency]);
    if(prep==RadioError::Busy)return;
    if(prep!=RadioError::None){mControllerImport.fail();return;}
    uint8_t buffer[IOHC_FRAME_BUFFER_SIZE];const auto length=request.serialize2W(buffer,sizeof(buffer));
    const auto tx=length?startControllerTransmit(buffer,length):RadioError::InvalidParam;
    if(tx==RadioError::Busy)return;
    if(tx!=RadioError::None){mControllerImport.fail();return;}
    mControllerImportTxPending=true;
    if(stage==Stage::MemberRequest)mControllerImport.requestSent(frequency,millis());else mControllerImport.challengeSent(millis());
}

void IoHomeController::processControllerKeyPullFrame()
{
    using Stage=IoHomeControllerKeyImport::Stage;
    if(mControllerImport.stage()==Stage::MemberReply)mControllerImport.memberReply(mRxFrame,mLastResponseFreqIdx,millis());
    else if(mControllerImport.stage()==Stage::MemberMac) {
        if(mControllerImport.memberProof(mRxFrame,mLastResponseFreqIdx,millis()))
            logInfoP("Controller key pull session=%lu member_proof=authenticated candidate=verified commit=explicit_only",(unsigned long)mControllerImport.token());
    }
}

bool IoHomeController::holdReceiveActivity(uint32_t now,bool preamble,bool sync,uint32_t maximum,uint32_t syncGrace)
{
    const bool held=mRxHold.hold(now,preamble,sync,maximum,syncGrace);
    using D=IoHomeRxHold::Disposition;const auto next=mRxHold.disposition;
    if(next!=mLastRxHoldDisposition){
        if(next==D::PreambleExpired)++mRxScanMeasurements.preambleExpirations;
        if(next==D::SyncExpired)++mRxScanMeasurements.syncExpirations;
    }
    mLastRxHoldDisposition=next;return held;
}
uint32_t IoHomeController::rxRetuneRestarts()const
{
#if defined(RADIO_SX1276)&&!defined(TEST_NATIVE)
    return mRadio.rxRetuneRestarts();
#else
    return 0;
#endif
}

bool IoHomeController::holdIdleReceiveActivity(uint32_t now,bool preamble,bool sync)
{
    const uint32_t chain=std::max<uint32_t>(300000U,IoHomeRxHold::preambleUs(std::max<uint16_t>(IOHC_PREAMBLE_LONG,mLowPower2WWakePreamble)));
    const bool held=mRxHold.holdRenewing(now,preamble,sync,chain,kIsSX1262Radio?2000U:4000U,[this]() {
        const auto saved=mRxHold;
        const auto result=startReceive();
        mRxHold=saved; // rearm clears old IRQs, but the bounded renewal chain survives
        return result==RadioError::None;
    });
    if(mRxHold.disposition!=mLastRxHoldDisposition) {
        if(mRxHold.disposition==IoHomeRxHold::Disposition::PreambleExpired)++mRxScanMeasurements.preambleExpirations;
        if(mRxHold.disposition==IoHomeRxHold::Disposition::SyncExpired)++mRxScanMeasurements.syncExpirations;
    }
    mLastRxHoldDisposition=mRxHold.disposition;return held;
}

void IoHomeController::replayOneWayFrame()
{
    if(mState!=ControllerState::Idle||mCurrentCmd.active||mInboundActive)return;
    IoHomeOneWayInbox::Entry entry;
    if(!mOneWayInbox.pop(entry))return;
    if(uint32_t(millis()-entry.receivedMs)>=30000U){++mOneWayInbox.dropped;return;}
    mRxFrame=entry.frame;mLastRxReadMs=entry.receivedMs;mLastResponseFreqIdx=entry.frequency;
    dispatchRxFrame();
}
