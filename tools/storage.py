"""
Drive-level storage HLE for the YP-U5 firmware (SigmaTel SDK logical drive layer).

The firmware keeps
    g_MediaTable  @0x2F458  {LogicalMedia*, MediaApi*}     count @0x828
    g_DriveTable  @0x2F530  {LogicalDrive*, DriveApi*}     count @0x2F468 (6 slots in the image)
    data drive number @0x830
We replace the API pointers with our own stub tables (Thumb `bx lr` stubs at STUB_BASE,
each with a Unicorn code hook that does the work and sets r0), and fill the six
LogicalDrive objects according to the firmware's own default allocation table (0x2F470):
    drive 0 system 0x50 | 1 data 0x0A | 2 hidden 0x0B | 3 hidden 0x0C | 4 system 0x60 | 5 system 0x70

LogicalDrive fields (from the generic DriveGetInfo code at 0x105BC):
    +00 u8 initialized  +01 u8 present  +03 u8 write-protected
    +04 u32 sectors     +08 u32 type    +0C u32 tag     +10 ptr media
    +14 u64 size bytes  +1C u32 sector size  +20 u32 native sector size
    +24 u32 native sectors  +2C u32 erase size
"""
import os, struct
from unicorn import UC_HOOK_CODE
from unicorn.arm_const import *

STUB_BASE = 0xFFFFB000      # in the (identity-mapped) ROM window: reachable with the MMU on
NULL_CTX = STUB_BASE + 0xC00   # 64 zero bytes: empty driver context
MEDIA_TABLE, DRIVE_TABLE = 0x2F458, 0x2F530
DRIVE_COUNT, DATA_DRIVE_NUM = 0x2F468, 0x830
DRIVE_OBJS = [0x32A08, 0x32A44, 0x32A80, 0x32ABC, 0x32AF8, 0x32B34]
MEDIA_INIT_WRAPPER = 0x1092C
ERR_UNSUPPORTED = 0xF0208005
# first 16 bytes of the MediaInit wrapper (identical in 1.10 and 1.57)
MEDIA_INIT_SIG = '30b5041c002327480370274803689c42'


def locate(sb_section):
    """Find the media/drive tables in a boot section (addresses move between
    firmware versions). Defaults above are firmware 1.10; 1.57 is found by pattern:
    g_DriveTable = 6 {obj, api} pairs with objects 0x3C apart, g_MediaTable 0xD8 before it."""
    global MEDIA_TABLE, DRIVE_TABLE, DRIVE_COUNT, DRIVE_OBJS, MEDIA_INIT_WRAPPER
    img = bytearray(0x100000); pos = 0
    while pos + 16 <= len(sb_section):
        op = sb_section[pos + 1]; a, l, _ = struct.unpack_from('<III', sb_section, pos + 4)
        if op == 2:
            if a + l <= len(img): img[a:a + l] = sb_section[pos + 16:pos + 16 + l]
            pos += 16 + ((l + 15) & ~15)
        elif op == 4: break
        else: pos += 16
    w = lambda a: struct.unpack_from('<I', img, a)[0]
    k = img.find(bytes.fromhex(MEDIA_INIT_SIG))
    if k < 0: raise RuntimeError('MediaInit wrapper not found in boot section')
    MEDIA_INIT_WRAPPER = k
    # wrapper+0x1C: 'ldr r0,[pc,#imm]' -> &g_MediaTable ; g_DriveTable follows 0xD8 later
    h = int.from_bytes(img[k + 0x1C:k + 0x1E], 'little')
    assert (h & 0xF800) == 0x4800, 'unexpected MediaInit wrapper layout'
    MEDIA_TABLE = w(((k + 0x1C + 4) & ~3) + (h & 0xFF) * 4)
    DRIVE_TABLE = MEDIA_TABLE + 0xD8; DRIVE_COUNT = MEDIA_TABLE + 0x10
    o0 = w(DRIVE_TABLE)
    DRIVE_OBJS = [o0 + 0x3C * i for i in range(6)]
    return dict(media=MEDIA_TABLE, drives=DRIVE_TABLE, count=DRIVE_COUNT,
                objs=DRIVE_OBJS[0], media_init=MEDIA_INIT_WRAPPER)


class Backing:
    """Sector store over a byte source, with optional write-through file."""
    def __init__(self, sector, data=None, path=None, offset=0, size=None, writable=False):
        self.sector = sector; self.data = data; self.path = path; self.offset = offset
        self.writable = writable; self.overlay = {}
        self.f = open(path, 'r+b' if writable else 'rb') if path else None
        if size is None:
            size = len(data) if data is not None else os.path.getsize(path) - offset
        self.size = size; self.nsect = (size + sector - 1) // sector

    def read(self, n):
        if n in self.overlay: return self.overlay[n]
        a = n * self.sector
        if self.f:
            self.f.seek(self.offset + a); b = self.f.read(self.sector)
        else:
            b = self.data[a:a + self.sector]
        return b + b'\0' * (self.sector - len(b))

    def write(self, n, b):
        if self.f and self.writable:
            self.f.seek(self.offset + n * self.sector); self.f.write(b)
        else:
            self.overlay[n] = bytes(b)

    def flush(self):
        if self.f and self.writable: self.f.flush()


class StorageHLE:
    def __init__(self, m, firmware_sb, data_image=None, data_sector=512, state_dir=None):
        self.m = m; uc = m.uc
        self.layout = locate(m.data)
        print('[hle] layout: ' + ' '.join(f'{k}=0x{v:X}' for k, v in self.layout.items()))
        # U5_VOLATILE=1: every drive keeps its writes in memory only, so repeated
        # runs start from the same on-disk state (for debugging).
        self.volatile = os.environ.get('U5_VOLATILE') == '1'
        if self.volatile: print('[hle] volatile mode: drive writes are not saved')
        def persist(name, sector, size):
            """Writable drive kept in <state_dir>/<name>; created blank on first use."""
            p = os.path.join(state_dir, name)
            if not os.path.exists(p):
                with open(p, 'wb') as f: f.truncate(size)
            if self.volatile:
                fmt_needed = name == 'hidden_0B.bin'
                if fmt_needed:                                   # formatting must reach disk
                    return Backing(sector, path=p, size=size, writable=True)
            return Backing(sector, path=p, size=size, writable=not self.volatile)
        if data_image and os.path.exists(data_image):
            off = 0; size = os.path.getsize(data_image)
            if data_image.lower().endswith('.vhd'): size -= 512      # fixed VHD footer
            data = Backing(data_sector, path=data_image, offset=off, size=size,
                           writable=not self.volatile)
        else:
            data = Backing(data_sector, data=b'', size=64 * 1024 * 1024)   # blank 64 MB
        MB = 1024 * 1024
        if state_dir:
            # system drives start blank: the firmware's own Live Update installs
            # a:/YP-U5.rom into them, exactly as on the real player.
            os.makedirs(state_dir, exist_ok=True)
            sysd = lambda t: persist(f'sys_{t:02X}.bin', 2048, 16 * MB)
            def hid(t, s):
                b = persist(f'hidden_{t:02X}.bin', 512, s)
                # drive 0x0B: purpose unknown (the firmware only reads its sector 0
                # and never formats it). Give a blank one the FAT layout the
                # firmware itself writes to 0x0C (e:), so it at least mounts.
                if t == 0x0B and not any(b.read(0)):
                    import format_fat
                    b.f.flush(); print('[hle] formatted hidden drive 0x0B:', format_fat.format_fat(b.path))
                if self.volatile and b.writable:                 # back to read-only + overlay
                    b = Backing(512, path=b.path, size=s, writable=False)
                return b
        else:
            fw = open(firmware_sb, 'rb').read()
            sysd = lambda t: Backing(2048, data=fw)
            hid = lambda t, s: Backing(512, data=b'', size=s)
        # (number, type, tag, backing)
        # slot order follows the static table: slots 0-2 use the NAND data-drive API,
        # slots 3-5 the system-drive API; FS device 0 = slot 0 = data drive.
        self.drives = [
            (0, 0, 0x0A, data),
            (1, 2, 0x0B, hid(0x0B, 32 * MB)),
            # 0x0C is the player's e: (settings, play queue, music DB 'e:/stdb*').
            # The DB file sizes scale with this drive's size in MB (data file =
            # MB * 2 KB) while its first record sits at 100 KB: below ~40 MB the
            # DB can never be created and the player powers off. 64 MB is safe.
            (2, 2, 0x0C, hid(0x0C, 64 * MB)),
            (3, 1, 0x50, sysd(0x50)),
            (4, 1, 0x60, sysd(0x60)),
            (5, 1, 0x70, sysd(0x70)),
        ]
        self.by_obj = {DRIVE_OBJS[i]: d for i, d in enumerate(self.drives)}
        self.log = []; self.reads = {}; self.writes = {}
        # stubs
        self.stubs = {}
        names_media = ['m_init', 'm_alloc', 'm_discover', 'm_table', 'm_getinfo', 'm_setinfo',
                       'm_erase', 'm_shutdown', 'm_x8', 'm_x9']
        names_drive = ['d_init', 'd_getinfo', 'd_setinfo', 'd_read', 'd_write', 'd_erase',
                       'd_flush', 'd_x7', 'd_x8', 'd_x9']
        code = bytearray()
        addr = STUB_BASE
        for nm in names_media + names_drive:
            self.stubs[addr] = nm; code += b'\x70\x47\xc0\x46'   # bx lr ; nop
            uc.hook_add(UC_HOOK_CODE, self._stub, begin=addr, end=addr)
            addr += 4
        self.media_api = addr; addr += 4 * len(names_media)
        self.drive_api = addr; addr += 4 * len(names_drive)
        self.m.vwrite(STUB_BASE, bytes(code))
        stub_of = {v: k for k, v in self.stubs.items()}
        self.m.vwrite(self.media_api, b''.join(struct.pack('<I', stub_of[n] | 1) for n in names_media))
        self.m.vwrite(self.drive_api, b''.join(struct.pack('<I', stub_of[n] | 1) for n in names_drive))
        uc.hook_add(UC_HOOK_CODE, self._patch_tables, begin=MEDIA_INIT_WRAPPER, end=MEDIA_INIT_WRAPPER)
        self.patched = False

    # ------------------------------------------------------------------
    def w32(self, a, v): self.m.vwrite(a, struct.pack('<I', v & 0xFFFFFFFF))
    def r32(self, a): return int.from_bytes(self.m.vread(a, 4), 'little')

    def _patch_tables(self, uc, addr, size, ud):
        if self.patched: return
        self.patched = True
        self.w32(MEDIA_TABLE + 4, self.media_api)
        for i in range(len(self.drives)):
            self.w32(DRIVE_TABLE + 8 * i, DRIVE_OBJS[i])
            self.w32(DRIVE_TABLE + 8 * i + 4, self.drive_api)
        self.note('patched media/drive API tables')

    def _fill_drives(self):
        uc = self.m.uc; media = self.r32(MEDIA_TABLE)
        for i, (num, typ, tag, b) in enumerate(self.drives):
            o = DRIVE_OBJS[i]
            self.m.vwrite(o, b'\0' * 0x3C)
            self.m.vwrite(o + 1, b'\x01')                        # present
            self.w32(o + 0x04, b.nsect); self.w32(o + 0x08, typ); self.w32(o + 0x0C, tag)
            self.w32(o + 0x10, media)
            self.m.vwrite(o + 0x14, struct.pack('<Q', b.nsect * b.sector))
            self.w32(o + 0x1C, b.sector); self.w32(o + 0x20, b.sector)
            self.w32(o + 0x24, b.nsect); self.w32(o + 0x2C, b.sector * 64)
            self.w32(o + 0x30, media)        # owning media (flush path reads media+0x20)
            # +0x38: NAND-mapper context of data/hidden drives; the firmware's
            # flush walks ctx->entries[ctx->count]. An empty context (count 0).
            self.w32(o + 0x38, NULL_CTX)
        self.w32(DRIVE_COUNT, len(self.drives))
        if media: self.m.vwrite(media + 4, b'\x01')             # media initialised

    def note(self, s):
        self.log.append((self.m.t, s))
        if self.m.echo_log: print(f"[hle t={self.m.t/1e8:7.3f}s] {s}")

    def _stub(self, uc, addr, size, ud):
        nm = self.stubs[addr]
        r = [uc.reg_read(UC_ARM_REG_R0 + i) for i in range(4)]
        ret = 0
        if nm == 'm_init':
            if self.r32(MEDIA_TABLE): self.m.vwrite(self.r32(MEDIA_TABLE) + 4, b'\x01')
            self.note('MediaInit -> 0')
        elif nm == 'm_discover':
            self._fill_drives(); self.note(f'MediaDiscoverAllocation -> {len(self.drives)} drives')
        elif nm == 'd_init':
            d = self.by_obj.get(r[0])
            self.m.vwrite(r[0], b'\x01')
            self.note(f'DriveInit tag=0x{d[2]:02X}' if d else f'DriveInit ? obj=0x{r[0]:X}')
        elif nm == 'd_getinfo' and r[1] == 0x11:
            # system drive: locate an SB section by tag (the VMI pager asks for 'pvmi').
            # buffer in: [tag]  out: [tag, length, byte offset] inside the stored .sb
            d = self.by_obj.get(r[0]); tag = self.r32(r[2]); ret = ERR_UNSUPPORTED
            if d and d[1] == 1:
                b = d[3]; hdr = b.read(0)
                hb, sc = struct.unpack_from('<HH', hdr, 0x2C)
                for i in range(sc):
                    sid, off, ln, fl = struct.unpack_from('<IIII', hdr, hb * 16 + 16 * i)
                    if sid == tag:
                        self.w32(r[2] + 4, ln * 16); self.w32(r[2] + 8, off * 16); ret = 0
                        break
            self.note(f"DriveGetInfo(0x11 section '{struct.pack('<I', tag)[::-1].decode('latin1')}') "
                      f"tag=0x{d[2] if d else 0:02X} -> {'0x%X' % ret} "
                      f"off=0x{self.r32(r[2] + 8):X} len=0x{self.r32(r[2] + 4):X}")
        elif nm == 'd_getinfo' and r[1] == 0x13:
            # driver-specific tunable (player reads it, scales it, writes it back);
            # meaning unknown - report 1 unit.
            self.w32(r[2], 1); ret = 0
            k = (nm, r[1]); self.reads[k] = self.reads.get(k, 0) + 1
        elif nm == 'd_getinfo':
            ret = ERR_UNSUPPORTED                               # let the generic code read fields
            k = (nm, r[1]); self.reads[k] = self.reads.get(k, 0) + 1
        elif nm == 'd_setinfo':
            d = self.by_obj.get(r[0])
            try: v = self.r32(r[2])
            except Exception: v = None
            self.note(f"DriveSetInfo tag=0x{d[2] if d else 0:02X} selector=0x{r[1]:X} value={v if v is None else hex(v)} -> 0")
        elif nm == 'd_read':
            d = self.by_obj.get(r[0])
            if d is None: ret = 0xF0208001
            else:
                self.m.vwrite(r[2], d[3].read(r[1]))
                key = d[2]; self.reads[key] = self.reads.get(key, 0) + 1
                if self.reads[key] <= 3 or self.reads[key] % 500 == 0:
                    self.note(f'ReadSector tag=0x{key:02X} sector={r[1]} -> 0x{r[2]:X} (#{self.reads[key]})')
        elif nm == 'd_write':
            d = self.by_obj.get(r[0])
            if d is None: ret = 0xF0208001
            else:
                d[3].write(r[1], self.m.vread(r[2], d[3].sector))
                key = d[2]; self.writes[key] = self.writes.get(key, 0) + 1
                self.note(f'WriteSector tag=0x{key:02X} sector={r[1]}')
        elif nm == 'd_flush':
            for d in self.drives: d[3].flush()
        else:
            self.note(f'{nm}({", ".join(hex(x) for x in r)}) -> 0')
        uc.reg_write(UC_ARM_REG_R0, ret)
