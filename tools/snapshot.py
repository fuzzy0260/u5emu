"""Save / restore a running machine (CPU, memory, devices, events, drive overlays).

A snapshot taken after boot lets experiments start at the menu in seconds
instead of re-running ~14 s of virtual boot (minutes of wall time).

Usage:
    m = make_machine(...); m.boot(); m.run(N)
    snapshot.save(m, 'menu.snap')
    ...
    m2 = make_machine(...); snapshot.load(m2, 'menu.snap')   # calls m2.boot() itself

Restore model: the fresh machine is booted (so every hook and static scan is in
place), then memory, CPU context and Python-side state are overwritten.

Drive contents: writes made before the snapshot are only consistent with the
snapshot if the drives were volatile (U5_VOLATILE=1, overlay kept in memory and
saved here) or if the files on disk have not changed since. The snapshot records
the drive file sizes/mtimes and warns on mismatch.
"""
import os, pickle, zlib, functools

MACHINE_ATTRS = ('t', 'seq', 'pending', 'last_irq', 'irq_count', 'tick_on', 'poll', 'block',
                 'exc', 'tlb_flushes', 'uart', 'persist_log', 'log', 'nand_ecc_reads', 'aux_size',
                 'fixed', 'abort_log')
SKIP_DEV_KEYS = {'m', 'panel', 'nand'}


def _picklable(v):
    try: pickle.dumps(v); return True
    except Exception: return False


def _dev_state(d):
    return {k: v for k, v in d.__dict__.items() if k not in SKIP_DEV_KEYS and _picklable(v)}


def _event_ref(m, fn):
    args = ()
    if isinstance(fn, functools.partial):
        args = fn.args; fn = fn.func
    own = getattr(fn, '__self__', None); name = getattr(fn, '__name__', None)
    if own is None or name is None: return None
    if own is m: return ('m', None, name, args)
    for base, d in m.devs.items():
        if own is d: return ('dev', base, name, args)
    if own is getattr(m, 'storage', None): return ('st', None, name, args)
    return None


def save(m, path):
    uc = m.uc
    mem = [(b, e, perm, bytes(uc.mem_read(b, e - b + 1))) for b, e, perm in uc.mem_regions()]
    events, dropped = [], []
    for when, seq, fn in m.events:
        ref = _event_ref(m, fn)
        (events.append((when, seq, ref)) if ref else dropped.append(repr(fn)))
    st = getattr(m, 'storage', None)
    drives = []
    if st:
        for num, typ, tag, b in st.drives:
            info = None
            if b.path and os.path.exists(b.path):
                s = os.stat(b.path); info = (b.path, s.st_size, s.st_mtime)
            drives.append((tag, dict(b.overlay), info))
    state = {
        'ctx': pickle.dumps(uc.context_save()),
        'mem': mem,
        'm': {k: getattr(m, k) for k in MACHINE_ATTRS if hasattr(m, k)},
        'events': events,
        'devs': {base: _dev_state(d) for base, d in m.devs.items()},
        'nand': _dev_state(m.nand),
        'storage': {'patched': st.patched, 'reads': st.reads, 'writes': st.writes,
                    'drives': drives} if st else None,
        'rom': {k: v for k, v in m.rom.__dict__.items() if k != 'm' and _picklable(v)} if getattr(m, 'rom', None) else None,
    }
    with open(path, 'wb') as f:
        f.write(zlib.compress(pickle.dumps(state, protocol=4), 1))
    if dropped: print(f"[snapshot] dropped {len(dropped)} unnamed events: {dropped[:3]}")
    return os.path.getsize(path)


def load(m, path):
    with open(path, 'rb') as f:
        state = pickle.loads(zlib.decompress(f.read()))
    m.boot()                                  # hooks, static scans, go_fast
    uc = m.uc
    have = {(b, e) for b, e, _ in uc.mem_regions()}
    for b, e, perm, data in state['mem']:
        if (b, e) not in have: uc.mem_map(b, e - b + 1, perm)
        uc.mem_write(b, data)
    uc.context_restore(pickle.loads(state['ctx']))
    from unicorn import UC_CTL_TLB_FLUSH, UC_CTL_IO_WRITE
    uc.ctl(UC_CTL_TLB_FLUSH, UC_CTL_IO_WRITE)
    defaults = dict(m.fixed)
    for k, v in state['m'].items(): setattr(m, k, v)
    m.fixed = {**m.fixed, **defaults}          # register values defined in code win over old snapshots
    m.abort = None; m.halt = None; m.wfi_hit = False
    for base, dst in state['devs'].items():
        if base in m.devs: m.devs[base].__dict__.update(dst)
    m.nand.__dict__.update(state['nand'])
    m.events = []
    for when, seq, (kind, base, name, args) in state['events']:
        own = m if kind == 'm' else m.devs[base] if kind == 'dev' else m.storage
        fn = getattr(own, name)
        m.events.append((when, seq, functools.partial(fn, *args) if args else fn))
    import heapq; heapq.heapify(m.events)
    st = getattr(m, 'storage', None); ss = state['storage']
    if st and ss:
        st.patched = ss['patched']; st.reads = ss['reads']; st.writes = ss['writes']
        by_tag = {tag: b for _, _, tag, b in st.drives}
        for tag, overlay, info in ss['drives']:
            b = by_tag.get(tag)
            if b is None: continue
            b.overlay = dict(overlay)
            if info and b.path and os.path.exists(b.path):
                s = os.stat(b.path)
                if (s.st_size, s.st_mtime) != (info[1], info[2]) and not overlay:
                    print(f"[snapshot] warning: {os.path.basename(b.path)} changed since the snapshot")
    if state['rom'] and getattr(m, 'rom', None): m.rom.__dict__.update(state['rom'])
    return m
