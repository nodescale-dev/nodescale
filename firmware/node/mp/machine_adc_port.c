// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.ADC on the node's main SoC (TheoryOfOps.md 5.10), included by
// extmod/machine_adc.c through MICROPY_PY_MACHINE_ADC_INCLUDEFILE.
//
// ADC(pin) on any application pin, through IADC0 and the analog bus; the
// board's board.py names its analog pins. One conversion per read, single
// ended against ground, 12 bits, referenced to the main SoC's AVDD.
//
// On the node AVDD is 3.6 V while the pins, and so the mikroBUS signals, are on
// 3.3 V (VDDIO; ports/wp2/WP2Hardware.md). When the IADC starts it measures
// both supplies against its 1.21 V bandgap (AVDD/4 and VDDIO/4), so that
// read_uv() is in microvolts whatever AVDD is, and read_u16() spans 0 to the
// pins' supply: a pin at VDDIO reads 65535. A source above about 1 kOhm reads
// low, the sampling capacitor loading it: a 10 kOhm pull-up reads some 3%
// under its rail. Buffer such a source, or put 100 nF on the pin.
//
// The pin is put in its analog (disabled) mode when the ADC is made, and the
// IADC and the analog bus are released when the VM restarts
// (machine_adc_deinit_all()).

#include "py/mperrno.h"
#include "py/mphal.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "em_iadc.h"
#include "machine_port.h"

#define MICROPY_PY_MACHINE_ADC_CLASS_CONSTANTS

#define ADC_AVDD_MV         3600       // nominal, until measured
#define ADC_BANDGAP_MV      1210
#define ADC_CFG_PIN         0          // pins, against AVDD
#define ADC_CFG_SUPPLY      1          // the supplies' quarters, against the bandgap
#define ADC_SRC_CLK_HZ      20000000   // FSRCO
#define ADC_CLK_HZ          10000000
#define ADC_MAX             4095
#define ADC_TIMEOUT_MS      10

struct _machine_adc_obj_t {
  mp_obj_base_t base;
  mp_hal_pin_obj_t pin;
};

static bool s_iadc_on;
static uint32_t s_avdd_mv = ADC_AVDD_MV;
static uint32_t s_vddio_mv = 3300;
static uint32_t s_bus_alloc_b;   // the analog bus halves this module allocated
static uint32_t s_bus_alloc_cd;

// Whether the board lists a pin on port A: a constant, so a board with none
// carries no code for that port's half of the bus.
#define PIN(idx, n, p, i)  [(gpioPort##p == gpioPortA) ? MACHINE_PIN_COUNT + (idx) : (idx)] = 1
enum { BOARD_HAS_PORT_A = sizeof((char[]){ MACHINE_PINS }) > MACHINE_PIN_COUNT };
#undef PIN

void machine_adc_deinit_all(void)
{
  if (s_iadc_on) {
    IADC_reset(IADC0);
    CMU_ClockEnable(cmuClock_IADC0, false);
    s_iadc_on = false;
  }
  if (BOARD_HAS_PORT_A) {   // port A's halves this module gave ADC0
    uint32_t a = GPIO->ABUSALLOC;
    if ((a & _GPIO_ABUSALLOC_AEVEN0_MASK) == GPIO_ABUSALLOC_AEVEN0_ADC0) {
      a &= ~_GPIO_ABUSALLOC_AEVEN0_MASK;
    }
    if ((a & _GPIO_ABUSALLOC_AODD0_MASK) == GPIO_ABUSALLOC_AODD0_ADC0) {
      a &= ~_GPIO_ABUSALLOC_AODD0_MASK;
    }
    GPIO->ABUSALLOC = a;
  }
  GPIO->BBUSALLOC &= ~s_bus_alloc_b;
  GPIO->CDBUSALLOC &= ~s_bus_alloc_cd;
  s_bus_alloc_b = s_bus_alloc_cd = 0;
}

static uint32_t convert(IADC_PosInput_t pos, uint8_t config)
{
  IADC_InitSingle_t init = IADC_INITSINGLE_DEFAULT;
  IADC_SingleInput_t input = IADC_SINGLEINPUT_DEFAULT;
  input.posInput = pos;
  input.negInput = iadcNegInputGnd;
  input.configId = config;
  IADC_initSingle(IADC0, &init, &input);
  IADC_command(IADC0, iadcCmdStartSingle);
  mp_uint_t start = mp_hal_ticks_ms();
  while ((IADC0->STATUS & (_IADC_STATUS_CONVERTING_MASK | IADC_STATUS_SINGLEFIFODV)) != IADC_STATUS_SINGLEFIFODV) {
    if (mp_hal_ticks_ms() - start > ADC_TIMEOUT_MS) {
      mp_raise_OSError(MP_ETIMEDOUT);
    }
  }
  return IADC_pullSingleFifoResult(IADC0).data & ADC_MAX;
}

static void iadc_start(void)
{
  if (s_iadc_on) {
    return;
  }
  CMU_ClockEnable(cmuClock_IADC0, true);
  CMU_ClockSelectSet(cmuClock_IADCCLK, cmuSelect_FSRCO);

  IADC_Init_t init = IADC_INIT_DEFAULT;
  IADC_AllConfigs_t configs = IADC_ALLCONFIGS_DEFAULT;
  init.warmup = iadcWarmupNormal;
  init.srcClkPrescale = IADC_calcSrcClkPrescale(IADC0, ADC_SRC_CLK_HZ, 0);
  configs.configs[ADC_CFG_PIN].reference = iadcCfgReferenceVddx;
  configs.configs[ADC_CFG_PIN].vRef = ADC_AVDD_MV;
  configs.configs[ADC_CFG_SUPPLY].reference = iadcCfgReferenceInt1V2;
  configs.configs[ADC_CFG_SUPPLY].vRef = ADC_BANDGAP_MV;
  for (int i = 0; i < 2; i++) {
    configs.configs[i].analogGain = iadcCfgAnalogGain1x;
    configs.configs[i].osrHighSpeed = iadcCfgOsrHighSpeed2x;
    configs.configs[i].adcClkPrescale = IADC_calcAdcClkPrescale(IADC0, ADC_CLK_HZ, 0, iadcCfgModeNormal,
                                                                init.srcClkPrescale);
  }
  IADC_init(IADC0, &init, &configs);
  s_iadc_on = true;
  // The supplies, each a quarter of itself against the bandgap.
  s_avdd_mv = convert(iadcPosInputAvdd, ADC_CFG_SUPPLY) * ADC_BANDGAP_MV * 4U / ADC_MAX;
  s_vddio_mv = convert(iadcPosInputVddio, ADC_CFG_SUPPLY) * ADC_BANDGAP_MV * 4U / ADC_MAX;
}

// The analog bus reaches a pin through its port's even or odd half: port A's,
// port B's, or ports C and D's.
static void bus_allocate(mp_hal_pin_obj_t pin)
{
  bool odd = pin->pin & 1U;
  if (BOARD_HAS_PORT_A && pin->port == gpioPortA) {
    GPIO->ABUSALLOC |= odd ? GPIO_ABUSALLOC_AODD0_ADC0 : GPIO_ABUSALLOC_AEVEN0_ADC0;
  } else if (pin->port == gpioPortB) {
    uint32_t bit = odd ? GPIO_BBUSALLOC_BODD0_ADC0 : GPIO_BBUSALLOC_BEVEN0_ADC0;
    GPIO->BBUSALLOC |= bit;
    s_bus_alloc_b |= bit;
  } else {
    uint32_t bit = odd ? GPIO_CDBUSALLOC_CDODD0_ADC0 : GPIO_CDBUSALLOC_CDEVEN0_ADC0;
    GPIO->CDBUSALLOC |= bit;
    s_bus_alloc_cd |= bit;
  }
}

static void mp_machine_adc_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)kind;
  machine_adc_obj_t *self = MP_OBJ_TO_PTR(self_in);
  mp_printf(print, "ADC(Pin(%q), avdd=%umV, vddio=%umV)", self->pin->name, (unsigned)s_avdd_mv,
            (unsigned)s_vddio_mv);
}

static mp_obj_t mp_machine_adc_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
                                        const mp_obj_t *args)
{
  mp_arg_check_num(n_args, n_kw, 1, 1, false);
  machine_adc_obj_t *self = mp_obj_malloc(machine_adc_obj_t, type);
  self->pin = mp_hal_get_pin_obj(args[0]);
  CMU_ClockEnable(cmuClock_GPIO, true);
  GPIO_PinModeSet((GPIO_Port_TypeDef)self->pin->port, self->pin->pin, gpioModeDisabled, 0);
  bus_allocate(self->pin);
  iadc_start();
  return MP_OBJ_FROM_PTR(self);
}

// The pin's voltage in microvolts.
static uint32_t adc_read_uv(machine_adc_obj_t *self)
{
  bus_allocate(self->pin);   // the VM may have restarted since the ADC was made
  iadc_start();
  uint32_t raw = convert(IADC_portPinToPosInput((GPIO_Port_TypeDef)self->pin->port, self->pin->pin),
                         ADC_CFG_PIN);
  return (uint32_t)((uint64_t)raw * s_avdd_mv * 1000U / ADC_MAX);
}

static mp_int_t mp_machine_adc_read_u16(machine_adc_obj_t *self)
{
  uint64_t u16 = (uint64_t)adc_read_uv(self) * 65535U / (s_vddio_mv * 1000U);
  return (mp_int_t)(u16 > 65535U ? 65535U : u16);
}

static mp_int_t mp_machine_adc_read_uv(machine_adc_obj_t *self)
{
  return (mp_int_t)adc_read_uv(self);
}
