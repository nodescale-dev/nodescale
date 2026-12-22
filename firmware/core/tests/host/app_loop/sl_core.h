// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The SDK's critical sections for test_app_loop, which runs one thread.
#pragma once
#define CORE_DECLARE_IRQ_STATE
#define CORE_ENTER_ATOMIC() ((void)0)
#define CORE_EXIT_ATOMIC()  ((void)0)
