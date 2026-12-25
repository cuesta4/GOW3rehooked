"""CPU side of every frame, live: the port's frame recorder (src/debug/frame_recorder.cpp, any debug run) keeps the last 65536
frames, and gow3_frame_recording hands them over in the format it writes when the game closes (tools/framestat reads it)."""
import collections
import statistics
import struct
import time

from gpuprof import LOCAL, Proc, _pct, ranges

FRAME = struct.Struct('<6Q4fI16f4f9If4x')  # Recorder::Frame: n, submit, captured, start, rendered, processed, game, ms[16], ...
HEADER = struct.Struct('<8s4I4Q')
TORN = 64                                  # oldest frames of a full ring: overwritten while the port copied them
COLUMNS = {                                # ms unless noted, of (frame, the one before)
    'frame': lambda f, p: (f[1] - p[1]) / 1e6,            # submit to submit
    'game_cpu': lambda f, p: f[6],                        # the submitting game thread running
    'game_host': lambda f, p: f[7],                       # ... inside host calls (sleeps and waits included)
    'game_fault': lambda f, p: f[9],                      # ... in the page tracker's write faults
    'queue': lambda f, p: (f[3] - f[2]) / 1e6,            # submitted, waiting for the GPU thread
    'render': lambda f, p: (f[4] - f[3]) / 1e6,           # GPU thread: recording and submitting
    'fence': lambda f, p: f[18],                          # ... of it, waiting for the GPU
    'labels': lambda f, p: f[30],                         # GPU thread: WAIT_REG_MEM on guest labels
    'gpu': lambda f, p: f[23],                            # GPU render time (the frame before)
    'compile_wait': lambda f, p: f[27],
    'draws': lambda f, p: f[38],                          # count
}


def fetch(live):
    addr = live.call('const f = Process.getModuleByName("gow3.exe").findExportByName("gow3_frame_recording"); '
                     'if (!f) throw new Error("this gow3.exe has no gow3_frame_recording export (rebuild with src/debug/frame_recorder.cpp)"); '
                     'return new NativeFunction(f, "pointer", [])().toString();')
    if not int(addr, 16): raise ValueError('the frame recorder runs only in debug runs (gow3.exe --debug)')
    proc = Proc(live.pid)
    try:
        data, size, names, names_size = struct.unpack('<4Q', proc.read(int(addr, 16), 32))
        return proc.read(data, size), proc.read(names, names_size)
    finally:
        proc.close()


def parse(data, names):
    magic, size, _, _, _, count, *_ = HEADER.unpack_from(data)
    if magic != b'GOW3FRM2' or size != FRAME.size: raise ValueError('frame recorder layout changed: update FRAME in frametimes.py')
    frames = list(FRAME.iter_unpack(memoryview(data)[HEADER.size:HEADER.size + count * size]))
    hosts = dict(line.split('\t', 1) for line in names.decode('utf-8', 'replace').splitlines() if '\t' in line)
    hosts = {i: n.partition('&')[2].partition('>')[0].rpartition('::')[2] or n for i, n in hosts.items()}  # the wrapper's argument
    return frames[TORN if count == 65536 else 0:], hosts


def summarize(frames, hosts, lo, hi):
    rows = [(f, {k: c(f, p) for k, c in COLUMNS.items()}) for p, f in zip(frames, frames[1:]) if lo <= f[0] <= hi and f[0] == p[0] + 1]
    if len(rows) < 20: raise ValueError(f'{len(rows)} frames in {lo}-{hi}: the recorder has {frames[0][0]}-{frames[-1][0]}')
    times = sorted(r['frame'] for _, r in rows)
    p50, p90 = _pct(times, .5), _pct(times, .9)
    short, long_ = [x for x in rows if x[1]['frame'] <= p50], [x for x in rows if x[1]['frame'] >= p90]
    mean = lambda part: {k: round(statistics.fmean(r[k] for _, r in part), 3) for k in COLUMNS}
    calls = collections.Counter(hosts.get(str(f[10]), '-') for f, _ in long_)
    return {'frames': f'{rows[0][0][0]}-{rows[-1][0][0]}', 'count': len(rows), 'fps': round(1000 * len(rows) / sum(times), 1),
            'ms': {'p50': round(p50, 3), 'p90': round(p90, 3), 'p95': round(_pct(times, .95), 3), 'p99': round(_pct(times, .99), 3), 'max': round(times[-1], 3)},
            'mean': mean(rows), 'short_half': mean(short), 'long_tenth': mean(long_), 'long_tenth_longest_host_call': dict(calls.most_common(3))}


def cmd_frametimes(a, io, live):
    wanted = ranges(a.range)
    data, names = fetch(live)
    frames, hosts = parse(data, names)
    if len(frames) < 2: raise ValueError('no frames recorded yet')
    if a.save:
        out = LOCAL / 'frames' / f'frames-{time.strftime("%Y%m%d-%H%M%S")}.bin'
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(data)
        out.with_name(out.name + '.hle').write_bytes(names)
        io.json({'saved': str(out), 'read_with': 'tools/framestat/framestat.exe'})
    for lo, hi in wanted or [(max(frames[1][0], frames[-1][0] - a.last + 1), frames[-1][0])]: io.json(summarize(frames, hosts, lo, hi))
