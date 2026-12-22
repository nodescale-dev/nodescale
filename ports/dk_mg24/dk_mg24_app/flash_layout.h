// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/*
 * The kit's internal flash (EFR32MG24B210, 1536 KB), bottom to top, as on a
 * WP2's FG25 (ports/wp2/wp2_fg25_app/flash_layout.h): the bootloader, the
 * core, LittleFS, the image slot, NVM3. The core's region is the .slcp's
 * memory_flash_size; NVM3's place is NVM3_BASE (CMakeLists.txt). The kit's
 * serial bootloader has no storage slot, so the slot is a raw region
 * (FW_SLOT_RAW_BASE): an application's image and its rollback copy live at
 * its top (app_area.h), and a core staged there is never applied.
 */
#ifndef LAYOUT_FLASH_H
#define LAYOUT_FLASH_H

#define LAYOUT_PAGE_SIZE   (8192u)
#define LAYOUT_TOP         (0x08000000u + 1536u * 1024u)

#define LAYOUT_CORE_BASE   (0x08010000u)
#define LAYOUT_FS_BASE     (0x08100000u)   // the core's end (960 KB)
#define LAYOUT_SLOT_BASE   (0x08106000u)
#define LAYOUT_SLOT_SIZE   (448u * 1024u)
#define LAYOUT_NVM3_BASE   (0x08176000u)
#define LAYOUT_NVM3_SIZE   (40u * 1024u)

#define LAYOUT_FS_SIZE     (LAYOUT_SLOT_BASE - LAYOUT_FS_BASE)

#endif
