#pragma once

#include <os/log.h>

// Release-build drawing diagnostics: one line per state change, subsystem com.tinyplug.log, category graphics.
namespace tiny::apple_log {

inline auto graphics() -> os_log_t
{
    static const auto log = os_log_create("com.tinyplug.log", "graphics");
    return log;
}

} // namespace tiny::apple_log

#define TINY_GFX_LOG(fmt, ...) os_log(tiny::apple_log::graphics(), fmt, ##__VA_ARGS__)
#define TINY_GFX_INFO(fmt, ...) os_log_info(tiny::apple_log::graphics(), fmt, ##__VA_ARGS__) // Routine events: `log stream --info`.
