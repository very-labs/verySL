#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/actor_codec.hpp"
#include "vsl/ext/ue_asset/effect_codec.hpp"
#include "vsl/ext/ue_asset/function_codec.hpp"
#include "vsl/ext/ue_asset/generated_class_codec.hpp"
#include "vsl/ext/ue_asset/import_codec.hpp"
#include "vsl/ext/ue_asset/landscape_codec.hpp"
#include "vsl/ext/ue_asset/material_codec.hpp"
#include "vsl/ext/ue_asset/mesh_codec.hpp"
#include "vsl/ext/ue_asset/pcg_data_codec.hpp"
#include "vsl/ext/ue_asset/physics_codec.hpp"
#include "vsl/ext/ue_asset/sound_codec.hpp"
#include "vsl/ext/ue_asset/texture_codec.hpp"
#include "vsl/ext/ue_asset/texture_graph_codec.hpp"
#include "vsl/ext/ue_asset/world_codec.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace vsl::ext::ue_asset {
namespace {

using Input = std::span<const u8>;
using Output = std::vector<u8>;

template<class T>
bool take(Input bytes, size_t& pos, T& value) {
    static_assert(std::endian::native == std::endian::little);
    if (pos > bytes.size() || bytes.size() - pos < sizeof(T)) return false;
    std::memcpy(&value, bytes.data() + pos, sizeof(T));
    pos += sizeof(T);
    return true;
}

template<class T>
void append(Output& bytes, T value) {
    auto start = bytes.size();
    bytes.resize(start + sizeof(T));
    std::memcpy(bytes.data() + start, &value, sizeof(T));
}

std::string number(float value) {
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), double(value));
    std::string text(buffer, result.ptr);
    if (text.find_first_of(".eE") == std::string::npos) text += ".0";
    return text;
}

bool real(const ValueRec* value, float& out) {
    if (!value || (value->kind != ValueKind::Float && value->kind != ValueKind::Int)) return false;
    const double d = value->kind == ValueKind::Float ? std::bit_cast<double>(value->payload) : double(i64(value->payload));
    if (!std::isfinite(d) || std::abs(d) > std::numeric_limits<float>::max()) return false;
    out = float(d);
    return true;
}

struct Object {
    const Model& model;
    std::unordered_map<std::string, const ValueRec*> members;
    bool valid = false;

    Object(const Model& m, u32 id) : model(m) {
        if (!id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return;
        const auto body = u32(m.values[id].payload);
        if (!body || body >= m.containers.size() || m.containers[body].kind != ContainerKind::Brace) return;
        for (auto item : m.container_entries(body)) {
            const auto& e = m.entries[item];
            if (!e.head || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return;
            const auto vid = m.tails[e.tail].a;
            if (!vid || vid >= m.values.size() || !members.emplace(m.format_ref(e.head), &m.values[vid]).second) return;
        }
        valid = true;
    }
    const ValueRec* pop(const char* key) {
        auto node = members.extract(key);
        return node.empty() ? nullptr : node.mapped();
    }
    bool boolean(const char* key, bool& flag) {
        const auto* v = pop(key);
        if (!v || v->kind != ValueKind::Ref) return false;
        auto name = model.format_ref(u32(v->payload));
        flag = name == "true";
        return flag || name == "false";
    }
    bool done() const { return valid && members.empty(); }
};

bool read_subuv(Input bytes, size_t& p, const CodecVersionContext&, std::string& text) {
    u32 cooked;
    if (!take(bytes, p, cooked) || cooked > 1) return false;
    if (!cooked) { text = "{ bCooked = false }"; return true; }
    i32 n;
    if (!take(bytes, p, n) || n < 0 || size_t(n) > (bytes.size() - p) / 8) return false;
    text = "{ bCooked = true, BoundingGeometry = [";
    for (i32 i = 0; i < n; ++i) {
        float x, y;
        if (!take(bytes, p, x) || !take(bytes, p, y) || !std::isfinite(x) || !std::isfinite(y)) return false;
        if (i) text += ", ";
        text += "{ X = " + number(x) + ", Y = " + number(y) + " }";
    }
    text += "] }";
    return true;
}

bool write_subuv(const Model& m, u32 id, const CodecVersionContext&, Output& out) {
    Object fields(m, id);
    bool cooked;
    if (!fields.boolean("bCooked", cooked)) return false;
    append(out, u32(cooked));
    if (!cooked) return fields.done();
    auto* geometry = fields.pop("BoundingGeometry");
    if (!fields.done() || !geometry || geometry->kind != ValueKind::Container ||
        !geometry->payload || geometry->payload >= m.containers.size() ||
        m.containers[geometry->payload].kind != ContainerKind::Bracket) return false;
    auto vertices = m.container_entries(u32(geometry->payload));
    if (vertices.size() > size_t(INT32_MAX)) return false;
    append(out, i32(vertices.size()));
    for (auto item : vertices) {
        if (m.entries[item].head) return false;
        Object vertex(m, m.value_of_entry(item));
        float x, y;
        if (!real(vertex.pop("X"), x) || !real(vertex.pop("Y"), y) || !vertex.done()) return false;
        append(out, x);
        append(out, y);
    }
    return true;
}

struct MaterialReader {
    Input bytes;
    size_t& pos;
    std::string& text;

    void field(const char* name, std::string_view value) {
        text += text.empty() ? "{ " : ", ";
        text += name;
        text += " = ";
        text += value;
    }
    bool flag(const char* name, bool& value) {
        u32 word;
        if (!take(bytes, pos, word) || word > 1) return false;
        value = word != 0;
        field(name, value ? "true" : "false");
        return true;
    }
    bool zero(const char* name) {
        i32 count;
        if (!take(bytes, pos, count) || count != 0) return false;
        field(name, "0");
        return true;
    }
    bool byte(const char* name) {
        u8 value;
        if (!take(bytes, pos, value)) return false;
        field(name, std::to_string(value));
        return true;
    }
    bool scalar(const char* name) {
        float value;
        if (!take(bytes, pos, value) || !std::isfinite(value)) return false;
        field(name, number(value));
        return true;
    }
    bool resources(bool legacy) const {
        const auto length = bytes.size() - pos;
        if (!legacy) return length != 0;
        // Standalone legacy tails contain two Bool32s and optionally 26 bytes of overrides.
        return length != 8 && length != 34;
    }
    bool finish() {
        if (text.empty()) return false;
        text += " }";
        return true;
    }
};

struct MaterialWriter {
    Object fields;
    Output& out;

    bool flag(const char* name, bool& value) {
        if (!fields.boolean(name, value)) return false;
        append(out, u32(value));
        return true;
    }
    bool zero(const char* name) {
        auto* v = fields.pop(name);
        if (!v || v->kind != ValueKind::Int || v->payload != 0) return false;
        append(out, i32(0));
        return true;
    }
    bool byte(const char* name) {
        auto* v = fields.pop(name);
        if (!v || v->kind != ValueKind::Int || v->payload > 255) return false;
        append(out, u8(v->payload));
        return true;
    }
    bool scalar(const char* name) {
        float value;
        if (!real(fields.pop(name), value)) return false;
        append(out, value);
        return true;
    }
    bool resources(bool) const { return fields.members.contains("NumResourcesToSave"); }
    bool finish() const { return fields.done(); }
};

template<class Archive>
bool material(Archive ar, const CodecVersionContext& ctx) {
    const auto main = ctx.custom_version("UE5MainStream");
    const auto release = ctx.custom_version("UE5ReleaseStream");
    const bool legacy = ctx.ue4_ver < 382;
    if (ctx.ue4_ver < 379) return false;
    bool value;
    if (release >= 14 && (!ar.flag("bSavedCachedExpressionData", value) || value)) return false;
    if (main >= 36 && (!ar.flag("bSavedCachedData", value) || value)) return false;
    const bool has_resources = ctx.static_permutation.value_or(ar.resources(legacy));
    if (has_resources) {
        if (ctx.custom_version("RenderingObject") < 21) {
            if (!ar.zero("StaticSwitchParameterCount") || !ar.zero("StaticComponentMaskParameterCount") ||
                !ar.zero("TerrainLayerWeightParameterCount")) return false;
            if (ctx.custom_version("ReleaseObject") >= 11 && release < 13 && !ar.zero("MaterialLayersParameterCount")) return false;
        }
        if (!ar.zero("NumResourcesToSave")) return false;
    }
    if (legacy) {
        if (!ar.flag("bOverrideBaseProperties", value) || !ar.flag("bHasPropertyOverrides", value)) return false;
        if (value && (!ar.flag("bOverride_OpacityMaskClipValue", value) || !ar.scalar("OpacityMaskClipValue") ||
                      !ar.flag("bOverride_BlendMode", value) || !ar.byte("BlendMode") ||
                      !ar.flag("bOverride_ShadingModel", value) || !ar.byte("ShadingModel") ||
                      !ar.flag("bOverride_TwoSided", value) || !ar.flag("TwoSided", value))) return false;
        if (main >= 99) return false;
    }
    return ar.finish();
}

}  // namespace

CodecRegistry::CodecRegistry() {
    register_world_codecs(*this);
    register_effect_codecs(*this);
    register_texture_graph_codecs(*this);
    register_texture_codecs(*this);
    register_actor_codecs(*this);
    register_function_codecs(*this);
    register_generated_class_codecs(*this);
    register_import_codecs(*this);
    register_landscape_codecs(*this);
    register_material_codecs(*this);
    register_mesh_codecs(*this);
    register_pcg_data_codecs(*this);
    register_physics_codecs(*this);
    register_sound_codecs(*this);
    CodecCustomHook subuv;
    subuv.decode_vsl = read_subuv;
    subuv.encode_value = write_subuv;
    subuv.rewrite = [](const Model& m, u32 id, const CodecVersionContext& ctx, Input original, Output& out) {
        const auto start = out.size();
        return write_subuv(m, id, ctx, out) && out.size() - start == original.size();
    };
    register_custom_hook("ue.subuv_geometry", std::move(subuv));

    CodecCustomHook resources;
    resources.decode_vsl = [](Input bytes, size_t& pos, const CodecVersionContext& ctx, std::string& text) {
        return material(MaterialReader{bytes, pos, text}, ctx);
    };
    resources.encode_value = [](const Model& m, u32 id, const CodecVersionContext& ctx, Output& out) {
        return material(MaterialWriter{Object(m, id), out}, ctx);
    };
    resources.rewrite = [](const Model& m, u32 id, const CodecVersionContext& ctx, Input original, Output& out) {
        const auto start = out.size();
        return material(MaterialWriter{Object(m, id), out}, ctx) && out.size() - start == original.size();
    };
    register_custom_hook("ue.material_instance_resources", std::move(resources));
}

}  // namespace vsl::ext::ue_asset
