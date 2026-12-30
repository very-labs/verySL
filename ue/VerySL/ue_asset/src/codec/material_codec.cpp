#include "vsl/ext/ue_asset/material_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

constexpr u32 cooked_filtered_or_unversioned = 0x80002200u;
constexpr i32 material_saved_cache = 36;
constexpr i32 interface_saved_cache = 14;
constexpr i32 nanite_force_usage = 47;

enum class Word { Cache, ResourceCount, LegacyCache, ForceNanite };

std::string_view name(Word word) {
    switch (word) {
    case Word::Cache: return "bSavedCachedExpressionData";
    case Word::ResourceCount: return "NumResourcesToSave";
    case Word::LegacyCache: return "bLocalSavedCachedExpressionData_DEPRECATED";
    case Word::ForceNanite: return "bForceNaniteUsage";
    }
    return {};
}

bool version(const CodecVersionContext& ctx, std::string_view stream, i32 latest, i32& value) {
    const auto key = resolve_custom_version_key(stream);
    value = -1;
    for (const auto& v : *ctx.custom_versions) {
        if (v.key != key) continue;
        if (value != -1 || v.version < 0 || v.version > latest) return false;
        value = v.version;
    }
    return true;
}

template<class Visit>
bool layout(const CodecVersionContext& ctx, bool editor, Visit visit) {
    if (!ctx.custom_versions || (ctx.flags & cooked_filtered_or_unversioned)) return false;
    i32 main, release, rendering;
    if (!version(ctx, "UE5MainStream", 123, main) || !version(ctx, "UE5ReleaseStream", 68, release) ||
        !version(ctx, "RenderingObject", 49, rendering)) return false;
    if (ctx.ue5_ver == 0) {
        if (editor || ctx.legacy_ver != -7 || ctx.ue4_ver < 511 || ctx.ue4_ver > 522 ||
            rendering < 13 || rendering > 45 || main > 54 || release != -1) return false;
    } else {
        if (ctx.ue4_ver != 522 || ctx.ue5_ver < 1000 || ctx.ue5_ver > 1018 ||
            ctx.legacy_ver != (ctx.ue5_ver < 1016 ? -8 : -9) || main < 54 || rendering < 45 ||
            (ctx.ue5_ver >= 1003 && release < interface_saved_cache)) return false;
    }
    if (editor) return ctx.ue5_ver >= 1006 && visit(Word::Cache);
    if (release >= interface_saved_cache && !visit(Word::Cache)) return false;
    if (!visit(Word::ResourceCount)) return false;
    if (main >= material_saved_cache && release < interface_saved_cache && !visit(Word::LegacyCache)) return false;
    return rendering < nanite_force_usage || visit(Word::ForceNanite);
}

CodecCustomHook material_hook(bool editor) {
    CodecCustomHook hook;
    hook.decode_vsl = [editor](std::span<const u8> bytes, size_t& pos, const CodecVersionContext& ctx, std::string& text) {
        text = "{ ";
        const bool ok = layout(ctx, editor, [&](Word word) {
            if (pos > bytes.size() || bytes.size() - pos < 4 ||
                !std::ranges::all_of(bytes.subspan(pos, 4), [](u8 b) { return b == 0; })) return false;
            pos += 4;
            if (text.size() > 2) text += ", ";
            text += name(word);
            text += word == Word::ResourceCount ? " = 0" : " = false";
            return true;
        });
        text += " }";
        return ok;
    };
    hook.encode_value = [editor](const Model& m, u32 id, const CodecVersionContext& ctx, std::vector<u8>& out) {
        const auto& v = m.values[id];
        if (v.kind != ValueKind::Container || !v.payload || v.payload >= m.containers.size() ||
            m.containers[v.payload].kind != ContainerKind::Brace) return false;
        const auto entries = m.container_entries(u32(v.payload));
        size_t i = 0;
        return layout(ctx, editor, [&](Word word) {
            if (i >= entries.size()) return false;
            const auto& e = m.entries[entries[i++]];
            if (!e.head || m.format_ref(e.head) != name(word) || !e.tail || m.tails[e.tail].kind != TailKind::Bind)
                return false;
            const auto value = m.tails[e.tail].a;
            if (!value || value >= m.values.size()) return false;
            const auto& field = m.values[value];
            if (word == Word::ResourceCount) {
                if (field.kind != ValueKind::Int || field.payload != 0) return false;
            } else if (field.kind != ValueKind::Ref || m.format_ref(u32(field.payload)) != "false") return false;
            out.insert(out.end(), 4, u8{0});
            return true;
        }) && i == entries.size();
    };
    return hook;
}

}  // namespace

void register_material_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.material_resources", material_hook(false));
    registry.register_custom_hook("ue.material_editor_cache", material_hook(true));
}

}  // namespace vsl::ext::ue_asset
