// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.Counter on the node's main SoC (TheoryOfOps.md 5.10): MicroPython's
// own class (extmod/modmachine.h, MICROPY_PY_MACHINE_QECNT), on PCNT0.
//
// Counter(0, src, *, edge=Counter.RISING, filter_ns=0) counts the edges of one
// application pin in hardware, so a cup anemometer, a rain gauge's tipping
// bucket or a flow meter loses nothing however busy the VM is. Pin.irq()
// cannot: its handler runs in the VM, and edges that come before it runs are
// one interrupt.
//
// The pin reaches the counter through the GPIO's external-interrupt line for
// it (taken from sl_gpio's allocator with no edge enabled, so it never
// interrupts and Pin.irq() cannot take it too) and a PRS channel, into PCNT0's
// S0 input. PCNT0 runs in oversampling mode on the 32,768 Hz EM23GRPACLK, so an
// edge is seen when the level holds for one of its cycles (31 us): a square
// wave counts exactly up to 16 kHz (measured) and undercounts
// above. filter_ns > 0 turns on its digital filter: an input
// must hold for (5 + FILTLEN) cycles, 153 us to 7.9 ms, to count, which
// debounces a reed switch. The hardware counter is 16 bits; its overflow
// interrupt extends the count to 64 bits.
//
// One counter, released (the pin's line and the PRS channel freed, PCNT0
// reset) when the VM restarts (machine_counter_deinit_all()).

#include "py/mperrno.h"
#include "py/runtime.h"
#include "py/mphal.h"
#include "extmod/modmachine.h"
#include "nodescale_int.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "em_pcnt.h"
#include "em_prs.h"
#include "sl_gpio.h"
#include "machine_port.h"

#define COUNTER_PCNT        PCNT0
#define COUNTER_CLOCK       cmuClock_PCNT0
#define COUNTER_IRQn        PCNT0_IRQn
#define COUNTER_TOP         0xFFFFu
#define FILTER_BASE_CYCLES  5u     // the filter's length is (5 + FILTLEN) clock cycles
#define FILTER_MAX_LEN      255u

enum { EDGE_RISING = 1, EDGE_FALLING = 2 };

typedef struct {
  mp_obj_base_t base;
} machine_counter_obj_t;

static machine_counter_obj_t s_counter_obj;

static bool s_active;
static mp_hal_pin_obj_t s_src;
static uint8_t s_edge;
static uint32_t s_filter_ns;
static int32_t s_int_no = -1;
static int s_prs_ch = -1;
static volatile uint64_t s_wraps;   // counts of COUNTER_TOP + 1, from the overflow interrupt
static int64_t s_offset;            // value() is the hardware's count less this
static int64_t s_last_raw;          // raw_count() never goes backwards

void PCNT0_IRQHandler(void)
{
  uint32_t flags = PCNT_IntGet(COUNTER_PCNT);
  PCNT_IntClear(COUNTER_PCNT, flags);
  if (flags & PCNT_IF_OF) {
    s_wraps++;
  }
}

// The hardware's count since init, 64 bits: the wraps and CNT read together.
// An overflow not yet taken shows as a pending flag, and CNT is then read again
// so it is the count after the wrap.
static int64_t raw_count(void)
{
  NVIC_DisableIRQ(COUNTER_IRQn);
  uint64_t wraps = s_wraps;
  uint32_t cnt = PCNT_CounterGet(COUNTER_PCNT);
  if (PCNT_IntGet(COUNTER_PCNT) & PCNT_IF_OF) {
    wraps++;
    cnt = PCNT_CounterGet(COUNTER_PCNT);
  }
  NVIC_EnableIRQ(COUNTER_IRQn);
  int64_t raw = (int64_t)(wraps * (COUNTER_TOP + 1u) + cnt);
  // CNT and the overflow flag cross from the 32 kHz domain apart: a read just
  // after the wrap can see the new CNT before the flag. Backwards is that.
  while (raw < s_last_raw) {
    raw += COUNTER_TOP + 1u;
  }
  s_last_raw = raw;
  return raw;
}

static void counter_release(void)
{
  NVIC_DisableIRQ(COUNTER_IRQn);
  if (s_active) {
    PCNT_Reset(COUNTER_PCNT);
    CMU_ClockEnable(COUNTER_CLOCK, false);
  }
  if (s_prs_ch >= 0) {
    PRS->ASYNC_CH[s_prs_ch].CTRL = _PRS_ASYNC_CH_CTRL_RESETVALUE;   // SOURCESEL NONE: free again
    s_prs_ch = -1;
  }
  if (s_int_no >= 0) {
    (void)sl_gpio_deconfigure_external_interrupt(s_int_no);
    s_int_no = -1;
  }
  s_active = false;
  s_src = NULL;
}

bool machine_counter_uses_pin(unsigned int index)
{
  return s_active && s_src->index == index;
}

void machine_counter_deinit_all(void)
{
  counter_release();
}

// FILTLEN for filter_ns on this clock; raises for a filter it cannot make.
static uint8_t filter_len(uint32_t clock_hz, uint32_t filter_ns)
{
  uint64_t cycles = ((uint64_t)filter_ns * clock_hz + 999999999u) / 1000000000u;
  if (cycles > FILTER_BASE_CYCLES + FILTER_MAX_LEN) {
    mp_raise_ValueError(MP_ERROR_TEXT("filter_ns: at most 7.9 ms"));
  }
  return cycles <= FILTER_BASE_CYCLES ? 0 : (uint8_t)(cycles - FILTER_BASE_CYCLES);
}

static void counter_configure(mp_hal_pin_obj_t src, uint8_t edge, uint32_t filter_ns)
{
  counter_release();
  machine_pin_claim_input(src);

  sl_gpio_t gpio = { .port = src->port, .pin = src->pin };
  int32_t int_no = SL_GPIO_INTERRUPT_UNAVAILABLE;
  if (sl_gpio_configure_external_interrupt(&gpio, &int_no, SL_GPIO_INTERRUPT_NO_EDGE, NULL, NULL) != SL_STATUS_OK) {
    mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("no interrupt line free for Counter on %q"), src->name);
  }
  s_int_no = int_no;

  CMU_ClockEnable(cmuClock_PRS, true);
  int ch = PRS_GetFreeChannel(prsTypeAsync);
  if (ch < 0) {
    counter_release();
    mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no PRS channel free for Counter"));
  }
  s_prs_ch = ch;
  PRS_ConnectSignal((unsigned int)ch, prsTypeAsync, (PRS_Signal_t)(prsSignalGPIO_PIN0 + (uint32_t)int_no));

  CMU_ClockSelectSet(COUNTER_CLOCK, cmuSelect_EM23GRPACLK);
  CMU_ClockEnable(COUNTER_CLOCK, true);
  uint32_t clock_hz = CMU_ClockFreqGet(COUNTER_CLOCK);
  uint8_t filt = filter_ns > 0 ? filter_len(clock_hz, filter_ns) : 0;

  PCNT_Init_TypeDef init = PCNT_INIT_DEFAULT;
  init.mode = pcntModeOvsSingle;
  init.counter = 0;
  init.top = COUNTER_TOP;
  init.negEdge = edge == EDGE_FALLING;
  init.filter = filter_ns > 0;
  init.s0PRS = (unsigned int)ch;
  // The defaults let S1 choose the direction (S1CDIR), with S1 on PRS channel
  // 0, which another peripheral drives: every edge then counted down, and with
  // CNTEV UP none at all. S1 plays no part here.
  init.s1CntDir = false;
  init.s1PRS = (unsigned int)ch;
  init.debugHalt = false;
  PCNT_Init(COUNTER_PCNT, &init);
  if (filter_ns > 0) {
    PCNT_Filter_TypeDef f = PCNT_FILTER_DEFAULT;
    f.filtLen = filt;
    PCNT_FilterConfiguration(COUNTER_PCNT, &f, true);
  }
  PCNT_PRSInputEnable(COUNTER_PCNT, pcntPRSInputS0, true);
  // PCNT_Init() started the counter, but the filter's and the PRS input's
  // changes to CFG disable the module and enable it again, which stops it:
  // start it, from 0, now the configuration is done.
  PCNT_CounterTopSet(COUNTER_PCNT, 0, COUNTER_TOP);
  PCNT_StartMainCnt(COUNTER_PCNT);

  s_wraps = 0;
  s_offset = 0;
  s_last_raw = 0;
  PCNT_IntClear(COUNTER_PCNT, _PCNT_IF_MASK);
  PCNT_IntEnable(COUNTER_PCNT, PCNT_IEN_OF);
  NVIC_ClearPendingIRQ(COUNTER_IRQn);
  NVIC_EnableIRQ(COUNTER_IRQn);

  s_src = src;
  s_edge = edge;
  s_filter_ns = filter_ns;
  s_active = true;
}

static void check_active(void)
{
  if (!s_active) {
    mp_raise_OSError(MP_EPERM);   // deinit(), or the VM restarted under this object
  }
}

static void machine_counter_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)self_in;
  (void)kind;
  if (!s_active) {
    mp_print_str(print, "Counter(0)");
    return;
  }
  mp_printf(print, "Counter(0, src=Pin(%q), edge=Counter.%s, filter_ns=%u)", s_src->name,
            s_edge == EDGE_FALLING ? "FALLING" : "RISING", (unsigned)s_filter_ns);
}

// init() and the constructor: src, edge and filter_ns; the count starts at 0.
static void counter_init_helper(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args)
{
  enum { ARG_src, ARG_edge, ARG_filter_ns };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_src, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    { MP_QSTR_edge, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = EDGE_RISING } },
    { MP_QSTR_filter_ns, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 0 } },
  };
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

  mp_hal_pin_obj_t src = args[ARG_src].u_obj == mp_const_none ? s_src : mp_hal_get_pin_obj(args[ARG_src].u_obj);
  if (src == NULL) {
    mp_raise_TypeError(MACHINE_COUNTER_SRC_HINT);
  }
  mp_int_t edge = args[ARG_edge].u_int;
  if (edge != EDGE_RISING && edge != EDGE_FALLING) {
    mp_raise_ValueError(MP_ERROR_TEXT("edge: Counter.RISING or Counter.FALLING"));
  }
  if (args[ARG_filter_ns].u_int < 0) {
    mp_raise_ValueError(MP_ERROR_TEXT("filter_ns"));
  }
  counter_configure(src, (uint8_t)edge, (uint32_t)args[ARG_filter_ns].u_int);
}

static mp_obj_t machine_counter_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
                                         const mp_obj_t *args)
{
  mp_arg_check_num(n_args, n_kw, 1, 2, true);
  if (mp_obj_get_int(args[0]) != 0) {
    mp_raise_ValueError(MP_ERROR_TEXT("Counter(0) is the one counter"));
  }
  s_counter_obj.base.type = type;
  mp_map_t kw_args;
  mp_map_init_fixed_table(&kw_args, n_kw, args + n_args);
  counter_init_helper(n_args - 1, args + 1, &kw_args);
  return MP_OBJ_FROM_PTR(&s_counter_obj);
}

static mp_obj_t machine_counter_init(size_t n_args, const mp_obj_t *args, mp_map_t *kw_args)
{
  counter_init_helper(n_args - 1, args + 1, kw_args);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(machine_counter_init_obj, 1, machine_counter_init);

static mp_obj_t machine_counter_deinit(mp_obj_t self_in)
{
  (void)self_in;
  counter_release();
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_counter_deinit_obj, machine_counter_deinit);

// value() is the count; value(v) sets it to v and returns the count before.
static mp_obj_t machine_counter_value(size_t n_args, const mp_obj_t *args)
{
  check_active();
  int64_t raw = raw_count();
  int64_t value = raw - s_offset;
  if (n_args > 1) {
    s_offset = raw - (int64_t)mp_obj_get_ll(args[1]);
  }
  return nodescale_int64(value);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_counter_value_obj, 1, 2, machine_counter_value);

static const mp_rom_map_elem_t machine_counter_locals_dict_table[] = {
  { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&machine_counter_init_obj) },
  { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&machine_counter_deinit_obj) },
  { MP_ROM_QSTR(MP_QSTR_value), MP_ROM_PTR(&machine_counter_value_obj) },
  { MP_ROM_QSTR(MP_QSTR_RISING), MP_ROM_INT(EDGE_RISING) },
  { MP_ROM_QSTR(MP_QSTR_FALLING), MP_ROM_INT(EDGE_FALLING) },
};
static MP_DEFINE_CONST_DICT(machine_counter_locals_dict, machine_counter_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
  machine_counter_type,
  MP_QSTR_Counter,
  MP_TYPE_FLAG_NONE,
  make_new, machine_counter_make_new,
  print, machine_counter_print,
  locals_dict, &machine_counter_locals_dict
);
