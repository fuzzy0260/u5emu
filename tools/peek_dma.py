import sys
sys.path.insert(0, r"E:\00_WORKS\AI\U5\emu\tools")
import u5emu
from unicorn import UcError
from unicorn.arm_const import *

emu = u5emu.U5(sys.argv[1]); uc = emu.uc
emu.boot_to_idle()
emu.trace_ring = False
emu.inject_irq = 28; emu.cap = emu.n + int(sys.argv[2]); emu.stop = None
uc.reg_write(UC_ARM_REG_CPSR, uc.reg_read(UC_ARM_REG_CPSR) & ~0x20)
try: uc.emu_start(uc.reg_read(UC_ARM_REG_PC), 0, 0, 0)
except UcError: pass
w = lambda a: u5emu.w32(uc, a)
L = w(0x23B18)
print(f"ticks={emu.irq_injected}  ISR table L=0x{L:X}")
for irq in range(64):
    fn = w(L + 0x40 + irq*8); arg = w(L + 0x40 + irq*8 + 4)
    if fn not in (0, 0xFFFFFFFF, 0x23B17):
        print(f"  IRQ {irq:2d}: fn=0x{fn:08X} arg=0x{arg:08X} ctl=0x{uc.mem_read(L+irq,1)[0]:02X}")
# Default handler value (most common)
from collections import Counter
c = Counter(w(L + 0x40 + i*8) for i in range(64))
print("  most common fn:", [(hex(k), v) for k, v in c.most_common(3)])

# walk DMA chain
a = w(0x80004210) or 0x37FAC
print(f"DMA chain from 0x{a:X}:")
seen = set()
for _ in range(16):
    if a in seen or a == 0: break
    seen.add(a)
    nxt, cmd, buf = w(a), w(a+4), w(a+8)
    nw = (cmd >> 12) & 0xF
    pio = [w(a + 12 + 4*i) for i in range(nw)]
    kind = ['NO_XFER', 'DMA_WRITE(dev->mem)', 'DMA_READ(mem->dev)', 'SENSE'][cmd & 3]
    flags = [n for b, n in [(2,'CHAIN'),(3,'IRQ'),(4,'NANDLOCK'),(5,'WAIT4RDY'),(6,'SEMA'),(7,'WAIT4END')] if cmd >> b & 1]
    print(f"  @0x{a:X} next=0x{nxt:X} cmd=0x{cmd:08X} {kind} xfer={cmd>>16} {flags} buf=0x{buf:X}")
    for i, p in enumerate(pio):
        if i == 0:
            mode = ['WRITE','READ','READ_CMP','WAIT_RDY'][(p >> 24) & 3]
            addr = ['DATA','CLE','ALE'][(p >> 17) & 7] if ((p >> 17) & 7) < 3 else '?'
            print(f"     PIO CTRL0=0x{p:08X}  mode={mode} addr={addr} cs={(p>>20)&3} count={p&0xFFFF} incr={(p>>16)&1}")
        else:
            print(f"     PIO[{i}]=0x{p:08X}")
    if (cmd & 3) == 2 and (cmd >> 16) and buf:
        print(f"     buf bytes: {bytes(uc.mem_read(buf, min(cmd>>16, 16))).hex(' ')}")
    if not (cmd >> 2 & 1): break
    a = nxt
