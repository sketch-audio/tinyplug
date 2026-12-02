#include "tiny_core/user_defaults.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace tiny::user_defaults::files {

namespace {

namespace fs = std::filesystem;

// What identifies a file's contents for the cache: its time and size.
struct Stamp {
    fs::file_time_type time{};
    std::uintmax_t size{};
    auto operator==(const Stamp&) const -> bool = default;
};

auto stamp(const fs::path& path) -> std::optional<Stamp>
{
    auto ec = std::error_code{};
    const auto time = fs::last_write_time(path, ec);
    if (ec) return std::nullopt;
    const auto size = fs::file_size(path, ec);
    if (ec) return std::nullopt;
    return Stamp{time, size};
}

// Whole file into memory, or nothing: up to `max` bytes, to the end of whichever file the open found.
auto read_all(const fs::path& path, std::uintmax_t max) -> std::optional<std::string>
{
    auto file = std::ifstream{path, std::ios::binary};
    if (!file) return std::nullopt;
    auto text = std::string{};
    char buffer[4096];
    while (file.read(buffer, sizeof buffer) || file.gcount() > 0) {
        text.append(buffer, static_cast<size_t>(file.gcount()));
        if (text.size() > max) return std::nullopt;
    }
    if (file.bad()) return std::nullopt;
    return text;
}

// The file and the stamp it had when read. A writer may replace it between the stamp and the open: the text then
// doesn't match the stamp's size, and it's read again. (Same size, different text, is cached under the old stamp, and
// the next read notices the new one.) `max` guards against a file that isn't ours.
auto read_stamped(const fs::path& path, std::uintmax_t max) -> std::optional<std::pair<std::string, Stamp>>
{
    for (auto attempt = 0; attempt < 4; ++attempt) {
        const auto before = stamp(path);
        if (!before || before->size > max) return std::nullopt;
        auto text = read_all(path, max);
        if (!text) return std::nullopt;
        if (text->size() == before->size) return std::pair{std::move(*text), *before};
    }
    return std::nullopt;
}

auto parse(const std::string& text) -> std::optional<nlohmann::ordered_json>
{
    auto json = nlohmann::ordered_json::parse(text, nullptr, false);
    if (json.is_discarded() || !json.is_object()) return std::nullopt;
    return json;
}

// A name no other writer uses at the same time: this process's counter and the clock.
auto temporary_beside(const fs::path& path) -> fs::path
{
    static auto counter = std::atomic<std::uint64_t>{};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto name = path.filename().string();
    name += ".tmp-" + std::to_string(stamp) + "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
    return path.parent_path() / name;
}

// Write `text` to `path` whole: a temporary file beside it, then a rename over it.
auto replace_file(const fs::path& path, const std::string& text) -> bool
{
    auto ec = std::error_code{};
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;

    const auto temporary = temporary_beside(path);
    {
        auto file = std::ofstream{temporary, std::ios::binary | std::ios::trunc};
        if (!file) return false;
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        file.flush();
        if (!file) {
            file.close();
            fs::remove(temporary, ec);
            return false;
        }
    }
    // Windows refuses to replace a file another process has open (a reader, briefly): try again a few times.
    for (auto attempt = 0; attempt < 5; ++attempt) {
        ec.clear();
        fs::rename(temporary, path, ec);
        if (!ec) break;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    if (ec) {
        auto ignored = std::error_code{};
        fs::remove(temporary, ignored);
        return false;
    }
    return true;
}

auto remove_file(const fs::path& path) -> bool
{
    auto ec = std::error_code{};
    fs::remove(path, ec);
    return !ec && !fs::exists(path, ec);
}

// The last preset parsed, by what identifies its file's contents.
struct Preset_cache {
    std::mutex mutex{};
    fs::path path{};
    Stamp stamp{};
    std::optional<nlohmann::ordered_json> preset{};
    bool valid{};
};

auto preset_cache() -> Preset_cache&
{
    static auto cache = Preset_cache{};
    return cache;
}

namespace keys {
    inline constexpr auto width = "width";
    inline constexpr auto height = "height";
}

} // namespace

auto read_preset(const fs::path& dir) -> std::optional<nlohmann::ordered_json>
{
    if (dir.empty()) return std::nullopt;
    const auto path = dir / preset_file;
    const auto now = stamp(path);
    if (!now) return std::nullopt;

    auto& cache = preset_cache();
    const auto lock = std::lock_guard{cache.mutex};
    if (cache.valid && cache.path == path && cache.stamp == *now) return cache.preset;

    const auto read = read_stamped(path, max_preset_bytes);
    if (!read) return std::nullopt; // Not cached: too large, or unreadable for now.
    cache.preset = parse(read->first);
    cache.path = path;
    cache.stamp = read->second;
    cache.valid = true;
    return cache.preset;
}

auto write_preset(const fs::path& dir, const nlohmann::ordered_json& preset) -> bool
{
    if (dir.empty() || !preset.is_object()) return false;
    return replace_file(dir / preset_file, preset.dump(4));
}

auto has_preset(const fs::path& dir) -> bool
{
    return read_preset(dir).has_value();
}

auto clear_preset(const fs::path& dir) -> bool
{
    if (dir.empty()) return true;
    return remove_file(dir / preset_file);
}

auto read_window(const fs::path& dir) -> std::optional<Rect_size>
{
    if (dir.empty()) return std::nullopt;
    const auto file = read_stamped(dir / window_file, 4096);
    if (!file) return std::nullopt;
    const auto json = parse(file->first);
    if (!json) return std::nullopt;

    const auto read = [&](const char* key) -> std::optional<int32_t> {
        const auto it = json->find(key);
        if (it == json->end() || !it->is_number_integer()) return std::nullopt;
        const auto value = it->get<std::int64_t>();
        if (value <= 0 || value > 100'000) return std::nullopt;
        return static_cast<int32_t>(value);
    };
    const auto w = read(keys::width);
    const auto h = read(keys::height);
    if (!w || !h) return std::nullopt;
    return Rect_size{*w, *h};
}

auto write_window(const fs::path& dir, Rect_size size) -> bool
{
    if (dir.empty() || size.w <= 0 || size.h <= 0) return false;
    auto json = nlohmann::ordered_json{};
    json[keys::width] = size.w;
    json[keys::height] = size.h;
    return replace_file(dir / window_file, json.dump(4));
}

auto clear_window(const fs::path& dir) -> bool
{
    if (dir.empty()) return true;
    return remove_file(dir / window_file);
}

} // namespace tiny::user_defaults::files
