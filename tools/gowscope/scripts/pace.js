// Issue 128: what holds each frame of the game thread, in the game's TSC (sceKernelReadTsc), one row per frame:
//   copy   RunFrame (011EA670, the port's detour) entry -> FlipArenas (011F0F00, early in the original): GpuThread::AwaitCopies
//   label  011F07D0, the wait for the frame before's GPU label (polls 02A780A4 - 1 against [024B92F0] with usleep(30))
//   cycle  RunFrame entry to the next one; work = cycle - copy - label
//   step   the step StepFrame chose (013CDCA0 * rate), sleeps the game thread's sceKernelUsleep calls
const tsc = new NativeFunction(va(0x01409190).readPointer(), 'uint64', []);
const now = () => Number(tsc());
let mainTid = -1, enter = 0, copy = 0, label = 0, labelStart = 0, sleeps = 0, armed = false, step = 0, lastEnter = 0;
Interceptor.attach(va(0x014092a8).readPointer(), { onEnter() { if (Process.getCurrentThreadId() === mainTid) ++sleeps; } });
hookx(0x011ea670, {
    onEnter() {
        const t = now();
        if (lastEnter)
            emit('pace', { frame: G.frame(), cycle: t - lastEnter, copy, label, step: step.toFixed(4), sleeps });
        mainTid = Process.getCurrentThreadId();
        lastEnter = enter = t, copy = label = sleeps = 0, armed = true;
    },
});
hookx(0x011f0f00, { onEnter() { if (armed && Process.getCurrentThreadId() === mainTid) copy = now() - enter, armed = false; } });
hookx(0x011f07d0, {
    onEnter() { labelStart = now(); },
    onLeave() { label += now() - labelStart; },
});
hookx(0x011ef9e0, { onLeave() { step = va(0x013cdca0).readFloat() * va(0x013cdc80).readFloat(); } });
log('pace: hooked RunFrame, FlipArenas, 011F07D0, StepFrame and sceKernelUsleep');
