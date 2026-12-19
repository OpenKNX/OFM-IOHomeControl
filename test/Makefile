# Unit test build for OFM-IO-Homecontrol protocol layer
# Requires g++ (MinGW on Windows, GCC on Linux/macOS)
#
# Usage:
#   make suite             - build every native suite
#   make check-protocol    - run protocol/unit checks
#   make check-controller  - run controller checks
#   make check-exchange    - run pairing/key-exchange checks
#   make check-radio       - run radio checks
#   make check-ui          - verify ETS channel-selection conventions
#   make corpus            - run only the golden RF corpus
#   make clean             - remove isolated build artifacts

CXX ?= clang++
PYTHON ?= python3
CXXFLAGS = -std=c++17 -Wall -Wextra -DTEST_NATIVE -I../src -I.
BUILD_DIR = build
PROTOCOL_SRCS = test_protocol.cpp test_suite_main.cpp ../src/controller/IoHomeController.cpp ../src/protocol/IoHomeCrypto.cpp ../src/protocol/IoHomeFrame.cpp ../src/protocol/IoHomeProfileRegistry.cpp ../src/IoHomeRemoteMap.cpp
SX1262_ERROR_SRCS = test_sx1262_device_errors.cpp ../src/radio/SX1262DeviceErrors.cpp
SX1262_PHY_SRCS = test_sx1262_iohome_phy.cpp ../src/radio/SX1262IoHomePhy.cpp ../src/protocol/IoHomeCrypto.cpp
PROTOCOL_TARGET = $(BUILD_DIR)/test_suite
SX1262_ERROR_TARGET = $(BUILD_DIR)/test_sx1262_device_errors
SX1262_PHY_TARGET = $(BUILD_DIR)/test_sx1262_iohome_phy
TARGETS = $(PROTOCOL_TARGET) $(SX1262_ERROR_TARGET) $(SX1262_PHY_TARGET)

.PHONY: all suite clean run check-protocol check-controller check-exchange check-radio check-ui corpus list check-ets

all: run

suite: $(TARGETS)

$(BUILD_DIR):
	mkdir -p $@

CORPUS_GENERATED = build/laberning_captures.h

$(CORPUS_GENERATED): $(shell find corpus -name "*.yaml") corpus/laberning-manifest.json $(wildcard corpus/laberning_tools/*.py) ../tools/laberning_corpus.py
	$(PYTHON) ../tools/laberning_corpus.py --generate $@

EXPERIMENTAL_GENERATED = build/experimental_favorites.h
$(EXPERIMENTAL_GENERATED): corpus/experimental-favorites-manifest.json $(wildcard corpus/experimental-favorites/*.yaml) ../tools/laberning_corpus.py
	$(PYTHON) ../tools/laberning_corpus.py --experimental-generate $@

STEFAN_GENERATED = build/stefan_dual_controller.h
$(STEFAN_GENERATED): corpus/stefan-dual-controller-20261027.json ../tools/generate_stefan_vectors.py
	$(PYTHON) ../tools/generate_stefan_vectors.py $@

KUX_GENERATED = build/kux110_queue.h
$(KUX_GENERATED): corpus/kux110-queue-issue230.json test_kux110_queue_capture.py
	$(PYTHON) test_kux110_queue_capture.py --generate $@

$(PROTOCOL_TARGET): $(EXPERIMENTAL_GENERATED) $(STEFAN_GENERATED) $(CORPUS_GENERATED) $(KUX_GENERATED) $(wildcard corpus/*.h corpus/*.inc corpus/light-followup/*.h corpus/alignment-20261113/*.h ../src/protocol/*.h ../src/controller/*.h ../src/controller/*.inc) $(PROTOCOL_SRCS) mbedtls/aes.h test_registry.h ../src/radio/IoHomeAdaptiveCca.h ../src/radio/IoHomeTransmitIntent.h ../src/radio/IoHomeRfAccessPolicy.h ../src/radio/IoHomeDutyBudget.h ../src/protocol/IoHomeBatteryDiagnostics.h ../src/radio/RadioTestStub.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $(PROTOCOL_SRCS)

$(SX1262_ERROR_TARGET): $(SX1262_ERROR_SRCS) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $(SX1262_ERROR_SRCS)

$(SX1262_PHY_TARGET): $(SX1262_PHY_SRCS) | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ $(SX1262_PHY_SRCS)

run: check-upstream-alignment check-light-followup check-capture-build-modes check-recovery-traces check-issue156-import check-device-events check-rf-build-modes check-dual-controller-tools check-remaining-time-evidence check-remaining-time-mutations check-discovery-evidence check-captured-motion-mutations check-original-captures check-inbound-replies check-release-evidence check-heating-recovery check-heating-publication check-rf-access-policy check-module-version check-wake-production check-wake-trials check-protocol check-controller check-exchange check-radio check-ui check-battery-publication check-standalone check-battery-diagnostics check-key-import-identity

check-protocol: $(PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --suite protocol

check-controller: $(PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --suite controller

check-exchange: $(PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --suite exchange

check-radio: $(SX1262_ERROR_TARGET) $(SX1262_PHY_TARGET) $(BUILD_DIR)/test_sx1276_adapter $(BUILD_DIR)/test_sx1276_software $(BUILD_DIR)/test_sx1276_timing $(BUILD_DIR)/test_sx1276_timing_disabled
	./$(SX1262_ERROR_TARGET)
	./$(SX1262_PHY_TARGET)
	./$(BUILD_DIR)/test_sx1276_adapter
	./$(BUILD_DIR)/test_sx1276_software
	./$(BUILD_DIR)/test_sx1276_timing
	./$(BUILD_DIR)/test_sx1276_timing_disabled
	$(PYTHON) test_radio_timing_analysis.py
	$(PYTHON) test_sx1262_wait_busy.py
	$(PYTHON) test_sx1262_reset_recovery.py
	$(PYTHON) test_sx1262_weak_profile.py

check-ui:
	$(PYTHON) ../tools/generate_channel_selections.py --check
	$(PYTHON) test_channel_ui.py

corpus: check-original-captures $(PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --suite protocol --filter golden_rf_corpus

list: $(PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --list

clean:
	rm -rf $(BUILD_DIR)

# Needs Node.js or the Python quickjs package; executes the actual ETS script.
check-ets:
	$(PYTHON) test_ets_recognition.py

SX1276_TARGET = $(BUILD_DIR)/test_sx1276_adapter
$(SX1276_TARGET): test_sx1276_adapter.cpp ../src/radio/RadioSX1276.cpp ../src/radio/RadioSX1276.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -o $@ test_sx1276_adapter.cpp ../src/radio/RadioSX1276.cpp

$(BUILD_DIR)/test_sx1276_software: test_sx1276_adapter.cpp ../src/radio/RadioSX1276.cpp ../src/radio/RadioSX1276.h ../src/radio/SX1262IoHomePhy.cpp ../src/protocol/IoHomeCrypto.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -DIOHC_SX1276_SOFTWARE_PHY=1 -o $@ $(filter %.cpp,$^)

$(BUILD_DIR)/test_sx1276_timing: test_sx1276_timing.cpp ../src/radio/RadioSX1276.cpp ../src/radio/RadioSX1276.h ../src/radio/IoHomeRadioTiming.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -pthread -DIOHC_SX1276_TIMING=1 -o $@ test_sx1276_timing.cpp ../src/radio/RadioSX1276.cpp

$(BUILD_DIR)/test_sx1276_timing_disabled: test_sx1276_timing.cpp ../src/radio/RadioSX1276.cpp ../src/radio/RadioSX1276.h ../src/radio/IoHomeRadioTiming.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -pthread -o $@ test_sx1276_timing.cpp ../src/radio/RadioSX1276.cpp

ESP32_STORAGE_TARGET = $(BUILD_DIR)/test_esp32_storage
STORAGE_TARGET = $(BUILD_DIR)/test_rp2040_storage
$(STORAGE_TARGET): test_rp2040_storage.cpp fsstub/LittleFS.h ../src/protocol/IoHomeStorageBackend.h ../src/protocol/IoHomeCheckedJournal.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -Ifsstub -o $@ test_rp2040_storage.cpp
.PHONY: check-storage
check-storage: $(STORAGE_TARGET) $(ESP32_STORAGE_TARGET)
	$(STORAGE_TARGET)
	$(ESP32_STORAGE_TARGET)

$(ESP32_STORAGE_TARGET): test_esp32_storage.cpp nvsstub/nvs.h ../src/protocol/IoHomeEsp32Storage.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -Invsstub -o $@ test_esp32_storage.cpp

.PHONY: check-battery-publication
check-battery-publication:
	$(PYTHON) test_battery_publication.py

.PHONY: check-standalone
check-standalone:
	$(PYTHON) test_standalone_diag.py

.PHONY: check-battery-diagnostics
check-battery-diagnostics:
	$(PYTHON) test_battery_diagnostics.py

.PHONY: check-key-import-identity
check-key-import-identity:
	$(PYTHON) test_key_import_identity.py

.PHONY: check-device-events
check-device-events:
	$(PYTHON) test_heating_model_schema.py
	$(PYTHON) test_window_movement_selection.py
	$(PYTHON) test_device_event_console.py

.PHONY: check-wake-production check-wake-trials
check-wake-production:
	$(PYTHON) test_wake_production.py
check-wake-trials:
	$(PYTHON) test_wake_trials.py

.PHONY: check-module-version
check-module-version:
	$(PYTHON) test_module_version.py

.PHONY: check-rf-access-policy
check-rf-access-policy:
	$(PYTHON) test_rf_access_policy.py

.PHONY: check-heating-publication
check-heating-publication:
	$(PYTHON) test_heating_publication.py

.PHONY: check-heating-recovery
check-heating-recovery:
	$(PYTHON) test_heating_recovery.py

.PHONY: check-release-evidence
check-release-evidence:
	$(PYTHON) test_release_evidence.py

.PHONY: check-inbound-replies
check-inbound-replies: $(PROTOCOL_TARGET)
	CXX="$(CXX)" $(PYTHON) test_inbound_reply_mutation.py

.PHONY: check-original-captures
check-original-captures: $(CORPUS_GENERATED)
	$(PYTHON) ../tools/laberning_corpus.py
	$(PYTHON) test_laberning_corpus.py

.PHONY: check-captured-motion-mutations
check-captured-motion-mutations: $(PROTOCOL_TARGET)
	CXX="$(CXX)" $(PYTHON) test_original_capture_mutation.py

.PHONY: check-discovery-evidence
check-discovery-evidence:
	$(PYTHON) test_atlantic_issue_guards.py
	$(PYTHON) test_discovery_evidence.py
	$(PYTHON) test_diagnostic_commands.py

.PHONY: check-remaining-time-mutations
check-remaining-time-mutations:
	CXX="$(CXX)" $(PYTHON) test_remaining_time_mutation.py

.PHONY: check-remaining-time-evidence
check-remaining-time-evidence:
	$(PYTHON) test_remaining_time_answer_boundary.py

.PHONY: check-dual-controller-tools
check-dual-controller-tools:
	$(PYTHON) test_dual_controller_tools.py

# Run identical real-controller admission/protocol cases with both build modes.
DEBUG_PROTOCOL_TARGET = $(BUILD_DIR)/test_suite_debug
$(DEBUG_PROTOCOL_TARGET): $(STEFAN_GENERATED) $(CORPUS_GENERATED) $(KUX_GENERATED) $(wildcard corpus/*.h corpus/*.inc corpus/light-followup/*.h corpus/alignment-20261113/*.h ../src/protocol/*.h ../src/controller/*.h ../src/radio/*.h) $(PROTOCOL_SRCS) mbedtls/aes.h test_registry.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -DOPENKNX_DEBUG -o $@ $(PROTOCOL_SRCS)

HEAP_PROTOCOL_TARGET = $(BUILD_DIR)/test_suite_heap
$(HEAP_PROTOCOL_TARGET): $(PROTOCOL_TARGET)
	$(CXX) $(CXXFLAGS) -DIOHC_TWO_WAY_TRACE_HEAP=1 -o $@ $(PROTOCOL_SRCS)

.PHONY: check-trace-heap
check-trace-heap: $(PROTOCOL_TARGET) $(HEAP_PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --filter controller_trace_storage_redacts
	./$(HEAP_PROTOCOL_TARGET) --filter controller_trace_storage_redacts

.PHONY: check-rf-build-modes
check-rf-build-modes: $(PROTOCOL_TARGET) $(DEBUG_PROTOCOL_TARGET)
	./$(PROTOCOL_TARGET) --filter controller_rf_build_mode_
	./$(DEBUG_PROTOCOL_TARGET) --filter controller_rf_build_mode_
	./$(DEBUG_PROTOCOL_TARGET) --filter controller_verify_direct_2f_is_not_authenticated_success
	./$(DEBUG_PROTOCOL_TARGET) --filter controller_inbound_status_proof_binds_mac_identity_frequency_state_and_age
	./$(DEBUG_PROTOCOL_TARGET) --filter controller_inbound_reply_preparation_busy_keeps_original_25ms_deadline
	./$(PROTOCOL_TARGET) --filter controller_sunea_missing_final_interleaving
	./$(DEBUG_PROTOCOL_TARGET) --filter controller_sunea_missing_final_interleaving
	./$(PROTOCOL_TARGET) --filter protocol_adaptive_cca_
	./$(DEBUG_PROTOCOL_TARGET) --filter protocol_adaptive_cca_

.PHONY: check-issue156-import
check-issue156-import:
	$(PYTHON) test_issue156_import.py
	$(PYTHON) test_register_capture_import.py

.PHONY: check-recovery-traces
check-recovery-traces:
	$(PYTHON) test_observed_frame_import.py
	$(PYTHON) ../tools/import_recovery_traces.py corpus/recovery_trace_captures.json --check
	$(PYTHON) test_recovery_capture_import.py
	$(PYTHON) test_position_presentation.py

.PHONY: check-capture-build-modes
check-capture-build-modes: $(PROTOCOL_TARGET) $(DEBUG_PROTOCOL_TARGET)
	@for filter in recent_observed fp_high high_fp garage_ foreign_transfer typed_discovery daylight adelis_new light_raw device_event status_event empty_object remote_settle window_main_only window_issue challenge_timing pair_discovery_channel light_followup upstream_alignment solar_sensor adelis_model adelis_original dhw_codec atlantic_action; do \
	  ./$(PROTOCOL_TARGET) --filter $$filter || exit $$?; \
	  ./$(DEBUG_PROTOCOL_TARGET) --filter $$filter || exit $$?; \
	done

.PHONY: check-light-followup
check-light-followup:
	$(PYTHON) test_light_followup_evidence.py
	$(PYTHON) ../tools/import_light_followup.py corpus/light-followup/evidence.json --check

.PHONY: check-upstream-alignment
check-upstream-alignment:
	$(PYTHON) ../tools/import_upstream_alignment.py corpus/upstream_alignment_frames.json --check

.PHONY: check-nov13-motion
check-nov13-motion:
	$(PYTHON) ../tools/import_nov13_motion.py --check
run: check-nov13-motion

.PHONY: check-nov13-observations
check-nov13-observations:
	$(PYTHON) test_nov13_observations.py
run: check-nov13-observations

.PHONY: check-window-travel
check-window-travel:
	$(PYTHON) test_window_travel_schema.py
run: check-window-travel

.PHONY: check-kux110-queue-capture
check-kux110-queue-capture:
	$(PYTHON) test_kux110_queue_capture.py
run: check-kux110-queue-capture

.PHONY: check-laberning-field-observations
check-laberning-field-observations:
	$(PYTHON) test_laberning_field_observations.py
run: check-laberning-field-observations
