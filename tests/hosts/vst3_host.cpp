// A fake VST3 host. Loads a real .vst3, keeps the processor (IComponent + IAudioProcessor) and the
// controller (IEditController) apart the way a distributable host does, and drives them from a UI
// thread and an audio thread, so the sanitizers can see the wrapper:
//
//     vst3_host <path/to/Plugin.vst3> [--seed N] [--seconds S] [--fixtures DIR [--write-fixtures] [--preset FILE]]
//
// Messages between the two halves go through a proxy that, like the SDK's reference ConnectionProxy,
// only delivers on the UI thread: IConnectionPoint::notify is [UI-thread & Connected]. A send from
// any other thread is dropped and counted as a failure, as are component-handler calls off the UI
// thread.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <audio_bench/audio_bench.hpp>

#include "base/source/fobject.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"

#include "gui.hpp"
#include "support.hpp"
#include "pluginterfaces/gui/iplugview.h"

namespace {

using namespace std::chrono_literals;
using namespace Steinberg;
using namespace Steinberg::Vst;
using audio_bench::Tests;
using audio_bench::expect_true;
using tiny::hosts::Random;

auto g_options = tiny::hosts::Options{};
const auto g_ui_thread = std::this_thread::get_id();

auto on_ui() -> bool { return std::this_thread::get_id() == g_ui_thread; }

// Contract violations the host saw, from any thread.
class Violations {
public:
    auto add(std::string what) -> void
    {
        const auto lock = std::lock_guard{_mutex};
        if (_list.size() < 64) _list.push_back(std::move(what));
        ++_count;
    }
    auto take() -> std::pair<long, std::vector<std::string>>
    {
        const auto lock = std::lock_guard{_mutex};
        return {std::exchange(_count, 0), std::exchange(_list, {})};
    }
private:
    std::mutex _mutex{};
    std::vector<std::string> _list{};
    long _count{};
};

// MARK: - bundle

using Factory_proc = IPluginFactory* (PLUGIN_API*)();
#if defined(__APPLE__)
using Bundle_entry = bool (*)(CFBundleRef);
using Bundle_exit = bool (*)();
#else
using Bundle_entry = bool (PLUGIN_API*)(); // InitDll
using Bundle_exit = bool (PLUGIN_API*)();  // ExitDll
constexpr auto entry_name = "InitDll";
constexpr auto exit_name = "ExitDll";
#endif

struct Bundle {
    tiny::hosts::Library library;
#if defined(__APPLE__)
    CFBundleRef cf_bundle{};
#endif
    IPtr<IPluginFactory> factory{};
    FUID processor_cid{};

    explicit Bundle(const std::string& path) : library{path}
    {
#if defined(__APPLE__)
        auto* url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(path.c_str()), static_cast<CFIndex>(path.size()), true);
        cf_bundle = CFBundleCreate(nullptr, url);
        CFRelease(url);
        auto entry = reinterpret_cast<Bundle_entry>(library.symbol("bundleEntry"));
        if (!entry || !entry(cf_bundle)) throw std::runtime_error("bundleEntry missing or failed");
#else
        // Optional on Windows, as in the SDK's own loader.
        if (auto entry = reinterpret_cast<Bundle_entry>(library.symbol(entry_name)); entry && !entry()) throw std::runtime_error("InitDll failed");
#endif

        auto get_factory = reinterpret_cast<Factory_proc>(library.symbol("GetPluginFactory"));
        if (!get_factory) throw std::runtime_error("GetPluginFactory missing");
        factory = owned(get_factory());

        for (auto i = 0; i < factory->countClasses(); ++i) {
            auto info = PClassInfo{};
            factory->getClassInfo(i, &info);
            if (std::strcmp(info.category, kVstAudioEffectClass) == 0) processor_cid = FUID::fromTUID(info.cid);
        }
        if (!processor_cid.isValid()) throw std::runtime_error("no audio effect class");
    }

    ~Bundle()
    {
        factory = nullptr;
#if defined(__APPLE__)
        if (auto exit = reinterpret_cast<Bundle_exit>(library.symbol("bundleExit"))) exit();
        if (cf_bundle) CFRelease(cf_bundle);
#else
        if (auto exit = reinterpret_cast<Bundle_exit>(library.symbol(exit_name))) exit();
#endif
    }
};

// MARK: - host objects

// Delivers on the UI thread only, like the reference ConnectionProxy; anything else is a violation.
class Strict_proxy : public FObject, public IConnectionPoint {
public:
    Strict_proxy(IConnectionPoint* src, Violations& violations, const char* name)
        : _src{src}, _violations{violations}, _name{name} {}

    tresult PLUGIN_API connect(IConnectionPoint* other) override
    {
        _dst = other;
        return _src->connect(this);
    }
    tresult PLUGIN_API disconnect(IConnectionPoint* other) override
    {
        if (other != _dst) return kInvalidArgument;
        _src->disconnect(this);
        _dst = nullptr;
        return kResultTrue;
    }
    tresult PLUGIN_API notify(IMessage* message) override
    {
        if (!on_ui()) {
            _violations.add(std::format("{} sent '{}' off the UI thread (dropped)", _name, message ? message->getMessageID() : "?"));
            return kResultFalse;
        }
        return _dst ? _dst->notify(message) : kResultFalse;
    }

    OBJ_METHODS(Strict_proxy, FObject)
    DEFINE_INTERFACES
        DEF_INTERFACE(IConnectionPoint)
    END_DEFINE_INTERFACES(FObject)
    REFCOUNT_METHODS(FObject)

private:
    IConnectionPoint* _src{};
    IConnectionPoint* _dst{};
    Violations& _violations;
    const char* _name{};
};

class Handler : public FObject, public IComponentHandler {
public:
    explicit Handler(Violations& violations) : _violations{violations} {}

    std::atomic<bool> latency_changed{}, values_changed{}, reload{};
    std::atomic<int> restarts{};

    tresult PLUGIN_API beginEdit(ParamID) override { check("beginEdit"); return kResultOk; }
    tresult PLUGIN_API performEdit(ParamID, ParamValue) override { check("performEdit"); return kResultOk; }
    tresult PLUGIN_API endEdit(ParamID) override { check("endEdit"); return kResultOk; }
    tresult PLUGIN_API restartComponent(int32 flags) override
    {
        check("restartComponent");
        restarts.fetch_add(1);
        if (flags & kLatencyChanged) latency_changed = true;
        if (flags & kParamValuesChanged) values_changed = true;
        if (flags & kReloadComponent) reload = true;
        return kResultOk;
    }

    OBJ_METHODS(Handler, FObject)
    DEFINE_INTERFACES
        DEF_INTERFACE(IComponentHandler)
    END_DEFINE_INTERFACES(FObject)
    REFCOUNT_METHODS(FObject)

private:
    Violations& _violations;
    auto check(const char* what) -> void
    {
        if (!on_ui()) _violations.add(std::format("IComponentHandler::{} called off the UI thread", what));
    }
};

// A memory stream that reads and writes at most `chunk_max` bytes per call, as some hosts do.
class Trickle_stream : public MemoryStream {
public:
    Trickle_stream(Random* random, uint32_t chunk_max) : _random{random}, _chunk_max{chunk_max} {}
    Trickle_stream(const std::vector<char>& bytes, Random* random, uint32_t chunk_max)
        : _random{random}, _chunk_max{chunk_max}
    {
        int32 written = 0;
        MemoryStream::write(const_cast<char*>(bytes.data()), static_cast<int32>(bytes.size()), &written);
        seek(0, kIBSeekSet, nullptr);
    }
    tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) override
    {
        return MemoryStream::read(buffer, limit(numBytes), numBytesRead);
    }
    auto bytes() -> std::vector<char>
    {
        return std::vector<char>(getData(), getData() + getSize());
    }
private:
    Random* _random{};
    uint32_t _chunk_max{};
    auto limit(int32 n) -> int32 { return _chunk_max ? std::min<int32>(n, static_cast<int32>(1 + _random->below(_chunk_max))) : n; }
};

// MARK: - instance

struct Output_param { ParamID id{}; ParamValue value{}; };

class Instance {
public:

    // `first_sync`: the host's first `getState` -> `setComponentState`, which every host makes and the user-defaults
    // scenario holds back, to see what each half started with on its own.
    Instance(const Bundle& bundle, Violations& violations, bool first_sync = true)
        : _violations{violations}
    {
        host = owned(new HostApplication{});
        auto* raw = static_cast<IComponent*>(nullptr);
        if (bundle.factory->createInstance(bundle.processor_cid.toTUID(), IComponent::iid, reinterpret_cast<void**>(&raw)) != kResultOk || !raw)
            throw std::runtime_error("create component failed");
        component = owned(raw);
        if (component->initialize(host) != kResultOk) throw std::runtime_error("component initialize failed");
        processor = FUnknownPtr<IAudioProcessor>(component);

        TUID controller_cid{}; // An array: `auto` would decay it to a pointer into a temporary.
        if (component->getControllerClassId(controller_cid) != kResultOk) throw std::runtime_error("no controller class");
        auto* raw_ctrl = static_cast<IEditController*>(nullptr);
        if (bundle.factory->createInstance(controller_cid, IEditController::iid, reinterpret_cast<void**>(&raw_ctrl)) != kResultOk || !raw_ctrl)
            throw std::runtime_error("create controller failed");
        controller = owned(raw_ctrl);
        if (controller->initialize(host) != kResultOk) throw std::runtime_error("controller initialize failed");

        handler = owned(new Handler{violations});
        controller->setComponentHandler(handler);

        auto component_cp = FUnknownPtr<IConnectionPoint>(component);
        auto controller_cp = FUnknownPtr<IConnectionPoint>(controller);
        if (component_cp && controller_cp) {
            _to_controller = owned(new Strict_proxy{component_cp, violations, "processor"});
            _to_component = owned(new Strict_proxy{controller_cp, violations, "controller"});
            _to_controller->connect(controller_cp);
            _to_component->connect(component_cp);
        }

        if (first_sync) this->first_sync();

        for (auto i = 0; i < controller->getParameterCount(); ++i) {
            auto info = ParameterInfo{};
            if (controller->getParameterInfo(i, info) == kResultOk) params.push_back(info);
        }
        audio_inputs = component->getBusCount(kAudio, kInput);
        audio_outputs = component->getBusCount(kAudio, kOutput);
        event_inputs = component->getBusCount(kEvent, kInput);
        for (auto b = 0; b < audio_inputs; ++b) component->activateBus(kAudio, kInput, b, true);
        for (auto b = 0; b < audio_outputs; ++b) component->activateBus(kAudio, kOutput, b, true);
        for (auto b = 0; b < event_inputs; ++b) component->activateBus(kEvent, kInput, b, true);
    }

    ~Instance()
    {
        if (_to_controller) _to_controller->disconnect(FUnknownPtr<IConnectionPoint>(controller));
        if (_to_component) _to_component->disconnect(FUnknownPtr<IConnectionPoint>(component));
        controller->setComponentHandler(nullptr);
        controller->terminate();
        component->terminate();
        processor = nullptr;
        controller = nullptr;
        component = nullptr;
    }

    Instance(const Instance&) = delete;
    auto operator=(const Instance&) -> Instance& = delete;

    // The host's first sync: the controller learns the processor's state.
    auto first_sync() -> void
    {
        auto state = Trickle_stream{nullptr, 0};
        if (component->getState(&state) == kResultOk) {
            state.seek(0, IBStream::kIBSeekSet, nullptr);
            controller->setComponentState(&state);
        }
    }

    auto setup(double rate, int32 max_block, bool offline) -> void
    {
        auto setup = ProcessSetup{offline ? kOffline : kRealtime, kSample32, max_block, rate};
        expect_true(processor->setupProcessing(setup) == kResultOk, "setupProcessing failed");
        this->max_block = max_block;
        this->offline = offline;
    }

    auto save_component(Random& random, uint32_t chunk = 0) -> std::vector<char>
    {
        auto s = Trickle_stream{&random, chunk};
        expect_true(component->getState(&s) == kResultOk, "component getState failed");
        return s.bytes();
    }
    auto save_controller(Random& random) -> std::vector<char>
    {
        auto s = Trickle_stream{&random, 0};
        expect_true(controller->getState(&s) == kResultOk, "controller getState failed");
        return s.bytes();
    }
    // A host load: the processor's chunk to both halves, then the controller's own.
    auto load(const std::vector<char>& comp, const std::vector<char>& ctrl, Random& random, uint32_t chunk = 0) -> bool
    {
        auto a = Trickle_stream{comp, &random, chunk};
        const auto ok = component->setState(&a) == kResultOk;
        auto b = Trickle_stream{comp, &random, chunk};
        controller->setComponentState(&b);
        auto c = Trickle_stream{ctrl, &random, chunk};
        controller->setState(&c);
        return ok;
    }

    // Output parameter changes (VST3 meters) reach the controller on the UI thread.
    auto post_outputs(const std::vector<Output_param>& outs) -> void
    {
        const auto lock = std::lock_guard{_out_mutex};
        _outputs.insert(_outputs.end(), outs.begin(), outs.end());
    }

    // What a host's UI thread does between calls.
    auto service() -> void
    {
        auto outs = std::vector<Output_param>{};
        {
            const auto lock = std::lock_guard{_out_mutex};
            outs.swap(_outputs);
        }
        for (const auto& o : outs) controller->setParamNormalized(o.id, o.value);
        if (handler->latency_changed.exchange(false)) (void)processor->getLatencySamples(); // The acceptance.
        if (handler->values_changed.exchange(false)) for (const auto& p : params) (void)controller->getParamNormalized(p.id);
        tiny::hosts::pump_main(200us);
    }

    IPtr<HostApplication> host{};
    IPtr<IComponent> component{};
    IPtr<IAudioProcessor> processor{};
    IPtr<IEditController> controller{};
    IPtr<Handler> handler{};
    std::vector<ParameterInfo> params{};
    int32 audio_inputs{}, audio_outputs{}, event_inputs{};
    int32 max_block{512};
    bool offline{};

private:
    Violations& _violations;
    IPtr<Strict_proxy> _to_controller{}, _to_component{};
    std::mutex _out_mutex{};
    std::vector<Output_param> _outputs{};
};

// MARK: - audio engine

class Engine {
public:

    struct Result {
        long blocks{}, errors{}, non_finite{}, allocations{};
    };

    Engine(Instance& instance, uint32_t seed) : _i{instance}, _random{seed}, _inputs{static_cast<int32>(instance.params.size()) + 8}, _outputs{static_cast<int32>(instance.params.size()) + 64}
    {
        _data.prepare(*instance.component, instance.max_block, kSample32);
        _data.processMode = instance.offline ? kOffline : kRealtime;
        _data.inputParameterChanges = &_inputs;
        _data.outputParameterChanges = &_outputs;
        _data.inputEvents = instance.event_inputs > 0 ? &_events : nullptr;
        _collected.reserve(256);
    }

    ~Engine() { stop(); }
    Engine(const Engine&) = delete;
    auto operator=(const Engine&) -> Engine& = delete;

    auto start() -> void
    {
        _running = true;
        _thread = std::thread{[this] {
            _i.processor->setProcessing(true);
            while (_running.load(std::memory_order_relaxed)) run_block();
            _i.processor->setProcessing(false);
        }};
    }

    auto stop() -> Result
    {
        _running = false;
        if (_thread.joinable()) _thread.join();
        return _result;
    }

private:

    Instance& _i;
    Random _random;
    std::atomic<bool> _running{};
    std::thread _thread{};
    Result _result{};
    HostProcessData _data{};
    ParameterChanges _inputs;
    ParameterChanges _outputs;
    EventList _events{64};
    ProcessContext _context{};
    TSamples _position{};
    std::vector<Output_param> _collected{};
    int32 _next_note{1};
    std::vector<int16> _held{};

    auto automate(int32 frames) -> void
    {
        _inputs.clearQueue();
        if (_i.params.empty() || !_random.chance(0.5)) return;
        for (auto n = _random.below(4) + 1; n > 0; --n) {
            const auto& p = _i.params[_random.below(static_cast<uint32_t>(_i.params.size()))];
            if (p.flags & ParameterInfo::kIsReadOnly) continue;
            auto index = int32{};
            auto* queue = _inputs.addParameterData(p.id, index);
            if (!queue || queue->getPointCount() > 0) continue; // Already automated this block: points must stay in order.
            auto offset = int32{};
            for (auto points = _random.below(3) + 1; points > 0 && offset < frames; --points) {
                auto value = _random.real(0, 1);
                if (p.stepCount > 0) value = std::round(value * p.stepCount) / p.stepCount;
                auto point = int32{};
                queue->addPoint(offset, value, point);
                offset += static_cast<int32>(1 + _random.below(static_cast<uint32_t>(frames)));
            }
        }
    }

    auto notes(int32 frames) -> void
    {
        _events.clear();
        if (_i.event_inputs == 0 || !_random.chance(0.3)) return;
        auto e = Event{};
        e.busIndex = 0;
        e.sampleOffset = static_cast<int32>(_random.below(static_cast<uint32_t>(frames)));
        if (!_held.empty() && _random.chance(0.5)) {
            e.type = Event::kNoteOffEvent;
            e.noteOff = {0, _held.back(), 0.f, -1, 0.f};
            _held.pop_back();
        }
        else if (_held.size() < 8) {
            const auto pitch = static_cast<int16>(36 + _random.below(60));
            e.type = Event::kNoteOnEvent;
            e.noteOn = {0, pitch, 0.f, 0.8f, 0, _next_note++};
            _held.push_back(pitch);
        }
        else return;
        _events.addEvent(e);
    }

    auto run_block() -> void
    {
        // A parameter flush: no samples, no buffers.
        if (_random.chance(0.03)) {
            automate(1);
            auto flush = ProcessData{};
            flush.processMode = _data.processMode;
            flush.symbolicSampleSize = kSample32;
            flush.inputParameterChanges = &_inputs;
            flush.outputParameterChanges = &_outputs;
            _outputs.clearQueue();
            if (_i.processor->process(flush) != kResultOk) ++_result.errors;
            return;
        }

        const auto frames = static_cast<int32>(1 + _random.below(static_cast<uint32_t>(_i.max_block)));
        _data.numSamples = frames;
        automate(frames);
        notes(frames);
        _outputs.clearQueue();
        for (auto b = 0; b < _data.numInputs; ++b)
            for (auto c = 0; c < _data.inputs[b].numChannels; ++c)
                for (auto f = 0; f < frames; ++f) _data.inputs[b].channelBuffers32[c][f] = static_cast<float>(_random.real(-0.5, 0.5));

        _context.state = ProcessContext::kPlaying | ProcessContext::kTempoValid | ProcessContext::kTimeSigValid | ProcessContext::kProjectTimeMusicValid;
        _context.sampleRate = 48000;
        _context.tempo = 120;
        _context.timeSigNumerator = 4;
        _context.timeSigDenominator = 4;
        _context.projectTimeSamples = _position;
        _context.projectTimeMusic = static_cast<double>(_position) * 2 / 48000;
        _data.processContext = _random.chance(0.05) ? nullptr : &_context; // Some hosts send none.
        _position += frames;
        if (_random.chance(0.01)) _position = static_cast<TSamples>(_random.below(1'000'000)); // A loop jump.

        const auto before = tiny::hosts::trapped_allocations();
        auto result = tresult{};
        {
            const auto scope = tiny::hosts::Trap_scope{};
            result = _i.processor->process(_data);
        }
        _result.allocations += tiny::hosts::trapped_allocations() - before;
        ++_result.blocks;
        if (result != kResultOk) ++_result.errors;
        for (auto b = 0; b < _data.numOutputs; ++b)
            for (auto c = 0; c < _data.outputs[b].numChannels; ++c)
                for (auto f = 0; f < frames; ++f)
                    if (!std::isfinite(_data.outputs[b].channelBuffers32[c][f])) { ++_result.non_finite; goto checked; }
        checked:

        _collected.clear();
        for (auto q = 0; q < _outputs.getParameterCount(); ++q) {
            auto* queue = _outputs.getParameterData(q);
            auto offset = int32{};
            auto value = ParamValue{};
            if (queue && queue->getPointCount() > 0 && queue->getPoint(queue->getPointCount() - 1, offset, value) == kResultOk) {
                _collected.push_back({queue->getParameterId(), value});
            }
        }
        if (!_collected.empty()) _i.post_outputs(_collected);
    }
};

// MARK: - editor

// The host's side of an editor: resizes when asked, and only on the UI thread.
class Plug_frame : public FObject, public IPlugFrame {
public:
    explicit Plug_frame(Violations& violations) : _violations{violations} {}
    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* size) override
    {
        if (!on_ui()) _violations.add("IPlugFrame::resizeView called off the UI thread");
        return view && size ? view->onSize(size) : kInvalidArgument;
    }
    OBJ_METHODS(Plug_frame, FObject)
    DEFINE_INTERFACES
        DEF_INTERFACE(IPlugFrame)
    END_DEFINE_INTERFACES(FObject)
    REFCOUNT_METHODS(FObject)
private:
    Violations& _violations;
};

#if defined(_WIN32)
const auto platform_type = kPlatformTypeHWND;
#else
const auto platform_type = kPlatformTypeNSView;
#endif

// The controller's editor, attached to a window for as long as this lives.
class Editor_session {
public:
    Editor_session(Instance& instance, tiny::hosts::Window& window, Violations& violations)
    {
        _view = owned(instance.controller->createView(ViewType::kEditor));
        if (!_view || _view->isPlatformTypeSupported(platform_type) != kResultTrue) { _view = nullptr; return; }
        _frame = owned(new Plug_frame{violations});
        _view->setFrame(_frame);
        expect_true(_view->attached(window.content(), platform_type) == kResultOk, "IPlugView::attached failed");
        _ns_view = window.editor_view();
    }
    ~Editor_session()
    {
        if (!_view) return;
        _view->removed();
        _view->setFrame(nullptr);
    }
    Editor_session(const Editor_session&) = delete;
    auto operator=(const Editor_session&) -> Editor_session& = delete;

    auto use(Random& random) -> void
    {
        if (_ns_view) tiny::hosts::send_input(_ns_view, random, 3);
        tiny::hosts::pump_main(8ms);
    }

    // `w`×`h` as the view would take it.
    auto constrain(int32 w, int32 h) -> std::pair<int32_t, int32_t>
    {
        if (!_view) return {};
        auto rect = ViewRect{0, 0, w, h};
        _view->checkSizeConstraint(&rect);
        return {rect.getWidth(), rect.getHeight()};
    }

    // The view's size, after resizing it to `w`×`h` when given, as a host's frame drag does.
    auto size(int32 w = 0, int32 h = 0) -> std::pair<int32_t, int32_t>
    {
        if (!_view) return {};
        if (w > 0) {
            auto rect = ViewRect{0, 0, w, h};
            _view->onSize(&rect);
        }
        auto rect = ViewRect{};
        _view->getSize(&rect);
        return {rect.getWidth(), rect.getHeight()};
    }

private:
    IPtr<IPlugView> _view{};
    IPtr<Plug_frame> _frame{};
    void* _ns_view{};
};

// MARK: - checks

auto check_clean(Violations& violations, const char* when) -> void
{
    const auto [count, list] = violations.take();
    auto text = std::string{};
    for (auto k = size_t{}; k < std::min<size_t>(list.size(), 5); ++k) text += "\n    " + list[k];
    expect_true(count == 0, std::format("{}: {} contract violation(s):{}", when, count, text));
}

auto check_result(const Engine::Result& r, const char* when) -> void
{
    expect_true(r.errors == 0, std::format("{}: {} process calls failed", when, r.errors));
    expect_true(r.non_finite == 0, std::format("{}: {} blocks wrote NaN or inf", when, r.non_finite));
    expect_true(r.allocations == 0, std::format("{}: {} allocations on the audio thread in {} blocks", when, r.allocations, r.blocks));
}

auto activate(Instance& i, double rate, int32 block, bool offline) -> void
{
    i.setup(rate, block, offline);
    expect_true(i.component->setActive(true) == kResultOk, "setActive(true) failed");
}

auto deactivate(Instance& i) -> void
{
    i.component->setActive(false);
}

constexpr auto rates = std::array{44100., 48000., 88200., 96000.};
constexpr auto block_sizes = std::array{32, 64, 128, 512, 1024, 4096};

// MARK: - bounces

// Reproducible bounces, against the AutomationDemo's Phase Out probe (a sine whose frequency follows
// Value, with a phase that never forgets). VST3 sends values in-band, so an export's first value arrives
// at offset 0 of its first block: the restart has to land it, not glide to it from a stale one. Each take
// runs on its own audio thread, block by block, so the same take is the same sequence of calls.
class Bouncer {
public:

    struct Profile {
        const char* name{};
        bool resetup{};   // The host re-runs setupProcessing in offline mode, as an export does.
        int64 start{};
        int32 frames{512};
    };

    static constexpr auto rate = 48000.;
    static constexpr auto length = int64{24000};

    explicit Bouncer(Instance& instance) : _i{instance}, _inputs{8}, _outputs{static_cast<int32>(instance.params.size()) + 64}
    {
        const auto title = [](const ParameterInfo& info) {
            auto out = std::string{};
            for (auto c = 0; c < 128 && info.title[c]; ++c) out.push_back(static_cast<char>(info.title[c]));
            return out;
        };
        for (const auto& info : instance.params) {
            if (title(info) == "Value") _value = info.id;
            if (title(info) == "Phase Out") _phase_out = info.id;
        }
        _data.prepare(*instance.component, 4096, kSample32);
        _data.inputParameterChanges = &_inputs;
        _data.outputParameterChanges = &_outputs;
    }

    auto probed() const -> bool { return _value && _phase_out; }

    static auto lane(int64 position) -> double
    {
        return 0.5 + 0.4 * std::sin(2. * 3.141592653589793 * static_cast<double>(std::max<int64>(position, 0)) / 12000.);
    }

    // The playhead parked at `parked`, realtime, Value left at `stale`.
    auto history(int64 parked, double stale) -> void
    {
        run(parked, 512, 6, kRealtime, false, [&](int64, bool first) {
            if (!first) return;
            point(*_phase_out, 1.);
            point(*_value, stale);
        }, 0, nullptr);
    }

    // An offline render from `p.start`, the lane's value at offset 0 of every block.
    auto bounce(const Profile& p, bool send_phase_out = false) -> std::vector<float>
    {
        if (p.resetup) resetup(true);
        auto out = std::vector<float>{};
        const auto blocks = static_cast<int>((length + p.frames - 1) / p.frames);
        run(p.start, p.frames, blocks, kOffline, true, [&](int64 position, bool first) {
            if (first && send_phase_out) point(*_phase_out, 1.);
            point(*_value, lane(position));
        }, p.start, &out);
        if (p.resetup) resetup(false);
        return out;
    }

    auto resetup(bool offline) -> void
    {
        _i.component->setActive(false);
        _i.setup(rate, 4096, offline);
        _i.component->setActive(true);
    }

private:

    Instance& _i;
    std::optional<ParamID> _value{}, _phase_out{};
    HostProcessData _data{};
    ParameterChanges _inputs;
    ParameterChanges _outputs;
    ProcessContext _context{};

    auto point(ParamID id, double value) -> void
    {
        auto index = int32{};
        if (auto* queue = _inputs.addParameterData(id, index)) queue->addPoint(0, value, index);
    }

    template<typename Values>
    auto run(int64 start, int32 frames, int blocks, int32 mode, bool moving, Values&& values, int64 from, std::vector<float>* capture) -> void
    {
        auto thread = std::thread{[&] {
            _i.processor->setProcessing(true);
            auto position = start;
            for (auto b = 0; b < blocks; ++b) {
                _inputs.clearQueue();
                _outputs.clearQueue();
                values(position, b == 0);
                _data.numSamples = frames;
                _data.processMode = mode;
                for (auto bus = 0; bus < _data.numInputs; ++bus)
                    for (auto c = 0; c < _data.inputs[bus].numChannels; ++c) std::fill_n(_data.inputs[bus].channelBuffers32[c], frames, 0.f);
                _context.state = ProcessContext::kTempoValid | ProcessContext::kProjectTimeMusicValid | (moving ? ProcessContext::kPlaying : 0);
                _context.sampleRate = rate;
                _context.tempo = 120;
                _context.projectTimeSamples = position;
                _context.projectTimeMusic = static_cast<double>(position) * 2 / rate;
                _data.processContext = &_context;
                expect_true(_i.processor->process(_data) == kResultOk, "process failed");
                if (capture && _data.numOutputs > 0) {
                    for (auto f = 0; f < frames; ++f) {
                        const auto at = position + f;
                        if (at >= from && at < from + length) capture->push_back(_data.outputs[0].channelBuffers32[0][f]);
                    }
                }
                if (moving) position += frames;
            }
            _i.processor->setProcessing(false);
        }};
        thread.join();
    }
};

auto first_difference(const std::vector<float>& a, const std::vector<float>& b) -> std::string
{
    if (a.size() != b.size()) return std::format("lengths {} and {}", a.size(), b.size());
    for (auto i = size_t{}; i < a.size(); ++i) {
        if (a[i] != b[i]) return std::format("first at sample {}: {} vs {}", i, a[i], b[i]);
    }
    return "none";
}

auto add_bounce_scenarios(const Bundle& bundle) -> void
{
    {
        auto violations = Violations{};
        auto instance = Instance{bundle, violations};
        if (!Bouncer{instance}.probed()) return; // The probe is the AutomationDemo's.
    }

    using Profile = Bouncer::Profile;
    for (const auto& profile : {Profile{.name = "an export that re-runs setupProcessing", .resetup = true, .start = 0},
                                Profile{.name = "a host that only flips the block's processMode", .start = 48000, .frames = 384}}) {
        Tests::add(std::format("bounce: {}: two takes after different histories are identical, and equal a fresh instance", profile.name), [&bundle, profile] {
            auto violations = Violations{};
            auto a = std::vector<float>{}, b = std::vector<float>{}, reference = std::vector<float>{};
            {
                auto instance = Instance{bundle, violations};
                activate(instance, Bouncer::rate, 4096, false);
                auto bouncer = Bouncer{instance};
                bouncer.history(123456, 0.1);
                a = bouncer.bounce(profile);
                bouncer.history(987654, 0.9);
                b = bouncer.bounce(profile);
                deactivate(instance);
            }
            {
                auto instance = Instance{bundle, violations};
                activate(instance, Bouncer::rate, 4096, true);
                auto bouncer = Bouncer{instance};
                auto fresh = profile;
                fresh.resetup = false;
                reference = bouncer.bounce(fresh, true);
                deactivate(instance);
            }
            expect_true(a == b, std::format("takes differ: {}", first_difference(a, b)));
            expect_true(a == reference, std::format("a take differs from a fresh instance: {}", first_difference(a, reference)));
            check_clean(violations, "bounce");
        });
    }
}

// MARK: - scenarios

auto add_scenarios(const Bundle& bundle) -> void
{
    Tests::add("lifecycle: scan-style create and terminate, never activated", [&bundle] {
        auto violations = Violations{};
        for (auto n = 0; n < 5; ++n) { auto instance = Instance{bundle, violations}; }
        tiny::hosts::pump_main(10ms);
        check_clean(violations, "create/terminate");
    });

    Tests::add("lifecycle: activate, process, deactivate across rates, blocks and offline", [&bundle] {
        auto violations = Violations{};
        {
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            for (auto cycle = 0; cycle < 8; ++cycle) {
                activate(instance, rates[random.below(rates.size())], block_sizes[random.below(block_sizes.size())], random.chance(0.3));
                auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(cycle)};
                engine.start();
                for (auto t = 0; t < 20; ++t) instance.service();
                check_result(engine.stop(), "processing");
                deactivate(instance);
                instance.service();
            }
        }
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "lifecycle");
    });

    // A restart forgets note names, so a note named before it would lose its off and sound forever.
    Tests::add("notes: a note-on in the first block after setProcessing still ends at its note-off", [&bundle] {
        auto violations = Violations{};
        {
            auto instance = Instance{bundle, violations};
            if (instance.event_inputs == 0) return;
            activate(instance, 48000, 512, false);
            auto data = HostProcessData{};
            data.prepare(*instance.component, 512, kSample32);
            data.processMode = kRealtime;
            auto events = EventList{8};
            data.inputEvents = &events;
            auto thread = std::thread{[&] {
                const auto render = [&] {
                    data.numSamples = 512;
                    for (auto b = 0; b < data.numInputs; ++b)
                        for (auto c = 0; c < data.inputs[b].numChannels; ++c) std::fill_n(data.inputs[b].channelBuffers32[c], 512, 0.f);
                    expect_true(instance.processor->process(data) == kResultOk, "process failed");
                    events.clear();
                    auto peak = 0.f;
                    for (auto b = 0; b < data.numOutputs; ++b)
                        for (auto c = 0; c < data.outputs[b].numChannels; ++c)
                            for (auto f = 0; f < 512; ++f) peak = std::max(peak, std::abs(data.outputs[b].channelBuffers32[c][f]));
                    return peak;
                };
                const auto note = [&](bool on) {
                    auto e = Event{};
                    e.busIndex = 0;
                    e.type = on ? Event::kNoteOnEvent : Event::kNoteOffEvent;
                    if (on) e.noteOn = {0, 60, 0.f, 0.8f, 0, -1};
                    else e.noteOff = {0, 60, 0.f, -1, 0.f};
                    events.addEvent(e);
                };
                for (auto take = 0; take < 2; ++take) {
                    instance.processor->setProcessing(true);
                    note(true);
                    auto sounding = 0.f;
                    for (auto b = 0; b < 20; ++b) sounding = std::max(sounding, render());
                    note(false);
                    for (auto b = 0; b < 48000 * 4 / 512; ++b) (void)render(); // Past any release.
                    const auto left = render();
                    if (sounding > 0.f) expect_true(left == 0.f, std::format("take {}: still sounding at {} four seconds after the note-off", take, left));
                    instance.processor->setProcessing(false);
                }
            }};
            thread.join();
            deactivate(instance);
        }
        check_clean(violations, "notes");
    });

    Tests::add("state: save, load, save is identical, whole and trickled, inactive and active", [&bundle] {
        auto violations = Violations{};
        {
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            const auto comp = instance.save_component(random);
            const auto ctrl = instance.save_controller(random);
            for (const auto chunk : {0u, 1u, 7u}) {
                expect_true(instance.load(comp, ctrl, random, chunk), std::format("load failed with {}-byte reads", chunk));
                expect_true(instance.save_component(random) == comp, std::format("processor state changed across a load with {}-byte reads", chunk));
                expect_true(instance.save_controller(random) == ctrl, std::format("controller state changed across a load with {}-byte reads", chunk));
            }
            activate(instance, 48000, 512, false);
            auto engine = Engine{instance, g_options.seed};
            engine.start();
            for (auto n = 0; n < 20; ++n) {
                expect_true(instance.load(comp, ctrl, random, n % 2 ? 3u : 0u), "load while processing failed");
                instance.service();
            }
            check_result(engine.stop(), "processing");
            deactivate(instance);
            instance.service();
            expect_true(instance.load(comp, ctrl, random), "load");
            expect_true(instance.save_component(random) == comp, "processor state changed across loads while processing");
        }
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "state");
    });

    Tests::add("state: truncated and corrupted chunks never crash, and a good one restores", [&bundle] {
        auto violations = Violations{};
        {
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            const auto comp = instance.save_component(random);
            const auto ctrl = instance.save_controller(random);
            for (auto size = size_t{}; size < comp.size(); ++size) (void)instance.load(std::vector<char>(comp.begin(), comp.begin() + static_cast<std::ptrdiff_t>(size)), ctrl, random);
            for (auto size = size_t{}; size < ctrl.size(); size += 1 + ctrl.size() / 64) (void)instance.load(comp, std::vector<char>(ctrl.begin(), ctrl.begin() + static_cast<std::ptrdiff_t>(size)), random);
            for (auto n = 0; n < 200; ++n) {
                auto bad = n % 2 ? comp : ctrl;
                for (auto flips = 1 + random.below(4); flips > 0; --flips) bad[random.below(static_cast<uint32_t>(bad.size()))] ^= static_cast<char>(1 + random.below(255));
                if (n % 2) (void)instance.load(bad, ctrl, random, random.below(4));
                else (void)instance.load(comp, bad, random, random.below(4));
            }
            expect_true(instance.load(comp, ctrl, random), "a good chunk after bad ones must load");
            expect_true(instance.save_component(random) == comp, "a good chunk after bad ones must restore the processor exactly");
        }
        tiny::hosts::pump_main(20ms);
        (void)violations.take();
    });

    Tests::add("params: displayed text re-parses to the same text", [&bundle] {
        auto violations = Violations{};
        {
            auto instance = Instance{bundle, violations};
            for (const auto& p : instance.params) {
                for (auto k = 0; k <= 20; ++k) {
                    auto v = k / 20.;
                    if (p.stepCount > 0) v = std::round(v * p.stepCount) / p.stepCount;
                    String128 text{}, again{};
                    if (instance.controller->getParamStringByValue(p.id, v, text) != kResultTrue) continue;
                    auto parsed = ParamValue{};
                    if (instance.controller->getParamValueByString(p.id, text, parsed) != kResultTrue) continue;
                    instance.controller->getParamStringByValue(p.id, parsed, again);
                    expect_true(std::u16string{reinterpret_cast<const char16_t*>(text)} == std::u16string{reinterpret_cast<const char16_t*>(again)},
                                std::format("param {}: text changed across a round trip at {}", p.id, v));
                }
            }
        }
        check_clean(violations, "params");
    });

    Tests::add("editor: open, use and close, idle and while processing, with loads while open", [&bundle] {
        auto violations = Violations{};
        {
            auto window = tiny::hosts::Window{};
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            const auto comp = instance.save_component(random);
            const auto ctrl = instance.save_controller(random);
            for (auto cycle = 0; cycle < 6; ++cycle) {
                const auto processing = cycle % 2 == 1;
                if (processing) activate(instance, 48000, 512, false);
                auto engine = processing ? std::make_unique<Engine>(instance, g_options.seed + static_cast<uint32_t>(cycle)) : nullptr;
                if (engine) engine->start();
                {
                    auto editor = Editor_session{instance, window, violations};
                    for (auto k = 0; k < 12; ++k) {
                        editor.use(random);
                        if (k % 4 == 3) (void)instance.load(comp, ctrl, random); // A host load reaches an open editor.
                        instance.service();
                    }
                }
                if (engine) {
                    check_result(engine->stop(), "processing");
                    deactivate(instance);
                }
                instance.service();
            }
        }
        tiny::hosts::pump_main(50ms);
        check_clean(violations, "editor");
    });

    Tests::add("editor teardown: view released and components terminated at once, mid-activity", [&bundle] {
        auto violations = Violations{};
        for (auto n = 0; n < 5; ++n) {
            {
                auto window = tiny::hosts::Window{};
                auto instance = Instance{bundle, violations};
                auto random = Random{g_options.seed + static_cast<uint32_t>(n)};
                activate(instance, 48000, 256, false);
                auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(n)};
                engine.start();
                {
                    auto editor = Editor_session{instance, window, violations};
                    for (auto k = 0; k < 6; ++k) editor.use(random);
                    check_result(engine.stop(), "processing");
                    deactivate(instance);
                }
            } // View released, then both components terminated, with no run loop in between.
            tiny::hosts::pump_main(30ms);
        }
        check_clean(violations, "editor teardown");
    });

    Tests::add("chaos: processing with automation while the UI thread loads state, queries and restarts", [&bundle] {
        auto violations = Violations{};
        {
            auto window = tiny::hosts::Window{};
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            auto editor = std::unique_ptr<Editor_session>{};
            auto comps = std::vector<std::vector<char>>{instance.save_component(random)};
            const auto ctrl = instance.save_controller(random);
            activate(instance, 48000, 512, false);
            auto engine = std::make_unique<Engine>(instance, g_options.seed);
            engine->start();
            auto blocks = long{};
            auto loads = 0, cycles = 0;

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(g_options.chaos_seconds);
            while (std::chrono::steady_clock::now() < deadline) {
                switch (random.below(9)) {
                    case 0: comps.push_back(instance.save_component(random, random.below(8))); break;
                    case 1: (void)instance.load(comps[random.below(static_cast<uint32_t>(comps.size()))], ctrl, random, random.below(8)); ++loads; break;
                    case 2:
                        for (const auto& p : instance.params) {
                            String128 text{};
                            instance.controller->getParamStringByValue(p.id, instance.controller->getParamNormalized(p.id), text);
                        }
                        break;
                    case 3: (void)instance.processor->getLatencySamples(); (void)instance.processor->getTailSamples(); break;
                    case 4:
                        if (instance.handler->latency_changed.load() || random.chance(0.1)) {
                            const auto r = engine->stop();
                            check_result(r, "processing");
                            blocks += r.blocks;
                            deactivate(instance);
                            instance.service();
                            activate(instance, rates[random.below(rates.size())], block_sizes[random.below(block_sizes.size())], random.chance(0.2));
                            engine = std::make_unique<Engine>(instance, g_options.seed + static_cast<uint32_t>(++cycles));
                            engine->start();
                        }
                        break;
                    case 5:
                        if (random.chance(0.15)) {
                            if (editor) editor.reset();
                            else editor = std::make_unique<Editor_session>(instance, window, violations);
                        }
                        else if (editor) editor->use(random);
                        break;
                    default: instance.service(); break;
                }
            }
            editor.reset();
            const auto last = engine->stop();
            check_result(last, "processing");
            blocks += last.blocks;
            deactivate(instance);
            instance.service();
            std::printf("  chaos: %ld blocks, %d loads, %d reactivations, %d restarts\n", blocks, loads, cycles, instance.handler->restarts.load());
        }
        tiny::hosts::pump_main(50ms);
        check_clean(violations, "chaos");
    });

    Tests::add("teardown: terminated straight after a burst of activity, with nothing drained", [&bundle] {
        auto violations = Violations{};
        for (auto n = 0; n < 10; ++n) {
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed + static_cast<uint32_t>(n)};
            const auto comp = instance.save_component(random);
            const auto ctrl = instance.save_controller(random);
            activate(instance, 48000, 256, false);
            auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(n)};
            engine.start();
            for (auto k = 0; k < 5; ++k) (void)instance.load(comp, ctrl, random);
            check_result(engine.stop(), "processing");
            deactivate(instance);
        } // Terminated without servicing the UI thread or the run loop.
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "teardown");
    });
}

// MARK: - session fixtures

auto to_bytes(const std::vector<char>& v) -> std::vector<uint8_t> { return {v.begin(), v.end()}; }
auto to_chars(const std::vector<uint8_t>& v) -> std::vector<char> { return {v.begin(), v.end()}; }

// The parameters a session restores: not read-only, not hidden (MIDI mapping, meters).
auto persisted(const ParameterInfo& p) -> bool
{
    return !(p.flags & ParameterInfo::kIsReadOnly) && !(p.flags & ParameterInfo::kIsHidden);
}

// Sessions saved by an older build must keep loading: parameters, the document record and the
// editor size. With --write-fixtures, this saves them instead.
auto add_fixture_scenarios(const Bundle& bundle) -> void
{
    const auto base = tiny::hosts::fixture_base(g_options, tiny::hosts::bundle_name(g_options.bundle), "vst3");
    if (base.empty()) return;

    if (g_options.write_fixtures) {
        Tests::add("fixtures: write a session", [&bundle, base] {
            auto violations = Violations{};
            auto window = tiny::hosts::Window{};
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};

            // A host's automation: to the processor in a sample-less flush, mirrored to the controller.
            auto changes = ParameterChanges{static_cast<int32>(instance.params.size())};
            for (auto k = size_t{}; k < instance.params.size(); ++k) {
                const auto& p = instance.params[k];
                if (!persisted(p)) continue;
                const auto value = p.stepCount > 0
                    ? tiny::hosts::fixture_value(k, 0, p.stepCount, true) / p.stepCount
                    : tiny::hosts::fixture_value(k, 0, 1, false);
                auto index = int32{}, point = int32{};
                if (auto* queue = changes.addParameterData(p.id, index)) queue->addPoint(0, value, point);
                instance.controller->setParamNormalized(p.id, value);
            }
            activate(instance, 48000, 512, false);
            instance.processor->setProcessing(true);
            auto flush = ProcessData{};
            flush.processMode = kRealtime;
            flush.symbolicSampleSize = kSample32;
            flush.inputParameterChanges = &changes;
            expect_true(instance.processor->process(flush) == kResultOk, "flush failed");
            instance.processor->setProcessing(false);
            deactivate(instance);
            instance.service();

            auto fixture = tiny::hosts::Session_fixture{};
            {
                auto editor = Editor_session{instance, window, violations};
                const auto [w, h] = editor.size(tiny::hosts::fixture_width, tiny::hosts::fixture_height);
                fixture.width = w;
                fixture.height = h;
            }
            fixture.state = to_bytes(instance.save_component(random));
            fixture.extra = to_bytes(instance.save_controller(random));
            for (const auto& p : instance.params) {
                if (persisted(p)) fixture.params.emplace_back(p.id, instance.controller->getParamNormalized(p.id));
            }
            tiny::hosts::write_fixture(base, fixture);
            check_clean(violations, "fixtures");
        });
        return;
    }

    const auto fixture = tiny::hosts::read_fixture(base);
    if (!fixture) return;

    Tests::add("fixtures: a session saved by an older build loads", [&bundle, fixture = *fixture] {
        auto violations = Violations{};
        {
            auto window = tiny::hosts::Window{};
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            expect_true(instance.load(to_chars(fixture.state), to_chars(fixture.extra), random), "load failed");
            instance.service();
            for (const auto& [id, expected] : fixture.params) {
                const auto value = instance.controller->getParamNormalized(id);
                expect_true(std::abs(value - expected) <= 1e-6, std::format("param {}: {} after load, saved {}", id, value, expected));
            }
            const auto record = tiny::hosts::find_record(fixture.state);
            expect_true(tiny::hosts::find_record(to_bytes(instance.save_component(random))) == record, "the document record didn't survive a load and save");
            const auto controller = to_bytes(instance.save_controller(random));
            for (const auto& text : fixture.texts) expect_true(tiny::hosts::contains_text(controller, text), std::format("'{}' isn't in the view after the load", text));
            if (fixture.width > 0) {
                auto editor = Editor_session{instance, window, violations};
                const auto [w, h] = editor.size();
                expect_true(w == fixture.width && h == fixture.height, std::format("editor opened at {}x{}, saved at {}x{}", w, h, fixture.width, fixture.height));
            }
        }
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "fixtures");
    });
}

// MARK: - user defaults

// The values a processor chunk holds, by address: after its 4-word header and count, one float each.
auto chunk_values(const std::vector<char>& chunk) -> std::vector<float>
{
    constexpr auto header = sizeof(uint32_t) * 4;
    if (chunk.size() < header) return {};
    auto count = uint32_t{};
    std::memcpy(&count, chunk.data() + header - sizeof(uint32_t), sizeof count);
    if (chunk.size() < header + size_t{count} * sizeof(float)) return {};
    auto out = std::vector<float>(count);
    std::memcpy(out.data(), chunk.data() + header, out.size() * sizeof(float));
    return out;
}

// The user's defaults (tinyplug's user_defaults): a new instance opens at the default window size and starts on the
// default preset, both halves on their own before the host's first sync; a session replaces both; a damaged file is no
// default at all.
auto add_user_default_scenarios(const Bundle& bundle) -> void
{
    static const auto values = [](Instance& instance) {
        auto out = std::vector<double>{};
        for (const auto& p : instance.params) if (persisted(p)) out.push_back(instance.controller->getParamNormalized(p.id));
        return out;
    };

    Tests::add("user defaults: a new instance opens at the default size, a session's own size wins", [&bundle] {
        auto violations = Violations{};
        {
            tiny::hosts::clear_user_defaults();
            auto window = tiny::hosts::Window{};
            auto random = Random{g_options.seed};
            auto factory = Instance{bundle, violations};
            auto preferred = std::pair<int32_t, int32_t>{}, want = std::pair<int32_t, int32_t>{}, own = std::pair<int32_t, int32_t>{};
            {
                auto editor = Editor_session{factory, window, violations};
                preferred = editor.size();
                if (preferred.first == 0) return; // No editor.
                want = editor.constrain(preferred.first + 37, preferred.second + 23);
            }
            const auto unsized = std::pair{factory.save_component(random), factory.save_controller(random)};
            {
                auto editor = Editor_session{factory, window, violations};
                own = editor.constrain(preferred.first + 11, preferred.second + 7);
                own = editor.size(own.first, own.second);
            }
            const auto sized = std::pair{factory.save_component(random), factory.save_controller(random)};

            tiny::hosts::write_default_window(preferred.first + 37, preferred.second + 23);
            {
                auto fresh = Instance{bundle, violations};
                auto editor = Editor_session{fresh, window, violations};
                const auto got = editor.size();
                expect_true(got == want, std::format("a new instance opened at {}x{}, the default is {}x{}", got.first, got.second, want.first, want.second));
            }
            {
                auto restored = Instance{bundle, violations};
                expect_true(restored.load(sized.first, sized.second, random), "load failed");
                auto editor = Editor_session{restored, window, violations};
                const auto got = editor.size();
                expect_true(got == own, std::format("a session saved at {}x{} opened at {}x{}", own.first, own.second, got.first, got.second));
            }
            {
                auto restored = Instance{bundle, violations};
                expect_true(restored.load(unsized.first, unsized.second, random), "load failed");
                auto editor = Editor_session{restored, window, violations};
                const auto got = editor.size();
                expect_true(got == want, std::format("a session without a size opened at {}x{}, the default is {}x{}", got.first, got.second, want.first, want.second));
            }
            tiny::hosts::clear_user_defaults();
        }
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "user defaults");
    });

    if (g_options.default_preset.empty()) return;

    Tests::add("user defaults: both halves start on the default preset on their own; a session replaces it; a bad file is none", [&bundle] {
        auto violations = Violations{};
        {
            tiny::hosts::clear_user_defaults();
            auto random = Random{g_options.seed};
            auto factory = Instance{bundle, violations};
            const auto factory_comp = factory.save_component(random);
            const auto factory_ctrl = factory.save_controller(random);
            const auto factory_values = values(factory);

            const auto expected = tiny::hosts::write_default_preset(g_options.default_preset, "Start Here");
            expect_true(expected.has_value(), "can't read the default preset fixture");
            if (!expected) return;

            // Each half on its own, before the host's first sync: they agree, and they're the preset.
            auto fresh = Instance{bundle, violations, false};
            const auto comp = fresh.save_component(random);
            const auto chunk = chunk_values(comp);
            for (const auto& p : fresh.params) {
                if (!persisted(p) || p.id >= chunk.size()) continue;
                const auto controller = fresh.controller->getParamNormalized(p.id);
                expect_true(std::abs(controller - static_cast<double>(chunk[p.id])) <= 1e-6,
                            std::format("param {}: the controller started at {}, the processor at {}", p.id, controller, chunk[p.id]));
            }
            const auto started = values(fresh);
            expect_true(started != factory_values || tiny::hosts::find_record(to_bytes(comp)) != tiny::hosts::find_record(to_bytes(factory_comp)),
                        "a new instance didn't start on the default preset");
            if (!expected->record.empty()) {
                expect_true(tiny::hosts::find_record(to_bytes(comp)) == expected->record, "the processor's document isn't the default preset's");
            }
            const auto ctrl = to_bytes(fresh.save_controller(random));
            expect_true(tiny::hosts::contains_text(ctrl, expected->name), "the controller's view didn't hear the default preset's name");

            // The host's first sync moves nothing.
            fresh.first_sync();
            fresh.service();
            expect_true(values(fresh) == started, "the first sync moved a value");
            expect_true(tiny::hosts::contains_text(to_bytes(fresh.save_controller(random)), expected->name), "the first sync lost the name");

            // It processes from there.
            activate(fresh, 48000, 512, false);
            {
                auto engine = Engine{fresh, g_options.seed};
                engine.start();
                for (auto t = 0; t < 10; ++t) fresh.service();
                check_result(engine.stop(), "processing from the default preset");
            }
            deactivate(fresh);

            // A session replaces it whole.
            {
                auto restored = Instance{bundle, violations};
                expect_true(restored.load(factory_comp, factory_ctrl, random), "load failed");
                restored.service();
                expect_true(values(restored) == factory_values, "a session didn't replace the default preset's values");
                expect_true(tiny::hosts::find_record(to_bytes(restored.save_component(random))) == tiny::hosts::find_record(to_bytes(factory_comp)), "nor its document");
                expect_true(!tiny::hosts::contains_text(to_bytes(restored.save_controller(random)), expected->name), "nor its name");
            }

            // A file that isn't a preset is no default.
            for (const auto* text : {"{ not json", "[1, 2, 3]", ""}) {
                tiny::hosts::write_default_preset_text(text);
                auto other = Instance{bundle, violations};
                expect_true(values(other) == factory_values && other.save_component(random) == factory_comp,
                            std::format("a default preset file holding '{}' changed a new instance", text));
            }
            tiny::hosts::clear_user_defaults();
        }
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "user defaults");
    });
}

// MARK: - exported presets

// A .vstpreset's component and controller chunks. The SDK's layout: 'VST3', a version, a 32-byte class
// id and the chunk list's offset; the list is 'List', a count, then {id[4], offset, size} per chunk.
auto read_vstpreset(const std::string& path) -> std::optional<std::pair<std::vector<char>, std::vector<char>>>
{
    const auto bytes = tiny::hosts::read_file(path);
    if (!bytes || bytes->size() < 48 || std::memcmp(bytes->data(), "VST3", 4) != 0) return std::nullopt;
    auto read = [&](size_t at, auto& out) { std::memcpy(&out, bytes->data() + at, sizeof(out)); };
    auto list = int64_t{};
    read(40, list);
    if (list < 0 || static_cast<size_t>(list) + 8 > bytes->size() || std::memcmp(bytes->data() + list, "List", 4) != 0) return std::nullopt;
    auto count = int32_t{};
    read(static_cast<size_t>(list) + 4, count);

    auto comp = std::vector<char>{}, ctrl = std::vector<char>{};
    for (auto k = 0; k < count; ++k) {
        const auto entry = static_cast<size_t>(list) + 8 + static_cast<size_t>(k) * 20;
        if (entry + 20 > bytes->size()) return std::nullopt;
        auto offset = int64_t{}, size = int64_t{};
        read(entry + 4, offset);
        read(entry + 12, size);
        if (offset < 0 || size < 0 || static_cast<size_t>(offset + size) > bytes->size()) return std::nullopt;
        const auto* begin = reinterpret_cast<const char*>(bytes->data()) + offset;
        if (!std::memcmp(bytes->data() + entry, "Comp", 4)) comp.assign(begin, begin + size);
        if (!std::memcmp(bytes->data() + entry, "Cont", 4)) ctrl.assign(begin, begin + size);
    }
    return std::pair{comp, ctrl};
}

// A factory preset from tools/presets' exporter, loaded as a host loads a .vstpreset: both chunks.
auto add_preset_scenarios(const Bundle& bundle) -> void
{
    const auto base = tiny::hosts::preset_base(g_options, "vst3");
    Tests::add("presets: an exported .vstpreset loads", [&bundle, base] {
        auto violations = Violations{};
        {
            const auto chunks = read_vstpreset(g_options.preset);
            expect_true(chunks.has_value(), std::format("{} isn't a .vstpreset", g_options.preset));
            if (!chunks) return;
            const auto& [comp, ctrl] = *chunks;
            auto instance = Instance{bundle, violations};
            auto random = Random{g_options.seed};
            expect_true(instance.load(comp, ctrl, random), "load failed");
            instance.service();

            auto loaded = tiny::hosts::Session_fixture{};
            for (const auto& p : instance.params) {
                if (persisted(p)) loaded.params.emplace_back(p.id, instance.controller->getParamNormalized(p.id));
            }
            if (g_options.write_fixtures) {
                tiny::hosts::write_expect(base, loaded);
                return;
            }
            auto expected = tiny::hosts::Session_fixture{};
            expect_true(tiny::hosts::read_expect(base, expected), std::format("no {}.expect", base.string()));
            for (const auto& [id, value] : expected.params) {
                const auto got = instance.controller->getParamNormalized(id);
                expect_true(std::abs(got - value) <= 1e-6, std::format("param {}: {} after load, expected {}", id, got, value));
            }
            const auto record = tiny::hosts::find_record(to_bytes(comp));
            expect_true(tiny::hosts::find_record(to_bytes(instance.save_component(random))) == record, "the preset's document didn't load");
            const auto controller = to_bytes(instance.save_controller(random));
            for (const auto& text : expected.texts) expect_true(tiny::hosts::contains_text(controller, text), std::format("'{}' isn't in the view after the load", text));
        }
        tiny::hosts::pump_main(20ms);
        check_clean(violations, "presets");
    });
}

} // namespace

auto main(int argc, char** argv) -> int
{
    g_options = tiny::hosts::parse_options(argc, argv);
    if (g_options.bundle.empty()) {
        std::printf("usage: vst3_host <Plugin.vst3> [--seed N] [--seconds S] [--fixtures DIR [--write-fixtures] [--preset FILE]]\n");
        return 2;
    }
    std::printf("vst3_host: %s, seed %u\n", g_options.bundle.c_str(), g_options.seed);
    tiny::hosts::gui_init();
    try {
        const auto bundle = Bundle{g_options.bundle};
        if (!g_options.preset.empty()) {
            add_preset_scenarios(bundle);
            return audio_bench::Tests::run_all() == 0 ? 0 : 1;
        }
        if (g_options.write_fixtures) {
            add_fixture_scenarios(bundle);
            return audio_bench::Tests::run_all() == 0 ? 0 : 1;
        }
        add_scenarios(bundle);
        add_bounce_scenarios(bundle);
        add_fixture_scenarios(bundle);
        add_user_default_scenarios(bundle);
        return audio_bench::Tests::run_all() == 0 ? 0 : 1;
    }
    catch (const std::exception& e) {
        std::printf("vst3_host: %s\n", e.what());
        return 1;
    }
}
