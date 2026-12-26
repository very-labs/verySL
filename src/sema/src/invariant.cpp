#include "vsl/sema/invariant.hpp"

#include "vsl/model/relation_index.hpp"

#include <cstring>
#include <string_view>
#include <unordered_map>

namespace vsl::sema {

namespace {

std::string entry_path(const std::unordered_map<u32, std::string>& by_id,
                       const Model::ScopeEntry& se, const Model& m) {
    std::string seg = m.scope_name(se);
    if (se.parent_id == kNullId) return seg;
    auto it = by_id.find(se.parent_id);
    if (it == by_id.end() || it->second.empty()) return seg;
    return it->second + "." + seg;
}

std::optional<double> as_number(const Model& m, u32 val_id) {
    if (val_id == kNullId) return std::nullopt;
    const auto& v = m.values[val_id];
    if (v.kind == ValueKind::Int) return static_cast<double>(static_cast<i64>(v.payload));
    if (v.kind == ValueKind::Float) {
        double d = 0.0;
        std::memcpy(&d, &v.payload, sizeof(d));
        return d;
    }
    return std::nullopt;
}

std::string as_scalar_text(const Model& m, u32 val_id) {
    if (val_id == kNullId) return {};
    const auto& v = m.values[val_id];
    switch (v.kind) {
        case ValueKind::Int: return std::to_string(static_cast<i64>(v.payload));
        case ValueKind::Float: {
            double d = 0.0;
            std::memcpy(&d, &v.payload, sizeof(d));
            return std::to_string(d);
        }
        case ValueKind::String: return std::string(m.str(static_cast<u32>(v.payload)));
        case ValueKind::Ref: return m.format_ref(static_cast<u32>(v.payload));
        default: return {};
    }
}

u32 find_child_entry(const Model& m, u32 obj_entry_id, std::string_view name) {
    u32 body = m.body_container_of(obj_entry_id);
    if (body == kNullId) return kNullId;
    for (u32 cid : m.container_entries(body)) {
        const auto& ce = m.entries[cid];
        if (ce.head == kNullId) continue;
        if (m.format_ref(ce.head) == name) return cid;
    }
    return kNullId;
}

}  // namespace

std::vector<InvariantViolation> check_invariants(const Model& m, const InvariantSet& rules) {
    std::vector<InvariantViolation> out;
    std::unordered_map<u32, std::string> by_id;
    std::unordered_map<std::string, u32> path_to_entry;
    for (const auto& se : m.scope_entries()) {
        std::string p = entry_path(by_id, se, m);
        by_id.emplace(se.entry_id, p);
        if (!p.empty()) path_to_entry.emplace(p, se.entry_id);
    }

    for (const auto& r : rules.field_orders) {
        auto it = path_to_entry.find(r.object_path);
        if (it == path_to_entry.end()) continue;
        u32 le = find_child_entry(m, it->second, r.lhs_field);
        u32 re = find_child_entry(m, it->second, r.rhs_field);
        if (le == kNullId || re == kNullId) continue;
        auto lv = as_number(m, m.value_of_entry(le));
        auto rv = as_number(m, m.value_of_entry(re));
        if (!lv || !rv) continue;
        const bool ok = r.allow_equal ? (*lv <= *rv) : (*lv < *rv);
        if (!ok) {
            out.push_back({"field_order", r.object_path,
                           r.lhs_field + (r.allow_equal ? " must be <= " : " must be < ") + r.rhs_field});
        }
    }

    for (const auto& r : rules.required_when) {
        auto it = path_to_entry.find(r.object_path);
        if (it == path_to_entry.end()) continue;
        u32 ce = find_child_entry(m, it->second, r.condition_field);
        if (ce == kNullId) continue;
        if (as_scalar_text(m, m.value_of_entry(ce)) == r.condition_value) {
            if (find_child_entry(m, it->second, r.required_field) == kNullId) {
                out.push_back({"required_when", r.object_path + "." + r.required_field,
                               r.required_field + " is required when " + r.condition_field + " == " +
                                   r.condition_value});
            }
        }
    }

    for (const auto& r : rules.cardinalities) {
        auto it = path_to_entry.find(r.field_path);
        if (it == path_to_entry.end()) continue;
        u32 cont = m.body_container_of(it->second);
        std::size_t count = cont == kNullId ? 0 : m.container_entries(cont).size();
        if (count < r.min_items) {
            out.push_back({"cardinality", r.field_path,
                           "expected at least " + std::to_string(r.min_items) + " items, got " +
                               std::to_string(count)});
        }
        if (r.max_items && count > *r.max_items) {
            out.push_back({"cardinality", r.field_path,
                           "expected at most " + std::to_string(*r.max_items) + " items, got " +
                               std::to_string(count)});
        }
    }

    if (rules.no_dangling_refs) {
        const auto index = RelationIndex::build(m);
        for (const auto& path : index.all_paths()) {
            for (const auto& edge : index.outgoing(path)) {
                if (edge.role == RefRole::Type) continue;
                if (!index.has_path(edge.to)) {
                    out.push_back({"no_dangling_ref", path, "unresolved reference: " + edge.to});
                }
            }
        }
    }

    return out;
}

}  // namespace vsl::sema
