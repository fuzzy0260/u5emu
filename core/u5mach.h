/* u5mach - YP-U5 (STMP3770) machine: memory map, peripherals, boot-ROM and drive-layer HLE.
 *
 * Portable C99. The machine owns RAM, the event queue and the peripheral models; everything
 * that touches the outside world goes through the u5host callbacks below, so the same core
 * runs under a desktop front end, a test harness or an Android app.
 *
 * Time: one executed instruction = one tick; 100 000 000 ticks = one second of device time.
 */
#ifndef U5MACH_H
#define U5MACH_H
#include "u5cpu.h"

#define U5_TICKS_PER_SEC 100000000ULL
#define U5_TICKS_PER_MS  100000ULL

typedef struct u5m u5m;

typedef struct u5host {
    void *ud;
    /* firmware debug print and emulator notes; msg has no trailing newline */
    void (*log)(void *ud, uint64_t t, const char *msg);
    /* logical drive access. drive = slot 0..5 as given to u5m_set_drive; buf = one sector.
     * return 0 on success */
    int  (*drive_read)(void *ud, int drive, uint32_t sector, uint8_t *buf);
    int  (*drive_write)(void *ud, int drive, uint32_t sector, const uint8_t *buf);
    /* display interface bytes (dc = 0 command, 1 data) as the panel receives them */
    void (*lcd)(void *ud, int dc, const uint8_t *data, uint32_t n);
    /* one DAC buffer: interleaved 16-bit stereo, 'rate' Hz */
    void (*audio)(void *ud, const int16_t *pcm, uint32_t frames, uint32_t rate);
    /* microphone: fill 'frames' of interleaved 16-bit stereo at 'rate' Hz (the buffer starts zeroed). May be NULL. */
    void (*audio_in)(void *ud, int16_t *pcm, uint32_t frames, uint32_t rate);
} u5host;

U5API u5m  *u5m_new(const u5host *host);
U5API void  u5m_free(u5m *m);
U5API void  u5m_set_drive(u5m *m, int slot, uint32_t tag, uint32_t type, uint32_t sector_size, uint32_t nsect);
U5API void  u5m_set_rtc(u5m *m, uint32_t seconds_since_2000);
U5API uint32_t u5m_get_rtc(const u5m *m);
/* Battery-backed RTC registers (0..5). They survive a power-off: read them when the machine stops with
 * U5_HALT_OFF and set them (with the clock) on the next machine before u5m_boot. */
U5API void  u5m_set_persistent(u5m *m, int n, uint32_t v);
U5API uint32_t u5m_get_persistent(const u5m *m, int n);
U5API uint32_t u5m_audio_reg(u5m *m, uint32_t off);                /* AUDIOOUT register, for tests and tools */
#define U5_HALT_RESET "RESET"                          /* ... after it reset the chip: boot again with the same registers */
#define U5_HALT_OFF "POWER OFF"                        /* u5m_halt() text after the firmware switched itself off */
U5API void  u5m_set_verbose(u5m *m, int on);          /* drive-layer notes and unmodelled-register reports */

/* Load a decrypted boot section (the 'play' section) and run its CALL/JUMP commands.
 * 0 = ready to run, else error (see u5m_halt). The data is copied. */
U5API int   u5m_boot(u5m *m, const uint8_t *sb, uint32_t len);

/* Run for 'ticks' of device time. Returns 0, or 1 once the machine has halted. */
U5API int   u5m_run(u5m *m, uint64_t ticks);
U5API const char *u5m_halt(const u5m *m);
U5API uint64_t u5m_time(const u5m *m);

/* Buttons: steps 1..6 = resistor ladder (LRADC), 8 / 10 = power switch pin at level 1 / 3.
 * u5m_press holds a step from device time 'at' for 'hold' ticks.
 * u5m_button sets the held step immediately (-1 = released). */
U5API void  u5m_press(u5m *m, int step, uint64_t at, uint64_t hold);
U5API void  u5m_button(u5m *m, int step);

/* Guest-virtual read through the MMU. Returns 0 on success. */
U5API int   u5m_peek(u5m *m, uint32_t va, uint8_t *buf, uint32_t n);
U5API u5cpu *u5m_cpu(u5m *m);

/* The firmware starts with the last volume, but never above 15. v = 1..30: start with v instead; 0 = leave it. Set before u5m_boot. */
U5API void  u5m_set_start_volume(u5m *m, int v);

/* Snapshots. u5m_save returns a malloc'd buffer (free it with u5m_buf_free); u5m_load needs a machine that
 * has the same drives set (u5m_set_drive) and the same host callbacks, but need not have booted. 0 = ok. */
U5API uint8_t *u5m_save(u5m *m, uint64_t *len);
U5API void  u5m_buf_free(void *p);
U5API int   u5m_load(u5m *m, const uint8_t *data, uint64_t len);
U5API uint32_t u5m_irq_count(const u5m *m, int irq);
U5API uint32_t u5m_stat(const u5m *m, int which);      /* 0 reads, 1 writes, 2 aborts, 3 unmodelled regs, 4 rom unknown */

#endif
