"""Run the YP-U5 player firmware: boot (or resume a snapshot), press buttons, save screens.

  python u5player.py boot  <snapshot>            boot to the menu (7 s virtual) and save a snapshot
  python u5player.py press <snapshot> KEYS...    resume, press keys in order, save screens

KEYS are ladder steps 0..6 or names once known (see BUTTONS), each optionally
'name*hold_ms' ; 'wait:ms' just lets time pass. Screens go to emu/screens/run/,
and whatever the DAC played to audio.wav there.
Drives are volatile (nothing written to the image files) so a snapshot stays valid.
"""
import os, sys
sys.stdout.reconfigure(encoding='utf-8', errors='backslashreplace')
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
os.environ.setdefault('U5_VOLATILE', '1')
import u5machine as U, storage, rom, panel, snapshot

PLAY = os.path.join(HERE, '..', 'decrypted_157', 'sec2_play.bin')
DATA = os.path.join(HERE, '..', 'data')
# ladder step -> button, worked out from what each step does on screen:
# 3/4 move the name-editor letter and change the volume while playing, 2/1 move the
# character list left/right and rewind on the player, 5 confirms and starts
# playback, 6 leaves the player for the song list. 0 showed no visible effect on
# any screen tried; it is the one key left ('…' / record), not yet confirmed.
BUTTONS = {3: 'up', 4: 'down', 2: 'left', 1: 'right', 5: 'ok', 6: 'back', 0: 'more'}
MS = 100_000            # instructions per virtual millisecond


def make(echo=False):
    m = U.Machine(PLAY, keep_mmu_off=False); m.echo_log = echo
    m.storage = storage.StorageHLE(m, None, os.path.join(DATA, 'u5data.vhd'), state_dir=DATA)
    if not echo: m.storage.note = lambda s: None
    m.rom = rom.RomHLE(m)
    m.devs[U.LCDIF.base].panel = panel.Recorder()
    return m


def save_wav(path, pcm, rate):
    """16-bit stereo PCM as the DAC played it."""
    import wave
    with wave.open(path, 'wb') as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(rate); w.writeframes(bytes(pcm))


def step_of(key):
    if key.isdigit(): return int(key)
    for k, v in BUTTONS.items():
        if v == key: return k
    raise SystemExit(f'unknown key {key!r}; known: {sorted(BUTTONS.values())} or 0..6')


def trace_dnse(m):
    """Log every DNSe mode change and the parameters reaching the DSP library (U5_TRACE_DNSE=1)."""
    import struct
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2
    def regs(uc): return [uc.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2)]
    def setmode(uc, a, s, _):
        r0, r1, r2 = regs(uc)
        try:
            b = m.vread(r2, 32); eq = struct.unpack_from('<7i', b); extra = (b[28], b[29])
        except Exception: eq, extra = '?', '?'
        from unicorn.arm_const import UC_ARM_REG_LR
        print(f'[dnse t={m.t / 1e8:.3f}] SetMode(mode={r0}, force={r1}, p=0x{r2:X}) eq={eq} 3d,bass={extra} lr=0x{uc.reg_read(UC_ARM_REG_LR):X}', flush=True)
    def p3d(uc, a, s, _): print('[dnse]   3D  params', regs(uc), flush=True)
    def pbass(uc, a, s, _): print('[dnse]   Bass params', regs(uc)[:2], flush=True)
    def peq(uc, a, s, _):
        r0 = regs(uc)[0]
        try: eq = struct.unpack('<7i', m.vread(r0, 28))
        except Exception: eq = '?'
        print('[dnse]   EQ  values', eq, flush=True)
    for a, f in ((0x184ADC, setmode), (0x127378, p3d), (0x125ABC, pbass), (0x124470, peq)):
        m.uc.hook_add(UC_HOOK_CODE, f, begin=a, end=a)


def main():
    cmd, snap = sys.argv[1], sys.argv[2]
    if cmd == 'boot':
        # boot completes at ~3.5 s virtual; the first-run setup screen is up by ~4 s
        m = make(echo=True); m.boot(); m.run(700_000_000, heartbeat=100_000_000)
        print('[snapshot]', snapshot.save(m, snap), 'bytes ->', snap)
        return
    m = make(); snapshot.load(m, snap)
    P = m.devs[U.LCDIF.base].panel; L = m.devs[U.LRADC.base]
    if os.environ.get('U5_TRACE_DNSE'): trace_dnse(m)
    out = os.environ.get('U5_RUN_DIR') or os.path.join(HERE, '..', 'screens', 'run')
    os.makedirs(out, exist_ok=True)
    m.run(30 * MS, heartbeat=0); P.flush()
    shots = [('start', P.frames[-1] if P.frames else None)]
    for i, k in enumerate(sys.argv[3:]):
        if k.startswith('wait:'):
            m.run(int(k[5:]) * MS, heartbeat=0)
        else:
            name, _, hold = k.partition('*')
            L.press(step_of(name), m.t + MS, int(hold or 150) * MS)
            m.run((int(hold or 150) + 600) * MS, heartbeat=0)
        P.flush(); shots.append((f'{i + 1:02d}_{k.replace(":", "-").replace("*", "x")}', P.frames[-1] if P.frames else None))
    for name, f in shots:
        if f: panel.to_image(f).save(os.path.join(out, name + '.png'))
    if any(m.pcm):                       # something other than silence reached the DAC
        save_wav(os.path.join(out, 'audio.wav'), m.pcm, m.pcm_rate)
        print(f'[audio] {len(m.pcm) // 4 / m.pcm_rate:.2f} s at {m.pcm_rate} Hz -> audio.wav')
    if os.environ.get('U5_SAVE'):
        print('[snapshot]', snapshot.save(m, os.environ['U5_SAVE']), 'bytes ->', os.environ['U5_SAVE'])
    for t, s in m.log[-8:]: print(f'[fw t={t / 1e8:7.3f}s] {s}')
    print('halt:', m.halt, ' t:', m.t, ' screens ->', os.path.abspath(out))


if __name__ == '__main__':
    main()
