#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <mpc_vst2_abi.h>

#include <tiny_plugin.hpp>
#include <tiny_core/change_set.hpp>
#include <tiny_core/state_adapter.hpp>
#include <tiny_dsp/host_bypass.hpp>

#include "plug_info.hpp"

namespace tiny::mpc {

// The MPC's VST 2.4 host (inMusic's mpc-plugin-builder-sdk, docs/host-contract.md): no editor, a fixed rate,
// in-place float buffers. One object per instance, behind `AEffect::object`.
//
// Threads: `processEvents` and `process` on the audio thread; parameter writes from the audio thread between
// blocks or from the UI thread during one; everything else on the UI thread, possibly during a block.
class Effect {
public:

    explicit Effect(audioMasterCallback host);
    ~Effect();

    Effect(const Effect&) = delete;
    auto operator=(const Effect&) -> Effect& = delete;

    auto effect() -> AEffect* { return &_effect; }

    auto dispatch(VstInt32 opcode, VstInt32 index, VstIntPtr value, void* ptr, float opt) -> VstIntPtr;
    auto process(float** inputs, float** outputs, VstInt32 frames) -> void;
    auto set_parameter(VstInt32 index, float knob) -> void;
    auto get_parameter(VstInt32 index) const -> float;

private:

    static constexpr auto num_params = User_params::num_params;
    static constexpr auto num_channels = size_t{2}; // The MPC's tracks are stereo.
    static constexpr auto max_midi = size_t{512};

    AEffect _effect{};
    audioMasterCallback _host{};

    std::unique_ptr<User_processor> _processor = std::make_unique<User_processor>();
    Task_manager _tasks{};

    // The host's values, VST2's 0…1, which is knob space. Any thread writes, the block reads.
    std::array<std::atomic<float>, num_params> _knob{};
    std::array<std::atomic<std::uint64_t>, (num_params + 63) / 64> _dirty{}; // Written since the last block.

    // A load lands whole in one block: a chunk or a program, UI thread only.
    Change_set<process::Event::Set, num_params, Producers::One> _from_load{};

    // The values the processor last got, plain space. A write that comes back to one is no event at all:
    // that's the MPC's parameter-0 nudge at every prepare (to 1 or 0 and straight back). Render thread only.
    std::array<double, num_params> _delivered{};

    // Configuration, UI thread. `process` runs only once configured.
    double _sr{44100};
    std::int32_t _max_frames{512}; // What the MPC announced; it may deliver fewer.
    std::optional<double> _configured_sr{};
    std::atomic<bool> _ready{false};
    std::atomic<bool> _needs_restart{false}; // Each resume: the stream is discontinuous.
    process::Stream_sync _sync{};
    process::Timeline_resolver _timeline{};

    // Latency: the MPC has no handshake, so a proposal is accepted at once (initialDelay, then
    // audioMasterIOChanged) and the processor adopts it at the next block. Whether it compensates is unknown.
    std::optional<std::uint32_t> _accepted_latency{}; // Render thread.
    std::uint32_t _reported_latency{};                // Render thread, after configure.
    Host_bypass _bypass{}; // Never bypassed (the MPC bypasses itself); bounds latency proposals.
    std::atomic<std::uint32_t> _tail{};

    // Host MIDI for the next block, as `effProcessEvents` hands it over. Render thread.
    struct Raw_midi { std::uint8_t status{}, d1{}, d2{}; std::int32_t offset{}; };
    std::array<Raw_midi, max_midi> _midi{};
    std::size_t _midi_count{};
    process::Note_io _notes{};
    std::vector<process::Event::Ordered> _events{};

#if TINY_HAS_METERS
    meters::Publisher<models::Resolved::Meters> _meters{}; // Nobody reads them on the MPC.
#endif
#if TINY_HAS_BLOCKS
    blocks::Publisher<models::Resolved::Blocks> _blocks{};
#endif
#if TINY_HAS_STATE
    state::Processor_for<models::Resolved::State> _state{};
#endif

#if TINY_HAS_WORKER
    using Worker_from_proc_q = Lock_free_queue<typename User_work::From_processor, User_work::inbound_capacity, Queue_concurrency::spsc>;
    using Worker_from_edit_q = Lock_free_queue<typename User_work::From_editor, User_work::inbound_capacity, Queue_concurrency::spsc>;
    using Worker_to_proc_q = Lock_free_queue<typename User_work::To_processor, User_work::outbound_capacity>;

    Worker_from_proc_q _worker_from_proc{};
    Worker_from_edit_q _worker_from_edit{}; // No editor: always empty.
    Worker_to_proc_q _worker_to_proc{};

    User_worker _worker{
        work::Replies{
            [this](const auto& m) { return _worker_to_proc.push(m); },
            [](const auto&) { return false; }, // No editor to reply to.
        },
        _tasks.actor()
    };
    work::Runner<User_worker> _worker_runner{&_worker, &_worker_from_proc, &_worker_from_edit};
#endif

    // The chunk is a preset: parameters by keypath, the document. Kept until the next save, which VST2 asks of us.
    State_adapter _state_adapter{{
        .load_model = [] {
            return State_adapter::Load_model{.param_tree = &User_params::param_tree(), .num_params = num_params};
        },
        .save_model = [this] {
            auto values = std::vector<double>(num_params);
            for (auto i = std::uint32_t{}; i < num_params; ++i) values[i] = _knob[i].load(std::memory_order_relaxed);
            return State_adapter::Save_model{
                .version = 1,
                .param_tree = &User_params::param_tree(),
                .param_values = std::move(values),
#if TINY_HAS_STATE
                .state_record = [this] {
                    auto doc = models::Resolved::State{};
                    _state.snapshot(doc);
                    return state::encode_record(doc);
                }(),
#endif
            };
        },
    }};
    std::string _chunk{};
    std::int32_t _program{};

    auto _resume() -> void;
    auto _load(const nlohmann::ordered_json& preset) -> bool;
    auto _deliver(std::uint32_t address, double plain) -> void;
};

} // namespace tiny::mpc
