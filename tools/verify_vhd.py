"""Read a FAT32 image (MBR + partition) back and compare every file with the source folder."""
import os, sys, struct, hashlib

img, src = sys.argv[1], sys.argv[2]
f = open(img, 'rb')
def rd(off, n): f.seek(off); return f.read(n)
mbr = rd(0, 512)
lba = struct.unpack_from('<I', mbr, 0x1C6)[0]; po = lba * 512
bs = rd(po, 512)
bps, spc, rsv, nf = struct.unpack_from('<HBHB', bs, 11)
fatsz = struct.unpack_from('<I', bs, 36)[0]; rootc = struct.unpack_from('<I', bs, 44)[0]
fat = rd(po + rsv * bps, fatsz * bps)
data0 = po + (rsv + nf * fatsz) * bps; csz = spc * bps
def chain(c):
    while 2 <= c < 0x0FFFFFF8:
        yield c; c = struct.unpack_from('<I', fat, c * 4)[0] & 0x0FFFFFFF
def read_chain(c, size=None):
    b = b''.join(rd(data0 + (k - 2) * csz, csz) for k in chain(c))
    return b if size is None else b[:size]
def listdir(c):
    raw = read_chain(c); lfn = {}; out = []
    for i in range(0, len(raw), 32):
        e = raw[i:i + 32]
        if e[0] == 0: break
        if e[0] == 0xE5: continue
        if e[11] == 0x0F:
            lfn[e[0] & 0x1F] = e[1:11] + e[14:26] + e[28:32]; continue
        if e[11] & 0x08: lfn = {}; continue
        sfn = e[0:11]
        if lfn:
            name = b''.join(lfn[k] for k in sorted(lfn)).decode('utf-16-le').split('\0')[0]
        else:
            base, ext = sfn[:8].decode().rstrip(), sfn[8:].decode().rstrip()
            name = base + ('.' + ext if ext else '')
        lfn = {}
        if name in ('.', '..'): continue
        clus = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
        out.append((name, e[11], clus, struct.unpack_from('<I', e, 28)[0]))
    return out
ok = bad = 0
def walk(c, path):
    global ok, bad
    for name, attr, clus, size in listdir(c):
        p = os.path.join(path, name)
        if attr & 0x10: walk(clus, p); continue
        if not os.path.exists(p): print("MISSING in source:", p); bad += 1; continue
        a = hashlib.sha1(read_chain(clus, size) if size else b'').hexdigest()
        b = hashlib.sha1(open(p, 'rb').read()).hexdigest()
        if a == b and size == os.path.getsize(p): ok += 1
        else: print("MISMATCH:", p); bad += 1
walk(rootc, src)
nsrc = sum(len(fs) for _, _, fs in os.walk(src))
print(f"verified {ok} files OK, {bad} bad, source has {nsrc} files")
print("root:", [n for n, *_ in listdir(rootc)])
