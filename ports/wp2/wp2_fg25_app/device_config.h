// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The WP2 FG25 core's build configuration, read by the generated features.c
 * (the core's data model: node, pwr, thrdnet and app compiled in, every other set
 * of the model registered by an application; TheoryOfOps.md 5.3). */
#pragma once

// The core's version, reported in node.fwMainCur. A float stepping by 0.1
// (firmware/CLAUDE.md); the WP2 core counts from 0.1 until its first
// field release.
#define FW_MAIN_VERSION  1.8f

// The factory feature mask: the always-on sets. `features set` stores a mask
// naming application sets too (an application set is reported once it is
// both enabled and registered).
#define CFG_FEATURE_SETS (FEATURE_NODE_ENABLED | FEATURE_PWR_ENABLED)
