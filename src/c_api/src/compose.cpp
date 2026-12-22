#include "document_internal.hpp"
#include "provider_internal.hpp"
#include "vsl/compose/composer.hpp"
#include "vsl/model/validate.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::abi;
using Variants = std::unordered_map<std::string, std::string>;
using Document = std::unique_ptr<vsl_document, decltype(vsl_document_api::release)>;

vsl_status verify(const Model& model) {
    ValidateLimits limits;
    limits.max_depth = 128;
    auto checked = validate(model, limits);
    if (!checked.ok) return checked.deepest > limits.max_depth ? VSL_STATUS_RANGE : VSL_STATUS_INVALID_DATA;
    return model.metadata_errors().empty() ? VSL_STATUS_OK : VSL_STATUS_INVALID_DATA;
}

vsl_status load(const vsl_context& ctx, const vsl_document* doc, Model& layer) {
    if (!doc) return VSL_STATUS_ARGUMENT;
    if (doc->model) layer = *doc->model;
    else {
        if (auto s = input_status(&ctx, &doc->backing)) return s;
        layer = wire::decode({doc->backing.data, doc->backing.size});
    }
    return verify(layer);
}

vsl_status apply_rules(const vsl_document& doc, const vsl_compose_options& opts, vsl_compose_diagnostic& diag,
                       bool want_report) {
    if (!opts.rule_count) return VSL_STATUS_OK;
    const auto& m = *doc.model;
    std::unordered_map<std::string, std::vector<u32>> roots;
    for (auto id : m.root_entries) roots[m.format_ref(m.entries[id].head)].push_back(id);
    for (size_t i = 0; i < opts.rule_count; ++i) {
        diag.rule_index = i;
        const auto& rule = opts.rules[i];
        if (!valid_text(rule.root) || !valid_text(rule.type) || !rule.schema) return VSL_STATUS_ARGUMENT;
        auto pos = roots.find(std::string(rule.root.data, rule.root.size));
        if (pos == roots.end()) return VSL_STATUS_NOT_FOUND;
        const auto& api = schema_api();
        for (u32 root_id : pos->second) {
            vsl_schema_report* report{};
            if (auto s = api.check(rule.schema, &rule.type, &doc, root_id, rule.flags, &report)) return s;
            size_t errors{};
            auto status = api.count(report, &errors);
            if (errors && want_report) diag.report = report;
            else api.report_release(report);
            if (status) return status;
            if (errors) return VSL_STATUS_TYPE;
        }
    }
    diag.rule_index = SIZE_MAX;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL run(const vsl_context* ctx, const vsl_document* const* layers, size_t count,
                        const vsl_compose_options* options, vsl_document** out, vsl_compose_diagnostic* diagnostic) noexcept {
    vsl_compose_diagnostic diag{SIZE_MAX, SIZE_MAX, nullptr};
    auto status = output(out, [&]() -> vsl_status {
        if (!ctx || !layers || !count) return VSL_STATUS_ARGUMENT;
        const vsl_compose_options defaults{sizeof defaults, 0, nullptr, 0, nullptr, 0};
        const auto& opts = options ? *options : defaults;
        if (opts.struct_size < sizeof opts) return VSL_STATUS_BUFFER_TOO_SMALL;
        if (opts.flags & ~VSL_COMPOSE_KEEP_INACTIVE) return VSL_STATUS_UNSUPPORTED;
        if ((opts.variant_count && !opts.variants) || (opts.rule_count && !opts.rules)) return VSL_STATUS_ARGUMENT;
        if (count > PTRDIFF_MAX / sizeof(*layers) || opts.variant_count > PTRDIFF_MAX / sizeof(*opts.variants) ||
            opts.rule_count > PTRDIFF_MAX / sizeof(*opts.rules)) return VSL_STATUS_RANGE;
        Variants selections;
        for (size_t i = 0; i < opts.variant_count; ++i) {
            const auto& v = opts.variants[i];
            if (!valid_text(v.set) || !valid_text(v.value)) return VSL_STATUS_ARGUMENT;
            if (!selections.emplace(std::string(v.set.data, v.set.size), std::string(v.value.data, v.value.size)).second)
                return VSL_STATUS_CONFLICT;
        }
        std::vector<Model> models;
        models.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            diag.layer_index = i;
            if (auto s = load(*ctx, layers[i], models.emplace_back())) return s;
        }
        diag.layer_index = SIZE_MAX;
        auto result = compose::compose_models(models, selections, !(opts.flags & VSL_COMPOSE_KEEP_INACTIVE));
        if (!result.ok) return VSL_STATUS_INVALID_DATA;
        if (auto s = verify(result.model)) return s;
        vsl_document* raw{};
        if (auto s = publish(*ctx, std::move(result.model), &raw)) return s;
        Document owner(raw, document_api().release);
        if (auto s = apply_rules(*raw, opts, diag, diagnostic != nullptr)) return s;
        *out = owner.release();
        return VSL_STATUS_OK;
    });
    if (diagnostic) *diagnostic = diag;
    return status;
}

vsl_status VSL_CALL sparse(const vsl_context* ctx, const vsl_document* base, const vsl_document* edited,
                           vsl_document** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx) return VSL_STATUS_ARGUMENT;
        std::vector<Model> pair(2);
        if (auto s = load(*ctx, base, pair[0])) return s;
        Model target;
        if (auto s = load(*ctx, edited, target)) return s;
        pair[1] = compose::compute_sparse_over(pair[0], target);
        if (auto s = verify(pair[1])) return s;
        auto replay = compose::compose_models(pair);
        if (!replay.ok || !replay.model.structural_equals(target)) return VSL_STATUS_CONFLICT;
        return publish(*ctx, std::move(pair[1]), out);
    });
}
}

const vsl_compose_api& vsl::abi::compose_api() noexcept {
    static constexpr vsl_compose_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_COMPOSE}, run, sparse
    };
    return table;
}
