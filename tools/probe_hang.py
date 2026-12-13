"""Find how execution reaches the 'b 0x50' hang stub (two passes)."""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import u5machine as U
from unicorn import *
from unicorn.arm_const import *

def make():
    m = U.Machine(sys.argv[1]); m.boot()
    hit = {}
    def at50(uc, addr, size, ud):
        if hit: return
        hit['t'] = m.t
        hit['regs'] = {n: uc.reg_read(getattr(U, 'UC_ARM_REG_' + n)) for n in
                       ('R0', 'R1', 'R2', 'R3', 'R4', 'LR', 'SP', 'CPSR', 'SPSR')}
        hit['last_irq'] = m.last_irq; hit['pending'] = sorted(m.pending)
        uc.emu_stop(); m.halt = 'hit 0x50'
    m.uc.hook_add(UC_HOOK_CODE, at50, begin=0x50, end=0x50)
    return m, hit

# pass 1: locate
m, hit = make()
while not m.halt and m.t < 150_000_000: m.run(1_000_000)
T = m.t
print("pass1: halt", m.halt, "t", T, "info", {k: v for k, v in hit.items() if k != 'regs'})
uc = m.uc
w = lambda a: int.from_bytes(uc.mem_read(a, 4), 'little')
print("vector table:")
for a in range(0, 0x58, 4):
    v = w(a); ins = next(U.md_a.disasm(v.to_bytes(4, 'little'), a), None)
    print(f"  0x{a:02X}: {v:08X}  {ins.mnemonic + ' ' + ins.op_str if ins else '?'}")
if 'regs' in hit:
    print("regs at 0x50:", {k: hex(v) for k, v in hit['regs'].items()})

# pass 2: ring buffer before the hang
m, hit = make()
m.run(max(0, T - 1_100_000))
ring = []
def rh(uc, addr, size, ud):
    c = uc.reg_read(UC_ARM_REG_CPSR); ring.append((addr, size, c))
    if len(ring) > 6000: del ring[:3000]
h = m.uc.hook_add(UC_HOOK_CODE, rh)
while not m.halt and m.t < T + 2_000_000: m.run(200_000)
print("pass2: halt", m.halt, "last_irq", hit.get('last_irq'), "pending", hit.get('pending'))
n = int(sys.argv[2]) if len(sys.argv) > 2 else 120
for a, s, c in ring[-n:]:
    try:
        ins = next((U.md_t if c & 0x20 else U.md_a).disasm(bytes(m.uc.mem_read(a, s)), a), None)
        txt = f"{ins.mnemonic} {ins.op_str}" if ins else '?'
    except Exception: txt = '?'
    print(f"  0x{a:08X}[{'T' if c & 0x20 else 'A'} m{c & 0x1F:02X}{' I' if c & 0x80 else '  '}] {txt}")
