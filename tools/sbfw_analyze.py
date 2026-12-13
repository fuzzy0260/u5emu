import sys, struct, collections
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

def parse_section(data):
    """Parse decrypted boot-section body -> list of ops + flat memory dict."""
    ops = []
    mem = {}
    pos = 0
    n = len(data)
    while pos + 16 <= n:
        chk, op = data[pos], data[pos+1]
        flags = struct.unpack_from('<H', data, pos+2)[0]
        a, l, d = struct.unpack_from('<III', data, pos+4)
        if op == 0:   # NOP
            ops.append(('NOP', pos)); pos += 16
        elif op == 1: # TAG
            ops.append(('TAG', a, l, d)); pos += 16
        elif op == 2: # LOAD
            pad = (l + 15) & ~15
            payload = data[pos+16:pos+16+l]
            for i, b in enumerate(payload):
                mem[a+i] = b
            ops.append(('LOAD', a, l, d)); pos += 16 + pad
        elif op == 3: # FILL
            pat = struct.pack('<I', d)
            for i in range(l):
                mem[a+i] = pat[i & 3]
            ops.append(('FILL', a, l, d)); pos += 16
        elif op == 4: # JUMP
            ops.append(('JUMP', a, d, flags)); pos += 16
        elif op == 5: # CALL
            ops.append(('CALL', a, d, flags)); pos += 16
        elif op == 6: # MODE
            ops.append(('MODE', d)); pos += 16
        else:
            ops.append(('STOP?', op, pos)); break
    return ops, mem

def flat(mem):
    if not mem: return 0, b''
    lo, hi = min(mem), max(mem)
    buf = bytearray(hi - lo + 1)
    for addr, b in mem.items():
        buf[addr - lo] = b
    return lo, bytes(buf)

def scan_mmio(lo, buf):
    """Find 32-bit LE words that look like MMIO/DRAM pointers."""
    counts = collections.Counter()
    hits = collections.Counter()  # by 4KB block
    for i in range(0, len(buf) - 3, 4):
        w = struct.unpack_from('<I', buf, i)[0]
        if 0x80000000 <= w < 0x80100000:          # i.MX23/STMP APB peripherals
            hits[w & 0xFFFFF000] += 1
            counts[w] += 1
        elif 0x40000000 <= w < 0x50000000:        # possible DRAM/EMI window
            hits[w & 0xFFFFF000] += 1
    return hits, counts

def main():
    path = sys.argv[1]
    entry = int(sys.argv[2], 16) if len(sys.argv) > 2 else None
    data = open(path, 'rb').read()
    ops, mem = parse_section(data)
    lo, buf = flat(mem)
    print(f"== {path}")
    print(f"ops={len(ops)}  mem span: 0x{lo:X}..0x{lo+len(buf):X} ({len(buf)} bytes)")
    jumps = [o for o in ops if o[0] in ('JUMP','CALL')]
    print("JUMP/CALL targets:", [(o[0], hex(o[1])) for o in jumps])

    hits, counts = scan_mmio(lo, buf)
    print(f"\nDistinct MMIO 4KB blocks referenced ({len(hits)}):")
    for base in sorted(hits):
        print(f"  0x{base:08X}  x{hits[base]}")
    print(f"\nTop 25 exact MMIO register addresses:")
    for w, c in counts.most_common(25):
        print(f"  0x{w:08X}  x{c}")

    if entry is not None and lo <= entry < lo+len(buf):
        print(f"\nDisassembly around entry 0x{entry:X} (Thumb):")
        md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
        code = buf[entry-lo: entry-lo+96]
        for insn in md.disasm(code, entry):
            print(f"  0x{insn.address:X}:  {insn.mnemonic}\t{insn.op_str}")

if __name__ == '__main__':
    main()
