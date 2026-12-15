#pragma once
#include "IoHomeObjectTransfer.h"
// Offline transport preparation only. No writable schema has been qualified.
// The RF queue must continue to reject these prepared operations.
class IoHomeObjectWriteSession {
public:
 static constexpr bool rfWriteQualified=false;
 // Explicit empty production allowlist. Transport knowledge cannot authorize a schema.
 static constexpr bool allowed(uint8_t provider,uint16_t object){
  (void)provider;(void)object;return false;
 }
 bool prepare(uint32_t peer,const uint8_t *key,uint32_t revision,uint32_t token,uint8_t provider,uint16_t object,uint16_t offset,const uint8_t *payload,uint16_t size,uint32_t now,uint32_t budget){
  return begin(peer,key,revision,token,provider,object,offset,payload,size,now,budget,false);
 }
 // The whole override word belongs to all zones. Even this offline
 // preparation needs evidence of a single zone and a known current word.
 bool prepareNaiaOverride(uint32_t peer,const uint8_t *key,uint32_t revision,uint32_t token,
                          uint8_t zones,uint32_t zoningReadMs,uint16_t mask,uint32_t maskReadMs,
                          bool enabled,uint32_t now,uint32_t budget){
  if(zones!=1||mask>1||mask==uint16_t(enabled) ||
     uint32_t(now-zoningReadMs)>5000U||uint32_t(now-maskReadMs)>5000U)return false;
  const uint8_t bytes[]={0,uint8_t(enabled)};
  return begin(peer,key,revision,token,0x0C,0x1001,0x02DD,bytes,sizeof(bytes),now,budget,true);
 }
 bool bound(uint32_t peer,const uint8_t *key,uint32_t revision){const bool same=key&&peer==mPeer&&revision==mRevision&&!std::memcmp(key,mKey,16);if(!same)mTransfer.fail(true);return same;}
 bool openingReply(uint32_t peer,const uint8_t *key,uint32_t revision,uint32_t token,const uint8_t *data,uint8_t size){
  return bound(peer,key,revision)&&mTransfer.acceptOpening(peer,token,0x49,data,size);
 }
 bool nextMode1(){
  if(mTransfer.stage()!=IoHomeObjectTransfer::Stage::Ready)return false;
  const uint16_t remaining=mTransfer.negotiated()-mTransfer.transferred();const uint8_t bytes=remaining>18?18:remaining;
  mWord=(remaining+17)/18;return mTransfer.next(mWord,mPayload+mTransfer.transferred(),bytes);
 }
 bool chunkReply(uint32_t peer,const uint8_t *key,uint32_t revision,uint32_t token,const uint8_t *data,uint8_t size){
  if(!bound(peer,key,revision)||!data||size!=3)return false;
  const uint16_t word=uint16_t(data[1])<<8|data[2];if(word&&word!=mWord)return false;
  return mTransfer.acceptChunk(peer,token,data,size);
 }
 void tick(uint32_t now){mTransfer.tick(now);}
 bool cancel(uint32_t token){return mTransfer.cancel(token);}
 const IoHomeObjectTransfer &transport()const{return mTransfer;}
private:
 bool begin(uint32_t peer,const uint8_t *key,uint32_t revision,uint32_t token,uint8_t provider,uint16_t object,
            uint16_t offset,const uint8_t *payload,uint16_t size,uint32_t now,uint32_t budget,bool fixedHandle){
  if(!key||!payload||!size||size>IoHomeObjectTransfer::Capacity||!revision||mTransfer.active())return false;
  if(!mTransfer.begin(IoHomeObjectTransfer::Direction::Write,peer,token,provider,object,offset,size,now,budget,
                      fixedHandle?1:0,0,fixedHandle))return false;
  mPeer=peer;mRevision=revision;std::memcpy(mKey,key,16);std::memcpy(mPayload,payload,size);return true;
 }
 IoHomeObjectTransfer mTransfer;uint32_t mPeer=0,mRevision=0;uint16_t mWord=0;uint8_t mKey[16]{},mPayload[IoHomeObjectTransfer::Capacity]{};
};
