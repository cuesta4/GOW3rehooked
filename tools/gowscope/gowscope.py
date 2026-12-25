"""gowscope: one CLI for investigating the running GOW3 port — decompiled code, symbols, live memory, hooks.

Debug: start or restart gow3.exe --debug (Windows: gow3_debug.cmd) for frame capture, probes, traps and boom.
Static commands, memory reads and SDL input work without debug. Use gowscope COMMAND --help for usage.

Static (no game needed; --module gow3|libc|libSceFios2 on fn/xref/grep)
  fn FUNC                      decompiled C of a function (VA inside it, FUN_ name, symbol or unique substring)
  xref NAME|VA                 textual search in decompiled C for callers/users of a FUN_/DAT_/symbol/VA
  grep REGEX [--max N]         matching decompiled lines, with their function
  sym [VA [NAME [NOTE]]] [--rm] list / show / name a VA (symbols.tsv, used by every output)
  struct [S [OFF|base [FIELD TYPE [NOTE]]]] [--rm]
                               list / show / set struct fields (structs.tsv); base = JS for the usual instance
Live (gow3.exe running; one persistent Frida session in a background daemon; pass --pid PID or GOWSCOPE_PID)
  state                        pid, frame, dt, delta, Kratos, position, move, buttons
  eval JS [--timeout S]        expression or body with `return` (awaits Promises/await up to --timeout), result as JSON
  read ADDR [LEN]              hex + u32/f32 per qword, pointers annotated (code/data symbol or range)
  inspect S[.FIELD...][@ADDR]  live value of every structs.tsv field of that struct instance
  disasm ADDR [N]              live code (aligns to instruction start in known functions), targets & rip-refs named
  trace VA [--caller VA] [--let K=JS] [--when JS] [--state] [--enter K=JS] [--leave K=JS]
           [--do-enter JS] [--do-leave JS] [--seconds N] [--max N]
                               one JSON line per call (with pid & frame); --let computes once per hit (shared across
                               --when/--enter/--leave/--do-*); --when filters hits; --state adds move/buttons/dt/pos;
                               JS sees args[i], f(i) (xmm float), ret, retf, actor, c (c.setArg/setF, c.ret =, c.retf =)
  probe ADDR [--let K=JS] [--when JS] [--state] [--field K=JS] [--do JS] [--hw] [--dry] [--seconds N] [--max N]
                               registers at any instruction: r.rax.., r.f(i), r.zf.., writable (r.setF, r.rax =)
  window                       SDL window ID for the running port
  key KEY...                   SDL keyboard events (e.g. key S Space R in the native menus)
  pad STEP...                  SDL gamepad events (e.g. pad down cross, pad r1+square lx=0)
  watch ADDR [SIZE] [--rw] [--seconds N] [--max N]
                               hardware watchpoint: which instructions write (or touch) it, with values
  find u32|u64|f32|str|bytes VALUE [--all] [--max N]
                               scan resident writable (or all readable) memory, in parallel on 3.14t
  patch list [--source hooks|game|extras] [--kind detour|bytes] / patch off|on #INDEX|VA
                               the port's applied patches (needs a build with the gow3_patches export); off writes the
                               game's original bytes back, on the port's again: A/B a fix without rebuilding
  frame status|freeze|step|thaw|screen|capture|pick|draw
                               live frame freeze, swapchain/RT/texture PNGs (--out resolved from client cwd & verified),
                               rect pixel-change probing & writers
  frametimes [--last N] [--range A-B...] [--save]
                               CPU side of the recorded frames (debug runs): short frames against long, or spans
  boom status|on|off|watch|list|explain|report|ignore|clear
                               live bone/stream/race detector (CPU audit, VEH write guards, GPU delay, auto-freeze)
  snap ADDR LEN NAME / diff NAME NAME [--as u8|u32|f32]
                               save a region / offsets that differ between two saves
  run SCRIPT.js [--seconds N] [--once]
                               long hooks script, reloaded on save, rows to CSV (runs in this process)
  daemon stop|status

ADDR/VA: a number in 0x01000000..0x02B48000 is an EBOOT (Ghidra) VA; symbol names from symbols.tsv or gow3.c (with
optional +0xoff, e.g. BuildCameraProjection+0x14) resolve to VAs; Struct.field[.field][@ADDR] paths from structs.tsv
resolve to the field (read/watch default to its size); any other number is a live address; anything else is JS
evaluated in the game (e.g. 'G.mainActor().add(0x3f08)'). Pass --pid PID before or after any subcommand to target a
specific gow3.exe (overrides GOWSCOPE_PID). Output is JSON lines (text for fn/xref/grep/disasm/struct/inspect); errors
are JSON on stderr. Exit codes: 0 ok, 1 error, 2 usage error or gow3.exe/target PID not running.
"""
import argparse, csv, datetime, json, os, pathlib, re, socket, socketserver, subprocess, sys, threading, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import boom
import frame
import frametimes
import gpuprof
import names as wad_names
import static

LIBRARY = HERE / 'agent' / 'gow.js'
SDL_INPUT = HERE / 'agent' / 'input.js'
LOCAL = HERE.parent / 'local' / 'gowscope'
DAEMON = LOCAL / 'daemon.json'


class Fail(Exception):
    def __init__(self, message, code=1): super().__init__(message); self.code = code


class UsageError(Exception):
    pass


class CommandParser(argparse.ArgumentParser):
    def error(self, message):
        raise UsageError(message)


def version():  # the daemon restarts when its code changes
    return max(p.stat().st_mtime for p in (HERE / 'gowscope.py', HERE / 'static.py', HERE / 'names.py', HERE / 'frame.py', HERE / 'boom.py', HERE / 'gpuprof.py', HERE / 'frametimes.py', HERE / 'shader.py', HERE / 'gcn.py'))


def js_addr(text, decomp=None):
    """ADDR argument as JS: VAs and symbol names (with optional +off) resolve to numbers, Struct.field paths to pointers;
    the rest is a JS expression."""
    if s := struct_addr(text, decomp): return s[0]
    try:
        va = static.resolve_symbol_va(text, decomp=decomp)
    except LookupError as e:
        raise Fail(str(e))
    return str(va) if va is not None else f'({text})'


def struct_addr(text, decomp=None):
    """Struct[.field...][@ADDR] -> (JS pointer, type, size); None when Struct is not in structs.tsv. A `Name*` field is
    followed by the next .field, an embedded struct is entered; @ADDR replaces the struct's base row."""
    m = re.fullmatch(r'([A-Za-z_]\w*)((?:\.\w+)*)(?:@(.+))?', text.strip(), re.S)
    structs = static.load_structs() if m else {}
    if not m or m[1] not in structs: return None
    base = js_addr(m[3], decomp) if m[3] else structs[m[1]]['base'] and f'({structs[m[1]]["base"][0]})'
    if not base: raise Fail(f'{m[1]} has no base row: use {text}@ADDR or `gowscope struct {m[1]} base JS`')
    expr, cur, typ, size = f'A({base})', m[1], m[1], None
    for name in m[2].split('.')[1:]:
        if typ.endswith('*'): cur, expr = typ[:-1], expr + '.readPointer()'
        elif typ in structs: cur = typ
        else: raise Fail(f'.{name}: a {typ} field has no fields (only Struct* and embedded structs do)')
        fields = structs.get(cur, {}).get('fields', {})
        hit = ([o for o, f in fields.items() if f[0] == name]
               or [o for o, f in fields.items() if f[0].lower() == name.lower()])
        if len(hit) != 1: raise Fail(f'{cur} has no field {name} (gowscope struct {cur})')
        typ = fields[hit[0]][1]
        expr, size = f'{expr}.add({hit[0]:#x})', static.type_size(typ)
    return expr, typ, size


def addr_arg(text, decomp=None):
    """(JS address, field size or None) for an ADDR argument."""
    s = struct_addr(text, decomp)
    return (s[0], s[2]) if s else (js_addr(text, decomp), None)


def resolve_va_int(text, decomp=None):
    try:
        va = static.resolve_symbol_va(text, decomp=decomp)
    except LookupError as e:
        raise Fail(str(e))
    if va is None:
        raise Fail(f'expected VA or symbol, got {text!r}')
    return va


# ---------------------------------------------------------------------------------------------------------- live

class Live:
    """One Frida session to gow3.exe, reattached when the game restarts or the requested PID changes."""
    def __init__(self, *, quiet=False):
        self.lock, self.session, self.pid, self.decomp, self.modules = threading.Lock(), None, None, None, None
        self.input_lock = threading.Lock()
        self.quiet = quiet

    def get_decomp(self):
        if self.decomp is None:
            try: self.decomp = static.Decomp()
            except FileNotFoundError: return None
        return self.decomp

    def _detach_unlocked(self):
        if self.session is not None and not self.session.is_detached:
            try: self.session.detach()
            except Exception: pass
        self.session = None
        self.pid = None

    def attach(self, target_pid=None):
        import frida
        with self.lock:
            device = frida.get_local_device()
            procs = device.enumerate_processes()
            by_pid = {p.pid: p for p in procs}
            gow3_pids = [p.pid for p in procs if p.name.lower() == 'gow3.exe']
            if target_pid is not None:
                if target_pid not in by_pid:
                    if self.pid == target_pid: self._detach_unlocked()
                    raise Fail(f'target process {target_pid} is not running', 2)
                if self.session is not None and not self.session.is_detached and self.pid == target_pid:
                    return self.session
                if self.session is not None: self._detach_unlocked()
                pid = target_pid
            else:
                if not gow3_pids:
                    self._detach_unlocked()
                    raise Fail('gow3.exe is not running', 2)
                if len(gow3_pids) > 1:
                    raise Fail(f'{len(gow3_pids)} gow3.exe processes ({gow3_pids}): close one or pass --pid / set GOWSCOPE_PID')
                pid = gow3_pids[0]
                if self.session is not None and not self.session.is_detached and self.pid == pid:
                    return self.session
                if self.session is not None: self._detach_unlocked()
            try:
                self.session = device.attach(pid)
            except frida.ProcessNotFoundError:
                raise Fail(f'target process {pid} is not running', 2)
            except (frida.TransportError, frida.ServerNotRunningError, frida.ProcessNotRespondingError, frida.PermissionDeniedError) as e:
                raise Fail(f'cannot attach to {pid}: {e}', 2)
            self.pid = pid
            if not self.quiet:
                def detached(reason, crash):
                    print(f'{datetime.datetime.now():%H:%M:%S} detached from {pid}: {reason}'
                          + (f'\n{crash.report}' if crash else ''), flush=True)
                self.session.on('detached', detached)
                print(f'{datetime.datetime.now():%H:%M:%S} attached to {pid}', flush=True)
            return self.session

    def close(self):
        """Detaches cleanly (the agent unloads its hooks inside the game) — never just exit with a session open."""
        with self.lock:
            self._detach_unlocked()

    def tables(self):
        """One JS line setting the names and symbols, so hooks name things from their first call."""
        if self.decomp is None: self.decomp = static.Decomp()
        if self.modules is None:  # the game's other modules decompiled beside gow3.c (Ghidra base 0x01000000 each)
            self.modules = {}
            for m in static.MODULES[1:]:
                try: d = static.Decomp(m)
                except FileNotFoundError: continue
                self.modules[m] = [d.entries, [f[1] for f in d.funcs]]
        syms = {str(k): v[0] for k, v in static.load_symbols().items()}
        return (f'NAMES = {json.dumps({str(k): v for k, v in wad_names.load().items()})}; SYMS = {json.dumps(syms)}; '
                f'ENTRIES = {json.dumps(self.decomp.entries)}; ENAMES = {json.dumps([f[1] for f in self.decomp.funcs])}; '
                f'MODFUNCS = {json.dumps(self.modules)};')

    def load(self, code, on_message, name='gowscope', target_pid=None, *, host_only=False):
        import frida
        errors = []
        def handler(message, data):
            if message['type'] == 'error': errors.append(user_lines(message.get('stack') or message.get('description') or ''))
            else: on_message(message['payload'])
        session = self.attach(target_pid)
        try:
            source = prefix(host_only=True) if host_only else prefix(self.tables())
            script = session.create_script(source + code, name=name)
            script.on('message', handler)
            script.load()
        except (frida.TransportError, frida.ProcessNotFoundError, frida.ServerNotRunningError) as e:
            self.close()
            raise Fail(f'gow3.exe closed or detached ({e})', 2)
        except (frida.InvalidArgumentError, frida.InvalidOperationError, frida.core.RPCException) as e:
            if session.is_detached:
                self.close()
                raise Fail(f'gow3.exe closed or detached ({e})', 2)
            raise Fail(user_lines(str(e)))
        if errors:
            unload(script)
            raise Fail(errors[0])
        return script, errors

    def call(self, body, target_pid=None, timeout=15.0, *, host_only=False):
        """Runs a JS body (`return` value) once names and symbols are set; awaits Promises with timeout."""
        import frida
        async_body = bool(re.search(r'\bawait\b', body))
        iife = f'(async () => {{ {body} }})()' if async_body else f'(() => {{ {body} }})()'
        timeout_ms = max(100, int(timeout * 1000))
        code = (
            f"rpc.exports.run = async () => {{ try {{ let res = {iife}; "
            f"if (res && typeof res.then === 'function') {{ "
            f"let tid; const timer = new Promise((_, rej) => {{ tid = setTimeout(() => rej(new Error('eval: async operation timed out after {timeout:g}s')), {timeout_ms}); }}); "
            f"try {{ res = await Promise.race([res, timer]); }} finally {{ clearTimeout(tid); }} }} "
            f"return {{value: {'res' if host_only else 'plain(res)'}}}; }} "
            f"catch (e) {{ return {{error: String(e && e.stack ? e.stack : e)}}; }} }};"
        )
        script, _ = self.load(code, lambda p: None, target_pid=target_pid, host_only=host_only)
        try:
            r = script.exports_sync.run()
        except (frida.TransportError, frida.ProcessNotFoundError, frida.ServerNotRunningError) as e:
            self.close()
            raise Fail(f'gow3.exe closed or detached ({e})', 2)
        except (frida.InvalidOperationError, frida.core.RPCException) as e:
            if self.session is None or self.session.is_detached:
                self.close()
                raise Fail(f'gow3.exe closed or detached ({e})', 2)
            raise Fail(user_lines(str(e)))
        finally:
            unload(script)
        if 'error' in r: raise Fail(user_lines(r['error']))
        return r.get('value')


class LiveRequest:
    """Per-request binding of target_pid and client cwd over a shared Live session."""
    def __init__(self, live, target_pid=None, cwd=None):
        self._live, self.target_pid, self.cwd = live, target_pid, cwd or os.getcwd()
    @property
    def pid(self): return self._live.pid
    @property
    def input_lock(self): return self._live.input_lock
    def get_decomp(self): return self._live.get_decomp()
    def attach(self): return self._live.attach(self.target_pid)
    def load(self, code, on_message, name='gowscope'): return self._live.load(code, on_message, name, self.target_pid)
    def call(self, body, timeout=15.0, *, host_only=False):
        return self._live.call(body, self.target_pid, timeout=timeout, host_only=host_only)


def unload(script):
    try: script.exports_sync.dispose()
    except Exception: pass
    try: script.unload()
    except Exception: pass


def prefix(tables='', *, host_only=False):
    host = SDL_INPUT.read_text(encoding='utf-8') + '\n'
    return host if host_only else host + LIBRARY.read_text(encoding='utf-8') + '\n' + tables + '\n'


def user_lines(text):  # lines of the caller's code, without Frida's runtime frames
    off = prefix().count('\n')
    text = '\n'.join(l for l in text.split('\n') if '/frida/runtime/' not in l and 'at call (native)' not in l)
    return re.sub(r'((?<![\w/])/[\w.-]+\.js:|line )(\d+)',
                  lambda m: m[1] + (str(int(m[2]) - off) if int(m[2]) > off else f'{m[2]} of gow.js'), text)


def body_of(expr): return expr if re.search(r'\breturn\b', expr) else f'return ({expr});'


def cmd_state(a, io, live): io.json(live.call('return G.snapshot();'))
def cmd_eval(a, io, live): io.json(live.call(body_of(a.js), timeout=a.timeout))
def cmd_read(a, io, live):
    addr, size = addr_arg(a.addr, live.get_decomp())
    for row in live.call(f'return T.read({addr}, {int(a.len, 0) if a.len else size or 0x40});'): io.json(row)
def cmd_disasm(a, io, live):
    for r in live.call(f'return T.disasm({js_addr(a.addr, live.get_decomp())}, {a.count});'):
        where_str = r.get('where', '')
        notes = [x for x in (r.get('target') and '-> ' + r['target'], r.get('ref'), r.get('note')) if x]
        tag = '' if not where_str or '+' in where_str else f'   <{where_str}>'
        io.out(f"{r.get('va', '?'):>10}  {r.get('bytes', ''):<32} {r.get('asm', r.get('error', ''))}" + ('  ; ' + ' '.join(notes) if notes else '') + tag)
def cmd_shader(a, io, live):
    import shader
    if a.at:
        raw = live.call(f'const p = A({js_addr(a.target, live.get_decomp())}); if (p.readU32() !== 0xbeeb03ff) throw new Error("no shader header at " + p); '
                        'return Array.from(new Uint8Array(p.readByteArray((p.add(4).readU32() + 1) * 8)));')
        info, lines = shader.describe(code=bytes(raw))
    else:
        info, lines = shader.describe(int(a.target, 16))
    io.json(info)
    for pc, txt in lines: io.out(f'{pc:5}  {txt}')


def cmd_find(a, io, live):
    """Runs memory.py on free-threaded Python: resident pages only, read in parallel from outside the game."""
    import shutil
    exe = shutil.which('python3.14t') or shutil.which('python3.13t')
    if not exe: raise Fail('free-threaded Python not found (uv python install 3.14t)')
    argv = [exe, '-I', str(HERE / 'memory.py'), 'find', a.kind, a.value, '--max', str(a.max)]
    if a.all: argv.append('--all')
    if live.target_pid is not None: argv += ['--pid', str(live.target_pid)]
    p = subprocess.run(argv, capture_output=True, text=True)
    for line in p.stdout.splitlines(): io.out(line)
    for line in p.stderr.splitlines(): io.err(line)
    if p.returncode: raise Fail(f'memory.py find failed ({p.returncode})', p.returncode)
def cmd_watch(a, io, live):
    addr, size = addr_arg(a.addr, live.get_decomp())
    size = a.size or next(n for n in (8, 4, 2, 1) if n <= (size or 4))  # a field's size, capped by the debug registers
    io.json(live.call(f'return T.watch({addr}, {size}, {json.dumps("rw" if a.rw else "w")}, {a.seconds}, {a.max});'))


def cmd_snap(a, io, live):
    meta = live.call(f'const p = A({js_addr(a.addr, live.get_decomp())}); return {{pid: Process.id, addr: p.toString(), frame: G.frame(), '
                     f'bytes: Array.from(new Uint8Array(p.readByteArray({int(a.len, 0)})))}};')
    d = LOCAL / 'snaps'; d.mkdir(parents=True, exist_ok=True)
    (d / f'{a.name}.bin').write_bytes(bytes(meta.pop('bytes')))
    meta.update(name=a.name, len=int(a.len, 0), time=datetime.datetime.now().isoformat(timespec='milliseconds'))
    (d / f'{a.name}.json').write_text(json.dumps(meta))
    io.json(meta)


def cmd_diff(a, io, live):
    import struct
    d = LOCAL / 'snaps'
    try: x, y = ((d / f'{n}.bin').read_bytes() for n in (a.a, a.b))
    except FileNotFoundError as e: raise Fail(f'no snapshot {pathlib.Path(e.filename).stem}')
    size, fmt = {'u8': (1, '<B'), 'u32': (4, '<I'), 'f32': (4, '<f')}[a.as_]
    n = 0
    for o in range(0, min(len(x), len(y)) - size + 1, size):
        if x[o:o + size] != y[o:o + size]:
            vx, vy = struct.unpack_from(fmt, x, o)[0], struct.unpack_from(fmt, y, o)[0]
            if a.as_ == 'f32': vx, vy = round(vx, 6), round(vy, 6)
            io.json({'off': hex(o), a.a: vx, a.b: vy})
            n += 1
    io.err(json.dumps({'differences': n}))


def js_fields(pairs):
    out = []
    for p in pairs:
        k, sep, e = p.partition('=')
        if not sep or not k.isidentifier(): raise Fail(f'bad field {p!r}: use NAME=JS')
        out.append(f'{json.dumps(k)}: (() => {{ try {{ return {e}; }} catch (x) {{ return String(x); }} }})()')
    return ', '.join(out)


def js_lets(pairs):
    names, stmts = [], []
    for p in pairs:
        k, sep, e = p.partition('=')
        if not sep or not k.isidentifier(): raise Fail(f'bad --let {p!r}: use NAME=JS')
        names.append(k)
        stmts.append(f'const {k} = (() => {{ try {{ return ({e}); }} catch (_) {{ return null; }} }})();')
    return names, ' '.join(stmts)


def stream_rows(live, code, io, a, stream):
    """Loads code that emits rows on `stream`; prints them until --seconds or --max."""
    count = [0]
    def on_message(p):
        if p.get('t') == 'rows' and p['stream'] == stream:
            for row in p['rows']:
                if count[0] < a.max: io.json(dict(zip(p['cols'], row))); count[0] += 1
        elif p.get('t') == 'log': io.err(json.dumps({'log': p['text']}))
    script, _ = live.load(code, on_message)
    try:
        deadline = time.monotonic() + a.seconds
        while time.monotonic() < deadline and count[0] < a.max: time.sleep(0.05)
        try: script.exports_sync.flush()
        except Exception: pass
        time.sleep(0.15)
    finally:
        unload(script)
    return count[0]


def cmd_probe(a, io, live):
    if a.hw and a.do: raise Fail('--hw registers are a snapshot taken by the trap: use the inline probe (no --hw) for --do')
    target = js_addr(a.addr, live.get_decomp())
    if a.dry:
        if a.hw: raise Fail('--dry applies to the inline probe (--hw changes no code)')
        io.json(live.call(f'return probe({target}, () => {{}}, {{dry: true}});'))
        return
    _, let_stmts = js_lets(a.let)
    when_check = f'if (!(() => {{ try {{ return Boolean({a.when}); }} catch (_) {{ return false; }} }})()) return;' if a.when else ''
    state_spread = '...G.brief(actor), ' if a.state else ''
    do = '; '.join(a.do)
    code = f"""
let left = {a.max};
const onHit = (r, d) => {{ if (left <= 0) return; const actor = G.mainActor(); {let_stmts} {when_check} left--;
    const row = {{pid: Process.id, frame: G.frame(), {state_spread}{js_fields(a.field)}}}; {do}; emit('probe', row); }};
const info = {'bp' if a.hw else 'probe'}({target}, onHit);
log(JSON.stringify(plain(info)));
"""
    hits = stream_rows(live, code, io, a, 'probe')
    io.err(json.dumps({'pid': live.pid, 'hits': hits}))


def cmd_window(a, io, live):
    io.json(live.call('return {pid: Process.id, sdl_window_id: SDL.windowId() || null};', host_only=True))


def cmd_input(a, io, live):
    # The old pad counts remain accepted as 60 Hz durations. SDL input also works while guest frames are stopped.
    hold, gap = a.hold_ms, a.gap_ms
    if hold is None: hold = 60 if a.hold is None else round(a.hold * 1000 / 60)
    if gap is None: gap = 100 if a.gap is None else round(a.gap * 1000 / 60)
    if hold <= 0 or gap < 0 or not (0 < a.timeout < float('inf')):
        raise Fail('input requires a positive hold and timeout and a nonnegative gap')
    action = 'keys' if a.cmd == 'key' else 'pad'
    with live.input_lock:
        rows = live.call(f'return await SDL.{action}({json.dumps(a.steps)}, {hold}, {gap}, {a.timeout * 1000});',
                         timeout=a.timeout + 1, host_only=True)
    for row in rows: io.json(row)


def cmd_trace(a, io, live):
    decomp = live.get_decomp()
    target = js_addr(a.va, decomp)
    caller = f', {{caller: {resolve_va_int(a.caller, decomp)}}}' if a.caller else ''
    scope = 'const args = [0, 1, 2, 3, 4, 5].map(i => c.arg(i)), f = i => c.f(i), actor = G.mainActor();'
    let_names, let_stmts = js_lets(a.let)
    save_lets = f'c.data._let = {{{", ".join(let_names)}}};' if let_names else ''
    load_lets = f'const {{{", ".join(let_names)}}} = c.data._let;' if let_names else ''
    when_check = f'if (!(() => {{ try {{ return Boolean({a.when}); }} catch (_) {{ return false; }} }})()) return;' if a.when else ''
    state_spread = '...G.brief(actor), ' if a.state else ''
    code = f"""
let left = {a.max};
hookx({target}, {{
    onEnter(c) {{ if (left <= 0) return; {scope} {let_stmts} {when_check} {save_lets}
        c.data.row = {{pid: Process.id, frame: G.frame(), caller: where(c.caller), {state_spread}{js_fields(a.enter)}}}; {'; '.join(a.do_enter)}; }},
    onLeave(c) {{ if (!c.data.row || left <= 0) return; left--; {scope} {load_lets} const ret = c.ret, retf = c.retf;
        Object.assign(c.data.row, {{{js_fields(a.leave)}}}); {'; '.join(a.do_leave)}; emit('trace', c.data.row); }},
}}{caller});
"""
    calls = stream_rows(live, code, io, a, 'trace')
    io.err(json.dumps({'pid': live.pid, 'calls': calls}))


def cmd_patch(a, io, live):
    if a.action == 'list':
        rows = live.call('return T.patches();')
        for r in rows:
            if (not a.source or r['source'] == a.source) and (not a.kind or r['kind'] == a.kind): io.json(r)
        return
    if not a.key: raise Fail(f'patch {a.action} needs #INDEX or VA')
    key = int(a.key[1:]) if a.key.startswith('#') else int(a.key, 16)
    io.json(live.call(f'return T.patch({key}, {"true" if a.action == "on" else "false"});'))


def cmd_frame(a, io, live):
    try:
        frame.cmd_frame(a, io, live, LOCAL, cwd=live.cwd)
    except (ValueError, FileNotFoundError, KeyError) as e:
        raise Fail(str(e))


def cmd_gpu(a, io, live):
    try:
        gpuprof.cmd_gpu(a, io, live)
    except (ValueError, FileNotFoundError, KeyError) as e:
        raise Fail(str(e))


def cmd_frametimes(a, io, live):
    try:
        frametimes.cmd_frametimes(a, io, live)
    except (ValueError, FileNotFoundError, KeyError) as e:
        raise Fail(str(e))


def cmd_boom(a, io, live):
    try:
        boom.cmd_boom(a, io, live)
    except (ValueError, FileNotFoundError, KeyError) as e:
        raise Fail(str(e))


# -------------------------------------------------------------------------------------------------------- static

def cmd_fn(a, io, live):
    d = static.Decomp(a.module)
    try: f = d.find(a.func)
    except LookupError as e: raise Fail(str(e))
    syms = d.symbols()
    if f[0] in syms: io.out(f'// {syms[f[0]][0]}: {syms[f[0]][1]}')
    io.out(d.body(f).rstrip())


def cmd_xref(a, io, live):
    d = static.Decomp(a.module)
    syms, key = d.symbols(), a.name
    v = static.parse_va(key)
    if v is None:
        v = next((va for va, (n, _) in syms.items() if n == key), None)
    tokens = [f'FUN_{v:08x}', f'DAT_{v:08x}', f'0x{v:x}'] if v is not None else [key]
    seen = 0
    for t in tokens:
        for f, lines in d.refs(t):
            lines = [l for l in lines if not re.match(r'\* (Function|Entry|File):', l)]
            if not lines or (f[0] == v and t.startswith('FUN_')): continue  # the function's own header and signature
            io.out(f'{static.where(f[0], d, syms)} ({f[1]} @ {f[0]:#x}): {len(lines)}x  ' + ' | '.join(lines[:3]))
            seen += 1
    io.err(json.dumps({'search': 'textual', 'module': a.module, 'tokens': tokens, 'matches': seen}))
    if not seen:
        raise Fail(f'no textual references to {key} in {a.module}.c (tokens: {", ".join(tokens)}; indirect/vtable calls are not found by textual search)')


def cmd_grep(a, io, live):
    d = static.Decomp(a.module)
    syms = d.symbols()
    for f, line in d.grep(a.regex, a.max, a.ignore_case): io.out(f'{static.where(f[0], d, syms)}: {line}')


def cmd_sym(a, io, live):
    syms = static.load_symbols()
    if not a.va:
        for va, (n, note) in sorted(syms.items()): io.out(f'{va:08x}  {n}  {note}')
        return
    v = int(a.va, 16)
    if a.rm:
        syms.pop(v, None); static.save_symbols(syms); return
    if not a.name:
        io.json({'va': hex(v), 'where': static.where(v, static.Decomp(), syms), 'note': syms.get(v, ('', ''))[1]})
        return
    syms[v] = (a.name, ' '.join(a.note))
    static.save_symbols(syms)
    io.out(f'{v:08x}  {a.name}  {" ".join(a.note)}')


def field_line(off, f, t, note, value=None):
    return (f'  +{off:#06x}  {f:<20} {t:<12}' + ('' if value is None else f' {value}') + (f'   ; {note}' if note else '')).rstrip()


def cmd_struct(a, io, live):
    structs = static.load_structs()
    if not a.struct:
        for n, s in sorted(structs.items()):
            io.out(f'{n}  {len(s["fields"])} fields' + (f'  base {s["base"][0]}' if s['base'] else ''))
        return
    if not re.fullmatch(r'[A-Za-z_]\w*', a.struct) or a.struct in static._JS_GLOBALS:
        raise Fail(f'{a.struct!r}: struct names are identifiers other than the agent globals ({", ".join(sorted(static._JS_GLOBALS))})')
    s = structs.get(a.struct) or {'base': None, 'fields': {}}
    if not a.off:
        if a.rm: structs.pop(a.struct, None); static.save_structs(structs); return
        if a.struct not in structs: raise Fail(f'no struct {a.struct} (gowscope struct lists them)')
        if s['base']: io.out(f'{a.struct}  base {s["base"][0]}' + (f'   ; {s["base"][1]}' if s['base'][1] else ''))
        for off, f in sorted(s['fields'].items()): io.out(field_line(off, *f))
        return
    if a.off == 'base':
        if a.rm: s['base'] = None
        elif not a.field: io.json({'struct': a.struct, 'base': s['base']}); return
        else: s['base'] = (a.field, ' '.join(filter(None, (a.type, *a.note))))
    else:
        off = int(a.off, 16)
        if a.rm: s['fields'].pop(off, None)
        elif not a.field: io.json({'struct': a.struct, 'off': hex(off), 'field': s['fields'].get(off)}); return
        else:
            if not re.fullmatch(r'[A-Za-z_]\w*', a.field): raise Fail(f'{a.field!r}: field names are identifiers')
            if not a.type or not (a.type in static.SIZES or re.fullmatch(r'[A-Za-z_]\w*\*', a.type) or a.type in structs):
                raise Fail(f'type {a.type!r}: one of {", ".join(static.SIZES)}, Name* (pointer to a struct) or an existing struct')
            if (dup := next((o for o, f in s['fields'].items() if f[0] == a.field and o != off), None)) is not None:
                raise Fail(f'{a.struct}.{a.field} already names +{dup:#x}')
            s['fields'][off] = (a.field, a.type, ' '.join(a.note))
    structs[a.struct] = s
    if not s['base'] and not s['fields']: structs.pop(a.struct)
    static.save_structs(structs)
    if a.off == 'base': io.out(f'{a.struct}  base {s["base"][0] if s["base"] else "(removed)"}')
    else: io.out(field_line(off, *s['fields'][off]) if off in s['fields'] else f'  +{off:#06x}  (removed)')


def cmd_inspect(a, io, live):
    s = struct_addr(a.target, live.get_decomp())
    if not s: raise Fail(f'{a.target}: not a struct path (gowscope struct lists them)')
    expr, typ, _ = s
    if typ.endswith('*'): expr, typ = expr + '.readPointer()', typ[:-1]
    structs = static.load_structs()
    if typ not in structs: raise Fail(f'{a.target} is a {typ}, not a struct: use read')
    fields = sorted(structs[typ]['fields'].items())
    r = live.call(f'const p = {expr}; return {{addr: p.toString(), values: T.fields(p, {json.dumps([[o, f[1]] for o, f in fields])})}};')
    io.out(f'{typ} @ {r["addr"]}')
    for (off, f), v in zip(fields, r['values']):
        io.out(field_line(off, *f, f'{v} ({v:#x})' if f[1][0] in 'ui' and isinstance(v, int) and v > 9 else v))


# ------------------------------------------------------------------------------------------------------ run mode

def cmd_run(a, io, live):
    import frida
    a.out.mkdir(parents=True, exist_ok=True)
    log_file = (a.out / 'log.txt').open('a', buffering=1)
    def log(text):
        line = f'{datetime.datetime.now():%H:%M:%S.%f}'[:-3] + ' ' + text
        io.out(line); log_file.write(line + '\n')
    deadline = time.monotonic() + a.seconds if a.seconds else None
    sources, files = [LIBRARY, a.script, static.SYMBOLS], {}
    try:
        while not deadline or time.monotonic() < deadline:
            try: session = live.attach()
            except Fail:
                if a.once: raise
                time.sleep(1); continue
            log('[gowscope] attached to gow3.exe')
            script, stamp = None, None
            while not session.is_detached and (not deadline or time.monotonic() < deadline):
                if (mtimes := tuple(p.stat().st_mtime for p in sources if p.exists())) != stamp:
                    stamp = mtimes
                    if script: unload(script)
                    for f, _ in files.values(): f.close()
                    files.clear()
                    tag = datetime.datetime.now().strftime('%H%M%S')
                    def on_message(p, tag=tag):
                        if p['t'] != 'rows': return log(p['text'])
                        if p['stream'] not in files:
                            f = (a.out / f"{p['stream']}-{tag}.csv").open('w', newline='', buffering=1 << 16)
                            (w := csv.writer(f)).writerow(p['cols']); files[p['stream']] = (f, w)
                            log(f"[gowscope] {p['stream']} -> {f.name}")
                        files[p['stream']][1].writerows(p['rows'])
                    try:
                        script, _ = live.load(a.script.read_text(encoding='utf-8'), on_message, a.script.stem)
                        script.on('message', lambda m, d: m['type'] == 'error' and log('[error] ' + user_lines(m.get('stack') or '')))
                        log(f'[gowscope] loaded {a.script.name}')
                    except Fail as e:
                        log(f'[error] {e}'); script = None
                time.sleep(0.5)
            if script and not session.is_detached:
                try: script.exports_sync.flush(); time.sleep(0.2)
                except (frida.InvalidOperationError, frida.TransportError): pass
                unload(script)
            if session.is_detached: log('[gowscope] game closed')
            if a.once: break
    except KeyboardInterrupt:
        pass
    finally:
        for f, _ in files.values(): f.close()
        log_file.close()


# -------------------------------------------------------------------------------------------------------- daemon

class IO:
    def __init__(self, write): self.write = write
    def out(self, text): self.write({'o': text})
    def err(self, text): self.write({'e': text})
    def json(self, value): self.out(json.dumps(value))


class StdIO(IO):
    def __init__(self): pass
    def out(self, text): print(text, flush=True)
    def err(self, text): print(text, file=sys.stderr, flush=True)


def execute(argv, io, live, cwd=None, env_pid=None):
    try:
        a = parser().parse_args(argv)
    except UsageError as e:
        io.err(json.dumps({'error': str(e)}))
        return 2
    except SystemExit as e:
        return int(e.code or 0)
    target_pid = getattr(a, 'pid', None)
    if target_pid is None and env_pid:
        try: target_pid = int(env_pid)
        except ValueError:
            io.err(json.dumps({'error': f'invalid GOWSCOPE_PID: {env_pid!r}'})); return 1
    req_live = LiveRequest(live, target_pid=target_pid, cwd=cwd)
    try:
        a.fn(a, io, req_live)
        return 0
    except Fail as e:
        io.err(json.dumps({'error': str(e)})); return e.code
    except Exception as e:
        io.err(json.dumps({'error': f'{type(e).__name__}: {e}'})); return 1


def serve():
    live, idle = Live(), [time.monotonic()]
    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            line = self.rfile.readline()
            if not line.strip(): return  # a `daemon status` probe
            req = json.loads(line)
            idle[0] = time.monotonic()
            lock = threading.Lock()
            def write(msg):
                with lock: self.wfile.write((json.dumps(msg) + '\n').encode()); self.wfile.flush()
            if req['argv'] == ['_stop']:
                try:
                    write({'exit': 0})
                    self.request.shutdown(socket.SHUT_WR)
                except OSError:
                    pass
                threading.Thread(target=server.shutdown).start()
                return
            if req['argv'] == ['_status']:
                try: write({'o': json.dumps({'attached_pid': live.pid}), 'exit': 0})
                except OSError: pass
                return
            try:
                write({'exit': execute(req['argv'], IO(write), live, cwd=req.get('cwd'), env_pid=req.get('env_pid'))})
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass
    socketserver.ThreadingTCPServer.daemon_threads = True
    server = socketserver.ThreadingTCPServer(('127.0.0.1', 0), Handler)
    LOCAL.mkdir(parents=True, exist_ok=True)
    DAEMON.write_text(json.dumps({'port': server.server_address[1], 'pid': os.getpid(), 'version': version()}))
    def reaper():  # leave after an hour without requests
        while time.monotonic() - idle[0] < 3600: time.sleep(30)
        server.shutdown()
    threading.Thread(target=reaper, daemon=True).start()
    try:
        server.serve_forever()
    finally:
        live.close()
        DAEMON.unlink(missing_ok=True)


def connect():
    try:
        info = json.loads(DAEMON.read_text())
        s = socket.create_connection(('127.0.0.1', info['port']), timeout=2)
        s.settimeout(None)
        return s, info
    except (OSError, ValueError, KeyError):
        return None, None


def request(s, argv, env_pid=None, cwd=None, io=None):
    if io is None: io = StdIO()
    payload = {'argv': argv, 'cwd': cwd or os.getcwd(), 'env_pid': env_pid if env_pid is not None else os.environ.get('GOWSCOPE_PID')}
    code, got_exit = 1, False
    try:
        s.sendall((json.dumps(payload) + '\n').encode())
        for line in s.makefile('r', encoding='utf-8'):
            m = json.loads(line)
            if 'o' in m: io.out(m['o'])
            elif 'e' in m: io.err(m['e'])
            if 'exit' in m: code, got_exit = m['exit'], True; break
    except (ConnectionResetError, BrokenPipeError, ConnectionAbortedError, OSError) as e:
        if argv == ['_stop']:
            return 0
        if not got_exit:
            io.err(json.dumps({'error': f'daemon connection closed: {e}'}))
            return 1
    finally:
        try: s.close()
        except OSError: pass
    return 0 if argv == ['_stop'] and not got_exit else code


def daemon_client(argv):
    s, info = connect()
    if s and info.get('version') != version():  # its code changed since it started: let it detach and leave first
        request(s, ['_stop']); s = None
        for _ in range(100):
            if not DAEMON.exists(): break
            time.sleep(0.05)
    if not s:
        LOCAL.mkdir(parents=True, exist_ok=True)
        DAEMON.unlink(missing_ok=True)
        flags = 0x00000008 | 0x00000200 | 0x08000000  # DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW
        with (LOCAL / 'daemon.log').open('a') as log:
            subprocess.Popen([sys.executable, str(HERE / 'gowscope.py'), '_serve'], stdin=subprocess.DEVNULL,
                             stdout=log, stderr=log, creationflags=flags, close_fds=True)
        for _ in range(100):
            time.sleep(0.05)
            if (s := connect()[0]): break
        else:
            print(json.dumps({'error': 'daemon did not start (tools/local/gowscope/daemon.log)'}), file=sys.stderr)
            return 1
    return request(s, argv)


HELP_FLAGS = ('-h', '--help', '-help')


def parser():
    pid_parent = argparse.ArgumentParser(add_help=False)
    pid_parent.add_argument('--pid', type=int, default=argparse.SUPPRESS, help='target gow3.exe PID (overrides GOWSCOPE_PID)')
    sections = {'frame': [], 'boom': [], 'gpu': []}
    ap = CommandParser(prog='gowscope', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                       add_help=False)
    ap.add_argument(*HELP_FLAGS, action='help', help='show this help message and exit')
    ap.add_argument('--pid', type=int, default=None, help='target gow3.exe PID (overrides GOWSCOPE_PID)')
    sub = ap.add_subparsers(dest='cmd')
    def cmd(name, fn, help, *args):
        p = sub.add_parser(name, help=help, parents=[pid_parent]); p.set_defaults(fn=fn)
        for names, kw in args: p.add_argument(*names, **kw)
    module_arg = (['--module'], {'choices': static.MODULES, 'default': 'gow3', 'help': 'decompilation module'})
    cmd('fn', cmd_fn, 'decompiled C of a function', (['func'], {}), module_arg)
    cmd('xref', cmd_xref, 'functions mentioning a FUN_/DAT_/symbol/VA (textual search)', (['name'], {}), module_arg)
    cmd('grep', cmd_grep, 'regex over the decompiled code', (['regex'], {}), (['--max'], {'type': int, 'default': 50}),
        (['-i', '--ignore-case'], {'action': 'store_true'}), module_arg)
    cmd('sym', cmd_sym, 'list / show / set / remove symbols', (['va'], {'nargs': '?'}), (['name'], {'nargs': '?'}),
        (['note'], {'nargs': '*'}), (['--rm'], {'action': 'store_true'}))
    cmd('struct', cmd_struct, 'list / show / set / remove struct fields (structs.tsv)', (['struct'], {'nargs': '?'}),
        (['off'], {'nargs': '?', 'help': 'hex offset, or base (JS that finds the usual instance)'}),
        (['field'], {'nargs': '?'}), (['type'], {'nargs': '?', 'help': f'{"/".join(static.SIZES)}, Name*, or a struct'}),
        (['note'], {'nargs': '*'}), (['--rm'], {'action': 'store_true'}))
    cmd('inspect', cmd_inspect, 'live values of a struct\'s fields (Actor, Actor.move, Actor@ADDR)', (['target'], {}))
    cmd('state', cmd_state, 'engine snapshot')
    cmd('eval', cmd_eval, 'evaluate JS in the game', (['js'], {}), (['--timeout'], {'type': float, 'default': 15.0, 'help': 'async Promise timeout in seconds'}))
    cmd('read', cmd_read, 'annotated memory dump', (['addr'], {}),
        (['len'], {'nargs': '?', 'help': 'default: the struct field\'s size, else 0x40'}))
    cmd('disasm', cmd_disasm, 'disassemble live code', (['addr'], {}), (['count'], {'nargs': '?', 'type': int, 'default': 24}))
    cmd('shader', cmd_shader, 'game shader by code hash (AES or xxh) or live address: file, WAD record, both hashes, GCN listing (dword pcs)',
        (['target'], {'help': 'code hash (hex), or an address with --at'}), (['--at'], {'action': 'store_true', 'help': 'target is a live address of the code'}))
    cmd('trace', cmd_trace, 'hook a VA or symbol, one JSON line per call', (['va'], {}), (['--caller'], {}),
        (['--let'], {'action': 'append', 'default': [], 'metavar': 'K=JS', 'help': 'compute once per hit, shared by --when/--enter/--leave/--do-*'}),
        (['--when'], {'default': None, 'metavar': 'JS', 'help': 'only record/count hits where JS is truthy'}),
        (['--state'], {'action': 'store_true', 'help': 'include compact engine state (move, buttons, dt, position) in each row'}),
        (['--enter'], {'action': 'append', 'default': [], 'metavar': 'K=JS'}),
        (['--leave'], {'action': 'append', 'default': [], 'metavar': 'K=JS'}),
        (['--do-enter'], {'action': 'append', 'default': [], 'metavar': 'JS'}),
        (['--do-leave'], {'action': 'append', 'default': [], 'metavar': 'JS'}),
        (['--seconds'], {'type': float, 'default': 10}), (['--max'], {'type': int, 'default': 1000}))
    cmd('probe', cmd_probe, 'registers at any instruction (inline stub, or --hw breakpoint)', (['addr'], {}),
        (['--let'], {'action': 'append', 'default': [], 'metavar': 'K=JS', 'help': 'compute once per hit, shared by --when/--field/--do'}),
        (['--when'], {'default': None, 'metavar': 'JS', 'help': 'only record/count hits where JS is truthy'}),
        (['--state'], {'action': 'store_true', 'help': 'include compact engine state (move, buttons, dt, position) in each row'}),
        (['--field'], {'action': 'append', 'default': [], 'metavar': 'K=JS'}),
        (['--do'], {'action': 'append', 'default': [], 'metavar': 'JS'}), (['--hw'], {'action': 'store_true'}),
        (['--dry'], {'action': 'store_true', 'help': 'show the stub and the bytes it would write, change nothing'}),
        (['--seconds'], {'type': float, 'default': 10}), (['--max'], {'type': int, 'default': 200}))
    cmd('window', cmd_window, 'print the active game SDL window ID')
    input_args = (
        (['--hold-ms'], {'type': int, 'help': 'milliseconds held per step (default: 60)'}),
        (['--gap-ms'], {'type': int, 'help': 'milliseconds released after each step (default: 100)'}),
        (['--hold'], {'type': int, 'help': 'legacy hold duration in 60 Hz ticks'}),
        (['--gap'], {'type': int, 'help': 'legacy gap duration in 60 Hz ticks'}),
        (['--timeout'], {'type': float, 'default': 30, 'help': 'sequence timeout in seconds'}),
    )
    cmd('key', cmd_input, 'send SDL keys to the game or ImGui (e.g. key S Space R)',
        (['steps'], {'nargs': '+', 'metavar': 'KEY', 'help': 'SDL key names or none to wait'}), *input_args)
    cmd('pad', cmd_input, 'use a virtual SDL gamepad in the game or ImGui (e.g. pad down cross)',
        (['steps'], {'nargs': '+', 'metavar': 'STEP', 'help': 'e.g. down cross, r1+square, lx=0 (left), select (Back), none'}), *input_args)
    cmd('patch', cmd_patch,"the port's applied patches: list, or switch one off/on live", (['action'], {'choices': ['list', 'on', 'off']}),
        (['key'], {'nargs': '?', 'help': '#INDEX or VA'}), (['--source'], {'choices': ['hooks', 'game', 'extras']}),
        (['--kind'], {'choices': ['detour', 'bytes']}))
    fp = sub.add_parser('frame', help='freeze frames, capture swapchain/RT/texture PNGs, and cross-reference a screen rect', parents=[pid_parent])
    fsub = fp.add_subparsers(dest='action', required=True)
    def fcmd(name, help, *args):
        sections['frame'].append((name, help))
        p = fsub.add_parser(name, help=help, parents=[pid_parent]); p.set_defaults(fn=cmd_frame)
        for names, kw in args: p.add_argument(*names, **kw)
    fcmd('status', 'show freeze state, held submit, frame, and swapchain/game area geometry')
    fcmd('freeze', 'hold the game thread on the next submit, until thawed', (['-s', '--seconds'], {'type': float, 'default': 0.0, 'help': 'thaw by itself after S seconds (default: hold until thawed)'}))
    fcmd('thaw', 'resume normal frame execution')
    fcmd('step', 'advance N frames and freeze again, each with the last running step (or --dt ms)',
         (['count'], {'nargs': '?', 'type': int, 'default': 1}), (['-s', '--seconds'], {'type': float, 'default': 0.0, 'help': 'thaw by itself after S seconds (default: hold until thawed)'}),
         (['--dt'], {'type': float, 'default': 0.0, 'help': 'step of each frame in ms (default: the last running frame)'}))
    fcmd('screen', 'capture the presented swapchain to PNG', (['--out'], {'help': 'output directory or .png file'}))
    fcmd('capture', 'capture swapchain, targets, textures, SPIR-V, or draw trace (optionally stopped at draw N)',
         (['--screen'], {'action': 'store_true'}), (['--targets'], {'action': 'store_true'}),
         (['--target'], {'help': 'keep only render target at guest base hex'}),
         (['--textures'], {'action': 'store_true'}), (['--spirv'], {'action': 'store_true'}),
         (['--stop'], {'type': int, 'help': 'stop frame execution after draw N'}),
         (['--rect'], {'help': 'probe rect X:Y[:W:H] (normalized <=1 or pixels)'}),
         (['--out'], {'help': 'output directory'}), (['--timeout'], {'type': float, 'default': 60.0}))
    fcmd('pick', 'probe a screen rect and list draws/dispatches, textures, buffers, and writers that changed it',
         (['rect'], {'help': 'X:Y[:W:H] or X,Y[,W,H] (normalized <=1 or pixels)'}),
         (['--stop'], {'type': int, 'help': 'stop frame execution after draw N'}),
         (['--screen'], {'action': 'store_true'}), (['--targets'], {'action': 'store_true'}),
         (['--textures'], {'action': 'store_true'}), (['--buffers'], {'action': 'store_true'}),
         (['--writers'], {'nargs': '?', 'const': 0.5, 'type': float, 'help': 'watch constant/buffer/PM4 addresses (seconds)'}),
         (['--watch-max'], {'type': int, 'default': 12}), (['--out'], {'help': 'output directory'}))
    fcmd('draw', 'inspect a single draw from draws.txt (with optional live buffer dumps and writers)',
         (['index'], {'type': int}), (['--dir'], {'help': 'capture directory or draws.txt path (default: latest)'}),
         (['--buffers'], {'action': 'store_true'}),
         (['--writers'], {'nargs': '?', 'const': 0.5, 'type': float, 'help': 'watch constant/buffer/PM4 addresses (seconds)'}))
    bm = sub.add_parser('boom', help='live bone/stream/race detector and auto-freeze', parents=[pid_parent])
    bsub = bm.add_subparsers(dest='action', required=True)
    def bcmd(name, help_, *opts):
        sections['boom'].append((name, help_))
        p = bsub.add_parser(name, help=help_, parents=[pid_parent])
        for args, kw in opts:
            p.add_argument(*args, **kw)
        p.set_defaults(fn=cmd_boom)
        return p
    boom_arm_opts = (
        (['--no-bones'], {'action': 'store_true', 'help': 'disable bone matrix and pose jump audit'}),
        (['--stream'], {'action': 'store_true', 'help': 'enable float vertex stream NaN/Inf/huge check'}),
        (['--race'], {'action': 'store_true', 'help': 'enable PAGE_READONLY arena guard, FlipBeforeCopy, hash diff, stale checks'}),
        (['--no-allocs'], {'action': 'store_true', 'help': 'disable 0x1aabe0 allocation caller tracking'}),
        (['--no-freeze'], {'action': 'store_true', 'help': 'do not auto-freeze frame on trigger'}),
        (['--delay'], {'type': int, 'help': 'sleep US microseconds before BeginFrame to widen race windows'}),
        (['--freeze-timeout'], {'type': float, 'help': 'auto-freeze timeout in seconds (default 60)'}),
        (['--freeze-on'], {'help': 'comma-separated reasons triggering auto-freeze, or all/none'}),
        (['--jump'], {'type': float, 'help': 'child bone root-relative jump threshold'}),
        (['--root-match'], {'type': float, 'help': 'max root bone-0 distance for pose matching'}),
        (['--split'], {'type': float, 'help': 'velocity pass 2-palette divergence threshold'}),
        (['--vertex-limit'], {'type': float, 'help': 'max abs float value for vertex stream check'}),
        (['--vs'], {'help': 'restrict audit to one vertex shader guest address (0 clears)'}),
        (['--max-draws'], {'type': int, 'help': 'max draws audited per submit'}),
    )
    bcmd('status', 'show live boom detector status and config')
    bcmd('off', 'disable detector, zero GPU delay, and unprotect guarded arenas')
    bcmd('clear', 'clear incident ring and reset pose history')
    bcmd('on', 'enable live boom detector with selected checks',
         *boom_arm_opts, (['--clear'], {'action': 'store_true', 'help': 'also clear ring and pose history'}))
    bcmd('watch', 'wait for live boom incidents (arms detector if currently off)',
         *boom_arm_opts,
         (['--rearm'], {'action': 'store_true', 'help': 'reapply config flags even if already active'}),
         (['--from-start'], {'action': 'store_true', 'help': 'include existing ring incidents'}),
         (['--seconds'], {'type': float, 'default': 30.0}),
         (['--max'], {'type': int, 'default': 1}),
         (['--writers'], {'type': float, 'default': 1.0,
                          'help': 'post-write: seconds of hardware watch on the changed bytes, first incident of each range (0: off)'}))
    bcmd('report', 'diagnose the incidents of a user\'s debug report (GOW3-glitch-*.zip or older GOW3-debug-*.zip, any .partN.zip of a set)',
         (['paths'], {'nargs': '+'}), (['--out'], {'help': 'extract screen/draws here (default tools/local/gowscope/reports)'}))
    bcmd('explain', 'diagnose a recorded incident: what changed, guard state, readers, writers, verdict and fix',
         (['seq'], {'type': int}),
         (['--writers'], {'type': float, 'default': 1.0, 'help': 'seconds of hardware watch on the changed bytes (0: off)'}))
    bcmd('list', 'list recorded incidents from the ring',
         (['--since'], {'type': int, 'default': 0}),
         (['--max'], {'type': int, 'default': 64}),
         (['--reason'], {'help': 'filter by comma-separated reasons'}))
    bcmd('ignore', 'suppress noisy reasons, VS addresses, or EBOOT alloc callers',
         (['--reason'], {'help': 'comma-separated reasons to ignore'}),
         (['--vs'], {'help': 'vertex shader address to ignore (up to 4)'}),
         (['--caller'], {'help': 'EBOOT caller VA from alloc tracking (up to 4)'}),
         (['--replace'], {'dest': 'append', 'action': 'store_false', 'help': 'replace ignore reason mask instead of adding'}),
         (['--reset'], {'action': 'store_true', 'help': 'clear all ignore filters first'}))
    gp = sub.add_parser('gpu', help='GPU time of every frame (GOW3_GPU_PROF): level, spikes and the draw/dispatch/shader behind each', parents=[pid_parent])
    gsub = gp.add_subparsers(dest='action', required=True)
    gpu_opts = ((['--k'], {'type': float, 'default': 1.25, 'help': 'spike: GPU time above k x median ...'}),
                (['--min-ms'], {'type': float, 'default': 0.5, 'help': '... and at least this many ms above it'}),
                (['--worst'], {'type': int, 'default': 5, 'help': 'spikes to explain'}),
                (['--top'], {'type': int, 'default': 8, 'help': 'items and draws listed per spike'}),
                (['--frame'], {'type': int, 'help': 'explain this GPU frame instead'}))
    def gcmd(name, help_, *opts, analysis=True):
        sections['gpu'].append((name, help_))
        p = gsub.add_parser(name, help=help_, parents=[pid_parent])
        for args, kw in (*opts, *(gpu_opts if analysis else ())): p.add_argument(*args, **kw)
        p.set_defaults(fn=cmd_gpu)
    gcmd('status', 'level, spike detector thresholds and ring counters', analysis=False)
    gcmd('half', 'half-resolution particles: switch manually or measure GPU milliseconds per frame at the current setting',
         (['mode'], {'nargs': '?', 'choices': ['on', 'off', 'status', 'measure'], 'default': 'status'}),
         (['--seconds'], {'type': float, 'default': 4.0, 'help': 'capture duration for measure'}), analysis=False)
    gcmd('level', 'switch live: 0 off, 1 passes/dispatches/uploads, 2 also every draw',
         (['level'], {'type': int, 'choices': [0, 1, 2]}),
         (['--k'], {'type': float, 'help': 'in-game spike detector: above k x median of the last 64 frames ...'}),
         (['--min-ms'], {'type': float, 'help': '... and at least this many ms above it'}), analysis=False)
    gcmd('watch', 'stream the GPU timings of every frame to a capture for S seconds, then explain the spikes',
         (['--seconds'], {'type': float, 'default': 10.0}),
         (['--level'], {'type': int, 'choices': [1, 2], 'help': 'profile at this level while watching, then restore'}),
         (['--back'], {'type': int, 'default': 0, 'help': 'also take up to N frames already in the live ring'}))
    gcmd('spikes', 'explain the spikes the game archived (with the normal frames before each), no watch needed')
    gcmd('report', 'explain a capture again (default: the latest)', (['file'], {'nargs': '?'}))
    gcmd('shaders', 'mean cost of every shader in a capture, or what changed between two spans of it (default: the latest)',
         (['file'], {'nargs': '?'}),
         (['--range'], {'nargs': '+', 'metavar': 'A-B', 'help': 'GPU frames: one span, or two to compare'}),
         (['--top'], {'type': int, 'default': 20}), analysis=False)
    cmd('frametimes', cmd_frametimes, 'CPU side of the recorded frames: game thread, GPU thread and waits, short frames against long',
        (['--last'], {'type': int, 'default': 5000, 'help': 'frames, when no --range is given'}),
        (['--range'], {'nargs': '+', 'metavar': 'A-B', 'help': 'recorder frames: one line per span'}),
        (['--save'], {'action': 'store_true', 'help': 'also write the recording for tools/framestat'}))
    cmd('watch', cmd_watch, 'hardware watchpoint: who writes/touches ADDR', (['addr'], {}),
        (['size'], {'nargs': '?', 'type': int, 'choices': [1, 2, 4, 8], 'help': 'default: the struct field\'s size, else 4'}),
        (['--rw'], {'action': 'store_true'}),
        (['--seconds'], {'type': float, 'default': 10}), (['--max'], {'type': int, 'default': 2000}))
    cmd('find', cmd_find, 'scan memory for a value', (['kind'], {'choices': ['u32', 'u64', 'f32', 'str', 'bytes']}),
        (['value'], {}), (['--all'], {'action': 'store_true'}), (['--max'], {'type': int, 'default': 50}))
    cmd('snap', cmd_snap, 'save a memory region', (['addr'], {}), (['len'], {}), (['name'], {}))
    cmd('diff', cmd_diff, 'compare two saved regions', (['a'], {}), (['b'], {}),
        (['--as'], {'dest': 'as_', 'choices': ['u8', 'u32', 'f32'], 'default': 'u32'}))
    cmd('run', cmd_run, 'long script with hot reload, rows to CSV', (['script'], {'type': pathlib.Path}),
        (['--out'], {'type': pathlib.Path, 'default': LOCAL / 'out'}), (['--seconds'], {'type': float, 'default': 0}),
        (['--once'], {'action': 'store_true'}))
    sub.add_parser('daemon', help='stop or show the background session').add_argument('action', choices=['stop', 'status'])
    ap.epilog = '\n'.join([
        *(f'  {group} {name:<8} {help_}' for group, actions in sections.items() for name, help_ in actions),
        '  patch list  list the port patches; patch on|off #INDEX|VA toggles one',
        '  daemon status  show the session; daemon stop detaches and closes it',
    ])
    return ap


LOCAL_COMMANDS = {'fn', 'xref', 'grep', 'sym', 'struct', 'diff', 'find', 'run'}
LOCAL_ACTIONS = {('boom', 'report'), ('gpu', 'report'), ('gpu', 'shaders')}  # files: no game needed


def initial_help(ap, argv, error=None):
    if error: print(f'gowscope: error: {error}', file=sys.stderr, flush=True)
    ap.print_help()
    pid = os.environ.get('GOWSCOPE_PID')
    for i, arg in enumerate(argv):
        if arg.startswith('--pid='): pid = arg.partition('=')[2]
        elif arg == '--pid' and i + 1 < len(argv): pid = argv[i + 1]
    live = Live(quiet=True)
    try:
        window_args = ['window', '--pid', str(int(pid))] if pid else ['window']
        result = {}
        io = IO(result.update)
        s, _ = connect()
        if s:
            s.settimeout(3)
            request(s, window_args, io=io)
        else:
            execute(window_args, io, live, env_pid=pid)
        if 'e' in result: raise Fail(json.loads(result['e'])['error'])
        info = json.loads(result['o'])
        print(f"SDL window ID: {info['sdl_window_id'] or 'not ready'} (PID {info['pid']})", flush=True)
    except Exception as e:
        print(f'SDL window ID: unavailable ({str(e).splitlines()[0]})', flush=True)
    finally:
        live.close()
    return 2 if error else 0


def main():
    argv = sys.argv[1:]
    if argv[:1] == ['_serve']: return serve()
    ap = parser()
    if len(argv) == 1 and argv[0] in HELP_FLAGS: return initial_help(ap, argv)
    try:
        a = ap.parse_args(argv)  # parse failures belong to the client, not the daemon log
    except UsageError as e:
        return initial_help(ap, argv, str(e))
    if a.cmd is None: return initial_help(ap, argv)
    if a.cmd == 'daemon':
        s, info = connect()
        if a.action == 'stop': return request(s, ['_stop']) if s else 0
        extra = {}
        if s:
            try:
                s.sendall((json.dumps({'argv': ['_status']}) + '\n').encode())
                line = s.makefile('r', encoding='utf-8').readline()
                if line:
                    m = json.loads(line)
                    if 'o' in m: extra = json.loads(m['o'])
            except (OSError, ValueError):
                pass
            finally:
                try: s.close()
                except OSError: pass
        print(json.dumps({'running': bool(s), **(info or {}), **extra})); return 0
    if a.cmd in LOCAL_COMMANDS or (a.cmd, getattr(a, 'action', None)) in LOCAL_ACTIONS or os.environ.get('GOWSCOPE_DIRECT'):
        live = Live()
        try: return execute(argv, StdIO(), live, cwd=os.getcwd(), env_pid=os.environ.get('GOWSCOPE_PID'))
        finally: live.close()
    return daemon_client(argv)


if __name__ == '__main__':
    sys.exit(main())
