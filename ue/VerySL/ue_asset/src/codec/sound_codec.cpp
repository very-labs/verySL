#include "vsl/ext/ue_asset/sound_codec.hpp"
#include "bulk_range.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Input = std::span<const u8>;
using Output = std::vector<u8>;
using Context = const CodecVersionContext&;
static_assert(std::endian::native == std::endian::little);

struct Reader {
    Input bytes;
    std::string text = "{";

    void key(const char* name) {
        text += text.size() == 1 ? " " : ", ";
        text += name;
        text += " = ";
    }
    template<class T> bool number(const char* name, T& value) {
        if (bytes.size() < sizeof(T)) return false;
        std::memcpy(&value, bytes.data(), sizeof(T));
        bytes = bytes.subspan(sizeof(T));
        key(name);
        text += std::to_string(value);
        return value >= 0;
    }
    bool id(const char* name, std::string& value, size_t width = 16) {
        if (bytes.size() < width) return false;
        value = width == 16 ? format_ue_guid_from_disk(bytes.first(width)) : bytes_to_hex(bytes.first(width));
        bytes = bytes.subspan(width);
        key(name);
        text += '"' + value + '"';
        return true;
    }
};

struct Writer {
    const Model& model;
    std::span<const u32> fields;
    Output bytes;

    const ValueRec* pop(const char* name) {
        if (fields.empty()) return nullptr;
        const auto& entry = model.entries[fields.front()];
        if (!entry.head || model.format_ref(entry.head) != name || !entry.tail || model.tails[entry.tail].kind != TailKind::Bind)
            return nullptr;
        fields = fields.subspan(1);
        const auto id = model.tails[entry.tail].a;
        return id && id < model.values.size() ? &model.values[id] : nullptr;
    }
    template<class T> bool number(const char* name, T& value) {
        const auto* v = pop(name);
        if (!v || v->kind != ValueKind::Int || v->payload > u64(std::numeric_limits<T>::max())) return false;
        value = T(v->payload);
        const size_t pos = bytes.size();
        bytes.resize(pos + sizeof(T));
        std::memcpy(bytes.data() + pos, &value, sizeof(T));
        return true;
    }
    bool id(const char* name, std::string& value, size_t width = 16) {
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
};

enum class Storage { Relative, Absolute, Trailer };

struct Reference {
    Storage storage = Storage::Relative;
    std::string hash;
    i64 size = 0;
    i64 offset = 0;
};

template<class T, class Archive>
bool legacy(Archive& ar, Reference& ref, bool compressed) {
    T count, size;
    if (!ar.number("ElementCount", count) || !ar.number("SizeOnDisk", size) ||
        (compressed ? (count == 0) != (size == 0) : count != size) || !ar.number("BulkDataOffsetInFile", ref.offset)) return false;
    ref.size = size;
    return ref.offset <= std::numeric_limits<i64>::max() - size;
}

template<class Archive>
bool wave(Archive& ar, Context ctx, Reference& ref) {
    constexpr i32 remove_compression_name = 12, sound_virtualization = 66;
    const auto framework = ctx.custom_version("FrameworkObject"), main = ctx.custom_version("UE5MainStream");
    if (ctx.ue4_ver < 500 || ctx.ue4_ver > 522 || (ctx.flags & 0x80000000u) ||
        (ctx.ue5_ver && (ctx.ue5_ver < 1000 || ctx.ue5_ver > 1018)) || (main >= sound_virtualization && !ctx.ue5_ver) ||
        framework < remove_compression_name || framework > 37 || main < -1 || main > 123) return false;
    u32 flags;
    std::string guid;
    if (!ar.number("SoundWaveFlags", flags) || flags) return false;
    if (main < sound_virtualization) {
        constexpr u32 at_end = 1, zlib = 2, bit_window = 1 << 9, wide = 1 << 13, absolute = 1 << 16, lazy = 1 << 18;
        if (!ar.number("BulkDataFlags", flags) || !(flags & at_end) ||
            (flags & ~(at_end | zlib | bit_window | wide | absolute | lazy))) return false;
        if (flags & absolute) ref.storage = Storage::Absolute;
        if (!(flags & wide ? legacy<i64>(ar, ref, flags & zlib) : legacy<i32>(ar, ref, flags & zlib))) return false;
    } else {
        constexpr u32 uncompressed = 1 << 4, registered = 1 << 6, trailer = 1 << 9;
        if (!ar.number("EditorBulkDataFlags", flags) || (flags & ~(uncompressed | registered | trailer)) ||
            !ar.id("BulkDataId", guid) || !ar.id("PayloadContentId", ref.hash, 20) || !ar.number("PayloadSize", ref.size) ||
            (ref.hash.find_first_not_of('0') == std::string::npos) != (ref.size == 0) ||
            (ref.size && guid.find_first_not_of('0') == std::string::npos)) return false;
        if (flags & trailer) {
            ref.storage = Storage::Trailer;
            if (ref.size && ctx.package && std::ranges::count(ctx.package->payload_ids, ref.hash) != 1) return false;
        } else {
            ref.storage = Storage::Absolute;
            if (!ar.number("OffsetInFile", ref.offset)) return false;
        }
    }
    return ar.id("CompressedDataGuid", guid);
}

bool decode(Input bytes, size_t& pos, Context ctx, std::string& value) {
    if (pos > bytes.size()) return false;
    Reader ar{bytes.subspan(pos)};
    Reference ref;
    if (!wave(ar, ctx, ref) || !ar.bytes.empty()) return false;
    value = ar.text + " }";
    pos = bytes.size();
    return true;
}

bool encode(const Model& model, u32 id, Context ctx, Output& out) {
    if (!id || id >= model.values.size() || model.values[id].kind != ValueKind::Container) return false;
    const auto body = model.values[id].payload;
    if (!body || body >= model.containers.size() || model.containers[body].kind != ContainerKind::Brace) return false;
    Writer ar{model, model.container_entries(u32(body)), {}};
    Reference ref;
    if (!wave(ar, ctx, ref) || !ar.fields.empty()) return false;
    if (ctx.current_export) {
        Input original = ctx.current_export->raw_tail;
        if (ctx.package) {
            TaggedPropertyBlock block;
            std::string error;
            if (!read_export_properties(*ctx.package, *ctx.current_export, ctx.current_export->raw_tail, block, original, error) ||
                !skip_object_guid(original)) return false;
        }
        if (!std::ranges::equal(original, ar.bytes)) return false;
    }
    out.insert(out.end(), ar.bytes.begin(), ar.bytes.end());
    return true;
}

}

bool sound_tail_allows_relocation(Input payload, Context ctx, const RealPackageLayout* layout, size_t file_size) {
    Reader ar{payload};
    Reference ref;
    if (!wave(ar, ctx, ref) || !ar.bytes.empty() || ref.storage == Storage::Absolute) return false;
    if (!layout) return !file_size;
    if (ref.storage == Storage::Trailer) return bulk_range::local(*layout, ref.hash, ref.size, file_size);
    return bulk_range::relative(*layout, ref.offset, ref.size, file_size);
}

void register_sound_codecs(CodecRegistry& registry) {
    CodecCustomHook hook;
    hook.decode_vsl = decode;
    hook.encode_value = encode;
    hook.rewrite = [](const Model&, u32, Context, Input, Output&) { return false; };
    registry.register_custom_hook("ue.sound_wave_source", std::move(hook));
}

}
