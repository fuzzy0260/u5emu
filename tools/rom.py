"""
HLE of the STMP3770 boot-ROM export table.

The player kernel ('play' section) links against functions that live in the chip's
mask ROM: at start-up it reads the export-table base from 0xFFFFFFF0 and copies
table[index] into its own import slots (0x1A63C.. and veneers at 0x1AB6C..).
We have no ROM dump, so we publish our own table: each entry points at an ARM
`bx lr` stub whose address is hooked here and implemented in Python.

Identified so far from call sites (Green Hills runtime / libc):
  17 memcpy(dst, src, n)     18 memmove(dst, src, n)    19 memset(p, c, n)
  20 __rt_udiv: r1 / r0 -> r0 (quot), r1 (rem)   (ARM runtime: r0 = DIVISOR)
  22 __rt_sdiv: signed, same contract           (seen: (mV-800)/25 VDDD trim)
  21 unsigned remainder r1 % r0 -> r0 (guess)
  24 64-bit multiply: (r1:r0) * (r3:r2) -> r1:r0
  51 find-first-zero-bit(word) -> index
Unknown entries return 0 and are logged with their arguments and caller.
"""
import os, struct
from unicorn import UC_HOOK_CODE
from unicorn.arm_const import *

ROM_PTR = 0xFFFFFFF0
TABLE = 0xFFFF8000
STUBS = 0xFFFF9000
CODE = 0xFFFFA000
N = 64
M32 = 0xFFFFFFFF

# CP15 helpers, run as real ARM code so Unicorn's MMU sees them.
#   #45(clr, set): SCTLR = SCTLR & ~clr | set     #47(set): SCTLR |= set
#   #48(clr): SCTLR &= ~clr                         #49(ttb): TTB = ttb, returns ttb
#   #42/#43/#44(addr): cache maintenance -> nothing to do
BX_LR = 0xE12FFF1E
ARM_CODE = {
    45: [0xEE112F10, 0xE1C22000, 0xE1822001, 0xEE012F10, BX_LR],
    47: [0xEE111F10, 0xE1811000, 0xEE011F10, BX_LR],
    48: [0xEE111F10, 0xE1C11000, 0xEE011F10, BX_LR],
    # 49: TTB = r0, and (like the mask ROM presumably does) identity-map the
    # peripheral space 0x80000000-0x800FFFFF as one uncached section, then return r0.
    #   ldr r1,[pc,#12] ; add r2,r0,#0x2000 ; str r1,[r2] ; mcr p15,0,r0,c2,c0,0 ; bx lr ; .word 0x80000C12
    49: [0xE59F100C, 0xE2802A02, 0xE5821000, 0xEE020F10, BX_LR, 0x80000C12],
    42: [BX_LR], 43: [BX_LR], 44: [BX_LR],
}


# The hot runtime helpers, as native ARM code so they run inside Unicorn (through
# its MMU) instead of a Python hook per call: the boot makes ~350k calls per virtual
# second to these, which as Python HLE cost more than everything else together.
# Contracts are the ones documented above (r0 = divisor for the divides).
# Upper half of the CODE page (CODE uses 0xFFFFA000-0xFFFFA7FF). Code placed at
# 0xFFFFB000 ran wrong once the player's MMU was on (r0 read as 0 inside it), while
# this page, like the CP15 stubs above, executes as written.
NATIVE_BASE = 0xFFFFA800
NATIVE_ASM = {
    # 17/18 memmove(dst, src, n) -> dst
    17: """
        push {r0, r4, lr}
        cmp r2, #0
        beq done
        cmp r0, r1
        bls fwd
        add r3, r1, r2
        cmp r0, r3
        bhs fwd
        add r0, r0, r2
        add r1, r1, r2
    bk: ldrb r3, [r1, #-1]!
        strb r3, [r0, #-1]!
        subs r2, r2, #1
        bne bk
        b done
    fwd: orr r3, r0, r1
        tst r3, #3
        bne fb
    fw: cmp r2, #16
        blo fw4
        ldmia r1!, {r3, r4, r12, lr}
        stmia r0!, {r3, r4, r12, lr}
        sub r2, r2, #16
        b fw
    fw4: cmp r2, #4
        blo fb
        ldr r3, [r1], #4
        str r3, [r0], #4
        sub r2, r2, #4
        b fw4
    fb: cmp r2, #0
        beq done
    fbl: ldrb r3, [r1], #1
        strb r3, [r0], #1
        subs r2, r2, #1
        bne fbl
    done: pop {r0, r4, lr}
        bx lr
    """,
    # 19 memset(p, c, n) -> p
    19: """
        push {r0, lr}
        and r1, r1, #0xff
        orr r1, r1, r1, lsl #8
        orr r1, r1, r1, lsl #16
    ma: cmp r2, #0
        beq md
        tst r0, #3
        beq mw
        strb r1, [r0], #1
        sub r2, r2, #1
        b ma
    mw: mov r3, r1
        mov r12, r1
        mov lr, r1
    mw16: cmp r2, #16
        blo mw4
        stmia r0!, {r1, r3, r12, lr}
        sub r2, r2, #16
        b mw16
    mw4: cmp r2, #4
        blo mb
        str r1, [r0], #4
        sub r2, r2, #4
        b mw4
    mb: cmp r2, #0
        beq md
    mbl: strb r1, [r0], #1
        subs r2, r2, #1
        bne mbl
    md: pop {r0, lr}
        bx lr
    """,
    # 16 memcmp(a, b, n) -> first difference (a[i] - b[i]) or 0
    16: """
        mov r3, #0
        cmp r2, #0
        beq mcd
    mcl: ldrb r3, [r0], #1
        ldrb r12, [r1], #1
        subs r3, r3, r12
        bne mcd
        subs r2, r2, #1
        bne mcl
    mcd: mov r0, r3
        bx lr
    """,
    # 20/23 unsigned divide r1 / r0 -> r0 quotient, r1 remainder (x/0 -> 0, x)
    20: """
        cmp r0, #0
        bxeq lr
        mov r2, r0
        mov r0, #0
        mov r3, #1
    us: cmp r2, r1
        bhs ul
        tst r2, #0x80000000
        bne ul
        lsl r2, r2, #1
        lsl r3, r3, #1
        b us
    ul: cmp r1, r2
        subhs r1, r1, r2
        orrhs r0, r0, r3
        lsrs r3, r3, #1
        lsr r2, r2, #1
        bne ul
        bx lr
    """,
    # 64-bit multiply (r1:r0) * (r3:r2) -> r1:r0
    24: """
        push {r4, lr}
        mul r4, r0, r3
        mla r4, r1, r2, r4
        umull r12, lr, r0, r2
        add r1, lr, r4
        mov r0, r12
        pop {r4, lr}
        bx lr
    """,
    # 64-bit logical shift right (r1:r0) >> (r2 & 63)
    25: """
        and r2, r2, #63
        cmp r2, #32
        blo small
        sub r2, r2, #32
        lsr r0, r1, r2
        mov r1, #0
        bx lr
    small: rsb r3, r2, #32
        lsr r0, r0, r2
        orr r0, r0, r1, lsl r3
        lsr r1, r1, r2
        bx lr
    """,
    # 51 index of the lowest zero bit (32 if none)
    51: """
        mov r1, r0
        mov r0, #0
    fl: tst r1, #1
        bxeq lr
        lsr r1, r1, #1
        add r0, r0, #1
        cmp r0, #32
        bne fl
        bx lr
    """,
}
# Routines built on the unsigned divide: {index: asm with UDIV placeholder}
NATIVE_CALLS = {
    # 21 unsigned remainder r1 % r0 -> r0
    21: """
        push {lr}
        bl UDIV
        mov r0, r1
        pop {lr}
        bx lr
    """,
    # 22 signed divide r1 / r0 -> r0 quotient, r1 remainder (sign of dividend)
    22: """
        push {r4, r5, lr}
        mov r4, r1
        eor r5, r0, r1
        cmp r0, #0
        rsblt r0, r0, #0
        cmp r1, #0
        rsblt r1, r1, #0
        bl UDIV
        cmp r5, #0
        rsblt r0, r0, #0
        cmp r4, #0
        rsblt r1, r1, #0
        pop {r4, r5, lr}
        bx lr
    """,
}
NATIVE_ALIAS = {18: 17, 23: 20}


def _assemble_native():
    from keystone import Ks, KS_ARCH_ARM, KS_MODE_ARM
    ks = Ks(KS_ARCH_ARM, KS_MODE_ARM)
    addr = {}; blob = bytearray(); base = NATIVE_BASE
    def put(i, src):
        a = base + len(blob)
        enc, _ = ks.asm(src, a)
        addr[i] = a; blob.extend(bytes(enc))
        while len(blob) % 16: blob.extend(struct.pack('<I', BX_LR))
    for i, src in NATIVE_ASM.items(): put(i, src)
    for i, src in NATIVE_CALLS.items(): put(i, src.replace('UDIV', hex(addr[20])))
    for i, j in NATIVE_ALIAS.items(): addr[i] = addr[j]
    return addr, bytes(blob)


class RomHLE:
    def __init__(self, m):
        self.m = m; uc = m.uc
        uc.mem_write(ROM_PTR, struct.pack('<I', TABLE))
        native, blob = _assemble_native()
        if os.environ.get('U5_ROM_PY'): native = {}     # A/B switch: all-Python HLE
        uc.mem_write(NATIVE_BASE, blob)
        entries = []
        for i in range(N):
            if i in native:
                entries.append(native[i])
            elif i in ARM_CODE:
                a = CODE + 0x20 * i
                uc.mem_write(a, b''.join(struct.pack('<I', w) for w in ARM_CODE[i]))
                entries.append(a)
            else:
                entries.append(STUBS + 4 * i)
        uc.mem_write(TABLE, b''.join(struct.pack('<I', e) for e in entries))
        uc.mem_write(STUBS, struct.pack('<I', BX_LR) * N)
        uc.hook_add(UC_HOOK_CODE, self._call, begin=STUBS, end=STUBS + 4 * N - 1)
        self.calls = {}; self.unknown = {}

    def _call(self, uc, addr, size, ud):
        i = (addr - STUBS) // 4
        r = [uc.reg_read(UC_ARM_REG_R0 + k) for k in range(4)]
        self.calls[i] = self.calls.get(i, 0) + 1
        out0 = out1 = None
        if i == 17 or i == 18:                       # memcpy / memmove
            if r[2]: self.m.vwrite(r[0], self.m.vread(r[1], r[2]))
            out0 = r[0]
        elif i == 19:                                # memset
            if r[2]: self.m.vwrite(r[0], bytes([r[1] & 0xFF]) * r[2])
            out0 = r[0]
        elif i == 16:                                # memcmp(a, b, n)
            a = self.m.vread(r[0], r[2]) if r[2] else b''
            b = self.m.vread(r[1], r[2]) if r[2] else b''
            out0 = next(((x - y) & 0xFFFFFFFF for x, y in zip(a, b) if x != y), 0)
        elif i == 23:                                # unsigned divide, r1 / r0 (seen: secs/86400, days/7)
            if r[0]: out0, out1 = r[1] // r[0], r[1] % r[0]
            else: out0, out1 = 0, r[1]
        elif i == 25:                                # 64-bit logical shift right: (r1:r0) >> r2
            v = ((r[1] << 32) | r[0]) >> (r[2] & 63)
            out0, out1 = v & 0xFFFFFFFF, v >> 32
        elif i == 27:                                # soft-float double multiply (r1:r0) * (r3:r2)
            dbl = lambda lo, hi: struct.unpack('<d', struct.pack('<II', lo, hi))[0]
            try: p = dbl(r[0], r[1]) * dbl(r[2], r[3])
            except OverflowError: p = float('inf')
            out0, out1 = struct.unpack('<II', struct.pack('<d', p))
        elif i == 51:                                # find first zero bit (bitmap allocator)
            v = r[0]; out0 = next((b for b in range(32) if not (v >> b) & 1), 32)
        elif i == 20:                                # __rt_udiv: r1 / r0 (r0 = divisor!)
            if r[0]: out0, out1 = r[1] // r[0], r[1] % r[0]
            else: out0, out1 = 0, r[1]
        elif i == 22:                                # __rt_sdiv: signed r1 / r0
            s = lambda x: x - (1 << 32) if x & 0x80000000 else x
            a, b = s(r[1]), s(r[0])
            if b:
                q = abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)
                out0, out1 = q, a - q * b
            else: out0, out1 = 0, a
        elif i == 21:                                # unsigned remainder: r1 % r0
            out0 = r[1] % r[0] if r[0] else r[1]
        elif i == 24:                                # 64-bit multiply
            a = r[0] | (r[1] << 32); b = r[2] | (r[3] << 32)
            p = (a * b) & 0xFFFFFFFFFFFFFFFF
            out0, out1 = p & M32, p >> 32
        else:
            lr = uc.reg_read(UC_ARM_REG_LR)
            n = self.unknown.get(i, 0) + 1; self.unknown[i] = n
            if n <= 3:
                print(f"[rom] unknown export #{i}({', '.join(hex(x) for x in r)}) from LR=0x{lr:X} -> 0")
            out0 = 0
        uc.reg_write(UC_ARM_REG_R0, out0 & M32)
        if out1 is not None: uc.reg_write(UC_ARM_REG_R1, out1 & M32)
