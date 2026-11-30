"""Live vertex-explosion, bone-anomaly, and CPU->GPU race detector commands for gowscope."""
import json
import pathlib
import struct
import time

from static import CACHE as LOCAL  # tools/local/gowscope: screen captures go under frames/

FLAG_ENABLED = 1 << 0
FLAG_BONES = 1 << 1
FLAG_STREAM = 1 << 2
FLAG_RACE = 1 << 3
FLAG_ALLOCS = 1 << 4
FLAG_AUTO_FREEZE = 1 << 5

OP_APPLY = 1 << 0
OP_CLEAR_RING = 1 << 1
OP_RESET_IGNORES = 1 << 2

REASONS = {
    'bad-bone': 1 << 0,
    'velocity-split': 1 << 1,
    'bone-jump': 1 << 2,
    'bad-vertex': 1 << 3,
    'guard-fault': 1 << 4,
    'post-write': 1 << 5,
    'flip-before-copy': 1 << 6,
    'stale-read': 1 << 7,
}


def parse_reasons(text):
    if not text:
        return None
    val = 0
    for part in str(text).split(','):
        tok = part.strip().lower()
        if not tok:
            continue
        if tok == 'all':
            val |= 0xFF
        elif tok == 'none':
            val = 0
        elif tok in REASONS:
            val |= REASONS[tok]
        else:
            raise ValueError(f'unknown boom reason {part!r}; valid: {", ".join(REASONS)}, all, none')
    return val


def parse_int(text):
    if text is None:
        return None
    return int(str(text), 0)


def build_config_opts(a):
    flags = FLAG_ENABLED
    if not getattr(a, 'no_bones', False):
        flags |= FLAG_BONES
    if getattr(a, 'stream', False):
        flags |= FLAG_STREAM
    if getattr(a, 'race', False):
        flags |= FLAG_RACE
    if not getattr(a, 'no_allocs', False):
        flags |= FLAG_ALLOCS
    if not getattr(a, 'no_freeze', False):
        flags |= FLAG_AUTO_FREEZE

    opts = {'flags': flags}
    trig = parse_reasons(getattr(a, 'freeze_on', None))
    if trig is not None:
        opts['triggerMask'] = trig
    if getattr(a, 'delay', None) is not None:
        opts['gpuDelayUs'] = max(0, int(a.delay))
    if getattr(a, 'freeze_timeout', None) is not None:
        opts['freezeTimeoutMs'] = max(1000, int(round(a.freeze_timeout * 1000)))
    if getattr(a, 'jump', None) is not None:
        opts['jumpThreshold'] = float(a.jump)
    if getattr(a, 'root_match', None) is not None:
        opts['rootMatchDist'] = float(a.root_match)
    if getattr(a, 'split', None) is not None:
        opts['velocitySplitDist'] = float(a.split)
    if getattr(a, 'vertex_limit', None) is not None:
        opts['vertexAbsLimit'] = float(a.vertex_limit)
    if getattr(a, 'max_draws', None) is not None:
        opts['maxDrawsAudit'] = max(1, int(a.max_draws))
    if getattr(a, 'vs', None) is not None:
        opts['focusVs'] = str(parse_int(a.vs))
    return opts


def cmd_boom(a, io, live):
    act = a.action
    if act == 'status':
        io.json(live.call('return T.boomStatus();'))
        return
    if act == 'off':
        io.json(live.call('return T.boomConfig({flags: 0, gpuDelayUs: 0});'))
        return
    if act == 'clear':
        io.json(live.call(f'return T.boomConfig({{opFlags: {OP_CLEAR_RING}}});'))
        return
    if act == 'ignore':
        opts = {}
        if getattr(a, 'reset', False):
            opts['resetIgnores'] = True
        r = parse_reasons(getattr(a, 'reason', None))
        if r is not None:
            opts['addIgnoreReasons' if getattr(a, 'append', True) and not getattr(a, 'reset', False) else 'ignoreReasons'] = r
        if getattr(a, 'vs', None):
            opts['addIgnoreVs'] = str(parse_int(a.vs))
        if getattr(a, 'caller', None):
            opts['addIgnoreCaller'] = parse_int(a.caller)
        io.json(live.call(f'return T.boomConfig({json.dumps(opts)});'))
        return
    if act == 'on':
        opts = build_config_opts(a)
        if getattr(a, 'clear', False):
            opts['opFlags'] = OP_APPLY | OP_CLEAR_RING
        io.json(live.call(f'return T.boomConfig({json.dumps(opts)});'))
        return
    if act == 'list':
        since = int(getattr(a, 'since', 0) or 0)
        limit = max(1, int(getattr(a, 'max', 64) or 64))
        rmask = parse_reasons(getattr(a, 'reason', None))
        res = live.call(f'return T.boomRead({since}, {limit});')
        if rmask is not None:
            res['incidents'] = [inc for inc in res['incidents'] if inc['reasonMask'] & rmask]
        io.json(res)
        return
    if act == 'watch':
        st = live.call('return T.boomStatus();')
        armed_now = bool(st['cfg']['flags'] & FLAG_ENABLED)
        if not armed_now or getattr(a, 'rearm', False):
            opts = build_config_opts(a)
            st = live.call(f'return T.boomConfig({json.dumps(opts)});')
        # Frozen already (an incident fired before the watch began): report the ring instead of leaving silently.
        frozen = bool(st.get('frame', {}).get('held'))
        since = 0 if getattr(a, 'from_start', False) or frozen else int(st['seq'])
        deadline = time.monotonic() + float(a.seconds)
        limit = max(1, int(a.max))
        seen = 0
        explained = set()
        last_audits = st['auditsRun']
        last_guards = st['armedGuards']
        while time.monotonic() < deadline and seen < limit:
            chunk_ms = min(1500, max(50, int((deadline - time.monotonic()) * 1000)))
            res = live.call(f'return T.boomWait({since}, {chunk_ms}, {limit - seen});')
            last_audits = res.get('auditsRun', last_audits)
            last_guards = res.get('armedGuards', last_guards)
            for inc in res['incidents']:
                since = max(since, int(inc['seq']))
                key = incident_key(inc)
                if key and key not in explained and getattr(a, 'writers', 1.0) > 0:  # first of each range: who writes it
                    explained.add(key)
                    inc["explain"] = explain(live, inc, a.writers, LOCAL)
                io.json(inc)
                seen += 1
            if seen >= limit:
                break
            if res.get('frozen') and limit > 1:  # the frozen incident is explained above, screen included: collection goes on
                live.call('return T.frameThaw();')
            elif res.get('frozen'):
                break
        if seen == 0:
            io.json({'timedOut': True, 'seq': since, 'auditsRun': last_audits, 'armedGuards': last_guards})
        return
    if act == 'report':
        for inc in read_report(a.paths, a.out):
            inc['explain'] = explain(None, inc, 0, None)
            io.json(inc)
        return
    if act == 'explain':
        res = live.call(f'return T.boomRead({int(a.seq) - 1}, 1);')
        inc = next((i for i in res['incidents'] if int(i['seq']) == int(a.seq)), None)
        if inc is None:
            raise ValueError(f'incident {a.seq} is no longer in the ring (seq now {res["seq"]})')
        inc["explain"] = explain(live, inc, a.writers, LOCAL)
        io.json(inc)
        return
    raise ValueError(f'unknown boom action {act}')




# ---- incident diagnosis ------------------------------------------------------------------------------------------
# Every incident answers four questions: what changed, who wrote it, who reads it, and whether that matters for the
# picture (verdict) with where to fix. The port records what only it can see at the moment (live_boom.cpp: the byte
# diff against the copy, the guard's state, the audited draws reading the bytes); here the writers are watched live
# and the verdict is drawn. A frozen game gets its screen captured.

SCREEN_FLAG = 4  # frame.py FOP_SCREEN


def incident_key(inc):
    """Incidents with the same key are the same finding; the first of each is explained."""
    r = inc['reason']
    ac = (inc.get('allocCaller') or {}).get('va')
    if inc.get('diff'):  # one finding per allocator (offsets move every frame), apart from the ones a draw reads
        return (r, ac, bool(inc['diff'].get('gpuReads')))
    if r == 'guard-fault':
        return (r, (inc.get('rip') or {}).get('where'), ac, bool((inc.get('guard') or {}).get('gpuReads')))
    if r in ('bad-bone', 'bone-jump', 'velocity-split', 'bad-vertex'):
        return (r, inc.get('vsAddr'), inc.get('aux0'), inc.get('elemIdx'))
    return (r, inc.get('vsAddr'), inc.get('note', '')[:40])


def writer_kind(w):
    pc = (w.get('insn') or w.get('pc', '')).split(':')[0]
    if pc.startswith('gow3.exe+'):
        return 'port'
    if '!' in pc or pc.startswith('0x8'):
        return 'module'  # a guest library (memcpy...): the game function is its first caller
    return 'game'


def game_frame(w):
    """The first game (EBOOT) location among the writing instruction and its callers."""
    for loc in [(w.get('insn') or w.get('pc', '')).split(':')[0]] + list(w.get('callers') or []):
        if loc and not loc.startswith('gow3.exe+') and '!' not in loc and not loc.startswith('0x8'):
            return loc
    return None


def watch_writers(live, addrs, seconds, collected=None):
    if collected:  # writers the port collected with the incident (a report, or the automatic mode)
        return collected
    out = []
    if live is None or not addrs or not seconds or seconds <= 0:
        return out
    res = live.call(f'return T.watchMany({json.dumps([hex(x) for x in addrs[:4]])}, 4, {float(seconds)}, 2000, 4);')
    for k, v in res.items():
        for w in v.get('writers', [])[:6]:
            out.append({'addr': k, 'count': w['count'], 'kind': writer_kind(w), 'insn': w.get('insn') or w.get('pc'),
                        'callers': w.get('callers', []), 'game': game_frame(w)})
    return out


def screen_if_frozen(live, local_root):
    try:
        st = live.call('return T.frameStatus();')
        if not st.get('held') or local_root is None:
            return None
        import datetime, pathlib
        d = pathlib.Path(local_root) / 'frames' / ('boom-' + datetime.datetime.now().strftime('%Y%m%d-%H%M%S-%f')[:-3])
        d.mkdir(parents=True, exist_ok=True)
        live.call(f'return T.frameCapture({json.dumps({"flags": SCREEN_FLAG, "out_dir": str(d)})});')
        return str(d / 'screen.png')
    except Exception as e:  # the diagnosis stands without the picture
        return f'screen capture failed: {e}'


def gpu_range(inc):
    """The smallest range the renderer declared reading over the bytes, from the note (`... 204c3d000+1000`)."""
    import re
    m = re.search(r'([0-9a-f]{6,})\+([0-9a-f]+)$', inc.get('note', ''))
    if not m:
        return None
    lo, size = int(m[1], 16), int(m[2], 16)
    return {'lo': hex(lo), 'size': size,
            'note': 'a buffer declared over these bytes (wide: may never touch them)' if size > 0x10000 else 'a read of these bytes'}


def gpu_owner(live, inc):
    """The GPU range over the bytes and the allocation it started in, both recorded by the port when the incident was
    judged (an allocation looked up later would belong to a newer frame: the arenas are reused)."""
    g = inc.get('gpuRange')
    if not g:
        return None
    rng = {'lo': g['lo'], 'size': g['size'],
           'note': 'a buffer declared over these bytes (wide: may never touch them)' if g['size'] > 0x10000 else 'a read of these bytes'}
    own = g.get('owner')
    if not own:
        return {'range': rng, 'allocation': None}
    hi, end = int(g['end'], 16), int(own['end'], 16)
    return {'range': rng, 'allocation': own, 'declared_past_end': max(0, hi - end), 'tail': [hex(end), hex(hi)]}


def tail_only(owner, spans):
    """True when every part of `spans` ([lo, hi) ints) that the GPU range covers lies past its allocation's end."""
    if not owner or not owner.get('allocation') or not owner.get('declared_past_end'):
        return False
    glo, ghi, end = int(owner['range']['lo'], 16), int(owner['range']['lo'], 16) + owner['range']['size'], int(owner['tail'][0], 16)
    covered = [(max(a, glo), min(b, ghi)) for a, b in spans if a < ghi and glo < b]
    return bool(covered) and all(a >= end for a, _ in covered)


TAIL_VERDICT = ('false positive: the GPU buffer is declared past the end of its own allocation, and only that tail '
                'covers these bytes (the next allocation in the arena)')


# ---- a user's debug report -------------------------------------------------------------------------------------------
# GOW3-glitch-<stamp>.zip (or its .partN.zip set; older reports: GOW3-debug-<stamp>.zip) holds a Zstandard-compressed TAR; the automatic
# collector (live_boom.cpp Collect) stores boom/<seq>-<reason>/incident.json with screen.png and draws.txt beside it,
# and boom/summary.txt. Incidents come back decoded like boomRead's, writers named, files extracted under --out.

def _report_blob(paths):
    import re, zipfile
    files = []
    for p in map(pathlib.Path, paths):
        if re.search(r'\.part\d+\.zip$', p.name, re.I):  # one part names the whole set
            stem = re.sub(r'\.part\d+\.zip$', '', p.name, flags=re.I)
            files += sorted(p.parent.glob(stem + '.part*.zip'), key=lambda f: int(re.search(r'part(\d+)', f.name).group(1)))
        else:
            files.append(p)
    blob = b''
    for f in dict.fromkeys(files):
        with zipfile.ZipFile(f) as z:
            blob += z.read(z.namelist()[0])
    return blob, files[0]


def _named(loc):
    """A collected code location (EBOOT VA, module+offset, port+offset) with the decompiled function's name."""
    import static
    if loc.startswith('0x'):
        va = int(loc, 16)
        f = DECOMP.containing(va) if 0x01000000 <= va < 0x02b48000 else None
        return f"{f[1]}+{va - f[0]:#x}" if f else loc
    mod, _, off = loc.partition('+')
    if mod in static.MODULES[1:] and off:
        try:
            dm = static.Decomp(mod)
            va = 0x01000000 + int(off, 16)
            f = dm.containing(va)
            return f"{mod}!{f[1]}+{va - f[0]:#x}" if f else loc
        except FileNotFoundError:
            return loc
    return loc


def _decode(inc):
    """What boomRead decodes in the game (gow.js decodeIncident), from the report's raw fields."""
    e, rm = int(inc['elemIdx']), int(inc['reasonMask'])
    raw = inc.get('stackRaw', [])
    dw = inc.get('dwords', [])
    inc['floats'] = [struct.unpack('<f', bytes.fromhex(x)[::-1])[0] for x in dw]
    if inc.get('rip'):
        inc['rip']['where'] = _named(inc['rip']['va'])
    if inc.get('allocCaller'):
        inc['allocCaller']['where'] = _named(inc['allocCaller']['va'])
    own = (inc.get('gpuRange') or {}).get('owner')
    if own:
        own['where'] = _named(own['caller'])
    diag = bool(e & 128)
    if diag and rm & (32 | 128):
        names = ['guarded', 'edge', 'guard-lost', 'read-by-draw', 'no-snapshot', 'no-guard']
        prot = (e >> 8) & 0xff
        first = int(inc['addr'], 16)
        base = first - raw[0] if raw else first
        inc['diff'] = {
            'flags': [n for i, n in enumerate(names) if e & (1 << i)],
            'protectionAtCopy': {1: 'NOACCESS', 2: 'READONLY', 4: 'READWRITE', 0x20: 'EXECUTE_READ', 0x40: 'EXECUTE_READWRITE'}.get(prot, hex(prot)) if prot else None,
            'readers': (e >> 16) & 0x3fff, 'gpuReadsKnown': bool((e >> 30) & 1), 'gpuReads': bool(e >> 31),
            'changedBytes': inc['aux0'], 'runCount': inc['aux1'], 'guardedBytes': inc['val0'], 'edgeBytes': inc['val1'],
            'runs': [{'addr': hex(base + raw[k]), 'offset': hex(raw[k]), 'length': raw[k + 1]} for k in range(0, len(raw) - 1, 2)],
            'before': dw[:8], 'after': dw[8:16]}
        inc['stack'] = []
    else:
        inc['stack'] = [{'va': f'{v:#010x}', 'where': _named(f'{v:#010x}')} for v in raw]
    if diag and rm & 16:
        inc['guard'] = {'readers': inc['aux1'], 'gpuReadsKnown': bool((e >> 30) & 1), 'gpuReads': bool(e >> 31)}
    inc['writers'] = [{'addr': inc['addr'], 'count': w['count'], 'kind': 'port' if w['pc'].startswith('gow3.exe+') else 'module' if not w['pc'].startswith('0x') else 'game',
                       'insn': _named(w['pc']), 'callers': [_named(c) for c in w.get('callers', [])],
                       'game': next((_named(c) for c in [w['pc']] + w.get('callers', []) if c.startswith('0x')), None)} for w in inc.get('writers', [])]
    return inc


DECOMP = None


def read_report(paths, out=None):
    import io as _io, tarfile, compression.zstd as zstd, static
    global DECOMP
    DECOMP = static.Decomp()
    blob, first = _report_blob(paths)
    data = zstd.decompress(blob)
    dest = pathlib.Path(out) if out else LOCAL / 'reports' / first.stem.split('.part')[0]
    incidents = []
    with tarfile.open(fileobj=_io.BytesIO(data), ignore_zeros=True) as t:
        for m in t.getmembers():
            if not m.isfile() or not m.name.startswith('boom/'):
                continue
            body = t.extractfile(m).read()
            target = dest / m.name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(body)
            if m.name.endswith('/incident.json'):
                inc = _decode(json.loads(body))
                for k in ('screen', 'draws'):
                    if (inc.get('captures') or {}).get(k):
                        inc['captures'][k] = str(target.parent / inc['captures'][k])
                incidents.append(inc)
    incidents.sort(key=lambda i: i['seq'])
    if (dest / 'boom' / 'summary.txt').exists():
        print((dest / 'boom' / 'summary.txt').read_text(encoding='utf-8'))
    return incidents


def explain(live, inc, seconds=1.0, local_root=None):
    r = inc['reason']
    alloc = inc.get('allocCaller') or {}
    out = {'facts': {}, 'writers': []}
    if (inc.get('captures') or {}).get('screen'):
        out['screen'] = inc['captures']['screen']
    elif inc.get('frozen') and live is not None:
        shot = screen_if_frozen(live, local_root)
        if shot:
            out['screen'] = shot

    if inc.get('diff'):
        return explain_diff(live, inc, out, seconds)

    if r == 'guard-fault':
        g = inc.get('guard') or {}
        out['facts'] = {
            'write': f"{(inc.get('rip') or {}).get('where')} wrote {inc['addr']} in a submitted, not yet copied arena",
            'callers': [s['where'] for s in inc.get('stack', [])],
            'block': f"{alloc.get('size')} B at {alloc.get('base')} allocated by {alloc.get('where')}" if alloc else 'allocation unknown',
            'gpu_reads_block': g.get('gpuReads') if g.get('gpuReadsKnown') else 'unknown (GPU reads of that frame not recorded)',
            'audited_draw_readers': g.get('readers'),
            'gpu_buffer': gpu_owner(live, inc),
        }
        block = (int(alloc['base'], 16), int(alloc['base'], 16) + int(alloc['size'])) if alloc.get('base') else (int(inc['addr'], 16), int(inc['addr'], 16) + 16)
        if g.get('gpuReads') and tail_only(out['facts']['gpu_buffer'], [block]):
            own = out['facts']['gpu_buffer']
            out['verdict'] = TAIL_VERDICT
            out['why'] = (f"GPU range {own['range']['lo']}+{own['range']['size']:#x} starts in a {own['allocation']['size']} B allocation by "
                          f"{own['allocation']['where']} ending at {own['tail'][0]}; the written block starts at {hex(block[0])}")
            out['fix'] = 'nothing for the picture (the shader does not use the declared tail); ignore the caller if it repeats'
        elif g.get('gpuReadsKnown') and not g.get('gpuReads'):
            out['verdict'] = 'false positive for rendering'
            out['why'] = ('no GPU work of that frame reads the block the write hit (renderer tracker: textures, index, vertex, '
                          'constant buffers, descriptor tables): CPU-side data the game keeps using after submitting')
            out['fix'] = f"nothing for the picture; `gowscope boom ignore --caller {alloc.get('va') or '<alloc caller>'}` if it repeats"
        elif g.get('gpuReads') and (gpu_range(inc) or {}).get('size', 0) > 0x10000:
            out['verdict'] = 'probable false positive: only a wide declared buffer covers the block'
            out['why'] = (f"the smallest GPU range over the block is {gpu_range(inc)['size']} B at {gpu_range(inc)['lo']}: a buffer "
                          'declared that large covers it, but nothing shows the GPU reads these bytes')
            out['fix'] = 'find who declares that buffer: gowscope frame capture (draws.txt lists every V#/T# base), then search it for the range'
        elif g.get('gpuReads'):
            out['verdict'] = 'real race: the GPU reads the block the game writes after submitting it'
            out['why'] = (f"first audited reader: draw {inc.get('drawIdx')} (vs {inc.get('vsAddr')})" if g.get('readers')
                          else 'read by the frame\'s GPU work (no audited draw names it: texture, index or constant buffer)')
            out['fix'] = ('hold the game until this arena is staged (AwaitCopies) or snapshot the block at Submit; '
                          f"the writer: {(inc.get('rip') or {}).get('where')} <- " + ' <- '.join(s['where'] for s in inc.get('stack', [])[:3]))
        else:
            out['verdict'] = 'undetermined: the GPU reads of that frame are not recorded'
            out['why'] = 'the incident came from a port build without the tracker hook, or its frame was no longer the one recorded'
            out['fix'] = 'rerun with the current build and --race'
        return out

    if r in ('bad-bone', 'bone-jump', 'velocity-split'):
        bone = inc.get('elemIdx')
        base = int(inc['addr'], 16)
        out['facts'] = {
            'what': inc.get('note'),
            'palette': f"bone {bone} of {inc.get('aux0')} at {inc['addr']} (draw {inc.get('drawIdx')}, vs {inc.get('vsAddr')})",
            'translation': inc.get('floats', [0] * 16)[12:15],
            'allocated_by': alloc.get('where'),
        }
        out['writers'] = watch_writers(live, [base + 48, base], seconds, inc.get('writers'))  # the translation row, then the matrix start
        out['verdict'] = 'heuristic: needs the picture'
        out['why'] = ('a bone far from its previous pose or between the velocity pass palettes is also what a fast '
                      'attachment (weapon swing, teleport) does; a broken palette shows as stretched geometry on screen')
        out['fix'] = ('look at the screen capture (frozen game) and `gowscope frame pick` the area; if broken, the writers '
                      'above produce the matrix, and a post-write/stale-read on its range means the GPU got a half-written copy')
        return out

    if r == 'bad-vertex':
        import re
        bits = (inc.get('dwords') or ['0'])[0]
        m = re.search(r'val=(\S+)\)', inc.get('note', ''))
        fill = {'fefefefe': 'a 0xFE fill pattern', 'cdcdcdcd': 'a 0xCD fill pattern', 'ffffffff': 'all ones (NaN)'}
        out['facts'] = {'what': inc.get('note'), 'value': m[1] if m else None, 'vertex_buffer': inc['addr'],
                        'draw': inc.get('drawIdx'), 'vs': inc.get('vsAddr'), 'allocated_by': alloc.get('where')}
        out['writers'] = watch_writers(live, [int(inc['addr'], 16) & ~3], seconds, inc.get('writers'))
        pattern = next((v for k, v in fill.items() if m and k in bits), None)
        if m and m[1].startswith('-1.69474e+38'):
            pattern = 'a 0xFE fill pattern (0xFEFEFEFE)'
        out['verdict'] = 'heuristic: needs the picture'
        out['why'] = (f"the float is {pattern}: memory nobody wrote, read as a vertex attribute" if pattern else
                      'a NaN, infinite or huge float in a vertex buffer the draw reads')
        out['fix'] = ('look at the screen capture: stretched geometry means the GPU uses it (then find who should fill that '
                      'vertex: the writers, or none if it is never written); nothing visible means an unused attribute or padding')
        return out

    if r == 'stale-read':
        out['facts'] = {'what': inc.get('note'), 'range': f"{inc['addr']}..{inc['endAddr']}", 'draw': inc.get('drawIdx'),
                        'vs': inc.get('vsAddr')}
        out['verdict'] = 'real: the draw reads memory the mirror cannot hold current'
        out['why'] = inc.get('note')
        out['fix'] = 'the range the draw reads must be staged that frame (or not resting/unmapped when it is read)'
        return out

    out['facts'] = {'what': inc.get('note')}
    out['verdict'] = 'not diagnosed for this reason'
    return out


def explain_diff(live, inc, out, seconds):
    """post-write (changed between Submit and the copy) and stale-read of the previous half (changed after the copy)."""
    d = inc['diff']
    flags = set(d.get('flags', []))
    stale = inc['reason'] == 'stale-read'
    alloc = inc.get('allocCaller') or {}
    out['facts'] = {
        'changed': f"{d['changedBytes']} B in {d['runCount']} runs, first at {inc['addr']}",
        'when': 'after the renderer staged it (the GPU keeps the old copy)' if stale else 'between Submit and the copy',
        'gpu_reads_changed_bytes': d.get('gpuReads') if d.get('gpuReadsKnown') else 'unknown (GPU reads of that frame not recorded)',
        'audited_draw_readers': d['readers'],
        'gpu_buffer': gpu_owner(live, inc),
        'allocated_by': alloc.get('where'),
    }
    if not stale:
        out['facts']['where'] = f"{int(d['guardedBytes'])} B in read-only guarded pages, {int(d['edgeBytes'])} B in unguarded edge bytes"
        out['facts']['guard'] = ('lost before the copy (protection then: %s)' % d.get('protectionAtCopy') if 'guard-lost' in flags
                                 else 'never armed' if 'no-guard' in flags else 'held until the copy')
    if d['readers']:
        out['facts']['first_reader'] = {'draw': inc.get('drawIdx'), 'vs': inc.get('vsAddr')}
    addrs = []
    for run in d.get('runs', [])[:4]:
        a = int(run['addr'], 16) & ~3
        if a not in addrs:
            addrs.append(a)
    out['writers'] = writers = watch_writers(live, addrs, seconds, inc.get('writers'))
    kinds = {w['kind'] for w in writers}
    sites = sorted({w['game'] for w in writers if w['game']})

    if 'no-snapshot' in flags:
        cause = 'undetermined: the range is too large for a byte copy, only the hashes differ'
    elif stale:
        cause = 'the game rewrote a half arena the renderer had already staged and treats as unchanged'
    elif 'guarded' in flags and 'guard-lost' not in flags and 'no-guard' not in flags and not writers:
        cause = ('bytes changed in pages that stayed read-only and no CPU write was seen: written through another '
                 'mapping of the same memory or by a device, not by code using this address')
    elif 'guard-lost' in flags:
        cause = ('detector blind spot: the guard pages lost their read-only protection before the copy (something reprotected '
                 'them, e.g. the page tracker), so the writes went unobserved; the writers below are the real ones')
    elif 'edge' in flags and 'guarded' not in flags:
        cause = 'detector blind spot: the bytes are in the partial first/last page, which the page guard cannot cover'
    else:
        cause = 'writes seen by the watchpoints below'
    if kinds == {'port'}:
        cause += '; every writer is the port itself (host code), not the game'
    out['cause'] = cause

    if not d.get('gpuReadsKnown'):
        out['verdict'] = 'undetermined: the GPU reads of that frame are not recorded'
        out['why'] = 'incident from a port build without the tracker hook, or its frame was no longer the one recorded'
        out['fix'] = 'rerun with the current build and --race'
    elif not d.get('gpuReads'):
        out['verdict'] = 'false positive for rendering'
        out['why'] = ('no GPU work of the frame reads the changed bytes (renderer tracker: textures, index, vertex, constant '
                      'buffers, descriptor tables), so either version gives the same picture')
        out['fix'] = f"nothing for the picture; `gowscope boom ignore --caller {alloc.get('va') or '<alloc caller>'}` if it repeats"
    elif tail_only(out['facts']['gpu_buffer'], [(int(r['addr'], 16), int(r['addr'], 16) + int(r['length'])) for r in d.get('runs', [])]):
        own = out['facts']['gpu_buffer']
        out['verdict'] = TAIL_VERDICT
        out['why'] = (f"GPU range {own['range']['lo']}+{own['range']['size']:#x} starts in a {own['allocation']['size']} B allocation by "
                      f"{own['allocation']['where']} ending at {own['tail'][0]}; the changed bytes it covers are past that end")
        out['fix'] = 'nothing for the picture (the shader does not use the declared tail); ignore the caller if it repeats'
    elif (gpu_range(inc) or {}).get('size', 0) > 0x10000:
        out['verdict'] = 'probable false positive: only a wide declared buffer covers the changed bytes'
        out['why'] = (f"the smallest GPU range over them is {gpu_range(inc)['size']} B at {gpu_range(inc)['lo']}: a buffer "
                      'declared that large covers them, but nothing shows the GPU reads these bytes')
        out['fix'] = 'find who declares that buffer: gowscope frame capture (draws.txt lists every V#/T# base), then search it for the range'
    elif kinds == {'port'}:
        out['verdict'] = 'port write into a frame the GPU reads (real ordering issue in the port)'
        out['why'] = 'draws read the bytes and the port rewrites them around the copy'
        out['fix'] = 'order the port write (callers above, gow3.exe) after the renderer stages the frame, or stage the range again'
    elif stale:
        out['verdict'] = 'real race: draws of this frame read bytes the mirror holds stale'
        out['why'] = 'the previous half arena changed after it was staged and the renderer does not upload it again'
        out['fix'] = ('re-stage changed pages of the previous half before drawing (hash/dirty check on the half the frame reads), '
                      'or keep the game from writing it until retired; game code writing it: ' + (', '.join(sites) or 'see writers'))
    else:
        out['verdict'] = 'real race: the GPU may read either version of these bytes'
        out['why'] = 'draws of that frame read bytes the game rewrites after submitting it'
        out['fix'] = ('hold the game until this arena is staged (AwaitCopies over the arena %s allocates from) or snapshot the '
                      'range at Submit; game code writing it: %s' % (alloc.get('where') or '<alloc caller>', ', '.join(sites) or 'see writers'))
    return out
