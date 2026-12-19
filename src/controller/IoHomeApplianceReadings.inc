#ifndef TEST_NATIVE
void IoHomeController::serviceApplianceReadings()
{
    using namespace IoHomeApplianceReadings;
    if (!mModule || !mRadio.isInitialized()) return;
    const uint32_t now = millis();
    if (uint32_t(now - mApplianceServiceMs) < 1000U) return;
    mApplianceServiceMs = now;

    for (uint8_t index = 0; index < 16; ++index) {
        auto *channel = mModule->getChannel(index);
        if (!channel) continue;
        const auto model = channel->applianceModel();
        if (!mAppliancePolls && model != Model::Off)
            mAppliancePolls.reset(new(std::nothrow) AppliancePoll[16]{});
        if (!mAppliancePolls) continue;
        auto &poll = mAppliancePolls[index];
        const uint32_t revision = channel->productContextRevision();
        if (poll.model != model || (model != Model::Off && (poll.revision != revision || poll.gateway != mOwnNodeId))) {
            if (mApplianceChannel == index && mApplianceToken) {
                if (objectModel(poll.model)) cancelObjectRead(mApplianceToken);
                else cancelAtlanticRegisterRead(mApplianceToken);
                mApplianceChannel = 0xFF;
            }
            poll = {};
            poll.model = model;
            poll.revision = revision;
            poll.gateway = mOwnNodeId;
            poll.dueMs = now + uint32_t(index + 1U) * 1000U;
            channel->publishApplianceValidity(0);
            if (model == Model::Naia) channel->publishNaiaControlStatus(0);
        }
        if (model == Model::Off) continue;
        const auto before = poll.valid;
        for (uint8_t field = 0; field < FieldCount; ++field)
            if ((poll.valid & (1UL << field)) && uint32_t(now - poll.received[field]) >= 1800000U)
                poll.valid &= ~(1UL << field);
        if (before != poll.valid) channel->publishApplianceValidity(poll.valid);
    }
    if (!mAppliancePolls) return;

    if (mApplianceChannel < 16) {
        auto *channel = mModule->getChannel(mApplianceChannel);
        auto &poll = mAppliancePolls[mApplianceChannel];
        const bool object = objectModel(poll.model);
        if (object ? (mObjectReadToken == mApplianceToken && mObjectRead.active()) :
                     (mRegisterRead && mRegisterRead->token == mApplianceToken && registerReadActive())) return;
        const auto field = mApplianceRead.field;
        const auto offset = mApplianceRead.offset;
        const uint32_t bit = 1UL << field;
        bool valid = false, secondary = false;
        int64_t value = 0;
        uint32_t secondaryValue = 0;
        if (object && poll.model == Model::Alfea) {
            IoHomeAlfeaRead::Reading reading{};
            valid = mObjectReadToken == mApplianceToken && alfeaReading(reading);
            value = reading.value;
        } else if (object) {
            IoHomeNaiaRead::Reading reading{};
            valid = mObjectReadToken == mApplianceToken && naiaReading(reading);
            value = reading.value;
        } else if (mRegisterRead && mRegisterRead->token == mApplianceToken) {
            using Atlantic = IoHomeAtlanticRead::Model;
            const auto atlantic = poll.model == Model::Malicio ? Atlantic::Malicio :
                poll.model == Model::Split ? Atlantic::CalypsoSplit : Atlantic::Calypso;
            const auto &sample = mRegisterRead->samples[mRegisterRead->count - 1U];
            if (sample.result == IoHomeAtlanticRead::Result::Empty) poll.unavailable |= bit;
            if (sample.result == IoHomeAtlanticRead::Result::Value) {
                if (offset == 3) {
                    IoHomeDhwCodec::SplitOperatingHours hours{};
                    valid = IoHomeDhwCodec::splitOperatingHours(sample.data, sample.length, hours);
                    value = hours.heatPump;
                    secondaryValue = hours.backup;
                    secondary = valid;
                } else if (offset == 0x21) {
                    IoHomeDhwCodec::Heating source{};
                    valid = poll.model == Model::Split ?
                        IoHomeDhwCodec::splitHeating(sample.data, sample.length, source) :
                        IoHomeDhwCodec::heating(sample.data, sample.length, source);
                    value = source.heating && !source.heatPump && !source.element ? 4 :
                        (source.heatPump ? 1 : 0) | (source.element ? 2 : 0);
                } else {
                    const auto decoded = IoHomeAtlanticRead::decode(atlantic, sample);
                    valid = decoded.known;
                    value = decoded.scaled;
                }
            }
        }
        const auto before = poll.valid;
        poll.valid &= ~bit;
        if (field == PumpHours) poll.valid &= ~(1UL << ElementHours);
        if (channel && channel->applianceModel() == poll.model &&
            channel->productContextRevision() == poll.revision) {
            if (valid) {
                channel->publishApplianceReading(field, value);
                poll.received[field] = now;
                poll.valid |= bit;
            }
            if (secondary) {
                channel->publishApplianceReading(ElementHours, secondaryValue);
                poll.received[ElementHours] = now;
                poll.valid |= 1UL << ElementHours;
            }
            if (before != poll.valid) channel->publishApplianceValidity(poll.valid);
        }
        mApplianceChannel = 0xFF;
    }

    if (!mModule->managementRequestsAllowed() || !idleForManagedOperation() || backgroundPollPauseRemaining()) return;
    for (uint8_t step = 0; step < 16; ++step) {
        const uint8_t index = (mNextApplianceChannel + step) % 16;
        auto &poll = mAppliancePolls[index];
        auto *channel = mModule->getChannel(index);
        if (!channel || !poll.revision || poll.model == Model::Off || int32_t(now - poll.dueMs) < 0) continue;
        auto read = readAt(poll.model, poll.next);
        if (read.field == FieldCount) {
            poll.next = 0;
            read = readAt(poll.model, poll.next);
        }
        if (poll.unavailable & (1UL << read.field)) {
            ++poll.next;
            continue;
        }
        const auto &identity = channel->getProtocolIdentity();
        bool queued = false;
        if (poll.model == Model::Alfea) queued = requestAlfeaReading(channel, read.offset);
        else if (poll.model == Model::Naia) queued = requestNaiaReading(channel, read.offset);
        else if (IoHomeDhwCodec::identity(identity, channel->getNodeId())) {
            const auto product = ioHomeProductSuggestion(channel->getNodeId(), identity, channel->getProductIdentityEvidence());
            using Atlantic = IoHomeAtlanticRead::Model;
            const bool split = product == IoHomeProductSuggestion::CalypsoSplit200L;
            const bool qualified = poll.model == Model::Split ? split : !split;
            if (qualified) {
                const auto atlantic = poll.model == Model::Malicio ? Atlantic::Malicio :
                    poll.model == Model::Split ? Atlantic::CalypsoSplit : Atlantic::Calypso;
                queued = startAtlanticRegisterJob(channel, 0, read.offset, 1, atlantic, false, true);
            }
        }
        poll.dueMs = now + (queued ? 60000U : 10000U);
        if (!queued) continue;
        ++poll.next;
        mNextApplianceChannel = (index + 1U) % 16;
        mApplianceChannel = index;
        mApplianceRead = read;
        mApplianceToken = objectModel(poll.model) ? mObjectReadToken : mRegisterRead->token;
        return;
    }
}
#endif
