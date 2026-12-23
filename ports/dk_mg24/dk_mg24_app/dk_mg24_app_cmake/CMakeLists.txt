# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# dk_mg24_app: a Thread envsensor node on the Silicon Labs xG24 dev kit BRD2606A,
# for evaluating NodeScale without a Firia board. The kit has one chip: the
# node core and OpenThread run on it together, with no coprocessor link.
#
#   ./build.sh dk_mg24_app          (from firmware/)
#
# The build runs `slc generate` first, which writes dk_mg24_app.cmake (the
# slc target: the SDK's code and the sources the .slcp lists) and
# toolchain.cmake beside this file (firmware/tools/slc_generate.sh).
cmake_minimum_required(VERSION 3.25)
project(dk_mg24_app VERSION 1.0 LANGUAGES C CXX ASM)
include(dk_mg24_app.cmake)
# Every SDK path, generated or ours, goes through SISDK_DIR: the project's
# simplicity_sdk link, which the build makes (tools/slc_generate.sh).
include(${CMAKE_CURRENT_LIST_DIR}/../../../../firmware/cmake/sisdk.cmake)
sisdk_use_dir(slc)
# OpenThread's tasks as on wp2_mg24_app (its ot_rtos/ header says why).
target_include_directories(slc BEFORE PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/../../../wp2/wp2_mg24_app/ot_rtos")
sdk_pin(openthread/config/sl_openthread_rtos_config.h
    caf6eaf5e5526c8fffb67d5b416f69c949d6f8635089b2a3dfea30c12683054d)

# main.c and app_init.c are listed in the .slcp, so the SLC-generated
# dk_mg24_app.cmake compiles them into the slc target. The rest is the kit's
# own glue, the node core's code and two of wp2_mg24_app's files (the antenna
# switch and OpenThread's AES on the radio's engine), compiled from where it
# lives. This directory comes first on the include path, so its
# device_config.h stands for the WP2's. All of them come BEFORE the SDK's: OpenThread puts
# its include/openthread directory on the path, whose cli.h would otherwise
# stand for the node core's (no SDK source includes a bare "cli.h").
get_filename_component(_fw ${CMAKE_CURRENT_LIST_DIR}/../../../../firmware ABSOLUTE)
set(_node ${_fw}/node)
get_filename_component(_ports ${CMAKE_CURRENT_LIST_DIR}/../../.. ABSOLUTE)
set(_mg ${_ports}/wp2/wp2_mg24_app)
set(_fg ${_ports}/wp2/wp2_fg25_app)

# The multicast receiver's slot (firmware/node/fw_slot.c): the kit's serial
# bootloader has no storage slot, so the 512 KB above the application region
# (linkerfile.ld: 0x08010000 + 960 KB, NVM3 at its top) to the end of the
# MG24B210's 1536 KB stands in. A WP2's FG25 image is about 480 KB.
target_compile_definitions(slc PUBLIC
    FW_SLOT_RAW_BASE=0x08100000UL
    FW_SLOT_RAW_SIZE=0x80000UL
)

# OpenThread's message pool, child table, transmit power and MAC filter.
# A router with 64 message buffers and 10 children: the WP2's coprocessor
# keeps 256 and 32, which with the node core beside them do not fit the
# kit's 256 KB of RAM. 64 holds a firmware multicast at the gateway's default
# pace with room to spare. The kit's MG24B210 is a 10 dBm part, as the WP2's is.
target_compile_definitions(slc PUBLIC
    OPENTHREAD_CONFIG_NUM_MESSAGE_BUFFERS=64
    OPENTHREAD_CONFIG_MLE_MAX_CHILDREN=10
    OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER=10
    OPENTHREAD_CONFIG_MAC_FILTER_ENABLE=1
)

add_executable(dk_mg24_app
    # The kit's own: its meshes (Thread alone), the application
    ../net_meshes.c
    ../no_trial.c
    ../env_app.c
    # From wp2_mg24_app: the antenna switch, and OpenThread's AES on RADIOAES
    ${_mg}/antenna.c
    ${_mg}/ot_aes_radio.c
    # The firmware targets; the multicast receiver stages a WP2's images in a
    # raw region of the kit's flash to measure a campaign (FW_SLOT_RAW_BASE
    # above) and applies none
    ${_fg}/fw_targets.c
    ${_fw}/runtime/uart_console.c
)

# The kit joins the WP2's default Thread network, WP2-Net-1, like a new WP2
# (firmware/net/net_mesh.h), so it joins a gateway's default network.
target_compile_definitions(slc PUBLIC
    THREAD_DEFAULT_NAME="WP2-Net-1"
)

# The node core: node and pwr, with thrdnet unless NODESCALE_OPTIONAL_SETS
# says otherwise, and envsns compiled in for the simulated envsensor
# (env_app.c), which registers nothing at run time; Thread alone; no
# MicroPython VM; one chip (ONECHIP: Thread on OpenThread directly, no
# coprocessor link). Its include paths go ahead of the SDK's.
# firmware/cmake/nodescale_core.cmake.
include(${_fw}/cmake/nodescale_core.cmake)
nodescale_core(dk_mg24_app SETS node,pwr,envsns OPTIONAL_SETS thrdnet NETS thread ONECHIP INCLUDE_BEFORE)
# Ahead of the core's (BEFORE prepends): this directory's device_config.h
# first.
target_include_directories(slc BEFORE PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}/..
    ${CMAKE_CURRENT_LIST_DIR}/../board
    ${_mg}
    ${_fg}
)

# This image has no MicroPython VM (env_app.c stands in for it): the node
# core's float_text.h reads a float typed at the console with libc's strtof,
# not MicroPython's parser.
target_compile_definitions(dk_mg24_app PUBLIC
    NODE_NO_VM
)

target_link_options(dk_mg24_app PUBLIC
    # ot_aes_radio.c runs OpenThread's AES blocks on RADIOAES and drops its
    # key copies with the keys, as on wp2_mg24_app
    -Wl,--wrap=otPlatCryptoAesEncrypt
    -Wl,--wrap=otPlatCryptoDestroyKey
)

# Link with slc and write the image's .s37, .hex and .bin (cmake/slc_image.cmake).
slc_image(dk_mg24_app)

# The join by name's default Thread key: the product's, when it names one
# (cmake/thread_key.cmake).
thread_key_apply(dk_mg24_app)
