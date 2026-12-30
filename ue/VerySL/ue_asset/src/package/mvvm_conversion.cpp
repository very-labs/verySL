#include "local_export.hpp"

#include "asset_names.hpp"
#include "field_codec.hpp"
#include "reference_import.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/graph_pin_codec.hpp"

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
using Spec = PropertyWriteSpec;

constexpr auto module = "/Script/ModelViewViewModelBlueprint";
constexpr auto view_type = "/Script/ModelViewViewModelBlueprint.MVVMBlueprintView";
constexpr auto binding_type = "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewBinding";
constexpr auto link_type = "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewConversionPath";
constexpr auto function_type = "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewConversionFunction";
constexpr auto path_type = "StructProperty(MVVMBlueprintPropertyPath(/Script/ModelViewViewModelBlueprint))";
constexpr auto conversion_type = "StructProperty(MVVMBlueprintViewConversionPath(/Script/ModelViewViewModelBlueprint))";
constexpr auto array_type = "ArrayProperty(StructProperty(MVVMBlueprintViewBinding(/Script/ModelViewViewModelBlueprint)))";
constexpr auto guid_type = "StructProperty(Guid(/Script/CoreUObject))";
constexpr auto math_library = "/Script/Engine.KismetMathLibrary";
constexpr auto forward_slot = "SourceToDestinationConversion";
constexpr auto back_slot = "DestinationToSourceConversion";
constexpr auto forward_mode = "EMVVMBindingMode::OneWayToDestination";
constexpr auto back_mode = "EMVVMBindingMode::OneWayToSource";
constexpr auto no_source = "EMVVMBlueprintFieldPathSource::None";
constexpr auto valid_pin = "EMVVMBlueprintPinStatus::Valid";
constexpr auto function = "EMVVMBlueprintFunctionReferenceType::Function";

const TaggedProperty* get(const Block& block, std::string_view name, std::string_view type, u8 flags = 0) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) {
        if (detail::asset::folded(p.name) != detail::asset::folded(name)) continue;
        if (result || p.name != name || p.type_display != type || p.flags != flags || p.array_index || !p.prop_guid.empty()) return nullptr;
        result = &p;
    }
    return result;
}

bool read(const PackageData& pkg, const ExportEntry& exp, Block& fields) {
    Bytes tail;
    std::string error;
    return read_export_properties(pkg, exp, exp.raw_tail, fields, tail, error);
}

bool nested(const PackageData& pkg, const TaggedProperty* p, Block& out) {
    std::string error;
    return p && decode_struct_fields(pkg, p->raw_value, out, error) && out.bytes_consumed == p->raw_value.size();
}

bool one(const PackageData& pkg, const TaggedProperty* p, Block& out) {
    std::vector<Block> list;
    if (!p || p->raw_value.size() > 65536 || p->raw_value.size() < 4 || p->raw_value[0] != 1 || p->raw_value[1] ||
        p->raw_value[2] || p->raw_value[3] || !decode_struct_array(pkg, *p, list) || list.size() != 1) return false;
    out = std::move(list.front());
    return true;
}

bool object(const Block& fields, std::string_view name, i32& id) {
    const auto* p = get(fields, name, "ObjectProperty");
    if (!p || p->raw_value.size() != 4) return false;
    std::memcpy(&id, p->raw_value.data(), 4);
    return true;
}

bool symbol(const TaggedProperty* p, std::string_view name) {
    return p && p->vsl_value.size() == name.size() + 2 && p->vsl_value.front() == '"' && p->vsl_value.back() == '"' &&
           std::string_view(p->vsl_value).substr(1, name.size()) == name;
}

bool nonzero(const TaggedProperty* p) {
    return p && p->raw_value.size() == 16 && std::ranges::any_of(p->raw_value, [](u8 x) { return x != 0; });
}

std::string wrapper(const Block& binding) {
    const auto* p = get(binding, "BindingId", guid_type, 8);
    if (!nonzero(p) || p->vsl_value.size() != 34) return {};
    std::string name = "__";
    for (size_t i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) name += '-';
        const char c = p->vsl_value[i + 1];
        name += c >= 'A' && c <= 'F' ? char(c + 'a' - 'A') : c;
    }
    return name + "_SourceToDest";
}

bool declarations(const PackageData& pkg) {
    const auto& types = *pkg.reflection;
    const auto* a = types.find_property(view_type, "Bindings");
    const auto* c = types.find_property(binding_type, "Conversion");
    if (!a || a->kind != "ArrayProperty" || !a->element || a->element->kind != "StructProperty" || a->element->target != binding_type ||
        !c || c->kind != "StructProperty" || c->target != link_type) return false;
    for (auto name : {forward_slot, back_slot}) {
        const auto* p = types.find_property(link_type, name);
        if (!p || p->kind != "ObjectProperty" || p->target != function_type || field_detail::transient_reference(p)) return false;
    }
    const auto* f = types.find_function(math_library, "Not_PreBool");
    return f && f->path == "/Script/Engine.KismetMathLibrary:Not_PreBool" && f->flags == "0x0000000014022403" &&
           f->parameters.size() == 2 && f->parameters[0].direction == "In" && f->parameters[0].name == "A" &&
           f->parameters[1].direction == "Return" && std::ranges::all_of(f->parameters, [](const auto& p) {
               return p.kind == "BoolProperty" && p.array_dim == 1;
           });
}

i32 widget_owner(const PackageData& pkg, const ExportEntry& view) {
    auto owner = [&](const ExportEntry& e, std::string_view type) {
        return e.outer_index > 0 && size_t(e.outer_index) <= pkg.exports.size() && !e.super_index && !e.template_index &&
               e.object_flags == 8 && field_detail::reflected_class_path(pkg, e.class_index) == type;
    };
    if (!owner(view, view_type)) return 0;
    const auto& extension = pkg.exports[view.outer_index - 1];
    if (!owner(extension, "/Script/ModelViewViewModelBlueprint.MVVMWidgetBlueprintExtension_View")) return 0;
    const auto& bp = pkg.exports[extension.outer_index - 1];
    return !bp.outer_index && bp.object_flags == 11 && !bp.super_index && !bp.template_index &&
           field_detail::reflected_class_path(pkg, bp.class_index) == "/Script/UMGEditor.WidgetBlueprint" ? extension.outer_index : 0;
}

struct Endpoint {
    std::string name;
    Buffer guid, context;
    i32 parent = 0;

    bool parse(const PackageData& pkg, const TaggedProperty* path, bool self) {
        Block data, step, member;
        if (!nested(pkg, path, data) || !symbol(get(data, "WidgetName", "NameProperty"), "None") ||
            !symbol(get(data, "Source", "EnumProperty(EMVVMBlueprintFieldPathSource(/Script/ModelViewViewModelBlueprint), ByteProperty)"),
                    self ? "EMVVMBlueprintFieldPathSource::SelfContext" : "EMVVMBlueprintFieldPathSource::ViewModel") ||
            !one(pkg, get(data, "Paths", "ArrayProperty(StructProperty(MVVMBlueprintFieldPath(/Script/ModelViewViewModelBlueprint)))"), step) ||
            !symbol(get(step, "BindingKind", "EnumProperty(EBindingKind(/Script/UMG), ByteProperty)"), "EBindingKind::Property") ||
            !nested(pkg, get(step, "BindingReference", "StructProperty(MemberReference(/Script/Engine))"), member) ||
            !object(member, "MemberParent", parent) || (self ? parent != 0 : parent >= 0) ||
            !get(member, "bSelfContext", "BoolProperty", self ? 16 : 0) || !get(member, "bWasDeprecated", "BoolProperty") ||
            !symbol(get(member, "MemberScope", "StrProperty"), "")) return false;
        const auto* id = get(member, "MemberGuid", guid_type, 8);
        const auto* value = get(member, "MemberName", "NameProperty");
        const auto* source = get(data, "ContextId", guid_type, 8);
        if (!nonzero(id) || !value || value->vsl_value.size() < 3 || !source || source->raw_value.size() != 16 ||
            nonzero(source) == self || !get(data, "bDeprecatedSource", "BoolProperty", 16) ||
            (pkg.summary.ue5_version == 1017 && !get(data, "bIsComponent", "BoolProperty"))) return false;
        name = value->vsl_value;
        guid = id->raw_value;
        context = source->raw_value;
        return true;
    }

    bool check_variable(const PackageData& pkg, const ExportEntry& bp) const {
        Block data;
        if (!read(pkg, bp, data)) return false;
        const bool old = pkg.summary.ue5_version == 1011;
        const auto* vars = get(data, "NewVariables", old ? "ArrayProperty(StructProperty)" :
            "ArrayProperty(StructProperty(BPVariableDescription(/Script/Engine)))");
        std::vector<Block> entries;
        if (!vars || !decode_struct_array(pkg, *vars, entries)) return false;
        bool found = false;
        for (const auto& entry : entries) {
            const auto* var = get(entry, "VarName", "NameProperty");
            const auto* id = get(entry, "VarGuid", old ? "StructProperty(Guid)" : guid_type, old ? 0 : 8);
            if (!var || !id) return false;
            if (detail::asset::folded(var->vsl_value) != detail::asset::folded(name) && id->raw_value != guid) continue;
            const auto* t = get(entry, "VarType", old ? "StructProperty(EdGraphPinType)" : "StructProperty(EdGraphPinType(/Script/Engine))", old ? 0 : 8);
            const auto* meta = get(entry, "MetaDataArray", old ? "ArrayProperty(StructProperty)" :
                "ArrayProperty(StructProperty(BPVariableMetaDataEntry(/Script/Engine)))");
            const auto* flags = get(entry, "PropertyFlags", "UInt64Property");
            std::vector<Block> tags;
            GraphPinType pin;
            size_t used = 0;
            std::string error;
            if (found || var->vsl_value != name || id->raw_value != guid || !flags || flags->raw_value.size() != 8 ||
                (flags->raw_value.front() & 0x14) != 4 || !t || !decode_graph_pin_type(pkg, t->raw_value, pin, used, error) ||
                used != t->raw_value.size() || pin.category != "bool" || pin.container || pin.subcategory_object || pin.is_const ||
                pin.is_reference || pin.is_weak_pointer || pin.is_uobject_wrapper || pin.member_parent || !meta ||
                !decode_struct_array(pkg, *meta, tags) || std::ranges::count_if(tags, [](const auto& tag) {
                    return symbol(get(tag, "DataKey", "NameProperty"), "FieldNotify");
                }) != 1) return false;
            found = true;
        }
        return found;
    }
};

bool view_model(const PackageData& pkg, const PackageData& vm, const Endpoint& endpoint, const Block& view) {
    const auto path = detail::engine_asset_import(pkg, endpoint.parent, "BlueprintGeneratedClass");
    if (path.empty() || !vm.summary.folder_name.starts_with('/') || vm.summary.ue4_version != 522 || vm.summary.licensee_version ||
        (vm.summary.ue5_version != 1011 && vm.summary.ue5_version != 1013) || (vm.summary.package_flags & 0x24840u)) return false;
    Block context;
    i32 cls = 0;
    if (!one(pkg, get(view, "AvailableViewModels", "ArrayProperty(StructProperty(MVVMBlueprintViewModelContext(/Script/ModelViewViewModelBlueprint)))"), context) ||
        !object(context, "NotifyFieldValueClass", cls) || cls != endpoint.parent) return false;
    const auto* id = get(context, "ViewModelContextId", guid_type, 8);
    if (!id || id->raw_value != endpoint.context) return false;
    const ExportEntry* blueprint = nullptr;
    const ExportEntry* generated = nullptr;
    for (const auto& e : vm.exports) {
        if (e.outer_index || path != vm.summary.folder_name + "." + e.object_name + (e.object_flags == 11 ? "_C" : "")) continue;
        if (e.object_flags == 11 && !blueprint && asset_object_path(vm, e.class_index) == "/Script/Engine.Blueprint") blueprint = &e;
        else if (e.object_flags == 9 && !generated && asset_object_path(vm, e.class_index) == "/Script/Engine.BlueprintGeneratedClass" &&
                 field_detail::reflected_class_path(vm, e.super_index) == "/Script/ModelViewViewModel.MVVMViewModelBase") generated = &e;
        else return false;
    }
    return blueprint && generated && endpoint.check_variable(vm, *blueprint);
}

Spec value(std::string name, std::string kind, Buffer bytes = {}) {
    Spec field;
    field.name = std::move(name);
    field.type_nodes = {{std::move(kind), 0}};
    field.payload = std::move(bytes);
    return field;
}

Spec structure(std::string name, std::string type, Buffer bytes = {}, std::string package = module) {
    auto field = value(std::move(name), "StructProperty", std::move(bytes));
    field.type_nodes = {{"StructProperty", 1}, {std::move(type), 1}, {std::move(package), 0}};
    return field;
}

Spec enumeration(std::string name, std::string type) {
    auto field = value(std::move(name), "EnumProperty");
    field.type_nodes = {{"EnumProperty", 2}, {std::move(type), 1}, {module, 0}, {"ByteProperty", 0}};
    return field;
}

bool compatible(const BootstrapRegistry& registry, std::string_view owner, std::span<const Spec> fields) {
    for (const auto& field : fields) {
        const auto* prop = registry.find_property(owner, field.name);
        const auto& nodes = field.type_nodes;
        if (!prop || prop->name != field.name || prop->array_dim != 1 || prop->kind != nodes[0].name || field_detail::transient_reference(prop)) return false;
        size_t i = 0;
        if (prop->kind == "ArrayProperty") {
            prop = prop->element.get();
            if (!prop || nodes.size() < 2 || prop->kind != nodes[++i].name) return false;
        }
        if ((prop->kind == "StructProperty" || prop->kind == "EnumProperty") &&
            (nodes.size() <= i + 2 || prop->target != nodes[i + 2].name + "." + nodes[i + 1].name)) return false;
    }
    return true;
}

bool path_change(const PackageData& pkg, const Block& fields, Buffer& bytes) {
    std::vector<Spec> specs;
    bool paths = false, context = false, source = false, deprecated = false;
    std::string error;
    for (const auto& p : fields.props) {
        auto& s = specs.emplace_back();
        s.name = p.name;
        s.type_nodes = p.type_nodes;
        s.flags = p.flags;
        s.payload = p.raw_value;
        if (p.name == "Paths") { s.payload.assign(4, 0); paths = true; }
        else if (p.name == "ContextId") { s.payload.assign(16, 0); context = true; }
        else if (p.name == "Source") { if (!encode_fname_bytes(pkg, no_source, s.payload, error)) return false; source = true; }
        else if (p.name == "bDeprecatedSource") { s.flags = 0; deprecated = true; }
        else if (p.name != "WidgetName" && p.name != "bIsComponent") return false;
    }
    return paths && context && source && deprecated && encode_struct_property_payload(pkg, specs, bytes, error);
}

bool replace(const PackageData& pkg, Buffer& data, const TaggedProperty& p, const Buffer& payload) {
    if (p.tag_offset > p.total_end_offset || p.total_end_offset > data.size() || p.flags || p.array_index) return false;
    Spec s;
    s.name = p.name;
    s.type_nodes = p.type_nodes;
    s.payload = payload;
    std::string error;
    Buffer tag;
    if (!encode_tagged_property(pkg, s, tag, error)) return false;
    data.erase(data.begin() + p.tag_offset, data.begin() + p.total_end_offset);
    data.insert(data.begin() + p.tag_offset, tag.begin(), tag.end());
    return true;
}

}

bool prepare_ue_mvvm_boolean_not(Bytes source, size_t view_export, Bytes model, MVVMDirection direction, Buffer& prepared,
                                 i32& conversion, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    PackageData pkg, vm;
    const bool forward = direction == MVVMDirection::SourceToDestination;
    auto fail = [&](const char* message) { error = message; return false; };
    if (!opts.reflection || opts.receipt || opts.undo || (!forward && direction != MVVMDirection::DestinationToSource))
        return fail("expected a reflected MVVM binding direction");
    if (!read_ue_uasset(source, pkg, error, opts) || !read_ue_uasset(model, vm, error, opts)) return false;
    const auto& s = pkg.summary;
    if (s.ue4_version != 522 || (s.ue5_version != 1017 && s.ue5_version != 1013) || s.licensee_version ||
        view_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX) || !declarations(pkg)) return fail("unsupported MVVM view or conversion declaration");
    detail::LocalExportPlan plan;
    plan.type = function_type;
    plan.owner = view_export;
    plan.outer = widget_owner(pkg, pkg.exports[view_export]);
    plan.flags = 0;
    plan.use = ReferenceUse::EditorOnly;
    if (!plan.outer || !plan.concrete(pkg)) return fail("expected an owned widget blueprint view");
    for (const auto& e : pkg.exports) if (e.outer_index == plan.outer && (asset_object_path(pkg, e.class_index) == function_type ||
        detail::asset::folded(e.object_name) == "mvvmblueprintviewconversionfunction_0")) return fail("widget already has a conversion");
    for (size_t i = 0; i < pkg.imports.size(); ++i) {
        if (field_detail::reflected_class_path(pkg, -i32(i) - 1) != math_library) continue;
        if (plan.dependency) return fail("ambiguous math library");
        plan.dependency = -i32(i) - 1;
    }
    Block view, binding, links;
    i32 a, b;
    if (!plan.dependency || !read(pkg, pkg.exports[view_export], view) || !one(pkg, get(view, "Bindings", array_type), binding) ||
        !nested(pkg, get(binding, "Conversion", conversion_type), links) || links.props.size() != 2 ||
        !object(links, forward_slot, a) || !object(links, back_slot, b) || a || b ||
        !get(binding, "bEnabled", "BoolProperty", 16) || !get(binding, "bCompile", "BoolProperty", 16) ||
        !symbol(get(binding, "BindingType", "EnumProperty(EMVVMBindingMode(/Script/ModelViewViewModel), ByteProperty)"), forward_mode) ||
        (plan.name_value = wrapper(binding)).empty()) return fail("expected a single active direct binding and math library");
    const auto* src = get(binding, "SourcePath", path_type);
    const auto* dst = get(binding, "DestinationPath", path_type);
    Endpoint left, right;
    if (!left.parse(pkg, src, false) || !right.parse(pkg, dst, true)) return fail("expected property paths from view model to widget");
    if (!view_model(pkg, vm, left, view)) return fail("unverified view model class, context or notifying boolean");
    if (!right.check_variable(pkg, pkg.exports[plan.outer - 1])) return fail("unverified widget notifying boolean");
    if (forward) plan.second_dependency = left.parent;
    plan.conversion = detail::MVVMBooleanNot{forward ? src->raw_value : dst->raw_value, forward ? dst->raw_value : Buffer{}};
    return plan.prepare(source, prepared, conversion, receipt, error, opts);
}

bool detail::LocalExportPlan::conversion_fields(PackageData& pkg, std::string& error) {
    std::array member{value("MemberParent", "ObjectProperty", encode_object_property_bytes(dependency)), value("MemberName", "NameProperty")};
    std::array reference{structure("FunctionReference", "MemberReference", {}, "/Script/Engine"), enumeration("Type", "EMVVMBlueprintFunctionReferenceType")};
    std::array id{value("PinNames", "ArrayProperty")};
    id[0].type_nodes = {{"ArrayProperty", 1}, {"NameProperty", 0}};
    std::array pin{structure("Id", "MVVMBlueprintPinId"), structure("Path", "MVVMBlueprintPropertyPath", conversion->input),
                   value("DefaultString", "StrProperty", encode_fstring_bytes("false")), value("DefaultText", "TextProperty", {0,0,0,0,255,0,0,0,0}),
                   value("DefaultObject", "ObjectProperty", Buffer(4)), value("bSplit", "BoolProperty"), enumeration("Status", "EMVVMBlueprintPinStatus")};
    if (!conversion->destination.empty()) fields.push_back(structure("DestinationPath", "MVVMBlueprintPropertyPath", conversion->destination));
    const auto n = fields.size();
    fields.push_back(structure("ConversionFunction", "MVVMBlueprintFunctionReference"));
    fields.push_back(value("GraphName", "NameProperty"));
    fields.push_back(value("SavedPins", "ArrayProperty"));
    fields.back().type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 1}, {"MVVMBlueprintPin", 1}, {module, 0}};
    const auto& types = *pkg.reflection;
    if (!compatible(types, "/Script/Engine.MemberReference", member) || !compatible(types, function_type, fields) ||
        !compatible(types, "/Script/ModelViewViewModelBlueprint.MVVMBlueprintFunctionReference", reference) ||
        !compatible(types, "/Script/ModelViewViewModelBlueprint.MVVMBlueprintPinId", id) ||
        !compatible(types, "/Script/ModelViewViewModelBlueprint.MVVMBlueprintPin", pin)) {
        error = "incompatible conversion function or pin declaration"; return false;
    }
    std::vector<std::string> names{"Not_PreBool", "A", valid_pin, function, no_source};
    if (conversion->destination.empty()) names.emplace_back(back_mode);
    auto collect = [&](const auto& specs) { for (const auto& s : specs) collect_required_names(s, names); };
    collect(member); collect(reference); collect(id); collect(pin);
    Buffer input, bytes;
    return local_names(pkg, names, error) && encode_fname_bytes(pkg, "Not_PreBool", member[1].payload, error) &&
           encode_struct_property_payload(pkg, member, reference[0].payload, error) && encode_fname_bytes(pkg, function, reference[1].payload, error) &&
           encode_struct_property_payload(pkg, reference, fields[n].payload, error) && encode_fname_bytes(pkg, "A", input, error) &&
           encode_array_property_payload(pkg, {input}, id[0].payload, error) && encode_struct_property_payload(pkg, id, pin[0].payload, error) &&
           encode_fname_bytes(pkg, valid_pin, pin.back().payload, error) && encode_struct_property_payload(pkg, pin, bytes, error) &&
           encode_array_property_payload(pkg, {bytes}, fields.back().payload, error);
}

bool detail::edit_mvvm_conversion(const PackageData& pkg, const ExportEntry& owner, TaggedProperty& p, bool restoring) {
    if (p.name != "Bindings" || p.type_display != array_type || p.flags || p.array_index || !pkg.reflection || pkg.exports.empty() ||
        (pkg.summary.ue5_version != 1017 && pkg.summary.ue5_version != 1013) || !declarations(pkg)) return false;
    const auto widget = widget_owner(pkg, owner);
    const auto& child = pkg.exports.back();
    if (!widget || child.outer_index != widget || child.object_flags || child.super_index || child.template_index ||
        child.object_name != "MVVMBlueprintViewConversionFunction_0" || field_detail::reflected_class_path(pkg, child.class_index) != function_type) return false;
    Block binding, links, data, ref, member, pin, id, path;
    if (!one(pkg, &p, binding) || !read(pkg, child, data) || (data.props.size() != 3 && data.props.size() != 4)) return false;
    const bool forward = data.props.size() == 4;
    const auto* input = get(binding, forward ? "SourcePath" : "DestinationPath", path_type);
    const auto* output = get(binding, forward ? "DestinationPath" : "SourcePath", path_type);
    const auto* mode = get(binding, "BindingType", "EnumProperty(EMVVMBindingMode(/Script/ModelViewViewModel), ByteProperty)");
    const auto* link = get(binding, "Conversion", conversion_type);
    const auto* target = get(data, "DestinationPath", path_type);
    i32 library, a, b;
    const auto graph = wrapper(binding);
    if (!input || !output || !mode || !link || !symbol(mode, restoring && !forward ? back_mode : forward_mode) ||
        !(input->tag_offset < mode->tag_offset && mode->tag_offset < link->tag_offset) || !nested(pkg, link, links) ||
        links.props.size() != 2 || !object(links, forward ? forward_slot : back_slot, a) || !object(links, forward ? back_slot : forward_slot, b) ||
        b || a != (restoring ? i32(pkg.exports.size()) : 0) || (forward && (!target || target->raw_value != output->raw_value)) ||
        graph.empty() || !symbol(get(data, "GraphName", "NameProperty"), graph) ||
        !nested(pkg, get(data, "ConversionFunction", "StructProperty(MVVMBlueprintFunctionReference(/Script/ModelViewViewModelBlueprint))"), ref) ||
        !symbol(get(ref, "Type", "EnumProperty(EMVVMBlueprintFunctionReferenceType(/Script/ModelViewViewModelBlueprint), ByteProperty)"), function) ||
        !nested(pkg, get(ref, "FunctionReference", "StructProperty(MemberReference(/Script/Engine))"), member) ||
        !object(member, "MemberParent", library) || library >= 0 || field_detail::reflected_class_path(pkg, library) != math_library ||
        !symbol(get(member, "MemberName", "NameProperty"), "Not_PreBool") ||
        !one(pkg, get(data, "SavedPins", "ArrayProperty(StructProperty(MVVMBlueprintPin(/Script/ModelViewViewModelBlueprint)))"), pin) ||
        !nested(pkg, get(pin, "Id", "StructProperty(MVVMBlueprintPinId(/Script/ModelViewViewModelBlueprint))"), id) ||
        !symbol(get(pin, "Status", "EnumProperty(EMVVMBlueprintPinStatus(/Script/ModelViewViewModelBlueprint), ByteProperty)"), valid_pin)) return false;
    const auto* label = get(id, "PinNames", "ArrayProperty(NameProperty)");
    const auto* saved = get(pin, "Path", path_type);
    Endpoint left, right;
    Buffer empty;
    if (!label || label->vsl_value != "[\"A\"]" || !nested(pkg, saved, path) || !left.parse(pkg, saved, !forward) ||
        !right.parse(pkg, output, forward) || !path_change(pkg, path, empty) || input->raw_value != (restoring ? empty : saved->raw_value)) return false;
    Buffer fields(p.raw_value.begin() + 4, p.raw_value.end()), slots = link->raw_value, direction;
    const auto* slot = get(links, forward ? forward_slot : back_slot, "ObjectProperty");
    std::string error;
    return slot && replace(pkg, slots, *slot, encode_object_property_bytes(restoring ? 0 : i32(pkg.exports.size()))) &&
           replace(pkg, fields, *link, slots) && (forward || (encode_fname_bytes(pkg, restoring ? forward_mode : back_mode, direction, error) &&
           replace(pkg, fields, *mode, direction))) && replace(pkg, fields, *input, restoring ? saved->raw_value : empty) &&
           encode_array_property_payload(pkg, {fields}, p.raw_value, error);
}

}
