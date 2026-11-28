// Issue 116: SCR_ChargedPress (0112BCE0), the push kick's charge, once per call with what it decided.
// The state is double-buffered at DAT_014656E0 + idx * 0x28 (idx DAT_014656D4): flags (4 = charge held), charge (s),
// time since the release (s), ratio.
hook(0x0112bce0, {
    onLeave() {
        const actor = G.mainActor();
        if (actor.isNull()) return;
        const state = va(0x014656e0 + (va(0x014656d4).readU32() & 1) * 0x28);
        emit('charge', {
            frame: G.frame(), dt: G.dt().toFixed(5), move: nameOf(G.move(actor)), move_frames: G.moveFrames(actor),
            x: (G.buttons(actor) >> 6) & 1, flags: state.readU32(), charge: state.add(4).readFloat().toFixed(4),
            release: state.add(8).readFloat().toFixed(4), ratio: state.add(12).readFloat().toFixed(4),
        });
    },
});
log('kick: hooked SCR_ChargedPress update');
