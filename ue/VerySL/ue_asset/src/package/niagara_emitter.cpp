#include "local_export.hpp"

#include "asset_names.hpp"
#include "field_codec.hpp"
#include "reference_import.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <array>
#include <cmath>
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

using Buffer = std::vector<u8>;
using Bytes = std::span<const u8>;
using Block = TaggedPropertyBlock;
using Names = std::span<const std::string>;

constexpr std::string_view system_type = "/Script/Niagara.NiagaraSystem";
constexpr std::string_view handle_type = "/Script/Niagara.NiagaraEmitterHandle";
constexpr std::string_view versioned_type = "/Script/Niagara.VersionedNiagaraEmitter";
constexpr std::string_view standard_type = "/Script/Niagara.NiagaraEmitter";
constexpr std::string_view light_type = "/Script/Niagara.NiagaraStatelessEmitter";
constexpr std::string_view sprite_type = "/Script/Niagara.NiagaraSpriteRendererProperties";
constexpr std::string_view template_type = "/Script/Niagara.NiagaraStatelessEmitterTemplate";
constexpr std::string_view spawn_type = "/Script/Niagara.NiagaraStatelessSpawnInfo";
constexpr std::string_view material_path = "/Niagara/DefaultAssets/DefaultSpriteMaterial.DefaultSpriteMaterial";
constexpr std::string_view template_path = "/Script/Niagara.Default__NiagaraStatelessEmitterDefault";

const TaggedProperty* field(const Block& block, std::string_view name, std::string_view kind) {
    const TaggedProperty* found = nullptr;
    for (const auto& p : block.props) {
        if (detail::asset::folded(p.name) != detail::asset::folded(name)) continue;
        if (found || p.name != name || p.type_nodes.empty() || p.type_nodes.front().name != kind || p.array_index ||
            (p.flags & ~0x18) || p.opaque_value) return nullptr;
        found = &p;
    }
    return found;
}

template<class T> bool read(Bytes bytes, size_t pos, T& word) {
    if (pos > bytes.size() || sizeof(word) > bytes.size() - pos) return false;
    std::memcpy(&word, bytes.data() + pos, sizeof(word));
    return true;
}

template<class T> Buffer payload(const T& word) {
    Buffer out(sizeof(word));
    std::memcpy(out.data(), &word, sizeof(word));
    return out;
}

bool object(const Block& block, std::string_view name, i32& index) {
    const auto* prop = field(block, name, "ObjectProperty");
    return prop && prop->raw_value.size() == 4 && read(prop->raw_value, 0, index);
}

std::string fname(const PackageData& pkg, Bytes bytes, Names added = {}) {
    u32 index, number;
    if (bytes.size() != 8 || !read(bytes, 0, index) || !read(bytes, 4, number) || number > INT32_MAX ||
        index >= pkg.names.size() + added.size()) return {};
    auto name = index < pkg.names.size() ? pkg.names[index] : added[index - pkg.names.size()];
    if (number) name += "_" + std::to_string(number - 1);
    return name;
}

bool single(const PackageData& pkg, const Block& block, std::string_view name, std::string_view type, Block& element) {
    const auto* p = field(block, name, "ArrayProperty");
    u32 count, length;
    if (!p || p->raw_value.size() > 1024 * 1024 || !read(p->raw_value, 0, count) || count != 1) return false;
    const Bytes raw(p->raw_value);
    if (p->is_legacy_tag) {
        if (pkg.summary.ue5_version != 1011 || p->type_display != "ArrayProperty(StructProperty)" || raw.size() < 54 ||
            !read(raw, 20, length) || length != raw.size() - 54 || fname(pkg, raw.subspan(28, 8)) != type) return false;
    } else if (p->type_display != "ArrayProperty(StructProperty(" + std::string(type) + "(/Script/Niagara)))") return false;
    std::vector<Block> items;
    if (!decode_struct_array(pkg, *p, items) || items.size() != 1) return false;
    element = std::move(items.front());
    return true;
}

bool local(const PackageData& pkg, const ExportEntry& owner, i32 index, std::string_view cls, Block& block) {
    if (index <= 0 || size_t(index) > pkg.exports.size()) return false;
    const auto& exp = pkg.exports[index - 1];
    std::string error;
    Bytes tail;
    return exp.outer_index > 0 && size_t(exp.outer_index) <= pkg.exports.size() && &pkg.exports[exp.outer_index - 1] == &owner &&
        exp.object_flags == 8 && !exp.template_index && !exp.super_index && !exp.script_start_offset &&
        field_detail::reflected_class_path(pkg, exp.class_index) == cls &&
        read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) && !block.control_ext &&
        block.bytes_consumed == exp.script_end_offset && skip_object_guid(tail) && tail.empty();
}

bool sprite(const PackageData& pkg, const ExportEntry& owner, i32 index, i32& material) {
    Block renderer;
    if (!local(pkg, owner, index, sprite_type, renderer) || !object(renderer, "Material", material) ||
        detail::engine_asset_import(pkg, material, "Material") != material_path) return false;
    const auto* enabled = field(renderer, "bIsEnabled", "BoolProperty");
    return enabled ? enabled->bool_val : std::ranges::none_of(renderer.props, [](const auto& p) { return p.name == "bIsEnabled"; });
}

bool lightweight(const PackageData& pkg, const ExportEntry& system, i32 index, std::string_view name,
                 const detail::LocalExportPlan* plan = nullptr) {
    Block emitter, spawn;
    i32 tpl, count, renderer, material;
    if (!local(pkg, system, index, light_type, emitter) || !object(emitter, "EmitterTemplate", tpl) || tpl >= 0 ||
        -i64(tpl) > i64(pkg.imports.size()) || asset_object_path(pkg, tpl) != template_path ||
        !single(pkg, emitter, "SpawnInfos", "NiagaraStatelessSpawnInfo", spawn)) return false;
    const auto& imported = pkg.imports[-(tpl + 1)];
    const auto* id = field(emitter, "UniqueEmitterName", "StrProperty");
    const auto* renderers = field(emitter, "RendererProperties", "ArrayProperty");
    const auto* time = field(spawn, "SpawnTime", "FloatProperty");
    const auto* enabled = field(spawn, "bEnabled", "BoolProperty");
    float value;
    if (imported.class_package != "/Script/Niagara" || imported.class_name != "NiagaraStatelessEmitterDefault" || imported.is_optional ||
        !id || id->raw_value != encode_fstring_bytes(name) || !renderers || renderers->type_display != "ArrayProperty(ObjectProperty)" ||
        renderers->raw_value.size() != 8 || !read(renderers->raw_value, 0, count) || count != 1 ||
        !read(renderers->raw_value, 4, renderer) || !sprite(pkg, pkg.exports[index - 1], renderer, material) ||
        !time || time->raw_value.size() != 4 || !read(time->raw_value, 0, value) || !(value >= 0 && value < 1) || !enabled || !enabled->bool_val)
        return false;
    return !plan || (tpl == plan->emitter_template && renderer == index + 1 && pkg.exports[renderer - 1].class_index == plan->renderer_class &&
                     material == plan->renderer_material && value == plan->spawn_time && emitter.props.size() == 4 && spawn.props.size() == 2);
}

bool standard(const PackageData& pkg, const ExportEntry& system, i32 index, std::string_view name, const Buffer& version) {
    Block emitter, data, info;
    if (!local(pkg, system, index, standard_type, emitter) || !single(pkg, emitter, "VersionData", "VersionedNiagaraEmitterData", data)) return false;
    const auto* id = field(emitter, "UniqueEmitterName", "StrProperty");
    const auto* exposed = field(emitter, "ExposedVersion", "StructProperty");
    const auto* item = field(data, "Version", "StructProperty");
    std::string error;
    if (!id || id->raw_value != encode_fstring_bytes(name) || !exposed || exposed->raw_value.size() != 16 ||
        exposed->raw_value == Buffer(16) || (version != Buffer(16) && version != exposed->raw_value) || !item ||
        !field_detail::read_fields(pkg, item->raw_value, info, error) || info.bytes_consumed != item->raw_value.size()) return false;
    const auto* guid = field(info, "VersionGuid", "StructProperty");
    return guid && guid->raw_value == exposed->raw_value;
}

struct Handle {
    std::string name;
    i32 standard_index = 0, light_index = 0;

    bool load(const PackageData& pkg, const ExportEntry& system, const Block& block, Names added) {
        if (!pkg.reflection || system.outer_index || system.template_index || system.super_index || system.object_flags != 11 ||
            field_detail::reflected_class_path(pkg, system.class_index) != system_type) return false;
        const auto* id = field(block, "Name", "NameProperty");
        const auto* mode = field(block, "EmitterMode", "EnumProperty");
        const auto* instance = field(block, "VersionedInstance", "StructProperty");
        if (!id || !mode || !instance || !object(block, "StatelessEmitter", light_index) ||
            mode->type_nodes.size() < 2 || mode->type_nodes[1].name != "ENiagaraEmitterMode" ||
            instance->type_nodes.size() < 2 || instance->type_nodes[1].name != "VersionedNiagaraEmitter") return false;
        name = fname(pkg, id->raw_value);
        const auto active = fname(pkg, mode->raw_value, added);
        Block versioned;
        std::string error;
        if (name.empty() || name.size() >= 1024 || detail::asset::folded(name) == "none" ||
            !field_detail::read_fields(pkg, instance->raw_value, versioned, error) || versioned.bytes_consumed != instance->raw_value.size() ||
            !object(versioned, "Emitter", standard_index)) return false;
        const auto* version = field(versioned, "Version", "StructProperty");
        if (!version || version->raw_value.size() != 16 || version->type_nodes.size() < 2 || version->type_nodes[1].name != "Guid" ||
            (standard_index ? !standard(pkg, system, standard_index, name, version->raw_value) : version->raw_value != Buffer(16)) ||
            (light_index && !lightweight(pkg, system, light_index, name))) return false;
        return (active == "ENiagaraEmitterMode::Standard" && standard_index) ||
               (active == "ENiagaraEmitterMode::Stateless" && light_index);
    }
};

bool declarations(const BootstrapRegistry& types) {
    const auto check = [&](std::string_view cls, std::string_view name, std::string_view kind, std::string_view target = {}, bool array = false) {
        const auto* p = types.find_property(cls, name);
        if (!p || p->name != name || p->array_dim != 1 || field_detail::transient_reference(p)) return false;
        if (array) p = p->kind == "ArrayProperty" ? p->element.get() : nullptr;
        return p && p->kind == kind && (target.empty() || p->target == target);
    };
    return check(system_type, "EmitterHandles", "StructProperty", handle_type, true) &&
        check(handle_type, "StatelessEmitter", "ObjectProperty", light_type) &&
        check(handle_type, "EmitterMode", "EnumProperty", "/Script/Niagara.ENiagaraEmitterMode") &&
        check(handle_type, "VersionedInstance", "StructProperty", versioned_type) && check(versioned_type, "Emitter", "ObjectProperty", standard_type) &&
        check(light_type, "UniqueEmitterName", "StrProperty") && check(light_type, "EmitterTemplate", "ObjectProperty", template_type) &&
        check(light_type, "SpawnInfos", "StructProperty", spawn_type, true) && check(spawn_type, "SpawnTime", "FloatProperty") &&
        check(spawn_type, "bEnabled", "BoolProperty") && check(light_type, "RendererProperties", "ObjectProperty", "/Script/Niagara.NiagaraRendererProperties", true) &&
        check(sprite_type, "Material", "ObjectProperty", "/Script/Engine.MaterialInterface") && check(sprite_type, "bIsEnabled", "BoolProperty") &&
        types.is_a(sprite_type, "/Script/Niagara.NiagaraRendererProperties") && types.is_a("/Script/Niagara.NiagaraStatelessEmitterDefault", template_type);
}

}

bool detail::valid_emitter_handle(const PackageData& pkg, const ExportEntry& system, Bytes handle, Names added) {
    Block block;
    std::string error;
    return field_detail::read_fields(pkg, handle, block, error) && block.bytes_consumed == handle.size() &&
        Handle{}.load(pkg, system, block, added);
}

bool detail::LocalExportPlan::encode_emitter(PackageData& pkg, std::vector<ExportRewrite>& writes, std::string& error) const {
    const auto make = [](std::string name, std::string kind, Buffer value = {}) {
        PropertyWriteSpec spec;
        spec.name = std::move(name);
        spec.type_nodes = {{std::move(kind), 0}};
        spec.payload = std::move(value);
        spec.bool_val = spec.type_nodes.front().name == "BoolProperty";
        return spec;
    };
    const i32 renderer = i32(pkg.exports.size());
    std::array spawn{make("SpawnTime", "FloatProperty", payload(spawn_time)), make("bEnabled", "BoolProperty")};
    std::array sprite_fields{make("Material", "ObjectProperty", payload(renderer_material)), make("bIsEnabled", "BoolProperty")};
    std::array emitter{make("EmitterTemplate", "ObjectProperty", payload(emitter_template)), make("SpawnInfos", "ArrayProperty"),
                       make("RendererProperties", "ArrayProperty", payload(std::array<i32, 2>{1, renderer})),
                       make("UniqueEmitterName", "StrProperty", encode_fstring_bytes(name_value))};
    emitter[1].type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 0}};
    emitter[2].type_nodes = {{"ArrayProperty", 1}, {"ObjectProperty", 0}};
    auto inner = make("SpawnInfos", "StructProperty");
    inner.type_nodes = {{"StructProperty", 1}, {"NiagaraStatelessSpawnInfo", 0}};
    std::vector<std::string> required;
    for (const auto& p : spawn) collect_required_names(p, required);
    for (const auto& p : sprite_fields) collect_required_names(p, required);
    for (const auto& p : emitter) collect_required_names(p, required);
    collect_required_names(inner, required);
    const auto before = pkg.names.size();
    for (const auto& name : required) {
        const auto key = asset::folded(name);
        const auto matches = std::ranges::count_if(pkg.names, [&](const auto& s) { return asset::folded(s) == key; });
        if (!matches) pkg.names.push_back(name);
        else if (matches != 1 || std::ranges::find(pkg.names, name) == pkg.names.end()) {
            error = "ambiguous emitter name: " + name; return false;
        }
    }
    Buffer bytes;
    if (!encode_struct_property_payload(pkg, spawn, bytes, error) || !encode_array_property_payload(pkg, {bytes}, emitter[1].payload, error, &inner)) return false;
    const auto write = [&](size_t index, std::span<const PropertyWriteSpec> props) {
        auto& change = writes.emplace_back();
        change.export_index = index;
        if (!encode_struct_property_payload(pkg, props, change.bytes, error)) return false;
        change.bytes.insert(change.bytes.begin(), 0);
        change.update_script_offsets = true;
        change.script_end_offset = change.bytes.size();
        change.bytes.resize(change.bytes.size() + 4);
        return true;
    };
    if (!write(renderer - 2, emitter) || !write(renderer - 1, sprite_fields)) return false;
    writes.front().new_names.assign(pkg.names.begin() + before, pkg.names.end());
    return true;
}

bool detail::LocalExportPlan::verify_emitter(const PackageData& pkg) const {
    return lightweight(pkg, pkg.exports[owner], i32(pkg.exports.size()) - 1, name_value, this);
}

bool prepare_ue_stateless_emitter(Bytes source, size_t system_export, float spawn_time, Buffer& prepared,
                                  i32& emitter, LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    const auto fail = [&](std::string_view why) { error = why; return false; };
    if (!opts.reflection || opts.undo || opts.receipt || !std::isfinite(spawn_time) || spawn_time < 0 || spawn_time >= 1)
        return fail("expected reflection and a burst in the first second");
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error, opts)) return false;
    const auto& s = pkg.summary;
    if (s.ue4_version != 522 || s.ue5_version != 1011 || s.licensee_version || s.find_custom_version("Niagara") != 85 ||
        system_export >= pkg.exports.size() || pkg.exports.size() >= size_t(INT32_MAX - 2) || !declarations(*pkg.reflection))
        return fail("unsupported Niagara system or incomplete emitter declarations");
    const auto& system = pkg.exports[system_export];
    Block fields, first;
    Bytes tail;
    Handle handle;
    if (!read_export_properties(pkg, system, system.raw_tail, fields, tail, error) || fields.control_ext ||
        !single(pkg, fields, "EmitterHandles", "NiagaraEmitterHandle", first) || !handle.load(pkg, system, first, {}) ||
        handle.light_index || !handle.standard_index) return fail("expected a single standard emitter with its matching version");
    const auto* enabled = field(first, "bIsEnabled", "BoolProperty");
    if (!enabled || !enabled->bool_val) return fail("inactive emitter");
    detail::LocalExportPlan plan;
    plan.type = light_type;
    plan.owner = system_export;
    plan.outer = i32(system_export) + 1;
    plan.name_value = handle.name;
    plan.spawn_time = spawn_time;
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& child = pkg.exports[i];
        const auto cls = field_detail::reflected_class_path(pkg, child.class_index);
        if (child.outer_index == plan.outer && (cls == light_type || detail::asset::folded(child.object_name) == "niagarastatelessemitter_0"))
            return fail("stateless emitter already exists");
        if (child.outer_index != handle.standard_index || cls != sprite_type) continue;
        if (plan.renderer_class || child.class_index >= 0 || !sprite(pkg, pkg.exports[handle.standard_index - 1], i32(i + 1), plan.renderer_material))
            return fail("ambiguous sprite renderer or incompatible material");
        plan.renderer_class = child.class_index;
    }
    detail::LocalExportPlan renderer;
    renderer.type = sprite_type;
    if (!plan.renderer_class || !plan.concrete(pkg) || !renderer.concrete(pkg)) return fail("missing renderer or concrete emitter class");
    return plan.prepare(source, prepared, emitter, receipt, error, opts);
}

}
