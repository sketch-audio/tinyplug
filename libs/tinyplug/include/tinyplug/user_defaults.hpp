#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <tiny_core/state_adapter.hpp>
#include <tiny_core/state_rules.hpp>
#include <tiny_core/user_defaults.hpp>
#include <tiny_core/view_model.hpp>
#if !defined(__EMSCRIPTEN__)
#include <tiny_platform/platform_paths.hpp>
#endif

#include <tiny_models.hpp>
#include "plug_info.hpp"

// The user's defaults for new instances of this plug-in: a preset every new instance starts on, and the size its
// window opens at. Both live beside the plug-in's other per-user files (`platform::Paths::shared_writable`: Application
// Support on macOS, %APPDATA% on Windows, the App Group's container on iOS), one file each, so every format and
// process of the plug-in sees the same choice. The editor writes them; each wrapper reads them once, at instantiation,
// before any host load, and starts the instance there without an undo step or a word to the host. Whatever the host
// loads afterwards (a session, a preset, its own default) replaces it. The web format has no folder that outlives the
// page: nothing is read or written there.
//
// Include it from a wrapper or an editor (it needs the plug-in's `plug_info.hpp` and tiny_platform's paths); it isn't
// part of the umbrella header. Not on the audio thread.

namespace tiny::user_defaults {

// Set to a folder to read and write the defaults there instead: the fake hosts' tests, which must not touch the
// user's own.
inline constexpr auto directory_variable = "TINY_USER_DEFAULTS_DIR";

// The folder the defaults live in, or none where there isn't one (the web).
inline auto directory() -> std::optional<std::filesystem::path>
{
#if defined(__EMSCRIPTEN__)
    return std::nullopt;
#else
    if (const auto* dir = std::getenv(directory_variable); dir && *dir) return std::filesystem::path{dir};
    auto path = platform::Paths::shared_writable({
        .manufacturer = Plug_info::company_directory_name,
        .product = Plug_info::product_directory_name,
        .app_group_id = Plug_info::app_group_id,
    });
    if (path.empty()) return std::nullopt;
    return path;
#endif
}

// MARK: - the default preset

// The default preset as preset JSON, or none.
inline auto preset() -> std::optional<nlohmann::ordered_json>
{
    const auto dir = directory();
    return dir ? files::read_preset(*dir) : std::nullopt;
}

// Make `preset` (`edit::Context::state_adapter.preset_state(...)`, with the name it should show) the default for
// new instances. Instances already open keep what they have. False when it couldn't be written.
inline auto save_preset(const nlohmann::ordered_json& preset) -> bool
{
    const auto dir = directory();
    return dir && files::write_preset(*dir, preset);
}

inline auto has_preset() -> bool
{
    const auto dir = directory();
    return dir && files::has_preset(*dir);
}

// New instances start on the plug-in's own defaults again. True when no default remains.
inline auto clear_preset() -> bool
{
    const auto dir = directory();
    return !dir || files::clear_preset(*dir);
}

// MARK: - the default window size

// The size a new window opens at when its session doesn't say, or none for the editor's preferred size.
inline auto window_size() -> std::optional<Rect_size>
{
    const auto dir = directory();
    return dir ? files::read_window(*dir) : std::nullopt;
}

// Make `size` the default for new instances; pair it with `edit.size.set_default(size)` for this one.
inline auto save_window_size(Rect_size size) -> bool
{
    const auto dir = directory();
    return dir && files::write_window(*dir, size);
}

// New instances open at the editor's preferred size again. True when no default remains.
inline auto clear_window_size() -> bool
{
    const auto dir = directory();
    return !dir || files::clear_window(*dir);
}

// MARK: - for the wrappers

// The default preset, taken apart the way a wrapper applies a preset: values in knob space (none where the preset
// has none: those keep the parameter's default), the document's record (empty: the default document) and the name
// and id the view model hears in `Load_info`.
struct Initial_preset {
    Maybe_values<double> knob_values{};
    std::vector<std::byte> record{};
    std::string name{};
    std::string id{};

    auto info() const -> Load_info { return Load_info{.kind = Load_info::Kind::Preset, .name = name, .id = id}; }

    // `f(address, knob)` for each persistent parameter the preset has a value for.
    template<typename F>
    auto for_each_value(F&& f) const -> void
    {
        const auto n = std::min<std::size_t>(knob_values.size(), User_params::num_params);
        for (auto i = std::size_t{}; i < n; ++i) {
            const auto address = static_cast<std::uint32_t>(i);
            if (knob_values[i] && State_rules::is_persistent(User_params::param_spec(address))) f(address, *knob_values[i]);
        }
    }

    // The knob values a new instance starts with: each parameter's default, then the preset's.
    auto knob_params() const -> std::vector<double>
    {
        auto out = std::vector<double>(User_params::num_params);
        for (auto i = std::size_t{}; i < out.size(); ++i) {
            out[i] = params::default_value(User_params::param_spec(static_cast<std::uint32_t>(i)), params::Space::Knob);
        }
        for_each_value([&](std::uint32_t address, double knob) { out[address] = knob; });
        return out;
    }
};

// What a new instance starts from, or none: no default preset, or one that couldn't be read.
inline auto initial_preset() -> std::optional<Initial_preset>
{
    const auto json = preset();
    if (!json) return std::nullopt;

    const auto adapter = State_adapter{State_adapter::Provider{
        .load_model = [] {
            return State_adapter::Load_model{.param_tree = &User_params::param_tree(), .num_params = User_params::num_params};
        },
    }};
    const auto info = adapter.preset_info(*json);
    return Initial_preset{
        .knob_values = adapter.param_values(*json),
        .record = adapter.state_record(*json),
        .name = info.name,
        .id = info.id,
    };
}

} // namespace tiny::user_defaults
