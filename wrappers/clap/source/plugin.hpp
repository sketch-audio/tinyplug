#pragma once

#include <memory>
#include <string>
#include <vector>

#include "clap/helpers/plugin.hh"
#include "clap/helpers/plugin.hxx"
#include "clap/helpers/host-proxy.hh"
#include "clap/helpers/host-proxy.hxx"

#include <tiny_plugin.hpp>
#include <tiny_core/change_set.hpp>

#include "plug_info.hpp"

#include "adapters.hpp"
#include "view.hpp"

#include <tiny_dsp/host_bypass.hpp>

using MisbehaviourHandler = ::clap::helpers::MisbehaviourHandler; // Studio One appears to be misbehaving.
using CheckingLevel = ::clap::helpers::CheckingLevel;

// Only terminate in debug mode
#if defined(NDEBUG)
using PluginBase = ::clap::helpers::Plugin<MisbehaviourHandler::Ignore, CheckingLevel::None>;
#else
using PluginBase = ::clap::helpers::Plugin<MisbehaviourHandler::Ignore, CheckingLevel::Maximal>;
#endif

namespace tiny::clap {

class Plugin : public PluginBase {
public:

    Plugin(const clap_host* host) : PluginBase{&descriptor, host}, _host{host}
    {
        _editor.emplace(edit::Context{
            .params = _actions.actor(),
            .format = Format::Clap,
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
    }
    ~Plugin() override { _tasks.shutdown(); } // First: no task may outlive the editor or worker it captures.

    static const inline clap_plugin_descriptor_t descriptor{
        .clap_version = CLAP_VERSION,
        .id = Plug_info::base_identifier,
        .name = Plug_info::plugin_name,
        .vendor = Plug_info::company_name,
        .url = Plug_info::company_website,
        .manual_url = Plug_info::company_website,
        .support_url = Plug_info::company_website,
        .version = Plug_info::version_string,
        .description = Plug_info::Clap::description,
        .features = Plug_info::Clap::features.data()
    };

    // plugin
    bool init() noexcept override;
    bool activate(double sampleRate, uint32_t minFrameCount, uint32_t maxFrameCount) noexcept override;
    void deactivate() noexcept override;
    bool startProcessing() noexcept override;
    void stopProcessing() noexcept override;
    clap_process_status process(const clap_process* process) noexcept override;
    void reset() noexcept override;
    void onMainThread() noexcept override;
    const void* extension(const char* id) noexcept override;
    bool enableDraftExtensions() const noexcept override;

    // render (offline/bounce detection)
    bool implementsRender() const noexcept override { return true; }
    bool renderHasHardRealtimeRequirement() noexcept override { return false; }
    bool renderSetMode(clap_plugin_render_mode mode) noexcept override;

    // state
    bool implementsState() const noexcept override { return true; }
    bool stateSave(const clap_ostream* stream) noexcept override;
    bool stateLoad(const clap_istream* stream) noexcept override;

    // preset load
    bool implementsPresetLoad() const noexcept override { return true; }
    bool presetLoadFromLocation(uint32_t location_kind, const char* location, const char* load_key) noexcept override;

    // audio ports
    bool implementsAudioPorts() const noexcept override { return true; }
    uint32_t audioPortsCount(bool isInput) const noexcept override;
    bool audioPortsInfo(uint32_t index, bool isInput, clap_audio_port_info* info) const noexcept override;

    // note ports
    bool implementsNotePorts() const noexcept override { return Plug_info::Wants::notes_in || Plug_info::Wants::notes_out; }
    uint32_t notePortsCount(bool isInput) const noexcept override;
    bool notePortsInfo(uint32_t index, bool isInput, clap_note_port_info* info) const noexcept override;

    // configurable audio ports
    bool implementsConfigurableAudioPorts() const noexcept override { return Plug_info::Wants::audio_out; }
    bool configurableAudioPortsCanApplyConfiguration(const clap_audio_port_configuration_request* requests, uint32_t request_count) const noexcept override;
    bool configurableAudioPortsApplyConfiguration(const clap_audio_port_configuration_request* requests, uint32_t request_count) noexcept override;

    // params
    bool implementsParams() const noexcept override { return true; };
    uint32_t paramsCount() const noexcept override;
    bool paramsInfo(uint32_t paramIndex, clap_param_info* info) const noexcept override;
    bool paramsValue(clap_id paramId, double* value) noexcept override;
    bool paramsValueToText(clap_id paramId, double value, char* display, uint32_t size) noexcept override;
    bool paramsTextToValue(clap_id paramId, const char* display, double* value) noexcept override;
    void paramsFlush(const clap_input_events* in, const clap_output_events* out) noexcept override;

    // gui
    bool implementsGui() const noexcept override { return true; }
    bool guiIsApiSupported(const char* api, bool isFloating) noexcept override;
    bool guiGetPreferredApi(const char** api, bool* isFloating) noexcept override;
    bool guiCreate(const char* api, bool isFloating) noexcept override;
    void guiDestroy() noexcept override;
    bool guiSetScale(double scale) noexcept override;
    bool guiShow() noexcept override;
    bool guiHide() noexcept override;
    bool guiGetSize(uint32_t* width, uint32_t* height) noexcept override;
    bool guiCanResize() const noexcept override;
    bool guiGetResizeHints(clap_gui_resize_hints_t* hints) noexcept override;
    bool guiAdjustSize(uint32_t* width, uint32_t* height) noexcept override;
    bool guiSetSize(uint32_t width, uint32_t height) noexcept override;
    void guiSuggestTitle(const char* title) noexcept override;
    bool guiSetParent(const clap_window* window) noexcept override;
    bool guiSetTransient(const clap_window* window) noexcept override;

    // latency
    // Remote controls: the surface's pages of 8.
    bool implementRemoteControls() const noexcept override { return !User_surface::clap_pages().empty(); }
    uint32_t remoteControlsPageCount() noexcept override;
    bool remoteControlsPageGet(uint32_t pageIndex, clap_remote_controls_page* page) noexcept override;

    bool implementsLatency() const noexcept override { return true; }
    uint32_t latencyGet() const noexcept override;

    bool implementsTail() const noexcept override { return true; }
    uint32_t tailGet() const noexcept override;

    // MARK: - private

private:

    const clap_host* _host{nullptr};
    double _sr{48000};

    static constexpr auto num_params = User_params::num_params;
    static constexpr auto num_meters = User_meters::num_meters;

    std::vector<std::string> _modules{tree_to_clap_modules(User_params::param_tree())};

    // IO
    static constexpr auto max_ichannels = size_t{2};
    static constexpr auto max_schannels = size_t{2};
    static constexpr auto max_ochannels = size_t{2};
    size_t _ichannels{Plug_info::Wants::audio_in ? max_ichannels : 0};
    size_t _schannels{Plug_info::wants_sidechain ? max_schannels : 0};
    size_t _ochannels{Plug_info::Wants::audio_out ? max_ochannels : 0};
    static constexpr auto sidechain_index = uint32_t{Plug_info::Wants::audio_in ? 1 : 0};
    std::vector<float> _silence{}; // Bypass's dry signal when there's no audio input.

    // Notes: identity, the editor's inbox, the outbox. `_passing` while a bypassed note effect
    // forwards what comes in.
    process::Note_io _notes{};
#if TINY_HAS_NOTES_OUT
    bool _passing{};
#endif

    // Pointers to host io buffers.
    std::array<const float*, max_ichannels> _inputs{};
    std::array<const float*, max_schannels> _sidechain{};
    std::array<float*, max_ochannels> _outputs{};
#if TINY_HAS_METERS
    meters::Publisher<tiny::models::Resolved::Meters> _meters{}; // Owns the scratch the DSP writes.
#endif
#if TINY_HAS_BLOCKS
    blocks::Publisher<models::Resolved::Blocks> _blocks{}; // Staging frames the DSP writes.
#endif

    // USER
    std::unique_ptr<User_processor> _processor = std::make_unique<User_processor>();
    std::optional<User_editor> _editor{};
    Task_manager _tasks{};

    // GUI
    std::unique_ptr<View> _view{nullptr};

    // The editor's view state, window size and load count (plug-in lifetime, survives the view).
    Edit_store _edit_store{sizing_of<User_editor>()};

    // Undo history and action queue live here (plug-in lifetime), not in the view,
    // so the editor's edit::Context (built once at construction) stays valid across
    // window open/close and host preset loads are captured with the window closed.
    Undo_history _undo_history{};
    Action_queue _actions{};

#if TINY_HAS_STATE
    // The document: the processor's copy and the editor's half, joined by direct calls.
    state::Processor_for<models::Resolved::State> _state{};
    state::Editor_link<models::Resolved::State> _state_link{};
#endif

    // Snapshot all current param values in knob space (for host-load undo diffs).
    auto _snapshot_knob_params() const -> std::array<double, num_params>
    {
        auto out = std::array<double, num_params>{};
        for (auto i = decltype(num_params){}; i < num_params; ++i) {
            const auto& param = User_params::param_spec(i);
            const auto host_value = _hostvalues[i].load(std::memory_order_relaxed);
            out[i] = params::host_to_knob(host_value, param.semantics);
        }
        return out;
    }

    // Latency
    uint32_t _latency{};
    std::atomic<uint32_t> _reported_latency{}; // Don't feedback latency changes.

    using Latency_flag = std::atomic<std::optional<uint32_t>>;
    static_assert(Latency_flag::is_always_lock_free);

    // Communicates the pending latency from `process` to `setActive`.
    Latency_flag _pending_latency{};

    // Communicates the accepted latency from `setActive` to `process`.
    Latency_flag _accepted_latency{};

    // Render mode (offline/bounce). Set off the audio thread via renderSetMode,
    // read on the audio thread in process.
    std::atomic<bool> _offline{false};

    // Fills what the host's transport leaves out. Render-thread only.
    process::Timeline_resolver _timeline{};

    // Tail
    std::atomic<uint32_t> _tail{_processor->tail_samps()}; // Written by process, read by tailGet on main.

    // Values in host space.
    using Host_value = std::atomic<double>;
    using Host_values = std::array<Host_value, num_params>;

    using enum params::Space;
    Host_values _hostvalues{tiny::params::make_defaults<Host_value, User_params>(Host)};


    static constexpr auto queue_size = 4 * num_params + 1; // State only

    using From_ui_queue = Lock_free_queue<edit::Action::Any, queue_size>;

    // Values from `paramsFlush`, its only writer: on the audio thread while active, so no mutex.
    Change_set<process::Event::Set, num_params, Producers::One> _from_flush{};
    Change_set<process::Event::Set, num_params, Producers::One> _from_load{}; // State loads, main thread only: any number between blocks.
    From_ui_queue _from_ui{};

#if TINY_HAS_METERS
    meters::Mailbox<tiny::models::Resolved::Meters> _mailbox{};
#endif
#if TINY_HAS_BLOCKS
    blocks::Mailbox<models::Resolved::Blocks> _block_mailbox{};
#endif

    // Resync mechanism. Currently only a fallback in case we overflow our queue in release.
    std::atomic<bool> _needs_clear{false}; // Set by `reset`, consumed by `_sync` at the top of `process`.
    std::atomic<bool> _needs_resync{false};
    process::Stream_sync _sync{}; // Render-thread only. When to restart the processor.

#if TINY_HAS_WORKER
    // Worker channel.
    using Worker_from_proc_q = Lock_free_queue<typename User_work::From_processor, User_work::inbound_capacity, Queue_concurrency::spsc>;
    using Worker_from_edit_q = Lock_free_queue<typename User_work::From_editor,    User_work::inbound_capacity, Queue_concurrency::spsc>;
    using Worker_to_proc_q   = Lock_free_queue<typename User_work::To_processor,   User_work::outbound_capacity>;
    using Worker_to_edit_q   = Lock_free_queue<typename User_work::To_editor,     User_work::outbound_capacity>;

    Worker_from_proc_q _worker_from_proc{};
    Worker_from_edit_q _worker_from_edit{};
    Worker_to_proc_q   _worker_to_proc{};
    Worker_to_edit_q   _worker_to_edit{};

    User_worker _worker{
        work::Replies{
            [this](const auto& m) { return _worker_to_proc.push(m); },
            [this](const auto& m) { return _worker_to_edit.push(m); }
        },
        _tasks.actor()
    };
    work::Runner<User_worker> _worker_runner{&_worker, &_worker_from_proc, &_worker_from_edit};
#endif

    auto _drain_worker_to_processor() -> void
    {
#if TINY_HAS_WORKER
        try_drain_worker_to_processor(*_processor, _worker_to_proc);
#endif
    }

    auto _drain_worker_to_editor() -> void
    {
#if TINY_HAS_WORKER
        try_drain_worker_to_editor(*_editor, _worker_to_edit);
#endif
    }

    Host_bypass _bypass{};

    State_adapter _state_adapter{{
        .load_model = []() {
            return State_adapter::Load_model{
                .param_tree = &User_params::param_tree(),
                .num_params = User_params::num_params,
            };
        },
        .save_model = [this]() {
            const auto knob = _snapshot_knob_params();
            return State_adapter::Save_model{
                .version = 1,
                .param_tree = &User_params::param_tree(),
                .param_values = std::vector<double>(knob.begin(), knob.end()),
#if TINY_HAS_STATE
                .state_record = state::encode_record(_state_link.view()),
#endif
            };
        },
    }};

    // MARK: - private

    auto _resolve_transport(const clap_process* process) -> process::Timeline;
    auto _read_state_chunk(const clap_istream* stream) -> bool;

    // `record` is the document's `state::encode_record`; empty loads the default. `legacy_editor` is the
    // editor map of an older session or preset, `edit_record` the editor's record of a newer one.
    auto _update_state(const Maybe_values<double>& knob_values, State_map legacy_editor, std::span<const std::byte> record,
                       const std::optional<Edit_record>& edit_record, const Load_info& info, bool bypass_changed = false) -> void;
    auto _handle_host_flushed() -> void;
    auto _input(const process::Event::Any& input, uint32_t time) -> void;
    auto _handle_note_event(const clap_event_header* event) -> void;
    auto _send_notes(const clap_output_events* out) -> void;
    auto _handle_user_actions(const clap_output_events_t* out_events, bool needs_resync) -> void;
    auto _queue_user_action(const edit::Action::Any& action) -> void;
    auto _load_param(uint32_t address, double knob) -> void;
    auto _start_from_user_defaults() -> void;

    // This is where we handle host events from automation or flush.
    // - Kernel needs the plain value.
    // - Host-facing atomics need updated.
    // - UI needs the knob value.
    template<bool on_audio_thread>
    auto _handle_host_event(const clap_event_header* event) -> void
    {
        using namespace params;

        if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) return;

        switch (event->type) {
            case CLAP_EVENT_PARAM_VALUE: {
                const auto* value_event = reinterpret_cast<const clap_event_param_value*>(event);
                const auto id = value_event->param_id;

                if (id == Reserved::bypass_id) {
                    const auto bypass = value_event->value >= 0.5;
                    _bypass.set_bypassed(bypass);
                    return;
                }

                if (id >= num_params) return;
                const auto& param = User_params::param_spec(id);

                // Send plain value to kernel.
                const auto plain_value = params::host_to_plain(value_event->value, param.semantics);
                if constexpr (on_audio_thread) {
                    // On the audio thread we can handle the event now.
                    _processor->handle(process::Event::Set{.value = plain_value, .address = id});
                }
                else {
                    // On flush, keep it for the next process. Coalesces, so it can't overflow.
                    _from_flush.push(process::Event::Set{.value = plain_value, .address = id});
                }

                // Maintain host atomics.
                _hostvalues[id].store(value_event->value, std::memory_order_relaxed);

                break;
            }
            case CLAP_EVENT_NOTE_ON:
            case CLAP_EVENT_NOTE_OFF:
            case CLAP_EVENT_NOTE_CHOKE:
            case CLAP_EVENT_NOTE_EXPRESSION:
            case CLAP_EVENT_MIDI:
                if constexpr (on_audio_thread) _handle_note_event(event);
                break;
            default:
                break;
        }
    }
};

} // namespace tiny::clap