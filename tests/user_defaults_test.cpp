// The user defaults' files (`<tiny_core/user_defaults.hpp>`): the default preset and window size a new instance starts
// with, read and written in a folder. Round trips, what counts as no default (missing, damaged, the wrong shape, too
// large), the per-process cache noticing a new file, nothing left behind by a write, and readers that only ever see a
// whole file while another thread replaces it.

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <audio_bench/audio_bench.hpp>
#include <tiny_core/user_defaults.hpp>

namespace {

using audio_bench::Tests;
using audio_bench::expect_true;
namespace files = tiny::user_defaults::files;
namespace fs = std::filesystem;

// A fresh folder per test, removed after.
struct Folder {
    fs::path path{};
    explicit Folder(const char* name) : path{fs::temp_directory_path() / (std::string{"tiny_user_defaults_test_"} + name)}
    {
        fs::remove_all(path);
    }
    ~Folder()
    {
        auto ec = std::error_code{};
        fs::remove_all(path, ec);
    }
};

auto write(const fs::path& path, const std::string& text) -> void
{
    fs::create_directories(path.parent_path());
    auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
    file << text;
}

auto preset(const std::string& name, double depth) -> nlohmann::ordered_json
{
    auto json = nlohmann::ordered_json{};
    json["version"] = 1;
    json["name"] = name;
    json["params"]["depth"] = depth;
    return json;
}

auto add_tests() -> void
{
    Tests::add("preset: none until written, then what was written, then none once cleared", [] {
        const auto dir = Folder{"round_trip"};
        expect_true(!files::read_preset(dir.path) && !files::has_preset(dir.path), "nothing in a folder that doesn't exist");
        expect_true(files::clear_preset(dir.path), "clearing nothing leaves no default");

        const auto start = preset("Start Here", .25);
        expect_true(files::write_preset(dir.path, start), "write");
        expect_true(files::read_preset(dir.path) == start && files::has_preset(dir.path), "read back");

        expect_true(files::clear_preset(dir.path), "clear");
        expect_true(!files::read_preset(dir.path) && !files::has_preset(dir.path), "none after clearing");
    });

    Tests::add("preset: a new file is read anew, the same file isn't re-parsed into something else", [] {
        const auto dir = Folder{"cache"};
        const auto a = preset("A", .1);
        const auto b = preset("Bee, a longer name", .9);
        for (auto n = 0; n < 20; ++n) {
            const auto& want = n % 2 ? b : a;
            expect_true(files::write_preset(dir.path, want), "write");
            expect_true(files::read_preset(dir.path) == want, "the newest file");
            expect_true(files::read_preset(dir.path) == want, "and again, from the cache");
        }
    });

    Tests::add("preset: damaged, the wrong shape, or too large is no default", [] {
        const auto dir = Folder{"damaged"};
        const auto path = dir.path / files::preset_file;
        for (const auto* text : {"", "{", "{ not json", "[1, 2, 3]", "42", "\"a string\"", "null"}) {
            write(path, text);
            expect_true(!files::read_preset(dir.path), std::string{"'"} + text + "' is no default");
        }
        write(path, "{}");
        expect_true(files::read_preset(dir.path) == nlohmann::ordered_json::object(), "an empty object is a preset with nothing in it");

        write(path, "{}");
        fs::resize_file(path, files::max_preset_bytes + 1); // Sparse: no 16 MB written.
        expect_true(!files::read_preset(dir.path), "too large");

        expect_true(!files::write_preset(dir.path, nlohmann::ordered_json::array()), "only an object is written");
        expect_true(!files::write_preset({}, preset("x", 0)) && !files::read_preset({}), "no folder, no default");
    });

    Tests::add("window: positive sizes round trip; anything else is no default", [] {
        const auto dir = Folder{"window"};
        expect_true(!files::read_window(dir.path), "none yet");
        expect_true(files::write_window(dir.path, {613, 411}), "write");
        expect_true(files::read_window(dir.path) == tiny::Rect_size{613, 411}, "read back");
        expect_true(!files::write_window(dir.path, {0, 411}) && !files::write_window(dir.path, {613, -1}), "not a size");
        expect_true(files::read_window(dir.path) == tiny::Rect_size{613, 411}, "a refused write leaves the last");

        const auto path = dir.path / files::window_file;
        for (const auto* text : {"", "{", "{\"width\": 613}", "{\"width\": 0, \"height\": 411}", "{\"width\": -5, \"height\": 411}",
                                 "{\"width\": \"613\", \"height\": 411}", "{\"width\": 61.3, \"height\": 411}",
                                 "{\"width\": 1e12, \"height\": 411}", "[613, 411]"}) {
            write(path, text);
            expect_true(!files::read_window(dir.path), std::string{"'"} + text + "' is no default");
        }
        expect_true(files::clear_window(dir.path) && !files::read_window(dir.path), "cleared");
    });

    Tests::add("write: replaces the file whole and leaves nothing beside it", [] {
        const auto dir = Folder{"tidy"};
        for (auto n = 0; n < 10; ++n) {
            expect_true(files::write_preset(dir.path, preset("P", n / 10.)), "preset");
            expect_true(files::write_window(dir.path, {400 + n, 300}), "window");
        }
        auto names = std::vector<std::string>{};
        for (const auto& entry : fs::directory_iterator{dir.path}) names.push_back(entry.path().filename().string());
        std::ranges::sort(names);
        expect_true(names == std::vector<std::string>{files::preset_file, files::window_file}, "only the two files");
    });

    Tests::add("threads: readers see the old file or the new one while another thread replaces it", [] {
        const auto dir = Folder{"threads"};
        const auto a = preset("A", .1);
        const auto b = preset("B, which is longer, so the two differ in size", .9);
        expect_true(files::write_preset(dir.path, a), "first write");

        auto running = std::atomic<bool>{true};
        auto torn = std::atomic<int>{};
        auto reads = std::atomic<int>{};
        auto readers = std::vector<std::thread>{};
        for (auto t = 0; t < 3; ++t) {
            readers.emplace_back([&] {
                while (running.load(std::memory_order_relaxed)) {
                    const auto got = files::read_preset(dir.path);
                    if (!got || (*got != a && *got != b)) torn.fetch_add(1);
                    reads.fetch_add(1);
                }
            });
        }
        for (auto n = 0; n < 300; ++n) expect_true(files::write_preset(dir.path, n % 2 ? a : b), "write");
        running = false;
        for (auto& r : readers) r.join();
        expect_true(torn.load() == 0, std::to_string(torn.load()) + " of " + std::to_string(reads.load()) + " reads saw no whole file");
    });
}

} // namespace

auto main() -> int
{
    add_tests();
    return Tests::run_all() == 0 ? 0 : 1;
}
