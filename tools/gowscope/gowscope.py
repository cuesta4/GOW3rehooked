"""gowscope: one CLI for investigating the running GOW3 port — decompiled code, symbols, live memory, hooks.

Static (no game needed)
  fn FUNC                      decompiled C of a function (VA inside it, FUN_ name, symbol or unique substring)
  xref NAME|VA                 functions whose code mentions it (callers, users of a DAT_)
  grep REGEX [--max N]         matching decompiled lines, with their function
  sym [VA [NAME [NOTE]]] [--rm] list / show / name a VA (symbols.tsv, used by every output)
Live (gow3.exe running; one persistent Frida session in a background daemon)
  state                        frame, dt, delta, Kratos, position, move, buttons
  eval JS                      expression or body with `return`, result as JSON
  read ADDR [LEN]              hex + u32/f32 per qword, pointers annotated (code/data symbol or range)
  disasm ADDR [N]              live code, call/jmp targets and rip-relative operands named
  trace VA [--caller VA] [--enter K=JS] [--leave K=JS] [--do-enter JS] [--do-leave JS] [--seconds N] [--max N]
                               one JSON line per call; JS sees args[i], f(i) (xmm float), ret, retf, actor, c;
                               --do-* statements may change the call (c.setArg, c.setF, c.ret =, c.retf =)
  probe ADDR [--field K=JS] [--do JS] [--hw] [--seconds N] [--max N]
                               registers at any instruction: r.rax.., r.f(i), r.zf.., writable (r.setF, r.rax =)
  watch ADDR [SIZE] [--rw] [--seconds N] [--max N]
                               hardware watchpoint: which instructions write (or touch) it, with values
  find u32|u64|f32|str|bytes VALUE [--all] [--max N]
                               scan resident writable (or all readable) memory, in parallel on 3.14t
  patch list [--source hooks|game|extras] [--kind detour|bytes] / patch off|on #INDEX|VA
                               the port's applied patches (needs a build with the gow3_patches export); off writes the
                               game's original bytes back, on the port's again: A/B a fix without rebuilding
  frame status|freeze|step|thaw|screen|capture|pick|draw
                               live frame freeze, swapchain/RT/texture PNGs, rect pixel-change probing & writers
  boom status|on|off|watch|list|ignore|clear
                               live bone/stream/race detector (CPU audit, VEH write guards, GPU delay, auto-freeze)
  snap ADDR LEN NAME / diff NAME NAME [--as u8|u32|f32]
                               save a region / offsets that differ between two saves
  run SCRIPT.js [--seconds N] [--once]
                               long hooks script, reloaded on save, rows to CSV (runs in this process)
  daemon stop|status

ADDR/VA: a number in 0x01000000..0x02B48000 is an EBOOT (Ghidra) VA; any other number is a live address; anything
else is JS evaluated in the game (e.g. 'G.mainActor().add(0x3f08)'). Output is JSON lines (text for fn/xref/grep/
disasm); errors are JSON on stderr. Exit codes: 0 ok, 1 error, 2 gow3.exe not running.
"""
import argparse, csv, datetime, json, os, pathlib, re, socket, socketserver, subprocess, sys, threading, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import boom
import frame
import names as wad_names
import static

LIBRARY = HERE / 'agent' / 'gow.js'
LOCAL = HERE.parent / 'local' / 'gowscope'
DAEMON = LOCAL / 'daemon.json'


class Fail(Exception):
    def __init__(self, message, code=1): super().__init__(message); self.code = code


def version():  # the daemon restarts when its code changes
    return max(p.stat().st_mtime for p in (HERE / 'gowscope.py', HERE / 'static.py', HERE / 'names.py', HERE / 'frame.py', HERE / 'boom.py'))


def js_addr(text):
    """ADDR argument as JS: numbers stay numbers (A() applies the address rule), the rest is an expression."""
    try: return str(int(text, 0))
    except ValueError: return f'({text})'


# ---------------------------------------------------------------------------------------------------------- live

class Live:
    """One Frida session to gow3.exe, reattached when the game restarts. Scripts are per request."""
    def __init__(self):
        self.lock, self.session, self.decomp, self.modules = threading.Lock(), None, None, None

    def attach(self):
        import frida
        with self.lock:
            if self.session is not None and not self.session.is_detached: return self.session
            device = frida.get_local_device()
            pids = [p.pid for p in device.enumerate_processes() if p.name.lower() == 'gow3.exe']
            if os.environ.get('GOWSCOPE_PID'): pids = [int(os.environ['GOWSCOPE_PID'])]
            if not pids: raise Fail('gow3.exe is not running', 2)
            if len(pids) > 1: raise Fail(f'{len(pids)} gow3.exe processes ({pids}): close one or set GOWSCOPE_PID')
            pid = pids[0]
            self.session = device.attach(pid)
            self.session.on('detached', lambda reason, crash: print(
                f'{datetime.datetime.now():%H:%M:%S} detached from {pid}: {reason}' + (f'\n{crash.report}' if crash else ''), flush=True))
            print(f'{datetime.datetime.now():%H:%M:%S} attached to {pid}', flush=True)
            return self.session

    def close(self):
        """Detaches cleanly (the agent unloads its hooks inside the game) — never just exit with a session open."""
        with self.lock:
            if self.session is not None and not self.session.is_detached:
                try: self.session.detach()
                except Exception: pass
            self.session = None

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

    def load(self, code, on_message, name='gowscope'):
        import frida
        errors = []
        def handler(message, data):
            if message['type'] == 'error': errors.append(user_lines(message.get('stack') or message.get('description') or ''))
            else: on_message(message['payload'])
        session = self.attach()
        try:
            script = session.create_script(prefix(self.tables()) + code, name=name)
            script.on('message', handler)
            script.load()
        except (frida.InvalidArgumentError, frida.InvalidOperationError, frida.core.RPCException) as e:
            raise Fail(user_lines(str(e)))
        if errors:
            unload(script)
            raise Fail(errors[0])
        return script, errors

    def call(self, body):
        """Runs a JS body (`return` value) once names and symbols are set; returns the value."""
        import frida
        code = (f"rpc.exports.run = () => {{ try {{ return {{value: plain((() => {{ {body} }})())}}; }}"
                f" catch (e) {{ return {{error: String(e.stack || e)}}; }} }};")
        script, _ = self.load(code, lambda p: None)
        try:
            r = script.exports_sync.run()
        except frida.core.RPCException as e:
            raise Fail(user_lines(str(e)))
        finally:
            unload(script)
        if 'error' in r: raise Fail(user_lines(r['error']))
        return r.get('value')


def unload(script):
    try: script.exports_sync.dispose()
    except Exception: pass
    try: script.unload()
    except Exception: pass


def prefix(tables=''):  # library, then the tables line, then the caller's code
    return LIBRARY.read_text(encoding='utf-8') + '\n' + tables + '\n'


def user_lines(text):  # lines of the caller's code, without Frida's runtime frames
    off = prefix().count('\n')
    text = '\n'.join(l for l in text.split('\n') if '/frida/runtime/' not in l and 'at call (native)' not in l)
    return re.sub(r'((?<![\w/])/[\w.-]+\.js:|line )(\d+)',
                  lambda m: m[1] + (str(int(m[2]) - off) if int(m[2]) > off else f'{m[2]} of gow.js'), text)


def body_of(expr): return expr if re.search(r'\breturn\b', expr) else f'return ({expr});'


def cmd_state(a, io, live): io.json(live.call('return G.snapshot();'))
def cmd_eval(a, io, live): io.json(live.call(body_of(a.js)))
def cmd_read(a, io, live):
    for row in live.call(f'return T.read({js_addr(a.addr)}, {int(a.len, 0)});'): io.json(row)
def cmd_disasm(a, io, live):
    for r in live.call(f'return T.disasm({js_addr(a.addr)}, {a.count});'):
        notes = [x for x in (r.get('target') and '-> ' + r['target'], r.get('ref')) if x]
        io.out(f"{r['va']:>10}  {r.get('bytes', ''):<32} {r.get('asm', r.get('error', ''))}" + ('  ; ' + ' '.join(notes) if notes else '')
               + ('' if '+' in r['where'] else f"   <{r['where']}>"))
def cmd_find(a, io, live):
    """Runs memory.py on free-threaded Python: resident pages only, read in parallel from outside the game."""
    import shutil
    exe = shutil.which('python3.14t') or shutil.which('python3.13t')
    if not exe: raise Fail('free-threaded Python not found (uv python install 3.14t)')
    argv = [exe, '-I', str(HERE / 'memory.py'), 'find', a.kind, a.value, '--max', str(a.max)] + (['--all'] if a.all else [])
    p = subprocess.run(argv, capture_output=True, text=True)
    for line in p.stdout.splitlines(): io.out(line)
    for line in p.stderr.splitlines(): io.err(line)
    if p.returncode: raise Fail(f'memory.py find failed ({p.returncode})', p.returncode)
def cmd_watch(a, io, live):
    io.json(live.call(f'return T.watch({js_addr(a.addr)}, {a.size}, {json.dumps("rw" if a.rw else "w")}, {a.seconds}, {a.max});'))


def cmd_snap(a, io, live):
    meta = live.call(f'const p = A({js_addr(a.addr)}); return {{addr: p.toString(), frame: G.frame(), '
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
    do = '; '.join(a.do)
    code = f"""
let left = {a.max};
const onHit = (r, d) => {{ if (left <= 0) return; left--; const actor = G.mainActor();
    const row = {{frame: G.frame(), {js_fields(a.field)}}}; {do}; emit('probe', row); }};
const info = {'bp' if a.hw else 'probe'}({js_addr(a.addr)}, onHit{', {dry: true}' if a.dry else ''});
log(JSON.stringify(plain(info)));
"""
    if a.dry:
        if a.hw: raise Fail('--dry applies to the inline probe (--hw changes no code)')
        io.json(live.call(f'return probe({js_addr(a.addr)}, () => {{}}, {{dry: true}});'))
        return
    io.err(json.dumps({'hits': stream_rows(live, code, io, a, 'probe')}))


def cmd_trace(a, io, live):
    target = js_addr(a.va)
    caller = f', {{caller: {int(a.caller, 0)}}}' if a.caller else ''
    scope = 'const args = [0, 1, 2, 3, 4, 5].map(i => c.arg(i)), f = i => c.f(i), actor = G.mainActor();'
    code = f"""
let left = {a.max};
hookx({target}, {{
    onEnter(c) {{ if (left <= 0) return; {scope}
        c.data.row = {{frame: G.frame(), caller: where(c.caller), {js_fields(a.enter)}}}; {'; '.join(a.do_enter)}; }},
    onLeave(c) {{ if (!c.data.row || left <= 0) return; left--; {scope} const ret = c.ret, retf = c.retf;
        Object.assign(c.data.row, {{{js_fields(a.leave)}}}); {'; '.join(a.do_leave)}; emit('trace', c.data.row); }},
}}{caller});
"""
    io.err(json.dumps({'calls': stream_rows(live, code, io, a, 'trace')}))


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
        frame.cmd_frame(a, io, live, LOCAL)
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
    if not seen: raise Fail(f'no references to {key}')


def cmd_grep(a, io, live):
    d = static.Decomp(a.module)
    syms = d.symbols()
    for f, line in d.grep(a.regex, a.max): io.out(f'{static.where(f[0], d, syms)}: {line}')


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
                except frida.InvalidOperationError: pass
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


def execute(argv, io, live):
    try:
        a = parser().parse_args(argv)
    except SystemExit as e:
        return int(e.code or 0)
    try:
        a.fn(a, io, live)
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
            request = json.loads(line)
            idle[0] = time.monotonic()
            lock = threading.Lock()
            def write(msg):
                with lock: self.wfile.write((json.dumps(msg) + '\n').encode()); self.wfile.flush()
            if request['argv'] == ['_stop']:
                write({'exit': 0}); threading.Thread(target=server.shutdown).start(); return
            try:
                write({'exit': execute(request['argv'], IO(write), live)})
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


def request(s, argv):
    s.sendall((json.dumps({'argv': argv}) + '\n').encode())
    code = 1
    for line in s.makefile('r', encoding='utf-8'):
        m = json.loads(line)
        if 'o' in m: print(m['o'], flush=True)
        elif 'e' in m: print(m['e'], file=sys.stderr, flush=True)
        elif 'exit' in m: code = m['exit']; break
    s.close()
    return code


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


def parser():
    ap = argparse.ArgumentParser(prog='gowscope', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    def cmd(name, fn, help, *args):
        p = sub.add_parser(name, help=help); p.set_defaults(fn=fn)
        for names, kw in args: p.add_argument(*names, **kw)
    module_arg = (['--module'], {'choices': static.MODULES, 'default': 'gow3', 'help': 'decompilation module'})
    cmd('fn', cmd_fn, 'decompiled C of a function', (['func'], {}), module_arg)
    cmd('xref', cmd_xref, 'functions mentioning a FUN_/DAT_/symbol/VA', (['name'], {}), module_arg)
    cmd('grep', cmd_grep, 'regex over the decompiled code', (['regex'], {}), (['--max'], {'type': int, 'default': 50}), module_arg)
    cmd('sym', cmd_sym, 'list / show / set / remove symbols', (['va'], {'nargs': '?'}), (['name'], {'nargs': '?'}),
        (['note'], {'nargs': '*'}), (['--rm'], {'action': 'store_true'}))
    cmd('state', cmd_state, 'engine snapshot')
    cmd('eval', cmd_eval, 'evaluate JS in the game', (['js'], {}))
    cmd('read', cmd_read, 'annotated memory dump', (['addr'], {}), (['len'], {'nargs': '?', 'default': '0x40'}))
    cmd('disasm', cmd_disasm, 'disassemble live code', (['addr'], {}), (['count'], {'nargs': '?', 'type': int, 'default': 24}))
    cmd('trace', cmd_trace, 'hook a VA, one JSON line per call', (['va'], {}), (['--caller'], {}),
        (['--enter'], {'action': 'append', 'default': [], 'metavar': 'K=JS'}),
        (['--leave'], {'action': 'append', 'default': [], 'metavar': 'K=JS'}),
        (['--do-enter'], {'action': 'append', 'default': [], 'metavar': 'JS'}),
        (['--do-leave'], {'action': 'append', 'default': [], 'metavar': 'JS'}),
        (['--seconds'], {'type': float, 'default': 10}), (['--max'], {'type': int, 'default': 1000}))
    cmd('probe', cmd_probe, 'registers at any instruction (inline stub, or --hw breakpoint)', (['addr'], {}),
        (['--field'], {'action': 'append', 'default': [], 'metavar': 'K=JS'}),
        (['--do'], {'action': 'append', 'default': [], 'metavar': 'JS'}), (['--hw'], {'action': 'store_true'}),
        (['--dry'], {'action': 'store_true', 'help': 'show the stub and the bytes it would write, change nothing'}),
        (['--seconds'], {'type': float, 'default': 10}), (['--max'], {'type': int, 'default': 200}))
    cmd('patch', cmd_patch, "the port's applied patches: list, or switch one off/on live", (['action'], {'choices': ['list', 'on', 'off']}),
        (['key'], {'nargs': '?', 'help': '#INDEX or VA'}), (['--source'], {'choices': ['hooks', 'game', 'extras']}),
        (['--kind'], {'choices': ['detour', 'bytes']}))
    fp = sub.add_parser('frame', help='freeze frames, capture swapchain/RT/texture PNGs, and cross-reference a screen rect')
    fsub = fp.add_subparsers(dest='action', required=True)
    def fcmd(name, help, *args):
        p = fsub.add_parser(name, help=help); p.set_defaults(fn=cmd_frame)
        for names, kw in args: p.add_argument(*names, **kw)
    fcmd('status', 'show freeze state, held submit, frame, and swapchain/game area geometry')
    fcmd('freeze', 'hold the game thread on the next submit', (['--timeout'], {'type': float, 'default': 60.0}))
    fcmd('thaw', 'resume normal frame execution')
    fcmd('step', 'advance N frames and freeze again', (['count'], {'nargs': '?', 'type': int, 'default': 1}),
         (['--timeout'], {'type': float, 'default': 60.0}))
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
    bm = sub.add_parser('boom', help='live bone/stream/race detector and auto-freeze')
    bsub = bm.add_subparsers(dest='action', required=True)
    def bcmd(name, help_, *opts):
        p = bsub.add_parser(name, help=help_)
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
    bcmd('report', 'diagnose the incidents of a user\'s debug report (GOW3-debug-*.zip, any .partN.zip of a set)',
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
    cmd('watch', cmd_watch, 'hardware watchpoint: who writes/touches ADDR', (['addr'], {}),
        (['size'], {'nargs': '?', 'type': int, 'default': 4, 'choices': [1, 2, 4, 8]}), (['--rw'], {'action': 'store_true'}),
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
    return ap


LOCAL_COMMANDS = {'fn', 'xref', 'grep', 'sym', 'diff', 'find', 'run', '-h', '--help'}
LOCAL_ACTIONS = {('boom', 'report')}  # a user's attached report: no game needed


def main():
    argv = sys.argv[1:]
    if argv[:1] == ['_serve']: return serve()
    if argv[:1] == ['daemon']:
        s, info = connect()
        if argv[1:2] == ['stop']: return request(s, ['_stop']) if s else 0
        if s: s.close()
        print(json.dumps({'running': bool(s), **(info or {})})); return 0
    if not argv or argv[0] in LOCAL_COMMANDS or tuple(argv[:2]) in LOCAL_ACTIONS or os.environ.get('GOWSCOPE_DIRECT'):
        live = Live()
        try: return execute(argv, StdIO(), live)
        finally: live.close()
    parser().parse_args(argv)  # usage errors here, not in the daemon's log
    return daemon_client(argv)


if __name__ == '__main__':
    sys.exit(main())
