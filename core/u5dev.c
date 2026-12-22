/* u5dev - peripheral models (ported from tools/u5machine.py). */
#include <math.h>
#include "u5int.h"

const uint32_t u5d_base[NDEV] = {
    0x80000000u, /* ICOLL  */ 0x80004000u, /* APBH   */ 0x80008000u, /* ECC8   */ 0x8000C000u, /* GPMI   */
    0x80030000u, /* LCDIF  */ 0x80068000u, /* TIMROT */ 0x80070000u, /* DUART  */ 0x8005C000u, /* RTC    */
    0x8001C000u, /* DIGCTL */ 0x80044000u, /* POWER  */ 0x80064000u, /* PWM    */ 0x80028000u, /* DCP    */
    0x80040000u, /* CLKCTRL*/ 0x80058000u, /* I2C    */ 0x80050000u, /* LRADC  */ 0x80024000u, /* APBX   */
    0x80048000u, /* AUDIOOUT */ 0x8004C000u, /* AUDIOIN */
};

static uint32_t soft_reset(uint32_t off, uint32_t val)
{
    if (off == 0 && ((val >> 31) & 1)) val |= 1u << 30;     /* SFTRST set -> CLKGATE set as well */
    return val;
}

static int in_list(const uint32_t *l, int n, uint32_t v) { int i; for (i = 0; i < n; i++) if (l[i] == v) return 1; return 0; }

int u5d_sct(int d, uint32_t reg)
{
    static const uint32_t tim[] = {0x00, 0x20, 0x40, 0x60, 0x80}, dma[] = {0x00, 0x10, 0x20}, one[] = {0x00},
        gpmi[] = {0x00, 0x20, 0x60}, pwr[] = {0x00, 0x10, 0x20, 0x30}, dcp[] = {0x00, 0x10, 0x20, 0x50},
        i2c[] = {0x00, 0x40}, clk[] = {0x00, 0x20, 0x30, 0xD0, 0xE0, 0xF0, 0x100, 0x110},
        dig[] = {0x00, 0xC0}, rtc[] = {0x00, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0}, lcd[] = {0x00, 0x10};
    switch (d) {
    case D_TIMROT: return in_list(tim, 5, reg);
    case D_APBH: case D_APBX: return in_list(dma, 3, reg);
    case D_ECC8: case D_PWM: return in_list(one, 1, reg);
    case D_GPMI: return in_list(gpmi, 3, reg);
    case D_POWER: return in_list(pwr, 4, reg);
    case D_DCP: return in_list(dcp, 4, reg);
    case D_I2C: return in_list(i2c, 2, reg);
    case D_CLKCTRL: return in_list(clk, 8, reg);
    case D_DIGCTL: return in_list(dig, 2, reg);
    case D_RTC: return in_list(rtc, 7, reg);
    case D_LCDIF: return in_list(lcd, 2, reg);
    case D_LRADC: return reg < 0x150;
    case D_AUDIO: return reg < 0x110;
    case D_AUDIN: return reg < 0x80 && reg != 0x10;
    default: return 0;                                    /* ICOLL, DUART: no aliases */
    }
}

/* ------------------------------------------------------------------ NAND chip */
static uint32_t nand_row(const uint8_t *a, int n) { return a[2] | ((uint32_t)a[3] << 8) | ((uint32_t)(n > 4 ? a[4] : 0) << 16); }
static const uint8_t *nand_get(u5m *m, uint32_t row, uint8_t *tmp)
{
    if (row < NAND_PPB * NAND_BLOCKS && m->nand.store[row]) return m->nand.store[row];
    memset(tmp, 0xFF, NAND_FULL); return tmp;
}
static void nand_command(u5m *m, uint8_t c)
{
    u5nand *n = &m->nand; uint8_t tmp[NAND_FULL]; uint32_t row, col, blk, r;
    switch (c) {
    case 0xFF: n->cmd = -1; n->outlen = 0; n->has_prog = 0; break;
    case 0x90: n->cmd = 0x90; n->naddr = 0; memset(n->out, 0, 8); memcpy(n->out, n->ident, 5); n->outlen = 8; n->optr = 0; break;
    case 0x70: n->out[0] = 0xE0; n->outlen = 1; n->optr = 0; n->cmd = 0x70; break;
    case 0x00: n->cmd = 0x00; n->naddr = 0; break;
    case 0x30:
        if (n->naddr >= 4) {
            row = nand_row(n->addr, n->naddr); col = n->addr[0] | ((uint32_t)n->addr[1] << 8);
            memcpy(n->out, nand_get(m, row, tmp), NAND_FULL); n->outlen = NAND_FULL; n->optr = col;
        }
        n->cmd = 0x30; break;
    case 0x05: n->cmd = 0x05; n->naddr = 0; break;
    case 0xE0: if (n->naddr >= 2) n->optr = n->addr[0] | ((uint32_t)n->addr[1] << 8); break;
    case 0x80: n->cmd = 0x80; n->naddr = 0; memset(n->prog, 0xFF, NAND_FULL); n->has_prog = 1; break;
    case 0x85: n->cmd = 0x85; n->naddr = 0; break;
    case 0x10:
        if (n->has_prog && n->prog_row < NAND_PPB * NAND_BLOCKS) {
            const uint8_t *old = nand_get(m, n->prog_row, tmp); uint8_t *dst = n->store[n->prog_row];
            if (!dst) { dst = (uint8_t *)malloc(NAND_FULL); if (!dst) break; n->store[n->prog_row] = dst; }
            for (r = 0; r < NAND_FULL; r++) dst[r] = (uint8_t)(old[r] & n->prog[r]);
        }
        n->has_prog = 0; n->cmd = -1; break;
    case 0x60: n->cmd = 0x60; n->naddr = 0; break;
    case 0xD0:
        if (n->naddr >= 2) {
            row = n->addr[0] | ((uint32_t)n->addr[1] << 8) | ((uint32_t)(n->naddr > 2 ? n->addr[2] : 0) << 16);
            blk = row / NAND_PPB;
            if (blk < NAND_BLOCKS)
                for (r = blk * NAND_PPB; r < (blk + 1) * NAND_PPB; r++) { free(n->store[r]); n->store[r] = 0; }
        }
        n->cmd = -1; break;
    default: n->cmd = c; memset(n->out, 0, 16); n->outlen = 16; n->optr = 0; break;
    }
}
static void nand_address(u5m *m, uint8_t b)
{
    u5nand *n = &m->nand;
    if (n->naddr < 8) n->addr[n->naddr++] = b;
    if (n->cmd == 0x80 && n->naddr == 5) { n->prog_row = nand_row(n->addr, n->naddr); n->col = n->addr[0] | ((uint32_t)n->addr[1] << 8); }
    else if (n->cmd == 0x85 && n->naddr == 2) n->col = n->addr[0] | ((uint32_t)n->addr[1] << 8);
}
static void nand_write_data(u5m *m, const uint8_t *d, uint32_t len)
{
    u5nand *n = &m->nand; uint32_t i;
    if (!n->has_prog) return;
    for (i = 0; i < len; i++) { if (n->col < NAND_FULL) n->prog[n->col] = d[i]; n->col++; }
}
static void nand_read_data(u5m *m, uint8_t *dst, uint32_t len)
{
    u5nand *n = &m->nand; uint32_t i;
    for (i = 0; i < len; i++) { uint32_t k = n->optr + i; dst[i] = k < n->outlen ? n->out[k] : 0xFF; }
    n->optr += len;
}

/* ------------------------------------------------------------------ DMA / controllers */
static void gpmi_send(u5m *m, const uint8_t *d, uint32_t len)
{
    uint32_t c0 = R(m, D_GPMI, 0), sel = (c0 >> 17) & 7, incr = (c0 >> 16) & 1, i;
    for (i = 0; i < len; i++) {
        uint32_t s = sel;
        if (incr && sel == 1 && i > 0) s = 2;                 /* CLE then ALE */
        if (s == 1) nand_command(m, d[i]); else if (s == 2) nand_address(m, d[i]); else nand_write_data(m, &d[i], 1);
    }
}
static void gpmi_pio(u5m *m, int i, uint32_t v)
{
    static const uint32_t regs[6] = {0x00, 0x10, 0x20, 0x30, 0x40, 0x50};
    if (i < 6) R(m, D_GPMI, regs[i]) = v;
}
static void ecc_complete(u5m *m, int erased)
{
    if (erased) { R(m, D_ECC8, 0x10) = (0xFu << 8) | (1u << 4); R(m, D_ECC8, 0x20) = 0xFFFFFFFFu; }
    else { R(m, D_ECC8, 0x10) = 0; R(m, D_ECC8, 0x20) = 0; }
    u5i_schedule(m, DMA_DELAY, EV_ECC_DONE, 0, 0, 0, 0);
}
static void gpmi_pio_run(u5m *m)
{
    uint32_t c0 = R(m, D_GPMI, 0), mode = (c0 >> 24) & 3, ecc_on = (R(m, D_GPMI, 0x20) >> 12) & 1;
    uint32_t mask = R(m, D_GPMI, 0x20) & 0x1FF, nblk = 0, i;
    uint8_t tmp[NAND_FULL]; const uint8_t *page;
    for (i = 0; i < 8; i++) nblk += (mask >> i) & 1;
    if (mode == 1 && ecc_on) {                                /* ECC read -> the ECC8 block fills the buffers */
        int erased; uint32_t k;
        if (m->nand.outlen == NAND_FULL) page = m->nand.out; else page = nand_get(m, 0, tmp);
        erased = 1; for (k = 0; k < NAND_FULL; k++) if (page[k] != 0xFF) { erased = 0; break; }
        if (nblk && R(m, D_GPMI, 0x40)) u5i_pwrite(m, R(m, D_GPMI, 0x40), page, nblk * 512);
        if (((mask >> 8) & 1) && R(m, D_GPMI, 0x50)) u5i_pwrite(m, R(m, D_GPMI, 0x50), page + NAND_PAGE, m->aux_size);
        m->nand_ecc_reads++; ecc_complete(m, erased);
    } else if (mode == 0 && ecc_on) {                         /* ECC encode write (payload / aux via DMA) */
        if (R(m, D_GPMI, 0x40)) {
            uint8_t *buf = (uint8_t *)malloc(nblk * 512 + 1);
            if (buf) { u5i_pread(m, R(m, D_GPMI, 0x40), buf, nblk * 512); nand_write_data(m, buf, nblk * 512); free(buf); }
        }
        if (((mask >> 8) & 1) && R(m, D_GPMI, 0x50)) {
            uint8_t aux[64]; uint32_t n = m->aux_size < 64 ? m->aux_size : 64;
            u5i_pread(m, R(m, D_GPMI, 0x50), aux, n);
            m->nand.col = NAND_PAGE; nand_write_data(m, aux, n);
        }
        ecc_complete(m, 0);
    }
}

/* LCDIF byte sink */
static void lcd_send(u5m *m, const uint8_t *d, uint32_t len)
{
    uint32_t c0 = R(m, D_LCDIF, 0), dc = (c0 >> 18) & 1, cnt = c0 & 0xFFFF;
    m->lcd_bytes += len;
    if (m->h.lcd) m->h.lcd(m->h.ud, (int)dc, d, len);
    cnt = cnt ? (cnt > len ? cnt - len : 0) : 0;
    R(m, D_LCDIF, 0) = (R(m, D_LCDIF, 0) & ~0xFFFFu) | cnt;
    if (cnt == 0) R(m, D_LCDIF, 0) &= ~(1u << 16);            /* RUN clears when done */
}

static void apbh_run_chain(u5m *m, int n)
{
    uint32_t cur = R(m, D_APBH, 0x40 + n * 0x70 + 0x10); int steps = 0, irq = 0;
    m->apbh_busy[n] = 1;
    while (cur && m->apbh_phore[n] > 0 && steps < 256) {
        uint32_t nxt, cmd, buf, nw, kind, xfer, i, pio[16]; uint8_t *tmp;
        steps++;
        nxt = u5i_pread32(m, cur); cmd = u5i_pread32(m, cur + 4); buf = u5i_pread32(m, cur + 8);
        nw = (cmd >> 12) & 0xF; kind = cmd & 3; xfer = cmd >> 16;
        for (i = 0; i < nw; i++) pio[i] = u5i_pread32(m, cur + 12 + 4 * i);
        R(m, D_APBH, 0x40 + n * 0x70) = cur;                  /* CURCMDAR */
        if (n == 0) {                                          /* channel 0 = LCDIF */
            if (nw) R(m, D_LCDIF, 0) = pio[0];
            if (kind == 2 && xfer && (tmp = (uint8_t *)malloc(xfer))) { if (!u5i_pread(m, buf, tmp, xfer)) lcd_send(m, tmp, xfer); free(tmp); }
            if ((cmd >> 6) & 1) { if (m->apbh_phore[n]) m->apbh_phore[n]--; }
            if ((cmd >> 3) & 1) irq = 1;
            if (!((cmd >> 2) & 1)) break;
            cur = nxt; continue;
        }
        for (i = 0; i < nw; i++) gpmi_pio(m, (int)i, pio[i]);
        if (kind == 2) {                                       /* DMA_READ: memory -> device */
            if (xfer && (tmp = (uint8_t *)malloc(xfer))) {
                if (!u5i_pread(m, buf, tmp, xfer)) {
                    uint32_t mode = (R(m, D_GPMI, 0) >> 24) & 3, ecc = (R(m, D_GPMI, 0x20) >> 12) & 1;
                    if (mode == 0 && ecc && ((R(m, D_GPMI, 0) >> 17) & 7) == 0) nand_write_data(m, tmp, xfer);
                    else gpmi_send(m, tmp, xfer);
                }
                free(tmp);
            }
        } else if (kind == 1) {                                /* DMA_WRITE: device -> memory */
            if (xfer && (tmp = (uint8_t *)malloc(xfer))) { nand_read_data(m, tmp, xfer); u5i_pwrite(m, buf, tmp, xfer); free(tmp); }
        } else if (kind == 0) { if (nw) gpmi_pio_run(m); }
        if ((cmd >> 6) & 1) { if (m->apbh_phore[n]) m->apbh_phore[n]--; }
        if ((cmd >> 3) & 1) irq = 1;
        if (!((cmd >> 2) & 1)) break;
        cur = nxt;
    }
    R(m, D_APBH, 0x40 + n * 0x70 + 0x10) = cur;
    m->apbh_busy[n] = 0;
    if (irq) u5i_schedule(m, DMA_DELAY, EV_APBH_DONE, (uint32_t)n, 0, 0, 0);
}

/* ------------------------------------------------------------------ AUDIOOUT / APBX */
static double srr_rate(uint32_t v)
{
    uint32_t mult = (v >> 28) & 7, hold = (v >> 24) & 7, si = (v >> 16) & 0x1F, fr = v & 0x1FFF;
    if (!mult || !(si || fr)) return 44100.0;
    return 6000000.0 * mult / (8.0 * (hold + 1) * (si + fr / 8196.0));
}
static double audio_rate(const u5m *m) { return srr_rate(R(m, D_AUDIO, 0x20)); }
/* The analog volume the firmware set: DACVOLUME (0xFF = 0 dB, 0.5 dB steps, a mute bit per channel) and the headphone
   amplifier HPVOL (0x0C = 0 dB, 0.5 dB steps, 0 = +6 dB, one mute bit). Silent when either block is off or grounded. */
static double dac_gain(const u5m *m, int left)
{
    uint32_t dv = R(m, D_AUDIO, 0x30) >> (left ? 16 : 0), hp = R(m, D_AUDIO, 0x50), pd = R(m, D_AUDIO, 0x70);
    int half_db;
    if ((dv & 0x100) || (hp & (1u << 24)) || (pd & 0x1001) || (R(m, D_AUDIO, 0x90) & 0x20)) return 0.0;
    half_db = (int)(dv & 0xFF) - 0xFF + 0x0C - (int)((hp >> (left ? 8 : 0)) & 0x7F);
    return pow(10.0, half_db / 40.0);
}
static void dac_volume(u5m *m, int16_t *pcm, uint32_t frames)
{
    double to[2], g; uint32_t i, c, ramp = frames < 128 ? frames : 128; long v;
    to[0] = dac_gain(m, 1); to[1] = dac_gain(m, 0);
    if (!m->dac_gain_set) { m->dac_gain[0] = to[0]; m->dac_gain[1] = to[1]; m->dac_gain_set = 1; }
    for (c = 0; c < 2; c++) {
        double from = m->dac_gain[c];
        for (i = 0; i < frames; i++) {                       /* short ramp: a volume step must not click */
            g = i < ramp ? from + (to[c] - from) * (i + 1) / ramp : to[c];
            v = (long)floor(pcm[i * 2 + c] * g + 0.5);
            pcm[i * 2 + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        if (frames) m->dac_gain[c] = to[c];
    }
}
static uint64_t audio_play(u5m *m, const uint8_t *data, uint32_t len)
{
    uint32_t frames, i; int16_t *pcm; double rate;
    if (R(m, D_AUDIO, 0) & 0x40) frames = len / 4; else frames = len / 8;
    pcm = (int16_t *)malloc((size_t)frames * 4 + 4);
    if (!pcm) return 1;
    if (R(m, D_AUDIO, 0) & 0x40) memcpy(pcm, data, (size_t)frames * 4);        /* 16-bit L/R halfwords */
    else for (i = 0; i < frames * 2; i++) memcpy(&pcm[i], data + i * 4 + 2, 2);  /* 32-bit words, sample in [31:16] */
    dac_volume(m, pcm, frames);
    rate = audio_rate(m);
    if (m->h.audio && frames) m->h.audio(m->h.ud, pcm, frames, (uint32_t)(rate + 0.5));
    free(pcm);
    return (uint64_t)((double)frames * (double)U5_TICKS_PER_SEC / rate);
}
static void dac_begin(u5m *m, uint32_t cur)
{
    uint32_t nxt, cmd, buf, xfer; uint8_t *data = 0; uint64_t delay;
    if (!cur || m->apbx_phore[1] == 0) { m->apbx_dac_busy = 0; return; }
    m->apbx_dac_busy = 1;
    if (!(R(m, D_AUDIO, 0) & 1)) {                              /* DAC stopped: FIFO full, wait */
        u5i_schedule(m, U5_TICKS_PER_SEC / 1000, EV_DAC_WAIT, cur, m->apbx_dac_gen, 0, 0); return;
    }
    nxt = u5i_pread32(m, cur); cmd = u5i_pread32(m, cur + 4); buf = u5i_pread32(m, cur + 8);
    R(m, D_APBX, 0x40 + 1 * 0x70 + 0x00) = cur; R(m, D_APBX, 0x40 + 1 * 0x70 + 0x10) = nxt;
    R(m, D_APBX, 0x40 + 1 * 0x70 + 0x20) = cmd; R(m, D_APBX, 0x40 + 1 * 0x70 + 0x30) = buf;
    xfer = cmd >> 16;
    if ((cmd & 3) == 2 && xfer) { data = (uint8_t *)malloc(xfer); if (data && u5i_pread(m, buf, data, xfer)) { free(data); data = 0; xfer = 0; } }
    else xfer = 0;
    delay = audio_play(m, data, xfer);
    free(data);
    u5i_schedule(m, delay < 1 ? 1 : delay, EV_DAC_END, cur, cmd, nxt, m->apbx_dac_gen);
}

/* AUDIOIN: the ADC fills memory through APBX channel 0. Samples come from the host (microphone) or are silence. */
static void adc_begin(u5m *m, uint32_t cur)
{
    uint32_t nxt, cmd, buf, xfer, frames = 0, i; uint8_t *data; double rate = srr_rate(R(m, D_AUDIN, 0x20)); uint64_t delay;
    if (!cur || m->apbx_phore[0] == 0) { m->apbx_adc_busy = 0; return; }
    m->apbx_adc_busy = 1;
    if (!(R(m, D_AUDIN, 0) & 1)) { u5i_schedule(m, U5_TICKS_PER_SEC / 1000, EV_ADC_WAIT, cur, m->apbx_adc_gen, 0, 0); return; }
    nxt = u5i_pread32(m, cur); cmd = u5i_pread32(m, cur + 4); buf = u5i_pread32(m, cur + 8);
    R(m, D_APBX, 0x40) = cur; R(m, D_APBX, 0x50) = nxt; R(m, D_APBX, 0x60) = cmd; R(m, D_APBX, 0x70) = buf;
    xfer = cmd >> 16;
    if ((cmd & 3) == 1 && xfer && (data = (uint8_t *)calloc(xfer, 1))) {
        int wide = !(R(m, D_AUDIN, 0) & 0x20); int16_t *pcm;       /* WORD_LENGTH: 1 = 16-bit samples, 0 = 32-bit words */
        frames = xfer / (wide ? 8 : 4);
        pcm = (int16_t *)calloc((size_t)frames * 2 + 2, 2);
        if (pcm) {
            if (m->h.audio_in) m->h.audio_in(m->h.ud, pcm, frames, (uint32_t)(rate + 0.5));
            if (wide) for (i = 0; i < frames * 2; i++) memcpy(data + i * 4 + 2, &pcm[i], 2); else memcpy(data, pcm, (size_t)frames * 4);
            free(pcm);
        }
        u5i_pwrite(m, buf, data, xfer); free(data);
    }
    delay = (uint64_t)((double)frames * (double)U5_TICKS_PER_SEC / rate);
    u5i_schedule(m, delay < 1 ? 1 : delay, EV_ADC_END, cur, cmd, nxt, m->apbx_adc_gen);
}

/* ------------------------------------------------------------------ DCP (memcopy / fill only; AES and SHA-1 are reported) */
static void dcp_run(u5m *m, int ch)
{
    uint32_t addr = R(m, D_DCP, 0x100 + ch * 0x40), k; int irq = 0;
    for (k = 0; k < 4096; k++) {
        uint32_t w[8], c0, size, src, dst, nxt; uint8_t *data = 0;
        if (u5i_pread(m, addr, w, 32)) break;
        nxt = w[0]; c0 = w[1]; src = w[3]; dst = w[4]; size = w[5];
        if (size && (c0 & 0x70) && size < (1u << 24)) { data = (uint8_t *)malloc(size); if (data) u5i_pread(m, src, data, size); }
        if (c0 & ((1u << 5) | (1u << 6))) u5i_note(m, "[dcp] cipher/hash packet not implemented (ctrl0=0x%X size=%u)", c0, size);
        if ((c0 & (1u << 4)) && data && dst && !(c0 & ((1u << 5) | (1u << 6)))) {
            if (c0 & (1u << 20)) { uint32_t i; for (i = 0; i + 3 < size; i += 4) { uint8_t t0 = data[i], t1 = data[i + 1]; data[i] = data[i + 3]; data[i + 1] = data[i + 2]; data[i + 2] = t1; data[i + 3] = t0; } }
            if (c0 & (1u << 22)) { uint32_t i; for (i = 0; i + 3 < size; i += 4) { uint8_t t0 = data[i], t1 = data[i + 1]; data[i] = data[i + 3]; data[i + 1] = data[i + 2]; data[i + 2] = t1; data[i + 3] = t0; } }
            u5i_pwrite(m, dst, data, size);
        }
        if ((c0 & (1u << 16)) && dst && size) { uint32_t i; for (i = 0; i + 3 < size; i += 4) u5i_pwrite(m, dst + i, &src, 4); }
        free(data);
        { uint32_t st = 1 | (c0 & 0xFF000000u); u5i_pwrite(m, addr + 28, &st, 4); }
        if (c0 & 1) irq = 1;
        if (c0 & 2) { uint32_t so = 0x110 + ch * 0x40; if (R(m, D_DCP, so)) R(m, D_DCP, so)--; }
        if (!(c0 & 4) || !nxt) break;
        addr = (c0 & 8) ? addr + 32 : nxt;
    }
    R(m, D_DCP, 0x100 + ch * 0x40) = addr;
    if (irq) u5i_schedule(m, 2000, EV_DCP_DONE, (uint32_t)ch, 0, 0, 0);
}

/* ------------------------------------------------------------------ TIMROT */
#define TIM_PRESENT 0x3E000000u
static int tim_hz(uint32_t sel, uint32_t *hz)
{
    switch (sel) { case 0xA: *hz = 32000; return 1; case 0xB: *hz = 8000; return 1; case 0xC: *hz = 4000; return 1;
                   case 0xD: *hz = 1000; return 1; case 0xF: *hz = 24000000; return 1; default: return 0; }
}
static void tim_schedule(u5m *m, int n)
{
    uint32_t ctrl = R(m, D_TIMROT, 0x20 + n * 0x20), cnt = R(m, D_TIMROT, 0x30 + n * 0x20) & 0xFFFF, reload = (ctrl >> 6) & 1;
    uint64_t delay = (uint64_t)(cnt + reload) * m->tim_step[n];
    m->tim_due[n] = u5i_now(m) + delay; m->tim_has[n] = 1;
    u5i_schedule(m, delay, EV_TIM, (uint32_t)n, m->tim_gen[n], 0, 0);
}
static void tim_arm(u5m *m, int n)
{
    uint32_t ctrl = R(m, D_TIMROT, 0x20 + n * 0x20), cnt = R(m, D_TIMROT, 0x30 + n * 0x20) & 0xFFFF;
    uint32_t sel = ctrl & 0xF, pre = (ctrl >> 4) & 3, reload = (ctrl >> 6) & 1, hz;
    m->tim_gen[n]++; m->tim_has[n] = 0;
    if (!tim_hz(sel, &hz) || cnt == 0) return;
    m->tim_step[n] = (uint32_t)((U5_TICKS_PER_SEC << pre) / hz); if (!m->tim_step[n]) m->tim_step[n] = 1;
    if (m->tim_prog[n][0] != sel + 1 || m->tim_prog[n][1] != pre || m->tim_prog[n][2] != reload || m->tim_prog[n][3] != cnt) {
        m->tim_prog[n][0] = sel + 1; m->tim_prog[n][1] = pre; m->tim_prog[n][2] = reload; m->tim_prog[n][3] = cnt;
        u5i_note(m, "[timrot] timer%d: select=0x%X prescale=/%u reload=%u count=%u -> %.3f ms", n, sel, 1u << pre, reload, cnt,
                 (double)(cnt + reload) * m->tim_step[n] * 1000.0 / (double)U5_TICKS_PER_SEC);
    }
    tim_schedule(m, n);
}
static void tim_expire(u5m *m, int n, uint32_t gen)
{
    uint32_t ctrl = 0x20 + n * 0x20;
    if (gen != m->tim_gen[n]) return;                          /* reprogrammed meanwhile */
    R(m, D_TIMROT, ctrl) |= 0x8000;
    if (R(m, D_TIMROT, ctrl) & 0x4000) u5i_raise_irq(m, IRQ_TIMER0 + n);
    if ((R(m, D_TIMROT, ctrl) & 0x40) && (R(m, D_TIMROT, ctrl + 0x10) & 0xFFFF)) tim_schedule(m, n);
    else m->tim_has[n] = 0;
}
int u5d_tim_owns_tick(const u5m *m) { return m->tim_has[0]; }

/* ------------------------------------------------------------------ LRADC buttons */
static const uint32_t LADDER[7] = {70, 400, 980, 1640, 2330, 3000, 3560};
/* Steps 1..6 are on the resistor ladder (step 0 is mapped to "unused" by the firmware). Steps 8 and 10 are
 * the power-switch pin at level 1 / 3 (HW_POWER_STS PSWITCH, bits 19:18), read by the same button interrupt. */
void u5d_button(u5m *m, int step)
{
    m->psw_level = (step >= 8 && step <= 10) ? (uint32_t)(step - 7) : 0;
    if (step >= 0 && step < 7) m->lradc_ch[0] = LADDER[step] * m->lradc_ch[6] / 4096; else m->lradc_ch[0] = 0xFFF;
}
void u5d_press_event(u5m *m, int step) { u5d_button(m, step); }

/* ------------------------------------------------------------------ read / write dispatch */
int u5d_read(u5m *m, int d, uint32_t off, uint32_t *v)
{
    uint32_t *r = m->r[d];
    switch (d) {
    case D_ICOLL:
        if (off == 0) { int irq = u5i_take_irq(m); m->last_irq = irq; *v = irq >= 0 ? (uint32_t)irq << 2 : 0; return 1; }
        return 0;
    case D_TIMROT:
        if (off == 0) { *v = r[0] | TIM_PRESENT; return 1; }
        if (off >= 0x20) {
            uint32_t n = (off - 0x20) / 0x20, reg = (off - 0x20) % 0x20;
            if (n < 4 && reg == 0x10) {
                uint64_t run = 0;
                if (m->tim_has[n] && m->tim_step[n]) { uint64_t now = u5i_now(m); run = m->tim_due[n] > now ? (m->tim_due[n] - now) / m->tim_step[n] : 0; if (run > 0xFFFF) run = 0xFFFF; }
                *v = ((uint32_t)run << 16) | (r[off >> 2] & 0xFFFF); return 1;
            }
        }
        *v = r[off >> 2]; return 1;
    case D_APBH: {
        if (off >= 0x40) { uint32_t n = (off - 0x40) / 0x70, reg = (off - 0x40) % 0x70; if (n < 8 && reg == 0x40) { *v = m->apbh_phore[n] << 16; return 1; } }
        *v = r[off >> 2]; return 1; }
    case D_APBX: {
        if (off >= 0x40) { uint32_t n = (off - 0x40) / 0x70, reg = (off - 0x40) % 0x70; if (n < 8 && reg == 0x40) { *v = (m->apbx_phore[n] & 0xFF) << 16; return 1; } }
        *v = r[off >> 2]; return 1; }
    case D_AUDIO: *v = r[off >> 2]; return 1;                   /* plain read-back (CTRL bit 6 WORD_LENGTH is read to convert bytes to samples) */
    case D_AUDIN: *v = off == 0x10 ? 1u << 31 : r[off >> 2]; return 1;        /* STAT: ADC present */
    case D_ECC8: case D_I2C: case D_DCP: case D_GPMI: case D_POWER: case D_CLKCTRL: case D_PWM:
    case D_DIGCTL: case D_RTC: case D_LRADC: case D_DUART: case D_LCDIF: break;
    default: break;
    }
    switch (d) {
    case D_GPMI:
        if (off == 0xB0) { *v = 0x80000020u; return 1; }
        if (off == 0xC0) { *v = 0xF0000000u; return 1; }
        if (off == 0x00) { *v = r[0] & ~(1u << 29); return 1; }
        if (off == 0xA0) { uint8_t b[4]; nand_read_data(m, b, 4); memcpy(v, b, 4); return 1; }
        *v = r[off >> 2]; return 1;
    case D_POWER:
        if (off == 0xB0) { *v = (1u << 9) | (m->psw_level << 18); return 1; }      /* DC_OK, power switch level; no brown-out / low-battery flags */
        if (off == 0xD0) { *v = (r[off >> 2] & ~(0x3FFu << 16)) | ((4000u / 8) << 16); return 1; }
        *v = r[off >> 2]; return 1;
    case D_DCP:
        if (off == 0x10) { *v = r[0x10 >> 2] | (0xFu << 16); return 1; }
        if (off == 0x30) { *v = 4; return 1; }
        if (off == 0x40) { *v = 0x00010001u; return 1; }
        *v = r[off >> 2]; return 1;
    case D_I2C:
        if (off == 0x50) { *v = (1u << 31) | (r[0x50 >> 2] & 0xFF); return 1; }
        *v = r[off >> 2]; return 1;
    case D_CLKCTRL: {
        uint32_t x = r[off >> 2] & ~((1u << 28) | (1u << 29));
        if (off == 0xD0) x &= ~(1u << 7);
        if (off == 0x00) x |= 1u << 31;                        /* PLL locked / powered */
        *v = x; return 1; }
    case D_PWM:
        if (off == 0) { *v = r[0] | (0x1Fu << 25); return 1; }   /* PWM0..4 present; SFTRST reads back (power-off waits for it) */
        *v = r[off >> 2]; return 1;
    case D_DIGCTL:
        if (off == 0xC0) {                                     /* HW_DIGCTL_MICROSECONDS: 1 tick = 10 ns */
            uint32_t us = (uint32_t)(u5i_now(m) / 100);
            m->digctl_us = (m->digctl_us + 1 > us) ? m->digctl_us + 1 : us; *v = m->digctl_us; return 1;
        }
        if (off == 0x310) { *v = 0x37700000u; return 1; }       /* CHIPID: product code 0x3770 (the player checks for a 37xx part) */
        if (m->digctl_has[off >> 2]) { *v = r[off >> 2]; return 1; }
        return 0;
    case D_RTC:
        if (off == 0x10) { *v = 0xF8000000u; return 1; }
        if (off == 0x20) { *v = (uint32_t)(m->t / 100000u); return 1; }
        if (off == 0x30) { *v = m->rtc_secbase + (uint32_t)(m->t / 100000000u); return 1; }
        *v = r[off >> 2]; return 1;
    case D_LRADC:
        if (off == 0x40) { *v = (r[0x40 >> 2] & 0xFFFF) | 0x00FF0000u; return 1; }
        if (off >= 0x50 && off <= 0xC0) { uint32_t n = (off - 0x50) >> 4; *v = (r[off >> 2] & ~0x3FFFFu) | (m->lradc_ch[n & 7] & 0x3FFFF); return 1; }
        if (off >= 0xD0 && off <= 0x100) { *v = r[off >> 2] & ~(1u << 20); return 1; }      /* KICK self-clears */
        *v = r[off >> 2]; return 1;
    case D_DUART:
        if (off == 0x18) { *v = 0x90; return 1; }
        *v = r[off >> 2]; return 1;
    default:
        *v = r[off >> 2]; return 1;
    }
}

int u5d_write(u5m *m, int d, uint32_t off, uint32_t val, uint32_t raw, int kind)
{
    uint32_t *r = m->r[d];
    (void)kind;
    switch (d) {
    case D_ICOLL: return 0;                                    /* fallback store (LEVELACK etc.) */
    case D_TIMROT: {
        uint32_t n, reg;
        if (off == 0) { r[0] = soft_reset(0, val) & ~TIM_PRESENT; return 1; }
        if (off < 0x20 || (n = (off - 0x20) / 0x20) >= 4) { r[off >> 2] = val; return 1; }
        reg = (off - 0x20) % 0x20;
        if (reg == 0) { uint32_t old = r[off >> 2]; r[off >> 2] = val; if ((old ^ val) & 0x7F) tim_arm(m, (int)n); }
        else if (reg == 0x10) { r[off >> 2] = val & 0xFFFF; if ((r[(off - 0x10) >> 2] & 0x80) || !m->tim_has[n]) tim_arm(m, (int)n); }
        else r[off >> 2] = val;
        return 1; }
    case D_APBH: {
        if (off >= 0x40) {
            uint32_t n = (off - 0x40) / 0x70, reg = (off - 0x40) % 0x70;
            if (n < 8 && reg == 0x40) { m->apbh_phore[n] += raw & 0xFF; if (!m->apbh_busy[n]) apbh_run_chain(m, (int)n); return 1; }
        }
        if (off == 0) { uint32_t rst = (val >> 16) & 0xFF, c; for (c = 0; c < 8; c++) if ((rst >> c) & 1) m->apbh_phore[c] = 0; val &= ~(0xFFu << 16); }
        r[off >> 2] = soft_reset(off, val); return 1; }
    case D_APBX: {
        if (off >= 0x40) {
            uint32_t n = (off - 0x40) / 0x70, reg = (off - 0x40) % 0x70;
            if (n < 8 && reg == 0x40) {
                m->apbx_phore[n] = (m->apbx_phore[n] + (raw & 0xFF)) & 0xFF;
                if (n == 0 && !m->apbx_adc_busy) adc_begin(m, R(m, D_APBX, 0x50));
                if (n == 1 && !m->apbx_dac_busy) dac_begin(m, R(m, D_APBX, 0x40 + 1 * 0x70 + 0x10));
                return 1;
            }
        }
        if (off == 0) {
            uint32_t rst = (val >> 16) & 0xFF, c;
            for (c = 0; c < 8; c++) if ((rst >> c) & 1) { m->apbx_phore[c] = 0; if (c == 1) { m->apbx_dac_gen++; m->apbx_dac_busy = 0; } if (c == 0) { m->apbx_adc_gen++; m->apbx_adc_busy = 0; } }
            val &= ~(0xFFu << 16);
        }
        r[off >> 2] = soft_reset(off, val); return 1; }
    case D_AUDIO: case D_AUDIN: case D_ECC8: r[off >> 2] = soft_reset(off, val); return 1;
    case D_GPMI:
        if (off == 0xA0) { if (((r[0] >> 24) & 3) == 0) { uint8_t b = (uint8_t)raw; gpmi_send(m, &b, 1); } return 1; }
        r[off >> 2] = soft_reset(off, val); return 1;
    case D_DCP:
        if (off == 0x60) { m->dcp_kidx = (val >> 4) & 3; m->dcp_kword = val & 3; r[off >> 2] = val; return 1; }
        if (off == 0x70) { memcpy(&m->dcp_keys[m->dcp_kidx][m->dcp_kword * 4], &raw, 4); m->dcp_kword = (m->dcp_kword + 1) & 3; return 1; }
        if (off >= 0x100 && off < 0x200 && (off - 0x100) % 0x40 == 0x10) {
            int ch = (int)((off - 0x100) / 0x40);
            r[off >> 2] = (r[off >> 2] + (raw & 0xFF)) & 0xFF; dcp_run(m, ch); return 1;
        }
        r[off >> 2] = off == 0 ? soft_reset(off, val) : val; return 1;
    case D_I2C:
        val = soft_reset(off, val);
        if (off == 0 && ((val >> 29) & 1) && !((val >> 30) & 3)) { val &= ~(1u << 29); r[0x40 >> 2] |= (1u << 5) | (1u << 6); }
        r[off >> 2] = val; return 1;
    case D_RTC:
        if (off == 0x30) { m->rtc_secbase = val - (uint32_t)(m->t / 100000000u); return 1; }
        if (off != 0x10) r[off >> 2] = soft_reset(off, val);
        return 1;
    case D_LRADC:
        r[off >> 2] = soft_reset(off, val);
        if (off == 0 && (val & 0xFF)) { r[0x10 >> 2] |= val & 0xFF; r[0] &= ~0xFFu; }          /* SCHEDULE: convert at once */
        if (off >= 0xD0 && off <= 0x100 && (val & (1u << 20)) && !m->lradc_running) { m->lradc_running = 1; u5i_schedule(m, m->lradc_period, EV_LRADC, 0, 0, 0, 0); }
        return 1;
    case D_DUART:
        if (off == 0) m->uart_n++; else r[off >> 2] = val;
        return 1;
    case D_LCDIF:
        val = soft_reset(off, val); r[off >> 2] = val;
        if (off == 0xB0 && ((r[0] >> 16) & 1)) { uint8_t b = (uint8_t)raw; lcd_send(m, &b, 1); }
        return 1;
    case D_DIGCTL: m->digctl_has[off >> 2] = 1; r[off >> 2] = val; return 1;
    case D_POWER:
        r[off >> 2] = val;
        if (off == 0xE0 && (raw >> 16) == 0x3E77 && (raw & 1)) u5i_halt(m, U5_HALT_OFF);    /* HW_POWER_RESET PWD */
        return 1;
    case D_CLKCTRL:
        if (off == 0xF0 && (val & 3)) { u5i_halt(m, U5_HALT_RESET); return 1; }              /* HW_CLKCTRL_RESET: CHIP / DIG */
        r[off >> 2] = val; return 1;
    default: r[off >> 2] = val; return 1;                      /* PWM */
    }
}

void u5d_event(u5m *m, const u5ev *e)
{
    switch (e->type) {
    case EV_TIM: tim_expire(m, (int)e->p[0], e->p[1]); break;
    case EV_APBH_DONE: {
        uint32_t n = e->p[0];
        R(m, D_APBH, 0x10) |= 1u << n;
        if ((R(m, D_APBH, 0x10) >> (8 + n)) & 1) u5i_raise_irq(m, n >= 4 ? IRQ_GPMI_DMA : (n == 0 ? IRQ_LCDIF_DMA : 0));
        break; }
    case EV_DAC_WAIT: if (e->p[1] == m->apbx_dac_gen) dac_begin(m, e->p[0]); break;
    case EV_DAC_END: {
        uint32_t cmd = e->p[1], nxt = e->p[2];
        if (e->p[3] != m->apbx_dac_gen) break;
        if ((cmd & 0x40) && m->apbx_phore[1]) m->apbx_phore[1]--;                      /* SEMAPHORE */
        if (cmd & 0x08) {                                                              /* IRQONCMPLT */
            R(m, D_APBX, 0x10) |= 1u << 1;
            if ((R(m, D_APBX, 0x10) >> (8 + 1)) & 1) u5i_raise_irq(m, IRQ_DAC_DMA);
        }
        if (cmd & 0x04) dac_begin(m, nxt); else m->apbx_dac_busy = 0;                  /* CHAIN */
        break; }
    case EV_ADC_WAIT: if (e->p[1] == m->apbx_adc_gen) adc_begin(m, e->p[0]); break;
    case EV_ADC_END: {
        uint32_t cmd = e->p[1], nxt = e->p[2];
        if (e->p[3] != m->apbx_adc_gen) break;
        if ((cmd & 0x40) && m->apbx_phore[0]) m->apbx_phore[0]--;
        if (cmd & 0x08) { R(m, D_APBX, 0x10) |= 1u; if ((R(m, D_APBX, 0x10) >> 8) & 1) u5i_raise_irq(m, IRQ_ADC_DMA); }
        if (cmd & 0x04) adc_begin(m, nxt); else m->apbx_adc_busy = 0;
        break; }
    case EV_ECC_DONE:
        R(m, D_ECC8, 0) |= 1;
        if ((R(m, D_ECC8, 0) >> 8) & 1) u5i_raise_irq(m, IRQ_ECC8);
        break;
    case EV_DCP_DONE: R(m, D_DCP, 0x10) |= 1u << e->p[0]; u5i_raise_irq(m, IRQ_DCP); break;
    case EV_LRADC:
        if (R(m, D_LRADC, 0x10) & (1u << (16 + 6))) { R(m, D_LRADC, 0x10) |= 1u << 6; u5i_raise_irq(m, IRQ_LRADC_BTN); }
        u5i_schedule(m, m->lradc_period, EV_LRADC, 0, 0, 0, 0);
        break;
    case EV_BTN: u5d_button(m, (int)e->p[0]); break;
    default: break;
    }
}

void u5d_init(u5m *m)
{
    int d, i;
    for (d = 0; d < NDEV; d++) m->r[d] = (uint32_t *)calloc(0x1000, 4);
    R(m, D_TIMROT, 0) = 0xC0000000u;
    for (i = 0; i < 8; i++) m->lradc_ch[i] = 0xFFF;
    m->lradc_period = 1000000; m->aux_size = 19;
    memset(m->nand.ident, 0, 8); { static const uint8_t id[5] = {0xEC, 0xD5, 0x14, 0xB6, 0x74}; memcpy(m->nand.ident, id, 5); }
    m->nand.store = (uint8_t **)calloc(NAND_PPB * NAND_BLOCKS, sizeof(uint8_t *));
    m->nand.cmd = -1;
}
void u5d_free(u5m *m)
{
    int d; uint32_t i;
    for (d = 0; d < NDEV; d++) free(m->r[d]);
    if (m->nand.store) { for (i = 0; i < NAND_PPB * NAND_BLOCKS; i++) free(m->nand.store[i]); free(m->nand.store); }
}
