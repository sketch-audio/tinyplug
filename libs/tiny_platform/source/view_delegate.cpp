#include <tiny_platform/view_delegate.hpp>

#include <tiny_platform/window_context.hpp>

namespace tiny {

View_delegate::View_delegate(Rect_size initial_size, Draw_callback callback)
    : _size{initial_size}, _draw{std::move(callback)}
{
}

View_delegate::~View_delegate()
{
    this->destroy_context();
}

auto View_delegate::assign_context(std::unique_ptr<Window_context> context) -> void
{
    this->destroy_context();
    _context = std::move(context);
    this->resize_context();
}

auto View_delegate::set_drawable(void* drawable) -> void
{
    if (!_context) return; // Matches `draw` — a display-link update can outrace teardown.
    _context->set_drawable(drawable);
}

auto View_delegate::draw(const User_interaction& interaction, const Time_point& time_now) -> void
{
    if (!_context) return;
    _context->begin_draw();
    [[maybe_unused]] auto on_exit = Deferred{[this]() { _context->end_draw(); }};

    auto canvas = _context->get_canvas();
    if (!canvas.skia_canvas) return;

    auto view_context = View_context{
        .time_now = time_now,
        .interaction = interaction,
        .canvas = canvas.skia_canvas,
        .logical_size = _size,
        .scale = _scale,
        .dark = _dark,
    };
    _draw(view_context);
}

auto View_delegate::set_dark(bool dark) -> void
{
    _dark = dark;
}

auto View_delegate::invalidate_context() -> void
{
    this->destroy_context();
}

auto View_delegate::rebuild_context(void* native_handle) -> void
{
    if (!_context) return;
    _context->teardown();
    _context->setup({.native_handle = native_handle});
    this->resize_context();
}

auto View_delegate::detach() -> void
{
    _draw = [](View_context&) {};
    this->destroy_context();
}

auto View_delegate::on_resize(const Rect_size& size) -> void
{
    // Now we disallow zero size.
    if (size.w <= 0 || size.h <= 0) return;
    _size = size;
    this->resize_context();
}

auto View_delegate::get_size() const -> Rect_size
{
    return _size;
}

// MARK: - private

auto View_delegate::resize_context() -> void
{
    if (!_context) return;
    _context->on_resized();
    const auto real_size = _context->real_size();
    if (_size.w <= 0 || _size.h <= 0) return; // Don't divide by zero.
    _scale = static_cast<double>(real_size.w) / _size.w;
}

auto View_delegate::destroy_context() -> void
{
    if (_context) {
        _context->teardown();
        _context = nullptr;
    }
}

} // namespace tiny