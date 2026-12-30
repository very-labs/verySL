#include "vsl/ext/ue_asset/actor_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <array>
#include <bit>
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

using Input = std::span<const u8>;
using Output = std::vector<u8>;
using Context = const CodecVersionContext&;
constexpr u32 cooked_or_filtered = 0x80000200u;
constexpr i32 separate_map_build_data = 9;
constexpr i32 max_mesh_lods = 8;
constexpr size_t member_size = 28, unpainted_lod_size = 23;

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

u32 body(const Model& m, u32 id, ContainerKind kind) {
    if (!id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return 0;
    const auto c = m.values[id].payload;
    return c && c < m.containers.size() && m.containers[c].kind == kind ? u32(c) : 0;
}

template<size_t N>
bool record(const Model& m, u32 item, const std::array<std::string_view, N>& names, std::array<u32, N>& ids) {
    if (m.entries[item].head) return false;
    const auto c = body(m, m.value_of_entry(item), ContainerKind::Brace);
    if (!c || m.container_entries(c).size() != N) return false;
    for (auto field : m.container_entries(c)) {
        const auto& e = m.entries[field];
        if (!e.head || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return false;
        const auto name = m.format_ref(e.head);
        size_t i = 0;
        while (i < N && name != names[i]) ++i;
        if (i == N || ids[i]) return false;
        ids[i] = m.tails[e.tail].a;
        if (!ids[i] || ids[i] >= m.values.size()) return false;
    }
    return true;
}

bool integer(const Model& m, u32 id, i32& result) {
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Int || i64(v.payload) < INT32_MIN || i64(v.payload) > INT32_MAX) return false;
    result = i32(v.payload);
    return true;
}

bool append_guid(const Model& m, u32 id, Output& out) {
    const auto& v = m.values[id];
    if (v.kind != ValueKind::String) return false;
    const auto text = m.str(u32(v.payload));
    std::array<u8, 16> guid;
    if (!parse_ue_guid_to_disk(text, guid) || format_ue_guid_from_disk(guid) != text) return false;
    out.insert(out.end(), guid.begin(), guid.end());
    return true;
}

bool read_editor_flag(Input bytes, size_t& pos, Context, std::string& text) {
    i32 flag;
    if (!take(bytes, pos, flag) || flag != 0) return false;
    text = "false";
    return true;
}

bool write_editor_flag(const Model& m, u32 id, Context, Output& out) {
    const auto& v = m.values[id];
    if (v.kind != ValueKind::Ref || m.format_ref(u32(v.payload)) != "false") return false;
    append(out, 0);
    return true;
}

bool valid_member(Context ctx, i32 parent, i32 name, i32 number) {
    if (!ctx.package || name < 0 || size_t(name) >= ctx.package->names.size() || number < 0) return false;
    return parent < 0 ? size_t(-(parent + 1)) < ctx.package->imports.size()
                      : size_t(parent) <= ctx.package->exports.size();
}

bool read_members(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 count;
    if (!take(bytes, pos, count) || count < 0 || size_t(count) > (bytes.size() - pos) / member_size) return false;
    text = "[";
    for (i32 i = 0; i < count; ++i) {
        i32 parent, name, number;
        if (!take(bytes, pos, parent) || !take(bytes, pos, name) || !take(bytes, pos, number) ||
            !valid_member(ctx, parent, name, number)) return false;
        if (i) text += ", ";
        text += "{ MemberParent = " + std::to_string(parent) + ", MemberNameIndex = " + std::to_string(name) +
                ", MemberNameNumber = " + std::to_string(number) + ", MemberGuid = \"" +
                format_ue_guid_from_disk(bytes.subspan(pos, 16)) + "\" }";
        pos += 16;
    }
    text += "]";
    return true;
}

bool write_members(const Model& m, u32 id, Context ctx, Output& out) {
    constexpr std::array<std::string_view, 4> keys{"MemberParent", "MemberNameIndex", "MemberNameNumber", "MemberGuid"};
    const auto c = body(m, id, ContainerKind::Bracket);
    if (!c || m.container_entries(c).size() > size_t(INT32_MAX)) return false;
    append(out, i32(m.container_entries(c).size()));
    for (auto item : m.container_entries(c)) {
        std::array<u32, 4> ids{};
        i32 parent, name, number;
        if (!record(m, item, keys, ids) || !integer(m, ids[0], parent) || !integer(m, ids[1], name) ||
            !integer(m, ids[2], number) || !valid_member(ctx, parent, name, number)) return false;
        append(out, parent);
        append(out, name);
        append(out, number);
        if (!append_guid(m, ids[3], out)) return false;
    }
    return true;
}

bool read_lods(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 count;
    if (ctx.custom_version("RenderingObject") < separate_map_build_data || !take(bytes, pos, count) ||
        count < 0 || count > max_mesh_lods || size_t(count) > (bytes.size() - pos) / unpainted_lod_size) return false;
    text = "[";
    for (i32 i = 0; i < count; ++i) {
        if (bytes[pos] || bytes[pos + 1]) return false;
        pos += 2;
        if (i) text += ", ";
        text += "{ OriginalMapBuildDataId = \"" + format_ue_guid_from_disk(bytes.subspan(pos, 16)) + "\" }";
        pos += 16;
        i32 painted;
        if (bytes[pos++] || !take(bytes, pos, painted) || painted != 0) return false;
    }
    text += "]";
    return true;
}

bool write_lods(const Model& m, u32 id, Context ctx, Output& out) {
    constexpr std::array<std::string_view, 1> keys{"OriginalMapBuildDataId"};
    const auto c = body(m, id, ContainerKind::Bracket);
    if (ctx.custom_version("RenderingObject") < separate_map_build_data || !c ||
        m.container_entries(c).size() > size_t(max_mesh_lods)) return false;
    append(out, i32(m.container_entries(c).size()));
    for (auto item : m.container_entries(c)) {
        std::array<u32, 1> ids{};
        if (!record(m, item, keys, ids)) return false;
        out.insert(out.end(), 2, 0);
        if (!append_guid(m, ids[0], out)) return false;
        out.push_back(0);
        append(out, 0);
    }
    return true;
}

void register_editor_field(CodecRegistry& registry, std::string name, decltype(CodecCustomHook::decode_vsl) read,
                           decltype(CodecCustomHook::encode_value) write) {
    CodecCustomHook hook;
    hook.decode_vsl = [read](Input bytes, size_t& pos, Context ctx, std::string& text) {
        return !(ctx.flags & cooked_or_filtered) && read(bytes, pos, ctx, text);
    };
    hook.encode_value = [write](const Model& m, u32 id, Context ctx, Output& out) {
        return !(ctx.flags & cooked_or_filtered) && write(m, id, ctx, out);
    };
    hook.rewrite = [](const Model&, u32, Context, Input, Output&) { return false; };
    registry.register_custom_hook(std::move(name), std::move(hook));
}

}

void register_actor_codecs(CodecRegistry& registry) {
    register_editor_field(registry, "ue.actor_editor_flag", read_editor_flag, write_editor_flag);
    register_editor_field(registry, "ue.ucs_members", read_members, write_members);
    register_editor_field(registry, "ue.static_mesh_component_lods", read_lods, write_lods);
}

}
