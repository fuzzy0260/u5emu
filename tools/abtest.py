import subprocess, sys, os, shutil
py, P, D, tag = sys.argv[1:5]
env = dict(os.environ)
if tag == 'py': env['U5_ROM_PY'] = '1'
snap = os.path.join(D, f'ab_{tag}.snap')
subprocess.run([py, '-I', '-u', P, 'boot', snap], env=env, capture_output=True)
env['U5_RUN_DIR'] = os.path.join(D, '..', 'screens', 'ab_' + tag)
r = subprocess.run([py, '-I', '-u', P, 'press', snap, 'wait:1000', 'wait:1000', 'ok', 'wait:1500', 'ok', 'wait:2500', 'ok', 'wait:2500'], env=env, capture_output=True, text=True, encoding='utf-8', errors='replace')
print(tag, r.stdout[-300:])

