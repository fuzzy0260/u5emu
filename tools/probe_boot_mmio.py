"""Log MMIO accesses to given blocks during boot (and optional ticks).
usage: probe_boot_mmio.py <sec0.bin> <blk,blk> [tick_insns]"""
import sys
sys.path.insert(0, __file__.rsplit('\\', 1)[0])
import u5emu
from unicorn import UcError
from unicorn.arm_const import *

emu = u5emu.U5(sys.argv[1]); uc = emu.uc
emu.trace_ring = False
emu.mmlog_blocks = {int(x, 16) for x in sys.argv[2].split(',')}
emu.mmlog_max = 3000
emu.boot_to_idle()
nb = len(emu.mmlog)
if len(sys.argv) > 3:
    emu.inject_irq = 28; emu.cap = emu.n + int(sys.argv[3]); emu.stop = None
    uc.reg_write(UC_ARM_REG_CPSR, uc.reg_read(UC_ARM_REG_CPSR) & ~0x20)
    try: uc.emu_start(uc.reg_read(UC_ARM_REG_PC), 0, 0, 0)
    except UcError: pass
for i, (n, pc, k, a, sz, v) in enumerate(emu.mmlog):
    if i == nb: print("---- after idle ----")
    print(f"#{n:>9} PC=0x{pc:06X} {k} 0x{a:08X} = 0x{v:0{sz*2}X}")
