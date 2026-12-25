/* u5mach - machine core: memory map, MMIO decode, event queue, boot loader, ROM / drive HLE. */
#include <stdarg.h>
#include <math.h>
#include "u5int.h"
#include "rom_img.h"

#define STORAGE_STUB   0xFFFFB000u
#define STORAGE_NSTUB  20
#define NULL_CTX       (STORAGE_STUB + 0xC00u)
#define ERR_UNSUPPORTED 0xF0208005u
#define ERR_NODRIVE     0xF0208001u

/* ------------------------------------------------------------------ small services */
uint64_t u5i_now(const u5m *m) { return m->frozen ? m->t : m->t + (u5_icount(m->cpu) - m->ic0); }

void u5i_note(u5m *m, const char *fmt, ...)
{
    char buf[256]; va_list ap;
    if (!m->verbose || !m->h.log) return;
    va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    m->h.log(m->h.ud, u5i_now(m), buf);
}
void u5i_halt(u5m *m, const char *fmt, ...)
{
    va_list ap;
    if (m->halted) return;
    va_start(ap, fmt); vsnprintf(m->halt_msg, sizeof m->halt_msg, fmt, ap); va_end(ap);
    m->halted = 1;
    u5_request_stop(m->cpu);
}

void u5i_schedule(u5m *m, uint64_t delay, int type, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    u5ev e; int i; uint64_t when = u5i_now(m) + delay;
    if (m->nev >= (int)(sizeof m->ev / sizeof m->ev[0])) { u5i_halt(m, "event queue overflow"); return; }
    e.when = when; e.seq = ++m->seq; e.type = type; e.p[0] = a; e.p[1] = b; e.p[2] = c; e.p[3] = d;
    for (i = m->nev; i > 0 && (m->ev[i - 1].when > when); i--) m->ev[i] = m->ev[i - 1];
    m->ev[i] = e; m->nev++;
    if (!m->frozen && when < m->slice_end) u5_request_stop(m->cpu);     /* end the slice at the new event */
}

void u5i_raise_irq(u5m *m, int n)
{
    if (n < 0 || n > 63) return;
    m->pending |= 1ULL << n; m->irq_count[n]++;
    u5_irq(m->cpu, 1);
}
int u5i_take_irq(u5m *m)
{
    int n;
    if (!m->pending) return -1;
    for (n = 0; n < 64; n++) if ((m->pending >> n) & 1) break;
    m->pending &= ~(1ULL << n);
    u5_irq(m->cpu, m->pending != 0);
    return n;
}

/* physical memory (regions the machine owns) */
/* The 64 MB SDRAM window: the player's firmware never touches it, so it takes no memory until something does. */
static int dram_need(u5m *m)
{
    if (m->dram) return 1;
    m->dram = (uint8_t *)calloc(DRAM_SIZE, 1);
    if (!m->dram) return 0;
    if (u5_map_ram(m->cpu, DRAM_BASE, DRAM_SIZE, m->dram)) { free(m->dram); m->dram = 0; return 0; }
    return 1;
}
static uint8_t *phys_ptr(const u5m *m, uint32_t pa, uint32_t n)
{
    if (pa < RAM_LO_SIZE && n <= RAM_LO_SIZE - pa) return m->lo + pa;
    if (pa >= DRAM_BASE && pa - DRAM_BASE < DRAM_SIZE && n <= DRAM_SIZE - (pa - DRAM_BASE)) return dram_need((u5m *)m) ? m->dram + (pa - DRAM_BASE) : 0;
    if (pa >= PLAIN_BASE && pa - PLAIN_BASE < PLAIN_SIZE && n <= PLAIN_SIZE - (pa - PLAIN_BASE)) return m->plain + (pa - PLAIN_BASE);
    if (pa >= MMIO_BASE && pa - MMIO_BASE < MMIO_SIZE && n <= MMIO_SIZE - (pa - MMIO_BASE)) return m->mmio + (pa - MMIO_BASE);
    if (pa >= HIVEC_BASE && n <= 0u - pa) return m->hivec + (pa - HIVEC_BASE);
    return 0;
}
int u5i_pread(const u5m *m, uint32_t pa, void *buf, uint32_t n)
{
    const uint8_t *p = phys_ptr(m, pa, n ? n : 1);
    if (!p) return -1;
    memcpy(buf, p, n); return 0;
}
int u5i_pwrite(u5m *m, uint32_t pa, const void *buf, uint32_t n)
{
    uint8_t *p = phys_ptr(m, pa, n ? n : 1);
    if (!p) return -1;
    memcpy(p, buf, n); u5_ram_written(m->cpu, p, n); return 0;
}
uint32_t u5i_pread32(const u5m *m, uint32_t pa) { uint32_t v = 0; u5i_pread(m, pa, &v, 4); return v; }

int u5i_vread(u5m *m, uint32_t va, void *buf, uint32_t n)
{
    uint8_t *o = (uint8_t *)buf;
    if (!u5_mmu_on(m->cpu)) return u5i_pread(m, va, buf, n);
    while (n) {
        uint32_t k = 0x400 - (va & 0x3FF), pa;
        if (k > n) k = n;
        if (!u5_va2pa(m->cpu, va, &pa)) return -1;
        if (u5i_pread(m, pa, o, k)) return -1;
        va += k; o += k; n -= k;
    }
    return 0;
}
int u5i_vwrite(u5m *m, uint32_t va, const void *buf, uint32_t n)
{
    const uint8_t *o = (const uint8_t *)buf;
    if (!u5_mmu_on(m->cpu)) return u5i_pwrite(m, va, buf, n);
    while (n) {
        uint32_t k = 0x400 - (va & 0x3FF), pa;
        if (k > n) k = n;
        if (!u5_va2pa(m->cpu, va, &pa)) return -1;
        if (u5i_pwrite(m, pa, o, k)) return -1;
        va += k; o += k; n -= k;
    }
    return 0;
}
static uint32_t vr32(u5m *m, uint32_t va) { uint32_t v = 0; u5i_vread(m, va, &v, 4); return v; }
static void vw32(u5m *m, uint32_t va, uint32_t v) { u5i_vwrite(m, va, &v, 4); }

/* ------------------------------------------------------------------ MMIO */
static uint32_t *poll_slot(u5m *m, uint32_t addr, int *created)
{
    uint32_t h = (addr * 2654435761u) >> 21, i;
    for (i = 0; i < 2048; i++) {
        uint32_t k = (h + i) & 2047;
        if (m->poll[k].addr == addr) { *created = 0; return &m->poll[k].cnt; }
        if (m->poll[k].addr == 0) { m->poll[k].addr = addr; m->poll[k].cnt = 0; *created = 1; return &m->poll[k].cnt; }
    }
    *created = 0; return &m->poll[h].cnt;
}
static int dev_of(uint32_t blk)
{
    int d;
    for (d = 0; d < NDEV; d++) if (u5d_base[d] == blk) return d;
    return -1;
}
static uint32_t ld(const uint8_t *p, int size) { uint32_t v = 0; memcpy(&v, p, (size_t)size); return v; }

/* registers nobody models: plain memory, plus the old polling trick (a register read over and over is
 * flipped between 0 and all-ones so busy-waits finish) and a few fixed values */
static void fallback_read(u5m *m, uint32_t pa, int size)
{
    uint32_t a = pa - MMIO_BASE, word = pa & ~3u, *cnt; int created;
    if (word == 0x8002C100u || word == 0x8002C110u) {      /* OCOTP SWCAP / CUSTCAP fuse shadows: 0 */
        memset(m->mmio + (word - MMIO_BASE), 0, 4); return;
    }
    { int c2; poll_slot(m, word | 0x80000000u ? word : word, &c2);           /* one note per register word */
      if (c2 && m->verbose && m->unmodelled_seen < 300 && (word & 0xFFFFC000u) != 0x80000000u) { m->unmodelled_seen++; u5i_note(m, "[mmio] unmodelled read 0x%08X (pc=0x%X)", word, u5_get_reg(m->cpu, 15)); }
      else if (c2) m->unmodelled_seen++; }
    cnt = poll_slot(m, pa, &created);
    (*cnt)++;
    if (*cnt > 6) { uint32_t inj = (*cnt & 1) ? 0xFFFFFFFFu : 0; memcpy(m->mmio + a, &inj, (size_t)size); }
}
static void fallback_write(u5m *m, uint32_t pa)
{
    int created; uint32_t *cnt = poll_slot(m, pa, &created); *cnt = 0;
}

static uint32_t mmio_read(void *ud, uint32_t pa, int size, int *fail)
{
    u5m *m = (u5m *)ud; uint32_t a, blk, off, reg, alias, base_off, v; int d;
    if (pa >= DRAM_BASE && pa < DRAM_BASE + DRAM_SIZE) { v = 0; if (u5i_pread(m, pa, &v, (uint32_t)size)) *fail = 1; return v; }      /* first use */
    if (pa < MMIO_BASE || pa >= MMIO_BASE + MMIO_SIZE) { *fail = 1; return 0; }
    a = pa - MMIO_BASE; blk = pa & 0xFFFFC000u; off = pa - blk; m->stat_rd++;
    d = dev_of(blk);
    if (d >= 0) {
        reg = off & ~0xFu; alias = u5d_sct(d, reg) ? (off & 0xC) : 0; base_off = alias ? reg : (off & ~3u);
        if (u5d_read(m, d, base_off, &v)) memcpy(m->mmio + (a & ~3u), &v, 4);
        else fallback_read(m, pa, size);
    } else fallback_read(m, pa, size);
    return ld(m->mmio + a, size);
}
static void mmio_write(void *ud, uint32_t pa, uint32_t val, int size, int *fail)
{
    u5m *m = (u5m *)ud; uint32_t a, blk, off, reg, alias, base_off; int d;
    if (pa >= DRAM_BASE && pa < DRAM_BASE + DRAM_SIZE) { if (u5i_pwrite(m, pa, &val, (uint32_t)size)) *fail = 1; return; }
    if (pa < MMIO_BASE || pa >= MMIO_BASE + MMIO_SIZE) { *fail = 1; return; }
    a = pa - MMIO_BASE; blk = pa & 0xFFFFC000u; off = pa - blk; m->stat_wr++;
    d = dev_of(blk);
    if (d >= 0) {
        uint32_t cur, v, nv; int r;
        reg = off & ~0xFu; alias = u5d_sct(d, reg) ? (off & 0xC) : 0; base_off = alias ? reg : (off & ~3u);
        cur = m->r[d][base_off >> 2]; v = val;
        if (size < 4 && !alias) { uint32_t sh = (pa & 3) * 8, mask = (size == 1 ? 0xFFu : 0xFFFFu) << sh; v = (cur & ~mask) | ((val << sh) & mask); }
        switch (alias) { case 4: nv = cur | v; break; case 8: nv = cur & ~v; break; case 0xC: nv = cur ^ v; break; default: nv = v; break; }
        r = u5d_write(m, d, base_off, nv, val, (int)alias);
        if (!r && d == D_ICOLL) fallback_write(m, pa);
    } else fallback_write(m, pa);
    memcpy(m->mmio + a, &val, (size_t)size);                /* the store itself lands in memory after the hook */
}

/* ------------------------------------------------------------------ firmware debug print (log function hook) */
static void read_cstr(u5m *m, uint32_t va, char *out, int max)
{
    int n = 0;
    while (n < max - 1) { uint8_t c; if (u5i_vread(m, va + (uint32_t)n, &c, 1)) { if (!n) snprintf(out, (size_t)max, "<bad ptr 0x%X>", va); else out[n] = 0; if (!n) return; break; } if (!c) break; out[n++] = (char)c; }
    out[n] = 0;
}
static void log_print(u5m *m)
{
    char fmt[256], out[512], tmp[300]; uint32_t sp = u5_get_reg(m->cpu, 13), k = 0, argi = 0;
    int o = 0; const char *p;
    read_cstr(m, u5_get_reg(m->cpu, 1), fmt, sizeof fmt);
    #define NEXTARG() (argi == 0 ? (argi++, u5_get_reg(m->cpu, 2)) : argi == 1 ? (argi++, u5_get_reg(m->cpu, 3)) : vr32(m, sp + 4 * k++))
    for (p = fmt; *p && o < (int)sizeof out - 8; ) {
        char spec[24]; int sl = 0, ll = 0, w; uint32_t v;
        if (*p != '%') { out[o++] = *p++; continue; }
        p++; spec[sl++] = '%';
        while (*p && strchr("-+ 0#", *p) && sl < 8) spec[sl++] = *p++;
        if (*p == '*') { w = (int)NEXTARG(); sl += snprintf(spec + sl, 8, "%d", w); p++; }
        else while (*p >= '0' && *p <= '9' && sl < 14) spec[sl++] = *p++;
        if (*p == '.') { spec[sl++] = *p++; while (*p >= '0' && *p <= '9' && sl < 18) spec[sl++] = *p++; }
        while (*p == 'h' || *p == 'l') { if (*p == 'l') ll++; p++; }
        if (*p == '%') { out[o++] = '%'; p++; continue; }
        if (!*p) break;
        v = NEXTARG();
        switch (*p) {
        case 'd': case 'i': { long long x = (int)v; if (ll > 1) x = (long long)(((uint64_t)NEXTARG() << 32) | v); spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = 'd'; spec[sl] = 0; snprintf(tmp, sizeof tmp, spec, x); break; }
        case 'u': case 'x': case 'X': case 'o': { unsigned long long x = v; if (ll > 1) x = ((uint64_t)NEXTARG() << 32) | v; spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = *p; spec[sl] = 0; snprintf(tmp, sizeof tmp, spec, x); break; }
        case 'c': tmp[0] = (char)(v & 0xFF); tmp[1] = 0; break;
        case 'p': snprintf(tmp, sizeof tmp, "0x%08X", v); break;
        case 's': { char s[200]; read_cstr(m, v, s, sizeof s); spec[sl++] = 's'; spec[sl] = 0; snprintf(tmp, sizeof tmp, spec, s); break; }
        default: tmp[0] = 0; break;
        }
        p++;
        { int l = (int)strlen(tmp); if (o + l < (int)sizeof out - 1) { memcpy(out + o, tmp, (size_t)l); o += l; } }
    }
    #undef NEXTARG
    while (o > 0 && (out[o - 1] == '\n' || out[o - 1] == '\r')) o--;
    out[o] = 0;
    if (m->h.log) m->h.log(m->h.ud, u5i_now(m), out);
}

/* ------------------------------------------------------------------ boot-ROM export HLE */
/* Export #28: mix 'nch' stereo streams with Q15 gains into dst (the player's software volume / playback gain).
 * Same contract as the firmware's own 3- and 4-channel versions (0x1241A4 / 0x124280): r0 = nch, r1 = frames,
 * r2 -> table of {u32 src, i16 gain, pad}, 8 bytes each, r3 = dst. Samples are packed 16-bit L (low) / R (high).
 * Per channel and frame: out = hi16(sat32(2 * sum(sample * gain))). */
static void rom_mix(u5m *m, uint32_t nch, uint32_t frames, uint32_t tab, uint32_t dst)
{
    uint32_t *src[4] = {0, 0, 0, 0}, *out; int16_t gain[4]; uint32_t c, i;
    if (nch < 1 || nch > 4 || !frames || frames > 16384) return;
    out = (uint32_t *)malloc((size_t)frames * 4);
    if (!out) return;
    for (c = 0; c < nch; c++) {
        uint32_t e[2]; src[c] = (uint32_t *)calloc(frames, 4);
        if (!src[c] || u5i_vread(m, tab + 8 * c, e, 8)) { gain[c] = 0; continue; }
        gain[c] = (int16_t)(e[1] & 0xFFFF);
        if (u5i_vread(m, e[0], src[c], frames * 4)) memset(src[c], 0, (size_t)frames * 4);
    }
    for (i = 0; i < frames; i++) {
        uint32_t accl = 0, accr = 0; int64_t l, r;
        for (c = 0; c < nch; c++) {
            if (!src[c]) continue;
            accl += (uint32_t)((int32_t)(int16_t)(src[c][i] & 0xFFFF) * (int32_t)gain[c]);
            accr += (uint32_t)((int32_t)(int16_t)(src[c][i] >> 16) * (int32_t)gain[c]);
        }
        l = (int64_t)(int32_t)accl * 2; r = (int64_t)(int32_t)accr * 2;
        if (l > 0x7FFFFFFF) l = 0x7FFFFFFF; else if (l < -0x80000000LL) l = -0x80000000LL;
        if (r > 0x7FFFFFFF) r = 0x7FFFFFFF; else if (r < -0x80000000LL) r = -0x80000000LL;
        out[i] = ((uint32_t)r & 0xFFFF0000u) | (((uint32_t)l >> 16) & 0xFFFFu);
    }
    u5i_vwrite(m, dst, out, frames * 4);
    for (c = 0; c < nch; c++) free(src[c]);
    free(out);
}

/* Exports #33 / #34: the sample-rate converter between a decoder ring and the DAC mixer (callers: 0x100C0C).
 * Ring descriptor: {base, capacity, wrap (0xFFFFFFFF = linear), write index, read index}, in 4-byte stereo frames.
 *   #33(ring)                             -> free frames
 *   #34(ctx, src ring, n_in, dst ring, n_out) -> frames produced; advances src.read and dst.write.
 *     0 makes the caller fall back to a plain copy.
 * ctx+0x77C holds the rate class, ctx+0x7AC the stream's rate. Classes 0..4 go through an intermediate 40 kHz ring
 * (ctx+0x5E0); the second step is called with ctx+0x2F0. */
static uint32_t src_fill(const uint32_t *rb)
{
    uint32_t n = rb[3] - rb[4];
    if (rb[2] != 0xFFFFFFFFu && rb[3] < rb[4]) n += rb[2];
    return n;
}
static uint32_t rom_src_free(u5m *m, uint32_t ring)
{
    uint32_t rb[5], n;
    if (u5i_vread(m, ring, rb, 20)) return 0;
    n = src_fill(rb);
    return n < rb[1] ? rb[1] - n : 0;
}
static uint32_t rom_src_run(u5m *m, uint32_t ctx, uint32_t srcp, uint32_t dstp, uint32_t n_out)
{
    uint32_t s[5], d[5], avail, room, done = 0, fr, rate, k; int slot, j; double step, cut, frac;
    if (u5i_vread(m, srcp, s, 20) || u5i_vread(m, dstp, d, 20) || !s[2] || !d[2]) return 0;
    if (dstp == ctx + 0x5E0) step = vr32(m, ctx + 0x7AC) / 40000.0;
    else if (srcp == ctx + 0x5E0 - 0x2F0) step = 40000.0 / 44100.0;
    else { rate = vr32(m, ctx + 0x7AC); step = rate / 44100.0; }
    if (!(step > 0.1 && step < 4.0)) return 0;
    for (slot = 0; slot < SRC_SLOTS; slot++) if (m->src[slot].ctx == ctx) break;
    if (slot == SRC_SLOTS) { slot = (int)(m->src_next++ % SRC_SLOTS); memset(&m->src[slot], 0, sizeof m->src[slot]); m->src[slot].ctx = ctx; }
    avail = src_fill(s); room = d[1] - src_fill(d);
    if (d[2] == 0xFFFFFFFFu) room = room > 2 ? room - 2 : 0;       /* a linear target has two spare frames */
    if (n_out > room) n_out = room;
    cut = step > 1.0 ? 0.95 / step : 0.95; frac = m->src[slot].frac;
    while (done < n_out) {
        double l = 0, r = 0, sum = 0;
        while (frac >= 1.0 && avail) {
            u5i_vread(m, s[0] + 4 * s[4], &fr, 4);
            if (++s[4] == s[2]) s[4] = 0;
            avail--; frac -= 1.0;
            memmove(m->src[slot].hist[0], m->src[slot].hist[1], sizeof m->src[slot].hist - 4);
            memcpy(m->src[slot].hist[SRC_TAPS - 1], &fr, 4);
        }
        if (frac >= 1.0) break;
        for (j = 0; j < SRC_TAPS; j++) {                            /* Hann-windowed sinc around the point between the middle taps */
            double x = j - (SRC_TAPS / 2 - 1) - frac, y = 3.14159265358979 * x, w;
            w = (fabs(x) < 1e-9 ? cut : sin(y * cut) / y) * (0.5 + 0.5 * cos(y / (SRC_TAPS / 2)));
            sum += w; l += w * m->src[slot].hist[j][0]; r += w * m->src[slot].hist[j][1];
        }
        l = floor(l / sum + 0.5); r = floor(r / sum + 0.5);
        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
        k = ((uint32_t)(uint16_t)(int16_t)r << 16) | (uint16_t)(int16_t)l;
        u5i_vwrite(m, d[0] + 4 * d[3], &k, 4);
        if (++d[3] == d[2]) d[3] = 0;
        done++; frac += step;
    }
    m->src[slot].frac = frac;
    vw32(m, srcp + 16, s[4]); vw32(m, dstp + 12, d[3]);
    return done;
}

static void rom_call(u5m *m, int i)
{
    uint32_t r[4], out0 = 0, out1 = 0; int k, has1 = 0;
    for (k = 0; k < 4; k++) r[k] = u5_get_reg(m->cpu, k);
    m->rom_calls[i]++;
    if (i == 28 || i == 29) {                               /* mix r0 streams with Q15 gains (#28: one, #29: two) */
        rom_mix(m, r[0], r[1], r[2], r[3]);
    } else if (i == 33) { out0 = rom_src_free(m, r[0]);
    } else if (i == 34) { out0 = rom_src_run(m, r[0], r[1], r[3], vr32(m, u5_get_reg(m->cpu, 13)));
    } else if (i == 27) {                                          /* soft-float double multiply (r1:r0) * (r3:r2) */
        double a, b, p; uint64_t ua = ((uint64_t)r[1] << 32) | r[0], ub = ((uint64_t)r[3] << 32) | r[2], up;
        memcpy(&a, &ua, 8); memcpy(&b, &ub, 8); p = a * b; memcpy(&up, &p, 8);
        out0 = (uint32_t)up; out1 = (uint32_t)(up >> 32); has1 = 1;
    } else {
        m->rom_unknown_total++;
        if (++m->rom_unknown[i] <= 3) u5i_note(m, "[rom] unknown export #%d(0x%X, 0x%X, 0x%X, 0x%X) from LR=0x%X -> 0", i, r[0], r[1], r[2], r[3], u5_get_reg(m->cpu, 14));
    }
    u5_set_reg(m->cpu, 0, out0);
    if (has1) u5_set_reg(m->cpu, 1, out1);
}

/* ------------------------------------------------------------------ drive layer HLE */
static const char *STUB_NAMES[STORAGE_NSTUB] = {
    "m_init", "m_alloc", "m_discover", "m_table", "m_getinfo", "m_setinfo", "m_erase", "m_shutdown", "m_x8", "m_x9",
    "d_init", "d_getinfo", "d_setinfo", "d_read", "d_write", "d_erase", "d_flush", "d_x7", "d_x8", "d_x9" };

static int locate(u5m *m)
{
    static const uint8_t sig[16] = {0x30,0xb5,0x04,0x1c,0x00,0x23,0x27,0x48,0x03,0x70,0x27,0x48,0x03,0x68,0x9c,0x42};
    uint8_t *img = (uint8_t *)calloc(0x100000, 1); uint32_t pos = 0, k, i; int found = -1;
    if (!img) return -1;
    while (pos + 16 <= m->sblen) {
        uint8_t op = m->sb[pos + 1]; uint32_t a, l;
        memcpy(&a, m->sb + pos + 4, 4); memcpy(&l, m->sb + pos + 8, 4);
        if (op == 2) {
            if (a + l <= 0x100000 && pos + 16 + l <= m->sblen) memcpy(img + a, m->sb + pos + 16, l);
            pos += 16 + ((l + 15) & ~15u);
        } else if (op == 4) break; else pos += 16;
    }
    for (k = 0; k + 16 <= 0x100000; k++) if (img[k] == sig[0] && !memcmp(img + k, sig, 16)) { found = (int)k; break; }
    if (found >= 0) {
        uint16_t h; uint32_t litaddr; k = (uint32_t)found;
        memcpy(&h, img + k + 0x1C, 2);
        if ((h & 0xF800) != 0x4800) found = -2;
        else {
            litaddr = ((k + 0x1C + 4) & ~3u) + (uint32_t)(h & 0xFF) * 4;
            if (litaddr + 4 > 0x100000) found = -2;
            else {
                uint32_t o0;
                memcpy(&m->media_table, img + litaddr, 4);
                m->drive_table = m->media_table + 0xD8; m->drive_count = m->media_table + 0x10;
                if (m->drive_table + 4 > 0x100000) found = -2;
                else { memcpy(&o0, img + m->drive_table, 4); for (i = 0; i < 6; i++) m->drive_objs[i] = o0 + 0x3C * i; }
            }
        }
    }
    free(img);
    if (found < 0) return -1;
    m->media_init_wrapper = (uint32_t)found;
    u5i_note(m, "[hle] layout: media=0x%X drives=0x%X count=0x%X objs=0x%X media_init=0x%X", m->media_table, m->drive_table,
             m->drive_count, m->drive_objs[0], m->media_init_wrapper);
    return 0;
}

static void storage_install(u5m *m)
{
    int i; uint32_t a = STORAGE_STUB;
    static const uint8_t stub[4] = {0x70, 0x47, 0xC0, 0x46};          /* bx lr ; nop */
    for (i = 0; i < STORAGE_NSTUB; i++, a += 4) u5i_pwrite(m, a, stub, 4);
    m->media_api = a; a += 4 * 10; m->drive_api = a;
    for (i = 0; i < 10; i++) { uint32_t w = (STORAGE_STUB + 4 * (uint32_t)i) | 1; u5i_pwrite(m, m->media_api + 4 * (uint32_t)i, &w, 4); }
    for (i = 0; i < 10; i++) { uint32_t w = (STORAGE_STUB + 4 * (uint32_t)(10 + i)) | 1; u5i_pwrite(m, m->drive_api + 4 * (uint32_t)i, &w, 4); }
    for (i = 0; i < STORAGE_NSTUB; i++) u5_hle_add(m->cpu, STORAGE_STUB + 4 * (uint32_t)i);
}

static void patch_tables(u5m *m)
{
    int i;
    if (m->patched) return;
    m->patched = 1;
    vw32(m, m->media_table + 4, m->media_api);
    for (i = 0; i < m->ndrives; i++) { vw32(m, m->drive_table + 8 * (uint32_t)i, m->drive_objs[i]); vw32(m, m->drive_table + 8 * (uint32_t)i + 4, m->drive_api); }
    u5i_note(m, "[hle] patched media/drive API tables");
}

static void fill_drives(u5m *m)
{
    uint32_t media = vr32(m, m->media_table); int i;
    for (i = 0; i < m->ndrives; i++) {
        uint32_t o = m->drive_objs[i]; const u5drive *d = &m->drives[i]; uint8_t zero[0x3C] = {0}; uint64_t bytes = (uint64_t)d->nsect * d->sector;
        u5i_vwrite(m, o, zero, 0x3C);
        { uint8_t one = 1; u5i_vwrite(m, o + 1, &one, 1); }          /* present */
        vw32(m, o + 0x04, d->nsect); vw32(m, o + 0x08, d->type); vw32(m, o + 0x0C, d->tag); vw32(m, o + 0x10, media);
        u5i_vwrite(m, o + 0x14, &bytes, 8);
        vw32(m, o + 0x1C, d->sector); vw32(m, o + 0x20, d->sector); vw32(m, o + 0x24, d->nsect); vw32(m, o + 0x2C, d->sector * 64);
        vw32(m, o + 0x30, media);                                       /* owning media (flush path reads media+0x20) */
        vw32(m, o + 0x38, NULL_CTX);                                    /* empty NAND-mapper context */
    }
    vw32(m, m->drive_count, (uint32_t)m->ndrives);
    if (media) { uint8_t one = 1; u5i_vwrite(m, media + 4, &one, 1); }
}

static int drive_of(const u5m *m, uint32_t obj) { int i; for (i = 0; i < m->ndrives; i++) if (m->drive_objs[i] == obj) return i; return -1; }

static void storage_call(u5m *m, int idx)
{
    uint32_t r[4], ret = 0; int k, d;
    for (k = 0; k < 4; k++) r[k] = u5_get_reg(m->cpu, k);
    if (idx == 0) {                                                     /* m_init */
        uint32_t media = vr32(m, m->media_table);
        if (media) { uint8_t one = 1; u5i_vwrite(m, media + 4, &one, 1); }
        u5i_note(m, "[hle] MediaInit -> 0");
    } else if (idx == 2) {                                              /* m_discover */
        fill_drives(m); u5i_note(m, "[hle] MediaDiscoverAllocation -> %d drives", m->ndrives);
    } else if (idx == 10) {                                             /* d_init */
        uint8_t one = 1; d = drive_of(m, r[0]); u5i_vwrite(m, r[0], &one, 1);
        u5i_note(m, "[hle] DriveInit tag=0x%02X", d >= 0 ? m->drives[d].tag : 0u);
    } else if (idx == 11) {                                             /* d_getinfo */
        d = drive_of(m, r[0]);
        if (r[1] == 0x11) {
            /* system drive: locate an SB section by tag (the VMI pager asks for 'pvmi'): in [tag] out [tag, length, byte offset] */
            uint32_t tag = vr32(m, r[2]); ret = ERR_UNSUPPORTED;
            if (d >= 0 && m->drives[d].type == 1 && m->drives[d].sector >= 64) {
                uint8_t *hdr = (uint8_t *)malloc(m->drives[d].sector);
                if (hdr && m->h.drive_read && !m->h.drive_read(m->h.ud, d, 0, hdr)) {
                    uint16_t hb, sc; uint32_t i;
                    memcpy(&hb, hdr + 0x2C, 2); memcpy(&sc, hdr + 0x2E, 2);
                    for (i = 0; i < sc && (uint32_t)hb * 16 + 16 * i + 16 <= m->drives[d].sector; i++) {
                        uint32_t sid, off, ln;
                        memcpy(&sid, hdr + hb * 16 + 16 * i, 4); memcpy(&off, hdr + hb * 16 + 16 * i + 4, 4); memcpy(&ln, hdr + hb * 16 + 16 * i + 8, 4);
                        if (sid == tag) { vw32(m, r[2] + 4, ln * 16); vw32(m, r[2] + 8, off * 16); ret = 0; break; }
                    }
                }
                free(hdr);
            }
            u5i_note(m, "[hle] DriveGetInfo(0x11 section 0x%08X) tag=0x%02X -> 0x%X", tag, d >= 0 ? m->drives[d].tag : 0u, ret);
        } else if (r[1] == 0x13) { vw32(m, r[2], 1); ret = 0; }       /* driver tunable: report 1 unit */
        else ret = ERR_UNSUPPORTED;                                     /* let the generic code read the fields */
    } else if (idx == 12) {
        d = drive_of(m, r[0]); u5i_note(m, "[hle] DriveSetInfo tag=0x%02X selector=0x%X value=0x%X -> 0", d >= 0 ? m->drives[d].tag : 0u, r[1], vr32(m, r[2]));
    } else if (idx == 13) {                                             /* d_read(drive, sector, buf) */
        d = drive_of(m, r[0]);
        if (d < 0) ret = ERR_NODRIVE;
        else {
            uint32_t ss = m->drives[d].sector; uint8_t *buf = (uint8_t *)calloc(ss, 1);
            if (buf) { if (m->h.drive_read) m->h.drive_read(m->h.ud, d, r[1], buf); u5i_vwrite(m, r[2], buf, ss); free(buf); }
        }
    } else if (idx == 14) {                                             /* d_write(drive, sector, buf) */
        d = drive_of(m, r[0]);
        if (d < 0) ret = ERR_NODRIVE;
        else {
            uint32_t ss = m->drives[d].sector; uint8_t *buf = (uint8_t *)malloc(ss);
            if (buf) { if (!u5i_vread(m, r[2], buf, ss) && m->h.drive_write) m->h.drive_write(m->h.ud, d, r[1], buf); free(buf); }
            u5i_note(m, "[hle] WriteSector tag=0x%02X sector=%u", m->drives[d].tag, r[1]);
        }
    } else if (idx == 16) {                                             /* d_flush */
    } else u5i_note(m, "[hle] %s(0x%X, 0x%X, 0x%X, 0x%X) -> 0", STUB_NAMES[idx], r[0], r[1], r[2], r[3]);
    u5_set_reg(m->cpu, 0, ret);
}

/* ------------------------------------------------------------------ HLE dispatch */
/* 1.57 KR, at the start: ldr r0,[sp,#4] (the last volume); cmp r0,#15; bls 1f; movs r0,#15; str r0,[sp,#4]; 1: bl set_volume.
 * The switch-on sound comes right after. */
#define VOLUME_LIMIT 0x163CEAu
#define VOLUME_SET   0x163CF2u

static int hle(u5cpu *c, uint32_t pc, void *ud)
{
    u5m *m = (u5m *)ud;
    if (pc == VOLUME_LIMIT && m->start_volume) {
        static const uint8_t want[10] = { 0x01, 0x98, 0x0F, 0x28, 0x01, 0xD9, 0x0F, 0x20, 0x01, 0x90 }; uint8_t b[10]; uint32_t v = (uint32_t)m->start_volume;
        if (!u5i_vread(m, pc - 2, b, 10) && !memcmp(b, want, 10) && !u5i_vwrite(m, u5_get_reg(c, 13) + 4, &v, 4)) { u5_set_reg(c, 0, v); u5_branch(c, VOLUME_SET | 1); return 1; }
        return 0;
    }
    if (pc >= U5_ROM_STUBS && pc < U5_ROM_STUBS + 4 * U5_ROM_N && !(pc & 3)) { rom_call(m, (int)((pc - U5_ROM_STUBS) >> 2)); u5_branch(c, u5_get_reg(c, 14)); return 1; }
    if (pc >= STORAGE_STUB && pc < STORAGE_STUB + 4 * STORAGE_NSTUB && !(pc & 3)) { storage_call(m, (int)((pc - STORAGE_STUB) >> 2)); u5_branch(c, u5_get_reg(c, 14)); return 1; }
    if (pc == m->log_fn) { log_print(m); return 0; }
    if (pc == m->media_init_wrapper) { patch_tables(m); return 0; }
    return 0;
}

/* ------------------------------------------------------------------ public API */
u5m *u5m_new(const u5host *host)
{
    u5m *m = (u5m *)calloc(1, sizeof *m);
    if (!m) return 0;
    if (host) m->h = *host;
    m->lo = (uint8_t *)calloc(RAM_LO_SIZE, 1);
    m->hivec = (uint8_t *)calloc(HIVEC_SIZE, 1); m->plain = (uint8_t *)calloc(PLAIN_SIZE, 1); m->mmio = (uint8_t *)calloc(MMIO_SIZE, 1);
    m->cpu = u5_new();
    if (!m->lo || !m->hivec || !m->plain || !m->mmio || !m->cpu) { u5m_free(m); return 0; }
    u5d_init(m);
    u5_map_ram(m->cpu, RAM_LO_BASE, RAM_LO_SIZE, m->lo);
    u5_map_ram(m->cpu, PLAIN_BASE, PLAIN_SIZE, m->plain);
    u5_map_ram(m->cpu, HIVEC_BASE, HIVEC_SIZE, m->hivec);
    u5_set_mmio(m->cpu, mmio_read, mmio_write, m);
    u5_set_hle(m->cpu, hle, m);
    /* boot-ROM export table, stubs and native helpers; the table base is published at 0xFFFFFFF0 */
    memcpy(m->hivec + (U5_ROM_BASE - HIVEC_BASE), u5_rom_img, U5_ROM_SIZE);
    { uint32_t tb = U5_ROM_PTR; memcpy(m->hivec + 0xFFF0, &tb, 4); }
    { int i; for (i = 0; i < U5_ROM_N; i++) u5_hle_add(m->cpu, U5_ROM_STUBS + 4 * (uint32_t)i); }
    m->rtc_secbase = 800000000u;
    m->frozen = 1; m->last_irq = -1;
    return m;
}
void u5m_free(u5m *m)
{
    if (!m) return;
    u5d_free(m); u5_free(m->cpu);
    free(m->lo); free(m->dram); free(m->hivec); free(m->plain); free(m->mmio); free(m->sb); free(m);
}
void u5m_set_drive(u5m *m, int slot, uint32_t tag, uint32_t type, uint32_t sector_size, uint32_t nsect)
{
    if (slot < 0 || slot > 5) return;
    m->drives[slot].tag = tag; m->drives[slot].type = type; m->drives[slot].sector = sector_size; m->drives[slot].nsect = nsect;
    if (slot + 1 > m->ndrives) m->ndrives = slot + 1;
}
void u5m_set_rtc(u5m *m, uint32_t s) { m->rtc_secbase = s; }
uint32_t u5m_get_rtc(const u5m *m) { return m->rtc_secbase + (uint32_t)(m->t / U5_TICKS_PER_SEC); }
/* HW_RTC_PERSISTENT0..5: battery-backed, they survive a power-off */
void u5m_set_persistent(u5m *m, int n, uint32_t v) { if (n >= 0 && n < 6) R(m, D_RTC, 0x60 + 0x10 * n) = v; }
uint32_t u5m_audio_reg(u5m *m, uint32_t off) { return off < 0x1000 ? m->r[D_AUDIO][off >> 2] : 0; }
uint32_t u5m_get_persistent(const u5m *m, int n) { return n >= 0 && n < 6 ? R(m, D_RTC, 0x60 + 0x10 * n) : 0; }
void u5m_set_verbose(u5m *m, int on) { m->verbose = on; }
u5cpu *u5m_cpu(u5m *m) { return m->cpu; }
const char *u5m_halt(const u5m *m) { return m->halted ? m->halt_msg : 0; }
uint64_t u5m_time(const u5m *m) { return m->t; }
uint32_t u5m_irq_count(const u5m *m, int irq) { return (irq >= 0 && irq < 64) ? m->irq_count[irq] : 0; }
uint32_t u5m_stat(const u5m *m, int w)
{
    switch (w) {
    case 0: return m->stat_rd; case 1: return m->stat_wr;
    case 2: return u5_exc_count(m->cpu, 3) + u5_exc_count(m->cpu, 4);
    case 3: return (uint32_t)m->unmodelled_seen; case 4: return m->rom_unknown_total;
    default: return 0;
    }
}
void u5m_set_start_volume(u5m *m, int v) { m->start_volume = v < 0 ? 0 : v > 30 ? 30 : v; if (v > 0) u5_hle_add(m->cpu, VOLUME_LIMIT); }
int u5m_peek(u5m *m, uint32_t va, uint8_t *buf, uint32_t n) { return u5i_vread(m, va, buf, n); }

void u5m_press(u5m *m, int step, uint64_t at, uint64_t hold)
{
    uint64_t now = u5i_now(m);
    u5i_schedule(m, at > now ? at - now : 0, EV_BTN, (uint32_t)step, 0, 0, 0);
    u5i_schedule(m, (at + hold) > now ? at + hold - now : 0, EV_BTN, (uint32_t)-1, 0, 0, 0);
}
void u5m_button(u5m *m, int step) { u5d_button(m, step); }

int u5m_boot(u5m *m, const uint8_t *sb, uint32_t len)
{
    uint32_t pos = 0; static const uint8_t sig[12] = {0x0c,0xb4,0xf0,0xb5,0x04,0x1c,0x0e,0x1c,0xc0,0x20,0xff,0xf7};
    free(m->sb); m->sb = (uint8_t *)malloc(len ? len : 1);
    if (!m->sb) { u5i_halt(m, "out of memory"); return -1; }
    memcpy(m->sb, sb, len); m->sblen = len;
    m->log_fn = 0x84CC;                                                   /* 1.10 default; 1.57 is found by its prologue */
    while (pos + 16 <= len) {
        uint8_t op = sb[pos + 1]; uint32_t a, l, k;
        memcpy(&a, sb + pos + 4, 4); memcpy(&l, sb + pos + 8, 4);
        if (op == 2) {
            for (k = 0; k + 12 <= l && pos + 16 + k + 12 <= len; k++) if (sb[pos + 16 + k] == sig[0] && !memcmp(sb + pos + 16 + k, sig, 12)) { m->log_fn = a + k; pos = len; break; }
            if (pos >= len) break;
            pos += 16 + ((l + 15) & ~15u);
        } else if (op == 4) break; else pos += 16;
    }
    if (locate(m)) { u5i_halt(m, "MediaInit wrapper not found in boot section"); return -1; }
    storage_install(m);
    u5_hle_add(m->cpu, m->log_fn); u5_hle_add(m->cpu, m->media_init_wrapper);
    u5_set_reg(m->cpu, 13, STACK0); u5_set_reg(m->cpu, 14, RETTRAP);
    m->frozen = 1; pos = 0;
    while (pos + 16 <= len) {
        uint8_t op = sb[pos + 1]; uint32_t a, l, d;
        memcpy(&a, sb + pos + 4, 4); memcpy(&l, sb + pos + 8, 4); memcpy(&d, sb + pos + 12, 4);
        if (op == 2) {
            if (pos + 16 + l > len || u5i_pwrite(m, a, sb + pos + 16, l)) { u5i_halt(m, "LOAD outside memory: 0x%X+0x%X", a, l); return -1; }
            pos += 16 + ((l + 15) & ~15u);
        } else if (op == 3) {
            uint32_t i; for (i = 0; i < l; i++) { uint8_t b = (uint8_t)(d >> (8 * (i & 3))); if (u5i_pwrite(m, a + i, &b, 1)) break; }
            pos += 16;
        } else if (op == 5) {
            if (a != 0xEC) {                       /* init stubs (0xEC = DRAM calibration, skipped) */
                u5_set_reg(m->cpu, 0, d); u5_set_reg(m->cpu, 1, 0); u5_set_reg(m->cpu, 14, RETTRAP); u5_set_reg(m->cpu, 13, STACK0);
                u5_set_stop_pc(m->cpu, RETTRAP); u5_branch(m->cpu, a & ~1u);
                u5_run(m->cpu, 4000000); u5_set_stop_pc(m->cpu, 0xFFFFFFFFu);
                if (m->halted) return -1;
            }
            pos += 16;
        } else if (op == 4) {
            u5_branch(m->cpu, a & ~1u); break;
        } else if (op == 0 || op == 1 || op == 6) pos += 16;
        else break;
    }
    m->ic0 = u5_icount(m->cpu); m->frozen = 0;
    u5i_schedule(m, TICK_INSNS, EV_TICK, 0, 0, 0, 0);                      /* stand-in OS tick until the firmware owns timer 0 */
    return 0;
}

static void dispatch(u5m *m, const u5ev *e)
{
    if (e->type == EV_TICK) {
        if (m->tick_on && !u5d_tim_owns_tick(m)) u5i_raise_irq(m, IRQ_TIMER0);
        u5i_schedule(m, TICK_INSNS, EV_TICK, 0, 0, 0, 0);
    } else u5d_event(m, e);
}

int u5m_run(u5m *m, uint64_t ticks)
{
    uint64_t end = m->t + ticks;
    while (m->t < end && !m->halted) {
        uint64_t lim, n, ex; int r;
        while (m->nev && m->ev[0].when <= m->t) {                            /* due events */
            u5ev e = m->ev[0]; int i;
            for (i = 1; i < m->nev; i++) m->ev[i - 1] = m->ev[i];
            m->nev--; dispatch(m, &e);
        }
        u5_irq(m->cpu, m->pending != 0);
        lim = m->nev ? m->ev[0].when : end;
        if (lim > end) lim = end;
        if (lim > m->t + SLICE) lim = m->t + SLICE;
        n = lim > m->t ? lim - m->t : 1;
        m->slice_end = m->t + n; m->ic0 = u5_icount(m->cpu);
        r = u5_run(m->cpu, n);
        ex = u5_icount(m->cpu) - m->ic0; m->t += ex; m->ic0 = u5_icount(m->cpu);
        if (r == U5_STOP_BUSERR) u5i_halt(m, "UNMAPPED 0x%X PC=0x%X", u5_bus_addr(m->cpu), u5_get_reg(m->cpu, 15));
        else if (r == U5_STOP_WFI) {
            m->tick_on = 1;
            if (!(u5_get_cpsr(m->cpu) & 0x80) && !m->pending) {
                uint64_t nt;
                if (!m->nev) { u5i_halt(m, "WFI with nothing scheduled"); break; }
                nt = m->ev[0].when > m->t + 1 ? m->ev[0].when : m->t + 1;
                m->idle_ticks += nt - m->t; m->t = nt;
            }
        }
        if (u5_exc_count(m->cpu, 3) + u5_exc_count(m->cpu, 4) > 20000000u) u5i_halt(m, "abort storm");
    }
    return m->halted;
}

/* ------------------------------------------------------------------ snapshot */
#define SNAP_MAGIC1 0x31435535u           /* "U5C1": no AUDIOIN, no power switch */
#define SNAP_MAGIC 0x32435535u            /* "U5C2" */
typedef struct { uint8_t *p; size_t n, cap, pos; int loading, err; } u5snap;

static void snap_io(void *ctx, void *p, size_t n)
{
    u5snap *S = (u5snap *)ctx;
    if (S->err) return;
    if (S->loading) {
        if (S->pos + n > S->n) { S->err = 1; return; }
        memcpy(p, S->p + S->pos, n); S->pos += n;
    } else {
        if (S->n + n > S->cap) {
            size_t nc = S->cap ? S->cap * 2 : (1u << 20); uint8_t *np;
            while (nc < S->n + n) nc *= 2;
            np = (uint8_t *)realloc(S->p, nc);
            if (!np) { S->err = 1; return; }
            S->p = np; S->cap = nc;
        }
        memcpy(S->p + S->n, p, n); S->n += n;
    }
}
/* big memories: 4 KiB pages, all-zero pages are skipped */
static void snap_mem(u5snap *S, uint8_t *mem, size_t size)
{
    size_t off;
    for (off = 0; off < size && !S->err; off += 4096) {
        size_t n = size - off < 4096 ? size - off : 4096; uint8_t nz = 0;
        if (!S->loading) { size_t i; for (i = 0; i < n; i++) if (mem[off + i]) { nz = 1; break; } }
        snap_io(S, &nz, 1);
        if (nz) snap_io(S, mem + off, n);
        else if (S->loading) memset(mem + off, 0, n);
    }
}

static void snap_dram(u5m *m, u5snap *S)                     /* same format as snap_mem, without needing the memory */
{
    uint32_t i; uint8_t nz = 0;
    if (S->loading) for (i = 0; i < DRAM_SIZE / 4096 && !m->dram; i++) {
        if (S->err || S->pos + i >= S->n) { S->err = 1; return; }
        if (S->p[S->pos + i] && !dram_need(m)) { S->err = 1; return; }
    }
    if (m->dram) snap_mem(S, m->dram, DRAM_SIZE);
    else if (S->loading) S->pos += DRAM_SIZE / 4096;
    else for (i = 0; i < DRAM_SIZE / 4096; i++) snap_io(S, &nz, 1);
}

static void snap_state(u5m *m, u5snap *S)
{
    int d, i; uint32_t magic = SNAP_MAGIC, cnt, row; uint8_t blank[NAND_FULL];
    #define F(x) snap_io(S, &(x), sizeof(x))
    magic = SNAP_MAGIC; F(magic);
    if (S->loading && magic != SNAP_MAGIC && magic != SNAP_MAGIC1) { S->err = 1; return; }
    u5_state_io(m->cpu, snap_io, S, S->loading);
    snap_mem(S, m->lo, RAM_LO_SIZE); snap_dram(m, S); snap_mem(S, m->hivec, HIVEC_SIZE);
    snap_mem(S, m->plain, PLAIN_SIZE); snap_mem(S, m->mmio, MMIO_SIZE);
    for (d = 0; d < (magic == SNAP_MAGIC1 ? NDEV_V1 : NDEV); d++) snap_mem(S, (uint8_t *)m->r[d], 0x1000 * 4);
    F(m->t); F(m->ev); F(m->nev); F(m->seq); F(m->pending); F(m->irq_count); F(m->last_irq);
    F(m->tick_on); F(m->wfi_seen); F(m->idle_ticks);
    F(m->poll); F(m->unmodelled_seen); F(m->stat_rd); F(m->stat_wr);
    F(m->tim_due); F(m->tim_has); F(m->tim_gen); F(m->tim_step); F(m->tim_prog);
    F(m->apbh_phore); F(m->apbh_busy); F(m->apbx_phore); F(m->apbx_dac_busy); F(m->apbx_dac_gen);
    F(m->dcp_keys); F(m->dcp_kidx); F(m->dcp_kword); F(m->digctl_us); F(m->digctl_has); F(m->rtc_secbase);
    F(m->lradc_ch); F(m->lradc_running); F(m->lradc_period);
    F(m->nand_ecc_reads); F(m->aux_size); F(m->lcd_bytes); F(m->uart_n);
    F(m->rom_calls); F(m->rom_unknown); F(m->rom_unknown_total);
    F(m->drives); F(m->ndrives); F(m->patched);
    F(m->log_fn); F(m->media_init_wrapper); F(m->media_table); F(m->drive_table); F(m->drive_count);
    F(m->drive_objs); F(m->media_api); F(m->drive_api); F(m->stat_aborts);
    /* NAND chip: registers, then the programmed rows only */
    F(m->nand.ident); F(m->nand.cmd); F(m->nand.addr); F(m->nand.naddr); F(m->nand.out); F(m->nand.outlen);
    F(m->nand.optr); F(m->nand.prog); F(m->nand.has_prog); F(m->nand.prog_row); F(m->nand.col);
    memset(blank, 0, sizeof blank);
    if (S->loading) {
        for (i = 0; i < (int)(NAND_PPB * NAND_BLOCKS); i++) { free(m->nand.store[i]); m->nand.store[i] = 0; }
        F(cnt);
        while (cnt-- && !S->err) {
            F(row);
            if (row >= NAND_PPB * NAND_BLOCKS) { S->err = 1; break; }
            m->nand.store[row] = (uint8_t *)malloc(NAND_FULL);
            if (!m->nand.store[row]) { S->err = 1; break; }
            snap_io(S, m->nand.store[row], NAND_FULL);
        }
    } else {
        cnt = 0; for (row = 0; row < NAND_PPB * NAND_BLOCKS; row++) if (m->nand.store[row]) cnt++;
        F(cnt);
        for (row = 0; row < NAND_PPB * NAND_BLOCKS; row++) if (m->nand.store[row]) { F(row); snap_io(S, m->nand.store[row], NAND_FULL); }
    }
    if (magic == SNAP_MAGIC) { F(m->src); F(m->src_next); F(m->psw_level); F(m->apbx_adc_busy); F(m->apbx_adc_gen); }
    #undef F
}

uint8_t *u5m_save(u5m *m, uint64_t *len)
{
    u5snap S; memset(&S, 0, sizeof S);
    snap_state(m, &S);
    if (S.err) { free(S.p); *len = 0; return 0; }
    *len = S.n; return S.p;
}
void u5m_buf_free(void *p) { free(p); }

int u5m_load(u5m *m, const uint8_t *data, uint64_t len)
{
    u5snap S; int i; memset(&S, 0, sizeof S);
    S.p = (uint8_t *)data; S.n = (size_t)len; S.loading = 1;
    snap_state(m, &S);
    if (S.err) { u5i_halt(m, "snapshot load failed"); return -1; }
    /* wiring that the snapshot does not carry */
    m->halted = 0; m->halt_msg[0] = 0; m->frozen = 0; m->ic0 = u5_icount(m->cpu); m->slice_end = m->t;
    u5_irq(m->cpu, m->pending != 0);
    for (i = 0; i < STORAGE_NSTUB; i++) u5_hle_add(m->cpu, STORAGE_STUB + 4 * (uint32_t)i);
    if (m->log_fn) u5_hle_add(m->cpu, m->log_fn);
    if (m->media_init_wrapper) u5_hle_add(m->cpu, m->media_init_wrapper);
    if (m->start_volume) u5_hle_add(m->cpu, VOLUME_LIMIT);
    return 0;
}
