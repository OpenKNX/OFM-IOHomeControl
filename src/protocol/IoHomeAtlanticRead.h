#pragma once
#include <cstdint>
#include <cmath>
#include "IoHomeAdelis.h"
#include "IoHomeDhwCodec.h"
#include "IoHomeMalicioClock.h"
#include <cstring>

// The pure build() codec remains read-only. Typed action stages are admitted only by the bound controller job.
namespace IoHomeAtlanticRead {
enum class Model:uint8_t {Raw,Calypso,AdelisClassic,HeaterWithLight,AdelisMixed,Tahual,Guelma,CalypsoSplit,Malicio,Symphonik,Allure,Hekla,Emotion};
enum class Result:uint8_t {Idle,Queued,Value,Empty,Unconfirmed,NoReply,Rejected,Cancelled,IdentityChanged,Failed};
struct Sample {uint16_t reg=0;Result result=Result::Idle;uint8_t length=0,data[19]{};uint32_t receivedMs=0;
    enum class WriteEcho : uint8_t { None, RegisterOnly, Matching, Different };
    WriteEcho writeEcho=WriteEcho::None;
};
enum class Action:uint8_t {Read,AdelisWrite,DhwMode,DhwTarget,MalicioTarget,MalicioClock,MalicioAbsence,MalicioCancelAbsence,MalicioAbsenceStatus,AdelisMixedRun,AdelisMixedStop,AllureForecast,AllureClock,RadiatorTarget};
struct State {bool crossRead=false;Action action=Action::Read;uint8_t writeIndex=0xFF,desired=0,modelSelection=0;uint16_t targetRaw=0;bool readbackVerified=false,targetReadbackDiffers=false;IoHomeDhwCodec::State dhw;bool active=false;uint8_t channel=0xFF,count=0,completed=0;Model model=Model::Raw;uint32_t token=0;Sample samples[16]{};
    uint16_t writeSteps=0;
    uint8_t forecast[3]{};
    bool clockInSync=false;
    bool writingCurrentSample() const { return completed < 16 && (completed == writeIndex || (writeSteps & (1U << completed))); }
    IoHomeMalicioClock::CivilTime clock{}, absenceStart{}, absenceEnd{};
    IoHomeMalicioClock::Ack clockAck=IoHomeMalicioClock::Ack::None;
};
enum class AbsencePhase : uint8_t { Unknown, Inactive, Pending, ActiveUnclassified };
inline AbsencePhase malicioAbsencePhase(const State &job)
{
    if (job.action != Action::MalicioAbsenceStatus || job.completed < 2) return AbsencePhase::Unknown;
    const auto &flag = job.samples[1];
    if (flag.result != Result::Value || flag.length != 1) return AbsencePhase::Unknown;
    if (flag.data[0] == 0) return AbsencePhase::Inactive;
    if (flag.data[0] == 1) return AbsencePhase::ActiveUnclassified;
    const auto &start = job.samples[2];
    const auto &end = job.samples[3];
    IoHomeMalicioClock::CivilTime first, last;
    if (flag.data[0] == 2 && job.completed == 4 && start.result == Result::Value && end.result == Result::Value &&
        IoHomeMalicioClock::decode(start.data, start.length, first) && IoHomeMalicioClock::decode(end.data, end.length, last) &&
        IoHomeMalicioClock::civilSeconds(first) < IoHomeMalicioClock::civilSeconds(last)) return AbsencePhase::Pending;
    return AbsencePhase::Unknown;
}
enum class CrossReadResult:uint8_t {Insufficient,StableDistinct,PossiblePreviousValueEcho,UnstableBaseline};
inline CrossReadResult crossReadResult(const State &job) {
    if(!job.crossRead||job.completed!=3||job.samples[0].reg!=job.samples[2].reg||job.samples[0].reg==job.samples[1].reg)return CrossReadResult::Insufficient;
    const auto &a=job.samples[0],&b=job.samples[1],&again=job.samples[2];
    if(a.length>sizeof(a.data)||b.length>sizeof(b.data)||again.length>sizeof(again.data)||a.result!=Result::Value||b.result!=Result::Value||again.result!=Result::Value)return CrossReadResult::Insufficient;
    if(a.length!=again.length||std::memcmp(a.data,again.data,a.length))return CrossReadResult::UnstableBaseline;
    return a.length==b.length&&!std::memcmp(a.data,b.data,a.length)?CrossReadResult::PossiblePreviousValueEcho:CrossReadResult::StableDistinct;
}
inline bool build(uint8_t family,uint8_t index,uint8_t data[4]) {
    if(family>1||!data)return false;
    data[0]=0x0C;data[1]=0x60;data[2]=family;data[3]=index;return true;
}
inline bool reply(uint16_t reg,const uint8_t *data,uint8_t length,Sample &out) {
    if(!data||length<4||length>23||data[0]!=0x0C||data[1]!=0x60||
       data[2]!=uint8_t(reg>>8)||data[3]!=uint8_t(reg))return false;
    Sample sample;sample.reg=reg;sample.length=length-4;
    sample.result=sample.length?Result::Value:Result::Empty;
    std::memcpy(sample.data,data+4,sample.length);out=sample;return true;
}
inline bool isAdelisClassicName(const Sample &s) {
    constexpr char model[]="ADELIS 2 DIGIT";
    if(s.reg!=0x119||s.result!=Result::Value||s.length<sizeof(model)-1||
       std::memcmp(s.data,model,sizeof(model)-1))return false;
    for(unsigned i=sizeof(model)-1;i<s.length;++i)if(s.data[i])return false;
    return true;
}
inline bool exactModelName(const Sample &s, uint16_t reg, const char *expected) {
    const size_t length = std::strlen(expected);
    if (s.reg != reg || s.result != Result::Value || s.length < length || s.length > sizeof(s.data) ||
        std::memcmp(s.data, expected, length) != 0)
        return false;
    for (size_t i = length; i < s.length; ++i)
        if (s.data[i] != 0 && s.data[i] != ' ') return false;
    return true;
}
inline bool allureForecast(int icon, int minimum, int maximum, uint8_t (&out)[3])
{
    if (icon < 0 || icon > 20 || minimum < -128 || maximum > 127 || minimum > maximum) return false;
    out[0] = icon;
    out[1] = static_cast<uint8_t>(minimum);
    out[2] = static_cast<uint8_t>(maximum);
    return true;
}
struct AllureForecastInputs {
    uint32_t revision = 0, received[3]{};
    int16_t values[3]{};
    uint8_t present = 0;

    void stage(uint8_t field, float value, uint32_t now, uint32_t binding)
    {
        if (field >= 3 || !binding) return;
        if (revision != binding) { *this = {}; revision = binding; }
        present &= ~(1U << field);
        if (!std::isfinite(value) || value < (field ? -128 : 0) || value > (field ? 127 : 20)) return;
        const int16_t rounded = std::lround(value);
        if (!field && rounded != value) return;
        values[field] = rounded;
        received[field] = now;
        present |= 1U << field;
    }

    bool ready(uint32_t now, uint32_t binding) const
    {
        return binding && revision == binding && present == 7 && values[1] <= values[2] &&
            uint32_t(now - received[0]) <= 300000U && uint32_t(now - received[1]) <= 300000U &&
            uint32_t(now - received[2]) <= 300000U;
    }
};
inline int16_t signedForecastTemperature(uint8_t raw)
{
    return raw < 128 ? raw : int16_t(raw) - 256;
}
inline const char *radiatorName(Model model)
{
    if (model == Model::Hekla) return "HEKLA";
    if (model == Model::Emotion) return "EMOTION 3 H";
    return nullptr;
}

inline bool radiatorTemperature(const Sample &sample, uint16_t reg, uint16_t &out)
{
    if (sample.reg != reg || sample.result != Result::Value || sample.length != 2) return false;
    const uint16_t raw = uint16_t(sample.data[1]) << 8U | sample.data[0];
    if ((raw < 70 || raw > 280) && (reg != 0x011D || raw != 0)) return false;
    out = raw;
    return true;
}

inline uint16_t radiatorTargetRegister(const Sample &mode, const Sample &overrideSample, const Sample &inForce,
                                       const Sample &comfort)
{
    if (mode.reg != 0x0100 || mode.result != Result::Value || mode.length != 1 || mode.data[0] > 2) return 0;
    uint16_t temporary = 0, effective = 0, stored = 0;
    if (!radiatorTemperature(overrideSample, 0x011D, temporary) ||
        !radiatorTemperature(inForce, 0x012A, effective) ||
        !radiatorTemperature(comfort, 0x0103, stored)) return 0;
    if (mode.data[0] == 2 && (temporary ? effective == temporary : effective < stored)) return 0x011D;
    if (!temporary && effective == stored) return 0x0103;
    return 0;
}

struct ShowerCountRange { uint8_t minimum, maximum; };
inline bool showerCountRange(Model model, const Sample &sample, ShowerCountRange &out) {
    if (model != Model::Guelma && model != Model::Malicio) return false;
    if (sample.reg != 0x0042 || sample.result != Result::Value || sample.length != 4) return false;
    const uint8_t minimum = model == Model::Malicio ? 1 : 2;
    if (sample.data[0] || sample.data[2] || sample.data[1] != minimum || sample.data[3] != minimum + 2)
        return false;
    out = {minimum, sample.data[3]};
    return true;
}
// Only the two target steps confirmed on Malicio. The count comes from
// the heater's own verified range, never the offset used by Guelma.
inline bool malicioTargetCount(uint8_t celsius, const Sample &range, const Sample &mode,
                               const Sample &absence, uint8_t &count) {
    ShowerCountRange decoded{};
    if ((celsius != 50 && celsius != 60) || !showerCountRange(Model::Malicio, range, decoded) ||
        mode.reg != 0x0006 || mode.result != Result::Value || mode.length != 1 || mode.data[0] != 2 ||
        absence.reg != 0x0053 || absence.result != Result::Value || absence.length != 1 || absence.data[0] != 0)
        return false;
    count = decoded.minimum + (celsius == 60 ? 1U : 0U);
    return true;
}
inline bool malicioReadable(uint16_t reg) {
    switch (reg) {
    case 0x0001: case 0x0002: case 0x0003: case 0x000B: case 0x000C:
    case 0x000F: case 0x0017: case 0x0045: case 0x0047: case 0x0042: case 0x0048: case 0x0049: case 0x0053:
    case 0x0060: case 0x0061: case 0x0062: case 0x0063:
        return true;
    default:
        return false;
    }
}
inline bool guelmaReadable(uint16_t reg) {
    switch (reg) {
    case 0x0004: case 0x0006: case 0x0032: case 0x0042: case 0x0046: case 0x0048:
    case 0x0049: case 0x004A: case 0x0052: case 0x0053:
        return true;
    default:
        return false;
    }
}
inline bool calypsoSplitReadable(uint16_t reg) {
    return reg == 0x02 || reg == 0x03 || reg == 0x08 || reg == 0x0A || reg == 0x0B || reg == 0x0C || reg == 0x0F ||
        reg == 0x17 || reg == 0x18 || reg == 0x1A || reg == 0x21;
}
struct RoomSensors {
    uint16_t lightRaw, humidityTenths;
    int16_t temperatureTenths;
};
inline bool symphonikRoomSensors(const Sample &sample, RoomSensors &out)
{
    if (sample.reg != 0x0140 || sample.result != Result::Value || sample.length != 7) return false;
    const auto *data = sample.data;
    const uint16_t light = uint16_t(data[2]) << 8U | data[1];
    const uint16_t humidity = uint16_t(data[4]) << 8U | data[3];
    const int16_t temperature = int16_t(uint16_t(data[6]) << 8U | data[5]);
    if ((light == 0 && humidity == 1000 && temperature == 0) || humidity > 1000 ||
        temperature < -400 || temperature > 800) return false;
    out = {light, humidity, temperature};
    return true;
}
struct Value {bool known=false,candidate=false;int64_t scaled=0;const char *unit="raw";};
inline bool publishable(const Value &reading,const State &job) {
    return reading.known&&!reading.candidate&&!job.crossRead&&job.action==Action::Read;
}
inline Value decode(Model model,const Sample &s) {
    if(s.result!=Result::Value)return {};
    if ((model == Model::Calypso || model == Model::CalypsoSplit) && s.reg == 0x0002 && s.length == 4 &&
        s.data[0] == 0 && s.data[1] == 0xFF && s.data[2] == 'W' && s.data[3] == 0xFF)
        return {true, true, 0x00FF57FF, "no_fault_tuple_W_candidate"};
    if (model == Model::Calypso || model == Model::CalypsoSplit) {
        const uint16_t raw = uint16_t(s.data[0]) << 8U | s.data[1];
        if (s.reg == 0x0008 && s.length == 2 && raw && raw != 0xFFFF)
            return {true, true, raw, "tank_capacity_L"};
        if (s.reg == 0x000A && s.length == 1 && (s.data[0] == 1 || s.data[0] == 2 || s.data[0] == 4))
            return {true, true, s.data[0], "operation_range"};
        if (s.reg == 0x000C && s.length == 1 && s.data[0] != 0xFF)
            return {true, true, s.data[0], "anti_legionella_cycles_per_month"};
        if ((s.reg == 0x001A || (model == Model::Calypso && s.reg == 0x001B)) && s.length == 6) {
            int16_t temperature = 0;
            if (IoHomeDhwCodec::waterTemperature(s.data, s.length, temperature))
                return {true, true, temperature, s.reg == 0x1A ? "air_tenths_C" : "evaporator_tenths_C"};
        }
    }
    if (model == Model::CalypsoSplit) {
        if (s.reg == 0x17 || s.reg == 0x18 || s.reg == 0x1A) {
            int16_t value = 0;
            if (IoHomeDhwCodec::waterTemperature(s.data, s.length, value))
                return {true, true, value, "tenths_C"};
        }
        if (s.reg == 0x21) {
            bool heating = false;
            if (IoHomeDhwCodec::splitHeating(s.data, s.length, heating))
                return {true, true, heating, "heating_any"};
        }
        return {};
    }
    if(model==Model::Calypso) {
        if(s.reg==6&&s.length==1&&s.data[0]<=2)return {true,false,s.data[0],"mode"};
        if(s.reg==0x17&&s.length==6) {
            int16_t value=0;if(IoHomeDhwCodec::waterTemperature(s.data,s.length,value))return {true,false,value,"tenths_C"};
        }
        if(s.reg==4&&s.length==4)return {true,false,int64_t(uint32_t(s.data[0])<<24|uint32_t(s.data[1])<<16|uint32_t(s.data[2])<<8|s.data[3]),"Wh"};
    }
    // Explicit diagnostic model only; discovery 52/1 never selects this and
    // these candidate observations grant no heating/light writer or KNX status.
    if(model==Model::HeaterWithLight) {
        // The detection switch and the raw occupancy are independent readings.
        if (s.length == 1 && s.data[0] <= 1) {
            if (s.reg == 0x0101) return {true, true, s.data[0], "occupancy_detection_enabled"};
            if (s.reg == 0x0110) return {true, true, s.data[0], "occupancy_detected"};
        }
        if(s.reg==0x144&&s.length==1&&s.data[0]<=1)return {true,true,s.data[0],"night_light_on_candidate"};
        if(s.reg==0x142&&s.length==2) {
            const uint16_t raw=uint16_t(s.data[1])<<8|s.data[0];
            if(raw<=10000)return {true,true,raw,"brightness_raw_candidate"};
        }
    }
    if (model == Model::Allure && s.length == 1) {
        if (s.reg == 0x0149) return {true, s.data[0] > 20, s.data[0], s.data[0] > 20 ? "unknown_icon" : "weather_icon"};
        if (s.reg == 0x0150 || s.reg == 0x0151) return {true, false, signedForecastTemperature(s.data[0]), "C"};
    }
    if (model == Model::Symphonik && s.reg == 0x013F && s.length == 2 && s.data[0] <= 1 && s.data[1] == 0)
        return {true, true, s.data[0], "occupancy_candidate"};
    if (model == Model::Malicio) {
        const uint16_t raw = uint16_t(s.data[0]) << 8U | s.data[1];
        if (s.reg == 0x0001 && s.length == 2 && raw != 0xFFFF)
            return {true, true, raw, "litres_equivalent_at_40C"};
        if (s.reg == 0x0002 && s.length == 4 && s.data[2] >= 'A' && s.data[2] <= 'Z') {
            const uint32_t tuple = uint32_t(raw) << 16U | uint32_t(s.data[2]) << 8U | s.data[3];
            return {true, true, tuple, tuple == 0x04FF57FFU ? "reported_no_fault_tuple" : "raw_fault_tuple"};
        }
        if (s.reg == 0x000C && s.length == 1)
            return {true, true, s.data[0], "anti_legionella_raw"};
        if (s.reg == 0x0045 && s.length == 2) {
            const int32_t temperature = raw < 0x8000U ? int32_t(raw) : int32_t(raw) - 0x10000;
            if (temperature >= -400 && temperature <= 1200)
                return {true, true, temperature, "second_probe_tenths_C"};
        }
        if (s.reg == 0x0047 && s.length == 2 && raw >= 70 && raw <= 700)
            return {true, true, raw, "manual_target_tenths_C"};
        if (s.reg == 0x0017) {
            int16_t temperature = 0;
            if (IoHomeDhwCodec::waterTemperature(s.data, s.length, temperature))
                return {true, true, temperature, "main_probe_tenths_C"};
        }
        if (s.reg == 0x0048 && s.length == 1 && s.data[0] >= 1 && s.data[0] <= 3)
            return {true, true, s.data[0], "manual_showers"};
        if (s.reg == 0x0053 && s.length == 1 && s.data[0] <= 2)
            return {true, true, s.data[0], "absence_flag_raw"};
        if (s.reg == 0x0049 && s.length == 2) {
            const uint16_t raw = uint16_t(s.data[0]) << 8 | s.data[1];
            if (raw >= 70 && raw <= 700) return {true, true, raw, "tenths_C"};
        }
        return {};
    }
    if (model == Model::Guelma) {
        const uint16_t raw = uint16_t(s.data[0]) << 8 | s.data[1];
        uint32_t wh = 0;
        if (s.reg == 0x0004 && IoHomeDhwCodec::energyWh(s.data, s.length, wh))
            return {true, false, wh, "Wh"};
        if (s.reg == 0x0032 && s.length == 2)
            return {true, false, raw, "W"};
        if (s.reg == 0x0049 && s.length == 2 && raw >= 70 && raw <= 700)
            return {true, false, raw, "tenths_C"};
        if (s.length == 1) {
            if (s.reg == 0x0006 && (s.data[0] == 0 || s.data[0] == 2)) return {true, false, s.data[0] == 2, "manual"};
            if (s.reg == 0x0052 && s.data[0] <= 1) return {true, false, s.data[0], "boost"};
            if (s.reg == 0x0053 && s.data[0] <= 1) return {true, false, s.data[0], "absence"};
            if (s.reg == 0x0046 && s.data[0] <= 4) return {true, false, s.data[0], "showers_available"};
            if (s.reg == 0x0048 && s.data[0] >= 2 && s.data[0] <= 4) return {true, false, s.data[0], "manual_showers"};
            if (s.reg == 0x004A && s.data[0] <= 4) return {true, false, s.data[0], "showers_target"};
        }
    }
    if (model == Model::Tahual && s.reg == 0x0116 && s.length == 2)
        return {true, false, uint16_t(s.data[0]) * 256 + s.data[1], "kWh_raw_counter"};
    if(model==Model::AdelisMixed&&s.reg==0x153&&s.length==1&&s.data[0]<=1)
        return {true,false,s.data[0],"central_heating_selected"};
    if(model==Model::AdelisClassic){const auto value=IoHomeAdelis::decode(s.reg,s.data,s.length);return {value.valid,value.candidate,value.scaled,value.unit};}

    return {};
}
}
