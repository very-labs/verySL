#include "special_export.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
using json::Value;
using Bytes = std::span<const u8>;
enum class Layout { Ordinary, Import, Link, VM, Hierarchy, Edge, Attributes, Model };

Layout layout(const PackageData& pkg, const ExportEntry& e) {
    auto import = [&](i32 index) -> const ImportEntry* {
        if (index >= 0 || static_cast<u32>(~index) >= pkg.imports.size()) return nullptr;
        return &pkg.imports[~index];
    };
    auto* cls = import(e.class_index);
    if (!cls || cls->class_name != "Class") return Layout::Ordinary;
    auto* outer = import(cls->outer_index);
    if (!outer || outer->class_name != "Package" || outer->outer_index) return Layout::Ordinary;
    const auto& module = outer->object_name;
    const auto& name = cls->object_name;
    if (module == "/Script/RigVMDeveloper" && name == "RigVMLink") return Layout::Link;
    if (module == "/Script/RigVM" && name == "RigVM") return Layout::VM;
    if (module == "/Script/ControlRig" && name == "RigHierarchy") return Layout::Hierarchy;
    if (module == "/Script/Landscape" && name == "LandscapeHeightmapTextureEdgeFixup") return Layout::Edge;
    if (module == "/Script/InterchangeFactoryNodes" && name == "InterchangeTexture2DFactoryNode") return Layout::Attributes;
    if (module == "/Script/NNE" && name == "NNEModelData") return Layout::Model;
    constexpr i32 asset_import_data_as_json = 464;
    constexpr u32 filter_editor_only = 0x80000000u;
    if (pkg.summary.ue4_version < asset_import_data_as_json || (pkg.summary.package_flags & filter_editor_only))
        return Layout::Ordinary;
    if ((module == "/Script/Engine" && name == "AssetImportData") ||
        (module == "/Script/InterchangeEngine" && name == "InterchangeAssetImportData") ||
        (module == "/Script/AlembicLibrary" && name == "AbcAssetImportData") ||
        (module == "/Script/UnrealEd" && (name == "FbxStaticMeshImportData" || name == "FbxSkeletalMeshImportData" ||
                                        name == "FbxAnimSequenceImportData"))) return Layout::Import;
    return Layout::Ordinary;
}

constexpr u32 max_text = 1u << 20;
struct Reader {
    Bytes bytes;
    std::size_t pos = 0;
    std::size_t remaining() const { return bytes.size() - pos; }
    bool word(u32& n) {
        if (remaining() < 4) return false;
        n = 0;
        for (unsigned shift = 0; shift < 32; shift += 8) n |= u32(bytes[pos++]) << shift;
        return true;
    }
    bool wide(u64& n) {
        u32 a, b;
        if (!word(a) || !word(b)) return false;
        n = (u64(b) << 32) | a;
        return true;
    }
    bool count(u32& n, unsigned stride) {
        return word(n) && n <= 65536 && n <= remaining() / stride;
    }
    bool text(std::string& out) {
        u32 length;
        if (!word(length)) return false;
        const bool utf16 = (length >> 31) != 0;
        const auto units = utf16 ? 0u - length : length;
        if (units > max_text || units > remaining() / (utf16 ? 2 : 1)) return false;
        auto unit = [&]() -> u32 {
            u32 c = bytes[pos++];
            if (utf16) c |= u32(bytes[pos++]) << 8;
            return c;
        };
        out.clear();
        for (u32 i = 0; i < units; ++i) {
            u32 c = unit();
            if (i + 1 == units) return c == 0;
            if (!c || (c >= 0xdc00 && c <= 0xdfff)) return false;
            if (c >= 0xd800 && c <= 0xdbff) {
                if (++i + 1 >= units) return false;
                const auto low = unit();
                if (low < 0xdc00 || low > 0xdfff) return false;
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
            }
            if (c < 128) out += char(c);
            else {
                const unsigned shift = c < 2048 ? 6 : c < 65536 ? 12 : 18;
                out += char((shift == 6 ? 0xc0 : shift == 12 ? 0xe0 : 0xf0) | (c >> shift));
                for (unsigned j = shift; j; j -= 6) out += char(0x80 | ((c >> (j - 6)) & 63));
            }
        }
        return true;
    }
    bool name(const PackageData& pkg, Value& value) {
        u32 index, number;
        if (!word(index) || !word(number) || index >= pkg.names.size() || number > 0x7fffffffu) return false;
        value = Value::string(pkg.names[index]);
        if (number) value.s += "_" + std::to_string(number - 1);
        return true;
    }
    bool guid(Value& fields, std::string key) {
        if (remaining() < 16) return false;
        fields.set(std::move(key), Value::string(format_ue_guid_from_disk(bytes.subspan(pos, 16))));
        pos += 16;
        return true;
    }
    bool range(Value& fields, std::string key, u64 size) {
        if (size > remaining()) return false;
        fields.set(std::move(key), Value::object({{"Offset", Value::uinteger(pos)}, {"Size", Value::uinteger(size)}}));
        pos += static_cast<std::size_t>(size);
        return true;
    }
    bool blob(Value& fields, std::string key, bool large) {
        u64 size;
        if (large) {
            if (!wide(size)) return false;
        } else {
            u32 n;
            if (!word(n)) return false;
            size = n;
        }
        return range(fields, std::move(key), size);
    }
};

bool import_prefix(Reader& r, const ExportEntry& e, std::string& text) {
    if (!r.text(text) || ((e.script_start_offset || e.script_end_offset) && e.script_start_offset != r.pos)) return false;
    // FAssetImportInfo::ToJson interpolates filenames without JSON escaping; the FString determines the boundary.
    return text.starts_with('[') && text.ends_with(']');
}

bool model(Reader& r, i32 version, Value& fields) {
    if (version < 3 || version > 5) return false;
    u32 n;
    if (!r.count(n, 4)) return false;
    json::Array targets;
    std::string text;
    for (u32 i = 0; i < n; ++i) {
        if (!r.text(text)) return false;
        targets.push_back(Value::string(std::move(text)));
    }
    fields.set("TargetRuntimes", Value::array(std::move(targets)));
    if (!r.text(text)) return false;
    fields.set("FileType", Value::string(std::move(text)));
    if (!r.blob(fields, "FileData", version >= 4)) return false;
    auto entries = [&](const char* key, bool aligned) {
        if (!r.count(n, 8)) return false;
        json::Array items;
        for (u32 i = 0; i < n; ++i) {
            if (!r.text(text)) return false;
            Value item = Value::object({{"Name", Value::string(std::move(text))}});
            if (aligned) {
                u32 alignment;
                if (!r.word(alignment)) return false;
                item.set("MemoryAlignment", Value::uinteger(alignment));
            }
            if (!r.blob(item, "Data", aligned || version >= 4)) return false;
            items.push_back(std::move(item));
        }
        fields.set(key, Value::array(std::move(items)));
        return true;
    };
    return entries("AdditionalFileData", false) && (version < 5 || entries("RuntimeSettings", false)) &&
           r.guid(fields, "FileId") && entries("ModelData", true);
}

bool edges(Reader& r, i32 version, Value& fields) {
    u32 length, count;
    if (version < 3 || version > 5 || !r.word(length) || length > 0x7fffffffu || !r.word(count)) return false;
    fields.set("EdgeLength", Value::uinteger(length));
    auto hashes = [&](const char* key) {
        json::Array values;
        for (unsigned i = 0; i < 8; ++i) {
            u32 hash;
            if (!r.word(hash)) return false;
            values.push_back(Value::uinteger(hash));
        }
        fields.set(key, Value::array(std::move(values)));
        return true;
    };
    return r.range(fields, "EdgeData", u64(count) * 4) && hashes("SnapshotEdgeHashes") &&
           r.guid(fields, "TextureSourceID") && hashes("InitialEdgeHashes");
}

bool attributes(Reader& r, i32 version, Value& fields) {
    u64 fragmented, required = 0;
    u32 bits, count;
    if (version >= 3 || !r.wide(fragmented) || !r.word(bits) || !r.count(count, 44)) return false;
    const auto ratio = std::bit_cast<float>(bits);
    if (!std::isfinite(ratio)) return false;
    fields.set("FragmentedMemoryCost", Value::uinteger(fragmented));
    fields.set("DefragRatio", Value::number(ratio));
    json::Array table;
    for (u32 i = 0; i < count; ++i) {
        std::string key;
        u64 offset, size;
        u32 type, property;
        if (!r.text(key) || !r.wide(offset) || !r.wide(size) || !r.word(type) || !r.word(property) ||
            offset > r.bytes.size() || size > r.bytes.size() - offset) return false;
        required = std::max(required, offset + size);
        auto item = Value::object({{"Key", Value::string(std::move(key))}, {"Offset", Value::uinteger(offset)},
                                   {"Size", Value::uinteger(size)}, {"Type", Value::uinteger(type)},
                                   {"Property", Value::uinteger(property)}});
        if (!r.guid(item, "Hash")) return false;
        table.push_back(std::move(item));
    }
    fields.set("AttributeAllocationTable", Value::array(std::move(table)));
    u64 size;
    return r.wide(size) && size >= required && r.range(fields, "AttributeStorage", size);
}

bool vm(Reader& r, const PackageData& pkg, Value& fields) {
    auto version = pkg.summary.find_custom_version("DC49959B53C04DE79156EA885E7C5D39");
    u32 n;
    if (version > 25) return false;
    if (version < 0) {
        const auto main = pkg.summary.find_custom_version("UE5MainStream");
        if (main < 52 || !r.word(n) || n != 0) return false;
        fields.set("UClassBasedStorage", Value::boolean(false));
        if (main >= 97 && main < 114) {
            std::string path;
            if (!r.text(path)) return false;
            fields.set("ExecuteContextPath", Value::string(std::move(path)));
        }
    } else if (version >= 1) {
        if (!r.word(n)) return false;
        fields.set("CachedVMHash", Value::uinteger(n));
    }
    if (!r.count(n, 12)) return false;
    json::Array paths;
    for (u32 i = 0; i < n; ++i) {
        u32 index;
        std::string head, segment;
        if (!r.word(index) || !r.text(head) || !r.text(segment)) return false;
        paths.push_back(Value::object({{"PropertyIndex", Value::integer(std::bit_cast<i32>(index))},
                                       {"HeadCPPType", Value::string(std::move(head))},
                                       {"SegmentPath", Value::string(std::move(segment))}}));
    }
    fields.set("ExternalPropertyPathDescriptions", Value::array(std::move(paths)));
    if (!r.count(n, 8)) return false;
    json::Array functions;
    for (u32 i = 0; i < n; ++i) if (!r.name(pkg, functions.emplace_back())) return false;
    fields.set("FunctionNamesStorage", Value::array(std::move(functions)));
    return r.remaining() >= 4;
}

bool hierarchy(Reader& r, const PackageData& pkg, Value& fields) {
    const auto version = pkg.summary.find_custom_version("A7820CFB20A743598C542C149623CF50");
    if (version < 7 || version > 43) return false;
    u32 compressed = 0, n;
    if (version >= 35) {
        if (!r.word(n) || n != static_cast<u32>(version)) return false;
        fields.set("ControlRigVersion", Value::uinteger(n));
        for (std::string_view key : {"IsSerializingToPackage", "UseCompressedArchive", "StoreCompactTransforms",
                                     "SerializeLocalTransform", "SerializeGlobalTransform", "SerializeInitialTransform",
                                     "SerializeCurrentTransform"}) {
            if (!r.word(n) || n > 1) return false;
            if (key == "UseCompressedArchive") compressed = n;
            fields.set(std::string(key), Value::boolean(n != 0));
        }
        if (!r.word(n)) return false;
        fields.set("SerializationPhase", Value::uinteger(n));
    } else if (version >= 33 && (!r.word(compressed) || compressed > 1)) return false;
    if (compressed) {
        if (!r.count(n, 8)) return false;
        json::Array names;
        for (u32 i = 0; i < n; ++i) if (!r.name(pkg, names.emplace_back())) return false;
        fields.set("UniqueNames", Value::array(std::move(names)));
        u32 raw, stored, size;
        if (!r.word(raw) || !r.word(stored) || stored > 1 || !r.word(size) || size != r.remaining() ||
            raw < 4 || !size || (!stored && raw != size)) return false;
        fields.set("UncompressedSize", Value::uinteger(raw));
        fields.set("StoredCompressed", Value::boolean(stored != 0));
        fields.set("StoredSize", Value::uinteger(size));
        return true;
    }
    if (!r.count(n, 16)) return false;
    fields.set("ElementCount", Value::uinteger(n));
    const bool interleaved = version < 32;
    json::Array keys;
    for (u32 i = 0; i < n; ++i) {
        Value type, name;
        if (!r.name(pkg, type) || !r.name(pkg, name)) return false;
        keys.push_back(Value::object({{"Type", std::move(type)}, {"Name", std::move(name)}}));
        if (interleaved) break;
    }
    fields.set(interleaved ? "ElementKeyPrefix" : "ElementKeys", Value::array(std::move(keys)));
    return r.remaining() >= 4;
}
}

bool detail::property_start(const PackageData& pkg, const ExportEntry& e, Bytes bytes, std::size_t& start,
                            std::string& error) {
    switch (layout(pkg, e)) {
    case Layout::Ordinary: start = static_cast<std::size_t>(e.script_start_offset); return true;
    case Layout::Import: {
        Reader r{bytes};
        std::string text;
        if (!import_prefix(r, e, text)) { error = "invalid AssetImportData JSON prefix or script offset"; return false; }
        start = r.pos;
        return true;
    }
    default: error = "native serialization without tagged properties"; return false;
    }
}

bool read_special_export(const PackageData& pkg, const ExportEntry& e, Bytes bytes, SpecialExport& out, std::string& error) {
    const auto kind = layout(pkg, e);
    if (kind == Layout::Ordinary) { error = "no special export layout"; return false; }
    error = "invalid special export or unsupported custom version";
    if (e.script_end_offset > bytes.size() || e.script_start_offset > e.script_end_offset ||
        (kind != Layout::Import && e.script_end_offset)) return false;
    Reader r{bytes};
    auto fields = Value::object();
    bool partial = false;
    switch (kind) {
    case Layout::Import: {
        std::string text;
        if (!import_prefix(r, e, text) || !r.remaining()) return false;
        fields.set("Json", Value::string(std::move(text)));
        partial = true;
        break;
    }
    case Layout::Link: {
        std::string source, target;
        if (!r.text(source) || !r.text(target)) return false;
        fields.set("SourcePinPath", Value::string(std::move(source)));
        fields.set("TargetPinPath", Value::string(std::move(target)));
        break;
    }
    case Layout::Model: if (!model(r, pkg.summary.find_custom_version("NNEModelData"), fields)) return false; break;
    case Layout::Attributes: if (!attributes(r, pkg.summary.find_custom_version("Interchange"), fields)) return false; break;
    case Layout::Edge:
        if (!edges(r, pkg.summary.find_custom_version("12345678123456781234567812345678"), fields)) return false;
        break;
    case Layout::VM: if (!vm(r, pkg, fields)) return false; partial = true; break;
    case Layout::Hierarchy: if (!hierarchy(r, pkg, fields)) return false; partial = true; break;
    default: return false;
    }
    if (!partial && r.remaining()) { error = "unexpected trailing bytes in special export"; return false; }
    out = {std::move(fields), r.pos, !partial};
    error.clear();
    return true;
}

bool rewrite_rigvm_link(const PackageData& pkg, const ExportEntry& e, std::string_view source_pin,
                        std::string_view target_pin, std::vector<u8>& export_bytes, std::string& error) {
    error = "invalid RigVMLink export or pin paths";
    if (layout(pkg, e) != Layout::Link || e.script_start_offset || e.script_end_offset) return false;
    Reader r{e.raw_tail};
    std::vector<u8> result;
    for (auto pin : {source_pin, target_pin}) {
        const auto start = r.pos;
        std::string original;
        if (!r.text(original)) return false;
        if (pin == original) {
            result.insert(result.end(), e.raw_tail.begin() + start, e.raw_tail.begin() + r.pos);
        } else {
            if (pin.empty() || pin.size() >= max_text) return false;
            auto encoded = encode_fstring_bytes(pin);
            Reader check{encoded};
            std::string decoded;
            if (!check.text(decoded) || decoded != pin || check.remaining()) return false;
            result.insert(result.end(), encoded.begin(), encoded.end());
        }
    }
    if (r.remaining()) return false;
    export_bytes = std::move(result);
    error.clear();
    return true;
}
}
