#include <cstring>
#include "RadioSX1276Bandwidth.h"
#include "RadioSX1276.h"
#if defined(IOHC_SX1276_SOFTWARE_PHY)
#include "SX1262IoHomePhy.h"
#include "IoHomeAirtime.h"
#endif
#include "sx1276Regs-Fsk.h"
#include "../protocol/IoHomeCommands.h"
#include "../protocol/IoHomeFrame.h"
#ifndef TEST_NATIVE
#include "OpenKNX.h"
#else
#define logInfoP(...) ((void)0)
#endif

#ifdef ESP32
#include <SPI.h>
#include <Arduino.h>
#include <esp_timer.h>
#else
// Stubs for non-ESP32 compilation
#include <stdint.h>
#include <string.h>
static void pinMode(uint8_t, uint8_t) {}
static void digitalWrite(uint8_t, uint8_t) {}
static int digitalRead(uint8_t) { return 0; }
static void delay(unsigned long) {}
static unsigned long millis() { return 0; }
#define OUTPUT 1
#define INPUT 0
#define HIGH 1
#define LOW 0
#endif

static constexpr uint8_t kMaxSx1276PayloadLen = IOHC_FRAME_BUFFER_SIZE + IOHC_CRC_SIZE;

// Reference-compatible SX1276 DIO mapping for FSK/io-homecontrol.
// DIO0 remains mapped to PacketSent in TX and PayloadReady in RX.
// DIO4 is mapped to PreambleDetect via RegDioMapping2/MapPreambleDetect,
// matching the working SX1276 reference instead of the earlier minimal DIO0-only map.
// Optional DIO2=11 SyncAddress: Semtech Rev5 Table30 (page69).
// https://cdn.sparkfun.com/assets/a/a/0/b/5/DS_SX1276-7-8-9_W_APP_V5.pdf
static constexpr uint8_t kDioMapping1IohcReference = 0x39;
static constexpr uint8_t kDioMapping2IohcReference = 0xF1;

// SX1276 operating modes (RegOpMode)
#define RF_OPMODE_SLEEP 0x00
#define RF_OPMODE_STANDBY 0x01
#define RF_OPMODE_FSTX 0x02
#define RF_OPMODE_TX 0x03
#define RF_OPMODE_FSRX 0x04
#define RF_OPMODE_RX 0x05

// SX1276 RegOpMode flags
#define RF_OPMODE_LONGRANGEMODE_LORA 0x80
#define RF_OPMODE_LOWFREQUENCYMODE_ON 0x08

// SPI read/write masks
#define SPI_WRITE_MASK 0x80
#define SPI_READ_MASK 0x7F

RadioSX1276::RadioSX1276()
    : mCsPin(0), mResetPin(0), mDio0Pin(0), mDio4Pin(PIN_NOT_CONNECTED),
      mInitialized(false), mState(RadioState::Idle),
      mLastRssi(0), mCurrentFreq(0), mPreviousStandardFrequency(IOHC_FREQ_2), mEms2Mode(false),
      mTxStartCount(0), mTxDoneCount(0), mRxStartCount(0), mIrqCount(0),
      mRxPayloadReadyPollCount(0), mRxFifoOverrunCount(0), mRxFifoEmptyCount(0),
      mRxCrcFailCount(0), mLastRxLen(0),
      mLastRxIrqStatus(0), mLastIrqStatus(0), mLastOpStatusBefore(0), mLastOpStatusAfter(0),
      mLastTxSetStatus(0), mLastTxIrqImmediate(0), mDio0Fired(false)
{
}

bool RadioSX1276::timingRecording() const {
#if IOHC_SX1276_TIMING
    return mTiming.enabled;
#else
    return false;
#endif
}
uint32_t RadioSX1276::timingDrops() const {
#if IOHC_SX1276_TIMING
    return mTiming.drops;
#else
    return 0;
#endif
}
uint32_t RadioSX1276::timingIgnoredScans() const {
#if IOHC_SX1276_TIMING
    return mTiming.ignoredScans;
#else
    return 0;
#endif
}
uint8_t RadioSX1276::timingCaptureState() const {
#if IOHC_SX1276_TIMING
    return uint8_t(mTiming.capture);
#else
    return 0;
#endif
}
bool RadioSX1276::setTimingRecording(bool enabled) {
#if IOHC_SX1276_TIMING
    if (mState==RadioState::Transmitting) return false;
#ifdef ESP32
    portENTER_CRITICAL(&mTimingMux);
#endif
    if (!enabled && mTiming.enabled && mTiming.capture==IoHomeRadioTiming::Capture::Active)
        mTiming.push(IoHomeTimingEvent::CaptureStopped,timingClock(),mCurrentFreq,uint8_t(mState),mLastIrqStatus);
    mTiming.enabled=false;
    if (enabled) mTiming.reset();
    mTiming.enabled=enabled;
#ifdef ESP32
    portEXIT_CRITICAL(&mTimingMux);
#endif
    return true;
#else
    (void)enabled; return false;
#endif
}
void RadioSX1276::setTimingContext(uint64_t transaction,uint8_t attempt) {
#if IOHC_SX1276_TIMING
    if (!mTiming.enabled || mState==RadioState::Transmitting) return;
#ifdef ESP32
    portENTER_CRITICAL(&mTimingMux);
#endif
    mTiming.pendingTransaction=transaction;mTiming.pendingAttempt=attempt;
#ifdef ESP32
    portEXIT_CRITICAL(&mTimingMux);
#endif
#else
    (void)transaction;(void)attempt;
#endif
}
bool RadioSX1276::popTiming(IoHomeRadioTiming::Entry &entry) {
#if IOHC_SX1276_TIMING
#ifdef ESP32
    portENTER_CRITICAL(&mTimingMux);
#endif
    const bool available=mTiming.pop(entry);
#ifdef ESP32
    portEXIT_CRITICAL(&mTimingMux);
#endif
    return available;
#else
    (void)entry;return false;
#endif
}
#if IOHC_SX1276_TIMING
uint32_t RadioSX1276::timingClock() const {
#ifdef TEST_NATIVE
    return mNativeTimingClock ? mNativeTimingClock() : 0;
#elif defined(ESP32)
    return micros();
#else
    return 0;
#endif
}
void RadioSX1276::timingAt(IoHomeTimingEvent event,uint32_t us,bool isr) {
    if (!mTiming.enabled || mTiming.capture!=IoHomeRadioTiming::Capture::Active) return;
#ifdef ESP32
    if (isr) portENTER_CRITICAL_ISR(&mTimingMux); else portENTER_CRITICAL(&mTimingMux);
#else
    (void)isr;
#endif
    mTiming.push(event,us,mCurrentFreq,uint8_t(mState),mLastIrqStatus);
#ifdef ESP32
    if (isr) portEXIT_CRITICAL_ISR(&mTimingMux); else portEXIT_CRITICAL(&mTimingMux);
#endif
}
#endif
void RadioSX1276::timingEvent(IoHomeTimingEvent event) {
#if IOHC_SX1276_TIMING
    if (mTiming.enabled) {
        if (mTiming.capture!=IoHomeRadioTiming::Capture::Active ||
            ((event==IoHomeTimingEvent::RxSetupBegin || event==IoHomeTimingEvent::RxRegistersDone ||
              event==IoHomeTimingEvent::RxModeWritten || event==IoHomeTimingEvent::RxReturn) && mCurrentFreq!=mTiming.txHz)) {
            // Task-owned scan counter. No lock, timestamp or ISR writes here.
            if (event==IoHomeTimingEvent::RxSetupBegin || event==IoHomeTimingEvent::RxRegistersDone ||
                event==IoHomeTimingEvent::RxModeWritten || event==IoHomeTimingEvent::RxReturn)
                if(mTiming.ignoredScans!=UINT32_MAX)++mTiming.ignoredScans;
            return;
        }
        timingAt(event,timingClock());
    }
#else
    (void)event;
#endif
}
#ifdef TEST_NATIVE
void RadioSX1276::nativeDio0Edge(uint32_t us,bool recorded) {
    mDio0Fired=true;++mIrqCount;
#if IOHC_SX1276_TIMING
    if (recorded && (mState==RadioState::Transmitting || mState==RadioState::Receiving))
        timingAt(mState==RadioState::Transmitting ? IoHomeTimingEvent::TxDoneIsr : IoHomeTimingEvent::PayloadIsr,us,true);
#else
    (void)us;(void)recorded;
#endif
}
#endif

#ifdef ESP32
void IRAM_ATTR RadioSX1276::dio0Isr(void *arg)
{
    RadioSX1276 *self = static_cast<RadioSX1276 *>(arg);
    self->mDio0Fired = true;
    self->mIrqCount++;
#if IOHC_SX1276_TIMING
    if (self->mTiming.enabled && self->mTiming.capture==IoHomeRadioTiming::Capture::Active && (self->mState==RadioState::Transmitting || self->mState==RadioState::Receiving))
        self->timingAt(self->mState==RadioState::Transmitting ? IoHomeTimingEvent::TxDoneIsr : IoHomeTimingEvent::PayloadIsr,uint32_t(esp_timer_get_time()),true);
#endif
}
#endif

#ifdef ESP32
void IRAM_ATTR RadioSX1276::preambleIsr(void *arg){auto *self=static_cast<RadioSX1276*>(arg);if(self->mState==RadioState::Receiving&&!self->mPreambleEdgeValid){self->mPreambleEdgeUs=uint32_t(esp_timer_get_time());self->mPreambleEdgeValid=true;
#if IOHC_SX1276_TIMING
self->timingAt(IoHomeTimingEvent::PreambleIsr,self->mPreambleEdgeUs,true);
#endif
}}
void IRAM_ATTR RadioSX1276::syncIsr(void *arg){auto *self=static_cast<RadioSX1276*>(arg);if(self->mState==RadioState::Receiving&&!self->mSyncEdgeValid){self->mSyncEdgeUs=uint32_t(esp_timer_get_time());self->mSyncEdgeValid=true;
#if IOHC_SX1276_TIMING
self->timingAt(IoHomeTimingEvent::SyncIsr,self->mSyncEdgeUs,true);
#endif
}}
#endif

void RadioSX1276::init(uint8_t iCsPin, uint8_t iResetPin, uint8_t iDio0Pin, uint8_t iDio4Pin,uint8_t iDio2Pin,bool captureEdges)
{
    mDio2Pin=iDio2Pin;mCaptureEdges=captureEdges;
    mCsPin = iCsPin;
    mResetPin = iResetPin;
    mDio0Pin = iDio0Pin;
    mDio4Pin = iDio4Pin;

#ifdef ESP32
    // Configure pins
    pinMode(mCsPin, OUTPUT);
    digitalWrite(mCsPin, HIGH);
    pinMode(mResetPin, OUTPUT);
    pinMode(mDio0Pin, INPUT);
    if (mDio4Pin != PIN_NOT_CONNECTED)
        pinMode(mDio4Pin, INPUT);

    // Initialize SPI with explicit board pins to avoid default-bus pin reconfiguration.
    SPI.begin(IOHC_SPI_SCK, IOHC_SPI_MISO, IOHC_SPI_MOSI, mCsPin);

    // Attach DIO0 interrupt for packet detection
    attachInterruptArg(digitalPinToInterrupt(mDio0Pin), dio0Isr, this, RISING);
#endif

#ifdef ESP32
    if(mCaptureEdges&&mDio4Pin!=PIN_NOT_CONNECTED)attachInterruptArg(digitalPinToInterrupt(mDio4Pin),preambleIsr,this,RISING);
    if(mCaptureEdges&&mDio2Pin!=PIN_NOT_CONNECTED){pinMode(mDio2Pin,INPUT);attachInterruptArg(digitalPinToInterrupt(mDio2Pin),syncIsr,this,RISING);}
#endif
    // Hardware reset
    resetChip();

    // Verify chip presence by reading version register
    uint8_t lVersion = readRegister(REG_VERSION);
    if (lVersion == 0x12) // SX1276
    {
        mInitialized = true;
    }
    else
    {
        mInitialized = false;
        return;
    }

    // Calibrate first (before register configuration, per nicolas5000)
    calibrate();

    // Configure for io-homecontrol FSK mode
    configure();
}

void RadioSX1276::resetChip()
{
#ifdef ESP32
    digitalWrite(mResetPin, LOW);
    delay(1);
    digitalWrite(mResetPin, HIGH);
    delay(10);
#endif
}

std::string RadioSX1276::logPrefix()
{
#ifdef TEST_NATIVE
    return "RadioSX1276";
#else
    return openknx.logger.buildPrefix("RadioSX1276", 0);
#endif
}

RadioError RadioSX1276::configure()
{
    if (!mInitialized)
        return RadioError::NotInitialized;

    // Enter standby mode for configuration
    setMode(RF_OPMODE_STANDBY);

    // Set FSK mode (not LoRa) and force HF band.
    // Bit 7 = LoRa mode, bit 3 = LowFrequencyModeOn.
    // io-homecontrol runs at 868/869 MHz, so LowFrequencyModeOn must be 0.
    // Keeping bit 3 set made RegOpMode read back as 0x09 (standby + LF),
    // which can prevent the chip from actually entering TX at 868 MHz.
    uint8_t lOpMode = readRegister(REG_OPMODE);
    lOpMode &= ~RF_OPMODE_LONGRANGEMODE_LORA;
    lOpMode &= ~RF_OPMODE_LOWFREQUENCYMODE_ON;
    writeRegister(REG_OPMODE, lOpMode);

    // Disable clock output (save power)
    writeRegister(REG_OSC, RF_OSC_CLKOUT_OFF);

    // Bit rate: 38400 bps
    // BitRate = FXOSC / BitRateReg = 32000000 / 833 = 38415.366 bps
    uint16_t lBitRate = 833;
    writeRegister(REG_BITRATEMSB, (lBitRate >> 8) & 0xFF);
    writeRegister(REG_BITRATELSB, lBitRate & 0xFF);

    // Frequency deviation: 19200 Hz
    // Fdev = Fstep * FdevReg = 61.035 * 314 ≈ 19165 Hz (per nicolas5000)
    uint16_t lFdev = 314;
    writeRegister(REG_FDEVMSB, (lFdev >> 8) & 0xFF);
    writeRegister(REG_FDEVLSB, lFdev & 0xFF);

    // Hardware-validated TX shaping: Gaussian BT=1.0 with a 15 us PA ramp.
    writeRegister(REG_PARAMP,
                  RF_PARAMP_MODULATIONSHAPING_GAUSSIAN_BT_1_0 | RF_PARAMP_0015_US);

    // Over-current protection: 240 mA (required for PA_BOOST at higher power)
    writeRegister(REG_OCP, RF_OCP_ON | RF_OCP_TRIM_240_MA);

    // LNA: maximum gain (G1) + boost
    writeRegister(REG_LNA, 0x23);

    // Tuned 41.7 kHz RX/AFC bandwidth rejects adjacent-channel noise while
    // retaining the validated io-homecontrol waveform.
    writeRegister(REG_RXBW, RF_RXBW_41_7_KHZ);

    writeRegister(REG_AFCBW, RF_RXBW_41_7_KHZ);

    // RSSI smoothing: 8-sample averaging
    writeRegister(REG_RSSICONFIG, 0x02);

    // RX config: RestartRxOnCollision ON, AFC auto ON, AGC auto ON,
    // trigger on preamble detect (per nicolas5000)
    writeRegister(REG_RXCONFIG, RF_RXCONFIG_RESTARTRXONCOLLISION_ON |
                                    RF_RXCONFIG_AFCAUTO_ON |
                                    RF_RXCONFIG_AGCAUTO_ON |
                                    RF_RXCONFIG_RXTRIGER_PREAMBLEDETECT);

    // AFC auto-clear between packets
    writeRegister(REG_AFCFEI, RF_AFCFEI_AFCAUTOCLEAR_ON);

    // Preamble detector: ON, 2-byte window, tolerance=10 chip errors over that window
    writeRegister(REG_PREAMBLEDETECT, 0xAA);

    // IoHomeOn preamble: 8 configured bytes; MCU timing fits ~10 bits/byte.
    // RF framing/ramp qualification is pending; see IoHomeAirtime.h.
    writeRegister(REG_PREAMBLEMSB, 0x00);
    writeRegister(REG_PREAMBLELSB, 0x08);

    configurePacketFraming(softwarePhyEnabled());
    setPreambleLength(8);

    // FIFO threshold: TX start as soon as FIFO is not empty (per nicolas5000)
    writeRegister(REG_FIFOTHRESH, RF_FIFOTHRESH_TXSTARTCONDITION_FIFONOTEMPTY);

    // Reference-compatible DIO mapping.
    // DIO0 still provides PacketSent in TX and PayloadReady in RX.
    // DIO4, when wired, provides PreambleDetect. We program the full reference
    // mapping even if DIO4 is not connected so register dumps match captures.
    writeRegister(REG_DIOMAPPING1,mCaptureEdges&&mDio2Pin!=PIN_NOT_CONNECTED?0x3D:kDioMapping1IohcReference);
    writeRegister(REG_DIOMAPPING2, kDioMapping2IohcReference);

    // Set default frequency (CH2 = 868.95 MHz, the shared 1W/2W channel)
    setFrequency(IOHC_FREQ_2);

    // Set default power
    setOutputPower(14);

    // Enable fast frequency hopping (REG_PLLHOP: FastHopOn = 1)
    uint8_t lPllHop = readRegister(REG_PLLHOP);
    writeRegister(REG_PLLHOP, lPllHop | RF_PLLHOP_FASTHOP_ON);

    logConfigDump();

    return RadioError::None;
}

void RadioSX1276::configurePacketFraming(bool software)
{
#if defined(IOHC_SX1276_SOFTWARE_PHY)
    if (software) {
        const auto sync = sx1262ResolveIoHomeSyncWord(IOHC_SYNC_WORD, 3);
        writeRegister(REG_SYNCCONFIG, 0x72); // Fixed raw FSK, three-byte sync, 0x55 fill.
        writeRegister(REG_SYNCVALUE1, sync.syncWord[0]);
        writeRegister(REG_SYNCVALUE2, sync.syncWord[1]);
        writeRegister(REG_SYNCVALUE3, sync.syncWord[2]);
        writeRegister(REG_PACKETCONFIG1, 0x00);
        writeRegister(REG_PACKETCONFIG2, RF_PACKETCONFIG2_DATAMODE_PACKET);
        writeRegister(REG_PAYLOADLENGTH, SX1262_IOHOME_RX_FIXED_LEN);
        clearSoftwareReceive();
        return;
    }
#else
    (void)software;
#endif
    // Hardware io-homecontrol framing. Sync detection on,
    // AA fill polarity, PLL auto-restart off, and a two-byte 0x55/0xFF match.
    // The third 0x33 value remains the on-air power-frame byte.
    writeRegister(REG_SYNCCONFIG, RF_SYNCCONFIG_IOHOME_2_BYTES);
    writeRegister(REG_SYNCVALUE1, IOHC_SYNC_WORD[0]);
    writeRegister(REG_SYNCVALUE2, IOHC_SYNC_WORD[1]);
    writeRegister(REG_SYNCVALUE3, IOHC_SYNC_WORD[2]);

    // Packet config 1: variable length, CRC on, auto-clear on bad CRC, CCITT type
    writeRegister(REG_PACKETCONFIG1, 0x90);

    // Packet config 2: io-homecontrol mode ON + PowerFrame
    // IoHomeOn changes CRC to include length byte and adjusts sync word size interpretation
    // PowerFrame prevents false preamble re-detection during TX ramp-down
    writeRegister(REG_PACKETCONFIG2, RF_PACKETCONFIG2_DATAMODE_PACKET |
                                         RF_PACKETCONFIG2_IOHOME_ON |
                                         RF_PACKETCONFIG2_IOHOME_POWERFRAME);

    // Max payload length: 255 (avoid blocking PayloadReady, per nicolas5000)
    writeRegister(REG_PAYLOADLENGTH, 0xFF);

}

void RadioSX1276::logConfigDump()
{
    if (!mInitialized)
        return;

    const uint8_t lOpMode = readRegister(REG_OPMODE);
    const uint8_t lPacketConfig1 = readRegister(REG_PACKETCONFIG1);
    const uint8_t lPacketConfig2 = readRegister(REG_PACKETCONFIG2);
    const uint8_t lSyncConfig = readRegister(REG_SYNCCONFIG);
    const uint8_t lSyncValue1 = readRegister(REG_SYNCVALUE1);
    const uint8_t lSyncValue2 = readRegister(REG_SYNCVALUE2);
    const uint8_t lSyncValue3 = readRegister(REG_SYNCVALUE3);
    const uint8_t lDioMapping1 = readRegister(REG_DIOMAPPING1);
    const uint8_t lDioMapping2 = readRegister(REG_DIOMAPPING2);
    const uint16_t lBitRate = (static_cast<uint16_t>(readRegister(REG_BITRATEMSB)) << 8) |
                              readRegister(REG_BITRATELSB);
    const uint16_t lFdev = (static_cast<uint16_t>(readRegister(REG_FDEVMSB)) << 8) |
                           readRegister(REG_FDEVLSB);
    const uint8_t lRxBw = readRegister(REG_RXBW);
    logInfoP("SX1276 tuning: afcBw=%02X preamble=%02X%02X detector=%02X afcFei=%02X rxConfig=%02X shaping=%02X",
             readRegister(REG_AFCBW),readRegister(REG_PREAMBLEMSB),readRegister(REG_PREAMBLELSB),
             readRegister(REG_PREAMBLEDETECT),readRegister(REG_AFCFEI),readRegister(REG_RXCONFIG),readRegister(REG_PARAMP));

    logInfoP("SX1276 cfg: op=0x%02X pc1=0x%02X pc2=0x%02X sync=%02X/%02X/%02X/%02X dio=%02X/%02X br=%04X fdev=%04X rxBw=%02X freq=%lu",
             lOpMode,
             lPacketConfig1,
             lPacketConfig2,
             lSyncConfig,
             lSyncValue1,
             lSyncValue2,
             lSyncValue3,
             lDioMapping1,
             lDioMapping2,
             lBitRate,
             lFdev,
             lRxBw,
             static_cast<unsigned long>(mCurrentFreq));
}

RadioError RadioSX1276::setReceiveBandwidths(uint32_t rxHz, uint32_t afcHz)
{
    if (!mInitialized) return RadioError::NotInitialized;
    if (mState == RadioState::Transmitting) return RadioError::Busy;
    uint8_t rx, afc;
    if (!radioSX1276Bandwidth(rxHz,rx) || !radioSX1276Bandwidth(afcHz,afc)) return RadioError::InvalidParam;
    const bool wasReceiving = mState == RadioState::Receiving;
    standby();
    writeRegister(REG_RXBW,rx); writeRegister(REG_AFCBW,afc);
    const bool verified = readRegister(REG_RXBW)==rx && readRegister(REG_AFCBW)==afc;
    if (wasReceiving) startReceive();
    logConfigDump();
    if(verified){mRequestedRxHz=rxHz;mRequestedAfcHz=afcHz;}
    return verified ? RadioError::None : RadioError::HardwareError;
}

RadioError RadioSX1276::setFrequency(uint32_t iFreqHz)
{
    if (!mInitialized)
        return RadioError::NotInitialized;

    if (mState==RadioState::Transmitting) return RadioError::Busy;
    const bool changed = iFreqHz != mCurrentFreq;
    const bool restart = changed && (readRegister(REG_OPMODE) & 0x07) == RF_OPMODE_RX;
    if (changed) {
        mSyncRssiValid = false;
#if defined(IOHC_SX1276_SOFTWARE_PHY)
        clearSoftwareReceive();
#endif
    }
    // Frf = Fstep * FrfReg, Fstep = FXOSC / 2^19 = 32000000 / 524288 ≈ 61.035 Hz
    uint32_t lFrf = (uint32_t)((double)iFreqHz / 61.03515625);
    writeRegister(REG_FRFMSB, (lFrf >> 16) & 0xFF);
    writeRegister(REG_FRFMID, (lFrf >> 8) & 0xFF);
    writeRegister(REG_FRFLSB, lFrf & 0xFF);
    mCurrentFreq = iFreqHz;
    if (restart) {
        // FRF-only RX retunes retain old AFC/AGC and PreambleDetect. Re-arm once.
        writeRegister(REG_RXCONFIG, readRegister(REG_RXCONFIG) | 0x20);++mRxRetuneRestarts;
        mPreambleEdgeValid=false;mSyncEdgeValid=false;
    }

    return RadioError::None;
}

RadioError RadioSX1276::setOutputPower(uint8_t iPower)
{
    if (!mInitialized)
        return RadioError::NotInitialized;
    if (iPower < 2 || iPower > 20)
        return RadioError::InvalidParam;

    // PA_BOOST pin: Pout = 17 - (15 - OutputPower) = OutputPower + 2
    uint8_t lPaConfig = 0x80; // PA_BOOST selected
    if (iPower <= 17)
    {
        lPaConfig |= (iPower - 2);
    }
    else
    {
        // +20 dBm mode: enable via PADAC register
        lPaConfig |= 15;
        writeRegister(REG_PADAC, 0x87); // enable +20 dBm
    }

    writeRegister(REG_PACONFIG, lPaConfig);
    mRequestedPower=iPower;
    return RadioError::None;
}

RadioError RadioSX1276::setPreambleLength(uint16_t iPreambleBytes)
{
    if (!mInitialized)
        return RadioError::NotInitialized;

#if defined(IOHC_SX1276_SOFTWARE_PHY)
    if (!mEms2Mode) {
        const uint32_t rawBytes = ioHomeSx1276RawPreamble(iPreambleBytes);
        if (rawBytes > UINT16_MAX) return RadioError::InvalidParam;
        iPreambleBytes = rawBytes;
    }
#endif
    writeRegister(REG_PREAMBLEMSB, (iPreambleBytes >> 8) & 0xFF);
    writeRegister(REG_PREAMBLELSB, iPreambleBytes & 0xFF);
    return RadioError::None;
}

RadioError RadioSX1276::startTransmit(const uint8_t *iData, uint8_t iLen)
{
    if (iLen == 0 || iLen > kMaxSx1276PayloadLen || iData == nullptr)
        return RadioError::InvalidParam;
    if (!mInitialized)
        return RadioError::NotInitialized;
    if (mState == RadioState::Transmitting)
        return RadioError::Busy;

    // Enter standby to load FIFO
    setMode(RF_OPMODE_STANDBY);

    // Clear the FIFO before loading the TX frame. RX and TX share the same FIFO,
    // and during active pairing the peer transmits almost continuously, so an
    // unread (or partially received) RX frame can still occupy the FIFO when we
    // start transmitting. In io-homecontrol mode the radio interprets the first
    // FIFO byte as the length, so stale RX bytes prepended to our payload corrupt
    // the on-air length and PacketSent never asserts (observed as txStart>txDone
    // and a TX timeout). Writing the FifoOverrun flag resets the FIFO and its
    // pointers on the SX127x.
    writeRegister(REG_IRQFLAGS2, RF_IRQFLAGS2_FIFOOVERRUN);

#if defined(IOHC_SX1276_SOFTWARE_PHY)
    clearSoftwareReceive();
    if (!mEms2Mode) {
        uint8_t raw[SX1262_IOHOME_MAX_ENCODED_FRAME_LEN]{};
        const auto length = sx1262EncodeIoHomeFrame(iData, iLen, raw, sizeof(raw));
        if (!length) return RadioError::InvalidParam;
        writeRegister(REG_PAYLOADLENGTH, length);
        writeFifo(raw, length);
    } else
#endif
    {
        writeRegister(REG_PAYLOADLENGTH, 0xFF);
        writeFifo(iData, iLen);
    }

    // Start TX
    mDio0Fired = false; // clear stale interrupt before TX
#if IOHC_SX1276_TIMING
    if (mTiming.enabled && mTiming.capture!=IoHomeRadioTiming::Capture::Frozen) {
#ifdef ESP32
    portENTER_CRITICAL(&mTimingMux);
#endif
    const uint8_t commandOffset=iLen>1 && (iData[1]&3)==3 ? 10 : 8;
    mTiming.beginTx(mTxStartCount+1,mCurrentFreq,timingClock(),iLen>commandOffset ? iData[commandOffset] : 0xFF);
#ifdef ESP32
    portEXIT_CRITICAL(&mTimingMux);
#endif
    }
#endif
    setMode(RF_OPMODE_TX);
    mState = RadioState::Transmitting;
    mTxStartCount++;
    timingEvent(IoHomeTimingEvent::TxStart);
    mLastTxSetStatus = mLastOpStatusAfter;
    mLastTxIrqImmediate = readIrqStatus();
    mLastIrqStatus = mLastTxIrqImmediate;

    return RadioError::None;
}

RadioError RadioSX1276::startReceive()
{
    if (!mInitialized)
        return RadioError::NotInitialized;

    timingEvent(IoHomeTimingEvent::RxSetupBegin);
    // A same-channel idle hold renewal needs fresh preamble evidence too.
    if(mState==RadioState::Receiving)
        writeRegister(REG_RXCONFIG,readRegister(REG_RXCONFIG)|0x20);
#if defined(IOHC_SX1276_SOFTWARE_PHY)
    clearSoftwareReceive();
    writeRegister(REG_PAYLOADLENGTH, mEms2Mode ? 0xFF : SX1262_IOHOME_RX_FIXED_LEN);
#else
    writeRegister(REG_PAYLOADLENGTH, 0xFF);
#endif

    mPreambleEdgeValid=false;mSyncEdgeValid=false;
    mDio0Fired = false; // clear stale interrupt before RX
    timingEvent(IoHomeTimingEvent::RxRegistersDone);
    setMode(RF_OPMODE_RX);
    if ((mLastOpStatusAfter & 0x8F) != RF_OPMODE_RX)
    {
        mState = RadioState::Idle;
        return RadioError::HardwareError;
    }
    timingEvent(IoHomeTimingEvent::RxModeWritten);
    mState = RadioState::Receiving;
    mRxStartCount++;
    mLastIrqStatus = readIrqStatus();
    timingEvent(IoHomeTimingEvent::RxReturn);

    return RadioError::None;
}

bool RadioSX1276::isTxDone()
{
    if (mState != RadioState::Transmitting) return false;
#if IOHC_SX1276_TIMING
    const uint32_t entry=mTiming.enabled && mTiming.capture==IoHomeRadioTiming::Capture::Active ? timingClock() : 0;
    timingAt(IoHomeTimingEvent::FirstTxPoll,entry);
#endif
    const uint16_t irq=readIrqStatus();
#if IOHC_SX1276_TIMING
    const uint32_t readDone=mTiming.enabled && mTiming.capture==IoHomeRadioTiming::Capture::Active ? timingClock() : 0;
#endif
    mLastIrqStatus=irq;
    if (!mDio0Fired && !(irq & RF_IRQFLAGS2_PACKETSENT)) return false;
#if IOHC_SX1276_TIMING
    timingAt(IoHomeTimingEvent::CompletionPollEntry,entry);
    timingAt(IoHomeTimingEvent::IrqRead,readDone);
    if (!mTiming.firstEdge && (irq & RF_IRQFLAGS2_PACKETSENT))
        timingAt(IoHomeTimingEvent::TxDonePolled,readDone);
#endif
    mDio0Fired=false;
    timingEvent(IoHomeTimingEvent::StandbyBegin);
    setMode(RF_OPMODE_STANDBY);
    timingEvent(IoHomeTimingEvent::StandbyEnd);
    mState=RadioState::Idle;
    ++mTxDoneCount;
    timingEvent(IoHomeTimingEvent::CompletionReturn);
    return true;
}

bool RadioSX1276::isPacketAvailable()
{
    if (mState != RadioState::Receiving)
        return false;

    const uint16_t lIrqStatus = readIrqStatus();
#if defined(IOHC_SX1276_SOFTWARE_PHY)
    if (!mEms2Mode) return pollSoftwareReceive(lIrqStatus);
#endif
    const bool lDio0Fired = mDio0Fired;
    const bool lPayloadReady = (lIrqStatus & RF_IRQFLAGS2_PAYLOADREADY) != 0;

    // RegRssiValue is live. Capture it only while the synchronized frame is
    // still on air, and discard any latch from a reception the chip dropped.
    if (!lPayloadReady && !lDio0Fired)
    {
        const bool sync = lIrqStatus & (uint16_t(RF_IRQFLAGS1_SYNCADDRESSMATCH) << 8);
        if (!sync || (lIrqStatus & RF_IRQFLAGS2_FIFOOVERRUN))
            mSyncRssiValid = false;
        else if (!mSyncRssiValid)
        {
            mSyncRssiRaw = readRegister(REG_RSSIVALUE);
            mSyncRssiValid = true;
        }
    }

    // The working reference polls PayloadReady in addition to DIO state.
    // This keeps RX reliable if the ESP32 ISR is missed, DIO0 was already
    // high before polling, or DIO0 wiring/mapping is marginal.
    if (lDio0Fired || lPayloadReady)
    {
        if (lPayloadReady && !lDio0Fired)
            mRxPayloadReadyPollCount++;

        mDio0Fired = false;
        mLastIrqStatus = lIrqStatus;
        return true;
    }

    if ((lIrqStatus & RF_IRQFLAGS2_FIFOOVERRUN) != 0)
    {
        if ((mLastIrqStatus & RF_IRQFLAGS2_FIFOOVERRUN) == 0)
            mRxFifoOverrunCount++;
        mLastIrqStatus = lIrqStatus;
        // SX1276 FSK IRQ flags are cleared by writing a 1 to the flag bit.
        writeRegister(REG_IRQFLAGS2, RF_IRQFLAGS2_FIFOOVERRUN);
    }

    return false;
}

#if defined(IOHC_SX1276_SOFTWARE_PHY)
void RadioSX1276::clearSoftwareReceive()
{
    mSoftwareRawLength = mSoftwareFrameLength = 0;
    mSoftwareSync = false;
    writeRegister(REG_IRQFLAGS2, RF_IRQFLAGS2_FIFOOVERRUN);
}

uint32_t RadioSX1276::softwareReceiveClock() const
{
#ifdef TEST_NATIVE
    return mNativeTimingClock ? mNativeTimingClock() : 0;
#elif defined(ESP32)
    return micros();
#else
    return 0;
#endif
}

bool RadioSX1276::pollSoftwareReceive(uint16_t irq)
{
    if (mSoftwareFrameLength) return true;
    const bool complete = irq & RF_IRQFLAGS2_PAYLOADREADY;
    const bool sync = irq & (uint16_t(RF_IRQFLAGS1_SYNCADDRESSMATCH) << 8U);
    if ((irq & RF_IRQFLAGS2_FIFOOVERRUN) || (!complete && !sync)) {
        if (irq & RF_IRQFLAGS2_FIFOOVERRUN) ++mRxFifoOverrunCount;
        if (mSoftwareSync || (irq & RF_IRQFLAGS2_FIFOOVERRUN)) clearSoftwareReceive();
        mSyncRssiValid = false;
        return false;
    }
    const auto now = softwareReceiveClock();
    if (!mSoftwareSync) {
        mSoftwareSync = true;
        mSoftwareSyncUs = now;
        mSoftwareNextReadUs = now + 3100U;
        mSyncRssiRaw = readRegister(REG_RSSIVALUE);
        mSyncRssiValid = true;
    }
    if (!complete && int32_t(now - mSoftwareNextReadUs) < 0) return false;

    const size_t remaining = SX1262_IOHOME_RX_FIXED_LEN - mSoftwareRawLength;
    mSoftwareRawLength += readFifo(mSoftwareRaw + mSoftwareRawLength, remaining);
    size_t frameLength = 0;
    if (sx1262FindIoHomeFrame(mSoftwareRaw, mSoftwareRawLength, mSoftwareFrame, sizeof(mSoftwareFrame), frameLength)) {
        mSoftwareFrameLength = frameLength;
        mLastIrqStatus = irq;
        return true;
    }
    if (complete || mSoftwareRawLength >= SX1262_IOHOME_RX_FIXED_LEN || uint32_t(now - mSoftwareSyncUs) >= 16000U) {
        ++mRxCrcFailCount;
        startReceive();
    } else {
        const auto announced = sx1262PeekIoHomeFrameLength(mSoftwareRaw, mSoftwareRawLength);
        const uint32_t nominalEnd = sx1262IoHomeRawBytesForFrame(announced) * 210U;
        const uint32_t elapsed = now - mSoftwareSyncUs;
        mSoftwareNextReadUs = now + (nominalEnd > elapsed + 750U ? nominalEnd - elapsed : 750U);
    }
    return false;
}
#endif

bool RadioSX1276::isPreambleDetected() const
{
    if(mState!=RadioState::Receiving)return false;
#ifdef ESP32
    if (mDio4Pin != PIN_NOT_CONNECTED) return digitalRead(mDio4Pin);
#endif
    return (const_cast<RadioSX1276 *>(this)->readRegister(REG_IRQFLAGS1) & RF_IRQFLAGS1_PREAMBLEDETECT) != 0;
}

bool RadioSX1276::isSyncDetected() const
{
    return mState==RadioState::Receiving &&
        (const_cast<RadioSX1276 *>(this)->readRegister(REG_IRQFLAGS1) & RF_IRQFLAGS1_SYNCADDRESSMATCH) != 0;
}

uint8_t RadioSX1276::readPacket(uint8_t *oBuffer, uint8_t iMaxLen)
{
    timingEvent(IoHomeTimingEvent::PacketRead);
    if (!mInitialized)
        return 0;

    const uint16_t lIrqStatus = readIrqStatus();
    mLastRxIrqStatus = lIrqStatus;
    mLastIrqStatus = lIrqStatus;

    mLastReceiveEvidence = {};
    auto &e = mLastReceiveEvidence;
#ifdef ESP32
    e.readTimestampUs = micros();
    e.timestampValid = true;
#endif
    e.preambleTimestampValid=mCaptureEdges&&mPreambleEdgeValid;e.syncTimestampValid=mCaptureEdges&&mSyncEdgeValid;
    e.preambleTimestampUs=e.preambleTimestampValid?mPreambleEdgeUs:0;e.syncTimestampUs=e.syncTimestampValid?mSyncEdgeUs:0;
    e.activityTimestampSource=(e.preambleTimestampValid||e.syncTimestampValid)?1:0;
    e.frequencyHz = mCurrentFreq;
    e.irq = lIrqStatus;
    e.hardwareCrcChecked = (readRegister(REG_PACKETCONFIG1) & 0x10) != 0 &&
                           (lIrqStatus & RF_IRQFLAGS2_PAYLOADREADY) != 0;
    e.hardwareCrcValid = e.hardwareCrcChecked && (lIrqStatus & RF_IRQFLAGS2_CRCOK) != 0;
    e.hardwareCrcEnabled = (readRegister(REG_PACKETCONFIG1) & 0x10) != 0;
    e.controllerProtocolByteContract = true;
    e.fifoOverrun = (lIrqStatus & RF_IRQFLAGS2_FIFOOVERRUN) != 0;
    e.afcRaw = static_cast<int16_t>((readRegister(REG_AFCMSB) << 8) | readRegister(REG_AFCLSB));
    e.feiRaw = static_cast<int16_t>((readRegister(REG_FEIMSB) << 8) | readRegister(REG_FEILSB));
    e.frequencyErrorRegistersPresent = true; // register snapshot, not a calibrated measurement
    // A fast packet can finish before the first sync poll.
    const uint8_t rssiRaw = mSyncRssiValid ? mSyncRssiRaw : readRegister(REG_RSSIVALUE);
    mLastRssi = -(rssiRaw / 2);

#if defined(IOHC_SX1276_SOFTWARE_PHY)
    if (!mEms2Mode) {
        const auto length = mSoftwareFrameLength;
        e.softwareCrcChecked = length != 0;
        e.softwareCrcValid = length != 0;
        e.hardwareCrcChecked = e.hardwareCrcValid = e.hardwareCrcEnabled = false;
        e.truncated = length > iMaxLen || !oBuffer;
        e.rssiDbm = mLastRssi;
        e.length = mLastRxLen = length;
        if (length && !e.truncated) std::memcpy(oBuffer, mSoftwareFrame, length);
        startReceive();
        return e.admissible() ? length : 0;
    }
#endif
    if (e.hardwareCrcChecked && !e.hardwareCrcValid)
    {
        mRxCrcFailCount++;
        timingEvent(IoHomeTimingEvent::CrcError);
    }

    // Read packet from FIFO (with IoHomeOn=1, read until FIFO empty).
    uint8_t lLen = readFifo(oBuffer, iMaxLen);
    e.rssiDbm = mLastRssi;
    e.length = lLen;
    e.truncated = (readRegister(REG_IRQFLAGS2) & RF_IRQFLAGS2_FIFOEMPTY) == 0;
    // Drain a bounded hardware FIFO after a short caller buffer; never pass
    // a prefix to the protocol parser as a complete frame.
    if (e.truncated) {
        for (uint8_t n = 0; n < 64 && !(readRegister(REG_IRQFLAGS2) & RF_IRQFLAGS2_FIFOEMPTY); ++n)
            (void)readRegister(REG_FIFO);
    }
    mLastRxLen = lLen;
    if (lLen == 0)
        mRxFifoEmptyCount++;

    if ((lIrqStatus & RF_IRQFLAGS2_FIFOOVERRUN) != 0)
    {
        mRxFifoOverrunCount++;
        // SX1276 FSK IRQ flags are cleared by writing a 1 to the flag bit.
        writeRegister(REG_IRQFLAGS2, RF_IRQFLAGS2_FIFOOVERRUN);
    }

    // Restart RX
    startReceive();

    return e.admissible() ? lLen : 0;
}

int16_t RadioSX1276::lastRssi() const
{
    return mLastRssi;
}

bool RadioSX1276::currentRssi(int16_t &oRssi)
{
    oRssi = 0;
    if (!mInitialized || mState != RadioState::Receiving)
        return false;

    oRssi = -(readRegister(REG_RSSIVALUE) / 2);
    return true;
}

void RadioSX1276::sleep()
{
    setMode(RF_OPMODE_SLEEP);
    mState = RadioState::Sleep;
}

void RadioSX1276::standby()
{
    const bool interrupted = mInitialized && mState == RadioState::Transmitting && !mEms2Mode;
    // The radio is always configured for HF on these channels. POR returns
    // RegOpMode to LF standby. Inspect it before standby overwrites the flag.
    const bool reset = interrupted &&
                       (readRegister(REG_OPMODE) & 0x8F) == (RF_OPMODE_LOWFREQUENCYMODE_ON | RF_OPMODE_STANDBY);
    setMode(RF_OPMODE_STANDBY);
    mState = RadioState::Idle;
    if (reset)
        restoreStandardConfiguration();
    if (interrupted)
    {
        writeRegister(REG_IRQFLAGS2, RF_IRQFLAGS2_FIFOOVERRUN);
        setPreambleLength(defaultResponsePreamble());
    }
}

RadioState RadioSX1276::state() const
{
    return mState;
}

bool RadioSX1276::isInitialized() const
{
    return mInitialized;
}

bool RadioSX1276::restoreStandardConfiguration()
{
    const uint32_t frequency = mCurrentFreq ? mCurrentFreq : IOHC_FREQ_2;
    const uint32_t rxHz = mRequestedRxHz, afcHz = mRequestedAfcHz;
    const uint8_t power = mRequestedPower;
    mInitialized = readRegister(REG_VERSION) == 0x12;
    if (!mInitialized)
        return false;
    calibrate();
    mInitialized = configure() == RadioError::None &&
                   setFrequency(frequency) == RadioError::None &&
                   setReceiveBandwidths(rxHz, afcHz) == RadioError::None &&
                   setOutputPower(power) == RadioError::None;
    return mInitialized;
}

bool RadioSX1276::superviseIdleReceive(uint32_t nowMs)
{
    if(mState==RadioState::Transmitting||mState==RadioState::Sleep||mEms2Mode||uint32_t(nowMs-mHealthCheckedMs)<mSupervisionIntervalMs)return false;
    if(isPreambleDetected()||isSyncDetected())return false;
    mHealthCheckedMs=nowMs;
    uint8_t rx=0,afc=0;radioSX1276Bandwidth(mRequestedRxHz,rx);radioSX1276Bandwidth(mRequestedAfcHz,afc);
    mRecoveryReason=!mInitialized?RecoveryReason::Uninitialized:
        readRegister(REG_VERSION)!=0x12?RecoveryReason::Version:
        (readRegister(REG_OPMODE)&0x8F)!=RF_OPMODE_RX?RecoveryReason::ReceiveMode:
        (readRegister(REG_RXBW)!=rx||readRegister(REG_AFCBW)!=afc)?RecoveryReason::Bandwidth:RecoveryReason::None;
    if(mRecoveryReason==RecoveryReason::None)return false;
    if(mWatchdogTriggers!=0xFFFFFFFF)++mWatchdogTriggers;
    if(mRecoveryAttempts>=3)return false;
    ++mRecoveryAttempts;
    // Driver-only reset. Protocol identity, keys and counters are not touched.
    resetChip();
    mState = RadioState::Idle;
    if(!restoreStandardConfiguration())return false;
    if(startReceive()!=RadioError::None)return false;
    ++mRecoverySuccesses;return true;
}

uint32_t RadioSX1276::txStartCount() const
{
    return mTxStartCount;
}

uint32_t RadioSX1276::txDoneCount() const
{
    return mTxDoneCount;
}

uint32_t RadioSX1276::rxStartCount() const
{
    return mRxStartCount;
}

uint32_t RadioSX1276::irqCount() const
{
    return mIrqCount;
}

uint32_t RadioSX1276::rxPayloadReadyPollCount() const
{
    return mRxPayloadReadyPollCount;
}

uint32_t RadioSX1276::rxFifoOverrunCount() const
{
    return mRxFifoOverrunCount;
}

uint32_t RadioSX1276::rxFifoEmptyCount() const
{
    return mRxFifoEmptyCount;
}

uint32_t RadioSX1276::rxCrcFailCount() const
{
    return mRxCrcFailCount;
}

uint8_t RadioSX1276::lastRxLen() const
{
    return mLastRxLen;
}

uint16_t RadioSX1276::lastRxIrqStatus() const
{
    return mLastRxIrqStatus;
}

uint16_t RadioSX1276::lastIrqStatus() const
{
    return mLastIrqStatus;
}

uint8_t RadioSX1276::lastOpStatusBefore() const
{
    return mLastOpStatusBefore;
}

uint8_t RadioSX1276::lastOpStatusAfter() const
{
    return mLastOpStatusAfter;
}

uint8_t RadioSX1276::lastTxSetStatus() const
{
    return mLastTxSetStatus;
}

uint16_t RadioSX1276::lastTxIrqImmediate() const
{
    return mLastTxIrqImmediate;
}

void RadioSX1276::configureEms2Mode()
{
    setMode(RF_OPMODE_STANDBY);

    // Remember the normal io-homecontrol channel before switching protocols.
    // If the radio has not been tuned yet, fall back to CH2, the normal default channel.
    if (mCurrentFreq != 0 && mCurrentFreq != IOHC_EMS2_FREQ)
        mPreviousStandardFrequency = mCurrentFreq;
    else if (mPreviousStandardFrequency == 0)
        mPreviousStandardFrequency = IOHC_FREQ_2;

    configurePacketFraming(false);
    mEms2Mode = true;
    // EMS2 uses 2-byte sync word {0x2D, 0xD4}
    writeRegister(REG_SYNCCONFIG, 0x51); // AutoRestart=WaitPLL_Off, Sync on, 2 bytes
    writeRegister(REG_SYNCVALUE1, IOHC_EMS2_SYNC_WORD[0]);
    writeRegister(REG_SYNCVALUE2, IOHC_EMS2_SYNC_WORD[1]);

    // EMS2 uses 868.95 MHz
    setFrequency(IOHC_EMS2_FREQ);

    mEms2Mode = true;
}

void RadioSX1276::configureStandardMode()
{
    setMode(RF_OPMODE_STANDBY);

    mEms2Mode = false;
    configurePacketFraming(softwarePhyEnabled());

    // Restore reference-compatible DIO mapping after any diagnostic/EMS2 mode.
    writeRegister(REG_DIOMAPPING1,mCaptureEdges&&mDio2Pin!=PIN_NOT_CONNECTED?0x3D:kDioMapping1IohcReference);
    writeRegister(REG_DIOMAPPING2, kDioMapping2IohcReference);

    // Restore the standard io-homecontrol channel that was active before EMS2.
    // Never keep the EMS2/sentinel frequency here; CH2 is the safe default.
    const uint32_t lRestoreFreq = (mPreviousStandardFrequency != 0 &&
                                   mPreviousStandardFrequency != IOHC_EMS2_FREQ)
                                      ? mPreviousStandardFrequency
                                      : IOHC_FREQ_2;
    setFrequency(lRestoreFreq);

    mEms2Mode = false;
}

RadioError RadioSX1276::sendEms2Wake()
{
    if (!mInitialized)
        return RadioError::NotInitialized;

    // Set frequency deviation to 0 (unmodulated carrier)
    writeRegister(REG_FDEVMSB, 0x00);
    writeRegister(REG_FDEVLSB, 0x00);

    // Remember the standard channel before transmitting the EMS2 wake carrier.
    if (mCurrentFreq != 0 && mCurrentFreq != IOHC_EMS2_FREQ)
        mPreviousStandardFrequency = mCurrentFreq;
    else if (mPreviousStandardFrequency == 0)
        mPreviousStandardFrequency = IOHC_FREQ_2;

    // Set EMS2 frequency
    setFrequency(IOHC_EMS2_FREQ);

    // Transmit unmodulated carrier for IOHC_EMS2_WAKE_DURATION_MS
    setMode(RF_OPMODE_TX);
    mState = RadioState::Transmitting;

#ifdef ESP32
    delay(IOHC_EMS2_WAKE_DURATION_MS);
#endif

    // Stop TX
    setMode(RF_OPMODE_STANDBY);
    mState = RadioState::Idle;

    // Restore frequency deviation: 19200 Hz
    uint16_t lFdev = 314;
    writeRegister(REG_FDEVMSB, (lFdev >> 8) & 0xFF);
    writeRegister(REG_FDEVLSB, lFdev & 0xFF);

    // Leave the radio on the standard io-homecontrol channel after EMS2 wake.
    // This avoids a hidden CH1/EMS2-frequency dependency before the next normal TX/RX.
    const uint32_t lRestoreFreq = (mPreviousStandardFrequency != 0 &&
                                   mPreviousStandardFrequency != IOHC_EMS2_FREQ)
                                      ? mPreviousStandardFrequency
                                      : IOHC_FREQ_2;
    const RadioError lRestoreErr = setFrequency(lRestoreFreq);
    if (lRestoreErr != RadioError::None)
        return lRestoreErr;

    return RadioError::None;
}

// --- SPI register access ---

uint8_t RadioSX1276::readRegister(uint8_t iAddr)
{
#ifdef TEST_NATIVE
    return mNativeRead?mNativeRead(mNativeContext,iAddr):0;
#elif defined(ESP32)
    uint8_t lVal;
    digitalWrite(mCsPin, LOW);
    SPI.transfer(iAddr & SPI_READ_MASK);
    lVal = SPI.transfer(0x00);
    digitalWrite(mCsPin, HIGH);
    return lVal;
#else
    return 0;
#endif
}

void RadioSX1276::writeRegister(uint8_t iAddr, uint8_t iVal)
{
#ifdef TEST_NATIVE
    if(mNativeWrite)mNativeWrite(mNativeContext,iAddr,iVal);
#elif defined(ESP32)
    digitalWrite(mCsPin, LOW);
    SPI.transfer(iAddr | SPI_WRITE_MASK);
    SPI.transfer(iVal);
    digitalWrite(mCsPin, HIGH);
#endif
}

uint8_t RadioSX1276::debugReadRegister(uint8_t iAddr)
{
#ifdef ESP32
    return readRegister(iAddr);
#else
    return 0;
#endif
}

void RadioSX1276::debugWriteRegister(uint8_t iAddr, uint8_t iVal)
{
#ifdef ESP32
    writeRegister(iAddr, iVal);
#endif
}

uint16_t RadioSX1276::debugReadDeviceErrors()
{
    return synthesizeDeviceErrors(readIrqStatus());
}

void RadioSX1276::writeFifo(const uint8_t *iData, uint8_t iLen)
{
    if (iLen == 0 || iData == nullptr)
        return;

    // With IoHomeOn=1, the radio handles the length byte internally.
    // Write raw payload data to FIFO (per nicolas5000).
#ifdef TEST_NATIVE
    for(uint8_t i=0;i<iLen;i++)writeRegister(REG_FIFO,iData[i]);
#elif defined(ESP32)
    digitalWrite(mCsPin, LOW);
    SPI.transfer(REG_FIFO | SPI_WRITE_MASK);
    for (uint8_t i = 0; i < iLen; i++)
        SPI.transfer(iData[i]);
    digitalWrite(mCsPin, HIGH);
#endif
}

uint8_t RadioSX1276::readFifo(uint8_t *oData, uint8_t iMaxLen)
{
    if (iMaxLen == 0 || oData == nullptr)
        return 0;

    // With IoHomeOn=1, read bytes until FIFO is empty (per nicolas5000).
    // The radio strips the length byte; we get raw payload.
#if defined(ESP32) || defined(TEST_NATIVE)
    uint8_t lLen = 0;
    while (!(readRegister(REG_IRQFLAGS2) & RF_IRQFLAGS2_FIFOEMPTY))
    {
        if (lLen >= iMaxLen)
            break;
        oData[lLen++] = readRegister(REG_FIFO);
    }
    return lLen;
#else
    return 0;
#endif
}

uint16_t RadioSX1276::readIrqStatus()
{
    const uint8_t lIrq1 = readRegister(REG_IRQFLAGS1);
    const uint8_t lIrq2 = readRegister(REG_IRQFLAGS2);
    return (static_cast<uint16_t>(lIrq1) << 8) | lIrq2;
}

uint16_t RadioSX1276::synthesizeDeviceErrors(uint16_t iIrqStatus) const
{
    uint16_t lErrors = 0;
    if ((iIrqStatus & (static_cast<uint16_t>(RF_IRQFLAGS1_TIMEOUT) << 8)) != 0)
        lErrors |= static_cast<uint16_t>(RF_IRQFLAGS1_TIMEOUT) << 8;
    if ((iIrqStatus & RF_IRQFLAGS2_FIFOOVERRUN) != 0)
        lErrors |= RF_IRQFLAGS2_FIFOOVERRUN;
    if ((iIrqStatus & RF_IRQFLAGS2_PAYLOADREADY) != 0 &&
        (iIrqStatus & RF_IRQFLAGS2_CRCOK) == 0)
        lErrors |= 0x0004;
    return lErrors;
}

void RadioSX1276::setMode(uint8_t iMode)
{
    mSyncRssiValid = false;
    uint8_t lOpMode = readRegister(REG_OPMODE);
    mLastOpStatusBefore = lOpMode;

    // Keep modulation/settings bits, but always force HF FSK for io-homecontrol.
    // The previous implementation preserved bit 3 (LowFrequencyModeOn). With that
    // bit set, a TX request could read back as 0x09 (standby + LF) instead of TX.
    lOpMode &= ~RF_OPMODE_LONGRANGEMODE_LORA;
    lOpMode &= ~RF_OPMODE_LOWFREQUENCYMODE_ON;
    lOpMode = (lOpMode & 0xF8) | (iMode & 0x07);

    writeRegister(REG_OPMODE, lOpMode);
    mLastOpStatusAfter = readRegister(REG_OPMODE);
}

void RadioSX1276::calibrate()
{
    // Calibration sequence per nicolas5000:
    // 1. Save PA config and set to RFO/off (safety during calibration)
    uint8_t lSavedPaConfig = readRegister(REG_PACONFIG);
    writeRegister(REG_PACONFIG, 0x00); // PA off during calibration

    // 2. RC oscillator calibration
    writeRegister(REG_OSC, 0x08); // trigger RC calibration

    // 3. Image calibration at current frequency (LF band from reset default)
    uint8_t lReg = readRegister(REG_IMAGECAL);
    writeRegister(REG_IMAGECAL, lReg | 0x40); // Start ImageCal
#ifdef ESP32
    unsigned long lStart = millis();
    while ((readRegister(REG_IMAGECAL) & 0x20) && (millis() - lStart < 100))
        delay(1);
#endif

    // 4. Set frequency to 868 MHz (HF band) and calibrate again.
    // Force LowFrequencyModeOn=0 before the HF image calibration.
    setFrequency(868000000UL);
    uint8_t lOpMode = readRegister(REG_OPMODE);
    lOpMode &= ~RF_OPMODE_LOWFREQUENCYMODE_ON;
    lOpMode &= ~RF_OPMODE_LONGRANGEMODE_LORA;
    writeRegister(REG_OPMODE, lOpMode);
    lReg = readRegister(REG_IMAGECAL);
    writeRegister(REG_IMAGECAL, lReg | 0x40); // Start ImageCal for HF
#ifdef ESP32
    lStart = millis();
    while ((readRegister(REG_IMAGECAL) & 0x20) && (millis() - lStart < 100))
        delay(1);
#endif

    // 5. Restore PA config
    writeRegister(REG_PACONFIG, lSavedPaConfig);
}
