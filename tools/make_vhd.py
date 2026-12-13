"""
Build the YP-U5 data drive as a FAT32 disk image (MBR, one partition) from a folder,
optionally wrapped as a *fixed* VHD so Windows can mount it with a double-click.

usage:
  python -I make_vhd.py <source_folder> <out.vhd|out.img> [size_GiB=4] [label=YP-U5]

Long (Korean) file names are stored as VFAT LFN entries with generated 8.3 aliases.
Windows file attributes (hidden/system/read-only) and modification times are kept.
"""
import os, sys, struct, time, uuid, stat
from array import array

SECTOR = 512
SPC = 64                      # sectors per cluster -> 32 KiB clusters
CLUSTER = SECTOR * SPC
RESERVED = 32
NFATS = 2
PART_LBA = 2048

INVALID_SFN = set('"*+,./:;<=>?[\\]| ')


def fat_datetime(ts):
    t = time.localtime(ts)
    y = max(1980, min(2107, t.tm_year))
    date = ((y - 1980) << 9) | (t.tm_mon << 5) | t.tm_mday
    tim = (t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2)
    return date, tim


def lfn_checksum(sfn11):
    s = 0
    for c in sfn11: s = (((s & 1) << 7) + (s >> 1) + c) & 0xFF
    return s


class Node:
    def __init__(self, path, name, is_dir, parent=None):
        self.path = path; self.name = name; self.is_dir = is_dir; self.parent = parent
        self.children = []; self.size = 0; self.cluster = 0; self.nclusters = 0
        st = os.stat(path)
        self.mtime = st.st_mtime
        wa = getattr(st, 'st_file_attributes', 0)
        self.attr = (0x10 if is_dir else 0x20)
        if wa & stat.FILE_ATTRIBUTE_HIDDEN: self.attr |= 0x02
        if wa & stat.FILE_ATTRIBUTE_SYSTEM: self.attr |= 0x04
        if wa & stat.FILE_ATTRIBUTE_READONLY and not is_dir: self.attr |= 0x01
        if not is_dir: self.size = st.st_size
        self.sfn = None; self.need_lfn = False


def make_sfn(name, used):
    """Return (11-byte short name, needs_lfn)."""
    base, ext = (name.rsplit('.', 1) + [''])[:2] if '.' in name.strip('.') else (name, '')
    def clean(s):
        out = ''
        for ch in s.upper():
            if ord(ch) < 0x80 and ch not in INVALID_SFN and ord(ch) > 0x20: out += ch
            elif ch not in ' .': out += '_'
        return out
    b, e = clean(base), clean(ext)[:3]
    exact = (name == name.upper() and len(base) <= 8 and len(ext) <= 3 and b == base.upper()
             and e == ext.upper() and all(ord(c) < 0x80 for c in name) and base)
    if exact:
        cand = (b.ljust(8) + e.ljust(3)).encode('ascii')
        if cand not in used: used.add(cand); return cand, False
    b = b or 'FILE'
    for n in range(1, 100000):
        tail = f'~{n}'
        cand = (b[:8 - len(tail)] + tail).ljust(8) + e.ljust(3)
        cand = cand.encode('ascii')
        if cand not in used: used.add(cand); return cand, True
    raise RuntimeError('too many short-name collisions')


def dir_entries_needed(node):
    n = 2 if node.parent is not None else 1          # '.'+'..' or volume label
    for c in node.children:
        n += 1 + ((len(c.name.encode('utf-16-le')) // 2 + 12) // 13 if c.need_lfn else 0)
    return n + 1                                       # terminating zero entry


def build_tree(root_path, extra_root=()):
    root = Node(root_path, '', True)
    stack = [root]
    while stack:
        d = stack.pop()
        used = {b'.          ', b'..         '}
        entries = [os.path.join(d.path, nm) for nm in os.listdir(d.path)]
        if d is root: entries += list(extra_root)
        for p in sorted(entries, key=lambda s: os.path.basename(s).lower()):
            nm = os.path.basename(p)
            c = Node(p, nm, os.path.isdir(p), d)
            c.sfn, c.need_lfn = make_sfn(nm, used)
            d.children.append(c)
            if c.is_dir: stack.append(c)
    return root


def walk(node):
    yield node
    for c in node.children:
        if c.is_dir: yield from walk(c)
        else: yield c


def raw_dirent(sfn, attr, cluster, size, mtime):
    date, tim = fat_datetime(mtime)
    return struct.pack('<11sBBBHHHHHHHI', sfn, attr, 0, 0, tim, date, date,
                       cluster >> 16, tim, date, cluster & 0xFFFF, size)


def lfn_entries(name, sfn):
    u = name.encode('utf-16-le')
    chars = [u[i:i + 2] for i in range(0, len(u), 2)]
    chars.append(b'\0\0')
    while len(chars) % 13: chars.append(b'\xff\xff')
    chk = lfn_checksum(sfn)
    parts = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    # trim trailing all-padding chunk produced when len is a multiple of 13
    if len(parts) > 1 and parts[-1][0] == b'\xff\xff': parts.pop()
    out = []
    for i in range(len(parts), 0, -1):
        p = parts[i - 1]; seq = i | (0x40 if i == len(parts) else 0)
        e = bytes([seq]) + b''.join(p[0:5]) + bytes([0x0F, 0, chk]) + b''.join(p[5:11]) + b'\0\0' + b''.join(p[11:13])
        out.append(e)
    return out


def vhd_footer(size):
    # CHS geometry per VHD spec
    ts = size // 512
    if ts > 65535 * 16 * 255: ts = 65535 * 16 * 255
    if ts >= 65535 * 16 * 63:
        spt, heads = 255, 16; cth = ts // spt
    else:
        spt = 17; cth = ts // spt
        heads = max(4, (cth + 1023) // 1024)
        if cth >= heads * 1024 or heads > 16: spt, heads, cth = 31, 16, ts // 31
        if cth >= heads * 1024: spt, heads, cth = 63, 16, ts // 63
    cyl = cth // heads
    f = bytearray(512)
    struct.pack_into('>8sIIQI4sI4sQQHBBII16sB', f, 0, b'conectix', 2, 0x00010000,
                     0xFFFFFFFFFFFFFFFF, int(time.time()) - 946684800, b'u5em', 0x00010000,
                     b'Wi2k', size, size, cyl, heads, spt, 2, 0, uuid.uuid4().bytes, 0)
    chk = (~sum(f)) & 0xFFFFFFFF
    struct.pack_into('>I', f, 64, chk)
    return bytes(f)


def main():
    args = sys.argv[1:]
    extra = []
    while '--add' in args:                       # --add <file> : put a file in the root
        i = args.index('--add'); extra.append(args[i + 1]); del args[i:i + 2]
    src, out = args[0], args[1]
    gib = float(args[2]) if len(args) > 2 else 4.0
    label = (args[3] if len(args) > 3 else 'YP-U5').upper()[:11]
    disk = int(gib * (1 << 30)) // (1 << 20) * (1 << 20)
    part_sectors = disk // SECTOR - PART_LBA
    t2 = (256 * SPC + NFATS) // 2
    fatsz = (part_sectors - RESERVED + t2 - 1) // t2
    data_start = RESERVED + NFATS * fatsz                   # in partition sectors
    nclusters = (part_sectors - data_start) // SPC
    print(f"[vhd] disk {disk/2**30:.2f} GiB, FAT32 {nclusters} clusters x {CLUSTER//1024} KiB, FAT {fatsz} sectors")

    root = build_tree(src, extra)
    nodes = list(walk(root))
    nfiles = sum(1 for n in nodes if not n.is_dir); total = sum(n.size for n in nodes)
    print(f"[vhd] {nfiles} files, {sum(1 for n in nodes if n.is_dir)} dirs, {total/2**20:.1f} MiB")

    nxt = 2
    for n in nodes:
        need = (dir_entries_needed(n) * 32 + CLUSTER - 1) // CLUSTER if n.is_dir else (n.size + CLUSTER - 1) // CLUSTER
        n.nclusters = need
        if need: n.cluster = nxt; nxt += need
    if nxt - 2 > nclusters: raise SystemExit("image too small for the data")
    fat = array('I', [0]) * (nclusters + 2)
    fat[0] = 0x0FFFFFF8; fat[1] = 0x0FFFFFFF
    for n in nodes:
        for k in range(n.nclusters):
            c = n.cluster + k
            fat[c] = 0x0FFFFFFF if k == n.nclusters - 1 else c + 1

    part_off = PART_LBA * SECTOR
    def coff(c): return part_off + (data_start + (c - 2) * SPC) * SECTOR

    with open(out, 'wb') as f:
        f.truncate(disk)
        # MBR
        mbr = bytearray(512)
        struct.pack_into('<I', mbr, 0x1B8, uuid.uuid4().int & 0xFFFFFFFF)
        mbr[0x1BE:0x1CE] = struct.pack('<B3sB3sII', 0x00, b'\xfe\xff\xff', 0x0C, b'\xfe\xff\xff', PART_LBA, part_sectors)
        mbr[510:512] = b'\x55\xaa'
        f.seek(0); f.write(mbr)
        # boot sector
        bs = bytearray(512)
        bs[0:3] = b'\xeb\x58\x90'; bs[3:11] = b'MSWIN4.1'
        struct.pack_into('<HBHBHHBHHHII', bs, 11, SECTOR, SPC, RESERVED, NFATS, 0, 0, 0xF8, 0, 63, 255, PART_LBA, part_sectors)
        struct.pack_into('<IHHIHH12sBBBI11s8s', bs, 36, fatsz, 0, 0, 2, 1, 6, b'\0' * 12, 0x80, 0, 0x29,
                         uuid.uuid4().int & 0xFFFFFFFF, label.ljust(11).encode(), b'FAT32   ')
        bs[510:512] = b'\x55\xaa'
        fsi = bytearray(512)
        free = nclusters - (nxt - 2)
        struct.pack_into('<I', fsi, 0, 0x41615252); struct.pack_into('<III', fsi, 484, 0x61417272, free, nxt)
        struct.pack_into('<I', fsi, 508, 0xAA550000)
        for base in (0, 6):
            f.seek(part_off + base * SECTOR); f.write(bs); f.write(fsi)
        # FATs
        fb = fat.tobytes()
        for k in range(NFATS):
            f.seek(part_off + (RESERVED + k * fatsz) * SECTOR); f.write(fb)
        # directories and files
        done = 0
        for n in nodes:
            if n.is_dir:
                ents = []
                if n.parent is None:
                    ents.append(raw_dirent(label.ljust(11).encode(), 0x08, 0, 0, n.mtime))
                else:
                    ents.append(raw_dirent(b'.          ', 0x10, n.cluster, 0, n.mtime))
                    pc = n.parent.cluster if n.parent.parent is not None else 0
                    ents.append(raw_dirent(b'..         ', 0x10, pc, 0, n.mtime))
                for c in n.children:
                    if c.need_lfn: ents.extend(lfn_entries(c.name, c.sfn))
                    ents.append(raw_dirent(c.sfn, c.attr, c.cluster, 0 if c.is_dir else c.size, c.mtime))
                f.seek(coff(n.cluster)); f.write(b''.join(ents))
            elif n.size:
                f.seek(coff(n.cluster))
                with open(n.path, 'rb') as src_f:
                    while True:
                        chunk = src_f.read(1 << 20)
                        if not chunk: break
                        f.write(chunk)
                done += n.size
        if out.lower().endswith('.vhd'):
            f.seek(disk); f.write(vhd_footer(disk))
    print(f"[vhd] wrote {out} ({os.path.getsize(out)/2**30:.2f} GiB)")


if __name__ == '__main__':
    main()
