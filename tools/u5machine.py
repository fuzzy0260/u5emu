"""
YP-U5 (STMP3770 / ARM926EJ-S) machine model - Phase 3.

Differences from u5emu.py (Phase 2 harness):
  * fast run loop: Unicorn runs natively in slices (emu_start count=N);
    per-instruction Python hooks only during early boot (MMU-off intercept),
    afterwards only address hooks on WFI / SCTLR-write instructions.
  * virtual time in instructions, event heap, WFI fast-forward.
  * peripheral models (i.MX23-compatible register layout, SET/CLR/TOG aliases):
      ICOLL (0x80000000)  interrupt collector: pending set, VECTOR = irq<<2
      APBH  (0x80004000)  DMA engine; channels 4-7 drive GPMI
      ECC8  (0x80008000)  Reed-Solomon engine (logical: no real parity)
      GPMI  (0x8000C000)  NAND controller -> NandChip
      LCDIF (0x80030000)  display interface (logged)
      TIMROT(0x80068000)  timers 0-3 as the firmware programs them -> IRQ 28-31
    Every other block keeps the old fallback (RAM + poll toggler).

usage:
  python -I u5machine.py <sec0.bin> run <insns>
"""
import sys, os, struct, heapq, collections, functools
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from unicorn import *
from unicorn.arm_const import *
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

RAM_LO = (0x0, 0x400000); DRAM = (0x40000000, 0x4000000); MMIO = (0x80000000, 0x100000)
HIVEC = (0xFFFF0000, 0x10000); RETTRAP = 0xF0000000; UNTIL = 0xF0000800; STACK0 = 0x3FF00

IRQ_GPMI_DMA, IRQ_ECC8, IRQ_TIMER0 = 13, 21, 28
IRQ_DAC_DMA = 5               # APBX ch1 (DAC); handler 0x22320 in the player
IRQ_LCDIF_DMA = 45
TICK_INSNS = 100_000          # OS tick period in virtual instructions (~1 ms @ 100 MIPS)
DMA_DELAY = 1500
SLICE = 200_000

md_t = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md_a = Cs(CS_ARCH_ARM, CS_MODE_ARM)
from capstone import CS_OP_MEM, CS_OP_REG
from capstone.arm import *
mdd_t = Cs(CS_ARCH_ARM, CS_MODE_THUMB); mdd_t.detail = True       # with operand detail
mdd_a = Cs(CS_ARCH_ARM, CS_MODE_ARM); mdd_a.detail = True
CS2UC = {getattr(__import__('capstone.arm', fromlist=['x']), f'ARM_REG_R{i}'): getattr(__import__('unicorn.arm_const', fromlist=['x']), f'UC_ARM_REG_R{i}') for i in range(13)}
CS2UC.update({ARM_REG_SP: UC_ARM_REG_SP, ARM_REG_LR: UC_ARM_REG_LR, ARM_REG_PC: UC_ARM_REG_PC})


LOG_FN = 0x84CC               # tss log print(mask, fmt, ...) - Thumb


VREAD = None                  # set by Machine: guest-virtual reader (MMU aware)

def read_cstr(uc, a, maxn=256):
    rd = VREAD or (lambda x, n: bytes(uc.mem_read(x, n)))
    b = b''
    while len(b) < maxn:                    # 64-byte steps: stop at an unmapped page
        try: c = rd(a + len(b), 64)
        except Exception:
            if not b: return f'<bad ptr 0x{a:X}>'
            break
        b += c
        if b'\0' in c: break
    return b.split(b'\0')[0].decode('latin1')


def c_format(uc, fmt, args):
    """Minimal printf: args is an iterator of 32-bit words."""
    import re
    out = []; i = 0
    for mt in re.finditer(r'%([-+ 0#]*)(\d*|\*)(?:\.(\d+))?(hh|h|ll|l)?([diuxXcspo%])', fmt):
        out.append(fmt[i:mt.start()]); i = mt.end()
        flags, width, prec, ln, conv = mt.groups()
        if conv == '%': out.append('%'); continue
        if width == '*': width = str(next(args))
        v = next(args)
        if ln == 'll': v |= next(args) << 32
        spec = '%' + flags + width + ('.' + prec if prec else '')
        if conv in 'di': out.append((spec + 'd') % (v - (1 << 32) if v >= 1 << 31 and ln != 'll' else v))
        elif conv in 'uxXo': out.append((spec + conv.replace('u', 'd')) % v)
        elif conv == 'c': out.append(chr(v & 0xFF))
        elif conv == 'p': out.append('0x%08X' % v)
        elif conv == 's': out.append((spec + 's') % read_cstr(uc, v))
    out.append(fmt[i:])
    return ''.join(out)


def is_sctlr_write(w): return (w & 0x0FFF0FFF) == 0x0E010F10   # mcr p15,0,Rt,c1,c0,0
def is_wfi(w):         return (w & 0x0FFF0FFF) == 0x0E070F90   # mcr p15,0,Rt,c7,c0,4
def is_tlb_op(w):      return (w & 0x0FFF0F10) == 0x0E080F10   # mcr p15,0,Rt,c8,cX,Y (TLB ops)


# --------------------------------------------------------------------------- NAND
class NandChip:
    """Large-page NAND chip. Storage is sparse: page -> bytearray(page+spare)."""
    def __init__(self, ident, page=4096, spare=128, ppb=128, blocks=4096):
        self.ident = bytes(ident); self.page = page; self.spare = spare
        self.ppb = ppb; self.blocks = blocks; self.full = page + spare
        self.store = {}
        self.cmd = None; self.addr = []; self.out = b''; self.optr = 0
        self.prog = None; self.prog_row = 0; self.col = 0
        self.log = []; self.stats = collections.Counter()

    def _get(self, row):
        p = self.store.get(row)
        return p if p is not None else b'\xFF' * self.full

    def _row(self, a):  # 2 column + 3 row cycles
        return a[2] | (a[3] << 8) | ((a[4] if len(a) > 4 else 0) << 16)

    def command(self, c):
        a = self.addr
        if c == 0xFF:                       # RESET
            self.cmd = None; self.out = b''; self.prog = None
            self.stats['RESET'] += 1
        elif c == 0x90:                     # READ ID (address byte follows)
            self.cmd = 0x90; self.addr = []
            self.out = self.ident + b'\x00' * 3; self.optr = 0
            self.stats['READID'] += 1
        elif c == 0x70:                     # READ STATUS: ready, not WP, pass
            self.out = b'\xE0'; self.optr = 0; self.cmd = 0x70
        elif c == 0x00:                     # READ setup
            self.cmd = 0x00; self.addr = []
        elif c == 0x30:                     # READ confirm
            if len(a) >= 4:
                row = self._row(a); col = a[0] | (a[1] << 8)
                self.out = bytes(self._get(row)); self.optr = col
                self.log.append(('READ', row, col)); self.stats['READ'] += 1
            self.cmd = 0x30
        elif c == 0x05:                     # random data out setup
            self.cmd = 0x05; self.addr = []
        elif c == 0xE0:                     # random data out confirm
            if len(a) >= 2: self.optr = a[0] | (a[1] << 8)
        elif c == 0x80:                     # PROGRAM setup
            self.cmd = 0x80; self.addr = []; self.prog = bytearray(b'\xFF' * self.full)
        elif c == 0x85:                     # random data in
            self.cmd = 0x85; self.addr = []
        elif c == 0x10:                     # PROGRAM confirm
            if self.prog is not None:
                old = self._get(self.prog_row)
                self.store[self.prog_row] = bytearray(x & y for x, y in zip(old, self.prog))
                self.log.append(('PROG', self.prog_row, 0)); self.stats['PROG'] += 1
            self.prog = None; self.cmd = None
        elif c == 0x60:                     # ERASE setup (3 row cycles)
            self.cmd = 0x60; self.addr = []
        elif c == 0xD0:                     # ERASE confirm
            if len(a) >= 2:
                row = a[0] | (a[1] << 8) | ((a[2] if len(a) > 2 else 0) << 16)
                blk = row // self.ppb
                for r in range(blk * self.ppb, (blk + 1) * self.ppb): self.store.pop(r, None)
                self.log.append(('ERASE', blk, 0)); self.stats['ERASE'] += 1
            self.cmd = None
        else:
            self.stats[f'CMD_{c:02X}'] += 1
            self.log.append(('CMD?', c, 0))
            self.cmd = c; self.out = b'\x00' * 16; self.optr = 0

    def address(self, b):
        self.addr.append(b)
        if self.cmd == 0x80 and len(self.addr) == 5:
            self.prog_row = self._row(self.addr); self.col = self.addr[0] | (self.addr[1] << 8)
        elif self.cmd == 0x85 and len(self.addr) == 2:
            self.col = self.addr[0] | (self.addr[1] << 8)

    def write_data(self, data):
        if self.prog is None: return
        for b in data:
            if self.col < self.full: self.prog[self.col] = b
            self.col += 1

    def read_data(self, n):
        o = self.out[self.optr:self.optr + n]; self.optr += n
        if len(o) < n: o += b'\xFF' * (n - len(o))
        return o

    # logical ECC access (payload + metadata), used by the ECC8 model
    def ecc_read(self):
        """Return (data, spare, erased) for the page opened by the last READ."""
        p = self.out if len(self.out) == self.full else self._get(0)
        return p[:self.page], p[self.page:], p == b'\xFF' * self.full


# --------------------------------------------------------------------------- devices
class Device:
    base = 0; name = '?'
    SCT = ()          # register offsets that have SET/CLR/TOG aliases
    def __init__(self, m):
        self.m = m; self.r = collections.defaultdict(int)
    def read(self, off): return self.r[off]
    def write(self, off, val, raw, kind): self.r[off] = val
    def soft_reset_rule(self, off, val):
        # CTRL0-style: SFTRST(31) set -> CLKGATE(30) set as well
        if off == 0 and (val >> 31) & 1: val |= 1 << 30
        return val


class ICOLL(Device):
    base = 0x80000000; name = 'ICOLL'
    def read(self, off):
        if off == 0x00:                       # HW_ICOLL_VECTOR
            irq = self.m.take_irq()
            self.m.last_irq = irq
            return (irq << 2) if irq is not None else 0
        return None                           # fallback
    def write(self, off, val, raw, kind):
        return None                           # fallback store (LEVELACK etc.)


INSNS_PER_SEC = 100_000_000   # virtual clock: 100 instructions per microsecond


class TIMROT(Device):
    """Timers/rotary decoder, i.MX23 (TIMROT v1) layout.

    ROTCTRL 0x00 (SCT): [31] SFTRST [30] CLKGATE [29] ROTARY_PRESENT [28:25] TIM3..0_PRESENT
    TIMCTRLn 0x20+n*0x20 (SCT): [15] IRQ [14] IRQ_EN [7] UPDATE [6] RELOAD
                                [5:4] PRESCALE (/1 /2 /4 /8) [3:0] SELECT (clock source)
    TIMCOUNTn 0x30+n*0x20: [15:0] FIXED_COUNT (write), [31:16] RUNNING_COUNT (read)
    Timer n raises IRQ 28+n. The firmware's timer driver checks the PRESENT bits before
    it programs anything; without them it gave up and the OS tick was never set up."""
    base = 0x80068000; name = 'TIMROT'
    SCT = (0x00, 0x20, 0x40, 0x60, 0x80)
    PRESENT = 0x3E000000                     # rotary + timers 0-3
    # SELECT -> input clock in Hz: A = 32 kHz, B = 8 kHz, C = 4 kHz, D = 1 kHz, F = always (24 MHz).
    # Checked against the firmware: its OS tick init (0x232FC) asks for 10 counts of
    # source B with prescale /8, i.e. 8 kHz / 8 = 1 kHz -> a 10 ms tick (button hold
    # 750 ms, auto-repeat 500 ms). Reading B as 1 kHz would give an 80 ms tick.
    CLOCK = {0xA: 32_000, 0xB: 8_000, 0xC: 4_000, 0xD: 1_000, 0xF: 24_000_000}
    def __init__(self, m):
        super().__init__(m)
        self.r[0] = 0xC0000000
        self.gen = [0] * 4                   # bumps cancel a timer's pending expiry
        self.due = [None] * 4                # virtual time of the next expiry
        self.step = [0] * 4                  # instructions per timer clock
        self.programmed = [None] * 4         # last (select, prescale, reload, count) logged
    def owns_tick(self):
        """True once the firmware runs timer 0 itself (the machine's stand-in tick stops)."""
        return self.due[0] is not None
    def read(self, off):
        if off == 0x00: return self.r[0] | self.PRESENT
        n, reg = divmod(off - 0x20, 0x20)
        if 0 <= n < 4 and reg == 0x10:                       # TIMCOUNTn
            run = 0
            if self.due[n] is not None and self.step[n]:
                run = min(0xFFFF, max(0, (self.due[n] - self.m.t) // self.step[n]))
            return (run << 16) | (self.r[off] & 0xFFFF)
        return self.r[off]
    def write(self, off, val, raw, kind):
        if off == 0x00:
            self.r[0] = self.soft_reset_rule(0, val) & ~self.PRESENT; return True
        n, reg = divmod(off - 0x20, 0x20)
        if not 0 <= n < 4:
            self.r[off] = val; return True
        if reg == 0x00:                                      # TIMCTRLn
            old = self.r[off]; self.r[off] = val
            if (old ^ val) & 0x7F: self._arm(n)              # source / prescale / reload changed
        elif reg == 0x10:                                    # TIMCOUNTn
            self.r[off] = val & 0xFFFF
            if self.r[off - 0x10] & 0x80 or self.due[n] is None: self._arm(n)
        else:
            self.r[off] = val
        return True
    def _arm(self, n):
        ctrl = self.r[0x20 + n * 0x20]; count = self.r[0x30 + n * 0x20] & 0xFFFF
        sel, pre, reload = ctrl & 0xF, (ctrl >> 4) & 3, (ctrl >> 6) & 1
        self.gen[n] += 1; self.due[n] = None
        hz = self.CLOCK.get(sel)
        if hz is None or count == 0: return                 # stopped / unsupported source
        self.step[n] = max(1, (INSNS_PER_SEC << pre) // hz)
        cfg = (sel, pre, reload, count)
        if cfg != self.programmed[n]:
            self.programmed[n] = cfg
            per = (count + reload) * self.step[n]
            print(f"[timrot] timer{n}: select=0x{sel:X} prescale=/{1 << pre} reload={reload} "
                  f"count={count} -> {per * 1000 / INSNS_PER_SEC:.3f} ms")
        self._schedule(n)
    def _schedule(self, n):
        reload = (self.r[0x20 + n * 0x20] >> 6) & 1
        count = self.r[0x30 + n * 0x20] & 0xFFFF
        delay = (count + reload) * self.step[n]
        self.due[n] = self.m.t + delay
        self.m.schedule(delay, functools.partial(self._expire, n, self.gen[n]))
    def _expire(self, n, gen):
        if gen != self.gen[n]: return                        # reprogrammed meanwhile
        ctrl = 0x20 + n * 0x20
        self.r[ctrl] |= 0x8000                               # IRQ status
        if self.r[ctrl] & 0x4000: self.m.raise_irq(IRQ_TIMER0 + n)
        if self.r[ctrl] & 0x40 and self.r[ctrl + 0x10] & 0xFFFF: self._schedule(n)
        else: self.due[n] = None


class APBH(Device):
    base = 0x80004000; name = 'APBH'
    SCT = (0x00, 0x10, 0x20)
    def __init__(self, m):
        super().__init__(m); self.phore = [0] * 8; self.busy = [False] * 8
    def ch(self, off):
        if off < 0x40: return None, None
        n, r = divmod(off - 0x40, 0x70)
        return (n, r) if n < 8 else (None, None)
    def read(self, off):
        n, r = self.ch(off)
        if n is not None and r == 0x40: return self.phore[n] << 16
        return self.r[off]
    def write(self, off, val, raw, kind):
        n, r = self.ch(off)
        if n is not None and r == 0x40:       # SEMA: increment
            self.phore[n] += raw & 0xFF
            if not self.busy[n]: self.run_chain(n)
            return
        if off == 0x00:                       # CTRL0[23:16] RESET_CHANNEL self-clears
            rst = (val >> 16) & 0xFF
            for c in range(8):
                if (rst >> c) & 1: self.phore[c] = 0
            val &= ~(0xFF << 16)
        self.r[off] = self.soft_reset_rule(off, val)

    def run_chain(self, n):
        m = self.m; uc = m.uc
        cur = self.r[0x40 + n * 0x70 + 0x10]       # NXTCMDAR
        self.busy[n] = True; irq = False; steps = 0
        gpmi = m.gpmi
        lcd = m.devs[LCDIF.base] if n == 0 else None    # ch0 = LCDIF, ch4-7 = GPMI
        while cur and self.phore[n] > 0 and steps < 256:
            steps += 1
            nxt, cmd, buf = struct.unpack('<III', bytes(uc.mem_read(cur, 12)))
            nw = (cmd >> 12) & 0xF
            pio = struct.unpack(f'<{nw}I', bytes(uc.mem_read(cur + 12, 4 * nw))) if nw else ()
            kind = cmd & 3; xfer = cmd >> 16
            self.r[0x40 + n * 0x70] = cur        # CURCMDAR
            m.dma_log.append((n, cur, cmd, buf, pio))
            if lcd is not None:
                for i, p in enumerate(pio): lcd.pio(i, p)
                if kind == 2 and xfer: lcd.data_out(bytes(uc.mem_read(buf, xfer)))
                if (cmd >> 6) & 1: self.phore[n] = max(0, self.phore[n] - 1)
                if (cmd >> 3) & 1: irq = True
                if not (cmd >> 2) & 1: break
                cur = nxt; continue
            for i, p in enumerate(pio): gpmi.pio(i, p)
            if kind == 2:   # DMA_READ: memory -> device
                gpmi.xfer_out(bytes(uc.mem_read(buf, xfer)) if xfer else b'')
            elif kind == 1: # DMA_WRITE: device -> memory
                data = gpmi.xfer_in(xfer)
                if xfer: uc.mem_write(buf, data)
            elif kind == 0:
                if nw: gpmi.pio_run()
            elif kind == 3: # SENSE: always ready -> fall through
                pass
            if (cmd >> 6) & 1: self.phore[n] = max(0, self.phore[n] - 1)
            if (cmd >> 3) & 1: irq = True
            if not (cmd >> 2) & 1: break
            cur = nxt
        self.r[0x40 + n * 0x70 + 0x10] = cur
        self.busy[n] = False
        if irq:
            m.schedule(DMA_DELAY, functools.partial(self._done, n))

    def _done(self, n):
        self.r[0x10] |= 1 << n
        if (self.r[0x10] >> (8 + n)) & 1:
            self.m.raise_irq(IRQ_GPMI_DMA if n >= 4 else (IRQ_LCDIF_DMA if n == 0 else 0))


class APBX(Device):
    """APBX DMA, same register layout as APBH: CTRL1 bit n = channel n command complete,
    bit 8+n = its IRQ enable; channel n registers at 0x40 + n*0x70 (CURCMDAR, NXTCMDAR,
    CMD, BAR, SEMA). Only channel 1 (DAC) moves data: it streams its descriptor ring into
    AUDIOOUT at the DAC sample rate, keeps BAR on the buffer being played (the player's
    IRQ 5 handler measures its position from it) and raises IRQ 5 after each buffer."""
    base = 0x80024000; name = 'APBX'
    SCT = (0x00, 0x10, 0x20)
    DAC = 1
    def __init__(self, m):
        super().__init__(m); self.phore = [0] * 8; self.dac_busy = False; self.dac_gen = 0
    def ch(self, off):
        if off < 0x40: return None, None
        n, r = divmod(off - 0x40, 0x70)
        return (n, r) if n < 8 else (None, None)
    def reg(self, n, r): return 0x40 + n * 0x70 + r
    def read(self, off):
        n, r = self.ch(off)
        if n is not None and r == 0x40: return (self.phore[n] & 0xFF) << 16
        return self.r[off]
    def write(self, off, val, raw, kind):
        n, r = self.ch(off)
        if n is not None and r == 0x40:                      # SEMA: increment
            self.phore[n] = (self.phore[n] + (raw & 0xFF)) & 0xFF
            if n == self.DAC and not self.dac_busy: self._dac_begin(self.r[self.reg(n, 0x10)])
            return True
        if off == 0x00:                                      # CTRL0[23:16] RESET_CHANNEL
            rst = (val >> 16) & 0xFF
            for c in range(8):
                if (rst >> c) & 1:
                    self.phore[c] = 0
                    if c == self.DAC: self.dac_gen += 1; self.dac_busy = False
            val &= ~(0xFF << 16)
        self.r[off] = self.soft_reset_rule(off, val)
        return True
    def _dac_begin(self, cur):
        if not cur or self.phore[self.DAC] == 0:
            self.dac_busy = False; return
        self.dac_busy = True
        audio = self.m.devs[AUDIOOUT.base]
        if not audio.running():                              # DAC stopped: FIFO full, wait
            self.m.schedule(INSNS_PER_SEC // 1000, functools.partial(self._dac_wait, cur, self.dac_gen))
            return
        nxt, cmd, buf = struct.unpack('<III', bytes(self.m.uc.mem_read(cur, 12)))
        n = self.DAC
        self.r[self.reg(n, 0x00)] = cur; self.r[self.reg(n, 0x10)] = nxt
        self.r[self.reg(n, 0x20)] = cmd; self.r[self.reg(n, 0x30)] = buf
        xfer = cmd >> 16
        data = bytes(self.m.uc.mem_read(buf, xfer)) if (cmd & 3) == 2 and xfer else b''
        delay = audio.play(data)
        self.m.schedule(max(1, delay), functools.partial(self._dac_end, cur, cmd, nxt, self.dac_gen))
    def _dac_wait(self, cur, gen):
        if gen == self.dac_gen: self._dac_begin(cur)
    def _dac_end(self, cur, cmd, nxt, gen):
        if gen != self.dac_gen: return
        n = self.DAC
        if cmd & 0x40: self.phore[n] = max(0, self.phore[n] - 1)     # SEMAPHORE
        if cmd & 0x08:                                                 # IRQONCMPLT
            self.r[0x10] |= 1 << n
            if (self.r[0x10] >> (8 + n)) & 1: self.m.raise_irq(IRQ_DAC_DMA)
        if cmd & 0x04: self._dac_begin(nxt)                            # CHAIN
        else: self.dac_busy = False


class AUDIOOUT(Device):
    """DAC. Register reads keep the old RAM fallback (the init code reads back what it
    wrote); writes are tracked here with SET/CLR/TOG applied, for RUN, WORD_LENGTH and
    the sample rate. CTRL 0x00: [0] RUN, [6] WORD_LENGTH (1 = 16-bit samples).
    DACSRR 0x20: [30:28] BASEMULT [26:24] SRC_HOLD [20:16] SRC_INT [12:0] SRC_FRAC,
    Fs = 6 MHz * BASEMULT / (8 * (HOLD+1) * (INT + FRAC/8196)); the firmware's 0x10110037
    gives 44100 Hz. Played PCM (16-bit stereo) is appended to m.pcm."""
    base = 0x80048000; name = 'AUDIOOUT'
    SCT = tuple(range(0x00, 0x110, 0x10))
    def read(self, off): return None
    def write(self, off, val, raw, kind):
        self.r[off] = self.soft_reset_rule(off, val)
    def running(self): return bool(self.r[0x00] & 1)
    def rate(self):
        v = self.r[0x20]
        mult, hold, si, fr = (v >> 28) & 7, (v >> 24) & 7, (v >> 16) & 0x1F, v & 0x1FFF
        if not mult or not (si or fr): return 44100
        return 6_000_000 * mult / (8 * (hold + 1) * (si + fr / 8196))
    # ROM sample-rate converter (exports #33/#34) is not emulated, so the firmware falls back to
    # copying the decoder output unconverted (e.g. 48 kHz) into the DAC ring. Played at the DAC's
    # 44.1 kHz that sounds ~8% slow and low. Bypass: run the DAC at the stream's own rate, read from
    # the player's stream descriptor (1.57 firmware: rate word at 0x356FC, channels at 0x35700).
    STREAM_RATE_ADDR = 0x356FC
    def stream_rate(self):
        dac = self.rate()
        if os.environ.get('U5_SRC_BYPASS', '1') == '0' or self.m.rom.calls.get(34, 0) == 0:
            return dac
        try:
            rate, ch = struct.unpack('<II', bytes(self.m.vread(self.STREAM_RATE_ADDR, 8)))
        except Exception:
            return dac
        return rate if ch == 2 and 8000 <= rate <= 96000 else dac
    def play(self, data):
        """Take one DMA buffer; return how long the DAC needs for it, in instructions."""
        if self.r[0x00] & 0x40:                         # 16-bit: L/R halfwords
            frames = len(data) // 4; pcm = data[:frames * 4]
        else:                                           # 32-bit words, sample in [31:16]
            frames = len(data) // 8
            pcm = b''.join(data[i + 2:i + 4] for i in range(0, frames * 8, 4))
        if getattr(self.m, 'pcm', None) is not None: self.m.pcm += pcm
        rate = self.stream_rate()
        self.m.pcm_rate = round(rate)
        return int(frames * INSNS_PER_SEC / rate)


class ECC8(Device):
    base = 0x80008000; name = 'ECC8'
    SCT = (0x00,)
    def write(self, off, val, raw, kind):
        self.r[off] = self.soft_reset_rule(off, val)
    def complete(self, erased):
        if erased:
            self.r[0x10] = (0xF << 8) | (1 << 4)      # STATUS_AUX=0xF, ALLONES
            self.r[0x20] = 0xFFFFFFFF                 # all payload blocks all-ones
        else:
            self.r[0x10] = 0; self.r[0x20] = 0
        self.m.schedule(DMA_DELAY, self._done)
    def _done(self):
        self.r[0x00] |= 1
        if (self.r[0x00] >> 8) & 1: self.m.raise_irq(IRQ_ECC8)


class GPMI(Device):
    base = 0x8000C000; name = 'GPMI'
    SCT = (0x00, 0x20, 0x60)
    PIO_REGS = (0x00, 0x10, 0x20, 0x30, 0x40, 0x50)   # CTRL0 COMPARE ECCCTRL ECCCOUNT PAYLOAD AUX
    def __init__(self, m, nand):
        super().__init__(m); self.nand = nand; self.first = True
    def read(self, off):
        if off == 0xB0: return 0x80000020          # STAT: PRESENT | FIFO_EMPTY
        if off == 0xC0: return 0xF0000000          # DEBUG: READY0..3
        if off == 0x00: return self.r[0] & ~(1 << 29)   # RUN always finished
        if off == 0xA0: return int.from_bytes(self.nand.read_data(4), 'little')
        return self.r[off]
    def write(self, off, val, raw, kind):
        if off == 0xA0:                             # DATA register (PIO mode)
            mode = (self.r[0] >> 24) & 3
            if mode == 0: self._send(raw.to_bytes(4, 'little')[:1])
            return
        self.r[off] = self.soft_reset_rule(off, val)
        if off == 0x00 and kind == 'W' and (val >> 29) & 1 and ((val >> 24) & 3) == 3:
            pass                                    # WAIT_FOR_READY: instantly ready
    # --- DMA side
    def pio(self, i, v):
        if i < len(self.PIO_REGS): self.r[self.PIO_REGS[i]] = v
    def _send(self, data):
        c0 = self.r[0]; sel = (c0 >> 17) & 7; incr = (c0 >> 16) & 1
        for i, b in enumerate(data):
            s = sel
            if incr and sel == 1 and i > 0: s = 2      # CLE then ALE
            if s == 1: self.nand.command(b)
            elif s == 2: self.nand.address(b)
            else: self.nand.write_data(bytes([b]))
    def xfer_out(self, data):
        mode = (self.r[0] >> 24) & 3
        ecc = (self.r[0x20] >> 12) & 1
        if mode == 0 and ecc and ((self.r[0] >> 17) & 7) == 0:
            self.nand.write_data(data)                 # ECC encode: logical data
        else:
            self._send(data)
    def xfer_in(self, n):
        return self.nand.read_data(n)
    def pio_run(self):
        c0 = self.r[0]; mode = (c0 >> 24) & 3; ecc_on = (self.r[0x20] >> 12) & 1
        if mode == 1 and ecc_on:                       # ECC read -> ECC8 writes buffers
            mask = self.r[0x20] & 0x1FF
            data, spare, erased = self.nand.ecc_read()
            nblk = bin(mask & 0xFF).count('1')
            if nblk and self.r[0x40]:
                self.m.uc.mem_write(self.r[0x40], bytes(data[:nblk * 512]))
            if (mask >> 8) & 1 and self.r[0x50]:
                self.m.uc.mem_write(self.r[0x50], bytes(spare[:self.m.aux_size]))
            self.m.nand_ecc_reads += 1
            self.m.ecc8.complete(erased)
        elif mode == 0 and ecc_on:                     # ECC encode write (payload/aux via DMA)
            mask = self.r[0x20] & 0x1FF
            if self.r[0x40]:
                nblk = bin(mask & 0xFF).count('1')
                self.nand.write_data(bytes(self.m.uc.mem_read(self.r[0x40], nblk * 512)))
            if (mask >> 8) & 1 and self.r[0x50]:
                self.nand.col = self.nand.page
                self.nand.write_data(bytes(self.m.uc.mem_read(self.r[0x50], self.m.aux_size)))
            self.m.ecc8.complete(False)


class POWER(Device):
    """Power block as plain read-back registers (the firmware ramps DC-DC voltages
    and reads its own settings back). 0xB0 is a status word read by the battery
    check: report 0 = no low-battery / brownout flags."""
    base = 0x80044000; name = 'POWER'
    SCT = (0x00, 0x10, 0x20, 0x30)
    BATT_MV = 4000                      # a healthy, fully charged Li-ion cell
    STS = 1 << 9                        # status: DC_OK (DC-DC converter settled), no brownouts
    def read(self, off):
        if off == 0xB0: return self.STS
        if off == 0xD0:                 # BATTMONITOR: BATT_VAL [25:16] in 8 mV steps
            return (self.r[off] & ~(0x3FF << 16)) | ((self.BATT_MV // 8) << 16)
        return self.r[off]
    def write(self, off, val, raw, kind):
        self.r[off] = val


class DCP(Device):
    """Data co-processor (AES-128 / SHA-1 / memcopy) - i.MX23 layout.
    Work packet: {next, ctrl0, ctrl1, src, dst, size, payload, status}.
    Completion sets STAT[ch], packet status bit0, raises IRQ 54."""
    base = 0x80028000; name = 'DCP'
    SCT = (0x00, 0x10, 0x20, 0x50)
    IRQ = 54
    def __init__(self, m):
        super().__init__(m)
        self.keys = [bytearray(16) for _ in range(4)]; self.kidx = 0; self.kword = 0
        self.hash = [None] * 4; self.log = []
    def read(self, off):
        if off == 0x10: return self.r[0x10] | (0xF << 16)     # all channels ready
        if off == 0x30: return 0x00000004                      # CAPABILITY0: 4 key slots
        if off == 0x40: return 0x00010001                      # CAPABILITY1: SHA1 + AES128
        return self.r[off]
    def write(self, off, val, raw, kind):
        if off == 0x60: self.kidx = (val >> 4) & 3; self.kword = val & 3; self.r[off] = val; return
        if off == 0x70:                                         # KEYDATA, auto-increment
            self.keys[self.kidx][self.kword * 4:self.kword * 4 + 4] = (raw & 0xFFFFFFFF).to_bytes(4, 'little')
            self.kword = (self.kword + 1) & 3; return
        if off >= 0x100 and off < 0x200:
            ch, reg = (off - 0x100) // 0x40, (off - 0x100) % 0x40
            if reg == 0x10:                                     # CHnSEMA: kick
                self.r[off] = (self.r[off] + (raw & 0xFF)) & 0xFF
                self.run(ch); return
        self.r[off] = self.soft_reset_rule(off, val) if off == 0 else val

    def run(self, ch):
        uc = self.m.uc
        addr = self.r[0x100 + ch * 0x40]
        rd = lambda a, n: bytes(uc.mem_read(a, n))
        irq = False
        for _ in range(4096):
            nxt, c0, c1, src, dst, size, pay, _st = struct.unpack('<8I', rd(addr, 32))
            self.log.append((self.m.t, ch, addr, c0, c1, src, dst, size, pay))
            data = rd(src, size) if size and (c0 & 0x70) else b''
            if c0 & (1 << 20): data = b''.join(data[i:i + 4][::-1] for i in range(0, len(data), 4))
            ppos = pay
            out = None
            if c0 & (1 << 5):                                   # cipher
                if c0 & (1 << 11): key = rd(ppos, 16); ppos += 16
                elif c0 & (1 << 10): key = bytes(16)            # OTP key: assumed zero (zero-key SB)
                else: key = bytes(self.keys[(c1 >> 8) & 3])
                from Crypto.Cipher import AES
                mode = (c1 >> 4) & 0xF
                if mode == 1:
                    if c0 & (1 << 9): self.iv = rd(ppos, 16); ppos += 16
                    ciph = AES.new(key, AES.MODE_CBC, getattr(self, 'iv', bytes(16)))
                else:
                    ciph = AES.new(key, AES.MODE_ECB)
                n16 = len(data) // 16 * 16
                out = (ciph.encrypt if c0 & (1 << 8) else ciph.decrypt)(data[:n16]) + data[n16:]
                if mode == 1 and n16:
                    self.iv = (out if c0 & (1 << 8) else data)[n16 - 16:n16]
            if c0 & (1 << 6):                                   # hash (SHA-1 / CRC32)
                import hashlib
                if c0 & (1 << 12) or self.hash[ch] is None: self.hash[ch] = hashlib.sha1()
                self.hash[ch].update(out if (out is not None and not (c0 & (1 << 8)) and False) else data)
                if c0 & (1 << 13):
                    dig = self.hash[ch].digest()[::-1]           # DCP emits SHA-1 byte-reversed
                    if c0 & (1 << 14):
                        if rd(ppos, 20) != dig: _st = 0x08      # HASH_MISMATCH
                    else:
                        uc.mem_write(ppos, dig)
                    self.hash[ch] = None
            if c0 & (1 << 4) and out is None: out = data          # memcopy
            if c0 & (1 << 16):                                    # constant fill
                out = struct.pack('<I', src) * (size // 4)
            if out is not None and dst:
                if c0 & (1 << 22): out = b''.join(out[i:i + 4][::-1] for i in range(0, len(out), 4))
                uc.mem_write(dst, out)
            st = 1 | (c0 & 0xFF000000)
            uc.mem_write(addr + 28, struct.pack('<I', st))
            if c0 & 1: irq = True
            if c0 & 2:
                so = 0x110 + ch * 0x40; self.r[so] = max(0, self.r[so] - 1)
            if not (c0 & 4) or not nxt:
                break
            addr = nxt if not (c0 & 8) else addr + 32
        self.r[0x100 + ch * 0x40] = addr
        if irq:
            self.m.schedule(2000, functools.partial(self._done, ch))
    def _done(self, ch):
        self.r[0x10] |= 1 << ch; self.m.raise_irq(self.IRQ)


class I2C(Device):
    """I2C master (i.MX23 layout). STAT[31] = PRESENT. A started transfer
    (CTRL0.RUN, bit 29) completes at once; with no device model behind it the
    slave does not acknowledge (CTRL1.NO_SLAVE_ACK_IRQ, bit 5) + DATA_ENGINE_CMPLT (6)."""
    base = 0x80058000; name = 'I2C'
    SCT = (0x00, 0x40)
    def __init__(self, m):
        super().__init__(m); self.xfers = []
    def read(self, off):
        if off == 0x50: return (1 << 31) | (self.r[0x50] & 0xFF)
        return self.r[off]
    def write(self, off, val, raw, kind):
        val = self.soft_reset_rule(off, val)
        if off == 0x00 and (val >> 29) & 1 and not (val >> 30) & 3:
            self.xfers.append((self.m.t, val & 0xFFFF, self.r[0x60]))
            val &= ~(1 << 29)
            self.r[0x40] |= (1 << 5) | (1 << 6)
        self.r[off] = val


class CLKCTRL(Device):
    """Clock control as read-back registers; divider/PLL busy flags always clear
    (bit 7 of 0xD0 was checked as 'busy' by the player's clock init; bits 28/29 are
    the i.MX23-style BUSY_* flags)."""
    base = 0x80040000; name = 'CLKCTRL'
    SCT = (0x00, 0x20, 0x30, 0xD0, 0xE0, 0xF0, 0x100, 0x110)
    def read(self, off):
        v = self.r[off] & ~((1 << 28) | (1 << 29))
        if off == 0xD0: v &= ~(1 << 7)
        if off == 0x00: v |= 1 << 31            # PLL locked/powered
        return v
    def write(self, off, val, raw, kind):
        self.r[off] = val


PLAIN_RAM_BLOCKS = {0x800C0000}      # player's L1 page table lives here: plain memory


class PWM(Device):
    """PWM block: CTRL reports all 5 channels present ([29:25]); soft reset is instant.
    Channel ACTIVE/PERIOD registers are plain storage (backlight level lives here)."""
    base = 0x80064000; name = 'PWM'
    SCT = (0x00,)
    def read(self, off):
        if off == 0x00: return (self.r[0] & ~(1 << 31) & ~(0x1F << 25)) | (0x1F << 25)
        return self.r[off]
    def write(self, off, val, raw, kind):
        self.r[off] = val


class DIGCTL(Device):
    """Only HW_DIGCTL_MICROSECONDS (0xC0) is modelled: 1 virtual insn = 10 ns."""
    base = 0x8001C000; name = 'DIGCTL'
    SCT = (0x00, 0xC0)
    us = 0
    # HW_DIGCTL_CHIPID: product code 0x3770 in the top half. The player checks for a
    # 37xx part (pvmi 0xEA898) and, if it is not one, adds a 65535-loop delay after
    # every wake from WFI (scheduler at 0x1EE28) - with CHIPID reading 0 that delay
    # ate nearly all CPU time and stretched the boot to 14 s.
    CHIPID = int(os.environ.get('U5_CHIPID', '0x37700000'), 16)
    def read(self, off):
        if off == 0xC0:
            # virtual time only advances between slices, so also tick on every read:
            # busy-wait delays then finish inside a slice.
            self.us = max(self.us + 1, self.m.t // 100)
            return self.us & 0xFFFFFFFF
        if off == 0x310: return self.CHIPID
        return self.r[off] if off in self.r else None
    def write(self, off, val, raw, kind):
        self.r[off] = val


class RTC(Device):
    """i.MX23-style RTC: STAT (all present, no stale regs), ms/seconds counters,
    persistent registers 0..5 (0x60..0xB0) as plain storage."""
    base = 0x8005C000; name = 'RTC'
    SCT = (0x00, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0)
    def __init__(self, m):
        super().__init__(m)
        import time as _t
        self.sec0 = int(_t.time()) - 946684800          # seconds since 2000-01-01 (guess)
    def read(self, off):
        if off == 0x10: return 0xF8000000              # RTC/ALARM/WATCHDOG/XTAL present
        if off == 0x20: return (self.m.t // 100_000) & 0xFFFFFFFF          # milliseconds
        if off == 0x30: return (self.r.get(0x30, self.sec0) + self.m.t // 100_000_000) & 0xFFFFFFFF
        return self.r[off]
    def write(self, off, val, raw, kind):
        if off == 0x30: self.r[0x30] = val - self.m.t // 100_000_000; return
        if off != 0x10: self.r[off] = self.soft_reset_rule(off, val)
        if 0x60 <= off <= 0xB0: self.m.persist_log.append((self.m.t, off, kind, raw, val))


IRQ_LRADC_BTN = 43


class LRADC(Device):
    """Low-resolution ADC. The YP-U5 reads its button ladder here.

    STATUS[23:16] = channel present bits (the firmware refuses to set up a channel
    whose bit is clear). Virtual channel 6 is the reference; the button driver
    (ISR 0x1DDCC, IRQ 43) computes ch*4096/ch6 for every ladder channel and looks
    the ratio up in a threshold table. `self.ch` holds what each channel reads.
    While ch6's interrupt is enabled and its delay channel has been kicked, a
    conversion-complete IRQ 43 is raised every `period` instructions."""
    base = 0x80050000; name = 'LRADC'
    SCT = tuple(range(0x00, 0x150, 0x10))
    REF = 6
    def __init__(self, m):
        super().__init__(m)
        self.ch = {n: 0xFFF for n in range(8)}       # nothing pressed: full scale
        self.period = 1_000_000                        # 10 ms of virtual time
        self.running = False
    def read(self, off):
        if off == 0x40: return (self.r[0x40] & 0xFFFF) | 0x00FF0000
        if 0x50 <= off <= 0xC0:
            n = (off - 0x50) >> 4
            return (self.r[off] & ~0x3FFFF) | (self.ch[n] & 0x3FFFF)
        if 0xD0 <= off <= 0x100: return self.r[off] & ~(1 << 20)      # KICK self-clears
        return self.r[off]
    def write(self, off, val, raw, kind):
        self.r[off] = self.soft_reset_rule(off, val)
        if off == 0x00 and val & 0xFF:                 # SCHEDULE: convert at once
            self.r[0x10] |= val & 0xFF; self.r[0x00] &= ~0xFF
        if 0xD0 <= off <= 0x100 and val & (1 << 20) and not self.running:
            self.running = True; self.m.schedule(self.period, self._convert)
    # ratio window per ladder step (ch0*4096/ch6 vs. thresholds 155,653,...,3799)
    LADDER = (70, 400, 980, 1640, 2330, 3000, 3560)
    def press(self, step, at, hold=20_000_000):
        """Hold ladder step `step` (0..6) from virtual time `at` for `hold` insns."""
        def down(): self.ch[0] = self.LADDER[step] * self.ch[self.REF] // 4096
        def up(): self.ch[0] = 0xFFF
        self.m.schedule(max(0, at - self.m.t), down)
        self.m.schedule(max(0, at + hold - self.m.t), up)
    def _convert(self):
        if self.r[0x10] & (1 << (16 + self.REF)):                     # ch6 IRQ enabled
            self.r[0x10] |= 1 << self.REF
            self.m.raise_irq(IRQ_LRADC_BTN)
        self.m.schedule(self.period, self._convert)


class DUART(Device):
    """PL011 debug UART: capture transmitted characters."""
    base = 0x80070000; name = 'DUART'
    def read(self, off):
        if off == 0x18: return 0x90            # FR: TXFE | RXFE
        return self.r[off]
    def write(self, off, val, raw, kind):
        if off == 0x00:
            self.m.uart.append(raw & 0xFF)
        else:
            self.r[off] = val


class LCDIF(Device):
    """LCD interface in 8080 'system' mode, STMP37xx layout (from the firmware's
    own use): CTRL 0x00 (SCT) [15:0] COUNT, [16] RUN, [18] DATA_SELECT (0 = command
    byte, 1 = data byte), [30] CLKGATE, [31] SFTRST; TIMING 0x20; DATA 0xB0.
    Bytes go out either by CPU writes to DATA or by APBH ch0 DMA (pio -> CTRL).
    Every byte is handed to the panel model with its D/C flag."""
    base = 0x80030000; name = 'LCDIF'
    SCT = (0x00, 0x10)
    def __init__(self, m):
        super().__init__(m); self.panel = None; self.nbytes = 0
    def read(self, off):
        return self.r[off]
    def _send(self, data):
        dc = (self.r[0] >> 18) & 1
        self.nbytes += len(data)
        if self.panel: self.panel.feed(dc, data)
        cnt = self.r[0] & 0xFFFF
        cnt = max(0, cnt - len(data)) if cnt else 0
        self.r[0] = (self.r[0] & ~0xFFFF) | cnt
        if cnt == 0: self.r[0] &= ~(1 << 16)               # RUN clears when done
    def write(self, off, val, raw, kind):
        self.m.lcd_log.append((off, kind, raw))
        val = self.soft_reset_rule(off, val)
        self.r[off] = val
        if off == 0xB0 and (self.r[0] >> 16) & 1:
            w = (self.r[0] >> 8) & 3                          # word length: assume bytes
            self._send(bytes([raw & 0xFF]))
    def pio(self, i, p):
        if i == 0: self.r[0] = p
    def data_out(self, data):
        self._send(data)


# --------------------------------------------------------------------------- machine
class Machine:
    def __init__(self, sec0, nand_id=(0xEC, 0xD5, 0x14, 0xB6, 0x74), keep_mmu_off=True):
        self.data = open(sec0, 'rb').read()
        self.keep_mmu_off = keep_mmu_off
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        try: uc.ctl_set_cpu_model(UC_CPU_ARM_926)
        except Exception as e: print("[!] cpu:", e)
        for b, s in (RAM_LO, DRAM, MMIO, HIVEC): uc.mem_map(b, s)
        uc.mem_map(RETTRAP & 0xFFFFF000, 0x1000)
        self.t = 0; self.events = []; self.seq = 0
        self.pending = set(); self.last_irq = None; self.irq_count = collections.Counter()
        self.halt = None; self.wfi_hit = False; self.tick_on = False; self.idle_insns = 0
        self.poll = collections.Counter(); self.block = collections.Counter()
        self.dma_log = []; self.lcd_log = []; self.nand_ecc_reads = 0; self.aux_size = 19
        self.wfi_addrs = set(); self.sctlr_addrs = set(); self.tlb_addrs = set()
        self.nand = NandChip(nand_id)
        self.gpmi = GPMI(self, self.nand); self.ecc8 = ECC8(self)
        self.devs = {d.base: d for d in (ICOLL(self), APBH(self), self.ecc8, self.gpmi,
                                         LCDIF(self), TIMROT(self), DUART(self), RTC(self),
                                         DIGCTL(self), POWER(self), PWM(self), DCP(self),
                                         CLKCTRL(self), I2C(self), LRADC(self),
                                         APBX(self), AUDIOOUT(self))}
        self.pcm = bytearray(); self.pcm_rate = 44100    # DAC output (not saved in snapshots)
        self.uart = bytearray(); self.persist_log = []
        # fixed values for otherwise-unmodelled registers (fallback path)
        self.fixed = {0x800440B0: 0x00000000,           # POWER status: no low-battery flags
                      # OCOTP fuse shadows. The MP3 decoder reads SWCAP bit 4 at every
                      # track start (play 0x1D98A); when set it adds a second buffer into
                      # every output frame (pvmi 0x10D450 loop) = saturated noise. Left on
                      # the polling fallback it alternated 0/~0 per track start.
                      0x8002C100: 0x00000000,           # HW_OCOTP_SWCAP
                      0x8002C110: 0x00000000}           # HW_OCOTP_CUSTCAP (bit 12 read at play 0x1D994)
        uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, self._mmio,
                    begin=MMIO[0], end=MMIO[0] + MMIO[1] - 1)
        uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED |
                    UC_HOOK_MEM_FETCH_UNMAPPED, self._unmapped)
        self.h_slow = uc.hook_add(UC_HOOK_CODE, self._slow_code)
        # with an INTR hook present Unicorn delivers CPU exceptions (aborts, SWI...)
        # to the guest's vectors instead of stopping: needed for demand paging
        self.exc = collections.Counter(); self.abort = None; self.abort_log = []
        global VREAD; VREAD = self.vread
        self.tlb_flushes = 0
        uc.hook_add(UC_HOOK_INTR, self._intr)
        self.log = []; self.echo_log = True
        self.log_fn = self._find_log_fn()
        uc.hook_add(UC_HOOK_CODE, self._logprint, begin=self.log_fn, end=self.log_fn)

    def _find_log_fn(self):
        """The debug print moves between versions (1.10: 0x84CC, 1.57: 0x8D24);
        find it by its prologue inside the LOAD payloads."""
        sig = bytes.fromhex('0cb4f0b5041c0e1cc020fff7')
        pos = 0; d = self.data
        while pos + 16 <= len(d):
            op = d[pos + 1]; a, l, _ = struct.unpack_from('<III', d, pos + 4)
            if op == 2:
                k = d.find(sig, pos + 16, pos + 16 + l)
                if k >= 0: return a + (k - pos - 16)
                pos += 16 + ((l + 15) & ~15)
            elif op == 4: break
            else: pos += 16
        return LOG_FN

    def _logprint(self, uc, addr, size, ud):
        r = lambda n: uc.reg_read(n)
        fmt = read_cstr(uc, r(UC_ARM_REG_R1))
        sp = r(UC_ARM_REG_SP)
        def args():
            yield r(UC_ARM_REG_R2); yield r(UC_ARM_REG_R3)
            k = 0
            while True:
                yield int.from_bytes(self.vread(sp + 4 * k, 4), 'little'); k += 1
        try: s = c_format(uc, fmt, args())
        except Exception as e: s = f'{fmt!r} <fmt err {e}>'
        s = s.rstrip('\n')
        self.log.append((self.t, s))
        if self.echo_log: print(f"[fw t={self.t/1e8:7.3f}s] {s}")

    # ---- time / irq
    def schedule(self, delay, fn):
        self.seq += 1; heapq.heappush(self.events, (self.t + delay, self.seq, fn))
    def raise_irq(self, n):
        self.pending.add(n); self.irq_count[n] += 1
    def take_irq(self):
        if not self.pending: return None
        n = min(self.pending); self.pending.discard(n); return n
    def _tick(self):
        # stand-in OS tick, used only until the firmware programs TIMROT timer 0
        if self.tick_on and not self.devs[TIMROT.base].owns_tick(): self.raise_irq(IRQ_TIMER0)
        self.schedule(TICK_INSNS, self._tick)
    def _due(self):
        while self.events and self.events[0][0] <= self.t:
            _, _, fn = heapq.heappop(self.events); fn()
    def _enter_irq(self):
        uc = self.uc; cpsr = uc.reg_read(UC_ARM_REG_CPSR)
        if cpsr & 0x80: return False
        pc = uc.reg_read(UC_ARM_REG_PC)
        new = ((cpsr & ~0x1F) | 0x12 | 0x80) & ~0x20
        uc.reg_write(UC_ARM_REG_CPSR, new)
        uc.reg_write(UC_ARM_REG_LR, (pc + 4) & 0xFFFFFFFF)
        uc.reg_write(UC_ARM_REG_SPSR, cpsr)
        uc.reg_write(UC_ARM_REG_PC, self.vector_base() + 0x18)
        return True
    def va2pa(self, va):
        """ARMv5 page-table walk (Unicorn's mem_read is physical). None if unmapped."""
        if not (self.sctlr() & 1): return va
        uc = self.uc; rd = lambda a: int.from_bytes(uc.mem_read(a, 4), 'little')
        ttb = uc.reg_read(UC_ARM_REG_CP_REG, (15, 0, 0, 2, 0, 0, 0)) & ~0x3FFF
        l1 = rd(ttb + 4 * (va >> 20))
        t = l1 & 3
        if t == 2: return (l1 & 0xFFF00000) | (va & 0xFFFFF)
        if t == 1: l2 = rd((l1 & ~0x3FF) + 4 * ((va >> 12) & 0xFF))
        elif t == 3: l2 = rd((l1 & ~0xFFF) + 4 * ((va >> 10) & 0x3FF))
        else: return None
        s = l2 & 3
        if s == 1: return (l2 & 0xFFFF0000) | (va & 0xFFFF)
        if s == 2: return (l2 & 0xFFFFF000) | (va & 0xFFF)
        if s == 3: return (l2 & 0xFFFFFC00) | (va & 0x3FF)
        return None

    def vread(self, va, n):
        """Read guest-virtual memory (page by page through the MMU)."""
        if not (self.sctlr() & 1): return bytes(self.uc.mem_read(va, n))
        out = bytearray()
        while n:
            k = min(n, 0x400 - (va & 0x3FF)); pa = self.va2pa(va)
            if pa is None: raise UcError(UC_ERR_READ_UNMAPPED)
            out += self.uc.mem_read(pa, k); va += k; n -= k
        return bytes(out)

    def vwrite(self, va, data):
        """Write guest-virtual memory (page by page through the MMU)."""
        if not (self.sctlr() & 1): self.uc.mem_write(va, bytes(data)); return
        data = bytes(data); i = 0
        while i < len(data):
            k = min(len(data) - i, 0x400 - (va & 0x3FF)); pa = self.va2pa(va)
            if pa is None: raise UcError(UC_ERR_WRITE_UNMAPPED)
            self.uc.mem_write(pa, data[i:i + k]); va += k; i += k

    def _fault_address(self, pc, thumb):
        """Data-abort FAR: decode the faulting load/store and compute its address."""
        uc = self.uc
        try:
            code = bytes(uc.mem_read(self.va2pa(pc), 4))
        except UcError:
            return pc
        ins = next((mdd_t if thumb else mdd_a).disasm(code, pc), None)
        if ins is None: return pc
        regv = lambda r: (pc + (4 if thumb else 8)) & (~3 if thumb else ~0) if r == ARM_REG_PC else \
            uc.reg_read(CS2UC.get(r, UC_ARM_REG_R0))
        for op in ins.operands:
            if op.type == CS_OP_MEM:
                a = regv(op.mem.base) if op.mem.base else 0
                if op.mem.index:
                    iv = regv(op.mem.index)
                    if op.shift.type and op.shift.value: iv <<= op.shift.value
                    a = a - iv if op.subtracted else a + iv
                a += op.mem.disp
                return a & 0xFFFFFFFF
        if ins.operands and ins.operands[0].type == CS_OP_REG:     # ldm/stm/push/pop
            r = ins.operands[0].reg
            sp = uc.reg_read(UC_ARM_REG_SP)
            if ins.mnemonic.startswith('push') or ins.mnemonic.startswith('stmdb'):
                return (regv(r) if not ins.mnemonic.startswith('push') else sp) - 4 * (len(ins.operands) - (0 if ins.mnemonic.startswith('push') else 1))
            if ins.mnemonic.startswith('pop'): return sp
            return regv(r)
        return pc

    def _take_abort(self):
        """ARMv5 exception entry for a prefetch (3) / data (4) abort."""
        uc = self.uc; intno, pc, cpsr = self.abort; self.abort = None
        thumb = bool(cpsr & 0x20)
        # The player's VMI pager marks non-resident pages no-access and checks for
        # status 0xF (permission fault, page, domain 0) in FSR (data) / IFSR (prefetch).
        if intno == 4:
            far = self._fault_address(pc, thumb)
            uc.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 6, 0, 0, 0, far))
            uc.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 5, 0, 0, 0, 0xF))
            lr, vec = pc + 8, 0x10
        else:
            uc.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 5, 0, 0, 1, 0xF))
            lr, vec = pc + 4, 0x0C
        self.abort_log.append((self.t, intno, pc, uc.reg_read(UC_ARM_REG_CP_REG, (15, 0, 0, 6, 0, 0, 0)) if intno == 4 else pc))
        uc.reg_write(UC_ARM_REG_CPSR, ((cpsr & ~0x3F) | 0x17 | 0x80))      # ABT mode, IRQ off, ARM
        uc.reg_write(UC_ARM_REG_SPSR, cpsr)
        uc.reg_write(UC_ARM_REG_LR, lr & 0xFFFFFFFF)
        uc.reg_write(UC_ARM_REG_PC, self.vector_base() + vec)

    def sctlr(self):
        return self.uc.reg_read(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0))
    def vector_base(self):
        return 0xFFFF0000 if self.sctlr() & (1 << 13) else 0

    # ---- hooks
    def _slow_code(self, uc, addr, size, ud):
        if size != 4: return
        w = int.from_bytes(uc.mem_read(addr, 4), 'little')
        if is_sctlr_write(w): self._sctlr(uc, addr, w)
        elif is_wfi(w): self.wfi_addrs.add(addr); self._wfi(uc, addr, size, ud)
    def _sctlr_hook(self, uc, addr, size, ud):
        self._sctlr(uc, addr, int.from_bytes(uc.mem_read(addr, 4), 'little'))
    def _sctlr(self, uc, addr, w):
        self.sctlr_addrs.add(addr)
        rt = (w >> 12) & 0xF
        if rt <= 12:
            v = uc.reg_read(UC_ARM_REG_R0 + rt)
            if v & 1 and self.keep_mmu_off:
                uc.reg_write(UC_ARM_REG_R0 + rt, v & ~1)          # keep MMU off (boot manager)
    def _intr(self, uc, intno, ud):
        self.exc[intno] += 1
        # Unicorn does not enter the guest vector for aborts: the faulting instruction
        # would just repeat. Stop the slice and take the exception ourselves (run loop).
        if intno in (3, 4) and not self.keep_mmu_off:
            if self.abort is None:
                self.abort = (intno, uc.reg_read(UC_ARM_REG_PC), uc.reg_read(UC_ARM_REG_CPSR))
            uc.emu_stop(); return
        if intno in (3, 4, 7) and self.exc[intno] > 1000:
            self.halt = (f"CPU exception {intno} repeating at PC=0x{uc.reg_read(UC_ARM_REG_PC):X} "
                         f"FSR=0x{uc.reg_read(UC_ARM_REG_CP_REG, (15,0,0,5,0,0,0)):X} "
                         f"FAR=0x{uc.reg_read(UC_ARM_REG_CP_REG, (15,0,0,6,0,0,0)):X}")
            uc.emu_stop()
    def _wfi(self, uc, addr, size, ud):
        self.wfi_hit = True; uc.emu_stop()

    def _mmio(self, uc, access, addr, size, value, ud):
        blk = addr & 0xFFFFC000
        if blk in PLAIN_RAM_BLOCKS: return
        self.block[blk] += 1
        dev = self.devs.get(blk)
        off = addr - blk
        if dev is not None:
            reg = off & ~0xF; sub = off & 0xC
            alias = sub if reg in dev.SCT else 0
            if alias: base_off = reg
            else: base_off = off & ~0x3
            if access == UC_MEM_WRITE:
                kind = {0: 'W', 4: 'SET', 8: 'CLR', 0xC: 'TOG'}[alias]
                cur = dev.r[base_off]
                v = value
                if size < 4 and not alias:
                    sh = (addr & 3) * 8; mask = ((1 << (size * 8)) - 1) << sh
                    v = (cur & ~mask) | ((value << sh) & mask)
                new = {'W': v, 'SET': cur | v, 'CLR': cur & ~v, 'TOG': cur ^ v}[kind]
                r = dev.write(base_off, new, value, kind)
                if r is None and dev.write.__func__ is ICOLL.write:
                    self._fallback(uc, access, addr, size)
                return
            else:
                v = dev.read(base_off)
                if v is None:
                    self._fallback(uc, access, addr, size); return
                word = addr & ~3
                uc.mem_write(word, (v & 0xFFFFFFFF).to_bytes(4, 'little'))
                return
        self._fallback(uc, access, addr, size)

    def _fallback(self, uc, access, addr, size):
        if access == UC_MEM_WRITE:
            self.poll[addr] = 0
        else:
            if (addr & ~3) in self.fixed:
                uc.mem_write(addr & ~3, self.fixed[addr & ~3].to_bytes(4, 'little')); return
            self.poll[addr] += 1
            if self.poll[addr] > 6:
                inj = 0xFFFFFFFF if (self.poll[addr] & 1) else 0
                uc.mem_write(addr, (inj & ((1 << (size * 8)) - 1)).to_bytes(size, 'little'))

    def _unmapped(self, uc, access, addr, size, value, ud):
        k = {16: 'R', 17: 'W', 18: 'X', 20: 'W', 21: 'R', 22: 'X'}.get(access, '?')
        self.halt = f'UNMAPPED {k} 0x{addr:X} sz{size} PC=0x{uc.reg_read(UC_ARM_REG_PC):X}'
        uc.emu_stop(); return False

    # ---- boot
    def boot(self):
        uc = self.uc; pos = 0; n = len(self.data)
        uc.reg_write(UC_ARM_REG_SP, STACK0); uc.reg_write(UC_ARM_REG_LR, RETTRAP)
        while pos + 16 <= n:
            op = self.data[pos + 1]; a, l, d = struct.unpack_from('<III', self.data, pos + 4)
            if op == 2:
                payload = self.data[pos + 16:pos + 16 + l]; uc.mem_write(a, payload)
                for o in range(0, len(payload) - 3, 4):
                    w = int.from_bytes(payload[o:o + 4], 'little')
                    if is_wfi(w): self.wfi_addrs.add(a + o)
                    elif is_sctlr_write(w): self.sctlr_addrs.add(a + o)
                    elif is_tlb_op(w): self.tlb_addrs.add(a + o)
                pos += 16 + ((l + 15) & ~15)
            elif op == 3:
                uc.mem_write(a, bytes(struct.pack('<I', d)[i & 3] for i in range(l))); pos += 16
            elif op == 5:
                if a != 0xEC:           # init stubs (sec0: 0x130, play: 0x1A4C); 0xEC = DRAM calibration, skipped
                    uc.reg_write(UC_ARM_REG_R0, d); uc.reg_write(UC_ARM_REG_R1, 0)
                    uc.reg_write(UC_ARM_REG_LR, RETTRAP); uc.reg_write(UC_ARM_REG_SP, STACK0)
                    try: uc.emu_start(a, RETTRAP, 0, 4_000_000)
                    except UcError as e: print("[boot] CALL 0x130:", e)
                pos += 16
            elif op == 4:
                self.entry = a; pos += 16
                uc.reg_write(UC_ARM_REG_PC, a)
                uc.reg_write(UC_ARM_REG_CPSR, uc.reg_read(UC_ARM_REG_CPSR) & ~0x20)
                break
            elif op in (0, 1, 6): pos += 16
            else: break
        self.schedule(TICK_INSNS, self._tick)
        self.go_fast()          # WFI/SCTLR sites are known from the static LOAD scan

    def go_fast(self):
        """Drop the per-instruction hook; keep address hooks on WFI/SCTLR."""
        uc = self.uc
        if self.h_slow is None: return
        uc.hook_del(self.h_slow); self.h_slow = None
        for a in self.wfi_addrs: uc.hook_add(UC_HOOK_CODE, self._wfi, begin=a, end=a)
        for a in self.sctlr_addrs: uc.hook_add(UC_HOOK_CODE, self._sctlr_hook, begin=a, end=a)
        for a in self.tlb_addrs: uc.hook_add(UC_HOOK_CODE, self._tlb_hook, begin=a, end=a)

    def _tlb_hook(self, uc, addr, size, ud):
        # Unicorn 2.1.4 does not honour the ARM926 single-entry TLB invalidates
        # (c8,c5,1 / c8,c6,1) the VMI pager issues on page eviction: the CPU kept
        # running evicted pages through stale translations. Flush everything.
        self.tlb_flushes += 1
        uc.ctl(UC_CTL_TLB_FLUSH, UC_CTL_IO_WRITE)

    # ---- main loop
    def run(self, insns, stop_when=None, heartbeat=20_000_000):
        uc = self.uc; end = self.t + insns
        next_hb = self.t + heartbeat
        while self.t < end and not self.halt:
            if heartbeat and self.t >= next_hb:
                next_hb = self.t + heartbeat
                st = getattr(self, 'storage', None)
                io = f" reads={sum(v for k, v in st.reads.items() if isinstance(k, int))} writes={sum(st.writes.values())}" if st else ''
                print(f"[.. t={self.t/1e8:7.3f}s ({self.t:,} insns) PC=0x{uc.reg_read(UC_ARM_REG_PC):X}{io} irq={dict(self.irq_count)}]", flush=True)
            self._due()
            if self.pending: self._enter_irq()
            nxt = self.events[0][0] if self.events else end
            n = max(1, min(end, nxt, self.t + SLICE) - self.t)
            self.wfi_hit = False
            pc = uc.reg_read(UC_ARM_REG_PC); th = uc.reg_read(UC_ARM_REG_CPSR) & 0x20
            try:
                uc.emu_start(pc | (1 if th else 0), UNTIL, 0, n)
            except UcError as e:
                if not self.halt:
                    self.halt = f'UcError {e} PC=0x{uc.reg_read(UC_ARM_REG_PC):X}'
                break
            if self.abort is not None:
                self._take_abort(); self.t += 1
                if len(self.abort_log) > 200_000:
                    self.halt = 'abort storm'; break
                continue
            if self.wfi_hit:
                if not self.tick_on:
                    self.tick_on = True; self.go_fast()
                cpsr = uc.reg_read(UC_ARM_REG_CPSR)
                if cpsr & 0x80:                  # masked: just step over the WFI
                    uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_PC) + 4)
                    self.t += 1
                elif not self.pending:
                    if not self.events: self.halt = 'WFI with nothing scheduled'; break
                    nt = max(self.t + 1, self.events[0][0]); self.idle_insns += nt - self.t; self.t = nt
            else:
                self.t += n
            if stop_when and stop_when(self): break


# --------------------------------------------------------------------------- CLI
def report(m):
    uc = m.uc
    print(f"[run] t={m.t:,} insns  halt={m.halt}  PC=0x{uc.reg_read(UC_ARM_REG_PC):X}")
    print(f"[irq] delivered counts: {dict(m.irq_count)}  pending={sorted(m.pending)}  cpu-exceptions={dict(m.exc)}")
    if m.abort_log:
        print(f"[abort] {len(m.abort_log)} taken; first: " +
              ', '.join(f"{'P' if k == 3 else 'D'}@{pc:X}->{a:X}" for _, k, pc, a in m.abort_log[:8]))
    print(f"[nand] stats: {dict(m.nand.stats)}  ecc_reads={m.nand_ecc_reads}  dma_descs={len(m.dma_log)}")
    for e in m.nand.log[:40]: print(f"    {e[0]:5s} row/blk=0x{e[1]:X} col={e[2]}")
    if len(m.nand.log) > 40: print(f"    ... {len(m.nand.log) - 40} more")
    print(f"[lcdif] {len(m.lcd_log)} writes")
    if m.devs[LCDIF.base].panel: print(m.devs[LCDIF.base].panel.summary())
    if m.persist_log:
        print(f"[rtc] persistent writes: " + ', '.join(f"{o:02X}{k}={r:X}" for _, o, k, r, v in m.persist_log[:20]))
    if m.uart:
        print(f"[uart] {len(m.uart)} bytes:")
        print('    ' + m.uart.decode('latin1').replace('\r', '').replace('\n', '\n    '))
    print("[mmio] blocks:", ' '.join(f"{b:08X}:{c}" for b, c in sorted(m.block.items())))


def main():
    sec0 = sys.argv[1]; cmd = sys.argv[2] if len(sys.argv) > 2 else 'run'
    # the boot manager (section 0) runs with the MMU forced off; the player/host
    # kernels build page tables and page code in on demand, so they get a real MMU
    m = Machine(sec0, keep_mmu_off=not any(k in os.path.basename(sec0) for k in ('play', 'host')))
    here = os.path.dirname(os.path.abspath(__file__))
    fw = os.environ.get('U5_FIRMWARE', os.path.join(here, '..', '..', 'firmware.sb'))
    data = os.environ.get('U5_DATA', os.path.join(here, '..', 'data', 'u5data.vhd'))
    if os.environ.get('U5_STORAGE', 'hle') == 'hle':
        import storage
        m.storage = storage.StorageHLE(m, fw, data, state_dir=os.path.dirname(os.path.abspath(data)))
    import rom, panel
    m.rom = rom.RomHLE(m)
    m.devs[LCDIF.base].panel = panel.Recorder()
    m.boot()
    if cmd == 'run':
        insns = int(sys.argv[3]) if len(sys.argv) > 3 else 50_000_000
        m.run(insns)
        report(m)
        shots = os.environ.get('U5_SCREENS', os.path.join(here, '..', 'screens'))
        if shots != '-':
            saved = m.devs[LCDIF.base].panel.save(shots)
            print(f"[screens] {len(saved)} files -> {os.path.abspath(shots)}")
        if len(sys.argv) > 4 and sys.argv[4] == 'threads':
            import u5emu; u5emu.scan_threadx(m.uc)
    elif cmd == 'trace':
        # run N insns fast, then record the next K instructions (PCs + disasm)
        insns = int(sys.argv[3]); k = int(sys.argv[4]) if len(sys.argv) > 4 else 3000
        m.run(insns)
        recs = []
        def rec(uc, addr, size, ud):
            th = uc.reg_read(UC_ARM_REG_CPSR) & 0x20
            mode = uc.reg_read(UC_ARM_REG_CPSR) & 0x1F
            recs.append((addr, size, th, mode))
        h = m.uc.hook_add(UC_HOOK_CODE, rec)
        m.run(k)
        m.uc.hook_del(h)
        report(m)
        cnt = collections.Counter(a for a, _, _, _ in recs)
        print(f"[trace] {len(recs)} insns, {len(cnt)} unique PCs; hottest:")
        for a, c in cnt.most_common(12): print(f"    0x{a:08X} x{c}")
        show = int(sys.argv[5]) if len(sys.argv) > 5 else 80
        for a, s, th, mode in recs[:show]:
            try:
                ins = next((md_t if th else md_a).disasm(bytes(m.uc.mem_read(a, s)), a), None)
                txt = f"{ins.mnemonic} {ins.op_str}" if ins else '?'
            except Exception: txt = '?'
            print(f"  0x{a:08X}[{'T' if th else 'A'} m{mode:02X}] {txt}")

if __name__ == '__main__': main()
