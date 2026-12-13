"""
YP-U5 (STMP3770 / ARM926EJ-S) Phase 1 boot harness.
Loads decrypted section-0 firmware into a flat memory image, maps RAM + a hooked
MMIO window for the 0x8000_0000 peripheral block, then executes from the entry
point in Thumb mode, logging every peripheral access and the instruction trace.

Usage:
  python -I phase1_boot.py <sec0.bin> [entry_hex=1A70] [max_insn=200000]
"""
import sys, struct, collections
from unicorn import *
from unicorn.arm_const import *
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

# ---------- SB2 boot-section parser -> flat memory ----------
def parse_section(data):
    mem = {}
    pos, n = 0, len(data)
    ops = []
    while pos + 16 <= n:
        op = data[pos+1]
        a, l, d = struct.unpack_from('<III', data, pos+4)
        if op == 2:      # LOAD
            payload = data[pos+16:pos+16+l]
            for i, b in enumerate(payload):
                mem[a+i] = b
            ops.append(('LOAD', a, l)); pos += 16 + ((l + 15) & ~15)
        elif op == 3:    # FILL
            pat = struct.pack('<I', d)
            for i in range(l): mem[a+i] = pat[i & 3]
            ops.append(('FILL', a, l)); pos += 16
        elif op == 4:    # JUMP
            ops.append(('JUMP', a)); pos += 16
        elif op == 5:    # CALL
            ops.append(('CALL', a)); pos += 16
        elif op == 1:    # TAG
            pos += 16
        elif op == 6:    # MODE
            pos += 16
        elif op == 0:    # NOP
            pos += 16
        else:
            break
    return ops, mem

def flat(mem):
    lo, hi = min(mem), max(mem)
    buf = bytearray(hi - lo + 1)
    for a, b in mem.items(): buf[a-lo] = b
    return lo, bytes(buf)

# ---------- memory map ----------
RAM_LO   = (0x00000000, 0x00400000)   # low code/data (OCRAM + firmware image)
DRAM     = (0x40000000, 0x02000000)   # external DRAM window (firmware refs up to ~+6MB)
MMIO     = (0x80000000, 0x00100000)   # APBH+APBX peripheral block (hooked)
HIVEC    = (0xFFFF0000, 0x00001000)   # high vectors (just in case)

def main():
    path = sys.argv[1]
    entry = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x1A70
    max_insn = int(sys.argv[3]) if len(sys.argv) > 3 else 200000

    data = open(path, 'rb').read()
    ops, mem = parse_section(data)
    lo, buf = flat(mem)
    print(f"[+] parsed {len(ops)} ops; flat image 0x{lo:X}..0x{lo+len(buf):X} ({len(buf)} B)")

    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    try:
        uc.ctl_set_cpu_model(UC_CPU_ARM_926)
        print("[+] CPU model = ARM926")
    except Exception as e:
        print(f"[!] could not set ARM926 cpu model: {e}")

    for base, size in (RAM_LO, DRAM, MMIO, HIVEC):
        uc.mem_map(base, size)
    uc.mem_write(lo, buf)

    # MMIO as RAM + read/write logging hooks
    mmio_log = []            # (pc, 'R'/'W', addr, size, value)
    block_hits = collections.Counter()

    def hook_mmio(uc, access, addr, size, value, ud):
        pc = uc.reg_read(UC_ARM_REG_PC)
        block_hits[addr & 0xFFFFF000] += 1
        if access == UC_MEM_WRITE:
            if len(mmio_log) < 8000:
                mmio_log.append((pc, 'W', addr, size, value))
        else:
            cur = int.from_bytes(uc.mem_read(addr, size), 'little')
            if len(mmio_log) < 8000:
                mmio_log.append((pc, 'R', addr, size, cur))
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, hook_mmio,
                begin=MMIO[0], end=MMIO[0] + MMIO[1] - 1)

    # instruction trace (first N) + hang detection
    md_t = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
    md_a = Cs(CS_ARCH_ARM, CS_MODE_ARM)
    trace = []
    pc_count = collections.Counter()
    state = {'last_pc': -1, 'n': 0, 'stop': None}

    def hook_code(uc, address, size, ud):
        state['n'] += 1
        pc_count[address] += 1
        if len(trace) < 400:
            code = uc.mem_read(address, size)
            cpsr = uc.reg_read(UC_ARM_REG_CPSR)
            md = md_t if (cpsr & 0x20) else md_a
            txt = next((f"{i.mnemonic} {i.op_str}" for i in md.disasm(bytes(code), address)), "?")
            trace.append(f"  0x{address:08X} [{'T' if cpsr&0x20 else 'A'}] {txt}")
        # crude hang detection: same PC hit a lot
        if pc_count[address] > 200000:
            state['stop'] = f"hang: PC 0x{address:X} hit >200k"
            uc.emu_stop()
        if state['n'] >= max_insn:
            state['stop'] = f"insn cap {max_insn}"
            uc.emu_stop()

    uc.hook_add(UC_HOOK_CODE, hook_code)

    def hook_intr(uc, intno, ud):
        pc = uc.reg_read(UC_ARM_REG_PC)
        state['stop'] = f"SWI/intr {intno} at 0x{pc:X}"
        uc.emu_stop()
    uc.hook_add(UC_HOOK_INTR, hook_intr)

    def hook_unmapped(uc, access, address, size, value, ud):
        pc = uc.reg_read(UC_ARM_REG_PC)
        kind = {UC_MEM_READ_UNMAPPED:'R', UC_MEM_WRITE_UNMAPPED:'W', UC_MEM_FETCH_UNMAPPED:'X'}.get(access, '?')
        state['stop'] = f"UNMAPPED {kind} 0x{address:X} (size {size}) at PC 0x{pc:X}"
        uc.emu_stop()
        return False
    uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED | UC_HOOK_MEM_FETCH_UNMAPPED, hook_unmapped)

    # set a stack pointer somewhere in DRAM in case startup reads it before setting
    uc.reg_write(UC_ARM_REG_SP, DRAM[0] + 0x100000)

    arm_mode = (len(sys.argv) > 4 and sys.argv[4] == 'arm') or (entry % 2 == 0 and not (len(sys.argv) > 4 and sys.argv[4] == 'thumb'))
    start = entry if arm_mode else (entry | 1)
    print(f"[+] starting at 0x{entry:X} ({'ARM' if arm_mode else 'Thumb'}), cap {max_insn} insns\n")
    try:
        uc.emu_start(start, 0, 0, 0)
    except UcError as e:
        pc = uc.reg_read(UC_ARM_REG_PC)
        if not state['stop']:
            state['stop'] = f"UcError {e} at PC 0x{pc:X}"

    print("---- instruction trace (last 30 of %d) ----" % len(trace))
    print("\n".join(trace[-30:]))
    print(f"\n[+] executed {state['n']} instructions; stop reason: {state['stop']}")
    pc = uc.reg_read(UC_ARM_REG_PC)
    print(f"[+] final PC=0x{pc:X} SP=0x{uc.reg_read(UC_ARM_REG_SP):X} LR=0x{uc.reg_read(UC_ARM_REG_LR):X}")
    # registers at fault
    regs = {n: uc.reg_read(getattr(__import__('unicorn.arm_const', fromlist=['x']), f'UC_ARM_REG_R{n[1:]}')) for n in ('r0','r1','r2','r3','r4','r5','r6','r7')}
    print("[+] regs:", " ".join(f"{k}=0x{v:X}" for k,v in regs.items()))
    # disasm around fault
    try:
        cpsr = uc.reg_read(UC_ARM_REG_CPSR); md = md_t if (cpsr & 0x20) else md_a
        base = pc - 12
        code = uc.mem_read(base, 32)
        print("[+] disasm around fault:")
        for i in md.disasm(bytes(code), base):
            mark = " <== PC" if i.address == pc else ""
            print(f"    0x{i.address:08X} {i.mnemonic} {i.op_str}{mark}")
    except Exception as e:
        print("disasm err", e)

    print(f"\n---- MMIO blocks touched ({len(block_hits)}) ----")
    for base in sorted(block_hits):
        print(f"  0x{base:08X}  x{block_hits[base]}")

    print(f"\n---- first 40 MMIO accesses ----")
    for (p, rw, a, sz, v) in mmio_log[:40]:
        print(f"  PC 0x{p:08X}  {rw}{sz*8} 0x{a:08X} = 0x{v:08X}")

    # where did it spin?
    hot = pc_count.most_common(5)
    print(f"\n---- hottest PCs ----")
    for (a, c) in hot:
        print(f"  0x{a:08X}  x{c}")

if __name__ == '__main__':
    main()
