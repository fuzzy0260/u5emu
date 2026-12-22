/* u5session - see u5session.h */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "u5folder.h"
#include "u5plat.h"
#include "u5session.h"

#define TPS U5_TICKS_PER_SEC
#define PAGE 4096u
#define CLEAN_OFF (1u << 28)                 /* persistent register 1: switched off properly, no disk check and no new music list needed */
#define MIN_HOLD (TPS * 9 / 100)             /* the firmware samples the buttons about every 40 ms */
#define TMP ".u5tmp"
#define TRASH ".u5trash"
#define PATHMAX 2400

typedef struct { FILE *f; uint8_t **pg; uint32_t npg, sector; const char *name; uint32_t tag, type, mb; } drive;

struct u5s {
    u5sconf c; char *fw, *state, *music; uint8_t *play; uint32_t playlen;
    u5m *m; u5f *fold; drive d[6];           /* d[0] unused: that is the folder */
    int st, resumed, pressed; uint64_t resumed_at, base;      /* session time at machine time 0 */
    uint32_t reg[6], rtc; int64_t off_at; int have_power, rescan;
    int held[8], nheld, ignore; uint64_t down_at[16], rel_at[16];                /* rel_at: pending release, machine time */
    uint64_t cycle; char note[96];
    uint8_t frame[4096]; uint32_t nframe; uint8_t pix[128 * 64]; uint32_t serial; int dark, args, quiet;    /* display switched off by command; parameters still to come */
    uint32_t w0, w0seen; uint64_t w0at; int w0dirty; uint64_t mic_at; int mic;
    FILE *rf; char rpath[PATHMAX];           /* last music file read */
};

static char *dup(const char *s) { size_t n = strlen(s) + 1; char *d = (char *)malloc(n); if (d) memcpy(d, s, n); return d; }
static void say(u5s *s, const char *m) { if (s->c.log) s->c.log(s->c.ud, m); }
static int ends(const char *s, const char *e) { size_t a = strlen(s), b = strlen(e); return a >= b && !strcmp(s + a - b, e); }

/* ------------------------------------------------------------------ music folder: file access for u5folder */
static int full(const u5s *s, char *o, const char *rel, const char *suffix)
{
    size_t a = strlen(s->music), b = strlen(rel), c = strlen(suffix);
    if (a + b + c + 2 > PATHMAX) return 1;
    memcpy(o, s->music, a); o[a] = '/'; memcpy(o + a + 1, rel, b); memcpy(o + a + 1 + b, suffix, c + 1); return 0;
}
static void unread(u5s *s) { if (s->rf) fclose(s->rf); s->rf = 0; s->rpath[0] = 0; }
static int h_read(void *ud, const char *path, uint64_t off, uint8_t *b, uint32_t n)
{
    u5s *s = (u5s *)ud; char p[PATHMAX];
    if (full(s, p, path, "")) return -1;
    if (!s->rf || strcmp(p, s->rpath)) { unread(s); s->rf = pl_open(p, "rb"); if (!s->rf) return -1; strcpy(s->rpath, p); }
    if (pl_seek(s->rf, off)) return -1;
    return (int)fread(b, 1, n, s->rf);
}
static int h_write(void *ud, const char *path, uint64_t off, const uint8_t *b, uint32_t n)
{
    u5s *s = (u5s *)ud; char p[PATHMAX]; FILE *f; int bad;
    if (full(s, p, path, TMP) || !(f = pl_open(p, off ? "r+b" : "wb"))) return 1;
    bad = pl_seek(f, off) || (n && fwrite(b, 1, n, f) != n); return fclose(f) || bad;
}
static int h_finish(void *ud, const char *path, int64_t *mt)
{
    u5s *s = (u5s *)ud; char a[PATHMAX], b[PATHMAX];
    unread(s); if (full(s, a, path, TMP) || full(s, b, path, "") || pl_replace(a, b)) return 1;
    return pl_stat(b, 0, 0, mt);
}
static int h_rename(void *ud, const char *from, const char *to)
{
    u5s *s = (u5s *)ud; char a[PATHMAX], b[PATHMAX];
    unread(s); return full(s, a, from, "") || full(s, b, to, "") || pl_rename(a, b);
}
static int h_mkdir(void *ud, const char *path) { char a[PATHMAX]; return full((u5s *)ud, a, path, "") || pl_mkdir(a); }
static int h_discard(void *ud, const char *path, int is_dir)
{
    u5s *s = (u5s *)ud; char a[PATHMAX], b[PATHMAX]; size_t k, base; int i;
    unread(s); if (full(s, a, path, "")) return 1;
    if (is_dir) { pl_rmdir(a); return 0; }
    if (pl_stat(a, 0, 0, 0)) return 0;                       /* gone already */
    base = strlen(s->music) + 1; k = strlen(TRASH);
    if (base + k + strlen(path) + 32 > PATHMAX) return 1;
    memcpy(b, s->music, base); b[base - 1] = '/'; memcpy(b + base, TRASH, k + 1); if (pl_mkdir(b)) return 1;
    sprintf(b + base + k, "/%lld-", (long long)time(0)); k = strlen(b);
    strcpy(b + k, path); for (; b[k]; k++) if (b[k] == '/') b[k] = '_';           /* one flat folder: time-Music_Album_Song.mp3 */
    for (i = 0; i < 100; i++) { if (!pl_rename(a, b)) return 0; sprintf(b + k, ".%d", i); }
    return 1;
}
typedef struct { char **v; int n, cap, bad; } names;
static void add_name(void *ud, const char *n)
{
    names *l = (names *)ud; size_t k = strlen(n);
    if (n[0] == '.' || ends(n, TMP) || !strcmp(n, "System Volume Information") || !strcmp(n, "$RECYCLE.BIN")) return;
    if (k > 1000) return;
    if (l->n == l->cap) { int c = l->cap ? l->cap * 2 : 64; char **v = (char **)realloc(l->v, (size_t)c * sizeof *v); if (!v) { l->bad = 1; return; } l->v = v; l->cap = c; }
    l->v[l->n] = dup(n); if (l->v[l->n]) l->n++; else l->bad = 1;
}
static int by_name(const void *x, const void *y)
{
    const uint8_t *a = *(const uint8_t *const *)x, *b = *(const uint8_t *const *)y; int p, q;
    for (;; a++, b++) { p = *a; q = *b; if (p >= 'A' && p <= 'Z') p += 32; if (q >= 'A' && q <= 'Z') q += 32; if (p != q) return p - q; if (!p) return strcmp(*(char *const *)x, *(char *const *)y); }
}
/* fn(item) for everything in the folder, parents first; 0 = all of it was read */
static int scan(u5s *s, const char *rel, int depth, uint64_t *total)
{
    char p[PATHMAX], r[PATHMAX]; names l; int i, bad, isdir; uint64_t size; int64_t mt; size_t k = strlen(rel);
    memset(&l, 0, sizeof l); if (depth > 20 || full(s, p, rel, "")) return 0;
    if (!k) p[strlen(p) - 1] = 0;
    bad = pl_list(p, add_name, &l) || l.bad; if (l.n) qsort(l.v, (size_t)l.n, sizeof *l.v, by_name);
    for (i = 0; i < l.n; i++) {
        if (!bad && k + strlen(l.v[i]) + 2 < PATHMAX) {
            memcpy(r, rel, k); if (k) r[k] = '/'; strcpy(r + k + (k != 0), l.v[i]);
            if (!full(s, p, r, "") && !pl_stat(p, &isdir, &size, &mt) && (isdir || size < 0xFFFFFFFFu)) {
                if (total) *total += isdir ? 32768 : size + 32768; else if (u5f_sync_item(s->fold, r, isdir, (uint32_t)size, mt, 0)) bad = 1;
                if (isdir) bad |= scan(s, r, depth + 1, total);
            }
        }
        free(l.v[i]);
    }
    free(l.v); return bad;
}
static int sync_folder(u5s *s, int dry) { u5f_sync_begin(s->fold, dry); if (scan(s, "", 0, 0)) return -2; return u5f_sync_end(s->fold); }

static const u5fhost FOLDER = { 0, h_read, h_write, h_finish, h_rename, h_mkdir, h_discard };
static int new_folder(u5s *s, const uint8_t *data, uint32_t len)          /* 0 = opened from data, 1 = new and empty, -1 = failed */
{
    u5fhost h = FOLDER; uint64_t t = 0; uint32_t mb = 4096;
    h.ud = s; if (s->fold) u5f_free(s->fold);
    s->fold = data ? u5f_load(&h, data, len) : 0;
    if (s->fold) { u5f_set_timezone(s->fold, s->c.seconds_east); return 0; }
    scan(s, "", 0, &t); t += t / 20; while (mb < 131072 && (t >> 20) + 256 > mb) mb *= 2;
    s->fold = u5f_new(&h, mb); if (!s->fold) return -1;
    u5f_set_timezone(s->fold, s->c.seconds_east); return 1;
}
static void commit(u5s *s)
{
    int r; char t[64];
    if (pl_stat(s->music, 0, 0, 0)) return;
    r = u5f_commit(s->fold, 0); unread(s); s->note[0] = 0;
    if (r > 0) { sprintf(t, "[folder] %d change(s) written", r); say(s, t); }
    if (r == -2) strcpy(s->note, "cannot write to the music folder");
    if (r == -3) strcpy(s->note, "the player erased its drive; the music folder was left alone");
}
/* before a cold start: the player's last changes go out, the folder's changes come in */
static int refresh_folder(u5s *s, int fresh)
{
    int r = fresh > 0 ? 0 : u5f_commit(s->fold, 0), n;
    s->note[0] = 0;
    if (r == -1 || r == -3) { if (new_folder(s, 0, 0) < 0) return 1; }
    n = sync_folder(s, 0);
    if (n == -1) { if (new_folder(s, 0, 0) < 0) return 1; n = sync_folder(s, 0); if (n == -1) strcpy(s->note, "the music folder is too big"); }
    if (n == -2) strcpy(s->note, "the music folder cannot be read");
    if (n > 0 || n == -1 || r == -1 || r == -3) s->rescan = 1;
    unread(s); return 0;
}

/* ------------------------------------------------------------------ drives */
static int d_read(void *ud, int n, uint32_t sec, uint8_t *b)
{
    u5s *s = (u5s *)ud; drive *d; uint64_t at; size_t k = 0;
    if (n == 0) return u5f_read(s->fold, sec, b);
    d = &s->d[n]; at = (uint64_t)sec * d->sector; memset(b, 0, d->sector); if (at / PAGE >= d->npg) return 1;
    if (d->pg[at / PAGE]) memcpy(b, d->pg[at / PAGE] + at % PAGE, d->sector);
    else if (d->f && !pl_seek(d->f, at)) k = fread(b, 1, d->sector, d->f);
    (void)k; return 0;
}
static uint8_t *d_page(drive *d, uint32_t p)
{
    size_t k = 0; if (d->pg[p]) return d->pg[p];
    d->pg[p] = (uint8_t *)calloc(1, PAGE); if (d->pg[p] && d->f && !pl_seek(d->f, (uint64_t)p * PAGE)) k = fread(d->pg[p], 1, PAGE, d->f);
    (void)k; return d->pg[p];
}
static int d_write(void *ud, int n, uint32_t sec, const uint8_t *b)
{
    u5s *s = (u5s *)ud; drive *d; uint64_t at; uint8_t *p;
    if (n == 0) { s->w0++; return u5f_write(s->fold, sec, b); }
    d = &s->d[n]; at = (uint64_t)sec * d->sector; if (at / PAGE >= d->npg) return 1;
    p = d_page(d, (uint32_t)(at / PAGE)); if (!p) return 1;
    memcpy(p + at % PAGE, b, d->sector); return 0;
}

/* ------------------------------------------------------------------ machine callbacks */
static void picture(u5s *s)
{
    uint8_t n[128 * 64]; int k, c, r;
    if (s->nframe != 4096) return;
    for (k = 0; k < 4096; k++) { c = k >> 7; r = k & 127; n[2 * c * 128 + r] = s->frame[k] & 15; n[(2 * c + 1) * 128 + r] = s->frame[k] >> 4; }
    if (memcmp(n, s->pix, sizeof n)) { memcpy(s->pix, n, sizeof n); s->serial++; }
}
static void lcd_command(u5s *s, uint8_t c)
{
    if (s->args) { s->args--; return; }                      /* a parameter can look like any command */
    switch (c) {
    case 0x15: case 0x75: s->args = 2; break;                /* columns, rows */
    case 0x81: case 0xA0: case 0xA1: case 0xA2: case 0xA8: case 0xAD: case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xBB: case 0xBC: case 0xBE: case 0xBF: case 0xCF: s->args = 1; break;
    case 0xB8: s->args = 8; break;                           /* gray scale table */
    case 0xAE: case 0xAF: if (s->dark != (c == 0xAE)) { s->dark = c == 0xAE; s->serial++; } break;      /* off, on; the picture stays in the display's memory */
    }
}
static void m_lcd(void *ud, int dc, const uint8_t *b, uint32_t n)
{
    u5s *s = (u5s *)ud;
    if (!dc) { picture(s); s->nframe = 0; while (n--) lcd_command(s, *b++); return; }
    if (s->nframe + n <= 4096) { memcpy(s->frame + s->nframe, b, n); s->nframe += n; } else s->nframe = 5000;         /* not a whole picture */
}
static void m_log(void *ud, uint64_t t, const char *msg) { (void)t; say((u5s *)ud, msg); }
static void m_audio(void *ud, const int16_t *p, uint32_t n, uint32_t rate) { u5s *s = (u5s *)ud; if (s->c.audio && !s->quiet) s->c.audio(s->c.ud, p, n, rate); }
static void m_in(void *ud, int16_t *p, uint32_t n, uint32_t rate) { u5s *s = (u5s *)ud; s->mic = 1; s->mic_at = u5m_time(s->m); if (s->c.audio_in && !s->quiet) s->c.audio_in(s->c.ud, p, n, rate); }

static int new_machine(u5s *s)
{
    u5host h; int i;
    memset(&h, 0, sizeof h); h.ud = s; h.log = m_log; h.drive_read = d_read; h.drive_write = d_write; h.lcd = m_lcd; h.audio = m_audio; h.audio_in = m_in;
    if (s->m) { s->base += u5m_time(s->m); u5m_free(s->m); }
    s->m = u5m_new(&h); if (!s->m) return 1;
    u5m_set_drive(s->m, 0, 0x0A, 0, 512, u5f_sectors(s->fold));
    for (i = 1; i < 6; i++) u5m_set_drive(s->m, i, s->d[i].tag, s->d[i].type, s->d[i].sector, s->d[i].mb * 1048576u / s->d[i].sector);
    u5m_set_verbose(s->m, 0); u5m_set_start_volume(s->m, s->c.start_volume);
    s->nframe = 0; s->dark = s->args = 0; s->nheld = 0; memset(s->rel_at, 0, sizeof s->rel_at); s->cycle = 0; s->pressed = 0; s->mic = 0;
    s->w0seen = s->w0; s->w0dirty = 0; return 0;
}
static void fail(u5s *s, const char *why) { s->st = U5S_FAILED; strncpy(s->note, why ? why : "stopped", sizeof s->note - 1); }
static void power_on(u5s *s, int fresh)
{
    int i; int64_t dt = (int64_t)time(0) - s->off_at;
    if (refresh_folder(s, fresh) || new_machine(s)) { fail(s, "out of memory"); return; }
    if (s->have_power) {
        for (i = 0; i < 6; i++) u5m_set_persistent(s->m, i, i == 1 && s->rescan ? s->reg[1] & ~CLEAN_OFF : s->reg[i]);
        u5m_set_rtc(s->m, s->rtc + (uint32_t)(dt > 0 ? dt : 0));
    }
    s->rescan = 0; s->resumed = 0; s->st = U5S_BOOTING;
    if (u5m_boot(s->m, s->play, s->playlen)) fail(s, u5m_halt(s->m));
}
static void keep_power(u5s *s)
{
    int i; for (i = 0; i < 6; i++) s->reg[i] = u5m_get_persistent(s->m, i);
    s->rtc = u5m_get_rtc(s->m); s->off_at = (int64_t)time(0); s->have_power = 1;
}

/* ------------------------------------------------------------------ state file: "U5SESS01", sections (id, length, data), checksum */
typedef struct { FILE *f; uint64_t sum; int bad; } io;
static void sum(io *o, const uint8_t *p, size_t n)           /* reader and writer must use the same pieces */
{
    uint64_t h = o->sum, v; while (n >= 8) { memcpy(&v, p, 8); h = (h ^ v) * 0x100000001B3ULL; h ^= h >> 29; p += 8; n -= 8; }
    while (n--) h = (h ^ *p++) * 0x100000001B3ULL; o->sum = h;
}
static void out(io *o, const void *p, size_t n) { if (o->bad) return; sum(o, (const uint8_t *)p, n); if (n && fwrite(p, 1, n, o->f) != n) o->bad = 1; }
static void out32(io *o, uint32_t v) { out(o, &v, 4); }
static int in(io *o, void *p, size_t n) { if (o->bad || (n && fread(p, 1, n, o->f) != n)) { o->bad = 1; return 1; } sum(o, (const uint8_t *)p, n); return 0; }
static uint32_t in32(io *o) { uint32_t v = 0; in(o, &v, 4); return v; }
/* a block with its empty pages left out: a snapshot is mostly zeros */
static void out_block(io *o, const uint8_t *p, uint32_t n)
{
    uint32_t i, k, z; out32(o, n);
    for (i = 0; i < n; i += PAGE) { k = n - i < PAGE ? n - i : PAGE; for (z = 0; z < k && !p[i + z]; z++) ; out32(o, z == k ? 0 : 1); if (z < k) out(o, p + i, k); }
}
static uint8_t *in_block(io *o, uint32_t *n)
{
    uint8_t *p; uint32_t i, k; *n = in32(o); if (o->bad || *n > (1u << 29)) { o->bad = 1; return 0; }
    p = (uint8_t *)calloc(1, (size_t)*n + 1); if (!p) { o->bad = 1; return 0; }
    for (i = 0; i < *n && !o->bad; i += PAGE) { k = *n - i < PAGE ? *n - i : PAGE; if (in32(o)) in(o, p + i, k); }
    if (o->bad) { free(p); return 0; }
    return p;
}
int u5s_save(u5s *s)
{
    char tmp[PATHMAX]; io o; int i; uint32_t p, n; uint64_t len = 0; uint8_t *b; int on = s->st == U5S_ON || s->st == U5S_BOOTING; uint64_t chk;
    if (!s->m || strlen(s->state) + 8 > sizeof tmp) return 1;
    if (s->st == U5S_FAILED) return 1;                       /* keep the last good one */
    if (on) keep_power(s);
    commit(s);
    sprintf(tmp, "%s.tmp", s->state); o.f = pl_open(tmp, "wb"); o.sum = 0xCBF29CE484222325ULL; o.bad = 0; if (!o.f) return 1;
    out(&o, "U5SESS01", 8); out32(&o, (uint32_t)(on ? 1 | s->dark << 1 : 0)); for (i = 0; i < 6; i++) out32(&o, s->reg[i]);
    out32(&o, s->rtc); out(&o, &s->off_at, 8); out(&o, s->pix, sizeof s->pix);
    for (i = 1; i < 6; i++) { for (n = p = 0; p < s->d[i].npg; p++) if (s->d[i].pg[p]) n++; out32(&o, n); for (p = 0; p < s->d[i].npg; p++) if (s->d[i].pg[p]) { out32(&o, p); out(&o, s->d[i].pg[p], PAGE); } }
    b = u5f_save(s->fold, &n); if (b) { out_block(&o, b, n); u5f_buf_free(b); } else o.bad = 1;
    if (on) { b = u5m_save(s->m, &len); if (b && len < (1u << 29)) out_block(&o, b, (uint32_t)len); else o.bad = 1; if (b) u5m_buf_free(b); }
    chk = o.sum; if (!o.bad && fwrite(&chk, 1, 8, o.f) != 8) o.bad = 1;
    if (!o.bad && pl_sync(o.f)) o.bad = 1;
    if (fclose(o.f)) o.bad = 1;
    if (o.bad || pl_replace(tmp, s->state)) { pl_remove(tmp); strcpy(s->note, "cannot save the player's state"); return 1; }
    return 0;
}
/* 0 = nothing usable, 1 = the player was off, 2 = continued from a snapshot */
static int load_state(u5s *s)
{
    io o; char id[8]; int i, on, dark, bad = 1; uint32_t p, n, k, flen = 0, mlen = 0; uint8_t *f = 0, *m = 0; uint64_t chk = 0, want;
    o.f = pl_open(s->state, "rb"); if (!o.f) return 0;
    o.sum = 0xCBF29CE484222325ULL; o.bad = 0;
    if (in(&o, id, 8) || memcmp(id, "U5SESS01", 8)) { fclose(o.f); return 0; }
    on = (int)in32(&o); dark = on >> 1 & 1; for (i = 0; i < 6; i++) s->reg[i] = in32(&o);
    s->rtc = in32(&o); in(&o, &s->off_at, 8); in(&o, s->pix, sizeof s->pix);
    for (i = 1; i < 6 && !o.bad; i++) for (n = in32(&o), k = 0; k < n && !o.bad; k++) {
        p = in32(&o); if (o.bad || p >= s->d[i].npg) { o.bad = 1; break; }
        if (!s->d[i].pg[p] && !(s->d[i].pg[p] = (uint8_t *)malloc(PAGE))) { o.bad = 1; break; }
        in(&o, s->d[i].pg[p], PAGE);
    }
    f = in_block(&o, &flen); if (on && f) m = in_block(&o, &mlen);
    want = o.sum; if (!o.bad && fread(&chk, 1, 8, o.f) == 8 && chk == want) bad = 0;
    fclose(o.f);
    if (bad) {                                               /* damaged: as if new */
        for (i = 1; i < 6; i++) for (p = 0; p < s->d[i].npg; p++) { free(s->d[i].pg[p]); s->d[i].pg[p] = 0; }
        memset(s->pix, 0, sizeof s->pix); free(f); free(m); say(s, "the saved state is damaged; starting afresh"); return 0;
    }
    s->have_power = 1; s->serial++;
    i = new_folder(s, f, flen); free(f);
    if (i < 0) { free(m); return 0; }
    if (i || !on) { free(m); return 1; }
    if (new_machine(s) || u5m_load(s->m, m, mlen)) { free(m); say(s, "the snapshot does not fit this version; starting the player"); return 1; }
    free(m); s->dark = dark; s->resumed = 1; s->resumed_at = u5m_time(s->m); s->st = U5S_ON; return 2;
}

/* ------------------------------------------------------------------ interface */
static void begin_cycle(u5s *s)                              /* hold the power button as a user would, then switch on again */
{
    s->held[0] = U5S_POWER; s->nheld = 1; memset(s->rel_at, 0, sizeof s->rel_at); s->rel_at[U5S_POWER] = u5m_time(s->m) + TPS * 7 / 2;
    s->cycle = u5m_time(s->m) + 12 * TPS; u5m_button(s->m, U5S_POWER);
}
u5s *u5s_open(const u5sconf *c)
{
    static const struct { const char *name; uint32_t tag, type, sector, mb; } D[6] = { { 0, 0, 0, 0, 0 }, { "hidden_0B.bin", 0x0B, 2, 512, 32 }, { "hidden_0C.bin", 0x0C, 2, 512, 64 },
        { "sys_50.bin", 0x50, 1, 2048, 16 }, { "sys_60.bin", 0x60, 1, 2048, 16 }, { "sys_70.bin", 0x70, 1, 2048, 16 } };
    u5s *s = (u5s *)calloc(1, sizeof *s); char p[PATHMAX]; FILE *f; uint64_t n = 0; int i, r;
    if (!s) return 0;
    s->c = *c; s->fw = dup(c->firmware_dir); s->state = dup(c->state_file); s->music = dup(c->music_dir);
    if (!s->fw || !s->state || !s->music || strlen(s->fw) + 40 > PATHMAX) goto bad;
    while (strlen(s->music) > 1 && ends(s->music, "/")) s->music[strlen(s->music) - 1] = 0;
    sprintf(p, "%s/sec2_play.bin", s->fw); if (pl_stat(p, 0, &n, 0) || n < 1000 || n > (1u << 26) || !(f = pl_open(p, "rb"))) goto bad;
    s->play = (uint8_t *)malloc((size_t)n); s->playlen = (uint32_t)n; i = !s->play || fread(s->play, 1, (size_t)n, f) != n; fclose(f); if (i) goto bad;
    for (i = 1; i < 6; i++) {
        drive *d = &s->d[i]; d->name = D[i].name; d->tag = D[i].tag; d->type = D[i].type; d->sector = D[i].sector; d->mb = D[i].mb; d->npg = d->mb * 1048576u / PAGE;
        d->pg = (uint8_t **)calloc(d->npg, sizeof *d->pg); sprintf(p, "%s/%s", s->fw, d->name); d->f = pl_open(p, "rb");
        if (!d->pg || (!d->f && d->type == 1)) goto bad;     /* the system drives are part of the firmware */
    }
    r = load_state(s);
    if (r == 0 && new_folder(s, 0, 0) < 0) goto bad;
    if (r == 2 && !s->c.resume) {                            /* the firmware saves its settings when it is switched off: let it, unseen and as fast as possible */
        uint64_t end = u5s_time(s) + 30 * TPS;
        s->quiet = 1; begin_cycle(s); while (s->st == U5S_ON && u5s_time(s) < end) u5s_run(s, TPS / 50); s->quiet = 0;
    } else if (r == 2) { i = sync_folder(s, 1); unread(s); if (i > 0) begin_cycle(s); }      /* new music: let the firmware save its settings, then start afresh */
    else power_on(s, r == 0);
    return s;
bad:
    if (s->m) u5m_free(s->m); s->m = 0; u5s_close(s); return 0;
}
void u5s_close(u5s *s)
{
    int i; uint32_t p;
    if (!s) return;
    if (s->m) { u5s_save(s); u5m_free(s->m); }
    unread(s); if (s->fold) u5f_free(s->fold);
    for (i = 1; i < 6; i++) { if (s->d[i].f) fclose(s->d[i].f); if (s->d[i].pg) for (p = 0; p < s->d[i].npg; p++) free(s->d[i].pg[p]); free(s->d[i].pg); }
    free(s->fw); free(s->state); free(s->music); free(s->play); free(s);
}
static void drop(u5s *s, int b) { int i, k; for (i = k = 0; i < s->nheld; i++) if (s->held[i] != b) s->held[k++] = s->held[i]; s->nheld = k; }
static void apply(u5s *s) { u5m_button(s->m, s->nheld ? s->held[s->nheld - 1] : -1); }
static void switched_off(u5s *s)
{
    int again = s->cycle != 0 || !strcmp(u5m_halt(s->m), U5_HALT_RESET);
    /* a session that was saved while switching itself off: the user has just started the program, so switch on */
    if (s->resumed && !s->pressed && u5m_time(s->m) < s->resumed_at + 5 * TPS) again = 1;
    keep_power(s); s->st = U5S_OFF; s->nheld = 0; s->cycle = 0; s->mic = 0;
    memset(s->pix, 0, sizeof s->pix); s->serial++;
    u5s_save(s); if (again) power_on(s, 0);
}
int u5s_run(u5s *s, uint64_t ticks)
{
    uint64_t t, step; int i;
    while (ticks && s->st != U5S_OFF && s->st != U5S_FAILED) {
        const char *h;
        step = ticks < TPS / 50 ? ticks : TPS / 50; u5m_run(s->m, step); ticks -= step; picture(s); t = u5m_time(s->m);
        h = u5m_halt(s->m);
        if (h && *h) { if (!strcmp(h, U5_HALT_OFF) || !strcmp(h, U5_HALT_RESET)) switched_off(s); else fail(s, h); break; }
        if (s->cycle && t > s->cycle) { keep_power(s); s->rescan = 1; power_on(s, 0); break; }       /* it did not switch off by itself: pull the plug */
        if (s->st == U5S_BOOTING && t > 8 * TPS) s->st = U5S_ON;
        for (i = 0; i < 16; i++) if (s->rel_at[i] && t >= s->rel_at[i]) { s->rel_at[i] = 0; drop(s, i); apply(s); }
        if (s->mic && t > s->mic_at + TPS) s->mic = 0;
        if (s->w0 != s->w0seen) { s->w0seen = s->w0; s->w0at = t; s->w0dirty = 1; }
        else if (s->w0dirty && t > s->w0at + 2 * TPS) { s->w0dirty = 0; commit(s); }
    }
    return s->st;
}
void u5s_button(u5s *s, int b, int down)
{
    uint64_t t;
    if (b < 1 || b > 15) return;
    if (s->ignore == b) { if (!down) s->ignore = 0; return; }            /* still the press that switched the player on */
    if (s->st == U5S_OFF) { if (b == U5S_POWER && down) { s->ignore = b; power_on(s, 0); } return; }
    if (s->st == U5S_FAILED || s->cycle) return;
    t = u5m_time(s->m); s->pressed = 1;
    if (down) { s->rel_at[b] = 0; drop(s, b); if (s->nheld < 8) s->held[s->nheld++] = b; s->down_at[b] = t; }
    else if (t >= s->down_at[b] + MIN_HOLD) drop(s, b); else s->rel_at[b] = s->down_at[b] + MIN_HOLD;
    apply(s);
}
void u5s_power_cycle(u5s *s) { if (s->st == U5S_OFF || s->st == U5S_FAILED) power_on(s, 0); else if (!s->cycle) begin_cycle(s); }
void u5s_set_start_volume(u5s *s, int v) { s->c.start_volume = v; }
int u5s_music_changed(u5s *s) { int n = sync_folder(s, 1); unread(s); return n > 0; }
uint64_t u5s_time(const u5s *s) { return s->base + (s->m ? u5m_time(s->m) : 0); }
int u5s_state(const u5s *s) { return s->st; }
const char *u5s_note(const u5s *s) { return s->note; }
const uint8_t *u5s_screen(u5s *s, uint32_t *serial) { static const uint8_t black[128 * 64]; if (serial) *serial = s->serial; return s->dark ? black : s->pix; }
int u5s_track(u5s *s, u5track *t) { if (s->st != U5S_ON) { memset(t, 0, sizeof *t); return 0; } return u5m_track(s->m, t); }
int u5s_recording(const u5s *s) { return s->mic; }
