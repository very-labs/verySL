#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "reflection_flags.hpp"
#include "vsl/ext/ue_asset/bootstrap_files.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
using View = std::string_view;
using Error = std::runtime_error;

struct Row {
    const Model& model;
    std::vector<std::pair<std::string, u32>> fields;

    Row(const Model& m, u32 entry) : model(m) {
        auto id = m.body_container_of(entry);
        if (!id || m.containers[id].kind != ContainerKind::Brace) throw Error("expected bootstrap record");
        for (auto child : m.container_entries(id)) {
            auto name = m.format_ref(m.entries[child].head);
            if (name.empty() || get(name)) throw Error("invalid or duplicate field " + name);
            fields.emplace_back(std::move(name), child);
        }
    }
    u32 get(View key) const {
        for (auto& [name, id] : fields) if (key == name) return id;
        return 0;
    }
    const ValueRec& scalar(View key, ValueKind kind) const {
        auto id = model.value_of_entry(get(key));
        if (!id || model.values[id].kind != kind) throw Error("invalid field " + std::string(key));
        return model.values[id];
    }
    std::string str(View key, bool required = false) const {
        if (!required && !get(key)) return {};
        auto value = model.str(static_cast<u32>(scalar(key, ValueKind::String).payload));
        if (required && value.empty()) throw Error("empty " + std::string(key));
        return std::string(value);
    }
    std::string flags() const {
        if (!get("Flags")) return {};
        auto value = str("Flags", true);
        if (!reflection_flags(value)) throw Error("invalid reflection Flags");
        return value;
    }
    bool flag(View key) const {
        if (!get(key)) return false;
        auto ref = model.format_ref(static_cast<u32>(scalar(key, ValueKind::Ref).payload));
        if (ref != "true" && ref != "false") throw Error("invalid boolean " + std::string(key));
        return ref == "true";
    }
    u32 number(View key, u32 fallback) const {
        if (!get(key)) return fallback;
        auto n = scalar(key, ValueKind::Int).payload;
        if (n > INT32_MAX) throw Error("invalid integer " + std::string(key));
        return static_cast<u32>(n);
    }
    std::span<const u32> list(View key, bool required = false) const {
        auto entry = get(key);
        if (!entry && !required) return {};
        auto id = model.body_container_of(entry);
        if (!id || model.containers[id].kind != ContainerKind::Bracket) throw Error("expected list " + std::string(key));
        return model.container_entries(id);
    }
    BootstrapMetadata metadata() const {
        BootstrapMetadata result;
        for (auto& [key, id] : fields) {
            if (key == "Name" || key == "Path" || key == "Kind" || key == "Target" || key == "Flags" ||
                key == "Direction" || key == "Default" || key == "Super") continue;
            auto value = model.value_of_entry(id);
            if (value && model.values[value].kind == ValueKind::String) result.emplace(key, str(key));
        }
        return result;
    }
};

BootstrapProperty property(const Row& row, unsigned depth = 0) {
    if (depth > 64) throw Error("too many nested property types");
    BootstrapProperty p;
    p.name = row.str("Name", true);
    p.kind = row.str("Kind", true);
    p.target = row.str("Target");
    p.flags = row.flags();
    p.direction = row.str("Direction");
    p.array_dim = row.number("ArrayDim", 1);
    if (!p.array_dim) throw Error("invalid ArrayDim on " + p.name);
    if (row.get("Default")) p.default_value = row.str("Default");
    auto nested = [&](View key) -> std::shared_ptr<const BootstrapProperty> {
        if (auto id = row.get(key)) return std::make_shared<BootstrapProperty>(property(Row(row.model, id), depth + 1));
        return {};
    };
    p.element = nested("Element");
    p.key = nested("Key");
    p.value = nested("Value");
    p.metadata = row.metadata();
    return p;
}

std::vector<BootstrapProperty> properties(const Row& row, View key) {
    std::vector<BootstrapProperty> out;
    std::unordered_set<std::string> names;
    for (auto id : row.list(key)) {
        auto& p = out.emplace_back(property(Row(row.model, id)));
        if (!names.insert(p.name).second) throw Error("duplicate property " + p.name);
    }
    return out;
}

BootstrapType type_record(const Row& row) {
    BootstrapType t;
    t.path = row.str("Path", true);
    t.kind = row.str("Kind", true);
    if (t.kind != "Class" && t.kind != "Struct" && t.kind != "Enum" && t.kind != "Delegate")
        throw Error("unsupported type kind " + t.kind);
    t.super = row.str("Super");
    t.flags = row.flags();
    t.fields = properties(row, "Fields");
    t.deprecated_fields = properties(row, "DeprecatedFields");
    for (const auto& field : t.deprecated_fields) {
        const auto bits = reflection_flags(field.flags).value_or(0);
        if (!(bits & 0x20000000) ||
            (bits & 0x0080000000000000ULL) || (t.kind != "Class" && t.kind != "Struct") ||
            std::ranges::any_of(t.fields, [&](const auto& p) { return p.name == field.name; }))
            throw Error("invalid deprecated property " + t.path + "." + field.name);
    }
    t.parameters = properties(row, "Parameters");
    t.metadata = row.metadata();
    for (auto id : row.list("Interfaces")) {
        auto v = row.model.value_of_entry(id);
        if (!v || row.model.values[v].kind != ValueKind::String) throw Error("invalid interface on " + t.path);
        t.interfaces.emplace_back(row.model.str(static_cast<u32>(row.model.values[v].payload)));
    }
    std::unordered_set<std::string> names, guids;
    for (auto id : row.list("Functions")) {
        Row f(row.model, id);
        auto& fn = t.functions.emplace_back();
        fn.name = f.str("Name", true);
        if (!names.insert(fn.name).second) throw Error("duplicate function " + fn.name);
        fn.path = f.str("Path");
        if (fn.path.empty()) fn.path = t.path + ":" + fn.name;
        fn.flags = f.flags();
        fn.member_guid = f.str("MemberGuid");
        if (!fn.member_guid.empty() && (t.kind != "Class" || !t.path.ends_with("_C") || t.path.starts_with("/Script/") ||
            fn.path != t.path + ":" + fn.name || !fn.name.ends_with("__DelegateSignature") || fn.member_guid.size() != 32 ||
            fn.member_guid.find_first_not_of("0123456789ABCDEF") != std::string::npos ||
            fn.member_guid.find_first_not_of('0') == std::string::npos || !guids.insert(fn.member_guid).second))
            throw Error("invalid Blueprint signature identity on " + fn.path);
        fn.parameters = properties(f, "Parameters");
        fn.metadata = f.metadata();
    }
    for (auto id : row.list("Values")) {
        Row v(row.model, id);
        t.values.push_back({v.str("Name", true), v.str("Value", true), v.flag("Hidden")});
    }
    return t;
}

struct Defaults {
    std::string type;
    std::map<std::pair<std::string, u32>, BootstrapDefault> fields;
};
using Table = std::unordered_map<std::string, Defaults>;

void read_defaults(const Row& root, Table& table, bool object) {
    for (auto id : root.list(object ? "Defaults" : "StructDefaults")) {
        Row row(root.model, id);
        auto type = row.str(object ? "Class" : "Struct", true);
        auto path = object ? row.str("Object", true) : type;
        auto [it, added] = table.try_emplace(path);
        if (!added && it->second.type != type) throw Error("conflicting default type for " + path);
        auto& defaults = it->second;
        defaults.type = type;
        for (auto entry : row.list("Values", true)) {
            Row field(root.model, entry);
            auto name = field.str("Name", true);
            BootstrapDefault value{field.str("Value"), field.flag("Unstable"), field.flag("Config")};
            if (value.unstable == bool(field.get("Value"))) throw Error("expected Value or Unstable on " + path + "." + name);
            if (!defaults.fields.emplace(std::pair{name, field.number("Index", 0)}, std::move(value)).second)
                throw Error("duplicate default " + path + "." + name);
        }
    }
}

void merge_defaults(Table& into, Table& layer) {
    into.merge(layer);
    for (auto& [key, row] : layer) {
        auto& previous = into.at(key);
        if (previous.type == row.type) row.fields.merge(previous.fields);
        previous = std::move(row);
    }
}

std::string cdo_path(std::string path) {
    path.insert(path.rfind('.') + 1, "Default__");
    return path;
}

std::string guid_key(View value) {
    if (value.size() != 32) return {};
    std::string key(value);
    for (auto& c : key) {
        if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
        if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'F')) return {};
    }
    return key;
}

std::string read_guid(const Row& row) {
    auto guid = guid_key(row.str("Guid", true));
    if (guid.empty()) throw Error("invalid Guid");
    return guid;
}

BootstrapMaterialAttribute attribute(const Row& row) {
    BootstrapMaterialAttribute a;
    a.guid = read_guid(row);
    a.name = row.str("Name", true);
    a.property = row.str("Property", true);
    a.display_name = row.str("DisplayName");
    a.value_type = row.scalar("ValueType", ValueKind::Int).payload;
    if (a.value_type > INT64_MAX) throw Error("invalid ValueType");
    a.frequency = row.number("Frequency", 0);
    auto values = row.list("Default", true);
    if (values.size() != a.default_value.size()) throw Error("expected four material default components");
    for (size_t i = 0; i < values.size(); ++i) {
        const auto& v = row.model.values[row.model.value_of_entry(values[i])];
        if (v.kind == ValueKind::Float) a.default_value[i] = std::bit_cast<double>(v.payload);
        else if (v.kind == ValueKind::Int) a.default_value[i] = static_cast<double>(std::bit_cast<i64>(v.payload));
        else throw Error("invalid material default component");
    }
    return a;
}

BootstrapK2Pin k2_pin(const Row& row) {
    BootstrapK2Pin pin;
    pin.name = row.str("Name");
    pin.direction = row.str("Direction", true);
    if (pin.direction != "In" && pin.direction != "Out") throw Error("invalid K2 pin direction");
    pin.category = row.str("Category", true);
    pin.subcategory = row.str("Subcategory");
    pin.type_object = row.str("TypeObject");
    pin.default_value = row.str("Default");
    auto container = row.number("Container", 0);
    if (container > 3) throw Error("invalid K2 pin container");
    pin.container = static_cast<u8>(container);
    pin.hidden = row.flag("Hidden");
    pin.is_reference = row.flag("Reference");
    pin.is_const = row.flag("Const");
    return pin;
}

template<class Map, class Key>
const typename Map::mapped_type* find_row(const Map& map, const Key& key) {
    auto it = map.find(key);
    return it == map.end() ? nullptr : &it->second;
}

template<class Map>
auto rows(const Map& map) {
    std::vector<const typename Map::mapped_type*> result;
    result.reserve(map.size());
    for (const auto& [key, row] : map) result.push_back(&row);
    return result;
}

template<class Map>
void overlay_rows(Map& into, Map& layer) {
    for (auto& [key, value] : layer) into.insert_or_assign(key, std::move(value));
}
} // namespace

struct BootstrapRegistry::Index {
    std::unordered_map<std::string, BootstrapType> types;
    std::unordered_map<std::string, std::string> names;
    Table objects, structs;
    std::map<std::string, std::unordered_map<std::string, std::string>, std::less<>> redirects;
    std::unordered_map<std::string, BootstrapMaterialPins> materials;
    std::unordered_map<std::string, BootstrapMaterialAttribute> attributes;
    std::unordered_map<std::string, std::string> slots;
    std::unordered_map<std::string, BootstrapCustomVersion> versions;
    std::map<std::string, BootstrapModule> modules;
    std::string platform;
    std::map<std::string, BootstrapK2Node> nodes;
    using Triple = std::tuple<std::string, std::string, std::string>;
    std::map<Triple, BootstrapK2Action> actions;
    std::map<Triple, BootstrapExtension> extensions;
    std::string engine;

    void read_domains(const Row& root) {
        const auto& m = root.model;
        for (auto id : root.list("BuildModules")) {
            Row row(m, id);
            BootstrapModule info{row.str("Module", true), row.str("Platform", true), row.str("Plugin"),
                                 row.str("PluginVersion"), row.str("Fingerprint", true), row.flag("BinaryAvailable")};
            if (!platform.empty() && platform != info.platform) throw Error("conflicting bootstrap platform " + info.platform);
            platform = info.platform;
            if (!modules.try_emplace(info.module, std::move(info)).second) throw Error("duplicate module " + info.module);
        }
        for (auto id : root.list("MaterialPins")) {
            Row row(m, id);
            auto [it, ok] = materials.try_emplace(row.str("Class", true));
            if (!ok) throw Error("duplicate MaterialPins " + it->first);
            for (auto entry : row.list("Inputs", true)) {
                Row input(m, entry);
                it->second.inputs.push_back({input.str("Name"), input.str("Field")});
            }
            for (auto entry : row.list("Outputs", true)) {
                Row output(m, entry);
                auto mask = output.number("Mask", 0);
                if (mask > 15) throw Error("invalid material output mask");
                it->second.outputs.push_back({output.str("Name"), mask});
            }
        }
        for (auto id : root.list("MaterialAttributes")) {
            auto a = attribute(Row(m, id));
            if (!attributes.try_emplace(a.guid, std::move(a)).second) throw Error("duplicate MaterialAttributes " + a.guid);
        }
        for (auto id : root.list("PanelSlots")) {
            Row row(m, id);
            if (!slots.emplace(row.str("Panel", true), row.str("Slot", true)).second) throw Error("duplicate panel slot");
        }
        for (auto id : root.list("CustomVersions")) {
            Row row(m, id);
            auto version = std::bit_cast<i64>(row.scalar("Version", ValueKind::Int).payload);
            if (version < INT32_MIN || version > INT32_MAX) throw Error("invalid custom version");
            BootstrapCustomVersion v{read_guid(row), row.str("Module"), row.str("Name"), static_cast<std::int32_t>(version)};
            if (!versions.try_emplace(v.guid, std::move(v)).second) throw Error("duplicate custom version " + v.guid);
        }
        for (auto id : root.list("Extensions")) {
            Row row(m, id);
            BootstrapExtension e{row.str("Module", true), row.str("Domain", true), row.str("Key", true), row.number("Version", 0), {}};
            if (!e.version) throw Error("invalid extension Version");
            for (auto value : row.list("Values", true)) {
                Row item(m, value);
                if (!item.get("Value") || !e.values.emplace(item.str("Name", true), item.str("Value")).second)
                    throw Error("invalid or duplicate extension field on " + e.key);
            }
            if (!extensions.try_emplace(Triple{e.module, e.domain, e.key}, std::move(e)).second)
                throw Error("duplicate extension " + e.key);
        }
        for (auto id : root.list("K2Nodes")) {
            Row row(m, id);
            BootstrapK2Node n{row.str("Class", true), row.str("Super"), row.str("Module"), row.str("Status", true),
                              row.str("Reason"), row.flag("Abstract")};
            if (!nodes.try_emplace(n.class_path, std::move(n)).second) throw Error("duplicate K2 node " + n.class_path);
        }
        for (auto id : root.list("K2Actions")) {
            Row row(m, id);
            BootstrapK2Action a;
            a.class_path = row.str("Class", true);
            a.action = row.str("Action", true);
            a.graph = row.str("Graph", true);
            a.module = row.str("Module");
            a.is_static = row.flag("Static");
            for (auto pin : row.list("Pins", true)) a.pins.push_back(k2_pin(Row(m, pin)));
            if (!actions.try_emplace(Triple{a.class_path, a.action, a.graph}, std::move(a)).second)
                throw Error("duplicate K2 action " + a.class_path);
        }
    }

    void read(const Model& m) {
        if (m.root_entries.size() != 1) throw Error("expected one UEReflection snapshot");
        auto entry = m.root_entries.front();
        const auto& tail = m.tails[m.entries[entry].tail];
        if (tail.kind != TailKind::Typed || m.types[tail.a].kind != TypeKind::Named) throw Error("expected UEReflection");
        auto name = m.format_ref(m.types[tail.a].a);
        if (name != "UEReflection" && name != "/ue/bootstrap/reflection/UEReflection") throw Error("unexpected snapshot type " + name);
        Row root(m, entry);
        if (!root.get("Types") && !root.get("Defaults") && !root.get("StructDefaults") && !root.get("Redirects") &&
            !root.get("MaterialPins") && !root.get("MaterialAttributes") && !root.get("PanelSlots") &&
            !root.get("NativeLayouts") && !root.get("BuildModules") && !root.get("CustomVersions") &&
            !root.get("K2Nodes") && !root.get("K2Actions") && !root.get("Extensions"))
            throw Error("missing reflection tables");
        auto stamp = root.str("Engine");
        if (!stamp.empty()) {
            if (!engine.empty() && engine != stamp) throw Error("conflicting Engine " + stamp + " vs " + engine);
            engine = std::move(stamp);
        }
        read_domains(root);
        for (auto id : root.list("Types")) {
            auto t = type_record(Row(m, id));
            auto [it, ok] = types.try_emplace(t.path, std::move(t));
            if (!ok) throw Error("duplicate type " + it->first);
        }
        read_defaults(root, objects, true);
        read_defaults(root, structs, false);
        for (auto id : root.list("Redirects")) {
            Row row(m, id);
            auto kind = row.str("Kind", true);
            if (kind != "Class" && kind != "Struct" && kind != "Property" && kind != "Function" &&
                kind != "Enum" && kind != "Package" && kind != "Object" && kind != "EnumValue")
                throw Error("unknown redirect kind " + kind);
            auto old = row.str("Old", true);
            if (!redirects[kind].emplace(old, row.str("New", true)).second) throw Error("duplicate redirect " + old);
        }
    }

    void overlay(Index& layer) {
        engine = std::move(layer.engine);
        platform = std::move(layer.platform);
        overlay_rows(modules, layer.modules);
        overlay_rows(types, layer.types);
        overlay_rows(materials, layer.materials);
        overlay_rows(attributes, layer.attributes);
        overlay_rows(slots, layer.slots);
        overlay_rows(versions, layer.versions);
        overlay_rows(nodes, layer.nodes);
        overlay_rows(actions, layer.actions);
        overlay_rows(extensions, layer.extensions);
        merge_defaults(objects, layer.objects);
        merge_defaults(structs, layer.structs);
        for (auto& [kind, map] : layer.redirects) {
            overlay_rows(redirects[kind], map);
        }
    }

    const std::string* redirect(View kind, const std::string& key) const {
        auto table = redirects.find(kind);
        if (table == redirects.end()) return nullptr;
        auto it = table->second.find(key);
        return it == table->second.end() ? nullptr : &it->second;
    }

    std::string resolve(View kind, std::string path) const {
        for (unsigned i = 0; i < 128; ++i) {
            if (auto next = redirect(kind, path)) {
                path = *next;
                continue;
            }
            auto dot = path.find('.');
            if (dot != path.npos && kind != "Package") {
                if (auto pkg = redirect("Package", path.substr(0, dot))) {
                    path.replace(0, dot, *pkg);
                    continue;
                }
            }
            return path;
        }
        throw Error("cyclic or excessive redirect chain for " + path);
    }

    std::string canonical(View path) const {
        // A redirected class can still be the actual superclass of its replacement.
        auto exact = qualify(std::string(path));
        if (exact.empty() || types.contains(exact)) return exact;
        for (View kind : {"Class", "Struct", "Enum"}) {
            auto target = resolve(kind, std::string(path));
            if (target != path && (types.contains(target) || redirect(kind, std::string(path)))) return qualify(target);
        }
        return qualify(resolve("Class", std::string(path)));
    }

    std::string qualify(const std::string& path) const {
        auto it = names.find(path);
        return it == names.end() ? path : it->second;
    }

    const BootstrapType* lookup(View path) const {
        auto it = types.find(canonical(path));
        return it == types.end() ? nullptr : &it->second;
    }

    void validate() {
        for (auto& [path, type] : types) {
            auto key = path.substr(path.rfind('.') + 1);
            auto [it, added] = names.try_emplace(key, path);
            if (!added) it->second.clear();
        }
        for (auto& [kind, table] : redirects)
            for (auto& [path, target] : table) resolve(kind, path);
        std::unordered_set<std::string> done;
        std::unordered_set<std::string> k2{"/Script/BlueprintGraph.K2Node"};
        for (auto& [path, type] : types) {
            std::unordered_set<std::string> seen;
            const BootstrapType* p = &type;
            std::vector<const BootstrapType*> chain;
            while (p && !done.contains(p->path)) {
                if (!seen.insert(p->path).second) throw Error("cyclic Super for " + path);
                chain.push_back(p);
                p = p->super.empty() ? nullptr : lookup(p->super);
            }
            bool derived = p && k2.contains(p->path);
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                const auto& t = **it;
                derived = derived || k2.contains(t.path) || k2.contains(t.super);
                if (derived && t.kind == "Class") k2.insert(t.path);
            }
            done.merge(seen);
        }
        for (const auto& path : k2) {
            if (nodes.contains(path) || path == "/Script/BlueprintGraph.K2Node") continue;
            const auto& type = types.at(path);
            auto module = View(path).substr(0, path.find('.'));
            if (module.starts_with("/Script/")) module.remove_prefix(8);
            const auto bits = reflection_flags(type.flags).value_or(0);
            nodes.emplace(path, BootstrapK2Node{path, type.super, std::string(module), "Unprobed", {}, bool(bits & 1)});
        }
    }

    std::pair<std::string, std::string> member_target(View kind, const std::string& owner, View name) const {
        const auto short_name = owner.substr(owner.rfind('.') + 1);
        for (auto type : {&owner, &short_name}) {
            if (type != &owner && qualify(short_name) != owner) continue;
            for (auto sep : {':', '.'}) {
                auto key = *type + sep + std::string(name);
                if (!redirect(kind, key)) continue;
                auto result = resolve(kind, key);
                auto split = result.find_last_of(".:");
                if (split == result.npos) return {owner, result};
                return {canonical(result.substr(0, split)), result.substr(split + 1)};
            }
        }
        return {owner, resolve(kind, std::string(name))};
    }

    template<class T>
    const T* member(View kind, View path, View name, std::vector<T> BootstrapType::*items,
                    Declaration* declaration = nullptr) const {
        auto owner = qualify(std::string(path));
        std::string key(name);
        for (size_t i = 0; !owner.empty() && i <= types.size(); ++i) {
            auto target = member_target(kind, owner, key);
            auto t = lookup(target.first);
            if (!t) break;
            key = std::move(target.second);
            if (t->path != target.first) {
                auto current = member_target(kind, t->path, key);
                t = lookup(current.first);
                if (!t) break;
                key = std::move(current.second);
            }
            for (auto& item : t->*items) if (item.name == key) {
                if (declaration) *declaration = {t->path, key};
                return &item;
            }
            owner = t->super;
        }
        return nullptr;
    }

    const BootstrapDefault* value(const Table& table, const std::string& key, View name, u32 index) const {
        auto it = table.find(key);
        if (it == table.end()) return nullptr;
        const auto& row = it->second;
        auto prop = member("Property", row.type, name, &BootstrapType::fields);
        auto field = row.fields.find({prop ? prop->name : member_target("Property", row.type, name).second, index});
        return field == row.fields.end() ? nullptr : &field->second;
    }
};

bool BootstrapRegistry::load_snapshot(const Model& model, std::string& error) {
    error.clear();
    try {
        auto next = std::make_shared<Index>();
        next->read(model);
        next->validate();
        index_ = std::move(next);
        return true;
    } catch (const Error& e) { error = e.what(); return false; }
}

bool BootstrapRegistry::load_text(View source, std::string& error) {
    auto parsed = text::parse_text(source);
    if (parsed.diags.has_errors()) { error = parsed.diags.items.front().message; return false; }
    return load_snapshot(parsed.model, error);
}

bool BootstrapRegistry::load_files(const BootstrapLayers& files, std::string& error) {
    return load_files(files, error, {});
}

bool BootstrapRegistry::load_files(const BootstrapLayers& files, std::string& error, const Visitor& visit) {
    error.clear();
    try {
        auto next = std::make_shared<Index>();
        BootstrapLayers expanded;
        if (!expand_bootstrap_files(files, expanded, error, &next->engine)) return false;
        std::array paths{&expanded.engine, &expanded.fork_overrides, &expanded.project_overrides};
        if (std::all_of(paths.begin(), paths.end(), [](auto list) { return list->empty(); })) throw Error("no bootstrap files");
        for (size_t i = 0; i < paths.size(); ++i) {
            if (paths[i]->empty()) continue;
            Index layer;
            layer.engine = next->engine;
            layer.platform = next->platform;
            for (const auto& path : *paths[i]) {
                std::string source;
                if (!read_bootstrap_file(path, source, error)) return false;
                try {
                    auto parsed = text::parse_text(source);
                    if (parsed.diags.has_errors()) throw Error(parsed.diags.items.front().message);
                    layer.read(parsed.model);
                    if (visit && !visit(parsed.model, i, error)) throw Error(error);
                }
                catch (const Error& e) { throw Error(path + ": " + e.what()); }
            }
            next->overlay(layer);
        }
        next->validate();
        index_ = std::move(next);
        return true;
    } catch (const Error& e) { error = e.what(); return false; }
}

size_t BootstrapRegistry::type_count() const { return index_ ? index_->types.size() : 0; }

std::vector<const BootstrapType*> BootstrapRegistry::types() const {
    if (!index_) return {};
    auto result = rows(index_->types);
    std::ranges::sort(result, {}, &BootstrapType::path);
    return result;
}

const BootstrapModule* BootstrapRegistry::build_module(View name) const {
    return index_ ? find_row(index_->modules, std::string(name)) : nullptr;
}

std::vector<const BootstrapModule*> BootstrapRegistry::build_modules() const {
    return index_ ? rows(index_->modules) : std::vector<const BootstrapModule*>{};
}

std::string BootstrapRegistry::resolve(View kind, View path) const {
    return index_ ? index_->resolve(kind, std::string(path)) : std::string(path);
}

const BootstrapType* BootstrapRegistry::find_type(View path) const { return index_ ? index_->lookup(path) : nullptr; }

std::string BootstrapRegistry::super_of(View path) const {
    auto t = find_type(path);
    return t && !t->super.empty() ? index_->canonical(t->super) : std::string{};
}

bool BootstrapRegistry::is_a(View path, View base) const {
    if (!index_ || base.empty()) return false;
    auto target = index_->canonical(base);
    if (target.empty()) return false;
    for (auto p = find_type(path); p; p = find_type(p->super)) {
        if (p->path == target || index_->canonical(p->super) == target) return true;
        if (p->super.empty()) break;
    }
    return false;
}

const BootstrapProperty* BootstrapRegistry::find_property(View path, View name) const {
    return index_ ? index_->member("Property", path, name, &BootstrapType::fields) : nullptr;
}

const BootstrapProperty* BootstrapRegistry::find_serialized_property(View path, View name) const {
    for (auto* type = find_type(path); type; type = type->super.empty() ? nullptr : find_type(type->super)) {
        for (const auto& field : type->fields) if (field.name == name) return &field;
        for (const auto& field : type->deprecated_fields) if (field.name == name) return &field;
    }
    const auto* field = find_property(path, name);
    return field && field->name == name ? field : nullptr;
}

const BootstrapFunction* BootstrapRegistry::find_function(View path, View name) const {
    return index_ ? index_->member("Function", path, name, &BootstrapType::functions) : nullptr;
}

BootstrapRegistry::Declaration BootstrapRegistry::declaration(View path, View name, bool function) const {
    Declaration result;
    if (!index_) return result;
    if (function) index_->member("Function", path, name, &BootstrapType::functions, &result);
    else index_->member("Property", path, name, &BootstrapType::fields, &result);
    return result;
}

const BootstrapDefault* BootstrapRegistry::object_default(View path, View field, u32 index) const {
    return index_ ? index_->value(index_->objects, resolve("Object", path), field, index) : nullptr;
}

const BootstrapDefault* BootstrapRegistry::cdo_default(View path, View field, u32 index, View subobject) const {
    if (!index_) return nullptr;
    auto key = cdo_path(index_->canonical(path));
    if (!subobject.empty()) key.append(":").append(subobject);
    return object_default(key, field, index);
}

const BootstrapDefault* BootstrapRegistry::struct_default(View path, View field, u32 index) const {
    return index_ ? index_->value(index_->structs, index_->canonical(path), field, index) : nullptr;
}

const BootstrapMaterialPins* BootstrapRegistry::material_pins(View path) const {
    return index_ ? find_row(index_->materials, index_->canonical(path)) : nullptr;
}

const BootstrapMaterialAttribute* BootstrapRegistry::material_attribute(View guid) const {
    return index_ ? find_row(index_->attributes, guid_key(guid)) : nullptr;
}

const std::string* BootstrapRegistry::panel_slot(View path) const {
    return index_ ? find_row(index_->slots, index_->canonical(path)) : nullptr;
}

const BootstrapCustomVersion* BootstrapRegistry::custom_version(View guid) const {
    return index_ ? find_row(index_->versions, guid_key(guid)) : nullptr;
}

const BootstrapExtension* BootstrapRegistry::extension(View module, View domain, View key) const {
    return index_ ? find_row(index_->extensions, Index::Triple{module, domain, key}) : nullptr;
}

std::vector<const BootstrapExtension*> BootstrapRegistry::extensions() const {
    return index_ ? rows(index_->extensions) : std::vector<const BootstrapExtension*>{};
}

const BootstrapK2Node* BootstrapRegistry::k2_node(View path) const {
    return index_ ? find_row(index_->nodes, index_->canonical(path)) : nullptr;
}

const BootstrapK2Action* BootstrapRegistry::k2_action(View path, View action, View graph) const {
    return index_ ? find_row(index_->actions, Index::Triple{index_->canonical(path), action, graph}) : nullptr;
}

std::vector<const BootstrapK2Node*> BootstrapRegistry::k2_nodes() const {
    return index_ ? rows(index_->nodes) : std::vector<const BootstrapK2Node*>{};
}

std::vector<const BootstrapK2Action*> BootstrapRegistry::k2_actions() const {
    return index_ ? rows(index_->actions) : std::vector<const BootstrapK2Action*>{};
}

} // namespace vsl::ext::ue_asset
