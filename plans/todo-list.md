# To-do list

Small bugs noticed while using tinyplug, too small for a plan of their own. Newest first; delete when fixed.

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
