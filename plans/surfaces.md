# Plan: Surfaces and the MPC, what's next

> Status: **follow-up**, written 2026-12-03 when the MPC format and the first Surface (groups + ranking) landed on
> the `mpc` branch. What's in is described in CLAUDE.md ("`surface::Model`", "MPC") and its history is in git; this
> plan holds only what's left. Deferred to a later session by Ryan: AAX page tables, NKS, and folding the other
> tools into `<Base>_tool`.

## Where it stands

- **Surface:** `models/surface.hpp` declares ordered groups and a ranking. Without one, the tree's groups are used.
  `flow` pours groups into any `Shape`, and `overview(n)` is the ranking, then the flow.
- **Emitters:**
  - CLAP remote controls.
  - The AUv2 and AUv3 overview.
  - The MPC's `plugin.json` knobs (the MPC Sample's 3 + 3).
  - The MPC's screen and Q-Links: `<Base>_tool mpc-ui` feeds inMusic's `gen_ui.py`, and Program Mode follows the
    overview. Authors may pass `UI` or `SKINS` instead.
- **Build-time emitters** live in `<Base>_tool` ([tools/plugin_tool](../tools/plugin_tool/)). A cross tree builds
  it in a native, headless sub-build.
- **MPC:** every demo builds for arm32 and arm64 and passes `validate.py`. The test hosts are `mpc_host_sim` and
  our `mpc_host` (tsan and asan). VST3 function names were dropped.

## 1. AAX page tables from the surface

This replaces [tools/pagetables](../tools/pagetables/README.md), which pours parameters in address order into every
layout, with no groups and no blanks, and takes a manual three-step regenerate.

- **What to build:** a `<Base>_tool aax-pages <file>` that writes `*Pages.xml` into the bundle at build time,
  through `make_aax_plugin`. The checked-in XML and the manual step go.
- **Shapes:**
  - Av18 (1×8), Av81 (8×1), Av48 (4×8, at most 2 pages, replicated in Av81), Av46 (4×6).
  - The linear tables: BkSF, BkCS, PcTL.
  - PgTL, in registration order with Master Bypass first.
- **Format rules stay inside the emitter:** `FirstPg`; every cell with an In/Sel also has a knob; the refusal of
  legacy IDs stays.
- **Compound cells (flow rule 5):** a discrete parameter also takes the cell's In switch where the cell has one
  (EUCON convention).
- **Source:** `tiny_deps/third_party/aax-sdk/Documentation/Doxygen/dox/AAX_Page_Table_Guide.doxygen`.

## 2. Roles

A tag per parameter for Shapes with fixed slots: the AAX center section (`DgCP`, `DgGT`, `DgEQ`, written into the
same `*Pages.xml`). Avid's rule is "do not assign a parameter that does not match", so a role the plug-in lacks
stays blank. It would be a `.roles = {{glb_mix, Role::Dry_wet}, ...}` field on `surface::Spec`, checked by
`validate`. VST3's `IParameterFunctionName` was dropped (2026-12-03); revisit only on a host that reads it.

## 3. One tool

Fold `pagetable_manifest` (or item 1, which replaces it) and the two preset exporters (`.tfx`, `.vstpreset`,
[tools/presets](../tools/presets/)) into `<Base>_tool` subcommands, so a plug-in has one build-time program. This is
deferred (Ryan, 2026-12-03). Do it together with item 1, since that removes the manifest anyway.

## 4. NKS

This waits on Native Instruments. NI says partnership is free; the SDK, its licence, the NICA layout, sections and
NKS2's extras are all unconfirmed.

- **File layout (community notes):** a RIFF of NISI / NICA / PLID / PCHK. The first three are MessagePack; PCHK is
  the plug-in state.
- **Controller map:** the NICA chunk holds pages of 8, named. That is `flow` with `shapes::clap_remote`, so it can
  express the blank knob that registration order can't (the Doctor Vibe report).
- **NKS presets:** written by `<Base>_tool` from the factory presets.
- **Sources:** [NI developers](https://www.native-instruments.com/en/specials/komplete/this-is-nks/developers/) and
  [nks-presets-collection](https://github.com/jhorology/nks-presets-collection).

## 5. Names by length

- **Groups:** a page name joins its groups' names, so "Envelope / Voice" overflows the MPC's tab, and `gen_ui.py`
  warns past 8 characters. A `short_name` on `surface::Group` fixes this.
- **Parameters:** the MPC Sample's knob labels want about 8 characters (AutomationDemo's "Phase Out" draws a
  `validate.py` warning). AAX `ControlNameVariations` wants several lengths. The likely answer is a list of short
  names on `params::Spec`, chosen by length, with today's `short_name` as the first entry.

## 6. Tier and Pins

Design only. Build one when a product's MPC build is too slow; measure CPU on hardware first.

- **Tier:**
  - The generated `target::tier` (`Full` / `Light`), set from `TINY_TIER`, plus `target::fixed_rate`.
  - The MPC target defaults to `Light`, and the same switch makes a light CLAP / VST3 build on the desk.
  - One processor, templated on the tier.
  - Every tier has the same parameters, so presets and state move freely.
  - Branch on capability, never on format.
- **Pins:** a parameter's fixed value under a Target fact (`Light`, `No_editor`, `Fixed_rate`). The wrapper applies
  pins after any load and at construction, so a desktop preset saved in HQ plays SQ on the MPC. A Full desktop
  build with an editor applies none.
- **Behaviour the editor owns:** A/B, preset browsing and linked controls don't exist on the MPC. Pin them or move
  them into the processor.

## 7. MPC

- **Open on hardware:**
  - Does the MPC compensate `initialDelay`, and does it re-read it after `audioMasterIOChanged`?
  - Do play, locate or export prepare? A take is a fresh start only after a prepare, which `mpc_host` checks. If
    they don't, the candidate fix is a restart in `Stream_sync` on a position jump, for the MPC only.
  - CPU on the A17 and the A55.
  - How the Q-Links feel.
  - Whether a generated screen reads well.
- **Package:** one command (a workflow preset) that builds both arch trees, then zips
  `<Company> - VST - <Name>/`.
- **Skin art:** backgrounds and film strips drawn by the product's own code, through snapshot tooling, in place of
  inMusic's kit. This waits for a real product.
- **Untested:**
  - A Windows build host for the cross trees.
  - `TINY_MPC_TOOLS_WITH_ZIG` (native tools with no host compiler).
  - The AUv3 fake host doesn't query the overview.
- **The surface's optional hooks,** if a product needs them:
  - `overview(count)` (a best set chosen per N).
  - `layout(kind, shape)` (a hand layout for one Shape).

## Open

- **Formats without pages** (VST3's generic view, Maschine without NKS) follow registration order. Should
  registration order follow the surface, with ids unchanged? AAX's PgTL needs registration order either way.
- **Doctor Vibe,** whose user reported the Maschine paging, is on 0.4. It gets this with its port
  ([client-port.md](client-port.md)).
