#include "effect.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>

#include <nlohmann/json.hpp>

#if __has_include(<tiny_presets.hpp>)
    #include <tiny_presets.hpp>
    #define TINY_MPC_HAS_PRESETS 1
#else
    #define TINY_MPC_HAS_PRESETS 0
#endif

namespace tiny::mpc {

namespace {

// Factory presets are the MPC's programs: it lists only what a plug-in names in code.
auto num_presets() -> std::int32_t
{
#if TINY_MPC_HAS_PRESETS
    return static_cast<std::int32_t>(presets::factory.size());
#else
    return 0;
#endif
}

auto preset_name([[maybe_unused]] std::int32_t i) -> const char*
{
#if TINY_MPC_HAS_PRESETS
    if (i >= 0 && i < num_presets()) return presets::factory[static_cast<std::size_t>(i)].name.data();
#endif
    return "Default";
}

auto preset_json([[maybe_unused]] std::int32_t i) -> std::string_view
{
#if TINY_MPC_HAS_PRESETS
    if (i >= 0 && i < num_presets()) return presets::factory[static_cast<std::size_t>(i)].json();
#endif
    return {};
}

// Host string buffers: the MPC's SDK writes at most 31 characters and a NUL; so do we.
auto copy_string(void* ptr, std::size_t capacity, std::string_view text) -> void
{
    if (!ptr || capacity == 0) return;
    auto* out = static_cast<char*>(ptr);
    const auto n = std::min(text.size(), capacity - 1);
    std::memcpy(out, text.data(), n);
    out[n] = '\0';
}

constexpr auto string_capacity = std::size_t{32};

auto plain_of(std::uint32_t address, float knob) -> double
{
    return params::knob_to_plain(static_cast<double>(knob), User_params::param_spec(address).semantics);
}

auto self(AEffect* effect) -> Effect* { return static_cast<Effect*>(effect->object); }

} // namespace

Effect::Effect(audioMasterCallback host) : _host{host}
{
    for (auto i = std::uint32_t{}; i < num_params; ++i) {
        const auto knob = static_cast<float>(params::default_value(User_params::param_spec(i), params::Space::Knob));
        _knob[i].store(knob, std::memory_order_relaxed);
        _delivered[i] = plain_of(i, knob);
    }
    _events.reserve(4 * max_midi); // MPE can name one message as several events.

    _effect.magic = kEffectMagic;
    _effect.dispatcher = [](AEffect* e, VstInt32 opcode, VstInt32 index, VstIntPtr value, void* ptr, float opt) -> VstIntPtr {
        auto* effect = self(e);
        if (!effect) return 0;
        if (opcode == effClose) {
            delete effect; // `e` is the effect's own member: gone too.
            return 1;
        }
        return effect->dispatch(opcode, index, value, ptr, opt);
    };
    _effect.setParameter = [](AEffect* e, VstInt32 index, float value) { if (auto* effect = self(e)) effect->set_parameter(index, value); };
    _effect.getParameter = [](AEffect* e, VstInt32 index) { auto* effect = self(e); return effect ? effect->get_parameter(index) : 0.f; };
    _effect.processReplacing = [](AEffect* e, float** in, float** out, VstInt32 frames) { if (auto* effect = self(e)) effect->process(in, out, frames); };
    _effect.numPrograms = std::max(1, num_presets());
    _effect.numParams = static_cast<VstInt32>(num_params);
    _effect.numInputs = Plug_info::Wants::audio_in ? static_cast<VstInt32>(num_channels) : 0;
    _effect.numOutputs = static_cast<VstInt32>(num_channels);
    _effect.flags = effFlagsCanReplacing | effFlagsProgramChunks | (Plug_info::kind == Plugin_kind::Instrument ? effFlagsIsSynth : 0);
    _effect.ioRatio = 1.f;
    _effect.object = this;
    _effect.uniqueID = static_cast<VstInt32>(TINY_MPC_UID);
    _effect.version = static_cast<VstInt32>(TINY_MPC_VERSION);

#if TINY_HAS_WORKER
    try_bind_worker(*_processor, work::Processor_actor{[this](const auto& m) { return _worker_from_proc.push(m); }});
#endif
}

Effect::~Effect()
{
    _tasks.shutdown(); // First: no task may outlive the worker it captures.
}

// MARK: - dispatcher

auto Effect::dispatch(VstInt32 opcode, VstInt32 index, VstIntPtr value, void* ptr, float opt) -> VstIntPtr
{
    const auto param = [&]() -> const params::Spec* {
        return index >= 0 && static_cast<std::uint32_t>(index) < num_params ? &User_params::param_spec(static_cast<std::uint32_t>(index)) : nullptr;
    };

    switch (opcode) {
        case effOpen: return 0; // The MPC opens twice.

        // Programs: the factory presets. Selecting one loads it, as the MPC's own SDK does.
        case effSetProgram: {
            const auto json = preset_json(static_cast<std::int32_t>(value));
            if (json.empty()) return 0;
            if (_load(nlohmann::ordered_json::parse(json, nullptr, false))) _program = static_cast<std::int32_t>(value);
            return 0;
        }
        case effGetProgram: return _program;
        case effGetProgramName: copy_string(ptr, kVstMaxProgNameLen + 1, preset_name(_program)); return 0;
        case effGetProgramNameIndexed:
            if (index < 0 || index >= _effect.numPrograms) return 0;
            copy_string(ptr, kVstMaxProgNameLen + 1, preset_name(index));
            return 1;

        // Parameters. The display carries the unit; the MPC never appends the label.
        case effGetParamName:
            if (const auto* spec = param()) copy_string(ptr, string_capacity, spec->name);
            return 0;
        case effGetParamDisplay:
            if (const auto* spec = param()) {
                const auto plain = plain_of(static_cast<std::uint32_t>(index), get_parameter(index));
                copy_string(ptr, string_capacity, params::to_text(plain, spec->semantics));
            }
            return 0;
        case effGetParamLabel: copy_string(ptr, string_capacity, ""); return 0;
        case effCanBeAutomated: {
            const auto* spec = param();
            return spec && spec->policy == params::Policy::Automation ? 1 : 0;
        }
        case effString2Parameter: {
            const auto* spec = param();
            if (!spec || !ptr) return 0;
            const auto plain = params::from_text(static_cast<const char*>(ptr), spec->semantics);
            if (!plain) return 0;
            set_parameter(index, static_cast<float>(params::plain_to_knob(*plain, spec->semantics)));
            return 1;
        }

        // Lifecycle. A resume is a prepare: configure if the rate moved, restart either way.
        case effSetSampleRate: _sr = static_cast<double>(opt); return 0;
        case effSetBlockSize: _max_frames = static_cast<std::int32_t>(value); return 0;
        case effMainsChanged:
            if (value != 0) _resume();
            return 0;
        case effStartProcess: case effStopProcess: return 0;
        case effSetProcessPrecision: return value == kVstProcessPrecision32 ? 1 : 0;

        // State: a preset's JSON, bank or program alike.
        case effGetChunk: {
            if (!ptr) return 0;
            _chunk = _state_adapter.preset_state().dump();
            *static_cast<void**>(ptr) = _chunk.data();
            return static_cast<VstIntPtr>(_chunk.size());
        }
        case effSetChunk: {
            if (!ptr || value <= 0) return 0;
            const auto* bytes = static_cast<const char*>(ptr);
            return _load(nlohmann::ordered_json::parse(bytes, bytes + value, nullptr, false)) ? 1 : 0;
        }

        case effProcessEvents: {
#if TINY_HAS_NOTES_IN
            const auto* events = static_cast<const VstEvents*>(ptr);
            if (!events) return 0;
            for (auto i = VstInt32{}; i < events->numEvents && _midi_count < _midi.size(); ++i) {
                const auto* event = events->events[i];
                if (!event || event->type != kVstMidiType) continue;
                const auto* midi = reinterpret_cast<const VstMidiEvent*>(event);
                _midi[_midi_count++] = Raw_midi{
                    .status = static_cast<std::uint8_t>(midi->midiData[0]),
                    .d1 = static_cast<std::uint8_t>(midi->midiData[1]),
                    .d2 = static_cast<std::uint8_t>(midi->midiData[2]),
                    .offset = std::max(VstInt32{}, midi->deltaFrames),
                };
            }
            return 1;
#else
            return 0;
#endif
        }

        // Identity and buses.
        case effGetInputProperties:
        case effGetOutputProperties: {
            const auto count = opcode == effGetInputProperties ? _effect.numInputs : _effect.numOutputs;
            if (!ptr || index < 0 || index >= count) return 0;
            auto* pin = static_cast<VstPinProperties*>(ptr);
            *pin = {};
            std::snprintf(pin->label, sizeof(pin->label), "%s %d", opcode == effGetInputProperties ? "In" : "Out", index + 1);
            std::snprintf(pin->shortLabel, sizeof(pin->shortLabel), "%s%d", opcode == effGetInputProperties ? "In" : "Out", index + 1);
            pin->flags = kVstPinIsActive | (index % 2 == 0 ? kVstPinIsStereo : 0);
            return 1;
        }
        case effGetPlugCategory: return Plug_info::kind == Plugin_kind::Instrument ? kPlugCategSynth : kPlugCategEffect;
        case effGetEffectName: copy_string(ptr, kVstMaxEffectNameLen + 1, Plug_info::plugin_name); return 1;
        case effGetVendorString: copy_string(ptr, kVstMaxVendorStrLen + 1, Plug_info::company_name); return 1;
        case effGetProductString: copy_string(ptr, kVstMaxProductStrLen + 1, Plug_info::plugin_name); return 1;
        case effGetVendorVersion: return _effect.version;
        case effGetVstVersion: return kVstVersion;
        case effGetTailSize: return static_cast<VstIntPtr>(_tail.load(std::memory_order_relaxed));
        case effGetNumMidiInputChannels: return Plug_info::Wants::notes_in ? 16 : 0;
        case effGetNumMidiOutputChannels: return 0;
        case effCanDo: {
            if (!ptr) return 0;
            const auto what = std::string_view{static_cast<const char*>(ptr)};
            if (what == "receiveVstEvents" || what == "receiveVstMidiEvent") return Plug_info::Wants::notes_in ? 1 : -1;
            if (what == "sendVstEvents" || what == "sendVstMidiEvent") return -1; // The MPC discards plug-in MIDI.
            if (what == "receiveVstTimeInfo") return 1;
            if (what == "bypass" || what == "offline" || what == "MPE") return -1; // The MPC bypasses for us.
            return 0;
        }
        default: return 0;
    }
}

// MARK: - parameters

auto Effect::set_parameter(VstInt32 index, float knob) -> void
{
    if (index < 0 || static_cast<std::uint32_t>(index) >= num_params) return;
    const auto address = static_cast<std::uint32_t>(index);
    _knob[address].store(std::clamp(knob, 0.f, 1.f), std::memory_order_relaxed);
    _dirty[address / 64].fetch_or(std::uint64_t{1} << (address % 64), std::memory_order_release);
}

auto Effect::get_parameter(VstInt32 index) const -> float
{
    if (index < 0 || static_cast<std::uint32_t>(index) >= num_params) return 0.f;
    return _knob[static_cast<std::uint32_t>(index)].load(std::memory_order_relaxed);
}

auto Effect::_deliver(std::uint32_t address, double plain) -> void
{
    if (_delivered[address] == plain) return; // Moved and came back: nothing happened.
    _delivered[address] = plain;
    _processor->handle(process::Event::Set{.value = plain, .address = address});
}

// [UI] A preset or a session: every persistent parameter (a missing one at its default) and the document.
// The values land together at the top of one block.
auto Effect::_load(const nlohmann::ordered_json& preset) -> bool
{
    if (!preset.is_object()) return false;
    try {
        const auto values = _state_adapter.param_values(preset);
        auto sets = std::array<process::Event::Set, num_params>{};
        auto count = std::size_t{};
        for (auto i = std::uint32_t{}; i < num_params; ++i) {
            const auto& spec = User_params::param_spec(i);
            if (!State_rules::is_persistent(spec)) continue;
            const auto stored = i < values.size() ? values[i] : std::nullopt;
            const auto knob = static_cast<float>(stored.value_or(params::default_value(spec, params::Space::Knob)));
            _knob[i].store(knob, std::memory_order_relaxed);
            sets[count++] = process::Event::Set{.value = plain_of(i, knob), .address = i};
        }
        _from_load.push_n({sets.data(), count});
#if TINY_HAS_STATE
        _state.on_session_load(state::decode_record_or_default<models::Resolved::State>(_state_adapter.state_record(preset)));
#endif
        return true;
    }
    catch (...) {
        return false;
    }
}

// MARK: - lifecycle

// [UI, audio stopped] Every prepare: the MPC suspends, sets the rate and block size, then resumes. Configure
// (allocating) when the rate moved; otherwise the stream just restarts.
auto Effect::_resume() -> void
{
    if (_configured_sr != _sr) {
        _ready.store(false, std::memory_order_release);

        auto values = std::array<double, num_params>{};
        for (auto i = std::uint32_t{}; i < num_params; ++i) values[i] = plain_of(i, _knob[i].load(std::memory_order_relaxed));
        _processor->configure(process::Config{.sr = _sr, .params = values});
        _sync.configured(_sr);

        const auto latency = _processor->latency_samps();
        _bypass.reset(static_cast<float>(_sr));
        _bypass.set_max_latency(process::max_latency_of(*_processor));
        _bypass.set_latency(latency);
        _accepted_latency.reset(); // A configure supersedes any proposal.
        _reported_latency = latency;
        _tail.store(_processor->tail_samps(), std::memory_order_relaxed);
        if (std::exchange(_effect.initialDelay, static_cast<VstInt32>(latency)) != static_cast<VstInt32>(latency) && _host) {
            _host(&_effect, audioMasterIOChanged, 0, 0, nullptr, 0.f);
        }
#if TINY_HAS_WORKER
        _worker_runner.start(_sr);
#endif
        _configured_sr = _sr;
    }
    else {
        _needs_restart.store(true, std::memory_order_relaxed);
    }
    _midi_count = 0;
    _ready.store(true, std::memory_order_release);
}

// MARK: - process

auto Effect::process(float** inputs, float** outputs, VstInt32 frames) -> void
{
    const auto denormals = Denormal_guard{};
    if (frames <= 0 || !outputs) return;
    const auto num_frames = static_cast<std::size_t>(frames);

    if (!_ready.load(std::memory_order_acquire)) {
        for (auto c = std::size_t{}; c < num_channels; ++c) if (outputs[c]) std::fill_n(outputs[c], num_frames, 0.f);
        _midi_count = 0;
        return;
    }

#if TINY_HAS_WORKER
    try_drain_worker_to_processor(*_processor, _worker_to_proc);
#endif

    if (const auto latency = std::exchange(_accepted_latency, std::nullopt)) {
        _processor->reset(process::Reset::Latency{*latency});
        _bypass.set_latency(*latency);
        assert(_processor->latency_samps() == *latency && "Kernel must apply the accepted latency!");
    }

    // The transport. The MPC always answers; a host that doesn't free-runs.
    auto host_pos = std::optional<std::int64_t>{};
    auto timeline = process::Timeline{};
    const auto wanted = VstIntPtr{kVstPpqPosValid | kVstTempoValid | kVstTimeSigValid | kVstCyclePosValid};
    if (const auto* info = _host ? reinterpret_cast<const VstTimeInfo*>(_host(&_effect, audioMasterGetTime, 0, wanted, nullptr, 0.f)) : nullptr) {
        host_pos = process::Timeline_resolver::samples(info->samplePos);
        if (info->flags & kVstPpqPosValid) timeline.beat_pos = info->ppqPos;
        if (info->flags & kVstTempoValid) timeline.tempo = info->tempo;
        if (info->flags & kVstTimeSigValid) timeline.signature = process::Timeline::Signature{info->timeSigNumerator, info->timeSigDenominator};
        if (info->flags & kVstCyclePosValid) timeline.cycle = process::Timeline::Cycle{info->cycleStartPos, info->cycleEndPos};
        timeline.state = process::Timeline::State{
            .moving = (info->flags & kVstTransportPlaying) != 0,
            .cycling = (info->flags & kVstTransportCycleActive) != 0,
            .recording = (info->flags & kVstTransportRecording) != 0,
        };
    }
    const auto block_timeline = _timeline.resolve(timeline, host_pos, num_frames, _sr);

    // Restart at a resume, with the values the host holds now.
    const auto plan = _sync.next({
        .host_reset = _needs_restart.exchange(false, std::memory_order_relaxed),
        .mode = process::Mode::Realtime,
        .skipping = false,
        .position = host_pos,
        .frames = static_cast<std::uint32_t>(num_frames),
    }, [] { return false; });
    if (plan.restart != process::Stream_sync::Restart::None) {
        const auto values = process::restart_values<num_params>([this](std::uint32_t address) {
            return plain_of(address, _knob[address].load(std::memory_order_relaxed));
        }, {});
        _processor->reset(process::Reset::Restart{values});
        std::ranges::copy(values, _delivered.begin());
        if (plan.restart == process::Stream_sync::Restart::Stream) _notes.clear();
    }

    // Loads, then single writes; each only where it moved. All land at the block's first frame.
    _from_load.consume([this](std::uint32_t address, double plain) { _deliver(address, plain); });
    for (auto w = std::size_t{}; w < _dirty.size(); ++w) {
        auto bits = _dirty[w].exchange(0, std::memory_order_acq_rel);
        while (bits != 0) {
            const auto address = static_cast<std::uint32_t>(w * 64) + static_cast<std::uint32_t>(std::countr_zero(bits));
            bits &= bits - 1;
            _deliver(address, plain_of(address, _knob[address].load(std::memory_order_relaxed)));
        }
    }

    // Host MIDI, named after any restart (a restart forgets names), in the order it came.
    _events.clear();
#if TINY_HAS_NOTES_IN
    const auto mpe = process::mpe_enabled(*_processor);
    for (const auto& raw : std::span{_midi.data(), _midi_count}) {
        const auto offset = std::min(raw.offset, static_cast<std::int32_t>(num_frames - 1));
        _notes.from_midi(mpe, raw.status, raw.d1, raw.d2, [&](const process::Event::Any& input) {
            if (_events.size() < _events.capacity()) _events.push_back({.event = input, .offset = offset});
        });
    }
#endif
    _midi_count = 0;
    for (auto i = std::size_t{}; i < _events.size(); ++i) _events[i].order = static_cast<std::uint32_t>(i);
    std::ranges::sort(_events, process::before);

    auto context = process::Context{};
#if TINY_HAS_STATE
    auto state_block = _state.begin_block(); // Applies a staged load now; publishes when process returns.
    context.state = state::Access_for<models::Resolved::State>{&state_block};
#endif
#if TINY_HAS_METERS
    context.meters = _meters.scratch();
#endif
#if TINY_HAS_BLOCKS
    context.blocks = blocks::Writer{&_blocks};
#endif
    context.mode = process::Mode::Realtime;

    // In place on the MPC: an input and its output are one buffer.
    auto ins = std::array<const float*, num_channels>{};
    auto outs = std::array<float*, num_channels>{};
    const auto num_ins = Plug_info::Wants::audio_in && inputs ? num_channels : std::size_t{};
    auto run = [&](std::size_t offset, std::size_t count) {
        for (auto c = std::size_t{}; c < num_channels; ++c) {
            outs[c] = outputs[c] + offset;
            if (c < num_ins) ins[c] = inputs[c] + offset;
        }
#if TINY_HAS_NOTES_OUT
        _notes.outbox().begin_slice(static_cast<std::int64_t>(offset), static_cast<std::int64_t>(count));
        context.notes = _notes.writer(false);
#endif
        context.timeline = process::Timeline_resolver::at_offset(block_timeline, offset, _sr);
        context.inputs = {ins.data(), num_ins};
        context.outputs = {outs.data(), num_channels};
        context.sidechain = {};
        context.num_frames = count;
        _processor->process(context);
    };

    // Slices end where a note lands.
    auto now = std::size_t{};
    for (const auto& event : _events) {
        const auto at = static_cast<std::size_t>(event.offset);
        if (at > now) {
            run(now, at - now);
            now = at;
        }
        process::deliver(*_processor, event.event);
    }
    if (now < num_frames) run(now, num_frames - now);

#if TINY_HAS_NOTES_OUT
    _notes.outbox().clear(); // The MPC discards plug-in MIDI.
    _notes.take_all_off();
#endif
#if TINY_HAS_METERS
    _meters.publish(true, [](std::uint32_t, float) { return true; });
#endif
#if TINY_HAS_BLOCKS
    _blocks.transmit(true, [](auto, const auto&) { return true; });
#endif

    // A proposal is accepted at once: the host reads initialDelay again when told.
    if (const auto proposed = _bypass.admit(context.propose_latency); proposed && *proposed != _reported_latency) {
        _reported_latency = *proposed;
        _accepted_latency = *proposed;
        _effect.initialDelay = static_cast<VstInt32>(*proposed);
        if (_host) _host(&_effect, audioMasterIOChanged, 0, 0, nullptr, 0.f);
    }
    _tail.store(_processor->tail_samps(), std::memory_order_relaxed);
}

} // namespace tiny::mpc
