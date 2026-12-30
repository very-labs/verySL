#include "vsl/ext/ue_asset/effect_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl_string.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
using Bytes = std::span<const u8>;

struct Reader {
    Bytes bytes;

    bool word(u32& value) {
        if (bytes.size() < 4) return false;
        value = u32(bytes[0]) | (u32(bytes[1]) << 8) | (u32(bytes[2]) << 16) | (u32(bytes[3]) << 24);
        bytes = bytes.subspan(4);
        return true;
    }

    bool guid(std::string& id) {
        constexpr char digits[] = "0123456789ABCDEF";
        id.clear();
        for (unsigned i = 0; i < 4; ++i) {
            u32 value;
            if (!word(value)) return false;
            for (int shift = 28; shift >= 0; shift -= 4) id += digits[(value >> shift) & 15];
        }
        return id.find_first_not_of('0') != std::string::npos;
    }

    bool name(const PackageData& pkg, std::string& out) {
        u32 index, number;
        if (!word(index) || !word(number) || index >= pkg.names.size() || number > INT32_MAX) return false;
        const auto& base = pkg.names[index];
        if (base.empty() || base.size() > 4096) return false;
        out += "{ Index = " + std::to_string(index) + ", Number = " + std::to_string(number) +
               ", Base = " + escape_vsl_str(base) + " }";
        return true;
    }

    bool identity(const PackageData& pkg, std::string& id, std::string& out) {
        if (!guid(id)) return false;
        out += "{ Guid = \"" + id + "\", Type = ";
        if (!name(pkg, out)) return false;
        out += ", Name = ";
        return name(pkg, out);
    }

    bool flag(std::string& out) {
        u32 bit;
        if (!word(bit) || bit > 1) return false;
        out += bit ? "true" : "false";
        return true;
    }
};

std::span<const u32> entries(const Model& m, u32 value, ContainerKind kind) {
    if (!value || value >= m.values.size() || m.values[value].kind != ValueKind::Container) return {};
    const auto body = m.values[value].payload;
    if (!body || body >= m.containers.size() || m.containers[body].kind != kind) return {};
    return m.container_entries(static_cast<u32>(body));
}

u32 member(const Model& m, u32 value, std::string_view key) {
    for (auto entry : entries(m, value, ContainerKind::Brace)) {
        const auto head = m.entries[entry].head;
        if (head && m.format_ref(head) == key) return m.value_of_entry(entry);
    }
    return 0;
}

struct GraphPatch {
    const Model& model;
    std::span<const u32> nodes;
    std::vector<u8>& candidate;

    bool apply(const PackageData& pkg, size_t index, size_t offset, const TaggedPropertyBlock& block) const {
        if (index >= nodes.size() || offset > candidate.size() || block.bytes_consumed > candidate.size() - offset)
            return false;
        auto node = model.value_of_entry(nodes[index]);
        const auto fields = entries(model, member(model, node, "Properties"), ContainerKind::Bracket);
        if (fields.size() != block.props.size()) return false;
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto& prop = block.props[i];
            if (prop.type_display != "IntProperty" && prop.type_display != "FloatProperty" &&
                prop.type_display != "DoubleProperty") continue;
            if (prop.opaque_value || !prop.has_size_field || !prop.is_in_place_patchable || (prop.flags & 0x20) ||
                prop.value_offset > block.bytes_consumed || prop.value_size > block.bytes_consumed - prop.value_offset)
                continue;
            auto id = member(model, model.value_of_entry(fields[i]), "Value");
            if (!id) continue;
            auto parsed = text::parse_text("Value = " + prop.vsl_value + "\n");
            const auto& old = parsed.model;
            if (parsed.diags.has_errors() || old.root_entries.size() != 1) return false;
            const auto before = old.value_of_entry(old.root_entries.front());
            if (!before) return false;
            if (hash_value(old, before) == hash_value(model, id)) continue;
            std::vector<u8> encoded;
            std::string error;
            if (!encode_field_value(pkg, prop, model, id, encoded, error) || encoded.size() != prop.value_size) return false;
            std::copy(encoded.begin(), encoded.end(), candidate.begin() + offset + prop.value_offset);
        }
        return true;
    }
};

struct Graph {
    const PackageData& pkg;
    const i32 branch;
    std::unordered_set<std::string> nodes;
    struct Port { std::string node; bool input; bool connected = false; };
    std::unordered_map<std::string, Port> ports;
    std::string text;
    const GraphPatch* patch = nullptr;
    static constexpr size_t max_projection = 8 * 1024 * 1024;

    bool pins(Reader& ar, const std::string& node, bool input) {
        u32 count;
        if (!ar.word(count) || count > ar.bytes.size() / 32) return false;
        text += input ? ", Inputs = [" : ", Outputs = [";
        for (u32 i = 0; i < count; ++i) {
            if (i) text += ", ";
            std::string id;
            if (text.size() > max_projection || !ar.identity(pkg, id, text) ||
                !ports.emplace(id, Port{node, input}).second) return false;
            if (branch >= 142) {
                text += ", AnyType = ";
                if (!ar.flag(text)) return false;
            }
            if (branch >= 154) {
                text += ", Hidden = ";
                if (!ar.flag(text)) return false;
            }
            text += " }";
        }
        text += "]";
        return true;
    }

    bool node(Reader& ar, size_t index) {
        std::string id, error;
        u32 size, high;
        if (!ar.identity(pkg, id, text) || !nodes.insert(id).second || !ar.word(size) || !ar.word(high) ||
            high || size > ar.bytes.size()) return false;
        Reader block{ar.bytes.first(size)};
        TaggedPropertyBlock fields;
        if (!decode_struct_fields(pkg, block.bytes, fields, error) || fields.bytes_consumed > size) return false;
        if (patch && !patch->apply(pkg, index, patch->candidate.size() - ar.bytes.size(), fields)) return false;
        block.bytes = block.bytes.subspan(fields.bytes_consumed);
        text += ", Properties = [";
        for (size_t i = 0; i < fields.props.size(); ++i) {
            const auto& prop = fields.props[i];
            if (i) text += ", ";
            text += "{ Name = " + escape_vsl_str(prop.name) + ", Type = " + escape_vsl_str(prop.type_display) +
                    ", ArrayIndex = " + std::to_string(prop.array_index);
            if (prop.opaque_value) text += ", OpaqueBytes = " + std::to_string(prop.raw_value.size());
            else text += ", Value = " + prop.vsl_value;
            text += " }";
            if (text.size() > max_projection) return false;
        }
        text += "]";
        if (!pins(block, id, false) || !pins(block, id, true) || !block.bytes.empty()) return false;
        ar.bytes = ar.bytes.subspan(size);
        text += " }";
        return true;
    }

    bool link(Reader& ar) {
        std::string dst, src, input, output;
        if (!ar.guid(dst) || !ar.guid(src) || !ar.guid(input) || !ar.guid(output)) return false;
        const auto in = ports.find(input), out = ports.find(output);
        if (in == ports.end() || out == ports.end() || !in->second.input || out->second.input ||
            in->second.node != dst || out->second.node != src || in->second.connected) return false;
        in->second.connected = true;
        text += "{ InputNode = \"" + dst + "\", OutputNode = \"" + src + "\", Input = \"" + input +
                "\", Output = \"" + output + "\" }";
        return true;
    }

    bool read(Reader ar) {
        std::string id;
        if (!ar.guid(id)) return false;
        text = "{ Guid = \"" + id + "\"";
        if (branch >= 236) {
            if (!ar.guid(id)) return false;
            text += ", TopologyGuid = \"" + id + "\"";
        }
        u32 count;
        if (!ar.word(count) || count > ar.bytes.size() / 56) return false;
        text += ", Nodes = [";
        for (u32 i = 0; i < count; ++i) {
            if (i) text += ", ";
            if (text.size() > max_projection || !node(ar, i)) return false;
        }
        text += "], Links = [";
        if (!ar.word(count) || count > ar.bytes.size() / 64) return false;
        for (u32 i = 0; i < count; ++i) {
            if (i) text += ", ";
            if (text.size() > max_projection || !link(ar)) return false;
        }
        text += "] }";
        return ar.bytes.empty() && text.size() <= max_projection;
    }
};

bool read_graph(Bytes bytes, size_t& pos, const CodecVersionContext& ctx, std::string& out) {
    if (!ctx.package || (ctx.package->summary.package_flags & 0x2000u) || pos > bytes.size() ||
        bytes.size() - pos > Graph::max_projection || ctx.custom_version("UE5MainStream") < 115) return false;
    Graph graph{*ctx.package, ctx.custom_version("FortniteMainBranch"), {}, {}, {}};
    if (!graph.read(Reader{bytes.subspan(pos)})) return false;
    pos = bytes.size();
    out = std::move(graph.text);
    return true;
}

bool rewrite_graph(const Model& model, u32 id, const CodecVersionContext& ctx, Bytes original, std::vector<u8>& out) {
    if (!ctx.package || original.size() > Graph::max_projection || ctx.custom_version("UE5MainStream") < 115 ||
        (ctx.package->summary.package_flags & 0x2000u)) return false;
    std::vector<u8> candidate(original.begin(), original.end());
    GraphPatch patch{model, entries(model, member(model, id, "Nodes"), ContainerKind::Bracket), candidate};
    Graph graph{*ctx.package, ctx.custom_version("FortniteMainBranch"), {}, {}, {}, &patch};
    if (!graph.read(Reader{original}) || graph.nodes.size() != patch.nodes.size()) return false;
    out.insert(out.end(), candidate.begin(), candidate.end());
    return true;
}
} // namespace

void register_effect_codecs(CodecRegistry& registry) {
    CodecCustomHook graph;
    graph.decode_vsl = read_graph;
    graph.rewrite = rewrite_graph;
    registry.register_custom_hook("ue.dataflow.graph", std::move(graph));

    CodecCustomHook stream;
    stream.decode_vsl = [](Bytes bytes, size_t& pos, const CodecVersionContext&, std::string& text) {
        u32 count;
        if (pos > bytes.size() || !Reader{bytes.subspan(pos)}.word(count) || count) return false;
        pos += 4;
        text = "[]";
        return true;
    };
    stream.encode_value = [](const Model& m, u32 id, const CodecVersionContext&, std::vector<u8>& bytes) {
        if (!id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return false;
        const auto body = m.values[id].payload;
        if (!body || body >= m.containers.size() || m.containers[body].kind != ContainerKind::Bracket ||
            !m.container_entries(static_cast<u32>(body)).empty()) return false;
        bytes.insert(bytes.end(), 4, 0);
        return true;
    };
    registry.register_custom_hook("ue.niagara.empty_texture_stream", std::move(stream));
}
} // namespace vsl::ext::ue_asset
