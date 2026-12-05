"""Live frame capture, swapchain/RT/texture PNGs, and draw/buffer/writer cross-referencing for gowscope."""
import datetime, json, pathlib, re, shutil, struct, tempfile

FOP_DRAWS = 1 << 0
FOP_TARGETS = 1 << 1
FOP_TEXTURES = 1 << 2
FOP_SPIRV = 1 << 3
FOP_SCREEN = 1 << 4
FOP_PROBE = 1 << 5

_RE_DRAW_HEAD = re.compile(
    r'^draw (\d+) op ([0-9a-fA-F]+) prim ([0-9a-fA-F]+) n (\d+) mode (\d+) cb0 ([0-9a-fA-F]+)\b.*?\bz ([0-9a-fA-F]+)\b.*?'
    r'\bvp (\S+) (\S+) (\S+) (\S+) (\S+) (\S+)\b.*?\bvs ([0-9a-fA-F]+) ps ([0-9a-fA-F]+) pm4 ([0-9a-fA-F]+)'
)
_RE_DISPATCH_HEAD = re.compile(
    r'^draw (\d+) dispatch (\d+) (\d+) (\d+) threads (\d+) (\d+) (\d+) cs ([0-9a-fA-F]+) pm4 ([0-9a-fA-F]+)(?: rt ([0-9a-fA-F]+))?'
)
_RE_TEX = re.compile(r'^T ([0-9a-fA-F]+) (\d+)x(\d+) fmt (\S+) tile (\d+) type (\d+) kind (\d+)( RT)?')
_RE_VBUF = re.compile(r'^V([vpc]) s(\d+)(\*?) ([0-9a-fA-F]+) (\d+)x(\d+) f(\S+) (\S+)')
_RE_CONST = re.compile(r'^C([vpc]) s(\d+)(\*?) ([0-9a-fA-F]+)\+([0-9a-fA-F]+)x(\d+)')
_RE_INDEX = re.compile(r'^I ([0-9a-fA-F]+) x(\d+) first (\d+) base (-?\d+) cpu (.+)$')
_RE_PROBE_GFX = re.compile(r'^prims (\d+) vs (\d+) clip (\d+)/(\d+) fs (\d+) px (\d+|-)(?: c ([0-9a-fA-F]+))?(?: h ([0-9a-fA-F]+))?')
_RE_PROBE_DISP = re.compile(r'^dispatch(?: c ([0-9a-fA-F]+))?(?: h ([0-9a-fA-F]+))?')


def _shift8(hex_str):
    v = int(hex_str, 16)
    return hex(v << 8) if v else '0x0'


def parse_draws(path):
    """Parses a draws.txt produced by LiveFrame or FrameDump into structured draw/dispatch dicts."""
    draws = []
    for raw in pathlib.Path(path).read_text(encoding='utf-8', errors='replace').splitlines():
        if not raw.startswith('draw '):
            continue
        head_slots, _, tail = raw.partition(' || ')
        parts = head_slots.split(' | ')
        head = parts[0]
        if m := _RE_DRAW_HEAD.match(head):
            xs, xo, ys, yo = (float(m.group(i)) for i in (8, 9, 10, 11))
            d = {
                'draw': int(m.group(1)),
                'kind': 'draw',
                'op': hex(int(m.group(2), 16)),
                'prim': hex(int(m.group(3), 16)),
                'n': int(m.group(4)),
                'mode': int(m.group(5)),
                'cb0': _shift8(m.group(6)),
                'z': _shift8(m.group(7)),
                'vp': [round(xo - xs, 2), round(yo - ys, 2), round(2 * xs, 2), round(2 * ys, 2)],
                'vs': hex(int(m.group(14), 16)),
                'ps': hex(int(m.group(15), 16)),
                'pm4': hex(int(m.group(16), 16)),
            }
        elif m := _RE_DISPATCH_HEAD.match(head):
            d = {
                'draw': int(m.group(1)),
                'kind': 'dispatch',
                'groups': [int(m.group(2)), int(m.group(3)), int(m.group(4))],
                'threads': [int(m.group(5)), int(m.group(6)), int(m.group(7))],
                'cs': hex(int(m.group(8), 16)),
                'pm4': hex(int(m.group(9), 16)),
                'rt': hex(int(m.group(10), 16)) if m.group(10) else None,
            }
        else:
            continue

        textures, buffers, constants = [], [], []
        index_info = None
        for slot in parts[1:]:
            if tm := _RE_TEX.match(slot):
                textures.append({
                    'base': hex(int(tm.group(1), 16)),
                    'size': [int(tm.group(2)), int(tm.group(3))],
                    'fmt': tm.group(4),
                    'tile': int(tm.group(5)),
                    'type': int(tm.group(6)),
                    'kind': int(tm.group(7)),
                    'rt': bool(tm.group(8)),
                })
            elif vm := _RE_VBUF.match(slot):
                buffers.append({
                    'stage': vm.group(1),
                    'reg': int(vm.group(2)),
                    'indirect': bool(vm.group(3)),
                    'base': hex(int(vm.group(4), 16)),
                    'stride': int(vm.group(5)),
                    'count': int(vm.group(6)),
                    'fmt': vm.group(7),
                    'status': vm.group(8),
                })
            elif cm := _RE_CONST.match(slot):
                constants.append({
                    'stage': cm.group(1),
                    'reg': int(cm.group(2)),
                    'indirect': bool(cm.group(3)),
                    'base': hex(int(cm.group(4), 16)),
                    'lo': hex(int(cm.group(5), 16)),
                    'bytes': int(cm.group(6)),
                })
            elif im := _RE_INDEX.match(slot):
                index_info = {
                    'base': hex(int(im.group(1), 16)),
                    'size': int(im.group(2)),
                    'first': int(im.group(3)),
                    'base_vertex': int(im.group(4)),
                    'cpu': im.group(5),
                }

        d['textures'] = textures
        d['buffers'] = buffers
        d['constants'] = constants
        if index_info is not None:
            d['index'] = index_info

        if tail:
            if pm := _RE_PROBE_GFX.match(tail):
                d['prims'] = int(pm.group(1))
                d['vs_inv'] = int(pm.group(2))
                d['clip'] = [int(pm.group(3)), int(pm.group(4))]
                d['fs'] = int(pm.group(5))
                d['px'] = None if pm.group(6) == '-' else int(pm.group(6))
                d['texel'] = pm.group(7)
                d['hash'] = pm.group(8)
            elif dm := _RE_PROBE_DISP.match(tail):
                d['texel'] = dm.group(1)
                d['hash'] = dm.group(2)
        draws.append(d)
    return draws


def parse_rect(spec, status=None):
    """Parses X:Y[:W:H] or X,Y[,W,H] (normalized <=1 or screen pixels) into normalized [x, y, w, h]."""
    raw = [x for x in re.split(r'[:,]', spec.strip()) if x != '']
    if len(raw) not in (2, 4):
        raise ValueError(f'bad rect {spec!r}: use X:Y or X:Y:W:H (or comma-separated)')
    vals = [float(x) for x in raw]
    if any(v < 0 for v in vals):
        raise ValueError(f'negative coordinate in rect {spec!r}')
    st = status or {}
    sw, sh = st.get('screen', [0, 0])
    ax, ay, aw, ah = st.get('area', [0, 0, 0, 0])
    if aw <= 0 or ah <= 0:
        ax, ay, aw, ah = 0, 0, (sw or 1920), (sh or 1080)

    if all(v <= 1.0 for v in vals):
        x, y = vals[0], vals[1]
        w = vals[2] if len(vals) == 4 else min(1.0 - x, 4.0 / aw)
        h = vals[3] if len(vals) == 4 else min(1.0 - y, 4.0 / ah)
    else:
        x = (vals[0] - ax) / aw
        y = (vals[1] - ay) / ah
        w = (vals[2] / aw) if len(vals) == 4 else (4.0 / aw)
        h = (vals[3] / ah) if len(vals) == 4 else (4.0 / ah)

    x = max(0.0, min(1.0, x))
    y = max(0.0, min(1.0, y))
    w = max(1.0 / aw, min(1.0 - x, w))
    h = max(1.0 / ah, min(1.0 - y, h))
    return [x, y, w, h]


def _index_texture_pngs(dir_path):
    if not dir_path:
        return {}
    p = pathlib.Path(dir_path)
    out = {}
    if not p.is_dir():
        return out
    for f in p.glob('tex-*.png'):
        parts = f.stem.split('-')
        if len(parts) >= 2:
            try:
                out[hex(int(parts[1], 16))] = str(f)
            except ValueError:
                pass
    return out


def find_rect_hits(draws, dir_path=None):
    """Returns draws/dispatches that changed the probed rect on their target."""
    pngs = _index_texture_pngs(dir_path)
    prev_hash = {}
    hits = []
    for d in draws:
        h = d.get('hash')
        if not h:
            continue
        tgt = d.get('rt') if d['kind'] == 'dispatch' else d.get('cb0')
        prev = prev_hash.get(tgt)
        changed = (h != prev) if prev is not None else (d['kind'] == 'dispatch' or d.get('px') is None or d.get('px', 0) > 0)
        prev_hash[tgt] = h
        if not changed:
            continue
        for t in d.get('textures', []):
            if t['base'] in pngs:
                t['png'] = pngs[t['base']]
        hits.append(d)
    return hits


def dump_draw_buffers(live, draws, out_dir):
    """Reads live guest bytes of constant/vertex/storage buffers used by `draws`, saving .bin previews."""
    reqs = {}
    for d in draws:
        for c in d.get('constants', []):
            addr = int(c['base'], 16) + int(c['lo'], 16)
            sz = min(1024, max(4, int(c['bytes'])))
            key = ('cb', addr)
            if key not in reqs or reqs[key][2] < sz:
                reqs[key] = ('cb', addr, sz)
        for b in d.get('buffers', []):
            addr = int(b['base'], 16)
            if not addr:
                continue
            raw_sz = b['stride'] * b['count'] if b['stride'] else b['count']
            sz = min(256, max(16, raw_sz)) if raw_sz else 256
            key = ('vb', addr)
            if key not in reqs or reqs[key][2] < sz:
                reqs[key] = ('vb', addr, sz)
    if not reqs:
        return {}

    items = list(reqs.values())
    js_pairs = json.dumps([[a, sz] for _, a, sz in items])
    blobs = live.call(f'return {js_pairs}.map(([a, n]) => T.readBytes(a, n));')
    buf_dir = pathlib.Path(out_dir) / 'buffers'
    buf_dir.mkdir(parents=True, exist_ok=True)
    saved = {}
    for (kind, addr, _), hex_blob in zip(items, blobs):
        if not hex_blob:
            continue
        raw = bytes.fromhex(hex_blob)
        path = buf_dir / f'{kind}-{addr:x}.bin'
        path.write_bytes(raw)
        n4 = len(raw) // 4
        u32s = list(struct.unpack_from(f'<{min(8, n4)}I', raw)) if n4 else []
        f32s = [round(x, 5) for x in struct.unpack_from(f'<{min(8, n4)}f', raw)] if n4 else []
        saved[(kind, hex(addr))] = {'file': str(path), 'bytes': len(raw), 'u32': u32s, 'f32': f32s}

    for d in draws:
        for c in d.get('constants', []):
            addr_hex = hex(int(c['base'], 16) + int(c['lo'], 16))
            if ('cb', addr_hex) in saved:
                c['dump'] = saved[('cb', addr_hex)]
        for b in d.get('buffers', []):
            if ('vb', b['base']) in saved:
                b['dump'] = saved[('vb', b['base'])]
    return saved


def find_writers(live, draws, seconds=0.5, max_addrs=12):
    """Arms batched hardware write watchpoints on constant/buffer/PM4 addresses of `draws`."""
    ordered = []
    seen = set()
    def add(addr_int, kind):
        if addr_int < 0x10000 or addr_int in seen or len(ordered) >= max_addrs:
            return
        seen.add(addr_int)
        ordered.append((addr_int, kind))

    for d in draws:
        for c in d.get('constants', []):
            add(int(c['base'], 16) + int(c['lo'], 16), 'cb')
    for d in draws:
        for b in d.get('buffers', []):
            add(int(b['base'], 16), 'vb')
    for d in draws:
        add(int(d['pm4'], 16), 'pm4')
    if not ordered:
        return {}

    addrs_arg = [hex(a) for a, _ in ordered]
    res = live.call(f'return T.watchMany({json.dumps(addrs_arg)}, 4, {float(seconds)}, 2000);')
    for d in draws:
        w = {}
        for c in d.get('constants', []):
            k = hex(int(c['base'], 16) + int(c['lo'], 16))
            if k in res:
                w[k] = res[k]
        for b in d.get('buffers', []):
            if b['base'] in res:
                w[b['base']] = res[b['base']]
        if d.get('pm4') in res:
            w[d['pm4']] = res[d['pm4']]
        if w:
            d['writers'] = w
    return res


def _default_dir(local_root):
    tag = datetime.datetime.now().strftime('%Y%m%d-%H%M%S-%f')[:-3]
    d = local_root / 'frames' / tag
    d.mkdir(parents=True, exist_ok=True)
    return d


def _record_latest(local_root, out_dir):
    fdir = local_root / 'frames'
    fdir.mkdir(parents=True, exist_ok=True)
    (fdir / 'latest.txt').write_text(str(out_dir), encoding='utf-8')


def _latest_dir(local_root):
    p = local_root / 'frames' / 'latest.txt'
    if not p.exists():
        raise FileNotFoundError('no previous frame capture found (pass --dir DIR)')
    return pathlib.Path(p.read_text(encoding='utf-8').strip())


_PNG_MAGIC = b'\x89PNG\r\n\x1a\n'


def _resolve_path(path_str, cwd=None):
    p = pathlib.Path(path_str)
    if not p.is_absolute():
        p = (pathlib.Path(cwd) if cwd else pathlib.Path.cwd()) / p
    return p.resolve()


def _verify_png(path):
    p = pathlib.Path(path)
    if not p.is_file():
        raise FileNotFoundError(f'capture reported success but PNG was not written: {p}')
    size = p.stat().st_size
    with p.open('rb') as f:
        head = f.read(8)
    if size <= 8 or head != _PNG_MAGIC:
        raise ValueError(f'captured PNG is empty or invalid ({size} bytes): {p}')
    return size


def cmd_frame(a, io, live, local_root, cwd=None):
    act = a.action
    if act == 'status':
        io.json(live.call('return T.frameStatus();'))
        return
    if act == 'freeze':
        io.json(live.call(f'return T.frameFreeze({int(a.seconds * 1000)});'))
        return
    if act == 'thaw':
        io.json(live.call('return T.frameThaw();'))
        return
    if act == 'step':
        io.json(live.call(f'return T.frameStep({a.count}, {int(a.seconds * 1000)}, {float(a.dt)});'))
        return

    if act == 'screen':
        out = _resolve_path(a.out, cwd) if a.out else _default_dir(local_root)
        png_dest = out if out.suffix.lower() == '.png' else out / 'screen.png'
        png_dest.parent.mkdir(parents=True, exist_ok=True)
        if png_dest.name.lower() == 'screen.png':
            if png_dest.exists():
                png_dest.unlink()
            res = live.call(f'return T.frameCapture({json.dumps({"flags": FOP_SCREEN, "out_dir": str(png_dest.parent)})});')
        else:
            stage_dir = pathlib.Path(tempfile.mkdtemp(prefix='.gowscope-screen-', dir=str(png_dest.parent)))
            try:
                res = live.call(f'return T.frameCapture({json.dumps({"flags": FOP_SCREEN, "out_dir": str(stage_dir)})});')
                produced = stage_dir / 'screen.png'
                _verify_png(produced)
                shutil.move(str(produced), str(png_dest))
            finally:
                shutil.rmtree(stage_dir, ignore_errors=True)
        res['png'] = str(png_dest)
        res['png_bytes'] = _verify_png(png_dest)
        io.json(res)
        return

    if act == 'capture':
        out_dir = _resolve_path(a.out, cwd) if a.out else _default_dir(local_root)
        out_dir.mkdir(parents=True, exist_ok=True)
        flags = 0
        if a.screen:
            flags |= FOP_SCREEN
        if a.targets or a.target:
            flags |= FOP_TARGETS
        if a.textures:
            flags |= FOP_TEXTURES
        if a.spirv:
            flags |= FOP_SPIRV
        rect = [0.0, 0.0, 0.0, 0.0]
        if a.rect:
            st = live.call('return T.frameStatus();')
            rect = parse_rect(a.rect, st)
            flags |= FOP_PROBE | FOP_DRAWS
        if flags == 0:
            flags = FOP_SCREEN | FOP_TARGETS | FOP_DRAWS
        elif flags & (FOP_TARGETS | FOP_TEXTURES | FOP_SPIRV):
            flags |= FOP_DRAWS
        opts = {
            'flags': flags,
            'stop': a.stop,
            'probe_rect': rect,
            'target_filter': int(a.target, 16) if a.target else 0,
            'freeze_timeout_ms': int(a.timeout * 1000),
            'out_dir': str(out_dir),
        }
        res = live.call(f'return T.frameCapture({json.dumps(opts)});')
        if flags & (FOP_DRAWS | FOP_PROBE):
            _record_latest(local_root, out_dir)
        res['dir'] = str(out_dir)
        if flags & FOP_SCREEN:
            screen_png = out_dir / 'screen.png'
            res['screen_png'] = str(screen_png)
            res['screen_bytes'] = _verify_png(screen_png)
        io.json(res)
        return

    if act == 'pick':
        out_dir = _resolve_path(a.out, cwd) if a.out else _default_dir(local_root)
        out_dir.mkdir(parents=True, exist_ok=True)
        st = live.call('return T.frameStatus();')
        rect = parse_rect(a.rect, st)
        flags = FOP_DRAWS | FOP_PROBE
        if a.screen:
            flags |= FOP_SCREEN
        if a.targets:
            flags |= FOP_TARGETS
        if a.textures:
            flags |= FOP_TEXTURES
        opts = {
            'flags': flags,
            'stop': a.stop,
            'probe_rect': rect,
            'target_filter': 0,
            'out_dir': str(out_dir),
        }
        res = live.call(f'return T.frameCapture({json.dumps(opts)});')
        _record_latest(local_root, out_dir)
        draws = parse_draws(out_dir / 'draws.txt')
        hits = find_rect_hits(draws, out_dir)
        if a.buffers and hits:
            dump_draw_buffers(live, hits, out_dir)
        if a.writers is not None and hits:
            if res.get('held'):
                io.err(json.dumps({'note': 'game is frozen; hardware watchpoints only observe threads not paused in Hold'}))
            find_writers(live, hits, seconds=a.writers, max_addrs=a.watch_max)
        summary = {
            'pid': res.get('pid'),
            'dir': str(out_dir),
            'rect': [round(v, 5) for v in rect],
            'held': res.get('held', False),
            'total_draws': len(draws),
            'hits': len(hits),
        }
        if a.screen:
            screen_png = out_dir / 'screen.png'
            summary['screen_png'] = str(screen_png)
            summary['screen_bytes'] = _verify_png(screen_png)
        io.json(summary)
        for h in hits:
            io.json(h)
        return

    if act == 'draw':
        dpath = _resolve_path(a.dir, cwd) if a.dir else _latest_dir(local_root)
        draws_file = dpath / 'draws.txt' if dpath.is_dir() else dpath
        draws = parse_draws(draws_file)
        match = next((d for d in draws if d['draw'] == a.index), None)
        if not match:
            raise KeyError(f'draw #{a.index} not found in {draws_file}')
        if a.buffers:
            dump_draw_buffers(live, [match], draws_file.parent)
        if a.writers is not None:
            st = live.call('return T.frameStatus();')
            if st.get('held'):
                io.err(json.dumps({'note': 'game is frozen; hardware watchpoints only observe threads not paused in Hold'}))
            find_writers(live, [match], seconds=a.writers, max_addrs=12)
        io.json(match)
        return
