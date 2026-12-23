// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* fw_trial — a new core is on trial until it proves itself, and a core that
 * cannot puts the previous one back.
 *
 * When a node commits a new core, the core it is replacing becomes the
 * previous one and the new one goes on trial. The trial ends one of three
 * ways:
 *
 *   confirmed     the new core heard the radio chip on the coprocessor link and the
 *                 gateway acknowledged its registration (fw_trial_confirm),
 *                 so it can be updated again over the mesh;
 *   reinstalled   it did not, within FW_TRIAL_MAX_BOOTS boots or
 *                 FW_TRIAL_WINDOW_MS of one boot: the node fetched the
 *                 previous core from the gateway and installed it, and reports
 *                 FW_OTA_ERR_REVERTED, refusing the reverted version while the
 *                 goal still names it;
 *   awaiting      FW_TRIAL_FETCH_FAILS fetches failed or were cut short: the
 *                 node stays on the new core, counts no more boots, keeps
 *                 fetching on a capped backoff (a gateway outage that clears
 *                 still recovers it) and reports FW_OTA_ERR_REVERT_PENDING.
 *                 So does a node whose bootloader refused the previous core
 *                 FW_TRIAL_MAX_INSTALLS times, but it has given up: it drops
 *                 that image and neither fetches nor installs again.
 *
 * Fetching needs IP, so this recovers a core that reaches the network but not
 * the coprocessor link or the gateway; one that never joins the mesh still needs a
 * cable.
 *
 * Pure: no NVM, no clock, no network. The port keeps the record in NVM, reads
 * the uptime, fetches and installs, each when fw_trial_next() asks (at boot,
 * fw_trial_boot_steps()), and says so; a reset may land between any two of
 * those, which the host test injects at every step (core/tests/test_fw_trial.c).
 */

#ifndef FW_TRIAL_H
#define FW_TRIAL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FW_TRIAL_MAX_BOOTS       3u                     /* boots the new core gets to confirm */
#define FW_TRIAL_WINDOW_MS       (10u * 60u * 1000u)     /* uptime one boot gets to confirm */
#define FW_TRIAL_FETCH_FAILS     3u                     /* fetches without success before awaiting */
#define FW_TRIAL_MAX_INSTALLS    5u                     /* installs of the previous core before giving up */
#define FW_TRIAL_BACKOFF_MS      (30u * 1000u)          /* after a failed fetch, doubling */
#define FW_TRIAL_BACKOFF_MAX_MS  (60u * 60u * 1000u)    /* the backoff's cap */

#define FW_TRIAL_COMMIT_MARK 0x80u  /* from_boots' top bit while reverting: changed by each commit of the previous core */

#define FW_TRIAL_MAGIC 0x31544657u /* "WFT1": the record's layout */

typedef enum {
  FW_TRIAL_NONE = 0,       /* no trial: nothing is kept */
  FW_TRIAL_ON_TRIAL,       /* the new core runs, unconfirmed */
  FW_TRIAL_REVERTING,      /* fetching the previous core to install it */
  FW_TRIAL_AWAITING,       /* the fetch keeps failing: on the new core, still fetching */
  FW_TRIAL_REVERTED,       /* the previous core runs again; the new version is refused */
  FW_TRIAL_STATE_COUNT,
} fw_trial_state_t;

/** What the port keeps in NVM: 16 bytes. */
typedef struct {
  uint32_t magic;
  uint8_t state;        /* fw_trial_state_t */
  uint8_t boots;        /* boots of the new core on trial */
  uint8_t fetch_fails;  /* fetches started since the last success, counted before each starts */
  uint8_t from_boots;   /* ON_TRIAL, committed by a core itself on trial: that core's boots (all of
                           them for one that was reverting or awaiting), until the new core first
                           runs. REVERTING and AWAITING: installs of the previous core, counted
                           as the node reboots into each, one more than FW_TRIAL_MAX_INSTALLS once the node
                           has given up, beside FW_TRIAL_COMMIT_MARK. 0 otherwise, and in records that predate either use */
  float new_version;    /* the core on trial (or reverted) */
  float prev_version;   /* the core it replaced, the one reinstalled */
} fw_trial_record_t;

/** What the port is asked to do next. */
typedef enum {
  FW_TRIAL_DO_NOTHING,
  FW_TRIAL_DO_SAVE,     /* write the record (erase it in state NONE), then fw_trial_saved() */
  FW_TRIAL_DO_FETCH,    /* fetch prev_version into the slot, then fw_trial_fetched() */
  FW_TRIAL_DO_INSTALL,  /* install the previous core now held in the slot: commit, reboot */
  FW_TRIAL_DO_DROP_STAGED,  /* a take-back's drop that failed at boot: run fw_trial_boot_steps()
                               again */
} fw_trial_do_t;

typedef struct {
  fw_trial_record_t rec;
  bool dirty;            /* rec differs from what NVM holds */
  bool fetching;         /* a fetch is running */
  bool fetch_counted;    /* the next fetch's attempt is counted; it starts once saved */
  uint32_t next_fetch_ms;  /* uptime before which no fetch starts */
  uint32_t fetches;      /* fetches started this boot */
  bool committed;        /* this boot has committed a core: the trial waits for the reboot */
  bool installing;       /* ... and it is the revert's own install (fw_trial_rebooting()) */
  bool drop_staged;      /* this boot took its own trial back, or gave its revert up, and the image of
                            the commit that never installed is still staged: the port drops it before
                            the boot saves or arms it, or, while that fails, when the tick asks again */
  float drop_version;    /* that commit's core: the port drops a staged record of it and no other */
} fw_trial_t;

/**
 * At boot, before anything that could fail: @p saved is the record NVM holds,
 * or NULL; @p running the core's own version. Counts the boot of a core on
 * trial, and starts the revert once it has had its boots; gives the revert up
 * once its installs are spent, for the bootloader refuses them. The port then runs
 * fw_trial_boot_steps().
 */
void fw_trial_boot(fw_trial_t *t, const fw_trial_record_t *saved, float running);

/** A step the port does for the trial: true once done, false to stop (it failed). */
typedef bool (*fw_trial_step_fn)(void *ctx);

/** The port's steps, by name, so that one cannot take the other's place unseen. */
typedef struct {
  fw_trial_step_fn drop_staged;  /* delete the slot's staged record of drop_version, if it is still
                                    the one the take-back found; true once nothing of it is left to
                                    drop, false while a read or the delete fails */
  fw_trial_step_fn save;         /* write the record and call fw_trial_saved() */
} fw_trial_steps_t;

/**
 * The boot's steps, in their one order, before the boot's restore can arm a
 * staged image: @p steps->drop_staged deletes the slot's staged record of the
 * commit a take-back cut short, or of the revert given up, then @p steps->save writes the record. Were the
 * save first, a reset after it would leave a record that no longer takes the
 * trial back, with that image still staged. A reset after the drop takes the
 * trial back again and finds nothing staged. A drop that fails stops the
 * steps: the record is not saved, and fw_trial_next() asks for the drop again
 * (FW_TRIAL_DO_DROP_STAGED), which the port answers with this same function.
 */
void fw_trial_boot_steps(fw_trial_t *t, const fw_trial_steps_t *steps, void *ctx);

/**
 * The node is about to reboot into @p version, replacing @p running. Puts the
 * new core on trial; the port saves the record before the reboot. A core on
 * trial, reverting or awaiting keeps the last good core as the previous; the
 * revert's own install keeps the record but for its mark, so that the save is a
 * real write; a core on trial, reverting or awaiting that commits itself keeps
 * all of it. A drop still owed is given up: what
 * the slot holds now is the image being committed. Until the reboot, the trial does
 * nothing but finish writing its record: the core still running is the one being replaced, so neither its
 * registration nor its uptime says anything about the core the record names.
 */
void fw_trial_commit(fw_trial_t *t, float version, float running);

/**
 * The next thing the node does is reboot into the bootloader's install of the
 * committed core. Counts the revert's own; the port saves the record if it
 * changed, and reboots whether or not that writes. Counted here and not at the
 * commit, so a reset in the wait between the two uses up no install.
 */
void fw_trial_rebooting(fw_trial_t *t);

/** The coprocessor link answered and the gateway acknowledged registration: the core is good.
 *  A take-back's drop still owed is given up, so the cleared record is saved next. */
void fw_trial_confirm(fw_trial_t *t);

/**
 * The next thing to do, at uptime @p now_ms. @p can_fetch: the node knows a
 * gateway to fetch from and no other download holds the slot. @p prev_armed:
 * the slot holds the previous core, checked and armed.
 */
fw_trial_do_t fw_trial_next(fw_trial_t *t, uint32_t now_ms, bool can_fetch, bool prev_armed);

/** The record asked for by FW_TRIAL_DO_SAVE is in NVM. */
void fw_trial_saved(fw_trial_t *t);

/** The fetch asked for by FW_TRIAL_DO_FETCH ended, at uptime @p now_ms. */
void fw_trial_fetched(fw_trial_t *t, bool ok, uint32_t now_ms);

/**
 * A goal the node holds: true when the trial owns the core's own update
 * state for it (reverting, awaiting, or the goal still names the reverted version), so
 * no goal is acted on. A REVERTED record whose goal names another version is
 * dropped (FW_TRIAL_DO_SAVE follows).
 */
bool fw_trial_owns_goal(fw_trial_t *t, float goal);

/**
 * True when @p armed, the image the slot holds armed, is the trial's own: the
 * previous core a revert fetched, held for its install while reverting or
 * awaiting, until it gives up. The OTA manager's goal does not disarm it, whatever version the
 * goal names (often still the core that failed). It matches by version only:
 * an image of the previous core's version armed by other means is kept too.
 */
bool fw_trial_keeps_armed(const fw_trial_t *t, float armed);

/** True when the node stopped putting the previous core back: its bootloader refused every install. */
bool fw_trial_gave_up(const fw_trial_t *t);

/** What the node reports: 0, or the fw_ota_err_t value's meaning by state. */
typedef enum {
  FW_TRIAL_REPORT_NONE,
  FW_TRIAL_REPORT_REVERTED,        /* FW_OTA_ERR_REVERTED */
  FW_TRIAL_REPORT_REVERT_PENDING,  /* FW_OTA_ERR_REVERT_PENDING */
} fw_trial_report_t;

fw_trial_report_t fw_trial_report(const fw_trial_t *t);

/** The wait after a failed fetch, the @p fails-th since the last success. */
uint32_t fw_trial_backoff_ms(uint8_t fails);

const char *fw_trial_state_name(fw_trial_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* FW_TRIAL_H */
