"""
YP-U5 Phase 1-2: faithful SB boot replay.
Applies section-0 LOAD/FILL ops in order, executes each CALL stub (ARM) to a
return trap, then runs the final JUMP in ARM. MMIO is RAM-backed; a read hook
injects toggling values into addresses that are being hot-polled so status
spin-loops terminate. Logs the MMIO sequence per phase.

Usage: python -I phase1_replay.py <sec0.bin> [percall_cap=4000000] [final_cap=8000000]
"""
import sys, struct, collections
from unicorn import *
from unicorn.arm_const import *
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

RAM_LO  = (0x00000000, 0x00400000)
DRAM    = (0x40000000, 0x04000000)
MMIO    = (0x80000000, 0x00100000)
HIVEC   = (0xFFFF0000, 0x00001000)
RETTRAP = 0xF0000000
STACK0  = 0x0003FF00

md_t = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md_a = Cs(CS_ARCH_ARM, CS_MODE_ARM)

def main():
    data = open(sys.argv[1], 'rb').read()
    percall_cap = int(sys.argv[2]) if len(sys.argv) > 2 else 4000000
    final_cap   = int(sys.argv[3]) if len(sys.argv) > 3 else 8000000

    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    try: uc.ctl_set_cpu_model(UC_CPU_ARM_926)
    except Exception as e: print("[!] cpu model:", e)
    for base, size in (RAM_LO, DRAM, MMIO, HIVEC):
        uc.mem_map(base, size)
    uc.mem_map(RETTRAP & 0xFFFFF000, 0x1000)

    # ---- global state ----
    gstate = {'n': 0, 'cap': 0, 'stop': None, 'phase': ''}
    pc_count = collections.Counter()
    mmio_log = []
    block_hits = collections.Counter()
    poll = collections.Counter()      # (addr) -> consecutive reads w/o write
    trace = []
    trace_on = [False]

    cp15log = []
    def hook_code(uc, address, size, ud):
        gstate['n'] += 1
        pc_count[address] += 1
        # detect ARM mcr p15 (coprocessor writes, esp. SCTLR c1 = MMU/cache enable)
        if size == 4:
            w = int.from_bytes(uc.mem_read(address, 4), 'little')
            if (w & 0x0F100010) == 0x0E000010 and ((w >> 8) & 0xF) == 15:
                crn = (w >> 16) & 0xF; crm = w & 0xF; op2 = (w >> 5) & 0x7
                rt = (w >> 12) & 0xF
                val = uc.reg_read(UC_ARM_REG_R0 + rt) if rt <= 12 else 0
                if len(cp15log) < 60:
                    cp15log.append((gstate['phase'], address, crn, crm, op2, rt, val))
                # keep MMU OFF (identity) to avoid page-table emulation: clear SCTLR.M (bit0)
                if crn == 1 and crm == 0 and op2 == 0 and (val & 1) and rt <= 12:
                    uc.reg_write(UC_ARM_REG_R0 + rt, val & ~1)
        if trace_on[0] and len(trace) < 4000:
            cpsr = uc.reg_read(UC_ARM_REG_CPSR)
            code = uc.mem_read(address, size)
            md = md_t if (cpsr & 0x20) else md_a
            txt = next((f"{i.mnemonic} {i.op_str}" for i in md.disasm(bytes(code), address)), "?")
            trace.append(f"  0x{address:08X}[{'T' if cpsr&0x20 else 'A'}] {txt}")
        if pc_count[address] > 400000:
            gstate['stop'] = f"hang PC 0x{address:X}"; uc.emu_stop()
        if gstate['n'] >= gstate['cap']:
            gstate['stop'] = f"cap {gstate['cap']}"; uc.emu_stop()
    uc.hook_add(UC_HOOK_CODE, hook_code)

    def hook_mmio(uc, access, addr, size, value, ud):
        pc = uc.reg_read(UC_ARM_REG_PC)
        block_hits[addr & 0xFFFFF000] += 1
        if access == UC_MEM_WRITE:
            poll[addr] = 0
            if len(mmio_log) < 8000: mmio_log.append((gstate['phase'], pc, 'W', addr, size, value))
        else:
            poll[addr] += 1
            cur = int.from_bytes(uc.mem_read(addr, size), 'little')
            # inject toggling value into hot-polled status registers
            if poll[addr] > 6:
                inj = 0xFFFFFFFF if (poll[addr] & 1) else 0x00000000
                uc.mem_write(addr, (inj & ((1<<(size*8))-1)).to_bytes(size, 'little'))
                cur = inj
            if len(mmio_log) < 8000: mmio_log.append((gstate['phase'], pc, 'R', addr, size, cur))
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, hook_mmio, begin=MMIO[0], end=MMIO[0]+MMIO[1]-1)

    def hook_intr(uc, intno, ud):
        gstate['stop'] = f"intr {intno} at 0x{uc.reg_read(UC_ARM_REG_PC):X}"; uc.emu_stop()
    uc.hook_add(UC_HOOK_INTR, hook_intr)

    def hook_unmapped(uc, access, address, size, value, ud):
        kind = {UC_MEM_READ_UNMAPPED:'R',UC_MEM_WRITE_UNMAPPED:'W',UC_MEM_FETCH_UNMAPPED:'X'}.get(access,'?')
        gstate['stop'] = f"UNMAPPED {kind} 0x{address:X} sz{size} at PC 0x{uc.reg_read(UC_ARM_REG_PC):X}"
        uc.emu_stop(); return False
    uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED|UC_HOOK_MEM_WRITE_UNMAPPED|UC_HOOK_MEM_FETCH_UNMAPPED, hook_unmapped)

    def run_arm(entry, cap, label, trace_first=False):
        gstate['cap'] = gstate['n'] + cap
        gstate['stop'] = None
        gstate['phase'] = label
        # clear Thumb bit for ARM entry
        uc.reg_write(UC_ARM_REG_CPSR, uc.reg_read(UC_ARM_REG_CPSR) & ~0x20)
        trace.clear(); trace_on[0] = trace_first
        n0 = gstate['n']; b0 = len(mmio_log)
        try:
            uc.emu_start(entry, RETTRAP, 0, 0)
        except UcError as e:
            if not gstate['stop']:
                gstate['stop'] = f"UcError {e} at PC 0x{uc.reg_read(UC_ARM_REG_PC):X}"
        pc = uc.reg_read(UC_ARM_REG_PC)
        reached = (pc == RETTRAP)
        print(f"\n### {label}: entry 0x{entry:X}  ran {gstate['n']-n0} insns  "
              f"{'RETURNED' if reached else 'stop: '+str(gstate['stop'])}  finalPC=0x{pc:X}")
        newmmio = mmio_log[b0:]
        if newmmio:
            print(f"    MMIO in this phase ({len(newmmio)} acc); first 18:")
            for (ph,p,rw,a,sz,v) in newmmio[:18]:
                print(f"      PC0x{p:06X} {rw}{sz*8} 0x{a:08X}=0x{v:08X}")
        if trace_first and trace:
            print("    trace head:")
            print("\n".join("    "+t for t in trace[:14]))
        return reached

    # ---- walk ops ----
    pos, nn = 0, len(data)
    uc.reg_write(UC_ARM_REG_SP, STACK0)
    uc.reg_write(UC_ARM_REG_LR, RETTRAP)
    print("[+] replaying SB section-0 boot...")
    while pos + 16 <= nn:
        op = data[pos+1]
        a, l, d = struct.unpack_from('<III', data, pos+4)
        if op == 2:
            uc.mem_write(a, data[pos+16:pos+16+l]); pos += 16 + ((l+15)&~15)
        elif op == 3:
            uc.mem_write(a, bytes(struct.pack('<I',d)[i&3] for i in range(l))); pos += 16
        elif op == 5:  # CALL
            uc.reg_write(UC_ARM_REG_R0, d)   # arg
            uc.reg_write(UC_ARM_REG_R1, 0)
            uc.reg_write(UC_ARM_REG_LR, RETTRAP)
            uc.reg_write(UC_ARM_REG_SP, STACK0)
            run_arm(a, percall_cap, f"CALL 0x{a:X}(arg=0x{d:X})", trace_first=True)
            pos += 16
        elif op == 4:  # JUMP (final)
            run_arm(a, final_cap, f"JUMP 0x{a:X}", trace_first=True)
            pos += 16
        elif op in (0,1,6):
            pos += 16
        else:
            break

    # ---- post-boot inspection (for IRQ-delivery planning) ----
    def w32(a): return int.from_bytes(uc.mem_read(a,4),'little')
    def hexrow(a,n=32):
        b=uc.mem_read(a,n); return ' '.join(f'{x:02X}' for x in b)
    print("\n==== POST-BOOT STATE (for Phase 2 IRQ design) ====")
    cpsr = uc.reg_read(UC_ARM_REG_CPSR)
    print(f"CPSR=0x{cpsr:08X}  mode={cpsr&0x1F:02X} I={1 if cpsr&0x80 else 0} F={1 if cpsr&0x40 else 0} T={1 if cpsr&0x20 else 0}")
    print(f"low  vectors @0x00000000: {hexrow(0x0,32)}")
    print(f"high vectors @0xFFFF0000: {hexrow(0xFFFF0000,32)}")
    print(f"ICOLL @0x80000000:        {hexrow(0x80000000,32)}")
    print(f"ICOLL @0x80000020:        {hexrow(0x80000020,32)}")
    # decode L1 page-table entries from TTBR=0x800C0000
    ttbr = 0x800C0000
    for va in (0xFFF00000, 0x80000000, 0x80024000, 0x40000000, 0x00000000):
        idx = va >> 20
        desc = w32((ttbr & ~0x3FFF) + (idx<<2))
        typ = desc & 3
        if typ == 2:
            phys = desc & 0xFFF00000; ap=(desc>>10)&3; dom=(desc>>5)&0xF
            print(f"  L1[VA 0x{va:08X}] = 0x{desc:08X}  SECTION -> PA 0x{phys:08X} AP={ap} dom={dom}")
        elif typ == 1:
            print(f"  L1[VA 0x{va:08X}] = 0x{desc:08X}  COARSE page table -> 0x{desc&0xFFFFFC00:08X}")
        elif typ == 0:
            print(f"  L1[VA 0x{va:08X}] = 0x{desc:08X}  FAULT (unmapped)")
        else:
            print(f"  L1[VA 0x{va:08X}] = 0x{desc:08X}  FINE")

    # IRQ handler discovery + disassembly
    print("\n---- vector literal pool 0x30..0x50 ----")
    print("  " + hexrow(0x30, 0x20))
    irq_h = w32(0x44) & ~1
    print(f"IRQ handler @ [0x44] = 0x{irq_h:08X}")
    print("IRQ handler disasm (ARM, 40 insns):")
    code = uc.mem_read(irq_h, 160)
    for i in md_a.disasm(bytes(code), irq_h):
        print(f"    0x{i.address:08X} {i.mnemonic} {i.op_str}")

    print(f"\n[+] total insns {gstate['n']}")
    print(f"[+] MMIO blocks touched ({len(block_hits)}):")
    for base in sorted(block_hits):
        print(f"    0x{base:08X} x{block_hits[base]}")
    print("[+] hottest PCs:")
    for a,c in pc_count.most_common(6):
        print(f"    0x{a:08X} x{c}")
    print(f"[+] CP15 (p15) coprocessor writes ({len(cp15log)}):")
    for (ph,pc,crn,crm,op2,rt,val) in cp15log:
        note = ""
        if crn == 1 and crm == 0 and op2 == 0:
            note = f"  SCTLR <- 0x{val:X}  MMU={'ON' if val&1 else 'off'} Dcache={'on' if val&4 else 'off'} Icache={'on' if val&0x1000 else 'off'}"
        elif crn == 2: note = f"  TTBR <- 0x{val:X}"
        elif crn == 3: note = f"  DACR <- 0x{val:X}"
        print(f"    [{ph}] PC0x{pc:X} mcr p15,c{crn},c{crm},{op2} r{rt}=0x{val:X}{note}")

if __name__ == '__main__':
    main()
