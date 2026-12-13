"""Incrementally apply SB section-0 ops; right before each CALL/JUMP, dump the
target bytes and disassemble both as ARM and Thumb to determine entry mode."""
import sys, struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM
md_t = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md_a = Cs(CS_ARCH_ARM, CS_MODE_ARM)

def disasm(mem_get, base, mode_md, n=6):
    out = []
    code = bytes(mem_get(base, 32))
    for i in mode_md.disasm(code, base):
        out.append(f"{i.mnemonic} {i.op_str}")
        if len(out) >= n: break
    return out

def main():
    data = open(sys.argv[1], 'rb').read()
    MEM = bytearray(0x400000)
    def wr(a, b):
        MEM[a:a+len(b)] = b
    def rd(a, n):
        return MEM[a:a+n]

    pos, nn = 0, len(data)
    while pos + 16 <= nn:
        op = data[pos+1]
        a, l, d = struct.unpack_from('<III', data, pos+4)
        if op == 2:
            wr(a, data[pos+16:pos+16+l]); pos += 16 + ((l+15)&~15)
        elif op == 3:
            pat = struct.pack('<I', d); wr(a, bytes(pat[i&3] for i in range(l))); pos += 16
        elif op in (4,5):
            kind = 'JUMP' if op==4 else 'CALL'
            print(f"\n==== {kind} 0x{a:X} (arg=0x{d:X}) ====")
            tgt = a & ~1
            raw = bytes(rd(tgt, 24))
            print("  bytes:", ' '.join(f'{x:02X}' for x in raw))
            print("  ARM  :", disasm(rd, tgt, md_a))
            print("  THUMB:", disasm(rd, tgt, md_t))
            pos += 16
        elif op in (0,1,6):
            pos += 16
        else:
            break

if __name__ == '__main__':
    main()
