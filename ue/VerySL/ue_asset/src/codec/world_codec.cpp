#include "vsl/ext/ue_asset/world_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Input = std::span<const u8>;
using Output = std::vector<u8>;
using Context = const CodecVersionContext&;
constexpr i32 add_editor_views = 448;

bool take(Input bytes, size_t& pos, i32& value) {
    static_assert(std::endian::native == std::endian::little);
    if (pos > bytes.size() || bytes.size() - pos < sizeof(value)) return false;
    std::memcpy(&value, bytes.data() + pos, sizeof(value));
    pos += sizeof(value);
    return true;
}

void append(Output& bytes, i32 value) {
    const auto pos = bytes.size();
    bytes.resize(pos + sizeof(value));
    std::memcpy(bytes.data() + pos, &value, sizeof(value));
}

bool valid_index(Context ctx, i32 index) {
    if (!ctx.package) return true;
    return index < 0 ? size_t(-(index + 1)) < ctx.package->imports.size()
                     : size_t(index) <= ctx.package->exports.size();
}

bool read_index(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 index;
    if (!take(bytes, pos, index) || !valid_index(ctx, index)) return false;
    text += std::to_string(index);
    return true;
}

bool write_index(const Model& m, u32 id, Context ctx, Output& out) {
    if (!id || id >= m.values.size() || m.values[id].kind != ValueKind::Int) return false;
    const auto index = i64(m.values[id].payload);
    if (index < INT32_MIN || index > INT32_MAX || !valid_index(ctx, i32(index))) return false;
    append(out, i32(index));
    return true;
}

bool read_level(Input bytes, size_t& pos, Context ctx, std::string& text) {
    return ctx.ue4_ver >= add_editor_views && read_index(bytes, pos, ctx, text);
}

bool write_level(const Model& m, u32 id, Context ctx, Output& out) {
    return ctx.ue4_ver >= add_editor_views && write_index(m, id, ctx, out);
}

bool read_references(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 count;
    if (!take(bytes, pos, count) || count < 0 || size_t(count) > (bytes.size() - pos) / sizeof(i32)) return false;
    text = "[";
    for (i32 i = 0; i < count; ++i) {
        if (i) text += ", ";
        if (!read_index(bytes, pos, ctx, text)) return false;
    }
    text += "]";
    return true;
}

u32 container(const Model& m, u32 id, ContainerKind kind) {
    if (!id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return 0;
    const auto body = m.values[id].payload;
    return body && body < m.containers.size() && m.containers[body].kind == kind ? u32(body) : 0;
}

bool write_references(const Model& m, u32 id, Context ctx, Output& out) {
    const auto body = container(m, id, ContainerKind::Bracket);
    if (!body) return false;
    const auto items = m.container_entries(body);
    if (items.size() > size_t(INT32_MAX)) return false;
    append(out, i32(items.size()));
    for (auto item : items) {
        if (m.entries[item].head || !write_index(m, m.value_of_entry(item), ctx, out)) return false;
    }
    return true;
}

bool read_streaming(Input bytes, size_t& pos, Context ctx, std::string& text) {
    i32 cooked;
    if (!take(bytes, pos, cooked) || (cooked != 0 && cooked != 1)) return false;
    if (!cooked) { text = "{ bCooked = false }"; return true; }
    text = "{ bCooked = true, StreamingPolicy = ";
    if (!read_index(bytes, pos, ctx, text)) return false;
    text += " }";
    return true;
}

bool write_streaming(const Model& m, u32 id, Context ctx, Output& out) {
    const auto body = container(m, id, ContainerKind::Brace);
    if (!body) return false;
    u32 cooked = 0, policy = 0;
    for (auto item : m.container_entries(body)) {
        const auto& e = m.entries[item];
        if (!e.head || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return false;
        const auto key = m.format_ref(e.head);
        const auto value = m.tails[e.tail].a;
        if (!value || value >= m.values.size()) return false;
        if (key == "bCooked" && !cooked) cooked = value;
        else if (key == "StreamingPolicy" && !policy) policy = value;
        else return false;
    }
    if (!cooked || m.values[cooked].kind != ValueKind::Ref) return false;
    const auto flag = m.format_ref(u32(m.values[cooked].payload));
    if (flag == "false" && !policy) { append(out, 0); return true; }
    if (flag != "true" || !policy) return false;
    append(out, 1);
    return write_index(m, policy, ctx, out);
}

bool read_empty_cache(Input bytes, size_t& pos, Context, std::string& text) {
    i32 count;
    if (!take(bytes, pos, count) || count != 0) return false;
    text = "[]";
    return true;
}

bool write_empty_cache(const Model& m, u32 id, Context, Output& out) {
    const auto body = container(m, id, ContainerKind::Bracket);
    if (!body || !m.container_entries(body).empty()) return false;
    append(out, 0);
    return true;
}

CodecCustomHook read_only_edit(decltype(CodecCustomHook::decode_vsl) read, decltype(CodecCustomHook::encode_value) write) {
    CodecCustomHook hook;
    hook.decode_vsl = std::move(read);
    hook.encode_value = std::move(write);
    hook.rewrite = [](const Model&, u32, Context, Input, Output&) { return false; };
    return hook;
}

}

void register_world_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.world_level", read_only_edit(read_level, write_level));
    registry.register_custom_hook("ue.world_references", read_only_edit(read_references, write_references));
    registry.register_custom_hook("ue.world_partition_streaming", read_only_edit(read_streaming, write_streaming));
    registry.register_custom_hook("ue.pcg_empty_landscape_cache", read_only_edit(read_empty_cache, write_empty_cache));
}

}
