"""Boot the YP-U5 player firmware on the C machine (core/build/u5core.dll) and drive it with buttons.

  python -I boot_c.py [seconds] [--quiet] [--load FILE] [--save FILE] [KEY ...]

KEY = up/down/left/right/ok/back/more (optionally name*hold_ms) or wait:ms; a screenshot is saved after each.
With --load the snapshot replaces the boot (seconds is then how long to run before the keys).
Drives are volatile. Screens go to emu/screens/c_boot/, audio (if any) to audio.wav there.
"""
import os, sys, time, wave
sys.stdout.reconfigure(encoding='utf-8', errors='backslashreplace')
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..')))
import u5c, panel
from u5c import TPS, MS, EMU


def main():
    argv = sys.argv[1:]; opts = {}
    for o in ('--load', '--save'):
        if o in argv: i = argv.index(o); opts[o] = argv[i + 1]; del argv[i:i + 2]
    args = [a for a in argv if not a.startswith('--')]
    secs = float(args[0]) if args else 7.0
    out = os.path.join(EMU, 'screens', 'c_boot'); os.makedirs(out, exist_ok=True)
    m = u5c.Machine(echo='--quiet' not in argv)
    if '--load' in opts:
        print('loaded snapshot', m.load(opts['--load']), 'bytes')
    else:
        print('boot ->', m.boot(), m.halt)
    t0 = time.perf_counter(); end = m.t + secs * TPS
    while m.t < end and not m.halt: m.run(TPS // 2)
    wall = time.perf_counter() - t0
    m.panel.flush()
    for i, k in enumerate(args[1:]):
        if k.startswith('wait:'): m.run(int(k[5:]) * MS)
        else:
            name, _, hold = k.partition('*'); hold = int(hold or 150)
            m.press(name, hold); m.run((hold + 700) * MS)
        m.panel.flush()
        if m.panel.frames: panel.to_image(m.panel.frames[-1]).save(os.path.join(out, f'{i + 1:02d}_{k.replace(":", "-").replace("*", "x")}.png'))
    print(f'virtual {m.t / TPS:.3f}s; first {secs:g}s in {wall:.2f}s wall ({secs / wall * 100:.0f}% of real time); halt={m.halt}')
    print('stats', m.stats(), 'writes', m.writes, 'irq28', m.lib.u5m_irq_count(m.m, 28))
    if m.panel.frames:
        panel.to_image(m.panel.frames[-1]).save(os.path.join(out, 'final.png')); print('frames', len(m.panel.frames), '->', out)
    if any(m.pcm):
        with wave.open(os.path.join(out, 'audio.wav'), 'wb') as w:
            w.setnchannels(2); w.setsampwidth(2); w.setframerate(m.rate); w.writeframes(bytes(m.pcm))
        print('audio', len(m.pcm) // 4 / m.rate, 's')
    if '--save' in opts:
        print('saved', m.save(opts['--save']), 'bytes ->', opts['--save'])


if __name__ == '__main__':
    main()
