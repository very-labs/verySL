#include "document_internal.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/diag.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/model_view.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using vsl::abi::base_api;

vsl_status VSL_CALL context_create(const vsl_context_options* options, vsl_context** out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    vsl_context ctx;
    if (options) {
        if (options->struct_size < sizeof(*options)) return VSL_STATUS_BUFFER_TOO_SMALL;
        if (options->arena_flags & ~(VSL_DOC_INDEX | VSL_DOC_HASHES)) return VSL_STATUS_UNSUPPORTED;
        ctx.flags = options->arena_flags;
        if (options->max_input_bytes) ctx.max_input = std::min(ctx.max_input, options->max_input_bytes);
        if (options->max_index_bytes) ctx.max_index = options->max_index_bytes;
    }
    *out = new (std::nothrow) vsl_context(ctx);
    return *out ? VSL_STATUS_OK : VSL_STATUS_NO_MEMORY;
}

void VSL_CALL context_release(vsl_context* ctx) noexcept { delete ctx; }

vsl_status invalid(vsl_buffer** error, std::string_view text) noexcept {
    if (error) {
        vsl_bytes bytes{reinterpret_cast<const uint8_t*>(text.data()), text.size()};
        base_api().buffer_copy(&bytes, error);
    }
    return VSL_STATUS_INVALID_DATA;
}

template<class F>
vsl_status create(const vsl_context* ctx, vsl_document** out, vsl_buffer** error, F init) noexcept {
    if (error) *error = nullptr;
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    if (!ctx) return VSL_STATUS_ARGUMENT;
    try {
        auto doc = std::make_unique<vsl_document>();
        auto status = init(*doc);
        if (status == VSL_STATUS_OK) *out = doc.release();
        return status;
    } catch (const std::bad_alloc&) { return VSL_STATUS_NO_MEMORY; }
      catch (const std::length_error&) { return VSL_STATUS_RANGE; }
      catch (const std::exception& e) { return invalid(error, e.what()); }
      catch (...) { return VSL_STATUS_INTERNAL; }
}

void build_paths(vsl_document& doc, size_t remaining) {
    const auto& m = *doc.model;
    auto base = m.package_ref ? m.format_ref(m.package_ref) : std::string{};
    auto& paths = doc.paths;
    std::vector<size_t> slots(m.entries.size());
    for (const auto& item : m.scope_entries()) {
        const auto& prefix = item.parent_id ? paths[slots[item.parent_id]].first : base;
        const auto segment = m.scope_name(item);
        if (prefix.size() >= remaining || segment.size() >= remaining - prefix.size())
            throw std::length_error("index byte budget");
        remaining -= prefix.size() + 1 + segment.size();
        slots[item.entry_id] = paths.size();
        paths.emplace_back(prefix + "/" + segment, item.entry_id);
    }
    std::sort(paths.begin(), paths.end());
    for (size_t i = 1; i < paths.size(); ++i)
        if (paths[i - 1].first == paths[i].first) throw std::invalid_argument("duplicate address");
}

vsl_status VSL_CALL parse(const vsl_context* ctx, const vsl_string* input, vsl_document** out,
                          vsl_buffer** error) noexcept {
    return create(ctx, out, error, [&](vsl_document& doc) -> vsl_status {
        if (!input || (!input->data && input->size)) return VSL_STATUS_ARGUMENT;
        if (input->size > ctx->max_input) return VSL_STATUS_RANGE;
        auto parsed = text::parse_text({input->data ? input->data : "", input->size});
        for (const auto& d : parsed.diags.items) {
            if (d.severity != text::Severity::Error) continue;
            return invalid(error, d.code + " (" + std::to_string(d.line) + ":" +
                           std::to_string(d.col) + "): " + d.message);
        }
        abi::init_arena(*ctx, std::move(parsed.model), doc);
        return VSL_STATUS_OK;
    });
}

vsl_status open_bytes(const vsl_context& ctx, const vsl_bytes& bytes, vsl_document& doc) {
    if (!bytes.data && bytes.size) return VSL_STATUS_ARGUMENT;
    if (bytes.size > ctx.max_input) return VSL_STATUS_RANGE;
    const auto& v = doc.view.emplace(wire::VslbView::open_verified({bytes.data, bytes.size}));
    doc.backing = bytes;
    doc.info = {VSL_DOC_VIEW, v.root_entry_count(), v.metadata_decl_count(), v.entry_count()};
    if (v.has_index()) doc.info.flags |= VSL_DOC_INDEX;
    if (v.has_hashes()) doc.info.flags |= VSL_DOC_HASHES;
    return VSL_STATUS_OK;
}

void VSL_CALL drop_buffer(void* raw) noexcept { base_api().buffer_release(static_cast<vsl_buffer*>(raw)); }

vsl_status VSL_CALL open_view(const vsl_context* ctx, vsl_buffer* buffer, vsl_document** out,
                              vsl_buffer** error) noexcept {
    return create(ctx, out, error, [&](vsl_document& doc) -> vsl_status {
        vsl_bytes bytes{};
        if (base_api().buffer_view(buffer, &bytes)) return VSL_STATUS_ARGUMENT;
        if (auto status = open_bytes(*ctx, bytes, doc)) return status;
        if (auto status = base_api().buffer_retain(buffer)) return status;
        doc.drop = drop_buffer;
        doc.user = buffer;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL open_external(const vsl_context* ctx, const vsl_bytes* input,
                                  vsl_release_bytes_fn drop, void* user, vsl_document** out,
                                  vsl_buffer** error) noexcept {
    return create(ctx, out, error, [&](vsl_document& doc) -> vsl_status {
        if (!input || !drop) return VSL_STATUS_ARGUMENT;
        if (auto status = open_bytes(*ctx, *input, doc)) return status;
        doc.drop = drop;
        doc.user = user;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL info(const vsl_document* doc, vsl_document_info* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = doc ? doc->info : vsl_document_info{};
    return doc ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL find(const vsl_document* doc, const vsl_string* address, u32* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!doc || !address || !address->data || !address->size) return VSL_STATUS_ARGUMENT;
    if (address->size > UINT32_MAX) return VSL_STATUS_RANGE;
    if (!(doc->info.flags & VSL_DOC_INDEX)) return VSL_STATUS_UNSUPPORTED;
    const std::string_view path(address->data, address->size);
    if (doc->view) *out = doc->view->find_entry(path);
    else {
        const auto& paths = doc->paths;
        auto pos = std::lower_bound(paths.begin(), paths.end(), path,
                                    [](const auto& item, auto key) { return item.first < key; });
        if (pos != paths.end() && pos->first == path) *out = pos->second;
    }
    return *out ? VSL_STATUS_OK : VSL_STATUS_NOT_FOUND;
}

vsl_status VSL_CALL child_at(const vsl_document* doc, u32 parent, u32 index, u32* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!doc) return VSL_STATUS_ARGUMENT;
    if (parent > doc->info.entry_count) return VSL_STATUS_RANGE;
    if (doc->view) {
        const auto& v = *doc->view;
        *out = parent ? v.container_entry_at(v.tail_body_container(v.entry_tail(parent)), index)
                      : v.root_entry_id(index);
    } else *out = wire::ModelView(*doc->model).child_at(parent, index);
    return *out ? VSL_STATUS_OK : VSL_STATUS_RANGE;
}

vsl_status VSL_CALL metadata_at(const vsl_document* doc, u32 index, u32* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!doc) return VSL_STATUS_ARGUMENT;
    if (index >= doc->info.metadata_count) return VSL_STATUS_RANGE;
    *out = doc->view ? doc->view->metadata_decl_id(index) : doc->model->metadata_decls[index];
    return VSL_STATUS_OK;
}

vsl_string slice(std::string_view s) { return {s.data(), s.size()}; }

std::string_view type_name(const Model& m, const EntryRec& entry) {
    if (!entry.tail || m.tails[entry.tail].kind != TailKind::Typed) return {};
    const auto& type = m.types[m.tails[entry.tail].a];
    if (type.kind != TypeKind::Named || !type.a) return {};
    const auto& ref = m.refs[type.a];
    if (!ref.parts_cnt) return {};
    return m.str(m.parts[m.chld[ref.parts_off + ref.parts_cnt - 1]].name);
}

vsl_status VSL_CALL read_entry(const vsl_document* doc, u32 id, vsl_entry_info* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!doc) return out->status = VSL_STATUS_ARGUMENT;
    out->id = id;
    if (!id || id > doc->info.entry_count) return out->status = VSL_STATUS_RANGE;
    u32 body = 0, value = 0;
    ContainerKind kind{};
    ValueKind tag{};
    u64 payload = 0;
    if (doc->view) {
        const auto& v = *doc->view;
        out->name = slice(v.entry_name(id));
        out->type_name = slice(v.entry_type_name(id));
        out->mount_count = v.entry_mount_count(id);
        out->hash = v.entry_hash_at(id);
        body = v.tail_body_container(v.entry_tail(id));
        if (body) {
            kind = v.container_kind(body);
            out->child_count = v.container_entry_count(body);
        }
        value = v.entry_value_id(id);
        if (value) {
            tag = static_cast<ValueKind>(v.value_kind(value));
            payload = v.value_payload(value);
        }
    } else {
        const auto& m = *doc->model;
        const auto& entry = m.entries[id];
        out->name = slice(wire::ModelView(m).name(id));
        out->type_name = slice(type_name(m, entry));
        out->mount_count = entry.mounts_cnt;
        if (!doc->hashes.empty()) out->hash = doc->hashes[id];
        body = m.body_container_of(entry);
        if (body) {
            kind = m.containers[body].kind;
            out->child_count = m.containers[body].entries_cnt;
        }
        value = m.value_of_entry(entry);
        if (value) {
            tag = m.values[value].kind;
            payload = m.values[value].payload;
        }
    }
    if (body) {
        switch (kind) {
            case ContainerKind::Brace: out->body_kind = VSL_BODY_OBJECT; break;
            case ContainerKind::Bracket: out->body_kind = VSL_BODY_LIST; break;
            case ContainerKind::Paren: out->body_kind = VSL_BODY_PAREN; break;
            default: return out->status = VSL_STATUS_INVALID_DATA;
        }
    }
    if (!value) {
        if (body) out->value_kind = VSL_VALUE_CONTAINER;
        return VSL_STATUS_OK;
    }
    switch (tag) {
        case ValueKind::Null: out->value_kind = VSL_VALUE_NULL; break;
        case ValueKind::Int:
            out->value_kind = VSL_VALUE_INT;
            out->int_value = std::bit_cast<int64_t>(payload);
            break;
        case ValueKind::Float:
            out->value_kind = VSL_VALUE_FLOAT;
            out->float_value = std::bit_cast<double>(payload);
            break;
        case ValueKind::String: {
            out->value_kind = VSL_VALUE_STRING;
            const auto sid = static_cast<u32>(payload);
            out->string_value = slice(doc->view ? doc->view->string_at(sid) : doc->model->str(sid));
            break;
        }
        case ValueKind::NaN: out->value_kind = VSL_VALUE_NAN; break;
        case ValueKind::Inf: out->value_kind = VSL_VALUE_INF; break;
        case ValueKind::NegInf: out->value_kind = VSL_VALUE_NEG_INF; break;
        case ValueKind::Ref: out->value_kind = VSL_VALUE_REF; break;
        case ValueKind::Container: out->value_kind = VSL_VALUE_CONTAINER; break;
        case ValueKind::Mount: out->value_kind = VSL_VALUE_MOUNT; break;
        case ValueKind::Entry: out->value_kind = VSL_VALUE_ENTRY; break;
        case ValueKind::Eval: out->value_kind = VSL_VALUE_EVAL; break;
        default: return out->status = VSL_STATUS_INVALID_DATA;
    }
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL read_many(const vsl_document* doc, const u32* ids, size_t count,
                              vsl_entry_info* out, size_t capacity, size_t* required) noexcept {
    if (!required) return VSL_STATUS_ARGUMENT;
    *required = 0;
    if (!doc || (!ids && count)) return VSL_STATUS_ARGUMENT;
    if (count > SIZE_MAX / sizeof(*out)) return VSL_STATUS_RANGE;
    *required = count;
    if (capacity < count) return VSL_STATUS_BUFFER_TOO_SMALL;
    if (!out && count) return VSL_STATUS_ARGUMENT;
    for (size_t i = 0; i < count; ++i) read_entry(doc, ids[i], out + i);
    return VSL_STATUS_OK;
}
}

void vsl::abi::init_arena(const vsl_context& ctx, Model&& model, vsl_document& doc) {
    const auto& m = doc.model.emplace(std::move(model));
    doc.info = {ctx.flags, static_cast<u32>(m.root_entries.size()),
                static_cast<u32>(m.metadata_decls.size()), static_cast<u32>(m.entries.size() - 1)};
    if (ctx.flags & VSL_DOC_INDEX) build_paths(doc, ctx.max_index);
    if (ctx.flags & VSL_DOC_HASHES) doc.hashes = compute_hashes(m).entry_hashes;
}

vsl_status vsl::abi::publish(const vsl_context& ctx, Model&& model, vsl_document** out) {
    auto doc = std::make_unique<vsl_document>();
    init_arena(ctx, std::move(model), *doc);
    *out = doc.release();
    return VSL_STATUS_OK;
}

const vsl_document_api& vsl::abi::document_api() noexcept {
    static constexpr vsl_document_api table = {
        {sizeof(vsl_document_api), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_DOCUMENT},
        context_create, context_release, parse, open_view, open_external,
        retain<vsl_document>, release<vsl_document>, info, find, child_at, metadata_at, read_entry, read_many
    };
    return table;
}
