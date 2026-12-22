"""YP-U5 emulator front end: the OLED screen, the buttons and the sound, in real time.

  python u5gui.py [snapshot]          default snapshot: data/nowplaying.snap (the player screen)

Keys:  arrows = up/down/left/right    Enter or Space = OK    Esc or Backspace = back
       M or Tab = "..."/record        P = power/lock        F5 = save a snapshot (data/gui_save.snap)
Hold a key to hold the button (a long press is a different command from a tap).
The on-screen buttons work the same way with the mouse.

Drives are volatile, as in u5player.py: nothing is written to the image files.
The emulation runs on its own thread, paced to the wall clock (1 virtual second =
1 real second); the status line shows how close to real time it is keeping.
"""
import os, sys, time, threading, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import tkinter as tk
import numpy as np
from PIL import ImageTk
import panel
try:                                               # only the old Python+Unicorn backend (--py) needs these
    import u5machine as U, u5player, snapshot
except ImportError:
    U = u5player = snapshot = None

INSNS_PER_SEC = U.INSNS_PER_SEC if U else 100_000_000
CHUNK = INSNS_PER_SEC // 100                      # 10 ms of virtual time per step
KEYS = {'Up': 'up', 'Down': 'down', 'Left': 'left', 'Right': 'right',
        'Return': 'ok', 'space': 'ok', 'Escape': 'back', 'BackSpace': 'back',
        'm': 'more', 'M': 'more', 'Tab': 'more', 'p': 'power', 'P': 'power'}
MIN_HOLD_S = 0.09          # a button is held at least this long (virtual time); the firmware samples about every 40 ms
SAVE = os.path.join(HERE, '..', 'data', 'gui_save.snap')
SAVE_C = os.path.join(HERE, '..', 'data', 'gui_save.csnap')      # F5 with the C core
DEFAULT_C = os.path.join(HERE, '..', 'data', 'c_player.csnap')   # the player screen, made by core/test/boot_c.py


class LivePanel(panel.Recorder):
    """Recorder that remembers only the newest frame (a long session would otherwise grow forever)."""
    def trim(self):
        del self.runs[:-4]; del self.frames[:-1]


class Audio:
    """Plays m.pcm through sounddevice. The DAC model already paces the data at the sample rate,
    so this only has to keep a small buffer and re-open the stream when the rate changes."""
    def __init__(self):
        self.buf = bytearray(); self.lock = threading.Lock()
        self.rate = 0; self.stream = None; self.gain = 0.5; self.error = None
        self.playing = False; self.prefill = 0
        try:
            import sounddevice; self.sd = sounddevice
        except Exception as e:
            self.sd = None; self.error = f'sounddevice not available ({e}); no sound'
    def feed(self, pcm, rate):
        if not self.sd or not pcm: return
        if rate != self.rate: self._open(rate)
        with self.lock:
            self.buf += pcm
            if len(self.buf) > rate * 4:                       # more than 1 s queued: drop the oldest
                del self.buf[:len(self.buf) - rate * 2]
    def _open(self, rate):
        self.close(); self.rate = rate
        with self.lock: self.buf.clear(); self.playing = False
        self.prefill = int(rate * 0.6) * 4
        try:
            self.stream = self.sd.RawOutputStream(samplerate=rate, channels=2, dtype='int16',
                                                  blocksize=1024, callback=self._cb)
            self.stream.start()
        except Exception as e:
            self.error = f'audio output failed: {e}'; self.sd = None
    def _cb(self, out, frames, t, status):
        # When the emulator runs slower than real time the data arrives in bursts. Playing every scrap as
        # it comes gates the sound a thousand times a second, which is heard as noise. So wait until about
        # 0.6 s is queued, play it through, and on running dry go silent until it has refilled.
        need = frames * 4
        with self.lock:
            if not self.playing and len(self.buf) >= self.prefill: self.playing = True
            if self.playing and len(self.buf) < need: self.playing = False
            chunk = b''
            if self.playing: chunk = bytes(self.buf[:need]); del self.buf[:need]
        if self.gain != 1.0 and chunk:
            chunk = (np.frombuffer(chunk, '<i2') * self.gain).astype('<i2').tobytes()
        out[:len(chunk)] = chunk
        out[len(chunk):] = bytes(need - len(chunk))
    def flush(self):
        with self.lock: self.buf.clear(); self.playing = False
    def close(self):
        if self.stream:
            try: self.stream.stop(); self.stream.close()
            except Exception: pass
            self.stream = None


class Mic:
    """The player's built-in microphone = the PC's default input. It is opened only while the player records
    (the firmware runs its ADC) and closed about a second after that. Without an input device: silence."""
    def __init__(self):
        self.stream = None; self.buf = bytearray(); self.lock = threading.Lock(); self.last = 0; self.error = None; self.rate = 0
    def read(self, frames, rate):
        self.last = time.perf_counter(); rate = int(round(rate / 25.0)) * 25
        if self.error: return None
        if self.stream is None or rate != self.rate:
            self.close(); self.rate = rate
            try:
                import sounddevice as sd
                self.stream = sd.RawInputStream(samplerate=rate, channels=1, dtype='int16', callback=self._cb); self.stream.start()
            except Exception as e: self.error = f'no microphone: {e}'; self.stream = None; return None
        with self.lock:
            b = bytes(self.buf[:frames * 2]); del self.buf[:frames * 2]
        return np.repeat(np.frombuffer(b, '<i2')[:, None], 2, axis=1).tobytes()
    def _cb(self, data, frames, t, status):
        with self.lock:
            self.buf += bytes(data)
            if len(self.buf) > self.rate: del self.buf[:len(self.buf) - self.rate // 2]      # never more than 0.5 s behind
    def idle(self):
        if (self.stream or self.error) and time.perf_counter() - self.last > 1.0: self.close(); self.error = None
    def close(self):
        if self.stream:
            try: self.stream.stop(); self.stream.close()
            except Exception: pass
        self.stream = None
        with self.lock: self.buf.clear()


class Emulator(threading.Thread):
    def __init__(self, snap, audio):
        super().__init__(daemon=True)
        self.m = u5player.make(); snapshot.load(self.m, snap)
        self.panel = LivePanel(); self.m.devs[U.LCDIF.base].panel = self.panel
        self.lradc = self.m.devs[U.LRADC.base]
        self.audio = audio; self.held = []; self.cmds = collections.deque()
        self.stop = False; self.frame = None; self.ratio = 1.0; self.halt = None
        self.save_msg = None
    # called from the GUI thread; applied by the emulator thread between steps
    def button(self, name, down): self.cmds.append(('btn', name, down))
    def request_save(self): self.cmds.append(('save',))
    def _apply_buttons(self):
        L = self.lradc
        if self.held:
            step = u5player.step_of(self.held[-1])
            L.ch[0] = L.LADDER[step] * L.ch[L.REF] // 4096
        else:
            L.ch[0] = 0xFFF
    def run(self):
        m = self.m; m.run(30 * CHUNK // 10, heartbeat=0)
        wall0 = time.perf_counter(); virt0 = m.t; last = [wall0, m.t]
        while not self.stop and not m.halt:
            while self.cmds:
                c = self.cmds.popleft()
                if c[0] == 'btn':
                    _, name, down = c
                    if down and name not in self.held: self.held.append(name)
                    if not down and name in self.held: self.held.remove(name)
                    self._apply_buttons()
                elif c[0] == 'save':
                    self.save_msg = f'snapshot saved ({snapshot.save(m, SAVE)} bytes)'
            target = virt0 + (time.perf_counter() - wall0) * INSNS_PER_SEC
            behind = target - m.t
            if behind > INSNS_PER_SEC:                       # more than 1 s late: stop trying to catch up
                wall0 = time.perf_counter(); virt0 = m.t; behind = 0
            if behind <= 0:
                time.sleep(0.002)
                now = time.perf_counter()
                if now - last[0] >= 1.0: self.ratio = (m.t - last[1]) / INSNS_PER_SEC / (now - last[0]); last[:] = [now, m.t]
                continue
            m.run(int(min(behind, 2 * CHUNK)), heartbeat=0)
            now = time.perf_counter()
            if now - last[0] >= 1.0:                          # virtual seconds per wall second, over the last second
                self.ratio = (m.t - last[1]) / INSNS_PER_SEC / (now - last[0]); last[:] = [now, m.t]
            if m.pcm:
                self.audio.feed(bytes(m.pcm), m.pcm_rate); del m.pcm[:]
            p = self.panel; p.flush()
            if p.frames: self.frame = p.frames[-1]
            p.trim()
        self.halt = m.halt


class CEmulator(threading.Thread):
    """Same interface as Emulator, running the portable C core (core/u5c.py). Snapshots are .csnap files."""
    def __init__(self, snap, audio):
        super().__init__(daemon=True)
        sys.path.insert(0, os.path.join(HERE, '..', 'core'))
        import u5c; self.u5c = u5c
        self.panel = LivePanel()
        self.m = u5c.Machine(panel_obj=self.panel, verbose=False)
        if snap and os.path.exists(snap): self.m.load(snap)
        else: self.boot_note = 'no snapshot: booting from the firmware'; self.m.boot()
        self.audio = audio; self.held = []; self.cmds = collections.deque(); self.rel = []; self.down_t = {}
        self.stop = False; self.frame = None; self.ratio = 1.0; self.halt = None; self.save_msg = None
    def button(self, name, down): self.cmds.append(('btn', name, down))
    def request_save(self): self.cmds.append(('save',))
    def run(self):
        m = self.m; TPS = self.u5c.TPS; chunk = TPS // 100
        wall0 = time.perf_counter(); virt0 = m.t; last = [wall0, m.t]
        while not self.stop and not m.halt:
            while self.cmds:
                c = self.cmds.popleft()
                if c[0] == 'btn':
                    _, name, down = c
                    if down:
                        self.rel = [r for r in self.rel if r[1] != name]
                        if name not in self.held: self.held.append(name)
                        self.down_t[name] = m.t
                    elif name in self.held:
                        due = self.down_t.get(name, 0) + MIN_HOLD_S * TPS
                        if m.t >= due: self.held.remove(name)
                        else: self.rel.append((due, name))             # a tap shorter than the firmware's sampling: stretch it
                    m.button(self.held[-1] if self.held else None)
                elif c[0] == 'save':
                    self.save_msg = f'snapshot saved ({m.save(SAVE_C)} bytes)'
            if self.rel:
                due = [r for r in self.rel if r[0] <= m.t]
                if due:
                    for r in due:
                        self.rel.remove(r)
                        if r[1] in self.held: self.held.remove(r[1])
                    m.button(self.held[-1] if self.held else None)
            behind = virt0 + (time.perf_counter() - wall0) * TPS - m.t
            if behind > TPS: wall0 = time.perf_counter(); virt0 = m.t; behind = 0     # >1 s late: stop catching up
            if behind <= 0: time.sleep(0.002)
            else: m.run(min(behind, 2 * chunk))
            now = time.perf_counter()
            if now - last[0] >= 1.0: self.ratio = (m.t - last[1]) / TPS / (now - last[0]); last[:] = [now, m.t]
            if m.pcm: self.audio.feed(bytes(m.pcm), m.rate); del m.pcm[:]
            p = self.panel; p.flush()
            if p.frames: self.frame = p.frames[-1]
            p.trim()
        self.halt = m.halt


class App:
    SCALE = 4
    def __init__(self, root, emu, audio):
        self.root, self.emu, self.audio = root, emu, audio
        root.title('YP-U5 emulator'); root.configure(bg='#202020'); root.resizable(False, False)
        w, h = panel.W * self.SCALE, panel.H * self.SCALE
        self.lcd = tk.Label(root, bg='black', bd=6, relief='sunken'); self.lcd.pack(padx=10, pady=(10, 4))
        self.shown = None
        pad = tk.Frame(root, bg='#202020'); pad.pack(pady=6)
        def btn(text, name, r, c, **kw):
            b = tk.Label(pad, text=text, width=6, height=2, bg='#404040', fg='white', relief='raised', bd=3, **kw)
            b.grid(row=r, column=c, padx=3, pady=3)
            b.bind('<ButtonPress-1>', lambda e: (b.config(relief='sunken'), emu.button(name, True)))
            b.bind('<ButtonRelease-1>', lambda e: (b.config(relief='raised'), emu.button(name, False)))
            return b
        btn('...', 'more', 0, 0); btn('▲', 'up', 0, 1); btn('Back', 'back', 0, 2)
        btn('◀', 'left', 1, 0); btn('OK', 'ok', 1, 1); btn('▶', 'right', 1, 2)
        btn('Power', 'power', 2, 0); btn('▼', 'down', 2, 1)
        bar = tk.Frame(root, bg='#202020'); bar.pack(fill='x', padx=10, pady=(2, 8))
        tk.Label(bar, text='Volume', bg='#202020', fg='#bbb').pack(side='left')
        self.vol = tk.Scale(bar, from_=0, to=100, orient='horizontal', length=140, bg='#202020', fg='#bbb',
                            highlightthickness=0, command=lambda v: setattr(audio, 'gain', int(v) / 100))
        self.vol.set(100); self.vol.pack(side='left', padx=6)
        tk.Button(bar, text='Save (F5)', command=emu.request_save).pack(side='right')
        self.status = tk.Label(root, text='', bg='#202020', fg='#9a9', anchor='w', font=('Consolas', 9))
        self.status.pack(fill='x', padx=10, pady=(0, 8))
        for k in KEYS:
            root.bind(f'<KeyPress-{k}>', lambda e, k=k: emu.button(KEYS[k], True))
            root.bind(f'<KeyRelease-{k}>', lambda e, k=k: emu.button(KEYS[k], False))
        root.bind('<F5>', lambda e: emu.request_save())
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.tick()
    def tick(self):
        f = self.emu.frame
        if f is not None and f is not self.shown:
            self.shown = f
            self.img = ImageTk.PhotoImage(panel.to_image(f, self.SCALE)); self.lcd.config(image=self.img)
        e = self.emu
        note = e.save_msg or self.audio.error or ''
        self.status.config(text=f'virtual {e.m.t / INSNS_PER_SEC:7.1f} s   speed {e.ratio * 100:4.0f}%   '
                                f'audio {self.audio.rate or "-"} Hz   {note}' + (f'   HALT: {e.halt}' if e.halt else ''))
        self.root.after(33, self.tick)
    def close(self):
        self.emu.stop = True; self.audio.close(); self.root.destroy()


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if '--py' in sys.argv:                                # the old Python+Unicorn emulator (.snap files)
        snap = args[0] if args else os.path.join(HERE, '..', 'data', 'nowplaying.snap')
        if not os.path.exists(snap): raise SystemExit(f'snapshot not found: {snap}  (make one with u5player.py boot)')
        audio = Audio(); emu = Emulator(snap, audio)
    else:                                                 # the C core (.csnap files; none = boot from the firmware)
        snap = args[0] if args else SAVE_C if os.path.exists(SAVE_C) else DEFAULT_C
        audio = Audio(); emu = CEmulator(snap, audio)
    root = tk.Tk(); App(root, emu, audio); emu.start(); root.mainloop()


if __name__ == '__main__':
    main()
