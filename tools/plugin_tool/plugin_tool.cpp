// A plug-in's build-time tool: what a format needs as files, derived from the plug-in's models. Built per plug-in
// for the build machine by `make_plugin_tool`; a cross-compiled tree runs a native build of it.
//
//     <Base>_tool surface          the surface's grids, as text
//     <Base>_tool mpc <folder> [--skins]   the MPC folder's plugin.json (with the MPC Sample's knobs) and version.xml
//     <Base>_tool mpc-params <file>        the parameters as inMusic's params.json, which their gen_ui.py reads
//     <Base>_tool mpc-ui <file>            the surface as a ui.json for gen_ui.py: pages of 4 x 4, groups in columns
//     <Base>_tool mpc-program <Q-Links>    Program Mode Q-Links from the overview (gen_ui.py writes index order)
//     <Base>_tool mpc-install <file>       the user's install guide that ships in the zip beside the folder

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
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

auto mpc(const std::filesystem::path& folder, bool skins) -> bool
{
    auto version = std::string{"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<plugincontent version=\"1.0\">\n"};
    version += "    <version>" TINY_MPC_VERSION_TEXT "</version>\n";
    if (skins) version += "    <uiversion>0.1.0.0</uiversion>\n"; // The MPC's scripted UI version; never "1".
    version += "</plugincontent>\n";
    return write(folder / "plugin.json", plugin_json().dump(4) + "\n") && write(folder / "version.xml", version);
}

// As `host_sim dump` writes it, from the specs rather than by probing: index (VST2's, address order), name, kind,
// choices, default (0…1), display at the default.
auto params_json() -> Json
{
    auto list = Json::array();
    for (auto address = uint32_t{}; address < num_params; ++address) {
        const auto& spec = User_params::param_spec(address);
        const auto plain = params::default_value(spec, params::Space::Plain);
        auto entry = Json{
            {"index", address},
            {"name", spec.name},
            {"kind", "float"},
            {"choices", Json::array()},
            {"default", params::default_value(spec, params::Space::Knob)},
            {"display", params::to_text(plain, spec.semantics)},
        };
        if (std::holds_alternative<params::Semantics::Bool>(spec.semantics)) {
            entry["kind"] = "bool";
            entry["choices"] = {params::to_text(0, spec.semantics), params::to_text(1, spec.semantics)};
        }
        else if (const auto* list_spec = std::get_if<params::Semantics::List>(&spec.semantics)) {
            entry["kind"] = "choice";
            entry["choices"] = list_spec->items;
        }
        else if (std::holds_alternative<params::Semantics::Int>(spec.semantics)) {
            entry["kind"] = "int";
        }
        list.push_back(std::move(entry));
    }
    return Json{{"name", Plug_info::plugin_name}, {"vendor", Plug_info::company_name}, {"params", list}};
}

// The surface's 4 x 4 pages as gen_ui.py's ui.json: reading order, a group per column of four (its Q-Link bank).
// Parameters are named, so two host-visible ones sharing a name can't be told apart: refused, with the names.
auto ui_json(std::string& problem) -> std::optional<Json>
{
    auto seen = std::vector<std::string>{};
    for (const auto& spec : User_params::param_specs()) {
        if (spec.policy != params::Policy::Automation && spec.policy != params::Policy::Control) continue;
        if (std::ranges::find(seen, spec.name) != seen.end()) {
            problem = "two parameters are named '" + spec.name + "'; gen_ui.py finds parameters by name";
            return std::nullopt;
        }
        seen.push_back(spec.name);
    }
    auto widget = [](const params::Spec& spec) -> Json {
        auto control = Json{{"param", spec.name}, {"widget", "knob"}};
        if (std::holds_alternative<params::Semantics::Bool>(spec.semantics)) control["widget"] = "switch";
        else if (const auto* list = std::get_if<params::Semantics::List>(&spec.semantics)) {
            if (list->items.size() <= 4) control["widget"] = "switch"; // gen_ui.py fits four choices in a slot.
            else control["overlay"] = "menu";
        }
        return control;
    };
    auto pages = Json::array();
    for (const auto& page : User_surface::pages(surface::shapes::mpc_qlinks)) {
        auto name = page.name;
        for (auto at = name.find(" / "); at != std::string::npos; at = name.find(" / ")) name.replace(at, 3, "/");
        auto controls = Json::array();
        for (const auto& cell : page.cells) controls.push_back(cell ? widget(User_params::param_spec(*cell)) : Json("empty"));
        while (!controls.empty() && controls.back() == "empty") controls.erase(controls.end() - 1);
        pages.push_back(Json{{"name", name}, {"controls", controls}});
    }
    return Json{{"qlinkGroups", "columns"}, {"pages", pages}};
}

// The knobs when they're banked to the plug-in rather than the screen: the 16 most important, Q-Link 1 first.
auto program_mode(const std::filesystem::path& qlinks) -> bool
{
    auto in = std::ifstream{qlinks};
    auto json = Json::parse(in, nullptr, false);
    if (json.is_discarded() || !json.contains("Program Mode Q-Links")) return false;
    const auto best = surface::overview(User_surface::spec(), 16);
    auto& program = json["Program Mode Q-Links"];
    for (auto q = std::size_t{}; q < 16; ++q) program["Q-Link " + std::to_string(q + 1)] = q < best.size() ? static_cast<int>(best[q]) : -1;
    return write(qlinks, json.dump(4) + "\n");
}


// The folder the MPC looks for: "<Maker> - VST - <Name>", less the characters it strips (inMusic's package.py).
auto mpc_folder_name() -> std::string
{
    auto name = std::string{Plug_info::company_name} + " - VST - " + Plug_info::plugin_name;
    std::erase_if(name, [](char c) { return std::string_view{"\"#@,;:<>*^|?\\/"}.find(c) != std::string_view::npos; });
    return name;
}

// What a user reads first: where the folder goes, the switches, and on the MPC Sample its six knobs.
auto install_text() -> std::string
{
    const auto instrument = Plug_info::kind == Plugin_kind::Instrument;
    const auto folder = mpc_folder_name();
    auto out = std::string{};
    auto line = [&](const std::string& text = {}) { out += text + "\n"; };

    line(std::string{Plug_info::plugin_name} + " " + Plug_info::version_string + " for Akai MPC, by " + Plug_info::company_name);
    line(std::string(72, '='));
    line();
    if (instrument) {
        line("An instrument: create a Plugin program and play it from the pads, keys or sequencer.");
        line("Runs on standalone MPCs and Force. The MPC Sample loads effects only, so not this one.");
    }
    else {
        line("An effect: add it as an insert on a track, program, pad or mixer channel.");
        line("Runs on standalone MPCs and Force, and on the MPC Sample as a Knob FX.");
    }
    line();
    line("You need MPC OS 3.10.1 or later (Preferences > Info shows it; update first if it's older).");
    line();
    line("INSTALL ON AN MPC OR FORCE");
    line("--------------------------");
    line();
    line("1. Copy the folder");
    line();
    line("       " + folder);
    line();
    line("   into a folder named exactly  VST2 Plugins  at the top level of a USB drive, an SD card, or the");
    line("   MPC's internal drive (in computer mode). Create \"VST2 Plugins\" if it isn't there. It should read:");
    line();
    line("       <drive>/VST2 Plugins/" + folder + "/plugin.json");
    line();
    line("   Don't rename the folder or put it a level deeper: the MPC won't find it.");
    line();
    line("2. On the MPC: Preferences > Enhancements (Beta), switch on both \"Enable Enhancements\" and");
    line("   \"External Plugin Support\". Until both are on, the plug-in stays hidden.");
    line();
    line("3. It appears in the plug-in browser under \"External Plugins\". If it doesn't, restart the MPC.");
    line();
    line("   Keep it on the same drive: presets you save on the MPC remember where the plug-in was.");
    if (!instrument) {
        line();
        line("INSTALL ON AN MPC SAMPLE");
        line("------------------------");
        line();
        line("Needs MPC Sample firmware 1.4.0 or later and a microSD card in it.");
        line();
        line("1. Connect the MPC Sample to your computer with USB.");
        line("2. MIDI Config > Dev Enhancements (Beta): switch on \"Dev Enhancements (Beta)\", then");
        line("   \"Custom Plug-In Support\" (once; it's remembered).");
        line("3. From the Project screen, enter SD Card Access mode. The card appears on your computer.");
        line("4. Copy the folder above into  VST2 Plugins  at the top level of the card (create it if needed).");
        line("5. Eject the card on your computer FIRST, then leave SD Card Access mode.");
        line();
        line("It appears at the bottom of the FX Select list.");
        const auto knobs = mpc_knobs();
        if (!knobs.empty()) {
            auto names = [&](std::size_t from) {
                auto text = std::string{};
                for (auto k = from; k < std::min(knobs.size(), from + 3); ++k) text += (text.empty() ? "" : ", ") + label(knobs[k]);
                return text;
            };
            line("The knobs: " + names(0) + (knobs.size() > 3 ? "; with SHIFT: " + names(3) : "") + ".");
        }
    }
    line();
    line("UPDATE OR REMOVE");
    line("----------------");
    line();
    line("To update, replace the folder with the new one; your projects keep their settings. To remove it,");
    line("delete the folder. Projects that used it still open, without its sound.");
    line();
    line("PLEASE NOTE");
    line("-----------");
    line();
    line("* inMusic / Akai don't support third-party plug-ins and can't help with them; the MPC warns");
    line("  you about this when you switch them on. Ask us instead.");
    line("* A plug-in runs inside the MPC software. Save your work often, and test before playing live.");
    line("* If the MPC crashes or the plug-in never appears, remove the folder and restart the MPC.");
    const auto website = std::string{Plug_info::company_website};
    const auto email = std::string{Plug_info::company_email};
    if (!website.empty() || !email.empty()) {
        line();
        line("Help: " + website + (!website.empty() && !email.empty() ? "  " : "") + email);
    }
    return out;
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
        if (mpc(argv[2], argc > 3 && std::string{argv[3]} == "--skins")) return 0;
        std::fprintf(stderr, "%s: couldn't write the MPC files into %s\n", Plug_info::base_file_name, argv[2]);
        return 1;
    }
    if (command == "mpc-params" && argc > 2) {
        if (write(argv[2], params_json().dump(4) + "\n")) return 0;
        std::fprintf(stderr, "%s: couldn't write %s\n", Plug_info::base_file_name, argv[2]);
        return 1;
    }
    if (command == "mpc-ui" && argc > 2) {
        auto problem = std::string{};
        const auto ui = ui_json(problem);
        if (ui && write(argv[2], ui->dump(4) + "\n")) return 0;
        std::fprintf(stderr, "%s: no MPC screen from the surface: %s. Give them distinct names, or pass make_mpc_plugin "
                     "a UI or SKINS of your own.\n", Plug_info::base_file_name, problem.empty() ? "couldn't write" : problem.c_str());
        return 1;
    }
    if (command == "mpc-program" && argc > 2) {
        if (program_mode(argv[2])) return 0;
        std::fprintf(stderr, "%s: couldn't rewrite Program Mode in %s\n", Plug_info::base_file_name, argv[2]);
        return 1;
    }
    if (command == "mpc-install" && argc > 2) {
        if (write(argv[2], install_text())) return 0;
        std::fprintf(stderr, "%s: couldn't write %s\n", Plug_info::base_file_name, argv[2]);
        return 1;
    }
    std::fprintf(stderr, "usage: %s surface | mpc <folder> [--skins] | mpc-params <file> | mpc-ui <file> | mpc-program <file> | "
                 "mpc-install <file>\n", argv[0]);
    return 2;
}
