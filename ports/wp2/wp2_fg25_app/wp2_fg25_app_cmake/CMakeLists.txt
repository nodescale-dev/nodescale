# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# wp2_fg25_app: the WP2 board's FG25 application: the node core, the MicroPython VM,
# the data model and both meshes.
#
#   ./build.sh wp2_fg25_app          (from firmware/)
#
# The build runs `slc generate` first, which writes wp2_fg25_app.cmake (the
# slc target: the SDK's code and the sources the .slcp lists) and
# toolchain.cmake beside this file (firmware/tools/slc_generate.sh).
cmake_minimum_required(VERSION 3.25)
project(wp2_fg25_app VERSION 1.0 LANGUAGES C CXX ASM)
include(wp2_fg25_app.cmake)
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
# The USB serial number (sl_usbd_device_config.h) is usb_drv.c's string, filled at boot.
sdk_source_include(slc usb/protocol/usb/src/sl_usbd_core.c ${_fw}/runtime/usb_drv.h)

# The project's own sources (main.c, app_init.c) are listed in the .slcp, so
# the SLC-generated wp2_fg25_app.cmake compiles them into the slc target. The
# node core (nodescale_core, below) adds its own, and its headers go on the slc
# target's include path for app_init.c (and for config/sl_usbd_device_config.h,
# which names usb_drv.h).
target_include_directories(slc PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}/..
)

# NVM3 at the top of flash, not at the end of the core's region where the
# linker would put it (flash_layout.h, TheoryOfOps.md 6.1).
target_compile_definitions(slc PUBLIC
    NVM3_BASE=0x081D6000u
)

set(NVM3_DIR ${CMAKE_CURRENT_LIST_DIR}/../${COPIED_SDK_PATH}/platform_core/platform/emdrv/nvm3)
include(${_node}/nvm3_check.cmake)

add_executable(wp2_fg25_app
    # The board's own: the MG24 (its link and DFU), the USB console and its
    # DFU, the firmware targets and the meshes it carries
    ${_node}/coproc_core.c
    ../usb_dfu.c
    ../fw_targets.c
    ../net_meshes.c
    ${_fw}/runtime/efr32/uart_hal.c
    ${_fw}/runtime/usb_drv.c
)
# The USB DFU receiver and the USB driver under it at -Os in a debug build too,
# so the debug image keeps its flash margin (firmware/AGENTS.md); to step
# through one, drop it here locally.
set_property(SOURCE ../usb_dfu.c ${_fw}/runtime/usb_drv.c APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")
# So is each mesh's node code: Thread's (about 430 bytes) and Wi-SUN's (about
# 1,180); to step through one, drop it here locally.
set_property(SOURCE ${_ports}/thread/node/net_thread_link.c ${_ports}/thread/node/net_thread_mesh.c
    ${_ports}/wisun/node/net_wisun.c ${_ports}/wisun/node/net_wisun_mesh.c ${_ports}/wisun/node/net_wisun_udp.c
    APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")
# So is this image's glue: the runtime's app loop, core port and UART driver,
# app_init.c and main.c, and the target, mesh and Wi-SUN region tables. To step
# through one, drop it here locally.
set_property(SOURCE ${_fw}/runtime/app.c ${_fw}/runtime/efr32/core_port.c ${_fw}/runtime/efr32/uart_hal.c
    ../app_init.c ../main.c ../fw_targets.c ../net_meshes.c ../sl_wisun_regdb.c
    APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:debug>:-Os>")

# `version` names the commit and the time of this build (build_id.h).
include(${_node}/build_id.cmake)
core_build_id(wp2_fg25_app)

# The hat build (preset project-hat, `build.sh wp2_fg25_app --variant hat`): the
# same core with its console on the Pi UART instead of USB (hat_console.h), for
# a test fixture's reference board, docked on a Pi with no USB cable to it.
option(WP2_HAT_CONSOLE "Console on the Pi UART (the fixture golden's build)" OFF)
if(WP2_HAT_CONSOLE)
    target_compile_definitions(slc PUBLIC WP2_HAT_CONSOLE=1)
    target_sources(wp2_fg25_app PRIVATE
        ../hat_console.c
        ${_fw}/runtime/uart_console.c
    )
endif()

# The network a WP2 joins until `wisun name` or `thread name` stores another
# (firmware/net/net_mesh.h): WP2-Net-1, the name a test fixture also stores
# on every board and a gateway's radio files name by default.
target_compile_definitions(slc PUBLIC
    WISUN_DEFAULT_NAME="WP2-Net-1"
    THREAD_DEFAULT_NAME="WP2-Net-1"
)

# The node core: the WP2's data model (node, pwr and app compiled in, with
# thrdnet unless NODESCALE_OPTIONAL_SETS says otherwise; every other set an
# application registers at run time), both meshes, and the MicroPython VM
# with the WP2's board.py beside this image's machine_board.h
# (firmware/cmake/nodescale_core.cmake).
include(${_fw}/cmake/nodescale_core.cmake)
nodescale_core(wp2_fg25_app SETS node,pwr,app OPTIONAL_SETS thrdnet NETS wisun thread VM BOARD ${CMAKE_CURRENT_LIST_DIR}/..)

# Link with slc and write the image's .s37, .hex and .bin (cmake/slc_image.cmake).
slc_image(wp2_fg25_app)
