'use strict';
// gowscope agent library, prepended to every script. Addresses are EBOOT (Ghidra) VAs; the guest code is x64 with the
// SysV ABI, so arguments come from rdi, rsi, rdx, rcx, r8, r9 (sysv()) and never from Frida's Windows `args`.

const DATA_SIZE = 0x1788000, DATA_VA = 0x13c0000;
const dataRange = Process.enumerateRanges({ protection: 'rw-', coalesce: false }).find(r => r.size === DATA_SIZE);
if (!dataRange) throw new Error('EBOOT .data region (0x1788000 B) not found: is the game past the boot?');
const delta = dataRange.base.sub(DATA_VA);
const va = x => delta.add(x);                          // EBOOT VA -> live pointer
const toVa = p => p.sub(delta).toUInt32();             // live pointer -> EBOOT VA (return addresses, pointers into code)
const hex = x => '0x' + (typeof x === 'number' ? x.toString(16) : x.toString(16));
const inRange = (p, base, len) => { const a = ptr(p), b = ptr(base); return a.compare(b) >= 0 && a.sub(b).compare(ptr(len)) < 0; };  // base <= p < base+len

let NAMES = {};

const nameOf = hash => NAMES[hash >>> 0] ?? hex(hash >>> 0);

const G = {
    frame: () => va(0x02a780a4).readU32(),             // frame counter
    dt: () => va(0x013cdca0).readFloat(),              // frame delta (s)
    mainActor() {                                      // 0144C098 -> +0x18 (Kratos)
        const table = va(0x0144c098).readPointer();
        return table.isNull() ? ptr(0) : table.add(0x18).readPointer();
    },
    position: actor => [0, 4, 8].map(o => actor.add(0xa0 + o).readFloat()),
    move(actor) {                                      // active move record (+0x3F08), name hash at +0xC
        const record = actor.add(0x3f08).readPointer();
        return record.isNull() ? 0 : record.add(0xc).readU32();
    },
    moveFrames: actor => actor.add(0x50f8).readU32(), // frames since the move started
    buttons(actor) {                                   // PS3-style digital mask the scripts test (X = 0x40)
        if (!(actor.add(0x1c7).readU8() & 0x10)) return 0;
        const ctrl = actor.add(0x238).readPointer();
        if (ctrl.isNull()) return 0;
        const input = ctrl.add(0x10).readPointer().add(8).readPointer();
        return input.isNull() ? 0 : input.add(0x94).readU32();
    },
    snapshot() {
        const actor = G.mainActor(), s = { pid: Process.id, frame: G.frame(), dt: G.dt(), delta: delta, actor };
        if (!actor.isNull())
            Object.assign(s, { position: G.position(actor), move: nameOf(G.move(actor)), move_frames: G.moveFrames(actor),
                               buttons: hex(G.buttons(actor)) });
        return s;
    },
    brief(actor = G.mainActor()) {
        const ok = !actor.isNull();
        return {
            dt: G.dt(),
            position: ok ? G.position(actor) : null,
            move: ok ? nameOf(G.move(actor)) : null,
            move_frames: ok ? G.moveFrames(actor) : null,
            buttons: ok ? hex(G.buttons(actor)) : '0x0',
        };
    },
};
// JSON-safe copy: pointers become hex strings, Uint8Arrays/ArrayBuffers hex bytes.
const plain = v => v instanceof NativePointer ? v.toString() : v instanceof Error ? String(v.stack || v)
    : v instanceof ArrayBuffer ? plain(new Uint8Array(v))
    : v instanceof Uint8Array ? Array.from(v, b => b.toString(16).padStart(2, '0')).join(' ')
    : Array.isArray(v) ? v.map(plain)
    : v && typeof v === 'object' ? Object.fromEntries(Object.entries(v).map(([k, x]) => [k, plain(x)])) : v;

const sysv = c => [c.rdi, c.rsi, c.rdx, c.rcx, c.r8, c.r9];

// Symbols (symbols.tsv first, then the decompiled function containing the VA) and WAD names, set by the host line after this library.
let SYMS = {}, ENTRIES = [], ENAMES = [];

const inVa = v => v >= 0x01000000 && v < 0x02b48000;
const A = x => x instanceof NativePointer ? x : typeof x === 'number' && inVa(x) ? va(x) : ptr(x);  // address rule
const vaOf = p => { const v = p.sub(delta); return v.compare(ptr(0x01000000)) >= 0 && v.compare(ptr(0x02b48000)) < 0 ? v.toUInt32() : null; };
function entryIndex(v) {  // the decompiled function whose entry is the last one at or before VA v, or -1
    let lo = 0, hi = ENTRIES.length - 1, i = -1;
    while (lo <= hi) { const m = (lo + hi) >> 1; if (ENTRIES[m] <= v) { i = m; lo = m + 1; } else hi = m - 1; }
    return i;
}
// The other guest modules the linker loaded (gow3_modules: name[64], base, size), named with their own decompilation
// (MODFUNCS[name] = [entries, names], Ghidra base 0x01000000): libc!memcpy+0x1b.
let MODFUNCS = {}, GUEST = null;
function guestModules() {
    if (GUEST) return GUEST;
    const f = Process.getModuleByName('gow3.exe').findExportByName('gow3_modules');
    if (!f) return (GUEST = []);
    const n = Memory.alloc(8), t = new NativeFunction(f, 'pointer', ['pointer'])(n);
    GUEST = [];
    for (let i = 1, c = n.readU64().toNumber(); i < c; i++) {  // 0 is the EBOOT
        const r = t.add(80 * i), base = r.add(64).readPointer();
        GUEST.push({ name: r.readCString(), base, end: base.add(r.add(72).readU64()) });
    }
    return GUEST;
}
function guestWhere(p) {
    const m = guestModules().find(m => p.compare(m.base) >= 0 && p.compare(m.end) < 0);
    if (!m) return null;
    const off = p.sub(m.base).toUInt32(), t = MODFUNCS[m.name];
    if (t) {
        const v = 0x01000000 + off;
        let lo = 0, hi = t[0].length - 1, i = -1;
        while (lo <= hi) { const k = (lo + hi) >> 1; if (t[0][k] <= v) { i = k; lo = k + 1; } else hi = k - 1; }
        if (i >= 0 && v - t[0][i] <= 0x10000) return v === t[0][i] ? `${m.name}!${t[1][i]}` : `${m.name}!${t[1][i]}+0x${(v - t[0][i]).toString(16)}`;
    }
    return `${m.name}+0x${off.toString(16)}`;
}
function where(v) {
    if (v instanceof NativePointer) { const x = vaOf(v); if (x === null) return guestWhere(v) ?? v.toString(); v = x; }
    if (SYMS[v]) return SYMS[v];
    const i = entryIndex(v);
    if (i < 0 || !inVa(v) || v - ENTRIES[i] > 0x10000) return hex(v);  // constants and data are not inside a function
    const e = ENTRIES[i], n = SYMS[e] ?? ENAMES[i];
    return v === e ? n : `${n}+0x${(v - e).toString(16)}`;
}
function describe(p) {  // what a qword points to
    if (p.isNull() || p.compare(ptr(0x10000)) < 0) return '';
    const v = vaOf(p);
    if (v !== null) return (v < 0x013c0000 ? 'code ' : 'data ') + where(v);
    const g = guestWhere(p);
    if (g) return 'module ' + g;
    const m = Process.findModuleByAddress(p);
    if (m) return `${m.name === 'gow3.exe' ? 'port ' : ''}${m.name}+0x${p.sub(m.base).toString(16)}`;
    const r = Process.findRangeByAddress(p);
    return r ? `-> ${r.protection}` : '';
}
const T = {  // reclass-style tools, used by the CLI
    input: SDL,
    read(addr, len) {
        const p = A(addr), b = new Uint8Array(p.readByteArray(len)), dv = new DataView(b.buffer), rows = [];
        for (let o = 0; o < len; o += 8) {
            const n = Math.min(8, len - o), row = { off: hex(o), addr: p.add(o).toString(),
                hex: Array.from(b.subarray(o, o + n), x => x.toString(16).padStart(2, '0')).join(' ') };
            if (n >= 4) { row.u32 = [dv.getUint32(o, true)]; row.f32 = [+dv.getFloat32(o, true).toPrecision(7)]; }
            if (n === 8) {
                row.u32.push(dv.getUint32(o + 4, true)); row.f32.push(+dv.getFloat32(o + 4, true).toPrecision(7));
                const q = p.add(o).readPointer(); row.ptr = q.toString(); const d = describe(q); if (d) row.note = d;
            }
            rows.push(row);
        }
        return rows;
    },
    disasm(addr, count) {
        let p = A(addr); const out = [];
        let misalignedFrom = null, misalignedOff = 0;
        const startVa = vaOf(p);
        if (startVa !== null) {
            const idx = entryIndex(startVa);
            if (idx >= 0 && startVa > ENTRIES[idx] && startVa - ENTRIES[idx] <= 0x10000) {
                try {
                    let q = va(ENTRIES[idx]);
                    while (q.compare(p) < 0) {
                        const ins = Instruction.parse(q);
                        if (ins.next.compare(p) > 0) {
                            misalignedFrom = hex(startVa);
                            misalignedOff = p.sub(q).toUInt32();
                            p = q;
                            break;
                        }
                        q = ins.next;
                    }
                } catch (e) { }
            }
        }
        for (let i = 0; i < count; i++) {
            const v = vaOf(p), vaStr = v !== null ? hex(v) : p.toString(), w = where(p);
            let ins;
            try { ins = Instruction.parse(p); } catch (e) { out.push({ va: vaStr, where: w, error: String(e) }); break; }
            const row = { va: vaStr, where: w,
                bytes: Array.from(new Uint8Array(p.readByteArray(ins.size)), x => x.toString(16).padStart(2, '0')).join(' '),
                asm: ins.toString() };
            if (i === 0 && misalignedFrom)
                row.note = `requested ${misalignedFrom} is mid-instruction (+${misalignedOff} B)`;
            const imm = ins.operands?.find(o => o.type === 'imm');
            if (/^(call|j)/.test(ins.mnemonic) && imm) row.target = where(ptr(imm.value));
            const rip = ins.operands?.find(o => o.type === 'mem' && o.value.base === 'rip');
            if (rip) {
                const q = ins.next.add(rip.value.disp), d = describe(q);
                let value = '';
                if (ins.mnemonic !== 'lea') try { value = ` = ${q.readU32()} / ${+q.readFloat().toPrecision(7)}f`; } catch (e) { }
                row.ref = (d || q.toString()) + value;
            }
            out.push(row);
            p = ins.next;
        }
        return out;
    },
    fields(addr, list) {  // [[off, type]] from structs.tsv -> values; pointers come with what they point to
        const p = A(addr), read = { u8: 'readU8', i8: 'readS8', u16: 'readU16', i16: 'readS16', u32: 'readU32', i32: 'readS32',
            u64: 'readU64', i64: 'readS64', f32: 'readFloat', f64: 'readDouble' };
        if (p.isNull()) throw new Error('struct base is null');
        return list.map(([o, t]) => { try {
            const q = p.add(o);
            if (t === 'vec3' || t === 'vec4') return [0, 4, 8, 12].slice(0, t === 'vec3' ? 3 : 4).map(i => +q.add(i).readFloat().toPrecision(7));
            if (t === 'ptr' || t.endsWith('*')) { const v = q.readPointer(), d = describe(v); return d ? `${v} ${d}` : v.toString(); }
            if (!read[t]) return `@${q}`;  // embedded struct: inspect Struct.field
            const v = q[read[t]]();
            return t[0] === 'f' ? +v.toPrecision(7) : typeof v === 'number' ? v : v.toString();
        } catch (e) { return `?? ${e.message}`; } });
    },
    watch(addr, size, cond, seconds, max) { return watch(addr, size, cond, seconds, max); },
    // step: when the game is frozen, release that many frames once the traps are armed (it freezes again after them),
    // so writers are seen without thawing.
    watchMany(addrs, size = 4, seconds = 0.5, max = 2000, step = 0) {
        const d = dbg(), out = {};
        for (const a of addrs) out[String(a)] = { addr: A(a).toString(), total: 0, lost: 0, writers: new Map() };
        for (let off = 0; off < addrs.length; off += 4) {
            const batch = addrs.slice(off, off + 4);
            let from = d.head.readU64().toNumber(), total = 0, lost = 0;
            for (let s = 0; s < batch.length; s++) setTrap(s, 'w', A(batch[s]), size);
            if (step > 0 && readFrameInfo().held) {
                const f = frameApi();
                f.req.writeU32(FOP.STEP); f.req.add(4).writeU32(step | 0); f.req.add(8).writeU32(60000);
                f.request();
            }
            const until = Date.now() + seconds * 1000;
            try {
                while (Date.now() < until && total < max) {
                    Thread.sleep(0.02);
                    const r = drain(from); from = r.next; lost += r.lost;
                    for (const rec of r.records) {
                        const slot = rec.add(8).readU32();
                        if (slot >= batch.length) continue;
                        const keyAddr = String(batch[slot]), entry = out[keyAddr], p = A(batch[slot]);
                        const s = snapshot(rec), h = writerOf(entry.writers, rec, s.rip);
                        h.count++; entry.total++; total++;
                        if (h.values.length < 8) h.values.push({ frame: s.frame, thread: s.thread, u32: p.readU32(), f32: +p.readFloat().toPrecision(7) });
                    }
                }
            } finally {
                for (let s = 0; s < batch.length; s++) setTrap(s, 'off');
            }
            for (const a of batch) out[String(a)].lost += lost;
        }
        return Object.fromEntries(Object.entries(out).map(([k, v]) => [k, {
            addr: v.addr, total: v.total, lost: v.lost, writers: [...v.writers.values()].sort((a, b) => b.count - a.count)
        }]));
    },
    readBytes(addr, len) {
        try { return A(addr).readByteArray(len); } catch (e) { return null; }
    },
    frameStatus: () => readFrameInfo(),
    frameFreeze(timeoutMs = 0) {  // 0: until thawed
        const f = frameApi(), r = f.req;
        r.writeU32(FOP.FREEZE);
        r.add(8).writeU32(timeoutMs >>> 0);
        f.request();
        const until = Date.now() + 5000;
        while (Date.now() < until) {
            const s = readFrameInfo();
            if (s.held) return s;
            Thread.sleep(0.01);
        }
        const s = readFrameInfo();
        throw new Error(`frameFreeze: game did not submit a frame within 5s (pid=${s.pid}, held=${s.held}, frame=${s.frame}, submit=${s.held_submit})`);
    },
    frameThaw() {
        const f = frameApi();
        f.req.writeU32(FOP.THAW);
        f.request();
        const until = Date.now() + 2000;
        while (Date.now() < until) {
            const s = readFrameInfo();
            if (!s.held) return s;
            Thread.sleep(0.01);
        }
        return readFrameInfo();
    },
    // dtMs: each released frame's step (0: the last running one; the game caps it at 66.7 ms).
    frameStep(count = 1, timeoutMs = 0, dtMs = 0) {
        const f = frameApi(), r = f.req, prev = readFrameInfo().held_submit;
        r.writeU32(FOP.STEP);
        r.add(4).writeU32(Math.max(1, count | 0));
        r.add(8).writeU32(timeoutMs >>> 0);
        r.add(12).writeU32(Math.max(0, Math.round(dtMs * 1000)) >>> 0);
        f.request();
        const until = Date.now() + 5000;
        while (Date.now() < until) {
            const s = readFrameInfo();
            if (s.held && s.held_submit >= prev + count) return s;
            Thread.sleep(0.01);
        }
        const s = readFrameInfo();
        throw new Error(`frameStep: game did not advance and re-freeze within 5s (pid=${s.pid}, held=${s.held}, submit=${s.held_submit}, want>=${prev + count}, frame=${s.frame})`);
    },
    frameCapture(opts = {}) {
        const f = frameApi(), r = f.req;
        const dir = String(opts.out_dir || '');
        if (!dir) throw new Error('frameCapture: out_dir is required');
        r.writeU32(((opts.flags || 0) | FOP.CAP) >>> 0);
        r.add(4).writeU32((opts.step_count || 0) >>> 0);
        r.add(8).writeU32((opts.freeze_timeout_ms || 60000) >>> 0);
        r.add(12).writeU32(0);
        const stop = opts.stop === undefined || opts.stop === null ? uint64('0xffffffffffffffff') : uint64(String(opts.stop));
        r.add(16).writeU64(stop);
        const rect = opts.probe_rect || [0, 0, 0, 0];
        for (let k = 0; k < 4; k++) r.add(24 + 4 * k).writeFloat(Number(rect[k]) || 0);
        r.add(40).writeU64(uint64(String(opts.target_filter || 0)));
        r.add(48).writeUtf8String(dir);
        const wantSeq = f.request().toNumber();
        if (!wantSeq) {
            const s = readFrameInfo();
            throw new Error(s.error || 'frameCapture request rejected');
        }
        const until = Date.now() + (opts.wait_ms || 15000);
        while (Date.now() < until) {
            const s = readFrameInfo();
            if (s.seq >= wantSeq && !s.busy && !s.screen_busy) {
                if (s.last_error) throw new Error(s.error || 'frameCapture error ' + s.last_error);
                return s;
            }
            Thread.sleep(0.01);
        }
        const s = readFrameInfo();
        const stage = s.seq < wantSeq ? `waiting for frame submit (seq ${s.seq} < ${wantSeq})`
            : s.busy && s.screen_busy ? 'waiting for GPU capture and swapchain PNG write'
            : s.busy ? `waiting for GPU capture to finish (draws=${s.draws})`
            : s.screen_busy ? 'waiting for swapchain PNG write to finish'
            : 'waiting for capture state to clear';
        const errNote = s.last_error ? `; last_error=${s.last_error} (${s.error})` : '';
        throw new Error(`frameCapture: timed out during ${stage} (pid=${s.pid}, held=${s.held}, frame=${s.frame}, busy=${s.busy}, screen_busy=${s.screen_busy}${errNote})`);
    },
    boomStatus: () => boomStatus(),
    boomConfig: (opts = {}) => boomConfig(opts),
    boomRead: (sinceSeq = 0, maxCount = 64) => boomRead(sinceSeq, maxCount),
    boomFindAlloc: addr => boomFindAlloc(addr),
    boomWait: (sinceSeq = 0, timeoutMs = 1500, maxCount = 64) => boomWait(sinceSeq, timeoutMs, maxCount),
};

const FOP = {
    WANT_DRAWS: 1 << 0, WANT_TARGETS: 1 << 1, WANT_TEXTURES: 1 << 2,
    WANT_SPIRV: 1 << 3, WANT_SCREEN: 1 << 4, WANT_PROBE: 1 << 5,
    CAP: 1 << 8, FREEZE: 1 << 9, THAW: 1 << 10, STEP: 1 << 11,
};
let FRM = null;
// The port installs its live support only in debug runs (gow3_debug returns null otherwise).
function requireDebugRun() {
    const f = Process.getModuleByName('gow3.exe').findExportByName('gow3_debug');
    if (f && new NativeFunction(f, 'pointer', [])().isNull())
        throw new Error('the game runs without debug: start it with gow3_debug.cmd (or gow3.exe --debug) for live frame, traps, probes and boom');
}
function frameApi() {
    if (FRM) return FRM;
    requireDebugRun();
    const m = Process.getModuleByName('gow3.exe');
    const f = m.findExportByName('gow3_frame'), reqFn = m.findExportByName('gow3_frame_request');
    if (!f || !reqFn) throw new Error('this gow3.exe has no live frame support (needs a build with src/debug/live_frame.cpp)');
    const i = new NativeFunction(f, 'pointer', [])();
    return (FRM = {
        info: i,
        version: i.readU32(),
        reqSize: i.add(4).readU32(),
        req: i.add(8).readPointer(),
        err: i.add(16).readPointer(),
        request: new NativeFunction(reqFn, 'uint64', []),
    });
}
function readFrameInfo() {
    const f = frameApi(), i = f.info, state = i.add(40).readU32(), err = i.add(44).readU32();
    return {
        pid: Process.id,
        held: !!(state & 1),
        busy: !!(state & 2),
        screen_busy: !!(state & 4),
        seq: i.add(24).readU64().toNumber(),
        held_submit: i.add(32).readU64().toNumber(),
        frame: G.frame(),
        last_error: err,
        error: err ? f.err.readUtf8String() : '',
        draws: i.add(48).readU32(),
        targets: i.add(52).readU32(),
        textures: i.add(56).readU32(),
        format: i.add(60).readU32(),
        screen: [i.add(64).readU32(), i.add(68).readU32()],
        area: [i.add(72).readS32(), i.add(76).readS32(), i.add(80).readU32(), i.add(84).readU32()],
    };
}

// Live vertex-explosion & race detector bindings (gow3_boom / gow3_boom_config, src/debug/live_boom.cpp).
const BOOM_FLAGS = { enabled: 1 << 0, bones: 1 << 1, stream: 1 << 2, race: 1 << 3, allocs: 1 << 4, freeze: 1 << 5 };
const BOOM_OP = { apply: 1 << 0, clear: 1 << 1, resetIgnores: 1 << 2 };
const BOOM_REASONS = [
    [1 << 0, 'bad-bone'],
    [1 << 1, 'velocity-split'],
    [1 << 2, 'bone-jump'],
    [1 << 3, 'bad-vertex'],
    [1 << 4, 'guard-fault'],
    [1 << 5, 'post-write'],
    [1 << 6, 'flip-before-copy'],
    [1 << 7, 'stale-read'],
];
const boomMaskNames = (m, tbl) => tbl.filter(([b]) => (m & b) !== 0).map(([, n]) => n);
const u64Hex = u => '0x' + u.toString(16);
let BOOM = null;
function boomApi() {
    if (BOOM) return BOOM;
    requireDebugRun();
    const m = Process.getModuleByName('gow3.exe');
    const f = m.findExportByName('gow3_boom'), cf = m.findExportByName('gow3_boom_config');
    if (!f || !cf) throw new Error('this gow3.exe has no live boom support (needs a build with src/debug/live_boom.cpp)');
    const i = new NativeFunction(f, 'pointer', [])();
    return (BOOM = {
        info: i,
        cfg: i.readPointer(),
        ring: i.add(8).readPointer(),
        version: i.add(16).readU32(),
        ringCap: i.add(20).readU32(),
        incidentSize: i.add(24).readU32(),
        configSize: i.add(28).readU32(),
        config: new NativeFunction(cf, 'uint64', ['uint32']),
    });
}
// The most recent allocation (0x1aabe0 arena allocator, recorded while the boom tracks allocations) containing `addr`:
// {base, size, end, caller}, or null. Info v2: allocs at +88, alloc_cap at +96; AllocRec is 40 bytes
// {seq u64, addr u64, desc u64, size u32, caller_va u32, thread u32, pad}.
function boomFindAlloc(addr) {
    const b = boomApi();
    if (b.version < 2) return null;
    const ring = b.info.add(88).readPointer(), cap = b.info.add(96).readU64().toNumber();
    if (ring.isNull() || !cap) return null;
    const a = uint64(A(addr).toString()), bytes = new DataView(ring.readByteArray(cap * 40));
    let best = null, bestSeq = -1;
    for (let k = 0; k < cap; k++) {
        const o = k * 40, seq = bytes.getUint32(o, true) + bytes.getUint32(o + 4, true) * 4294967296;
        if (!seq || seq <= bestSeq) continue;
        const lo = uint64(bytes.getUint32(o + 8, true)).add(uint64(bytes.getUint32(o + 12, true)).shl(32)), size = bytes.getUint32(o + 24, true);
        if (a.compare(lo) >= 0 && a.compare(lo.add(size)) < 0) {
            bestSeq = seq;
            const caller = bytes.getUint32(o + 28, true);
            best = { base: u64Hex(lo), size, end: u64Hex(lo.add(size)), caller: hex(caller), where: where(caller) };
        }
    }
    return best;
}
function boomStatus() {
    const b = boomApi(), i = b.info, c = b.cfg;
    const flags = c.readU32(), trig = c.add(4).readU32(), ignR = c.add(56).readU32();
    const nv = Math.min(4, c.add(60).readU32()), nc = Math.min(4, c.add(112).readU32());
    const ignoreVs = [], ignoreCallers = [];
    for (let k = 0; k < nv; k++) ignoreVs.push(u64Hex(c.add(64 + 8 * k).readU64()));
    for (let k = 0; k < nc; k++) ignoreCallers.push(hex(c.add(96 + 4 * k).readU32()));
    let frame = null;
    try { frame = readFrameInfo(); } catch (_) {}
    return {
        pid: Process.id,
        version: b.version,
        ringCap: b.ringCap,
        incidentSize: b.incidentSize,
        configSize: b.configSize,
        seq: i.add(32).readU64().toNumber(),
        totalDetected: i.add(40).readU64().toNumber(),
        auditsRun: i.add(48).readU64().toNumber(),
        allocsRecorded: i.add(56).readU64().toNumber(),
        guardFaults: i.add(64).readU64().toNumber(),
        armedGuards: i.add(72).readU32(),
        ebootBase: u64Hex(i.add(80).readU64()),
        cfg: {
            flags,
            names: Object.entries(BOOM_FLAGS).filter(([, m]) => (flags & m) !== 0).map(([k]) => k),
            triggerMask: trig,
            triggers: boomMaskNames(trig, BOOM_REASONS),
            gpuDelayUs: c.add(8).readU32(),
            freezeTimeoutMs: c.add(12).readU32(),
            boneLenMin2: +c.add(16).readFloat().toPrecision(6),
            boneLenMax2: +c.add(20).readFloat().toPrecision(6),
            bonePosLimit: +c.add(24).readFloat().toPrecision(6),
            jumpThreshold: +c.add(28).readFloat().toPrecision(6),
            rootMatchDist: +c.add(32).readFloat().toPrecision(6),
            velocitySplitDist: +c.add(36).readFloat().toPrecision(6),
            vertexAbsLimit: +c.add(40).readFloat().toPrecision(6),
            maxDrawsAudit: c.add(44).readU32(),
            focusVs: u64Hex(c.add(48).readU64()),
            ignoreReasons: ignR,
            ignores: boomMaskNames(ignR, BOOM_REASONS),
            ignoreVs,
            ignoreCallers,
        },
        frame,
    };
}
function boomConfig(opts = {}) {
    const b = boomApi(), c = b.cfg;
    if (opts.resetIgnores) b.config(BOOM_OP.resetIgnores);
    if (opts.flags !== undefined) c.writeU32(opts.flags >>> 0);
    if (opts.triggerMask !== undefined) c.add(4).writeU32(opts.triggerMask >>> 0);
    if (opts.gpuDelayUs !== undefined) c.add(8).writeU32(opts.gpuDelayUs >>> 0);
    if (opts.freezeTimeoutMs !== undefined) c.add(12).writeU32(opts.freezeTimeoutMs >>> 0);
    if (opts.boneLenMin2 !== undefined) c.add(16).writeFloat(Number(opts.boneLenMin2));
    if (opts.boneLenMax2 !== undefined) c.add(20).writeFloat(Number(opts.boneLenMax2));
    if (opts.bonePosLimit !== undefined) c.add(24).writeFloat(Number(opts.bonePosLimit));
    if (opts.jumpThreshold !== undefined) c.add(28).writeFloat(Number(opts.jumpThreshold));
    if (opts.rootMatchDist !== undefined) c.add(32).writeFloat(Number(opts.rootMatchDist));
    if (opts.velocitySplitDist !== undefined) c.add(36).writeFloat(Number(opts.velocitySplitDist));
    if (opts.vertexAbsLimit !== undefined) c.add(40).writeFloat(Number(opts.vertexAbsLimit));
    if (opts.maxDrawsAudit !== undefined) c.add(44).writeU32(opts.maxDrawsAudit >>> 0);
    if (opts.focusVs !== undefined) c.add(48).writeU64(uint64(String(opts.focusVs)));
    if (opts.ignoreReasons !== undefined) c.add(56).writeU32(opts.ignoreReasons >>> 0);
    if (opts.addIgnoreReasons !== undefined) c.add(56).writeU32((c.add(56).readU32() | opts.addIgnoreReasons) >>> 0);
    if (opts.addIgnoreVs !== undefined) {
        const n = Math.min(4, c.add(60).readU32());
        if (n < 4) {
            c.add(64 + 8 * n).writeU64(uint64(String(opts.addIgnoreVs)));
            c.add(60).writeU32(n + 1);
        }
    }
    if (opts.addIgnoreCaller !== undefined) {
        const n = Math.min(4, c.add(112).readU32());
        if (n < 4) {
            c.add(96 + 4 * n).writeU32(opts.addIgnoreCaller >>> 0);
            c.add(112).writeU32(n + 1);
        }
    }
    const opFlags = opts.opFlags !== undefined ? (opts.opFlags >>> 0) : (BOOM_OP.apply | (opts.clearRing ? BOOM_OP.clear : 0));
    if (opFlags) b.config(opFlags);
    return boomStatus();
}
function decodeIncident(p) {
    const rm = p.add(24).readU32(), reasons = boomMaskNames(rm, BOOM_REASONS);
    const di = p.add(28).readU32(), vsRaw = p.add(32).readU64(), ripRaw = p.add(56).readU64();
    const ac = p.add(88).readU32(), sc = Math.min(8, p.add(104).readU32());
    const rip = ripRaw.compare(uint64('0x01000000')) >= 0 && ripRaw.compare(uint64('0x02b48000')) < 0
        ? { va: hex(ripRaw.toNumber()), where: where(ripRaw.toNumber()) }
        : ripRaw.equals(0) ? null : { raw: u64Hex(ripRaw), where: describe(ptr(u64Hex(ripRaw))) };
    // live_boom.cpp PutDiff (post-write, stale-read of the previous half): elem_idx flags | protection << 8 |
    // readers << 16 with kDiag (128) set, runs in stack_va. guard-fault with kDiag: aux1 = audited draws reading the block.
    const e = p.add(68).readU32(), diag = (e & 128) !== 0;
    const postWrite = diag && (rm & (32 | 128)) ? {} : null;
    // bits 30/31: the renderer's reads of that frame are known / overlap (every range its GPU work reads)
    const gpu = { gpuReadsKnown: !!((e >>> 30) & 1), gpuReads: !!(e >>> 31) };
    const guardReaders = diag && (rm & 16) ? { readers: p.add(76).readU32(), ...gpu } : null;
    const stack = [], floats = [], dwords = [];
    for (let k = 0; !postWrite && k < sc; k++) {
        const v = p.add(112 + 4 * k).readU32();
        stack.push({ va: hex(v), where: where(v) });
    }
    if (postWrite) {
        const prot = (e >> 8) & 0xff, first = ptr(u64Hex(p.add(40).readU64()));
        const names = ['guarded', 'edge', 'guard-lost', 'read-by-draw', 'no-snapshot', 'no-guard'];
        postWrite.flags = names.filter((_, i) => e & (1 << i));
        postWrite.protectionAtCopy = prot ? ({ 1: 'NOACCESS', 2: 'READONLY', 4: 'READWRITE', 8: 'WRITECOPY', 0x20: 'EXECUTE_READ', 0x40: 'EXECUTE_READWRITE' }[prot] ?? hex(prot)) : null;
        postWrite.readers = (e >>> 16) & 0x3fff;  // audited draws (they name the draw); gpuReads covers all GPU work
        Object.assign(postWrite, gpu);
        postWrite.changedBytes = p.add(72).readU32();
        postWrite.runCount = p.add(76).readU32();
        postWrite.guardedBytes = p.add(80).readFloat();
        postWrite.edgeBytes = p.add(84).readFloat();
        postWrite.runs = [];
        // Offsets are from the guarded range's start; the first run starts at the incident's addr.
        const base = sc ? first.sub(p.add(112).readU32()) : first;
        postWrite.range = base.toString();
        for (let k = 0; k + 1 < sc; k += 2) {
            const off = p.add(112 + 4 * k).readU32();
            postWrite.runs.push({ addr: base.add(off).toString(), offset: hex(off), length: p.add(116 + 4 * k).readU32() });
        }
    }
    for (let k = 0; k < 16; k++) {
        const u = p.add(144 + 4 * k).readU32(), fl = p.add(144 + 4 * k).readFloat();
        dwords.push(u.toString(16).padStart(8, '0'));
        floats.push(Number.isFinite(fl) ? +fl.toPrecision(6) : String(fl));
    }
    const v0 = p.add(80).readFloat(), v1 = p.add(84).readFloat();
    return {
        seq: p.readU64().toNumber(),
        frame: p.add(8).readU64().toNumber(),
        timestampNs: p.add(16).readU64().toString(),
        reasonMask: rm,
        reasons,
        reason: reasons[0] || hex(rm),
        drawIdx: di === 0xffffffff ? null : di,
        vsAddr: vsRaw.equals(0) ? null : u64Hex(vsRaw),
        addr: u64Hex(p.add(40).readU64()),
        endAddr: u64Hex(p.add(48).readU64()),
        rip,
        threadId: p.add(64).readU32(),
        elemIdx: p.add(68).readU32(),
        aux0: p.add(72).readU32(),
        aux1: p.add(76).readU32(),
        val0: Number.isFinite(v0) ? +v0.toPrecision(6) : String(v0),
        val1: Number.isFinite(v1) ? +v1.toPrecision(6) : String(v1),
        allocCaller: ac ? { va: hex(ac), where: where(ac), size: p.add(92).readU32(), base: u64Hex(p.add(96).readU64()) } : null,
        frozen: !!p.add(108).readU32(),
        stack,
        floats,
        dwords,
        ...(postWrite ? { diff: { ...postWrite, before: dwords.slice(0, 8), after: dwords.slice(8, 16) } } : {}),
        ...(guardReaders ? { guard: guardReaders } : {}),
        ...gpuRangeOf(p),
        note: p.add(208).readUtf8String(),
    };
}
// Incident v336 tail: the smallest GPU range over the bytes and the allocation it started in when judged.
function gpuRangeOf(p) {
    if (boomApi().incidentSize < 336 || p.add(312).readU32() === 0) return {};
    const lo = p.add(304).readU64(), size = p.add(312).readU32(), caller = p.add(316).readU32();
    const r = { lo: u64Hex(lo), size, end: u64Hex(lo.add(size)) };
    if (caller) {
        const base = p.add(320).readU64(), osize = p.add(328).readU32();
        r.owner = { base: u64Hex(base), size: osize, end: u64Hex(base.add(osize)), caller: hex(caller), where: where(caller) };
    }
    return { gpuRange: r };
}
function boomRead(sinceSeq = 0, maxCount = 64) {
    const b = boomApi(), head = b.info.add(32).readU64().toNumber();
    const minSeq = head > b.ringCap ? head - b.ringCap + 1 : 1;
    const start = Math.max(sinceSeq + 1, minSeq), incidents = [];
    for (let s = start; s <= head && incidents.length < maxCount; s++) {
        const rec = b.ring.add(b.incidentSize * ((s - 1) % b.ringCap));
        if (rec.readU64().toNumber() !== s) continue;
        incidents.push(decodeIncident(rec));
    }
    let frame = null;
    try { frame = readFrameInfo(); } catch (_) {}
    return {
        pid: Process.id,
        seq: head,
        auditsRun: b.info.add(48).readU64().toNumber(),
        armedGuards: b.info.add(72).readU32(),
        frozen: !!(frame && frame.held),
        frame,
        incidents,
    };
}
function boomWait(sinceSeq = 0, timeoutMs = 1500, maxCount = 64) {
    const b = boomApi(), until = Date.now() + timeoutMs;
    while (Date.now() < until) {
        if (b.info.add(32).readU64().toNumber() > sinceSeq) break;
        Thread.sleep(0.015);
    }
    return boomRead(sinceSeq, maxCount);
}

// ---------------------------------------------------------------------------------------------------- hooking
// hookx thunks (VirtualAlloc) and probe stubs (the port's arena) are never freed: a thread still inside one when the
// script unloads finds the code there, sees `alive` cleared and skips the JS call.

const kernel32 = Process.getModuleByName('kernel32.dll');
const VirtualAlloc = new NativeFunction(kernel32.getExportByName('VirtualAlloc'), 'pointer', ['pointer', 'size_t', 'uint32', 'uint32']);
function allocPages() {  // 2 pages for a hookx thunk: code (made r-x once written), then data
    return VirtualAlloc(ptr(0), 0x2000, 0x3000, 0x04);
}

class Asm {  // just the encodings the thunks need
    constructor() { this.b = []; }
    get n() { return this.b.length; }
    put(...x) { this.b.push(...x); return this; }
    static d32(v) { return [v & 255, (v >> 8) & 255, (v >> 16) & 255, (v >>> 24) & 255]; }
    static q64(p) { const h = ptr(p).toString(16).padStart(16, '0'); return Array.from({ length: 8 }, (_, i) => parseInt(h.substr(14 - 2 * i, 2), 16)); }
    st(r, off) { return this.put(0x48 | ((r >> 3) << 2), 0x89, 0x84 | ((r & 7) << 3), 0x24, ...Asm.d32(off)); }  // mov [rsp+off], r64
    ld(r, off) { return this.put(0x48 | ((r >> 3) << 2), 0x8b, 0x84 | ((r & 7) << 3), 0x24, ...Asm.d32(off)); }  // mov r64, [rsp+off]
    xmm(op, n, off) { return this.put(0xf3, ...(n >= 8 ? [0x44] : []), 0x0f, op, 0x84 | ((n & 7) << 3), 0x24, ...Asm.d32(off)); }
    xst(n, off) { return this.xmm(0x7f, n, off); }  // movdqu [rsp+off], xmmN
    xld(n, off) { return this.xmm(0x6f, n, off); }
    r11(p) { return this.put(0x49, 0xbb, ...Asm.q64(p)); }                               // mov r11, imm64
    call(p) { return this.r11(p).put(0x41, 0xff, 0xd3); }                                 // call r11
    inc(p) { return this.r11(p).put(0xf0, 0x49, 0xff, 0x03); }                            // lock inc qword [r11]
    dec(p) { return this.r11(p).put(0xf0, 0x49, 0xff, 0x0b); }                            // lock dec qword [r11]
    jzIfDead(alive) { this.r11(alive).put(0x41, 0x80, 0x3b, 0x00, 0x0f, 0x84, 0, 0, 0, 0); return this.n; }  // cmp byte [r11], 0; jz
    bind(at) { this.b.splice(at - 4, 4, ...Asm.d32(this.n - at)); }
}

// Registers of a probe/breakpoint hit, in the layout of the Windows x64 CONTEXT (rip 0xF8, eflags 0x44, xmm 0x1A0).
const CTX = { eflags: 0x44, rax: 0x78, rcx: 0x80, rdx: 0x88, rbx: 0x90, rsp: 0x98, rbp: 0xa0, rsi: 0xa8, rdi: 0xb0,
    r8: 0xb8, r9: 0xc0, r10: 0xc8, r11: 0xd0, r12: 0xd8, r13: 0xe0, r14: 0xe8, r15: 0xf0, rip: 0xf8 };
const GPRS = ['rax', 'rcx', 'rdx', 'rbx', 'rsp', 'rbp', 'rsi', 'rdi', 'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15'];
function regs(block, cpu) {  // cpu: Frida's context for breakpoints (its GPRs are written back over the CONTEXT)
    const r = {
        block,
        get: n => cpu ? cpu[n === 'rip' ? 'pc' : n === 'rsp' ? 'sp' : n] : block.add(CTX[n]).readPointer(),
        set: (n, v) => { if (n === 'rsp' || n === 'rip') throw new Error(`${n} is read-only here`);
                         if (cpu) cpu[n] = ptr(v); else block.add(CTX[n]).writePointer(ptr(v)); },
        f: i => block.add(0x1a0 + 16 * i).readFloat(), setF: (i, v) => block.add(0x1a0 + 16 * i).writeFloat(v),
        d: i => block.add(0x1a0 + 16 * i).readDouble(), setD: (i, v) => block.add(0x1a0 + 16 * i).writeDouble(v),
        v: i => [0, 4, 8, 12].map(k => block.add(0x1a0 + 16 * i + k).readFloat()),
        get flags() { return block.add(CTX.eflags).readU32(); }, set flags(v) { block.add(CTX.eflags).writeU32(v); },
        get zf() { return (r.flags >> 6) & 1; }, get cf() { return r.flags & 1; }, get sf() { return (r.flags >> 7) & 1; },
        get of() { return (r.flags >> 11) & 1; },
    };
    for (const n of [...GPRS, 'rip']) Object.defineProperty(r, n, { get: () => r.get(n), set: v => r.set(n, v) });
    return r;
}

// An EBOOT VA, or the port's replacement when the port detours that function (jmp [rip]; dq target): its
// replacements are SysV too, so hooks see the same arguments and can change what the port's version does.
function detourSlot(p) {  // the pointer of the port's `jmp [rip+0]; dq target` at p, or null
    const h = new Uint8Array(p.readByteArray(6));
    return h[0] === 0xff && h[1] === 0x25 && !(h[2] | h[3] | h[4] | h[5]) ? p.add(6) : null;
}
function resolve(address, what) {  // where the code at address really runs: the port's replacement when it is detoured
    const p = A(address), slot = detourSlot(p);
    if (!slot) return p;
    const t = slot.readPointer();
    log(`${what}: ${where(p)} is detoured by the port to ${describe(t) || t}; hooking that`);
    return t;
}

const cleanups = [];  // run by dispose, newest first

// Light hook (Frida Interceptor): GPRs only; `args` are the SysV argument registers.
function hook(address, callbacks, { caller } = {}) {
    if (detourSlot(A(address)))  // the port's code cannot take an Interceptor: go through the detour's pointer
        return hookx(address, { onEnter(c) { callbacks.onEnter?.call(c, [0, 1, 2, 3, 4, 5].map(i => c.arg(i))); },
                                onLeave(c) { callbacks.onLeave?.call(c, c.ret); } }, { caller });
    const target = resolve(address, 'hook');
    const l = Interceptor.attach(target, {
        onEnter() {
            this.caller = toVa(this.returnAddress);
            if ((this.skip = caller !== undefined && this.caller !== caller)) return;
            callbacks.onEnter?.call(this, sysv(this.context));
        },
        onLeave(retval) { if (!this.skip) callbacks.onLeave?.call(this, retval); },
    });
    cleanups.push(() => l.detach());
    return l;
}

// Full-context hook: a generated SysV thunk saves rdi..r9, xmm0-7 and rax (al = vector count for varargs) in a block,
// calls onEnter(c), calls the original with the (possibly edited) registers and 8 stack arguments, saves rax, rdx,
// xmm0, xmm1, calls onLeave(c) and returns them. c.arg(i)/setArg, c.f(i)/setF (float lane 0 of xmmi), c.d(i), c.v(i)
// (4 lanes), c.ret/c.retf/c.retd/c.retv (writable), c.caller (return VA), c.data (per-call object).
const XB = 64, XARGS = 0, XXMM = 48, XRAX = 176, XRDX = 184, XRET0 = 192, XRET1 = 208, XRA = 224, XFRAME = 304;
function xctx(B) {
    return {
        block: B,
        arg: i => B.add(XARGS + 8 * i).readPointer(), setArg: (i, v) => B.add(XARGS + 8 * i).writePointer(ptr(v)),
        f: i => B.add(XXMM + 16 * i).readFloat(), setF: (i, v) => B.add(XXMM + 16 * i).writeFloat(v),
        d: i => B.add(XXMM + 16 * i).readDouble(),
        v: i => [0, 4, 8, 12].map(k => B.add(XXMM + 16 * i + k).readFloat()),
        get ret() { return B.add(XRAX).readPointer(); }, set ret(v) { B.add(XRAX).writePointer(ptr(v)); },
        get retf() { return B.add(XRET0).readFloat(); }, set retf(v) { B.add(XRET0).writeFloat(v); },
        get retd() { return B.add(XRET0).readDouble(); },
        get retv() { return [0, 4, 8, 12].map(k => B.add(XRET0 + k).readFloat()); },
        get caller() { return toVa(B.add(XRA).readPointer()); },
    };
}
function hookx(address, callbacks, { caller } = {}) {
    const slot = detourSlot(A(address)), target = resolve(address, 'hookx'), live = new Map();
    if (slot && slot.and(63).toUInt32() > 56) throw new Error('hookx: the detour pointer straddles a cache line, it cannot be swapped atomically');
    const enter = new NativeCallback(B => {
        const c = xctx(B);
        if (caller !== undefined && c.caller !== caller) return;
        c.data = {};
        live.set(B.toString(), c);
        try { callbacks.onEnter?.call(c, c); } catch (e) { log('[hookx onEnter] ' + e.stack); }
    }, 'void', ['pointer']);
    const leave = new NativeCallback(B => {
        const key = B.toString(), c = live.get(key);
        if (!c) return;
        live.delete(key);
        try { callbacks.onLeave?.call(c, c); } catch (e) { log('[hookx onLeave] ' + e.stack); }
    }, 'void', ['pointer']);
    const page = allocPages(), data = page.add(0x1000), alive = data, inflight = data.add(8), original = data.add(16);
    alive.writeU8(1);
    const a = new Asm(), regs6 = [7, 6, 2, 1, 8, 9];                                     // rdi rsi rdx rcx r8 r9
    a.inc(inflight);
    a.put(0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xe4, 0xf0, 0x48, 0x81, 0xec, ...Asm.d32(XFRAME));   // push rbp; mov rbp, rsp; and rsp, -16; sub rsp, FRAME
    regs6.forEach((r, i) => a.st(r, XB + XARGS + 8 * i));
    for (let i = 0; i < 8; i++) a.xst(i, XB + XXMM + 16 * i);
    a.st(0, XB + XRAX);
    a.put(0x48, 0x8b, 0x45, 0x08).st(0, XB + XRA);                                          // return address
    let skip = a.jzIfDead(alive);
    a.put(0x48, 0x8d, 0x8c, 0x24, ...Asm.d32(XB)).call(enter);                              // lea rcx, block; onEnter
    a.bind(skip);
    for (let i = 0; i < 8; i++) a.put(0x48, 0x8b, 0x85, ...Asm.d32(16 + 8 * i)).st(0, 8 * i);   // stack arguments
    regs6.forEach((r, i) => a.ld(r, XB + XARGS + 8 * i));
    for (let i = 0; i < 8; i++) a.xld(i, XB + XXMM + 16 * i);
    a.ld(0, XB + XRAX);
    a.r11(original).put(0x4d, 0x8b, 0x1b, 0x41, 0xff, 0xd3);                               // call [original]
    a.st(0, XB + XRAX).st(2, XB + XRDX).xst(0, XB + XRET0).xst(1, XB + XRET1);
    skip = a.jzIfDead(alive);
    a.put(0x48, 0x8d, 0x8c, 0x24, ...Asm.d32(XB)).call(leave);
    a.bind(skip);
    a.ld(0, XB + XRAX).ld(2, XB + XRDX).xld(0, XB + XRET0).xld(1, XB + XRET1);
    a.put(0x48, 0x89, 0xec, 0x5d).dec(inflight).put(0xc3);                                 // mov rsp, rbp; pop rbp; ...; ret
    page.writeByteArray(a.b);
    Memory.protect(page, 0x1000, 'r-x');
    if (slot) {  // the port's detour jumps through slot: point it at the thunk, whose original is the port's code
        original.writePointer(target);
        Memory.patchCode(slot, 8, code => code.writePointer(page));
    } else {
        original.writePointer(Interceptor.replaceFast(target, page));
    }
    const h = { target, enter, leave };
    cleanups.push(() => {
        alive.writeU8(0);
        if (slot) Memory.patchCode(slot, 8, code => code.writePointer(target));
        else { Interceptor.revert(target); Interceptor.flush(); }
        for (let t = 0; inflight.readU64().toNumber() > 0 && t < 200; t++) Thread.sleep(0.01);
        void h;  // the callbacks stay referenced until here
    });
    return h;
}

// Inline probe in the middle of a function: the instructions at `address` (>= 5 bytes) move to a stub that saves every
// register (GPRs, eflags, xmm0-15, CONTEXT layout), calls onHit(r) — which may change them, except rsp/rip — restores
// them, runs the moved instructions and jumps back. Fast; refuses a range holding a call or targeted by a jump.
function probe(address, onHit, { dry = false } = {}) {
    const p = A(address), moved = [];
    let n = 0;
    for (let q = p; n < 5;) {
        const ins = Instruction.parse(q);
        if (/^(call|ret|jmp|int|syscall)/.test(ins.mnemonic)) throw new Error(`probe: ${where(q)} ${ins} cannot be moved; probe another instruction`);
        moved.push(ins); n += ins.size; q = ins.next;
    }
    const v = vaOf(p);
    if (v !== null) {  // no jump of the function may land inside the moved bytes
        let lo = 0, hi = ENTRIES.length - 1, i = -1;
        while (lo <= hi) { const m = (lo + hi) >> 1; if (ENTRIES[m] <= v) { i = m; lo = m + 1; } else hi = m - 1; }
        const start = i >= 0 ? va(ENTRIES[i]) : p, end = i >= 0 && i + 1 < ENTRIES.length ? va(ENTRIES[i + 1]) : p.add(0x4000);
        if (resolve(start, 'probe') !== start) throw new Error(`probe: ${where(start)} is detoured by the port, its guest code does not run`);
        for (let q = start; q.compare(end) < 0;) {
            let ins; try { ins = Instruction.parse(q); } catch (e) { q = q.add(1); continue; }
            const imm = /^j/.test(ins.mnemonic) && ins.operands?.find(o => o.type === 'imm');
            if (imm) { const t = ptr(imm.value); if (t.compare(p) > 0 && t.compare(p.add(n)) < 0) throw new Error(`probe: ${where(q)} jumps into the moved bytes`); }
            q = ins.next;
        }
    }
    const cb = new NativeCallback(B => { try { onHit(regs(B)); } catch (e) { log('[probe] ' + e.stack); } }, 'void', ['pointer']);
    const page = arenaChunk(0x2000), data = page.add(0x1000), alive = data, inflight = data.add(8);  // within rel32 of the EBOOT
    alive.writeU8(1);
    const B = 0x30, FRAME = 0x30 + 0x2a0, a = new Asm();
    a.put(0x48, 0x8d, 0x64, 0x24, 0x80, 0x9c, 0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xe4, 0xf0);   // lea rsp, [rsp-128] (red zone); pushfq; push rbp; mov rbp, rsp; and rsp, -16
    a.put(0x48, 0x81, 0xec, ...Asm.d32(FRAME));
    GPRS.forEach((g, i) => { if (g !== 'rsp' && g !== 'rbp') a.st(i, B + CTX[g]); });
    for (let i = 0; i < 16; i++) a.xst(i, B + 0x1a0 + 16 * i);
    a.inc(inflight);
    a.put(0x48, 0x8b, 0x45, 0x00).st(0, B + CTX.rbp);                                        // rbp
    a.put(0x48, 0x8d, 0x85, ...Asm.d32(8 + 8 + 128)).st(0, B + CTX.rsp);                      // rsp at the probe
    a.put(0x8b, 0x45, 0x08, 0x89, 0x84, 0x24, ...Asm.d32(B + CTX.eflags));                     // eflags
    a.put(0x48, 0xb8, ...Asm.q64(p)).st(0, B + CTX.rip);
    const skip = a.jzIfDead(alive);
    a.put(0x48, 0x8d, 0x8c, 0x24, ...Asm.d32(B)).call(cb);
    a.bind(skip);
    a.put(0x8b, 0x84, 0x24, ...Asm.d32(B + CTX.eflags), 0x89, 0x45, 0x08);                     // eflags back to its slot
    a.ld(0, B + CTX.rbp).put(0x48, 0x89, 0x45, 0x00);                                        // rbp back to its slot
    a.dec(inflight);
    for (let i = 0; i < 16; i++) a.xld(i, B + 0x1a0 + 16 * i);
    GPRS.forEach((g, i) => { if (g !== 'rsp' && g !== 'rbp') a.ld(i, B + CTX[g]); });
    a.put(0x48, 0x89, 0xec, 0x5d, 0x9d, 0x48, 0x8d, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00);       // mov rsp, rbp; pop rbp; popfq; lea rsp, [rsp+128]
    const at = a.n, size = 0x1000;
    Memory.patchCode(page, size, code => {
        code.writeByteArray(a.b);
        const w = new X86Writer(code.add(at), { pc: page.add(at) }), rel = new X86Relocator(p, w);
        let got = 0;
        while (got < n) { got = rel.readOne(); if (!got) throw new Error('probe: relocation failed'); }
        rel.writeAll();
        w.putJmpAddress(p.add(got));
        w.flush();
    });
    // The game's code receives only finished bytes (jmp rel32 + nops), checked before the one write that cannot fail.
    const distance = int64(page.toString()).sub(int64(p.add(5).toString()));
    if (distance.compare(int64('0x7fffffff')) > 0 || distance.compare(int64('-0x80000000')) < 0)
        throw new Error(`probe: stub ${page} is out of rel32 reach of ${p}`);
    const patch = [0xe9, ...Asm.d32(distance.toNumber() | 0), ...Array(n - 5).fill(0x90)];
    const saved = p.readByteArray(n), plan = { address: p, moved: moved.map(i => i.toString()), stub: page,
        bytes: patch.map(x => x.toString(16).padStart(2, '0')).join(' ') };
    if (dry) return plan;
    Memory.patchCode(p, n, code => code.writeByteArray(patch));
    cleanups.push(() => {
        alive.writeU8(0);
        Memory.patchCode(p, n, code => code.writeByteArray(saved));
        for (let t = 0; inflight.readU64().toNumber() > 0 && t < 200; t++) Thread.sleep(0.01);
        void cb;
    });
    return plan;
}

// The port's live debug support (gow3_debug / gow3_debug_arm, src/debug/live_debug.cpp): debug-register traps whose
// exception handler belongs to the port for the whole run (a trap left behind is disarmed where it fires, never fatal),
// register snapshots in a ring read here, and a probe arena within rel32 of the EBOOT.
let DBG = null;
function dbg() {
    if (DBG) return DBG;
    requireDebugRun();
    const m = Process.getModuleByName('gow3.exe'), f = m.findExportByName('gow3_debug'), arm = m.findExportByName('gow3_debug_arm');
    if (!f || !arm) throw new Error('this gow3.exe has no live debug support (needs a build with src/debug/live_debug.cpp)');
    const i = new NativeFunction(f, 'pointer', [])();
    return (DBG = { version: i.readU32(), rec: i.add(4).readU32(), cap: i.add(8).readU64().toNumber(), ring: i.add(16).readPointer(),
                    head: i.add(24).readPointer(), traps: i.add(32).readPointer(), arena: i.add(40).readPointer(),
                    arenaSize: i.add(48).readU64().toNumber(), arenaUsed: i.add(56).readPointer(), arm: new NativeFunction(arm, 'uint32', []) });
}
function arenaChunk(bytes) {  // pages of the port's arena, never returned (a thread may still be running a stub)
    const d = dbg(), size = (bytes + 0xfff) & ~0xfff, used = d.arenaUsed.readU64().toNumber();
    if (!d.arenaSize) throw new Error('the port could not map its probe arena');
    if (used + size > d.arenaSize) throw new Error('probe arena exhausted (restart the game)');
    d.arenaUsed.writeU64(used + size);
    return d.arena.add(used);
}
const TRAP = { off: 0, exec: 1, w: 2, rw: 3 };
function setTrap(slot, kind, p = ptr(0), size = 4) {  // then gow3_debug_arm writes the four slots to every thread
    const t = dbg().traps.add(24 * slot);
    t.add(8).writeU32(0);
    t.writePointer(p); t.add(12).writeU32(size); t.add(16).writeU64(0); t.add(8).writeU32(TRAP[kind]);
    return dbg().arm();
}
function snapshot(rec) {  // a ring record: read-only registers, same accessors as regs()
    const g = n => rec.add(32 + 8 * GPRS.indexOf(n)).readPointer(), x = i => rec.add(168 + 16 * i);
    const r = { slot: rec.add(8).readU32(), thread: rec.add(12).readU32(), frame: rec.add(16).readU64().toNumber(),
                get: n => n === 'rip' ? rec.add(24).readPointer() : g(n), f: i => x(i).readFloat(), d: i => x(i).readDouble(),
                v: i => [0, 4, 8, 12].map(k => x(i).add(k).readFloat()), get flags() { return rec.add(160).readU32(); },
                get zf() { return (r.flags >> 6) & 1; }, get cf() { return r.flags & 1; }, get sf() { return (r.flags >> 7) & 1; },
                get of() { return (r.flags >> 11) & 1; },
                set: () => { throw new Error('hardware trap registers are a snapshot (read-only): use the inline probe to change them'); } };
    for (const n of [...GPRS, 'rip']) Object.defineProperty(r, n, { get: () => r.get(n) });
    return r;
}
// New ring records since `from` (records the ring already overwrote are counted in .lost).
function drain(from) {
    const d = dbg(), head = d.head.readU64().toNumber(), out = [];
    let lost = 0, n = from;
    if (head - n > d.cap) { lost = head - d.cap - n; n = head - d.cap; }
    for (; n < head; n++) {
        const rec = d.ring.add(d.rec * (n % d.cap));
        if (rec.readU64().toNumber() !== n + 1) { lost++; continue; }  // still being written
        out.push(rec);
    }
    return { records: out, next: head, lost };
}
cleanups.push(() => { if (DBG) for (let s = 0; s < 4; s++) setTrap(s, 'off'); });

// Code location: EBOOT symbol+offset, module+offset (the port, the game's loaded modules), or the address.
function loc(p) {
    if (vaOf(p) !== null) return where(p);
    const g = guestWhere(p);
    if (g) return g;
    const m = Process.findModuleByAddress(p);
    return m ? `${m.name}+0x${p.sub(m.base).toString(16)}` : p.toString();
}
// The instruction that wrote: the one ending at `pc` (a data trap stops after it). From a known function entry the decode is exact; else
// every start up to 48 bytes back is decoded forward and, x86 resynchronizing, the instruction most chains end on wins
// (among those with a memory operand, when any has one).
function insnBefore(pc) {
    try {  // a rep string instruction traps between iterations, its rip still on itself
        const at = Instruction.parse(pc);
        if (/^rep\w*\s+(movs|stos)/.test(String(at))) return at;
    } catch (e) { }
    const v = vaOf(pc), i = v === null ? -1 : entryIndex(v);
    if (i >= 0 && v - ENTRIES[i] <= 0x10000)
        try { for (let a = va(ENTRIES[i]); a.compare(pc) < 0;) { const ins = Instruction.parse(a); if (ins.next.equals(pc)) return ins; a = ins.next; } } catch (e) { }
    const votes = new Map();
    for (let back = 48; back >= 1; back--)
        try {
            let a = pc.sub(back), last = null;
            while (a.compare(pc) < 0) { last = Instruction.parse(a); a = last.next; }
            if (last && a.equals(pc)) { const k = last.address.toString(), e = votes.get(k) ?? { ins: last, n: 0 }; e.n++; votes.set(k, e); }
        } catch (e) { }
    const all = [...votes.values()], mem = all.filter(e => e.ins.operands.some(o => o.type === 'mem'));
    return (mem.length ? mem : all).sort((a, b) => b.n - a.n)[0]?.ins ?? null;
}
const describeInsn = pc => { const ins = insnBefore(pc); return ins ? `${loc(ins.address)}: ${ins}` : undefined; };
// Return addresses among a trap record's stack qwords (version 2 records): executable code right after a call. The first
// is the writer's caller; leftovers of earlier calls can follow, as in any stack scan.
const codePages = new Map();
function isCode(p) {
    const page = p.and(ptr('0xfffffffffffff000')).toString();
    if (!codePages.has(page)) { const r = Process.findRangeByAddress(p); codePages.set(page, !!r && r.protection.includes('x')); }
    return codePages.get(page);
}
function afterCall(p) {
    for (const k of [2, 3, 5, 6, 7])
        try { const ins = Instruction.parse(p.sub(k)); if (ins.mnemonic === 'call' && ins.next.equals(p)) return true; } catch (e) { }
    return false;
}
function callersOf(rec, limit = 4) {
    if (dbg().version < 2) return [];
    const n = Math.min(rec.add(424).readU64().toNumber(), 256) / 8, out = [];
    for (let i = 0; i < n && out.length < limit; i++) {
        const q = rec.add(432 + 8 * i).readPointer();
        if (q.compare(ptr(0x10000)) >= 0 && isCode(q) && afterCall(q)) out.push(loc(q));
    }
    return out;
}
// Writers keyed by instruction and callers: one memcpy reached from several functions shows as several writers.
function writerOf(map, rec, pc) {
    const callers = callersOf(rec), key = pc + '|' + callers.join('|');
    let h = map.get(key);
    if (!h) map.set(key, h = { pc: loc(pc), insn: describeInsn(pc), callers, count: 0, values: [] });
    return h;
}

// Execution trap: onHit(r) for every thread that reaches `address`, r = register snapshot (read-only). Changes no code;
// one exception per hit. Slots 1..3 (0 is watch's).
function bp(address, onHit, slot = 1) {
    const p = A(address), d = dbg(), threads = setTrap(slot, 'exec', p);
    let from = d.head.readU64().toNumber(), lost = 0;
    const timer = setInterval(() => {
        const r = drain(from); from = r.next; lost += r.lost;
        for (const rec of r.records) if (rec.add(8).readU32() === slot) { try { onHit(snapshot(rec)); } catch (e) { log('[bp] ' + e.stack); } }
    }, 20);
    cleanups.push(() => { clearInterval(timer); setTrap(slot, 'off'); });
    return { address: p, threads, get lost() { return lost; } };
}

// Data trap: each distinct instruction that touched [addr, addr+size) (pc = the one after it), values read when seen.
function watch(addr, size, cond, seconds, max) {
    const p = A(addr), d = dbg(), hits = new Map();
    let from = d.head.readU64().toNumber(), total = 0, lost = 0;
    const threads = setTrap(0, cond === 'rw' ? 'rw' : 'w', p, size);
    const until = Date.now() + seconds * 1000;
    try {
        while (Date.now() < until && total < max) {
            Thread.sleep(0.02);
            const r = drain(from); from = r.next; lost += r.lost;
            for (const rec of r.records) {
                if (rec.add(8).readU32() !== 0) continue;
                const s = snapshot(rec), h = writerOf(hits, rec, s.rip);
                h.count++; total++;
                // A read trap fires on the agent's own reads too, so --rw leaves the value out.
                if (h.values.length < 8) h.values.push(cond === 'rw' ? { frame: s.frame, thread: s.thread }
                    : { frame: s.frame, thread: s.thread, u32: p.readU32(), f32: +p.readFloat().toPrecision(7) });
            }
        }
    } finally {
        setTrap(0, 'off');
    }
    return { pid: Process.id, addr: p.toString(), threads, total, lost, writers: [...hits.values()].sort((a, b) => b.count - a.count) };
}

// The port's applied patches (gow3_patches export of builds with the patch table): list, and switch off/on live.
function patchTable() {
    const f = Process.getModuleByName('gow3.exe').findExportByName('gow3_patches');
    if (!f) throw new Error('this gow3.exe has no patch table (build with the gow3_patches export)');
    const count = Memory.alloc(8), table = new NativeFunction(f, 'pointer', ['pointer'])(count), out = [];
    for (let i = 0, n = count.readU64().toNumber(); i < n; i++) {
        const r = table.add(40 * i), rva = r.readU64().toNumber(), size = r.add(8).readU64().toNumber();
        const p = va(0x01000000 + rva), expected = new Uint8Array(r.add(16).readPointer().readByteArray(size)),
              replacement = new Uint8Array(r.add(24).readPointer().readByteArray(size)), now = new Uint8Array(p.readByteArray(size));
        const same = b => b.every((x, k) => x === now[k]);
        const e = { index: i, va: hex(0x01000000 + rva), where: where(p), size, source: r.add(32).readPointer().readCString(),
                    state: same(replacement) ? 'on' : same(expected) ? 'off' : 'changed', p, expected, replacement };
        if (replacement[0] === 0xff && replacement[1] === 0x25 && size === 14) {
            e.kind = 'detour';
            e.target = describe(r.add(24).readPointer().add(6).readPointer());
        } else e.kind = 'bytes';
        out.push(e);
    }
    return out;
}
const pub = e => { const { p, expected, replacement, ...rest } = e; return rest; };
T.patches = () => patchTable().map(pub);
T.patch = (key, on) => {
    const t = patchTable(), e = typeof key === 'number' && key < t.length ? t[key] : t.find(x => parseInt(x.va) === key);
    if (!e) throw new Error(`no patch #${key} / at ${hex(key)}`);
    if (e.state === 'changed') throw new Error(`${e.where} was changed by something else (a hookx on it?): not touching it`);
    if (e.p.and(63).toUInt32() > 62) throw new Error(`${e.where}: its first two bytes straddle a cache line`);
    const bytes = Array.from(on ? e.replacement : e.expected);
    // Hot-patch order: `jmp $` parks any thread arriving, the tail is written, then the head releases them on the new code.
    Memory.patchCode(e.p, 2, code => code.writeU16(0xfeeb));
    if (bytes.length > 2) Memory.patchCode(e.p.add(2), bytes.length - 2, code => code.writeByteArray(bytes.slice(2)));
    Memory.patchCode(e.p, 2, code => code.writeU16(bytes[0] | (bytes[1] << 8)));
    return pub(patchTable()[e.index]);
};

rpc.exports.dispose = () => {
    try { SDL.reset(); } catch (_) {}
    while (cleanups.length) { try { cleanups.pop()(); } catch (e) { log('[dispose] ' + e); } }
    Thread.sleep(0.02);
};

// Rows are batched per stream and flushed to the host (one CSV per stream) every 100 ms.
const streams = new Map();
function emit(stream, row) {
    let s = streams.get(stream);
    if (!s) streams.set(stream, (s = { cols: Object.keys(row), rows: [] }));
    s.rows.push(s.cols.map(c => plain(row[c])));
}
function flush() {
    for (const [stream, s] of streams)
        if (s.rows.length) { send({ t: 'rows', stream, cols: s.cols, rows: s.rows }); s.rows = []; }
}
setInterval(flush, 100);
rpc.exports.flush = flush;
const log = (...parts) => send({ t: 'log', text: parts.join(' ') });

// Include target address and operation on memory read/write traps (e.g. single-step triggered, access violation).
for (const op of ['readU8', 'readS8', 'readU16', 'readS16', 'readU32', 'readS32', 'readU64', 'readS64',
                  'readFloat', 'readDouble', 'readPointer', 'readByteArray', 'readCString', 'readUtf8String',
                  'writeU8', 'writeU16', 'writeU32', 'writeU64', 'writeFloat', 'writeDouble', 'writePointer', 'writeByteArray']) {
    const orig = NativePointer.prototype[op];
    if (typeof orig !== 'function') continue;
    NativePointer.prototype[op] = function (a, b) {
        try { return a === undefined ? orig.call(this) : b === undefined ? orig.call(this, a) : orig.call(this, a, b); }
        catch (e) {
            const msg = e && e.message ? e.message : String(e), addr = this.toString();
            if (!msg.includes(addr)) {
                const extra = a === undefined ? '' : b === undefined ? `, ${a}` : `, ${a}, ${b}`;
                const err = new Error(`${op}(${addr}${extra}): ${msg}`);
                if (e && e.stack) err.stack = `${err.message}\n${e.stack}`;
                throw err;
            }
            throw e;
        }
    };
}
