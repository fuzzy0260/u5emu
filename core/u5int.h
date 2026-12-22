/* internal: shared between u5mach.c (machine, HLE) and u5dev.c (peripherals). Not a public API. */
#ifndef U5INT_H
#define U5INT_H
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "u5mach.h"

/* memory map */
#define RAM_LO_BASE   0x00000000u
#define RAM_LO_SIZE   0x00400000u
#define DRAM_BASE     0x40000000u
#define DRAM_SIZE     0x04000000u
#define MMIO_BASE     0x80000000u
#define MMIO_SIZE     0x00100000u
#define PLAIN_BASE    0x800C0000u          /* the player's L1 page table lives here: plain memory */
#define PLAIN_SIZE    0x00004000u
#define HIVEC_BASE    0xFFFF0000u
#define HIVEC_SIZE    0x00010000u
#define RETTRAP       0xF0000000u
#define STACK0        0x3FF00u

#define SLICE         200000u
#define TICK_INSNS    100000u
#define DMA_DELAY     1500u

#define IRQ_GPMI_DMA  13
#define IRQ_ECC8      21
#define IRQ_TIMER0    28
#define IRQ_DAC_DMA   5
#define IRQ_ADC_DMA   7
#define IRQ_LCDIF_DMA 45
#define IRQ_DCP       54
#define IRQ_LRADC_BTN 43

enum { D_ICOLL, D_APBH, D_ECC8, D_GPMI, D_LCDIF, D_TIMROT, D_DUART, D_RTC, D_DIGCTL, D_POWER,
       D_PWM, D_DCP, D_CLKCTRL, D_I2C, D_LRADC, D_APBX, D_AUDIO, D_AUDIN, NDEV };
#define NDEV_V1 D_AUDIN                                /* devices in a version 1 snapshot */

enum { EV_TICK, EV_TIM, EV_APBH_DONE, EV_DAC_WAIT, EV_DAC_END, EV_ECC_DONE, EV_DCP_DONE, EV_LRADC, EV_BTN, EV_ADC_WAIT, EV_ADC_END };

typedef struct { uint64_t when; uint32_t seq; int type; uint32_t p[4]; } u5ev;

/* NAND chip: large page, sparse storage */
#define NAND_PAGE   4096u
#define NAND_SPARE  128u
#define NAND_FULL   (NAND_PAGE + NAND_SPARE)
#define NAND_PPB    128u
#define NAND_BLOCKS 4096u
typedef struct {
    uint8_t ident[8]; uint8_t **store;               /* [rows] -> NAND_FULL bytes or NULL */
    int cmd; uint8_t addr[8]; int naddr;
    uint8_t out[NAND_FULL]; uint32_t outlen, optr;
    uint8_t prog[NAND_FULL]; int has_prog; uint32_t prog_row, col;
} u5nand;

#define SRC_TAPS  16
#define SRC_SLOTS 8
typedef struct { uint32_t tag, type, sector, nsect; } u5drive;

struct u5m {
    u5cpu *cpu; u5host h;
    uint8_t *lo, *dram, *hivec, *plain, *mmio;
    uint32_t *r[NDEV];                                /* register files, 4096 words each */
    /* time and events */
    uint64_t t, ic0; int frozen; uint64_t slice_end;
    u5ev ev[96]; int nev; uint32_t seq;
    uint64_t pending; uint32_t irq_count[64]; int last_irq;
    int tick_on, wfi_seen; uint64_t idle_ticks;
    int halted; char halt_msg[160];
    int verbose;
    /* boot image */
    uint8_t *sb; uint32_t sblen; uint32_t log_fn, media_init_wrapper;
    int start_volume;                       /* 0 = the firmware's own */
    /* fallback registers */
    struct { uint32_t addr; uint32_t cnt; } poll[2048]; int unmodelled_seen; uint32_t stat_rd, stat_wr;
    /* devices */
    int dev_known[NDEV];
    uint64_t tim_due[4]; int tim_has[4]; uint32_t tim_gen[4], tim_step[4], tim_prog[4][4];
    uint32_t apbh_phore[8]; int apbh_busy[8];
    uint32_t apbx_phore[8]; int apbx_dac_busy; uint32_t apbx_dac_gen;
    double dac_gain[2]; int dac_gain_set;                 /* output gain now in effect (left, right); not in snapshots, re-read after a load */
    uint8_t dcp_keys[4][16]; uint32_t dcp_kidx, dcp_kword;
    uint32_t digctl_us; uint8_t digctl_has[0x1000];
    uint32_t rtc_secbase;
    uint32_t lradc_ch[8]; int lradc_running; uint32_t lradc_period;
    uint32_t nand_ecc_reads, aux_size, lcd_bytes, uart_n;
    u5nand nand;
    /* HLE */
    uint32_t rom_calls[64]; uint32_t rom_unknown[64]; uint32_t rom_unknown_total;
    u5drive drives[6]; int ndrives; int patched;
    uint32_t media_table, drive_table, drive_count, drive_objs[6];
    uint32_t media_api, drive_api;
    uint32_t stat_aborts;
    struct { uint32_t ctx; double frac; int16_t hist[SRC_TAPS][2]; } src[SRC_SLOTS]; uint32_t src_next;   /* sample-rate converters */
    uint32_t psw_level; int apbx_adc_busy; uint32_t apbx_adc_gen;
};

#define R(m, d, off)   ((m)->r[d][(off) >> 2])

/* machine services used by the devices */
uint64_t u5i_now(const u5m *m);
void u5i_note(u5m *m, const char *fmt, ...);
void u5i_schedule(u5m *m, uint64_t delay, int type, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
void u5i_raise_irq(u5m *m, int n);
int  u5i_take_irq(u5m *m);
int  u5i_pread(const u5m *m, uint32_t pa, void *buf, uint32_t n);
int  u5i_pwrite(u5m *m, uint32_t pa, const void *buf, uint32_t n);
uint32_t u5i_pread32(const u5m *m, uint32_t pa);
int  u5i_vread(u5m *m, uint32_t va, void *buf, uint32_t n);
int  u5i_vwrite(u5m *m, uint32_t va, const void *buf, uint32_t n);
void u5i_halt(u5m *m, const char *fmt, ...);

/* devices (u5dev.c) */
int  u5d_sct(int d, uint32_t reg);                    /* register has SET/CLR/TOG aliases */
int  u5d_read(u5m *m, int d, uint32_t off, uint32_t *v);          /* 0 = unmodelled: use the fallback */
int  u5d_write(u5m *m, int d, uint32_t off, uint32_t val, uint32_t raw, int kind);
void u5d_event(u5m *m, const u5ev *e);
void u5d_init(u5m *m);
void u5d_free(u5m *m);
int  u5d_tim_owns_tick(const u5m *m);
void u5d_button(u5m *m, int step);
void u5d_press_event(u5m *m, int step);
extern const uint32_t u5d_base[NDEV];

#endif
