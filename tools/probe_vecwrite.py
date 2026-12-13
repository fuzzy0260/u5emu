"""Report every write into the low vector area 0x0-0x5F (PC, time, value)."""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import u5machine as U
from unicorn import *
from unicorn.arm_const import *

m = U.Machine(sys.argv[1])
hits = []
def wh(uc, access, addr, size, value, ud):
    if len(hits) < 60:
        hits.append((m.t, uc.reg_read(UC_ARM_REG_PC), addr, size, value, uc.reg_read(UC_ARM_REG_LR)))
m.uc.hook_add(UC_HOOK_MEM_WRITE, wh, begin=0, end=0x5F)
# also catch DMA/ECC engine writes (they use uc.mem_write, not hooked): wrap
orig = m.uc.mem_write
def mw(addr, data):
    if addr < 0x60: hits.append((m.t, 'ENGINE', addr, len(data), bytes(data[:8]).hex(), 0))
    return orig(addr, data)
m.uc.mem_write = mw
m.boot()
print("after boot: vec[0x18]=%08X" % int.from_bytes(m.uc.mem_read(0x18, 4), 'little'))
m.run(5_000_000)
print("t", m.t, "halt", m.halt)
for t, pc, a, s, v, lr in hits:
    pcs = pc if isinstance(pc, str) else f"0x{pc:X}"
    vs = v if isinstance(v, str) else f"0x{v:X}"
    print(f"  t={t:>9} PC={pcs} LR=0x{lr:X} addr=0x{a:X} size={s} val={vs}")
