#include "protocol/IoHomeStandaloneDiag.h"
#include "IoHomecontrol.h"
#include "protocol/IoHomeProductValues.h"
#include "ModuleVersionCheck.h"
#include "OpenKNX.h"
#include "knxprod.h"
#include "protocol/IoHomeFrame.h"
#include "protocol/IoHomeCrypto.h"
#include "protocol/IoHomeLogRedaction.h"
#include "protocol/IoHomeProfileRegistry.h"
#include "protocol/IoHomeProductCodecs.h"
#include "protocol/IoHomeProductModes.h"
#include "protocol/IoHomeProductBinding.h"
#include "protocol/IoHomePresentation.h"
#include "protocol/IoHomeProductPresentation.h"
#if defined(RADIO_SX1262)
#include "radio/SX1262DeviceErrors.h"
#include "radio/sx1262Regs-Fsk.h"
#endif
#if defined(RADIO_SX1276)
#include "radio/sx1276Regs-Fsk.h"
#endif

#ifdef ESP32
#include <Preferences.h>
#include <esp_mac.h>
#endif

namespace
{
    constexpr uint8_t kRadioDiagSweepChannelCount = 3;
    constexpr uint8_t kRadioDiagPayload[] = {0xAA, 0x55, 0x12, 0x34};
    constexpr uint32_t kRadioDiagSweepFreqs[kRadioDiagSweepChannelCount] = {IOHC_FREQ_2, IOHC_FREQ_3, IOHC_FREQ_1};
    constexpr uint8_t kRadioDiagSweepChannels[kRadioDiagSweepChannelCount] = {2, 3, 1};
    constexpr uint32_t kRadioDiagTxTestTimeoutMs = 250UL;
    constexpr uint32_t kRadioDiagSweepTimeoutMs = 100UL;
    constexpr uint32_t kRadioDiagSweepFinalTimeoutMs = 250UL;
    constexpr uint32_t kRadioDiagBusyRetryTimeoutMs = 250UL;

#if defined(RADIO_SX1262)
    const char *describeSX1262DeviceErrors(uint16_t iDeviceErrors, char *oBuffer, size_t iBufferSize)
    {
        formatSX1262DeviceErrors(iDeviceErrors, oBuffer, iBufferSize);
        return oBuffer;
    }
#endif

    bool isSpace(char iChar)
    {
        return iChar == ' ' || iChar == '\t';
    }

    bool keyHasNonZeroByte(const uint8_t *iKey, size_t iLen = 16)
    {
        if (!iKey)
            return false;
        for (size_t i = 0; i < iLen; i++)
        {
            if (iKey[i] != 0)
                return true;
        }
        return false;
    }

    const char *keyStateText(const uint8_t *iKey)
    {
        return keyHasNonZeroByte(iKey) ? "set" : "missing";
    }

    std::string metadataHex(const uint8_t *iData, uint8_t iLen)
    {
        static const char kHex[] = "0123456789ABCDEF";
        std::string lResult;
        lResult.reserve(static_cast<size_t>(iLen) * 2U);
        for (uint8_t i = 0; i < iLen; i++)
        {
            lResult.push_back(kHex[(iData[i] >> 4) & 0x0F]);
            lResult.push_back(kHex[iData[i] & 0x0F]);
        }
        return lResult;
    }

    std::string metadataAscii(const uint8_t *iData, uint8_t iLen)
    {
        std::string lResult;
        lResult.reserve(iLen);
        for (uint8_t i = 0; i < iLen; i++)
            lResult.push_back(iData[i] >= 0x20 && iData[i] <= 0x7E
                                  ? static_cast<char>(iData[i])
                                  : '.');
        return lResult;
    }

    const char *discoveryCommandName(TwoWayDiscoveryCommandMode iMode)
    {
        switch (iMode)
        {
        case TwoWayDiscoveryCommandMode::Discover28: return "0x28";
        case TwoWayDiscoveryCommandMode::Discover2E: return "0x2E";
        case TwoWayDiscoveryCommandMode::DiscoverSPE: return "0x2A";
        default: return "auto";
        }
    }

    const char *discoveryDestinationName(TwoWayDiscoveryDestinationMode iMode)
    {
        switch (iMode)
        {
        case TwoWayDiscoveryDestinationMode::RemoteController: return "remote_controller(0x00FFFB)";
        case TwoWayDiscoveryDestinationMode::DiscoverAll: return "0x00003B";
        case TwoWayDiscoveryDestinationMode::DiscoverAlt: return "0x00003F";
        case TwoWayDiscoveryDestinationMode::LightingDiscoverAll: return "0x0001BB";
        case TwoWayDiscoveryDestinationMode::LightingDiscoverAlt: return "0x0001BF";
        default: return "auto";
        }
    }

    const char *discoveryListenName(TwoWayDiscoveryListenChannels iMode)
    {
        switch (iMode)
        {
        case TwoWayDiscoveryListenChannels::All: return "all";
        case TwoWayDiscoveryListenChannels::PreferAlternateRecentAware: return "prefer_alternate_recent_aware";
        default: return "auto";
        }
    }

    const char *discoveryFlagName(TwoWayDiscoveryFlagMode iMode)
    {
        switch (iMode)
        {
        case TwoWayDiscoveryFlagMode::Off: return "off";
        case TwoWayDiscoveryFlagMode::On: return "on";
        default: return "auto";
        }
    }

    const char *discoveryPreambleName(TwoWayDiscoveryPreambleMode iMode)
    {
        switch (iMode)
        {
        case TwoWayDiscoveryPreambleMode::Long: return "1024";
        case TwoWayDiscoveryPreambleMode::Normal: return "32";
        case TwoWayDiscoveryPreambleMode::Short: return "8";
        default: return "auto";
        }
    }

    const char *oneWayExecuteDestinationPolicyName(OneWayExecuteDestinationPolicy iPolicy)
    {
        switch (iPolicy)
        {
        case OneWayExecuteDestinationPolicy::Typed: return "typed";
        case OneWayExecuteDestinationPolicy::All: return "all";
        default: return "automatic->typed";
        }
    }

    const char *oneWayEnrollmentDestinationPolicyName(OneWayEnrollmentDestinationPolicy iPolicy)
    {
        switch (iPolicy)
        {
        case OneWayEnrollmentDestinationPolicy::All: return "all";
        case OneWayEnrollmentDestinationPolicy::Typed: return "typed";
        default: return "automatic-by-manufacturer";
        }
    }

    void formatOneWayEnrollmentClasses(uint8_t iMask, char *oText, size_t iSize)
    {
        if (!oText || iSize == 0)
            return;
        oText[0] = '\0';
        if (iMask == IOHC_1W_ENROLL_CLASS_INTERIOR)
        {
            snprintf(oText, iSize, "0002BF,00007F");
            return;
        }
        const char *lSeparator = "";
        if ((iMask & IOHC_1W_ENROLL_CLASS_ROLLER) != 0)
        {
            snprintf(oText + strlen(oText), iSize - strlen(oText), "%s0000BF", lSeparator);
            lSeparator = ",";
        }
        if ((iMask & IOHC_1W_ENROLL_CLASS_AWNING) != 0)
        {
            snprintf(oText + strlen(oText), iSize - strlen(oText), "%s0000FF", lSeparator);
            lSeparator = ",";
        }
        if ((iMask & IOHC_1W_ENROLL_CLASS_DUAL) != 0)
            snprintf(oText + strlen(oText), iSize - strlen(oText), "%s00037F", lSeparator);
    }

    void logOneWayWireProfile(IoHomeController &iController, IoHomecontrolChannel *iChannel)
    {
        if (!iChannel || !iChannel->is1W())
            return;
        IoHomecontrolChannel *lProfile = iController.oneWayProfileForChannel(iChannel);
        const uint8_t lManufacturer = lProfile ? lProfile->getOneWayControllerManufacturer() : 0;
        const uint8_t lAcei = iController.effectiveOneWayAcei(iChannel);
        const bool lAceiOverride = iChannel->getConfigured1WAcei() != 0;
        const OneWayExecuteDestinationPolicy lPolicy = iChannel->getConfigured1WExecuteDestinationPolicy();
        const uint32_t lDestination = lPolicy == OneWayExecuteDestinationPolicy::All
                                          ? iController.oneWayBroadcastTarget(0)
                                          : iController.oneWayBroadcastTarget(iChannel->getConfigured1WBroadcastType());
        const auto lPairing = iController.oneWayPairingDestinationPreview(iChannel);
        const uint8_t lClassMask = iController.effectiveOneWayEnrollmentClassMask(iChannel);
        char lClasses[32];
        formatOneWayEnrollmentClasses(lClassMask, lClasses, sizeof(lClasses));
        const OneWayEnrollmentFinalizer lFinalizer = IoHomeController::resolveOneWayEnrollmentFinalizer(
            iChannel->getConfigured1WEnrollmentFinalizer(), lManufacturer);
        const OneWayPowerClass lPowerClass = iController.effectiveOneWayPowerClass(iChannel);
        const OneWayCopyShape lFirstShape = IoHomeController::oneWayCopyShape(lPowerClass, lManufacturer, 0, iController.oneWayWakePreamble());
        const OneWayCopyShape lRepeatShape = IoHomeController::oneWayCopyShape(lPowerClass, lManufacturer, 1, iController.oneWayWakePreamble());
        openknx.logger.logMacroWrapper(
            0, "IoHomecontrol",
            "  1W wire profile: manufacturer=%s(0x%02X) executeAcei=0x%02X source=%s executePolicy=%s broadcastType=%u executeDst=%06X pairingProfile=%s enrollPolicy=%s removeDst=%06X addDst=%06X addCount=%u enrollClasses=%s%s finalizer=%s power=%s first=%u/lp%u repeat=%u/lp%u",
            ioHomeManufacturerName(lManufacturer), static_cast<unsigned>(lManufacturer),
            static_cast<unsigned>(lAcei), lAceiOverride ? "ETS-override" : "manufacturer",
            oneWayExecuteDestinationPolicyName(lPolicy),
            static_cast<unsigned>(iChannel->getConfigured1WBroadcastType()),
            static_cast<unsigned long>(lDestination), lPairing.profileName,
            oneWayEnrollmentDestinationPolicyName(iChannel->getConfigured1WEnrollmentDestinationPolicy()),
            static_cast<unsigned long>(lPairing.removeDestination),
            static_cast<unsigned long>(lPairing.firstAddDestination),
            static_cast<unsigned>(lPairing.addDestinationCount), lClasses,
            iChannel->getConfigured1WEnrollmentClassMask() == 0 ? " (automatic)" : " (ETS-override)",
            IoHomeController::oneWayEnrollmentFinalizerName(lFinalizer),
            IoHomeController::oneWayPowerClassName(lPowerClass),
            static_cast<unsigned>(lFirstShape.preamble), lFirstShape.lowPower ? 1U : 0U,
            static_cast<unsigned>(lRepeatShape.preamble), lRepeatShape.lowPower ? 1U : 0U);
    }

    bool identityEquals2W(uint32_t iNodeId, const uint8_t *iKey, uint32_t iTwoWayNodeId, const uint8_t *iTwoWayKey)
    {
        return (iNodeId & 0x00FFFFFF) == (iTwoWayNodeId & 0x00FFFFFF) &&
               iNodeId != 0 && iKey && iTwoWayKey &&
               memcmp(iKey, iTwoWayKey, 16) == 0;
    }

    bool parseUnsignedDecimal(const std::string &iText, uint32_t &oValue)
    {
        size_t lPos = 0;
        while (lPos < iText.length() && isSpace(iText[lPos]))
            lPos++;

        if (lPos >= iText.length() || iText[lPos] < '0' || iText[lPos] > '9')
            return false;

        uint32_t lValue = 0;
        while (lPos < iText.length() && iText[lPos] >= '0' && iText[lPos] <= '9')
        {
            const uint32_t lDigit = static_cast<uint32_t>(iText[lPos] - '0');
            if (lValue > (0xFFFFFFFFUL - lDigit) / 10UL)
                return false;
            lValue = (lValue * 10UL) + lDigit;
            lPos++;
        }

        while (lPos < iText.length() && isSpace(iText[lPos]))
            lPos++;

        if (lPos != iText.length())
            return false;

        oValue = lValue;
        return true;
    }

    // Parse a hex string into a byte array
    // Returns true if all chars were valid hex and exactly iExpectedBytes bytes were parsed
    bool parseHexBytes(const std::string &iText, uint8_t *oBytes, size_t iExpectedBytes)
    {
        size_t lPos = 0;
        while (lPos < iText.length() && isSpace(iText[lPos]))
            lPos++;

        // Skip "0x" prefix if present
        if (lPos + 2 < iText.length() && iText[lPos] == '0' && (iText[lPos + 1] == 'x' || iText[lPos + 1] == 'X'))
            lPos += 2;

        size_t lParsed = 0;
        uint8_t lByte = 0;
        bool lGotNibble = false;

        while (lPos < iText.length() && lParsed < iExpectedBytes)
        {
            const char lChar = iText[lPos];
            uint8_t lNibble = 0;
            if (lChar >= '0' && lChar <= '9')
                lNibble = static_cast<uint8_t>(lChar - '0');
            else if (lChar >= 'a' && lChar <= 'f')
                lNibble = static_cast<uint8_t>(lChar - 'a' + 10);
            else if (lChar >= 'A' && lChar <= 'F')
                lNibble = static_cast<uint8_t>(lChar - 'A' + 10);
            else
                break;

            if (!lGotNibble)
            {
                lByte = lNibble;
                lGotNibble = true;
            }
            else
            {
                oBytes[lParsed++] = (lByte << 4) | lNibble;
                lGotNibble = false;
            }
            lPos++;
        }

        // If we got an odd number of nibbles, the last nibble is still in lByte but not stored
        // This is an error — reject incomplete bytes
        if (lGotNibble)
            return false;

        return lParsed == iExpectedBytes;
    }

    bool parseChannelIndex(const std::string &iText, uint8_t iNumChannels, uint8_t &oIndex)
    {
        uint32_t lValue = 0;
        if (!parseUnsignedDecimal(iText, lValue) || lValue < 1 || lValue > iNumChannels)
            return false;

        oIndex = static_cast<uint8_t>(lValue - 1);
        return true;
    }

    bool parseHexBytesDynamic(const std::string &iText, uint8_t *oBytes, size_t iMaxBytes, uint8_t &oLen)
    {
        oLen = 0;
        if (oBytes == nullptr || iMaxBytes == 0)
            return false;

        size_t lPos = 0;
        while (lPos < iText.length() && isSpace(iText[lPos]))
            lPos++;

        if (lPos + 2 < iText.length() && iText[lPos] == '0' && (iText[lPos + 1] == 'x' || iText[lPos + 1] == 'X'))
            lPos += 2;

        uint8_t lByte = 0;
        bool lGotNibble = false;
        bool lAny = false;
        while (lPos < iText.length())
        {
            const char lChar = iText[lPos];
            if (isSpace(lChar))
            {
                lPos++;
                continue;
            }

            uint8_t lNibble = 0;
            if (lChar >= '0' && lChar <= '9')
                lNibble = static_cast<uint8_t>(lChar - '0');
            else if (lChar >= 'a' && lChar <= 'f')
                lNibble = static_cast<uint8_t>(lChar - 'a' + 10);
            else if (lChar >= 'A' && lChar <= 'F')
                lNibble = static_cast<uint8_t>(lChar - 'A' + 10);
            else
                return false;

            lAny = true;
            if (!lGotNibble)
            {
                lByte = lNibble;
                lGotNibble = true;
            }
            else
            {
                if (oLen >= iMaxBytes)
                    return false;
                oBytes[oLen++] = static_cast<uint8_t>((lByte << 4) | lNibble);
                lGotNibble = false;
            }
            lPos++;
        }

        return lAny && !lGotNibble && oLen > 0;
    }

    bool parseHex24(const std::string &iText, uint32_t &oValue)
    {
        size_t lPos = 0;
        while (lPos < iText.length() && isSpace(iText[lPos]))
            lPos++;

        if (lPos + 2 < iText.length() && iText[lPos] == '0' && (iText[lPos + 1] == 'x' || iText[lPos + 1] == 'X'))
            lPos += 2;

        uint32_t lValue = 0;
        uint8_t lDigits = 0;
        while (lPos < iText.length())
        {
            const char lChar = iText[lPos];
            uint8_t lNibble = 0;
            if (lChar >= '0' && lChar <= '9')
                lNibble = static_cast<uint8_t>(lChar - '0');
            else if (lChar >= 'a' && lChar <= 'f')
                lNibble = static_cast<uint8_t>(lChar - 'a' + 10);
            else if (lChar >= 'A' && lChar <= 'F')
                lNibble = static_cast<uint8_t>(lChar - 'A' + 10);
            else
                break;

            if (lDigits >= 6)
                return false;
            lValue = (lValue << 4) | lNibble;
            lDigits++;
            lPos++;
        }

        if (lDigits == 0)
            return false;

        while (lPos < iText.length() && isSpace(iText[lPos]))
            lPos++;

        if (lPos != iText.length())
            return false;

        oValue = lValue & 0x00FFFFFF;
        return true;
    }

    std::string trimSpaces(const std::string &iText)
    {
        size_t lStart = 0;
        while (lStart < iText.length() && isSpace(iText[lStart]))
            lStart++;

        size_t lEnd = iText.length();
        while (lEnd > lStart && isSpace(iText[lEnd - 1]))
            lEnd--;

        return iText.substr(lStart, lEnd - lStart);
    }

    const char *pairing2WModeName(Pairing2WMode iMode)
    {
        switch (iMode)
        {
        case Pairing2WMode::DiscoveryConfirmation:
            return "discovery-confirm";
        case Pairing2WMode::LaunchKeyTransfer:
            return "launch-key";
        case Pairing2WMode::AtlanticPull: return "pull-atlantic";
        case Pairing2WMode::PullKey:
            return "pull-key";
        case Pairing2WMode::Normal:
        default:
            return "normal";
        }
    }

    bool parsePairing2WMode(const std::string &iText, Pairing2WMode &oMode)
    {
        const std::string lMode = trimSpaces(iText);
        if (lMode == "normal")
        {
            oMode = Pairing2WMode::Normal;
            return true;
        }
        if (lMode == "discovery-confirm" || lMode == "discovery-confirmation")
        {
            oMode = Pairing2WMode::DiscoveryConfirmation;
            return true;
        }
        if (lMode == "launch-key")
        {
            oMode = Pairing2WMode::LaunchKeyTransfer;
            return true;
        }
        if(lMode=="pull-atlantic"){oMode=Pairing2WMode::AtlanticPull;return true;}
        if (lMode == "pull-key" || lMode == "pull")
        {
            oMode = Pairing2WMode::PullKey;
            return true;
        }
        return false;
    }

    bool parsePairing1WMode(const std::string &iText, Pairing1WMode &oMode)
    {
        const std::string lMode = trimSpaces(iText);
        if (lMode == "announce-only" || lMode == "announce")
        {
            oMode = Pairing1WMode::AnnounceOnly;
            return true;
        }
        if (lMode == "add-only" || lMode == "add")
        {
            oMode = Pairing1WMode::AddOnly;
            return true;
        }
        if (lMode == "announce-add" || lMode == "pair")
        {
            oMode = Pairing1WMode::AnnounceAdd;
            return true;
        }
        if (lMode == "remove" || lMode == "remove-only")
        {
            oMode = Pairing1WMode::Remove;
            return true;
        }
        if (lMode == "remove-add" || lMode == "relearn")
        {
            oMode = Pairing1WMode::RemoveAdd;
            return true;
        }
        return false;
    }

    bool takeToken(std::string &ioText, std::string &oToken)
    {
        ioText = trimSpaces(ioText);
        if (ioText.empty())
            return false;
        const size_t lEnd = ioText.find_first_of(" \t");
        if (lEnd == std::string::npos)
        {
            oToken = ioText;
            ioText.clear();
        }
        else
        {
            oToken = ioText.substr(0, lEnd);
            ioText = trimSpaces(ioText.substr(lEnd + 1));
        }
        return true;
    }

    bool parseHexByteToken(const std::string &iText, uint8_t &oValue)
    {
        uint8_t lByte = 0;
        if (!parseHexBytes(trimSpaces(iText), &lByte, 1))
            return false;
        oValue = lByte;
        return true;
    }

    bool isHexDigit(char iChar)
    {
        return (iChar >= '0' && iChar <= '9') ||
               (iChar >= 'a' && iChar <= 'f') ||
               (iChar >= 'A' && iChar <= 'F');
    }

    uint8_t hexDigitValue(char iChar)
    {
        if (iChar >= '0' && iChar <= '9')
            return static_cast<uint8_t>(iChar - '0');
        if (iChar >= 'a' && iChar <= 'f')
            return static_cast<uint8_t>(iChar - 'a' + 10);
        if (iChar >= 'A' && iChar <= 'F')
            return static_cast<uint8_t>(iChar - 'A' + 10);
        return 0;
    }

    bool parseHexPayload(const std::string &iText, uint8_t *oPayload, uint8_t iMaxLen, uint8_t &oLen)
    {
        oLen = 0;
        bool lHaveHighNibble = false;
        uint8_t lHighNibble = 0;

        for (size_t i = 0; i < iText.length(); i++)
        {
            char lChar = iText[i];
            if (isSpace(lChar) || lChar == ':' || lChar == '-' || lChar == ',')
                continue;
            if (lChar == '0' && (i + 1) < iText.length() &&
                (iText[i + 1] == 'x' || iText[i + 1] == 'X'))
            {
                i++; // tolerate 0xAA-style input
                continue;
            }
            if (!isHexDigit(lChar))
                return false;

            const uint8_t lNibble = hexDigitValue(lChar);
            if (!lHaveHighNibble)
            {
                lHighNibble = lNibble;
                lHaveHighNibble = true;
            }
            else
            {
                if (oLen >= iMaxLen)
                    return false;
                oPayload[oLen++] = static_cast<uint8_t>((lHighNibble << 4) | lNibble);
                lHaveHighNibble = false;
            }
        }

        return !lHaveHighNibble && oLen > 0;
    }

    bool parseOneWayQrController(const std::string &iQrText, uint32_t &oRemoteNodeId, uint8_t oKey[16])
    {
        uint8_t lPayload[32] = {};
        uint8_t lLen = 0;
        if (!parseHexPayload(iQrText, lPayload, sizeof(lPayload), lLen))
            return false;

        // Velocet docs: Somfy Situo QR payload starts with one type byte,
        // then 3 controller-address bytes, then the 16-byte 1W product key.
        // Example: 45 2A1F83 2ADDFC13C9976011B1C109FBF3952FA1 ...
        // The channel address used on air is the address bytes reversed
        // for channel 1: 2A1F83 -> 831F2A.
        if (lLen < 20)
            return false;

        oRemoteNodeId = ((uint32_t)lPayload[3] << 16) |
                        ((uint32_t)lPayload[2] << 8) |
                        (uint32_t)lPayload[1];
        memcpy(oKey, lPayload + 4, 16);
        return true;
    }

    void buildRadioTxLenPayload(uint8_t *oPayload, uint8_t iLen, uint8_t iFirstByte)
    {
        if (iLen == 0)
            return;

        oPayload[0] = iFirstByte;
        for (uint8_t i = 1; i < iLen; i++)
            oPayload[i] = static_cast<uint8_t>(0x30 + ((i * 37U) & 0x3F));
    }

    uint8_t clampFlashRecordCount(uint8_t iStoredCount, uint8_t iConfiguredCount, uint16_t iSize, uint16_t iHeaderSize, uint16_t iRecordSize)
    {
        if (iSize < iHeaderSize || iRecordSize == 0)
            return 0;

        const uint16_t lMaxRecordsBySize = (iSize - iHeaderSize) / iRecordSize;
        uint8_t lReadCount = iStoredCount;
        if (lReadCount > iConfiguredCount)
            lReadCount = iConfiguredCount;
        if (lReadCount > lMaxRecordsBySize)
            lReadCount = static_cast<uint8_t>(lMaxRecordsBySize);
        return lReadCount;
    }

    const char *passiveSniffStatusName(IoHomeController::PassiveKeySniffStatus iStatus)
    {
        switch (iStatus)
        {
        case IoHomeController::PassiveKeySniffStatus::Idle:
            return "idle";
        case IoHomeController::PassiveKeySniffStatus::Listening:
            return "listening";
        case IoHomeController::PassiveKeySniffStatus::Captured:
            return "captured";
        case IoHomeController::PassiveKeySniffStatus::Timeout:
            return "timeout";
        default:
            return "unknown";
        }
    }

    const char *keyExtractStatusName(IoHomeController::KeyExtractStatus iStatus)
    {
        switch (iStatus)
        {
        case IoHomeController::KeyExtractStatus::Idle:
            return "idle";
        case IoHomeController::KeyExtractStatus::Armed:
            return "armed";
        case IoHomeController::KeyExtractStatus::Captured:
            return "captured";
        case IoHomeController::KeyExtractStatus::Timeout:
            return "timeout";
        default:
            return "unknown";
        }
    }
}

IoHomecontrol openknxIoHomecontrol;

const std::string IoHomecontrol::name()
{
    return "IoHomecontrol";
}

const std::string IoHomecontrol::version()
{
    return MODULE_IoHomecontrol_Version;
}

IoHomecontrol::IoHomecontrol() {
#ifdef ESP32
    mCommissioningBootId=esp_random();if(!mCommissioningBootId)mCommissioningBootId=1;
#endif
}

IoHomecontrol::~IoHomecontrol()
{
    for (uint8_t i = 0; i < mNumChannels; i++)
        delete mChannels[i];
}

IoHomeController &IoHomecontrol::controller()
{
    return mController;
}

IoHomeRemoteMap &IoHomecontrol::remoteMap()
{
    return mRemoteMap;
}

void IoHomecontrol::logDiagnosticHeader()
{
#if defined(RADIO_SX1262)
    const char *rf="SX1262";
#else
    const char *rf="SX1276";
#endif
#if defined(CONFIG_IDF_TARGET_ESP32S3)
    const char *mcu="ESP32-S3";
#elif defined(ESP32)
    const char *mcu="ESP32";
#else
    const char *mcu="RP2040";
#endif
#ifdef MAIN_Version
    logInfoP("IOHC_BUILD oam_sha=%s application_ets=%u.%u configured=%u",MAIN_Version,(MAIN_ApplicationVersion>>4)&15,MAIN_ApplicationVersion&15,knx.configured());
#else
    logInfoP("IOHC_BUILD oam_sha=unknown application_ets=unknown");
#endif
    const auto &settings=mController.diagnosticDiscoverySettings();
    logInfoP("IOHC_SETTINGS discovery_command=%u destination=%u ack=%u lowPower=%u preamble=%u listenChannels=%u scanCadenceUs=%lu",unsigned(settings.command),unsigned(settings.destination),unsigned(settings.ack),unsigned(settings.lowPower),unsigned(settings.preamble),unsigned(settings.listenChannels),(unsigned long)mController.diagnosticScanCadenceUs());
    logInfoP("IOHC_DIAG session=%lu boot=%lu ofm=%s MCU=%s RF=%s flash_schema=18 gateway=%06X key_present=%u original_hub=%06X extraction=%06X import_ids=session-only authorization=unknown listen_override_ms=%u preamble=%u",
        (unsigned long)mDiscoveryEvidence.session,(unsigned long)mCommissioningBootId,version().c_str(),mcu,rf,
        mController.getOwnNodeId(),keyHasNonZeroByte(mController.getSystemKey()),mDiscoveryEvidence.originalHub,mDiscoveryEvidence.extractionNode,
        mController.diagnosticDiscoveryListenMs(),mController.normal2WStartPreamble());
}

void IoHomecontrol::onDiagnosticFrame(const IoHomeFrame &frame,uint8_t freq,int16_t rssi,uint32_t now)
{
    if(frame.ctrlByte0&IOHC_CTRL0_MODE_1W)return;
    const uint32_t src=frame.getSrcNodeId(),dst=frame.getDestNodeId();
    // Observe only known actuators/candidates, never promote a controller to a device.
    auto *p=mDiscoveryEvidence.find(src);
    if(!p && frame.commandId==IoHomeCommand::DiscoverSPEResponse &&
       (mDiagnosticScan||mKeyImportPhase==KeyImportPhase::Scanning) && dst==mController.getOwnNodeId())
        p=mDiscoveryEvidence.touch(src,now);
    if(!p)return;
    p->lastSeen=now;p->src=src;p->dst=dst;p->freq=freq;p->rssi=rssi;p->rxKnown=true;p->response=uint8_t(frame.commandId);
    if(frame.commandId==IoHomeCommand::StatusUpdate)p->flags|=128;
    if(frame.commandId==IoHomeCommand::Discover2EResponse) {
        if(dst==mController.getOwnNodeId()&&mDiagnosticVerifyNode==src)p->flags|=IoHomeDiscoveryEvidence::Directed2f;
        else if(dst==mDiscoveryEvidence.originalHub&&mDiscoveryEvidence.originalHub)p->flags|=IoHomeDiscoveryEvidence::Passive2f;
    }
    if(frame.commandId==IoHomeCommand::ChallengeRequest&&dst==mDiscoveryEvidence.originalHub&&mDiscoveryEvidence.originalHub)
        p->flags|=IoHomeDiscoveryEvidence::PassiveChallenge;
}

void IoHomecontrol::onDiagnosticConfig(uint32_t node,uint8_t result)
{
    if(auto *p=mDiscoveryEvidence.touch(node,millis()))p->optionalConfig=result;
    logInfoP("IOHC_CONFIG session=%lu node=%06X optional_6f_result=%u reporting_71=unknown (separate evidence; session-only)",
        (unsigned long)mDiscoveryEvidence.session,node,result);
}

void IoHomecontrol::logDiagnosticSummary()
{
    logDiagnosticHeader();
    mController.printCollisionFirst();
    mController.printVerificationEvidence();
    mController.printStatusAttribution();
    // Flash knowledge is independent of fresh discovery. No storage or RF writes.
    for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->isPaired()&&!mChannels[c]->is1W()) {
        auto *p=mDiscoveryEvidence.find(mChannels[c]->getNodeId());
        if(!p)p=mDiscoveryEvidence.touch(mChannels[c]->getNodeId(),millis());
        if(p){p->flags|=IoHomeDiscoveryEvidence::Persisted;p->channel=c+1;}
    }
    unsigned assignable=0,standardUnique=0;
    for(uint8_t i=0;i<mDiscoveryEvidence.count;i++) {
        auto &p=mDiscoveryEvidence.nodes[i];const auto *device=findKeyImportDevice(p.node);
        if(device&&device->valid)p.assignable=true;
        if(p.assignable)++assignable;
        if(p.active29)++standardUnique;
        logInfoP("IOHC_NODE session=%lu node=%06X passive_2f=%u passive_challenge=%u passive_auth=%u active_2b=%u active_29=%u directed_2f=%u directed_auth=%u flash=%u fw_channel=%u ets_assigned=%s ets_active=%s metadata=%s firstMs=%lu lastMs=%lu src=%06X dst=%06X request=%02X response=%02X rx_known=%u freqIdx=%u rssi=%d discovery_correlated=%u lastFailure=%u assignable=%u seen71=%u config6f=%u (255=unknown; 0=not_attempted; 1=accepted70; 2=rejectedFE; 3=timeout; 4=tx_failure)",
            (unsigned long)mDiscoveryEvidence.session,p.node,!!(p.flags&1),!!(p.flags&2),!!(p.flags&4),!!(p.flags&8),p.active29,!!(p.flags&16),!!(p.flags&32),!!(p.flags&64),p.channel,p.etsActive?"project_readback_report":"unknown",p.etsActive==2?"reported_1":p.etsActive==1?"reported_0":"unknown",p.metadata(),
            (unsigned long)p.firstSeen,(unsigned long)p.lastSeen,p.src,p.dst,p.request,p.response,p.rxKnown,p.freq,p.rssi,
            !!(p.flags&(IoHomeDiscoveryEvidence::Active2b|IoHomeDiscoveryEvidence::DirectedAuth)),unsigned(p.failure),p.assignable,!!(p.flags&128),p.optionalConfig);
    }
    logInfoP("IOHC_SUMMARY standard29Unique=%u standard29Packets=%u session=%lu passiveUnique=%u passiveAuthUnique=%u activeUnique=%u activePackets=%lu directedUnique=%u persistedUnique=%u assignableUnique=%u duplicates=%lu overflow=%lu counters=since_last_scan_or_extraction; inherited_evidence_retained_across_verify; ETS state requires project readback; flash status is stored, not live RF",
        standardUnique,mDiscoveryEvidence.standardPackets,(unsigned long)mDiscoveryEvidence.session,mDiscoveryEvidence.unique(1),mDiscoveryEvidence.unique(4),mDiscoveryEvidence.unique(8),(unsigned long)mDiscoveryEvidence.activePackets,
        mDiscoveryEvidence.unique(16),mDiscoveryEvidence.unique(64),assignable,(unsigned long)mDiscoveryEvidence.duplicates,(unsigned long)mDiscoveryEvidence.overflow);
    const auto health=mController.radioHealth();const auto &rx=mController.rxScanMeasurements();
    logInfoP("IOHC_COUNTERS radioTxDone=%lu rxParsed=%lu rxCrcBad=%lu rxReadFailed=%lu rxOverflow=%lu parseRejected=%lu candidateSkipped=%u candidateTimeout=%u candidateLocalDenied=%u RF=since_boot candidates=since_session wrongDestination=RF_trace_wrong_peer (not equivalent) dropped=trace_overwrite_events",
        (unsigned long)health.txDoneCount,(unsigned long)rx.captures,(unsigned long)health.crcErrorCount,(unsigned long)health.rxReadFailCount,
        (unsigned long)health.rxFifoOverrunCount,(unsigned long)health.rxParseFailCount,mDiscoveryEvidence.candidateSkipped,mDiscoveryEvidence.candidateTimeout,mDiscoveryEvidence.candidateLocalDenied);
    mController.logPairDiagnosticStatus();
    mController.printTwoWayTrace();
}

void IoHomecontrol::onPassiveKeyCaptured(const IoHomeController::PassiveKeyResult &iResult)
{
    if (!iResult.valid)
        return;

    if (mKeyImportPhase == KeyImportPhase::Extracting)
    {
        mKeyImportKey = iResult;
        mKeyImportHubNodeId = mController.keyExtractHubNodeId();
        if (mKeyImportHubNodeId == 0)
            mKeyImportHubNodeId = iResult.nodeId;
        mKeyImportExtractionNodeId = mController.keyExtractControllerNodeId();
        mDiscoveryEvidence.originalHub=mKeyImportHubNodeId;
        mDiscoveryEvidence.extractionNode=mKeyImportExtractionNodeId;
        mKeyImportPhase = KeyImportPhase::Verifying;
        verifyPassiveCandidates();
        logInfoP("ETS key import: captured network key; hub=0x%06X extractionDevice=0x%06X",
                 mKeyImportHubNodeId, mKeyImportExtractionNodeId);
    }

    mRemoteMap.observeAddress(iResult.nodeId);
    openknx.console.writeDiagnoseKo("Key found");
    logInfoP("Passive sniff result: node=0x%06X freq=%u key captured",
             iResult.nodeId, static_cast<unsigned>(iResult.freqIdx));
}

void IoHomecontrol::resetKeyImportWorkflow()
{
    mDiagnosticScan=false;
    mKeyImportPhase = KeyImportPhase::Idle;
    mPendingImportMetadataRetry = false;
    mImportMetadataRetryAtMs = 0;
    memset(&mKeyImportKey, 0, sizeof(mKeyImportKey));
    mKeyImportHubNodeId = 0;
    mKeyImportExtractionNodeId = 0;
    memset(mKeyImportDevices, 0, sizeof(mKeyImportDevices));
    mKeyImportDeviceCount = 0;
    mKeyImportOverflow = false;
    for (KeyImportCandidate &lCandidate : mKeyImportCandidates)
        lCandidate = KeyImportCandidate{};
    mKeyImportCandidateCount = 0;
    mKeyImportDirectedCandidateIndex = 0;
    mKeyImportDirectedNodeId = 0;
    mKeyImportBroadcastComplete = false;
    mKeyImportDirectedAwaiting = false;
    mKeyImportDirectedTriedGeneric = false;
    mKeyImportDirectedSuccesses = 0;
    mKeyImportDirectedFailures = 0;
}

IoHomecontrol::KeyImportDevice *IoHomecontrol::findKeyImportDevice(uint32_t iNodeId)
{
    for (uint8_t i = 0; i < mKeyImportDeviceCount; i++)
    {
        if (mKeyImportDevices[i].valid && mKeyImportDevices[i].nodeId == iNodeId)
            return &mKeyImportDevices[i];
    }
    return nullptr;
}

IoHomecontrol::KeyImportDevice *IoHomecontrol::addKeyImportDevice(uint32_t iNodeId)
{
    KeyImportDevice *lExisting = findKeyImportDevice(iNodeId);
    if (lExisting)
        return lExisting;
    if (mKeyImportDeviceCount >= kMaxKeyImportDevices)
    {
        mKeyImportOverflow = true;
        return nullptr;
    }

    KeyImportDevice *lDevice = &mKeyImportDevices[mKeyImportDeviceCount++];
    *lDevice = KeyImportDevice{};
    lDevice->valid = true;
    lDevice->nodeId = iNodeId;
    return lDevice;
}

void IoHomecontrol::onKeyImportPassiveFrame(const IoHomeFrame &iFrame,
                                            uint8_t iFrequencyIndex,
                                            int16_t iRssi,
                                            uint32_t iTimestampMs)
{
    const uint32_t lHub = mKeyImportHubNodeId != 0
                              ? mKeyImportHubNodeId : mController.keyExtractHubNodeId();
    const uint32_t lSource = iFrame.getSrcNodeId() & 0x00FFFFFF;
    const uint32_t lDestination = iFrame.getDestNodeId() & 0x00FFFFFF;
    const bool lFromHub = lSource == lHub;
    const bool lToHub = lDestination == lHub;
    if (lHub == 0 || (!lFromHub && !lToHub))
        return;
    const uint32_t iNodeId = lFromHub ? lDestination : lSource;
    const uint32_t lExtractionNode = mKeyImportExtractionNodeId != 0
                                         ? mKeyImportExtractionNodeId
                                         : mController.keyExtractControllerNodeId();
    if ((mKeyImportPhase != KeyImportPhase::Extracting &&
         mKeyImportPhase != KeyImportPhase::Verifying) ||
        !ioHomeIsEligiblePassiveCandidate(iNodeId, lHub, lExtractionNode,
                                          mController.getOwnNodeId()))
        return;

    KeyImportCandidate *lCandidate = nullptr;
    for (uint8_t i = 0; i < mKeyImportCandidateCount; i++)
    {
        if (mKeyImportCandidates[i].nodeId == iNodeId)
        {
            lCandidate = &mKeyImportCandidates[i];
            break;
        }
    }
    if (!lCandidate && mKeyImportCandidateCount >= kMaxKeyImportDevices)
    {
        mKeyImportOverflow = true;
        return;
    }
    if (!lCandidate)
    {
        lCandidate = &mKeyImportCandidates[mKeyImportCandidateCount++];
        *lCandidate = KeyImportCandidate{};
        lCandidate->nodeId = iNodeId;
        lCandidate->hubNodeId = lHub;
        logInfoP("ETS key import: observed passive candidate 0x%06X", iNodeId);
    }
    if (!lFromHub)
    {
        lCandidate->lastRxFreqIdx = iFrequencyIndex;
        lCandidate->lastRssi = iRssi;
    }

    // Only the exact ordered hub/device 0x2E -> 0x3C -> 0x3D -> 0x2F
    // transaction can establish membership. Per-stage RF evidence is immutable
    // across later unrelated traffic until another valid 0x2E starts over.
    auto *evidence=mDiscoveryEvidence.touch(iNodeId,iTimestampMs);
    if(evidence) {
        evidence->src=lSource;evidence->dst=lDestination;evidence->freq=iFrequencyIndex;evidence->rssi=iRssi;evidence->rxKnown=true;
        evidence->request=0x2E;evidence->response=uint8_t(iFrame.commandId);
        if(iFrame.commandId==IoHomeCommand::Discover2EResponse&&!lFromHub)evidence->flags|=IoHomeDiscoveryEvidence::Passive2f;
        if(iFrame.commandId==IoHomeCommand::ChallengeRequest&&!lFromHub)evidence->flags|=IoHomeDiscoveryEvidence::PassiveChallenge;
    }
    const bool lHadFinal = lCandidate->finalSeen;
    lCandidate->observe(iFrame, lHub, iNodeId, iFrequencyIndex, iTimestampMs);
    if (!lHadFinal && lCandidate->finalSeen)
        verifyPassiveCandidates();
}

bool IoHomecontrol::hasKeyImportDevicesMissingSpeMetadata() const
{
    if (mKeyImportPhase != KeyImportPhase::Scanning)
        return false;
    for (uint8_t i = 0; i < mKeyImportDeviceCount; ++i)
    {
        const KeyImportDevice &lDevice = mKeyImportDevices[i];
        if (lDevice.valid && lDevice.passiveAuthVerified &&
            !lDevice.protocolIdentity.fullMetadata)
            return true;
    }
    return false;
}

void IoHomecontrol::verifyPassiveCandidates()
{
    if (!mKeyImportKey.valid)
        return;
    for (uint8_t i = 0; i < mKeyImportCandidateCount; ++i)
    {
        KeyImportCandidate &lCandidate = mKeyImportCandidates[i];
        if (lCandidate.authVerified || !lCandidate.requestSeen ||
            !lCandidate.challengeSeen || !lCandidate.authSeen || !lCandidate.finalSeen ||
            lCandidate.hubNodeId != mKeyImportHubNodeId)
            continue;
        if (!lCandidate.verify(mKeyImportKey.key))
            continue;
        KeyImportDevice *lDevice = addKeyImportDevice(lCandidate.nodeId);
        if (lDevice)
        {
            lDevice->passiveAuthVerified = true;
            if(auto *p=mDiscoveryEvidence.touch(lCandidate.nodeId,millis()))p->flags|=IoHomeDiscoveryEvidence::PassiveAuth;
            logInfoP("ETS key import: passive authentication verified for 0x%06X",
                     lCandidate.nodeId);
        }
    }
}

void IoHomecontrol::onAuthenticatedDirectedDiscovery(uint32_t iNodeId)
{
    iNodeId &= 0x00FFFFFF;
    if(auto *p=mDiscoveryEvidence.touch(iNodeId,millis())) {
        p->flags|=IoHomeDiscoveryEvidence::Directed2f|IoHomeDiscoveryEvidence::DirectedAuth;
        p->failure=IoHomeDiscoveryEvidence::Failure::None;
    }
    if(mDiagnosticVerifyNode==iNodeId) {
        logInfoP("IOHC_VERIFY session=%lu node=%06X result=directed_authenticated gateway=%06X",(unsigned long)mDiscoveryEvidence.session,iNodeId,mController.getOwnNodeId());
        mController.printVerificationEvidence();
        mDiagnosticVerifyNode=0;
        mController.setReadOnlyDiagnosticRf(false);
    }
    if (mKeyImportPhase != KeyImportPhase::Scanning ||
        !mKeyImportDirectedAwaiting ||
        iNodeId != mKeyImportDirectedNodeId)
        return;

    KeyImportDevice *lDevice = addKeyImportDevice(iNodeId);
    if (lDevice)
    {
        ++mKeyImportDirectedSuccesses;
        lDevice->directedVerified = true;
        logInfoP("ETS key import: verified known node 0x%06X via directed 0x2E/0x2F",
                 iNodeId);
    }
}

void IoHomecontrol::onDiscoveryResponse(
    const IoHomeFrame &iFrame, const IoHomeProtocolIdentity &iMetadata)
{
    if ((!mDiagnosticScan && mKeyImportPhase != KeyImportPhase::Scanning) ||
        (iFrame.commandId != IoHomeCommand::DiscoverResponse &&
         iFrame.commandId != IoHomeCommand::DiscoverSPEResponse))
        return;

    const uint32_t lNodeId = iFrame.getSrcNodeId() & 0x00FFFFFF;
    if (lNodeId == 0 || lNodeId == mController.getOwnNodeId() ||
        getAddressClass(lNodeId) != IoHomeAddressClass::Unicast ||
        iFrame.getDestNodeId() != mController.getOwnNodeId())
        return;

    if(iFrame.commandId==IoHomeCommand::DiscoverSPEResponse)mDiscoveryEvidence.active(lNodeId,millis());
    else if(iFrame.commandId==IoHomeCommand::DiscoverResponse)mDiscoveryEvidence.standard(lNodeId,millis());
    if(mDiagnosticScan)return;
    KeyImportDevice *lDevice = addKeyImportDevice(lNodeId);
    if (!lDevice)return;
    lDevice->speResponseSeen = true;
    if (!iMetadata.valid)
        return;

    // The controller decodes both 0x29 and layout-compatible 0x2B responses
    // once and passes the complete authoritative model to every consumer. Do
    // not let a later partial response discard an already-complete record.
    if (ioHomeShouldAcceptProtocolIdentity(lDevice->protocolIdentity, iMetadata))
        lDevice->protocolIdentity = iMetadata;
}

void IoHomecontrol::processKeyImportWorkflow()
{
    mController.streamDiagnosticTrace();
    if(mDiagnosticVerifyNode && mController.idleForManagedOperation()) {
        const auto &v=mController.verificationEvidence();
        if(v.peerNoReply())++mDiscoveryEvidence.candidateTimeout;
        else if(v.result!=IoHomeVerificationEvidence::Result::Authenticated&&v.result!=IoHomeVerificationEvidence::Result::ResponseUnverified)++mDiscoveryEvidence.candidateLocalDenied;
        if(auto *p=mDiscoveryEvidence.find(mDiagnosticVerifyNode)) {
            using R=IoHomeVerificationEvidence::Result;using F=IoHomeDiscoveryEvidence::Failure;
            p->failure=v.result==R::DutyDenied?F::DutyDenied:v.result==R::CcaDenied?F::CcaDenied:v.result==R::Collision?F::Collision:v.result==R::ResponseUnverified?F::ProofIncomplete:v.peerNoReply()?F::NoReply:F::DriverError;
        }
        mController.printVerificationEvidence();
        mDiagnosticVerifyNode=0;
        mController.setReadOnlyDiagnosticRf(false);
    }
    if(mDiagnosticScan) {
        if(mController.idleForManagedOperation()) {mDiagnosticScan=false;mController.setReadOnlyDiagnosticRf(false);logDiagnosticSummary();}
        return; // RF-only scan never enters assignment/key persistence workflow.
    }
    if (mKeyImportPhase == KeyImportPhase::Extracting &&
        mController.keyExtractStatus() == IoHomeController::KeyExtractStatus::Timeout)
    {
        mKeyImportPhase = KeyImportPhase::Timeout;
        logInfoP("ETS key import: extraction timed out");
        return;
    }

    if (mKeyImportPhase == KeyImportPhase::Verifying && !mController.isKeyExtractionActive())
    {
        if (!mKeyImportKey.valid || mKeyImportHubNodeId == 0 ||
            mController.state() != ControllerState::Idle)
        {
            mKeyImportPhase = KeyImportPhase::Failed;
            logInfoP("ETS key import: extracted identity is incomplete");
            return;
        }

        // Import network membership material, never the peer's sender identity.
        // Existing paired identities stay stable; a known collision needs
        // explicit commissioning rather than an automatic address replacement.
        mController.observeForeignController(mKeyImportHubNodeId);
        mController.setSystemKey(mKeyImportKey.key);
        if(!prepareTwoWayPersistence()) {
            mKeyImportPhase=KeyImportPhase::Failed;
            logInfoP("ETS key import: key captured but durable network commit failed; no discovery TX");
            return;
        }
        openknx.flash.save();

        mKeyImportPhase = KeyImportPhase::Scanning;
        mKeyImportBroadcastComplete = false;
        mKeyImportDirectedCandidateIndex = 0;
        mKeyImportDirectedNodeId = 0;
        mKeyImportDirectedAwaiting = false;
        mKeyImportDirectedTriedGeneric = false;
        logInfoP("ETS key import: key captured hub=%06X gateway=%06X extraction=%06X; controller authorization unverified",
                 mKeyImportHubNodeId, mController.getOwnNodeId(), mKeyImportExtractionNodeId);
        if (mController.twoWayIdentityCollision()) {
            mKeyImportPhase = KeyImportPhase::Failed;
            logInfoP("ETS key import: identity collision; key retained, active discovery blocked; explicit re-pairing required");
            return;
        }
        logInfoP("ETS key import: starting authenticated discovery as 0x%06X",
                 mController.getOwnNodeId());
        mController.startDiscovery(true);
        if (mController.state() != ControllerState::DiscoverySending &&
            mController.state() != ControllerState::DiscoveryListening)
        {
            mKeyImportPhase = KeyImportPhase::Failed;
            logInfoP("ETS key import: authenticated discovery could not start");
        }
        return;
    }

    if (mKeyImportPhase == KeyImportPhase::Scanning &&
        mController.state() == ControllerState::Idle)
    {
        if (!mKeyImportBroadcastComplete)
        {
            mKeyImportBroadcastComplete = true;
            logInfoP("ETS key import: broadcast discovery complete, %u device(s); checking %u passive candidate(s)",
                     static_cast<unsigned>(mKeyImportDeviceCount),
                     static_cast<unsigned>(mKeyImportCandidateCount));
        }
        else if (mKeyImportDirectedAwaiting)
        {
            mKeyImportDirectedAwaiting = false;
            const KeyImportCandidate &lPrevious =
                mKeyImportCandidates[mKeyImportDirectedCandidateIndex];
            const uint8_t lPreviousFreqIdx = ioHomePreferredDirectedFrequencyIndex(
                lPrevious.requestFreqIdx, lPrevious.lastRxFreqIdx);
            if (!findKeyImportDevice(lPrevious.nodeId) &&
                !mKeyImportDirectedTriedGeneric &&
                lPreviousFreqIdx < IOHC_NUM_FREQUENCIES &&
                IOHC_FREQUENCIES[lPreviousFreqIdx] != IOHC_FREQ_2)
            {
                mKeyImportDirectedTriedGeneric = true;
                if (mController.verifyKnownNetworkNode(lPrevious.nodeId,
                                                       mKeyImportKey.key, 0xFF))
                {
                    mKeyImportDirectedAwaiting = true;
                    logInfoP("ETS key import: candidate 0x%06X had no verified reply on observed freq=%lu; retrying normal 2W freq=%lu",
                             lPrevious.nodeId,
                             static_cast<unsigned long>(IOHC_FREQUENCIES[lPreviousFreqIdx]),
                             static_cast<unsigned long>(IOHC_FREQ_2));
                    return;
                }
            }
            if (!findKeyImportDevice(lPrevious.nodeId))
            {
                ++mKeyImportDirectedFailures;
                logInfoP("ETS key import: candidate 0x%06X verification failed after directed request",
                         lPrevious.nodeId);
            }
            mKeyImportDirectedNodeId = 0;
            if (mKeyImportDirectedCandidateIndex < mKeyImportCandidateCount)
                ++mKeyImportDirectedCandidateIndex;
        }

        while (mKeyImportDirectedCandidateIndex < mKeyImportCandidateCount) {
            const auto node=mKeyImportCandidates[mKeyImportDirectedCandidateIndex].nodeId;
            const auto *device=findKeyImportDevice(node);
            if(!device)break;
            ++mDiscoveryEvidence.candidateSkipped;
            logInfoP("IOHC_CANDIDATE session=%lu node=%06X action=skip reason=%s diagnostic_verify_allowed=1",
                (unsigned long)mDiscoveryEvidence.session,node,
                (mDiscoveryEvidence.find(node)&&(mDiscoveryEvidence.find(node)->flags&IoHomeDiscoveryEvidence::Active2b))?"already_active_2b":device->directedVerified?"already_directed_verified":"already_in_inventory_unverified");
            ++mKeyImportDirectedCandidateIndex;
        }

        if (mKeyImportDirectedCandidateIndex < mKeyImportCandidateCount)
        {
            const KeyImportCandidate &lCandidateInfo =
                mKeyImportCandidates[mKeyImportDirectedCandidateIndex];
            const uint32_t lCandidate = lCandidateInfo.nodeId;
            logInfoP("IOHC_CANDIDATE session=%lu node=%06X action=probe reason=no_fresh_gateway_evidence",(unsigned long)mDiscoveryEvidence.session,lCandidate);
            const uint8_t lObservedFreqIdx = ioHomePreferredDirectedFrequencyIndex(
                lCandidateInfo.requestFreqIdx, lCandidateInfo.lastRxFreqIdx);
            const uint8_t lTxFreqIdx = lObservedFreqIdx < IOHC_NUM_FREQUENCIES
                                           ? lObservedFreqIdx : 0xFF;
            if (mController.verifyKnownNetworkNode(lCandidate, mKeyImportKey.key,
                                                   lTxFreqIdx))
            {
                mKeyImportDirectedNodeId = lCandidate;
                mKeyImportDirectedAwaiting = true;
                mKeyImportDirectedTriedGeneric = lTxFreqIdx == 0xFF ||
                    IOHC_FREQUENCIES[lTxFreqIdx] == IOHC_FREQ_2;
                logInfoP("ETS key import: verifying known node=0x%06X observedFreq=%lu txFreq=%lu rssi=%d",
                         lCandidate,
                         static_cast<unsigned long>(lObservedFreqIdx < IOHC_NUM_FREQUENCIES
                                                        ? IOHC_FREQUENCIES[lObservedFreqIdx] : 0),
                         static_cast<unsigned long>(lTxFreqIdx < IOHC_NUM_FREQUENCIES
                                                        ? IOHC_FREQUENCIES[lTxFreqIdx] : IOHC_FREQ_2),
                         lCandidateInfo.lastRssi);
                return;
            }

            logInfoP("IOHC_CANDIDATE action=not_queued reason=queue_busy_or_RF_admission node=0x%06X",
                     lCandidate);
            ++mKeyImportDirectedFailures;
            ++mKeyImportDirectedCandidateIndex;
            return;
        }

        mKeyImportPhase = KeyImportPhase::Complete;
        logInfoP("ETS key import: key_capture=%s inventory=%s devices=%u passive_candidates=%u directed_verified=%u directed_failed=%u gateway=%06X hub=%06X%s",
                 mKeyImportKey.valid?"captured":"missing",mKeyImportDeviceCount?"nodes_found":"no_node_ids",
                 unsigned(mKeyImportDeviceCount),unsigned(mKeyImportCandidateCount),unsigned(mKeyImportDirectedSuccesses),
                 unsigned(mKeyImportDirectedFailures),mController.getOwnNodeId(),mKeyImportHubNodeId,
                 mKeyImportOverflow?" (result buffer full)":"");
        if(!mKeyImportDeviceCount)logInfoP("ETS key import: key stored; no actuator identity verified or channel assigned; key capture is not controller authorization");
    }
}

uint8_t IoHomecontrol::assignKeyImportDevice(uint8_t iResultIndex,
                                             uint8_t iChannelIndex,
                                             uint8_t &oExistingChannel)
{
    oExistingChannel = 0xFF;
    if (mKeyImportPhase != KeyImportPhase::Complete ||
        iResultIndex >= mKeyImportDeviceCount ||
        !mKeyImportDevices[iResultIndex].valid)
        return 0x03;

    const KeyImportDevice &lDevice = mKeyImportDevices[iResultIndex];
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        if (mChannels[i] != nullptr && mChannels[i]->getNodeId() == lDevice.nodeId)
        {
            if(mChannels[i]->is1W()||std::memcmp(mChannels[i]->getEncryptionKey(),mKeyImportKey.key,16))
                return 0x04; // same node with different network identity is a conflict
            oExistingChannel = i;
            return 0x01;
        }
    }

    if (iChannelIndex >= mNumChannels || mChannels[iChannelIndex] == nullptr ||
        mChannels[iChannelIndex]->getNodeId() != 0 ||
        mChannels[iChannelIndex]->isOperational())
        return 0x02;

    if (!applyKeyImportDeviceToChannel(lDevice, iChannelIndex))
        return 0x02;

    openknx.flash.save();
    return 0x00;
}

bool IoHomecontrol::applyKeyImportDeviceToChannel(const KeyImportDevice &iDevice,
                                                  uint8_t iChannelIndex)
{
    if (iChannelIndex >= mNumChannels || mChannels[iChannelIndex] == nullptr ||
        mChannels[iChannelIndex]->getNodeId() != 0 ||
        mChannels[iChannelIndex]->isOperational())
        return false;

    if(!persistTwoWayAssignment(iChannelIndex,iDevice.nodeId,mKeyImportKey.key,iDevice.protocolIdentity))return false;
    IoHomecontrolChannel *lChannel = mChannels[iChannelIndex];
    lChannel->setIs1W(false);
    lChannel->setNodeId(iDevice.nodeId);
    lChannel->setEncryptionKey(mKeyImportKey.key);
    lChannel->setOneWayEnrolled(false);
    if (iDevice.protocolIdentity.powerSaveMode != IoHomePowerMode::Unknown)
        lChannel->setLowPower2W(
            iDevice.protocolIdentity.powerSaveMode == IoHomePowerMode::LowPower);
    else
        lChannel->clearLearnedLowPower2W();
    if (iDevice.protocolIdentity.valid)
        lChannel->onProtocolIdentity(iDevice.nodeId, iDevice.protocolIdentity);
    logInfoP("ETS key import: assigned 0x%06X to channel %u",
             iDevice.nodeId, static_cast<unsigned>(iChannelIndex + 1));
    return true;
}

IoHomecontrolChannel *IoHomecontrol::getChannel(uint8_t iIndex)
{
    if (iIndex < mNumChannels)
        return mChannels[iIndex];
    return nullptr;
}

// --- Own node ID and system key initialization ---

void IoHomecontrol::deriveOwnNodeId()
{
    // The global node ID belongs to the 2W system identity.
    if (mController.getOwnNodeId() != 0)
    {
        logDebugP("Own node ID restored: %06X", mController.getOwnNodeId());
        return;
    }

    // Provision a random unicast sender once. Restored identities are preserved
    // above; neither hub/remote IDs nor MAC/serial suffixes define this address.
    uint32_t lNodeId = 0x800001; // non-ESP32 fallback
#ifdef ESP32
    do { lNodeId = esp_random() & 0x00FFFFFF; }
    while (getAddressClass(lNodeId) != IoHomeAddressClass::Unicast);
#endif
    mController.setOwnNodeId(lNodeId);
    logDebugP("Own node ID: %06X", lNodeId);
}

void IoHomecontrol::initSystemKey()
{
    // The system key is generated once and persisted in flash alongside pairing data.
    // If no key exists yet (all zeros), generate a random one.
    // NOTE: The OpenKNX framework restores flash via readFlash() AFTER setup(), so this is
    // also re-run once from processAfterStartupDelay() to provision a key that survives the
    // restore. The check below keeps it idempotent: a restored (non-zero) key is left intact.
    const uint8_t *lExisting = mController.getSystemKey();
    bool lAllZero = true;
    for (uint8_t i = 0; i < 16; i++)
    {
        if (lExisting[i] != 0)
        {
            lAllZero = false;
            break;
        }
    }

    if (lAllZero)
    {
        uint8_t lKey[16];
#ifdef ESP32
        for (uint8_t i = 0; i < 16; i += 4)
        {
            uint32_t r = esp_random();
            lKey[i] = (r >> 0) & 0xFF;
            lKey[i + 1] = (r >> 8) & 0xFF;
            lKey[i + 2] = (r >> 16) & 0xFF;
            lKey[i + 3] = (r >> 24) & 0xFF;
        }
#else
        for (uint8_t i = 0; i < 16; i++)
            lKey[i] = rand() & 0xFF;
#endif
        mController.setSystemKey(lKey);
        logDebugP("Generated new system key");
        openknx.flash.save(true); // persist immediately, bypass write throttle
    }
}

bool IoHomecontrol::generateOneWayControllerProfile(IoHomecontrolChannel *iChannel)
{
    if (!iChannel)
        return false;

    uint32_t lNodeId = 0;
    for (uint8_t attempt = 0; attempt < 32; attempt++)
    {
#ifdef ESP32
        lNodeId = (esp_random() & 0x007FFFFF) | 0x00800000;
#else
        lNodeId = (static_cast<uint32_t>(rand()) & 0x007FFFFF) | 0x00800000;
#endif
        bool lUnique = lNodeId != mController.getOwnNodeId();
        for (uint8_t i = 0; lUnique && i < mNumChannels; i++)
        {
            if (mChannels[i] &&
                (mChannels[i]->getNodeId() == lNodeId ||
                 mChannels[i]->getOneWayControllerNodeId() == lNodeId))
                lUnique = false;
        }
        if (lUnique)
            break;
        lNodeId = 0;
    }
    if (lNodeId == 0)
        return false;

    uint8_t lKey[16];
#ifdef ESP32
    for (uint8_t i = 0; i < sizeof(lKey); i += 4)
    {
        const uint32_t lRandom = esp_random();
        lKey[i] = (lRandom >> 0) & 0xFF;
        lKey[i + 1] = (lRandom >> 8) & 0xFF;
        lKey[i + 2] = (lRandom >> 16) & 0xFF;
        lKey[i + 3] = (lRandom >> 24) & 0xFF;
    }
#else
    for (uint8_t &lByte : lKey)
        lByte = rand() & 0xFF;
#endif

    iChannel->setOneWayControllerNodeId(lNodeId);
    iChannel->setOneWayControllerKey(lKey);
    // The stored value is the last sequence used. Starting at zero makes the
    // first frame use sequence 1 when the controller increments before TX.
    iChannel->setSequence1W(0);
    if (iChannel->getOneWayControllerManufacturer() == 0)
        iChannel->setOneWayControllerManufacturer(static_cast<uint8_t>(IoHomeManufacturer::Somfy));
    logInfoP("Generated 1W controller profile: remote=0x%06X", lNodeId);
    return true;
}

bool IoHomecontrol::ensureOneWayControllerProfile(IoHomecontrolChannel *iChannel)
{
    if (!iChannel || !iChannel->is1W())
        return false;

    // Resolve the effective profile: a channel may share another channel's 1W
    // remote identity (linked profile) or own its identity directly.
    IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(iChannel);
    if (!lProfile)
        lProfile = iChannel;

    if (lProfile->hasOneWayControllerIdentity())
    {
        // Keep the channel's working key in sync with the resolved profile.
        iChannel->setEncryptionKey(lProfile->getOneWayControllerKey());
        return true;
    }

    // The profile is empty (remote=0 / key=missing). Provision it on demand so
    // ETS- or console-triggered 1W pairing can build the authenticated
    // 0x2E/0x30/0x39 frames. generateOneWayControllerProfile() keeps a
    // non-zero (ETS-configured) manufacturer untouched.
    if (!generateOneWayControllerProfile(lProfile))
        return false;

    iChannel->setEncryptionKey(lProfile->getOneWayControllerKey());
    openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
    logInfoP("Auto-generated missing 1W controller profile for channel %u (remote=0x%06X, mfg=0x%02X)",
             static_cast<unsigned>(oneWayProfileIndex(lProfile) + 1),
             static_cast<unsigned long>(lProfile->getOneWayControllerNodeId()),
             static_cast<unsigned>(lProfile->getOneWayControllerManufacturer()));
    return true;
}

void IoHomecontrol::consolidateOneWayProfileSequences()
{
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        IoHomecontrolChannel *lChannel = mChannels[i];
        IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(lChannel);
        if (!lChannel || !lProfile || !lChannel->hasOneWayControllerIdentity())
            continue;
        const bool lSameIdentity =
            lChannel->getOneWayControllerNodeId() == lProfile->getOneWayControllerNodeId() &&
            memcmp(lChannel->getOneWayControllerKey(), lProfile->getOneWayControllerKey(), 16) == 0;
        if (lSameIdentity && lChannel->getSequence1W() > lProfile->getSequence1W())
            lProfile->setSequence1W(lChannel->getSequence1W());
    }
}

uint8_t IoHomecontrol::oneWayProfileIndex(IoHomecontrolChannel *iProfile) const
{
    if (!iProfile)
        return 0xFF;
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        if (mChannels[i] == iProfile)
            return i;
    }
    return 0xFF;
}

bool IoHomecontrol::oneWayProfileUsedByPairedChannel(IoHomecontrolChannel *iProfile) const
{
    if (!iProfile)
        return false;
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        if (mChannels[i] && mChannels[i]->isOperational() &&
            mController.oneWayProfileForChannel(mChannels[i]) == iProfile)
            return true;
    }
    return false;
}

void IoHomecontrol::initOneWayControllerProfiles()
{
    bool lChanged = false;
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        IoHomecontrolChannel *lChannel = mChannels[i];
        if (!lChannel || !lChannel->is1W())
            continue;

        IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(lChannel);
        if (!lProfile)
            lProfile = lChannel;

        if (!lProfile->hasOneWayControllerIdentity())
        {
            // 1W remotes are first-class identities. Do not silently reuse the
            // global 2W gateway/controller node/key here; that is available only
            // through the explicit diagnostic command `iohcNN 1wctrl reuse2w`.
            if (lChannel->isPaired())
            {
                logInfoP("1W ch%u has a paired target but no independent 1W remote profile; generating a new remote identity, re-learn may be required",
                         static_cast<unsigned>(i + 1));
            }
            lChanged |= generateOneWayControllerProfile(lProfile);
        }
        else if (identityEquals2W(lProfile->getOneWayControllerNodeId(),
                                  lProfile->getOneWayControllerKey(),
                                  mController.getOwnNodeId(),
                                  mController.getSystemKey()))
        {
            logInfoP("1W profile ch%u explicitly uses the 2W identity; generate/import a separate 1W profile for normal operation",
                     static_cast<unsigned>(oneWayProfileIndex(lProfile) + 1));
        }

        lChannel->setEncryptionKey(lProfile->getOneWayControllerKey());
    }

    consolidateOneWayProfileSequences();
    if (lChanged)
        openknx.flash.save(true); // setup-time identity change must not be throttled
}

void IoHomecontrol::applyOneWayControllerConfiguration()
{
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        IoHomecontrolChannel *lChannel = mChannels[i];
        if (!lChannel || !lChannel->is1W())
            continue;
        IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(lChannel);
        if (!lProfile)
            continue;
        if (lProfile == lChannel && lChannel->getConfigured1WManufacturer() != 0)
            lProfile->setOneWayControllerManufacturer(lChannel->getConfigured1WManufacturer());
        if (identityEquals2W(lProfile->getOneWayControllerNodeId(),
                             lProfile->getOneWayControllerKey(),
                             mController.getOwnNodeId(),
                             mController.getSystemKey()))
        {
            logInfoP("1W ch%u effective profile reuses 2W identity; this is diagnostic/legacy only",
                     static_cast<unsigned>(i + 1));
        }
        lChannel->setEncryptionKey(lProfile->getOneWayControllerKey());
    }
}

uint8_t IoHomecontrol::countPairedChannels() const
{
    uint8_t lCount = 0;
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        if (mChannels[i] != nullptr && mChannels[i]->isOperational())
            lCount++;
    }
    return lCount;
}

uint8_t IoHomecontrol::configuredChannelCount() const
{
    if(kIoHomeStandaloneDiag&&!knx.configured())return 1;
    return IOHC_ChannelCount;
}

void IoHomecontrol::restoreChannelFlashState(uint8_t iIndex, const FlashChannelState &iState)
{
    if (iIndex >= IOHC_ChannelCount || !iState.valid)
        return;

    if (iIndex >= mNumChannels || mChannels[iIndex] == nullptr)
    {
        mPendingFlashChannels[iIndex] = iState;
        return;
    }

    IoHomecontrolChannel *lChannel = mChannels[iIndex];
    if (iState.paired)
    {
        lChannel->setNodeId(iState.nodeId);
        lChannel->setEncryptionKey(iState.key);
    }

    if (iState.hasLearnedLowPower2W)
        lChannel->setLowPower2W(iState.lowPower2W);
    else
        lChannel->clearLearnedLowPower2W();
    lChannel->setOneWayEnrolled(iState.oneWayEnrolled);
    if (iState.is1W != lChannel->is1W())
        logInfoP("Flash restore: channel %u was saved as %s while ETS runtime config is %s; using ETS protocol mode",
                 static_cast<unsigned>(iIndex + 1),
                 iState.is1W ? "1W" : "2W",
                 lChannel->is1W() ? "1W" : "2W");
    lChannel->setSequence1W(iState.sequence1W);
    lChannel->setOneWayControllerNodeId(iState.oneWayControllerNodeId);
    lChannel->setOneWayControllerKey(iState.oneWayControllerKey);
    lChannel->setOneWayControllerManufacturer(iState.oneWayControllerManufacturer);
    if (iState.protocolIdentity.valid)
        lChannel->onProtocolIdentity(iState.ioAddress, iState.protocolIdentity);
    lChannel->restoreProductIdentityEvidence(iState.productIdentityEvidence);
}

void IoHomecontrol::applyPendingFlashChannelState()
{
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        if (!mPendingFlashChannels[i].valid)
            continue;

        FlashChannelState lState = mPendingFlashChannels[i];
        mPendingFlashChannels[i] = FlashChannelState{};
        restoreChannelFlashState(i, lState);
    }
}

bool IoHomecontrol::isPairingState(ControllerState iState) const
{
    return iState >= ControllerState::PairSendDiscovery && iState <= ControllerState::PairWaitSetConfig1FinalResponse;
}

OpenKNX::Led::FunctionGroup *IoHomecontrol::statusLedFunction()
{
    return openknx.ledFunctions.get(OPENKNX_LEDFUNC_IOHC_STATE);
}

void IoHomecontrol::applyStatusLedMode(StatusLedMode iMode)
{
    auto *lLed = statusLedFunction();
    switch (iMode)
    {
    case StatusLedMode::IdleUnpaired:
        lLed->pulsing(1400);
        break;
    case StatusLedMode::IdlePaired:
        lLed->on();
        break;
    case StatusLedMode::Pairing:
        lLed->blinking(140);
        break;
    case StatusLedMode::Unknown:
    default:
        lLed->off();
        break;
    }
    mStatusLedMode = iMode;
}

void IoHomecontrol::updateStatusLed()
{
    auto *lLed = statusLedFunction();
    const uint32_t lNow = millis();
    const ControllerState lState = mController.state();

    // Transition-triggered signals for pairing end states.
    if (lState != mLastControllerState)
    {
        if (lState == ControllerState::PairComplete)
        {
            lLed->flash(220);
            mLedEffectUntil = lNow + 450;
            mLedEffectIsError = false;
            if (mAutoSpeDiscoveryAfterPairing && !mPendingPostPairSpeDiscovery)
            {
                mPendingPostPairSpeDiscovery = true;
                logInfoP("Auto-SPE: queued encrypted post-pairing discovery");
            }
        }
        else if (lState == ControllerState::PairFailed)
        {
            lLed->errorCode(2);
            mLedEffectUntil = lNow + 3500;
            mLedEffectIsError = true;
            mPendingPostPairSpeDiscovery = false;
        }
        mLastControllerState = lState;
    }

    // Short visual acknowledge if number of paired channels changed.
    const uint8_t lPairedCount = countPairedChannels();
    if (mLastPairedCount != 0xFF && lPairedCount != mLastPairedCount)
    {
        lLed->flash(120);
        mLedEffectUntil = lNow + 260;
        mLedEffectIsError = false;
        if (mAutoSpeDiscoveryAfterPairing && !mPendingPostPairSpeDiscovery && lPairedCount > mLastPairedCount)
        {
            mPendingPostPairSpeDiscovery = true;
            logInfoP("Auto-SPE: queued encrypted post-pairing discovery");
        }
    }
    mLastPairedCount = lPairedCount;

    // Keep temporary effects active, then return to base mode.
    if (mLedEffectUntil != 0)
    {
        if (lNow < mLedEffectUntil)
            return;

        if (mLedEffectIsError)
            lLed->errorCode(0);

        mLedEffectUntil = 0;
        mLedEffectIsError = false;
        mStatusLedMode = StatusLedMode::Unknown;
    }

    StatusLedMode lTargetMode;
    if (isPairingState(lState))
        lTargetMode = StatusLedMode::Pairing;
    else if (lPairedCount > 0)
        lTargetMode = StatusLedMode::IdlePaired;
    else
        lTargetMode = StatusLedMode::IdleUnpaired;

    if (lTargetMode != mStatusLedMode)
        applyStatusLedMode(lTargetMode);
}

// --- OpenKNX::Module interface ---

#if defined(IOHC_STANDALONE_DIAG) && IOHC_STANDALONE_DIAG
// The framework's default Base wrappers skip setup/loop when unconfigured.
void IoHomecontrol::setup(bool configured) {
    (void)configured;
    mStandaloneStartupAtMs=millis();
    setup();
}
void IoHomecontrol::loop(bool configured) {
    if(!configured&&!mStandaloneStartupReady) {
        // Common's startup hook only runs with KNX configured. Give the module
        // its own delay, then use the SAME restore/provisioning hook exactly once.
        if(uint32_t(millis()-mStandaloneStartupAtMs)<IOHC_STANDALONE_STARTUP_DELAY_MS)return;
        processAfterStartupDelay();
        mStandaloneStartupReady=true;
    }
    loop();
}
#endif

void IoHomecontrol::setup()
{
    logDebugP("setup");

#if defined(ARDUINO_ARCH_RP2040) && defined(IOHC_RP2040_CHECKED_STORAGE) && IOHC_RP2040_CHECKED_STORAGE
    if(!IoHomeRp2040Storage::begin())logInfoP("Checked LittleFS storage unavailable; identity operations fail closed");
#endif
    // Wire controller back-pointer
    mController.setModule(this);

    // Initialize radio hardware
    mController.init();

    // Derive own node ID from MAC
    deriveOwnNodeId();

    // Create channels from ETS configuration
    mNumChannels = configuredChannelCount();
    logDebugP("Available channels: %d", mNumChannels);

    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        mChannels[i] = new IoHomecontrolChannel(i, mController);
        mChannels[i]->setup();
    }
    applyPendingFlashChannelState();

    // IMPORTANT: Do NOT generate/persist the system key or 1W controller
    // profiles here. The OpenKNX framework restores persisted flash via
    // readFlash() only AFTER all setup() calls have run. Generating an identity
    // now and saving it would overwrite the persisted pairing data in flash
    // before it is restored, so a paired channel would come back unpaired.
    // Identity/profile provisioning is therefore deferred to
    // processAfterStartupDelay() (run exactly once after the restore).

    // Report module status OK
    if(knx.configured())KoIOHC_ModuleStatus.value(true, DPT_Switch);

    mLastControllerState = mController.state();
    mLastPairedCount = countPairedChannels();
    mStatusLedMode = StatusLedMode::Unknown;
    updateStatusLed();
}

void IoHomecontrol::loop()
{
    // During ETS table programming, Flash::save(true) still declines writes.
    // Do not run the RF/controller state machines until persistence is usable.
    bool startupReady=openknx.afterStartupDelay();
#if defined(IOHC_STANDALONE_DIAG) && IOHC_STANDALONE_DIAG
    startupReady=startupReady||mStandaloneStartupReady;
#endif
    if (!ioHomeServiceEnabled(knx.configured()) || !startupReady || !mIdentityRestoreInitDone)
        return;

    // Radio diagnostics take exclusive ownership of the radio so the controller
    // loop cannot consume TX completion and restart RX underneath them.
    if (mRadioDiagnostic.active)
        processRadioDiagnostic();
    else
        mController.loop();

    if (!mRadioDiagnostic.active)
        processKeyImportWorkflow();
    updateCommissioningJob();
    recordCommissioningOutcome();
    serviceMetadataSnapshots();
    serviceBatteryDiagnostic();

    if (!mRadioDiagnostic.active)
        processMetadataRefresh();

    if (mPendingImportMetadataRetry && !mRadioDiagnostic.active &&
        mController.state() == ControllerState::Idle &&
        static_cast<int32_t>(millis() - mImportMetadataRetryAtMs) >= 0)
    {
        mPendingImportMetadataRetry = false;
        logInfoP("ETS key import: best-effort SPE metadata retry");
        mController.startDiscovery(true);
    }

    if (mPendingPostPairSpeDiscovery && !mRadioDiagnostic.active &&
        mController.state() == ControllerState::Idle)
    {
        mPendingPostPairSpeDiscovery = false;
        logInfoP("Auto-SPE: starting encrypted sub-device discovery");
        mController.startDiscovery(true);
    }

    // Update discovery status feedback (KO#22)
    ControllerState lState = mController.state();
    bool lDiscoveryActive = (lState == ControllerState::DiscoverySending ||
                             lState == ControllerState::DiscoveryListening);
    if (lDiscoveryActive != mLastDiscoveryActive)
    {
        if(knx.configured())KoIOHC_DiscoveryActive.value(lDiscoveryActive, DPT_Switch);
        mLastDiscoveryActive = lDiscoveryActive;
    }

    // Update network scan status feedback (KO#24)
    bool lScanActive = mController.isNetworkScanActive();
    if (lScanActive != mLastScanActive)
    {
        if(knx.configured())KoIOHC_NetworkScanActive.value(lScanActive, DPT_Switch);
        mLastScanActive = lScanActive;
    }

    // Remote observation: report observed remote addresses (KO#25, Feature 5)
    if (knx.configured() && ParamIOHC_RemoteObserve)
    {
        uint8_t lObservedCount = mRemoteMap.observedCount();
        if (lObservedCount > mLastObservedCount)
        {
            uint32_t lAddr = mRemoteMap.observedAddress(lObservedCount - 1);
            KoIOHC_ObservedRemote.value(lAddr, Dpt(12, 1));
            logDebugP("Observed remote: 0x%06X", lAddr);
        }
        mLastObservedCount = lObservedCount;
    }

    // Process all channels
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        mChannels[i]->loop();
    }

    updateStatusLed();
}

void IoHomecontrol::processMetadataRefresh()
{
    if (!mMetadataRefreshActive ||
        mMetadataRefreshChannel >= mNumChannels ||
        mController.state() != ControllerState::Idle ||
        static_cast<int32_t>(millis() - mMetadataRefreshNextMs) < 0)
        return;

    IoHomecontrolChannel *lChannel = mChannels[mMetadataRefreshChannel];
    if (!lChannel || !lChannel->isPaired() || lChannel->is1W())
    {
        mMetadataRefreshActive = false;
        return;
    }

    static constexpr IoHomeCommand kRequests[] = {
        IoHomeCommand::GetName,
        IoHomeCommand::GetGeneralInfo1,
        IoHomeCommand::GetGeneralInfo2,
    };
    if (mMetadataRefreshStep >= sizeof(kRequests) / sizeof(kRequests[0]))
    {
        mMetadataRefreshActive = false;
        return;
    }
    const IoHomeCommand lRequest = kRequests[mMetadataRefreshStep];
    if (!mController.sendCommand(lChannel->getNodeId(),
                                 lChannel->getEncryptionKey(), lRequest,
                                 0, 0xFF, 0xFF, 1))
        return; // Busy queue: retry later without dropping a refresh step.

    logInfoP("Metadata refresh: queued %s for 0x%06X (%u/3)",
             IoHomeController::commandName(lRequest), lChannel->getNodeId(),
             static_cast<unsigned>(mMetadataRefreshStep + 1));
    ++mMetadataRefreshStep;
    mMetadataRefreshNextMs = millis() +
        ioHomeMetadataRefreshStepIntervalMs(lChannel->effectiveLowPower2W());
    if (mMetadataRefreshStep == sizeof(kRequests) / sizeof(kRequests[0]))
        mMetadataRefreshActive = false;
}

bool IoHomecontrol::startRadioDiagnostic(RadioDiagnosticKind iKind, uint8_t iValue)
{
    if(mController.objectRead().active()) {logInfoP("RadioDiag: metadata object read is active");return false;}
    if (mRadioDiagnostic.active)
    {
        logInfoP("RadioDiag: another radio diagnostic is already running");
        return false;
    }

    auto lHealth = mController.radioHealth();
    mRadioDiagnostic = RadioDiagnosticState();
    mRadioDiagnostic.kind = iKind;
    mRadioDiagnostic.active = true;
    mRadioDiagnostic.prevRxScanEnabled = mController.isRxScanEnabled();
    mRadioDiagnostic.restoreFreqIdx = lHealth.currentFreqIdx;
    mRadioDiagnostic.startedAtMs = millis();

    for (uint8_t i = 0; i < kRadioDiagSweepChannelCount; i++)
        mRadioDiagnostic.sweepStats[i] = RadioSweepStat();

    if (iKind == RadioDiagnosticKind::Sweep)
    {
        if (iValue < 1)
            iValue = 1;
        mRadioDiagnostic.requestedRounds = iValue;
        logInfoP("RadioSweep: started rounds=%u", static_cast<unsigned int>(mRadioDiagnostic.requestedRounds));
    }
    else if (iKind == RadioDiagnosticKind::Soak)
    {
        if (iValue < 1)
            iValue = 1;
        mRadioDiagnostic.soakBudgetMs = static_cast<uint32_t>(iValue) * 1000UL;
        logInfoP("RadioSoak: started seconds=%u", static_cast<unsigned int>(iValue));
    }
    else
    {
        logInfoP("RadioTxTest: started");
    }

    mController.setRxScanEnabled(false);
    mController.radio().standby();
    return true;
}

void IoHomecontrol::advanceRadioDiagnosticFrequency()
{
    mRadioDiagnostic.currentFreqPos++;
    if (mRadioDiagnostic.currentFreqPos >= kRadioDiagSweepChannelCount)
    {
        mRadioDiagnostic.currentFreqPos = 0;
        mRadioDiagnostic.completedRounds++;
    }
}

bool IoHomecontrol::deferRadioDiagnosticBusy()
{
    if (mRadioDiagnostic.busySinceMs == 0)
        mRadioDiagnostic.busySinceMs = millis();

    return millis() - mRadioDiagnostic.busySinceMs < kRadioDiagBusyRetryTimeoutMs;
}

void IoHomecontrol::clearRadioDiagnosticBusy()
{
    mRadioDiagnostic.busySinceMs = 0;
}

bool IoHomecontrol::restoreRadioDiagnosticReceive()
{
#if defined(RADIO_SX1262)
    if (mRadioDiagnostic.restoreFreqIdx < IOHC_NUM_FREQUENCIES)
    {
        if (mController.radio().setFrequencyBlocking(IOHC_FREQUENCIES[mRadioDiagnostic.restoreFreqIdx]) == RadioError::Busy)
            return false;
    }
    else if (mController.radio().setFrequencyBlocking(IOHC_FREQ_2) == RadioError::Busy)
    {
        return false;
    }

    if (mController.startReceive(true) == RadioError::Busy)
        return false;
#else
    const uint32_t lRestoreFreq = (mRadioDiagnostic.restoreFreqIdx < IOHC_NUM_FREQUENCIES)
                                      ? IOHC_FREQUENCIES[mRadioDiagnostic.restoreFreqIdx]
                                      : IOHC_FREQ_2;
    if (mController.radio().setFrequency(lRestoreFreq) != RadioError::None)
        return false;
    if (mController.startReceive() != RadioError::None)
        return false;
#endif
    mController.setRxScanEnabled(mRadioDiagnostic.prevRxScanEnabled);
    return true;
}

bool IoHomecontrol::forceRestoreRadioDiagnosticReceive()
{
    mController.radio().standby();
#if defined(RADIO_SX1262)
    const RadioError lErr = mController.startReceive(true);
#else
    const RadioError lErr = mController.startReceive();
#endif
    if (lErr == RadioError::None)
    {
        mController.setRxScanEnabled(mRadioDiagnostic.prevRxScanEnabled);
        return true;
    }

    mRadioDiagnostic.lastError = lErr;
    logInfoP("RadioDiag: forced RX restore failed err=%d", static_cast<int>(lErr));
    return false;
}

void IoHomecontrol::recordRadioDiagnosticSweepSuccess(RadioSweepStat &iStat, uint32_t iWaitedMs, uint16_t iIrq)
{
    clearRadioDiagnosticBusy();
    if (iWaitedMs > iStat.maxWaitMs)
        iStat.maxWaitMs = iWaitedMs;
    iStat.okCount++;
    mRadioDiagnostic.totalOk++;
    iStat.lastIrq = iIrq;
    iStat.lastTxStatus = mController.radio().lastTxSetStatus();
    iStat.lastDevErr = mController.radio().debugReadDeviceErrors();
    mRadioDiagnostic.txInProgress = false;
    advanceRadioDiagnosticFrequency();
}

void IoHomecontrol::recordRadioDiagnosticSweepFailure(RadioSweepStat &iStat, bool iTimeout)
{
    if (iTimeout)
    {
        iStat.timeoutCount++;
        mRadioDiagnostic.totalTimeout++;
    }
    else
    {
        iStat.failCount++;
        mRadioDiagnostic.totalFail++;
    }

    iStat.lastIrq = mController.radio().lastIrqStatus();
    iStat.lastTxStatus = mController.radio().lastTxSetStatus();
    iStat.lastDevErr = mController.radio().debugReadDeviceErrors();
    mController.radio().standby();
    mRadioDiagnostic.txInProgress = false;
    clearRadioDiagnosticBusy();
    advanceRadioDiagnosticFrequency();
}

void IoHomecontrol::finishRadioTxTest()
{
    const uint16_t lLastIrq = mController.radio().lastIrqStatus();
    const uint8_t lLastTxStatus = mController.radio().lastTxSetStatus();

    logInfoP("RadioTxTest: err=%d len=%d done=%d wait=%lu irq=0x%04X txSt=0x%02X stNow=0x%02X mode=%u cmd=%u irqNow=0x%04X devErrB=0x%04X devErrC=0x%04X devErrNow=0x%04X dio1=%d busy=%d",
             static_cast<int>(mRadioDiagnostic.lastError),
             static_cast<int>(sizeof(kRadioDiagPayload)),
             mRadioDiagnostic.txDone ? 1 : 0,
             static_cast<unsigned long>(mRadioDiagnostic.txWaitedMs),
             static_cast<unsigned int>(lLastIrq),
             static_cast<unsigned int>(lLastTxStatus),
             static_cast<unsigned int>(mRadioDiagnostic.statusNow),
             static_cast<unsigned int>(mRadioDiagnostic.modeNow),
             static_cast<unsigned int>(mRadioDiagnostic.cmdNow),
             static_cast<unsigned int>(mRadioDiagnostic.irqNow),
             static_cast<unsigned int>(mRadioDiagnostic.devErrBefore),
             static_cast<unsigned int>(mRadioDiagnostic.devErrCleared),
             static_cast<unsigned int>(mRadioDiagnostic.devErrNow),
             mRadioDiagnostic.dio1Now,
             mRadioDiagnostic.busyNow);

    mRadioDiagnostic = RadioDiagnosticState();
}

void IoHomecontrol::finishRadioSweep()
{
    if (mRadioDiagnostic.kind == RadioDiagnosticKind::Soak)
    {
        logInfoP("RadioSoak: seconds=%lu rounds=%lu tx=%u ok=%u fail=%u timeout=%u rxScan=%d",
                 static_cast<unsigned long>(mRadioDiagnostic.soakBudgetMs / 1000UL),
                 static_cast<unsigned long>(mRadioDiagnostic.completedRounds),
                 static_cast<unsigned int>(mRadioDiagnostic.completedRounds * kRadioDiagSweepChannelCount),
                 static_cast<unsigned int>(mRadioDiagnostic.totalOk),
                 static_cast<unsigned int>(mRadioDiagnostic.totalFail),
                 static_cast<unsigned int>(mRadioDiagnostic.totalTimeout),
                 mRadioDiagnostic.prevRxScanEnabled ? 1 : 0);
    }
    else
    {
        logInfoP("RadioSweep: rounds=%lu tx=%u ok=%u fail=%u timeout=%u rxScan=%d",
                 static_cast<unsigned long>(mRadioDiagnostic.completedRounds),
                 static_cast<unsigned int>(mRadioDiagnostic.completedRounds * kRadioDiagSweepChannelCount),
                 static_cast<unsigned int>(mRadioDiagnostic.totalOk),
                 static_cast<unsigned int>(mRadioDiagnostic.totalFail),
                 static_cast<unsigned int>(mRadioDiagnostic.totalTimeout),
                 mRadioDiagnostic.prevRxScanEnabled ? 1 : 0);
    }

    for (uint8_t i = 0; i < kRadioDiagSweepChannelCount; i++)
    {
        const auto &lStat = mRadioDiagnostic.sweepStats[i];
        logInfoP("  CH%u %luHz: ok=%u fail=%u timeout=%u maxWait=%lums txSt=0x%02X irq=0x%04X devErr=0x%04X",
                 static_cast<unsigned int>(kRadioDiagSweepChannels[i]),
                 static_cast<unsigned long>(kRadioDiagSweepFreqs[i]),
                 static_cast<unsigned int>(lStat.okCount),
                 static_cast<unsigned int>(lStat.failCount),
                 static_cast<unsigned int>(lStat.timeoutCount),
                 static_cast<unsigned long>(lStat.maxWaitMs),
                 static_cast<unsigned int>(lStat.lastTxStatus),
                 static_cast<unsigned int>(lStat.lastIrq),
                 static_cast<unsigned int>(lStat.lastDevErr));
    }

    mRadioDiagnostic = RadioDiagnosticState();
}

void IoHomecontrol::processRadioDiagnostic()
{
    if (!mRadioDiagnostic.active)
        return;

#if defined(RADIO_SX1262)
    if (mRadioDiagnostic.kind == RadioDiagnosticKind::TxTest)
    {
        if (!mRadioDiagnostic.txInProgress)
        {
            mRadioDiagnostic.devErrBefore = mController.radio().debugReadDeviceErrors();
            mController.radio().debugClearDeviceErrors();
            mRadioDiagnostic.devErrCleared = mController.radio().debugReadDeviceErrors();

            const auto lErr = mController.startDiagnosticTransmit(kRadioDiagPayload,sizeof(kRadioDiagPayload),mController.radio().defaultStartPreamble(),IOHC_FREQ_2,true);
            if (lErr == RadioError::Busy)
            {
                if (deferRadioDiagnosticBusy())
                    return;

                mRadioDiagnostic.lastError = RadioError::Busy;
                forceRestoreRadioDiagnosticReceive();
                clearRadioDiagnosticBusy();
                finishRadioTxTest();
                return;
            }

            clearRadioDiagnosticBusy();
            mRadioDiagnostic.lastError = lErr;
            if (lErr != RadioError::None)
            {
                if (!restoreRadioDiagnosticReceive())
                {
                    if (deferRadioDiagnosticBusy())
                        return;

                    forceRestoreRadioDiagnosticReceive();
                }

                clearRadioDiagnosticBusy();
                finishRadioTxTest();
                return;
            }

            mRadioDiagnostic.txInProgress = true;
            mRadioDiagnostic.txStartedAtMs = millis();
            return;
        }

        if (!mController.radio().isTxDoneBlocking())
        {
            if (millis() - mRadioDiagnostic.txStartedAtMs < kRadioDiagTxTestTimeoutMs)
                return;

            mController.radio().standby();
        }

        clearRadioDiagnosticBusy();
        mRadioDiagnostic.txDone = (mController.radio().state() != RadioState::Transmitting);
        mRadioDiagnostic.txWaitedMs = millis() - mRadioDiagnostic.txStartedAtMs;
        mRadioDiagnostic.statusNow = mController.radio().debugReadStatus();
        mRadioDiagnostic.modeNow = (mRadioDiagnostic.statusNow >> 4) & 0x07;
        mRadioDiagnostic.cmdNow = (mRadioDiagnostic.statusNow >> 1) & 0x07;
        mRadioDiagnostic.irqNow = mController.radio().debugReadIrqStatus();
        mRadioDiagnostic.devErrNow = mController.radio().debugReadDeviceErrors();
        mRadioDiagnostic.dio1Now = mController.radio().debugReadDio1Level();
        mRadioDiagnostic.busyNow = mController.radio().debugReadBusyLevel();

        if (!restoreRadioDiagnosticReceive())
        {
            if (deferRadioDiagnosticBusy())
                return;

            forceRestoreRadioDiagnosticReceive();
        }

        clearRadioDiagnosticBusy();
        finishRadioTxTest();
        return;
    }

    if (!mRadioDiagnostic.txInProgress)
    {
        if (mRadioDiagnostic.currentFreqPos == 0)
        {
            if (mRadioDiagnostic.kind == RadioDiagnosticKind::Sweep &&
                mRadioDiagnostic.completedRounds >= mRadioDiagnostic.requestedRounds)
            {
                if (!restoreRadioDiagnosticReceive())
                {
                    if (deferRadioDiagnosticBusy())
                        return;

                    forceRestoreRadioDiagnosticReceive();
                }

                clearRadioDiagnosticBusy();
                finishRadioSweep();
                return;
            }

            if (mRadioDiagnostic.kind == RadioDiagnosticKind::Soak &&
                mRadioDiagnostic.completedRounds > 0 &&
                millis() - mRadioDiagnostic.startedAtMs >= mRadioDiagnostic.soakBudgetMs)
            {
                if (!restoreRadioDiagnosticReceive())
                {
                    if (deferRadioDiagnosticBusy())
                        return;

                    forceRestoreRadioDiagnosticReceive();
                }

                clearRadioDiagnosticBusy();
                finishRadioSweep();
                return;
            }
        }

        const uint8_t lFreqPos = mRadioDiagnostic.currentFreqPos;
        auto &lStat = mRadioDiagnostic.sweepStats[lFreqPos];
        const auto lFreqErr = mController.radio().setFrequencyBlocking(kRadioDiagSweepFreqs[lFreqPos]);
        if (lFreqErr == RadioError::Busy)
        {
            if (deferRadioDiagnosticBusy())
                return;

            recordRadioDiagnosticSweepFailure(lStat, true);
            return;
        }

        clearRadioDiagnosticBusy();
        if (lFreqErr != RadioError::None)
        {
            recordRadioDiagnosticSweepFailure(lStat, false);
            return;
        }

        mController.radio().debugClearDeviceErrors();
        const auto lErr = mController.startDiagnosticTransmit(kRadioDiagPayload,sizeof(kRadioDiagPayload),mController.radio().defaultStartPreamble(),kRadioDiagSweepFreqs[lFreqPos],true);
        if (lErr == RadioError::Busy)
        {
            if (deferRadioDiagnosticBusy())
                return;

            recordRadioDiagnosticSweepFailure(lStat, true);
            return;
        }

        clearRadioDiagnosticBusy();
        if (lErr != RadioError::None)
        {
            recordRadioDiagnosticSweepFailure(lStat, false);
            return;
        }

        mRadioDiagnostic.txInProgress = true;
        mRadioDiagnostic.txStartedAtMs = millis();
        return;
    }

    const uint8_t lFreqPos = mRadioDiagnostic.currentFreqPos;
    auto &lStat = mRadioDiagnostic.sweepStats[lFreqPos];
    if (mController.radio().isTxDoneBlocking())
    {
        recordRadioDiagnosticSweepSuccess(lStat,
                                          millis() - mRadioDiagnostic.txStartedAtMs,
                                          mController.radio().lastIrqStatus());
        return;
    }

    const uint32_t lWaitedMs = millis() - mRadioDiagnostic.txStartedAtMs;
    if (lWaitedMs < kRadioDiagSweepTimeoutMs)
        return;

    const uint16_t lLastIrq = mController.radio().lastIrqStatus();
    if ((lLastIrq & SX1262_IRQ_TX_DONE) != 0)
    {
        mController.radio().standby();
        recordRadioDiagnosticSweepSuccess(lStat, lWaitedMs, lLastIrq);
        return;
    }

    const uint16_t lIrqNow = mController.radio().debugReadIrqStatus();
    if ((lIrqNow & SX1262_IRQ_TX_DONE) != 0)
    {
        mController.radio().standby();
        recordRadioDiagnosticSweepSuccess(lStat, lWaitedMs, lIrqNow);
        return;
    }

    if (mController.radio().debugReadDio1Level() > 0)
    {
        mController.radio().standby();
        recordRadioDiagnosticSweepSuccess(lStat, lWaitedMs, SX1262_IRQ_TX_DONE);
        return;
    }

    if (lWaitedMs < kRadioDiagSweepFinalTimeoutMs)
        return;

    if (lWaitedMs > lStat.maxWaitMs)
        lStat.maxWaitMs = lWaitedMs;
    recordRadioDiagnosticSweepFailure(lStat, true);
#elif defined(RADIO_SX1276)
    if (mRadioDiagnostic.kind == RadioDiagnosticKind::TxTest)
    {
        if (!mRadioDiagnostic.txInProgress)
        {
            // Start a non-blocking TX
            const auto lErr = mController.startDiagnosticTransmit(kRadioDiagPayload,sizeof(kRadioDiagPayload),mController.radio().defaultStartPreamble(),IOHC_FREQ_2);
            if (lErr == RadioError::Busy)
            {
                if (deferRadioDiagnosticBusy())
                    return;

                mRadioDiagnostic.lastError = RadioError::Busy;
                forceRestoreRadioDiagnosticReceive();
                clearRadioDiagnosticBusy();
                finishRadioTxTest();
                return;
            }

            clearRadioDiagnosticBusy();
            mRadioDiagnostic.lastError = lErr;
            if (lErr != RadioError::None)
            {
                if (!restoreRadioDiagnosticReceive())
                {
                    if (deferRadioDiagnosticBusy())
                        return;

                    forceRestoreRadioDiagnosticReceive();
                }

                clearRadioDiagnosticBusy();
                finishRadioTxTest();
                return;
            }

            mRadioDiagnostic.txInProgress = true;
            mRadioDiagnostic.txStartedAtMs = millis();
            return;
        }

        if (!mController.radio().isTxDone())
        {
            if (millis() - mRadioDiagnostic.txStartedAtMs < kRadioDiagTxTestTimeoutMs)
                return;

            mController.radio().standby();
        }

        clearRadioDiagnosticBusy();
        mRadioDiagnostic.txDone = (mController.radio().state() != RadioState::Transmitting);
        mRadioDiagnostic.txWaitedMs = millis() - mRadioDiagnostic.txStartedAtMs;
        mRadioDiagnostic.statusNow = mController.radio().debugReadRegister(REG_OPMODE);
        mRadioDiagnostic.modeNow = (mRadioDiagnostic.statusNow >> 4) & 0x07;
        mRadioDiagnostic.cmdNow = 0;
        const uint8_t lIrq1 = mController.radio().debugReadRegister(REG_IRQFLAGS1);
        const uint8_t lIrq2 = mController.radio().debugReadRegister(REG_IRQFLAGS2);
        mRadioDiagnostic.irqNow = (static_cast<uint16_t>(lIrq1) << 8) | lIrq2;
        mRadioDiagnostic.devErrNow = mController.radio().debugReadDeviceErrors();
        mRadioDiagnostic.dio1Now = 0;
        mRadioDiagnostic.busyNow = 0;

        if (!restoreRadioDiagnosticReceive())
        {
            if (deferRadioDiagnosticBusy())
                return;

            forceRestoreRadioDiagnosticReceive();
        }

        clearRadioDiagnosticBusy();
        finishRadioTxTest();
        return;
    }

    if (!mRadioDiagnostic.txInProgress)
    {
        if (mRadioDiagnostic.currentFreqPos == 0)
        {
            if (mRadioDiagnostic.kind == RadioDiagnosticKind::Sweep &&
                mRadioDiagnostic.completedRounds >= mRadioDiagnostic.requestedRounds)
            {
                if (!restoreRadioDiagnosticReceive())
                {
                    if (deferRadioDiagnosticBusy())
                        return;

                    forceRestoreRadioDiagnosticReceive();
                }

                clearRadioDiagnosticBusy();
                finishRadioSweep();
                return;
            }

            if (mRadioDiagnostic.kind == RadioDiagnosticKind::Soak &&
                mRadioDiagnostic.completedRounds > 0 &&
                millis() - mRadioDiagnostic.startedAtMs >= mRadioDiagnostic.soakBudgetMs)
            {
                if (!restoreRadioDiagnosticReceive())
                {
                    if (deferRadioDiagnosticBusy())
                        return;

                    forceRestoreRadioDiagnosticReceive();
                }

                clearRadioDiagnosticBusy();
                finishRadioSweep();
                return;
            }
        }

        const uint8_t lFreqPos = mRadioDiagnostic.currentFreqPos;
        auto &lStat = mRadioDiagnostic.sweepStats[lFreqPos];
        const auto lFreqErr = mController.radio().setFrequency(kRadioDiagSweepFreqs[lFreqPos]);
        if (lFreqErr == RadioError::Busy)
        {
            if (deferRadioDiagnosticBusy())
                return;

            recordRadioDiagnosticSweepFailure(lStat, true);
            return;
        }

        clearRadioDiagnosticBusy();
        if (lFreqErr != RadioError::None)
        {
            recordRadioDiagnosticSweepFailure(lStat, false);
            return;
        }

        const auto lErr = mController.startDiagnosticTransmit(kRadioDiagPayload,sizeof(kRadioDiagPayload),mController.radio().defaultStartPreamble(),kRadioDiagSweepFreqs[lFreqPos]);
        if (lErr == RadioError::Busy)
        {
            if (deferRadioDiagnosticBusy())
                return;

            recordRadioDiagnosticSweepFailure(lStat, true);
            return;
        }

        clearRadioDiagnosticBusy();
        if (lErr != RadioError::None)
        {
            recordRadioDiagnosticSweepFailure(lStat, false);
            return;
        }

        mRadioDiagnostic.txInProgress = true;
        mRadioDiagnostic.txStartedAtMs = millis();
        return;
    }

    const uint8_t lFreqPos = mRadioDiagnostic.currentFreqPos;
    auto &lStat = mRadioDiagnostic.sweepStats[lFreqPos];
    if (mController.radio().isTxDone())
    {
        const uint16_t lIrq = mController.radio().lastIrqStatus();
        recordRadioDiagnosticSweepSuccess(lStat, millis() - mRadioDiagnostic.txStartedAtMs, lIrq);
        return;
    }

    const uint32_t lWaitedMs = millis() - mRadioDiagnostic.txStartedAtMs;
    if (lWaitedMs < kRadioDiagSweepTimeoutMs)
        return;

    const uint8_t lIrq1 = mController.radio().debugReadRegister(REG_IRQFLAGS1);
    const uint8_t lIrq2 = mController.radio().debugReadRegister(REG_IRQFLAGS2);
    const uint16_t lLastIrq = (static_cast<uint16_t>(lIrq1) << 8) | lIrq2;
    if ((lLastIrq & 0x0008) != 0)
    {
        mController.radio().standby();
        recordRadioDiagnosticSweepSuccess(lStat, lWaitedMs, lLastIrq);
        return;
    }

    if (lWaitedMs < kRadioDiagSweepFinalTimeoutMs)
        return;

    if (lWaitedMs > lStat.maxWaitMs)
        lStat.maxWaitMs = lWaitedMs;
    recordRadioDiagnosticSweepFailure(lStat, true);
#else
    mRadioDiagnostic = RadioDiagnosticState();
    return;
#endif
}

void IoHomecontrol::processAfterStartupDelay()
{
    logDebugP("afterStartupDelay");

    // The OpenKNX framework restores persisted flash via readFlash() AFTER setup() has run.
    // Any identity/profile generated during setup() is therefore overwritten by the restore.
    // Re-run the identity/profile provisioning exactly once here (after the restore) so a
    // missing system key or empty 1W controller profile is (re)generated and persisted now.
    if (!mIdentityRestoreInitDone)
    {
        mIdentityRestoreInitDone = true;
        restoreNetwork();
        initSystemKey();
        restoreAssignmentReceipts();
        restoreMetadataSnapshots();
        initOneWayControllerProfiles();
        applyOneWayControllerConfiguration();
        // Identity restore can revoke bypass; apply the build default once afterward.
        mController.resetDutyToBuildDefault();
        logDiagnosticSummary();
    }

    mController.startReceive();

    if(!knx.configured())return; // standalone: no ETS power-on action or KO reads

    // P2: Power-on behavior per channel
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        if (!mChannels[i]->isOperational())
            continue;

        // 1W channels are one-way and cannot be polled; the status-request
        // power-on behavior is a no-op for them (requestStatus() returns false),
        // while "restore last state" still applies via a position command below.
        uint8_t _channelIndex = i; // needed by ParamIOHC_* macros
        uint8_t lBehavior = ParamIOHC_cPowerOnBeh;
        if (lBehavior == 1) // Status abfragen
        {
            logDebugP("Ch%d: power-on -> request status", i + 1);
            mChannels[i]->requestStatus();
        }
        else if (lBehavior == 2)
        {
            if (mChannels[i]->restoreLastKnownStateAfterStartup())
                logDebugP("Ch%d: power-on -> restore last state", i + 1);
            else
                logDebugP("Ch%d: power-on restore skipped", i + 1);
        }
    }
}

void IoHomecontrol::processInputKo(GroupObject &iKo)
{
    uint16_t lAsap = iKo.asap();

    // Global KO: Discovery trigger (KO#21)
    if (lAsap == IOHC_KoDiscovery)
    {
        if ((bool)iKo.value(DPT_Switch))
        {
            logDebugP("Discovery triggered via KNX");
            mController.startDiscovery();
            if(knx.configured())KoIOHC_DiscoveryActive.value(true, DPT_Switch);
        }
        return;
    }

    // Global KO: Network Scan trigger (KO#23)
    if (lAsap == IOHC_KoNetworkScan)
    {
        bool lStart = (bool)iKo.value(DPT_Switch);
        if (lStart)
        {
            logDebugP("Network scan started via KNX");
            mController.startNetworkScan();
        }
        else
        {
            logDebugP("Network scan stopped via KNX");
            mController.stopNetworkScan();
        }
        if(knx.configured())KoIOHC_NetworkScanActive.value(lStart, DPT_Switch);
        return;
    }

#ifdef NAC_KoBlockOffset
    const int8_t naiaChannel = NAC_KoCalcChannel(lAsap);
    if (naiaChannel >= 0 && naiaChannel < mNumChannels && mChannels[naiaChannel]) {
        mChannels[naiaChannel]->processNaiaControlInput((lAsap - NAC_KoBlockOffset) % NAC_KoBlockSize, iKo);
        return;
    }
#endif
#ifdef ALR_KoBlockOffset
    const int8_t allureChannel = ALR_KoCalcChannel(lAsap);
    if (allureChannel >= 0 && allureChannel < mNumChannels && mChannels[allureChannel]) {
        mChannels[allureChannel]->processAllureForecastInput((lAsap - ALR_KoBlockOffset) % ALR_KoBlockSize, iKo);
        return;
    }
#endif
#ifdef OWT_KoBlockOffset
    const int8_t tiltChannel = OWT_KoCalcChannel(lAsap);
    if (tiltChannel >= 0 && tiltChannel < mNumChannels && mChannels[tiltChannel])
    {
        if ((lAsap - OWT_KoBlockOffset) % OWT_KoBlockSize == OWT_KocSet)
            mChannels[tiltChannel]->processOneWayTiltInput(iKo);
        return;
    }
#endif
#ifdef FAV_KoBlockOffset
    const int8_t favoriteChannel=FAV_KoCalcChannel(lAsap);
    if(favoriteChannel>=0&&favoriteChannel<mNumChannels&&mChannels[favoriteChannel]) {
        mChannels[favoriteChannel]->processFavoriteInput((lAsap-FAV_KoBlockOffset)%FAV_KoBlockSize,iKo);return;
    }
#endif
#ifdef MAN_KoBlockOffset
    if(MAN_KoCalcChannel(lAsap)>=0)return;
#endif
#ifdef AUT_KoBlockOffset
    const int8_t automaticChannel=AUT_KoCalcChannel(lAsap);
    if(automaticChannel>=0&&automaticChannel<mNumChannels&&mChannels[automaticChannel]) {
        if((lAsap-AUT_KoBlockOffset)%AUT_KoBlockSize==AUT_KocPosition)mChannels[automaticChannel]->processAutomaticPosition(iKo);
        return;
    }
#endif
#ifdef LIM_KoBlockOffset
    if(LIM_KoCalcChannel(lAsap)>=0) {logDebugP("Limitation KO is output-only; input ignored");return;}
#endif
#ifdef HAW_KoBlockOffset
    const int8_t presenceChannel=HAW_KoCalcChannel(lAsap);
    if(presenceChannel>=0&&presenceChannel<mNumChannels&&mChannels[presenceChannel]){
        mChannels[presenceChannel]->processHomeAwayInputKo((lAsap-HAW_KoBlockOffset)%HAW_KoBlockSize,iKo);return;
    }
#endif
#ifdef HTG_KoBlockOffset
    const int8_t heatingChannel=HTG_KoCalcChannel(lAsap);
    if(heatingChannel>=0&&heatingChannel<mNumChannels&&mChannels[heatingChannel]){
        mChannels[heatingChannel]->processHeatingInputKo((lAsap-HTG_KoBlockOffset)%HTG_KoBlockSize,iKo);return;
    }
#endif
#ifdef PRF_KoBlockOffset
    const int8_t profileChannel = PRF_KoCalcChannel(lAsap);
    if (profileChannel >= 0 && profileChannel < mNumChannels) {
        updateCommissioningJob();
        if (!managementRequestsAllowed()) return;
        mChannels[profileChannel]->processProfileInputKo((lAsap-PRF_KoBlockOffset)%PRF_KoBlockSize,iKo);
        return;
    }
#endif
#ifdef MVS_KoBlockOffset
    const int8_t movementChannel = MVS_KoCalcChannel(lAsap);
    if (movementChannel >= 0 && movementChannel < mNumChannels) {
        mChannels[movementChannel]->processMovementModeInputKo(iKo);
        return;
    }
#endif
#ifdef PVX_KoBlockOffset
    const int8_t valueChannel=PVX_KoCalcChannel(lAsap);
    if(valueChannel>=0&&valueChannel<mNumChannels){
        updateCommissioningJob();if(!managementRequestsAllowed())return;
        mChannels[valueChannel]->processProductValueInputKo((lAsap-PVX_KoBlockOffset)%PVX_KoBlockSize,iKo);return;
    }
#endif
#ifdef PIC_KoBlockOffset
    const int8_t productChannel=PIC_KoCalcChannel(lAsap);
    if(productChannel>=0&&productChannel<mNumChannels) {
        updateCommissioningJob();
        if(mCommissioningJob.active()||mRadioDiagnostic.active||mMetadataRefreshActive)return;
        mChannels[productChannel]->processProductInputKo((lAsap-PIC_KoBlockOffset)%PIC_KoBlockSize,iKo);return;
    }
#endif
    // Per-channel KO dispatch using knxprod.h macros
    int8_t lChannelId = IOHC_KoCalcChannel(lAsap);
    if (lChannelId >= 0 && lChannelId < mNumChannels)
    {
        // Temporarily set _channelIndex for the macro (the macro uses it internally)
        // We compute the IO index manually instead
        uint8_t lIoIndex = (lAsap - IOHC_KoBlockOffset) % IOHC_KoBlockSize;
        mChannels[lChannelId]->processInputKo(lIoIndex, iKo);
    }
}

IoHomeNetworkStore::State IoHomecontrol::networkSnapshot() const
{
    auto state=mCommittedNetwork; // retain bindings above a reduced ETS channel count
    state.controller=mController.getOwnNodeId();std::memcpy(state.key,mController.getSystemKey(),16);
    for(uint8_t c=0;c<mNumChannels;c++) {
        auto &b=state.channels[c];b={};
        if(mChannels[c]&&!mChannels[c]->is1W()) {
            b.managed=true;b.node=mChannels[c]->getNodeId();std::memcpy(b.key,mChannels[c]->getEncryptionKey(),16);
        }
    }
    return state;
}

bool IoHomecontrol::commitNetwork(const IoHomeNetworkStore::State &state)
{
    if(!mNetworkStoreReady||mNetworkStoreFailed)return false;
    if(mNetworkHasCommit&&IoHomeNetworkStore::equal(state,mCommittedNetwork))return true;
    if(!mNetworkStore.commit(state)){mNetworkStoreFailed=true;logInfoP("2W identity persistence failed; TX blocked");return false;}
    mCommittedNetwork=state;mNetworkHasCommit=true;return true;
}

bool IoHomecontrol::twoWayPersistenceReady() const {
    return mNetworkStoreReady&&!mNetworkStoreFailed&&mNetworkHasCommit&&IoHomeNetworkStore::equal(networkSnapshot(),mCommittedNetwork);
}

bool IoHomecontrol::persistVerifiedControllerKey(const IoHomeControllerKeyImport &proof,uint32_t session)
{
    if(!twoWayPersistenceReady()||mController.twoWayIdentityCollision())return false;
    IoHomeNetworkStore::State next;
    if(!proof.prepareCommit(networkSnapshot(),next,session,millis()))return false;
    return commitNetwork(next); // RAM key assignment is deliberately after this succeeds.
}

bool IoHomecontrol::prepareTwoWayPersistence(){
    const auto snapshot=networkSnapshot();
    if(mDiagnosticScan||mDiagnosticVerifyNode)return mNetworkStoreReady&&!mNetworkStoreFailed&&mNetworkHasCommit&&IoHomeNetworkStore::equal(snapshot,mCommittedNetwork);
    return commitNetwork(snapshot);
}

bool IoHomecontrol::persistTwoWayAssignment(uint8_t channel,uint32_t node,const uint8_t *key,const IoHomeProtocolIdentity &identity)
{
    if(channel>=mNumChannels||!mChannels[channel]||!key||!node)return false;
    if(!mAssignmentReceipts.prepare(channel,node,key,identity)) {
        mCommissioningJob.error=IoHomeCommissioningJob::Error::Persistence;
        return false;
    }
    return persistTwoWayBinding(channel,node,key);
}

bool IoHomecontrol::persistTwoWayBinding(uint8_t channel,uint32_t node,const uint8_t *key)
{
    if(channel>=mNumChannels||!key)return false;
    auto state=networkSnapshot();auto &b=state.channels[channel];b.managed=true;b.node=node;std::memcpy(b.key,key,16);
    return commitNetwork(state);
}

void IoHomecontrol::restoreNetwork()
{
    IoHomeNetworkStore::State restored;
    const auto result=mNetworkStore.load(restored);
    if(result==IoHomeNetworkStore::Result::Corrupt||result==IoHomeNetworkStore::Result::Unavailable)
    {mNetworkStoreFailed=true;logInfoP("2W identity store unavailable/corrupt; TX blocked");return;}
    mNetworkStoreReady=true;
    if(result!=IoHomeNetworkStore::Result::Found)return; // legacy migration before first TX
    mCommittedNetwork=restored;mNetworkHasCommit=true;
    mController.setOwnNodeId(restored.controller);mController.setSystemKey(restored.key);
    for(uint8_t c=0;c<mNumChannels;c++) {
        auto *ch=mChannels[c];const auto &b=restored.channels[c];
        if(!ch||ch->is1W()||!b.managed)continue;
        if(ch->getNodeId()!=b.node||std::memcmp(ch->getEncryptionKey(),b.key,16)) {
            ch->setNodeId(b.node);ch->setEncryptionKey(b.key);ch->clearLearnedLowPower2W();
            // Do not retain semantic evidence for a replaced identity.
            ch->clearProtocolIdentity();ch->clearProductIdentityEvidence();
        }
    }
}

void IoHomecontrol::restoreAssignmentReceipts()
{
    for(uint8_t i=0;i<mNumChannels;i++)
    {
        IoHomeAssignmentReceipt::Value receipt;
        if(mAssignmentReceipts.load(i,receipt)!=IoHomeAssignmentReceipt::Result::Found) continue;
        auto *ch=mChannels[i]; if(!ch || ch->is1W()) continue;
        if(!mNetworkStoreReady||mNetworkStoreFailed||!mNetworkHasCommit)continue;
        if(mNetworkHasCommit && (!mCommittedNetwork.channels[i].managed ||
            mCommittedNetwork.channels[i].node!=receipt.node ||
            std::memcmp(mCommittedNetwork.channels[i].key,receipt.key,16))) continue;
        if(ch->getNodeId()!=0 && ch->getNodeId()!=receipt.node)
        { logInfoP("Assignment recovery conflict channel=%u; no overwrite",i+1);continue; }
        if(ch->getNodeId()==receipt.node && std::memcmp(ch->getEncryptionKey(),receipt.key,16))
        { logInfoP("Assignment recovery key conflict channel=%u; no overwrite",i+1);continue; }
        if(ch->getNodeId()==receipt.node && ch->hasProtocolIdentity()) continue; // retain richer restored metadata
        ch->setNodeId(receipt.node); ch->setEncryptionKey(receipt.key);
        IoHomeProtocolIdentity identity; identity.valid=receipt.metadataValid;
        identity.fullMetadata=false;identity.ioAddress=receipt.node; // receipt is only a partial metadata snapshot
        identity.profile=receipt.profile;identity.subProfile=receipt.subProfile;identity.manufacturerId=receipt.manufacturer;
        identity.powerSaveModeRaw=receipt.power;
        identity.powerSaveMode=receipt.power==IOHC_POWER_SAVE_ALWAYS_ALIVE?IoHomePowerMode::AlwaysAlive:
            receipt.power==IOHC_POWER_SAVE_LOW_POWER?IoHomePowerMode::LowPower:IoHomePowerMode::Unknown;
        ch->onProtocolIdentity(receipt.node,identity);
    }
}

void IoHomecontrol::serviceMetadataSnapshots()
{
    if(!managementRequestsAllowed()||!mController.idleForManagedOperation()||!mNetworkHasCommit||mNetworkStoreFailed)return;
    for(uint8_t c=0;c<mNumChannels;c++) {
        const auto *ch=mChannels[c];const auto &binding=mCommittedNetwork.channels[c];
        if(!ch||ch->is1W()||!ch->isPaired()||!binding.managed||binding.node!=ch->getNodeId()||std::memcmp(binding.key,ch->getEncryptionKey(),16)||!ch->getProtocolIdentity().valid||mMetadataStoreFailed[c])continue;
        IoHomeMetadataStore::Snapshot snapshot;snapshot.node=ch->getNodeId();std::memcpy(snapshot.key,ch->getEncryptionKey(),16);snapshot.identity=ch->getProtocolIdentity();snapshot.evidence=ch->getProductIdentityEvidence();
        uint8_t bytes[IoHomeMetadataStore::PayloadSize]{};
        if(!mMetadataStores[c].representation(snapshot,bytes)){mMetadataStoreFailed[c]=true;return;}
        if(mStoredMetadataValid[c]&&!std::memcmp(bytes,mStoredMetadataBytes[c],sizeof(bytes)))continue;
        if(mMetadataStores[c].save(snapshot)){std::memcpy(mStoredMetadataBytes[c],bytes,sizeof(bytes));mStoredMetadataValid[c]=true;}else mMetadataStoreFailed[c]=true;
        return; // bounded one record per idle loop, never a sixteen-record burst
    }
}
void IoHomecontrol::restoreMetadataSnapshots()
{
    if(!mNetworkHasCommit||mNetworkStoreFailed)return;
    for(uint8_t c=0;c<mNumChannels;c++) {
        auto *ch=mChannels[c];const auto &binding=mCommittedNetwork.channels[c];
        if(!ch||ch->is1W()||!binding.managed||binding.node!=ch->getNodeId()||std::memcmp(binding.key,ch->getEncryptionKey(),16))continue;
        IoHomeMetadataStore::Snapshot snapshot;
        if(mMetadataStores[c].load(binding.node,binding.key,snapshot)) {
            const auto &existing=ch->getProtocolIdentity();
            // Separate legacy flash and journal commits have no shared ordering.
            // Never replace conflicting or fuller legacy metadata during restore.
            if(existing.valid&&(existing.profile!=snapshot.identity.profile||existing.subProfile!=snapshot.identity.subProfile||existing.manufacturerId!=snapshot.identity.manufacturerId)) {mMetadataStoreFailed[c]=true;continue;}
            if(!existing.fullMetadata)ch->onProtocolIdentity(binding.node,snapshot.identity);
            if(!ch->getProductIdentityEvidence().generalInfo2Len)ch->restoreProductIdentityEvidence(snapshot.evidence);
            mStoredMetadataValid[c]=mMetadataStores[c].representation(snapshot,mStoredMetadataBytes[c]);
        }
    }
}

void IoHomecontrol::recordCommissioningOutcome()
{
    if(mHistoryFailed||!mCommissioningJob.generation||mCommissioningJob.active()||mCommissioningJob.stage==IoHomeCommissioningJob::Stage::Idle||mHistoryRecordedGeneration==mCommissioningJob.generation)return;
    IoHomeCommissioningHistory::Entry e;e.boot=mCommissioningBootId;e.generation=mCommissioningJob.generation;e.node=mCommissioningJob.node;
    e.owner=uint8_t(mCommissioningJob.owner);e.stage=uint8_t(mCommissioningJob.stage);e.error=uint8_t(mCommissioningJob.error);e.channel=mCommissioningJob.channel;
    if(mCommissioningHistory.append(e))mHistoryRecordedGeneration=e.generation;else mHistoryFailed=true;
}

bool IoHomecontrol::commissioningCanStart()
{
    updateCommissioningJob();
    return mCommissioningJob.canBegin()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive&&mController.idleForManagedOperation();
}

void IoHomecontrol::updateCommissioningJob()
{
    using O=IoHomeCommissioningJob::Owner; using S=IoHomeCommissioningJob::Stage;
    // Observe console-started work too; the controller remains the RF owner.
    if (!mCommissioningJob.active()) {
        if (isPairingState(mController.state()))
            mCommissioningJob.begin(O::Pairing,mController.pairingTelemetry().channel,millis(),120000);
        else if (mKeyImportPhase==KeyImportPhase::Extracting || mKeyImportPhase==KeyImportPhase::Verifying || mKeyImportPhase==KeyImportPhase::Scanning)
            mCommissioningJob.begin(O::Import,0xFF,millis(),360000);
    }
    if(mCommissioningJob.expired(millis())) {
        mController.cancelPairing();mController.stopKeyExtraction();mController.stopOneWayKeyReceive();resetKeyImportWorkflow();
        mCommissioningJob.stage=S::Failed;mCommissioningJob.error=IoHomeCommissioningJob::Error::Deadline;
    }
    if (mCommissioningJob.owner==O::Import && mCommissioningJob.active())
    {
        switch(mKeyImportPhase) {
        case KeyImportPhase::Extracting: mCommissioningJob.stage=S::Preparing; break;
        case KeyImportPhase::Verifying: mCommissioningJob.stage=S::Verifying; break;
        case KeyImportPhase::Scanning: mCommissioningJob.stage=S::Discovering; break;
        case KeyImportPhase::Complete: mCommissioningJob.stage=S::CandidateReady;mCommissioningJob.freeze(); break;
        case KeyImportPhase::Failed: case KeyImportPhase::Timeout: mCommissioningJob.stage=S::Failed; break;
        case KeyImportPhase::Idle: mCommissioningJob.stage=S::Done; break;
        }
    }
    if (mCommissioningJob.owner==O::Pairing && mCommissioningJob.active())
    {
        mCommissioningJob.node=mController.pairingTelemetry().peerNodeId;
        const auto state=mController.state();
        const auto outcome=mController.pairingTelemetry().outcome;
        if (outcome==IoHomeController::PairingOutcome::Cancelled) mCommissioningJob.stage=S::Cancelled;
        else if(outcome==IoHomeController::PairingOutcome::AtlanticPullSuggested)mCommissioningJob.stage=S::Unconfirmed;
        else if (outcome==IoHomeController::PairingOutcome::NoResponse ||
                 outcome==IoHomeController::PairingOutcome::InvalidResponse ||
                 outcome==IoHomeController::PairingOutcome::KeyExchangeFailure ||
                 outcome==IoHomeController::PairingOutcome::ConfigurationFailure ||
                 state==ControllerState::PairFailed) mCommissioningJob.stage=S::Failed;
        else if (state==ControllerState::PairComplete || state==ControllerState::Idle)
            mCommissioningJob.stage=mCommissioningJob.channel<mNumChannels && mChannels[mCommissioningJob.channel]->is1W() ? S::Unconfirmed:S::Done;
        else if (state==ControllerState::PairSendDiscovery || state==ControllerState::PairWaitDiscoveryResponse)
            mCommissioningJob.stage=S::Discovering;
        else mCommissioningJob.stage=S::Verifying;
    }
    if(mCommissioningJob.active()&&mCommissioningJob.owner==O::KeyCapture) {
        if(mController.keyExtractResult().valid) {mCommissioningJob.node=mController.keyExtractResult().nodeId;mCommissioningJob.stage=mController.isKeyExtractionActive()?S::Verifying:S::Done;}
        else if(mController.keyExtractStatus()==IoHomeController::KeyExtractStatus::Timeout)mCommissioningJob.stage=S::Failed;
        else if(!mController.isKeyExtractionActive())mCommissioningJob.stage=S::Cancelled;
    }
    if(mCommissioningJob.active()&&mCommissioningJob.owner==O::OneWayClone) {
        const auto status=mController.oneWayKeyReceiveStatus();
        if(status==IoHomeController::OneWayKeyReceiveStatus::Captured||status==IoHomeController::OneWayKeyReceiveStatus::CapturedTrailerMacVerified||status==IoHomeController::OneWayKeyReceiveStatus::SharedProfile) {
            mCommissioningJob.node=mController.oneWayKeyReceiveCapturedNode();mCommissioningJob.stage=S::Done;
        } else if(status==IoHomeController::OneWayKeyReceiveStatus::Timeout||status==IoHomeController::OneWayKeyReceiveStatus::TrailerMacInvalid)mCommissioningJob.stage=S::Failed;
        else if(status==IoHomeController::OneWayKeyReceiveStatus::Idle)mCommissioningJob.stage=S::Cancelled;
    }
    if(mCommissioningJob.stage==S::Done&&mCommissioningJob.node)mCommissioningJob.freeze();
    if(mCommissioningJob.stage==S::Failed&&mCommissioningJob.error==IoHomeCommissioningJob::Error::None)
        mCommissioningJob.error=mNetworkStoreFailed?IoHomeCommissioningJob::Error::Persistence:IoHomeCommissioningJob::Error::PeerOrTransport;
}

bool IoHomecontrol::processFunctionProperty(uint8_t objectIndex, uint8_t propertyId,
                                            uint8_t length, uint8_t *data,
                                            uint8_t *resultData, uint8_t &resultLength)
{
    // io-homecontrol function properties: objectIndex=160, propertyId=10
    if (objectIndex != kFunctionPropertyObjectIndex || propertyId != kFunctionPropertyId || length < 1)
        return false;

    updateCommissioningJob();
    uint8_t lCmd = data[0];
    if ((lCmd==0x10 || lCmd==0x16 || lCmd==0x17) && !commissioningCanStart())
    { resultData[0]=4; resultLength=1; return true; }
    switch (lCmd)
    {
    case 0x42: // Key-free last directed-verification evidence
    {
        if(length!=1)break;const auto &v=mController.verificationEvidence();
        resultData[0]=0;resultData[1]=1;resultData[2]=uint8_t(v.result);resultData[3]=v.flags;
        for(uint8_t i=0;i<3;i++)resultData[4+i]=v.node>>(16-8*i);
        resultData[7]=v.peerNoReply();
        const uint32_t values[]={uint32_t(v.transaction),v.frequency,v.chargedMs,v.usedMs};
        for(uint8_t n=0;n<4;n++)for(uint8_t i=0;i<4;i++)resultData[8+n*4+i]=values[n]>>(24-8*i);
        resultData[24]=v.mode;resultLength=25;return true;
    }
    case 0x41: // Volatile ETS readback report; no assignment, persistence or RF side effect
    {
        if(length!=8||data[1]>=mNumChannels||data[5]>1||data[7]!=0)break;
        const uint32_t node=uint32_t(data[2])<<16|uint32_t(data[3])<<8|data[4];
        const auto *channel=mChannels[data[1]];
        if(!channel||channel->is1W()||!channel->isPaired()||channel->getNodeId()!=node)
        {resultData[0]=4;resultLength=1;return true;}
        if(auto *p=mDiscoveryEvidence.touch(node,millis())){p->etsActive=data[5]+1;p->channel=data[1]+1;}
        logInfoP("IOHC_ETS session=%lu api=41 node=%06X fw_channel=%u Active_readback=%u DeviceType_readback=%u ProtocolMode_readback=%u source=ETS_project_report download=unknown",(unsigned long)mDiscoveryEvidence.session,node,data[1]+1,data[5],data[6],data[7]);
        resultData[0]=0;resultLength=1;return true;
    }
    case 0x40: // Explicit Atlantic product workflow: start / inspect / assign
    {
        if(length<3||data[2]>=mNumChannels)break;
        const uint8_t action=data[1],channel=data[2];
        resultData[0]=2;resultLength=1;
        if(action==0 && length==3){
            if(!commissioningCanStart()){resultData[0]=4;return true;}
            const uint32_t peer=mController.atlanticPullOffered(channel)?mController.atlanticPullOffer().node:0;
            resultData[0]=mController.startAtlanticPairing(channel,peer)?0:2;return true;
        }
        const auto &status=mController.atlanticStatus();
        if(action==1 && length==3){
            resultData[0]=0;resultData[1]=1;resultData[2]=uint8_t(status.stage);resultData[3]=status.channel;
            for(uint8_t i=0;i<4;++i)resultData[4+i]=status.session>>(24-8*i);
            for(uint8_t i=0;i<3;++i){resultData[8+i]=status.pairingNode>>(16-8*i);resultData[11+i]=status.heaterNode>>(16-8*i);}
            resultData[14]=status.rollcallAttempts;resultData[15]=status.proofAttempts;resultLength=16;return true;
        }
        if(action==2 && length==10){
            const uint32_t session=uint32_t(data[3])<<24|uint32_t(data[4])<<16|uint32_t(data[5])<<8|data[6];
            const uint32_t heater=uint32_t(data[7])<<16|uint32_t(data[8])<<8|data[9];
            resultData[0]=heater==status.heaterNode && mController.assignAtlanticHeater(channel,session)?0:2;
            return true;
        }
        return true;
    }
    case 0x10: // Start pairing
    {
        if (length < 2)
            break;
        uint8_t lChannel = data[1];
        if (lChannel < mNumChannels)
        {
            uint32_t lNodeId = 0;
            if (length >= 5)
            {
                lNodeId = ((uint32_t)data[2] << 16) |
                          ((uint32_t)data[3] << 8) |
                          (uint32_t)data[4];
            }
            const bool lExplicitOneWayRequest = lNodeId != 0;

            Pairing1WMode lOneWayMode = Pairing1WMode::RemoveAdd;
            if (length >= 6)
            {
                switch (data[5])
                {
                case 0x01:
                    lOneWayMode = Pairing1WMode::AnnounceOnly;
                    break;
                case 0x02:
                    lOneWayMode = Pairing1WMode::AddOnly;
                    break;
                case 0x03:
                    lOneWayMode = Pairing1WMode::Remove;
                    break;
                case 0x04:
                    lOneWayMode = Pairing1WMode::RemoveAdd;
                    break;
                case 0x00:
                default:
                    lOneWayMode = Pairing1WMode::RemoveAdd;
                    break;
                }
            }

            logInfoP("ETS: start pairing request ch=%d len=%u runtime=%s target=0x%06X mode=%s",
                     lChannel + 1,
                     static_cast<unsigned>(length),
                     mChannels[lChannel]->is1W() ? "1W" : "2W",
                     lNodeId & 0x00FFFFFF,
                     mChannels[lChannel]->is1W() ? IoHomeController::pairing1WModeName(lOneWayMode) : "2w");
            if (lExplicitOneWayRequest && !mChannels[lChannel]->is1W())
            {
                logInfoP("ETS: explicit 1W target supplied for channel %d while runtime protocol is 2W; forcing 1W for this channel",
                         lChannel + 1);
                mChannels[lChannel]->setIs1W(true);
                mChannels[lChannel]->setConfigured1WTargetNodeId(lNodeId);
                openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
            }

            bool lStarted = mChannels[lChannel]->is1W()
                                ? mController.startPairing1W(lChannel, lNodeId, lOneWayMode)
                                : mController.startPairing(lChannel, lNodeId);
            resultData[0] = lStarted ? 0x00 : 0x02;
            if (!lStarted)
            {
                switch (mController.lastPairStartStatus())
                {
                case IoHomeController::PairStartStatus::Busy:
                    resultData[0] = 0x04;
                    logInfoP("ETS: pairing blocked for channel %d, controller state=%s", lChannel + 1,
                             IoHomeController::stateName(mController.lastPairStartBlockedState()));
                    break;
                default:
                    logInfoP("ETS: pairing FAILED for channel %d", lChannel + 1);
                    break;
                }
            }

            if (lStarted)
            {
                mCommissioningJob.begin(IoHomeCommissioningJob::Owner::Pairing,lChannel,millis(),120000);
                if (mChannels[lChannel]->is1W())
                    logInfoP("ETS: 1W pairing started for channel %d mode=%s",
                             lChannel + 1, IoHomeController::pairing1WModeName(lOneWayMode));
                else
                    logInfoP("ETS: pairing started for channel %d", lChannel + 1);
            }

            resultLength = 1;
            return true;
        }
        break;
    }
    case 0x11: // Cancel pairing
    {
        mController.cancelPairing();
        logInfoP("ETS: pairing cancelled");
        resultData[0] = 0x00;
        resultLength = 1;
        return true;
    }
    case 0x12: // Query pairing status
    {
        if (length < 2)
            break;
        uint8_t lChannel = data[1];
        if (lChannel < mNumChannels)
        {
            resultData[0] = mChannels[lChannel]->isOperational() ? 0x01 : 0x00;
            uint32_t lNodeId = mChannels[lChannel]->getNodeId();
            resultData[1] = (lNodeId >> 16) & 0xFF;
            resultData[2] = (lNodeId >> 8) & 0xFF;
            resultData[3] = lNodeId & 0xFF;
            resultData[4] = static_cast<uint8_t>(mController.state());
            resultData[5] = static_cast<uint8_t>(mController.lastPairStartStatus());
            IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(mChannels[lChannel]);
            const uint8_t lProfileIndex = oneWayProfileIndex(lProfile);
            const uint32_t lProfileNodeId = lProfile ? lProfile->getOneWayControllerNodeId() : 0;
            const uint16_t lSequence = lProfile ? lProfile->getSequence1W() : 0;
            resultData[6] = lProfileIndex == 0xFF ? 0 : static_cast<uint8_t>(lProfileIndex + 1);
            resultData[7] = (lProfileNodeId >> 16) & 0xFF;
            resultData[8] = (lProfileNodeId >> 8) & 0xFF;
            resultData[9] = lProfileNodeId & 0xFF;
            resultData[10] = lProfile ? lProfile->getOneWayControllerManufacturer() : 0;
            resultData[11] = (lSequence >> 8) & 0xFF;
            resultData[12] = lSequence & 0xFF;
            resultData[13] = mChannels[lChannel]->getConfigured1WBroadcastType();
            resultData[14] = static_cast<uint8_t>(mController.lastPairing1WMode());
            // Optional versioned, read-only advice tail; old clients keep the original 15 bytes.
            resultData[15]=1;resultData[16]=mController.atlanticPullOffered(lChannel)?1:0;
            const uint32_t offerNode=resultData[16]?mController.atlanticPullOffer().node:0;
            resultData[17]=offerNode>>16;resultData[18]=offerNode>>8;resultData[19]=offerNode;
            resultLength = 20;
            return true;
        }
        break;
    }
    case 0x2C: // Read-only object transport summary
    {
        if(length!=1)break;
        const auto &read=mController.objectRead();const auto token=mController.objectReadToken();
        resultData[0]=0;resultData[1]=1;resultData[2]=static_cast<uint8_t>(read.stage());resultData[3]=mController.objectReadChannel();
        for(uint8_t i=0;i<4;i++)resultData[4+i]=token>>(24-8*i);
        for(uint8_t i=0;i<3;i++)resultData[8+i]=mController.objectReadPeer()>>(16-8*i);
        resultData[11]=read.disposition();resultData[12]=read.negotiated()>>8;resultData[13]=read.negotiated();
        resultData[14]=read.transferred()>>8;resultData[15]=read.transferred();resultData[16]=mController.objectReadIdentityValid();
        resultData[17]=read.stage()==IoHomeObjectTransfer::Stage::Done&&resultData[16]?2:0; // raw correlated bytes, no semantic/authentication claim
        for(uint8_t i=0;i<4;i++)resultData[18+i]=mCommissioningBootId>>(24-8*i);
        resultLength=22;return true;
    }
    case 0x2D: // Completed metadata read slice; token BE32, offset BE16, count 1..16
    {
        if(length!=12||!data[11]||data[11]>16)break;
        const uint32_t boot=uint32_t(data[1])<<24|uint32_t(data[2])<<16|uint32_t(data[3])<<8|data[4];
        const uint32_t token=uint32_t(data[5])<<24|uint32_t(data[6])<<16|uint32_t(data[7])<<8|data[8];
        const uint16_t offset=uint16_t(data[9])<<8|data[10];const auto &read=mController.objectRead();const auto *opening=read.openingData();
        if(opening[1]==2&&opening[3]==0xA6&&opening[4]==7){resultData[0]=1;resultLength=1;return true;} // A607 contains keys; battery console redacts PID 3

        if(boot!=mCommissioningBootId||!token||token!=mController.objectReadToken()||read.stage()!=IoHomeObjectTransfer::Stage::Done||!mController.objectReadIdentityValid()||offset>read.transferred())
        {resultData[0]=4;resultLength=1;return true;}
        const uint8_t count=read.transferred()-offset<data[11]?read.transferred()-offset:data[11];
        resultData[0]=0;resultData[1]=1;std::memcpy(resultData+2,data+5,6);resultData[8]=count;resultData[9]=2;
        std::memcpy(resultData+10,read.data()+offset,count);resultLength=10+count;return true;
    }
    case 0x2B: // Read-only sensor-information observation; raw response, never subscription request
    {
        if(length!=2||data[1]>=mNumChannels)break;
        const auto *sample=mController.sensorInformationSample(data[1]);
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];resultData[3]=sample->valid;
        const uint32_t age=sample->valid?uint32_t(millis()-sample->receivedMs):0;
        for(uint8_t i=0;i<4;i++)resultData[4+i]=age>>(24-8*i);
        std::memcpy(resultData+8,sample->raw,17);resultData[25]=sample->valid?2:0; // correlated, not authenticated
        resultLength=26;return true;
    }
    case 0x29: // Correlated priority sample; no authenticated-state claim
    {
        if(length!=3||data[1]>=mNumChannels||data[2]>7)break;
        const auto *sample=mController.prioritySample(data[1],data[2]);
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];
        for(uint8_t i=0;i<3;i++)resultData[4+i]=sample->node>>(16-8*i);
        resultData[7]=sample->state.rawTime;resultData[8]=sample->state.originator;resultData[9]=sample->state.uninterpretedByte0;
        resultData[10]=sample->valid&&sample->node==mChannels[data[1]]->getNodeId()
            ? static_cast<uint8_t>(sample->state.lock==IoHomePriorityLock::Locked ? 1 :
                                   sample->state.lock==IoHomePriorityLock::Free ? 2 : 0)
            : 0;
        for(uint8_t i=0;i<4;i++)resultData[11+i]=uint32_t(millis()-sample->receivedMs)>>(24-8*i);
        resultLength=15;return true;
    }
    case 0x2A: // Correlated sensor status with raw scaling, physical unit unknown
    {
        if(length!=2||data[1]>=mNumChannels)break;
        const auto *sample=mController.sensorSample(data[1]);
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];
        for(uint8_t i=0;i<3;i++)resultData[3+i]=sample->node>>(16-8*i);
        resultData[6]=sample->state.status;resultData[7]=sample->state.scaleCode;
        resultData[8]=sample->state.raw>>8;resultData[9]=sample->state.raw;
        resultData[10]=sample->state.uninterpretedByte0;resultData[11]=sample->state.uninterpretedByte2;
        resultData[12]=sample->valid&&sample->node==mChannels[data[1]]->getNodeId();
        for(uint8_t i=0;i<4;i++)resultData[13+i]=uint32_t(millis()-sample->receivedMs)>>(24-8*i);
        resultLength=17;return true;
    }
    case 0x2F: // Read-only persistence evidence; never returns keys or repairs storage
    {
        if(length!=2||data[1]>=mNumChannels)break;
        const auto *channel=mChannels[data[1]];const auto &binding=mCommittedNetwork.channels[data[1]];
        const bool globalLive=mNetworkHasCommit&&mCommittedNetwork.controller==mController.getOwnNodeId()&&
            !std::memcmp(mCommittedNetwork.key,mController.getSystemKey(),16);
        const bool bindingLive=mNetworkHasCommit&&binding.managed&&!channel->is1W()&&binding.node==channel->getNodeId()&&
            !std::memcmp(binding.key,channel->getEncryptionKey(),16);
        IoHomeAssignmentReceipt::Value receipt;const auto stored=mAssignmentReceipts.load(data[1],receipt);
        const bool receiptLive=stored==IoHomeAssignmentReceipt::Result::Found&&bindingLive&&receipt.node==binding.node&&
            !std::memcmp(receipt.key,binding.key,16);
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];
        resultData[3]=(mNetworkStoreReady?1:0)|(mNetworkStoreFailed?2:0)|(mNetworkHasCommit?4:0)|(globalLive?8:0)|
            (binding.managed?16:0)|(bindingLive?32:0)|(channel->is1W()?64:0)|(channel->isOperational()?128:0);
        for(uint8_t i=0;i<3;i++){resultData[4+i]=mController.getOwnNodeId()>>(16-8*i);resultData[7+i]=channel->getNodeId()>>(16-8*i);}
        resultData[10]=static_cast<uint8_t>(stored);resultData[11]=receiptLive;
        for(uint8_t i=0;i<4;i++){resultData[12+i]=receipt.generation>>(24-8*i);resultData[16+i]=mCommissioningBootId>>(24-8*i);}
        resultData[20]=static_cast<uint8_t>(mController.oneWayRecovery());resultLength=21;return true;
    }
    case 0x30: // Default min/max or current-via-alias GET; distinct from RF command30
    {
        if(length!=6||data[1]>=mNumChannels||(data[2]!=6&&data[2]!=7&&data[2]!=9))break;
        const uint32_t node=uint32_t(data[3])<<16|uint32_t(data[4])<<8|data[5];
        if(!node||mChannels[data[1]]->getNodeId()!=node)break;
        updateCommissioningJob();
        const bool idle=!mCommissioningJob.active()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive;
        resultData[0]=idle&&mController.requestMpFpContext(mChannels[data[1]],data[2])?0:1;
        resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];resultLength=4;return true;
    }
    case 0x2E: // Explicit individual MP/FP GET; no writes or legacy KO publication
    {
        if(length!=6||data[1]>=mNumChannels||data[2]>16)break;
        const uint32_t expectedNode=uint32_t(data[3])<<16|uint32_t(data[4])<<8|data[5];
        if(!expectedNode||mChannels[data[1]]->getNodeId()!=expectedNode)break;
        updateCommissioningJob();
        const bool idle=!mCommissioningJob.active()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive;
        resultData[0]=idle&&mController.requestMpFpRead(mChannels[data[1]],data[2])?0:1;
        resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];resultLength=4;return true;
    }
    case 0x3E: // Manual raw FP9-FP16 read: channel, bitmap, expected node BE24
    {
        if(length!=6||data[1]>=mNumChannels)break;
        auto *ch=mChannels[data[1]];
        const uint32_t node=uint32_t(data[3])<<16|uint32_t(data[4])<<8|data[5];
        if(!node||ch->getNodeId()!=node)break;
        updateCommissioningJob();
        const bool idle=managementRequestsAllowed()&&!mCommissioningJob.active()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive;
        resultData[0]=idle&&mController.requestStatusFpHighRead(ch,data[2])?0:1;
        resultLength=1;return true;
    }
    case 0x3C: // Explicit host policy, volatile; cadence is chosen, not firmware parity
    {
        if(length!=4||data[1]>2)break;updateCommissioningJob();
        const bool ok=managementRequestsAllowed()&&mController.idleForManagedOperation()&&mController.hostRadioPolicy().configure(IoHomeRadioPolicy::Tx(data[1]),uint16_t(data[2])<<8|data[3]);
        resultData[0]=ok?0:1;resultLength=1;return true;
    }
    case 0x3D: // Disturbance and per-operation forced/bypassed TX counts
    {
        if(length!=2)break;const auto &policy=mController.hostRadioPolicy();resultData[0]=0;resultData[1]=1;resultData[2]=uint8_t(policy.tx());
        resultData[3]=policy.cadenceMs()>>8;resultData[4]=policy.cadenceMs();
        for(uint8_t i=0;i<3;i++)resultData[5+i]=policy.counter(i);resultData[8]=policy.aggregate();resultData[9]=data[1];resultData[10]=policy.forcedCount(data[1]);
        for(uint8_t i=0;i<4;i++){resultData[11+i]=policy.forcedTotal()>>(24-i*8);resultData[15+i]=policy.aggregateReports()>>(24-i*8);}
        resultLength=19;return true;
    }
    case 0x3B: // Optional receive activity edge evidence, never calibrated timing
    {
        if(length!=1)break;
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
        const auto &e=mController.radio().lastReceiveEvidence();
#else
        // Other drivers do not capture this evidence. Keep the response layout
        // with all validity flags clear instead of fabricating observations.
        const RadioReceiveEvidence e{};
#endif
        resultData[0]=0;resultData[1]=1;resultData[2]=(e.timestampValid?1:0)|(e.preambleTimestampValid?2:0)|(e.syncTimestampValid?4:0);resultData[3]=e.activityTimestampSource;
        for(uint8_t i=0;i<4;i++){resultData[4+i]=e.frequencyHz>>(24-i*8);resultData[8+i]=e.readTimestampUs>>(24-i*8);resultData[12+i]=e.preambleTimestampUs>>(24-i*8);resultData[16+i]=e.syncTimestampUs>>(24-i*8);}
        resultData[20]=0;resultData[21]=e.admissible();resultLength=22;return true;
    }
    case 0x3A: // Explicit codec diagnostic; supplied bounds are never learned identity
    {
        if(length!=12||data[1]>=mNumChannels||!data[2]||data[2]>14||data[3]>16||data[4]>1)break;
        const uint32_t node=uint32_t(data[9])<<16|uint32_t(data[10])<<8|data[11];auto *ch=mChannels[data[1]];
        if(!node||ch->getNodeId()!=node||ch->is1W())break;
        IoHomeTemperatureContext context;context.hasBounds=data[4];context.minimumCentikelvin=uint16_t(data[5])<<8|data[6];context.maximumCentikelvin=uint16_t(data[7])<<8|data[8];
        const auto value=ioHomeDecodeSelectedProductValue(ch->productRuntime(),IoHomeDiagnosticProduct(data[2]),data[3],millis(),context);
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];resultData[4]=data[3];resultData[5]=value.present;resultData[6]=value.fresh;resultData[7]=value.known;
        resultData[8]=value.raw>>8;resultData[9]=value.raw;resultData[10]=uint8_t(value.trust);resultData[11]=uint8_t(value.unit);
        const int32_t scaled=value.known?int32_t(std::round(value.value*1000)):0;
        // Generation is BE16 diagnostic low bits only; full generation remains API28.
        resultData[12]=value.generation>>8;resultData[13]=value.generation;
        for(uint8_t i=0;i<4;i++){resultData[14+i]=value.ageMs>>(24-i*8);resultData[18+i]=uint32_t(scaled)>>(24-i*8);}
        resultLength=22;return true;
    }
    case 0x39: // SX1276 idle RX recovery counters; never resumes a transaction
    {
        if(length!=1)break;resultData[0]=0;resultData[1]=1;
#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
        resultData[2]=1;resultData[3]=mController.radio().recoveryAttempts();resultData[4]=mController.radio().recoveryExhausted();
#else
        resultData[2]=0;resultData[3]=0;resultData[4]=0;
#endif
        resultLength=5;return true;
    }
    case 0x37: // Allowlisted object read; provider/key/offset/span/node, all bounded
    {
        if(length!=12||data[1]>=mNumChannels)break;
        auto *ch=mChannels[data[1]];const uint32_t node=uint32_t(data[9])<<16|uint32_t(data[10])<<8|data[11];
        if(!node||ch->getNodeId()!=node)break;
        updateCommissioningJob();const bool idle=managementRequestsAllowed()&&!mCommissioningJob.active()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive;
        resultData[0]=idle&&mController.requestObjectRead(ch,data[2],uint16_t(data[3])<<8|data[4],uint16_t(data[5])<<8|data[6],uint16_t(data[7])<<8|data[8])?0:1;
        resultData[1]=1;resultData[2]=data[1];resultLength=3;return true;
    }
    case 0x38: // Boot/token-bound object cancellation
    {
        if(length!=9)break;
        const uint32_t boot=uint32_t(data[1])<<24|uint32_t(data[2])<<16|uint32_t(data[3])<<8|data[4];
        const uint32_t token=uint32_t(data[5])<<24|uint32_t(data[6])<<16|uint32_t(data[7])<<8|data[8];
        resultData[0]=boot==mCommissioningBootId&&token&&mController.cancelObjectRead(token)?0:1;resultLength=1;return true;
    }
    case 0x36: // Explicit priority/status request; read-only device operation
    {
        if(length!=7||data[1]>=mNumChannels||data[3]>7)break;
        auto *ch=mChannels[data[1]];const uint32_t node=uint32_t(data[4])<<16|uint32_t(data[5])<<8|data[6];
        if(!node||ch->getNodeId()!=node)break;
        updateCommissioningJob();bool ok=false;
        if(managementRequestsAllowed()&&!mCommissioningJob.active()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive){
            if(data[2]==1)ok=mController.requestPriority(ch,data[3]);
            else if(data[2]==2)ok=mController.requestSensorStatus(ch);
        }
        resultData[0]=ok?0:1;resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];resultLength=4;return true;
    }
    case 0x35: // Explicit sensor management; identity bound, no persisted poll replay
    {
        if(length<6||data[1]>=mNumChannels)break;
        auto *ch=mChannels[data[1]];const uint32_t node=uint32_t(data[3])<<16|uint32_t(data[4])<<8|data[5];
        if(!node||ch->getNodeId()!=node)break;
        updateCommissioningJob();bool ok=false;
        if(data[2]==4&&length==6)ok=mController.stopSensorMonitor(data[1]);
        else if(managementRequestsAllowed()&&!mCommissioningJob.active()&&!mRadioDiagnostic.active&&!mMetadataRefreshActive) {
            if(data[2]==1&&length==6)ok=mController.requestSensorInformation(ch);
            else if(data[2]==2&&length==9)ok=mController.requestDefaultSensorSubscription(ch,uint32_t(data[6])<<16|uint32_t(data[7])<<8|data[8]);
            else if(data[2]==3&&length==10)ok=mController.startSensorMonitor(ch,uint16_t(data[6])<<8|data[7],uint16_t(data[8])<<8|data[9]);
        }
        resultData[0]=ok?0:1;resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];resultLength=4;return true;
    }
    case 0x34: // Metadata persistence health; key-free, no repair side effect
    {
        if(length!=2||data[1]>=mNumChannels)break;
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];
        resultData[3]=mStoredMetadataValid[data[1]];resultData[4]=mMetadataStoreFailed[data[1]];
        resultData[5]=mChannels[data[1]]->getProtocolIdentity().valid;
        resultData[6]=uint8_t(mChannels[data[1]]->getProtocolIdentity().metadataSource);
        resultLength=7;return true;
    }
    case 0x33: // Key-free durable terminal history, newest index first
    {
        if(length!=2||data[1]>=8)break;
        IoHomeCommissioningHistory::Entry e;uint8_t count=0;const bool found=mCommissioningHistory.read(data[1],e,count);
        resultData[0]=found?0:3;resultData[1]=1;resultData[2]=data[1];resultData[3]=count;resultData[4]=mHistoryFailed;
        for(uint8_t i=0;i<4;i++){resultData[5+i]=e.boot>>(24-i*8);resultData[9+i]=e.generation>>(24-i*8);}
        for(uint8_t i=0;i<3;i++)resultData[13+i]=e.node>>(16-i*8);
        resultData[16]=e.owner;resultData[17]=e.stage;resultData[18]=e.error;resultData[19]=e.channel;resultData[20]=e.projectApplied;resultLength=21;return true;
    }
    case 0x32: // Combined MP/FP GET: channel, logical mask BE16, expected node BE24
    {
        if(length!=7||data[1]>=mNumChannels)break;
        const uint32_t node=uint32_t(data[4])<<16|uint32_t(data[5])<<8|data[6];
        if(!node||node!=mChannels[data[1]]->getNodeId())break;
        const uint16_t selected=uint16_t(data[2])<<8|data[3];
        updateCommissioningJob();
        const bool idle=!mCommissioningJob.active()&&!mMetadataRefreshActive&&!mRadioDiagnostic.active;
        resultData[0]=idle&&mController.requestMpFpMaskRead(mChannels[data[1]],selected)?0:1;
        resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];resultData[4]=data[3];resultLength=5;return true;
    }
    case 0x31: // Raw default min/max/current-alias context, same shape as API28
    case 0x28: // Raw product observation, no inferred units/publication
    {
        if(length!=3||data[1]>=mNumChannels)break;
        const bool context=data[0]==0x31;
        if(context?(data[2]!=6&&data[2]!=7&&data[2]!=9):data[2]>16)break;
        const uint8_t index=context?(data[2]==6?17:data[2]==7?18:19):data[2];
        const auto *sample=mChannels[data[1]]->productRuntime().sample(index);
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];resultData[3]=data[2];
        const uint32_t node=mChannels[data[1]]->getNodeId();
        for(uint8_t i=0;i<3;i++)resultData[4+i]=node>>(16-8*i);
        resultData[7]=static_cast<uint8_t>(sample->trust);resultData[8]=sample->raw>>8;resultData[9]=sample->raw;
        const uint32_t age=sample->present?uint32_t(millis()-sample->receivedMs):0;
        for(uint8_t i=0;i<4;i++){resultData[10+i]=sample->generation>>(24-8*i);resultData[14+i]=age>>(24-8*i);}
        resultData[18]=sample->present;resultData[19]=IoHomeProductRuntime::fresh(*sample,millis(),5000);
        resultLength=20;return true;
    }
    case 0x23: // Capabilities, schema and boot identity; no secrets
    {
        if(length!=1)break;
        resultData[0]=0;resultData[1]=1;
        const uint32_t flags=1023; // bit9: verification evidence API42
        // // bit8: volatile ETS readback report API41;
        // // bit4: individual MP/FP GET, bit5: persistence evidence API, bit6: combined MP/FP GET
        for(uint8_t i=0;i<4;i++){resultData[2+i]=flags>>(24-8*i);resultData[6+i]=mCommissioningBootId>>(24-8*i);}
        resultLength=10;return true;
    }
    case 0x24: // Extended job status, bounded to existing 26-byte API response
    {
        if(length!=1)break;
        resultData[0]=0;resultData[1]=1;resultData[2]=static_cast<uint8_t>(mCommissioningJob.owner);resultData[3]=static_cast<uint8_t>(mCommissioningJob.stage);
        resultData[8]=mCommissioningJob.channel;
        for(uint8_t i=0;i<3;i++)resultData[9+i]=mCommissioningJob.node>>(16-8*i);
        for(uint8_t i=0;i<4;i++) {
            resultData[4+i]=mCommissioningJob.generation>>(24-8*i);
            resultData[12+i]=mCommissioningJob.snapshotRevision>>(24-8*i);
            resultData[16+i]=mCommissioningJob.remaining(millis())>>(24-8*i);
            resultData[20+i]=mCommissioningBootId>>(24-8*i);
        }
        resultData[24]=static_cast<uint8_t>(mCommissioningJob.error);
        resultData[25]=mCommissioningJob.owner==IoHomeCommissioningJob::Owner::Import?mKeyImportDeviceCount:0;
        resultLength=26;return true;
    }
    case 0x25: // Frozen import candidate: boot/gen/revision/index
    case 0x26: // Assign frozen candidate: same token + channel + node
    case 0x27: // Cancel by boot/gen; old 0x11/0x1F retained for compatibility
    {
        const auto read32=[](const uint8_t *p){return uint32_t(p[0])<<24|uint32_t(p[1])<<16|uint32_t(p[2])<<8|p[3];};
        if((lCmd==0x25&&length!=14)||(lCmd==0x26&&length!=18)||(lCmd==0x27&&length!=9))break;
        if(read32(data+1)!=mCommissioningBootId||read32(data+5)!=mCommissioningJob.generation)
        {resultData[0]=4;resultLength=1;return true;}
        if(lCmd==0x27) {
            if(!mCommissioningJob.cancel(read32(data+5))){resultData[0]=4;resultLength=1;return true;}
            mController.cancelPairing();mController.stopKeyExtraction();mController.stopOneWayKeyReceive();resetKeyImportWorkflow();
            resultData[0]=0;resultLength=1;return true;
        }
        if(!mCommissioningJob.matches(read32(data+5),read32(data+9))||mKeyImportPhase!=KeyImportPhase::Complete||
            data[13]>=mKeyImportDeviceCount||!mKeyImportDevices[data[13]].valid)
        {resultData[0]=4;resultLength=1;return true;}
        const auto &candidate=mKeyImportDevices[data[13]];
        if(lCmd==0x26) {
            const uint32_t node=uint32_t(data[15])<<16|uint32_t(data[16])<<8|data[17];
            if(node!=candidate.nodeId){resultData[0]=4;resultLength=1;return true;}
            uint8_t existing=0xFF;resultData[0]=assignKeyImportDevice(data[13],data[14],existing);if(mNetworkStoreFailed)resultData[0]=5;
            logInfoP("IOHC_ASSIGN session=%lu api=26 index=%u node=%06X proposed_channel=%u existing_channel=%u result=%u",(unsigned long)mDiscoveryEvidence.session,data[13],node,data[14]+1,existing==0xFF?0:existing+1,resultData[0]);resultData[1]=resultData[0]==0?data[14]:existing;resultLength=2;return true;
        }
        resultData[0]=0;resultData[1]=1;resultData[2]=data[13];
        for(uint8_t i=0;i<3;i++)resultData[3+i]=candidate.nodeId>>(16-8*i);
        const auto &id=candidate.protocolIdentity;
        resultData[6]=id.profile;resultData[7]=id.profile>>8;resultData[8]=id.subProfile;resultData[9]=id.manufacturerId;
        resultData[10]=id.powerSaveMode==IoHomePowerMode::LowPower?2:id.powerSaveMode==IoHomePowerMode::AlwaysAlive?1:0;
        resultData[11]=(candidate.passiveAuthVerified?1:0)|(candidate.speResponseSeen?2:0)|(id.valid?4:0)|(id.fullMetadata?8:0)|(candidate.directedVerified?16:0);
        for(uint8_t i=0;i<4;i++){resultData[12+i]=mCommissioningJob.generation>>(24-8*i);resultData[16+i]=mCommissioningJob.snapshotRevision>>(24-8*i);}
        resultLength=20;return true;
    }
    case 0x22: // Product-family evidence; never a commercial-model claim
    {
        if(length!=2 || data[1]>=mNumChannels) break;
        const auto &channel=*mChannels[data[1]];
        const auto binding=ioHomeProductBindingResult(channel.getProtocolIdentity(),channel.getProductIdentityEvidence());
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];
        resultData[3]=static_cast<uint8_t>(binding.family);resultData[4]=static_cast<uint8_t>(binding.reason);
        resultData[5]=0; // commercial/generation/write flags remain unknown/unqualified
        resultLength=6;return true;
    }
    case 0x21: // Read/resume or acknowledge an identity-bound assignment receipt
    {
        if((length!=2 && length!=9) || data[1]>=mNumChannels) break;
        IoHomeAssignmentReceipt::Value receipt;
        if(mAssignmentReceipts.load(data[1],receipt)!=IoHomeAssignmentReceipt::Result::Found)
        { resultData[0]=3;resultLength=1;return true; }
        const auto *receiptChannel=mChannels[data[1]];
        const auto &binding=mCommittedNetwork.channels[data[1]];
        if(!mNetworkStoreReady || mNetworkStoreFailed || !mNetworkHasCommit || !receiptChannel ||
            receiptChannel->is1W() || receiptChannel->getNodeId()!=receipt.node ||
            std::memcmp(receiptChannel->getEncryptionKey(),receipt.key,16) || !binding.managed ||
            binding.node!=receipt.node || std::memcmp(binding.key,receipt.key,16))
        { resultData[0]=4;resultLength=1;return true; }
        if(length==9)
        {
            const uint32_t generation=uint32_t(data[2])<<24|uint32_t(data[3])<<16|uint32_t(data[4])<<8|data[5];
            const uint32_t node=uint32_t(data[6])<<16|uint32_t(data[7])<<8|data[8];
            if(generation!=receipt.generation || node!=receipt.node || mChannels[data[1]]->getNodeId()!=node)
            { resultData[0]=4;resultLength=1;return true; }
            logInfoP("IOHC_ETS session=%lu api=21 node=%06X fw_channel=%u ETS_readback=acknowledged download=unknown",(unsigned long)mDiscoveryEvidence.session,node,data[1]+1);
            const bool newlyApplied=!receipt.projectApplied;
            receipt.projectApplied=true;
            if(newlyApplied&&!mAssignmentReceipts.save(data[1],receipt)) { resultData[0]=4;resultLength=1;return true; }
            if(newlyApplied&&!mHistoryFailed) {
                IoHomeCommissioningHistory::Entry e;e.boot=mCommissioningBootId;e.generation=receipt.generation;e.node=receipt.node;e.channel=data[1];
                e.owner=mCommissioningJob.owner==IoHomeCommissioningJob::Owner::Import?2:1;e.stage=6;e.projectApplied=1;
                if(!mCommissioningHistory.append(e))mHistoryFailed=true;
            }

        }
        resultData[0]=0;resultData[1]=1;resultData[2]=data[1];
        for(uint8_t i=0;i<4;i++) resultData[3+i]=receipt.generation>>(24-8*i);
        for(uint8_t i=0;i<3;i++) resultData[7+i]=receipt.node>>(16-8*i);
        resultData[10]=receipt.profile;resultData[11]=receipt.profile>>8;
        resultData[12]=receipt.subProfile;resultData[13]=(receipt.metadataValid?1:0)|(receipt.projectApplied?2:0);
        resultData[14]=receipt.manufacturer;resultData[15]=receipt.power;
        resultLength=16;return true;
    }
    case 0x1F: // Common job snapshot / generation-checked cancellation
    {
        if (length!=1 && length!=5) break;
        if (length==5)
        {
            const uint32_t token=uint32_t(data[1])<<24|uint32_t(data[2])<<16|uint32_t(data[3])<<8|data[4];
            if (!mCommissioningJob.cancel(token)) { resultData[0]=4; resultLength=1; return true; }
            mController.cancelPairing(); mController.stopKeyExtraction(); mController.stopOneWayKeyReceive(); resetKeyImportWorkflow();
        }
        resultData[0]=0; resultData[1]=1;
        resultData[2]=static_cast<uint8_t>(mCommissioningJob.owner);
        resultData[3]=static_cast<uint8_t>(mCommissioningJob.stage);
        for(uint8_t i=0;i<4;i++) resultData[4+i]=mCommissioningJob.generation>>(24-8*i);
        resultData[8]=mCommissioningJob.channel;
        for(uint8_t i=0;i<3;i++) resultData[9+i]=mCommissioningJob.node>>(16-8*i);
        resultLength=12; return true;
    }
    case 0x1E: // Extended presentation snapshot; legacy 1D stays byte-exact
    case 0x1D: // Versioned recognition snapshot for an assigned channel (no RF TX)
    {
        if (length != 2 || data[1] >= mNumChannels)
            break;
        const IoHomecontrolChannel &lChannel = *mChannels[data[1]];
        logInfoP("IOHC_PROPERTY session=%lu api=%02X channel=%u node=%06X source=stored_channel_status RF_poll=none",(unsigned long)mDiscoveryEvidence.session,lCmd,data[1]+1,lChannel.getNodeId());
        const IoHomeProtocolIdentity &lIdentity = lChannel.getProtocolIdentity();
        resultData[0] = 0;
        resultData[1] = 1; // Snapshot schema version, independent of RF version.
        resultData[2] = data[1];
        const uint32_t lNode = lChannel.getNodeId();
        resultData[3] = (lNode >> 16) & 0xFF;
        resultData[4] = (lNode >> 8) & 0xFF;
        resultData[5] = lNode & 0xFF;
        resultData[6] = lIdentity.valid ? lIdentity.profile & 0xFF : 0;
        resultData[7] = lIdentity.valid ? (lIdentity.profile >> 8) & 0x03 : 0;
        resultData[8] = lIdentity.valid ? lIdentity.subProfile : 0;
        resultData[9] = lIdentity.valid ? lIdentity.manufacturerId : 0;
        resultData[10] = !lIdentity.valid ? 0 :
            lIdentity.powerSaveMode == IoHomePowerMode::LowPower ? 2 :
            lIdentity.powerSaveMode == IoHomePowerMode::AlwaysAlive ? 1 : 0;
        // Valid identity is discovery evidence, not proof of an exact product model.
        resultData[11] = (lIdentity.valid ? 0x04 : 0) |
                         (lIdentity.valid && lIdentity.fullMetadata ? 0x08 : 0) |
                         (lChannel.isOperational() ? 0x10 : 0) |
                         (lChannel.is1W() ? 0x20 : 0);
        resultLength = 12;
        if (data[0] == 0x1E)
        {
            const auto lPresentation=ioHomePresentation((lIdentity.profile<<6)|lIdentity.subProfile);
            resultData[12]=lIdentity.valid ? lPresentation.type:0;
            resultData[13]=lIdentity.valid ? lPresentation.flags:0;
            resultLength=14;
        }
        return true;
    }
    case 0x13: // Unpair channel
    {
        if (length < 2)
            break;
        uint8_t lChannel = data[1];
        if (lChannel < mNumChannels)
        {
            mController.cancelPairing();
            if (!mAssignmentReceipts.erase(lChannel)) { resultData[0]=4;resultLength=1;return true; }
            const uint8_t emptyKey[16]{};
            if(!mChannels[lChannel]->is1W()&&!persistTwoWayBinding(lChannel,0,emptyKey)) {resultData[0]=4;resultLength=1;return true;}
            mChannels[lChannel]->setNodeId(0);
            mChannels[lChannel]->clearLearnedLowPower2W();
            mChannels[lChannel]->setOneWayEnrolled(false);
            mChannels[lChannel]->clearLearnedLowPower2W();
            memset(const_cast<uint8_t *>(mChannels[lChannel]->getEncryptionKey()), 0, 16);
            resultData[0] = 0x00;
            resultLength = 1;
            openknx.flash.save(true); // unpair is rare & critical: bypass write throttle
            logInfoP("ETS: channel %d unpaired", lChannel + 1);
            return true;
        }
        break;
    }
    case 0x15: // Generate a new own 1W controller profile
    {
        if (length < 2)
            break;
        const uint8_t lChannel = data[1];
        if (lChannel < mNumChannels)
        {
            IoHomecontrolChannel *lCh = mChannels[lChannel];
            resultData[0] = 0x02;
            if (lCh && lCh->is1W())
            {
                if (lCh->getConfigured1WProfileChannel() != 0xFF)
                    resultData[0] = 0x04;
                else if (oneWayProfileUsedByPairedChannel(lCh))
                    resultData[0] = 0x03;
                else if (generateOneWayControllerProfile(lCh))
                {
                    lCh->setEncryptionKey(lCh->getOneWayControllerKey());
                    openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
                    resultData[0] = 0x00;
                    logInfoP("ETS: generated new 1W controller profile for channel %d", lChannel + 1);
                }
            }
            resultLength = 1;
            return true;
        }
        break;
    }
    case 0x16: // Start 1W key receive / clone workflow
    {
        if (length < 2)
            break;
        const uint8_t lChannel = data[1];
        if (lChannel < mNumChannels)
        {
            resultData[0] = 0x02;
            if (mChannels[lChannel] && mChannels[lChannel]->is1W())
            {
                if (mController.startOneWayKeyReceive(lChannel, IoHomeController::kOneWayKeyReceiveDefaultTimeoutMs))
                {
                    mCommissioningJob.begin(IoHomeCommissioningJob::Owner::OneWayClone,lChannel,millis(),IoHomeController::kOneWayKeyReceiveDefaultTimeoutMs);
                    resultData[0] = 0x00;
                    logInfoP("ETS: 1W clone armed for channel %d", lChannel + 1);
                }
                else
                {
                    resultData[0] = 0x04;
                    logInfoP("ETS: 1W clone blocked for channel %d", lChannel + 1);
                }
            }
            resultLength = 1;
            return true;
        }
        break;
    }
    case 0x17: // Start active 2W key extraction
    {
        const bool lStarted = mController.startKeyExtraction(IoHomeController::kKeyExtractDefaultTimeoutMs);
        resultData[0] = lStarted ? 0x00 : 0x04;
        if (resultData[0] == 0x00)
        {
            resetKeyImportWorkflow();
            mDiscoveryEvidence.reset();
            mKeyImportPhase = KeyImportPhase::Extracting;
            mCommissioningJob.begin(IoHomeCommissioningJob::Owner::Import,0xFF,millis(),360000);
            logInfoP("ETS: active 2W key extraction armed");
        }
        else
            logInfoP("ETS: active 2W key extraction blocked, controller state=%s",
                     IoHomeController::stateName(mController.state()));
        resultLength = 1;
        return true;
    }
    case 0x18: // Query 2W extraction/import workflow status
    {
        const uint32_t lLockedHubNodeId = mController.keyExtractHubNodeId();
        const uint32_t lHubNodeId = lLockedHubNodeId != 0
                                        ? lLockedHubNodeId
                                        : (mKeyImportKey.valid ? mKeyImportKey.nodeId : 0);
        const uint32_t lCandidateHubNodeId = mController.keyExtractCandidateHubNodeId();
        const uint32_t lHoldRemainingMs = mController.keyExtractHoldRemainingMs();
        resultData[0] = 0x00;
        resultData[1] = static_cast<uint8_t>(mKeyImportPhase);
        resultData[2] = (lHubNodeId >> 16) & 0xFF;
        resultData[3] = (lHubNodeId >> 8) & 0xFF;
        resultData[4] = lHubNodeId & 0xFF;
        resultData[5] = (mKeyImportExtractionNodeId >> 16) & 0xFF;
        resultData[6] = (mKeyImportExtractionNodeId >> 8) & 0xFF;
        resultData[7] = mKeyImportExtractionNodeId & 0xFF;
        resultData[8] = mKeyImportDeviceCount;
        resultData[9] = static_cast<uint8_t>(mController.state());
        resultData[10] = mKeyImportOverflow ? 0x01 : 0x00;
        resultData[11] = static_cast<uint8_t>(mController.keyExtractState());
        resultData[12] = (lCandidateHubNodeId >> 16) & 0xFF;
        resultData[13] = (lCandidateHubNodeId >> 8) & 0xFF;
        resultData[14] = lCandidateHubNodeId & 0xFF;
        resultData[15] = (lLockedHubNodeId >> 16) & 0xFF;
        resultData[16] = (lLockedHubNodeId >> 8) & 0xFF;
        resultData[17] = lLockedHubNodeId & 0xFF;
        resultData[18] = lHoldRemainingMs != 0 ? 0x01 : 0x00;
        resultData[19] = (lHoldRemainingMs >> 24) & 0xFF;
        resultData[20] = (lHoldRemainingMs >> 16) & 0xFF;
        resultData[21] = (lHoldRemainingMs >> 8) & 0xFF;
        resultData[22] = lHoldRemainingMs & 0xFF;
        resultData[23] = mController.keyExtractKeyCaptured() ? 0x01 : 0x00;
        resultData[24] = mController.keyExtractNodeVerificationSeen() ? 0x01 : 0x00;
        resultData[25] = mController.keyExtractNodeVerificationAuthDone() ? 0x01 : 0x00;
        resultLength = 26;
        return true;
    }
    case 0x19: // Read one authenticated discovery result
    {
        if (length < 2)
            break;
        const uint8_t lIndex = data[1];
        resultData[0] = 0x03;
        resultData[1] = lIndex;
        resultData[2] = mKeyImportDeviceCount;
        resultLength = 3;
        if (mKeyImportPhase == KeyImportPhase::Complete &&
            lIndex < mKeyImportDeviceCount && mKeyImportDevices[lIndex].valid)
        {
            const KeyImportDevice &lDevice = mKeyImportDevices[lIndex];
            resultData[0] = 0x00;
            resultData[3] = (lDevice.nodeId >> 16) & 0xFF;
            resultData[4] = (lDevice.nodeId >> 8) & 0xFF;
            resultData[5] = lDevice.nodeId & 0xFF;
            const IoHomeProtocolIdentity &lMetadata = lDevice.protocolIdentity;
            resultData[6] = lMetadata.profile & 0xFF;
            resultData[7] = (lMetadata.profile >> 8) & 0x03;
            resultData[8] = lMetadata.subProfile;
            resultData[9] = lMetadata.manufacturerId;
            resultData[10] =
                lMetadata.powerSaveMode == IoHomePowerMode::LowPower
                    ? 2
                    : lMetadata.powerSaveMode == IoHomePowerMode::AlwaysAlive ? 1 : 0;
            resultData[11] = (lDevice.passiveAuthVerified ? 0x01 : 0) |
                             (lDevice.speResponseSeen ? 0x02 : 0) |
                             (lMetadata.valid ? 0x04 : 0) |
                             (lMetadata.fullMetadata ? 0x08 : 0) |
                             (lDevice.directedVerified ? 0x10 : 0);
            resultLength = 12;
        }
        return true;
    }
    case 0x1A: // Assign one discovery result to an unused runtime channel
    {
        if (length < 3)
            break;
        uint8_t lExistingChannel = 0xFF;
        resultData[0] = assignKeyImportDevice(data[1], data[2], lExistingChannel);
        resultData[1] = lExistingChannel;
        resultLength = 2;
        return true;
    }
    case 0x1C: // Batch-assign all discovery results to candidate channels
    {
        if (length < 2 || mKeyImportPhase != KeyImportPhase::Complete)
            break;
        const uint8_t lCandidateCount = data[1];
        if (lCandidateCount > mNumChannels || length < static_cast<uint8_t>(2 + lCandidateCount))
            break;

        logInfoP("IOHC_ASSIGN_BATCH session=%lu api=1C results=%u candidate_channels=%u",(unsigned long)mDiscoveryEvidence.session,mKeyImportDeviceCount,lCandidateCount);
        resultData[0] = 0x00;
        resultData[1] = mKeyImportDeviceCount;
        resultLength = static_cast<uint8_t>(2 + (mKeyImportDeviceCount * 2));

        for (uint8_t lResultIndex = 0; lResultIndex < mKeyImportDeviceCount; lResultIndex++)
        {
            const KeyImportDevice &lDevice = mKeyImportDevices[lResultIndex];
            uint8_t lStatus = 0x03;
            uint8_t lChannelIndex = 0xFF;

            if (lDevice.valid)
            {
                for (uint8_t i = 0; i < mNumChannels; i++)
                {
                    if (mChannels[i] != nullptr && mChannels[i]->getNodeId() == lDevice.nodeId)
                    {
                        lStatus = !mChannels[i]->is1W() &&
                            !std::memcmp(mChannels[i]->getEncryptionKey(),mKeyImportKey.key,16) ? 0x01 : 0x03;
                        lChannelIndex = i;
                        break;
                    }
                }

                if (lChannelIndex == 0xFF)
                {
                    lStatus = 0x02;
                    for (uint8_t i = 0; i < lCandidateCount; i++)
                    {
                        const uint8_t lCandidateChannel = data[2 + i];
                        if (applyKeyImportDeviceToChannel(lDevice, lCandidateChannel))
                        {
                            lStatus = 0x00;
                            lChannelIndex = lCandidateChannel;
                            break;
                        }
                    }
                }
            }

            logInfoP("IOHC_ASSIGN session=%lu api=1C index=%u node=%06X fw_channel=%u result=%s ETS_active=unknown",(unsigned long)mDiscoveryEvidence.session,lResultIndex,lDevice.nodeId,lChannelIndex==0xFF?0:lChannelIndex+1,lStatus==0?"new":lStatus==1?"already_assigned":lStatus==2?"no_free_channel":"invalid_or_conflict");
            resultData[2 + (lResultIndex * 2)] = lStatus;
            resultData[3 + (lResultIndex * 2)] = lChannelIndex;
        }
        return true;
    }
    case 0x1B: // Persist all imported assignments
    {
        if (mKeyImportPhase != KeyImportPhase::Complete)
            break;
        bool lRetryMetadata = false;
        for (uint8_t i = 0; i < mKeyImportDeviceCount; ++i)
        {
            const KeyImportDevice &lDevice = mKeyImportDevices[i];
            if (lDevice.valid && !lDevice.protocolIdentity.fullMetadata)
            {
                for (uint8_t lChannel = 0; lChannel < mNumChannels; ++lChannel)
                {
                    if (mChannels[lChannel] &&
                        mChannels[lChannel]->getNodeId() == lDevice.nodeId)
                    {
                        lRetryMetadata = true;
                        break;
                    }
                }
            }
        }
        openknx.flash.save(true);
        resultData[0] = 0x00;
        resultLength = 1;
        logDiagnosticSummary(); // retain evidence across successful import finalization
        resetKeyImportWorkflow();
        if (lRetryMetadata)
        {
            mPendingImportMetadataRetry = true;
            mImportMetadataRetryAtMs = millis() + 30000UL;
        }
        return true;
    }
    case 0x20: // Test: send position command
    {
        if (length < 3)
            break;
        uint8_t lChannel = data[1];
        uint8_t lPercent = data[2];
        if (lChannel < mNumChannels && mChannels[lChannel]->isPaired())
        {
            mController.sendCommand(mChannels[lChannel]->getNodeId(),
                                    mChannels[lChannel]->getEncryptionKey(),
                                    IoHomeCommand::Execute, lPercent);
            resultData[0] = 0x00;
            resultLength = 1;
            return true;
        }
        break;
    }
    }

    resultData[0] = 0xFF; // error
    resultLength = 1;
    return true;
}

// --- Flash persistence ---
// Layout v18: version(1) + 2W systemKey(16) + 2W ownNodeId(3) +
// default 1W broadcastType(1) + numChannels(1) +
// per-channel: index(1) + flags(1) + actuatorNodeId(3) + actuatorKey(16) +
// 1W reservedSeq(2) + 1W controllerNodeId(3) + 1W controllerKey(16) +
// 1W manufacturer(1) + discoveryFlags(1) + ioAddress(3) +
// discoveryRawLen(1) + discoveryRaw(9) + nodeClass(1) +
// keyState(1) + keyStateSource(1) + name/GI1/GI2 (each length(1)+raw(23)) +
// manufacturerSubType(2) + productFamily(48) + identificationConfidence(1)
// = 183 bytes per channel + remoteMap. Raw discovery reconstructs the MIB,
// profile, backbone, manufacturer and power fields without a second schema.
// flags: bit0=paired, bit1=is1W, bit2=2W low-power,
//        bit3=2W power class learned, bit4=1W enrolled
// discoveryFlags: bit0=valid (remaining bits reserved)

uint16_t IoHomecontrol::flashSize()
{
    return 1 + 16 + 3 + 1 + 1 +
           (IOHC_ChannelCount * (58 + IOHC_ENRICHED_FLASH_SIZE)) +
           mRemoteMap.flashSize();
}

void IoHomecontrol::writeFlash()
{
    if(mNetworkStoreReady&&!mNetworkStoreFailed) prepareTwoWayPersistence();
    openknx.flash.writeByte(18); // enriched metadata; v9-v17 remain readable

    // Write system key
    const uint8_t *lSysKey = mController.getSystemKey();
    for (uint8_t k = 0; k < 16; k++)
        openknx.flash.writeByte(lSysKey[k]);

    const uint32_t lOwnNodeId = mController.getOwnNodeId();
    openknx.flash.writeByte((lOwnNodeId >> 16) & 0xFF);
    openknx.flash.writeByte((lOwnNodeId >> 8) & 0xFF);
    openknx.flash.writeByte(lOwnNodeId & 0xFF);
    openknx.flash.writeByte(mController.getOneWayBroadcastType());

    openknx.flash.writeByte(mNumChannels);
    for (uint8_t i = 0; i < mNumChannels; i++)
    {
        openknx.flash.writeByte(i);
        uint8_t lFlags = 0;
        if (mChannels[i]->isPaired())
            lFlags |= 0x01;
        if (mChannels[i]->is1W())
            lFlags |= 0x02;
        if (mChannels[i]->isLowPower2W())
            lFlags |= 0x04;
        if (mChannels[i]->hasLearnedLowPower2W())
            lFlags |= 0x08;
        if (mChannels[i]->isOneWayEnrolled())
            lFlags |= 0x10;
        openknx.flash.writeByte(lFlags);
        uint32_t lNodeId = mChannels[i]->getNodeId();
        openknx.flash.writeByte((lNodeId >> 16) & 0xFF);
        openknx.flash.writeByte((lNodeId >> 8) & 0xFF);
        openknx.flash.writeByte(lNodeId & 0xFF);
        const uint8_t *lKey = mChannels[i]->getEncryptionKey();
        for (uint8_t k = 0; k < 16; k++)
            openknx.flash.writeByte(lKey[k]);
        uint16_t lSeq = mChannels[i]->getReservedSequence1W();
        openknx.flash.writeByte((lSeq >> 8) & 0xFF);
        openknx.flash.writeByte(lSeq & 0xFF);
        const uint32_t lControllerNodeId = mChannels[i]->getOneWayControllerNodeId();
        openknx.flash.writeByte((lControllerNodeId >> 16) & 0xFF);
        openknx.flash.writeByte((lControllerNodeId >> 8) & 0xFF);
        openknx.flash.writeByte(lControllerNodeId & 0xFF);
        const uint8_t *lControllerKey = mChannels[i]->getOneWayControllerKey();
        for (uint8_t k = 0; k < 16; k++)
            openknx.flash.writeByte(lControllerKey[k]);
        openknx.flash.writeByte(mChannels[i]->getOneWayControllerManufacturer());

        const IoHomeProtocolIdentity &lMetadata = mChannels[i]->getProtocolIdentity();
        openknx.flash.writeByte(lMetadata.valid ? 0x01 : 0x00);
        const uint32_t lDiscoveryNodeId = mChannels[i]->getIoAddress();
        openknx.flash.writeByte((lDiscoveryNodeId >> 16) & 0xFF);
        openknx.flash.writeByte((lDiscoveryNodeId >> 8) & 0xFF);
        openknx.flash.writeByte(lDiscoveryNodeId & 0xFF);
        uint8_t lDiscoveryRaw[IOHC_DISCOVERY_FULL_SIZE] = {};
        const uint8_t lDiscoveryRawLen = encodeProtocolIdentity(
            lMetadata, lDiscoveryRaw, sizeof(lDiscoveryRaw));
        openknx.flash.writeByte(lDiscoveryRawLen);
        for (uint8_t k = 0; k < sizeof(lDiscoveryRaw); k++)
            openknx.flash.writeByte(lDiscoveryRaw[k]);
        openknx.flash.writeByte(static_cast<uint8_t>(lMetadata.nodeClass));
        openknx.flash.writeByte(static_cast<uint8_t>(lMetadata.keyState));
        openknx.flash.writeByte(static_cast<uint8_t>(lMetadata.keyStateSource));
        const IoHomeProductIdentityEvidence &lEvidence =
            mChannels[i]->getProductIdentityEvidence();
        const uint8_t *const lPayloads[] = {
            lEvidence.nameResponse, lEvidence.generalInfo1, lEvidence.generalInfo2};
        const uint8_t lLengths[] = {
            lEvidence.nameResponseLen, lEvidence.generalInfo1Len, lEvidence.generalInfo2Len};
        for (uint8_t p = 0; p < 3; ++p)
        {
            openknx.flash.writeByte(lLengths[p]);
            for (uint8_t k = 0; k < IOHC_DEVICE_INFO_RAW_MAX_SIZE; ++k)
                openknx.flash.writeByte(lPayloads[p][k]);
        }
        openknx.flash.writeByte(lEvidence.manufacturerSubType >> 8);
        openknx.flash.writeByte(lEvidence.manufacturerSubType & 0xFF);
        for (uint8_t k = 0; k < IOHC_PRODUCT_FAMILY_LABEL_SIZE; ++k)
            openknx.flash.writeByte(static_cast<uint8_t>(lEvidence.productFamilyLabel[k]));
        openknx.flash.writeByte(static_cast<uint8_t>(lEvidence.identificationConfidence));
    }

    // Write remote map
    uint8_t lRemoteBuf[IOHC_REMOTE_MAP_FLASH_SIZE];
    uint16_t lRemoteLen = mRemoteMap.writeToBuffer(lRemoteBuf);
    for (uint16_t i = 0; i < lRemoteLen; i++)
        openknx.flash.writeByte(lRemoteBuf[i]);
}

void IoHomecontrol::readFlash(const uint8_t *iBuffer, const uint16_t iSize)
{
    if (iSize == 0)
        return;

    constexpr uint16_t kFlashHeaderV9 = 1 + 16 + 3 + 1 + 1;
    constexpr uint16_t kFlashRecordV9 = 43;
    constexpr uint16_t kFlashRecordV14 = 55;
    constexpr uint16_t kFlashRecordV15 = 57;
    constexpr uint16_t kFlashRecordV16 = 57;
    constexpr uint16_t kFlashRecordV17 = 58;
    constexpr uint16_t kFlashRecordV18 = 58 + IOHC_ENRICHED_FLASH_SIZE;
    constexpr uint16_t kFlashHeaderV8 = 1 + 16 + 3 + 1 + 1 + 1;
    constexpr uint16_t kFlashHeaderV7 = 1 + 16 + 3 + 1 + 1;
    constexpr uint16_t kFlashHeaderV6 = 1 + 16 + 1;
    constexpr uint16_t kFlashHeaderV5 = 1 + 16 + 1;
    constexpr uint16_t kFlashHeaderV1 = 1 + 1;
    constexpr uint16_t kFlashRecordV6 = 24;
    constexpr uint16_t kFlashRecordV5 = 21;
    constexpr uint16_t kFlashRecordV3 = 21 + 64;

    uint8_t lVersion = openknx.flash.readByte();

    if (lVersion == 18 || lVersion == 17 || lVersion == 16 || lVersion == 15 || lVersion == 14 || lVersion == 13 || lVersion == 12 || lVersion == 11 ||
        lVersion == 10 || lVersion == 9)
    {
        if (iSize < kFlashHeaderV9)
            return;

        uint8_t lSysKey[16];
        for (uint8_t k = 0; k < 16; k++)
            lSysKey[k] = openknx.flash.readByte();
        mController.setSystemKey(lSysKey);

        const uint32_t lOwnNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                                    ((uint32_t)openknx.flash.readByte() << 8) |
                                    (uint32_t)openknx.flash.readByte();
        mController.setOwnNodeId(lOwnNodeId);
        mController.setOneWayBroadcastType(openknx.flash.readByte());

        const uint8_t lCount = openknx.flash.readByte();
        const uint8_t lConfiguredCount = mNumChannels > 0 ? mNumChannels : configuredChannelCount();
        const uint16_t lRecordSize = lVersion >= 18 ? kFlashRecordV18
                                     : lVersion >= 17 ? kFlashRecordV17
                                     : lVersion >= 16 ? kFlashRecordV16
                                     : lVersion >= 15 ? kFlashRecordV15
                                     : lVersion >= 14 ? kFlashRecordV14
                                                      : kFlashRecordV9;
        const uint8_t lReadCount = clampFlashRecordCount(lCount, lConfiguredCount, iSize, kFlashHeaderV9, lRecordSize);
        logInfoP("Flash restore: v%d stored=%u configured=%u active=%u reading=%u",
                 static_cast<unsigned>(lVersion),
                 static_cast<unsigned>(lCount),
                 static_cast<unsigned>(lConfiguredCount),
                 static_cast<unsigned>(mNumChannels),
                 static_cast<unsigned>(lReadCount));
        for (uint8_t i = 0; i < lReadCount; i++)
        {
            const uint8_t lIdx = openknx.flash.readByte();
            const uint8_t lFlags = openknx.flash.readByte();
            const uint32_t lNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                                     ((uint32_t)openknx.flash.readByte() << 8) |
                                     (uint32_t)openknx.flash.readByte();
            uint8_t lKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lKey[k] = openknx.flash.readByte();
            const uint16_t lSeq = ((uint16_t)openknx.flash.readByte() << 8) | openknx.flash.readByte(); // v11: reserved/high-water sequence; v9/v10: last stored sequence
            const uint32_t lControllerNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                                               ((uint32_t)openknx.flash.readByte() << 8) |
                                               (uint32_t)openknx.flash.readByte();
            uint8_t lControllerKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lControllerKey[k] = openknx.flash.readByte();
            const uint8_t lManufacturer = openknx.flash.readByte();

            uint8_t lMetadataFlags = 0;
            uint32_t lDiscoveryNodeId = 0;
            uint16_t lDiscoveryType = 0;
            uint8_t lDiscoverySubtype = 0;
            uint32_t lIoBackboneAddress = 0;
            uint8_t lDiscoveryManufacturer = 0;
            uint8_t lMib = 0;
            uint16_t lDiscoveryTimestamp = 0;
            IoHomeProtocolIdentity lRestoredDiscoveryMetadata;
            IoHomeProductIdentityEvidence lRestoredEnrichment;
            if (lVersion >= 16)
            {
                lMetadataFlags = openknx.flash.readByte();
                lDiscoveryNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                                   ((uint32_t)openknx.flash.readByte() << 8) |
                                   (uint32_t)openknx.flash.readByte();
                const uint8_t lStoredRawLen = openknx.flash.readByte();
                uint8_t lDiscoveryRaw[IOHC_DISCOVERY_FULL_SIZE] = {};
                for (uint8_t k = 0; k < sizeof(lDiscoveryRaw); k++)
                    lDiscoveryRaw[k] = openknx.flash.readByte();
                if ((lMetadataFlags & 0x01) != 0)
                {
                    const uint8_t lDecodeLen = lStoredRawLen < sizeof(lDiscoveryRaw)
                                                   ? lStoredRawLen
                                                   : sizeof(lDiscoveryRaw);
                    lRestoredDiscoveryMetadata =
                        decodeProtocolIdentity(lDiscoveryRaw, lDecodeLen);
                }
                if (lVersion >= 17)
                    lRestoredDiscoveryMetadata.nodeClass =
                        decodeIoHomeNodeClass(openknx.flash.readByte());
                if (lVersion >= 18)
                {
                    const uint8_t lKeyState = openknx.flash.readByte();
                    const uint8_t lKeySource = openknx.flash.readByte();
                    lRestoredDiscoveryMetadata.keyState =
                        lKeyState <= static_cast<uint8_t>(IoHomeKeyState::Current)
                            ? static_cast<IoHomeKeyState>(lKeyState)
                            : IoHomeKeyState::Unknown;
                    lRestoredDiscoveryMetadata.keyStateSource =
                        lKeySource <= static_cast<uint8_t>(IoHomeMetadataSource::Restored)
                            ? static_cast<IoHomeMetadataSource>(lKeySource)
                            : IoHomeMetadataSource::Unknown;
                    uint8_t *const lPayloads[] = {
                        lRestoredEnrichment.nameResponse,
                        lRestoredEnrichment.generalInfo1,
                        lRestoredEnrichment.generalInfo2};
                    uint8_t *const lLengths[] = {
                        &lRestoredEnrichment.nameResponseLen,
                        &lRestoredEnrichment.generalInfo1Len,
                        &lRestoredEnrichment.generalInfo2Len};
                    for (uint8_t p = 0; p < 3; ++p)
                    {
                        const uint8_t lStoredLength = openknx.flash.readByte();
                        *lLengths[p] = lStoredLength < IOHC_DEVICE_INFO_RAW_MAX_SIZE
                                           ? lStoredLength : IOHC_DEVICE_INFO_RAW_MAX_SIZE;
                        for (uint8_t k = 0; k < IOHC_DEVICE_INFO_RAW_MAX_SIZE; ++k)
                            lPayloads[p][k] = openknx.flash.readByte();
                    }
                    lRestoredEnrichment.manufacturerSubType =
                        (static_cast<uint16_t>(openknx.flash.readByte()) << 8) |
                        openknx.flash.readByte();
                    for (uint8_t k = 0; k < IOHC_PRODUCT_FAMILY_LABEL_SIZE; ++k)
                        lRestoredEnrichment.productFamilyLabel[k] =
                            static_cast<char>(openknx.flash.readByte());
                    lRestoredEnrichment.productFamilyLabel[IOHC_PRODUCT_FAMILY_LABEL_SIZE - 1] = '\0';
                    const uint8_t lConfidence = openknx.flash.readByte();
                    if (lConfidence <= static_cast<uint8_t>(IoHomeIdentificationConfidence::VendorFamilyExact))
                        lRestoredEnrichment.identificationConfidence =
                            static_cast<IoHomeIdentificationConfidence>(lConfidence);
                }
            }
            else if (lVersion >= 14)
            {
                lMetadataFlags = openknx.flash.readByte();
                lDiscoveryNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                                   ((uint32_t)openknx.flash.readByte() << 8) |
                                   (uint32_t)openknx.flash.readByte();
                lDiscoveryType = ((uint16_t)openknx.flash.readByte() << 8) |
                                 (uint16_t)openknx.flash.readByte();
                lDiscoverySubtype = openknx.flash.readByte();
                lIoBackboneAddress = ((uint32_t)openknx.flash.readByte() << 16) |
                                     ((uint32_t)openknx.flash.readByte() << 8) |
                                     (uint32_t)openknx.flash.readByte();
                lDiscoveryManufacturer = openknx.flash.readByte();
                lMib = openknx.flash.readByte();
                if (lVersion >= 15)
                    lDiscoveryTimestamp =
                        ((uint16_t)openknx.flash.readByte() << 8) |
                        (uint16_t)openknx.flash.readByte();
            }

            FlashChannelState lState;
            lState.valid = true;
            lState.paired = (lFlags & 0x01) != 0;
            lState.is1W = (lFlags & 0x02) != 0;
            // v12 used bit 3 independently in the two branch histories. It is
            // unambiguous by channel type: 2W used it for the learned power
            // class, and 1W used it for the enrollment state. v13 separates
            // those markers (bits 3 and 4 respectively).
            lState.hasLearnedLowPower2W = !lState.is1W && lVersion >= 12 && (lFlags & 0x08) != 0;
            lState.lowPower2W = lState.hasLearnedLowPower2W && (lFlags & 0x04) != 0;
            // Pre-v12 stored no 1W enrollment flag: a 1W channel that carried a
            // paired peer was already enrolled, so keep those channels usable.
            lState.oneWayEnrolled = lVersion >= 13 ? ((lFlags & 0x10) != 0)
                                  : lVersion >= 12 ? (lState.is1W && (lFlags & 0x08) != 0)
                                                   : (lState.is1W && lState.paired);
            lState.nodeId = lNodeId;
            memcpy(lState.key, lKey, sizeof(lState.key));
            lState.sequence1W = lSeq;
            lState.oneWayControllerNodeId = lControllerNodeId;
            memcpy(lState.oneWayControllerKey, lControllerKey, sizeof(lState.oneWayControllerKey));
            lState.oneWayControllerManufacturer = lManufacturer;
            lState.productIdentityEvidence = lRestoredEnrichment;
            if (lVersion >= 16)
            {
                if (lRestoredDiscoveryMetadata.valid)
                {
                    lState.ioAddress = lDiscoveryNodeId;
                    lState.protocolIdentity = lRestoredDiscoveryMetadata;
                    lState.protocolIdentity.ioAddress = lDiscoveryNodeId;
                    lState.protocolIdentity.metadataSource = IoHomeMetadataSource::Restored;
                }
            }
            else if ((lMetadataFlags & 0x01) != 0)
            {
                lState.ioAddress = lDiscoveryNodeId;
                lState.protocolIdentity.valid = true;
                lState.protocolIdentity.fullMetadata = (lMetadataFlags & 0x02) != 0;
                lState.protocolIdentity.ioAddress = lDiscoveryNodeId;
                lState.protocolIdentity.profile = lDiscoveryType;
                lState.protocolIdentity.subProfile = lDiscoverySubtype;
                lState.protocolIdentity.nodeTypeSubType =
                    encodeNodeTypeSubType(lDiscoveryType, lDiscoverySubtype);
                lState.protocolIdentity.hasIoBackboneAddress = (lMetadataFlags & 0x04) != 0;
                lState.protocolIdentity.ioBackboneAddress = lIoBackboneAddress;
                lState.protocolIdentity.manufacturerId = lDiscoveryManufacturer;
                lState.protocolIdentity.metadataSource = IoHomeMetadataSource::Restored;
                if ((lMetadataFlags & 0x08) != 0)
                    decodeProtocolIdentityMib(lState.protocolIdentity, lMib);
                if ((lMetadataFlags & 0x10) != 0)
                {
                    lState.protocolIdentity.hasDiscoveryTimestamp = true;
                    lState.protocolIdentity.discoveryTimestamp = lDiscoveryTimestamp;
                }
            }
            restoreChannelFlashState(lIdx, lState);
        }

        consolidateOneWayProfileSequences();
        const uint16_t lChannelDataSize = kFlashHeaderV9 + static_cast<uint16_t>(lReadCount) * lRecordSize;
        const uint16_t lRemaining = (iSize > lChannelDataSize) ? (iSize - lChannelDataSize) : 0;
        if (lRemaining > 0 && lRemaining <= IOHC_REMOTE_MAP_FLASH_SIZE)
            mRemoteMap.readFromBuffer(iBuffer + lChannelDataSize, lRemaining);
    }
    else if (lVersion == 8 || lVersion == 7 || lVersion == 6)
    {
        const uint16_t lHeaderSize = (lVersion == 8) ? kFlashHeaderV8 : (lVersion == 7) ? kFlashHeaderV7
                                                                                        : kFlashHeaderV6;
        if (iSize < lHeaderSize)
            return;

        uint8_t lSysKey[16];
        for (uint8_t k = 0; k < 16; k++)
            lSysKey[k] = openknx.flash.readByte();
        mController.setSystemKey(lSysKey);

        if (lVersion == 8 || lVersion == 7)
        {
            const uint32_t lOwnNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                                        ((uint32_t)openknx.flash.readByte() << 8) |
                                        (uint32_t)openknx.flash.readByte();
            mController.setOwnNodeId(lOwnNodeId);
            mController.setOneWayBroadcastType(openknx.flash.readByte());
            uint8_t lLegacyManufacturer = static_cast<uint8_t>(IoHomeManufacturer::Somfy);
            if (lVersion == 8)
                lLegacyManufacturer = openknx.flash.readByte();
            for (uint8_t i = 0; i < mNumChannels; i++)
                mChannels[i]->setOneWayControllerManufacturer(lLegacyManufacturer);
        }

        uint8_t lCount = openknx.flash.readByte();
        logDebugP("Reading %d channels from flash (v%d)", lCount, lVersion);

        const uint8_t lReadCount = clampFlashRecordCount(lCount, mNumChannels, iSize, lHeaderSize, kFlashRecordV6);
        if (lReadCount != lCount)
            logDebugP("Flash v%d channel count clamped from %d to %d", lVersion, lCount, lReadCount);

        for (uint8_t i = 0; i < lReadCount; i++)
        {
            uint8_t lIdx = openknx.flash.readByte();
            uint8_t lFlags = openknx.flash.readByte();
            uint32_t lNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                               ((uint32_t)openknx.flash.readByte() << 8) |
                               (uint32_t)openknx.flash.readByte();
            uint8_t lKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lKey[k] = openknx.flash.readByte();
            uint16_t lSeq = ((uint16_t)openknx.flash.readByte() << 8) | openknx.flash.readByte();
            openknx.flash.readByte(); // reserved

            if ((lFlags & 0x02) && lIdx < mNumChannels)
            {
                // Legacy v6-v8 did not store a first-class 1W remote identity.
                // Keep the sequence high-water value, but do not synthesize the
                // 1W remote from the global 2W identity. initOneWayControllerProfiles()
                // will generate/import an independent profile unless the user
                // explicitly requests diagnostic reuse2w.
                mChannels[lIdx]->setSequence1W(lSeq);
            }
            if ((lFlags & 0x01) && lIdx < mNumChannels)
            {
                mChannels[lIdx]->setNodeId(lNodeId);
                mChannels[lIdx]->setEncryptionKey(lKey);
                mChannels[lIdx]->setSequence1W(lSeq);
            }
        }

        // Read remote map after channel data
        uint16_t lChannelDataSize = lHeaderSize + static_cast<uint16_t>(lReadCount) * kFlashRecordV6;
        uint16_t lRemaining = (iSize > lChannelDataSize) ? (iSize - lChannelDataSize) : 0;
        if (lRemaining > 0 && lRemaining <= IOHC_REMOTE_MAP_FLASH_SIZE)
        {
            const uint8_t *lRemoteData = iBuffer + lChannelDataSize;
            mRemoteMap.readFromBuffer(lRemoteData, lRemaining);
        }
        consolidateOneWayProfileSequences();
    }
    else if (lVersion == 5 || lVersion == 4)
    {
        if (iSize < kFlashHeaderV5)
            return;

        uint8_t lSysKey[16];
        for (uint8_t k = 0; k < 16; k++)
            lSysKey[k] = openknx.flash.readByte();
        mController.setSystemKey(lSysKey);

        uint8_t lCount = openknx.flash.readByte();
        logDebugP("Reading %d channels from flash (v%d)", lCount, lVersion);

        const uint8_t lReadCount = clampFlashRecordCount(lCount, mNumChannels, iSize, kFlashHeaderV5, kFlashRecordV5);
        if (lReadCount != lCount)
            logDebugP("Flash v%d channel count clamped from %d to %d", lVersion, lCount, lReadCount);

        for (uint8_t i = 0; i < lReadCount; i++)
        {
            uint8_t lIdx = openknx.flash.readByte();
            uint8_t lFlags = openknx.flash.readByte();
            uint32_t lNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                               ((uint32_t)openknx.flash.readByte() << 8) |
                               (uint32_t)openknx.flash.readByte();
            uint8_t lKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lKey[k] = openknx.flash.readByte();

            if ((lFlags & 0x01) && lIdx < mNumChannels)
            {
                mChannels[lIdx]->setNodeId(lNodeId);
                mChannels[lIdx]->setEncryptionKey(lKey);
            }
        }

        // v5: read remote map after channel data
        if (lVersion == 5)
        {
            uint16_t lChannelDataSize = kFlashHeaderV5 + static_cast<uint16_t>(lReadCount) * kFlashRecordV5;
            uint16_t lRemaining = (iSize > lChannelDataSize) ? (iSize - lChannelDataSize) : 0;
            if (lRemaining > 0 && lRemaining <= IOHC_REMOTE_MAP_FLASH_SIZE)
            {
                const uint8_t *lRemoteData = iBuffer + lChannelDataSize;
                mRemoteMap.readFromBuffer(lRemoteData, lRemaining);
            }
        }
    }
    else if (lVersion == 3)
    {
        if (iSize < kFlashHeaderV5)
            return;

        // Version 3: system key + channel data + scene data.
        // Scene positions are no longer restored from private flash. ETS parameters are the source of truth.
        uint8_t lSysKey[16];
        for (uint8_t k = 0; k < 16; k++)
            lSysKey[k] = openknx.flash.readByte();
        mController.setSystemKey(lSysKey);

        uint8_t lCount = openknx.flash.readByte();
        logDebugP("Reading %d channels from flash (v3, migrating scene config to ETS)", lCount);

        const uint8_t lReadCount = clampFlashRecordCount(lCount, mNumChannels, iSize, kFlashHeaderV5, kFlashRecordV3);
        if (lReadCount != lCount)
            logDebugP("Flash v3 channel count clamped from %d to %d", lCount, lReadCount);

        for (uint8_t i = 0; i < lReadCount; i++)
        {
            uint8_t lIdx = openknx.flash.readByte();
            uint8_t lFlags = openknx.flash.readByte();
            uint32_t lNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                               ((uint32_t)openknx.flash.readByte() << 8) |
                               (uint32_t)openknx.flash.readByte();
            uint8_t lKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lKey[k] = openknx.flash.readByte();

            for (uint8_t s = 0; s < 64; s++)
                openknx.flash.readByte();

            if ((lFlags & 0x01) && lIdx < mNumChannels)
            {
                mChannels[lIdx]->setNodeId(lNodeId);
                mChannels[lIdx]->setEncryptionKey(lKey);
            }
        }
    }
    else if (lVersion == 2)
    {
        if (iSize < kFlashHeaderV5)
            return;

        // Version 2: system key + channel data (no scenes — migration)
        uint8_t lSysKey[16];
        for (uint8_t k = 0; k < 16; k++)
            lSysKey[k] = openknx.flash.readByte();
        mController.setSystemKey(lSysKey);

        uint8_t lCount = openknx.flash.readByte();
        logDebugP("Reading %d channels from flash (v2, migrating to v3)", lCount);

        const uint8_t lReadCount = clampFlashRecordCount(lCount, mNumChannels, iSize, kFlashHeaderV5, kFlashRecordV5);
        if (lReadCount != lCount)
            logDebugP("Flash v2 channel count clamped from %d to %d", lCount, lReadCount);

        for (uint8_t i = 0; i < lReadCount; i++)
        {
            uint8_t lIdx = openknx.flash.readByte();
            uint8_t lFlags = openknx.flash.readByte();
            uint32_t lNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                               ((uint32_t)openknx.flash.readByte() << 8) |
                               (uint32_t)openknx.flash.readByte();
            uint8_t lKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lKey[k] = openknx.flash.readByte();

            if ((lFlags & 0x01) && lIdx < mNumChannels)
            {
                mChannels[lIdx]->setNodeId(lNodeId);
                mChannels[lIdx]->setEncryptionKey(lKey);
            }
        }
    }
    else if (lVersion == 1)
    {
        if (iSize < kFlashHeaderV1)
            return;

        // Version 1: legacy format without system key
        uint8_t lCount = openknx.flash.readByte();
        logDebugP("Reading %d channels from flash (v1, migrating)", lCount);

        const uint8_t lReadCount = clampFlashRecordCount(lCount, mNumChannels, iSize, kFlashHeaderV1, kFlashRecordV5);
        if (lReadCount != lCount)
            logDebugP("Flash v1 channel count clamped from %d to %d", lCount, lReadCount);

        for (uint8_t i = 0; i < lReadCount; i++)
        {
            uint8_t lIdx = openknx.flash.readByte();
            uint8_t lFlags = openknx.flash.readByte();
            uint32_t lNodeId = ((uint32_t)openknx.flash.readByte() << 16) |
                               ((uint32_t)openknx.flash.readByte() << 8) |
                               (uint32_t)openknx.flash.readByte();
            uint8_t lKey[16];
            for (uint8_t k = 0; k < 16; k++)
                lKey[k] = openknx.flash.readByte();

            if ((lFlags & 0x01) && lIdx < mNumChannels)
            {
                mChannels[lIdx]->setNodeId(lNodeId);
                mChannels[lIdx]->setEncryptionKey(lKey);
            }
        }
    }
    else
    {
        logDebugP("Unknown flash version %d", lVersion);
    }

    applyOneWayControllerConfiguration();
}

// --- Serial console ---

const char *IoHomecontrol::batteryDiagnosticBlockReason(IoHomecontrolChannel *channel) const
{
    if(!channel)return "channel";
    if(channel->batteryDiagnosticMode()!=2)return "diagnostics";
    if(channel->is1W())return "not_2w";
    if(!channel->isPaired())return "not_paired";
    if(channel->batteryMonitoring()!=2)return "channel_disabled_or_suspended";
    if(mController.twoWayIdentityCollision())return "identity_collision";
    if(mCommissioningJob.active())return "commissioning";
    if(mRadioDiagnostic.active)return "radio_diagnostic";
    if(mMetadataRefreshActive)return "metadata";
    if(!mController.idleForManagedOperation())return "radio";
    return nullptr;
}

void IoHomecontrol::serviceBatteryDiagnostic()
{
    auto &pending=mPendingBatteryDiagnostic;
    if(pending.channel==0xFF)return;
    auto *channel=getChannel(pending.channel);
    if(!channel||channel->getNodeId()!=pending.node||channel->productContextRevision()!=pending.revision) {
        logInfoP("Battery diagnostic cancelled: identity_changed");pending={};return;
    }
    if(millis()-pending.startedMs>=10000UL) {
        logInfoP("Battery diagnostic expired: guard=%s; no RF sent",
            batteryDiagnosticBlockReason(channel)?batteryDiagnosticBlockReason(channel):"resource_sequence");pending={};return;
    }
    if(static_cast<int32_t>(millis()-pending.nextMs)<0)return;
    pending.nextMs=millis()+250UL;
    const char *reason=batteryDiagnosticBlockReason(channel);
    if(reason) {
        if(std::strcmp(reason,"commissioning")&&std::strcmp(reason,"radio_diagnostic")&&
           std::strcmp(reason,"metadata")&&std::strcmp(reason,"radio")) {
            logInfoP("Battery diagnostic cancelled: guard=%s",reason);pending={};
        }
        return;
    }
    const bool queued=pending.action==0?mController.requestBatteryObjects(channel):mController.requestBatteryPrivate(channel,pending.action);
    if(queued){logInfoP("Battery diagnostic submitted ch=%u action=%u; support/result pending authenticated response, RAW / UNIT UNKNOWN",pending.channel+1,pending.action);pending={};}
}

void IoHomecontrol::showHelp()
{
    // Always show help (even when KNX not configured) so users can see
    // available IOHC commands on all builds.

    openknx.console.printHelpLine("iohc help", "Show io-homecontrol commands");
    openknx.console.printHelpLine("iohc probe CH status_mp_fp", "Raw read-only KLF MP/FP probe; reply is not interpreted");
    openknx.console.printHelpLine("iohc favorite clear CH confirm-sunea", "Clear the favourite on an opted-in Somfy Sunea; verify with a separate read");
    openknx.console.printHelpLine("iohc limitation CH min|max|refresh|status|entry40|entry00|entry01", "Read-only MP limits; opt-in ETS; provisional response fields");
    openknx.console.printHelpLine("iohc priority read NODE LEVEL", "Read priority 0..7; bounded expiry refresh; no lock write");
    openknx.console.printHelpLine("iohc product context NODE MODE", "Read defaults min(6)/max(7)/current alias(9); no physical-unit inference");
    openknx.console.printHelpLine("iohc product read NODE INDEX", "Source-backed individual MP/FP GET, index 0..16; raw observations only");
    openknx.console.printHelpLine("iohc object read NODE PROVIDER KEY OFFSET SPAN", "Read allowlisted metadata; hex IDs, decimal offset/span; 30 s host budget");
    openknx.console.printHelpLine("iohc object status", "Raw transfer stage/token; no publication claim");
    openknx.console.printHelpLine("iohc object cancel TOKEN", "Cancel matching object read token");
    openknx.console.printHelpLine("iohc sensor monitor NODE INTERVAL_S DURATION_S", "Bounded raw sensor polling; interval 1..600 s, duration <=3600 s, disabled by default");
    openknx.console.printHelpLine("iohc sensor monitor-stop NODE | monitor-status NODE", "Stop future polls / inspect host session; no subscription or physical units");
    openknx.console.printHelpLine("iohc garage stored-partial CHANNEL", "Explicit garage stored opening test; physical motion, one attempt");
    openknx.console.printHelpLine("iohc window main-only CHANNEL on|off", "Volatile qualified VELUX Window option; no immediate RF");
    openknx.console.printHelpLine("iohc remote settle GROUP MASK QUIET_MS", "Volatile explicit channel group; mask hex; 0 disables");
    openknx.console.printHelpLine("iohc sensor light-raw CHANNEL", "Local authenticated raw light sample; unit UNKNOWN; no RF");
    openknx.console.printHelpLine("iohc sensor subscribe-default NODE BACKBONE", "Expert: write recovered default subscription; both addresses hex, peer acceptance unqualified");
    openknx.console.printHelpLine("iohc sensor info NODE", "Read paired sensor information with 8B FF; no subscription write");
    openknx.console.printHelpLine("iohc sensor read NODE", "Read paired sensor status; preserve unknown physical units");
    openknx.console.printHelpLine("iohc 2wrecovery status", "Checked network identity/bindings persistence status; failure blocks 2W TX");
    openknx.console.printHelpLine("iohc 1wrecovery resync CH NODE LAST_USED confirm", "Forward-only durable counter recovery for this identity; decimal counter");
    openknx.console.printHelpLine("iohc 1wrecovery status", "Durable sequence fault; never rolls counters back");
    openknx.console.printHelpLine("iohc status", "Show all channel status");
    openknx.console.printHelpLine("iohcNN status", "Show channel NN detail");
    openknx.console.printHelpLine("iohcNN pair [ADDR]", "Start pairing; 1W ADDR is optional/binding only");
    openknx.console.printHelpLine("iohcNN pair1w [ADDR] announce-only|add-only|announce-add|remove|remove-add", "Explicit 1W mode; ADDR optional");
    openknx.console.printHelpLine("iohcNN pair1w receive|copy [SEC]", "Clone original remote: capture its key from the 'copy remote' procedure");
    openknx.console.printHelpLine("iohcNN pair1w stop|status", "Stop or show the 1W key-receive (clone) state");
    openknx.console.printHelpLine("iohcNN bind1w ADDR", "Bind/rebind a 1W broadcast profile to an actuator node");
    openknx.console.printHelpLine("iohcNN remove1w [ADDR]", "Shortcut for: pair1w [ADDR] remove");
    openknx.console.printHelpLine("iohc 1w wake [0|300..1000]", "Opt-in Somfy/unknown wake-first burst (515 ms upstream profile, 0 legacy)");
    openknx.console.printHelpLine("iohc keyimport controller-pull CH HUB MEMBER", "Explicit pull to an empty channel; requires a known member's cryptographic proof");
    openknx.console.printHelpLine("iohc keyimport controller-status|controller-cancel", "Inspect or wipe the temporary import session; never displays keys");
    openknx.console.printHelpLine("iohc keyimport controller-commit SESSION", "Commit only a verified current session; preserve gateway and assigned devices");
    openknx.console.printHelpLine("iohcNN pair2w-exp MODE [ADDR]", "Diagnostic-only 2W pairing mode: discovery-confirm|launch-key|pull-key|pull-atlantic");
    openknx.console.printHelpLine("iohc pair cancel", "Cancel ongoing pairing");
    openknx.console.printHelpLine("iohc pairdiag on|off|status", "Verbose pairing/discovery diagnostics");
    openknx.console.printHelpLine("iohc 2wdiag version auto|3", "Runtime queued-2W bench override; no automatic negotiation");
    openknx.console.printHelpLine("iohc 2wdiag power auto|always|low", "Runtime-only 2W power-class override");
    openknx.console.printHelpLine("iohc 2wdiag preamble auto|N|Nms", "Runtime-only directed 2W START preamble override");
    openknx.console.printHelpLine("iohc 2wdiag wake-preamble auto|N|Nms", "Runtime low-power wake length; default 1024 bytes");
    openknx.console.printHelpLine("iohc 2wdiag wake on|off", "Experimental per-attempt low-power wake preamble belief");
    openknx.console.printHelpLine("iohc 2wdiag discovery FIELD VALUE", "Override discovery command/dest/ACK/LOW_POWER/preamble independently");
    openknx.console.printHelpLine("iohc 2wdiag status|reset", "Show or clear runtime-only 2W overrides");
#if defined(RADIO_SX1276)
    openknx.console.printHelpLine("iohc radio evidence", "Last FIFO-read timestamp/CRC/overflow/frequency evidence; no peer acceptance claim");
    openknx.console.printHelpLine("iohc radio fskbw RX_HZ AFC_HZ", "Runtime only: 41667|50000|62500|83333|100000; defaults 41667/41667");
#endif
#if defined(RADIO_SX1262)
    openknx.console.printHelpLine("iohc radio rxbw KHZ", "Runtime SX1262 RX bandwidth: 39.0..187.2; default 117.3");
#endif
    openknx.console.printHelpLine("iohcNN unpair", "Remove pairing for channel NN");
    openknx.console.printHelpLine("iohc discover", "Broadcast discovery, list devices");
    openknx.console.printHelpLine("iohc discover spe", "Encrypted SPE/sub-device discovery");
    openknx.console.printHelpLine("iohc metadata refresh NODE", "Refresh name, GI1 and GI2 for a paired 2W node (hex)");
    openknx.console.printHelpLine("iohc polls pause SECONDS|resume|status", "Bounded volatile background-poll quiet period; no duty reset");
    openknx.console.printHelpLine("iohc keyimport diag|scan|verify NODE_HEX", "Read-only summary, existing-key SPE scan, or bounded directed verification");
    openknx.console.printHelpLine("iohc keyimport status|candidates|trace", "Show import evidence and verification state");
#if defined(IOHC_STANDALONE_DIAG) && IOHC_STANDALONE_DIAG
    openknx.console.printHelpLine("iohc keyimport assign RESULT_INDEX CHANNEL", "Assign verified import result to standalone channel 1 (no overwrite)");
    openknx.console.printHelpLine("iohc01 stop", "Stop the paired diagnostic actuator using the existing 2W STOP command");
#endif
    openknx.console.printHelpLine("iohc discovery trace", "Show discovery reliability counters");
    openknx.console.printHelpLine("iohc discovery listen [MS|default]", "Runtime-only override; default follows destination/LOW_POWER timing");
    openknx.console.printHelpLine("iohc codec heating RAW16", "Offline heating level; unknown enum rejected");
    openknx.console.printHelpLine("iohc codec siren SOUND16 OPTIONS16", "Offline sequence fields; retain reserved option codes");
    openknx.console.printHelpLine("iohc codec modes heatpump|atlantic-dhw FP15 FP16", "Offline product-specific mode pairs, unknown bits retained");
    openknx.console.printHelpLine("iohc codec temp PRODUCT INDEX RAW16 [MIN_CK MAX_CK [COMFORT_RAW]]", "Offline product conversion; explicit product, index0=MP, no RF TX");
    openknx.console.printHelpLine("iohc fp read NODE 1[,2,3]", "Raw FP diagnostic; only single FP1-FP3 transmits");
    openknx.console.printHelpLine("iohc fp raw NODE INDEX RAW16", "Expert single-attempt FP write; only FP1-FP3 transmits");
    openknx.console.printHelpLine("iohc autospe on|off|status", "Runtime post-pair SPE discovery");
    openknx.console.printHelpLine("iohc extract preamble cold|response auto|N", "Runtime-only key-extraction preamble override");
    openknx.console.printHelpLine("iohcNN identify 2", "Bounded VELUX 4/1 experiment; STOP recovers jog");
    openknx.console.printHelpLine("iohc execute ADDR short HH HH HH HH HH HH", "Send exact 6-byte diagnostic 2W Execute payload");
    openknx.console.printHelpLine("iohc execute ADDR extended HH HH HH HH HH HH HH HH", "Send exact 8-byte diagnostic 2W Execute payload");
    openknx.console.printHelpLine("iohcNN probe TYPE [HH]", "2W probes: private-fn/private-sub/status-ext/status-ext-fn6/status-ext-fn9/info1/info2");
    openknx.console.printHelpLine("iohcNN send PP", "Send position PP% to channel NN");
    openknx.console.printHelpLine("iohcNN send1wbtn up|down|stop|my|prog|release|stop2", "Send 1W remote button command");
    openknx.console.printHelpLine("iohcNN raw1w HEX", "Send raw 1W button code, e.g. 0000/00FE/00FF");
    openknx.console.printHelpLine("iohcNN execraw HEX", "Send exact raw 1W Execute payload before seq/HMAC");
    openknx.console.printHelpLine("iohcNN set1w", "Mark channel NN as 1W (one-way)");
    openknx.console.printHelpLine("iohcNN set2w", "Mark channel NN as 2W (two-way)");
    openknx.console.printHelpLine("iohc 1wctrl status", "Show the effective 1W controller profile of all 1W channels");
    openknx.console.printHelpLine("iohcNN 1wctrl [ADDR HEX32 [MFG]]", "Show or set the effective channel 1W controller profile");
    openknx.console.printHelpLine("iohcNN 1wctrl reuse2w [MFG]", "Diagnostic only: copy the 2W identity into the 1W profile");
    openknx.console.printHelpLine("iohcNN 1wqr QRHEX", "Import a Situo QR controller identity into the effective channel profile");
    openknx.console.printHelpLine("iohcNN 1wnew", "Generate a new own 1W controller profile for an unpaired channel");
    openknx.console.printHelpLine("iohc 1wtype TYPE", "Set default 1W type: 0=All/rspaargaren default, 2=shutter, 3=awning");
    openknx.console.printHelpLine("iohcNN 1wmfg ID", "Set manufacturer of the effective channel 1W profile");
    openknx.console.printHelpLine("iohcNN pair1w-type ADDR TYPE", "1W pair with explicit broadcast type");
    openknx.console.printHelpLine("iohcNN send1w-type open|close|stop|vent|force [TYPE]", "Send 1W Execute with explicit broadcast type");
    openknx.console.printHelpLine("iohcNN 1wacei [HH]", "Show/set 1W Execute ACEI (priority) byte, e.g. 61 for Velux");
    openknx.console.printHelpLine("iohcNN cozy temp TT", "Set thermostat temp (TT=tenths, 70-280)");
    openknx.console.printHelpLine("iohcNN cozy mode MM", "Request raw Atlantic mode 0/1/2/4 with readback");
    openknx.console.printHelpLine("iohcNN cozy detection 0/1", "Enable/disable window detection (0106), never sensor state");
    openknx.console.printHelpLine("iohcNN cozy poweron", "Read opaque 012C list; no power writer");
    openknx.console.printHelpLine("iohcNN cozy midnight", "Read opaque 0130 block; no clock writer");
    openknx.console.printHelpLine("iohc remote list", "List tracked remotes");
    openknx.console.printHelpLine("iohc remote add ADDR NAME", "Add remote (hex addr)");
    openknx.console.printHelpLine("iohc remote del ADDR", "Remove remote");
    openknx.console.printHelpLine("iohc remote link ADDR DEV", "Link device to remote");
    openknx.console.printHelpLine("iohc remote unlink ADDR DEV", "Unlink device from remote");
    openknx.console.printHelpLine("iohc remote observed", "Show observed addresses");
    openknx.console.printHelpLine("iohc dynamic CH status|read", "Protocol-v4 raw capability objects 8100/8103");
    openknx.console.printHelpLine("iohc event trace on|off", "Trace owned-node RF payloads; event schema unresolved");
    openknx.console.printHelpLine("iohc 2wtrace [clear|csv]", "Dump bounded 2W TX/RX identity and timing evidence (no keys/auth bytes)");
    openknx.console.printHelpLine("iohc heating pair CHANNEL [PAIRNODE]", "Atlantic production workflow; explicit verified assignment remains separate");
    openknx.console.printHelpLine("iohc heating home|away CHANNEL", "AGILIA only: model confirmation and private-heating enable required; ACK is not occupancy");
    openknx.console.printHelpLine("iohc heating presence-cancel CHANNEL", "Cancel pending Home/Away without replay; already sent RF cannot be undone");
    openknx.console.printHelpLine("iohc heating read NODE REGISTER", "Read-only Atlantic 52/1 register; paired per-channel key only");
    openknx.console.printHelpLine("iohc heating status CHANNEL", "Measured heating values, provenance and staged Atlantic session");
    openknx.console.printHelpLine("iohc heating refresh CHANNEL", "Stagger seven private reads; no default cyclic polling");
    openknx.console.printHelpLine("iohc heating poll CHANNEL SECONDS", "Runtime poll interval: 0=off, minimum 60; quota may delay reads");
    openknx.console.printHelpLine("iohc heating scan|cancel", "Bounded deduplicated saved-heater-key scans / discard temporary acquisition");
    openknx.console.printHelpLine("iohc heating assign CHANNEL SESSION", "Explicitly persist verified heater to selected EMPTY channel; back up ETS first");
    openknx.console.printHelpLine("iohc battery CH status|probe|probe09|objects", "Battery evidence and manual raw reads (Extended diagnostics)");
    openknx.console.printHelpLine("iohc event CH status|clear", "Last authenticated device event (raw, session-only, local console)");
    openknx.console.printHelpLine("iohc sniff start [S]", "Start passive key sniff for S seconds");
    openknx.console.printHelpLine("iohc sniff stop|status|clear", "Manage passive key sniff result");
    openknx.console.printHelpLine("iohc extract start [S]", "Arm active key extraction for S seconds");
    openknx.console.printHelpLine("iohc extract stop|status|clear", "Manage active key extraction result");
    openknx.console.printHelpLine("iohc gateway on", "Enable fake gateway mode (respond to device pairing)");
    openknx.console.printHelpLine("iohc gateway off", "Disable fake gateway mode");
    openknx.console.printHelpLine("iohc gateway status", "Show gateway mode status and paired devices");
    openknx.console.printHelpLine("iohc gateway node ADDR", "Set gateway node ID (hex, default=0x112233)");
    openknx.console.printHelpLine("iohc gateway key HEX32", "Set gateway stack key (32 hex chars)");
    openknx.console.printHelpLine("iohc gateway clear", "Clear all paired devices in gateway mode");
    openknx.console.printHelpLine("iohc scan start", "Start passive network scan (0x30/0x32 key payloads are redacted)");
    openknx.console.printHelpLine("iohc scan stop", "Stop network scan");
    openknx.console.printHelpLine("iohc radio timing on|off|dump", "Gated SX1276 MCU trace; idle only, dump stops recording");
    openknx.console.printHelpLine("iohc scan dump", "Dump captured packets with key payload redaction");
    openknx.console.printHelpLine("iohc scan stats", "Show per-node statistics");
    openknx.console.printHelpLine("iohc duty status|limits|mode status", "Per-band conservative airtime accounting and access mode");
    openknx.console.printHelpLine("iohc duty debug on CONFIRM_SHIELDED_BENCH", "Debug builds always bypass RF limits; release builds remain limited");
    openknx.console.printHelpLine("iohc duty debug off|reset-debug", "Reset policy; debug RF bypass remains active; accounting retained");
    openknx.console.printHelpLine("iohc radio", "Show radio health summary");
#if defined(RADIO_SX1262)
    openknx.console.printHelpLine("iohc radio txtest", "Send a minimal SX1262 TX test payload");
    openknx.console.printHelpLine("iohc radio sweep [N]", "TX self-test on all 3 io-homecontrol frequencies");
    openknx.console.printHelpLine("iohc radio soak [S]", "Time-budgeted TX soak on all 3 io-homecontrol frequencies");
    openknx.console.printHelpLine("iohc radio raw", "Show raw SX1262 register readback");
#else
    openknx.console.printHelpLine("iohc radio txtest", "Send a minimal SX1276 TX test payload (SPI TX)");
    openknx.console.printHelpLine("iohc radio txlen LEN [B]", "SX1276 TX test with LEN bytes, optional first byte B hex");
    openknx.console.printHelpLine("iohc radio txpre PRE LEN [B]", "SX1276 TX test with preamble symbols, LEN bytes, optional first byte B");
    openknx.console.printHelpLine("iohc radio txraw HEX", "SX1276 TX test with exact raw hex payload");
    openknx.console.printHelpLine("iohc radio sweep [N]", "TX self-test on all 3 io-homecontrol frequencies");
    openknx.console.printHelpLine("iohc radio soak [S]", "Time-budgeted TX soak on all 3 io-homecontrol frequencies");
    openknx.console.printHelpLine("iohc radio raw", "Show basic SX1276 register readback (SPI test)");
#endif
    openknx.console.printHelpLine("iohc proto selftest", "In-memory frame/crypto self-test");
}

bool IoHomecontrol::processCommand(const std::string iCmd, bool iDebugKo)
{
#if defined(IOHC_STANDALONE_DIAG) && IOHC_STANDALONE_DIAG
    if(!knx.configured()&&iCmd.rfind("iohc",0)==0&&!mStandaloneStartupReady) {
        logInfoP("Standalone startup/identity restore not ready yet");return true;
    }
#endif
    if(iCmd=="iohc radio timing on" || iCmd=="iohc radio timing off" || iCmd=="iohc radio timing dump") {
        if(iDebugKo) {logInfoP("Radio timing requires local console");return true;}
        if(iCmd=="iohc radio timing dump") mController.printRadioTiming();
        else logInfoP("Radio timing %s",mController.configureRadioTiming(iCmd=="iohc radio timing on") ? "configured (MCU timestamps only)" : "unavailable or busy");
        return true;
    }
    if(iCmd.rfind("iohc duty ",0)==0) {
        if(iCmd=="iohc duty status"||iCmd=="iohc duty limits"||iCmd=="iohc duty mode status")mController.printDutyStatus();
        else if(iCmd=="iohc duty debug off"||iCmd=="iohc duty reset-debug") {
            mController.disableDebugDuty();logInfoP("RF mode=%s; accounting history retained",mController.debugRfLimitsBypassed()?"BenchUnlimited (debug build; limits remain bypassed)":"DutyLimited");
        } else if(iCmd=="iohc duty mode qualified") {
            mController.qualifiedDuty();logInfoP("QualifiedPoliteAccess denied: no PHY/region qualification; build RF policy retained");
        } else if(iCmd=="iohc duty debug on CONFIRM_SHIELDED_BENCH"&&!iDebugKo) {
            logInfoP("%s",mController.enableBenchDuty(true)?"SHIELDED BENCH ONLY - RF duty/CCA/LBT/quotas bypassed; no expiry; accounting/protocol/authentication/collision guards retained":"RF bench debug unavailable in this build");
        } else logInfoP("RF debug denied: console command, debug build and CONFIRM_SHIELDED_BENCH required");
        return true;
    }
    if(iCmd=="iohc event trace on"||iCmd=="iohc event trace off") {
        mController.setDynamicEventTrace(iCmd=="iohc event trace on");
        logInfoP("Dynamic raw event tracing %s",iCmd=="iohc event trace on"?"enabled":"disabled");return true;
    }
    if(iCmd.rfind("iohc dynamic ",0)==0) {
        unsigned index=0;char action[16]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc dynamic %u %15s %c",&index,action,&extra)!=2||index<1||index>mNumChannels) {
            logInfoP("Usage: iohc dynamic CHANNEL status|read");return true;
        }
        if(!std::strcmp(action,"status"))mController.printDynamicActuatorStatus(index-1);
        else if(!std::strcmp(action,"read"))logInfoP("Dynamic capability reads queued=%u",mController.requestDynamicCapabilities(mChannels[index-1]));
        else logInfoP("Usage: iohc dynamic CHANNEL status|read");
        return true;
    }
    if(iCmd.rfind("iohc atlantic-poll ",0)==0) {
        if(iDebugKo){logInfoP("Atlantic polling requires local console");return true;}
        unsigned index=0,seconds=0;char extra=0;
        if(sscanf(iCmd.c_str(),"iohc atlantic-poll %u %u %c",&index,&seconds,&extra)!=2||index<1||index>mNumChannels||seconds>65535){logInfoP("Usage: iohc atlantic-poll CHANNEL SECONDS (0=off; Adelis >=60, Calypso >=300)");return true;}
        logInfoP("Atlantic diagnostic polling configured=%u volatile read-only opt-in",mController.configureAtlanticPoll(mChannels[index-1],seconds));return true;
    }
    if (iCmd.rfind("iohc radiator-target ", 0) == 0) {
        if (iDebugKo) { logInfoP("Radiator target control requires local console"); return true; }
        using IoHomeAtlanticRead::Model;
        unsigned channel = 0, tenths = 0;
        char model[8]{}, confirm[24]{}, extra = 0;
        const int fields = sscanf(iCmd.c_str(), "iohc radiator-target %u %7s %u %23s %c",
                                  &channel, model, &tenths, confirm, &extra);
        const Model selection = !std::strcmp(model, "hekla") ? Model::Hekla :
            !std::strcmp(model, "emotion") ? Model::Emotion : Model::Raw;
        const bool persistent = !std::strcmp(confirm, "confirm-persistent");
        const bool queued = fields == 4 && channel >= 1 && channel <= mNumChannels && tenths <= 280 &&
            (persistent || !std::strcmp(confirm, "confirm-temporary")) &&
            mController.startRadiatorTarget(mChannels[channel-1], selection, tenths, persistent);
        logInfoP("Radiator target: %s", queued ? "queued for fresh model, programme and readback checks" :
            "blocked; use iohc radiator-target CH hekla|emotion TENTHS confirm-temporary|confirm-persistent");
        return true;
    }
    if (iCmd.rfind("iohc allure ", 0) == 0) {
        if (iDebugKo) { logInfoP("Allure configuration requires local console"); return true; }
        unsigned channel = 0;
        int icon = 0, minimum = 0, maximum = 0;
        char action[12]{}, extra = 0;
        const int fields = sscanf(iCmd.c_str(), "iohc allure %u %11s %c", &channel, action, &extra);
        bool queued = false;
        if (channel >= 1 && channel <= mNumChannels && !std::strcmp(action, "read") && fields == 2) {
            queued = mController.requestAllureStatus(mChannels[channel-1]);
        } else if (channel >= 1 && channel <= mNumChannels && !std::strcmp(action, "clock-sync")) {
            char mode[4]{}, confirm[16]{};
            const int syncFields = sscanf(iCmd.c_str(), "iohc allure %*u clock-sync %3s %15s %c", mode, confirm, &extra);
            const bool off = syncFields == 1 && !std::strcmp(mode, "off");
            const bool on = syncFields == 2 && !std::strcmp(mode, "on") && !std::strcmp(confirm, "confirm-allure");
            logInfoP("Allure clock sync configured=%u (disabled on reboot)",
                     (on || off) && mController.configureAllureClockSync(mChannels[channel-1], on));
            return true;
        } else if (channel >= 1 && channel <= mNumChannels && !std::strcmp(action, "forecast")) {
            char confirm[16]{};
            if (sscanf(iCmd.c_str(), "iohc allure %*u forecast %d %d %d %15s %c",
                       &icon, &minimum, &maximum, confirm, &extra) == 4 && !std::strcmp(confirm, "confirm-allure"))
                queued = mController.startAllureForecast(mChannels[channel-1], icon, minimum, maximum);
        }
        logInfoP("Allure 3 G: %s", queued ? "queued for authenticated model and register checks" :
            "blocked; use iohc allure CH read or CH forecast ICON MIN MAX confirm-allure");
        return true;
    }
    if (iCmd.rfind("iohc adelis-duration ", 0) == 0 || iCmd.rfind("iohc adelis-run ", 0) == 0) {
        if (iDebugKo) { logInfoP("Adelis 2 M run control requires local console"); return true; }
        const bool configure = iCmd.rfind("iohc adelis-duration ", 0) == 0;
        unsigned channel = 0;
        char preset[8]{}, duration[8]{}, confirm[24]{}, extra = 0;
        const char *args = iCmd.c_str() + (configure ? sizeof("iohc adelis-duration ") - 1 : sizeof("iohc adelis-run ") - 1);
        const int fields = sscanf(args, "%u %7s %7s %23s %c", &channel, preset, duration, confirm, &extra);
        auto *device = channel >= 1 && channel <= mNumChannels ? mChannels[channel-1] : nullptr;
        bool handled = false;
        IoHomeAdelis::RunRegisters registers{};
        const uint8_t mode = !std::strcmp(preset, "boost") ? 1 : !std::strcmp(preset, "drying") ? 2 : 0;
        if (device && fields == 4 && IoHomeAdelis::mixedRunRegisters(mode, registers)) {
            const bool saved = !std::strcmp(duration, "saved");
            char *end = nullptr;
            const auto parsed = std::strtoul(duration, &end, 10);
            const bool numeric = duration[0] >= '0' && duration[0] <= '9' && *end == '\0' && parsed <= registers.maximum;
            uint8_t minutes = numeric ? parsed : 0;
            const bool startNew = !std::strcmp(confirm, "confirm-max-start");
            const bool run = !configure && (startNew || !std::strcmp(confirm, "confirm-active"));
            const bool store = configure && numeric && !std::strcmp(confirm, "confirm-adelis");
            if ((run && saved) || store) {
#ifdef ESP32
                const auto peer = device->getNodeId();
                const auto gateway = mController.getOwnNodeId();
                if (device->isPaired() && !device->is1W() && peer && gateway &&
                    device->selectedHeatingModel() == IoHomeAdelis::HeatingModel::AdelisMixed &&
                    IoHomeAdelis::identity(device->getProtocolIdentity(), peer)) {
                    Preferences prefs;
                    if (prefs.begin("iohcdryer", !store)) {
                        char key[12];
                        snprintf(key, sizeof(key), "c%02u", channel);
                        const uint64_t binding = (uint64_t(gateway) << 40) | (uint64_t(peer) << 16);
                        const uint64_t old = prefs.getULong64(key, 0);
                        uint64_t value = (old & ~uint64_t(0xFFFF)) == binding ? old : binding;
                        const unsigned shift = (mode - 1) * 8;
                        if (store) {
                            value = (value & ~(uint64_t(0xFF) << shift)) | (uint64_t(minutes) << shift);
                            handled = value == old || prefs.putULong64(key, value) == sizeof(value);
                        } else {
                            minutes = (value >> shift) & 0xFF;
                        }
                        prefs.end();
                    }
                }
#endif
            }
            if (run && minutes)
                handled = mController.startAdelisMixedRun(device, mode, minutes, startNew);
        } else if (device && !configure &&
                   sscanf(args, "%u stop %23s %c", &channel, confirm, &extra) == 2 &&
                   !std::strcmp(preset, "stop") && !std::strcmp(confirm, "confirm-adelis")) {
            handled = mController.stopAdelisMixedRun(device);
        }
        if (configure)
            logInfoP("Adelis 2 M duration: %s", handled ? "saved locally (0 clears); no RF sent" :
                "blocked; use iohc adelis-duration CH boost|drying MIN confirm-adelis on a selected paired device");
        else
            logInfoP("Adelis 2 M run: %s", handled ? "queued for model and run checks" :
                "blocked; use iohc adelis-run CH boost|drying MIN|saved confirm-active|confirm-max-start, or CH stop confirm-adelis");
        return true;
    }
    if (iCmd.rfind("iohc malicio absence-status ", 0) == 0) {
        unsigned channel = 0;
        char extra = 0;
        const bool valid = sscanf(iCmd.c_str(), "iohc malicio absence-status %u %c", &channel, &extra) == 1 &&
            channel >= 1 && channel <= mNumChannels;
        logInfoP("Malicio absence status: %s", valid && mController.requestMalicioAbsenceStatus(mChannels[channel-1])
            ? "queued; see iohc registers status after readback" : "blocked; use iohc malicio absence-status CHANNEL");
        return true;
    }
    if (iCmd.rfind("iohc malicio absence ", 0) == 0) {
        if (iDebugKo) { logInfoP("Malicio absence requires local console"); return true; }
        unsigned channel = 0;
        char startText[17]{}, endText[17]{}, confirm[16]{}, extra = 0;
        IoHomeMalicioClock::CivilTime start, end;
        bool queued = false;
        if (sscanf(iCmd.c_str(), "iohc malicio absence %u %16s %16s %15s %c",
                   &channel, startText, endText, confirm, &extra) == 4 &&
            channel >= 1 && channel <= mNumChannels && !std::strcmp(confirm, "confirm-malicio") &&
            IoHomeMalicioClock::parseHour(startText, start) && IoHomeMalicioClock::parseHour(endText, end) &&
            openknx.time.isValid() && !openknx.time.isInaccurate()) {
            const auto time = openknx.time.getLocalTime();
            queued = mController.startMalicioAbsence(mChannels[channel-1], start, end,
                {time.year, time.month, time.day, time.hour, time.minute, time.second});
        }
        logInfoP("Malicio dated absence: %s", queued ? "queued for clock and date verification" :
            "blocked; use iohc malicio absence CHANNEL YYYY-MM-DDTHH:00 YYYY-MM-DDTHH:00 confirm-malicio");
        return true;
    }
    if (iCmd.rfind("iohc malicio cancel-absence ", 0) == 0) {
        if (iDebugKo) { logInfoP("Malicio absence cancellation requires local console"); return true; }
        unsigned channel = 0;
        char confirm[16]{}, extra = 0;
        const bool valid = sscanf(iCmd.c_str(), "iohc malicio cancel-absence %u %15s %c", &channel, confirm, &extra) == 2 &&
            channel >= 1 && channel <= mNumChannels && !std::strcmp(confirm, "confirm-malicio");
        logInfoP("Malicio absence cancellation: %s", valid && mController.cancelMalicioAbsence(mChannels[channel-1])
            ? "queued for model confirmation and readback" : "blocked; use iohc malicio cancel-absence CHANNEL confirm-malicio");
        return true;
    }
    if (iCmd.rfind("iohc malicio clock-sync ", 0) == 0) {
        if (iDebugKo) { logInfoP("Malicio clock sync requires local console"); return true; }
        unsigned channel = 0;
        char mode[16]{}, confirm[16]{}, extra = 0;
        const int fields = sscanf(iCmd.c_str(), "iohc malicio clock-sync %u %15s %15s %c", &channel, mode, confirm, &extra);
        const bool enable = fields == 3 && !std::strcmp(mode, "on") && !std::strcmp(confirm, "confirm-malicio");
        const bool disable = fields == 2 && !std::strcmp(mode, "off");
        const bool success = (enable || disable) && channel >= 1 && channel <= mNumChannels &&
            mController.configureMalicioClockSync(mChannels[channel-1], enable);
        logInfoP("Malicio clock sync: %s", success ? (enable ? "enabled until reboot" : "disabled") :
            "blocked; use iohc malicio clock-sync CHANNEL on confirm-malicio, or CHANNEL off");
        return true;
    }
    if (iCmd.rfind("iohc malicio clock ", 0) == 0) {
        if (iDebugKo) { logInfoP("Malicio clock requires local console"); return true; }
        unsigned channel = 0;
        char confirm[16]{}, extra = 0;
        bool queued = false;
        if (sscanf(iCmd.c_str(), "iohc malicio clock %u %15s %c", &channel, confirm, &extra) == 2 &&
            channel >= 1 && channel <= mNumChannels && !std::strcmp(confirm, "confirm-malicio") &&
            openknx.time.isValid() && !openknx.time.isInaccurate()) {
            const auto time = openknx.time.getLocalTime();
            queued = mController.startMalicioClock(mChannels[channel-1],
                {time.year, time.month, time.day, time.hour, time.minute, time.second});
        }
        logInfoP("Malicio clock: %s", queued ? "queued for model confirmation" :
            "blocked; requires valid KNX time and iohc malicio clock CHANNEL confirm-malicio");
        return true;
    }
    if (iCmd.rfind("iohc malicio target ", 0) == 0) {
        if (iDebugKo) { logInfoP("Malicio target requires local console"); return true; }
        unsigned channel = 0, target = 0;
        char confirm[16]{}, extra = 0;
        const bool valid = sscanf(iCmd.c_str(), "iohc malicio target %u %u %15s %c", &channel, &target, confirm, &extra) == 3 &&
            channel >= 1 && channel <= mNumChannels && (target == 50 || target == 60) && !std::strcmp(confirm, "confirm-malicio");
        logInfoP("Malicio target: %s", valid && mController.startMalicioTarget(mChannels[channel-1], target)
            ? "queued for model, range, mode and absence checks" : "blocked; usage: iohc malicio target CHANNEL 50|60 confirm-malicio");
        return true;
    }
    if(iCmd.rfind("iohc adelis ",0)==0||iCmd.rfind("iohc dhw ",0)==0) {
        if(iDebugKo){logInfoP("Typed Atlantic commands require local console");return true;}
        const bool adelis=iCmd.rfind("iohc adelis ",0)==0;unsigned index=0,value=0;char action[16]{},extra=0;
        const int fields=sscanf(iCmd.c_str(),adelis?"iohc adelis %u %15s %u %c":"iohc dhw %u %15s %u %c",&index,action,&value,&extra);
        if(index<1||index>mNumChannels||fields<2||fields>3){logInfoP("Usage: iohc adelis|dhw CHANNEL status|mode VALUE|temporary VALUE (Adelis)|target STEP (DHW)");return true;}
        auto *ch=mChannels[index-1];if(!ch)return true;
        if(adelis&&fields==2&&!std::strcmp(action,"refresh")){
            logInfoP("Adelis read-only refresh queued=%u; name-qualified curated reads, candidate registers remain raw",mController.startAdelisObservationRead(ch));return true;
        }
        if(fields==2&&!std::strcmp(action,"status")){if(mController.atlanticRegisterRead().channel!=index-1)logInfoP("No Atlantic job for requested channel");else mController.printAtlanticRegisterRead();return true;}
        bool queued=false;if(fields==3&&value<=255){
            if(adelis&&!std::strcmp(action,"mode"))queued=mController.startAdelisAction(ch,0x136,value);
            else if(adelis&&!std::strcmp(action,"temporary"))queued=mController.startAdelisAction(ch,0x13E,value);
            else if(!adelis&&!std::strcmp(action,"mode"))queued=mController.startDhwMode(ch,value);
            else if(!adelis&&!std::strcmp(action,"target"))queued=mController.startDhwTarget(ch,float(value));
        }
        logInfoP("Typed Atlantic state-changing job queued=%u; physical effect unknown until independent observation",queued);return true;
    }
    if(iCmd.rfind("iohc solar-poll ",0)==0) {
        if(iDebugKo){logInfoP("Solar polling requires local console");return true;}
        unsigned index=0,mask=0,seconds=0;char extra=0;
        if(sscanf(iCmd.c_str(),"iohc solar-poll %u %u %u %c",&index,&mask,&seconds,&extra)!=3||index<1||index>mNumChannels||mask>3||seconds>86400){
            logInfoP("Usage: iohc solar-poll CHANNEL MASK SECONDS (mask 1=sun,2=battery,3=both,0=off; minimum 900s)");return true;}
        logInfoP("Solar polling configured=%u volatile opt-in",mController.configureSolarPoll(mChannels[index-1],mask,seconds));return true;
    }
    if(iCmd.rfind("iohc solar ",0)==0) {
        if(iDebugKo){logInfoP("Solar sensor writes require local console");return true;}
        unsigned index=0;char action[16]{},confirm[24]{};char extra=0;
        const int fields=sscanf(iCmd.c_str(),"iohc solar %u %15s %23s %c",&index,action,confirm,&extra);
        if(index<1||index>mNumChannels||fields<2||fields>3){logInfoP("Usage: iohc solar CHANNEL enable CONFIRM_RS100_SOLAR|disable|sun|battery|status");return true;}
        auto *ch=mChannels[index-1];if(!ch)return true;
        if(!std::strcmp(action,"enable")&&fields==3&&!std::strcmp(confirm,"CONFIRM_RS100_SOLAR"))logInfoP("Solar sensor explicit enable=%u",mController.configureSolarSensor(ch,true));
        else if(fields!=2)logInfoP("Unexpected solar sensor arguments");
        else if(!std::strcmp(action,"disable"))logInfoP("Solar sensor disabled=%u",mController.configureSolarSensor(ch,false));
        else if(!std::strcmp(action,"status"))mController.printSolarSensor(index-1);
        else if(!std::strcmp(action,"sun")||!std::strcmp(action,"battery"))logInfoP("Solar sensor state-changing subscription queued=%u",mController.requestSolarSensor(ch,!std::strcmp(action,"sun")?0x2005:0x2001));
        else logInfoP("Unknown solar sensor action");return true;
    }
    if(iCmd.rfind("iohc pair-rx-channel ",0)==0) {
        if(iDebugKo){logInfoP("Experimental pairing requires local console");return true;}
        unsigned index=0,node=0;char confirm[8]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc pair-rx-channel %u %x %7s %c",&index,&node,confirm,&extra)!=3||index<1||index>mNumChannels||
           node>0xFFFFFF||std::strcmp(confirm,"CONFIRM")){logInfoP("Usage: iohc pair-rx-channel CHANNEL NODE CONFIRM (unpaired 2W only)");return true;}
        if(!commissioningCanStart()){logInfoP("Experimental pairing blocked by active owner");return true;}
        logInfoP("Experimental pairing started=%u; directed TX follows this peer's accepted discovery RX channel for this session",mController.startPairingOnDiscoveryChannel(index-1,node));return true;
    }
    if(iCmd.rfind("iohc challenge timing ",0)==0) {
        if(iDebugKo){logInfoP("Challenge timing requires local console");return true;}
        if(iCmd=="iohc challenge timing status")mController.printChallengeTiming();
        else if(iCmd=="iohc challenge timing on"||iCmd=="iohc challenge timing off")
            logInfoP("Challenge timing configured=%u",mController.enableChallengeTiming(iCmd=="iohc challenge timing on"));
        else logInfoP("Usage: iohc challenge timing on|off|status");return true;
    }
    if(iCmd.rfind("iohc garage stored-partial ",0)==0) {
        if(iDebugKo){logInfoP("Stored partial requires local console");return true;}
        unsigned index=0;char extra=0;
        if(sscanf(iCmd.c_str(),"iohc garage stored-partial %u %c",&index,&extra)!=1||index<1||index>mNumChannels){
            logInfoP("Usage: iohc garage stored-partial CHANNEL (moves to drive-stored opening)");return true;}
        logInfoP("Drive-stored partial queued=%u; physical travel, not a percentage or programming operation",
                 mController.sendGarageStoredPartial(mChannels[index-1]));return true;
    }
    if(iCmd.rfind("iohc window main-only ",0)==0) {
        if(iDebugKo){logInfoP("Window main-only requires local console");return true;}
        unsigned index=0;char value[4]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc window main-only %u %3s %c",&index,value,&extra)!=2||index<1||index>mNumChannels||
           (std::strcmp(value,"on")&&std::strcmp(value,"off"))){logInfoP("Usage: iohc window main-only CHANNEL on|off");return true;}
        auto *channel=mChannels[index-1];logInfoP("Window main-only configured=%u volatile; no immediate RF",channel&&channel->setWindowMainOnly(!std::strcmp(value,"on")));return true;
    }
    if(iCmd.rfind("iohc remote settle-linked ",0)==0) {
        if(iDebugKo){logInfoP("Linked remote settling requires local console");return true;}
        unsigned quiet=0;char extra=0;
        if(sscanf(iCmd.c_str(),"iohc remote settle-linked %u %c",&quiet,&extra)!=1||quiet>30000){logInfoP("Usage: iohc remote settle-linked QUIET_MS (500..30000, 0 disables group 1)");return true;}
        logInfoP("Linked remote union configured=%u volatile; uses group 1",mController.configureLinkedRemoteSettling(quiet));return true;
    }
    if(iCmd.rfind("iohc remote settle ",0)==0) {
        if(iDebugKo){logInfoP("Remote settling requires local console");return true;}
        unsigned group=0,mask=0,quiet=0;char extra=0;
        if(sscanf(iCmd.c_str(),"iohc remote settle %u %x %u %c",&group,&mask,&quiet,&extra)!=3||group<1||group>4||mask>0xFFFF||quiet>30000){
            logInfoP("Usage: iohc remote settle GROUP HEX_CHANNEL_MASK QUIET_MS (groups 1..4, mask 0 disables)");return true;}
        logInfoP("Remote settling configured=%u volatile; no immediate RF",mController.configureRemoteSettling(group-1,mask,quiet));return true;
    }
    if(iCmd.rfind("iohc sensor light-raw",0)==0) {
        if(iDebugKo){logInfoP("Light raw requires local console");return true;}
        unsigned index=0;char extra=0;
        if(sscanf(iCmd.c_str(),"iohc sensor light-raw %u %c",&index,&extra)!=1||index<1||index>mNumChannels){
            logInfoP("Usage: iohc sensor light-raw CHANNEL");return true;
        }
        if(auto *channel=mChannels[index-1])channel->printLocalSensorSample();
        return true;
    }
    if(iCmd.rfind("iohc event ",0)==0) {
        if(iDebugKo){logInfoP("Last Device Event requires local console");return true;}
        unsigned index=0;char action[16]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc event %u %15s %c",&index,action,&extra)!=2||index<1||index>mNumChannels){
            logInfoP("Usage: iohc event CHANNEL status|clear");return true;
        }
        auto *channel=mChannels[index-1];if(!channel)return true;
        if(!std::strcmp(action,"status"))channel->printLastDeviceEvent();
        else if(!std::strcmp(action,"clear")){channel->clearLastDeviceEvent();logInfoP("Last Device Event cleared ch=%u (no RF)",index);}
        else logInfoP("Usage: iohc event CHANNEL status|clear");
        return true;
    }
    if(iCmd.rfind("iohc battery ",0)==0) {
        unsigned index=0;char action[16]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc battery %u %15s %c",&index,action,&extra)!=2||index<1||index>mNumChannels){logInfoP("Usage: iohc battery CHANNEL status|probe|probe09|objects");return true;}
        auto *channel=mChannels[index-1];if(!channel)return true;
        if(!std::strcmp(action,"status")){channel->printBatteryStatus();mController.printBatteryDiagnostic(index-1);
            logInfoP("Battery deferred pending=%u",mPendingBatteryDiagnostic.channel==index-1);return true;}
        uint8_t requested=0;
        if(!std::strcmp(action,"probe"))requested=6;
        else if(!std::strcmp(action,"probe09"))requested=9;
        else if(std::strcmp(action,"objects")){logInfoP("Usage: iohc battery CHANNEL status|probe|probe09|objects");return true;}
        updateCommissioningJob();
        const char *reason=batteryDiagnosticBlockReason(channel);
        if(reason)logInfoP("Battery diagnostic guard=%s diagnostics=%u monitor=%u",reason,channel->batteryDiagnosticMode(),channel->batteryMonitoring());
        const bool transient=reason&&(!std::strcmp(reason,"commissioning")||!std::strcmp(reason,"radio_diagnostic")||!std::strcmp(reason,"metadata")||!std::strcmp(reason,"radio"));
        if(reason&&!transient)return true;
        if(mPendingBatteryDiagnostic.channel!=0xFF){logInfoP("Battery diagnostic rejected: pending_request");return true;}
        mPendingBatteryDiagnostic.channel=index-1;mPendingBatteryDiagnostic.action=requested;
        mPendingBatteryDiagnostic.node=channel->getNodeId();mPendingBatteryDiagnostic.revision=channel->productContextRevision();
        mPendingBatteryDiagnostic.startedMs=millis();mPendingBatteryDiagnostic.nextMs=millis();
        logInfoP("Battery diagnostic pending: maximum wait=10000ms; commissioning/metadata/RX scan are not interrupted");
        serviceBatteryDiagnostic();
        return true;
    }
    if(iCmd.rfind("iohc object-timing ",0)==0) {
        unsigned channel=0,gap=0,budget=0;char extra=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc object-timing %u %u %u %c",&channel,&gap,&budget,&extra)==3&&
            channel>=1&&channel<=mNumChannels&&gap<=2000&&budget>=30000&&budget<=120000;
        logInfoP("Object timing=%s (CHANNEL GAP_MS BUDGET_MS; volatile identity-bound diagnostic settings)",
            valid&&mController.configureObjectReadTiming(mChannels[channel-1],gap,budget)?"configured":"blocked");return true;
    }
    if(iCmd.rfind("iohc registers ",0)==0) {
        const auto args=trimSpaces(iCmd.substr(15));
        if(args=="status"){mController.printAtlanticRegisterRead();return true;}
        unsigned token=0;char extra=0;
        if(sscanf(args.c_str(),"cancel %u %c",&token,&extra)==1) {
            logInfoP("Atlantic read cancel=%s",mController.cancelAtlanticRegisterRead(token)?"cancelled":"not active");return true;
        }
        unsigned channel=0,count=0;char familyText[16]{},indexText[16]{},modelText[16]{};uint32_t family=0,index=0;
        const int fields=sscanf(args.c_str(),"read %u %15s %15s %u %15s %c",&channel,familyText,indexText,&count,modelText,&extra);
        const bool valid=(fields==4||fields==5)&&channel>=1&&channel<=mNumChannels&&count>=1&&count<=16&&
            parseHex24(familyText,family)&&family<=1&&parseHex24(indexText,index)&&index<=255&&
            (fields==4||!std::strcmp(modelText,"calypso")||!std::strcmp(modelText,"calypso_split")||!std::strcmp(modelText,"heater_with_light")||!std::strcmp(modelText,"adelis_mixed")||!std::strcmp(modelText,"tahual")||!std::strcmp(modelText,"guelma")||!std::strcmp(modelText,"malicio")||!std::strcmp(modelText,"symphonik"));
        using Model = IoHomeAtlanticRead::Model;
        Model model = Model::Raw;
        if (fields == 5) {
            if (!std::strcmp(modelText, "adelis_mixed")) model = Model::AdelisMixed;
            else if (!std::strcmp(modelText, "heater_with_light")) model = Model::HeaterWithLight;
            else if (!std::strcmp(modelText, "tahual")) model = Model::Tahual;
            else if (!std::strcmp(modelText, "guelma")) model = Model::Guelma;
            else if (!std::strcmp(modelText, "malicio")) model = Model::Malicio;
            else if (!std::strcmp(modelText, "symphonik")) model = Model::Symphonik;
            else if (!std::strcmp(modelText, "calypso")) model = Model::Calypso;
            else if (!std::strcmp(modelText, "calypso_split")) model = Model::CalypsoSplit;
        }
        logInfoP("Atlantic register read=%s; CHANNEL HEX_FAMILY HEX_INDEX COUNT [calypso|calypso_split|heater_with_light|adelis_mixed|tahual|guelma|malicio|symphonik]; candidate diagnostics only, no writes",
            valid&&mController.startAtlanticRegisterRead(mChannels[channel-1],family,index,count,model)?"started":"blocked");return true;
    }
    if(iCmd.rfind("iohc heating ",0)==0){
        const auto args=trimSpaces(iCmd.substr(13));
        unsigned pairChannel=0;char pairNode[16]{},pairExtra=0;
        if(args.rfind("pair ",0)==0){
            const int fields=sscanf(args.c_str(),"pair %u %15s %c",&pairChannel,pairNode,&pairExtra);
            uint32_t node=0;const bool valid=(fields==1||fields==2)&&pairChannel>=1&&pairChannel<=mNumChannels&&(!pairNode[0]||parseHex24(pairNode,node));
            logInfoP("Atlantic pairing=%s",valid&&mController.startAtlanticPairing(pairChannel-1,node)?"started; inspect then explicitly assign":"blocked");return true;
        }
        if(args=="scan"){logInfoP("Heating saved-key scan=%s",mController.scanSavedHeatingKeys()?"started":"blocked");return true;}
        if(args=="cancel"){mController.cancelPairing();mController.cancelAtlantic();logInfoP("Atlantic candidate discarded");return true;}
        unsigned channel=0,seconds=0,session=0;char extra=0,nodeText[16]{},regText[16]{};
        if(sscanf(args.c_str(),"home %u %c",&channel,&extra)==1||sscanf(args.c_str(),"away %u %c",&channel,&extra)==1){
            const bool home=args.rfind("home ",0)==0;
            logInfoP("HomeAway request=%s; ACK is command confirmation only",channel>=1&&channel<=mNumChannels&&mController.requestHomeAway(mChannels[channel-1],home)?"queued":"blocked (AGILIA model confirmation and private-heating enable required)");return true;
        }
        if(sscanf(args.c_str(),"presence-cancel %u %c",&channel,&extra)==1){logInfoP("HomeAway cancel=%s",channel>=1&&channel<=mNumChannels&&mController.cancelHomeAway(channel-1)?"cancelled":"no pending command");return true;}

        if(sscanf(args.c_str(),"status %u %c",&channel,&extra)==1&&channel>=1&&channel<=mNumChannels){
            mController.printHeatingStatus(channel-1);mController.printAtlanticStatus();return true;}
        if(sscanf(args.c_str(),"read %15s %15s %c",nodeText,regText,&extra)==2){
            uint32_t node=0,reg=0;bool queued=false;
            if(parseHex24(nodeText,node)&&parseHex24(regText,reg)&&reg<=0xFFFF)
                for(uint8_t c=0;c<mNumChannels;++c)if(mChannels[c]&&mChannels[c]->getNodeId()==node){
                    queued=mController.requestHeatingRegister(mChannels[c],uint16_t(reg));break;}
            logInfoP("Heating read=%s (only known paired Atlantic 52/1 nodes)",queued?"queued":"blocked");return true;}
        if(sscanf(args.c_str(),"poll %u %u %c",&channel,&seconds,&extra)==2&&channel>=1&&channel<=mNumChannels&&seconds<=65535){
            logInfoP("Heating polling=%s",mController.configureHeatingPoll(channel-1,seconds)?"configured; quota/spacing enforced":"blocked (0 or >=60 seconds)");return true;}
        if(sscanf(args.c_str(),"refresh %u %c",&channel,&extra)==1&&channel>=1&&channel<=mNumChannels){
            logInfoP("Heating refresh=%s",mController.refreshHeating(channel-1)?"queued":"blocked");return true;}
        if(sscanf(args.c_str(),"assign %u %u %c",&channel,&session,&extra)==2&&channel>=1&&channel<=mNumChannels){
            logInfoP("Atlantic assignment=%s",mController.assignAtlanticHeater(channel-1,session)?"persisted; read recognition into ETS and save project":"blocked; no overwrite or unproven key accepted");return true;}
        logInfoP("Usage: iohc heating read NODE REGISTER | status/refresh CHANNEL | poll CHANNEL SECONDS | scan | cancel | assign CHANNEL SESSION");return true;
    }
    if(iCmd.rfind("iohc status-fp-high ",0)==0) {
        unsigned channel=0;char bitmapText[16]{},extra=0;uint32_t bitmap=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc status-fp-high %u %15s %c",&channel,bitmapText,&extra)==2&&
            channel>=1&&channel<=mNumChannels&&parseHex24(bitmapText,bitmap)&&bitmap<=255;
        logInfoP("status-fp-high: %s (CHANNEL HEX_BITMAP; manual raw read only)",
            valid&&mController.requestStatusFpHighRead(mChannels[channel-1],uint8_t(bitmap))?"queued":"blocked");return true;
    }
    if(iCmd=="iohc keyimport controller-status") {mController.printControllerKeyPull();return true;}
    if(iCmd=="iohc keyimport controller-cancel") {mController.cancelControllerKeyPull();return true;}
    if(iCmd.rfind("iohc keyimport controller-commit ",0)==0) {
        unsigned session=0;char extra=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc keyimport controller-commit %u %c",&session,&extra)==1;
        logInfoP("Controller key import: %s",valid&&mController.commitControllerKeyPull(session)?"durably committed; gateway and device bindings preserved":"blocked; verified current member proof and conflict-free durable commit required");return true;
    }
    if(iCmd.rfind("iohc prog-window ",0)==0) {
        unsigned channel=0;char confirmation[16]{},extra=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc prog-window %u %15s %c",&channel,confirmation,&extra)==2&&channel>=1&&channel<=mNumChannels&&!strcmp(confirmation,"confirm");
        logInfoP("Fresh physical PROG confirmation: accepted=%u; single operation, 30 seconds, no RF TX",
            valid&&mController.confirmOneWayProgWindow(channel-1,true));return true;
    }
    if(iCmd.rfind("iohc directedpair ",0)==0) {
        unsigned channel=0,node=0;char confirmation[24]{},extra=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc directedpair %u %x %23s %c",&channel,&node,confirmation,&extra)==3&&
            channel>=1&&channel<=mNumChannels&&node<=0xFFFFFF&&!strcmp(confirmation,"confirm-prog");
        const auto *identity=valid?mController.protocolIdentityForIoAddress(node):nullptr;
        logInfoP("Directed pairing: started=%u (known inventory metadata and fresh physical learn window required)",
            identity&&mController.startDirectedPairing(channel-1,*identity,true));return true;
    }
    if(iCmd.rfind("iohc keyimport controller-pull-direct ",0)==0) {
        unsigned channel=0,hub=0,member=0;char confirmation[24]{},extra=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc keyimport controller-pull-direct %u %x %x %23s %c",&channel,&hub,&member,confirmation,&extra)==4&&
            channel>=1&&channel<=mNumChannels&&hub<=0xFFFFFF&&member<=0xFFFFFF&&!strcmp(confirmation,"confirm-prog");
        const auto *identity=valid?mController.protocolIdentityForIoAddress(hub):nullptr;
        logInfoP("Directed controller pull: started=%u (known inventory metadata; candidate temporary until member proof and explicit commit)",
            identity&&mController.startControllerKeyPull(channel-1,hub,member,identity,true));return true;
    }
    if (iCmd == "iohc 1w wake" || iCmd.rfind("iohc 1w wake ", 0) == 0)
    {
        unsigned ms = 0;
        char extra = 0;
        if (iCmd != "iohc 1w wake" &&
            (sscanf(iCmd.c_str(), "iohc 1w wake %u %c", &ms, &extra) != 1 ||
             ms > 1000 || !mController.setOneWayWakeMs(static_cast<uint16_t>(ms))))
            logInfoP("1W wake setting rejected (use 0 or 300..1000 ms while idle)");
        logInfoP("1W wake=%u ms preamble=%u bytes (0 means legacy)",
                 mController.oneWayWakeMs(), mController.oneWayWakePreamble());
        return true;
    }
    if(iCmd.rfind("iohc keyimport controller-pull ",0)==0) {
        unsigned channel=0;char hubText[16]{},memberText[16]{},extra=0;uint32_t hub=0,member=0;
        const bool valid=sscanf(iCmd.c_str(),"iohc keyimport controller-pull %u %15s %15s %c",&channel,hubText,memberText,&extra)==3&&
            channel>=1&&channel<=mNumChannels&&parseHex24(hubText,hub)&&parseHex24(memberText,member);
        logInfoP("Controller key pull: %s (empty CHANNEL, HUB, known MEMBER; candidate stays temporary until explicit session commit)",
            valid&&mController.startControllerKeyPull(channel-1,hub,member)?"started":"blocked");return true;
    }
    if(iCmd.rfind("iohc probe ",0)==0) {
        unsigned channel=0;char probe[32]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc probe %u %31s %c",&channel,probe,&extra)!=2||channel<1||channel>mNumChannels||(std::strcmp(probe,"status_mp_fp")&&std::strcmp(probe,"sml_execution")&&std::strcmp(probe,"adelis_preset")&&std::strcmp(probe,"explorer_v4")&&std::strcmp(probe,"calypso_split_200l"))) {
            logInfoP("Usage: iohc probe CHANNEL status_mp_fp|sml_execution|adelis_preset|explorer_v4|calypso_split_200l (manual observation only)");return true;
        }
        using Interpretation = IoHomeController::StatusProbeInterpretation;
        Interpretation selection = Interpretation::Raw;
        if (!std::strcmp(probe, "sml_execution")) selection = Interpretation::SmlExecution;
        else if (!std::strcmp(probe, "adelis_preset")) selection = Interpretation::AdelisPreset;
        else if (!std::strcmp(probe, "explorer_v4")) selection = Interpretation::ExplorerV4;
        else if (!std::strcmp(probe, "calypso_split_200l")) selection = Interpretation::CalypsoSplit200L;
        logInfoP("status_mp_fp: %s",mController.requestStatusMpFpProbe(mChannels[channel-1],0,selection)?"queued":"busy/identity not permitted");return true;
    }
    if (iCmd.rfind("iohc rain override ", 0) == 0) {
        if (iDebugKo) { logInfoP("Rain override requires local console"); return true; }
        unsigned channel = 0;
        char confirm[16]{}, extra = 0;
        const bool valid = sscanf(iCmd.c_str(), "iohc rain override %u %15s %c", &channel, confirm, &extra) == 2 &&
            channel >= 1 && channel <= mNumChannels && !std::strcmp(confirm, "confirm-cvp");
        logInfoP("CVP rain override: %s", valid && mController.requestRainOverride(mChannels[channel-1])
            ? "queued for 15 minutes; opening requires a confirmed allowance"
            : "blocked; requires the opted-in CVP and current rain-limit evidence");
        return true;
    }
    if (iCmd.rfind("iohc favorite clear ", 0) == 0) {
        if (iDebugKo) { logInfoP("Favourite clear requires local console"); return true; }
        unsigned channel = 0;
        char confirm[16]{}, extra = 0;
        const bool valid = sscanf(iCmd.c_str(), "iohc favorite clear %u %15s %c", &channel, confirm, &extra) == 2 &&
            channel >= 1 && channel <= mNumChannels && !std::strcmp(confirm, "confirm-sunea");
        logInfoP("Sunea favourite clear: %s", valid && mController.requestFavorite(mChannels[channel-1], true, 0, true)
            ? "queued; awaiting authenticated readback" : "blocked; usage: iohc favorite clear CHANNEL confirm-sunea");
        return true;
    }
    if(iCmd.rfind("iohc limitation ",0)==0) {
        unsigned channel=0;char action[16]{};char extra=0;
        if(sscanf(iCmd.c_str(),"iohc limitation %u %15s %c",&channel,action,&extra)!=2||channel<1||channel>mNumChannels) {
            logInfoP("Usage: iohc limitation CHANNEL min|max|refresh|status|entry40|entry00|entry01");return true;
        }
        auto *ch=mChannels[channel-1];
        if(std::strcmp(action,"status")==0){ch->printLimitationStatus();return true;}
        if(!ch->limitationEnabled()){logInfoP("Limitation: enable in ETS on a paired 2W actuator first");return true;}
        bool started=false;
        if(std::strcmp(action,"refresh")==0)started=mController.refreshLimitationStatus(ch);
        else if(std::strcmp(action,"min")==0)started=mController.requestLimitationStatus(ch,IoHomeLimitationType::Minimum);
        else if(std::strcmp(action,"max")==0)started=mController.requestLimitationStatus(ch,IoHomeLimitationType::Maximum);
        else if(std::strcmp(action,"entry40")==0)started=mController.requestLimitationEntry(ch,0x40);
        else if(std::strcmp(action,"entry00")==0)started=mController.requestLimitationEntry(ch,0x00);
        else if(std::strcmp(action,"entry01")==0)started=mController.requestLimitationEntry(ch,0x01);
        else {logInfoP("Usage: iohc limitation CHANNEL min|max|refresh|status|entry40|entry00|entry01");return true;}
        logInfoP("Limitation read: %s",started?"queued":"busy/identity not permitted");return true;
    }
    // Per-channel commands accept the compact channel-first form
    // "iohcNN <cmd> ..." in addition to the canonical "iohc <cmd> NN ...".
    // Placing the channel number directly after the prefix keeps the core
    // per-channel commands within the 14-character diagnose-object input
    // limit without needing command aliases. The channel-first form is
    // normalized to the canonical layout before dispatch.
    std::string lCmd = iCmd;
    if (lCmd.rfind("iohc", 0) == 0 && lCmd.length() > 4 &&
        lCmd[4] >= '0' && lCmd[4] <= '9')
    {
        size_t lDigitsEnd = 4;
        while (lDigitsEnd < lCmd.length() && lCmd[lDigitsEnd] >= '0' && lCmd[lDigitsEnd] <= '9')
            lDigitsEnd++;
        std::string lChannel = lCmd.substr(4, lDigitsEnd - 4);
        // Canonical per-channel parsers read the channel from a fixed offset and
        // expect a two-digit number, so pad single-digit channels (e.g. "3" -> "03").
        if (lChannel.length() == 1)
            lChannel = "0" + lChannel;
        const std::string lRest = trimSpaces(lCmd.substr(lDigitsEnd));
        if (!lRest.empty())
        {
            const size_t lSpace = lRest.find_first_of(" \t");
            const std::string lSubCmd = (lSpace == std::string::npos) ? lRest : lRest.substr(0, lSpace);
            const std::string lExtraArgs = (lSpace == std::string::npos) ? "" : trimSpaces(lRest.substr(lSpace + 1));
            lCmd = "iohc " + lSubCmd + " " + lChannel;
            if (!lExtraArgs.empty())
                lCmd += " " + lExtraArgs;
        }
    }

    // Allow the help command even when KNX is not configured so users
    // can discover IOHC commands on any build (SX1276 or SX1262).
    if (lCmd.substr(0, 5) != "iohc " || lCmd.length() < 6)
        return false;

    std::string lSub = lCmd.substr(5);

    if (lSub.substr(0, 1) == "h") // help
    {
        showHelp();
        return true;
    }

    // Allow setting radio frequency even when KNX is not configured.
    // Usage: `iohc radio freq 1|2|3` (channel index) or `iohc radio freq 868950000` (Hz)
    if (lSub.rfind("radio freq", 0) == 0)
    {
        std::string lArg;
        if (lSub.length() > strlen("radio freq"))
            lArg = lSub.substr(strlen("radio freq"));

        // trim leading spaces
        size_t lPos = 0;
        while (lPos < lArg.length() && isSpace(lArg[lPos]))
            lPos++;
        if (lPos > 0)
            lArg = lArg.substr(lPos);

        if (lArg.empty())
        {
            openknx.console.printHelpLine("iohc radio freq <1|2|3|Hz>", "Set radio frequency (channel index or Hz)");
            return true;
        }

        uint32_t lFreqHz = 0;
        bool lParsed = false;
        uint8_t lChanIdx = 0;
        if (parseChannelIndex(lArg, 3, lChanIdx))
        {
            const uint32_t lFreqs[3] = {IOHC_FREQ_1, IOHC_FREQ_2, IOHC_FREQ_3};
            lFreqHz = lFreqs[lChanIdx];
            lParsed = true;
        }
        else if (parseUnsignedDecimal(lArg, lFreqHz))
        {
            lParsed = true;
        }

        if (!lParsed)
        {
            openknx.console.printHelpLine("iohc radio freq <1|2|3|Hz>", "Set radio frequency (channel index or Hz)");
            return true;
        }

        const RadioError lErr = mController.radio().setFrequency(lFreqHz);
        if (lErr == RadioError::None)
        {
            logInfoP("Radio: setFrequency %lu Hz", lFreqHz);
            if (mController.isRxScanEnabled())
            {
                mController.setRxScanEnabled(false);
                logInfoP("Radio: rxScan disabled for manual frequency pinning");
            }
            mController.updateCurrentFrequencyIndex(lFreqHz);
            if (mController.startReceive() != RadioError::None)
                logInfoP("Radio: startReceive failed after setFrequency");
        }
        else
        {
            logInfoP("Radio: setFrequency err=%d", static_cast<int>(lErr));
        }
        return true;
    }

#if defined(RADIO_SX1276)
    if (lSub == "radio cca" || lSub.rfind("radio cca ", 0) == 0)
    {
        const auto mode = trimSpaces(lSub.substr(9));
        int fixed = IOHC_LBT_RSSI_THRESHOLD_DBM;
        char extra = 0;
        if (mode == "adaptive")
            logInfoP("Adaptive CCA enabled=%u", mController.configureCarrierSense(true, fixed));
        else if (sscanf(mode.c_str(), "fixed %d %c", &fixed, &extra) == 1 && fixed >= -110 && fixed <= -75)
            logInfoP("Fixed CCA configured=%u", mController.configureCarrierSense(false, int16_t(fixed)));
        else if (!mode.empty() && mode != "status")
            logInfoP("Usage: iohc radio cca adaptive|fixed DBM|status");
        logInfoP("CCA mode=%s threshold_dbm=%d", mController.adaptiveCarrierSense() ? "adaptive" : "fixed",
                 mController.carrierSenseThreshold());
        return true;
    }
    if (lSub=="radio evidence") {
        const auto &e=mController.radio().lastReceiveEvidence();
        logInfoP("RX evidence: read_us=%lu timestamp_valid=%u freq=%lu len=%u RSSI=%d IRQ=%04X CRC_enabled=%u checked=%u valid=%u overrun=%u truncated=%u AFC_raw=%d FEI_raw=%d register_snapshot=%u",
            static_cast<unsigned long>(e.readTimestampUs),e.timestampValid,static_cast<unsigned long>(e.frequencyHz),
            e.length,e.rssiDbm,e.irq,e.hardwareCrcEnabled,e.hardwareCrcChecked,e.hardwareCrcValid,e.fifoOverrun,e.truncated,e.afcRaw,e.feiRaw,e.frequencyErrorRegistersPresent);
        return true;
    }
    if (lSub.rfind("radio fskbw",0)==0) {
        unsigned long rx=0,afc=0; char extra=0;
        if (sscanf(lSub.c_str(),"radio fskbw %lu %lu %c",&rx,&afc,&extra)!=2) {
            logInfoP("Usage: iohc radio fskbw RX_HZ AFC_HZ (41667|50000|62500|83333|100000)"); return true;
        }
        updateCommissioningJob();
        if (mController.state()!=ControllerState::Idle || mRadioDiagnostic.active ||
            mMetadataRefreshActive || mCommissioningJob.active() || mController.objectRead().active() || mKeyImportPhase!=KeyImportPhase::Idle) {
            logInfoP("Radio bandwidth change blocked by active work"); return true;
        }
        const auto err=mController.radio().setReceiveBandwidths(rx,afc);
        logInfoP("SX1276 runtime bandwidth request RX=%lu AFC=%lu result=%d; no default or RF qualification changed",rx,afc,static_cast<int>(err));
        return true;
    }
#endif
#if defined(RADIO_SX1262)
    if(lSub=="radio weak-profile on"||lSub=="radio weak-profile off") {
        if(!mController.idleForManagedOperation()||mRadioDiagnostic.active||mMetadataRefreshActive||mCommissioningJob.active()) {
            logInfoP("Radio weak profile: busy");return true;
        }
        const auto result=mController.radio().setWeakReceptionProfile(lSub=="radio weak-profile on");
        logInfoP("SX1262 weak profile result=%u RX=%s kHz settle=%uus response preamble=12 bytes; runtime diagnostic, hardware unqualified",
            unsigned(result),radioSX1262RxBandwidthName(mController.radio().rxBandwidth()),mController.radio().txToRxSettleUs());
        if(result==RadioError::None)mController.startReceive();return true;
    }
    if (lSub.rfind("radio rxbw", 0) == 0)
    {
        const std::string lArg = trimSpaces(lSub.substr(strlen("radio rxbw")));
        if(!mController.idleForManagedOperation()||mRadioDiagnostic.active||mMetadataRefreshActive||mCommissioningJob.active()) {
            logInfoP("Radio bandwidth change blocked by active work");return true;
        }
        RadioSX1262RxBandwidth lBandwidth = RadioSX1262RxBandwidth::Khz117_3;
        bool lValid = true;
        if (lArg == "39.0" || lArg == "39") lBandwidth = RadioSX1262RxBandwidth::Khz39_0;
        else if (lArg == "46.9") lBandwidth = RadioSX1262RxBandwidth::Khz46_9;
        else if (lArg == "58.6") lBandwidth = RadioSX1262RxBandwidth::Khz58_6;
        else if (lArg == "78.2") lBandwidth = RadioSX1262RxBandwidth::Khz78_2;
        else if (lArg == "117.3" || lArg == "default" || lArg == "auto") lBandwidth = RadioSX1262RxBandwidth::Khz117_3;
        else if (lArg == "156.2") lBandwidth = RadioSX1262RxBandwidth::Khz156_2;
        else if (lArg == "187.2") lBandwidth = RadioSX1262RxBandwidth::Khz187_2;
        else lValid = false;

        if (!lValid)
        {
            logInfoP("Usage: iohc radio rxbw 39.0|46.9|58.6|78.2|117.3|156.2|187.2");
            return true;
        }

        const RadioError lErr = mController.radio().setRxBandwidth(lBandwidth);
        if (lErr == RadioError::None)
        {
            logInfoP("Radio: SX1262 RX bandwidth=%s kHz runtime-only",
                     radioSX1262RxBandwidthName(lBandwidth));
            if (mController.startReceive() != RadioError::None)
                logInfoP("Radio: startReceive failed after RX bandwidth change");
        }
        else
            logInfoP("Radio: setRxBandwidth err=%d", static_cast<int>(lErr));
        return true;
    }
#endif

    if (!ioHomeServiceEnabled(knx.configured()))
    {
        openknx.console.printHelpLine("iohc", "Device is not configured. Likely causes: application not downloaded from ETS, firmware/knxprod version mismatch, or missing ETS configuration. Re-download the application and power cycle the device.");
        return true;
    }

    if(lSub=="discovery sensor" || lSub=="discovery sensor-system" || lSub=="discovery somfy-private") {
        const auto family=lSub=="discovery sensor"?IoHomeDiscoveryFamily::Sensor:
            lSub=="discovery sensor-system"?IoHomeDiscoveryFamily::SensorInSystem:IoHomeDiscoveryFamily::PrivateSomfy;
        logInfoP("Discovery family start=%s",mController.startDiscoveryFamily(family)?"started":"blocked");return true;
    }

#if defined(RADIO_SX1276) && !defined(TEST_NATIVE)
    if(lSub.rfind("radio supervision",0)==0) {
        const auto arg=trimSpaces(lSub.substr(strlen("radio supervision")));uint32_t ms=0;auto &radio=mController.radio();
        if(!arg.empty() && (!parseUnsignedDecimal(arg,ms)||!managementRequestsAllowed()||!mController.idleForManagedOperation()||
           ms>5000||!radio.setSupervisionIntervalMs(ms))) {logInfoP("Usage: iohc radio supervision [3000|5000] (idle only)");return true;}
        logInfoP("RX watchdog intervalMs=%u triggers=%lu reason=%u resets=%u restored=%u exhausted=%u",
            radio.supervisionIntervalMs(),static_cast<unsigned long>(radio.watchdogTriggers()),static_cast<unsigned>(radio.recoveryReason()),
            radio.recoveryAttempts(),radio.recoverySuccesses(),radio.recoveryExhausted());return true;
    }
#endif

    if(lSub=="radio remote-rx") {
        const auto &s=mController.oneWayReceiveStats();
        logInfoP("RemoteRX physical=%lu logical=%lu duplicates=%lu queued=%u dropped=%lu motor_reception=unknown",
            (unsigned long)s.physical,(unsigned long)s.logical,(unsigned long)s.duplicates,s.count,(unsigned long)s.dropped);return true;
    }
    if(lSub.rfind("radio scan-cadence-us",0)==0) {
        const auto arg=trimSpaces(lSub.substr(strlen("radio scan-cadence-us")));uint32_t us=0;
        if(!arg.empty()&&(!parseUnsignedDecimal(arg,us)||!managementRequestsAllowed()||!mController.setDiagnosticScanCadenceUs(us))) {
            logInfoP("Usage: iohc radio scan-cadence-us [2700..20000] (idle only)");return true;
        }
        logInfoP("RXscan cadenceUs=%lu",(unsigned long)mController.diagnosticScanCadenceUs());return true;
    }
    if(lSub.rfind("radio scan-cadence",0)==0) {
        const auto arg=trimSpaces(lSub.substr(strlen("radio scan-cadence")));uint32_t ms=0;
        if(!arg.empty() && (!parseUnsignedDecimal(arg,ms)||ms>20||!managementRequestsAllowed()||
           !mController.setDiagnosticScanCadenceMs(ms))) {logInfoP("Usage: iohc radio scan-cadence [3..20] (idle only)");return true;}
        const auto &s=mController.rxScanMeasurements();
        logInfoP("RXscan cadenceUs=%lu retunes=%lu failures=%lu maxRetuneUs=%lu captures=%lu parseFailures=%lu preambleHolds=%lu syncHolds=%lu",
            static_cast<unsigned long>(mController.diagnosticScanCadenceUs()),static_cast<unsigned long>(s.retunes),
            static_cast<unsigned long>(s.retuneFailures),static_cast<unsigned long>(s.maxRetuneUs),static_cast<unsigned long>(s.captures),
            static_cast<unsigned long>(s.parseFailures),static_cast<unsigned long>(s.preambleHolds),static_cast<unsigned long>(s.syncHolds));
        logInfoP("RXscan hold_disposition=%s preamble_expired=%lu sync_expired=%lu rx_retune_restarts=%lu response_default_preamble_bytes=%u",
            mController.receiveHoldDisposition(),(unsigned long)s.preambleExpirations,(unsigned long)s.syncExpirations,
            (unsigned long)mController.rxRetuneRestarts(),mController.responsePreambleBytes());return true;
    }

    if(lSub.rfind("radio diversity",0)==0) {
        const auto arg=trimSpaces(lSub.substr(strlen("radio diversity")));uint32_t ms=0;
        if(!arg.empty() && (!parseUnsignedDecimal(arg,ms)||ms>2000||!managementRequestsAllowed()||!mController.idleForManagedOperation()||
           !mController.radioDiversity().configure(ms))) {logInfoP("Usage: iohc radio diversity [0..2000] (idle only)");return true;}
        logInfoP("Recent-channel cooldown=%ums runtime experiment; production RF qualification pending",mController.radioDiversity().cooldownMs());return true;
    }

    if (lSub.rfind("discovery listen", 0) == 0)
    {
        const std::string lArg = trimSpaces(lSub.substr(strlen("discovery listen")));
        if (!lArg.empty())
        {
            uint32_t lMilliseconds = 0;
            if (lArg == "default")
                lMilliseconds = 0;
            else if (!parseUnsignedDecimal(lArg, lMilliseconds)) {
                logInfoP("Usage: iohc discovery listen [100..20000|default]");
                return true;
            }
            if (lMilliseconds > 20000 ||
                !mController.setDiagnosticDiscoveryListenMs(static_cast<uint16_t>(lMilliseconds)))
            {
                logInfoP("Usage: iohc discovery listen [100..20000|default] (not during discovery)");
                return true;
            }
        }
        logInfoP("Discovery listen window: %u ms (runtime override or recovered destination/LOW_POWER budget)",
                 static_cast<unsigned>(mController.diagnosticDiscoveryListenMs()));
        return true;
    }

    if(lSub=="polls status"||lSub=="polls resume"||lSub.rfind("polls pause ",0)==0) {
        uint32_t seconds=0;
        if(lSub=="polls resume")mController.pauseBackgroundPolls(0);
        else if(lSub.rfind("polls pause ",0)==0) {
            if(!parseUnsignedDecimal(trimSpaces(lSub.substr(strlen("polls pause "))),seconds)||seconds<1||seconds>300){logInfoP("Usage: iohc polls pause 1..300|resume|status");return true;}
            mController.pauseBackgroundPolls(seconds*1000U);
        }
        logInfoP("IOHC_POLL_PAUSE remaining_ms=%lu duty_normal=%u key_and_bindings_unchanged=1",(unsigned long)mController.backgroundPollPauseRemaining(),mController.normalDutyMode());return true;
    }
    if(lSub=="keyimport capture critical on"||lSub=="keyimport capture critical off") {
        mController.configureCriticalDiagnosticStream(lSub=="keyimport capture critical on");
        logInfoP("IOHC_CRITICAL enabled=%u headers_only=1 max_per_second=4 independent_of_ring=1 latency_unqualified=1",lSub=="keyimport capture critical on");return true;
    }
    if(lSub=="keyimport capture off") {mController.configureDiagnosticStream(false,0,0xFF);return true;}
    if(lSub.rfind("keyimport capture",0)==0) {
        uint32_t node=0,cmd=0xFF;const auto args=trimSpaces(lSub.substr(strlen("keyimport capture")));
        if(args!="on" && args.rfind("node ",0)!=0 && args.rfind("cmd ",0)!=0) {
            logInfoP("Usage: iohc keyimport capture on|off|node NODE_HEX|cmd COMMAND_HEX");return true;
        }
        if(args.rfind("node ",0)==0 && !parseHex24(args.substr(5),node))return true;
        if(args.rfind("cmd ",0)==0 && (!parseHex24(args.substr(4),cmd)||cmd>255))return true;
        mController.configureDiagnosticStream(true,node,uint8_t(cmd));
        logInfoP("IOHC_CAPTURE enabled node=%06X command=%02X payload=allowlisted key_auth_bytes=redacted gaps=frequency_hopping_and_other_sessions; not continuous RF coverage",node,unsigned(cmd));return true;
    }
    if(lSub=="keyimport diag") {logDiagnosticSummary();return true;}
    if(lSub=="keyimport scan" || lSub=="keyimport scan spe" || lSub=="keyimport scan standard" || lSub.rfind("keyimport verify ",0)==0) {
        uint32_t node=0;const bool scan=lSub.rfind("keyimport scan",0)==0;
        if(!scan && (!parseHex24(trimSpaces(lSub.substr(strlen("keyimport verify "))),node) || !node || getAddressClass(node)!=IoHomeAddressClass::Unicast)) {
            logInfoP("Usage: iohc keyimport verify NODE_HEX");return true;
        }
        if(!mController.diagnosticRfAdmissionAllowed()){logInfoP("IOHC_DIAGNOSTIC blocked reason=duty_bypass_active use=iohc_duty_debug_off_then_status budget_not_refunded=1");return true;}
        if(mController.twoWayIdentityCollision()) {
            if(!scan){mController.setVerificationBlocked(node,IoHomeVerificationEvidence::Result::Collision);mController.printVerificationEvidence();}
            mController.printCollisionFirst();return true;
        }
        if(!managementRequestsAllowed() || !mController.idleForManagedOperation() || mDiagnosticVerifyNode ||
           !keyHasNonZeroByte(mController.getSystemKey()) || mController.twoWayIdentityCollision() ||
           !mNetworkStoreReady||mNetworkStoreFailed||!mNetworkHasCommit||!IoHomeNetworkStore::equal(networkSnapshot(),mCommittedNetwork)) {
            logInfoP("IOHC_VERIFY blocked reason=RF_or_commissioning_busy_key_missing_or_identity_collision");return true;
        }
        bool known=false;
        for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->isPaired()&&!mChannels[c]->is1W()&&mChannels[c]->getNodeId()==node)known=true;
        known=known||findKeyImportDevice(node)||mDiscoveryEvidence.find(node);
        if(!scan && (!known||node==mController.getOwnNodeId()||node==mKeyImportHubNodeId||node==mKeyImportExtractionNodeId)) {
            logInfoP("IOHC_VERIFY blocked reason=unknown_node_or_excluded_controller");return true;
        }
        if(scan){logInfoP("IOHC_SCAN_PREVIOUS snapshot_before_reset=1");logDiagnosticSummary();mDiscoveryEvidence.reset();}
        else {++mDiscoveryEvidence.session;if(!mDiscoveryEvidence.session)++mDiscoveryEvidence.session;}
        logDiagnosticHeader();
        mController.pauseBackgroundPolls(120000U);
        if(scan) {mController.setReadOnlyDiagnosticRf(true);mDiagnosticScan=true;logInfoP("IOHC_SCAN requested_family=%s diagnostic_command_override=explicit nonpersistent=1",lSub=="keyimport scan standard"?"28_29":"2A_2B");mController.startDiscovery(lSub!="keyimport scan standard");}
        else {
            auto *p=mDiscoveryEvidence.touch(node,millis());if(p){p->request=0x2E;p->failure=IoHomeDiscoveryEvidence::Failure::Queued;}
            mController.setReadOnlyDiagnosticRf(true);
            if(mController.verifyKnownNetworkNode(node,mController.getSystemKey(),0xFF)) {
                mDiagnosticVerifyNode=node;
                logInfoP("IOHC_VERIFY session=%lu node=%06X queued cmd=2E attempts=1 frequency=868950000 preamble=production-plan CCA_duty=%s membership_writes=none",(unsigned long)mDiscoveryEvidence.session,node,mController.debugRfLimitsBypassed()?"debug_bench_bypass":"normal");
            } else {mController.setReadOnlyDiagnosticRf(false);if(p)p->failure=IoHomeDiscoveryEvidence::Failure::QueueBusy;}
        }
        return true;
    }

#if defined(IOHC_STANDALONE_DIAG) && IOHC_STANDALONE_DIAG
    if(lSub.rfind("stop ",0)==0) {
        uint8_t index=0;
        if(!parseChannelIndex(trimSpaces(lSub.substr(5)),mNumChannels,index)||index!=0||!mChannels[index]||
           !mChannels[index]->isPaired()||mChannels[index]->is1W()||
           mChannels[index]->getProtocolIdentity().nodeClass!=IoHomeNodeClass::Actuator||
           !mChannels[index]->allowsActuatorControls()||!managementRequestsAllowed()||!mController.idleForManagedOperation()) {
            logInfoP("STOP requires paired diagnostic 2W actuator channel 1 and idle commissioning/RF ownership");return true;
        }
        logInfoP("Diagnostic STOP queued=%u",mController.sendCommand(mChannels[index]->getNodeId(),
            mChannels[index]->getEncryptionKey(),IoHomeCommand::Execute,0xD2));return true;
    }
    if(lSub.rfind("keyimport assign",0)==0) {
        const auto args=trimSpaces(lSub.substr(strlen("keyimport assign")));
        const auto split=args.find_first_of(" \t");
        uint32_t result=0,channel=0;
        if(split==std::string::npos||!parseUnsignedDecimal(args.substr(0,split),result)||
           !parseUnsignedDecimal(args.substr(split),channel)||result>=mKeyImportDeviceCount||channel!=1||channel>mNumChannels) {
            logInfoP("Usage: iohc keyimport assign RESULT_INDEX 1 (zero-based result, channel 1 only)");return true;
        }
        if(!managementRequestsAllowed()||!mController.idleForManagedOperation()||!mNetworkStoreReady||mNetworkStoreFailed) {
            logInfoP("Key import assignment blocked: commissioning/RF/storage not ready");return true;
        }
        uint8_t existing=0xFF;
        const uint8_t status=assignKeyImportDevice(uint8_t(result),uint8_t(channel-1),existing);
        if(status==0)serviceMetadataSnapshots(); // checked store; framework flash declines unconfigured saves
        logInfoP("Key import assign result=%u channel=%u status=%u existing-channel=%u",result,channel,status,
            existing==0xFF?0:unsigned(existing+1));
        return true;
    }
#endif

    if (lSub == "keyimport status" || lSub == "keyimport candidates" ||
        lSub == "keyimport trace")
    {
        uint8_t lPassiveAuthenticated = 0;
        for (uint8_t i = 0; i < mKeyImportCandidateCount; ++i)
            if (mKeyImportCandidates[i].authVerified)
                ++lPassiveAuthenticated;
        logInfoP("KeyImport: phase=%u hub=%06X extraction=%06X candidates=%u passiveAuthenticated=%u devices=%u directedOk=%u directedFail=%u overflow=%u",
                 static_cast<unsigned>(mKeyImportPhase), mKeyImportHubNodeId,
                 mKeyImportExtractionNodeId,
                 static_cast<unsigned>(mKeyImportCandidateCount),
                 static_cast<unsigned>(lPassiveAuthenticated),
                 static_cast<unsigned>(mKeyImportDeviceCount),
                 static_cast<unsigned>(mKeyImportDirectedSuccesses),
                 static_cast<unsigned>(mKeyImportDirectedFailures),
                 mKeyImportOverflow ? 1U : 0U);
        if (lSub != "keyimport status")
        {
#if defined(IOHC_STANDALONE_DIAG) && IOHC_STANDALONE_DIAG
            // Use the SAME indexed final result list as assignKeyImportDevice.
            for(uint8_t i=0;i<mKeyImportDeviceCount;++i) {
                const auto &device=mKeyImportDevices[i];uint8_t assigned=0;
                for(uint8_t c=0;c<mNumChannels;++c)if(mChannels[c]&&mChannels[c]->getNodeId()==device.nodeId)assigned=c+1;
                const auto &id=device.protocolIdentity;
                logInfoP("KeyImport result index=%u node=%06X profile=%u subtype=%u manufacturer=%u power=%u valid=%u metadata-valid=%u metadata-full=%u passive-auth=%u directed=%u spe=%u assigned-channel=%u",
                    unsigned(i),device.nodeId,unsigned(id.profile),unsigned(id.subProfile),unsigned(id.manufacturerId),unsigned(id.powerSaveMode),
                    device.valid,id.valid,id.fullMetadata,device.passiveAuthVerified,device.directedVerified,device.speResponseSeen,unsigned(assigned));
            }
#endif
            for (uint8_t i = 0; i < mKeyImportCandidateCount; ++i)
            {
                const KeyImportCandidate &lCandidate = mKeyImportCandidates[i];
                const KeyImportDevice *lDevice = findKeyImportDevice(lCandidate.nodeId);
                logInfoP("KeyImport candidate %06X: hub=%06X evidence=%s reason=%s authVerified=%u klr2eFreq=%lu lastFreq=%lu rssi=%d spe2b=%u metadata=%s directed=%s",
                         lCandidate.nodeId, lCandidate.hubNodeId,
                         lCandidate.finalSeen ? "complete-exchange" :
                         lCandidate.authSeen ? "auth-response" :
                         lCandidate.challengeSeen ? "challenge" :
                         lCandidate.requestSeen ? "directed-2e" : "address-only",
                         lCandidate.diagnosticReason(),
                         lCandidate.authVerified ? 1U : 0U,
                         static_cast<unsigned long>(lCandidate.requestFreqIdx < IOHC_NUM_FREQUENCIES
                                                        ? IOHC_FREQUENCIES[lCandidate.requestFreqIdx] : 0),
                         static_cast<unsigned long>(lCandidate.lastRxFreqIdx < IOHC_NUM_FREQUENCIES
                                                        ? IOHC_FREQUENCIES[lCandidate.lastRxFreqIdx] : 0),
                         lCandidate.lastRssi,
                         lDevice && lDevice->speResponseSeen ? 1U : 0U,
                         lDevice && lDevice->protocolIdentity.fullMetadata ? "complete" :
                         lDevice && lDevice->protocolIdentity.valid ? "partial" : "pending",
                         lDevice && lDevice->directedVerified ? "verified" : "unverified");
                if (lSub == "keyimport trace")
                {
                    logInfoP("  times 2e=%lu 3c=%lu 3d=%lu 2f=%lu",
                             static_cast<unsigned long>(lCandidate.requestAtMs),
                             static_cast<unsigned long>(lCandidate.challengeAtMs),
                             static_cast<unsigned long>(lCandidate.authAtMs),
                             static_cast<unsigned long>(lCandidate.finalAtMs));
                    logInfoP("  stageFreqHz 2e=%lu 3c=%lu 3d=%lu 2f=%lu",
                             static_cast<unsigned long>(lCandidate.requestFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lCandidate.requestFreqIdx] : 0),
                             static_cast<unsigned long>(lCandidate.challengeFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lCandidate.challengeFreqIdx] : 0),
                             static_cast<unsigned long>(lCandidate.authFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lCandidate.authFreqIdx] : 0),
                             static_cast<unsigned long>(lCandidate.finalFreqIdx < IOHC_NUM_FREQUENCIES ? IOHC_FREQUENCIES[lCandidate.finalFreqIdx] : 0));
                    if (lCandidate.challengeSeen)
                    {
                        logInfoP("  passiveAuth challenge_seen=%u response_seen=%u computed=%u match=%u bytes=redacted",
                                 lCandidate.challengeSeen, lCandidate.authSeen,
                                 lCandidate.hmacComputed, lCandidate.authVerified);
                    }
                }
            }
        }
        return true;
    }
    if (lSub == "discovery trace")
    {
        mController.logPairDiagnosticStatus();
        return true;
    }

    if (lSub.rfind("metadata refresh", 0) == 0)
    {
        const std::string lNodeText = trimSpaces(lSub.substr(strlen("metadata refresh")));
        uint32_t lNodeId = 0;
        if (!parseHex24(lNodeText, lNodeId) || lNodeId == 0)
        {
            logInfoP("Usage: iohc metadata refresh <paired-node-hex>");
            return true;
        }
        uint8_t lChannelIndex = 0xFF;
        for (uint8_t i = 0; i < mNumChannels; ++i)
        {
            if (mChannels[i] && mChannels[i]->isPaired() && !mChannels[i]->is1W() &&
                (mChannels[i]->getNodeId() == lNodeId ||
                 mChannels[i]->getIoAddress() == lNodeId))
            {
                lChannelIndex = i;
                break;
            }
        }
        if (lChannelIndex == 0xFF)
        {
            logInfoP("Metadata refresh: no paired 2W node 0x%06X", lNodeId);
            return true;
        }
        if (mMetadataRefreshActive || mController.state() != ControllerState::Idle ||
            mRadioDiagnostic.active)
        {
            logInfoP("Metadata refresh: busy; try again when pairing/diagnostics finish");
            return true;
        }
        const bool lLowPower = mChannels[lChannelIndex]->effectiveLowPower2W();
        const uint32_t lNow = millis();
        if (mMetadataRefreshHasRun[lChannelIndex] &&
            lNow - mMetadataRefreshLastMs[lChannelIndex] <
                ioHomeMetadataRefreshCooldownMs(lLowPower))
        {
            logInfoP("Metadata refresh: node 0x%06X rate-limited (%lu ms cooldown)",
                     lNodeId,
                     static_cast<unsigned long>(ioHomeMetadataRefreshCooldownMs(lLowPower)));
            return true;
        }
        mMetadataRefreshHasRun[lChannelIndex] = true;
        mMetadataRefreshLastMs[lChannelIndex] = lNow;
        mMetadataRefreshChannel = lChannelIndex;
        mMetadataRefreshStep = 0;
        mMetadataRefreshNextMs = lNow;
        mMetadataRefreshActive = true;
        logInfoP("Metadata refresh: scheduled 0x%06X (%s); pairing/key retained",
                 lNodeId, lLowPower ? "low-power pacing" : "normal pacing");
        return true;
    }

    if (lSub == "fp read" || lSub.rfind("fp read ", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.substr(strlen("fp read")));
        std::string lNodeText;
        std::string lIndicesText;
        uint32_t lNodeId = 0;
        if (!takeToken(lArgs, lNodeText) || !takeToken(lArgs, lIndicesText) ||
            !lArgs.empty() || !parseHex24(lNodeText, lNodeId) || lNodeId == 0)
        {
            logInfoP("Usage: iohc fp read <paired-2W-node-hex> <index[,index[,index]]> (1..16)");
            return true;
        }
        uint8_t lIndices[3] = {};
        uint8_t lExtInfo[3] = {1, 1, 1};
        uint8_t lCount = 0;
        size_t lStart = 0;
        while (lStart < lIndicesText.size() && lCount < 3)
        {
            const size_t lEnd = lIndicesText.find(',', lStart);
            const std::string lPart = lIndicesText.substr(lStart, lEnd - lStart);
            uint32_t lIndex = 0;
            if (!parseUnsignedDecimal(lPart, lIndex) || lIndex < 1 || lIndex > 16)
                break;
            lIndices[lCount++] = static_cast<uint8_t>(lIndex);
            if (lEnd == std::string::npos)
                lStart = lIndicesText.size();
            else
                lStart = lEnd + 1;
        }
        IoHomeFpSelection lSelection;
        uint8_t lPayload[5] = {};
        uint8_t lPayloadLen = 0;
        if (lStart != lIndicesText.size() ||
            !ioHomeFpSelectIndices(lIndices, lCount, lSelection) ||
            !ioHomeBuildFpRefreshRepresentation(lIndices, lExtInfo, lCount,
                                                lPayload, lPayloadLen))
        {
            logInfoP("FP read: use one to three distinct indices in 1..16");
            return true;
        }
        IoHomecontrolChannel *lChannel = nullptr;
        for (uint8_t i = 0; i < mNumChannels; ++i)
            if (mChannels[i] && mChannels[i]->isPaired() && !mChannels[i]->is1W() &&
                mChannels[i]->getNodeId() == lNodeId)
                lChannel = mChannels[i];
        if (!lChannel)
        {
            logInfoP("FP read: node 0x%06X is not paired 2W", static_cast<unsigned>(lNodeId));
            return true;
        }
        const std::string lPayloadHex = metadataHex(lPayload, lPayloadLen);
        logInfoP("FP read representation node=0x%06X FPI1=0x%02X FPI2=0x%02X OVPd=%s",
                 static_cast<unsigned>(lNodeId), static_cast<unsigned>(lSelection.fpi1),
                 static_cast<unsigned>(lSelection.fpi2), lPayloadHex.c_str());
        if (lCount != 1 || lIndices[0] > 3)
        {
            logInfoP("FP read: representation only; native multi/FPI2 RF layout is not capture-confirmed, no TX");
            return true;
        }
        logInfoP("FP read: captured native Private selector, raw reply only; no KO publication");
        logInfoP("FP read: %s", mController.sendDiagnosticFpRead(lChannel, lIndices[0])
                              ? "queued" : "queue failed");
        return true;
    }

    if(lSub.rfind("product context ",0)==0) {
        unsigned node=0,mode=0;char extra=0;
        if(sscanf(lSub.c_str(),"product context %x %u %c",&node,&mode,&extra)!=2||!node||node>0xFFFFFF||(mode!=6&&mode!=7&&mode!=9)) {
            logInfoP("Usage: iohc product context NODE MODE; 6=DefaultValueMin, 7=DefaultValueMax, 9=current alias");return true;
        }
        updateCommissioningJob();if(mCommissioningJob.active()||mRadioDiagnostic.active||mMetadataRefreshActive){logInfoP("Finish commissioning/diagnostics/metadata refresh first");return true;}
        IoHomecontrolChannel *channel=nullptr;for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->getNodeId()==node)channel=mChannels[c];
        logInfoP("Product context GET queued=%u; raw API31 observations, not physical temperature bounds",mController.requestMpFpContext(channel,mode));return true;
    }
    if(lSub.rfind("product read ",0)==0) {
        unsigned node=0,index=0;char extra=0;
        if(sscanf(lSub.c_str(),"product read %x %u %c",&node,&index,&extra)!=2||!node||node>0xFFFFFF||index>16) {
            logInfoP("Usage: iohc product read NODE INDEX; hex node, decimal index 0=MP/1..16=FP");return true;
        }
        updateCommissioningJob();
        if(mCommissioningJob.active()||mRadioDiagnostic.active||mMetadataRefreshActive){logInfoP("Finish commissioning/diagnostics/metadata refresh first");return true;}
        IoHomecontrolChannel *channel=nullptr;for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->getNodeId()==node)channel=mChannels[c];
        logInfoP("Individual product GET queued=%u; observations via API28, no KNX publication",mController.requestMpFpRead(channel,index));return true;
    }
    if (lSub.rfind("naia override ", 0) == 0 || lSub.rfind("naia cancel ", 0) == 0 ||
        lSub.rfind("naia mode ", 0) == 0) {
        using namespace IoHomeNaiaControl;
        unsigned channel = 0, target = 0, hours = 0, mode = 0;
        char confirmation[16]{}, extra = 0;
        Request request = Request::StartOverride;
        bool valid = sscanf(lSub.c_str(), "naia override %u %u %u %15s %c",
                            &channel, &target, &hours, confirmation, &extra) == 4 && target <= 350 && hours <= 24;
        if (!valid && lSub.rfind("naia cancel ", 0) == 0) {
            request = Request::CancelOverride;
            valid = sscanf(lSub.c_str(), "naia cancel %u %15s %c", &channel, confirmation, &extra) == 2;
        }
        if (!valid && lSub.rfind("naia mode ", 0) == 0) {
            request = Request::Mode;
            valid = sscanf(lSub.c_str(), "naia mode %u %u %15s %c", &channel, &mode, confirmation, &extra) == 3 && mode <= 7;
        }
        const bool queued = !iDebugKo && valid && channel >= 1 && channel <= mNumChannels &&
            !std::strcmp(confirmation, "confirm-naia") &&
            mController.requestNaiaControl(mChannels[channel-1], request, target, hours, mode);
        logInfoP("Naia control queued=%u; local console: override CH TENTHS HOURS, cancel CH, or mode CH 1|3|7, followed by confirm-naia", queued);
        return true;
    }
    if (lSub.rfind("naia read ", 0) == 0) {
        unsigned channel = 0, offset = 0;
        char extra = 0;
        if (sscanf(lSub.c_str(), "naia read %u %x %c", &channel, &offset, &extra) != 2 ||
            channel < 1 || channel > mNumChannels || offset > 0xFFFF) {
            logInfoP("Usage: iohc naia read CHANNEL HEX_OFFSET");
            return true;
        }
        updateCommissioningJob();
        const bool queued = !mCommissioningJob.active() && !mRadioDiagnostic.active &&
            !mMetadataRefreshActive && mController.requestNaiaReading(mChannels[channel-1], offset);
        logInfoP("Naia read queued=%u token=%lu", queued, (unsigned long)mController.objectReadToken());
        return true;
    }
    if (lSub.rfind("naia control-status ", 0) == 0) {
        unsigned channel = 0;
        char extra = 0;
        if (sscanf(lSub.c_str(), "naia control-status %u %c", &channel, &extra) == 1 && channel && channel <= mNumChannels)
            logInfoP("Naia control status=%u (0 idle, 1 pending, 2 verified, 3 refused, 4 unverified)",
                     unsigned(mController.naiaControlStatus(channel - 1)));
        return true;
    }
    if (lSub == "naia status") {
        char name[13]{};
        if (mController.naiaZoneName(0, name)) {
            for (uint8_t index = 0; mController.naiaZoneName(index, name); ++index)
                logInfoP("Naia zone name offset=%04X entry=%u name=%s",
                         mController.naiaReadingOffset(), index + 1U, name);
            return true;
        }
        IoHomeNaiaRead::Reading reading{};
        if (mController.naiaReading(reading))
            logInfoP("Naia offset=%04X value=%ld unit=%s", mController.naiaReadingOffset(),
                     (long)reading.value, IoHomeNaiaRead::unitName(reading.unit));
        else
            logInfoP("Naia value unavailable stage=%u", unsigned(mController.objectRead().stage()));
        return true;
    }
    if (lSub.rfind("alfea read ", 0) == 0) {
        unsigned channel = 0;
        char field[17]{}, extra = 0;
        if (sscanf(lSub.c_str(), "alfea read %u %16s %c", &channel, field, &extra) != 2 ||
            channel < 1 || channel > mNumChannels) {
            logInfoP("Usage: iohc alfea read CHANNEL heating|hot-water|outdoor|zone-temp|heating-target|hot-water-target|dhw-comfort|dhw-eco|zone2-temp|zone2-target (zone2 only on 2-zone units)");
            return true;
        }
        const uint16_t offset = !strcmp(field, "heating") ? IoHomeAlfeaRead::HeatingEnergy :
            !strcmp(field, "hot-water") ? IoHomeAlfeaRead::HotWaterEnergy :
            !strcmp(field, "outdoor") ? IoHomeAlfeaRead::OutdoorTemperature :
            !strcmp(field, "zone-temp") ? IoHomeAlfeaRead::ZoneTemperature :
            !strcmp(field, "heating-target") ? IoHomeAlfeaRead::ZoneHeatingTarget :
            !strcmp(field, "hot-water-target") ? IoHomeAlfeaRead::HotWaterTarget :
            !strcmp(field, "dhw-comfort") ? IoHomeAlfeaRead::HotWaterComfort :
            !strcmp(field, "dhw-eco") ? IoHomeAlfeaRead::HotWaterEco :
            !strcmp(field, "zone2-temp") ? IoHomeAlfeaRead::Zone2Temperature :
            !strcmp(field, "zone2-target") ? IoHomeAlfeaRead::Zone2HeatingTarget : 0;
        updateCommissioningJob();
        const bool queued = offset && !mCommissioningJob.active() && !mRadioDiagnostic.active &&
            !mMetadataRefreshActive && mController.requestAlfeaReading(mChannels[channel-1], offset,
                                                                          IoHomeAlfeaRead::secondZone(offset));
        logInfoP("Alfea read queued=%u token=%lu", queued, (unsigned long)mController.objectReadToken());
        return true;
    }
    if (lSub == "alfea status") {
        IoHomeAlfeaRead::Reading reading{};
        if (mController.alfeaReading(reading))
            logInfoP("Alfea offset=%04X value=%ld unit=%s", mController.alfeaReadingOffset(),
                (long)reading.value, reading.unit == IoHomeAlfeaRead::Unit::KWh ? "kWh" : "tenths_C");
        else
            logInfoP("Alfea value unavailable stage=%u", unsigned(mController.objectRead().stage()));
        return true;
    }
    if(lSub.rfind("object read ",0)==0) {
        unsigned node=0,provider=0,key=0,offset=0,span=0;char extra=0;
        if(sscanf(lSub.c_str(),"object read %x %x %x %u %u %c",&node,&provider,&key,&offset,&span,&extra)!=5||!node||node>0xFFFFFF||provider>255||key>65535||offset>65535||!span||span>1024) {
            logInfoP("Usage: iohc object read NODE PROVIDER KEY OFFSET SPAN; first three hex, offset/span decimal");return true;
        }
        updateCommissioningJob();if(mCommissioningJob.active()||mRadioDiagnostic.active||mMetadataRefreshActive){logInfoP("Finish/cancel commissioning or radio diagnostics before object read");return true;}
        IoHomecontrolChannel *channel=nullptr;for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->getNodeId()==node)channel=mChannels[c];
        const bool queued=mController.requestObjectRead(channel,provider,key,offset,span);
        logInfoP("Metadata object read queued=%u token=%lu; raw bytes only, no object write",queued,static_cast<unsigned long>(mController.objectReadToken()));return true;
    }
    if(lSub=="object status") {
        const auto &read=mController.objectRead();logInfoP("Object read token=%lu stage=%u disposition=%u negotiated=%u transferred=%u identityValid=%u; readback API 2C/2D, correlated only",static_cast<unsigned long>(mController.objectReadToken()),unsigned(read.stage()),read.disposition(),read.negotiated(),read.transferred(),mController.objectReadIdentityValid());return true;
    }
    if(lSub.rfind("object cancel ",0)==0) {
        unsigned token=0;char extra=0;if(sscanf(lSub.c_str(),"object cancel %u %c",&token,&extra)!=1||!token){logInfoP("Usage: iohc object cancel TOKEN (decimal)");return true;}
        logInfoP("Object read cancelled=%u; bytes already on air cannot be retracted",mController.cancelObjectRead(token));return true;
    }
    if(lSub.rfind("sensor monitor ",0)==0||lSub.rfind("sensor monitor-stop ",0)==0||lSub.rfind("sensor monitor-status ",0)==0) {
        const bool start=lSub.rfind("sensor monitor ",0)==0,stop=lSub.rfind("sensor monitor-stop ",0)==0;
        unsigned node=0,interval=0,duration=0;char extra=0;
        const int count=start?sscanf(lSub.c_str(),"sensor monitor %x %u %u %c",&node,&interval,&duration,&extra):
            stop?sscanf(lSub.c_str(),"sensor monitor-stop %x %c",&node,&extra):sscanf(lSub.c_str(),"sensor monitor-status %x %c",&node,&extra);
        if(count!=(start?3:1)||!node||node>0xFFFFFF){logInfoP("Usage: iohc sensor monitor NODE INTERVAL_S DURATION_S | monitor-stop NODE | monitor-status NODE");return true;}
        uint8_t c=16;for(uint8_t i=0;i<mNumChannels;i++)if(mChannels[i]&&mChannels[i]->getNodeId()==node)c=i;
        if(c>=16){logInfoP("Sensor monitor: node is not assigned");return true;}
        if(start)logInfoP("Raw sensor monitor started=%u; chosen host timing, no auto-subscription",mController.startSensorMonitor(mChannels[c],interval,duration));
        else if(stop)logInfoP("Sensor monitor stopped=%u; an already queued read remains active",mController.stopSensorMonitor(c));
        else {const auto *monitor=mController.sensorMonitor(c);logInfoP("Sensor monitor active=%u node=%06lX intervalMs=%lu durationMs=%lu queued=%lu; correlated raw observations only",monitor->active,static_cast<unsigned long>(monitor->node),static_cast<unsigned long>(monitor->intervalMs),static_cast<unsigned long>(monitor->durationMs),static_cast<unsigned long>(monitor->requests));}
        return true;
    }
    if(lSub.rfind("sensor subscribe-default ",0)==0) {
        unsigned node=0,backbone=0;char extra=0;
        if(sscanf(lSub.c_str(),"sensor subscribe-default %x %x %c",&node,&backbone,&extra)!=2||!node||node>0xFFFFFF||!backbone||backbone>0xFFFFFF) {
            logInfoP("Usage: iohc sensor subscribe-default NODE BACKBONE (hex; established target backbone required)");return true;
        }
        IoHomecontrolChannel *channel=nullptr;
        for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->getNodeId()==node)channel=mChannels[c];
        const bool idle=!mCommissioningJob.active()&&!mMetadataRefreshActive&&!mRadioDiagnostic.active;
        logInfoP("Default sensor subscription queued=%u; explicit configuration write, one attempt; peer acceptance unqualified",idle&&mController.requestDefaultSensorSubscription(channel,backbone));return true;
    }
    if(lSub.rfind("sensor info ",0)==0) {
        unsigned node=0;char extra=0;
        if(sscanf(lSub.c_str(),"sensor info %x %c",&node,&extra)!=1||!node||node>0xFFFFFF){logInfoP("Usage: iohc sensor info NODE");return true;}
        IoHomecontrolChannel *channel=nullptr;
        for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->getNodeId()==node)channel=mChannels[c];
        logInfoP("Sensor information query queued=%u; read-only FF form, no subscription write",mController.requestSensorInformation(channel));return true;
    }
    if(lSub.rfind("priority read ",0)==0 || lSub.rfind("sensor read ",0)==0) {
        const bool priority=lSub.rfind("priority read ",0)==0;
        unsigned node=0,level=0;char extra=0;
        const int count=priority?sscanf(lSub.c_str(),"priority read %x %u %c",&node,&level,&extra):sscanf(lSub.c_str(),"sensor read %x %c",&node,&extra);
        if(count!=(priority?2:1)||node>0xFFFFFF||level>7){logInfoP("Usage: iohc priority read NODE LEVEL(0..7) | iohc sensor read NODE");return true;}
        IoHomecontrolChannel *channel=nullptr;
        for(uint8_t c=0;c<mNumChannels;c++)if(mChannels[c]&&mChannels[c]->getNodeId()==node)channel=mChannels[c];
        const bool queued=priority?mController.requestPriority(channel,level):mController.requestSensorStatus(channel);
        logInfoP("Read request queued=%u; responses are correlated observations, sensor physical units remain unknown",queued);return true;
    }
    if(lSub=="2wrecovery status") {
        logInfoP("2W persistence: ready=%u failed=%u committed=%u; restore/storage repair required on failure; no automatic erase",mNetworkStoreReady,mNetworkStoreFailed,mNetworkHasCommit);
        return true;
    }
    if(lSub.rfind("1wrecovery resync ",0)==0) {
        unsigned channel=0,node=0,counter=0;char confirmation[16]{},extra=0;
        const bool valid=sscanf(lSub.c_str(),"1wrecovery resync %u %x %u %15s %c",&channel,&node,&counter,confirmation,&extra)==4&&
            channel>=1&&channel<=mNumChannels&&node<=0xFFFFFF&&counter<=UINT16_MAX&&!strcmp(confirmation,"confirm");
        logInfoP("1W counter resync: %s; forward-only local administration, no RF TX or enrollment, peer acceptance unknown",
            valid&&mController.resyncOneWayCounter(channel-1,node,counter,true)?"durably reserved":"rejected");return true;
    }
    if(lSub.rfind("registercross ",0)==0) {
        unsigned channel=0,a=0,b=0;char extra=0;
        const bool valid=sscanf(lSub.c_str(),"registercross %u %x %x %c",&channel,&a,&b,&extra)==3&&channel>=1&&channel<=mNumChannels&&a<=0x1FF&&b<=0x1FF;
        logInfoP("A/B/A read diagnostic started=%u (explicit raw reads, no capability inference)",
            valid&&mController.startAtlanticCrossRead(mChannels[channel-1],a,b));return true;
    }
    if(lSub.rfind("automatic position ",0)==0) {
        unsigned channel=0,percent=0;char extra=0;
        const bool valid=sscanf(lSub.c_str(),"automatic position %u %u %c",&channel,&percent,&extra)==2&&channel>=1&&channel<=mNumChannels&&percent<=100;
        logInfoP("Automatic position: queued=%u (wire closed percent, level 7; no priority escalation)",
            valid&&mController.sendAutomaticPosition(mChannels[channel-1],percent));return true;
    }
    if(lSub.rfind("automatic status ",0)==0) {
        unsigned channel=0;char extra=0;
        if(sscanf(lSub.c_str(),"automatic status %u %c",&channel,&extra)==1&&channel>=1&&channel<=mNumChannels)
            logInfoP("Automation lock=%u (0 unknown, 1 free, 2 locked; physical cause unknown)",unsigned(mController.automationLock(channel-1)));
        return true;
    }
    if (lSub == "1wrecovery status")
    {
        logInfoP("1W recovery: required=%u reason=%u; delivery/peer counter is unconfirmed",
                 mController.oneWayRecoveryRequired(), static_cast<unsigned>(mController.oneWayRecovery()));
        logInfoP("On a journal fault: preserve backup/evidence, repair storage and restart; do not roll back counters or erase the journal.");
        logInfoP("For peer desynchronization: use the documented original-peer reenrollment procedure; no universal rolling-window reset is assumed.");
        return true;
    }

    if(lSub.rfind("codec heating ",0)==0) {
        unsigned raw=0;char extra=0;IoHomeHeatingLevel level;
        if(sscanf(lSub.c_str(),"codec heating %x %c",&raw,&extra)!=1||raw>0xFFFF||!ioHomeDecodeHeatingLevel(raw,level)) {
            logInfoP("Unknown heating-level value; no off fallback and no TX");return true;
        }
        logInfoP("Heating MP / maximum-level FP10: raw=%04X level=%s (explicit product interpretation; no TX)",raw,ioHomeHeatingLevelName(level));return true;
    }
    if(lSub.rfind("codec siren ",0)==0) {
        unsigned sound=0,options=0;char extra=0;
        if(sscanf(lSub.c_str(),"codec siren %x %x %c",&sound,&options,&extra)!=2||sound>0xFFFF||options>0xFFFF) {
            logInfoP("Usage: iohc codec siren SOUND16 OPTIONS16 (offline only)");return true;
        }
        const auto value=ioHomeDecodeSirenSequence(sound,options);
        logInfoP("Siren: durationUnits=%u defaultDuration=%u defaultPattern=%u dutyRaw=%u repetitions=%u unlimited=%u volume=%u knownVolume=%u visual=%u knownVisual=%u; no TX",value.durationUnits,value.defaultDuration,value.defaultPattern,value.dutyCycleRaw,value.repetitions,value.unlimited,value.volume,value.knownVolume,value.visual,value.knownVisual);return true;
    }
    if(lSub.rfind("codec modes ",0)==0) {
        char product[16]{};unsigned caps=0,modes=0;char extra=0;
        if(sscanf(lSub.c_str(),"codec modes %15s %x %x %c",product,&caps,&modes,&extra)!=3||caps>0xFFFF||modes>0xFFFF) {
            logInfoP("Usage: iohc codec modes heatpump|atlantic-dhw FP15 FP16 (offline only)");return true;
        }
        if(!strcmp(product,"heatpump")) {
            const auto value=ioHomeDecodeHeatPumpModes(caps,modes);
            logInfoP("Heat-pump pairs: global=%u heating=%u cooling=%u away=%u pool=%u dhw=%u (0/3 unnamed,1 on,2 off); unknownCaps=%04X unknownModes=%04X; no TX",unsigned(value.global),unsigned(value.modes[0]),unsigned(value.modes[1]),unsigned(value.modes[2]),unsigned(value.modes[3]),unsigned(value.modes[4]),value.uninterpretedCapabilities,value.uninterpretedModes);
        } else if(!strcmp(product,"atlantic-dhw")) {
            const auto value=ioHomeDecodeAtlanticDhwModes(caps,modes);
            logInfoP("Atlantic DHW pairs: relaunch=%u absence=%u (0 keep,1 on,2 off,3 unused); unknownCaps=%04X unknownModes=%04X; no TX",unsigned(value.relaunchMode),unsigned(value.absenceMode),value.uninterpretedCapabilities,value.uninterpretedModes);
        } else logInfoP("Unknown explicit product; no inferred mode decoder");
        return true;
    }

    if (lSub == "codec temp" || lSub.rfind("codec temp ", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.substr(strlen("codec temp")));
        std::string lProductText, lIndexText, lRawText, lMinimumText, lMaximumText, lComfortText;
        IoHomeTemperatureProduct lProduct;
        IoHomeTemperatureContext lContext;
        uint32_t lIndex = 0, lRaw = 0, lMinimum = 0, lMaximum = 0, lComfort = 0;
        bool lValid = takeToken(lArgs, lProductText) && takeToken(lArgs, lIndexText) &&
                      takeToken(lArgs, lRawText) && ioHomeTemperatureProductByName(lProductText.c_str(), lProduct) &&
                      parseUnsignedDecimal(lIndexText, lIndex) && lIndex <= 16 &&
                      parseHex24(lRawText, lRaw) && lRaw <= 0xFFFF;
        if (lValid && !lArgs.empty())
        {
            lValid = takeToken(lArgs, lMinimumText) && takeToken(lArgs, lMaximumText) &&
                     parseUnsignedDecimal(lMinimumText, lMinimum) && lMinimum <= 0xFFFF &&
                     parseUnsignedDecimal(lMaximumText, lMaximum) && lMaximum <= 0xFFFF;
            lContext.hasBounds = lValid;
            lContext.minimumCentikelvin = static_cast<uint16_t>(lMinimum);
            lContext.maximumCentikelvin = static_cast<uint16_t>(lMaximum);
            if (lValid && !lArgs.empty())
            {
                lValid = takeToken(lArgs, lComfortText) && parseHex24(lComfortText, lComfort) && lComfort <= 0xFFFF;
                lContext.hasComfort = lValid;
                lContext.comfortRaw = static_cast<uint16_t>(lComfort);
            }
        }
        double lTemperature = 0;
        if (!lValid || !lArgs.empty() ||
            !ioHomeDecodeProductTemperature(lProduct, static_cast<uint8_t>(lIndex),
                                            static_cast<uint16_t>(lRaw), lContext, lTemperature))
        {
            logInfoP("Temperature codec: unknown/invalid product, slot, raw word or required context; no TX");
            logInfoP("Usage: iohc codec temp PRODUCT INDEX RAW16 [MIN_CK MAX_CK [COMFORT_RAW]]");
            return true;
        }
        const auto presentation=ioHomeTemperaturePresentation(lProduct,static_cast<uint8_t>(lIndex));
        logInfoP("Physical presentation: %s; no qualified KO publication",
                 presentation.quantity==IoHomeQuantity::Celsius ? "Celsius DPT9.001" : "unknown physical quantity");
        logInfoP("Temperature codec %s index=%u raw=0x%04X numeric=%.3f (explicit product; no TX)",
                 lProductText.c_str(), static_cast<unsigned>(lIndex), static_cast<unsigned>(lRaw), lTemperature);
        return true;
    }

    if (lSub == "fp raw" || lSub.rfind("fp raw ", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.substr(strlen("fp raw")));
        std::string lNodeText;
        std::string lIndexText;
        std::string lRawText;
        uint32_t lNodeId = 0;
        uint32_t lIndex = 0;
        uint32_t lRaw = 0;
        if (!takeToken(lArgs, lNodeText) || !takeToken(lArgs, lIndexText) ||
            !takeToken(lArgs, lRawText) || !lArgs.empty() ||
            !parseHex24(lNodeText, lNodeId) || lNodeId == 0 ||
            !parseUnsignedDecimal(lIndexText, lIndex) || lIndex < 1 || lIndex > 16 ||
            !parseHex24(lRawText, lRaw) || lRaw > 0xFFFF)
        {
            logInfoP("Usage: iohc fp raw <paired-2W-node-hex> <FP1..FP16 index> <raw16 hex>");
            return true;
        }
        IoHomecontrolChannel *lChannel = nullptr;
        for (uint8_t i = 0; i < mNumChannels; ++i)
            if (mChannels[i] && mChannels[i]->isPaired() && !mChannels[i]->is1W() &&
                mChannels[i]->getNodeId() == lNodeId)
                lChannel = mChannels[i];
        if (!lChannel)
        {
            logInfoP("FP raw: node 0x%06X is not paired 2W", static_cast<unsigned>(lNodeId));
            return true;
        }
        const IoHomeFpSelection lSelection = ioHomeFpSelection(static_cast<uint8_t>(lIndex));
        logInfoP("WARNING: expert raw FP write; device-specific/discrete values can be dangerous. No percentage conversion or automatic retries.");
        logInfoP("FP raw node=0x%06X FP%u raw=0x%04X FPI1=0x%02X FPI2=0x%02X",
                 static_cast<unsigned>(lNodeId), static_cast<unsigned>(lIndex),
                 static_cast<unsigned>(lRaw), static_cast<unsigned>(lSelection.fpi1),
                 static_cast<unsigned>(lSelection.fpi2));
        uint8_t lPayload[IOHC_2W_RAW_EXEC_EXTENDED_LEN] = {};
        if (!ioHomeBuildDiagnosticFpRawPayload(static_cast<uint8_t>(lIndex),
                                               static_cast<uint16_t>(lRaw), lPayload))
        {
            logInfoP("FP raw: native RF FPI2/FP4+ Execute layout is unverified; no TX");
            return true;
        }
        const std::string lPayloadHex = metadataHex(lPayload, sizeof(lPayload));
        logInfoP("FP raw final Execute payload=%s", lPayloadHex.c_str());
        logInfoP("FP raw: %s", mController.sendRawTwoWayExecute(
                     lChannel, lPayload, sizeof(lPayload), true)
                     ? "queued single attempt" : "queue failed");
        return true;
    }

    if (lSub == "execute" || lSub.rfind("execute ", 0) == 0)
    {
        std::string lArgs = lSub.length() > strlen("execute")
                                ? trimSpaces(lSub.substr(strlen("execute")))
                                : std::string();
        std::string lDeviceText;
        std::string lFormat;
        if (!takeToken(lArgs, lDeviceText) || !takeToken(lArgs, lFormat))
        {
            logInfoP("Usage: iohc execute <device_id> short <6 bytes> | extended <8 bytes>");
            return true;
        }

        uint32_t lDeviceId = 0;
        if (!parseHex24(lDeviceText, lDeviceId) || lDeviceId == 0)
        {
            logInfoP("Execute: malformed device ID: %s", lDeviceText.c_str());
            return true;
        }

        uint8_t lExpectedLen = 0;
        if (lFormat == "short")
            lExpectedLen = IOHC_2W_RAW_EXEC_SHORT_LEN;
        else if (lFormat == "extended")
            lExpectedLen = IOHC_2W_RAW_EXEC_EXTENDED_LEN;
        else
        {
            logInfoP("Execute: format must be short or extended");
            return true;
        }

        uint8_t lPayload[IOHC_2W_RAW_EXEC_MAX_DATA] = {};
        bool lPayloadValid = true;
        for (uint8_t i = 0; i < lExpectedLen; ++i)
        {
            std::string lByteText;
            if (!takeToken(lArgs, lByteText))
            {
                lPayloadValid = false;
                break;
            }

            size_t lHexStart = 0;
            if (lByteText.length() == 4 && lByteText[0] == '0' &&
                (lByteText[1] == 'x' || lByteText[1] == 'X'))
                lHexStart = 2;
            if (lByteText.length() - lHexStart != 2 ||
                !isHexDigit(lByteText[lHexStart]) ||
                !isHexDigit(lByteText[lHexStart + 1]))
            {
                logInfoP("Execute: invalid hex payload byte: %s", lByteText.c_str());
                return true;
            }
            lPayload[i] = static_cast<uint8_t>((hexDigitValue(lByteText[lHexStart]) << 4) |
                                               hexDigitValue(lByteText[lHexStart + 1]));
        }
        if (!lPayloadValid || !lArgs.empty())
        {
            logInfoP("Execute: %s form requires exactly %u payload bytes",
                     lFormat.c_str(), static_cast<unsigned>(lExpectedLen));
            return true;
        }

        IoHomecontrolChannel *lChannel = nullptr;
        for (uint8_t i = 0; i < mNumChannels; ++i)
        {
            IoHomecontrolChannel *lCandidate = mChannels[i];
            if (lCandidate && lCandidate->isPaired() && !lCandidate->is1W() &&
                lCandidate->getNodeId() == lDeviceId)
            {
                lChannel = lCandidate;
                break;
            }
        }
        if (!lChannel)
        {
            logInfoP("Execute: unknown registered 2W device: %06X",
                     static_cast<unsigned>(lDeviceId));
            return true;
        }

        char lPayloadText[(IOHC_2W_RAW_EXEC_MAX_DATA * 3) + 1] = {};
        size_t lPayloadTextLen = 0;
        for (uint8_t i = 0; i < lExpectedLen; ++i)
        {
            const int lWritten = snprintf(lPayloadText + lPayloadTextLen,
                                          sizeof(lPayloadText) - lPayloadTextLen,
                                          i == 0 ? "%02X" : " %02X",
                                          static_cast<unsigned>(lPayload[i]));
            if (lWritten > 0)
                lPayloadTextLen += static_cast<size_t>(lWritten);
        }

        logInfoP("Manual EXECUTE");
        logInfoP("  dst=%06X", static_cast<unsigned>(lDeviceId));
        logInfoP("  format=%s", lFormat.c_str());
        logInfoP("  payload_len=%u", static_cast<unsigned>(lExpectedLen));
        logInfoP("  payload=%s", lPayloadText);
        logInfoP("  decoded: originator=0x%02X ACEI=0x%02X main=0x%02X modifier=0x%02X",
                 static_cast<unsigned>(lPayload[0]), static_cast<unsigned>(lPayload[1]),
                 static_cast<unsigned>(lPayload[2]), static_cast<unsigned>(lPayload[3]));
        if (lExpectedLen == IOHC_2W_RAW_EXEC_EXTENDED_LEN)
        {
            logInfoP("  decoded: ext_flag=0x%02X selector=0x%02X profile=0x%02X final=0x%02X",
                     static_cast<unsigned>(lPayload[4]), static_cast<unsigned>(lPayload[5]),
                     static_cast<unsigned>(lPayload[6]), static_cast<unsigned>(lPayload[7]));
        }
        if (lPayload[2] <= 0xC8)
        {
            logInfoP("  decoded/inferred position=%u.%u%% (main/2)",
                     static_cast<unsigned>(lPayload[2] / 2U),
                     static_cast<unsigned>((lPayload[2] & 1U) ? 5U : 0U));
        }

        if (mController.sendRawTwoWayExecute(lChannel, lPayload, lExpectedLen))
            logInfoP("Manual EXECUTE queued for %06X", static_cast<unsigned>(lDeviceId));
        else
            logInfoP("Manual EXECUTE could not be queued for %06X", static_cast<unsigned>(lDeviceId));
        return true;
    }

    if (lSub.rfind("2wdiag", 0) == 0)
    {
        const std::string lArg = lSub.length() > 6 ? trimSpaces(lSub.substr(6)) : std::string();
        const auto parsePreamble = [&](const std::string &value, uint16_t &bytes) {
            const bool duration = value.size() > 2 && value.compare(value.size() - 2, 2, "ms") == 0;
            uint32_t number = 0;
            if (!parseUnsignedDecimal(duration ? value.substr(0, value.size() - 2) : value, number))
                return false;
            const uint64_t converted = duration ? ioHomePreambleBytesForMs(number) : number;
            if (!converted || converted > mController.max2WPreamble())
                return false;
            bytes = static_cast<uint16_t>(converted);
            return true;
        };
        if (lArg == "reset")
        {
            mController.setDiagnostic2WFrameVersion(0);
            mController.setDiagnostic2WPowerClass(TwoWayPowerClass::Automatic);
            mController.setDiagnostic2WStartPreamble(0);
            mController.setLowPower2WWakePreamble(IOHC_PREAMBLE_LONG);
            mController.setDiagnostic2WWakeBelief(true);
            mController.setDiagnosticDiscoverySettings(TwoWayDiscoverySettings{});
        }
        else if (lArg.rfind("discovery ", 0) == 0)
        {
            std::string lDiscoveryArgs = trimSpaces(lArg.substr(strlen("discovery ")));
            std::string lField;
            std::string lValue;
            if (!takeToken(lDiscoveryArgs, lField) || !takeToken(lDiscoveryArgs, lValue) || !lDiscoveryArgs.empty())
            {
                logInfoP("Usage: iohc 2wdiag discovery command|destination|ack|lowpower|preamble|listen VALUE");
                return true;
            }

            TwoWayDiscoverySettings lSettings = mController.diagnosticDiscoverySettings();
            bool lValid = true;
            if (lField == "command" || lField == "cmd")
            {
                if (lValue == "auto") lSettings.command = TwoWayDiscoveryCommandMode::Automatic;
                else if (lValue == "28" || lValue == "0x28") lSettings.command = TwoWayDiscoveryCommandMode::Discover28;
                else if (lValue == "2e" || lValue == "0x2e") lSettings.command = TwoWayDiscoveryCommandMode::Discover2E;
                else if (lValue == "2a" || lValue == "0x2a" || lValue == "spe") lSettings.command = TwoWayDiscoveryCommandMode::DiscoverSPE;
                else lValid = false;
            }
            else if (lField == "destination" || lField == "dest")
            {
                if (lValue == "auto") lSettings.destination = TwoWayDiscoveryDestinationMode::Automatic;
                else if (lValue == "remote_controller" || lValue == "fffb" || lValue == "0x00fffb") lSettings.destination = TwoWayDiscoveryDestinationMode::RemoteController;
                else if (lValue == "3b" || lValue == "0x00003b") lSettings.destination = TwoWayDiscoveryDestinationMode::DiscoverAll;
                else if (lValue == "3f" || lValue == "0x00003f") lSettings.destination = TwoWayDiscoveryDestinationMode::DiscoverAlt;
                else if (lValue == "1bb" || lValue == "0x0001bb") lSettings.destination = TwoWayDiscoveryDestinationMode::LightingDiscoverAll;
                else if (lValue == "1bf" || lValue == "0x0001bf") lSettings.destination = TwoWayDiscoveryDestinationMode::LightingDiscoverAlt;
                else lValid = false;
            }
            else if (lField == "ack" || lField == "lowpower" || lField == "lp")
            {
                TwoWayDiscoveryFlagMode lFlag = TwoWayDiscoveryFlagMode::Automatic;
                if (lValue == "off" || lValue == "0") lFlag = TwoWayDiscoveryFlagMode::Off;
                else if (lValue == "on" || lValue == "1") lFlag = TwoWayDiscoveryFlagMode::On;
                else if (lValue != "auto") lValid = false;
                if (lValid)
                {
                    if (lField == "ack") lSettings.ack = lFlag;
                    else lSettings.lowPower = lFlag;
                }
            }
            else if (lField == "preamble")
            {
                if (lValue == "auto") lSettings.preamble = TwoWayDiscoveryPreambleMode::Automatic;
                else if (lValue == "1024" || lValue == "long") lSettings.preamble = TwoWayDiscoveryPreambleMode::Long;
                else if (lValue == "32" || lValue == "normal") lSettings.preamble = TwoWayDiscoveryPreambleMode::Normal;
                else if (lValue == "8" || lValue == "short") lSettings.preamble = TwoWayDiscoveryPreambleMode::Short;
                else lValid = false;
            }
            else if (lField == "listen")
            {
                if (lValue == "auto") lSettings.listenChannels = TwoWayDiscoveryListenChannels::Automatic;
                else if (lValue == "recent" || lValue == "prefer_alternate_recent_aware" ||
                         lValue == "skip" || lValue == "skip_request") lSettings.listenChannels = TwoWayDiscoveryListenChannels::PreferAlternateRecentAware;
                else if (lValue == "all") lSettings.listenChannels = TwoWayDiscoveryListenChannels::All;
                else lValid = false;
            }
            else
            {
                lValid = false;
            }

            if (!lValid)
            {
                logInfoP("Usage: discovery command auto|28|2e|spe; destination auto|3b|3f|1bb|1bf|remote_controller; ack/lowpower auto|off|on; preamble auto|1024|32|8; listen auto|recent|all");
                return true;
            }
            mController.setDiagnosticDiscoverySettings(lSettings);
        }
        else if (lArg.rfind("version ", 0) == 0)
        {
            const std::string lVersion = trimSpaces(lArg.substr(8));
            if (lVersion != "auto" && lVersion != "3")
            {
                logInfoP("Usage: iohc 2wdiag version auto|3");
                return true;
            }
            mController.setDiagnostic2WFrameVersion(lVersion == "3" ? 3 : 0);
        }
        else if (lArg.rfind("power ", 0) == 0)
        {
            const std::string lPower = trimSpaces(lArg.substr(6));
            if (lPower == "auto" || lPower == "automatic")
                mController.setDiagnostic2WPowerClass(TwoWayPowerClass::Automatic);
            else if (lPower == "always" || lPower == "always-alive")
                mController.setDiagnostic2WPowerClass(TwoWayPowerClass::AlwaysAlive);
            else if (lPower == "low" || lPower == "low-power")
                mController.setDiagnostic2WPowerClass(TwoWayPowerClass::LowPower);
            else
            {
                logInfoP("Usage: iohc 2wdiag power auto|always|low");
                return true;
            }
        }
        else if (lArg.rfind("preamble ", 0) == 0)
        {
            const std::string lPreamble = trimSpaces(lArg.substr(9));
            if (lPreamble == "auto" || lPreamble == "automatic")
            {
                mController.setDiagnostic2WStartPreamble(0);
            }
            else
            {
                uint16_t lSymbols = 0;
                if (!parsePreamble(lPreamble, lSymbols))
                {
                    logInfoP("Usage: iohc 2wdiag preamble auto|1..%u|Nms", mController.max2WPreamble());
                    return true;
                }
                mController.setDiagnostic2WStartPreamble(lSymbols);
            }
        }
        else if (lArg.rfind("wake-preamble ", 0) == 0)
        {
            const std::string lValue = trimSpaces(lArg.substr(14));
            uint16_t lBytes = IOHC_PREAMBLE_LONG;
            if (lValue != "auto" && !parsePreamble(lValue, lBytes))
            {
                logInfoP("Usage: iohc 2wdiag wake-preamble auto|1..%u|Nms", mController.max2WPreamble());
                return true;
            }
            mController.setLowPower2WWakePreamble(lBytes);
        }
        else if (lArg.rfind("wake ", 0) == 0)
        {
            const std::string lWake = trimSpaces(lArg.substr(5));
            if (lWake == "on" || lWake == "1")
                mController.setDiagnostic2WWakeBelief(true);
            else if (lWake == "off" || lWake == "0")
                mController.setDiagnostic2WWakeBelief(false);
            else
            {
                logInfoP("Usage: iohc 2wdiag wake on|off");
                return true;
            }
        }
        else if (!lArg.empty() && lArg != "status")
        {
            logInfoP("Usage: iohc 2wdiag power ... | preamble ... | wake-preamble ... | wake on|off | discovery FIELD VALUE | status | reset");
            return true;
        }

        logInfoP("2W queued frame version: %s (runtime bench override, no negotiation)",
                 mController.diagnostic2WFrameVersion() == 3 ? "3" : "auto");
        const uint16_t lPreamble = mController.diagnostic2WStartPreamble();
        if (lPreamble == 0)
            logInfoP("2WDiag: power=%s startPreamble=automatic wakeBelief=%s runtime-only (continuations stay short)",
                     IoHomecontrolChannel::twoWayPowerClassName(mController.diagnostic2WPowerClass()),
                     mController.diagnostic2WWakeBelief() ? "on" : "off");
        else
            logInfoP("2WDiag: power=%s startPreamble=%u wakeBelief=%s runtime-only (continuations stay short)",
                     IoHomecontrolChannel::twoWayPowerClassName(mController.diagnostic2WPowerClass()),
                     static_cast<unsigned>(lPreamble),
                     mController.diagnostic2WWakeBelief() ? "on" : "off");
        logInfoP("2WDiag: lowPowerWakePreamble=%u maximumPreamble=%u", mController.lowPower2WWakePreamble(), mController.max2WPreamble());
        const TwoWayDiscoverySettings &lDiscovery = mController.diagnosticDiscoverySettings();
        logInfoP("2WDiag discovery: cmd=%s dest=%s ack=%s lp=%s preamble=%s listen=%s runtime-only",
                 discoveryCommandName(lDiscovery.command),
                 discoveryDestinationName(lDiscovery.destination),
                 discoveryFlagName(lDiscovery.ack),
                 discoveryFlagName(lDiscovery.lowPower),
                 discoveryPreambleName(lDiscovery.preamble),
                 discoveryListenName(lDiscovery.listenChannels));
        return true;
    }
    if (lSub == "2wtrace clear") {mController.clearTwoWayTrace();return true;}
    if (lSub == "2wtrace csv") {mController.printTwoWayAttemptCsv();return true;}
    if (lSub == "2wtrace") {mController.printTwoWayTrace();return true;}
    if (lSub.substr(0, 6) == "status")
    {
        logInfoP("2W sender gateway=%06X importedHub=%06X extractionDevice=%06X identity_collision=%u; serial numbers are separate metadata",
            mController.getOwnNodeId(),mKeyImportHubNodeId,mKeyImportExtractionNodeId,mController.twoWayIdentityCollision());
        if (lSub.length() > 7)
        {
            uint8_t lIdx = 0;
            if (parseChannelIndex(lSub.substr(7, 2), mNumChannels, lIdx))
            {
                IoHomecontrolChannel *lCh = mChannels[lIdx];
                const bool lOneWayBroadcastOnly = lCh->is1W() && lCh->isOneWayEnrolled() && !lCh->isPaired();
                logInfoP("Ch%02d: %s device=0x%06X%s", lIdx + 1,
                         lOneWayBroadcastOnly ? "1W-ENROLLED" : (lCh->isOperational() ? "PAIRED" : (lCh->is1W() ? "not enrolled" : "unpaired")),
                         lCh->getNodeId(),
                         lCh->is1W() ? " [1W]" : " [2W]");
                if (lCh->is1W())
                {
                    IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(lCh);
                    const uint8_t lProfileIndex = oneWayProfileIndex(lProfile);
                    logInfoP("  2W identity: node=0x%06X key=%s",
                             mController.getOwnNodeId(),
                             keyStateText(mController.getSystemKey()));
                    const uint32_t lBoundTarget = lCh->isPaired() ? lCh->getNodeId() : lCh->getConfigured1WTargetNodeId();
                    logInfoP("  1W remote: profile=ch%02u node=0x%06X key=%s type=%u target=%s0x%06X mfg=0x%02X seq=0x%04X reserved=0x%04X lastPairMode=%s",
                             static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1),
                             lProfile ? lProfile->getOneWayControllerNodeId() : 0,
                             lProfile ? keyStateText(lProfile->getOneWayControllerKey()) : "missing",
                             static_cast<unsigned>(lCh->getConfigured1WBroadcastType()),
                             lBoundTarget == 0 ? "broadcast-only/no-bind " : "",
                             static_cast<unsigned long>(lBoundTarget),
                             static_cast<unsigned>(lProfile ? lProfile->getOneWayControllerManufacturer() : 0),
                             static_cast<unsigned>(lProfile ? lProfile->getSequence1W() : 0),
                             static_cast<unsigned>(lProfile ? lProfile->getReservedSequence1W() : 0),
                             IoHomeController::pairing1WModeName(mController.lastPairing1WMode()));
                    logOneWayWireProfile(mController, lCh);
                }
                else
                {
                    const bool lEffectiveLowPower = lCh->effectiveLowPower2W();
                    logInfoP("  2W device: node=0x%06X key=%s configured=%s learned=%s effective=%s startPreamble=%u wakeBelief=%s",
                             lCh->getNodeId(),
                             keyStateText(lCh->getEncryptionKey()),
                             IoHomecontrolChannel::twoWayPowerClassName(lCh->getConfigured2WPowerClass()),
                             lCh->hasLearnedLowPower2W()
                                 ? (lCh->isLowPower2W() ? "low-power" : "always-alive")
                                 : "unknown",
                             lEffectiveLowPower ? "low-power" : "always-alive",
                             static_cast<unsigned>(lEffectiveLowPower ? IOHC_PREAMBLE_LONG
                                                                      : mController.normal2WStartPreamble()),
                             mController.diagnostic2WWakeBelief() ? "on" : "off");
                    const IoHomeProtocolIdentity &lMetadata = lCh->getProtocolIdentity();
                    if (lMetadata.valid)
                    {
                        logInfoP("  Protocol: ioAddress=0x%06X class=%s profile=%u subProfile=%u nodeType=0x%04X manufacturer=%s(%u) ioBackboneAddress=%s source=%s keyState=%s keyStateSource=%s",
                                 lCh->getIoAddress(),
                                 ioHomeNodeClassName(lMetadata.nodeClass),
                                 static_cast<unsigned>(lMetadata.profile),
                                 static_cast<unsigned>(lMetadata.subProfile),
                                 static_cast<unsigned>(lMetadata.nodeTypeSubType),
                                 ioHomeManufacturerName(lMetadata.manufacturerId),
                                 static_cast<unsigned>(lMetadata.manufacturerId),
                                 lMetadata.hasIoBackboneAddress ? "present" : "n/a",
                                 ioHomeMetadataSourceName(lMetadata.metadataSource),
                                 ioHomeKeyStateKnown(lMetadata)
                                     ? ioHomeKeyStateName(lMetadata.keyState)
                                     : "n/a",
                                 ioHomeKeyStateKnown(lMetadata)
                                     ? ioHomeMetadataSourceName(lMetadata.keyStateSource)
                                     : "n/a");
                        const IoHomeProfileDescriptor *lProfile =
                            ioHomeProfileDescriptor(lMetadata);
                        logInfoP("  Appendix-2 profile: %s MP=%s FP1=%s FP2=%s FP3=%s",
                                 lProfile ? lProfile->label : "unknown",
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 0)),
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 1)),
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 2)),
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 3)));
                        for (uint8_t lIndex = 1; lIndex <= 16; ++lIndex)
                        {
                            const auto lParameter = ioHomeParameterDescriptor(lProfile, lIndex);
                            if (lParameter.source == IoHomeParameterSource::Ovpd)
                                logInfoP("  OVPd read semantic: FP%u=%s writable=%u",
                                         lIndex, ioHomeParameterSemanticName(lParameter.semantic),
                                         lParameter.writable ? 1U : 0U);
                        }
                        if (lMetadata.hasIoBackboneAddress)
                            logInfoP("  protocol identity ioBackboneAddress: 0x%06X", lMetadata.ioBackboneAddress);
                        if (lMetadata.hasMib)
                            logInfoP("  metadata MIB=0x%02X powerSaveMode=%s(%u) ioMembershipFlag=%u rfSupportInNode=%u bit4=%u[unknown] bit5=%u[provisional SyncCtrlGrp candidate] responseTimeClass=%u KLFHint=%ums VelocetHint=%us captureUnitConfirmed=%u",
                                     static_cast<unsigned>(lMetadata.multiInfoByte),
                                     ioHomePowerModeName(lMetadata.powerSaveMode),
                                     static_cast<unsigned>(lMetadata.powerSaveModeRaw),
                                     lMetadata.ioMembershipFlag ? 1U : 0U,
                                     lMetadata.rfSupportInNode ? 1U : 0U,
                                     (lMetadata.multiInfoByte & IOHC_DISCOVERY_UNKNOWN_BIT4_MASK) ? 1U : 0U,
                                     lMetadata.syncControlGroupCandidate ? 1U : 0U,
                                     static_cast<unsigned>(lMetadata.responseTimeClass),
                                     static_cast<unsigned>(lMetadata.klfTurnaroundHintMs),
                                     static_cast<unsigned>(lMetadata.klfTurnaroundHintMs),
                                     lMetadata.responseTimeUnitConfirmed ? 1U : 0U);
                    }
                    if(IoHomePilotWire::identity(lMetadata))
                        logInfoP("       family=Thermor_PASS_Actuator pilot_wire diagnosis_only=1 generic_execute=blocked physical_readback=unqualified");
                    const IoHomeProductIdentityEvidence &lEnrichment =
                        lCh->getProductIdentityEvidence();
                    logInfoP("  Model suggestion: %s",
                             ioHomeProductSuggestionName(ioHomeProductSuggestion(lCh->getNodeId(), lMetadata, lEnrichment)));
                    logInfoP("  retained-source semantic family: %s (no write authorization)",
                             ioHomeBoundProductFamilyName(ioHomeBindProductFamily(lMetadata, lEnrichment)));
                    logInfoP("  Product identification: manufacturerSubType=%u productFamily=%s confidence=%s manufacturerConflict=%u",
                             static_cast<unsigned>(lEnrichment.manufacturerSubType),
                             lEnrichment.productFamilyLabel[0] ? lEnrichment.productFamilyLabel : "unmatched",
                             ioHomeIdentificationConfidenceName(ioHomeIdentificationConfidence(lMetadata, lEnrichment)),
                             lEnrichment.manufacturerSignatureInconsistent ? 1U : 0U);
                    logInfoP("  enrichment: name=%s GI1=%s ascii=%s GI2=%s GI2Type=%s%u/%u GI3=%s",
                             lCh->getDeviceName()[0] ? lCh->getDeviceName() : "n/a",
                             lEnrichment.generalInfo1Len
                                 ? metadataHex(lEnrichment.generalInfo1, lEnrichment.generalInfo1Len).c_str()
                                 : "n/a",
                             lEnrichment.generalInfo1Len
                                 ? metadataAscii(lEnrichment.generalInfo1, lEnrichment.generalInfo1Len).c_str()
                                 : "n/a",
                             lEnrichment.generalInfo2Len
                                 ? metadataHex(lEnrichment.generalInfo2, lEnrichment.generalInfo2Len).c_str()
                                 : "n/a",
                             lEnrichment.generalInfo2TypeValid
                                 ? (lEnrichment.generalInfo2MatchesDiscovery ? "match " : "mismatch ")
                                 : "n/a ",
                             static_cast<unsigned>(lEnrichment.generalInfo2Profile),
                             static_cast<unsigned>(lEnrichment.generalInfo2SubProfile),
                             lEnrichment.generalInfo3Len
                                 ? metadataHex(lEnrichment.generalInfo3, lEnrichment.generalInfo3Len).c_str()
                                 : "n/a");
                    logInfoP("  GI3 query: outcome=%s errorRaw=%s",
                             ioHomeGeneralInfo3OutcomeName(lEnrichment.generalInfo3Outcome),
                             lEnrichment.generalInfo3ErrorResponseLen
                                 ? metadataHex(lEnrichment.generalInfo3ErrorResponse,
                                               lEnrichment.generalInfo3ErrorResponseLen).c_str()
                                 : "n/a");
                    const TwoWayDiscoverySettings &lDiscovery = lCh->getConfigured2WDiscoverySettings();
                    const TwoWayDiscoveryFrameOptions lResolvedDiscovery =
                        mController.resolveTwoWayDiscoveryOptions(IoHomeCommand::DiscoverRequest, lDiscovery);
                    logInfoP("  2W discovery: configured cmd=%s dest=%s ack=%s lp=%s preamble=%s listen=%s; effective cmd=0x%02X dst=0x%06X ack=%u lp=%u preamble=%u listen=%s",
                             discoveryCommandName(lDiscovery.command), discoveryDestinationName(lDiscovery.destination),
                             discoveryFlagName(lDiscovery.ack), discoveryFlagName(lDiscovery.lowPower),
                             discoveryPreambleName(lDiscovery.preamble), discoveryListenName(lDiscovery.listenChannels),
                             static_cast<unsigned>(static_cast<uint8_t>(lResolvedDiscovery.command)),
                             lResolvedDiscovery.destination, lResolvedDiscovery.ackCapable ? 1U : 0U,
                             lResolvedDiscovery.lowPower ? 1U : 0U,
                             static_cast<unsigned>(lResolvedDiscovery.preamble),
                             discoveryListenName(lResolvedDiscovery.listenChannels));
                }
                logInfoP("  exchanges: timeout=%u authenticated-unconfirmed=%u",
                         static_cast<unsigned>(lCh->exchangeTimeoutCount()),
                         static_cast<unsigned>(lCh->unconfirmedExchangeCount()));
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Ch%02d %s %06X", lIdx + 1,
                                                    lCh->isOperational() ? "P" : "-",
                                                    lCh->getNodeId());
            }
            else
            {
                logInfoP("Invalid channel: %s", lSub.substr(7).c_str());
            }
        }
        else
        {
            logInfoP("Auto-SPE post-pair discovery: %s%s",
                     mAutoSpeDiscoveryAfterPairing ? "on" : "off",
                     mPendingPostPairSpeDiscovery ? " (pending)" : "");
            logInfoP("2W identity: node=0x%06X key=%s",
                     mController.getOwnNodeId(),
                     keyStateText(mController.getSystemKey()));
            for (uint8_t i = 0; i < mNumChannels; i++)
            {
                IoHomecontrolChannel *lCh = mChannels[i];
                if (lCh->is1W())
                {
                    IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(lCh);
                    const bool lOneWayBroadcastOnly = lCh->isOneWayEnrolled() && !lCh->isPaired();
                    logInfoP("Ch%02d: %s [1W] device=0x%06X remote=0x%06X key=%s type=%u acei=0x%02X mfg=0x%02X seq=0x%04X lastPairMode=%s", i + 1,
                             lOneWayBroadcastOnly ? "1W-ENROLLED" : (lCh->isOneWayEnrolled() ? "PAIRED" : "not enrolled"),
                             lCh->isPaired() ? lCh->getNodeId() : lCh->getConfigured1WTargetNodeId(),
                             lProfile ? lProfile->getOneWayControllerNodeId() : 0,
                             lProfile ? keyStateText(lProfile->getOneWayControllerKey()) : "missing",
                             static_cast<unsigned>(lCh->getConfigured1WBroadcastType()),
                             static_cast<unsigned>(lCh->getConfigured1WAcei()),
                             static_cast<unsigned>(lProfile ? lProfile->getOneWayControllerManufacturer() : 0),
                             static_cast<unsigned>(lProfile ? lProfile->getSequence1W() : 0),
                             IoHomeController::pairing1WModeName(mController.lastPairing1WMode()));
                    logOneWayWireProfile(mController, lCh);
                }
                else
                {
                    const bool lEffectiveLowPower = lCh->effectiveLowPower2W();
                    logInfoP("Ch%02d: %s [2W] node=0x%06X key=%s configured=%s learned=%s effective=%s startPreamble=%u", i + 1,
                             lCh->isPaired() ? "PAIRED" : "unpaired",
                             lCh->getNodeId(),
                             keyStateText(lCh->getEncryptionKey()),
                             IoHomecontrolChannel::twoWayPowerClassName(lCh->getConfigured2WPowerClass()),
                             lCh->hasLearnedLowPower2W()
                                 ? (lCh->isLowPower2W() ? "low-power" : "always-alive")
                                 : "unknown",
                             lEffectiveLowPower ? "low-power" : "always-alive",
                             static_cast<unsigned>(lEffectiveLowPower ? IOHC_PREAMBLE_LONG
                                                                      : mController.normal2WStartPreamble()));
                    const IoHomeProtocolIdentity &lMetadata = lCh->getProtocolIdentity();
                    if (lMetadata.valid)
                    {
                        logInfoP("       Protocol: ioAddress=0x%06X class=%s profile=%u subProfile=%u nodeType=0x%04X manufacturer=%s(%u) source=%s keyState=%s keyStateSource=%s MIB=%s",
                                 lCh->getIoAddress(),
                                 ioHomeNodeClassName(lMetadata.nodeClass),
                                 static_cast<unsigned>(lMetadata.profile),
                                 static_cast<unsigned>(lMetadata.subProfile),
                                 static_cast<unsigned>(lMetadata.nodeTypeSubType),
                                 ioHomeManufacturerName(lMetadata.manufacturerId),
                                 static_cast<unsigned>(lMetadata.manufacturerId),
                                 ioHomeMetadataSourceName(lMetadata.metadataSource),
                                 ioHomeKeyStateKnown(lMetadata)
                                     ? ioHomeKeyStateName(lMetadata.keyState)
                                     : "n/a",
                                 ioHomeKeyStateKnown(lMetadata)
                                     ? ioHomeMetadataSourceName(lMetadata.keyStateSource)
                                     : "n/a",
                                 lMetadata.hasMib ? "present" : "n/a");
                        const IoHomeProfileDescriptor *lProfile =
                            ioHomeProfileDescriptor(lMetadata);
                        logInfoP("       Appendix-2 profile %s MP=%s FP1=%s FP2=%s FP3=%s",
                                 lProfile ? lProfile->label : "unknown",
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 0)),
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 1)),
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 2)),
                                 ioHomeParameterSemanticName(ioHomeParameterSemantic(lProfile, 3)));
                        if (lMetadata.hasMib)
                            logInfoP("       MIB=0x%02X powerSaveMode=%s(%u) ioMembershipFlag=%u rfSupportInNode=%u bit4=%u[unknown] bit5=%u[provisional SyncCtrlGrp candidate] responseTimeClass=%u KLFHint=%ums VelocetHint=%us captureUnitConfirmed=%u",
                                     static_cast<unsigned>(lMetadata.multiInfoByte),
                                     ioHomePowerModeName(lMetadata.powerSaveMode),
                                     static_cast<unsigned>(lMetadata.powerSaveModeRaw),
                                     lMetadata.ioMembershipFlag ? 1U : 0U,
                                     lMetadata.rfSupportInNode ? 1U : 0U,
                                     (lMetadata.multiInfoByte & IOHC_DISCOVERY_UNKNOWN_BIT4_MASK) ? 1U : 0U,
                                     lMetadata.syncControlGroupCandidate ? 1U : 0U,
                                     static_cast<unsigned>(lMetadata.responseTimeClass),
                                     static_cast<unsigned>(lMetadata.klfTurnaroundHintMs),
                                     static_cast<unsigned>(lMetadata.klfTurnaroundHintMs),
                                     lMetadata.responseTimeUnitConfirmed ? 1U : 0U);
                    }
                    if(IoHomePilotWire::identity(lMetadata))
                        logInfoP("       family=Thermor_PASS_Actuator pilot_wire diagnosis_only=1 generic_execute=blocked physical_readback=unqualified");
                    const IoHomeProductIdentityEvidence &lEnrichment =
                        lCh->getProductIdentityEvidence();
                    logInfoP("  Model suggestion: %s",
                             ioHomeProductSuggestionName(ioHomeProductSuggestion(lCh->getNodeId(), lMetadata, lEnrichment)));
                    logInfoP("       Product identification: manufacturerSubType=%u productFamily=%s confidence=%s manufacturerConflict=%u",
                             static_cast<unsigned>(lEnrichment.manufacturerSubType),
                             lEnrichment.productFamilyLabel[0] ? lEnrichment.productFamilyLabel : "unmatched",
                             ioHomeIdentificationConfidenceName(ioHomeIdentificationConfidence(lMetadata, lEnrichment)),
                             lEnrichment.manufacturerSignatureInconsistent ? 1U : 0U);
                    logInfoP("       enrichment name=%s GI1=%s ascii=%s GI2=%s GI2Type=%s%u/%u GI3=%s",
                             lCh->getDeviceName()[0] ? lCh->getDeviceName() : "n/a",
                             lEnrichment.generalInfo1Len
                                 ? metadataHex(lEnrichment.generalInfo1, lEnrichment.generalInfo1Len).c_str()
                                 : "n/a",
                             lEnrichment.generalInfo1Len
                                 ? metadataAscii(lEnrichment.generalInfo1, lEnrichment.generalInfo1Len).c_str()
                                 : "n/a",
                             lEnrichment.generalInfo2Len
                                 ? metadataHex(lEnrichment.generalInfo2, lEnrichment.generalInfo2Len).c_str()
                                 : "n/a",
                             lEnrichment.generalInfo2TypeValid
                                 ? (lEnrichment.generalInfo2MatchesDiscovery ? "match " : "mismatch ")
                                 : "n/a ",
                             static_cast<unsigned>(lEnrichment.generalInfo2Profile),
                             static_cast<unsigned>(lEnrichment.generalInfo2SubProfile),
                             lEnrichment.generalInfo3Len
                                 ? metadataHex(lEnrichment.generalInfo3, lEnrichment.generalInfo3Len).c_str()
                                 : "n/a");
                    logInfoP("       GI3 query outcome=%s errorRaw=%s",
                             ioHomeGeneralInfo3OutcomeName(lEnrichment.generalInfo3Outcome),
                             lEnrichment.generalInfo3ErrorResponseLen
                                 ? metadataHex(lEnrichment.generalInfo3ErrorResponse,
                                               lEnrichment.generalInfo3ErrorResponseLen).c_str()
                                 : "n/a");
                    const TwoWayDiscoveryFrameOptions lDiscovery =
                        mController.resolveTwoWayDiscoveryOptions(
                            IoHomeCommand::DiscoverRequest, lCh->getConfigured2WDiscoverySettings());
                    logInfoP("       discovery cmd=0x%02X dst=0x%06X ack=%u lp=%u preamble=%u",
                             static_cast<unsigned>(static_cast<uint8_t>(lDiscovery.command)),
                             lDiscovery.destination, lDiscovery.ackCapable ? 1U : 0U,
                             lDiscovery.lowPower ? 1U : 0U,
                             static_cast<unsigned>(lDiscovery.preamble));
                }
            }
        }
        return true;
    }

    if (lSub.substr(0, 8) == "pairdiag")
    {
        std::string lPairDiagCmd = (lSub.length() > 9) ? lSub.substr(9) : "status";
        if (lPairDiagCmd.substr(0, 2) == "on" || lPairDiagCmd.substr(0, 6) == "enable" || lPairDiagCmd.substr(0, 1) == "1")
        {
            mController.setPairDiagnosticTraceEnabled(true);
            logInfoP("PairDiag: verbose pairing/discovery trace enabled");
        }
        else if (lPairDiagCmd.substr(0, 3) == "off" || lPairDiagCmd.substr(0, 7) == "disable" || lPairDiagCmd.substr(0, 1) == "0")
        {
            mController.setPairDiagnosticTraceEnabled(false);
            logInfoP("PairDiag: verbose pairing/discovery trace disabled");
        }
        else if (!(lPairDiagCmd.substr(0, 6) == "status" || lPairDiagCmd.substr(0, 4) == "dump"))
        {
            logInfoP("Usage: iohc pairdiag on|off|status");
        }

        mController.logPairDiagnosticStatus();
        return true;
    }

    if (lSub.rfind("1wctrl", 0) == 0)
    {
        std::string lArg = trimSpaces(lSub.length() > strlen("1wctrl") ? lSub.substr(strlen("1wctrl")) : "");
        if (lArg.empty() || lArg == "status")
        {
            for (uint8_t i = 0; i < mNumChannels; i++)
            {
                IoHomecontrolChannel *lCh = mChannels[i];
                if (!lCh || !lCh->is1W())
                    continue;
                IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(lCh);
                const uint8_t lProfileIndex = oneWayProfileIndex(lProfile);
                const OneWayEnrollmentFinalizer lConfiguredFinalizer = lCh->getConfigured1WEnrollmentFinalizer();
                const OneWayEnrollmentFinalizer lResolvedFinalizer = IoHomeController::resolveOneWayEnrollmentFinalizer(
                    lConfiguredFinalizer, lProfile ? lProfile->getOneWayControllerManufacturer() : 0);
                logInfoP("1W ch%02u profile=ch%02u remote=0x%06X key=%s type=%u mfg=0x%02X seq=0x%04X reserved=0x%04X enrollFinalizer=%s->%s addMac=%u",
                         static_cast<unsigned>(i + 1),
                         static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1),
                         lProfile ? lProfile->getOneWayControllerNodeId() : 0,
                         lProfile ? keyStateText(lProfile->getOneWayControllerKey()) : "missing",
                         static_cast<unsigned>(lCh->getConfigured1WBroadcastType()),
                         static_cast<unsigned>(lProfile ? lProfile->getOneWayControllerManufacturer() : 0),
                         static_cast<unsigned>(lProfile ? lProfile->getSequence1W() : 0),
                         static_cast<unsigned>(lProfile ? lProfile->getReservedSequence1W() : 0),
                         IoHomeController::oneWayEnrollmentFinalizerName(lConfiguredFinalizer),
                         IoHomeController::oneWayEnrollmentFinalizerName(lResolvedFinalizer),
                         lProfile && lProfile->getConfigured1WEnrollmentMac() ? 1U : 0U);
                logOneWayWireProfile(mController, lCh);
            }
            return true;
        }

        std::string lChannelText;
        if (!takeToken(lArg, lChannelText))
        {
            openknx.console.printHelpLine("iohcNN 1wctrl [ADDR HEX32 [MFG]]", "Show or set the effective channel 1W controller profile");
            return true;
        }
        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChannelText, mNumChannels, lIdx))
        {
            logInfoP("Invalid channel: %s", lChannelText.c_str());
            return true;
        }
        if (!mChannels[lIdx] || !mChannels[lIdx]->is1W())
        {
            logInfoP("Channel %u is not configured for 1W.", static_cast<unsigned>(lIdx + 1));
            return true;
        }
        IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(mChannels[lIdx]);
        const uint8_t lProfileIndex = oneWayProfileIndex(lProfile);

        std::string lFirstArg = lArg;
        std::string lRemainingArg;
        const size_t lFirstSpace = lFirstArg.find_first_of(" \t");
        if (lFirstSpace != std::string::npos)
        {
            lRemainingArg = trimSpaces(lFirstArg.substr(lFirstSpace + 1));
            lFirstArg = trimSpaces(lFirstArg.substr(0, lFirstSpace));
        }

        if (lFirstArg == "reuse2w")
        {
            uint32_t lManufacturer = lProfile ? lProfile->getOneWayControllerManufacturer() : static_cast<uint8_t>(IoHomeManufacturer::Somfy);
            if (!lRemainingArg.empty() && (!parseUnsignedDecimal(lRemainingArg, lManufacturer) || lManufacturer > 0xFF))
            {
                openknx.console.printHelpLine("iohcNN 1wctrl reuse2w [MFG]", "Diagnostic only: copy the 2W identity into the 1W profile");
                return true;
            }
            if (!lProfile || mController.getOwnNodeId() == 0 || !keyHasNonZeroByte(mController.getSystemKey()))
            {
                logInfoP("Cannot reuse 2W identity: 2W node/key missing or no 1W profile available.");
                return true;
            }
            if (oneWayProfileUsedByPairedChannel(lProfile) &&
                !identityEquals2W(lProfile->getOneWayControllerNodeId(),
                                  lProfile->getOneWayControllerKey(),
                                  mController.getOwnNodeId(),
                                  mController.getSystemKey()))
            {
                logInfoP("Cannot replace profile ch%02u while a channel using it is paired.",
                         static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1));
                return true;
            }
            lProfile->setOneWayControllerNodeId(mController.getOwnNodeId());
            lProfile->setOneWayControllerKey(mController.getSystemKey());
            lProfile->setOneWayControllerManufacturer(static_cast<uint8_t>(lManufacturer));
            openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
            logInfoP("Diagnostic: 1W profile ch%02u now reuses the 2W identity remote=0x%06X key=%s mfg=0x%02X",
                     static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1),
                     lProfile->getOneWayControllerNodeId(),
                     keyStateText(lProfile->getOneWayControllerKey()),
                     static_cast<unsigned>(lProfile->getOneWayControllerManufacturer()));
            return true;
        }

        if (lArg.empty() || lArg == "status")
        {
            const OneWayEnrollmentFinalizer lConfiguredFinalizer = mChannels[lIdx]->getConfigured1WEnrollmentFinalizer();
            const OneWayEnrollmentFinalizer lResolvedFinalizer = IoHomeController::resolveOneWayEnrollmentFinalizer(
                lConfiguredFinalizer, lProfile ? lProfile->getOneWayControllerManufacturer() : 0);
            logInfoP("1W ch%02u effective profile=ch%02u remote=0x%06X key=%s type=%u mfg=0x%02X seq=0x%04X reserved=0x%04X enrollFinalizer=%s->%s addMac=%u; 2W node=0x%06X key=%s",
                     static_cast<unsigned>(lIdx + 1),
                     static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1),
                     lProfile ? lProfile->getOneWayControllerNodeId() : 0,
                     lProfile ? keyStateText(lProfile->getOneWayControllerKey()) : "missing",
                     static_cast<unsigned>(mChannels[lIdx]->getConfigured1WBroadcastType()),
                     static_cast<unsigned>(lProfile ? lProfile->getOneWayControllerManufacturer() : 0),
                     static_cast<unsigned>(lProfile ? lProfile->getSequence1W() : 0),
                     static_cast<unsigned>(lProfile ? lProfile->getReservedSequence1W() : 0),
                     IoHomeController::oneWayEnrollmentFinalizerName(lConfiguredFinalizer),
                     IoHomeController::oneWayEnrollmentFinalizerName(lResolvedFinalizer),
                     lProfile && lProfile->getConfigured1WEnrollmentMac() ? 1U : 0U,
                     mController.getOwnNodeId(),
                     keyStateText(mController.getSystemKey()));
            logOneWayWireProfile(mController, mChannels[lIdx]);
            return true;
        }

        std::string lAddressText;
        std::string lKeyText;
        std::string lManufacturerText;
        if (!takeToken(lArg, lAddressText) || !takeToken(lArg, lKeyText) ||
            (!lArg.empty() && !takeToken(lArg, lManufacturerText)) || !lArg.empty())
        {
            openknx.console.printHelpLine("iohcNN 1wctrl ADDR HEX32 [MFG]", "Set the effective channel 1W controller profile");
            openknx.console.printHelpLine("iohcNN 1wctrl reuse2w [MFG]", "Diagnostic only: copy the 2W identity into the 1W profile");
            return true;
        }
        uint32_t lRemoteNodeId = 0;
        uint8_t lKey[16] = {};
        uint32_t lManufacturer = lProfile ? lProfile->getOneWayControllerManufacturer() : 0;
        if (!lProfile || !parseHex24(lAddressText, lRemoteNodeId) ||
            !parseHexBytes(lKeyText, lKey, 16) ||
            (!lManufacturerText.empty() && (!parseUnsignedDecimal(lManufacturerText, lManufacturer) || lManufacturer > 0xFF)))
        {
            logInfoP("Invalid 1W profile. Use: iohcNN 1wctrl ADDR HEX32 [MFG]");
            return true;
        }

        const bool lChangedIdentity =
            lProfile->getOneWayControllerNodeId() != lRemoteNodeId ||
            memcmp(lProfile->getOneWayControllerKey(), lKey, sizeof(lKey)) != 0;
        if (lChangedIdentity && oneWayProfileUsedByPairedChannel(lProfile))
        {
            logInfoP("Cannot replace profile ch%02u while a channel using it is paired.",
                     static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1));
            return true;
        }
        lProfile->setOneWayControllerNodeId(lRemoteNodeId);
        lProfile->setOneWayControllerKey(lKey);
        lProfile->setOneWayControllerManufacturer(static_cast<uint8_t>(lManufacturer));
        if (lChangedIdentity)
            lProfile->setSequence1W(0);
        openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        logInfoP("1W profile ch%02u saved: remote=0x%06X key=set seq=0x%04X mfg=0x%02X",
                 static_cast<unsigned>(lProfileIndex == 0xFF ? 0 : lProfileIndex + 1),
                 lRemoteNodeId, static_cast<unsigned>(lProfile->getSequence1W()),
                 static_cast<unsigned>(lProfile->getOneWayControllerManufacturer()));
        if (lChangedIdentity)
            logInfoP("Channels using this profile must be paired again.");
        return true;
    }

    if (lSub.rfind("1wqr", 0) == 0)
    {
        std::string lArg = trimSpaces(lSub.length() > strlen("1wqr") ? lSub.substr(strlen("1wqr")) : "");
        std::string lChannelText;
        if (!takeToken(lArg, lChannelText) || lArg.empty())
        {
            openknx.console.printHelpLine("iohcNN 1wqr QRHEX", "Import a Situo QR controller identity into the effective channel profile");
            return true;
        }

        uint8_t lIdx = 0;
        uint32_t lRemoteNodeId = 0;
        uint8_t lKey[16] = {};
        if (!parseChannelIndex(lChannelText, mNumChannels, lIdx) ||
            !parseOneWayQrController(lArg, lRemoteNodeId, lKey))
        {
            logInfoP("Invalid 1W QR payload. Expected at least 20 bytes hex: type + addr3 + key16.");
            return true;
        }
        if (!mChannels[lIdx] || !mChannels[lIdx]->is1W())
        {
            logInfoP("Channel %u is not configured for 1W.", static_cast<unsigned>(lIdx + 1));
            return true;
        }

        IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(mChannels[lIdx]);
        if (!lProfile)
        {
            logInfoP("No 1W profile available for channel %u", static_cast<unsigned>(lIdx + 1));
            return true;
        }
        const bool lChangedIdentity =
            lProfile->getOneWayControllerNodeId() != lRemoteNodeId ||
            memcmp(lProfile->getOneWayControllerKey(), lKey, sizeof(lKey)) != 0;
        if (lChangedIdentity && oneWayProfileUsedByPairedChannel(lProfile))
        {
            logInfoP("Cannot import QR identity while a channel using profile ch%02u is paired.",
                     static_cast<unsigned>(oneWayProfileIndex(lProfile) + 1));
            return true;
        }
        lProfile->setOneWayControllerNodeId(lRemoteNodeId);
        lProfile->setOneWayControllerKey(lKey);
        if (lChangedIdentity)
            lProfile->setSequence1W(0);
        openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        logInfoP("1W QR imported into profile ch%02u: remote=0x%06X key=set seq=%u mfg=0x%02X",
                 static_cast<unsigned>(oneWayProfileIndex(lProfile) + 1), lRemoteNodeId,
                 static_cast<unsigned>(lProfile->getSequence1W()),
                 static_cast<unsigned>(lProfile->getOneWayControllerManufacturer()));
        if (lChangedIdentity)
            logInfoP("Channels using this profile must be paired again.");
        return true;
    }

    if (lSub.rfind("1wnew", 0) == 0)
    {
        std::string lArg = trimSpaces(lSub.length() > strlen("1wnew") ? lSub.substr(strlen("1wnew")) : "");
        uint8_t lIdx = 0;
        if (!parseChannelIndex(lArg, mNumChannels, lIdx))
        {
            openknx.console.printHelpLine("iohcNN 1wnew", "Generate a new own 1W controller profile for an unpaired channel");
            return true;
        }
        IoHomecontrolChannel *lCh = mChannels[lIdx];
        if (!lCh || !lCh->is1W() || lCh->getConfigured1WProfileChannel() != 0xFF)
        {
            logInfoP("Channel %u must be 1W and configured for its own profile.", static_cast<unsigned>(lIdx + 1));
            return true;
        }
        if (oneWayProfileUsedByPairedChannel(lCh))
        {
            logInfoP("Cannot replace profile ch%02u while a channel using it is paired.", static_cast<unsigned>(lIdx + 1));
            return true;
        }
        if (!generateOneWayControllerProfile(lCh))
        {
            logInfoP("Could not generate a new 1W profile for channel %u.", static_cast<unsigned>(lIdx + 1));
            return true;
        }
        lCh->setEncryptionKey(lCh->getOneWayControllerKey());
        openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        logInfoP("Generated new own 1W profile ch%02u: remote=0x%06X key=set seq=%u mfg=0x%02X",
                 static_cast<unsigned>(lIdx + 1), lCh->getOneWayControllerNodeId(),
                 static_cast<unsigned>(lCh->getSequence1W()),
                 static_cast<unsigned>(lCh->getOneWayControllerManufacturer()));
        return true;
    }

    if (lSub.rfind("1wtype", 0) == 0)
    {
        std::string lArg = trimSpaces(lSub.length() > strlen("1wtype") ? lSub.substr(strlen("1wtype")) : "");
        uint32_t lType = 0;
        if (lArg.empty() || !parseUnsignedDecimal(lArg, lType) || lType > 63)
        {
            openknx.console.printHelpLine("iohc 1wtype TYPE", "Set default 1W type: 0=All/rspaargaren default, 2=shutter, 3=awning");
            return true;
        }
        mController.setOneWayBroadcastType(static_cast<uint8_t>(lType));
        openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        logInfoP("1W default broadcast type set: type=%u target=0x%06X", static_cast<unsigned>(lType), mController.oneWayBroadcastTarget(static_cast<uint8_t>(lType)));
        return true;
    }

    if (lSub.rfind("1wmfg", 0) == 0)
    {
        std::string lArg = trimSpaces(lSub.length() > strlen("1wmfg") ? lSub.substr(strlen("1wmfg")) : "");
        std::string lChannelText;
        std::string lManufacturerText;
        uint8_t lIdx = 0;
        uint32_t lManufacturer = 0;
        if (!takeToken(lArg, lChannelText) || !takeToken(lArg, lManufacturerText) || !lArg.empty() ||
            !parseChannelIndex(lChannelText, mNumChannels, lIdx) ||
            !parseUnsignedDecimal(lManufacturerText, lManufacturer) || lManufacturer > 0xFF)
        {
            openknx.console.printHelpLine("iohcNN 1wmfg ID", "Set manufacturer of the effective channel 1W profile");
            return true;
        }
        if (!mChannels[lIdx] || !mChannels[lIdx]->is1W())
        {
            logInfoP("Channel %u is not configured for 1W.", static_cast<unsigned>(lIdx + 1));
            return true;
        }
        IoHomecontrolChannel *lProfile = mController.oneWayProfileForChannel(mChannels[lIdx]);
        if (!lProfile)
            return true;
        if (lProfile->getOneWayControllerManufacturer() != static_cast<uint8_t>(lManufacturer) &&
            oneWayProfileUsedByPairedChannel(lProfile))
        {
            logInfoP("Cannot change manufacturer while a channel using profile ch%02u is paired.",
                     static_cast<unsigned>(oneWayProfileIndex(lProfile) + 1));
            return true;
        }
        lProfile->setOneWayControllerManufacturer(static_cast<uint8_t>(lManufacturer));
        openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        logInfoP("1W profile ch%02u manufacturer set: 0x%02X",
                 static_cast<unsigned>(oneWayProfileIndex(lProfile) + 1),
                 static_cast<unsigned>(lManufacturer));
        return true;
    }

    if (lSub.rfind("bind1w", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("bind1w") ? lSub.substr(strlen("bind1w")) : "");
        std::string lChanText;
        std::string lAddrText;
        uint8_t lIdx = 0;
        uint32_t lNodeId = 0;
        if (!takeToken(lArgs, lChanText) || !takeToken(lArgs, lAddrText) || !lArgs.empty() ||
            !parseChannelIndex(lChanText, mNumChannels, lIdx) || !parseHex24(lAddrText, lNodeId) || lNodeId == 0)
        {
            openknx.console.printHelpLine("iohcNN bind1w ADDR", "Bind/rebind a 1W broadcast profile to an actuator node");
            return true;
        }
        if (!mChannels[lIdx] || !mChannels[lIdx]->is1W())
        {
            logInfoP("Channel %u is not configured for 1W.", static_cast<unsigned>(lIdx + 1));
            return true;
        }

        mChannels[lIdx]->setConfigured1WTargetNodeId(lNodeId);
        mChannels[lIdx]->setNodeId(lNodeId);
        openknx.flash.save(true); // binding is rare & critical: bypass write throttle
        logInfoP("1W channel %u bound to actuator 0x%06X", static_cast<unsigned>(lIdx + 1), lNodeId & 0x00FFFFFF);
        return true;
    }

    if (lSub.rfind("pair1w-type", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("pair1w-type") ? lSub.substr(strlen("pair1w-type")) : "");
        size_t lSpace1 = lArgs.find_first_of(" \t");
        if (lSpace1 == std::string::npos)
        {
            openknx.console.printHelpLine("iohcNN pair1w-type ADDR TYPE", "1W pair with explicit broadcast type");
            return true;
        }
        std::string lChanText = lArgs.substr(0, lSpace1);
        std::string lRest = trimSpaces(lArgs.substr(lSpace1 + 1));
        size_t lSpace2 = lRest.find_first_of(" \t");
        if (lSpace2 == std::string::npos)
        {
            openknx.console.printHelpLine("iohcNN pair1w-type ADDR TYPE", "1W pair with explicit broadcast type");
            return true;
        }
        std::string lAddrText = lRest.substr(0, lSpace2);
        std::string lTypeText = trimSpaces(lRest.substr(lSpace2 + 1));

        uint8_t lIdx = 0;
        uint32_t lNodeId = 0;
        uint32_t lType = 0;
        if (!parseChannelIndex(lChanText, mNumChannels, lIdx) ||
            !parseHex24(lAddrText, lNodeId) ||
            !parseUnsignedDecimal(lTypeText, lType) || lType > 63)
        {
            logInfoP("Usage: iohcNN pair1w-type ADDR TYPE (TYPE 0=All/rspaargaren default, 2=shutter, 3=awning, 0..63 allowed)");
            return true;
        }

        mChannels[lIdx]->setIs1W(true);
        const bool lOk = mController.startPairingWithType(lIdx, lNodeId, static_cast<uint8_t>(lType));
        if (lOk)
            logInfoP("1W mode=remove-add pairing started ch=%u target=0x%06X type=%u dst=0x%06X", static_cast<unsigned>(lIdx + 1), lNodeId, static_cast<unsigned>(lType), mController.oneWayBroadcastTarget(static_cast<uint8_t>(lType)));
        else
            logInfoP("1W mode=remove-add pairing failed to start for channel %u", static_cast<unsigned>(lIdx + 1));
        return true;
    }

    if (lSub == "pair1w" || lSub.rfind("pair1w ", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("pair1w") ? lSub.substr(strlen("pair1w")) : "");
        std::string lChanText;
        if (!takeToken(lArgs, lChanText))
        {
            logInfoP("Usage: iohcNN pair1w [ADDR] announce-only|add-only|announce-add|remove|remove-add | receive|copy [SEC]|stop|status");
            return true;
        }

        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChanText, mNumChannels, lIdx))
        {
            logInfoP("Invalid channel: %s", lChanText.c_str());
            return true;
        }

        // 1W key copy/clone: capture an existing remote's key over-air. The
        // original remote transmits its key inside a SendKey1W (0x30) frame
        // during the manufacturer's "copy remote" procedure; we decrypt it with
        // the public transfer key and clone the remote identity into this
        // channel so the actuator obeys the cloned commands.
        {
            std::string lPeekArgs = lArgs;
            std::string lKeyword;
            if (takeToken(lPeekArgs, lKeyword) &&
                (lKeyword == "receive" || lKeyword == "copy" || lKeyword == "recv" ||
                 lKeyword == "stop" || lKeyword == "status"))
            {
                if (!mChannels[lIdx] || !mChannels[lIdx]->is1W())
                {
                    logInfoP("Channel %u is not configured for 1W.", static_cast<unsigned>(lIdx + 1));
                    return true;
                }

                if (lKeyword == "stop")
                {
                    mController.stopOneWayKeyReceive();
                    logInfoP("1W key receive stopped on channel %u", static_cast<unsigned>(lIdx + 1));
                    return true;
                }

                if (lKeyword == "status")
                {
                    const char *lStatusName = "idle";
                    switch (mController.oneWayKeyReceiveStatus())
                    {
                    case IoHomeController::OneWayKeyReceiveStatus::Listening:
                        lStatusName = "listening";
                        break;
                    case IoHomeController::OneWayKeyReceiveStatus::Captured:
                        lStatusName = "captured";
                        break;
                    case IoHomeController::OneWayKeyReceiveStatus::CapturedTrailerMacVerified:
                        lStatusName = "captured-trailer-mac-verified";
                        break;
                    case IoHomeController::OneWayKeyReceiveStatus::TrailerMacInvalid:
                        lStatusName = "trailer-mac-invalid";
                        break;
                    case IoHomeController::OneWayKeyReceiveStatus::SharedProfile:
                        lStatusName = "shared-profile";
                        break;
                    case IoHomeController::OneWayKeyReceiveStatus::Timeout:
                        lStatusName = "timeout";
                        break;
                    default:
                        lStatusName = "idle";
                        break;
                    }
                    logInfoP("1W key receive ch=%u status=%s captured=0x%06X",
                             static_cast<unsigned>(lIdx + 1), lStatusName,
                             mController.oneWayKeyReceiveCapturedNode() & 0x00FFFFFF);
                    return true;
                }

                // receive / copy: optional capture timeout in seconds (default 60)
                uint32_t lTimeoutSec = 60;
                std::string lTimeoutText;
                if (takeToken(lPeekArgs, lTimeoutText))
                {
                    uint32_t lParsed = 0;
                    if (parseUnsignedDecimal(lTimeoutText, lParsed) && lParsed > 0 && lParsed <= 3600)
                        lTimeoutSec = lParsed;
                }

                if(!commissioningCanStart()){logInfoP("1W clone blocked by commissioning/diagnostic/RF owner");return true;}
                if (mController.startOneWayKeyReceive(lIdx, lTimeoutSec * 1000UL))
                {
                    mCommissioningJob.begin(IoHomeCommissioningJob::Owner::OneWayClone,lIdx,millis(),lTimeoutSec*1000UL);
                    logInfoP("1W key receive armed on channel %u for %us. Now run the 'copy remote' "
                             "procedure on the original remote so it transmits its key.",
                             static_cast<unsigned>(lIdx + 1), static_cast<unsigned>(lTimeoutSec));
                }
                else
                    logInfoP("1W key receive could not start on channel %u (busy or not 1W).",
                             static_cast<unsigned>(lIdx + 1));
                return true;
            }
        }

        uint32_t lNodeId = 0;
        Pairing1WMode lMode = Pairing1WMode::AnnounceAdd;
        bool lModeSeen = false;
        bool confirmExisting = false;
        while (!lArgs.empty())
        {
            std::string lToken;
            takeToken(lArgs, lToken);
            Pairing1WMode lParsedMode = Pairing1WMode::AnnounceAdd;
            if (parsePairing1WMode(lToken, lParsedMode))
            {
                if (lModeSeen)
                {
                    logInfoP("Only one 1W pairing mode may be supplied.");
                    return true;
                }
                lMode = lParsedMode;
                lModeSeen = true;
            }
            else if (lToken == "confirm-existing" && !confirmExisting)
            {
                confirmExisting = true;
            }
            else if (lNodeId == 0 && parseHex24(lToken, lNodeId))
            {
                // Parsed optional actuator association address.
            }
            else
            {
                logInfoP("Usage: iohcNN pair1w [ADDR] announce-only|add-only|announce-add|remove|remove-add | receive|copy [SEC]|stop|status");
                return true;
            }
        }

        if (!lModeSeen)
        {
            logInfoP("Usage: iohcNN pair1w [ADDR] announce-only|add-only|announce-add|remove|remove-add | receive|copy [SEC]|stop|status");
            return true;
        }

        if(!commissioningCanStart()){logInfoP("1W pairing blocked by commissioning/diagnostic/RF owner");return true;}
        if (!confirmExisting && mController.oneWayEnrollmentNeedsConfirmation(lIdx, lMode)) {
            logInfoP("Somfy enrollment can remove an existing identity. Repeat with confirm-existing to proceed.");
            return true;
        }
        mChannels[lIdx]->setIs1W(true);
        if (lNodeId != 0)
        {
            mChannels[lIdx]->setConfigured1WTargetNodeId(lNodeId);
            openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        }

        const bool lOk = mController.startPairing1W(lIdx, lNodeId, lMode, confirmExisting);
        if (lOk)
        {
            mCommissioningJob.begin(IoHomeCommissioningJob::Owner::Pairing,lIdx,millis(),120000);
            logInfoP("1W mode=%s pairing started ch=%u target=0x%06X",
                     IoHomeController::pairing1WModeName(lMode),
                     static_cast<unsigned>(lIdx + 1),
                     lNodeId & 0x00FFFFFF);
        }
        else
            logInfoP("1W mode=%s pairing failed to start for channel %u",
                     IoHomeController::pairing1WModeName(lMode),
                     static_cast<unsigned>(lIdx + 1));
        return true;
    }

    if (lSub == "remove1w" || lSub.rfind("remove1w ", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("remove1w") ? lSub.substr(strlen("remove1w")) : "");
        std::string lChanText;
        if (!takeToken(lArgs, lChanText))
        {
            logInfoP("Usage: iohcNN remove1w [ADDR]");
            return true;
        }

        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChanText, mNumChannels, lIdx))
        {
            logInfoP("Invalid channel: %s", lChanText.c_str());
            return true;
        }

        uint32_t lNodeId = 0;
        if (!lArgs.empty() && !parseHex24(lArgs, lNodeId))
        {
            logInfoP("Invalid node address: %s", lArgs.c_str());
            return true;
        }

        if(!commissioningCanStart()){logInfoP("1W remove blocked by commissioning/diagnostic/RF owner");return true;}
        mChannels[lIdx]->setIs1W(true);
        if (lNodeId != 0)
        {
            mChannels[lIdx]->setConfigured1WTargetNodeId(lNodeId);
            openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
        }

        const bool lOk = mController.startPairing1WRemove(lIdx, lNodeId);
        if(lOk)mCommissioningJob.begin(IoHomeCommissioningJob::Owner::Pairing,lIdx,millis(),120000);
        if (lOk)
            logInfoP("1W mode=remove started ch=%u target=0x%06X", static_cast<unsigned>(lIdx + 1), lNodeId & 0x00FFFFFF);
        else
            logInfoP("1W mode=remove failed to start for channel %u", static_cast<unsigned>(lIdx + 1));
        return true;
    }

    if (lSub.rfind("send1w-type", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("send1w-type") ? lSub.substr(strlen("send1w-type")) : "");
        size_t lSpace1 = lArgs.find_first_of(" \t");
        if (lSpace1 == std::string::npos)
        {
            openknx.console.printHelpLine("iohcNN send1w-type open|close|stop|vent|force [TYPE]", "Send 1W Execute with explicit broadcast type");
            return true;
        }
        std::string lChanText = lArgs.substr(0, lSpace1);
        std::string lRest = trimSpaces(lArgs.substr(lSpace1 + 1));
        size_t lSpace2 = lRest.find_first_of(" \t");
        std::string lAction = (lSpace2 == std::string::npos) ? lRest : lRest.substr(0, lSpace2);
        std::string lTypeText = (lSpace2 == std::string::npos) ? "" : trimSpaces(lRest.substr(lSpace2 + 1));

        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChanText, mNumChannels, lIdx))
        {
            logInfoP("Invalid channel: %s", lChanText.c_str());
            return true;
        }
        IoHomecontrolChannel *lCh = mChannels[lIdx];
        if (!lCh->is1W())
        {
            logInfoP("Channel %u is not in 1W mode", static_cast<unsigned>(lIdx + 1));
            return true;
        }

        uint32_t lType = mController.getOneWayBroadcastType();
        if (!lTypeText.empty() && (!parseUnsignedDecimal(lTypeText, lType) || lType > 63))
        {
            logInfoP("Invalid 1W type: %s", lTypeText.c_str());
            return true;
        }

        uint16_t lMain = 0;
        uint8_t lFp1 = 0;
        uint8_t lFp2 = 0;
        const char *lName = lAction.c_str();
        if (lAction == "open" || lAction == "up")
        {
            lMain = 0x0000;
            lName = "open";
        }
        else if (lAction == "close" || lAction == "down")
        {
            lMain = 0xC800;
            lName = "close";
        }
        else if (lAction == "stop")
        {
            lMain = 0xD200;
            lName = "stop";
        }
        else if (lAction == "vent" || lAction == "ventilation")
        {
            lMain = 0xD803;
            lName = "vent";
        }
        else if (lAction == "force")
        {
            lMain = 0x6400;
            lName = "force";
        }
        else
        {
            logInfoP("Usage: iohcNN send1w-type open|close|stop|vent|force [TYPE]");
            return true;
        }

        if (mController.sendOneWayChannelExecuteWithType(lCh, lMain, lFp1, lFp2, static_cast<uint8_t>(lType)))
            logInfoP("Sent 1W %s main=0x%04X type=%u dst=0x%06X to channel %u", lName, static_cast<unsigned>(lMain), static_cast<unsigned>(lType), mController.oneWayBroadcastTarget(static_cast<uint8_t>(lType)), static_cast<unsigned>(lIdx + 1));
        else
            logInfoP("Failed to queue 1W %s for channel %u", lName, static_cast<unsigned>(lIdx + 1));
        return true;
    }

    if (lSub.rfind("1wacei", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("1wacei") ? lSub.substr(strlen("1wacei")) : "");
        size_t lSpace = lArgs.find_first_of(" \t");
        std::string lChanText = (lSpace == std::string::npos) ? lArgs : lArgs.substr(0, lSpace);
        std::string lHexText = (lSpace == std::string::npos) ? "" : trimSpaces(lArgs.substr(lSpace + 1));

        uint8_t lIdx = 0;
        if (lChanText.empty() || !parseChannelIndex(lChanText, mNumChannels, lIdx))
        {
            openknx.console.printHelpLine("iohcNN 1wacei [HH]", "Show/set the 1W Execute ACEI (priority) byte, e.g. 61 for Velux remotes");
            return true;
        }
        IoHomecontrolChannel *lCh = mChannels[lIdx];

        if (lHexText.empty())
        {
            logInfoP("Ch%02u 1W ACEI=0x%02X", static_cast<unsigned>(lIdx + 1),
                     static_cast<unsigned>(lCh->getConfigured1WAcei()));
            return true;
        }

        uint8_t lByte[1] = {};
        uint8_t lByteLen = 0;
        if (!parseHexBytesDynamic(lHexText, lByte, sizeof(lByte), lByteLen) || lByteLen != 1)
        {
            logInfoP("Invalid ACEI byte: %s (expect one hex byte, e.g. 61)", lHexText.c_str());
            return true;
        }
        lCh->setConfigured1WAcei(lByte[0]);
        logInfoP("Ch%02u 1W ACEI set to 0x%02X (runtime only; set the ETS parameter to persist across reboot)",
                 static_cast<unsigned>(lIdx + 1), static_cast<unsigned>(lByte[0]));
        return true;
    }

    if (lSub.rfind("pair2w-exp", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("pair2w-exp") ? lSub.substr(strlen("pair2w-exp")) : "");
        std::string lChanText;
        std::string lModeText;
        if (!takeToken(lArgs, lChanText) || !takeToken(lArgs, lModeText))
        {
            logInfoP("Usage: iohcNN pair2w-exp discovery-confirm|launch-key|pull-key|pull-atlantic [ADDR]");
            return true;
        }

        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChanText, mNumChannels, lIdx))
        {
            logInfoP("Invalid channel: %s", lChanText.c_str());
            return true;
        }
        if (mChannels[lIdx]->is1W())
        {
            logInfoP("Channel %u is configured for 1W; pair2w-exp is only available for 2W channels", static_cast<unsigned>(lIdx + 1));
            return true;
        }

        Pairing2WMode lMode = Pairing2WMode::Normal;
        if (!parsePairing2WMode(lModeText, lMode) || lMode == Pairing2WMode::Normal)
        {
            logInfoP("Usage: iohcNN pair2w-exp discovery-confirm|launch-key|pull-key|pull-atlantic [ADDR]");
            return true;
        }

        uint32_t lNodeId = 0;
        if (!lArgs.empty() && !parseHex24(lArgs, lNodeId))
        {
            logInfoP("Invalid node address: %s", lArgs.c_str());
            return true;
        }

        const bool lOk = lMode==Pairing2WMode::AtlanticPull?mController.startAtlanticPairing(lIdx,lNodeId):mController.startPairingExperimental(lIdx, lNodeId, lMode);
        if (lOk)
            logInfoP("Experimental 2W pairing started for channel %u mode=%s", static_cast<unsigned>(lIdx + 1), pairing2WModeName(lMode));
        else if (mController.lastPairStartStatus() == IoHomeController::PairStartStatus::Busy)
            logInfoP("Experimental 2W pairing blocked for channel %u, controller state=%s", static_cast<unsigned>(lIdx + 1), IoHomeController::stateName(mController.lastPairStartBlockedState()));
        else
            logInfoP("Experimental 2W pairing failed to start for channel %u mode=%s", static_cast<unsigned>(lIdx + 1), pairing2WModeName(lMode));
        return true;
    }

    if (lSub.substr(0, 4) == "pair")
    {
        if (lSub.length() > 5 && lSub.substr(5, 1) == "c")
        {
            mController.cancelPairing();
            logInfoP("Pairing cancelled");
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Pair cancel");
            return true;
        }
        if (lSub.length() > 5)
        {
            uint8_t lIdx = 0;
            if (parseChannelIndex(lSub.substr(5, 2), mNumChannels, lIdx))
            {
                uint32_t lNodeId = 0;
                if (lSub.length() > 8 && !parseHex24(lSub.substr(8), lNodeId))
                {
                    logInfoP("Invalid node address: %s", lSub.substr(8).c_str());
                    return true;
                }
                if (lNodeId != 0 && !mChannels[lIdx]->is1W())
                {
                    logInfoP("Explicit 1W target 0x%06X supplied for channel %d while runtime protocol is 2W; forcing 1W for this channel",
                             lNodeId & 0x00FFFFFF, lIdx + 1);
                    mChannels[lIdx]->setIs1W(true);
                    mChannels[lIdx]->setConfigured1WTargetNodeId(lNodeId);
                    openknx.flash.save(true); // identity change is rare & critical: bypass write throttle
                }

                bool lOk = mController.startPairing(lIdx, lNodeId);
                if (lOk)
                {
                    mCommissioningJob.begin(IoHomeCommissioningJob::Owner::Pairing,lIdx,millis(),120000);
                    if (mChannels[lIdx]->is1W())
                        logInfoP("1W mode=remove-add pairing started for channel %d (default pair command)", lIdx + 1);
                    else
                        logInfoP("Pairing started for channel %d", lIdx + 1);
                    if (iDebugKo)
                        openknx.console.writeDiagnoseKo("Pair ch%02d %s", lIdx + 1, mChannels[lIdx]->is1W() ? "1W" : "2W");
                }
                else
                {
                    logInfoP("Pairing FAILED for channel %d", lIdx + 1);
                    if (iDebugKo)
                        openknx.console.writeDiagnoseKo("Pair ch%02d ER", lIdx + 1);
                }
            }
            else
            {
                logInfoP("Invalid channel: %s", lSub.substr(5).c_str());
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Bad channel");
            }
        }
        return true;
    }

    if (lSub.substr(0, 6) == "unpair")
    {
        if (lSub.length() > 7)
        {
            uint8_t lIdx = 0;
            if (parseChannelIndex(lSub.substr(7, 2), mNumChannels, lIdx))
            {
                mController.cancelPairing();
                const uint8_t emptyKey[16]{};
                if(!mAssignmentReceipts.erase(lIdx)||(!mChannels[lIdx]->is1W()&&!persistTwoWayBinding(lIdx,0,emptyKey)))
                {logInfoP("Unpair persistence failed; channel retained");return true;}
                mChannels[lIdx]->setNodeId(0);
                mChannels[lIdx]->clearLearnedLowPower2W();
                memset(const_cast<uint8_t *>(mChannels[lIdx]->getEncryptionKey()), 0, 16);
                openknx.flash.save(true); // unpair is rare & critical: bypass write throttle
                logInfoP("Channel %d unpaired", lIdx + 1);
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Unpair ch%02d", lIdx + 1);
            }
            else
            {
                logInfoP("Invalid channel: %s", lSub.substr(7).c_str());
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Bad channel");
            }
        }
        return true;
    }

    if (lSub.substr(0, 8) == "discover")
    {
        if (lSub.length() > 9 && lSub.substr(9, 3) == "spe")
        {
            logInfoP("Starting encrypted SPE discovery broadcast...");
            mController.startDiscovery(true);
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Discover SPE");
        }
        else
        {
            logInfoP("Starting discovery broadcast...");
            mController.startDiscovery();
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Discovery");
        }
        return true;
    }

    if (lSub.substr(0, 7) == "autospe")
    {
        std::string lAutoSpeCmd = (lSub.length() > 8) ? lSub.substr(8) : "status";
        if (lAutoSpeCmd.substr(0, 2) == "on" || lAutoSpeCmd.substr(0, 6) == "enable" || lAutoSpeCmd.substr(0, 1) == "1")
        {
            mAutoSpeDiscoveryAfterPairing = true;
            logInfoP("Auto-SPE post-pair discovery: on");
        }
        else if (lAutoSpeCmd.substr(0, 3) == "off" || lAutoSpeCmd.substr(0, 7) == "disable" || lAutoSpeCmd.substr(0, 1) == "0")
        {
            mAutoSpeDiscoveryAfterPairing = false;
            mPendingPostPairSpeDiscovery = false;
            logInfoP("Auto-SPE post-pair discovery: off");
        }
        else
        {
            logInfoP("Auto-SPE post-pair discovery: %s%s",
                     mAutoSpeDiscoveryAfterPairing ? "on" : "off",
                     mPendingPostPairSpeDiscovery ? " (pending)" : "");
        }
        return true;
    }

    if (lSub.rfind("send1wbtn", 0) == 0 || lSub.rfind("btn", 0) == 0 ||
        lSub.rfind("raw1w", 0) == 0 || lSub.rfind("execraw", 0) == 0)
    {
        const bool lIsRawCode = lSub.rfind("raw1w", 0) == 0;
        const bool lIsExecRaw = lSub.rfind("execraw", 0) == 0;
        const size_t lPrefixLen = lIsExecRaw ? strlen("execraw") : (lIsRawCode ? strlen("raw1w") : (lSub.rfind("send1wbtn", 0) == 0 ? strlen("send1wbtn") : strlen("btn")));
        std::string lArgs = (lSub.length() > lPrefixLen) ? lSub.substr(lPrefixLen) : "";
        size_t lPos = 0;
        while (lPos < lArgs.length() && isSpace(lArgs[lPos]))
            lPos++;
        if (lPos > 0)
            lArgs = lArgs.substr(lPos);

        size_t lSpace = lArgs.find_first_of(" 	");
        if (lSpace == std::string::npos)
        {
            logInfoP("Usage: iohcNN %s %s",
                     lIsExecRaw ? "execraw" : (lIsRawCode ? "raw1w" : "send1wbtn"),
                     lIsExecRaw ? "HEX_PAYLOAD" : (lIsRawCode ? "HEX_CODE" : "up|down|stop|my|prog|release|stop2"));
            return true;
        }

        const std::string lChannelText = lArgs.substr(0, lSpace);
        std::string lValueText = lArgs.substr(lSpace + 1);
        lPos = 0;
        while (lPos < lValueText.length() && isSpace(lValueText[lPos]))
            lPos++;
        if (lPos > 0)
            lValueText = lValueText.substr(lPos);

        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChannelText, mNumChannels, lIdx))
        {
            logInfoP("Invalid channel: %s", lChannelText.c_str());
            return true;
        }

        IoHomecontrolChannel *lCh = mChannels[lIdx];
        if (!lCh->is1W())
        {
            logInfoP("Channel %d is not in 1W mode", lIdx + 1);
            return true;
        }

        if (lIsExecRaw)
        {
            uint8_t lPayload[IOHC_1W_RAW_EXEC_MAX_DATA] = {};
            uint8_t lPayloadLen = 0;
            if (!parseHexBytesDynamic(lValueText, lPayload, sizeof(lPayload), lPayloadLen))
            {
                logInfoP("Invalid execraw payload: %s (max %u bytes, even hex digits)",
                         lValueText.c_str(), static_cast<unsigned>(sizeof(lPayload)));
                return true;
            }

            if (mController.sendOneWayChannelRawExecute(lCh, lPayload, lPayloadLen))
                logInfoP("Sent raw 1W Execute payload len=%u to channel %d", static_cast<unsigned>(lPayloadLen), lIdx + 1);
            else
                logInfoP("Failed to queue raw 1W Execute payload len=%u for channel %d", static_cast<unsigned>(lPayloadLen), lIdx + 1);
            return true;
        }

        uint32_t lCodeValue = 0;
        bool lUseStandard1WExecute = false;
        uint8_t lExecuteParam = 0;
        const char *lButtonName = lValueText.c_str();
        if (lIsRawCode)
        {
            if (!parseHex24(lValueText, lCodeValue) || lCodeValue > 0xFFFF)
            {
                logInfoP("Invalid raw 1W code: %s", lValueText.c_str());
                return true;
            }
        }
        else if (lValueText == "up" || lValueText == "open")
        {
            lCodeValue = 0x0000;
            lButtonName = "up";
            lUseStandard1WExecute = true;
            lExecuteParam = 0;
        }
        else if (lValueText == "down" || lValueText == "close")
        {
            lCodeValue = 0x0001;
            lButtonName = "down";
            lUseStandard1WExecute = true;
            lExecuteParam = 100;
        }
        else if (lValueText == "stop")
        {
            lCodeValue = 0x0002;
            lButtonName = "stop";
            lUseStandard1WExecute = true;
            lExecuteParam = 0xD2;
        }
        else if (lValueText == "my" || lValueText == "prog" || lValueText == "favorite")
        {
            lCodeValue = 0x0003;
            lButtonName = "my/prog";
            lUseStandard1WExecute = true;
            lExecuteParam = 0xD8;
        }
        else if (lValueText == "release" || lValueText == "released")
        {
            lCodeValue = 0x00FE;
            lButtonName = "release";
        }
        else if (lValueText == "stop2" || lValueText == "altstop")
        {
            lCodeValue = 0x00FF;
            lButtonName = "stop2";
        }
        else
        {
            logInfoP("Usage: iohcNN send1wbtn up|down|stop|my|prog|release|stop2");
            return true;
        }

        bool lQueued = false;
        if (lUseStandard1WExecute)
            lQueued = mController.sendChannelCommand(lCh, IoHomeCommand::Execute, lExecuteParam);
        else
            lQueued = mController.sendOneWayChannelButton(lCh, static_cast<uint16_t>(lCodeValue));

        if (lQueued)
            logInfoP("Sent 1W button %s (0x%04X) to channel %d", lButtonName, static_cast<unsigned>(lCodeValue), lIdx + 1);
        else
            logInfoP("Failed to queue 1W button %s (0x%04X) for channel %d", lButtonName, static_cast<unsigned>(lCodeValue), lIdx + 1);
        return true;
    }

    if (lSub.rfind("probe", 0) == 0)
    {
        std::string lArgs = trimSpaces(lSub.length() > strlen("probe") ? lSub.substr(strlen("probe")) : "");
        std::string lChannelText;
        std::string lProbeType;
        std::string lValueText;
        if (!takeToken(lArgs, lChannelText) || !takeToken(lArgs, lProbeType))
        {
            logInfoP("Usage: iohcNN probe private-fn|private-sub|status-ext|status-ext-fn6|status-ext-fn9 HH | info1 | info2");
            return true;
        }

        uint8_t lIdx = 0;
        if (!parseChannelIndex(lChannelText, mNumChannels, lIdx) ||
            !mChannels[lIdx] || !mChannels[lIdx]->isPaired() || mChannels[lIdx]->is1W())
        {
            logInfoP("Probe requires a paired 2W channel");
            return true;
        }

        IoHomecontrolChannel *lCh = mChannels[lIdx];
        bool lQueued = false;
        if (lProbeType == "info1" || lProbeType == "get-info1")
        {
            lQueued = lArgs.empty() && mController.sendCommand(
                lCh->getNodeId(), lCh->getEncryptionKey(), IoHomeCommand::GetGeneralInfo1, 0);
        }
        else if (lProbeType == "info2" || lProbeType == "get-info2")
        {
            lQueued = lArgs.empty() && mController.sendCommand(
                lCh->getNodeId(), lCh->getEncryptionKey(), IoHomeCommand::GetGeneralInfo2, 0);
        }
        else
        {
            uint8_t lValue = 0;
            if (!takeToken(lArgs, lValueText) || !lArgs.empty() ||
                !parseHexByteToken(lValueText, lValue))
            {
                logInfoP("Probe %s requires one two-digit hex value", lProbeType.c_str());
                return true;
            }

            PrivateProbeShape lShape = PrivateProbeShape::Function;
            uint8_t lFunction = lValue;
            uint8_t lSelector = 0;
            if (lProbeType == "private-fn" || lProbeType == "private_fn")
            {
                lShape = PrivateProbeShape::Function;
            }
            else if (lProbeType == "private-sub" || lProbeType == "private_fn_sub")
            {
                lShape = PrivateProbeShape::FunctionSubIndex;
                lFunction = 0x09;
                lSelector = lValue;
            }
            else if (lProbeType == "status-ext" || lProbeType == "status_ext")
            {
                lShape = PrivateProbeShape::StatusExtended;
                lFunction = 0x03;
                lSelector = lValue;
            }
            else if (lProbeType == "status-ext-fn6" || lProbeType == "status_ext_fn6")
            {
                lShape = PrivateProbeShape::StatusExtended;
                lFunction = 0x06;
                lSelector = lValue;
            }
            else if (lProbeType == "status-ext-fn9" || lProbeType == "status_ext_fn9")
            {
                lShape = PrivateProbeShape::StatusExtended;
                lFunction = 0x09;
                lSelector = lValue;
            }
            else
            {
                logInfoP("Unknown probe type: %s", lProbeType.c_str());
                return true;
            }
            lQueued = mController.sendPrivateProbe(lCh->getNodeId(), lCh->getEncryptionKey(),
                                                   lShape, lFunction, lSelector);
        }

        logInfoP("Probe ch%02u %s: %s", static_cast<unsigned>(lIdx + 1),
                 lProbeType.c_str(), lQueued ? "queued" : "failed");
        return true;
    }

    // "send" is reachable via the channel-first form "iohcNN send PP", which
    // fits the 14-character diagnose-object input limit. Arguments are parsed
    // by token, so a one- or two-digit channel and position both work.
    if (lSub.substr(0, 4) == "send")
    {
        const size_t lPrefixLen = 4;
        const std::string lArgs = trimSpaces(lSub.length() > lPrefixLen ? lSub.substr(lPrefixLen) : "");
        const size_t lSpace = lArgs.find_first_of(" \t");
        uint8_t lIdx = 0;
        uint32_t lPosValue = 0;
        if (lSpace != std::string::npos &&
            parseChannelIndex(lArgs.substr(0, lSpace), mNumChannels, lIdx) &&
            parseUnsignedDecimal(lArgs.substr(lSpace + 1), lPosValue) && lPosValue <= 100)
        {
            const uint8_t lPos = static_cast<uint8_t>(lPosValue);
            if (mChannels[lIdx]->is1W())
            {
                if (mController.sendChannelCommand(mChannels[lIdx], IoHomeCommand::Execute, lPos))
                {
                    logInfoP("Sent 1W position %d%% to channel %d", lPos, lIdx + 1);
                    if (iDebugKo)
                        openknx.console.writeDiagnoseKo("Ch%02d=%u%%", lIdx + 1, static_cast<unsigned>(lPos));
                }
                else
                {
                    logInfoP("Failed to queue 1W position %d%% for channel %d", lPos, lIdx + 1);
                    if (iDebugKo)
                        openknx.console.writeDiagnoseKo("Ch%02d TX ER", lIdx + 1);
                }
            }
            else if (mChannels[lIdx]->isPaired())
            {
                mController.sendCommand(mChannels[lIdx]->getNodeId(),
                                        mChannels[lIdx]->getEncryptionKey(),
                                        IoHomeCommand::Execute, lPos);
                logInfoP("Sent position %d%% to channel %d", lPos, lIdx + 1);
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Ch%02d=%u%%", lIdx + 1, static_cast<unsigned>(lPos));
            }
            else
            {
                logInfoP("Channel %d not paired", lIdx + 1);
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Ch%02d no pair", lIdx + 1);
            }
        }
        else
        {
            logInfoP("Invalid send command: %s", lSub.c_str());
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Bad send cmd");
        }
        return true;
    }

    // "identify" is reachable via the channel-first form "iohcNN identify",
    // which fits the 14-character diagnose-object input limit.
    if (lSub.rfind("identify", 0) == 0)
    {
        const size_t lPrefixLen = strlen("identify");
        std::string lArg = (lSub.length() > lPrefixLen) ? lSub.substr(lPrefixLen) : "";
        size_t lPos = 0;
        while (lPos < lArg.length() && isSpace(lArg[lPos]))
            lPos++;
        if (lPos > 0)
            lArg = lArg.substr(lPos);

        uint8_t lIdx = 0;
        unsigned duration=0; char channelText[16]={},extra=0;
        if (sscanf(lArg.c_str(),"%15s %u %c",channelText,&duration,&extra)!=2 || duration!=2 ||
            !parseChannelIndex(channelText, mNumChannels, lIdx))
        {
            logInfoP("Usage: iohcNN identify 2 (VELUX 4/1 only; STOP recovers jog)");
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Bad channel");
            return true;
        }

        IoHomecontrolChannel *lCh = mChannels[lIdx];
        if (!lCh->isPaired())
        {
            logInfoP("Channel %d not paired", lIdx + 1);
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Ch%02d no pair", lIdx + 1);
            return true;
        }
        if (lCh->is1W())
        {
            logInfoP("Channel %d is in 1W mode; Identify is 2W only", lIdx + 1);
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Ident 2W only");
            return true;
        }

        if (mController.sendIdentify(lCh->getNodeId(), lCh->getEncryptionKey(),duration))
        {
            logInfoP("Sent Identify to channel %d", lIdx + 1);
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Ident ch%02d", lIdx + 1);
        }
        else
        {
            logInfoP("Failed to queue Identify for channel %d", lIdx + 1);
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Ident ch%02d ER", lIdx + 1);
        }
        return true;
    }

    if (lSub.substr(0, 5) == "set1w" && lSub.length() > 6)
    {
        uint8_t lIdx = 0;
        if (parseChannelIndex(lSub.substr(6, 2), mNumChannels, lIdx))
        {
            mChannels[lIdx]->setIs1W(true);
            // Flipping a channel to 1W at runtime must provision a controller
            // identity, just like the boot-time initOneWayControllerProfiles().
            // Otherwise the channel stays remote=0/key=missing until the first
            // pairing. ensureOneWayControllerProfile() persists what it generates.
            ensureOneWayControllerProfile(mChannels[lIdx]);
            if (mChannels[lIdx]->isOperational())
                openknx.flash.save(true); // mode change on a paired channel: bypass write throttle
            logInfoP("Channel %d set to 1W mode (seq=%d)", lIdx + 1, mChannels[lIdx]->getSequence1W());
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Ch%02d ->1W", lIdx + 1);
        }
        else
        {
            logInfoP("Invalid channel: %s", lSub.substr(6).c_str());
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Bad channel");
        }
        return true;
    }

    if (lSub.substr(0, 5) == "set2w" && lSub.length() > 6)
    {
        uint8_t lIdx = 0;
        if (parseChannelIndex(lSub.substr(6, 2), mNumChannels, lIdx))
        {
            mChannels[lIdx]->setIs1W(false);
            if (mChannels[lIdx]->isOperational())
                openknx.flash.save(true); // mode change on a paired channel: bypass write throttle
            logInfoP("Channel %d set to 2W mode", lIdx + 1);
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Ch%02d ->2W", lIdx + 1);
        }
        else
        {
            logInfoP("Invalid channel: %s", lSub.substr(6).c_str());
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Bad channel");
        }
        return true;
    }

    if (lSub.substr(0, 4) == "cozy")
    {
        // Channel-first layout: "cozy NN <action> [value]" (reachable as
        // "iohcNN cozy <action> [value]"), keeping the channel position
        // consistent with all other per-channel commands.
        std::string lCozyArgs = trimSpaces(lSub.length() > 4 ? lSub.substr(4) : "");
        const size_t lSpace1 = lCozyArgs.find_first_of(" \t");
        uint8_t lIdx = 0;
        if (lSpace1 == std::string::npos ||
            !parseChannelIndex(lCozyArgs.substr(0, lSpace1), mNumChannels, lIdx) ||
            !mChannels[lIdx]->isPaired())
        {
            logInfoP("Usage: iohcNN cozy temp|mode|detection|poweron|midnight [VALUE]");
            return true;
        }

        const std::string lRest = trimSpaces(lCozyArgs.substr(lSpace1 + 1));
        const size_t lSpace2 = lRest.find_first_of(" \t");
        const std::string lAction = (lSpace2 == std::string::npos) ? lRest : lRest.substr(0, lSpace2);
        const std::string lValueText = (lSpace2 == std::string::npos) ? "" : trimSpaces(lRest.substr(lSpace2 + 1));
        uint32_t lValue = 0;
        const bool lHasValue = parseUnsignedDecimal(lValueText, lValue);

        bool queued=false;
        auto *channel=mChannels[lIdx];
        if(lAction=="temp"&&lHasValue&&lValue>=70&&lValue<=280)
            queued=mController.requestHeatingRegister(channel,0x0103,true,lValue/10.f);
        else if(lAction=="mode"&&lHasValue&&lValue<=4)
            queued=mController.requestHeatingRegister(channel,0x0100,true,float(lValue));
        else if(lAction=="detection"&&lHasValue&&lValue<=1)
            queued=mController.requestHeatingRegister(channel,0x0106,true,float(lValue));
        else if(lAction=="poweron"&&lValueText.empty())queued=mController.requestHeatingRegister(channel,0x012C);
        else if(lAction=="midnight"&&lValueText.empty())queued=mController.requestHeatingRegister(channel,0x0130);
        logInfoP("Heating request=%s; window sensor is read-only, presence writer unqualified; writes require readback",queued?"queued":"blocked");
        return true;
    }

    if (lSub.substr(0, 6) == "remote")
    {
        if (lSub.length() > 7)
        {
            std::string lRemoteCmd = lSub.substr(7);

            if (lRemoteCmd.substr(0, 4) == "list")
            {
                uint8_t lCount = mRemoteMap.count();
                logInfoP("Tracked remotes: %d", lCount);
                for (uint8_t i = 0; i < IOHC_REMOTE_MAX_ENTRIES; i++)
                {
                    const IoHomeRemoteEntry *lE = mRemoteMap.entry(i);
                    if (lE && lE->active)
                    {
                        logInfoP("  0x%06X \"%s\" links=%d seq=%d",
                                 lE->address, lE->name, lE->linkCount, lE->sequenceNum);
                        for (uint8_t j = 0; j < lE->linkCount; j++)
                            logInfoP("    -> 0x%06X", lE->linkedDevices[j]);
                    }
                }
            }
            else if (lRemoteCmd.substr(0, 3) == "add" && lRemoteCmd.length() > 10)
            {
                uint32_t lAddr = 0;
                if (parseHex24(lRemoteCmd.substr(4, 6), lAddr))
                {
                    std::string lName = lRemoteCmd.substr(11);
                    if (mRemoteMap.addRemote(lAddr, lName.c_str()))
                        logInfoP("Remote 0x%06X added", lAddr);
                    else
                        logInfoP("Failed to add remote 0x%06X", lAddr);
                }
                else
                    logInfoP("Invalid remote address: %s", lRemoteCmd.substr(4, 6).c_str());
            }
            else if (lRemoteCmd.substr(0, 3) == "del" && lRemoteCmd.length() > 4)
            {
                uint32_t lAddr = 0;
                if (parseHex24(lRemoteCmd.substr(4, 6), lAddr))
                {
                    if (mRemoteMap.removeRemote(lAddr))
                        logInfoP("Remote 0x%06X removed", lAddr);
                    else
                        logInfoP("Remote 0x%06X not found", lAddr);
                }
                else
                    logInfoP("Invalid remote address: %s", lRemoteCmd.substr(4).c_str());
            }
            else if (lRemoteCmd.substr(0, 4) == "link" && lRemoteCmd.length() > 17)
            {
                uint32_t lAddr = 0;
                uint32_t lDev = 0;
                if (parseHex24(lRemoteCmd.substr(5, 6), lAddr) &&
                    parseHex24(lRemoteCmd.substr(12, 6), lDev) &&
                    mRemoteMap.linkDevice(lAddr, lDev))
                    logInfoP("Linked 0x%06X -> 0x%06X", lAddr, lDev);
                else
                    logInfoP("Failed to link");
            }
            else if (lRemoteCmd.substr(0, 6) == "unlink" && lRemoteCmd.length() > 19)
            {
                uint32_t lAddr = 0;
                uint32_t lDev = 0;
                if (parseHex24(lRemoteCmd.substr(7, 6), lAddr) &&
                    parseHex24(lRemoteCmd.substr(14, 6), lDev) &&
                    mRemoteMap.unlinkDevice(lAddr, lDev))
                    logInfoP("Unlinked 0x%06X -/-> 0x%06X", lAddr, lDev);
                else
                    logInfoP("Failed to unlink");
            }
            else if (lRemoteCmd.substr(0, 8) == "observed")
            {
                uint8_t lCount = mRemoteMap.observedCount();
                logInfoP("Observed addresses: %d", lCount);
                for (uint8_t i = 0; i < lCount; i++)
                    logInfoP("  0x%06X", mRemoteMap.observedAddress(i));
            }
        }
        return true;
    }

    if (lSub.substr(0, 5) == "sniff")
    {
        std::string lSniffCmd;
        if (lSub.length() > 6)
            lSniffCmd = trimSpaces(lSub.substr(6));

        if (lSniffCmd.empty() || lSniffCmd.substr(0, 6) == "status")
        {
            const auto lStatus = mController.passiveKeySniffStatus();
            const auto &lResult = mController.passiveKeyResult();
            logInfoP("Passive sniff: %s passive=%d", passiveSniffStatusName(lStatus), mController.isPassiveMode() ? 1 : 0);
            if (lResult.valid)
            {
                logInfoP("  node=0x%06X freq=%u capturedAt=%lu key captured",
                         lResult.nodeId, static_cast<unsigned>(lResult.freqIdx),
                         static_cast<unsigned long>(lResult.capturedAt));
            }
            return true;
        }

        if (lSniffCmd.substr(0, 5) == "start")
        {
            uint32_t lTimeoutMs = IoHomeController::kPassiveKeySniffDefaultTimeoutMs;
            std::string lArg = trimSpaces(lSniffCmd.substr(5));
            if (!lArg.empty())
            {
                uint32_t lSeconds = 0;
                if (!parseUnsignedDecimal(lArg, lSeconds)||lSeconds>0xFFFFFFFFUL/1000UL)
                {
                    logInfoP("Invalid sniff timeout: %s", lArg.c_str());
                    return true;
                }
                lTimeoutMs = lSeconds * 1000UL;
            }

            if (mController.startPassiveKeySniff(lTimeoutMs))
                logInfoP("Passive sniff started (%lu ms timeout)", static_cast<unsigned long>(lTimeoutMs));
            else
                logInfoP("Passive sniff start blocked by controller state %s",
                         IoHomeController::stateName(mController.state()));
            return true;
        }

        if (lSniffCmd.substr(0, 4) == "stop")
        {
            mController.stopPassiveKeySniff();
            logInfoP("Passive sniff stopped");
            return true;
        }

        if (lSniffCmd.substr(0, 5) == "clear")
        {
            mController.clearPassiveKeyResult();
            logInfoP("Passive sniff result cleared");
            return true;
        }

        logInfoP("Usage: iohc sniff start [seconds] | stop | status | clear");
        return true;
    }

    if (lSub.substr(0, 7) == "extract")
    {
        std::string lExtractCmd;
        if (lSub.length() > 8)
            lExtractCmd = trimSpaces(lSub.substr(8));

        if (lExtractCmd.rfind("preamble", 0) == 0)
        {
            std::string lArgs = trimSpaces(lExtractCmd.substr(strlen("preamble")));
            if (lArgs == "reset")
            {
                mController.setKeyExtractColdReplyPreamble(0);
                mController.setKeyExtractResponsePreamble(0);
            }
            else
            {
                std::string lKind;
                std::string lValue;
                if (!takeToken(lArgs, lKind) || !takeToken(lArgs, lValue) || !lArgs.empty() ||
                    (lKind != "cold" && lKind != "response"))
                {
                    logInfoP("Usage: iohc extract preamble cold|response auto|1..65535 | reset");
                    return true;
                }

                uint16_t lSymbols = 0;
                if (lValue != "auto" && lValue != "automatic")
                {
                    uint32_t lParsed = 0;
                    if (!parseUnsignedDecimal(lValue, lParsed) || lParsed == 0 || lParsed > 65535UL)
                    {
                        logInfoP("Usage: iohc extract preamble cold|response auto|1..65535 | reset");
                        return true;
                    }
                    lSymbols = static_cast<uint16_t>(lParsed);
                }

                if (lKind == "cold")
                    mController.setKeyExtractColdReplyPreamble(lSymbols);
                else
                    mController.setKeyExtractResponsePreamble(lSymbols);
            }

            logInfoP("Key extract preamble: cold=%u%s response=%u%s runtime-only",
                     static_cast<unsigned>(mController.keyExtractColdReplyPreamble()),
                     mController.keyExtractColdReplyPreambleOverride() == 0 ? " (auto)" : "",
                     static_cast<unsigned>(mController.keyExtractResponsePreamble()),
                     mController.keyExtractResponsePreambleOverride() == 0 ? " (auto)" : "");
            return true;
        }

        if (lExtractCmd.empty() || lExtractCmd.substr(0, 6) == "status")
        {
            const auto lStatus = mController.keyExtractStatus();
            const auto &lResult = mController.keyExtractResult();
            logInfoP("Key extract: %s temp=0x%06X candidate=0x%06X hub=0x%06X stage=%s hold=%lums",
                     keyExtractStatusName(lStatus),
                     mController.keyExtractControllerNodeId(),
                     mController.keyExtractCandidateHubNodeId(),
                     mController.keyExtractHubNodeId(),
                     IoHomeController::stateName(mController.keyExtractState()),
                     static_cast<unsigned long>(mController.keyExtractHoldRemainingMs()));
            logInfoP("  preamble: cold=%u%s response=%u%s runtime-only",
                     static_cast<unsigned>(mController.keyExtractColdReplyPreamble()),
                     mController.keyExtractColdReplyPreambleOverride() == 0 ? " (auto)" : "",
                     static_cast<unsigned>(mController.keyExtractResponsePreamble()),
                     mController.keyExtractResponsePreambleOverride() == 0 ? " (auto)" : "");
            if (lResult.valid)
            {
                logInfoP("  node=0x%06X freq=%u capturedAt=%lu key captured",
                         lResult.nodeId, static_cast<unsigned>(lResult.freqIdx),
                         static_cast<unsigned long>(lResult.capturedAt));
            }
            return true;
        }

        if (lExtractCmd.substr(0, 5) == "start")
        {
            uint32_t lTimeoutMs = IoHomeController::kKeyExtractDefaultTimeoutMs;
            std::string lArg = trimSpaces(lExtractCmd.substr(5));
            if (!lArg.empty())
            {
                uint32_t lSeconds = 0;
                if (!parseUnsignedDecimal(lArg, lSeconds))
                {
                    logInfoP("Invalid extract timeout: %s", lArg.c_str());
                    return true;
                }
                lTimeoutMs = lSeconds * 1000UL;
            }

            if(!commissioningCanStart()){logInfoP("Key capture blocked by commissioning/diagnostic/RF owner");return true;}
            if (mController.startKeyExtraction(lTimeoutMs))
            {
                mCommissioningJob.begin(IoHomeCommissioningJob::Owner::KeyCapture,0xFF,millis(),lTimeoutMs);
                logInfoP("Key extract armed (%lu ms timeout)", static_cast<unsigned long>(lTimeoutMs));
                if (iDebugKo)
                    openknx.console.writeDiagnoseKo("Extract on");
            }
            else
            {
                logInfoP("Key extract start blocked by controller state %s",
                         IoHomeController::stateName(mController.state()));
            }
            return true;
        }

        if (lExtractCmd.substr(0, 4) == "stop")
        {
            mController.stopKeyExtraction();
            logInfoP("Key extract stopped");
            if (iDebugKo)
                openknx.console.writeDiagnoseKo("Extract off");
            return true;
        }

        if (lExtractCmd.substr(0, 5) == "clear")
        {
            mController.clearKeyExtractResult();
            logInfoP("Key extract result cleared");
            return true;
        }

        logInfoP("Usage: iohc extract start [seconds] | stop | status | clear | preamble cold|response auto|N | preamble reset");
        return true;
    }

    if (lSub.substr(0, 4) == "scan")
    {
        if(!commissioningCanStart()){logInfoP("Pairing blocked by active commissioning/diagnostic/RF owner");return true;}
        if (lSub.length() > 5)
        {
            std::string lScanCmd = lSub.substr(5);

            if (lScanCmd.substr(0, 5) == "start")
            {
                mController.startNetworkScan();
                logInfoP("Network scan started (multi-freq passive capture)");
            }
            else if (lScanCmd.substr(0, 4) == "stop")
            {
                mController.stopNetworkScan();
                logInfoP("Network scan stopped");
            }
            else if (lScanCmd.substr(0, 4) == "dump")
            {
                const auto *lBuf = mController.scanBuffer();
                uint8_t lHead = mController.scanBufferHead();
                logInfoP("Scan buffer (newest first):");
                for (uint8_t n = 0; n < 32; n++)
                {
                    uint8_t lIdx = (lHead + 32 - 1 - n) % 32;
                    if (!lBuf[lIdx].valid)
                        continue;
                    const auto &lEntry = lBuf[lIdx];
                    const std::string lHexStr = ioHomeFrameHexForLog(lEntry.raw, lEntry.rawLen);
                    logInfoP("  [%lu] freq=%d src=%06X dst=%06X cmd=%s(0x%02X) len=%d rssi=%ddBm hex=%s",
                             lEntry.timestamp, lEntry.freqIdx,
                             lEntry.frame.getSrcNodeId(), lEntry.frame.getDestNodeId(),
                             IoHomeController::commandName(lEntry.frame.commandId),
                             static_cast<uint8_t>(lEntry.frame.commandId),
                             lEntry.frame.dataLen, lEntry.rssi, lHexStr.c_str());
                }
            }
            else if (lScanCmd.substr(0, 5) == "stats")
            {
                const auto *lStats = mController.nodeStats();
                logInfoP("Node statistics:");
                for (uint8_t i = 0; i < 16; i++)
                {
                    if (!lStats[i].active)
                        continue;
                    logInfoP("  0x%06X: %d pkts, lastRssi=%ddBm, lastCmd=%s(0x%02X)",
                             lStats[i].nodeId, lStats[i].packetCount,
                             lStats[i].lastRssi,
                             IoHomeController::commandName(lStats[i].lastCommand),
                             static_cast<uint8_t>(lStats[i].lastCommand));
                }
            }
        }
        return true;
    }

    if (lSub == "radio raw")
    {
        handleRadioRaw(iDebugKo);
        return true;
    }

    if (lSub == "radio txtest")
    {
#if defined(RADIO_SX1262)
        const bool lPrevRxScan = mController.isRxScanEnabled();
        mController.setRxScanEnabled(false);

        const uint16_t lDevErrBefore = mController.radio().debugReadDeviceErrors();
        mController.radio().debugClearDeviceErrors();
        const uint16_t lDevErrCleared = mController.radio().debugReadDeviceErrors();

        mController.radio().standby();

        const auto lErr = mController.startDiagnosticTransmit(kRadioDiagPayload,sizeof(kRadioDiagPayload),mController.radio().defaultStartPreamble(),IOHC_FREQ_2,true);
        bool lDone = false;
        uint32_t lWaitedMs = 0;
        uint8_t lStatusNow = 0;
        uint8_t lModeNow = 0;
        uint8_t lCmdNow = 0;
        uint16_t lIrqNow = 0;
        uint16_t lDevErrNow = 0;
        int lDio1Now = 0;
        int lBusyNow = 0;

        if (lErr == RadioError::None)
        {
            const uint32_t lStart = millis();
            while (millis() - lStart < kRadioDiagTxTestTimeoutMs)
            {
                if (mController.radio().isTxDoneBlocking())
                {
                    lDone = true;
                    break;
                }
                delay(1);
            }
            lWaitedMs = millis() - lStart;
            lStatusNow = mController.radio().debugReadStatus();
            lModeNow = (lStatusNow >> 4) & 0x07;
            lCmdNow = (lStatusNow >> 1) & 0x07;
            lIrqNow = mController.radio().debugReadIrqStatus();
            lDevErrNow = mController.radio().debugReadDeviceErrors();
            lDio1Now = mController.radio().debugReadDio1Level();
            lBusyNow = mController.radio().debugReadBusyLevel();
        }

        mController.startReceive(true);
        mController.setRxScanEnabled(lPrevRxScan);

        logInfoP("RadioTxTest: err=%d len=%d done=%d wait=%lu irq=0x%04X txSt=0x%02X stNow=0x%02X mode=%u cmd=%u irqNow=0x%04X devErrB=0x%04X devErrC=0x%04X devErrNow=0x%04X dio1=%d busy=%d",
                 static_cast<int>(lErr),
                 static_cast<int>(sizeof(kRadioDiagPayload)),
                 lDone ? 1 : 0,
                 static_cast<unsigned long>(lWaitedMs),
                 static_cast<unsigned int>(mController.radio().lastIrqStatus()),
                 static_cast<unsigned int>(mController.radio().lastTxSetStatus()),
                 static_cast<unsigned int>(lStatusNow),
                 static_cast<unsigned int>(lModeNow),
                 static_cast<unsigned int>(lCmdNow),
                 static_cast<unsigned int>(lIrqNow),
                 static_cast<unsigned int>(lDevErrBefore),
                 static_cast<unsigned int>(lDevErrCleared),
                 static_cast<unsigned int>(lDevErrNow),
                 lDio1Now,
                 lBusyNow);
#else
        // SX1276 path: perform a minimal non-blocking TX test using available APIs
        const bool lPrevRxScan = mController.isRxScanEnabled();
        mController.setRxScanEnabled(false);

        mController.radio().standby();

        const auto lErr = mController.startDiagnosticTransmit(kRadioDiagPayload,sizeof(kRadioDiagPayload),mController.radio().defaultStartPreamble(),IOHC_FREQ_2);
        bool lDone = false;
        uint32_t lWaitedMs = 0;

        if (lErr == RadioError::None)
        {
            const uint32_t lStart = millis();
            while (millis() - lStart < kRadioDiagTxTestTimeoutMs)
            {
                if (mController.radio().isTxDone())
                {
                    lDone = true;
                    break;
                }
                delay(1);
            }
            lWaitedMs = millis() - lStart;
        }

        // Read basic IRQ/status registers for diagnostics
        const uint8_t lIrq1 = mController.radio().debugReadRegister(REG_IRQFLAGS1);
        const uint8_t lIrq2 = mController.radio().debugReadRegister(REG_IRQFLAGS2);
        const uint8_t lOp = mController.radio().debugReadRegister(REG_OPMODE);

        // Restore RX and rx-scan
        mController.startReceive();
        mController.setRxScanEnabled(lPrevRxScan);

        logInfoP("RadioTxTest: err=%d len=%d done=%d wait=%lu irq1=0x%02X irq2=0x%02X op=0x%02X",
                 static_cast<int>(lErr),
                 static_cast<int>(sizeof(kRadioDiagPayload)),
                 lDone ? 1 : 0,
                 static_cast<unsigned long>(lWaitedMs),
                 static_cast<unsigned int>(lIrq1),
                 static_cast<unsigned int>(lIrq2),
                 static_cast<unsigned int>(lOp));
#endif
        return true;
    }

    if (lSub.rfind("radio txlen", 0) == 0 || lSub.rfind("radio txraw", 0) == 0 || lSub.rfind("radio txpre", 0) == 0)
    {
#if defined(RADIO_SX1276)
        constexpr uint8_t kMaxDiagPayloadLen = IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE;
        uint8_t lPayload[kMaxDiagPayloadLen] = {};
        uint8_t lPayloadLen = 0;
        uint8_t lFirstByte = 0xAA;
        uint16_t lRequestedPreamble = 0;
        const bool lIsTxRaw = (lSub.rfind("radio txraw", 0) == 0);
        const bool lIsTxPre = (lSub.rfind("radio txpre", 0) == 0);
        const size_t lPrefixLen = lIsTxRaw ? strlen("radio txraw") : (lIsTxPre ? strlen("radio txpre") : strlen("radio txlen"));
        std::string lArg = (lSub.length() > lPrefixLen) ? trimSpaces(lSub.substr(lPrefixLen)) : std::string();

        if (lArg.empty())
        {
            if (lIsTxRaw)
                openknx.console.printHelpLine("iohc radio txraw HEX", "Example: iohc radio txraw FC00003F7E9E6E30...");
            else if (lIsTxPre)
                openknx.console.printHelpLine("iohc radio txpre PRE LEN [B]", "Example: iohc radio txpre 1024 35 FC");
            else
                openknx.console.printHelpLine("iohc radio txlen LEN [B]", "Example: iohc radio txlen 35 FC");
            return true;
        }

        if (lIsTxRaw)
        {
            // Two supported forms:
            //   iohc radio txraw AABBCCDD     -> exact bytes
            //   iohc radio txraw 35 FC        -> generated LEN bytes with first byte FC
            const size_t lSpace = lArg.find(' ');
            uint32_t lParsedLen = 0;
            if (lSpace != std::string::npos && parseUnsignedDecimal(lArg.substr(0, lSpace), lParsedLen))
            {
                if (lParsedLen < 1 || lParsedLen > kMaxDiagPayloadLen)
                {
                    logInfoP("RadioTxRaw: invalid length %lu (allowed 1..%u)",
                             static_cast<unsigned long>(lParsedLen),
                             static_cast<unsigned>(kMaxDiagPayloadLen));
                    return true;
                }
                if (!parseHexByteToken(lArg.substr(lSpace + 1), lFirstByte))
                {
                    logInfoP("RadioTxRaw: invalid first byte: %s", lArg.substr(lSpace + 1).c_str());
                    return true;
                }
                lPayloadLen = static_cast<uint8_t>(lParsedLen);
                buildRadioTxLenPayload(lPayload, lPayloadLen, lFirstByte);
            }
            else if (!parseHexPayload(lArg, lPayload, kMaxDiagPayloadLen, lPayloadLen))
            {
                logInfoP("RadioTxRaw: invalid hex payload: %s", lArg.c_str());
                return true;
            }
            else
            {
                lFirstByte = lPayload[0];
            }
        }
        else if (lIsTxPre)
        {
            // Syntax: iohc radio txpre PRE LEN [B]
            // PRE is the SX1276 preamble length in symbols. LEN is generated payload length.
            const size_t lSpace1 = lArg.find(' ');
            if (lSpace1 == std::string::npos)
            {
                openknx.console.printHelpLine("iohc radio txpre PRE LEN [B]", "Example: iohc radio txpre 1024 35 FC");
                return true;
            }

            uint32_t lParsedPreamble = 0;
            if (!parseUnsignedDecimal(lArg.substr(0, lSpace1), lParsedPreamble) || lParsedPreamble < 1 || lParsedPreamble > 65535UL)
            {
                logInfoP("RadioTxPre: invalid preamble %s (allowed 1..65535)", lArg.substr(0, lSpace1).c_str());
                return true;
            }

            std::string lRest = trimSpaces(lArg.substr(lSpace1 + 1));
            const size_t lSpace2 = lRest.find(' ');
            const std::string lLenArg = (lSpace2 == std::string::npos) ? lRest : lRest.substr(0, lSpace2);
            uint32_t lParsedLen = 0;
            if (!parseUnsignedDecimal(lLenArg, lParsedLen) || lParsedLen < 1 || lParsedLen > kMaxDiagPayloadLen)
            {
                logInfoP("RadioTxPre: invalid length %s (allowed 1..%u)",
                         lLenArg.c_str(), static_cast<unsigned>(kMaxDiagPayloadLen));
                return true;
            }

            if (lSpace2 != std::string::npos)
            {
                if (!parseHexByteToken(lRest.substr(lSpace2 + 1), lFirstByte))
                {
                    logInfoP("RadioTxPre: invalid first byte: %s", lRest.substr(lSpace2 + 1).c_str());
                    return true;
                }
            }

            lRequestedPreamble = static_cast<uint16_t>(lParsedPreamble);
            lPayloadLen = static_cast<uint8_t>(lParsedLen);
            buildRadioTxLenPayload(lPayload, lPayloadLen, lFirstByte);
        }
        else
        {
            const size_t lSpace = lArg.find(' ');
            const std::string lLenArg = (lSpace == std::string::npos) ? lArg : lArg.substr(0, lSpace);
            uint32_t lParsedLen = 0;
            if (!parseUnsignedDecimal(lLenArg, lParsedLen) || lParsedLen < 1 || lParsedLen > kMaxDiagPayloadLen)
            {
                logInfoP("RadioTxLen: invalid length %s (allowed 1..%u)",
                         lLenArg.c_str(), static_cast<unsigned>(kMaxDiagPayloadLen));
                return true;
            }

            if (lSpace != std::string::npos)
            {
                if (!parseHexByteToken(lArg.substr(lSpace + 1), lFirstByte))
                {
                    logInfoP("RadioTxLen: invalid first byte: %s", lArg.substr(lSpace + 1).c_str());
                    return true;
                }
            }

            lPayloadLen = static_cast<uint8_t>(lParsedLen);
            buildRadioTxLenPayload(lPayload, lPayloadLen, lFirstByte);
        }

        const bool lPrevRxScan = mController.isRxScanEnabled();
        mController.setRxScanEnabled(false);
        mController.radio().standby();
        mController.radio().setFrequency(IOHC_FREQ_2);
        if (lIsTxPre)
            mController.radio().setPreambleLength(lRequestedPreamble);

        const RadioError lErr = mController.startDiagnosticTransmit(lPayload,lPayloadLen,lIsTxPre?lRequestedPreamble:mController.radio().defaultStartPreamble(),IOHC_FREQ_2);
        bool lDone = false;
        uint32_t lWaitedMs = 0;
        uint32_t lWaitBudgetMs = IOHC_TX_TIMEOUT_MS;
        if (lIsTxPre)
        {
            // Give long-preamble diagnostics enough time to finish so we can see
            // whether pairing's fixed 500 ms timeout is too short.
            // The theoretical bitrate-derived time is too optimistic for
            // SX1276/io-homecontrol long-preamble packet mode. Use the same
            // empirically safe timeout buckets as the controller.
            if (lRequestedPreamble >= IOHC_PREAMBLE_LONG)
                lWaitBudgetMs = 1500UL;
            else if (lRequestedPreamble >= 512)
                lWaitBudgetMs = 900UL;
            else if (lRequestedPreamble >= 256)
                lWaitBudgetMs = 700UL;
            else
                lWaitBudgetMs = IOHC_TX_TIMEOUT_MS;
            if (lWaitBudgetMs > 5000UL)
                lWaitBudgetMs = 5000UL;
        }

        if (lErr == RadioError::None)
        {
            const uint32_t lStart = millis();
            while (millis() - lStart < lWaitBudgetMs)
            {
                if (mController.radio().isTxDone())
                {
                    lDone = true;
                    break;
                }
                delay(1);
            }
            lWaitedMs = millis() - lStart;
            if (!lDone)
                mController.radio().standby();
        }

        const uint8_t lIrq1 = mController.radio().debugReadRegister(REG_IRQFLAGS1);
        const uint8_t lIrq2 = mController.radio().debugReadRegister(REG_IRQFLAGS2);
        const uint16_t lIrqNow = (static_cast<uint16_t>(lIrq1) << 8) | lIrq2;
        const uint8_t lOp = mController.radio().debugReadRegister(REG_OPMODE);
        const uint8_t lPayloadLengthReg = mController.radio().debugReadRegister(REG_PAYLOADLENGTH);
        const uint8_t lPacketConfig2 = mController.radio().debugReadRegister(REG_PACKETCONFIG2);
        const uint8_t lFifoThresh = mController.radio().debugReadRegister(REG_FIFOTHRESH);
        const uint16_t lLastIrq = mController.radio().lastIrqStatus();
        const uint16_t lTxIrq = mController.radio().lastTxIrqImmediate();
        const uint8_t lTxStatus = mController.radio().lastTxSetStatus();
        const uint16_t lPreambleReg = (static_cast<uint16_t>(mController.radio().debugReadRegister(REG_PREAMBLEMSB)) << 8) |
                                      mController.radio().debugReadRegister(REG_PREAMBLELSB);

        // Restore normal short preamble after the diagnostic, then restart RX.
        if (lIsTxPre)
            mController.radio().setPreambleLength(IOHC_PREAMBLE_SHORT);
        mController.startReceive();
        mController.setRxScanEnabled(lPrevRxScan);

        logInfoP("RadioTx%s: err=%d pre=%u len=%u first=0x%02X done=%d wait=%lums budget=%lums lastIrq=0x%04X txIrq=0x%04X txSt=0x%02X irqNow=0x%04X op=0x%02X pl=0x%02X pc2=0x%02X fifoThr=0x%02X preReg=%u",
                 lIsTxRaw ? "Raw" : (lIsTxPre ? "Pre" : "Len"),
                 static_cast<int>(lErr),
                 static_cast<unsigned>(lIsTxPre ? lRequestedPreamble : 0),
                 static_cast<unsigned>(lPayloadLen),
                 static_cast<unsigned>(lFirstByte),
                 lDone ? 1 : 0,
                 static_cast<unsigned long>(lWaitedMs),
                 static_cast<unsigned long>(lWaitBudgetMs),
                 static_cast<unsigned int>(lLastIrq),
                 static_cast<unsigned int>(lTxIrq),
                 static_cast<unsigned int>(lTxStatus),
                 static_cast<unsigned int>(lIrqNow),
                 static_cast<unsigned int>(lOp),
                 static_cast<unsigned int>(lPayloadLengthReg),
                 static_cast<unsigned int>(lPacketConfig2),
                 static_cast<unsigned int>(lFifoThresh),
                 static_cast<unsigned int>(lPreambleReg));
#else
        logInfoP("RadioTxLen/TxRaw/TxPre is currently implemented for SX1276 diagnostics only");
#endif
        return true;
    }

    if (lSub.substr(0, 11) == "radio sweep" || lSub.substr(0, 10) == "radio soak")
    {
#if defined(RADIO_SX1262)
        const bool lIsSoak = (lSub.substr(0, 10) == "radio soak");
        const size_t lPrefixLen = lIsSoak ? 10 : 11;
        uint8_t lRounds = 1;
        uint32_t lBudgetSeconds = 10;
        if (lSub.length() > lPrefixLen)
        {
            const size_t lArgPos = lSub.find_first_not_of(' ', lPrefixLen);
            if (lArgPos != std::string::npos)
            {
                uint32_t lParsedValue = 0;
                if (!parseUnsignedDecimal(lSub.substr(lArgPos), lParsedValue))
                {
                    logInfoP("Invalid radio diagnostic argument: %s", lSub.substr(lArgPos).c_str());
                    return true;
                }
                if (lIsSoak)
                {
                    if (lParsedValue < 1)
                        lParsedValue = 1;
                    if (lParsedValue > 300)
                        lParsedValue = 300;
                    lBudgetSeconds = static_cast<uint32_t>(lParsedValue);
                }
                else
                {
                    if (lParsedValue < 1)
                        lParsedValue = 1;
                    if (lParsedValue > 10)
                        lParsedValue = 10;
                    lRounds = static_cast<uint8_t>(lParsedValue);
                }
            }
        }
        if (lIsSoak)
            startRadioDiagnostic(RadioDiagnosticKind::Soak, static_cast<uint8_t>(lBudgetSeconds));
        else
            startRadioDiagnostic(RadioDiagnosticKind::Sweep, lRounds);
#else
        {
            const bool lIsSoak = (lSub.substr(0, 10) == "radio soak");
            const size_t lPrefixLen = lIsSoak ? 10 : 11;
            uint8_t lRounds = 1;
            uint32_t lBudgetSeconds = 10;
            if (lSub.length() > lPrefixLen)
            {
                const size_t lArgPos = lSub.find_first_not_of(' ', lPrefixLen);
                if (lArgPos != std::string::npos)
                {
                    uint32_t lParsedValue = 0;
                    if (!parseUnsignedDecimal(lSub.substr(lArgPos), lParsedValue))
                    {
                        logInfoP("Invalid radio diagnostic argument: %s", lSub.substr(lArgPos).c_str());
                        return true;
                    }
                    if (lIsSoak)
                    {
                        if (lParsedValue < 1)
                            lParsedValue = 1;
                        if (lParsedValue > 300)
                            lParsedValue = 300;
                        lBudgetSeconds = static_cast<uint32_t>(lParsedValue);
                    }
                    else
                    {
                        if (lParsedValue < 1)
                            lParsedValue = 1;
                        if (lParsedValue > 10)
                            lParsedValue = 10;
                        lRounds = static_cast<uint8_t>(lParsedValue);
                    }
                }
            }
            if (lIsSoak)
                startRadioDiagnostic(RadioDiagnosticKind::Soak, static_cast<uint8_t>(lBudgetSeconds));
            else
                startRadioDiagnostic(RadioDiagnosticKind::Sweep, lRounds);
        }
#endif
        return true;
    }

    if (lSub == "proto selftest")
    {
        struct ProtoCheck
        {
            const char *name;
            bool ok;
        };

        constexpr uint32_t kSrcNodeId = 0x123456;
        constexpr uint32_t kDestNodeId = 0x654321;
        constexpr uint16_t kSeq1W = 0x3456;
        const uint8_t kChallenge[6] = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65};
        const uint8_t kChallengeResponseData[IOHC_HMAC_SIZE] = {0xA0, 0xB1, 0xC2, 0xD3, 0xE4, 0xF5};
        const uint8_t kSystemKey[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                        0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF0, 0x0F};
        const uint8_t kTransferKey[16] = {0xF0, 0xE1, 0xD2, 0xC3, 0xB4, 0xA5, 0x96, 0x87,
                                          0x78, 0x69, 0x5A, 0x4B, 0x3C, 0x2D, 0x1E, 0x0F};
        const uint8_t kFrame2WData[4] = {0x01, 0x67, 0x64, 0x00};
        const uint8_t kEncrypted2WKey[16] = {0xF8, 0x49, 0x58, 0x4F, 0xFC, 0xFC, 0x44, 0x2B,
                                             0x1E, 0x97, 0xE4, 0xC3, 0x8D, 0xF7, 0xB1, 0x43};
        const uint8_t kFrame1WData[8] = {IOHC_ORIGINATOR_USER, IOHC_ACEI_1W, 0x32, 0x00, 0x00, 0x00,
                                         static_cast<uint8_t>((kSeq1W >> 8) & 0xFF), static_cast<uint8_t>(kSeq1W & 0xFF)};
        const uint8_t kNodeAddress[3] = {0x65, 0x43, 0x21};

        ProtoCheck lChecks[] = {
            {"2W exact deserialize", false},
            {"2W HMAC verify", false},
            {"1W serialize/deserialize", false},
            {"1W HMAC verify", false},
            {"1W key encrypt/decrypt", false},
            {"0x3D raw CRC payload", false},
            {"0x3D exact no CRC", false},
            {"max raw CRC frame", false},
            {"strict CRC reject", false},
            {"length mismatch reject", false},
            {"malformed length reject", false},
            {"2W appended HMAC reject", false},
            {"invalid console input", false},
            {"corrupt flash count", false},
            {"CRC tamper reject", false},
            {"HMAC tamper reject", false},
            {"0x32 encrypted key only", false},
            {"0x32 auth via 0x3D", false},
            {"2W crypto vector", false},
            {"2W frame lengths", false},
            {"0x31 IV transcript", false},
            {"1W HMAC vectors", false},
            {"1W key capture vector", false},
            {"1W Execute length", false},
            {"1W SendKey length", false}};
        uint8_t lOkCount = 0;

        IoHomeFrame lTx2W;
        lTx2W.init();
        lTx2W.setStart2W();
        lTx2W.setFrameOrder(IOHC_CTRL0_ORDER_END);
        lTx2W.setSrcNode(kSrcNodeId);
        lTx2W.setDestNode(kDestNodeId);
        lTx2W.commandId = IoHomeCommand::Execute;
        memcpy(lTx2W.data, kFrame2WData, sizeof(kFrame2WData));
        lTx2W.dataLen = sizeof(kFrame2WData);
        lTx2W.hasHmac = false;
        lTx2W.hasCrc = false;

        uint8_t lTx2WHmac[IOHC_HMAC_SIZE] = {0};
        uint8_t lHmacInput2W[1 + sizeof(kFrame2WData)] = {static_cast<uint8_t>(IoHomeCommand::Execute), 0, 0, 0, 0};
        memcpy(lHmacInput2W + 1, kFrame2WData, sizeof(kFrame2WData));
        IoHomeCrypto::createHmac2W(lHmacInput2W, sizeof(lHmacInput2W), kChallenge, kSystemKey, lTx2WHmac);

        uint8_t lBuffer2W[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lLen2W = lTx2W.serialize2W(lBuffer2W, sizeof(lBuffer2W));
        IoHomeFrame lRx2W;
        lRx2W.init();
        const bool lRoundTrip2W = (lLen2W > 0) && lRx2W.deserializeFrame(lBuffer2W, lLen2W) &&
                                  lRx2W.getSrcNodeId() == kSrcNodeId &&
                                  lRx2W.getDestNodeId() == kDestNodeId &&
                                  lRx2W.commandId == IoHomeCommand::Execute &&
                                  lRx2W.dataLen == sizeof(kFrame2WData) &&
                                  memcmp(lRx2W.data, kFrame2WData, sizeof(kFrame2WData)) == 0 &&
                                  !lRx2W.hasHmac && !lRx2W.hasCrc;

        IoHomeFrame lTx2WRaw = lTx2W;
        lTx2WRaw.hasCrc = true;
        uint8_t lBuffer2WRaw[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lLen2WRaw = lTx2WRaw.serializeRawWithCrc(lBuffer2WRaw, sizeof(lBuffer2WRaw));
        lChecks[0].ok = lRoundTrip2W;
        lChecks[1].ok = IoHomeCrypto::verifyHmac(lHmacInput2W, sizeof(lHmacInput2W), lTx2WHmac, kChallenge, kSystemKey);

        IoHomeFrame lLegacyAuth2W = lTx2W;
        memcpy(lLegacyAuth2W.hmac, lTx2WHmac, IOHC_HMAC_SIZE);
        lLegacyAuth2W.hasHmac = true;
        uint8_t lLegacyAuth2WBuffer[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lLegacyAuth2WLen = lLegacyAuth2W.serialize2W(lLegacyAuth2WBuffer, sizeof(lLegacyAuth2WBuffer));
        lChecks[11].ok = (lLegacyAuth2WLen == 0);

        IoHomeFrame lTx1W;
        lTx1W.init();
        lTx1W.setStart2W();
        lTx1W.set1WMode();
        lTx1W.setFrameOrder(IOHC_CTRL0_ORDER_END);
        lTx1W.setSrcNode(kSrcNodeId);
        lTx1W.setDestNode(kDestNodeId);
        lTx1W.commandId = IoHomeCommand::Execute;
        memcpy(lTx1W.data, kFrame1WData, sizeof(kFrame1WData));
        lTx1W.dataLen = sizeof(kFrame1WData);
        lTx1W.hasHmac = true;
        lTx1W.hasCrc = true;

        uint8_t lHmacInput1W[7] = {static_cast<uint8_t>(IoHomeCommand::Execute), IOHC_ORIGINATOR_USER, IOHC_ACEI_1W, 0x32, 0x00, 0x00, 0x00};
        IoHomeCrypto::createHmac1W(lHmacInput1W, sizeof(lHmacInput1W), kSeq1W, kSystemKey, lTx1W.hmac);

        uint8_t lBuffer1W[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lLen1W = lTx1W.serializeRawWithCrc(lBuffer1W, sizeof(lBuffer1W));
        IoHomeFrame lRx1W;
        lRx1W.init();
        const bool lRoundTrip1W = (lLen1W > 0) && lRx1W.deserializeRawWithOptionalCrc(lBuffer1W, lLen1W) &&
                                  lRx1W.getSrcNodeId() == kSrcNodeId &&
                                  lRx1W.getDestNodeId() == kDestNodeId &&
                                  lRx1W.commandId == IoHomeCommand::Execute &&
                                  lRx1W.dataLen == sizeof(kFrame1WData) &&
                                  memcmp(lRx1W.data, kFrame1WData, sizeof(kFrame1WData)) == 0 &&
                                  lRx1W.hasHmac && lRx1W.hasCrc &&
                                  memcmp(lRx1W.hmac, lTx1W.hmac, IOHC_HMAC_SIZE) == 0;
        lChecks[2].ok = lRoundTrip1W;
        lChecks[3].ok = lRoundTrip1W && IoHomeCrypto::verifyHmac1W(lHmacInput1W, sizeof(lHmacInput1W), kSeq1W, lRx1W.hmac, kSystemKey);

        uint8_t lEncryptedKey[16] = {0};
        uint8_t lDecryptedKey[16] = {0};
        lChecks[4].ok = IoHomeCrypto::encrypt1WKey(kSystemKey, kTransferKey, kNodeAddress, lEncryptedKey) &&
                        IoHomeCrypto::decrypt1WKey(lEncryptedKey, kTransferKey, kNodeAddress, lDecryptedKey) &&
                        memcmp(lDecryptedKey, kSystemKey, sizeof(kSystemKey)) == 0;

        IoHomeFrame lChallengeResponse;
        lChallengeResponse.init();
        lChallengeResponse.setStart2W();
        lChallengeResponse.setFrameOrder(IOHC_CTRL0_ORDER_END);
        lChallengeResponse.setSrcNode(kSrcNodeId);
        lChallengeResponse.setDestNode(kDestNodeId);
        lChallengeResponse.commandId = IoHomeCommand::ChallengeResponse;
        memcpy(lChallengeResponse.data, kChallengeResponseData, sizeof(kChallengeResponseData));
        lChallengeResponse.dataLen = sizeof(kChallengeResponseData);
        lChallengeResponse.hasHmac = false;
        lChallengeResponse.hasCrc = true;

        uint8_t lChallengeResponseBuffer[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lChallengeResponseLen = lChallengeResponse.serializeRawWithCrc(lChallengeResponseBuffer, sizeof(lChallengeResponseBuffer));
        IoHomeFrame lParsedChallengeResponse;
        lChecks[5].ok = (lChallengeResponseLen > 0) &&
                        lParsedChallengeResponse.deserializeRawWithOptionalCrc(lChallengeResponseBuffer, lChallengeResponseLen) &&
                        lParsedChallengeResponse.commandId == IoHomeCommand::ChallengeResponse &&
                        lParsedChallengeResponse.dataLen == sizeof(kChallengeResponseData) &&
                        !lParsedChallengeResponse.hasHmac && lParsedChallengeResponse.hasCrc &&
                        memcmp(lParsedChallengeResponse.data, kChallengeResponseData, sizeof(kChallengeResponseData)) == 0;

        lChallengeResponse.hasCrc = false;
        uint8_t lChallengeResponseNoCrcBuffer[IOHC_FRAME_BUFFER_SIZE] = {0};
        const uint8_t lChallengeResponseNoCrcLen = lChallengeResponse.serialize2W(lChallengeResponseNoCrcBuffer, sizeof(lChallengeResponseNoCrcBuffer));
        IoHomeFrame lParsedChallengeResponseNoCrc;
        lChecks[6].ok = (lChallengeResponseNoCrcLen == IOHC_FRAME_MIN_SIZE + IOHC_HMAC_SIZE) &&
                        lParsedChallengeResponseNoCrc.deserializeFrame(lChallengeResponseNoCrcBuffer, lChallengeResponseNoCrcLen) &&
                        lParsedChallengeResponseNoCrc.commandId == IoHomeCommand::ChallengeResponse &&
                        lParsedChallengeResponseNoCrc.dataLen == sizeof(kChallengeResponseData) &&
                        !lParsedChallengeResponseNoCrc.hasHmac && !lParsedChallengeResponseNoCrc.hasCrc &&
                        memcmp(lParsedChallengeResponseNoCrc.data, kChallengeResponseData, sizeof(kChallengeResponseData)) == 0;

        IoHomeFrame lMaxCrc;
        lMaxCrc.init();
        lMaxCrc.setStart2W();
        lMaxCrc.setFrameOrder(IOHC_CTRL0_ORDER_END);
        lMaxCrc.setSrcNode(kSrcNodeId);
        lMaxCrc.setDestNode(kDestNodeId);
        lMaxCrc.commandId = IoHomeCommand::Private;
        for (uint8_t i = 0; i < IOHC_FRAME_MAX_DATA; i++)
            lMaxCrc.data[i] = i;
        lMaxCrc.dataLen = IOHC_FRAME_MAX_DATA;
        lMaxCrc.hasCrc = true;

        uint8_t lMaxCrcBuffer[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lMaxCrcLen = lMaxCrc.serializeRawWithCrc(lMaxCrcBuffer, sizeof(lMaxCrcBuffer));
        IoHomeFrame lParsedMaxCrc;
        lChecks[7].ok = (lMaxCrcLen == IOHC_FRAME_MIN_SIZE + IOHC_FRAME_MAX_DATA + IOHC_CRC_SIZE) &&
                        lParsedMaxCrc.deserializeRawWithOptionalCrc(lMaxCrcBuffer, lMaxCrcLen) &&
                        lParsedMaxCrc.commandId == IoHomeCommand::Private &&
                        lParsedMaxCrc.dataLen == IOHC_FRAME_MAX_DATA &&
                        lParsedMaxCrc.hasCrc &&
                        memcmp(lParsedMaxCrc.data, lMaxCrc.data, IOHC_FRAME_MAX_DATA) == 0;

        IoHomeFrame lStrictCrcFrame;
        lChecks[8].ok = (lLen2WRaw == lLen2W + IOHC_CRC_SIZE) &&
                        !lStrictCrcFrame.deserializeFrame(lBuffer2WRaw, lLen2WRaw) &&
                        lStrictCrcFrame.deserializeRawWithOptionalCrc(lBuffer2WRaw, lLen2WRaw);

        IoHomeFrame lWrongLengthFrame;
        lChecks[9].ok = (lLen2W > 0) && !lWrongLengthFrame.deserializeFrame(lBuffer2W, lLen2W - 1);

        uint8_t lMalformedDeclaredLen[sizeof(lBuffer2W)] = {0};
        memcpy(lMalformedDeclaredLen, lBuffer2W, lLen2W);
        lMalformedDeclaredLen[0] = (lMalformedDeclaredLen[0] & ~IOHC_CTRL0_LEN_MASK);
        IoHomeFrame lMalformedDeclaredFrame;
        lChecks[10].ok = (lLen2W > 0) && !lMalformedDeclaredFrame.deserializeFrame(lMalformedDeclaredLen, lLen2W);

        uint32_t lParsedValue = 0;
        uint8_t lParsedChannel = 0;
        lChecks[12].ok = parseUnsignedDecimal(" 42 ", lParsedValue) && lParsedValue == 42 &&
                         !parseUnsignedDecimal("", lParsedValue) &&
                         !parseUnsignedDecimal("12x", lParsedValue) &&
                         !parseUnsignedDecimal("4294967296", lParsedValue) &&
                         parseChannelIndex("2", 2, lParsedChannel) && lParsedChannel == 1 &&
                         !parseChannelIndex("0", 2, lParsedChannel) &&
                         !parseChannelIndex("3", 2, lParsedChannel) &&
                         parseHex24("0x123456", lParsedValue) && lParsedValue == 0x123456 &&
                         !parseHex24("0x1000000", lParsedValue) &&
                         !parseHex24("12zz", lParsedValue);

        constexpr uint16_t kFlashSelftestHeader = 18;
        constexpr uint16_t kFlashSelftestRecord = 24;
        lChecks[13].ok = clampFlashRecordCount(255, 8, kFlashSelftestHeader + 2 * kFlashSelftestRecord, kFlashSelftestHeader, kFlashSelftestRecord) == 2 &&
                         clampFlashRecordCount(4, 1, kFlashSelftestHeader + 4 * kFlashSelftestRecord, kFlashSelftestHeader, kFlashSelftestRecord) == 1 &&
                         clampFlashRecordCount(4, 8, kFlashSelftestHeader - 1, kFlashSelftestHeader, kFlashSelftestRecord) == 0 &&
                         clampFlashRecordCount(4, 8, kFlashSelftestHeader, kFlashSelftestHeader, 0) == 0;

        uint8_t lCorruptCrc[sizeof(lBuffer2WRaw)] = {0};
        memcpy(lCorruptCrc, lBuffer2WRaw, lLen2WRaw);
        if (lLen2WRaw >= 2)
            lCorruptCrc[lLen2WRaw - 1] ^= 0x01;
        IoHomeFrame lBadCrcFrame;
        lChecks[14].ok = (lLen2WRaw >= 2) && !lBadCrcFrame.deserializeRawWithOptionalCrc(lCorruptCrc, lLen2WRaw);

        uint8_t lBadHmac[IOHC_HMAC_SIZE] = {0};
        memcpy(lBadHmac, lTx2WHmac, IOHC_HMAC_SIZE);
        lBadHmac[0] ^= 0x80;
        lChecks[15].ok = !IoHomeCrypto::verifyHmac(lHmacInput2W, sizeof(lHmacInput2W), lBadHmac, kChallenge, kSystemKey);

        IoHomeFrame lKeyTransfer;
        lKeyTransfer.init();
        lKeyTransfer.ctrlByte0 = 0;
        lKeyTransfer.ctrlByte1 = 0x00;
        lKeyTransfer.setSrcNode(kSrcNodeId);
        lKeyTransfer.setDestNode(kDestNodeId);
        lKeyTransfer.commandId = IoHomeCommand::KeyTransfer;
        memcpy(lKeyTransfer.data, kEncrypted2WKey, sizeof(kEncrypted2WKey));
        lKeyTransfer.dataLen = sizeof(kEncrypted2WKey);
        lKeyTransfer.hasHmac = false;
        lKeyTransfer.hasCrc = true;

        uint8_t lKeyTransferBuffer[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lKeyTransferLen = lKeyTransfer.serializeRawWithCrc(lKeyTransferBuffer, sizeof(lKeyTransferBuffer));
        IoHomeFrame lParsedKeyTransfer;
        lChecks[16].ok = (lKeyTransferLen == IOHC_FRAME_MIN_SIZE + sizeof(kEncrypted2WKey) + IOHC_CRC_SIZE) &&
                         lParsedKeyTransfer.deserializeRawWithOptionalCrc(lKeyTransferBuffer, lKeyTransferLen) &&
                         lParsedKeyTransfer.commandId == IoHomeCommand::KeyTransfer &&
                         lParsedKeyTransfer.dataLen == sizeof(kEncrypted2WKey) &&
                         !lParsedKeyTransfer.hasHmac && lParsedKeyTransfer.hasCrc &&
                         memcmp(lParsedKeyTransfer.data, kEncrypted2WKey, sizeof(kEncrypted2WKey)) == 0;

        uint8_t lKeyTransferHmacInput[1 + sizeof(kEncrypted2WKey)] = {static_cast<uint8_t>(IoHomeCommand::KeyTransfer)};
        memcpy(lKeyTransferHmacInput + 1, kEncrypted2WKey, sizeof(kEncrypted2WKey));
        IoHomeFrame lKeyTransferAuth;
        lKeyTransferAuth.init();
        lKeyTransferAuth.ctrlByte0 = 0;
        lKeyTransferAuth.ctrlByte1 = 0x00;
        lKeyTransferAuth.setSrcNode(kSrcNodeId);
        lKeyTransferAuth.setDestNode(kDestNodeId);
        lKeyTransferAuth.commandId = IoHomeCommand::ChallengeResponse;
        const bool lKeyTransferHmacOk = IoHomeCrypto::createHmac2W(lKeyTransferHmacInput, sizeof(lKeyTransferHmacInput),
                                                                   kChallenge, kSystemKey, lKeyTransferAuth.data);
        lKeyTransferAuth.dataLen = IOHC_HMAC_SIZE;
        lKeyTransferAuth.hasHmac = false;
        lKeyTransferAuth.hasCrc = true;

        uint8_t lKeyTransferAuthBuffer[IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE] = {0};
        const uint8_t lKeyTransferAuthLen = lKeyTransferAuth.serializeRawWithCrc(lKeyTransferAuthBuffer, sizeof(lKeyTransferAuthBuffer));
        IoHomeFrame lParsedKeyTransferAuth;
        lChecks[17].ok = lChecks[16].ok && lKeyTransferHmacOk &&
                         (lKeyTransferAuthLen == IOHC_FRAME_MIN_SIZE + IOHC_HMAC_SIZE + IOHC_CRC_SIZE) &&
                         lParsedKeyTransferAuth.deserializeRawWithOptionalCrc(lKeyTransferAuthBuffer, lKeyTransferAuthLen) &&
                         lParsedKeyTransferAuth.commandId == IoHomeCommand::ChallengeResponse &&
                         lParsedKeyTransferAuth.dataLen == IOHC_HMAC_SIZE &&
                         !lParsedKeyTransferAuth.hasHmac && lParsedKeyTransferAuth.hasCrc &&
                         memcmp(lParsedKeyTransferAuth.data, lKeyTransferAuth.data, IOHC_HMAC_SIZE) == 0;

        // Byte-exact known vectors shared with the native protocol tests. These
        // keep the on-device console self-test useful when no host test runner is
        // available.
        static const uint8_t kVectorSystemKey[16] = {
            0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
            0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE};
        static const uint8_t kVector2WKeyChallenge[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
        static const uint8_t kVector2WAuthChallenge[6] = {0x0A, 0x1B, 0x2C, 0x3D, 0x4E, 0x5F};
        static const uint8_t kExpected2WEncryptedKey[16] = {
            0x10, 0x0F, 0x0F, 0xC2, 0xE1, 0x96, 0xA3, 0x95,
            0x76, 0x13, 0xD7, 0xAB, 0x9C, 0xFD, 0x83, 0x31};
        static const uint8_t kExpected2WHmac[IOHC_HMAC_SIZE] = {0x8D, 0x35, 0xDC, 0x56, 0x37, 0xF4};
        static const uint8_t kKeyInitTranscript[1] = {static_cast<uint8_t>(IoHomeCommand::KeyInitTransfer)};
        static const uint8_t kExpectedKeyInitIv[16] = {
            0x31, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
            0x00, 0x62, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};

        uint8_t lVector2WEncryptedKey[16] = {0};
        uint8_t lVector2WHmacInput[1 + sizeof(kExpected2WEncryptedKey)] = {static_cast<uint8_t>(IoHomeCommand::KeyTransfer)};
        uint8_t lVector2WHmac[IOHC_HMAC_SIZE] = {0};
        memcpy(lVector2WHmacInput + 1, kExpected2WEncryptedKey, sizeof(kExpected2WEncryptedKey));
        lChecks[18].ok = IoHomeCrypto::crypt2WKeyXor(kKeyInitTranscript, sizeof(kKeyInitTranscript),
                                                     kVector2WKeyChallenge, kVectorSystemKey,
                                                     IOHC_TRANSFER_KEY, lVector2WEncryptedKey) &&
                         memcmp(lVector2WEncryptedKey, kExpected2WEncryptedKey, sizeof(kExpected2WEncryptedKey)) == 0 &&
                         IoHomeCrypto::createHmac2W(lVector2WHmacInput, sizeof(lVector2WHmacInput),
                                                    kVector2WAuthChallenge, kVectorSystemKey, lVector2WHmac) &&
                         memcmp(lVector2WHmac, kExpected2WHmac, sizeof(kExpected2WHmac)) == 0;

        lChecks[19].ok = (lLen2W == IOHC_FRAME_MIN_SIZE + sizeof(kFrame2WData)) &&
                         ((lBuffer2W[0] & IOHC_CTRL0_LEN_MASK) + 1 == lLen2W) &&
                         (lChallengeResponseNoCrcLen == IOHC_FRAME_MIN_SIZE + IOHC_HMAC_SIZE) &&
                         ((lChallengeResponseNoCrcBuffer[0] & IOHC_CTRL0_LEN_MASK) + 1 == lChallengeResponseNoCrcLen) &&
                         (lKeyTransferLen == IOHC_FRAME_MIN_SIZE + sizeof(kEncrypted2WKey) + IOHC_CRC_SIZE);

        uint8_t lKeyInitIv[16] = {0};
        IoHomeCrypto::constructIv2W(kKeyInitTranscript, sizeof(kKeyInitTranscript),
                                    kVector2WKeyChallenge, lKeyInitIv);
        lChecks[20].ok = memcmp(lKeyInitIv, kExpectedKeyInitIv, sizeof(kExpectedKeyInitIv)) == 0;

        lChecks[21].ok = IoHomeCrypto::selfTest1WReferenceVectors();

        static const uint8_t kExpected1WEncryptedKey[16] = {
            0x82, 0x60, 0x89, 0xF3, 0x44, 0xCB, 0xCC, 0xAB,
            0x84, 0x26, 0xCE, 0x7C, 0x12, 0x51, 0xB8, 0xE0};
        static const uint8_t kExpected1WSendKeyHmac[IOHC_HMAC_SIZE] = {0x2D, 0x49, 0x8F, 0xBF, 0x1F, 0x7C};
        static const uint8_t kCaptureNodeAddress[3] = {0x48, 0x5B, 0x37};
        uint8_t lVector1WEncryptedKey[16] = {0};
        uint8_t lVector1WDecryptedKey[16] = {0};
        uint8_t lVector1WHmacInput[1 + sizeof(kExpected1WEncryptedKey)] = {static_cast<uint8_t>(IoHomeCommand::SendKey1W)};
        uint8_t lVector1WHmac[IOHC_HMAC_SIZE] = {0};
        memcpy(lVector1WHmacInput + 1, kExpected1WEncryptedKey, sizeof(kExpected1WEncryptedKey));
        lChecks[22].ok = IoHomeCrypto::encrypt1WKey(kVectorSystemKey, IOHC_TRANSFER_KEY,
                                                    kCaptureNodeAddress, lVector1WEncryptedKey) &&
                         memcmp(lVector1WEncryptedKey, kExpected1WEncryptedKey, sizeof(kExpected1WEncryptedKey)) == 0 &&
                         IoHomeCrypto::decrypt1WKey(lVector1WEncryptedKey, IOHC_TRANSFER_KEY,
                                                    kCaptureNodeAddress, lVector1WDecryptedKey) &&
                         memcmp(lVector1WDecryptedKey, kVectorSystemKey, sizeof(kVectorSystemKey)) == 0 &&
                         IoHomeCrypto::createHmac1W(lVector1WHmacInput, sizeof(lVector1WHmacInput),
                                                    0x1A2B, kVectorSystemKey, lVector1WHmac) &&
                         memcmp(lVector1WHmac, kExpected1WSendKeyHmac, sizeof(kExpected1WSendKeyHmac)) == 0;

        IoHomeFrame lBoundary1WExecute;
        lBoundary1WExecute.init();
        lBoundary1WExecute.set1WMode();
        lBoundary1WExecute.setFrameOrder(IOHC_CTRL0_ORDER_END);
        lBoundary1WExecute.ctrlByte1 = 0x00;
        lBoundary1WExecute.setSrcNode(kSrcNodeId);
        lBoundary1WExecute.setDestNode(kDestNodeId);
        lBoundary1WExecute.commandId = IoHomeCommand::Execute;
        memcpy(lBoundary1WExecute.data, kFrame1WData, sizeof(kFrame1WData));
        lBoundary1WExecute.dataLen = sizeof(kFrame1WData);
        memcpy(lBoundary1WExecute.hmac, lTx1W.hmac, IOHC_HMAC_SIZE);
        lBoundary1WExecute.hasHmac = true;
        lBoundary1WExecute.hasCrc = false;
        uint8_t lBoundary1WExecuteBuffer[IOHC_FRAME_BUFFER_SIZE] = {0};
        const uint8_t lBoundary1WExecuteLen = lBoundary1WExecute.serialize1W(lBoundary1WExecuteBuffer, sizeof(lBoundary1WExecuteBuffer));
        lChecks[23].ok = (lBoundary1WExecuteLen == IOHC_FRAME_MIN_SIZE + sizeof(kFrame1WData) + IOHC_HMAC_SIZE) &&
                         ((lBoundary1WExecuteBuffer[0] & IOHC_CTRL0_LEN_MASK) + 1 == lBoundary1WExecuteLen) &&
                         ((lBoundary1WExecuteBuffer[0] & IOHC_CTRL0_MODE_1W) != 0);

        IoHomeFrame lBoundary1WSendKey;
        lBoundary1WSendKey.init();
        lBoundary1WSendKey.set1WMode();
        lBoundary1WSendKey.setFrameOrder(IOHC_CTRL0_ORDER_END);
        lBoundary1WSendKey.ctrlByte1 = 0x00;
        lBoundary1WSendKey.setSrcNode(kSrcNodeId);
        lBoundary1WSendKey.setDestNode(kDestNodeId);
        lBoundary1WSendKey.commandId = IoHomeCommand::SendKey1W;
        memcpy(lBoundary1WSendKey.data, kExpected1WEncryptedKey, sizeof(kExpected1WEncryptedKey));
        lBoundary1WSendKey.data[16] = static_cast<uint8_t>(IoHomeManufacturer::Velux);
        lBoundary1WSendKey.data[17] = 0x01;
        lBoundary1WSendKey.data[18] = static_cast<uint8_t>((kSeq1W >> 8) & 0xFF);
        lBoundary1WSendKey.data[19] = static_cast<uint8_t>(kSeq1W & 0xFF);
        lBoundary1WSendKey.dataLen = 20;
        lBoundary1WSendKey.hasHmac = false;
        uint8_t lBoundary1WSendKeyBuffer[IOHC_FRAME_BUFFER_SIZE] = {0};
        const uint8_t lBoundary1WSendKeyLen = lBoundary1WSendKey.serialize1W(lBoundary1WSendKeyBuffer, sizeof(lBoundary1WSendKeyBuffer));
        lBoundary1WSendKey.hasHmac = true;
        lChecks[24].ok = (lBoundary1WSendKeyLen == 29) &&
                         ((lBoundary1WSendKeyBuffer[0] & IOHC_CTRL0_MODE_1W) != 0) &&
                         ((lBoundary1WSendKeyBuffer[0] & IOHC_CTRL0_LEN_MASK) + 1 == lBoundary1WSendKeyLen) &&
                         (lBoundary1WSendKey.serialize1W(lBoundary1WSendKeyBuffer, sizeof(lBoundary1WSendKeyBuffer)) == 0);

        for (const auto &lCheck : lChecks)
        {
            if (lCheck.ok)
                lOkCount++;
            logInfoP("ProtoSelfTest: %-24s %s", lCheck.name, lCheck.ok ? "OK" : "FAIL");
        }
        logInfoP("ProtoSelfTest: %u/%u checks passed", static_cast<unsigned int>(lOkCount), static_cast<unsigned int>(sizeof(lChecks) / sizeof(lChecks[0])));
        return true;
    }

    // === Gateway mode commands ===
    if (lSub == "gateway on")
    {
        // Enable fake gateway mode with a default node ID
        if (mController.getGatewayNodeId() == 0)
            mController.setGatewayNodeId(0x112233);
        if (mController.getGatewayKey()[0] == 0)
        {
            // Generate a default random stack key
            uint8_t lDefaultKey[16] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11, 0x22, 0x33,
                                       0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB};
            mController.setGatewayKey(lDefaultKey);
        }
        mController.setGatewayMode(true);
        return true;
    }
    if (lSub == "gateway off")
    {
        mController.setGatewayMode(false);
        return true;
    }
    if (lSub == "gateway status")
    {
        const uint8_t lPairedDeviceCount = mController.getGatewayPairedDeviceCount();
        logInfoP("Gateway mode: %s", mController.isGatewayMode() ? "ON" : "OFF");
        logInfoP("Gateway node: 0x%06X", mController.getGatewayNodeId());
        logInfoP("Paired devices: %u", static_cast<unsigned int>(lPairedDeviceCount));
        if (lPairedDeviceCount > 0)
        {
            for (uint8_t i = 0; i < lPairedDeviceCount; i++)
            {
                const uint32_t lNodeId = mController.getGatewayPairedNodeId(i);
                logInfoP("  Device %u: 0x%06X", static_cast<unsigned int>(i + 1), lNodeId);
            }
        }
        return true;
    }
    if (lSub.substr(0, 10) == "gateway node")
    {
        std::string lArg = lSub.substr(10);
        // trim spaces
        size_t lPos = 0;
        while (lPos < lArg.length() && isSpace(lArg[lPos]))
            lPos++;
        if (lPos > 0)
            lArg = lArg.substr(lPos);
        if (lArg.empty())
        {
            openknx.console.printHelpLine("iohc gateway node ADDR", "Set gateway node ID (hex, e.g. AABBCC)");
            return true;
        }
        uint8_t lNodeBytes[3] = {};
        if (parseHexBytes(lArg, lNodeBytes, 3))
        {
            const uint32_t lNodeId = (static_cast<uint32_t>(lNodeBytes[0]) << 16) |
                                     (static_cast<uint32_t>(lNodeBytes[1]) << 8) |
                                     static_cast<uint32_t>(lNodeBytes[2]);
            mController.setGatewayNodeId(lNodeId);
            logInfoP("Gateway node ID set to 0x%06X", lNodeId);
        }
        else
        {
            logInfoP("Invalid hex address. Use 6 hex digits (e.g. AABBCC)");
        }
        return true;
    }
    if (lSub.substr(0, 9) == "gateway key")
    {
        std::string lArg = lSub.substr(9);
        size_t lPos = 0;
        while (lPos < lArg.length() && isSpace(lArg[lPos]))
            lPos++;
        if (lPos > 0)
            lArg = lArg.substr(lPos);
        if (lArg.empty())
        {
            openknx.console.printHelpLine("iohc gateway key HEX32", "Set gateway stack key (32 hex chars)");
            return true;
        }
        uint8_t lKey[16] = {};
        if (parseHexBytes(lArg, lKey, 16))
        {
            mController.setGatewayKey(lKey);
            logInfoP("Gateway stack key set (redacted)");
        }
        else
        {
            logInfoP("Invalid hex key. Use 32 hex chars (16 bytes)");
        }
        return true;
    }
    if (lSub == "gateway clear")
    {
        mController.clearGatewayPairedDevices();
        return true;
    }

    if (lSub.substr(0, 5) == "radio")
    {
        mController.printCollisionFirst();
        const auto lHealth = mController.radioHealth();
        const int lInstantRssi = lHealth.currentRssiValid ? lHealth.currentRssi : 0;
        const char *lRadioState = "Unknown";
        switch (lHealth.radioState)
        {
        case RadioState::Idle:
            lRadioState = "Idle";
            break;
        case RadioState::Transmitting:
            lRadioState = "Tx";
            break;
        case RadioState::Receiving:
            lRadioState = "Rx";
            break;
        case RadioState::Sleep:
            lRadioState = "Sleep";
            break;
        }

#if defined(RADIO_SX1262)
        char lInitDevText[96];
        char lDevErrText[96];
        logInfoP("Radio: init=%d radio=%s ctrl=%d rxScan=%d passive=%d scan=%d preamble=%d q=%d duty=%u.%u%% lastRssi=%ddBm instRssiOk=%d instRssi=%ddBm freq=%d lastResp=%d initErr=%d status=0x%02X cmdStat=%d initDev=0x%04X[%s] devErr=0x%04X[%s] tcxo=%luus/%u rf=0x%02X busyTO=%d txS=%lu txD=%lu rxS=%lu irq=%lu poll=%lu pre=%lu preOnly=%lu sync=%lu rxD=%lu rxReadFail=%lu crc=%lu to=%lu lastIrq=0x%04X opB=0x%02X opA=0x%02X txSt=0x%02X txIrq=0x%04X",
                 lHealth.initialized ? 1 : 0,
                 lRadioState,
                 static_cast<int>(lHealth.controllerState),
                 lHealth.rxScanEnabled ? 1 : 0,
                 lHealth.passiveMode ? 1 : 0,
                 lHealth.networkScanActive ? 1 : 0,
                 lHealth.preambleDetected ? 1 : 0,
                 lHealth.queueDepth,
                 lHealth.dutyPermille / 10,
                 lHealth.dutyPermille % 10,
                 lHealth.lastRssi,
                 lHealth.currentRssiValid ? 1 : 0,
                 lInstantRssi,
                 lHealth.currentFreqIdx,
                 lHealth.lastResponseFreqIdx,
                 lHealth.initError,
                 lHealth.initStatusByte,
                 lHealth.initCommandStatus,
                 lHealth.initDeviceErrors,
                 describeSX1262DeviceErrors(lHealth.initDeviceErrors, lInitDevText, sizeof(lInitDevText)),
                 lHealth.lastDeviceErrors,
                 describeSX1262DeviceErrors(lHealth.lastDeviceErrors, lDevErrText, sizeof(lDevErrText)),
                 static_cast<unsigned long>(lHealth.tcxoStartupDelayUs),
                 lHealth.tcxoStartupAttempts,
                 lHealth.rfSwitchConfig,
                 lHealth.busyTimedOut ? 1 : 0,
                 static_cast<unsigned long>(lHealth.txStartCount),
                 static_cast<unsigned long>(lHealth.txDoneCount),
                 static_cast<unsigned long>(lHealth.rxStartCount),
                 static_cast<unsigned long>(lHealth.irqCount),
                 static_cast<unsigned long>(lHealth.irqPollHitCount),
                 static_cast<unsigned long>(lHealth.preambleIrqCount),
                 static_cast<unsigned long>(lHealth.preambleOnlyIrqCount),
                 static_cast<unsigned long>(lHealth.syncWordIrqCount),
                 static_cast<unsigned long>(lHealth.rxDoneCount),
                 static_cast<unsigned long>(lHealth.rxReadFailCount),
                 static_cast<unsigned long>(lHealth.crcErrorCount),
                 static_cast<unsigned long>(lHealth.timeoutCount),
                 lHealth.lastIrqStatus,
                 lHealth.lastOpStatusBefore,
                 lHealth.lastOpStatusAfter,
                 lHealth.lastTxSetStatus,
                 lHealth.lastTxIrqImmediate);
#else
        logInfoP("Radio: init=%d radio=%s ctrl=%d rxScan=%d passive=%d scan=%d preamble=%d q=%d duty=%u.%u%% lastRssi=%ddBm instRssiOk=%d instRssi=%ddBm freq=%d lastResp=%d initErr=%d status=0x%02X cmdStat=%d initDev=0x%04X devErr=0x%04X tcxo=%luus/%u rf=0x%02X busyTO=%d txS=%lu txD=%lu rxS=%lu irq=%lu poll=%lu pre=%lu preOnly=%lu sync=%lu rxD=%lu rxReadFail=%lu crc=%lu to=%lu lastIrq=0x%04X opB=0x%02X opA=0x%02X txSt=0x%02X txIrq=0x%04X",
                 lHealth.initialized ? 1 : 0,
                 lRadioState,
                 static_cast<int>(lHealth.controllerState),
                 lHealth.rxScanEnabled ? 1 : 0,
                 lHealth.passiveMode ? 1 : 0,
                 lHealth.networkScanActive ? 1 : 0,
                 lHealth.preambleDetected ? 1 : 0,
                 lHealth.queueDepth,
                 lHealth.dutyPermille / 10,
                 lHealth.dutyPermille % 10,
                 lHealth.lastRssi,
                 lHealth.currentRssiValid ? 1 : 0,
                 lInstantRssi,
                 lHealth.currentFreqIdx,
                 lHealth.lastResponseFreqIdx,
                 lHealth.initError,
                 lHealth.initStatusByte,
                 lHealth.initCommandStatus,
                 lHealth.initDeviceErrors,
                 lHealth.lastDeviceErrors,
                 static_cast<unsigned long>(lHealth.tcxoStartupDelayUs),
                 lHealth.tcxoStartupAttempts,
                 lHealth.rfSwitchConfig,
                 lHealth.busyTimedOut ? 1 : 0,
                 static_cast<unsigned long>(lHealth.txStartCount),
                 static_cast<unsigned long>(lHealth.txDoneCount),
                 static_cast<unsigned long>(lHealth.rxStartCount),
                 static_cast<unsigned long>(lHealth.irqCount),
                 static_cast<unsigned long>(lHealth.irqPollHitCount),
                 static_cast<unsigned long>(lHealth.preambleIrqCount),
                 static_cast<unsigned long>(lHealth.preambleOnlyIrqCount),
                 static_cast<unsigned long>(lHealth.syncWordIrqCount),
                 static_cast<unsigned long>(lHealth.rxDoneCount),
                 static_cast<unsigned long>(lHealth.rxReadFailCount),
                 static_cast<unsigned long>(lHealth.crcErrorCount),
                 static_cast<unsigned long>(lHealth.timeoutCount),
                 lHealth.lastIrqStatus,
                 lHealth.lastOpStatusBefore,
                 lHealth.lastOpStatusAfter,
                 lHealth.lastTxSetStatus,
                 lHealth.lastTxIrqImmediate);
#endif

        const auto &lExchange = mController.exchangeDiagnostics();
        logInfoP("Exchange diagnostics: timeout=%u authenticated-unconfirmed=%u",
                 static_cast<unsigned>(lExchange.timeoutCount),
                 static_cast<unsigned>(lExchange.unconfirmedCount));
        if (lExchange.lastUnconfirmed.valid)
        {
            const auto &lSnapshot = lExchange.lastUnconfirmed;
            const std::string lAge = lSnapshot.hasLastHeard
                                         ? std::to_string(lSnapshot.lastHeardAgeMs)
                                         : std::string("n/a");
            logInfoP("Exchange last-unconfirmed: node=0x%06X cmd=0x%02X attempt=%u last_preamble=%u belief=%s age_ms=%s freq=%lu rxDone=%u crc=%u rxPreamble=%u sync=%u irq=0x%04X len=%u rssi=%d",
                     lSnapshot.nodeId,
                     static_cast<unsigned>(static_cast<uint8_t>(lSnapshot.command)),
                     static_cast<unsigned>(lSnapshot.attempt),
                     static_cast<unsigned>(lSnapshot.preamble),
                     twoWayWakeBeliefName(lSnapshot.wakeBelief),
                     lAge.c_str(),
                     static_cast<unsigned long>(lSnapshot.frequencyHz),
                     lSnapshot.rxDone ? 1U : 0U,
                     lSnapshot.crcError ? 1U : 0U,
                     lSnapshot.preambleDetected ? 1U : 0U,
                     lSnapshot.syncDetected ? 1U : 0U,
                     lSnapshot.lastIrq,
                     static_cast<unsigned>(lSnapshot.lastLength),
                     lSnapshot.rssi);
        }

        if (iDebugKo)
            openknx.console.writeDiagnoseKo("R %d %d %d %d %d",
                                            lHealth.initialized ? 1 : 0,
                                            lHealth.initError,
                                            lHealth.initStatusByte,
                                            lHealth.initCommandStatus,
                                            lHealth.busyTimedOut ? 1 : 0);
        return true;
    }

    return false;
}

bool IoHomecontrol::handleRadioRaw(bool iDebugKo)
{
#if defined(RADIO_SX1262)
    const uint8_t lCrcInitMsb = mController.radio().debugReadRegister(SX1262_REG_CRC_INIT_MSB);
    const uint8_t lCrcInitLsb = mController.radio().debugReadRegister(SX1262_REG_CRC_INIT_LSB);
    const uint8_t lCrcPolyMsb = mController.radio().debugReadRegister(SX1262_REG_CRC_POLY_MSB);
    const uint8_t lCrcPolyLsb = mController.radio().debugReadRegister(SX1262_REG_CRC_POLY_LSB);
    const uint8_t lRxGain = mController.radio().debugReadRegister(SX1262_REG_RX_GAIN);
    const uint8_t lSync0 = mController.radio().debugReadRegister(SX1262_REG_SYNC_WORD_0);
    const uint8_t lSync1 = mController.radio().debugReadRegister(SX1262_REG_SYNC_WORD_1);
    const uint8_t lSync2 = mController.radio().debugReadRegister(SX1262_REG_SYNC_WORD_2);
    const uint16_t lDevErr = mController.radio().debugReadDeviceErrors();
    const auto lHealth = mController.radioHealth();
    if (iDebugKo)
        openknx.console.writeDiagnoseKo("RadioRaw: crcInit=%02X%02X crcPoly=%02X%02X rxGain=%02X sync=%02X%02X%02X devErr=0x%04X initDev=0x%04X tcxo=%luus/%u rf=0x%02X",
                                        lCrcInitMsb, lCrcInitLsb, lCrcPolyMsb, lCrcPolyLsb, lRxGain, lSync0, lSync1, lSync2,
                                        lDevErr,
                                        lHealth.initDeviceErrors,
                                        static_cast<unsigned long>(lHealth.tcxoStartupDelayUs),
                                        lHealth.tcxoStartupAttempts,
                                        lHealth.rfSwitchConfig);
    else
        logInfoP("RadioRaw: crcInit=%02X%02X crcPoly=%02X%02X rxGain=%02X sync=%02X%02X%02X devErr=0x%04X initDev=0x%04X tcxo=%luus/%u rf=0x%02X",
                 lCrcInitMsb, lCrcInitLsb, lCrcPolyMsb, lCrcPolyLsb, lRxGain, lSync0, lSync1, lSync2,
                 lDevErr,
                 lHealth.initDeviceErrors,
                 static_cast<unsigned long>(lHealth.tcxoStartupDelayUs),
                 lHealth.tcxoStartupAttempts,
                 lHealth.rfSwitchConfig);
    return true;
#elif defined(RADIO_SX1276)
    const uint8_t lVersion = mController.radio().debugReadRegister(REG_VERSION);
    const uint8_t lOpMode = mController.radio().debugReadRegister(REG_OPMODE);
    const uint8_t lFrfMsb = mController.radio().debugReadRegister(REG_FRFMSB);
    const uint8_t lFrfMid = mController.radio().debugReadRegister(REG_FRFMID);
    const uint8_t lFrfLsb = mController.radio().debugReadRegister(REG_FRFLSB);
    const uint8_t lRssiRaw = mController.radio().debugReadRegister(REG_RSSIVALUE);
    const uint8_t lIrq1 = mController.radio().debugReadRegister(REG_IRQFLAGS1);
    const uint8_t lIrq2 = mController.radio().debugReadRegister(REG_IRQFLAGS2);
    if (iDebugKo)
        openknx.console.writeDiagnoseKo("RadioRaw: ver=0x%02X op=0x%02X frf=%02X%02X%02X rssiRaw=0x%02X irq1=0x%02X irq2=0x%02X",
                                        lVersion, lOpMode, lFrfMsb, lFrfMid, lFrfLsb, lRssiRaw, lIrq1, lIrq2);
    else
        logInfoP("RadioRaw: ver=0x%02X op=0x%02X frf=%02X%02X%02X rssiRaw=0x%02X irq1=0x%02X irq2=0x%02X",
                 lVersion, lOpMode, lFrfMsb, lFrfMid, lFrfLsb, lRssiRaw, lIrq1, lIrq2);
    return true;
#else
    if (iDebugKo)
        openknx.console.writeDiagnoseKo("RadioRaw: only available for SX1262/SX1276 builds");
    else
        logInfoP("RadioRaw: only available for SX1262/SX1276 builds");
    return false;
#endif
}

void IoHomecontrol::savePower()
{
    mController.sleep();
}

bool IoHomecontrol::restorePower()
{
    mController.init();
    mController.startReceive();
    return true;
}
