#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "field_codec.hpp"
#include "special_export.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <string_view>
#include <utility>

namespace vsl::ext::ue_asset {
namespace {
using json::Value;
using Kind = Value::Kind;
constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string encode(std::span<const u8> bytes) {
    std::string text;
    u32 acc = 0, bits = 0;
    for (auto byte : bytes) {
        acc = acc << 8 | byte;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            text += alphabet[acc >> bits & 63];
        }
    }
    if (bits) text += alphabet[(acc << (6 - bits)) & 63];
    while (text.size() % 4) text += '=';
    return text;
}

bool decode(std::string_view text, std::vector<u8>& result) {
    if (text.size() % 4) return false;
    if (text.ends_with("==")) text.remove_suffix(2);
    else if (text.ends_with('=')) text.remove_suffix(1);
    u32 acc = 0, bits = 0;
    for (char c : text) {
        auto i = alphabet.find(c);
        if (i == text.npos) return false;
        acc = acc << 6 | static_cast<u32>(i);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            result.push_back(static_cast<u8>(acc >> bits));
        }
    }
    return !(acc & ((1u << bits) - 1));
}

std::string sha1_hex(std::span<const u8> data) {
    std::array<u32, 5> h{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    const auto blocks = data.size() / 64 + (data.size() % 64 < 56 ? 1 : 2);
    for (std::size_t block = 0; block < blocks; ++block) {
        std::array<u32, 80> w{};
        for (unsigned j = 0; j < 64; ++j) {
            auto pos = block * 64 + j;
            u32 byte = pos < data.size() ? data[pos] : pos == data.size() ? 128 : 0;
            w[j / 4] |= byte << (24 - 8 * (j % 4));
        }
        if (block + 1 == blocks) {
            const u64 bits = static_cast<u64>(data.size()) * 8;
            w[14] = static_cast<u32>(bits >> 32);
            w[15] = static_cast<u32>(bits);
        }
        for (unsigned i = 16; i < 80; ++i) w[i] = std::rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        auto [a,b,c,d,e] = h;
        for (unsigned i = 0; i < 80; ++i) {
            const u32 f = i < 20 ? ((b & c) | (~b & d)) + 0x5a827999u :
                          i < 40 ? (b ^ c ^ d) + 0x6ed9eba1u :
                          i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdcu : (b ^ c ^ d) + 0xca62c1d6u;
            auto next = std::rotl(a, 5) + f + e + w[i];
            e = d; d = c; c = std::rotl(b, 30); b = a; a = next;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::string out;
    for (auto n : h) for (int i = 28; i >= 0; i -= 4) out += "0123456789abcdef"[n >> i & 15];
    return out;
}

bool unique(const Value& data) {
    unsigned payload = 0, hash = 0;
    for (const auto& item : data.o) {
        payload += item.first == "Base64";
        hash += item.first == "Digest";
    }
    return payload <= 1 && hash <= 1;
}
}

bool read_data_block(const Value& data, std::vector<u8>& bytes, std::string& error) {
    error = "invalid Base64 data block";
    std::string joined;
    std::string_view text;
    if (data.kind == Kind::String) {
        text = data.s;
        if (text.starts_with("Base64:")) text.remove_prefix(7);
    } else if (data.kind == Kind::Object && unique(data)) {
        auto* field = data.get("Base64");
        if (!field) return false;
        if (field->kind == Kind::String) text = field->s;
        else if (field->kind == Kind::Array) {
            for (const auto& chunk : field->a) {
                if (chunk.kind != Kind::String) return false;
                joined += chunk.s;
            }
            text = joined;
        } else return false;
    } else return false;
    std::vector<u8> result;
    if (!decode(text, result)) return false;
    if (auto* hash = data.get("Digest")) {
        if (hash->kind != Kind::String) { error = "Data.Digest mismatch"; return false; }
        auto hex = hash->s;
        for (auto& c : hex) if (c >= 'A' && c <= 'F') c += 'a' - 'A';
        if (hex != sha1_hex(result)) { error = "Data.Digest mismatch"; return false; }
    }
    bytes = std::move(result);
    error.clear();
    return true;
}

bool write_data_block(Value& data, std::span<const u8> bytes, std::string& error) {
    error.clear();
    if (data.kind == Kind::String) {
        data.s = (data.s.starts_with("Base64:") ? "Base64:" : "") + encode(bytes);
        return true;
    }
    if (data.kind != Kind::Object || !unique(data)) { error = "invalid Data object"; return false; }
    auto text = encode(bytes);
    json::Array chunks;
    for (std::size_t pos = 0; pos < text.size(); pos += 120) chunks.push_back(Value::string(text.substr(pos, 120)));
    data.set("Base64", Value::array(std::move(chunks)));
    if (data.get("Digest")) data.set("Digest", Value::string(sha1_hex(bytes)));
    return true;
}
bool read_export_properties(const PackageData& pkg, const ExportEntry& e, std::span<const u8> bytes,
                            TaggedPropertyBlock& block, std::span<const u8>& tail, std::string& error) {
    std::size_t start = 0;
    const auto end = e.script_end_offset ? e.script_end_offset : bytes.size();
    if (end < e.script_start_offset || end > bytes.size()) { error = "invalid script offsets"; return false; }
    if (!detail::property_start(pkg, e, bytes.first(end), start, error)) return false;
    if (!decode_tagged_properties(pkg, bytes.subspan(start, end - start), block, error)) return false;
    if (e.script_end_offset && block.bytes_consumed != end - start) {
        error = "unexpected script property length";
        return false;
    }
    if (pkg.reflection && pkg.summary.ue5_version < 1012) field_detail::resolve_legacy_fields(pkg, e, block);
    tail = bytes.subspan(start + block.bytes_consumed);
    return true;
}

bool skip_object_guid(std::span<const u8>& tail) {
    if (tail.size() < 4 || tail[0] > 1 || tail[1] || tail[2] || tail[3] || (tail[0] && tail.size() < 20)) return false;
    tail = tail.subspan(tail[0] ? 20 : 4);
    return true;
}

static bool export_data(const CodecRegistry& codecs, const PackageData& pkg, const ExportEntry& exp,
                        const Value& data, Model& native, std::string& error, Value* output, const Model* edited) {
    std::vector<u8> bytes;
    TaggedPropertyBlock props;
    std::span<const u8> tail;
    if (!read_data_block(data, bytes, error) || !read_export_properties(pkg, exp, bytes, props, tail, error)) return false;
    auto result = codecs.read_export_tail(pkg, exp, tail, &native);
    if (result.status != TailReadResult::Status::Decoded) {
        error = result.error.empty() ? "unregistered export class" : result.error;
        return false;
    }
    if (!edited) return true;
    const auto* codec = codecs.find_for_class(result.target);
    if (!codec) { error = "unregistered export class"; return false; }
    if (codec->object_guid_prefix && !skip_object_guid(tail)) { error = "invalid object guid prefix"; return false; }
    const auto ctx = result.context(pkg, exp);
    std::vector<u8> payload;
    if (!codecs.rewrite_tail(result.target, tail, *edited, ctx, payload, error)) return false;
    bytes.resize(bytes.size() - tail.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return write_data_block(*output, bytes, error);
}

bool decode_export_data(const CodecRegistry& codecs, const PackageData& pkg, const ExportEntry& exp,
                        const Value& data, Model& native, std::string& error) {
    return export_data(codecs, pkg, exp, data, native, error, nullptr, nullptr);
}

bool rewrite_export_data(const CodecRegistry& codecs, const PackageData& pkg, const ExportEntry& exp,
                         Value& data, const Model& edited, std::string& error) {
    Model native;
    return export_data(codecs, pkg, exp, data, native, error, &data, &edited);
}

bool rewrite_ue_uasset_export_tail(std::span<const u8> original_bytes,
                                   size_t export_index,
                                   const CodecRegistry& codecs,
                                   const Model& edited_tail,
                                   std::vector<u8>& out_bytes,
                                   std::string& error,
                                   const PackageReadOptions& opts) {
    PackageData pkg;
    if (!read_ue_uasset(original_bytes, pkg, error, opts)) return false;
    if (export_index >= pkg.exports.size()) {
        error = "export index out of range";
        return false;
    }
    const auto& exp = pkg.exports[export_index];
    std::vector<u8> bytes = exp.raw_tail;
    TaggedPropertyBlock props;
    std::span<const u8> tail;
    if (!read_export_properties(pkg, exp, bytes, props, tail, error)) return false;
    Model native;
    auto result = codecs.read_export_tail(pkg, exp, tail, &native);
    if (result.status != TailReadResult::Status::Decoded) {
        error = result.error.empty() ? "unregistered export class" : result.error;
        return false;
    }
    const auto* codec = codecs.find_for_class(result.target);
    if (!codec) {
        error = "unregistered export class";
        return false;
    }
    if (codec->object_guid_prefix && !skip_object_guid(tail)) {
        error = "invalid object guid prefix";
        return false;
    }
    const auto ctx = result.context(pkg, exp);
    std::vector<u8> payload;
    if (!codecs.rewrite_tail(result.target, tail, edited_tail, ctx, payload, error)) return false;
    bytes.resize(bytes.size() - tail.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    ExportRewrite edit;
    edit.export_index = export_index;
    edit.bytes = std::move(bytes);
    return rewrite_ue_uasset_exports(original_bytes, std::span<const ExportRewrite>(&edit, 1),
                                     out_bytes, error, opts);
}
}  // namespace vsl::ext::ue_asset
