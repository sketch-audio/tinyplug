// A plug-in's build-time tool: what a format needs as files, derived from the plug-in's models. Built per plug-in
// for the build machine by `make_plugin_tool`; a cross-compiled tree runs a native build of it.
//
//     <Base>_tool surface          the surface's grids, as text
//     <Base>_tool mpc <folder>     the MPC folder's plugin.json (with the MPC Sample's knobs) and version.xml

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <tiny_models.hpp>

#include "plug_info.hpp"

#ifndef TINY_MPC_UID_TEXT
    #define TINY_MPC_UID_TEXT ""
#endif
#ifndef TINY_MPC_VERSION_TEXT
    #define TINY_MPC_VERSION_TEXT "1.0.0.0"
#endif

namespace {

using namespace tiny;
using Json = nlohmann::ordered_json;

constexpr auto num_params = User_params::num_params;

auto write(const std::filesystem::path& path, const std::string& text) -> bool
{
    std::filesystem::create_directories(path.parent_path());
    auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
    file << text;
    return static_cast<bool>(file);
}

auto label(uint32_t address) -> std::string
{
    const auto& spec = User_params::param_spec(address);
    return spec.short_name.empty() ? spec.name : spec.short_name;
}

auto surface_text() -> std::string
{
    const auto& specs = User_params::param_specs();
    auto out = std::string{"CLAP remote controls (pages of 8):\n"} + surface::preview(User_surface::clap_pages(), specs);
    out += "\nMPC Q-Links (4 by 4, by columns):\n" + surface::preview(User_surface::pages(surface::shapes::mpc_qlinks), specs);
    out += "\nOverview, best first:";
    for (const auto address : surface::overview(User_surface::spec(), num_params)) out += " " + User_params::param_spec(address).name + ";";
    return out + "\n";
}

// MARK: - MPC

// The MPC Sample's six (effects only): the ranking when there is one (SHIFT stays empty past it), else the overview.
auto mpc_knobs() -> std::vector<uint32_t>
{
    const auto& ranking = User_surface::spec().ranking;
    auto out = std::vector<uint32_t>{};
    if (!ranking.empty()) for (const auto& param : ranking) out.push_back(param.address);
    else out = surface::overview(User_surface::spec(), 6);
    if (out.size() > 6) out.resize(6);
    return out;
}

auto knob_list(const std::vector<uint32_t>& knobs, std::size_t from) -> Json
{
    auto out = Json::array();
    for (auto k = from; k < std::min(knobs.size(), from + 3); ++k) out.push_back(Json{{"parameter", knobs[k]}, {"label", label(knobs[k])}});
    return out;
}

auto plugin_json() -> Json
{
    const auto instrument = Plug_info::kind == Plugin_kind::Instrument;
    auto slug = std::string{Plug_info::base_file_name};
    std::ranges::transform(slug, slug.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    auto uid = std::string{TINY_MPC_UID_TEXT};
    if (uid.empty()) {
        for (auto shift = 24; shift >= 0; shift -= 8) uid += static_cast<char>((Plug_info::plugin_code >> shift) & 0xff);
    }

    auto json = Json{
        {"name", Plug_info::plugin_name},
        {"manufacturer", Plug_info::company_name},
        {"version", Plug_info::version_string},
        {"format", "vst2"},
        {"kind", instrument ? "instrument" : "effect"},
        {"uid", uid},
        {"category", instrument ? "Synth" : "Effect"},
        {"numInputs", Plug_info::Wants::audio_in ? 2 : 0},
        {"numOutputs", 2},
        {"file32", "VST/" + slug + "-arm32.so"},
        {"file64", "VST/" + slug + "-arm64.so"},
    };
    if (!instrument) { // The MPC Sample loads effects only, as Knob FX.
        if (std::strlen(Plug_info::plugin_short_name) <= 12) json["shortName"] = Plug_info::plugin_short_name;
        const auto knobs = mpc_knobs();
        json["knobs"] = knob_list(knobs, 0);
        if (knobs.size() > 3) json["shiftKnobs"] = knob_list(knobs, 3);
    }
    return json;
}

auto mpc(const std::filesystem::path& folder) -> bool
{
    const auto version = std::string{
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<plugincontent version=\"1.0\">\n    <version>" TINY_MPC_VERSION_TEXT "</version>\n"
        "</plugincontent>\n"}; // No <uiversion> until Plugin Skins/ ships (TUI.json and Q-Links.json, together).
    return write(folder / "plugin.json", plugin_json().dump(4) + "\n") && write(folder / "version.xml", version);
}

} // namespace

auto main(int argc, char** argv) -> int
{
    if (!User_surface::problem().empty()) {
        std::fprintf(stderr, "%s: models/surface.hpp: %s\n", Plug_info::base_file_name, User_surface::problem().c_str());
        return 1;
    }
    const auto command = argc > 1 ? std::string{argv[1]} : std::string{};
    if (command == "surface") {
        std::fputs(surface_text().c_str(), stdout);
        return 0;
    }
    if (command == "mpc" && argc > 2) {
        if (mpc(argv[2])) return 0;
        std::fprintf(stderr, "%s: couldn't write the MPC files into %s\n", Plug_info::base_file_name, argv[2]);
        return 1;
    }
    std::fprintf(stderr, "usage: %s surface | mpc <folder>\n", argv[0]);
    return 2;
}
