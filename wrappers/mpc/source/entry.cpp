#include "effect.hpp"

// The one export: the MPC (and host_sim) call it once per instance.
extern "C" __attribute__((visibility("default"))) auto VSTPluginMain(audioMasterCallback host) -> AEffect*
{
    if (!host || host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.f) == 0) return nullptr;
    try {
        return (new tiny::mpc::Effect{host})->effect();
    }
    catch (...) {
        return nullptr;
    }
}
