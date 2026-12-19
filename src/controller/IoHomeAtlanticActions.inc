// Typed actions reuse the bounded existing register job; no universal 0C61 endpoint.
bool IoHomeController::qualifiedHeatingName(IoHomecontrolChannel *ch,IoHomeAdelis::HeatingModel model)const {
    if(!ch||ch->selectedHeatingModel()!=model)return false;
    for(auto *p=mHeatingNames.get();p;p=p->next.get())if(p->channel==channelIndexFor(ch))
        return p->model==model&&p->gateway==mOwnNodeId&&!std::memcmp(p->systemKey,mSystemKey,16)&&
            sampleIdentityMatches(p->channel,p->node,p->key,p->revision)&&uint32_t(millis()-p->receivedMs)<300000U;
    return false;
}
void IoHomeController::recordHeatingModelName(IoHomecontrolChannel *ch,const uint8_t *data,uint8_t length,uint32_t rx) {
    if(!ch||!IoHomeAdelis::identity(ch->getProtocolIdentity(),ch->getNodeId()))return;
    HeatingNameProof *p=mHeatingNames.get();while(p&&p->channel!=channelIndexFor(ch))p=p->next.get();
    if(!p){std::unique_ptr<HeatingNameProof> entry(new(std::nothrow) HeatingNameProof);if(!entry)return;
        entry->next=std::move(mHeatingNames);mHeatingNames=std::move(entry);p=mHeatingNames.get();}
    p->channel=channelIndexFor(ch);p->node=ch->getNodeId();p->gateway=mOwnNodeId;p->revision=ch->productContextRevision();p->receivedMs=rx;
    std::memcpy(p->key,ch->getEncryptionKey(),16);std::memcpy(p->systemKey,mSystemKey,16);p->model=IoHomeAdelis::HeatingModel::Unknown;
    for(auto model:{IoHomeAdelis::HeatingModel::Agilia,IoHomeAdelis::HeatingModel::Adelis})if(IoHomeAdelis::modelName(model,data,length))p->model=model;
}

bool IoHomeController::startAdelisObservationRead(IoHomecontrolChannel *channel) {
    if(!channel||channel->selectedHeatingModel()!=IoHomeAdelis::HeatingModel::Adelis||
       !startAtlanticRegisterRead(channel,1,0x19,1,IoHomeAtlanticRead::Model::Raw))return false;
    // One explicit job, no new periodic poll. The first authenticated name read
    // must match before any other register is requested.
    auto &job=*mRegisterRead;job.model=IoHomeAtlanticRead::Model::AdelisClassic;
    constexpr uint16_t registers[]={0x119,0x115,0x136,0x126,0x103,0x138,0x13E,0x13A,0x137};
    job.count=sizeof(registers)/sizeof(registers[0]);
    for(uint8_t i=0;i<job.count;++i)job.samples[i].reg=registers[i];
    return true;
}
bool IoHomeController::startAdelisAction(IoHomecontrolChannel *ch,uint16_t reg,uint8_t value) {
    uint8_t payload[6];if(!ch||ch->selectedHeatingModel()!=IoHomeAdelis::HeatingModel::Adelis||!IoHomeAdelis::write(reg,value,payload))return false;
    if(!startAtlanticRegisterRead(ch,1,0x19,1,IoHomeAtlanticRead::Model::Raw))return false;
    auto &s=*mRegisterRead;s.action=IoHomeAtlanticRead::Action::AdelisWrite;s.model=IoHomeAtlanticRead::Model::AdelisClassic;
    s.count=3;s.writeIndex=1;s.desired=value;s.samples[1].reg=s.samples[2].reg=reg;return true;
}
bool IoHomeController::startRadiatorTarget(IoHomecontrolChannel *channel, IoHomeAtlanticRead::Model model,
                                           uint16_t tenths, bool persistent)
{
    using namespace IoHomeAtlanticRead;
    if (!channel || !radiatorName(model) || tenths < 70 || tenths > 280 ||
        !IoHomeAdelis::identity(channel->getProtocolIdentity(), channel->getNodeId()) ||
        !startAtlanticRegisterRead(channel, 1, 0x19, 1, Model::Raw)) return false;
    auto &job = *mRegisterRead;
    job.model = model;
    job.action = Action::RadiatorTarget;
    job.targetRaw = tenths;
    const uint16_t target = persistent ? 0x0103 : 0x011D;
    // The authenticated model register has a distinct length. Interleave it
    // between numeric reads so an immediate previous-value echo fails shape.
    const uint16_t registers[] = {0x0119, 0x011D, 0x0119, 0x012A, 0x0119, 0x0103,
                                  0x0100, target, 0x0119, target};
    job.count = sizeof(registers) / sizeof(registers[0]);
    job.writeIndex = 7;
    for (uint8_t step = 0; step < job.count; ++step) job.samples[step].reg = registers[step];
    return true;
}

bool IoHomeController::requestAllureStatus(IoHomecontrolChannel *channel)
{
    using namespace IoHomeAtlanticRead;
    if (!startAtlanticRegisterRead(channel, 1, 0x49, 1, Model::Allure)) return false;
    auto &job = *mRegisterRead;
    constexpr uint16_t registers[] = {0x0119, 0x0149, 0x0150, 0x0151, 0x010F};
    job.count = sizeof(registers) / sizeof(registers[0]);
    for (uint8_t step = 0; step < job.count; ++step) job.samples[step].reg = registers[step];
    return true;
}

bool IoHomeController::startAllureForecast(IoHomecontrolChannel *channel, int icon, int minimum, int maximum)
{
    using namespace IoHomeAtlanticRead;
    uint8_t forecast[3]{};
    if (!allureForecast(icon, minimum, maximum, forecast) ||
        !startAtlanticRegisterRead(channel, 1, 0x49, 1, Model::Allure)) return false;
    auto &job = *mRegisterRead;
    job.action = Action::AllureForecast;
    std::memcpy(job.forecast, forecast, sizeof(forecast));
    constexpr uint16_t registers[] = {0x0119, 0x0149, 0x0149, 0x0150, 0x0150, 0x0151, 0x0151};
    job.count = sizeof(registers) / sizeof(registers[0]);
    job.writeSteps = (1U << 1) | (1U << 3) | (1U << 5);
    for (uint8_t step = 0; step < job.count; ++step) job.samples[step].reg = registers[step];
    return true;
}

bool IoHomeController::startAdelisMixedRun(IoHomecontrolChannel *channel, uint8_t preset, uint8_t minutes, bool start)
{
    using namespace IoHomeAtlanticRead;
    IoHomeAdelis::RunRegisters run{};
    if (!channel || channel->selectedHeatingModel() != IoHomeAdelis::HeatingModel::AdelisMixed ||
        !IoHomeAdelis::mixedRunRegisters(preset, run) || !minutes || minutes > run.maximum ||
        !startAtlanticRegisterRead(channel, 1, 0x19, 1, Model::Raw)) return false;
    auto &job = *mRegisterRead;
    job.model = Model::AdelisMixed;
    job.action = Action::AdelisMixedRun;
    job.desired = minutes;
    job.targetRaw = preset;
    constexpr uint16_t temporary = 0x013E;
    const uint16_t registers[] = {0x0119, run.limit, temporary, temporary, temporary, run.remaining, run.remaining, run.remaining};
    job.count = sizeof(registers) / sizeof(registers[0]);
    job.writeSteps = (1U << 6) | (start ? 1U << 3 : 0U);
    for (uint8_t step = 0; step < job.count; ++step) job.samples[step].reg = registers[step];
    return true;
}

bool IoHomeController::stopAdelisMixedRun(IoHomecontrolChannel *channel)
{
    using namespace IoHomeAtlanticRead;
    if (!channel || channel->selectedHeatingModel() != IoHomeAdelis::HeatingModel::AdelisMixed ||
        !startAtlanticRegisterJob(channel, 1, 0x19, 1, Model::Raw, true)) return false;
    auto &job = *mRegisterRead;
    job.model = Model::AdelisMixed;
    job.action = Action::AdelisMixedStop;
    job.count = 3;
    job.writeIndex = 1;
    job.samples[1].reg = job.samples[2].reg = 0x013E;
    return true;
}

bool IoHomeController::startDhwMode(IoHomecontrolChannel *ch,uint8_t mode) {
    if(!ch||mode>2||!IoHomeDhwCodec::identity(ch->getProtocolIdentity(),ch->getNodeId())||!startAtlanticRegisterRead(ch,0,6,1,IoHomeAtlanticRead::Model::Calypso))return false;
    auto &s=*mRegisterRead;s.action=IoHomeAtlanticRead::Action::DhwMode;s.count=4;s.writeIndex=1;s.desired=mode;
    s.samples[1].reg=s.samples[2].reg=6;s.samples[3].reg=0xFFFF;return true;
}
bool IoHomeController::startDhwTarget(IoHomecontrolChannel *ch,float celsius) {
    uint16_t target=0;if(!ch||!IoHomeDhwCodec::encodeConfirmedTarget(celsius,200,true,target)||
       !IoHomeDhwCodec::identity(ch->getProtocolIdentity(),ch->getNodeId())||!startAtlanticRegisterRead(ch,0,8,1,IoHomeAtlanticRead::Model::Calypso))return false;
    auto &s=*mRegisterRead;s.action=IoHomeAtlanticRead::Action::DhwTarget;s.count=5;s.writeIndex=2;s.targetRaw=target;
    s.samples[1].reg=6;s.samples[2].reg=0xFFFF;s.samples[3].reg=6;s.samples[4].reg=0xFFFF;return true;
}
bool IoHomeController::startMalicioTarget(IoHomecontrolChannel *channel, uint8_t celsius)
{
    using namespace IoHomeAtlanticRead;
    if ((celsius != 50 && celsius != 60) ||
        !startAtlanticRegisterRead(channel, 0, 0x42, 1, Model::Malicio)) return false;
    auto &job = *mRegisterRead;
    job.action = Action::MalicioTarget;
    job.desired = celsius;
    job.writeIndex = 4;
    constexpr uint16_t registers[] = {0x0040, 0x0042, 0x0006, 0x0053, 0x0048, 0x0048, 0x0049};
    job.count = sizeof(registers) / sizeof(registers[0]);
    for (uint8_t i = 0; i < job.count; ++i) job.samples[i].reg = registers[i];
    return true;
}
bool IoHomeController::startMalicioClock(IoHomecontrolChannel *channel, const IoHomeMalicioClock::CivilTime &time)
{
    using namespace IoHomeAtlanticRead;
    if (!IoHomeMalicioClock::valid(time) || !startAtlanticRegisterRead(channel, 0, 0x0F, 1, Model::Malicio)) return false;
    auto &job = *mRegisterRead;
    job.action = Action::MalicioClock;
    job.clock = time;
    job.writeIndex = 1;
    return true;
}
bool IoHomeController::startMalicioAbsence(IoHomecontrolChannel *channel, const IoHomeMalicioClock::CivilTime &start,
                                           const IoHomeMalicioClock::CivilTime &end,
                                           const IoHomeMalicioClock::CivilTime &now)
{
    using namespace IoHomeAtlanticRead;
    if (!IoHomeMalicioClock::validWindow(start, end, now) ||
        !startAtlanticRegisterRead(channel, 0, 0x53, 1, Model::Malicio)) return false;
    auto &job = *mRegisterRead;
    job.action = Action::MalicioAbsence;
    job.absenceStart = start;
    job.absenceEnd = end;
    job.clock = now;
    constexpr uint16_t registers[] = {0x40, 0x53, 0x0F, 0x62, 0x62, 0x63, 0x63, 0x53, 0x53};
    job.count = sizeof(registers) / sizeof(registers[0]);
    job.writeSteps = (1U << 2) | (1U << 3) | (1U << 5) | (1U << 7);
    for (uint8_t step = 0; step < job.count; ++step) job.samples[step].reg = registers[step];
    return true;
}

bool IoHomeController::cancelMalicioAbsence(IoHomecontrolChannel *channel)
{
    using namespace IoHomeAtlanticRead;
    if (!startAtlanticRegisterJob(channel, 0, 0x53, 1, Model::Malicio, true)) return false;
    auto &job = *mRegisterRead;
    job.action = Action::MalicioCancelAbsence;
    job.writeIndex = 1;
    job.count = 3;
    job.samples[2].reg = 0x53;
    return true;
}
bool IoHomeController::requestMalicioAbsenceStatus(IoHomecontrolChannel *channel)
{
    using namespace IoHomeAtlanticRead;
    if (!startAtlanticRegisterRead(channel, 0, 0x53, 1, Model::Malicio)) return false;
    auto &job = *mRegisterRead;
    job.action = Action::MalicioAbsenceStatus;
    job.count = 4;
    job.samples[2].reg = 0x62;
    job.samples[3].reg = 0x63;
    return true;
}
IoHomeMalicioClock::CivilTime IoHomeController::malicioLocalTime() const
{
#ifdef TEST_NATIVE
    return mTestMalicioLocalTime;
#else
    if (!openknx.time.isValid() || openknx.time.isInaccurate()) return {};
    const auto time = openknx.time.getLocalTime();
    return {time.year, time.month, time.day, time.hour, time.minute, time.second};
#endif
}

bool IoHomeController::configureMalicioClockSync(IoHomecontrolChannel *channel, bool enabled)
{
    const uint8_t index = channelIndexFor(channel);
    if (!channel || index >= 16) return false;
    if (!enabled) {
        if (mMalicioClockSync) {
            auto &sync = mMalicioClockSync[index];
            if (sync.token) cancelAtlanticRegisterRead(sync.token);
            sync = {};
        }
        return true;
    }
    if (!channel->isPaired() || channel->is1W() || !channel->productContextRevision() ||
        !IoHomeDhwCodec::identity(channel->getProtocolIdentity(), channel->getNodeId())) return false;
    if (!mMalicioClockSync) mMalicioClockSync.reset(new(std::nothrow) ApplianceClockSync[16]{});
    if (!mMalicioClockSync) return false;
    auto &sync = mMalicioClockSync[index];
    if (sync.enabled) return sampleIdentityMatches(index, sync.node, sync.key, sync.revision) &&
        sync.gateway == mOwnNodeId && !std::memcmp(mSystemKey, sync.systemKey, sizeof(sync.systemKey));
    sync = {};
    sync.enabled = true;
    sync.node = channel->getNodeId();
    sync.revision = channel->productContextRevision();
    sync.gateway = mOwnNodeId;
    sync.dueMs = millis();
    std::memcpy(sync.key, channel->getEncryptionKey(), sizeof(sync.key));
    std::memcpy(sync.systemKey, mSystemKey, sizeof(sync.systemKey));
    return true;
}

void IoHomeController::serviceMalicioClocks()
{
    if (!mMalicioClockSync || !mModule) return;
    const uint32_t now = millis();
    for (uint8_t index = 0; index < 16; ++index)
    {
        auto &sync = mMalicioClockSync[index];
        if (!sync.enabled) continue;
        if (sync.gateway != mOwnNodeId || std::memcmp(mSystemKey, sync.systemKey, sizeof(sync.systemKey)) ||
            !sampleIdentityMatches(index, sync.node, sync.key, sync.revision)) { sync = {}; continue; }
        if (sync.token) {
            const auto &job = atlanticRegisterRead();
            if (job.token == sync.token && job.active) continue;
            if (job.token == sync.token && job.samples[0].result == IoHomeAtlanticRead::Result::Value &&
                !IoHomeAtlanticRead::exactModelName(job.samples[0], 0x0040, "MALICIO")) { sync = {}; continue; }
            const auto proof = job.token == sync.token ? job.clockAck : IoHomeMalicioClock::Ack::None;
            sync.dueMs = now + IoHomeMalicioClock::nextSyncDelay(proof, sync.misses);
            sync.token = 0;
        }
        if (int32_t(now - sync.dueMs) < 0 || !idleForManagedOperation() || backgroundPollPauseRemaining()) continue;
        const auto time = malicioLocalTime();
        if (IoHomeMalicioClock::valid(time) && startMalicioClock(mModule->getChannel(index), time)) {
            sync.token = atlanticRegisterRead().token;
            return;
        }
        sync.dueMs = now + 5000;
    }
}

bool IoHomeController::configureAllureClockSync(IoHomecontrolChannel *channel, bool enabled)
{
    const uint8_t index = channelIndexFor(channel);
    if (!channel || index >= 16) return false;
    if (!enabled) {
        if (mAllureClockSync) {
            auto &sync = mAllureClockSync[index];
            if (sync.token) cancelAtlanticRegisterRead(sync.token);
            sync.token = 0;
            sync.enabled = false;
        }
        return true;
    }
    const auto node = channel->getNodeId();
    if (!channel->isPaired() || channel->is1W() || !channel->productContextRevision() ||
        !IoHomeAdelis::identity(channel->getProtocolIdentity(), node)) return false;
    if (!mAllureClockSync) mAllureClockSync.reset(new(std::nothrow) ApplianceClockSync[16]{});
    if (!mAllureClockSync) return false;
    auto &sync = mAllureClockSync[index];
    if (sync.gateway != mOwnNodeId || std::memcmp(mSystemKey, sync.systemKey, sizeof(sync.systemKey)) ||
        !sampleIdentityMatches(index, sync.node, sync.key, sync.revision)) {
        sync = {};
        sync.node = node;
        sync.revision = channel->productContextRevision();
        sync.gateway = mOwnNodeId;
        sync.dueMs = millis();
        std::memcpy(sync.key, channel->getEncryptionKey(), sizeof(sync.key));
        std::memcpy(sync.systemKey, mSystemKey, sizeof(sync.systemKey));
    }
    if (sync.misses >= 3) return false;
    sync.enabled = true;
    return true;
}

void IoHomeController::serviceAllureClocks()
{
    using namespace IoHomeAtlanticRead;
    if (!mAllureClockSync || !mModule) return;
    const uint32_t now = millis();
    for (uint8_t index = 0; index < 16; ++index) {
        auto &sync = mAllureClockSync[index];
        if (!sync.enabled) continue;
        if (sync.gateway != mOwnNodeId || std::memcmp(mSystemKey, sync.systemKey, sizeof(sync.systemKey)) ||
            !sampleIdentityMatches(index, sync.node, sync.key, sync.revision)) { sync = {}; continue; }
        if (sync.token) {
            const auto &job = atlanticRegisterRead();
            if (job.token == sync.token && job.active) continue;
            if (job.token == sync.token && job.samples[0].result == Result::Value) {
                if (!exactModelName(job.samples[0], 0x0119, "ALLURE 3 G")) { sync.enabled = false; continue; }
                if (job.clockInSync) sync.misses = 0;
            }
            sync.token = 0;
        }
        if (sync.misses >= 3) { sync.enabled = false; continue; }
        if (int32_t(now - sync.dueMs) < 0 || !idleForManagedOperation() || backgroundPollPauseRemaining()) continue;
        std::time_t epoch = 0;
        if (!IoHomeMalicioClock::localEpoch(malicioLocalTime(), epoch)) {
            sync.dueMs = now + 60000U;
            continue;
        }
        if (!startAtlanticRegisterRead(mModule->getChannel(index), 1, 0x49, 1, Model::Allure)) continue;
        auto &job = *mRegisterRead;
        job.action = Action::AllureClock;
        job.count = 4;
        job.writeIndex = 2;
        job.samples[1].reg = job.samples[2].reg = job.samples[3].reg = 0x010F;
        sync.token = job.token;
        sync.dueMs = now + 3600000U;
        return;
    }
}

bool IoHomeController::decodeAtlanticJobReply(const IoHomeQueueEntry &entry,IoHomeAtlanticRead::Sample &out)const {
    if(!mRegisterRead)return false;const auto &s=*mRegisterRead;const uint16_t reg=s.samples[s.completed].reg;
    if(entry.command==IoHomeCommand::Private||entry.command==IoHomeCommand::Execute){
        uint16_t target;if(!IoHomeDhwCodec::statusTarget(mRxFrame,target))return false;
        out={};out.reg=reg;out.result=IoHomeAtlanticRead::Result::Value;out.length=mRxFrame.dataLen;std::memcpy(out.data,mRxFrame.data,out.length);return true;
    }
    if(s.writingCurrentSample()){
        if ((s.model == IoHomeAtlanticRead::Model::Malicio && reg == 0x0F) ||
            (s.action == IoHomeAtlanticRead::Action::AllureClock && reg == 0x010F)) {
            if (mRxFrame.commandId != IoHomeCommand::WritePrivateResponse ||
                IoHomeMalicioClock::ack(mRxFrame.data, mRxFrame.dataLen, entry.heatingData) == IoHomeMalicioClock::Ack::None)
                return false;
            out = {};
            out.reg = reg;
            out.length = mRxFrame.dataLen - 4;
            out.result = out.length ? IoHomeAtlanticRead::Result::Value : IoHomeAtlanticRead::Result::Empty;
            std::memcpy(out.data, mRxFrame.data + 4, out.length);
            return true;
        }
        if (mRxFrame.commandId != IoHomeCommand::WritePrivateResponse || mRxFrame.dataLen < 4 ||
            std::memcmp(mRxFrame.data, entry.heatingData, 4)) return false;
        const bool verifyIndependently = s.action == IoHomeAtlanticRead::Action::RadiatorTarget ||
            s.action == IoHomeAtlanticRead::Action::AdelisMixedRun || s.action == IoHomeAtlanticRead::Action::AllureForecast;
        const bool registerOnly = mRxFrame.dataLen == 4;
        if (!registerOnly && mRxFrame.dataLen != entry.heatingLength) return false;
        const bool matches = !registerOnly && !std::memcmp(mRxFrame.data, entry.heatingData, entry.heatingLength);
        if (!matches && !verifyIndependently) return false;
        using Echo = IoHomeAtlanticRead::Sample::WriteEcho;
        out = {};
        out.reg = reg;
        out.length = mRxFrame.dataLen - 4;
        out.result = registerOnly ? IoHomeAtlanticRead::Result::Empty : IoHomeAtlanticRead::Result::Value;
        out.writeEcho = registerOnly ? Echo::RegisterOnly : matches ? Echo::Matching : Echo::Different;
        std::memcpy(out.data, mRxFrame.data + 4, out.length);
        return true;
    }
    return mRxFrame.commandId==IoHomeCommand::WritePrivateResponse&&IoHomeAtlanticRead::reply(reg,mRxFrame.data,mRxFrame.dataLen,out);
}
#ifdef TEST_NATIVE
// Precondition for existing AGILIA regressions: a prior synthetic qualified name read.
void IoHomeController::testSeedAgiliaName(IoHomecontrolChannel *ch) {
    const uint8_t name[]={'A','G','I','L','I','A',' ','I','O'};recordHeatingModelName(ch,name,sizeof(name),millis());
}
#endif

bool IoHomeController::configureAtlanticPoll(IoHomecontrolChannel *ch,uint16_t seconds) {
    const uint8_t c=channelIndexFor(ch);if(!ch||c>=16)return false;
    auto *p=mAtlanticPolls.get();while(p&&p->channel!=c)p=p->next.get();
    if(!seconds){if(p){p->seconds=0;if(mRegisterRead&&mRegisterRead->active&&mRegisterRead->token==p->token)cancelAtlanticRegisterRead(p->token);}return true;}
    const bool dhw=IoHomeDhwCodec::identity(ch->getProtocolIdentity(),ch->getNodeId());
    const bool adelis=ch->selectedHeatingModel()==IoHomeAdelis::HeatingModel::Adelis&&IoHomeAdelis::identity(ch->getProtocolIdentity(),ch->getNodeId());
    if(!ch->isPaired()||ch->is1W()||(!dhw&&!adelis)||seconds<(dhw?300:60))return false;
    if(!p){std::unique_ptr<AtlanticPoll> entry(new(std::nothrow) AtlanticPoll);if(!entry)return false;
        entry->next=std::move(mAtlanticPolls);mAtlanticPolls=std::move(entry);p=mAtlanticPolls.get();}
    p->channel=c;p->node=ch->getNodeId();p->revision=ch->productContextRevision();p->gateway=mOwnNodeId;p->model=uint8_t(ch->selectedHeatingModel());p->seconds=seconds;
    std::memcpy(p->key,ch->getEncryptionKey(),16);std::memcpy(p->systemKey,mSystemKey,16);p->dueMs=millis()+uint32_t(seconds)*1000U+uint32_t(c+1)*1000U;return true;
}
void IoHomeController::serviceAtlanticPolls() {
    for(auto *p=mAtlanticPolls.get();p;p=p->next.get())if(p->seconds){
        auto *ch=mModule?mModule->getChannel(p->channel):nullptr;
        if(!ch||p->gateway!=mOwnNodeId||std::memcmp(p->systemKey,mSystemKey,16)||!sampleIdentityMatches(p->channel,p->node,p->key,p->revision)||uint8_t(ch->selectedHeatingModel())!=p->model){p->seconds=0;continue;}
        if(int32_t(millis()-p->dueMs)<0||!idleForManagedOperation()||backgroundPollPauseRemaining()||ch->isMoving())continue;
        const bool dhw=IoHomeDhwCodec::identity(ch->getProtocolIdentity(),ch->getNodeId());
        if(!startAtlanticRegisterRead(ch,dhw?0:1,dhw?6:0x19,1,dhw?IoHomeAtlanticRead::Model::Calypso:IoHomeAtlanticRead::Model::Raw)){p->dueMs=millis()+5000U;continue;}
        auto &job=*mRegisterRead;
        if(dhw){job.count=5;const uint16_t regs[]={6,0x17,4,0x21,0xFFFF};for(uint8_t i=0;i<5;++i)job.samples[i].reg=regs[i];}
        else{job.model=IoHomeAtlanticRead::Model::AdelisClassic;job.count=4;const uint16_t regs[]={0x119,0x115,0x136,0x126};for(uint8_t i=0;i<4;++i)job.samples[i].reg=regs[i];}
        p->token=job.token;p->dueMs=millis()+uint32_t(p->seconds)*1000U;return;
    }
}

bool IoHomeController::requestHeatingNameQualification(IoHomecontrolChannel *ch) {
    if(qualifiedHeatingName(ch,IoHomeAdelis::HeatingModel::Agilia))return true;
    if(!ch||ch->selectedHeatingModel()!=IoHomeAdelis::HeatingModel::Agilia)return false;
    const uint8_t c=channelIndexFor(ch);HeatingNameProof *proof=mHeatingNames.get();while(proof&&proof->channel!=c)proof=proof->next.get();
    if(proof&&proof->attempted&&uint32_t(millis()-proof->lastAttemptMs)<60000U)return false;
    if(startAtlanticRegisterRead(ch,1,0x19,1,IoHomeAtlanticRead::Model::Raw)){
        recordHeatingModelName(ch,nullptr,0,millis());for(auto *p=mHeatingNames.get();p;p=p->next.get())if(p->channel==c){p->attempted=true;p->lastAttemptMs=millis();break;}
    }
    return false; // A fresh read qualifies only a later command; never defer/replay the write.
}
