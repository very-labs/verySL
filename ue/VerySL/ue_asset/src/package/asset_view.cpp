#include "asset_view.hpp"
#include "asset_imports.hpp"
#include "asset_motion.hpp"
#include "field_codec.hpp"
#include "projection.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/text/parser.hpp"
#include "vsl_string.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace detail::asset {
namespace {
using Error = std::runtime_error;

bool is_declaration(const PackageData& pkg, const ExportEntry& e, const Object& obj) {
    if (e.object_flags & 0x10u) return false;
    if (obj.kind == AssetKind::UserEnum || obj.kind == AssetKind::UserStruct || !e.class_index) return true;
    return AssetRecord::declaration(pkg, obj.type).has_value();
}

bool bookkeeping(const Object& obj, std::string_view name) {
    if (obj.kind == AssetKind::Blueprint || obj.kind == AssetKind::AnimBlueprint || obj.kind == AssetKind::WidgetBlueprint)
        return name == "LastEditedDocuments" || name == "BlueprintSystemVersion" || name == "bLegacyNeedToPurgeSkelRefs" ||
               name == "BlueprintGuid" || (obj.kind == AssetKind::WidgetBlueprint && name == "WidgetVariableNameToGuidMap");
    if (obj.kind == AssetKind::Material || obj.kind == AssetKind::MaterialInstance || obj.kind == AssetKind::MaterialFunction)
        return name == "StateId" || name == "LightingGuid" || name == "ParameterStateId";
    if (obj.type.starts_with("/Script/Engine.MaterialExpression"))
        return name == "MaterialExpressionGuid" || name == "ExpressionGUID";
    if (obj.type == "/Script/Engine.EdGraph") return name == "GraphGuid";
    if (obj.type == "/Script/Engine.SCS_Node") return name == "VariableGuid";
    if (obj.kind == AssetKind::DataTable) return name == "RowStructPathName";
    return obj.declaration && name == "PropertyGuids";
}

template<class Next>
void check_chains(std::size_t count, Next next, std::string_view relation) {
    std::vector<u8> state(count);
    std::vector<std::size_t> active;
    for (std::size_t start = 0; start < count; ++start) {
        for (auto i = start; i < count && state[i] != 2;) {
            if (state[i] == 1) throw Error("cyclic " + std::string(relation) + " in package");
            state[i] = 1;
            active.push_back(i);
            const auto to = next(i);
            if (to <= 0) break;
            i = std::size_t(to - 1);
            if (i >= count) throw Error("invalid " + std::string(relation) + " in package");
        }
        for (auto i : active) state[i] = 2;
        active.clear();
    }
}
}

i32 object_index(const TaggedProperty& p) {
    i32 result = 0;
    if (p.is_object_reference() && p.raw_value.size() == sizeof(result) && !(p.flags & 0x20u))
        std::memcpy(&result, p.raw_value.data(), sizeof(result));
    return result;
}

std::string Writer::ref(i32 id) const {
    if (!id) return "null";
    if (id > 0) {
        if (std::size_t(id) > objects.size()) throw Error("invalid local object reference");
        const auto& target = objects[id - 1].path;
        for (auto owner = scope; owner > 0; owner = pkg.exports[owner - 1].outer_index) {
            if (scope_paths.contains(objects[owner - 1].path + '.' + target)) return "./" + target;
        }
        return target;
    }
    auto path = asset_object_path(pkg, id);
    if (path.empty()) throw Error("invalid imported object reference " + std::to_string(id));
    return path.starts_with('/') ? reference(path) : reference('/' + path).substr(1);
}

void Writer::collect() {
    const auto count = pkg.exports.size();
    objects.resize(count);
    check_chains(count, [&](auto i) { return pkg.exports[i].class_index; }, "class");
    check_chains(count, [&](auto i) { return pkg.exports[i].super_index; }, "super");
    check_chains(count, [&](auto i) { return pkg.exports[i].template_index; }, "template");
    check_chains(count, [&](auto i) { return pkg.exports[i].outer_index; }, "outer");
    for (std::size_t i = 0; i < count; ++i) {
        const auto& e = pkg.exports[i];
        auto& obj = objects[i];
        obj.name = identifier(e.object_name);
        auto& siblings = e.outer_index > 0 ? objects[e.outer_index - 1].children : roots;
        siblings.push_back(i);
        if (e.class_index > 0) {
            auto& cls = objects[e.class_index - 1];
            cls.declaration = true;
            if (e.object_flags & 0x10u) {
                if (cls.defaults) throw Error("multiple default objects for a class");
                cls.defaults = static_cast<i32>(i + 1);
            }
        }
    }
    auto collect_paths = [&](auto&& self, std::size_t i, const std::string& owner, unsigned depth) -> void {
        if (depth > 64) throw Error("asset ownership depth exceeds 64");
        auto& obj = objects[i];
        obj.path = owner.empty() ? obj.name : owner + '.' + obj.name;
        if (!scope_paths.insert(obj.path).second) throw Error("duplicate asset object: " + obj.path);
        for (auto child : obj.children) self(self, child, obj.path, depth + 1);
    };
    for (auto i : roots) collect_paths(collect_paths, i, {}, 0);
    bool blueprint = false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& e = pkg.exports[i];
        auto& obj = objects[i];
        obj.type = e.class_index ? ref(e.class_index) : "/Script/CoreUObject.Class";
        obj.kind = asset_kind(pkg, e);
        obj.declaration |= is_declaration(pkg, e, obj);
        if (e.outer_index || (e.object_flags & 0x10u)) continue;
        blueprint |= obj.kind == AssetKind::Blueprint || obj.kind == AssetKind::WidgetBlueprint || obj.kind == AssetKind::AnimBlueprint;
    }
    if (decode) graphs(blueprint);
    std::sort(roots.begin(), roots.end(), [&](auto a, auto b) {
        return pkg.exports[a].object_name < pkg.exports[b].object_name;
    });
}

void Writer::bind(std::size_t index, const std::string& field, FieldPath path) {
    if (!bindings) return;
    const auto key = objects[index].path + '.' + field;
    if (!bindings->emplace(key, AssetBinding{index, std::move(path)}).second)
        throw Error("ambiguous asset field: " + key);
}

void Writer::property(const TaggedProperty& p, const std::string& name, std::size_t index,
                      const std::string& prefix, FieldPath path) {
    std::string value;
    if (p.opaque_value || (p.flags & 0x20u) ||
        !field_detail::project_references(pkg, p, [&](i32 id) { return ref(id); }, value)) {
        text += name + " : " + field_type(p) + '\n';
        return;
    }
    text += name + " = " + value + '\n';
    bind(index, prefix + name, std::move(path));
}

void Writer::object(std::size_t index) {
    auto& obj = objects[index];
    const auto& e = pkg.exports[index];
    TaggedPropertyBlock block;
    std::span<const u8> rest;
    std::string reason;
    const bool decoded = decode && !e.raw_tail.empty() && read_export_properties(pkg, e, e.raw_tail, block, rest, reason);
    if (!decoded) block = {};
    std::set<std::size_t> hidden;
    const bool instance = obj.kind == AssetKind::MaterialInstance || obj.kind == AssetKind::MaterialFunctionInstance;
    if (!obj.declaration && (instance || obj.kind == AssetKind::Blackboard)) {
        for (std::size_t i = 0; i < block.props.size(); ++i) {
            const auto& p = block.props[i];
            if (p.name != "Parent" || p.array_index || !p.is_object_reference() || p.opaque_value || (p.flags & 0x20u)) continue;
            if (bindings && !bindings->emplace(obj.path, AssetBinding{index, {"Properties", i}, true}).second)
                throw Error("ambiguous parent field on " + obj.path);
            if (!object_index(p) && !editable) continue;
            if (obj.prototype) throw Error("multiple parents on " + obj.path);
            obj.prototype = object_index(p);
            hidden.insert(i);
        }
    }
    const bool has_parent = obj.prototype != 0;
    if (!obj.declaration && !has_parent && !(e.object_flags & 0x10u)) obj.prototype = e.template_index;
    scope = e.outer_index;
    const auto parent = obj.declaration ? e.super_index : obj.prototype;
    auto type = [&] { return e.class_index > 0 ? ref(e.class_index) : obj.type; };
    const auto base = parent ? ref(parent) : type();
    const bool explicit_class = parent && (obj.declaration || parent < 0 || pkg.exports[parent - 1].class_index != e.class_index);
    if (explicit_class) {
        text += obj.declaration ? "#[{ MetaClass = " : "#[{ Class = ";
        text += type() + " }]\n";
    }
    text += obj.name + " : " + base + " {\n";
    scope = static_cast<i32>(index + 1);
    for (const auto& p : block.props) {
        const auto name = identifier(p.name);
        if (!p.array_index && scope_paths.contains(name)) scope_paths.insert(obj.path + '.' + name);
    }
    std::set<std::string> names{"base", "metaclass", "class"};
    auto relation = [&](const std::string& key, const std::string& value) {
        names.insert(key);
        text += key + " = " + value + '\n';
    };
    if (obj.defaults) relation("ClassDefaultObject", ref(obj.defaults));
    if (!obj.declaration && e.super_index) relation("SuperStruct", ref(e.super_index));
    if (e.template_index && (has_parent || e.template_index != obj.prototype)) relation("Template", ref(e.template_index));
    if (e.outer_index < 0) relation("Outer", ref(e.outer_index));
    if (!editable && (instance || obj.kind == AssetKind::MaterialParameterCollection)) parameters(index, block, hidden);
    for (auto child : obj.children) names.insert(objects[child].name);
    for (std::size_t i = 0; i < block.props.size(); ++i) {
        const auto& p = block.props[i];
        if (hidden.contains(i) || (!editable && bookkeeping(obj, p.name))) continue;
        if (!editable && p.name == "NodeGuid" && graph.contains(index)) continue;
        if (p.name == "UberGraphFrame" && (e.object_flags & 0x10u) && p.type_nodes.size() > 1 &&
            p.type_nodes[1].name == "PointerToUberGraphFrame") continue;
        const auto id = object_index(p);
        if (!editable && id > 0 && !p.array_index && std::size_t(id) <= objects.size() &&
            pkg.exports[id - 1].outer_index == i32(index + 1) && pkg.exports[id - 1].object_name == p.name) continue;
        if (motion_property(*this, index, block, i, names)) continue;
        auto key = field_name(p, names);
        if (!editable && key == "NewVariables" && (obj.kind == AssetKind::Blueprint || obj.kind == AssetKind::WidgetBlueprint ||
            obj.kind == AssetKind::AnimBlueprint) && variables(index, p, i)) continue;
        if (!editable && connection(index, p, key)) continue;
        property(p, key, index, {}, {"Properties", i});
    }
    Model model;
    TailReadResult result;
    if (decoded && !rest.empty() && codecs) {
        result = codecs->read_export_tail(pkg, e, rest, &model);
        if (result.status == TailReadResult::Status::Decoded) native(index, result, model, names);
    } else if (decode && !decoded && !e.raw_tail.empty()) text += special_asset_fields(pkg, e);
    if (context && context->keep_exports) {
        auto& record = context->exports[index];
        record.raw_tail = e.raw_tail;
        record.property_error = std::move(reason);
        record.tail = std::move(result);
    }
    if (auto it = graph.find(index); it != graph.end()) text += it->second;
    for (auto child : obj.children) object(child);
    text += "}\n";
}
}

bool detail::project_asset(const PackageData& pkg, std::string_view path, std::string_view digest,
                           const CodecRegistry* codecs, Model& out, std::string& error, AssetBindings* bindings,
                           SerializationContext* context, bool decode, AssetNames names) {
    try {
        if (bindings) bindings->clear();
        if (context) context->reset(pkg.exports.size());
        if (path.empty()) path = pkg.summary.folder_name.starts_with('/') ? std::string_view(pkg.summary.folder_name) : "/game/asset";
        const auto package = asset::reference(path);
        asset::Writer writer{pkg, codecs, bindings, context, decode, !digest.empty()};
        writer.collect();
        if (!digest.empty()) writer.text = "#[UEAssetSource{ SourceBlake3 = " + escape_vsl_str(digest) + " }]\n";
        writer.text += "package " + package + "\n";
        for (auto index : writer.roots) writer.object(index);
        asset::check_chains(pkg.exports.size(), [&](auto i) { return writer.objects[i].prototype; }, "prototype");
        auto parsed = text::parse_text(writer.text);
        if (parsed.diags.has_errors()) throw std::runtime_error(parsed.diags.items.front().message);
        auto& model = parsed.model;
        if (model.format_ref(model.package_ref) != package || model.root_entries.size() != writer.roots.size() ||
            !check_export_hygiene(model, false).ok()) throw std::runtime_error("unexpected asset structure");
        if (names == AssetNames::Short) {
            asset::Imports imports;
            imports.include(pkg);
            imports.shorten(model, pkg.reflection.get());
        }
        out = std::move(model);
        return true;
    } catch (const std::exception& ex) {
        error = "asset projection: " + std::string(ex.what());
        return false;
    }
}

Model export_package_to_model(const PackageData& pkg, std::string_view path, bool decode,
                              const CodecRegistry* codecs, SerializationContext* context) {
    Model out;
    std::string error;
    if (!detail::project_asset(pkg, path, {}, codecs, out, error, nullptr, context, decode) && context)
        context->diagnostics.push_back(std::move(error));
    return out;
}
}
