"""Check rom.py's native ARM runtime helpers against Python references."""
import sys, os, random, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import *
import rom
M = 0xFFFFFFFF
addr, blob = rom._assemble_native()
uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
uc.mem_map(0xFFFF0000, 0x10000); uc.mem_write(rom.NATIVE_BASE, blob)
uc.mem_map(0x10000, 0x10000)            # data
uc.mem_map(0x30000, 0x1000)             # stack
RET = 0x20000; uc.mem_map(RET, 0x1000)
def call(i, *a):
    for k, v in enumerate(a): uc.reg_write(UC_ARM_REG_R0 + k, v & M)
    uc.reg_write(UC_ARM_REG_SP, 0x30F00); uc.reg_write(UC_ARM_REG_LR, RET)
    uc.emu_start(addr[i], RET, 0, 200000)
    return uc.reg_read(UC_ARM_REG_R0), uc.reg_read(UC_ARM_REG_R1)
R = random.Random(1); bad = 0
def chk(name, got, want):
    global bad
    if got != want:
        bad += 1
        if bad < 10: print('MISMATCH', name, got, want)
sv = lambda x: x - (1 << 32) if x & 0x80000000 else x
for _ in range(3000):
    a = R.choice([0, 1, 7, R.getrandbits(8), R.getrandbits(16), R.getrandbits(32), M]); b = R.choice([0, 1, 3, R.getrandbits(8), R.getrandbits(32), M, 0x80000000])
    chk(('udiv', a, b), call(20, b, a), (a // b, a % b) if b else (0, a))
    chk(('urem', a, b), call(21, b, a)[0], a % b if b else a)
    x, y = sv(a), sv(b)
    if y:
        q = abs(x) // abs(y) * (1 if (x < 0) == (y < 0) else -1); want = (q & M, (x - q * y) & M)
    else: want = (0, x & M)
    chk(('sdiv', x, y), call(22, b, a), want)
    p, q = R.getrandbits(64), R.getrandbits(64)
    r0, r1 = call(24, p & M, p >> 32, q & M, q >> 32); chk(('mul64',), r0 | r1 << 32, (p * q) & ((1 << 64) - 1))
    s = R.randrange(64); r0, r1 = call(25, p & M, p >> 32, s); chk(('lsr64', s), r0 | r1 << 32, p >> s)
    v = R.getrandbits(32) | R.choice([0, M ^ (1 << R.randrange(32))]); chk(('ffz', v), call(51, v)[0], next((k for k in range(32) if not v >> k & 1), 32))
for _ in range(1500):
    n = R.randrange(0, 300); d = 0x10000 + R.randrange(0, 0x400); s = 0x10000 + R.randrange(0, 0x400)
    buf = bytes(R.getrandbits(8) for _ in range(0x1000)); uc.mem_write(0x10000, buf)
    ref = bytearray(buf); ref[d - 0x10000:d - 0x10000 + n] = buf[s - 0x10000:s - 0x10000 + n]
    chk(('memmove', d, s, n), (call(17, d, s, n)[0], bytes(uc.mem_read(0x10000, 0x1000))), (d, bytes(ref)))
    uc.mem_write(0x10000, buf); c = R.getrandbits(32)
    ref = bytearray(buf); ref[d - 0x10000:d - 0x10000 + n] = bytes([c & 0xFF]) * n
    chk(('memset', d, n), (call(19, d, c, n)[0], bytes(uc.mem_read(0x10000, 0x1000))), (d, bytes(ref)))
    a2 = bytearray(buf[:n]); 
    if n and R.random() < 0.7: a2[R.randrange(n)] ^= R.randrange(1, 256)
    uc.mem_write(0x10000, buf[:n] + b'\0'); uc.mem_write(0x11000, bytes(a2) + b'\0')
    want = next(((x - y) & M for x, y in zip(buf[:n], a2) if x != y), 0)
    chk(('memcmp', n), call(16, 0x10000, 0x11000, n)[0], want)
print('mismatches:', bad)
