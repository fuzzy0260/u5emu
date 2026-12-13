"""Boot the YP-U5 player firmware on the C machine (core/build/u5core.dll) through ctypes.

  python -I boot_c.py [seconds] [--quiet]

Drives are volatile: writes go to an in-memory overlay, the files in emu/data are never touched.
Screens go to emu/screens/c_boot/, audio (if any) to audio.wav there.
"""
import ctypes as C, os, sys, time, wave
sys.stdout.reconfigure(encoding='utf-8', errors='backslashreplace')
HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(EMU, 'tools'))
import panel

DLL = os.path.join(EMU, 'core', 'build', 'u5core.dll')
PLAY = os.path.join(EMU, 'decrypted_157', 'sec2_play.bin')
DATA = os.path.join(EMU, 'data')
TPS = 100_000_000
MB = 1024 * 1024

LOG = C.CFUNCTYPE(None, C.c_void_p, C.c_uint64, C.c_char_p)
DRD = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_int, C.c_uint32, C.c_void_p)
DWR = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_int, C.c_uint32, C.c_void_p)
LCD = C.CFUNCTYPE(None, C.c_void_p, C.c_int, C.c_void_p, C.c_uint32)
AUD = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p, C.c_uint32, C.c_uint32)


class Host(C.Structure):
    _fields_ = [('ud', C.c_void_p), ('log', LOG), ('drive_read', DRD), ('drive_write', DWR), ('lcd', LCD), ('audio', AUD)]


class Backing:
    """Sector store over a file (or blank), writes kept in memory."""
    def __init__(self, sector, path=None, size=None, offset=0):
        self.sector = sector; self.f = open(path, 'rb') if path and os.path.exists(path) else None
        self.overlay = {}; self.offset = offset
        if size is None: size = os.path.getsize(path) - offset
        self.nsect = (size + sector - 1) // sector

    def read(self, n):
        if n in self.overlay: return self.overlay[n]
        if not self.f: return b'\0' * self.sector
        self.f.seek(self.offset + n * self.sector); b = self.f.read(self.sector)
        return b + b'\0' * (self.sector - len(b))


class Machine:
    def __init__(self, echo=True, verbose=True):
        self.lib = L = C.CDLL(DLL)
        L.u5m_new.restype = C.c_void_p; L.u5m_new.argtypes = [C.POINTER(Host)]
        L.u5m_free.argtypes = [C.c_void_p]
        L.u5m_set_drive.argtypes = [C.c_void_p, C.c_int, C.c_uint32, C.c_uint32, C.c_uint32, C.c_uint32]
        L.u5m_set_verbose.argtypes = [C.c_void_p, C.c_int]
        L.u5m_boot.argtypes = [C.c_void_p, C.c_char_p, C.c_uint32]
        L.u5m_run.argtypes = [C.c_void_p, C.c_uint64]
        L.u5m_halt.restype = C.c_char_p; L.u5m_halt.argtypes = [C.c_void_p]
        L.u5m_time.restype = C.c_uint64; L.u5m_time.argtypes = [C.c_void_p]
        L.u5m_press.argtypes = [C.c_void_p, C.c_int, C.c_uint64, C.c_uint64]
        L.u5m_button.argtypes = [C.c_void_p, C.c_int]
        L.u5m_peek.argtypes = [C.c_void_p, C.c_uint32, C.c_void_p, C.c_uint32]
        L.u5m_irq_count.restype = C.c_uint32; L.u5m_irq_count.argtypes = [C.c_void_p, C.c_int]
        L.u5m_stat.restype = C.c_uint32; L.u5m_stat.argtypes = [C.c_void_p, C.c_int]
        self.echo = echo; self.log = []; self.pcm = bytearray(); self.rate = 44100
        self.panel = panel.Recorder(); self.writes = {}
        vhd = os.path.join(DATA, 'u5data.vhd')
        self.drives = [
            (0, 0, 0x0A, Backing(512, vhd, size=os.path.getsize(vhd) - 512)),
            (1, 2, 0x0B, Backing(512, os.path.join(DATA, 'hidden_0B.bin'), 32 * MB)),
            (2, 2, 0x0C, Backing(512, os.path.join(DATA, 'hidden_0C.bin'), 64 * MB)),
            (3, 1, 0x50, Backing(2048, os.path.join(DATA, 'sys_50.bin'), 16 * MB)),
            (4, 1, 0x60, Backing(2048, os.path.join(DATA, 'sys_60.bin'), 16 * MB)),
            (5, 1, 0x70, Backing(2048, os.path.join(DATA, 'sys_70.bin'), 16 * MB)),
        ]
        self._cb = Host(None, LOG(self._log), DRD(self._rd), DWR(self._wr), LCD(self._lcd), AUD(self._aud))
        self.m = L.u5m_new(C.byref(self._cb))
        for s, ty, tag, b in self.drives: L.u5m_set_drive(self.m, s, tag, ty, b.sector, b.nsect)
        L.u5m_set_verbose(self.m, 1 if verbose else 0)

    def _log(self, ud, t, msg):
        s = msg.decode('utf-8', 'replace'); self.log.append((t, s))
        if self.echo: print(f'[{t / TPS:7.3f}s] {s}', flush=True)

    def _rd(self, ud, d, sec, buf):
        b = self.drives[d][3].read(sec); C.memmove(buf, b, len(b)); return 0

    def _wr(self, ud, d, sec, buf):
        bk = self.drives[d][3]; bk.overlay[sec] = C.string_at(buf, bk.sector)
        self.writes[d] = self.writes.get(d, 0) + 1; return 0

    def _lcd(self, ud, dc, data, n): self.panel.feed(dc, C.string_at(data, n))

    def _aud(self, ud, pcm, frames, rate):
        self.rate = rate; self.pcm += C.string_at(pcm, frames * 4)

    def boot(self):
        sb = open(PLAY, 'rb').read()
        return self.lib.u5m_boot(self.m, sb, len(sb))

    def run(self, ticks): return self.lib.u5m_run(self.m, ticks)
    @property
    def t(self): return self.lib.u5m_time(self.m)
    def halt(self): return self.lib.u5m_halt(self.m)

    def stats(self):
        s = self.lib.u5m_stat
        return dict(reads=s(self.m, 0), writes=s(self.m, 1), aborts=s(self.m, 2), unmodelled=s(self.m, 3), rom_unknown=s(self.m, 4))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    secs = float(args[0]) if args else 7.0
    quiet = '--quiet' in sys.argv
    out = os.path.join(EMU, 'screens', 'c_boot'); os.makedirs(out, exist_ok=True)
    m = Machine(echo=not quiet)
    r = m.boot()
    print('boot ->', r, m.halt())
    t0 = time.perf_counter(); step = TPS // 2
    while m.t < secs * TPS and not m.halt():
        m.run(step)
    wall = time.perf_counter() - t0
    m.panel.flush()
    # remaining args: key names / ladder steps (optionally name*hold_ms) or wait:ms; a screenshot after each
    names = {'up': 3, 'down': 4, 'left': 2, 'right': 1, 'ok': 5, 'back': 6, 'more': 0}
    MS = TPS // 1000
    for i, k in enumerate(args[1:]):
        if k.startswith('wait:'): m.run(int(k[5:]) * MS)
        else:
            name, _, hold = k.partition('*'); step = names.get(name, int(name) if name.isdigit() else 5)
            hold = int(hold or 150)
            m.lib.u5m_press(m.m, step, m.t + MS, hold * MS); m.run((hold + 700) * MS)
        m.panel.flush()
        if m.panel.frames: panel.to_image(m.panel.frames[-1]).save(os.path.join(out, f'{i + 1:02d}_{k.replace(":", "-").replace("*", "x")}.png'))
    print(f'virtual {m.t / TPS:.3f}s in {wall:.2f}s wall ({m.t / TPS / wall * 100:.0f}% of real time); halt={m.halt()}')
    print('stats', m.stats(), 'writes', m.writes, 'irq28', m.lib.u5m_irq_count(m.m, 28))
    if m.panel.frames:
        panel.to_image(m.panel.frames[-1]).save(os.path.join(out, 'final.png')); print('frames', len(m.panel.frames), '->', out)
    if any(m.pcm):
        with wave.open(os.path.join(out, 'audio.wav'), 'wb') as w:
            w.setnchannels(2); w.setsampwidth(2); w.setframerate(m.rate); w.writeframes(bytes(m.pcm))
        print('audio', len(m.pcm) // 4 / m.rate, 's')


if __name__ == '__main__':
    main()
