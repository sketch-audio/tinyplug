#include "parameters.hpp"

#include <cassert>
#include <cmath>
#include <string>
#include <cstring>
#include <algorithm>
#include <cstddef>

#include "AAX_CBinaryTaperDelegate.h"
#include "AAX_CBinaryDisplayDelegate.h"
#include "AAX_CStateTaperDelegate.h"
#include "AAX_TransportTypes.h"

#include <tinyplug/user_defaults.hpp>

#include "adapters.hpp"
#include "chunk_writer.hpp"
#include "display_delegate.hpp"
#include "taper_delegate.hpp"

namespace tiny::aax {

// MARK: - EffectInit

AAX_Result Parameters::EffectInit()
{
    using namespace params;

    const auto order = User_params::presentation_order();
    const auto aax_ids = tree_to_aax_ids(User_params::param_tree());
    assert(order.size() == aax_ids.size() && "AAX IDs must have same size as param specs.");

    for (size_t i = 0; i < order.size(); ++i) {
        const auto& param = User_params::param_spec(order[i]);
        const auto& aax_id = aax_ids[i];

        std::visit(Inline_visitor{
            [&](const params::Semantics::Bool& b) {
                auto aax_param = std::unique_ptr<AAX_IParameter>(new AAX_CParameter<bool>(
                    aax_id.c_str(),
                    AAX_CString(param.name.c_str()),
                    b.def_val,
                    AAX_CBinaryTaperDelegate<bool>(),
                    Semantics_display_delegate<bool>(param.semantics),
                    param.policy == params::Policy::Automation
                ));
                if (!param.short_name.empty()) {
                    aax_param->AddShortenedName(param.short_name.c_str());
                }
                aax_param->SetNumberOfSteps(2);
                aax_param->SetType(AAX_eParameterType_Discrete);
                mParameterManager.AddParameter(aax_param.release());
            },
            [&](const params::Semantics::List& l) {
                const auto num_items = static_cast<int32_t>(l.items.size());
                auto aax_param = std::unique_ptr<AAX_IParameter>(new AAX_CParameter<int32_t>(
                    aax_id.c_str(),
                    AAX_CString(param.name.c_str()),
                    static_cast<int32_t>(l.def_val),
                    AAX_CStateTaperDelegate<int32_t>(0, num_items - 1),
                    Semantics_display_delegate<int32_t>(param.semantics),
                    param.policy == params::Policy::Automation
                ));
                if (!param.short_name.empty()) {
                    aax_param->AddShortenedName(param.short_name.c_str());
                }
                // AAX validator reports errors for parameters with more than 2048 steps.
                // See: https://dev.avid.com/MP_DeveloperForumSupport?filterId=a9T310000004FCnEAM#!/feedtype=SINGLE_QUESTION_DETAIL&dc=Developer_Community_Q_A&criteria=ALLQUESTIONS&id=9065A000000oScuQAE
                const auto steps = std::min(num_items, 2048);
                aax_param->SetNumberOfSteps(static_cast<uint32_t>(steps));
                aax_param->SetType(AAX_eParameterType_Discrete);
                mParameterManager.AddParameter(aax_param.release());
            },
            [&](const params::Semantics::Int& i) {
                auto aax_param = std::unique_ptr<AAX_IParameter>(new AAX_CParameter<int32_t>(
                    aax_id.c_str(),
                    AAX_CString(param.name.c_str()),
                    i.def_val,
                    AAX_CStateTaperDelegate<int32_t>(i.min_val, i.max_val),
                    Semantics_display_delegate<int32_t>(param.semantics),
                    param.policy == params::Policy::Automation
                ));
                if (!param.short_name.empty()) {
                    aax_param->AddShortenedName(param.short_name.c_str());
                }
                // AAX validator reports errors for parameters with more than 2048 steps.
                // See: https://dev.avid.com/MP_DeveloperForumSupport?filterId=a9T310000004FCnEAM#!/feedtype=SINGLE_QUESTION_DETAIL&dc=Developer_Community_Q_A&criteria=ALLQUESTIONS&id=9065A000000oScuQAE
                const auto steps = std::min(i.max_val - i.min_val + 1, 2048);
                assert(steps >= 0 && "params::Semantics::Int must have max_val >= min_val."); // Otherwise we're gonna have an issue with the cast.
                aax_param->SetNumberOfSteps(static_cast<uint32_t>(steps));
                aax_param->SetType(AAX_eParameterType_Discrete);
                mParameterManager.AddParameter(aax_param.release());
            },
            [&](const params::Semantics::Fixed& f) {
                using TaperDelegate = Fixed_semanticsTaperDelegate<double>;
                auto aax_param = std::unique_ptr<AAX_IParameter>(new AAX_CParameter<double>(
                    aax_id.c_str(),
                    AAX_CString(param.name.c_str()),
                    f.def_val,
                    TaperDelegate(f),
                    Semantics_display_delegate<double>(param.semantics),
                    param.policy == params::Policy::Automation
                ));
                if (!param.short_name.empty()) {
                    aax_param->AddShortenedName(param.short_name.c_str());
                }
                // AAX validator reports errors for parameters with more than 2048 steps.
                // See: https://dev.avid.com/MP_DeveloperForumSupport?filterId=a9T310000004FCnEAM#!/feedtype=SINGLE_QUESTION_DETAIL&dc=Developer_Community_Q_A&criteria=ALLQUESTIONS&id=9065A000000oScuQAE
                const auto steps_raw = (f.max_val - f.min_val) / f.step_size + 1;
                const auto steps = std::min(steps_raw, 2048.);
                assert(steps >= 0 && "params::Semantics::Fixed must have max_val >= min_val."); // Otherwise we're gonna have an issue with the cast.
                aax_param->SetNumberOfSteps(static_cast<uint32_t>(steps)); // Step count here is number of values.
                aax_param->SetType(AAX_eParameterType_Continuous);
                mParameterManager.AddParameter(aax_param.release());
            },
            [&](const params::Semantics::Real& r) {
                using TaperDelegate = Real_semanticsTaperDelegate<double>;
                auto aax_param = std::unique_ptr<AAX_IParameter>(new AAX_CParameter<double>(
                    aax_id.c_str(),
                    AAX_CString(param.name.c_str()),
                    r.def_val,
                    TaperDelegate(r), // So we can use our own control adapter.
                    Semantics_display_delegate<double>(param.semantics),
                    param.policy == params::Policy::Automation
                ));
                if (!param.short_name.empty()) {
                    aax_param->AddShortenedName(param.short_name.c_str());
                }
                aax_param->SetNumberOfSteps(2048); // Most steps that will pass validation.
                aax_param->SetType(AAX_eParameterType_Continuous);
                mParameterManager.AddParameter(aax_param.release());
            },
        }, param.semantics);
    }

    // Pro Tools master bypass. It packs into the coefficient segments as a
    // pseudo-parameter at `bypass_address`, so the algorithm receives it exactly like
    // any other value and Host_bypass lives beside the kernel.
    const auto bypass_id = AAX_CString{cDefaultMasterBypassID};
    auto bypass_param = std::unique_ptr<AAX_IParameter>(new AAX_CParameter<bool>(
        bypass_id.CString(),
        AAX_CString{"Bypass"},
        false,
        AAX_CBinaryTaperDelegate<bool>(),
        AAX_CBinaryDisplayDelegate<bool>("Bypass", "On"),
        true
    ));
    bypass_param->AddShortenedName("Bypass");
    bypass_param->SetNumberOfSteps(2);
    bypass_param->SetType(AAX_eParameterType_Discrete);
    mParameterManager.AddParameter(bypass_param.release());

    _start_from_user_defaults(); // Before the first coefficients, reset and chunk call.

    // Everything is dirty at startup so the first GenerateCoefficients hands the
    // algorithm a complete initial state.
    _segment_dirty.fill(true);
    _runtime_dirty.store(true, std::memory_order_release);

    _main_thread = std::this_thread::get_id();

#if TINY_HAS_WORKER
    // The algorithm reads its own rate from the AddSampleRate context field; this is the
    // data model's separate copy, for the worker only.
    auto sample_rate = AAX_CSampleRate{};
    Controller()->GetSampleRate(&sample_rate);
    _worker_runner.start(sample_rate);
#endif

    _mirror_params(); // A save may come from any thread before a parameter moves.
    return AAX_SUCCESS;
}

// MARK: - coefficient packets

auto Parameters::_mark_dirty(uint32_t address) -> void
{
    const auto segment = segment_of(address);
    if (segment < num_segments) {
        _segment_dirty[segment] = true;
    }
}

auto Parameters::_plain_value(uint32_t address) const -> double
{
    const auto* aax_param = address == bypass_address
        ? mParameterManager.GetParameterByID(cDefaultMasterBypassID)
        : get_aax_param(&mParameterManager, address);

    if (aax_param == nullptr) return 0.;

    // Only the getter matching the parameter's own storage type returns true, so this
    // reads the exact stored value with no round trip through normalized space. Our
    // taper delegates make the stored value plain space for every semantic.
    auto d_value = double{};
    auto i_value = int32_t{};
    auto b_value = bool{};
    if (aax_param->GetValueAsDouble(&d_value)) return d_value;
    if (aax_param->GetValueAsInt32(&i_value)) return static_cast<double>(i_value);
    if (aax_param->GetValueAsBool(&b_value)) return b_value ? 1. : 0.;

    assert(false && "Unexpected parameter value type.");
    return 0.;
}

auto Parameters::_fill_segment(size_t segment) -> void
{
    auto& out = _segments[segment];
    out.seq = _seq++;

    const auto base = segment * coefs_per_segment;
    for (auto i = size_t{}; i < coefs_per_segment; ++i) {
        const auto address = base + i;
        out.value[i] = address < num_coefs ? _plain_value(static_cast<uint32_t>(address)) : 0.;
    }
}

auto Parameters::_post_segment(size_t segment) -> void
{
    _fill_segment(segment);
    Controller()->PostPacket(coef_field(segment), &_segments[segment], sizeof(Coef_segment));
}

auto Parameters::_post_runtime() -> void
{
    Controller()->PostPacket(field_runtime, &_runtime, sizeof(_runtime));
}

AAX_Result Parameters::UpdateParameterNormalizedValue(AAX_CParamID iParamID, double aValue, AAX_EUpdateSource inSource)
{
    const auto result = Super::UpdateParameterNormalizedValue(iParamID, aValue, inSource);
    if (result != AAX_SUCCESS) return result;

    if (const auto tiny_id = aax_id_to_tiny(iParamID); tiny_id && *tiny_id < num_params) {
        _mark_dirty(*tiny_id);
        _knob_mirror[*tiny_id].store(aValue, std::memory_order_relaxed);
        _param_revision.fetch_add(1, std::memory_order_release);
    }
    else if (std::strcmp(iParamID, cDefaultMasterBypassID) == 0) {
        _mark_dirty(bypass_address);
        _knob_mirror[num_params].store(aValue, std::memory_order_relaxed);
        _param_revision.fetch_add(1, std::memory_order_release);
    }

    return AAX_SUCCESS;
}

AAX_Result Parameters::GenerateCoefficients()
{
    // The host timestamps every packet posted inside this method with the automation
    // breakpoint's timeline position, then splits render buffers (down to 32 samples
    // on Native) so the algorithm sees it at the right sample. That is the whole
    // reason to be decoupled — don't post from anywhere else.
    if (_runtime_dirty.exchange(false, std::memory_order_acq_rel)) {
        _post_runtime();
    }

    for (auto segment = size_t{}; segment < num_segments; ++segment) {
        if (!_segment_dirty[segment]) continue;
        _segment_dirty[segment] = false;
        _post_segment(segment);
    }

    return AAX_SUCCESS;
}

// The host calls this for every private data block whenever it (re)initialises the
// algorithm, including the reset Pro Tools issues at each edge of an offline bounce.
//
// This is the whole reset-time channel: the algorithm's private data has just been wiped,
// so it rebuilds from what we write here. Values come from the parameter manager rather
// than from `_segments`, so the snapshot is current even if a change has not been posted
// yet — the staleness that a data port cannot avoid. `seq` is carried across so the
// algorithm's shadow stays in step and the next posted packet still diffs correctly.
AAX_Result Parameters::ResetFieldData(AAX_CFieldIndex iFieldIndex, void* oData, uint32_t iDataSize) const
{
    if (iFieldIndex == field_reset_state) {
        if (oData == nullptr || iDataSize != sizeof(Reset_state)) {
            return AAX_ERROR_INVALID_FIELD_INDEX;
        }

        auto out = Reset_state{};
        out.runtime = _runtime;

        for (auto segment = size_t{}; segment < num_segments; ++segment) {
            auto& seg = out.coefs[segment];
            seg.seq = _segments[segment].seq;

            const auto base = segment * coefs_per_segment;
            for (auto i = size_t{}; i < coefs_per_segment; ++i) {
                const auto address = base + i;
                seg.value[i] = address < num_coefs ? _plain_value(static_cast<uint32_t>(address)) : 0.;
            }
        }

#if TINY_HAS_STATE
        {
            const auto lock = std::lock_guard{_state_mutex};
            const auto& side = _state_link.side();
            out.state = State_seed{.value = side.sent(), .applied = side.sent_at(), .gen = side.generation()};
        }
#endif

        std::memcpy(oData, &out, sizeof(out));
        return AAX_SUCCESS;
    }

    return Super::ResetFieldData(iFieldIndex, oData, iDataSize);
}

AAX_Result Parameters::TimerWakeup()
{
    // Notifications (offline mode, transport state, accepted latency) change the
    // runtime packet without touching a parameter, so nothing would otherwise call
    // GenerateCoefficients. Posting from here is only a problem for unbuffered ports
    // (PTSW-187216); the runtime port is buffered, which is the documented workaround.
    if (_runtime_dirty.exchange(false, std::memory_order_acq_rel)) {
        _post_runtime();
    }

    // A load that arrived off main.
    if (const auto load = _pending.take()) {
        _apply_chunk((*load)->chunk());
    }

    return Super::TimerWakeup();
}

// MARK: - custom data (Direct Data bridge)

#if TINY_HAS_STATE
auto Parameters::_setup_state() -> void
{
    state::connect_remote(_state_link, [this](std::span<const std::byte> bytes, uint32_t seq) {
        const auto lock = std::lock_guard{_state_out_mutex};
        if (_state_out_full || bytes.size() > _state_out.size()) return false; // Direct Data has not taken the last one.
        std::memcpy(_state_out.data(), bytes.data(), bytes.size());
        _state_out_header = State_edit_header{.bytes = static_cast<uint32_t>(bytes.size()), .seq = seq};
        _state_out_full = true;
        return true;
    }, _state_inbox);
    _state_link.bind(_undo_history);
}

// A host load. The algorithm did not see it, so the whole document goes out as the next patch,
// replacing any edit still waiting in the outbox.
auto Parameters::_load_state(std::span<const std::byte> record) -> void
{
    const auto doc = state::decode_record_or_default<State_model>(record);

    const auto lock = std::lock_guard{_state_mutex};
    {
        const auto out_lock = std::lock_guard{_state_out_mutex};
        _state_out_full = false;
    }
    _state_link.load(doc, state::Editor_link<State_model>::Resend::Yes);
    _state_link.flush();
}
#endif

AAX_Result Parameters::SetCustomData(AAX_CTypeID iDataBlockID, uint32_t inDataSize, const void* iData)
{
#if TINY_HAS_STATE
    if (iDataBlockID == custom_data_state_snapshot && iData != nullptr) {
        if (inDataSize != sizeof(State_snapshot_frame)) return AAX_ERROR_INVALID_ARGUMENT;
        auto gen = uint32_t{};
        std::memcpy(&gen, iData, sizeof(gen));
        const auto* bytes = static_cast<const std::byte*>(iData) + offsetof(State_snapshot_frame, bytes);
        state::post_snapshot<State_model>(_state_inbox, {bytes, state::snapshot_bytes<State_model>}, gen);
        return AAX_SUCCESS;
    }
#endif
#if TINY_HAS_BLOCKS
    if (iDataBlockID == custom_data_block && iData != nullptr) {
        if (inDataSize < sizeof(Block_header)) return AAX_ERROR_INVALID_ARGUMENT;
        auto header = Block_header{};
        std::memcpy(&header, iData, sizeof(header));
        if (inDataSize - sizeof(header) < header.frame_bytes) return AAX_ERROR_INVALID_ARGUMENT;

        const auto* bytes = static_cast<const unsigned char*>(iData) + sizeof(header);
        blocks::for_each_address<models::Resolved::Blocks>([&](auto i) {
            using Frame = blocks::Frame_at<models::Resolved::Blocks, decltype(i)::value>;
            if (header.address != decltype(i)::value || header.frame_bytes != sizeof(Frame)) return;
            auto frame = Frame{};
            std::memcpy(&frame, bytes, sizeof(Frame));
            _block_mailbox.post(i, frame);
        });
        return AAX_SUCCESS;
    }
#endif
    if (iDataBlockID != custom_data_return || iData == nullptr) {
        return Super::SetCustomData(iDataBlockID, inDataSize, iData);
    }
    if (inDataSize < sizeof(Return_block)) return AAX_ERROR_INVALID_ARGUMENT;

    auto block = Return_block{};
    std::memcpy(&block, iData, sizeof(block));

    const auto* payload = static_cast<const unsigned char*>(iData) + sizeof(block);
    if (inDataSize - sizeof(block) < block.payload_bytes) return AAX_ERROR_INVALID_ARGUMENT;

    switch (static_cast<Ring_kind>(block.kind)) {
        case Ring_kind::Meter: {
#if TINY_HAS_METERS
            if (block.payload_bytes != sizeof(Ring_meter)) break;
            auto meter = Ring_meter{};
            std::memcpy(&meter, payload, sizeof(meter));
            if (meter.address < num_meters) {
                _mailbox.post(meter.address, static_cast<float>(meter.value));
            }
#endif
            break;
        }
        case Ring_kind::Propose_latency: {
            if (block.payload_bytes != sizeof(Ring_latency)) break;
            auto latency = Ring_latency{};
            std::memcpy(&latency, payload, sizeof(latency));
            // In AAX the host owns latency: propose, then read back what it accepted
            // when the notification arrives.
            Controller()->SetSignalLatency(static_cast<int32_t>(latency.samples));
            _pending_latency.store(true, std::memory_order_release);
            break;
        }
        case Ring_kind::Worker_from_processor: {
#if TINY_HAS_WORKER
            using From_processor = typename User_work::From_processor;
            if constexpr (!std::is_same_v<From_processor, std::monostate>) {
                if (block.payload_bytes != sizeof(From_processor)) break;
                auto msg = From_processor{};
                std::memcpy(&msg, payload, sizeof(msg));
                [[maybe_unused]] const auto pushed = _worker_from_proc.push(msg);
                assert(pushed && "Push to worker queue failed! Increase queue size.");
            }
#endif
            break;
        }
        case Ring_kind::Worker_to_processor:
        case Ring_kind::Editor_note:
        default:
            break;
    }

    return AAX_SUCCESS;
}

AAX_Result Parameters::GetCustomData(AAX_CTypeID iDataBlockID, uint32_t inDataSize, void* oData, uint32_t* oDataWritten) const
{
#if TINY_HAS_STATE
    if (iDataBlockID == custom_data_state_edit) {
        if (oDataWritten != nullptr) *oDataWritten = 0;
        const auto lock = std::lock_guard{_state_out_mutex};
        if (!_state_out_full) return AAX_SUCCESS;

        const auto total = sizeof(State_edit_header) + _state_out_header.bytes;
        if (oData == nullptr || inDataSize < total) return AAX_ERROR_INVALID_ARGUMENT;

        auto* out = static_cast<unsigned char*>(oData);
        std::memcpy(out, &_state_out_header, sizeof(State_edit_header));
        std::memcpy(out + sizeof(State_edit_header), _state_out.data(), _state_out_header.bytes);
        if (oDataWritten != nullptr) *oDataWritten = static_cast<uint32_t>(total);
        _state_out_full = false;
        return AAX_SUCCESS;
    }
#endif
#if TINY_HAS_NOTES_IN
    if (iDataBlockID == custom_data_editor_note) {
        if (oDataWritten != nullptr) *oDataWritten = 0;
        if (oData == nullptr || inDataSize < sizeof(midi::Performance)) return AAX_ERROR_INVALID_ARGUMENT;
        auto event = midi::Performance{};
        if (!_editor_notes.pop(event)) return AAX_SUCCESS; // Nothing pending.
        std::memcpy(oData, &event, sizeof(event));
        if (oDataWritten != nullptr) *oDataWritten = static_cast<uint32_t>(sizeof(event));
        return AAX_SUCCESS;
    }
#endif
    if (iDataBlockID != custom_data_worker_reply) {
        return Super::GetCustomData(iDataBlockID, inDataSize, oData, oDataWritten);
    }

    if (oDataWritten != nullptr) *oDataWritten = 0;

#if TINY_HAS_WORKER
    using To_processor = typename User_work::To_processor;
    if constexpr (!std::is_same_v<To_processor, std::monostate>) {
        if (oData == nullptr || inDataSize < sizeof(To_processor)) return AAX_ERROR_INVALID_ARGUMENT;

        auto reply = To_processor{};
        if (!_worker_to_proc.pop(reply)) return AAX_SUCCESS; // Nothing pending.

        std::memcpy(oData, &reply, sizeof(reply));
        if (oDataWritten != nullptr) *oDataWritten = static_cast<uint32_t>(sizeof(reply));
    }
#else
    (void)inDataSize;
    (void)oData;
#endif

    return AAX_SUCCESS;
}

// MARK: - NotificationReceived

AAX_Result Parameters::NotificationReceived(AAX_CTypeID inNotificationType, const void* inNotificationData, uint32_t /*inNotificationDataSize*/)
{
    switch (inNotificationType) {
        case AAX_eNotificationEvent_SignalLatencyChanged: {
            // Check that there is a pending latency request.
            if (_pending_latency.exchange(false, std::memory_order_acq_rel)) {
                auto accepted_latency = int32_t{}; // In AAX, the controller owns the plug-in latency.
                if (Controller()->GetSignalLatency(&accepted_latency) == AAX_SUCCESS) {
                    _runtime.accepted_latency = static_cast<uint32_t>(accepted_latency);
                    _runtime.latency_seq += 1;
                    _runtime_dirty.store(true, std::memory_order_release);
                }
            }
            break;
        }
        case AAX_eNotificationEvent_DelayCompensationState: {
            if (const auto* data = inNotificationData) {
                const auto info = static_cast<const int32_t*>(data);
                _runtime.delay_comp = *info > 0 ? uint8_t{1} : uint8_t{0};
                _runtime_dirty.store(true, std::memory_order_release);
            }
            break;
        }
        case AAX_eNotificationEvent_TransportStateChanged: {
            if (const auto* data = inNotificationData) {
                const auto* info = static_cast<const AAX_TransportStateInfo_V1*>(data);
                _runtime.recording = info->mIsRecording ? uint8_t{1} : uint8_t{0};
                _runtime_dirty.store(true, std::memory_order_release);
            }
            break;
        }
        case AAX_eNotificationEvent_EnteringOfflineMode: {
            _runtime.offline = 1;
            _runtime_dirty.store(true, std::memory_order_release);
            break;
        }
        case AAX_eNotificationEvent_ExitingOfflineMode: {
            _runtime.offline = 0;
            _runtime_dirty.store(true, std::memory_order_release);
            break;
        }
        default: break;
    }
    return AAX_SUCCESS;
}

// MARK: - Chunk

namespace {

auto chunk_data_offset() -> size_t { return offsetof(AAX_SPlugInChunk, fData); }

auto copy_chunk(const AAX_SPlugInChunk* chunk) -> std::vector<char>
{
    const auto size = static_cast<size_t>(std::max(chunk->fSize, int32_t{}));
    const auto* bytes = reinterpret_cast<const char*>(chunk);
    return {bytes, bytes + chunk_data_offset() + size};
}

// The SDK's LoadChunk bounds-checks between elements but not within one; walk it by the same rules first and
// refuse any chunk it would read past the end of (a truncated name, value or string).
auto chunk_in_bounds(const AAX_SPlugInChunk* chunk) -> bool
{
    namespace defs = AAX_ChunkDataParserDefs;
    const auto size = int64_t{chunk->fSize};
    const auto* data = chunk->fData;
    if (size <= 4) return true; // LoadChunk reads at most the version.
    if (*reinterpret_cast<const int32_t*>(data) != defs::VERSION_ID_1) return true; // Read no further.

    const auto terminated_within = [&](int64_t from, int64_t count) -> int64_t { // Length to the NUL, or -1.
        const auto* end = static_cast<const char*>(std::memchr(data + from, 0, static_cast<size_t>(count)));
        return end ? end - (data + from) : -1;
    };
    auto i = int64_t{4};
    while (i < size) {
        const auto name_length = terminated_within(i, std::min<int64_t>(int64_t(defs::MAX_NAME_LENGTH), size - i));
        if (name_length < 0) return false;
        const auto type = data[i];
        i += name_length + 1;
        i = (i + 3) / 4 * 4; // WordAlign
        const auto need = [&](int64_t bytes) { return i + bytes <= size; };
        switch (type) {
            case 'd': if (!need(8)) return false; i += 8; break;
            case 'f': case 'l': if (!need(4)) return false; i += 4; break;
            case 's': if (!need(2)) return false; i += 4; break;
            case 'r': {
                if (i >= size) return false;
                const auto length = terminated_within(i, size - i);
                if (length < 0) return false;
                i += length + 1;
                break;
            }
            default: break; // No value (padding after a string).
        }
    }
    return true;
}

// Parameters and the document, compared as persisted; editor state is not compared.
auto chunks_equal(const AAX_SPlugInChunk* theirs_chunk, const AAX_SPlugInChunk* ours_chunk) -> bool
{
    auto theirs = AAX_CChunkDataParser{};
    auto ours = AAX_CChunkDataParser{};
    theirs.LoadChunk(theirs_chunk);
    ours.LoadChunk(ours_chunk);

    auto count = int32_t{};
    if (!theirs.FindInt32(State_rules::Aax::num_params, &count) || static_cast<uint32_t>(count) != num_params) return false;

    for (auto i = decltype(num_params){}; i < num_params; ++i) {
        const auto id = tiny_id_to_aax(i);
        if (!id) continue;
        auto their_value = float{};
        if (!theirs.FindFloat(id->c_str(), &their_value)) return false;
        if (their_value == State_rules::no_value) continue;
        auto our_value = float{};
        if (!ours.FindFloat(id->c_str(), &our_value) || our_value != their_value) return false;
    }

#if TINY_HAS_STATE
    // As records, so a chunk from an older payload version still matches.
    const auto record = [](AAX_CChunkDataParser& parser) {
        auto encoded = AAX_CString{};
        auto bytes = std::vector<std::byte>{};
        if (parser.FindString(State_rules::Aax::state_record, &encoded)) {
            if (auto decoded = base64::decode(encoded.CString())) bytes = std::move(*decoded);
        }
        return state::encode_record(state::decode_record_or_default<State_model>(bytes));
    };
    if (record(theirs) != record(ours)) return false;
#endif

    return true;
}

} // namespace

AAX_Result Parameters::GetNumberOfChunks(int32_t* oNumChunks) const
{
    *oNumChunks = 1;
    return AAX_SUCCESS;
}

AAX_Result Parameters::GetChunkIDFromIndex(int32_t iIndex, AAX_CTypeID* oChunkID) const
{
    if (iIndex != 0) {
        *oChunkID = AAX_CTypeID(0);
        return AAX_ERROR_INVALID_CHUNK_INDEX;
    }

    *oChunkID = State_rules::Aax::chunk_id;
    return AAX_SUCCESS;
}

auto Parameters::_make_chunk() const -> Chunk_ptr
{
    if (const auto pending = _pending.peek()) return *pending; // A load still waiting for main is the state.

    // Read before building: a change during the build leaves a newer chunk under an older key, which
    // the next call simply rebuilds.
    const auto key = _chunk_key();
    {
        const auto lock = std::lock_guard{_cache_mutex};
        if (_cached && _cached_key == key) return _cached;
    }

    auto parser = AAX_CChunkDataParser{};
    _build_chunk(parser);

    const auto size = parser.GetChunkDataSize();
    if (size <= 0) return nullptr;
    auto image = std::make_shared<Chunk_image>();
    image->bytes.resize(chunk_data_offset() + static_cast<size_t>(size));
    auto* chunk = reinterpret_cast<AAX_SPlugInChunk*>(image->bytes.data());
    if (parser.GetChunkData(chunk) != 0) return nullptr;
    chunk->fVersion = parser.GetChunkVersion();
    static constexpr char name[] = "AAX Plug-in State";
    static_assert(sizeof(name) <= sizeof(chunk->fName), "Chunk name must fit fName.");
    std::memcpy(chunk->fName, name, sizeof(name));

    const auto lock = std::lock_guard{_cache_mutex};
    _cached = image;
    _cached_key = key;
    return image;
}

// A new instance starts on the user's defaults: the window size, and the default preset's values, document and
// name, as though they were the plug-in's own. Each value goes in as the host's echo would (`UpdateNormalizedValue`),
// not as a request to set it; the first `GenerateCoefficients` sends them all. The algorithm takes the document from
// `ResetFieldData`, and it goes out again at the next flush in case an algorithm was already running. No undo step.
// Whatever Pro Tools loads afterwards (a session, its own user default) replaces all of it.
auto Parameters::_start_from_user_defaults() -> void
{
    if (const auto size = user_defaults::window_size()) _edit_store.set_default_size(*size);

    const auto preset = user_defaults::initial_preset();
    if (!preset) return;
    preset->for_each_value([this](uint32_t address, double knob) {
        if (auto* aax_param = get_aax_param(&mParameterManager, address)) aax_param->UpdateNormalizedValue(knob);
    });
#if TINY_HAS_STATE
    {
        const auto doc = state::decode_record_or_default<State_model>(preset->record);
        const auto lock = std::lock_guard{_state_mutex};
        _state_link.seed(doc, state::Editor_link<State_model>::Resend::Yes);
    }
#endif
    _edit_store.seed(preset->info(), preset->knob_params());
}

auto Parameters::_mirror_params() -> void
{
    for (auto i = decltype(num_params){}; i < num_params; ++i) {
        if (const auto* aax_param = get_aax_param(&mParameterManager, i)) {
            _knob_mirror[i].store(aax_param->GetNormalizedValue(), std::memory_order_relaxed);
        }
    }
    if (const auto* bypass = mParameterManager.GetParameterByID(cDefaultMasterBypassID)) {
        _knob_mirror[num_params].store(bypass->GetNormalizedValue(), std::memory_order_relaxed);
    }
    _param_revision.fetch_add(1, std::memory_order_release);
}

auto Parameters::_chunk_key() const -> Chunk_key
{
    auto key = Chunk_key{.params = _param_revision.load(std::memory_order_acquire), .edit = _edit_store.revision()};
#if TINY_HAS_STATE
    key.document = _state_link.published_revision();
#endif
    return key;
}

AAX_Result Parameters::GetChunkSize(AAX_CTypeID iChunkID, uint32_t* oSize) const
{
    if (iChunkID != State_rules::Aax::chunk_id) {
        *oSize = 0;
        return AAX_ERROR_INVALID_CHUNK_ID;
    }

    // Built here, on whichever thread asks: everything it reads is safe anywhere.
    const auto image = _make_chunk();
    if (!image) { *oSize = 0; return AAX_ERROR_NOT_INITIALIZED; }

    const auto lock = std::lock_guard{_chunk_mutex};
    const auto thread = std::this_thread::get_id();
    const auto it = std::find_if(_chunk_pairs.begin(), _chunk_pairs.end(), [&](const auto& p) { return p.first == thread; });
    if (it != _chunk_pairs.end()) it->second = image;
    else _chunk_pairs.emplace_back(thread, image);

    *oSize = static_cast<uint32_t>(image->chunk()->fSize);
    return AAX_SUCCESS;
}

AAX_Result Parameters::GetChunk(AAX_CTypeID iChunkID, AAX_SPlugInChunk* oChunk) const
{
    if (iChunkID != State_rules::Aax::chunk_id) {
        return AAX_ERROR_INVALID_CHUNK_ID;
    }

    // The image this thread sized, so the data always fits what the host allocated.
    auto image = Chunk_ptr{};
    {
        const auto lock = std::lock_guard{_chunk_mutex};
        const auto thread = std::this_thread::get_id();
        const auto it = std::find_if(_chunk_pairs.begin(), _chunk_pairs.end(), [&](const auto& p) { return p.first == thread; });
        if (it == _chunk_pairs.end()) return AAX_ERROR_INCORRECT_CHUNK_SIZE; // No GetChunkSize on this thread.
        image = std::move(it->second);
        _chunk_pairs.erase(it);
    }
    if (!image) return AAX_ERROR_NOT_INITIALIZED;

    // The manufacturer, product and plug-in IDs are the host's; the rest is ours.
    const auto* source = image->chunk();
    oChunk->fVersion = source->fVersion;
    std::memcpy(oChunk->fName, source->fName, sizeof(oChunk->fName));
    oChunk->fSize = source->fSize;
    std::memcpy(oChunk->fData, source->fData, static_cast<size_t>(source->fSize));
    return AAX_SUCCESS;
}

AAX_Result Parameters::SetChunk(AAX_CTypeID iChunkID, const AAX_SPlugInChunk* iChunk)
{
    if (iChunkID != State_rules::Aax::chunk_id) {
        return AAX_ERROR_INVALID_CHUNK_ID;
    }
    if (iChunk == nullptr || iChunk->fSize < 0 || !chunk_in_bounds(iChunk)) return AAX_ERROR_MALFORMED_CHUNK;

    if (!_on_main()) {
        _pending.post(std::make_shared<Chunk_image>(Chunk_image{.bytes = copy_chunk(iChunk)}));
        return AAX_SUCCESS;
    }

    _pending.drop();
    return _apply_chunk(iChunk);
}

AAX_Result Parameters::CompareActiveChunk(const AAX_SPlugInChunk* iChunkP, AAX_CBoolean* oIsEqual) const
{
    if (iChunkP->fChunkID != State_rules::Aax::chunk_id) {
        // If we don't know what the chunk is then we don't want to be turning on the compare light unnecessarily.
        *oIsEqual = true;
        return AAX_SUCCESS;
    }

    if (iChunkP->fSize < 0 || !chunk_in_bounds(iChunkP)) { *oIsEqual = true; return AAX_SUCCESS; } // Unreadable: as unknown.
    const auto ours = _make_chunk();
    if (!ours) { *oIsEqual = true; return AAX_SUCCESS; } // Nothing to compare against: keep the light off.
    *oIsEqual = chunks_equal(iChunkP, ours->chunk());
    return AAX_SUCCESS;
}

// MARK: - Set Chunk

auto Parameters::_snapshot_knob_params() -> std::array<double, num_params>
{
    auto out = std::array<double, num_params>{};
    for (auto i = decltype(num_params){}; i < num_params; ++i) {
        if (auto* aax_param = get_aax_param(&mParameterManager, i)) {
            out[i] = aax_param->GetNormalizedValue(); // AAX normalized == knob space.
        }
    }
    return out;
}

// [main] What a load does: parameters, document, the editor's half, bypass, one undo step.
auto Parameters::_apply_chunk(const AAX_SPlugInChunk* iChunk) -> AAX_Result
{
    using namespace params;

    auto parser = AAX_CChunkDataParser{};
    parser.LoadChunk(iChunk);

    // Snapshot for host-load undo capture (knob space, pre-load).
    const auto before = _snapshot_knob_params();

    // Get number of params in the chunk.
    auto val = int32_t{};
    const auto found_num_params = parser.FindInt32(State_rules::Aax::num_params, &val);
    if (!found_num_params) return AAX_ERROR_MALFORMED_CHUNK;

    const auto num_chunk_params = static_cast<uint32_t>(val); // We need unsigned.

    // Get the edit keys and parse with tags.
    auto edit_keys = AAX_CString{};
    [[maybe_unused]] const auto found_edit_keys = parser.FindString(State_rules::Aax::edit_keys, &edit_keys);
    //if (!found_edit_keys) return AAX_ERROR_MALFORMED_CHUNK;

    const auto parsed_edit_keys = unjoin_keys(std::string{edit_keys.CString()});

    auto find_and_set = [&](auto* aax_param, const auto* id_cstr) {
        auto b_value = bool{};
        auto i_value = int32_t{};
        auto d_value = double{};

        auto f_value = float{};
        // A corrupt chunk can hold any float; NaN must not reach the kernel, nor a huge value the int cast.
        const auto found = parser.FindFloat(id_cstr, &f_value) && f_value != State_rules::no_value && std::isfinite(f_value);

        // Check the parameter type, pull it out of the chunk, and then set the value.
        if (aax_param->GetValueAsBool(&b_value)) {
            if (found) aax_param->SetValueWithBool(f_value > 0);
        }
        else if (aax_param->GetValueAsInt32(&i_value)) {
            if (found) aax_param->SetValueWithInt32(static_cast<int32_t>(std::clamp(f_value, -2.e9f, 2.e9f)));
        }
        else if (aax_param->GetValueAsDouble(&d_value)) {
            if (found) aax_param->SetValueWithDouble(static_cast<double>(f_value));
        }
        else {
            assert(false && "Unexpected parameter value type.");
        }
    };

    if (num_params <= num_chunk_params) {
        for (auto i = decltype(num_params){}; i < num_params; ++i) {
            if (auto* aax_param = get_aax_param(&mParameterManager, i)) {
                const auto& param = User_params::param_spec(i);
                const auto* id_cstr = aax_param->Identifier();
                if (State_rules::is_persistent(param)) {
                    find_and_set(aax_param, id_cstr);
                }
            }
        }
    }
    else {
        // Set values stored in state.
        for (auto i = decltype(num_chunk_params){}; i < num_chunk_params; ++i) {
            if (auto* aax_param = get_aax_param(&mParameterManager, i)) {
                const auto& param = User_params::param_spec(i);
                const auto* id_cstr = aax_param->Identifier();
                if (State_rules::is_persistent(param)) {
                    find_and_set(aax_param, id_cstr);
                }
            }
        }

        // Set remaining parameters to defaults.
        for (auto i = num_chunk_params; i < num_params; ++i) {
            if (auto* aax_param = get_aax_param(&mParameterManager, i)) {
                const auto& param = User_params::param_spec(i);
                if (State_rules::is_persistent(param)) {
                    const auto knob_value = params::default_value(param, Space::Knob);
                    aax_param->SetNormalizedValue(knob_value);
                }
            }
        }
    }

    // Record the host load as one coalesced undo step (works editor open or closed). The
    // document and the editor's half join it below.
    const auto host_after = _snapshot_knob_params();
    auto host_changes = std::vector<edit::Action::Set>{};
    _undo_history.push_host_load(before, host_after, host_changes);

#if TINY_HAS_STATE
    // The document, into the same undo step. A chunk without one loads the default.
    {
        auto encoded = AAX_CString{};
        auto record = std::vector<std::byte>{};
        if (parser.FindString(State_rules::Aax::state_record, &encoded)) {
            if (auto bytes = base64::decode(encoded.CString())) record = std::move(*bytes);
        }
        _load_state(record);
    }
#endif

    // Editor state. A key the chunk lists but doesn't hold drops the map, and the load still completes
    // (editor half, bypass, mirror) so nothing is left half-applied; the host hears it was malformed.
    auto state_map = State_map{};
    auto malformed = false;
    for (const auto& [key, raw_tag] : parsed_edit_keys) {
        auto value = std::optional<State_item>{};
        switch (static_cast<State_tag>(raw_tag)) {
            case State_tag::Bool: {
                if (auto v = int32_t{}; parser.FindInt32(key.c_str(), &v)) value = v > 0;
                break;
            }
            case State_tag::Int: {
                if (auto v = int32_t{}; parser.FindInt32(key.c_str(), &v)) value = v;
                break;
            }
            case State_tag::Double: {
                if (auto v = double{}; parser.FindDouble(key.c_str(), &v)) value = v;
                break;
            }
            case State_tag::String: {
                if (auto v = AAX_CString{}; parser.FindString(key.c_str(), &v)) value = std::string{v.CString()};
                break;
            }
            default:
                value = State_item{}; // A tag from a newer build: kept as the old reader did.
                break;
        }
        if (!value) {
            malformed = true;
            state_map.clear();
            break;
        }
        state_map.emplace(key, std::move(*value));
    }

    // The editor's half: a newer chunk's record, an older one's keys. A factory .tfx carries the
    // preset's name among the framework's keys, which makes the load a preset's.
    auto edit_record = std::optional<Edit_record>{};
    if (auto encoded = AAX_CString{}; parser.FindString(State_rules::Aax::edit_record, &encoded)) {
        if (const auto bytes = base64::decode(encoded.CString())) edit_record = decode_edit_record(*bytes);
    }
    load_editor_state(_edit_store, std::move(state_map), edit_record, host_after);

    // Bypass is a real AAX parameter now, so restoring it goes through the normal
    // parameter path and reaches the algorithm as a coefficient like anything else.
    auto bypassed = float{};
    if (parser.FindFloat(State_rules::Aax::host_bypass, &bypassed)) {
        if (auto* bypass_param = mParameterManager.GetParameterByID(cDefaultMasterBypassID)) {
            bypass_param->SetValueWithBool(bypassed >= 0.5f);
        }
    }

    _mirror_params();
    return malformed ? AAX_ERROR_MALFORMED_CHUNK : AAX_SUCCESS;
}

// MARK: - private

auto Parameters::_build_chunk(AAX_CChunkDataParser& parser) const -> void
{
    // [any thread] Values from the mirror, the document under its lock, the editor's half from the
    // store. The editor keys hold only the framework's now, for older builds.
    auto values = std::array<float, num_params>{};
    for (auto i = decltype(num_params){}; i < num_params; ++i) {
        const auto& spec = User_params::param_spec(i);
        const auto knob = _knob_mirror[i].load(std::memory_order_relaxed);
        values[i] = State_rules::is_persistent(spec) ? static_cast<float>(params::knob_to_plain(knob, spec.semantics)) : State_rules::no_value;
    }
    const auto editor = legacy_editor_map(_edit_store);
    const auto bypassed = _knob_mirror[num_params].load(std::memory_order_relaxed) >= 0.5;
#if TINY_HAS_STATE
    const auto record = _state_record();
#else
    const auto record = std::vector<std::byte>{};
#endif
    const auto edit_record = encode_edit_record(_edit_store.save());
    write_chunk(parser, Chunk_contents{
        .plain_values = values,
        .editor = &editor,
        .bypass = bypassed ? 1.f : 0.f,
        .record = record,
        .edit_record = edit_record,
    });
}

} // namespace tiny::aax
