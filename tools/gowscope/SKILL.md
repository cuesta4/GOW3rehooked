---
name: gowscope
description: One CLI for investigating the God of War III port (gow3.exe) instead of Ghidra/ReClass/debuggers — decompiled C by VA/name/symbol, xrefs, grep, symbol table; live state, JS eval inside the game, annotated memory dumps, live disassembly, function hooks with full SysV registers including xmm that can change arguments and returns, registers at any instruction (inline probe or hardware trap), hardware watchpoints (who writes an address), the port's patches listed and toggled live, GPU time of every frame with each spike traced to its pass/draw/dispatch and shader, parallel memory search, snapshots and diffs, hot-reloaded capture scripts. Use it first for any gameplay/engine question before adding instrumentation to the port or rebuilding.
---

# gowscope

`gowscope` is on PATH (`py -3.14 -m pip install -e tools/gowscope`; Frida needs a GIL Python, `find` uses 3.14t). Live commands go through
a background daemon that keeps one Frida session open (~0.3 s per command; it starts itself and restarts when its
code changes). Output: JSON lines (text for `fn`, `xref`, `grep`, `disasm`, `struct`, `inspect`); errors are JSON on stderr. Exit codes:
**0** ok, **1** error, **2** CLI usage error or gow3.exe not running. Run `gowscope` for the command list, the SDL window ID,
and the debug launch instructions. Restart with `gow3.exe --debug` (or `gow3_debug.cmd`) to use the live diagnostics.

## Addresses

- A number in `0x01000000..0x02B48000` is an **EBOOT (Ghidra) VA** (`FUN_0112bce0` → `0x0112bce0`); the per-run delta
  is applied for you. Symbol names from `symbols.tsv` or `gow3.c` (with optional `+0xoff`, e.g. `BuildCameraProjection+0x14`)
  also resolve in `read`, `disasm`, `trace` (and `--caller`), `probe`, `watch`, and `snap`. Any other number is a live address.
  Anything else is JS evaluated in the game: `'G.mainActor().add(0x3f08)'`, `'va(0x0144c098).readPointer()'`.
- **Struct paths** from `structs.tsv` resolve in the same commands: `Actor.moveFrames` is the usual instance (the struct's
  `base` row, e.g. Kratos) plus the field offset; `Actor.move.nameHash` follows a `MoveRecord*` field; `Actor.hp@ADDR`
  uses another instance. `read` and `watch` default to the field's size.
- Pass `--pid PID` on any command (or set `GOWSCOPE_PID`) to target a specific `gow3.exe`; the daemon switches sessions
  automatically and fails with exit code 2 if that PID is not running.
- Names come from `symbols.tsv` first (`gowscope sym VA NAME NOTE` adds one; commit it with the fix), then from the
  decompiled function containing the VA (`FUN_x+0xoff`).

## Static (no game needed)

```
gowscope fn 0x0112bf25            # decompiled C of the function containing a VA (or FUN_ name, symbol, substring)
gowscope xref ChargedPressUpdate  # functions mentioning it: callers, installers, users of a DAT_ (VA, FUN_, DAT_, symbol)
gowscope grep 'SCR_\w+Press' --max 20
gowscope sym                      # list; `sym VA` shows; `sym VA NAME note...` sets; `sym VA --rm`
gowscope struct                   # list; `struct Actor` shows its fields; `struct Actor 0x50f8 moveFrames u32 note...` sets;
                                  # `struct Actor 0x50f8 --rm`; `struct Actor base 'G.mainActor()'` sets the usual instance
```

`research/gow3.c` is the EBOOT export. The scope falls back to `research/all_decompiled.c` for older checkouts.
Use `--module libc` or `--module libSceFios2` with `fn`, `xref` and `grep` to inspect libraries. `symbols.tsv` supplies EBOOT names.

## Live

```
gowscope state                                   # frame, dt, delta, Kratos actor, position, move name, move frames, buttons
gowscope eval 'G.dt() * 60'                      # expression... (Promises/await supported; --timeout S)
gowscope eval 'const a = G.mainActor(); return {pos: G.position(a), x: (G.buttons(a) >> 6) & 1}'   # ...or body
gowscope read 'G.mainActor()' 0x100              # per qword: hex, u32 x2, f32 x2, pointer + what it points to
gowscope inspect Actor                           # every structs.tsv field with its live value (Actor.move, Actor@ADDR)
gowscope watch Actor.moveFrames                  # who writes that field (size from its type)
gowscope disasm 0x0112bf1c 20                    # live code; call/jmp targets and rip-relative operands named
gowscope shader bb48043be97c2147                 # game shader by code hash (or --at ADDR live): WAD file + record name, AES and xxh hashes, GCN listing in dword pcs (the emitter's i.pc)
gowscope trace BuildCameraProjection --let 'cam=args[0]' --enter 'fov=cam.add(0x10).readFloat()' --max 20
gowscope trace SCR_RepeatPress --state --when 'G.buttons(actor) !== 0' --max 10   # event-triggered state capture
gowscope trace 0x01073180 --caller 0x01141da8 --enter 'a0=args[0]' --leave 'ret=ret' --max 5
gowscope trace 0x0117b6d0 --do-leave 'c.retf = 0' --max 100   # change the call: args (c.setArg/setF) or the return
gowscope probe 0x0117b71b --field 'x0=r.f(0)' --field 'rax=r.rax.toInt32()' --field 'zf=r.zf'   # mid-function registers
gowscope probe 0x0117b71b --do 'r.setF(0, 2.0)' --max 50   # ...and change them (inline probe only)
gowscope probe 0x0117b71b --hw --field 'x0=r.f(0)'        # same reading without touching code (debug-register trap)
gowscope probe 0x0117b71b --dry                  # what the inline probe would move and write, changing nothing
gowscope window                                 # PID and SDL window ID
gowscope key S Space R                          # SDL keyboard input to the game window
gowscope pad down down cross                    # virtual SDL gamepad for player 1 and ImGui; r1+square, lx=0 (stick), none
gowscope watch 0x02a780a4 4 --seconds 2          # hardware watchpoint: instructions that write it (--rw: also read)
gowscope patch list --kind detour                # the port's applied patches, with their live state
gowscope patch off '#13'; gowscope patch on '#13'   # A/B a port fix live (writes the game's / the port's bytes)
gowscope frame screen [--out shot.png]              # capture presented swapchain PNG (no freeze required)
gowscope frame freeze [-s 30]; gowscope frame step 1 [--dt 5]; gowscope frame thaw   # hold until thaw (-s: thaw after S s); stepped and resumed frames get the last running step (or --dt ms), not the hold time
gowscope frame capture --screen --targets --textures --stop 120
gowscope frame pick 0.10:0.85:0.15:0.08 --textures --buffers --writers 0.5
gowscope frame draw 42 --buffers --writers 0.5      # inspect draw #42 from latest capture
gowscope boom on --race --stream --delay 200        # arm live bone/stream/race detector (optional GPU delay us)
gowscope gpu level 2                                # GPU timestamps live: 0 off, 1 passes/dispatches/uploads, 2 also every draw (debug runs; GOW3_GPU_PROF sets the start level)
gowscope gpu spikes                                 # spikes the game archived itself (GPU time > 1.25x median of last 64), each explained vs the normal frames before it: pass/draw/dispatch/upload that grew, VS/PS/CS named
gowscope gpu watch --seconds 30 [--level 2]         # stream every frame (read from outside the game) to tools/local/gowscope/gpu/*.gpuprof, percentiles + spikes explained
gowscope gpu report [FILE] --frame N                # explain one GPU frame of a capture again, no game needed
gowscope gpu shaders [FILE] --range 24400-25060 28400-35890   # which shaders cost more in the second span of a capture (level 2 for draws); one span or none: the costliest
gowscope frametimes [--last 5000] [--range A-B C-D] [--save]   # CPU side of each frame (debug runs, no watch needed): game thread, GPU thread, waits, longest host call
gowscope boom watch --seconds 30                    # wait for bone anomaly / guard fault (auto-freezes frame)
gowscope boom list --max 20; gowscope boom off      # inspect incident ring / disarm cleanly
gowscope boom explain 1075                          # one incident: what changed, guard state, readers, writers, verdict, fix
gowscope find u32 0x74698b11 --max 5             # u32|u64|f32|str|bytes; --all adds read-only/image memory
gowscope snap 'G.mainActor()' 0x6000 before      # later: snap ... after; then
gowscope diff before after --as f32              # offsets that changed, with both values
gowscope run tools\gowscope\scripts\kick.js      # long capture, reloads on save, rows -> tools\local\gowscope\out\*.csv
gowscope daemon status|stop
```

`key` and `pad` hold each step for `--hold-ms 60` and release for `--gap-ms 100` by default. `none` waits for one step.

**trace** hooks a function's entry and exit with a generated thunk that captures the full SysV state, xmm included.
Field expressions see: `args[i]` (rdi, rsi, rdx, rcx, r8, r9 as pointers; `.toInt32()`, `.readFloat()`...),
`f(i)` (float lane 0 of xmm*i* on entry), `ret` (rax) and `retf` (xmm0 float) on leave, `actor` (Kratos), `c`
(context: `c.v(i)` 4 lanes, `c.d(i)` double, `c.retv`, `c.caller`), plus the whole library. `--enter` fields are read
before the call, `--leave` after. Keep `--max`/`--seconds` bounded: some functions run 40 000 times a second.

Detoured functions (the port replaces them with `jmp [rip]; dq target`) are hooked through that pointer: `trace`/`hookx`
see and change the **port's** version; `patch off` first to observe the game's own code.

**Registers in the middle of a function** (`probe`) — two mechanisms, same `r` accessors (`r.rax`..`r.r15`, `r.rip`,
`r.f(i)`/`r.d(i)`/`r.v(i)` for xmm0-15, `r.flags`, `r.zf/cf/sf/of`, plus `r.thread`, `r.frame` for `--hw`):

| | inline probe (default) | `--hw` debug-register trap |
|---|---|---|
| how | moves the ≥5 bytes at ADDR to a stub in the port's probe arena and jumps there | arms a debug register on every thread; the port's handler copies the registers into a ring |
| cost per hit | a call into JS (~µs) | an exception (~µs) plus JS reading the ring every 20 ms |
| change registers | yes (`--do 'r.setF(0, 2)'`, `r.rax = …`; not rsp/rip) | no (snapshot) |
| limits | refuses a range holding a call/jmp/ret or targeted by a jump of the function, and detoured functions; `--dry` shows the plan | 3 slots (0 is `watch`'s); threads are re-armed every 250 ms |
| changes game code | yes, restored on exit | never |

Use `--hw` first to look (it cannot break code); the inline probe to change values or for very hot code.

**watch** arms debug register 0 the same way; `writers` lists each writing instruction (`insn`, a `rep movs/stos`
included) with its `callers` (return addresses found on the stack at the hit, nearest first: who called the memcpy),
its count and the values (frame, thread, u32, f32). One instruction reached from different callers is listed once per
caller chain. Addresses in the game's other modules print as `libc!memcpy+0x3b` (the port's `gow3_modules` table and
`research/libc.c`, `research/libSceFios2.c`; read one with `gowscope fn 0x0102fed0 --module libc`: VA = 0x01000000 + offset). `frame pick/draw --writers` use the same records; while frozen the game writes nothing (the note says so): thaw first, the capture keeps the addresses.

**Safety** (both crashes of the first version came from what a tool left behind): the exception handler that serves
traps belongs to the port for the whole run, and a trap nobody owns is disarmed where it fires instead of ending the
process; hookx thunks and probe stubs are never freed and skip their JS call once the script is gone; the game's code
only receives finished bytes, hot-patched (`jmp $` first, the tail, then the head); the daemon detaches cleanly when it
stops or restarts. `probe`, `watch` and `patch` need a build with `src/debug/live_debug.cpp` and the `gow3_patches`
export.

**find** runs on free-threaded Python (3.14t) from outside the game, 12 threads, **resident pages only** (a page never
touched is zero and is not read, so the scan does not grow the game's memory). ~1.5 GB/s.

## Rules

1. Guest code uses the **SysV ABI**. Never use Frida's `args` from `Interceptor.attach` (those are Win64); use
   `trace`/`hookx` (or `sysv(this.context)` in `hook`).
2. A `patch off` and a `hookx` on the same function do not mix: `patch` refuses a function whose bytes something else
   changed (`state: changed`).
3. Two `gow3.exe` running at once is refused; close one or set `GOWSCOPE_PID`.
4. `find --all` and huge `read`s are fine; scanning inside the game (`Memory.scanSync` over all ranges) is not: it
   reads untouched pages and inflates the game's working set by gigabytes.
5. When an investigation names a function or global, add it to `symbols.tsv` (`gowscope sym`); a field inside an object goes
   to `structs.tsv` (`gowscope struct`). Types: `u8`..`u64`, `i8`..`i64`, `f32`, `f64`, `ptr`, `vec3`, `vec4`, `Name*`
   (pointer to a struct, followed by the next `.field`) or an embedded struct's name.

## Library (in eval, trace fields and scripts)

| | |
|---|---|
| `va(x)`, `toVa(p)`, `A(x)` | EBOOT VA ↔ live pointer; `A` applies the address rule |
| `G.frame()`, `G.dt()` | frame counter `[02A780A4]` (written by `FUN_011f09f0+0x12`), frame delta `[013CDCA0]` |
| `G.mainActor()`, `G.position(a)` | Kratos `[[0144C098]+0x18]`, `a+0xA0` |
| `G.move(a)`, `nameOf(h)`, `G.moveFrames(a)` | active move `[a+0x3F08]` (hash at `+0xC`, names from `R_HERO00.WAD`), frames in it `a+0x50F8` |
| `G.buttons(a)` | PS3-style mask the move scripts read, `[[[a+0x238]+0x10]+8]+0x94`: X `0x40`, square `0x80`, triangle `0x10`, circle `0x20` |
| `where(x)`, `describe(p)`, `hex(x)`, `plain(v)` | symbol+offset, what a pointer points to, formatting |
| `inRange(p, base, len)` | `base <= p < base + len` on pointers (e.g. `--when 'inRange(args[1], obj, 0x200)'`) |
| `hook(va, {onEnter(args), onLeave(ret)}, {caller})` | light Interceptor hook (no xmm; goes through hookx on detours) |
| `hookx(va, {onEnter(c), onLeave(c)}, {caller})` | full-context hook (what `trace` uses); `c.setArg/setF`, `c.ret=`, `c.retf=` change the call |
| `emit(stream, row)`, `log(...)` | `run` scripts: CSV rows and console lines |
| `probe(va, r => …, {dry})`, `bp(va, r => …, slot)` | mid-function registers (inline / debug-register trap) |
| `T.read`, `T.disasm`, `T.fields`, `T.watch`, `T.patches`, `T.patch` | what the CLI commands call |
| `T.input.windowId()`, `await T.input.keys(['Down', 'Space'])`, `await T.input.pad(['down', 'cross'])` | SDL window lookup and input sequences |

## External reads (Python 3.14t)

```python
import sys; sys.path.insert(0, r'tools\gowscope')  # from the repository root
from memory import Game
g = Game(wait=False); a = g.main_actor()
print(g.frame(), g.move_name(a), hex(g.buttons(a)), g.f32(0x013CDCA0))
```

For polling from threads without touching the game. Prefer `trace`/`watch` for what happens on a given frame:
polling sees each frame several times and misses single-frame events.

## Workflow

1. `state`: is the game where the bug is?
2. Locate the logic: `grep` the feature's strings/constants, `fn` the hits, `xref` to callers/installers.
3. Observe it: `trace` the deciding function while the user reproduces; `watch` the field that goes wrong;
   `snap`/`diff` good vs bad; `disasm` around a call site.
4. Name what you learned (`sym`), fix in `src/patches/hooks.cpp`, then `trace` again to validate.

GPU stutter or a slow scene: `gpu level 1`, reproduce, `gpu spikes`; `gpu level 2` when the culprit is a pass and you
need its draws (see GPU timings below).

## Boom incidents and crashes

Every incident carries what it takes to judge it: **what changed, who wrote it, who reads it**, and `explain` adds
`verdict` and `fix` (the first incident of each finding is explained by `watch` itself; `--writers 0` skips the watch).

| reason | the port records | explain adds |
|---|---|---|
| `post-write` (changed between Submit and the copy) | `diff`: runs, bytes before/after, guarded vs unguarded edge bytes, guard state at the copy (`guard-lost`), audited draws reading the changed bytes | writers of the runs, cause, verdict |
| `stale-read`, previous half changed after staging | `diff` against the bytes as staged, readers among this frame's draws (they read the stale mirror) | writers, verdict (*real race* when read) |
| `stale-read`, draw reads resting/unmapped memory | the draw, its vs and range | verdict |
| `guard-fault` (game wrote a submitted arena) | writing instruction and callers, the block and its allocator, `guard.readers` | verdict |
| `bad-bone`, `bone-jump`, `velocity-split` | palette, bone, matrix, draw and vs | writers of the bone matrix, screen when frozen |

Verdicts: *false positive for rendering* (no audited draw reads the bytes: either version gives the same picture),
*port write* (only gow3.exe writes them), *real race* (draws read bytes rewritten after Submit, or a stale mirror),
*heuristic: needs the picture* (bones). The audit covers the V# and bone buffers of the first `--max-draws` draws.
The auto-freeze fires once; `watch` with `--max` above 1 explains the frozen incident (screen in `explain.screen`),
thaws and keeps collecting. `boom on` / `watch --rearm` arm the freeze again. `--delay US` (up to 50 000) holds the
renderer's copy back each frame to widen the race windows.

The port writes `_rehooked_\crash-<time>.dmp` (and a `Crash (...)` line in gow3.log) when it dies of an error,
including the silent paths (abort/terminate from the renderer's ASSERT). Read it with
`cdb -z <dmp> -c ".ecxr; kc 30; q"` (cdb.exe: Windows SDK or EWDK, `Windows Kits\10\Debuggers\x64`); names
past the exports need the build's PDB. `gow3_debug_crash(1|2|3)` ends the game on purpose to check this.

## GPU timings and spikes

GPU timestamps of every frame (src/debug/live_gpuprof.cpp, written in `Renderer::Impl::ProfBegin`/`Retire`), in any debug
run. They keep the parallel recording and cost the CPU a few stores per pair, so CPU-side timing stays representative.

| level | records | GPU cost |
|---|---|---|
| 0 | none (default unless `GOW3_GPU_PROF` or debug level 2, which starts at 1) | none |
| 1 | copy, render, each rendering pass (with its draw count), compute dispatch, mid-frame resync upload | negligible |
| 2 | also each draw: vs, ps, count, instances, MSAA samples, state groups it changed | one timestamp pair per draw: measurable, compare 2 with 2 |

`gpu level N` switches it live (Submit reads it once per frame, so a frame is measured at one level); `watch --level N`
raises it for the watch and restores it. Measure FPS with the level you mean: level 2 is not free.

Where frames go:

- **Live ring**: 131 072 frame times (minutes at 300 FPS) and 8 388 608 records (~10 s at level 2 and 300 FPS, minutes at
  level 1). Its memory is reserved up front and committed as it first fills (320 MB of records at most). `watch` drains it from outside the game (ReadProcessMemory every ~4 ms, nothing runs in gow3.exe) into
  `tools/local/gowscope/gpu/<time>.gpuprof`. Frames it could not take are counted, never dropped silently:
  `stream_lapped_frames` (the reader stalled past the ring), `records_lapped` (time kept, records gone),
  `unreadable_frames` (query results not available at retire).
- **Spike archive**: the game flags a frame whose GPU time (copy + render) is above `k` x the median of the last 64 frames
  and at least `min_ms` above it (1.25 and 0.5 by default; `gpu level N --k K --min-ms M`), and copies it with the up to 6
  normal frames before it into its own ring: 1 048 576 frames and 67 108 864 records (~25 000 spike frames at level 2,
  committed only as far as it was written, 2.5 GB at most). `gpu spikes` reads it at any
  time, so a spike is caught without a watch running; `gpu status` shows the thresholds and counters.

Each report: a summary (`frames`, `ms` p50/p95/p99/max for watches, `spikes`), then one line per spike (the worst
`--worst 5`, or `--frame N`) compared with the 16 nearest normal frames (within 240 frames):

- `items`: passes, dispatches and resyncs that took longer, `excess` = ms over their baseline median; `draws` likewise
  (level 2). Items match by identity and occurrence (`#k`: the k-th time that pass/draw/dispatch ran in the frame).
- Shaders are named from the code at their address while the game runs (type, WAD record, AES hash; `<capture>.names.json`
  keeps them for `report`); `gowscope shader --at ADDR` gives the listing.
- `copy_vs_baseline`: the copy command buffer (mirror, tables, texture uploads) against the baseline.
- `outside_items_vs_baseline`: render time no pass/dispatch/resync covers (barriers, copies between blocks).
- `new_items` / `missing_items`: work the spike ran that its neighbours did not, and the other way round.

`gpu shaders [FILE] [--range A-B [C-D]]` averages the cost of each shader over a span, or ranks what changed between two (an
effect on and off in one capture). Make sure of the state in each span: read the game's flag while capturing.

`frametimes` reads the port's frame recorder (last 65536 frames of any debug run), so a long frame is judged after it
happened: `short_half` against `long_tenth` shows whether the game thread computed (`game_cpu`), slept or waited
(`game_host`, with `long_tenth_longest_host_call`), or the GPU thread was busy (`render`) or waiting (`fence`, `labels`).
`--save` writes the file `tools/framestat` reads, without closing the game. Its frame numbers are the recorder's.

`gpu report [FILE] [--frame N] [--top N]` explains a capture again without the game (default: the latest).
