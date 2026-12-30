#include "vsl/ext/ue_asset/physics_codec.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <array>
#include <bit>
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

using Input = std::span<const u8>;
using Output = std::vector<u8>;
using Context = const CodecVersionContext&;
constexpr i32 nav_magic = std::bit_cast<i32>(0xA237F237u);
constexpr std::string_view zero_guid = "00000000000000000000000000000000";

bool editor(Context ctx) {
    return ctx.ue4_ver >= 214 && !(ctx.flags & 0x80000200u);
}

bool legacy_levelset(Context ctx) {
    return ctx.custom_version("FortniteMainBranch") >= 42 && ctx.custom_version("FortniteReleaseBranch") < 1;
}

bool take(Input bytes, size_t& pos, i32& value) {
    static_assert(std::endian::native == std::endian::little);
    if (pos > bytes.size() || bytes.size() - pos < sizeof(value)) return false;
    std::memcpy(&value, bytes.data() + pos, sizeof(value));
    pos += sizeof(value);
    return true;
}

void append(Output& out, i32 value) {
    const auto pos = out.size();
    out.resize(pos + sizeof(value));
    std::memcpy(out.data() + pos, &value, sizeof(value));
}

u32 container(const Model& m, u32 id, ContainerKind kind) {
    if (!id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return 0;
    const auto c = m.values[id].payload;
    return c && c < m.containers.size() && m.containers[c].kind == kind ? u32(c) : 0;
}

template<size_t N>
bool fields(const Model& m, u32 id, const std::array<std::string_view, N>& names, std::array<u32, N>& ids) {
    const auto c = container(m, id, ContainerKind::Brace);
    if (!c || m.container_entries(c).size() != N) return false;
    for (auto item : m.container_entries(c)) {
        const auto& e = m.entries[item];
        if (!e.head || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return false;
        const auto name = m.format_ref(e.head);
        size_t i = 0;
        while (i < N && names[i] != name) ++i;
        if (i == N || ids[i]) return false;
        ids[i] = m.tails[e.tail].a;
        if (!ids[i] || ids[i] >= m.values.size()) return false;
    }
    return true;
}

bool integer(const Model& m, u32 id, i32& value) {
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Int || i64(v.payload) < INT32_MIN || i64(v.payload) > INT32_MAX) return false;
    value = i32(v.payload);
    return true;
}

bool flag(const Model& m, u32 id, i32& value) {
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Ref) return false;
    const auto name = m.format_ref(u32(v.payload));
    if (name != "false" && name != "true") return false;
    value = name == "true";
    return true;
}

bool read_header(Input bytes, size_t& pos, bool dummy, std::string& guid) {
    if (pos > bytes.size() || bytes.size() - pos < 16) return false;
    guid = format_ue_guid_from_disk(bytes.subspan(pos, 16));
    pos += 16;
    i32 cooked;
    return (guid == zero_guid) == dummy && take(bytes, pos, cooked) && !cooked;
}

bool write_header(const Model& m, u32 guid_id, u32 cooked_id, bool dummy, Output& out) {
    const auto& v = m.values[guid_id];
    i32 cooked;
    if (v.kind != ValueKind::String || !flag(m, cooked_id, cooked) || cooked) return false;
    const auto text = m.str(u32(v.payload));
    std::array<u8, 16> guid;
    if ((text == zero_guid) != dummy || !parse_ue_guid_to_disk(text, guid) || format_ue_guid_from_disk(guid) != text) return false;
    out.insert(out.end(), guid.begin(), guid.end());
    append(out, cooked);
    return true;
}

bool read_body(Input bytes, size_t& pos, Context ctx, std::string& text) {
    std::string guid;
    if (!editor(ctx) || !read_header(bytes, pos, false, guid)) return false;
    text = "{ BodySetupGuid = \"" + guid + "\", bCooked = false";
    if (legacy_levelset(ctx)) {
        i32 count;
        if (!take(bytes, pos, count) || count != 0) return false;
        text += ", NumImplicits = 0";
    }
    text += " }";
    return true;
}

bool write_body(const Model& m, u32 id, Context ctx, Output& out) {
    if (!editor(ctx)) return false;
    if (legacy_levelset(ctx)) {
        std::array<u32, 3> ids{};
        i32 count;
        if (!fields(m, id, {"BodySetupGuid", "bCooked", "NumImplicits"}, ids) ||
            !integer(m, ids[2], count) || count != 0 || !write_header(m, ids[0], ids[1], false, out)) return false;
        append(out, count);
        return true;
    }
    std::array<u32, 2> ids{};
    return fields(m, id, {"BodySetupGuid", "bCooked"}, ids) && write_header(m, ids[0], ids[1], false, out);
}

bool area_class(Context ctx, i32 index) {
    if (!index) return true;
    if (!ctx.package) return false;
    const auto& pkg = *ctx.package;
    if (index < 0) {
        const auto i = size_t(-(index + 1));
        if (i >= pkg.imports.size() || pkg.imports[i].class_name != "Class") return false;
        const auto path = asset_object_path(pkg, index);
        return !path.empty() && (!pkg.reflection || pkg.reflection->is_a(path, "/Script/NavigationSystem.NavArea"));
    }
    if (size_t(index) > pkg.exports.size()) return false;
    const auto type = asset_object_path(pkg, pkg.exports[index - 1].class_index);
    return type == "/Script/CoreUObject.Class" || type == "/Script/Engine.BlueprintGeneratedClass";
}

bool read_nav(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 magic, version, area;
    std::string guid;
    if (!editor(ctx) || !take(bytes, pos, magic) || magic != nav_magic || !take(bytes, pos, version) ||
        version < 2 || version > 4 || !read_header(bytes, pos, true, guid) || !take(bytes, pos, area) ||
        !area_class(ctx, area)) return false;
    text = "{ Version = " + std::to_string(version) + ", DummyGuid = \"" + guid +
           "\", bCooked = false, AreaClass = " + std::to_string(area) + " }";
    return true;
}

bool write_nav(const Model& m, u32 id, Context ctx, Output& out) {
    std::array<u32, 4> ids{};
    i32 version, area;
    if (!editor(ctx) || !fields(m, id, {"Version", "DummyGuid", "bCooked", "AreaClass"}, ids) ||
        !integer(m, ids[0], version) || version < 2 || version > 4 || !integer(m, ids[3], area) ||
        !area_class(ctx, area)) return false;
    append(out, nav_magic);
    append(out, version);
    if (!write_header(m, ids[1], ids[2], true, out)) return false;
    append(out, area);
    return true;
}

bool body_count(Context ctx, i32& count) {
    count = INT32_MAX;
    if (!ctx.current_export) return true;
    if (!ctx.package) return false;
    TaggedPropertyBlock block;
    Input tail;
    std::string error;
    if (!read_export_properties(*ctx.package, *ctx.current_export, ctx.current_export->raw_tail, block, tail, error)) return false;
    count = 0;
    bool found = false;
    for (const auto& p : block.props) {
        if (p.name == "BodySetup" || p.name == "BodySetup_DEPRECATED") return false;
        if (p.name != "SkeletalBodySetups") continue;
        size_t pos = 0;
        if (found || p.array_index || p.type_display != "ArrayProperty(ObjectProperty)" ||
            !take(p.raw_value, pos, count) || count < 0 || size_t(count) != (p.raw_value.size() - pos) / 4 ||
            p.raw_value.size() % 4) return false;
        found = true;
        std::set<i32> bodies;
        for (i32 i = 0; i < count; ++i) {
            i32 index;
            if (!take(p.raw_value, pos, index) || index <= 0 || size_t(index) > ctx.package->exports.size() ||
                !bodies.insert(index).second) return false;
            const auto& body = ctx.package->exports[index - 1];
            if (asset_object_path(*ctx.package, body.class_index) != "/Script/Engine.SkeletalBodySetup" ||
                body.outer_index <= 0 || size_t(body.outer_index) > ctx.package->exports.size() ||
                &ctx.package->exports[body.outer_index - 1] != ctx.current_export) return false;
        }
    }
    return true;
}

using Keys = std::set<std::pair<i32, i32>>;

bool add_pair(Keys& keys, i32 first, i32 second, i32 count) {
    return first >= 0 && first < second && second < count && keys.emplace(first, second).second;
}

bool read_table(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 count, bodies;
    if (!editor(ctx) || !take(bytes, pos, count) || count < 0 || size_t(count) > (bytes.size() - pos) / 12 ||
        !body_count(ctx, bodies)) return false;
    Keys keys;
    text = "[";
    for (i32 i = 0; i < count; ++i) {
        i32 a, b, value;
        if (!take(bytes, pos, a) || !take(bytes, pos, b) || !take(bytes, pos, value) ||
            (value != 0 && value != 1) || !add_pair(keys, a, b, bodies)) return false;
        if (i) text += ", ";
        text += "{ BodyA = " + std::to_string(a) + ", BodyB = " + std::to_string(b) +
                ", Value = " + (value ? "true" : "false") + " }";
    }
    text += "]";
    return true;
}

bool write_table(const Model& m, u32 id, Context ctx, Output& out) {
    const auto c = container(m, id, ContainerKind::Bracket);
    i32 bodies;
    if (!editor(ctx) || !c || !body_count(ctx, bodies)) return false;
    const auto items = m.container_entries(c);
    if (items.size() > size_t(INT32_MAX)) return false;
    append(out, i32(items.size()));
    Keys keys;
    for (auto item : items) {
        std::array<u32, 3> ids{};
        i32 a, b, value;
        if (m.entries[item].head || !fields(m, m.value_of_entry(item), {"BodyA", "BodyB", "Value"}, ids) ||
            !integer(m, ids[0], a) || !integer(m, ids[1], b) || !flag(m, ids[2], value) || !add_pair(keys, a, b, bodies)) return false;
        append(out, a);
        append(out, b);
        append(out, value);
    }
    return true;
}

bool rewrite_table(const Model& m, u32 id, Context ctx, Input original, Output& out) {
    if (!ctx.current_export || !ctx.package) return false;
    Output edited;
    if (!write_table(m, id, ctx, edited) || edited.size() != original.size()) return false;
    for (size_t pos = 4; pos < original.size(); pos += 12) {
        if (std::memcmp(original.data() + pos + 8, edited.data() + pos + 8, 4)) return false;
    }
    out.insert(out.end(), edited.begin(), edited.end());
    return true;
}

bool read_only(const Model&, u32, Context, Input, Output&) { return false; }

}

void register_physics_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.body_setup", {{}, {}, read_body, write_body, read_only});
    registry.register_custom_hook("ue.nav_collision", {{}, {}, read_nav, write_nav, read_only});
    registry.register_custom_hook("ue.collision_disable_table", {{}, {}, read_table, write_table, rewrite_table});
}

bool physics_tail_allows_relocation(std::string_view name, Input payload, Context ctx) {
    size_t pos = 0;
    std::string text;
    if (name == "BodySetup" || name == "SkeletalBodySetup") return read_body(payload, pos, ctx, text) && pos == payload.size();
    if (name == "NavCollision") return read_nav(payload, pos, ctx, text) && pos == payload.size();
    return name == "PhysicsAsset" && read_table(payload, pos, ctx, text) && pos == payload.size();
}

}
