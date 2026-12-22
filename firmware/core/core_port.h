// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* core_port — what core needs from the device it runs on, besides the network.
 *
 * Core code is event driven and single threaded: it runs in one application
 * task and defers work by posting handlers back into that task. Each device
 * (board + RTOS combination) implements this header once.
 */

#ifndef CORE_PORT_H
#define CORE_PORT_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*core_fn_t)(void *arg);

/** Run @p fn(@p arg) in the application task as soon as possible.
 *  @return false if the handler could not be queued. */
bool core_post(core_fn_t fn, void *arg);

/** Where the device keeps a delayed handler it has no room for yet: static and
 *  zeroed, one for each handler core_post_delayed() is given. */
typedef struct { uintptr_t of[6]; } core_place_t;

/** Run @p fn(@p arg) in the application task after @p delay_ms: late when the
 *  device is busy, but never lost. Posted again while it waits in @p place, it
 *  runs once, with the last @p arg and delay. */
void core_post_delayed(core_place_t *place, core_fn_t fn, void *arg, uint32_t delay_ms);

/** A 32-bit random number, good enough to spread nodes' timing apart. */
uint32_t core_random32(void);

/** Milliseconds since boot. */
uint64_t core_uptime_ms(void);

/** The data model's lock (data_model.h), recursive: its holder may take it
 *  again, and releases it as often. Waits up to @p timeout_ms (UINT32_MAX:
 *  for ever). @return false on a timeout. */
bool core_dm_lock(uint32_t timeout_ms);
void core_dm_unlock(void);

/** A short critical section, safe from any task (log_ring.h's copy in and
 *  out): interrupts masked. @return the state core_crit_exit() restores. */
uint32_t core_crit_enter(void);
void core_crit_exit(uint32_t state);

/* Severity, falling as the number rises (shared/log_record.py LEVEL_NAMES). */
#define CORE_LOG_CRITICAL 0
#define CORE_LOG_ERROR    1
#define CORE_LOG_WARNING  2   /* and above: also a record in log_ring */
#define CORE_LOG_INFO     3
#define CORE_LOG_DEBUG    4

/**
 * Log one line at @p level (CORE_LOG_*) and, at WARNING and above, put a
 * record of it in the ring (log_ring.h). The format must be a string literal:
 * its text is the record's token.
 */
#define core_log(level, ...) core_log_emit((uint8_t)(level), __VA_ARGS__)

/** core_log()'s body, in log_ring.c. */
void core_log_emit(uint8_t level, const char *fmt, ...)
#if defined(__GNUC__)
  __attribute__((format(printf, 2, 3)))
#endif
  ;

/** Print one log line at @p level (CORE_LOG_*), its arguments in @p ap: the
 *  port's text log, which core_log() calls for every line. */
void core_log_vprint(uint8_t level, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif /* CORE_PORT_H */
