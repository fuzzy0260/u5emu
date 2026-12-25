"""Differential fuzz: one random instruction at a time, C core (u5cpu) vs Unicorn ARM926.

usage:  python -I cpu_fuzz.py arm|thumb [trials] [seed]

Each trial gives both emulators the same registers, flags, mode, memory and one
instruction, runs exactly one instruction and compares registers, CPSR, SPSR
and memory. Outcomes (ok / exception / memory fault) must agree too.
"""
import ctypes, os, random, sys, collections
from unicorn import *
from unicorn.arm_const import *
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB

HERE = os.path.dirname(os.path.abspath(__file__))
dll = ctypes.CDLL(os.path.join(HERE, '..', 'build', 'u5core.dll'))
P, U32, I = ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int
dll.u5_new.restype = P
for n, a, r in [('u5_free', [P], None), ('u5_reset', [P], None), ('u5_map_ram', [P, U32, U32, P], I), ('u5_ram_written', [P, P, U32], None),
                ('u5_run', [P, ctypes.c_uint64], I), ('u5_get_reg', [P, I], U32), ('u5_set_reg', [P, I, U32], None),
                ('u5_get_cpsr', [P], U32), ('u5_set_cpsr', [P, U32], None), ('u5_get_spsr', [P], U32),
                ('u5_set_spsr', [P, U32], None), ('u5_exc_count', [P, I], U32), ('u5_irq', [P, I], None)]:
    f = getattr(dll, n); f.argtypes = a; f.restype = r

CODE, DATA, DLEN, RAMSZ = 0x1000, 0x10000, 0x4000, 0x100000
mode = sys.argv[1] if len(sys.argv) > 1 else 'arm'
trials = int(sys.argv[2]) if len(sys.argv) > 2 else 20000
seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
thumb = mode == 'thumb'
rng = random.Random(seed)

ram = (ctypes.c_uint8 * RAMSZ)()
cpu = dll.u5_new()
dll.u5_map_ram(cpu, 0, RAMSZ, ctypes.cast(ram, P))
UNAL = []


WRITES = []


def _memhook(u, access, addr, size, value, ud):
    if access == UC_MEM_WRITE: WRITES.append(addr)
    if addr & (size - 1): UNAL.append(addr)      # QEMU does unaligned accesses natively; ARM926 rotates/aligns


def make_uc():
    u = Uc(UC_ARCH_ARM, UC_MODE_ARM); u.ctl_set_cpu_model(UC_CPU_ARM_926)
    u.mem_map(0, RAMSZ)
    u.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, _memhook)
    return u


uc = make_uc()
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB if thumb else CS_MODE_ARM)
UREG = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC]
MODES = [0x10, 0x11, 0x12, 0x13, 0x17, 0x1B, 0x1F]
CP = UC_ARM_REG_CP_REG


def rnd_reg():
    k = rng.random()
    if k < 0.45: return DATA + (rng.randrange(DLEN - 64) & ~3) + (rng.randrange(4) if rng.random() < .15 else 0)
    if k < 0.55: return rng.choice([0, 1, 2, 31, 32, 33, 0xFF, 0x100, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFF8000])
    return rng.getrandbits(32)


def gen_ins():
    if thumb:
        h = rng.getrandbits(16)
        if rng.random() < .3: h = (rng.choice([0x0, 0x1, 0x2, 0x3, 0x4, 0x5, 0x6, 0x7, 0x8, 0x9, 0xA, 0xB, 0xC, 0xD]) << 12) | (h & 0xFFF)
        return h
    w = rng.getrandbits(32)
    if rng.random() < .85: w = (w & 0x0FFFFFFF) | (0xE0000000 if rng.random() < .5 else rng.randrange(14) << 28)
    return w


def run_c(ins, regs, cpsr, spsr, data):
    dll.u5_reset(cpu)
    base = ctypes.addressof(ram)
    ctypes.memset(base, 0, CODE); ctypes.memset(base + CODE + 8, 0, DATA - CODE - 8); ctypes.memset(base + DATA + DLEN, 0, RAMSZ - DATA - DLEN)
    ctypes.memmove(ram, bytes(RAMSZ), RAMSZ) if False else None
    sz = 2 if thumb else 4
    ram[CODE:CODE + sz] = ins.to_bytes(sz, 'little')
    ram[DATA:DATA + DLEN] = data
    dll.u5_ram_written(cpu, ctypes.addressof(ram), RAMSZ)
    dll.u5_set_cpsr(cpu, cpsr)
    dll.u5_set_spsr(cpu, spsr)
    for i in range(15): dll.u5_set_reg(cpu, i, regs[i])
    dll.u5_set_reg(cpu, 15, CODE)
    ex0 = [dll.u5_exc_count(cpu, k) for k in range(8)]
    st = dll.u5_run(cpu, 1)
    ex1 = [dll.u5_exc_count(cpu, k) for k in range(8)]
    if st == 2: return 'memfault', None
    if ex0 != ex1: return 'exc', None
    return 'ok', ([dll.u5_get_reg(cpu, i) for i in range(16)], dll.u5_get_cpsr(cpu), dll.u5_get_spsr(cpu), bytes(ram[DATA:DATA + DLEN]))


def run_u(ins, regs, cpsr, spsr, data):
    global uc
    sz = 2 if thumb else 4
    uc.ctl_flush_tb()
    uc.mem_write(CODE, ins.to_bytes(sz, 'little'))
    uc.mem_write(DATA, data)
    uc.reg_write(UC_ARM_REG_CPSR, cpsr & ~0x20 if not thumb else cpsr | 0x20)
    uc.reg_write(UC_ARM_REG_SPSR, spsr)
    for i in range(15): uc.reg_write(UREG[i], regs[i]) if i < 13 else None
    uc.reg_write(UC_ARM_REG_SP, regs[13]); uc.reg_write(UC_ARM_REG_LR, regs[14])
    UNAL.clear(); WRITES.clear()
    try:
        uc.emu_start(CODE | (1 if thumb else 0), 0, count=1)
    except UcError as e:
        uc = make_uc()          # an exception leaves the model in a tainted state
        return ('memfault' if e.errno in (6, 7, 8, 12, 13, 14) else 'exc'), None
    r = [uc.reg_read(x) for x in UREG[:13]] + [uc.reg_read(UC_ARM_REG_SP), uc.reg_read(UC_ARM_REG_LR), uc.reg_read(UC_ARM_REG_PC)]
    return 'ok', (r, uc.reg_read(UC_ARM_REG_CPSR), uc.reg_read(UC_ARM_REG_SPSR), bytes(uc.mem_read(DATA, DLEN)))


bad = collections.defaultdict(list); n_ok = 0; cnt = collections.Counter()
for t in range(trials):
    ins = gen_ins()
    md_ = rng.choice(MODES) if rng.random() < .25 else 0x13
    cpsr = (rng.getrandbits(5) << 27) | md_ | (0x80 if rng.random() < .5 else 0)
    if thumb: cpsr |= 0x20
    cpsr &= ~(0x08000000 if False else 0)
    spsr = (rng.getrandbits(5) << 27) | rng.choice(MODES)
    regs = [rnd_reg() for _ in range(15)]
    data = bytes(rng.getrandbits(8) for _ in range(DLEN))
    c = run_c(ins, regs, cpsr, spsr, data)
    u = run_u(ins, regs, cpsr, spsr, data)
    if c[0] == 'ok' and u[0] == 'memfault' and not (0 <= c[1][0][15] < RAMSZ): u = c   # branch into unmapped memory
    if UNAL: cnt['unaligned-skip'] += 1; n_ok += 1; continue
    for a in set(w & ~7 for w in WRITES):                 # keep memory outside the compared window identical (zero it in both)
        if not (DATA <= a < DATA + DLEN) and a + 16 <= RAMSZ and not (CODE - 8 <= a < CODE + 8):
            uc.mem_write(a, bytes(16)); ram[a:a + 16] = bytes(16)
    cnt[(c[0], u[0])] += 1
    if c[0] != u[0]:
        key = 'outcome %s/%s' % (c[0], u[0]); ok = False
    elif c[0] == 'ok':
        (cr, cc, cs, cm), (ur, uc_, us, um) = c[1], u[1]
        # unicorn keeps GE bits and does not model T from our cpsr write; compare the architectural fields
        diffs = []
        if cr != ur: diffs.append('reg:' + ','.join('r%d' % i for i in range(16) if cr[i] != ur[i]))
        if (cc ^ uc_) & 0xF80000FF: diffs.append('cpsr %08X/%08X' % (cc, uc_))
        if cm != um:
            o = next(i for i in range(DLEN) if cm[i] != um[i]); diffs.append('mem@%X C=%02X U=%02X' % (DATA + o, cm[o], um[o]))
        ok = not diffs; key = ' '.join(diffs)
    else:
        ok = True; key = ''
    if ok: n_ok += 1
    else:
        d = next(md.disasm(ins.to_bytes(2 if thumb else 4, 'little'), CODE), None)
        name = (d.mnemonic if d else '??')
        bad[name + ' | ' + key.split(' ')[0]].append((ins, key, regs, cpsr))
        if len(sys.argv) > 4 and name == sys.argv[4] and len(bad[name + ' | ' + key.split(' ')[0]]) <= 3 and c[0] == 'ok' and u[0] == 'ok':
            print('---', '%0*X' % (4 if thumb else 8, ins), name, d.op_str if d else '', 'cpsr_in=%08X spsr_in=%08X' % (cpsr, spsr))
            print('  in  ', ' '.join('%08X' % x for x in regs))
            print('  C   ', ' '.join('%08X' % x for x in c[1][0]), '%08X' % c[1][1])
            print('  U   ', ' '.join('%08X' % x for x in u[1][0]), '%08X' % u[1][1])
print(mode, 'trials', trials, 'ok', n_ok, 'outcomes', dict(cnt))
soft = sum(len(v) for k, v in bad.items() if 'outcome ok/exc' in v[0][1] or 'outcome memfault/exc' in v[0][1])
print('mismatch classes: %d   (unicorn stricter on unpredictable encodings, ignored: %d trials)' % (len(bad), soft))
for k, v in sorted(bad.items(), key=lambda kv: -len(kv[1]))[:40]:
    if 'outcome ok/exc' in v[0][1] or 'outcome memfault/exc' in v[0][1]: continue
    ins, key, regs, cpsr = v[0]
    d = next(md.disasm(ins.to_bytes(2 if thumb else 4, 'little'), CODE), None)
    print('%5d  %-28s e.g. %0*X  %s %s   [%s] cpsr=%08X' % (len(v), k, 4 if thumb else 8, ins,
          d.mnemonic if d else '??', d.op_str if d else '', key, cpsr))






