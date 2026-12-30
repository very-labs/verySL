#include "asset_view.hpp"
#include "field_codec.hpp"
#include "material_input.hpp"
#include "vsl/ext/ue_asset/blueprint_graph.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/domain_views.hpp"
#include "vsl/ext/ue_asset/graph_pin_codec.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl_string.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {
namespace {
using Entries = std::span<const u32>;

Entries children(const Model& m, u32 id) {
    return id ? m.container_entries(m.body_container_of(id)) : Entries(m.root_entries);
}

i32 number(const Model& m, u32 entry) {
    const auto id = m.value_of_entry(entry);
    if (!id || m.values[id].kind != ValueKind::Int) return 0;
    const auto n = std::bit_cast<i64>(m.values[id].payload);
    return std::in_range<i32>(n) ? static_cast<i32>(n) : 0;
}

std::string statement(const Model& m, u32 entry) {
    Model copy;
    copy.root_entries.push_back(copy.clone_entry_from(m, entry));
    return text::print_model(copy) + '\n';
}

void native_names(const Writer& writer, const CodecWireSpec& spec, Model& m, u32 id) {
    if (!id) return;
    if (spec.kind == "NameProperty") {
        auto name = std::string(string_at(m, id, "name"));
        if (auto n = number(m, member(m, id, "num"))) name += '_' + std::to_string(n - 1);
        const auto value = m.value_of_entry(id);
        m.values[value] = {.payload = m.intern_string(name), .kind = ValueKind::String};
    } else if (spec.kind == "PackageIndex") {
        auto parsed = text::parse_text("Target = " + writer.ref(number(m, id)));
        const auto& ref = parsed.model;
        if (parsed.diags.has_errors() || ref.root_entries.size() != 1) throw std::runtime_error("invalid native object path");
        const auto value = m.clone_value_from(ref, ref.value_of_entry(ref.root_entries.front()));
        m.tails[m.initializer_of(m.entries[id])].a = value;
    } else if (spec.kind == "Record") {
        for (std::size_t i = 0; i < spec.children.size(); ++i)
            native_names(writer, spec.children[i], m, member(m, id, spec.member_names[i]));
    } else if (spec.kind == "ArrayProperty" || spec.kind == "MapProperty") {
        const auto ids = children(m, id);
        for (auto item : std::vector<u32>(ids.begin(), ids.end())) {
            if (spec.kind == "ArrayProperty") native_names(writer, spec.children.front(), m, item);
            else {
                native_names(writer, spec.children.front(), m, member(m, item, "key"));
                native_names(writer, spec.children.back(), m, member(m, item, "val"));
            }
        }
    }
}

const TaggedProperty* find(const TaggedPropertyBlock& b, std::string_view key) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : b.props) {
        if (p.name != key) continue;
        if (result || p.array_index || (p.flags & 0x20u) || p.opaque_value) return nullptr;
        result = &p;
    }
    return result;
}

bool empty_atlas(const PackageData& pkg, const TaggedProperty& p) {
    TaggedPropertyBlock atlas;
    std::string error;
    if (!decode_struct_fields(pkg, p.raw_value, atlas, error) || atlas.bytes_consumed != p.raw_value.size()) return false;
    for (const auto& field : atlas.props) {
        if (field.name == "bIsUsedAsAtlasPosition" && field.vsl_value == "false") continue;
        if ((field.name == "Curve" || field.name == "Atlas") && field.vsl_value == "\"\"") continue;
        return false;
    }
    return true;
}

std::string fname(const PackageData& pkg, const TaggedProperty* p) {
    if (!p || p->type_display != "NameProperty" || p->raw_value.size() != 8) return {};
    std::array<u32, 2> n{};
    std::memcpy(n.data(), p->raw_value.data(), 8);
    if (n[0] >= pkg.names.size()) return {};
    return pkg.names[n[0]] + (n[1] ? "_" + std::to_string(n[1] - 1) : "");
}

std::string property_type(const Writer& writer, const Model& m, u32 entry) {
    const auto type = string_at(m, entry, "Type");
    static constexpr std::pair<std::string_view, std::string_view> scalars[] = {
        {"IntProperty", "int32"}, {"Int8Property", "int8"}, {"Int16Property", "int16"}, {"Int64Property", "int64"},
        {"UInt16Property", "uint16"}, {"UInt32Property", "uint32"}, {"UInt64Property", "uint64"}, {"BoolProperty", "bool"},
        {"ByteProperty", "uint8"}, {"FloatProperty", "float"}, {"DoubleProperty", "double"},
        {"StrProperty", "string"}, {"TextProperty", "text"}, {"NameProperty", "name"}
    };
    auto part = [&](const char* key) {
        const auto sub = member(m, entry, key);
        return sub ? property_type(writer, m, sub) : std::string("ref");
    };
    if (type == "ArrayProperty") return "[" + part("Inner") + "]";
    if (type == "SetProperty") return "Set<" + part("Inner") + ">";
    if (type == "MapProperty") return "Map<" + part("Key") + ", " + part("Value") + ">";
    for (auto name : {"MetaClass", "Struct", "Enum", "PropertyClass", "InterfaceClass", "SignatureFunction"}) {
        if (const auto id = number(m, member(m, entry, name))) {
            auto target = writer.ref(id);
            if (type == "ClassProperty") return "Class<" + target + ">";
            if (type == "SoftObjectProperty") return "SoftObject<" + target + ">";
            if (type == "SoftClassProperty") return "SoftClass<" + target + ">";
            if (type == "WeakObjectProperty") return "WeakObject<" + target + ">";
            if (type == "LazyObjectProperty") return "LazyObject<" + target + ">";
            return target;
        }
    }
    for (auto [kind, scalar] : scalars) if (type == kind) return std::string(scalar);
    return type.empty() ? "ref" : identifier(type);
}

std::string terminal_type(const Writer& writer, const GraphPinTerminal& t) {
    std::string type;
    if (t.subcategory_object) {
        type = writer.ref(t.subcategory_object);
        if (t.category == "class") type = "Class<" + type + ">";
        else if (t.category == "softclass") type = "SoftClass<" + type + ">";
        else if (t.category == "softobject") type = "SoftObject<" + type + ">";
        else if (t.is_weak_pointer) type = "WeakObject<" + type + ">";
    } else if (t.category == "int") type = "int32";
    else if (t.category == "real" && !t.subcategory.empty() && t.subcategory != "None") type = identifier(t.subcategory);
    else type = identifier(t.category.empty() ? "wildcard" : t.category);
    return type;
}

std::string pin_type(const Writer& writer, const GraphPinType& t) {
    auto type = terminal_type(writer, t);
    if (t.container == 1) return "[" + type + "]";
    if (t.container == 2) return "Set<" + type + ">";
    if (t.container == 3) return "Map<" + type + ", " + terminal_type(writer, t.value_type) + ">";
    return type;
}

std::string pin_value(const GraphPin& p) {
    if (!p.default_text.empty()) return escape_vsl_str(p.default_text);
    const auto& s = p.default_value;
    const auto& type = p.type.category;
    if (type == "bool" && (s == "true" || s == "false")) return s;
    if (type == "int" || type == "int64" || type == "byte") {
        i64 value;
        const auto end = s.data() + s.size();
        auto [ptr, ec] = std::from_chars(s.data(), end, value);
        if (ec == std::errc{} && ptr == end) return std::to_string(value);
    } else if (type == "real" || type == "float" || type == "double") {
        double value;
        const auto end = s.data() + s.size();
        auto [ptr, ec] = std::from_chars(s.data(), end, value);
        if (ec == std::errc{} && ptr == end && std::isfinite(value)) {
            char buf[64];
            auto result = std::to_chars(buf, buf + sizeof(buf), value, std::chars_format::general);
            if (result.ec == std::errc{}) {
                std::string literal(buf, result.ptr);
                if (literal.find_first_of(".eE") == literal.npos) literal += ".0";
                return literal;
            }
        }
    }
    return escape_vsl_str(s);
}
}

u32 member(const Model& m, u32 parent, std::string_view name) {
    for (auto id : children(m, parent)) if (m.format_ref(m.entries[id].head) == name) return id;
    return 0;
}

std::string_view string_at(const Model& m, u32 parent, std::string_view name) {
    const auto id = m.value_of_entry(member(m, parent, name));
    if (!id || m.values[id].kind != ValueKind::String) return {};
    return m.str(static_cast<u32>(m.values[id].payload));
}

void Writer::graphs(bool blueprint) {
    std::vector<std::string> errors;
    std::vector<BlueprintGraph> pages;
    if (blueprint) pages = extract_blueprint_graphs(pkg, errors, true);
    std::set<i32> seen;
    for (const auto& page : pages) seen.insert(page.export_index);
    for (std::size_t i = 0; i < objects.size(); ++i) {
        const auto& type = objects[i].type;
        const auto page = static_cast<i32>(i + 1);
        if (seen.contains(page) || (pkg.exports[i].object_flags & 0x10u)) continue;
        if (type == "/Script/Engine.EdGraph" || type == "/Script/NiagaraEditor.NiagaraGraph" ||
            type == "/Script/AnimGraph.AnimationGraph" || type == "/Script/AnimGraph.AnimationStateGraph" ||
            type == "/Script/AnimGraph.AnimationStateMachineGraph" || type == "/Script/AnimGraph.AnimationTransitionGraph" ||
            (pkg.reflection && pkg.reflection->is_a(type, "/Script/Engine.EdGraph")))
            pages.push_back(read_editor_graph(pkg, page, errors));
    }
    const auto valid = [&](i32 id) { return id > 0 && std::size_t(id) <= objects.size(); };
    for (const auto& page : pages) {
        if (!valid(page.export_index)) {
            errors.push_back("invalid graph export " + std::to_string(page.export_index));
            continue;
        }
        const auto& path = objects[page.export_index - 1].path;
        std::vector<std::vector<std::string>> endpoints;
        for (const auto& node : page.nodes) {
            auto& paths = endpoints.emplace_back(node.pins.size());
            if (!valid(node.export_index)) {
                errors.push_back(path + ": invalid node export " + std::to_string(node.export_index));
                continue;
            }
            if (!node.pins_loaded) {
                errors.push_back(objects[node.export_index - 1].path + ": pins unavailable; connections incomplete");
                continue;
            }
            scope = node.export_index;
            auto& body = graph[node.export_index - 1];
            std::set<std::string> names;
            for (const auto& p : node.properties) names.insert(identifier(p.name));
            for (auto child : objects[node.export_index - 1].children) names.insert(objects[child].name);
            for (auto direction : {0, 1}) {
                std::string group = direction ? "Outputs" : "Inputs";
                if (names.contains(group)) group = direction ? "OutputPins" : "InputPins";
                while (names.contains(group)) group += '_';
                std::set<std::string> used;
                std::string ports;
                for (std::size_t i = 0; i < node.pins.size(); ++i) {
                    const auto& p = node.pins[i];
                    if (p.is_null || p.direction != direction) continue;
                    auto key = identifier(p.name.empty() ? "#" + std::to_string(i) : p.name);
                    for (std::size_t n = 1; !used.insert(key).second; ++n) key = identifier(p.name + ':' + std::to_string(n));
                    paths[i] = objects[node.export_index - 1].name + '.' + group + '.' + key;
                    ports += key + " : " + pin_type(*this, p.type);
                    if (p.default_object) ports += " = " + ref(p.default_object);
                    else if (!p.default_text.empty() || !p.default_value.empty())
                        ports += " = " + pin_value(p);
                    ports += '\n';
                }
                if (!ports.empty()) body += group + " {\n" + ports + "}\n";
            }
        }
        std::map<std::string, std::vector<std::string>> links;
        const auto endpoint = [&](std::size_t node, std::size_t pin) -> std::string_view {
            if (node >= endpoints.size() || pin >= endpoints[node].size()) return {};
            return endpoints[node][pin];
        };
        for (const auto& link : page.links) {
            const auto from = endpoint(link.from_node, link.from_pin);
            const auto to = endpoint(link.to_node, link.to_pin);
            if (from.empty() || to.empty()) errors.push_back(path + ": invalid connection endpoint");
            else links[std::string(from)].emplace_back(to);
        }
        for (const auto& [from, targets] : links) {
            auto& body = graph[page.export_index - 1];
            body += from + " -> ";
            if (targets.size() == 1) body += targets.front();
            else {
                body += '[';
                for (const auto& target : targets) body += target + ',';
                body += ']';
            }
            body += '\n';
        }
    }
    if (context) for (auto& error : errors) context->diagnostics.push_back(std::move(error));
}

bool Writer::variables(std::size_t index, const TaggedProperty& p, std::size_t field) {
    std::vector<TaggedPropertyBlock> items;
    if (p.opaque_value || !decode_struct_array(pkg, p, items) || items.empty()) return false;
    std::vector<std::pair<std::string, std::string>> vars;
    std::set<std::string> seen;
    for (const auto& item : items) {
        const auto name = fname(pkg, find(item, "VarName"));
        const auto* var = find(item, "VarType");
        GraphPinType type;
        std::string error;
        std::size_t used = 0;
        if (name.empty() || !seen.insert(name).second || !var || var->type_nodes.size() < 2 ||
            var->type_nodes[1].name != "EdGraphPinType" || !decode_graph_pin_type(pkg, var->raw_value, type, used, error) ||
            used != var->raw_value.size() || type.member_parent || type.is_const || type.is_reference ||
            type.single_precision || type.is_uobject_wrapper || type.value_type.is_const || type.value_type.is_uobject_wrapper ||
            (!type.member_name.empty() && type.member_name != "None")) return false;
        vars.emplace_back(identifier(name), pin_type(*this, type));
    }
    text += "NewVariables {\n";
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& [name, type] = vars[i];
        text += name + " : " + type + " {\n";
        std::set<std::string> names;
        for (std::size_t j = 0; j < items[i].props.size(); ++j) {
            const auto& prop = items[i].props[j];
            const auto& key = prop.name;
            if (key == "VarName" || key == "VarType" || key == "VarGuid" ||
                (key == "RepNotifyFunc" && prop.vsl_value == "\"None\"") ||
                (key == "ReplicationCondition" && prop.vsl_value == "\"COND_None\"") ||
                (key == "DefaultValue" && prop.vsl_value == "\"\"") ||
                (key == "MetaDataArray" && prop.vsl_value == "[]")) continue;
            property(prop, field_name(prop, names), index, "NewVariables." + name + '.', {"Properties", field, i, j});
        }
        text += "}\n";
    }
    text += "}\n";
    return true;
}

bool Writer::connection(std::size_t index, const TaggedProperty& p, const std::string& key) {
    if (p.raw_value.size() < 36 || p.raw_value.size() > 56) return false;
    const auto& obj = objects[index];
    const auto root = obj.kind == AssetKind::Material || obj.kind == AssetKind::MaterialFunction ?
                      static_cast<i32>(index + 1) : pkg.exports[index].outer_index;
    if (root <= 0 || (objects[root - 1].kind != AssetKind::Material && objects[root - 1].kind != AssetKind::MaterialFunction)) return false;
    MaterialLink link;
    if (!field_detail::material_link(pkg, p, link) || pkg.exports[link.source - 1].outer_index != root ||
        !objects[link.source - 1].type.starts_with("/Script/Engine.MaterialExpression")) return false;
    auto source = ref(link.source);
    if (link.mask[0]) {
        constexpr std::string_view channels[] = {"RGB", "R", "G", "B", "A", "RGBA"};
        if (link.output >= 6) return false;
        std::string mask;
        for (std::size_t i = 1; i < link.mask.size(); ++i) if (link.mask[i]) mask += "RGBA"[i - 1];
        if (mask != channels[link.output]) return false;
        source += '.' + mask;
    } else if (link.output || link.mask != std::array<i32, 5>{}) return false;
    text += key + " <- " + source + '\n';
    return true;
}

void Writer::parameters(std::size_t index, const TaggedPropertyBlock& block, std::set<std::size_t>& hidden) {
    const bool collection = objects[index].kind == AssetKind::MaterialParameterCollection;
    std::set<std::string> used{"class", "metaclass", "base", "Template", "Outer", "SuperStruct"};
    for (auto child : objects[index].children) used.insert(objects[child].name);
    for (const auto& p : block.props) used.insert(identifier(p.name));
    struct Parameter { std::string name, value; };
    for (std::size_t i = 0; i < block.props.size(); ++i) {
        const auto& p = block.props[i];
        const bool scalar = p.name == (collection ? "ScalarParameters" : "ScalarParameterValues");
        const bool vector = p.name == (collection ? "VectorParameters" : "VectorParameterValues");
        if (!scalar && !vector && (collection || p.name != "TextureParameterValues")) continue;
        std::vector<TaggedPropertyBlock> items;
        if (p.opaque_value || p.array_index || !decode_struct_array(pkg, p, items) || items.empty()) continue;
        const std::string field = collection ? "DefaultValue" : "ParameterValue";
        std::vector<Parameter> projected;
        for (const auto& row : items) {
            if (!std::ranges::all_of(row.props, [&](const TaggedProperty& prop) {
                if (prop.array_index || prop.opaque_value || (prop.flags & 0x20u)) return false;
                if (prop.name == field || prop.name == (collection ? "ParameterName" : "ParameterInfo")) return true;
                if (prop.name == (collection ? "Id" : "ExpressionGUID"))
                    return prop.type_nodes.size() >= 2 && prop.type_nodes[1].name == "Guid" && prop.raw_value.size() == 16;
                return !collection && scalar && prop.name == "AtlasData" && empty_atlas(pkg, prop);
            })) break;
            std::string name, value;
            if (collection) name = fname(pkg, find(row, "ParameterName"));
            else {
                auto* info = find(row, "ParameterInfo");
                TaggedPropertyBlock spec;
                std::string error;
                if (!info || !decode_struct_fields(pkg, info->raw_value, spec, error) ||
                    spec.bytes_consumed != info->raw_value.size() || spec.props.size() != 3) break;
                const auto* association = find(spec, "Association");
                const auto* element = find(spec, "Index");
                if (!association || association->vsl_value != "\"GlobalParameter\"" || !element || element->vsl_value != "-1") break;
                name = fname(pkg, find(spec, "Name"));
            }
            const auto* v = find(row, field);
            if (!v || name.empty() || !used.insert(identifier(name)).second ||
                (scalar ? v->type_display != "FloatProperty" : vector ? v->type_nodes.size() < 2 || v->type_nodes[1].name != "LinearColor" : !v->is_object_reference()) ||
                !field_detail::project_references(pkg, *v, [&](i32 id) { return ref(id); }, value)) break;
            projected.push_back({identifier(name), std::move(value)});
        }
        if (projected.size() != items.size()) continue;
        hidden.insert(i);
        const auto type = scalar ? "float" : vector ? "/Script/CoreUObject.LinearColor" : "/Script/Engine.Texture";
        for (std::size_t n = 0; n < projected.size(); ++n) {
            const auto& param = projected[n];
            text += param.name + " : " + type + " = " + param.value + '\n';
            if (scalar || vector) bind(index, param.name, {"Properties", i, n, field});
        }
    }
}

bool Writer::rows(std::size_t index) {
    DataTablePage page;
    std::string error;
    if (!read_data_table_page(pkg, pkg.exports[index], 0, 65536, page, error) || page.total_rows != page.rows.size()) return false;
    const auto type = ref(page.row_struct_index);
    text += "Rows {\n";
    for (std::size_t i = 0; i < page.rows.size(); ++i) {
        const auto& row = page.rows[i];
        const auto name = identifier(row.name);
        text += name + " : " + type + " {\n";
        std::set<std::string> keys;
        for (std::size_t j = 0; j < row.cells.props.size(); ++j) {
            const auto& cell = row.cells.props[j];
            property(cell, field_name(cell, keys), index, "Rows." + name + '.', {"NativeFields", "RowData", "Rows", i, "Cells", j});
        }
        text += "}\n";
    }
    text += "}\n";
    return true;
}

bool Writer::strings(std::size_t index, const Model& m) {
    auto root = m.root_entries.front();
    const bool notes = member(m, root, "EntriesWithNotes") != 0;
    const std::string field = notes ? "EntriesWithNotes" : "Entries";
    const auto entries = member(m, root, field);
    auto is_string = [&](u32 id) {
        const auto value = m.value_of_entry(id);
        return value && m.values[value].kind == ValueKind::String;
    };
    if (!entries || !is_string(member(m, root, "TableNamespace")) || !m.body_container_of(entries) ||
        m.containers[m.body_container_of(entries)].kind != ContainerKind::Bracket ||
        children(m, root).size() != (member(m, root, "Metadata") ? 3u : 2u)) return false;
    const auto items = children(m, entries);
    for (auto item : items) {
        const auto key = string_at(m, item, "key");
        const auto val = member(m, item, "val");
        if (key.empty() || key.find_first_of("\r\n\0", 0, 3) != key.npos || !val || children(m, item).size() != 2) return false;
        if (notes ? children(m, val).size() != 2 || !is_string(member(m, val, "Source")) ||
                    !is_string(member(m, val, "DevNotes")) : !is_string(val)) return false;
    }
    text += "TableNamespace = " + escape_vsl_str(string_at(m, root, "TableNamespace")) + "\nEntries {\n";
    bind(index, "TableNamespace", {"NativeFields", "TableNamespace"});
    for (std::size_t n = 0; n < items.size(); ++n) {
        const auto name = identifier(string_at(m, items[n], "key"));
        const auto val = member(m, items[n], "val");
        if (notes) {
            text += name + " {\n";
            for (const auto* key : {"Source", "DevNotes"}) {
                text += std::string(key) + " = " + escape_vsl_str(string_at(m, val, key)) + '\n';
                bind(index, "Entries." + name + '.' + key, {"NativeFields", field, n, "val", key});
            }
            text += "}\n";
        } else {
            text += name + " = " + escape_vsl_str(string_at(m, items[n], "val")) + '\n';
            bind(index, "Entries." + name, {"NativeFields", field, n, "val"});
        }
    }
    text += "}\n";
    return true;
}

void Writer::declaration(std::size_t index, const Model& m, std::set<std::string>& names) {
    const auto decl = member(m, m.root_entries.front(), "Declaration");
    if (!decl) return;
    const bool function = objects[index].type == "/Script/CoreUObject.Function";
    if (function) {
        const auto parent = number(m, member(m, decl, "SuperStruct"));
        const auto exported = pkg.exports[index].super_index;
        if (parent && !exported && names.insert("SuperStruct").second) {
            text += "SuperStruct = " + ref(parent) + '\n';
        } else if (parent && parent != exported && context) {
            context->diagnostics.push_back(objects[index].path + ": conflicting SuperStruct (export " +
                std::to_string(exported) + ", declaration " + std::to_string(parent) + ")");
        }
    }
    if (const auto generated = number(m, member(m, decl, "ClassGeneratedBy"))) text += "ClassGeneratedBy = " + ref(generated) + "\n";
    if (auto interfaces = member(m, decl, "Interfaces"); interfaces && !children(m, interfaces).empty()) {
        text += "Interfaces = [";
        for (auto id : children(m, interfaces)) text += ref(number(m, member(m, id, "Class"))) + ',';
        text += "]\n";
    }
    const auto fields = member(m, decl, "Fields");
    if (!fields) return;
    for (auto field : children(m, fields)) {
        auto name = string_at(m, field, "Name");
        if (name.empty() || !names.insert(identifier(name)).second) continue;
        auto type = property_type(*this, m, field);
        if (name == "UberGraphFrame" && type == "/Script/Engine.PointerToUberGraphFrame") continue;
        const auto dim = number(m, member(m, field, "ArrayDim"));
        if (dim > 1) type = '[' + type + "][" + std::to_string(dim) + ']';
        text += identifier(name) + " : " + type;
        if (function) {
            const auto id = m.value_of_entry(member(m, field, "Role"));
            if (id && m.values[id].kind == ValueKind::Ref) {
                const auto role = m.format_ref(static_cast<u32>(m.values[id].payload));
                if (role == ".Parameter" || role == ".OutParameter" || role == ".Return" || role == ".Local")
                    text += " { Role = " + role + " }";
            }
        }
        text += '\n';
    }
}

void Writer::native(std::size_t index, const TailReadResult& result, const Model& m, std::set<std::string>& names) {
    if (result.asset_fields_vsl.empty() || m.root_entries.size() != 1) return;
    const auto& obj = objects[index];
    const auto root = m.root_entries.front();
    if (obj.kind == AssetKind::DataTable && member(m, root, "RowData") && rows(index)) return;
    const bool table = obj.kind == AssetKind::StringTable && result.schema == "StringTableTail" && strings(index, m);
    if (table && !member(m, root, "Metadata")) return;
    if ((obj.declaration || obj.type == "/Script/CoreUObject.Function") && member(m, root, "Declaration")) {
        declaration(index, m, names);
        return;
    }
    if (obj.kind == AssetKind::World && result.schema == "WorldTail") {
        if (auto id = member(m, root, "PersistentLevel")) {
            const auto level = ref(number(m, id));
            if (level != obj.path + ".PersistentLevel") text += "PersistentLevel = " + level + '\n';
        }
        for (const auto* name : {"ExtraReferencedObjects", "StreamingLevels"}) {
            if (const auto id = member(m, root, name)) {
                text += std::string(name) + " = [";
                for (auto item : children(m, id)) text += ref(number(m, item)) + ',';
                text += "]\n";
            }
        }
        return;
    }
    if (obj.kind == AssetKind::UserEnum && result.schema == "UserDefinedEnumTail") {
        if (auto names = member(m, root, "Names")) {
            for (auto item : children(m, names)) {
                auto key = member(m, item, "key");
                auto name = std::string(string_at(m, key, "name"));
                if (auto n = number(m, member(m, key, "num"))) name += '_' + std::to_string(n - 1);
                const auto val = m.value_of_entry(member(m, item, "val"));
                if (val && !name.empty()) text += identifier(name) + " = " + std::to_string(std::bit_cast<i64>(m.values[val].payload)) + '\n';
            }
            return;
        }
    }
    const auto* schema = codecs->find_for_class(result.target);
    if (!schema) return;
    auto visible = text::parse_text(result.asset_fields_vsl);
    if (visible.diags.has_errors()) return;
    for (auto id : visible.model.root_entries) {
        const auto key = visible.model.format_ref(visible.model.entries[id].head);
        if (table && (key != "Metadata" || children(visible.model, id).empty())) continue;
        if (key == "PureState" && result.schema == "CastTail" && names.contains(key)) continue;
        auto field = std::ranges::find(schema->fields, key, &CodecFieldSpec::name);
        if (field == schema->fields.end()) continue;
        const auto& op = field->custom_op;
        if (op == "ue.material_resources" || op == "ue.material_editor_cache" || op == "ue.graph.suffix" ||
            op == "ue.graph.pins" || op == "ue.graph.userPins") continue;
        if (op == "ue.material_instance_resources" && !member(visible.model, id, "bOverrideBaseProperties")) continue;
        native_names(*this, field->wire, visible.model, id);
        text += statement(visible.model, id);
        const bool linked_area = op == "ue.nav_collision" && result.target == "/Script/NavigationSystem.NavCollision" &&
                                 key == "NavigationData" && names.contains("AreaClass");
        if (linked_area || (field->plan_writable && field->wire.kind != "PackageIndex" && field->wire.kind != "NameProperty"))
            bind(index, key, {"NativeFields", key});
    }
}
}

namespace vsl::ext::ue_asset {

bool export_ue_enum_snapshot(const PackageData& pkg, std::string_view path, const CodecRegistry& codecs,
                             Model& out, std::string& error) {
    using namespace detail::asset;
    const auto& stored = pkg.summary.folder_name;
    if (path.empty()) path = stored;
    if (!path.starts_with('/') || path.starts_with("/Script/") || path.ends_with('/') || path.find('.') != path.npos ||
        path.find_first_of(":\\") != path.npos || path.find("//") != path.npos || (stored.starts_with('/') && stored != path)) {
        error = "expected the exact mounted user enum package path"; return false;
    }
    const auto name = path.substr(path.rfind('/') + 1);
    const ExportEntry* object = nullptr;
    for (const auto& e : pkg.exports) {
        if (e.outer_index || e.object_name != name || e.class_index >= 0 || size_t(-i64(e.class_index)) > pkg.imports.size()) continue;
        const auto& cls = pkg.imports[-(e.class_index + 1)];
        if (cls.class_package != "/Script/CoreUObject" || cls.class_name != "Class" || cls.object_name != "UserDefinedEnum" ||
            cls.outer_index >= 0 || size_t(-i64(cls.outer_index)) > pkg.imports.size()) continue;
        const auto& module = pkg.imports[-(cls.outer_index + 1)];
        if (module.class_name != "Package" || module.outer_index || module.object_name != "/Script/Engine" ||
            module.class_package != "/Script/CoreUObject") continue;
        if (object) { error = "ambiguous user enum export"; return false; }
        object = &e;
    }
    if (!object) { error = "missing UserDefinedEnum export for " + std::string(path); return false; }
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, *object, object->raw_tail, block, tail, error)) return false;
    Model m;
    const auto result = codecs.read_export_tail(pkg, *object, tail, &m);
    if (result.status != TailReadResult::Status::Decoded || result.schema != "UserDefinedEnumTail" || m.root_entries.size() != 1) {
        error = "cannot decode user enum declarations: " + result.error; return false;
    }
    const auto names = member(m, m.root_entries.front(), "Names");
    if (!names || children(m, names).empty()) { error = "missing user enum names"; return false; }
    const auto prefix = object->object_name + "::";
    std::string text = "package /ue/reflection\nSnapshot : /ue/bootstrap/reflection/UEReflection { Version = 3, Types = [{ Path = " +
                       field_detail::quote(std::string(path) + '.' + object->object_name) + ", Kind = \"Enum\", Values = [";
    std::set<std::string> seen;
    for (auto item : children(m, names)) {
        const auto key = member(m, item, "key");
        const auto id = m.value_of_entry(member(m, item, "val"));
        auto symbol = std::string(string_at(m, key, "name"));
        const auto suffix = number(m, member(m, key, "num"));
        if (suffix > 0) symbol += '_' + std::to_string(suffix - 1);
        if (suffix < 0 || !symbol.starts_with(prefix) || symbol.size() <= prefix.size() || !seen.insert(symbol).second ||
            !id || m.values[id].kind != ValueKind::Int) { error = "invalid user enum entry"; return false; }
        const auto value = std::bit_cast<i64>(m.values[id].payload);
        text += "\n{ Name = " + field_detail::quote(symbol) + ", Value = \"" + std::to_string(value) + "\"";
        if (symbol.ends_with("_MAX") || symbol.ends_with("::MAX")) text += ", Hidden = true";
        text += " }";
    }
    auto snapshot = text::parse_text(text + "\n] }] }\n");
    if (snapshot.diags.has_errors()) { error = "invalid user enum snapshot"; return false; }
    out = std::move(snapshot.model);
    return true;
}

}
