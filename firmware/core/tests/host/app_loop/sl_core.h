// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The SDK's critical sections for test_app_loop, which runs one thread: it
// plays what comes in as one ends.
#pragma once
void core_enter(void);
void core_exit(void);
#define CORE_DECLARE_IRQ_STATE
#define CORE_ENTER_ATOMIC() core_enter()
#define CORE_EXIT_ATOMIC()  core_exit()
