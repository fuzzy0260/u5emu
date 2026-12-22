"""Make build/layout.h, build/app.rc and build/app.ico from design/assets. Called by build.bat."""
import json, os
from PIL import Image
HERE = os.path.dirname(os.path.abspath(__file__)); A = os.path.join(HERE, '..', 'design', 'assets'); B = os.path.join(HERE, 'build'); os.makedirs(B, exist_ok=True)
J = json.load(open(os.path.join(A, 'layout.json'), encoding='utf-8')); USE = ['x2', 'x3', 'x4']
first = ['shadow', 'body', 'side_top', 'side_bottom', 'ring']; pressed = sorted({b['pressed'][:-4] for b in J['scales']['x2']['buttons'].values()}); names = first + pressed + ['glare', 'button_map']
h = ['/* made by gen.py */', 'enum { ' + ', '.join('L_' + ('MAP' if n == 'button_map' else n.upper()) for n in names) + ', NLAYER };', 'struct Layer { int x, y, w, h; };',
     'struct Scale { int dot, res, w, h; Layer body, screen, layer[NLAYER]; };', 'struct Button { int code, layer; };', f"static const unsigned LIT = 0x{J['colors']['lit'][1:]};", f'static const int NSCALES = {len(USE)};', 'static const Scale SCALES[NSCALES] = {']
V = open(os.path.join(HERE, '..', 'VERSION')).read().strip(); N = ','.join((V.split('.') + ['0'] * 4)[:4]); h.insert(1, f'#define VERSION L"{V}"')
rc = ['#include "../resource.h"', 'IDI_APP ICON "app.ico"', '1 24 "../app.manifest"']; box = lambda o: '{ %d, %d, %d, %d }' % (o['x'], o['y'], o['w'], o['h'])
for k in USE:
    s = J['scales'][k]; c = s['canvas']; res = 1000 * s['screen']['pixel']; full = dict(x=0, y=0, w=c['w'], h=c['h'])
    h.append(f"    {{ {s['screen']['pixel']}, {res}, {c['w']}, {c['h']}, {box(s['body'])}, {box(s['screen'])}, {{ " + ', '.join(box(full if n == 'button_map' else s['layers'][n + '.png']) for n in names) + ' } },')
    rc += [f'{res + i} RCDATA "../../design/assets/{k}/{n}.png"' for i, n in enumerate(names)]
h += ['};', 'static const Button BUTTONS[] = { ' + ', '.join(f"{{ {b['code']}, L_{b['pressed'][:-4].upper()} }}" for b in J['scales']['x2']['buttons'].values()) + ' };']
rc += [f'1 VERSIONINFO FILEVERSION {N} PRODUCTVERSION {N}', 'BEGIN BLOCK "StringFileInfo" BEGIN BLOCK "041204b0" BEGIN', 'VALUE "FileDescription", "u5emu"',
       f'VALUE "FileVersion", "{V}"', f'VALUE "ProductVersion", "{V}"', 'VALUE "ProductName", "u5emu"', 'END END BLOCK "VarFileInfo" BEGIN VALUE "Translation", 0x412, 1200 END END']
open(os.path.join(B, 'layout.h'), 'w').write('\n'.join(h) + '\n'); open(os.path.join(B, 'app.rc'), 'w').write('\n'.join(rc) + '\n')
r = Image.open(os.path.join(A, 'x4', 'ring.png')).convert('RGBA'); n = max(r.size); i = Image.new('RGBA', (n, n)); i.paste(r, ((n - r.width) // 2, (n - r.height) // 2))
i.resize((256, 256), Image.LANCZOS).save(os.path.join(B, 'app.ico'), sizes=[(s, s) for s in (16, 20, 24, 32, 48, 64, 256)])
