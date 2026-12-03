#import "audio_unit.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>

#import <AVFoundation/AVFoundation.h>
#import <CoreAudioKit/AUViewController.h>

#import "AUProcessHelper.hpp"
#import "BufferedAudioBus.hpp"
#import "DSPKernel.hpp"

#include <tiny_core/relay.hpp>
#include <tiny_core/pending_load.hpp>
#include <tiny_platform/platform_paths.hpp>
#include <tinyplug/user_defaults.hpp>
#include "plug_info.hpp"
#include "preset_list.hpp"

#if !__has_feature(objc_arc)
static_assert(false, "ARC must be enabled for this file");
#endif

// A fullState a host set off main, waiting for main to apply it.
using Auv3_knobs = std::array<double, tiny::User_params::num_params>;
struct Auv3_pending_state {
    NSDictionary<NSString*, id>* full_state{};
    Auv3_knobs before{}; // Before the first load main hasn't applied, for the undo step.
    Auv3_knobs after{};
};
using Auv3_pending_ptr = std::shared_ptr<const Auv3_pending_state>;

static auto presets_path() -> std::filesystem::path
{
    using namespace tiny;
    return platform::Paths::shared_writable({Plug_info::company_directory_name, Plug_info::product_directory_name}) / "Presets";
}

@interface Auv3_AUAudioUnit()
@property (nonatomic, readwrite) AUParameterTree *parameterTree;
@property AUAudioUnitBusArray *inputBusArray;
@property AUAudioUnitBusArray *outputBusArray;
@property (nonatomic, readonly) AUAudioUnitBus *outputBus;
@property (atomic, readwrite) AUAudioUnitPreset *preset; // Atomic: hosts set presets off main.
- (void)updateReportedLatency;
@end

@implementation Auv3_AUAudioUnit {
    // Latency reporting. Updated on main only; the render thread posts to the kernel's relay.
    NSTimeInterval _latency;
    
    // C++ members need to be ivars; they would be copied on access if they were properties.
    bool _parameterTreeSetup;
    DSPKernel _kernel;
    std::shared_ptr<tiny::User_editor> _editor;
    // Undo history and action queue live on the AU (plug-in lifetime), not in the
    // view, so the editor's edit::Context (built once at construction) stays valid
    // across window open/close and host preset loads are captured with the window closed.
    tiny::Undo_history _undo_history;
    tiny::Action_queue _actions;
    tiny::Task_manager _tasks; // Here, beside the editor and worker it serves; the view controller borrows it.
#if TINY_HAS_WORKER
    // The worker, as in every other wrapper: plug-in lifetime, same side as the editor. Optional
    // because an ivar can't take constructor arguments; emplaced in init.
    DSPKernel::Worker_from_proc_q _worker_from_proc;
    DSPKernel::Worker_from_edit_q _worker_from_edit;
    DSPKernel::Worker_to_proc_q _worker_to_proc;
    DSPKernel::Worker_to_edit_q _worker_to_edit;
    std::optional<tiny::User_worker> _worker;
    std::optional<tiny::work::Runner<tiny::User_worker>> _worker_runner;
#endif
#if TINY_HAS_STATE
    tiny::state::Editor_link<tiny::models::Resolved::State> _state_link; // The kernel holds the processor's copy.
#endif
    BufferedInputBus _inputBus;
    BufferedOutputBus _ownedOutput; // Render memory when there's no input to render in place into.
#if TINY_WANTS_SIDECHAIN
    BufferedInputBus _sidechainBus;
#endif
    NSArray<AUAudioUnitBus *> *_inputBuses;
    NSArray<AUAudioUnitPreset*>* _factory_presets;
    
    std::unique_ptr<tiny::State_adapter> _state_adapter;

    // Hosts save and load fullState (and presets) from any thread. A save builds on the calling
    // thread from what is safe anywhere; a load from off main waits in `_pending` (and is the state
    // meanwhile) until `_apply_relay` applies it on main, where the editor, undo and document live.
    tiny::Pending_load<Auv3_pending_ptr> _pending;
    std::optional<tiny::Relay> _apply_relay;
    std::optional<tiny::Edit_store> _edit_store; // The editor's view state, window size and load count.
    std::vector<double> _start_knobs; // What the parameters start at, in knob space: written in init, then only read.
    
    std::unique_ptr<AUProcessHelper> _processHelper;
    std::unordered_map<AUParameterAddress, AUParameterObserverToken> _observerTokens;
}

@synthesize parameterTree = _parameterTree;

- (instancetype)initWithComponentDescription:(AudioComponentDescription)componentDescription options:(AudioComponentInstantiationOptions)options error:(NSError **)outError {
    self = [super initWithComponentDescription:componentDescription options:options error:outError];
    
    if (self == nil) { return nil; }
    
    [self setupAudioBuses];
    _parameterTreeSetup = false;

#if TINY_HAS_WORKER
    auto* to_proc = &_worker_to_proc;
    auto* to_edit = &_worker_to_edit;
    _worker.emplace(tiny::work::Replies{
        [to_proc](const auto& m) { return to_proc->push(m); },
        [to_edit](const auto& m) { return to_edit->push(m); }
    }, _tasks.actor());
    _worker_runner.emplace(&*_worker, &_worker_from_proc, &_worker_from_edit);
    _kernel.bindWorkerQueues(&_worker_from_proc, &_worker_to_proc);
#endif

#if TINY_HAS_STATE
    tiny::state::connect_in_process(_state_link, _kernel.state());
    _state_link.bind(_undo_history);
#endif
    _undo_history.bind_actions(_actions.actor());
    _edit_store.emplace(tiny::sizing_of<tiny::User_editor>());
    _edit_store->bind(_undo_history);
    
    _observerTokens = {};
    
    using namespace tiny;
    auto temp = [NSMutableArray arrayWithCapacity:Preset_list::num_presets];
    for (size_t i = {}; i < Preset_list::num_presets; ++i) {
        auto preset = [[AUAudioUnitPreset alloc] init];
        preset.number = static_cast<NSInteger>(i);
        preset.name = [NSString stringWithUTF8String:Preset_list::names[i]];
        [temp addObject:preset];
    }
    _factory_presets = [temp copy];
    
    using namespace params;
    //const auto num_params = User_params::num_params;
    
    using Provider = State_adapter::Provider;
    __weak typeof(self) self_ = self;
    _state_adapter = std::make_unique<State_adapter>(Provider{
        .load_model = [self_]() {
            return State_adapter::Load_model{
                .param_tree = &User_params::param_tree(),
                .num_params = User_params::num_params
            };
        },
        .save_model = [self_](){
            auto s = self_;
            return s ? [s liveSaveModel] : State_adapter::Save_model{};
        }
    });

    __weak Auv3_AUAudioUnit* apply_self = self;
    _apply_relay.emplace(tiny::Relay::Spec{
        .execute = [apply_self] {
            if (auto s = apply_self) [s applyPendingState];
        },
        .interval = 0.05,
    });

    [self startFromUserDefaults]; // Before the parameter tree is built and the host's first fullState.

    return self;
}

// A new instance starts on the user's defaults: the window size the editor asks for, and the default preset's values,
// document and name, as though they were the plug-in's own. The values wait in `_start_knobs` until the parameter tree
// is built (setupParameterTree), which hands them to the kernel. No undo step, and nothing told to the host. Whatever
// the host loads afterwards replaces all of it.
- (void)startFromUserDefaults {
    using namespace tiny;

    const auto defaults = params::make_defaults<double, User_params>(params::Space::Knob);
    _start_knobs.assign(defaults.begin(), defaults.end());

    if (const auto size = user_defaults::window_size()) _edit_store->set_default_size(*size);

    const auto preset = user_defaults::initial_preset();
    if (!preset) return;
    preset->for_each_value([&](uint32_t address, double knob) { _start_knobs[address] = knob; });
#if TINY_HAS_STATE
    const auto doc = state::decode_record_or_default<models::Resolved::State>(preset->record);
    _kernel.state().on_session_load(doc);
    _state_link.seed(doc);
#endif
    _edit_store->seed(preset->info(), preset->knob_params());
}

// [any] The state-adapter model, from the parameter tree and the processor's document.
- (tiny::State_adapter::Save_model)liveSaveModel {
    using namespace tiny;
    using namespace params;

    auto values = _start_knobs; // What a parameter not in the tree yet holds.
    if (values.size() != User_params::num_params) {
        const auto defaults = params::make_defaults<double, User_params>(params::Space::Knob);
        values.assign(defaults.begin(), defaults.end());
    }
    for (AUParameter *param in _parameterTree.allParameters) {
        const auto addr = static_cast<uint32_t>(param.address);
        const auto& spec = User_params::param_spec(addr);
        values[param.address] = params::host_to_knob(param.value, spec.semantics);
    }

    return State_adapter::Save_model{
        .version = 1,
        .param_tree = &User_params::param_tree(),
        .param_values = values,
#if TINY_HAS_STATE
        .state_record = [&] {
            auto doc = models::Resolved::State{};
            _kernel.state().snapshot(doc);
            return state::encode_record(doc);
        }(),
#endif
    };
}

// [main] A load that arrived off main.
- (void)applyPendingState {
    if (const auto load = _pending.take()) {
        [self applySession:(*load)->full_state before:(*load)->before after:(*load)->after];
    }
}

- (void)dealloc {
    _tasks.shutdown(); // First: no task may outlive the editor or worker it captures.
    _apply_relay.reset();
#if TINY_HAS_WORKER
    _worker_runner.reset(); // Joins the worker thread before the worker goes.
    _worker.reset();
#endif
    // Backstop. Unlike AUBase, AUAudioUnit does not guarantee `deallocateRenderResources`
    // runs before this, and a delivery must not observe a half-torn-down AU.
    _kernel.stop_relay();
}

// Peek, never accept: the accept belongs to the `latency` getter, because the host reading
// the property is the only thing that means it adopted the value. Compared against the ivar
// rather than `self.latency`, which would call that getter and advance the handshake.
// Main thread only — KVO observers run on the posting thread.
- (void)updateReportedLatency {
    const auto latency_secs = _kernel.peek_latency_secs();
    if (_latency == latency_secs) { return; }

    [self willChangeValueForKey:@"latency"];
    _latency = latency_secs;
    [self didChangeValueForKey:@"latency"];
}

#pragma mark - AUAudioUnit Setup

- (void)setupAudioBuses {
    // Create the output bus first
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:44100 channels:2];
    _outputBus = [[AUAudioUnitBus alloc] initWithFormat:format error:nil];
    _outputBus.maximumChannelCount = 2;
    
    // Create the input and output busses. An instrument has no main input; a note effect keeps
    // a silent output, since AU renders are pulled through one.
    _inputBus.init(format, 2);
    _ownedOutput.init(format, 2);
    NSMutableArray *temp = [[NSMutableArray alloc] init]; // The buffered buses themselves, so a host's format change reaches their buffers.
    if (tiny::Plug_info::Wants::audio_in) { [temp addObject:_inputBus.bus]; }
    
#if TINY_WANTS_SIDECHAIN
    // Sidechain?
    _sidechainBus.init(format, 2);
    [temp addObject:_sidechainBus.bus];
#endif
    
    _inputBuses = [temp copy];
    
    // Create the input and output bus arrays.
    _inputBusArray  = [[AUAudioUnitBusArray alloc] initWithAudioUnit:self
                                                             busType:AUAudioUnitBusTypeInput
                                                              busses: _inputBuses];
    // then an array with it
    _outputBusArray = [[AUAudioUnitBusArray alloc] initWithAudioUnit:self
                                                             busType:AUAudioUnitBusTypeOutput
                                                              busses: @[_outputBus]];
}

- (void)setupParameterTree {
    using namespace tiny;
    
    if (_parameterTreeSetup == false) {
        // Build the tree
        const auto tree = User_params::param_tree();
        
        // Traverse the tree, creating parameters and groups along the way.
        auto make_node = [&](auto&& self_, const params::Node& node) -> AUParameterNode* {
            return std::visit(Inline_visitor{
                [&](const params::Spec& spec) -> AUParameterNode* {
                    return [self makeParameterFor:spec];
                },
                [&](const params::Group& group) -> AUParameterNode* {
                    NSMutableArray<AUParameterNode*>* children = [NSMutableArray array];
                    for (const auto& child : group.nodes) {
                        [children addObject:self_(self_, child)];
                    }
                    NSString* identifier = [NSString stringWithUTF8String:group.identifier.c_str()];
                    NSString* name = [NSString stringWithUTF8String:group.name.c_str()];
                    return [AUParameterTree createGroupWithIdentifier:identifier name:name children:children];
                }
            }, node);
        };
        
        // Most likely the root is a group, don't create a named group for it.
        AUParameterTree* parameter_tree = nil;
        if (const auto* g = std::get_if<params::Group>(&tree)) {
            NSMutableArray<AUParameterNode*>* rootChildren = [NSMutableArray array];
            for (auto const& child : g->nodes) {
                [rootChildren addObject:make_node(make_node, child)];
            }
            parameter_tree = [AUParameterTree createTreeWithChildren:rootChildren];
        }
        else if (const auto* s = std::get_if<params::Spec>(&tree)) {
            AUParameter *parameter = [self makeParameterFor:*s];
            parameter_tree = [AUParameterTree createTreeWithChildren:@[parameter]];
        }
        
        // The values this instance starts at (its defaults, or the user's default preset), before the callbacks
        // exist, so setting them notifies no one.
        for (AUParameter *param in parameter_tree.allParameters) {
            const auto address = static_cast<uint32_t>(param.address);
            if (address >= _start_knobs.size()) continue;
            const auto& spec = User_params::param_spec(address);
            param.value = static_cast<AUValue>(params::knob_to_host(_start_knobs[address], spec.semantics));
        }

        // Send the Parameter default values to the Kernel before setting up the parameter callbacks, so that the defaults set in the Kernel.hpp don't propagate back to the AUParameters via GetParameter
        for (AUParameter *param in parameter_tree.allParameters) {
            _kernel.setParameter(param.address, param.value);
        }
        
        [self setupParameterCallbacks:parameter_tree];

        // Publish last and complete: AudioToolbox reads the tree from its own threads, so it must
        // never see a partial one. Through the setter because hosts KVO-observe the property.
        self.parameterTree = parameter_tree;
        
        _parameterTreeSetup = true;
    }
}

- (tiny::Undo_history*)undoHistory {
    return &_undo_history;
}

- (tiny::Task_manager*)tasks {
    return &_tasks;
}

- (tiny::Action_queue*)actions {
    return &_actions;
}

#if TINY_HAS_STATE
- (tiny::state::Editor_actor<tiny::models::Resolved::State>)stateActor {
    return _state_link.actor();
}
#endif

#if TINY_HAS_NOTES_IN
- (tiny::Note_sender)noteSender {
    auto* kernel = &_kernel;
    return tiny::Note_sender{[kernel](const tiny::midi::Performance& e) { return kernel->notes().post_from_editor(e); }};
}
#endif

#if TINY_HAS_NOTE_EXPRESSION
- (BOOL)supportsMPE {
    return YES;
}
#endif

#if TINY_HAS_NOTES_OUT
- (NSArray<NSString*>*)MIDIOutputNames {
    return @[@"Notes Out"];
}
#endif

- (tiny::State_adapter*)stateAdapter {
    return _state_adapter.get();
}

- (tiny::Edit_store*)editStore {
    return &*_edit_store;
}

// MARK: - makeReceiver

- (tiny::edit::Connection)makeReceiver {
    using namespace tiny;
    using namespace params;
    __weak typeof(self) self_ = self;
    // A gesture edge or value, to the host through the parameter tree, as from this AU (its observer token).
    const auto post = [self_](std::uint32_t address, AUValue value, AUParameterAutomationEventType type) {
        auto s = self_;
        if (!s) return;
        auto* auparam = [s->_parameterTree parameterWithAddress:address];
        auto it = s->_observerTokens.find(auparam.address);
        auto* token = it != s->_observerTokens.end() ? it->second : nil;
        [auparam setValue:value originator:token atHostTime:0 eventType:type];
    };
    return edit::Connection{
        .get_param = [self_](uint32_t addr) {
            auto s = self_;
            if (!s) return double{};
            const auto& spec = User_params::param_spec(addr);
            const auto host = s->_kernel.getParameter(addr);
            const auto knob = params::host_to_knob(host, spec.semantics);
            return knob;
        },
#if TINY_HAS_METERS
        .read_meters = [self_](std::span<float> out) {
            if (auto s = self_) s->_kernel.read_meters(out);
        },
#endif
#if TINY_HAS_BLOCKS
        .read_blocks = [self_](blocks::Frames<models::Resolved::Blocks>& out) {
            if (auto s = self_) s->_kernel.read_blocks(out);
        },
#endif
        .begin = [self_, post](std::uint32_t address) {
            if (auto s = self_) post(address, s->_kernel.getParameter(address), AUParameterAutomationEventTypeTouch);
        },
        .set = [post](std::uint32_t address, double knob) {
            const auto host = params::knob_to_host(knob, User_params::param_spec(address).semantics);
            post(address, static_cast<AUValue>(host), AUParameterAutomationEventTypeValue);
        },
        .end = [self_, post](std::uint32_t address) {
            if (auto s = self_) post(address, s->_kernel.getParameter(address), AUParameterAutomationEventTypeRelease);
        },
#if TINY_HAS_STATE
        .sync_state = [self_]() {
            if (auto s = self_) s->_state_link.sync();
        },
#endif
        .end_frame = [self_]() {
            if (auto s = self_) s->_edit_store->end_frame();
        },
    };
}

- (void)setEditor:(std::shared_ptr<tiny::User_editor>)editor {
    _editor = editor;
}

#if TINY_HAS_WORKER
- (void)bindEditorToWorker {
    if (!_editor) return;
    auto* from_edit = &_worker_from_edit;
    tiny::try_bind_worker(*_editor, tiny::work::Editor_actor{
        [from_edit](const auto& m) { return from_edit->push(m); }
    });
}

- (void)drainWorkerToEditor {
    if (!_editor) return;
    tiny::try_drain_worker_to_editor(*_editor, _worker_to_edit);
}
#endif

// MARK: - makeParameterFor

- (AUParameter*)makeParameterFor:(const tiny::params::Spec&)spec {
    using namespace tiny;
    using namespace params;

    NSString* identifier = [NSString stringWithUTF8String:spec.identity.identifier.c_str()];
    NSString* name = [NSString stringWithUTF8String:spec.name.c_str()];

    auto flags_for = [](params::Policy policy) -> AudioUnitParameterOptions {
        switch (policy) {
            case params::Policy::Automation: return kAudioUnitParameterFlag_IsWritable | kAudioUnitParameterFlag_IsReadable;
            case params::Policy::Control: return kAudioUnitParameterFlag_IsReadable;
            case params::Policy::Hidden: return {};
            case params::Policy::Interface: return kAudioUnitParameterFlag_OmitFromPresets;
            default: return kAudioUnitParameterFlag_IsWritable | kAudioUnitParameterFlag_IsReadable;
        }
    };

    AUParameter* parameter = std::visit(Inline_visitor{
        [&](const params::Semantics::Bool& b) {
            AUParameter* param = [AUParameterTree createParameterWithIdentifier:identifier
                                                                           name:name
                                                                        address:spec.identity.address
                                                                            min:0
                                                                            max:1
                                                                            unit:kAudioUnitParameterUnit_Boolean
                                                                        unitName:nil
                                                                            flags:flags_for(spec.policy) | kAudioUnitParameterFlag_ValuesHaveStrings
                                                                    valueStrings:nil
                                                            dependentParameters:nil];
            param.value = b.def_val ? 1.f : 0.f;
            return param;
        },
        [&](const params::Semantics::List& l) {
            NSMutableArray<NSString*>* valueStrings = [NSMutableArray array];
            for (const auto& item : l.items) {
                [valueStrings addObject:[NSString stringWithUTF8String:std::string{item}.c_str()]];
            }
            AUParameter* param = [AUParameterTree createParameterWithIdentifier:identifier
                                                                           name:name
                                                                        address:spec.identity.address
                                                                            min:0
                                                                            max:static_cast<float>(l.items.size() - 1)
                                                                           unit:kAudioUnitParameterUnit_Indexed
                                                                       unitName:nil
                                                                          flags:flags_for(spec.policy) | kAudioUnitParameterFlag_ValuesHaveStrings
                                                                   valueStrings:valueStrings
                                                            dependentParameters:nil];
            param.value = static_cast<float>(l.def_val);
            return param;
        },
        [&](const params::Semantics::Int& i) {
            AUParameter* param = [AUParameterTree createParameterWithIdentifier:identifier
                                                                           name:name
                                                                        address:spec.identity.address
                                                                            min:static_cast<float>(i.min_val)
                                                                            max:static_cast<float>(i.max_val)
                                                                           unit:kAudioUnitParameterUnit_Indexed
                                                                       unitName:nil
                                                                          flags:flags_for(spec.policy) | kAudioUnitParameterFlag_ValuesHaveStrings
                                                                   valueStrings:nil
                                                            dependentParameters:nil];
            param.value = static_cast<float>(i.def_val);
            return param;
        },
        [&](const params::Semantics::Real& r) {
            AUParameter* param = [AUParameterTree createParameterWithIdentifier:identifier
                                                                           name:name
                                                                        address:spec.identity.address
                                                                            min:0
                                                                            max:1
                                                                           unit:kAudioUnitParameterUnit_Generic
                                                                       unitName:nil
                                                                          flags:flags_for(spec.policy) | kAudioUnitParameterFlag_ValuesHaveStrings
                                                                   valueStrings:nil
                                                            dependentParameters:nil];
            param.value = static_cast<float>(params::plain_to_host(r.def_val, r));
            return param;
        },
        [&](const params::Semantics::Fixed& f) {
            AUParameter* param = [AUParameterTree createParameterWithIdentifier:identifier
                                                                           name:name
                                                                        address:spec.identity.address
                                                                            min:static_cast<float>(f.min_val)
                                                                            max:static_cast<float>(f.max_val)
                                                                           unit:kAudioUnitParameterUnit_Generic
                                                                       unitName:nil
                                                                          flags:flags_for(spec.policy) | kAudioUnitParameterFlag_ValuesHaveStrings
                                                                   valueStrings:nil
                                                            dependentParameters:nil];
            param.value = static_cast<float>(f.def_val);
            return param;
        }
    }, spec.semantics);
    
    return parameter;
}

- (void)setupParameterCallbacks:(AUParameterTree*)tree {
    using namespace tiny;
    using namespace params;
    
    // Make a local pointer to the kernel to avoid capturing self.
    __block DSPKernel *kernel = &_kernel;
    
    // implementorValueObserver is called when a parameter changes value.
    tree.implementorValueObserver = ^(AUParameter *param, AUValue value) {
        kernel->setParameter(param.address, value);
    };
    
    // implementorValueProvider is called when the value needs to be refreshed.
    tree.implementorValueProvider = ^(AUParameter *param) {
        return kernel->getParameter(param.address);
    };
    
    // A function to provide string representations of parameter values.
    tree.implementorStringFromValueCallback = ^(AUParameter *param, const AUValue *__nullable valuePtr) {
        AUValue value = valuePtr == nil ? param.value : *valuePtr;
        const auto& spec = User_params::param_spec(static_cast<uint32_t>(param.address));
        const auto str_value = params::to_text(params::host_to_plain(value, spec.semantics), spec.semantics);
        return [NSString stringWithUTF8String:str_value.c_str()];
    };
    
    tree.implementorValueFromStringCallback = ^(AUParameter *param, NSString *string) {
        const auto addr = static_cast<uint32_t>(param.address);
        const auto& spec = User_params::param_spec(addr);
        const auto str = std::string{[string UTF8String]};
        
        if (const auto plain = params::from_text(str, spec.semantics)) {
            const auto host = params::plain_to_host(*plain, spec.semantics);
            return static_cast<float>(host);
        }
        return 0.f;
    };
}

#pragma mark - AUAudioUnit Overrides

- (AUAudioFrameCount)maximumFramesToRender {
    return _kernel.maximumFramesToRender();
}

- (void)setMaximumFramesToRender:(AUAudioFrameCount)maximumFramesToRender {
    _kernel.setMaximumFramesToRender(maximumFramesToRender);
}

// If an audio unit has input, an audio unit's audio input connection points.
// Subclassers must override this property getter and should return the same object every time.
// See sample code.
- (AUAudioUnitBusArray *)inputBusses {
    return _inputBusArray;
}

// An audio unit's audio output connection points.
// Subclassers must override this property getter and should return the same object every time.
// See sample code.
- (AUAudioUnitBusArray *)outputBusses {
    return _outputBusArray;
}

- (void)setShouldBypassEffect:(BOOL)shouldBypassEffect {
    _kernel.setBypass(shouldBypassEffect);
}

- (BOOL)shouldBypassEffect {
    return _kernel.isBypassed();
}

- (void)setRenderingOffline:(BOOL)renderingOffline {
    [super setRenderingOffline:renderingOffline];
    _kernel.setOffline(renderingOffline);
}

- (NSArray<NSNumber *> *)channelCapabilities {
    using namespace tiny;
    const auto in = [](int n) { return Plug_info::Wants::audio_in ? n : 0; }; // No main input bus, as AUv2 reports it.
    return Plug_info::can_process_mono ? @[@(in(2)), @2, @(in(1)), @1] : @[@(in(2)), @2];
}

- (NSTimeInterval)latency {
    // The host is reading, so it has adopted the value — this is the accept half of the
    // handshake, and the kernel may swap on its next render. `_latency` was already set to
    // the peeked value when the pump posted the KVO change below.
    _kernel.accept_latency();
    return _latency;
}

- (NSArray<NSNumber *> *)parametersForOverviewWithCount:(NSInteger)count {
    auto* out = [NSMutableArray<NSNumber *> array];
    for (const auto address : tiny::surface::overview(tiny::User_surface::spec(), static_cast<std::size_t>(std::max<NSInteger>(count, 0)))) {
        [out addObject:@(address)];
    }
    return out;
}

- (NSTimeInterval)tailTime {
    return _kernel.tail_secs();
}

- (NSIndexSet *)supportedViewConfigurations:(NSArray<AUAudioUnitViewConfiguration *> *)availableViewConfigurations {
    // https://forum.juce.com/t/auv3-resizing-issue-on-macos-not-ios/43811/10
    if (availableViewConfigurations.count == 0) {
        return [NSIndexSet indexSet]; // Return empty index set for empty array
    }

    // New Logic versions appear to offer a wildcard 0x0 configuration along with 1024x768 and 1366x1024.
    for (NSUInteger i = 0; i < availableViewConfigurations.count; ++i) {
        AUAudioUnitViewConfiguration* config = availableViewConfigurations[i];
        if (config.width <= 0. && config.height <= 0.) {
            return [NSIndexSet indexSetWithIndex:i];
        }
    }

    // Otherwise, accept all.
    return [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, availableViewConfigurations.count)];
}

// Allocate resources required to render.
// Subclassers should call the superclass implementation.
- (BOOL)allocateRenderResourcesAndReturnError:(NSError **)outError {
    const auto inputChannelCount = tiny::Plug_info::Wants::audio_in ? [self.inputBusses objectAtIndexedSubscript:0].format.channelCount : 0;
    const auto outputChannelCount = [self.outputBusses objectAtIndexedSubscript:0].format.channelCount;
    
    if (tiny::Plug_info::Wants::audio_in && outputChannelCount != inputChannelCount) {
        if (outError) {
            *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:kAudioUnitErr_FailedInitialization userInfo:nil];
        }
        // Notify superclass that initialization was not successful
        self.renderResourcesAllocated = NO;
        
        return NO;
    }
    if (tiny::Plug_info::Wants::audio_in) _inputBus.allocateRenderResources(self.maximumFramesToRender);
    else _ownedOutput.allocateRenderResources(self.maximumFramesToRender); // Nothing to render in place into.
#if TINY_HAS_NOTES_OUT
    _kernel.setMidiOutput(self.MIDIOutputEventBlock);
#endif
#if TINY_WANTS_SIDECHAIN
    _sidechainBus.allocateRenderResources(self.maximumFramesToRender);
#endif
    _kernel.setMusicalContextBlock(self.musicalContextBlock);
    _kernel.setTransportStateBlock(self.transportStateBlock);
    _kernel.initialize(inputChannelCount, outputChannelCount, _outputBus.format.sampleRate);
#if TINY_HAS_WORKER
    _worker_runner->start(_outputBus.format.sampleRate); // Idempotent: the first allocation's rate sticks.
#endif
    _processHelper = std::make_unique<AUProcessHelper>(_kernel, inputChannelCount, outputChannelCount);

    // Latency notifications can't be posted from the render thread, and can't be posted
    // from the view either — the editor may never be opened. The render thread posts; the
    // relay delivers on main. Scoped to the render-resource window, which is the only time
    // anything can post: `propose_latency` is only read in the render path.
    __weak Auv3_AUAudioUnit* weak_self = self;
    _kernel.start_relay(tiny::Relay::Spec{
        .execute = [weak_self]() {
            Auv3_AUAudioUnit* strong_self = weak_self;
            if (strong_self == nil) return;
            [strong_self updateReportedLatency];
        },
        .interval = 0.1, // Seconds.
    });

    // `configure` may have moved our latency. We are already on the main thread here, so
    // notify directly rather than waiting for the relay's first tick.
    [self updateReportedLatency];

    // Since we're immediate in the gui we might be able to get rid of these observer tokens.
    __block DSPKernel *kernel = &_kernel;
    for (AUParameter *param in _parameterTree.allParameters) {
        AUParameterObserverToken token = [param tokenByAddingParameterObserver:^(AUParameterAddress address, AUValue value) {
            kernel->onHostUpdated(address, value);
        }];
        _observerTokens[param.address] = token;
    }

    return [super allocateRenderResourcesAndReturnError:outError];
}

// The host is about to feed us discontinuous audio (seek, loop jump, un-mute).
- (void)reset {
    _kernel.clear();
    [super reset];
}

// Deallocate resources allocated in allocateRenderResourcesAndReturnError:
// Subclassers should call the superclass implementation.
- (void)deallocateRenderResources {
    // Stop first: no delivery may observe a kernel that is being torn down. `deInitialize`
    // discards the outstanding proposal anyway, so nothing is lost by going quiet here.
    _kernel.stop_relay();

    // Deallocate your resources.
    _kernel.deInitialize();

    for (AUParameter *param in self.parameterTree.allParameters) {
        auto it = _observerTokens.find(param.address);
        if (it != _observerTokens.end()) {
            AUParameterObserverToken token = it->second;
            [param removeParameterObserver:token];
        }
    }
    //[_observerTokens removeAllObjects];
    
    [super deallocateRenderResources];
}

#pragma mark - AUAudioUnit (AUAudioUnitImplementation)

// Block which subclassers must provide to implement rendering.
- (AUInternalRenderBlock)internalRenderBlock {
    /*
     Capture in locals to avoid ObjC member lookups. If "self" is captured in
     render, we're doing it wrong.
     */
    // Specify captured objects are mutable.
    __block DSPKernel *kernel = &_kernel;
    __block std::unique_ptr<AUProcessHelper> &processHelper = _processHelper;
    __block BufferedInputBus *input = &_inputBus;
    __block BufferedOutputBus *owned = &_ownedOutput;
    
#if TINY_WANTS_SIDECHAIN
    __block BufferedInputBus *sidechain = &_sidechainBus;
#endif
    
    return ^AUAudioUnitStatus(AudioUnitRenderActionFlags                 *actionFlags,
                              const AudioTimeStamp                       *timestamp,
                              AVAudioFrameCount                           frameCount,
                              NSInteger                                   outputBusNumber,
                              AudioBufferList                            *outputData,
                              const AURenderEvent                        *realtimeEventListHead,
                              AURenderPullInputBlock __unsafe_unretained pullInputBlock) {
        
        AudioUnitRenderActionFlags pullFlags = 0;
        
        if (frameCount > kernel->maximumFramesToRender()) {
            return kAudioUnitErr_TooManyFramesToProcess;
        }
        
        // Input, when there is one.
        AudioBufferList *inAudioBufferList = nil;
        if (tiny::Plug_info::Wants::audio_in) {
            AUAudioUnitStatus err = input->pullInput(&pullFlags, timestamp, frameCount, 0, pullInputBlock);
            
            if (err != 0) { return err; }
            inAudioBufferList = input->mutableAudioBufferList;
        }
        AudioBufferList *sidechainAudioBufferList = nil;
        
#if TINY_WANTS_SIDECHAIN
        {
            const auto sidechainBus = tiny::Plug_info::Wants::audio_in ? 1 : 0;
            AudioUnitRenderActionFlags sidechainFlags = 0;
            AUAudioUnitStatus err = sidechain->pullInput(&sidechainFlags, timestamp, frameCount, sidechainBus, pullInputBlock);

            if (err == 0) { sidechainAudioBufferList = sidechain->mutableAudioBufferList; }
        }
#endif
        
        /*
         Important:
         If the caller passed non-null output pointers (outputData->mBuffers[x].mData), use those.
         
         If the caller passed null output buffer pointers, process in memory owned by the Audio Unit
         and modify the (outputData->mBuffers[x].mData) pointers to point to this owned memory.
         The Audio Unit is responsible for preserving the validity of this memory until the next call to render,
         or deallocateRenderResources is called.
         
         If your algorithm cannot process in-place, you will need to preallocate an output buffer
         and use it here.
         
         See the description of the canProcessInPlace property.
         */
        
        // If passed null output buffer pointers, process in-place in the input buffer.
        AudioBufferList *outAudioBufferList = outputData;
        if (outAudioBufferList->mBuffers[0].mData == nullptr) {
            if (inAudioBufferList) {
                for (UInt32 i = 0; i < outAudioBufferList->mNumberBuffers; ++i) {
                    outAudioBufferList->mBuffers[i].mData = inAudioBufferList->mBuffers[i].mData;
                }
            }
            else {
                owned->prepareOutputBufferList(outAudioBufferList, frameCount, true);
            }
        }
        
        processHelper->processWithEvents(inAudioBufferList,
                                         sidechainAudioBufferList,
                                         outAudioBufferList,
                                         timestamp,
                                         frameCount,
                                         realtimeEventListHead);
        if (tiny::Plug_info::Wants::audio_out) *actionFlags &= ~kAudioUnitRenderAction_OutputIsSilence; // We wrote audio.
        return noErr;
    };
}

// MARK: - State helpers

- (void)addParamValues:(const tiny::Maybe_values<double>&)maybe_values toDictionary:(NSMutableDictionary<NSString *, id> *)state {
    using namespace tiny;
    using namespace params;
    
    const auto num_params = static_cast<int32_t>(maybe_values.size());
    auto numParamsEntry = [NSNumber numberWithInt:num_params];
    [state setObject:numParamsEntry forKey:@(State_rules::Auv3::num_params)];
    
    // Serialize the parameter values to our optional key.
    if (num_params <= 0) return;
    
    auto data = [NSMutableData data];
    
    auto write_value = [&](const auto& value) {
        [data appendBytes:&value length: sizeof(value)];
    };
    
    
    for (auto i = 0; i < num_params; ++i) {
        const auto value = maybe_values[i];
        if (value.has_value()) {
            const auto& spec = User_params::param_spec(i);
            const auto host = params::knob_to_host(*value, spec.semantics);
            const auto to_write = static_cast<float>(host);
            write_value(to_write);
        }
        else {
            write_value(State_rules::no_value);
        }
    }
    [state setObject:data forKey:@(State_rules::Auv3::values_from_preset)];
}

- (void)addStateRecord:(std::span<const std::byte>)record toDictionary:(NSMutableDictionary<NSString *, id> *)state {
    if (record.empty()) return;
    [state setObject:[NSData dataWithBytes:record.data() length:record.size()] forKey:@(tiny::State_rules::Auv3::state_record)];
}

- (void)addEditorState:(const tiny::State_map&)edit_state toDictionary:(NSMutableDictionary<NSString *, id> *)state {
    using namespace tiny;
    
    // Number of edit items.
    const auto num_edit_items = static_cast<int32_t>(edit_state.size());
    NSNumber *numEditItems = [NSNumber numberWithInt:num_edit_items];
    [state setObject:numEditItems forKey:@(State_rules::Auv3::num_editor_items)];
    
    // Editor state map.
    if (num_edit_items > 0) {
        // Write key-value pairs to NSData
        NSMutableData *data = [NSMutableData data];
        
        // Helpers
        auto write_value = [&](const auto& value) {
            [data appendBytes:&value length:sizeof(value)];
        };
        
        auto write_container = [&](const auto& container) {
            const auto num = static_cast<uint32_t>(container.size());
            [data appendBytes:&num length:sizeof(num)];
            [data appendBytes:container.data() length:sizeof(container[0]) * num];
        };
        
        for (const auto& [key, value] : edit_state) {
            write_container(key);
            const auto tag = tiny::tag_for(value);
            write_value(tag);
            switch (tag) {
                case tiny::State_tag::Bool: {
                    if (const auto* v = std::get_if<bool>(&value)) {
                        write_value(*v);
                    }
                    break;
                }
                case tiny::State_tag::Int: {
                    if (const auto* v = std::get_if<int32_t>(&value)) {
                        write_value(*v);
                    }
                    break;
                }
                case tiny::State_tag::Double: {
                    if (const auto* v = std::get_if<double>(&value)) {
                        write_value(*v);
                    }
                    break;
                }
                case tiny::State_tag::String: {
                    if (const auto* v = std::get_if<std::string>(&value)) {
                        write_container(*v);
                    }
                    break;
                }
                default:
                    break;
            }
        }
        
        [state setObject:data forKey:@(State_rules::Auv3::editor_state_map)];
    }
}

// MARK: - Full State

-(NSDictionary<NSString *,id> *)fullState {
    // A load still waiting for main is the state; otherwise built here, on any thread.
    if (const auto pending = _pending.peek()) return (*pending)->full_state;
    return [self buildFullState];
}

// [any] What fullState holds: the base parameter archive plus ours.
- (NSDictionary<NSString *,id> *)buildFullState {
    using namespace tiny;
    
    // Grab the base implementation.
    NSMutableDictionary<NSString *,id> *state = [[super fullState] mutableCopy]; // auto would deduce as `id`
    
    // Store number of parameters (the parameter values are in the base implementation).
    auto numParamsEntry = [NSNumber numberWithInt:static_cast<int32_t>(User_params::num_params)];
    [state setObject:numParamsEntry forKey:@(State_rules::Auv3::num_params)];
    
    // The editor map holds only the framework's keys now, for older builds; the editor's record has its own key.
    [self addEditorState:legacy_editor_map(*_edit_store) toDictionary:state];
    const auto edit_record = encode_edit_record(_edit_store->save());
    [state setObject:[NSData dataWithBytes:edit_record.data() length:edit_record.size()] forKey:@(State_rules::Auv3::edit_record)];

#if TINY_HAS_STATE
    auto doc = models::Resolved::State{};
    _kernel.state().snapshot(doc);
    [self addStateRecord:state::encode_record(doc) toDictionary:state];
#endif

    return [state copy];
}

- (void)setFullState:(NSDictionary<NSString *,id> *)fullState {
    if (fullState == nil) return;

    // Off main, the parameters land at once, so a read straight after sees them; main applies the rest
    // when the relay delivers.
    if (![NSThread isMainThread]) {
        const auto waiting = _pending.peek();
        const auto before = waiting ? (*waiting)->before : [self snapshotKnobParams]; // Main hasn't recorded the waiting one.
        if (![self restoreParameters:fullState]) return;
        auto pending = std::make_shared<Auv3_pending_state>();
        pending->full_state = [fullState copy];
        pending->before = before;
        pending->after = [self snapshotKnobParams];
        _pending.post(std::move(pending));
        _apply_relay->post();
        return;
    }

    const auto superseded = _pending.take(); // Its step never recorded: undo goes back to before it.
    const auto before = superseded ? (*superseded)->before : [self snapshotKnobParams];
    if (![self restoreParameters:fullState]) return;
    [self applySession:fullState before:before after:[self snapshotKnobParams]];
}

// [any] Every parameter in knob space (mirrors makeReceiver's get_param).
- (Auv3_knobs)snapshotKnobParams {
    using namespace tiny;
    auto out = Auv3_knobs{};
    for (auto i = size_t{}; i < out.size(); ++i) {
        const auto& spec = User_params::param_spec(static_cast<uint32_t>(i));
        out[i] = params::host_to_knob(_kernel.getParameter(static_cast<uint32_t>(i)), spec.semantics);
    }
    return out;
}

// [any] A load's parameters, into the tree (and so the kernel). NO if the archive was refused.
- (BOOL)restoreParameters:(NSDictionary<NSString *,id> *)fullState {
    using namespace tiny;

    const auto num_params = static_cast<int32_t>(User_params::num_params);

    // AudioToolbox throws (NSInternalInconsistencyException) on a damaged parameter archive, and an
    // uncaught exception takes the host down with us. Refuse the whole load instead.
    @try {
        [super setFullState:fullState];
    }
    @catch (NSException*) {
        return NO;
    }

    // Clamped: the count comes from the host's plist and indexes param_spec below.
    const auto num_stored_params = [&]() {
        id numParamsEntry = [fullState objectForKey:@(State_rules::Auv3::num_params)];
        if ([numParamsEntry isKindOfClass:[NSNumber class]]) {
            return std::clamp([numParamsEntry intValue], int32_t{0}, num_params);
        }
        return int32_t{0};
    }();
    
    // Is this a preset or regular state?
    id values_from_preset = [fullState objectForKey:@(State_rules::Auv3::values_from_preset)];
    if (values_from_preset != nil && [values_from_preset isKindOfClass:[NSData class]]) {
        auto data = (NSData*)values_from_preset;
        
        //
        const auto* bytes = static_cast<const uint8_t*>([data bytes]);
        const auto size = static_cast<size_t>([data length]);
        size_t offset = 0;

        auto read_value = [&](auto& value) {
            if (offset + sizeof(value) <= size) {
                std::memcpy(&value, bytes + offset, sizeof(value));
                offset += sizeof(value);
                return true;
            }
            return false;
        };
        
        for (auto i = 0; i < num_stored_params; ++i) {
            const auto& param = User_params::param_spec(static_cast<uint32_t>(i));
            auto host = float{};
            if (!read_value(host)) break; // Truncated chunk; keep what we applied.
            if (!State_rules::is_persistent(param) || host == State_rules::no_value) continue;
            [[_parameterTree parameterWithAddress:i] setValue:host];
        }
    }
    
    // The base implementation already set parameters contained in state.
    // We just have to set the rest to their defaults.
    if (num_params > num_stored_params) {
        for (auto i = num_stored_params; i < num_params; ++i) {
            const auto& param = User_params::param_spec(static_cast<uint32_t>(i));
            const auto def_val = params::default_value(param, params::Space::Host);
            [[_parameterTree parameterWithAddress:i] setValue:def_val];
        }
    }
    
    // Set interface parameters to their default values.
    for (auto i = decltype(num_params){}; i < num_params; ++i) {
        const auto& param = User_params::param_spec(static_cast<uint32_t>(i));
        if (param.policy == params::Policy::Interface) {
            const auto def_val = params::default_value(param, params::Space::Host);
            [[_parameterTree parameterWithAddress:i] setValue:def_val];
        }
    }

    return YES;
}

// [main] The rest of a load: one undo step, the document and the editor's half.
- (void)applySession:(NSDictionary<NSString *,id> *)fullState before:(const Auv3_knobs&)before after:(const Auv3_knobs&)host_after {
    using namespace tiny;

    // Record the host load as one coalesced undo step (works editor open or closed).
    auto host_changes = std::vector<edit::Action::Set>{};
    _undo_history.push_host_load(before, host_after, host_changes);

#if TINY_HAS_STATE
    // The document, into the same undo step. A state without one loads the default.
    {
        auto record = std::span<const std::byte>{};
        id state_data = [fullState objectForKey:@(State_rules::Auv3::state_record)];
        if ([state_data isKindOfClass:[NSData class]]) {
            record = {static_cast<const std::byte*>([state_data bytes]), static_cast<size_t>([state_data length])};
        }
        const auto doc = state::decode_record_or_default<models::Resolved::State>(record);
        _kernel.state().on_session_load(doc);
        _state_link.load(doc);
    }
#endif

    auto legacy_editor = tiny::State_map{};
    id numEditItems = [fullState objectForKey:@(State_rules::Auv3::num_editor_items)];
    if ([numEditItems isKindOfClass:[NSNumber class]]) {
        const auto num_edit_items = [numEditItems intValue];

        if (num_edit_items > 0) {
            id data = [fullState objectForKey:@(State_rules::Auv3::editor_state_map)];

            if ([data isKindOfClass:[NSData class]]) {
                //
                const auto* bytes = (const uint8_t*)[data bytes];
                const auto size = static_cast<size_t>([data length]);
                size_t offset = 0;

                auto read_value = [&](auto& value) {
                    if (offset + sizeof(value) > size) return false;
                    std::memcpy(&value, bytes + offset, sizeof(value));
                    offset += sizeof(value);
                    return true;
                };
                auto read_container = [&](auto& container) {
                    using Element = typename std::decay<decltype(container)>::type::value_type;
                    auto num = uint32_t{};
                    if (!read_value(num)) return false;
                    const auto container_size = sizeof(Element) * num;
                    if (offset + container_size > size) return false;
                    container.resize(num);
                    std::memcpy(container.data(), bytes + offset, container_size);
                    offset += container_size;
                    return true;
                };

                // Reject the whole map on any bad read: a partial parse misaligns the
                // stream and would apply junk as if the load had succeeded.
                auto edit_state = tiny::State_map{};
                auto ok = true;
                for (auto i = 0; i < num_edit_items && ok; ++i) {
                    auto key = std::string{};
                    if (!read_container(key)) { ok = false; break; }

                    auto tag = tiny::State_tag{};
                    if (!read_value(tag)) { ok = false; break; }

                    auto value = tiny::State_item{};
                    switch (tag) {
                        case tiny::State_tag::Bool: {
                            auto v = bool{};
                            ok = read_value(v);
                            value = v;
                            break;
                        }
                        case tiny::State_tag::Int: {
                            auto v = int32_t{};
                            ok = read_value(v);
                            value = v;
                            break;
                        }
                        case tiny::State_tag::Double: {
                            auto v = double{};
                            ok = read_value(v);
                            value = v;
                            break;
                        }
                        case tiny::State_tag::String: {
                            auto v = std::string{};
                            ok = read_container(v);
                            value = std::move(v);
                            break;
                        }
                        default:
                            ok = false;
                            break;
                    }
                    if (!ok) break;
                    edit_state.emplace(std::move(key), std::move(value));
                }

                if (ok) legacy_editor = std::move(edit_state);
            }
        }
    }

    // The editor's half, into the same step: a newer state's record, or an older one's map. A preset's
    // dictionary carries its name as a framework key in that map (presetDictFor).
    auto edit_record = std::optional<Edit_record>{};
    id edit_data = [fullState objectForKey:@(State_rules::Auv3::edit_record)];
    if ([edit_data isKindOfClass:[NSData class]]) {
        edit_record = decode_edit_record({static_cast<const std::byte*>([edit_data bytes]), static_cast<size_t>([edit_data length])});
    }
    load_editor_state(*_edit_store, std::move(legacy_editor), edit_record, host_after);
}

// MARK: - Presets

- (NSArray<AUAudioUnitPreset *> *)factoryPresets {
    return _factory_presets;
}

- (AUAudioUnitPreset *)currentPreset {
    return self.preset;
}

// A preset file as a fullState: its values, document and editor map, with its name and id as the
// framework's keys in that map so the load reports itself as a preset's.
- (NSDictionary<NSString *,id> *)presetDictFor:(const std::filesystem::path&)path {
    using namespace tiny;
    
    auto file = std::ifstream{path};
    
    if (file.is_open()) {
        try {
            using Json = nlohmann::ordered_json;
            auto json = Json{};
            file >> json;
            
            const auto param_values = _state_adapter->param_values(json);
            auto editor_state = _state_adapter->editor_state(json);
            const auto info = _state_adapter->preset_info(json);
            framework_keys::write(editor_state, Framework_keys{
                .preset_name = info.name.empty() ? path.stem().string() : info.name,
                .preset_id = info.id,
            });
            
            auto dict = [[NSMutableDictionary alloc] init];
            
            // Add minimal keys:
            [dict setObject:[NSNumber numberWithInt:0] forKey:@(kAUPresetVersionKey)]; //
            [dict setObject:[NSNumber numberWithInt:Plug_info::Auv2::type] forKey:@(kAUPresetTypeKey)];
            [dict setObject:[NSNumber numberWithInt:Plug_info::Auv2::subtype] forKey:@(kAUPresetSubtypeKey)];
            [dict setObject:[NSNumber numberWithInt:Plug_info::manufacturer_code] forKey:@(kAUPresetManufacturerKey)];
            //[dict setObject:[NSData data] forKey:@(kAUPresetDataKey)]; // We're writing the parameter values ourself in the preset.
            
            [self addParamValues:param_values toDictionary:dict];
            [self addEditorState:editor_state toDictionary:dict];
            [self addStateRecord:_state_adapter->state_record(json) toDictionary:dict];
            
            return dict;
        }
        catch (...) {
            //
        }
    }
    
    return nil;
}

- (void)setCurrentPreset:(AUAudioUnitPreset *)currentPreset {
    using namespace tiny;
    
    if (currentPreset == nil) {
        self.preset = nil;
        return;
    }
    
    if (currentPreset.number >= 0) {
        // Factory preset. The files are bundled into the AUv3 appex, so resolve against
        // its identifier — `format_readable` looks the bundle up by id.
        const auto bundle_id = std::string{Plug_info::base_identifier} + ".auv3";
        const auto bundle_resources = platform::Paths::format_readable(bundle_id);
        const auto filename = std::string{[currentPreset.name UTF8String]} + "." + Plug_info::Presets::extension;
        
        const auto path = bundle_resources / filename;
        
        if (!std::filesystem::exists(path) || !std::filesystem::is_regular_file(path)) return;
        
        // Load
        auto dict = [self presetDictFor:path];
        [self setFullState:dict];
        
        self.preset = currentPreset;
    }
    else {
        // User preset.
        auto dict = [self presetStateFor:currentPreset error:nil];
        [self setFullState:dict];
        self.preset = currentPreset;
    }
}

- (BOOL)supportsUserPresets {
    return true;
}

- (NSArray<AUAudioUnitPreset *> *)userPresets {
    using namespace tiny;
    
    const auto presets_writable = presets_path();
    if (!std::filesystem::exists(presets_writable) || !std::filesystem::is_directory(presets_writable)) {
        return @[];
    }
    
    const auto target_ext = std::string{"."} + std::string{Plug_info::Presets::extension};
    
    auto preset_names = std::vector<std::string>{};
    for (const auto& entry : std::filesystem::directory_iterator(presets_writable)) {
        if (entry.is_regular_file() && entry.path().extension() == target_ext) {
            preset_names.push_back(entry.path().stem().string());
        }
    }
    
    std::ranges::sort(preset_names);
    
    auto au_presets = [NSMutableArray array];
    auto number = -1;
    for (auto& name : preset_names) {
        auto au_preset = [[AUAudioUnitPreset alloc] init];
        au_preset.name = [NSString stringWithUTF8String:name.c_str()];
        au_preset.number = number;
        [au_presets addObject:au_preset];
        number -= 1;
    }
    
    return [au_presets copy];
}

- (BOOL)saveUserPreset:(AUAudioUnitPreset *)userPreset error:(NSError *__autoreleasing  _Nullable *)outError {
    using namespace tiny;
    
    const auto presets_writable = presets_path();
    const auto filename = std::string{[userPreset.name UTF8String]} + "." + Plug_info::Presets::extension;
    const auto path = presets_writable / filename;
    
    auto ec = std::error_code{};

    if (!std::filesystem::exists(presets_writable)) {
        std::filesystem::create_directories(presets_writable, ec);
        if (ec) {
            if (outError) {
                *outError = [NSError errorWithDomain:NSCocoaErrorDomain
                                                code:NSFileWriteNoPermissionError
                                            userInfo:@{NSLocalizedDescriptionKey: @"Could not create presets directory."}];
            }
            return NO;
        }
    }
    
    const auto name = std::string{[userPreset.name UTF8String]};
    const auto preset_json = _state_adapter->preset_state(Preset_info{.name = name});
    
    // 4. Write to file
    auto file = std::ofstream{path};
    if (file.is_open()) {
        file << preset_json.dump(4);
        file.close();
        return YES;
    } else {
        if (outError) {
            *outError = [NSError errorWithDomain:NSCocoaErrorDomain
                                            code:NSFileWriteUnknownError
                                        userInfo:@{NSLocalizedDescriptionKey: @"Failed to open file for writing."}];
        }
        return NO;
    }
    
    return true;
}

- (BOOL)deleteUserPreset:(AUAudioUnitPreset *)userPreset error:(NSError *__autoreleasing  _Nullable *)outError {
    using namespace tiny;

    const auto presets_writable = presets_path();
    const auto filename = std::string{[userPreset.name UTF8String]} + "." + Plug_info::Presets::extension;
    const auto path = presets_writable / filename;

    auto ec = std::error_code{};
    
    // 2. Check if it exists first
    if (!std::filesystem::exists(path, ec)) {
        if (outError) {
            *outError = [NSError errorWithDomain:NSCocoaErrorDomain
                                            code:NSFileNoSuchFileError
                                        userInfo:@{NSLocalizedDescriptionKey: @"Preset file not found."}];
        }
        return NO;
    }

    // 3. Attempt to delete
    if (std::filesystem::remove(path, ec)) {
        return YES;
    } else {
        // 4. Handle failure (e.g., permissions or file locked)
        if (outError) {
            *outError = [NSError errorWithDomain:NSCocoaErrorDomain
                                            code:NSFileWriteNoPermissionError
                                        userInfo:@{NSLocalizedDescriptionKey: @(ec.message().c_str())}];
        }
        return NO;
    }
}

- (NSDictionary<NSString *,id> *)presetStateFor:(AUAudioUnitPreset *)userPreset error:(NSError *__autoreleasing  _Nullable *)outError {
    using namespace tiny;
    
    // Obtain the presets path.
    const auto presets_writable = presets_path();
    const auto filename = std::string{[userPreset.name UTF8String]} + "." + Plug_info::Presets::extension;
    const auto path = presets_writable / filename;
    
    if (std::filesystem::exists(path) && std::filesystem::is_regular_file(path)) {
        return [self presetDictFor:path];
    }
    
    return nil;
}

@end
