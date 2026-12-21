#pragma once

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "tiny_params.hpp"
#include "tiny_utils.hpp"

// What a user's hands and a host's generic views reach (CLAUDE.md, "surface::Model"): ordered groups, flowed into each
// controller's grid, and a ranking for "your N most important". Declared in `models/surface.hpp`; without one, the
// parameter tree's groups and order. Model-free: addresses are raw.
namespace tiny::surface {

// A parameter, named by the model's own `Address`, so a deleted one fails to compile.
struct Param {
    template<Enum E>
    constexpr Param(E address) : address{enum_raw(address)} {}
    explicit constexpr Param(uint32_t raw) : address{raw} {}
    uint32_t address{};
};

// Kept together by the flow: a group starts a line and isn't split across lines or pages it fits in.
struct Group {
    std::string name{};
    std::vector<Param> params{};
};

struct Spec {
    std::vector<Group> groups{};   // In order. Within a group, the author's order (convention: its on/off first).
    std::vector<Param> ranking{};  // Most important first, for the overview; the flow ignores it.
};

// A controller's grid: pages of `lines`, each `per_line` cells. MPC banks run by column.
struct Shape {
    enum class Lines { Rows, Columns };
    uint32_t lines{1};
    uint32_t per_line{8};
    uint32_t max_pages{}; // 0: as many as it takes.
    Lines direction{Lines::Rows};
};

// One page, cells row-major on screen (rows × cols); empty is a blank.
struct Page {
    std::string name{};    // Its groups' names, " / " between; a continued group's numbered ("Vinyl 2").
    std::string section{}; // Its first group's name.
    uint32_t rows{}, cols{};
    std::vector<std::optional<uint32_t>> cells{};
};

// The grids the formats ask for.
namespace shapes {
inline constexpr auto clap_remote = Shape{.lines = 1, .per_line = 8};                                        // CLAP_REMOTE_CONTROLS_COUNT
inline constexpr auto mpc_qlinks = Shape{.lines = 4, .per_line = 4, .direction = Shape::Lines::Columns};     // 16 Q-Links, banks of 4
} // namespace shapes

// Groups into a Shape (the AAX page-table guidelines as an algorithm).
auto flow(const Spec& spec, const Shape& shape) -> std::vector<Page>;

// The `count` most important: the ranking, then the flow's order, each address once.
auto overview(const Spec& spec, std::size_t count) -> std::vector<uint32_t>;

// What a plug-in without a surface model gets: one group per tree group that holds parameters directly (the root's
// named "Main"), each in tree order, host-visible parameters only.
auto from_tree(const params::Node& tree, std::span<const params::Spec> by_address) -> Spec;

// Empty when valid: every address in range and host-visible (Automation or Control), each once in the groups and
// once in the ranking, no empty group.
auto validate(const Spec& spec, std::span<const params::Spec> by_address) -> std::string;

// Pages as text, a box per cell holding the parameter's short name or name: a checked-in diff, or a user's answer.
auto preview(std::span<const Page> pages, std::span<const params::Spec> by_address) -> std::string;

// A `models/surface.hpp` declares `struct Surface { static auto build() -> surface::Spec; }`.
template<typename T>
concept Model = requires { { T::build() } -> std::same_as<Spec>; };

// The model a plug-in without `models/surface.hpp` resolves to: the tree's.
struct None {};

// The resolved surface, built and validated once.
template<typename Surface_model, typename Param_infos>
class Infos {
public:

    static auto spec() -> const Spec& { return _store.spec; }
    static auto problem() -> const std::string& { return _store.problem; } // Why the declared one was refused.
    static auto pages(const Shape& shape) -> std::vector<Page> { return flow(_store.spec, shape); }
    static auto clap_pages() -> const std::vector<Page>& { return _store.clap; }

private:

    struct Store {
        Spec spec{};
        std::string problem{};
        std::vector<Page> clap{};
    };

    static auto make_store() -> Store
    {
        const auto& specs = Param_infos::param_specs();
        auto store = Store{};
        if constexpr (Model<Surface_model>) store.spec = Surface_model::build();
        else store.spec = from_tree(Param_infos::param_tree(), specs);
        store.problem = validate(store.spec, specs);
        if (!store.problem.empty()) { // Hosts get the tree's instead; the contract checks fail.
            std::fprintf(stderr, "[tiny] models/surface.hpp: %s\n", store.problem.c_str());
            store.spec = from_tree(Param_infos::param_tree(), specs);
        }
        store.clap = flow(store.spec, shapes::clap_remote);
        return store;
    }

    inline static const Store _store = make_store();
};

} // namespace tiny::surface
