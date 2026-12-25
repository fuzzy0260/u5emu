/* u5fast - the fast way through u5_run(), part of u5cpu.c (not a header for anyone else).
 *
 * Every instruction is decoded once into a small record (u5op) that names the piece of code to run and its operands.
 * Records live in arrays per 1 KiB page of memory, one for ARM and one for Thumb code, and are thrown away when the
 * memory they came from is written. Only common instructions have a record of their own. Everything else, and every
 * memory access that is not plain RAM already seen by the MMU, goes to exec_arm()/exec_thumb(): the reference.
 * Results, instruction counts and the moment of every interrupt are the same as with the reference alone.
 */
#if defined(__GNUC__) || defined(__clang__)
#define THREADED 1
#define NOINLINE __attribute__((noinline))
#define CTZ(x) ((uint32_t)__builtin_ctz(x))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#include <intrin.h>
#define THREADED 0
#define NOINLINE __declspec(noinline)
static __forceinline uint32_t CTZ(uint32_t x) { unsigned long i; _BitScanForward(&i, x); return i; }
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#endif

/* ------------------------------------------------------------------ the list of record types */
#define KINDS(X, op) X(op##_I) X(op##_R) X(op##_LSL) X(op##_LSR) X(op##_ASR) X(op##_ROR) X(op##_RS)
#define ADDRS(X, op) X(op##_I) X(op##_PRE) X(op##_POST) X(op##_RL) X(op##_RG)
#define CONDS(X, op) X(op##_EQ) X(op##_NE) X(op##_CS) X(op##_CC) X(op##_MI) X(op##_PL) X(op##_VS) X(op##_VC) \
                     X(op##_HI) X(op##_LS) X(op##_GE) X(op##_LT) X(op##_GT) X(op##_LE)
#define ALL_OPS(X) X(DECODE) X(SLOW) X(HLE) X(PAGE_END) X(NOP) \
    KINDS(X, AND) KINDS(X, EOR) KINDS(X, SUB) KINDS(X, RSB) KINDS(X, ADD) KINDS(X, ADC) KINDS(X, SBC) KINDS(X, RSC) \
    KINDS(X, TST) KINDS(X, TEQ) KINDS(X, CMP) KINDS(X, CMN) KINDS(X, ORR) KINDS(X, MOV) KINDS(X, BIC) KINDS(X, MVN) \
    KINDS(X, ANDS) KINDS(X, EORS) KINDS(X, SUBS) KINDS(X, RSBS) KINDS(X, ADDS) KINDS(X, ADCS) KINDS(X, SBCS) KINDS(X, RSCS) \
    KINDS(X, ORRS) KINDS(X, MOVS) KINDS(X, BICS) KINDS(X, MVNS) \
    ADDRS(X, LDR) ADDRS(X, LDRB) ADDRS(X, LDRH) ADDRS(X, LDRSB) ADDRS(X, LDRSH) ADDRS(X, STR) ADDRS(X, STRB) ADDRS(X, STRH) \
    X(LDRL) X(LDRLPC) X(LDRPC) X(LDRPCP) X(MRS) X(MSR) X(LDRD) X(STRD) X(LDM) X(LDMPC) X(STM) X(ADR) \
    X(MUL) X(MLA) X(MULS) X(MLAS) X(UMULL) X(UMLAL) X(SMULL) X(SMLAL) X(SMXY) X(CLZ) \
    X(B_IN) X(B_OUT) X(BL) X(BLXI) X(BXR) X(BLXR) X(JMPR) X(TBL) X(TBLX) CONDS(X, B) CONDS(X, IF)
#define X_ENUM(n) O_##n,
enum { ALL_OPS(X_ENUM) O_COUNT };

/* ------------------------------------------------------------------ pages of records */
static u5op *ops_new(u5cpu *s, int th)
{
    u5op *p = s->spare[th]; uint32_t n = 256u << th;
    if (p) { memcpy((void *)&s->spare[th], (void *)p, sizeof(void *)); memset(p, 0, sizeof *p); }      /* a spare array is all DECODE but for the link */
    else if (!(p = (u5op *)calloc(n + 1, sizeof *p))) return 0;
    p[n].h = s->h_end;
    return p;
}
static void ops_free(u5cpu *s, int th, u5op *p)
{
    memset(p, 0, (256u << th) * sizeof *p); memcpy((void *)p, (void *)&s->spare[th], sizeof(void *)); s->spare[th] = p;
}
/* Forget the records of a page. The page being run keeps its (now empty) arrays: run_fast() points into them. */
static void code_drop(u5cpu *s, uint32_t pg)
{
    int th;
    for (th = 0; th < 2; th++) {
        u5op *p = s->code[pg].ops[th]; if (!p) continue;
        if (pg == s->cur) memset(p, 0, (256u << th) * sizeof *p);
        else { ops_free(s, th, p); s->code[pg].ops[th] = 0; }
    }
    if (pg != s->cur) memset(s->xt, 0xFF, sizeof s->xt);
    s->code[pg].quiet = 0;
}
static void code_drop_all(u5cpu *s) { uint32_t i; for (i = 0; i < s->npg; i++) if (s->code[i].ops[0] || s->code[i].ops[1]) code_drop(s, i); }
/* n bytes at offset 'off' of a page that has records were written */
static void code_written(u5cpu *s, uint32_t pg, uint32_t off, uint32_t n)
{
    u5code *c = &s->code[pg]; uint32_t i, a = off >> 1, b = (off + n - 1) >> 1; int hit = 0;
    if (c->ops[1]) for (i = a; i <= b; i++) if (c->ops[1][i].h) { c->ops[1][i].h = 0; hit = 1; }
    if (c->ops[0]) for (i = a >> 1; i <= b >> 1; i++) if (c->ops[0][i].h) { c->ops[0][i].h = 0; hit = 1; }
    /* new code was loaded over the old, or the page is data by now: writing to it should be fast again */
    if (pg != s->cur && (hit || ++c->quiet > 200)) code_drop(s, pg);
}
void u5_ram_written(u5cpu *s, const uint8_t *host, uint32_t n)
{
    int i;
    for (i = 0; i < s->nreg && n; i++) if (host >= s->reg[i].ptr && host < s->reg[i].ptr + s->reg[i].size) {
        uint32_t off = (uint32_t)(host - s->reg[i].ptr);
        while (n && off < s->reg[i].size) {
            uint32_t pg = s->reg[i].pg + (off >> 10), k = 1024 - (off & 1023); if (k > n) k = n;
            if (s->code[pg].ops[0] || s->code[pg].ops[1]) code_written(s, pg, off & 1023, k);
            off += k; n -= k;
        }
        return;
    }
}
/* The records for the code at pc; 0 = the reference has to look at it (abort, not RAM, out of memory). */
static NOINLINE u5op *code_page(u5cpu *s, uint32_t pc, uint32_t th, u5xt *x)
{
    u5tlb *e = tlb_get(s, pc); u5code *c; uint32_t alias = (pc >> 10) & 127; int i;
    if (!e || !(e->perm & (is_priv(s) ? 1 : 4)) || !e->host) return 0;
    c = &s->code[e->pg];
    if (c->alias != alias) { for (i = 0; i < 2; i++) if (c->ops[i]) memset(c->ops[i], 0, (256u << i) * sizeof(u5op)); c->alias = (uint8_t)alias; memset(s->xt, 0xFF, sizeof s->xt); }    /* HLE addresses are virtual */
    if (!c->ops[th]) {
        u5op *p = ops_new(s, (int)th); if (!p) return 0;
        if (!c->ops[!th]) {                                  /* from now on writes to this page must be noticed */
            uint32_t k; for (k = 0; k < TLB_N * 2; k++) { u5ft *f = &s->ft[0][0] + k; if (f->wtag != NOTAG && f->add + ((uintptr_t)f->wtag << 10) == (uintptr_t)e->host) f->wtag = NOTAG; }
            c->quiet = 0;
        }
        c->ops[th] = p;
    }
    x->tag = pc >> 10; x->pg = e->pg; x->host = e->host; x->ops[0] = c->ops[0]; x->ops[1] = c->ops[1];
    return c->ops[th];
}

/* ------------------------------------------------------------------ decoding: fills the operands, returns the record type */
static const uint16_t dp_ids[2][16] = {
    { O_AND_I, O_EOR_I, O_SUB_I, O_RSB_I, O_ADD_I, O_ADC_I, O_SBC_I, O_RSC_I, 0, 0, 0, 0, O_ORR_I, O_MOV_I, O_BIC_I, O_MVN_I },
    { O_ANDS_I, O_EORS_I, O_SUBS_I, O_RSBS_I, O_ADDS_I, O_ADCS_I, O_SBCS_I, O_RSCS_I, O_TST_I, O_TEQ_I, O_CMP_I, O_CMN_I, O_ORRS_I, O_MOVS_I, O_BICS_I, O_MVNS_I } };
enum { K_I, K_R, K_LSL, K_LSR, K_ASR, K_ROR, K_RS };
enum { M_I, M_PRE, M_POST, M_RL, M_RG };

static int dec_ldm(u5op *o, uint32_t rn, uint32_t list, int L, int P, int U, int W)
{
    int n = (int)popcount16(list), start = U ? (P ? 1 : 0) : (P ? -n : 1 - n), wb = W ? (U ? n : -n) : 0;
    o->a = (uint8_t)rn; o->c = (uint8_t)(n * 4);
    o->imm = list | (uint32_t)(uint8_t)start << 16 | (uint32_t)(uint8_t)wb << 24;
    return L ? (list & 0x8000 ? O_LDMPC : O_LDM) : O_STM;
}
static int dec_arm(u5op *o, uint32_t ins, uint32_t off)      /* off: of the instruction in its page */
{
    uint32_t rn = (ins >> 16) & 15, rd = (ins >> 12) & 15, rs = (ins >> 8) & 15, rm = ins & 15;
    int P = (ins >> 24) & 1, U = (ins >> 23) & 1, W = (ins >> 21) & 1, L = (ins >> 20) & 1, t;
    o->a = (uint8_t)rd; o->b = (uint8_t)rn; o->c = (uint8_t)rm; o->d = (uint8_t)rs; o->imm = 0;
    if (ins >> 28 == 15) {
        if ((ins & 0xFE000000u) == 0xFA000000u) { o->imm = off + 8 + (uint32_t)(((int32_t)(ins << 8) >> 6) | (int32_t)((ins >> 23) & 2)); return O_BLXI; }
        return (ins & 0xFD70F000u) == 0xF550F000u ? O_NOP : O_SLOW;
    }
    switch ((ins >> 25) & 7) {
    case 0: case 1:
        if (!(ins & 0x02000000u) && (ins & 0x90) == 0x90) {
            uint32_t sh = (ins >> 5) & 3;
            if (sh == 0) {
                if (rn == 15 || rs == 15 || rm == 15) return O_SLOW;
                o->a = (uint8_t)rn; o->b = (uint8_t)rd;      /* multiplies keep Rd where others keep Rn */
                if ((ins & 0x0FC000F0u) == 0x90u) { if (W && rd == 15) return O_SLOW; return W ? (L ? O_MLAS : O_MLA) : (L ? O_MULS : O_MUL); }
                if ((ins & 0x0F8000F0u) == 0x00800090u && !L && rd != 15) return (ins & (1u << 22)) ? (W ? O_SMLAL : O_SMULL) : (W ? O_UMLAL : O_UMULL);
                return O_SLOW;
            } else {
                int I = (ins >> 22) & 1, m; uint32_t v = ((ins >> 4) & 0xF0) | rm;
                if (rn == 15 || rd == 15 || (!I && rm == 15)) return O_SLOW;
                if (!L && sh >= 2) {                         /* doubleword */
                    if (!I || !P || W || (rd & 1) || rd == 14) return O_SLOW;
                    o->imm = U ? v : 0u - v; return sh == 2 ? O_LDRD : O_STRD;
                }
                t = L ? (sh == 1 ? O_LDRH_I : sh == 2 ? O_LDRSB_I : O_LDRSH_I) : O_STRH_I;
                m = !P ? M_POST : W ? M_PRE : M_I;
                if (I) { o->imm = U ? v : 0u - v; return t + m; }
                if (P && !W && U) { o->d = 0; return t + M_RL; }
                o->d = (uint8_t)(U ? 0 : 0x80); o->imm = (uint32_t)m; return t + M_RG;
            }
        }
        if ((ins & 0x01900000u) == 0x01000000u) {            /* opcode 10xx without S: miscellaneous */
            if (ins & 0x02000000u) return O_SLOW;
            if ((ins & 0x0FFF0FFFu) == 0x010F0000u) return rd == 15 ? O_SLOW : O_MRS;
            if ((ins & 0x0FF0FFF0u) == 0x0120F000u) return rm == 15 ? O_SLOW : O_MSR;                 /* b = which fields */
            if ((ins & 0x0FFFFFD0u) == 0x012FFF10u) return rm == 15 ? O_SLOW : (ins & 0x20) ? O_BLXR : O_BXR;
            if ((ins & 0x0FFF0FF0u) == 0x016F0F10u) return rd == 15 || rm == 15 ? O_SLOW : O_CLZ;
            if ((ins & 0x0F900090u) == 0x01000080u) {
                if (rn == 15 || rd == 15 || rs == 15 || rm == 15) return O_SLOW;
                o->a = (uint8_t)rn; o->b = (uint8_t)rd; o->imm = (ins >> 21) & 3; o->imm |= ((ins >> 5) & 3) << 2; return O_SMXY;
            }
            return O_SLOW;
        }
        {
            uint32_t opc = (ins >> 21) & 15; int test = (opc & 12) == 8, mv = (opc & 13) == 13, k;
            if (rd == 15 && !test) {
                if (opc == 13 && !L && !(ins & 0x02000FF0u) && rm != 15) { o->imm = ~3u; return O_JMPR; }
                return O_SLOW;
            }
            if (ins & 0x02000000u) {
                uint32_t rot = rs * 2; o->imm = ror32(ins & 0xFF, rot); o->d = rot != 0;
                if (rn == 15 && !mv) {
                    if (L || (opc != 4 && opc != 2)) return O_SLOW;
                    o->imm = off + 8 + (opc == 4 ? o->imm : 0u - o->imm); return O_ADR;
                }
                k = K_I;
            } else {
                uint32_t type = (ins >> 5) & 3, amt = (ins >> 7) & 31;
                if ((rn == 15 && !mv) || rm == 15) return O_SLOW;
                if (ins & 0x10) { if (rs == 15) return O_SLOW; o->imm = type; k = K_RS; }
                else if (amt == 0) { if (type) return O_SLOW; k = K_R; }          /* shifts by 32, RRX */
                else { o->d = (uint8_t)amt; k = K_LSL + (int)type; }
            }
            return dp_ids[L][opc] + k;
        }
    case 2: case 3: {
        int B = (ins >> 22) & 1, m = !P ? M_POST : W ? M_PRE : M_I;
        t = L ? (B ? O_LDRB_I : O_LDR_I) : (B ? O_STRB_I : O_STR_I);
        if (rd == 15 && (t != O_LDR_I || (ins & 0x02000000u) || m == M_PRE || (rn == 15 && m != M_I))) return O_SLOW;
        if (ins & 0x02000000u) {
            uint32_t type = (ins >> 5) & 3, amt = (ins >> 7) & 31;
            if ((ins & 0x10) || rn == 15 || rm == 15) return O_SLOW;
            if (m == M_I && U && !type) { o->d = (uint8_t)amt; return t + M_RL; }
            o->d = (uint8_t)(amt | type << 5 | (U ? 0 : 0x80)); o->imm = (uint32_t)m; return t + M_RG;
        }
        o->imm = U ? ins & 0xFFF : 0u - (ins & 0xFFF);
        if (rn == 15) { if (t != O_LDR_I || m != M_I) return O_SLOW; o->imm += off + 8; return rd == 15 ? O_LDRLPC : O_LDRL; }
        if (rd == 15) return m == M_I ? O_LDRPC : O_LDRPCP;
        return t + m;
    }
    case 4:
        if ((ins & (1u << 22)) || rn == 15 || !(ins & 0xFFFF)) return O_SLOW;
        if (!L && ((ins & 0x8000) || (W && (ins & (1u << rn)) && (ins & ((1u << rn) - 1))))) return O_SLOW;
        return dec_ldm(o, rn, ins & 0xFFFF, L, P, U, W);
    case 5: {
        uint32_t to = off + 8 + (uint32_t)((int32_t)(ins << 8) >> 6);
        if (ins & (1u << 24)) { o->imm = to; return O_BL; }
        if (to < 1024) { o->imm = to >> 2; return O_B_IN; }
        o->imm = to; return O_B_OUT;
    }
    default: return O_SLOW;
    }
}
static int dec_thumb(u5op *o, uint32_t h, uint32_t off)
{
    static const uint16_t alu[16] = { O_ANDS_R, O_EORS_R, O_MOVS_RS, O_MOVS_RS, O_MOVS_RS, O_ADCS_R, O_SBCS_R, O_MOVS_RS,
                                      O_TST_R, O_RSBS_I, O_CMP_R, O_CMN_R, O_ORRS_R, O_MULS, O_BICS_R, O_MVNS_R };
    static const uint16_t regs[8] = { O_STR_RL, O_STRH_RL, O_STRB_RL, O_LDRSB_RL, O_LDR_RL, O_LDRH_RL, O_LDRB_RL, O_LDRSH_RL };
    uint32_t lo = h & 7, mid = (h >> 3) & 7, hi = (h >> 6) & 7, r8 = (h >> 8) & 7, i5 = (h >> 6) & 31, i8 = h & 0xFF, k = h >> 11;
    o->a = (uint8_t)lo; o->b = (uint8_t)mid; o->c = (uint8_t)hi; o->d = 0; o->imm = 0;
    switch (k) {
    case 0: case 1: case 2:
        o->c = (uint8_t)mid; o->d = (uint8_t)i5;
        if (!i5) return k ? O_SLOW : O_MOVS_R;
        return O_MOVS_LSL + (int)k;
    case 3:
        if (h & 0x400) { o->imm = hi; return (h & 0x200) ? O_SUBS_I : O_ADDS_I; }
        return (h & 0x200) ? O_SUBS_R : O_ADDS_R;
    case 4: case 5: case 6: case 7:
        o->a = o->b = (uint8_t)r8; o->imm = i8; return k == 4 ? O_MOVS_I : k == 5 ? O_CMP_I : k == 6 ? O_ADDS_I : O_SUBS_I;
    case 8:
        if (!(h & 0x400)) {
            uint32_t op = (h >> 6) & 15;
            o->b = (uint8_t)lo; o->c = (uint8_t)mid;
            if (op == 2 || op == 3 || op == 4 || op == 7) { o->c = (uint8_t)lo; o->d = (uint8_t)mid; o->imm = op == 7 ? 3 : op - 2; }
            else if (op == 9) o->b = (uint8_t)mid;
            else if (op == 13) o->d = (uint8_t)lo;
            return alu[op];
        } else {
            uint32_t rd = ((h >> 4) & 8) | lo, rm = (h >> 3) & 15, op = (h >> 8) & 3;
            o->a = o->b = (uint8_t)rd; o->c = (uint8_t)rm;
            if (rm == 15) return O_SLOW;
            if (op == 3) return (h & 0x80) ? O_BLXR : O_BXR;
            if (rd == 15) { if (op != 2) return O_SLOW; o->imm = ~1u; return O_JMPR; }
            return op == 0 ? O_ADD_R : op == 1 ? O_CMP_R : O_MOV_R;
        }
    case 9:  o->a = (uint8_t)r8; o->imm = ((off + 4) & ~3u) + i8 * 4; return O_LDRL;
    case 10: case 11: return regs[(h >> 9) & 7];
    case 12: o->imm = i5 * 4; return O_STR_I;
    case 13: o->imm = i5 * 4; return O_LDR_I;
    case 14: o->imm = i5; return O_STRB_I;
    case 15: o->imm = i5; return O_LDRB_I;
    case 16: o->imm = i5 * 2; return O_STRH_I;
    case 17: o->imm = i5 * 2; return O_LDRH_I;
    case 18: case 19: o->a = (uint8_t)r8; o->b = 13; o->imm = i8 * 4; return k == 18 ? O_STR_I : O_LDR_I;
    case 20: o->a = (uint8_t)r8; o->imm = ((off + 4) & ~3u) + i8 * 4; return O_ADR;
    case 21: o->a = (uint8_t)r8; o->b = 13; o->imm = i8 * 4; return O_ADD_I;
    case 22: case 23:
        if ((h & 0xFF00) == 0xB000) { o->a = o->b = 13; o->imm = (h & 0x7F) * 4; return (h & 0x80) ? O_SUB_I : O_ADD_I; }
        if ((h & 0xF600) == 0xB400) {
            uint32_t R = (h >> 8) & 1;
            if (!i8 && !R) return O_SLOW;
            return (h & 0x800) ? dec_ldm(o, 13, i8 | R << 15, 1, 0, 1, 1) : dec_ldm(o, 13, i8 | R << 14, 0, 1, 0, 1);
        }
        return O_SLOW;
    case 24: case 25:
        if (!i8) return O_SLOW;
        return (h & 0x800) ? dec_ldm(o, r8, i8, 1, 0, 1, !(i8 & (1u << r8))) : dec_ldm(o, r8, i8, 0, 0, 1, 1);
    case 26: case 27: {
        uint32_t c = (h >> 8) & 15, to = off + 4 + (uint32_t)((int32_t)(int8_t)i8 * 2);
        if (c >= 14) return O_SLOW;
        if (to < 1024) { o->imm = to >> 1; return O_B_EQ + (int)c; }
        o->imm = to; o->h2 = O_B_OUT; return O_IF_EQ + (int)c;
    }
    case 28: {
        uint32_t to = off + 4 + (uint32_t)((int32_t)(h << 21) >> 20);
        if (to < 1024) { o->imm = to >> 1; return O_B_IN; }
        o->imm = to; return O_B_OUT;
    }
    case 29: if (h & 1) return O_SLOW; o->imm = (h & 0x7FF) << 1; return O_TBLX;
    case 30: o->a = 14; o->imm = off + 4 + (uint32_t)(((int32_t)(h << 21) >> 21) * 4096); return O_ADR;
    default: o->imm = (h & 0x7FF) << 1; return O_TBL;
    }
}
static NOINLINE int decode(const u5cpu *s, u5op *o, const uint8_t *host, uint32_t pc, uint32_t th)
{
    int id; uint32_t ins; uint16_t h;
    o->h2 = O_SLOW;
    if (th) { memcpy(&h, host + (pc & 0x3FE), 2); id = dec_thumb(o, h, pc & 0x3FE); }
    else {
        memcpy(&ins, host + (pc & 0x3FC), 4); id = dec_arm(o, ins, pc & 0x3FC);
        if (ins >> 28 < 14) { if (id == O_B_IN) id = O_B_EQ + (int)(ins >> 28); else { o->h2 = id; id = O_IF_EQ + (int)(ins >> 28); } }
    }
    if (s->hle_cnt && s->hle && hle_hit(s, pc)) id = O_HLE;
    return id;
}

/* ------------------------------------------------------------------ running */
static inline uint32_t ld32(uintptr_t p) { uint32_t v; memcpy(&v, (const void *)p, 4); return v; }
static inline uint32_t ld16(uintptr_t p) { uint16_t v; memcpy(&v, (const void *)p, 2); return v; }
static inline uint32_t ld8(uintptr_t p) { return *(const uint8_t *)p; }
static inline void st32(uintptr_t p, uint32_t v) { memcpy((void *)p, &v, 4); }
static inline void st16(uintptr_t p, uint32_t v) { uint16_t h = (uint16_t)v; memcpy((void *)p, &h, 2); }
static inline void st8(uintptr_t p, uint32_t v) { *(uint8_t *)p = (uint8_t)v; }
/* register offset of a load or store: d = amount | type << 5 | subtract << 7 */
static inline uint32_t reg_off(uint32_t v, uint32_t d, uint32_t cf)
{
    uint32_t amt = d & 31;
    switch ((d >> 5) & 3) {
    case 0: v <<= amt; break;
    case 1: v = amt ? v >> amt : 0; break;
    case 2: v = (uint32_t)((int32_t)v >> (amt ? amt : 31)); break;
    default: v = amt ? ror32(v, amt) : (v >> 1) | (cf << 31); break;
    }
    return d & 0x80 ? 0u - v : v;
}
/* shift by a register; *cf in and out */
static inline uint32_t reg_shift(uint32_t v, uint32_t type, uint32_t amt, uint32_t *cf)
{
    amt &= 0xFF;
    if (!amt) return v;
    switch (type) {
    case 0: if (amt < 32) { *cf = (v >> (32 - amt)) & 1; return v << amt; } *cf = amt == 32 ? v & 1 : 0; return 0;
    case 1: if (amt < 32) { *cf = (v >> (amt - 1)) & 1; return v >> amt; } *cf = amt == 32 ? v >> 31 : 0; return 0;
    case 2: if (amt < 32) { *cf = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); } *cf = v >> 31; return 0u - (v >> 31);
    default: amt &= 31; if (!amt) { *cf = v >> 31; return v; } *cf = (v >> (amt - 1)) & 1; return ror32(v, amt);
    }
}

#if THREADED
#define OP(n) L_##n:
#define H(id) (int16_t)(handler[id] >> 2)                    /* instructions are 4 bytes; the code is far smaller than 128 KiB */
#define RUN2(h) goto *(void *)((char *)&&L_DECODE + (intptr_t)(h) * 4)
#define RUN RUN2(o->h)
#define GO do { if (UNLIKELY(!n)) goto out; n--; RUN; } while (0)
#else
#define OP(n) case O_##n:
#define H(id) (int16_t)(id)
#define RUN2(h) do { id = (h); goto dispatch2; } while (0)
#define RUN goto dispatch
#define GO goto next
#endif
#define NEXT do { o++; GO; } while (0)

/* operands of data processing: y = operand 2; c1 = carry out of the shifter */
#define Y_I    y = o->imm;
#define Y_R    y = r[o->c];
#define Y_LSL  y = r[o->c] << o->d;
#define Y_LSR  y = r[o->c] >> o->d;
#define Y_ASR  y = (uint32_t)((int32_t)r[o->c] >> o->d);
#define Y_ROR  y = r[o->c]; y = (y >> o->d) | (y << (32 - o->d));
#define Y_RS   { uint32_t c_ = cf; y = reg_shift(r[o->c], o->imm, r[o->d], &c_); }
#define YC_I   y = o->imm; c1 = o->d ? y >> 31 : cf;
#define YC_R   y = r[o->c]; c1 = cf;
#define YC_LSL y = r[o->c]; c1 = (y >> (32 - o->d)) & 1; y <<= o->d;
#define YC_LSR y = r[o->c]; c1 = (y >> (o->d - 1)) & 1; y >>= o->d;
#define YC_ASR y = r[o->c]; c1 = (y >> (o->d - 1)) & 1; y = (uint32_t)((int32_t)y >> o->d);
#define YC_ROR Y_ROR c1 = y >> 31;
#define YC_RS  c1 = cf; y = reg_shift(r[o->c], o->imm, r[o->d], &c1);
#define EACH(M, op) M(op, I) M(op, R) M(op, LSL) M(op, LSR) M(op, ASR) M(op, ROR) M(op, RS)
/* no flags */
#define PLAIN(op, k, e)   OP(op##_##k) { uint32_t y; Y_##k { uint32_t x = r[o->b]; r[o->a] = (e); } NEXT; }
#define PLAIN1(op, k, e)  OP(op##_##k) { uint32_t y; Y_##k r[o->a] = (e); NEXT; }
/* logical, with flags */
#define LOGIC(op, k, e)   OP(op##_##k) { uint32_t y, c1; YC_##k { uint32_t x = r[o->b]; nf = zf = r[o->a] = (e); } cf = c1; NEXT; }
#define LOGIC1(op, k, e)  OP(op##_##k) { uint32_t y, c1; YC_##k nf = zf = r[o->a] = (e); cf = c1; NEXT; }
#define LTEST(op, k, e)   OP(op##_##k) { uint32_t y, c1; YC_##k { uint32_t x = r[o->b]; nf = zf = (e); } cf = c1; NEXT; }
/* arithmetic, with flags */
#define F_ADD(p, q) { uint32_t p_ = (p), q_ = (q); res = p_ + q_; cf = res < p_; vf = ~(p_ ^ q_) & (p_ ^ res); nf = zf = res; }
#define F_SUB(p, q) { uint32_t p_ = (p), q_ = (q); res = p_ - q_; cf = p_ >= q_; vf = (p_ ^ q_) & (p_ ^ res); nf = zf = res; }
#define F_ADC(p, q) { uint32_t p_ = (p), q_ = (q); uint64_t t_ = (uint64_t)p_ + q_ + cf; res = (uint32_t)t_; cf = (uint32_t)(t_ >> 32); vf = ~(p_ ^ q_) & (p_ ^ res); nf = zf = res; }
#define ARITH(op, k, f)   OP(op##_##k) { uint32_t y, res; Y_##k { uint32_t x = r[o->b]; f } r[o->a] = res; NEXT; }
#define ATEST(op, k, f)   OP(op##_##k) { uint32_t y, res; Y_##k { uint32_t x = r[o->b]; f } NEXT; }

#define M_AND(op, k) PLAIN(op, k, x & y)
#define M_EOR(op, k) PLAIN(op, k, x ^ y)
#define M_SUB(op, k) PLAIN(op, k, x - y)
#define M_RSB(op, k) PLAIN(op, k, y - x)
#define M_ADD(op, k) PLAIN(op, k, x + y)
#define M_ADC(op, k) PLAIN(op, k, x + y + cf)
#define M_SBC(op, k) PLAIN(op, k, x - y - !cf)
#define M_RSC(op, k) PLAIN(op, k, y - x - !cf)
#define M_ORR(op, k) PLAIN(op, k, x | y)
#define M_BIC(op, k) PLAIN(op, k, x & ~y)
#define M_MOV(op, k) PLAIN1(op, k, y)
#define M_MVN(op, k) PLAIN1(op, k, ~y)
#define M_ANDS(op, k) LOGIC(op, k, x & y)
#define M_EORS(op, k) LOGIC(op, k, x ^ y)
#define M_ORRS(op, k) LOGIC(op, k, x | y)
#define M_BICS(op, k) LOGIC(op, k, x & ~y)
#define M_MOVS(op, k) LOGIC1(op, k, y)
#define M_MVNS(op, k) LOGIC1(op, k, ~y)
#define M_TST(op, k) LTEST(op, k, x & y)
#define M_TEQ(op, k) LTEST(op, k, x ^ y)
#define M_SUBS(op, k) ARITH(op, k, F_SUB(x, y))
#define M_RSBS(op, k) ARITH(op, k, F_SUB(y, x))
#define M_ADDS(op, k) ARITH(op, k, F_ADD(x, y))
#define M_ADCS(op, k) ARITH(op, k, F_ADC(x, y))
#define M_SBCS(op, k) ARITH(op, k, F_ADC(x, ~y))
#define M_RSCS(op, k) ARITH(op, k, F_ADC(y, ~x))
#define M_CMP(op, k) ATEST(op, k, F_SUB(x, y))
#define M_CMN(op, k) ATEST(op, k, F_ADD(x, y))

/* loads and stores: a page not (yet) in the table of plain RAM goes to the reference, which also fills the table */
#define RPAGE(ad) u5ft *f = &ft[((ad) >> 10) & (TLB_N - 1)]; if (UNLIKELY(f->rtag != (ad) >> 10)) goto slow;
#define WPAGE(ad) u5ft *f = &ft[((ad) >> 10) & (TLB_N - 1)]; if (UNLIKELY(f->wtag != (ad) >> 10)) goto slow;
#define G_LDR   RPAGE(ad) v = ld32(f->add + (ad & ~3u)); if (UNLIKELY(ad & 3)) v = ror32(v, (ad & 3) * 8);
#define G_LDRB  RPAGE(ad) v = ld8(f->add + ad);
#define G_LDRH  RPAGE(ad) v = ld16(f->add + (ad & ~1u));
#define G_LDRSB RPAGE(ad) v = (uint32_t)(int32_t)(int8_t)ld8(f->add + ad);
#define G_LDRSH RPAGE(ad) v = (uint32_t)(int32_t)(int16_t)ld16(f->add + (ad & ~1u));
#define P_STR   WPAGE(ad) st32(f->add + (ad & ~3u), r[o->a]);
#define P_STRB  WPAGE(ad) st8(f->add + ad, r[o->a]);
#define P_STRH  WPAGE(ad) st16(f->add + (ad & ~1u), r[o->a]);
#define LOADS(op) \
    OP(op##_I)    { uint32_t v, ad = r[o->b] + o->imm; G_##op r[o->a] = v; NEXT; } \
    OP(op##_PRE)  { uint32_t v, ad = r[o->b] + o->imm; G_##op r[o->b] = ad; r[o->a] = v; NEXT; } \
    OP(op##_POST) { uint32_t v, ad = r[o->b]; G_##op r[o->b] = ad + o->imm; r[o->a] = v; NEXT; } \
    OP(op##_RL)   { uint32_t v, ad = r[o->b] + (r[o->c] << o->d); G_##op r[o->a] = v; NEXT; } \
    OP(op##_RG)   { uint32_t v, base = r[o->b], ea = base + reg_off(r[o->c], o->d, cf), ad = o->imm == M_POST ? base : ea; \
                    G_##op if (o->imm != M_I) r[o->b] = ea; r[o->a] = v; NEXT; }
#define STORES(op) \
    OP(op##_I)    { uint32_t ad = r[o->b] + o->imm; P_##op NEXT; } \
    OP(op##_PRE)  { uint32_t ad = r[o->b] + o->imm; P_##op r[o->b] = ad; NEXT; } \
    OP(op##_POST) { uint32_t ad = r[o->b]; P_##op r[o->b] = ad + o->imm; NEXT; } \
    OP(op##_RL)   { uint32_t ad = r[o->b] + (r[o->c] << o->d); P_##op NEXT; } \
    OP(op##_RG)   { uint32_t base = r[o->b], ea = base + reg_off(r[o->c], o->d, cf), ad = o->imm == M_POST ? base : ea; \
                    P_##op if (o->imm != M_I) r[o->b] = ea; NEXT; }

/* flags here: N = bit 31 of nf, Z = (zf == 0), C = cf (0 or 1), V = bit 31 of vf */
#define T_EQ (zf == 0)
#define T_NE (zf != 0)
#define T_CS (cf)
#define T_CC (!cf)
#define T_MI ((int32_t)nf < 0)
#define T_PL ((int32_t)nf >= 0)
#define T_VS ((int32_t)vf < 0)
#define T_VC ((int32_t)vf >= 0)
#define T_HI (cf && zf)
#define T_LS (!cf || !zf)
#define T_GE ((int32_t)(nf ^ vf) >= 0)
#define T_LT ((int32_t)(nf ^ vf) < 0)
#define T_GT (zf && (int32_t)(nf ^ vf) >= 0)
#define T_LE (!zf || (int32_t)(nf ^ vf) < 0)
#define CONDITIONAL(cc) \
    OP(B_##cc)  { if (T_##cc) { o = ops + o->imm; GO; } NEXT; } \
    OP(IF_##cc) { if (T_##cc) { int h_ = o->h2; RUN2(h_); } NEXT; }

#define KEEP_FLAGS (s->nf = nf >> 31, s->zf = zf == 0, s->cf = cf, s->vf = vf >> 31)
#define HERE (pv + ((uint32_t)(o - ops) << (2 - th)))

static int run_fast(u5cpu *s, uint64_t max)
{
#if THREADED
#define X_LABEL(n) (int32_t)((char *)&&L_##n - (char *)&&L_DECODE),
    static const int32_t handler[O_COUNT] = { ALL_OPS(X_LABEL) };
#else
    int id;
#endif
    uint32_t *const r = s->r;
    uint32_t nf, zf, cf, vf, n, pc, pv, th;
    u5op *ops, *o; u5ft *ft; u5xt *xt; uint64_t iend; int ev;

    s->h_end = H(O_PAGE_END);
again:
    n = max > 0x40000000u ? 0x40000000u : (uint32_t)max; max -= n; iend = s->icount + n;
resync:                                                      /* everything is in *s but the count */
    if (!n || s->stop_req) goto done;
    if (s->irq_line && !s->imask) { s->icount = iend - n; take_exc(s, EV_IRQ, r[15] + 4); n--; goto resync; }
    nf = s->nf << 31; zf = !s->zf; cf = s->cf; vf = s->vf << 31;
    ft = s->ft[is_priv(s)]; xt = s->xt[is_priv(s)]; pc = r[15]; th = s->thumb;
    if (UNLIKELY(pc & (th ? 1 : 3))) goto single;            /* after an instruction no sane program contains */
jump:                                                        /* go on at pc, th */
    {
        u5xt *x = &xt[(pc >> 10) & (XT_N - 1)];
        ops = x->tag == pc >> 10 ? x->ops[th] : 0;
        if (UNLIKELY(!ops) && !(ops = code_page(s, pc, th, x))) goto single;
        s->cur = x->pg; s->chost = x->host;
        pv = pc & ~0x3FFu; o = ops + ((pc & 0x3FF) >> (2 - th));
        GO;
    }
single:                                                      /* one instruction without a record */
    r[15] = pc; if (!n) { KEEP_FLAGS; s->thumb = th; goto done; }
    n--; if (!(hle_hit(s, pc) && s->hle_cnt && s->hle)) goto reference;             /* hooks come before the fetch, so also without a mapping */
hook:
    KEEP_FLAGS; r[15] = pc; s->thumb = th; s->icount = iend - n - 1;
    if (s->hle(s, pc, s->hle_ud)) { s->icount = iend - n; goto resync; }
    goto reference;
exchange:                                                    /* BX: bit 0 selects Thumb */
    th = pc & 1; pc &= th ? ~1u : ~3u; goto jump;
slow:
    pc = HERE;
reference:
    KEEP_FLAGS; r[15] = pc; s->thumb = th; s->icount = iend - n; s->ev = 0;
    ev = th ? exec_thumb(s, pc) : exec_arm(s, pc);
    if (!ev) goto resync;
    switch (ev) {
    case EV_UND:  take_exc(s, EV_UND,  pc + (s->thumb ? 2 : 4)); goto resync;
    case EV_SWI:  take_exc(s, EV_SWI,  pc + (s->thumb ? 2 : 4)); goto resync;
    case EV_PABT: take_exc(s, EV_PABT, pc + 4); goto resync;
    case EV_DABT: take_exc(s, EV_DABT, pc + 8); goto resync;
    case EV_WFI:  s->cur = NOPAGE; return U5_STOP_WFI;
    default:      r[15] = pc; s->icount--; s->cur = NOPAGE; return U5_STOP_BUSERR;
    }
out:
    KEEP_FLAGS; r[15] = HERE; s->thumb = th;
done:
    s->icount = iend - n; s->cur = NOPAGE;
    if (!n && max && !s->stop_req) goto again;
    return U5_STOP_COUNT;

#if !THREADED
next:
    if (!n) goto out;
    n--;
dispatch:
    id = o->h;
dispatch2:
    switch (id) {
#endif
    OP(DECODE) { int k = decode(s, o, s->chost, HERE, th); o->h2 = H(o->h2); o->h = H(k); RUN; }
    OP(SLOW) goto slow;
    OP(HLE) pc = HERE; goto hook;
    OP(PAGE_END) { n++; pc = pv + 1024; goto jump; }
    OP(NOP) NEXT;
    EACH(M_AND, AND) EACH(M_EOR, EOR) EACH(M_SUB, SUB) EACH(M_RSB, RSB) EACH(M_ADD, ADD) EACH(M_ADC, ADC) EACH(M_SBC, SBC) EACH(M_RSC, RSC)
    EACH(M_ORR, ORR) EACH(M_MOV, MOV) EACH(M_BIC, BIC) EACH(M_MVN, MVN) EACH(M_TST, TST) EACH(M_TEQ, TEQ) EACH(M_CMP, CMP) EACH(M_CMN, CMN)
    EACH(M_ANDS, ANDS) EACH(M_EORS, EORS) EACH(M_SUBS, SUBS) EACH(M_RSBS, RSBS) EACH(M_ADDS, ADDS) EACH(M_ADCS, ADCS) EACH(M_SBCS, SBCS)
    EACH(M_RSCS, RSCS) EACH(M_ORRS, ORRS) EACH(M_MOVS, MOVS) EACH(M_BICS, BICS) EACH(M_MVNS, MVNS)
    LOADS(LDR) LOADS(LDRB) LOADS(LDRH) LOADS(LDRSB) LOADS(LDRSH) STORES(STR) STORES(STRB) STORES(STRH)
    OP(LDRL) { uint32_t ad = pv + o->imm; RPAGE(ad) uint32_t v = ld32(f->add + (ad & ~3u)); if (UNLIKELY(ad & 3)) v = ror32(v, (ad & 3) * 8); r[o->a] = v; NEXT; }
    OP(LDRLPC) { uint32_t v, ad = pv + o->imm; G_LDR pc = v; goto exchange; }
    OP(LDRPC) { uint32_t v, ad = r[o->b] + o->imm; G_LDR pc = v; goto exchange; }
    OP(LDRPCP) { uint32_t v, ad = r[o->b]; G_LDR r[o->b] = ad + o->imm; pc = v; goto exchange; }
    OP(MRS) r[o->a] = (nf & 0x80000000u) | (uint32_t)(zf == 0) << 30 | cf << 29 | vf >> 31 << 28 | s->qf << 27 | s->imask << 7 | s->fmask << 6 | s->mode; NEXT;
    OP(MSR) {
        uint32_t v = r[o->c];
        if ((o->b & 1) && (s->mode == 0x10 || (v & 0x1F) != s->mode)) goto slow;
        if (o->b & 8) { nf = v; zf = ~v & (1u << 30); cf = (v >> 29) & 1; vf = v << 3; s->qf = (v >> 27) & 1; }
        if (o->b & 1) { s->imask = (v >> 7) & 1; s->fmask = (v >> 6) & 1; if (s->irq_line && !s->imask) { o++; KEEP_FLAGS; r[15] = HERE; s->thumb = th; goto resync; } }
        NEXT;
    }
    OP(LDRD) { uint32_t ad = (r[o->b] + o->imm) & ~3u, v0, v1; if ((ad & 0x3FF) > 0x3F8) goto slow; { RPAGE(ad) v0 = ld32(f->add + ad); v1 = ld32(f->add + ad + 4); } r[o->a] = v0; r[o->a + 1] = v1; NEXT; }
    OP(STRD) { uint32_t ad = (r[o->b] + o->imm) & ~3u; if ((ad & 0x3FF) > 0x3F8) goto slow; { WPAGE(ad) st32(f->add + ad, r[o->a]); st32(f->add + ad + 4, r[o->a + 1]); } NEXT; }
    OP(LDM) {
        uint32_t base = r[o->a], im = o->imm, ad = (base + (uint32_t)((int32_t)(int8_t)(im >> 16) * 4)) & ~3u, l = im & 0xFFFF;
        if ((ad & 0x3FF) + o->c > 1024) goto slow;
        RPAGE(ad) uintptr_t p = f->add + ad;
        r[o->a] = base + (uint32_t)((int32_t)im >> 24) * 4;
        do { r[CTZ(l)] = ld32(p); p += 4; l &= l - 1; } while (l);
        NEXT;
    }
    OP(LDMPC) {
        uint32_t base = r[o->a], im = o->imm, ad = (base + (uint32_t)((int32_t)(int8_t)(im >> 16) * 4)) & ~3u, l = im & 0x7FFF;
        if ((ad & 0x3FF) + o->c > 1024) goto slow;
        RPAGE(ad) uintptr_t p = f->add + ad;
        r[o->a] = base + (uint32_t)((int32_t)im >> 24) * 4;
        while (l) { r[CTZ(l)] = ld32(p); p += 4; l &= l - 1; }
        pc = ld32(p); goto exchange;
    }
    OP(STM) {
        uint32_t base = r[o->a], im = o->imm, ad = (base + (uint32_t)((int32_t)(int8_t)(im >> 16) * 4)) & ~3u, l = im & 0xFFFF;
        if ((ad & 0x3FF) + o->c > 1024) goto slow;
        WPAGE(ad) uintptr_t p = f->add + ad;
        do { st32(p, r[CTZ(l)]); p += 4; l &= l - 1; } while (l);
        r[o->a] = base + (uint32_t)((int32_t)im >> 24) * 4;
        NEXT;
    }
    OP(ADR) r[o->a] = pv + o->imm; NEXT;
    OP(MUL) r[o->a] = r[o->c] * r[o->d]; NEXT;
    OP(MLA) r[o->a] = r[o->c] * r[o->d] + r[o->b]; NEXT;
    OP(MULS) nf = zf = r[o->a] = r[o->c] * r[o->d]; NEXT;
    OP(MLAS) nf = zf = r[o->a] = r[o->c] * r[o->d] + r[o->b]; NEXT;
    OP(UMULL) { uint64_t t = (uint64_t)r[o->c] * r[o->d]; r[o->b] = (uint32_t)t; r[o->a] = (uint32_t)(t >> 32); NEXT; }
    OP(SMULL) { uint64_t t = (uint64_t)((int64_t)(int32_t)r[o->c] * (int32_t)r[o->d]); r[o->b] = (uint32_t)t; r[o->a] = (uint32_t)(t >> 32); NEXT; }
    OP(UMLAL) { uint64_t t = (uint64_t)r[o->c] * r[o->d] + (((uint64_t)r[o->a] << 32) | r[o->b]); r[o->b] = (uint32_t)t; r[o->a] = (uint32_t)(t >> 32); NEXT; }
    OP(SMLAL) { uint64_t t = (uint64_t)((int64_t)(int32_t)r[o->c] * (int32_t)r[o->d]) + (((uint64_t)r[o->a] << 32) | r[o->b]); r[o->b] = (uint32_t)t; r[o->a] = (uint32_t)(t >> 32); NEXT; }
    OP(SMXY) {                                               /* SMLAxy SMLAWy SMULWy SMLALxy SMULxy */
        uint32_t im = o->imm, op = im & 3, x = im & 4; int32_t sy = (int16_t)((im & 8) ? r[o->d] >> 16 : r[o->d]), p;
        if (op == 1) p = (int32_t)(((int64_t)(int32_t)r[o->c] * sy) >> 16); else p = (int16_t)(x ? r[o->c] >> 16 : r[o->c]) * sy;
        if (op == 3 || (op == 1 && x)) r[o->a] = (uint32_t)p;
        else if (op == 2) { uint64_t t = (((uint64_t)r[o->a] << 32) | r[o->b]) + (uint64_t)(int64_t)p; r[o->b] = (uint32_t)t; r[o->a] = (uint32_t)(t >> 32); }
        else { int64_t t = (int64_t)p + (int32_t)r[o->b]; if (t != (int32_t)t) s->qf = 1; r[o->a] = (uint32_t)t; }
        NEXT;
    }
    OP(CLZ) { uint32_t v = r[o->c], k = 32; if (v) { k = 0; if (!(v >> 16)) { k += 16; v <<= 16; } if (!(v >> 24)) { k += 8; v <<= 8; } if (!(v >> 28)) { k += 4; v <<= 4; } if (!(v >> 30)) { k += 2; v <<= 2; } if (!(v >> 31)) k++; } r[o->a] = k; NEXT; }
    OP(B_IN) o = ops + o->imm; GO;
    OP(B_OUT) pc = pv + o->imm; goto jump;
    OP(BL) r[14] = HERE + 4; pc = pv + o->imm; goto jump;
    OP(BLXI) r[14] = HERE + 4; pc = (pv + o->imm) & ~1u; th = 1; goto jump;
    OP(BXR) pc = r[o->c]; goto exchange;
    OP(BLXR) pc = r[o->c]; r[14] = th ? (HERE + 2) | 1 : HERE + 4; goto exchange;
    OP(JMPR) pc = r[o->c] & o->imm; goto jump;
    OP(TBL) pc = (r[14] + o->imm) & ~1u; r[14] = (HERE + 2) | 1; goto jump;
    OP(TBLX) pc = (r[14] + o->imm) & ~3u; r[14] = (HERE + 2) | 1; th = 0; goto jump;
    CONDITIONAL(EQ) CONDITIONAL(NE) CONDITIONAL(CS) CONDITIONAL(CC) CONDITIONAL(MI) CONDITIONAL(PL) CONDITIONAL(VS) CONDITIONAL(VC)
    CONDITIONAL(HI) CONDITIONAL(LS) CONDITIONAL(GE) CONDITIONAL(LT) CONDITIONAL(GT) CONDITIONAL(LE)
#if !THREADED
    default: __assume(0);
    }
#endif
}
