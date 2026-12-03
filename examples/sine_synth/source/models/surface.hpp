#pragma once

#include <tiny_core/tiny_core.hpp>

#include "params.hpp"

namespace tiny::models {

// What hardware and a host's generic views reach: CLAP remote controls, the AU overview, the MPC's Q-Links.
struct Surface {
    static auto build() -> surface::Spec
    {
        using enum Params::Address;
        return {
            .groups = {
                {.name = "Envelope", .params = {Attack, Decay, Sustain, Release}},
                {.name = "Voice", .params = {Level, Vibrato, Mpe}},
            },
            .ranking = {Level, Attack, Release, Vibrato}, // A host's "most important": first N of these.
        };
    }
};
static_assert(surface::Model<Surface>);

} // namespace tiny::models
