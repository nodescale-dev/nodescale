// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Safe outputs and keepalives (safe_out.h; TheoryOfOps.md 5.12).
//
// The state is shared between the VM task (nodescale.safe), AppMain (the
// supervisor, the reset paths, the CLI) and the tick interrupt (TIMER2, at the
// interrupt manager's default priority). Task code changes it inside
// CORE_ATOMIC sections, which mask the tick and the kernel's switches but not
// the radio's interrupts above them; the tick changes it in its handler. A
// frame is sent inside one of those: an SPI frame is tens of microseconds, an
// I2C one under a millisecond at 100 kHz and bounded at 3 ms.

#include "safe_out.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "py/mphal.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "cmsis_os2.h"
#include "em_cmu.h"
#include "em_core.h"
#include "em_gpio.h"
#include "em_timer.h"
#include "machine_port.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "reset.h"

#define TICK_TIMER        TIMER2
#define TICK_CLOCK        cmuClock_TIMER2
#define TICK_IRQn         TIMER2_IRQn
#define TICK_US           1000u
#define PWM_TIMER         TIMER3
#define PWM_TIMER_NO      3
#define PWM_CLOCK         cmuClock_TIMER3
#define PWM_CHANNELS      3
#define FRAME_TRIES       3        // a frame a device refuses is sent this many times
#define PARK_WAIT_MS      200      // how long a reset waits for the safe state's frames
#define LOG_PERIOD_MS     1000
#define NV_VERSION        1

#define MS_TO_US(ms)      ((uint32_t)(ms) * 1000u)
#define DUE(now, t)       ((int32_t)((now) - (t)) >= 0)

typedef struct {
  bool used;
  safe_decl_t d;
  int8_t cc;                  // TIMER3 channel, -1 for a level output
  safe_state_t state;
  uint16_t duty;
  uint32_t end_us;            // the lease's, the pulse's
  uint16_t ramp_from, ramp_to;
  uint32_t ramp_start_us, ramp_over_us, next_step_us;
  uint8_t pending;            // frames still to send, a bit each
  uint8_t tries;
  uint32_t pending_since_us;
  uint32_t expired, frames_sent, frames_failed;
} out_t;

typedef struct {
  bool used;
  bool active;                // renewed within the lease
  int8_t pin;
  uint8_t nframes, next_frame;
  safe_frame_t frames[SAFE_FRAMES_MAX];
  uint32_t period_us, lease_us, next_us, renewed_us;
  uint32_t sent, late, missed;
  uint8_t reply_len;
  uint8_t reply[SAFE_FRAME_LEN];
} ka_t;

typedef struct {
  uint8_t version;
  uint8_t count;
  uint16_t settle_ms;
  safe_decl_t out[SAFE_OUT_MAX];
} safe_nv_t;

static out_t s_out[SAFE_OUT_MAX];
static ka_t s_ka[SAFE_KEEPALIVE_MAX];
static uint16_t s_settle_ms;
static uint32_t s_app_cs;           // the application's chip selects, by pin index
static bool s_tick_init, s_tick_running;
static uint32_t s_pwm_freq;         // 0: TIMER3 is not set up
static uint32_t s_pwm_top;
static uint32_t s_logged_expired[SAFE_OUT_MAX];
static uint32_t s_logged_failed[SAFE_OUT_MAX];
static bool s_logged_ka_off[SAFE_KEEPALIVE_MAX];
// A reset is under way (safe_out_park()): nothing may be energised or kicked
// again, though the VM runs on through the frames' wait and the settle time.
static volatile bool s_parked;

static uint32_t now_us(void)
{
  return mp_hal_ticks_us();
}

static mp_hal_pin_obj_t pin_of(unsigned int index)
{
  return machine_pin_by_index(index);
}

// "PC05": from the port and pin, since AppMain must not read the VM's qstrs.
static const char *pin_name(unsigned int index, char buf[6])
{
  mp_hal_pin_obj_t p = pin_of(index);
  (void)snprintf(buf, 6, "P%c%02u", 'A' + p->port, p->pin);
  return buf;
}

// ---------------------------------------------------------------- the tick

static void tick_setup(void)
{
  if (s_tick_init) {
    return;
  }
  CMU_ClockEnable(TICK_CLOCK, true);
  uint32_t div = (CMU_ClockFreqGet(TICK_CLOCK) + 500000u) / 1000000u;   // 1 MHz, as ticks_us
  div = div == 0 ? 1 : div > 1024 ? 1024 : div;
  TIMER_Init_TypeDef init = TIMER_INIT_DEFAULT;
  init.enable = false;
  init.prescale = (TIMER_Prescale_TypeDef)(div - 1);
  TIMER_Init(TICK_TIMER, &init);
  TIMER_TopSet(TICK_TIMER, TICK_US - 1u);   // after TIMER_Init, which sets EN
  TIMER_IntClear(TICK_TIMER, _TIMER_IF_MASK);
  TIMER_IntEnable(TICK_TIMER, TIMER_IEN_OF);
  NVIC_ClearPendingIRQ(TICK_IRQn);
  NVIC_EnableIRQ(TICK_IRQn);
  s_tick_init = true;
}

// Inside a CORE_ATOMIC section, or the tick's handler.
static void tick_start(void)
{
  tick_setup();
  if (!s_tick_running) {
    TICK_TIMER->CNT = 0;
    TICK_TIMER->CMD = TIMER_CMD_START;
    s_tick_running = true;
  }
}

static void tick_stop(void)
{
  TICK_TIMER->CMD = TIMER_CMD_STOP;
  s_tick_running = false;
}

// ------------------------------------------------------------------- PWM

static int pwm_setup(uint32_t freq)
{
  if (s_pwm_freq == freq) {
    return 0;
  }
  if (s_pwm_freq != 0) {
    return -EINVAL;   // one frequency for every PWM output
  }
  CMU_ClockEnable(PWM_CLOCK, true);
  uint32_t clk = CMU_ClockFreqGet(PWM_CLOCK);
  // TOP at most 0xFFFE, so full on (TOP + 1) still fits the 16-bit compare.
  uint32_t presc = (uint32_t)(((uint64_t)clk + (uint64_t)freq * 65535u - 1u) / ((uint64_t)freq * 65535u));
  presc = presc == 0 ? 1 : presc;
  if (presc > 1024 || clk / presc / freq < 2) {
    return -EINVAL;
  }
  TIMER_Init_TypeDef init = TIMER_INIT_DEFAULT;
  init.prescale = (TIMER_Prescale_TypeDef)(presc - 1);
  TIMER_Init(PWM_TIMER, &init);
  s_pwm_top = clk / presc / freq - 1u;
  TIMER_TopSet(PWM_TIMER, s_pwm_top);
  // Every channel now, none routed yet: TIMER_InitCC stops the counter to
  // write a channel's configuration, which would glitch an energised sibling.
  // So no channel is inverted: a safe-high output's duty is inverted instead
  // (pwm_compare_for()).
  TIMER_InitCC_TypeDef cc = TIMER_INITCC_DEFAULT;
  cc.mode = timerCCModePWM;
  for (unsigned int ch = 0; ch < PWM_CHANNELS; ch++) {
    TIMER_InitCC(PWM_TIMER, ch, &cc);
    TIMER_CompareSet(PWM_TIMER, ch, 0);
  }
  PWM_TIMER->CMD = TIMER_CMD_START;   // TIMER_InitCC leaves the counter stopped
  s_pwm_freq = freq;
  return 0;
}

static int pwm_free_channel(void)
{
  for (int ch = 0; ch < PWM_CHANNELS; ch++) {
    bool taken = false;
    for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
      taken |= s_out[i].used && s_out[i].cc == ch;
    }
    if (!taken) {
      return ch;
    }
  }
  return -1;
}

static void pwm_channel_route(const out_t *o)
{
  mp_hal_pin_obj_t p = pin_of(o->d.pin);
  volatile uint32_t *route = &GPIO->TIMERROUTE[PWM_TIMER_NO].CC0ROUTE + o->cc;
  *route = ((uint32_t)p->port << _GPIO_TIMER_CC0ROUTE_PORT_SHIFT) | ((uint32_t)p->pin << _GPIO_TIMER_CC0ROUTE_PIN_SHIFT);
}

// The compare for a high time of @p high (0 to 65535 of the period).
static uint32_t pwm_compare(uint16_t high)
{
  if (high == 0xFFFFu) {
    return s_pwm_top + 1u;   // past TOP: never cleared, high throughout
  }
  return (uint32_t)(((uint64_t)(s_pwm_top + 1u) * high + 32768u) >> 16);
}

// Energised is the duty spent away from the safe level: high for a safe-low
// output, low for a safe-high one.
static uint32_t pwm_compare_for(const out_t *o)
{
  return pwm_compare(o->d.safe ? (uint16_t)(0xFFFFu - o->duty) : o->duty);
}

// ---------------------------------------------------------------- outputs

// The pin as the state says: the safe level by GPIO, or energised (the level
// away from it, or the PWM routed to it).
static void out_apply(out_t *o)
{
  mp_hal_pin_obj_t p = pin_of(o->d.pin);
  if (o->state == SAFE_STATE_SAFE || o->duty == 0) {
    if (o->cc >= 0) {
      GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN &= ~(1u << o->cc);
    }
    if (o->d.safe) {
      GPIO_PinOutSet((GPIO_Port_TypeDef)p->port, p->pin);
    } else {
      GPIO_PinOutClear((GPIO_Port_TypeDef)p->port, p->pin);
    }
    return;
  }
  if (o->cc < 0) {
    if (o->d.safe) {
      GPIO_PinOutClear((GPIO_Port_TypeDef)p->port, p->pin);
    } else {
      GPIO_PinOutSet((GPIO_Port_TypeDef)p->port, p->pin);
    }
    return;
  }
  uint32_t bit = 1u << o->cc;
  if (GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN & bit) {
    TIMER_CompareBufSet(PWM_TIMER, (unsigned int)o->cc, pwm_compare_for(o));   // at the next period
  } else {
    TIMER_CompareSet(PWM_TIMER, (unsigned int)o->cc, pwm_compare_for(o));
    TIMER_CompareBufSet(PWM_TIMER, (unsigned int)o->cc, pwm_compare_for(o));
    GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN |= bit;
  }
}

static void go_safe(out_t *o, uint32_t now)
{
  o->state = SAFE_STATE_SAFE;
  o->duty = 0;
  out_apply(o);
  if (o->d.nframes != 0) {
    o->pending = (uint8_t)((1u << o->d.nframes) - 1u);
    o->tries = 0;
    o->pending_since_us = now;
    tick_start();
  }
}

// Every chip select the core knows of is high (or not driven, so pulled up):
// no device on the bus is mid-transaction with the application.
static uint32_t known_cs(void)
{
  uint32_t mask = s_app_cs;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    for (unsigned int f = 0; s_out[i].used && f < s_out[i].d.nframes; f++) {
      if (s_out[i].d.frames[f].bus == SAFE_BUS_SPI) {
        mask |= 1u << s_out[i].d.frames[f].dev;
      }
    }
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    for (unsigned int f = 0; s_ka[k].used && f < s_ka[k].nframes; f++) {
      mask |= 1u << s_ka[k].frames[f].dev;
    }
  }
  return mask;
}

static bool cs_driven_low(mp_hal_pin_obj_t p)
{
  GPIO_Mode_TypeDef mode = GPIO_PinModeGet((GPIO_Port_TypeDef)p->port, p->pin);
  return (mode == gpioModePushPull || mode == gpioModeWiredAnd || mode == gpioModeWiredAndPullUp)
         && GPIO_PinOutGet((GPIO_Port_TypeDef)p->port, p->pin) == 0;
}

static bool cs_idle(bool force)
{
  bool idle = true;
  uint32_t mask = known_cs();
  while (mask != 0) {
    unsigned int i = (unsigned int)__builtin_ctz(mask);
    mask &= mask - 1u;
    mp_hal_pin_obj_t p = pin_of(i);
    if (p != NULL && cs_driven_low(p)) {
      if (!force) {
        return false;
      }
      GPIO_PinOutSet((GPIO_Port_TypeDef)p->port, p->pin);   // end the application's transaction
      idle = false;
    }
  }
  return idle || force;
}

// 0 sent, -EBUSY the bus is not free, -EIO the device refused it or the bus
// lost it. @p force raises a chip select still held low after SAFE_FORCE_MS.
static int send_frame(const safe_frame_t *f, uint8_t *rx, bool force)
{
  if (f->bus == SAFE_BUS_SPI) {
    if (machine_spi_vm_busy() || !cs_idle(force)) {
      return -EBUSY;
    }
    machine_spi_core_xfer(pin_of(f->dev), f->rate, f->mode, f->data, rx, f->len);
    return 0;
  }
  if (f->bus == SAFE_BUS_I2C) {
    if (machine_i2c_vm_busy()) {
      return -EBUSY;
    }
    return machine_i2c_core_write(f->rate, f->dev, f->data, f->len) == 0 ? 0 : -EIO;
  }
  return 0;
}

static void send_pending(out_t *o, uint32_t now)
{
  bool force = now - o->pending_since_us >= MS_TO_US(SAFE_FORCE_MS);
  for (unsigned int f = 0; f < o->d.nframes; f++) {
    if (!(o->pending & (1u << f))) {
      continue;
    }
    int r = send_frame(&o->d.frames[f], NULL, force);
    if (r == -EBUSY) {
      return;   // in order: the next tick
    }
    if (r == 0) {
      o->frames_sent++;
    } else if (++o->tries < FRAME_TRIES) {
      return;
    } else {
      o->frames_failed++;
    }
    o->tries = 0;
    o->pending &= (uint8_t)~(1u << f);
  }
}

// One output's tick; whether it still needs the tick.
static bool out_tick(out_t *o, uint32_t now)
{
  if (!o->used) {
    return false;
  }
  if (o->state == SAFE_STATE_RAMP && DUE(now, o->next_step_us)) {
    uint32_t elapsed = now - o->ramp_start_us;
    int32_t span = (int32_t)o->ramp_to - (int32_t)o->ramp_from;
    o->duty = elapsed >= o->ramp_over_us
              ? o->ramp_to
              : (uint16_t)((int32_t)o->ramp_from + (int32_t)(((int64_t)span * elapsed) / o->ramp_over_us));
    o->next_step_us += MS_TO_US(SAFE_RAMP_STEP_MS);
    if (o->duty == o->ramp_to) {
      if (o->ramp_to == 0) {
        go_safe(o, now);
      } else {
        o->state = SAFE_STATE_ON;   // there, for what is left of the lease
        out_apply(o);
      }
    } else {
      out_apply(o);
    }
  }
  if (o->state != SAFE_STATE_SAFE && DUE(now, o->end_us)) {
    if (o->state != SAFE_STATE_PULSE) {
      o->expired++;
    }
    go_safe(o, now);
  }
  if (o->pending != 0) {
    send_pending(o, now);
  }
  return o->state != SAFE_STATE_SAFE || o->pending != 0;
}

// ------------------------------------------------------------- keepalives

static bool ka_tick(ka_t *k, uint32_t now)
{
  if (!k->used) {
    return false;
  }
  if (k->active && now - k->renewed_us > k->lease_us) {
    k->active = false;   // not renewed: the device it feeds will drop to its own safe state
  }
  if (!k->active) {
    return false;
  }
  if (!DUE(now, k->next_us)) {
    return true;
  }
  if (k->pin >= 0) {
    mp_hal_pin_obj_t p = pin_of((unsigned int)k->pin);
    GPIO_PinOutToggle((GPIO_Port_TypeDef)p->port, p->pin);
  } else {
    uint8_t rx[SAFE_FRAME_LEN];
    const safe_frame_t *f = &k->frames[k->next_frame];
    if (send_frame(f, rx, false) != 0) {
      return true;   // the bus is busy: the next tick, and it is late
    }
    memcpy(k->reply, rx, f->len);
    k->reply_len = f->len;
    k->next_frame = (uint8_t)((k->next_frame + 1u) % k->nframes);
  }
  k->sent++;
  if (now - k->next_us >= 2u * TICK_US) {   // a tick or more behind its time, not the tick's phase
    k->late++;
  }
  k->next_us += k->period_us;
  if (DUE(now, k->next_us)) {   // a whole period, or more, went by without a kick
    k->missed += (now - k->next_us) / k->period_us + 1u;
    k->next_us = now + k->period_us;
  }
  return true;
}

void TIMER2_IRQHandler(void)
{
  TIMER_IntClear(TICK_TIMER, TIMER_IF_OF);
  uint32_t now = now_us();
  bool needed = false;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    needed |= out_tick(&s_out[i], now);
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    needed |= ka_tick(&s_ka[k], now);
  }
  if (!needed) {
    tick_stop();
  }
}

// --------------------------------------------------------------------- NV

static void nv_save(void)
{
  safe_nv_t rec;
  memset(&rec, 0, sizeof rec);
  rec.version = NV_VERSION;
  rec.settle_ms = s_settle_ms;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used) {
      rec.out[rec.count++] = s_out[i].d;
    }
  }
  Ecode_t ec = rec.count == 0 && rec.settle_ms == 0
               ? nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_SAFE_OUT)
               : nvm3_writeData(nvm3_defaultHandle, NV_KEY_SAFE_OUT, &rec, sizeof rec);
  if (ec != ECODE_NVM3_OK && ec != ECODE_NVM3_ERR_KEY_NOT_FOUND) {
    app_log_warning("safe: the declarations were not kept in NV (0x%lx)\n", (unsigned long)ec);
  }
}

// The application pins each bus's controller drives (bits by index in MACHINE_PINS).
#define SPI_PINS   MACHINE_SPI_PINS   // the board's (machine_board.h)
#define I2C_PINS   MACHINE_I2C_PINS

// The pins other outputs and keepalives drive: their own and their frames'
// chip selects. @p skip_pin is the declaration's own (being replaced).
static uint32_t others_pins(unsigned int skip_pin)
{
  uint32_t mask = 0;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (!s_out[i].used || s_out[i].d.pin == skip_pin) {
      continue;
    }
    mask |= 1u << s_out[i].d.pin;
    for (unsigned int f = 0; f < s_out[i].d.nframes; f++) {
      if (s_out[i].d.frames[f].bus == SAFE_BUS_SPI) {
        mask |= 1u << s_out[i].d.frames[f].dev;
      }
    }
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    if (s_ka[k].used) {
      mask |= s_ka[k].pin >= 0 ? 1u << s_ka[k].pin : 0u;
      for (unsigned int f = 0; f < s_ka[k].nframes; f++) {
        mask |= 1u << s_ka[k].frames[f].dev;
      }
    }
  }
  return mask;
}

// A declaration the core can keep without fighting itself: no output on a pin
// its frames' bus drives, no chip select on another output's pin or the reverse.
static bool decl_valid(const safe_decl_t *d)
{
  if (pin_of(d->pin) == NULL || d->safe > 1 || d->nframes > SAFE_FRAMES_MAX) {
    return false;
  }
  uint32_t others = others_pins(d->pin);
  uint32_t self = 1u << d->pin;
  if (others & self) {
    return false;   // another output's chip select, or a keepalive's pin
  }
  for (unsigned int f = 0; f < d->nframes; f++) {
    const safe_frame_t *fr = &d->frames[f];
    if (fr->len == 0 || fr->len > SAFE_FRAME_LEN || fr->rate == 0 || fr->mode > 3
        || (fr->bus == SAFE_BUS_SPI && (pin_of(fr->dev) == NULL || fr->dev == d->pin || (SPI_PINS & self)
                                        || (SPI_PINS & (1u << fr->dev)) || (others & (1u << fr->dev) & ~known_cs())))
        || (fr->bus == SAFE_BUS_I2C && (fr->dev > 0x7F || (I2C_PINS & self)))
        || (fr->bus != SAFE_BUS_SPI && fr->bus != SAFE_BUS_I2C)) {
      return false;
    }
  }
  return true;
}

// Take @p d into slot @p o: the pin driven to its safe level, the PWM channel
// set up. Inside a CORE_ATOMIC section (or at boot).
static int out_take(out_t *o, const safe_decl_t *d)
{
  int8_t cc = -1;
  if (d->freq != 0) {
    int r = pwm_setup(d->freq);
    if (r != 0) {
      return r;
    }
    int ch = o->used && o->cc >= 0 ? o->cc : pwm_free_channel();
    if (ch < 0) {
      return -ENOSPC;
    }
    cc = (int8_t)ch;
  }
  if (o->used && o->cc >= 0 && cc < 0) {
    GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN &= ~(1u << o->cc);
  }
  o->d = *d;
  o->cc = cc;
  o->used = true;
  o->state = SAFE_STATE_SAFE;
  o->duty = 0;
  mp_hal_pin_obj_t p = pin_of(d->pin);
  CMU_ClockEnable(cmuClock_GPIO, true);
  GPIO_PinModeSet((GPIO_Port_TypeDef)p->port, p->pin, gpioModePushPull, d->safe);
  if (cc >= 0) {
    pwm_channel_route(o);
  }
  out_apply(o);
  return 0;
}

// At boot, before the tasks: the declarations from NV, each pin at its safe
// level and its frames sent, whatever the last boot left the devices doing.
void safe_out_boot(void)
{
  mp_hal_port_init();   // the 1 MHz timer the core's I2C write is bounded on
  safe_nv_t rec;
  uint32_t type;
  size_t len;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_SAFE_OUT, &type, &len) != ECODE_NVM3_OK || len != sizeof rec
      || nvm3_readData(nvm3_defaultHandle, NV_KEY_SAFE_OUT, &rec, sizeof rec) != ECODE_NVM3_OK
      || rec.version != NV_VERSION || rec.count > SAFE_OUT_MAX) {
    return;
  }
  s_settle_ms = rec.settle_ms > SAFE_SETTLE_MAX_MS ? SAFE_SETTLE_MAX_MS : rec.settle_ms;
  for (unsigned int i = 0; i < rec.count; i++) {
    if (decl_valid(&rec.out[i]) && out_take(&s_out[i], &rec.out[i]) == 0) {
      go_safe(&s_out[i], now_us());   // the frames from the tick, retried as any are
    }
  }
}

// ------------------------------------------------------------- the API

bool safe_out_holds(unsigned int index)
{
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used && s_out[i].d.pin == index) {
      return true;
    }
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    if (s_ka[k].used && s_ka[k].pin == (int8_t)index) {
      return true;
    }
  }
  return false;
}

static bool handle_ok(int h)
{
  return h >= 0 && h < SAFE_OUT_MAX && s_out[h].used;
}

int safe_out_declare(const safe_decl_t *d_in)
{
  safe_decl_t d = *d_in;
  d.pad = 0;
  for (unsigned int f = d.nframes; f < SAFE_FRAMES_MAX; f++) {
    memset(&d.frames[f], 0, sizeof d.frames[f]);
  }
  if (!decl_valid(&d)) {
    return -EINVAL;
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    if (s_ka[k].used && s_ka[k].pin == (int8_t)d.pin) {
      return -EINVAL;
    }
  }
  int slot = -1;
  for (int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used && s_out[i].d.pin == d.pin) {
      slot = i;
      break;
    }
    if (slot < 0 && !s_out[i].used) {
      slot = i;
    }
  }
  if (slot < 0) {
    return -ENOSPC;
  }
  out_t *o = &s_out[slot];
  bool same = o->used && memcmp(&o->d, &d, sizeof d) == 0;
  int r = 0;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (!same) {
    if (o->used && o->d.freq != 0 && d.freq != 0 && o->d.freq != d.freq) {
      // the one PWM output changing frequency: only when it is the only one
      unsigned int pwm = 0;
      for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
        pwm += s_out[i].used && s_out[i].d.freq != 0;
      }
      if (pwm == 1) {
        s_pwm_freq = 0;
      }
    }
    r = out_take(o, &d);
  }
  if (r == 0) {
    go_safe(o, now_us());
  }
  CORE_EXIT_ATOMIC();
  if (r != 0) {
    return r;
  }
  if (!same) {
    nv_save();
  }
  return slot;
}

const safe_decl_t *safe_out_decl(int h)
{
  return handle_ok(h) ? &s_out[h].d : NULL;
}

// Inside a CORE_ATOMIC section, the output already safe and its frames sent
// (forget_wait()).
static void out_drop(out_t *o)
{
  o->state = SAFE_STATE_SAFE;
  o->duty = 0;
  out_apply(o);
  o->pending = 0;
  if (o->cc >= 0) {
    GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN &= ~(1u << o->cc);
  }
  mp_hal_pin_obj_t p = pin_of(o->d.pin);
  GPIO_PinModeSet((GPIO_Port_TypeDef)p->port, p->pin, gpioModeDisabled, 0);
  o->used = false;
  o->cc = -1;
}

static void pwm_release_if_unused(void)
{
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used && s_out[i].d.freq != 0) {
      return;
    }
  }
  if (s_pwm_freq != 0) {
    TIMER_Reset(PWM_TIMER);
    CMU_ClockEnable(PWM_CLOCK, false);
    s_pwm_freq = 0;
  }
}

// Make the outputs in @p mask (slot bits) safe and wait, up to PARK_WAIT_MS,
// for their frames to go: forgetting one must not leave its expander as the
// application left it. Not inside a CORE_ATOMIC section: the tick sends them.
static void forget_wait(uint32_t mask)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  uint32_t now = now_us();
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (mask & (1u << i)) {
      go_safe(&s_out[i], now);
    }
  }
  CORE_EXIT_ATOMIC();
  bool pending = true;
  for (uint32_t waited = 0; pending && waited < PARK_WAIT_MS; waited += 2) {
    osDelay(2);
    pending = false;
    for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
      pending |= (mask & (1u << i)) && s_out[i].pending != 0;
    }
  }
}

static void forget_slots(uint32_t mask)
{
  if (mask == 0) {
    return;
  }
  forget_wait(mask);
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if ((mask & (1u << i)) && s_out[i].used) {
      out_drop(&s_out[i]);
    }
  }
  pwm_release_if_unused();
  CORE_EXIT_ATOMIC();
  nv_save();
}

void safe_out_forget(unsigned int index)
{
  uint32_t mask = 0;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used && s_out[i].d.pin == index) {
      mask |= 1u << i;
    }
  }
  forget_slots(mask);
}

void safe_out_forget_all(void)
{
  uint32_t mask = 0;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used) {
      mask |= 1u << i;
    }
  }
  s_settle_ms = 0;
  forget_slots(mask);
  if (mask == 0) {
    nv_save();
  }
}

// Energising cancels a safe-state frame still waiting: the application is
// driving again, and has set up whatever the frame would have undone.
static void energise(out_t *o, safe_state_t state, uint16_t duty, uint32_t end_us)
{
  o->pending = 0;
  o->state = state;
  o->duty = o->cc < 0 && duty != 0 ? 0xFFFFu : duty;
  o->end_us = end_us;
  out_apply(o);
  tick_start();
}

int safe_out_drive(int h, uint16_t duty, uint32_t lease_ms)
{
  if (duty != 0 && (lease_ms == 0 || lease_ms > SAFE_LEASE_MAX_MS)) {
    return -EINVAL;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (!handle_ok(h) || (duty != 0 && s_parked)) {
    CORE_EXIT_ATOMIC();
    return s_parked ? -EBUSY : -EINVAL;
  }
  uint32_t now = now_us();
  if (duty == 0) {
    if (s_out[h].state != SAFE_STATE_SAFE) {
      go_safe(&s_out[h], now);
    }
  } else {
    energise(&s_out[h], SAFE_STATE_ON, duty, now + MS_TO_US(lease_ms));
  }
  CORE_EXIT_ATOMIC();
  return 0;
}

int safe_out_pulse(int h, uint16_t duty, uint32_t ms)
{
  if (duty == 0 || ms == 0 || ms > SAFE_LEASE_MAX_MS) {
    return -EINVAL;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (!handle_ok(h) || s_parked) {
    CORE_EXIT_ATOMIC();
    return s_parked ? -EBUSY : -EINVAL;
  }
  energise(&s_out[h], SAFE_STATE_PULSE, duty, now_us() + MS_TO_US(ms));
  CORE_EXIT_ATOMIC();
  return 0;
}

int safe_out_ramp(int h, uint16_t to, uint32_t over_ms, uint32_t lease_ms)
{
  if (over_ms == 0 || lease_ms < over_ms || lease_ms > SAFE_LEASE_MAX_MS) {
    return -EINVAL;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (!handle_ok(h) || s_out[h].cc < 0 || s_parked) {
    CORE_EXIT_ATOMIC();
    return s_parked ? -EBUSY : -EINVAL;
  }
  out_t *o = &s_out[h];
  uint32_t now = now_us();
  uint16_t from = o->state == SAFE_STATE_SAFE ? 0 : o->duty;
  o->ramp_from = from;
  o->ramp_to = to;
  o->ramp_start_us = now;
  o->ramp_over_us = MS_TO_US(over_ms);
  o->next_step_us = now;   // the first step at the next tick
  if (from == 0 && to == 0) {
    go_safe(o, now);
  } else {
    o->pending = 0;
    o->state = SAFE_STATE_RAMP;
    o->end_us = now + MS_TO_US(lease_ms);
    tick_start();
  }
  CORE_EXIT_ATOMIC();
  return 0;
}

void safe_out_make_safe(int h)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (handle_ok(h) && s_out[h].state != SAFE_STATE_SAFE) {
    go_safe(&s_out[h], now_us());
  }
  CORE_EXIT_ATOMIC();
}

void safe_out_status(int h, safe_status_t *out)
{
  memset(out, 0, sizeof *out);
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (!handle_ok(h)) {
    CORE_EXIT_ATOMIC();
    return;
  }
  const out_t *o = &s_out[h];
  uint32_t now = now_us();
  out->state = o->state;
  out->duty = o->duty;
  if (o->state != SAFE_STATE_SAFE) {
    out->left_ms = DUE(now, o->end_us) ? 0 : (o->end_us - now) / 1000u;   // the lease's, or the pulse's
  }
  out->expired = o->expired;
  out->frames_sent = o->frames_sent;
  out->frames_failed = o->frames_failed;
  out->frames_pending = o->pending != 0;
  CORE_EXIT_ATOMIC();
}

static void ka_stop_locked(ka_t *k)
{
  if (k->used && k->pin >= 0) {
    mp_hal_pin_obj_t p = pin_of((unsigned int)k->pin);
    GPIO_PinModeSet((GPIO_Port_TypeDef)p->port, p->pin, gpioModeDisabled, 0);
  }
  k->used = false;
  k->active = false;
}

void safe_out_all_safe(const char *why)
{
  bool any = false;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  uint32_t now = now_us();
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used && s_out[i].state != SAFE_STATE_SAFE) {
      go_safe(&s_out[i], now);
      any = true;
    }
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    ka_stop_locked(&s_ka[k]);
  }
  s_app_cs = 0;
  CORE_EXIT_ATOMIC();
  if (any) {
    app_log_warning("safe: outputs made safe: %s\n", why);
  }
}

void safe_out_park(const char *why)
{
  bool declared = false;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  s_parked = true;   // for good: the reset follows
  uint32_t now = now_us();
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used) {
      go_safe(&s_out[i], now);   // the frames too, whatever state it was in
      declared = true;
    }
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    ka_stop_locked(&s_ka[k]);
  }
  CORE_EXIT_ATOMIC();
  if (!declared) {
    return;
  }
  // The tick sends the frames; the VM may need the CPU to end a transfer.
  bool pending = true;
  for (uint32_t waited = 0; pending && waited < PARK_WAIT_MS; waited += 2) {
    osDelay(2);
    pending = false;
    for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
      pending |= s_out[i].used && s_out[i].pending != 0;
    }
  }
  app_log_warning("safe: outputs parked for %s%s; settling %u ms\n", why,
                  pending ? " (a frame did not go)" : "", (unsigned)s_settle_ms);
  if (s_settle_ms != 0) {
    osDelay(s_settle_ms);
  }
}

// runtime/reset.h: every reset the core makes on purpose parks the outputs.
void reset_prepare(const char *reason)
{
  safe_out_park(reason);
}

void safe_out_fault(void)
{
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (s_out[i].used) {
      s_out[i].state = SAFE_STATE_SAFE;
      s_out[i].duty = 0;
      out_apply(&s_out[i]);
    }
  }
}

void safe_out_set_settle_ms(uint16_t ms)
{
  if (ms > SAFE_SETTLE_MAX_MS) {
    ms = SAFE_SETTLE_MAX_MS;
  }
  if (ms != s_settle_ms) {
    s_settle_ms = ms;
    nv_save();
  }
}

uint16_t safe_out_settle_ms(void)
{
  return s_settle_ms;
}

void safe_out_set_chip_selects(uint32_t mask)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  s_app_cs = mask;
  CORE_EXIT_ATOMIC();
}

// ------------------------------------------------------------ keepalives

static bool ka_frames_valid(const safe_frame_t *frames, unsigned int n)
{
  if (n == 0 || n > SAFE_FRAMES_MAX) {
    return false;
  }
  for (unsigned int f = 0; f < n; f++) {
    if (frames[f].bus != SAFE_BUS_SPI || frames[f].len == 0 || frames[f].len > SAFE_FRAME_LEN
        || pin_of(frames[f].dev) == NULL || frames[f].rate == 0 || frames[f].mode > 3
        || (SPI_PINS & (1u << frames[f].dev)) || safe_out_holds(frames[f].dev)) {
      return false;   // a chip select on the bus's own pins, or on a pin the core drives
    }
  }
  return true;
}

int safe_ka_start(uint32_t period_ms, int pin_index, const safe_frame_t *frames, unsigned int nframes,
                  uint32_t lease_ms)
{
  if (period_ms < SAFE_PERIOD_MIN_MS || period_ms > SAFE_PERIOD_MAX_MS || lease_ms < period_ms
      || lease_ms > SAFE_LEASE_MAX_MS) {
    return -EINVAL;
  }
  if (pin_index >= 0 ? (pin_of((unsigned int)pin_index) == NULL || nframes != 0 || safe_out_holds((unsigned int)pin_index)
                        || (known_cs() & (1u << pin_index)))
                     : !ka_frames_valid(frames, nframes)) {
    return -EINVAL;
  }
  if (s_parked) {
    return -EBUSY;
  }
  int h = -1;
  for (int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    if (!s_ka[k].used) {
      h = k;
      break;
    }
  }
  if (h < 0) {
    return -ENOSPC;
  }
  ka_t *k = &s_ka[h];
  memset(k, 0, sizeof *k);
  k->pin = (int8_t)pin_index;
  k->nframes = (uint8_t)nframes;
  if (nframes != 0) {
    memcpy(k->frames, frames, nframes * sizeof *frames);
  }
  k->period_us = MS_TO_US(period_ms);
  k->lease_us = MS_TO_US(lease_ms);
  if (pin_index >= 0) {
    mp_hal_pin_obj_t p = pin_of((unsigned int)pin_index);
    CMU_ClockEnable(cmuClock_GPIO, true);
    GPIO_PinModeSet((GPIO_Port_TypeDef)p->port, p->pin, gpioModePushPull, 0);
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  uint32_t now = now_us();
  k->renewed_us = now;
  k->next_us = now;   // the first kick at the next tick
  k->active = true;
  k->used = true;
  s_logged_ka_off[h] = false;
  tick_start();
  CORE_EXIT_ATOMIC();
  return h;
}

int safe_ka_set_frames(int h, const safe_frame_t *frames, unsigned int nframes)
{
  if (h < 0 || h >= SAFE_KEEPALIVE_MAX || !s_ka[h].used || s_ka[h].pin >= 0 || !ka_frames_valid(frames, nframes)) {
    return -EINVAL;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  memcpy(s_ka[h].frames, frames, nframes * sizeof *frames);
  if (nframes != s_ka[h].nframes) {
    s_ka[h].nframes = (uint8_t)nframes;
    s_ka[h].next_frame = 0;
  }
  CORE_EXIT_ATOMIC();
  return 0;
}

void safe_ka_renew(int h)
{
  if (h < 0 || h >= SAFE_KEEPALIVE_MAX || !s_ka[h].used) {
    return;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  if (s_parked) {
    CORE_EXIT_ATOMIC();
    return;
  }
  ka_t *k = &s_ka[h];
  uint32_t now = now_us();
  k->renewed_us = now;
  if (!k->active) {
    k->active = true;
    k->next_us = now;
    s_logged_ka_off[h] = false;
    tick_start();
  }
  CORE_EXIT_ATOMIC();
}

void safe_ka_stop(int h)
{
  if (h < 0 || h >= SAFE_KEEPALIVE_MAX) {
    return;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  ka_stop_locked(&s_ka[h]);
  CORE_EXIT_ATOMIC();
}

void safe_ka_status(int h, safe_ka_status_t *out)
{
  memset(out, 0, sizeof *out);
  if (h < 0 || h >= SAFE_KEEPALIVE_MAX || !s_ka[h].used) {
    return;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  const ka_t *k = &s_ka[h];
  out->sent = k->sent;
  out->late = k->late;
  out->missed = k->missed;
  out->active = k->active;
  out->reply_len = k->reply_len;
  memcpy(out->reply, k->reply, k->reply_len);
  CORE_EXIT_ATOMIC();
}

// -------------------------------------------------------- log and CLI

static const char *state_name(safe_state_t s)
{
  switch (s) {
    case SAFE_STATE_ON: return "on";
    case SAFE_STATE_PULSE: return "pulse";
    case SAFE_STATE_RAMP: return "ramp";
    default: return "safe";
  }
}

// Once a second on AppMain: what the tick did that someone should hear of.
static void log_events(void *arg)
{
  (void)arg;
  for (unsigned int i = 0; i < SAFE_OUT_MAX; i++) {
    if (!s_out[i].used) {
      continue;
    }
    if (s_out[i].expired != s_logged_expired[i]) {
      s_logged_expired[i] = s_out[i].expired;
      char name[6];
      app_log_warning("safe: %s's lease ran out: made safe (#%lu)\n", pin_name(s_out[i].d.pin, name),
                      (unsigned long)s_out[i].expired);
    }
    if (s_out[i].frames_failed != s_logged_failed[i]) {
      s_logged_failed[i] = s_out[i].frames_failed;
      char name[6];
      app_log_error("safe: a safe-state frame for %s was refused (#%lu)\n", pin_name(s_out[i].d.pin, name),
                    (unsigned long)s_out[i].frames_failed);
    }
  }
  for (unsigned int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    if (s_ka[k].used && !s_ka[k].active && !s_logged_ka_off[k]) {
      s_logged_ka_off[k] = true;
      app_log_warning("safe: keepalive %u not renewed within its lease: stopped kicking\n", k);
    }
  }
}

static void print_frame(const safe_frame_t *f)
{
  if (f->bus == SAFE_BUS_SPI) {
    char name[6];
    printf(" spi(cs=%s, %lu Hz, mode %u):", pin_name(f->dev, name), (unsigned long)f->rate, f->mode);
  } else {
    printf(" i2c(0x%02x):", f->dev);
  }
  for (unsigned int b = 0; b < f->len; b++) {
    printf(" %02x", f->data[b]);
  }
}

static void cmd_safe(int argc, char *argv[])
{
  if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
    safe_out_forget_all();
    printf("\r\nsafe: every output made safe and forgotten, here and in NV");
    return;
  }
  bool any = false;
  for (int i = 0; i < SAFE_OUT_MAX; i++) {
    if (!s_out[i].used) {
      continue;
    }
    any = true;
    safe_status_t st;
    safe_out_status(i, &st);
    const safe_decl_t *d = &s_out[i].d;
    char name[6];
    printf("\r\n%s: safe=%u", pin_name(d->pin, name), d->safe);
    if (d->freq != 0) {
      printf(", PWM %lu Hz", (unsigned long)d->freq);
    }
    printf(", %s, duty %u", state_name(st.state), st.duty);
    if (st.state != SAFE_STATE_SAFE) {
      printf(", %lu ms left", (unsigned long)st.left_ms);
    }
    printf(", leases run out %lu, frames sent %lu, refused %lu%s", (unsigned long)st.expired,
           (unsigned long)st.frames_sent, (unsigned long)st.frames_failed, st.frames_pending ? ", one waiting" : "");
    for (unsigned int f = 0; f < d->nframes; f++) {
      printf("\r\n   then");
      print_frame(&d->frames[f]);
    }
  }
  for (int k = 0; k < SAFE_KEEPALIVE_MAX; k++) {
    if (!s_ka[k].used) {
      continue;
    }
    any = true;
    safe_ka_status_t st;
    safe_ka_status(k, &st);
    printf("\r\nkeepalive %d: every %lu ms, %s, sent %lu, late %lu, missed %lu", k,
           (unsigned long)(s_ka[k].period_us / 1000u), st.active ? "kicking" : "stopped (lease)",
           (unsigned long)st.sent, (unsigned long)st.late, (unsigned long)st.missed);
  }
  if (!any) {
    printf("\r\nsafe: no safe outputs and no keepalives");
  }
  printf("\r\nsettle before a reset: %u ms", (unsigned)s_settle_ms);
}

void safe_out_init(void)
{
  cli_register("safe", cmd_safe, "safe outputs; safe clear");
  register_periodic_event(log_events, LOG_PERIOD_MS);
}
