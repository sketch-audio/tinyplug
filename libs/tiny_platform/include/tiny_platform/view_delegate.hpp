#pragma once

#include <atomic>
#include <functional>
#include <utility>

#include <tiny_core/tiny_core.hpp>

namespace tiny {

class Window_context; // Keep it out of the headers.

class View_delegate {
public:

    View_delegate(Rect_size initial_size, Draw_callback callback);
    ~View_delegate();

    auto assign_context(std::unique_ptr<Window_context> context) -> void;

    auto set_drawable(void* drawable) -> void; // macOS 14
    auto draw(const User_interaction& interaction, const Time_point& time_now) -> void;
    auto set_dark(bool dark) -> void; // The host's or system's appearance, from the platform view: each frame's View_context::dark.
    auto invalidate_context() -> void;
    auto rebuild_context(void* native_handle) -> void; // A fresh surface (macOS: layer, device, Skia) for one that stopped drawing.
    auto detach() -> void; // Its owner is gone: draw and notify become no-ops, the context goes.

    auto on_resize(const Rect_size& size) -> void;
    auto get_size() const -> Rect_size;

private:

    Rect_size _size{}; // Logical
    double _scale{1};
    Draw_callback _draw{};
    bool _dark{};

    std::unique_ptr<Window_context> _context{nullptr};
    
    auto resize_context() -> void;
    auto destroy_context() -> void;

};

} // namespace tiny
