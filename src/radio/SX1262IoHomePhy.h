#pragma once

#include "../protocol/IoHomeFrame.h"

#include <stddef.h>
#include <stdint.h>

struct SX1262IoHomePhySyncConfig
{
  uint8_t syncWord[8];
  uint8_t syncWordBits;
  bool softwarePhyEnabled;
};

inline constexpr uint8_t SX1262_IOHOME_UART_BITS_PER_BYTE = 10;
inline constexpr uint8_t SX1262_IOHOME_UART_MAX_IDLE_BITS = 3;
inline constexpr uint8_t SX1262_IOHOME_UART_PROBE_MAX_BIT_OFFSET = 10;
inline constexpr uint8_t SX1262_IOHOME_EARLY_HEADER_RAW_LEN = 3;
inline constexpr uint8_t SX1262_IOHOME_EARLY_READ_MARGIN = 2;
// Capture a maximum-sized frame plus CRC, inter-cell pauses and probe offset.
inline constexpr size_t SX1262_IOHOME_MAX_RX_CELLS = IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE;
inline constexpr uint8_t SX1262_IOHOME_RX_FIXED_LEN =
    (SX1262_IOHOME_MAX_RX_CELLS * SX1262_IOHOME_UART_BITS_PER_BYTE +
     (SX1262_IOHOME_MAX_RX_CELLS - 1U) * SX1262_IOHOME_UART_MAX_IDLE_BITS +
     SX1262_IOHOME_UART_PROBE_MAX_BIT_OFFSET - 1U + 7U) / 8U;
inline constexpr uint8_t SX1262_IOHOME_RX_READ_LEN = SX1262_IOHOME_RX_FIXED_LEN;
inline constexpr size_t SX1262_IOHOME_MAX_ENCODED_FRAME_LEN =
    ((IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE) * SX1262_IOHOME_UART_BITS_PER_BYTE + 7U) / 8U;

SX1262IoHomePhySyncConfig sx1262ResolveIoHomeSyncWord(const uint8_t *iSyncWord, uint8_t iSyncWordLen);
size_t sx1262EncodeIoHomeFrame(const uint8_t *iFrame, size_t iFrameLen, uint8_t *oEncoded, size_t iEncodedMaxLen);
size_t sx1262DecodeIoHomeUart(const uint8_t *iRaw, size_t iRawLen, uint8_t iBitOffset, uint8_t *oDecoded, size_t iDecodedMaxLen);
uint8_t sx1262PeekIoHomeFrameLength(const uint8_t *iRaw, size_t iRawLen);
size_t sx1262IoHomeRawBytesForFrame(size_t iFrameLen);
bool sx1262FindIoHomeFrame(const uint8_t *iRaw, size_t iRawLen,
                           uint8_t *oFrame, size_t iFrameMaxLen, size_t &oFrameLen);


// Diagnostic endpoint hint from an otherwise unusable candidate. Only the
// CRC-valid decoder can return protocol bytes to the controller.
struct SX1262DamagedChallenge {
  uint32_t source = 0, destination = 0;
  bool matches(uint32_t peer, uint32_t controller) const
  {
    return source && destination && source == peer && destination == controller;
  }
};
SX1262DamagedChallenge sx1262FindDamagedChallenge(const uint8_t *raw, size_t length);


// Called only after both CRC-valid passes have failed. The caller supplies
// the peer and controller of an already outstanding directed status read.
bool sx1262RepairDirectedChallenge(const uint8_t *raw, size_t length, uint32_t peer, uint32_t controller,
                                  uint8_t *frame, size_t capacity, uint8_t &correctedBit);
