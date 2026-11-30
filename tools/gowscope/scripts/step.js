// Issue 128: the frame step, once per frame. StepFrame (011EF9E0, the port's detour): the TSC at the call (02A77F48), the TSC
// since the last call (02A77F40), the step it chose (013CDCA0 * rate, in nominal frames), and the game thread's
// sceKernelUsleep calls since the last step, and the TSC the game spent waiting for the frame before's GPU label
// (011F07D0's polling loop, accumulated in 02A78098).
// qpc_ns: QueryPerformanceCounter in ns at the step, the clock of the frame recorder (steady_clock) to match its flips.
// STALLS: [seconds after start, ms] the game thread spins once inside StepFrame (an injected hitch); [] for none.
const STALLS = [];
let sleeps = 0, mainTid = -1, stalled = '', waited = BigInt(va(0x02a78098).readS64().toString());
const start = Date.now();
const qpcBuf = Memory.alloc(8), qpc = new NativeFunction(Process.getModuleByName('kernel32.dll').getExportByName('QueryPerformanceCounter'), 'int', ['pointer']);
const qpcFreq = (() => { const b = Memory.alloc(8); new NativeFunction(Process.getModuleByName('kernel32.dll').getExportByName('QueryPerformanceFrequency'), 'int', ['pointer'])(b); return BigInt(b.readU64().toString()); })();
const qpcNs = () => (qpc(qpcBuf), BigInt(qpcBuf.readU64().toString()) * 1000000000n / qpcFreq).toString();
Interceptor.attach(va(0x014092a8).readPointer(), { onEnter() { if (Process.getCurrentThreadId() === mainTid) ++sleeps; } });
hookx(0x011ef9e0, {
    onLeave() {
        mainTid = Process.getCurrentThreadId();
        emit('step', {
            frame: G.frame(), qpc_ns: qpcNs(), at: va(0x02a77f48).readS64().toString(), ticks: va(0x02a77f40).readS64().toString(),
            step: (va(0x013cdca0).readFloat() * va(0x013cdc80).readFloat()).toFixed(4), mode: va(0x013cdcc0).readU32(), sleeps, label_wait: (BigInt(va(0x02a78098).readS64().toString()) - waited).toString(),
            stall: stalled,
        });
        sleeps = 0, stalled = '', waited = BigInt(va(0x02a78098).readS64().toString());
        if (STALLS.length && Date.now() - start >= STALLS[0][0] * 1000) {
            const ms = STALLS.shift()[1], end = Date.now() + ms;
            while (Date.now() < end) {}
            stalled = ms;
        }
    },
});
log('step: hooked StepFrame and sceKernelUsleep');
