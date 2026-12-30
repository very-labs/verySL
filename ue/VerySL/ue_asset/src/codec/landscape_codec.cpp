#include "vsl/ext/ue_asset/landscape_codec.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Input = std::span<const u8>;
using Output = std::vector<u8>;
using Context = const CodecVersionContext&;
constexpr auto landscape_version = "23AFE18E4CE14E588D61C252B953BEB7";
constexpr i32 grass_single_array = 54, per_component_grass_types = 116, physical_material_render_data = 37;
constexpr i32 large_world_coordinates = 1004;
constexpr u32 payload_at_end = 1, lazy_loadable = 1 << 18;

bool editor_instance(Context ctx) {
    return ctx.ue4_ver >= 522 && ctx.ue5_ver >= 1000 && !(ctx.flags & 0x80000200u) &&
           (!ctx.current_export || !(ctx.current_export->object_flags & 0x10u));
}

template<class T>
bool read(Input bytes, size_t& pos, T& value) {
    static_assert(std::endian::native == std::endian::little);
    if (pos > bytes.size() || bytes.size() - pos < sizeof(T)) return false;
    std::memcpy(&value, bytes.data() + pos, sizeof(T));
    pos += sizeof(T);
    return true;
}

struct Reader {
    Input bytes;
    size_t& pos;
    std::string* text;

    template<class T>
    bool field(std::string_view name, T& value) {
        if (!read(bytes, pos, value)) return false;
        if (text) {
            *text += text->empty() ? "{ " : ", ";
            *text += name;
            *text += " = " + std::to_string(value);
        }
        return true;
    }
};

struct Writer {
    Output& out;
    std::unordered_map<std::string, i64> fields;

    bool collect(const Model& m, u32 id) {
        const auto& v = m.values[id];
        if (v.kind != ValueKind::Container || !v.payload || v.payload >= m.containers.size() ||
            m.containers[v.payload].kind != ContainerKind::Brace) return false;
        for (auto item : m.container_entries(u32(v.payload))) {
            const auto& e = m.entries[item];
            if (!e.head || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return false;
            const auto vid = m.tails[e.tail].a;
            if (!vid || vid >= m.values.size() || m.values[vid].kind != ValueKind::Int ||
                !fields.emplace(m.format_ref(e.head), i64(m.values[vid].payload)).second) return false;
        }
        return true;
    }

    template<class T>
    bool field(std::string_view name, T& value) {
        auto it = fields.find(std::string(name));
        if (it == fields.end() || !std::in_range<T>(it->second)) return false;
        value = T(it->second);
        fields.erase(it);
        const auto pos = out.size();
        out.resize(pos + sizeof(T));
        std::memcpy(out.data() + pos, &value, sizeof(T));
        return true;
    }
};

template<class Archive>
bool grass(Archive& ar, Context ctx) {
    const auto version = ctx.custom_version("FortniteMainBranch");
    if (!editor_instance(ctx) || version < grass_single_array || ctx.custom_version(landscape_version) < 5 ||
        ctx.custom_version("RenderingObject") < 9) return false;
    auto empty = [&](std::string_view name) {
        i32 count;
        return ar.field(name, count) && count == 0;
    };
    if (version < per_component_grass_types) {
        if (!empty("MaterialStateIdCount")) return false;
        for (auto key : {"RotationForWPOX", "RotationForWPOY", "RotationForWPOZ", "RotationForWPOW"}) {
            if (ctx.ue5_ver < large_world_coordinates) {
                if (!empty(key)) return false;
            } else {
                i64 zero;
                if (!ar.field(key, zero) || zero != 0) return false;
            }
        }
    } else {
        u32 hash;
        if (!ar.field("GenerationHash", hash)) return false;
    }
    i32 count;
    return empty("HeightMipCount") && ar.field("NumElements", count) && (count == 0 || count == -1) &&
           empty("WeightOffsetCount") && empty("HeightWeightByteCount");
}

template<class Archive>
bool collision(Archive& ar, Context ctx, u64 extent, u64* contiguous_end = nullptr) {
    if (!editor_instance(ctx) || ctx.custom_version("FortniteMainBranch") < physical_material_render_data) return false;
    u64 previous_end = contiguous_end ? *contiguous_end : 0;
    i32 height_count = 0;
    for (const std::string prefix : {"CollisionHeightData", "DominantLayerData", "PhysicalMaterialRenderData"}) {
        u32 flags;
        i32 count, size;
        i64 offset;
        const bool heights = prefix == "CollisionHeightData";
        if (!ar.field(prefix + "Flags", flags) || (flags & ~lazy_loadable) != payload_at_end ||
            !ar.field(prefix + "ElementCount", count) || count < 0 ||
            !ar.field(prefix + "SizeOnDisk", size) || size != i64(count) * (heights ? 2 : 1) ||
            !ar.field(prefix + "RelativeOffset", offset) || offset < 0 || u64(offset) < previous_end ||
            (contiguous_end && u64(offset) != previous_end) || offset > INT64_MAX - size || u64(offset + size) > extent) return false;
        if (heights) height_count = count;
        else if (count && count != height_count) return false;
        previous_end = u64(offset + size);
    }
    if (contiguous_end) *contiguous_end = previous_end;
    return true;
}

template<class Layout>
CodecCustomHook cache_hook(Layout layout) {
    CodecCustomHook hook;
    hook.decode_vsl = [layout](Input bytes, size_t& pos, Context ctx, std::string& text) {
        Reader ar{bytes, pos, &text};
        if (!layout(ar, ctx)) return false;
        text += " }";
        return true;
    };
    hook.encode_value = [layout](const Model& m, u32 id, Context ctx, Output& out) {
        Writer ar{out, {}};
        return ar.collect(m, id) && layout(ar, ctx) && ar.fields.empty();
    };
    hook.rewrite = [](const Model&, u32, Context, Input, Output&) { return false; };
    return hook;
}

}

void register_landscape_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.landscape_grass", cache_hook([](auto& ar, Context ctx) { return grass(ar, ctx); }));
    registry.register_custom_hook("ue.landscape_collision", cache_hook([](auto& ar, Context ctx) {
        return collision(ar, ctx, INT64_MAX);
    }));
}

bool landscape_collision_tail_allows_relocation(Input bytes, Context ctx, u64 bulk_extent, u64* contiguous_end) {
    size_t pos = 0;
    i32 members, cooked;
    if (ctx.custom_version("FortniteReleaseBranch") >= 4 && (!read(bytes, pos, members) || members != 0)) return false;
    if (!read(bytes, pos, cooked) || cooked != 0) return false;
    Reader ar{bytes, pos, nullptr};
    return collision(ar, ctx, bulk_extent, contiguous_end) && pos == bytes.size();
}

}
