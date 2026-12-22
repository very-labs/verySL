#include "vsl/bind/live_bridge.hpp"

#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace vsl::bind {

std::optional<compose::Scalar> value_to_scalar(const Value& value) {
    if (const auto* b = std::get_if<bool>(&value)) {
        return compose::Scalar{static_cast<i64>(*b ? 1 : 0)};
    }
    if (const auto* i = std::get_if<i64>(&value)) {
        return compose::Scalar{*i};
    }
    if (const auto* u = std::get_if<u64>(&value)) {
        if (*u > static_cast<u64>(std::numeric_limits<i64>::max())) return std::nullopt;
        return compose::Scalar{static_cast<i64>(*u)};
    }
    if (const auto* d = std::get_if<double>(&value)) {
        return compose::Scalar{*d};
    }
    if (const auto* s = std::get_if<std::string>(&value)) {
        return compose::Scalar{*s};
    }
    if (const auto* bytes = std::get_if<std::vector<u8>>(&value)) {
        return compose::Scalar{std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size())};
    }
    return std::nullopt;
}

Value scalar_to_value(const compose::Scalar& scalar, FieldKind target_kind) {
    if (const auto* i = std::get_if<i64>(&scalar)) {
        switch (target_kind) {
            case FieldKind::Bool: return Value{*i != 0};
            case FieldKind::U32:
            case FieldKind::U64:
                return (*i >= 0) ? Value{static_cast<u64>(*i)} : Value{};
            case FieldKind::F32:
            case FieldKind::F64:
                return Value{static_cast<double>(*i)};
            default:
                return Value{*i};
        }
    }
    if (const auto* d = std::get_if<double>(&scalar)) {
        switch (target_kind) {
            case FieldKind::I32:
            case FieldKind::I64:
                return Value{static_cast<i64>(*d)};
            case FieldKind::U32:
            case FieldKind::U64:
                return (*d >= 0.0) ? Value{static_cast<u64>(*d)} : Value{};
            default:
                return Value{*d};
        }
    }
    if (const auto* s = std::get_if<std::string>(&scalar)) {
        if (target_kind == FieldKind::Bytes) {
            return Value{std::vector<u8>(reinterpret_cast<const u8*>(s->data()),
                                         reinterpret_cast<const u8*>(s->data()) + s->size())};
        }
        return Value{*s};
    }
    return Value{};
}

compose::ChangeSet diff_to_change_set(const SyncDiff& diff) {
    compose::ChangeSet out;
    for (const auto& obj : diff.objects) {
        for (const auto& fd : obj.fields) {
            auto scalar = value_to_scalar(fd.value);
            if (!scalar.has_value()) continue;
            out.push_back(compose::SetField{obj.object_id, fd.field_path, std::move(*scalar)});
        }
    }
    return out;
}

SyncDiff change_set_to_diff(const compose::ChangeSet& changes, const MemorySink& sink) {
    SyncDiff diff;
    std::unordered_map<ObjectId, size_t> obj_index;

    for (const auto& ch : changes) {
        const auto* sf = std::get_if<compose::SetField>(&ch);
        if (!sf) continue;
        auto layout = sink.object_layout(sf->id);
        if (!layout) continue;
        const u32 fidx = layout->find_by_path(sf->field);
        if (fidx == kInvalidFieldIndex) continue;
        const auto& field = layout->field(fidx);

        auto [it, inserted] = obj_index.emplace(sf->id, diff.objects.size());
        if (inserted) {
            ObjectDiff od;
            od.object_id = sf->id;
            od.type_id = layout->id();
            od.mask.resize(layout->field_count());
            diff.objects.push_back(std::move(od));
        }

        ObjectDiff& od = diff.objects[it->second];
        od.mask.set(fidx);
        od.fields.push_back(FieldDelta{fidx, field.id, field.path, scalar_to_value(sf->value, field.kind)});
    }
    return diff;
}

SyncDiff extract_view_diff(const compose::ComposedView& view,
                           const MemorySink& sink,
                           const std::vector<ObjectId>& object_ids) {
    SyncDiff diff;
    for (ObjectId id : object_ids) {
        auto layout = sink.object_layout(id);
        if (!layout) continue;
        ObjectDiff od;
        od.object_id = id;
        od.type_id = layout->id();
        od.mask.resize(layout->field_count());
        for (u32 fidx : layout->push_fields()) {
            const auto& field = layout->field(fidx);
            try {
                compose::Scalar scalar = view.get(id, field.path);
                od.mask.set(fidx);
                od.fields.push_back(FieldDelta{fidx, field.id, field.path, scalar_to_value(scalar, field.kind)});
            } catch (const std::exception&) {
            }
        }
        if (!od.fields.empty()) diff.objects.push_back(std::move(od));
    }
    return diff;
}

ApplyReport apply_change_set(MemorySink& sink,
                             const compose::ChangeSet& changes,
                             const ApplyOptions& opts) {
    return sink.apply(change_set_to_diff(changes, sink), opts);
}

ApplyReport sync_from_view(MemorySink& sink,
                           const compose::ComposedView& view,
                           const std::vector<ObjectId>& object_ids,
                           const ApplyOptions& opts) {
    return sink.apply(extract_view_diff(view, sink, object_ids), opts);
}

ApplyReport apply_change_set(SyncBridge& bridge,
                             const compose::ChangeSet& changes,
                             const ApplyOptions& opts) {
    return bridge.apply(change_set_to_diff(changes, bridge.sink()), opts);
}

ApplyReport sync_from_view(SyncBridge& bridge,
                           const compose::ComposedView& view,
                           const std::vector<ObjectId>& object_ids,
                           const ApplyOptions& opts) {
    return bridge.apply(extract_view_diff(view, bridge.sink(), object_ids), opts);
}

}  // namespace vsl::bind
