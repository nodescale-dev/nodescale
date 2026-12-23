// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The core's instructions app_bare.c sleeps with, for test_app_loop: a WFI is
// where the test's time goes on.
#pragma once
void __WFI(void);
#define __DSB()         ((void)0)
#define __disable_irq() ((void)0)
#define __enable_irq()  ((void)0)
