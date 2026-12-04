#include <tiny_platform/platform_paths.hpp>

#include <system_error>

namespace tiny {

// /tinyplug/user is IndexedDB in a browser (controller.js mounts it), so prefs and user presets persist per site.
auto platform::Paths::format_readable(const std::string& /*bundle_id*/) -> std::filesystem::path
{
    return "/tinyplug/resources";
}

auto platform::Paths::shared_writable(const Subpath& subpath) -> std::filesystem::path
{
    const auto path = std::filesystem::path{"/tinyplug/user"} / subpath.manufacturer / subpath.product;
    auto ec = std::error_code{};
    std::filesystem::create_directories(path, ec);
    return path;
}

} // namespace tiny
