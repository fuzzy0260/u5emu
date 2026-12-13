"""Disassemble firmware at an address from a decrypted SB boot section.
Usage: python -I disasm_at.py <sec.bin> <addr_hex> <arm|thumb> [n=50]"""
import sys, struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

def flat(data):
    mem={}; pos=0; n=len(data)
    while pos+16<=n:
        op=data[pos+1]; a,l,d=struct.unpack_from('<III',data,pos+4)
        if op==2:
            for i,b in enumerate(data[pos+16:pos+16+l]): mem[a+i]=b
            pos+=16+((l+15)&~15)
        elif op==3:
            pat=struct.pack('<I',d)
            for i in range(l): mem[a+i]=pat[i&3]
            pos+=16
        elif op in (4,5,1,6,0): pos+=16
        else: break
    return mem

data=open(sys.argv[1],'rb').read()
addr=int(sys.argv[2],16)
mode=sys.argv[3] if len(sys.argv)>3 else 'arm'
n=int(sys.argv[4]) if len(sys.argv)>4 else 50
mem=flat(data)
buf=bytes(mem.get(addr+i,0) for i in range(n*4+8))
md=Cs(CS_ARCH_ARM, CS_MODE_THUMB if mode=='thumb' else CS_MODE_ARM)
c=0
for i in md.disasm(buf, addr):
    print(f"0x{i.address:08X}  {i.mnemonic}\t{i.op_str}")
    c+=1
    if c>=n: break
