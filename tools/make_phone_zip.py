"""Pack the firmware files the Android app needs into one zip. The zip holds Samsung firmware: keep it private.

  python make_phone_zip.py [--profile DIR] [--out FILE]      default: emu/profile, emu/data/u5firmware.zip

The player's own settings, music database and AUI set are in the hidden drives. With a profile (made by u5app.py) its
changes are included, so the phone starts with the same settings. The images in emu/data are only read.
"""
import os, sys, struct, zipfile
HERE = os.path.dirname(os.path.abspath(__file__)); EMU = os.path.join(HERE, '..'); DATA = os.path.join(EMU, 'data')
DRIVES = {1: ('hidden_0B.bin', 512, 32), 2: ('hidden_0C.bin', 512, 64), 3: ('sys_50.bin', 2048, 16), 4: ('sys_60.bin', 2048, 16), 5: ('sys_70.bin', 2048, 16)}


def overlay(img, path, sector):
    d = open(path, 'rb').read(); ss, n = struct.unpack_from('<II', d, 4)
    if d[:4] != b'U5OV' or ss != sector or len(d) != 12 + n * (4 + ss): raise SystemExit(f'damaged: {path}')
    for i in range(n):
        o = 12 + i * (4 + ss); s, = struct.unpack_from('<I', d, o)
        if (s + 1) * ss > len(img): raise SystemExit(f'sector {s} outside the drive: {path}')
        img[s * ss:(s + 1) * ss] = d[o + 4:o + 4 + ss]
    return n


def main():
    a = sys.argv; opt = lambda k, d: a[a.index(k) + 1] if k in a else d
    prof = opt('--profile', os.path.join(EMU, 'profile')); out = os.path.abspath(opt('--out', os.path.join(DATA, 'u5firmware.zip')))
    with zipfile.ZipFile(out + '.tmp', 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.write(os.path.join(EMU, 'decrypted_157', 'sec2_play.bin'), 'sec2_play.bin')
        for slot, (name, ss, mb) in DRIVES.items():
            p = os.path.join(DATA, name); img = bytearray(open(p, 'rb').read() if os.path.exists(p) else b'').ljust(mb << 20, b'\0'); o = os.path.join(prof, f'drive{slot}.ovl')
            n = overlay(img, o, ss) if os.path.exists(o) else 0; z.writestr(name, bytes(img)); print(f'{name}: {len(img) >> 20} MB, {n} sectors from the profile')
    os.replace(out + '.tmp', out); print(f'{out}: {os.path.getsize(out) / 1048576:.1f} MB')


if __name__ == '__main__': main()
