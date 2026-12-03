# Plan: Targets, Tiers and Surfaces (control surfaces, NKS, the MPC format)

> Status: **Groups + Ranking landed (2026-12-03), with CLAP remote controls and the AU overview.** See "Landed" and
> "Decision: build-time emitters" below; Roles, Tier, Pins, skins, AAX and NKS are still design. Written 2026-12-03 from a research session (monorobot). Three pieces, one
> vocabulary: a compile-time **Tier** (how a build computes), a declarative **Surface** (what a user's hands and a
> host's generic views reach), and a new **MPC** format that needs both. Depends on
> [headless-plugin.md](headless-plugin.md) (step one) and the Linux core of [linux-feasibility.md](linux-feasibility.md).

> **MPC facts are superseded by [mpc.md](mpc.md)** (SDK 1.1: instruments are supported, the Q-Links schema is known).
> Phasing agreed 2026-12-03: MPC first (mpc.md P0–P2), then Groups + Ranking with CLAP remote controls, the AU
> overview and the MPC's knobs / Program Mode Q-Links; VST3 function names dropped; Roles, Tier, Pins, skins, AAX and
> NKS later.

## Landed (2026-12-03)

- **Model:** `<tiny_core/surface.hpp>` (+ `source/surface.cpp`), namespace `tiny::surface`: `Param` (any `Address`
  enum, so a deleted one fails to compile), `Group`, `Spec{groups, ranking}`, `Shape{lines, per_line, max_pages,
  direction}`, `Page{name, section, rows, cols, cells}`; `flow`, `overview`, `from_tree`, `validate`, `preview`;
  `shapes::clap_remote` (1×8) and `shapes::mpc_qlinks` (4×4 by columns). Tests: `tests/surface_test.cpp`, the
  Doctor Vibe groups among them.
- **Discovery:** optional `source/models/surface.hpp` declaring `models::Surface` with `static auto build() ->
  surface::Spec` (generated `TINY_HAS_SURFACE`, `has_surface`). `User_surface = surface::Infos<...>` always exists:
  without a model it is `from_tree` (one group per tree group holding host-visible parameters, the root's "Main").
  An invalid model is printed, replaced by the tree's, and fails the contract checks; it never reaches a host.
- **Emitters:** CLAP `remote-controls` (pages of 8 from the flow, page and section names from the groups, blanks
  `CLAP_INVALID_ID`); AUv2 `kAudioUnitProperty_ParametersForOverview` (everything, best first: ausdk hands the host
  its prefix); AUv3 `parametersForOverviewWithCount:`. Overview = the ranking, then the flow's order.
- **Checks:** `<Base>_contract_checks` checks the surface is valid; `--surface` prints the CLAP pages, the Q-Links
  grid and the overview. The CLAP and AUv2 fake hosts check every id is a parameter (and the AUv2 prefix).
- **Example:** SineSynth's `models/surface.hpp` (Envelope, Voice; ranked Level, Attack, Release, Vibrato).
- **Not yet:** the `overview(count)` and `layout(kind, shape)` hooks (the default is a prefix, which is all AUv2 can
  express anyway); the AUv3 fake host doesn't query the overview; compound cells (rule 5).

## Decision: build-time emitters (decided 2026-12-03: a native tool)

**Decided:** a per-plug-in native tool, `<Base>_tool` ([tools/plugin_tool](../tools/plugin_tool/)), with
subcommands (`surface`, `mpc`); a cross tree builds it in a native, headless sub-build (Zig for the build machine
if there's no compiler: `TINY_MPC_TOOLS_WITH_ZIG`). Landed: `mpc` writes `plugin.json` with the MPC Sample's knobs
(the ranking, else the overview) and `version.xml`. Folding `pagetable_manifest` and the two preset exporters into it
is *deferred* (Ryan, 2026-12-03). **Skins (landed):** the tool writes a `ui.json` from the flow
(`shapes::mpc_qlinks`) and inMusic's `gen_ui.py` turns it into `TUI.json` + `Q-Links.json` with their kit art;
Program Mode Q-Links are the overview. Authors may pass their own `ui.json` or a finished skin folder instead.

The options as written up before the decision:

The MPC's `knobs` / `shiftKnobs` (plugin.json) and `Q-Links.json` are files, written while packaging, but the
`mpc-*` trees are cross-compiled and can't run the plug-in's code to ask its surface. Options:

1. **Checked-in export** *(recommended)*: `<Base>_contract_checks --write-surface` writes `surface/surface.json`
   (and the ASCII preview) beside the plug-in, as `presets/out` holds exported presets; `make_mpc_plugin` reads it
   with `string(JSON)` at configure; the contract checks fail when it's stale. A diff in review; also AAX's and NKS's
   input later.
2. **The native tree assembles the folder**: the macOS tree's tool writes plugin.json and the skins into
   `TINY_MPC_OUTPUT_DIR`; the cross trees only drop the `.so`. No checked-in file, but a device build needs a desktop
   build first.
3. **A host-compiled tool inside the cross tree** (Zig targeting the build machine): self-contained, but a second
   toolchain per tree for little gain.

## Why

Four requests turned out to be one:

- **Akai MPC plug-ins.** MPC OS 3.10.1 (12 Nov 2026) loads third-party plug-ins on standalone MPCs and Force, through
  inMusic's MIT [mpc-plugin-builder-sdk](https://github.com/inmusic-software/mpc-plugin-builder-sdk). No plug-in UI
  code runs there: the screen is a JSON skin, the 16 Q-Links a JSON map, MPC Sample has 3 knobs + 3 on SHIFT. The
  hardware is "10–40× slower than a laptop", so a product may want a cheaper algorithm.
- **Maschine / NKS.** A Doctor Vibe user: Maschine pages the automatable params in registration order, 8 per page,
  so a 7-param section pulls the next section's on/off onto its 8th knob. Parameter order can't express a blank
  knob; an NKS controller map can. He also asked for NKS presets.
- **AAX page tables.** [tools/pagetables](../tools/pagetables/README.md) pours params in address order into every
  layout: no grouping, no blanks, a manual three-step regenerate.
- **CLAP remote controls and AUv3's overview** — both unimplemented, both the same question.

## Vocabulary

| Term | Means | Declared by | Fixed when |
|---|---|---|---|
| **Target** | A named build: Format + Tier + facts (fixed rate, has editor) | CMake (`mpc`, `clap_light`, …) | build |
| **Format** | The binary interface: VST3, CLAP, AU, AAX, web, MPC | exists | build |
| **Tier** | Compute budget: `Full` / `Light`. "Quality chosen at build time" | the Target | compile time |
| **Surface** | The product's declaration of what's reachable: Groups, Ranking, Roles, Pins | product model | data |
| **Kind** | One concrete thing a host asks the Surface for (`Clap_remote`, `Aax_av48`, `Mpc_qlinks`, …) | TinyPlug | — |
| **Shape** | A Kind's grid: rows × cols, cell slots, page limit, line direction | TinyPlug, per Kind | — |
| **Pin** | A param's fixed value where it can't be reached or afforded, conditioned on a Target fact | Surface | applied on load |

One sentence: **a Target fixes the Tier; hosts ask for Kinds; the product answers with DSP for the Tier and a
Surface for the Kinds; Pins cover the gaps.**

## Part 1 — Tier

The generated `<tiny_plugin.hpp>` already carries `has_editor`. Beside it:

```cpp
namespace tiny::target {
    enum class Tier { Full, Light };
    inline constexpr auto tier       = Tier::Full;  // TINY_TIER=light
    inline constexpr auto fixed_rate = 0.0;         // 0: the host decides; the MPC target sets 44100
}
#define TINY_TIER_LIGHT 0  // for #if around includes and intrinsics only
```

- **Independent of format.** `TINY_TIER=light` builds a light CLAP / VST3 on the desk, for A/B listening and the
  checks without hardware. The MPC target defaults to `light`.
- **One processor.** The product's DSP takes the tier as a template parameter and gates members and paths with
  `std::conditional_t` / `[[no_unique_address]]` / `if constexpr`:

  ```cpp
  template <tiny::target::Tier T> class Vs_comp {
      static constexpr auto light = T == tiny::target::Tier::Light;
      [[no_unique_address]] std::conditional_t<light, Empty, Hq_engine> _hq{};
      // …
  };
  using Eff = Mr_adapter<vsc::Vs_comp<tiny::target::tier>>;  // processor.hpp
  ```

- **Rules.** The same params in every tier (Light may ignore one, never drop or add one), so presets, state and ids
  move freely. Branch on capability (`light`, `fixed_rate`), never on format. A client logs Light as a model
  deviation and checks both tiers (contract checks + a Light-vs-Full render on program).

## Part 2 — Surface

The formats ask three different questions:

| Question | Asked by | Answer |
|---|---|---|
| **Ranking:** "your N most important params" | AUv3 `parametersForOverviewWithCount:` (bridged to AU v2 `kAudioUnitProperty_ParametersForOverview`), MPC Sample's 3 + 3 | an ordered list, **chosen per N** |
| **Pages:** "fill this grid, page after page" | CLAP remote controls (pages of 8, section + page name, `is_for_preset`), NKS (pages of 8, named), MPC Q-Links (banks of 4) and screen tabs, AAX generic tables (Av18 1×8, Av81 8×1, Av48 4×8 ≤ 2 pages, Av46 4×6, BkSF / BkCS / PcTL / … linear, PgTL 1) | Groups, flowed into a Shape |
| **Roles:** "which param *is* the threshold / dry-wet / low-latency switch" | AAX center section (`DgCP`, `DgGT`, `DgEQ`: fixed slots, one page, "do not assign a parameter that does not match"), VST3 `IParameterFunctionName` (`DryWetMix`, `LowLatencyMode`, `Comp:GainReduction`, …) | a tag per param |

### Authoring

An optional `models/surface.hpp`, detected like `worker.hpp` / `editor.hpp`; typed on `Params::Address`, so a typo
or a deleted param fails to compile.

```cpp
struct Surface {
    static auto build() -> surface::Spec
    {
        using enum Params::Address;
        using namespace surface;
        return {
            .groups = {   // ordered; the flow keeps each together
                {.name = "Vinyl",       .params = {vin_enabled, vin_bandwidth, vin_noise, /* … */}},
                {.name = "ADC/DAC",     .params = {adc_enabled, adc_sample_rate, /* … */}},
                {.name = "Mix Slammer", .params = {cmp_enabled, cmp_amount, /* … */}},
                {.name = "Global",      .params = {glb_enabled, glb_output, glb_mix, glb_morph}},
            },
            .ranking = {glb_mix, glb_morph, cmp_amount, vin_noise, adc_drive, glb_output},
            .roles   = {{glb_mix, Role::Dry_wet}, {glb_quality, Role::Low_latency}, {glb_output, Role::Output_gain}},
            .pins    = {{glb_quality, Quality::Standard, When::Light},
                        {io_link, false, When::No_editor}},
        };
    }

    // Optional. The N most important, chosen for N (one param may be the best single control, a different four
    // the best set of four). Default: the first N of .ranking, then the flow's first page.
    static auto overview(std::size_t count) -> std::vector<Params::Address>;

    // Optional. A hand layout for one Kind; nullopt takes the flow's.
    static auto layout(surface::Kind kind, const surface::Shape& shape) -> std::optional<surface::Layout>;
};
```

Both hooks are detected with a `requires` check, as other optional client members are. Most products write
neither.

### The flow (Groups → any Shape)

The AAX page-table guide's rules ("Plug-In Page Table Guidelines"), as an algorithm:

1. Fill left to right, top to bottom (the Shape names its line direction: MPC banks run by column).
2. A group starts at the start of a line.
3. A group that fits within a line is never split across lines; one that fits on a page is never split across
   pages. Pad with blanks.
4. A group larger than a page continues on the next page, named "Vinyl 2".
5. Compound cells: a discrete param also takes the cell's In switch where the cell has one (EUCON convention);
   a knob/shift Shape (MPC Sample) fills layer 1, then layer 2.
6. Within a group, order is the author's. Convention, from the user report: a section's on/off first.

The Doctor Vibe case, from its existing groups, with no hand layout:

| Shape | Result |
|---|---|
| CLAP / NKS, 1×8 | Vinyl 8 · ADC/DAC 7 + blank · Slammer 8 · Global 4 + blanks |
| MPC Q-Links, 4×4, banks of 4 | p1: Vinyl in lines 1–2, ADC/DAC in lines 3–4 · p2: Slammer, Global |
| AAX Av48, 4×8 | one page, one group per row |

Ranked Kinds (`Overview`, `Compact`) take `overview(n)`, not the flow. Role Kinds (`Aax_dyn`, `Aax_gate`, `Aax_eq`,
VST3 function names) take `.roles` only: a role the device lacks stays blank, as Avid asks.

### Kinds and emitters

| Kind | Shape | Emitted | When |
|---|---|---|---|
| `Overview` | ranked, N from host | AUv3 / AU v2 overview | run time |
| `Compact` | 1×3, 2 layers (SHIFT) | MPC Sample `knobs` / `shiftKnobs` in `plugin.json` | build |
| `Clap_remote` | 1×8, sections | CLAP `remote-controls` `count` / `get` | run time |
| `Nks` | 1×8, named pages | NICA chunk in each NKS preset file | build |
| `Mpc_qlinks` | 4×4, banks of 4 | `Plugin Skins/Q-Links.json` | build |
| `Mpc_screen` | tabs | `Plugin Skins/TUI.json` (Part 3) | build |
| `Aax_av18` / `av81` / `av48` / `av46` / linear / `PgTL` | per AAX type | `*Pages.xml` into the bundle | build |
| `Aax_dyn` / `Aax_gate` / `Aax_eq` | role slots | `DgCP` / `DgGT` / `DgEQ` in `*Pages.xml` | build |
| `Vst3_function` | roles | `IParameterFunctionName` | run time |

- **Build-time** emitters run in a tool executable that links the plug-in library, as `pagetable_manifest` does
  today, generalised. The AAX XML is written at build time into the bundle (never stale, no manual step); the
  format-specific rules stay inside the emitter (PgTL in registration order with Master Bypass first, `FirstPg`,
  Av48 ≤ 2 pages and replicated in Av81, every cell with an In/Sel also has a knob).
- **Run-time** answers are built once on the main thread and cached.
- **Preview.** The tool also prints every Kind as ASCII. Checked in beside the plug-in, a param change shows as a
  diff; it's also what you send a user like the Doctor Vibe reporter.

### Pins

Applied by the wrapper after any state or preset load (so a desktop preset saved in HQ plays SQ on the MPC), and
at construction. `When` is a Target fact: `Light`, `No_editor`, `Fixed_rate`. A Full desktop build with an
editor applies none.

## Part 3 — The MPC format

Facts from the SDK docs (host-contract, building, plugin-folder-format, ui-reference, knob-fx, troubleshooting):

- **Binary:** Linux ELF `.so` exporting only `VSTPluginMain`, a clean-room VST 2.4 ABI (`mpc_vst2_abi.h`, MIT, no
  Steinberg code). `processReplacing` only, float. Host vendor "MPC 3". Writes **param 0** to 1.0/0.0 and back on
  every prepare: index 0 must be harmless. Program 0 selected after load.
- **Targets:** arm32 `arm-linux-gnueabihf`, `-mcpu=cortex-a17`, hard-float NEON (MPC X / X SE / Live / Live II /
  One / One+ / Key 61 / Key 37 / Force) and arm64 `aarch64-linux-gnu`, `-mcpu=cortex-a55` (Live III, XL, MPC
  Sample). One arm64 `.so` serves both the screen MPCs and MPC Sample, so Kinds are chosen at run time.
- **Toolchain:** any. Their `build.py` defaults to `zig c++` pinned to glibc 2.31; GCC cross compilers on Debian 12 /
  Ubuntu ≤ 24.04, or their Docker image, also work. What the validator checks: the ELF class, `VSTPluginMain`
  exported, deps limited to libc/libm/pthread/dl/rt/libgcc_s, glibc symbols ≤ 2.39, GLIBCXX ≤ 3.4.32;
  static libstdc++, `-fvisibility=hidden` + a version script. We'd write CMake toolchain files.
- **Audio:** 44.1 kHz fixed; block sizes 32–512 by user preference; effects 2-in / 2-out, no MIDI.
- **State:** opaque chunk (TinyPlug's state blob) or per param. `name`, `uid` and param ids must never change.
- **UI:** none from code. `TUI.json`: 1280×800 screen, tabs 1280×628 from y = 110, explicit-bounds stock widgets
  (Knob, Slider, Button, Label, Image, ComboBox, Meter, XYPad, Envelope, overlays), PNG/JPEG, film-strip knobs, fonts
  limited to Titillium Web / Roboto / Nexa. No skins: 16 sliders per page.
- **Install / distribution:** a folder `<Maker> - VST - <Name>/` (`plugin.json`, `version.xml` with `uiversion`
  0.1.0.0, `VST/<slug>-arm32.so` / `-arm64.so`, `Plugin Skins/`) copied into `VST2 Plugins` on USB / SD / internal.
  No store, no signing, no licence hooks. Users enable Preferences → Enhancements (Beta) → External Plugin Support.

TinyPlug work:

1. **Linux, headless.** A `__linux__` branch in `platform_defs.hpp`; the headless build from
   [headless-plugin.md](headless-plugin.md); toolchain files for both ARM targets.
2. **`wrappers/mpc`.** The VST2 dispatcher over their header: normalised params (as VST3 does), a dummy param at
   index 0, chunk state, Pins after load, latency reported (whether the MPC compensates is unknown).
3. **`make_mpc_plugin()`.** Builds both `.so`, writes `plugin.json` (`uid` from `TINY_PLUGIN_CODE`, `kind`, `knobs`
   from `Compact`), `version.xml`, the Surface's JSON, and the zip. `TINY_TIER` defaults to `light`,
   `fixed_rate` to 44100.
4. **Skins.** A generated `TUI.json`: each Surface page laid out as a row of stock knobs over a background, with art
   (backgrounds, film strips, baked labels in the brand's fonts) rendered at build time by the product's own drawing
   code through the snapshot tooling. A hand layout per product can replace it later. Live text uses the MPC's fonts.

Editor-side behaviour doesn't exist on the MPC (A/B, preset browser, any UI-side link): Pin it or move it into the
processor.

## Order of work

1. **Headless** ([headless-plugin.md](headless-plugin.md)): the link-time half.
2. **Surface model + flow + ASCII preview**, with tests on the Doctor Vibe and VS Comp groups.
3. **Run-time emitters:** CLAP remote controls, AUv3 overview, VST3 function names. Cheap, testable in fake hosts.
4. **AAX emitter**, replacing `tools/pagetables` (the legacy-ID refusal stays).
5. **Tier**: the generated constants, `TINY_TIER`, a light build of one example.
6. **MPC**: Linux headless, toolchains, wrapper, `make_mpc_plugin`, then skins. Measure CPU on one product
   (arm64 first) before building the skin generator.
7. **NKS**, once NI's terms are known.

## Open

- **NKS access and format.** NI says partnership is free; the SDK, its licence, the NICA layout (community notes: a
  RIFF of NISI / NICA / PLID / PCHK, the first three MessagePack, PCHK the plug-in state), sections and NKS2 extras
  all need confirming with NI. Unverified.
- **MPC Q-Links schema** and bank direction (the `ui-reference.md` section 8 wasn't read in full); the full widget
  list; whether the MPC compensates reported latency; `faq-and-legal.md` for commercial terms and naming "MPC".
- **Names by length.** AAX `ControlNameVariations` wants several short names; the MPC ~12 characters. Likely a
  `short_names` on the param Spec, next to this.
- **Formats without pages** (VST3 generic, Maschine without NKS) follow registration order. Whether registration
  order should follow the Surface (ids unchanged) is open; AAX's PgTL needs registration order either way.
- **Doctor Vibe** is on TinyPlug 0.4; it gets this with its port, or a backport.

## Sources

- inMusic SDK: [repo](https://github.com/inmusic-software/mpc-plugin-builder-sdk),
  [building.md](https://github.com/inmusic-software/mpc-plugin-builder-sdk/blob/main/docs/building.md),
  [knob-fx.md](https://github.com/inmusic-software/mpc-plugin-builder-sdk/blob/main/docs/knob-fx.md),
  [ui-reference.md](https://github.com/inmusic-software/mpc-plugin-builder-sdk/blob/main/docs/ui-reference.md)
- AAX: `tiny_deps/third_party/aax-sdk/Documentation/Doxygen/dox/AAX_Page_Table_Guide.doxygen`
- CLAP: `tiny_deps/third_party/clap/include/clap/ext/remote-controls.h`
- VST3: `tiny_deps/third_party/vst3sdk/pluginterfaces/vst/ivstparameterfunctionname.h`
- Apple: `AudioToolbox/AUAudioUnit.h` (`parametersForOverviewWithCount:`), `AudioUnitProperties.h`
  (`kAudioUnitProperty_ParametersForOverview`)
- NKS: [NI developers](https://www.native-instruments.com/en/specials/komplete/this-is-nks/developers/),
  [nks-presets-collection](https://github.com/jhorology/nks-presets-collection) (community, file layout)
