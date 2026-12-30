#include "vsl/ext/ue_asset/import_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/json/json.hpp"
#include "../binary_string.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace vsl::ext::ue_asset {
namespace {

using Input = std::span<const u8>;
constexpr auto interchange_guid = "92738C4329884D9C9A3D9BBE6EFF9FC0";
constexpr i32 multiple_allocations_fixed = 3;

struct Reader {
    Input bytes;
    size_t pos = 0;

    template<class T> bool take(T& value) {
        static_assert(std::endian::native == std::endian::little);
        if (sizeof(T) > bytes.size() - pos) return false;
        std::memcpy(&value, bytes.data() + pos, sizeof(T));
        pos += sizeof(T);
        return true;
    }

    bool string(std::string& value) {
        return read_binary_string(bytes, pos, value, [](const char*) { return false; }) &&
               !value.empty() && value.find('\0') == value.npos;
    }

    bool array64(Input& result) {
        u64 length;
        if (!take(length) || length > bytes.size() - pos) return false;
        result = bytes.subspan(pos, size_t(length));
        pos += size_t(length);
        return true;
    }
};

bool script_class(std::string& value) {
    if (!value.starts_with("Class /Script/Interchange") || value.size() > 512) return false;
    value.erase(0, std::string_view("Class /Script/").size());
    const auto dot = value.find('.');
    return dot != value.npos && dot + 1 < value.size() && value.find('.', dot + 1) == value.npos &&
        value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.") == value.npos;
}

bool allocation(Reader& r, i32 version, u64& end, size_t& allocations) {
    i32 count = 1;
    if (version >= multiple_allocations_fixed && (!r.take(count) || count < 0)) return false;
    if (size_t(count) > (r.bytes.size() - r.pos) / (2 * sizeof(u64))) return false;
    Reader offsets{r.bytes, r.pos};
    r.pos += size_t(count) * sizeof(u64);
    i32 sizes;
    if (version >= multiple_allocations_fixed && (!r.take(sizes) || sizes != count)) return false;
    for (i32 i = 0; i < count; ++i) {
        u64 offset, size;
        if (!offsets.take(offset) || !r.take(size) || offset > r.bytes.size() || size > r.bytes.size() - offset)
            return false;
        end = std::max(end, offset + size);
    }
    allocations += size_t(count);
    i32 type;
    u32 flags;
    u64 hash[2];
    return r.take(type) && type > 0 && type < 114 && r.take(flags) && flags <= 1 && r.take(hash);
}

bool node(Reader& r, i32 version, std::string& text) {
    std::string name, key;
    u64 fragmented;
    float ratio;
    i32 attributes;
    if (!r.string(name) || !script_class(name) || !r.take(fragmented) || !r.take(ratio) || !std::isfinite(ratio) ||
        !r.take(attributes) || attributes < 0) return false;
    u64 end = 0;
    size_t allocations = 0;
    for (i32 i = 0; i < attributes; ++i) {
        if (!r.string(key) || !allocation(r, version, end, allocations)) return false;
    }
    Input storage;
    if (!r.array64(storage) || end > storage.size() || fragmented > storage.size()) return false;
    text += "{ NodeClass = \"" + name + "\", AttributeCount = " + std::to_string(attributes) +
            ", AllocationCount = " + std::to_string(allocations) + ", StorageBytes = " +
            std::to_string(storage.size()) + ", FragmentedBytes = " + std::to_string(fragmented) + " }";
    return true;
}

bool pipeline(Reader& r, std::string& text) {
    std::string name, data, error;
    if (!r.string(name)) return false;
    if (name.starts_with("BlueprintGeneratedClass /")) {
        const auto dot = name.find('.');
        if (dot == name.npos || dot <= name.rfind('/') + 1 || dot + 3 >= name.size() || !name.ends_with("_C"))
            return false;
        name = "BlueprintGeneratedClass";
    } else if (!script_class(name)) return false;
    const auto start = r.pos;
    json::Value root;
    if (!r.string(data) || !json::parse(data, root, error)) return false;
    const auto* settings = root.get("GeneratedPipeline");
    if (!settings || settings->kind != json::Value::Kind::Object) return false;
    text += "{ PipelineClass = \"" + name + "\", JsonStringBytes = " + std::to_string(r.pos - start) +
            ", SettingCount = " + std::to_string(settings->o.size()) + " }";
    return true;
}

bool read_cache(Input input, size_t& pos, const CodecVersionContext& ctx, std::string& text) {
    const auto version = ctx.custom_version(interchange_guid);
    if (version < 1 || version > 5 || pos > input.size()) return false;
    Reader r{input, pos};
    Input cache;
    if (!r.array64(cache)) return false;
    Reader nodes{cache};
    i32 count = 0;
    if (!cache.empty() && (!nodes.take(count) || count < 0 || count > 65536)) return false;
    text = "{ ReadOnlySummary = true, InterchangeVersion = " + std::to_string(version) +
           ", NodeContainerBytes = " + std::to_string(cache.size()) + ", Nodes = [";
    for (i32 i = 0; i < count; ++i) {
        if (i) text += ", ";
        if (!node(nodes, version, text)) return false;
    }
    if (nodes.pos != cache.size() || !r.take(count) || count < 0 || count > 4096) return false;
    text += "], Pipelines = [";
    for (i32 i = 0; i < count; ++i) {
        if (i) text += ", ";
        if (!pipeline(r, text)) return false;
    }
    text += "] }";
    pos = r.pos;
    return true;
}

}

void register_import_codecs(CodecRegistry& registry) {
    CodecCustomHook hook;
    hook.decode_vsl = read_cache;
    hook.rewrite = [](const auto&...) { return false; };
    registry.register_custom_hook("ue.interchange_import_cache", std::move(hook));
}

}
