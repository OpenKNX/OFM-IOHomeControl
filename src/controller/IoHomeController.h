#include "../protocol/IoHomeNaiaControl.h"
#include "../protocol/IoHomeApplianceReadings.h"
#include "../protocol/IoHomeFavorite.h"
#include "../protocol/IoHomeDiagnosticArray.h"
#include "../protocol/IoHomeAutomationLock.h"
#include "../protocol/IoHomeSensorSubscription.h"
#include "../protocol/IoHomeForeignActivity.h"
#include "../protocol/IoHomeManagementCodecs.h"
#include "../protocol/IoHomeObjectTransfer.h"
#include "../protocol/IoHomeDynamicActuator.h"
#include <vector>
#include <memory>
#include <new>
#include "../protocol/IoHomeDurableReservation.h"
#include "../protocol/IoHomeReceiveConfiguration.h"
#pragma once
#include "../radio/IoHomeAirtime.h"
#include "../radio/IoHomeRxHold.h"
#include "../protocol/IoHomeOneWayInbox.h"
#include "../protocol/IoHomeExecutionState.h"
#include "../radio/IoHomeTransmitIntent.h"
#include "../radio/IoHomeDutyBudget.h"
#include "../radio/IoHomeRfAccessPolicy.h"
#include "../protocol/IoHomeBatteryDiagnostics.h"
#include "../protocol/IoHomeRadioPolicy.h"
#include "../radio/IoHomeAdaptiveCca.h"
#include "../protocol/IoHomeRadioDiversity.h"
#include "../protocol/IoHomeTransactionTiming.h"
#include "../protocol/IoHomeLimitation.h"
#include "../protocol/IoHomeRainLimitation.h"
#include "../protocol/IoHomeCollisionEvidence.h"
#include "../protocol/IoHomeAlfeaRead.h"
#include "../protocol/IoHomeNaiaRead.h"
#include "../protocol/IoHomeAttemptPlan.h"
#include "../protocol/IoHomeSmlExecution.h"
#include "../protocol/IoHomePilotWire.h"
#include "../protocol/IoHomeRepeatSafety.h"
#include "../protocol/IoHomeControllerKeyImport.h"
#include "../protocol/IoHomeVerificationEvidence.h"
#include "../protocol/IoHomeStatusAttribution.h"
#include "../protocol/IoHomeSessionPolicy.h"
#include "../protocol/IoHomeResponseDescriptor.h"
#include "../radio/Radio.h"
#include "../radio/IoHomeRadioTiming.h"
#include "../protocol/IoHomeFrame.h"
#include "../protocol/IoHomeCrypto.h"
#include "../protocol/IoHomeCommands.h"
#include "../protocol/IoHomeHeatingRegisters.h"
#include "../protocol/IoHomeAtlanticRead.h"
#include "../protocol/IoHomeProfileRegistry.h"
#include <stdint.h>
#include <string>

#define IOHC_CMD_QUEUE_SIZE 8
#define IOHC_EXCHANGE_MAX_ATTEMPTS 3
#define IOHC_MAX_RETRIES (IOHC_EXCHANGE_MAX_ATTEMPTS - 1)
#define IOHC_TX_TIMEOUT_MS 500
#define IOHC_RX_TIMEOUT_MS 400
#define IOHC_RX_FINAL_TIMEOUT_MS 500
#define IOHC_RETRY_GAP_MS 250
#define IOHC_UNCONFIRMED_EXECUTE_RETRY_GAP_MS 750
#define IOHC_EXCHANGE_TOTAL_BUDGET_MS 5000
#ifndef IOHC_PAIR_KEY_EXCHANGE_MAX_ATTEMPTS
#define IOHC_PAIR_KEY_EXCHANGE_MAX_ATTEMPTS 3
#endif
#define IOHC_PAIR_KEY_EXCHANGE_TIMEOUT_MS 15000
#define IOHC_PAIR_DISCOVER_CONFIRM_MAX_ATTEMPTS 3
#define IOHC_PAIR_DISCOVER_CONFIRM_TIMEOUT_MS 1500
#define IOHC_PAIR_KEY_INIT_DELAY_DEFAULT_MS 300
#define IOHC_AUTH_DWELL_MS_SX1262 90
#define IOHC_AUTH_PREAMBLE_SX1262 64
#define IOHC_PAIR_TIMEOUT_MS 45000
// Diagnostic discovery sweep: listen window per frequency and how many full
// frequency sweeps a single discovery broadcast performs before giving up.
// The extended window adds a short grace period so a frame already arriving at
// the window boundary is not truncated by hopping to the next frequency.
#define IOHC_DISCOVERY_LISTEN_MS 1353
#define IOHC_DISCOVERY_LISTEN_EXTENDED_MS 1403
#define IOHC_DISCOVERY_ARRIVAL_GRACE_MS 50
#define IOHC_DISCOVERY_MAX_SWEEPS 3
#define IOHC_DUTY_CYCLE_WINDOW_MS 3600000 // 1 hour
#define IOHC_LBT_RSSI_THRESHOLD_DBM -90   // clear channel threshold before TX
#define IOHC_LBT_MAX_RETRIES 5            // normal TX: 5 * 5ms worst-case
#define IOHC_LBT_AUTH_MAX_RETRIES 1       // auth responses must not be delayed too long
#define IOHC_LBT_RETRY_DELAY_MS 5
// Laberning 2205f336: discovery dwell is chip-specific; idle scanning is 2.7 ms.
#define IOHC_RX_SCAN_INTERVAL_US_SX1276 5000
#define IOHC_RX_SCAN_INTERVAL_US_SX1262 7000
#define IOHC_RX_SCAN_INTERVAL_US 2700
// Passive correlation window after a received UNKNOWN_86 frame. Any frame
// exchanged between the same two nodes inside this window is logged verbatim so
// a possible request/response pairing can be established from real captures.
#define IOHC_UNKNOWN86_CORRELATION_WINDOW_MS 500
// Maximum raw Execute payload bytes before appending the 1W sequence number.
// Normal 1W authenticated frames include 6-byte HMAC in CTRL0 length, so keep
// 9(header) + raw + 2(seq) + 6(hmac) <= IOHC_FRAME_BUFFER_SIZE.
#define IOHC_1W_RAW_EXEC_MAX_DATA (IOHC_FRAME_BUFFER_SIZE - 9 - 2 - IOHC_HMAC_SIZE)
#define IOHC_2W_RAW_EXEC_SHORT_LEN 6
#define IOHC_2W_RAW_EXEC_EXTENDED_LEN 8
#define IOHC_2W_RAW_EXEC_MAX_DATA IOHC_2W_RAW_EXEC_EXTENDED_LEN

class IoHomecontrolChannel;

// 1W destination policy for queued commands.
// ProfileTyped is the normal/default path and resolves dst=((type << 6) | 0x3F).
// The reference-compatible default type is 0 (“All”), therefore dst=0x00003F.
// Explicit type 2/3 and Exact remain ETS/console/diagnostic override paths.
enum class OneWayDestinationMode : uint8_t
{
  ProfileTyped = 0,
  ExplicitType = 1,
  All = 2,
  Exact = 3
};

enum class TwoWayWakeBeliefUse : uint8_t
{
  NotLowPower = 0,
  ExplicitOverride,
  Disabled,
  NoChannel,
  Applied,
};

struct TwoWayPreamblePlan
{
  bool valid = false;
  TwoWayWakeBeliefUse use = TwoWayWakeBeliefUse::NotLowPower;
  TwoWayWakeBelief belief = TwoWayWakeBelief::Asleep;
  uint16_t wakePreamble = IOHC_PREAMBLE_LONG;
  uint16_t normalPreamble = IOHC_PREAMBLE_NORMAL_START;
  uint16_t fixedPreamble = IOHC_PREAMBLE_SHORT;
  bool hasLastHeard = false;
  uint32_t lastHeardAgeMs = 0;
  uint32_t movingEvidenceGeneration = 0;
};

struct OneWayCopyShape
{
  uint16_t preamble;
  bool lowPower;
};

// First-class 1W pairing/add/remove operation.
// These modes map directly to the rspaargaren/iohomecontrol user operations:
//   announce-only -> 0x2E only
//   add-only      -> 0x30 only
//   announce-add  -> 0x2E then 0x30 (diagnostic fallback)
//   remove        -> 0x39 only
//   remove-add    -> 0x39 then 0x30 (default, captured Smoove enrollment gesture)
enum class Pairing1WMode : uint8_t
{
  AnnounceAdd = 0,
  AnnounceOnly = 1,
  AddOnly = 2,
  Remove = 3,
  RemoveAdd = 4
};

enum class TwoWayRetryReason : uint8_t
{
  Initial = 0,
  NoResponse = 1,
  NoClosingReply = 2,
  DamagedFirstReply = 3,
};

// Queued command entry
struct IoHomeQueueEntry
{
  uint32_t destNodeId;
  uint32_t observationGeneration;
  uint32_t productContextRevision;
  uint32_t atlanticToken=0;
  uint32_t registerReadToken=0;
  uint32_t sensorSubscriptionToken=0;
  uint32_t heatingToken=0;
  uint8_t heatingData[12]{};
  uint8_t heatingLength=0;
  uint32_t objectReadToken;
  bool ownedStatusPoll=false;
  bool trackedStatusPoll=false;
  bool statusPollRfStarted=false;
  uint8_t automaticPosition:1;
  uint8_t estimatedStop:1; // generation-bound automatic one-way STOP
  uint8_t executeResent:1; // accepted RF resend only; share the existing origin byte
  uint32_t statusPollEpoch=0;
  bool batteryDiagnostic=false;
  bool limitationEntryRead=false;
  uint32_t keyPrimitiveToken;
  uint32_t limitationToken;
  uint32_t rainOverrideToken;
  bool rainOverrideMove;
  bool automationPriorityPoll;
  uint32_t rcmToken;
  uint8_t objectReadData[9];
  uint8_t objectReadLength;
  const uint8_t *encKey; // pointer to channel's key (valid as long as channel exists)
  IoHomeCommand command;
  uint8_t param;
  uint16_t param2;           // second parameter; widened for Cozy LE16 temperature, 0xFF = unused elsewhere
  uint8_t param3;            // third parameter (for _p0x00_16 extended format); 0xFF = unused
  bool oneWayButton;         // true: 1W button-style Execute command
  union { uint16_t oneWayButtonCode; uint16_t pollReason; }; // mutually exclusive 1W button / owned 2W poll context // 0x0000=up, 0x0001=down, 0x0002=stop, 0x0003=my/prog, 0x00FE=release, 0x00FF=stop2
  bool oneWayRawExecute;     // true: send exact raw Execute payload bytes before sequence/HMAC
  uint8_t oneWayRawData[IOHC_1W_RAW_EXEC_MAX_DATA];
  uint8_t oneWayRawLen;
  bool twoWayRawExecute;     // true: send exact 6/8-byte 2W Execute payload
  uint8_t twoWayRawData[IOHC_2W_RAW_EXEC_MAX_DATA];
  uint8_t twoWayRawLen;
  bool privateProbe;
  PrivateProbeShape privateProbeShape;
  uint8_t privateProbeFunction;
  uint8_t privateProbeValue;
  bool oneWayStandardExecute; // true: standard 14-byte 1W Execute payload mapping
  uint8_t oneWayAcei;         // ACEI byte for reference/default 1W Execute/Activate templates
  uint16_t oneWayMain;        // low-level raw IOHC main[2], e.g. 0x0000=open, 0xC800=closed, 0xD200=stop
  bool oneWayWhiteLedFast;
  uint8_t oneWayTiltAngle;
  bool oneWayExteriorTilt;
  uint8_t oneWayFp1;
  uint8_t oneWayFp2;
  uint8_t oneWayBroadcastType;                 // target type: dst = ((type << 6) | 0x3F)
  bool oneWayBroadcastTypeExplicit;            // true when the caller explicitly requested a typed 1W broadcast target
  OneWayDestinationMode oneWayDestinationMode; // normal/profile typed, all, exact, or explicit type
  uint32_t oneWayExactDestination;             // exact 24-bit 1W dst for diagnostics
  uint8_t sourceChannelIndex;                  // 0xFF when not queued from a concrete channel
  uint8_t twoWayTxFreqIdx;                     // 0xFF uses the normal 2W command channel
  uint8_t productActivation[10];
  uint8_t productActivationLength;
  uint8_t productActivationFamily;
  bool twoWayProfileBoundExecute=false;                 // frozen profile-qualified expert execution
  bool twoWayMovementFp;                       // MP movement with the selected speed FP
  bool twoWayFp;                               // profile-selected functional parameter
  bool managementRead;                        // key snapshot for correlated management reads
  uint8_t managementKey[16];
  uint32_t sensorSubscriptionBackbone;        // nonzero only for explicit default write
  uint8_t statusFpHigh=0;
  bool statusMpFpProbe;                       // raw diagnostic; never publish or learn status
  bool mpFpRead;                              // source-backed standard/context GET
  uint16_t mpFpReadSelected;                  // logical FP mask; all requested fields required
  uint8_t mpFpReadMode;                       // 3=standard, 6/7=default min/max, 9=current alias
  bool diagnosticFpRead;                       // raw-only, no KO publication
  uint8_t diagnosticFpReadIndex;
  uint8_t twoWayFpIndex;
  uint16_t twoWayFpRaw;
  uint8_t retries;
  uint8_t maxAttempts;
  uint8_t mediaAttempts;
  IoHomeSessionPolicy sessionPolicy;
  uint8_t authenticatedUnconfirmedTries;
  bool hadAuthenticatedAccept;
  bool hadPeerResponse = false;
  bool sawWrongPeer = false;
  bool sawUnexpectedResponse = false;
  TwoWayRetryReason retryReason;
  bool previousChallengeSeen;
  bool previousChallengeResponseSent;
  bool previousFinalResponseSeen;
  bool previousStatusSeen;
  TwoWayPreamblePlan twoWayPreamblePlan;
  bool background;
  bool active;
  uint8_t nameData[IOHC_NAME_MAX_SIZE]; // SetName payload (zero-padded, Latin-1)
  uint8_t nameLen;                      // actual name length (0 = not a SetName)
};

// Controller states
enum class ControllerState : uint8_t
{
  Idle,
  TxPending,
  TxInProgress,
  Tx1WRepeat, // waiting between 1W repeat transmissions
  WaitResponse,
  ProcessResponse,

  // Pairing states
  PairSendDiscovery,
  PairWaitDiscoveryResponse,

  // 2W pairing states. The 0x2C/0x2D discovery confirmation is part of the
  // normal flow; 0x38 and pull-key remain explicit research modes.
  // Normal 2W pairing follows:
  //   DiscoverRequest(0x28)
  //   -> DiscoverResponse(0x29)
  //   -> Confirmation(0x2C) -> optional ConfirmationACK(0x2D)
  //   -> configurable non-blocking delay -> KeyInitTransfer(0x31)
  //   -> ChallengeRequest(0x3C)
  //   -> KeyTransfer(0x32)
  //   -> KeyTransferConfirmation(0x33/0x2D)
  //   -> optional GetName/GI1/GI2/GI3 enrichment (0x50/0x54/0x56/0x58)
  //   -> optional SetConfig1(0x6F)
  //
  PairSendDiscoveryConfirmation,
  PairWaitDiscoveryConfirmationAck,
  PairWaitKeyInitDelay,
  PairSendLaunchKeyTransfer,
  PairWaitLaunchKeyTransfer,
  PairSendPullKeyChallenge,
  PairWaitPullKeyChallengeResponse,
  PairSend1WAnnounce,
  PairWait1WAnnounce,
  PairSend1WRemove,
  PairWait1WRemove,
  PairSend1WKeyTransfer,
  PairWait1WKeyTransfer,
  PairSend1WFinalizerStop,
  PairWait1WFinalizerStop,
  PairWait1WFinalizerGap,
  PairSend1WFinalizerDown,
  PairWait1WFinalizerDown,
  PairSendKeyInit,
  PairWaitDeviceChallenge,
  PairSendKeyTransfer,
  PairSendKeyTransferAuthResponse,
  PairWaitKeyTransferConfirmation,
  PairSendKeyRecoveryRead,
  PairWaitKeyRecoveryRead,
  PairSendKeyRecoveryAuth,
  PairWaitKeyRecoveryFinal,
  PairSendEnrichment,
  PairWaitEnrichment,
  PairSendSetConfig1,
  PairWaitSetConfig1Response,
  PairSendSetConfig1AuthResponse,
  PairWaitSetConfig1FinalResponse,
  PairComplete,
  PairFailed,
  AtlanticRollCallWait,

  // Receive-side authentication (unsolicited StatusUpdate)
  AuthSendChallenge,
  AuthWaitResponse,

  // StatusUpdate ACK broadcast
  StatusAckSend,
  StatusAckTxWait,

  // Discovery (scan only)
  DiscoverySending,
  DiscoveryListening,

  // Command scanning (probe device capabilities)
  ScanSending,
  ScanWaitResponse,

  // Passive mode (listen only)
  PassiveListening,

  // Active key extraction (device-role responder)
  ExtractIdle,
  ExtractSentDiscoverResp,
  ExtractSentConfirmAck,
  ExtractSentChallenge,
  Extracted,
  ExtractSentNodeVerifyResp,

  // Fake gateway mode (respond to device-initiated pairing)
  GatewayIdle,
  GatewayWaitDiscoveryResponse,
  GatewayWaitKeyTransfer,
  GatewayWaitChallenge
};

enum class Pairing2WMode : uint8_t
{
  Normal = 0,                // default: 0x28 -> 0x29 -> 0x2C -> 0x2D? -> 0x31 -> 0x32 -> 0x33
  DiscoveryConfirmation = 1, // diagnostic alias for the normal confirmation step
  LaunchKeyTransfer = 2,     // experimental: 0x38 path
  AtlanticPull = 4,          // explicit, staged AGILIA acquisition; never implicit push fallback
  PullKey = 3                // experimental: pull existing key from device
};

// Pairing result callback
class IoHomecontrol;

class IoHomeController
{
public:
  enum class PairStartStatus : uint8_t
  {
    Ok = 0,
    Busy = 1,
    // 2 was Missing1WTarget. A 1W controller commands typed broadcasts and
    // needs no target node, so the value is retired but not reused.
    Failed = 3
  };

  // Outcome of the most recent pairing attempt. Optional post-pair status
  // configuration is reported separately and never turns a stored key into a
  // failed pairing result.
  enum class PairingOutcome : uint8_t
  {
    None = 0,
    InProgress = 1,
    Success = 2,
    NoResponse = 3,
    InvalidResponse = 4,
    KeyExchangeFailure = 5,
    ConfigurationFailure = 6,
    Cancelled = 7,
    StartRejected = 8,
    // 1W has no return path: a completed enrollment burst only proves that the
    // frames left the radio, never that the actuator stored the controller.
    OneWayEnrollmentTransmitted = 9,
    PullDiagnosticComplete = 10,
    AtlanticPullSuggested = 11
  };

  enum class PairingOptionalConfigResult : uint8_t
  {
    NotAttempted = 0,
    Accepted = 1,
    Rejected = 2,
    NoReply = 3,
    TxFailure = 4,
  };

  enum class PullKeyResult : uint8_t
  {
    NotRun, Received, VerifiedSameKey, VerifiedOtherKey, Unproven, Refused, Timeout, Cancelled
  };
  static const char *pullKeyResultName(PullKeyResult result);

  struct AttemptCounters
  {
    uint32_t rxWrongPeer=0,rxCrcValid=0,rxUnmatched=0,rfTxCompleted=0;
    uint32_t challengeSeen=0,finalResponseSeen=0,keyRefused=0,keyProven=0;
    uint32_t actuationObserved=0,dutyRejected=0;
  };
  enum class KeyRecoveryResult : uint8_t { NotRun, Checking, AuthenticatedRead, NotProven, Failed };
  static const char *keyRecoveryResultName(KeyRecoveryResult result);

  struct PairingTelemetry
  {
    PairingOutcome outcome = PairingOutcome::None;
    PairingOutcome diagnostic = PairingOutcome::None;
    uint8_t channel = 0;
    uint32_t peerNodeId = 0;
    uint8_t lastReceivedCommand = 0xFF;
    uint8_t rejectedFrames = 0;
    uint8_t keyExchangeAttempts = 0;
    enum class DiscoverConfirmResult : uint8_t
    {
      NotRun = 0,
      Skipped = 1,
      Acknowledged = 2,
      ErrorResponse = 3,
      NoReply = 4,
    } discoverConfirmResult = DiscoverConfirmResult::NotRun;
    uint8_t discoverConfirmAttempts = 0;
    PullKeyResult pullResult = PullKeyResult::NotRun;
    PairingOptionalConfigResult optionalConfig = PairingOptionalConfigResult::NotAttempted;
    AttemptCounters counters{};
    KeyRecoveryResult keyRecovery = KeyRecoveryResult::NotRun;
    uint8_t keyRecoveryReads = 0;
  };

  struct ExchangeRadioSnapshot
  {
    bool valid = false;
    uint32_t nodeId = 0;
    IoHomeCommand command = IoHomeCommand::Execute;
    uint8_t attempt = 0;
    bool sawChallenge = false;
    uint32_t frequencyHz = 0;
    bool rxDone = false;
    bool crcError = false;
    bool preambleDetected = false;
    bool syncDetected = false;
    uint16_t lastIrq = 0;
    uint8_t lastLength = 0;
    int16_t rssi = 0;
    uint16_t preamble = 0;
    TwoWayWakeBeliefUse wakeBeliefUse = TwoWayWakeBeliefUse::NotLowPower;
    TwoWayWakeBelief wakeBelief = TwoWayWakeBelief::Asleep;
    bool hasLastHeard = false;
    uint32_t lastHeardAgeMs = 0;
  };

  struct ExchangeDiagnostics
  {
    AttemptCounters counters{};
    uint16_t timeoutCount = 0;
    uint16_t unconfirmedCount = 0;
    ExchangeRadioSnapshot lastUnconfirmed{};
  };

  struct ResponseTimingSample
  {
    bool valid = false;
    bool hasFirstResponse = false;
    bool hasFinalResponse = false;
    uint32_t ioAddress = 0;
    IoHomeCommand command = IoHomeCommand::Execute;
    uint8_t ctrl0=0,ctrl1=0,version=0,attempt=0;
    uint16_t preambleBytes=0;
    uint32_t frequencyHz=0,txEndUs=0,firstResponseUs=0,finalResponseUs=0;
    int16_t rssiDbm=0;
    uint16_t rxIrq=0;
    bool rxEvidenceAvailable=false,resultValid=false;
    RadioReceiveEvidence receiveEvidence{};
    const char *failureReason="none";
    IoHomeCommandExchangeResult result=IoHomeCommandExchangeResult::Unknown;
    uint8_t manufacturerId = 0;
    uint16_t profile = 0;
    uint8_t subProfile = 0;
    uint8_t powerSaveModeRaw = 0xFF;
    uint8_t responseTimeClass = 0xFF;
    uint16_t selectedTimeoutMs = 0;
    uint8_t timeoutGroup = 0;
    bool timeoutFallback = true;
    uint8_t sessionMode = 0, stateRetries = 0, wholeSessionRetries = 0, mediaRetries = 0;
    uint8_t peerResult[IOHC_FRAME_MAX_DATA]{};
    uint8_t peerResultLength = 0;
    IoHomeResponseDisposition disposition = IoHomeResponseDisposition::Ignore;
    uint32_t txEndToFirstResponseUs = 0;
    uint32_t txEndToFinalResponseUs = 0;
  };

  struct DiagnosticFpSample
  {
    bool valid = false;
    uint32_t ioAddress = 0;
    uint16_t packedProfile = 0xFFFF;
    uint8_t manufacturerId = 0xFF;
    uint8_t fpIndex = 0;
    uint8_t fpi1 = 0;
    uint8_t fpi2 = 0;
    uint8_t payloadLength = 0;
    uint16_t raw = 0;
    RawParameterValueKind kind = RawParameterValueKind::Unknown;
  };

  enum class OneWayEnrollPhase : uint8_t
  {
    Remove,
    Add,
    FinalizeStop,
    FinalizeDown,
    Complete,
    Failed,
  };

  // Vendor-specific 1W enrollment behavior. Keeping it in a table prevents
  // profile-exact frame details from leaking into the generic 1W builders.
  struct OneWayPairingProfile
  {
    const char *name;
    uint32_t removeDestination; // 0 = derive from the configured broadcast type
    uint32_t finalizerDestination;
    const IoHomeDeviceType *addClasses; // nullptr = derive from the broadcast type
    uint8_t addClassCount;
    uint32_t fixedAddDestination; // 0 = class sweep or configured broadcast type
  };

  enum class OneWayPairingProfileId : uint8_t { Generic, VeluxKli, SomfyRemote };

  struct OneWayPairingDestinationPreview
  {
    const char *profileName;
    uint32_t removeDestination;
    uint32_t firstAddDestination;
    uint8_t addDestinationCount;
  };

  static const OneWayPairingProfile &oneWayPairingProfileGeneric();
  static const OneWayPairingProfile &oneWayPairingProfileVeluxKli();
  static const OneWayPairingProfile &oneWayPairingProfileSomfy();
  OneWayPairingDestinationPreview oneWayPairingDestinationPreview(IoHomecontrolChannel *iChannel) const;

  struct OneWayEnrollmentTraceEntry
  {
    OneWayEnrollPhase phase = OneWayEnrollPhase::Failed;
    uint16_t sequence = 0;
    uint32_t source = 0;
    uint32_t destination = 0;
    uint32_t timestampMs = 0;
    uint32_t elapsedMs = 0;
    bool txSuccess = false;
    bool valid = false;
  };

  static constexpr uint8_t kOneWayEnrollmentTraceSize = 8;

  IoHomeController();

  // Initialize radio with hardware pins from IoHomecontrolHardware.h
  void init();

  // Main loop - process state machine (must be called frequently)
  void loop();

  // Start receiving on current frequency
  RadioError startReceive(bool iBlocking = false);

  // Enter sleep mode
  void sleep();

  // Queue a command for transmission
  bool sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                   IoHomeCommand iCmd, uint8_t iParam);
  bool sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                   IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2);
  bool sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                   IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2, uint8_t iParam3);
  bool sendCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                   IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2, uint8_t iParam3,
                   uint8_t iMaxAttempts);
  bool sendBackgroundCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                             IoHomeCommand iCmd, uint8_t iParam,
                             uint16_t iParam2 = 0xFF, uint8_t iParam3 = 0xFF,
                             uint8_t iMaxAttempts = 0);
  bool sendStatusPoll(IoHomecontrolChannel *channel, bool tracked,
                      uint16_t mask=0xFF, uint8_t value=0xFF, uint8_t attempts=1, uint8_t reason=0xFF);
  bool verifyKnownNetworkNode(uint32_t iNodeId, const uint8_t *iKey,
                              uint8_t iFrequencyIndex);
  uint16_t normal2WStartPreamble() const;
  static uint32_t estimatedTxAirtimeMs(uint8_t iFrameLen, uint16_t iPreambleSymbols, IoHomeTxPhy phy = kIoHomeTxPhy);

  // Queue a command for a concrete 1W channel profile. This path does not
  // require a bound actuator node ID; targetNode=0 is a valid broadcast-only
  // virtual remote profile and still serializes to the typed/all 1W destination.
  bool sendChannelCommand(IoHomecontrolChannel *iChannel,
                          IoHomeCommand iCmd, uint8_t iParam,
                          uint8_t iParam2 = 0xFF, uint8_t iParam3 = 0xFF,
                          uint8_t tiltAngle = 0xFF);

  bool sendEstimatedStop(IoHomecontrolChannel *channel);

  // Explicit 1W position convention helpers. UI/Open percent uses 100=open;
  // raw IOHC closedness uses 0=open and 100=closed. The generic Execute
  // builder consumes raw closedness percent.
  static uint8_t uiOpenPercentToRawClosedPercent(uint8_t iUiOpenPercent);
  static uint16_t rawClosedPercentToOneWayMain(uint8_t iRawClosedPercent);

  // Queue a 1W raw/button-style Execute command.
  // Codes from known 1W remotes: 0x0000=up, 0x0001=down, 0x0002=stop,
  // 0x0003=my/prog, 0x00FE=release, 0x00FF=alternative stop.
  bool sendOneWayButton(uint32_t iDestNodeId, const uint8_t *iEncKey, uint16_t iButtonCode);
  bool sendOneWayChannelButton(IoHomecontrolChannel *iChannel, uint16_t iButtonCode);

  // Queue an exact 1W Execute payload. The controller appends sequence + HMAC.
  bool sendOneWayRawExecute(uint32_t iDestNodeId, const uint8_t *iEncKey,
                            const uint8_t *iPayload, uint8_t iPayloadLen);
  bool sendOneWayChannelRawExecute(IoHomecontrolChannel *iChannel,
                                   const uint8_t *iPayload, uint8_t iPayloadLen);

  // Queue an exact diagnostic 2W Execute payload through the normal exchange
  // engine. Only the payload is raw; addressing, power class, preamble,
  // retries, challenge-response authentication, and result handling remain
  // the same as for ordinary registered-device commands.
  enum class AtlanticStage:uint8_t {None,Discovering,Discovered,KeyVerified,Probing,RollCall,HeaterVerified,Persisted,Refused,NotProven,Timeout,Cancelled,Failed};
  struct AtlanticStatus {
    AtlanticStage stage=AtlanticStage::None;uint32_t session=0,pairingNode=0,heaterNode=0;
    uint8_t channel=0xFF,proofAttempts=0,rollcallAttempts=0;const char *reason="none";
    uint32_t txHz=0,txEndMs=0,lastRxHz=0,responseAgeMs=0;uint16_t preamble=0;uint8_t ctrl1=0,candidateOverflow=0;
  };
  struct AtlanticPullOffer { uint32_t node=0,owner=0,observedMs=0;uint8_t channel=0xFF; };
  const AtlanticPullOffer &atlanticPullOffer() const {return mAtlanticPullOffer;}
  bool atlanticPullOffered(uint8_t channel) const;
  bool startAtlanticPairing(uint8_t channel,uint32_t pairingNode=0);
  bool assignAtlanticHeater(uint8_t channel,uint32_t session);
  void cancelAtlantic();
  const AtlanticStatus &atlanticStatus() const {return mAtlantic.status;}
  static const char *atlanticStageName(AtlanticStage stage);
  void printAtlanticStatus() const;
  bool scanSavedHeatingKeys();
  void invalidateHeatingChannel(uint8_t channel);
  bool requestHomeAway(IoHomecontrolChannel *channel,bool home);
  bool cancelHomeAway(uint8_t channel);
  bool configureSolarSensor(IoHomecontrolChannel *channel,bool enabled);
  bool configureSolarPoll(IoHomecontrolChannel *channel,uint8_t mask,uint32_t seconds);
  bool requestSolarSensor(IoHomecontrolChannel *channel,uint16_t event);
  const IoHomeSensorSubscription::State *solarSensor(uint8_t channel)const;
  void printSolarSensor(uint8_t channel)const;
  bool configureAtlanticPoll(IoHomecontrolChannel *channel,uint16_t seconds);
  bool startAdelisAction(IoHomecontrolChannel *channel,uint16_t reg,uint8_t value);
  bool startAdelisObservationRead(IoHomecontrolChannel *channel);
  bool startDhwMode(IoHomecontrolChannel *channel,uint8_t mode);
  bool configureAllureClockSync(IoHomecontrolChannel *channel, bool enabled);
  bool startRadiatorTarget(IoHomecontrolChannel *channel, IoHomeAtlanticRead::Model model,
                           uint16_t tenths, bool persistent);
  bool requestAllureStatus(IoHomecontrolChannel *channel);
  bool startAllureForecast(IoHomecontrolChannel *channel, int icon, int minimum, int maximum);
  bool startAdelisMixedRun(IoHomecontrolChannel *channel, uint8_t preset, uint8_t minutes, bool start);
  bool stopAdelisMixedRun(IoHomecontrolChannel *channel);
  bool startDhwTarget(IoHomecontrolChannel *channel,float celsius);
  bool startMalicioAbsence(IoHomecontrolChannel *channel, const IoHomeMalicioClock::CivilTime &start,
                           const IoHomeMalicioClock::CivilTime &end, const IoHomeMalicioClock::CivilTime &now);
  bool cancelMalicioAbsence(IoHomecontrolChannel *channel);
  bool requestMalicioAbsenceStatus(IoHomecontrolChannel *channel);
  bool configureMalicioClockSync(IoHomecontrolChannel *channel, bool enabled);
#ifdef TEST_NATIVE
  void testSetMalicioLocalTime(const IoHomeMalicioClock::CivilTime &time) { mTestMalicioLocalTime = time; }
#endif
  bool startMalicioClock(IoHomecontrolChannel *channel, const IoHomeMalicioClock::CivilTime &time);
  bool startMalicioTarget(IoHomecontrolChannel *channel, uint8_t celsius);
  bool qualifiedHeatingName(IoHomecontrolChannel *channel,IoHomeAdelis::HeatingModel model)const;
#ifdef TEST_NATIVE
  void testSeedAgiliaName(IoHomecontrolChannel *channel);
#endif
  bool startAtlanticRegisterRead(IoHomecontrolChannel *channel,uint8_t family,uint8_t first,uint8_t count=1,IoHomeAtlanticRead::Model model=IoHomeAtlanticRead::Model::Raw);
  bool startAtlanticCrossRead(IoHomecontrolChannel *channel,uint16_t a,uint16_t b);
  bool cancelAtlanticRegisterRead(uint32_t token);
  const IoHomeAtlanticRead::State &atlanticRegisterRead() const {
    static constexpr IoHomeAtlanticRead::State empty{};
    return mRegisterRead?*mRegisterRead:empty;
  }
  void printAtlanticRegisterRead() const;
  bool requestHeatingRegister(IoHomecontrolChannel *channel,uint16_t reg,bool write=false,float value=0,bool background=false);
  bool refreshHeating(uint8_t channel);
  bool configureHeatingPoll(uint8_t channel,uint16_t seconds);
  const IoHomeHeating::State &heatingState(uint8_t channel) const {return channel<16?mHeating[channel]:kInvalidHeatingState;}
  void printHeatingStatus(uint8_t channel) const;
  bool sendGarageStoredPartial(IoHomecontrolChannel *channel);
  bool sendWindowTravelCommand(IoHomecontrolChannel *channel,uint8_t position,uint8_t speed);
  bool sendRawTwoWayExecute(IoHomecontrolChannel *iChannel,
                            const uint8_t *iPayload, uint8_t iPayloadLen,
                            bool iSingleAttempt = false);
  static bool buildRawTwoWayExecuteFrame(IoHomeFrame &oFrame,
                                         uint32_t iSrcNodeId,
                                         uint32_t iDestNodeId,
                                         bool iLowPower,
                                         const uint8_t *iPayload,
                                         uint8_t iPayloadLen);

  // Queue a standard 1W Execute command with an explicit broadcast type:
  // payload = 01 43 main[2] fp1 fp2, then sequence + HMAC are appended.
  bool sendOneWayExecuteWithType(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                 uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                 uint8_t iBroadcastType);
  bool sendOneWayChannelExecuteWithType(IoHomecontrolChannel *iChannel,
                                        uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                        uint8_t iBroadcastType);
  bool sendOneWayExecuteWithDestination(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                        uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                        OneWayDestinationMode iDestinationMode,
                                        uint8_t iBroadcastType,
                                        uint32_t iExactDestination);
  bool sendOneWayExecuteWithTemplate(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                     uint8_t iAcei, uint16_t iMain, uint8_t iFp1, uint8_t iFp2,
                                     OneWayDestinationMode iDestinationMode,
                                     uint8_t iBroadcastType,
                                     uint32_t iExactDestination);

  // Set device name (authenticated 2W command: 0x52 → 0x3C → 0x3D → 0x53)
  bool sendSetName(uint32_t iDestNodeId, const uint8_t *iEncKey,
                   const char *iName, uint8_t iNameLen);

  // Ask a paired 2W device to identify itself (authenticated 0x1E → 0x3C → 0x3D)
  bool sendIdentify(uint32_t iDestNodeId, const uint8_t *iEncKey, uint8_t duration=0);

  bool requestBatteryObjects(IoHomecontrolChannel *channel);
  bool requestBatteryPrivate(IoHomecontrolChannel *channel,uint8_t function);
  bool sendBatteryStatusQuery(uint32_t iDestNodeId, const uint8_t *iEncKey);
  bool sendBatteryStateQuery(uint32_t iDestNodeId, const uint8_t *iEncKey);
  bool sendTiltStatusQuery(uint32_t iDestNodeId, const uint8_t *iEncKey);
  bool requestProductRgb(IoHomecontrolChannel *channel,uint8_t red,uint8_t green,uint8_t blue);
  bool requestProductWhite(IoHomecontrolChannel *channel,uint16_t kelvin);
  bool requestMpFpContext(IoHomecontrolChannel *channel,uint8_t mode);
  bool requestMpFpRead(IoHomecontrolChannel *channel,uint8_t index);
  bool requestProfileParameterRead(IoHomecontrolChannel *channel);
  bool requestMpFpMaskRead(IoHomecontrolChannel *channel,uint16_t selected);
  bool sendDiagnosticFpRead(IoHomecontrolChannel *iChannel, uint8_t iFpIndex);
  struct DynamicActuatorState {
    uint32_t node=0,revision=0;
    uint8_t key[16]{};
    bool attempted=false;
    bool objectComplete[2]{};
    std::vector<uint8_t> rawObjects[2]; // allocate only on successful reads
    IoHomeActuatorCapabilities capabilities;
    IoHomeDynamicValues values;
  };
  bool requestDynamicCapabilities(IoHomecontrolChannel *channel);
  const DynamicActuatorState &dynamicActuatorState(uint8_t channel)const;
  void printDynamicActuatorStatus(uint8_t channel);
  void setDynamicEventTrace(bool enabled){mDynamicEventTrace=enabled;}
  bool requestAlfeaReading(IoHomecontrolChannel *channel, uint16_t offset, bool secondZoneSelected = false);
  bool alfeaReading(IoHomeAlfeaRead::Reading &reading) const;
  bool requestNaiaReading(IoHomecontrolChannel *channel, uint16_t offset);
  bool requestNaiaControl(IoHomecontrolChannel *channel, IoHomeNaiaControl::Request request,
                          uint16_t tenths = 0, uint8_t duration = 0, uint8_t mode = 0, bool knxRequest = false);
  IoHomeNaiaControl::Status naiaControlStatus(uint8_t channel) const;
  bool naiaReading(IoHomeNaiaRead::Reading &reading) const;
  bool naiaZoneName(uint8_t index, char (&name)[13]) const;
  uint16_t naiaReadingOffset() const { return mAtlanticObjectOffset; }
  uint16_t alfeaReadingOffset() const { return mAtlanticObjectOffset; }
  bool requestObjectRead(IoHomecontrolChannel *channel,uint8_t provider,uint16_t key,uint16_t offset,uint16_t span);
  bool configureObjectReadTiming(IoHomecontrolChannel *channel,uint16_t gapMs,uint32_t budgetMs);
  bool cancelObjectRead(uint32_t token);
  const IoHomeObjectTransfer &objectRead() const {return mObjectRead;}
  uint32_t objectReadToken() const {return mObjectReadToken;}
  uint32_t objectReadPeer() const {return mObjectReadPeer;}
  uint8_t objectReadChannel() const {return mObjectReadChannel;}
  bool objectReadIdentityValid() const;
  bool requestPriority(IoHomecontrolChannel *channel,uint8_t priority);
  struct LimitationState {
    IoHomeLimitationSnapshot snapshot{};
    uint8_t key[16]{};bool active=false,pair=false,nextMaximum=false;
    uint32_t startedMs=0;IoHomeCommandExchangeResult result=IoHomeCommandExchangeResult::FailedBeforeAuthentication;
    bool resultValid=false;
  };
  bool requestLimitationStatus(IoHomecontrolChannel *channel,IoHomeLimitationType type,uint8_t parameterId=0);
  bool requestLimitationEntry(IoHomecontrolChannel *channel, uint8_t selector);
  bool refreshLimitationStatus(IoHomecontrolChannel *channel, bool recurring = false);
  const LimitationState &limitationState(uint8_t channel) const;
  bool limitationValid(uint8_t channel) const;
  enum class StatusProbeInterpretation:uint8_t {Raw,SmlExecution,AdelisPreset,ExplorerV4,CalypsoSplit200L};
  bool requestStatusMpFpProbe(IoHomecontrolChannel *channel,uint8_t highBitmap=0,StatusProbeInterpretation interpretation=StatusProbeInterpretation::Raw);
  bool requestStatusFpHighRead(IoHomecontrolChannel *channel,uint8_t bitmap);
  enum class RainOverrideStage : uint8_t { Idle, Allowance, MoveReady, Move, Complete, Failed, Unconfirmed };
  bool requestRainOverride(IoHomecontrolChannel *channel);
  struct RainState {
    IoHomeRainEvidence evidence{};uint32_t node=0,revision=0;uint8_t key[16]{},systemKey[16]{};
    uint16_t lastMinimum=0,lastMaximum=0;
    bool lastRangeValid=false, limitationPollingUnsupported=false;
    RainOverrideStage overrideStage=RainOverrideStage::Idle;
    uint32_t overrideToken=0, overrideStartedMs=0, overrideGateway=0;
    bool overrideFollowUp=false, overrideMoveCancelled=false;
    bool predictionValid=false,errorValid=false;float prediction=0;
    uint32_t predictionMs=0,errorMs=0;uint8_t errorCode=0;
  };
  const RainState &rainState(uint8_t channel) const;
  IoHomeLimitationDecision limitationDecision(uint8_t channel) const;
  bool requestSensorStatus(IoHomecontrolChannel *channel);
  bool requestSensorInformation(IoHomecontrolChannel *channel);
  bool requestDefaultSensorSubscription(IoHomecontrolChannel *channel,uint32_t backbone);
  struct SensorMonitor {
    bool active=false;uint32_t node=0,contextRevision=0,startedMs=0,lastQueuedMs=0,intervalMs=0,durationMs=0,requests=0;
    uint8_t key[16]{};
  };
  bool startSensorMonitor(IoHomecontrolChannel *channel,uint32_t intervalSeconds,uint32_t durationSeconds);
  bool stopSensorMonitor(uint8_t channel);
  const SensorMonitor *sensorMonitor(uint8_t channel) const;
  struct PrioritySample {bool valid=false,refreshArmed=false;uint32_t node=0,receivedMs=0;IoHomePriorityState state;uint8_t key[16]{};uint32_t contextRevision=0;};
  struct SensorSample {bool valid=false;uint32_t node=0,receivedMs=0;IoHomeSensorStatus state;uint8_t key[16]{};uint32_t contextRevision=0;};
  struct SensorInformationSample {bool valid=false;uint32_t node=0,receivedMs=0;IoHomeSensorInformation state;uint8_t key[16]{},raw[17]{};uint32_t contextRevision=0;};
  const PrioritySample *prioritySample(uint8_t channel,uint8_t priority) const;
  const SensorSample *sensorSample(uint8_t channel) const;
  const SensorInformationSample *sensorInformationSample(uint8_t channel) const;
  bool sendPrivateProbe(uint32_t iDestNodeId, const uint8_t *iEncKey,
                        PrivateProbeShape iShape, uint8_t iFunctionId,
                        uint8_t iSelectorOrBlock = 0);
  static bool buildTwoWayPrivateProbePayload(uint8_t *oData, uint8_t &oLen,
                                             PrivateProbeShape iShape,
                                             uint8_t iFunctionId,
                                             uint8_t iSelectorOrBlock);
  static bool decodeStatusUpdateOriginator(const IoHomeFrame &iFrame, uint8_t &oOriginator);
  bool sendTiltCommand(uint32_t iDestNodeId, const uint8_t *iEncKey, uint8_t iTiltPercent);
  enum class GetKeyStage : uint8_t {Idle,Waiting,Committed,Failed,Cancelled};
  enum class GetKeyAuthentication : uint8_t {NotRequested,Pending,Passed,Failed,Cancelled};
  struct GetKeyOfNodeResult {
    GetKeyStage stage=GetKeyStage::Idle;GetKeyAuthentication authentication=GetKeyAuthentication::NotRequested;
    uint32_t peer=0,token=0,revision=0;bool durable=false,authenticate=false;
    uint8_t oldKey[16]{},importedKey[16]{},challenge[6]{},authChallenge[6]{},encryptedKey[16]{};
  };
  bool startGetKeyOfNode(IoHomecontrolChannel *channel,bool optionalAuthentication=false);
  bool cancelGetKeyOfNode();
  const GetKeyOfNodeResult &getKeyOfNodeResult()const{return mGetKeyOfNode;}
  // Imported BasicNode marker/SystemId evidence, never inferred from name/MIB.
  bool setSessionSystemId(uint8_t systemId);
  int16_t matchingBeaconNodeCount()const;
  int16_t matchingBeaconNodeCountForSystemId(uint8_t systemId)const;
  bool setBeaconDatabaseEntry(uint32_t node,uint8_t systemId,bool marked);
  bool startReceiveConfiguration(IoHomecontrolChannel *channel,uint8_t systemId);
  bool cancelReceiveConfiguration(){return mReceiveConfiguration.cancel();}
  bool receiveConfigurationTemporaryEvent();
  const IoHomeReceiveConfiguration &receiveConfiguration()const{return mReceiveConfiguration;}

  bool sendProfileMovementCommand(uint32_t node, const uint8_t *key, uint8_t position, uint8_t speedIndex, uint16_t raw);
  bool sendProfileParameterCommand(uint32_t iDestNodeId, const uint8_t *iEncKey,
                                   ParameterSemantic iSemantic, uint8_t iPercent);

  // Start pairing process for a channel
  bool startPairingOnDiscoveryChannel(uint8_t channel,uint32_t peer);
  bool startPairing(uint8_t iChannelIndex, uint32_t iKnownNodeId = 0);
  bool startDirectedPairing(uint8_t channel,const IoHomeProtocolIdentity &declared,bool physicalLearnConfirmed);
  bool startPairingExperimental(uint8_t iChannelIndex, uint32_t iKnownNodeId, Pairing2WMode iMode);
  bool startControllerKeyPull(uint8_t spareChannel,uint32_t hub,uint32_t knownMember,const IoHomeProtocolIdentity *declaredController=nullptr,bool physicalLearnConfirmed=false);
  bool commitControllerKeyPull(uint32_t session);
  void cancelControllerKeyPull();
  void printControllerKeyPull() const;
  const IoHomeControllerKeyImport &controllerKeyPull()const{return mControllerImport;}
  // Start explicit 1W pairing/add/remove operations.
  bool startPairing1W(uint8_t iChannelIndex, uint32_t iKnownNodeId, Pairing1WMode iMode, bool confirmExisting = false);
  struct OneWayProgPermit {uint32_t node=0,until=0;uint8_t key[16]{};};
  std::unique_ptr<OneWayProgPermit> mOneWayProgPermit;
  bool confirmOneWayProgWindow(uint8_t channel,bool confirmed);
  bool oneWayProgPermitValid(uint8_t channel)const;
  bool oneWayEnrollmentNeedsConfirmation(uint8_t channel, Pairing1WMode mode) const;
  bool startPairing1WAnnounceOnly(uint8_t iChannelIndex, uint32_t iKnownNodeId);
  bool startPairing1WAddOnly(uint8_t iChannelIndex, uint32_t iKnownNodeId);
  bool startPairing1WAnnounceAdd(uint8_t iChannelIndex, uint32_t iKnownNodeId);
  bool startPairing1WRemove(uint8_t iChannelIndex, uint32_t iKnownNodeId);
  // Start a 1W learning flow with an explicit broadcast type override.
  bool startPairingWithType(uint8_t iChannelIndex, uint32_t iKnownNodeId, uint8_t iBroadcastType,
                            Pairing1WMode iMode = Pairing1WMode::RemoveAdd);
  PairStartStatus lastPairStartStatus() const;
  ControllerState lastPairStartBlockedState() const;
  Pairing1WMode lastPairing1WMode() const;
  static const char *pairing1WModeName(Pairing1WMode iMode);

  // Cancel ongoing pairing
  void cancelPairing();

  // Start discovery scan (no pairing); encrypted mode only lets paired/known devices respond
  void startDiscovery(bool iEncrypted = false);
  bool startDiscoveryFamily(IoHomeDiscoveryFamily family);
  enum class DiscoveryCompletion : uint8_t {Idle,Collecting,PostProcessing,Empty,WithReturns,Cancelled};
  struct DiscoverySession {DiscoveryCompletion completion=DiscoveryCompletion::Idle;uint32_t accepted=0,duplicates=0,malformed=0,silentSweeps=0;};
  bool setDiagnosticScanCadenceMs(uint8_t ms);
  bool setDiagnosticScanCadenceUs(uint32_t us);
  uint32_t diagnosticScanCadenceUs() const {return mRxScanIntervalUs;}
  struct RxScanMeasurements {uint32_t retunes=0,retuneFailures=0,maxRetuneUs=0,captures=0,parseFailures=0,preambleHolds=0,syncHolds=0,preambleExpirations=0,syncExpirations=0;};
  const RxScanMeasurements &rxScanMeasurements()const{return mRxScanMeasurements;}
  const char *receiveHoldDisposition()const{return IoHomeRxHold::name(mLastRxHoldDisposition);}
  const IoHomeOneWayInbox &oneWayReceiveStats()const{return mOneWayInbox;}
  uint16_t responsePreambleBytes()const{return mRadio.defaultResponsePreamble();}
  uint32_t rxRetuneRestarts()const;
  IoHomeRadioDiversity &radioDiversity() {return mRadioDiversity;}
  const DiscoverySession &discoverySession() const {return mDiscoverySession;}
  bool cancelDiscovery();
  struct PrivateDiscoveryReply {bool valid=false;uint32_t node=0;uint8_t selector=0,length=0,data[IOHC_FRAME_MAX_DATA]{};};
  const PrivateDiscoveryReply &lastPrivateDiscoveryReply() const {return mPrivateDiscoveryReply;}

  // Resolve and build discovery-family frames without coupling CTRL1 flags to
  // the preamble.  The defaults preserve generic cold-pairing behavior for
  // 0x28 and model the captured KLR300 shapes for 0x2E and authenticated SPE.
  static TwoWayDiscoveryFrameOptions referenceTwoWayDiscoveryOptions(IoHomeCommand iCommand);
  static TwoWayDiscoveryFrameOptions klr300TwoWayDiscoveryOptions(IoHomeCommand iCommand);
  static TwoWayDiscoverySettings mergeTwoWayDiscoverySettings(
      const TwoWayDiscoverySettings &iBase,
      const TwoWayDiscoverySettings &iOverride);
  TwoWayDiscoveryFrameOptions resolveTwoWayDiscoveryOptions(
      IoHomeCommand iRequestedCommand,
      const TwoWayDiscoverySettings &iSettings) const;
  static bool buildTwoWayDiscoveryFrame(IoHomeFrame &oFrame,
                                        uint32_t iSrcNodeId,
                                        const TwoWayDiscoveryFrameOptions &iOptions,
                                        const uint8_t iSystemKey[16] = nullptr,
                                        const uint8_t iChallenge[6] = nullptr);
  static bool buildTwoWayDiscoveryConfirmationFrame(
      IoHomeFrame &oFrame, uint32_t iSrcNodeId, uint32_t iDestNodeId,
      bool iLowPower, PairingDiscoverConfirmMode iMode);

  // Start command scan (probe device for supported commands)
  void startCommandScan(uint32_t iNodeId);

  // Set passive mode (listen-only, no transmit). Key extraction is opt-in via
  // startPassiveKeySniff().
  void setPassiveMode(bool iEnabled);
  bool isPassiveMode() const;

  enum class PassiveKeySniffStatus : uint8_t
  {
    Idle = 0,
    Listening = 1,
    Captured = 2,
    Timeout = 3
  };

  struct PassiveKeyResult
  {
    bool valid;
    uint32_t nodeId;
    uint8_t key[16];
    uint32_t capturedAt;
    uint8_t freqIdx;
  };

  static constexpr uint32_t kPassiveKeySniffDefaultTimeoutMs = 60000UL;
  static constexpr uint32_t kPairEnrichmentStepTimeoutMs = 2000UL;

  bool startPassiveKeySniff(uint32_t iTimeoutMs = kPassiveKeySniffDefaultTimeoutMs);
  void stopPassiveKeySniff();
  void clearPassiveKeyResult();
  PassiveKeySniffStatus passiveKeySniffStatus() const;
  const PassiveKeyResult &passiveKeyResult() const;

  enum class KeyExtractStatus : uint8_t
  {
    Idle = 0,
    Armed = 1,
    Captured = 2,
    Timeout = 3
  };

  static constexpr uint32_t kKeyExtractDefaultTimeoutMs = 600000UL;
  static constexpr uint32_t kKeyExtractMidAttemptHoldMs = 5000UL;
  static constexpr uint32_t kKeyExtractPostExtractGraceMs = 60000UL;

  bool startKeyExtraction(uint32_t iTimeoutMs = kKeyExtractDefaultTimeoutMs);
  void stopKeyExtraction();
  void clearKeyExtractResult();
  KeyExtractStatus keyExtractStatus() const;
  const PassiveKeyResult &keyExtractResult() const;
  bool isKeyExtractionActive() const;
  bool keyExtractAwaitingReply() const;
  uint32_t keyExtractControllerNodeId() const;
  uint32_t keyExtractCandidateHubNodeId() const;
  uint32_t keyExtractHubNodeId() const;
  bool keyExtractKeyCaptured() const;
  bool keyExtractNodeVerificationSeen() const;
  bool keyExtractNodeVerificationAuthDone() const;
  ControllerState keyExtractState() const;
  uint32_t keyExtractHoldRemainingMs() const;
  void setKeyExtractColdReplyPreamble(uint16_t iPreambleSymbols);
  void setKeyExtractResponsePreamble(uint16_t iPreambleSymbols);
  uint16_t keyExtractColdReplyPreambleOverride() const;
  uint16_t keyExtractResponsePreambleOverride() const;
  uint16_t keyExtractColdReplyPreamble() const;
  uint16_t keyExtractResponsePreamble() const;

  // 1W key copy/clone: listen for an existing remote's over-air SendKey1W
  // (0x30) "copy remote" frame, decrypt its key with the well-known transfer
  // key, and store the captured remote identity + key into the target
  // channel's 1W controller profile. After capture the module transmits as a
  // true clone of the original remote, so an actuator that already trusts that
  // remote obeys the cloned commands.
  enum class OneWayKeyReceiveStatus : uint8_t
  {
    Idle = 0,
    Listening = 1,
    Captured = 2,
    Timeout = 3,
    CapturedTrailerMacVerified = 4,
    TrailerMacInvalid = 5,
    SharedProfile = 6
  };

  static constexpr uint32_t kOneWayKeyReceiveDefaultTimeoutMs = 60000UL;

  bool startOneWayKeyReceive(uint8_t iChannelIndex,
                             uint32_t iTimeoutMs = kOneWayKeyReceiveDefaultTimeoutMs);
  void stopOneWayKeyReceive();
  OneWayKeyReceiveStatus oneWayKeyReceiveStatus() const;
  uint32_t oneWayKeyReceiveCapturedNode() const;

  // Fake gateway mode (respond to device-initiated pairing requests)
  void setGatewayMode(bool iEnabled);
  bool isGatewayMode() const;
  void setGatewayNodeId(uint32_t iNodeId);
  uint32_t getGatewayNodeId() const;
  void setGatewayKey(const uint8_t *iKey); // 16-byte stack key for push pairing
  const uint8_t *getGatewayKey() const;
  uint8_t getGatewayPairedDeviceCount() const;
  uint32_t getGatewayPairedNodeId(uint8_t iIndex) const; // returns 0 if not found
  void clearGatewayPairedDevices();

  void setPairDiagnosticTraceEnabled(bool iEnabled);
  bool isPairDiagnosticTraceEnabled() const;
  bool setDiagnostic2WFrameVersion(uint8_t iVersion); // 0=auto, 3=bench override
  uint8_t diagnostic2WFrameVersion() const { return mDiagnostic2WFrameVersion; }
  void setDiagnostic2WPowerClass(TwoWayPowerClass iPowerClass);
  TwoWayPowerClass diagnostic2WPowerClass() const;
  bool setDiagnostic2WStartPreamble(uint16_t iPreambleSymbols);
  bool setLowPower2WWakePreamble(uint16_t iPreambleBytes);
  bool setOneWayWakeMs(uint16_t milliseconds);
  uint16_t oneWayWakeMs() const { return mOneWayWakeMs; }
  uint16_t oneWayWakePreamble() const { return mOneWayWakePreamble; }
  uint16_t lowPower2WWakePreamble() const { return mLowPower2WWakePreamble; }
  uint16_t max2WPreamble() const { return mRadio.maxPreambleLength(); }
  static uint32_t txTimeoutForAirtime(uint8_t iFrameLen, uint16_t iPreambleBytes);
  uint16_t diagnostic2WStartPreamble() const;
  void setDiagnostic2WWakeBelief(bool iEnabled);
  bool diagnostic2WWakeBelief() const;
  void setDiagnosticDiscoverySettings(const TwoWayDiscoverySettings &iSettings);
  const TwoWayDiscoverySettings &diagnosticDiscoverySettings() const;
  bool setDiagnosticDiscoveryListenMs(uint16_t iMilliseconds);
  uint16_t diagnosticDiscoveryListenMs() const;
  static const char *stateName(ControllerState iState);
  static const char *pairingOutcomeName(PairingOutcome iOutcome);
  const PairingTelemetry &pairingTelemetry() const;
  void printDutyStatus();
  void printBatteryDiagnostic(uint8_t channel);
  const IoHomeBatteryDiagnostic &batteryDiagnostic(uint8_t channel)const;
  RadioError startDiagnosticTransmit(const uint8_t *data,uint8_t len,uint16_t preamble,uint32_t hz,bool blocking=false);
  void resetDutyToBuildDefault();
  bool enableBenchDuty(bool confirmed);
  void disableDebugDuty() {mRfAccessPolicy.off();}
  bool qualifiedDuty() {return mRfAccessPolicy.qualified();}
  uint32_t statusPollRetryAfterMs();
  const ExchangeDiagnostics &exchangeDiagnostics() const;
  const ResponseTimingSample &lastResponseTimingSample() const;
  const DiagnosticFpSample &lastDiagnosticFpSample() const { return mLastDiagnosticFpSample; }
#ifdef TEST_NATIVE
  void testSimulationUnlimited() { mRfAccessPolicy.simulation(); }
  void testDutyOff() { mRfAccessPolicy.off(); }
  uint32_t testTxAirtimeAccum(uint8_t iFreq) const { return mRfDutyBudget.used(IOHC_FREQUENCIES[iFreq]); }
  void testSetTraceCounter(uint64_t id) { mTwoWayTraceCount=id; mTwoWayTraceFirst=id+1; }
  RadioError testDirectTransmit(const uint8_t *data, uint8_t len, uint16_t preamble, uint32_t hz) {
    const auto prep=configureTxRadio(preamble,&hz);
    return prep==RadioError::None ? startControllerTransmit(data,len) : prep;
  }
  RadioError testHelperTransmit(const uint8_t *data,uint8_t len,uint16_t preamble,bool auth=false) {
    return startTransmitWithPreamble(data,len,preamble,false,auth?LbtContext::AuthResponse:LbtContext::Normal);
  }
  void testSetRxScanFrequency(uint32_t hz) { mRadio.setFrequency(hz); updateCurrentFrequencyIndex(hz); }
  void testChargeDuty(uint32_t hz, uint32_t ms) { mRfDutyBudget.charge(hz,ms); }
  void testFailReservationWrites(bool iFail) { mReservationJournal.failWrites=iFail; }
  void testSetTrustRxPosition(bool iTrust) { mTrustRxPosition = iTrust; }
#endif
  enum class OneWayRecovery : uint8_t { Ready, OwnerUnavailable, JournalCorrupt, StoreUnavailable, CommitFailed, SequenceExhausted };
  OneWayRecovery oneWayRecovery() const { return mOneWayRecovery; }
  bool oneWayRecoveryRequired() const { return mReservationFailed; }
  struct OneWaySequenceDiagnostics {
    bool valid=false, durableKnown=false, possibleDesynchronization=false;
    uint32_t node=0, identityRevision=0, skippedOnRestore=0;
    uint16_t current=0, durableHighWater=0, reservedUnused=0;
    uint8_t ownerChannel=0xFF;
    // 1W has no acknowledged receiver watermark. Never infer one from TX.
    bool peerSequenceKnown=false;
  };
  OneWaySequenceDiagnostics oneWaySequenceDiagnostics(uint8_t channel) const;

  void logPairDiagnosticStatus() const;
  const OneWayEnrollmentTraceEntry *oneWayEnrollmentTrace() const;
  uint8_t oneWayEnrollmentTraceCount() const;

  // Multi-frequency RX scanning (cycle through all frequencies during idle/passive)
  void setRxScanEnabled(bool iEnabled);
  bool isRxScanEnabled() const;
  uint8_t lastResponseFreqIdx() const;

  // Update controller's current frequency index from an absolute frequency (Hz)
  // This allows external callers to inform the controller when the radio
  // frequency was changed directly at the radio layer.
  void updateCurrentFrequencyIndex(uint32_t iFrequencyHz);

  // Network scan (passive packet capture with per-node stats)
  struct IoHomeScanEntry
  {
    uint32_t timestamp;
    IoHomeFrame frame;
    // Exact on-air bytes except that 0x30/0x32 payloads are zeroed at capture time.
    uint8_t raw[IOHC_FRAME_BUFFER_SIZE];
    uint8_t rawLen;
    int16_t rssi;
    uint8_t freqIdx;
    bool valid;
  };

  struct IoHomeNodeStats
  {
    uint32_t nodeId;
    uint16_t packetCount;
    int16_t lastRssi;
    IoHomeCommand lastCommand;
    // Source-keyed discovery inventory. Both normal 0x29 pairing and
    // layout-compatible 0x2B SPE responses populate this same model.
    IoHomeProtocolIdentity protocolIdentity;
    bool beaconMarkerKnown=false,beaconMarked=false;
    uint8_t systemId=0;
    uint32_t beaconRevision=0;
    bool active;
  };

  static constexpr uint8_t kScanBufferSize = 32;
  static constexpr uint8_t kMaxTrackedNodes = 16;

  void startNetworkScan();
  void stopNetworkScan();
  bool isNetworkScanActive() const;
  const IoHomeScanEntry *scanBuffer() const;
  uint8_t scanBufferHead() const;
  const IoHomeNodeStats *nodeStats() const;
  const IoHomeProtocolIdentity *protocolIdentityForIoAddress(uint32_t iIoAddress) const;
  static const char *commandName(IoHomeCommand iCmd);

  struct IoHomeRadioHealth
  {
    bool initialized;
    RadioState radioState;
    ControllerState controllerState;
    bool passiveMode;
    bool networkScanActive;
    bool rxScanEnabled;
    bool preambleDetected;
    uint8_t currentFreqIdx;
    uint8_t lastResponseFreqIdx;
    int16_t lastRssi;
    bool currentRssiValid;
    int16_t currentRssi;
    bool lastLbtRssiValid;
    int16_t lastLbtRssi;
    uint8_t lastLbtAttempts;
    bool lastLbtBypassed;
    bool lastLbtAuthResponse;
    uint32_t lbtBusyCount;
    uint32_t lbtBypassCount;
    uint32_t lbtClearCount;
    uint32_t lbtInvalidRssiCount;
    uint8_t queueDepth;
    uint16_t dutyPermille;
    uint8_t initError;
    uint8_t initStatusByte;
    uint8_t initCommandStatus;
    uint16_t initDeviceErrors;
    uint16_t lastDeviceErrors;
    uint32_t tcxoStartupDelayUs;
    uint8_t tcxoStartupAttempts;
    uint8_t rfSwitchConfig;
    bool busyTimedOut;
    uint32_t txStartCount;
    uint32_t txDoneCount;
    uint32_t rxStartCount;
    uint32_t irqCount;
    uint32_t preambleIrqCount;
    uint32_t syncWordIrqCount;
    uint32_t rxDoneCount;
    uint32_t crcErrorCount;
    uint32_t timeoutCount;
    uint32_t irqPollHitCount;
    uint32_t preambleOnlyIrqCount;
    uint32_t rxReadFailCount;
    uint32_t rxFifoOverrunCount;
    uint32_t rxFifoEmptyCount;
    uint32_t rxParseFailCount;
    uint8_t lastRxLen;
    uint16_t lastRxIrqStatus;
    uint16_t lastIrqStatus;
    uint8_t lastOpStatusBefore;
    uint8_t lastOpStatusAfter;
    uint8_t lastTxSetStatus;
    uint16_t lastTxIrqImmediate;
  };

  IoHomeRadioHealth radioHealth() const;

  // Set own node ID (3-byte, 24-bit)
  void setOwnNodeId(uint32_t iNodeId);
  uint32_t getOwnNodeId() const;
  enum class Evidence : uint8_t {Unknown,No,Yes};
  struct TwoWayOutcome {
    bool valid=false,transportComplete=false,authenticatedExchange=false;
    Evidence deviceAccepted=Evidence::Unknown,actuationStarted=Evidence::Unknown,targetReached=Evidence::Unknown;
    uint32_t gateway=0,peer=0;
    IoHomeCommand command=IoHomeCommand::Execute;
    const char *failureReason="none";
    IoHomeCommandExchangeResult result=IoHomeCommandExchangeResult::Unknown;
  };
  const TwoWayOutcome &lastTwoWayOutcome() const {return mLastTwoWayOutcome;}
  struct TwoWayTracePoint {
    uint64_t id=0;
    uint32_t timeMs=0,timeUs=0,src=0,dst=0,gateway=0,frequencyHz=0;
    uint64_t txId=0,sessionId=0;
    bool associated=false,associationAmbiguous=false,requestSnapshot=false;
    uint32_t sessionStartMs=0,rxReadUs=0,preambleUs=0,syncUs=0;
    uint16_t preambleBytes=0,irq=0,deadlineMs=0;
    uint8_t ctrl0=0,ctrl1=0,command=0,length=0,state=0,attempt=0,lbtAttempts=0;
    int16_t lbtRssi=0,rxRssi=0;
    bool rxTimestampValid=false,activityTimestampValid=false,crcChecked=false,crcValid=false,lbtBypassed=false;
    TwoWayWakeBelief belief = TwoWayWakeBelief::Asleep;
    TwoWayWakeBeliefUse beliefUse = TwoWayWakeBeliefUse::NotLowPower;
    uint8_t powerSaveMode = 0xFF;
    uint32_t txDoneUs=0,txStartUs=0,rxReadyUs=0,rxReadyDelayUs=0,rxReadFailures=0,irqQueueOverflows=0;
    uint32_t dutyUsedMs=0,dutyLimitMs=0;
    uint32_t preambleIrqs=0,syncIrqs=0,crcErrors=0,parseFailures=0;
    bool txDoneValid=false,preambleEvidenceAvailable=false,syncEvidenceAvailable=false,softwarePhy=false;
    const char *failureReason="none",*attemptOutcome="observation";
    const char *event="none",*eventType="observation",*lbtResult="not_applied";
    IoHomeReplyRole replyRole=IoHomeReplyRole::None;
    bool attemptFinished=false,trustedStatus=false,authenticatedStatus=false,statusLayoutKnown=false;
    char payload[129]{};
  };
#ifndef IOHC_TWO_WAY_TRACE_CAPACITY
#define IOHC_TWO_WAY_TRACE_CAPACITY 24
#endif
  static_assert(IOHC_TWO_WAY_TRACE_CAPACITY>=8 && IOHC_TWO_WAY_TRACE_CAPACITY<=64,
                "2W trace capacity must be between 8 and 64");
  static constexpr uint8_t kTwoWayTraceCapacity=IOHC_TWO_WAY_TRACE_CAPACITY;
  const TwoWayTracePoint &twoWayTracePoint(uint64_t id) const {
    return twoWayTraceStorage()[(id - 1) % twoWayTraceCapacity()];
  }
  uint64_t twoWayTraceCount() const { return mTwoWayTraceCount; }
  void printTwoWayTrace() const;
  void configureDiagnosticStream(bool enabled,uint32_t node,uint8_t command);
  void configureCriticalDiagnosticStream(bool enabled) {mCriticalStream=enabled;}
  uint64_t currentTransactionId() const {return mTwoWaySessionId;}
  uint32_t diagnosticFilterEpoch() const {return mDiagnosticFilterEpoch;}
  const IoHomeStatusAttribution &statusAttribution() const {return mStatusAttribution;}
  void observeStatusAttribution(const IoHomeFrame &,IoHomeStatusAttribution::Source,bool layoutKnown);
  void printStatusAttribution() const;
  bool configureRadioTiming(bool enabled);
  void printRadioTiming();
  void recordRadioTiming(IoHomeTimingEvent event);
  struct ForeignPollCounters {
    uint32_t readIgnored=0, replyIgnored=0, unknownIgnored=0, scheduled=0, coalesced=0, linked=0, backoffPreserved=0;
    uint32_t source=0, destination=0;
    uint8_t command=0;
    IoHomeFollowUpDecision decision=IoHomeFollowUpDecision::Ignored;
  };
  const ForeignPollCounters &foreignPollCounters() const {return mForeignPollCounters;}
  void streamDiagnosticTrace();
  void setReadOnlyDiagnosticRf(bool enabled) {mReadOnlyDiagnosticRf=enabled;}
  bool pauseBackgroundPolls(uint32_t durationMs);
  uint32_t backgroundPollPauseRemaining() const;
  bool normalDutyMode() const;
  bool debugRfLimitsBypassed() const;
  bool diagnosticRfAdmissionAllowed() const;
  void setVerificationBlocked(uint32_t node,IoHomeVerificationEvidence::Result result) {mVerification=IoHomeVerificationEvidence{};mVerification.node=node;mVerification.result=result;}
  void clearTwoWayTrace();
  void printTwoWayAttemptCsv() const;
  struct RfCounters {
    uint64_t transmittedPackets=0,timeoutAttempts=0,correlatedReplies=0,completedStatusPolls=0,wrongPeerFrames=0;
    uint64_t damagedFirstReplies=0, repairedChallenges=0;
  };
  const RfCounters &rfCounters() const { return mRfCounters; }
  void observeForeignController(uint32_t node); // explicit known identity conflict, not an RF snapshot
  void observeReceivedIdentity(const IoHomeFrame &,const RadioReceiveEvidence &,RadioState);
  RadioReceiveEvidence receiveEvidence(uint8_t length) const;
  void printCollisionFirst() const;
  const IoHomeVerificationEvidence &verificationEvidence() const {return mVerification;}
  void printVerificationEvidence() const;
  const IoHomeCollisionEvidence &collisionFirst() const {return mCollisionFirst;}
  bool twoWayIdentityCollision() const { return mIdentityCollisionNode == mOwnNodeId && mOwnNodeId != 0; }

  bool requestFavorite(IoHomecontrolChannel *channel,bool store,uint8_t percent=0,bool clear=false);
  const IoHomeFavorite::State &favoriteState(uint8_t channel)const;
  bool enqueueFavorite(uint8_t channel,bool store,uint8_t percent);
  bool favoriteContext(const IoHomeQueueEntry &entry)const;
  void finishFavorite(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result);
  void serviceFavorites();
  std::unique_ptr<IoHomeFavorite::State[]> mFavorites;
  bool sendAutomaticPosition(IoHomecontrolChannel *channel,uint8_t percent);
  IoHomeAutomationLock automationLock(uint8_t channel) const;
  struct AutomationEvidence {
    IoHomeAutomationLock state=IoHomeAutomationLock::Unknown;
    uint32_t node=0,revision=0;
    uint8_t key[16]{};
  };
  struct OneWayModeEvidence {
    IoHomeOneWayMode mode=IoHomeOneWayMode::None;
    uint32_t node=0,revision=0,sender=0;
    uint8_t key[16]{},senderKey[16]{};
  };
  IoHomeOneWayMode linkedOneWayMode(uint8_t channel) const;
  bool resyncOneWayCounter(uint8_t channel,uint32_t expectedNode,uint16_t lastUsed,bool confirmed);

  uint32_t lastEnqueuedGeneration()const{return mNextObservationGeneration;}
  // Set system key (16 bytes AES-128)
  void setSystemKey(const uint8_t *iKey);
  const uint8_t *getSystemKey() const;
  void setOneWayBroadcastType(uint8_t iBroadcastType);
  uint8_t getOneWayBroadcastType() const;
  uint32_t oneWayBroadcastTarget(uint8_t iBroadcastType) const;
  // Map ETS device roles to the protocol class used for 1W typed broadcast.
  static uint8_t oneWayBroadcastTypeForEtsDeviceType(uint8_t iEtsDeviceType);
  // Resolve the capture-backed 1W Execute ACEI for a controller manufacturer.
  static uint8_t oneWayAceiForManufacturer(uint8_t iManufacturer);
  // VELUX keeps the proven short-repeat timing; other identities follow the
  // reference hardware's long preamble on every copy in a 1W burst.
  static uint16_t oneWayRepeatPreambleForManufacturer(uint8_t iManufacturer);
  static OneWayCopyShape oneWayCopyShape(OneWayPowerClass iPowerClass,
                                         uint8_t iManufacturer,
                                         uint8_t iCopyIndex, uint16_t wakePreamble = 0);
  static bool somfyOneWayWakeWarning(OneWayPowerClass power, uint8_t manufacturer, uint16_t wakeMs);
  static const char *oneWayPowerClassName(OneWayPowerClass iPowerClass);
  static OneWayEnrollmentFinalizer resolveOneWayEnrollmentFinalizer(
      OneWayEnrollmentFinalizer iConfigured, uint8_t iManufacturer);
  static const char *oneWayEnrollmentFinalizerName(OneWayEnrollmentFinalizer iFinalizer);
  IoHomecontrolChannel *oneWayProfileForChannel(IoHomecontrolChannel *iChannel) const;
  uint8_t effectiveOneWayAcei(IoHomecontrolChannel *iChannel) const;
  OneWayDestinationMode effectiveOneWayDestinationMode(IoHomecontrolChannel *iChannel) const;
  uint8_t effectiveOneWayEnrollmentClassMask(IoHomecontrolChannel *iChannel) const;
  OneWayPowerClass effectiveOneWayPowerClass(IoHomecontrolChannel *iChannel) const;

  // Set pointer to parent module (for channel callbacks)
  void setModule(IoHomecontrol *iModule);

  // Get current state
  bool configureCarrierSense(bool adaptive, int16_t fixed);
  bool adaptiveCarrierSense() const { return bool(mAdaptiveCca); }
  int16_t carrierSenseThreshold() const;
  IoHomeRadioPolicy &hostRadioPolicy(){return mHostRadioPolicy;}
  bool idleForManagedOperation() const {
    return mState==ControllerState::Idle&&queueEmpty()&&!mCurrentCmd.active&&!mInboundActive&&!mPassiveMode&&!mGatewayMode&&
        !mOneWayKeyReceiveActive&&!mKeyExtractArmed&&!mControllerImport.active()&&mControllerImport.stage()!=IoHomeControllerKeyImport::Stage::Verified&&!mNetworkScanActive&&!registerReadActive()&&!mObjectRead.active()&&!mReceiveConfiguration.active()&&
        mGetKeyOfNode.stage!=GetKeyStage::Waiting&&mGetKeyOfNode.authentication!=GetKeyAuthentication::Pending&&mLimitationOwner==0xFF;
  }
  ControllerState state() const;

  // Shared production builder for software/bench qualification. Extended
  // form derives from the authenticated working request, not the peer 3C.
  static bool buildControllerChallengeResponse(IoHomeFrame &oFrame,
      uint32_t iSource, uint32_t iDestination, const IoHomeFrame &iWorkingRequest,
      const uint8_t iChallenge[6], const uint8_t iKey[16]);

  // Pure 2W exchange classification helpers. These intentionally only inspect
  // the original request and the candidate response; they do not touch radio
  // state, timers, retries, or channel state. Unit tests can call these directly.
  enum class FirstResponseDisposition : uint8_t
  {
    Ignore,
    DirectComplete,
    NeedAuth
  };

  enum class FinalResponseDisposition : uint8_t
  {
    Ignore,
    Accept
  };

  static bool frameMatchesExchangeEndpoints(const IoHomeFrame &iRequest,
                                            const IoHomeFrame &iCandidate);
  static FirstResponseDisposition classifyFirstResponse(const IoHomeFrame &iRequest,
                                                        const IoHomeFrame &iCandidate);
  static FinalResponseDisposition classifyFinalResponse(const IoHomeFrame &iRequest,
                                                        const IoHomeFrame &iCandidate);

  // Pure status/position decoding helpers. These freeze the reference-compatible
  // raw position rules independently of channel callbacks and radio state.
  static constexpr uint16_t kPositionRawTolerance = 100;

  struct PositionDecodeResult
  {
    bool hasTargetPosition;
    float targetPositionPercent;
    bool hasCurrentPosition;
    float currentPositionPercent;
    bool moving;
  };

  static bool rawPositionToPercent(uint16_t iRaw, float &oPercent);
  static bool rawPositionNear(uint16_t iA, uint16_t iB);
  static PositionDecodeResult decodePositionStatus(uint16_t iTargetRaw,
                                                   uint16_t iCurrentRaw,
                                                   bool iStopped);
  static bool decodeTiltRaw(uint16_t iRaw, float &oPercent);

  // Radio RSSI of last received packet
  int16_t lastRssi() const;

  bool configureLinkedRemoteSettling(uint16_t quietMs);
  bool configureRemoteSettling(uint8_t group,uint16_t channelMask,uint16_t quietMs);
  struct ChallengeTiming {
    uint32_t peer=0,rxReadUs=0,hmacStartUs=0,hmacEndUs=0,prepareStartUs=0,prepareEndUs=0,txRequestUs=0,txAcceptedUs=0,txDoneObservedUs=0,rxRearmedUs=0;
    uint16_t cachedIrq=0;uint8_t frequency=0xFF;int8_t prepareResult=0,txResult=0;
    bool hmacRecorded=false,prepareRecorded=false,txRequested=false,txAccepted=false,txDoneObserved=false,rxRearmed=false;
  };
  bool enableChallengeTiming(bool enabled);
  const ChallengeTiming *lastChallengeTiming()const{return mChallengeTimings&&mChallengeTimingCount?&mChallengeTimings[(mChallengeTimingCount-1)%8]:nullptr;}
  void printChallengeTiming()const;
  Radio &radio();
  const Radio &radio() const;

private:
  struct HeatingNameProof {uint32_t node=0,gateway=0,revision=0,receivedMs=0,lastAttemptMs=0;uint8_t key[16]{},systemKey[16]{},channel=0xFF;IoHomeAdelis::HeatingModel model=IoHomeAdelis::HeatingModel::Unknown;bool attempted=false;std::unique_ptr<HeatingNameProof> next;};
  std::unique_ptr<HeatingNameProof> mHeatingNames;
  struct AtlanticPoll {uint32_t node=0,gateway=0,revision=0,dueMs=0,token=0;uint8_t key[16]{},systemKey[16]{},channel=0xFF,model=0;uint16_t seconds=0;std::unique_ptr<AtlanticPoll> next;};
  std::unique_ptr<AtlanticPoll> mAtlanticPolls;
  struct ApplianceClockSync {
    uint32_t node=0, revision=0, gateway=0, dueMs=0, token=0;
    uint8_t key[16]{}, systemKey[16]{}, misses=0;
    bool enabled=false;
  };
  std::unique_ptr<ApplianceClockSync[]> mMalicioClockSync, mAllureClockSync;
#ifdef TEST_NATIVE
  IoHomeMalicioClock::CivilTime mTestMalicioLocalTime{};
#endif
  IoHomeMalicioClock::CivilTime malicioLocalTime() const;
  void serviceMalicioClocks();
  void serviceAllureClocks();
#ifndef TEST_NATIVE
  void serviceApplianceReadings();
  struct AppliancePoll {
    uint32_t revision=0, gateway=0, dueMs=0, valid=0, unavailable=0;
    uint32_t received[IoHomeApplianceReadings::FieldCount]{};
    IoHomeApplianceReadings::Model model=IoHomeApplianceReadings::Model::Off;
    uint8_t next=0;
  };
  std::unique_ptr<AppliancePoll[]> mAppliancePolls;
  uint32_t mApplianceServiceMs=0, mApplianceToken=0;
  uint8_t mApplianceChannel=0xFF, mNextApplianceChannel=0;
  IoHomeApplianceReadings::Read mApplianceRead{};
#endif
  void serviceAtlanticPolls();
  bool requestHeatingNameQualification(IoHomecontrolChannel *);
  void recordHeatingModelName(IoHomecontrolChannel *,const uint8_t *,uint8_t,uint32_t);
  struct SolarSensorNode {IoHomeSensorSubscription::State state;std::unique_ptr<SolarSensorNode> next;};
  std::unique_ptr<SolarSensorNode> mSolarSensors;
  uint32_t mNextSolarToken=0;
  SolarSensorNode *findSolarSensor(uint8_t channel)const;
  bool solarIdentityMatches(const IoHomeSensorSubscription::State &)const;
  bool solarEntryMatches(const IoHomeQueueEntry &)const;
  bool queueSolarSensor(IoHomecontrolChannel *,uint16_t,bool retryAllowance);
  void serviceSolarSensors();
  void finishSolarSensor(const IoHomeQueueEntry &,IoHomeCommandExchangeResult);
  std::unique_ptr<ChallengeTiming[]> mChallengeTimings;
  uint32_t mChallengeTimingCount=0,mLastRxReadUs=0;
  bool mChallengeCritical=false;
  ChallengeTiming *activeChallengeTiming(){return mChallengeCritical&&mChallengeTimings&&mChallengeTimingCount?&mChallengeTimings[(mChallengeTimingCount-1)%8]:nullptr;}
  struct RemoteSettleGroup {
    struct Member {uint32_t node=0,revision=0;uint8_t key[16]{};} members[16];
    uint32_t gateway=0,firstMs=0,lastMs=0,dispatchedMs=0;
    uint8_t systemKey[16]{};
    uint32_t mappingHash=0;
    uint16_t mask=0,quietMs=0;bool pending=false,dispatched=false,linkedMap=false;
  };
  std::unique_ptr<RemoteSettleGroup[]> mRemoteSettling;
  uint32_t mLastManagedRfMs=0;bool mManagedRfObserved=false;
  uint32_t linkedRemoteMapHash()const;
  bool remoteSettleIdentityValid(const RemoteSettleGroup &group) const;
  bool settleRemoteActivity(uint32_t source);
  void serviceRemoteSettling();
  ForeignPollCounters mForeignPollCounters;
  struct ForeignPollObservation {uint32_t fingerprint=0, timeMs=0; bool valid=false;};
  ForeignPollObservation mForeignPollObservations[16]{};

  enum class TxContext : uint8_t
  {
    InitialStartFrame,
    ContinuationFrame,
    AuthResponse
  };

  enum class LbtContext : uint8_t
  {
    Bypass,
    Normal,
    AuthResponse
  };

  enum class DiscoverySendPhase : uint8_t
  {
    SetFrequency,
    SetPreamble,
    StartTransmit
  };

  struct DiscoveryTimingTrace
  {
    uint32_t hopStartUs;
    uint32_t freqReadyUs;
    uint32_t preambleReadyUs;
    uint32_t txStartUs;
    uint32_t txDoneUs;
    uint32_t rxReadyUs;
    uint32_t rxBusyCount;
    uint32_t rotations;
    uint32_t preambleHolds;
    uint32_t syncHolds;
    uint32_t firstPreambleUs;
    uint32_t firstSyncUs;
    uint32_t firstPacketUs;
    uint32_t lastPacketUs;
    uint32_t maxLoopUs;
    uint32_t maxRxHotPathUs;
    uint32_t maxProcessingUs;
    uint32_t packets;
    uint32_t crcBefore,parseBefore,retunesBefore,overflowBefore;
  };

  struct PendingDiscoveryResponse
  {
    IoHomeFrame frame;
    uint32_t source;
    uint32_t destination;
    uint32_t receivedAtUs;
    int16_t rssi;
    uint8_t frequencyIndex;
    uint8_t rawLength;
    uint8_t raw[IOHC_FRAME_BUFFER_SIZE];
  };
  static constexpr uint8_t kPendingDiscoveryCapacity = 24;
  PendingDiscoveryResponse mPendingDiscovery[kPendingDiscoveryCapacity]{};
  uint8_t mPendingDiscoveryCount = 0;
  uint8_t mPendingDiscoveryHighWater = 0;
  uint32_t mPendingDiscoveryOverflow = 0;
  uint32_t mPendingDiscoveryOverflowReported = 0;
  uint32_t mDiscoveryResponsesReceived = 0;
  uint32_t mDiscoveryBroadcastsSent = 0;
  uint32_t mDiscoveryDuplicates = 0;
  uint32_t mDiscoveryUniqueNodes = 0;
  uint32_t mDiscoverySeenNodes[kPendingDiscoveryCapacity]{};
  uint32_t mDiscoveryParseFailures = 0;
  uint32_t mDiscoveryStartCrcErrors = 0;
  uint32_t mDiscoveryStartPreambleDetections = 0;
  uint32_t mDiscoveryStartSyncDetections = 0;
  uint32_t mDiscoveryLoopStartedUs = 0;
  bool mDiscoveryMetadataDirty = false;
  void enqueueDiscoveryResponse();
  void processPendingDiscoveryResponses();

  Radio mRadio;
  IoHomecontrol *mModule;

  // Own identity
  uint32_t mOwnNodeId;
  uint32_t mIdentityCollisionNode=0;
  IoHomeCollisionEvidence mCollisionFirst{};
  IoHomeVerificationEvidence mVerification{};
#if IOHC_TWO_WAY_TRACE_HEAP
  IoHomeDiagnosticArray<TwoWayTracePoint,kTwoWayTraceCapacity> mTwoWayTraceHeap;
  TwoWayTracePoint mTwoWayTrace[1]{};
#else
  TwoWayTracePoint mTwoWayTrace[kTwoWayTraceCapacity]{};
#endif
  uint8_t twoWayTraceCapacity() const {
#if IOHC_TWO_WAY_TRACE_HEAP
    if (!mTwoWayTraceHeap) return 1;
#endif
    return kTwoWayTraceCapacity;
  }
  uint64_t firstRetainedTwoWayTraceId() const {
    const auto capacity = twoWayTraceCapacity();
    return mTwoWayTraceCount > capacity ? mTwoWayTraceCount - capacity + 1 : 1;
  }
  TwoWayTracePoint *twoWayTraceStorage() {
    return const_cast<TwoWayTracePoint *>(static_cast<const IoHomeController &>(*this).twoWayTraceStorage());
  }
  const TwoWayTracePoint *twoWayTraceStorage() const {
#if IOHC_TWO_WAY_TRACE_HEAP
    if (mTwoWayTraceHeap) return mTwoWayTraceHeap.get();
#endif
    return mTwoWayTrace;
  }
  TwoWayTracePoint &editTwoWayTracePoint(uint64_t id) {
    return twoWayTraceStorage()[(id - 1) % twoWayTraceCapacity()];
  }
  TwoWayOutcome mLastTwoWayOutcome;
  uint64_t mTwoWayTraceCount=0,mTwoWayTraceFirst=1;
  uint64_t mDiagnosticStreamCursor=0;
  uint32_t mDiagnosticStreamNode=0;
  uint8_t mDiagnosticStreamCommand=0xFF;
  bool mDiagnosticStream=false,mReadOnlyDiagnosticRf=false;
  uint32_t mBackgroundPollPauseUntil=0;
  uint32_t mDiagnosticFilterEpoch=0,mDiagnosticFiltered=0,mDiagnosticDropped=0;
  uint32_t mCriticalWindowMs=0,mCriticalDropped=0;
  uint8_t mCriticalTokens=4;bool mCriticalStream=false;
  IoHomeStatusAttribution mStatusAttribution{};
  uint32_t mForeignPollNode=0,mForeignPollController=0,mForeignPollAtMs=0;
  uint64_t mTwoWayTxId=0,mTwoWaySessionId=0;
  RfCounters mRfCounters;
  char mAttemptTxPayload[129]{};
  bool mResponseTimeoutRecorded=false,mAttemptTxDoneValid=false,mDamagedFirstReply=false;
  uint64_t mAttemptTimeoutTrace=0;
  uint32_t mAttemptTimeoutGeneration=0;
  uint32_t mAttemptTxStartUs=0,mAttemptTxDoneUs=0,mAttemptRxReadyUs=0;
  IoHomeFrame mExchangeRequestFrame;
  uint8_t mExchangeRequestWireLength=0;
  uint64_t mExchangeRequestSessionId=0;
  uint8_t mExchangeRequestFrequency=0xFF;
  void recordTwoWayTrace(const char *event,const IoHomeFrame &frame,uint8_t wireLength=0);
  uint8_t mSystemKey[16];

  // State machine
  ControllerState mState;
  uint32_t mStateTimer;
  uint32_t mNextObservationGeneration=0;
  uint32_t mBatteryObjectConsumedToken=0;
  IoHomeBatteryDiagnostic mBatteryDiagnostics[16]{};
  void observeBatteryDiagnostic(const IoHomeQueueEntry &entry,IoHomeBatteryDiagnostic::State state);
  uint8_t mBatterySequenceChannel=0xFF,mBatterySequenceIndex=0,mBatterySequenceKey[16]{};
  uint32_t mBatterySequenceNode=0,mBatterySequenceRevision=0,mBatterySequenceToken=0;
  void serviceBatteryObjects();
  void serviceDynamicActuators();
  DynamicActuatorState mDynamicActuators[16]{};
  uint8_t mDynamicSequenceChannel=0xFF,mDynamicSequenceIndex=0;
  uint32_t mDynamicSequenceToken=0;
  bool mDynamicEventTrace=false;
  uint32_t mStatusProbeOwner=0,mStatusProbeGeneration=0;
  uint8_t mStatusProbeSystemKey[16]{};
  IoHomeControllerKeyImport mControllerImport;
  uint32_t mControllerImportNext=0,mControllerImportRevision=0;
  uint8_t mControllerImportSystemKey[16]{},mControllerImportMemberChannel=0xFF;
  IoHomeProtocolIdentity mControllerImportMemberIdentity{};
  bool mControllerImportTxPending=false;
  bool controllerImportContextMatches()const;
  void serviceControllerKeyPull();
  void processControllerKeyPullFrame();
  StatusProbeInterpretation mStatusProbeInterpretation=StatusProbeInterpretation::Raw;
  bool statusProbeContextMatches(const IoHomeQueueEntry &) const;
  IoHomeObjectTransfer mObjectRead;
  struct NaiaControl {
    IoHomeNaiaControl::Request request = IoHomeNaiaControl::Request::StartOverride;
    IoHomeNaiaControl::Phase phase = IoHomeNaiaControl::Phase::Mode;
    IoHomeNaiaControl::Status status = IoHomeNaiaControl::Status::Idle;
    uint32_t gateway=0, peer=0, revision=0, started=0, token=0, zoneRead=0, maskRead=0;
    uint16_t target=0;
    uint8_t channel=0xFF, hours=0, mode=0;
    uint8_t key[16]{}, systemKey[16]{};
    bool knxRequest=false;
    bool pending() const { return status == IoHomeNaiaControl::Status::Pending; }
  };
  NaiaControl mNaiaControl;
  bool mNaiaObjectWriting=false;
  void serviceNaiaControl();
  bool beginNaiaObjectWrite(uint16_t offset, uint8_t length);
  bool naiaWriteContext(const IoHomeQueueEntry &entry) const;
  bool naiaControlBound() const;
  bool naiaControlAllowed() const;
  void finishNaiaControl(IoHomeNaiaControl::Status status);
  uint32_t mObjectReadToken=0,mObjectReadPeer=0,mObjectReadRevision=0;
  uint8_t mObjectReadChannel=0xFF,mObjectReadKey[16]{};
  struct ObjectReadTiming {uint32_t node=0,revision=0,budgetMs=30000;uint16_t gapMs=0;uint8_t key[16]{};};
  std::unique_ptr<ObjectReadTiming[]> mObjectReadTiming;
  uint16_t mObjectReadGapMs=0;
  uint32_t mObjectReadReadyMs=0;
  enum class AtlanticObjectModel : uint8_t { None, Alfea, Naia };
  AtlanticObjectModel mAtlanticObjectModel=AtlanticObjectModel::None;
  bool mAtlanticPreparing=false;
  bool naiaReadComplete() const;
  bool mNaiaStatusRetried=false;
  uint32_t mAtlanticObjectStartedMs=0;
  uint32_t mAtlanticCompletedMs=0;
  uint16_t mAtlanticObjectOffset=0;
  bool mAtlanticDataOpenPending=false;
  bool beginObjectRead(IoHomecontrolChannel *, uint8_t provider, uint16_t key, uint16_t offset,
                       uint16_t span, AtlanticObjectModel model);
  struct ForeignObjectReadActivity { uint32_t node=0, heardMs=0; };
  ForeignObjectReadActivity mForeignObjectRead[16]{};
  void observeForeignObjectTransfer(const IoHomeFrame &frame, const RadioReceiveEvidence &evidence);
  void serviceObjectRead();
  void serviceAtlanticRegisterRead();
  bool decodeAtlanticJobReply(const IoHomeQueueEntry &,IoHomeAtlanticRead::Sample &)const;
  void finishAtlanticRegisterRead(const IoHomeQueueEntry &,IoHomeCommandExchangeResult);
  bool atlanticRegisterContextMatches(const IoHomeQueueEntry &) const;
  std::unique_ptr<IoHomeAtlanticRead::State> mRegisterRead;
  bool startAtlanticRegisterJob(IoHomecontrolChannel *channel, uint8_t family, uint8_t first, uint8_t count,
                                IoHomeAtlanticRead::Model model, bool urgentStop, bool scheduledAppliance = false);
  bool registerReadActive() const {return mRegisterRead&&mRegisterRead->active;}
  uint32_t mRegisterReadPeer=0,mRegisterReadRevision=0,mRegisterReadGateway=0,mRegisterReadStarted=0,mRegisterReadNext=0,mRegisterReadLastStart=0,mNextRegisterReadToken=0;
  uint8_t mRegisterReadKey[16]{},mRegisterReadSystemKey[16]{};
  bool mRegisterReadPending=false,mRegisterReadCooldown=false;
  bool enqueueObjectReadPart(bool opening);
  PrioritySample mPrioritySamples[16][8]{};
  SensorInformationSample mSensorInformationSamples[16]{};
  SensorSample mSensorSamples[16]{};
  void servicePriorityRefresh();
  bool enqueuePriority(IoHomecontrolChannel *channel, uint8_t priority, bool automationPoll);
  void serviceAutomationPriorityPoll();
  void finishAutomationPriorityPoll(const IoHomeQueueEntry &entry, IoHomeCommandExchangeResult result);
  struct AutomationPriorityPoll {
    enum class Phase : uint8_t { Initial, Waiting, Retry, Locked, Done };
    uint32_t node = 0, revision = 0, sinceMs = 0;
    uint8_t key[16]{}, misses = 0;
    Phase phase = Phase::Initial;
  };
  AutomationPriorityPoll mAutomationPriorityPolls[16]{};
  void serviceSensorMonitors();
  SensorMonitor mSensorMonitors[16]{};
  uint8_t mNextSensorMonitor=0;
  uint8_t mCurrentFreqIdx;

  // Command queue (circular buffer)
  IoHomeQueueEntry mCmdQueue[IOHC_CMD_QUEUE_SIZE];
  uint8_t mQueueHead;
  uint8_t mQueueTail;

  // Current command being processed (for retry on timeout)
  IoHomeQueueEntry mCurrentCmd;

  // Current TX frame
  IoHomeDurableReservation mReservationJournal;
  bool mReservationLoaded[16]{};
  uint32_t mReservationNodes[16]{};
  uint16_t mReservationWatermarks[16]{};
  uint8_t mReservationKeys[16][16]{};
  uint16_t mReservationDurableWatermarks[16]{};
  bool mReservationDurableKnown[16]{};
  uint32_t mReservationSkipped[16]{};
  bool mReservationPossibleDesync[16]{};
  bool mReservationFailed = false;
  OneWayRecovery mOneWayRecovery = OneWayRecovery::Ready;
  void qualifyImmediateReply(IoHomeReplyRole role, ControllerState state, IoHomeCommand command);
  void invalidateImmediateReply();
  bool replyIdentityValid() const;
  bool inboundStatusContextValid() const;
  void clearInboundStatus(const char *reason);
  uint8_t statusAckFrequency() const;
  bool mReplyGrant=false;
  IoHomeReplyRole mReplyRole=IoHomeReplyRole::None;
  ControllerState mReplyState=ControllerState::Idle;
  IoHomeCommand mReplyCommand=IoHomeCommand::ChallengeResponse;
  uint8_t mReplyChannel=0xFF;
  uint32_t mReplyRevision=0, mReplyChannelNode=0;
  bool mReplyChannelPaired=false;
  uint8_t mReplyKey[16]{};
  uint32_t mReplyReceivedMs=0, mLastRxReadMs=0, mReplyPeer=0, mReplyOwner=0;
  uint64_t mReplySession=0;
  uint8_t mReplyFrequency=0xFF;
  bool mCorrelatedStatusReply=false;
  uint32_t mCcaRetryMs=0;
  bool mCcaWaiting=false;
  uint8_t mCcaBusySamples=0;
  bool mLastLbtQualifiedReply=false;
  uint64_t mCcaCandidate=0;
  bool mCcaCandidateValid=false;
  RadioError startControllerTransmit(const uint8_t *iData, uint8_t iLength, bool blocking = false,
                                     IoHomeReplyRole allowedRole = IoHomeReplyRole::None,
                                     const IoHomeAttemptPlan *iAttemptPlan = nullptr);
  IoHomeFrame mTxFrame;
  IoHomeFrame mRxFrame;
  IoHomeFrame mPairSetConfigRequest;
  uint8_t mTxBuffer[IOHC_FRAME_BUFFER_SIZE];
  uint8_t mTxLen;
  uint8_t mRxBuffer[IOHC_FRAME_BUFFER_SIZE];
  uint8_t mRxRawLen = 0; // length of the last raw frame read into mRxBuffer
  uint32_t mRxParseFailCount;

  // 1W repeat transmission state
  uint8_t mTx1WRepeatRemaining = 0; // remaining 1W repeats (0 = done)
  uint32_t mTx1WRepeatTimer = 0;    // millis timestamp for next repeat
  bool mTx1WHopFrequencies = false; // queued 1W commands hop channels per repeat

  // TX timing diagnostics/guard. Long io-homecontrol preambles can exceed the
  // generic 500 ms TX timeout on SX1276, especially for 1W learn/key frames.
  uint16_t mCurrentTxPreambleSymbols = IOHC_PREAMBLE_SHORT;

  // Live IRQ/FIFO trace for the 1W key transfer (0x30) TX (PairDiag only).
  // Edge-logs the SX1276 FSK IRQ + OpMode registers while waiting for PacketSent
  // so a stalled 0x30 (FIFO never drains) can be told apart from a clean TX.
  uint32_t mPairDiag1WTxPollTimer = 0;    // millis of last poll sample (0 = none yet)
  uint16_t mPairDiag1WTxLastIrq = 0xFFFF; // last sampled (irq1<<8)|irq2, 0xFFFF = none
  uint8_t mPairDiag1WTxSampleCount = 0;   // logged edge samples this TX (capped)

  // 2W challenge-response auth state (for authenticated commands like SetName)
  bool mAuthResponseSent = false; // true after sending ChallengeResponse, reset on new command
  bool mWaitingFinalResponse = false;
  bool mSawChallenge = false;
  uint32_t mResponseTimeoutMs = IOHC_RX_TIMEOUT_MS;
  uint32_t mRetryAtMs = 0;
  uint32_t mExchangeStartMs = 0;
  ExchangeDiagnostics mExchangeDiagnostics{};
  uint32_t mExchangeStartRxDoneCount = 0;
  uint32_t mExchangeStartCrcErrorCount = 0;
  uint32_t mExchangeStartPreambleCount = 0;
  uint32_t mExchangeStartParseFailCount = 0;
  uint32_t mExchangeStartReadFailCount = 0;
  uint32_t mExchangeStartSyncCount = 0;
  uint32_t mExchangeRequestTxEndUs = 0;
  uint32_t mDirectedRequestTxStartUs = 0;
  uint32_t mDirectedRequestTxEndUs = 0;
  uint32_t mDirectedRxReadyUs = 0;
  uint32_t mDirectedFirstPreambleUs = 0;
  uint32_t mDirectedFirstSyncUs = 0;
  bool mDirectedWrongSourceSeen = false;
  bool mDirectedWrongCommandSeen = false;
  uint32_t mExchangeAuthTxEndUs = 0;
  bool mExchangeRequestTxEndValid = false;
  bool mExchangeAuthTxEndValid = false;
  ResponseTimingSample mLastResponseTimingSample{};
  DiagnosticFpSample mLastDiagnosticFpSample{};
  std::unique_ptr<OneWayModeEvidence[]> mOneWayModes;
  std::unique_ptr<AutomationEvidence[]> mAutomationLocks;
  bool mTrustRxPosition = true; // false while dispatching an immediate Execute reply

  // Passive UNKNOWN_86 (0x86) observation. No semantics are assumed; only the
  // raw frame and any traffic between the same node pair are logged.
  bool mUnknown86Pending = false;
  uint32_t mUnknown86Source = 0;
  uint32_t mUnknown86Dest = 0;
  uint32_t mUnknown86ObservedAtMs = 0;
  uint16_t mUnknown86Count = 0;

  // Pairing state
  uint8_t mPairingChannel;
  PairStartStatus mLastPairStartStatus = PairStartStatus::Ok;
  ControllerState mLastPairStartBlockedState = ControllerState::Idle;
  PairingTelemetry mPairingTelemetry{};
  OneWayEnrollmentTraceEntry mOneWayEnrollmentTrace[kOneWayEnrollmentTraceSize]{};
  uint8_t mOneWayEnrollmentTraceCount = 0;
  int8_t mOneWayEnrollmentActiveTrace = -1;
  uint8_t mPairingChallenge[6];
  bool mPairDeclaredIdentity=false;
  bool mPairDirectedRxChannel=false;
  uint8_t mPairDirectedRxFrequency=0xFF;
  uint32_t pairingDirectedTxFrequency()const;
  uint8_t mPairPushFrequency = 0xFF;
  uint32_t mPairKeyOwner = 0;
  uint8_t mPairSessionKey[16]{};
  uint32_t mDiscoveredNodeId;
  IoHomeProtocolIdentity mPairProtocolIdentity{};
  // Optional 2W target supplied by the caller. Discovery is broadcast, but a
  // response must not bind this pairing transaction to another learn-mode device.
  uint32_t mPairingKnownNodeId;
  uint8_t mPairKeyExchangeAttempts;
  uint8_t mPairDiscoverConfirmAttempts = 0;
  PairingDiscoverConfirmMode mPairDiscoverConfirmMode = PairingDiscoverConfirmMode::Send;
  uint16_t mPairKeyInitDelayMs = IOHC_PAIR_KEY_INIT_DELAY_DEFAULT_MS;
  uint16_t mPairDiscoveryTxPreamble = 0;
  uint16_t mPairAcceptedDiscoveryPreamble = 0;
  uint32_t mPairKeyExchangeStartTime;
  uint8_t mPairingFreqIdx;
  uint8_t mDiscoveryLastTxFreqIdx = 0xFF;
  uint8_t mDiscoverySweep; // diagnostic discovery: current full-sweep attempt (0-based)
  uint16_t mDiagnosticDiscoveryListenMs = 0; // zero selects recovered destination/CTRL1 timing
  uint16_t mDiscoveryBudgetMs = IOHC_DISCOVERY_LISTEN_MS;
  bool mDiscoveryRxWindowStarted = false;
  IoHomeDiscoveryFamily mDiscoveryFamily=IoHomeDiscoveryFamily::Actuator;
  bool mPrivateDiscoveryF8=false;
  PrivateDiscoveryReply mPrivateDiscoveryReply{};
  bool mSessionSystemIdKnown=false;
  uint8_t mSessionSystemId=0,mSessionSystemKey[16]{};
  IoHomeReceiveConfiguration mReceiveConfiguration;
  uint32_t mRcmPeer=0,mRcmRevision=0,mRcmToken=0;
  uint8_t mRcmChannel=0xFF,mRcmKey[16]{},mRcmGlobalKey[16]{};
  GetKeyOfNodeResult mGetKeyOfNode{};
  uint32_t mNextKeyPrimitiveToken=0;
  IoHomeOneWayInbox mOneWayInbox{};
  void replayOneWayFrame();
  IoHomeRxHold mRxHold{};
  IoHomeRxHold::Disposition mLastRxHoldDisposition=IoHomeRxHold::Disposition::Idle;
  bool holdIdleReceiveActivity(uint32_t now,bool preamble,bool sync);
  bool holdReceiveActivity(uint32_t now,bool preamble,bool sync,uint32_t maximum,uint32_t syncGrace=20000);
  RxScanMeasurements mRxScanMeasurements{};
  IoHomeRadioDiversity mRadioDiversity{};
  DiscoverySession mDiscoverySession{};
  uint32_t mDiscoverySweepAccepted=0;
  uint32_t mPairingStartTime;
  DiscoverySendPhase mDiscoverySendPhase;
  DiscoveryTimingTrace mDiscoveryTimingTrace;
  bool mDiscoverySPE; // encrypted discovery mode
  // Standard (non-encrypted) discovery mirrors a TaHoma box, which broadcasts
  // both the classic DiscoverRequest (0x28 -> 0x00003B) and the alternative
  // Discover2ERequest (0x2E -> 0x00003F) per frequency. This flag selects the
  // 0x2E frame for the second transmit within one frequency step.
  bool mDiscoveryAltFrame = false;
  uint8_t mPairSetConfigChallenge[6];
  enum class PairEnrichmentStep : uint8_t
  {
    Name = 0,
    GeneralInfo1 = 1,
    GeneralInfo2 = 2,
    GeneralInfo3 = 3,
    Complete = 4,
  };
  PairEnrichmentStep mPairEnrichmentStep = PairEnrichmentStep::Name;
  uint8_t mPairKeyTransferChallenge[6];
  IoHomeFrame mPairRecoveryRequest;
  uint8_t mPairRecoveryChallenge[6]{};
  uint8_t mPairRecoveryAttempts=0;
  uint32_t mPairRecoveryStartedMs=0,mPairRecoveryChannelNode=0,mPairRecoveryRevision=0;
  uint8_t mPairRecoveryChannelKey[16]{};
  bool mPairRecoveryAuthSent=false;
  IoHomeFrame mPairLaunchKeyTransferFrame;
  IoHomeFrame mPairPulledKeyFrame;
  uint8_t mPairPulledKey[16];
  uint8_t mPairPullFrequency = 0xFF;
  uint8_t mPairPullAttempts = 0,mPairPullLaunchAttempts=0;
  bool mPairLaunchChallengeValid=false,mPairProofChallengeValid=false;
  uint8_t mPairPullAuthChallenge[6];
  uint8_t mPairing1WStage = 0; // 0=announce, 1=add, 2=remove, 3=stop, 4=down
  bool mConfirmExistingOneWayEnrollment = false;
  Pairing1WMode mRequestedPairing1WMode = Pairing1WMode::RemoveAdd;
  Pairing1WMode mPairing1WMode = Pairing1WMode::RemoveAdd;
  uint8_t mPairing1WBroadcastType = 0;
  OneWayEnrollmentFinalizer mPairing1WFinalizer = OneWayEnrollmentFinalizer::None;
  OneWayPairingProfileId mPairing1WProfileId = OneWayPairingProfileId::Generic;
  OneWayEnrollmentDestinationPolicy mPairing1WEnrollmentDestinationPolicy = OneWayEnrollmentDestinationPolicy::Automatic;
  uint8_t mPairing1WEnrollmentClassMask = IOHC_1W_ENROLL_CLASS_ALL;
  uint8_t mPairing1WAddDestinationIndex = 0;
  uint16_t mPairing1WAddSequence = 0;
  uint32_t mPairing1WEnrollmentOpenedAt = 0;
  uint32_t mPairing1WStopStartedAt = 0;
  uint32_t mPairing1WDownStartedAt = 0;
  uint8_t mDefault1WBroadcastType = 0;
  Pairing2WMode mPairing2WMode = Pairing2WMode::Normal;
  bool mPairing2WExperimental = false; // true only when entered via explicit pair2w-exp diagnostic command

  // Receive-side authentication state
  IoHomeFrame mPendingAuthFrame; // saved unsolicited frame awaiting verification
  uint8_t mAuthChallenge[6];     // challenge we sent for receive-side auth
  uint32_t mAuthSrcNodeId;       // source node of the unsolicited frame
  uint8_t mAuthChannelIdx;       // channel index for the pending auth

  bool mInboundActive=false, mInboundVerified=false;
  uint8_t mInboundFrequency=0xFF;
  uint32_t mInboundReceivedMs=0; // Original event MCU packet-read time, not proof arrival.

  // StatusUpdateResponse ACK copy state (receive channel, then remaining channels)
  uint32_t mStatusAckDestNodeId;
  uint8_t mStatusAckFreqIdx;

  // Passive mode (listen-only key extraction)
  bool mPassiveMode;
  IoHomeFrame mPassiveKeyInit;  // saved KeyInitTransfer frame
  uint8_t mPassiveChallenge[6]; // challenge from observed ChallengeRequest
  uint32_t mPassivePairNodeId;  // node ID being paired (observed)
  bool mPassiveChallengeValid;
  PassiveKeySniffStatus mPassiveKeySniffStatus;
  PassiveKeyResult mPassiveKeyResult;
  uint32_t mPassiveKeySniffStartedAt;
  uint32_t mPassiveKeySniffTimeoutMs;

  // Active key extraction (device-role responder)
  bool mKeyExtractArmed;
  uint32_t mKeyExtractThrowawayId;
  uint8_t mKeyExtractChallenge[6];
  uint32_t mKeyExtractCandidateHubNodeId;
  uint32_t mKeyExtractHubNodeId;
  uint8_t mKeyExtractKey[16];
  bool mKeyExtractKeyCaptured = false;
  bool mKeyExtractNodeVerificationSeen = false;
  bool mKeyExtractNodeVerificationAuthDone = false;
  ControllerState mKeyExtractState;
  uint32_t mKeyExtractArmedAt;
  uint32_t mKeyExtractTimeoutMs;
  uint32_t mKeyExtractGraceDeadlineMs = 0;
  uint32_t mKeyExtractHoldDeadlineMs = 0;
  KeyExtractStatus mKeyExtractStatus;
  PassiveKeyResult mKeyExtractResult;
  uint8_t mKeyExtractReplyBuffer[IOHC_FRAME_BUFFER_SIZE] = {};
  uint8_t mKeyExtractReplyLen = 0;
  uint8_t mKeyExtractReplyPhase = 0;
  uint8_t mKeyExtractReplyFrequency=0xFF;
  uint32_t mKeyExtractReplyDueMs=0,mKeyExtractSessionUntilMs=0;
  uint16_t mKeyExtractReplyPreamble = IOHC_PREAMBLE_SHORT;
  uint16_t mKeyExtractColdReplyPreambleOverride = 0;
  uint16_t mKeyExtractResponsePreambleOverride = 0;

  // 1W key copy/clone receive state
  bool mOneWayKeyReceiveActive = false;
  uint8_t mOneWayKeyReceiveChannel = 0xFF;
  uint32_t mOneWayKeyReceiveStartedAt = 0;
  uint32_t mOneWayKeyReceiveTimeoutMs = 0;
  uint32_t mOneWayKeyReceiveCapturedNode = 0;
  OneWayKeyReceiveStatus mOneWayKeyReceiveStatus = OneWayKeyReceiveStatus::Idle;

  // Fake gateway mode state
  bool mGatewayMode;
  uint32_t mGatewayNodeId;          // gateway node ID (source address in responses)
  uint8_t mGatewayKey[16];          // stack key used during 2W push pairing
  ControllerState mGatewayState;    // gateway state machine state
  uint32_t mGatewayPeerNodeId;      // node ID of device being paired
  uint8_t mGatewayKeyEncrypted[16]; // encrypted stack key (ready to send in 0x32)
  uint8_t mGatewayMemCmd;           // last command sent (for 0x3D HMAC)
  uint8_t mGatewayMemData[21];      // last data sent (for 0x3D HMAC)
  uint8_t mGatewayMemDataLen;       // length of last data sent
  uint8_t mGatewayPeerChallenge[6]; // challenge from device (for 0x3D HMAC)
  uint8_t mGatewayDiscoverFreqIdx;  // frequency for discovery responses
  uint8_t mGatewayDeviceCount;      // number of paired devices tracked
  static constexpr uint8_t kMaxGatewayPairedDevices = 8;
  uint32_t mGatewayPairedNodeIds[kMaxGatewayPairedDevices];

  // Network scan buffer (passive packet capture)
  IoHomeScanEntry mScanBuffer[kScanBufferSize];
  uint8_t mScanBufferHead;
  bool mNetworkScanActive;

  // Per-node statistics (observed during network scan)
  IoHomeNodeStats mNodeStats[kMaxTrackedNodes];

  // Command scan result — tracks which commands elicited responses
  struct IoHomeCommandScanResult
  {
    uint32_t targetNodeId;   // node that was scanned
    uint8_t commandsScanned; // total commands in scan list
    uint8_t responsesFound;  // number of commands that got a response
    uint8_t bitmask[32];     // bitmask per command: 1=response, 0=no response
  };

  // Command scanning state
  uint8_t mScanIndex;
  uint32_t mScanTargetNode;
  IoHomeCommandScanResult mScanResult; // accumulated scan results

  IoHomeRfAccessPolicy mRfAccessPolicy;
  uint32_t mRfBlockedTxCount[3]{},mRfNextAirtimeMs[3]{};
  // Duty cycle tracking (per sub-band per hour)
  IoHomeDutyBudget mRfDutyBudget;
  bool mLbtPrepared = false;
  bool mLastTxDutyDenied = false;
  IoHomeRadioPolicy mHostRadioPolicy;
  std::unique_ptr<IoHomeAdaptiveCca> mAdaptiveCca;
  int16_t mFixedCcaThreshold = IOHC_LBT_RSSI_THRESHOLD_DBM;
  uint32_t mLbtBusyCount;
  uint32_t mLbtBypassCount;
  uint32_t mLbtClearCount;
  uint32_t mLbtInvalidRssiCount;
  int16_t mLastLbtRssi = 0;
  bool mLastLbtRssiValid = false;
  uint8_t mLastLbtAttempts = 0;
  bool mLastLbtBypassed = false;
  bool mLastLbtAuthResponse = false;

  // Multi-frequency RX scanning
  uint32_t mRxScanLastSwitch;   // timestamp (micros) of last frequency switch
  bool mRxScanCadenceOverride=false;
  uint32_t mRxScanIntervalUs;   // interval between frequency switches
  bool mRxScanEnabled;          // whether to cycle frequencies during idle RX
  uint8_t mLastResponseFreqIdx; // frequency index where last response was received
  uint8_t mDiagnostic2WFrameVersion = 0; // queued 2W bench override only; never persisted
  TwoWayPowerClass mDiagnostic2WPowerClass = TwoWayPowerClass::Automatic;
  uint16_t mOneWayWakeMs = 0;
  bool mSomfyWakeWarningLogged = false;
  uint16_t mOneWayWakePreamble = 0;
  uint16_t mLowPower2WWakePreamble = IOHC_PREAMBLE_LONG;
  bool mQueuedTxDoneObserved = false;
  IoHomeFrame mQueuedTxFrame;
  uint8_t mQueuedTxWireLength = 0;
  uint32_t mQueuedTxDoneMs = 0;
  uint16_t mDiagnostic2WStartPreamble = 0; // 0 = derive from effective power class
  bool mDiagnostic2WWakeBelief = true;
  TwoWayDiscoverySettings mDiagnosticDiscoverySettings{};
  bool mPairDiagnosticTraceEnabled;
  ControllerState mLastPairDiagnosticTraceState;

  void resetDiscoveryTimingTrace();
  void logDiscoveryTimingTrace(const char *iReason, unsigned long iListenElapsedMs) const;

  // Internal methods
  const std::string logPrefix() const;
  bool isPairDiagnosticState(ControllerState iState) const;
  void tracePairDiagnosticStateChange();
  void tracePairDiagnosticCompactPair() const;
  void tracePairDiagnosticCompactRx(const IoHomeRadioHealth &iHealth) const;
  void tracePairDiagnosticTx2W(const IoHomeFrame &iFrame, uint16_t iPreambleSymbols) const;
  void trace1WRepeatPlan(const char *iContext, OneWayPowerClass iPowerClass,
                         uint8_t iManufacturer) const;
  bool createAndTraceHmac1W(const uint8_t *iTranscript, uint8_t iTranscriptLen,
                            uint16_t iSequenceNum, const uint8_t iControllerKey[16],
                            uint8_t oHmac[IOHC_HMAC_SIZE]) const;
  bool nextSequence1W(IoHomecontrolChannel *iProfile, bool iForceFlashSave, uint16_t &sequence);
  void tracePairDiagnosticFrame(const char *iPrefix, const IoHomeFrame &iFrame, uint8_t iFreqIdx, int16_t iRssi) const;
  void tracePairDiagnosticDiscoveryInterpretation(const IoHomeFrame &iFrame, uint8_t iFreqIdx) const;
  void processIdle();
  void processTxPending();
  void processTxInProgress();
  void processTx1WRepeat();
  void processWaitResponse();
  void processResponse();
  RainState mRainStates[16]{};
  uint8_t mRainExchangeChannel=0xFF,mRainExchangeKey[16]{},mRainExchangeSystemKey[16]{};
  uint32_t mRainExchangeNode=0,mRainExchangeRevision=0;
  RainState &bindRainState(IoHomecontrolChannel *channel);
  uint32_t mNextRainOverrideToken = 0;
  bool enqueueRainOverride(IoHomecontrolChannel *channel, bool move);
  bool rainOverrideContext(const IoHomeQueueEntry &entry) const;
  void finishRainOverride(const IoHomeQueueEntry &entry, IoHomeCommandExchangeResult result);
  void serviceRainOverrides();
  void observeRainStatus(IoHomecontrolChannel *channel);
  LimitationState mLimitations[16]{};
  uint32_t mLimitationToken=0;uint8_t mLimitationOwner=0xFF;
  bool enqueueLimitation(IoHomecontrolChannel *channel,IoHomeLimitationType type);
  void serviceLimitationRefresh();
  void finishLimitation(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result);
  bool startPairingInternal(uint8_t iChannelIndex,
                            uint32_t iKnownNodeId,
                            Pairing2WMode iMode,
                            bool iExplicitDiagnosticMode);

  AttemptCounters *activeAttemptCounters();
  void logAttemptCounters(const char *scope, const AttemptCounters &counters) const;
  struct AtlanticCandidate {
    AtlanticStatus status;uint8_t key[16]{},globalKey[16]{};uint32_t gateway=0,startedMs=0,revision=0;
    IoHomeProtocolIdentity identity{};bool keyProven=false,manualScan=false;uint8_t scanNext=0;
    uint32_t candidates[16]{},nextActionMs=0,listenStartedMs=0,channelNode=0;uint8_t channelKey[16]{};
    uint8_t candidateCount=0,candidateNext=0;bool rxStarted=false;
  } mAtlantic;
  AtlanticPullOffer mAtlanticPullOffer{};
  void offerAtlanticPull(uint32_t node,uint8_t channel=0xFF);
  uint32_t mNextAtlanticSession=0;
  bool atlanticContextMatches() const;
  bool queueAtlanticProbe(uint32_t node);
  void finishAtlanticProbe(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result);
  void serviceAtlantic();
  void processAtlanticRollCall();
  void processAtlanticRollCallFrame();
  bool selectSavedHeatingKey();
  void stopAtlantic(AtlanticStage stage,const char *reason);
  IoHomeHeating::State mHeating[16]{};
  inline static constexpr IoHomeHeating::State kInvalidHeatingState{}; // shared read-only invalid-channel view
  uint32_t mNextHeatingToken=0,mHeatingNextAdmissionMs=0;
  uint8_t mHeatingNextChannel=0;
  bool heatingContextMatches(const IoHomeQueueEntry &entry) const;
  void finishHeating(const IoHomeQueueEntry &entry,IoHomeCommandExchangeResult result);
  void serviceHeating();
  void processPairSendDiscovery();
  void processPairWaitDiscoveryResponse();
  void processPairSendDiscoveryConfirmation();
  void processPairWaitDiscoveryConfirmationAck();
  void processPairWaitKeyInitDelay();
  void processPairSendLaunchKeyTransfer();
  void processPairWaitLaunchKeyTransfer();
  void processPairSendPullKeyChallenge();
  void processPairWaitPullKeyChallengeResponse();
  void finishPullKeyDiagnostic(PullKeyResult result);
  void processPairSend1WAnnounce();
  void processPairWait1WAnnounce();
  void processPairSend1WRemove();
  void processPairWait1WRemove();
  void processPairSend1WKeyTransfer();
  void processPairWait1WKeyTransfer();
  void processPairSend1WFinalizerStop();
  void processPairWait1WFinalizerStop();
  void processPairWait1WFinalizerGap();
  void processPairSend1WFinalizerDown();
  void processPairWait1WFinalizerDown();
  void processPairSendKeyInit();
  void processPairWaitDeviceChallenge();
  void processPairSendKeyTransfer();
  void processPairSendKeyTransferAuthResponse();
  void processPairWaitKeyTransferConfirmation();
  bool retry2WKeyExchange();
  bool isPairKeyRecoveryState() const;
  bool pairKeyRecoveryContextValid() const;
  void beginPairKeyRecovery();
  void processPairKeyRecovery();
  void processPairKeyRecoveryFrame();
  void finishPairKeyRecovery(bool success, bool retry=true);
  void processPairSendEnrichment();
  void processPairWaitEnrichment();
  void advancePairEnrichment(const char *iResult);
  void recordGeneralInfo3Failure(IoHomeGeneralInfo3Outcome iOutcome,
                                 const uint8_t *iData = nullptr,
                                 uint8_t iDataLen = 0);
  IoHomeCommand pairEnrichmentRequest() const;
  IoHomeCommand pairEnrichmentResponse() const;
  void processPairSendSetConfig1();
  void processPairWaitSetConfig1Response();
  void processPairSendSetConfig1AuthResponse();
  void processPairWaitSetConfig1FinalResponse();
  void interpretSetConfig1Result(bool iFinalResponse);
  void beginPairingTelemetry(uint8_t iChannelIndex, uint32_t iKnownNodeId);
  void recordPairingDiagnostic(PairingOutcome iOutcome, const char *iAction);
  void completePairingTelemetry(PairingOutcome iOutcome);
  void setPairingOptionalConfigResult(PairingOptionalConfigResult iResult);
  void beginPairKeyInitDelay(PairingTelemetry::DiscoverConfirmResult iResult);
  uint16_t pairingStartPreamble(const IoHomeFrame &iFrame) const;
  void resetPairingPreambleState();
  void beginExchangeDiagnosticsWindow();
  void selectDirectedResponseTimeout(uint8_t ctrl1);
  void beginResponseTimingAttempt();
  void markResponseTimingTxEnd();
  void recordResponseTiming(bool iFinalResponse);
  void recordExchangeFailure(const IoHomeQueueEntry &iEntry, bool iAuthenticatedUnconfirmed);
  void notifyCommandExchangeResult(const IoHomeQueueEntry &iEntry,
                                   IoHomeCommandExchangeResult iResult);
  void resetOneWayEnrollmentTrace();
  void observeUnknown86Frame();
  void recordOneWayEnrollmentPhase(OneWayEnrollPhase iPhase, uint16_t iSequence,
                                   uint32_t iDestination);
  void completeOneWayEnrollmentPhase(bool iSuccess);
  void failOneWayEnrollment(const char *iReason);
  void completeOneWayEnrollment();
  bool prepareOneWayEnrollmentExecute(uint16_t iMain, uint16_t iSequence,
                                      OneWayEnrollPhase iPhase);
  uint32_t pairing1WAddDestination() const;
  uint8_t pairing1WAddDestinationCount() const;
  const OneWayPairingProfile &pairing1WProfile() const;
  uint32_t pairing1WRemoveDestination() const;
  uint32_t pairing1WFinalizerDestination() const;
  // Store the system key into the paired channel and advance to SetConfig1.
  // Shared by the normal 0x33 confirmation path and the early-confirm path
  // where a device skips its 0x3C challenge and confirms the key directly,
  // plus a successful challenged read after a lost confirmation.
  void finalize2WPairingKey(bool recovered=false);
  bool processPairWait1WBlind(ControllerState iNextState);

  void processDiscovery();

  // Command scan handlers
  void processScanSending();
  void processScanWaitResponse();

  // Receive-side authentication handlers
  void processAuthSendChallenge();
  void processAuthWaitResponse();

  // StatusUpdateResponse ACK handlers
  void processStatusAckSend();
  void processStatusAckTxWait();

  // Passive mode frame processing
  void processPassiveFrame();
  void handleOneWayKeyReceiveFrame();

  // Active key extraction handlers
  void processKeyExtractFrame();
  uint16_t keyExtractReplyPreamble(bool iColdReply) const;
  bool queueKeyExtractReply(const uint8_t *iBuffer, uint8_t iLen, uint16_t iPreambleSymbols);
  void serviceKeyExtractReply();
  void serviceKeyExtractChannelHold();
  void holdKeyExtractChannel(uint32_t iDurationMs);
  void extendKeyExtractGrace();
  void resetKeyExtractSessionState();
  uint32_t generateKeyExtractNodeId() const;

  // Fake gateway mode handlers
  void processGatewayFrame();
  void processGatewayIdle();
  void processGatewayWaitDiscoveryResponse();
  void processGatewayWaitKeyTransfer();
  void processGatewayWaitChallenge();
  bool precheckGatewayStateFrame(uint32_t iSrcNode, bool iResetSessionOnDiscover);
  void resetGatewaySessionState();
  void logGatewayState(const char *iLabel) const;

  // Network scan recording
  void recordScanFrame(const IoHomeFrame &iFrame, const uint8_t *iRaw, uint8_t iRawLen, int16_t iRssi, uint8_t iFreqIdx);
  void updateNodeStats(uint32_t iNodeId, int16_t iRssi, IoHomeCommand iCmd);

  // Command scan results
  const IoHomeCommandScanResult *commandScanResults() const;
  bool commandHasResponse(uint8_t iCmdIndex) const;
  bool commandSupported(uint8_t iCmdCode) const;
  void recordCommandScanResponse(uint8_t iCmdIndex);
  void logCommandScanResults() const;

  // Build frame from queue entry
  bool managementIdentityMatches(const IoHomeQueueEntry &entry) const;
  bool sampleIdentityMatches(uint8_t channel,uint32_t node,const uint8_t *key,uint32_t contextRevision=0) const;
  bool buildTxFrame(const IoHomeQueueEntry &iEntry);

  // Dispatch received frame to appropriate channel
  void dispatchRxFrame();

  // Send StatusUpdateResponse (0x72) ACK for unsolicited StatusUpdate
  void sendStatusUpdateResponse(uint32_t iDestNodeId);
  uint8_t buildStatusUpdateResponse(uint32_t iDestNodeId, uint8_t *oBuffer, uint8_t iBufferLen) const;

  // Configure TX-side radio settings without blocking on BUSY.
  uint16_t preambleForFrame(const IoHomeFrame &iFrame, TxContext iContext) const;
  bool radioIsSX1262() const;
  RadioError configureTxRadio(uint16_t iPreambleSymbols, const uint32_t *iFrequencyHz = nullptr);
  RadioError configureNormal2WTxRadio(uint16_t iPreambleSymbols);
  // Passive/background monitoring may rotate across every IOHC channel. A
  // response wait must select its policy explicitly: broadcast discovery
  // replies use short-lived recent-channel diversity (not permanent request
  // exclusion); unicast replies hold the channel that carried their request.
  void serviceBackgroundRxScan();
  void serviceBroadcastResponseScan(uint8_t iRequestFrequencyIndex,
                                    TwoWayDiscoveryListenChannels iListenChannels = TwoWayDiscoveryListenChannels::PreferAlternateRecentAware);
  bool waitForLbtClear(LbtContext iContext);
  RadioError startRadioTransmit(const uint8_t *iBuffer, uint8_t iLen, LbtContext iLbtContext);
  RadioError startTransmitWithPreamble(const uint8_t *iBuffer, uint8_t iLen,
                                       uint16_t iPreambleSymbols,
                                       bool iTrackDutyCycle = false,
                                       LbtContext iLbtContext = LbtContext::Normal);
  RadioError startShortPreambleTransmit(const uint8_t *iBuffer, uint8_t iLen,
                                        bool iTrackDutyCycle = false,
                                        LbtContext iLbtContext = LbtContext::Normal);
  OneWayCopyShape queuedOneWayCopyShape(uint8_t iCopyIndex) const;
  OneWayCopyShape pairingOneWayCopyShape(uint8_t iCopyIndex) const;
  OneWayPowerClass pairingOneWayPowerClass() const;
  uint8_t pairingOneWayManufacturer() const;
  uint16_t authResponsePreamble() const;
  uint32_t currentTxTimeoutMs() const;

  RadioError ensureReceiveAfterTransmit();

  // Hop to next frequency
  bool hopFrequency();

  // Check duty cycle limit
  bool isDutyCycleOk() const;
  bool isDutyCycleOk(uint8_t iFreqIdx, uint32_t nextAirtimeMs = 1) const;

  // Queue helpers
  bool queuePush(const IoHomeQueueEntry &iEntry);
  bool queuePop(IoHomeQueueEntry &oEntry);
  bool queuePopForeground(IoHomeQueueEntry &oEntry);
  bool queueEmpty() const;
  bool sendCommandInternal(uint32_t iDestNodeId, const uint8_t *iEncKey,
                           IoHomeCommand iCmd, uint8_t iParam, uint16_t iParam2,
                           uint8_t iParam3, uint8_t iMaxAttempts, bool iBackground,
                           uint8_t iFrequencyIndex = 0xFF, IoHomecontrolChannel *pollOwner = nullptr, bool tracked = false, uint8_t pollReason=0xFF);
  IoHomecontrolChannel *channelForNode(uint32_t iNodeId) const;
  uint8_t channelIndexFor(IoHomecontrolChannel *iChannel) const;
  IoHomecontrolChannel *channelForQueueEntry(const IoHomeQueueEntry &iEntry) const;
  bool resolveLowPower2W(uint32_t iNodeId) const;
  bool pairingLowPower2W() const;
  uint16_t preambleFor2WRequest(const IoHomeFrame &iFrame) const;
  void resolveTwoWayPreamblePlan(const IoHomeFrame &iFrame, IoHomeQueueEntry &ioEntry) const;
  uint16_t preambleForQueued2WAttempt(const IoHomeFrame &iFrame,
                                      const IoHomeQueueEntry &iEntry) const;
  TwoWayDiscoverySettings pairingDiscoverySettings() const;
  bool learnPowerClassFromDiscovery(IoHomecontrolChannel *iChannel,
                                    const IoHomeProtocolIdentity &iMetadata,
                                    uint32_t iSourceNodeId,
                                    const char *iSource);
  bool captureProtocolIdentity(IoHomecontrolChannel *iChannel,
                               const IoHomeFrame &iFrame,
                               const char *iSource,
                               IoHomeProtocolIdentity *oIdentity = nullptr,
                               uint8_t iFrequencyIndex = 0xFF,
                               int16_t iRssi = 0);
  IoHomeNodeStats *findOrAddNodeStats(uint32_t iNodeId);
  void rememberProtocolIdentity(uint32_t iIoAddress,
                                const IoHomeProtocolIdentity &iIdentity);
  IoHomecontrolChannel *oneWayProfileForNode(uint32_t iNodeId) const;
  uint8_t oneWayBroadcastTypeForNode(uint32_t iNodeId) const;
  uint32_t oneWayDestinationForEntry(const IoHomeQueueEntry &iEntry) const;
};
