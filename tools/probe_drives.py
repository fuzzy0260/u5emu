"""Inspect media/drive tables at runtime and list DriveFindByTag call sites."""
import sys, os, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import u5machine as U

flat = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'decrypted', 'sec0_flat.bin'), 'rb').read()

# Thumb BL call sites to a target, with a preceding "movs r0,#imm" if any
def bl_sites(target):
    out = []
    for a in range(0, len(flat) - 4, 2):
        h1 = int.from_bytes(flat[a:a+2], 'little'); h2 = int.from_bytes(flat[a+2:a+4], 'little')
        if (h1 & 0xF800) == 0xF000 and (h2 & 0xF800) == 0xF800:
            off = ((h1 & 0x7FF) << 12) | ((h2 & 0x7FF) << 1)
            if off & 0x400000: off -= 0x800000
            if a + 4 + off == target:
                imm = None
                for b in range(a - 2, a - 12, -2):
                    h = int.from_bytes(flat[b:b+2], 'little')
                    if (h & 0xFF00) == 0x2000: imm = h & 0xFF; break
                out.append((a, imm))
    return out

for name, t in [('DriveFindByTag', 0x1098A), ('DriveInit', 0x109B0), ('DriveGetInfo', 0x10584),
                ('DriveReadSector?', 0x10894), ('MediaInit', 0x1092C), ('MediaDiscover', 0x1095E)]:
    s = bl_sites(t)
    print(f"{name} 0x{t:X}: {len(s)} call sites; r0 imms: {sorted(set(i for _, i in s if i is not None))}")
    print("    sites:", ' '.join(f"{a:X}" for a, _ in s[:30]))

m = U.Machine(sys.argv[1]); m.echo_log = False; m.boot()
uc = m.uc
w = lambda a: int.from_bytes(uc.mem_read(a, 4), 'little')
def dump(label):
    print(f"--- {label}: t={m.t}")
    nm, nd = w(0x828), w(0x2F468)
    print(f"  media count={nm}  drive count={nd}")
    for i in range(min(nm, 4)):
        p, api = w(0x2F458 + 8*i), w(0x2F45C + 8*i)
        print(f"  media[{i}] obj=0x{p:X} api=0x{api:X} api_fns={[hex(w(api+4*k)) for k in range(8)] if api else None}")
        if p: print("     obj:", bytes(uc.mem_read(p, 0x40)).hex(' '))
    for i in range(min(nd, 12)):
        p, api = w(0x2F530 + 8*i), w(0x2F534 + 8*i)
        print(f"  drive[{i}] obj=0x{p:X} api=0x{api:X}")
        if p:
            d = bytes(uc.mem_read(p, 0x40))
            print(f"     init={d[0]} wp={d[3]} nsect={struct.unpack_from('<I',d,4)[0]} type={struct.unpack_from('<I',d,8)[0]} "
                  f"tag=0x{struct.unpack_from('<I',d,0xC)[0]:X} +10=0x{struct.unpack_from('<I',d,0x10)[0]:X} "
                  f"size={struct.unpack_from('<Q',d,0x14)[0]} sect={struct.unpack_from('<I',d,0x1C)[0]} "
                  f"nat={struct.unpack_from('<I',d,0x20)[0]}/{struct.unpack_from('<I',d,0x24)[0]} erase={struct.unpack_from('<I',d,0x2C)[0]}")
            if api: print("     api:", [hex(w(api+4*k)) for k in range(10)])
dump('after boot (before run)')
m.run(3_000_000)
dump('t=3M')
