#include "document_internal.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/wire/model_view.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

struct vsl_builder {
    vsl_context ctx;
    vsl::Model model;
    std::vector<uint8_t> active;
    std::vector<uint32_t> capacity;
    bool failed = false;

    bool valid(uint32_t id) const { return id < active.size() && active[id]; }
};

namespace {
using namespace vsl;
using namespace vsl::abi;

vsl_status VSL_CALL begin(const vsl_context* ctx, const vsl_document* base, vsl_builder** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx) return VSL_STATUS_ARGUMENT;
        if (base && !base->model) return VSL_STATUS_UNSUPPORTED;
        auto b = std::make_unique<vsl_builder>();
        b->ctx = *ctx;
        if (base) b->model = base->model->compact();
        b->active.resize(b->model.entries.size());
        for (auto item : b->model.scope_entries()) b->active[item.entry_id] = 1;
        *out = b.release();
        return VSL_STATUS_OK;
    });
}

void VSL_CALL drop(vsl_builder* b) noexcept { delete b; }

vsl_status VSL_CALL child_at(const vsl_builder* b, u32 parent, u32 index, u32* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!b) return VSL_STATUS_ARGUMENT;
    if (b->failed) return VSL_STATUS_INVALID_DATA;
    if (parent && !b->valid(parent)) return VSL_STATUS_RANGE;
    *out = wire::ModelView(b->model).child_at(parent, index);
    return *out ? VSL_STATUS_OK : VSL_STATUS_RANGE;
}

template<class F> vsl_status mutate(vsl_builder* b, F edit) noexcept {
    if (!b) return VSL_STATUS_ARGUMENT;
    if (b->failed) return VSL_STATUS_INVALID_DATA;
    return guarded([&]() -> vsl_status {
        b->failed = true;
        const auto status = edit(b->model);
        b->failed = false;
        return status;
    });
}

void mark_tree(vsl_builder& b, u32 root, bool active) {
    std::vector<u32> pending{root};
    b.active.resize(b.model.entries.size());
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        b.active[id] = active;
        const auto children = b.model.container_entries(b.model.body_container_of(id));
        pending.insert(pending.end(), children.begin(), children.end());
    }
}

vsl_status splice(vsl_builder* b, u32 parent, u32 index, const Model* src, u32 entry, u32* out) noexcept {
    return mutate(b, [&](Model& m) -> vsl_status {
        if (parent && !b->valid(parent)) return VSL_STATUS_RANGE;
        const u32 body = m.body_container_of(parent);
        if (parent && !body) return VSL_STATUS_TYPE;
        const auto current = parent ? m.container_entries(body) : std::span<const u32>(m.root_entries);
        if (index > current.size() || (!src && index == current.size())) return VSL_STATUS_RANGE;
        std::vector<u32> ids(current.begin(), current.end());
        u32 inserted = 0;
        if (src) {
            inserted = m.clone_entry_from(*src, entry);
            ids.insert(ids.begin() + index, inserted);
            mark_tree(*b, inserted, true);
        } else {
            mark_tree(*b, ids[index], false);
            ids.erase(ids.begin() + index);
        }
        if (!parent) m.root_entries = std::move(ids);
        else {
            auto [off, cnt] = m.push_chld(ids);
            m.containers[body].entries_off = off;
            m.containers[body].entries_cnt = cnt;
            if (body < b->capacity.size()) b->capacity[body] = cnt;
        }
        if (out) *out = inserted;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL insert(vsl_builder* b, u32 parent, u32 index, const vsl_document* source,
                            u32 entry, u32* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!source || !b) return VSL_STATUS_ARGUMENT;
    if (!source->model) return VSL_STATUS_UNSUPPORTED;
    if (!entry || entry > source->info.entry_count) return VSL_STATUS_RANGE;
    return splice(b, parent, index, &*source->model, entry, out);
}

vsl_status VSL_CALL erase(vsl_builder* b, u32 parent, u32 index) noexcept {
    return splice(b, parent, index, nullptr, 0, nullptr);
}

vsl_status scalar(vsl_builder* b, const vsl_scalar* input, ValueRec& value) {
    switch (input->kind) {
        case VSL_VALUE_NULL: value.kind = ValueKind::Null; break;
        case VSL_VALUE_NAN: value.kind = ValueKind::NaN; break;
        case VSL_VALUE_INF: value.kind = ValueKind::Inf; break;
        case VSL_VALUE_NEG_INF: value.kind = ValueKind::NegInf; break;
        case VSL_VALUE_INT:
            value.kind = ValueKind::Int;
            value.payload = std::bit_cast<u64>(input->int_value);
            break;
        case VSL_VALUE_FLOAT:
            if (!std::isfinite(input->float_value)) return VSL_STATUS_RANGE;
            value.kind = ValueKind::Float;
            value.payload = std::bit_cast<u64>(input->float_value);
            break;
        case VSL_VALUE_STRING: {
            const auto s = input->string_value;
            if (s.size && !s.data) return VSL_STATUS_ARGUMENT;
            if (s.size > b->ctx.max_input) return VSL_STATUS_RANGE;
            value.kind = ValueKind::String;
            value.payload = b->model.intern_string({s.data ? s.data : "", s.size});
            break;
        }
        default: return VSL_STATUS_TYPE;
    }
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL set_scalar(vsl_builder* b, u32 id, const vsl_scalar* input) noexcept {
    if (!input) return VSL_STATUS_ARGUMENT;
    return mutate(b, [&](Model& m) -> vsl_status {
        if (!b->valid(id)) return VSL_STATUS_RANGE;
        const auto vid = m.value_of_entry(id);
        if (!vid || m.body_container_of(id)) return VSL_STATUS_TYPE;
        ValueRec value{};
        if (auto status = scalar(b, input, value)) return status;
        m.values[vid] = value;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL append(vsl_builder* b, u32 parent, const vsl_string* name, u32 kind,
                            const vsl_scalar* input, u32* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if ((kind == VSL_BODY_NONE) != (input != nullptr)) return VSL_STATUS_ARGUMENT;
    if (kind > VSL_BODY_LIST) return VSL_STATUS_UNSUPPORTED;
    return mutate(b, [&](Model& m) -> vsl_status {
        if (parent && !b->valid(parent)) return VSL_STATUS_RANGE;
        const auto body = m.body_container_of(parent);
        if (parent && !body) return VSL_STATUS_TYPE;
        const bool list = body && m.containers[body].kind == ContainerKind::Bracket;
        EntryRec entry;
        if (list) {
            if (name) return VSL_STATUS_ARGUMENT;
        } else {
            if (!name || !name->data || !name->size) return VSL_STATUS_ARGUMENT;
            if (name->size > b->ctx.max_input) return VSL_STATUS_RANGE;
            std::string_view key(name->data, name->size);
            if (key == "nan" || key == "inf" || key == "package" || key == "using") return VSL_STATUS_ARGUMENT;
            PartRec part;
            part.name = m.intern_string(key);
            if (m.format_part(part) != key) return VSL_STATUS_ARGUMENT;
            RefRec ref;
            ref.parts_off = m.push_chld({m.add_part(part)}).first;
            ref.parts_cnt = 1;
            entry.head = m.add_ref(ref);
        }
        ValueRec value{};
        if (input) {
            if (auto status = scalar(b, input, value)) return status;
        } else {
            ContainerRec container;
            container.kind = kind == VSL_BODY_LIST ? ContainerKind::Bracket : ContainerKind::Brace;
            container.role = kind == VSL_BODY_LIST ? ContainerRole::List : ContainerRole::Object;
            value.kind = ValueKind::Container;
            value.payload = m.add_container(container);
        }
        entry.tail = m.add_tail({list ? TailKind::Bare : TailKind::Bind, m.add_value(value)});
        const auto id = m.add_entry(entry);
        if (!parent) m.root_entries.push_back(id);
        else {
            auto& c = m.containers[body];
            b->capacity.resize(m.containers.size());
            auto& cap = b->capacity[body];
            if (cap <= c.entries_cnt) {
                const u64 next = std::max<u64>(4, u64(c.entries_cnt) * 2);
                if (next + m.chld.size() > UINT32_MAX) throw std::length_error("child capacity");
                const auto off = static_cast<u32>(m.chld.size());
                cap = static_cast<u32>(next);
                m.chld.resize(off + cap);
                std::copy_n(m.chld.begin() + c.entries_off, c.entries_cnt, m.chld.begin() + off);
                c.entries_off = off;
            }
            m.chld[c.entries_off + c.entries_cnt++] = id;
        }
        b->active.resize(m.entries.size());
        b->active[id] = 1;
        *out = id;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL set_metadata(vsl_builder* b, const vsl_document* source) noexcept {
    if (!source) return VSL_STATUS_ARGUMENT;
    if (!source->model) return VSL_STATUS_UNSUPPORTED;
    return mutate(b, [&](Model& m) {
        m.replace_metadata_from(*source->model);
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL freeze(const vsl_builder* b, vsl_document** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!b) return VSL_STATUS_ARGUMENT;
        if (b->failed || !validate(b->model).ok || !b->model.metadata_errors().empty())
            return VSL_STATUS_INVALID_DATA;
        auto m = b->model.compact();
        m.source.clear();
        return publish(b->ctx, std::move(m), out);
    });
}
}

const vsl_builder_api& vsl::abi::builder_api() noexcept {
    static constexpr vsl_builder_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_BUILDER},
        begin, drop, child_at, insert, erase, set_scalar, set_metadata, freeze, append
    };
    return table;
}
