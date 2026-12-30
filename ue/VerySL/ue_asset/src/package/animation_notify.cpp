#include "local_export.hpp"

#include "asset_names.hpp"
#include "field_codec.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Buffer = std::vector<u8>;
using Bytes = std::span<const u8>;
using Block = TaggedPropertyBlock;
using Kind = AnimationNotify::Kind;

constexpr std::string_view montage_type = "/Script/Engine.AnimMontage";
constexpr std::string_view sequence_type = "/Script/Engine.AnimSequence";
constexpr std::string_view event_type = "/Script/Engine.AnimNotifyEvent";
constexpr std::string_view montage_event = "/Script/AnimGraphRuntime.AnimNotify_PlayMontageNotify";
constexpr std::string_view montage_window = "/Script/AnimGraphRuntime.AnimNotify_PlayMontageNotifyWindow";
constexpr std::string_view pose_event = "/Script/PoseSearch.AnimNotify_PoseSearchEvent";
constexpr std::string_view pose_block = "/Script/PoseSearch.AnimNotifyState_PoseSearchBlockTransition";

const TaggedProperty* field(const Block& block, std::string_view name, std::string_view type = {}) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) if (p.name == name) {
        if (result || (!type.empty() && p.type_display != type) || p.flags || p.array_index || p.opaque_value || !p.is_legacy_tag) return nullptr;
        result = &p;
    }
    return result;
}

template<class T> bool read(Bytes data, size_t pos, T& value) {
    if (pos > data.size() || sizeof(T) > data.size() - pos) return false;
    std::memcpy(&value, data.data() + pos, sizeof(T));
    return true;
}

template<class T> bool number(const Block& block, std::string_view name, std::string_view type, T& value) {
    const auto* p = field(block, name, type);
    return p && p->raw_value.size() == sizeof(T) && read(p->raw_value, 0, value);
}

std::string name_of(const PackageData& pkg, const Block& block, std::string_view field_name) {
    const auto* p = field(block, field_name, "NameProperty");
    u32 index, suffix;
    if (!p || p->raw_value.size() != 8 || !read(p->raw_value, 0, index) || index >= pkg.names.size() ||
        !read(p->raw_value, 4, suffix) || suffix > INT32_MAX) return {};
    auto name = pkg.names[index];
    if (suffix) name += "_" + std::to_string(suffix - 1);
    return name.size() >= 1024 || detail::asset::folded(name) == "none" || name.find_first_of(";\n\r\0", 0, 4) != name.npos ?
           std::string{} : name;
}

bool gameplay_tag(std::string_view value) {
    return !value.empty() && value.size() < 1024 && value.front() != '.' && value.back() != '.' &&
        value.find("..") == value.npos && value.find('.') != value.npos &&
        value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.") == value.npos;
}

bool read_events(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& p, bool montage, std::vector<Block>& events) {
    const auto& s = pkg.summary;
    const auto cls = montage ? montage_type : sequence_type;
    if (!pkg.reflection || s.ue4_version != 522 || s.licensee_version ||
        exp.outer_index || exp.super_index || exp.template_index || exp.object_flags != 11 ||
        field_detail::reflected_class_path(pkg, exp.class_index) != cls || p.name != "Notifies" ||
        p.type_display != "ArrayProperty(StructProperty)" || !p.is_legacy_tag || p.array_index || p.flags || p.opaque_value ||
        p.raw_value.size() > 1024 * 1024) return false;
    const auto* decl = pkg.reflection->find_property(cls, "Notifies");
    if (!decl || decl->kind != "ArrayProperty" || !decl->element || decl->element->kind != "StructProperty" ||
        decl->element->target != event_type) return false;
    const auto header = s.ue5_version >= 1011 ? 54u : 53u;
    u32 count, length, type, suffix;
    if (!read(p.raw_value, 0, count) || count < 1 || count > 512 || !read(p.raw_value, 20, length) ||
        p.raw_value.size() != size_t(length) + header || !read(p.raw_value, 28, type) || type >= pkg.names.size() ||
        pkg.names[type] != "AnimNotifyEvent" || !read(p.raw_value, 32, suffix) || suffix || !decode_struct_array(pkg, p, events)) return false;
    return events.size() == count;
}

bool named_events(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& p, bool montage, std::vector<Block>& events) {
    if (pkg.summary.ue5_version != (montage ? 0 : 1011) || !read_events(pkg, exp, p, montage, events)) return false;
    for (const auto& event : events) {
        i32 notify, state;
        if (!number(event, "Notify", "ObjectProperty", notify) || !number(event, "NotifyStateClass", "ObjectProperty", state) ||
            notify || state || name_of(pkg, event, "NotifyName").empty()) return false;
    }
    return true;
}

bool child_fields(const PackageData& pkg, const ExportEntry& exp, i32 index, std::string_view cls, bool state, Block& fields) {
    if (index <= 0 || size_t(index) > pkg.exports.size()) return false;
    const auto& child = pkg.exports[index - 1];
    if (child.outer_index <= 0 || size_t(child.outer_index) > pkg.exports.size() || &pkg.exports[child.outer_index - 1] != &exp ||
        child.template_index || child.super_index || child.object_flags != 8 || field_detail::reflected_class_path(pkg, child.class_index) != cls) return false;
    const auto* decl = pkg.reflection->find_property(event_type, state ? "NotifyStateClass" : "Notify");
    if (!field_detail::compatible_reference(pkg, decl, "ObjectProperty", index)) return false;
    std::string error;
    Bytes tail;
    return read_export_properties(pkg, child, child.raw_tail, fields, tail, error) && !fields.control_ext &&
        skip_object_guid(tail) && tail.empty();
}

bool valid_child(const PackageData& pkg, const ExportEntry& exp, i32 index, bool montage, bool state, const Block& source) {
    const auto cls = montage ? (state ? montage_window : montage_event) : (state ? pose_block : pose_event);
    Block fields;
    if (!child_fields(pkg, exp, index, cls, state, fields)) return false;
    std::string error;
    if (montage) return fields.props.size() == 1 && name_of(pkg, fields, "NotifyName") == name_of(pkg, source, "NotifyName");
    if (state) return fields.props.empty();
    const auto* tag = field(fields, "EventTag", "StructProperty(GameplayTag)");
    Block nested;
    return fields.props.size() == 1 && tag && decode_struct_fields(pkg, tag->raw_value, nested, error) &&
        nested.bytes_consumed == tag->raw_value.size() && nested.props.size() == 1 && gameplay_tag(name_of(pkg, nested, "TagName"));
}

bool link_event(const PackageData& pkg, const ExportEntry& exp, const Block& event, bool montage, bool state,
                i32 child, size_t start, Bytes target, Buffer& expected) {
    const auto* link = field(event, state ? "NotifyStateClass" : "Notify", "ObjectProperty");
    const auto* offset = field(event, "EndTriggerTimeOffset", "FloatProperty");
    const auto* duration = field(event, "Duration", "FloatProperty");
    const auto* end = field(event, "EndLink", "StructProperty(AnimLinkableElement)");
    const auto* method = field(event, "LinkMethod", "ByteProperty(EAnimLinkMethod)");
    const auto* cached = field(event, "CachedLinkMethod", "ByteProperty(EAnimLinkMethod)");
    i32 self, sequence, slot, segment;
    float time, begin, length, old_duration;
    if (!link || !offset || offset->value_size != 4 || !duration || !end || !method || !cached ||
        method->vsl_value != "\"EAnimLinkMethod::Absolute\"" || method->raw_value != cached->raw_value ||
        !number(event, "LinkedMontage", "ObjectProperty", self) || !number(event, "LinkedSequence", "ObjectProperty", sequence) ||
        !number(event, "SlotIndex", "IntProperty", slot) || !number(event, "SegmentIndex", "IntProperty", segment) ||
        !number(event, "SegmentBeginTime", "FloatProperty", begin) || !number(event, "SegmentLength", "FloatProperty", length) ||
        !number(event, "LinkValue", "FloatProperty", time) || !number(event, "Duration", "FloatProperty", old_duration) || old_duration != 0 ||
        slot < 0 || segment < 0 || !(begin >= 0 && time >= begin && time < begin + length) || !std::isfinite(begin + length) ||
        (montage ? (sequence >= 0 || size_t(-i64(sequence)) > pkg.imports.size() || pkg.imports[-(sequence + 1)].class_name != "AnimSequence") : self != 0)) return false;
    const auto owner = montage ? self : sequence;
    if (owner <= 0 || size_t(owner) > pkg.exports.size() || &pkg.exports[owner - 1] != &exp ||
        !valid_child(pkg, exp, child, montage, state, event)) return false;
    const auto write = [&](size_t pos, const void* data, size_t size) {
        if (pos > expected.size() || size > expected.size() - pos) return false;
        std::memcpy(expected.data() + pos, data, size);
        return true;
    };
    const float zero = 0;
    if (!write(start + link->value_offset, &child, 4) || !write(start + offset->value_offset, &zero, 4)) return false;
    if (!state) return true;
    float period;
    if (!read(target, start + duration->value_offset, period) || !std::isfinite(period) || period < 1.f / 30.f ||
        time + period <= time || time + period >= begin + length || !write(start + duration->value_offset, &period, 4)) return false;
    const float stop = time + period;
    Block nested;
    std::string error;
    if (!decode_struct_fields(pkg, end->raw_value, nested, error) || nested.bytes_consumed != end->raw_value.size() || nested.props.size() != 9) return false;
    const auto base = start + end->value_offset;
    for (auto name : {"LinkedMontage", "SlotIndex", "SegmentIndex", "LinkMethod", "CachedLinkMethod", "SegmentBeginTime", "SegmentLength", "LinkedSequence"}) {
        const auto* src = field(event, name);
        const auto* dst = src ? field(nested, name, src->type_display) : nullptr;
        if (!dst || dst->value_size != src->raw_value.size() || !write(base + dst->value_offset, src->raw_value.data(), src->raw_value.size())) return false;
    }
    const auto* value = field(nested, "LinkValue", "FloatProperty");
    return value && value->value_size == 4 && write(base + value->value_offset, &stop, 4);
}

}

bool detail::valid_notify_swap(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& events, Bytes replacement) {
    const bool state = pkg.summary.ue5_version == 1011;
    std::vector<Block> items;
    if ((!state && pkg.summary.ue5_version != 1010) || events.raw_value.size() != replacement.size() ||
        !read_events(pkg, exp, events, state, items) || items.size() < 2) return false;
    const auto cls = state ? "/Script/MotionWarping.AnimNotifyState_MotionWarping" : "/Script/Engine.AnimNotify_PlaySound";
    const auto member = state ? "NotifyStateClass" : "Notify";
    std::set<i32> distinct;
    auto expected = events.raw_value;
    size_t cursor = state ? 54 : 53;
    i32 first = 0, second = 0;
    unsigned changes = 0;
    for (const auto& item : items) {
        i32 from, to, other, owner;
        float duration;
        Block fields;
        const auto* slot = field(item, member, "ObjectProperty");
        if (!slot || !number(item, member, "ObjectProperty", from) || !distinct.insert(from).second ||
            !number(item, state ? "Notify" : "NotifyStateClass", "ObjectProperty", other) || other ||
            name_of(pkg, item, "NotifyName") != (state ? "MotionWarping" : "PlaySound") ||
            !number(item, "Duration", "FloatProperty", duration) || !std::isfinite(duration) || (state ? duration <= 0 : duration != 0) ||
            !number(item, state ? "LinkedMontage" : "LinkedSequence", "ObjectProperty", owner) || owner <= 0 ||
            size_t(owner) > pkg.exports.size() || &pkg.exports[owner - 1] != &exp ||
            !child_fields(pkg, exp, from, cls, state, fields) || !read(replacement, cursor + slot->value_offset, to)) return false;
        if (state) {
            i32 modifier;
            if (!number(fields, "RootMotionModifier", "ObjectProperty", modifier) || modifier <= 0 || size_t(modifier) > pkg.exports.size() ||
                pkg.exports[modifier - 1].outer_index != from || field_detail::reflected_class_path(pkg,
                    pkg.exports[modifier - 1].class_index) != "/Script/MotionWarping.RootMotionModifier_SkewWarp") return false;
        }
        if (from != to) {
            if (++changes == 1) { first = from; second = to; }
            else if (changes > 2 || from != second || to != first) return false;
            std::memcpy(expected.data() + cursor + slot->value_offset, &to, 4);
        }
        cursor += item.bytes_consumed;
    }
    return changes == 2 && cursor == replacement.size() && std::ranges::equal(expected, replacement);
}

bool detail::notify_list_change(const PackageData& pkg, const ExportEntry& exp, const TaggedProperty& events, Bytes replacement,
                                i32 notify, bool restoring, NotifyListChange& result) {
    if (events.raw_value.size() != replacement.size() || notify <= 0 || size_t(notify) > pkg.exports.size()) return false;
    const auto cls = field_detail::reflected_class_path(pkg, pkg.exports[notify - 1].class_index);
    const bool montage = cls == montage_event || cls == montage_window;
    const bool state = cls == pose_block || cls == montage_window;
    auto named = events;
    if (restoring) named.raw_value.assign(replacement.begin(), replacement.end());
    std::vector<Block> items;
    if (!named_events(pkg, exp, named, montage, items)) return false;
    const Bytes linked = restoring ? Bytes(events.raw_value) : replacement;
    auto expected = named.raw_value;
    NotifyListChange list;
    list.asset_class = montage ? "AnimMontage" : sequence_type;
    list.before = list.after = montage ? "" : ";";
    size_t cursor = montage ? 53 : 54;
    bool changed = false;
    for (const auto& item : items) {
        const auto entry = name_of(pkg, item, "NotifyName") + ';';
        list.before += entry;
        const auto* slot = field(item, state ? "NotifyStateClass" : "Notify", "ObjectProperty");
        i32 next;
        if (!slot || !read(linked, cursor + slot->value_offset, next)) return false;
        if (!next) list.after += entry;
        else {
            if (changed || next != notify || !link_event(pkg, exp, item, montage, state, notify, cursor, linked, expected)) return false;
            changed = true;
        }
        cursor += item.bytes_consumed;
    }
    if (!changed || cursor != linked.size() || list.after.empty() || !std::ranges::equal(expected, linked)) return false;
    if (restoring) list.before.swap(list.after);
    result = std::move(list);
    return true;
}

bool prepare_ue_animation_notify(Bytes source, size_t animation_export, const AnimationNotify& value, Buffer& prepared,
                                 i32& notify, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error, opts)) return false;
    const bool montage = value.kind == Kind::PlayMontageNotify || value.kind == Kind::PlayMontageNotifyWindow;
    const bool state = value.kind == Kind::PlayMontageNotifyWindow || value.kind == Kind::PoseSearchBlockTransition;
    if (!pkg.reflection || opts.undo || opts.receipt || animation_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX) ||
        (value.kind == Kind::PoseSearchEvent ? !gameplay_tag(value.event_tag) : !value.event_tag.empty() || (!montage && !state))) {
        error = "expected a valid animation notify and its event tag, if applicable"; return false;
    }
    detail::LocalExportPlan plan;
    plan.owner = animation_export;
    plan.outer = i32(animation_export + 1);
    plan.type = montage ? (state ? montage_window : montage_event) : (state ? pose_block : pose_event);
    const auto& exp = pkg.exports[animation_export];
    Block fields;
    Bytes tail;
    if (!read_export_properties(pkg, exp, exp.raw_tail, fields, tail, error)) return false;
    const auto* array = field(fields, "Notifies", "ArrayProperty(StructProperty)");
    const auto& types = *pkg.reflection;
    const auto* decl = types.find_property(event_type, state ? "NotifyStateClass" : "Notify");
    std::vector<Block> events;
    if (!plan.concrete(pkg) || !decl || decl->kind != "ObjectProperty" ||
        decl->target != (state ? "/Script/Engine.AnimNotifyState" : "/Script/Engine.AnimNotify") || !types.is_a(plan.type, decl->target) ||
        !array || !named_events(pkg, exp, *array, montage, events) || value.event_index >= events.size()) {
        error = "expected a named notify in the appropriate montage or animation sequence"; return false;
    }
    for (const auto& item : pkg.exports) if (item.outer_index == plan.outer &&
        (detail::asset::folded(item.object_name) == detail::asset::folded(plan.type.substr(plan.type.rfind('.') + 1) + "_0") ||
         types.is_a(field_detail::reflected_class_path(pkg, item.class_index), decl->target))) {
        error = "animation already contains this notify type"; return false;
    }
    if (montage) {
        auto& name = plan.fields.emplace_back();
        name.name = "NotifyName";
        name.type_nodes = {{"NameProperty", 0}};
        plan.name_value = name_of(pkg, events[value.event_index], "NotifyName");
    } else if (!state) {
        auto& tag = plan.fields.emplace_back();
        tag.name = "EventTag";
        tag.type_nodes = {{"StructProperty", 1}, {"GameplayTag", 0}};
        plan.name_value = value.event_tag;
    }
    return plan.prepare(source, prepared, notify, receipt, error, opts);
}

}
