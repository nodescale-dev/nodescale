// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// A processor fault recorded, then a reset at once (fault.h).
//
// The fault is recorded and the chip resets at once; the record is decoded
// at the next boot.

#include "fault.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_log.h"
#include "em_device.h"
#include "features.h"
#include "sl_component_catalog.h"
#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
#include "FreeRTOS.h"   // FreeRTOS kernel (a one-chip kit): the running task
#include "task.h"
#else
#include "kernel/include/os.h"
#endif
#include "nv_keys.h"
#include "nvm3_default.h"
#include "reset.h"
#include "safe_out.h"
#include "log_ring.h"

#define FAULT_MAGIC 0x464C5452u   // "FLTR"

// What the handler knows.
#define F_PSP       (1u << 0)   // the fault came from a task (thread mode, PSP)
#define F_FRAME     (1u << 1)   // the stacked frame was readable: pc, lr, xpsr hold
#define F_OFF_STACK (1u << 2)   // the task's SP was outside its own stack: an overflow

typedef struct {
  uint32_t magic;
  uint32_t pending;     // the reset this names has not booted yet
  uint32_t vector;      // 3 HardFault, 4 MemManage, 5 BusFault, 6 UsageFault
  uint32_t cfsr;
  uint32_t hfsr;
  uint32_t mmfar;
  uint32_t bfar;
  uint32_t pc;
  uint32_t lr;
  uint32_t xpsr;
  uint32_t sp;
  uint32_t exc_return;
  uint32_t flags;
  char task[16];        // the running task's name, "ISR" or "main"
} fault_rec_t;

static fault_rec_t s_rec __attribute__((section(".noinit")));

// The count and the last fault, in NV (NV_KEY_FAULTS) and in the app set.
typedef struct {
  uint32_t count;
  char last[APP_FAULT_CHARS];
} fault_nv_t;

static fault_nv_t s_nv;
static bool s_this_boot;   // this boot followed a recorded fault

// ------------------------------------------------------------ the handler

static bool in_ram(uint32_t addr, uint32_t len)
{
  return addr >= SRAM_BASE && addr <= SRAM_BASE + SRAM_SIZE - len;
}

// Runs on the main stack, in the fault's handler, with nothing else to trust:
// no logging, no RTOS calls, only reads of the kernel's current TCB.
__attribute__((noreturn, used)) void fault_record(uint32_t *sp, uint32_t exc_return, uint32_t vector)
{
  fault_rec_t *r = &s_rec;
  r->magic = FAULT_MAGIC;
  r->pending = 1u;
  r->vector = vector;
  r->cfsr = SCB->CFSR;
  r->hfsr = SCB->HFSR;
  r->mmfar = SCB->MMFAR;
  r->bfar = SCB->BFAR;
  r->sp = (uint32_t)sp;
  r->exc_return = exc_return;
  r->flags = 0;
  r->pc = r->lr = r->xpsr = 0;
  memset(r->task, 0, sizeof r->task);

  bool frame_ok = in_ram((uint32_t)sp, 32u);
  if ((exc_return & 0x4u) != 0u) {
    r->flags |= F_PSP;
#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
    // FreeRTOS gives the running task's name, not its stack's bounds; its
    // Cortex-M33 port sets PSPLIM, so an overflow faults as STKOF (below).
    const char *name = pcTaskGetName(NULL);
    if (in_ram((uint32_t)name, sizeof r->task)) {
      for (size_t i = 0; i < sizeof r->task - 1u && name[i] != '\0'; i++) {
        r->task[i] = name[i];
      }
    }
#else
    const OS_TCB *tcb = OSTCBCurPtr;
    if (in_ram((uint32_t)tcb, sizeof *tcb)) {
      const char *name = tcb->NamePtr;
      uint32_t at = (uint32_t)name;
      if (in_ram(at, sizeof r->task) || (at >= FLASH_BASE && at < FLASH_BASE + FLASH_SIZE - sizeof r->task)) {
        for (size_t i = 0; i < sizeof r->task - 1u && name[i] != '\0'; i++) {
          r->task[i] = name[i];
        }
      }
      uint32_t base = (uint32_t)tcb->StkBasePtr;
      uint32_t top = base + (uint32_t)tcb->StkSize * sizeof(CPU_STK);
      if ((uint32_t)sp < base || (uint32_t)sp + 32u > top) {
        r->flags |= F_OFF_STACK;
        frame_ok = false;   // stacking went past the stack: the frame is not there
      }
    }
#endif
  } else {
    strcpy(r->task, (exc_return & 0x8u) != 0u ? "main" : "ISR");
  }
  if ((r->cfsr & (SCB_CFSR_STKERR_Msk | SCB_CFSR_MSTKERR_Msk | SCB_CFSR_STKOF_Msk)) != 0u) {
    frame_ok = false;   // the frame was never stacked
  }
  if (frame_ok) {
    r->flags |= F_FRAME;
    r->lr = sp[5];
    r->pc = sp[6];
    r->xpsr = sp[7];
  }
  safe_out_fault();   // the pins, by register: no bus frame from a fault
  __DSB();
  NVIC_SystemReset();
  for (;;) {
  }
}

// Each vector hands fault_record() the stack the fault was stacked on, the
// EXC_RETURN in LR, and its own number.
#define FAULT_VECTOR(name, num)                    \
  __attribute__((naked)) void name(void)           \
  {                                                \
    __asm volatile("tst lr, #4\n"                  \
                   "ite eq\n"                      \
                   "mrseq r0, msp\n"               \
                   "mrsne r0, psp\n"               \
                   "mov r1, lr\n"                  \
                   "movs r2, #" #num "\n"          \
                   "b fault_record\n");            \
  }

FAULT_VECTOR(HardFault_Handler, 3)
#if defined(SL_CATALOG_MPU_PRESENT)
// The SDK's MPU service, which OpenThread's platform layer requires (the MG24
// kit's image), owns MemManage_Handler and calls this hook from C, when the
// EXC_RETURN is gone. With no other exception active the fault came from a
// task, whose frame is on its stack (PSP); otherwise from a handler, whose
// frame lies under the MPU handler's own, so none is read.
void mpu_fault_handler(void)
{
  if ((SCB->ICSR & SCB_ICSR_RETTOBASE_Msk) != 0u) {
    fault_record((uint32_t *)__get_PSP(), 0xFFFFFFFDu, 4u);   // thread mode, PSP
  }
  fault_record(NULL, 0xFFFFFFF1u, 4u);   // handler mode, MSP
}
#else
FAULT_VECTOR(MemManage_Handler, 4)
#endif
FAULT_VECTOR(BusFault_Handler, 5)
FAULT_VECTOR(UsageFault_Handler, 6)

void fault_init(void)
{
  SCB->SHCSR |= SCB_SHCSR_MEMFAULTENA_Msk | SCB_SHCSR_BUSFAULTENA_Msk | SCB_SHCSR_USGFAULTENA_Msk;
}

// ------------------------------------------------------------ the next boot

static const char *vector_name(uint32_t v)
{
  switch (v) {
    case 3:  return "HardFault";
    case 4:  return "MemManage";
    case 5:  return "BusFault";
    case 6:  return "UsageFault";
    default: return "fault";
  }
}

static const struct {
  uint32_t mask;
  const char *name;
} s_cfsr_bits[] = {
  { SCB_CFSR_IACCVIOL_Msk, "IACCVIOL" },     { SCB_CFSR_DACCVIOL_Msk, "DACCVIOL" },
  { SCB_CFSR_MUNSTKERR_Msk, "MUNSTKERR" },   { SCB_CFSR_MSTKERR_Msk, "MSTKERR" },
  { SCB_CFSR_MLSPERR_Msk, "MLSPERR" },       { SCB_CFSR_IBUSERR_Msk, "IBUSERR" },
  { SCB_CFSR_PRECISERR_Msk, "PRECISERR" },   { SCB_CFSR_IMPRECISERR_Msk, "IMPRECISERR" },
  { SCB_CFSR_UNSTKERR_Msk, "UNSTKERR" },     { SCB_CFSR_STKERR_Msk, "STKERR" },
  { SCB_CFSR_LSPERR_Msk, "LSPERR" },         { SCB_CFSR_UNDEFINSTR_Msk, "UNDEFINSTR" },
  { SCB_CFSR_INVSTATE_Msk, "INVSTATE" },     { SCB_CFSR_INVPC_Msk, "INVPC" },
  { SCB_CFSR_NOCP_Msk, "NOCP" },             { SCB_CFSR_STKOF_Msk, "STKOF" },
  { SCB_CFSR_UNALIGNED_Msk, "UNALIGNED" },   { SCB_CFSR_DIVBYZERO_Msk, "DIVBYZERO" },
};

// "BusFault PRECISERR@0xf0000000 in VM at 0x0802a1b4": what the gateway sees.
static void summary(const fault_rec_t *r, char *out, size_t size)
{
  size_t n = (size_t)snprintf(out, size, "%s", vector_name(r->vector));
  for (size_t i = 0; i < sizeof s_cfsr_bits / sizeof s_cfsr_bits[0] && n < size; i++) {
    if ((r->cfsr & s_cfsr_bits[i].mask) == 0u) {
      continue;
    }
    n += (size_t)snprintf(out + n, size - n, " %s", s_cfsr_bits[i].name);
    if (s_cfsr_bits[i].mask == SCB_CFSR_PRECISERR_Msk && (r->cfsr & SCB_CFSR_BFARVALID_Msk) != 0u && n < size) {
      n += (size_t)snprintf(out + n, size - n, "@0x%08lx", (unsigned long)r->bfar);
    } else if (s_cfsr_bits[i].mask == SCB_CFSR_DACCVIOL_Msk && (r->cfsr & SCB_CFSR_MMARVALID_Msk) != 0u && n < size) {
      n += (size_t)snprintf(out + n, size - n, "@0x%08lx", (unsigned long)r->mmfar);
    }
  }
  if (r->cfsr == 0u && (r->hfsr & SCB_HFSR_VECTTBL_Msk) != 0u && n < size) {
    n += (size_t)snprintf(out + n, size - n, " VECTTBL");
  }
  if (n < size) {
    n += (size_t)snprintf(out + n, size - n, " in %s", r->task[0] ? r->task : "?");
  }
  if ((r->flags & F_OFF_STACK) != 0u && n < size) {
    n += (size_t)snprintf(out + n, size - n, ", stack overflow");
  }
  if ((r->flags & F_FRAME) != 0u && n < size) {
    (void)snprintf(out + n, size - n, " at 0x%08lx", (unsigned long)r->pc);
  }
}

static void load_nv(void)
{
  uint32_t type;
  size_t len;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FAULTS, &type, &len) != ECODE_NVM3_OK || len != sizeof s_nv ||
      nvm3_readData(nvm3_defaultHandle, NV_KEY_FAULTS, &s_nv, sizeof s_nv) != ECODE_NVM3_OK) {
    memset(&s_nv, 0, sizeof s_nv);
  }
  s_nv.last[sizeof s_nv.last - 1] = '\0';
}

void fault_report(void)
{
  load_nv();
  fault_rec_t r = s_rec;
  bool ours = r.magic == FAULT_MAGIC && r.pending != 0u && (reset_cause() & EMU_RSTCAUSE_SYSREQ) != 0u;
  s_rec.magic = FAULT_MAGIC;   // a power-on scrambles the record; claim it either way
  s_rec.pending = 0u;
  if (!ours) {
    return;
  }
  s_this_boot = true;
  r.task[sizeof r.task - 1] = '\0';
  summary(&r, s_nv.last, sizeof s_nv.last);
  s_nv.count++;
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_FAULTS, &s_nv, sizeof s_nv);
  if (ec != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "Fault: the count was not recorded (0x%lx)\n", (unsigned long)ec);
  }
  char reason[RESET_REASON_LEN];
  (void)snprintf(reason, sizeof reason, "fault: %s", s_nv.last);
  (void)reset_claim_reason(reason);
  core_log(APP_LOG_LEVEL_ERROR, "ERROR: Fault before this boot: %s\n", s_nv.last);
  core_log(APP_LOG_LEVEL_ERROR,
                "ERROR: Fault: CFSR 0x%08lx HFSR 0x%08lx MMFAR 0x%08lx BFAR 0x%08lx PC 0x%08lx LR 0x%08lx xPSR 0x%08lx "
                "SP 0x%08lx EXC_RETURN 0x%08lx%s; %lu faults on this node\n",
                (unsigned long)r.cfsr, (unsigned long)r.hfsr, (unsigned long)r.mmfar, (unsigned long)r.bfar,
                (unsigned long)r.pc, (unsigned long)r.lr, (unsigned long)r.xpsr, (unsigned long)r.sp,
                (unsigned long)r.exc_return, (r.flags & F_FRAME) != 0u ? "" : " (no frame)",
                (unsigned long)s_nv.count);
}

void fault_publish(void)
{
  app_properties_t *a = features_get_app();
  a->faultCnt = s_nv.count > UINT16_MAX ? UINT16_MAX : (uint16_t)s_nv.count;
  (void)snprintf(a->fault, sizeof a->fault, "%s", s_nv.last);
}

void fault_cli(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  printf("\r\nfaults: %lu; last: %s%s", (unsigned long)s_nv.count, s_nv.last[0] ? s_nv.last : "none",
         s_this_boot ? " (the reset before this boot)" : "");
}
