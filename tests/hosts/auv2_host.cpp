// A fake AUv2 host. Registers a .component's factory in this process only (AudioComponentRegister:
// nothing is installed), then drives a real AudioComponentInstance through the AU API from a main
// thread and a render thread, so the sanitizers can see the wrapper:
//
//     auv2_host <path/to/Plugin.component> [--seed N] [--seconds S] [--fixtures DIR [--write-fixtures]]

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

#include <dlfcn.h>
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>

#include <audio_bench/audio_bench.hpp>

#include "gui.hpp"
#include "support.hpp"

namespace {

using namespace std::chrono_literals;
using audio_bench::Tests;
using audio_bench::expect_true;
using tiny::hosts::Random;

auto g_options = tiny::hosts::Options{};

auto four_cc(CFStringRef s) -> OSType
{
    char chars[5]{};
    CFStringGetCString(s, chars, sizeof(chars), kCFStringEncodingMacRoman);
    return static_cast<OSType>((chars[0] << 24) | (chars[1] << 16) | (chars[2] << 8) | chars[3]);
}

// MARK: - bundle

struct Bundle {
    AudioComponentDescription desc{};
    AudioComponent component{};

    explicit Bundle(const std::string& path)
    {
        const auto slash = path.find_last_of('/');
        const auto name = path.substr(slash + 1, path.find_last_of('.') - slash - 1);
        auto* handle = dlopen((path + "/Contents/MacOS/" + name).c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) throw std::runtime_error(std::format("dlopen failed: {}", dlerror()));

        auto* url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8*>(path.c_str()), static_cast<CFIndex>(path.size()), true);
        auto* bundle = CFBundleCreate(nullptr, url);
        CFRelease(url);
        auto* list = static_cast<CFArrayRef>(CFBundleGetValueForInfoDictionaryKey(bundle, CFSTR("AudioComponents")));
        if (!list || CFArrayGetCount(list) < 1) throw std::runtime_error("no AudioComponents in Info.plist");
        auto* info = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, 0));
        desc.componentType = four_cc(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("type"))));
        desc.componentSubType = four_cc(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("subtype"))));
        desc.componentManufacturer = four_cc(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("manufacturer"))));
        char factory_name[256]{};
        CFStringGetCString(static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("factoryFunction"))), factory_name, sizeof(factory_name), kCFStringEncodingUTF8);
        auto version = UInt32{};
        CFNumberGetValue(static_cast<CFNumberRef>(CFDictionaryGetValue(info, CFSTR("version"))), kCFNumberSInt32Type, &version);
        auto* factory = reinterpret_cast<AudioComponentFactoryFunction>(dlsym(handle, factory_name));
        if (!factory) throw std::runtime_error(std::format("factory {} missing", factory_name));
        component = AudioComponentRegister(&desc, static_cast<CFStringRef>(CFDictionaryGetValue(info, CFSTR("name"))), version, factory);
        CFRelease(bundle);
        if (!component) throw std::runtime_error("AudioComponentRegister failed");
    }

    auto has_audio_input() const -> bool { return desc.componentType == kAudioUnitType_Effect || desc.componentType == kAudioUnitType_MusicEffect; }
    auto takes_midi() const -> bool
    {
        return desc.componentType == kAudioUnitType_MusicDevice || desc.componentType == kAudioUnitType_MusicEffect || desc.componentType == kAudioUnitType_MIDIProcessor;
    }
};

// MARK: - instance

struct Param { AudioUnitParameterID id{}; AudioUnitParameterInfo info{}; std::string name{}; };

class Instance {
public:

    Instance(const Bundle& bundle) : _bundle{bundle}
    {
        if (AudioComponentInstanceNew(bundle.component, &unit) != noErr || !unit) throw std::runtime_error("AudioComponentInstanceNew failed");
        AudioUnitAddPropertyListener(unit, kAudioUnitProperty_Latency, &Instance::on_property, this);
        AudioUnitAddPropertyListener(unit, kAudioUnitProperty_ParameterList, &Instance::on_property, this);

        auto size = UInt32{};
        if (AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0, &size, nullptr) == noErr && size > 0) {
            auto ids = std::vector<AudioUnitParameterID>(size / sizeof(AudioUnitParameterID));
            AudioUnitGetProperty(unit, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0, ids.data(), &size);
            for (const auto id : ids) {
                auto p = Param{.id = id};
                auto info_size = static_cast<UInt32>(sizeof(p.info));
                if (AudioUnitGetProperty(unit, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global, id, &p.info, &info_size) == noErr) {
                    if (p.info.cfNameString) {
                        char name[128]{};
                        CFStringGetCString(p.info.cfNameString, name, sizeof(name), kCFStringEncodingUTF8);
                        p.name = name;
                    }
                    if (p.info.flags & kAudioUnitParameterFlag_CFNameRelease && p.info.cfNameString) CFRelease(p.info.cfNameString);
                    params.push_back(p);
                }
            }
        }
    }

    ~Instance()
    {
        AudioUnitRemovePropertyListenerWithUserData(unit, kAudioUnitProperty_Latency, &Instance::on_property, this);
        AudioUnitRemovePropertyListenerWithUserData(unit, kAudioUnitProperty_ParameterList, &Instance::on_property, this);
        AudioComponentInstanceDispose(unit);
    }

    Instance(const Instance&) = delete;
    auto operator=(const Instance&) -> Instance& = delete;

    // Formats, slice size, callbacks, then AudioUnitInitialize: a host's configure.
    auto initialize(double rate, UInt32 max_frames, bool offline) -> bool
    {
        auto format = AudioStreamBasicDescription{
            .mSampleRate = rate,
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved,
            .mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4,
            .mChannelsPerFrame = 2, .mBitsPerChannel = 32,
        };
        AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &format, sizeof(format));
        if (_bundle.has_audio_input()) {
            AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof(format));
            auto callback = AURenderCallbackStruct{&Instance::provide_input, this};
            AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof(callback));
        }
        AudioUnitSetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &max_frames, sizeof(max_frames));
        auto offline_flag = UInt32{offline ? 1u : 0u};
        AudioUnitSetProperty(unit, kAudioUnitProperty_OfflineRender, kAudioUnitScope_Global, 0, &offline_flag, sizeof(offline_flag));
        auto callbacks = HostCallbackInfo{this, &Instance::beat_and_tempo, nullptr, &Instance::transport_state, nullptr};
        AudioUnitSetProperty(unit, kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global, 0, &callbacks, sizeof(callbacks));
        this->max_frames = max_frames;
        this->rate = rate;
        return AudioUnitInitialize(unit) == noErr;
    }

    auto uninitialize() -> void { AudioUnitUninitialize(unit); }

    auto save() -> std::vector<uint8_t>
    {
        auto plist = CFPropertyListRef{};
        auto size = static_cast<UInt32>(sizeof(plist));
        expect_true(AudioUnitGetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &plist, &size) == noErr && plist, "ClassInfo get failed");
        auto bytes = to_bytes(plist);
        CFRelease(plist);
        return bytes;
    }

    auto load(const std::vector<uint8_t>& bytes) -> bool
    {
        auto plist = from_bytes(bytes);
        if (!plist) return false;
        const auto ok = load(plist);
        CFRelease(plist);
        return ok;
    }

    auto load(CFPropertyListRef plist) -> bool
    {
        return AudioUnitSetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &plist, sizeof(plist)) == noErr;
    }

    static auto to_bytes(CFPropertyListRef plist) -> std::vector<uint8_t>
    {
        auto* data = CFPropertyListCreateData(nullptr, plist, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
        auto out = std::vector<uint8_t>(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
        CFRelease(data);
        return out;
    }
    static auto from_bytes(const std::vector<uint8_t>& bytes) -> CFPropertyListRef
    {
        auto* data = CFDataCreate(nullptr, bytes.data(), static_cast<CFIndex>(bytes.size()));
        auto* plist = CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, nullptr, nullptr);
        CFRelease(data);
        return plist;
    }

    auto latency() -> double
    {
        auto seconds = Float64{};
        auto size = static_cast<UInt32>(sizeof(seconds));
        AudioUnitGetProperty(unit, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &seconds, &size);
        return seconds;
    }
    auto tail() -> double
    {
        auto seconds = Float64{};
        auto size = static_cast<UInt32>(sizeof(seconds));
        AudioUnitGetProperty(unit, kAudioUnitProperty_TailTime, kAudioUnitScope_Global, 0, &seconds, &size);
        return seconds;
    }
    auto set_offline(bool on) -> void
    {
        auto value = UInt32{on ? 1u : 0u};
        AudioUnitSetProperty(unit, kAudioUnitProperty_OfflineRender, kAudioUnitScope_Global, 0, &value, sizeof(value));
    }
    auto param(const std::string& name) const -> const Param*
    {
        const auto found = std::find_if(params.begin(), params.end(), [&](const Param& p) { return p.name == name; });
        return found == params.end() ? nullptr : &*found;
    }
    auto set_bypass(bool on) -> void
    {
        auto value = UInt32{on ? 1u : 0u};
        AudioUnitSetProperty(unit, kAudioUnitProperty_BypassEffect, kAudioUnitScope_Global, 0, &value, sizeof(value));
    }

    // What a host's main thread does between calls: listeners, then the run loop.
    auto service() -> void
    {
        if (latency_changed.exchange(false)) (void)latency(); // The acceptance.
        tiny::hosts::pump_main(200us);
    }

    AudioComponentInstance unit{};
    std::vector<Param> params{};
    UInt32 max_frames{512};
    double rate{48000};
    std::atomic<bool> latency_changed{};
    std::atomic<int> latency_notes{};

    // Render-thread state the callbacks read.
    enum class Input_mode { Noise, Silent, Fail };
    std::atomic<Input_mode> input_mode{Input_mode::Noise};
    std::atomic<uint32_t> input_seed{1};
    double beat{};
    bool playing{true};
    std::optional<Float64> position{}; // A scripted timeline position (the bounce scenarios); else derived from `beat`.

private:

    const Bundle& _bundle;

    static void on_property(void* self, AudioUnit, AudioUnitPropertyID id, AudioUnitScope, AudioUnitElement)
    {
        auto& i = *static_cast<Instance*>(self);
        if (id == kAudioUnitProperty_Latency) { i.latency_changed = true; i.latency_notes.fetch_add(1); }
    }

    static OSStatus provide_input(void* self, AudioUnitRenderActionFlags* flags, const AudioTimeStamp*, UInt32, UInt32 frames, AudioBufferList* data)
    {
        auto& i = *static_cast<Instance*>(self);
        const auto mode = i.input_mode.load(std::memory_order_relaxed);
        if (mode == Input_mode::Fail) return kAudioUnitErr_NoConnection;
        if (mode == Input_mode::Silent) { // A source that stopped, as SoundSource reports it.
            for (auto b = UInt32{}; b < data->mNumberBuffers; ++b) if (data->mBuffers[b].mData) std::memset(data->mBuffers[b].mData, 0, frames * sizeof(float));
            *flags |= kAudioUnitRenderAction_OutputIsSilence;
            return noErr;
        }
        auto x = i.input_seed.load(std::memory_order_relaxed);
        for (auto b = UInt32{}; b < data->mNumberBuffers; ++b) {
            auto* samples = static_cast<float*>(data->mBuffers[b].mData);
            if (!samples) continue;
            for (auto f = UInt32{}; f < frames; ++f) {
                x = x * 1664525u + 1013904223u;
                samples[f] = static_cast<float>(x >> 8) / static_cast<float>(1u << 24) - 0.5f;
            }
        }
        i.input_seed.store(x, std::memory_order_relaxed);
        return noErr;
    }

    static OSStatus beat_and_tempo(void* self, Float64* beat, Float64* tempo)
    {
        auto& i = *static_cast<Instance*>(self);
        if (beat) *beat = i.position ? *i.position / i.rate * 2. : i.beat;
        if (tempo) *tempo = 120;
        return noErr;
    }

    static OSStatus transport_state(void* self, Boolean* playing, Boolean* changed, Float64* sample_pos, Boolean* cycling, Float64*, Float64*)
    {
        auto& i = *static_cast<Instance*>(self);
        if (playing) *playing = i.playing;
        if (changed) *changed = false;
        if (sample_pos) *sample_pos = i.position ? *i.position : i.beat * 60. / 120. * i.rate;
        if (cycling) *cycling = false;
        return noErr;
    }
};

// MARK: - render engine

class Engine {
public:

    struct Result {
        long blocks{}, errors{}, non_finite{}, allocations{};
    };

    Engine(Instance& instance, const Bundle& bundle, uint32_t seed)
        : _i{instance}, _bundle{bundle}, _random{seed}
    {
        for (auto& channel : _storage) channel.resize(instance.max_frames);
        _list = static_cast<AudioBufferList*>(std::calloc(1, offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)));
        _list->mNumberBuffers = 2;
        _events.reserve(8);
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
    const Bundle& _bundle;
    Random _random;
    std::atomic<bool> _running{};
    std::thread _thread{};
    Result _result{};
    std::array<std::vector<float>, 2> _storage{};
    AudioBufferList* _list{};
    Float64 _sample_time{};
    std::vector<AudioUnitParameterEvent> _events{};
    std::vector<UInt8> _held{};

    auto run_block() -> void
    {
        const auto frames = static_cast<UInt32>(1 + _random.below(_i.max_frames));

        // Automation: scheduled from the render thread, as hosts do for sample-accurate changes.
        _events.clear();
        if (!_i.params.empty() && _random.chance(0.5)) {
            for (auto n = _random.below(3) + 1; n > 0; --n) {
                const auto& p = _i.params[_random.below(static_cast<uint32_t>(_i.params.size()))];
                if (!(p.info.flags & kAudioUnitParameterFlag_IsWritable)) continue;
                auto e = AudioUnitParameterEvent{.scope = kAudioUnitScope_Global, .element = 0, .parameter = p.id};
                const auto value = static_cast<AudioUnitParameterValue>(_random.real(p.info.minValue, p.info.maxValue));
                if (_random.chance(0.3)) {
                    e.eventType = kParameterEvent_Ramped;
                    e.eventValues.ramp = {static_cast<SInt32>(_random.below(frames)), frames, p.info.minValue, value};
                }
                else {
                    e.eventType = kParameterEvent_Immediate;
                    e.eventValues.immediate = {_random.below(frames), value};
                }
                _events.push_back(e);
            }
            if (!_events.empty()) AudioUnitScheduleParameters(_i.unit, _events.data(), static_cast<UInt32>(_events.size()));
        }
        if (_bundle.takes_midi() && _random.chance(0.3)) {
            if (!_held.empty() && _random.chance(0.5)) {
                MusicDeviceMIDIEvent(_i.unit, 0x80, _held.back(), 0, _random.below(frames));
                _held.pop_back();
            }
            else if (_held.size() < 8) {
                const auto key = static_cast<UInt8>(36 + _random.below(60));
                MusicDeviceMIDIEvent(_i.unit, 0x90, key, 100, _random.below(frames));
                _held.push_back(key);
            }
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
        auto status = OSStatus{};
        {
            const auto scope = tiny::hosts::Trap_scope{};
            status = AudioUnitRender(_i.unit, &flags, &stamp, 0, frames, _list);
        }
        _result.allocations += tiny::hosts::trapped_allocations() - before;
        ++_result.blocks;
        if (status != noErr) ++_result.errors;
        for (auto c = UInt32{}; c < _list->mNumberBuffers; ++c) {
            const auto* samples = static_cast<const float*>(_list->mBuffers[c].mData);
            for (auto f = UInt32{}; samples && f < frames; ++f) if (!std::isfinite(samples[f])) { ++_result.non_finite; break; }
        }
    }
};

// MARK: - editor

// The unit's Cocoa view (kAudioUnitProperty_CocoaUI), in a window for as long as this lives.
class Editor_session {
public:
    Editor_session(Instance& instance, tiny::hosts::Window& window) : _window{window}
    {
        _view = tiny::hosts::make_au_cocoa_view(instance.unit);
        if (_view) _window.add(_view);
    }
    ~Editor_session() { close(); }
    Editor_session(const Editor_session&) = delete;
    auto operator=(const Editor_session&) -> Editor_session& = delete;

    auto use(Random& random) -> void
    {
        if (_view) tiny::hosts::send_input(_view, random, 3);
        tiny::hosts::pump_main(8ms);
    }
    auto close() -> void
    {
        if (!_view) return;
        _window.remove(_view);
        tiny::hosts::release_view(_view);
        _view = nullptr;
    }
    auto open() const -> bool { return _view != nullptr; }
    auto size() const -> std::pair<int32_t, int32_t> { return tiny::hosts::view_size(_view); }

private:
    tiny::hosts::Window& _window;
    void* _view{};
};

// MARK: - checks

auto check_result(const Engine::Result& r, const char* when) -> void
{
    expect_true(r.errors == 0, std::format("{}: {} renders failed", when, r.errors));
    expect_true(r.non_finite == 0, std::format("{}: {} blocks wrote NaN or inf", when, r.non_finite));
    expect_true(r.allocations == 0, std::format("{}: {} allocations on the render thread in {} blocks", when, r.allocations, r.blocks));
}

// A ClassInfo dictionary with some entries mangled: wrong types, truncated data, missing keys.
auto corrupt(CFPropertyListRef plist, Random& random) -> CFPropertyListRef
{
    auto* dict = CFDictionaryCreateMutableCopy(nullptr, 0, static_cast<CFDictionaryRef>(plist));
    const auto count = CFDictionaryGetCount(dict);
    auto keys = std::vector<const void*>(static_cast<size_t>(count));
    auto values = std::vector<const void*>(static_cast<size_t>(count));
    CFDictionaryGetKeysAndValues(dict, keys.data(), values.data());
    for (auto k = size_t{}; k < keys.size(); ++k) {
        if (!random.chance(0.3)) continue;
        switch (random.below(4)) {
            case 0: CFDictionaryRemoveValue(dict, keys[k]); break;
            case 1: {
                auto n = static_cast<int32_t>(random.below(1u << 30)) - (1 << 29);
                auto* number = CFNumberCreate(nullptr, kCFNumberSInt32Type, &n);
                CFDictionarySetValue(dict, keys[k], number);
                CFRelease(number);
                break;
            }
            case 2: CFDictionarySetValue(dict, keys[k], CFSTR("garbage")); break;
            default:
                if (CFGetTypeID(values[k]) == CFDataGetTypeID()) {
                    auto* data = static_cast<CFDataRef>(values[k]);
                    auto bytes = std::vector<UInt8>(CFDataGetBytePtr(data), CFDataGetBytePtr(data) + CFDataGetLength(data));
                    bytes.resize(random.below(static_cast<uint32_t>(bytes.size() + 1)));
                    for (auto& b : bytes) if (random.chance(0.05)) b = static_cast<UInt8>(random.below(256));
                    auto* cut = CFDataCreate(nullptr, bytes.data(), static_cast<CFIndex>(bytes.size()));
                    CFDictionarySetValue(dict, keys[k], cut);
                    CFRelease(cut);
                }
                break;
        }
    }
    return dict;
}

constexpr auto rates = std::array{44100., 48000., 88200., 96000.};
constexpr auto slice_sizes = std::array{64u, 128u, 512u, 1024u, 4096u};

// MARK: - bounces

// Reproducible bounces, against the AutomationDemo's Phase Out probe: a sine whose frequency follows
// Value and whose phase never forgets, so one sample rendered on a stale value shifts everything
// after it. Rendered on the main thread, block by block, with a scripted position and automation:
// the same take is the same sequence of calls, so outputs compare bit for bit.
class Bouncer {
public:

    struct Probe { AudioUnitParameterID value{}, phase_out{}; };

    // How a host starts a bounce. Positions are timeline samples; values are sent with SetParameter
    // at offset 0 between blocks, as Logic does.
    struct Profile {
        const char* name{};
        bool offline{true};
        bool reset{};              // AudioUnitReset at the start, as Logic does on play or a second bounce.
        int64_t start{};           // The first block's position.
        UInt32 first_frames{};     // The first block's length, else `frames`: a pre-roll remainder.
        UInt32 frames{384};
        bool values_before_start{};// The host sends the start's values before the first block (a chase).
        bool values_in_preroll{};  // ...and for every block, negative positions included.
        bool input_in_preroll{};   // Real input before position 0.
        bool offline_history{};    // The session was already offline before this bounce (a previous one).
    };

    static constexpr auto rate = 48000.;
    static constexpr auto length = int64_t{24000}; // Samples compared, from the first at position >= `from`.

    Bouncer(Instance& instance, Probe probe) : _i{instance}, _probe{probe}
    {
        _list = static_cast<AudioBufferList*>(std::calloc(1, offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)));
        _list->mNumberBuffers = 2;
    }
    ~Bouncer() { std::free(_list); }
    Bouncer(const Bouncer&) = delete;
    auto operator=(const Bouncer&) -> Bouncer& = delete;

    static auto lane(int64_t position) -> AudioUnitParameterValue
    {
        const auto at = static_cast<double>(std::max<int64_t>(position, 0));
        return static_cast<AudioUnitParameterValue>(0.5 + 0.4 * std::sin(2. * 3.141592653589793 * at / 12000.));
    }

    auto set(AudioUnitParameterID id, AudioUnitParameterValue value) -> void
    {
        AudioUnitSetParameter(_i.unit, id, kAudioUnitScope_Global, 0, value, 0);
    }

    // What the session did before the bounce: the playhead parked at `parked`, Value left at `stale`.
    auto history(int64_t parked, AudioUnitParameterValue stale, bool offline) -> void
    {
        _i.set_offline(offline);
        _i.playing = false;
        _i.input_mode = Instance::Input_mode::Noise;
        set(_probe.phase_out, 1);
        set(_probe.value, stale);
        for (auto n = 0; n < 6; ++n) render(parked, 512, nullptr, 0);
    }

    struct Take { std::vector<float> from_zero{}; bool preroll_silent{true}; };

    auto bounce(const Profile& p, int64_t from) -> Take
    {
        auto take = Take{};
        _i.set_offline(p.offline);
        _i.playing = true;
        if (p.reset) AudioUnitReset(_i.unit, kAudioUnitScope_Global, 0);
        if (p.values_before_start) set(_probe.value, lane(p.start));

        auto position = p.start;
        auto first = true;
        while (position < from + length) {
            const auto frames = first && p.first_frames ? p.first_frames : p.frames;
            if (!first && (position >= 0 || p.values_in_preroll)) set(_probe.value, lane(position));
            first = false;
            _i.input_mode = position < 0 && !p.input_in_preroll ? Instance::Input_mode::Silent : Instance::Input_mode::Noise;
            render(position, frames, &take, from);
            position += frames;
        }
        _i.set_offline(false);
        _i.position.reset();
        return take;
    }

    // A freshly initialized instance rendering the same range: what a restart owes.
    static auto fresh(const Bundle& bundle, Probe probe, const Profile& p, int64_t from) -> std::vector<float>
    {
        auto instance = Instance{bundle};
        AudioUnitSetParameter(instance.unit, probe.phase_out, kAudioUnitScope_Global, 0, 1, 0);
        AudioUnitSetParameter(instance.unit, probe.value, kAudioUnitScope_Global, 0, lane(from), 0);
        expect_true(instance.initialize(rate, 4096, p.offline), "AudioUnitInitialize failed");
        auto bouncer = Bouncer{instance, probe};
        auto profile = p;
        profile.start = from;
        profile.first_frames = 0;
        profile.reset = false;
        profile.values_before_start = true;
        auto take = bouncer.bounce(profile, from);
        instance.uninitialize();
        return take.from_zero;
    }

private:

    Instance& _i;
    Probe _probe;
    AudioBufferList* _list{};
    std::array<std::array<float, 4096>, 2> _storage{};
    Float64 _sample_time{};

    auto render(int64_t position, UInt32 frames, Take* take, int64_t from) -> void
    {
        _i.position = static_cast<Float64>(position);
        for (auto c = 0; c < 2; ++c) _list->mBuffers[c] = AudioBuffer{1, frames * static_cast<UInt32>(sizeof(float)), _storage[static_cast<size_t>(c)].data()};
        auto stamp = AudioTimeStamp{.mSampleTime = _sample_time, .mFlags = kAudioTimeStampSampleTimeValid};
        _sample_time += frames;
        auto flags = AudioUnitRenderActionFlags{};
        expect_true(AudioUnitRender(_i.unit, &flags, &stamp, 0, frames, _list) == noErr, "render failed");
        if (!take) return;
        for (auto f = UInt32{}; f < frames; ++f) {
            const auto at = position + static_cast<int64_t>(f);
            const auto sample = _storage[0][f];
            if (at < 0 && sample != 0.f) take->preroll_silent = false;
            if (at >= from && at < from + length) take->from_zero.push_back(sample);
        }
    }
};

// Where two takes first differ, for the failure message.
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
        auto instance = Instance{bundle};
        if (!instance.param("Phase Out") || !instance.param("Value")) return; // The probe is the AutomationDemo's.
    }

    using Profile = Bouncer::Profile;
    // Logic, from the timeline origin: a 288-sample pre-roll remainder with nothing sent for it, then
    // values between 384-sample sub-blocks. Its store is the last locate's until position 0.
    const auto logic_origin = Profile{.name = "Logic from the origin", .start = -288, .first_frames = 288};
    // Logic, from bar 5: it chases first, so block 0 already has the right values.
    const auto logic_midstream = Profile{.name = "Logic midstream", .start = 48000, .values_before_start = true};
    // Ableton: no pre-roll, 2048-sample blocks, its store set before the render.
    const auto ableton = Profile{.name = "Ableton", .start = 0, .frames = 2048, .values_before_start = true};
    // A second bounce straight after the first: the offline flag stays set, and the host resets.
    const auto back_to_back = Profile{.name = "Logic, a second bounce", .reset = true, .start = -288, .first_frames = 288, .offline_history = true};

    for (const auto& profile : {logic_origin, logic_midstream, ableton, back_to_back}) {
        Tests::add(std::format("bounce: {}: two takes after different histories are identical, and equal a fresh instance", profile.name), [&bundle, profile] {
            auto instance = Instance{bundle};
            const auto probe = Bouncer::Probe{instance.param("Value")->id, instance.param("Phase Out")->id};
            expect_true(instance.initialize(Bouncer::rate, 4096, false), "AudioUnitInitialize failed");
            auto bouncer = Bouncer{instance, probe};
            const auto from = std::max<int64_t>(profile.start, 0);

            bouncer.history(123456, 0.1f, profile.offline_history);
            const auto a = bouncer.bounce(profile, from);
            bouncer.history(987654, 0.9f, profile.offline_history);
            const auto b = bouncer.bounce(profile, from);
            instance.uninitialize();

            expect_true(a.from_zero == b.from_zero, std::format("takes differ: {}", first_difference(a.from_zero, b.from_zero)));
            const auto reference = Bouncer::fresh(bundle, probe, profile, from);
            expect_true(a.from_zero == reference, std::format("a take differs from a fresh instance: {}", first_difference(a.from_zero, reference)));
            if (profile.start < 0) expect_true(a.preroll_silent && b.preroll_silent, "the pre-roll must be held: silent");
        });
    }

    // Real input before position 0 ends the hold at once: a hold never deletes material.
    Tests::add("bounce: input in the pre-roll ends the hold", [&bundle, logic_origin] {
        auto instance = Instance{bundle};
        const auto probe = Bouncer::Probe{instance.param("Value")->id, instance.param("Phase Out")->id};
        expect_true(instance.initialize(Bouncer::rate, 4096, false), "AudioUnitInitialize failed");
        auto bouncer = Bouncer{instance, probe};
        auto profile = logic_origin;
        profile.input_in_preroll = true;
        bouncer.history(123456, 0.1f, false);
        const auto take = bouncer.bounce(profile, 0);
        instance.uninitialize();
        expect_true(!take.preroll_silent, "the processor must run as soon as real input arrives");
    });

    // Realtime never holds: what's heard is never delayed. Logic resets on play and sends every value up
    // front, so a realtime start from the origin restarts at once, on the right values.
    Tests::add("bounce: realtime play from the origin restarts at once and never holds", [&bundle] {
        auto instance = Instance{bundle};
        const auto probe = Bouncer::Probe{instance.param("Value")->id, instance.param("Phase Out")->id};
        expect_true(instance.initialize(Bouncer::rate, 4096, false), "AudioUnitInitialize failed");
        auto bouncer = Bouncer{instance, probe};
        const auto play = Bouncer::Profile{.name = "Logic realtime play", .offline = false, .reset = true, .start = -428,
                                           .first_frames = 428, .frames = 512, .values_before_start = true, .values_in_preroll = true};
        bouncer.history(123456, 0.1f, false);
        const auto a = bouncer.bounce(play, 0);
        bouncer.history(987654, 0.9f, false);
        const auto b = bouncer.bounce(play, 0);
        instance.uninitialize();
        expect_true(!a.preroll_silent, "realtime must not hold");
        expect_true(a.from_zero == b.from_zero, std::format("takes differ: {}", first_difference(a.from_zero, b.from_zero)));
    });
}

// MARK: - scenarios

auto add_scenarios(const Bundle& bundle) -> void
{
    Tests::add("overview: the N most important are parameters, and a smaller N is their prefix", [&bundle] {
        auto instance = Instance{bundle};
        auto size = UInt32{};
        if (AudioUnitGetPropertyInfo(instance.unit, kAudioUnitProperty_ParametersForOverview, kAudioUnitScope_Global, 0, &size, nullptr) != noErr) return;
        auto all = std::vector<AudioUnitParameter>(size / sizeof(AudioUnitParameter));
        expect_true(AudioUnitGetProperty(instance.unit, kAudioUnitProperty_ParametersForOverview, kAudioUnitScope_Global, 0, all.data(), &size) == noErr, "get failed");
        for (const auto& p : all) {
            expect_true(p.mAudioUnit == instance.unit, "another unit");
            expect_true(std::ranges::any_of(instance.params, [&](const auto& q) { return q.id == p.mParameterID; }), std::format("id {} is no parameter", p.mParameterID));
        }
        if (all.size() < 2) return;
        auto two = std::vector<AudioUnitParameter>(2);
        auto two_size = static_cast<UInt32>(2 * sizeof(AudioUnitParameter));
        expect_true(AudioUnitGetProperty(instance.unit, kAudioUnitProperty_ParametersForOverview, kAudioUnitScope_Global, 0, two.data(), &two_size) == noErr, "get 2 failed");
        expect_true(two_size == 2 * sizeof(AudioUnitParameter) && two[0].mParameterID == all[0].mParameterID && two[1].mParameterID == all[1].mParameterID, "not a prefix");
    });

    Tests::add("lifecycle: scan-style open and dispose, never initialized", [&bundle] {
        for (auto n = 0; n < 5; ++n) { auto instance = Instance{bundle}; }
        tiny::hosts::pump_main(10ms);
    });

    Tests::add("lifecycle: initialize, render, uninitialize across rates, slices and offline", [&bundle] {
        auto instance = Instance{bundle};
        auto random = Random{g_options.seed};
        for (auto cycle = 0; cycle < 8; ++cycle) {
            expect_true(instance.initialize(rates[random.below(rates.size())], slice_sizes[random.below(slice_sizes.size())], random.chance(0.3)), "AudioUnitInitialize failed");
            auto engine = Engine{instance, bundle, g_options.seed + static_cast<uint32_t>(cycle)};
            engine.start();
            for (auto t = 0; t < 20; ++t) instance.service();
            check_result(engine.stop(), "rendering");
            instance.uninitialize();
            instance.service();
        }
    });

    // Silence-optimizing hosts (SoundSource, Audio Hijack) believe the flag: it must describe our output, not our input.
    Tests::add("render: an upstream silence flag never leaks into ours, and a failed pull fails the render", [&bundle] {
        if (!bundle.has_audio_input()) return;
        auto instance = Instance{bundle};
        expect_true(instance.initialize(48000, 512, false), "AudioUnitInitialize failed");
        auto storage = std::array<std::array<float, 512>, 2>{};
        auto* list = static_cast<AudioBufferList*>(std::calloc(1, offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)));
        list->mNumberBuffers = 2;
        auto sample_time = Float64{};
        const auto render = [&](AudioUnitRenderActionFlags flags_in, AudioUnitRenderActionFlags& flags_out) {
            for (auto c = 0; c < 2; ++c) list->mBuffers[c] = AudioBuffer{1, 512 * sizeof(float), storage[static_cast<size_t>(c)].data()};
            auto stamp = AudioTimeStamp{.mSampleTime = sample_time, .mFlags = kAudioTimeStampSampleTimeValid};
            sample_time += 512;
            flags_out = flags_in;
            return AudioUnitRender(instance.unit, &flags_out, &stamp, 0, 512, list);
        };
        auto flags = AudioUnitRenderActionFlags{};
        for (auto n = 0; n < 8; ++n) {
            instance.input_mode = Instance::Input_mode::Silent;
            expect_true(render(0, flags) == noErr, "render with a silent input failed");
            expect_true(!(flags & kAudioUnitRenderAction_OutputIsSilence), "the input's silence flag leaked into our output's");
            instance.input_mode = Instance::Input_mode::Noise;
            expect_true(render(kAudioUnitRenderAction_OutputIsSilence, flags) == noErr, "render failed");
            expect_true(!(flags & kAudioUnitRenderAction_OutputIsSilence), "a host's stale silence flag survived a render");
        }
        instance.input_mode = Instance::Input_mode::Fail;
        expect_true(render(0, flags) != noErr, "a failed input pull must fail the render");
        instance.input_mode = Instance::Input_mode::Noise;
        expect_true(render(0, flags) == noErr, "render after a failed pull failed");
        std::free(list);
        instance.uninitialize();
    });

    // A restart forgets note names, so a note named before it would lose its off and sound forever.
    Tests::add("notes: a note-on in the block of a reset still ends at its note-off", [&bundle] {
        if (!bundle.takes_midi()) return;
        auto instance = Instance{bundle};
        expect_true(instance.initialize(48000, 512, false), "AudioUnitInitialize failed");
        instance.input_mode = Instance::Input_mode::Silent;
        auto storage = std::array<std::array<float, 512>, 2>{};
        auto* list = static_cast<AudioBufferList*>(std::calloc(1, offsetof(AudioBufferList, mBuffers) + 2 * sizeof(AudioBuffer)));
        list->mNumberBuffers = 2;
        auto sample_time = Float64{};
        const auto render = [&] {
            for (auto c = 0; c < 2; ++c) list->mBuffers[c] = AudioBuffer{1, 512 * sizeof(float), storage[static_cast<size_t>(c)].data()};
            auto stamp = AudioTimeStamp{.mSampleTime = sample_time, .mFlags = kAudioTimeStampSampleTimeValid};
            sample_time += 512;
            auto flags = AudioUnitRenderActionFlags{};
            expect_true(AudioUnitRender(instance.unit, &flags, &stamp, 0, 512, list) == noErr, "render failed");
            auto peak = 0.f;
            for (const auto& channel : storage) for (const auto x : channel) peak = std::max(peak, std::abs(x));
            return peak;
        };
        for (auto take = 0; take < 2; ++take) {
            AudioUnitReset(instance.unit, kAudioUnitScope_Global, 0);
            MusicDeviceMIDIEvent(instance.unit, 0x90, 60, 100, 0);
            auto sounding = 0.f;
            for (auto b = 0; b < 20; ++b) sounding = std::max(sounding, render());
            MusicDeviceMIDIEvent(instance.unit, 0x80, 60, 0, 0);
            for (auto b = 0; b < 48000 * 4 / 512; ++b) (void)render(); // Past any release.
            const auto left = render();
            if (sounding > 0.f) expect_true(left == 0.f, std::format("take {}: still sounding at {} four seconds after the note-off", take, left));
        }
        std::free(list);
        instance.uninitialize();
    });

    Tests::add("state: ClassInfo save, restore, save is identical, idle and while rendering", [&bundle] {
        auto instance = Instance{bundle};
        const auto first = instance.save();
        expect_true(instance.load(first), "restore failed");
        expect_true(instance.save() == first, "ClassInfo changed across a restore");
        expect_true(instance.initialize(48000, 512, false), "AudioUnitInitialize failed");
        auto engine = Engine{instance, bundle, g_options.seed};
        engine.start();
        for (auto n = 0; n < 20; ++n) {
            expect_true(instance.load(first), "restore while rendering failed");
            instance.service();
        }
        check_result(engine.stop(), "rendering");
        instance.uninitialize();
        expect_true(instance.load(first), "restore");
        expect_true(instance.save() == first, "ClassInfo changed across restores while rendering");
    });

    Tests::add("state: a ClassInfo load off main is the state at once, and main applies it at its next tick", [&bundle] {
        auto instance = Instance{bundle};
        auto random = Random{g_options.seed};
        // By content: a dictionary parsed from bytes need not serialize in the same key order.
        const auto same = [](const std::vector<uint8_t>& x, const std::vector<uint8_t>& y) {
            auto px = Instance::from_bytes(x), py = Instance::from_bytes(y);
            const auto equal = px && py && CFEqual(px, py);
            if (px) CFRelease(px);
            if (py) CFRelease(py);
            return equal;
        };
        const auto values = [&] {
            auto out = std::vector<AudioUnitParameterValue>{};
            for (const auto& p : instance.params) {
                auto value = AudioUnitParameterValue{};
                AudioUnitGetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, &value);
                out.push_back(value);
            }
            return out;
        };
        const auto a = instance.save();
        const auto a_values = values();
        for (const auto& p : instance.params) {
            AudioUnitSetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, static_cast<AudioUnitParameterValue>(random.real(p.info.minValue, p.info.maxValue)), 0);
        }
        const auto b = instance.save();
        expect_true(!same(a, b), "the two states should differ");

        // As pluginval does: load off main, then read the parameters on that thread straight away.
        auto loaded = false;
        auto read_back = std::vector<AudioUnitParameterValue>{};
        std::thread{[&] { loaded = instance.load(a); read_back = values(); }}.join();
        expect_true(loaded, "load off main failed");
        expect_true(read_back == a_values, "parameters read straight after a load off main must be the loaded ones");
        auto from_other = std::vector<uint8_t>{};
        std::thread{[&] { from_other = instance.save(); }}.join();
        expect_true(same(from_other, a), "a save off main straight after a load off main must return what was loaded");

        tiny::hosts::pump_main(std::chrono::milliseconds{300}); // Main's tick applies it.
        std::thread{[&] { from_other = instance.save(); }}.join();
        expect_true(same(from_other, a), "the applied load must save as loaded, off main");
        expect_true(same(instance.save(), a), "the applied load must save as loaded, on main");
        expect_true(values() == a_values, "the applied load must keep the loaded parameters");
    });

    Tests::add("state: corrupted ClassInfo never crashes, and a good one restores", [&bundle] {
        auto instance = Instance{bundle};
        auto random = Random{g_options.seed};
        const auto good_bytes = instance.save();
        auto* good = Instance::from_bytes(good_bytes);
        for (auto n = 0; n < 200; ++n) {
            auto* bad = corrupt(good, random);
            (void)instance.load(bad);
            CFRelease(bad);
        }
        expect_true(instance.load(good), "a good ClassInfo after bad ones must restore");
        CFRelease(good);
        expect_true(instance.save() == good_bytes, "a good ClassInfo after bad ones must restore the state exactly");
    });

    Tests::add("editor: open, use and close, idle and while rendering, with restores while open", [&bundle] {
        auto window = tiny::hosts::Window{};
        auto instance = Instance{bundle};
        auto random = Random{g_options.seed};
        const auto state = instance.save();
        for (auto cycle = 0; cycle < 6; ++cycle) {
            const auto rendering = cycle % 2 == 1;
            if (rendering) expect_true(instance.initialize(48000, 512, false), "AudioUnitInitialize failed");
            auto engine = rendering ? std::make_unique<Engine>(instance, bundle, g_options.seed + static_cast<uint32_t>(cycle)) : nullptr;
            if (engine) engine->start();
            {
                auto editor = Editor_session{instance, window};
                expect_true(editor.open(), "no Cocoa view");
                for (auto k = 0; k < 12; ++k) {
                    editor.use(random);
                    if (k % 4 == 3) (void)instance.load(state); // A host restore reaches an open editor.
                    instance.service();
                }
            }
            if (engine) {
                check_result(engine->stop(), "rendering");
                instance.uninitialize();
            }
            instance.service();
        }
    });

    // Hosts don't all close a plug-in's window before disposing of the unit.
    Tests::add("editor: the view outlives the unit it belongs to", [&bundle] {
        auto window = tiny::hosts::Window{};
        auto random = Random{g_options.seed};
        for (auto n = 0; n < 3; ++n) {
            auto view = static_cast<void*>(nullptr);
            {
                auto instance = Instance{bundle};
                expect_true(instance.initialize(48000, 256, false), "AudioUnitInitialize failed");
                view = tiny::hosts::make_au_cocoa_view(instance.unit);
                expect_true(view != nullptr, "no Cocoa view");
                window.add(view);
                for (auto k = 0; k < 4; ++k) { tiny::hosts::send_input(view, random, 3); tiny::hosts::pump_main(8ms); }
            } // The unit is disposed; its view is still in the window, drawing.
            for (auto k = 0; k < 6; ++k) { tiny::hosts::send_input(view, random, 2); tiny::hosts::pump_main(8ms); }
            window.remove(view);
            tiny::hosts::release_view(view);
            tiny::hosts::pump_main(20ms);
        }
    });

    // The TSan target: render thread busy, main thread setting parameters, restoring state,
    // flipping bypass and asking for latency, the way Logic does.
    Tests::add("chaos: rendering with automation while main sets parameters, restores and reconfigures", [&bundle] {
        auto window = tiny::hosts::Window{};
        auto instance = Instance{bundle};
        auto random = Random{g_options.seed};
        auto editor = std::unique_ptr<Editor_session>{};
        auto states = std::vector<std::vector<uint8_t>>{instance.save()};
        expect_true(instance.initialize(48000, 512, false), "AudioUnitInitialize failed");
        auto engine = std::make_unique<Engine>(instance, bundle, g_options.seed);
        engine->start();
        auto blocks = long{};
        auto restores = 0, cycles = 0;
        auto latencies = std::vector<double>{};

        // Hosts save and load ClassInfo off main too (autosave, background project writes).
        auto off_main_running = std::atomic<bool>{true};
        auto off_main_saves = std::atomic<long>{}, off_main_loads = std::atomic<long>{}, off_main_failures = std::atomic<long>{};
        auto off_main = std::thread{[&] {
            auto r = Random{g_options.seed + 99};
            while (off_main_running.load()) {
                auto plist = CFPropertyListRef{};
                auto size = static_cast<UInt32>(sizeof(plist));
                if (AudioUnitGetProperty(instance.unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &plist, &size) != noErr || !plist) { ++off_main_failures; continue; }
                ++off_main_saves;
                if (r.chance(0.1)) {
                    if (instance.load(plist)) ++off_main_loads;
                    else ++off_main_failures;
                }
                CFRelease(plist);
                std::this_thread::sleep_for(std::chrono::microseconds{r.below(2000)});
            }
        }};

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(g_options.chaos_seconds);
        while (std::chrono::steady_clock::now() < deadline) {
            switch (random.below(9)) {
                case 0: states.push_back(instance.save()); break;
                case 1: (void)instance.load(states[random.below(static_cast<uint32_t>(states.size()))]); ++restores; break;
                case 2:
                    for (const auto& p : instance.params) {
                        // Control parameters aren't host-writable (so Logic shows no dead control), but
                        // the plug-in's own editor sets them; now and then, stand in for it.
                        if (!(p.info.flags & kAudioUnitParameterFlag_IsWritable) && !random.chance(0.1)) continue;
                        if (random.chance(0.5)) AudioUnitSetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, static_cast<AudioUnitParameterValue>(random.real(p.info.minValue, p.info.maxValue)), 0);
                        auto value = AudioUnitParameterValue{};
                        AudioUnitGetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, &value);
                    }
                    break;
                case 3: {
                    const auto l = instance.latency();
                    if (std::find(latencies.begin(), latencies.end(), l) == latencies.end()) latencies.push_back(l);
                    (void)instance.tail();
                    break;
                }
                case 4: instance.set_bypass(random.chance(0.3)); break;
                case 6:
                    if (instance.latency_changed.load() || random.chance(0.1)) {
                        const auto r = engine->stop();
                        check_result(r, "rendering");
                        blocks += r.blocks;
                        // Reset only while nothing renders: the AU SDK's own DoReset races with DoRender.
                        AudioUnitReset(instance.unit, kAudioUnitScope_Global, 0);
                        instance.uninitialize();
                        instance.service();
                        expect_true(instance.initialize(rates[random.below(rates.size())], slice_sizes[random.below(slice_sizes.size())], random.chance(0.2)), "reinitialize failed");
                        engine = std::make_unique<Engine>(instance, bundle, g_options.seed + static_cast<uint32_t>(++cycles));
                        engine->start();
                    }
                    break;
                case 7:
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
        expect_true(off_main_saves > 0 && off_main_failures == 0, std::format("off main: {} saves, {} failures", off_main_saves.load(), off_main_failures.load()));
        editor.reset();
        const auto last = engine->stop();
        check_result(last, "rendering");
        blocks += last.blocks;
        instance.uninitialize();
        instance.service();
        std::printf("  chaos: %ld blocks, %d restores (%ld off main), %ld off-main saves, %d reinitializations, %d latency notifications, %zu distinct latencies\n",
                    blocks, restores, off_main_loads.load(), off_main_saves.load(), cycles, instance.latency_notes.load(), latencies.size());
    });

    Tests::add("teardown: disposed straight after a burst of activity, with nothing drained", [&bundle] {
        for (auto n = 0; n < 10; ++n) {
            auto instance = Instance{bundle};
            const auto state = instance.save();
            expect_true(instance.initialize(48000, 256, false), "AudioUnitInitialize failed");
            auto engine = Engine{instance, bundle, g_options.seed + static_cast<uint32_t>(n)};
            engine.start();
            for (auto k = 0; k < 5; ++k) (void)instance.load(state);
            check_result(engine.stop(), "rendering");
        } // Disposed while still initialized, without servicing the run loop.
        tiny::hosts::pump_main(20ms);
    });
}

} // namespace

namespace {

// MARK: - session fixtures

auto stepped(const Param& p) -> bool
{
    return p.info.unit == kAudioUnitParameterUnit_Boolean || p.info.unit == kAudioUnitParameterUnit_Indexed;
}

// Sessions saved by an older build must keep loading: parameters and the document record. (AUv2
// persists a size only when the editor asks for one, which a host can't do, so size isn't checked.)
// With --write-fixtures, this saves them instead.
auto add_fixture_scenarios(const Bundle& bundle) -> void
{
    const auto base = tiny::hosts::fixture_base(g_options, tiny::hosts::bundle_name(g_options.bundle), "auv2");
    if (base.empty()) return;

    if (g_options.write_fixtures) {
        Tests::add("fixtures: write a session", [&bundle, base] {
            auto instance = Instance{bundle};
            for (auto k = size_t{}; k < instance.params.size(); ++k) {
                const auto& p = instance.params[k];
                if (!(p.info.flags & kAudioUnitParameterFlag_IsWritable)) continue;
                const auto value = tiny::hosts::fixture_value(k, p.info.minValue, p.info.maxValue, stepped(p));
                AudioUnitSetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, static_cast<AudioUnitParameterValue>(value), 0);
            }
            auto fixture = tiny::hosts::Session_fixture{.state = instance.save()};
            for (const auto& p : instance.params) {
                auto value = AudioUnitParameterValue{};
                AudioUnitGetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, &value);
                fixture.params.emplace_back(p.id, value);
            }
            tiny::hosts::write_fixture(base, fixture);
        });
        return;
    }

    const auto fixture = tiny::hosts::read_fixture(base);
    if (!fixture) return;

    Tests::add("fixtures: a session saved by an older build loads", [&bundle, fixture = *fixture] {
        {
            auto instance = Instance{bundle};
            expect_true(instance.load(fixture.state), "load failed");
            tiny::hosts::pump_main(150ms); // An off-main-shaped load applies on main.
            for (const auto& [id, expected] : fixture.params) {
                auto value = AudioUnitParameterValue{};
                AudioUnitGetParameter(instance.unit, id, kAudioUnitScope_Global, 0, &value);
                expect_true(std::abs(value - expected) <= 1e-5 * std::max(1., std::abs(expected)), std::format("param {}: {} after load, saved {}", id, value, expected));
            }
            const auto record = tiny::hosts::find_record(fixture.state);
            const auto saved = instance.save();
            expect_true(tiny::hosts::find_record(saved) == record, "the document record didn't survive a load and save");
            for (const auto& text : fixture.texts) expect_true(tiny::hosts::contains_text(saved, text), std::format("'{}' isn't in the view after the load", text));
        }
        tiny::hosts::pump_main(20ms);
    });
}

// The user's defaults (tinyplug's user_defaults): a new instance opens at the default window size and starts on the
// default preset, a session replaces both, and a damaged file is no default at all. The AU wrapper keeps a size only
// when its editor asks for one, which a host can't, so a session here never holds one.
auto add_user_default_scenarios(const Bundle& bundle) -> void
{
    static const auto values = [](Instance& instance) {
        auto out = std::vector<AudioUnitParameterValue>{};
        for (const auto& p : instance.params) {
            auto value = AudioUnitParameterValue{};
            AudioUnitGetParameter(instance.unit, p.id, kAudioUnitScope_Global, 0, &value);
            out.push_back(value);
        }
        return out;
    };

    Tests::add("user defaults: a new instance opens at the default size, and so does a session without one", [&bundle] {
        tiny::hosts::clear_user_defaults();
        auto window = tiny::hosts::Window{};
        auto factory = Instance{bundle};
        auto preferred = std::pair<int32_t, int32_t>{};
        {
            auto editor = Editor_session{factory, window};
            if (!editor.open()) return;
            preferred = editor.size();
        }
        const auto unsized = factory.save();
        const auto want = std::pair{preferred.first + 37, preferred.second + 23}; // Every demo's editor grows freely.
        tiny::hosts::write_default_window(want.first, want.second);
        {
            auto fresh = Instance{bundle};
            auto editor = Editor_session{fresh, window};
            const auto got = editor.size();
            expect_true(got == want, std::format("a new instance opened at {}x{}, the default is {}x{}", got.first, got.second, want.first, want.second));
        }
        {
            auto restored = Instance{bundle};
            expect_true(restored.load(unsized), "restore failed");
            tiny::hosts::pump_main(150ms);
            auto editor = Editor_session{restored, window};
            const auto got = editor.size();
            expect_true(got == want, std::format("a session without a size opened at {}x{}, the default is {}x{}", got.first, got.second, want.first, want.second));
        }
        tiny::hosts::clear_user_defaults();
        tiny::hosts::pump_main(20ms);
    });

    if (g_options.default_preset.empty()) return;

    Tests::add("user defaults: a new instance starts on the default preset; a session replaces it; a bad file is none", [&bundle] {
        tiny::hosts::clear_user_defaults();
        {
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
            expect_true(fresh.initialize(48000, 512, false), "AudioUnitInitialize failed");
            {
                auto engine = Engine{fresh, bundle, g_options.seed};
                engine.start();
                for (auto t = 0; t < 10; ++t) fresh.service();
                check_result(engine.stop(), "rendering from the default preset");
            }
            fresh.uninitialize();
            {
                auto other = Instance{bundle};
                expect_true(other.load(started), "restore failed");
                tiny::hosts::pump_main(150ms);
                const auto got = values(other), had = started_values;
                for (auto k = size_t{}; k < got.size(); ++k) {
                    expect_true(got[k] == had[k], std::format("param {} ({}): {} after a save and restore, saved {}", other.params[k].id, other.params[k].name, got[k], had[k]));
                }
                expect_true(tiny::hosts::find_record(other.save()) == tiny::hosts::find_record(started), "nor its document");
            }

            // A session replaces it whole.
            {
                auto restored = Instance{bundle};
                expect_true(restored.load(factory_state), "restore failed");
                tiny::hosts::pump_main(150ms);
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
        }
        tiny::hosts::clear_user_defaults();
        tiny::hosts::pump_main(20ms);
    });
}

} // namespace

auto main(int argc, char** argv) -> int
{
    g_options = tiny::hosts::parse_options(argc, argv);
    if (g_options.bundle.empty()) {
        std::printf("usage: auv2_host <Plugin.component> [--seed N] [--seconds S] [--fixtures DIR [--write-fixtures]]\n");
        return 2;
    }
    std::printf("auv2_host: %s, seed %u\n", g_options.bundle.c_str(), g_options.seed);
    tiny::hosts::gui_init();
    try {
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
        std::printf("auv2_host: %s\n", e.what());
        return 1;
    }
}
