/* fast_fuzz [seed] [rounds]: random code run by the reference interpreter and by u5fast.h; everything must end up the same.
 * Covers self-modifying code, aborts, user mode, unaligned and unmapped accesses, interrupts, hooks and writes from outside.
 *   cl /O2 /I.. fast_fuzz.c ..\u5cpu.c      or      clang -O2 -I.. fast_fuzz.c ../u5cpu.c */
#include "u5cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RAM 0x20000u
static uint64_t x;
static uint32_t rnd(void) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return (uint32_t)(x >> 16); }
typedef struct { uint32_t n, sum; u5cpu *c; } host;
static uint32_t rd(void *u, uint32_t pa, int size, int *fail)
{
    host *h = (host *)u; if (pa >> 28 != 8) { *fail = 1; return 0; }
    h->n++; h->sum = h->sum * 31 + pa + (uint32_t)u5_icount(h->c) * 7 + (uint32_t)size;
    if (pa & 64) u5_irq(h->c, (int)(h->n & 1)); if ((pa & 0x380) == 0x380) u5_request_stop(h->c);
    return h->sum & (size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu);
}
static void wr(void *u, uint32_t pa, uint32_t v, int size, int *fail) { host *h = (host *)u; rd(u, pa, size, fail); h->sum += v; }
static int hook(u5cpu *c, uint32_t pc, void *u)
{
    host *h = (host *)u; h->n++; h->sum = h->sum * 33 + pc + (uint32_t)u5_icount(c) + u5_get_cpsr(c);
    if (h->sum & 1) return 0;
    u5_set_reg(c, 0, h->sum); u5_branch(c, u5_get_reg(c, 14) & 0x1FFFF); return 1;
}
static uint32_t arm(void)
{
    uint32_t i = rnd(), k = rnd() % 16;
    if (rnd() % 3) i = (i & 0x0FFFFFFF) | 0xE0000000u;
    switch (k) {
    case 0: return (i & 0xF1FFFFFFu) | 0x0A000000u;                                  /* branch: brought near below */
    case 1: case 2: return (i & 0xF1FFFFFFu) | 0x04000000u;                          /* load / store, immediate */
    case 3: return (i & 0xF1FFFFEFu) | 0x06000000u;
    case 4: return (i & 0xF1FF0FFFu & ~0x00400000u) | 0x08000000u | (rnd() & 0x7000);
    case 5: return (i & 0xF0FFFF0Fu) | 0x00000090u;                                  /* multiply, swap */
    case 6: return (i & 0xF1FFFF0Fu) | 0x00000090u | (1 + rnd() % 3) << 5;           /* halfwords */
    case 7: return (i & 0xF06FFF0Fu) | 0x01000080u | (rnd() & 6) << 4;
    case 8: { static const uint32_t s[] = { 0x010F0000, 0x0129F000, 0x0121F000, 0x0128F000, 0x012FFF10, 0x012FFF30, 0x016F0F10, 0x01000050, 0x014F0000, 0x0169F000, 0x0321F0D3, 0x0328F000 }; return (i & 0xF000F00Fu & (rnd() & 1 ? ~0u : 0xFFFF0FFFu)) | s[rnd() % 12]; }
    case 9: return rnd() % 8 ? 0xE1A00000u | (i & 0xFFFF) : i;
    default: return (i & 0xF3FFFFFFu);                                               /* data processing */
    }
}
/* state of a cpu, its memory and its host, to go back and find the first instruction that differs */
typedef struct { uint8_t s[40000]; size_t n, pos; uint8_t ram[RAM]; host h; } snap;
static void put(void *u, void *p, size_t n) { snap *s = (snap *)u; if (s->n + n > sizeof s->s) abort(); memcpy(s->s + s->n, p, n); s->n += n; }
static void get(void *u, void *p, size_t n) { snap *s = (snap *)u; memcpy(p, s->s + s->pos, n); s->pos += n; }
static void keep(snap *s, u5cpu *c, uint8_t *m, host *h) { s->n = 0; u5_state_io(c, put, s, 0); memcpy(s->ram, m, RAM); s->h = *h; }
static void back(snap *s, u5cpu *c, uint8_t *m, host *h) { s->pos = 0; u5_state_io(c, get, s, 1); memcpy(m, s->ram, RAM); *h = s->h; }
static void narrow(snap *s, u5cpu **c, uint8_t **m, host *h, uint32_t n)
{
    uint32_t j, i, pc = 0, th = 0, w, a = 0; int k, bad = 0;
    for (j = 1; j <= n; j++) {
        for (k = 0; k < 2; k++) { back(&s[k], c[k], m[k], &h[k]); if (j > 1) u5_run(c[k], j - 1); if (!k) { pc = u5_get_reg(c[0], 15); th = u5_get_cpsr(c[0]) >> 5 & 1; u5_va2pa(c[0], pc, &a); memcpy(&w, m[0] + (a % RAM & ~3u), 4); back(&s[0], c[0], m[0], &h[0]); } else back(&s[1], c[1], m[1], &h[1]); u5_run(c[k], j); }
        for (i = 0; i < 16; i++) if (u5_get_reg(c[0], (int)i) != u5_get_reg(c[1], (int)i)) { bad = 1; printf("  r%u %08X %08X\n", i, u5_get_reg(c[0], (int)i), u5_get_reg(c[1], (int)i)); }
        if (u5_get_cpsr(c[0]) != u5_get_cpsr(c[1])) { bad = 1; printf("  cpsr %08X %08X\n", u5_get_cpsr(c[0]), u5_get_cpsr(c[1])); }
        if (u5_icount(c[0]) != u5_icount(c[1]) || h[0].sum != h[1].sum) { bad = 1; printf("  count or accesses\n"); }
        for (i = 0; i < RAM && !bad; i++) if (m[0][i] != m[1][i]) { bad = 1; printf("  memory at %X\n", i); }
        if (bad) { printf("  -> first after %u instructions, at %08X (thumb %u) code %08X\n", j, pc, th, th && (pc & 2) ? w >> 16 : w); return; }
    }
    puts("  -> not repeated from a clean start: something was remembered that should not have been");
}
static snap S[2];
int main(int argc, char **argv)
{
    uint32_t seed = argc > 1 ? (uint32_t)atoi(argv[1]) : 1, rounds = argc > 2 ? (uint32_t)atoi(argv[2]) : 200000, q, i; uint64_t total = 0, ends[4] = { 0 }, exc[8] = { 0 };
    uint8_t *m[2]; u5cpu *c[2]; host h[2]; int k;
    static uint32_t img[RAM / 4];
    for (k = 0; k < 2; k++) { m[k] = (uint8_t *)calloc(RAM, 1); c[k] = u5_new(); u5_map_ram(c[k], 0, RAM, m[k]); h[k].c = c[k]; u5_set_mmio(c[k], rd, wr, &h[k]); u5_set_hle(c[k], hook, &h[k]); u5_hle_add(c[k], 0x2010); u5_hle_add(c[k], 0x2422); u5_hle_add(c[k], 0x3004); }
    u5_set_reference(c[0], 1); x = 88172645463325252ull + seed * 7919ull;
    for (i = 0; i < 20; i++) rnd();
    for (q = 0; q < rounds; q++) {
        int th = rnd() & 1, mmu = rnd() & 1, part; uint32_t pc = 0x2000 + (rnd() & 0xFFC) * 1, v; uint32_t regs[15], psr;
        if (q % 64 == 0) {                                                               /* new code everywhere */
            for (i = 0; i < RAM / 4; i++) img[i] = i & 256 ? arm() : rnd();
            for (i = 0; i < RAM / 4; i++) if ((img[i] & 0x0E000000u) == 0x0A000000u) img[i] = (img[i] & 0xFF000000u) | ((rnd() % 128 - 64) & 0xFFFFFF);
            for (i = 0; i < 8; i++) img[i] = 0xE1B0F00Eu;                                 /* vectors: MOVS pc, lr */
            img[3] = img[4] = 0xE25EF004u;
            /* page tables: 0x10000 first level (only entries 0 and 0x800 used), 0x14000 second level. No access to the tables themselves:
               when a changed table is noticed without a TLB flush is anyone's guess, on the real CPU too */
            for (i = 0x10000 / 4; i < 0x14400 / 4; i++) img[i] = 0;
            img[0x10000 / 4] = 0x14000 | 0x11; img[(0x10000 + 0x800 * 4) / 4] = 0x80000000u | 0xC12;
            for (i = 0; i < 48; i++) { uint32_t pa = (i % 32) * 4096, a = rnd() % 8; img[0x14000 / 4 + i] = i >= 16 && i <= 20 ? pa | 2 : i == 0 || i == 2 ? pa | 0xFF2 : a == 0 ? 0 : a == 1 ? pa | (rnd() & 0xFF0) | 2 : pa | 0xFF2; }
            for (k = 0; k < 2; k++) { memcpy(m[k], img, RAM); u5_ram_written(c[k], m[k], RAM); u5_tlb_flush(c[k]); }
        } else if (q % 3 == 0) {                                                         /* a bit of it, from outside */
            uint32_t at = (0x2000 + rnd() % 0x1000) & ~3u, w[4]; for (i = 0; i < 4; i++) w[i] = arm();
            for (k = 0; k < 2; k++) { memcpy(m[k] + at, w, 16); u5_ram_written(c[k], m[k] + at, 16); }
        }
        for (i = 0; i < 15; i++) { v = rnd(); switch (rnd() % 8) { case 0: break; case 1: v = 0x80000000u | (v & 0xFFF); break; case 2: v &= 0xFF; break; case 3: v = 0x2000 + (v & 0xFFF); break; default: v &= 0x2FFFC; } regs[i] = v; }
        { static const uint8_t md[] = { 0x13, 0x13, 0x1F, 0x12, 0x10, 0x11, 0x17, 0x1B }; psr = (rnd() & 0xF8000000u) | (rnd() & 0xC0) | md[rnd() & 7]; }
        for (k = 0; k < 2; k++) {
            memcpy(m[k] + 0x10000, img + 0x10000 / 4, 0x4400); u5_ram_written(c[k], m[k] + 0x10000, 0x4400);      /* the last round may have run without the MMU */
            h[k].n = h[k].sum = 0; u5_set_cp15(c[k], 2, 0, 0, 0x10000); u5_set_cp15(c[k], 3, 0, 0, 1); u5_set_cp15(c[k], 1, 0, 0, 0x78 | (uint32_t)mmu);
            u5_set_cpsr(c[k], psr); u5_set_spsr(c[k], psr ^ 0x20); for (i = 0; i < 15; i++) u5_set_reg(c[k], (int)i, regs[i]);
            u5_irq(c[k], 0); u5_branch(c[k], pc | (uint32_t)th);
        }
        for (part = 0; part < 4; part++) {
            uint32_t n = 1 + rnd() % 60; int irq = rnd() % 5 == 0, r[2]; int bad = 0;
            if (argc > 5 && q == (uint32_t)atoi(argv[3]) && part == atoi(argv[4])) {      /* seed rounds round part n: look at one moment without starting clean */
                uint32_t a = 0, w[2] = { 0, 0 }, j = (uint32_t)atoi(argv[5]);
                for (k = 0; k < 2; k++) { u5_irq(c[k], irq); u5_run(c[k], j); }
                for (k = 0; k < 2; k++) { uint32_t p = u5_get_reg(c[k], 15); if (u5_va2pa(c[k], p, &a) && a < RAM - 4) memcpy(&w[k], m[k] + (a & ~1u), 4); printf("%u: pc %X cpsr %X code %08X |", j, p, u5_get_cpsr(c[k]), w[k]); for (i = 0; i < 15; i++) printf(" %X", u5_get_reg(c[k], (int)i)); printf(" mem %s\n", memcmp(m[0], m[1], RAM) ? "differs" : "same"); }
                return 0;
            }
            for (k = 0; k < 2; k++) { u5_irq(c[k], irq); keep(&S[k], c[k], m[k], &h[k]); r[k] = u5_run(c[k], n); }
            for (i = 0; i < 16; i++) bad |= u5_get_reg(c[0], (int)i) != u5_get_reg(c[1], (int)i);
            bad |= u5_get_cpsr(c[0]) != u5_get_cpsr(c[1]) || u5_get_spsr(c[0]) != u5_get_spsr(c[1]) || u5_icount(c[0]) != u5_icount(c[1]) || r[0] != r[1] || h[0].n != h[1].n || h[0].sum != h[1].sum;
            for (i = 1; i < 6; i++) bad |= u5_exc_count(c[0], (int)i) != u5_exc_count(c[1], (int)i);
            if (part == 3 || bad) bad |= memcmp(m[0], m[1], RAM) != 0;
            if (bad) {
                printf("DIFFERENT seed %u round %u part %d thumb %d mmu %d pc %X n %u, stopped %d %d, count %llu %llu\n", seed, q, part, th, mmu, pc, n, r[0], r[1], (unsigned long long)u5_icount(c[0]), (unsigned long long)u5_icount(c[1]));
                printf("  control %X %X, table %X %X, domains %X %X;", u5_get_cp15(c[0], 1, 0, 0), u5_get_cp15(c[1], 1, 0, 0), u5_get_cp15(c[0], 2, 0, 0), u5_get_cp15(c[1], 2, 0, 0), u5_get_cp15(c[0], 3, 0, 0), u5_get_cp15(c[1], 3, 0, 0));
                for (i = 0; i < 16; i++) if (u5_get_reg(c[0], (int)i) != u5_get_reg(c[1], (int)i)) printf(" r%u %X %X", i, u5_get_reg(c[0], (int)i), u5_get_reg(c[1], (int)i));
                for (i = 0, v = 0; i < RAM && v < 4; i++) if (m[0][i] != m[1][i]) { printf(" mem %X", i); v++; }
                puts(""); narrow(S, c, m, h, n);
                return 1;
            }
            ends[r[0] & 3]++; if (r[0] == U5_STOP_BUSERR) break;
        }
    }
    for (i = 1; i < 6; i++) exc[i] = u5_exc_count(c[0], (int)i);
    total = u5_icount(c[0]);
    printf("ok: seed %u, %u rounds, %llu instructions; ended by count %llu, wfi %llu, bus error %llu; und %llu swi %llu pabt %llu dabt %llu irq %llu\n", seed, rounds, (unsigned long long)total,
           (unsigned long long)ends[0], (unsigned long long)ends[1], (unsigned long long)ends[2], (unsigned long long)exc[1], (unsigned long long)exc[2], (unsigned long long)exc[3], (unsigned long long)exc[4], (unsigned long long)exc[5]);
    for (k = 0; k < 2; k++) { u5_free(c[k]); free(m[k]); }
    return 0;
}
