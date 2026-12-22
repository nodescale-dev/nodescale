// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.PWM on the node's main SoC (TheoryOfOps.md 5.10), included by
// extmod/machine_pwm.c through MICROPY_PY_MACHINE_PWM_INCLUDEFILE.
//
// PWM(pin, freq=, duty_u16= | duty_ns=) on any application pin; on a WP2 the
// socket's PWM pin is board.MB1_PWM (PC05). TIMER1, a 32-bit timer clocked at 39 MHz,
// has three channels, so three pins at once, and they share one frequency: a
// new freq applies to all, each keeping its duty (as a fraction, or in ns).
// From 1 Hz to a few MHz, the resolution falling as the frequency rises.
// Frequency and duty changes are buffered and take effect at the next period.
// Adding a channel stops the timer for a moment (TIMER_InitCC) and starts it
// again, which can stretch one period of the others. Everything stops, and the pins go back to
// disabled, when the VM restarts (machine_pwm_deinit_all()).

#include "py/mperrno.h"
#include "py/mphal.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "em_timer.h"
#include "machine_port.h"

#define PWM_TIMER          TIMER1
#define PWM_TIMER_NO       1
#define PWM_CLOCK          cmuClock_TIMER1
#define PWM_CHANNELS       3
#define PWM_DEFAULT_FREQ   1000

enum { DUTY_NONE, DUTY_U16, DUTY_NS };

struct _machine_pwm_obj_t {
  mp_obj_base_t base;
  mp_hal_pin_obj_t pin;
  uint8_t ch;
};

static uint32_t s_freq;   // 0: the timer is stopped
static int8_t s_ch_pin[PWM_CHANNELS] = { -1, -1, -1 };   // machine_pin.c index, -1 free
static mp_hal_pin_obj_t s_ch_pins[PWM_CHANNELS];
static uint8_t s_ch_kind[PWM_CHANNELS];
static uint32_t s_ch_duty[PWM_CHANNELS];

static uint32_t timer_clock(void)
{
  return CMU_ClockFreqGet(PWM_CLOCK);
}

static uint32_t period_ticks(void)
{
  return PWM_TIMER->TOP + 1U;
}

static uint32_t duty_ticks(unsigned int ch)
{
  uint32_t period = period_ticks();
  if (s_ch_kind[ch] == DUTY_U16) {
    return (uint32_t)(((uint64_t)period * s_ch_duty[ch] + 32768U) / 65536U);
  }
  if (s_ch_kind[ch] == DUTY_NS) {
    uint64_t t = ((uint64_t)s_ch_duty[ch] * timer_clock() + 500000000U) / 1000000000U;
    return t > period ? period : (uint32_t)t;
  }
  return 0;
}

static void channel_update(unsigned int ch)
{
  TIMER_CompareBufSet(PWM_TIMER, ch, duty_ticks(ch));
}

static void freq_apply(uint32_t freq)
{
  uint32_t ticks = timer_clock() / freq;
  if (ticks < 2) {
    mp_raise_ValueError(MP_ERROR_TEXT("freq too high"));
  }
  if (s_freq == 0) {
    CMU_ClockEnable(PWM_CLOCK, true);
    TIMER_Init_TypeDef init = TIMER_INIT_DEFAULT;
    TIMER_Init(PWM_TIMER, &init);
    // After TIMER_Init, which sets EN: a Series 2 TIMER ignores TOP while disabled.
    TIMER_TopSet(PWM_TIMER, ticks - 1U);
  } else {
    TIMER_TopBufSet(PWM_TIMER, ticks - 1U);
  }
  s_freq = freq;
  for (unsigned int ch = 0; ch < PWM_CHANNELS; ch++) {
    if (s_ch_pin[ch] >= 0) {
      channel_update(ch);
    }
  }
}

static void channel_start(machine_pwm_obj_t *self)
{
  unsigned int ch = self->ch;
  if (s_ch_pin[ch] == (int8_t)self->pin->index && (GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN & (1U << ch))) {
    return;   // already running
  }
  s_ch_pin[ch] = (int8_t)self->pin->index;
  s_ch_pins[ch] = self->pin;
  CMU_ClockEnable(cmuClock_GPIO, true);
  GPIO_PinModeSet((GPIO_Port_TypeDef)self->pin->port, self->pin->pin, gpioModePushPull, 0);
  TIMER_InitCC_TypeDef cc = TIMER_INITCC_DEFAULT;
  cc.mode = timerCCModePWM;
  TIMER_InitCC(PWM_TIMER, ch, &cc);
  // TIMER_InitCC() clears and sets EN to write the channel's configuration,
  // which leaves the counter stopped: start it again.
  PWM_TIMER->CMD = TIMER_CMD_START;
  TIMER_CompareSet(PWM_TIMER, ch, duty_ticks(ch));
  volatile uint32_t *route = &GPIO->TIMERROUTE[PWM_TIMER_NO].CC0ROUTE + ch;
  *route = ((uint32_t)self->pin->port << _GPIO_TIMER_CC0ROUTE_PORT_SHIFT)
           | ((uint32_t)self->pin->pin << _GPIO_TIMER_CC0ROUTE_PIN_SHIFT);
  GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN |= 1U << ch;
}

static void channel_stop(unsigned int ch)
{
  if (s_ch_pin[ch] < 0) {
    return;
  }
  GPIO->TIMERROUTE[PWM_TIMER_NO].ROUTEEN &= ~(1U << ch);
  GPIO_PinModeSet((GPIO_Port_TypeDef)s_ch_pins[ch]->port, s_ch_pins[ch]->pin, gpioModeDisabled, 0);
  s_ch_pin[ch] = -1;
  s_ch_kind[ch] = DUTY_NONE;
}

bool machine_pwm_uses_pin(unsigned int index)
{
  for (unsigned int ch = 0; ch < PWM_CHANNELS; ch++) {
    if (s_ch_pin[ch] == (int8_t)index) {
      return true;
    }
  }
  return false;
}

void machine_pwm_deinit_all(void)
{
  for (unsigned int ch = 0; ch < PWM_CHANNELS; ch++) {
    channel_stop(ch);
  }
  if (s_freq != 0) {
    TIMER_Reset(PWM_TIMER);
    CMU_ClockEnable(PWM_CLOCK, false);
    s_freq = 0;
  }
}

static void check_active(machine_pwm_obj_t *self)
{
  if (s_ch_pin[self->ch] != (int8_t)self->pin->index) {
    mp_raise_OSError(MP_EPERM);   // deinit(), or the VM restarted under this object
  }
}

static void mp_machine_pwm_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)kind;
  machine_pwm_obj_t *self = MP_OBJ_TO_PTR(self_in);
  mp_printf(print, "PWM(Pin(%q), freq=%u", self->pin->name, (unsigned)s_freq);
  if (s_ch_kind[self->ch] == DUTY_U16) {
    mp_printf(print, ", duty_u16=%u", (unsigned)s_ch_duty[self->ch]);
  } else if (s_ch_kind[self->ch] == DUTY_NS) {
    mp_printf(print, ", duty_ns=%u", (unsigned)s_ch_duty[self->ch]);
  }
  mp_print_str(print, ")");
}

static void mp_machine_pwm_init_helper(machine_pwm_obj_t *self, size_t n_args, const mp_obj_t *pos_args,
                                       mp_map_t *kw_args)
{
  enum { ARG_freq, ARG_duty_u16, ARG_duty_ns };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_freq, MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_duty_u16, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_duty_ns, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
  };
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

  if (args[ARG_duty_u16].u_int != -1) {
    s_ch_kind[self->ch] = DUTY_U16;
    s_ch_duty[self->ch] = (uint32_t)MIN(MAX(args[ARG_duty_u16].u_int, 0), 65535);
  } else if (args[ARG_duty_ns].u_int != -1) {
    s_ch_kind[self->ch] = DUTY_NS;
    s_ch_duty[self->ch] = (uint32_t)MAX(args[ARG_duty_ns].u_int, 0);
  }
  if (args[ARG_freq].u_int != -1) {
    if (args[ARG_freq].u_int < 1) {
      mp_raise_ValueError(MP_ERROR_TEXT("freq"));
    }
    freq_apply((uint32_t)args[ARG_freq].u_int);
  } else if (s_freq == 0) {
    freq_apply(PWM_DEFAULT_FREQ);
  }
  channel_start(self);
  channel_update(self->ch);
}

static mp_obj_t mp_machine_pwm_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
                                        const mp_obj_t *args)
{
  mp_arg_check_num(n_args, n_kw, 1, 2, true);
  mp_hal_pin_obj_t pin = mp_hal_get_pin_obj(args[0]);
  // The pin's channel if it has one, else a free one.
  int ch = -1;
  for (int i = 0; i < PWM_CHANNELS; i++) {
    if (s_ch_pin[i] == (int8_t)pin->index) {
      ch = i;
      break;
    }
    if (ch < 0 && s_ch_pin[i] < 0) {
      ch = i;
    }
  }
  if (ch < 0) {
    mp_raise_ValueError(MP_ERROR_TEXT("PWM: three pins at once, all in use"));
  }
  machine_pwm_obj_t *self = mp_obj_malloc(machine_pwm_obj_t, type);
  self->pin = pin;
  self->ch = (uint8_t)ch;
  if (s_ch_pin[ch] != (int8_t)pin->index) {
    s_ch_kind[ch] = DUTY_NONE;
  }
  mp_map_t kw_args;
  mp_map_init_fixed_table(&kw_args, n_kw, args + n_args);
  mp_machine_pwm_init_helper(self, n_args - 1, args + 1, &kw_args);
  return MP_OBJ_FROM_PTR(self);
}

static void mp_machine_pwm_deinit(machine_pwm_obj_t *self)
{
  if (s_ch_pin[self->ch] == (int8_t)self->pin->index) {
    channel_stop(self->ch);
  }
  for (unsigned int ch = 0; ch < PWM_CHANNELS; ch++) {
    if (s_ch_pin[ch] >= 0) {
      return;
    }
  }
  machine_pwm_deinit_all();   // the last channel: stop the timer
}

static mp_obj_t mp_machine_pwm_freq_get(machine_pwm_obj_t *self)
{
  check_active(self);
  return MP_OBJ_NEW_SMALL_INT(timer_clock() / period_ticks());
}

static void mp_machine_pwm_freq_set(machine_pwm_obj_t *self, mp_int_t freq)
{
  check_active(self);
  if (freq < 1) {
    mp_raise_ValueError(MP_ERROR_TEXT("freq"));
  }
  freq_apply((uint32_t)freq);
}

static mp_obj_t mp_machine_pwm_duty_get_u16(machine_pwm_obj_t *self)
{
  check_active(self);
  uint32_t duty = PWM_TIMER->CC[self->ch].OCB;
  return MP_OBJ_NEW_SMALL_INT((uint32_t)(((uint64_t)duty * 65535U) / period_ticks()));
}

static void mp_machine_pwm_duty_set_u16(machine_pwm_obj_t *self, mp_int_t duty_u16)
{
  check_active(self);
  s_ch_kind[self->ch] = DUTY_U16;
  s_ch_duty[self->ch] = (uint32_t)MIN(MAX(duty_u16, 0), 65535);
  channel_update(self->ch);
}

static mp_obj_t mp_machine_pwm_duty_get_ns(machine_pwm_obj_t *self)
{
  check_active(self);
  uint32_t duty = PWM_TIMER->CC[self->ch].OCB;
  return mp_obj_new_int_from_uint((uint32_t)(((uint64_t)duty * 1000000000U) / timer_clock()));
}

static void mp_machine_pwm_duty_set_ns(machine_pwm_obj_t *self, mp_int_t duty_ns)
{
  check_active(self);
  s_ch_kind[self->ch] = DUTY_NS;
  s_ch_duty[self->ch] = (uint32_t)MAX(duty_ns, 0);
  channel_update(self->ch);
}
