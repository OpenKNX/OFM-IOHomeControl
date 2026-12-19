#include "protocol/IoHomeOneWayEstimate.h"
#include "protocol/IoHomeAdelis.h"
#include "protocol/IoHomeAtlanticRead.h"
#include "protocol/IoHomeApplianceReadings.h"
#include "protocol/IoHomeForeignActivity.h"
#include "protocol/IoHomeProductRuntime.h"
#include "protocol/IoHomePhysicalBounds.h"
#pragma once
#include "protocol/IoHomePredictedEnd.h"
#include "protocol/IoHomePilotWire.h"
#include "protocol/IoHomeOptimisticPosition.h"
#include "protocol/IoHomeLimitation.h"
#include "protocol/IoHomeBattery.h"
#include "protocol/IoHomeDiagnosticStatus.h"
#include "protocol/IoHomeDeviceEvent.h"
#include "protocol/IoHomeLocalSensorEvent.h"
#include "protocol/IoHomeHeatingRegisters.h"
#include <vector>
#include "OpenKNX.h"
#include "knxprod.h"
#include "protocol/IoHomeCommands.h"
#include "protocol/IoHomeProfileRegistry.h"

#include "protocol/IoHomeSequence.h"

class IoHomeController;

class IoHomecontrolChannel : public OpenKNX::Channel
{
public:
  enum class SceneAction : uint8_t
  {
    Position = 0,
    Favorite = 1,
    Ventilation = 2,
  };

  static constexpr uint8_t kMaxSceneCount = 10;

  IoHomecontrolChannel(uint8_t iIndex, IoHomeController &iController);

  const std::string name() override;
  void setup() override;
  void loop() override;

  void processProductValueInputKo(uint8_t index,GroupObject &ko);
  void processProfileInputKo(uint8_t index, GroupObject &ko);
  void onProfileParameterFeedback(uint8_t index, uint16_t raw);
  void updateProfileParameterValidity();
  void requestProfileParameterStatus();
  bool profileObjectsActive() const;
  bool sendTwoWayMovement(uint8_t position);
  void processMovementModeInputKo(GroupObject &ko);
  uint8_t movementExecuteProfile() const;
  void processProductInputKo(uint8_t index,GroupObject &ko);
  void publishProductState();
  uint32_t mProductPublishedGeneration=0;
  bool mProductPublishedValid=false;
  bool limitationEnabled() const;
  bool rainOverrideQualified() const;
  bool limitationKoValid() const;
  void printLimitationStatus();
  void updateLimitationStatus();
  void updateManualMode();
  void updateAutomationLock();
  bool automationPriorityPollingEnabled();
  void processAutomaticPosition(GroupObject &ko);
  bool favoriteStoreQualified()const;
  bool favoriteSuneaQualified() const;
  void processFavoriteInput(uint8_t index,GroupObject &ko);
  void updateFavoriteFeedback();
  uint32_t mFavoritePublishedTicket=0;
  uint8_t mFavoritePublishedStatus=255;
  uint32_t mOneWayTiltRevision = 0;
  uint8_t mOneWayTiltAngle = 0xFF, mOneWayTiltPublished = 0xFF;
  bool mOneWayTiltFeedbackPublished = false;
  bool mAutomationPublished=false,mAutomationValid=false,mAutomationValue=false,mAutomationValidityPublished=false;
  bool mManualPublished=false,mManualValid=false,mManualValue=false,mManualValidityPublished=false;
  void processInputKo(uint8_t iIoIndex, GroupObject &iKo);
  bool restoreLastKnownStateAfterStartup();

  // Callbacks from controller when radio responses arrive
  bool mHeatingConfigSeen=false,mHeatingWasEnabled=false;
  uint16_t mHeatingConfiguredPoll=0;
  uint8_t mHeatingSelectedModel=0xFF;
  void syncHeatingConfiguration();
  IoHomeAdelis::HeatingModel selectedHeatingModel()const {
#ifdef ParamHTG_cModel
    const auto model=ParamHTG_cModel;return ParamHTG_cEnabled&&model<=2?static_cast<IoHomeAdelis::HeatingModel>(model):IoHomeAdelis::HeatingModel::Unknown;
#else
    return IoHomeAdelis::HeatingModel::Unknown;
#endif
  }
  bool privateHeatingEnabled() const;
  IoHomeApplianceReadings::Model applianceModel() const;
  void publishApplianceReading(IoHomeApplianceReadings::Field field, int64_t value);
  void publishApplianceValidity(uint32_t valid);
  bool naiaControlEnabled() const;
  void processNaiaControlInput(uint8_t index, GroupObject &ko);
  void publishNaiaControlStatus(uint8_t status);
  void processAllureForecastInput(uint8_t index, GroupObject &ko);
  bool agiliaHomeAwayEnabled() const;
  void onHomeAwayCommandStatus();
  void processHomeAwayInputKo(uint8_t index,GroupObject &ko);
  void processHeatingInputKo(uint8_t index,GroupObject &ko);
  void invalidateHeatingFeedback();
  void onHeatingValue(uint16_t reg,const IoHomeHeating::Value &value);
  void onPositionFeedback(float iPositionPercent);
  void updateOneWayEstimate();
  bool oneWayEstimateEnabled();
  void onOtherOneWayCommand(){mOneWayEstimate.otherCommand();mOneWayTiltAngle=0xFF;}
  void onLinkedOneWayPress(){mOneWayEstimate.invalidate();mOneWayTiltAngle=0xFF;}
  void onOneWayTiltResult(uint8_t angle);
  void processOneWayTiltInput(GroupObject &ko);
  void updateOneWayTiltFeedback();
  IoHomeOneWayEstimate mOneWayEstimate{};
  uint32_t mEstimateOwner=0;
  uint8_t mEstimateOwnerKey[16]{};
  bool mOneWayEstimatePublished=false,mOneWayValidPublished=false,mOneWayLastValid=false;
  uint8_t mOneWayLastPercent=255;
  uint32_t productContextRevision() const {return mProductContextRevision;}
  void invalidateProductContext() {mLeftExecuteUnanswered=false;mConfirmsExecute=false;mOneWayEstimate.invalidate();mWindowMainOnly=false;clearStatusPollTracking();invalidateHeatingFeedback();mOptimisticPosition={};invalidateBattery();clearLastDeviceEvent();mProfileReceivedMask=0;mRequestedSpeedIndex=0;mProductRuntime.invalidate();mPhysicalBounds.invalidate();mProductContextRevision=mProductContextRevision==0xFFFFFFFF?0:mProductContextRevision?mProductContextRevision+1:0;}
  IoHomePhysicalBounds &physicalBounds(){return mPhysicalBounds;}
  const IoHomePhysicalBounds &physicalBounds()const{return mPhysicalBounds;}
  IoHomeProductRuntime &productRuntime() {return mProductRuntime;}
  const IoHomeProductRuntime &productRuntime() const {return mProductRuntime;}
  void onTargetPositionFeedback(float iTargetPositionPercent);
  void onStatusUpdate(bool iIsMoving);
  void onSlatFeedback(float iSlatPercent);
  void onScalarFeedback(float iPercent);
  void onVelocityFeedback(ParameterSemantic iSemantic, float iPercent);
  void onDeviceName(const char *iName, uint8_t iLen);
  void onPostPairEnrichmentResponse(IoHomeCommand iResponse,
                                    const uint8_t *iData, uint8_t iDataLen);
  void onGeneralInfo3Requested();
  void onGeneralInfo3Failure(IoHomeGeneralInfo3Outcome iOutcome,
                             const uint8_t *iData = nullptr, uint8_t iDataLen = 0);
  void clearProductIdentityEvidence();
  void restoreProductIdentityEvidence(const IoHomeProductIdentityEvidence &iEvidence);
  const IoHomeProductIdentityEvidence &getProductIdentityEvidence() const;
  IoHomeProductSignature getGeneralInfo1ProductSignature() const;
  const char *getDeviceName() const;
  void onProtocolIdentity(uint32_t iIoAddress,
                          const IoHomeProtocolIdentity &iIdentity);
  void clearProtocolIdentity();
  bool hasProtocolIdentity() const;
  uint32_t getIoAddress() const;
  const IoHomeProtocolIdentity &getProtocolIdentity() const;
  const IoHomeProfileDescriptor *getEffectiveProfileDescriptor() const;
  bool setWindowMainOnly(bool enabled) {
    if(enabled&&(!mPaired||mIs1W||!mProtocolIdentity.valid||mProtocolIdentity.ioAddress!=mNodeId||
       mProtocolIdentity.manufacturerId!=uint8_t(IoHomeManufacturer::Velux)||mProtocolIdentity.profile!=4||mProtocolIdentity.subProfile>1))return false;
    mWindowMainOnly=enabled;return true;
  }
  bool isMoving()const{return mIsMoving;}
  bool windowMainOnly() const {
    const auto *p=getEffectiveProfileDescriptor();
    return mWindowMainOnly&&mPaired&&!mIs1W&&mProtocolIdentity.valid&&mProtocolIdentity.ioAddress==mNodeId&&
       mProtocolIdentity.manufacturerId==uint8_t(IoHomeManufacturer::Velux)&&mProtocolIdentity.profile==4&&mProtocolIdentity.subProfile<=1&&
       p&&p->profile==4&&p->subProfile==mProtocolIdentity.subProfile;
  }
  uint8_t selectedWindowTravelSpeed()const {
#ifdef ParamMVS_cWindowTravelSpeed
    const auto *profile=getEffectiveProfileDescriptor();
    if(!ParamBASE_ModuleEnabled_MVS||!mPaired||mIs1W||!mProtocolIdentity.valid||!mProtocolIdentity.fullMetadata||
       mProtocolIdentity.ioAddress!=mNodeId||mProtocolIdentity.manufacturerId!=1||mProtocolIdentity.profile!=4||
       mProtocolIdentity.subProfile>1||mProtocolIdentity.nodeClass!=IoHomeNodeClass::Actuator||
       !profile||profile->profile!=4||profile->subProfile!=mProtocolIdentity.subProfile)return 0;
    return ParamMVS_cWindowTravelSpeed<=3?ParamMVS_cWindowTravelSpeed:0;
#else
    return 0;
#endif
  }
  bool garageEndpointsOnly() const;
  void setManualProfileOverride(uint16_t iPackedType);
  IoHomeGenericCapabilities getProfileCapabilities() const;
  bool allowsActuatorControls() const;
  void onBatteryLevel(uint8_t iPercent);
  void publishDiagnosticStatus(IoHomeDiagnosticStatus::Model model,
                               IoHomeDiagnosticStatus::Signal signal, int32_t value);
  uint8_t batteryMonitoring() const;
  uint8_t batteryDiagnosticMode() const;
  void invalidateBattery();
  void onBatteryStatus(uint8_t status,uint8_t command);
  void onBatteryError(uint8_t code,uint8_t command);
  void onBatteryObject(uint8_t provider,uint16_t object,const uint8_t *data,unsigned length);
  void onBatteryEventRaw(const IoHomeFrame &frame);
  void onBatteryPrivate(uint8_t function,const IoHomeFrame &frame,int rssi,uint8_t frequency,uint32_t responseUs);
  void printBatteryStatus();
  void updateBatteryKo();
  const IoHomeBatteryInfo &batteryInfo()const{return mBatteryInfo;}
  // Called only by the controller after the saved inbound frame's proof passes.
  bool onAuthenticatedDeviceEvent(const IoHomeFrame &frame,uint8_t frequency,uint32_t received,uint32_t verified) {
    if(!mPaired||mIs1W||frame.getSrcNodeId()!=mNodeId||!mLastDeviceEvent.record(frame,frequency,received,verified))return false;
    mLastLocalSensor.record(frame,frequency,received,verified);return true;
  }
  const IoHomeDeviceEvent &lastDeviceEvent()const{return mLastDeviceEvent;}
  const IoHomeLocalSensorSample &lastLocalSensorSample()const{return mLastLocalSensor;}
  void clearLastDeviceEvent(){mLastDeviceEvent.clear();mLastLocalSensor.clear();}
  void printLastDeviceEvent();
  void printLocalSensorSample();

  void onEstimate(uint16_t iSeconds,uint8_t execution=IoHomeExecutionState::Unknown);
  void onTrustedMotionStatus(bool moving) {mTrustedPollMoving=moving&&mPollTrackingDeadlineMs!=0;}
  void onStatusExpected();
  void onStatusPollFailed(bool iAfterChallenge, bool iSingleAttempt=true);
  void onStatusPollDeferred(uint32_t iDelayMs, bool iRfDenied);
  uint32_t statusPollEpoch() const { return mPollTrackingDeadlineMs; }
  void onCommandExchangeResult(IoHomeCommand iCommand, uint8_t iParam,
                               IoHomeCommandExchangeResult iResult,uint32_t generation=0);
  void observe2WMovingStatus(bool iIsMoving);
  uint32_t twoWayMovingEvidenceGeneration() const { return m2WMovingEvidenceGeneration; }
  void onUnanswered2WWake(uint32_t iExchangeStartMs, uint32_t iGeneration);
  bool confirmsExecute() const;
  bool acceptsEstimatedStop(uint32_t generation);
  bool mayConfirmExecute()const{return mConfirmsExecute||!mLeftExecuteUnanswered;}
  void markUnansweredExecuteResend(){if(!mConfirmsExecute)mLeftExecuteUnanswered=true;}
  bool mLeftExecuteUnanswered=false;
  TwoWayWakeBelief twoWayWakeBeliefAt(uint32_t iNowMs, bool iStopCommand = false) const;
  bool twoWayLastHeardAgeAt(uint32_t iNowMs, uint32_t &oAgeMs) const;
  bool hasStopSettlePollPending() const;
  void onExchangeTimeout(bool iAuthenticatedUnconfirmed);
  void onRssiUpdate(uint8_t iScaledPercent);
  void logStatusSummary(float iCurrentPositionPercent, bool iHasCurrentPosition,
                        float iTargetPositionPercent, bool iHasTargetPosition,
                        bool iIsMoving);

  // Get estimated current position during travel (linear interpolation)
  float estimateCurrentPosition() const;
  uint16_t exchangeTimeoutCount() const;
  uint16_t unconfirmedExchangeCount() const;

  // Pairing data
  bool isPaired() const;
  // 1W has no peer node id, so a 1W channel is usable once its enrollment burst
  // was transmitted; 2W requires an actually paired actuator node.
  bool isOneWayEnrolled() const;
  void setOneWayEnrolled(bool iEnrolled);
  bool isOperational() const;
  void setNodeId(uint32_t iNodeId);
  uint32_t getNodeId() const;
  void setEncryptionKey(const uint8_t *iKey);
  const uint8_t *getEncryptionKey() const;
  void setLowPower2W(bool iLowPower);
  void clearLearnedLowPower2W();
  bool isLowPower2W() const;
  bool hasLearnedLowPower2W() const;
  void setConfigured2WPowerClass(TwoWayPowerClass iPowerClass);
  TwoWayPowerClass getConfigured2WPowerClass() const;
  void setConfigured2WDiscoverConfirmMode(PairingDiscoverConfirmMode iMode);
  PairingDiscoverConfirmMode getConfigured2WDiscoverConfirmMode() const;
  void setConfigured2WKeyInitDelay(uint16_t iDelayMs);
  uint16_t getConfigured2WKeyInitDelay() const;
  bool effectiveLowPower2W() const;
  static const char *twoWayPowerClassName(TwoWayPowerClass iPowerClass);
  void setConfigured2WDiscoverySettings(const TwoWayDiscoverySettings &iSettings);
  const TwoWayDiscoverySettings &getConfigured2WDiscoverySettings() const;

  // Challenge tracking for HMAC verification of responses
  void setLastChallenge(const uint8_t *iChallenge);
  const uint8_t *getLastChallenge() const;

  // 1W protocol state
  uint16_t getSequence1W() const;
  uint16_t getReservedSequence1W() const;
  void setSequence1W(uint16_t iSeq);
  void setReservedSequence1W(uint16_t iSeq);
  uint16_t incrementSequence1W();
  uint16_t incrementSequence1W(bool iForceReserve, bool &oFlashSaveRequired, bool noWrap = false);
  void setOneWayControllerNodeId(uint32_t iNodeId);
  uint32_t getOneWayControllerNodeId() const;
  void setOneWayControllerKey(const uint8_t *iKey);
  const uint8_t *getOneWayControllerKey() const;
  void setOneWayControllerManufacturer(uint8_t iManufacturer);
  uint8_t getOneWayControllerManufacturer() const;
  uint8_t getConfigured1WManufacturer() const;
  bool hasOneWayControllerIdentity() const;
  void setConfigured1WProfileChannel(uint8_t iChannelIndex);
  uint8_t getConfigured1WProfileChannel() const;
  bool is1W() const;
  void setIs1W(bool iIs1W);
  void setConfigured1WTargetNodeId(uint32_t iNodeId);
  uint32_t getConfigured1WTargetNodeId() const;
  void setConfigured1WBroadcastType(uint8_t iBroadcastType);
  uint8_t getConfigured1WBroadcastType() const;
  bool oneWayWhiteLedFastEnabled() const;
  bool oneWayExteriorTiltEnabled() const;
  void setConfigured1WAcei(uint8_t iAcei);
  uint8_t getConfigured1WAcei() const;
  void setConfigured2WAcei(uint8_t iAcei);
  uint8_t getConfigured2WAcei() const;
  void setConfigured1WEnrollmentMac(bool iEnabled);
  bool getConfigured1WEnrollmentMac() const;
  bool guardedOneWayEnrollment()const {
#ifdef ParamIOHC_cOneWayProgGuard
    return ParamIOHC_cOneWayProgGuard;
#else
    return false;
#endif
  }
  void setConfigured1WEnrollmentFinalizer(OneWayEnrollmentFinalizer iFinalizer);
  OneWayEnrollmentFinalizer getConfigured1WEnrollmentFinalizer() const;
  void setConfigured1WExecuteDestinationPolicy(OneWayExecuteDestinationPolicy iPolicy);
  OneWayExecuteDestinationPolicy getConfigured1WExecuteDestinationPolicy() const;
  void setConfigured1WEnrollmentDestinationPolicy(OneWayEnrollmentDestinationPolicy iPolicy);
  OneWayEnrollmentDestinationPolicy getConfigured1WEnrollmentDestinationPolicy() const;
  void setConfigured1WEnrollmentClassMask(uint8_t iMask);
  uint8_t getConfigured1WEnrollmentClassMask() const;
  void setConfigured1WPowerClass(OneWayPowerClass iPowerClass);
  OneWayPowerClass getConfigured1WPowerClass() const;
  bool requestStatus();
  IoHomeFollowUpDecision scheduleStatusPoll(uint32_t iDelayMs, bool foreignActivity=false);
  IoHomeFollowUpDecision scheduleRemoteStopPoll(uint32_t delayMs);

  // Lock control (P2)
  void setLocked(bool iLocked);
  bool isLocked() const;

  // Error status (P2)
  void setErrorStatus(uint8_t iStatus);
  uint8_t getErrorStatus() const;

  // Scene data (P3)
  void setScenePosition(uint8_t iScene, uint8_t iPosition);
  uint8_t getScenePosition(uint8_t iScene) const;
  void setSceneAction(uint8_t iScene, SceneAction iAction);
  SceneAction getSceneAction(uint8_t iScene) const;
  void setSceneSlat(uint8_t iScene, uint8_t iSlatPosition);
  uint8_t getSceneSlat(uint8_t iScene) const;

private:
  IoHomeController &mController;
  IoHomeLimitationPublication mLimitationPublication{};
  uint32_t mLimitationPollMs=0,mLimitationPollRevision=0;
  bool mLimitationPolled=false;
  uint32_t mNodeId = 0;           // 3-byte (24-bit) remote device address
  uint8_t mEncKey[16] = {};       // AES-128 encryption key
  uint8_t mLastChallenge[6] = {}; // challenge sent with last authenticated command
  bool mPaired = false;
  bool mLowPower2W = false;         // Unknown 2W devices default to always-alive
  bool mHasLearnedLowPower2W = false;
  TwoWayPowerClass mConfigured2WPowerClass = TwoWayPowerClass::Automatic;
  PairingDiscoverConfirmMode mConfigured2WDiscoverConfirmMode = PairingDiscoverConfirmMode::Send;
  uint16_t mConfigured2WKeyInitDelay = 300;
  TwoWayDiscoverySettings mConfigured2WDiscoverySettings{};
  bool mOneWayEnrolled = false;     // 1W enrollment burst was transmitted successfully
  uint8_t mProfileReceivedMask = 0;
  uint8_t mProfilePublishedMask = 0;
  uint32_t mProfileReceivedAt[5] = {};
  uint8_t mRequestedSpeedIndex = 0;
  uint16_t mRequestedSpeedRaw = 0;
  uint8_t mMovementMode = 0;        // 0=normal, 1=slow/silent, 2=fast
  uint16_t mSequence1W = 0;         // 1W last used sequence counter
  uint16_t mReservedSequence1W = 0; // highest sequence persisted/reserved ahead in flash
  uint32_t mOneWayControllerNodeId = 0;
  uint8_t mOneWayControllerKey[16] = {};
  uint8_t mOneWayControllerManufacturer = 2;  // Somfy
  uint8_t mConfigured1WManufacturer = 0;      // 0 = keep persistent profile value
  uint8_t mConfigured1WProfileChannel = 0xFF; // 0xFF = own profile
  bool mIs1W = false;                         // true if channel uses 1W protocol
  uint32_t mConfigured1WTargetNodeId = 0;
  uint8_t mConfigured1WBroadcastType = 0;
  uint8_t mConfigured1WAcei = 0; // 0 = derive ACEI from the controller-profile manufacturer
  uint8_t mConfigured2WAcei = IOHC_ACEI_DEFAULT;
  bool mConfigured1WEnrollmentMac = false;
  OneWayEnrollmentFinalizer mConfigured1WEnrollmentFinalizer = OneWayEnrollmentFinalizer::Automatic;
  OneWayExecuteDestinationPolicy mConfigured1WExecuteDestinationPolicy = OneWayExecuteDestinationPolicy::Automatic;
  OneWayEnrollmentDestinationPolicy mConfigured1WEnrollmentDestinationPolicy = OneWayEnrollmentDestinationPolicy::Automatic;
  uint8_t mConfigured1WEnrollmentClassMask = 0; // 0 = captured VELUX default (all three)
  OneWayPowerClass mConfigured1WPowerClass = OneWayPowerClass::Automatic;
  IoHomeOptimisticPosition mOptimisticPosition;
  float mCurrentPosition = 0.0f;
  float mCurrentSlat = 0.0f;
  float mCurrentVelocity = 0.0f;
  bool mIsMoving = false;
  bool mHas2WHeardEvidence = false;
  bool mHas2WMovingEvidence = false;
  uint32_t m2WMovingEvidenceGeneration = 0;
  bool mConfirmsExecute = false; // runtime evidence: peer has closed an Execute exchange
  uint32_t mLast2WHeardMs = 0;
  uint32_t mLast2WMovingEvidenceMs = 0;
  bool mStopSettlePollPending = false;
  IoHomePredictedEnd mPredictedEnd;
  bool mPredictedEndSettling=false;
  bool servicePredictedEnd(uint32_t now,bool paused);
  bool mStatusExpected = false; // device will auto-send StatusUpdate while tracking
  IoHomeBatteryInfo mBatteryInfo;
  bool mWindowMainOnly=false;
  IoHomeDeviceEvent mLastDeviceEvent;
  IoHomeLocalSensorSample mLastLocalSensor;
  bool mBatteryAlarmPublished = false; // current context; independent of cached KNX value
  struct BatteryObject {std::vector<uint8_t> data;uint32_t timestampMs=0;};
  BatteryObject mBatteryObjects[5]; // allocation only after explicit diagnostics
  struct BatteryPrivate {bool valid=false;uint8_t command=0,length=0,data[IOHC_FRAME_MAX_DATA]{};uint32_t timestampMs=0;};
  BatteryPrivate mBatteryPrivate[2],mBatteryEvent;
  uint8_t mBatteryLevel = 0xFF; // 0xFF = unknown, 0-100 = percent
  IoHomeAtlanticRead::AllureForecastInputs mAllureForecast;
  bool mLocked = false;         // P2: channel lock
  uint8_t mErrorStatus = 0;     // P2: error status enum (0=OK)
  uint8_t mLastRssi = 0;        // P1: scaled RSSI 0-100%

  // Blind travel-time position estimation
  float mTargetPosition = 0.0f;
  uint32_t mTravelStartTime = 0;
  uint32_t mTravelDurationMs = 0;
  float mTravelStartPosition = 0.0f;

  struct StopTravelSnapshot
  {
    bool valid = false;
    bool moving = false;
    float targetPosition = 0.0f;
    float travelStartPosition = 0.0f;
    uint32_t travelStartTime = 0;
    uint32_t travelDurationMs = 0;
  } mStopTravelSnapshot;

  uint16_t mExchangeTimeoutCount = 0;
  uint16_t mUnconfirmedExchangeCount = 0;

  uint32_t mStatusPollTimer = 0;
  uint32_t mRfPollRetryAtMs=0;
  bool mRfPollWaiting=false;
  uint32_t mNextStatusPollMs = 0;
  uint32_t mPollTrackingDeadlineMs = 0;
  bool mSingleFollowUpPollPending = false;
  uint8_t mStatusPollFailures = 0;
  uint8_t mAuthPollFailures = 0;
  bool mObservedPositiveRemaining=false,mTrustedPollMoving=false;
  uint8_t mMovingPollMisses=0,mPollTrackingReason=1;
  char mDeviceName[21] = {}; // max 20 chars + null terminator
  uint16_t mProfile = 0;
  uint8_t mSubProfile = 0;
  uint32_t mIoAddress = 0;
  IoHomeProtocolIdentity mProtocolIdentity{};
  uint32_t mProductContextRevision=1;
  IoHomeProductRuntime mProductRuntime;
  IoHomePhysicalBounds mPhysicalBounds;
  uint16_t mManualPackedProfile = 0;
  IoHomeProductIdentityEvidence mProductIdentityEvidence{};

  // P3: Scene position data (10 ETS-backed scenes x 1 byte, 0xFF = not set)
  uint8_t mScenePositions[kMaxSceneCount] = {};
  SceneAction mSceneActions[kMaxSceneCount] = {};
  uint8_t mSceneSlats[kMaxSceneCount] = {};

  void sendPositionCommand(float iPercent, uint8_t iSlatPercent = 0xFF);
  void sendUpDown(bool iDown);
  void sendStop();
  void sendFavorite();
  void sendSlatCommand(float iPercent);
  void sendVentilationPosition();
  void requestStatusPrivate();
  bool requestStatus(bool iTrackedPoll, bool iManual=false);
  void publishPositionFeedback(float iPositionPercent, bool iLogMessage);
  void logTrackingEvent(const char *reason);
  void startStatusPollTracking(uint32_t iDelayMs);
  void clearStatusPollTracking();
  uint32_t configuredStatusPollIntervalMs() const;
  uint32_t defaultTrackedStatusPollDelayMs() const;
  bool isStatusPollTrackingActive(uint32_t iNowMs) const;
  void startTravelEstimation(float iTargetPositionPercent);
  void stopTravelEstimation(bool iPublishPosition);
  void clearStopTravelSnapshot();
  void restoreStopTravelSnapshot();
  void updateEstimatedPosition();
  float configuredOpeningTimeSeconds() const;
  float configuredClosingTimeSeconds() const;

  // P3 handlers
  void handleSceneRecall(uint8_t iScene);
  void handleSceneControl(uint8_t iControl);
  void handleWindAlarm(bool iAlarm);
  void handleStepStop(bool iDown);
  uint8_t getConfiguredSceneCount() const;
  void loadSceneConfiguration();
  float sceneToDevicePosition(uint8_t iScenePosition) const;
  uint8_t sceneToDeviceSlat(uint8_t iSceneSlat) const;
  uint8_t currentPositionToSceneValue() const;
  uint8_t currentSlatToSceneValue() const;
  bool storeSceneStateToEts(uint8_t iSceneIndex, uint8_t iScenePosition, uint8_t iSceneSlat);

  bool isOnOffDeviceType() const;
  bool isDimmableLight() const;
  bool isLockDeviceType() const;
  bool isTiltCapableDeviceType() const;
  bool isBinaryDeviceType() const;
  uint8_t effectiveDeviceType() const;
  void publishBinaryStatus();

  GroupObject &getKo(uint8_t iIoIndex);
  const std::string logPrefix() override;
};
