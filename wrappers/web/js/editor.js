// The editor on a page's <canvas>: opens the controller's view there and forwards the page's input to it, in CSS
// pixels relative to the canvas, which are the editor's logical pixels.
const mac = /Mac|iPhone|iPad/.test(globalThis.navigator?.platform ?? "");
const modifiers = (e) => ((mac ? e.metaKey : e.ctrlKey) ? 1 : 0) | (e.altKey ? 2 : 0) | (e.shiftKey ? 4 : 0);

let next_id = 0;

// Safari opens a file picker only inside an input event, and the editor asks for one a frame after the press, so a
// request made while a press is held waits for its release.
let presses = 0;
const on_release = [];
globalThis.tinyplug_on_gesture = (f) => (presses > 0 ? on_release.push(f) : f());
const released = () => { if (--presses === 0) for (const f of on_release.splice(0)) f(); };

export const attach_editor = (ctl, canvas) => {
    if (!canvas.id) canvas.id = `tinyplug-editor-${next_id++}`;
    canvas.style.touchAction = "none"; // Drags are the editor's, not the page's scroll.
    const size = ctl.open_view(`#${canvas.id}`);

    // Pressed and not yet released, so a press whose up never comes can be cancelled.
    const held = new Map();
    const pointer = (kind) => (e) => {
        if (kind === 0) {
            canvas.setPointerCapture(e.pointerId);
            if (!held.has(e.pointerId)) ++presses;
            held.set(e.pointerId, e);
        }
        ctl.pointer(kind, e.offsetX, e.offsetY, e.button === 2 ? 2 : 0, e.pointerId, modifiers(e));
        if ((kind === 1 || kind === 5) && held.delete(e.pointerId)) released();
    };
    const cancel = (id) => {
        const e = held.get(id);
        if (!e) return;
        held.delete(id);
        ctl.pointer(5, e.offsetX, e.offsetY, 0, id, 0);
        released();
    };
    const listeners = {
        pointerdown: pointer(0), pointerup: pointer(1), pointermove: pointer(2),
        pointerenter: pointer(3), pointerleave: pointer(4), pointercancel: pointer(5),
        lostpointercapture: (e) => cancel(e.pointerId), // After its up this does nothing; without one it ends the press.
        // The browser decides what a right click is (macOS: on the down, control-click too; Windows: on the up).
        contextmenu: (e) => {
            e.preventDefault();
            ctl.pointer(6, e.offsetX, e.offsetY, 2, e.pointerId ?? 1, modifiers(e));
        },
        wheel: (e) => {
            e.preventDefault();
            const precise = e.deltaMode === 0; // Pixels: a trackpad, or a precise wheel.
            const scale = e.deltaMode === 2 ? 10 : 1; // Pages, roughly.
            ctl.wheel(-e.deltaX * scale, -e.deltaY * scale, precise ? 1 : 0, modifiers(e));
        },
    };
    const cancellable = new Set(["contextmenu", "wheel"]);
    for (const [name, f] of Object.entries(listeners)) canvas.addEventListener(name, f, { passive: !cancellable.has(name) });
    const blur = () => { for (const id of [...held.keys()]) cancel(id); }; // An up can land in another window.
    globalThis.addEventListener?.("blur", blur);

    return {
        size,
        close: () => {
            for (const [name, f] of Object.entries(listeners)) canvas.removeEventListener(name, f);
            globalThis.removeEventListener?.("blur", blur);
            ctl.close_view();
        },
    };
};
