"""External reads of gow3.exe (ReadProcessMemory), for polling and analysis on free-threaded Python (3.14t).

    from memory import Game
    g = Game()                       # waits for gow3.exe, finds the EBOOT delta
    a = g.main_actor(); print(g.move_name(a), g.f32(0x013cdca0))

Integers below 0x01000000..0x02B48000 are live addresses; inside it they are EBOOT VAs (+delta), as in gow3_probe.
Reads are thread-safe; on free-threaded Python they run in parallel.
"""
import ctypes, ctypes.wintypes as wt, os, struct, sys, time, pathlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import names as wad_names

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
k32.OpenProcess.restype = wt.HANDLE
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.VirtualQueryEx.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t
psapi = ctypes.WinDLL('psapi', use_last_error=True)
psapi.QueryWorkingSetEx.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD]
DATA_SIZE, DATA_VA, VA_RANGE = 0x1788000, 0x13C0000, range(0x01000000, 0x02B48000)


class MBI(ctypes.Structure):
    _fields_ = [('base', ctypes.c_void_p), ('alloc', ctypes.c_void_p), ('alloc_protect', wt.DWORD), ('pid', wt.WORD),
                ('size', ctypes.c_size_t), ('state', wt.DWORD), ('protect', wt.DWORD), ('type', wt.DWORD)]


class PE32(ctypes.Structure):
    _fields_ = [('size', wt.DWORD), ('usage', wt.DWORD), ('pid', wt.DWORD), ('heap', ctypes.c_void_p), ('module', wt.DWORD),
                ('threads', wt.DWORD), ('parent', wt.DWORD), ('prio', ctypes.c_long), ('flags', wt.DWORD), ('exe', ctypes.c_wchar * 260)]


def find_pids(name='gow3.exe'):
    snap, out = k32.CreateToolhelp32Snapshot(2, 0), []
    try:
        e = PE32(size=ctypes.sizeof(PE32))
        ok = k32.Process32FirstW(snap, ctypes.byref(e))
        while ok:
            if e.exe.lower() == name: out.append(e.pid)
            ok = k32.Process32NextW(snap, ctypes.byref(e))
    finally:
        k32.CloseHandle(snap)
    return out


def find_pid(name='gow3.exe'):
    pids = find_pids(name)
    return pids[0] if pids else None


class Game:
    def __init__(self, wait=True, pid=None):
        if pid is None and os.environ.get('GOWSCOPE_PID'):
            pid = int(os.environ['GOWSCOPE_PID'])
        if pid is not None:
            handle = k32.OpenProcess(0x0410, False, pid)
            if not handle: raise RuntimeError(f'target process {pid} is not running')
            self.pid, self.handle = pid, handle
        else:
            while True:
                pids = find_pids()
                if len(pids) > 1:
                    raise RuntimeError(f'{len(pids)} gow3.exe processes ({pids}): close one or pass --pid / set GOWSCOPE_PID')
                if pids:
                    pid = pids[0]
                    break
                if not wait: raise RuntimeError('gow3.exe is not running')
                time.sleep(1)
            self.pid, self.handle = pid, k32.OpenProcess(0x0410, False, pid)  # QUERY_INFORMATION | VM_READ
            if not self.handle: raise RuntimeError(f'could not open gow3.exe ({pid})')
        self.delta = self._find_delta()
        self.names = None

    def _find_delta(self):
        mbi, address = MBI(), 0
        while k32.VirtualQueryEx(self.handle, ctypes.c_void_p(address), ctypes.byref(mbi), ctypes.sizeof(mbi)):
            if mbi.size == DATA_SIZE and mbi.state == 0x1000: return mbi.base - DATA_VA
            address = (mbi.base or 0) + mbi.size
        raise RuntimeError('EBOOT .data region (0x1788000 B) not found')

    def addr(self, x): return x + self.delta if x in VA_RANGE else x
    def read(self, x, n):
        buf, got = ctypes.create_string_buffer(n), ctypes.c_size_t()
        if not k32.ReadProcessMemory(self.handle, ctypes.c_void_p(self.addr(x)), buf, n, ctypes.byref(got)): return b''
        return buf.raw[:got.value]
    def _unpack(self, fmt, x):
        b = self.read(x, struct.calcsize(fmt))
        return struct.unpack(fmt, b)[0] if len(b) == struct.calcsize(fmt) else None
    def u8(self, x): return self._unpack('<B', x)
    def u32(self, x): return self._unpack('<I', x)
    def f32(self, x): return self._unpack('<f', x)
    def ptr(self, x): return self._unpack('<Q', x) or 0
    def alive(self): return self.u32(0x02A780A4) is not None

    # Engine state (the same reads as agent/gow.js).
    def frame(self): return self.u32(0x02A780A4)
    def dt(self): return self.f32(0x013CDCA0)
    def main_actor(self):
        table = self.ptr(0x0144C098)
        return self.ptr(table + 0x18) if table else 0
    def move(self, actor):
        record = self.ptr(actor + 0x3F08)
        return self.u32(record + 0xC) if record else 0
    def move_name(self, actor):
        if self.names is None: self.names = wad_names.load()
        h = self.move(actor)
        return self.names.get(h, f'{h:#x}')
    def regions(self, writable=True):
        """Committed readable regions as (base, size, type): writable ones (private or mapped, where the guest memory
        lives), or every readable one (images and read-only mappings too)."""
        mbi, address, out = MBI(), 0, []
        readable = {0x02, 0x04, 0x08, 0x20, 0x40, 0x80}
        while k32.VirtualQueryEx(self.handle, ctypes.c_void_p(address), ctypes.byref(mbi), ctypes.sizeof(mbi)):
            base, size = mbi.base or 0, mbi.size
            prot = mbi.protect & 0xff
            if mbi.state == 0x1000 and prot in readable and not mbi.protect & 0x100 and \
                    (not writable or prot in (0x04, 0x08, 0x40, 0x80)):
                out.append((base, size, {0x20000: 'private', 0x40000: 'mapped', 0x1000000: 'image'}.get(mbi.type, '?')))
            address = base + size
        return out

    def resident(self, base, size):
        """Runs of pages of [base, base+size) in the working set (reading them never commits a page)."""
        page, runs = 0x1000, []
        for start in range(base, base + size, page * 8192):
            n = min(8192, (base + size - start) // page)
            info = (ctypes.c_uint64 * (2 * n))()
            for i in range(n): info[2 * i] = start + i * page
            if not psapi.QueryWorkingSetEx(self.handle, info, ctypes.sizeof(info)): continue
            for i in range(n):
                if info[2 * i + 1] & 1:
                    a = start + i * page
                    if runs and runs[-1][0] + runs[-1][1] == a: runs[-1][1] += page
                    else: runs.append([a, page])
        return runs

    def find(self, pattern: bytes, writable=True, limit=100, threads=12):
        """Addresses of pattern in resident memory, scanned in parallel (free-threaded Python scales with threads)."""
        from concurrent.futures import ThreadPoolExecutor
        regions = self.regions(writable)
        with ThreadPoolExecutor(threads) as pool:
            runs = [r for rs in pool.map(lambda reg: [(a, s, reg[2]) for a, s in self.resident(reg[0], reg[1])], regions) for r in rs]
            def scan(run):
                a, s, kind = run
                hits, chunk = [], 1 << 22
                for o in range(0, s, chunk):
                    data = self.read(a + o, min(chunk + len(pattern) - 1, s - o))
                    i = data.find(pattern)
                    while i >= 0 and len(hits) < limit:
                        hits.append((a + o + i, kind)); i = data.find(pattern, i + 1)
                return hits
            found = sorted(h for hs in pool.map(scan, runs) for h in hs)[:limit]
        scanned = sum(r[1] for r in runs)
        return found, scanned

    def buttons(self, actor):
        if not (self.u8(actor + 0x1C7) or 0) & 0x10: return 0
        ctrl = self.ptr(actor + 0x238)
        inp = self.ptr(self.ptr(ctrl + 0x10) + 8) if ctrl else 0
        return self.u32(inp + 0x94) or 0 if inp else 0


def main():  # `python3.14t memory.py find KIND VALUE [--all] [--max N]`: one JSON line per hit, used by `gowscope find`
    import argparse, json
    ap = argparse.ArgumentParser()
    ap.add_argument('op', choices=['find'])
    ap.add_argument('kind', choices=['u32', 'u64', 'f32', 'str', 'bytes'])
    ap.add_argument('value')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--max', type=int, default=100)
    ap.add_argument('--pid', type=int, default=None)
    a = ap.parse_args()
    pattern = {'u32': lambda v: struct.pack('<I', int(v, 0) & 0xffffffff), 'u64': lambda v: struct.pack('<Q', int(v, 0)),
               'f32': lambda v: struct.pack('<f', float(v)), 'str': lambda v: v.encode(),
               'bytes': lambda v: bytes.fromhex(v)}[a.kind](a.value)
    try: g = Game(wait=False, pid=a.pid)
    except RuntimeError as e: print(json.dumps({'error': str(e)}), file=sys.stderr); sys.exit(2)
    t = time.perf_counter()
    hits, scanned = g.find(pattern, writable=not a.all, limit=a.max)
    for addr, kind in hits:
        row = {'addr': hex(addr), 'region': kind}
        if (va := addr - g.delta) in VA_RANGE: row['va'] = hex(va)
        print(json.dumps(row))
    print(json.dumps({'pid': g.pid, 'hits': len(hits), 'scanned_mb': round(scanned / 2**20), 'seconds': round(time.perf_counter() - t, 2),
                      'gil': getattr(sys, '_is_gil_enabled', lambda: True)()}), file=sys.stderr)


if __name__ == '__main__':
    main()
