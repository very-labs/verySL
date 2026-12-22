#include "vsl/compose/composer.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>

int main() {
    using namespace vsl;
    using Clock = std::chrono::steady_clock;
    std::string input = "package /bench\nusing /common\n";
    for (int i = 0; i < 10000; ++i)
        input += "Item" + std::to_string(i) + ": Config { x = 1, y = 2 }\n";
    const auto parsed = text::parse_text(input);
    if (parsed.diags.has_errors()) return 1;
    const auto& base = parsed.model;
    const auto measure = [&](std::string_view scenario, const Model& target, size_t expected_roots) {
        std::vector<double> times;
        Model patch;
        // Batch self-comparisons so the clock resolution doesn't dominate.
        const int batch = &target == &base ? 32 : 1;
        for (int i = 0; i < 10; ++i) {
            const auto start = Clock::now();
            for (int j = 0; j < batch; ++j)
                patch = compose::compute_sparse_over(base, target);
            auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start);
            if (i) times.push_back(elapsed.count() / batch);
        }
        const auto composed = compose::compose_models({base, patch});
        if (patch.root_entries.size() != expected_roots || !composed.ok ||
            !composed.model.structural_equals(target)) return false;
        std::sort(times.begin(), times.end());
        std::cout << scenario << " median_ms=" << times[times.size() / 2]
                  << " roots=" << patch.root_entries.size() << '\n';
        return true;
    };
    if (!measure("unchanged (same object)", base, 0)) return 2;
    auto other = text::parse_text(input);
    if (other.diags.has_errors()) return 1;
    if (!measure("unchanged (reparsed)", other.model, 0)) return 2;
    std::swap(other.model.root_entries.front(), other.model.root_entries.back());
    if (!measure("root reorder", other.model, base.root_entries.size() + 1)) return 2;
    input.replace(input.rfind("x = 1"), 5, "x = 3");
    auto edit = text::parse_text(input);
    if (edit.diags.has_errors()) return 1;
    if (!measure("one field", edit.model, 1)) return 2;
}
