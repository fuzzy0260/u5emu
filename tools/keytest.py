import subprocess, sys, os, shutil, glob
py, P = sys.argv[1], sys.argv[2]
b = r"E:\00_WORKS\AI\U5\emu\screens"; run = os.path.join(b, 'run'); D = r"E:\00_WORKS\AI\U5\emu\data"
def go(snap, keys, tag, save=None):
    for f in glob.glob(os.path.join(run, '*.png')): os.remove(f)
    env = dict(os.environ)
    if save: env['U5_SAVE'] = save
    r = subprocess.run([py, '-I', '-u', P, 'press', snap] + keys, capture_output=True, text=True, env=env, encoding='utf-8', errors='replace')
    out = os.path.join(b, 'np_' + tag); shutil.rmtree(out, ignore_errors=True); shutil.copytree(run, out)
    print(tag, [l for l in r.stdout.splitlines() if 'halt' in l or 'snapshot]' in l or 'Error' in l][-2:], r.stderr[-300:])
go(os.path.join(D, 'menu.snap'), ['wait:300', '5', 'wait:1500', '5', 'wait:2500', '4', 'wait:5000'], 'setup', os.path.join(D, 'player.snap'))
for k in sys.argv[3:]:
    go(os.path.join(D, 'player.snap'), [k, 'wait:1500'], k.replace('*', 'x'))
