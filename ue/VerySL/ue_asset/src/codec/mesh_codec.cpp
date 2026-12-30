#include "vsl/ext/ue_asset/mesh_codec.hpp"
#include "bulk_range.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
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
constexpr auto enterprise = "9DFFBCD6494F0158E22112823C92A888";
constexpr i32 separate_description = 25, virtualized_description = 41;
constexpr i32 max_items = 4096;
static_assert(std::endian::native == std::endian::little);

struct Reader {
    Input bytes;
    std::string& text;

    void key(const char* name) {
        if (text.back() != '{') text += ',';
        text += ' ';
        text += name;
        text += " = ";
    }
    template<class T> bool take(T& value) {
        if (bytes.size() < sizeof(T)) return false;
        std::memcpy(&value, bytes.data(), sizeof(T));
        bytes = bytes.subspan(sizeof(T));
        return true;
    }
    template<class T> bool integer(const char* name, T& value) {
        if (!take(value)) return false;
        key(name);
        text += std::to_string(value);
        return true;
    }
    bool flag(const char* name, bool& value) {
        u32 n;
        if (!take(n) || n > 1) return false;
        key(name);
        value = n != 0;
        text += value ? "true" : "false";
        return true;
    }
    bool density(const char* name) {
        float value;
        if (!take(value) || !std::isfinite(value) || value < 0) return false;
        char buf[64];
        auto result = std::to_chars(buf, buf + sizeof(buf), double(value), std::chars_format::scientific);
        if (result.ec != std::errc{}) return false;
        key(name);
        text.append(buf, result.ptr);
        return true;
    }
    bool identifier(const char* name, std::string& value, size_t width = 16) {
        if (bytes.size() < width) return false;
        value = width == 16 ? format_ue_guid_from_disk(bytes.first(width)) : bytes_to_hex(bytes.first(width));
        bytes = bytes.subspan(width);
        key(name);
        text += '"' + value + '"';
        return true;
    }
    template<class Fn> bool array(const char* name, Fn item, i32 count = -1) {
        if (count == -1 && !take(count)) return false;
        if (count < 0 || count > max_items) return false;
        key(name);
        text += '[';
        for (i32 i = 0; i < count; ++i) {
            if (i) text += ", ";
            text += '{';
            if (!item(*this)) return false;
            text += " }";
        }
        text += ']';
        return true;
    }
    void allow_override(bool) {}
};

struct OverrideRange {
    size_t offset;
    size_t width;
};

struct Writer {
    const Model& model;
    Output& bytes;
    std::vector<OverrideRange>& overrides;
    std::span<const u32> fields;

    bool load(u32 id) {
        if (!id || id >= model.values.size()) return false;
        const auto& value = model.values[id];
        if (value.kind != ValueKind::Container || !value.payload || value.payload >= model.containers.size() ||
            model.containers[value.payload].kind != ContainerKind::Brace) return false;
        fields = model.container_entries(u32(value.payload));
        return true;
    }
    const ValueRec* pop(const char* name) {
        if (fields.empty()) return nullptr;
        const auto& e = model.entries[fields.front()];
        if (!e.head || model.format_ref(e.head) != name || !e.tail || model.tails[e.tail].kind != TailKind::Bind) return nullptr;
        fields = fields.subspan(1);
        const auto id = model.tails[e.tail].a;
        return id && id < model.values.size() ? &model.values[id] : nullptr;
    }
    template<class T> void put(T value) {
        const size_t pos = bytes.size();
        bytes.resize(pos + sizeof(T));
        std::memcpy(bytes.data() + pos, &value, sizeof(T));
    }
    template<class T> bool integer(const char* name, T& value) {
        const auto* v = pop(name);
        if (!v || v->kind != ValueKind::Int || !std::in_range<T>(i64(v->payload))) return false;
        value = T(v->payload);
        put(value);
        return true;
    }
    bool flag(const char* name, bool& value) {
        const auto* v = pop(name);
        if (!v || v->kind != ValueKind::Ref) return false;
        const auto ref = model.format_ref(u32(v->payload));
        value = ref == "true";
        if (!value && ref != "false") return false;
        put(u32(value));
        return true;
    }
    bool density(const char* name) {
        const auto* v = pop(name);
        if (!v || v->kind != ValueKind::Float) return false;
        const double d = std::bit_cast<double>(v->payload);
        if (!std::isfinite(d) || d < 0 || d > std::numeric_limits<float>::max() || double(float(d)) != d) return false;
        put(float(d));
        return true;
    }
    bool identifier(const char* name, std::string& value, size_t width = 16) {
        const auto* v = pop(name);
        if (!v || v->kind != ValueKind::String) return false;
        value = model.str(u32(v->payload));
        if (value.size() != width * 2) return false;
        if (width == 16) {
            std::array<u8, 16> guid;
            if (!parse_ue_guid_to_disk(value, guid) || format_ue_guid_from_disk(guid) != value) return false;
            bytes.insert(bytes.end(), guid.begin(), guid.end());
        } else {
            Output hash;
            if (!hex_to_bytes(value, hash) || bytes_to_hex(hash) != value) return false;
            bytes.insert(bytes.end(), hash.begin(), hash.end());
        }
        return true;
    }
    template<class Fn> bool array(const char* name, Fn item, i32 count = -1) {
        const auto* v = pop(name);
        if (!v || v->kind != ValueKind::Container || !v->payload || v->payload >= model.containers.size() ||
            model.containers[v->payload].kind != ContainerKind::Bracket) return false;
        const auto items = model.container_entries(u32(v->payload));
        if (items.size() > max_items || (count >= 0 && i32(items.size()) != count)) return false;
        if (count == -1) put(i32(items.size()));
        for (auto entry : items) {
            Writer nested{model, bytes, overrides, {}};
            if (model.entries[entry].head || !nested.load(model.value_of_entry(entry)) ||
                !item(nested) || !nested.fields.empty()) return false;
        }
        return true;
    }
    void allow_override(bool enabled) { overrides.push_back({bytes.size() - 4, enabled ? 20u : 4u}); }
};

template<class T, class Archive>
bool legacy_bulk(Archive& ar, bool compressed, const RealPackageLayout* layout) {
    T count, size;
    i64 offset;
    if (!ar.integer("ElementCount", count) || count < 0 || !ar.integer("SizeOnDisk", size) || size < 0 ||
        (compressed ? (count == 0) != (size == 0) : count != size) ||
        !ar.integer("BulkDataOffsetInFile", offset) || offset < 0 || offset > std::numeric_limits<i64>::max() - size) return false;
    return !layout || bulk_range::relative(*layout, offset, size);
}

template<class Archive>
bool description(Archive& ar, Context ctx, bool raw, bool relocating, const RealPackageLayout* layout) {
    u32 flags;
    std::string guid, hash;
    if (raw || ctx.custom_version("UE5MainStream") < virtualized_description) {
        constexpr u32 at_end = 1, zlib = 2, bit_window = 1 << 9, wide = 1 << 13;
        if (!ar.integer("BulkDataFlags", flags) || !(flags & at_end) || (flags & ~(at_end | zlib | bit_window | wide))) return false;
        if (!(flags & wide ? legacy_bulk<i64>(ar, flags & zlib, layout) : legacy_bulk<i32>(ar, flags & zlib, layout))) return false;
    } else {
        constexpr u32 uncompressed = 1 << 4, registered = 1 << 6, trailer = 1 << 9;
        i64 size, offset;
        if (!ar.integer("EditorBulkDataFlags", flags) || (flags & ~(uncompressed | registered | trailer)) ||
            !ar.identifier("BulkDataId", guid) || !ar.identifier("PayloadContentId", hash, 20) ||
            !ar.integer("PayloadSize", size) || size < 0 || (hash.find_first_not_of('0') == std::string::npos) != (size == 0) ||
            (size && guid.find_first_not_of('0') == std::string::npos)) return false;
        if (flags & trailer) {
            if (size && ctx.package && std::ranges::count(ctx.package->payload_ids, hash) != 1) return false;
            if (size && layout && !bulk_range::local(*layout, hash, size)) return false;
        } else if (relocating || !ar.integer("OffsetInFile", offset) || offset < 0) return false;
    }
    bool is_hash;
    return ((!raw && ctx.custom_version("EditorObject") < 29) || ar.identifier("Guid", guid)) &&
           ((!raw && ctx.custom_version(enterprise) < 8) || ar.flag("bGuidIsHash", is_hash));
}

i32 source_count(Context ctx) {
    if (!ctx.package || !ctx.current_export) return -2;
    TaggedPropertyBlock block;
    Input tail;
    std::string error;
    if (!read_export_properties(*ctx.package, *ctx.current_export, ctx.current_export->raw_tail, block, tail, error)) return -2;
    i32 count = -2;
    for (const auto& prop : block.props) {
        if (prop.name != "SourceModels") continue;
        if (count != -2 || !prop.type_display.starts_with("ArrayProperty") || prop.raw_value.size() < 4) return -2;
        std::memcpy(&count, prop.raw_value.data(), 4);
        if (count < 0 || count > max_items) return -2;
    }
    return count;
}

template<class Archive>
bool mesh(Archive& ar, Context ctx, bool bulk, bool relocating, const RealPackageLayout* layout) {
    if (ctx.ue4_ver < 449 || (ctx.flags & 0x80000000u)) return false;
    const auto main = ctx.custom_version("UE5MainStream");
    if (bulk) return main >= separate_description && description(ar, ctx, false, relocating, layout);
    const auto rendering = ctx.custom_version("RenderingObject"), editor = ctx.custom_version("EditorObject");
    if (rendering < 10 || editor < 15) return false;
    auto ref = [&](auto& obj, const char* name) {
        i32 index;
        return obj.integer(name, index) && (!ctx.package || (index < 0 ? size_t(-(index + 1)) < ctx.package->imports.size()
                                                                    : size_t(index) <= ctx.package->exports.size()));
    };
    u8 global, local;
    bool cooked, wind;
    if (!ar.integer("GlobalStripFlags", global) || global || !ar.integer("ClassStripFlags", local) || local ||
        !ar.flag("bCooked", cooked) || cooked || !ref(ar, "BodySetup") || !ref(ar, "NavCollision")) return false;
    if (rendering < 49) {
        i32 length;
        u32 crc;
        if (!ar.integer("DeprecatedHighResSourceMeshNameLength", length) || length ||
            !ar.integer("DeprecatedHighResSourceMeshCRC", crc)) return false;
    }
    std::string guid;
    if (!ar.identifier("LightingGuid", guid) || !ar.array("Sockets", [&](auto& entry) { return ref(entry, "Socket"); })) return false;
    const bool raw = editor < 28;
    if (raw || main < separate_description) {
        const auto count = source_count(ctx);
        if ((count < 0 && ctx.current_export) || !ar.array(raw ? "RawMeshSources" : "MeshDescriptionSources", [&](auto& source) {
            bool valid = true;
            if (!raw && !source.flag("bIsValid", valid)) return false;
            return !valid || description(source, ctx, raw, relocating, layout);
        }, count)) return false;
    }
    if (!ar.flag("bHasSpeedTreeWind", wind) || wind) return false;
    const bool overlay = ctx.custom_version("FortniteMainBranch") >= 196;
    return ar.array("StaticMaterials", [&](auto& mat) {
        auto slot = [&](const char* index_name, const char* number_name) {
            i32 index, number;
            return mat.integer(index_name, index) && index >= 0 && (!ctx.package || size_t(index) < ctx.package->names.size()) &&
                   mat.integer(number_name, number) && number >= 0;
        };
        bool initialized, override_densities;
        if (!ref(mat, "MaterialInterface") || !slot("MaterialSlotNameIndex", "MaterialSlotNameNumber") ||
            !slot("ImportedMaterialSlotNameIndex", "ImportedMaterialSlotNameNumber") || !mat.flag("bInitialized", initialized) ||
            !mat.flag("bOverrideDensities", override_densities)) return false;
        if (initialized) mat.allow_override(override_densities);
        return mat.density("LocalUVDensity0") && mat.density("LocalUVDensity1") && mat.density("LocalUVDensity2") &&
               mat.density("LocalUVDensity3") && (!overlay || ref(mat, "OverlayMaterialInterface"));
    });
}

bool encode(const Model& model, u32 id, Context ctx, Output& out, bool bulk, Input original, bool rewriting) {
    Output bytes;
    std::vector<OverrideRange> overrides;
    Writer ar{model, bytes, overrides, {}};
    if (!ar.load(id) || !mesh(ar, ctx, bulk, false, nullptr) || !ar.fields.empty()) return false;
    if (ctx.current_export && !rewriting) {
        original = ctx.current_export->raw_tail;
        if (ctx.package) {
            TaggedPropertyBlock block;
            std::string error;
            if (!read_export_properties(*ctx.package, *ctx.current_export, ctx.current_export->raw_tail, block, original, error) ||
                !skip_object_guid(original)) return false;
        }
    }
    if (rewriting || ctx.current_export) {
        if (original.size() != bytes.size()) return false;
        size_t start = 0;
        for (auto [pos, width] : overrides) {
            if (!std::equal(bytes.begin() + start, bytes.begin() + pos, original.begin() + start)) return false;
            start = pos + width;
        }
        if (!std::equal(bytes.begin() + start, bytes.end(), original.begin() + start)) return false;
    }
    out.insert(out.end(), bytes.begin(), bytes.end());
    return true;
}

CodecCustomHook codec(bool bulk) {
    CodecCustomHook hook;
    hook.decode_vsl = [bulk](Input bytes, size_t& pos, Context ctx, std::string& value) {
        if (pos > bytes.size()) return false;
        std::string text = "{";
        Reader ar{bytes.subspan(pos), text};
        if (!mesh(ar, ctx, bulk, false, nullptr) || !ar.bytes.empty()) return false;
        value = text + " }";
        pos = bytes.size();
        return true;
    };
    hook.encode_value = [bulk](const Model& model, u32 id, Context ctx, Output& out) {
        return encode(model, id, ctx, out, bulk, {}, false);
    };
    hook.rewrite = [bulk](const Model& model, u32 id, Context ctx, Input original, Output& out) {
        return encode(model, id, ctx, out, bulk, original, true);
    };
    return hook;
}

}

bool absolute_mesh_description(Input tail, Context ctx) {
    if (tail.size() != 76 || ctx.custom_version("UE5MainStream") < virtualized_description || (tail[1] & 2)) return false;
    std::string text = "{";
    Reader ar{tail, text};
    return mesh(ar, ctx, true, false, nullptr) && ar.bytes.empty();
}

bool mesh_tail_allows_relocation(std::string_view name, Input payload, Context ctx, const RealPackageLayout* layout) {
    constexpr std::string_view prefix = "/Script/Engine.";
    if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
    const bool bulk = name == "StaticMeshDescriptionBulkData" || name == "SkeletalMeshDescriptionBulkData";
    if (!bulk && name != "StaticMesh") return false;
    std::string text = "{";
    Reader ar{payload, text};
    return mesh(ar, ctx, bulk, true, layout) && ar.bytes.empty();
}

void register_mesh_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.mesh_description_bulk", codec(true));
    registry.register_custom_hook("ue.static_mesh", codec(false));
}

}
