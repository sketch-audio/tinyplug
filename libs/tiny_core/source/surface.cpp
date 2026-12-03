#include <tiny_core/surface.hpp>

#include <algorithm>
#include <set>

namespace tiny::surface {

namespace {

auto visible(const params::Spec& spec) -> bool
{
    return spec.policy == params::Policy::Automation || spec.policy == params::Policy::Control;
}

} // namespace

auto flow(const Spec& spec, const Shape& shape) -> std::vector<Page>
{
    const auto per_line = std::max<uint32_t>(shape.per_line, 1);
    const auto lines_per_page = std::max<uint32_t>(shape.lines, 1);
    const auto by_rows = shape.direction == Shape::Lines::Rows;

    auto pages = std::vector<Page>{};
    auto page_groups = std::vector<std::vector<std::pair<std::size_t, int>>>{}; // (group, part) starting on each page
    auto used = lines_per_page; // Lines used on the last page: full, so the first group opens one.

    auto open_page = [&] {
        pages.push_back(Page{
            .rows = by_rows ? lines_per_page : per_line,
            .cols = by_rows ? per_line : lines_per_page,
            .cells = std::vector<std::optional<uint32_t>>(static_cast<std::size_t>(lines_per_page) * per_line),
        });
        page_groups.emplace_back();
        used = 0;
    };
    auto place = [&](uint32_t line, uint32_t slot, uint32_t address) {
        auto& page = pages.back();
        const auto row = by_rows ? line : slot;
        const auto col = by_rows ? slot : line;
        page.cells[static_cast<std::size_t>(row) * page.cols + col] = address;
    };

    for (auto g = std::size_t{}; g < spec.groups.size(); ++g) {
        const auto& params = spec.groups[g].params;
        if (params.empty()) continue;
        const auto lines = static_cast<uint32_t>((params.size() + per_line - 1) / per_line);
        // A group that fits on a page doesn't straddle one; a larger one starts a page of its own.
        if (used + lines > lines_per_page && (lines <= lines_per_page || used > 0)) open_page();
        auto part = 1;
        page_groups.back().emplace_back(g, part);
        for (auto i = std::size_t{}; i < params.size(); ++i) {
            if (i % per_line == 0) {
                if (used == lines_per_page) { // A group larger than a page continues on the next.
                    open_page();
                    page_groups.back().emplace_back(g, ++part);
                }
                ++used;
            }
            place(used - 1, static_cast<uint32_t>(i % per_line), params[i].address);
        }
    }

    for (auto p = std::size_t{}; p < pages.size(); ++p) {
        auto& page = pages[p];
        for (const auto& [g, part] : page_groups[p]) {
            const auto& name = spec.groups[g].name;
            const auto label = part > 1 ? name + " " + std::to_string(part) : name;
            if (page.section.empty()) page.section = name;
            page.name += page.name.empty() ? label : " / " + label;
        }
    }
    if (shape.max_pages > 0 && pages.size() > shape.max_pages) pages.resize(shape.max_pages);
    return pages;
}

auto overview(const Spec& spec, std::size_t count) -> std::vector<uint32_t>
{
    auto out = std::vector<uint32_t>{};
    auto take = [&](uint32_t address) {
        if (out.size() < count && std::ranges::find(out, address) == out.end()) out.push_back(address);
    };
    for (const auto& param : spec.ranking) take(param.address);
    for (const auto& group : spec.groups) {
        for (const auto& param : group.params) take(param.address);
    }
    return out;
}

auto from_tree(const params::Node& tree, std::span<const params::Spec> by_address) -> Spec
{
    auto spec = Spec{};
    auto walk = [&](const auto& self, const params::Group& group, bool root) -> void {
        auto own = Group{.name = root ? (group.name.empty() ? "Main" : group.name) : group.name};
        for (const auto& node : group.nodes) {
            if (const auto* param = std::get_if<params::Spec>(&node)) {
                const auto address = param->identity.address;
                if (address < by_address.size() && visible(by_address[address])) own.params.push_back(Param{address});
            }
        }
        if (!own.params.empty()) spec.groups.push_back(std::move(own));
        for (const auto& node : group.nodes) {
            if (const auto* child = std::get_if<params::Group>(&node)) self(self, *child, false);
        }
    };
    if (const auto* root = std::get_if<params::Group>(&tree)) walk(walk, *root, true);
    else if (const auto* param = std::get_if<params::Spec>(&tree); param && visible(*param)) {
        spec.groups.push_back(Group{.name = "Main", .params = {Param{param->identity.address}}});
    }
    return spec;
}

auto validate(const Spec& spec, std::span<const params::Spec> by_address) -> std::string
{
    auto check = [&](const Param& param, std::set<uint32_t>& seen, const char* where) -> std::string {
        if (param.address >= by_address.size()) return std::string{where} + " names address " + std::to_string(param.address) + ", outside the model";
        const auto& p = by_address[param.address];
        if (!visible(p)) return std::string{where} + " names '" + p.name + "', which is hidden from hosts";
        if (!seen.insert(param.address).second) return std::string{where} + " names '" + p.name + "' twice";
        return {};
    };
    auto grouped = std::set<uint32_t>{};
    for (const auto& group : spec.groups) {
        if (group.params.empty()) return "group '" + group.name + "' is empty";
        for (const auto& param : group.params) {
            if (auto problem = check(param, grouped, "a group"); !problem.empty()) return problem;
        }
    }
    auto ranked = std::set<uint32_t>{};
    for (const auto& param : spec.ranking) {
        if (auto problem = check(param, ranked, "the ranking"); !problem.empty()) return problem;
    }
    return {};
}

auto preview(std::span<const Page> pages, std::span<const params::Spec> by_address) -> std::string
{
    constexpr auto width = std::size_t{12};
    auto label = [&](const std::optional<uint32_t>& cell) -> std::string {
        if (!cell) return "";
        if (*cell >= by_address.size()) return "?";
        const auto& spec = by_address[*cell];
        auto text = spec.short_name.empty() ? spec.name : spec.short_name;
        return text.size() > width ? text.substr(0, width) : text;
    };
    auto out = std::string{};
    for (auto p = std::size_t{}; p < pages.size(); ++p) {
        const auto& page = pages[p];
        out += std::to_string(p + 1) + ". " + page.name + "\n";
        auto rule = std::string{"+"};
        for (auto c = uint32_t{}; c < page.cols; ++c) rule += std::string(width + 2, '-') + "+";
        out += rule + "\n";
        for (auto r = uint32_t{}; r < page.rows; ++r) {
            out += "|";
            for (auto c = uint32_t{}; c < page.cols; ++c) {
                const auto text = label(page.cells[static_cast<std::size_t>(r) * page.cols + c]);
                out += " " + text + std::string(width - text.size(), ' ') + " |";
            }
            out += "\n" + rule + "\n";
        }
    }
    return out;
}

} // namespace tiny::surface
