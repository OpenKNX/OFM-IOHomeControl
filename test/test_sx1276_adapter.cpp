#include "radio/RadioSX1276.h"
#include "protocol/IoHomeFrame.h"
#include "radio/sx1276Regs-Fsk.h"
#include <cassert>
#include <deque>
#include <vector>
#include <cstdio>
struct Bus {
 uint8_t registers[128]{};std::deque<uint8_t> rx;std::vector<uint8_t> tx;
 static uint8_t read(void *p,uint8_t a){auto &b=*static_cast<Bus*>(p);if(a==REG_FIFO){assert(!b.rx.empty());auto v=b.rx.front();b.rx.pop_front();return v;}if(a==REG_IRQFLAGS2)return (b.registers[a]&~RF_IRQFLAGS2_FIFOEMPTY)|(b.rx.empty()?RF_IRQFLAGS2_FIFOEMPTY:0);return b.registers[a];}
 static void write(void *p,uint8_t a,uint8_t v){auto &b=*static_cast<Bus*>(p);if(a==REG_FIFO)b.tx.push_back(v);else if(a==REG_IRQFLAGS2&&(v&RF_IRQFLAGS2_FIFOOVERRUN)){b.rx.clear();b.tx.clear();b.registers[a]&=~RF_IRQFLAGS2_FIFOOVERRUN;}else b.registers[a]=v;}
};
#if defined(IOHC_SX1276_SOFTWARE_PHY)
#include "radio/SX1262IoHomePhy.h"
#include "radio/IoHomeAirtime.h"
#include <cstring>

static uint32_t clockUs = 0;
int main()
{
    Bus bus;
    bus.registers[REG_VERSION] = 0x12;
    RadioSX1276 radio;
    radio.setNativeTransport(&bus, Bus::read, Bus::write);
    radio.setNativeTimingClock([] { return clockUs; });
    radio.init(1, 2, 3, 4);
    assert(radio.isInitialized() && radio.softwarePhyEnabled());
    assert(bus.registers[REG_PACKETCONFIG1] == 0 && bus.registers[REG_PACKETCONFIG2] == 0x40);
    assert(bus.registers[REG_SYNCVALUE1] == 0x57 && bus.registers[REG_SYNCVALUE3] == 0x99);
    assert(radio.setPreambleLength(13) == RadioError::None);
    assert(bus.registers[REG_PREAMBLELSB] == 17);
    assert(ioHomeAirtime(15, 13, IoHomeTxPhy::Sx1276SoftwareUart).preambleBits == 136);
    const uint8_t frame[] = {0x0E,0,0xC0,0xFF,0xEE,0xB1,0xC2,0xD3,0x3C,0xAA,0xEC,0x2F,0x34,0x51,0x77};
    uint8_t raw[64]{}, decoded[64]{};
    const auto length = sx1262EncodeIoHomeFrame(frame, sizeof(frame), raw, sizeof(raw));
    assert(radio.startTransmit(frame, sizeof(frame)) == RadioError::None);
    assert(bus.tx == std::vector<uint8_t>(raw, raw + length));
    assert(bus.registers[REG_PAYLOADLENGTH] == length);
    bus.registers[REG_IRQFLAGS2] = RF_IRQFLAGS2_PACKETSENT;
    assert(radio.isTxDone());
    assert(radio.startReceive() == RadioError::None);
    assert(bus.registers[REG_PAYLOADLENGTH] == SX1262_IOHOME_RX_FIXED_LEN);
    bus.registers[REG_IRQFLAGS2] = 0;
    bus.registers[REG_IRQFLAGS1] = RF_IRQFLAGS1_SYNCADDRESSMATCH;
    bus.rx.assign(raw, raw + 11);
    clockUs = UINT32_MAX - 900U;
    assert(!radio.isPacketAvailable() && bus.rx.size() == 11);
    clockUs += 3100;
    assert(!radio.isPacketAvailable() && bus.rx.empty());
    bus.rx.assign(raw + 11, raw + length);
    clockUs += 3000;
    assert(radio.isPacketAvailable());
    assert(radio.readPacket(decoded, sizeof(decoded)) == sizeof(frame));
    assert(std::memcmp(decoded, frame, sizeof(frame)) == 0);
    assert(radio.lastReceiveEvidence().transportCrcValid() &&
           !radio.lastReceiveEvidence().hardwareCrcEnabled);
    bus.rx.assign(raw, raw + 10);
    bus.registers[REG_IRQFLAGS2] = RF_IRQFLAGS2_PAYLOADREADY;
    assert(!radio.isPacketAvailable());
    assert(bus.rx.empty());
    bus.rx.assign(raw, raw + length);
    bus.rx[18] ^= 0x01; // First CRC cell data bit.
    assert(!radio.isPacketAvailable());
    bus.rx.assign(raw, raw + length);
    assert(radio.isPacketAvailable() && radio.readPacket(decoded, 8) == 0);
    assert(radio.lastReceiveEvidence().truncated);
    std::puts("SX1276 fixed framing, paced RX, CRC, wrap and truncation passed");
}
#else
int main(){
 Bus b;b.registers[REG_VERSION]=0x12;RadioSX1276 radio;radio.setNativeTransport(&b,Bus::read,Bus::write);radio.init(1,2,3,4);assert(radio.isInitialized());
 assert(b.registers[REG_DIOMAPPING1]==0x39&&b.registers[REG_DIOMAPPING2]==0xF1);
 assert(radio.setReceiveBandwidths(50000,83333)==RadioError::None&&b.registers[REG_RXBW]==0x0B&&b.registers[REG_AFCBW]==0x12);
 assert(radio.setReceiveBandwidths(12345,83333)==RadioError::InvalidParam);
 radio.setPreambleLength(12);assert(b.registers[REG_PREAMBLELSB]==12);
 uint8_t frame[]={0x0A,0x12,0x34};b.rx={9,8,7};assert(radio.startTransmit(frame,3)==RadioError::None);assert(b.rx.empty()&&b.tx==std::vector<uint8_t>(frame,frame+3));
 assert(radio.setReceiveBandwidths(50000,83333)==RadioError::Busy);b.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PACKETSENT;assert(radio.isTxDone()&&radio.txDoneCount()==1);
 radio.startReceive();b.rx={1,2,3};b.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PAYLOADREADY|RF_IRQFLAGS2_CRCOK;assert(radio.isPacketAvailable());uint8_t out[8]{};assert(radio.readPacket(out,8)==3&&out[0]==1&&out[2]==3&&radio.lastReceiveEvidence().admissible());
 b.rx={1,2,3};b.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PAYLOADREADY|RF_IRQFLAGS2_CRCOK;assert(radio.readPacket(out,2)==0&&b.rx.empty()&&radio.lastReceiveEvidence().truncated);
 b.rx={1,2};b.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PAYLOADREADY;assert(radio.readPacket(out,8)==0&&!radio.lastReceiveEvidence().hardwareCrcValid);
 assert(!radio.superviseIdleReceive(5000));
 radio.setFrequency(IOHC_FREQ_1);const uint8_t frf[]={b.registers[REG_FRFMSB],b.registers[REG_FRFMID],b.registers[REG_FRFLSB]};
 b.registers[REG_OPMODE]=1;assert(radio.superviseIdleReceive(10000)&&radio.recoveryAttempts()==1&&radio.state()==RadioState::Receiving);
 assert(radio.recoveryReason()==RadioSX1276::RecoveryReason::ReceiveMode&&radio.recoverySuccesses()==1&&radio.watchdogTriggers()==1);
 assert(b.registers[REG_RXBW]==0x0B&&b.registers[REG_AFCBW]==0x12);
 assert(b.registers[REG_FRFMSB]==frf[0]&&b.registers[REG_FRFMID]==frf[1]&&b.registers[REG_FRFLSB]==frf[2]);
 assert(radio.setSupervisionIntervalMs(3000)&&!radio.setSupervisionIntervalMs(4000));assert(radio.setSupervisionIntervalMs(5000));
 b.registers[REG_IRQFLAGS1]=RF_IRQFLAGS1_PREAMBLEDETECT;assert(radio.isPreambleDetected()&&!radio.isSyncDetected());
 b.registers[REG_IRQFLAGS1]|=RF_IRQFLAGS1_SYNCADDRESSMATCH;assert(radio.isSyncDetected());
 b.registers[REG_IRQFLAGS1]=0;
 // Synthetic register model: only a changed frequency in RX restarts the chain.
 b.registers[REG_RXCONFIG]=0x9E;radio.setFrequency(IOHC_FREQ_3);
 assert(b.registers[REG_RXCONFIG]==0xBE&&radio.rxRetuneRestarts()>0);
 b.registers[REG_RXCONFIG]=0x9E;radio.setFrequency(IOHC_FREQ_3);assert(b.registers[REG_RXCONFIG]==0x9E);
 radio.standby();radio.setFrequency(IOHC_FREQ_2);assert(b.registers[REG_RXCONFIG]==0x9E);
 radio.startReceive();
 radio.sleep();assert(!radio.superviseIdleReceive(15000)&&radio.recoveryAttempts()==1);radio.startReceive();
 b.registers[REG_VERSION]=0;assert(!radio.superviseIdleReceive(15000));assert(!radio.superviseIdleReceive(20000)&&radio.recoveryExhausted());assert(!radio.superviseIdleReceive(25000)&&radio.recoveryAttempts()==3);
 Bus edges;edges.registers[REG_VERSION]=0x12;RadioSX1276 captured;captured.setNativeTransport(&edges,Bus::read,Bus::write);captured.init(1,2,3,4,5,true);assert(edges.registers[REG_DIOMAPPING1]==0x3D);captured.startReceive();captured.nativeReceiveEdge(false,0xFFFFFFF0);captured.nativeReceiveEdge(true,10);edges.rx={1};edges.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PAYLOADREADY|RF_IRQFLAGS2_CRCOK;assert(captured.readPacket(out,8)==1);assert(captured.lastReceiveEvidence().preambleTimestampValid&&captured.lastReceiveEvidence().syncTimestampValid&&captured.lastReceiveEvidence().preambleTimestampUs==0xFFFFFFF0);
 edges.rx={2};assert(captured.readPacket(out,8)==1&&!captured.lastReceiveEvidence().syncTimestampValid);
 // Sync-level and live RSSI are independent. A retune, dropped sync,
 // or RX restart must discard the old level before a fast next packet.
 auto sampleSync = [&] {
  edges.registers[REG_IRQFLAGS1]=RF_IRQFLAGS1_SYNCADDRESSMATCH;
  edges.registers[REG_IRQFLAGS2]=0;
  edges.registers[REG_RSSIVALUE]=84;
  assert(!captured.isPacketAvailable());
 };
 auto finishPacket = [&](int expected) {
  edges.registers[REG_RSSIVALUE]=168;
  edges.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PAYLOADREADY|RF_IRQFLAGS2_CRCOK;
  edges.rx={1};
  int16_t live=0;
  assert(captured.currentRssi(live)&&live==-84);
  assert(captured.isPacketAvailable()&&captured.readPacket(out,8)==1);
  assert(captured.lastReceiveEvidence().rssiDbm==expected);
 };
 sampleSync();finishPacket(-42);
 finishPacket(-84);
 sampleSync();assert(captured.setFrequency(IOHC_FREQ_1)==RadioError::None);finishPacket(-84);
 sampleSync();captured.startReceive();finishPacket(-84);
 sampleSync();edges.registers[REG_IRQFLAGS1]=0;
 assert(!captured.isPacketAvailable());finishPacket(-84);
 // Register model of a power-on reset mid-TX. Restore the configured
 // channel/bandwidth/power and packet engine, then receive without another TX.
 const auto txCount=captured.txStartCount();
 assert(captured.setReceiveBandwidths(50000,83333)==RadioError::None);
 assert(captured.setOutputPower(17)==RadioError::None);
 assert(captured.setFrequency(IOHC_FREQ_3)==RadioError::None);
 const uint8_t tuned[]={edges.registers[REG_FRFMSB],edges.registers[REG_FRFMID],edges.registers[REG_FRFLSB]};
 assert(captured.startTransmit(frame,sizeof(frame))==RadioError::None);
 edges.registers[REG_OPMODE]=0x09;
 edges.registers[REG_RXBW]=edges.registers[REG_AFCBW]=0;
 edges.registers[REG_PACKETCONFIG2]=0;
 edges.registers[REG_IRQFLAGS1]=0;
 edges.registers[REG_IRQFLAGS2]=0;
 assert(!captured.isTxDone());
 captured.standby();
 assert(captured.startReceive()==RadioError::None);
 assert(edges.registers[REG_OPMODE]==5&&edges.registers[REG_PREAMBLELSB]==captured.defaultResponsePreamble());
 assert(edges.registers[REG_PACKETCONFIG2]&RF_PACKETCONFIG2_IOHOME_ON);
 assert(edges.registers[REG_RXBW]==0x0B&&edges.registers[REG_AFCBW]==0x12&&edges.registers[REG_PACONFIG]==0x8F);
 assert(edges.registers[REG_FRFMSB]==tuned[0]&&edges.registers[REG_FRFMID]==tuned[1]&&edges.registers[REG_FRFLSB]==tuned[2]);
 assert(captured.txStartCount()==txCount+1&&captured.txDoneCount()==0);
 // A late PACKETSENT edge after timeout/recovery is not a completion in RX.
 edges.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PACKETSENT;
 assert(!captured.isTxDone()&&captured.txDoneCount()==0&&captured.state()==RadioState::Receiving);
 finishPacket(-84);
 Bus missing;RadioSX1276 absent;absent.setNativeTransport(&missing,Bus::read,Bus::write);absent.init(1,2,3);assert(!absent.isInitialized());
 // Synthetic adapter envelope for the Nina public protocol bytes. SX1276
 // hardware CRCOK is simulated here; actual RF CRC is tested by SX1262 PHY.
 Bus opcodes;opcodes.registers[REG_VERSION]=0x12;RadioSX1276 opcodeRadio;
 opcodeRadio.setNativeTransport(&opcodes,Bus::read,Bus::write);opcodeRadio.init(1,2,3,4);
 for(uint8_t command:{0x2E,0x2F,0x37,0x38}) {
  opcodeRadio.startReceive();uint8_t protocol[]={0x49,0x30,0xC6,0x4C,0x3B,0xA9,0x94,0xE2,command,2};
  opcodes.rx.assign(protocol,protocol+sizeof(protocol));opcodes.registers[REG_IRQFLAGS2]=RF_IRQFLAGS2_PAYLOADREADY|RF_IRQFLAGS2_CRCOK;
  uint8_t decoded[32]{};assert(opcodeRadio.readPacket(decoded,sizeof(decoded))==sizeof(protocol));
  assert(std::vector<uint8_t>(decoded,decoded+sizeof(protocol))==std::vector<uint8_t>(protocol,protocol+sizeof(protocol)));
 }
 puts("SX1276 actual adapter register/FIFO scenarios passed (SPI electrical timing unqualified)");
}

#endif
