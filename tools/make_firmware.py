"""Make u5firmware.zip, everything u5emu needs from Samsung, out of the update file YP-U5.ROM alone.

  python make_firmware.py ..\\..\\YP-U5.ROM [--out FILE.zip] [--force]         default: emu/data/u5firmware.zip

A fresh player: the first start walks through its first-time setup. (make_phone_zip.py packs a player that is already
in use.) Needs only Python. The zip holds Samsung firmware: keep it private.

  sec2_play.bin              the player program: section 'play' of the ROM, decrypted (the key is all zeros)
  sys_50/60/70.bin           the three system drives: each holds the ROM file as it is
  hidden_0B/0C.bin           the two hidden drives, empty: settings, music database, sounds
"""
import hashlib, os, struct, sys, tempfile, zipfile
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
from format_fat import format_fat
KNOWN = '2e7b98dee56ca1ccf9cb86c0c49d369082c664828121a3bb4b749ac57f9c920a'       # 1.57 KR


def _tables():
    x2 = lambda a: (a << 1) ^ (0x11B if a & 0x80 else 0)
    p = q = 1; sbox = [0] * 256; sbox[0] = 0x63
    while True:
        p ^= x2(p); q ^= q << 1; q ^= q << 2; q ^= q << 4; q &= 255
        if q & 0x80: q ^= 9
        r = q | q << 8; sbox[p] = (q ^ (r >> 7) ^ (r >> 6) ^ (r >> 5) ^ (r >> 4)) & 255 ^ 0x63
        if p == 1: break
    inv = [0] * 256
    for i, v in enumerate(sbox): inv[v] = i
    def mul(a, b):
        r = 0
        while b: r ^= a if b & 1 else 0; a = x2(a); b >>= 1
        return r
    return sbox, inv, [[mul(i, k) for i in range(256)] for k in (14, 11, 13, 9)]
SBOX, INV, MUL = _tables()


def aes_cbc_decrypt(key, iv, data):
    """AES-128, no padding."""
    w = [list(key[i:i + 4]) for i in range(0, 16, 4)]; rc = 1
    for i in range(4, 44):
        t = w[i - 1]
        if i % 4 == 0: t = [SBOX[b] for b in t[1:] + t[:1]]; t[0] ^= rc; rc = (rc << 1) ^ (0x11B if rc & 0x80 else 0)
        w.append([a ^ b for a, b in zip(w[i - 4], t)])
    rk = [sum(w[i:i + 4], []) for i in range(0, 44, 4)]; order = [(i - 4 * (i % 4)) % 16 for i in range(16)]; a, b, c, d = MUL; out = bytearray(); last = iv
    for o in range(0, len(data), 16):
        block = data[o:o + 16]; s = [x ^ k for x, k in zip(block, rk[10])]
        for r in range(9, -1, -1):
            s = [INV[s[j]] ^ k for j, k in zip(order, rk[r])]
            if r: s = [v for i in range(0, 16, 4) for p, q, t, u in (s[i:i + 4],) for v in (a[p] ^ b[q] ^ c[t] ^ d[u], d[p] ^ a[q] ^ b[t] ^ c[u], c[p] ^ d[q] ^ a[t] ^ b[u], b[p] ^ c[q] ^ d[t] ^ a[u])]
        out += bytes(x ^ y for x, y in zip(s, last)); last = block
    return bytes(out)


def section(rom, want):
    """One decrypted section of an SB2 file."""
    if len(rom) < 0x60 or rom[0x14:0x18] != b'STMP': raise SystemExit('this is not a firmware file of the player')
    n, = struct.unpack_from('<H', rom, 0x2E); iv = rom[:16]; d = 0x60 + 16 * n; key = aes_cbc_decrypt(bytes(16), iv, rom[d + 16:d + 32])
    for i in range(n):
        tag, off, size, flags = struct.unpack_from('<4I', rom, 0x60 + 16 * i)
        if struct.pack('>I', tag) == want:
            body = rom[off * 16:(off + size) * 16]; return body if flags & 2 else aes_cbc_decrypt(key, iv, body)
    raise SystemExit(f'no section {want} in this file')


def blank(mb):
    fd, p = tempfile.mkstemp(); os.ftruncate(fd, mb << 20); os.close(fd)
    try:
        format_fat(p)
        with open(p, 'rb') as f: return f.read()
    finally: os.remove(p)


def main():
    a = sys.argv[1:]; force = '--force' in a; out = os.path.join(HERE, '..', 'data', 'u5firmware.zip')
    if '--out' in a: i = a.index('--out'); out = a[i + 1]; del a[i:i + 2]
    a = [x for x in a if x != '--force']; out = os.path.abspath(out)
    if len(a) != 1: raise SystemExit(__doc__)
    if os.path.exists(out) and not force: raise SystemExit(f'{out} already exists. It may hold the settings of your player: move it away, or use --force.')
    with open(a[0], 'rb') as f: rom = f.read()
    if hashlib.sha256(rom).hexdigest() != KNOWN: print('warning: this is not the 1.57 KR update file; u5emu was only made for that one')
    if len(rom) > 16 << 20: raise SystemExit('the file is too big')
    play = section(rom, b'play'); os.makedirs(os.path.dirname(out), exist_ok=True); drive = rom.ljust(16 << 20, b'\0')
    with zipfile.ZipFile(out + '.tmp', 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr('sec2_play.bin', play)
        for n in ('sys_50.bin', 'sys_60.bin', 'sys_70.bin'): z.writestr(n, drive)
        z.writestr('hidden_0B.bin', blank(32)); z.writestr('hidden_0C.bin', blank(64))
    os.replace(out + '.tmp', out); print(f'{out}: {os.path.getsize(out) / 1048576:.1f} MB')


if __name__ == '__main__': main()
