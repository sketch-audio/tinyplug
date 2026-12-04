// A fake AUv3 host. Loads the extension's code from a test bundle, registers the audio unit class in
// this process (registerSubclass), and creates units the way the system does, through the extension's
// view controller (its AUAudioUnitFactory). Then drives the AUAudioUnit API from the main thread and
// a render thread, so the sanitizers can see the wrapper:
//
//     auv3_host <path/to/Plugin.auv3test> <path/to/Plugin.component> [--seed N] [--seconds S] [--fixtures DIR [--write-fixtures]]
//
// The component description comes from the AUv2 bundle's Info.plist: AUv3 derives the same one.

#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudioKit/CoreAudioKit.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>

#include <audio_bench/audio_bench.hpp>

#include "gui.hpp"
#include "support.hpp"

// Counts latency changes the unit announces through KVO, as hosts observe them.
@interface Latency_observer : NSObject
@property (atomic) int notes;
@end
@implementation Latency_observer
- (void)observeValueForKeyPath:(NSString*)keyPath ofObject:(id)object change:(NSDictionary*)change context:(void*)context
{
    self.notes = self.notes + 1;
}
@end

namespace {

using namespace std::chrono_literals;
using audio_bench::Tests;
using audio_bench::expect_true;
using tiny::hosts::Random;

auto g_options = tiny::hosts::Options{};
auto g_desc = AudioComponentDescription{};

auto four_cc(CFStringRef s) -> OSType
{
    char chars[5]{};
    CFStringGetCString(s, chars, sizeof(chars), kCFStringEncodingMacRoman);
    return static_cast<OSType>((chars[0] << 24) | (chars[1] << 16) | (chars[2] << 8) | chars[3]);
}

auto description_from(const std::string& component) -> AudioComponentDescription
{
    auto* url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(component.c_str()), static_cast<CFIndex>(component.size()), true);
    auto* bundle = CFBundleCreate(nullptr, url);
    CFRelease(url);
    if (!bundle) throw std::runtime_error("can't open the AUv2 bundle");
    auto* list = static_cast<CFArrayRef>(CFBundleGetValueForInfoDictionaryKey(bundle, CFSTR("AudioComponents")));
    if (!list || CFArrayGetCount(list) < 1) throw std::runtime_error("no AudioComponents in the AUv2 Info.plist");
    auto* info = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, 0));
    const auto desc = AudioComponentDescription{
        four_cc(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("type")))),
        four_cc(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("subtype")))),
        four_cc(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("manufacturer")))),
        0, 0};
    CFRelease(bundle);
    return desc;
}

auto has_audio_input() -> bool { return g_desc.componentType == kAudioUnitType_Effect || g_desc.componentType == kAudioUnitType_MusicEffect; }

// MARK: - bundle

struct Bundle {
    Class vc_class{};

    explicit Bundle(const std::string& path)
    {
        const auto slash = path.find_last_of('/');
        const auto name = path.substr(slash + 1, path.find_last_of('.') - slash - 1);
        if (!dlopen((path + "/Contents/MacOS/" + name).c_str(), RTLD_NOW | RTLD_LOCAL)) throw std::runtime_error(std::format("dlopen failed: {}", dlerror()));
        vc_class = NSClassFromString(@"Auv3_AUViewController");
        Class au_class = NSClassFromString(@"Auv3_AUAudioUnit");
        if (!vc_class || !au_class) throw std::runtime_error("AUv3 classes missing");
        [AUAudioUnit registerSubclass:au_class asComponentDescription:g_desc name:@"tinyplug test" version:1];
    }
};

// MARK: - instance

class Instance {
public:

    explicit Instance(const Bundle& bundle)
    {
        vc = [[bundle.vc_class alloc] init];
        NSError* error = nil;
        au = [(id<AUAudioUnitFactory>)vc createAudioUnitWithComponentDescription:g_desc error:&error];
        if (!au) throw std::runtime_error("createAudioUnitWithComponentDescription failed");
        observer = [Latency_observer new];
        [au addObserver:observer forKeyPath:@"latency" options:0 context:nullptr];
        for (AUParameter* p in au.parameterTree.allParameters) params.push_back(p);

        auto* self_beat = &beat;
        auto* self_playing = &playing;
        au.musicalContextBlock = ^BOOL(double* tempo, double* num, NSInteger* denom, double* beat_pos, NSInteger* offset, double* downbeat) {
            if (tempo) *tempo = 120;
            if (num) *num = 4;
            if (denom) *denom = 4;
            if (beat_pos) *beat_pos = *self_beat;
            if (offset) *offset = 0;
            if (downbeat) *downbeat = std::floor(*self_beat / 4) * 4;
            return YES;
        };
        au.transportStateBlock = ^BOOL(AUHostTransportStateFlags* flags, double* sample, double* start, double* end) {
            if (flags) *flags = *self_playing ? AUHostTransportStateMoving : AUHostTransportStateChanged;
            if (sample) *sample = *self_beat * 24000;
            if (start) *start = 0;
            if (end) *end = 0;
            return YES;
        };
    }

    ~Instance()
    {
        [au removeObserver:observer forKeyPath:@"latency"];
    }

    Instance(const Instance&) = delete;
    auto operator=(const Instance&) -> Instance& = delete;

    auto allocate(double rate, AUAudioFrameCount max_frames, bool offline) -> bool
    {
        auto* format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:rate channels:2];
        NSError* error = nil;
        [au.outputBusses[0] setFormat:format error:&error];
        if (has_audio_input() && au.inputBusses.count > 0) [au.inputBusses[0] setFormat:format error:&error];
        au.maximumFramesToRender = max_frames;
        au.renderingOffline = offline;
        this->max_frames = max_frames;
        this->rate = rate;
        return [au allocateRenderResourcesAndReturnError:&error];
    }

    auto deallocate() -> void { [au deallocateRenderResources]; }

    auto save() -> std::vector<uint8_t>
    {
        NSDictionary* state = au.fullState;
        expect_true(state != nil, "fullState is nil");
        NSData* data = [NSPropertyListSerialization dataWithPropertyList:state format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil];
        const auto* bytes = static_cast<const uint8_t*>(data.bytes);
        return {bytes, bytes + data.length};
    }

    static auto decode(const std::vector<uint8_t>& bytes) -> NSDictionary*
    {
        NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
        return [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:nil error:nil];
    }

    auto load(NSDictionary* state) -> void { au.fullState = state; }

    // What a host's main thread does between calls.
    auto service() -> void { tiny::hosts::pump_main(200us); }

    NSViewController* vc{};
    AUAudioUnit* au{};
    Latency_observer* observer{};
    std::vector<AUParameter*> params{};
    AUAudioFrameCount max_frames{512};
    double rate{48000};
    double beat{};
    bool playing{true};
};

// MARK: - render engine

class Engine {
public:

    struct Result {
        long blocks{}, errors{}, non_finite{}, allocations{};
    };

    Engine(Instance& instance, uint32_t seed) : _i{instance}, _random{seed}
    {
        _render = instance.au.renderBlock;
        _schedule = instance.au.scheduleParameterBlock;
        _midi = instance.au.scheduleMIDIEventBlock;
        for (auto& channel : _storage) channel.resize(instance.max_frames);
        _list = static_cast<AudioBufferList*>(std::calloc(1, offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)));
        _list->mNumberBuffers = 2;
        __block auto input_seed = uint32_t{1};
        _pull = ^AUAudioUnitStatus(AudioUnitRenderActionFlags*, const AudioTimeStamp*, AUAudioFrameCount frames, NSInteger, AudioBufferList* data) {
            for (auto b = UInt32{}; b < data->mNumberBuffers; ++b) {
                auto* samples = static_cast<float*>(data->mBuffers[b].mData);
                if (!samples) continue;
                for (auto f = AUAudioFrameCount{}; f < frames; ++f) {
                    input_seed = input_seed * 1664525u + 1013904223u;
                    samples[f] = static_cast<float>(input_seed >> 8) / static_cast<float>(1u << 24) - 0.5f;
                }
            }
            return noErr;
        };
        _held.reserve(8);
    }

    ~Engine() { stop(); std::free(_list); }
    Engine(const Engine&) = delete;
    auto operator=(const Engine&) -> Engine& = delete;

    auto start() -> void
    {
        _running = true;
        _thread = std::thread{[this] { while (_running.load(std::memory_order_relaxed)) run_block(); }};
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
    AURenderBlock _render{};
    AUScheduleParameterBlock _schedule{};
    AUScheduleMIDIEventBlock _midi{};
    AURenderPullInputBlock _pull{};
    std::array<std::vector<float>, 2> _storage{};
    AudioBufferList* _list{};
    Float64 _sample_time{};
    std::vector<uint8_t> _held{};

    auto run_block() -> void
    {
        const auto frames = static_cast<AUAudioFrameCount>(1 + _random.below(_i.max_frames));

        if (_schedule && !_i.params.empty() && _random.chance(0.5)) {
            for (auto n = _random.below(3) + 1; n > 0; --n) {
                AUParameter* p = _i.params[_random.below(static_cast<uint32_t>(_i.params.size()))];
                const auto value = static_cast<AUValue>(_random.real(p.minValue, p.maxValue));
                const auto ramp = _random.chance(0.3) ? static_cast<AUAudioFrameCount>(_random.below(frames)) : 0;
                _schedule(AUEventSampleTimeImmediate + _random.below(frames), ramp, p.address, value);
            }
        }
        if (_midi && _random.chance(0.3)) {
            uint8_t bytes[3]{};
            if (!_held.empty() && _random.chance(0.5)) {
                bytes[0] = 0x80; bytes[1] = _held.back(); _held.pop_back();
            }
            else if (_held.size() < 8) {
                bytes[0] = 0x90; bytes[1] = static_cast<uint8_t>(36 + _random.below(60)); bytes[2] = 100;
                _held.push_back(bytes[1]);
            }
            if (bytes[0]) _midi(AUEventSampleTimeImmediate + _random.below(frames), 0, 3, bytes);
        }
        if (_random.chance(0.02)) _i.playing = !_i.playing;
        if (_i.playing) _i.beat += frames * 2.0 / _i.rate;

        for (auto c = 0; c < 2; ++c) {
            _list->mBuffers[c] = AudioBuffer{1, frames * static_cast<UInt32>(sizeof(float)), _storage[static_cast<size_t>(c)].data()};
        }
        auto stamp = AudioTimeStamp{};
        stamp.mSampleTime = _sample_time;
        stamp.mFlags = kAudioTimeStampSampleTimeValid;
        _sample_time += frames;
        auto flags = AudioUnitRenderActionFlags{};

        const auto before = tiny::hosts::trapped_allocations();
        auto status = AUAudioUnitStatus{};
        {
            const auto scope = tiny::hosts::Trap_scope{};
            status = _render(&flags, &stamp, frames, 0, _list, has_audio_input() ? _pull : AURenderPullInputBlock{});
        }
        _result.allocations += tiny::hosts::trapped_allocations() - before;
        ++_result.blocks;
        if (status != noErr) ++_result.errors;
        for (auto c = UInt32{}; c < _list->mNumberBuffers; ++c) {
            const auto* samples = static_cast<const float*>(_list->mBuffers[c].mData);
            for (auto f = AUAudioFrameCount{}; samples && f < frames; ++f) if (!std::isfinite(samples[f])) { ++_result.non_finite; break; }
        }
    }
};

// MARK: - editor

// The view controller's view, in a window for as long as this lives (viewWillAppear ... viewDidDisappear).
class Editor_session {
public:
    Editor_session(Instance& instance, tiny::hosts::Window& window) : _window{window}
    {
        _view = (__bridge void*)instance.vc.view;
        [(__bridge NSView*)_view setFrameSize:NSMakeSize(640, 480)];
        _window.add(_view);
    }
    ~Editor_session() { _window.remove(_view); }
    Editor_session(const Editor_session&) = delete;
    auto operator=(const Editor_session&) -> Editor_session& = delete;

    auto use(Random& random) -> void
    {
        tiny::hosts::send_input(_view, random, 3);
        tiny::hosts::pump_main(8ms);
    }

private:
    tiny::hosts::Window& _window;
    void* _view{};
};

auto check_result(const Engine::Result& r, const char* when) -> void
{
    expect_true(r.errors == 0, std::format("{}: {} renders failed", when, r.errors));
    expect_true(r.non_finite == 0, std::format("{}: {} blocks wrote NaN or inf", when, r.non_finite));
    expect_true(r.allocations == 0, std::format("{}: {} allocations on the render thread in {} blocks", when, r.allocations, r.blocks));
}

// A fullState with some entries mangled: wrong types, truncated data, missing keys. Not "data": that is
// AudioToolbox's parameter archive, and its parser hangs (spins zero-filling past the end) on a damaged
// one, so no wrapper code is reached; see the report on a tinyplug-owned copy of the values.
auto corrupt(NSDictionary* state, Random& random) -> NSDictionary*
{
    NSMutableDictionary* dict = [state mutableCopy];
    for (id key in state) {
        if ([key isEqual:@"data"] || !random.chance(0.3)) continue;
        switch (random.below(4)) {
            case 0: [dict removeObjectForKey:key]; break;
            case 1: dict[key] = @(static_cast<int32_t>(random.below(1u << 30)) - (1 << 29)); break;
            case 2: dict[key] = @"garbage"; break;
            default:
                if ([state[key] isKindOfClass:[NSData class]]) {
                    NSData* data = state[key];
                    auto bytes = std::vector<uint8_t>(static_cast<const uint8_t*>(data.bytes), static_cast<const uint8_t*>(data.bytes) + data.length);
                    bytes.resize(random.below(static_cast<uint32_t>(bytes.size() + 1)));
                    for (auto& b : bytes) if (random.chance(0.05)) b = static_cast<uint8_t>(random.below(256));
                    dict[key] = [NSData dataWithBytes:bytes.data() length:bytes.size()];
                }
                break;
        }
    }
    return dict;
}

constexpr auto rates = std::array{44100., 48000., 88200., 96000.};
constexpr auto slice_sizes = std::array{64u, 128u, 512u, 1024u, 4096u};

// MARK: - bounces

// Reproducible bounces, against the AutomationDemo's Phase Out probe (a sine whose frequency follows
// Value, with a phase that never forgets). Values arrive as render events at the start of each block, so
// a restart has to land the first one rather than glide to it from a stale value. Rendered on the main
// thread, block by block, so the same take is the same sequence of calls.
class Bouncer {
public:

    static constexpr auto rate = 48000.;
    static constexpr auto length = int64_t{24000};

    explicit Bouncer(Instance& instance) : _i{instance}
    {
        for (AUParameter* p : instance.params) {
            if ([p.displayName isEqualToString:@"Value"]) _value = p;
            if ([p.displayName isEqualToString:@"Phase Out"]) _phase_out = p;
        }
        _list = static_cast<AudioBufferList*>(std::calloc(1, offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)));
        _list->mNumberBuffers = 2;
        _pull = ^AUAudioUnitStatus(AudioUnitRenderActionFlags*, const AudioTimeStamp*, AUAudioFrameCount frames, NSInteger, AudioBufferList* data) {
            for (auto b = UInt32{}; b < data->mNumberBuffers; ++b) if (data->mBuffers[b].mData) std::memset(data->mBuffers[b].mData, 0, frames * sizeof(float));
            return noErr;
        };
    }
    ~Bouncer() { std::free(_list); }
    Bouncer(const Bouncer&) = delete;
    auto operator=(const Bouncer&) -> Bouncer& = delete;

    auto probed() const -> bool { return _value && _phase_out; }

    static auto lane(int64_t position) -> AUValue
    {
        return static_cast<AUValue>(0.5 + 0.4 * std::sin(2. * 3.141592653589793 * static_cast<double>(std::max<int64_t>(position, 0)) / 12000.));
    }

    // The playhead parked at `parked`, realtime, Value left at `stale`.
    auto history(int64_t parked, AUValue stale) -> void
    {
        _i.au.renderingOffline = NO;
        _i.playing = false;
        for (auto b = 0; b < 6; ++b) {
            if (b == 0) {
                schedule(_phase_out, 1);
                schedule(_value, stale);
            }
            render(parked, 512, 0, nullptr);
        }
    }

    // An offline render from `start` after a host reset, the lane's value sent at the start of every block.
    auto bounce(int64_t start, AUAudioFrameCount frames, bool send_phase_out = false) -> std::vector<float>
    {
        _i.au.renderingOffline = YES;
        [_i.au reset];
        _i.playing = true;
        auto out = std::vector<float>{};
        for (auto position = start; position < start + length; position += frames) {
            if (send_phase_out && position == start) schedule(_phase_out, 1);
            schedule(_value, lane(position));
            render(position, frames, start, &out);
        }
        _i.au.renderingOffline = NO;
        return out;
    }

private:

    Instance& _i;
    AUParameter* _value{};
    AUParameter* _phase_out{};
    AudioBufferList* _list{};
    AURenderPullInputBlock _pull{};
    std::array<std::array<float, 4096>, 2> _storage{};
    Float64 _sample_time{};

    auto schedule(AUParameter* p, AUValue value) -> void
    {
        _i.au.scheduleParameterBlock(AUEventSampleTimeImmediate, 0, p.address, value);
    }

    auto render(int64_t position, AUAudioFrameCount frames, int64_t from, std::vector<float>* capture) -> void
    {
        _i.beat = static_cast<double>(position) / 24000.; // The transport block reports beat * 24000.
        for (auto c = 0; c < 2; ++c) _list->mBuffers[c] = AudioBuffer{1, frames * static_cast<UInt32>(sizeof(float)), _storage[static_cast<size_t>(c)].data()};
        auto stamp = AudioTimeStamp{};
        stamp.mSampleTime = _sample_time;
        stamp.mFlags = kAudioTimeStampSampleTimeValid;
        _sample_time += frames;
        auto flags = AudioUnitRenderActionFlags{};
        expect_true(_i.au.renderBlock(&flags, &stamp, frames, 0, _list, has_audio_input() ? _pull : AURenderPullInputBlock{}) == noErr, "render failed");
        if (!capture) return;
        for (auto f = AUAudioFrameCount{}; f < frames; ++f) {
            const auto at = position + static_cast<int64_t>(f);
            if (at >= from && at < from + length) capture->push_back(_storage[0][f]);
        }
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
    @autoreleasepool {
        auto instance = Instance{bundle};
        if (!Bouncer{instance}.probed()) return; // The probe is the AutomationDemo's.
    }

    Tests::add("bounce: after a reset: two takes after different histories are identical, and equal a fresh instance", [&bundle] {
        auto a = std::vector<float>{}, b = std::vector<float>{}, reference = std::vector<float>{};
        @autoreleasepool {
            auto instance = Instance{bundle};
            expect_true(instance.allocate(Bouncer::rate, 4096, false), "allocate failed");
            auto bouncer = Bouncer{instance};
            bouncer.history(123456, 0.1f);
            a = bouncer.bounce(48000, 384);
            bouncer.history(987654, 0.9f);
            b = bouncer.bounce(48000, 384);
            instance.deallocate();
        }
        @autoreleasepool {
            auto instance = Instance{bundle};
            expect_true(instance.allocate(Bouncer::rate, 4096, true), "allocate failed");
            auto bouncer = Bouncer{instance};
            reference = bouncer.bounce(48000, 384, true);
            instance.deallocate();
        }
        expect_true(a == b, std::format("takes differ: {}", first_difference(a, b)));
        expect_true(a == reference, std::format("a take differs from a fresh instance: {}", first_difference(a, reference)));
    });
}

// MARK: - scenarios

auto add_scenarios(const Bundle& bundle) -> void
{
    Tests::add("lifecycle: create and release, never allocated", [&bundle] {
        for (auto n = 0; n < 5; ++n) @autoreleasepool { auto instance = Instance{bundle}; tiny::hosts::pump_main(2ms); }
        tiny::hosts::pump_main(20ms);
    });

    Tests::add("lifecycle: allocate, render, deallocate across rates, slices and offline", [&bundle] {
        @autoreleasepool {
            auto instance = Instance{bundle};
            auto random = Random{g_options.seed};
            for (auto cycle = 0; cycle < 8; ++cycle) {
                expect_true(instance.allocate(rates[random.below(rates.size())], slice_sizes[random.below(slice_sizes.size())], random.chance(0.3)), "allocateRenderResources failed");
                auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(cycle)};
                engine.start();
                for (auto t = 0; t < 20; ++t) instance.service();
                check_result(engine.stop(), "rendering");
                instance.deallocate();
                instance.service();
            }
        }
        tiny::hosts::pump_main(20ms);
    });

    Tests::add("state: fullState save, restore, save is identical, idle and while rendering", [&bundle] {
        @autoreleasepool {
            auto instance = Instance{bundle};
            const auto first = instance.save();
            instance.load(Instance::decode(first));
            expect_true(instance.save() == first, "fullState changed across a restore");
            expect_true(instance.allocate(48000, 512, false), "allocateRenderResources failed");
            auto engine = Engine{instance, g_options.seed};
            engine.start();
            for (auto n = 0; n < 20; ++n) { instance.load(Instance::decode(first)); instance.service(); }
            check_result(engine.stop(), "rendering");
            instance.deallocate();
            instance.load(Instance::decode(first));
            expect_true(instance.save() == first, "fullState changed across restores while rendering");
        }
    });

    Tests::add("state: a fullState load off main is the state at once, and main applies it at its next tick", [&bundle] {
        @autoreleasepool {
            auto instance = Instance{bundle};
            auto random = Random{g_options.seed};
            // By content: a dictionary parsed from bytes need not serialize in the same key order.
            const auto same = [](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y) {
                return [Instance::decode(x) isEqualToDictionary:Instance::decode(y)];
            };
            const auto values = [&] {
                auto out = std::vector<AUValue>{};
                for (AUParameter* p : instance.params) out.push_back(p.value);
                return out;
            };
            const auto a = instance.save();
            const auto a_values = values();
            for (AUParameter* p : instance.params) p.value = static_cast<AUValue>(random.real(p.minValue, p.maxValue));
            const auto b = instance.save();
            expect_true(!same(a, b), "the two states should differ");

            // Load off main, then read the parameters on that thread straight away.
            auto read_back = std::vector<AUValue>{};
            std::thread{[&] { @autoreleasepool { instance.load(Instance::decode(a)); read_back = values(); } }}.join();
            expect_true(read_back == a_values, "parameters read straight after a load off main must be the loaded ones");
            auto from_other = std::vector<uint8_t>{};
            std::thread{[&] { @autoreleasepool { from_other = instance.save(); } }}.join();
            expect_true(same(from_other, a), "a save off main straight after a load off main must return what was loaded");

            tiny::hosts::pump_main(std::chrono::milliseconds{300}); // Main's tick applies it.
            std::thread{[&] { @autoreleasepool { from_other = instance.save(); } }}.join();
            expect_true(same(from_other, a), "the applied load must save as loaded, off main");
            expect_true(same(instance.save(), a), "the applied load must save as loaded, on main");
            expect_true(values() == a_values, "the applied load must keep the loaded parameters");
        }
    });

    Tests::add("state: corrupted fullState never crashes, and a good one restores", [&bundle] {
        @autoreleasepool {
            auto instance = Instance{bundle};
            auto random = Random{g_options.seed};
            const auto good_bytes = instance.save();
            NSDictionary* good = Instance::decode(good_bytes);
            for (auto n = 0; n < 200; ++n) @autoreleasepool { instance.load(corrupt(good, random)); }
            instance.load(good);
            expect_true(instance.save() == good_bytes, "a good fullState after bad ones must restore the state exactly");
        }
    });

    Tests::add("editor: open, use and close, idle and while rendering, with restores while open", [&bundle] {
        @autoreleasepool {
            auto window = tiny::hosts::Window{};
            auto instance = Instance{bundle};
            auto random = Random{g_options.seed};
            const auto state = instance.save();
            for (auto cycle = 0; cycle < 6; ++cycle) @autoreleasepool {
                const auto rendering = cycle % 2 == 1;
                if (rendering) expect_true(instance.allocate(48000, 512, false), "allocateRenderResources failed");
                auto engine = rendering ? std::make_unique<Engine>(instance, g_options.seed + static_cast<uint32_t>(cycle)) : nullptr;
                if (engine) engine->start();
                {
                    auto editor = Editor_session{instance, window};
                    for (auto k = 0; k < 12; ++k) {
                        editor.use(random);
                        if (k % 4 == 3) instance.load(Instance::decode(state)); // A host restore reaches an open editor.
                        instance.service();
                    }
                }
                if (engine) {
                    check_result(engine->stop(), "rendering");
                    instance.deallocate();
                }
                instance.service();
            }
        }
        tiny::hosts::pump_main(30ms);
    });

    Tests::add("editor: unit and view controller released with the view still in the window", [&bundle] {
        auto window = tiny::hosts::Window{};
        auto random = Random{g_options.seed};
        for (auto n = 0; n < 3; ++n) {
            NSView* view = nil;
            @autoreleasepool {
                auto instance = Instance{bundle};
                expect_true(instance.allocate(48000, 256, false), "allocateRenderResources failed");
                view = instance.vc.view;
                window.add((__bridge void*)view);
                for (auto k = 0; k < 4; ++k) { tiny::hosts::send_input((__bridge void*)view, random, 3); tiny::hosts::pump_main(8ms); }
            } // The unit and its view controller go; the window still holds the view.
            for (auto k = 0; k < 6; ++k) { tiny::hosts::send_input((__bridge void*)view, random, 2); tiny::hosts::pump_main(8ms); }
            window.remove((__bridge void*)view);
            view = nil;
            tiny::hosts::pump_main(20ms);
        }
    });

    Tests::add("chaos: rendering with automation while main sets parameters, restores and reconfigures", [&bundle] {
        @autoreleasepool {
            auto window = tiny::hosts::Window{};
            auto instance = Instance{bundle};
            auto random = Random{g_options.seed};
            auto editor = std::unique_ptr<Editor_session>{};
            auto states = std::vector<std::vector<uint8_t>>{instance.save()};
            expect_true(instance.allocate(48000, 512, false), "allocateRenderResources failed");
            auto engine = std::make_unique<Engine>(instance, g_options.seed);
            engine->start();
            auto blocks = long{};
            auto restores = 0, cycles = 0;

            // Out-of-process AUv3s get host calls over XPC, off the extension's main thread.
            auto off_main_running = std::atomic<bool>{true};
            auto off_main_saves = std::atomic<long>{}, off_main_loads = std::atomic<long>{};
            AUAudioUnit* au = instance.au;
            auto off_main = std::thread{[&, au] {
                auto r = Random{g_options.seed + 99};
                while (off_main_running.load()) {
                    @autoreleasepool {
                        NSDictionary* state = au.fullState;
                        if (state != nil) ++off_main_saves;
                        if (state != nil && r.chance(0.1)) { au.fullState = state; ++off_main_loads; }
                        if (r.chance(0.05)) (void)au.currentPreset;
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds{r.below(2000)});
                }
            }};
            auto latencies = std::vector<double>{};

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(g_options.chaos_seconds);
            while (std::chrono::steady_clock::now() < deadline) @autoreleasepool {
                switch (random.below(8)) {
                    case 0: states.push_back(instance.save()); break;
                    case 1: instance.load(Instance::decode(states[random.below(static_cast<uint32_t>(states.size()))])); ++restores; break;
                    case 2:
                        for (AUParameter* p : instance.params) {
                            if (random.chance(0.5)) p.value = static_cast<AUValue>(random.real(p.minValue, p.maxValue));
                            (void)p.value;
                        }
                        break;
                    case 3: {
                        const auto l = instance.au.latency;
                        if (std::find(latencies.begin(), latencies.end(), l) == latencies.end()) latencies.push_back(l);
                        (void)instance.au.tailTime;
                        break;
                    }
                    case 4: instance.au.shouldBypassEffect = random.chance(0.3); break;
                    case 5:
                        if (random.chance(0.1)) {
                            const auto r = engine->stop();
                            check_result(r, "rendering");
                            blocks += r.blocks;
                            [instance.au reset]; // Only while nothing renders.
                            instance.deallocate();
                            instance.service();
                            expect_true(instance.allocate(rates[random.below(rates.size())], slice_sizes[random.below(slice_sizes.size())], random.chance(0.2)), "reallocate failed");
                            engine = std::make_unique<Engine>(instance, g_options.seed + static_cast<uint32_t>(++cycles));
                            engine->start();
                        }
                        break;
                    case 6:
                        if (random.chance(0.15)) {
                            if (editor) editor.reset();
                            else editor = std::make_unique<Editor_session>(instance, window);
                        }
                        else if (editor) editor->use(random);
                        break;
                    default: instance.service(); break;
                }
            }
            off_main_running = false;
            off_main.join();
            expect_true(off_main_saves > 0, "no fullState saves off main");
            std::printf("  off main: %ld saves, %ld loads\n", off_main_saves.load(), off_main_loads.load());
            editor.reset();
            const auto last = engine->stop();
            check_result(last, "rendering");
            blocks += last.blocks;
            instance.deallocate();
            instance.service();
            std::printf("  chaos: %ld blocks, %d restores, %d reallocations, %d latency notifications, %zu distinct latencies\n",
                        blocks, restores, cycles, instance.observer.notes, latencies.size());
        }
        tiny::hosts::pump_main(50ms);
    });

    Tests::add("teardown: released straight after a burst of activity, with nothing drained", [&bundle] {
        for (auto n = 0; n < 10; ++n) @autoreleasepool {
            auto instance = Instance{bundle};
            const auto state = instance.save();
            expect_true(instance.allocate(48000, 256, false), "allocateRenderResources failed");
            auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(n)};
            engine.start();
            for (auto k = 0; k < 5; ++k) instance.load(Instance::decode(state));
            check_result(engine.stop(), "rendering");
        } // Released while still allocated, without servicing the run loop.
        tiny::hosts::pump_main(20ms);
    });
}

// MARK: - session fixtures

auto stepped(AUParameter* p) -> bool
{
    return p.unit == kAudioUnitParameterUnit_Boolean || p.unit == kAudioUnitParameterUnit_Indexed;
}

// Sessions saved by an older build must keep loading: parameters and the document record. (AUv3
// persists no editor size.) With --write-fixtures, this saves them instead.
auto add_fixture_scenarios(const Bundle& bundle) -> void
{
    const auto base = tiny::hosts::fixture_base(g_options, tiny::hosts::bundle_name(g_options.bundle), "auv3");
    if (base.empty()) return;

    if (g_options.write_fixtures) {
        Tests::add("fixtures: write a session", [&bundle, base] {
            @autoreleasepool {
                auto instance = Instance{bundle};
                for (auto k = size_t{}; k < instance.params.size(); ++k) {
                    AUParameter* p = instance.params[k];
                    if (!(p.flags & kAudioUnitParameterFlag_IsWritable)) continue;
                    p.value = static_cast<AUValue>(tiny::hosts::fixture_value(k, p.minValue, p.maxValue, stepped(p)));
                }
                tiny::hosts::pump_main(std::chrono::milliseconds{300}); // Let the state image catch up.
                auto fixture = tiny::hosts::Session_fixture{.state = instance.save()};
                for (AUParameter* p : instance.params) fixture.params.emplace_back(static_cast<uint32_t>(p.address), p.value);
                tiny::hosts::write_fixture(base, fixture);
            }
        });
        return;
    }

    const auto fixture = tiny::hosts::read_fixture(base);
    if (!fixture) return;

    Tests::add("fixtures: a session saved by an older build loads", [&bundle, fixture = *fixture] {
        @autoreleasepool {
            auto instance = Instance{bundle};
            NSDictionary* state = Instance::decode(fixture.state);
            expect_true(state != nil, "the fixture isn't a property list");
            instance.load(state);
            tiny::hosts::pump_main(std::chrono::milliseconds{300}); // Main's tick applies it.
            for (const auto& [address, expected] : fixture.params) {
                AUParameter* p = [instance.au.parameterTree parameterWithAddress:address];
                expect_true(p != nil, std::format("param {} missing", address));
                if (p == nil) continue;
                expect_true(std::abs(p.value - expected) <= 1e-5 * std::max(1., std::abs(expected)), std::format("param {}: {} after load, saved {}", address, p.value, expected));
            }
            const auto record = tiny::hosts::find_record(fixture.state);
            const auto saved = instance.save();
            expect_true(tiny::hosts::find_record(saved) == record, "the document record didn't survive a load and save");
            for (const auto& text : fixture.texts) expect_true(tiny::hosts::contains_text(saved, text), std::format("'{}' isn't in the view after the load", text));
        }
        tiny::hosts::pump_main(20ms);
    });
}

// The user's defaults (tinyplug's user_defaults): the view controller asks for the default window size, a new instance
// starts on the default preset, a session replaces it, and a damaged file is no default at all. The host sizes an
// AUv3's view; the size it's asked for is all the plug-in decides.
auto add_user_default_scenarios(const Bundle& bundle) -> void
{
    static const auto values = [](Instance& instance) {
        auto out = std::vector<AUValue>{};
        for (AUParameter* p : instance.params) out.push_back(p.value);
        return out;
    };
    static const auto asked = [](Instance& instance) {
        const auto size = instance.vc.preferredContentSize;
        return std::pair{static_cast<int32_t>(std::lround(size.width)), static_cast<int32_t>(std::lround(size.height))};
    };

    Tests::add("user defaults: a new instance asks for the default size", [&bundle] {
        @autoreleasepool {
            tiny::hosts::clear_user_defaults();
            auto factory = Instance{bundle};
            const auto preferred = asked(factory);
            const auto want = std::pair{preferred.first + 37, preferred.second + 23}; // Every demo's editor grows freely.
            tiny::hosts::write_default_window(want.first, want.second);
            auto fresh = Instance{bundle};
            const auto got = asked(fresh);
            expect_true(got == want, std::format("a new instance asked for {}x{}, the default is {}x{}", got.first, got.second, want.first, want.second));
            tiny::hosts::clear_user_defaults();
        }
        tiny::hosts::pump_main(20ms);
    });

    if (g_options.default_preset.empty()) return;

    Tests::add("user defaults: a new instance starts on the default preset; a session replaces it; a bad file is none", [&bundle] {
        @autoreleasepool {
            tiny::hosts::clear_user_defaults();
            auto factory = Instance{bundle};
            const auto factory_state = factory.save();
            const auto factory_values = values(factory);

            const auto expected = tiny::hosts::write_default_preset(g_options.default_preset, "Start Here");
            expect_true(expected.has_value(), "can't read the default preset fixture");
            if (!expected) return;

            auto fresh = Instance{bundle};
            const auto started = fresh.save();
            const auto started_values = values(fresh); // Before rendering: the engine automates.
            expect_true(started_values != factory_values || tiny::hosts::find_record(started) != tiny::hosts::find_record(factory_state),
                        "a new instance didn't start on the default preset");
            if (!expected->record.empty()) {
                expect_true(tiny::hosts::find_record(started) == expected->record, "a new instance's document isn't the default preset's");
            }
            expect_true(tiny::hosts::contains_text(started, expected->name), "a new instance's view didn't hear the default preset's name");

            // It renders from there, and what it saves is a state like any other.
            expect_true(fresh.allocate(48000, 512, false), "allocateRenderResources failed");
            {
                auto engine = Engine{fresh, g_options.seed};
                engine.start();
                for (auto t = 0; t < 10; ++t) fresh.service();
                check_result(engine.stop(), "rendering from the default preset");
            }
            fresh.deallocate();
            {
                auto other = Instance{bundle};
                other.load(Instance::decode(started));
                tiny::hosts::pump_main(std::chrono::milliseconds{300});
                expect_true(values(other) == started_values, "the default preset's values didn't survive a save and restore");
                expect_true(tiny::hosts::find_record(other.save()) == tiny::hosts::find_record(started), "nor its document");
            }

            // A session replaces it whole.
            {
                auto restored = Instance{bundle};
                restored.load(Instance::decode(factory_state));
                tiny::hosts::pump_main(std::chrono::milliseconds{300});
                const auto saved = restored.save();
                expect_true(values(restored) == factory_values, "a session didn't replace the default preset's values");
                expect_true(tiny::hosts::find_record(saved) == tiny::hosts::find_record(factory_state), "nor its document");
                expect_true(!tiny::hosts::contains_text(saved, expected->name), "nor its name");
            }

            // A file that isn't a preset is no default.
            for (const auto* text : {"{ not json", "[1, 2, 3]", ""}) {
                tiny::hosts::write_default_preset_text(text);
                auto other = Instance{bundle};
                expect_true(values(other) == factory_values && other.save() == factory_state,
                            std::format("a default preset file holding '{}' changed a new instance", text));
            }
            tiny::hosts::clear_user_defaults();
        }
        tiny::hosts::pump_main(20ms);
    });
}

} // namespace

auto main(int argc, char** argv) -> int
{
    @autoreleasepool {
        tiny::hosts::gui_init();
        // The last bare argument is the AUv2 bundle; parse_options takes the one before it.
        auto args = std::vector<char*>(argv, argv + argc);
        auto component = std::string{};
        for (auto i = argc - 1; i > 0; --i) {
            if (argv[i][0] != '-' && (i == 1 || argv[i - 1][0] != '-')) { component = argv[i]; args.erase(args.begin() + i); break; }
        }
        g_options = tiny::hosts::parse_options(static_cast<int>(args.size()), args.data());
        if (g_options.bundle.empty() || component.empty()) {
            std::printf("usage: auv3_host <Plugin.auv3test> <Plugin.component> [--seed N] [--seconds S] [--fixtures DIR [--write-fixtures]]\n");
            return 2;
        }
        std::printf("auv3_host: %s, seed %u\n", g_options.bundle.c_str(), g_options.seed);
        try {
            g_desc = description_from(component);
            const auto bundle = Bundle{g_options.bundle};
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
            std::printf("auv3_host: %s\n", e.what());
            return 1;
        }
    }
}
