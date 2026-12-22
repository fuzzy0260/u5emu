"""ctypes wrapper around core/u5folder.c: a folder of this PC shown to the player as its FAT32 data drive.

    f = Folder(music_dir, trash=dir_for_deleted_files); n = f.sync(); machine drive 0 = f.read / f.write;
    f.commit() puts the player's own changes (recordings, playlists, deletions) into the folder.
Files the player deletes are moved to the trash folder, never erased. New contents go to a temporary file first.
"""
import ctypes as C, os, stat, time, shutil

TMP = '.u5tmp'                          # suffix of files being written; never shown to the player
RD = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.c_uint64, C.c_void_p, C.c_uint32)
FIN = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.POINTER(C.c_int64))
REN = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.c_char_p)
MKD = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p)
DIS = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.c_int)


class Host(C.Structure):
    _fields_ = [('ud', C.c_void_p), ('read', RD), ('write', RD), ('finish', FIN), ('rename', REN), ('mkdir', MKD), ('discard', DIS)]


def guarded(fn):
    last = [None]
    def call(*a):
        try: return fn(*a) or 0
        except OSError as e:
            if str(e) != last[0]: last[0] = str(e); print('[folder]', e, flush=True)          # the player retries a lot: say it once
            return -1
    return call


class Folder:
    def __init__(self, dll, root, trash, state=None, megabytes=4096):
        L = self.lib = C.CDLL(dll); P = C.c_void_p
        for name, res, args in (('new', P, [C.POINTER(Host), C.c_uint32]), ('free', None, [P]), ('sectors', C.c_uint32, [P]), ('set_timezone', None, [P, C.c_int32]),
                                ('read', C.c_int, [P, C.c_uint32, P]), ('write', C.c_int, [P, C.c_uint32, P]), ('sync_begin', None, [P, C.c_int]),
                                ('sync_item', C.c_int, [P, C.c_char_p, C.c_int, C.c_uint32, C.c_int64, C.c_int]), ('sync_end', C.c_int, [P]), ('commit', C.c_int, [P, C.c_int]),
                                ('save', C.POINTER(C.c_uint8), [P, C.POINTER(C.c_uint32)]), ('buf_free', None, [P]), ('load', P, [C.POINTER(Host), C.c_char_p, C.c_uint32])):
            fn = getattr(L, 'u5f_' + name); fn.restype = res; fn.argtypes = args
        self.root = os.path.abspath(root); self.trash = os.path.abspath(trash); self.files = {}
        g = guarded
        self._cb = Host(None, RD(g(self._read)), RD(g(self._write)), FIN(g(self._finish)), REN(g(self._rename)), MKD(g(self._mkdir)), DIS(g(self._discard)))
        self.f = L.u5f_load(C.byref(self._cb), state, len(state)) if state else None
        self.fresh = not self.f                 # no saved state (or a damaged one): the drive starts empty
        if not self.f: self.f = L.u5f_new(C.byref(self._cb), megabytes)
        if not self.f: raise MemoryError('folder drive')
        L.u5f_set_timezone(self.f, time.localtime().tm_gmtoff)
        self.nsect = L.u5f_sectors(self.f)

    # ---- host callbacks; paths from C are UTF-8 with '/'
    def _p(self, b):
        p = os.path.normpath(os.path.join(self.root, *b.decode('utf-8').split('/')))
        if not p.startswith(self.root + os.sep): raise OSError(f'outside the folder: {p}')
        return p

    def _close(self, p=None):
        for k in [p] if p else list(self.files):
            f = self.files.pop(k, None)
            if f: f.close()

    def _read(self, ud, path, off, buf, n):
        p = self._p(path); f = self.files.get(p)
        if not f:
            if len(self.files) >= 8: self._close(next(iter(self.files)))
            f = self.files[p] = open(p, 'rb', buffering=1 << 16)
        f.seek(off); b = f.read(n); C.memmove(buf, b, len(b)); return len(b)

    def _write(self, ud, path, off, buf, n):
        with open(self._p(path) + TMP, 'r+b' if off else 'wb') as f: f.seek(off); f.write(C.string_at(buf, n))

    def _finish(self, ud, path, mtime):
        p = self._p(path); self._close(p); os.replace(p + TMP, p); mtime[0] = int(os.stat(p).st_mtime)

    def _rename(self, ud, a, b):
        a, b = self._p(a), self._p(b); self._close(a); self._close(b)
        if os.path.exists(b) and os.path.normcase(a) != os.path.normcase(b): raise OSError(f'already there: {b}')
        os.rename(a, b)

    def _mkdir(self, ud, path): os.makedirs(self._p(path), exist_ok=True)

    def _discard(self, ud, path, is_dir):
        p = self._p(path); self._close(p)
        if is_dir:
            if os.path.isdir(p) and not os.listdir(p): os.rmdir(p)
            return 0
        if not os.path.exists(p): return 0
        q = base = os.path.join(self.trash, time.strftime('%Y%m%d-%H%M%S'), os.path.relpath(p, self.root)); n = 1
        while os.path.exists(q): n += 1; q = f'{base}.{n}'
        os.makedirs(os.path.dirname(q), exist_ok=True); shutil.move(p, q)

    # ---- use
    def read(self, sec, buf): return self.lib.u5f_read(self.f, sec, buf)
    def write(self, sec, buf): return self.lib.u5f_write(self.f, sec, buf)

    def sync(self, dry=False):
        """Bring the drive up to date with the folder: number of differences, -1 = the files do not fit."""
        L = self.lib; self._close(); L.u5f_sync_begin(self.f, int(dry))
        def scan(d, rel):
            with os.scandir(d) as it: ents = sorted(it, key=lambda e: (e.name.lower(), e.name))
            dirs = []
            for e in ents:
                if e.name.endswith(TMP) or e.name in ('System Volume Information', '$RECYCLE.BIN'): continue
                st = e.stat(); isdir = e.is_dir(); r = rel + e.name; a = getattr(st, 'st_file_attributes', 0)
                if not isdir and st.st_size >= 1 << 32: continue                       # FAT32 limit
                attr = (1 if a & stat.FILE_ATTRIBUTE_READONLY and not isdir else 0) | (2 if a & stat.FILE_ATTRIBUTE_HIDDEN else 0) | (4 if a & stat.FILE_ATTRIBUTE_SYSTEM else 0)
                L.u5f_sync_item(self.f, r.encode('utf-8', 'replace'), int(isdir), 0 if isdir else st.st_size, int(st.st_mtime), attr)
                if isdir: dirs.append((e.path, r + '/'))
            for p, r in dirs: scan(p, r)
        scan(self.root, '')
        return L.u5f_sync_end(self.f)

    @staticmethod
    def size_for(root):
        """Disk size in MB that holds the folder with room for recordings (4 GB like the real player, or more)."""
        n = 0
        for r, _, fs in os.walk(root):
            for x in fs:
                try: n += os.path.getsize(os.path.join(r, x)) + 32768
                except OSError: pass
        mb = 4096
        while mb < 131072 and n * 1.05 / 1048576 + 256 > mb: mb *= 2
        return mb

    def commit(self, allow_mass_delete=False):
        """Number of changes made, -1 = the player is in the middle of a write, -2 = the folder refused one (kept for later),
        -3 = it would delete a large part of the folder (nothing done)."""
        self._close()                                  # also lets go of files the user may want to rename
        return self.lib.u5f_commit(self.f, int(allow_mass_delete))

    def state(self):
        n = C.c_uint32(0); p = self.lib.u5f_save(self.f, C.byref(n))
        if not p: raise MemoryError('folder drive state')
        try: return C.string_at(p, n.value)
        finally: self.lib.u5f_buf_free(p)

    def close(self):
        self._close()
        if self.f: self.lib.u5f_free(self.f); self.f = None
