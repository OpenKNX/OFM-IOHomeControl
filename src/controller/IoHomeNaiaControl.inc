bool IoHomeController::requestNaiaControl(IoHomecontrolChannel *channel, IoHomeNaiaControl::Request request,
                                          uint16_t tenths, uint8_t duration, uint8_t mode, bool knxRequest)
{
    using namespace IoHomeNaiaControl;
    if (!channel || !mModule || !mModule->managementRequestsAllowed() || mNaiaControl.pending() ||
        !idleForManagedOperation() || twoWayIdentityCollision() || channel->is1W() || !channel->isPaired())
        return false;
#ifndef TEST_NATIVE
    if (knxRequest && !channel->naiaControlEnabled()) return false;
#endif
    const auto index = channelIndexFor(channel);
    const auto &id = channel->getProtocolIdentity();
    const auto *key = channel->getEncryptionKey();
    if (index >= 16 || !key || !channel->productContextRevision() || !id.valid ||
        id.ioAddress != channel->getNodeId() || id.manufacturerId != 0x0C || id.profile != 0x16 ||
        id.subProfile != 2 || !std::any_of(key, key + 16, [](uint8_t byte) { return byte != 0; })) return false;
    if (request == Request::StartOverride &&
        (tenths < 50 || tenths > 350 || tenths % 5 || duration < 1 || duration > 24)) return false;
    if (request == Request::Mode && !allowedMode(mode)) return false;

    mNaiaControl = {};
    auto &job = mNaiaControl;
    job.request = request;
    job.knxRequest = knxRequest;
    job.status = Status::Pending;
    job.channel = index;
    job.peer = channel->getNodeId();
    job.gateway = mOwnNodeId;
    job.revision = channel->productContextRevision();
    job.started = millis();
    job.target = tenths;
    job.hours = duration;
    job.mode = mode;
    std::memcpy(job.key, key, sizeof(job.key));
    std::memcpy(job.systemKey, mSystemKey, sizeof(job.systemKey));
    finishNaiaControl(Status::Pending);
    return true;
}

bool IoHomeController::naiaControlBound() const
{
    const auto &job = mNaiaControl;
    const auto *channel = mModule && job.channel < 16 ? mModule->getChannel(job.channel) : nullptr;
    if (!channel || channel->is1W() || !channel->isPaired() || twoWayIdentityCollision() ||
        job.gateway != mOwnNodeId || std::memcmp(job.systemKey, mSystemKey, sizeof(job.systemKey)) ||
        !sampleIdentityMatches(job.channel, job.peer, job.key, job.revision)) return false;
    const auto &id = channel->getProtocolIdentity();
    return id.valid && id.ioAddress == job.peer && id.manufacturerId == 0x0C && id.profile == 0x16 && id.subProfile == 2;
}

bool IoHomeController::naiaControlAllowed() const
{
    if (!naiaControlBound() || !mModule->managementRequestsAllowed()) return false;
#ifndef TEST_NATIVE
    if (mNaiaControl.knxRequest && !mModule->getChannel(mNaiaControl.channel)->naiaControlEnabled()) return false;
#endif
    return true;
}

IoHomeNaiaControl::Status IoHomeController::naiaControlStatus(uint8_t channel) const
{
    return mNaiaControl.channel == channel && naiaControlBound() ?
        mNaiaControl.status : IoHomeNaiaControl::Status::Idle;
}

void IoHomeController::finishNaiaControl(IoHomeNaiaControl::Status status)
{
    mNaiaControl.status = status;
#ifndef TEST_NATIVE
    if (naiaControlBound())
        mModule->getChannel(mNaiaControl.channel)->publishNaiaControlStatus(uint8_t(status));
#endif
}

bool IoHomeController::beginNaiaObjectWrite(uint16_t offset, uint8_t length)
{
    using namespace IoHomeNaiaControl;
    auto &job = mNaiaControl;
    const auto now = millis();
    if (!job.pending() || !naiaControlAllowed() ||
        !idleForManagedOperation() || mObjectReadToken == UINT32_MAX) return false;
    if ((job.phase == Phase::MaskWrite &&
         (uint32_t(now - job.zoneRead) >= 5000U || uint32_t(now - job.maskRead) >= 5000U)) ||
        (job.phase == Phase::ModeWrite && uint32_t(now - job.zoneRead) >= 5000U)) return false;
    const auto &foreign = mForeignObjectRead[job.channel];
    if (foreign.node == job.peer && uint32_t(now - foreign.heardMs) < 15000U) return false;
    const uint32_t token = mObjectReadToken + 1U;
    if (!mObjectRead.begin(IoHomeObjectTransfer::Direction::Write, job.peer, token,
                           0x0C, 0x1001, offset, length, now, 12000U, 1, 0, true)) return false;
    mNaiaObjectWriting = true;
    mAtlanticObjectModel = AtlanticObjectModel::Naia;
    mAtlanticObjectOffset = offset;
    mAtlanticPreparing = mAtlanticDataOpenPending = false;
    mAtlanticCompletedMs = 0;
    mObjectReadGapMs = 650;
    mObjectReadToken = job.token = token;
    mObjectReadPeer = job.peer;
    mObjectReadChannel = job.channel;
    mObjectReadRevision = job.revision;
    mObjectReadReadyMs = now;
    std::memcpy(mObjectReadKey, job.key, sizeof(job.key));
    if (enqueueObjectReadPart(true)) return true;
    mObjectRead.fail();
    return false;
}

bool IoHomeController::naiaWriteContext(const IoHomeQueueEntry &entry) const
{
    using namespace IoHomeNaiaControl;
    const auto &job = mNaiaControl;
    if (!mNaiaObjectWriting || !mObjectRead.active() || !job.pending() || entry.objectReadToken != job.token ||
        entry.objectReadToken != mObjectReadToken || entry.destNodeId != job.peer || entry.sourceChannelIndex != job.channel ||
        !naiaControlAllowed()) return false;
    const auto now = millis();
    const auto &foreign = mForeignObjectRead[job.channel];
    if (foreign.node == job.peer && uint32_t(now - foreign.heardMs) < 15000U) return false;
    uint16_t offset = 0;
    uint8_t payload[2]{};
    const uint8_t length = writeValue(job.phase, job.target, job.hours, job.mode,
                                      job.request == Request::CancelOverride, offset, payload);
    if (!length || offset != mAtlanticObjectOffset) return false;
    if (entry.command == IoHomeCommand::NaiaWriteOpen) {
        if (job.phase == Phase::MaskWrite &&
            (uint32_t(now - job.zoneRead) >= 5000U || uint32_t(now - job.maskRead) >= 5000U)) return false;
        return entry.objectReadLength == 9 && !std::memcmp(entry.objectReadData, mObjectRead.openingData(), 9);
    }
    const auto pendingSize = mObjectRead.pendingSize();
    if (entry.command != IoHomeCommand::Unknown4ARequest || entry.objectReadLength != pendingSize ||
        (pendingSize != 3 && pendingSize != uint8_t(3 + length))) return false;
    if (pendingSize != 3 &&
        ((job.phase == Phase::MaskWrite &&
          (uint32_t(now - job.zoneRead) >= 5000U || uint32_t(now - job.maskRead) >= 5000U)) ||
         (job.phase == Phase::ModeWrite && uint32_t(now - job.zoneRead) >= 5000U))) return false;
    return !std::memcmp(entry.objectReadData, mObjectRead.pendingData(), pendingSize);
}

void IoHomeController::serviceNaiaControl()
{
    using namespace IoHomeNaiaControl;
    auto &job = mNaiaControl;
    if (!job.pending()) return;
    if (!naiaControlAllowed() || uint32_t(millis() - job.started) >= 120000U) {
        if (job.token && mObjectReadToken == job.token) cancelObjectRead(job.token);
        finishNaiaControl(Status::Unverified);
        return;
    }
    if (job.token) {
        if (job.token != mObjectReadToken) { finishNaiaControl(Status::Unverified); return; }
        if (mObjectRead.active() || !idleForManagedOperation()) return;
        if (mObjectRead.stage() != IoHomeObjectTransfer::Stage::Done) {
            finishNaiaControl(mObjectRead.stage() == IoHomeObjectTransfer::Stage::Rejected ?
                Status::Refused : Status::Unverified);
            return;
        }

        if (mNaiaObjectWriting) {
            mNaiaObjectWriting = false;
            switch (job.phase) {
            case Phase::TargetWrite: job.phase = Phase::DurationWrite; break;
            case Phase::DurationWrite: job.phase = Phase::RecheckMode; break;
            case Phase::MaskWrite: job.phase = Phase::MaskRead; break;
            case Phase::ModeWrite: job.phase = Phase::ModeRead; break;
            default: finishNaiaControl(Status::Unverified); return;
            }
        } else {
            IoHomeNaiaRead::Reading reading{};
            if (!naiaReading(reading)) { finishNaiaControl(Status::Unverified); return; }
            const auto value = reading.value;
            switch (job.phase) {
            case Phase::Mode: case Phase::RecheckMode:
                if (job.request == Request::StartOverride && !scheduled(value)) {
                    finishNaiaControl(Status::Refused);
                    return;
                }
                job.phase = job.phase == Phase::Mode ?
                    (job.request == Request::StartOverride ? Phase::Period : Phase::Zones) : Phase::RecheckPeriod;
                break;
            case Phase::Period: case Phase::RecheckPeriod:
                if (value != 1 && value != 2) { finishNaiaControl(Status::Refused); return; }
                job.phase = job.phase == Phase::Period ? Phase::Zones : Phase::RecheckZones;
                break;
            case Phase::Zones: case Phase::RecheckZones:
                if (value != 1) { finishNaiaControl(Status::Refused); return; }
                job.zoneRead = mAtlanticCompletedMs;
                if (job.request == Request::Mode) job.phase = Phase::ModeWrite;
                else job.phase = job.phase == Phase::Zones ? Phase::Mask : Phase::RecheckMask;
                break;
            case Phase::Mask: case Phase::RecheckMask:
                if (value != (job.request == Request::CancelOverride ? 1 : 0)) {
                    finishNaiaControl(Status::Refused);
                    return;
                }
                job.maskRead = mAtlanticCompletedMs;
                job.phase = job.phase == Phase::Mask && job.request == Request::StartOverride ?
                    Phase::TargetWrite : Phase::MaskWrite;
                break;
            case Phase::MaskRead:
                if (value != (job.request == Request::CancelOverride ? 0 : 1)) {
                    finishNaiaControl(Status::Unverified);
                    return;
                }
                job.phase = job.request == Request::CancelOverride ? Phase::MinutesRead : Phase::TargetRead;
                break;
            case Phase::TargetRead:
                if (value != job.target) { finishNaiaControl(Status::Unverified); return; }
                job.phase = Phase::MinutesRead;
                break;
            case Phase::MinutesRead:
                if (job.request == Request::CancelOverride) {
                    finishNaiaControl(value == 0 ? Status::Verified : Status::Unverified);
                    return;
                }
                if (value <= 0 || value > job.hours * 60) { finishNaiaControl(Status::Unverified); return; }
                job.phase = Phase::PeriodRead;
                break;
            case Phase::PeriodRead:
                finishNaiaControl(value == 7 ? Status::Verified : Status::Unverified);
                return;
            case Phase::ModeRead:
                finishNaiaControl(value == job.mode ? Status::Verified : Status::Unverified);
                return;
            default:
                finishNaiaControl(Status::Unverified);
                return;
            }
        }
        job.token = 0;
    }
    if (!idleForManagedOperation()) return;
    auto *channel = mModule->getChannel(job.channel);
    const uint16_t read = readOffset(job.phase);
    if (read) {
        if (requestNaiaReading(channel, read)) job.token = mObjectReadToken;
        return;
    }

    uint16_t offset = 0;
    uint8_t payload[2]{};
    const uint8_t length = writeValue(job.phase, job.target, job.hours, job.mode,
                                      job.request == Request::CancelOverride, offset, payload);
    if (!length || !beginNaiaObjectWrite(offset, length)) finishNaiaControl(Status::Unverified);
}
