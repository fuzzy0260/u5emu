/* u5jni - runs a u5session on its own thread: pacing, sound (AAudio), microphone, and the calls from Java (Native.java).
 * Before Android 9 the sound goes through OpenSL ES: the first AAudio (8.x) is unreliable.
 * The emulator belongs to the thread; Java only queues button events and reads copies of the results. */
#include <aaudio/AAudio.h>
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <android/api-level.h>
#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include "u5session.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "u5emu", __VA_ARGS__)
#define TPS U5_TICKS_PER_SEC
#define RING 65536u                                     /* frames, power of two */
#define MICRING 32768u
#define POWER_HOLD 1.5                                  /* seconds, as on the real player */
enum { EV_BUTTON, EV_CYCLE, EV_VOLUME };

typedef struct { int kind, a, b; } event;
static struct {
    pthread_t th; pthread_mutex_t mu; pthread_cond_t cv; int running, quit, visible, asleep;       /* mu guards everything up to 'track' */
    char *fw, *state, *music; int32_t tz; int vol, resume; event ev[64]; int nev;
    uint8_t pix[128 * 64]; uint32_t serial; int st, rec, speed; char note[96]; int loaded; u5track track;
    u5s *s;                                             /* emulator thread only */
    int16_t ring[RING * 2]; atomic_uint wr, rd; atomic_int playing, broken, dry; uint32_t rate; AAudioStream *out; unsigned prefill;
    int16_t mic[MICRING]; atomic_uint mw, mr; atomic_int mic_ok; AAudioStream *in; uint32_t in_rate; double in_retry;
} G = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

/* ---- OpenSL ES: one engine, a queue of short buffers in each direction */
#define SLBUFS 4
typedef struct { SLObjectItf obj; SLAndroidSimpleBufferQueueItf q; int16_t *buf; int frames, ch, at; void (*fn)(int16_t *, int32_t); } slway;
static SLObjectItf sl_obj, sl_mix; static SLEngineItf sl_eng; static slway SO, SI;
static int old_audio(void) { static int v = -1; if (v < 0) v = android_get_device_api_level() < 28; return v; }
static int sl_engine(void)
{
    if (sl_eng) return 0;
    if (slCreateEngine(&sl_obj, 0, 0, 0, 0, 0) || (*sl_obj)->Realize(sl_obj, SL_BOOLEAN_FALSE) || (*sl_obj)->GetInterface(sl_obj, SL_IID_ENGINE, &sl_eng)
        || (*sl_eng)->CreateOutputMix(sl_eng, &sl_mix, 0, 0, 0) || (*sl_mix)->Realize(sl_mix, SL_BOOLEAN_FALSE)) {
        if (sl_mix) (*sl_mix)->Destroy(sl_mix);
        if (sl_obj) (*sl_obj)->Destroy(sl_obj);
        sl_mix = sl_obj = 0; sl_eng = 0; return 1;
    }
    return 0;
}
static void sl_done(SLAndroidSimpleBufferQueueItf q, void *ud)         /* a buffer was played or filled */
{
    slway *w = ud; int16_t *b = w->buf + w->at * w->frames * w->ch;
    w->fn(b, w->frames); w->at = (w->at + 1) % SLBUFS; (*q)->Enqueue(q, b, (SLuint32)(w->frames * w->ch) * 2);
}
static void sl_close(slway *w) { if (w->obj) (*w->obj)->Destroy(w->obj); free(w->buf); memset(w, 0, sizeof *w); }      /* Destroy waits for the callback */
static int sl_open(slway *w, int rec, uint32_t rate, void (*fn)(int16_t *, int32_t))
{
    SLDataLocator_AndroidSimpleBufferQueue lq = { SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, SLBUFS };
    SLDataFormat_PCM pcm = { SL_DATAFORMAT_PCM, rec ? 1 : 2, rate * 1000, SL_PCMSAMPLEFORMAT_FIXED_16, SL_PCMSAMPLEFORMAT_FIXED_16, rec ? SL_SPEAKER_FRONT_CENTER : SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT, SL_BYTEORDER_LITTLEENDIAN };
    SLDataLocator_OutputMix lm = { SL_DATALOCATOR_OUTPUTMIX, 0 }; SLDataLocator_IODevice ld = { SL_DATALOCATOR_IODEVICE, SL_IODEVICE_AUDIOINPUT, SL_DEFAULTDEVICEID_AUDIOINPUT, 0 };
    SLDataSource src = { &lq, &pcm }, mic = { &ld, 0 }; SLDataSink snk = { &lm, 0 }, out = { &lq, &pcm };
    SLInterfaceID id = SL_IID_ANDROIDSIMPLEBUFFERQUEUE; SLboolean must = SL_BOOLEAN_TRUE; SLPlayItf play; SLRecordItf record; int i;
    sl_close(w); if (sl_engine()) return 1;
    lm.outputMix = sl_mix; w->frames = (int)rate / 40; w->ch = rec ? 1 : 2; w->fn = fn; w->buf = calloc((size_t)(w->frames * w->ch * SLBUFS), 2);
    if (!w->buf || (rec ? (*sl_eng)->CreateAudioRecorder(sl_eng, &w->obj, &mic, &out, 1, &id, &must) : (*sl_eng)->CreateAudioPlayer(sl_eng, &w->obj, &src, &snk, 1, &id, &must))
        || (*w->obj)->Realize(w->obj, SL_BOOLEAN_FALSE) || (*w->obj)->GetInterface(w->obj, id, &w->q) || (*w->q)->RegisterCallback(w->q, sl_done, w)) goto bad;
    for (i = 0; i < SLBUFS; i++) if ((*w->q)->Enqueue(w->q, w->buf + i * w->frames * w->ch, (SLuint32)(w->frames * w->ch) * 2)) goto bad;
    if (rec ? (*w->obj)->GetInterface(w->obj, SL_IID_RECORD, &record) || (*record)->SetRecordState(record, SL_RECORDSTATE_RECORDING)
            : (*w->obj)->GetInterface(w->obj, SL_IID_PLAY, &play) || (*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING)) goto bad;
    return 0;
bad: sl_close(w); return 1;
}

/* ---- sound out */
static void play(int16_t *o, int32_t n)
{
    unsigned r = atomic_load(&G.rd), have = atomic_load(&G.wr) - r; int32_t i = 0;
    if (!atomic_load(&G.playing) && have >= G.prefill) atomic_store(&G.playing, 1);
    if (atomic_load(&G.playing)) for (; i < n && (unsigned)i < have; i++) { o[2 * i] = G.ring[((r + i) & (RING - 1)) * 2]; o[2 * i + 1] = G.ring[((r + i) & (RING - 1)) * 2 + 1]; }
    if (i < n) { if (atomic_exchange(&G.playing, 0)) atomic_fetch_add(&G.dry, 1); memset(o + 2 * i, 0, (size_t)(n - i) * 4); }        /* ran dry: refill before going on */
    atomic_store(&G.rd, r + (unsigned)i);
}
static aaudio_data_callback_result_t aa_play(AAudioStream *st, void *ud, void *buf, int32_t n) { (void)st; (void)ud; play(buf, n); return AAUDIO_CALLBACK_RESULT_CONTINUE; }
/* settings that came with Android 9 */
static void aa_set(AAudioStreamBuilder *b, const char *name, int32_t v) { void (*f)(AAudioStreamBuilder *, int32_t) = (void (*)(AAudioStreamBuilder *, int32_t))dlsym(RTLD_DEFAULT, name); if (f) f(b, v); }
static int out_open(void) { return G.out || SO.obj; }
static void gone(AAudioStream *st, void *ud, aaudio_result_t e) { (void)st; (void)ud; (void)e; atomic_store(&G.broken, 1); }     /* e.g. headphones unplugged */
static void close_out(void) { if (G.out) { AAudioStream_requestStop(G.out); AAudioStream_close(G.out); G.out = 0; } sl_close(&SO); }
static void open_out(uint32_t rate)
{
    AAudioStreamBuilder *b; aaudio_result_t r;
    close_out(); atomic_store(&G.rd, atomic_load(&G.wr)); atomic_store(&G.playing, 0); atomic_store(&G.broken, 0); G.rate = rate; G.prefill = rate / 4;         /* 0.25 s: covers the pause while the state is saved */
    if (old_audio()) { LOG("audio output %u Hz (OpenSL ES)%s", rate, sl_open(&SO, 0, rate, play) ? ": failed" : ""); return; }
    if (AAudio_createStreamBuilder(&b)) return;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16); AAudioStreamBuilder_setChannelCount(b, 2); AAudioStreamBuilder_setSampleRate(b, (int32_t)rate);
    aa_set(b, "AAudioStreamBuilder_setUsage", 1 /* media */); aa_set(b, "AAudioStreamBuilder_setContentType", 2 /* music */);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_POWER_SAVING);
    AAudioStreamBuilder_setDataCallback(b, aa_play, 0); AAudioStreamBuilder_setErrorCallback(b, gone, 0);
    r = AAudioStreamBuilder_openStream(b, &G.out); AAudioStreamBuilder_delete(b);
    if (r) { G.out = 0; LOG("audio output: %s", AAudio_convertResultToText(r)); return; }
    AAudioStream_requestStart(G.out); LOG("audio output %u Hz", rate);
}
static void s_audio(void *ud, const int16_t *p, uint32_t n, uint32_t rate)
{
    unsigned w = atomic_load(&G.wr), i; (void)ud;
    if (rate != G.rate || atomic_load(&G.broken)) open_out(rate);
    if (!out_open()) return;
    for (i = 0; i < n && w - atomic_load(&G.rd) < RING; i++, w++) { G.ring[(w & (RING - 1)) * 2] = p[2 * i]; G.ring[(w & (RING - 1)) * 2 + 1] = p[2 * i + 1]; }
    atomic_store(&G.wr, w);
}

/* ---- microphone: opened when the player records, closed soon after */
static void hear(int16_t *p, int32_t n)
{
    unsigned w = atomic_load(&G.mw); int32_t i;
    for (i = 0; i < n && w - atomic_load(&G.mr) < MICRING; i++, w++) G.mic[w & (MICRING - 1)] = p[i];
    atomic_store(&G.mw, w);
}
static aaudio_data_callback_result_t aa_hear(AAudioStream *st, void *ud, void *buf, int32_t n) { (void)st; (void)ud; hear(buf, n); return AAUDIO_CALLBACK_RESULT_CONTINUE; }
static void close_in(void) { if (G.in) { AAudioStream_requestStop(G.in); AAudioStream_close(G.in); G.in = 0; } sl_close(&SI); }
static void s_mic(void *ud, int16_t *p, uint32_t n, uint32_t rate)
{
    unsigned r, i; (void)ud; rate = (rate + 12) / 25 * 25;
    if ((!(G.in || SI.obj) || rate != G.in_rate) && atomic_load(&G.mic_ok) && now() > G.in_retry) {
        AAudioStreamBuilder *b; close_in(); G.in_rate = rate; G.in_retry = now() + 1; atomic_store(&G.mr, atomic_load(&G.mw));
        if (old_audio()) { if (sl_open(&SI, 1, rate, hear)) LOG("microphone %u Hz (OpenSL ES): failed", rate); }
        else if (!AAudio_createStreamBuilder(&b)) {
            AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT); AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16); AAudioStreamBuilder_setChannelCount(b, 1);
            AAudioStreamBuilder_setSampleRate(b, (int32_t)rate); aa_set(b, "AAudioStreamBuilder_setInputPreset", 6 /* voice recognition */); AAudioStreamBuilder_setDataCallback(b, aa_hear, 0);
            if (AAudioStreamBuilder_openStream(b, &G.in)) G.in = 0; else AAudioStream_requestStart(G.in);
            AAudioStreamBuilder_delete(b);
        }
    }
    r = atomic_load(&G.mr);
    if (atomic_load(&G.mw) - r > MICRING / 2) r = atomic_load(&G.mw) - n;                    /* never far behind */
    for (i = 0; i < n && r != atomic_load(&G.mw); i++, r++) p[2 * i] = p[2 * i + 1] = G.mic[r & (MICRING - 1)];
    atomic_store(&G.mr, r);
}
static void s_log(void *ud, const char *m) { (void)ud; LOG("%s", m); }

/* ---- the emulator thread */
static void publish(int track)
{
    static u5track t; uint32_t ser; const uint8_t *p = u5s_screen(G.s, &ser); int l = track ? u5s_track(G.s, &t) : 0;
    pthread_mutex_lock(&G.mu);
    if (ser != G.serial) { memcpy(G.pix, p, sizeof G.pix); G.serial = ser; }
    G.st = u5s_state(G.s); G.rec = u5s_recording(G.s); strcpy(G.note, u5s_note(G.s));
    if (track) { G.loaded = l; G.track = t; }
    pthread_mutex_unlock(&G.mu);
}
static void nap(double s)                               /* until an event or for s seconds; mu held */
{
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t); t.tv_sec += (time_t)s; t.tv_nsec += (long)((s - (time_t)s) * 1e9);
    if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&G.cv, &G.mu, &t);
}
static void *run(void *arg)
{
    u5sconf c; double w0, saved, next = 0, quiet, mark, t, rep = now(), work = 0, on_at = 0; unsigned low = RING; int late = 0; uint64_t v0, vm, v; int i, n, vis, st, busy; event ev[64]; (void)arg;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -16);
    memset(&c, 0, sizeof c); c.firmware_dir = G.fw; c.state_file = G.state; c.music_dir = G.music; c.seconds_east = G.tz; c.start_volume = G.vol; c.resume = G.resume; c.log = s_log; c.audio = s_audio; c.audio_in = s_mic;
    G.s = u5s_open(&c);
    if (!G.s) { pthread_mutex_lock(&G.mu); G.st = U5S_FAILED; strcpy(G.note, "no firmware"); pthread_mutex_unlock(&G.mu); return 0; }
    w0 = saved = quiet = mark = now(); v0 = vm = u5s_time(G.s); publish(1);
    for (;;) {
        pthread_mutex_lock(&G.mu);
        n = G.nev; memcpy(ev, G.ev, (size_t)n * sizeof *ev); G.nev = 0; vis = G.visible; i = G.quit;
        pthread_mutex_unlock(&G.mu);
        if (i) break;
        for (i = 0; i < n; i++) {
            if (ev[i].kind == EV_CYCLE) { on_at = 0; u5s_power_cycle(G.s); }
            else if (ev[i].kind == EV_VOLUME) u5s_set_start_volume(G.s, ev[i].a);
            else if (ev[i].a == U5S_POWER && ev[i].b && u5s_state(G.s) == U5S_OFF) on_at = now() + POWER_HOLD;     /* switches on when it is held long enough */
            else { if (ev[i].a == U5S_POWER) on_at = 0; u5s_button(G.s, ev[i].a, ev[i].b); }
        }
        if (on_at && now() >= on_at) { on_at = 0; if (u5s_state(G.s) == U5S_OFF) u5s_button(G.s, U5S_POWER, 1); }
        t = now(); st = u5s_state(G.s);
        busy = st == U5S_BOOTING || u5s_recording(G.s) || (G.loaded && (G.track.state == U5_PLAY_PLAYING || G.track.state == U5_PLAY_SEEKING));
        if (vis || busy || n) quiet = t;
        if (st == U5S_OFF || st == U5S_FAILED || t - quiet > 5) {       /* off, or out of sight and silent: sleep */
            close_out(); G.rate = 0; close_in();
            if (st == U5S_ON) { u5s_save(G.s); LOG("sleeping"); }
            publish(1); pthread_mutex_lock(&G.mu); G.asleep = 1;
            while (!G.quit && !G.nev && !(st == U5S_ON && G.visible) && !(on_at && now() >= on_at)) nap(on_at ? (on_at - now() > 0.002 ? on_at - now() : 0.002) : 60);
            G.asleep = 0; pthread_mutex_unlock(&G.mu);
            w0 = saved = quiet = mark = now(); v0 = vm = u5s_time(G.s); continue;
        }
        v = u5s_time(G.s);
        {   /* the wall clock sets the pace; a little faster or slower keeps the sound buffer half a prefill above empty */
            double fill = out_open() && atomic_load(&G.playing) ? (double)(atomic_load(&G.wr) - atomic_load(&G.rd)) / (G.prefill + 1.0) : 1.0, adj = (1.0 - fill) * 0.01;
            double due; if (adj > 0.005) adj = 0.005; if (adj < -0.005) adj = -0.005;
            due = (t - w0) * (1 + adj) * TPS - (double)(v - v0);
            if (due > (st == U5S_BOOTING ? TPS / 20 : TPS / 4)) { w0 = t; v0 = v; due = TPS / 100; late++; }          /* too late: do not catch up */
            if (t - w0 > 1) { w0 = t - due / TPS; v0 = v; }               /* rebase, so that adj acts on the last second only */
            if (due < TPS / 200) { pthread_mutex_lock(&G.mu); if (!G.nev && !G.quit) nap(0.005); pthread_mutex_unlock(&G.mu); continue; }
            { double a = now(); u5s_run(G.s, (uint64_t)(due > TPS / 50 ? TPS / 50 : due)); work += now() - a; }
            if (atomic_load(&G.playing)) { unsigned f = atomic_load(&G.wr) - atomic_load(&G.rd); if (f < low) low = f; }
            if (now() - rep >= 10) {
                LOG("[pace] speed %d%%, busy %.0f%%, sound buffer low %.0f ms, ran dry %d, late %d", G.speed, work / (now() - rep) * 100, low == RING ? -1.0 : low * 1000.0 / (G.rate ? G.rate : 44100), atomic_exchange(&G.dry, 0), late);
                rep = now(); work = 0; low = RING; late = 0;
            }
        }
        if ((G.in || SI.obj) && !u5s_recording(G.s)) close_in();
        t = now(); if (t - mark >= 1) { G.speed = (int)((double)(u5s_time(G.s) - vm) / TPS / (t - mark) * 100 + 0.5); mark = t; vm = u5s_time(G.s); }
        i = t >= next; if (i) next = t + 0.2;
        publish(i);
        if (t - saved > 120) { saved = t; if (u5s_state(G.s) == U5S_ON) u5s_save(G.s); }
    }
    close_out(); G.rate = 0; close_in(); u5s_close(G.s); G.s = 0; LOG("stopped"); return 0;
}

/* ---- Java */
#define JF(ret, name) JNIEXPORT ret JNICALL Java_kr_pe_podo_u5emu_Native_##name
static char *str(JNIEnv *e, jbyteArray a) { jsize n = (*e)->GetArrayLength(e, a); char *s = calloc(1, (size_t)n + 1); if (s) (*e)->GetByteArrayRegion(e, a, 0, n, (jbyte *)s); return s; }
static jbyteArray bytes(JNIEnv *e, const char *s) { jsize n = (jsize)strlen(s); jbyteArray a = (*e)->NewByteArray(e, n); if (a) (*e)->SetByteArrayRegion(e, a, 0, n, (const jbyte *)s); return a; }

JF(void, start)(JNIEnv *e, jclass k, jbyteArray fw, jbyteArray state, jbyteArray music, jint tz, jint vol, jboolean resume)
{
    (void)k; if (G.running) return;
    free(G.fw); free(G.state); free(G.music); G.fw = str(e, fw); G.state = str(e, state); G.music = str(e, music); G.tz = tz; G.vol = vol; G.resume = resume;
    G.quit = G.nev = G.loaded = G.rec = 0; G.st = U5S_BOOTING; G.note[0] = 0; G.serial = 0; memset(&G.track, 0, sizeof G.track); memset(G.pix, 0, sizeof G.pix);
    G.running = !pthread_create(&G.th, 0, run, 0);
}
JF(void, stop)(JNIEnv *e, jclass k)                     /* saves; returns when everything is written */
{
    (void)e; (void)k; if (!G.running) return;
    pthread_mutex_lock(&G.mu); G.quit = 1; pthread_cond_signal(&G.cv); pthread_mutex_unlock(&G.mu); pthread_join(G.th, 0); G.running = 0;
}
static void post(int kind, int a, int b)
{
    pthread_mutex_lock(&G.mu); if (G.nev < 64) { G.ev[G.nev].kind = kind; G.ev[G.nev].a = a; G.ev[G.nev++].b = b; } pthread_cond_signal(&G.cv); pthread_mutex_unlock(&G.mu);
}
JF(void, button)(JNIEnv *e, jclass k, jint b, jboolean down) { (void)e; (void)k; post(EV_BUTTON, b, down); }
JF(void, powerCycle)(JNIEnv *e, jclass k) { (void)e; (void)k; post(EV_CYCLE, 0, 0); }
JF(void, startVolume)(JNIEnv *e, jclass k, jint v) { (void)e; (void)k; post(EV_VOLUME, v, 0); }
JF(void, setVisible)(JNIEnv *e, jclass k, jboolean v) { (void)e; (void)k; pthread_mutex_lock(&G.mu); G.visible = v; pthread_cond_signal(&G.cv); pthread_mutex_unlock(&G.mu); }
JF(void, allowMic)(JNIEnv *e, jclass k, jboolean v) { (void)e; (void)k; atomic_store(&G.mic_ok, v); }
/* copies the picture as ARGB when it differs from 'serial'; returns the picture's serial */
JF(jint, screen)(JNIEnv *e, jclass k, jintArray out, jint serial)
{
    jint px[128 * 64], ser; int i; (void)k;
    pthread_mutex_lock(&G.mu); ser = (jint)G.serial; if (ser != serial) for (i = 0; i < 128 * 64; i++) px[i] = (jint)(0xFF000000u | (uint32_t)G.pix[i] * 0x111111u); pthread_mutex_unlock(&G.mu);
    if (ser != serial) (*e)->SetIntArrayRegion(e, out, 0, 128 * 64, px);
    return ser;
}
/* out: power state, recording, speed %, track loaded, play state, elapsed ms, total ms, index, count, local_text, asleep, sample rate, kbit/s */
JF(void, status)(JNIEnv *e, jclass k, jintArray out)
{
    jint v[13]; (void)k; pthread_mutex_lock(&G.mu);
    v[0] = G.st; v[1] = G.rec; v[2] = G.speed; v[3] = G.loaded; v[4] = (jint)G.track.state; v[5] = (jint)G.track.elapsed_ms; v[6] = (jint)G.track.total_ms; v[7] = (jint)G.track.index;
    v[8] = (jint)G.track.count; v[9] = (jint)G.track.local_text; v[10] = G.asleep; v[11] = (jint)G.track.rate; v[12] = (jint)G.track.kbps;
    pthread_mutex_unlock(&G.mu); (*e)->SetIntArrayRegion(e, out, 0, 13, v);
}
/* 0 note, 1 file, 2 title, 3 artist, 4 album */
JF(jbyteArray, text)(JNIEnv *e, jclass k, jint which)
{
    char b[800]; const char *s; (void)k; pthread_mutex_lock(&G.mu);
    s = which == 0 ? G.note : which == 1 ? G.track.file : which == 2 ? G.track.title : which == 3 ? G.track.artist : G.track.album; strncpy(b, s, sizeof b - 1); b[sizeof b - 1] = 0;
    pthread_mutex_unlock(&G.mu); return bytes(e, b);
}
