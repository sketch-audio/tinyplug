// A fake MPC host. Loads the native build of an MPC plug-in (the .dylib inMusic's host_sim runs) and drives it the way
// the MPC does (inMusic's docs/host-contract.md): two opens, a prepare that nudges parameter 0, in-place float blocks of
// 32 frames up to the announced size, parameter writes from the audio thread between blocks and from the UI thread
// during one, chunks on the UI thread while process runs. One process per plug-in:
//
//     mpc_host <path/to/Plugin.dylib> [--seed N] [--seconds S]

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <audio_bench/audio_bench.hpp>

#include <mpc_vst2_abi.h>

#include "support.hpp"

namespace {

using namespace std::chrono_literals;
using audio_bench::Tests;
using audio_bench::expect_true;
using tiny::hosts::Random;

auto g_options = tiny::hosts::Options{};

constexpr auto mpc_rate = 44100.;
constexpr auto channels = size_t{2};

// MARK: - host

// What the plug-in can ask of the host, per instance (behind AEffect::user).
struct Host {
    VstTimeInfo time{}; // Audio thread only, as the MPC fills it.
    std::atomic<int> io_changed{};

    static auto callback(AEffect* effect, VstInt32 opcode, VstInt32, VstIntPtr, void*, float) -> VstIntPtr
    {
        auto* host = effect ? static_cast<Host*>(effect->user) : nullptr;
        switch (opcode) {
            case audioMasterVersion: return 2400;
            case audioMasterGetTime: return host ? reinterpret_cast<VstIntPtr>(&host->time) : 0;
            case audioMasterIOChanged:
                if (host) host->io_changed.fetch_add(1);
                return 1;
            default: return 0;
        }
    }
};

struct Plugin {
    using Main = AEffect* (*)(audioMasterCallback);
    tiny::hosts::Library library;
    Main main{};

    explicit Plugin(const std::string& path) : library{path}
    {
        main = reinterpret_cast<Main>(library.symbol("VSTPluginMain"));
        if (!main) throw std::runtime_error("VSTPluginMain missing");
    }
};

// MARK: - instance

class Instance {
public:

    Instance(const Plugin& plugin, Host& host) : _host{host}
    {
        effect = plugin.main(&Host::callback);
        if (!effect || effect->magic != kEffectMagic) throw std::runtime_error("VSTPluginMain returned no effect");
        effect->user = &host;
        dispatch(effOpen);
        dispatch(effOpen); // The MPC opens twice.
        for (auto i = VstInt32{}; i < effect->numParams; ++i) names.push_back(text(effGetParamName, i));
        instrument = (effect->flags & effFlagsIsSynth) != 0;
    }
    ~Instance()
    {
        dispatch(effMainsChanged, 0, 0);
        dispatch(effClose);
    }
    Instance(const Instance&) = delete;
    auto operator=(const Instance&) -> Instance& = delete;

    AEffect* effect{};
    std::vector<std::string> names{};
    bool instrument{};

    auto dispatch(VstInt32 opcode, VstInt32 index = 0, VstIntPtr value = 0, void* ptr = nullptr, float opt = 0) -> VstIntPtr
    {
        return effect->dispatcher(effect, opcode, index, value, ptr, opt);
    }
    auto text(VstInt32 opcode, VstInt32 index) -> std::string
    {
        char buffer[256]{};
        dispatch(opcode, index, 0, buffer);
        expect_true(std::strlen(buffer) < 64, std::format("opcode {} index {}: '{}' is too long for the MPC", opcode, index, buffer));
        return buffer;
    }
    auto get(VstInt32 index) const -> float { return effect->getParameter(effect, index); }
    auto set(VstInt32 index, float value) -> void { effect->setParameter(effect, index, value); }
    auto param(std::string_view name) const -> std::optional<VstInt32>
    {
        const auto it = std::ranges::find(names, name);
        return it == names.end() ? std::nullopt : std::optional{static_cast<VstInt32>(it - names.begin())};
    }

    // The MPC's prepare: suspend, rate and block size, resume, then the parameter-0 nudge. UI thread, audio stopped.
    auto prepare(double rate, VstInt32 announced, bool nudge = true) -> void
    {
        dispatch(effMainsChanged, 0, 0);
        dispatch(effSetSampleRate, 0, 0, nullptr, static_cast<float>(rate));
        dispatch(effSetBlockSize, 0, announced);
        dispatch(effMainsChanged, 0, 1);
        dispatch(effStartProcess);
        if (nudge && effect->numParams > 0) {
            const auto was = get(0);
            set(0, was < 0.5f ? 1.f : 0.f);
            set(0, was);
        }
    }

    auto save() -> std::vector<uint8_t>
    {
        void* data = nullptr;
        const auto size = dispatch(effGetChunk, 0, 0, &data);
        if (size <= 0 || !data) return {};
        const auto* bytes = static_cast<const uint8_t*>(data);
        return {bytes, bytes + size};
    }
    auto load(const std::vector<uint8_t>& bytes) -> bool
    {
        auto copy = bytes; // The host's buffer; the plug-in must not keep it.
        return dispatch(effSetChunk, 0, static_cast<VstIntPtr>(copy.size()), copy.data()) != 0;
    }

    // One block, in place, on the calling thread (the audio thread). Returns whether the output is finite.
    auto render(std::array<std::vector<float>, channels>& buffers, VstInt32 frames, int64_t position, bool playing) -> bool
    {
        _host.time = VstTimeInfo{};
        _host.time.samplePos = static_cast<double>(position);
        _host.time.sampleRate = mpc_rate;
        _host.time.tempo = 120;
        _host.time.ppqPos = static_cast<double>(position) / mpc_rate * 2.;
        _host.time.timeSigNumerator = 4;
        _host.time.timeSigDenominator = 4;
        _host.time.flags = kVstPpqPosValid | kVstTempoValid | kVstTimeSigValid | (playing ? kVstTransportPlaying : 0);
        auto pointers = std::array<float*, channels>{buffers[0].data(), buffers[1].data()};
        effect->processReplacing(effect, pointers.data(), pointers.data(), frames);
        for (const auto& buffer : buffers) {
            for (auto f = VstInt32{}; f < frames; ++f) if (!std::isfinite(buffer[static_cast<size_t>(f)])) return false;
        }
        return true;
    }

    auto send_midi(std::span<const VstMidiEvent> midi) -> void
    {
        struct Events { VstInt32 count; VstIntPtr reserved; std::array<VstEvent*, 16> events; };
        auto list = Events{static_cast<VstInt32>(std::min(midi.size(), size_t{16})), 0, {}};
        for (auto k = size_t{}; k < static_cast<size_t>(list.count); ++k) list.events[k] = reinterpret_cast<VstEvent*>(const_cast<VstMidiEvent*>(&midi[k]));
        dispatch(effProcessEvents, 0, 0, &list);
    }

private:

    Host& _host;
};

auto midi(uint8_t status, uint8_t d1, uint8_t d2, int32_t offset) -> VstMidiEvent
{
    auto event = VstMidiEvent{};
    event.type = kVstMidiType;
    event.byteSize = sizeof(VstMidiEvent);
    event.deltaFrames = offset;
    event.midiData[0] = static_cast<char>(status);
    event.midiData[1] = static_cast<char>(d1);
    event.midiData[2] = static_cast<char>(d2);
    return event;
}

// MARK: - audio engine

// The MPC's audio thread: blocks of 32 frames up to the announced size, in place, a moving transport, writes from
// the screen and knobs between blocks, notes for an instrument. Validates every block.
class Engine {
public:

    struct Result { long blocks{}, non_finite{}, allocations{}; };

    Engine(Instance& instance, uint32_t seed, VstInt32 announced) : _i{instance}, _random{seed}, _announced{announced}
    {
        for (auto& buffer : _buffers) buffer.resize(static_cast<size_t>(announced));
    }
    ~Engine() { stop(); }
    Engine(const Engine&) = delete;
    auto operator=(const Engine&) -> Engine& = delete;

    auto start() -> void
    {
        _running = true;
        _thread = std::thread{[this] { while (_running.load(std::memory_order_relaxed)) block(); }};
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
    VstInt32 _announced{};
    std::atomic<bool> _running{};
    std::thread _thread{};
    Result _result{};
    std::array<std::vector<float>, channels> _buffers{};
    int64_t _position{};
    std::vector<uint8_t> _held{};

    auto block() -> void
    {
        const auto frames = static_cast<VstInt32>(32 + _random.below(static_cast<uint32_t>(_announced - 31)));
        if (_i.effect->numParams > 0 && _random.chance(0.3)) {
            const auto index = static_cast<VstInt32>(_random.below(static_cast<uint32_t>(_i.effect->numParams)));
            _i.set(index, static_cast<float>(_random.real(0, 1)));
        }
        if (_i.instrument) {
            auto events = std::vector<VstMidiEvent>{};
            if (!_held.empty() && _random.chance(0.3)) {
                events.push_back(midi(0x80, _held.back(), 0, static_cast<int32_t>(_random.below(static_cast<uint32_t>(frames)))));
                _held.pop_back();
            }
            if (_held.size() < 6 && _random.chance(0.3)) {
                const auto note = static_cast<uint8_t>(36 + _random.below(48));
                events.push_back(midi(0x90, note, static_cast<uint8_t>(1 + _random.below(127)), static_cast<int32_t>(_random.below(static_cast<uint32_t>(frames)))));
                _held.push_back(note);
            }
            std::ranges::sort(events, {}, &VstMidiEvent::deltaFrames);
            if (!events.empty()) _i.send_midi(events);
        }
        for (auto& buffer : _buffers) {
            for (auto f = VstInt32{}; f < frames; ++f) buffer[static_cast<size_t>(f)] = _i.instrument ? 0.f : static_cast<float>(_random.real(-0.5, 0.5));
        }
        const auto before = tiny::hosts::trapped_allocations();
        auto finite = true;
        {
            const auto scope = tiny::hosts::Trap_scope{};
            finite = _i.render(_buffers, frames, _position, true);
        }
        _result.allocations += tiny::hosts::trapped_allocations() - before;
        _result.non_finite += finite ? 0 : 1;
        _result.blocks += 1;
        _position += frames;
    }
};

auto check_result(const Engine::Result& r, const char* when) -> void
{
    expect_true(r.non_finite == 0, std::format("{}: {} blocks wrote NaN or inf", when, r.non_finite));
    expect_true(r.allocations == 0, std::format("{}: {} allocations on the audio thread in {} blocks", when, r.allocations, r.blocks));
}

auto first_difference(const std::vector<float>& a, const std::vector<float>& b) -> std::string
{
    if (a.size() != b.size()) return std::format("lengths {} and {}", a.size(), b.size());
    for (auto i = size_t{}; i < a.size(); ++i) {
        if (a[i] != b[i]) return std::format("first at sample {}: {} vs {}", i, a[i], b[i]);
    }
    return "none";
}

// A fixed render, on the calling thread: seeded input (or notes), blocks of seeded sizes. `between` runs before each
// block, as the MPC's writes between blocks.
template<typename Between>
auto fixed_render(Instance& i, uint32_t seed, int blocks, Between&& between) -> std::vector<float>
{
    auto random = Random{seed};
    auto buffers = std::array<std::vector<float>, channels>{std::vector<float>(512), std::vector<float>(512)};
    auto out = std::vector<float>{};
    auto position = int64_t{};
    for (auto b = 0; b < blocks; ++b) {
        between(b);
        const auto frames = static_cast<VstInt32>(32 + random.below(481));
        if (i.instrument && b % 8 == 0) {
            const auto note = static_cast<uint8_t>(48 + random.below(24));
            const auto events = std::array{midi(0x90, note, 100, static_cast<int32_t>(random.below(static_cast<uint32_t>(frames))))};
            i.send_midi(events);
        }
        for (auto& buffer : buffers) {
            for (auto f = VstInt32{}; f < frames; ++f) buffer[static_cast<size_t>(f)] = i.instrument ? 0.f : static_cast<float>(random.real(-0.5, 0.5));
        }
        expect_true(i.render(buffers, frames, position, true), "non-finite output");
        out.insert(out.end(), buffers[0].begin(), buffers[0].begin() + frames);
        position += frames;
    }
    return out;
}

// MARK: - bounces

// Reproducible renders against the AutomationDemo's Phase Out probe (a sine whose frequency follows Value, with a
// phase that never forgets). The MPC says nothing at a locate, so only a prepare is a fresh start: a take made right
// after one, after any history, must equal a fresh instance's. Value is written before each block, as the MPC
// plays automation; its first value must land with the restart, not glide in from a stale one.
class Bouncer {
public:

    static constexpr auto length = int64_t{22050};

    explicit Bouncer(Instance& instance) : _i{instance}
    {
        _value = instance.param("Value");
        _phase_out = instance.param("Phase Out");
        for (auto& buffer : _buffers) buffer.resize(512);
    }

    auto probed() const -> bool { return _value && _phase_out; }

    static auto lane(int64_t position) -> float
    {
        return static_cast<float>(0.5 + 0.4 * std::sin(2. * 3.141592653589793 * static_cast<double>(std::max<int64_t>(position, 0)) / 11025.));
    }

    // Played for a while from `parked`, Value left at `stale`.
    auto history(int64_t parked, float stale) -> void
    {
        _i.set(*_phase_out, 1.f);
        _i.set(*_value, stale);
        for (auto b = 0; b < 6; ++b) {
            (void)_i.render(_buffers, 512, parked, true);
            parked += 512;
        }
    }

    // A prepare, then a render from `start` with the lane written before every block.
    auto bounce(int64_t start, VstInt32 frames, VstInt32 announced) -> std::vector<float>
    {
        _i.set(*_phase_out, 1.f);
        _i.set(*_value, lane(start)); // Where the automation sits when the user presses play.
        _i.prepare(mpc_rate, announced);
        auto out = std::vector<float>{};
        for (auto position = start; position < start + length; position += frames) {
            _i.set(*_value, lane(position));
            (void)_i.render(_buffers, frames, position, true);
            out.insert(out.end(), _buffers[0].begin(), _buffers[0].begin() + frames);
        }
        return out;
    }

private:

    Instance& _i;
    std::optional<VstInt32> _value{}, _phase_out{};
    std::array<std::vector<float>, channels> _buffers{};
};

auto add_bounce_scenarios(const Plugin& plugin) -> void
{
    {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        if (!Bouncer{instance}.probed()) return;
    }
    struct Profile { const char* name; int64_t start; VstInt32 frames; VstInt32 announced; };
    for (const auto& profile : {Profile{"from the origin", 0, 128, 128}, Profile{"midstream", 44100, 384, 512}, Profile{"midstream, small blocks", 88200, 32, 512}}) {
        Tests::add(std::format("bounce: {}: takes after different histories are identical, and equal a fresh instance", profile.name), [&plugin, profile] {
            auto a = std::vector<float>{}, b = std::vector<float>{}, reference = std::vector<float>{};
            {
                auto host = Host{};
                auto instance = Instance{plugin, host};
                instance.prepare(mpc_rate, 512);
                auto bouncer = Bouncer{instance};
                bouncer.history(123456, 0.1f);
                a = bouncer.bounce(profile.start, profile.frames, profile.announced);
                bouncer.history(987654, 0.9f);
                b = bouncer.bounce(profile.start, profile.frames, profile.announced);
            }
            {
                auto host = Host{};
                auto instance = Instance{plugin, host};
                reference = Bouncer{instance}.bounce(profile.start, profile.frames, profile.announced);
            }
            expect_true(a == b, std::format("takes differ: {}", first_difference(a, b)));
            expect_true(a == reference, std::format("a take differs from a fresh instance: {}", first_difference(a, reference)));
        });
    }
}

// MARK: - scenarios

auto add_scenarios(const Plugin& plugin) -> void
{
    Tests::add("lifecycle: scan-style create and destroy, never prepared", [&plugin] {
        for (auto n = 0; n < 5; ++n) {
            auto host = Host{};
            auto instance = Instance{plugin, host};
            expect_true(instance.effect->numOutputs > 0, "no outputs: the MPC never lists it");
        }
    });

    Tests::add("lifecycle: the MPC's load, then prepares, blocks of 32 up to the announced size", [&plugin] {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        expect_true(instance.dispatch(effGetProgram) == 0 || instance.effect->numPrograms > 0, "no program 0");
        instance.dispatch(effSetProgram, 0, 0); // The MPC selects program 0 after a load.
        for (auto cycle = 0; cycle < 8; ++cycle) {
            const auto announced = std::array{128, 256, 512}[static_cast<size_t>(cycle) % 3];
            instance.prepare(cycle == 5 ? 48000. : mpc_rate, announced); // One rate change, which configures.
            auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(cycle), announced};
            engine.start();
            std::this_thread::sleep_for(20ms);
            check_result(engine.stop(), "processing");
            instance.dispatch(effStopProcess);
        }
    });

    Tests::add("params: the nudge, and any write that comes straight back, change nothing", [&plugin] {
        if (std::getenv("TINY_MPC_HOST_TIMING_DEPENDENT")) { // Output that follows a worker's replies can't be compared.
            std::printf("  timing-dependent output; nothing to compare\n");
            return;
        }
        auto plain = std::vector<float>{}, nudged = std::vector<float>{};
        {
            auto host = Host{};
            auto instance = Instance{plugin, host};
            instance.prepare(mpc_rate, 512, false);
            plain = fixed_render(instance, g_options.seed, 200, [](int) {});
        }
        {
            auto host = Host{};
            auto instance = Instance{plugin, host};
            instance.prepare(mpc_rate, 512, true);
            auto random = Random{g_options.seed + 1};
            nudged = fixed_render(instance, g_options.seed, 200, [&](int) {
                for (auto k = random.below(4); k > 0 && instance.effect->numParams > 0; --k) {
                    const auto index = static_cast<VstInt32>(random.below(static_cast<uint32_t>(instance.effect->numParams)));
                    const auto was = instance.get(index);
                    instance.set(index, static_cast<float>(random.real(0, 1)));
                    instance.set(index, was);
                }
            });
        }
        expect_true(plain == nudged, std::format("writes that came back changed the output: {}", first_difference(plain, nudged)));
    });

    Tests::add("params: displayed text re-parses to the same text, values read back", [&plugin] {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        for (auto index = VstInt32{}; index < instance.effect->numParams; ++index) {
            for (auto k = 0; k <= 20; ++k) {
                const auto value = static_cast<float>(k) / 20.f;
                instance.set(index, value);
                expect_true(std::abs(instance.get(index) - value) < 1e-6f, std::format("{}: set {} reads {}", instance.names[static_cast<size_t>(index)], value, instance.get(index)));
                auto text = instance.text(effGetParamDisplay, index);
                if (instance.dispatch(effString2Parameter, index, 0, text.data()) == 0) continue;
                const auto again = instance.text(effGetParamDisplay, index);
                expect_true(text == again, std::format("{}: '{}' re-parsed as '{}'", instance.names[static_cast<size_t>(index)], text, again));
            }
        }
    });

    Tests::add("programs: each loads and is reported, names fit", [&plugin] {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        for (auto p = VstInt32{}; p < instance.effect->numPrograms; ++p) {
            char name[64]{};
            expect_true(instance.dispatch(effGetProgramNameIndexed, p, 0, name) == 1, std::format("program {} has no name", p));
            expect_true(std::strlen(name) > 0 && std::strlen(name) <= kVstMaxProgNameLen, std::format("program {} name '{}'", p, name));
            instance.dispatch(effSetProgram, 0, p);
            expect_true(instance.dispatch(effGetProgram) == p, std::format("program {} not reported after selecting it", p));
        }
    });

    Tests::add("state: save, load, save is identical, idle and while processing", [&plugin] {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        auto random = Random{g_options.seed};
        for (auto index = VstInt32{}; index < instance.effect->numParams; ++index) instance.set(index, static_cast<float>(random.real(0, 1)));
        const auto first = instance.save();
        expect_true(!first.empty(), "empty chunk");
        expect_true(instance.load(first), "load failed");
        expect_true(instance.save() == first, "chunk changed across a load");
        instance.prepare(mpc_rate, 512);
        auto engine = Engine{instance, g_options.seed, 512};
        engine.start();
        for (auto n = 0; n < 20; ++n) {
            expect_true(instance.load(first), "load while processing failed");
            std::this_thread::sleep_for(1ms);
        }
        check_result(engine.stop(), "processing");
        expect_true(instance.load(first), "load");
        expect_true(instance.save() == first, "chunk changed across loads while processing");
    });

    Tests::add("state: truncated and corrupted chunks never crash, and a good one restores", [&plugin] {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        auto random = Random{g_options.seed};
        const auto good = instance.save();
        for (auto size = size_t{}; size < good.size(); ++size) (void)instance.load({good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size)});
        for (auto n = 0; n < 200; ++n) {
            auto bad = good;
            for (auto flips = 1 + random.below(4); flips > 0; --flips) bad[random.below(static_cast<uint32_t>(bad.size()))] ^= static_cast<uint8_t>(1 + random.below(255));
            (void)instance.load(bad);
        }
        for (auto n = 0; n < 50; ++n) {
            auto junk = std::vector<uint8_t>(random.below(256));
            for (auto& b : junk) b = static_cast<uint8_t>(random.below(256));
            (void)instance.load(junk);
        }
        expect_true(instance.load(good), "a good chunk after bad ones must load");
        expect_true(instance.save() == good, "a good chunk after bad ones must restore the state exactly");
    });

    // The TSan target: the audio thread busy while the UI thread writes, loads, saves, queries and re-prepares.
    Tests::add("chaos: processing while the UI thread writes, loads, saves, queries and re-prepares", [&plugin] {
        auto host = Host{};
        auto instance = Instance{plugin, host};
        auto random = Random{g_options.seed};
        auto chunks = std::vector<std::vector<uint8_t>>{instance.save()};
        auto announced = VstInt32{512};
        instance.prepare(mpc_rate, announced);
        auto engine = std::make_unique<Engine>(instance, g_options.seed, announced);
        engine->start();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(g_options.chaos_seconds);
        auto loads = 0, saves = 0, prepares = 0;
        auto blocks = long{};
        while (std::chrono::steady_clock::now() < deadline) {
            switch (random.below(7)) {
                case 0: chunks.push_back(instance.save()); ++saves; break;
                case 1: (void)instance.load(chunks[random.below(static_cast<uint32_t>(chunks.size()))]); ++loads; break;
                case 2:
                    for (auto index = VstInt32{}; index < instance.effect->numParams; ++index) {
                        (void)instance.get(index);
                        (void)instance.text(effGetParamDisplay, index);
                    }
                    (void)instance.dispatch(effGetTailSize);
                    break;
                case 3:
                    if (instance.effect->numParams > 0) instance.set(static_cast<VstInt32>(random.below(static_cast<uint32_t>(instance.effect->numParams))), static_cast<float>(random.real(0, 1)));
                    break;
                case 4:
                    if (instance.effect->numPrograms > 1 && random.chance(0.2)) instance.dispatch(effSetProgram, 0, random.below(static_cast<uint32_t>(instance.effect->numPrograms)));
                    break;
                case 5:
                    if (random.chance(0.1)) { // The MPC stops the audio around a prepare.
                        const auto r = engine->stop();
                        check_result(r, "processing");
                        blocks += r.blocks;
                        instance.dispatch(effStopProcess);
                        announced = std::array{128, 256, 512}[random.below(3)];
                        instance.prepare(mpc_rate, announced);
                        engine = std::make_unique<Engine>(instance, g_options.seed + static_cast<uint32_t>(++prepares), announced);
                        engine->start();
                    }
                    break;
                default: std::this_thread::sleep_for(200us); break;
            }
        }
        const auto last = engine->stop();
        check_result(last, "processing");
        blocks += last.blocks;
        std::printf("  chaos: %ld blocks, %d loads, %d saves, %d prepares, %d latency changes\n", blocks, loads, saves, prepares, host.io_changed.load());
    });

    Tests::add("teardown: closed straight after a burst of activity", [&plugin] {
        for (auto n = 0; n < 10; ++n) {
            auto host = Host{};
            auto instance = Instance{plugin, host};
            const auto chunk = instance.save();
            instance.prepare(mpc_rate, 256);
            auto engine = Engine{instance, g_options.seed + static_cast<uint32_t>(n), 256};
            engine.start();
            for (auto k = 0; k < 5; ++k) (void)instance.load(chunk);
            check_result(engine.stop(), "processing");
        }
    });
}

} // namespace

auto main(int argc, char** argv) -> int
{
    g_options = tiny::hosts::parse_options(argc, argv);
    if (g_options.bundle.empty()) {
        std::printf("usage: mpc_host <Plugin.dylib> [--seed N] [--seconds S]\n");
        return 2;
    }
    std::printf("mpc_host: %s, seed %u\n", g_options.bundle.c_str(), g_options.seed);
    try {
        const auto plugin = Plugin{g_options.bundle};
        add_scenarios(plugin);
        add_bounce_scenarios(plugin);
        return audio_bench::Tests::run_all() == 0 ? 0 : 1;
    }
    catch (const std::exception& e) {
        std::printf("mpc_host: %s\n", e.what());
        return 1;
    }
}
