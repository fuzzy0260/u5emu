/* u5cpu - ARM926EJ-S interpreter. See u5cpu.h. */
#include "u5cpu.h"
#include <stdlib.h>
#include <string.h>

enum { EV_NONE = 0, EV_UND = 1, EV_SWI = 2, EV_PABT = 3, EV_DABT = 4, EV_IRQ = 5,
       EV_WFI = 6, EV_BUSERR = 7 };

#define TLB_N 1024
typedef struct { uint32_t vtag, pbase; uint8_t *host; uint8_t perm, valid, dom, fstat; uint32_t pg; } u5tlb;
typedef struct { uint32_t base, size; uint8_t *ptr; uint32_t pg; } u5region;       /* pg: number of its first 1 KiB page, counted over all regions */

/* for u5fast.h */
typedef struct { int16_t h, h2; uint8_t a, b, c, d; uint32_t imm; } u5op;           /* a decoded instruction; h == 0: not decoded yet. Kept small: a slow core's cache holds few */
typedef struct { u5op *ops[2]; uint8_t alias; uint32_t quiet; } u5code;             /* per page: records of its ARM and Thumb code */
typedef struct { uint32_t rtag, wtag; uintptr_t add; } u5ft;                        /* plain RAM that may be read / written at once: host address = add + va */
typedef struct { uint32_t tag, pg; const uint8_t *host; u5op *ops[2]; } u5xt;       /* pages with code */
#define NOTAG 0xFFFFFFFFu
#define NOPAGE 0xFFFFFFFFu
#define XT_N 256

struct u5cpu {
    uint32_t r[16];
    uint32_t nf, zf, cf, vf, qf;
    uint32_t thumb, imask, fmask, mode;
    uint32_t b_sp[6], b_lr[6], b_spsr[6];
    uint32_t usr_r8_12[5], fiq_r8_12[5];
    uint32_t sctlr, ttbr, dacr, fsr, ifsr, far_, pid;
    uint32_t cp15[2048];
    int irq_line;
    uint32_t stop_pc;
    uint64_t icount;
    u5region reg[8]; int nreg;
    u5_mmio_read_fn mmio_rd; u5_mmio_write_fn mmio_wr; void *mmio_ud;
    u5_hle_fn hle; void *hle_ud; uint8_t hle_bits[8192]; int hle_cnt;
    u5tlb tlb[TLB_N];
    uint32_t ftag; const uint8_t *fhost; int fvalid;
    int ev; uint32_t bus_addr; int stop_req;
    uint32_t tf_status, tf_dom;          /* last translation fault */
    uint32_t exc_count[8];
    u5ft ft[2][TLB_N]; u5xt xt[2][XT_N];                     /* [privileged] */
    u5code *code; uint32_t npg, cur; const uint8_t *chost;   /* cur, chost: the page being run by run_fast() */
    u5op *spare[2]; int16_t h_end; int reference;
    uint32_t no_spsr;                                        /* what user mode reads and writes as SPSR */
};

/* ------------------------------------------------------------------ helpers */
static inline uint32_t ror32(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }
static inline int bank_of(uint32_t mode)
{
    switch (mode & 0x1F) {
    case 0x11: return 1; case 0x12: return 2; case 0x13: return 3;
    case 0x17: return 4; case 0x1B: return 5; default: return 0;
    }
}
static inline int is_priv(const u5cpu *s) { return s->mode != 0x10; }

static void tlb_flush(u5cpu *s) { memset(s->tlb, 0, sizeof s->tlb); memset(s->ft, 0xFF, sizeof s->ft); memset(s->xt, 0xFF, sizeof s->xt); s->fvalid = 0; }
static void code_written(u5cpu *s, uint32_t pg, uint32_t off, uint32_t n);

/* ------------------------------------------------------------------ physical memory */
static uint8_t *phys_host(const u5cpu *s, uint32_t pa, uint32_t len, uint32_t *pg)
{
    int i;
    for (i = 0; i < s->nreg; i++) {
        uint32_t off = pa - s->reg[i].base;
        if (pa >= s->reg[i].base && off <= s->reg[i].size - len) { *pg = s->reg[i].pg + (off >> 10); return s->reg[i].ptr + off; }
    }
    return 0;
}
static int phys_rd32(const u5cpu *s, uint32_t pa, uint32_t *out)
{
    uint32_t pg; const uint8_t *p = phys_host(s, pa, 4, &pg);
    if (!p) return 0;
    memcpy(out, p, 4); return 1;
}

/* ------------------------------------------------------------------ MMU */
static u5tlb *tlb_fill(u5cpu *s, uint32_t va)
{
    u5tlb *e = &s->tlb[(va >> 10) & (TLB_N - 1)];
    uint32_t pa, perm, dom = 0, fstat = 0;
    if (!(s->sctlr & 1)) {
        pa = va; perm = 15;
    } else {
        uint32_t l1, l2 = 0, ap, sect = 0, dacc;
        if (!phys_rd32(s, (s->ttbr & 0xFFFFC000u) | ((va >> 20) << 2), &l1)) { s->tf_status = 5; s->tf_dom = 0; return 0; }
        dom = (l1 >> 5) & 15;
        switch (l1 & 3) {
        case 2:
            sect = 1; ap = (l1 >> 10) & 3; pa = (l1 & 0xFFF00000u) | (va & 0xFFFFF);
            break;
        case 1: case 3: {
            uint32_t a2 = (l1 & 3) == 1 ? (l1 & 0xFFFFFC00u) | (((va >> 12) & 0xFF) << 2)
                                        : (l1 & 0xFFFFF000u) | (((va >> 10) & 0x3FF) << 2);
            if (!phys_rd32(s, a2, &l2)) { s->tf_status = 7; s->tf_dom = dom; return 0; }
            switch (l2 & 3) {
            case 1: ap = (l2 >> (4 + 2 * ((va >> 14) & 3))) & 3; pa = (l2 & 0xFFFF0000u) | (va & 0xFFFF); break;
            case 2: ap = (l2 >> (4 + 2 * ((va >> 10) & 3))) & 3; pa = (l2 & 0xFFFFF000u) | (va & 0xFFF); break;
            case 3:
                if ((l1 & 3) == 3) { ap = (l2 >> 4) & 3; pa = (l2 & 0xFFFFFC00u) | (va & 0x3FF); break; }
                /* fall through: tiny pages exist only under fine tables */
            default: s->tf_status = 7; s->tf_dom = dom; return 0;
            }
            break;
        }
        default: s->tf_status = 5; s->tf_dom = 0; return 0;
        }
        dacc = (s->dacr >> (dom * 2)) & 3;
        if (dacc == 0 || dacc == 2) { perm = 0; fstat = sect ? 0x9 : 0xB; }
        else {
            fstat = sect ? 0xD : 0xF;
            if (dacc == 3) perm = 15;
            else switch (ap) {
            case 0: { uint32_t sr = (s->sctlr >> 8) & 3;
                      perm = sr == 1 ? 1 : sr == 2 ? 5 : 0; break; }
            case 1: perm = 3; break;
            case 2: perm = 7; break;
            default: perm = 15; break;
            }
        }
    }
    e->vtag = va >> 10; e->valid = 1; e->perm = (uint8_t)perm; e->dom = (uint8_t)dom; e->fstat = (uint8_t)fstat;
    e->pbase = pa & ~0x3FFu;
    e->host = phys_host(s, e->pbase, 1024, &e->pg);
    { uint32_t i = (va >> 10) & (TLB_N - 1); s->ft[0][i].rtag = s->ft[0][i].wtag = s->ft[1][i].rtag = s->ft[1][i].wtag = NOTAG; }
    return e;
}
static inline u5tlb *tlb_get(u5cpu *s, uint32_t va)
{
    u5tlb *e = &s->tlb[(va >> 10) & (TLB_N - 1)];
    if (e->valid && e->vtag == (va >> 10)) return e;
    return tlb_fill(s, va);
}

/* remember a page of plain RAM for run_fast() */
static inline void ft_set(u5cpu *s, const u5tlb *e, uint32_t va, int wr)
{
    u5ft *f = &s->ft[is_priv(s)][(va >> 10) & (TLB_N - 1)]; uint32_t tag = va >> 10; uintptr_t add = (uintptr_t)e->host - (va & ~0x3FFu);
    if (f->add != add || (f->rtag != tag && f->wtag != tag)) { f->rtag = f->wtag = NOTAG; f->add = add; }
    if (wr) f->wtag = tag; else f->rtag = tag;
}
static void data_fault(u5cpu *s, uint32_t va, uint32_t status, uint32_t dom)
{
    s->fsr = (dom << 4) | status; s->far_ = va; s->ev = EV_DABT;
}

/* ------------------------------------------------------------------ data access (ev != 0 on failure) */
static uint32_t mrd(u5cpu *s, uint32_t va, int size)
{
    u5tlb *e = tlb_get(s, va);
    uint32_t off = va & 0x3FF;
    if (!e) { data_fault(s, va, s->tf_status, s->tf_dom); return 0; }
    if (!(e->perm & (is_priv(s) ? 1 : 4))) { data_fault(s, va, e->fstat, e->dom); return 0; }
    if (e->host) {
        const uint8_t *p = e->host + off;
        ft_set(s, e, va, 0);
        if (size == 4) { uint32_t v; memcpy(&v, p, 4); return v; }
        if (size == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
        return *p;
    } else {
        int fail = 0; uint32_t v = 0;
        if (s->mmio_rd) v = s->mmio_rd(s->mmio_ud, e->pbase | off, size, &fail); else fail = 1;
        if (fail) { s->ev = EV_BUSERR; s->bus_addr = e->pbase | off; return 0; }
        return v;
    }
}
static void mwr(u5cpu *s, uint32_t va, uint32_t v, int size)
{
    u5tlb *e = tlb_get(s, va);
    uint32_t off = va & 0x3FF;
    if (!e) { data_fault(s, va, s->tf_status, s->tf_dom); return; }
    if (!(e->perm & (is_priv(s) ? 2 : 8))) { data_fault(s, va, e->fstat, e->dom); return; }
    if (e->host) {
        uint8_t *p = e->host + off;
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); }
        else *p = (uint8_t)v;
        if (s->code[e->pg].ops[0] || s->code[e->pg].ops[1]) code_written(s, e->pg, off, (uint32_t)size); else ft_set(s, e, va, 1);
    } else {
        int fail = 0;
        if (s->mmio_wr) s->mmio_wr(s->mmio_ud, e->pbase | off, v, size, &fail); else fail = 1;
        if (fail) { s->ev = EV_BUSERR; s->bus_addr = e->pbase | off; }
    }
}
#define RD8(a)   mrd(s, (a), 1)
#define RD16(a)  mrd(s, (a) & ~1u, 2)
#define RD32A(a) mrd(s, (a) & ~3u, 4)
#define WR8(a, v)  mwr(s, (a), (v), 1)
#define WR16(a, v) mwr(s, (a) & ~1u, (v), 2)
#define WR32(a, v) mwr(s, (a) & ~3u, (v), 4)

/* ------------------------------------------------------------------ instruction fetch */
static int fetch_prep(u5cpu *s, uint32_t va)
{
    u5tlb *e = tlb_get(s, va);
    if (!e) { s->ifsr = (s->tf_dom << 4) | s->tf_status; s->ev = EV_PABT; return -1; }
    if (!(e->perm & (is_priv(s) ? 1 : 4))) { s->ifsr = ((uint32_t)e->dom << 4) | e->fstat; s->ev = EV_PABT; return -1; }
    if (!e->host) { s->ev = EV_BUSERR; s->bus_addr = e->pbase | (va & 0x3FF); return -1; }
    s->ftag = va >> 10; s->fhost = e->host; s->fvalid = 1;
    return 0;
}
static inline uint32_t fetch32(u5cpu *s, uint32_t pc)
{
    uint32_t v;
    if (!(s->fvalid && s->ftag == (pc >> 10)) && fetch_prep(s, pc)) return 0;
    memcpy(&v, s->fhost + (pc & 0x3FF), 4); return v;
}
static inline uint32_t fetch16(u5cpu *s, uint32_t pc)
{
    uint16_t v;
    if (!(s->fvalid && s->ftag == (pc >> 10)) && fetch_prep(s, pc)) return 0;
    memcpy(&v, s->fhost + (pc & 0x3FF), 2); return v;
}

/* ------------------------------------------------------------------ modes, CPSR, exceptions */
static void switch_mode(u5cpu *s, uint32_t nm)
{
    uint32_t om = s->mode; int ob = bank_of(om), nb = bank_of(nm);
    nm &= 0x1F;
    if (om == nm) return;
    s->fvalid = 0;
    if (ob != nb) {
        s->b_sp[ob] = s->r[13]; s->b_lr[ob] = s->r[14];
        if (ob == 1) { memcpy(s->fiq_r8_12, &s->r[8], 20); memcpy(&s->r[8], s->usr_r8_12, 20); }
        if (nb == 1) { memcpy(s->usr_r8_12, &s->r[8], 20); memcpy(&s->r[8], s->fiq_r8_12, 20); }
        s->r[13] = s->b_sp[nb]; s->r[14] = s->b_lr[nb];
    }
    s->mode = nm;
}
static uint32_t get_cpsr(const u5cpu *s)
{
    return (s->nf << 31) | (s->zf << 30) | (s->cf << 29) | (s->vf << 28) | (s->qf << 27) |
           (s->imask << 7) | (s->fmask << 6) | (s->thumb << 5) | s->mode;
}
static void set_cpsr_all(u5cpu *s, uint32_t v)
{
    s->nf = v >> 31; s->zf = (v >> 30) & 1; s->cf = (v >> 29) & 1; s->vf = (v >> 28) & 1; s->qf = (v >> 27) & 1;
    s->imask = (v >> 7) & 1; s->fmask = (v >> 6) & 1; s->thumb = (v >> 5) & 1;
    switch_mode(s, v & 0x1F);
}
static void set_cpsr_masked(u5cpu *s, uint32_t v, uint32_t fm)
{
    if (fm & 8) { s->nf = v >> 31; s->zf = (v >> 30) & 1; s->cf = (v >> 29) & 1; s->vf = (v >> 28) & 1; s->qf = (v >> 27) & 1; }
    if ((fm & 1) && is_priv(s)) { s->imask = (v >> 7) & 1; s->fmask = (v >> 6) & 1; switch_mode(s, v & 0x1F); }
}
static uint32_t *spsr_ptr(u5cpu *s)
{
    int b = bank_of(s->mode);
    return b ? &s->b_spsr[b] : &s->no_spsr;
}
static uint32_t vec_base(const u5cpu *s) { return (s->sctlr & (1u << 13)) ? 0xFFFF0000u : 0; }

static void take_exc(u5cpu *s, int kind, uint32_t lr)
{
    uint32_t cpsr = get_cpsr(s), nm, vec;
    switch (kind) {
    case EV_UND:  nm = 0x1B; vec = 0x04; break;
    case EV_SWI:  nm = 0x13; vec = 0x08; break;
    case EV_PABT: nm = 0x17; vec = 0x0C; break;
    case EV_DABT: nm = 0x17; vec = 0x10; break;
    default:      nm = 0x12; vec = 0x18; break;          /* IRQ */
    }
    s->exc_count[kind]++;
    switch_mode(s, nm);
    s->b_spsr[bank_of(nm)] = cpsr;
    s->r[14] = lr; s->thumb = 0; s->imask = 1;
    s->r[15] = vec_base(s) + vec;
}

/* user-bank register access for LDM/STM with the S bit */
static uint32_t ureg_get(u5cpu *s, int i)
{
    if (s->mode == 0x10 || s->mode == 0x1F || i < 8 || i == 15) return s->r[i];
    if (i <= 12) return s->mode == 0x11 ? s->usr_r8_12[i - 8] : s->r[i];
    return i == 13 ? s->b_sp[0] : s->b_lr[0];
}
static void ureg_set(u5cpu *s, int i, uint32_t v)
{
    if (s->mode == 0x10 || s->mode == 0x1F || i < 8 || i == 15) { s->r[i] = v; return; }
    if (i <= 12) { if (s->mode == 0x11) s->usr_r8_12[i - 8] = v; else s->r[i] = v; return; }
    if (i == 13) s->b_sp[0] = v; else s->b_lr[0] = v;
}

/* ------------------------------------------------------------------ ALU helpers */
static inline int cond(const u5cpu *s, uint32_t c)
{
    switch (c) {
    case 0x0: return s->zf;           case 0x1: return !s->zf;
    case 0x2: return s->cf;           case 0x3: return !s->cf;
    case 0x4: return s->nf;           case 0x5: return !s->nf;
    case 0x6: return s->vf;           case 0x7: return !s->vf;
    case 0x8: return s->cf && !s->zf; case 0x9: return !s->cf || s->zf;
    case 0xA: return s->nf == s->vf;  case 0xB: return s->nf != s->vf;
    case 0xC: return !s->zf && s->nf == s->vf;
    case 0xD: return s->zf || s->nf != s->vf;
    default:  return 1;
    }
}
/* barrel shifter; imm = amount came from the instruction (0 has special meanings) */
static inline uint32_t shifter(const u5cpu *s, uint32_t v, uint32_t type, uint32_t amt, int imm, uint32_t *co)
{
    *co = s->cf;
    switch (type) {
    case 0:
        if (amt == 0) return v;
        if (amt < 32) { *co = (v >> (32 - amt)) & 1; return v << amt; }
        *co = amt == 32 ? (v & 1) : 0; return 0;
    case 1:
        if (imm && amt == 0) amt = 32;
        if (amt == 0) return v;
        if (amt < 32) { *co = (v >> (amt - 1)) & 1; return v >> amt; }
        *co = amt == 32 ? (v >> 31) : 0; return 0;
    case 2:
        if (imm && amt == 0) amt = 32;
        if (amt == 0) return v;
        if (amt < 32) { *co = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); }
        *co = v >> 31; return (v >> 31) ? 0xFFFFFFFFu : 0;
    default:
        if (imm && amt == 0) { *co = v & 1; return (v >> 1) | (s->cf << 31); }
        if (amt == 0) return v;
        amt &= 31;
        if (amt == 0) { *co = v >> 31; return v; }
        *co = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}
static inline uint32_t awc(uint32_t a, uint32_t b, uint32_t cin, uint32_t *c, uint32_t *v)
{
    uint64_t r = (uint64_t)a + b + cin;
    uint32_t res = (uint32_t)r;
    *c = (uint32_t)(r >> 32);
    *v = ((~(a ^ b) & (a ^ res)) >> 31) & 1;
    return res;
}
static int32_t sat_add(u5cpu *s, int32_t a, int32_t b)
{
    int64_t t = (int64_t)a + b;
    if (t > 2147483647LL) { s->qf = 1; return 2147483647; }
    if (t < -2147483648LL) { s->qf = 1; return (int32_t)0x80000000; }
    return (int32_t)t;
}
static int32_t sat_sub(u5cpu *s, int32_t a, int32_t b)
{
    int64_t t = (int64_t)a - b;
    if (t > 2147483647LL) { s->qf = 1; return 2147483647; }
    if (t < -2147483648LL) { s->qf = 1; return (int32_t)0x80000000; }
    return (int32_t)t;
}
static inline void set_nz(u5cpu *s, uint32_t res) { s->nf = res >> 31; s->zf = res == 0; }
static inline uint32_t popcount16(uint32_t x) { uint32_t n = 0; while (x) { n += x & 1; x >>= 1; } return n; }

/* write PC with ARMv5T interworking (LDR/LDM/POP/BX) */
static inline void set_pc_iw(u5cpu *s, uint32_t v)
{
    s->thumb = v & 1;
    s->r[15] = s->thumb ? (v & ~1u) : (v & ~3u);
}

/* ------------------------------------------------------------------ CP15 */
static uint32_t cp15_read(u5cpu *s, uint32_t crn, uint32_t crm, uint32_t opc2)
{
    switch (crn) {
    case 0:  return opc2 == 0 ? 0x41069265u : opc2 == 1 ? 0x01DD20D2u : 0;
    case 1:  return opc2 == 0 ? s->sctlr : s->cp15[(crn << 7) | (crm << 3) | opc2];
    case 2:  return s->ttbr;
    case 3:  return s->dacr;
    case 5:  return opc2 == 1 ? s->ifsr : s->fsr;
    case 6:  return s->far_;
    case 7:  /* test-and-clean: report "clean" through Z */
             if (crm == 10 || crm == 14) return opc2 == 3 ? 0x40000000u : 0;
             return 0;
    case 13: return s->pid;
    default: return s->cp15[(crn << 7) | (crm << 3) | opc2];
    }
}
static int cp15_write(u5cpu *s, uint32_t crn, uint32_t crm, uint32_t opc2, uint32_t v)
{
    switch (crn) {
    case 1:  if (opc2 == 0) { s->sctlr = v; tlb_flush(s); } else s->cp15[(crn << 7) | (crm << 3) | opc2] = v; return 0;
    case 2:  s->ttbr = v; tlb_flush(s); return 0;
    case 3:  s->dacr = v; tlb_flush(s); return 0;
    case 5:  if (opc2 == 1) s->ifsr = v; else s->fsr = v; return 0;
    case 6:  s->far_ = v; return 0;
    case 7:  if (crm == 0 && opc2 == 4) return EV_WFI;       /* wait for interrupt */
             return 0;                                       /* cache / write-buffer ops: no cache modelled */
    case 8:  tlb_flush(s); return 0;                         /* any TLB invalidate = flush all (always safe) */
    case 13: s->pid = v; return 0;
    default: s->cp15[(crn << 7) | (crm << 3) | opc2] = v; return 0;
    }
}
/* MCR/MRC p15. Returns an event or 0. */
static int cp15_xfer(u5cpu *s, uint32_t ins, uint32_t pc_read)
{
    uint32_t opc1 = (ins >> 21) & 7, crn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
    uint32_t opc2 = (ins >> 5) & 7, crm = ins & 15;
    if (!is_priv(s) || opc1) return EV_UND;
    if (ins & (1u << 20)) {
        uint32_t v = cp15_read(s, crn, crm, opc2);
        if (rd == 15) { s->nf = v >> 31; s->zf = (v >> 30) & 1; s->cf = (v >> 29) & 1; s->vf = (v >> 28) & 1; }
        else s->r[rd] = v;
        return 0;
    }
    return cp15_write(s, crn, crm, opc2, rd == 15 ? pc_read : s->r[rd]);
}

/* ------------------------------------------------------------------ ARM state */
static int exec_arm(u5cpu *s, uint32_t pc)
{
    uint32_t *r = s->r;
    uint32_t ins = fetch32(s, pc), cc;
    if (s->ev) return s->ev;
    r[15] = pc + 4;
#define RV(i) ((i) == 15 ? pc + 8 : r[i])
#define CHK() do { if (s->ev) return s->ev; } while (0)
    cc = ins >> 28;
    if (cc == 0xF) {
        if ((ins & 0xFE000000u) == 0xFA000000u) {                    /* BLX imm */
            int32_t off = ((int32_t)(ins << 8) >> 6) | (int32_t)((ins >> 23) & 2);
            r[14] = pc + 4; s->thumb = 1; r[15] = (pc + 8 + off) & ~1u;
            return 0;
        }
        if ((ins & 0xFD70F000u) == 0xF550F000u) return 0;           /* PLD */
        return EV_UND;
    }
    if (cc != 0xE && !cond(s, cc)) return 0;

    switch ((ins >> 25) & 7) {
    case 0: case 1: {
        if (!(ins & 0x02000000u) && (ins & 0x90) == 0x90) {
            uint32_t sh = (ins >> 5) & 3;
            if (sh == 0) {
                uint32_t rd = (ins >> 16) & 15, rn = (ins >> 12) & 15, rs = (ins >> 8) & 15, rm = ins & 15;
                if ((ins & 0x0FC000F0u) == 0x00000090u) {            /* MUL / MLA */
                    uint32_t res = r[rm] * r[rs];
                    if (ins & (1u << 21)) res += r[rn];
                    r[rd] = res;
                    if (ins & (1u << 20)) set_nz(s, res);
                    return 0;
                }
                if ((ins & 0x0F8000F0u) == 0x00800090u) {            /* UMULL UMLAL SMULL SMLAL */
                    uint64_t res;
                    if (ins & (1u << 22)) res = (uint64_t)((int64_t)(int32_t)r[rm] * (int32_t)r[rs]);
                    else res = (uint64_t)r[rm] * r[rs];
                    if (ins & (1u << 21)) res += ((uint64_t)r[rd] << 32) | r[rn];
                    r[rn] = (uint32_t)res; r[rd] = (uint32_t)(res >> 32);
                    if (ins & (1u << 20)) { s->nf = (uint32_t)(res >> 63); s->zf = res == 0; }
                    return 0;
                }
                if ((ins & 0x0FB00FF0u) == 0x01000090u) {            /* SWP / SWPB */
                    uint32_t a = r[(ins >> 16) & 15], v;
                    if (ins & (1u << 22)) { v = RD8(a); CHK(); WR8(a, r[rm]); CHK(); }
                    else { v = ror32(RD32A(a), (a & 3) * 8); CHK(); WR32(a, r[rm]); CHK(); }
                    r[(ins >> 12) & 15] = v;
                    return 0;
                }
                return EV_UND;
            } else {                                                  /* halfword / signed / doubleword */
                uint32_t P = (ins >> 24) & 1, U = (ins >> 23) & 1, I = (ins >> 22) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1;
                uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
                uint32_t off = I ? (((ins >> 4) & 0xF0) | (ins & 15)) : r[ins & 15];
                uint32_t base = RV(rn), ea = U ? base + off : base - off, a = P ? ea : base, v;
                if (L) {
                    if (sh == 1) v = RD16(a);
                    else if (sh == 2) v = (uint32_t)(int32_t)(int8_t)RD8(a);
                    else v = (uint32_t)(int32_t)(int16_t)RD16(a);
                    CHK();
                    if (!P || W) r[rn] = ea;
                    r[rd] = v;
                } else if (sh == 1) {
                    WR16(a, RV(rd)); CHK();
                    if (!P || W) r[rn] = ea;
                } else if (sh == 2) {                                 /* LDRD */
                    uint32_t v0, v1;
                    if (rd & 1 || rd == 14) return EV_UND;
                    v0 = RD32A(a); CHK(); v1 = RD32A((a & ~3u) + 4); CHK();
                    if (!P || W) r[rn] = ea;
                    r[rd] = v0; r[rd + 1] = v1;
                } else {                                              /* STRD */
                    if (rd & 1 || rd == 14) return EV_UND;
                    WR32(a, r[rd]); CHK(); WR32((a & ~3u) + 4, r[rd + 1]); CHK();
                    if (!P || W) r[rn] = ea;
                }
                return 0;
            }
        }
        if (!(ins & 0x02000000u) && (ins & 0x0F900000u) == 0x01000000u) {   /* miscellaneous, opcode 10xx with S=0 */
            if ((ins & 0x0FBF0FFFu) == 0x010F0000u) {                 /* MRS */
                r[(ins >> 12) & 15] = (ins & (1u << 22)) ? *spsr_ptr(s) : get_cpsr(s);
                return 0;
            }
            if ((ins & 0x0FB0FFF0u) == 0x0120F000u) {                 /* MSR reg */
                uint32_t v = r[ins & 15], fm = (ins >> 16) & 15;
                if (ins & (1u << 22)) {
                    uint32_t m = ((fm & 8) ? 0xFF000000u : 0) | ((fm & 4) ? 0x00FF0000u : 0) |
                                 ((fm & 2) ? 0x0000FF00u : 0) | ((fm & 1) ? 0x000000FFu : 0);
                    uint32_t *p = spsr_ptr(s); *p = (*p & ~m) | (v & m);
                } else set_cpsr_masked(s, v, fm);
                return 0;
            }
            if ((ins & 0x0FFFFFD0u) == 0x012FFF10u) {                 /* BX / BLX reg */
                uint32_t t = RV(ins & 15);
                if (ins & 0x20) r[14] = pc + 4;
                set_pc_iw(s, t);
                return 0;
            }
            if ((ins & 0x0FFF0FF0u) == 0x016F0F10u) {                 /* CLZ */
                uint32_t v = r[ins & 15], n = 0;
                if (v == 0) n = 32; else while (!(v & 0x80000000u)) { v <<= 1; n++; }
                r[(ins >> 12) & 15] = n;
                return 0;
            }
            if ((ins & 0xFFF000F0u) == 0xE1200070u) { s->ifsr = 0x2; return EV_PABT; }    /* BKPT */
            if ((ins & 0x0F900FF0u) == 0x01000050u) {                 /* QADD QSUB QDADD QDSUB */
                int32_t m = (int32_t)r[ins & 15], n = (int32_t)r[(ins >> 16) & 15], res;
                uint32_t op = (ins >> 21) & 3;
                if (op & 2) n = sat_add(s, n, n);
                res = (op & 1) ? sat_sub(s, m, n) : sat_add(s, m, n);
                r[(ins >> 12) & 15] = (uint32_t)res;
                return 0;
            }
            if ((ins & 0x0F900090u) == 0x01000080u) {                 /* SMLAxy SMLAWy SMULWy SMULxy SMLALxy */
                uint32_t rd = (ins >> 16) & 15, rn = (ins >> 12) & 15, rs = (ins >> 8) & 15, rm = ins & 15;
                uint32_t op = (ins >> 21) & 3, x = (ins >> 5) & 1, y = (ins >> 6) & 1;
                int32_t sy = (int16_t)(y ? (r[rs] >> 16) : r[rs]);
                if (op == 1) {
                    int32_t p = (int32_t)(((int64_t)(int32_t)r[rm] * sy) >> 16);
                    if (x) r[rd] = (uint32_t)p;
                    else { int64_t t = (int64_t)p + (int32_t)r[rn]; if (t != (int32_t)t) s->qf = 1; r[rd] = (uint32_t)t; }
                } else {
                    int32_t sx = (int16_t)(x ? (r[rm] >> 16) : r[rm]), p = sx * sy;
                    if (op == 3) r[rd] = (uint32_t)p;
                    else if (op == 0) { int64_t t = (int64_t)p + (int32_t)r[rn]; if (t != (int32_t)t) s->qf = 1; r[rd] = (uint32_t)t; }
                    else {
                        uint64_t acc = (((uint64_t)r[rd] << 32) | r[rn]) + (uint64_t)(int64_t)p;
                        r[rn] = (uint32_t)acc; r[rd] = (uint32_t)(acc >> 32);
                    }
                }
                return 0;
            }
            return EV_UND;
        }
        if ((ins & 0x0FB00000u) == 0x03200000u) {                     /* MSR imm */
            uint32_t v = ror32(ins & 0xFF, ((ins >> 8) & 15) * 2), fm = (ins >> 16) & 15;
            if (ins & (1u << 22)) {
                uint32_t m = ((fm & 8) ? 0xFF000000u : 0) | ((fm & 4) ? 0x00FF0000u : 0) |
                             ((fm & 2) ? 0x0000FF00u : 0) | ((fm & 1) ? 0x000000FFu : 0);
                uint32_t *p = spsr_ptr(s); *p = (*p & ~m) | (v & m);
            } else set_cpsr_masked(s, v, fm);
            return 0;
        }
        if ((ins & 0x0FB00000u) == 0x03000000u) return EV_UND;
        {   /* data processing */
            uint32_t opc = (ins >> 21) & 15, S = (ins >> 20) & 1;
            uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15;
            uint32_t op2, a = RV(rn), res = 0, co, c, v, write = 1;
            if (ins & 0x02000000u) {
                uint32_t rot = ((ins >> 8) & 15) * 2;
                op2 = ror32(ins & 0xFF, rot);
                co = rot ? (op2 >> 31) : s->cf;
            } else if (ins & 0x10) {
                uint32_t rm = ins & 15, rs = (ins >> 8) & 15;
                uint32_t vm = rm == 15 ? pc + 12 : r[rm];
                if (rn == 15) a = pc + 12;
                op2 = shifter(s, vm, (ins >> 5) & 3, r[rs] & 0xFF, 0, &co);
            } else {
                op2 = shifter(s, RV(ins & 15), (ins >> 5) & 3, (ins >> 7) & 31, 1, &co);
            }
            c = co; v = s->vf;
            switch (opc) {
            case 0x0: res = a & op2; break;
            case 0x1: res = a ^ op2; break;
            case 0x2: res = awc(a, ~op2, 1, &c, &v); break;
            case 0x3: res = awc(op2, ~a, 1, &c, &v); break;
            case 0x4: res = awc(a, op2, 0, &c, &v); break;
            case 0x5: res = awc(a, op2, s->cf, &c, &v); break;
            case 0x6: res = awc(a, ~op2, s->cf, &c, &v); break;
            case 0x7: res = awc(op2, ~a, s->cf, &c, &v); break;
            case 0x8: res = a & op2; write = 0; break;
            case 0x9: res = a ^ op2; write = 0; break;
            case 0xA: res = awc(a, ~op2, 1, &c, &v); write = 0; break;
            case 0xB: res = awc(a, op2, 0, &c, &v); write = 0; break;
            case 0xC: res = a | op2; break;
            case 0xD: res = op2; break;
            case 0xE: res = a & ~op2; break;
            default:  res = ~op2; break;
            }
            if (S && rd == 15 && write) {                             /* exception return: CPSR = SPSR */
                set_cpsr_all(s, *spsr_ptr(s));
                r[15] = res & (s->thumb ? ~1u : ~3u);
                return 0;
            }
            if (S) { set_nz(s, res); s->cf = c; s->vf = v; }
            if (write) { if (rd == 15) r[15] = res & ~3u; else r[rd] = res; }
            return 0;
        }
    }
    case 2: case 3: {                                                 /* LDR / STR / LDRB / STRB */
        uint32_t P = (ins >> 24) & 1, U = (ins >> 23) & 1, B = (ins >> 22) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1;
        uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15, off, base, ea, a;
        if (ins & 0x02000000u) {
            uint32_t co;
            if (ins & 0x10) return EV_UND;
            off = shifter(s, RV(ins & 15), (ins >> 5) & 3, (ins >> 7) & 31, 1, &co);
        } else off = ins & 0xFFF;
        base = RV(rn); ea = U ? base + off : base - off; a = P ? ea : base;
        if (L) {
            uint32_t v = B ? RD8(a) : ror32(RD32A(a), (a & 3) * 8);
            CHK();
            if (!P || W) r[rn] = ea;
            if (rd == 15) set_pc_iw(s, v); else r[rd] = v;
        } else {
            uint32_t v = RV(rd);
            if (B) WR8(a, v); else WR32(a, v);
            CHK();
            if (!P || W) r[rn] = ea;
        }
        return 0;
    }
    case 4: {                                                         /* LDM / STM */
        uint32_t P = (ins >> 24) & 1, U = (ins >> 23) & 1, Sb = (ins >> 22) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1;
        uint32_t rn = (ins >> 16) & 15, list = ins & 0xFFFF, cnt = popcount16(list), base = r[rn], a, wb, i;
        uint32_t tmp[16];
        if (list == 0) return 0;
        if (U) { a = base + (P ? 4 : 0); wb = base + 4 * cnt; }
        else   { a = base - 4 * cnt + (P ? 0 : 4); wb = base - 4 * cnt; }
        if (L) {
            for (i = 0; i < 16; i++) if (list & (1u << i)) { tmp[i] = RD32A(a); CHK(); a += 4; }
            if (W) r[rn] = wb;
            if (Sb && (list & 0x8000)) {                              /* LDM with pc and ^: CPSR = SPSR */
                for (i = 0; i < 15; i++) if (list & (1u << i)) r[i] = tmp[i];
                set_cpsr_all(s, *spsr_ptr(s));
                r[15] = tmp[15] & (s->thumb ? ~1u : ~3u);
                return 0;
            }
            for (i = 0; i < 15; i++) if (list & (1u << i)) { if (Sb) ureg_set(s, (int)i, tmp[i]); else r[i] = tmp[i]; }
            if (list & 0x8000) set_pc_iw(s, tmp[15]);
        } else {
            for (i = 0; i < 16; i++) if (list & (1u << i)) {
                uint32_t v = i == 15 ? pc + 8 : Sb ? ureg_get(s, (int)i) : r[i];
                if (i == rn && W && (list & ((1u << rn) - 1))) v = wb;
                WR32(a, v); CHK(); a += 4;
            }
            if (W) r[rn] = wb;
        }
        return 0;
    }
    case 5: {                                                         /* B / BL */
        int32_t off = (int32_t)(ins << 8) >> 6;
        if (ins & (1u << 24)) r[14] = pc + 4;
        r[15] = pc + 8 + off;
        return 0;
    }
    case 6: return EV_UND;                                            /* LDC / STC */
    default:
        if (ins & (1u << 24)) return EV_SWI;
        if (((ins >> 8) & 15) == 15 && (ins & 0x10)) return cp15_xfer(s, ins, pc + 8);
        return EV_UND;
    }
#undef RV
}

/* ------------------------------------------------------------------ Thumb state */
static int exec_thumb(u5cpu *s, uint32_t pc)
{
    uint32_t *r = s->r;
    uint32_t h = fetch16(s, pc);
    if (s->ev) return s->ev;
    r[15] = pc + 2;
#define TV(i) ((i) == 15 ? pc + 4 : r[i])
    switch (h >> 11) {
    case 0: case 1: case 2: {                                         /* shift by immediate */
        uint32_t co, res = shifter(s, r[(h >> 3) & 7], h >> 11, (h >> 6) & 31, 1, &co);
        s->cf = co; set_nz(s, res); r[h & 7] = res;
        return 0;
    }
    case 3: {                                                         /* ADD / SUB register or imm3 */
        uint32_t rn = r[(h >> 3) & 7], op2 = (h & 0x400) ? (h >> 6) & 7 : r[(h >> 6) & 7], c, v, res;
        res = (h & 0x200) ? awc(rn, ~op2, 1, &c, &v) : awc(rn, op2, 0, &c, &v);
        set_nz(s, res); s->cf = c; s->vf = v; r[h & 7] = res;
        return 0;
    }
    case 4: r[(h >> 8) & 7] = h & 0xFF; set_nz(s, h & 0xFF); return 0;
    case 5: { uint32_t c, v, res = awc(r[(h >> 8) & 7], ~(h & 0xFFu), 1, &c, &v); set_nz(s, res); s->cf = c; s->vf = v; return 0; }
    case 6: { uint32_t c, v, rd = (h >> 8) & 7, res = awc(r[rd], h & 0xFF, 0, &c, &v); set_nz(s, res); s->cf = c; s->vf = v; r[rd] = res; return 0; }
    case 7: { uint32_t c, v, rd = (h >> 8) & 7, res = awc(r[rd], ~(h & 0xFFu), 1, &c, &v); set_nz(s, res); s->cf = c; s->vf = v; r[rd] = res; return 0; }
    case 8:
        if (!(h & 0x400)) {                                           /* ALU operations */
            uint32_t rd = h & 7, rm = (h >> 3) & 7, a = r[rd], b = r[rm], res = 0, c = s->cf, v = s->vf, co, write = 1;
            switch ((h >> 6) & 15) {
            case 0x0: res = a & b; break;
            case 0x1: res = a ^ b; break;
            case 0x2: res = shifter(s, a, 0, b & 0xFF, 0, &co); c = co; break;
            case 0x3: res = shifter(s, a, 1, b & 0xFF, 0, &co); c = co; break;
            case 0x4: res = shifter(s, a, 2, b & 0xFF, 0, &co); c = co; break;
            case 0x5: res = awc(a, b, s->cf, &c, &v); break;
            case 0x6: res = awc(a, ~b, s->cf, &c, &v); break;
            case 0x7: res = shifter(s, a, 3, b & 0xFF, 0, &co); c = co; break;
            case 0x8: res = a & b; write = 0; break;
            case 0x9: res = awc(0, ~b, 1, &c, &v); break;
            case 0xA: res = awc(a, ~b, 1, &c, &v); write = 0; break;
            case 0xB: res = awc(a, b, 0, &c, &v); write = 0; break;
            case 0xC: res = a | b; break;
            case 0xD: res = a * b; break;
            case 0xE: res = a & ~b; break;
            default:  res = ~b; break;
            }
            set_nz(s, res); s->cf = c; s->vf = v;
            if (write) r[rd] = res;
            return 0;
        } else {                                                      /* hi-register ops / BX */
            uint32_t rd = ((h >> 4) & 8) | (h & 7), rm = (h >> 3) & 15, b = TV(rm);
            switch ((h >> 8) & 3) {
            case 0: { uint32_t res = TV(rd) + b; if (rd == 15) r[15] = res & ~1u; else r[rd] = res; return 0; }
            case 1: { uint32_t c, v, res = awc(TV(rd), ~b, 1, &c, &v); set_nz(s, res); s->cf = c; s->vf = v; return 0; }
            case 2: if (rd == 15) r[15] = b & ~1u; else r[rd] = b; return 0;
            default:
                if (h & 0x80) r[14] = (pc + 2) | 1;                   /* BLX reg */
                set_pc_iw(s, b);
                return 0;
            }
        }
    case 9: {                                                         /* LDR pc-relative */
        uint32_t a = ((pc + 4) & ~3u) + (h & 0xFF) * 4, v = RD32A(a);
        CHK(); r[(h >> 8) & 7] = v; return 0;
    }
    case 10: case 11: {                                               /* load/store register offset */
        uint32_t rd = h & 7, a = r[(h >> 3) & 7] + r[(h >> 6) & 7], v;
        switch ((h >> 9) & 7) {
        case 0: WR32(a, r[rd]); CHK(); return 0;
        case 1: WR16(a, r[rd]); CHK(); return 0;
        case 2: WR8(a, r[rd]); CHK(); return 0;
        case 3: v = (uint32_t)(int32_t)(int8_t)RD8(a); break;
        case 4: v = ror32(RD32A(a), (a & 3) * 8); break;
        case 5: v = RD16(a); break;
        case 6: v = RD8(a); break;
        default: v = (uint32_t)(int32_t)(int16_t)RD16(a); break;
        }
        CHK(); r[rd] = v; return 0;
    }
    case 12: { uint32_t a = r[(h >> 3) & 7] + ((h >> 6) & 31) * 4; WR32(a, r[h & 7]); CHK(); return 0; }
    case 13: { uint32_t a = r[(h >> 3) & 7] + ((h >> 6) & 31) * 4, v = ror32(RD32A(a), (a & 3) * 8); CHK(); r[h & 7] = v; return 0; }
    case 14: { uint32_t a = r[(h >> 3) & 7] + ((h >> 6) & 31); WR8(a, r[h & 7]); CHK(); return 0; }
    case 15: { uint32_t a = r[(h >> 3) & 7] + ((h >> 6) & 31), v = RD8(a); CHK(); r[h & 7] = v; return 0; }
    case 16: { uint32_t a = r[(h >> 3) & 7] + ((h >> 6) & 31) * 2; WR16(a, r[h & 7]); CHK(); return 0; }
    case 17: { uint32_t a = r[(h >> 3) & 7] + ((h >> 6) & 31) * 2, v = RD16(a); CHK(); r[h & 7] = v; return 0; }
    case 18: { uint32_t a = r[13] + (h & 0xFF) * 4; WR32(a, r[(h >> 8) & 7]); CHK(); return 0; }
    case 19: { uint32_t a = r[13] + (h & 0xFF) * 4, v = ror32(RD32A(a), (a & 3) * 8); CHK(); r[(h >> 8) & 7] = v; return 0; }
    case 20: r[(h >> 8) & 7] = ((pc + 4) & ~3u) + (h & 0xFF) * 4; return 0;
    case 21: r[(h >> 8) & 7] = r[13] + (h & 0xFF) * 4; return 0;
    case 22: case 23:
        if ((h & 0xFF00) == 0xB000) {                                 /* ADD/SUB SP, #imm7 */
            if (h & 0x80) r[13] -= (h & 0x7F) * 4; else r[13] += (h & 0x7F) * 4;
            return 0;
        }
        if ((h & 0xF600) == 0xB400) {                                 /* PUSH / POP */
            uint32_t list = h & 0xFF, R = (h >> 8) & 1, cnt = popcount16(list) + R, sp = r[13], a, i;
            if (!(h & 0x800)) {                                       /* PUSH */
                a = sp - 4 * cnt;
                for (i = 0; i < 8; i++) if (list & (1u << i)) { WR32(a, r[i]); CHK(); a += 4; }
                if (R) { WR32(a, r[14]); CHK(); }
                r[13] = sp - 4 * cnt;
            } else {                                                  /* POP */
                uint32_t tmp[9], pcv = 0;
                a = sp;
                for (i = 0; i < 8; i++) if (list & (1u << i)) { tmp[i] = RD32A(a); CHK(); a += 4; }
                if (R) { pcv = RD32A(a); CHK(); }
                for (i = 0; i < 8; i++) if (list & (1u << i)) r[i] = tmp[i];
                r[13] = sp + 4 * cnt;
                if (R) set_pc_iw(s, pcv);
            }
            return 0;
        }
        if ((h & 0xFF00) == 0xBE00) { s->ifsr = 0x2; return EV_PABT; }    /* BKPT */
        return EV_UND;
    case 24: case 25: {                                               /* STMIA / LDMIA */
        uint32_t rn = (h >> 8) & 7, list = h & 0xFF, a = r[rn], i, cnt = popcount16(list), tmp[8];
        if (list == 0) return EV_UND;
        if (h & 0x800) {
            for (i = 0; i < 8; i++) if (list & (1u << i)) { tmp[i] = RD32A(a); CHK(); a += 4; }
            if (!(list & (1u << rn))) r[rn] += 4 * cnt;
            for (i = 0; i < 8; i++) if (list & (1u << i)) r[i] = tmp[i];
        } else {
            for (i = 0; i < 8; i++) if (list & (1u << i)) { WR32(a, r[i]); CHK(); a += 4; }
            r[rn] += 4 * cnt;
        }
        return 0;
    }
    case 26: case 27: {                                               /* conditional branch / SWI */
        uint32_t c = (h >> 8) & 15;
        if (c == 15) return EV_SWI;
        if (c == 14) return EV_UND;
        if (cond(s, c)) r[15] = pc + 4 + (uint32_t)((int32_t)(int8_t)(h & 0xFF) * 2);
        return 0;
    }
    case 28: r[15] = pc + 4 + (uint32_t)(((int32_t)(h << 21) >> 20)); return 0;
    case 29:                                                          /* BLX suffix */
        if (h & 1) return EV_UND;
        { uint32_t t = (r[14] + ((h & 0x7FF) << 1)) & ~3u; r[14] = (pc + 2) | 1; s->thumb = 0; r[15] = t; }
        return 0;
    case 30: r[14] = pc + 4 + (uint32_t)(((int32_t)(h << 21) >> 21) * 4096); return 0;   /* BL prefix */
    default:                                                          /* BL suffix */
        { uint32_t t = r[14] + ((h & 0x7FF) << 1); r[14] = (pc + 2) | 1; r[15] = t & ~1u; }
        return 0;
    }
#undef TV
}

/* ------------------------------------------------------------------ run loop */
static inline int hle_hit(const u5cpu *s, uint32_t pc)
{
    uint32_t k = (pc >> 1) & 0xFFFF;
    return (s->hle_bits[k >> 3] >> (k & 7)) & 1;
}

#include "u5fast.h"

int u5_run(u5cpu *s, uint64_t max)
{
    s->stop_req = 0;
    if (s->stop_pc == 0xFFFFFFFFu && !s->reference) return run_fast(s, max);
    /* the reference: one instruction at a time, everything looked at anew */
    while (max && !s->stop_req) {
        uint32_t pc;
        int ev;
        if (s->irq_line && !s->imask) { take_exc(s, EV_IRQ, s->r[15] + 4); max--; s->icount++; continue; }
        pc = s->r[15];
        if (pc == s->stop_pc && pc != 0xFFFFFFFFu) return U5_STOP_PC;
        if (s->hle_cnt && s->hle && hle_hit(s, pc) && s->hle(s, pc, s->hle_ud)) { max--; s->icount++; continue; }
        max--; s->icount++;
        s->ev = 0;
        ev = s->thumb ? exec_thumb(s, pc) : exec_arm(s, pc);
        if (!ev) continue;
        switch (ev) {
        case EV_UND:  take_exc(s, EV_UND,  pc + (s->thumb ? 2 : 4)); break;
        case EV_SWI:  take_exc(s, EV_SWI,  pc + (s->thumb ? 2 : 4)); break;
        case EV_PABT: take_exc(s, EV_PABT, pc + 4); break;
        case EV_DABT: take_exc(s, EV_DABT, pc + 8); break;
        case EV_WFI:  return U5_STOP_WFI;
        default:      s->r[15] = pc; s->icount--; return U5_STOP_BUSERR;
        }
    }
    return U5_STOP_COUNT;
}

/* ------------------------------------------------------------------ API */
u5cpu *u5_new(void)
{
    u5cpu *s = (u5cpu *)calloc(1, sizeof *s);
    if (s) { s->stop_pc = 0xFFFFFFFFu; s->cur = NOPAGE; u5_reset(s); }
    return s;
}
void u5_free(u5cpu *s)
{
    int th; u5op *p;
    if (!s) return;
    s->cur = NOPAGE; code_drop_all(s);
    for (th = 0; th < 2; th++) while ((p = s->spare[th]) != 0) { memcpy((void *)&s->spare[th], (void *)p, sizeof(void *)); free(p); }
    free(s->code); free(s);
}
void u5_reset(u5cpu *s)
{
    memset(s->r, 0, sizeof s->r);
    s->nf = s->zf = s->cf = s->vf = s->qf = 0;
    s->thumb = 0; s->imask = 1; s->fmask = 1; s->mode = 0x13;
    memset(s->b_sp, 0, sizeof s->b_sp); memset(s->b_lr, 0, sizeof s->b_lr); memset(s->b_spsr, 0, sizeof s->b_spsr);
    s->sctlr = 0x00090078u; s->ttbr = 0; s->dacr = 0; s->fsr = s->ifsr = s->far_ = s->pid = 0;
    memset(s->cp15, 0, sizeof s->cp15);
    s->irq_line = 0; s->ev = 0;
    tlb_flush(s);
}
int u5_map_ram(u5cpu *s, uint32_t base, uint32_t size, uint8_t *ptr)
{
    u5code *c;
    if (s->nreg >= 8 || (size & 0x3FF) || (base & 0x3FF)) return -1;
    c = (u5code *)realloc(s->code, (s->npg + (size >> 10)) * sizeof *c); if (!c) return -1;
    memset(c + s->npg, 0, (size >> 10) * sizeof *c); s->code = c; s->reg[s->nreg].pg = s->npg; s->npg += size >> 10;
    s->reg[s->nreg].base = base; s->reg[s->nreg].size = size; s->reg[s->nreg].ptr = ptr; s->nreg++;
    tlb_flush(s);
    return 0;
}
void u5_set_mmio(u5cpu *s, u5_mmio_read_fn rd, u5_mmio_write_fn wr, void *ud) { s->mmio_rd = rd; s->mmio_wr = wr; s->mmio_ud = ud; }
void u5_set_hle(u5cpu *s, u5_hle_fn fn, void *ud) { s->hle = fn; s->hle_ud = ud; code_drop_all(s); }
void u5_hle_add(u5cpu *s, uint32_t pc) { uint32_t k = (pc >> 1) & 0xFFFF; s->hle_bits[k >> 3] |= (uint8_t)(1u << (k & 7)); s->hle_cnt++; code_drop_all(s); }
void u5_hle_clear(u5cpu *s) { memset(s->hle_bits, 0, sizeof s->hle_bits); s->hle_cnt = 0; code_drop_all(s); }
void u5_set_reference(u5cpu *s, int on) { s->reference = on; }
void u5_set_stop_pc(u5cpu *s, uint32_t pc) { s->stop_pc = pc; }
void u5_irq(u5cpu *s, int level) { s->irq_line = level; }
uint64_t u5_icount(const u5cpu *s) { return s->icount; }
uint32_t u5_get_reg(const u5cpu *s, int i) { return s->r[i & 15]; }
void u5_set_reg(u5cpu *s, int i, uint32_t v) { s->r[i & 15] = v; }
uint32_t u5_get_cpsr(const u5cpu *s) { return get_cpsr(s); }
void u5_set_cpsr(u5cpu *s, uint32_t v) { set_cpsr_all(s, v); }
uint32_t u5_get_spsr(const u5cpu *s) { int b = bank_of(s->mode); return b ? s->b_spsr[b] : 0; }
void u5_set_spsr(u5cpu *s, uint32_t v) { int b = bank_of(s->mode); if (b) s->b_spsr[b] = v; }
uint32_t u5_get_cp15(const u5cpu *s, int crn, int crm, int opc2) { return cp15_read((u5cpu *)s, (uint32_t)crn, (uint32_t)crm, (uint32_t)opc2); }
void u5_set_cp15(u5cpu *s, int crn, int crm, int opc2, uint32_t v) { cp15_write(s, (uint32_t)crn, (uint32_t)crm, (uint32_t)opc2, v); }
uint32_t u5_bus_addr(const u5cpu *s) { return s->bus_addr; }
uint32_t u5_exc_count(const u5cpu *s, int kind) { return (kind >= 0 && kind < 8) ? s->exc_count[kind] : 0; }
void u5_tlb_flush(u5cpu *s) { tlb_flush(s); }
void u5_request_stop(u5cpu *s) { s->stop_req = 1; }
void u5_branch(u5cpu *s, uint32_t a)             /* BX-style: bit 0 selects Thumb */
{
    s->thumb = a & 1;
    s->r[15] = a & (s->thumb ? ~1u : ~3u);
}
int u5_va2pa(u5cpu *s, uint32_t va, uint32_t *pa)  /* table walk only: access permissions are ignored */
{
    u5tlb *e = tlb_get(s, va);
    if (!e) return 0;
    *pa = e->pbase | (va & 0x3FF);
    return 1;
}
int u5_mmu_on(const u5cpu *s) { return (int)(s->sctlr & 1); }

/* Snapshot: every architectural field goes through one callback in a fixed order, so saving and loading
 * (io copies p<->stream) can never disagree. Host-side wiring (RAM regions, MMIO and HLE hooks) is not part of it. */
void u5_state_io(u5cpu *s, u5_io_fn io, void *ctx, int loading)
{
    #define F(x) io(ctx, &(x), sizeof(x))
    F(s->r); F(s->nf); F(s->zf); F(s->cf); F(s->vf); F(s->qf);
    F(s->thumb); F(s->imask); F(s->fmask); F(s->mode);
    F(s->b_sp); F(s->b_lr); F(s->b_spsr); F(s->usr_r8_12); F(s->fiq_r8_12);
    F(s->sctlr); F(s->ttbr); F(s->dacr); F(s->fsr); F(s->ifsr); F(s->far_); F(s->pid);
    F(s->cp15); F(s->irq_line); F(s->stop_pc); F(s->icount);
    F(s->bus_addr); F(s->tf_status); F(s->tf_dom); F(s->exc_count);
    #undef F
    if (loading) { code_drop_all(s); tlb_flush(s); s->ev = 0; s->stop_req = 0; }
}
