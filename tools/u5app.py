"""YP-U5 player emulator: the everyday program. It powers the player on from the firmware (no snapshot),
so the first run walks through the player's own first-time setup, and everything the player writes
(settings, name, play queue, music database) is kept in a profile folder for the next run.

  python u5app.py [--profile DIR] [--quiet]   default profile: emu/profile  (or the U5_PROFILE variable)
  The emulator and firmware log is printed to this console; --quiet turns it off.

Keys:  arrows = up/down/left/right    Enter or Space = OK    Esc or Backspace = back
       M or Tab = "..."/record        (hold a key to hold the button: a long press is a different command)
Menu:  File > Power cycle (cold boot from the firmware) / Factory reset (erase the profile) / Quit

The image files (emu/data/*.bin, u5data.vhd) are never modified. The profile folder holds the sectors the
player changed (drive<N>.ovl) and a snapshot (resume.csnap): on the next start the player continues exactly
where you left it, like a suspended device. It is saved every minute and on quit. A power cycle boots the
firmware from scratch on the saved drives (the player then shows its first-time setup again, see NOTES.md).
"""
import os, sys, time, threading, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, '..', 'core'))
import tkinter as tk
from tkinter import messagebox
from PIL import ImageTk
import u5gui, u5c, panel

AUTOSAVE_S = 60.0


class Device(threading.Thread):
    """The player: owns the C machine on its own thread, paced to the wall clock."""
    def __init__(self, profile, audio, log=False):
        super().__init__(daemon=True)
        self.profile, self.audio, self.log = profile, audio, log
        self.panel = u5gui.LivePanel(); self.m = None
        self.cmds = collections.deque(); self.held = []; self.rel = []; self.down_t = {}
        self.stop = False; self.frame = None; self.ratio = 1.0; self.halt = None
        self.saved_at = None; self.booting = True
        self._power_on(resume=True)

    # called from the GUI thread, applied by the device thread between steps
    def button(self, name, down): self.cmds.append(('btn', name, down))
    def restart(self): self.cmds.append(('restart',))
    def factory_reset(self): self.cmds.append(('reset',))

    RESUME = 'resume.csnap'

    def _path(self, name): return os.path.join(self.profile, name)

    def _power_on(self, reset=False, resume=False):
        """Cold boot from the firmware, or (resume=True) continue exactly where the last session ended."""
        if self.m:
            if not reset: self._save()
            self.m.close()
        for n in os.listdir(self.profile) if os.path.isdir(self.profile) else []:
            if n.endswith('.tmp') or (reset and (n.endswith('.ovl') or n == self.RESUME)) or (not resume and n == self.RESUME):
                os.remove(self._path(n))
        self.m = u5c.Machine(panel_obj=self.panel, echo=self.log, verbose=self.log)
        self.m.load_overlays(self.profile)
        resumed = False
        if resume and os.path.exists(self._path(self.RESUME)):
            try: self.m.load(self._path(self.RESUME)); resumed = True
            except Exception as e:
                print('resume failed, cold boot instead:', e, file=sys.stderr)
                self.m.close(); self.m = u5c.Machine(panel_obj=self.panel, echo=self.log, verbose=self.log); self.m.load_overlays(self.profile)
        if not resumed and self.m.boot(): self.halt = self.m.halt or 'boot failed'
        self.held = []; self.rel = []; self.down_t = {}; self.booting = not resumed; self.audio.flush()
        self.wall0 = time.perf_counter(); self.virt0 = self.m.t
        self.last = [self.wall0, self.m.t]; self.next_save = self.wall0 + AUTOSAVE_S

    def _save(self):
        """Profile = the sectors the player changed + a snapshot to resume from. Written to .tmp first, then renamed."""
        m = self.m
        m.save_overlays(self.profile)
        if not m.halt:
            tmp = self._path(self.RESUME + '.tmp'); m.save(tmp); os.replace(tmp, self._path(self.RESUME))
        self.saved_at = time.time()

    def run(self):
        TPS = u5c.TPS; chunk = TPS // 100
        while not self.stop:
            self._drain()                      # may replace the machine (restart / factory reset): read it afterwards
            if self.stop: break
            m = self.m
            if m.halt: self.halt = m.halt; time.sleep(0.05); continue
            now = time.perf_counter()
            behind = self.virt0 + (now - self.wall0) * TPS - m.t
            if behind > TPS: self.wall0 = now; self.virt0 = m.t; behind = 0        # over 1 s late: stop catching up
            if self.rel:
                due = [r for r in self.rel if r[0] <= m.t]
                if due:
                    for r in due:
                        self.rel.remove(r)
                        if r[1] in self.held: self.held.remove(r[1])
                    m.button(self.held[-1] if self.held else None)
            if behind <= 0: time.sleep(0.002)
            else: m.run(min(behind, 2 * chunk))
            now = time.perf_counter()
            if now - self.last[0] >= 1.0: self.ratio = (m.t - self.last[1]) / TPS / (now - self.last[0]); self.last[:] = [now, m.t]
            if now >= self.next_save: self._save(); self.next_save = now + AUTOSAVE_S
            if m.t > 5 * TPS: self.booting = False
            if m.pcm: self.audio.feed(bytes(m.pcm), m.rate); del m.pcm[:]
            p = self.panel; p.flush()
            if p.frames: self.frame = p.frames[-1]
            p.trim()

    def _drain(self):
        while self.cmds:
            c = self.cmds.popleft()
            if c[0] == 'btn':
                _, name, down = c
                m = self.m
                if down:
                    self.rel = [r for r in self.rel if r[1] != name]
                    if name not in self.held: self.held.append(name)
                    self.down_t[name] = m.t
                elif name in self.held:
                    due = self.down_t.get(name, 0) + u5gui.MIN_HOLD_S * u5c.TPS
                    if m.t >= due: self.held.remove(name)
                    else: self.rel.append((due, name))             # a tap shorter than the firmware's sampling: stretch it
                m.button(self.held[-1] if self.held else None)
            elif c[0] == 'restart': self._power_on(); self.halt = None
            elif c[0] == 'reset': self._power_on(reset=True); self.halt = None

    def shutdown(self):
        """Stop the thread, then write the profile. Call from the GUI thread."""
        self.stop = True; self.join(timeout=60)         # a cold boot in progress can take a few seconds to return
        if self.is_alive(): return                        # never free the machine under a running thread
        if self.m:
            self._save(); self.m.close(); self.m = None


class App:
    SCALE = 4
    def __init__(self, root, dev, audio):
        self.root, self.dev, self.audio = root, dev, audio
        root.title('YP-U5'); root.configure(bg='#202020'); root.resizable(False, False)
        menu = tk.Menu(root); fm = tk.Menu(menu, tearoff=0)
        fm.add_command(label='Power cycle (cold boot from the firmware)', command=dev.restart)
        fm.add_command(label='Factory reset...', command=self.factory_reset)
        fm.add_separator(); fm.add_command(label='Quit', command=self.close)
        menu.add_cascade(label='File', menu=fm)
        hm = tk.Menu(menu, tearoff=0); hm.add_command(label='Keys', command=self.show_keys)
        menu.add_cascade(label='Help', menu=hm); root.config(menu=menu)
        self.lcd = tk.Label(root, bg='black', bd=6, relief='sunken'); self.lcd.pack(padx=10, pady=(10, 4))
        self.shown = None
        pad = tk.Frame(root, bg='#202020'); pad.pack(pady=6)
        def btn(text, name, r, c):
            b = tk.Label(pad, text=text, width=6, height=2, bg='#404040', fg='white', relief='raised', bd=3)
            b.grid(row=r, column=c, padx=3, pady=3)
            b.bind('<ButtonPress-1>', lambda e: (b.config(relief='sunken'), dev.button(name, True)))
            b.bind('<ButtonRelease-1>', lambda e: (b.config(relief='raised'), dev.button(name, False)))
        btn('...', 'more', 0, 0); btn('▲', 'up', 0, 1); btn('Back', 'back', 0, 2)
        btn('◀', 'left', 1, 0); btn('OK', 'ok', 1, 1); btn('▶', 'right', 1, 2)
        btn('▼', 'down', 2, 1)
        bar = tk.Frame(root, bg='#202020'); bar.pack(fill='x', padx=10, pady=(2, 4))
        tk.Label(bar, text='Volume', bg='#202020', fg='#bbb').pack(side='left')
        self.vol = tk.Scale(bar, from_=0, to=100, orient='horizontal', length=160, bg='#202020', fg='#bbb',
                            highlightthickness=0, command=lambda v: setattr(audio, 'gain', int(v) / 100))
        self.vol.set(50); self.vol.pack(side='left', padx=6)
        self.status = tk.Label(root, text='', bg='#202020', fg='#9a9', anchor='w', font=('Consolas', 9))
        self.status.pack(fill='x', padx=10, pady=(0, 8))
        for k in u5gui.KEYS:
            root.bind(f'<KeyPress-{k}>', lambda e, k=k: dev.button(u5gui.KEYS[k], True))
            root.bind(f'<KeyRelease-{k}>', lambda e, k=k: dev.button(u5gui.KEYS[k], False))
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.tick()

    def factory_reset(self):
        if messagebox.askyesno('Factory reset', 'Erase everything the player stored (settings, name, play queue, '
                               'music database) and start from the first-time setup?\n\nYour music files are not touched.'):
            self.dev.factory_reset()

    def show_keys(self):
        messagebox.showinfo('Keys', 'Arrow keys: up / down / left / right\nEnter or Space: OK\nEsc or Backspace: back\n'
                            'M or Tab: ... / record\n\nHold a key to hold the button (long press).')

    def tick(self):
        d = self.dev; f = d.frame
        if f is not None and f is not self.shown:
            self.shown = f
            self.img = ImageTk.PhotoImage(panel.to_image(f, self.SCALE)); self.lcd.config(image=self.img)
        if d.halt: s = f'STOPPED: {d.halt}   (File > Restart)'
        elif d.booting: s = 'starting up...'
        else:
            saved = time.strftime('%H:%M:%S', time.localtime(d.saved_at)) if d.saved_at else 'not yet'
            s = f'speed {d.ratio * 100:3.0f}%   audio {self.audio.rate or "-"} Hz   profile saved {saved}'
        if self.audio.error: s += '   ' + self.audio.error
        self.status.config(text=s)
        self.root.after(33, self.tick)

    def close(self):
        self.dev.shutdown(); self.audio.close(); self.root.destroy()


def main():
    profile = os.environ.get('U5_PROFILE') or os.path.join(HERE, '..', 'profile')
    if '--profile' in sys.argv: profile = sys.argv[sys.argv.index('--profile') + 1]
    profile = os.path.abspath(profile); os.makedirs(profile, exist_ok=True)
    if not os.path.exists(u5c.DLL): raise SystemExit(f'C core not built: {u5c.DLL}  (run core\\build.bat)')
    audio = u5gui.Audio(); dev = Device(profile, audio, log='--quiet' not in sys.argv)
    root = tk.Tk(); App(root, dev, audio); dev.start(); root.mainloop()


if __name__ == '__main__':
    main()
