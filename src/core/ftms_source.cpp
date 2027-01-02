#include "protocols/ftms_source.hpp"
#include "debug_log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace smartfitness {
namespace protocols {
namespace {

constexpr int kDomyosDefaultMinLevel = 1;
constexpr int kDomyosDefaultMaxLevel = 32;
// Calibrated from Domyos-Bike-XXXX (fw 2.5.0) across two steady-cadence sweeps
// (~72 rpm and ~85 rpm, levels 2..26): RMSE 1.04 W, max residual 1.86 W.
constexpr float kDomyosCadenceExponent = 1.39F;
constexpr std::array<float, 32> kDomyosPowerAt80Rpm{{
    46.3F, 54.0F, 61.8F, 69.5F, 77.2F, 84.9F, 94.5F, 104.1F,
    113.7F, 123.3F, 140.3F, 157.4F, 174.5F, 191.5F, 209.6F, 227.7F,
    245.8F, 263.9F, 285.0F, 306.2F, 327.4F, 348.5F, 385.2F, 421.9F,
    458.5F, 495.2F, 531.8F, 568.5F, 605.2F, 641.8F, 678.5F, 715.1F
}};

bool isDomyosFtmsName(const std::string& name) {
    if (name.empty()) return false;
    std::string up = name;
    for (char& ch : up) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (up.rfind("DOMYOSBRIDGE", 0) == 0) return false;
    return up.rfind("DOMYOS-BIKE", 0) == 0 || up.rfind("DOMYOS-EB", 0) == 0;
}

float domyosPowerAt(int level, float rpm) {
    const int lv = std::max(kDomyosDefaultMinLevel, std::min(kDomyosDefaultMaxLevel, level));
    const float clampedRpm = std::max(50.0F, std::min(120.0F, rpm));
    return kDomyosPowerAt80Rpm[static_cast<std::size_t>(lv - 1)] *
           std::pow(clampedRpm / 80.0F, kDomyosCadenceExponent);
}

int domyosLevelForPower(float targetWatts, float rpm, int minLv, int maxLv) {
    int best = minLv;
    float bestErr = std::fabs(domyosPowerAt(minLv, rpm) - targetWatts);
    for (int lv = minLv + 1; lv <= maxLv; ++lv) {
        const float err = std::fabs(domyosPowerAt(lv, rpm) - targetWatts);
        if (err < bestErr) {
            bestErr = err;
            best = lv;
        }
    }
    return best;
}

int domyosLevelForGrade(float gradePercent, int minLv, int maxLv) {
    const int lv = static_cast<int>(std::lround(8.0F + gradePercent * 1.5F));
    return std::max(minLv, std::min(maxLv, lv));
}

ble::Uuid uuid16(std::uint16_t value) { return ble::Uuid::from16(value); }
const ble::Uuid kService = ble::Uuid::from16(ftms::kServiceUuid);
const ble::Uuid kControlPoint = ble::Uuid::from16(ftms::kControlPointUuid);

MachineProfile subscriptionProfile(std::size_t index) {
    switch (index) {
        case FtmsSource::SubTreadmill: return MachineProfile::Treadmill;
        case FtmsSource::SubCrossTrainer: return MachineProfile::CrossTrainer;
        case FtmsSource::SubRower: return MachineProfile::Rower;
        case FtmsSource::SubStepClimber: return MachineProfile::StepClimber;
        case FtmsSource::SubStairClimber: return MachineProfile::StairClimber;
        default: return MachineProfile::IndoorBike;
    }
}

bool isDataSubscription(std::size_t index) {
    return index < FtmsSource::SubCount && (FtmsSource::kDataSubscriptions & (1U << index)) != 0;
}

unsigned machineType(std::size_t subscription) {
    switch (subscription) {
        case FtmsSource::SubBike: return 1U << 5;
        case FtmsSource::SubTreadmill: return 1U << 0;
        case FtmsSource::SubCrossTrainer: return 1U << 1;
        case FtmsSource::SubStepClimber: return 1U << 2;
        case FtmsSource::SubStairClimber: return 1U << 3;
        case FtmsSource::SubRower: return 1U << 4;
        default: return 0;
    }
}

const char* resultName(ftms::ResultCode code) {
    switch (code) {
        case ftms::ResultCode::Success: return "success";
        case ftms::ResultCode::NotSupported: return "op code not supported";
        case ftms::ResultCode::InvalidParameter: return "invalid parameter";
        case ftms::ResultCode::OperationFailed: return "operation failed";
        case ftms::ResultCode::ControlNotPermitted: return "control not permitted";
    }
    return "unknown result";
}

#if defined(ARDUINO) && defined(DEBUG_WEB)
const char* opcodeName(std::uint8_t opcode) {
    switch (static_cast<ftms::OpCode>(opcode)) {
        case ftms::OpCode::RequestControl: return "Request Control";
        case ftms::OpCode::Reset: return "Reset";
        case ftms::OpCode::SetTargetSpeed: return "Set Target Speed";
        case ftms::OpCode::SetTargetInclination: return "Set Target Inclination";
        case ftms::OpCode::SetTargetResistance: return "Set Target Resistance";
        case ftms::OpCode::SetTargetPower: return "Set Target Power";
        case ftms::OpCode::StartOrResume: return "Start/Resume";
        case ftms::OpCode::StopOrPause: return "Stop/Pause";
        case ftms::OpCode::SetIndoorBikeSimulation: return "Indoor Bike Simulation";
        case ftms::OpCode::ResponseCode: return "Response";
    }
    return "unknown";
}

const char* controlStateName(FtmsSource::ControlState state) {
    switch (state) {
        case FtmsSource::ControlState::Unavailable: return "unavailable";
        case FtmsSource::ControlState::Requesting: return "requesting";
        case FtmsSource::ControlState::Granted: return "granted";
        case FtmsSource::ControlState::Denied: return "denied";
    }
    return "unknown";
}

void logResponse(const std::uint8_t* data, std::size_t length) {
    ftms::ControlPointResponse response;
    if (!ftms::decodeControlPointResponse(data, length, response)) {
        SF_DEBUG_LOG("[FTMS-CP] response malformed decode=failed (truncated/invalid payload) len=%u raw=%s\n",
                     static_cast<unsigned>(length), debuglog::Hex(data, data ? length : 0).c_str());
        return;
    }
    SF_DEBUG_LOG("[FTMS-CP] response to %s (0x%02x): %s result=0x%02x\n",
                 opcodeName(response.requestOpcode), static_cast<unsigned>(response.requestOpcode),
                 resultName(response.result), static_cast<unsigned>(response.result));
}

void logMachineData(std::size_t identity, const std::uint8_t* data, std::size_t length,
                    const ftms::MachineData& decoded, bool ok) {
    const auto* name = machineProfileName(subscriptionProfile(identity));
    const std::size_t flagBytes = identity == FtmsSource::SubCrossTrainer ? 3 : 2;
    if (!data || length < flagBytes) {
        SF_DEBUG_LOG("[FTMS-IN] %s decode=failed: truncated/invalid payload (flags missing) len=%u\n",
                     name, static_cast<unsigned>(length));
        return;
    }
    unsigned flags = data[0] | (static_cast<unsigned>(data[1]) << 8);
    if (flagBytes == 3) flags |= static_cast<unsigned>(data[2]) << 16;
    if (!ok) {
        SF_DEBUG_LOG("[FTMS-IN] %s flags=0x%06x more=%u len=%u decode=failed: truncated/invalid payload\n",
                     name, flags, flags & 1U, static_cast<unsigned>(length));
        return;
    }
    const char* direction = identity == FtmsSource::SubCrossTrainer
        ? (flags & (1U << 15) ? " movementBackward=1" : " movementBackward=0") : "";
    char line[1024];
    std::size_t used = static_cast<std::size_t>(std::snprintf(
        line, sizeof(line), "[FTMS-IN] %s flags=0x%06x more=%u len=%u%s",
        name, flags, flags & 1U, static_cast<unsigned>(length), direction));
    for (std::size_t index = 0; index < kMetricCount; ++index) {
        const auto metric = static_cast<Metric>(index);
        if (!decoded[metric].valid) continue;
        // Reserve the newline and terminator within DebugSerial.printf's 1024-byte limit.
        const std::size_t available = sizeof(line) - used - 1;
        int count = std::snprintf(line + used, available, " %s=%.2f", metricKey(metric),
                                  static_cast<double>(decoded[metric].value));
        if (static_cast<std::size_t>(count) >= available) {
            line[used] = '\0';
            SF_DEBUG_LOG("%s\n", line);
            used = static_cast<std::size_t>(std::snprintf(
                line, sizeof(line), "[FTMS-IN] %s continuation flags=0x%06x more=%u", name, flags, flags & 1U));
            count = std::snprintf(line + used, sizeof(line) - used - 1, " %s=%.2f", metricKey(metric),
                                  static_cast<double>(decoded[metric].value));
        }
        used += static_cast<std::size_t>(count);
    }
    SF_DEBUG_LOG("%s\n", line);
}
#endif

}  // namespace

FtmsSource::FtmsSource() : FtmsSource(Options{}) {}
FtmsSource::FtmsSource(const Options& options) : options_(options) {}

ble::ConnectPlan FtmsSource::plan() const {
    ble::ConnectPlan plan;
    subscriptionCount_ = 0;
    const std::uint16_t characteristics[SubCount] = {
        ftms::kIndoorBikeDataUuid, ftms::kTreadmillDataUuid, ftms::kCrossTrainerDataUuid,
        ftms::kRowerDataUuid, ftms::kControlPointUuid, ftms::kStepClimberDataUuid, ftms::kStairClimberDataUuid
#if defined(ARDUINO) && defined(DEBUG_WEB)
        , ftms::kMachineStatusUuid
#endif
    };
    for (std::size_t identity = SubBike; identity < SubCount; ++identity) {
        if (options_.bikeDataOnly && identity != SubBike) continue;
        const bool data = isDataSubscription(identity);
        bool optional = data && !options_.bikeDataOnly && !lastMachineTypes_;
#if defined(ARDUINO) && defined(DEBUG_WEB)
        if (identity == SubMachineStatus) optional = true;
#endif
        if (data && !options_.bikeDataOnly && lastMachineTypes_ &&
            !(lastMachineTypes_ & machineType(identity))) continue;
        subscriptions_[subscriptionCount_++] = static_cast<Subscription>(identity);
        plan.subscribe(kService, uuid16(characteristics[identity]), identity == SubControlPoint,
                       optional);
    }
    if (options_.bikeDataOnly) return plan;
    plan.read(kService, uuid16(ftms::kFeatureUuid));
    plan.read(kService, uuid16(ftms::kSupportedResistanceRangeUuid));
    plan.read(kService, uuid16(ftms::kSupportedInclinationRangeUuid));
    plan.read(kService, uuid16(ftms::kSupportedPowerRangeUuid));
    return plan;
}

FtmsSource::Subscription FtmsSource::subscriptionAt(std::size_t index) const {
    return index < subscriptionCount_ ? subscriptions_[index] : SubCount;
}

void FtmsSource::reset() {
    SourceProtocol::reset();
    profile_ = MachineProfile::IndoorBike;
    advertisedProfileValid_ = false;
    subscriptionCount_ = options_.bikeDataOnly ? 1 : SubCount;
    for (std::size_t index = 0; index < SubCount; ++index)
        subscriptions_[index] = static_cast<Subscription>(index);
    dataSubscribedMask_ = 0;
    dataProfileSelected_ = false;
    features_ = {};
    featuresRead_ = false;
    resistanceRange_ = {};
    inclinationRange_ = {};
    powerRange_ = {};
    controlPointSubscribed_ = false;
    setControlState(ControlState::Unavailable);
    controlRequestedMs_ = 0;
    controlAttempts_ = 0;
    emulatedMode_ = EmulatedMode::None;
    emulatedTarget_ = 0.0F;
    hasLastRequestedLevel_ = false;
    lastRequestedLevel_ = kDomyosDefaultMinLevel;
    hasResistanceWrite_ = false;
    lastResistanceWriteMs_ = 0;
    hasPendingPacedLevel_ = false;
    pendingPacedLevel_ = kDomyosDefaultMinLevel;
    ergOutsideBandSinceMs_ = 0;
    recoveringControl_ = false;
    recoveryWaitingStart_ = false;
    recoveryPendingResend_ = false;
    recoveryAttempts_ = 0;
    recoveryTimerStartMs_ = 0;
    recoveryDelayMs_ = 0;
    domyosEnergyKj_ = 0.0F;
    domyosLastElapsedSec_ = 0.0F;
    domyosLastEnergyMs_ = 0;
    domyosHasEnergyTick_ = false;
}

void FtmsSource::onAdvertisement(const ble::Advertisement& advertisement, std::uint32_t) {
    if (isDomyosFtmsName(advertisement.name)) domyosBike_ = true;
    if (options_.bikeDataOnly || advertisement.ftmsServiceData.size() < 3 ||
        !(advertisement.ftmsServiceData[0] & 1U)) return;
    const unsigned types = advertisement.ftmsServiceData[1] |
                           (static_cast<unsigned>(advertisement.ftmsServiceData[2]) << 8);
    // FTMS service data: flags, then the little-endian Fitness Machine Type.
    const unsigned supported = types & 0x3FU;
    if (!supported) return;
    lastMachineTypes_ = static_cast<std::uint8_t>(supported);
    advertisedProfileValid_ = (supported & (supported - 1U)) == 0;
    if (!advertisedProfileValid_) return;
    advertisedProfile_ = supported & (1U << 0) ? MachineProfile::Treadmill :
                         supported & (1U << 1) ? MachineProfile::CrossTrainer :
                         supported & (1U << 2) ? MachineProfile::StepClimber :
                         supported & (1U << 3) ? MachineProfile::StairClimber :
                         supported & (1U << 4) ? MachineProfile::Rower : MachineProfile::IndoorBike;
    for (std::size_t index = SubBike; index < SubCount; ++index) {
        if (isDataSubscription(index) && (dataSubscribedMask_ & (1U << index)) &&
            subscriptionProfile(index) == advertisedProfile_) {
            if (profile_ != advertisedProfile_) clearSample();
            profile_ = advertisedProfile_;
            dataProfileSelected_ = true;
            return;
        }
    }
    if (!dataSubscribedMask_) profile_ = advertisedProfile_;
}

void FtmsSource::onRead(std::size_t index, const std::uint8_t* data, std::size_t length) {
    switch (index) {
        case ReadFeature: featuresRead_ = ftms::decodeFeature(data, length, features_); break;
        case ReadResistanceRange:
            ftms::decodeSupportedRange(data, length, domyosBike_ ? 1.0F : 0.1F, resistanceRange_);
            break;
        case ReadInclinationRange: ftms::decodeSupportedRange(data, length, 0.1F, inclinationRange_); break;
        case ReadPowerRange: ftms::decodeSupportedRange(data, length, 1.0F, powerRange_); break;
        default: break;
    }
}

bool FtmsSource::onConnected(std::uint32_t subscribedMask, std::uint32_t nowMs) {
    std::uint32_t identities = 0;
    for (std::size_t index = 0; index < subscriptionCount_; ++index)
        if (subscribedMask & (1U << index)) identities |= 1U << subscriptionAt(index);
    if ((identities & kDataSubscriptions) == 0) {
        setError("no FTMS data characteristic");
        return false;
    }
    dataSubscribedMask_ = identities & kDataSubscriptions;
    if (options_.bikeDataOnly) dataSubscribedMask_ &= 1U << SubBike;
    if (!dataSubscribedMask_) {
        setError("no FTMS bike data characteristic");
        return false;
    }
    dataProfileSelected_ = (dataSubscribedMask_ & (dataSubscribedMask_ - 1U)) == 0;
    for (std::size_t index = SubBike; index < SubCount; ++index) {
        if (isDataSubscription(index) && (dataSubscribedMask_ & (1U << index))) {
            profile_ = subscriptionProfile(index);
            break;
        }
    }
    if (advertisedProfileValid_) {
        for (std::size_t index = SubBike; index < SubCount; ++index)
            if (isDataSubscription(index) && (dataSubscribedMask_ & (1U << index)) &&
                subscriptionProfile(index) == advertisedProfile_) {
                profile_ = advertisedProfile_;
                dataProfileSelected_ = true;
            }
    }
    controlPointSubscribed_ = options_.allowControl && !options_.bikeDataOnly &&
                              (identities & (1U << SubControlPoint)) != 0;
    const std::uint32_t controllable = ftms::kTargetPower | ftms::kTargetResistance | ftms::kTargetInclination |
                                       ftms::kTargetIndoorBikeSimulation | ftms::kTargetSpeed;
    if (controlPointSubscribed_ && featuresRead_ && (features_.targets & controllable)) requestControl(nowMs);
    return true;
}

void FtmsSource::requestControl(std::uint32_t nowMs) {
    setControlState(ControlState::Requesting);
    controlRequestedMs_ = nowMs;
    ++controlAttempts_;
    SF_DEBUG_LOG("[FTMS-CP] Request Control attempt=%u/%u\n",
                 static_cast<unsigned>(controlAttempts_), static_cast<unsigned>(kControlAttempts));
    sendControl(ftms::encodeRequestControl());
}

void FtmsSource::setControlState(ControlState state) {
    if (controlState_ != state)
        SF_DEBUG_LOG("[FTMS-CP] state %s -> %s\n", controlStateName(controlState_), controlStateName(state));
    controlState_ = state;
}

bool FtmsSource::sendControl(const ftms::Bytes& payload) {
    const bool queued = queueWrite(kService, kControlPoint, payload, true);
#if defined(ARDUINO) && defined(DEBUG_WEB)
    if (!payload.empty())
        SF_DEBUG_LOG("[FTMS-CP] send %s (0x%02x) params=%s %s\n", opcodeName(payload[0]),
                     static_cast<unsigned>(payload[0]), debuglog::Hex(payload.data() + 1, payload.size() - 1).c_str(),
                     queued ? "queued" : "dropped: write queue full/invalid payload");
#endif
    return queued;
}

int FtmsSource::domyosMinLevel() const {
    if (!resistanceRange_.valid) return kDomyosDefaultMinLevel;
    return std::max(kDomyosDefaultMinLevel,
                    std::min(kDomyosDefaultMaxLevel, static_cast<int>(std::lround(resistanceRange_.minimum))));
}

int FtmsSource::domyosMaxLevel() const {
    if (!resistanceRange_.valid) return kDomyosDefaultMaxLevel;
    return std::max(domyosMinLevel(),
                    std::min(kDomyosDefaultMaxLevel, static_cast<int>(std::lround(resistanceRange_.maximum))));
}

bool FtmsSource::sendDomyosResistance(int level, std::uint32_t nowMs) {
    const int minLv = domyosMinLevel();
    const int maxLv = domyosMaxLevel();
    const int clamped = std::max(minLv, std::min(maxLv, level));
    lastRequestedLevel_ = clamped;
    hasLastRequestedLevel_ = true;
    if (recoveringControl_) {
        recoveryPendingResend_ = true;
        return true;
    }
    const bool queued = sendControl(ftms::encodeSetTargetResistanceUint8(clamped));
    if (queued) {
        lastResistanceWriteMs_ = nowMs;
        hasResistanceWrite_ = true;
        hasPendingPacedLevel_ = false;
    }
    return queued;
}

void FtmsSource::tick(std::uint32_t nowMs) {
    if (controlState_ == ControlState::Requesting) {
        if (nowMs - controlRequestedMs_ < kControlTimeoutMs) return;
        SF_DEBUG_LOG("[FTMS-CP] timeout Request Control attempt=%u/%u %s\n",
                     static_cast<unsigned>(controlAttempts_), static_cast<unsigned>(kControlAttempts),
                     controlAttempts_ < kControlAttempts ? "retry" : "exhausted");
        if (controlAttempts_ < kControlAttempts) {
            requestControl(nowMs);
            return;
        }
        setControlState(ControlState::Denied);
        setError("no response to FTMS Request Control");
        return;
    }

    if (recoveringControl_) {
        if (nowMs - recoveryTimerStartMs_ < recoveryDelayMs_) return;
        if (recoveryAttempts_ >= kControlAttempts) {
            recoveringControl_ = false;
            recoveryWaitingStart_ = false;
            recoveryPendingResend_ = false;
            setControlState(ControlState::Denied);
            setError("failed to recover FTMS control after 0x05");
            return;
        }
        ++recoveryAttempts_;
        recoveryWaitingStart_ = false;
        recoveryTimerStartMs_ = nowMs;
        recoveryDelayMs_ = kControlTimeoutMs;
        SF_DEBUG_LOG("[FTMS-CP] recovery Request Control attempt=%u/%u\n",
                     static_cast<unsigned>(recoveryAttempts_), static_cast<unsigned>(kControlAttempts));
        sendControl(ftms::encodeRequestControl());
        return;
    }

    if (!domyosBike_ || controlState_ != ControlState::Granted) return;

    if (hasPendingPacedLevel_ &&
        (!hasResistanceWrite_ || nowMs - lastResistanceWriteMs_ >= kResistancePacingMs)) {
        sendDomyosResistance(pendingPacedLevel_, nowMs);
        return;
    }

    if (emulatedMode_ != EmulatedMode::Power || !hasData() || nowMs - lastDataMs() > 3000 ||
        !sample_[Metric::Cadence].valid) return;

    const int minLv = domyosMinLevel();
    const int maxLv = domyosMaxLevel();
    const float rpm = sample_[Metric::Cadence].value;
    const int curLv = sample_[Metric::Resistance].valid
        ? std::max(minLv, std::min(maxLv, static_cast<int>(std::lround(sample_[Metric::Resistance].value))))
        : (hasLastRequestedLevel_ ? lastRequestedLevel_ : minLv);

    if (std::fabs(domyosPowerAt(curLv, rpm) - emulatedTarget_) <= kErgDeadbandWatts) {
        ergOutsideBandSinceMs_ = 0;
        return;
    }
    const int desired = domyosLevelForPower(emulatedTarget_, rpm, minLv, maxLv);
    if (desired == curLv) {
        ergOutsideBandSinceMs_ = 0;
        return;
    }
    if (rpm < kErgMinCadenceRpm && desired > curLv) {
        ergOutsideBandSinceMs_ = 0;
        return;
    }
    if (ergOutsideBandSinceMs_ == 0) {
        ergOutsideBandSinceMs_ = nowMs;
        return;
    }
    if (nowMs - ergOutsideBandSinceMs_ < kErgDebounceMs) return;
    if (hasResistanceWrite_ && nowMs - lastResistanceWriteMs_ < kResistancePacingMs) return;

    const int delta = std::max(-kErgMaxStepLevels, std::min(kErgMaxStepLevels, desired - curLv));
    const int nextLv = std::max(minLv, std::min(maxLv, curLv + delta));
    sendDomyosResistance(nextLv, nowMs);
    ergOutsideBandSinceMs_ = 0;
}

void FtmsSource::handleResponse(const std::uint8_t* data, std::size_t length, std::uint32_t nowMs) {
    ftms::ControlPointResponse response;
    if (!ftms::decodeControlPointResponse(data, length, response)) return;
    if (recoveringControl_) {
        if (response.requestOpcode == static_cast<std::uint8_t>(ftms::OpCode::RequestControl)) {
            if (response.result == ftms::ResultCode::Success) {
                recoveryWaitingStart_ = true;
                recoveryTimerStartMs_ = nowMs;
                recoveryDelayMs_ = kControlTimeoutMs;
                sendControl(ftms::encodeStartOrResume());
            } else if (recoveryAttempts_ >= kControlAttempts) {
                recoveringControl_ = false;
                recoveryWaitingStart_ = false;
                recoveryPendingResend_ = false;
                setControlState(ControlState::Denied);
                setError(std::string("FTMS Request Control recovery refused: ") + resultName(response.result));
            } else {
                recoveryTimerStartMs_ = nowMs;
                recoveryDelayMs_ = kRecoveryBackoffMs;
            }
            return;
        }
        if (recoveryWaitingStart_ &&
            response.requestOpcode == static_cast<std::uint8_t>(ftms::OpCode::StartOrResume)) {
            if (response.result == ftms::ResultCode::Success) {
                recoveringControl_ = false;
                recoveryWaitingStart_ = false;
                recoveryAttempts_ = 0;
                if (recoveryPendingResend_ && hasLastRequestedLevel_) {
                    recoveryPendingResend_ = false;
                    if (!hasResistanceWrite_ || nowMs - lastResistanceWriteMs_ >= kResistancePacingMs) {
                        sendDomyosResistance(lastRequestedLevel_, nowMs);
                    } else {
                        hasPendingPacedLevel_ = true;
                        pendingPacedLevel_ = lastRequestedLevel_;
                    }
                }
            } else {
                recoveryWaitingStart_ = false;
                recoveryTimerStartMs_ = nowMs;
                recoveryDelayMs_ = kRecoveryBackoffMs;
            }
            return;
        }
    }
    if (response.requestOpcode == static_cast<std::uint8_t>(ftms::OpCode::RequestControl)) {
        if (controlState_ != ControlState::Requesting) {
            SF_DEBUG_LOG("[FTMS-CP] response ignored: not requesting control\n");
            return;
        }
        if (response.result == ftms::ResultCode::Success) {
            setControlState(ControlState::Granted);
            const bool confirmedBike = options_.bikeDataOnly || dataSubscribedMask_ == (1U << SubBike) ||
                                       (advertisedProfileValid_ && advertisedProfile_ == MachineProfile::IndoorBike);
            if (profile_ == MachineProfile::IndoorBike && confirmedBike)
                sendControl(ftms::encodeStartOrResume());
        } else {
            setControlState(ControlState::Denied);
            setError(std::string("FTMS Request Control refused: ") + resultName(response.result));
        }
        return;
    }
    if (domyosBike_ && !recoveringControl_ && controlState_ == ControlState::Granted &&
        response.result == ftms::ResultCode::ControlNotPermitted) {
        recoveringControl_ = true;
        recoveryWaitingStart_ = false;
        recoveryAttempts_ = 0;
        recoveryTimerStartMs_ = nowMs;
        recoveryDelayMs_ = kRecoveryBackoffMs;
        recoveryPendingResend_ = hasLastRequestedLevel_;
        SF_DEBUG_LOG("[FTMS-CP] Domyos 0x05 control revoked; scheduling recovery\n");
        return;
    }
    if (response.result != ftms::ResultCode::Success) {
        char buffer[80];
        std::snprintf(buffer, sizeof(buffer), "FTMS op 0x%02x rejected: %s", response.requestOpcode,
                      resultName(response.result));
        setError(buffer);
    }
}

void FtmsSource::apply(const ftms::MachineData& data, std::uint32_t nowMs) {
    // Devices may split one record over several notifications ("More Data"),
    // so only the fields present in this notification are updated.
    for (std::size_t index = 0; index < kMetricCount; ++index) {
        const auto metric = static_cast<Metric>(index);
        const auto& value = data[metric];
        if (!value.valid) continue;
        // Some machines send 0 bpm when no heart rate sensor is paired.
        if (metric == Metric::HeartRate && value.value <= 0.0F) continue;
        sample_[metric] = value;
    }
    if (domyosBike_) {
        if (data[Metric::ElapsedTime].valid) {
            const float el = data[Metric::ElapsedTime].value;
            if (el + 5.0F < domyosLastElapsedSec_) domyosEnergyKj_ = 0.0F;
            domyosLastElapsedSec_ = el;
        }
        if (domyosHasEnergyTick_ && data[Metric::Power].valid) {
            const std::uint32_t dtMs = nowMs - domyosLastEnergyMs_;
            if (dtMs > 0 && dtMs <= 5000 && data[Metric::Power].value > 0.0F) {
                // Cycling mechanical work: 1 kJ ≈ 1 kcal burned (~23.9% efficiency).
                domyosEnergyKj_ += data[Metric::Power].value * (static_cast<float>(dtMs) / 1000.0F) / 1000.0F;
            }
        }
        domyosLastEnergyMs_ = nowMs;
        domyosHasEnergyTick_ = true;
        sample_[Metric::TotalEnergy] = {std::round(domyosEnergyKj_), true};
        sample_[Metric::EnergyPerHour] = {0.0F, false};
        sample_[Metric::EnergyPerMinute] = {0.0F, false};
        sample_[Metric::MetabolicEquivalent] = {0.0F, false};
    }
    touch(nowMs);
}

void FtmsSource::onNotify(std::size_t index, const std::uint8_t* data, std::size_t length, std::uint32_t nowMs) {
    const auto identity = subscriptionAt(index);
    ftms::MachineData decoded;
    bool ok = false;
    switch (identity) {
        case SubBike: ok = ftms::decodeIndoorBikeData(data, length, decoded); break;
        case SubTreadmill: ok = ftms::decodeTreadmillData(data, length, decoded); break;
        case SubCrossTrainer: ok = ftms::decodeCrossTrainerData(data, length, decoded); break;
        case SubRower: ok = ftms::decodeRowerData(data, length, decoded); break;
        case SubStepClimber: ok = ftms::decodeStepClimberData(data, length, decoded); break;
        case SubStairClimber: ok = ftms::decodeStairClimberData(data, length, decoded); break;
        case SubControlPoint:
#if defined(ARDUINO) && defined(DEBUG_WEB)
            logResponse(data, length);
#endif
            if (options_.allowControl) handleResponse(data, length, nowMs);
            else SF_DEBUG_LOG("[FTMS-CP] response ignored: control disabled\n");
            return;
#if defined(ARDUINO) && defined(DEBUG_WEB)
        case SubMachineStatus:
            return;
#endif
        default:
            SF_DEBUG_LOG("[FTMS-IN] dropped: unknown subscription index=%u\n", static_cast<unsigned>(index));
            return;
    }
#if defined(ARDUINO) && defined(DEBUG_WEB)
    logMachineData(identity, data, length, decoded, ok);
#endif
    if (ok) {
        if (options_.bikeDataOnly && identity != SubBike) {
            SF_DEBUG_LOG("[FTMS-IN] dropped: bike-only source\n");
            return;
        }
        if (dataSubscribedMask_ && !(dataSubscribedMask_ & (1U << identity))) {
            SF_DEBUG_LOG("[FTMS-IN] dropped: unsubscribed characteristic\n");
            return;
        }
        if (dataProfileSelected_ && subscriptionProfile(identity) != profile_) {
            SF_DEBUG_LOG("[FTMS-IN] dropped: profile mismatch (selected=%s)\n", machineProfileName(profile_));
            return;
        }
        profile_ = subscriptionProfile(identity);
        dataProfileSelected_ = true;
        apply(decoded, nowMs);
    }
}

float FtmsSource::clampTo(const ftms::SupportedRange& range, float value) const {
    if (!range.valid) return value;
    if (value < range.minimum) return range.minimum;
    if (value > range.maximum) return range.maximum;
    return value;
}

bool FtmsSource::control(const ControlRequest& request, std::uint32_t nowMs) {
    if (controlState_ != ControlState::Granted || !std::isfinite(request.value)) return false;
    const std::uint32_t targets = features_.targets;
    switch (request.control) {
        case Control::Power:
            if (targets & ftms::kTargetPower)
                return sendControl(ftms::encodeSetTargetPower(clampTo(powerRange_, request.value)));
            if (domyosBike_ && (targets & ftms::kTargetResistance)) {
                emulatedMode_ = EmulatedMode::Power;
                emulatedTarget_ = request.value;
                ergOutsideBandSinceMs_ = 0;
                const float rpm = (sample_[Metric::Cadence].valid && sample_[Metric::Cadence].value >= 30.0F)
                    ? sample_[Metric::Cadence].value : 80.0F;
                return sendDomyosResistance(
                    domyosLevelForPower(request.value, rpm, domyosMinLevel(), domyosMaxLevel()), nowMs);
            }
            return false;
        case Control::Resistance: {
            if (!(targets & ftms::kTargetResistance)) return false;
            if (domyosBike_) {
                emulatedMode_ = EmulatedMode::None;
                ergOutsideBandSinceMs_ = 0;
                const int level = percentToLevel(request.value, domyosMinLevel(), domyosMaxLevel());
                return sendDomyosResistance(level, nowMs);
            }
            // The core works in 0..100 %; map onto the advertised device range.
            float level = request.value;
            if (resistanceRange_.valid)
                level = resistanceRange_.minimum +
                        request.value / 100.0F * (resistanceRange_.maximum - resistanceRange_.minimum);
            return sendControl(ftms::encodeSetTargetResistance(clampTo(resistanceRange_, level)));
        }
        case Control::Incline:
            if (targets & ftms::kTargetInclination)
                return sendControl(ftms::encodeSetTargetInclination(clampTo(inclinationRange_, request.value)));
            if (targets & ftms::kTargetIndoorBikeSimulation)
                return sendControl(ftms::encodeIndoorBikeSimulation(request.value));
            if (domyosBike_ && (targets & ftms::kTargetResistance)) {
                emulatedMode_ = EmulatedMode::Incline;
                emulatedTarget_ = request.value;
                ergOutsideBandSinceMs_ = 0;
                const int level = domyosLevelForGrade(request.value, domyosMinLevel(), domyosMaxLevel());
                if (!hasResistanceWrite_ || nowMs - lastResistanceWriteMs_ >= kResistancePacingMs)
                    return sendDomyosResistance(level, nowMs);
                hasPendingPacedLevel_ = true;
                pendingPacedLevel_ = level;
                return true;
            }
            return false;
        case Control::Speed:
            if (!(targets & ftms::kTargetSpeed)) return false;
            return sendControl(ftms::encodeSetTargetSpeed(request.value));
        default: return false;
    }
}

TrainerCapabilities FtmsSource::capabilities() const {
    TrainerCapabilities capabilities;
    capabilities.metrics = observedMetrics();
    if (controlState_ != ControlState::Granted) return capabilities;
    const std::uint32_t targets = features_.targets;
    const bool domyosEmulated = domyosBike_ && (targets & ftms::kTargetResistance);
    capabilities.setControl(Control::Power, (targets & ftms::kTargetPower) || domyosEmulated);
    capabilities.setControl(Control::Resistance, targets & ftms::kTargetResistance);
    capabilities.setControl(Control::Incline,
                            (targets & (ftms::kTargetInclination | ftms::kTargetIndoorBikeSimulation)) || domyosEmulated);
    capabilities.setControl(Control::Speed, targets & ftms::kTargetSpeed);
    return capabilities;
}

}  // namespace protocols
}  // namespace smartfitness
