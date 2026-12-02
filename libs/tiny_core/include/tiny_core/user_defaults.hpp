#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

#include <nlohmann/json.hpp>

#include "tiny_input.hpp" // Rect_size

// What the user chose for every new instance of a plug-in: a default preset and a default window size, one
// file each in a folder every instance can write (tinyplug's `user_defaults::directory()` names it). The model-free
// half: read and write, given the folder. A read never throws and treats anything it can't use (missing,
// unreadable, too large, not JSON, the wrong shape) as no choice. A write replaces the file whole (a temporary
// file, then a rename), so a reader in another instance or process sees the old file or the new one, never part.
// Main thread or any non-audio thread; never the audio thread (file I/O).

namespace tiny::user_defaults::files {

inline constexpr auto preset_file = "default_preset.json";
inline constexpr auto window_file = "default_window.json";

// A default preset larger than this is ignored: no preset is this big, and a read at instantiation must stay quick.
inline constexpr auto max_preset_bytes = std::uintmax_t{16} << 20;

// The default preset in `dir`, as preset JSON (`State_adapter::preset_state`). Cached per process by the
// file's path, modification time and size, so a session that opens many instances parses it once.
auto read_preset(const std::filesystem::path& dir) -> std::optional<nlohmann::ordered_json>;
auto write_preset(const std::filesystem::path& dir, const nlohmann::ordered_json& preset) -> bool;
auto has_preset(const std::filesystem::path& dir) -> bool;
auto clear_preset(const std::filesystem::path& dir) -> bool; // True when no default remains.

// The default window size in `dir`: positive width and height, or nothing.
auto read_window(const std::filesystem::path& dir) -> std::optional<Rect_size>;
auto write_window(const std::filesystem::path& dir, Rect_size size) -> bool;
auto clear_window(const std::filesystem::path& dir) -> bool; // True when no default remains.

} // namespace tiny::user_defaults::files
