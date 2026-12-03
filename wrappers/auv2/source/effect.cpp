#include <array>
#include <cstring>
#include <span>
#include <pthread.h> // pthread_main_np
#include "effect.hpp"

#include <AudioUnitSDK/ComponentBase.h>
#include <AudioUnitSDK/AUUtility.h> // Serialize

#include <tiny_core/denormal_guard.hpp>
#include <tinyplug/user_defaults.hpp>

namespace tiny::auv2 {

Effect::Effect(AudioUnit component) : Super{component, num_inputs, num_outputs}
{
    using namespace params;

    _editor.emplace(edit::Context{
        .params = _actions.actor(),
        .format = Format::Auv2,
        .state_adapter = _state_adapter.actor(),
        .undo_redo = _undo_history.actor(),
        .tasks = _tasks.actor(),
        .view = _edit_store.handle(),
        .size = _edit_store.size_handle(),
#if TINY_HAS_STATE
        .state = _state_link.actor(),
#endif
#if TINY_HAS_NOTES_IN
        .notes = Note_sender{[this](const midi::Performance& e) { return _notes.post_from_editor(e); }},
#endif
    });
    _undo_history.bind_actions(_actions.actor());
    _edit_store.bind(_undo_history);
    _view = this->_make_view();

#if TINY_HAS_STATE
    state::connect_in_process(_state_link, _state);
    _state_link.bind(_undo_history);
#endif

#if TINY_HAS_WORKER
    try_bind_worker(*_processor, work::Processor_actor{
        [this](const auto& m) { return _worker_from_proc.push(m); }
    });
    try_bind_worker(*_editor, work::Editor_actor{
        [this](const auto& m) { return _worker_from_edit.push(m); }
    });
#endif

    this->_retain_presets();

    CreateElements(); // So we can create the sidechain.

    // Set up parameters.
    _clumps = tree_to_clump_map(User_params::param_tree());
    const auto& params = User_params::param_specs();

    Globals()->UseIndexedParameters(User_params::num_params);
    for (const auto& param : params) {
        const auto def_val = params::default_value(param, Space::Host);
        Globals()->SetParameter(param.identity.address, static_cast<float>(def_val));
    }

    // 
    for (size_t i = 0; i < num_inputs; ++i) {
        const auto is_main = (i == 0) && Plug_info::Wants::audio_in;
        const auto* input_name = is_main ? "Input" : "Sidechain";
        const auto str = CFStringCreateWithCString(kCFAllocatorDefault, input_name, kCFStringEncodingUTF8);
        auto defer = Deferred([str]() { CFRelease(str); });
        Inputs().GetElement(static_cast<UInt32>(i))->SetName(str);
    }

    const auto str = CFStringCreateWithCString(kCFAllocatorDefault, "Output", kCFStringEncodingUTF8);
    auto defer = Deferred([str]() { CFRelease(str); });
    Outputs().GetElement(0)->SetName(str);

    // A load or factory preset from off main is applied here, posted when it arrives.
    _apply_relay.emplace(Relay::Spec{
        .execute = [this] { _apply_pending(); },
        .interval = 0.05,
    });

    _start_from_user_defaults(); // Before the host's first RestoreState or Initialize.
}

// A new instance starts on the user's defaults: the window size, and the default preset's values, document and
// name, as though they were the plug-in's own. No undo step and nothing told to the host; `Initialize` configures the
// processor from `Globals()`. Whatever the host restores replaces all of it.
auto Effect::_start_from_user_defaults() -> void
{
    if (const auto size = user_defaults::window_size()) _edit_store.set_default_size(*size);

    const auto preset = user_defaults::initial_preset();
    if (!preset) return;
    preset->for_each_value([this](uint32_t address, double knob) {
        const auto& param = User_params::param_spec(address);
        Globals()->SetParameter(address, static_cast<float>(params::knob_to_host(knob, param.semantics)));
    });
#if TINY_HAS_STATE
    const auto doc = state::decode_record_or_default<models::Resolved::State>(preset->record);
    _state.on_session_load(doc);
    _state_link.seed(doc);
#endif
    _edit_store.seed(preset->info(), preset->knob_params());
}

Effect::~Effect()
{
    _tasks.shutdown(); // First: no task may outlive the editor or worker it captures.
    _apply_relay.reset();
    _relay.reset(); // Last resort; `Cleanup` should already have done it.
    this->_release_presets();
}

OSStatus Effect::Initialize()
{
    auto result = Super::Initialize();
    if (result != noErr) return result;

    using namespace params;

    const auto format = GetStreamFormat(kAudioUnitScope_Output, 0);
    const auto sample_rate = format.mSampleRate;
    if (sample_rate <= 0) return kAudioUnitErr_FormatNotSupported;
    _sr = sample_rate;

    // Get the initial state for this configuration.
    auto config_values = std::array<double, num_params>{};
    for (auto addr = decltype(num_params){}; addr < num_params; ++addr) {
        const auto& param = User_params::param_spec(addr);
        const auto host = Globals()->GetParameter(static_cast<AudioUnitParameterID>(addr));
        const auto plain = params::host_to_plain(host, param.semantics);
        config_values[addr] = plain;
    }

    _processor->configure(process::Config{
        .sr = sample_rate,
        .params = config_values
    });
    _sync.configured(sample_rate); // No render is in flight while initializing.
    _latency = _processor->latency_samps();
    _tail.store(_processor->tail_samps(), std::memory_order_relaxed);

    _bypass.reset(static_cast<float>(sample_rate));
    _bypass.set_max_latency(process::max_latency_of(*_processor));
    _bypass.set_latency(_latency);

    _events.reserve(events_size);
    _silence.assign(GetMaxFramesPerSlice(), 0.f);

    // Scoped to the initialized window rather than object lifetime, so no timer exists
    // while the AU is uninitialized. `Cleanup` is guaranteed to run before destruction
    // if we ever got here (AUBase::PreDestructorInternal), so the stop cannot be skipped
    // the way VST3's `setActive(false)` can. Note AudioUnitUninitialize carries no
    // documented thread guarantee, so unlike VST3 this does not buy a spec-backed
    // main-thread promise for the stop — it is the same bet the constructor was making.
    _relay.emplace(Relay::Spec{
        .execute = [this]() {
            PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0);
        },
        .interval = 0.1, // seconds
    });

#if TINY_HAS_WORKER
    _worker_runner.start(sample_rate);
#endif

    // Normal path needs to report changes for non-zero initial latency and sample rate changes.
    if (_latency != _reported_latency.load(std::memory_order_relaxed)) {
        _reported_latency.store(_latency, std::memory_order_relaxed);
        PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0); // Should already be on main here.
    }

    return noErr;
}

void Effect::Cleanup()
{
    _relay.reset();

    // Resolve outstanding handshake, defer to next configure.
    _pending_latency.store(std::nullopt, std::memory_order_relaxed);
    _accepted_latency.store(std::nullopt, std::memory_order_relaxed);
    Super::Cleanup();
}

// "This call will clear any render state of an audio unit... The call should only clear
// memory, it should NOT allocate or free memory resources" (AUComponent.h). Deferred to
// Render so it can't race a block already in flight — the SDK takes no lock here, and
// AUMethodRender explicitly takes none either.
OSStatus Effect::Reset(AudioUnitScope inScope, AudioUnitElement inElement)
{
    _needs_clear.store(true, std::memory_order_relaxed);
    return Super::Reset(inScope, inElement);
}

// MARK: - GetPropertyInfo

OSStatus Effect::GetPropertyInfo(AudioUnitPropertyID inID, AudioUnitScope inScope, AudioUnitElement inElement, UInt32& outDataSize, bool& outWritable)
{
    if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;

    switch (inID) {
        case kAudioUnitProperty_BypassEffect: {
            outDataSize = sizeof(UInt32);
            outWritable = true;
            return noErr;
        }
#if TINY_HAS_NOTES_OUT
        case kAudioUnitProperty_MIDIOutputCallbackInfo: {
            outDataSize = sizeof(CFArrayRef);
            outWritable = false;
            return noErr;
        }
        case kAudioUnitProperty_MIDIOutputCallback: {
            outDataSize = sizeof(AUMIDIOutputCallbackStruct);
            outWritable = true;
            return noErr;
        }
#endif
#if TINY_HAS_NOTE_EXPRESSION
        case kAudioUnitProperty_SupportsMPE: {
            outDataSize = sizeof(UInt32);
            outWritable = false;
            return noErr;
        }
#endif
        case kAudioUnitProperty_ParametersForOverview: { // All of them, best first; the host's size takes its N.
            outDataSize = static_cast<UInt32>(surface::overview(User_surface::spec(), num_params).size() * sizeof(AudioUnitParameter));
            outWritable = false;
            return noErr;
        }
        case kAudioUnitProperty_CocoaUI: {
            outDataSize = sizeof(AudioUnitCocoaViewInfo);
            outWritable = false;
            return noErr;
        }
        case kAudioUnitProperty_ParameterStringFromValue: {
            outDataSize = sizeof(AudioUnitParameterStringFromValue);
            outWritable = false;
            return noErr;
        }
        case kAudioUnitProperty_ParameterValueFromString: {
            outDataSize = sizeof(AudioUnitParameterValueFromString);
            outWritable = false;
            return noErr;
        }
        case kAudioUnitProperty_UserPlugin: {
            outDataSize = sizeof(void*);
            outWritable = false;
            return noErr;
        }
        case kAudioUnitProperty_OfflineRender: {
            outDataSize = sizeof(UInt32);
            outWritable = true;
            return noErr;
        }
        default: break;
    }

    return Super::GetPropertyInfo(inID, inScope, inElement, outDataSize, outWritable);
}

// MARK: - GetProperty

OSStatus Effect::GetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope, AudioUnitElement inElement, void* outData)
{
    using namespace ausdk; // Serialize
    using namespace params;

    if (inScope != kAudioUnitScope_Global || !outData) return kAudioUnitErr_InvalidScope;

    switch (inID) {
#if TINY_HAS_NOTES_OUT
        case kAudioUnitProperty_MIDIOutputCallbackInfo: {
            const auto name = CFSTR("Notes Out");
            auto names = CFArrayCreate(kCFAllocatorDefault, reinterpret_cast<const void**>(const_cast<CFStringRef*>(&name)), 1, &kCFTypeArrayCallBacks);
            std::memcpy(outData, &names, sizeof(names)); // The host releases it.
            return noErr;
        }
#endif
#if TINY_HAS_NOTE_EXPRESSION
        case kAudioUnitProperty_SupportsMPE: {
            Serialize<UInt32>(1, outData);
            return noErr;
        }
#endif
        case kAudioUnitProperty_ParametersForOverview: {
            auto* out = static_cast<AudioUnitParameter*>(outData);
            for (const auto address : surface::overview(User_surface::spec(), num_params)) {
                *out++ = AudioUnitParameter{.mAudioUnit = GetComponentInstance(), .mParameterID = address, .mScope = kAudioUnitScope_Global, .mElement = 0};
            }
            return noErr;
        }
        case kAudioUnitProperty_BypassEffect: {
            const auto bypass = _bypass.is_bypassed();
            Serialize<UInt32>(bypass ? 1 : 0, outData);
            return noErr;
        }
        case kAudioUnitProperty_CocoaUI: {
            auto* info = static_cast<AudioUnitCocoaViewInfo*>(outData);

            // Bundle
            auto id = CFStringCreateWithCString(kCFAllocatorDefault, Plug_info::Auv2::bundle_id, kCFStringEncodingUTF8);
            auto defer = Deferred([id]() { CFRelease(id); });

            auto* bundle = CFBundleGetBundleWithIdentifier(id);
            auto* url = CFBundleCopyBundleURL(bundle);

            info->mCocoaAUViewBundleLocation = url;
            info->mCocoaAUViewClass[0] = CFStringCreateWithCString(kCFAllocatorDefault, Plug_info::Auv2::view_class, kCFStringEncodingUTF8);
            return noErr;
        }
        case kAudioUnitProperty_ParameterStringFromValue: {
            auto* data = static_cast<AudioUnitParameterStringFromValue*>(outData);

            const auto id = data->inParamID;
            if (id >= num_params) return kAudioUnitErr_InvalidParameter;
            const auto& params = User_params::param_specs();
            const auto& param = params[id];
            const auto str = params::to_text(params::host_to_plain(*data->inValue, param.semantics), param.semantics);
            data->outString = CFStringCreateWithCString(kCFAllocatorDefault, str.c_str(), kCFStringEncodingUTF8);

            return noErr;
        }
        case kAudioUnitProperty_ParameterValueFromString: {
            auto* data = static_cast<AudioUnitParameterValueFromString*>(outData);

            const auto id = data->inParamID;
            if (id >= num_params) return kAudioUnitErr_InvalidParameter;
            const auto& params = User_params::param_specs();
            const auto& param = params[id];

            const auto str = cf_to_std(data->inString);

            if (const auto plain = params::from_text(str, param.semantics)) {
                const auto host_value = params::plain_to_host(*plain, param.semantics);
                data->outValue = static_cast<float>(host_value);
                return noErr;
            }

            return kAudioUnitErr_InvalidPropertyValue;
        }
        case kAudioUnitProperty_UserPlugin: {
            ((void**)outData)[0] = (void*)this;
            return noErr;
        }
        case kAudioUnitProperty_OfflineRender: {
            Serialize<UInt32>(_offline.load(std::memory_order_relaxed) ? 1 : 0, outData);
            return noErr;
        }
        default: break;
    }

    return Super::GetProperty(inID, inScope, inElement, outData);
}

OSStatus Effect::SetProperty(AudioUnitPropertyID inID, AudioUnitScope inScope, AudioUnitElement inElement, const void* inData, UInt32 inDataSize)
{
    using namespace ausdk; // Serialize

    if (inScope != kAudioUnitScope_Global || !inData) return kAudioUnitErr_InvalidScope;

    switch (inID) {
        case kAudioUnitProperty_BypassEffect: {
            const auto bypass = Deserialize<UInt32>(inData) != 0;
            _bypass.set_bypassed(bypass);
            return noErr;
        }
        case kAudioUnitProperty_OfflineRender: {
            const auto offline = Deserialize<UInt32>(inData) != 0;
            _offline.store(offline, std::memory_order_relaxed);
            return noErr;
        }
#if TINY_HAS_NOTES_OUT
        case kAudioUnitProperty_MIDIOutputCallback: {
            if (inDataSize < sizeof(AUMIDIOutputCallbackStruct)) return kAudioUnitErr_InvalidPropertyValue;
            std::memcpy(&_midi_out, inData, sizeof(AUMIDIOutputCallbackStruct));
            return noErr;
        }
#endif
        default: break;
    }

    return Super::SetProperty(inID, inScope, inElement, inData, inDataSize);
}

// MARK: - GetParameterList

OSStatus Effect::GetParameterList(AudioUnitScope inScope, AudioUnitParameterID* outParameterList, UInt32& outNumParameters)
{
    using namespace params;

    if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;

    // Logic addresses automation by index into this list, so it comes from the model's pinned
    // AU order, falling back to address order. Never presentation order — that would make the
    // tree append-only and lock the author out of ever rearranging the display hierarchy.
    outNumParameters = num_params; // Do this first.
    if (!outParameterList) return noErr;
    std::ranges::copy(User_params::au_order(), outParameterList);

    return noErr;
}

// MARK: - GetParameterInfo

OSStatus Effect::GetParameterInfo(AudioUnitScope inScope, AudioUnitParameterID inParameterID, AudioUnitParameterInfo& outParameterInfo)
{
    using namespace params;
    if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
    if (inParameterID >= num_params) return kAudioUnitErr_InvalidParameter;

    auto resolve_flags = [](const params::Spec& param, bool found_clump) {
        auto flags = AudioUnitParameterOptions{};

        flags |= (kAudioUnitParameterFlag_HasCFNameString | kAudioUnitParameterFlag_CFNameRelease);
        flags |= kAudioUnitParameterFlag_ValuesHaveStrings;

        if (found_clump) {
            flags |= kAudioUnitParameterFlag_HasClump;
        }

        using enum params::Policy;
        switch (param.policy) {
            case Automation: {
                flags |= (kAudioUnitParameterFlag_IsReadable | kAudioUnitParameterFlag_IsWritable);
                break;
            }
            case Control: {
                //flags |= kAudioUnitParameterFlag_IsReadable; // Logic shows a uneditable control.
                break;
            }
            case Hidden: {
                // Hidden but part of state.
                break;
            }
            case Interface: {
                flags |= kAudioUnitParameterFlag_OmitFromPresets;
                break;
            }
            default:
                break;
        }

        return flags;
    };

    const auto& params = User_params::param_specs();
    const auto& param = params[inParameterID];
    const auto* clump = find_clump_for_parameter(_clumps, param.identity.address);
    const auto found_clump = clump != nullptr;

    std::visit(Inline_visitor{
        [&](const params::Semantics::Bool& b) {
            outParameterInfo = {
                .name = {},
                .unitName = {},
                .clumpID = found_clump ? static_cast<UInt32>(clump->id) : UInt32{},
                .cfNameString = CFStringCreateWithCString(kCFAllocatorDefault, param.name.c_str(), kCFStringEncodingUTF8),
                .unit = kAudioUnitParameterUnit_Boolean,
                .minValue = 0,
                .maxValue = 1,
                .defaultValue = static_cast<float>(b.def_val ? 1 : 0),
                .flags = resolve_flags(param, found_clump)
            };
        },
        [&](const params::Semantics::List& l) {
            outParameterInfo = {
                .name = {},
                .unitName = {},
                .clumpID = found_clump ? static_cast<UInt32>(clump->id) : UInt32{},
                .cfNameString = CFStringCreateWithCString(kCFAllocatorDefault, param.name.c_str(), kCFStringEncodingUTF8),
                .unit = kAudioUnitParameterUnit_Indexed,
                .minValue = 0,
                .maxValue = static_cast<float>(l.items.size() - 1),
                .defaultValue = static_cast<float>(l.def_val),
                .flags = resolve_flags(param, found_clump)
            };
        },
        [&](const params::Semantics::Int& i) {
            outParameterInfo = {
                .name = {},
                .unitName = {},
                .clumpID = found_clump ? static_cast<UInt32>(clump->id) : UInt32{},
                .cfNameString = CFStringCreateWithCString(kCFAllocatorDefault, param.name.c_str(), kCFStringEncodingUTF8),
                .unit = kAudioUnitParameterUnit_Indexed,
                .minValue = static_cast<float>(i.min_val),
                .maxValue = static_cast<float>(i.max_val),
                .defaultValue = static_cast<float>(i.def_val),
                .flags = resolve_flags(param, found_clump)
            };
        },
        [&](const params::Semantics::Fixed& f) {
            outParameterInfo = {
                .name = {},
                .unitName = {},
                .clumpID = found_clump ? static_cast<UInt32>(clump->id) : UInt32{},
                .cfNameString = CFStringCreateWithCString(kCFAllocatorDefault, param.name.c_str(), kCFStringEncodingUTF8),
                .unit = kAudioUnitParameterUnit_Generic,
                .minValue = static_cast<float>(f.min_val),
                .maxValue = static_cast<float>(f.max_val),
                .defaultValue = static_cast<float>(f.def_val),
                .flags = resolve_flags(param, found_clump)
            };
        },
        [&](const params::Semantics::Real&) {
            using namespace params;
            outParameterInfo = {
                .name = {},
                .unitName = {},
                .clumpID = found_clump ? static_cast<UInt32>(clump->id) : UInt32{},
                .cfNameString = CFStringCreateWithCString(kCFAllocatorDefault, param.name.c_str(), kCFStringEncodingUTF8),
                .unit = kAudioUnitParameterUnit_Generic,
                .minValue = 0,
                .maxValue = 1,
                .defaultValue = static_cast<float>(params::default_value(param, Space::Host)),
                .flags = resolve_flags(param, found_clump) | (kAudioUnitParameterFlag_CanRamp | kAudioUnitParameterFlag_IsHighResolution)
            };
        },
    }, param.semantics);

    return noErr;
}

// MARK: - GetParameterValueByString

OSStatus Effect::GetParameterValueStrings(AudioUnitScope inScope, AudioUnitParameterID inParameterID, CFArrayRef* outStrings)
{
    using namespace params;

    if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
    if (!outStrings) return noErr;
    if (inParameterID >= num_params) return kAudioUnitErr_InvalidParameter;

    const auto& params = User_params::param_specs();
    const auto& param = params[inParameterID];


    if (const auto* l = std::get_if<params::Semantics::List>(&param.semantics)) {
        auto array = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);

        for (const auto& label : (*l).items) {
            if (label.empty()) continue;
            const auto str = CFStringCreateWithCString(kCFAllocatorDefault, std::string{label}.c_str(), kCFStringEncodingUTF8);
            CFArrayAppendValue(array, str);
            CFRelease(str);
        }

        *outStrings = array;
        return noErr;
    }

    return kAudioUnitErr_InvalidPropertyValue;
}

// MARK: - CopyClumpName

OSStatus Effect::CopyClumpName(AudioUnitScope inScope, UInt32 inClumpID, UInt32 /*inDesiredNameLength*/, CFStringRef* outClumpName)
{
    if (inScope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;

    if (const auto* clump = find_clump(_clumps, static_cast<int32_t>(inClumpID))) {
        const auto& name = clump->name;
        *outClumpName = CFStringCreateWithCString(0, name.c_str(), kCFStringEncodingUTF8);
        return noErr;
    }

    return kAudioUnitErr_InvalidPropertyValue;
}

// MARK: - GetParameter

OSStatus Effect::GetParameter(AudioUnitParameterID inID, AudioUnitScope inScope, AudioUnitElement inElement, AudioUnitParameterValue& outValue)
{
    return Super::GetParameter(inID, inScope, inElement, outValue);
}

// MARK: - SetParameter

// These are external events. The plug-in UI synchronizes with Globals() and pushes into the change list directly.
OSStatus Effect::SetParameter(AudioUnitParameterID inID, AudioUnitScope inScope, AudioUnitElement inElement, AudioUnitParameterValue inValue, UInt32 inBufferOffsetInFrames)
{
    using namespace params;

    if (inID >= num_params) return kAudioUnitErr_InvalidParameter;

    const auto& params = User_params::param_specs();
    const auto& param = params[inID];

    const auto plain_value = params::host_to_plain(inValue, param.semantics);

    if (_bypass.is_bypassed()) {
        // We may or may not be getting processed. 
        // Render must watch to see if a resync is necessary.
        _bypass_epoch.fetch_add(1, std::memory_order_relaxed);
    }
    else {
        // Fills while nothing renders and the host keeps setting (Logic, pluginval): the next render restates Globals().
        const auto success = _to_processor.push(process::Event::Ordered{
            .event = process::Event::Set{.value = plain_value, .address = inID},
            .offset = static_cast<int32_t>(inBufferOffsetInFrames),
        });
        if (!success) _needs_resync.store(true, std::memory_order_relaxed);
    }

    // Maintain host values.
    return Super::SetParameter(inID, inScope, inElement, inValue, inBufferOffsetInFrames);
}

OSStatus Effect::ScheduleParameter(const AudioUnitParameterEvent* inParameterEvent, UInt32 inNumEvents)
{
    using namespace params;

    if (!inParameterEvent) return kAudioUnitErr_InvalidParameter;

    const auto& params = User_params::param_specs();

    for (auto i = decltype(inNumEvents){}; i < inNumEvents; ++i) {
        const auto& event = inParameterEvent[i];

        if (event.scope != kAudioUnitScope_Global || event.element != 0) continue;
        if (event.parameter >= num_params) continue; // Invalid parameter, skip.

        const auto& param = params[event.parameter];

        switch (event.eventType) {
            case kParameterEvent_Immediate: {
                const auto offset = event.eventValues.immediate.bufferOffset;
                const auto value = event.eventValues.immediate.value;
                const auto plain_value = params::host_to_plain(value, param.semantics);

                if (_bypass.is_bypassed()) {
                    _bypass_epoch.fetch_add(1, std::memory_order_relaxed); // See SetParameter.
                }
                else {
                    [[maybe_unused]] const auto success = _to_processor.push(process::Event::Ordered{
                        .event = process::Event::Set{.value = plain_value, .address = event.parameter},
                        .offset = static_cast<int32_t>(offset),
                    });
                    assert(success && "Push to processor queue failed! Increase queue size.");
                    if (!success) _needs_resync.store(true, std::memory_order_relaxed);
                }

                // Maintain host values.
                Super::SetParameter(event.parameter, event.scope, event.element, value, offset);
                break;
            }
            // Do any hosts even send these?
            case kParameterEvent_Ramped: {
                const auto offset = event.eventValues.ramp.startBufferOffset;
                const auto duration = event.eventValues.ramp.durationInFrames;
                const auto initial = event.eventValues.ramp.startValue;
                const auto target = event.eventValues.ramp.endValue;

                const auto plain_initial = params::host_to_plain(initial, param.semantics);
                const auto plain_target = params::host_to_plain(target, param.semantics);

                if (_bypass.is_bypassed()) {
                    _bypass_epoch.fetch_add(1, std::memory_order_relaxed); // See SetParameter.
                }
                else {
                    // Do we need to be sending set initial?
                    [[maybe_unused]] const auto set_success = _to_processor.push(process::Event::Ordered{
                        .event = process::Event::Set{.value = plain_initial, .address = event.parameter},
                        .offset = offset,
                    });
                    assert(set_success && "Push to processor queue failed! Increase queue size.");
                    if (!set_success) _needs_resync.store(true, std::memory_order_relaxed);

                    [[maybe_unused]] const auto ramp_success = _to_processor.push(process::Event::Ordered{
                        .event = process::Event::Ramp{
                            .value = plain_target,
                            .address = event.parameter,
                            .samples = static_cast<int32_t>(duration)
                        },
                        .offset = offset,
                    });
                    assert(ramp_success && "Push to processor queue failed! Increase queue size.");
                    if (!ramp_success) _needs_resync.store(true, std::memory_order_relaxed);
                }

                // Maintain host values.
                const auto off = static_cast<UInt32>(offset);
                Super::SetParameter(event.parameter, event.scope, event.element, target, off + duration);
                break;
            }
            default:
                break;
        }
    }
    return noErr;
}

// Both copies of the document, and the load's undo step: call after `push_host_load` if there is one.
auto Effect::_load_state_record([[maybe_unused]] std::span<const std::byte> record) -> void
{
#if TINY_HAS_STATE
    const auto doc = state::decode_record_or_default<models::Resolved::State>(record);
    _state.on_session_load(doc);
    _state_link.load(doc);
#endif
}

auto Effect::_update_state(const Maybe_values<double>& knob_values, State_map legacy_editor,
                           std::span<const std::byte> record, const Load_info& info) -> void
{
    using namespace params;

    const auto before = _snapshot_knob_params(); // For the load's undo step.

    // Notify kernel and view (if not an interface parameter).
    auto change_list = std::vector<process::Event::Set>{};

    auto notify = [&](const auto& param, auto knob_value) {
        const auto can_notify = knob_value.has_value() && State_rules::is_persistent(param);
        if (can_notify) {
            const auto host = params::knob_to_host(*knob_value, param.semantics);
            const auto plain = params::knob_to_plain(*knob_value, param.semantics);
            Globals()->SetParameter(param.identity.address, static_cast<float>(host));
            change_list.push_back(process::Event::Set{.value = plain, .address = param.identity.address}); // We'll publish as a batch.
        }
    };

    const auto num_stored_values = knob_values.size();

    if (num_params <= num_stored_values) {
        // Read as many values as we can.
        for (auto i = decltype(num_params){}; i < num_params; ++i) {
            const auto& param = User_params::param_spec(static_cast<uint32_t>(i));
            notify(param, knob_values[i]);
        }
    }
    else {
        // Set values stored in state.
        for (auto i = decltype(num_stored_values){}; i < num_stored_values; ++i) {
            const auto& param = User_params::param_spec(static_cast<uint32_t>(i));
            notify(param, knob_values[i]);
        }

        // Set remaining parameters to defaults.
        for (auto i = num_stored_values; i < num_params; ++i) {
            const auto& param = User_params::param_spec(static_cast<uint32_t>(i));
            const auto knob_value = params::default_value(param, Space::Knob);
            notify(param, std::optional<double>{knob_value});
        }
    }

    _changes.push_n(change_list); // Batch publish everything.

    // One undo step for the params, the document and the view.
    const auto after = _snapshot_knob_params();
    auto changes = std::vector<edit::Action::Set>{};
    _undo_history.push_host_load(before, after, changes);
    _load_state_record(record);
    load_editor_state(_edit_store, std::move(legacy_editor), std::nullopt, after, info);
}

// MARK: - save state

OSStatus Effect::SaveState(CFPropertyListRef* outData)
{
    // A load still waiting for main is the state. A copy, since the caller owns what we return.
    if (const auto pending = _pending.peek()) {
        *outData = CFPropertyListCreateDeepCopy(kCFAllocatorDefault, *(*pending)->plist, kCFPropertyListMutableContainersAndLeaves);
        return *outData ? OSStatus{noErr} : OSStatus{kAudioUnitErr_Uninitialized};
    }
    return _build_state(outData); // Any thread: everything it reads is safe anywhere.
}

auto Effect::_apply_pending() -> void
{
    if (const auto load = _pending.take()) {
        _apply_session(*(*load)->plist, (*load)->before, (*load)->after);
    }
    if (const auto preset = _pending_preset.exchange(-1); preset >= 0) {
        _apply_factory_preset(static_cast<size_t>(preset));
    }
}

auto Effect::_build_state(CFPropertyListRef* outData) -> OSStatus
{
    auto result = OSStatus{};
    {
        const auto lock = std::lock_guard{_base_mutex}; // The base reads its current preset, which main writes.
        result = Super::SaveState(outData);
    }
    if (result != noErr) return result;

    // Cast to mutable dictionary (yee haw).
    auto dict = const_cast<CFMutableDictionaryRef>(reinterpret_cast<CFDictionaryRef>(*outData));
    if (CFGetTypeID(dict) != CFDictionaryGetTypeID()) return kAudioUnitErr_InvalidProperty;

    // The editor map holds only the framework's keys now, for older builds; the editor's record has its own key.
    const auto edit_state = legacy_editor_map(_edit_store);
    const auto num_editor_items = static_cast<int32_t>(edit_state.size());

    // Helper
    auto set_num = [&](const auto key, const auto value) {
        const auto cf_key = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
        const auto cf_num = CFNumberCreate(nullptr, kCFNumberSInt32Type, &value);
        CFDictionarySetValue(dict, cf_key, cf_num);
        CFRelease(cf_num);
        CFRelease(cf_key);
    };

    // Required!
    set_num(State_rules::Auv2::num_params, static_cast<int32_t>(num_params));
    set_num(State_rules::Auv2::num_editor_items, num_editor_items);

    if (num_editor_items > 0) {
        // Serialize editor state.
        auto editor_data = ausdk::Owned<CFMutableDataRef>::from_create(CFDataCreateMutable(nullptr, 0));

        auto write_value = [&](const auto& value) {
            CFDataAppendBytes(*editor_data, reinterpret_cast<const UInt8*>(&value), sizeof(value));
        };

        auto write_container = [&](const auto& container) {
            const auto num = static_cast<uint32_t>(container.size());
            CFDataAppendBytes(*editor_data, reinterpret_cast<const UInt8*>(&num), sizeof(num));
            CFDataAppendBytes(*editor_data, reinterpret_cast<const UInt8*>(container.data()), sizeof(container[0]) * num);
        };

        for (const auto& [key, val] : edit_state) {
            write_container(key);
            const auto tag = tag_for(val);
            write_value(tag);
            switch (tag) {
                case State_tag::Bool: {
                    const auto value = std::get_if<bool>(&val);
                    if (value) write_value(*value);
                    break;
                }
                case State_tag::Int: {
                    const auto value = std::get_if<int32_t>(&val);
                    if (value) write_value(*value);
                    break;
                }
                case State_tag::Double: {
                    const auto value = std::get_if<double>(&val);
                    if (value) write_value(*value);
                    break;
                }
                case State_tag::String: {
                    const auto value = std::get_if<std::string>(&val);
                    if (value) write_container(*value);
                    break;
                }
                default:
                    break;
            }
        }

        const auto data_key = CFStringCreateWithCString(kCFAllocatorDefault, State_rules::Auv2::editor_state_map, kCFStringEncodingUTF8);
        [[maybe_unused]] const auto release_editor_key = Deferred{[&]() { if (data_key) CFRelease(data_key); }};
        CFDictionarySetValue(dict, data_key, *editor_data);
    }

    auto set_data = [&](const char* key, std::span<const std::byte> bytes) {
        auto data = ausdk::Owned<CFDataRef>::from_create(
            CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(bytes.data()), static_cast<CFIndex>(bytes.size())));
        const auto cf_key = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
        CFDictionarySetValue(dict, cf_key, *data);
        CFRelease(cf_key);
    };
    set_data(State_rules::Auv2::edit_record, encode_edit_record(_edit_store.save()));

#if TINY_HAS_STATE
    {
        auto doc = models::Resolved::State{};
        _state.snapshot(doc);
        const auto record = state::encode_record(doc);

        auto state_data = ausdk::Owned<CFDataRef>::from_create(
            CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(record.data()), static_cast<CFIndex>(record.size())));
        const auto state_key = CFStringCreateWithCString(kCFAllocatorDefault, State_rules::Auv2::state_record, kCFStringEncodingUTF8);
        [[maybe_unused]] const auto release_state_key = Deferred{[&]() { if (state_key) CFRelease(state_key); }};
        CFDictionarySetValue(dict, state_key, *state_data);
    }
#endif

    return result;
}

// MARK: - restore state

namespace {

// The AU SDK walks the parameter blob under "data" with no bounds checks (AUElement::RestoreState),
// so a truncated or corrupted preset makes it read past the end. Each record is scope, element and
// count, then count (id, value) pairs, all 32-bit; accept only a blob that parses exactly.
auto parameter_blob_ok(CFPropertyListRef plist) -> bool
{
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) return true; // The SDK refuses it itself.
    const auto* data = CFDictionaryGetValue(static_cast<CFDictionaryRef>(plist), CFSTR(kAUPresetDataKey));
    if (!data || CFGetTypeID(data) != CFDataGetTypeID()) return true; // Absent: nothing to walk.

    const auto* bytes = CFDataGetBytePtr(static_cast<CFDataRef>(data));
    const auto size = static_cast<uint64_t>(CFDataGetLength(static_cast<CFDataRef>(data)));
    auto at = uint64_t{};
    while (at < size) {
        if (size - at < 12) return false;
        auto count = uint32_t{};
        std::memcpy(&count, bytes + at + 8, sizeof(count));
        const auto body = static_cast<uint64_t>(CFSwapInt32BigToHost(count)) * 8;
        if (size - at - 12 < body) return false;
        at += 12 + body;
    }
    return true;
}

auto read_num(CFDictionaryRef dict, const char* key, int32_t& out) -> bool
{
    const auto cf_key = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    const auto value = CFDictionaryGetValue(dict, cf_key);
    CFRelease(cf_key);
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID()) return false;
    CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberSInt32Type, &out);
    return true;
}

} // namespace

OSStatus Effect::RestoreState(CFPropertyListRef plist)
{
    if (!parameter_blob_ok(plist)) return kAudioUnitErr_InvalidPropertyValue;

    // Off main, the parameters land at once, so a read straight after sees them; main applies the rest
    // when the relay delivers. Under the base's lock so that a concurrent load can't interleave.
    if (!pthread_main_np()) {
        if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) return kAudioUnitErr_InvalidPropertyValue;
        const auto lock = std::lock_guard{_base_mutex};
        const auto waiting = _pending.peek();
        const auto before = waiting ? (*waiting)->before : _snapshot_knob_params(); // Main hasn't recorded the waiting one.
        const auto result = _restore_parameters(plist);
        if (result != noErr) return result;
        _pending_preset.store(-1); // The later request wins.
        _pending.post(std::make_shared<const Pending_state>(Pending_state{
            .plist = ausdk::Owned<CFPropertyListRef>::from_create(
                CFPropertyListCreateDeepCopy(kCFAllocatorDefault, plist, kCFPropertyListImmutable)),
            .before = before,
            .after = _snapshot_knob_params(),
        }));
        _apply_relay->post();
        return noErr;
    }

    const auto superseded = _pending.take(); // Its step never recorded: undo goes back to before it.
    _pending_preset.store(-1);
    return _apply_state(plist, superseded ? (*superseded)->before : _snapshot_knob_params());
}

auto Effect::_apply_state(CFPropertyListRef plist, const Knob_params& before) -> OSStatus
{
    const auto result = _restore_parameters(plist);
    if (result != noErr) return result;
    _apply_session(plist, before, _snapshot_knob_params());
    return result;
}

auto Effect::_restore_parameters(CFPropertyListRef plist) -> OSStatus
{
    using namespace params;

    auto result = OSStatus{};
    {
        const auto lock = std::lock_guard{_base_mutex};
        result = Super::RestoreState(plist); // Base class maintains Globals().
    }
    if (result != noErr) return result;

    // The base refuses anything but a dictionary.
    const auto dict = static_cast<CFDictionaryRef>(plist);

    auto params_val = int32_t{};
    if (read_num(dict, State_rules::Auv2::num_params, params_val)) {
        const auto num_stored_params = static_cast<uint32_t>(params_val);

        if (num_params <= num_stored_params) {
            // The base implementation already set Globals() for us.
        }
        else {
            // Set remaining Globals() to defaults.
            for (auto i = num_stored_params; i < num_params; ++i) {
                const auto& param = User_params::param_spec(i);
                const auto host_value = params::default_value(param, Space::Host);
                Globals()->SetParameter(i, static_cast<float>(host_value));
            }
        }

        // Globals() now contains the full state. Notify everyone.
        // Interface parameters were omitted for us by the base implementation!
        auto change_list = std::vector<process::Event::Set>{};

        for (auto i = decltype(num_params){}; i < num_params; ++i) {
            const auto& param = User_params::param_spec(i);
            const auto host_value = Globals()->GetParameter(i);
            const auto plain_value = params::host_to_plain(host_value, param.semantics);

            change_list.push_back(process::Event::Set{.value = plain_value, .address = param.identity.address});
        }

        _changes.push_n(change_list); // Batch publish everything.
    }
    return result;
}

auto Effect::_apply_session(CFPropertyListRef plist, const Knob_params& before, const Knob_params& after) -> void
{
    const auto dict = static_cast<CFDictionaryRef>(plist);

    // One coalesced undo step (editor open or closed); the document and the editor's half join it.
    auto params_val = int32_t{};
    if (read_num(dict, State_rules::Auv2::num_params, params_val)) {
        auto host_changes = std::vector<edit::Action::Set>{};
        _undo_history.push_host_load(before, after, host_changes);
    }

    // --- State document --- (a session without one loads the default)
    {
        const auto state_key = CFStringCreateWithCString(kCFAllocatorDefault, State_rules::Auv2::state_record, kCFStringEncodingUTF8);
        [[maybe_unused]] const auto release_state_key = Deferred{[&]() { if (state_key) CFRelease(state_key); }};

        auto record = std::span<const std::byte>{};
        const auto* state_data = static_cast<CFDataRef>(CFDictionaryGetValue(dict, state_key));
        if (state_data && CFGetTypeID(state_data) == CFDataGetTypeID()) {
            record = {reinterpret_cast<const std::byte*>(CFDataGetBytePtr(state_data)), static_cast<size_t>(CFDataGetLength(state_data))};
        }
        _load_state_record(record);
    }

    // --- Editor state: an older session's map, a newer one's record ---
    auto edit_state = State_map{};
    [&] {
        auto editor_val = int32_t{};
        if (read_num(dict, State_rules::Auv2::num_editor_items, editor_val)) {
            const auto num_editor_items = static_cast<uint32_t>(editor_val);
            if (num_editor_items == 0) return; // No editor state to read.

            // Get the data.
            const auto data_key = CFStringCreateWithCString(kCFAllocatorDefault, State_rules::Auv2::editor_state_map, kCFStringEncodingUTF8);
            [[maybe_unused]] const auto release_editor_key = Deferred{[&]() { if (data_key) CFRelease(data_key); }};

            const auto* editor_data = static_cast<CFDataRef>(CFDictionaryGetValue(dict, data_key));
            if (!editor_data || CFGetTypeID(editor_data) != CFDataGetTypeID()) return;

            auto offset = CFIndex{}; // Keep track of where we are.

            auto read_value = [&](auto& value) {
                const auto size = static_cast<CFIndex>(sizeof(value));
                if (offset + size <= CFDataGetLength(editor_data)) {
                    CFDataGetBytes(editor_data, CFRange{offset, size}, reinterpret_cast<UInt8*>(&value));
                    offset += size;
                    return true;
                }
                return false;
            };

            auto read_container = [&](auto& container) {
                using Element = typename std::decay<decltype(container)>::type::value_type; // ...
                auto num = uint32_t{};
                if (read_value(num)) {
                    const auto size = static_cast<CFIndex>(sizeof(Element) * num);
                    if (offset + size <= CFDataGetLength(editor_data)) {
                        container.resize(num);
                        CFDataGetBytes(editor_data, CFRange{offset, size}, reinterpret_cast<UInt8*>(container.data()));
                        offset += size;
                        return true;
                    }
                }
                return false;
            };

            for (auto i = decltype(num_editor_items){}; i < num_editor_items; ++i) {
                auto key = std::string{};
                if (!read_container(key)) break;

                auto tag = State_tag{};
                if (!read_value(tag)) break;

                auto value = State_item{};
                switch (tag) {
                    case State_tag::Bool: {
                        auto v = bool{};
                        if (read_value(v)) {
                            value = v;
                        }
                        break;
                    }
                    case State_tag::Int: {
                        auto v = int32_t{};
                        if (read_value(v)) {
                            value = v;
                        }
                        break;
                    }
                    case State_tag::Double: {
                        auto v = double{};
                        if (read_value(v)) {
                            value = v;
                        }
                        break;
                    }
                    case State_tag::String: {
                        auto v = std::string{};
                        if (read_container(v)) {
                            value = std::move(v);
                        }
                        break;
                    }
                    default:
                        break;
                }

                edit_state.emplace(std::move(key), std::move(value));
            }

        }
    }();

    auto edit_record = std::optional<Edit_record>{};
    {
        const auto key = CFStringCreateWithCString(kCFAllocatorDefault, State_rules::Auv2::edit_record, kCFStringEncodingUTF8);
        const auto* data = static_cast<CFDataRef>(CFDictionaryGetValue(dict, key));
        CFRelease(key);
        if (data && CFGetTypeID(data) == CFDataGetTypeID()) {
            edit_record = decode_edit_record({reinterpret_cast<const std::byte*>(CFDataGetBytePtr(data)), static_cast<size_t>(CFDataGetLength(data))});
        }
    }
    load_editor_state(_edit_store, std::move(edit_state), edit_record, after);
}

// MARK: - Presets

OSStatus Effect::GetPresets(CFArrayRef* outData) const
{
    if (!outData) return noErr;

    auto mutable_arr = CFArrayCreateMutable(kCFAllocatorDefault, Preset_list::num_presets, nullptr);
    for (auto i = size_t{0}; i < Preset_list::num_presets; ++i) {
        CFArrayAppendValue(mutable_arr, &_au_presets[i]);
    }

    *outData = (CFArrayRef)mutable_arr;
    return noErr;
}

OSStatus Effect::NewCustomPresetSet(const AUPreset& inNewCustomPreset)
{
    const auto lock = std::lock_guard{_base_mutex};
    return Super::NewCustomPresetSet(inNewCustomPreset);
}

OSStatus Effect::NewFactoryPresetSet(const AUPreset& inNewFactoryPreset)
{
    const auto preset_number = static_cast<size_t>(inNewFactoryPreset.presetNumber);
    if (preset_number >= Preset_list::num_presets) return kAudioUnitErr_InvalidPropertyValue;

    // Off main, like a load: main applies it when the relay delivers, and the later request wins.
    if (!pthread_main_np()) {
        _pending.drop();
        _pending_preset.store(static_cast<int32_t>(preset_number));
        _apply_relay->post();
        return noErr;
    }

    _pending.drop();
    _pending_preset.store(-1);
    return _apply_factory_preset(preset_number);
}

auto Effect::_apply_factory_preset(size_t preset_number) -> OSStatus
{
    // The preset is a file in the bundle resources with the native extension.
    const auto preset_name = CFStringCreateWithCString(kCFAllocatorDefault, Preset_list::names[preset_number], kCFStringEncodingUTF8);
    [[maybe_unused]] const auto release_preset_name = Deferred{[&]() { if (preset_name) CFRelease(preset_name); }};

    const auto preset_ext = CFStringCreateWithCString(kCFAllocatorDefault, Plug_info::Presets::extension, kCFStringEncodingUTF8);
    [[maybe_unused]] const auto release_preset_ext = Deferred{[&]() { if (preset_ext) CFRelease(preset_ext); }};

    const auto bundle_id = CFStringCreateWithCString(kCFAllocatorDefault, Plug_info::Auv2::bundle_id, kCFStringEncodingUTF8);
    [[maybe_unused]] const auto release_bundle_id = Deferred{[&]() { if (bundle_id) CFRelease(bundle_id); }};

    auto bundle = CFBundleGetBundleWithIdentifier(bundle_id);
    if (!bundle) return kAudioUnitErr_InvalidPropertyValue;

    auto preset_url = CFBundleCopyResourceURL(bundle, preset_name, preset_ext, nullptr);
    if (!preset_url) return kAudioUnitErr_InvalidPropertyValue;
    [[maybe_unused]] const auto release_preset_url = Deferred{[&]() { if (preset_url) CFRelease(preset_url); }};

    if (!preset_url) return kAudioUnitErr_InvalidPropertyValue;

    auto json_data = CFDataRef{nullptr};
    [[maybe_unused]] const auto release_json_data = Deferred{[&]() { if (json_data) CFRelease(json_data); }};

    // CFURLCreateDataAndPropertiesFromResource is deprecated, we need to use CFReadStream to get the json_data.
    CFReadStreamRef stream = CFReadStreamCreateWithFile(kCFAllocatorDefault, preset_url);
    if (!stream) return kAudioUnitErr_InvalidPropertyValue;
    [[maybe_unused]] const auto release_stream = Deferred{[&]() { if (stream) CFRelease(stream); }};

    if (CFReadStreamOpen(stream)) {
        auto data = CFDataCreateMutable(kCFAllocatorDefault, 0); // We're moving this out later.

        auto buffer = std::vector<UInt8>(4096);
        auto bytes_read = CFIndex{0};
        do {
            bytes_read = CFReadStreamRead(stream, buffer.data(), static_cast<CFIndex>(buffer.size()));
            if (bytes_read > 0) {
                CFDataAppendBytes(data, buffer.data(), bytes_read);
            }
        } while (bytes_read > 0);
        json_data = data;
        CFReadStreamClose(stream);
    }

    if (!json_data) return kAudioUnitErr_InvalidPropertyValue;

    try {
        const auto* raw_bytes = reinterpret_cast<const char*>(CFDataGetBytePtr(json_data));
        const auto size = static_cast<size_t>(CFDataGetLength(json_data));
        auto json = nlohmann::json::parse(raw_bytes, raw_bytes + size);

        const auto param_values = _state_adapter.param_values(json);
        const auto record = _state_adapter.state_record(json);
        const auto preset = _state_adapter.preset_info(json);
        const auto name = preset.name.empty() ? std::string{Preset_list::names[preset_number]} : preset.name;
        this->_update_state(param_values, _state_adapter.editor_state(json), record,
                            Load_info{.kind = Load_info::Kind::Preset, .name = name, .id = preset.id});
    }
    catch (...) {
        return kAudioUnitErr_InvalidPropertyValue;
    }
    
    return noErr;
}

// MARK: - Render

OSStatus Effect::Render(AudioUnitRenderActionFlags& ioActionFlags, const AudioTimeStamp& inTimeStamp, UInt32 nFrames)
{
    const auto denormals = Denormal_guard{}; // Restores the host's FP mode on the way out.

    this->_drain_worker_to_processor();

    // Pull inputs with our own flags: `ioActionFlags` describes our output, and an upstream "silence" must not leak into it.
    if constexpr (Plug_info::Wants::audio_in) {
        auto pull_flags = AudioUnitRenderActionFlags{};
        if (const auto err = Input(0).PullInput(pull_flags, inTimeStamp, 0, nFrames); err != noErr) return err; // As AUEffectBase does.
    }
    auto sidechain_ok = false; // A failed sidechain pull (unconnected, say) reaches the processor as no channels, never a stale buffer.
    if constexpr (Plug_info::wants_sidechain) {
        auto pull_flags = AudioUnitRenderActionFlags{};
        sidechain_ok = Input(sidechain_input).PullInput(pull_flags, inTimeStamp, sidechain_input, nFrames) == noErr;
    }

    // Resolve latency handshake.
    const auto accepted_latency = _accepted_latency.exchange(std::nullopt, std::memory_order_acq_rel);
    if (accepted_latency) {
        const auto new_latency = static_cast<uint32_t>(*accepted_latency);
        _processor->reset(process::Reset::Latency{new_latency});
        _bypass.set_latency(new_latency);
        assert(_processor->latency_samps() == new_latency && "Kernel must apply the accepted latency!");
    }

    // Resolve events.

    // Events are only valid for the current render cycle.
    _events.clear();

    // Computed early (pure query): `_sync` needs it before the _events array is finalized and sorted.
    const auto can_skip = _bypass.can_skip_effect();
    const auto render_mode = _offline.load(std::memory_order_relaxed) ? process::Mode::Offline : process::Mode::Realtime;

    // Set only when a param couldn't be pushed to the queue: "the queue lost something,
    // restate from Globals()". The values go as plain `Set`s, realized as any edit is.
    const auto needs_resync = _needs_resync.exchange(false, std::memory_order_relaxed);

    // If bypassed, have parameters changed since the last render? SetParameter doesn't queue while
    // bypassed (the effect may be skipped or crossfading), so they're restated from Globals().
    const auto epoch = _bypass_epoch.load(std::memory_order_relaxed);
    const auto skipped_while_bypassed = epoch != _seen_epoch;
    _seen_epoch = epoch;

    if (needs_resync || skipped_while_bypassed) {
        // Discard queue.
        auto discarded = process::Event::Ordered{};
        while (_to_processor.pop(discarded)) {}

        // Consume change list.
        _changes.consume([&](auto, auto) {});

        // Synchronize from Globals().
        using namespace params;
        const auto& specs = User_params::param_specs();
        for (auto addr = decltype(num_params){}; addr < num_params; ++addr) {
            if (_events.size() == _events.capacity()) break;
            const auto host_value = Globals()->GetParameter(static_cast<AudioUnitParameterID>(addr));
            _events.push_back(process::Event::Ordered{
                .event = process::Event::Set{
                    .value = params::host_to_plain(host_value, specs[addr].semantics),
                    .address = static_cast<uint32_t>(addr)
                },
                .offset = 0,
            });
        }
    }
    else {
        _changes.consume([&](auto address, auto value) {
            assert(_events.size() < _events.capacity() && "Events vector full!");
            _events.push_back(process::Event::Ordered{
                .event = process::Event::Set{.value = value, .address = address},
                .offset = 0,
            });
        });

        // Bounded: the queue rounds up to a power of two and the host may push while we drain. The rest waits, in order.
        auto param_event = process::Event::Ordered{};
        while (_events.size() < _events.capacity() && _to_processor.pop(param_event)) {
            _events.push_back(param_event);
        }
    }

#if TINY_HAS_NOTES_IN
    // Host MIDI, taken now and named after any restart: a restart forgets the names, so a note-on
    // named first would lose its off. What doesn't fit waits for the next block.
    auto raw_midi = std::array<Raw_midi, 256>{};
    auto raw_count = size_t{};
    while (raw_count < raw_midi.size() && _midi_in.pop(raw_midi[raw_count])) ++raw_count;
#endif

    // Get host data.
    struct {
        Boolean is_playing{};
        Boolean is_recording{};
        Float64 sample_pos{};
        Boolean is_cycling{};
        Float64 cycle_start{};
        Float64 cycle_end{};
        Float64 beat_pos{};
        Float64 tempo{};
        Float32 time_sig_numer{};
        UInt32 time_sig_denom{};
    } host_data{};

    const auto transport_ok = [this, &host_data]() {
        auto info = GetHostCallbackInfo();
        if (info.transportStateProc2) {
            return (*info.transportStateProc2)(
                info.hostUserData,
                &host_data.is_playing,
                &host_data.is_recording,
                nullptr, // transport_state_changed
                &host_data.sample_pos,
                &host_data.is_cycling,
                &host_data.cycle_start,
                &host_data.cycle_end
            );
        }
        else {
            return CallHostTransportState(
                &host_data.is_playing,
                nullptr, // transport_state_changed
                &host_data.sample_pos,
                &host_data.is_cycling,
                &host_data.cycle_start,
                &host_data.cycle_end
            );
        }
    }() == noErr;

    const auto beats_ok = CallHostBeatAndTempo(
        &host_data.beat_pos,
        &host_data.tempo
    ) == noErr;

    const auto time_sig_ok = CallHostMusicalTimeLocation(
        nullptr, // sample_offset_to_next_beat
        &host_data.time_sig_numer,
        &host_data.time_sig_denom,
        nullptr // current_measure_downbeat
    ) == noErr;

    // A failed call may have written some of its outputs; report it as missing.
    const auto host_pos = transport_ok ? process::Timeline_resolver::samples(host_data.sample_pos) : std::optional<std::int64_t>{};
    const auto block_timeline = [&]() {
        using process::Timeline;
        const auto to_bool = [](auto a) { return a != 0; };
        auto t = Timeline{};
        if (transport_ok) {
            t.cycle = Timeline::Cycle{host_data.cycle_start, host_data.cycle_end};
            t.state = Timeline::State{
                .moving = to_bool(host_data.is_playing),
                .cycling = to_bool(host_data.is_cycling),
                .recording = to_bool(host_data.is_recording)
            };
        }
        if (beats_ok) {
            t.beat_pos = host_data.beat_pos;
            t.tempo = host_data.tempo;
        }
        if (time_sig_ok) {
            t.signature = Timeline::Signature{static_cast<std::int32_t>(host_data.time_sig_numer), static_cast<std::int32_t>(host_data.time_sig_denom)};
        }
        return _timeline.resolve(t, host_pos, nFrames, _sr);
    }();

    // Restart wherever the processor's input is discontinuous, with the values the host holds now.
    // Offline, a discontinuity holds the processor back until the render reaches the timeline:
    // Logic sends no automation for its pre-roll, and `Globals()` is the last locate's until it does.
    const auto plan = _sync.next({
        .host_reset = _needs_clear.exchange(false, std::memory_order_relaxed),
        .mode = render_mode,
        .skipping = can_skip,
        .position = host_pos,
        .frames = nFrames,
    }, [&] {
#if TINY_HAS_NOTES_IN
        auto content = raw_count > 0;
#else
        auto content = false;
#endif
        if constexpr (Plug_info::Wants::audio_in) {
            for (auto i = UInt32{}; !content && i < Input(0).NumberChannels(); ++i) {
                const auto* channel = static_cast<const float*>(Input(0).GetFloat32ChannelData(i));
                content = process::any_signal({&channel, 1}, nFrames);
            }
        }
        if (Plug_info::wants_sidechain && sidechain_ok) {
            for (auto i = UInt32{}; !content && i < Input(sidechain_input).NumberChannels(); ++i) {
                const auto* channel = static_cast<const float*>(Input(sidechain_input).GetFloat32ChannelData(i));
                content = process::any_signal({&channel, 1}, nFrames);
            }
        }
        return content;
    });
    if (plan.restart != process::Stream_sync::Restart::None) {
        const auto values = process::restart_values<num_params>([this](uint32_t address) {
            const auto host = Globals()->GetParameter(static_cast<AudioUnitParameterID>(address));
            return params::host_to_plain(host, User_params::param_spec(address).semantics);
        }, _events);
        _processor->reset(process::Reset::Restart{values});
        if (plan.restart == process::Stream_sync::Restart::Stream) {
            _notes.clear();
            _bypass.clear(); // Its delay lines hold audio from before the discontinuity.
            _bypass.snap();
        }
    }
    if (plan.hold) {
        // Pre-roll on values nobody has sent: silence, and the processor doesn't advance. The block's
        // parameter events are dropped: `Globals()` already holds them, and the restart will read it.
        for (auto i = UInt32{}; i < Output(0).NumberChannels(); ++i) {
            auto* channel = static_cast<float*>(Output(0).GetFloat32ChannelData(i));
            std::fill(channel, channel + nFrames, 0.f);
        }
        ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
        return noErr;
    }

#if TINY_HAS_NOTES_IN
    // Host MIDI, named now, in the order it came.
    const auto mpe = process::mpe_enabled(*_processor);
    for (const auto& raw : std::span{raw_midi.data(), raw_count}) {
        _notes.from_midi(mpe, raw.status, raw.d1, raw.d2, [&](const process::Event::Any& input) {
            if (_events.size() < _events.capacity()) _events.push_back({.event = input, .offset = raw.offset});
        });
    }
#endif

    // Sort by offset, keeping arrival order at equal offsets: a fresh Set at an offset still
    // precedes its own Ramp, and a note's Off still precedes a retrigger's On.
    for (auto i = size_t{}; i < _events.size(); ++i) _events[i].order = static_cast<uint32_t>(i);
    std::ranges::sort(_events, process::before);

    // Not thrilled with this, by the way.
    const auto event_count = _events.size();
    auto event_index = size_t{};
    const auto* event = event_count > 0 ? &_events[event_index] : nullptr;

    auto next_event = [&]() {
        ++event_index;
        event = (event_index < event_count) ? &_events[event_index] : nullptr;
    };

    // Create the context.
    auto context = process::Context{};
#if TINY_HAS_STATE
    auto state_block = _state.begin_block(); // Applies a staged edit now; publishes when Render returns.
    context.state = state::Access_for<models::Resolved::State>{&state_block};
#endif
#if TINY_HAS_METERS
    context.meters = _meters.scratch();
#endif
#if TINY_HAS_BLOCKS
    context.blocks = blocks::Writer{&_blocks};
#endif
    context.mode = render_mode; // Resolved above, where the transition is detected.

    // A bypassed note effect forwards its input instead of running; an edge releases what was sounding.
#if TINY_HAS_NOTES_OUT
    const auto bypassed = _notes.bypassed(_bypass.is_bypassed());
    _passing = bypassed && Plug_info::kind == Plugin_kind::Note_effect;
#else
    const auto bypassed = false;
#endif

#if TINY_HAS_NOTES_IN
    // The editor's notes land at the top of the block.
    _notes.drain_editor([this](const process::Event::Any& input) { _input(input, 0); });
#endif

    auto do_process = [this, &context, &block_timeline, bypassed, sidechain_ok](size_t num_frames, size_t offset) {
#if TINY_HAS_NOTES_OUT
        _notes.outbox().begin_slice(static_cast<int64_t>(offset), static_cast<int64_t>(num_frames));
        context.notes = _notes.writer(bypassed);
#else
        (void)bypassed;
#endif

        auto num_ichannels = size_t{};
        if constexpr (Plug_info::Wants::audio_in) {
            num_ichannels = Input(0).NumberChannels();
            [[maybe_unused]] const auto num_ibuffers = Input(0).GetBufferList().mNumberBuffers;
            assert(num_ichannels == num_ibuffers && "Channel mismatch!");
            for (size_t i = 0; i < num_ichannels; ++i) {
                _inputs[i] = static_cast<const float*>(Input(0).GetFloat32ChannelData(static_cast<UInt32>(i))) + offset;
            }
        }

        // A note effect's output is a silent bus the processor never sees.
        auto num_ochannels = size_t{};
        if constexpr (Plug_info::Wants::audio_out) {
            num_ochannels = Output(0).NumberChannels();
            [[maybe_unused]] const auto num_obuffers = Output(0).GetBufferList().mNumberBuffers;
            assert(num_ochannels == num_obuffers && "Channel mismatch!");
            for (size_t i = 0; i < num_ochannels; ++i) {
                _outputs[i] = static_cast<float*>(Output(0).GetFloat32ChannelData(static_cast<UInt32>(i))) + offset;
            }
        }

        auto num_schannels = size_t{};
        if (Plug_info::wants_sidechain && sidechain_ok) {
            num_schannels = Input(sidechain_input).NumberChannels();
            [[maybe_unused]] const auto num_sbuffers = Input(sidechain_input).GetBufferList().mNumberBuffers;
            assert(num_schannels == num_sbuffers && "Channel mismatch!");
            for (size_t i = 0; i < num_schannels; ++i) {
                _sidechain[i] = static_cast<const float*>(Input(sidechain_input).GetFloat32ChannelData(static_cast<UInt32>(i))) + offset;
            }
        }

        context.timeline = process::Timeline_resolver::at_offset(block_timeline, offset, _sr);

        context.inputs = {_inputs.begin(), num_ichannels};
        context.outputs = {_outputs.begin(), num_ochannels};
        context.sidechain = {_sidechain.begin(), num_schannels};
        context.num_frames = num_frames;
        _processor->process(context);
    };

    const auto frame_count = nFrames;
    auto now = decltype(frame_count){};
    auto remaining = frame_count;

    // Asked again: a stream restart snaps the bypass, which can change the answer.
    if (_bypass.can_skip_effect()) {
        // Manifest events until end of block.
        while (event) {
            _input(event->event, event->offset);
            next_event();
        }
    }
    else {
        // Process with events.
        while (remaining > 0) {
            if (!event) {
                const auto offset = frame_count - remaining;
                do_process(remaining, offset);
                break;
            }

            // Events with negative offsets should start now.
            const auto event_offset = std::max(int32_t{}, event->offset);
            const auto frames_until_event = std::max({}, static_cast<uint32_t>(event_offset) - now);

            if (frames_until_event > 0) {
                const auto offset = frame_count - remaining;
                do_process(frames_until_event, offset);

                const auto advance = std::min(frames_until_event, remaining);
                remaining -= advance;
                now += advance;
            }

            do {
                _input(event->event, event->offset);
                next_event();
            } while (event && event->offset <= static_cast<int32_t>(now));
        }
    }

    auto out_buffers = [&]() {
        auto arr = std::array<float*, max_ochannels>{};
        for (size_t i = 0; i < std::min<size_t>(Output(0).NumberChannels(), max_ochannels); ++i) {
            arr[i] = static_cast<float*>(Output(0).GetFloat32ChannelData(static_cast<UInt32>(i)));
        }
        return arr;
    }();

    if constexpr (Plug_info::Wants::audio_out) {
        // Host bypass. Without an audio input the dry signal is silence, so bypass fades out.
        auto in_buffers = [&]() {
            auto arr = std::array<const float*, max_ichannels>{};
            for (size_t i = 0; i < max_ichannels; ++i) {
                if constexpr (Plug_info::Wants::audio_in) {
                    if (i < Input(0).NumberChannels()) arr[i] = static_cast<const float*>(Input(0).GetFloat32ChannelData(static_cast<UInt32>(i)));
                }
                else arr[i] = _silence.data();
            }
            return arr;
        }();

        const auto num_channels = Plug_info::Wants::audio_in
            ? static_cast<size_t>(std::min(Input(0).NumberChannels(), Output(0).NumberChannels()))
            : std::min<size_t>(Output(0).NumberChannels(), max_ichannels);
        const auto frames = Plug_info::Wants::audio_in ? size_t{frame_count} : std::min<size_t>(frame_count, _silence.size());
        _bypass.process({in_buffers.begin(), num_channels}, {out_buffers.begin(), num_channels}, frames);
        ioActionFlags &= ~kAudioUnitRenderAction_OutputIsSilence; // We wrote audio; a host may have passed the flag in set.
    }
    else {
        for (size_t i = 0; i < std::min<size_t>(Output(0).NumberChannels(), max_ochannels); ++i) {
            std::fill(out_buffers[i], out_buffers[i] + frame_count, 0.f); // The silent bus.
        }
        ioActionFlags |= kAudioUnitRenderAction_OutputIsSilence;
    }

#if TINY_HAS_NOTES_OUT
    _send_notes(inTimeStamp);
#endif

    // Send exports. Suppressed during an offline bounce (Live corrupts its heap
    // ingesting them); the publisher still resets peaks so nothing hoards a spike.
    const auto offline = (context.mode == process::Mode::Offline);
#if TINY_HAS_METERS
    _meters.publish(offline, [this](uint32_t address, float value) {
        _mailbox.post(address, value);
        return true; // A slot array has no capacity to refuse.
    });
#endif
#if TINY_HAS_BLOCKS
    _blocks.transmit(offline, [this](auto address, const auto& frame) {
        return _block_mailbox.post(address, frame);
    });
#endif

    // Did the processor propose a new (unreported) latency? Quiet during an offline
    // bounce for the same reason the meters are: a bounce cannot usefully renegotiate
    // delay compensation, and the host recomputing it mid-render interrupts playback.
    // The pending value survives for the next `GetLatency`.
    const auto reported = _reported_latency.load(std::memory_order_relaxed);
    if (const auto proposed = _bypass.admit(context.propose_latency); proposed.has_value() && *proposed != reported) {
        // Set pending latency, mark reported, and post to the relay.
        _pending_latency.store(*proposed, std::memory_order_release);
        _reported_latency.store(*proposed, std::memory_order_relaxed);
        if (!offline && _relay) _relay->post();
    }

    _tail.store(_processor->tail_samps(), std::memory_order_relaxed); // For GetTailTime, off this thread.

    return noErr;
}

// MARK: - notes

#if TINY_HAS_NOTES_IN
OSStatus Effect::MIDIEvent(UInt32 inStatus, UInt32 inData1, UInt32 inData2, UInt32 inOffsetSampleFrame)
{
    _midi_in.push(Raw_midi{static_cast<uint8_t>(inStatus), static_cast<uint8_t>(inData1), static_cast<uint8_t>(inData2),
                           static_cast<int32_t>(inOffsetSampleFrame)});
    return noErr;
}
#endif

// [render] One input for the processor, and for the output while a bypassed note effect forwards.
auto Effect::_input(const process::Event::Any& input, [[maybe_unused]] int32_t offset) -> void
{
    process::deliver(*_processor, input);
#if TINY_HAS_NOTES_OUT
    if (_passing) {
        std::visit(Inline_visitor{
            [](const process::Event::Param&) {},
            [&](const auto& e) { _notes.outbox().pass(offset, e); },
        }, input);
    }
#endif
}

// [render] What the processor sent this block, as one MIDI packet list, after all-notes-off if the
// stream broke. A packet's time stamp is its frame in the buffer.
auto Effect::_send_notes([[maybe_unused]] const AudioTimeStamp& time) -> void
{
#if TINY_HAS_NOTES_OUT
    auto& box = _notes.outbox();
    const auto all_off = _notes.take_all_off();
    if (!_midi_out.midiOutputCallback) {
        box.clear();
        return;
    }

    auto* list = reinterpret_cast<MIDIPacketList*>(_packets.data());
    auto* packet = MIDIPacketListInit(list);
    const auto add = [&](int32_t frame, const midi::Bytes& bytes) {
        if (!packet || bytes.size == 0) return;
        packet = MIDIPacketListAdd(list, _packets.size(), packet, static_cast<MIDITimeStamp>(frame), bytes.size, bytes.data.data());
    };

    if (all_off) {
        for (auto channel = uint8_t{}; channel < 16; ++channel) add(0, midi::all_notes_off(channel));
    }
    for (const auto& entry : box.events()) {
        std::visit([&](const auto& e) { add(entry.frame, midi::encode(e)); }, entry.event);
    }
    box.clear();

    if (list->numPackets > 0) _midi_out.midiOutputCallback(_midi_out.userData, &time, 0, list);
#endif
}

// MARK: - create_view 

auto Effect::create_view() -> void*
{
    return _view->create_view();
}

auto Effect::_retain_presets() const -> void
{
    for (auto i = size_t{0}; i < Preset_list::num_presets; ++i) {
        const auto name = Preset_list::names[i];
        const auto str = CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
        _au_presets[i] = {
            .presetNumber = static_cast<SInt32>(i),
            .presetName = str
        };
    }
}

auto Effect::_release_presets() const -> void
{
    for (auto& preset : _au_presets) {
        if (preset.presetName) {
            CFRelease(preset.presetName);
            preset.presetName = nullptr;
        }
    }
}

// MARK: - entry

// The AU SDK constructs the instance inside malloc'd storage (APFactory), 16-byte aligned at best.
static_assert(alignof(Effect) <= alignof(std::max_align_t), "Effect must not be over-aligned: the AU SDK can't honour it.");

// The factory decides which MIDI entry points the host can reach.
#if TINY_KIND_INSTRUMENT
AUSDK_COMPONENT_ENTRY(ausdk::AUMusicDeviceFactory, Effect);
#elif TINY_HAS_NOTES_IN
AUSDK_COMPONENT_ENTRY(ausdk::AUMIDIEffectFactory, Effect);
#else
AUSDK_COMPONENT_ENTRY(ausdk::AUBaseFactory, Effect);
#endif

} // namespace tiny::auv2