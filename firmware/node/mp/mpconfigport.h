// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// MicroPython configuration for the core on the main SoC (TheoryOfOps.md 8.3).
//
// MicroPython's extra-features level, less what an IoT node does not need
// (framebuf, uctypes, cmath), plus the machine classes for mikroBUS and Qwiic.
// A core update is expensive once fielded, so the choice is made once, for
// applications not yet written; 8.3 records it, with what each item costs.
// No native emitter, inline assembler or _thread: native code reaches the node
// compiled on the host (mpy-cross -march=armv7emsp), in a bundle's .mpy, and
// runs from the GC heap. Kept free of SDK headers: the qstr pass preprocesses
// every MicroPython source with it.
#include <stdint.h>

#define MICROPY_CONFIG_ROM_LEVEL            (MICROPY_CONFIG_ROM_LEVEL_EXTRA_FEATURES)

// Memory. The heap is a static array in vm.c (5.11); the VM task's stack is
// 16 KB, and the stack check stops 1 KB short of its end.
#define MICROPY_GC_HEAP_SIZE                (96 * 1024)
#define MICROPY_VM_STACK_SIZE               (16 * 1024)
#define MICROPY_ENABLE_GC                   (1)
#define MICROPY_ENABLE_FINALISER            (1)  // VfsLfs2 files close on collection
#define MICROPY_GC_STACK_ENTRY_TYPE         uint16_t
#define MICROPY_STACK_CHECK                 (1)
#define MICROPY_STACK_CHECK_MARGIN          (1024)
#define MICROPY_ALLOC_PATH_MAX              (128)
// Each new qstr pool doubles the last, up to 128 entries (928 B of heap): an
// application's last pool wastes at most that, and a late import never needs
// a large contiguous block for its names (our patch, py/qstr.h).
#define MICROPY_ALLOC_QSTR_ENTRIES_MAX      (128)
// A native that runs out of memory still gets to report it (8.4 rule 3).
#define MICROPY_ENABLE_EMERGENCY_EXCEPTION_BUF (1)
#define MICROPY_EMERGENCY_EXCEPTION_BUF_SIZE (256)

// Compiler and runtime: the compiler stays for the REPL and .py (8.2).
#define MICROPY_ENABLE_COMPILER             (1)
#define MICROPY_PERSISTENT_CODE_LOAD        (1)
// .mpy files may carry native code (@micropython.native, @viper, native
// modules), made by mpy-cross on the host. It is loaded into the GC
// heap and runs from there: the main SoC's RAM is executable (no MPU region
// forbids it) and has no cache to flush. A secure build loads none: an
// application's signature covers it, and machine code it carried would run
// outside everything the core checks (core/ota/bundle.c refuses such a
// bundle by name before it is installed).
#if defined(NODESCALE_SECURE_BUILD)
#define MICROPY_PERSISTENT_CODE_LOAD_NATIVE (0)
#else
#define MICROPY_PERSISTENT_CODE_LOAD_NATIVE (1)
#endif
#if defined(NODESCALE_SECURE_BUILD) && MICROPY_PERSISTENT_CODE_LOAD_NATIVE
#error "a secure build must not load native code"
#endif
// Native code is Thumb, so a pointer to it is called with bit 0 set. MicroPython
// sets that bit itself only when a Thumb emitter is compiled in; without this a
// call to loaded native code is a usage fault (INVSTATE). @asm_thumb functions
// need the inline assembler's runtime support as well, so this core refuses a
// .mpy that carries one (patches/micropython-v1.29.0/).
#define MICROPY_MAKE_POINTER_CALLABLE(p)    ((void *)((uintptr_t)(p) | 1U))
#define MICROPY_OPT_COMPUTED_GOTO           (1)
#define MICROPY_LONGINT_IMPL                (MICROPY_LONGINT_IMPL_MPZ)
#define MICROPY_FLOAT_IMPL                  (MICROPY_FLOAT_IMPL_FLOAT)
// Floats in the object word (8.3): a float keeps 30 of its 32 bits (21 of
// mantissa) and float arithmetic allocates nothing, so an application's
// steady state can allocate nothing (5.8). Small ints are 31 bits, as before.
// An application reduces a value that grows without bound (a day count, a
// phase) before a float holds it, and its float parity tests run on the heap
// twin, which has this representation (tools/unix_twin/).
#define MICROPY_OBJ_REPR                    (MICROPY_OBJ_REPR_C)
#define MICROPY_USE_INTERNAL_ERRNO          (1)
#define MICROPY_ENABLE_SCHEDULER            (1)
#define MICROPY_SCHEDULER_DEPTH             (8)
#define MICROPY_KBD_EXCEPTION               (1)
// A scheduled callback (on_written, on_beacon, a Pin or nodescale.cli handler, a
// `py` statement) runs with the scheduler locked. Without threads, the VM's
// check for a pending exception at each branch reads only sched_state, which a
// lock holds at LOCKED, so the heartbeat's KeyboardInterrupt never reached a
// callback that spins and the supervisor rebooted the chip.
// While locked, look at the exception itself, as a threaded build always does;
// mp_handle_pending() raises it and runs no callback while the lock is held.
#define MICROPY_VM_HOOK_LOOP \
    if (MP_STATE_VM(sched_state) < 0 && MP_STATE_THREAD(mp_pending_exception) != MP_OBJ_NULL) { \
        MARK_EXC_IP_SELECTIVE(); \
        mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS); \
    }
// app restart unwinds to the top level whatever Python is doing (vm.c).
#define MICROPY_ENABLE_VM_ABORT             (1)
#define MICROPY_PYEXEC_ENABLE_VM_ABORT      (1)
#define MICROPY_MODULE_BUILTIN_SUBPACKAGES  (1)  // import nodescale.sys

// REPL: friendly and raw, so mpremote works unmodified (5.7).
#define MICROPY_ENABLE_SOURCE_LINE          (1)  // tracebacks name the line (8.2)
#define MICROPY_HELPER_REPL                 (1)
#define MICROPY_REPL_AUTO_INDENT            (1)
#define MICROPY_REPL_EMACS_KEYS             (1)

// File system: LittleFS on internal flash (6.1), mounted by the frozen _boot.py,
// and the application's image at the slot's top as ROMFS at /apps/app (6.3):
// an .mpy imported from it leaves its bytecode, qstr text and str/bytes
// constants in flash, not the heap (flashbdev.c's vfs.rom_ioctl).
#define MICROPY_VFS                         (1)
#define MICROPY_VFS_LFS2                    (1)
#define MICROPY_VFS_ROM                     (1)
#define MICROPY_READER_VFS                  (1)

// Modules (5.10): the extra-features level's, less these. framebuf (5.5 KB)
// serves displays, which a node does not drive; uctypes (3 KB) reads and
// writes any address, which the core keeps from Python as it does
// machine.mem32 (struct and memoryview cover binary layouts); cmath is
// complex maths. hashlib's SHA-256 would duplicate the core's own
// (core/ota/sha256.c, whose symbols it collides with). math's special
// functions (erf, erfc, gamma, lgamma; API 16) are 4.5 KB of the release GBL,
// which statistics, not a node, needs.
#define MICROPY_PY_FRAMEBUF                 (0)
#define MICROPY_PY_UCTYPES                  (0)
#define MICROPY_PY_CMATH                    (0)
#define MICROPY_PY_HASHLIB                  (0)
#define MICROPY_PY_MATH_SPECIAL_FUNCTIONS   (0)
#define MICROPY_HW_BOARD_NAME               "NodeScale"
#define MICROPY_HW_MCU_NAME                 "EFR32"
#define MICROPY_PY_SYS_PLATFORM             "efr32"
#define MICROPY_PY_SYS_STDFILES             (1)
#define MICROPY_PY_SYS_EXIT                 (1)
#define MICROPY_PY_SYS_ATEXIT               (1)   // run at a soft restart (vm.c)
#define MICROPY_PY_OS                       (1)
#define MICROPY_PY_OS_UNAME                 (1)
#define MICROPY_PY_ERRNO                    (1)
#define MICROPY_PY_BINASCII                 (1)
#define MICROPY_PY_JSON                     (1)
#define MICROPY_PY_SELECT                   (1)
#define MICROPY_PY_ASYNCIO                  (1)
// random is seeded from the Secure Engine's TRNG (mphalport.c).
#define MICROPY_PY_RANDOM_SEED_INIT_FUNC    (mp_hal_random_seed())
// time: the gateway's clock, UTC since 1970, once an advertisement has set it
// (modtime_port.c); before that time.time() counts from boot.
#define MICROPY_PY_TIME                     (1)
#define MICROPY_PY_TIME_TIME_TIME_NS        (1)
#define MICROPY_PY_TIME_GMTIME_LOCALTIME_MKTIME (1)
#define MICROPY_PY_TIME_INCLUDEFILE         "modtime_port.c"
#define MICROPY_EPOCH_IS_1970               (1)
// machine (5.10): the classes for the board's application pins and buses
// (its machine_board.h; machine_pin_irq_handler's size is its pin count),
// each restricted to the pins board.py names, and none of the raw-register,
// reset or sleep functions.
#include "machine_board.h"
#define MICROPY_PY_MACHINE                  (1)
#define MICROPY_PY_MACHINE_INCLUDEFILE      "modmachine_port.c"
#define MICROPY_PY_MACHINE_EXTRA_GLOBALS    { MP_ROM_QSTR(MP_QSTR_Pin), MP_ROM_PTR(&machine_pin_type) }, \
                                            { MP_ROM_QSTR(MP_QSTR_Counter), MP_ROM_PTR(&machine_counter_type) },
// Declares machine_counter_type (and Encoder's, which this port has not):
// machine.Counter on PCNT0 (mp/machine_counter.c).
#define MICROPY_PY_MACHINE_QECNT            (1)
#define MICROPY_PY_MACHINE_MEMX             (0)
#define MICROPY_PY_MACHINE_RESET            (0)
#define MICROPY_PY_MACHINE_BARE_METAL_FUNCS (0)
#define MICROPY_PY_MACHINE_I2C              (1)
#define MICROPY_PY_MACHINE_I2C_TRANSFER_WRITE1 (1)
#define MICROPY_PY_MACHINE_SOFTI2C          (1)
#define MICROPY_PY_MACHINE_SPI              (1)
#define MICROPY_PY_MACHINE_SOFTSPI          (0)
#if defined(MACHINE_UART_EUSART_NO)
#define MICROPY_PY_MACHINE_UART             (1)
#define MICROPY_PY_MACHINE_UART_INCLUDEFILE "machine_uart_port.c"
#define MICROPY_PY_MACHINE_UART_READCHAR_WRITECHAR (1)
#else
#define MICROPY_PY_MACHINE_UART             (0)  // the board gives none (machine_board.h)
#endif
#define MICROPY_PY_MACHINE_ADC              (1)
#define MICROPY_PY_MACHINE_ADC_INCLUDEFILE  "machine_adc_port.c"
#define MICROPY_PY_MACHINE_ADC_READ_UV      (1)
#define MICROPY_PY_MACHINE_PWM              (1)
#define MICROPY_PY_MACHINE_PWM_INCLUDEFILE  "machine_pwm_port.c"
#define MICROPY_PY_MACHINE_PULSE            (1)  // time_pulse_us
#define MICROPY_PY_ONEWIRE                  (1)
#define MICROPY_PY_MACHINE_PIN_BASE         (0)
#define MICROPY_PY_MACHINE_SIGNAL           (0)
#define MICROPY_PY_BUILTINS_HELP            (1)
#define MICROPY_PY_BUILTINS_HELP_TEXT       vm_help_text

// The banner names the vendored release, not the git describe of this repo.
#define MICROPY_BANNER_NAME_AND_VERSION     "MicroPython v" MICROPY_VERSION_STRING " on " MICROPY_BUILD_DATE

#define MP_STATE_PORT MP_STATE_VM
#define MP_SSIZE_MAX                        (0x7fffffff)
typedef long mp_off_t;

uint32_t mp_hal_random_seed(void);

#include <alloca.h>
