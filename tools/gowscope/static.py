"""Static side: Ghidra exports indexed by module and function, plus the EBOOT symbol table.

Functions are found by module VA, exact name or a unique name substring. symbols.tsv (VA, name, note) supplies
names for the EBOOT; structs.tsv (struct, offset, field, type, note) names fields relative to an object.
"""
import bisect, json, os, pathlib, re

HERE = pathlib.Path(__file__).resolve().parent
CACHE = HERE.parent / 'local' / 'gowscope'
SYMBOLS = HERE / 'symbols.tsv'
STRUCTS = HERE / 'structs.tsv'
SIZES = {'u8': 1, 'i8': 1, 'u16': 2, 'i16': 2, 'u32': 4, 'i32': 4, 'f32': 4, 'u64': 8, 'i64': 8, 'f64': 8, 'ptr': 8, 'vec3': 12, 'vec4': 16}
MODULES = ('gow3', 'libc', 'libSceFios2')
_HEADER = re.compile(rb'^/\* =+\r?\n \* Function: (\S+)\r?\n \* Entry: ([0-9a-fA-F]+)', re.M)
_SYM_ADDR_RE = re.compile(r'^([A-Za-z_]\w*)(?:\+(0x[0-9a-fA-F]+|\d+))?$')
_JS_GLOBALS = {'G', 'T', 'A', 'delta', 'dataRange', 'NAMES', 'SYMS', 'ENTRIES', 'ENAMES', 'MODFUNCS', 'Process', 'Memory', 'Module', 'ptr', 'va', 'toVa'}


def decomp_path(module='gow3') -> pathlib.Path:
    if module not in MODULES:
        raise ValueError(f'unknown decompilation module {module!r}')
    research = HERE.parents[1] / 'research'
    path = research / f'{module}.c'
    candidates = (path,)
    if module == 'gow3':
        candidates = (os.environ.get('GOW3_DECOMP'), path, research / 'all_decompiled_legacy.c')
    for p in candidates:
        if p and pathlib.Path(p).exists(): return pathlib.Path(p)
    raise FileNotFoundError(f'{path} not found')


def parse_va(key):
    return int(key, 16) if re.fullmatch(r'(?:0x[0-9a-f]+|[0-9a-f]{7,8})', key, re.I) else None


class Decomp:
    def __init__(self, module='gow3'):
        self.module = module
        self.path = decomp_path(module)
        self.text = self.path.read_bytes()
        st = self.path.stat()
        cache = CACHE / f'decomp-index-{module}-{st.st_size:x}-{st.st_mtime_ns:x}.json'
        if cache.exists():
            self.funcs = json.loads(cache.read_text())
        else:
            heads = [(int(m[2], 16), m[1].decode(), m.start()) for m in _HEADER.finditer(self.text)]
            ends = [h[2] for h in heads[1:]] + [len(self.text)]
            self.funcs = sorted([va, name, start, end] for (va, name, start), end in zip(heads, ends))
            CACHE.mkdir(parents=True, exist_ok=True)
            cache.write_text(json.dumps(self.funcs))
        self.entries = [f[0] for f in self.funcs]
        self.by_name = {f[1]: f for f in self.funcs}

    def containing(self, va):
        i = bisect.bisect_right(self.entries, va) - 1
        return self.funcs[i] if i >= 0 else None

    def symbols(self):
        return load_symbols() if self.module == 'gow3' else {}

    def find(self, key):
        """Function for a VA (int or hex string), exact name or unique substring; raises with the candidates."""
        va = key if isinstance(key, int) else parse_va(key)
        if va is not None:
            f = self.containing(va)
            if f: return f
        if key in self.by_name: return self.by_name[key]
        for va, (name, _) in self.symbols().items():
            if name == key: return self.containing(va)
        hits = [f for f in self.funcs if isinstance(key, str) and key.lower() in f[1].lower()]
        if len(hits) == 1: return hits[0]
        raise LookupError(f'{key!r}: ' + (f'{len(hits)} matches: ' + ', '.join(f[1] for f in hits[:20]) if hits else 'no function'))

    def body(self, f): return self.text[f[2]:f[3]].decode('utf-8', 'replace').replace('\r\n', '\n')

    def refs(self, token):
        """Functions whose text mentions token (FUN_/DAT_ name or hex VA), with the matching lines."""
        pat = re.compile(re.escape(token.encode()) + rb'\b', re.I)
        out, starts = {}, [f[2] for f in self.funcs]
        for m in pat.finditer(self.text):
            f = self.funcs[bisect.bisect_right(starts, m.start()) - 1]
            ls, le = self.text.rfind(b'\n', 0, m.start()) + 1, self.text.find(b'\n', m.start())
            out.setdefault(f[0], (f, []))[1].append(self.text[ls:le].decode('utf-8', 'replace').strip())
        return list(out.values())

    def grep(self, regex, limit, ignore_case=False):
        pat, starts, out = re.compile(regex.encode(), re.I if ignore_case else 0), [f[2] for f in self.funcs], []
        for m in pat.finditer(self.text):
            f = self.funcs[bisect.bisect_right(starts, m.start()) - 1]
            ls, le = self.text.rfind(b'\n', 0, m.start()) + 1, self.text.find(b'\n', m.start())
            out.append((f, self.text[ls:le].decode('utf-8', 'replace').strip()))
            if len(out) >= limit: break
        return out


def load_symbols() -> dict[int, tuple[str, str]]:
    syms = {}
    if SYMBOLS.exists():
        for line in SYMBOLS.read_text(encoding='utf-8').splitlines():
            if line.strip() and not line.startswith('#'):
                va, name, *note = line.split('\t')
                syms[int(va, 16)] = (name, note[0] if note else '')
    return syms


def save_symbols(syms):
    lines = ['# EBOOT VA\tname\tnote (gowscope sym add/rm; used by every gowscope output)']
    lines += [f'{va:08x}\t{name}\t{note}' for va, (name, note) in sorted(syms.items())]
    SYMBOLS.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def type_size(t): return 8 if t.endswith('*') else SIZES.get(t)  # None for an embedded struct


def load_structs() -> dict[str, dict]:
    """{struct: {'base': (JS, note) | None, 'fields': {offset: (field, type, note)}}}; a `base` row holds the JS that finds
    the usual instance."""
    structs = {}
    if STRUCTS.exists():
        for line in STRUCTS.read_text(encoding='utf-8').splitlines():
            if line.strip() and not line.startswith('#'):
                name, off, field, typ, note = (line.split('\t') + [''] * 4)[:5]
                s = structs.setdefault(name, {'base': None, 'fields': {}})
                if off == 'base': s['base'] = (field, note)
                else: s['fields'][int(off, 16)] = (field, typ, note)
    return structs


def save_structs(structs):
    lines = ['# struct\toffset\tfield\ttype\tnote (gowscope struct add/rm; Struct.field works wherever an address does)']
    for name, s in sorted(structs.items()):
        if s['base']: lines.append(f'{name}\tbase\t{s["base"][0]}\t\t{s["base"][1]}')
        lines += [f'{name}\t{off:#x}\t{f}\t{t}\t{note}' for off, (f, t, note) in sorted(s['fields'].items())]
    STRUCTS.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def where(va, decomp=None, syms=None):
    """'name+0xoff' for a VA: the symbol table first, then the decompiled function containing it."""
    syms = load_symbols() if syms is None else syms
    if va in syms: return syms[va][0]
    f = decomp.containing(va) if decomp else None
    if not f: return f'{va:#x}'
    name = syms.get(f[0], (f[1],))[0]
    return name if va == f[0] else f'{name}+{va - f[0]:#x}'


def resolve_symbol_va(text, decomp=None):
    """Resolves a VA, symbol name, function name, or SYMBOL+OFF to an int VA; returns None for JS expressions."""
    s = text.strip()
    try: return int(s, 0)
    except ValueError: pass
    if (va := parse_va(s)) is not None: return va
    m = _SYM_ADDR_RE.match(s)
    if not m or m.group(1) in _JS_GLOBALS:
        return None
    name, off = m.group(1), int(m.group(2), 0) if m.group(2) else 0
    syms = load_symbols()
    for va, (sym_name, _) in syms.items():
        if sym_name == name: return va + off
    ci_syms = [va for va, (sym_name, _) in syms.items() if sym_name.lower() == name.lower()]
    if len(ci_syms) == 1: return ci_syms[0] + off
    if decomp is None:
        try: decomp = Decomp()
        except FileNotFoundError: decomp = None
    if decomp is not None:
        if name in decomp.by_name: return decomp.by_name[name][0] + off
        sym_hits = [(va, sym_name) for va, (sym_name, _) in syms.items() if name.lower() in sym_name.lower()]
        if len(sym_hits) == 1: return sym_hits[0][0] + off
        fn_hits = [f for f in decomp.funcs if name.lower() in f[1].lower()]
        if len(fn_hits) == 1: return fn_hits[0][0] + off
        candidates = [n for _, n in sym_hits] + [f[1] for f in fn_hits]
        if candidates:
            raise LookupError(f'{name!r}: {len(candidates)} matches: ' + ', '.join(candidates[:20]))
    raise LookupError(f'unknown symbol {name!r}')
