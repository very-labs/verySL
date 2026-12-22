#include "artifact_format.hpp"
#include "document_internal.hpp"
#include "metadata_projection.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::abi;
using namespace vsl::artifact;
using View = std::string_view;
using Buffer = std::unique_ptr<vsl_buffer, decltype(vsl_base_api::buffer_release)>;

vsl_status build_impl(const vsl_context* ctx, vsl_package* pkg, vsl_package* types, const vsl_string* space,
                      const vsl_string* type, vsl_buffer** out, vsl_named_diagnostic* diag) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx || !pkg) return VSL_STATUS_ARGUMENT;
        size_t n{};
        if (auto s = package_api().count(pkg, &n)) return s;
        if (!n) return VSL_STATUS_ARGUMENT;
        if (n > UINT32_MAX) return VSL_STATUS_RANGE;
        const auto& links = link_api();
        vsl_links* scan{};
        if (auto s = links.scan(pkg, VSL_LINK_DEFAULT, &scan)) return s;
        std::unique_ptr<vsl_links, decltype(links.release)> guard(scan, links.release);
        size_t total{}, errors{};
        if (auto s = links.count(scan, &total, &errors)) return s;
        for (size_t i = 0; errors && i < total; ++i) {
            vsl_binding binding{};
            if (auto s = links.at(scan, i, &binding)) return s;
            if (binding.status) return binding.status;
        }
        std::vector<MetadataProjection> projections(n);
        if (auto s = project_metadata(pkg, projections)) return s;
        struct Source { View package; std::shared_ptr<const vsl_document> doc; };
        std::map<View, Source> sources;
        for (size_t i = 0; i < n; ++i) {
            vsl_package_source source{};
            vsl_document* raw{};
            if (auto s = package_api().at(pkg, i, &source, &raw)) return s;
            std::shared_ptr<const vsl_document> doc(raw, document_api().release);
            if (projections[i].expanded) doc = std::move(projections[i].expanded);
            View path(source.entry.path.data, source.entry.path.size);
            View package(source.package_name.data, source.package_name.size);
            if (!sources.emplace(path, Source{package, std::move(doc)}).second) return VSL_STATUS_CONFLICT;
        }
        const auto version = types ? typed_magic : magic;
        Writer writer{ctx->max_input, {version.begin(), version.end()}};
        writer.data.resize(header_size);
        writer.number(static_cast<u32>(n));
        for (const auto& [path, source] : sources) {
            writer.field(path);
            writer.field(source.package);
            auto* input = source.doc.get();
            vsl_document named;
            if (!input->model->package_ref) {
                auto parsed = text::parse_text("package " + std::string(source.package) + "\n");
                if (parsed.diags.has_errors() || !parsed.model.package_ref) return VSL_STATUS_INVALID_DATA;
                auto m = *input->model;
                m.package_ref = m.clone_ref_from(parsed.model, parsed.model.package_ref);
                init_arena(*ctx, std::move(m), named);
                input = &named;
            }
            vsl_buffer* encoded{};
            if (auto s = codec_api().encode(input, VSL_ENCODE_SORTED_INDEX | VSL_ENCODE_HASHES, &encoded)) return s;
            Buffer owned(encoded, base_api().buffer_release);
            vsl_bytes bytes{};
            if (auto s = base_api().buffer_view(encoded, &bytes)) return s;
            writer.field({reinterpret_cast<const char*>(bytes.data), bytes.size});
        }
        vsl_delivery_info expected{};
        if (types) {
            if (auto s = pack_types(ctx, types, space, type, writer, expected, diag)) return s;
        }
        auto hash = xxh3_64(writer.data.data() + header_size, writer.data.size() - header_size);
        for (unsigned i = 0; i < 8; ++i) writer.data[magic.size() + i] = static_cast<u8>(hash >> (8 * i));
        vsl_buffer* raw{};
        if (auto s = save(writer.data, &raw)) return s;
        Buffer owned(raw, base_api().buffer_release);
        vsl_artifact* check{};
        if (auto s = artifact_api().open(ctx, raw, &check)) return s;
        std::unique_ptr<vsl_artifact, decltype(vsl_artifact_api::release)> verified(check, artifact_api().release);
        if (types) {
            vsl_delivery_info actual{};
            if (auto s = delivery_api().info(check, &actual)) return s;
            if (actual.layout_hash != expected.layout_hash || actual.defaults_hash != expected.defaults_hash ||
                actual.declaration_count != expected.declaration_count) return VSL_STATUS_INVALID_DATA;
        }
        *out = owned.release();
        return VSL_STATUS_OK;
    });
}
vsl_status VSL_CALL build(const vsl_context* ctx, vsl_package* pkg, vsl_buffer** out) noexcept {
    return build_impl(ctx, pkg, nullptr, nullptr, nullptr, out, nullptr);
}
vsl_status VSL_CALL deliver(const vsl_context* ctx, vsl_package* pkg, vsl_package* types, const vsl_string* space,
                            const vsl_string* type, vsl_buffer** out, vsl_named_diagnostic* diag) noexcept {
    if (diag) *diag = {{SIZE_MAX, 0}, {SIZE_MAX, 0}, 0, 0};
    if (out) *out = nullptr;
    if (!types || !space || !type) return VSL_STATUS_ARGUMENT;
    return build_impl(ctx, pkg, types, space, type, out, diag);
}
}

const vsl_delivery_build_api& vsl::abi::delivery_build_api() noexcept {
    static constexpr vsl_delivery_build_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_DELIVERY_BUILD}, deliver
    };
    return table;
}

const vsl_artifact_build_api& vsl::abi::artifact_build_api() noexcept {
    static constexpr vsl_artifact_build_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_ARTIFACT_BUILD}, build
    };
    return table;
}
