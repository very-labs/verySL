#include "artifact_format.hpp"
#include "document_internal.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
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
using Doc = std::unique_ptr<vsl_document, decltype(vsl_document_api::release)>;
struct File { View package; Doc doc; };
struct Shape {
    TailKind tail;
    int body, value;
    u64 type, parameters;
    std::vector<u64> arguments;
    bool operator==(const Shape&) const = default;
};
void VSL_CALL release_buffer(void* p) noexcept { base_api().buffer_release(static_cast<vsl_buffer*>(p)); }
}

struct vsl_artifact {
    std::map<View, File> files;
    vsl_delivery_info info{};
    std::unique_ptr<vsl_schema, decltype(vsl_schema_api::release)> schema{nullptr, schema_api().release};
    std::vector<const decltype(files)::value_type*> order;
    std::map<std::pair<View, std::string>, Shape> exports;

    vsl_status index(View package, const Model& m, size_t& budget) {
        if (!m.package_ref || m.format_ref(m.package_ref) != package) return VSL_STATUS_INVALID_DATA;
        std::vector<const std::string*> paths(m.entries.size());
        for (const auto& scope : m.scope_entries()) {
            const auto id = scope.entry_id;
            auto name = m.scope_name(scope);
            View parent = scope.parent_id ? View(*paths.at(scope.parent_id)) : View{};
            if (parent.size() >= budget || name.size() >= budget - parent.size()) return VSL_STATUS_RANGE;
            budget -= parent.size() + name.size() + 1;
            const auto& e = m.entries.at(id);
            auto tail = e.tail;
            u64 type = 0;
            if (tail && m.tails.at(tail).kind == TailKind::Typed) {
                type = hash_type(m, m.tails[tail].a);
                tail = m.tails[tail].b;
            }
            auto body = m.body_container_of(id), value = m.value_of_entry(e);
            Shape shape{tail ? m.tails.at(tail).kind : TailKind::Bare,
                        body ? int(m.containers.at(body).kind) : -1, value ? int(m.values.at(value).kind) : -1,
                        type, e.params ? hash_container(m, e.params) : 0, {}};
            for (u32 j = 0; j < e.typeargs_cnt; ++j)
                shape.arguments.push_back(hash_type(m, m.chld.at(e.typeargs_off + j)));
            auto [it, added] = exports.emplace(std::make_pair(package, std::string(parent) + "/" + name), std::move(shape));
            if (!added) return VSL_STATUS_INVALID_DATA;
            paths.at(id) = &it->first.second;
        }
        return VSL_STATUS_OK;
    }
};

namespace {
vsl_status VSL_CALL open_artifact(const vsl_context* ctx, vsl_buffer* buffer, vsl_artifact** out) noexcept {
    return output(out, [&]() -> vsl_status {
        vsl_bytes bytes{};
        if (auto s = base_api().buffer_view(buffer, &bytes)) return s;
        if (auto s = input_status(ctx, &bytes)) return s;
        Cursor cursor{{reinterpret_cast<const char*>(bytes.data), bytes.size}};
        const auto version = cursor.take(magic.size());
        if (version != magic && version != typed_magic) return VSL_STATUS_INVALID_DATA;
        const auto checksum = cursor.number<u64>();
        if (checksum != xxh3_64(cursor.rest)) return VSL_STATUS_INVALID_DATA;
        const auto count = cursor.number<u32>();
        if (!count || count > cursor.rest.size() / 12) return VSL_STATUS_INVALID_DATA;
        auto result = std::make_unique<vsl_artifact>();
        size_t budget = ctx->max_index;
        View previous;
        for (u32 i = 0; i < count; ++i) {
            const auto path = cursor.field(), package = cursor.field(), payload = cursor.field();
            if (path <= previous || !valid_path(path) || !package.starts_with('/') ||
                package.find_first_of("\r\n\0", 0, 3) != View::npos || payload.empty())
                return VSL_STATUS_INVALID_DATA;
            previous = path;
            auto parsed = text::parse_text("package " + std::string(package) + "\n");
            if (parsed.diags.has_errors() || !parsed.model.package_ref ||
                parsed.model.format_ref(parsed.model.package_ref) != package) return VSL_STATUS_INVALID_DATA;
            const vsl_bytes data{reinterpret_cast<const u8*>(payload.data()), payload.size()};
            if (auto s = base_api().buffer_retain(buffer)) return s;
            vsl_document* raw{};
            if (auto s = document_api().open_external(ctx, &data, release_buffer, buffer, &raw, nullptr)) {
                release_buffer(buffer);
                return s;
            }
            Doc doc(raw, document_api().release);
            if (!(raw->info.flags & VSL_DOC_INDEX)) return VSL_STATUS_INVALID_DATA;
            if (auto s = result->index(package, wire::decode({data.data, data.size}, {false, false}), budget)) return s;
            auto it = result->files.emplace_hint(result->files.end(), path, File{package, std::move(doc)});
            result->order.push_back(&*it);
        }
        if (version == typed_magic) {
            vsl_schema* schema{};
            if (auto s = unpack_types(ctx, cursor, budget, result->info, &schema)) return s;
            result->schema.reset(schema);
        }
        if (!cursor.rest.empty()) return VSL_STATUS_INVALID_DATA;
        *out = result.release();
        return VSL_STATUS_OK;
    });
}
void VSL_CALL drop(vsl_artifact* a) noexcept { delete a; }
vsl_status VSL_CALL count(const vsl_artifact* a, size_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = a ? a->files.size() : 0;
    return a ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
vsl_status VSL_CALL at(const vsl_artifact* a, size_t i, vsl_artifact_entry* entry, vsl_document** doc) noexcept {
    if (doc) *doc = nullptr;
    if (entry) *entry = {};
    if (!a || !entry || !doc) return VSL_STATUS_ARGUMENT;
    if (i >= a->order.size()) return VSL_STATUS_RANGE;
    const auto& [path, file] = *a->order[i];
    if (auto s = document_api().retain(file.doc.get())) return s;
    *entry = {{path.data(), path.size()}, {file.package.data(), file.package.size()}};
    *doc = file.doc.get();
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL find(const vsl_artifact* a, const vsl_string* path, vsl_document** doc) noexcept {
    if (!doc) return VSL_STATUS_ARGUMENT;
    *doc = nullptr;
    if (!a || !path || !path->data || path->size > UINT32_MAX) return VSL_STATUS_ARGUMENT;
    View name(path->data, path->size);
    if (!valid_path(name)) return VSL_STATUS_ARGUMENT;
    auto it = a->files.find(name);
    if (it == a->files.end()) return VSL_STATUS_NOT_FOUND;
    if (auto s = document_api().retain(it->second.doc.get())) return s;
    *doc = it->second.doc.get();
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL compatible(const vsl_artifact* a, const vsl_artifact* b) noexcept {
    if (!a || !b) return VSL_STATUS_ARGUMENT;
    if (a->schema && (!b->schema || a->info.layout_hash != b->info.layout_hash)) return VSL_STATUS_CONFLICT;
    for (const auto& [name, shape] : a->exports) {
        auto it = b->exports.find(name);
        if (it == b->exports.end() || it->second != shape) return VSL_STATUS_CONFLICT;
    }
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL delivery_info(const vsl_artifact* a, vsl_delivery_info* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!a) return VSL_STATUS_ARGUMENT;
    if (!a->schema) return VSL_STATUS_NOT_FOUND;
    *out = a->info;
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL delivered_schema(const vsl_artifact* a, vsl_schema** out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    if (!a) return VSL_STATUS_ARGUMENT;
    if (!a->schema) return VSL_STATUS_NOT_FOUND;
    if (auto s = retain_schema(a->schema.get())) return s;
    *out = a->schema.get();
    return VSL_STATUS_OK;
}
}

const vsl_delivery_api& vsl::abi::delivery_api() noexcept {
    static constexpr vsl_delivery_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_DELIVERY}, delivery_info, delivered_schema
    };
    return table;
}

const vsl_artifact_api& vsl::abi::artifact_api() noexcept {
    static constexpr vsl_artifact_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_ARTIFACT}, open_artifact, drop, count, at, find, compatible
    };
    return table;
}
