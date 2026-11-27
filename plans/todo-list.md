# To-do list

Small bugs noticed while using tinyplug, too small for a plan of their own. Newest first; delete when fixed.

## Presets: an edited preset isn't copied into the bundle — 2026-11-27

`copy_presets` ([helpers.cmake](../cmake/helpers.cmake)) registers each preset's copy as a `POST_BUILD` command on
the format target, so it runs only when that target relinks. Change only a preset file and the build does nothing:
the bundle's Resources (and the installed copy, under `TINY_INSTALL_PLUGINS`) keep the old one. Its `file(GLOB)` has
no `CONFIGURE_DEPENDS` either, so a preset added or removed isn't picked up until a reconfigure. `copy_file_list`
(`TINY_RESOURCE_LIST`) works the same way.

- **Seen:** monorobot's factory presets: edited the JSON, rebuilt the VST3, and the bundle still had the old files.
- **Fix:** copy through file-level dependencies instead: an `add_custom_command(OUTPUT <dest> DEPENDS <src>)` per
  preset, gathered into a custom target the format target depends on, with `CONFIGURE_DEPENDS` on the glob. The
  same for `copy_file_list` and the format-native (`.tfx`, `.vstpreset`) copies.

## AUv2: parameter strings index `params[id]` unchecked — 2026-11-23

`Effect::GetProperty` ([effect.cpp](../wrappers/auv2/source/effect.cpp), lines 285 and 296 at v0.5.1) indexes
`User_params::param_specs()` with the host's `inParamID` for `kAudioUnitProperty_ParameterStringFromValue` and
`kAudioUnitProperty_ParameterValueFromString`, with no bounds check. An id the plug-in doesn't have reads past the
vector and crashes the host.

- **Seen:** MR Bench asked an OK Comp instance for another product's parameter id (its own bug, fixed there): SIGBUS in
  `GetProperty`, reproduced.
- **Fix:** `if (id >= num_params) return kAudioUnitErr_InvalidParameter;`, as `SetParameter` and `ScheduleParameter`
  already do.
- **Same pattern, read not traced:** `GetParameterValueStrings` (line 499) shows no check before it indexes;
  `GetParameterInfo` (line 413) needs a look for one earlier in the function.
