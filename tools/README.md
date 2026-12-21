# tools

Author-facing helper utilities. Each is opt-in — the demo plug-ins don't depend
on any of them.

- **[new_plugin.py](new_plugin.py)** — scaffold a new plug-in (a simple gain
  effect, no worker) from [../template/](../template):

  ```bash
  python3 tools/new_plugin.py "My Plug" --manu Acme --id plg1
  ```

  Generates `examples/<snake_name>/` and appends it to
  [../examples/CMakeLists.txt](../examples/CMakeLists.txt).

- **[presets/](presets/)** — build a per-plugin executable that turns the plug-in's JSON presets
  into factory preset files: `make_tfx_exporter` (AAX `.tfx`) and `make_vstpreset_exporter` (VST3
  `.vstpreset`) in [presets/make_preset_exporters.cmake](presets/make_preset_exporters.cmake). They write
  with the wrappers' own chunk writers, plus the preset's name (`"name"`, else the file name) as a framework
  key, so a host's load reports a preset. Round trips are tested (tests/fixtures).

- **[plugin_tool/](plugin_tool/)** — `<Base>_tool`, a per-plugin executable for the build machine that writes
  what a format needs as files, from the plug-in's models (`make_plugin_tool`). `surface` prints the surface's
  grids; `mpc <folder>` writes the MPC folder's `plugin.json` (with the MPC Sample's knobs) and `version.xml`; `mpc-params`,
  `mpc-ui` and `mpc-program` feed inMusic's `gen_ui.py` the generated screen; `mpc-install` writes the user's
  INSTALL.txt.
  `make_mpc_plugin` builds it in a native tree; a cross-compiled `mpc-*` tree builds it natively in a sub-build
  (`native-tools/`, the same project headless) and runs it after linking each `.so`. `tiny_tools` builds them all.
  The page-table manifest and the preset exporters may fold into it later (plans/surfaces.md).

- **[mpc_package.cmake](mpc_package.cmake)** — the MPC downloads in one command, from the project root:
  `cmake [-DPLUGINS="GainDemo;SineSynth"] -P tools/mpc_package.cmake` builds the `mpc-arm64` and `mpc-arm32` trees,
  then zips each plug-in's folder with its INSTALL.txt into `build-mpc-packages/`.

- **[contract_checks/](contract_checks/)** — build a per-plugin executable that checks what the
  framework requires of a plug-in, on its processor and models alone, no host:
  `make_contract_checks` in [contract_checks/make_contract_checks.cmake](contract_checks/make_contract_checks.cmake),
  run as the CTest `contract.<Base>`. Today the restart contract; new contract checks go here, and its
  [README](contract_checks/README.md) lists the planned ones.

- **[pagetables/](pagetables/)** — generate AAX `*Pages.xml` page tables for
  control-surface mapping. A C++ manifest tool (`make_pagetable_manifest` in
  [pagetables/make_pagetable.cmake](pagetables/make_pagetable.cmake)) dumps the
  param list as JSON, then [pagetables/generate_pages.py](pagetables/generate_pages.py)
  turns it into XML. Full pipeline in
  [pagetables/README.md](pagetables/README.md).
