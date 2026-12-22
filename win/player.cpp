/* The same loop as android/app/src/main/cpp/u5jni.c, with waveOut/waveIn for the sound. */
#include "player.h"
#include <mmsystem.h>
#include <atomic>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define TPS U5_TICKS_PER_SEC
static const unsigned RING = 65536, MICRING = 32768;    /* frames, powers of two */
static const double POWER_HOLD = 1.5;                   /* seconds, as on the real player */
static const int NBUF = 4;
enum { EV_BUTTON, EV_CYCLE, EV_VOLUME };
struct Event { int kind, a, b; };

static struct {
    HANDLE thread, wake; CRITICAL_SECTION mu; bool ready, quit;           /* mu guards up to 'st' */
    Event ev[64]; int nev; uint8_t pix[128 * 64]; uint32_t serial; Info st;
    std::string fw, state, music; int vol; bool resume; FILE *log;
    u5s *s;                                             /* emulator thread only */
} G;

static double now() { static LARGE_INTEGER f; LARGE_INTEGER t; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (double)t.QuadPart / (double)f.QuadPart; }
static void s_log(void *, const char *m) { if (G.log) { fprintf(G.log, "%8.2f %s\n", G.s ? (double)u5s_time(G.s) / TPS : 0.0, m); fflush(G.log); } }

/* ---- sound out: a thread moves the ring into four short buffers */
static int16_t ring[RING * 2];
static std::atomic<unsigned> wr, rd;
static std::atomic<int> playing, broken, dry;
static struct { HWAVEOUT h; HANDLE ev, th; std::atomic<int> stop; WAVEHDR hdr[NBUF]; int16_t *mem; unsigned n; } O;
static uint32_t rate; static unsigned prefill; static double out_retry;

static void fill(int16_t *o, unsigned n)
{
    unsigned r = rd, have = wr - r, i = 0;
    if (!playing && have >= prefill) playing = 1;
    if (playing) for (; i < n && i < have; i++) { unsigned k = (r + i) & (RING - 1); o[2 * i] = ring[k * 2]; o[2 * i + 1] = ring[k * 2 + 1]; }
    if (i < n) { if (playing.exchange(0)) dry++; memset(o + 2 * i, 0, (n - i) * 4); }           /* ran dry: refill before going on */
    rd = r + i;
}
static DWORD WINAPI feed(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    while (!O.stop) {
        for (int i = 0; i < NBUF; i++) if (O.hdr[i].dwFlags & WHDR_DONE) { fill((int16_t *)O.hdr[i].lpData, O.n); if (waveOutWrite(O.h, &O.hdr[i], sizeof O.hdr[i])) { broken = 1; return 0; } }
        WaitForSingleObject(O.ev, 200);
    }
    return 0;
}
static WAVEFORMATEX format(uint32_t hz, int ch)
{
    WAVEFORMATEX f = {}; f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = (WORD)ch; f.nSamplesPerSec = hz; f.wBitsPerSample = 16; f.nBlockAlign = (WORD)(2 * ch); f.nAvgBytesPerSec = hz * 2 * ch; return f;
}
static void close_out()
{
    if (!O.h) return;
    O.stop = 1; SetEvent(O.ev); WaitForSingleObject(O.th, INFINITE); CloseHandle(O.th);
    waveOutReset(O.h); for (auto &h : O.hdr) waveOutUnprepareHeader(O.h, &h, sizeof h);
    waveOutClose(O.h); CloseHandle(O.ev); delete[] O.mem; O.h = 0;
}
static void open_out(uint32_t hz)
{
    WAVEFORMATEX f = format(hz, 2);
    close_out(); rd = wr.load(); playing = 0; broken = 0; rate = hz; prefill = hz / 5; O.n = hz / 50; O.stop = 0;
    O.ev = CreateEventW(0, FALSE, FALSE, 0);
    if (waveOutOpen(&O.h, WAVE_MAPPER, &f, (DWORD_PTR)O.ev, 0, CALLBACK_EVENT)) { O.h = 0; CloseHandle(O.ev); out_retry = now() + 2; s_log(0, "no sound output"); return; }
    O.mem = new int16_t[O.n * 2 * NBUF]();
    for (int i = 0; i < NBUF; i++) { O.hdr[i] = WAVEHDR(); O.hdr[i].lpData = (LPSTR)(O.mem + O.n * 2 * i); O.hdr[i].dwBufferLength = O.n * 4; waveOutPrepareHeader(O.h, &O.hdr[i], sizeof O.hdr[i]); O.hdr[i].dwFlags |= WHDR_DONE; }
    O.th = CreateThread(0, 0, feed, 0, 0, 0);
}
static void s_audio(void *, const int16_t *p, uint32_t n, uint32_t hz)
{
    if (hz != rate || broken || (!O.h && now() > out_retry)) open_out(hz);
    if (!O.h) return;
    unsigned w = wr;
    for (uint32_t i = 0; i < n && w - rd < RING; i++, w++) { ring[(w & (RING - 1)) * 2] = p[2 * i]; ring[(w & (RING - 1)) * 2 + 1] = p[2 * i + 1]; }
    wr = w;
}

/* ---- microphone: opened when the player records, closed soon after. Polled from the emulator thread. */
static struct { HWAVEIN h; WAVEHDR hdr[8]; int16_t *mem; unsigned n; int next; uint32_t rate; double retry; int16_t q[MICRING]; unsigned w, r; } M;
static void close_in()
{
    if (!M.h) return;
    waveInReset(M.h); for (auto &h : M.hdr) waveInUnprepareHeader(M.h, &h, sizeof h);
    waveInClose(M.h); delete[] M.mem; M.h = 0;
}
static void s_mic(void *, int16_t *p, uint32_t n, uint32_t hz)
{
    hz = (hz + 12) / 25 * 25;
    if ((!M.h || hz != M.rate) && now() > M.retry) {
        WAVEFORMATEX f = format(hz, 1); close_in(); M.rate = hz; M.retry = now() + 1; M.r = M.w; M.next = 0; M.n = hz / 50;
        if (waveInOpen(&M.h, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL)) M.h = 0;
        else {
            M.mem = new int16_t[M.n * 8]();
            for (int i = 0; i < 8; i++) { M.hdr[i] = WAVEHDR(); M.hdr[i].lpData = (LPSTR)(M.mem + M.n * i); M.hdr[i].dwBufferLength = M.n * 2; waveInPrepareHeader(M.h, &M.hdr[i], sizeof M.hdr[i]); waveInAddBuffer(M.h, &M.hdr[i], sizeof M.hdr[i]); }
            waveInStart(M.h);
        }
    }
    if (M.h) while (M.hdr[M.next].dwFlags & WHDR_DONE) {
        WAVEHDR &h = M.hdr[M.next]; const int16_t *s = (const int16_t *)h.lpData;
        for (DWORD i = 0; i < h.dwBytesRecorded / 2; i++) M.q[M.w++ & (MICRING - 1)] = s[i];
        h.dwFlags &= ~WHDR_DONE; if (waveInAddBuffer(M.h, &h, sizeof h)) break;
        M.next = (M.next + 1) % 8;
    }
    if (M.w - M.r > hz / 2) M.r = M.w - hz / 10;        /* never far behind */
    for (uint32_t i = 0; i < n && M.r != M.w; i++, M.r++) p[2 * i] = p[2 * i + 1] = M.q[M.r & (MICRING - 1)];
}

/* ---- the emulator thread */
static u5track cur; static bool cur_loaded; static int speed;
static void publish(bool track)
{
    uint32_t ser; const uint8_t *p = u5s_screen(G.s, &ser); if (track) cur_loaded = u5s_track(G.s, &cur) != 0;
    EnterCriticalSection(&G.mu);
    if (ser != G.serial) { memcpy(G.pix, p, sizeof G.pix); G.serial = ser; }
    G.st.state = u5s_state(G.s); G.st.speed = speed; strncpy(G.st.note, u5s_note(G.s), sizeof G.st.note - 1);
    if (track) { G.st.loaded = cur_loaded; G.st.track = cur; }
    LeaveCriticalSection(&G.mu);
}
static DWORD WINAPI run(void *)
{
    TIME_ZONE_INFORMATION z; DWORD d = GetTimeZoneInformation(&z); u5sconf c = {}; Event ev[64];
    c.firmware_dir = G.fw.c_str(); c.state_file = G.state.c_str(); c.music_dir = G.music.c_str(); c.start_volume = G.vol; c.resume = G.resume; c.log = s_log; c.audio = s_audio; c.audio_in = s_mic;
    c.seconds_east = -60 * (z.Bias + (d == TIME_ZONE_ID_DAYLIGHT ? z.DaylightBias : d == TIME_ZONE_ID_STANDARD ? z.StandardBias : 0));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); timeBeginPeriod(1); memset(&cur, 0, sizeof cur); cur_loaded = false; speed = 0;
    G.s = u5s_open(&c);
    if (!G.s) { EnterCriticalSection(&G.mu); G.st.state = U5S_FAILED; strcpy(G.st.note, "no firmware"); LeaveCriticalSection(&G.mu); timeEndPeriod(1); return 0; }
    double w0, saved, mark, rep, next = 0, on_at = 0, work = 0; w0 = saved = mark = rep = now(); uint64_t v0, vm; v0 = vm = u5s_time(G.s); int late = 0; publish(true);
    for (;;) {
        EnterCriticalSection(&G.mu); int n = G.nev; memcpy(ev, G.ev, n * sizeof *ev); G.nev = 0; bool q = G.quit; LeaveCriticalSection(&G.mu);
        if (q) break;
        for (int i = 0; i < n; i++) {
            if (ev[i].kind == EV_CYCLE) { on_at = 0; u5s_power_cycle(G.s); }
            else if (ev[i].kind == EV_VOLUME) u5s_set_start_volume(G.s, ev[i].a);
            else if (ev[i].a == U5S_POWER && ev[i].b && u5s_state(G.s) == U5S_OFF) on_at = now() + POWER_HOLD;   /* switches on when it is held long enough */
            else { if (ev[i].a == U5S_POWER) on_at = 0; u5s_button(G.s, ev[i].a, ev[i].b); }
        }
        if (on_at && now() >= on_at) { on_at = 0; if (u5s_state(G.s) == U5S_OFF) u5s_button(G.s, U5S_POWER, 1); }
        int st = u5s_state(G.s); double t = now();
        if (st == U5S_OFF || st == U5S_FAILED) {
            close_out(); rate = 0; close_in(); speed = 0; publish(true);
            WaitForSingleObject(G.wake, on_at ? 20 : 500);
            w0 = saved = mark = now(); v0 = vm = u5s_time(G.s); continue;
        }
        uint64_t v = u5s_time(G.s);
        /* the wall clock sets the pace; a little faster or slower keeps the sound buffer at its level */
        double level = O.h && playing ? (double)(wr - rd) / (prefill + 1.0) : 1.0, adj = (1.0 - level) * 0.01;
        if (adj > 0.005) adj = 0.005;
        if (adj < -0.005) adj = -0.005;
        double due = (t - w0) * (1 + adj) * TPS - (double)(v - v0);
        if (due > (double)(st == U5S_BOOTING ? TPS / 20 : TPS / 4)) { w0 = t; v0 = v; due = (double)(TPS / 100); late++; }            /* too late: do not catch up */
        if (t - w0 > 1) { w0 = t - due / TPS; v0 = v; }  /* rebase, so that adj acts on the last second only */
        if (due < TPS / 200) { WaitForSingleObject(G.wake, 4); continue; }
        u5s_run(G.s, (uint64_t)(due > TPS / 50 ? TPS / 50 : due)); work += now() - t;
        if (M.h && !u5s_recording(G.s)) close_in();
        t = now();
        if (t - mark >= 1) { speed = (int)((double)(u5s_time(G.s) - vm) / TPS / (t - mark) * 100 + 0.5); mark = t; vm = u5s_time(G.s); }
        if (t - rep >= 10) { char b[120]; snprintf(b, sizeof b, "[pace] speed %d%%, busy %.0f%%, ran dry %d, late %d", speed, work / (t - rep) * 100, dry.exchange(0), late); s_log(0, b); rep = t; work = 0; late = 0; }
        bool tr = t >= next; if (tr) next = t + 0.2;
        publish(tr);
        if (t - saved > 120) { saved = t; if (u5s_state(G.s) == U5S_ON) u5s_save(G.s); }
    }
    close_out(); rate = 0; close_in(); u5s_close(G.s); G.s = 0; timeEndPeriod(1); return 0;
}

/* ---- called by the window */
bool player_start(const std::string &fw, const std::string &state, const std::string &music, int vol, bool resume, bool log)
{
    if (G.thread) return true;
    if (!G.ready) { InitializeCriticalSection(&G.mu); G.wake = CreateEventW(0, FALSE, FALSE, 0); G.ready = true; }
    G.fw = fw; G.state = state; G.music = music; G.vol = vol; G.resume = resume; G.quit = false; G.nev = 0; G.st = Info(); memset(G.pix, 0, sizeof G.pix); G.serial++;
    if (log && !G.log) G.log = _wfopen(L"u5emu.log", L"w");
    G.thread = CreateThread(0, 0, run, 0, 0, 0); return G.thread != 0;
}
void player_stop()
{
    if (!G.thread) return;
    EnterCriticalSection(&G.mu); G.quit = true; LeaveCriticalSection(&G.mu); SetEvent(G.wake);
    WaitForSingleObject(G.thread, INFINITE); CloseHandle(G.thread); G.thread = 0;
}
static void post(int kind, int a, int b)
{
    if (!G.ready) return;
    EnterCriticalSection(&G.mu); if (G.nev < 64) { Event e = { kind, a, b }; G.ev[G.nev++] = e; } LeaveCriticalSection(&G.mu); SetEvent(G.wake);
}
void player_button(int b, bool down) { post(EV_BUTTON, b, down); }
void player_cycle() { post(EV_CYCLE, 0, 0); }
void player_start_volume(int v) { post(EV_VOLUME, v, 0); }
bool player_screen(uint8_t *pix, uint32_t *serial)
{
    if (!G.ready) return false;
    EnterCriticalSection(&G.mu); bool fresh = *serial != G.serial; if (fresh) { memcpy(pix, G.pix, sizeof G.pix); *serial = G.serial; } LeaveCriticalSection(&G.mu); return fresh;
}
void player_status(Info *s) { if (!G.ready) return; EnterCriticalSection(&G.mu); *s = G.st; LeaveCriticalSection(&G.mu); }
