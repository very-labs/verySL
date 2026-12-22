#pragma once

#include "abi_internal.hpp"
#include "vsl/wire/vslb.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

struct vsl_context {
    uint32_t flags = VSL_DOC_INDEX | VSL_DOC_HASHES;
    size_t max_input = UINT32_MAX;
    size_t max_index = 64u << 20;
};

struct vsl_document {
    std::atomic<uint32_t> refs{1};
    vsl_document_info info{};
    std::optional<vsl::Model> model;
    std::optional<vsl::wire::VslbView> view;
    vsl_bytes backing{};
    std::vector<std::pair<std::string, uint32_t>> paths;
    std::vector<uint64_t> hashes;
    vsl_release_bytes_fn drop = nullptr;
    void* user = nullptr;

    ~vsl_document() {
        view.reset();
        if (drop) drop(user);
    }
};

namespace vsl::abi {
void init_arena(const vsl_context&, Model&&, vsl_document&);
vsl_status publish(const vsl_context&, Model&&, vsl_document**);

inline bool has_local_head(const vsl_document& doc, uint32_t entry) {
    if (doc.view) return doc.view->entry_has_local_name(entry);
    const auto& model = *doc.model;
    const auto& head = model.refs.at(model.entries.at(entry).head);
    if (head.scope != RefScope::None || head.parts_cnt != 1 || head.parts_off >= model.chld.size()) return false;
    const auto& part = model.parts.at(model.chld[head.parts_off]);
    return part.ordinal == kNoOrdinal && !model.str(part.name).empty();
}

inline vsl_status input_status(const vsl_context* ctx, const vsl_bytes* bytes) {
    if (!ctx || !bytes || (!bytes->data && bytes->size)) return VSL_STATUS_ARGUMENT;
    if (bytes->size > ctx->max_input) return VSL_STATUS_RANGE;
    return bytes->size ? VSL_STATUS_OK : VSL_STATUS_INVALID_DATA;
}

inline vsl_status copy_document(const vsl_context* ctx, const vsl_document* doc, vsl_document** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx || !doc) return VSL_STATUS_ARGUMENT;
        if (!doc->view) return publish(*ctx, Model(*doc->model), out);
        if (auto s = input_status(ctx, &doc->backing)) return s;
        return publish(*ctx, wire::decode({doc->backing.data, doc->backing.size}), out);
    });
}

template<class T> vsl_status save(const T& data, vsl_buffer** out) {
    vsl_bytes bytes{reinterpret_cast<const uint8_t*>(data.data()), data.size()};
    return base_api().buffer_copy(&bytes, out);
}
}
