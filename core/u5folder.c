/* u5folder - see u5folder.h.
 *
 * The drive is an ordinary FAT32 disk (MBR, one partition, 32 KB clusters). For every cluster we know either a page in
 * memory (directories, anything the player wrote) or the host file it belongs to (own / oidx). A file whose clusters all
 * still belong to its host file, in order, is untouched; everything else is exported by u5f_commit.
 */
#include <stdlib.h>
#include <string.h>
#include "u5folder.h"

#define SEC 512u
#define PART 2048u
#define SPC 64u
#define CB (SPC * SEC)
#define RSV 32u
#define EOC 0x0FFFFFFFu
#define NAMEMAX 780                                          /* 255 UTF-16 units in UTF-8, and a NUL */

typedef struct { char *host, *fat; uint32_t size, first; int64_t mtime; uint8_t dir, seen; } node;
typedef struct { char *path; uint32_t size; int64_t mtime; uint8_t dir, attr; } item;
typedef struct { char name[NAMEMAX]; uint8_t sfn[11], attr; uint32_t first, size, slot0, slot1; } dent;
typedef struct { char *path; uint32_t first, size; uint8_t dir; int node; } entry;

struct u5f {
    u5fhost h; uint32_t psec, fatsz, data, nclus, rover; int32_t tz;
    uint8_t res[RSV * SEC], mbr[SEC];
    uint32_t *fat, *fat2, *own, *oidx; uint8_t **pg;                /* by cluster number; own = node + 1 */
    node *nodes; int nnodes, cnodes;
    item *items; int nitems, citems, dry;
    entry *ents; int nents, cents;
};

static uint32_t g16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }
static char *dup(const char *s) { size_t n = strlen(s) + 1; char *d = (char *)malloc(n); if (d) memcpy(d, s, n); return d; }
static char *join(const char *a, const char *b)
{
    size_t n = strlen(a), k = strlen(b); char *d = (char *)malloc(n + k + 2);
    if (!d) return 0;
    memcpy(d, a, n); if (n) d[n++] = '/'; memcpy(d + n, b, k + 1); return d;
}
static int grow(void **p, int *cap, int n, size_t sz)
{
    void *q; int c;
    if (n <= *cap) return 0;
    c = *cap ? *cap * 2 : 256; if (c < n) c = n;
    q = realloc(*p, (size_t)c * sz); if (!q) return 1;
    *p = q; *cap = c; return 0;
}
static int valid(const u5f *f, uint32_t c) { return c >= 2 && c < f->nclus + 2; }

/* ------------------------------------------------------------------ sectors */
static void read_cluster_part(u5f *f, uint32_t c, uint32_t off, uint8_t *buf, uint32_t n)
{
    memset(buf, 0, n);
    if (f->pg[c]) memcpy(buf, f->pg[c] + off, n);
    else if (f->own[c]) {
        const node *d = &f->nodes[f->own[c] - 1]; uint64_t at = (uint64_t)f->oidx[c] * CB + off;
        if (d->host && at < d->size) {
            if (n > d->size - at) n = (uint32_t)(d->size - at);
            f->h.read(f->h.ud, d->host, at, buf, n);
        }
    }
}
static uint8_t *page(u5f *f, uint32_t c)                     /* the cluster in memory, filled with what it shows now */
{
    uint8_t *p = f->pg[c];
    if (!p) { p = (uint8_t *)malloc(CB); if (!p) return 0; read_cluster_part(f, c, 0, p, CB); f->pg[c] = p; }
    return p;
}
int u5f_read(u5f *f, uint32_t s, uint8_t *b)
{
    uint32_t i, k;
    memset(b, 0, SEC);
    if (s == 0) { memcpy(b, f->mbr, SEC); return 0; }
    if (s < PART) return 0;
    s -= PART; if (s >= f->psec) return 1;
    if (s < RSV) { memcpy(b, f->res + s * SEC, SEC); return 0; }
    if (s < f->data) { const uint32_t *t = s - RSV < f->fatsz ? f->fat : f->fat2; s = (s - RSV) % f->fatsz; for (i = 0; i < 128; i++) { k = s * 128 + i; if (k < f->nclus + 2) p32(b + i * 4, t[k]); } return 0; }
    s -= f->data; if (s / SPC >= f->nclus) return 0;
    read_cluster_part(f, s / SPC + 2, s % SPC * SEC, b, SEC);
    return 0;
}
int u5f_write(u5f *f, uint32_t s, const uint8_t *b)
{
    uint32_t i, k; uint8_t *p;
    if (s == 0) { memcpy(f->mbr, b, SEC); return 0; }
    if (s < PART) return 0;
    s -= PART; if (s >= f->psec) return 1;
    if (s < RSV) { memcpy(f->res + s * SEC, b, SEC); return 0; }
    if (s < f->data) {
        /* the second copy is separate: the firmware's disk check builds its map of used clusters there */
        uint32_t *t = s - RSV < f->fatsz ? f->fat : f->fat2;
        s = (s - RSV) % f->fatsz; for (i = 0; i < 128; i++) { k = s * 128 + i; if (k < f->nclus + 2) t[k] = g32(b + i * 4); }
        return 0;
    }
    s -= f->data; if (s / SPC >= f->nclus) return 0;
    p = page(f, s / SPC + 2); if (!p) return 1;
    memcpy(p + s % SPC * SEC, b, SEC);
    return 0;
}
uint32_t u5f_sectors(const u5f *f) { return PART + f->psec; }
void u5f_set_timezone(u5f *f, int32_t s) { f->tz = s; }

/* ------------------------------------------------------------------ text */
static uint32_t u8next(const char **s)                       /* 0xFFFD for anything malformed */
{
    const uint8_t *p = (const uint8_t *)*s; uint32_t c = *p, n, i;
    if (c < 0x80) { *s += c ? 1 : 0; return c; }
    n = c >= 0xF0 && c < 0xF5 ? 3 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : 0;
    if (!n) { *s += 1; return 0xFFFD; }
    c &= 0x3Fu >> n;
    for (i = 1; i <= n; i++) { if ((p[i] & 0xC0) != 0x80) { *s += i; return 0xFFFD; } c = c << 6 | (p[i] & 0x3F); }
    *s += n + 1; return c;
}
static size_t u8put(char *o, uint32_t c)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) { o[0] = (char)(0xC0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
    if (c < 0x10000) { o[0] = (char)(0xE0 | c >> 12); o[1] = (char)(0x80 | (c >> 6 & 63)); o[2] = (char)(0x80 | (c & 63)); return 3; }
    o[0] = (char)(0xF0 | c >> 18); o[1] = (char)(0x80 | (c >> 12 & 63)); o[2] = (char)(0x80 | (c >> 6 & 63)); o[3] = (char)(0x80 | (c & 63)); return 4;
}
/* FAT long name of a host name, UTF-16; characters FAT does not allow become '_'. 0 = cannot be stored */
static int to_utf16(const char *s, uint16_t *u)
{
    int n = 0; uint32_t c;
    while ((c = u8next(&s)) != 0) {
        if (c < 0x20 || strchr("\"*/:<>?\\|", c < 0x80 ? (int)c : 'a')) c = '_';
        if (n + 2 > 255) return 0;
        if (c >= 0x10000) { c -= 0x10000; u[n++] = (uint16_t)(0xD800 | c >> 10); u[n++] = (uint16_t)(0xDC00 | (c & 0x3FF)); } else u[n++] = (uint16_t)c;
    }
    while (n && (u[n - 1] == ' ' || u[n - 1] == '.')) u[n - 1] = '_';       /* Windows and FAT drop these */
    return n;
}
static void from_utf16(const uint16_t *u, int n, char *o)    /* also makes the name safe as one path component */
{
    size_t k = 0; int i; uint32_t c;
    for (i = 0; i < n && u[i] && k + 5 < NAMEMAX; i++) {
        c = u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (u[++i] - 0xDC00u);
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        if (c < 0x20 || c == '/' || c == '\\' || c == ':') c = '_';
        k += u8put(o + k, c);
    }
    o[k] = 0;
    if (!k || !strcmp(o, ".") || !strcmp(o, "..")) { o[0] = '_'; o[1] = 0; }
}

/* ------------------------------------------------------------------ directories */
static uint8_t *slot(u5f *f, uint32_t dir, uint32_t n)
{
    uint32_t hop = n / (CB / 32), guard = 0; uint8_t *p;
    while (hop-- && valid(f, dir) && guard++ < 4096) dir = f->fat[dir] & EOC;
    if (!valid(f, dir) || guard >= 4096) return 0;
    p = page(f, dir); return p ? p + n % (CB / 32) * 32 : 0;
}
static uint8_t checksum(const uint8_t *s) { int i; uint8_t c = 0; for (i = 0; i < 11; i++) c = (uint8_t)(((c & 1) << 7) + (c >> 1) + s[i]); return c; }

static const uint8_t LPOS[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
static int next_entry(u5f *f, uint32_t dir, uint32_t *n, dent *d)        /* 1 = got one, 0 = end */
{
    uint16_t u[20 * 13 + 1]; uint32_t s0 = 0, want = 0, i, k; uint8_t sum = 0, *e; int have = 0;
    for (;; (*n)++) {
        e = slot(f, dir, *n);
        if (!e || !e[0]) return 0;
        if (e[0] == 0xE5) { have = 0; continue; }
        if (e[11] == 0x0F) {
            k = e[0] & 0x1F;
            if (e[0] & 0x40) { memset(u, 0, sizeof u); want = k; s0 = *n; sum = e[13]; have = k >= 1 && k <= 20; }
            if (!have || k != want || e[13] != sum || !k) { have = 0; continue; }
            for (i = 0; i < 13; i++) u[(k - 1) * 13 + i] = (uint16_t)g16(e + LPOS[i]);
            want--; continue;
        }
        if (e[11] & 8) { have = 0; continue; }                          /* volume label */
        if (e[0] == '.') { have = 0; continue; }
        memcpy(d->sfn, e, 11); d->attr = e[11]; d->first = (g16(e + 26) | g16(e + 20) << 16) & EOC; d->size = g32(e + 28);
        d->slot1 = *n; d->slot0 = *n;
        if (have && want == 0 && checksum(e) == sum) { d->slot0 = s0; for (i = 0; i < 260 && u[i] && u[i] != 0xFFFF; i++) ; from_utf16(u, (int)i, d->name); }
        else {
            uint16_t v[13]; int m = 0;
            for (i = 0; i < 8; i++) if (e[i] != ' ') v[m++] = e[i] < 0x80 ? e[i] : '_';
            if (e[8] != ' ') { v[m++] = '.'; for (i = 8; i < 11; i++) if (e[i] != ' ') v[m++] = e[i] < 0x80 ? e[i] : '_'; }
            from_utf16(v, m, d->name);
        }
        (*n)++; return 1;
    }
}
static uint32_t alloc(u5f *f)
{
    uint32_t i, c;
    for (i = 0; i < f->nclus; i++) {
        c = 2 + (f->rover + i) % f->nclus;
        if (!(f->fat[c] & EOC)) { f->rover = c - 1; f->fat[c] = EOC; free(f->pg[c]); f->pg[c] = 0; f->own[c] = 0; return c; }
    }
    return 0;
}
static void free_chain(u5f *f, uint32_t c)
{
    uint32_t n;
    while (valid(f, c) && f->fat[c]) { n = f->fat[c] & EOC; f->fat[c] = 0; free(f->pg[c]); f->pg[c] = 0; f->own[c] = 0; if (c - 2 < f->rover) f->rover = c - 2; c = n; }
}
static int new_dir_cluster(u5f *f, uint32_t *c)
{
    *c = alloc(f); if (!*c) return 1;
    f->pg[*c] = (uint8_t *)calloc(1, CB); return f->pg[*c] ? 0 : 1;
}
static void stamp(const u5f *f, int64_t t, uint32_t *date, uint32_t *time)
{
    int64_t d; uint32_t s, era, doe, yoe, doy, mp; int y, m;
    t += f->tz; if (t < 315532800) t = 315532800;                        /* 1980 */
    d = t / 86400 + 719468; s = (uint32_t)(t % 86400);
    era = (uint32_t)(d / 146097); doe = (uint32_t)(d - (int64_t)era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; doy = doe - (365 * yoe + yoe / 4 - yoe / 100); mp = (5 * doy + 2) / 153;
    m = (int)(mp < 10 ? mp + 3 : mp - 9); y = (int)(yoe + era * 400) + (m <= 2); if (y > 2107) y = 2107;
    *date = (uint32_t)(y - 1980) << 9 | (uint32_t)m << 5 | (doy - (153 * mp + 2) / 5 + 1); *time = s / 3600 << 11 | s / 60 % 60 << 5 | s % 60 / 2;
}
static void put_entry(const u5f *f, uint8_t *e, const uint8_t *sfn, int attr, uint32_t first, uint32_t size, int64_t mtime)
{
    uint32_t d, t;
    memset(e, 0, 32); memcpy(e, sfn, 11); e[11] = (uint8_t)attr; stamp(f, mtime, &d, &t);
    p16(e + 14, t); p16(e + 16, d); p16(e + 18, d); p16(e + 22, t); p16(e + 24, d); p16(e + 20, first >> 16); p16(e + 26, first); p32(e + 28, size);
}
/* 8.3 name: 1 = the name is one already, 0 = needs a long name too ('~n' to be made unique) */
static int short_name(const uint16_t *u, int n, uint8_t *s)
{
    int i, dot = -1, k, exact = 1, b = 0;
    memset(s, ' ', 11);
    for (i = n - 1; i > 0; i--) if (u[i] == '.') { dot = i; break; }
    for (i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (i == dot) continue;
        if (c >= 'a' && c <= 'z') { c -= 32; exact = 0; }
        if (c == ' ' || c == '.') { exact = 0; continue; }
        if (c >= 0x80 || c < 0x20 || strchr("+,;=[]", (int)c)) { c = '_'; exact = 0; }
        if (dot >= 0 && i > dot) { k = i - dot - 1; if (k < 3) s[8 + k] = (uint8_t)c; else exact = 0; }
        else if (b < 8) s[b++] = (uint8_t)c; else exact = 0;
    }
    if (!b) { s[0] = '_'; exact = 0; }
    for (i = 9; i < 11; i++) if (s[i] != ' ' && s[i - 1] == ' ') { s[i - 1] = '_'; exact = 0; }
    return exact;
}
static int sfn_used(u5f *f, uint32_t dir, const uint8_t *s)
{
    uint32_t n; uint8_t *e;
    for (n = 0; (e = slot(f, dir, n)) != 0 && e[0]; n++) if (e[0] != 0xE5 && e[11] != 0x0F && !memcmp(e, s, 11)) return 1;
    return 0;
}
/* Add an entry; 'shown' receives the name as the player's drive has it. 0 = ok */
static int add_entry(u5f *f, uint32_t dir, const char *name, int attr, uint32_t first, uint32_t size, int64_t mtime, char *shown)
{
    uint16_t u[256]; uint8_t s[11], *e, sum; int n = to_utf16(name, u), need, exact, i, k; uint32_t at = 0, run = 0, c, last, t;
    if (!n) return 1;
    exact = short_name(u, n, s);
    if (exact && sfn_used(f, dir, s)) exact = 0;
    if (!exact) {
        uint8_t base[8]; int len = 0, tl; char tail[8]; uint32_t hash = 5381; for (i = 0; i < n; i++) hash = hash * 33 + u[i];
        memcpy(base, s, 8); while (len < 8 && base[len] != ' ') len++;
        for (t = 1; ; t++) {
            uint32_t v = t; if (t > 99999) return 1;
            if (t > 4) {                                     /* crowded: two letters and a hash, as Windows does */
                uint32_t x = hash + t * 40503u; if (len > 2) len = 2;
                for (i = 0; i < 4; i++, x >>= 4) base[len + i] = (uint8_t)"0123456789ABCDEF"[x & 15];
                memset(s, ' ', 8); memcpy(s, base, (size_t)len + 4); s[len + 4] = '~'; s[len + 5] = '1';
                if (!sfn_used(f, dir, s)) break;
                continue;
            }
            tl = 0; while (v) { tail[tl++] = (char)('0' + v % 10); v /= 10; } tail[tl++] = '~';
            k = len < 8 - tl ? len : 8 - tl; memset(s, ' ', 8); memcpy(s, base, (size_t)k);
            for (i = 0; i < tl; i++) s[k + i] = (uint8_t)tail[tl - 1 - i];
            if (!sfn_used(f, dir, s)) break;
        }
    }
    need = exact ? 1 : 1 + (n + 12) / 13;
    for (at = 0; run < (uint32_t)need; at++) {
        e = slot(f, dir, at);
        if (!e) {                                            /* past the end: one more cluster */
            for (last = dir; valid(f, f->fat[last] & EOC); last = f->fat[last] & EOC) ;
            if (new_dir_cluster(f, &c)) return 1;
            f->fat[last] = c; e = slot(f, dir, at); if (!e) return 1;
        }
        run = e[0] == 0 || e[0] == 0xE5 ? run + 1 : 0;
    }
    at -= (uint32_t)need; sum = checksum(s);
    for (i = need - 1; i > 0; i--, at++) {
        e = slot(f, dir, at); memset(e, 0, 32); e[0] = (uint8_t)(i | (i == need - 1 ? 0x40 : 0)); e[11] = 0x0F; e[13] = sum;
        for (k = 0; k < 13; k++) { int j = (i - 1) * 13 + k; p16(e + LPOS[k], j < n ? u[j] : j == n ? 0 : 0xFFFF); }
    }
    put_entry(f, slot(f, dir, at), s, attr, first, size, mtime);
    if (exact) { uint16_t v[13]; k = 0; for (i = 0; i < 8; i++) if (s[i] != ' ') v[k++] = s[i]; if (s[8] != ' ') { v[k++] = '.'; for (i = 8; i < 11; i++) if (s[i] != ' ') v[k++] = s[i]; } from_utf16(v, k, shown); }
    else from_utf16(u, n, shown);
    return 0;
}
static int find_name(u5f *f, uint32_t dir, const char *name, dent *d)
{
    uint32_t n = 0;
    while (next_entry(f, dir, &n, d)) if (!strcmp(d->name, name)) return 1;
    return 0;
}
static uint32_t root(const u5f *f) { return g32(f->res + 44); }
static uint32_t find_dir(u5f *f, const char *path, size_t len)           /* cluster of a directory given by its path on the drive */
{
    uint32_t c = root(f); char part[NAMEMAX]; size_t i = 0, k; dent *d = (dent *)malloc(sizeof *d);
    while (d && c && i < len) {
        for (k = 0; i < len && path[i] != '/'; i++) if (k + 1 < sizeof part) part[k++] = path[i];
        part[k] = 0; i++;
        c = find_name(f, c, part, d) && (d->attr & 0x10) && valid(f, d->first) ? d->first : 0;
    }
    free(d); return c;
}
static const char *leaf(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
static size_t dirlen(const char *p) { const char *s = strrchr(p, '/'); return s ? (size_t)(s - p) : 0; }

/* ------------------------------------------------------------------ format */
static void fsinfo(u5f *f)
{
    uint32_t i, n = 0; uint8_t *b = f->res + SEC;
    memcpy(f->fat2, f->fat, (f->nclus + 2) * sizeof *f->fat);
    for (i = 2; i < f->nclus + 2; i++) if (!(f->fat[i] & EOC)) n++;
    memset(b, 0, SEC); p32(b, 0x41615252); p32(b + 484, 0x61417272); p32(b + 488, n); p32(b + 492, 2 + f->rover % f->nclus); p32(b + 508, 0xAA550000);
    memcpy(f->res + 7 * SEC, b, SEC);
}
static u5f *make(const u5fhost *h, uint32_t psec)
{
    u5f *f = (u5f *)calloc(1, sizeof *f);
    if (!f) return 0;
    f->h = *h; f->psec = psec; f->fatsz = (psec - RSV + (256 * SPC + 2) / 2 - 1) / ((256 * SPC + 2) / 2);
    f->data = RSV + 2 * f->fatsz; f->nclus = (psec - f->data) / SPC;
    f->fat = (uint32_t *)calloc(f->nclus + 2, 4); f->fat2 = (uint32_t *)calloc(f->nclus + 2, 4); f->own = (uint32_t *)calloc(f->nclus + 2, 4); f->oidx = (uint32_t *)calloc(f->nclus + 2, 4);
    f->pg = (uint8_t **)calloc(f->nclus + 2, sizeof *f->pg);
    if (!f->fat || !f->fat2 || !f->own || !f->oidx || !f->pg) { u5f_free(f); return 0; }
    return f;
}
u5f *u5f_new(const u5fhost *h, uint32_t mb)
{
    static const uint8_t label[11] = { 'Y', 'P', '-', 'U', '5', ' ', ' ', ' ', ' ', ' ', ' ' };
    u5f *f; uint8_t *b; uint32_t r;
    if (mb < 512) mb = 512; if (mb > 131072) mb = 131072;
    f = make(h, mb * 2048 - PART); if (!f) return 0;
    b = f->mbr; p32(b + 0x1B8, 0x55355059);
    b[0x1BF] = 0xFE; b[0x1C0] = 0xFF; b[0x1C1] = 0xFF; b[0x1C2] = 0x0C; b[0x1C3] = 0xFE; b[0x1C4] = 0xFF; b[0x1C5] = 0xFF; p32(b + 0x1C6, PART); p32(b + 0x1CA, f->psec); p16(b + 510, 0xAA55);
    b = f->res; memcpy(b, "\xEB\x58\x90MSWIN4.1", 11); p16(b + 11, SEC); b[13] = SPC; p16(b + 14, RSV); b[16] = 2; b[21] = 0xF8; p16(b + 24, 63); p16(b + 26, 255);
    p32(b + 28, PART); p32(b + 32, f->psec); p32(b + 36, f->fatsz); p16(b + 48, 1); p16(b + 50, 6); b[64] = 0x80; b[66] = 0x29; p32(b + 67, 0x55355059);
    memcpy(b + 71, label, 11); memcpy(b + 82, "FAT32   ", 8); p16(b + 510, 0xAA55);
    f->fat[0] = 0x0FFFFFF8; f->fat[1] = EOC;
    if (new_dir_cluster(f, &r)) { u5f_free(f); return 0; }
    p32(b + 44, r); memcpy(f->res + 6 * SEC, b, SEC);
    put_entry(f, f->pg[r], label, 8, 0, 0, 0); fsinfo(f);
    return f;
}
static void drop_items(u5f *f) { int i; for (i = 0; i < f->nitems; i++) free(f->items[i].path); f->nitems = 0; }
static void drop_ents(u5f *f) { int i; for (i = 0; i < f->nents; i++) free(f->ents[i].path); f->nents = 0; }
void u5f_free(u5f *f)
{
    uint32_t i; int k;
    if (!f) return;
    if (f->pg) for (i = 0; i < f->nclus + 2; i++) free(f->pg[i]);
    for (k = 0; k < f->nnodes; k++) { free(f->nodes[k].host); free(f->nodes[k].fat); }
    drop_items(f); drop_ents(f); free(f->items); free(f->ents); free(f->nodes); free(f->fat); free(f->fat2); free(f->own); free(f->oidx); free(f->pg); free(f);
}

/* ------------------------------------------------------------------ folder -> drive */
static int new_node(u5f *f)                                  /* index of an empty one, -1 = out of memory */
{
    int i;
    for (i = 0; i < f->nnodes; i++) if (!f->nodes[i].host) goto got;
    if (grow((void **)&f->nodes, &f->cnodes, f->nnodes + 1, sizeof(node))) return -1;
    i = f->nnodes++;
got: memset(&f->nodes[i], 0, sizeof(node)); return i;
}
static void drop_node(node *d) { free(d->host); free(d->fat); memset(d, 0, sizeof *d); }
static void own_chain(u5f *f, int k)                         /* the clusters of node k show its host file */
{
    uint32_t c = f->nodes[k].first, i = 0;
    for (; valid(f, c) && i <= f->nclus; c = f->fat[c] & EOC, i++) { free(f->pg[c]); f->pg[c] = 0; f->own[c] = (uint32_t)k + 1; f->oidx[c] = i; }
}
static int by_host(const void *a, const void *b) { return strcmp((*(const node *const *)a)->host, (*(const node *const *)b)->host); }

void u5f_sync_begin(u5f *f, int dry) { drop_items(f); f->dry = dry; }
int u5f_sync_item(u5f *f, const char *path, int is_dir, uint32_t size, int64_t mtime, int attr)
{
    item *t; uint16_t u[256];
    if (!to_utf16(leaf(path), u)) return 0;                  /* a name FAT cannot hold: not shown at all */
    if (grow((void **)&f->items, &f->citems, f->nitems + 1, sizeof(item))) return 1;
    t = &f->items[f->nitems]; t->path = dup(path); if (!t->path) return 1;
    t->size = is_dir ? 0 : size; t->mtime = mtime; t->dir = is_dir != 0; t->attr = (uint8_t)(attr & 7); f->nitems++; return 0;
}
static void remove_from_drive(u5f *f, node *d)
{
    uint32_t dir = find_dir(f, d->fat, dirlen(d->fat)), i; dent *e = (dent *)malloc(sizeof *e);
    if (dir && e && find_name(f, dir, leaf(d->fat), e)) { free_chain(f, e->first); for (i = e->slot0; i <= e->slot1; i++) slot(f, dir, i)[0] = 0xE5; }
    else for (i = 2; i < f->nclus + 2; i++) if (f->own[i] == (uint32_t)(d - f->nodes) + 1) f->own[i] = 0;
    free(e);
}
static node *known(node **map, int n, const char *host)
{
    int lo = 0, hi = n - 1, m, c;
    while (lo <= hi) { m = (lo + hi) / 2; c = strcmp(host, map[m]->host); if (!c) return map[m]; if (c < 0) hi = m - 1; else lo = m + 1; }
    return 0;
}
static int add_item(u5f *f, const item *t)                   /* 0 ok, 1 skipped, -1 full */
{
    size_t dl = dirlen(t->path); const char *pf = ""; uint32_t dir, c, prev = 0, first = 0, i, need; char shown[NAMEMAX], *name; int k; node *d; dent *e;
    if (dl) {
        for (k = 0; k < f->nnodes; k++) if (f->nodes[k].host && f->nodes[k].dir && strlen(f->nodes[k].host) == dl && !memcmp(f->nodes[k].host, t->path, dl)) break;
        if (k == f->nnodes) return 1;                        /* its folder could not be stored */
        pf = f->nodes[k].fat;
    }
    dir = find_dir(f, pf, strlen(pf)); if (!dir) return 1;
    if (t->dir) {
        if (new_dir_cluster(f, &first)) return -1;
        put_entry(f, f->pg[first], (const uint8_t *)".          ", 0x10, first, 0, t->mtime);
        put_entry(f, f->pg[first] + 32, (const uint8_t *)"..         ", 0x10, dir == root(f) ? 0 : dir, 0, t->mtime);
    } else {
        need = (uint32_t)(((uint64_t)t->size + CB - 1) / CB);
        for (i = 0; i < need; i++) { c = alloc(f); if (!c) { free_chain(f, first); return -1; } if (prev) f->fat[prev] = c; else first = c; prev = c; }
    }
    name = dup(leaf(t->path)); e = (dent *)malloc(sizeof *e);
    if (name && e) {                                         /* two host names can become the same drive name: a?.mp3, a*.mp3 */
        uint16_t u[256]; int n = to_utf16(name, u); from_utf16(u, n, shown);
        for (k = 2; k < 100 && find_name(f, dir, shown, e); k++) {
            const char *l = leaf(t->path), *x = t->dir ? 0 : strrchr(l, '.'); size_t a = x ? (size_t)(x - l) : strlen(l); char *q = (char *)malloc(strlen(l) + 8);
            if (!q) break;
            memcpy(q, l, a); q[a] = '~'; q[a + 1] = (char)('0' + k / 10); q[a + 2] = (char)('0' + k % 10); if (x) memcpy(q + a + 3, x, strlen(x) + 1); else q[a + 3] = 0;
            free(name); name = q; n = to_utf16(name, u); from_utf16(u, n, shown);
        }
    }
    free(e);
    if (!name) { free_chain(f, first); return -1; }
    k = add_entry(f, dir, name, (t->dir ? 0x10 : 0x20) | t->attr, first, t->size, t->mtime, shown); free(name);
    if (k) { free_chain(f, first); return 1; }
    k = new_node(f); if (k < 0) return -1;
    d = &f->nodes[k]; d->host = dup(t->path); d->fat = join(pf, shown); if (!d->host || !d->fat) { drop_node(d); return -1; }
    d->size = t->size; d->mtime = t->mtime; d->dir = t->dir; d->first = first; d->seen = 1;
    if (!t->dir) own_chain(f, k);
    return 0;
}
int u5f_sync_end(u5f *f)
{
    node **map; int i, n = 0, diff = 0, full = 0, r; node *d; item *t; uint8_t *todo;
    map = (node **)malloc((size_t)(f->nnodes + 1) * sizeof *map); todo = (uint8_t *)calloc((size_t)f->nitems + 1, 1);
    if (!map || !todo) { free(map); free(todo); return -1; }
    for (i = 0; i < f->nnodes; i++) { f->nodes[i].seen = 0; if (f->nodes[i].host) map[n++] = &f->nodes[i]; }
    qsort(map, (size_t)n, sizeof *map, by_host);
    for (i = 0; i < f->nitems; i++) {
        int64_t dt; t = &f->items[i]; d = known(map, n, t->path);
        if (d) { dt = d->mtime - t->mtime; if (d->dir == t->dir && (t->dir || (d->size == t->size && dt <= 2 && dt >= -2))) { d->seen = 1; continue; } }
        todo[i] = 1; diff++;
    }
    for (i = 0; i < n; i++) if (!map[i]->seen) diff++;       /* a changed file counts twice; only zero or not matters */
    if (!f->dry && diff) {
        for (i = n - 1; i >= 0; i--) if (!map[i]->seen) { remove_from_drive(f, map[i]); drop_node(map[i]); }      /* children sort after their folder */
        for (i = 0; i < f->nitems && !full; i++) if (todo[i]) { r = add_item(f, &f->items[i]); if (r < 0) full = 1; }
        fsinfo(f);
    }
    free(map); free(todo); drop_items(f);
    return full ? -1 : diff;
}

/* ------------------------------------------------------------------ drive -> folder */
static int find_fat(const u5f *f, const char *p, int dir) { int i; for (i = 0; i < f->nnodes; i++) if (f->nodes[i].host && f->nodes[i].dir == dir && !strcmp(f->nodes[i].fat, p)) return i; return -1; }
static int walk(u5f *f, uint32_t dir, const char *path, uint8_t *used, int depth)          /* collect f->ents; 1 = inconsistent */
{
    uint32_t n = 0, c, k, need, len = 0; dent *d; char *p; int r = 0; entry *e;
    if (depth > 24) return 1;
    for (c = dir; valid(f, c); c = f->fat[c] & EOC) { if (used[c] || !(f->fat[c] & EOC)) return 1; used[c] = 1; if (++len > 4096) return 1; }
    d = (dent *)malloc(sizeof *d); if (!d) return 1;
    while (!r && next_entry(f, dir, &n, d)) {
        if (!(d->attr & 0x10) && !d->size && d->first) {     /* still being written: leave it alone, but its clusters are taken */
            p = join(path, d->name); if (!p || find_fat(f, p, 0) >= 0) r = 1;                    /* one we know, half rewritten */
            free(p);
            for (c = d->first, k = 0; valid(f, c) && !used[c] && k < f->nclus; c = f->fat[c] & EOC, k++) used[c] = 1;
            continue;
        }
        need = d->attr & 0x10 ? 0 : (uint32_t)(((uint64_t)d->size + CB - 1) / CB);
        if (d->attr & 0x10) { if (!valid(f, d->first)) { r = 1; break; } }
        else for (c = d->first, k = 0; k < need; k++) { if (!valid(f, c) || used[c] || !(f->fat[c] & EOC)) { r = 1; break; } used[c] = 1; c = f->fat[c] & EOC; }
        if (r) break;
        p = join(path, d->name);
        if (!p || grow((void **)&f->ents, &f->cents, f->nents + 1, sizeof(entry))) { free(p); r = 1; break; }
        e = &f->ents[f->nents++]; e->path = p; e->first = d->first; e->size = d->size; e->dir = (d->attr & 0x10) != 0; e->node = -1;
        if (e->dir) r = walk(f, d->first, p, used, depth + 1);
    }
    free(d); return r;
}
static int clean(const u5f *f, const entry *e)               /* node whose file this still is, or -1 */
{
    uint32_t c = e->first, i, need = (uint32_t)(((uint64_t)e->size + CB - 1) / CB), o;
    if (!need || !(o = f->own[c]) || f->nodes[o - 1].size != e->size || f->nodes[o - 1].dir) return -1;
    for (i = 0; i < need; i++, c = f->fat[c] & EOC) if (f->pg[c] || f->own[c] != o || f->oidx[c] != i) return -1;
    return (int)o - 1;
}
static char *host_path(const u5f *f, const char *fat)        /* where a new drive path goes in the folder */
{
    size_t n = dirlen(fat); char *q, *r; int k;
    if (!n) return dup(fat);
    q = dup(fat); if (!q) return 0;
    q[n] = 0; k = find_fat(f, q, 1); free(q);
    if (k < 0) return 0;
    r = join(f->nodes[k].host, leaf(fat)); return r;
}
static int export_file(u5f *f, entry *e, int k, char *host)
{
    uint8_t *b = (uint8_t *)malloc(CB); uint32_t c = e->first, n, off; int64_t mt = 0; int bad = !b;
    if (!bad && !e->size) bad = f->h.write(f->h.ud, host, 0, b, 0);
    for (off = 0; !bad && off < e->size; off += n, c = f->fat[c] & EOC) { n = e->size - off < CB ? e->size - off : CB; read_cluster_part(f, c, 0, b, n); bad = f->h.write(f->h.ud, host, off, b, n); }
    free(b);
    if (bad || f->h.finish(f->h.ud, host, &mt)) return 1;
    {
        node *d = &f->nodes[k]; char *p = dup(e->path); if (!p) return 1;
        if (d->host != host) free(d->host);
        free(d->fat); d->host = host; d->fat = p; d->size = e->size; d->mtime = mt; d->first = e->first; d->dir = 0; d->seen = 1;
        if (e->size) own_chain(f, k);
    }
    return 0;
}
static int find_host(const u5f *f, const char *p) { int i; for (i = 0; i < f->nnodes; i++) if (f->nodes[i].host && !strcmp(f->nodes[i].host, p)) return i; return -1; }
static void forget(u5f *f, int k)                            /* the node's host file is gone */
{
    uint32_t c;
    for (c = 2; c < f->nclus + 2; c++) if (f->own[c] == (uint32_t)k + 1) f->own[c] = 0;
    drop_node(&f->nodes[k]);
}
static int move_host(u5f *f, int k, const char *to)          /* rename in the folder; a file that is in the way steps aside first */
{
    int o = find_host(f, to); size_t n = strlen(to); char *tmp;
    if (o == k) return 0;
    if (o >= 0) {
        tmp = (char *)malloc(n + 8); if (!tmp) return 1;
        memcpy(tmp, to, n); memcpy(tmp + n, ".u5mv", 6);
        if (f->h.rename(f->h.ud, to, tmp)) { free(tmp); return 1; }
        free(f->nodes[o].host); f->nodes[o].host = tmp;
    }
    return f->h.rename(f->h.ud, f->nodes[k].host, to);
}
/* Order matters: contents that must be written are first pulled into memory, because the host file they come from may be
 * discarded, renamed or replaced below. Then folders, deletions, renames, new contents, and emptied folders last. */
int u5f_commit(u5f *f, int allow_mass_delete)
{
    uint8_t *used = (uint8_t *)calloc(f->nclus + 2, 1); int i, k, done = 0, bad = 0; char *h, *p; entry *e; uint32_t c, n;
    drop_ents(f);
    if (!used || walk(f, root(f), "", used, 0)) { free(used); drop_ents(f); return -1; }
    for (i = 0; i < f->nnodes; i++) f->nodes[i].seen = 0;
    for (i = 0; i < f->nents; i++) {                         /* what is still the same file, wherever it is now */
        e = &f->ents[i]; e->node = e->dir ? find_fat(f, e->path, 1) : clean(f, e);
        if (!e->dir && !e->size) { k = find_fat(f, e->path, 0); if (k >= 0 && !f->nodes[k].size) e->node = k; }
        if (e->node >= 0) { if (f->nodes[e->node].seen) e->node = -1; else f->nodes[e->node].seen = 1; }
    }
    if (!allow_mass_delete) {                                /* a formatted or damaged drive must not empty the user's folder */
        int gone = 0, files = 0;
        for (i = 0; i < f->nnodes; i++) if (f->nodes[i].host && !f->nodes[i].dir) { files++; if (!f->nodes[i].seen && f->nodes[i].size) gone++; }
        for (i = 0; i < f->nents; i++) if (!f->ents[i].dir && f->ents[i].node < 0 && (k = find_fat(f, f->ents[i].path, 0)) >= 0 && !f->nodes[k].seen && f->nodes[k].size) gone--;
        if (gone > 5 && gone > files / 4) { free(used); drop_ents(f); return -3; }
    }
    for (i = 0; i < f->nents; i++) {                         /* changed contents: seen = 2 marks the file they replace */
        e = &f->ents[i]; if (e->dir || e->node >= 0) continue;
        for (c = e->first, n = 0; n < e->size; n += CB, c = f->fat[c] & EOC) if (!page(f, c)) { free(used); drop_ents(f); return -2; }
        k = find_fat(f, e->path, 0); if (k >= 0 && !f->nodes[k].seen) f->nodes[k].seen = 2;
    }
    for (i = 0; i < f->nents; i++) {                         /* new folders; parents come before their children */
        e = &f->ents[i]; if (!e->dir || e->node >= 0) continue;
        h = host_path(f, e->path); p = dup(e->path);
        if (!h || !p || f->h.mkdir(f->h.ud, h) || (k = new_node(f)) < 0) { free(h); free(p); bad = 1; continue; }
        f->nodes[k].host = h; f->nodes[k].fat = p; f->nodes[k].dir = 1; f->nodes[k].first = e->first; f->nodes[k].seen = 1; e->node = k; done++;
    }
    for (i = 0; i < f->nnodes && !bad; i++) {                /* deleted files */
        if (!f->nodes[i].host || f->nodes[i].seen || f->nodes[i].dir) continue;
        if (f->h.discard(f->h.ud, f->nodes[i].host, 0)) bad = 1; else { forget(f, i); done++; }
    }
    for (i = 0; i < f->nents && !bad; i++) {                 /* moved or renamed files */
        e = &f->ents[i]; if (e->dir || e->node < 0 || !strcmp(f->nodes[e->node].fat, e->path)) continue;
        h = host_path(f, e->path); p = dup(e->path);
        if (!h || !p || move_host(f, e->node, h)) { free(h); free(p); bad = 1; break; }
        free(f->nodes[e->node].host); free(f->nodes[e->node].fat); f->nodes[e->node].host = h; f->nodes[e->node].fat = p; done++;
    }
    for (i = 0; i < f->nents && !bad; i++) {                 /* new contents */
        int fresh = 0;
        e = &f->ents[i]; if (e->dir || e->node >= 0) continue;
        k = find_fat(f, e->path, 0);
        if (k >= 0) h = f->nodes[k].host;
        else {
            h = host_path(f, e->path); if (!h) { bad = 1; break; }
            if (find_host(f, h) >= 0 || (k = new_node(f)) < 0) { free(h); bad = 1; break; }
            fresh = 1;
        }
        if (export_file(f, e, k, h)) { if (fresh) free(h); bad = 1; break; }
        done++;
    }
    if (!bad) for (;;) {                                     /* deleted folders, deepest first */
        int best = -1; for (i = 0; i < f->nnodes; i++) if (f->nodes[i].host && f->nodes[i].dir && !f->nodes[i].seen && (best < 0 || strlen(f->nodes[i].host) > strlen(f->nodes[best].host))) best = i;
        if (best < 0) break;
        f->h.discard(f->h.ud, f->nodes[best].host, 1); drop_node(&f->nodes[best]); done++;
    }
    if (!bad) for (c = 2; c < f->nclus + 2; c++) if (!(f->fat[c] & EOC) && !used[c]) { free(f->pg[c]); f->pg[c] = 0; f->own[c] = 0; }
    free(used); drop_ents(f);
    return bad ? -2 : done;
}

/* ------------------------------------------------------------------ saved state */
typedef struct { uint8_t *p; uint32_t n, cap; int bad; } out;
static void put(out *o, const void *d, uint32_t n)
{
    if (o->bad) return;
    if (o->n + n > o->cap) { uint32_t c = o->cap * 2 + n + 65536; uint8_t *q = (uint8_t *)realloc(o->p, c); if (!q) { o->bad = 1; return; } o->p = q; o->cap = c; }
    memcpy(o->p + o->n, d, n); o->n += n;
}
static void put32(out *o, uint32_t v) { uint8_t b[4]; p32(b, v); put(o, b, 4); }
static void puts_(out *o, const char *s) { uint32_t n = (uint32_t)strlen(s); put32(o, n); put(o, s, n); }
uint8_t *u5f_save(const u5f *f, uint32_t *len)
{
    out o; uint32_t i, n = 0; int k;
    memset(&o, 0, sizeof o); put(&o, "U5FD0001", 8); put32(&o, f->psec); put32(&o, f->rover); put(&o, f->mbr, SEC); put(&o, f->res, sizeof f->res);
    for (i = 0; i < f->nclus + 2; i++) { put32(&o, f->fat[i]); put32(&o, f->fat2[i]); put32(&o, f->own[i]); put32(&o, f->oidx[i]); if (f->pg[i]) n++; }
    put32(&o, n); for (i = 0; i < f->nclus + 2; i++) if (f->pg[i]) { put32(&o, i); put(&o, f->pg[i], CB); }
    put32(&o, (uint32_t)f->nnodes);
    for (k = 0; k < f->nnodes; k++) {
        const node *d = &f->nodes[k]; puts_(&o, d->host ? d->host : ""); puts_(&o, d->fat ? d->fat : "");
        put32(&o, d->size); put32(&o, d->first); put32(&o, (uint32_t)d->mtime); put32(&o, (uint32_t)((uint64_t)d->mtime >> 32)); put32(&o, d->dir);
    }
    put32(&o, 0x444E4535);
    if (o.bad) { free(o.p); return 0; }
    *len = o.n; return o.p;
}
void u5f_buf_free(void *p) { free(p); }

typedef struct { const uint8_t *p; uint32_t n; int bad; } in;
static const uint8_t *take(in *s, uint32_t n) { const uint8_t *p = s->p; if (s->bad || s->n < n) { s->bad = 1; return 0; } s->p += n; s->n -= n; return p; }
static uint32_t take32(in *s) { const uint8_t *p = take(s, 4); return p ? g32(p) : 0; }
static char *takes(in *s) { uint32_t n = take32(s); const uint8_t *p = n < 65536 ? take(s, n) : 0; char *d; if (!p) { s->bad = 1; return 0; } d = (char *)malloc(n + 1); if (d) { memcpy(d, p, n); d[n] = 0; } return d; }
u5f *u5f_load(const u5fhost *h, const uint8_t *data, uint32_t len)
{
    in s; const uint8_t *p; u5f *f; uint32_t i, n, c; int k;
    s.p = data; s.n = len; s.bad = 0;
    p = take(&s, 8); if (!p || memcmp(p, "U5FD0001", 8)) return 0;
    n = take32(&s); if (s.bad || n < 512u * 2048 - PART || n > 131072u * 2048 - PART) return 0;
    f = make(h, n); if (!f) return 0;
    f->rover = take32(&s) % f->nclus;
    if ((p = take(&s, SEC)) != 0) memcpy(f->mbr, p, SEC);
    if ((p = take(&s, sizeof f->res)) != 0) memcpy(f->res, p, sizeof f->res);
    for (i = 0; i < f->nclus + 2 && !s.bad; i++) { f->fat[i] = take32(&s); f->fat2[i] = take32(&s); f->own[i] = take32(&s); f->oidx[i] = take32(&s); }
    n = take32(&s);
    for (i = 0; i < n && !s.bad; i++) { c = take32(&s); p = take(&s, CB); if (!p || !valid(f, c) || f->pg[c] || !(f->pg[c] = (uint8_t *)malloc(CB))) { s.bad = 1; break; } memcpy(f->pg[c], p, CB); }
    n = take32(&s); if (n > 1000000) s.bad = 1;
    for (i = 0; i < n && !s.bad; i++) {
        node d; memset(&d, 0, sizeof d); d.host = takes(&s); d.fat = takes(&s); d.size = take32(&s); d.first = take32(&s); d.mtime = take32(&s); d.mtime |= (int64_t)((uint64_t)take32(&s) << 32); d.dir = (uint8_t)take32(&s);
        if (!d.host || !d.fat || grow((void **)&f->nodes, &f->cnodes, f->nnodes + 1, sizeof(node))) { free(d.host); free(d.fat); s.bad = 1; break; }
        if (!d.host[0]) { free(d.host); free(d.fat); d.host = d.fat = 0; }
        f->nodes[f->nnodes++] = d;
    }
    if (take32(&s) != 0x444E4535) s.bad = 1;
    for (i = 0; i < f->nclus + 2 && !s.bad; i++) if (f->own[i] > (uint32_t)f->nnodes) s.bad = 1;
    if (!valid(f, root(f))) s.bad = 1;
    if (s.bad) { u5f_free(f); return 0; }
    for (k = 0; k < f->nnodes; k++) f->nodes[k].seen = 0;
    return f;
}
