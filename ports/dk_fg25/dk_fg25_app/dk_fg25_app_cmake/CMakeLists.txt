# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# dk_fg25_app: wp2_fg25_app, the WP2's FG25 application, on the Silicon Labs xG25 radio
# board BRD4270B on a WSTK mainboard, for evaluating NodeScale without a Firia
# board.
#
#   ./build.sh dk_fg25_app          (from firmware/)
#
# The build runs `slc generate` first, which writes dk_fg25_app.cmake (the
# slc target: the SDK's code and the sources the .slcp lists) and
# toolchain.cmake beside this file (firmware/tools/slc_generate.sh).
cmake_minimum_required(VERSION 3.25)
project(dk_fg25_app VERSION 1.0 LANGUAGES C CXX ASM)
include(dk_fg25_app.cmake)
# The firmware tree, and in it the node core this board runs.
get_filename_component(_fw ${CMAKE_CURRENT_LIST_DIR}/../../../../firmware ABSOLUTE)
set(_node ${_fw}/node)
# The node side of each mesh: ports/<mesh>/node.
get_filename_component(_ports ${CMAKE_CURRENT_LIST_DIR}/../../.. ABSOLUTE)
# Every SDK path, generated or ours, goes through SISDK_DIR: the project's
# simplicity_sdk link, which the build makes (tools/slc_generate.sh).
include(${_fw}/cmake/sisdk.cmake)
sisdk_use_dir(slc)
secure_profile_radio_check(slc)
# pti/ keeps the radio board's packet trace pins out (its header says why);
# the SDK board header config/'s copy comes from is pinned.
target_include_directories(slc BEFORE PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../pti")
sdk_pin(boards/hardware/board/config/brd4270b_brd4002a/sl_rail_util_pti_config.h
    994bd0593d98f4aacbf46f64d8e487edee96963240f1ace2c7be71425e7db42e)

# The project's own sources (main.c, app_init.c) are listed in the .slcp, so
# the SLC-generated dk_fg25_app.cmake compiles them into the slc target.
# Everything else is the node core (nodescale_core, below), as wp2_fg25_app
# builds it, with that board's headers (device_config.h, flash_layout.h,
# fw_slot_owner.h, machine_board.h) and board.py: this image is that
# application on the dev kit's board.
set(_wp2 ${_ports}/wp2/wp2_fg25_app)
target_include_directories(slc PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}/..
    ${_wp2}
)

# NVM3 at the top of flash, not at the end of the core's region where the
# linker would put it (flash_layout.h, TheoryOfOps.md 6.1).
target_compile_definitions(slc PUBLIC
    NVM3_BASE=0x081D6000u
)

# nv_stage.c is checked against this SDK's NVM3, as in wp2_fg25_app.
set(NVM3_DIR ${CMAKE_CURRENT_LIST_DIR}/../${COPIED_SDK_PATH}/platform_core/platform/emdrv/nvm3)
include(${_node}/nvm3_check.cmake)

add_executable(dk_fg25_app
    # The board's own: a UART console, the WP2's firmware targets and meshes
    # (with no MG24, coproc_dfu is never started and the coprocessor link client, though
    # linked, never starts)
    ${_wp2}/fw_targets.c
    ${_wp2}/net_meshes.c
    ${_fw}/runtime/efr32/uart_hal.c
    ${_fw}/runtime/uart_console.c
)

# `version` names the commit and the time of this build (build_id.h).
include(${_node}/build_id.cmake)
core_build_id(dk_fg25_app)

# The kit joins the WP2's default network, WP2-Net-1, like a new WP2
# (firmware/net/net_mesh.h), so it joins a gateway's default network.
target_compile_definitions(slc PUBLIC
    WISUN_DEFAULT_NAME="WP2-Net-1"
    THREAD_DEFAULT_NAME="WP2-Net-1"
)

# The node core: the WP2's data model (node, pwr and app compiled in, with
# thrdnet unless NODESCALE_OPTIONAL_SETS says otherwise), both meshes, and the
# MicroPython VM (firmware/cmake/nodescale_core.cmake).
include(${_fw}/cmake/nodescale_core.cmake)
nodescale_core(dk_fg25_app SETS node,pwr,app OPTIONAL_SETS thrdnet NETS wisun thread VM BOARD ${_wp2})

# Link with slc and write the image's .s37, .hex and .bin (cmake/slc_image.cmake).
slc_image(dk_fg25_app)
