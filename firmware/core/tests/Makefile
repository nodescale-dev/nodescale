# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Host unit tests for core.
#
#   make -C firmware/core/tests
#
# test_log_ring: the tokenized log's ring, its records held to
# shared/log_record.py's by the vectors host/log_vectors.py emits.
# test_node_contact: a pure-policy header, with no stubs at all.
# test_utc_sync: the node's UTC from advertisements (utc_sync.h), sample by
# sample against an external oracle too, when UTC_ORACLE names one.
# test_identify: the identify and reboot writes (identify.h), likewise pure.
# test_tx_power: the transmit power settings (node/tx_power.h): a stored value
# held to the node's bounds, and the coprocessor's sent each session and change.
# test_fw_trial: the self-recovery policy (ota/fw_trial.h) in a simulated node,
# with a reset injected after every step and every pair of steps.
# test_ota_mgr: the OTA manager's tick (node/ota_mgr.c) with the trial's port
# and policy, and the slot stubbed: a goal disarms an armed image it does not
# name, but not the previous core a revert holds for its install.
# test_no_trial: the trial port's stand-in on a kit that applies no core
# defines every function node/fw_trial_port.h declares.
# test_data_model: the data model engine against the reference node's generated
# data model and the generator's schema blobs (tests/host/), with only
# core_port's lock and log line and device_config stubbed. Needs python3.
# test_dm_guard: guarded groups (nodescale.dm.validate): a gateway write to a group
# held until the application's verdict, refusals remembered or not, against the
# same engine with calpt (tests/host/schemas.py) registered.
# test_node_proto: register with the device id beside the link's MAC, and
# the remote CLI's cmd/cmore, chunked and deferred, the gateway contact snapshot,
# and a command property's reset never overwriting a gateway write, against
# node_proto with the network and the task loop stubbed.
# test_tftp_get: the TFTP read on net_port against a scripted server, with the
# network and the task loop stubbed and time simulated.
# test_port_core: the header port's requests that do not wait (nodescale.port's
# call_async), against firmware/node/port_core.c with the coprocessor link client,
# AppMain's queue, the RTOS (host/cmsis_os2.h) and the VM stubbed.
# test_coproc_core: node.txPwrCoproc's wiring (node/coproc_core.c), tick by tick:
# the setting sent each session, on a change and again when unanswered, the
# Thread fallback out of gateway contact on both clocks, a new setting ending
# it and the same one not, a fallback boot, and node.txPwrFallback's Thread
# bit, against the generated node set with the link client, gateway contact
# and the data model's lock stubbed.
# test_coproc_dfu: the coprocessor's update (node/coproc_dfu.c) against a scripted serial
# bootloader on the link's UART: a bootloader of version -102 or later takes
# the image, an older one is refused, a silent one is no link.
# test_usb_dfu: the USB update session's commit (the reference board's
# usb_dfu.c) driven over the wire format, with the slot and AppMain's queue
# stubbed: a commit the full queue refuses is answered so and can be sent again.
# test_slot_plan: the image slot's policy (node/slot_plan.h): every
# writer's bound (core, coprocessor and bundle downloads, the installer's image and
# rollback copy, a rollback), at the real sizes and exhaustively in a small slot.
# test_hold_plan: the crash-loop rule (node/hold_plan.h), second by
# second: when the safe hold takes the application's place, its hourly retry,
# and what ends the loop.
# test_trial_plan: a new application's trial (node/trial_plan.h): ready()
# in time and a quiet window after it, a failure on either side, a pass held
# while the heap guard counts a low heap, and a power loss starting it again
# three times at most.
# test_trial_claim: trial_claim() across two real threads, the VM's pass
# against the core's failure, released together many times: one wins each.
# test_nv_stage: nodescale.nv's records for an application of another pack on
# trial (node/nv_stage.c) against an NVM3 in memory that can fill and
# lose power at any write: a rollback leaves the old pack's, a pass moves the
# trial's in, and a reset anywhere in the move resolves at the next boot.
# test_nv_reserve: the room a pass's move keeps from its trial
# (NV_STAGE_RESERVE) against the SDK's own NVM3 on a RAM flash with the
# image's configuration: trials that write until NVM3 refuses them all pass
# and move every record in, and the same trials with no reserve do not all.
# test_wisun_cred_reset: a reset at every flash step of a secure Wi-SUN
# node's enrolment, on the SDK's own NVM3 and Mbed TLS: the old credential,
# the new one or none, never a mix.
# test_nv_refused: nodescale.nv's refusal line (node/nv_refused.h): one,
# then one a minute at most with the count since.
# test_nv_text: a stored network name (node/nv_text.h) read back, against
# an NVM3 that, like the SDK's, reads an object only at its stored length.
# test_nv_budget: nodescale.nv's write budget (node/nv_budget.h): 8 KB at
# power-on, 900 B an hour, kept across a reset.
# test_heap_guard: the heap guard's floors (node/heap_guard.h), the
# free heap and the largest block a collection must leave.
# test_ble_ad: the AD structure reader of the coprocessor's BLE scan (ble_ad.h):
# BTHome service data, an AltBeacon, both in one frame, a truncated structure
# and a zero-length one.
# test_ble_core_listen: the application's BLE listen (node/ble_core.c) against
# the file itself and the real link client, with a fake coprocessor on the
# UART and AppMain's queue and the RTOS stubbed: listening() is what the
# coprocessor runs, set only by an OK in the session; a refusal, the client's
# E_TIMEOUT, E_STATE and E_NO_SPACE and a stale answer change nothing; a new
# session clears it and nothing is replayed; the release's stop is sent again
# until it is answered OK.
# test_hex_decode: the hex decoder (node/hex_decode.h) of `port call`,
# `site key` and `thread join`: an odd length, a bad digit, the bound.
# test_net_mesh: net_core's mesh table (net/net_mesh.h): `net use`'s word
# against each port's name, the NV kind, and `net`'s help and usage lines
# built from the table, on a two-mesh table and a one-mesh one.
# test_net_thread_ot: Thread on a one-chip node (ports/thread/node/net_thread_ot.c)
# against a stand-in for OpenThread (host/ot_fake.h): the receive ring, also
# after AppMain's queue refused its drain, the join by name and `nb`'s table;
# test_net_thread_ot_secure, the same as a secure build, where a name alone joins
# nothing. The link then checks that the dev binary holds the default key and the
# join by name's text and the secure one neither (tools/check_no_default_creds.py).
# test_svc_net: the coprocessor's Thread service (ports/wp2/wp2_mg24_app/svc_net.c)
# against a stand-in for OpenThread (host/ot_fake.h): datagrams received, and the
# join by name, with room in AppMain's queue and without; test_svc_net_secure, the
# same as a secure build, where a name alone joins nothing.
# test_utc_s: nodescale.sys.utc_s()'s arithmetic (node/utc_s.h) at both
# ends: None before sync, 2026, and the 2060 edge of a 32-bit SoC's small ints.
# test_app_area: the code that keeps those bounds (node/app_area.c and
# fw_slot.c): what NV holds at each write a reset could cut, a download
# admitted only below the area or an install in progress, a core download
# stopping the application before its pages, no writer while a core image is
# armed or committing, random sequences of every writer, and a core rebuilt
# from its delta (core_z.c): its dry run, its commit, a reset or a failure at
# each of its phases.
# test_qstr_pool: the VM's qstr pools double up to the port's cap (our patch to
# MicroPython's py/qstr.h), against the reference port's mpconfigport.h.
# test_float_text: the CLI's write of a float property (node/float_text.h)
# through MicroPython's own parser (py/parsenum.c), against the host's strtof;
# test_float_text_novm, the same as an image with no VM reads it (NODE_NO_VM:
# libc's strtof, no MicroPython on the include path).
# test_bundle_mgr: bundle_mgr.c's trial and its nodescale.nv staging, the file
# itself over the real nv_stage.c, bundle parser and SHA-256, with NVM3 in
# memory across simulated resets, the event loop and the VM driven by hand,
# and the envsensor bundle in the slot: the install refused and retried, the
# trial failed and unmarked, the lost pass, the move before an install; and
# bundle_mgr's own lock: AppMain never waits for it, the data model's taken
# only inside it.
# test_console_busy: the console commands that read the data model (version,
# sys, features, dm) while an application holds it with dm.batch(), against
# the node core's sys_core.c and dm_core.c and the real engine: each answers
# busy at once and AppMain never waits, for longer than the watchdog's period.
# test_bundle: SHA-256's vectors, and the bundle parser against a bundle the
# builder (python/tools/bundle.py) makes and headers that break each rule;
# test_bundle_secure, the same built as a secure build, which also refuses a
# bundle carrying native code; both hold the node's check of each signed-bundle
# vector (shared/bundle/vectors) to vectors.txt's verdict for its build.
# The core's log formats: every one is in shared/log_formats_core.json, the
# dictionary the gateway decodes a core's records with (tools/log_formats.py).
# The secure build profiles: each reference bootloader's security settings, per
# profile, held to a table (tools/check_secure_profile.py), with the planted
# faults that must fail it; and secure_build.sh refusing an image without its
# profile's marker (tools/secure_build.test.sh) or holding a default network
# credential, which the scan finds in planted images
# (tools/check_no_default_creds.py --self-test).
# The SDK fetch: pkg.slt's pins read, slt asked for exactly them, and an install
# only when slt has none, never answering a prompt, leaving pkg.lock as it was
# when the install only reordered its [dependency] table (tools/sdk_fetch.test.sh).
# The flash margin: build.sh's check of the bytes left in an image's FLASH
# region, and --require-margin failing a build that did not hold the project's
# own margin, main included (tools/flash_margin.test.sh).
# The pins: tools/slc_pins.py's --self-test. Its check (each project's .slcp
# pin entries are what its generated config headers hold, and a dead or
# malformed entry fails) runs on every project the build generates, as does
# check_secure_profile.py on every generated bootloader (tools/slc_generate.sh).
# The configurator files a project changes from the SDK's: tools/slc_inputs.py's
# --self-test (its edits, and its refusals of an SDK file that has moved on).
# The headers that wrap a generated config header: the coprocessor images' OpenThread
# tasks (wp2_mg24_app/ot_rtos/) and dk_fg25_app's trace pins
# (ports/dk_fg25/dk_fg25_app/pti/), each with its projects' wiring
# (tools/sdk_wrappers.test.sh).
# test_gbl_verify: the step-at-a-time GBL check (ota/gbl_verify.c) against the
# GBL vectors, every one-bit change and truncation of a signed one, and GBLs
# signed here, through OpenSSL's libcrypto (pkg-config libcrypto; OpenSSL 3);
# host/gbl_agree.py then holds its verdicts to python/tools/gbl.py's.
# test_mfota_asm: the multicast assembler reassembles a signed GBL from
# shuffled, duplicated and parity-repaired fragments, and it still verifies.
# test_fw_target: the reference node's firmware target table (ports/wp2/wp2_fg25_app/
# fw_targets.c) through the OTA core that iterates it: each target's byte on
# the multicast wire, the file name it fetches, the properties it reads and
# writes and the receiver's lines, against the literals the board fields.
# The mesh lockdown: mesh_commands.h is what shared/mesh_commands.py generates,
# and every command the C sources register has a mesh class there and room in
# the console's table (tools/check_mesh_classes.py, with a planted unclassed
# command, one in a header, commented-out ones and a table one short); and
# test_cli_vm, nodescale.cli.run() held to the same lines in a secure build.
# The threat model: every test docs/Security.md names exists, and a
# renamed one fails the check (tools/check_security_claims.py).
# Optional sets: the C sources use an optional core set (tagctl, thrdnet) only
# under its FEATURE_<SET>_ENABLED guard, so an image may leave it out
# (tools/check_optional_sets.py, with a planted unguarded use).

CC      ?= cc
CFLAGS  ?= -std=gnu11 -Wall -Wextra -Werror -O1 -g
BUILD   := build
GEN     := $(BUILD)/gen
SHARED  := ../../../shared
# The node core (firmware/node), and the reference board whose headers it builds
# against here (flash_layout.h, fw_slot_owner.h, device_config.h).
NODE    := ../../node
BOARD   := ../../../ports/wp2/wp2_fg25_app
PY_GEN  := ../../python/gen/nodescale_features

QCBOR_SRC := ../cbor/src/UsefulBuf.c ../cbor/src/ieee754.c \
             ../cbor/src/qcbor_decode.c ../cbor/src/qcbor_encode.c
LOG_SRC   := ../log_ring.c ../ota/crc32.c
DM_SRC    := ../data_model.c ../dm_schema.c ../rpc_reply.c host/core_port_host.c host/core_log_host.c \
             $(LOG_SRC) $(GEN)/features.c
# -iquote: the generated features.h must not shadow glibc's <features.h>.
DM_INC    := -iquote host -iquote $(GEN) -iquote .. -iquote ../cbor/inc
# QCBOR and the generated code are not written to -Wextra.
DM_FLAGS  := $(CFLAGS) -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers

CRYPTO_CFLAGS := $(shell pkg-config --cflags libcrypto)
CRYPTO_LIBS   := $(shell pkg-config --libs libcrypto)
GBL_VECTORS   := ../../python/tests/vectors/gbl
GBL_SRC       := ../ota/gbl_verify.c ../ota/sha256.c ../ota/crc32.c host/crypto_host.c host/gbl_make.c
GBL_DEPS      := $(GBL_SRC) ../ota/gbl_verify.h ../crypto_port.h host/gbl_make.h
# gbl.py needs the cryptography package: run it through uv where uv is, else a python3 that
# has it; with neither, gbl_agree is skipped here and the pipeline runs `make gbl-agree` where
# uv is.
PY_CRYPTO     := $(if $(shell command -v uv),uv run --quiet --no-project --with cryptography==44.0.0 python3,$(if $(shell python3 -c 'import cryptography' 2>/dev/null && echo y),python3))

TESTS := $(BUILD)/test_log_ring $(BUILD)/test_node_contact $(BUILD)/test_data_model $(BUILD)/test_data_model_small_pool \
         $(BUILD)/test_dm_guard $(BUILD)/test_dm_guard_small_pool \
         $(BUILD)/test_node_proto $(BUILD)/test_node_proto_secure $(BUILD)/test_cli_vm $(BUILD)/test_cli_vm_secure \
         $(BUILD)/test_tftp_get $(BUILD)/test_port_core \
         $(BUILD)/test_coproc_core $(BUILD)/test_coproc_dfu $(BUILD)/test_usb_dfu \
         $(BUILD)/test_bundle $(BUILD)/test_bundle_secure $(BUILD)/test_identify $(BUILD)/test_tx_power $(BUILD)/test_fw_trial $(BUILD)/test_no_trial \
         $(BUILD)/test_ota_mgr \
         $(BUILD)/test_gbl_verify $(BUILD)/test_mfota_asm $(BUILD)/test_utc_sync \
         $(BUILD)/test_qstr_pool \
         $(BUILD)/test_float_text $(BUILD)/test_float_text_novm $(BUILD)/test_slot_plan $(BUILD)/test_hold_plan $(BUILD)/test_trial_plan \
         $(BUILD)/test_trial_claim $(BUILD)/test_supervisor_heap $(BUILD)/test_nv_stage $(BUILD)/test_nv_reserve \
         $(BUILD)/test_wisun_cred_reset \
         $(BUILD)/test_nv_refused $(BUILD)/test_nv_text $(BUILD)/test_nv_budget $(BUILD)/test_heap_guard $(BUILD)/test_utc_s \
         $(BUILD)/test_app_area $(BUILD)/test_bundle_mgr $(BUILD)/test_bundle_mgr_secure $(BUILD)/test_fw_target \
         $(BUILD)/test_uart_frame $(BUILD)/test_uart_frame_link $(BUILD)/test_uart_frame_boot \
         $(BUILD)/test_hex_decode $(BUILD)/test_ble_ad $(BUILD)/test_ble_core_listen \
         $(BUILD)/test_net_mesh $(BUILD)/test_net_thread_ot $(BUILD)/test_net_thread_ot_secure $(BUILD)/test_console_busy $(BUILD)/test_lzma_enc $(BUILD)/test_svc_net $(BUILD)/test_svc_net_secure

# The SDK's NVM3 itself, configured as the image's (host/nvm3_default_config.h
# holds wp2_fg25_app.slcp's NVM3 settings), with host/nvm3_sdk standing in for
# the device header. The SDK is not part of this repository: SISDK=<the
# reference port's vendor SDK root>, an absolute path, names it, and with none
# test_nv_reserve is skipped, and test_wisun_cred_reset, which takes the SDK's
# Mbed TLS too.
SISDK ?=
NVM3_SDK := $(SISDK)/platform_core/platform
NVM3_SRC := $(addprefix $(NVM3_SDK)/emdrv/nvm3/src/,nvm3.c nvm3_cache.c nvm3_object.c nvm3_page.c nvm3_utils.c nvm3_lock.c)
NVM3_INC := -iquote host/nvm3_sdk -iquote $(NVM3_SDK)/emdrv/nvm3/inc \
            -iquote $(NVM3_SDK)/emdrv/nvm3/config -iquote $(NVM3_SDK)/common/inc -iquote $(NVM3_SDK)/emdrv/common/inc
ifeq ($(and $(SISDK),$(wildcard $(NVM3_SDK)/emdrv/nvm3/src/nvm3.c)),)
TESTS := $(filter-out $(BUILD)/test_nv_reserve $(BUILD)/test_wisun_cred_reset,$(TESTS))
endif

# test_app_area's bundles, deltas and cores, in the order its main() reads them.
APP_AREA_FILES := $(BUILD)/bulk-0.0.0-test.fpk $(BUILD)/bulk-0.0.0-test.fpz \
    $(BUILD)/bulk-0.0.0-test.fpd $(BUILD)/bulk-0.0.0-base.romfs $(BUILD)/bulk-0.0.0-bad.fpds \
    $(BUILD)/core-base.core $(BUILD)/core-test.core $(BUILD)/core-test.gbd $(BUILD)/core-bad.gbds \
    $(BUILD)/core-big.gbds $(BUILD)/bulk-0.0.0-test.sfpk $(BUILD)/bulk-0.0.0-signed.fpz \
    $(BUILD)/bulk-0.0.0-signed.fpd $(BUILD)/bulk-0.0.0-signed-base.romfs $(BUILD)/core-gap.gbds

.PHONY: all test clean fuzz-transit
all: test

test: $(TESTS) $(BUILD)/envsensor-0.0.0-test.fpk $(BUILD)/bulk-0.0.0-test.fpz $(BUILD)/bulk-0.0.0-test.fpd $(BUILD)/core-test.gbd
	@set -e; for t in $(filter-out $(BUILD)/test_bundle $(BUILD)/test_bundle_secure $(BUILD)/test_bundle_mgr $(BUILD)/test_bundle_mgr_secure $(BUILD)/test_gbl_verify $(BUILD)/test_utc_sync $(BUILD)/test_app_area,$(TESTS)); do ./$$t; done
	@./$(BUILD)/test_app_area $(APP_AREA_FILES)
	@./$(BUILD)/test_bundle $(BUILD)/envsensor-0.0.0-test.fpk $(SHARED)/bundle/vectors
	@./$(BUILD)/test_bundle_secure $(BUILD)/envsensor-0.0.0-test.fpk $(SHARED)/bundle/vectors
	@./$(BUILD)/test_bundle_mgr $(BUILD)/envsensor-0.0.0-test.fpk
	@./$(BUILD)/test_bundle_mgr_secure $(SHARED)/bundle/vectors
	@./$(BUILD)/test_gbl_verify $(GBL_VECTORS)
	@$(if $(filter $(BUILD)/test_nv_reserve,$(TESTS)),,echo "test_nv_reserve, test_wisun_cred_reset: skipped, SISDK names no Simplicity SDK")
	@echo "utc_sync$(if $(UTC_ORACLE_FLAGS), (against the oracle in $(UTC_ORACLE))):"
	@set -e; ./$(BUILD)/test_utc_sync rules; ./$(BUILD)/test_utc_sync late; ./$(BUILD)/test_utc_sync stats; \
	  ./$(BUILD)/test_utc_sync latefirst; ./$(BUILD)/test_utc_sync stepfwd; ./$(BUILD)/test_utc_sync burst; \
	  for s in 1 2 3 4 5; do ./$(BUILD)/test_utc_sync random $$s; done
	@$(if $(PY_CRYPTO),$(MAKE) --no-print-directory gbl-agree,echo "gbl_agree: skipped, it needs uv or python3 with cryptography")
	@python3 ../../tools/log_formats.py --check
	@python3 ../../tools/check_secure_profile.py
	@python3 ../../tools/check_secure_profile.py --self-test
	@bash ../../tools/secure_build.test.sh
	@bash ../../tools/sdk_fetch.test.sh
	@bash ../../tools/flash_margin.test.sh
	@bash ../../tools/sisdk.test.sh
	@bash ../../tools/slc_generate.test.sh
	@bash ../../tools/sdk_wrappers.test.sh
	@python3 ../../tools/check_no_default_creds.py --self-test
	@python3 ../../tools/slc_pins.py --self-test
	@python3 -I ../../tools/slc_inputs.py --self-test
	@python3 $(SHARED)/mesh_commands.py --check ../mesh_commands.h
	@python3 ../../tools/check_mesh_classes.py
	@python3 ../../tools/check_mesh_classes.py --self-test
	@python3 ../../tools/check_security_claims.py
	@python3 ../../tools/check_security_claims.py --self-test
	@python3 ../../tools/check_optional_sets.py
	@python3 ../../tools/check_optional_sets.py --self-test

# The transit and delta decoders over FUZZ_ROUNDS changed files, from
# FUZZ_SEED (the time by default): test_app_area with its two seeded passes made
# long, half the files each. A failure prints its bundle, round and seed, and the
# same rounds and seed repeat it.
FUZZ_ROUNDS ?= 1000000
FUZZ_SEED ?= $(shell date +%s)
fuzz-transit: $(BUILD)/test_app_area $(BUILD)/bulk-0.0.0-test.fpz $(BUILD)/bulk-0.0.0-test.fpd $(BUILD)/core-test.gbd
	FUZZ_ROUNDS=$(FUZZ_ROUNDS) FUZZ_SEED=$(FUZZ_SEED) ./$(BUILD)/test_app_area $(APP_AREA_FILES)

# The ring's records against shared/log_record.py's, by the vectors it emits.
$(GEN)/log_vectors.h: host/log_vectors.py $(SHARED)/log_record.py | $(BUILD)
	@mkdir -p $(GEN)
	python3 host/log_vectors.py > $@

$(BUILD)/test_log_ring: test_log_ring.c $(LOG_SRC) ../log_ring.h ../core_port.h host/core_log_host.c $(GEN)/log_vectors.h
	$(CC) $(CFLAGS) $(SAN) -iquote host -iquote $(GEN) -iquote .. -o $@ test_log_ring.c $(LOG_SRC) host/core_log_host.c

$(BUILD)/test_slot_plan: test_slot_plan.c $(NODE)/slot_plan.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_hold_plan: test_hold_plan.c $(NODE)/hold_plan.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_trial_plan: test_trial_plan.c $(NODE)/trial_plan.h $(NODE)/heap_guard.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_trial_claim: test_trial_claim.c $(NODE)/trial_plan.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -pthread -iquote $(NODE) -o $@ $< -lpthread

$(BUILD)/test_nv_stage: test_nv_stage.c $(NODE)/nv_stage.c $(NODE)/nv_stage.h $(NODE)/nv_keys.h $(GEN)/features.h \
                        host/nvm3_default.h host/nvm3_default_config.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) -iquote host -iquote $(NODE) -iquote ../../runtime -iquote $(GEN) -iquote .. \
	    -o $@ test_nv_stage.c $(NODE)/nv_stage.c ../log_ring.c ../ota/crc32.c host/core_log_host.c

$(BUILD)/test_nv_reserve: test_nv_reserve.c $(NODE)/nv_stage.c $(NODE)/nv_stage.h $(NODE)/nv_keys.h \
                          host/nvm3_default_config.h host/nvm3_sdk/em_device.h $(GEN)/features.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(NVM3_INC) -iquote $(NODE) -iquote host -iquote ../../runtime -iquote $(GEN) -iquote .. \
	    -o $@ test_nv_reserve.c $(NODE)/nv_stage.c $(NVM3_SRC) ../log_ring.c ../ota/crc32.c host/core_log_host.c

MBEDTLS_SDK := $(SISDK)/mbedtls
WCR_CFG     := -iquote host/wisun_cred '-DMBEDTLS_CONFIG_FILE="mbedtls_config_host.h"' \
               -I$(MBEDTLS_SDK)/include -I$(MBEDTLS_SDK)/library \
               -I$(SISDK)/platform_core/platform/security/sl_component/sl_mbedtls_support/inc
$(BUILD)/mbedtls/%.o: $(MBEDTLS_SDK)/library/%.c host/wisun_cred/mbedtls_config_host.h
	@mkdir -p $(@D)
	$(CC) -std=gnu11 -O2 -g -w $(WCR_CFG) -c -o $@ $<
WCR_NODE := ../../../ports/wisun/node
$(BUILD)/test_wisun_cred_reset: test_wisun_cred_reset.c $(WCR_NODE)/net_wisun_cred.c $(WCR_NODE)/net_wisun_cred.h \
                                $(WCR_NODE)/net_wisun_cred_policy.h $(NODE)/nv_keys.h $(wildcard host/wisun_cred/*.h) \
                                host/nvm3_default_config.h host/nvm3_sdk/em_device.h $(GEN)/features.h \
                                $(patsubst $(MBEDTLS_SDK)/library/%.c,$(BUILD)/mbedtls/%.o,$(wildcard $(MBEDTLS_SDK)/library/*.c)) | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(NVM3_INC) $(WCR_CFG) -iquote $(WCR_NODE) -iquote $(NODE) -iquote host \
	    -iquote ../../runtime -iquote $(GEN) -iquote .. -o $@ test_wisun_cred_reset.c $(WCR_NODE)/net_wisun_cred.c \
	    $(NVM3_SRC) ../log_ring.c ../ota/crc32.c host/core_log_host.c $(BUILD)/mbedtls/*.o \
	    -Wl,--wrap=nvm3_writeData,--wrap=nvm3_deleteObject

$(BUILD)/test_nv_refused: test_nv_refused.c $(NODE)/nv_refused.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_nv_text: test_nv_text.c $(NODE)/nv_text.c $(NODE)/nv_text.h host/nvm3_default.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote host -iquote $(NODE) -o $@ test_nv_text.c $(NODE)/nv_text.c

$(BUILD)/test_nv_budget: test_nv_budget.c $(NODE)/nv_budget.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_heap_guard: test_heap_guard.c $(NODE)/heap_guard.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_utc_s: test_utc_s.c $(NODE)/utc_s.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_hex_decode: test_hex_decode.c $(NODE)/hex_decode.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote $(NODE) -o $@ $<

$(BUILD)/test_ble_ad: test_ble_ad.c ../ble_ad.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote .. -o $@ $<

BLE_CORE_SRC := $(NODE)/ble_core.c ../coproc_link/coproc_link.c ../coproc_link/coproc_link_client.c $(LOG_SRC) \
                host/core_log_host.c $(QCBOR_SRC)
$(BUILD)/test_ble_core_listen: test_ble_core_listen.c $(BLE_CORE_SRC) $(NODE)/ble_core.h ../coproc_link/coproc_link_client.h \
                               host/cmsis_os2.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(PORT_INC) $(SAN) -o $@ test_ble_core_listen.c $(BLE_CORE_SRC) -lm

$(BUILD)/test_net_mesh: test_net_mesh.c ../../net/net_mesh.h ../../net/net_port_select.h ../net_port.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote ../../net -iquote .. -o $@ $<

$(BUILD)/test_qstr_pool: test_qstr_pool.c ../../micropython/py/qstr.h $(NODE)/mp/mpconfigport.h | $(BUILD)
	$(CC) $(CFLAGS) -DNO_QSTR -I ../../micropython -I $(NODE)/mp -o $@ $<

# parsenum.c's other functions want the VM: the linker drops them.
$(BUILD)/test_float_text: test_float_text.c $(NODE)/float_text.h ../../micropython/py/parsenum.c $(NODE)/mp/mpconfigport.h | $(BUILD)
	$(CC) $(CFLAGS) -Wno-unused-parameter -DNO_QSTR -DMP_QSTRnull=0 -I ../../micropython -I $(NODE)/mp -iquote $(NODE) \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $< ../../micropython/py/parsenum.c -lm

$(BUILD)/test_float_text_novm: test_float_text.c $(NODE)/float_text.h | $(BUILD)
	$(CC) $(CFLAGS) -DNODE_NO_VM -iquote $(NODE) -o $@ $< -lm

$(BUILD)/test_node_contact: test_node_contact.c ../node_contact.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -O1 -o $@ $<

# A downstream build may hold utc_sync.h to an oracle of its own: UTC_ORACLE=<folder>,
# an absolute path, names a folder holding utc_oracle.mk, which sets the
# flags (UTC_ORACLE_FLAGS, defining UTC_SYNC_ORACLE), sources and
# dependencies the test is built with, and utc_oracle.h, which the test
# includes. Without it the rules run alone.
UTC_ORACLE ?=
ifneq ($(and $(UTC_ORACLE),$(wildcard $(UTC_ORACLE)/utc_oracle.mk)),)
include $(UTC_ORACLE)/utc_oracle.mk
endif
$(BUILD)/test_utc_sync: test_utc_sync.c ../utc_sync.h $(UTC_ORACLE_DEPS) | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) $(UTC_ORACLE_FLAGS) -iquote host -iquote .. -o $@ test_utc_sync.c $(UTC_ORACLE_SRC)

$(BUILD)/test_identify: test_identify.c ../identify.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -O1 -iquote .. -o $@ $<

$(BUILD)/test_tx_power: test_tx_power.c $(NODE)/tx_power.h $(GEN)/features.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -O1 -iquote $(NODE) -iquote $(GEN) -iquote .. -o $@ $<

# The port's boot does its steps in the order the simulation runs them (host/trial_port_order.py).
$(BUILD)/test_fw_trial: test_fw_trial.c ../ota/fw_trial.c ../ota/fw_trial.h ../ota/fw_slot.h ../../node/fw_trial_port.c \
                        host/trial_port_order.py | $(BUILD)
	@python3 -I host/trial_port_order.py ../../node/fw_trial_port.c
	@python3 -I host/trial_port_order.py --self-test ../../node/fw_trial_port.c
	$(CC) $(CFLAGS) $(SAN) -iquote .. -iquote ../ota -o $@ test_fw_trial.c ../ota/fw_trial.c -lm

$(BUILD)/test_ota_mgr: test_ota_mgr.c $(NODE)/ota_mgr.c $(NODE)/ota_mgr.h $(NODE)/fw_trial_port.c $(NODE)/fw_trial_port.h \
                       ../ota/fw_trial.c ../ota/fw_trial.h $(BOARD)/fw_slot_owner.h $(BOARD)/fw_targets.c \
                       ../ota/fw_target.h ../ota/fw_fetch.h $(GEN)/features.h $(GEN)/features.c \
                       $(LOG_SRC) host/core_log_host.c | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(APP_AREA_INC) -o $@ test_ota_mgr.c $(NODE)/fw_trial_port.c ../ota/fw_trial.c \
	    $(BOARD)/fw_targets.c $(GEN)/features.c host/core_log_host.c $(LOG_SRC) -lm

# The trial port's stand-in on a kit that applies no core defines all of fw_trial_port.h:
# test_no_trial.c's code, its comments left out, calls each function the header names.
$(BUILD)/test_no_trial: test_no_trial.c ../../../ports/dk_mg24/dk_mg24_app/no_trial.c ../../node/fw_trial_port.h | $(BUILD)
	@names=$$(grep -o 'fw_trial_port_[A-Za-z0-9_]*' ../../node/fw_trial_port.h | sort -u); \
	[ -n "$$names" ] || { echo "fw_trial_port.h names no fw_trial_port_ function"; exit 1; }; \
	code=$$(python3 -c 'import re, sys; print(re.sub(r"//[^\n]*|/\*.*?\*/", "", open(sys.argv[1]).read(), flags=re.S))' test_no_trial.c); \
	for f in $$names; do \
	  printf '%s\n' "$$code" | grep -q "$$f(" || { echo "test_no_trial.c does not call $$f"; exit 1; }; \
	done
	$(CC) $(CFLAGS) $(SAN) -iquote ../../node -o $@ test_no_trial.c ../../../ports/dk_mg24/dk_mg24_app/no_trial.c

# The reference node's data model, as wp2_fg25_app generates it.
$(GEN)/features.c $(GEN)/features.h: $(wildcard $(SHARED)/*.py) | $(BUILD)
	python3 $(SHARED)/features_desc.py --generate --sets node,pwr,thrdnet,app \
	    --nv-layout extended --runtime-sets --output-dir $(GEN) >/dev/null 2>&1

$(GEN)/schemas.h: host/schemas.py $(wildcard $(PY_GEN)/*.py) $(wildcard $(SHARED)/*.py) | $(BUILD)
	@mkdir -p $(GEN)
	python3 host/schemas.py > $@

DM_DEPS := test_data_model.c $(DM_SRC) $(GEN)/features.h $(GEN)/schemas.h \
           ../data_model.h ../dm_schema.h ../core_port.h ../log_ring.h host/device_config.h

$(BUILD)/test_data_model: $(DM_DEPS)
	$(CC) $(DM_FLAGS) $(DM_INC) -o $@ test_data_model.c $(DM_SRC) $(QCBOR_SRC) -lm

$(BUILD)/test_dm_guard: test_dm_guard.c $(filter-out test_data_model.c,$(DM_DEPS))
	$(CC) $(DM_FLAGS) $(DM_INC) -o $@ test_dm_guard.c $(DM_SRC) $(QCBOR_SRC) -lm

# calpt and its guard fill the pool, so calpt's update does not fit.
$(BUILD)/test_dm_guard_small_pool: test_dm_guard.c $(filter-out test_data_model.c,$(DM_DEPS))
	$(CC) $(DM_FLAGS) $(DM_INC) -DDM_POOL_SIZE=600 -DDM_GUARD_SMALL_POOL -Wno-unused-function \
	    -o $@ test_dm_guard.c $(DM_SRC) $(QCBOR_SRC) -lm

$(BUILD)/test_data_model_small_pool: $(DM_DEPS)
	$(CC) $(DM_FLAGS) $(DM_INC) -DDM_POOL_SIZE=256 -DDM_TEST_SMALL_POOL -Wno-unused-function \
	    -o $@ test_data_model.c $(DM_SRC) $(QCBOR_SRC) -lm

NP_SRC := ../node_proto.c ../rpc_frame.c
# Under the sanitizers: a write one past a buffer passed this test on the host
# and broke `register` on the main SoC.
#
# Apple clang 17's AddressSanitizer runtime deadlocks before main on macOS 26:
# a program that only returns 0 never starts, so every test built with it hangs
# instead of failing. Probe once with a five-second limit; a host whose ASan
# binary cannot start gets UBSan alone, and says so. Linux (CI) and any host
# whose ASan starts keep both. A report of either ends the test, failed.
ASAN_STARTS := $(shell d=$$(mktemp -d) && printf 'int main(void) { return 0; }\n' >$$d/p.c \
	&& $(CC) -fsanitize=address -o $$d/p $$d/p.c >/dev/null 2>&1 \
	&& { $$d/p & p=$$!; (sleep 5; kill -9 $$p) >/dev/null 2>&1 & k=$$!; \
	     wait $$p && echo yes; kill $$k; } 2>/dev/null; rm -rf $$d)
ifeq ($(ASAN_STARTS),yes)
SAN    := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
else
$(info AddressSanitizer binaries cannot start on this host; building with UBSan only)
SAN    := -fsanitize=undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
endif

$(BUILD)/test_node_proto: test_node_proto.c $(NP_SRC) $(DM_DEPS) ../node_proto.h
	$(CC) $(DM_FLAGS) $(DM_INC) $(SAN) -o $@ test_node_proto.c $(NP_SRC) $(DM_SRC) $(QCBOR_SRC) -lm

# The same tests as a secure build: `cmd` answers only shared/mesh_commands.py's
# mesh-read lines, checked against every entry of its table.
$(GEN)/mesh_vectors.h: $(SHARED)/mesh_commands.py | $(BUILD)
	@mkdir -p $(GEN)
	python3 $(SHARED)/mesh_commands.py --vectors > $@

$(BUILD)/test_node_proto_secure: test_node_proto.c $(NP_SRC) $(DM_DEPS) ../node_proto.h ../cli_policy.h ../mesh_commands.h $(GEN)/mesh_vectors.h
	$(CC) $(DM_FLAGS) $(DM_INC) $(SAN) -DNODESCALE_SECURE_BUILD=1 -DNODESCALE_SECURE_PROFILE=1 -Wno-unused-function \
	    -o $@ test_node_proto.c $(NP_SRC) $(DM_SRC) $(QCBOR_SRC) -lm

# nodescale.cli.run()'s gate (firmware/node/cli.c's cli_vm_post()) against the
# same vectors: a secure build runs from the VM only the mesh-read lines, a dev
# build every C command (host/cli/ stubs the SDK's stream and heap headers).
CV_INC := -iquote host/cli -iquote host -iquote host/btl -iquote $(NODE) -iquote $(NODE)/mp -iquote ../../runtime \
          -iquote .. -iquote ../coproc_link -iquote ../cbor/inc -iquote $(GEN)
CV_DEPS := test_cli_vm.c $(NODE)/cli.c $(NODE)/cli.h ../cli_policy.h ../mesh_commands.h $(GEN)/mesh_vectors.h \
           $(wildcard host/cli/*.h) $(LOG_SRC) host/core_log_host.c
$(BUILD)/test_cli_vm: $(CV_DEPS) | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -DMAX_COMMANDS=64 $(CV_INC) -o $@ test_cli_vm.c $(NODE)/cli.c $(LOG_SRC) host/core_log_host.c
$(BUILD)/test_cli_vm_secure: $(CV_DEPS) | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -DMAX_COMMANDS=64 -DNODESCALE_SECURE_BUILD=1 -DNODESCALE_SECURE_PROFILE=1 $(CV_INC) \
	    -o $@ test_cli_vm.c $(NODE)/cli.c $(LOG_SRC) host/core_log_host.c

$(BUILD)/test_tftp_get: test_tftp_get.c ../ota/tftp_get.c ../ota/tftp_get.h ../net_port.h ../core_port.h ../log_ring.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) -iquote host -iquote .. -o $@ test_tftp_get.c ../ota/tftp_get.c $(LOG_SRC) host/core_log_host.c

PORT_SRC := $(NODE)/port_core.c ../coproc_link/coproc_link.c
PORT_INC := -iquote host -iquote $(NODE) -iquote $(BOARD) -iquote $(NODE)/mp -iquote ../../runtime -iquote ../coproc_link \
            -iquote .. -iquote ../cbor/inc '-DUART_RPC_SIZES="coproc_link_sizes.h"'

# test_uart_frame: the UART frame and the RPC transport over it, at each
# image's sizes: the defaults, the coprocessor link's (wp2_fg25_app, wp2_mg24_app, the
# dev kits) and the coprocessor bootloader's (wp2_mg24_boot_app's CMakeLists.txt).
UART_SRC  := ../uart_rpc/cobs.c ../uart_rpc/crc16.c ../uart_rpc/uart_receiver.c ../uart_rpc/uart_rpc.c \
             ../uart_rpc/uart_sender.c $(QCBOR_SRC)
UART_DEPS := test_uart_frame.c $(UART_SRC) $(wildcard ../uart_rpc/*.h) ../coproc_link/coproc_link_sizes.h
UART_INC  := -iquote .. -iquote ../uart_rpc -iquote ../coproc_link -iquote ../cbor/inc

$(BUILD)/test_uart_frame: $(UART_DEPS) | $(BUILD)
	$(CC) $(DM_FLAGS) $(UART_INC) $(SAN) -o $@ test_uart_frame.c $(UART_SRC) -lm

$(BUILD)/test_uart_frame_link: $(UART_DEPS) | $(BUILD)
	$(CC) $(DM_FLAGS) $(UART_INC) '-DUART_RPC_SIZES="coproc_link_sizes.h"' $(SAN) -o $@ test_uart_frame.c $(UART_SRC) -lm

$(BUILD)/test_uart_frame_boot: $(UART_DEPS) | $(BUILD)
	$(CC) $(DM_FLAGS) $(UART_INC) -DMAX_COBS_FRAME_SIZE=1100 $(SAN) -o $@ test_uart_frame.c $(UART_SRC) -lm

$(BUILD)/test_port_core: test_port_core.c $(PORT_SRC) $(NODE)/port_core.h host/cmsis_os2.h $(LOG_SRC) | $(BUILD)
	$(CC) $(DM_FLAGS) $(PORT_INC) $(SAN) -o $@ test_port_core.c $(PORT_SRC) $(LOG_SRC) host/core_log_host.c \
	    $(QCBOR_SRC) -lm

THREAD_NODE := ../../../ports/thread/node
# OpenThread's headers and the SDK's that the Thread services include, each host/ot_fake.h.
OT_HEADERS := $(addprefix $(GEN)/ot/,$(addsuffix .h,em_assert em_device sl_ot_rtos_adaptation $(addprefix openthread/,cli \
              dataset diag instance ip6 link message thread thread_ftd udp platform/radio)))
$(OT_HEADERS): | $(BUILD)
	@mkdir -p $(@D)
	@echo '#include "ot_fake.h"' > $@

NET_THREAD_OT_SRC := $(THREAD_NODE)/net_thread_ot.c $(LOG_SRC) host/core_log_host.c host/core_port_host.c
NET_THREAD_OT_DEPS := test_net_thread_ot.c $(NET_THREAD_OT_SRC) $(wildcard $(THREAD_NODE)/*.h) host/ot_fake.h $(OT_HEADERS) \
                      $(GEN)/features.h ../coproc_link/coproc_link.h
NET_THREAD_OT_CC = $(CC) $(DM_FLAGS) $(DM_INC) $(PORT_INC) -iquote ../../net -iquote $(THREAD_NODE) -iquote $(GEN)/ot \
                   -I $(GEN)/ot -I host $(SAN) -o $@ test_net_thread_ot.c $(NET_THREAD_OT_SRC)
$(BUILD)/test_net_thread_ot: $(NET_THREAD_OT_DEPS)
	$(NET_THREAD_OT_CC)

$(BUILD)/test_net_thread_ot_secure: $(NET_THREAD_OT_DEPS) $(BUILD)/test_net_thread_ot ../../tools/check_no_default_creds.py
	$(NET_THREAD_OT_CC) -DNODESCALE_SECURE_BUILD
	@python3 -B -c 'import sys; sys.path.insert(0, "../../tools"); from check_no_default_creds import scan; \
	dev, secure = (scan(open(f, "rb").read(), demo=[]) for f in sys.argv[1:]); \
	sys.exit(f"the scan finds only {dev} in the dev build" if len(dev) < 3 else f"the secure build holds {secure}" if secure else 0)' \
	    $(BUILD)/test_net_thread_ot $@ || { rm -f $@; exit 1; }
COPROC_APP := ../../../ports/wp2/wp2_mg24_app
SVC_NET_SRC := $(COPROC_APP)/svc_net.c ../coproc_link/coproc_link.c $(LOG_SRC) host/core_log_host.c host/core_port_host.c \
               $(QCBOR_SRC)
SVC_NET_DEPS := test_svc_net.c $(SVC_NET_SRC) $(COPROC_APP)/svc_net.h $(COPROC_APP)/link_server.h host/ot_fake.h \
                $(OT_HEADERS) ../coproc_link/coproc_link.h $(GEN)/features.h
SVC_NET_CC = $(CC) $(DM_FLAGS) $(DM_INC) $(PORT_INC) -iquote ../../net -iquote $(COPROC_APP) -iquote $(GEN)/ot -I $(GEN)/ot \
             -I host $(SAN) -o $@ test_svc_net.c $(SVC_NET_SRC) -lm
$(BUILD)/test_svc_net: $(SVC_NET_DEPS)
	$(SVC_NET_CC)

$(BUILD)/test_svc_net_secure: $(SVC_NET_DEPS)
	$(SVC_NET_CC) -DNODESCALE_SECURE_BUILD

COPROC_CORE_SRC := $(NODE)/coproc_core.c ../coproc_link/coproc_link.c $(GEN)/features.c $(LOG_SRC) \
                   host/core_log_host.c host/core_port_host.c $(QCBOR_SRC)
$(BUILD)/test_coproc_core: test_coproc_core.c $(COPROC_CORE_SRC) $(NODE)/coproc_core.h $(NODE)/tx_power.h \
                       ../coproc_link/coproc_link.h ../coproc_link/coproc_link_client.h $(GEN)/features.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(DM_INC) $(PORT_INC) -iquote host/btl $(SAN) -o $@ test_coproc_core.c $(COPROC_CORE_SRC) -lm

COPROC_DFU_SRC := $(NODE)/coproc_dfu.c $(BOARD)/fw_targets.c $(GEN)/features.c $(UART_SRC) $(LOG_SRC) host/core_log_host.c \
              host/core_port_host.c
$(BUILD)/test_coproc_dfu: test_coproc_dfu.c $(COPROC_DFU_SRC) $(NODE)/coproc_dfu.h $(BOARD)/fw_slot_owner.h ../coproc_link/coproc_link_client.h \
                      $(GEN)/features.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(DM_INC) $(PORT_INC) -iquote ../ota $(SAN) -o $@ test_coproc_dfu.c $(COPROC_DFU_SRC) -lm

# host/usb_dfu/ stands in for the SDK's I/O stream; the test defines the session's peers.
USB_DFU_SRC := $(BOARD)/usb_dfu.c ../uart_rpc/cobs.c ../uart_rpc/crc16.c ../ota/crc32.c $(GEN)/features.c $(QCBOR_SRC)
$(BUILD)/test_usb_dfu: test_usb_dfu.c $(USB_DFU_SRC) $(wildcard $(NODE)/*.h $(BOARD)/*.h ../ota/*.h ../uart_rpc/*.h) \
                       ../../runtime/app.h $(wildcard host/usb_dfu/*.h) $(GEN)/features.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) -iquote host/usb_dfu -iquote host -iquote $(NODE) -iquote $(BOARD) -iquote ../../runtime \
	    -iquote $(GEN) -iquote .. -iquote ../ota -iquote ../uart_rpc -iquote ../cbor/inc -o $@ test_usb_dfu.c $(USB_DFU_SRC) -lm

BUNDLE_SRC  := ../ota/bundle.c ../ota/bundle_sig.c ../ota/sha256.c
BUNDLE_DEPS := $(BUNDLE_SRC) ../ota/bundle.h ../ota/bundle_sig.h ../ota/sha256.h

$(BUILD)/test_bundle: test_bundle.c $(BUNDLE_DEPS) | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) -iquote .. -iquote ../cbor/inc -o $@ test_bundle.c $(BUNDLE_SRC) $(QCBOR_SRC) -lm

# The secure build checks signatures, through OpenSSL as test_gbl_verify does.
$(BUILD)/test_bundle_secure: test_bundle.c $(BUNDLE_DEPS) host/crypto_host.c ../crypto_port.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(CRYPTO_CFLAGS) -DNODESCALE_SECURE_BUILD=1 -DNODESCALE_SECURE_PROFILE=1 -iquote .. \
	    -iquote ../cbor/inc -o $@ test_bundle.c $(BUNDLE_SRC) host/crypto_host.c $(QCBOR_SRC) $(CRYPTO_LIBS) -lm

# host/test_signing_key.h is the test key as `sign.py pubkey` writes it for a secure build;
# test_sign.py holds it to sign.py's output, and test_gbl_verify to the PEM.
$(BUILD)/test_gbl_verify: test_gbl_verify.c $(GBL_DEPS) host/test_signing_key.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) $(CRYPTO_CFLAGS) -iquote .. -iquote host -o $@ test_gbl_verify.c $(GBL_SRC) $(CRYPTO_LIBS)

# The core's GBL verdicts against gbl.py's, on the vectors and variants of them.
.PHONY: gbl-agree
gbl-agree: $(BUILD)/test_gbl_verify
	$(if $(PY_CRYPTO),,$(error gbl-agree needs uv or python3 with cryptography))
	@$(PY_CRYPTO) host/gbl_agree.py $(BUILD)/test_gbl_verify $(GBL_VECTORS) $(BUILD)/gbl_agree

$(BUILD)/test_mfota_asm: test_mfota_asm.c ../ota/mfota_asm.c ../ota/mfota_asm.h ../ota/fw_slot.h ../ota/fw_target.h \
                         $(BOARD)/fw_targets.c $(BOARD)/fw_slot_owner.h $(GBL_DEPS) $(GEN)/features.h $(GEN)/features.c \
                         ../log_ring.c ../log_ring.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(CRYPTO_CFLAGS) $(DM_INC) -iquote ../ota -iquote $(BOARD) -o $@ test_mfota_asm.c \
	    ../ota/mfota_asm.c $(BOARD)/fw_targets.c $(GBL_SRC) $(GEN)/features.c ../log_ring.c host/core_log_host.c $(CRYPTO_LIBS) -lm

# The reference node's firmware target table through the OTA core that reads it: each
# entry's wire bytes, file names and properties against literals.
FT_SRC := ../ota/mfota_asm.c ../ota/crc32.c ../log_ring.c $(BOARD)/fw_targets.c $(GEN)/features.c host/core_log_host.c
$(BUILD)/test_fw_target: test_fw_target.c ../ota/fw_fetch.c ../ota/fw_fetch.h ../ota/mfota_rx.c ../ota/mfota_rx.h \
                         ../ota/fw_target.h ../ota/fw_slot.h ../ota/mfota_asm.h ../log_ring.h $(BOARD)/fw_slot_owner.h \
                         $(FT_SRC) $(GEN)/features.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(DM_INC) -iquote ../ota -iquote $(BOARD) -o $@ test_fw_target.c $(FT_SRC) -lm

# The area and the slot's owner (fw_slot.c): host/ and host/btl/ stub NVM3,
# the RTOS, the bootloader and the SDK's headers; the test defines them, stubs
# the flash and the VM, and maps the slot.
APP_AREA_INC := -iquote host/btl -iquote host -iquote $(NODE) -iquote $(BOARD) -iquote $(NODE)/mp -iquote ../../runtime -iquote $(GEN) \
                -iquote .. -iquote ../ota -DFLASH_PAGE_SIZE=8192

# A bundle in transit expands through the LZMA SDK's decoder (public domain), the
# same LzmaDec API the reference port links from its vendor SDK. host/lzma holds
# the upstream copy (LZMA SDK 19.00), so the tests need no vendor SDK. It is built
# with _LZMA_SIZE_OPT, as the reference port builds its copy; that copy is an
# earlier release of the same decoder, so the tests prove this code against
# 19.00's decoding, not the vendor's file.
LZMA_DIR := host/lzma
LZMA_DEFS := -D_LZMA_SIZE_OPT

$(BUILD)/test_app_area: test_app_area.c $(NODE)/app_area.c $(NODE)/app_area.h $(NODE)/slot_plan.h $(NODE)/fw_slot.c \
                        $(BOARD)/fw_slot_owner.h $(BOARD)/fw_targets.c ../ota/fw_target.h $(NODE)/data_fetch.c \
                        $(NODE)/data_fetch.h ../ota/fw_fetch.h $(NODE)/bundle_z.c $(NODE)/bundle_z.h \
                        ../ota/bundle.c ../ota/bundle.h $(NODE)/core_z.c $(NODE)/core_z.h ../ota/core_delta.c \
                        ../ota/core_delta.h ../ota/lzma_enc.c ../ota/lzma_enc.h ../ota/sha256.c \
                        $(GEN)/features.h $(wildcard host/*.h host/btl/*.h) | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(APP_AREA_INC) -DCORE_Z_TEST_ALLOC $(LZMA_DEFS) -iquote $(LZMA_DIR) -iquote ../cbor/inc -o $@ test_app_area.c \
	    ../ota/crc32.c ../ota/bundle.c $(BOARD)/fw_targets.c ../ota/lzma_enc.c ../ota/sha256.c ../ota/core_delta.c \
	    $(NODE)/core_z.c $(LZMA_DIR)/LzmaDec.c $(QCBOR_SRC) -lm

# A test application's bundle, past the decoder's 64 KB window, and its transit
# file as the gateway writes it.
$(BUILD)/bulk-0.0.0-test.fpk: host/test_app.py ../../python/tools/bundle.py | $(BUILD)
	rm -rf $(BUILD)/apps && python3 host/test_app.py $(BUILD)/apps
	python3 ../../python/tools/bundle.py build bulk --apps $(BUILD)/apps --version 0.0.0-test --out $(BUILD) >/dev/null

$(BUILD)/bulk-0.0.0-test.fpz: $(BUILD)/bulk-0.0.0-test.fpk host/transit_vector.py \
                              ../../../gateway/gateway-server/src/core/firmware/rules/bundle_transit.py
	python3 host/transit_vector.py $< $@

# A delta to it from a base one module changed and one dropped, as the gateway
# writes it, and that base's image as the installer lays it out; and the same
# as a gateway that signs serves them: the bundle signed, its transit file and
# its delta from the base signed, and the image of the base signed.
$(BUILD)/bulk-0.0.0-test.fpd: $(BUILD)/bulk-0.0.0-test.fpk host/delta_vector.py \
                                 ../../../gateway/gateway-server/src/core/firmware/rules/bundle_delta.py \
                                 ../../../gateway/gateway-server/src/core/firmware/rules/bundle_transit.py \
                                 ../../../gateway/gateway-server/src/core/firmware/rules/bundle_rules.py
	python3 host/delta_vector.py $< $@ $(BUILD)/bulk-0.0.0-base.romfs $(BUILD)/bulk-0.0.0-bad.fpds \
	    $(BUILD)/bulk-0.0.0-test.sfpk $(BUILD)/bulk-0.0.0-signed.fpz $(BUILD)/bulk-0.0.0-signed.fpd \
	    $(BUILD)/bulk-0.0.0-signed-base.romfs

# A core delta between two synthetic cores, as the gateway writes it
# (core_delta.py), the cores' program bytes, deltas the node refuses, a
# larger pair whose delta spans several pages, and a pair with a long run of
# 0xFF.
$(BUILD)/core-test.gbd: host/core_vector.py ../../../gateway/gateway-server/src/core/firmware/rules/core_delta.py \
                        ../../../gateway/gateway-server/src/core/firmware/rules/bundle_delta.py \
                        $(BOARD)/flash_layout.h $(BOARD)/fw_slot_owner.h | $(BUILD)
	python3 host/core_vector.py $(BUILD)/core-base.core $(BUILD)/core-test.core $@ $(BUILD)/core-bad.gbds \
	    $(BUILD)/core-big.gbds $(BUILD)/core-gap.gbds

# The node's LZMA encoder against the LZMA SDK's decoder, at the reference
# bootloader's limits.
$(BUILD)/test_lzma_enc: test_lzma_enc.c ../ota/lzma_enc.c ../ota/lzma_enc.h | $(BUILD)
	$(CC) $(CFLAGS) $(SAN) $(LZMA_DEFS) -iquote .. -iquote $(LZMA_DIR) -o $@ test_lzma_enc.c ../ota/lzma_enc.c $(LZMA_DIR)/LzmaDec.c

# A dev build's signature check (bundle_sig.c) with no site key stored
# (host/site_key_host.c): every bundle is accepted.
BM_SRC := $(NODE)/bundle_mgr.c $(NODE)/nv_stage.c ../ota/bundle.c ../ota/bundle_sig.c ../ota/sha256.c \
          host/site_key_host.c
$(BUILD)/test_bundle_mgr: test_bundle_mgr.c $(BM_SRC) $(wildcard $(NODE)/*.h $(BOARD)/*.h) $(GEN)/features.h \
                          $(wildcard host/bundle_mgr/*.h) | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) -iquote host/bundle_mgr -iquote host -iquote host/btl -iquote $(NODE) -iquote $(BOARD) \
	    -iquote $(NODE)/mp -iquote ../../runtime -iquote $(GEN) -iquote .. -iquote ../ota -iquote ../cbor/inc \
	    -o $@ test_bundle_mgr.c $(BM_SRC) $(LOG_SRC) host/core_log_host.c $(QCBOR_SRC) -lm

# The same as a secure build holding shared/bundle/vectors' site key (the test
# gives site_key_get()), checking signatures through OpenSSL: a bundle rebuilt
# from a delta or a transit file that is unsigned or signed by another key is
# refused and fetched signed, and the signed form refused ends the attempt.
$(BUILD)/test_bundle_mgr_secure: test_bundle_mgr.c $(filter-out host/site_key_host.c,$(BM_SRC)) host/crypto_host.c \
                                 $(wildcard $(NODE)/*.h $(BOARD)/*.h) $(GEN)/features.h \
                                 $(wildcard host/bundle_mgr/*.h) | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) $(CRYPTO_CFLAGS) -DNODESCALE_SECURE_BUILD=1 -DNODESCALE_SECURE_PROFILE=1 \
	    -Wno-unused-function -iquote host/bundle_mgr -iquote host -iquote host/btl -iquote $(NODE) -iquote $(BOARD) \
	    -iquote $(NODE)/mp -iquote ../../runtime -iquote $(GEN) -iquote .. -iquote ../ota -iquote ../cbor/inc \
	    -o $@ test_bundle_mgr.c $(filter-out host/site_key_host.c,$(BM_SRC)) host/crypto_host.c $(LOG_SRC) \
	    host/core_log_host.c $(QCBOR_SRC) $(CRYPTO_LIBS) -lm

# host/console/ stubs the Micrium task list, NVM3, the EMU and MicroPython's
# float parser; the test defines them and the commands' other peers, and owns
# the data model's lock (no host/core_port_host.c).
CB_SRC := $(NODE)/sys_core.c $(NODE)/dm_core.c ../data_model.c ../dm_schema.c ../rpc_reply.c \
          host/core_log_host.c $(LOG_SRC) $(GEN)/features.c
$(BUILD)/test_console_busy: test_console_busy.c $(CB_SRC) $(wildcard $(NODE)/*.h $(BOARD)/*.h) \
                            $(wildcard host/console/*.h host/console/py/*.h) $(GEN)/features.h | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) -iquote host/console -iquote host -iquote host/btl -iquote $(NODE) -iquote $(BOARD) \
	    -iquote $(NODE)/mp -iquote ../../runtime -iquote $(GEN) -iquote .. -iquote ../coproc_link -iquote ../cbor/inc \
	    -o $@ test_console_busy.c $(CB_SRC) $(QCBOR_SRC) -lm

# test_supervisor_heap: supervisor.c's watch() feeding the heap guard's state
# to a trial (bundle_mgr_trial_heap_watch()), the VM and the bundle manager
# stubbed: the pass waits while the guard counts, the verdict comes first.
SUP_SRC := $(NODE)/supervisor.c
$(BUILD)/test_supervisor_heap: test_supervisor_heap.c $(SUP_SRC) $(wildcard $(NODE)/*.h $(BOARD)/*.h) $(GEN)/features.h \
                               $(wildcard host/supervisor/*.h) | $(BUILD)
	$(CC) $(DM_FLAGS) $(SAN) -iquote host/supervisor -iquote host -iquote host/btl -iquote $(NODE) -iquote $(BOARD) \
	    -iquote $(NODE)/mp -iquote ../../runtime -iquote $(GEN) -iquote .. -iquote ../ota -iquote ../cbor/inc \
	    -o $@ test_supervisor_heap.c $(SUP_SRC) $(LOG_SRC) host/core_log_host.c -lm

$(BUILD)/envsensor-0.0.0-test.fpk: $(wildcard ../../../packs/demo/apps/envsensor/*) ../../python/tools/bundle.py | $(BUILD)
	python3 ../../python/tools/bundle.py build envsensor --apps ../../../packs/demo/apps --version 0.0.0-test --out $(BUILD) >/dev/null

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)
