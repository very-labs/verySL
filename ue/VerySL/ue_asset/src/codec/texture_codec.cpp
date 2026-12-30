#include "vsl/ext/ue_asset/texture_codec.hpp"
#include "bulk_range.hpp"
#include "vsl/ext/ue_asset/package.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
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
static_assert(std::endian::native == std::endian::little);

struct Reader {
    Input bytes;
    std::string text = "{ bCooked = false";

    template<class T>
    bool number(const char* key, T& value) {
        if (bytes.size() < sizeof(T)) return false;
        std::memcpy(&value, bytes.data(), sizeof(T));
        bytes = bytes.subspan(sizeof(T));
        text += std::string(", ") + key + " = " + std::to_string(value);
        return true;
    }

    bool identifiers(std::string& hash_text) {
        if (bytes.size() < 36) return false;
        const auto guid = bytes.first(16), hash = bytes.subspan(16, 20);
        hash_text = bytes_to_hex(hash);
        text += ", BulkDataId = \"" + format_ue_guid_from_disk(guid) +
                "\", PayloadContentId = \"" + hash_text + "\"";
        bytes = bytes.subspan(36);
        return true;
    }
};

struct Writer {
    const Model& model;
    std::unordered_map<std::string, const ValueRec*> fields;
    Output bytes;

    const ValueRec* pop(const char* name) {
        auto field = fields.extract(name);
        return field.empty() ? nullptr : field.mapped();
    }

    bool load(u32 id) {
        if (!id || id >= model.values.size() || model.values[id].kind != ValueKind::Container) return false;
        const auto body = model.values[id].payload;
        if (!body || body >= model.containers.size() || model.containers[body].kind != ContainerKind::Brace) return false;
        for (auto item : model.container_entries(u32(body))) {
            const auto& e = model.entries[item];
            if (!e.head || !e.tail || model.tails[e.tail].kind != TailKind::Bind) return false;
            const auto vid = model.tails[e.tail].a;
            if (!vid || vid >= model.values.size() || !fields.emplace(model.format_ref(e.head), &model.values[vid]).second)
                return false;
        }
        const auto* cooked = pop("bCooked");
        return cooked && cooked->kind == ValueKind::Ref && model.format_ref(u32(cooked->payload)) == "false";
    }

    template<class T>
    bool number(const char* key, T& value) {
        const auto* v = pop(key);
        if (!v || v->kind != ValueKind::Int || v->payload > u64(std::numeric_limits<T>::max())) return false;
        value = T(v->payload);
        const auto pos = bytes.size();
        bytes.resize(pos + sizeof(T));
        std::memcpy(bytes.data() + pos, &value, sizeof(T));
        return true;
    }

    bool identifiers(std::string& content_id) {
        const auto* id = pop("BulkDataId");
        const auto* content = pop("PayloadContentId");
        if (!id || !content || id->kind != ValueKind::String || content->kind != ValueKind::String) return false;
        const auto guid_text = model.str(u32(id->payload)), hash_text = model.str(u32(content->payload));
        std::array<u8, 16> guid;
        Output hash;
        if (guid_text.size() != 32 || !parse_ue_guid_to_disk(guid_text, guid) || format_ue_guid_from_disk(guid) != guid_text ||
            hash_text.size() != 40 || !hex_to_bytes(hash_text, hash) || bytes_to_hex(hash) != hash_text) return false;
        bytes.insert(bytes.end(), guid.begin(), guid.end());
        bytes.insert(bytes.end(), hash.begin(), hash.end());
        content_id = hash_text;
        return true;
    }
};

template<class T, class Archive>
bool legacy_source(Archive& ar, bool compressed, const RealPackageLayout* layout) {
    T elements, size;
    i64 offset;
    return ar.number("ElementCount", elements) && elements >= 0 && ar.number("SizeOnDisk", size) && size >= 0 &&
           (compressed ? (elements == 0) == (size == 0) : elements == size) &&
           ar.number("BulkDataOffsetInFile", offset) && offset >= 0 && offset <= std::numeric_limits<i64>::max() - size &&
           (!layout || bulk_range::relative(*layout, offset, size));
}

enum class Storage { Invalid, Relative, Trailer, Absolute };

template<class Archive>
Storage source(Archive& ar, Context ctx, const RealPackageLayout* layout = nullptr) {
    constexpr i32 texture_source_virtualization = 42;
    constexpr u32 at_end = 1, zlib = 2, wide = 1 << 13;
    constexpr u32 registered = 1 << 6, trailer = 1 << 9, no_compression = 1 << 4;
    if (ctx.ue4_ver < 449) return Storage::Invalid;
    u32 flags;
    if (ctx.custom_version("UE5MainStream") < texture_source_virtualization) {
        if (!ar.number("BulkDataFlags", flags) || !(flags & at_end) || (flags & ~(at_end | zlib | wide)))
            return Storage::Invalid;
        const bool valid = flags & wide ? legacy_source<i64>(ar, flags & zlib, layout) : legacy_source<i32>(ar, flags & zlib, layout);
        return valid ? Storage::Relative : Storage::Invalid;
    }
    i64 size, offset;
    std::string hash;
    if (!ar.number("EditorBulkDataFlags", flags) || (flags & ~(registered | trailer | no_compression)) ||
        !ar.identifiers(hash) || !ar.number("PayloadSize", size) || size < 0) return Storage::Invalid;
    if (flags & trailer) {
        if (size && layout && !bulk_range::local(*layout, hash, size)) return Storage::Invalid;
        return Storage::Trailer;
    }
    return ar.number("OffsetInFile", offset) && offset >= 0 ? Storage::Absolute : Storage::Invalid;
}

Storage read_texture(Input tail, Context ctx, std::string* text, const RealPackageLayout* layout = nullptr) {
    // Both FStripDataFlags pairs and the trailing Bool32 must indicate an unstripped editor export.
    if (tail.size() < 8 || tail[0] || tail[1] || !std::ranges::all_of(tail.last(6), [](u8 b) { return b == 0; }))
        return Storage::Invalid;
    Reader ar{tail.subspan(2, tail.size() - 8)};
    const auto storage = source(ar, ctx, layout);
    if (storage == Storage::Invalid || !ar.bytes.empty()) return Storage::Invalid;
    if (text) *text = ar.text + " }";
    return storage;
}

bool decode(Input bytes, size_t& pos, Context ctx, std::string& text) {
    if (pos > bytes.size() || read_texture(bytes.subspan(pos), ctx, &text) == Storage::Invalid) return false;
    pos = bytes.size();
    return true;
}

bool encode(const Model& model, u32 id, Context ctx, Output& out) {
    Writer ar{model, {}, {0, 0}};
    if (!ar.load(id) || source(ar, ctx) == Storage::Invalid || !ar.fields.empty()) return false;
    ar.bytes.resize(ar.bytes.size() + 6);
    if (ctx.current_export) {
        const Input original = ctx.current_export->raw_tail;
        if (original.size() < ar.bytes.size() || !std::ranges::equal(original.last(ar.bytes.size()), ar.bytes)) return false;
    }
    out.insert(out.end(), ar.bytes.begin(), ar.bytes.end());
    return true;
}

}

bool texture_tail_allows_relocation(std::span<const u8> payload, const CodecVersionContext& ctx, const RealPackageLayout* layout) {
    const auto storage = read_texture(payload, ctx, nullptr, layout);
    return storage == Storage::Relative || storage == Storage::Trailer;
}

bool absolute_texture_source(Input tail, Context ctx) {
    return tail.size() == 64 && read_texture(tail, ctx, nullptr) == Storage::Absolute;
}

void register_texture_codecs(CodecRegistry& registry) {
    CodecCustomHook hook;
    hook.decode_vsl = decode;
    hook.encode_value = encode;
    hook.rewrite = [](const Model&, u32, Context, Input, Output&) { return false; };
    registry.register_custom_hook("ue.texture_source", std::move(hook));
}

}
