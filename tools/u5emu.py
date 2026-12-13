"""
YP-U5 (STMP3770/ARM926) emulator core - Phase 2.
Boots section-0 firmware to the RTOS idle loop, then can inject timer interrupts
through the firmware's own IRQ path so the scheduler advances.

Usage:
  python -I u5emu.py <sec0.bin> dump     # boot to idle, dump ISR table / IRQ info
  python -I u5emu.py <sec0.bin> run [irq] [ticks]  # inject timer IRQ #irq, N ticks
"""
import sys, struct, collections
from collections import deque
from unicorn import *
from unicorn.arm_const import *
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM

RAM_LO=(0x0,0x400000); DRAM=(0x40000000,0x4000000); MMIO=(0x80000000,0x100000)
HIVEC=(0xFFFF0000,0x1000); RETTRAP=0xF0000000; STACK0=0x3FF00
WFI_PC=0x20708
md_t=Cs(CS_ARCH_ARM,CS_MODE_THUMB); md_a=Cs(CS_ARCH_ARM,CS_MODE_ARM)

class U5:
    def __init__(self, sec0):
        self.data=open(sec0,'rb').read()
        self.uc=uc=Uc(UC_ARCH_ARM,UC_MODE_ARM)
        try: uc.ctl_set_cpu_model(UC_CPU_ARM_926)
        except Exception as e: print("[!] cpu:",e)
        for b,s in (RAM_LO,DRAM,MMIO,HIVEC): uc.mem_map(b,s)
        uc.mem_map(RETTRAP&0xFFFFF000,0x1000)
        self.n=0; self.cap=0; self.stop=None
        self.poll=collections.Counter(); self.block=collections.Counter()
        self.pending_irq=None; self.irq_injected=0; self.inject_irq=None
        self.at_wfi=False; self.wfi_hits=0
        self.ring=deque(maxlen=600); self.trace_ring=True
        self.mmlog_blocks=set(); self.mmlog=[]; self.mmlog_max=600
        uc.hook_add(UC_HOOK_CODE,self._code)
        uc.hook_add(UC_HOOK_MEM_READ|UC_HOOK_MEM_WRITE,self._mmio,begin=MMIO[0],end=MMIO[0]+MMIO[1]-1)
        uc.hook_add(UC_HOOK_INTR,self._intr)
        uc.hook_add(UC_HOOK_MEM_READ_UNMAPPED|UC_HOOK_MEM_WRITE_UNMAPPED|UC_HOOK_MEM_FETCH_UNMAPPED,self._unmapped)

    def _code(self,uc,addr,size,ud):
        self.n+=1
        if self.trace_ring:
            cpsr=uc.reg_read(UC_ARM_REG_CPSR)
            self.ring.append((addr, size, 1 if cpsr&0x20 else 0))
        if size==4:
            w=int.from_bytes(uc.mem_read(addr,4),'little')
            if (w&0x0F100010)==0x0E000010 and ((w>>8)&0xF)==15:
                crn=(w>>16)&0xF; crm=w&0xF; op2=(w>>5)&7; rt=(w>>12)&0xF
                if crn==1 and crm==0 and op2==0 and rt<=12:   # SCTLR: keep MMU off
                    v=uc.reg_read(UC_ARM_REG_R0+rt)
                    if v&1: uc.reg_write(UC_ARM_REG_R0+rt, v&~1)
        if addr==WFI_PC:
            self.wfi_hits+=1; self.at_wfi=True
            if self.inject_irq is not None:
                self._deliver(self.inject_irq)
            else:
                self.stop='reached WFI idle'; uc.emu_stop()
        if self.n>=self.cap:
            self.stop=f'cap {self.cap}'; uc.emu_stop()

    def _deliver(self, irq):
        uc=self.uc
        cpsr=uc.reg_read(UC_ARM_REG_CPSR)
        if cpsr&0x80: return           # IRQ masked
        pc=uc.reg_read(UC_ARM_REG_PC)
        new=(cpsr&~0x1F)|0x12; new|=0x80; new&=~0x20   # IRQ mode, mask IRQ, ARM
        uc.reg_write(UC_ARM_REG_CPSR,new)              # switch banks
        uc.reg_write(UC_ARM_REG_LR,(pc+4)&0xFFFFFFFF)  # LR_irq = PC+4
        uc.reg_write(UC_ARM_REG_SPSR,cpsr)
        uc.reg_write(UC_ARM_REG_PC,0x18)
        self.pending_irq=irq; self.irq_injected+=1

    def _mmio(self,uc,access,addr,size,value,ud):
        self.block[addr&0xFFFFF000]+=1
        if self.mmlog_blocks and (addr&0xFFFFF000) in self.mmlog_blocks and len(self.mmlog)<self.mmlog_max:
            pc=uc.reg_read(UC_ARM_REG_PC)
            if access==UC_MEM_WRITE: v=value
            else: v=int.from_bytes(uc.mem_read(addr,size),'little')
            self.mmlog.append((self.n,pc,'W' if access==UC_MEM_WRITE else 'R',addr,size,v))
        if access==UC_MEM_WRITE:
            self.poll[addr]=0
            # ICOLL ack (any write to levelack region) clears pending
            if addr in (0x80000010,0x80000018) or (addr&0xFFFFF000)==0x80000000:
                pass
        else:
            # HW_ICOLL_VECTOR read -> return pending irq << 2
            if addr==0x80000000 and self.pending_irq is not None:
                uc.mem_write(0x80000000,(self.pending_irq<<2).to_bytes(4,'little'))
                return
            self.poll[addr]+=1
            if self.poll[addr]>6:
                inj=0xFFFFFFFF if (self.poll[addr]&1) else 0
                uc.mem_write(addr,(inj&((1<<(size*8))-1)).to_bytes(size,'little'))

    def _intr(self,uc,intno,ud):
        self.stop=f'intr {intno} at 0x{uc.reg_read(UC_ARM_REG_PC):X}'; uc.emu_stop()
    def _unmapped(self,uc,access,addr,size,value,ud):
        k={16:'R',17:'W',18:'X',20:'W',21:'R',22:'X'}.get(access,'?')
        self.stop=f'UNMAPPED {k} 0x{addr:X} sz{size} PC0x{uc.reg_read(UC_ARM_REG_PC):X}'
        uc.emu_stop(); return False

    def _run(self,entry,cap):
        uc=self.uc; self.cap=self.n+cap; self.stop=None
        uc.reg_write(UC_ARM_REG_CPSR,uc.reg_read(UC_ARM_REG_CPSR)&~0x20)
        try: uc.emu_start(entry,0,0,0)
        except UcError as e:
            if not self.stop: self.stop=f'UcError {e} PC0x{uc.reg_read(UC_ARM_REG_PC):X}'

    def boot_to_idle(self):
        uc=self.uc; pos=0; n=len(self.data)
        uc.reg_write(UC_ARM_REG_SP,STACK0); uc.reg_write(UC_ARM_REG_LR,RETTRAP)
        while pos+16<=n:
            op=self.data[pos+1]; a,l,d=struct.unpack_from('<III',self.data,pos+4)
            if op==2: uc.mem_write(a,self.data[pos+16:pos+16+l]); pos+=16+((l+15)&~15)
            elif op==3: uc.mem_write(a,bytes(struct.pack('<I',d)[i&3] for i in range(l))); pos+=16
            elif op==5:  # CALL stub (run 0x130; skip 0xEC which is DRAM cal and crashes)
                if a==0x130:
                    uc.reg_write(UC_ARM_REG_R0,d); uc.reg_write(UC_ARM_REG_R1,0)
                    uc.reg_write(UC_ARM_REG_LR,RETTRAP); uc.reg_write(UC_ARM_REG_SP,STACK0)
                    # stop CALL when it returns to RETTRAP
                    self.cap=self.n+4000000; self.stop=None
                    uc.reg_write(UC_ARM_REG_CPSR,uc.reg_read(UC_ARM_REG_CPSR)&~0x20)
                    try: uc.emu_start(a,RETTRAP,0,0)
                    except UcError: pass
                pos+=16
            elif op==4:  # JUMP final -> run until WFI idle
                self._run(a,20000000); pos+=16
            elif op in (0,1,6): pos+=16
            else: break

def w32(uc,a): return int.from_bytes(uc.mem_read(a,4),'little')

TX_IDS = {
    0x54485244:'THREAD', 0x51554555:'QUEUE', 0x53454D41:'SEMAPHORE',
    0x4456444E:'EVENTFLAGS', 0x4D555445:'MUTEX', 0x424C4F43:'BLOCKPOOL',
    0x42595445:'BYTEPOOL', 0x4154494D:'TIMER',
}
TX_STATE = {0:'READY',1:'COMPLETED',2:'TERMINATED',3:'SUSPENDED',4:'SLEEP',
            5:'QUEUE_SUSP',6:'SEMAPHORE_SUSP',7:'EVENT_FLAG',8:'BLOCK_MEM',
            9:'BYTE_MEM',10:'IO_DRIVER',13:'MUTEX_SUSP'}

def cstr(uc,a,maxn=40):
    if not (0x1000 <= a < 0x400000 or 0x40000000 <= a < 0x44000000): return None
    try: b=bytes(uc.mem_read(a,maxn))
    except Exception: return None
    s=b.split(b'\0')[0]
    if len(s)<2 or any(c<0x20 or c>0x7E for c in s): return None
    return s.decode('ascii')

def scan_threadx(uc):
    """Scan RAM for ThreadX control blocks (by ID magic) and describe them."""
    regions=[(0x0,0x400000),(0x40000000,0x400000)]
    found=[]
    for base,size in regions:
        blob=bytes(uc.mem_read(base,size))
        for off in range(0,size-4,4):
            v=int.from_bytes(blob[off:off+4],'little')
            if v in TX_IDS: found.append((base+off,TX_IDS[v]))
    objs={a:t for a,t in found}
    def sw32(a):
        try: return w32(uc,a)
        except Exception: return 0
    def objname(a):
        # most TX objects have name ptr at +4; thread name at +0x28 or +0x2C
        return cstr(uc,sw32(a+4))
    print(f"[threadx] {len(found)} candidate control blocks")
    for a,t in found:
        if t=='THREAD':
            n1=cstr(uc,w32(uc,a+0x28)); n2=cstr(uc,w32(uc,a+0x2C))
            name=n1 or n2 or '?'
            prio=w32(uc,a+0x30); st=w32(uc,a+0x34)
            entry=w32(uc,a+0x48); runs=w32(uc,a+0x04)
            wob=w32(uc,a+0x70); tmo=w32(uc,a+0x50)
            wdesc=''
            if st not in (0,1,2):
                wt=objs.get(wob,None)
                if wt is None and (0x1000<=wob<0x400000 or 0x40000000<=wob<0x44000000):
                    idv=sw32(wob); wt=TX_IDS.get(idv,'?')
                wn=objname(wob) if wob else None
                wdesc=f" waits on {wt} @0x{wob:X} '{wn}' tmo=0x{tmo:X}"
            print(f"  THREAD @0x{a:08X} '{name}' prio={prio} state={TX_STATE.get(st,st)} "
                  f"entry=0x{entry:X} runs={runs}{wdesc}")
    for a,t in found:
        if t in ('QUEUE','SEMAPHORE','EVENTFLAGS','MUTEX'):
            nm=objname(a)
            extra=''
            if t=='QUEUE':
                extra=f" msgsize={w32(uc,a+8)} cap={w32(uc,a+0xC)} enq={w32(uc,a+0x10)} susp={w32(uc,a+0x2C)}"
            elif t=='SEMAPHORE':
                extra=f" count={w32(uc,a+8)}"
            elif t=='EVENTFLAGS':
                extra=f" flags=0x{w32(uc,a+8):X}"
            if nm: print(f"  {t:10s} @0x{a:08X} '{nm}'{extra}")

def main():
    sec0=sys.argv[1]; cmd=sys.argv[2] if len(sys.argv)>2 else 'dump'
    emu=U5(sec0); uc=emu.uc
    emu.boot_to_idle()
    print(f"[boot] {emu.n} insns, stop={emu.stop}, PC=0x{uc.reg_read(UC_ARM_REG_PC):X}, wfi_hits={emu.wfi_hits}")

    if cmd=='mmlog':
        ticks_cap=int(sys.argv[3]); blocks={int(x,16) for x in sys.argv[4].split(',')}
        emu.mmlog_blocks=blocks
        emu.inject_irq=28; emu.cap=emu.n+ticks_cap; emu.stop=None
        uc.reg_write(UC_ARM_REG_CPSR,uc.reg_read(UC_ARM_REG_CPSR)&~0x20)
        try: uc.emu_start(uc.reg_read(UC_ARM_REG_PC),0,0,0)
        except UcError: pass
        print(f"[mmlog] ticks={emu.irq_injected}, {len(emu.mmlog)} accesses logged")
        for (n,pc,k,a,sz,v) in emu.mmlog:
            print(f"  #{n:>9} PC=0x{pc:06X} {k} 0x{a:08X} = 0x{v:0{sz*2}X}")
        return

    if cmd=='threads':
        ticks_cap=int(sys.argv[3]) if len(sys.argv)>3 else 0
        if ticks_cap:
            emu.inject_irq=28; emu.cap=emu.n+ticks_cap; emu.stop=None
            uc.reg_write(UC_ARM_REG_CPSR,uc.reg_read(UC_ARM_REG_CPSR)&~0x20)
            try: uc.emu_start(uc.reg_read(UC_ARM_REG_PC),0,0,0)
            except UcError: pass
            print(f"[threads] after {emu.irq_injected} injected ticks")
        scan_threadx(uc)
        return

    if cmd=='trace':
        nshow=int(sys.argv[3]) if len(sys.argv)>3 else 150
        entries=list(emu.ring)[-nshow:]
        print(f"[trace] last {len(entries)} insns before idle/WFI:")
        for (pc,size,th) in entries:
            try:
                code=bytes(uc.mem_read(pc,size)); md=md_t if th else md_a
                ins=next(md.disasm(code,pc),None)
                txt=f"{ins.mnemonic} {ins.op_str}" if ins else "?"
            except Exception: txt="?"
            print(f"  0x{pc:08X}[{'T' if th else 'A'}] {txt}")
        return

    if cmd=='dump':
        # ISR table base from handler 0x23ABC (Thumb): ldr r3,[pc,#0x58]; pc=(0x23ABC+4)&~3=0x23AC0 -> +0x58=0x23B18
        L=w32(uc,0x23B18)
        print(f"[dump] ISR table base L=0x{L:08X}")
        ack=w32(uc,0x23B20); print(f"[dump] ICOLL ACK reg ptr=0x{ack:08X}")
        nest=w32(uc,0x222C4); print(f"[dump] nesting counter ptr=0x{nest:08X}")
        print("[dump] registered IRQs (fn@ L+0x40+irq*8):")
        for irq in range(128):
            fn=w32(uc,L+0x40+irq*8); arg=w32(uc,L+0x40+irq*8+4)
            if fn not in (0,0xFFFFFFFF):
                ctl=uc.mem_read(L+irq,1)[0]
                print(f"    IRQ {irq:3d}: fn=0x{fn:08X} arg=0x{arg:08X} ctl=0x{ctl:02X}")
    elif cmd=='run':
        irq=int(sys.argv[3]) if len(sys.argv)>3 else 28
        runcap=int(sys.argv[4]) if len(sys.argv)>4 else 20000000
        emu.inject_irq=irq
        emu.block.clear()                      # count MMIO touched AFTER idle
        n0=emu.n
        print(f"[run] injecting timer IRQ #{irq}, cap {runcap}")
        emu.cap=emu.n+runcap; emu.stop=None
        uc.reg_write(UC_ARM_REG_CPSR,uc.reg_read(UC_ARM_REG_CPSR)&~0x20)
        try: uc.emu_start(uc.reg_read(UC_ARM_REG_PC),0,0,0)
        except UcError as e:
            if not emu.stop: emu.stop=f'UcError {e}'
        print(f"[run] +{emu.n-n0} insns, stop={emu.stop}, PC=0x{uc.reg_read(UC_ARM_REG_PC):X}, IRQs injected={emu.irq_injected}")
        if len(sys.argv)>5 and sys.argv[5]=='trace':
            print("[run] last 120 insns:")
            for (pc,size,th) in list(emu.ring)[-120:]:
                try:
                    code=bytes(uc.mem_read(pc,size)); md=md_t if th else md_a
                    ins=next(md.disasm(code,pc),None)
                    txt=f"{ins.mnemonic} {ins.op_str}" if ins else "?"
                except Exception: txt="?"
                print(f"  0x{pc:08X}[{'T' if th else 'A'}] {txt}")
        print("[run] MMIO blocks touched after idle:")
        for b in sorted(emu.block):
            tag={0x80030000:' <- LCDIF (display!)',0x80068000:' TIMROT',0x80000000:' ICOLL'}.get(b,'')
            print(f"    0x{b:08X} x{emu.block[b]}{tag}")

if __name__=='__main__': main()
