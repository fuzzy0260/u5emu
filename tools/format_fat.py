"""Blank FAT12/FAT16 volume in the layout the YP-U5 firmware itself writes
(seen when it formatted hidden drive 0x0C): MBR at LBA 0, one partition from
LBA 1 to the end, MSWIN4.1 boot sector, 2 FATs, 512 root entries, media 0xF8.

    format_fat.py <image> [label]       (formats in place, keeps the file size)
"""
import struct, sys, os


def format_fat(path, label=b'NO NAME'):
    size = os.path.getsize(path)
    total = size // 512
    n = total - 1                                   # partition sectors
    spc = 8 if n <= 16384 else (4 if n <= 131072 else 16)
    root = 512; rsv = 1; fats = 2
    root_secs = root * 32 // 512
    clusters = n // spc
    fat16 = clusters >= 4085
    for _ in range(4):                              # settle FAT size vs cluster count
        fatsz = ((clusters + 2) * (2 if fat16 else 3) // (1 if fat16 else 2) + 511) // 512
        clusters = (n - rsv - fats * fatsz - root_secs) // spc
        fat16 = clusters >= 4085
    ptype = (0x04 if n < 65536 else 0x06) if fat16 else 0x01

    mbr = bytearray(512)
    mbr[446:462] = struct.pack('<B3sB3sII', 0x80, b'\x00\x02\x00', ptype, b'\x01\xff\xff', 1, n)
    mbr[510:512] = b'\x55\xaa'

    bs = bytearray(512)
    bs[0:3] = b'\xeb\x3e\x90'; bs[3:11] = b'MSWIN4.1'
    struct.pack_into('<HBHBHHBHHHII', bs, 11, 512, spc, rsv, fats, root,
                     n if n < 65536 else 0, 0xF8, fatsz, 0x20, 0x01, 1, 0 if n < 65536 else n)
    bs[36] = 0x80; bs[38] = 0x29
    bs[43:54] = label.ljust(11)[:11]
    bs[54:62] = b'FAT16   ' if fat16 else b'FAT12   '
    bs[510:512] = b'\x55\xaa'

    fat = bytearray(fatsz * 512)
    if fat16: fat[0:4] = b'\xf8\xff\xff\xff'
    else:     fat[0:3] = b'\xf8\xff\xff'

    with open(path, 'r+b') as f:
        f.write(mbr)
        f.seek(512); f.write(bs)
        for k in range(fats):
            f.seek(512 * (1 + rsv + k * fatsz)); f.write(fat)
        f.seek(512 * (1 + rsv + fats * fatsz)); f.write(bytes(root_secs * 512))
    return dict(type='FAT16' if fat16 else 'FAT12', spc=spc, fatsz=fatsz, clusters=clusters)


if __name__ == '__main__':
    print(format_fat(sys.argv[1], (sys.argv[2] if len(sys.argv) > 2 else 'NO NAME').encode()))
