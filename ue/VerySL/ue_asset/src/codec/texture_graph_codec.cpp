#include "vsl/ext/ue_asset/texture_graph_codec.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "../vsl_string.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
constexpr std::string_view tg_version = "84F72F2E4181C25526721CB537DFB222";

u32 word(std::span<const u8> bytes) {
    return u32(bytes[0]) | u32(bytes[1]) << 8 | u32(bytes[2]) << 16 | u32(bytes[3]) << 24;
}

const TaggedProperty* field(const TaggedPropertyBlock& tags, std::string_view key, std::string_view type) {
    const TaggedProperty* found = nullptr;
    for (const auto& prop : tags.props) {
        if (prop.name != key) continue;
        if (found || prop.array_index || prop.type_display != type) return nullptr;
        found = &prop;
    }
    return found;
}

std::string_view pin_type(const CodecVersionContext& ctx) {
    if (!ctx.package || !ctx.current_export) return {};
    const auto& pkg = *ctx.package;
    const auto& exp = *ctx.current_export;
    TaggedPropertyBlock tags, arg, access;
    std::span<const u8> tail;
    std::string error;
    if (!read_export_properties(pkg, exp, exp.raw_tail, tags, tail, error)) return {};
    auto unpack = [&](const TaggedProperty* p, TaggedPropertyBlock& block) {
        return p && decode_struct_fields(pkg, p->raw_value, block, error) && block.bytes_consumed == p->raw_value.size();
    };
    if (!unpack(field(tags, "Argument", "StructProperty(TG_Argument(/Script/TextureGraph))"), arg) ||
        !unpack(field(arg, "ArgumentType", "StructProperty(TG_ArgumentType(/Script/TextureGraph))"), access)) return {};
    const auto* flags = field(access, "Flags", "UInt32Property");
    const auto* type = field(arg, "CPPTypeName", "NameProperty");
    constexpr u32 private_flag = 8, persistent = 16;
    if (!flags || flags->raw_value.size() != 4 || (word(flags->raw_value) & (private_flag | persistent)) != persistent ||
        !type || type->raw_value.size() != 8 || word(std::span(type->raw_value).subspan(4))) return {};
    const auto index = word(type->raw_value);
    if (index >= pkg.names.size()) return {};
    return pkg.names[index];
}

enum class Kind { Real, Boolean, Signed, Unsigned, Name, Number, SoftPath, EmptySubPath };
struct Field { const char* key; Kind kind; };

std::span<const Field> layout(std::string_view type, const CodecVersionContext& ctx) {
    using enum Kind;
    static constexpr Field scalar[] = {{"Value", Real}}, boolean[] = {{"Value", Boolean}};
    static constexpr Field integer[] = {{"Value", Signed}}, natural[] = {{"Value", Unsigned}};
    static constexpr Field color[] = {{"R", Real}, {"G", Real}, {"B", Real}, {"A", Real}};
    static constexpr Field vector[] = {{"X", Real}, {"Y", Real}, {"Z", Real}, {"W", Real}};
    static constexpr Field texture[] = {{"PackageName", Name}, {"PackageNumber", Number},
                                        {"AssetName", Name}, {"AssetNumber", Number}, {"SubPath", EmptySubPath}};
    static constexpr Field material[] = {{"AssetPath", SoftPath}};
    if (type == "float") return scalar;
    if (type == "bool") return boolean;
    if (type == "int32") return integer;
    if (type == "uint32") return natural;
    if (type == "FLinearColor") return color;
    if (type == "FVector4f") return vector;
    if (type == "FVector2f") return {vector, 2};
    if (!ctx.package || ctx.ue5_ver < 1008) return {};
    if (type == "FTG_Material") return material;
    if (type == "TObjectPtr<UTexture>" || (type == "FTG_Texture" && ctx.custom_version(tg_version) >= 1)) return texture;
    return {};
}

bool decode(std::span<const u8> bytes, size_t& pos, const CodecVersionContext& ctx, std::string& out) {
    const auto type = pin_type(ctx);
    const auto fields = layout(type, ctx);
    if (fields.empty() || pos > bytes.size() || bytes.size() - pos != fields.size() * 4) return false;
    std::string text = "{ CPPTypeName = " + escape_vsl_str(type);
    for (auto [key, kind] : fields) {
        const auto n = word(bytes.subspan(pos));
        pos += 4;
        text += ", ";
        text += key;
        text += " = ";
        if (kind == Kind::Real) {
            const auto f = std::bit_cast<float>(n);
            if (!std::isfinite(f)) return false;
            // The numeric model normalizes signed zero.
            if (f == 0 && std::signbit(f)) {
                text += "\"-0.0\"";
                continue;
            }
            char buf[48];
            const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), double(f), std::chars_format::scientific);
            if (ec != std::errc{}) return false;
            text.append(buf, end);
        } else if (kind == Kind::Boolean) {
            if (n > 1) return false;
            text += n ? "true" : "false";
        } else if (kind == Kind::Name || kind == Kind::SoftPath) {
            const auto& table = kind == Kind::Name ? ctx.package->names : ctx.package->soft_object_paths;
            if (n >= table.size()) return false;
            text += escape_vsl_str(table[n]) + ", " + key + "Index = " + std::to_string(n);
        } else if (kind == Kind::EmptySubPath) {
            if (n) return false;
            text += "\"\"";
        } else {
            if (kind == Kind::Number && n > INT32_MAX) return false;
            text += kind == Kind::Signed ? std::to_string(std::bit_cast<i32>(n)) : std::to_string(n);
        }
    }
    out = text + " }";
    return true;
}

bool encode(const Model& m, u32 id, const CodecVersionContext& ctx, std::vector<u8>& out) {
    const auto& value = m.values[id];
    if (value.kind != ValueKind::Container || !value.payload || value.payload >= m.containers.size() ||
        m.containers[value.payload].kind != ContainerKind::Brace) return false;
    auto entries = m.container_entries(static_cast<u32>(value.payload));
    auto next = [&](std::string_view key) -> const ValueRec* {
        if (entries.empty()) return nullptr;
        const auto eid = entries.front();
        entries = entries.subspan(1);
        const auto& e = m.entries[eid];
        const auto v = m.value_of_entry(eid);
        if (!e.head || m.format_ref(e.head) != key || !v || v >= m.values.size()) return nullptr;
        return &m.values[v];
    };
    const auto* tag = next("CPPTypeName");
    if (!tag || tag->kind != ValueKind::String) return false;
    const auto type = m.str(static_cast<u32>(tag->payload));
    const auto fields = layout(type, ctx);
    if (fields.empty() || (ctx.current_export && pin_type(ctx) != type)) return false;
    for (auto [key, kind] : fields) {
        const auto* v = next(key);
        if (!v) return false;
        u32 n = 0;
        if (kind == Kind::Real && v->kind == ValueKind::String && m.str(static_cast<u32>(v->payload)) == "-0.0") {
            n = std::bit_cast<u32>(-0.0f);
        } else if (kind == Kind::Real) {
            if (v->kind != ValueKind::Float && v->kind != ValueKind::Int) return false;
            const double d = v->kind == ValueKind::Float ? std::bit_cast<double>(v->payload) : double(i64(v->payload));
            if (!std::isfinite(d) || std::abs(d) > std::numeric_limits<float>::max()) return false;
            n = std::bit_cast<u32>(float(d));
        } else if (kind == Kind::Boolean) {
            if (v->kind != ValueKind::Ref) return false;
            const auto ref = m.format_ref(static_cast<u32>(v->payload));
            if (ref != "true" && ref != "false") return false;
            n = ref == "true";
        } else if (kind == Kind::Name || kind == Kind::SoftPath) {
            const auto* index = next(std::string(key) + "Index");
            const auto& table = kind == Kind::Name ? ctx.package->names : ctx.package->soft_object_paths;
            if (v->kind != ValueKind::String || !index || index->kind != ValueKind::Int || index->payload >= table.size() ||
                table[index->payload] != m.str(static_cast<u32>(v->payload))) return false;
            n = static_cast<u32>(index->payload);
        } else if (kind == Kind::EmptySubPath) {
            if (v->kind != ValueKind::String || !m.str(static_cast<u32>(v->payload)).empty()) return false;
        } else {
            if (v->kind != ValueKind::Int) return false;
            const i64 number = static_cast<i64>(v->payload);
            if (number < (kind == Kind::Signed ? INT32_MIN : 0) ||
                number > (kind == Kind::Unsigned ? i64(UINT32_MAX) : INT32_MAX)) return false;
            n = static_cast<u32>(number);
        }
        for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(n >> shift));
    }
    return entries.empty();
}
}

void register_texture_graph_codecs(CodecRegistry& registry) {
    CodecCustomHook hook;
    hook.decode_vsl = decode;
    hook.encode_value = encode;
    hook.rewrite = [](const Model&, u32, const CodecVersionContext&, std::span<const u8>, std::vector<u8>&) { return false; };
    registry.register_custom_hook("ue.texture_graph.self_var", std::move(hook));
}
}
