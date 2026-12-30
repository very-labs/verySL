#include "field_codec.hpp"

#include "bootstrap/reflection_flags.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

using Block = TaggedPropertyBlock;
using Bytes = std::span<const u8>;
constexpr auto trigger = "/Script/MovieSceneTracks.MovieSceneEventTriggerSection";
constexpr auto repeater = "/Script/MovieSceneTracks.MovieSceneEventRepeaterSection";

bool decode(const PackageData& pkg, Bytes bytes, Block& result) {
    std::string error;
    return read_fields(pkg, bytes, result, error) && !result.control_ext && result.bytes_consumed == bytes.size();
}

bool tag(const TaggedProperty& p, std::string_view name, std::string_view type) {
    return p.name == name && p.type_display == type && !p.array_index && !p.flags && p.prop_guid.empty();
}

bool zero(Bytes data) {
    return data.size() == 8 && std::ranges::all_of(data, [](u8 b) { return b == 0; });
}

bool reference(const TaggedProperty& p, std::string_view name, i32& index) {
    if (!tag(p, name, "ObjectProperty") || p.raw_value.size() != 4) return false;
    std::memcpy(&index, p.raw_value.data(), 4);
    return true;
}

const ExportEntry* local(const PackageData& pkg, i32 index, std::string_view kind) {
    if (index <= 0 || size_t(index) > pkg.exports.size()) return nullptr;
    const auto& obj = pkg.exports[index - 1];
    return !obj.super_index && !obj.template_index && reflected_class_path(pkg, obj.class_index) == kind ? &obj : nullptr;
}

struct Binding {
    i32 function = 0, endpoint = 0;
    Block pointers;
    bool parameter = false, named_pin = false;

    bool read(const PackageData& pkg, const Block& event, bool repeat) {
        const auto& fields = event.props;
        const bool legacy = pkg.summary.ue5_version == 1010;
        if (fields.size() != (repeat ? 2u : 4u) ||
            !tag(fields[0], "Ptrs", legacy ? "StructProperty(MovieSceneEventPtrs)" : "StructProperty(MovieSceneEventPtrs(/Script/MovieSceneTracks))") ||
            !reference(fields.back(), "WeakEndpoint", endpoint) || !decode(pkg, fields[0].raw_value, pointers) ||
            pointers.props.size() != (repeat ? 1u : 2u) || !reference(pointers.props[0], "Function", function)) return false;
        if (repeat) return true;
        const auto& path = pointers.props[1];
        if (!tag(path, "BoundObjectProperty", "FieldPathProperty") ||
            !tag(fields[1], "PayloadVariables", legacy ? "MapProperty(NameProperty, StructProperty)" :
                "MapProperty(NameProperty, StructProperty(MovieSceneEventPayloadVariable(/Script/MovieSceneTracks)))") ||
            !zero(fields[1].raw_value) || !tag(fields[2], "BoundObjectPinName", "NameProperty") || fields[2].raw_value.size() != 8) return false;
        std::vector<u8> none;
        std::string error;
        if (!encode_fname_bytes(pkg, "None", none, error)) return false;
        named_pin = fields[2].raw_value != none;
        if (zero(path.raw_value)) return true;
        if (!named_pin || function <= 0 || path.raw_value.size() != 16) return false;
        auto expected = encode_object_property_bytes(1);
        expected.insert(expected.end(), fields[2].raw_value.begin(), fields[2].raw_value.end());
        expected.insert(expected.end(), pointers.props[0].raw_value.begin(), pointers.props[0].raw_value.end());
        parameter = path.raw_value == expected;
        return parameter;
    }

    bool widget(const PackageData& pkg, const ExportEntry& section, bool generated) const {
        const auto* fn = local(pkg, function, "/Script/CoreUObject.Function");
        const auto* node = local(pkg, endpoint, "/Script/BlueprintGraph.K2Node_CustomEvent");
        const auto* graph = node ? local(pkg, node->outer_index, "/Script/Engine.EdGraph") : nullptr;
        const auto* bp = graph ? local(pkg, graph->outer_index, "/Script/UMGEditor.WidgetBlueprint") : nullptr;
        const auto* track = local(pkg, section.outer_index, "/Script/MovieSceneTracks.MovieSceneEventTrack");
        const auto* scene = track ? local(pkg, track->outer_index, "/Script/MovieScene.MovieScene") : nullptr;
        const auto* anim = scene ? local(pkg, scene->outer_index, "/Script/UMG.WidgetAnimation") : nullptr;
        if (!bp || bp->outer_index || !anim || !fn || !fn->object_name.starts_with("SequenceEvent__ENTRYPOINT") ||
            fn->outer_index <= 0 || size_t(fn->outer_index) > pkg.exports.size() || parameter != named_pin ||
            (anim->outer_index != fn->outer_index && (generated || anim->outer_index != graph->outer_index))) return false;
        const auto& cls = pkg.exports[fn->outer_index - 1];
        if (cls.outer_index || cls.object_name != bp->object_name + "_C" ||
            reflected_class_path(pkg, cls.class_index) != "/Script/UMG.WidgetBlueprintGeneratedClass") return false;
        Block data;
        Bytes tail;
        std::string error;
        if (!read_export_properties(pkg, *bp, bp->raw_tail, data, tail, error) || data.control_ext ||
            std::ranges::count(data.props, "GeneratedClass", &TaggedProperty::name) != 1) return false;
        const auto& prop = *std::ranges::find(data.props, "GeneratedClass", &TaggedProperty::name);
        i32 target;
        return reference(prop, "GeneratedClass", target) && target == fn->outer_index;
    }
};

bool removed_default(const PackageData& pkg, const Block& before, const Block& after) {
    if (before.props.empty() || before.props.size() != after.props.size() || before.props[0].name != "Ptrs") return false;
    for (size_t i = 1; i < before.props.size(); ++i) if (before.props[i].raw_value != after.props[i].raw_value) return false;
    Block a, b;
    if (!decode(pkg, before.props[0].raw_value, a) || !decode(pkg, after.props[0].raw_value, b) ||
        a.props.size() != 2 || b.props.size() != 1) return false;
    const auto& fn = a.props[0];
    const auto& path = a.props[1];
    if (!tag(fn, "Function", "ObjectProperty") || !tag(path, "BoundObjectProperty", "FieldPathProperty") || !zero(path.raw_value)) return false;
    if (b.props[0].name == fn.name) return b.props[0].raw_value == fn.raw_value;
    i32 target;
    return b.props[0].name == path.name && b.props[0].raw_value == path.raw_value && fn.raw_value == encode_object_property_bytes(0) &&
           before.props.size() == 4 && reference(before.props.back(), "WeakEndpoint", target) && !target && zero(before.props[1].raw_value);
}

bool input_parameter(std::string_view flags) {
    const auto bits = reflection_flags(flags).value_or(0);
    constexpr u64 parameter = 0x80, output = 0x100, result = 0x400, reference = 0x08000000;
    return (bits & (parameter | output | result | reference)) == parameter;
}

bool matched_argument(const PackageData& pkg, const Binding& old, i32 next) {
    const auto& a = pkg.exports[old.function - 1];
    const auto& b = pkg.exports[next - 1];
    if (a.outer_index != b.outer_index || a.object_flags != b.object_flags || a.raw_tail.size() != b.raw_tail.size()) return false;
    const auto cls = asset_object_path(pkg, a.outer_index, pkg.summary.folder_name);
    if (!cls.starts_with('/') || reflected_class_path(pkg, a.outer_index) != cls) return false;
    const auto* from = pkg.reflection->find_function(cls, a.object_name);
    const auto* to = pkg.reflection->find_function(cls, b.object_name);
    if (!from || !to || from->name != a.object_name || to->name != b.object_name || from->flags != to->flags ||
        from->path != cls + ':' + a.object_name || to->path != cls + ':' + b.object_name ||
        from->parameters.size() != 1 || to->parameters.size() != 1) return false;
    const auto& x = from->parameters[0];
    const auto& y = to->parameters[0];
    std::string error;
    std::vector<u8> pin;
    const auto& path = old.pointers.props[1].raw_value;
    if (x.name != y.name || x.flags != y.flags || !input_parameter(x.flags) || x.kind != "ObjectProperty" || x.kind != y.kind || x.direction != "In" ||
        x.direction != y.direction || x.array_dim != 1 || y.array_dim != 1 || x.target.empty() || x.target != y.target ||
        !encode_fname_bytes(pkg, x.name, pin, error) || !std::ranges::equal(Bytes(path).subspan(4, 8), pin)) return false;
    auto code = a.raw_tail;
    const auto match = std::ranges::search(code, path);
    if (match.empty() || std::search(match.end(), code.end(), path.begin(), path.end()) != code.end()) return false;
    std::memcpy(&*(match.begin() + 12), &next, 4);
    return code == b.raw_tail;
}

bool single_key(const PackageData& pkg, const TaggedProperty& channel, Block& header, Block& event) {
    if (!tag(channel, "EventChannel", "StructProperty(MovieSceneEventChannel)") || !decode(pkg, channel.raw_value, header) ||
        header.props.size() != 2 || !tag(header.props[0], "KeyTimes", "ArrayProperty(StructProperty)") ||
        !tag(header.props[1], "KeyValues", "ArrayProperty(StructProperty)")) return false;
    const auto& times = header.props.front().raw_value;
    std::string error;
    std::vector<u8> name;
    if (times.size() != 57 || !std::ranges::equal(Bytes(times).first(4), encode_object_property_bytes(1)) ||
        !encode_fname_bytes(pkg, "FrameNumber", name, error) || !std::ranges::equal(Bytes(times).subspan(28, 8), name)) return false;
    std::vector<Block> entries;
    if (!decode_struct_array(pkg, header.props[1], entries) || entries.size() != 1) return false;
    event = std::move(entries.front());
    return true;
}

}

bool valid_event_change(const PackageData& pkg, ReferenceScope scope, const Block& before, Bytes bytes, bool structural) {
    if (!pkg.reflection || !scope.root || !scope.container || before.control_ext || pkg.summary.ue4_version != 522 ||
        pkg.summary.licensee_version || (pkg.summary.package_flags & 0x80002200u) || scope.object.template_index || scope.object.super_index ||
        (scope.object.object_flags & 0x70u) || scope.root->array_index || scope.container->array_index || scope.root->flags || scope.container->flags ||
        (pkg.summary.ue5_version != 1017 && pkg.summary.ue5_version != 1010)) return false;
    const bool repeat = scope.root->name == "Event";
    const bool legacy = pkg.summary.ue5_version == 1010;
    if (reflected_class_path(pkg, scope.object.class_index) != (repeat ? repeater : trigger)) return false;
    if (repeat) {
        if (legacy || scope.container != scope.root || !tag(*scope.root, "Event", "StructProperty(MovieSceneEvent(/Script/MovieSceneTracks))"))
            return false;
    } else if (!tag(*scope.root, "EventChannel", legacy ? "StructProperty(MovieSceneEventChannel)" :
                    "StructProperty(MovieSceneEventChannel(/Script/MovieSceneTracks))") ||
               !tag(*scope.container, "KeyValues", legacy ? "ArrayProperty(StructProperty)" :
                    "ArrayProperty(StructProperty(MovieSceneEvent(/Script/MovieSceneTracks)))")) return false;
    Block after;
    if (!decode(pkg, bytes, after)) return false;
    if (!repeat && structural && removed_default(pkg, before, after)) return true;
    Binding a, b;
    if (!a.read(pkg, before, repeat) || !b.read(pkg, after, repeat) || b.function || b.endpoint || b.parameter || b.named_pin) return false;
    if (!a.function && !a.endpoint && !a.parameter) return a.named_pin;
    return structural && a.widget(pkg, scope.object, false);
}

bool alternate_event(const PackageData& pkg, const ExportEntry& section, TaggedProperty& channel) {
    if (!pkg.reflection || pkg.summary.ue4_version != 522 || pkg.summary.ue5_version != 1010 || pkg.summary.licensee_version ||
        section.template_index || section.super_index || (section.object_flags & 0x70u) || channel.opaque_value ||
        (pkg.summary.package_flags & 0x80002200u) || reflected_class_path(pkg, section.class_index) != trigger) return false;
    Block header, original;
    Binding current;
    if (!single_key(pkg, channel, header, original) || !current.read(pkg, original, false) || !current.parameter ||
        !current.widget(pkg, section, true)) return false;
    const auto& keys = header.props[1];
    if (original.bytes_consumed > keys.raw_value.size()) return false;
    const auto offset = keys.raw_value.size() - original.bytes_consumed + original.props[0].value_offset;
    i32 found = 0;
    for (const auto& other : pkg.exports) {
        if (&other == &section || other.class_index != section.class_index || other.outer_index == section.outer_index) continue;
        Block data, metadata, event;
        Bytes tail;
        std::string error;
        Binding next;
        if (!read_export_properties(pkg, other, other.raw_tail, data, tail, error) || data.props.empty() ||
            !single_key(pkg, data.props.front(), metadata, event) || !next.read(pkg, event, false) || !next.parameter ||
            next.endpoint != current.endpoint || next.function == current.function || !next.widget(pkg, other, true) ||
            !matched_argument(pkg, current, next.function)) continue;
        auto test = keys.raw_value;
        std::memcpy(test.data() + offset + current.pointers.props[0].value_offset, &next.function, 4);
        std::memcpy(test.data() + offset + current.pointers.props[1].value_offset + 12, &next.function, 4);
        if (test != metadata.props[1].raw_value) continue;
        if (found && found != next.function) return false;
        found = next.function;
    }
    if (!found) return false;
    std::memcpy(channel.raw_value.data() + keys.value_offset + offset + current.pointers.props[0].value_offset, &found, 4);
    std::memcpy(channel.raw_value.data() + keys.value_offset + offset + current.pointers.props[1].value_offset + 12, &found, 4);
    return true;
}

}
