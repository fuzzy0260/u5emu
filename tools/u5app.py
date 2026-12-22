"""YP-U5 player emulator: the everyday program. It powers the player on from the firmware (no snapshot),
so the first run walks through the player's own first-time setup, and everything the player writes
(settings, name, play queue, music database) is kept in a profile folder for the next run.

  python u5app.py [--profile DIR] [--quiet]   default profile: emu/profile  (or the U5_PROFILE variable)
  --music DIR   use this folder of the PC as the player's drive (Music, Playlists, Recorded Files...); remembered in
                the profile. --music vhd goes back to emu/data/u5data.vhd. Also in the menu: File > Music folder.
  The emulator and firmware log is printed to this console; --quiet turns it off.

Keys:  arrows = up/down/left/right    Enter or Space = OK    Esc or Backspace = back
       M or Tab = "..." (hold = record)   P = power (tap = lock, hold 3 s = off, tap when off = on)
       (hold a key to hold the button: a long press is a different command)
Menu:  File > Power cycle (switch the player off, then on) / Factory reset (erase the profile) / Quit

The image files (emu/data/*.bin, u5data.vhd) are never modified. The profile folder holds the sectors the
player changed (drive<N>.ovl) and a snapshot (resume.csnap): on the next start the player continues exactly
where you left it, like a suspended device. It is saved every minute and on quit. Switching the player off
with its power button makes the firmware save its own settings; the clock and the battery-backed registers go
to power.json, resume.csnap is removed, and the next start is a normal power-on.
With a music folder, files are read from the folder itself; recordings, playlists and deletions made on the player are
put into it (deleted files are moved to <profile>/trash). Files added on the PC appear after the player is switched off
and on; if they changed while the program was closed, that is done automatically at the next start.
Recording uses the PC's default microphone, opened only while the player records.
"""
import os, sys, json, time, threading, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE); sys.path.insert(0, os.path.join(HERE, '..', 'core'))
import tkinter as tk
from tkinter import messagebox, filedialog
from PIL import ImageTk
import u5gui, u5c, panel
from u5folder import Folder

AUTOSAVE_S = 60.0
OFF = b'POWER OFF'; RESET = b'RESET'
BLANK = bytes(panel.FRAME)
CLEAN_OFF = 1 << 28            # RTC persistent register 1: the player was switched off properly


class Device(threading.Thread):
    """The player: owns the C machine on its own thread, paced to the wall clock."""
    def __init__(self, profile, audio, log=False, music=False):
        """music: folder to use as the player's drive, None = the VHD, False = as before"""
        super().__init__(daemon=True)
        self.profile, self.audio, self.log = profile, audio, log
        self.panel = u5gui.LivePanel(); self.m = None
        self.cmds = collections.deque(); self.held = []; self.rel = []; self.down_t = {}
        self.stop = False; self.frame = None; self.ratio = 1.0; self.halt = None
        self.saved_at = None; self.booting = True; self.off = False; self.ignore = None; self.cycle = None
        self.mic = u5gui.Mic(); self.track = None; self.next_track = 0.0
        self.folder = None; self.note = ''; self.music = None
        try:
            with open(self._path(self.SETTINGS), encoding='utf-8') as f: self.music = json.load(f).get('music')
        except (OSError, ValueError, AttributeError): pass
        self.want = self.music if music is False else music and os.path.abspath(music)
        self._power_on(resume=True)

    # called from the GUI thread, applied by the device thread between steps
    def button(self, name, down): self.cmds.append(('btn', name, down))
    def restart(self): self.cmds.append(('restart',))
    def factory_reset(self): self.cmds.append(('reset',))
    def set_music(self, path): self.cmds.append(('music', path))

    RESUME = 'resume.csnap'; POWER = 'power.json'; SETTINGS = 'settings.json'; DISK = 'folder.disk'

    def _path(self, name): return os.path.join(self.profile, name)

    def _power_on(self, reset=False, resume=False):
        """Cold boot from the firmware, or (resume=True) continue exactly where the last session ended."""
        if self.m:
            if not reset: self._save()
            self.m.close()
        for n in os.listdir(self.profile) if os.path.isdir(self.profile) else []:
            if n.endswith('.tmp') or (reset and (n.endswith('.ovl') or n in (self.RESUME, self.POWER))) or (not resume and n == self.RESUME):
                os.remove(self._path(n))
        snap = resume and os.path.exists(self._path(self.RESUME))
        stale = self._open_music(cold=not snap)
        self.m = self._machine(); resumed = False
        if snap:
            try: self.m.load(self._path(self.RESUME)); resumed = True
            except Exception as e:
                print('resume failed, cold boot instead:', e, file=sys.stderr)
                self.m.close(); stale = self._open_music(cold=True); self.m = self._machine()
        self.halt = None; self.off = False; self.cycle = None; self.pressed = False; self.resumed = resumed
        if not resumed:
            self._load_power()
            if self.m.boot(): self.halt = self.m.halt or 'boot failed'
        self.m.mic = self.mic.read
        if resumed: self.frame = self._saved_screen() or self.frame       # a still screen is not drawn again by the firmware
        elif self.frame is None: self.frame = BLANK
        self.held = []; self.rel = []; self.down_t = {}; self.booting = not resumed; self.audio.flush()
        self.wall0 = time.perf_counter(); self.virt0 = self.m.t
        self.last = [self.wall0, self.m.t]; self.next_save = self.wall0 + AUTOSAVE_S; self.written = [0, self.wall0, False]
        if resumed and stale: self._cycle()              # the music changed: let the firmware save its settings, then start afresh

    def _machine(self):
        m = u5c.Machine(panel_obj=self.panel, echo=self.log, verbose=self.log, folder=self.folder); m.load_overlays(self.profile); return m

    def _cycle(self):
        """Hold the power button as a user would, then switch on again."""
        self.held = ['power']; self.rel = [(self.m.t + int(3.5 * u5c.TPS), 'power')]
        self.cycle = self.m.t + 12 * u5c.TPS; self.m.button('power')

    # ---- the PC folder used as the player's drive
    def _open_music(self, cold):
        """Open the drive. cold: the player starts afresh, so take over a new choice of folder and all changes in it.
        Otherwise the drive must stay as the snapshot knows it: returns True when it is out of date."""
        self.note = ''; self.rescan = False
        if cold and self.want != self.music:
            self.rescan = True; self._forget_disk(); self.music = self.want
            tmp = self._path(self.SETTINGS + '.tmp')
            with open(tmp, 'w', encoding='utf-8') as f: json.dump({'music': self.music}, f, ensure_ascii=False)
            os.replace(tmp, self._path(self.SETTINGS))
        if self.folder and not (cold and self.music): self.folder.close(); self.folder = None
        if not self.music: return self.want != self.music
        if not os.path.isdir(self.music):                  # a removed USB disk, say: keep the player's own data, show an empty drive
            if self.folder: self.folder.close()
            self.folder = Folder(u5c.DLL, self.music, self._path('trash')); self.note = 'music folder not found'; return not cold
        if not self.folder:
            state = None
            try:
                with open(self._path(self.DISK), 'rb') as f: state = f.read()
            except OSError: pass
            self.folder = Folder(u5c.DLL, self.music, self._path('trash'), state, Folder.size_for(self.music))
        if not cold: return self.want != self.music or self.folder.fresh or self.folder.sync(dry=True) != 0
        r = self.folder.commit() if not self.folder.fresh else 0
        n = -1 if r in (-1, -3) else self.folder.sync(); self.rescan |= n != 0
        if n < 0:        # damaged, wiped or full: build a new drive from the folder
            self.folder.close(); self.folder = Folder(u5c.DLL, self.music, self._path('trash'), None, Folder.size_for(self.music))
            if self.folder.sync() < 0: self.note = 'the music folder is too big'
        self.folder.fresh = False
        return False

    def _forget_disk(self):
        if self.folder: self.folder.close(); self.folder = None
        for n in (self.DISK, 'drive0.ovl'):
            if os.path.exists(self._path(n)): os.remove(self._path(n))

    def _commit(self):
        """Put what the player wrote into the folder."""
        if not self.folder or not os.path.isdir(self.music): return
        r = self.folder.commit()
        if r > 0 and self.log: print(f'[folder] {r} change(s) written to {self.music}', flush=True)
        self.note = {-2: 'cannot write to the music folder', -3: 'the player erased its drive; the music folder was left alone'}.get(r, '')

    def _watch_folder(self, now):
        n = self.m.writes.get(0, 0); w = self.written
        if n != w[0]: w[:] = [n, now, True]
        elif w[2] and now - w[1] > 2: w[2] = False; self._commit()

    def _load_power(self):
        """What the battery keeps alive while the player is off: the clock and the RTC's persistent registers."""
        try:
            with open(self._path(self.POWER)) as f: d = json.load(f)
            regs = [int(v) & 0xFFFFFFFF for v in d['persistent']]; rtc = int(d['rtc']) + max(0, int(time.time() - d['host_time']))
        except (OSError, ValueError, KeyError, TypeError): return
        if self.rescan and len(regs) > 1: regs[1] &= ~CLEAN_OFF        # makes the firmware check its disks and rebuild the music list
        for i, v in enumerate(regs[:6]): self.m.lib.u5m_set_persistent(self.m.m, i, v)
        self.m.lib.u5m_set_rtc(self.m.m, rtc & 0xFFFFFFFF)

    def _track(self):
        """What is playing, as a plain dict for the GUI thread (None = nothing loaded)."""
        t = self.m.track()
        if not t or t.state == 0: return None
        title, artist = t.text('title'), t.text('artist')
        name = (f'{artist} - {title}' if artist else title) if title else os.path.splitext(t.text('file'))[0]
        return dict(state=t.STATES.get(t.state, 'busy'), name=name, title=title, artist=artist, album=t.text('album'), file=t.text('file'),
                    elapsed=t.elapsed_ms / 1000, total=t.total_ms / 1000, index=t.index, count=t.count)

    def _saved_screen(self):
        try:
            with open(self._path(self.POWER)) as f: b = bytes.fromhex(json.load(f)['screen'])
            return b if len(b) == panel.FRAME else BLANK
        except (OSError, ValueError, KeyError, TypeError): return BLANK

    def _save_power(self):
        L, m = self.m.lib, self.m.m; tmp = self._path(self.POWER + '.tmp')
        with open(tmp, 'w') as f:
            json.dump({'persistent': [L.u5m_get_persistent(m, i) for i in range(6)], 'rtc': L.u5m_get_rtc(m), 'host_time': time.time(),
                       'screen': (self.frame or BLANK).hex()}, f)
        os.replace(tmp, self._path(self.POWER))

    def _switched_off(self):
        """The firmware cut its own power: keep what a real player keeps, and show a dark screen."""
        cycle = self.cycle or self.m.halt == RESET         # RESET: the firmware restarts itself (after tidying the music list)
        self.off = True; self.cycle = None; self.booting = False; self.held = []; self.rel = []
        self._save()
        if os.path.exists(self._path(self.RESUME)): os.remove(self._path(self.RESUME))
        self.track = None; self.audio.flush(); self.mic.close(); self.panel.frames.clear(); self.panel.runs.clear(); self.frame = BLANK
        # a session that was saved while switching itself off: the user has just started the program, so switch on
        if cycle or (self.resumed and not self.pressed and self.m.t - self.virt0 < 5 * u5c.TPS): self._power_on()

    def _save(self):
        """Profile = the sectors the player changed + a snapshot to resume from. Written to .tmp first, then renamed."""
        m = self.m
        if self.folder and self.note != 'music folder not found':
            self._commit(); tmp = self._path(self.DISK + '.tmp')
            with open(tmp, 'wb') as f: f.write(self.folder.state())
            os.replace(tmp, self._path(self.DISK))
        m.save_overlays(self.profile); self._save_power()
        if not m.halt:
            tmp = self._path(self.RESUME + '.tmp'); m.save(tmp); os.replace(tmp, self._path(self.RESUME))
        self.saved_at = time.time()

    def run(self):
        TPS = u5c.TPS; chunk = TPS // 100
        while not self.stop:
            self._drain()                      # may replace the machine (restart / factory reset): read it afterwards
            if self.stop: break
            m = self.m
            if m.halt:
                if m.halt in (OFF, RESET) and not self.off: self._switched_off()
                elif m.halt not in (OFF, RESET): self.halt = m.halt
                time.sleep(0.02); continue
            if self.cycle and m.t > self.cycle: self._power_on(); continue          # it did not switch off by itself: pull the plug
            now = time.perf_counter()
            behind = self.virt0 + (now - self.wall0) * TPS - m.t
            # Late: stop catching up. The start-up disk checks run far slower than real time; catching up after
            # them would play the splash screen at several times its speed, so allow almost nothing while booting.
            if behind > (TPS // 20 if self.booting else TPS): self.wall0 = now; self.virt0 = m.t; behind = 0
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
            if m.t > 8 * TPS: self.booting = False
            self.mic.idle()
            if self.folder: self._watch_folder(now)
            if now >= self.next_track: self.track = self._track(); self.next_track = now + 0.2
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
                if self.ignore == name:                                # still the press that switched the player on (keys auto-repeat)
                    if not down: self.ignore = None
                    continue
                if self.off:
                    if name == 'power' and down: self.ignore = name; self._power_on()
                    continue
                self.pressed = True
                if down:
                    self.rel = [r for r in self.rel if r[1] != name]
                    if name not in self.held: self.held.append(name)
                    self.down_t[name] = m.t
                elif name in self.held:
                    due = self.down_t.get(name, 0) + u5gui.MIN_HOLD_S * u5c.TPS
                    if m.t >= due: self.held.remove(name)
                    else: self.rel.append((due, name))             # a tap shorter than the firmware's sampling: stretch it
                m.button(self.held[-1] if self.held else None)
            elif c[0] == 'restart':
                if self.off or self.m.halt: self._power_on()
                elif not self.cycle: self._cycle()
            elif c[0] == 'music':
                self.want = c[1] and os.path.abspath(c[1])
                if not (self.off or self.m.halt or self.cycle): self._cycle()           # otherwise taken over at the next switch-on
            elif c[0] == 'reset': self._power_on(reset=True)

    def shutdown(self):
        """Stop the thread, then write the profile. Call from the GUI thread."""
        self.stop = True; self.join(timeout=60)         # a cold boot in progress can take a few seconds to return
        if self.is_alive(): return                        # never free the machine under a running thread
        if self.m:
            if not self.off: self._save()
            self.mic.close(); self.m.close(); self.m = None
            if self.folder: self.folder.close(); self.folder = None


class App:
    SCALE = 4
    def __init__(self, root, dev, audio):
        self.root, self.dev, self.audio = root, dev, audio
        self.head = 'YP-U5'; root.title(self.head); root.configure(bg='#202020'); root.resizable(False, False)
        menu = tk.Menu(root); fm = tk.Menu(menu, tearoff=0)
        fm.add_command(label='Power cycle (off, then on)', command=dev.restart)
        fm.add_command(label='Music folder...', command=self.pick_music)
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
        btn('Power', 'power', 2, 0); btn('▼', 'down', 2, 1)
        bar = tk.Frame(root, bg='#202020'); bar.pack(fill='x', padx=10, pady=(2, 4))
        tk.Label(bar, text='Volume', bg='#202020', fg='#bbb').pack(side='left')
        self.vol = tk.Scale(bar, from_=0, to=100, orient='horizontal', length=160, bg='#202020', fg='#bbb',
                            highlightthickness=0, command=lambda v: setattr(audio, 'gain', int(v) / 100))
        self.vol.set(100); self.vol.pack(side='left', padx=6)
        self.song = tk.Label(root, text='', bg='#202020', fg='#ddd', anchor='w'); self.song.pack(fill='x', padx=10)
        self.status = tk.Label(root, text='', bg='#202020', fg='#9a9', anchor='w', font=('Consolas', 9))
        self.status.pack(fill='x', padx=10, pady=(0, 8))
        for k in u5gui.KEYS:
            root.bind(f'<KeyPress-{k}>', lambda e, k=k: dev.button(u5gui.KEYS[k], True))
            root.bind(f'<KeyRelease-{k}>', lambda e, k=k: dev.button(u5gui.KEYS[k], False))
        root.protocol('WM_DELETE_WINDOW', self.close)
        self.tick()

    def pick_music(self):
        d = filedialog.askdirectory(title="Folder to use as the player's drive (it holds Music, Playlists, ...)", initialdir=self.dev.music or None, mustexist=True)
        if d and messagebox.askokcancel('Music folder', f'{d}\n\nThe player will be switched off and on. It will add its own files to this folder '
                                        '(System, Recorded Files, Playlists). Files deleted on the player are moved to the trash folder of the profile.'):
            self.dev.set_music(d)

    def factory_reset(self):
        if messagebox.askyesno('Factory reset', 'Erase everything the player stored (settings, name, play queue, '
                               'music database) and start from the first-time setup?\n\nYour music files are not touched.'):
            self.dev.factory_reset()

    def show_keys(self):
        messagebox.showinfo('Keys', 'Arrow keys: up / down / left / right\nEnter or Space: OK\nEsc or Backspace: back\n'
                            'M or Tab: ... (hold: record)\nP: power (tap: lock, hold 3 s: off, tap when off: on)\n\nHold a key to hold the button (long press).')

    def tick(self):
        d = self.dev; f = d.frame
        if f is not None and f is not self.shown:
            self.shown = f
            self.img = ImageTk.PhotoImage(panel.to_image(f, self.SCALE)); self.lcd.config(image=self.img)
        if d.halt: s = f'STOPPED: {d.halt}   (File > Power cycle)'
        elif d.off: s = 'switched off - press Power (P) to switch on'
        elif d.booting: s = 'starting up...'
        else:
            saved = time.strftime('%H:%M:%S', time.localtime(d.saved_at)) if d.saved_at else 'not yet'
            s = f'speed {d.ratio * 100:3.0f}%   audio {self.audio.rate or "-"} Hz   profile saved {saved}'
        if d.note: s += '   ' + d.note
        if self.audio.error: s += '   ' + self.audio.error
        self.status.config(text=s)
        t = d.track; head = 'YP-U5'; song = ''
        if t:
            clock = lambda v: f'{int(v) // 60}:{int(v) % 60:02d}'
            head = f"{'▶' if t['state'] == 'playing' else 'Ⅱ'} {t['name']} - YP-U5"; name = t['name'] if len(t['name']) <= 34 else t['name'][:33] + '…'
            song = f"{name}   {clock(t['elapsed'])} / {clock(t['total'])}  (-{clock(max(0, t['total'] - t['elapsed']))})"
        if head != self.head: self.head = head; self.root.title(head)
        if self.song.cget('text') != song: self.song.config(text=song)
        self.root.after(33, self.tick)

    def close(self):
        self.dev.shutdown(); self.audio.close(); self.root.destroy()


def main():
    profile = os.environ.get('U5_PROFILE') or os.path.join(HERE, '..', 'profile')
    if '--profile' in sys.argv: profile = sys.argv[sys.argv.index('--profile') + 1]
    music = False
    if '--music' in sys.argv:
        music = sys.argv[sys.argv.index('--music') + 1]
        if music.lower() == 'vhd': music = None
        elif not os.path.isdir(music): raise SystemExit(f'no such folder: {music}')
    profile = os.path.abspath(profile); os.makedirs(profile, exist_ok=True)
    if not os.path.exists(u5c.DLL): raise SystemExit(f'C core not built: {u5c.DLL}  (run core\\build.bat)')
    audio = u5gui.Audio(); dev = Device(profile, audio, log='--quiet' not in sys.argv, music=music)
    root = tk.Tk(); App(root, dev, audio); dev.start(); root.mainloop()


if __name__ == '__main__':
    main()
