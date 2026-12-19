#pragma once
#include "RadioTypes.h"
#include <stdint.h>
#include <string>

#ifdef ESP32
#include <esp_attr.h>
#else
#ifndef IRAM_ATTR
#define IRAM_ATTR
#endif
#endif

#include "IoHomeRadioTiming.h"
#if IOHC_SX1276_TIMING && defined(ESP32)
#include <freertos/FreeRTOS.h>
#endif

// SX1276 radio driver for io-homecontrol
// Adapted from https://github.com/nicolas5000/io-rts-esp32 for Arduino SPI
// Non-blocking design: TX/RX state polled via DIO0 pin
//
// SX1276 DIO usage (FSK packet mode). Each DIO is software-mappable via
// RegDioMapping1/RegDioMapping2. This driver wires only DIO0 and DIO4; the
// remaining lines are optional status outputs that can also be polled via SPI.
//   DIO0 (used): PayloadReady -> RX packet-received interrupt
//   DIO4 (used): PreambleDetect -> early RX activity / optional IRQ
//   DIO1 (free): FIFO flow control - FifoLevel / FifoEmpty / FifoFull
//                (needed for streaming frames larger than the 64-byte FIFO)
//   DIO2 (free): FifoFull / RxReady(SyncAddress) / RxTimeout, or raw Data in
//                continuous mode. SyncAddress fires slightly before PayloadReady.
//   DIO3 (free): FifoEmpty / TxReady - precise TX timing and back-to-back TX
// For single io-homecontrol frames that fit in the FIFO, DIO0 + DIO4 suffice.

class RadioSX1276
{
public:
  static constexpr uint8_t PIN_NOT_CONNECTED = RADIO_PIN_NOT_CONNECTED;

  RadioSX1276();
  bool setTimingRecording(bool enabled);
  void setTimingContext(uint64_t transaction,uint8_t attempt);
  void timingEvent(IoHomeTimingEvent event);
  bool popTiming(IoHomeRadioTiming::Entry &entry);
  uint32_t timingDrops() const;
  uint32_t timingIgnoredScans() const;
  uint8_t timingCaptureState() const;
#if defined(IOHC_SX1276_SOFTWARE_PHY)
  static constexpr bool softwarePhyEnabled() { return true; }
#else
  static constexpr bool softwarePhyEnabled() { return false; }
#endif
  bool timingRecording() const;
  bool timingPreambleAvailable() const {return mCaptureEdges && preambleEvidenceAvailable();}
  bool timingSyncAvailable() const {return mCaptureEdges && syncEvidenceAvailable();}
  static constexpr bool timingCompiled() {return IOHC_SX1276_TIMING!=0;}
  static constexpr uint32_t timingBufferBytes() {
#if IOHC_SX1276_TIMING
    return sizeof(IoHomeRadioTiming);
#else
    return 0;
#endif
  }
#ifdef TEST_NATIVE
  void nativeDio0Edge(uint32_t us,bool recorded=true);
  void setNativeTimingClock(uint32_t (*clock)()) {mNativeTimingClock=clock;}
  void nativeReceiveEdge(bool sync,uint32_t time){if(!mCaptureEdges||mState!=RadioState::Receiving)return;if(sync){mSyncEdgeUs=time;mSyncEdgeValid=true;}else{mPreambleEdgeUs=time;mPreambleEdgeValid=true;}}
  using ReadRegister = uint8_t (*)(void *,uint8_t);
  using WriteRegister = void (*)(void *,uint8_t,uint8_t);
  void setNativeTransport(void *context,ReadRegister read,WriteRegister write){mNativeContext=context;mNativeRead=read;mNativeWrite=write;}
#endif

  // Logging prefix required by log*P macros used in this class
  std::string logPrefix();

  void init(uint8_t iCsPin, uint8_t iResetPin, uint8_t iDio0Pin, uint8_t iDio4Pin = PIN_NOT_CONNECTED,uint8_t iDio2Pin=PIN_NOT_CONNECTED,bool captureEdges=false);
  RadioError configure();
  RadioError setFrequency(uint32_t iFreqHz);
  uint32_t rxRetuneRestarts()const{return mRxRetuneRestarts;}
  RadioError setReceiveBandwidths(uint32_t rxHz, uint32_t afcHz);
  RadioError setOutputPower(uint8_t iPower);
  // RegPreambleMsb/Lsb count FSK bytes, not bits or UART-framed software bytes.
  RadioError setPreambleLength(uint16_t iPreambleBytes);
  uint16_t maxPreambleLength() const { return softwarePhyEnabled() ? 52428 : 65535; }
  uint16_t defaultStartPreamble() const { return 32; }
  uint16_t defaultResponsePreamble() const { return 12; }
  RadioError startTransmit(const uint8_t *iData, uint8_t iLen);
  RadioError startReceive();
  bool isTxDone();
  bool isPacketAvailable();
  bool isPreambleDetected() const;
  bool isSyncDetected() const;
  uint8_t readPacket(uint8_t *oBuffer, uint8_t iMaxLen);
  int16_t lastRssi() const;
  bool preambleEvidenceAvailable() const { return mDio4Pin != PIN_NOT_CONNECTED; }
  bool syncEvidenceAvailable() const { return mDio2Pin != PIN_NOT_CONNECTED; }
  const RadioReceiveEvidence &lastReceiveEvidence() const { return mLastReceiveEvidence; }
  bool currentRssi(int16_t &oRssi);
  void sleep();
  void standby();
  RadioState state() const;
  bool isInitialized() const;
  // Call only under exclusive idle ownership; no TX or command replay.
  enum class RecoveryReason : uint8_t {None,Uninitialized,Version,ReceiveMode,Bandwidth};
  bool superviseIdleReceive(uint32_t nowMs);
  bool setSupervisionIntervalMs(uint16_t ms) {if((ms!=3000&&ms!=5000)||mState==RadioState::Transmitting)return false;mSupervisionIntervalMs=ms;return true;}
  uint16_t supervisionIntervalMs()const{return mSupervisionIntervalMs;}
  uint32_t watchdogTriggers()const{return mWatchdogTriggers;}
  uint8_t recoverySuccesses()const{return mRecoverySuccesses;}
  RecoveryReason recoveryReason()const{return mRecoveryReason;}
  uint8_t recoveryAttempts() const {return mRecoveryAttempts;}
  bool recoveryExhausted() const {return mRecoveryAttempts>=3;}

  uint32_t txStartCount() const;
  uint32_t txDoneCount() const;
  uint32_t rxStartCount() const;
  uint32_t irqCount() const;
  uint32_t rxPayloadReadyPollCount() const;
  uint32_t rxFifoOverrunCount() const;
  uint32_t rxFifoEmptyCount() const;
  uint32_t rxCrcFailCount() const;
  uint8_t lastRxLen() const;
  uint16_t lastRxIrqStatus() const;
  uint16_t lastIrqStatus() const;
  uint8_t lastOpStatusBefore() const;
  uint8_t lastOpStatusAfter() const;
  uint8_t lastTxSetStatus() const;
  uint16_t lastTxIrqImmediate() const;

  /* Debug helpers (allow console to poke/read registers for diagnostics) */
  uint8_t debugReadRegister(uint8_t iAddr);
  void debugWriteRegister(uint8_t iAddr, uint8_t iVal);
  uint16_t debugReadDeviceErrors();

  // EMS2 protocol mode (building-wide wake)
  void configureEms2Mode();
  void configureStandardMode();
  RadioError sendEms2Wake();

private:
#if IOHC_SX1276_TIMING
  IoHomeRadioTiming mTiming;
#ifdef ESP32
  portMUX_TYPE mTimingMux=portMUX_INITIALIZER_UNLOCKED;
#endif
  void IRAM_ATTR timingAt(IoHomeTimingEvent event,uint32_t us,bool isr=false);
  uint32_t timingClock() const;
#endif
#ifdef TEST_NATIVE
  uint32_t (*mNativeTimingClock)()=nullptr;
  void *mNativeContext=nullptr;ReadRegister mNativeRead=nullptr;WriteRegister mNativeWrite=nullptr;
#endif
  uint32_t mHealthCheckedMs=0,mWatchdogTriggers=0;uint8_t mRecoveryAttempts=0,mRecoverySuccesses=0;
  uint16_t mSupervisionIntervalMs=5000;
  RecoveryReason mRecoveryReason=RecoveryReason::None;
  uint32_t mRequestedRxHz=41667,mRequestedAfcHz=41667;uint8_t mRequestedPower=14;
  bool restoreStandardConfiguration();
  bool mSyncRssiValid=false;
  uint8_t mSyncRssiRaw=0;
  uint8_t mDio2Pin=PIN_NOT_CONNECTED;bool mCaptureEdges=false;
  volatile uint32_t mPreambleEdgeUs=0,mSyncEdgeUs=0;volatile bool mPreambleEdgeValid=false,mSyncEdgeValid=false;
  static void IRAM_ATTR preambleIsr(void *arg);
  static void IRAM_ATTR syncIsr(void *arg);
  uint8_t mCsPin;
  uint8_t mResetPin;
  uint8_t mDio0Pin;
  uint8_t mDio4Pin;
  bool mInitialized;
  volatile RadioState mState;
  int16_t mLastRssi;
  RadioReceiveEvidence mLastReceiveEvidence;
  uint32_t mCurrentFreq;
  uint32_t mPreviousStandardFrequency;
  void configurePacketFraming(bool software);
#if defined(IOHC_SX1276_SOFTWARE_PHY)
  void clearSoftwareReceive();
  bool pollSoftwareReceive(uint16_t irq);
  uint32_t softwareReceiveClock() const;
  uint8_t mSoftwareRaw[64]{}, mSoftwareFrame[64]{};
  uint8_t mSoftwareRawLength=0, mSoftwareFrameLength=0;
  bool mSoftwareSync=false;
  uint32_t mSoftwareSyncUs=0, mSoftwareNextReadUs=0;
#endif
  bool mEms2Mode;
  uint32_t mTxStartCount;
  uint32_t mTxDoneCount;
  uint32_t mRxStartCount;
  uint32_t mRxRetuneRestarts=0;
  uint32_t mIrqCount;
  uint32_t mRxPayloadReadyPollCount;
  uint32_t mRxFifoOverrunCount;
  uint32_t mRxFifoEmptyCount;
  uint32_t mRxCrcFailCount;
  uint8_t mLastRxLen;
  uint16_t mLastRxIrqStatus;
  uint16_t mLastIrqStatus;
  uint8_t mLastOpStatusBefore;
  uint8_t mLastOpStatusAfter;
  uint8_t mLastTxSetStatus;
  uint16_t mLastTxIrqImmediate;

  // Interrupt-driven DIO0 detection (ESP32 only)
  volatile bool mDio0Fired;
  static void IRAM_ATTR dio0Isr(void *arg);

  // SPI register access
  uint8_t readRegister(uint8_t iAddr);
  void writeRegister(uint8_t iAddr, uint8_t iVal);
  void writeFifo(const uint8_t *iData, uint8_t iLen);
  uint8_t readFifo(uint8_t *oData, uint8_t iMaxLen);
  uint16_t readIrqStatus();
  uint16_t synthesizeDeviceErrors(uint16_t iIrqStatus) const;

  // Internal mode switching
  void setMode(uint8_t iMode);

  // Hardware reset
  void resetChip();

  // Calibrate radio oscillator
  void calibrate();

  // Compact configuration read-back for pair/radio diagnostics.
  void logConfigDump();
};
