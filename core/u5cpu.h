/* u5cpu - ARM926EJ-S (ARMv5TE, ARM + Thumb) interpreter with CP15 and MMU.
 *
 * Pure C99, no libc I/O, no platform calls. Everything outside the CPU
 * (RAM, MMIO, HLE) is reached through the small host interface below.
 *
 * Time model: one instruction = one tick (u5_icount). The host owns the clock,
 * the event queue and the IRQ line; the core only runs instructions.
 */
#ifndef U5CPU_H
#define U5CPU_H
#include <stdint.h>
#include <stddef.h>

#ifdef _WIN32
#define U5API __declspec(dllexport)
#else
#define U5API
#endif

typedef struct u5cpu u5cpu;

/* MMIO callbacks. pa includes the byte offset; size is 1, 2 or 4.
 * Set *fail to 1 for an address that decodes to nothing (reported as a bus error). */
typedef uint32_t (*u5_mmio_read_fn)(void *ud, uint32_t pa, int size, int *fail);
typedef void     (*u5_mmio_write_fn)(void *ud, uint32_t pa, uint32_t val, int size, int *fail);
/* Called before an instruction at a registered address executes.
 * Return nonzero if handled; the handler must then have set the next pc (and thumb). */
typedef int      (*u5_hle_fn)(u5cpu *c, uint32_t pc, void *ud);

enum {                         /* u5_run() return values */
    U5_STOP_COUNT  = 0,        /* instruction budget used up */
    U5_STOP_WFI    = 1,        /* WFI executed; pc is already past it */
    U5_STOP_BUSERR = 2,        /* access to an address nothing decodes; state = before the access */
    U5_STOP_PC     = 3         /* pc reached the value set by u5_set_stop_pc */
};

U5API u5cpu  *u5_new(void);
U5API void    u5_free(u5cpu *c);
U5API void    u5_reset(u5cpu *c);                         /* SVC mode, ARM, IRQ/FIQ masked, MMU off */
U5API int     u5_map_ram(u5cpu *c, uint32_t base, uint32_t size, uint8_t *ptr);   /* size: multiple of 1 KiB */
U5API void    u5_ram_written(u5cpu *c, const uint8_t *host, uint32_t n);   /* call after changing mapped RAM from outside (DMA) */
U5API void    u5_set_reference(u5cpu *c, int on);         /* 1 = the slow, simple interpreter only; same results (for tests) */
U5API void    u5_set_mmio(u5cpu *c, u5_mmio_read_fn rd, u5_mmio_write_fn wr, void *ud);
U5API void    u5_set_hle(u5cpu *c, u5_hle_fn fn, void *ud);
U5API void    u5_hle_add(u5cpu *c, uint32_t pc);
U5API void    u5_hle_clear(u5cpu *c);
U5API void    u5_set_stop_pc(u5cpu *c, uint32_t pc);      /* 0xFFFFFFFF = none */

U5API int     u5_run(u5cpu *c, uint64_t max_insns);
U5API void    u5_irq(u5cpu *c, int level);                /* IRQ line level */
U5API uint64_t u5_icount(const u5cpu *c);

U5API uint32_t u5_get_reg(const u5cpu *c, int i);         /* register as seen in the current mode */
U5API void     u5_set_reg(u5cpu *c, int i, uint32_t v);
U5API uint32_t u5_get_cpsr(const u5cpu *c);
U5API void     u5_set_cpsr(u5cpu *c, uint32_t v);
U5API uint32_t u5_get_spsr(const u5cpu *c);
U5API void     u5_set_spsr(u5cpu *c, uint32_t v);
U5API uint32_t u5_get_cp15(const u5cpu *c, int crn, int crm, int opc2);
U5API void     u5_set_cp15(u5cpu *c, int crn, int crm, int opc2, uint32_t v);
U5API uint32_t u5_bus_addr(const u5cpu *c);               /* address of the last bus error */
U5API uint32_t u5_exc_count(const u5cpu *c, int kind);    /* 1 und, 2 swi, 3 pabt, 4 dabt, 5 irq */
U5API void     u5_tlb_flush(u5cpu *c);
U5API void     u5_request_stop(u5cpu *c);                 /* make the current/next u5_run return U5_STOP_COUNT soon */
U5API void     u5_branch(u5cpu *c, uint32_t addr);        /* set pc; bit 0 = Thumb */
U5API int      u5_va2pa(u5cpu *c, uint32_t va, uint32_t *pa);   /* 1 = mapped (permissions ignored) */
U5API int      u5_mmu_on(const u5cpu *c);

/* Snapshot support: io(ctx, field, size) copies the field to or from a stream, in a fixed order. */
typedef void (*u5_io_fn)(void *ctx, void *p, size_t n);
U5API void     u5_state_io(u5cpu *c, u5_io_fn io, void *ctx, int loading);

#endif
