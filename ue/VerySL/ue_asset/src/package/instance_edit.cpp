#include "instanced_struct.hpp"
#include "name_parts.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset::field_detail {
namespace {

struct InstanceWriter {
    const PackageData& pkg;
    const Model& m;
    std::string error;
    size_t remaining = 65536;

    bool container(u32 id, ContainerKind kind) const {
        if (!id || id >= m.values.size()) return false;
        const auto& value = m.values[id];
        return value.kind == ValueKind::Container && value.payload && value.payload < m.containers.size() &&
               m.containers[value.payload].kind == kind;
    }

    u32 value(u32 entry, bool named) const {
        if (!entry || entry >= m.entries.size()) return 0;
        const auto& e = m.entries[entry];
        if (bool(e.head) != named || (named && e.head >= m.refs.size()) || e.params || e.mounts_cnt || e.typeargs_cnt ||
            !e.tail || e.tail >= m.tails.size() || m.tails[e.tail].kind != (named ? TailKind::Bind : TailKind::Bare)) return 0;
        const auto id = m.value_of_entry(entry);
        return id < m.values.size() ? id : 0;
    }

    bool qualified(const BootstrapProperty& d, PropertyWriteSpec& spec) const {
        const auto dot = d.target.find('.');
        const auto* type = pkg.reflection->find_type(d.target);
        const bool enumeration = d.kind == "EnumProperty";
        if (!type || type->path != d.target || !d.target.starts_with("/Script/") || dot == std::string::npos ||
            type->kind != (enumeration ? "Enum" : "Struct")) return false;
        spec.type_nodes.push_back({d.kind, enumeration ? 2 : 1});
        spec.type_nodes.push_back({d.target.substr(dot + 1), 1});
        spec.type_nodes.push_back({d.target.substr(0, dot), 0});
        if (enumeration) spec.type_nodes.push_back({"ByteProperty", 0});
        return true;
    }

    bool field(const BootstrapProperty& d, u32 id, PropertyWriteSpec& spec, int depth) {
        const auto& v = m.values[id];
        const auto& kind = d.kind;
        spec.name = d.name;
        size_t size = 0;
        if (kind == "ArrayProperty") {
            spec.type_nodes.push_back({kind, 1});
            if (!d.element || d.element->kind != "StructProperty" || !qualified(*d.element, spec) ||
                !container(id, ContainerKind::Bracket)) return false;
            const auto list = m.container_entries(u32(v.payload));
            if (list.size() > remaining) return false;
            remaining -= list.size();
            std::vector<std::vector<u8>> elements;
            for (auto e : list) if (!fields(d.element->target, value(e, false), elements.emplace_back(), depth + 1)) return false;
            return encode_array_property_payload(pkg, elements, spec.payload, error);
        }
        if (kind == "StructProperty" || kind == "EnumProperty") {
            if (!qualified(d, spec)) return false;
        } else spec.type_nodes.push_back({kind, 0});
        if (kind == "NameProperty" || kind == "EnumProperty") {
            if (v.kind != ValueKind::String || v.payload >= m.strings.size()) return false;
            const auto text = m.str(u32(v.payload));
            if (kind == "EnumProperty") return encode_enum_property_bytes(pkg, text, spec.payload, error);
            const auto [name, n] = split_name(text);
            return encode_fname_bytes(pkg, name, spec.payload, error, n);
        }
        if (kind == "StructProperty") {
            if (d.target == "/Script/CoreUObject.Vector") size = 24;
            else if (d.target == "/Script/CoreUObject.DateTime") size = 8;
            else return fields(d.target, id, spec.payload, depth + 1);
            spec.flags = 8;
        } else if (kind == "IntProperty" || kind == "UInt32Property" || kind == "FloatProperty") size = 4;
        else if (kind == "DoubleProperty") size = 8;
        else if (kind == "ByteProperty" && d.target.empty()) size = 1;
        else if (kind != "BoolProperty") return false;
        TaggedProperty seed;
        seed.name = d.name;
        seed.type_nodes = spec.type_nodes;
        seed.flags = spec.flags;
        seed.raw_value.resize(size);
        if (!encode_field_value(pkg, seed, m, id, spec.payload, error)) return false;
        if (kind == "BoolProperty" && spec.payload.size() == 1) {
            spec.bool_val = spec.payload.front() != 0;
            spec.payload.clear();
        }
        return spec.payload.size() == size;
    }

    bool fields(std::string_view type, u32 id, std::vector<u8>& out, int depth) {
        if (depth >= 12 || !container(id, ContainerKind::Brace)) return false;
        const auto entries = m.container_entries(u32(m.values[id].payload));
        if (entries.size() > remaining) return false;
        remaining -= entries.size();
        std::set<std::string> names;
        std::vector<PropertyWriteSpec> specs;
        for (auto entry : entries) {
            const auto member = value(entry, true);
            if (!member) return false;
            const auto name = m.format_ref(m.entries[entry].head);
            const auto* d = pkg.reflection->find_property(type, name);
            if (!d || d->name != name || d->array_dim != 1 || !names.insert(name).second) return false;
            auto& spec = specs.emplace_back();
            if (type == "/Script/DataHierarchyEditor.DataHierarchyElementMetaData_SectionAssociation") {
                if (name != "Section" || d->kind != "WeakObjectProperty" || d->target != "/Script/DataHierarchyEditor.HierarchySection") return false;
                TaggedProperty seed;
                seed.name = spec.name = d->name;
                seed.type_nodes = spec.type_nodes = {{"ObjectProperty", 0}};
                seed.raw_value.resize(4);
                if (!encode_field_value(pkg, seed, m, member, spec.payload, error) || spec.payload.size() != 4) return false;
            } else if (!field(*d, member, spec, depth)) return false;
        }
        return encode_struct_property_payload(pkg, specs, out, error);
    }
};

}

bool rebuild_instance_fields(const PackageData& pkg, std::string_view type, const Model& m, u32 id, std::vector<u8>& out) {
    return pkg.reflection && InstanceWriter{pkg, m, {}}.fields(type, id, out, 0);
}

}
