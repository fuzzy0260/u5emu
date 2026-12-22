"""ctypes wrapper around the portable C machine (core/build/u5core.dll): drives, host callbacks, snapshots.

Used by core/test/boot_c.py and tools/u5gui.py. Drives are volatile: writes stay in memory overlays, the
files in emu/data are never touched (so a snapshot stays valid).
"""
import ctypes as C, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
EMU = os.path.abspath(os.path.join(HERE, '..'))
sys.path.insert(0, os.path.join(EMU, 'tools'))
import panel

DLL = os.path.join(HERE, 'build', 'u5core.dll')
PLAY = os.path.join(EMU, 'decrypted_157', 'sec2_play.bin')
DATA = os.path.join(EMU, 'data')
TPS = 100_000_000                       # device ticks (= instructions) per second
MS = TPS // 1000
MB = 1024 * 1024
BUTTONS = {'up': 3, 'down': 4, 'left': 2, 'right': 1, 'ok': 5, 'back': 6, 'power': 8, 'more': 10}      # 8, 10 = the two buttons on the PSWITCH pin

LOG = C.CFUNCTYPE(None, C.c_void_p, C.c_uint64, C.c_char_p)
DRD = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_int, C.c_uint32, C.c_void_p)
DWR = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_int, C.c_uint32, C.c_void_p)
LCD = C.CFUNCTYPE(None, C.c_void_p, C.c_int, C.c_void_p, C.c_uint32)
AUD = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p, C.c_uint32, C.c_uint32)

AIN = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p, C.c_uint32, C.c_uint32)


class Host(C.Structure):
    _fields_ = [('ud', C.c_void_p), ('log', LOG), ('drive_read', DRD), ('drive_write', DWR), ('lcd', LCD), ('audio', AUD), ('audio_in', AIN)]


class Track(C.Structure):
    """u5track (core/u5track.h)"""
    _fields_ = [(n, C.c_uint32) for n in ('state', 'elapsed_ms', 'total_ms', 'index', 'count', 'rate', 'channels', 'kbps', 'size', 'dirent_sector', 'local_text')] + \
               [('file', C.c_char * 784), ('title', C.c_char * 512), ('artist', C.c_char * 512), ('album', C.c_char * 512)]
    STATES = {0: 'stopped', 3: 'playing', 4: 'paused', 5: 'seeking'}

    def text(self, name):
        """file / title / artist / album as str. Tags in a local code page are taken as Korean (CP949)."""
        b = getattr(self, name); local = self.local_text & {'title': 1, 'artist': 2, 'album': 4}.get(name, 0)
        if not local: return b.decode('utf-8', 'replace')
        try: return b.decode('cp949')
        except UnicodeDecodeError: return b.decode('latin-1')


class Backing:
    """Sector store over a file (or blank); writes are kept in memory."""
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
    def __init__(self, echo=False, verbose=True, panel_obj=None, folder=None):
        """folder: a u5folder.Folder to use as the data drive instead of emu/data/u5data.vhd"""
        self.lib = L = C.CDLL(DLL)
        L.u5m_new.restype = C.c_void_p; L.u5m_new.argtypes = [C.POINTER(Host)]
        L.u5m_free.argtypes = [C.c_void_p]
        L.u5m_set_drive.argtypes = [C.c_void_p, C.c_int, C.c_uint32, C.c_uint32, C.c_uint32, C.c_uint32]
        L.u5m_set_verbose.argtypes = [C.c_void_p, C.c_int]
        L.u5m_boot.argtypes = [C.c_void_p, C.c_char_p, C.c_uint32]
        L.u5m_run.argtypes = [C.c_void_p, C.c_uint64]
        L.u5m_halt.restype = C.c_char_p; L.u5m_halt.argtypes = [C.c_void_p]
        L.u5m_time.restype = C.c_uint64; L.u5m_time.argtypes = [C.c_void_p]
        L.u5m_set_rtc.argtypes = [C.c_void_p, C.c_uint32]
        L.u5m_get_rtc.restype = C.c_uint32; L.u5m_get_rtc.argtypes = [C.c_void_p]
        L.u5m_set_persistent.argtypes = [C.c_void_p, C.c_int, C.c_uint32]
        L.u5m_get_persistent.restype = C.c_uint32; L.u5m_get_persistent.argtypes = [C.c_void_p, C.c_int]
        L.u5m_track.argtypes = [C.c_void_p, C.POINTER(Track)]
        L.u5m_audio_reg.restype = C.c_uint32; L.u5m_audio_reg.argtypes = [C.c_void_p, C.c_uint32]
        L.u5m_press.argtypes = [C.c_void_p, C.c_int, C.c_uint64, C.c_uint64]
        L.u5m_button.argtypes = [C.c_void_p, C.c_int]
        L.u5m_peek.argtypes = [C.c_void_p, C.c_uint32, C.c_void_p, C.c_uint32]
        L.u5m_irq_count.restype = C.c_uint32; L.u5m_irq_count.argtypes = [C.c_void_p, C.c_int]
        L.u5m_stat.restype = C.c_uint32; L.u5m_stat.argtypes = [C.c_void_p, C.c_int]
        L.u5m_save.restype = C.POINTER(C.c_uint8); L.u5m_save.argtypes = [C.c_void_p, C.POINTER(C.c_uint64)]
        L.u5m_buf_free.argtypes = [C.c_void_p]
        L.u5m_load.argtypes = [C.c_void_p, C.c_char_p, C.c_uint64]
        self.echo = echo; self.log = []; self.pcm = bytearray(); self.rate = 44100; self.writes = {}
        self.panel = panel_obj if panel_obj is not None else panel.Recorder()
        vhd = os.path.join(DATA, 'u5data.vhd'); self.folder = folder
        self.drives = [
            (0, 0, 0x0A, Backing(512, None, folder.nsect * 512) if folder else Backing(512, vhd, size=os.path.getsize(vhd) - 512)),      # VHD fixed footer excluded
            (1, 2, 0x0B, Backing(512, os.path.join(DATA, 'hidden_0B.bin'), 32 * MB)),
            (2, 2, 0x0C, Backing(512, os.path.join(DATA, 'hidden_0C.bin'), 64 * MB)),
            (3, 1, 0x50, Backing(2048, os.path.join(DATA, 'sys_50.bin'), 16 * MB)),
            (4, 1, 0x60, Backing(2048, os.path.join(DATA, 'sys_60.bin'), 16 * MB)),
            (5, 1, 0x70, Backing(2048, os.path.join(DATA, 'sys_70.bin'), 16 * MB)),
        ]
        self._cb = Host(None, LOG(self._log), DRD(self._rd), DWR(self._wr), LCD(self._lcd), AUD(self._aud), AIN(self._ain))
        self.m = L.u5m_new(C.byref(self._cb))
        for s, ty, tag, b in self.drives: L.u5m_set_drive(self.m, s, tag, ty, b.sector, b.nsect)
        L.u5m_set_verbose(self.m, 1 if verbose else 0)

    # ---- host callbacks (called from C)
    def _log(self, ud, t, msg):
        s = msg.decode('utf-8', 'replace'); self.log.append((t, s))
        if len(self.log) > 4000: del self.log[:2000]
        if self.echo: print(f'[{t / TPS:7.3f}s] {s}', flush=True)

    def _rd(self, ud, d, sec, buf):
        if d == 0 and self.folder: return self.folder.read(sec, buf)
        b = self.drives[d][3].read(sec); C.memmove(buf, b, len(b)); return 0

    def _wr(self, ud, d, sec, buf):
        if d == 0 and self.folder: self.writes[0] = self.writes.get(0, 0) + 1; return self.folder.write(sec, buf)
        bk = self.drives[d][3]; bk.overlay[sec] = C.string_at(buf, bk.sector)
        self.writes[d] = self.writes.get(d, 0) + 1; return 0

    def _lcd(self, ud, dc, data, n): self.panel.feed(dc, C.string_at(data, n))

    def _aud(self, ud, pcm, frames, rate):
        self.rate = rate; self.pcm += C.string_at(pcm, frames * 4)

    mic = None                                  # callable(frames, rate) -> bytes (16-bit stereo) or None

    def _ain(self, ud, pcm, frames, rate):
        b = self.mic(frames, rate) if self.mic else None
        if b: C.memmove(pcm, b, min(len(b), frames * 4))

    # ---- control
    def boot(self):
        sb = open(PLAY, 'rb').read()
        return self.lib.u5m_boot(self.m, sb, len(sb))

    def run(self, ticks): return self.lib.u5m_run(self.m, int(ticks))

    @property
    def t(self): return self.lib.u5m_time(self.m)
    @property
    def halt(self): return self.lib.u5m_halt(self.m)

    def button(self, name):
        """Hold a button (name from BUTTONS) or release (None)."""
        self.lib.u5m_button(self.m, BUTTONS[name] if name else -1)

    def press(self, name, hold_ms=150, delay_ms=1):
        self.lib.u5m_press(self.m, BUTTONS[name], self.t + delay_ms * MS, hold_ms * MS)

    def track(self):
        """What is loaded in the player now (Track, updated in place), or None."""
        if not hasattr(self, '_track'): self._track = Track()
        return self._track if self.lib.u5m_track(self.m, C.byref(self._track)) else None

    def stats(self):
        s = self.lib.u5m_stat
        return dict(reads=s(self.m, 0), writes=s(self.m, 1), aborts=s(self.m, 2), unmodelled=s(self.m, 3), rom_unknown=s(self.m, 4))

    # ---- persistent drive writes: the image files stay untouched, changed sectors live in <dir>/drive<N>.ovl
    OVL_MAGIC = b'U5OV'

    def load_overlays(self, d):
        import struct
        for slot, (_, _, _, b) in enumerate(self.drives):
            if slot == 0 and self.folder: continue
            p = os.path.join(d, f'drive{slot}.ovl')
            if not os.path.exists(p): continue
            data = open(p, 'rb').read()
            if data[:4] != self.OVL_MAGIC: continue
            ss, n = struct.unpack_from('<II', data, 4)
            if ss != b.sector: continue
            pos = 12; ov = {}
            for _ in range(n):
                if pos + 4 + ss > len(data): ov = None; break      # truncated file: ignore it
                sec, = struct.unpack_from('<I', data, pos); ov[sec] = data[pos + 4:pos + 4 + ss]; pos += 4 + ss
            if ov is not None: b.overlay = ov

    def save_overlays(self, d):
        import struct
        os.makedirs(d, exist_ok=True)
        for slot, (_, _, _, b) in enumerate(self.drives):
            if slot == 0 and self.folder: continue
            p = os.path.join(d, f'drive{slot}.ovl')
            if not b.overlay:
                if os.path.exists(p): os.remove(p)
                continue
            tmp = p + '.tmp'
            with open(tmp, 'wb') as f:
                f.write(self.OVL_MAGIC + struct.pack('<II', b.sector, len(b.overlay)))
                for sec, buf in sorted(b.overlay.items()): f.write(struct.pack('<I', sec) + buf)
            os.replace(tmp, p)

    def close(self):
        if self.m: self.lib.u5m_free(self.m); self.m = None

    # ---- snapshots (C format, not compatible with the old Python .snap files)
    def save(self, path):
        n = C.c_uint64(0); p = self.lib.u5m_save(self.m, C.byref(n))
        if not p: raise RuntimeError('snapshot save failed')
        try:
            data = C.string_at(p, n.value)
        finally:
            self.lib.u5m_buf_free(p)
        import zlib
        with open(path, 'wb') as f: f.write(zlib.compress(data, 1))
        return n.value

    def load(self, path):
        import zlib
        data = zlib.decompress(open(path, 'rb').read())
        r = self.lib.u5m_load(self.m, data, len(data))
        if r: raise RuntimeError('snapshot load failed: %s' % self.halt)
        return len(data)
