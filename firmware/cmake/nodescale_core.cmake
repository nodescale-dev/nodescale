# SPDX-License-Identifier: Apache-2.0
# Copyright Firia, Inc. and NodeScale contributors
#
# nodescale_core.cmake: the node core's build, written once for every image
# that runs it (wp2_fg25_app and the two dev kits). An image's own CMakeLists
# lists its own files and settings, then calls
#
#   nodescale_core(<target> SETS <set,set,...> [OPTIONAL_SETS <set,set,...>]
#                  NETS <mesh>... [VM] [INCLUDE_BEFORE] [ONECHIP])
#
# after add_executable(<target> ...) and before linking it to the generated
# project's library (the `slc` target). It adds:
#
# - the release flags (-Os, -g0, LTO, NDEBUG, a stripped link) and the core's
#   compile definitions (QCBOR without tags 4 and 5; uart_rpc's sizes from the
#   coprocessor link, core/coproc_link/coproc_link_sizes.h) to that target;
# - the data model: SETS compiled in, with the optional sets OPTIONAL_SETS
#   names unless NODESCALE_OPTIONAL_SETS says otherwise (optional_sets.cmake),
#   the extended NV layout, every other set registered at run time, generated
#   into the build tree on every change to shared/ (never committed);
# - the core's include paths, on that target, after the SDK's or, with
#   INCLUDE_BEFORE, ahead of them (an image with OpenThread needs that: its
#   include/openthread holds a cli.h);
# - the core's sources: the console, CLI, data model, network and gateway
#   protocol, the multicast receiver and firmware slot, the coprocessor link and its
#   RPC, the runtime and QCBOR;
# - each mesh NETS names (wisun, thread): its node code in ports/<mesh>/node,
#   and for Wi-SUN the release-only `rf` test and the event task's settings;
# - VM: the MicroPython VM and what the core runs it with (the application
#   supervisor and area, bundles, the port, `sys`, the VM's own sources);
# - ONECHIP, for a board with no coprocessor: the coprocessor link, its RPC,
#   its firmware update and BLE through it are left out, node/coproc_none.c
#   answers for them as a link that is never up, and Thread runs on the chip
#   itself (ports/thread/node/net_thread_ot.c) instead of through the link;
# - debug builds at -Os for what is not stepped through (QCBOR, the portable
#   OTA modules, the shared core's and the node's own C, the generated
#   data model, the generated project's output, the SDK, MicroPython),
#   so the debug image fits (TheoryOfOps.md 6.1);
# - the checkout's path mapped out of assert() strings.
#
# Defines _fw, _node and _ports for the caller (the firmware tree, the node
# core, and ports/), and _dm_gen (the generated data model's folder).

include_guard(GLOBAL)
include(${CMAKE_CURRENT_LIST_DIR}/secure_profile.cmake)

get_filename_component(_nodescale_core_fw ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)

macro(nodescale_core _nc_target)
    cmake_parse_arguments(_nc "VM;INCLUDE_BEFORE;ONECHIP" "SETS;OPTIONAL_SETS" "NETS" ${ARGN})
    if(NOT _nc_SETS)
        message(FATAL_ERROR "nodescale_core(${_nc_target}): SETS names no data-model set")
    endif()
    set(_fw ${_nodescale_core_fw})
    set(_node ${_fw}/node)
    get_filename_component(_ports ${_fw}/../ports ABSOLUTE)
    get_filename_component(_repo_dir ${_fw}/.. ABSOLUTE)
    set(_shared ${_repo_dir}/shared)
    set(_dm_gen ${CMAKE_BINARY_DIR}/datamodel)

    # Release configuration overrides, appended to that target so they
    # come AFTER the generated defaults (GCC: the last flag wins).
    target_compile_options(slc PUBLIC
        $<$<AND:$<CONFIG:release>,$<COMPILE_LANGUAGE:C>>:-Os>
        $<$<AND:$<CONFIG:release>,$<COMPILE_LANGUAGE:C>>:-g0>
        $<$<AND:$<CONFIG:release>,$<COMPILE_LANGUAGE:C>>:-flto>
        $<$<AND:$<CONFIG:release>,$<COMPILE_LANGUAGE:CXX>>:-Os>
        $<$<AND:$<CONFIG:release>,$<COMPILE_LANGUAGE:CXX>>:-g0>
        $<$<AND:$<CONFIG:release>,$<COMPILE_LANGUAGE:CXX>>:-flto>
    )
    target_compile_definitions(slc PUBLIC
        $<$<CONFIG:release>:NDEBUG>
        # No decimal fractions or big floats (CBOR tags 4 and 5): no link or
        # gateway message carries them, and decoding them pulls in libm's
        # conversions (100 B of the release GBL, 192 B of debug).
        QCBOR_DISABLE_EXP_AND_MANTISSA
        # The coprocessor link carries whole IPv6 datagrams: every file takes
        # uart_rpc's sizes from core/coproc_link/coproc_link_sizes.h, as on the coprocessor.
        UART_RPC_SIZES="coproc_link_sizes.h"
    )
    target_link_options(slc INTERFACE
        $<$<CONFIG:release>:-flto>
        $<$<CONFIG:release>:-Wl,--strip-all>
    )

    # The data model (TheoryOfOps.md 5.3): SETS, and the optional sets
    # chosen, OPTIONAL_SETS by default.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    include(${_fw}/cmake/optional_sets.cmake)
    nodescale_image_sets(_nc_dm_sets "${_nc_SETS}" "${_nc_OPTIONAL_SETS}")
    file(GLOB _nc_dm_py CONFIGURE_DEPENDS ${_shared}/feature_encoder.py ${_shared}/feature_codegen.py ${_shared}/features_*.py)
    add_custom_command(
        OUTPUT ${_dm_gen}/features.c ${_dm_gen}/features.h
        COMMAND ${Python3_EXECUTABLE} ${_shared}/features_desc.py --generate
                --sets ${_nc_dm_sets} --nv-layout extended --runtime-sets
                --output-dir ${_dm_gen}
        DEPENDS ${_nc_dm_py}
        COMMENT "Generating the core's data model from shared/features_desc.py"
        VERBATIM
    )
    add_custom_target(generate_features DEPENDS ${_dm_gen}/features.c ${_dm_gen}/features.h)
    add_dependencies(slc generate_features)

    set(_nc_inc
        ${_node}
        ${_fw}/runtime
        ${_fw}/core
        ${_fw}/core/uart_rpc
        ${_fw}/core/cbor/inc
        ${_fw}/net
    )
    foreach(_nc_net ${_nc_NETS})
        list(APPEND _nc_inc ${_ports}/${_nc_net}/node)
    endforeach()
    list(APPEND _nc_inc
        ${_fw}/core/coproc_link
        ${_fw}/core/ota
        ${_node}/mp
        ${_dm_gen}
    )
    if(_nc_INCLUDE_BEFORE)
        target_include_directories(slc BEFORE PUBLIC ${_nc_inc})
    else()
        target_include_directories(slc PUBLIC ${_nc_inc})
    endif()

    target_sources(${_nc_target} PRIVATE
        # The console, CLI, data model's commands, network and BLE
        ${_node}/console.c
        ${_node}/cli.c
        ${_node}/dm_core.c
        ${_node}/net_core.c
        ${_node}/nv_text.c
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_node}/ble_core.c>
        # Firmware updates: the image slot's owner, the goals, the coprocessor's
        # DFU and the multicast receiver
        ${_node}/fw_slot.c
        ${_node}/ota_mgr.c
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_node}/coproc_dfu.c>
        ${_fw}/core/ota/mfota_rx.c
        ${_fw}/core/ota/mfota_asm.c
        ${_fw}/core/ota/crc32.c
        ${_fw}/core/ota/tftp_get.c
        ${_fw}/core/ota/fw_fetch.c
        # The gateway protocol and the networks under it (net/)
        ${_fw}/core/node_proto.c
        ${_fw}/core/coap_server.c
        ${_fw}/core/rpc_frame.c
        ${_fw}/net/net_port_select.c
        # The coprocessor link (core/coproc_link) and its RPC (core/uart_rpc)
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/coproc_link/coproc_link.c>
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/coproc_link/coproc_link_client.c>
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/uart_rpc/cobs.c>
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/uart_rpc/crc16.c>
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/uart_rpc/uart_receiver.c>
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/uart_rpc/uart_rpc.c>
        $<$<NOT:$<BOOL:${_nc_ONECHIP}>>:${_fw}/core/uart_rpc/uart_sender.c>
        # A board with no coprocessor: the link is never up (coproc_none.c)
        $<$<BOOL:${_nc_ONECHIP}>:${_node}/coproc_none.c>
        # The data model: the engine, its compiled-in sets, NV
        ${_fw}/core/data_model.c
        ${_fw}/core/dm_schema.c
        ${_fw}/core/rpc_reply.c
        ${_fw}/core/log_ring.c
        ${_dm_gen}/features.c
        # The runtime
        ${_fw}/runtime/app.c
        ${_fw}/runtime/app_rtos.c
        ${_fw}/runtime/efr32/core_port.c
        ${_fw}/runtime/core_port_lock.c
        ${_fw}/runtime/led_mgr.c
        ${_fw}/runtime/nv_mgr.c
        ${_fw}/runtime/reset.c
        # QCBOR
        ${_fw}/core/cbor/src/UsefulBuf.c
        ${_fw}/core/cbor/src/ieee754.c
        ${_fw}/core/cbor/src/qcbor_decode.c
        ${_fw}/core/cbor/src/qcbor_encode.c
        # SDK sources the runtime needs that the .slcp does not pull in
        ${SISDK_DIR}/platform_core/platform/emlib/src/em_wdog.c
        ${SISDK_DIR}/platform_core/platform/peripheral/src/sl_hal_emu.c
    )
    set(_nc_sdk_extra
        ${SISDK_DIR}/platform_core/platform/emlib/src/em_wdog.c
        ${SISDK_DIR}/platform_core/platform/peripheral/src/sl_hal_emu.c
    )

    if("thread" IN_LIST _nc_NETS)
        target_sources(${_nc_target} PRIVATE
            # Thread through the coprocessor link, or on this chip itself
            $<IF:$<BOOL:${_nc_ONECHIP}>,${_ports}/thread/node/net_thread_ot.c,${_ports}/thread/node/net_thread_link.c>
            $<$<BOOL:${_nc_ONECHIP}>:${_ports}/thread/node/thread_radio_ot.c>
            ${_ports}/thread/node/net_thread_mesh.c
        )
        # NET_THREAD_ON_CHIP leaves `ot` out of net_thread_mesh.c, its one
        # reader. A source property, for the reason NET_WISUN_RF_TEST is one.
        if(_nc_ONECHIP)
            set_property(SOURCE ${_ports}/thread/node/net_thread_mesh.c APPEND PROPERTY COMPILE_DEFINITIONS
                NET_THREAD_ON_CHIP=1)
        endif()
    endif()
    if("wisun" IN_LIST _nc_NETS)
        set(_nc_sdk_copy ${CMAKE_CURRENT_LIST_DIR}/../${COPIED_SDK_PATH})
        target_sources(${_nc_target} PRIVATE
            ${_ports}/wisun/node/net_wisun.c
            ${_ports}/wisun/node/net_wisun_udp.c
            ${_ports}/wisun/node/net_wisun_mesh.c
            # The `rf` command, a check of the sub-GHz radio
            # (ports/wisun/node/net_wisun_rf.c on the SDK's RF test plugin, the
            # wisun_rf_test component, added here so it needs no regenerate),
            # is in release builds only: a debug core keeps the flash it takes
            # (about 7.8 KB) for node code. For `rf`, build release.
            $<$<CONFIG:release>:${_ports}/wisun/node/net_wisun_rf.c>
            $<$<CONFIG:release>:${_nc_sdk_copy}/wisun/plugin/sl_wisun_rf_test.c>
            $<$<CONFIG:release>:${_nc_sdk_copy}/wisun/plugin/sl_wisun_rf_test_tools.c>
        )
        # NET_WISUN_RF_TEST gates the command in net_wisun_mesh.c, its one
        # reader. A source property, not a target definition: MicroPython's
        # qstr pass reads the target's definitions and would turn the empty
        # debug expansion into a bare -D.
        set_property(SOURCE ${_ports}/wisun/node/net_wisun_mesh.c APPEND PROPERTY COMPILE_DEFINITIONS
            $<$<CONFIG:release>:NET_WISUN_RF_TEST=1>)
        # The plugin's tools include the SDK stack's common/endian.h, which no
        # include path of the generated project reaches; scoped to that one file.
        set_property(SOURCE ${_nc_sdk_copy}/wisun/plugin/sl_wisun_rf_test_tools.c
            APPEND PROPERTY INCLUDE_DIRECTORIES ${_nc_sdk_copy}/wisun/stack/src)
        # The RF test's logger events (net_wisun_rf.c), release only like it.
        target_link_options(${_nc_target} PUBLIC
            $<$<CONFIG:release>:-Wl,--wrap=sl_wisun_on_event>
        )
        # The wrap redirects only a call the linker sees. Under LTO the event
        # task's call is inlined away (it then logs "[Unknown event: 152]"), so the
        # one file that calls it is compiled without LTO.
        set_source_files_properties(${_nc_sdk_copy}/wisun/plugin/sl_wisun_event_task.c
            PROPERTIES COMPILE_OPTIONS -fno-lto)
        # The same file gets a 2 KiB stack for its task
        # (ports/wisun/node/ws_evt_stack.h): after the line above, which sets
        # the file's options rather than adding to them.
        sdk_source_include(slc wisun/plugin/sl_wisun_event_task.c ${_ports}/wisun/node/ws_evt_stack.h)
        sdk_pin(wisun/plugin/sl_wisun_event_task.c b9d1c6d44dcfe327aa102d09d28442e4c1b1351b1f08bb4df89cd60b45d78a24)
        # A secure image carries no Wi-SUN credential: the node makes its own key
        # and is enrolled over USB (ports/wisun/node/net_wisun_cred.h). A dev
        # image joins with the SDK's demonstration chain and compiles none of it.
        secure_profile_name(_nc_profile)
        if(NOT _nc_profile STREQUAL "dev")
            target_sources(${_nc_target} PRIVATE ${_ports}/wisun/node/net_wisun_cred.c)
        endif()
    endif()

    if(_nc_VM)
        target_sources(${_nc_target} PRIVATE
            # The application's supervisor, its area in the image slot, its
            # bundles and their signatures, and what it runs with
            ${_node}/supervisor.c
            ${_node}/safe_out.c
            ${_node}/fault.c
            ${_node}/bundle_mgr.c
            ${_node}/nv_stage.c
            ${_node}/app_area.c
            ${_node}/data_fetch.c
            ${_node}/fs_layout.c
            ${_node}/port_core.c
            ${_node}/sys_core.c
            ${_node}/fw_trial_port.c
            ${_fw}/core/ota/fw_trial.c
            ${_fw}/core/ota/bundle.c
            ${_fw}/core/ota/bundle_sig.c
            ${_node}/site_key.c
            ${_fw}/core/ota/sha256.c
            # A bundle in transit or as a delta, expanded in the slot
            # (bundle_z.c), and a core rebuilt from its delta (core_z.c, with
            # the core's LZMA encoder), through the LZMA SDK's decoder, which
            # the vendor SDK's bootloader carries
            ${_node}/bundle_z.c
            ${_node}/core_z.c
            ${_fw}/core/ota/core_delta.c
            ${_fw}/core/ota/lzma_enc.c
            ${SISDK_DIR}/bootloader/platform/bootloader/parser/compression/lzma/LzmaDec.c
            # machine.ADC (mp/machine_adc_port.c)
            ${SISDK_DIR}/platform_core/platform/emlib/src/em_iadc.c
            # machine.Counter (mp/machine_counter.c)
            ${SISDK_DIR}/platform_core/platform/emlib/src/em_pcnt.c
        )
        list(APPEND _nc_sdk_extra
            ${SISDK_DIR}/platform_core/platform/emlib/src/em_iadc.c
            ${SISDK_DIR}/platform_core/platform/emlib/src/em_pcnt.c
            ${SISDK_DIR}/bootloader/platform/bootloader/parser/compression/lzma/LzmaDec.c
        )
        set(_nc_lzma_dir ${SISDK_DIR}/bootloader/platform/bootloader/parser/compression/lzma)
        set_property(SOURCE ${_node}/bundle_z.c ${_node}/core_z.c APPEND PROPERTY INCLUDE_DIRECTORIES ${_nc_lzma_dir})
        # A debug image leaves out the rebuild of a core from its delta (core_z.h),
        # for its flash: it fetches each core whole. -DNODESCALE_DEBUG_CORE_DELTA=ON builds the
        # rebuild into a debug image too, for one that drops something else.
        option(NODESCALE_DEBUG_CORE_DELTA "Build the core-delta rebuild into a debug image" OFF)
        if(NOT NODESCALE_DEBUG_CORE_DELTA)
            set_property(SOURCE ${_node}/core_z.c ${_node}/fw_slot.c APPEND PROPERTY COMPILE_DEFINITIONS
                "$<$<CONFIG:debug>:NODESCALE_CORE_DELTA=0>")
        endif()
        # The decoder in its smaller form (rolled loops, a little slower).
        set_property(SOURCE ${_nc_lzma_dir}/LzmaDec.c APPEND PROPERTY COMPILE_DEFINITIONS _LZMA_SIZE_OPT)
        nodescale_core_vm_(${_nc_target})
    endif()

    # Debug builds at -Os for what a debugger is not wanted in, so the debug
    # image fits its region (TheoryOfOps.md 6.1). The SDK's sources (the
    # generated target's and the drivers above), QCBOR (vendored; its decoder
    # is the core's largest object at -Og), the portable OTA modules (each
    # stepped through on the host, under its test in core/tests), the
    # generated project sources and data model, the shared core's own C (the
    # data model, the gateway protocol, the coprocessor link and its RPC), the
    # node's own C (the header port's port_core.c among it, stepped through on
    # the host under core/tests/test_port_core.c), the runtime's services
    # (the RTOS setup, LEDs, NV, reset and the core port's lock) and network
    # port selection. The VM's port is below. What stays at -Og is the glue,
    # where a debugger is most wanted: each mesh's node code (ports/<mesh>/node;
    # wp2_fg25_app builds both meshes' and all its glue at -Os, in its own
    # CMakeLists.txt), the runtime's app loop, core port and UART driver, and
    # the project's target and mesh tables; to step through one of the
    # others, drop it from this list locally.
    sisdk_sources(_nc_slc_sdk_src slc)
    file(GLOB _nc_qcbor_src ${_fw}/core/cbor/src/*.c)
    file(GLOB _nc_core_ota_src ${_fw}/core/ota/*.c)
    file(GLOB _nc_autogen_src ${CMAKE_CURRENT_LIST_DIR}/../autogen/*.c)
    file(GLOB _nc_node_os_src ${_node}/*.c ${_fw}/core/*.c ${_fw}/core/coproc_link/*.c ${_fw}/core/uart_rpc/*.c)
    set(_nc_runtime_os_src ${_fw}/runtime/app_rtos.c ${_fw}/runtime/led_mgr.c
        ${_fw}/runtime/nv_mgr.c ${_fw}/runtime/reset.c ${_fw}/runtime/core_port_lock.c
        ${_fw}/net/net_port_select.c)
    set_property(SOURCE ${_nc_slc_sdk_src} ${_nc_sdk_extra} ${_nc_qcbor_src} ${_nc_core_ota_src}
        ${_nc_autogen_src} ${_dm_gen}/features.c ${_nc_node_os_src} ${_nc_runtime_os_src}
        APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")

    # Keep build paths out of assert() strings, so the image's size does not
    # depend on where the repository is checked out; not -ffile-prefix-map,
    # which would stop gdb finding the sources (8.4 rule 7). GCC takes the
    # last map that matches, so the repository's comes before MicroPython's.
    target_compile_options(slc PRIVATE "SHELL:-fmacro-prefix-map=${_repo_dir}/=")
    target_compile_options(${_nc_target} PRIVATE "SHELL:-fmacro-prefix-map=${_repo_dir}/=")
    if(_nc_VM)
        target_compile_options(${_nc_target} PRIVATE "SHELL:-fmacro-prefix-map=${MICROPY_DIR}/=")
    endif()
endmacro()

# The MicroPython VM and its port (TheoryOfOps.md 8.3), built with
# MicroPython's own CMake rules: qstrs, module and root-pointer registration,
# the version header and the frozen modules. The vendored tree is never edited
# (firmware/micropython/VERSION); the port is firmware/node/mp. A macro, since
# MicroPython's rules read and set the caller's variables.
macro(nodescale_core_vm_ _nc_target)
    set(MICROPY_TARGET ${_nc_target})
    get_filename_component(MICROPY_DIR ${_fw}/micropython ABSOLUTE)
    get_filename_component(MICROPY_PORT_DIR ${_node}/mp ABSOLUTE)
    set(MICROPY_FROZEN_MANIFEST ${MICROPY_PORT_DIR}/manifest.py)
    # No manifest here uses require(); mkrules.cmake only checks the directory
    # has a README, so point it at the vendored tree rather than vendor
    # micropython-lib.
    set(MICROPY_LIB_DIR ${MICROPY_DIR})
    set(MICROPY_ROM_TEXT_COMPRESSION ON)
    set(MICROPY_QSTRDEFS_PORT ${MICROPY_PORT_DIR}/qstrdefsport.h)

    include(${MICROPY_DIR}/py/py.cmake)
    include(${MICROPY_DIR}/extmod/extmod.cmake)
    include(${MICROPY_DIR}/py/usermod.cmake)

    # newlib supplies printf and abort.
    list(REMOVE_ITEM MICROPY_SOURCE_EXTMOD
        ${MICROPY_DIR}/shared/libc/abort_.c
        ${MICROPY_DIR}/shared/libc/printf.c
    )

    set(MICROPY_SOURCE_PORT
        ${MICROPY_PORT_DIR}/vm.c
        ${MICROPY_PORT_DIR}/mphalport.c
        ${MICROPY_PORT_DIR}/modnodescale.c
        ${MICROPY_PORT_DIR}/modnodescale_dm.c
        ${MICROPY_PORT_DIR}/modnodescale_ble.c
        ${MICROPY_PORT_DIR}/modnodescale_port.c
        ${MICROPY_PORT_DIR}/modnodescale_bundle.c
        ${MICROPY_PORT_DIR}/modnodescale_fetch.c
        ${MICROPY_PORT_DIR}/modnodescale_nv.c
        ${MICROPY_PORT_DIR}/modnodescale_net.c
        ${MICROPY_PORT_DIR}/modnodescale_safe.c
        ${MICROPY_PORT_DIR}/flashbdev.c
        ${MICROPY_PORT_DIR}/machine_counter.c
        ${MICROPY_PORT_DIR}/machine_i2c.c
        ${MICROPY_PORT_DIR}/machine_pin.c
        ${MICROPY_PORT_DIR}/machine_spi.c
    )
    set(MICROPY_SOURCE_LIB
        ${MICROPY_DIR}/lib/littlefs/lfs2.c
        ${MICROPY_DIR}/lib/littlefs/lfs2_util.c
        ${MICROPY_DIR}/shared/readline/readline.c
        ${MICROPY_DIR}/shared/runtime/gchelper_native.c
        ${MICROPY_DIR}/shared/runtime/pyexec.c
        ${MICROPY_DIR}/shared/runtime/stdout_helpers.c
        ${MICROPY_DIR}/shared/runtime/sys_stdio_mphal.c
        ${MICROPY_DIR}/shared/timeutils/timeutils.c
    )
    # The generated features.c holds no qstr; it is listed so the qstr pass,
    # which preprocesses modnodescale_dm.c and so the generated features.h, runs
    # after the data model is generated.
    set(MICROPY_SOURCE_QSTR
        ${MICROPY_SOURCE_PY}
        ${MICROPY_SOURCE_EXTMOD}
        ${MICROPY_SOURCE_LIB}
        ${MICROPY_SOURCE_PORT}
        ${_dm_gen}/features.c
    )
    target_sources(${_nc_target} PRIVATE
        ${MICROPY_SOURCE_PY}
        ${MICROPY_SOURCE_EXTMOD}
        ${MICROPY_SOURCE_LIB}
        ${MICROPY_SOURCE_PORT}
        ${MICROPY_DIR}/shared/runtime/gchelper_thumb2.s
    )
    # SYSTEM: MicroPython's headers are not written to the SDK's -Wextra either.
    target_include_directories(${_nc_target} SYSTEM PRIVATE
        ${MICROPY_INC_CORE}
    )
    target_include_directories(${_nc_target} PRIVATE
        ${MICROPY_PORT_DIR}
        ${CMAKE_BINARY_DIR}
    )
    target_compile_definitions(${_nc_target} PRIVATE
        LFS2_NO_MALLOC LFS2_NO_DEBUG LFS2_NO_WARN LFS2_NO_ERROR LFS2_NO_ASSERT
        LFS2_DEFINES=extmod/littlefs-include/lfs2_defines.h
        # extmod/modvfs.c includes the FAT header even with FAT off.
        "FFCONF_H=\"${MICROPY_OOFATFS_DIR}/ffconf.h\""
    )
    # The interpreter's hot paths, as py/py.mk's CSUPEROPT does for Make ports
    # (TheoryOfOps.md 8.4 rule 7): vm.c at -O3 in every build, gc.c in a
    # release build, and at -Os in a debug build, where the flash is the tighter.
    set_property(SOURCE ${MICROPY_PY_DIR}/vm.c APPEND PROPERTY COMPILE_OPTIONS "-O3")
    set_property(SOURCE ${MICROPY_PY_DIR}/gc.c APPEND PROPERTY COMPILE_OPTIONS "$<IF:$<CONFIG:debug>,-Os,-O3>")
    # The rest of the interpreter, its extension modules and its vendored
    # libraries at -Os in a debug build too: with MicroPython's own C at -Og
    # the debug image does not fit the core's region (6.1).
    set(_nc_mp_py_os ${MICROPY_SOURCE_PY} ${MICROPY_SOURCE_EXTMOD} ${MICROPY_SOURCE_LIB})
    list(REMOVE_ITEM _nc_mp_py_os ${MICROPY_PY_DIR}/gc.c ${MICROPY_PY_DIR}/vm.c)
    set_property(SOURCE ${_nc_mp_py_os} APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")
    # MicroPython's own asserts are left out of a debug build, as they are of a
    # release one, for their flash (6.1). The port's and the core's stay. To
    # chase a fault inside the interpreter, drop this line locally.
    set_property(SOURCE ${MICROPY_SOURCE_PY} ${MICROPY_SOURCE_EXTMOD} ${MICROPY_SOURCE_LIB}
        APPEND PROPERTY COMPILE_DEFINITIONS "$<$<CONFIG:debug>:NDEBUG>")
    # MicroPython is not written to the SDK's -Wextra.
    set_property(SOURCE ${MICROPY_SOURCE_PY} ${MICROPY_SOURCE_EXTMOD} ${MICROPY_SOURCE_LIB}
        APPEND PROPERTY COMPILE_OPTIONS -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare -Wno-shadow)
    # The VM's port (firmware/node/mp) at -Os in a debug build too: with it at
    # -Og the debug image outgrows the flash region. To step through a native
    # module, drop it from this list locally.
    file(GLOB _nc_mp_port_src ${MICROPY_PORT_DIR}/*.c)
    set_property(SOURCE ${_nc_mp_port_src} APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")
    # The frozen modules' generated tables (mkrules.cmake's frozen_content.c).
    set_property(SOURCE ${CMAKE_BINARY_DIR}/frozen_content.c APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")

    # The qstr pass preprocesses every source, so it needs the SDK's include
    # paths and defines (the port's files include SDK headers) and the same
    # architecture flags as the compile.
    get_target_property(_nc_slc_inc slc INTERFACE_INCLUDE_DIRECTORIES)
    get_target_property(_nc_slc_def slc INTERFACE_COMPILE_DEFINITIONS)
    # Configuration-dependent ones (NDEBUG) expand to an empty -D in a debug
    # build; no qstr depends on them.
    list(FILTER _nc_slc_def EXCLUDE REGEX "^\\$<")
    set(MICROPY_CPP_INC_EXTRA ${_nc_slc_inc})
    set(MICROPY_CPP_DEF_EXTRA ${_nc_slc_def})
    set(MICROPY_CPP_FLAGS_EXTRA -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard)
    set(MICROPY_CROSS_FLAGS -march=armv7emsp)

    include(${MICROPY_DIR}/py/mkrules.cmake)
endmacro()
