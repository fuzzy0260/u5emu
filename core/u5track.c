/* u5track - see u5track.h. Firmware 1.57 KR:
 *   [0x19330] -> player context (heap; [0x147AC] is whatever is on the screen, not always the player); + 0xB10 = play structure:
 *       +04 state  +10 file size  +20 elapsed s  +24 elapsed ms  +28 total s  +80 rate  +84 channels  +88 kbit/s
 *       +A4 sector of the file's directory entry, relative to the partition
 *   0x13300 = volume (0..30)
 *   0x133B8 = play-list position (from 0), 0x133C0 = its length
 */
#include <string.h>
#include "u5int.h"
#include "u5track.h"

#define P_CONTEXT 0x19330u
#define O_PLAY    0xB10u
#define P_INDEX   0x133B8u
#define P_COUNT   0x133C0u
#define SEC 512u

typedef struct { u5m *m; uint32_t part, spc, fat, data, nclus; } vol;
typedef struct { const vol *v; uint32_t first, size, idx, clus, sect; uint8_t buf[SEC]; } file;

static uint32_t le16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t syncsafe(const uint8_t *p) { return (uint32_t)(p[0] & 127) << 21 | (uint32_t)(p[1] & 127) << 14 | (uint32_t)(p[2] & 127) << 7 | (p[3] & 127); }
static int rd(u5m *m, uint32_t s, uint8_t *b) { return m->h.drive_read ? m->h.drive_read(m->h.ud, 0, s, b) : 1; }

/* ---- UTF-16LE/BE -> UTF-8, stops at NUL */
static void utf8_put(char *out, size_t cap, size_t *n, uint32_t c)
{
    uint8_t b[4]; size_t k, i;
    if (c < 0x80) { b[0] = (uint8_t)c; k = 1; }
    else if (c < 0x800) { b[0] = (uint8_t)(0xC0 | c >> 6); b[1] = (uint8_t)(0x80 | (c & 63)); k = 2; }
    else if (c < 0x10000) { b[0] = (uint8_t)(0xE0 | c >> 12); b[1] = (uint8_t)(0x80 | (c >> 6 & 63)); b[2] = (uint8_t)(0x80 | (c & 63)); k = 3; }
    else { b[0] = (uint8_t)(0xF0 | c >> 18); b[1] = (uint8_t)(0x80 | (c >> 12 & 63)); b[2] = (uint8_t)(0x80 | (c >> 6 & 63)); b[3] = (uint8_t)(0x80 | (c & 63)); k = 4; }
    if (*n + k + 1 > cap) return;
    for (i = 0; i < k; i++) out[(*n)++] = (char)b[i];
    out[*n] = 0;
}
static void utf16(char *out, size_t cap, const uint8_t *p, uint32_t len, int big)
{
    size_t n = 0; uint32_t i, c, d;
    out[0] = 0;
    for (i = 0; i + 1 < len; i += 2) {
        c = big ? (uint32_t)p[i] << 8 | p[i + 1] : le16(p + i);
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) {
            d = big ? (uint32_t)p[i + 2] << 8 | p[i + 3] : le16(p + i + 2);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
        }
        if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        utf8_put(out, cap, &n, c);
    }
}

/* ---- FAT32, read only */
static int mount(vol *v, u5m *m)
{
    uint8_t b[SEC]; uint32_t total;
    v->m = m; v->part = 0;
    if (rd(m, 0, b)) return 1;
    if (memcmp(b + 0x52, "FAT32", 5)) { v->part = le32(b + 454); if (!v->part || rd(m, v->part, b) || memcmp(b + 0x52, "FAT32", 5)) return 1; }
    if (le16(b + 11) != SEC || !b[13]) return 1;
    v->spc = b[13]; v->fat = v->part + le16(b + 14); v->data = v->fat + b[16] * le32(b + 36);
    total = le32(b + 32); if (total <= v->data - v->part) return 1;
    v->nclus = (total - (v->data - v->part)) / v->spc;
    return 0;
}
static uint32_t next(const vol *v, uint32_t c)
{
    uint8_t b[SEC];
    if (c < 2 || c >= v->nclus + 2 || rd(v->m, v->fat + c / 128, b)) return 0;
    c = le32(b + c % 128 * 4) & 0x0FFFFFFF;
    return c >= 2 && c < v->nclus + 2 ? c : 0;
}
static uint32_t previous(const vol *v, uint32_t c)              /* slow (scans the FAT), only for a name split over two clusters */
{
    uint8_t b[SEC]; uint32_t s, i;
    for (s = 0; s <= (v->nclus + 1) / 128; s++) {
        if (rd(v->m, v->fat + s, b)) return 0;
        for (i = 0; i < 128; i++) if ((le32(b + i * 4) & 0x0FFFFFFF) == c && s * 128 + i >= 2) return s * 128 + i;
    }
    return 0;
}
static uint32_t file_read(file *f, uint32_t off, uint8_t *out, uint32_t n)
{
    uint32_t done = 0, idx, s, k, bytes = f->v->spc * SEC;
    while (done < n && off < f->size) {
        idx = off / bytes;
        if (!f->clus || idx < f->idx) { f->clus = f->first; f->idx = 0; }
        while (f->idx < idx) { f->clus = next(f->v, f->clus); if (!f->clus) return done; f->idx++; }
        s = f->v->data + (f->clus - 2) * f->v->spc + off % bytes / SEC;
        if (s != f->sect) { f->sect = 0; if (rd(f->v->m, s, f->buf)) return done; f->sect = s; }
        k = SEC - off % SEC; if (k > n - done) k = n - done; if (k > f->size - off) k = f->size - off;
        memcpy(out + done, f->buf + off % SEC, k); done += k; off += k;
    }
    return done;
}

/* Directory entry in partition sector 'ds' with file size 'size': first cluster and long name */
static int find_entry(const vol *v, uint32_t ds, uint32_t size, uint32_t *first, char *name, size_t cap)
{
    static const uint8_t pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    uint8_t b[SEC], u[20 * 26]; uint32_t s = v->part + ds, i, k, want, len = 0, c;
    const uint8_t *e;
    if (s < v->data || rd(v->m, s, b)) return 1;
    for (i = 0; i < 16; i++) { e = b + i * 32; if (e[0] && e[0] != 0xE5 && !(e[11] & 0x18) && le32(e + 28) == size) break; }
    if (i == 16) return 1;
    *first = le16(e + 26) | le16(e + 20) << 16;
    {   /* 8.3 name, used when there is no long one */
        size_t n = 0; for (k = 0; k < 11; k++) { if (k == 8 && e[8] != ' ') utf8_put(name, cap, &n, '.'); if (e[k] != ' ') utf8_put(name, cap, &n, e[k] < 0x80 ? e[k] : '_'); }
    }
    for (want = 1; want <= 20; want++) {                        /* long name entries precede it, last part first */
        if (i == 0) {
            if ((s - v->data) % v->spc) s--;
            else { c = previous(v, (s - v->data) / v->spc + 2); if (!c) break; s = v->data + (c - 2) * v->spc + v->spc - 1; }
            if (rd(v->m, s, b)) break;
            i = 16;
        }
        e = b + --i * 32;
        if (e[11] != 0x0F || (e[0] & 0x1F) != want) break;
        for (k = 0; k < 13; k++) { u[len++] = e[pos[k]]; u[len++] = e[pos[k] + 1]; }
        if (e[0] & 0x40) { utf16(name, cap, u, len, 0); break; }
    }
    return 0;
}

/* ---- ID3 */
static void text(u5track *t, int bit, const uint8_t *p, uint32_t n, int enc)
{
    char *out = bit == U5_TEXT_TITLE ? t->title : bit == U5_TEXT_ARTIST ? t->artist : t->album; uint32_t i, k = 0; int high = 0;
    if (enc == 1 || enc == 2) {
        int big = enc == 2;
        if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { big = 0; p += 2; n -= 2; } else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { big = 1; p += 2; n -= 2; }
        utf16(out, sizeof t->title, p, n, big);
    } else {
        for (i = 0; i < n && p[i] && k + 1 < sizeof t->title; i++) { out[k++] = (char)p[i]; if (p[i] & 0x80) high = 1; }
        out[k] = 0;
        if (enc == 0 && high) t->local_text |= (uint32_t)bit;
    }
    for (k = (uint32_t)strlen(out); k && out[k - 1] == ' '; k--) out[k - 1] = 0;
}
static void id3v2(u5track *t, file *f)
{
    uint8_t h[10], b[1100]; uint32_t off = 10, end, n, k, i, j, hl; int ver, bit;
    if (file_read(f, 0, h, 10) != 10 || memcmp(h, "ID3", 3)) return;
    ver = h[3]; end = 10 + syncsafe(h + 6); if (ver < 2 || ver > 4) return;
    k = h[5] & 0x80;                                            /* unsynchronisation */
    if (ver > 2 && (h[5] & 0x40) && file_read(f, 10, b, 4) == 4) off += ver == 4 ? syncsafe(b) : be32(b) + 4;
    hl = ver == 2 ? 6 : 10;
    while (off + hl < end && file_read(f, off, h, hl) == hl && h[0]) {
        n = ver == 2 ? (uint32_t)h[3] << 16 | (uint32_t)h[4] << 8 | h[5] : ver == 4 ? syncsafe(h + 4) : be32(h + 4);
        if (n > end - off) return;
        bit = !memcmp(h, ver == 2 ? "TT2" : "TIT2", ver == 2 ? 3 : 4) ? U5_TEXT_TITLE : !memcmp(h, ver == 2 ? "TP1" : "TPE1", ver == 2 ? 3 : 4) ? U5_TEXT_ARTIST
            : !memcmp(h, ver == 2 ? "TAL" : "TALB", ver == 2 ? 3 : 4) ? U5_TEXT_ALBUM : 0;
        if (bit && n > 1 && (ver == 2 || !(h[9] & (ver == 4 ? 0x0C : 0xC0)))) {      /* not compressed or encrypted */
            uint32_t got = file_read(f, off + hl, b, n < sizeof b ? n : (uint32_t)sizeof b);
            if (k || (ver == 4 && (h[9] & 2))) { for (i = j = 0; i < got; i++) { b[j++] = b[i]; if (b[i] == 0xFF && i + 1 < got && !b[i + 1]) i++; } got = j; }
            if (got > 1) text(t, bit, b + 1, got - 1, b[0]);
        }
        off += hl + n;
    }
}
static void id3v1(u5track *t, file *f)
{
    uint8_t b[128];
    if (f->size < 128 || file_read(f, f->size - 128, b, 128) != 128 || memcmp(b, "TAG", 3)) return;
    if (!t->title[0]) text(t, U5_TEXT_TITLE, b + 3, 30, 0);
    if (!t->artist[0]) text(t, U5_TEXT_ARTIST, b + 33, 30, 0);
    if (!t->album[0]) text(t, U5_TEXT_ALBUM, b + 63, 30, 0);
}

int u5m_track(u5m *m, u5track *t)
{
    uint8_t p[0xA8], w[4]; uint32_t ctx, size, ds, cnt = 0, idx = 0; vol v; file f;
    if (u5i_vread(m, P_CONTEXT, w, 4)) goto none;
    ctx = le32(w);
    if (!ctx || (ctx & 3) || ctx >= RAM_LO_SIZE || u5i_vread(m, ctx + O_PLAY, p, sizeof p)) goto none;
    size = le32(p + 0x10); ds = le32(p + 0xA4);
    if (le32(p + 4) > 16 || !size || !ds || le32(p + 0x80) < 8000 || le32(p + 0x80) > 48000 || le32(p + 0x84) - 1 > 1 || le32(p + 0x28) > 360000) goto none;
    if (!u5i_vread(m, P_INDEX, w, 4)) idx = le32(w);
    if (!u5i_vread(m, P_COUNT, w, 4)) cnt = le32(w);
    if (idx >= cnt || cnt > 65535) idx = cnt = 0; else idx++;
    t->state = le32(p + 4); t->elapsed_ms = le32(p + 0x24); t->total_ms = le32(p + 0x28) * (le32(p + 0x88) ? 1000u : 1u);      /* VBR files (no bit rate): already ms */
    t->index = idx; t->count = cnt;
    t->rate = le32(p + 0x80); t->channels = le32(p + 0x84); t->kbps = le32(p + 0x88);
    if (t->size == size && t->dirent_sector == ds) return 1;
    t->size = size; t->dirent_sector = ds; t->local_text = 0; t->file[0] = t->title[0] = t->artist[0] = t->album[0] = 0;
    memset(&f, 0, sizeof f);
    if (mount(&v, m) || find_entry(&v, ds, size, &f.first, t->file, sizeof t->file)) return 1;
    f.v = &v; f.size = size;
    id3v2(t, &f); id3v1(t, &f);
    return 1;
none:
    memset(t, 0, sizeof *t);
    return 0;
}
