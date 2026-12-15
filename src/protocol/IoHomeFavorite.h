#pragma once
#include "IoHomeFrame.h"
#include <cstring>
namespace IoHomeFavorite {
constexpr uint16_t Empty = 0xD100;
inline bool command(IoHomeCommand c){return c==IoHomeCommand::SetStoredPosition||c==IoHomeCommand::Private2;}
enum class Status:uint8_t {Unknown,StoreQueued,ReadNeeded,ReadQueued,ObservedUnauthenticated,Verified,Rejected,Failed,VerifiedEmpty};
struct State {uint32_t node=0,revision=0,ticket=0;uint8_t key[16]{};uint16_t observed=0,requested=0;bool writing=false,allowEmpty=false,clearing=false;Status status=Status::Unknown;bool valid=false;};
inline bool build(IoHomeFrame &f,bool store,uint8_t percent,uint8_t acei,bool clear=false) {
    if(percent>100||(clear&&!store))return false;
    if(store){f.commandId=IoHomeCommand::SetStoredPosition;const uint16_t raw=clear?Empty:uint16_t(percent)*512;
        const uint8_t data[]={1,acei,0xD8,0,uint8_t(raw>>8),uint8_t(raw),0,0};std::memcpy(f.data,data,8);f.dataLen=8;}
    else{f.commandId=IoHomeCommand::Private2;const uint8_t data[]={0xD8,0,0,0};std::memcpy(f.data,data,4);f.dataLen=4;}
    return true;
}
struct DiagnosticReply {
    uint8_t code = 0, state = 0, fpi1 = 0, fpi2 = 0;
    uint16_t mainRaw = 0, fpRaw[8]{};
};
inline bool decodeDiagnostic(const IoHomeFrame &frame, DiagnosticReply &out) {
    if (frame.commandId != IoHomeCommand::Private2Response || frame.dataLen < 5 ||
        frame.dataLen > sizeof(frame.data) || !(frame.ctrlByte0 & IOHC_CTRL0_END) ||
        (frame.ctrlByte0 & (IOHC_CTRL0_START | IOHC_CTRL0_MODE_1W))) return false;
    DiagnosticReply reply;
    reply.code = frame.data[0] >> 3;
    reply.state = frame.data[0] & 7U;
    reply.mainRaw = uint16_t(frame.data[1]) << 8 | frame.data[2];
    reply.fpi1 = frame.data[3];
    size_t cursor = 4;
    const size_t secondBitmap = frame.dataLen - 1U;
    for (uint8_t index = 0; index < 8; ++index) {
        if (!(reply.fpi1 & (0x80U >> index))) continue;
        if (cursor + 2U > secondBitmap) return false;
        reply.fpRaw[index] = uint16_t(frame.data[cursor]) << 8 | frame.data[cursor + 1U];
        cursor += 2U;
    }
    if (cursor != secondBitmap) return false;
    reply.fpi2 = frame.data[cursor];
    out = reply;
    return true;
}
inline bool decode(const IoHomeFrame &f,uint16_t &raw,bool allowEmpty=false) {
    if(f.commandId!=IoHomeCommand::Private2Response||f.dataLen!=5||ioHomeDecodeErrorResponse(f.data[0]).code!=0||f.data[3]||f.data[4])return false;
    raw=uint16_t(f.data[1])<<8|f.data[2];return raw<=0xC800||(allowEmpty&&raw==Empty);
}
}
