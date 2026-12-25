"""Game shaders by code hash: where they live (file, WAD record), both port hashes, and the GCN listing."""
import functools, os, struct
from pathlib import Path

import gcn

M64 = (1 << 64) - 1
HEADER = 0xBEEB03FF  # s_mov_b32 vcc_hi, literal: the literal is the code size / 8 - 1


def _sbox():
    s, p, q = [0] * 256, 1, 1
    while True:  # the AES S-box from the GF(2^8) inverse and the affine map
        p ^= (p << 1) ^ (0x1B if p & 0x80 else 0); p &= 0xFF
        q ^= q << 1; q ^= q << 2; q ^= q << 4; q &= 0xFF
        if q & 0x80: q ^= 0x09
        r = lambda x, n: ((x << n) | (x >> (8 - n))) & 0xFF
        s[p] = q ^ r(q, 1) ^ r(q, 2) ^ r(q, 3) ^ r(q, 4) ^ 0x63
        if p == 1: break
    s[0] = 0x63
    return s


SBOX = _sbox()
X2 = [((b << 1) ^ (0x1B if b & 0x80 else 0)) & 0xFF for b in range(256)]


def aesenc(st, key):  # _mm_aesenc_si128: ShiftRows, SubBytes, MixColumns, then xor the round key
    t = [SBOX[st[r + 4 * ((c + r) % 4)]] for c in range(4) for r in range(4)]
    out = bytearray(16)
    for c in range(4):
        a0, a1, a2, a3 = t[4 * c:4 * c + 4]
        out[4 * c:4 * c + 4] = bytes((X2[a0] ^ X2[a1] ^ a1 ^ a2 ^ a3, a0 ^ X2[a1] ^ X2[a2] ^ a2 ^ a3,
                                      a0 ^ a1 ^ X2[a2] ^ X2[a3] ^ a3, X2[a0] ^ a0 ^ a1 ^ a2 ^ X2[a3]))
    return bytes(o ^ k for o, k in zip(out, key))


def mix64(x):
    x ^= x >> 33; x = x * 0xff51afd7ed558ccd & M64
    x ^= x >> 33; x = x * 0xc4ceb9fe1a85ec53 & M64
    return x ^ (x >> 33)


def aes_hash(code):  # src/gpu/piece_hash.cpp Aes<false>
    lane = lambda hi, lo: struct.pack('<QQ', lo, hi)
    s = [lane(0x123456789abcdef0, 0xfedcba9876543210), lane(0x243f6a8885a308d3, 0x13198a2e03707344),
         lane(0xa4093822299f31d0, 0x082efa98ec4e6c89), lane(0x452821e638d01377, 0xbe5466cf34e90c6c)]
    data = code + bytes(-len(code) % 64)
    for i in range(0, len(data), 64):
        s = [aesenc(s[k], data[i + 16 * k:i + 16 * k + 16]) for k in range(4)]
    a = aesenc(aesenc(s[0], s[1]), aesenc(s[2], s[3]))
    lo, hi = struct.unpack('<QQ', a)
    return mix64(lo ^ hi ^ len(code)) | 1


def xxh_hash(code):  # code hashes on non-AES CPUs: plain XXH3_64bits (gcn_translator.h constants)
    import xxhash
    return xxhash.xxh3_64_intdigest(code)


def game_dir():
    g = os.environ.get('GOW3_GAME_DIR')
    if not g: raise RuntimeError('set GOW3_GAME_DIR to the game folder (the one holding EXEC)')
    return Path(g)


@functools.cache
def files(game):  # shader_parser.cpp Files(): the index's file numbers
    wads = [p.relative_to(game) for p in (game / 'EXEC' / 'WAD').rglob('*') if p.is_file() and p.suffix.lower() == '.wad']
    return [Path('eboot.bin')] + sorted(wads, key=lambda p: p.parts)


def index(game):  # wad-hash2-*.index: {kind: {code_hash: (file, start, size, type)}}
    paths = {kind: game / '_rehooked_' / 'shader_cache' / f'wad-hash2-{kind}.index' for kind in ('aes', 'xxh')}
    return _index(tuple((kind, p, p.stat().st_mtime_ns) for kind, p in paths.items() if p.exists()))


@functools.lru_cache(1)
def _index(paths):  # kept until the port rewrites a file
    out = {}
    for kind, path, _ in paths:
        raw = path.read_bytes()
        magic, fmt, _, count = struct.unpack_from('<4I', raw)
        if magic != 0x49573347 or fmt != 1: continue
        progs = out[kind] = {}
        for h, _, start, size, _, f, _, t in struct.iter_unpack('<QQQQQIIB7x', raw[24:24 + count * 56]):
            progs.setdefault(h, (f, start, size, t))
    return out


def record(path, offset):  # the WAD record holding offset: 64-byte header {type, length, name[56]}, payloads 16-aligned
    if path.suffix.lower() != '.wad': return None
    name, pos = None, 0
    with open(path, 'rb') as f:
        while pos <= offset:
            f.seek(pos); h = f.read(64)
            if len(h) < 64: break
            kind, length = struct.unpack_from('<II', h)
            if pos + 64 + (length if kind else 0) > offset: name = h[8:].split(b'\0')[0].decode('latin-1'); break
            pos = (pos + 64 + (length if kind else 0) + 15) & ~15
    return name


def code_at(raw, start=0):
    if struct.unpack_from('<I', raw, start)[0] != HEADER: raise ValueError(f'no shader header ({HEADER:#x}) there')
    return raw[start:start + (struct.unpack_from('<I', raw, start + 4)[0] + 1) * 8]


def describe(code_hash=None, code=None):
    """A shader's facts from its hash (the selected CPU's: AES or xxh) or its code bytes."""
    game = game_dir()
    idx, info = index(game), {}
    if code is None:
        hit = next(((k, idx[k][code_hash]) for k in idx if code_hash in idx[k]), None)
        if not hit: raise ValueError(f'{code_hash:016x} is not in {", ".join(f"wad-hash2-{k}.index" for k in idx) or "any shader index"}')
        f, start, size, _ = hit[1]
        with open(game / files(game)[f], 'rb') as fp: fp.seek(start); code = fp.read(size)
    aes, xxh = aes_hash(code), xxh_hash(code)
    info.update(aes=f'{aes:016x}', xxh=f'{xxh:016x}', size=len(code))
    for kind, h in (('aes', aes), ('xxh', xxh)):
        if h in idx.get(kind, {}):
            f, start, _, t = idx[kind][h]
            path = files(game)[f]
            info.update(file=str(path), start=f'{start:#x}', type={0: 'pixel', 1: 'vertex', 4: 'compute'}.get(t, t),
                        record=record(game / path, start))
            break
    return info, [(pc // 4, txt) for pc, txt in gcn.disasm(code)]
