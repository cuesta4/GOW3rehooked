"""GPU timings of every frame (GOW3_GPU_PROF, src/debug/live_gpuprof.cpp): switch the level live, stream the live ring to a
capture from outside the process, read the spikes the game archived itself, and explain each spike (the pass, draw, dispatch
or upload that took longer than in the normal frames around it, with its shaders named)."""
import ctypes
import ctypes.wintypes as wt
import json
import mmap
import pathlib
import statistics
import struct
import time

from static import CACHE as LOCAL  # tools/local/gowscope: captures go under gpu/

FRAME = struct.Struct('<QQQQffII')   # live_gpuprof.cpp Frame: seq, frame, rec_at, cpu_us, copy_ms, render_ms, n, ok
REC = struct.Struct('<QQIIIHBBff')   # Out: Rec {a, b, n, m, order, x, kind, samples}, start_ms, ms
RING = struct.Struct('<IIQQQQ')      # Ring: frame_cap, rec_cap, frames, recs, head, rec_head
INFO = struct.Struct('<IIII56s56sQQiff')  # Info: version, sizes, live, spikes, lost, spike_count, level, k, min_ms
LIVE, SPIKES = 16, 72                # Ring offsets in Info
RECORDS, LAPPED, SPIKE = 1, 2, 4     # Frame.ok bits
FX_NATIVE, FX_HALF = 8, 16
CH = ('pipeline', 'shaders', 'vp', 'sc', 'raster', 'bias', 'depth', 'stencil', 'blend', 'eq', 'mask', 'constants', 'index')
NEAR = 240                           # baseline frames: at most this many frames away from the spike

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
k32.OpenProcess.restype = wt.HANDLE
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]


class Proc:
    """ReadProcessMemory on gow3.exe: the rings are drained without running anything inside the game."""
    def __init__(self, pid):
        self.h = k32.OpenProcess(0x0410, False, pid)  # QUERY_INFORMATION | VM_READ
        if not self.h: raise ValueError(f'could not open gow3.exe ({pid})')
    def read(self, addr, n):
        if n <= 0: return b''
        buf, got = ctypes.create_string_buffer(n), ctypes.c_size_t()
        if not k32.ReadProcessMemory(self.h, ctypes.c_void_p(addr), buf, n, ctypes.byref(got)) or got.value != n:
            raise ValueError(f'reading gow3.exe at {addr:#x} failed')
        return buf.raw
    def close(self): k32.CloseHandle(self.h)


def configure(live, level=-1, k=-1.0, min_ms=-1.0):
    """gow3_gpuprof_set: sets what is given (negative keeps it) and returns the Info address."""
    addr = live.call('const f = Process.getModuleByName("gow3.exe").findExportByName("gow3_gpuprof_set"); '
                     'if (!f) throw new Error("this gow3.exe has no gow3_gpuprof_set export (rebuild with src/debug/live_gpuprof.cpp)"); '
                     f'return new NativeFunction(f, "pointer", ["int", "float", "float"])({int(level)}, {float(k)}, {float(min_ms)}).toString();')
    return int(addr, 16)


def status(proc, info):
    _, _, _, _, live, spikes, lost, count, level, k, min_ms = INFO.unpack(proc.read(info, INFO.size))
    ring = lambda r: dict(zip(('frame_cap', 'rec_cap', 'frames', 'recs', 'head', 'rec_head'), RING.unpack(r[:RING.size])))
    lv, sp = ring(live), ring(spikes)
    return {'level': level, 'detect_k': round(k, 3), 'detect_min_ms': round(min_ms, 3), 'frames_published': lv['head'],
            'spikes_detected': count, 'spike_frames_archived': sp['head'], 'unreadable_frames': lost,
            'live_ring': f"{lv['frame_cap']} frames / {lv['rec_cap']} records", 'spike_ring': f"{sp['frame_cap']} frames / {sp['rec_cap']} records",
            'allocated': bool(lv['frames'])}


class RingReader:
    """Drains one Ring into capture bytes (Frame + its records); frames whose records were overwritten keep their header
    (n 0, LAPPED), frames overwritten entirely count as lapped."""
    def __init__(self, proc, addr, back=0, everything=False):
        self.proc, self.addr, self.back, self.everything, self.since, self.lapped = proc, addr, back, everything, None, 0

    def _wrapped(self, base, cap, size, start, count):
        s0 = start % cap
        n0 = min(count, cap - s0)
        return self.proc.read(base + s0 * size, n0 * size) + self.proc.read(base, (count - n0) * size)

    def drain(self):
        fc, rc, frames, recs, head, _ = RING.unpack(self.proc.read(self.addr, RING.size))
        if not frames: return b''
        if self.since is None: self.since = 0 if self.everything else max(0, head - self.back)
        lo = max(self.since, head - (fc - 2))
        self.lapped += lo - self.since
        self.since = head
        if lo >= head: return b''
        hdr = self._wrapped(frames, fc, FRAME.size, lo, head - lo)
        fs = [list(FRAME.unpack_from(hdr, i * FRAME.size)) for i in range(head - lo)]
        r1 = fs[-1][2] + fs[-1][6]
        r0 = max(fs[0][2], r1 - rc)
        body = self._wrapped(recs, rc, REC.size, r0, r1 - r0)
        _, _, _, _, head2, rec_head2 = RING.unpack(self.proc.read(self.addr, RING.size))
        out = bytearray()
        for i, f in enumerate(fs):
            if head2 - (lo + i + 1) >= fc - 1: self.lapped += 1; continue
            if f[2] < r0 or rec_head2 - f[2] > rc: f[6], f[7] = 0, (f[7] & ~RECORDS) | LAPPED
            out += FRAME.pack(*f)
            if f[6]: out += body[(f[2] - r0) * REC.size:(f[2] - r0 + f[6]) * REC.size]
        return bytes(out)


def _capture(kind): return LOCAL / 'gpu' / f'{time.strftime("%Y%m%d-%H%M%S")}{kind}.gpuprof'


def stream(proc, info, seconds, back, out):
    reader = RingReader(proc, info + LIVE, back)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, 'wb') as fp:
        end = time.monotonic() + seconds
        while True:
            fp.write(reader.drain())
            if time.monotonic() >= end: break
            time.sleep(0.004)
    return reader.lapped


def load(path):
    """Frame headers [(off, seq, frame, cpu_us, copy_ms, render_ms, n, ok)] by frame number (first copy of each), mapped file."""
    fp = open(path, 'rb')
    mm = mmap.mmap(fp.fileno(), 0, access=mmap.ACCESS_READ) if path.stat().st_size else b''
    frames, off = {}, 0
    while off + FRAME.size <= len(mm):
        seq, frame, _, us, copy, render, n, ok = FRAME.unpack_from(mm, off)
        off += FRAME.size
        frames.setdefault(frame, (off, seq, frame, us, copy, render, n, ok))
        off += n * REC.size
    return [frames[k] for k in sorted(frames)], mm


def items(mm, fr):
    """A frame's records in chain order, keyed by what they are and their occurrence: {key: (ms, rec, pass_key)}."""
    recs = sorted(REC.iter_unpack(mm[fr[0]:fr[0] + fr[6] * REC.size]), key=lambda r: r[4])
    out, seen, cur = {}, {}, {}
    for r in recs:
        a, b, n, m, order, x, kind, samples, _, ms = r
        base = (kind, a, b, n, m, samples) if kind == 0 else (kind, a, b) if kind == 1 else (kind, a) if kind in (2, 4) else (kind,)
        k = seen[base] = seen.get(base, -1) + 1
        key = base + (k,)
        if kind == 0: cur[order >> 16] = key
        out[key] = (ms, r, cur.get(order >> 16) if kind == 1 else None)
    return out


def describe(key, rec, ctx, names):
    a, b, n, m, _, x, kind, samples, _, _ = rec
    nm = lambda addr: f'{addr:x}' + (f' ({names[f"{addr:x}"]})' if names.get(f'{addr:x}') else '')
    if kind == 0: return f'pass c0 {a:x} z {b:x} {n}x{m} s{samples} ({x} draws) #{key[-1]}'
    if kind == 1:
        ch = ','.join(c for i, c in enumerate(CH) if x >> i & 1) or '-'
        where = f' in pass c0 {ctx[1]:x} z {ctx[2]:x} {ctx[3]}x{ctx[4]}' if ctx else ''
        return f'draw vs {nm(a)} ps {nm(b)} n {n} inst {m} s{samples} changes {ch}{where} #{key[-1]}'
    if kind == 2: return f'dispatch cs {nm(a)} groups {n}x{m}x{x} #{key[-1]}'
    if kind == 4: return f'{FX.get(a, hex(a))} #{key[-1]}'
    return f'resync {n} uploads {m} write-backs #{key[-1]}'


def _pct(v, p): return v[min(len(v) - 1, int(p * (len(v) - 1) + 0.5))]


def analyze(path, k=1.25, min_ms=0.5, worst=5, top=8, frame=None, names=None, flagged_only=False):
    """Spikes (flagged by the game, or above k x median and min_ms over it) and, for each, the items that grew against
    the normal frames around it."""
    names = names or {}
    frames, mm = load(path)
    if not frames: raise ValueError(f'{path}: no frames (is GPU profiling on and the game rendering?)')
    tot = [f[4] + f[5] for f in frames]
    has = lambda f: f[7] & RECORDS and not f[7] & LAPPED
    summary = {'file': str(path), 'frames': len(frames), 'gpu_frames': f'{frames[0][2]}..{frames[-1][2]}',
               'records_lapped': sum(bool(f[7] & LAPPED) for f in frames)}
    if flagged_only:
        spikes = [i for i, f in enumerate(frames) if f[7] & SPIKE]
    else:
        s = sorted(tot)
        p50 = statistics.median(s)
        summary['ms'] = {'p50': round(p50, 3), 'p95': round(_pct(s, .95), 3), 'p99': round(_pct(s, .99), 3), 'max': round(s[-1], 3)}
        spikes = [i for i, (f, t) in enumerate(zip(frames, tot)) if f[7] & SPIKE or (t > p50 * k and t - p50 >= min_ms)]
    summary['spikes'] = len(spikes)
    spike_set = set(spikes)
    if frame is not None:
        pick = [next((i for i, f in enumerate(frames) if f[2] == frame), None)]
        if pick[0] is None: raise ValueError(f'GPU frame {frame} is not in {path}')
    else:
        pick = sorted(sorted(spikes, key=lambda i: -tot[i])[:worst])
    reports = []
    for i in pick:
        f = frames[i]
        rep = {'gpu_frame': f[2], 'ms': round(tot[i], 3), 'copy_ms': round(f[4], 3), 'render_ms': round(f[5], 3)}
        if not has(f):
            rep['note'] = 'records overwritten before they were read: only the frame time survives (gowscope gpu spikes keeps them)'
            reports.append(rep); continue
        near = sorted((j for j, g in enumerate(frames) if j != i and j not in spike_set and has(g) and abs(g[2] - f[2]) <= NEAR),
                      key=lambda j: (abs(frames[j][2] - f[2]), frames[j][2] > f[2]))[:16]
        if not near:
            rep['note'] = 'no normal frame with records near it to compare'; reports.append(rep); continue
        cur, base = items(mm, f), [items(mm, frames[j]) for j in near]
        med = lambda key: statistics.median([b[key][0] if key in b else 0.0 for b in base])
        top_level = lambda its: sum(v[0] for kk, v in its.items() if kk[0] != 1)
        gap_now, gap_base = f[5] - top_level(cur), statistics.median([frames[j][5] - top_level(b) for j, b in zip(near, base)])
        rep.update(baseline_frames=len(near), baseline_ms=round(statistics.median([tot[j] for j in near]), 3),
                   copy_vs_baseline=round(f[4] - statistics.median([frames[j][4] for j in near]), 3),
                   outside_items_vs_baseline=round(gap_now - gap_base, 3))
        grew = sorted(((v[0] - med(kk), kk, v) for kk, v in cur.items()), key=lambda t: -t[0])
        for label, kinds in (('items', (0, 2, 3)), ('draws', (1,))):
            rows = [(d, kk, v) for d, kk, v in grew if kk[0] in kinds and d > 0.01][:top]
            if rows:
                rep[label] = [{'ms': round(v[0], 3), 'baseline': round(v[0] - d, 3), 'excess': round(d, 3), 'what': describe(kk, v[1], v[2], names)}
                              for d, kk, v in rows]
        rep['new_items'] = sum(1 for kk in cur if not any(kk in b for b in base))
        gone = [kk for kk in {kk for b in base for kk in b} if kk not in cur and med(kk) > 0.05]
        if gone: rep['missing_items'] = len(gone)
        reports.append(rep)
    return summary, reports


def shader_addrs(reports):
    out = set()
    for r in reports:
        for row in r.get('items', []) + r.get('draws', []):
            w = row['what'].split()
            for tag in ('vs', 'ps', 'cs'):
                if tag in w and w[w.index(tag) + 1] != '0': out.add(w[w.index(tag) + 1])
    return out


def shader_costs(frames, mm, limit=400):
    """Mean ms and runs per frame of each program (draws by pixel shader, or vertex shader without one), over at most `limit`
    frames spread evenly."""
    frames = [f for f in frames if f[7] & RECORDS and not f[7] & LAPPED]
    frames = frames[::max(1, -(-len(frames) // limit))]
    ms, runs = {}, {}
    for f in frames:
        for a, b, *_, kind, _, _, t in REC.iter_unpack(mm[f[0]:f[0] + f[6] * REC.size]):
            if kind not in (1, 2): continue
            key = ('cs', a) if kind == 2 else ('ps', b) if b else ('vs', a)
            ms[key], runs[key] = ms.get(key, 0) + t, runs.get(key, 0) + 1
    n = max(1, len(frames))
    return {k: (ms[k] / n, runs[k] / n) for k in ms}, len(frames)


def compare_shaders(io, path, spans, top, names):
    """Cost of every shader in one span of GPU frames, or what changed from the first span to the second."""
    frames, mm = load(path)
    if not frames: raise ValueError(f'{path}: no frames')
    spans = spans or [(frames[0][2], frames[-1][2])]
    costs = []
    for lo, hi in spans[:2]:
        part = [f for f in frames if lo <= f[2] <= hi]
        cost, used = shader_costs(part, mm)
        if not used: raise ValueError(f'no frames with records in {lo}-{hi}: the capture has {frames[0][2]}-{frames[-1][2]}')
        if not any(k[0] != 'cs' for k in cost): io.out('no draws: capture at level 2 for them')
        costs.append(cost)
        io.json({'gpu_frames': f'{lo}-{hi}', 'frames': len(part), 'sampled': used, 'gpu_ms': round(statistics.fmean(f[4] + f[5] for f in part), 3),
                 'draws_ms': round(sum(v[0] for k, v in cost.items() if k[0] != 'cs'), 3), 'dispatches_ms': round(sum(v[0] for k, v in cost.items() if k[0] == 'cs'), 3)})
    first, last = costs[0], costs[-1]
    zero = (0.0, 0.0)
    rank = (lambda k: -last[k][0]) if len(costs) == 1 else (lambda k: -abs(last.get(k, zero)[0] - first.get(k, zero)[0]))
    for k in sorted(first.keys() | last.keys(), key=rank)[:top]:
        row = {'shader': f'{k[0]} {k[1]:x}', 'name': names.get(f'{k[1]:x}'), 'ms': [round(c.get(k, zero)[0], 3) for c in costs], 'runs': [round(c.get(k, zero)[1], 1) for c in costs]}
        if len(costs) == 2: row['change'] = round(row['ms'][1] - row['ms'][0], 3)
        io.json(row)


def name_shaders(live, addrs):
    """The WAD record of the shader code at each address now (shader.py), or {} without it."""
    try: import shader
    except ImportError: return {}
    names, proc = {}, Proc(live.pid)
    try:
        for a in sorted(addrs):
            try:
                header, words = struct.unpack('<II', proc.read(int(a, 16), 8))
                if header != shader.HEADER or words > 1 << 20: continue
                info, _ = shader.describe(code=proc.read(int(a, 16), (words + 1) * 8))
                names[a] = ' '.join(str(x) for x in (info.get('type'), info.get('record'), info['aes']) if x)
            except Exception:
                continue
    finally:
        proc.close()
    return names


def _report(io, live, path, opts, extra=None, flagged_only=False):
    summary, reports = analyze(path, flagged_only=flagged_only, **opts)
    addrs = shader_addrs(reports)
    if not flagged_only:  # and the costliest ones, for `gpu shaders`
        cost, _ = shader_costs(*load(path), limit=100)
        addrs |= {f'{k[1]:x}' for k in sorted(cost, key=lambda k: -cost[k][0])[:60]}
    if live is not None and (names := name_shaders(live, addrs)):
        path.with_suffix('.names.json').write_text(json.dumps(names, indent=1))
        summary, reports = analyze(path, names=names, flagged_only=flagged_only, **opts)
    io.json(summary | (extra or {}))
    for r in reports: io.json(r)
    io.out(f'report again: gowscope gpu report {path} [--frame N] [--top N]')


FX = {0: 'resolve', 1: 'depth_reduction', 0xba9e2fbfe36df390: 'particleSoft0', 0x30e354c9fa8dbe71: 'particleDiffuse0',
      0x6bb8b90042c89056: 'particleSpecular', 0x6641f8bcef756550: 'particleSoft1',
      0xc0fc9fb7dde36e11: 'particleDiffuse1', 0x16e114da9da4908f: 'particleDistortion'}


def particle_half(a, io, live, proc, info):
    def switch(mode):
        return live.call('const f = Process.getModuleByName("gow3.exe").findExportByName("gow3_particle_half"); '
                         'if (!f) throw new Error("rebuild gow3.exe with half-resolution particle profiling"); '
                         f'return new NativeFunction(f, "int", ["int"])({mode});')

    if a.mode in ('on', 'off', 'status'):
        if a.mode != 'status': switch(int(a.mode == 'on'))
        return io.json({'particle_half': 'on' if switch(-1) & 1 else 'off'})
    if not 0 < a.seconds < float('inf'): raise ValueError('--seconds must be positive and finite')
    reader = RingReader(proc, info + LIVE)
    reader.drain()
    frames = []
    depth_passes = regional = pixels = available = 0
    previous = switch(2)
    try:
        start = time.monotonic()
        end = start + 0.25 + a.seconds
        while time.monotonic() < end:
            time.sleep(0.025)
            data = reader.drain()
            if time.monotonic() - start < 0.25: continue
            pos = 0
            while pos < len(data):
                _, _, _, _, copy, render, n, flags = FRAME.unpack_from(data, pos)
                pos += FRAME.size
                records = memoryview(data)[pos:pos + REC.size * n]
                pos += len(records)
                if not flags & (FX_NATIVE | FX_HALF) or not flags & RECORDS: continue
                if bool(flags & FX_HALF) != bool(previous & 1): raise ValueError('Particle resolution changed during capture')
                draws = {}
                for h, area, width, height, _, half, kind, depth, _, ms in REC.iter_unpack(records):
                    if kind != 4: continue
                    if h == 0 and area:
                        depth_passes += depth
                        regional += width * height < area
                        pixels += width * height
                        available += area
                    row = draws.setdefault(h, [0., 0, 0])
                    row[0] += ms
                    row[1] += 1
                    row[2] += half
                frames.append((copy + render, draws))
    finally:
        if not previous & 2: switch(3)

    def timings(values):
        return {'mean_ms': round(statistics.fmean(values), 4), 'p95_ms': round(_pct(sorted(values), .95), 4),
                'max_ms': round(max(values), 4)}

    if not frames: raise ValueError('no GPU frames: start gow3.exe with GOW3_GPU_TIMESTAMPS=1 and keep rendering')
    rows = {}
    for h in {h for _, d in frames for h in d}:
        counts = [d[h] for _, d in frames if h in d]
        rows[FX.get(h, hex(h))] = dict(timings([r[0] for r in counts]), active_frames=len(counts),
                                       draws=sum(r[1] for r in counts), half_draws=sum(r[2] for r in counts))
    total = timings([sum(r[0] for r in d.values()) for _, d in frames])
    coverage = {}
    if available:
        reductions = sum(d[1][1] for _, d in frames if 1 in d)
        coverage = dict(depth_passes=depth_passes, depth_reuses=depth_passes - reductions,
                        regional_resolves=regional, resolve_area_pct=round(100 * pixels / available, 2))
    io.json({'half': 'on' if previous & 1 else 'off', 'frames': len(frames), 'gpu_frame': timings([t for t, _ in frames]), **coverage,
             'particles_including_resolve': total, 'per_active_frame': rows, 'lapped': reader.lapped})


def ranges(texts):
    out = []
    for t in texts or ():
        lo, sep, hi = t.partition('-')
        if not sep or not lo.isdigit() or not hi.isdigit() or int(lo) >= int(hi): raise ValueError(f'{t}: a range is FIRST-LAST')
        out.append((int(lo), int(hi)))
    return out


def cmd_gpu(a, io, live):
    if a.action in ('report', 'shaders'):
        caps = sorted((LOCAL / 'gpu').glob('*.gpuprof'), key=lambda p: p.stat().st_mtime)
        path = pathlib.Path(a.file) if a.file else (caps[-1] if caps else None)
        if not path or not path.exists(): raise FileNotFoundError('no capture: run gowscope gpu watch or gpu spikes first')
        side = path.with_suffix('.names.json')
        names = json.loads(side.read_text()) if side.exists() else {}
        if a.action == 'shaders': return compare_shaders(io, path, ranges(a.range), a.top, names)
        opts = dict(k=a.k, min_ms=a.min_ms, worst=a.worst, top=a.top, frame=a.frame, names=names)
        summary, reports = analyze(path, flagged_only=path.name.endswith('.spikes.gpuprof'), **opts)
        io.json(summary)
        for r in reports: io.json(r)
        return
    if a.action == 'level':
        info = configure(live, a.level, a.k or -1.0, -1.0 if a.min_ms is None else a.min_ms)
    else:
        info = configure(live)
    proc = Proc(live.pid)
    try:
        if a.action == 'half': return particle_half(a, io, live, proc, info)
        st = status(proc, info)
        if a.action in ('status', 'level'): return io.json(st)
        opts = dict(k=a.k, min_ms=a.min_ms, worst=a.worst, top=a.top, frame=a.frame)
        if a.action == 'spikes':
            out = _capture('.spikes')
            out.parent.mkdir(parents=True, exist_ok=True)
            reader = RingReader(proc, info + SPIKES, everything=True)
            out.write_bytes(reader.drain())
            if not st['spike_frames_archived']: raise ValueError(f'no spike archived yet (level {st["level"]}, {st["frames_published"]} frames published)')
            return _report(io, live, out, opts, {'spikes_detected': st['spikes_detected'], 'archive_lapped_frames': reader.lapped}, flagged_only=True)
        # watch
        prev = st['level']
        if a.level is not None and a.level != prev: configure(live, a.level)
        elif not prev: raise ValueError('GPU profiling is off: gowscope gpu level 1 (passes, dispatches) or 2 (also every draw), or watch --level N')
        try:
            out = _capture('')
            lapped = stream(proc, info, a.seconds, a.back, out)
        finally:
            if a.level is not None and a.level != prev: configure(live, prev)
        _report(io, live, out, opts, {'stream_lapped_frames': lapped, 'unreadable_frames': status(proc, info)['unreadable_frames']})
    finally:
        proc.close()
