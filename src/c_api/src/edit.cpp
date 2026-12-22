#include "document_internal.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

namespace {
using namespace vsl;
using namespace vsl::abi;

vsl_status VSL_CALL decode(const vsl_context* ctx, const vsl_bytes* input, vsl_document** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (auto s = input_status(ctx, input)) return s;
        return publish(*ctx, wire::decode({input->data, input->size}), out);
    });
}

vsl_status VSL_CALL materialize(const vsl_context* ctx, const vsl_document* doc, vsl_document** out) noexcept {
    return copy_document(ctx, doc, out);
}

vsl_status VSL_CALL encode(const vsl_document* doc, u32 flags, vsl_buffer** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!doc) return VSL_STATUS_ARGUMENT;
        constexpr u32 indexes = VSL_ENCODE_HASH_INDEX | VSL_ENCODE_SORTED_INDEX;
        if (!doc->model || flags & ~(indexes | VSL_ENCODE_HASHES | VSL_ENCODE_SPANS | VSL_ENCODE_SOURCE))
            return VSL_STATUS_UNSUPPORTED;
        if ((flags & indexes) == indexes) return VSL_STATUS_ARGUMENT;
        wire::EncodeOptions options;
        options.include_hashes = flags & VSL_ENCODE_HASHES;
        options.include_spans = flags & VSL_ENCODE_SPANS;
        options.include_source = flags & VSL_ENCODE_SOURCE;
        options.include_index = flags & indexes;
        options.index_kind = flags & VSL_ENCODE_HASH_INDEX ? wire::IndexKind::Hash : wire::IndexKind::Sorted;
        return save(wire::encode(*doc->model, options), out);
    });
}

vsl_status VSL_CALL print(const vsl_document* doc, vsl_buffer** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!doc) return VSL_STATUS_ARGUMENT;
        if (!doc->model) return VSL_STATUS_UNSUPPORTED;
        const auto& values = doc->model->values;
        for (size_t i = 1; i < values.size(); ++i)
            if (values[i].kind == ValueKind::Null) return VSL_STATUS_UNSUPPORTED;
        return save(text::print_model(*doc->model), out);
    });
}

vsl_status VSL_CALL format_head(const vsl_document* doc, u32 id, char* dst, size_t cap, size_t* n) noexcept {
    if (!n) return VSL_STATUS_ARGUMENT;
    *n = 0;
    if (!doc) return VSL_STATUS_ARGUMENT;
    if (!doc->model) return VSL_STATUS_UNSUPPORTED;
    if (!id || id > doc->info.entry_count) return VSL_STATUS_RANGE;
    return guarded([&]() -> vsl_status {
        const auto& m = *doc->model;
        auto text = m.format_ref(m.entries[id].head);
        *n = text.size();
        if (cap < *n) return VSL_STATUS_BUFFER_TOO_SMALL;
        if (*n && !dst) return VSL_STATUS_ARGUMENT;
        if (*n) std::memcpy(dst, text.data(), *n);
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL mount_at(const vsl_document* doc, u32 id, u32 index, vsl_mount_info* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!doc) return VSL_STATUS_ARGUMENT;
    if (!id || id > doc->info.entry_count) return VSL_STATUS_RANGE;
    std::string_view name;
    if (doc->view) {
        const auto& v = *doc->view;
        const auto mid = v.entry_mount_at(id, index);
        if (!mid) return VSL_STATUS_RANGE;
        name = v.mount_name(mid);
        out->is_ref = v.mount_is_ref(mid);
    } else {
        const auto& m = *doc->model;
        const auto& entry = m.entries[id];
        if (index >= entry.mounts_cnt) return VSL_STATUS_RANGE;
        const auto& mount = m.mounts[m.chld[entry.mounts_off + index]];
        out->is_ref = mount.is_ref;
        if (mount.path) {
            const auto& ref = m.refs[mount.path];
            if (ref.parts_cnt) name = m.str(m.parts[m.chld[ref.parts_off + ref.parts_cnt - 1]].name);
        }
    }
    out->name = {name.data(), name.size()};
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL expand(const vsl_context* ctx, const vsl_document* doc, vsl_document** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx || !doc) return VSL_STATUS_ARGUMENT;
        if (!doc->model) return VSL_STATUS_UNSUPPORTED;
        auto m = *doc->model;
        if (!m.metadata_errors().empty()) return VSL_STATUS_INVALID_DATA;
        m.materialize_metadata();
        auto result = m.compact();
        result.source.clear();
        if (!validate(result).ok) return VSL_STATUS_INVALID_DATA;
        return publish(*ctx, std::move(result), out);
    });
}

vsl_status delta_between(const Model& a, const Model& b, vsl_buffer** out) {
    auto delta = try_diff_compact(a, b);
    if (!delta || !delta->base_hash || !delta->target_hash) return VSL_STATUS_UNSUPPORTED;
    return save(wire::encode_value_delta(*delta), out);
}

vsl_status VSL_CALL diff(const vsl_document* a, const vsl_document* b, u32 format, vsl_buffer** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!a || !b) return VSL_STATUS_ARGUMENT;
        if (!a->model || !b->model) return VSL_STATUS_UNSUPPORTED;
        if (format == VSL_PATCH_DLT3) return delta_between(*a->model, *b->model, out);
        if (format != VSL_PATCH_VSLD) return VSL_STATUS_UNSUPPORTED;
        return save(wire::encode_patch(diff_models(a->model->compact(), *b->model)), out);
    });
}

vsl_status execute(const vsl_context* ctx, const vsl_document* doc, u32 format, const vsl_bytes* input,
                   vsl_document** out, vsl_buffer** inverse) {
    if (auto s = input_status(ctx, input)) return s;
    if (!doc) return VSL_STATUS_ARGUMENT;
    if (!doc->model) return VSL_STATUS_UNSUPPORTED;
    const auto& base = *doc->model;
    const std::span<const u8> bytes(input->data, input->size);
    if (format == VSL_PATCH_VSLD) {
        auto patch = wire::decode_patch(bytes);
        if (patch.base_hash != hash_model(base)) return VSL_STATUS_CONFLICT;
        // VSLD operations address base-local IDs. Rebuild the reverse diff after remapping.
        auto target = apply_patch(base.compact(), patch).compact();
        if (!validate(target).ok) return VSL_STATUS_INVALID_DATA;
        if (inverse) return save(wire::encode_patch(diff_models(target, base)), inverse);
        target.source.clear();
        return publish(*ctx, std::move(target), out);
    }
    if (format != VSL_PATCH_DLT3) return VSL_STATUS_UNSUPPORTED;
    auto delta = wire::decode_value_delta(bytes);
    if (!delta.base_hash || !delta.target_hash) return VSL_STATUS_INVALID_DATA;
    if (delta.base_hash != hash_model(base)) return VSL_STATUS_CONFLICT;
    auto target = apply_value_delta(base, delta);
    if (!validate(target).ok) return VSL_STATUS_INVALID_DATA;
    if (inverse) {
        if (!delta.container_ops.empty()) return delta_between(target, base, inverse);
        return save(wire::encode_value_delta(invert_value_delta(base, delta)), inverse);
    }
    target.source.clear();
    return publish(*ctx, target.compact(), out);
}

vsl_status VSL_CALL apply(const vsl_context* ctx, const vsl_document* doc, u32 format,
                          const vsl_bytes* bytes, vsl_document** out) noexcept {
    return output(out, [&] { return execute(ctx, doc, format, bytes, out, nullptr); });
}

vsl_status VSL_CALL invert(const vsl_context* ctx, const vsl_document* doc, u32 format,
                           const vsl_bytes* bytes, vsl_buffer** out) noexcept {
    return output(out, [&] { return execute(ctx, doc, format, bytes, nullptr, out); });
}
}

const vsl_codec_api& vsl::abi::codec_api() noexcept {
    static constexpr vsl_codec_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_CODEC},
        decode, materialize, encode, print, format_head
    };
    return table;
}

const vsl_metadata_api& vsl::abi::metadata_api() noexcept {
    static constexpr vsl_metadata_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_METADATA}, mount_at, expand
    };
    return table;
}

const vsl_patch_api& vsl::abi::patch_api() noexcept {
    static constexpr vsl_patch_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_PATCH}, diff, apply, invert
    };
    return table;
}
