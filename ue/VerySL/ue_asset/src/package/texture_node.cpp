#include "texture_node.hpp"

#include "field_codec.hpp"
#include "local_export.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Bytes = std::span<const u8>;
using Buffer = std::vector<u8>;
using Block = TaggedPropertyBlock;
constexpr auto threshold = "/Script/TextureGraph.TG_Expression_Threshold";
constexpr auto subtract = "/Script/TextureGraph.TG_Expression_Subtract";
constexpr auto node_class = "/Script/TextureGraph.TG_Node";
constexpr auto pin_class = "/Script/TextureGraph.TG_Pin";
constexpr auto argument_type = "StructProperty(TG_Argument(/Script/TextureGraph))";
constexpr auto settings_type = "StructProperty(TG_TextureDescriptor(/Script/TextureGraph))";
constexpr auto converter = "FTG_TextureToFTG_Variant";
constexpr auto variant_converter = "FTG_Variant.TextureToFTG_Variant";

const TaggedProperty* get(const Block& block, std::string_view name, std::string_view type, u8 flags = 0) {
    const TaggedProperty* found = nullptr;
    for (const auto& p : block.props) if (p.name == name) {
        if (found || p.array_index || p.flags != flags || p.type_display != type || !p.prop_guid.empty()) return nullptr;
        found = &p;
    }
    return found;
}

bool local(const PackageData& pkg, i32 id) { return id > 0 && size_t(id) <= pkg.exports.size(); }

bool object(const PackageData& pkg, i32 id, i32 outer, std::string_view type, Block& block) {
    if (!local(pkg, id) || !local(pkg, outer)) return false;
    const auto& exp = pkg.exports[id - 1];
    Bytes tail;
    std::string error;
    return exp.outer_index == outer && exp.object_flags == 8 && !exp.template_index && !exp.super_index && !exp.script_start_offset &&
           field_detail::reflected_class_path(pkg, exp.class_index) == type &&
           read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) && !block.control_ext &&
           block.bytes_consumed == exp.script_end_offset && tail.size() == 4 && skip_object_guid(tail);
}

bool references(const Block& block, std::string_view name, std::vector<i32>& ids) {
    const auto* p = get(block, name, "ArrayProperty(ObjectProperty)");
    if (!p || p->raw_value.size() < 4) return false;
    i32 count;
    std::memcpy(&count, p->raw_value.data(), 4);
    if (count <= 0 || count > INT16_MAX || p->raw_value.size() != 4 + 4 * size_t(count)) return false;
    ids.resize(count);
    std::memcpy(ids.data(), p->raw_value.data() + 4, 4 * count);
    return true;
}

bool packed_id(const Block& block, u32& id) {
    const auto* p = get(block, "_IndexRaw", "UInt32Property");
    if (!p || block.props.size() != 1 || p->raw_value.size() != 4) return false;
    std::memcpy(&id, p->raw_value.data(), 4);
    return !(id & 0x80008000u);
}

struct Argument {
    std::string_view name, type;
    u32 flags = 0;
};

constexpr std::array<Argument, 4> math{{{"Input1", "FTG_Variant"}, {"Input2", "FTG_Variant"},
    {"BaseOutputSettings", "FTG_TextureDescriptor", 4}, {"Output", "FTG_Variant.Texture", 1}}};
constexpr std::array<Argument, 4> filter{{{"Input", "FTG_Texture"}, {"Threshold", "float", 4}, math[2], {"Output", "FTG_Texture", 1}}};

bool argument(const PackageData& pkg, Argument arg, Buffer& bytes) {
    PropertyWriteSpec fields[3];
    fields[0].name = "Name";
    fields[1].name = "CPPTypeName";
    fields[0].type_nodes = fields[1].type_nodes = {{"NameProperty", 0}};
    std::string error;
    if (!encode_fname_bytes(pkg, arg.name, fields[0].payload, error) || !encode_fname_bytes(pkg, arg.type, fields[1].payload, error)) return false;
    if (arg.flags) {
        PropertyWriteSpec flags;
        flags.name = "Flags";
        flags.type_nodes = {{"UInt32Property", 0}};
        flags.payload.resize(4);
        std::memcpy(flags.payload.data(), &arg.flags, 4);
        fields[2].name = "ArgumentType";
        fields[2].type_nodes = {{"StructProperty", 1}, {"TG_ArgumentType", 1}, {"/Script/TextureGraph", 0}};
        if (!encode_struct_property_payload(pkg, std::span(&flags, 1), fields[2].payload, error)) return false;
    }
    return encode_struct_property_payload(pkg, std::span(fields, arg.flags ? 3 : 2), bytes, error);
}

struct Pin {
    Block block;
    i32 object_id = 0;
    std::vector<u32> edges;

    bool load(const PackageData& pkg, i32 ref, i32 node, u32 expected, Argument arg, std::string_view conversion = {}) {
        if (!object(pkg, ref, node, pin_class, block)) return false;
        object_id = ref;
        const auto* id = get(block, "Id", "StructProperty(TG_Id(/Script/TextureGraph))");
        const auto* sig = get(block, "Argument", argument_type);
        const auto* alias = get(block, "AliasName", "NameProperty");
        const auto* key = get(block, "InputVarConverterKey", "NameProperty");
        const auto* connections = get(block, "Edges", "ArrayProperty(StructProperty(TG_Id(/Script/TextureGraph)))");
        const auto* self = get(block, "SelfVar", "StructProperty(TG_Var(/Script/TextureGraph))");
        Block index;
        std::string error;
        Buffer name, value, method;
        u32 packed;
        if (!id || !sig || !alias || !self || sig != &block.props[1] || block.props.size() != 4 + size_t(key != nullptr) + size_t(connections != nullptr) ||
            !encode_fname_bytes(pkg, "None", name, error) || self->raw_value != name ||
            !field_detail::read_fields(pkg, id->raw_value, index, error) || index.bytes_consumed != id->raw_value.size() ||
            !packed_id(index, packed) || packed != expected || !argument(pkg, arg, value) || sig->raw_value != value ||
            !encode_fname_bytes(pkg, arg.name, name, error) || alias->raw_value != name ||
            (conversion.empty() ? key != nullptr : (!key || !encode_fname_bytes(pkg, conversion, method, error) || key->raw_value != method))) return false;
        if (connections) {
            std::vector<Block> items;
            if (!decode_struct_array(pkg, *connections, items) || items.empty()) return false;
            for (const auto& item : items) {
                u32 other;
                if (!packed_id(item, other) || (other >> 16) == (expected >> 16)) return false;
                edges.push_back(other);
            }
        }
        return true;
    }
};

struct Transition {
    const PackageData& pkg;
    i32 node = 0, graph = 0, old = 0, fresh = 0;
    std::vector<i32> nodes{}, pins{};
    Block fields{}, expression{};
    std::array<Pin, 4> inputs{};
    Pin downstream{};

    bool encode(ExportRewrite& edit, bool undo, std::string& error) const;

    bool neighbor(size_t source, u32 base, std::string_view cls, Argument arg, Pin& pin, std::string_view method = {}) const {
        if (inputs[source].edges.size() != 1) return false;
        const auto id = inputs[source].edges.front();
        const size_t n = id >> 16, p = id & 0xffff;
        Block other, expr;
        std::vector<i32> children;
        if (n >= nodes.size() || !object(pkg, nodes[n], graph, node_class, other) || !references(other, "Pins", children) || p >= children.size()) return false;
        const auto* active = get(other, "Expression", "ObjectProperty");
        if (!active || active->raw_value.size() != 4) return false;
        i32 ref;
        std::memcpy(&ref, active->raw_value.data(), 4);
        return object(pkg, ref, nodes[n], cls, expr) && pin.load(pkg, children[p], nodes[n], id, arg, method) &&
               std::ranges::count(pin.edges, base + u32(source)) == 1;
    }

    bool load(i32 selected, bool prepared, bool restoring) {
        const auto& s = pkg.summary;
        if (!pkg.reflection || s.ue4_version != 522 || s.ue5_version != 1018 || s.licensee_version || s.package_flags || !local(pkg, selected)) return false;
        node = pkg.exports[selected - 1].outer_index;
        if (!local(pkg, node)) return false;
        graph = pkg.exports[node - 1].outer_index;
        if (!local(pkg, graph) || !object(pkg, node, graph, node_class, fields) || !references(fields, "Pins", pins) ||
            pins.size() != 4 || pins.front() != selected) return false;
        const auto root = pkg.exports[graph - 1].outer_index;
        Block table;
        if (!object(pkg, graph, root, "/Script/TextureGraph.TG_Graph", table) ||
            field_detail::reflected_class_path(pkg, pkg.exports[root - 1].class_index) != "/Script/TextureGraph.TextureGraph" ||
            !references(table, "Nodes", nodes) || std::ranges::count(nodes, node) != 1) return false;
        const auto base = u32(std::ranges::find(nodes, node) - nodes.begin()) << 16;
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto& item = pkg.exports[i];
            if (item.outer_index != node || std::ranges::find(pins, i32(i + 1)) != pins.end()) continue;
            const auto cls = field_detail::reflected_class_path(pkg, item.class_index);
            if (cls == subtract && !old) old = i32(i + 1);
            else if (cls == threshold && prepared && i + 1 == pkg.exports.size()) fresh = i32(i + 1);
            else return false;
        }
        const auto* active = get(fields, "Expression", "ObjectProperty");
        if (!old || bool(fresh) != prepared || !active || active->raw_value != encode_object_property_bytes(restoring ? fresh : old) ||
            !object(pkg, old, node, subtract, expression) || expression.props.size() != 4 || !get(expression, "BaseOutputSettings", settings_type)) return false;
        for (auto name : {"Input1", "Input2", "Output"}) {
            const auto* v = get(expression, name, "StructProperty(TG_Variant(/Script/TextureGraph))", 0x08);
            if (!v || v->raw_value.size() != 18 || v->raw_value[0] != 3) return false;
        }
        if (prepared) {
            Block replacement;
            if (!object(pkg, fresh, node, threshold, replacement) || replacement.props.size() != 1 ||
                pkg.exports[fresh - 1].class_index != -i32(pkg.imports.size()) || pkg.exports[fresh - 1].object_name != "TG_Expression_Threshold_0") return false;
            const auto* settings = get(replacement, "BaseOutputSettings", settings_type);
            if (!settings || settings->raw_value != get(expression, "BaseOutputSettings", settings_type)->raw_value) return false;
        }
        for (u32 i = 0; i < 4; ++i) {
            const auto method = i >= 2 ? "" : restoring ? "None" : i == 0 ? converter : "floatToFTG_Variant";
            if (!inputs[i].load(pkg, pins[i], node, base + i, (restoring ? filter : math)[i], method)) return false;
        }
        Pin texture, scalar;
        return inputs[2].edges.empty() && neighbor(0, base, "/Script/TextureGraph.TG_Expression_Texture", filter[3], texture) &&
               neighbor(1, base, "/Script/TextureGraph.TG_Expression_Scalar", {"ValueOut", "float", 1}, scalar) &&
               neighbor(3, base, "/Script/TextureGraph.TG_Expression_MAD", math[0], downstream, restoring ? converter : variant_converter) &&
               downstream.edges.size() == 1;
    }
};

bool replace(const PackageData& pkg, ExportRewrite& edit, const TaggedProperty& p, Buffer payload, std::string& error) {
    PropertyWriteSpec tag;
    tag.name = p.name;
    tag.type_nodes = p.type_nodes;
    tag.payload = p.raw_value;
    Buffer before, after;
    if (p.total_end_offset > edit.bytes.size() || p.tag_offset > p.total_end_offset || !encode_tagged_property(pkg, tag, before, error) ||
        !std::ranges::equal(before, Bytes(edit.bytes).subspan(p.tag_offset, p.total_end_offset - p.tag_offset))) return false;
    tag.payload = std::move(payload);
    if (!encode_tagged_property(pkg, tag, after, error)) return false;
    auto at = edit.bytes.erase(edit.bytes.begin() + p.tag_offset, edit.bytes.begin() + p.total_end_offset);
    edit.bytes.insert(at, after.begin(), after.end());
    edit.update_script_offsets = true;
    edit.script_end_offset = edit.bytes.size() - 4;
    return true;
}

}

bool prepare_ue_texture_threshold(Bytes source, size_t pin, Buffer& prepared, i32& expression, LocalExportReceipt& receipt,
                                  std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    error.clear();
    detail::LocalExportPlan plan;
    plan.type = threshold;
    Transition op{pkg};
    if (opts.undo || opts.receipt || !read_ue_uasset(source, pkg, error, opts) || pin >= pkg.exports.size() ||
        !plan.concrete(pkg) || !op.load(i32(pin + 1), false, false)) {
        if (error.empty()) error = "expected a texture and scalar subtract node with reciprocal connections";
        return false;
    }
    const auto* input = pkg.reflection->find_property(threshold, "Input");
    const auto* value = pkg.reflection->find_property(threshold, "Threshold");
    const auto* output = pkg.reflection->find_property(threshold, "Output");
    if (!input || input->kind != "StructProperty" || input->target != "/Script/TextureGraph.TG_Texture" || !value || value->kind != "FloatProperty" ||
        !output || output->kind != input->kind || output->target != input->target || !pkg.reflection->is_a(threshold, "/Script/TextureGraph.TG_Expression")) {
        error = "missing threshold expression signature"; return false;
    }
    plan.outer = op.node;
    plan.owner = size_t(op.node - 1);
    plan.additional_names = {"Input", "Threshold", "float", "FTG_Texture"};
    const auto* settings = get(op.expression, "BaseOutputSettings", settings_type);
    auto& field = plan.fields.emplace_back();
    field.name = settings->name;
    field.type_nodes = settings->type_nodes;
    field.payload = settings->raw_value;
    return plan.prepare(source, prepared, expression, receipt, error, opts);
}

i32 detail::threshold_pin(const PackageData& pkg) {
    if (!pkg.reflection || pkg.summary.ue5_version != 1018 || pkg.exports.empty()) return 0;
    const auto& child = pkg.exports.back();
    if (child.object_name != "TG_Expression_Threshold_0" || !local(pkg, child.outer_index) ||
        field_detail::reflected_class_path(pkg, child.class_index) != threshold) return 0;
    const auto& node = pkg.exports[child.outer_index - 1];
    Block fields;
    std::vector<i32> pins;
    if (!object(pkg, child.outer_index, node.outer_index, node_class, fields) || !references(fields, "Pins", pins) ||
        pins.size() != 4 || !local(pkg, pins[0])) return 0;
    return pins.front();
}

bool detail::texture_node_edit(const PackageData& pkg, const FieldEdit& request, ExportRewrite& edit, std::string& error) {
    const bool undo = request.undo != nullptr;
    Transition op{pkg};
    if (!request.allow_container_changes || request.layouts || request.path != "Argument" || request.expected_type != "StructProperty" ||
        request.array_index > 0 || (request.ordinal != 1 && request.ordinal != std::string_view::npos) ||
        !op.load(i32(edit.export_index + 1), true, undo)) return false;
    const auto& desired = undo ? math : filter;
    auto expected = op.inputs[0].block.props[1];
    Buffer actual;
    if (!argument(pkg, desired[0], expected.raw_value) || !encode_field_value(pkg, expected, request.values, request.value_id, actual, error) ||
        expected.raw_value != actual) return false;
    return op.encode(edit, undo, error);
}

bool Transition::encode(ExportRewrite& edit, bool undo, std::string& error) const {
    const auto& desired = undo ? math : filter;
    auto& group = edit.linked_exports;
    auto add = [&](i32 ref) -> ExportRewrite& { return group.emplace_back(ExportRewrite{size_t(ref - 1), pkg.exports[ref - 1].raw_tail}); };
    if (!replace(pkg, add(node), *get(fields, "Expression", "ObjectProperty"), encode_object_property_bytes(undo ? old : fresh), error)) return false;
    auto change_name = [&](ExportRewrite& plan, const Pin& pin, std::string_view name, std::string_view value) {
        Buffer bytes;
        const auto* p = get(pin.block, name, "NameProperty");
        return p && encode_fname_bytes(pkg, value, bytes, error) && replace(pkg, plan, *p, std::move(bytes), error);
    };
    for (size_t i : {0, 1, 3}) {
        const auto& pin = inputs[i];
        auto& plan = i ? add(pin.object_id) : edit;
        if (i < 2 && (!change_name(plan, pin, "InputVarConverterKey", undo ? (i ? "floatToFTG_Variant" : converter) : "None") ||
                      !change_name(plan, pin, "AliasName", desired[i].name))) return false;
        Buffer next;
        if (!argument(pkg, desired[i], next) || !replace(pkg, plan, pin.block.props[1], std::move(next), error)) return false;
    }
    return change_name(add(downstream.object_id), downstream, "InputVarConverterKey", undo ? variant_converter : converter);
}

bool detail::complete_texture_edit(const PackageData& pkg, std::span<const ExportRewrite> edits, bool linked, bool undo) {
    const auto pin = threshold_pin(pkg);
    if (!pin) return !linked;
    Transition op{pkg};
    if (!op.load(pin, true, undo)) return !linked;
    if (!linked) return std::ranges::none_of(edits, [&](const auto& edit) {
        const auto i = edit.export_index + 1;
        return i == size_t(op.node) || i == size_t(op.downstream.object_id) ||
               std::ranges::find(op.pins, i32(i)) != op.pins.end();
    });
    ExportRewrite expected{size_t(pin - 1), pkg.exports[pin - 1].raw_tail};
    std::string error;
    if (!op.encode(expected, undo, error) || edits.size() != expected.linked_exports.size() + 1) return false;
    auto matches = [](const ExportRewrite& a, const ExportRewrite& b) {
        return a.export_index == b.export_index && a.bytes == b.bytes && a.update_script_offsets == b.update_script_offsets &&
               a.script_start_offset == b.script_start_offset && a.script_end_offset == b.script_end_offset && a.new_names.empty() &&
               !a.append_null_path && a.removed_ordinal == std::string_view::npos && !a.row_structure && a.physics_body_count == -1 && !a.notify_object;
    };
    return matches(edits.back(), expected) && std::ranges::equal(edits.first(edits.size() - 1), expected.linked_exports, matches);
}

}
