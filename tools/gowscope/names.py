"""Name hash -> name table of a WAD (the sorted {u32 hash, u32 string offset} index next to its string pool)."""
import json, os, pathlib, struct

ANCHOR, ANCHOR_NAME = 0x70B62A71, b'MOV_CraneHangEnter'  # a known pair locates the index and the pool base
CACHE = pathlib.Path(__file__).resolve().parents[1] / 'local' / 'gowscope'


def build(wad: pathlib.Path) -> dict[int, str]:
    d = wad.read_bytes()
    pool = d.find(ANCHOR_NAME + b'\0')
    if pool < 0: raise ValueError(f'{wad}: {ANCHOR_NAME.decode()} not found')
    entry = lambda o: struct.unpack_from('<II', d, o)
    key, at = struct.pack('<I', ANCHOR), -1
    while (at := d.find(key, at + 1)) >= 0:  # the index entry is the occurrence between sorted hashes
        if at % 4 == 0 and 8 <= at <= len(d) - 16 and entry(at - 8)[0] < ANCHOR < entry(at + 8)[0] and entry(at)[1] <= pool:
            break
    if at < 0: raise ValueError(f'{wad}: name index not found')
    base = pool - entry(at)[1]
    # An entry belongs to the index while the hashes rise and its offset lands right after a string terminator.
    ok = lambda o: 0 <= o <= len(d) - 8 and 0 < base + entry(o)[1] < len(d) and d[base + entry(o)[1] - 1] == 0
    start = end = at
    while ok(start - 8) and entry(start - 8)[0] < entry(start)[0]: start -= 8
    while ok(end + 8) and entry(end + 8)[0] > entry(end)[0]: end += 8
    names = {}
    for o in range(start, end + 8, 8):
        h, s = entry(o)[0], base + entry(o)[1]
        names[h] = d[s:d.index(b'\0', s)].decode('latin-1')
    return names


def load(wad: pathlib.Path | None = None) -> dict[int, str]:
    """Names of R_HERO00.WAD in GOW3_GAME_DIR (the game folder, the one holding EXEC); empty without it."""
    if wad is None:
        game = os.environ.get('GOW3_GAME_DIR')
        if not game: return {}
        wad = pathlib.Path(game) / 'EXEC' / 'WAD' / 'PS4_LE' / 'R_HERO00.WAD'
    if not wad.exists(): return {}
    st = wad.stat()
    cache = CACHE / f'names-{wad.stem}-{st.st_size:x}-{int(st.st_mtime):x}.json'
    if cache.exists(): return {int(k): v for k, v in json.loads(cache.read_text()).items()}
    names = build(wad)
    CACHE.mkdir(parents=True, exist_ok=True)
    cache.write_text(json.dumps(names))
    return names
