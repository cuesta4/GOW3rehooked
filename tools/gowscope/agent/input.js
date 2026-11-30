'use strict';
// SDL helpers use the port's exports without guest symbols or offsets.
const SDL = (() => {
    const resolve = (name, result, args) => {
        const addr = Process.mainModule.findExportByName('gow3_input_' + name);
        if (!addr) throw new Error('this gow3 build has no SDL input bridge; rebuild the port');
        return new NativeFunction(addr, result, args);
    };
    const check = error => { if (!error.isNull()) throw new Error(error.readCString() || 'SDL input failed'); };
    let windowFn, keyFn, padFn, release;
    const windowId = () => (windowFn ??= resolve('window', 'uint', []))();
    const key = (name, down) => check((keyFn ??= resolve('key', 'pointer', ['pointer', 'int']))(
        Memory.allocUtf8String(name), down));
    const pad = (buttons, sticks, triggers) => check((padFn ??= resolve('pad', 'pointer', ['uint', 'uint', 'uint']))(
        buttons, sticks, triggers));
    const reset = () => {
        if (release) {
            release();
            release = null;
        }
    };
    const sleep = ms => new Promise(done => setTimeout(done, ms));
    // SDL_GamepadButton values, with the two analog triggers carried separately.
    const buttons = {cross: 0, x: 0, circle: 1, square: 2, triangle: 3, back: 4, select: 4,
        guide: 5, start: 6, options: 6, l3: 7, r3: 8, l1: 9, r1: 10, up: 11, down: 12, left: 13, right: 14, touchpad: 20};
    const axes = ['lx', 'ly', 'rx', 'ry'];
    const keyAliases = {esc: 'Escape', enter: 'Return', pgup: 'PageUp', pgdn: 'PageDown',
        'page up': 'PageUp', 'page down': 'PageDown'};
    function padStep(step) {
        let mask = 0, triggers = 0;
        const sticks = [128, 128, 128, 128];
        for (const part of step.toLowerCase().split('+')) {
            if (part === 'none') continue;
            if (Object.hasOwn(buttons, part)) mask |= 1 << buttons[part];
            else if (part === 'l2' || part === 'r2') triggers |= part === 'l2' ? 1 : 2;
            else {
                const [name, value, extra] = part.split('='), axis = axes.indexOf(name), n = Number(value);
                if (axis < 0 || !value || extra !== undefined || !Number.isInteger(n) || n < 0 || n > 255)
                    throw new Error(`invalid pad input '${part}'; use buttons joined by +, lx/ly/rx/ry=0..255, or none`);
                sticks[axis] = n;
            }
        }
        return [mask, sticks.reduce((packed, v, i) => packed | v << (8 * i), 0) >>> 0, triggers, step];
    }

    async function sequence(steps, hold, gap, timeout, press, row) {
        const window = windowId();
        if (!window) throw new Error('the SDL game window is not ready');
        if (release) throw new Error('another SDL input sequence is active in this script');
        const deadline = Date.now() + timeout;
        const wait = async ms => {
            const remaining = deadline - Date.now();
            if (remaining <= 0) throw new Error('SDL input sequence timed out');
            if (ms) await sleep(Math.min(ms, remaining));
            if (Date.now() >= deadline) throw new Error('SDL input sequence timed out');
        };
        const rows = [];
        try {
            for (const step of steps) {
                await wait(0);
                release = () => press(step, false);
                press(step, true);
                await wait(hold);
                reset();
                await wait(gap);
                rows.push({pid: Process.id, sdl_window_id: window, ...row(step)});
            }
            return rows;
        } finally {
            reset();
        }
    }

    return {
        windowId, reset,
        async keys(steps, hold = 60, gap = 100, timeout = 30000) {
            const keys = steps.map(name => {
                const alias = name.toLowerCase();
                return [alias === 'none' ? alias : Object.hasOwn(keyAliases, alias) ? keyAliases[alias] : name, name];
            });
            for (const [name] of keys) if (name !== 'none') key(name, -1);
            return sequence(keys, hold, gap, timeout,
                ([name], down) => { if (name !== 'none') key(name, down ? 1 : 0); },
                ([, step]) => ({step}));
        },
        async pad(steps, hold = 60, gap = 100, timeout = 30000) {
            return sequence(steps.map(padStep), hold, gap, timeout,
                ([buttons, sticks, triggers], down) => down ? pad(buttons, sticks, triggers) : pad(0, 0x80808080, 0),
                ([,,, step]) => ({step}));
        },
    };
})();

rpc.exports.dispose = () => SDL.reset();
