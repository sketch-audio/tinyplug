# Plan: the MPC format

> Status: **P0–P2 landed on the `mpc` branch** (tinyplug and tiny_deps), 2026-12-03. Every demo builds for both ARM
> targets and passes validate.py, `mpc_host_sim` and our `mpc_host` (tsan and asan). Next: the Surface work (Knob FX
> `knobs` in `plugin.json`, the one validate.py warning every effect has), then hardware (see "Open on hardware").
> **Update:** the knobs landed with `<Base>_tool` (surfaces.md, "Decision: build-time emitters"); every demo's folder
> passes validate.py with no errors. **Skins landed too:** an author's own (`SKINS`), inMusic's ui.json (`UI`), or
> generated from the surface through their gen_ui.py; every demo ships a generated screen that validate.py passes.
> Open: page names past 8 characters (a group short name, with "Names by length" in surfaces.md); art from the
> product's own drawing code (Part 3, item 4 of surfaces.md) waits for a real product.

## Open on hardware

- **Latency:** does the MPC compensate `initialDelay`, and does it re-read it after `audioMasterIOChanged`?
- **Reproducible bounces:** the MPC sends nothing at a locate, so a take is a fresh start only after a prepare.
  `mpc_host` checks that case. Whether play, locate or an export prepares is unmeasured; if they don't, a
  position-jump restart in `Stream_sync` (MPC only) is the candidate.
- **CPU** on the A17 and A55, and Q-Link feel.
> The Surface work ([surfaces.md](surfaces.md)) follows: the MPC loads a plug-in without it.

## What the MPC is

inMusic's [mpc-plugin-builder-sdk](https://github.com/inmusic-software/mpc-plugin-builder-sdk) (MIT; tiny_deps pins
commit `c2a720c`, SDK 1.1). MPC OS 3.10.1+ loads a Linux ELF `.so` exporting only `VSTPluginMain`, a clean-room VST 2.4
ABI (`mpc_vst2_abi.h`). Its `docs/host-contract.md` is the spec; the facts that shape the wrapper:

- **Binaries:** arm64 (`aarch64-linux-gnu`, Cortex-A55: Live III, XL, MPC Sample) and arm32 (`arm-linux-gnueabihf`,
  Cortex-A17, NEON: X, X SE, Live, Live II, One, One+, Key 61/37, Force). glibc ≤ 2.39 (we pin 2.31), C++ runtime
  static, deps only libc/libm/pthread/dl/rt/libgcc_s.
- **Audio:** 44.1 kHz fixed; float, `processReplacing` only, **in place** (input and output share memory);
  announced block ≥ 128, delivered 32–512 (any count up to the announced one).
- **Instruments are supported** (screen MPCs): sample-accurate MIDI in. Effects get no MIDI; MIDI out is discarded.
  MPC Sample loads effects only, as Knob FX (3 + 3 knobs from `plugin.json`).
- **Threads:** screen/knob parameter writes arrive on the audio thread between blocks; project/preset load and
  automation writes from the UI thread *while process runs*; chunk save/load, name/text queries and lifecycle on the
  UI thread, concurrent with process. No editor, no idle we can count on, no main thread to deliver to.
- **Load:** `open` twice; program 0 selected; program names read; latency (`initialDelay`) read. **Every prepare**
  (`mainsChanged(1)` after rate/block changes and resumes) nudges param 0 to 1.0 or 0.0 and straight back.
- **State:** opaque chunk (we have one), saved in projects and `.xpl` presets; program number saved too.
  Default values are never read; the UI's reset goes to 0 unless a skin says otherwise.
- **UI:** none from code. Without skins, pages of 16 sliders. Skins: `Plugin Skins/TUI.json` + `Q-Links.json`
  (`docs/ui-reference.md`; Q-Links §8 has the schema, bank directions, variant files like `Q-Links - 8by1.json`).
- **Folder:** `<Maker> - VST - <Name>/` with `plugin.json`, `version.xml`, `VST/<slug>-arm32.so` / `-arm64.so`,
  `Plugin Skins/`, `Content/`. Names must equal what the binary reports.

## Landed: P0 (tiny_deps) and P1 (Linux core, headless trees)

- `./setup.sh --include-mpc`: Zig 0.17.1 (checksum per host) in `third_party/zig`, the SDK in `third_party/mpc-sdk`.
- `cmake/toolchains/mpc-arm64.cmake` / `mpc-arm32.cmake` (+ `zig.cmake`, wrappers in `zig/`, `.cmd` for Windows):
  compiler identity only. Zig's libc++ is static by default; a test `.so` passes the SDK's ELF checks.
- `setup_mpc()`: `tiny::mpc_abi` (the ABI header), `mpc_host_sim` (EXCLUDE_FROM_ALL, build machine only),
  `TINY_MPC_VALIDATE` (validate.py). Skia, AAX and VST3 set nothing up on Linux.
- tinyplug: `TINY_PLATFORM_LINUX`; an arm32 `Denormal_guard` (FPSCR.FZ); `TINY_HEADLESS` trees (no tiny_platform,
  tiny_text, tiny_ui; editor → `edit::None`; AAX/CLAP/VST3 skip); `tiny_add_editor` in every example and the
  template; presets `mpc-arm64` / `mpc-arm32` build tiny_core and every example's `_lib` for both ARM targets.
- `Relay` has no Linux implementation on purpose (see below).

## Testing without hardware

1. **`mpc_host_sim`** (inMusic's): loads a native build of the same wrapper (`.dylib` here) and drives the MPC's
   exact sequence: double open, the param-0 nudge, in-place render, 128 announced / 32 delivered, random param
   sweep with read-back, chunk round-trip and a garbage chunk, all-notes-off. A CTest per demo.
2. **Our fake MPC host** in `tests/hosts/`, so the restart/bounce scenarios and tsan/asan cover it like every format.
3. **validate.py** on the ARM folder: ELF class, exports, deps, glibc, `plugin.json` vs the binary (`params.json`
   from `mpc_host_sim dump` on the native build).
4. Optional: an arm64 Linux VM (UTM/Lima) running a Linux `host_sim` against the real arm64 `.so`.
5. Hardware only for CPU, skins and Q-Link feel.

## P2: `wrappers/mpc` and `make_mpc_plugin`

- **Dispatcher** over `mpc_vst2_abi.h`: one class, no SDK framework code. Builds in any tree: a native `.dylib` in
  desktop trees (tests only, not installed), the `.so` in the `mpc-*` trees.
- **Parameters** in address order (append-only, as AUv2's fallback). VST2's 0…1 is knob space for every semantics
  (`params::knob_to_plain` to the kernel), as VST3's normalized values are. Names/text through `params::to_text`.
  Hidden params keep their index (VST2 can't hide).
- **Writes from two threads** (audio between blocks, UI during process) land in a `Change_set` drained at the top
  of the block. That also answers the **param-0 nudge**: set-to-1-and-back between two blocks coalesces to "no
  change", so the processor never sees it, and no dummy param is needed. host_sim checks it.
- **Stream:** `mainsChanged(1)` / `startProcess` → `Stream_sync` restart; `Denormal_guard` per block; in-place safe
  (read all of a frame's input before writing it).
- **Latency:** `initialDelay` + `audioMasterIOChanged`; whether the MPC compensates is unknown (measure on hardware).
- **State:** our chunk; programs = the plug-in's factory presets (see "Decisions" 1).
- **Off-main:** no main thread to deliver to, so no `Relay`, no `Pending_load`: a chunk load applies on the UI
  thread it arrives on, through the same staging the processor already reads at the top of a block. Confirm in P2.
- **Packaging (`make_mpc_plugin`)**: post-link `-Wl,-s` (Zig emits debug info even at -O2), version script exporting
  `VSTPluginMain`, `-fvisibility=hidden`; `plugin.json` (`uid` from `TINY_PLUGIN_CODE`, `kind` from the
  capabilities), `version.xml`. Two arch trees, one folder: a workflow preset `mpc` builds arm64 and arm32, then a
  package step assembles the folder and zip.
- **Demos:** gain_demo (effect), sine_synth (instrument).

## Decisions (2026-12-03: 1 accepted, part of P2; 2 deferred)

1. **Presets in the binary.** *Accepted.* The MPC lists only built-in programs (`.xpl` files are tied to a device path).
   Today presets are copied into bundles (`TINY_NATIVE_PRESETS_DIR`, `copy_presets` per wrapper) and StateDemo
   hand-rolls an embedded list in its CMakeLists. Proposal: one `tiny_add_presets(<target> DIR presets FILES ...)`
   that records the list once, copies into bundles where a format browses files, and generates an embedded table
   (`<embedded/presets.hpp>`) a wrapper or editor can read. The MPC uses the table; StateDemo's hand-rolled list goes.
2. **One `tiny_plugin()` call.** *Deferred: a nicety, no functional change.* Each example's CMakeLists is ~80 lines of the same properties, sources,
   `configure_*`, includes and links. A single function (properties as keywords, `SOURCES`, `EDITOR_SOURCES`,
   `LINK`, `FORMATS`) would make it ~25 and let the tree decide which formats and whether an editor build.
   Additive (the long form keeps working); larger scope, so not started.
