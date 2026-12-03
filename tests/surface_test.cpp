// Surfaces: groups flowed into a Shape, the overview, the tree's default and validation.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <audio_bench/audio_bench.hpp>
#include <tiny_core/surface.hpp>

namespace {

using audio_bench::Tests;
using audio_bench::expect_true;
using namespace tiny;

enum class A : uint32_t { Num_params = 64 };

auto run(uint32_t first, uint32_t count) -> std::vector<surface::Param>
{
    auto out = std::vector<surface::Param>{};
    for (auto a = first; a < first + count; ++a) out.emplace_back(a);
    return out;
}

// Doctor Vibe's sections (plans/surfaces.md): 8, 7, 8 and 4 parameters.
auto vibe() -> surface::Spec
{
    return {.groups = {
        {.name = "Vinyl", .params = run(0, 8)},
        {.name = "ADC/DAC", .params = run(8, 7)},
        {.name = "Mix Slammer", .params = run(15, 8)},
        {.name = "Global", .params = run(23, 4)},
    }};
}

auto cells(const surface::Page& page) -> std::vector<int>
{
    auto out = std::vector<int>{};
    for (const auto& cell : page.cells) out.push_back(cell ? static_cast<int>(*cell) : -1);
    return out;
}

auto specs(uint32_t count) -> std::vector<params::Spec>
{
    auto out = std::vector<params::Spec>{};
    for (auto a = uint32_t{}; a < count; ++a) out.push_back({.identity = {.address = a, .identifier = "p" + std::to_string(a)}, .name = "P" + std::to_string(a)});
    return out;
}

} // namespace

auto main() -> int
{
    Tests::add("flow: pages of 8 give each section its own page, blanks after a short one", [] {
        const auto pages = surface::flow(vibe(), surface::shapes::clap_remote);
        expect_true(pages.size() == 4, "four pages");
        expect_true(pages[1].name == "ADC/DAC" && pages[1].section == "ADC/DAC", "named by its group");
        expect_true(cells(pages[1]) == std::vector<int>{8, 9, 10, 11, 12, 13, 14, -1}, "ADC/DAC 7 + blank");
        expect_true(cells(pages[3]) == std::vector<int>{23, 24, 25, 26, -1, -1, -1, -1}, "Global 4 + blanks");
    });

    Tests::add("flow: Q-Links, 4 by 4 by columns, keep groups whole and number a continued one", [] {
        const auto pages = surface::flow(vibe(), surface::shapes::mpc_qlinks);
        expect_true(pages.size() == 2, "two pages");
        expect_true(pages[0].name == "Vinyl / ADC/DAC", "page 1 holds Vinyl and ADC/DAC");
        expect_true(pages[0].cells[0] == 0u && pages[0].cells[4] == 1u && pages[0].cells[1] == 4u, "Vinyl runs down the first column");
        expect_true(pages[0].cells[2] == 8u, "ADC/DAC starts the third column");
        expect_true(!pages[0].cells[15], "ADC/DAC 7 leaves a blank");

        const auto big = surface::Spec{.groups = {{.name = "Big", .params = run(0, 20)}}};
        const auto split = surface::flow(big, surface::shapes::mpc_qlinks);
        expect_true(split.size() == 2 && split[0].name == "Big" && split[1].name == "Big 2", "a group larger than a page continues, numbered");
    });

    Tests::add("flow: a group that fits on a page never straddles two", [] {
        const auto spec = surface::Spec{.groups = {{.name = "A", .params = run(0, 9)}, {.name = "B", .params = run(9, 8)}}};
        const auto pages = surface::flow(spec, surface::Shape{.lines = 3, .per_line = 4});
        expect_true(pages.size() == 2, "B (two lines) can't follow A (three lines) on one page");
        expect_true(pages[1].name == "B" && pages[1].cells[0] == 9u, "B starts page 2");
    });

    Tests::add("flow: max_pages truncates", [] {
        expect_true(surface::flow(vibe(), surface::Shape{.lines = 1, .per_line = 8, .max_pages = 2}).size() == 2, "two pages");
    });

    Tests::add("overview: the ranking, then the flow's order, each once", [] {
        auto spec = vibe();
        spec.ranking = {surface::Param{26u}, surface::Param{3u}};
        expect_true(surface::overview(spec, 4) == std::vector<uint32_t>{26, 3, 0, 1}, "ranked first");
        expect_true(surface::overview(spec, 100).size() == 27, "everything, once");
    });

    Tests::add("from_tree: one group per tree group holding parameters, hidden ones left out", [] {
        auto by_address = specs(4);
        by_address[3].policy = params::Policy::Hidden;
        const auto tree = params::Node{params::Group{.nodes = {
            by_address[0],
            params::Group{.name = "Filter", .identifier = "filter", .nodes = {by_address[1], by_address[2], by_address[3]}},
        }}};
        const auto spec = surface::from_tree(tree, by_address);
        expect_true(spec.groups.size() == 2 && spec.groups[0].name == "Main" && spec.groups[1].name == "Filter", "Main, then Filter");
        expect_true(spec.groups[1].params.size() == 2, "the hidden one is left out");
    });

    Tests::add("validate: out of range, hidden, repeated and empty are refused", [] {
        auto by_address = specs(4);
        by_address[2].policy = params::Policy::Interface;
        const auto ok = surface::Spec{.groups = {{.name = "G", .params = run(0, 2)}}, .ranking = run(1, 1)};
        expect_true(surface::validate(ok, by_address).empty(), "valid");
        expect_true(!surface::validate({.groups = {{.name = "G", .params = run(3, 2)}}}, by_address).empty(), "out of range");
        expect_true(!surface::validate({.groups = {{.name = "G", .params = run(2, 1)}}}, by_address).empty(), "hidden");
        expect_true(!surface::validate({.groups = {{.name = "G", .params = run(0, 1)}, {.name = "H", .params = run(0, 1)}}}, by_address).empty(), "twice");
        expect_true(!surface::validate({.groups = {{.name = "G"}}}, by_address).empty(), "empty group");
    });

    Tests::add("preview: one box per cell, blanks empty", [] {
        const auto by_address = specs(27);
        const auto text = surface::preview(surface::flow(vibe(), surface::shapes::clap_remote), by_address);
        expect_true(text.find("2. ADC/DAC") != std::string::npos && text.find("| P14          |              |") != std::string::npos, text);
    });

    return Tests::run_all() == 0 ? 0 : 1;
}
