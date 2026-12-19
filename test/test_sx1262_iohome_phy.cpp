#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "protocol/IoHomeManagementCodecs.h"
#include "radio/SX1262IoHomePhy.h"
#include "radio/SX1262RxBandwidth.h"

static int sTestsPassed = 0;
static int sTestsFailed = 0;

#define TEST(name) static void test_##name()
#define RUN(name)                  \
  do                               \
  {                                \
    const int failed = sTestsFailed; \
    printf("  %-50s ", #name);     \
    test_##name();                 \
    if (sTestsFailed == failed)    \
    {                              \
      printf("[PASS]\n");          \
      sTestsPassed++;              \
    }                              \
  } while (0)

#define ASSERT_TRUE(expr)                              \
  do                                                   \
  {                                                    \
    if (!(expr))                                       \
    {                                                  \
      printf("[FAIL] line %d: %s\n", __LINE__, #expr); \
      sTestsFailed++;                                  \
      return;                                          \
    }                                                  \
  } while (0)

#define ASSERT_EQ(a, b) ASSERT_TRUE((a) == (b))
#define ASSERT_MEM_EQ(a, b, n) ASSERT_TRUE(std::memcmp((a), (b), (n)) == 0)

namespace
{
  void shiftBitsMsb(const uint8_t *iSrc, size_t iSrcLen, uint8_t iShiftBits, uint8_t *oDst, size_t iDstLen)
  {
    std::memset(oDst, 0, iDstLen);
    for (size_t i = 0; i < iSrcLen * 8U; i++)
    {
      const uint8_t lBit = static_cast<uint8_t>((iSrc[i / 8U] >> (7U - (i % 8U))) & 0x01U);
      if (lBit == 0)
        continue;

      const size_t lDstBit = i + iShiftBits;
      oDst[lDstBit / 8U] |= static_cast<uint8_t>(1U << (7U - (lDstBit % 8U)));
    }
  }
}

namespace
{
  size_t insertUartPauses(const uint8_t *iFrame, size_t iFrameLen, const uint8_t *iPauses,
                          size_t iOffset, uint8_t *oRaw, size_t iRawCapacity)
  {
    uint8_t lPacked[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
    if (!sx1262EncodeIoHomeFrame(iFrame, iFrameLen, lPacked, sizeof(lPacked)))
      return 0;
    std::memset(oRaw, 0xFF, iRawCapacity);
    size_t lPos = iOffset;
    for (size_t lCell = 0; lCell < iFrameLen + IOHC_CRC_SIZE; ++lCell)
    {
      lPos += iPauses[lCell];
      if (lPos + 10U > iRawCapacity * 8U)
        return 0;
      for (size_t lBit = 0; lBit < 10U; ++lBit, ++lPos)
      {
        const size_t lSource = lCell * 10U + lBit;
        if ((lPacked[lSource / 8U] & (0x80U >> (lSource % 8U))) == 0)
          oRaw[lPos / 8U] &= static_cast<uint8_t>(~(0x80U >> (lPos % 8U)));
      }
    }
    return (lPos + 7U) / 8U;
  }

  // Decoded frames from laberning/home_io_control#307. The UART envelope
  // is reconstructed with transport CRC and the reported pause positions.
  constexpr uint8_t kChallenge[] = {
      0x0E, 0x00, 0xC0, 0xFF, 0xEE, 0xB1, 0xC2, 0xD3, 0x3C, 0xAA, 0xEC, 0x2F, 0x34, 0x51, 0x77};
  constexpr uint8_t kClosing[] = {
      0x96, 0x00, 0xC0, 0xFF, 0xEE, 0xB1, 0xC2, 0xD3, 0x04, 0x05, 0x00, 0xFC,
      0x05, 0xC8, 0x00, 0x00, 0x00, 0xC0, 0xFF, 0xEE, 0x01, 0x00, 0x00};
}

TEST(decodes_pilot_wire_capture_with_reported_uart_pauses)
{
  for (uint8_t lOffset = 0; lOffset < SX1262_IOHOME_UART_PROBE_MAX_BIT_OFFSET; ++lOffset)
  {
    for (bool lFinal : {false, true})
    {
      const auto *lFrame = lFinal ? kClosing : kChallenge;
      const size_t lFrameLen = lFinal ? sizeof(kClosing) : sizeof(kChallenge);
      uint8_t lPauses[sizeof(kClosing) + IOHC_CRC_SIZE] = {};
      lPauses[5] = 1;
      if (!lFinal)
        lPauses[13] = 1;
      uint8_t lRaw[SX1262_IOHOME_RX_FIXED_LEN] = {};
      const size_t lRawLen = insertUartPauses(lFrame, lFrameLen, lPauses, lOffset, lRaw, sizeof(lRaw));
      ASSERT_TRUE(lRawLen > 0);
      ASSERT_TRUE(sx1262PeekIoHomeFrameLength(lRaw, SX1262_IOHOME_EARLY_HEADER_RAW_LEN) >= lFrameLen);
      uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
      size_t lDecodedLen = 0;
      ASSERT_TRUE(!sx1262FindIoHomeFrame(lRaw, lRawLen - 1U, lDecoded, sizeof(lDecoded), lDecodedLen));
      ASSERT_TRUE(sx1262FindIoHomeFrame(lRaw, lRawLen, lDecoded, sizeof(lDecoded), lDecodedLen));
      ASSERT_EQ(lDecodedLen, lFrameLen);
      ASSERT_MEM_EQ(lDecoded, lFrame, lFrameLen);
    }
  }
}

TEST(decodes_reported_sx1262_priority_lock_capture)
{
  // laberning/home_io_control#268, comment 7548401597. The first reply also
  // has an original raw FIFO capture. The second is available as frame bytes.
  const uint8_t raw[] = {
      0x68, 0xC0, 0x10, 0x4D, 0xF7, 0x5D, 0xCB, 0xD0, 0xE5, 0x17,
      0x2C, 0x54, 0x17, 0xFD, 0x01, 0x61, 0xD5, 0xDF, 0xF2, 0xC1,
      0x71, 0x4B, 0x6C, 0x45, 0x0E, 0x6E, 0xAC, 0x78, 0x4A, 0x3E,
      0xA3, 0xD5, 0x1C, 0x20, 0x60, 0x94, 0x16, 0xC7, 0x12, 0x56};
  const uint8_t replies[][14] = {
      {0x8B, 0x00, 0x90, 0xDF, 0xDD, 0x7A, 0x38, 0xD1, 0x1A, 0x05, 0xFF, 0x01, 0xC3, 0x75},
      {0x8B, 0x00, 0x90, 0xDF, 0xDD, 0xDF, 0x14, 0xF3, 0x1A, 0x05, 0xFF, 0x01, 0x73, 0xA2}};
  uint8_t decoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t decodedLength = 0;
  ASSERT_TRUE(sx1262FindIoHomeFrame(raw, sizeof(raw), decoded, sizeof(decoded), decodedLength));
  ASSERT_EQ(decodedLength, sizeof(replies[0]) - IOHC_CRC_SIZE);
  ASSERT_MEM_EQ(decoded, replies[0], decodedLength);

  for (const auto &reply : replies)
  {
    ASSERT_EQ(IoHomeCrypto::crc16Kermit(reply, decodedLength), uint16_t(reply[12] | reply[13] << 8U));
    IoHomePriorityState state;
    ASSERT_TRUE(ioHomeDecodePriority(reply + 9, 3, 7, state));
    ASSERT_EQ(state.lock, IoHomePriorityLock::Locked);
    ASSERT_EQ(state.rawTime, 0xFFU);
    ASSERT_TRUE(!state.refreshEnabled);
  }
}

TEST(bounds_uart_pause_before_each_cell_including_crc)
{
  for (size_t lCell = 1; lCell < sizeof(kChallenge) + IOHC_CRC_SIZE; ++lCell)
  {
    for (uint8_t lIdle = 0; lIdle <= 4; ++lIdle)
    {
      uint8_t lPauses[sizeof(kChallenge) + IOHC_CRC_SIZE] = {};
      lPauses[lCell] = lIdle;
      uint8_t lRaw[SX1262_IOHOME_RX_FIXED_LEN] = {};
      const size_t lRawLen = insertUartPauses(kChallenge, sizeof(kChallenge), lPauses, 0, lRaw, sizeof(lRaw));
      uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
      size_t lDecodedLen = 0;
      ASSERT_TRUE(lRawLen > 0);
      ASSERT_EQ(sx1262FindIoHomeFrame(lRaw, lRawLen, lDecoded, sizeof(lDecoded), lDecodedLen), lIdle <= 3);
    }
  }
}

TEST(rejects_invalid_uart_framing_with_pauses)
{
  uint8_t lPauses[sizeof(kChallenge) + IOHC_CRC_SIZE] = {};
  lPauses[5] = 3;
  uint8_t lRaw[SX1262_IOHOME_RX_FIXED_LEN] = {};
  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  auto lLen = insertUartPauses(kChallenge, sizeof(kChallenge), lPauses, 0, lRaw, sizeof(lRaw));
  ASSERT_TRUE(lLen > 0);
  lRaw[53U / 8U] |= 0x80U >> (53U % 8U); // Damaged start bit exceeds the three-bit pause.
  ASSERT_TRUE(!sx1262FindIoHomeFrame(lRaw, lLen, lDecoded, sizeof(lDecoded), lDecodedLen));

  lLen = insertUartPauses(kChallenge, sizeof(kChallenge), lPauses, 0, lRaw, sizeof(lRaw));
  lRaw[62U / 8U] &= static_cast<uint8_t>(~(0x80U >> (62U % 8U))); // Damaged stop bit.
  ASSERT_TRUE(!sx1262FindIoHomeFrame(lRaw, lLen, lDecoded, sizeof(lDecoded), lDecodedLen));

  lLen = insertUartPauses(kChallenge, sizeof(kChallenge), lPauses, 1, lRaw, sizeof(lRaw));
  ASSERT_EQ(sx1262DecodeIoHomeUart(lRaw, lLen, 0, lDecoded, sizeof(lDecoded)), 0u);
}

TEST(resolve_sync_remaps_iohome_pattern)
{
  const uint8_t lSync[] = {0x55, 0xFF, 0x33};
  const auto lConfig = sx1262ResolveIoHomeSyncWord(lSync, sizeof(lSync));
  const uint8_t lExpected[] = {0x57, 0xFD, 0x99};
  ASSERT_TRUE(lConfig.softwarePhyEnabled);
  ASSERT_EQ(lConfig.syncWordBits, 24u);
  ASSERT_MEM_EQ(lConfig.syncWord, lExpected, sizeof(lExpected));
}

TEST(rx_bandwidth_command_codes_match_sx1262_table)
{
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz39_0), 0x1C);
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz46_9), 0x14);
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz58_6), 0x0C);
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz78_2), 0x1B);
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz117_3), 0x0B);
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz156_2), 0x1A);
  ASSERT_EQ(static_cast<uint8_t>(RadioSX1262RxBandwidth::Khz187_2), 0x12);
  ASSERT_TRUE(isValidRadioSX1262RxBandwidth(RadioSX1262RxBandwidth::Khz156_2));
  ASSERT_TRUE(!isValidRadioSX1262RxBandwidth(static_cast<RadioSX1262RxBandwidth>(0xFF)));
}

TEST(resolve_sync_keeps_non_iohome_pattern)
{
  const uint8_t lSync[] = {0x2D, 0xD4};
  const auto lConfig = sx1262ResolveIoHomeSyncWord(lSync, sizeof(lSync));
  ASSERT_TRUE(!lConfig.softwarePhyEnabled);
  ASSERT_EQ(lConfig.syncWordBits, 16u);
  ASSERT_MEM_EQ(lConfig.syncWord, lSync, sizeof(lSync));
}

TEST(encode_and_find_round_trip_frame)
{
  const uint8_t lFrame[] = {0x48, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x07};
  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  ASSERT_TRUE(sx1262FindIoHomeFrame(lEncoded, lEncodedLen, lDecoded, sizeof(lDecoded), lDecodedLen));
  ASSERT_EQ(lDecodedLen, sizeof(lFrame));
  ASSERT_MEM_EQ(lDecoded, lFrame, sizeof(lFrame));
}

TEST(find_frame_with_bit_offset)
{
  const uint8_t lFrame[] = {0x4C, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x28, 0x01, 0x00, 0x00, 0x00};
  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  uint8_t lShifted[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN + 2] = {};
  shiftBitsMsb(lEncoded, lEncodedLen, 3, lShifted, sizeof(lShifted));

  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  ASSERT_TRUE(sx1262FindIoHomeFrame(lShifted, sizeof(lShifted), lDecoded, sizeof(lDecoded), lDecodedLen));
  ASSERT_EQ(lDecodedLen, sizeof(lFrame));
  ASSERT_MEM_EQ(lDecoded, lFrame, sizeof(lFrame));
}

TEST(peek_length_from_raw_header)
{
  const uint8_t lFrame[] = {0x4C, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x28, 0x01, 0x00, 0x00, 0x00};
  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen >= SX1262_IOHOME_EARLY_HEADER_RAW_LEN);
  ASSERT_EQ(sx1262PeekIoHomeFrameLength(lEncoded, SX1262_IOHOME_EARLY_HEADER_RAW_LEN), sizeof(lFrame));
  ASSERT_EQ(sx1262IoHomeRawBytesForFrame(sizeof(lFrame)), lEncodedLen);
}

TEST(peek_length_from_shifted_raw_header)
{
  const uint8_t lFrame[] = {0x48, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x07};
  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  uint8_t lShifted[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN + 2] = {};
  shiftBitsMsb(lEncoded, lEncodedLen, 3, lShifted, sizeof(lShifted));
  ASSERT_EQ(sx1262PeekIoHomeFrameLength(lShifted, SX1262_IOHOME_EARLY_HEADER_RAW_LEN), sizeof(lFrame));
}

TEST(find_send_key_frame_with_out_of_length_trailer)
{
  uint8_t lFrame[35] = {
      0xFC, 0x00, 0x00, 0x00, 0xBF, 0x7E, 0x9E, 0x6E, 0x30};
  for (uint8_t i = 0; i < 20; ++i)
    lFrame[9U + i] = static_cast<uint8_t>(0x20U + i);
  for (uint8_t i = 0; i < IOHC_HMAC_SIZE; ++i)
    lFrame[29U + i] = static_cast<uint8_t>(0xA0U + i);

  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  ASSERT_TRUE(sx1262FindIoHomeFrame(lEncoded, lEncodedLen, lDecoded, sizeof(lDecoded), lDecodedLen));
  ASSERT_EQ(lDecodedLen, sizeof(lFrame));
  ASSERT_MEM_EQ(lDecoded, lFrame, sizeof(lFrame));
}

TEST(find_send_key_frame_without_trailer)
{
  uint8_t lFrame[29] = {
      0xFC, 0x00, 0x00, 0x00, 0xBF, 0x7E, 0x9E, 0x6E, 0x30};
  for (uint8_t i = 0; i < 20; ++i)
    lFrame[9U + i] = static_cast<uint8_t>(0x40U + i);

  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  ASSERT_TRUE(sx1262FindIoHomeFrame(lEncoded, lEncodedLen, lDecoded, sizeof(lDecoded), lDecodedLen));
  ASSERT_EQ(lDecodedLen, sizeof(lFrame));
  ASSERT_MEM_EQ(lDecoded, lFrame, sizeof(lFrame));
}

TEST(rejects_out_of_length_trailer_on_other_commands)
{
  uint8_t lFrame[35] = {
      0xFC, 0x00, 0x00, 0x00, 0xBF, 0x7E, 0x9E, 0x6E, 0x39};
  for (uint8_t i = 0; i < 20; ++i)
    lFrame[9U + i] = static_cast<uint8_t>(0x60U + i);
  const uint16_t lDeclaredCrc = IoHomeCrypto::crc16Kermit(lFrame, 29);
  lFrame[29] = static_cast<uint8_t>(lDeclaredCrc) ^ 0xFFU;
  lFrame[30] = static_cast<uint8_t>(lDeclaredCrc >> 8U) ^ 0xFFU;
  for (uint8_t i = 31; i < sizeof(lFrame); ++i)
    lFrame[i] = static_cast<uint8_t>(0x80U + i);

  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  ASSERT_TRUE(!sx1262FindIoHomeFrame(lEncoded, lEncodedLen, lDecoded, sizeof(lDecoded), lDecodedLen));
  ASSERT_EQ(lDecodedLen, 0u);
}

TEST(rejects_crc_invalid_capture)
{
  const uint8_t lFrame[] = {0x48, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x07};
  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_TRUE(lEncodedLen > 0);

  lEncoded[lEncodedLen / 2U] ^= 0x20U;

  uint8_t lDecoded[IOHC_FRAME_BUFFER_SIZE] = {};
  size_t lDecodedLen = 0;
  ASSERT_TRUE(!sx1262FindIoHomeFrame(lEncoded, lEncodedLen, lDecoded, sizeof(lDecoded), lDecodedLen));
  ASSERT_EQ(lDecodedLen, 0u);
}

TEST(encode_respects_max_output_size)
{
  const uint8_t lFrame[] = {0x48, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x07};
  uint8_t lTiny[2] = {};
  ASSERT_EQ(sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lTiny, sizeof(lTiny)), 0u);
}

TEST(encode_pads_partial_uart_byte_high)
{
  // 11 protocol bytes (frame + CRC) use 110 UART bits, leaving two unused
  // bits in the final encoded byte. UART mark/idle is high.
  const uint8_t lFrame[] = {0x48, 0x00, 0x00, 0x00, 0x3F, 0x00, 0xFA, 0x34, 0x07};
  uint8_t lEncoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN] = {};
  const size_t lEncodedLen = sx1262EncodeIoHomeFrame(lFrame, sizeof(lFrame), lEncoded, sizeof(lEncoded));
  ASSERT_EQ(lEncodedLen, 14u);
  ASSERT_EQ(static_cast<uint8_t>(lEncoded[lEncodedLen - 1U] & 0x03U), 0x03U);
}

TEST(config_and_key_opcodes_pass_crc_length_filter_without_allowlist)
{
  // Nina issue #162 publishes these header/data bytes WITHOUT its RF CRC.
  // Encode creates a synthetic CRC/UART envelope for the actual PHY parser.
  for (uint8_t command : {0x2E,0x2F,0x37,0x38}) {
    uint8_t frame[]={0x49,0x30,0xC6,0x4C,0x3B,0xA9,0x94,0xE2,command,0x02};
    uint8_t encoded[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN]{};
    const auto length=sx1262EncodeIoHomeFrame(frame,sizeof(frame),encoded,sizeof(encoded));
    ASSERT_TRUE(length>0);
    uint8_t decoded[IOHC_FRAME_BUFFER_SIZE]{}; size_t decodedLength=0;
    ASSERT_TRUE(sx1262FindIoHomeFrame(encoded,length,decoded,sizeof(decoded),decodedLength));
    ASSERT_EQ(decodedLength,sizeof(frame)); ASSERT_MEM_EQ(decoded,frame,sizeof(frame));
    encoded[length/2]^=0x20;
    ASSERT_TRUE(!sx1262FindIoHomeFrame(encoded,length,decoded,sizeof(decoded),decodedLength));
  }
}

TEST(fixed_stride_recovers_only_two_isolated_uart_delimiter_errors)
{
  // Reconstructed UART with synthetic delimiter damage; protocol bytes unchanged.
  uint8_t pauses[sizeof(kChallenge) + IOHC_CRC_SIZE]{};
  const auto flip = [](uint8_t *raw, size_t bit) { raw[bit / 8U] ^= 0x80U >> (bit % 8U); };
  for (uint8_t offset = 0; offset < 8; ++offset)
  {
    uint8_t raw[SX1262_IOHOME_RX_FIXED_LEN]{}, frame[IOHC_FRAME_BUFFER_SIZE]{};
    const size_t rawLen = insertUartPauses(kChallenge, sizeof(kChallenge), pauses, offset, raw, sizeof(raw));
    ASSERT_TRUE(rawLen > 0);
    size_t frameLen = 0;
    flip(raw, offset + 30);
    ASSERT_TRUE(sx1262FindIoHomeFrame(raw, rawLen, frame, sizeof(frame), frameLen));
    ASSERT_EQ(frameLen, sizeof(kChallenge));
    ASSERT_MEM_EQ(frame, kChallenge, frameLen);
    flip(raw, offset + (sizeof(kChallenge) + IOHC_CRC_SIZE - 1) * 10 + 9);
    ASSERT_TRUE(sx1262FindIoHomeFrame(raw, rawLen, frame, sizeof(frame), frameLen));
    ASSERT_TRUE(!sx1262FindIoHomeFrame(raw, rawLen - 1, frame, sizeof(frame), frameLen));
    flip(raw, offset + 54); // data-bit damage still fails transport CRC.
    ASSERT_TRUE(!sx1262FindIoHomeFrame(raw, rawLen, frame, sizeof(frame), frameLen));
    flip(raw, offset + 54);
    flip(raw, offset + 69);
    ASSERT_TRUE(!sx1262FindIoHomeFrame(raw, rawLen, frame, sizeof(frame), frameLen));
    flip(raw, offset + 30);
    flip(raw, offset + 69);
    flip(raw, offset + 9); // the first cell must be correctly framed.
    ASSERT_TRUE(!sx1262FindIoHomeFrame(raw, rawLen, frame, sizeof(frame), frameLen));
  }
}

TEST(damaged_challenge_only_surfaces_a_crc_invalid_endpoint_hint)
{
  uint8_t raw[SX1262_IOHOME_RX_FIXED_LEN]{};
  const auto length = sx1262EncodeIoHomeFrame(kChallenge, sizeof(kChallenge), raw, sizeof(raw));
  ASSERT_TRUE(!sx1262FindDamagedChallenge(raw, length).source);
  // Flip a CRC data bit, outside the challenge and header.
  constexpr size_t crcBit = sizeof(kChallenge) * 10U + 1U;
  raw[crcBit / 8U] ^= 0x80U >> (crcBit % 8U);
  ASSERT_TRUE(sx1262FindDamagedChallenge(raw, length).matches(0xB1C2D3, 0xC0FFEE));
  ASSERT_TRUE(!sx1262FindDamagedChallenge(raw, length).matches(0xB1C2D4, 0xC0FFEE));
  ASSERT_TRUE(!sx1262FindDamagedChallenge(raw, length - 1).source);
  size_t decodedLength = 0;
  uint8_t decoded[IOHC_FRAME_BUFFER_SIZE]{};
  ASSERT_TRUE(!sx1262FindIoHomeFrame(raw, length, decoded, sizeof(decoded), decodedLength));
  ASSERT_EQ(decodedLength, 0U);
}

TEST(repairs_one_bit_only_in_an_armed_directed_challenge)
{
  const auto flip = [](uint8_t *raw, unsigned bit) {
    const unsigned packed = bit / 8U * 10U + 1U + bit % 8U;
    raw[packed / 8U] ^= 0x80U >> (packed % 8U);
  };
  for (uint8_t bit = 0; bit < (sizeof(kChallenge) + IOHC_CRC_SIZE) * 8U; ++bit) {
    uint8_t raw[SX1262_IOHOME_RX_FIXED_LEN]{}, frame[IOHC_FRAME_BUFFER_SIZE]{};
    const auto length = sx1262EncodeIoHomeFrame(kChallenge, sizeof(kChallenge), raw, sizeof(raw));
    uint8_t corrected = 0xFF;
    flip(raw, bit);
    const bool lengthBit = bit < 8 && ((1U << bit) & IOHC_CTRL0_LEN_MASK);
    ASSERT_EQ(sx1262RepairDirectedChallenge(raw, length, 0xB1C2D3, 0xC0FFEE,
                                           frame, sizeof(frame), corrected), !lengthBit);
    if (!lengthBit) {
      ASSERT_EQ(corrected, bit);
      ASSERT_MEM_EQ(frame, kChallenge, sizeof(kChallenge));
    }
    ASSERT_TRUE(!sx1262RepairDirectedChallenge(raw, length, 0xB1C2D4, 0xC0FFEE,
                                              frame, sizeof(frame), corrected));
    ASSERT_TRUE(!sx1262RepairDirectedChallenge(raw, length - 1, 0xB1C2D3, 0xC0FFEE,
                                              frame, sizeof(frame), corrected));
  }
  uint8_t raw[SX1262_IOHOME_RX_FIXED_LEN]{}, frame[IOHC_FRAME_BUFFER_SIZE]{};
  const auto length = sx1262EncodeIoHomeFrame(kChallenge, sizeof(kChallenge), raw, sizeof(raw));
  uint8_t corrected = 0xFF;
  ASSERT_TRUE(!sx1262RepairDirectedChallenge(raw, length, 0xB1C2D3, 0xC0FFEE, frame, sizeof(frame), corrected));
  flip(raw, 81);
  flip(raw, 93);
  ASSERT_TRUE(!sx1262RepairDirectedChallenge(raw, length, 0xB1C2D3, 0xC0FFEE, frame, sizeof(frame), corrected));
}

int main()
{
  printf("SX1262 io-home PHY tests\n");
  RUN(config_and_key_opcodes_pass_crc_length_filter_without_allowlist);
  RUN(rx_bandwidth_command_codes_match_sx1262_table);
  RUN(resolve_sync_remaps_iohome_pattern);
  RUN(decodes_pilot_wire_capture_with_reported_uart_pauses);
  RUN(decodes_reported_sx1262_priority_lock_capture);
  RUN(bounds_uart_pause_before_each_cell_including_crc);
  RUN(rejects_invalid_uart_framing_with_pauses);
  RUN(fixed_stride_recovers_only_two_isolated_uart_delimiter_errors);
  RUN(damaged_challenge_only_surfaces_a_crc_invalid_endpoint_hint);
  RUN(repairs_one_bit_only_in_an_armed_directed_challenge);
  RUN(resolve_sync_keeps_non_iohome_pattern);
  RUN(encode_and_find_round_trip_frame);
  RUN(find_frame_with_bit_offset);
  RUN(peek_length_from_raw_header);
  RUN(peek_length_from_shifted_raw_header);
  RUN(find_send_key_frame_with_out_of_length_trailer);
  RUN(find_send_key_frame_without_trailer);
  RUN(rejects_out_of_length_trailer_on_other_commands);
  RUN(rejects_crc_invalid_capture);
  RUN(encode_respects_max_output_size);
  RUN(encode_pads_partial_uart_byte_high);

  printf("\nPassed: %d\n", sTestsPassed);
  if (sTestsFailed != 0)
  {
    printf("Failed: %d\n", sTestsFailed);
    return 1;
  }

  return 0;
}
