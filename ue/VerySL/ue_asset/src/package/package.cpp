#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "package/asset_names.hpp"
#include "package/asset_view.hpp"
#include "package/field_codec.hpp"
#include "local_export.hpp"
#include "package/projection.hpp"
#include "reference_import.hpp"
#include "texture_node.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl_string.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/landscape_codec.hpp"
#include "vsl/ext/ue_asset/mesh_codec.hpp"
#include "vsl/ext/ue_asset/payload_index.hpp"
#include "vsl/ext/ue_asset/physics_codec.hpp"
#include "vsl/ext/ue_asset/sound_codec.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/ext/ue_asset/texture_codec.hpp"

#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <blake3.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
static_assert(std::endian::native == std::endian::little, "UE package codec requires little-endian host");

namespace {

// UE4 / UE5 version gates matching UE ObjectVersion.h enumerator ordinals.
constexpr i32 kUE4WorldLevelInfo = 224;
constexpr i32 kUE4AddedChunkId = 278;
constexpr i32 kUE4ChangedChunkIdToArray = 326;
constexpr i32 kUE4EngineVersionObject = 336;
constexpr i32 kUE4LoadForEditorGame = 365;
constexpr i32 kUE4AddStringAssetReferencesMap = 384;
constexpr i32 kUE4CompatibleEngineVersion = 444;
constexpr i32 kUE4SerializeTextInPackages = 459;
constexpr i32 kUE4CookedAssetsInEditor = 485;
constexpr i32 kUE4NameHashesSerialized = 504;
constexpr i32 kUE4PreloadDependencies = 507;
constexpr i32 kUE4TemplateIndexInExports = 508;
constexpr i32 kUE4AddedSearchableNames = 510;
constexpr i32 kUE464BitExportSerialSizes = 511;
constexpr i32 kUE4LocalizationId = 516;
constexpr i32 kUE4AddedPackageOwner = 518;
constexpr i32 kUE4NonOuterPackageImport = 520;
constexpr i32 kUE4AssetRegistryDependencyFlags = 521;

constexpr i32 kUE5NamesReferencedFromExportData = 1001;
constexpr i32 kUE5PayloadToc = 1002;
constexpr i32 kUE5OptionalResources = 1003;
constexpr i32 kUE5RemoveExportPackageGuid = 1005;
constexpr i32 kUE5TrackIsInherited = 1006;
constexpr i32 kUE5SoftObjectPathRemoveAssetPathFNames = 1007;
constexpr i32 kUE5AddSoftObjectPathList = 1008;
constexpr i32 kUE5DataResources = 1009;
constexpr i32 kUE5ScriptSerializationOffset = 1010;
constexpr i32 kUE5AssetRegistryPackageBuildDependencies = 1013;
constexpr i32 kUE5MetaDataSerializationOffset = 1014;
constexpr i32 kUE5VerseCells = 1015;
constexpr i32 kUE5PackageSavedHash = 1016;
constexpr i32 kUE5ImportTypeHierarchies = 1018;

void put_u32(std::vector<u8>& b, u32 v) {
    size_t o = b.size();
    b.resize(o + 4);
    std::memcpy(b.data() + o, &v, 4);
}
void put_i32(std::vector<u8>& b, i32 v) {
    u32 u = 0;
    std::memcpy(&u, &v, 4);
    put_u32(b, u);
}
void put_u64(std::vector<u8>& b, u64 v) {
    size_t o = b.size();
    b.resize(o + 8);
    std::memcpy(b.data() + o, &v, 8);
}
void put_fstring(std::vector<u8>& b, std::string_view s) {
    if (s.empty()) {
        put_i32(b, 0);
        return;
    }
    put_i32(b, static_cast<i32>(s.size() + 1));
    b.insert(b.end(), s.begin(), s.end());
    b.push_back(0);
}

bool get_u32(std::span<const u8> b, size_t& p, u32& v) {
    if (p + 4 > b.size()) return false;
    std::memcpy(&v, b.data() + p, 4);
    p += 4;
    return true;
}
bool get_i32(std::span<const u8> b, size_t& p, i32& v) {
    u32 u = 0;
    if (!get_u32(b, p, u)) return false;
    std::memcpy(&v, &u, 4);
    return true;
}
bool get_u64(std::span<const u8> b, size_t& p, u64& v) {
    if (p + 8 > b.size()) return false;
    std::memcpy(&v, b.data() + p, 8);
    p += 8;
    return true;
}
bool get_fstring(std::span<const u8> b, size_t& p, std::string& out) {
    i32 len = 0;
    if (!get_i32(b, p, len)) return false;
    if (len == 0) { out.clear(); return true; }
    if (len < 0) {
        // UTF-16LE FString
        if (len == INT32_MIN) return false;
        size_t chars = static_cast<size_t>(-len);
        if (chars > (b.size() - p) / 2) return false;
        out.clear();
        for (size_t i = 0; i < chars; ++i) {
            u16 ch = 0;
            std::memcpy(&ch, b.data() + p + i * 2, 2);
            if (i + 1 == chars && ch == 0) break;
            if (ch < 0x80) {
                out.push_back(static_cast<char>(ch));
            } else if (ch < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
                out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
                out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
            }
        }
        p += chars * 2;
        return true;
    }
    size_t n = static_cast<size_t>(len);
    if (n > b.size() - p) return false;
    size_t str_len = (n > 0 && b[p + n - 1] == 0) ? (n - 1) : n;
    out.assign(reinterpret_cast<const char*>(b.data() + p), str_len);
    p += n;
    return true;
}


u32 child_container_of(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId || e.tail >= m.tails.size()) return kNullId;
    const auto& t = m.tails[e.tail];
    if (t.kind == TailKind::Body) return t.a;
    if (t.kind == TailKind::Typed && t.b != kNullId && t.b < m.tails.size()) {
        const auto& init = m.tails[t.b];
        if (init.kind == TailKind::Bare && init.a != kNullId &&
            m.values[init.a].kind == ValueKind::Container) {
            return static_cast<u32>(m.values[init.a].payload);
        }
    }
    return kNullId;
}

void read_fields(const Model& m, u32 cont_id,
                 std::unordered_map<std::string, std::string>& str_fields,
                 std::unordered_map<std::string, i64>& int_fields,
                 std::unordered_map<std::string, u32>* cont_fields = nullptr) {
    if (cont_id == kNullId || cont_id >= m.containers.size()) return;
    const auto& c = m.containers[cont_id];
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& ce = m.entries[m.chld[c.entries_off + i]];
        if (ce.head == kNullId || ce.tail == kNullId) continue;
        std::string k = m.format_ref(ce.head);
        const auto& tr = m.tails[ce.tail];
        u32 vid = (tr.kind == TailKind::Bind) ? tr.a
                  : ((tr.kind == TailKind::Typed && tr.b != kNullId) ? m.tails[tr.b].a : kNullId);
        if (vid == kNullId || vid >= m.values.size()) continue;
        const auto& v = m.values[vid];
        if (v.kind == ValueKind::String) {
            str_fields[k] = std::string(m.str(static_cast<u32>(v.payload)));
        } else if (v.kind == ValueKind::Int) {
            int_fields[k] = static_cast<i64>(v.payload);
        } else if (v.kind == ValueKind::Container && cont_fields != nullptr) {
            (*cont_fields)[k] = static_cast<u32>(v.payload);
        }
    }
}

bool read_compact_package(std::span<const u8> bytes, PackageData& out, std::string& err_out) {
    out = {};
    size_t p = 0;
    if (!get_u32(bytes, p, out.summary.tag) || out.summary.tag != kUePackageMagic) {
        err_out = "invalid UE package magic";
        return false;
    }
    if (!get_i32(bytes, p, out.summary.legacy_file_version) ||
        !get_i32(bytes, p, out.summary.ue4_version) ||
        !get_i32(bytes, p, out.summary.ue5_version) ||
        !get_i32(bytes, p, out.summary.licensee_version) ||
        !get_u32(bytes, p, out.summary.package_flags) ||
        !get_fstring(bytes, p, out.summary.folder_name) ||
        !get_fstring(bytes, p, out.summary.saved_hash_hex)) {
        err_out = "truncated package summary";
        return false;
    }

    u32 cv_cnt = 0;
    if (!get_u32(bytes, p, cv_cnt) || cv_cnt > bytes.size() / 8) {
        err_out = "truncated compact CustomVersions";
        return false;
    }
    out.summary.custom_versions.reserve(cv_cnt);
    for (u32 i = 0; i < cv_cnt; ++i) {
        CustomVersionEntry cv;
        if (!get_fstring(bytes, p, cv.key) || !get_i32(bytes, p, cv.version) ||
            !get_fstring(bytes, p, cv.friendly_name)) {
            err_out = "truncated compact CustomVersion entry";
            return false;
        }
        if (cv.key.rfind("enum:", 0) == 0) cv.format = CustomVersionFormat::Enums;
        out.summary.custom_versions.push_back(std::move(cv));
    }

    u32 name_cnt = 0, name_off = 0;
    u32 import_cnt = 0, import_off = 0;
    u32 export_cnt = 0, export_off = 0;
    if (!get_u32(bytes, p, name_cnt) || !get_u32(bytes, p, name_off) ||
        !get_u32(bytes, p, import_cnt) || !get_u32(bytes, p, import_off) ||
        !get_u32(bytes, p, export_cnt) || !get_u32(bytes, p, export_off)) {
        err_out = "truncated table directory";
        return false;
    }
    if (name_off > bytes.size() || import_off > bytes.size() || export_off > bytes.size()) {
        err_out = "invalid compact table offset";
        return false;
    }

    // NameMap
    size_t np = name_off;
    out.names.reserve(name_cnt);
    for (u32 i = 0; i < name_cnt; ++i) {
        std::string s;
        if (!get_fstring(bytes, np, s)) { err_out = "truncated NameMap"; return false; }
        out.names.push_back(std::move(s));
    }
    auto name_at = [&](u32 idx, std::string& dst) -> bool {
        if (idx >= out.names.size()) return false;
        dst = out.names[idx];
        return true;
    };

    // ImportMap
    size_t ip = import_off;
    out.imports.reserve(import_cnt);
    for (u32 i = 0; i < import_cnt; ++i) {
        u32 cp = 0, cn = 0, on = 0;
        ImportEntry ie;
        if (!get_u32(bytes, ip, cp) || !get_u32(bytes, ip, cn) ||
            !get_i32(bytes, ip, ie.outer_index) || !get_u32(bytes, ip, on) ||
            !name_at(cp, ie.class_package) || !name_at(cn, ie.class_name) ||
            !name_at(on, ie.object_name)) {
            err_out = "truncated/invalid ImportMap";
            return false;
        }
        out.imports.push_back(std::move(ie));
    }

    // ExportMap
    size_t ep = export_off;
    out.exports.reserve(export_cnt);
    for (u32 i = 0; i < export_cnt; ++i) {
        u32 on = 0;
        u64 ssize = 0, soff = 0;
        ExportEntry ee;
        if (!get_u32(bytes, ep, on) || !get_i32(bytes, ep, ee.class_index) ||
            !get_i32(bytes, ep, ee.super_index) || !get_i32(bytes, ep, ee.outer_index) ||
            !get_u32(bytes, ep, ee.object_flags) || !get_u64(bytes, ep, ssize) ||
            !get_u64(bytes, ep, soff) || !name_at(on, ee.object_name)) {
            err_out = "truncated/invalid ExportMap";
            return false;
        }
        if (soff > bytes.size() || ssize > bytes.size() - soff) {
            err_out = "export tail out of bounds";
            return false;
        }
        ee.serial_offset = soff;
        ee.raw_tail.assign(bytes.begin() + static_cast<std::ptrdiff_t>(soff),
                           bytes.begin() + static_cast<std::ptrdiff_t>(soff + ssize));
        out.exports.push_back(std::move(ee));
    }
    return true;
}

}  // namespace

std::string bytes_to_hex(std::span<const u8> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (u8 b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

bool hex_to_bytes(std::string_view hex, std::vector<u8>& out) {
    out.clear();
    if (hex.size() % 2 != 0) return false;
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<u8>((hi << 4) | lo));
    }
    return true;
}

std::vector<u8> write_package(const PackageData& pkg) {
    if (pkg.summary.total_header_size != 0) return {};
    // Build deduplicated NameMap
    std::vector<std::string> names = pkg.names;
    std::unordered_map<std::string, u32> name_to_idx;
    for (u32 i = 0; i < names.size(); ++i) name_to_idx[names[i]] = i;
    auto intern = [&](const std::string& s) -> u32 {
        auto it = name_to_idx.find(s);
        if (it != name_to_idx.end()) return it->second;
        u32 idx = static_cast<u32>(names.size());
        names.push_back(s);
        name_to_idx[s] = idx;
        return idx;
    };
    for (const auto& imp : pkg.imports) {
        (void)intern(imp.class_package);
        (void)intern(imp.class_name);
        (void)intern(imp.object_name);
    }
    for (const auto& exp : pkg.exports) {
        (void)intern(exp.object_name);
    }

    std::vector<u8> out;
    put_u32(out, pkg.summary.tag);
    put_i32(out, pkg.summary.legacy_file_version);
    put_i32(out, pkg.summary.ue4_version);
    put_i32(out, pkg.summary.ue5_version);
    put_i32(out, pkg.summary.licensee_version);
    put_u32(out, pkg.summary.package_flags);
    put_fstring(out, pkg.summary.folder_name);
    put_fstring(out, pkg.summary.saved_hash_hex);

    // Compact CustomVersions table
    put_u32(out, static_cast<u32>(pkg.summary.custom_versions.size()));
    for (const auto& cv : pkg.summary.custom_versions) {
        put_fstring(out, cv.key);
        put_i32(out, cv.version);
        put_fstring(out, cv.friendly_name);
    }

    // Reserve table counts + offsets (name, import, export)
    const size_t name_off_pos = out.size();
    put_u32(out, static_cast<u32>(names.size()));
    put_u32(out, 0);
    const size_t import_off_pos = out.size();
    put_u32(out, static_cast<u32>(pkg.imports.size()));
    put_u32(out, 0);
    const size_t export_off_pos = out.size();
    put_u32(out, static_cast<u32>(pkg.exports.size()));
    put_u32(out, 0);

    // 1. NameMap
    const u32 name_off = static_cast<u32>(out.size());
    std::memcpy(out.data() + name_off_pos + 4, &name_off, 4);
    for (const auto& n : names) put_fstring(out, n);

    // 2. ImportMap
    const u32 import_off = static_cast<u32>(out.size());
    std::memcpy(out.data() + import_off_pos + 4, &import_off, 4);
    for (const auto& imp : pkg.imports) {
        put_u32(out, intern(imp.class_package));
        put_u32(out, intern(imp.class_name));
        put_i32(out, imp.outer_index);
        put_u32(out, intern(imp.object_name));
    }

    // 3. ExportMap (reserve serial_size + serial_offset per export)
    const u32 export_off = static_cast<u32>(out.size());
    std::memcpy(out.data() + export_off_pos + 4, &export_off, 4);
    std::vector<size_t> serial_off_positions;
    serial_off_positions.reserve(pkg.exports.size());
    for (const auto& exp : pkg.exports) {
        put_u32(out, intern(exp.object_name));
        put_i32(out, exp.class_index);
        put_i32(out, exp.super_index);
        put_i32(out, exp.outer_index);
        put_u32(out, exp.object_flags);
        put_u64(out, static_cast<u64>(exp.raw_tail.size()));
        serial_off_positions.push_back(out.size());
        put_u64(out, 0);
    }

    // 4. Export serialized tails
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        u64 tail_off = static_cast<u64>(out.size());
        std::memcpy(out.data() + serial_off_positions[i], &tail_off, 8);
        const auto& tail = pkg.exports[i].raw_tail;
        out.insert(out.end(), tail.begin(), tail.end());
    }
    return out;
}

static bool get_i64_le(std::span<const u8> b, size_t& p, std::int64_t& v) {
    u64 u = 0;
    if (p + 8 > b.size()) return false;
    std::memcpy(&u, b.data() + p, 8);
    std::memcpy(&v, &u, 8);
    p += 8;
    return true;
}

static bool blueprint_record(std::span<const u8> bytes, size_t& pos, detail::BlueprintRegistration& entry) {
    auto text = [&](std::string& value) {
        i32 length;
        if (!get_i32(bytes, pos, length) || length < 2 || length > 4096 || size_t(length) > bytes.size() - pos ||
            bytes[pos + length - 1]) return false;
        value.assign(reinterpret_cast<const char*>(bytes.data() + pos), length - 1);
        pos += length;
        return value.find('\0') == value.npos;
    };
    i32 count;
    if (!text(entry.name) || !text(entry.type) || !get_i32(bytes, pos, count) || count < 1 || count > 256) return false;
    const std::pair<std::string_view, std::string*> fields[] = {
        {"GeneratedClass", &entry.generated}, {"ParentClass", &entry.parent}, {"NativeParentClass", &entry.native_parent},
        {"BlueprintType", &entry.kind}, {"ClassFlags", &entry.flags}};
    std::unordered_set<std::string> keys;
    for (i32 i = 0; i < count; ++i) {
        std::string name;
        if (!text(name)) return false;
        const auto key = detail::asset::folded(name);
        if (!keys.insert(key).second) return false;
        const auto field = std::ranges::find_if(fields, [&](const auto& item) { return key == detail::asset::folded(item.first); });
        if (field != std::ranges::end(fields)) {
            if (field->first != name || !text(*field->second)) return false;
        } else {
            i32 length;
            if (!get_i32(bytes, pos, length)) return false;
            const auto width = length < 0 ? -2 * i64(length) : i64(length);
            if (u64(width) > bytes.size() - pos) return false;
            pos += size_t(width);
            if ((width && bytes[pos - 1]) || (length < 0 && bytes[pos - 2])) return false;
        }
    }
    return !entry.parent.empty() && !entry.native_parent.empty();
}

static std::string blueprint_package(std::span<const u8> bytes, const PackageData& pkg) {
    const auto& s = pkg.summary;
    const bool old = s.legacy_file_version == -7 && s.ue5_version == 0 && s.ue4_version >= 513 && s.ue4_version <= 522;
    const bool early = s.legacy_file_version == -8 && s.ue4_version == 522 && s.ue5_version >= kUE5PayloadToc &&
                       s.ue5_version < kUE5AddSoftObjectPathList;
    if ((!old && !early) || s.licensee_version || s.package_flags != 0x40000 || s.asset_registry_offset <= s.depends_offset ||
        s.depends_offset <= 0 || s.total_header_size <= s.asset_registry_offset || size_t(s.total_header_size) > bytes.size() ||
        std::ranges::find(pkg.names, "GeneratedClass") == pkg.names.end()) return {};
    size_t pos = s.asset_registry_offset;
    i64 limit = s.total_header_size;
    if (s.ue4_version >= kUE4AssetRegistryDependencyFlags &&
        (!get_i64_le(bytes, pos, limit) || limit <= i64(pos) || limit >= s.total_header_size)) return {};
    bytes = bytes.first(size_t(limit));
    i32 count;
    detail::BlueprintRegistration info;
    if (!get_i32(bytes, pos, count) || (count != 1 && count != 2) || !blueprint_record(bytes, pos, info) ||
        info.kind != "BPTYPE_Normal" || info.generated.empty() || info.flags.empty()) return {};
    if (count == 2) {
        detail::BlueprintRegistration cls;
        if (!blueprint_record(bytes, pos, cls) || cls.name != info.name + "_C" || !info.generated.starts_with(cls.type + "'") ||
            !cls.generated.empty() || cls.parent != info.parent || cls.native_parent != info.native_parent ||
            (!cls.flags.empty() && cls.flags != info.flags) || (!cls.kind.empty() && cls.kind != info.kind)) return {};
    }
    const auto& flags = info.flags;
    u32 bits = 0;
    const auto parsed = std::from_chars(flags.data(), flags.data() + flags.size(), bits);
    if (pos != bytes.size() || parsed.ec != std::errc{} || parsed.ptr != flags.data() + flags.size() ||
        !(bits & 0x40000) || (bits & 0x82000081)) return {};
    return detail::registered_blueprint_package(pkg, info);
}

static bool read_ue_uasset_inner(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                                 const PackageReadOptions& opts, RealPackageLayout* layout) {
    out = {};
    out.reflection = opts.reflection;
    out.curve_atlas_row = opts.curve_atlas_row;
    if (layout) *layout = {};
    size_t p = 0;
    u32 tag = 0;
    if (!get_u32(bytes, p, tag) || tag != kUePackageMagic) {
        err_out = "invalid UE package magic";
        return false;
    }
    out.summary.tag = tag;

    i32 legacy_ver = 0;
    if (!get_i32(bytes, p, legacy_ver) || legacy_ver >= 0) {
        err_out = "unsupported legacy file version";
        return false;
    }
    out.summary.legacy_file_version = legacy_ver;

    i32 ue3_ver = 0, ue4_ver = 0, ue5_ver = 0, licensee_ver = 0;
    if (legacy_ver != -4) {
        if (!get_i32(bytes, p, ue3_ver)) { err_out = "truncated LegacyUE3Version"; return false; }
    }
    if (!get_i32(bytes, p, ue4_ver)) { err_out = "truncated FileVersionUE4"; return false; }
    if (legacy_ver <= -8) {
        if (!get_i32(bytes, p, ue5_ver)) { err_out = "truncated FileVersionUE5"; return false; }
    }
    if (!get_i32(bytes, p, licensee_ver)) { err_out = "truncated LicenseeUE"; return false; }

    out.summary.legacy_ue3_version = ue3_ver;
    out.summary.ue4_version = ue4_ver;
    out.summary.ue5_version = ue5_ver;
    out.summary.licensee_version = licensee_ver;
    const bool unversioned = (ue4_ver == 0 && ue5_ver == 0 && licensee_ver == 0);
    if (layout) layout->unversioned = unversioned;
    if (unversioned && (opts.override_ue4_version > 0 || opts.override_ue5_version > 0)) {
        ue4_ver = opts.override_ue4_version;
        ue5_ver = opts.override_ue5_version;
        out.summary.ue4_version = ue4_ver;
        out.summary.ue5_version = ue5_ver;
    }

    // UE5 >= 1016 (PACKAGE_SAVED_HASH): 20-byte FIoHash + i32 TotalHeaderSize
    i32 total_header_size = 0;
    if (ue5_ver >= kUE5PackageSavedHash) {
        if (p + 20 > bytes.size()) { err_out = "truncated SavedHash"; return false; }
        if (layout) {
            layout->has_saved_hash = true;
            layout->saved_hash_pos = p;
        }
        out.summary.saved_hash_hex = bytes_to_hex(bytes.subspan(p, 20));
        p += 20;
        if (layout) {
            layout->has_total_header_size = true;
            layout->total_header_size_pos = p;
        }
        if (!get_i32(bytes, p, total_header_size)) { err_out = "truncated TotalHeaderSize"; return false; }
    }

    if (legacy_ver <= -2) {
        const size_t cv_cnt_pos = p;
        u32 cv_cnt = 0;
        if (!get_u32(bytes, p, cv_cnt)) { err_out = "truncated CustomVersion count"; return false; }
        const size_t min_stride = (legacy_ver == -2) ? 8 : 20;
        if (static_cast<size_t>(cv_cnt) > (bytes.size() - p) / min_stride) {
            err_out = "implausible CustomVersion count";
            return false;
        }
        out.summary.custom_versions.reserve(cv_cnt);
        const bool is_enum_fmt = (legacy_ver == -2);
        const bool has_friendly_name = (legacy_ver < -2 && legacy_ver >= -5);
        if (layout) {
            layout->custom_version_count_pos = cv_cnt_pos;
            layout->custom_version_count = cv_cnt;
            layout->has_custom_versions_optimized = (!is_enum_fmt && !has_friendly_name);
            layout->custom_versions.reserve(cv_cnt);
        }
        for (u32 i = 0; i < cv_cnt; ++i) {
            CustomVersionEntry cv;
            if (is_enum_fmt) {
                i32 enum_key = 0;
                if (!get_i32(bytes, p, enum_key) || !get_i32(bytes, p, cv.version)) {
                    err_out = "truncated Enum CustomVersion";
                    return false;
                }
                cv.key = "enum:" + std::to_string(enum_key);
                cv.format = CustomVersionFormat::Enums;
            } else {
                if (p + 16 > bytes.size()) { err_out = "truncated CustomVersion GUID"; return false; }
                cv.key = format_ue_guid_from_disk(bytes.subspan(p, 16));
                p += 16;
                const size_t ver_pos = p;
                if (!get_i32(bytes, p, cv.version)) {
                    err_out = "truncated CustomVersion version";
                    return false;
                }
                if (layout) {
                    layout->custom_versions.push_back({cv.key, ver_pos, cv.version});
                }
                if (has_friendly_name) {
                    if (!get_fstring(bytes, p, cv.friendly_name)) {
                        err_out = "truncated CustomVersion FriendlyName";
                        return false;
                    }
                    cv.format = CustomVersionFormat::Guids;
                } else {
                    cv.format = CustomVersionFormat::Optimized;
                }
                if (cv.friendly_name.empty()) {
                    if (const auto* known = find_known_custom_version(cv.key)) {
                        cv.friendly_name = std::string(known->short_name);
                    }
                }
            }
            out.summary.custom_versions.push_back(std::move(cv));
        }
        if (layout) {
            layout->custom_version_end = p;
        }
    }

    if (ue5_ver < kUE5PackageSavedHash) {
        if (layout) {
            layout->has_total_header_size = true;
            layout->total_header_size_pos = p;
        }
        if (!get_i32(bytes, p, total_header_size)) { err_out = "truncated TotalHeaderSize"; return false; }
    }
    out.summary.total_header_size = total_header_size;
    if (layout && total_header_size > 0) layout->total_header_size = static_cast<u64>(total_header_size);

    if (!get_fstring(bytes, p, out.summary.folder_name)) {
        err_out = "truncated PackageName";
        return false;
    }
    if (layout) layout->package_flags_pos = p;
    if (!get_u32(bytes, p, out.summary.package_flags)) {
        err_out = "truncated PackageFlags";
        return false;
    }
    const bool filter_editor_only = (out.summary.package_flags & 0x80000000u) != 0;

    auto record_off = [&](size_t pos, i32 val) {
        if (layout) layout->header_offsets.push_back(OffsetSlot{pos, val});
    };

    i32 name_cnt = 0, name_off = 0;
    const size_t name_cnt_pos = p;
    if (!get_i32(bytes, p, name_cnt)) {
        err_out = "truncated NameCount/Offset";
        return false;
    }
    const size_t name_off_pos = p;
    if (!get_i32(bytes, p, name_off)) {
        err_out = "truncated NameCount/Offset";
        return false;
    }
    if (layout) {
        layout->name_count_pos = name_cnt_pos;
        layout->name_count = name_cnt;
        layout->name_offset_pos = name_off_pos;
        layout->name_offset = name_off;
        layout->has_name_hashes = (ue4_ver >= kUE4NameHashesSerialized);
    }
    i32 sop_cnt = 0, sop_off = 0;
    if (ue5_ver >= kUE5AddSoftObjectPathList) {
        if (!get_i32(bytes, p, sop_cnt)) {
            err_out = "truncated SoftObjectPaths";
            return false;
        }
        const size_t sop_off_pos = p;
        if (!get_i32(bytes, p, sop_off)) {
            err_out = "truncated SoftObjectPaths";
            return false;
        }
        record_off(sop_off_pos, sop_off);
        if (layout) {
            layout->soft_path_count_pos = sop_off_pos - 4;
            layout->soft_path_count = sop_cnt;
            layout->soft_path_offset = sop_off;
        }
    }
    if (!filter_editor_only && ue4_ver >= kUE4LocalizationId) {
        std::string loc_id;
        if (!get_fstring(bytes, p, loc_id)) { err_out = "truncated LocalizationId"; return false; }
    }
    if (ue4_ver >= kUE4SerializeTextInPackages) {
        i32 g_cnt = 0, g_off = 0;
        if (!get_i32(bytes, p, g_cnt)) {
            err_out = "truncated GatherableTextData";
            return false;
        }
        const size_t g_off_pos = p;
        if (!get_i32(bytes, p, g_off)) {
            err_out = "truncated GatherableTextData";
            return false;
        }
        if (layout) {
            layout->gatherable_text_count_pos = g_off_pos - 4;
            layout->gatherable_text_count = g_cnt;
            layout->gatherable_text_offset = g_off;
        }
        record_off(g_off_pos, g_off);
    }
    i32 export_cnt = 0, export_off = 0;
    i32 import_cnt = 0, import_off = 0;
    if (!get_i32(bytes, p, export_cnt)) { err_out = "truncated Export/Import directory"; return false; }
    const size_t export_off_pos = p;
    if (!get_i32(bytes, p, export_off)) { err_out = "truncated Export/Import directory"; return false; }
    if (!get_i32(bytes, p, import_cnt)) { err_out = "truncated Export/Import directory"; return false; }
    const size_t import_off_pos = p;
    if (!get_i32(bytes, p, import_off)) { err_out = "truncated Export/Import directory"; return false; }
    record_off(export_off_pos, export_off);
    record_off(import_off_pos, import_off);
    if (layout) {
        layout->import_count_pos = import_off_pos - 4;
        layout->import_offset = import_off;
        layout->export_offset = export_off;
    }

    // Best-effort post-import summary metadata (MetaDataOffset, DependsOffset, AssetRegistryDataOffset)
    {
        size_t mp = p;
        auto skip_n = [&](size_t n) -> bool {
            if (n > bytes.size() - mp) return false;
            mp += n;
            return true;
        };
        auto read_engine_ver = [&](EngineVersionRecord& result) -> bool {
            if (!skip_n(6)) return false;
            auto word = [&](size_t i) { return u32(bytes[i]) | (u32(bytes[i+1]) << 8); };
            EngineVersionRecord v;
            v.major = word(mp-6);
            v.minor = word(mp-4);
            v.patch = word(mp-2);
            if (!get_u32(bytes, mp, v.changelist) || !get_fstring(bytes, mp, v.branch)) return false;
            result = std::move(v);
            return true;
        };
        bool ok = true;
        i32 meta_off = 0, dep_off = 0, ar_off = 0;
        auto read_off_slot = [&](i32& dst) -> bool {
            const size_t pos = mp;
            if (!get_i32(bytes, mp, dst)) return false;
            record_off(pos, dst);
            return true;
        };
        if (ok && ue5_ver >= kUE5VerseCells) {
            i32 import_cells = 0, export_cells = 0, offset = 0;
            ok = get_i32(bytes, mp, export_cells) && read_off_slot(offset) &&
                 get_i32(bytes, mp, import_cells) && read_off_slot(offset);
            if (layout) {
                layout->cell_import_count = import_cells;
                layout->cell_export_count = export_cells;
            }
        }
        if (ok && ue5_ver >= kUE5MetaDataSerializationOffset) ok = read_off_slot(meta_off);
        if (ok) ok = read_off_slot(dep_off);
        if (ok && ue4_ver >= kUE4AddStringAssetReferencesMap) {
            i32 count = 0, offset = 0;
            if (layout) layout->soft_package_count_pos = mp;
            ok = get_i32(bytes, mp, count) && read_off_slot(offset);
            if (layout) {
                layout->soft_package_count = count;
                layout->soft_package_offset = offset;
            }
        }
        if (ok && ue4_ver >= kUE4AddedSearchableNames) {
            i32 tmp = 0;
            ok = read_off_slot(tmp);
            if (layout) layout->searchable_names_offset = tmp;
        }
        {
            i32 tmp = 0;
            if (ok) ok = read_off_slot(tmp);  // ThumbnailTableOffset
            if (layout) layout->thumbnail_offset = tmp;
        }
        if (ok && ue5_ver >= kUE5ImportTypeHierarchies) {
            i32 count = 0, offset = 0;
            ok = get_i32(bytes, mp, count) && read_off_slot(offset);
            if (layout) {
                layout->hierarchy_count = count;
                layout->hierarchy_offset = offset;
            }
        }
        if (ok && ue5_ver < kUE5PackageSavedHash) ok = skip_n(16);  // Legacy PackageGuid
        if (ok && !filter_editor_only && ue4_ver >= kUE4AddedPackageOwner) ok = skip_n(16);
        if (ok && !filter_editor_only && ue4_ver >= kUE4AddedPackageOwner && ue4_ver < kUE4NonOuterPackageImport) {
            ok = skip_n(16);
        }
        i32 gen_cnt = 0;
        if (ok) ok = get_i32(bytes, mp, gen_cnt) && gen_cnt >= 0 &&
                     static_cast<size_t>(gen_cnt) <= (bytes.size() - mp) / 8 &&
                     skip_n(static_cast<size_t>(gen_cnt) * 8);
        if (layout && ok && gen_cnt > 0) layout->generation_name_count_pos = mp - 4;
        if (ok) {
            if (ue4_ver >= kUE4EngineVersionObject) ok = read_engine_ver(out.summary.saved_by);
            else ok = skip_n(4);
        }
        if (ok && ue4_ver >= kUE4CompatibleEngineVersion) ok = read_engine_ver(out.summary.compatible_with);
        if (ok) ok = skip_n(4);  // CompressionFlags
        i32 comp_chunks = 0;
        if (ok) {
            if (!get_i32(bytes, mp, comp_chunks)) {
                ok = false;
            } else if (comp_chunks != 0) {
                err_out = "package-level compression unsupported";
                return false;
            }
        }
        if (ok) ok = skip_n(4);  // PackageSource
        i32 add_pkgs = 0;
        if (ok) ok = get_i32(bytes, mp, add_pkgs) && add_pkgs >= 0 &&
                     static_cast<size_t>(add_pkgs) <= bytes.size() - mp;
        for (i32 i = 0; ok && i < add_pkgs; ++i) {
            std::string tmp;
            ok = get_fstring(bytes, mp, tmp);
        }
        if (ok && legacy_ver > -7) ok = skip_n(4);  // NumTextureAllocations
        const size_t ar_pos = mp;
        if (ok) ok = get_i32(bytes, mp, ar_off);
        if (ok) {
            record_off(ar_pos, ar_off);
            out.summary.metadata_offset = meta_off;
            out.summary.depends_offset = dep_off;
            if (ar_off >= 0 && static_cast<size_t>(ar_off) < bytes.size()) {
                out.summary.asset_registry_offset = ar_off;
                if (layout && ar_off > 0 && static_cast<size_t>(ar_off) + 8 <= bytes.size()) {
                    layout->has_asset_registry_offset = true;
                    layout->has_registry_dependencies = ue4_ver >= kUE4AssetRegistryDependencyFlags;
                    layout->asset_registry_offset_pos = ar_pos;
                    layout->asset_registry_offset = ar_off;
                }
            }
            if (layout) {
                std::int64_t bulk_off = -1;
                const size_t bulk_pos = mp;
                if (get_i64_le(bytes, mp, bulk_off)) {
                    layout->has_bulk_data_start = true;
                    layout->bulk_data_start_pos = bulk_pos;
                    layout->bulk_data_start_offset = bulk_off;
                    bool tok = true;
                    if (tok && ue4_ver >= kUE4WorldLevelInfo) {
                        i32 wt_off = 0;
                        tok = read_off_slot(wt_off);
                        layout->world_tile_offset = wt_off;
                    }
                    if (tok && ue4_ver >= kUE4ChangedChunkIdToArray) {
                        i32 chunk_cnt = 0;
                        tok = get_i32(bytes, mp, chunk_cnt) && chunk_cnt >= 0 &&
                              static_cast<size_t>(chunk_cnt) <= (bytes.size() - mp) / 4 &&
                              skip_n(static_cast<size_t>(chunk_cnt) * 4);
                    } else if (tok && ue4_ver >= kUE4AddedChunkId) {
                        tok = skip_n(4);
                    }
                    if (tok && ue4_ver >= kUE4PreloadDependencies) {
                        i32 pd_cnt = 0, pd_off = 0;
                        tok = get_i32(bytes, mp, pd_cnt) && read_off_slot(pd_off);
                        layout->preload_count = pd_cnt;
                        layout->preload_offset = pd_off;
                    }
                    if (tok && ue5_ver >= kUE5NamesReferencedFromExportData) {
                        i32 nr_cnt = 0;
                        const size_t nr_pos = mp;
                        if (get_i32(bytes, mp, nr_cnt)) {
                            layout->has_names_ref_count = true;
                            layout->names_ref_count_pos = nr_pos;
                            layout->names_ref_count = nr_cnt;
                        } else {
                            tok = false;
                        }
                    }
                    if (tok && ue5_ver >= kUE5PayloadToc) {
                        std::int64_t pt_off = -1;
                        const size_t pt_pos = mp;
                        if (get_i64_le(bytes, mp, pt_off)) {
                            layout->has_payload_toc = true;
                            layout->payload_toc_pos = pt_pos;
                            layout->payload_toc_offset = pt_off;
                        } else {
                            tok = false;
                        }
                    }
                    if (tok && ue5_ver >= kUE5DataResources) {
                        i32 dr_off = -1;
                        const size_t dr_pos = mp;
                        if (get_i32(bytes, mp, dr_off)) {
                            layout->has_data_resource = true;
                            layout->data_resource_pos = dr_pos;
                            layout->data_resource_offset = dr_off;
                        }
                    }
                }
            }
        }
    }

    // Sanity checks on table counts/offsets
    auto bad_cnt = [&](i32 c, size_t stride) { return c < 0 || static_cast<size_t>(c) > bytes.size() / stride; };
    auto bad_off = [&](i32 o, i32 c) {
        return c > 0 && (o < 0 || static_cast<size_t>(o) >= bytes.size());
    };
    if (bad_cnt(name_cnt, 4) || bad_cnt(import_cnt, 28) || bad_cnt(export_cnt, 44) ||
        bad_off(name_off, name_cnt) || bad_off(import_off, import_cnt) ||
        bad_off(export_off, export_cnt)) {
        err_out = "implausible table counts/offsets";
        return false;
    }

    // 1. NameMap (hashes serialized only when UE4Ver >= 504)
    size_t np = static_cast<size_t>(name_off);
    out.names.reserve(static_cast<size_t>(name_cnt));
    for (i32 i = 0; i < name_cnt; ++i) {
        std::string s;
        if (!get_fstring(bytes, np, s)) { err_out = "truncated UE NameMap"; return false; }
        if (ue4_ver >= kUE4NameHashesSerialized) {
            if (np + 4 > bytes.size()) { err_out = "truncated NameMap hashes"; return false; }
            np += 4;  // NonCasePreservingHash (u16) + CasePreservingHash (u16)
        }
        out.names.push_back(std::move(s));
    }
    if (layout) layout->name_map_end = np;

    auto read_fname = [&](size_t& cur, std::string& dst) -> bool {
        u32 idx = 0, num = 0;
        if (!get_u32(bytes, cur, idx) || !get_u32(bytes, cur, num)) return false;
        if (idx >= out.names.size()) return false;
        dst = out.names[idx];
        if (num > 0) dst += "_" + std::to_string(num - 1);
        return true;
    };

    // 1b. SoftObjectPaths table (UE5 >= 1008)
    if (sop_cnt > 0 && sop_off > 0 && static_cast<size_t>(sop_off) < bytes.size() &&
        static_cast<size_t>(sop_cnt) <= bytes.size() / 4) {
        size_t sp = static_cast<size_t>(sop_off);
        out.soft_object_paths.reserve(static_cast<size_t>(sop_cnt));
        bool sop_ok = true;
        for (i32 i = 0; i < sop_cnt && sop_ok; ++i) {
            std::string path;
            if (ue5_ver >= kUE5SoftObjectPathRemoveAssetPathFNames) {
                std::string pkg_part, asset_part;
                if (!read_fname(sp, pkg_part) || !read_fname(sp, asset_part)) {
                    sop_ok = false;
                    break;
                }
                path = (asset_part.empty() || asset_part == "None")
                           ? pkg_part
                           : (pkg_part + "." + asset_part);
            } else {
                if (!read_fname(sp, path)) { sop_ok = false; break; }
            }
            std::string sub_path;
            if (!get_fstring(bytes, sp, sub_path)) { sop_ok = false; break; }
            if (!sub_path.empty()) path += ":" + sub_path;
            if (path == "None") path.clear();
            out.soft_object_paths.push_back(std::move(path));
        }
        if (!sop_ok) out.soft_object_paths.clear();
        else if (layout) layout->soft_path_end = sp;
    }

    // 2. ImportMap
    size_t ip = static_cast<size_t>(import_off);
    out.imports.reserve(static_cast<size_t>(import_cnt));
    for (i32 i = 0; i < import_cnt; ++i) {
        ImportEntry ie;
        if (!read_fname(ip, ie.class_package) ||
            !read_fname(ip, ie.class_name) ||
            !get_i32(bytes, ip, ie.outer_index) ||
            !read_fname(ip, ie.object_name)) {
            err_out = "truncated UE ImportMap";
            return false;
        }
        if (ue4_ver >= kUE4NonOuterPackageImport) {
            if (!read_fname(ip, ie.package_name)) {
                err_out = "truncated Import PackageName";
                return false;
            }
        }
        if (ue5_ver >= kUE5OptionalResources) {
            u32 b_opt = 0;
            if (!get_u32(bytes, ip, b_opt)) {
                err_out = "truncated Import bImportOptional";
                return false;
            }
            ie.is_optional = (b_opt != 0);
        }
        out.imports.push_back(std::move(ie));
    }

    // 3. ExportMap (version-gated across UE4.0 - UE5.8)
    size_t ep = static_cast<size_t>(export_off);
    out.exports.reserve(static_cast<size_t>(export_cnt));
    if (layout) layout->exports.reserve(static_cast<size_t>(export_cnt));
    for (i32 i = 0; i < export_cnt; ++i) {
        ExportEntry ee;
        ExportOffsetRecord rec;
        u64 serial_size = 0, serial_off = 0;
        if (!get_i32(bytes, ep, ee.class_index) || !get_i32(bytes, ep, ee.super_index)) {
            err_out = "truncated UE ExportMap";
            return false;
        }
        if (ue4_ver >= kUE4TemplateIndexInExports) {
            if (!get_i32(bytes, ep, ee.template_index)) {
                err_out = "truncated TemplateIndex";
                return false;
            }
        }
        if (!get_i32(bytes, ep, ee.outer_index) ||
            !read_fname(ep, ee.object_name) ||
            !get_u32(bytes, ep, ee.object_flags)) {
            err_out = "truncated Export header";
            return false;
        }
        if (ue4_ver < kUE464BitExportSerialSizes) {
            rec.is_64bit = false;
            rec.serial_size_pos = ep;
            i32 ss = 0, so = 0;
            if (!get_i32(bytes, ep, ss)) {
                err_out = "truncated 32-bit Export serial offsets";
                return false;
            }
            rec.serial_offset_pos = ep;
            if (!get_i32(bytes, ep, so) || ss < 0 || so < 0) {
                err_out = "truncated 32-bit Export serial offsets";
                return false;
            }
            serial_size = static_cast<u64>(ss);
            serial_off = static_cast<u64>(so);
        } else {
            rec.is_64bit = true;
            rec.serial_size_pos = ep;
            if (!get_u64(bytes, ep, serial_size)) {
                err_out = "truncated 64-bit Export serial offsets";
                return false;
            }
            rec.serial_offset_pos = ep;
            if (!get_u64(bytes, ep, serial_off)) {
                err_out = "truncated 64-bit Export serial offsets";
                return false;
            }
        }
        rec.serial_size = serial_size;
        rec.serial_offset = serial_off;
        // bForcedExport, bNotForClient, bNotForServer (3 * u32)
        if (ep + 12 > bytes.size()) { err_out = "truncated Export flags"; return false; }
        ep += 12;
        if (ue5_ver < kUE5RemoveExportPackageGuid) {
            if (ep + 16 > bytes.size()) { err_out = "truncated Export PackageGuid"; return false; }
            ep += 16;  // PackageGuid
        }
        if (ue5_ver >= kUE5TrackIsInherited) {
            if (ep + 4 > bytes.size()) { err_out = "truncated Export bIsInheritedInstance"; return false; }
            ep += 4;
        }
        // PackageFlags (u32)
        if (ep + 4 > bytes.size()) { err_out = "truncated Export PackageFlags"; return false; }
        ep += 4;
        if (ue4_ver >= kUE4LoadForEditorGame) {
            if (ep + 4 > bytes.size()) { err_out = "truncated Export bNotAlwaysLoadedForEditorGame"; return false; }
            ep += 4;
        }
        if (ue4_ver >= kUE4CookedAssetsInEditor) {
            if (ep + 4 > bytes.size()) { err_out = "truncated Export bIsAsset"; return false; }
            ep += 4;
        }
        if (ue5_ver >= kUE5OptionalResources) {
            if (ep + 4 > bytes.size()) { err_out = "truncated Export bGeneratePublicHash"; return false; }
            ep += 4;
        }
        if (ue4_ver >= kUE4PreloadDependencies) {
            if (ep + 20 > bytes.size()) { err_out = "truncated Export PreloadDependencies"; return false; }
            ep += 20;  // 5 * i32
        }
        if (!unversioned && ue5_ver >= kUE5ScriptSerializationOffset) {
            rec.has_script_offsets = true;
            rec.script_start_pos = ep;
            if (!get_u64(bytes, ep, ee.script_start_offset)) {
                err_out = "truncated Export ScriptSerialization offsets";
                return false;
            }
            rec.script_end_pos = ep;
            if (!get_u64(bytes, ep, ee.script_end_offset)) {
                err_out = "truncated Export ScriptSerialization offsets";
                return false;
            }
            rec.script_start = ee.script_start_offset;
            rec.script_end = ee.script_end_offset;
        }

        if (serial_off > bytes.size() || serial_size > bytes.size() - serial_off) {
            err_out = "export " + std::to_string(i) + " is outside this file (truncated or split package)";
            return false;
        }
        ee.serial_offset = serial_off;
        ee.raw_tail.assign(bytes.begin() + static_cast<std::ptrdiff_t>(serial_off),
                           bytes.begin() + static_cast<std::ptrdiff_t>(serial_off + serial_size));
        out.exports.push_back(std::move(ee));
        if (layout) layout->exports.push_back(rec);
    }
    if (layout) {
        std::string terr;
        layout->file_size = bytes.size();
        layout->has_trailer = inspect_package_trailer(bytes, layout->trailer, terr);
        if (layout->has_trailer) {
            out.payload_ids.reserve(layout->trailer.payloads.size());
            for (const auto& p : layout->trailer.payloads) out.payload_ids.push_back(p.id_hex);
        }
    } else {
        PackageTrailerLayout tr;
        std::string terr;
        if (inspect_package_trailer(bytes, tr, terr)) {
            out.payload_ids.reserve(tr.payloads.size());
            for (const auto& p : tr.payloads) out.payload_ids.push_back(p.id_hex);
        }
    }
    if (!unversioned && out.reflection && out.summary.folder_name == "None")
        out.registered_blueprint_package = blueprint_package(bytes, out);
    return true;
}

static void relocate_trailer_layout(RealPackageLayout& layout, i64 insert_pos, i64 delta) {
    if (!layout.has_trailer || delta == 0) return;
    if (static_cast<i64>(layout.trailer.trailer_offset) >= insert_pos) {
        layout.trailer.trailer_offset = static_cast<u64>(static_cast<i64>(layout.trailer.trailer_offset) + delta);
        layout.trailer.payload_segment_offset = static_cast<u64>(static_cast<i64>(layout.trailer.payload_segment_offset) + delta);
    }
    for (auto& rec : layout.trailer.payloads) {
        if (static_cast<i64>(rec.offset_field_pos) >= insert_pos) {
            rec.offset_field_pos = static_cast<u64>(static_cast<i64>(rec.offset_field_pos) + delta);
        }
    }
}

static void write_u64_at(std::vector<u8>& buf, u64 pos, u64 val);
static void write_i64_at(std::vector<u8>& buf, u64 pos, i64 val);
static void write_i32_at(std::vector<u8>& buf, u64 pos, i32 val);

static bool apply_insert_relocations(std::vector<u8>& result,
                                     RealPackageLayout& layout,
                                     i64 insert_pos,
                                      i32 delta,
                                      bool shift_name_offset,
                                      bool remove_dependency = false,
                                      size_t registry_value = 0,
                                      bool last_export = false) {
    if (delta < 0) {
        const bool names = insert_pos == i64(layout.name_map_end) && insert_pos + delta >= layout.name_offset;
        const bool paths = insert_pos == i64(layout.soft_path_end) && delta == -20 && insert_pos + delta >= layout.soft_path_offset;
        const bool soft_package = remove_dependency && delta == -8 && layout.soft_package_count > 1 &&
            insert_pos == layout.searchable_names_offset && insert_pos == i64(layout.soft_package_offset) + i64(layout.soft_package_count) * 8;
        const bool dependency = remove_dependency && insert_pos + delta >= layout.import_offset &&
            ((insert_pos == layout.export_offset && delta >= -120) || (insert_pos > layout.export_offset && delta == -4) || soft_package) &&
            std::ranges::none_of(layout.header_offsets, [&](const auto& slot) {
                return (slot.value > insert_pos + delta && slot.value < insert_pos) ||
                       (soft_package && (slot.value == insert_pos + delta || (i64(slot.pos) >= insert_pos + delta && i64(slot.pos) < insert_pos)));
            });
        const bool registry = registry_value && layout.has_registry_dependencies && layout.asset_registry_offset > 0 &&
            i64(registry_value) > i64(layout.asset_registry_offset) + 8 && i64(registry_value) < insert_pos + delta &&
            std::ranges::none_of(layout.header_offsets, [&](const auto& slot) {
                return (slot.value >= i64(registry_value) && slot.value < insert_pos) ||
                       (slot.pos >= registry_value && i64(slot.pos) < insert_pos);
            });
        const bool subobject = last_export && remove_dependency && (delta == -112 || delta == -104 || delta == -96 ||
            (delta == -68 && !layout.exports.empty() && !layout.exports.front().is_64bit)) &&
            insert_pos == layout.export_offset - i64(layout.exports.size() + 1) * delta &&
            std::ranges::none_of(layout.header_offsets, [&](const auto& slot) {
                return (slot.value >= insert_pos + delta && slot.value < insert_pos) ||
                       (i64(slot.pos) >= insert_pos + delta && i64(slot.pos) < insert_pos);
            });
        if (shift_name_offset || (!names && !paths && !dependency && !registry && !subobject) ||
            insert_pos > i64(layout.total_header_size)) return false;
    } else {
        if (!delta || layout.total_header_size > u64(INT32_MAX - delta) ||
            layout.name_offset > INT32_MAX - delta || layout.data_resource_offset > INT32_MAX - delta ||
            layout.asset_registry_offset > INT32_MAX - delta || layout.bulk_data_start_offset > INT64_MAX - delta ||
            layout.payload_toc_offset > INT64_MAX - delta) return false;
        for (const auto& slot : layout.header_offsets) if (slot.value > INT32_MAX - delta) return false;
        for (const auto& rec : layout.exports) {
            if (!rec.is_64bit && rec.serial_offset > u64(INT32_MAX - delta)) return false;
        }
    }
    auto shift_pos = [&](u64 pos) -> u64 {
        return static_cast<i64>(pos) >= insert_pos ? u64(i64(pos) + delta) : pos;
    };
    if (layout.has_total_header_size) {
        layout.total_header_size_pos = shift_pos(layout.total_header_size_pos);
        write_i32_at(result, layout.total_header_size_pos,
                     static_cast<i32>(layout.total_header_size) + delta);
    }
    if (shift_name_offset && layout.name_offset >= insert_pos) {
        write_i32_at(result, shift_pos(layout.name_offset_pos), layout.name_offset + delta);
    }
    for (const auto& slot : layout.header_offsets) {
        if (slot.value >= insert_pos) {
            write_i32_at(result, shift_pos(slot.pos), slot.value + delta);
        }
    }
    for (const auto& rec : layout.exports) {
        if (static_cast<i64>(rec.serial_offset) >= insert_pos) {
            const u64 off_pos = shift_pos(rec.serial_offset_pos);
            if (rec.is_64bit) {
                write_u64_at(result, off_pos, shift_pos(rec.serial_offset));
            } else {
                write_i32_at(result, off_pos, static_cast<i32>(rec.serial_offset) + delta);
            }
        }
    }
    auto shift_i64 = [&](bool present, u64& pos, i64& off) {
        if (!present) return;
        pos = shift_pos(pos);
        if (off >= insert_pos) {
            off += delta;
            write_i64_at(result, pos, off);
        }
    };
    shift_i64(layout.has_bulk_data_start, layout.bulk_data_start_pos, layout.bulk_data_start_offset);
    shift_i64(layout.has_payload_toc, layout.payload_toc_pos, layout.payload_toc_offset);
    if (layout.has_data_resource) {
        layout.data_resource_pos = shift_pos(layout.data_resource_pos);
        if (layout.data_resource_offset > 0 && layout.data_resource_offset >= insert_pos) {
            layout.data_resource_offset += delta;
            write_i32_at(result, layout.data_resource_pos, layout.data_resource_offset);
        }
    }
    if (layout.has_asset_registry_offset && layout.has_registry_dependencies && (layout.asset_registry_offset >= insert_pos || registry_value)) {
        const auto new_ar = size_t(shift_pos(layout.asset_registry_offset));
        if (new_ar + 8 <= result.size()) {
            i64 ar_dep_off = -1;
            std::memcpy(&ar_dep_off, result.data() + new_ar, 8);
            if (ar_dep_off >= insert_pos) {
                if (delta > 0 && ar_dep_off > INT64_MAX - delta) return false;
                ar_dep_off += delta;
                write_i64_at(result, new_ar, ar_dep_off);
            }
        }
    }
    relocate_trailer_layout(layout, insert_pos, delta);
    return true;
}

bool read_ue_uasset(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                    const PackageReadOptions& opts) {
    if (!read_ue_uasset_inner(bytes, out, err_out, opts, nullptr)) return false;
    out.undo_source = opts.undo ? package_blake3(bytes) : std::string{};
    return true;
}

bool inspect_real_package_layout(std::span<const u8> bytes,
                                 RealPackageLayout& layout_out,
                                 std::string& err_out,
                                 const PackageReadOptions& opts) {
    PackageData pkg;
    return read_ue_uasset_inner(bytes, pkg, err_out, opts, &layout_out);
}

static bool package_saved_hash(std::span<const u8> bytes, const RealPackageLayout& layout, std::array<u8, 20>& digest) {
    size_t hash_end = bytes.size();
    if (layout.has_payload_toc && layout.payload_toc_offset > 0) {
        if (u64(layout.payload_toc_offset) > bytes.size()) return false;
        hash_end = static_cast<size_t>(layout.payload_toc_offset);
    }
    if (layout.saved_hash_pos > hash_end || hash_end - layout.saved_hash_pos < digest.size()) return false;
    const auto rest = layout.saved_hash_pos + digest.size();
    constexpr std::array<u8, 20> zero{};
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, bytes.data(), layout.saved_hash_pos);
    blake3_hasher_update(&hasher, zero.data(), zero.size());
    blake3_hasher_update(&hasher, bytes.data() + rest, hash_end - rest);
    blake3_hasher_finalize(&hasher, digest.data(), digest.size());
    return true;
}

bool update_package_saved_hash(std::span<u8> bytes, const RealPackageLayout& layout) {
    if (!layout.has_saved_hash) return true;
    std::array<u8, 20> digest;
    if (!package_saved_hash(bytes, layout, digest)) return false;
    std::memcpy(bytes.data() + layout.saved_hash_pos, digest.data(), digest.size());
    return true;
}

static void write_u64_at(std::vector<u8>& buf, u64 pos, u64 val) {
    std::memcpy(buf.data() + static_cast<size_t>(pos), &val, 8);
}

static void write_i64_at(std::vector<u8>& buf, u64 pos, i64 val) {
    std::memcpy(buf.data() + static_cast<size_t>(pos), &val, 8);
}

static void write_i32_at(std::vector<u8>& buf, u64 pos, i32 val) {
    std::memcpy(buf.data() + static_cast<size_t>(pos), &val, 4);
}

static bool valid_legacy_directory(const PackageData& pkg, const RealPackageLayout& layout, std::span<const u8> source) {
    if (pkg.summary.ue5_version != kUE5PayloadToc || !layout.has_bulk_data_start || layout.payload_toc_offset <= 0 ||
        layout.bulk_data_start_offset < layout.payload_toc_offset || u64(layout.bulk_data_start_offset) > source.size()) return false;
    const auto start = u64(layout.payload_toc_offset), bulk = u64(layout.bulk_data_start_offset);
    u64 end = layout.total_header_size;
    for (const auto& exp : layout.exports) if (exp.serial_size) end = std::max(end, exp.serial_offset + exp.serial_size);
    if (start != end || bulk - start < 8) return false;
    const auto bytes = source.subspan(start, bulk - start);
    size_t pos = 0;
    u32 version, count;
    return get_u32(bytes, pos, version) && !version && get_u32(bytes, pos, count) && count <= 1'000'000 &&
           8 + u64(count) * 36 == bytes.size();
}

static bool check_write_layout(const PackageData& pkg, const RealPackageLayout& layout,
                               std::span<const u8> source, std::string& error) {
    const size_t file_size = source.size();
    if (!layout.has_trailer && file_size >= 20) {
        u64 footer;
        std::memcpy(&footer, source.data() + file_size - 20, 8);
        if (footer == 0x29BFCA045138DE76ull) { error = "invalid package trailer; refusing to write"; return false; }
    }
    if (layout.unversioned || (pkg.summary.package_flags & 0x80002200u)) {
        error = "cooked, editor-filtered or unversioned package is read-only";
        return false;
    }
    if ((layout.has_payload_toc && layout.payload_toc_offset > 0 && !layout.has_trailer &&
         !valid_legacy_directory(pkg, layout, source)) ||
        (layout.has_trailer && (layout.trailer.trailer_offset < layout.total_header_size ||
         (layout.has_payload_toc && layout.payload_toc_offset != i64(layout.trailer.trailer_offset))))) {
        error = "package trailer does not match the payload directory offset"; return false;
    }
    if (!layout.total_header_size || layout.total_header_size > file_size ||
        layout.name_map_end > layout.total_header_size || !layout.has_bulk_data_start ||
        (pkg.summary.ue5_version >= kUE5PayloadToc && !layout.has_payload_toc) ||
        (pkg.summary.ue5_version >= kUE5DataResources && !layout.has_data_resource)) {
        error = "incomplete package header layout; refusing to write";
        return false;
    }
    std::vector<std::pair<u64, u64>> ranges;
    for (const auto& r : layout.exports) {
        if (r.serial_offset_pos + (r.is_64bit ? 8 : 4) > layout.total_header_size ||
            (r.has_script_offsets && r.script_end_pos + 8 > layout.total_header_size) ||
            (r.serial_size && r.serial_offset < layout.total_header_size) ||
            r.script_start > r.script_end || r.script_end > r.serial_size) {
            error = "invalid export table, byte range or script offsets";
            return false;
        }
        if (r.serial_size) ranges.emplace_back(r.serial_offset, r.serial_offset + r.serial_size);
    }
    std::sort(ranges.begin(), ranges.end());
    for (size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].first < ranges[i-1].second) { error = "overlapping export byte ranges"; return false; }
    }
    if (layout.has_trailer && !ranges.empty() && ranges.back().second > layout.trailer.trailer_offset) {
        error = "export overlaps package trailer";
        return false;
    }
    if (layout.has_saved_hash) {
        std::array<u8, 20> digest;
        if (!package_saved_hash(source, layout, digest) || !std::ranges::equal(digest, source.subspan(layout.saved_hash_pos, 20))) {
            error = "SavedHash mismatch; refusing to rewrite corrupted package"; return false;
        }
    }
    return !layout.has_trailer || validate_local_payload_headers(source, layout.trailer, error);
}

bool inspect_writable_package_layout(std::span<const u8> bytes, RealPackageLayout& layout_out,
                                     std::string& error, const PackageReadOptions& opts) {
    PackageData pkg;
    RealPackageLayout layout;
    if (!read_ue_uasset_inner(bytes, pkg, error, opts, &layout) || !check_write_layout(pkg, layout, bytes, error)) return false;
    layout_out = std::move(layout);
    return true;
}

static bool check_export_relocation(const PackageData& pkg, const RealPackageLayout& layout,
                                    size_t file_size, std::string& error, std::span<const u8> verified = {},
                                    u64* relative_end = nullptr) {
    const u64 bulk_end = layout.has_trailer ? layout.trailer.trailer_offset : file_size;
    if (verified.empty() && !layout.has_trailer && layout.payload_toc_offset > 0 && layout.bulk_data_start_offset - layout.payload_toc_offset > 8) {
        error = "cannot relocate absolute or unrecognized legacy payload offsets"; return false;
    }
    u64 data_start = layout.total_header_size;
    for (const auto& e : layout.exports) if (e.serial_size) data_start = std::max(data_start, e.serial_offset + e.serial_size);
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        if (i < verified.size() && verified[i]) continue;
        const auto& exp = pkg.exports[i];
        if (exp.class_index >= 0 || size_t(-(exp.class_index + 1)) >= pkg.imports.size()) continue;
        const auto& type = pkg.imports[-(exp.class_index + 1)];
        const auto& name = type.object_name;
        const bool texture = name == "Texture2D" || name == "TextureCube" || name == "Texture2DArray" ||
                             name == "TextureCubeArray" || name == "VolumeTexture";
        const bool target = name == "TextureRenderTarget2D" && pkg.summary.find_custom_version("UE5MainStream") >= 42 &&
                            !layout.has_trailer && layout.bulk_data_start_offset > 0 && u64(layout.bulk_data_start_offset) < bulk_end;
        const bool mesh = name == "StaticMesh" || name == "StaticMeshDescriptionBulkData" ||
                          name == "SkeletalMeshDescriptionBulkData";
        const bool physics = name == "BodySetup" || name == "SkeletalBodySetup" ||
                             name == "NavCollision" || name == "PhysicsAsset";
        const bool landscape = name == "LandscapeHeightfieldCollisionComponent";
        const bool sound = name == "SoundWave";
        if (!texture && !target && !mesh && !physics && !landscape && !sound) continue;
        const std::string_view module = landscape ? "/Script/Landscape" :
                                        name == "NavCollision" ? "/Script/NavigationSystem" : "/Script/Engine";
        if (type.outer_index < 0 && size_t(-(type.outer_index + 1)) < pkg.imports.size() &&
            pkg.imports[-(type.outer_index + 1)].object_name != module) continue;
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        const auto ctx = TailReadResult{}.context(pkg, exp);
        if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || !skip_object_guid(tail) ||
            target || (texture && !texture_tail_allows_relocation(tail, ctx, &layout)) ||
            (mesh && !mesh_tail_allows_relocation(name, tail, ctx, &layout)) ||
            (physics && !physics_tail_allows_relocation(name, tail, ctx)) ||
            (sound && !sound_tail_allows_relocation(tail, ctx, &layout, file_size)) ||
            (landscape && (layout.bulk_data_start_offset < 0 || u64(layout.bulk_data_start_offset) < data_start ||
                           u64(layout.bulk_data_start_offset) > bulk_end ||
                           !landscape_collision_tail_allows_relocation(tail, ctx, bulk_end - layout.bulk_data_start_offset, relative_end)))) {
            error = "cannot relocate absolute or unrecognized " + (texture ? std::string("texture source") : name) + " offsets";
            return false;
        }
    }
    return true;
}

namespace {
bool texture_companion(const PackageData& pkg, std::span<const u8> bytes, bool metadata) {
    size_t pos = 0;
    std::string text;
    u32 name, number, guid;
    if (!metadata && !get_fstring(bytes, pos, text)) return false;
    if (!get_u32(bytes, pos, name) || name >= pkg.names.size() || pkg.names[name] != "None" ||
        !get_u32(bytes, pos, number) || number || !get_u32(bytes, pos, guid) || guid) return false;
    if (metadata) {
        u32 objects, entries;
        if (!get_u32(bytes, pos, objects) || objects || !get_u32(bytes, pos, entries) ||
            entries > (bytes.size() - pos) / 12) return false;
        for (u32 i = 0; i < entries; ++i) {
            if (!get_u32(bytes, pos, name) || name >= pkg.names.size() || !get_u32(bytes, pos, number) ||
                number || !get_fstring(bytes, pos, text)) return false;
        }
    }
    return pos == bytes.size();
}

struct VerifiedBulk {
    struct Pointer {
        size_t owner, field;
        u64 relative, raw;
        std::span<const u8> tail;

        size_t from_end() const { return tail.size() - field; }
        std::span<const u8> id() const { return tail.subspan(field - 28, 20); }
    };
    std::vector<Pointer> pointers;
    std::span<const u8> suffix;
    size_t directory_size = 0;
    i64 directory_bias = 0;

    bool matches(const VerifiedBulk& moved) const {
        if (directory_size != moved.directory_size || suffix.size() != moved.suffix.size() ||
            !std::ranges::equal(suffix.subspan(directory_size), moved.suffix.subspan(directory_size))) return false;
        return std::ranges::equal(pointers, moved.pointers, [](const Pointer& a, const Pointer& b) {
            return a.owner == b.owner && a.relative == b.relative && a.field == b.field && a.from_end() == b.from_end() &&
                   std::ranges::equal(a.tail.first(a.field), b.tail.first(b.field)) &&
                   std::ranges::equal(a.tail.subspan(a.field + 8), b.tail.subspan(b.field + 8));
        });
    }

    bool buffers(std::span<const u8> file, size_t start, u64 relative_end) {
        if (pointers.empty() || pointers.front().relative != relative_end ||
            (directory_size && directory_size != 8 + pointers.size() * 36)) return false;
        const auto data = suffix.subspan(directory_size, suffix.size() - directory_size - 4);
        std::string error;
        for (size_t i = 0; i < pointers.size(); ++i) {
            const auto& p = pointers[i];
            const auto end = i + 1 < pointers.size() ? pointers[i + 1].relative : data.size();
            if (end > data.size() || p.relative >= end || end - p.relative < 64) return false;
            const auto buffer = data.subspan(p.relative, end - p.relative);
            if (!buffer[8] && (buffer[9] || buffer[10] || buffer[11])) return false;
            if ((buffer[8] && (p.tail[p.field - 48] & 16)) || (!p.raw && buffer[8])) return false;
            const auto id = p.raw ? p.id() : buffer.subspan(32, 20);
            if (!validate_local_buffer(buffer, {bytes_to_hex(id), start + p.relative, buffer.size(), p.raw}, error)) return false;
            if (directory_size) {
                size_t pos = 8 + i * 36;
                if (!std::ranges::equal(p.id(), suffix.subspan(pos, 20))) return false;
                pos += 20;
                u64 target, size;
                if (!get_u64(suffix, pos, target) || !target || target > INT64_MAX || start + p.relative > INT64_MAX ||
                    !get_u64(suffix, pos, size) || size != p.raw) return false;
                const auto bias = i64(target) - i64(start + p.relative);
                if (i && bias != directory_bias) return false;
                directory_bias = bias;
            }
        }
        size_t pos = file.size() - 4;
        u32 magic;
        return get_u32(file, pos, magic) && magic == kUePackageMagic;
    }

    bool inspect(const PackageData& pkg, const RealPackageLayout& layout, std::span<const u8> file) {
        const auto& s = pkg.summary;
        const auto main = s.find_custom_version("UE5MainStream");
        const auto v = s.ue5_version;
        const bool supported = s.legacy_file_version == -7 ? v == 0 && main == 54 && !layout.has_payload_toc :
            s.legacy_file_version == -8 && layout.has_payload_toc &&
            ((v == 1002 && (main == 57 || main == 58)) || (v == 1003 && main == 58) || (v == 1004 && main == 59));
        if (!supported || s.ue4_version != 522 || s.licensee_version || pkg.exports.empty() || layout.has_trailer ||
            layout.exports.size() != pkg.exports.size() || !layout.has_bulk_data_start || layout.bulk_data_start_offset < 0 ||
            file.size() < 68 || u64(layout.bulk_data_start_offset) > file.size() - 68) return false;
        const size_t start = layout.bulk_data_start_offset;
        if (layout.payload_toc_offset > 0) {
            if (!valid_legacy_directory(pkg, layout, file)) return false;
            directory_size = start - size_t(layout.payload_toc_offset);
        } else if (layout.has_payload_toc && layout.payload_toc_offset != -1) return false;
        auto imported = [&](i32 index) -> const ImportEntry* {
            if (index >= 0 || size_t(-(index + 1)) >= pkg.imports.size()) return nullptr;
            const auto& entry = pkg.imports[-(index + 1)];
            if (entry.class_package != "/Script/CoreUObject" || entry.package_name != "None" || entry.is_optional) return nullptr;
            return &entry;
        };
        std::vector<u8> verified(pkg.exports.size());
        u64 cursor = layout.total_header_size;
        bool standalone = false;
        std::string error;
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto& exp = pkg.exports[i];
            if (exp.serial_offset != cursor || exp.raw_tail.empty() || cursor > file.size() || exp.raw_tail.size() > file.size() - cursor) return false;
            cursor += exp.raw_tail.size();
            const auto* type = imported(exp.class_index);
            if (!type) continue;
            const auto& name = type->object_name;
            const bool texture = name == "Texture2D" || name == "TextureCube" || name == "VolumeTexture";
            const bool render_target = name == "TextureRenderTarget2D";
            const bool mesh = name == "StaticMeshDescriptionBulkData" || name == "SkeletalMeshDescriptionBulkData";
            if (!texture && !mesh && !render_target) continue;
            const auto* module = imported(type->outer_index);
            if (type->class_name != "Class" || exp.super_index || exp.template_index || !module ||
                module->class_name != "Package" || module->outer_index || module->object_name != "/Script/Engine" ||
                exp.outer_index < 0 || size_t(exp.outer_index) > pkg.exports.size() || size_t(exp.outer_index) == i + 1) return false;
            TaggedPropertyBlock block;
            std::span<const u8> tail;
            const auto ctx = TailReadResult{}.context(pkg, exp);
            if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || !skip_object_guid(tail)) return false;
            if (render_target) {
                if (v != 1004 || tail.size() != 58 ||
                    !std::ranges::all_of(tail.first(50), [](u8 b) { return !b; })) return false;
            } else if (!(texture ? absolute_texture_source(tail, ctx) : absolute_mesh_description(tail, ctx))) return false;
            const size_t field = mesh ? 48 : 50;
            size_t pos = field - 8;
            u64 raw, target;
            if (!get_u64(tail, pos, raw) || !get_u64(tail, pos, target) || target < start || target > file.size() - 68 ||
                (texture && !raw) || (raw && std::ranges::all_of(tail.subspan(field - 44, 16), [](u8 b) { return !b; }))) return false;
            if (!exp.outer_index) {
                if (!(texture || render_target) || i + 1 != pkg.exports.size() || i > 2) return false;
                standalone = true;
            }
            pointers.push_back({i, field, target - start, raw, tail});
            verified[i] = 1;
        }
        if (pointers.empty() || cursor != start - directory_size) return false;
        if (standalone) {
            bool metadata = false, import_data = false;
            for (size_t i = 0; i + 1 < pkg.exports.size(); ++i) {
                const auto& exp = pkg.exports[i];
                const auto* type = imported(exp.class_index);
                if (!type || type->class_name != "Class" || exp.super_index || exp.template_index) return false;
                const auto* module = imported(type->outer_index);
                if (!module || module->class_name != "Package" || module->outer_index) return false;
                if (!metadata && module->object_name == "/Script/CoreUObject" && type->object_name == "MetaData" &&
                    !exp.outer_index && exp.object_name == "PackageMetaData" && texture_companion(pkg, exp.raw_tail, true)) metadata = true;
                else if (!import_data && module->object_name == "/Script/Engine" && type->object_name == "AssetImportData" &&
                         exp.outer_index == i32(pkg.exports.size()) && exp.object_name == "AssetImportData" &&
                         texture_companion(pkg, exp.raw_tail, false)) import_data = true;
                else return false;
            }
        }
        u64 relative_end = 0;
        if (!check_export_relocation(pkg, layout, file.size(), error, verified, &relative_end)) return false;
        suffix = file.subspan(cursor);
        return buffers(file, start, relative_end);
    }

    bool prepare(const PackageData& pkg, const RealPackageLayout& layout, std::span<const u8> file,
                 const PackageReadOptions& opts, std::string& error, i64* saved_bias = nullptr) {
        if (check_export_relocation(pkg, layout, file.size(), error)) return true;
        if (!opts.relocate_verified_bulk || !inspect(pkg, layout, file) || (directory_bias && !saved_bias)) return false;
        if (directory_bias) *saved_bias = directory_bias;
        error.clear();
        return true;
    }

    bool verify(std::vector<u8>& result, const RealPackageLayout& updated, PackageData& check,
                const PackageReadOptions& opts, std::string& error) const {
        if (!pointers.empty()) {
            RealPackageLayout layout;
            if (result.size() < suffix.size() || !std::ranges::equal(std::span(result).last(suffix.size()), suffix) ||
                !inspect_real_package_layout(result, layout, error, opts)) {
                error = "absolute payload or directory changed"; return false;
            }
            const auto start = result.size() - suffix.size() + directory_size;
            if (start != u64(updated.bulk_data_start_offset) || updated.bulk_data_start_offset != layout.bulk_data_start_offset) {
                error = "absolute payload target mismatch"; return false;
            }
            for (size_t i = 0; i < pointers.size(); ++i) {
                const auto& p = pointers[i];
                if (p.owner >= layout.exports.size()) { error = "missing payload owner"; return false; }
                const auto& exp = layout.exports[p.owner];
                if (exp.serial_size < p.tail.size() || exp.serial_offset > start || exp.serial_size > start - exp.serial_offset ||
                    !std::ranges::equal(std::span(result).subspan(exp.serial_offset + exp.serial_size - p.tail.size(), p.tail.size()), p.tail)) {
                    error = "absolute payload descriptor changed"; return false;
                }
                write_u64_at(result, exp.serial_offset + exp.serial_size - p.from_end(), start + p.relative);
                if (directory_size) write_u64_at(result, start - directory_size + 28 + 36 * i, start + p.relative);
            }
        }
        if (!update_package_saved_hash(result, updated)) { error = "failed to update SavedHash"; return false; }
        if (suffix.empty()) return read_ue_uasset(result, check, error, opts);
        RealPackageLayout layout;
        VerifiedBulk moved;
        if (!read_ue_uasset_inner(result, check, error, opts, &layout) || !check_write_layout(check, layout, result, error) ||
            !moved.inspect(check, layout, result) || moved.directory_bias || !matches(moved)) {
            error = "absolute bulk relocation verification failed"; return false;
        }
        for (const auto& p : pointers) {
            auto& bytes = check.exports[p.owner].raw_tail;
            std::memcpy(bytes.data() + bytes.size() - p.from_end(), p.tail.data() + p.field, 8);
        }
        return true;
    }
};

bool restore_directory(std::vector<u8>& bytes, i64 bias, std::string& error) {
    VerifiedBulk restored;
    RealPackageLayout layout;
    PackageData pkg;
    if (!read_ue_uasset_inner(bytes, pkg, error, {}, &layout) || !restored.inspect(pkg, layout, bytes) ||
        !restored.directory_size || restored.directory_bias) {
        error = "missing verified directory for undo"; return false;
    }
    for (size_t i = 0; i < restored.pointers.size(); ++i) {
        const auto target = layout.bulk_data_start_offset + i64(restored.pointers[i].relative);
        if (bias <= -target || bias > INT64_MAX - target) {
            error = "invalid original payload directory offset"; return false;
        }
        write_i64_at(bytes, size_t(layout.payload_toc_offset) + 28 + 36 * i, target + bias);
    }
    return true;
}
}

static bool rewrite_exports(std::span<const u8> original_bytes,
                            std::span<const ExportRewrite> edits, std::vector<u8>& out_bytes,
                            std::string& err_out, const PackageReadOptions& opts,
                            PackageData* comparison_only, bool linked, i64* saved_bias = nullptr) {
    PackageData pkg;
    RealPackageLayout layout;
    if (!read_ue_uasset_inner(original_bytes, pkg, err_out, opts, &layout)) return false;

    if (edits.empty()) {
        std::vector<u8> unchanged(original_bytes.begin(), original_bytes.end());
        if (comparison_only) *comparison_only = std::move(pkg);
        out_bytes.swap(unchanged);
        return true;
    }
    if (!check_write_layout(pkg, layout, original_bytes, err_out)) return false;
    if (!detail::complete_texture_edit(pkg, edits, linked, opts.undo != nullptr)) {
        err_out = "incomplete linked texture expression edit"; return false;
    }
    std::unordered_map<size_t, const ExportRewrite*> edit_map;
    bool size_changed = false;
    for (const auto& ed : edits) {
        if (ed.export_index >= layout.exports.size()) {
            err_out = "export index out of range";
            return false;
        }
        if (!edit_map.emplace(ed.export_index, &ed).second) {
            err_out = "duplicate export rewrite index";
            return false;
        }
        const auto& rec = layout.exports[ed.export_index];
        if (rec.serial_offset > original_bytes.size() ||
            rec.serial_size > original_bytes.size() - rec.serial_offset) {
            err_out = "source export out of bounds";
            return false;
        }
        if (!rec.is_64bit && ed.bytes.size() > static_cast<size_t>(std::numeric_limits<i32>::max())) {
            err_out = "32-bit export size overflow";
            return false;
        }
        if (ed.update_script_offsets) {
            if (!rec.has_script_offsets) {
                err_out = "export has no script serialization offsets";
                return false;
            }
            if (ed.script_start_offset > ed.script_end_offset ||
                ed.script_end_offset > ed.bytes.size()) {
                err_out = "invalid updated script offsets";
                return false;
            }
        } else if (rec.script_end > ed.bytes.size()) {
            err_out = "rewrite would truncate script properties";
            return false;
        }
        if (ed.bytes.size() != rec.serial_size) size_changed = true;
    }

    VerifiedBulk bulk;
    auto verify = [&](std::vector<u8>& candidate, const RealPackageLayout& updated) {
        PackageData check;
        if (!bulk.verify(candidate, updated, check, opts, err_out)) return false;
        if (check.exports.size() != pkg.exports.size() || check.names != pkg.names ||
            check.soft_object_paths != pkg.soft_object_paths || check.payload_ids != pkg.payload_ids ||
            check.imports.size() != pkg.imports.size()) {
            err_out = "rewritten package tables differ from base";
            return false;
        }
        for (size_t i = 0; i < pkg.exports.size(); ++i) {
            const auto& old = pkg.exports[i];
            const auto& now = check.exports[i];
            const auto it = edit_map.find(i);
            auto* edit = it == edit_map.end() ? nullptr : it->second;
            const bool moved = edit && edit->update_script_offsets;
            if (now.object_name != old.object_name || now.outer_index != old.outer_index ||
                now.class_index != old.class_index || now.super_index != old.super_index ||
                now.object_flags != old.object_flags || now.template_index != old.template_index ||
                now.script_start_offset != (moved ? edit->script_start_offset : old.script_start_offset) ||
                now.script_end_offset != (moved ? edit->script_end_offset : old.script_end_offset) ||
                now.raw_tail != (edit ? edit->bytes : old.raw_tail)) {
                err_out = "export verification failed at index " + std::to_string(i);
                return false;
            }
        }
        if (comparison_only) *comparison_only = std::move(check);
        out_bytes.swap(candidate);
        return true;
    };
    if (!size_changed) {
        std::vector<u8> candidate(original_bytes.begin(), original_bytes.end());
        for (const auto& ed : edits) {
            const auto& rec = layout.exports[ed.export_index];
            if (!ed.bytes.empty()) std::memcpy(candidate.data() + static_cast<size_t>(rec.serial_offset),
                                               ed.bytes.data(), ed.bytes.size());
            if (ed.update_script_offsets) {
                write_u64_at(candidate, rec.script_start_pos, ed.script_start_offset);
                write_u64_at(candidate, rec.script_end_pos, ed.script_end_offset);
            }
        }
        return verify(candidate, layout);
    }

    if (layout.exports.empty()) {
        err_out = "no exports to rewrite";
        return false;
    }
    if (!bulk.prepare(pkg, layout, original_bytes, opts, err_out, saved_bias)) return false;
    if (!bulk.pointers.empty()) {
        for (const auto& ed : edits) {
            const auto& exp = pkg.exports[ed.export_index];
            if (ed.bytes == exp.raw_tail) continue;
            TaggedPropertyBlock block;
            std::span<const u8> tail;
            if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, err_out) || ed.bytes.size() < tail.size() ||
                !std::ranges::equal(std::span(ed.bytes).last(tail.size()), tail)) {
                err_out = "absolute bulk relocation requires unchanged native tails"; return false;
            }
        }
    }
    std::vector<size_t> order(layout.exports.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return layout.exports[a].serial_offset < layout.exports[b].serial_offset;
    });

    u64 prev_end = 0;
    for (size_t i = 0; i < order.size(); ++i) {
        const auto& rec = layout.exports[order[i]];
        if (rec.serial_offset > original_bytes.size() ||
            rec.serial_size > original_bytes.size() - rec.serial_offset) {
            err_out = "source export out of bounds";
            return false;
        }
        if (i > 0 && rec.serial_offset < prev_end) {
            err_out = "overlapping exports cannot be shifted safely";
            return false;
        }
        if (layout.total_header_size > 0 && rec.serial_offset < layout.total_header_size) {
            err_out = "export overlaps package header";
            return false;
        }
        prev_end = rec.serial_offset + rec.serial_size;
    }

    const u64 exports_start = layout.exports[order.front()].serial_offset;
    const u64 exports_end = prev_end;

    std::vector<u8> result;
    result.reserve(original_bytes.size());
    result.insert(result.end(), original_bytes.begin(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(exports_start));

    u64 cursor = exports_start;
    for (size_t idx : order) {
        const auto& rec = layout.exports[idx];
        if (rec.serial_offset > cursor) {
            result.insert(result.end(),
                          original_bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                          original_bytes.begin() + static_cast<std::ptrdiff_t>(rec.serial_offset));
        }
        const u64 new_off = static_cast<u64>(result.size());
        auto it = edit_map.find(idx);
        u64 new_size = rec.serial_size;
        if (it != edit_map.end()) {
            const auto& ed = *it->second;
            result.insert(result.end(), ed.bytes.begin(), ed.bytes.end());
            new_size = static_cast<u64>(ed.bytes.size());
            if (ed.update_script_offsets) {
                write_u64_at(result, rec.script_start_pos, ed.script_start_offset);
                write_u64_at(result, rec.script_end_pos, ed.script_end_offset);
            }
        } else {
            result.insert(result.end(),
                          original_bytes.begin() + static_cast<std::ptrdiff_t>(rec.serial_offset),
                          original_bytes.begin() + static_cast<std::ptrdiff_t>(rec.serial_offset + rec.serial_size));
        }
        if (rec.is_64bit) {
            write_u64_at(result, rec.serial_size_pos, new_size);
            write_u64_at(result, rec.serial_offset_pos, new_off);
        } else {
            if (new_off > static_cast<u64>(std::numeric_limits<i32>::max()) ||
                new_size > static_cast<u64>(std::numeric_limits<i32>::max())) {
                err_out = "32-bit export offset/size overflow";
                return false;
            }
            write_i32_at(result, rec.serial_size_pos, static_cast<i32>(new_size));
            write_i32_at(result, rec.serial_offset_pos, static_cast<i32>(new_off));
        }
        cursor = rec.serial_offset + rec.serial_size;
    }

    const u64 new_exports_end = static_cast<u64>(result.size());
    if (exports_end < original_bytes.size()) {
        result.insert(result.end(),
                      original_bytes.begin() + static_cast<std::ptrdiff_t>(exports_end),
                      original_bytes.end());
    }

    const i64 delta = static_cast<i64>(new_exports_end) - static_cast<i64>(exports_end);
    if (delta > 0 && (layout.bulk_data_start_offset > INT64_MAX - delta || layout.payload_toc_offset > INT64_MAX - delta)) {
        err_out = "package payload offset overflow"; return false;
    }
    RealPackageLayout updated_layout = layout;
    auto shift_i64 = [&](bool present, u64 pos, i64& off) {
        if (present && off >= static_cast<i64>(exports_end)) {
            off += delta;
            write_i64_at(result, pos, off);
        }
    };
    shift_i64(updated_layout.has_bulk_data_start, updated_layout.bulk_data_start_pos,
              updated_layout.bulk_data_start_offset);
    shift_i64(updated_layout.has_payload_toc, updated_layout.payload_toc_pos,
              updated_layout.payload_toc_offset);
    if (updated_layout.has_data_resource &&
        updated_layout.data_resource_offset >= static_cast<i64>(exports_end)) {
        const i64 offset = updated_layout.data_resource_offset + delta;
        if (offset < 0 || offset > INT32_MAX) { err_out = "data resource offset overflow"; return false; }
        updated_layout.data_resource_offset = static_cast<i32>(offset);
        write_i32_at(result, updated_layout.data_resource_pos, updated_layout.data_resource_offset);
    }
    relocate_trailer_layout(updated_layout, static_cast<i64>(exports_end), delta);

    return verify(result, updated_layout);
}

static std::uint32_t ue_strihash_deprecated(std::string_view s) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i << 24;
            for (int b = 0; b < 8; ++b) {
                c = (c & 0x80000000u) ? ((c << 1) ^ 0x04C11DB7u) : (c << 1);
            }
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t hash = 0;
    for (unsigned char ch : s) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<unsigned char>(ch - 32);
        hash = (hash >> 8) ^ table[(hash ^ ch) & 0xFFu];
    }
    return hash & 0xFFFFu;
}

static std::uint32_t ue_strcrc32_u16(std::string_view s) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char ch : s) {
        u8 buf[4] = {ch, 0, 0, 0};
        for (u8 b : buf) crc = (crc >> 8) ^ table[(crc ^ b) & 0xFFu];
    }
    return (~crc) & 0xFFFFu;
}

static bool prepare_header_growth(std::span<const u8> bytes, RealPackageLayout& layout, std::string& error) {
    if (layout.cell_export_count || layout.cell_import_count || layout.data_resource_offset > 0) {
        error = "cannot relocate absolute or unrecognized cell or data resource offsets";
        return false;
    }
    if (!layout.thumbnail_offset) return true;
    auto invalid = [&] {
        error = "cannot relocate absolute or unrecognized thumbnail offsets";
        return false;
    };
    if (layout.thumbnail_offset < 0 || u64(layout.thumbnail_offset) < layout.name_map_end ||
        layout.thumbnail_offset >= layout.asset_registry_offset || u64(layout.asset_registry_offset) > bytes.size()) return invalid();
    const auto header = bytes.first(layout.asset_registry_offset);
    size_t pos = layout.thumbnail_offset;
    i32 count = 0;
    if (!get_i32(header, pos, count) || count < 0 || size_t(count) > (header.size() - pos) / 12) return invalid();
    for (i32 i = 0; i < count; ++i) {
        std::string text;
        i32 offset = 0;
        if (!get_fstring(header, pos, text) || !get_fstring(header, pos, text) || !get_i32(header, pos, offset) ||
            offset < 0 || u64(offset) < layout.name_map_end || offset >= layout.thumbnail_offset ||
            (layout.hierarchy_offset > 0 && offset <= layout.hierarchy_offset)) return invalid();
        layout.header_offsets.push_back({pos - 4, offset});
    }
    return pos == header.size() || invalid();
}

static bool encode_appended_names(const PackageData& pkg, const RealPackageLayout& layout,
                                  std::span<const std::string> new_names, std::vector<i32>& indices,
                                  std::vector<u8>& inserted, i32& added, std::string& err_out) {
    std::unordered_map<std::string, i32> lookup;
    lookup.reserve(pkg.names.size() + new_names.size());
    for (size_t i = 0; i < pkg.names.size(); ++i) {
        lookup.emplace(pkg.names[i], static_cast<i32>(i));
    }

    indices.reserve(new_names.size());
    for (const auto& name : new_names) {
        auto it = lookup.find(name);
        if (it != lookup.end()) {
            indices.push_back(it->second);
            continue;
        }
        if (name.empty() || name.size() >= 1024 || name.find('\0') != std::string::npos ||
            layout.name_count >= INT32_MAX - added) {
            err_out = "invalid or oversized NameMap entry"; return false;
        }
        for (unsigned char c : name) {
            if (c >= 0x80u) {
                err_out = "non-ASCII NameMap append is not supported yet";
                return false;
            }
        }
        const i32 idx = layout.name_count + added;
        lookup.emplace(name, idx);
        indices.push_back(idx);
        ++added;

        std::vector<u8> fs = encode_fstring_bytes(name);
        inserted.insert(inserted.end(), fs.begin(), fs.end());
        if (layout.has_name_hashes) {
            const std::uint16_t nc = static_cast<std::uint16_t>(ue_strihash_deprecated(name));
            const std::uint16_t cp = static_cast<std::uint16_t>(ue_strcrc32_u16(name));
            const size_t o = inserted.size();
            inserted.resize(o + 4);
            std::memcpy(inserted.data() + o, &nc, 2);
            std::memcpy(inserted.data() + o + 2, &cp, 2);
        }
    }
    return true;
}

static bool append_names(std::span<const u8> original_bytes, std::span<const std::string> new_names,
                         std::vector<u8>& out_bytes, std::vector<i32>& out_indices, std::string& err_out,
                         const PackageReadOptions& opts, i64* saved_bias) {
    PackageData pkg;
    RealPackageLayout layout;
    std::vector<i32> indices;
    std::vector<u8> inserted;
    i32 added = 0;
    if (!read_ue_uasset_inner(original_bytes, pkg, err_out, opts, &layout) ||
        !check_write_layout(pkg, layout, original_bytes, err_out) ||
        !encode_appended_names(pkg, layout, new_names, indices, inserted, added, err_out)) return false;
    if (added == 0) {
        std::vector<u8> unchanged(original_bytes.begin(), original_bytes.end());
        out_bytes.swap(unchanged);
        out_indices.swap(indices);
        return true;
    }
    if (layout.name_map_end > original_bytes.size() ||
        inserted.size() > static_cast<size_t>(std::numeric_limits<i32>::max())) {
        err_out = "invalid NameMap insert position or size overflow";
        return false;
    }

    VerifiedBulk bulk;
    if (!bulk.prepare(pkg, layout, original_bytes, opts, err_out, saved_bias) ||
        !prepare_header_growth(original_bytes, layout, err_out)) return false;
    const i32 delta = static_cast<i32>(inserted.size());
    const i64 name_end = static_cast<i64>(layout.name_map_end);
    std::vector<u8> result;
    result.reserve(original_bytes.size() + inserted.size());
    result.insert(result.end(), original_bytes.begin(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(layout.name_map_end));
    result.insert(result.end(), inserted.begin(), inserted.end());
    result.insert(result.end(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(layout.name_map_end),
                  original_bytes.end());

    write_i32_at(result, layout.name_count_pos, layout.name_count + added);
    if (layout.generation_name_count_pos) {
        write_i32_at(result, layout.generation_name_count_pos, layout.name_count + added);
    }
    if (layout.has_names_ref_count) {
        write_i32_at(result, layout.names_ref_count_pos, layout.name_count + added);
    }
    RealPackageLayout updated = layout;
    if (!apply_insert_relocations(result, updated, name_end, delta, false)) {
        err_out = "NameMap relocation overflow"; return false;
    }

    PackageData verify;
    if (!bulk.verify(result, updated, verify, opts, err_out)) return false;
    if (verify.names.size() != pkg.names.size() + added ||
        verify.exports.size() != pkg.exports.size() || !std::equal(pkg.names.begin(), pkg.names.end(), verify.names.begin())) {
        err_out = "NameMap relocation verification failed"; return false;
    }
    for (size_t i = 0; i < new_names.size(); ++i) {
        if (verify.names[indices[i]] != new_names[i]) { err_out = "new name did not survive relocation"; return false; }
    }
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        if (verify.exports[i].raw_tail != pkg.exports[i].raw_tail) { err_out = "NameMap relocation changed export bytes"; return false; }
    }
    out_bytes.swap(result);
    out_indices.swap(indices);
    return true;
}

bool append_ue_uasset_names(std::span<const u8> original, std::span<const std::string> names,
                            std::vector<u8>& out, std::vector<i32>& indices, std::string& error,
                            const PackageReadOptions& opts) {
    return append_names(original, names, out, indices, error, opts, nullptr);
}

static bool edit_null_soft_path(std::vector<u8>& bytes, bool undo, PackageData& check,
                                const PackageReadOptions& opts, std::string& error) {
    PackageData pkg;
    RealPackageLayout layout;
    VerifiedBulk bulk;
    if (!read_ue_uasset_inner(bytes, pkg, error, opts, &layout) || !check_write_layout(pkg, layout, bytes, error) ||
        !bulk.prepare(pkg, layout, bytes, opts, error) || !prepare_header_growth(bytes, layout, error)) return false;
    const auto count = layout.soft_path_count;
    const auto end = layout.soft_path_end;
    const auto none = std::ranges::find(pkg.names, "None");
    if (pkg.summary.ue5_version < kUE5AddSoftObjectPathList || none == pkg.names.end() || count <= int(undo) ||
        count == INT32_MAX || size_t(count) != pkg.soft_object_paths.size() || layout.soft_path_offset < 0 ||
        u64(layout.soft_path_offset) < layout.name_map_end || end < u64(layout.soft_path_offset) + u64(count) * 20 ||
        end > layout.total_header_size || end > bytes.size() || !layout.soft_path_count_pos ||
        std::ranges::any_of(layout.header_offsets, [&](const auto& slot) {
            return slot.value > layout.soft_path_offset && u64(slot.value) < end;
        })) {
        error = "invalid SoftObjectPaths table boundary"; return false;
    }
    std::vector<u8> empty(20);
    write_i32_at(empty, 0, i32(none - pkg.names.begin()));
    write_i32_at(empty, 8, i32(none - pkg.names.begin()));
    auto& paths = pkg.soft_object_paths;
    std::vector<u8> result(bytes.begin(), bytes.begin() + end - (undo ? 20 : 0));
    if (undo) {
        if (!paths.back().empty() || !std::ranges::equal(std::span(bytes).subspan(end - 20, 20), empty)) {
            error = "invalid null soft path undo slot"; return false;
        }
        paths.pop_back();
    } else {
        if (std::ranges::any_of(paths, [](const auto& path) { return path.empty(); })) {
            error = "null soft path already present"; return false;
        }
        result.insert(result.end(), empty.begin(), empty.end());
        paths.emplace_back();
    }
    result.insert(result.end(), bytes.begin() + end, bytes.end());
    write_i32_at(result, layout.soft_path_count_pos, i32(paths.size()));
    if (!apply_insert_relocations(result, layout, i64(end), undo ? -20 : 20, false)) {
        error = "SoftObjectPaths relocation failed"; return false;
    }
    if (!bulk.verify(result, layout, check, opts, error)) return false;
    if (check.soft_object_paths != paths || pkg.names != check.names || pkg.exports.size() != check.exports.size()) {
        error = "SoftObjectPaths relocation verification failed"; return false;
    }
    for (size_t i = 0; i < pkg.exports.size(); ++i) if (pkg.exports[i].raw_tail != check.exports[i].raw_tail) {
        error = "SoftObjectPaths relocation changed export bytes"; return false;
    }
    bytes.swap(result);
    return true;
}

bool PackageEditReceipt::removed_property(std::size_t& index, std::size_t& ordinal) const {
    if (exports.size() != 1 || removed_ordinal == std::string_view::npos) return false;
    index = exports.begin()->first;
    ordinal = removed_ordinal;
    return true;
}

bool PackageEditReceipt::reverses(const PackageData& current, const ExportRewrite& restored) const {
    const auto index = restored.export_index;
    const auto it = exports.find(index);
    return !package.after.empty() && current.undo_source == package.after && index < current.exports.size() &&
           !restored.append_null_path && restored.new_names.empty() && it != exports.end() &&
           it->second.after == package_blake3(current.exports[index].raw_tail) &&
           it->second.before == package_blake3(restored.bytes);
}

namespace {
bool update_row_structure(std::span<const u8> original, const ExportRewrite&, std::vector<u8>& bytes, PackageData&,
                          const PackageReadOptions&, i32 restore, i32& previous, std::string& error);
bool update_body_count(std::span<const u8> original, const ExportRewrite&, std::vector<u8>& bytes, PackageData&,
                       const PackageReadOptions&, std::string& error);
bool update_notify_list(std::span<const u8> original, const ExportRewrite&, std::vector<u8>& bytes, PackageData&,
                        const PackageReadOptions&, std::string& error);
}

bool rewrite_ue_uasset_exports(std::span<const u8> original, std::span<const ExportRewrite> edits,
                               std::vector<u8>& out, std::string& error, const PackageReadOptions& opts,
                               PackageData* comparison) {
    std::vector<ExportRewrite> group;
    const auto linked = [](const auto& edit) { return !edit.linked_exports.empty(); };
    if (std::ranges::any_of(edits, linked)) {
        if (edits.size() != 1 || std::ranges::any_of(edits.front().linked_exports, linked)) {
            error = "expected one atomic linked export edit"; return false;
        }
        group = edits.front().linked_exports;
        group.push_back(edits.front());
        group.back().linked_exports.clear();
        edits = group;
    }
    const std::vector<std::string>* additions = nullptr;
    const bool null_path = std::ranges::any_of(edits, &ExportRewrite::append_null_path);
    const bool row = std::ranges::any_of(edits, [](const auto& e) { return e.row_structure != 0; });
    const bool bodies = std::ranges::any_of(edits, [](const auto& e) { return e.physics_body_count != -1; });
    const bool notify = std::ranges::any_of(edits, [](const auto& e) { return e.notify_object != 0; });
    for (const auto& edit : edits) {
        if (!edit.undo_source.empty() && (!opts.undo || opts.undo->package.after != edit.undo_source)) {
            error = "inverse field edit requires its package receipt"; return false;
        }
        if (edit.new_names.empty()) continue;
        if (additions && *additions != edit.new_names) { error = "inconsistent export name plans"; return false; }
        additions = &edit.new_names;
    }
    if (!additions && !null_path && !row && !bodies && !notify && !opts.receipt && !opts.undo)
        return rewrite_exports(original, edits, out, error, opts, comparison, !group.empty());
    const auto* undo = opts.undo;
    if (undo && (additions || null_path || opts.receipt || undo->package.after != package_blake3(original))) {
        error = "undo requires the exact package produced by the edit"; return false;
    }
    PackageEditReceipt record;
    auto* saved_bias = opts.receipt ? &record.directory_bias : nullptr;
    RealPackageLayout before;
    if ((opts.receipt || additions) && !inspect_real_package_layout(original, before, error, opts)) return false;
    std::vector<u8> candidate;
    PackageData check;
    if (!rewrite_exports(original, edits, candidate, error, opts, comparison ? &check : nullptr, !group.empty(), saved_bias)) return false;
    if (row && (edits.size() != 1 || additions || null_path || !update_row_structure(original, edits.front(), candidate, check,
                opts, undo ? undo->row_referenced : -1, record.row_referenced, error))) {
        if (error.empty()) error = "expected one consistent empty DataTable schema change";
        return false;
    }
    if (bodies && (row || edits.size() != 1 || additions || null_path || !update_body_count(original, edits.front(), candidate, check, opts, error))) {
        if (error.empty()) error = "expected one consistent PhysicsAsset body removal or reversal";
        return false;
    }
    if (notify && (bodies || row || edits.size() != 1 || additions || null_path ||
        !update_notify_list(original, edits.front(), candidate, check, opts, error))) {
        if (error.empty()) error = "expected a single named animation notify conversion or reversal";
        return false;
    }
    if (additions) {
        std::vector<u8> expanded;
        std::vector<i32> indices;
        if (!append_names(candidate, *additions, expanded, indices, error, opts, saved_bias)) return false;
        for (size_t i = 0; i < indices.size(); ++i) if (size_t(indices[i]) != size_t(before.name_count) + i) {
            error = "new NameMap indices do not match the field encoding"; return false;
        }
        record.name_end = before.name_map_end;
        record.names = before.name_count;
        record.referenced = before.names_ref_count;
        if (before.generation_name_count_pos)
            std::memcpy(&record.generation, original.data() + before.generation_name_count_pos, 4);
        candidate.swap(expanded);
        if (comparison && !read_ue_uasset(candidate, check, error, opts)) return false;
    }
    if (null_path || (undo && undo->added_null_path)) {
        if (!edit_null_soft_path(candidate, !null_path, check, opts, error)) return false;
        record.added_null_path = null_path;
    }
    if (undo && undo->name_end) {
        RealPackageLayout layout;
        PackageData pkg;
        VerifiedBulk bulk;
        if (!read_ue_uasset_inner(candidate, pkg, error, opts, &layout) || !check_write_layout(pkg, layout, candidate, error) ||
            !bulk.prepare(pkg, layout, candidate, opts, error) || !prepare_header_growth(candidate, layout, error)) return false;
        if (undo->name_end >= layout.name_map_end || layout.name_map_end - undo->name_end > INT32_MAX ||
            undo->name_end < u64(layout.name_offset) || undo->names >= layout.name_count) {
            error = "invalid NameMap undo boundary"; return false;
        }
        const auto delta = -i32(layout.name_map_end - undo->name_end);
        std::vector<u8> restored(candidate.begin(), candidate.begin() + undo->name_end);
        restored.insert(restored.end(), candidate.begin() + layout.name_map_end, candidate.end());
        write_i32_at(restored, layout.name_count_pos, undo->names);
        if (layout.generation_name_count_pos) write_i32_at(restored, layout.generation_name_count_pos, undo->generation);
        if (layout.has_names_ref_count) write_i32_at(restored, layout.names_ref_count_pos, undo->referenced);
        if (!apply_insert_relocations(restored, layout, i64(layout.name_map_end), delta, false)) {
            error = "NameMap undo relocation failed"; return false;
        }
        if (!bulk.verify(restored, layout, check, opts, error)) return false;
        candidate.swap(restored);
    }
    if (undo && undo->directory_bias) {
        if (!opts.relocate_verified_bulk) { error = "directory undo requires verified bulk relocation"; return false; }
        if (!restore_directory(candidate, undo->directory_bias, error)) return false;
    }
    if (undo && undo->package.before != package_blake3(candidate)) {
        error = "undo did not reproduce the recorded original package"; return false;
    }
    if (opts.relocate_verified_bulk && (opts.receipt || comparison) && candidate.size() != original.size()) {
        VerifiedBulk source, moved;
        RealPackageLayout src, dst;
        PackageData base, fresh;
        if (!read_ue_uasset_inner(original, base, error, opts, &src) ||
            !read_ue_uasset_inner(candidate, fresh, error, opts, &dst)) return false;
        if (source.inspect(base, src, original) && (!moved.inspect(fresh, dst, candidate) || !source.matches(moved))) {
            error = "bulk relocation receipt mismatch"; return false;
        }
        if (opts.receipt && source.directory_bias != record.directory_bias) {
            error = "bulk directory receipt mismatch"; return false;
        }
        for (const auto& pointer : moved.pointers) {
            const auto owner = pointer.owner;
            const auto from_end = pointer.from_end();
            auto& old = base.exports[owner].raw_tail;
            const auto& now = fresh.exports[owner].raw_tail;
            if (from_end < 8 || from_end > old.size() || from_end > now.size() ||
                (comparison && from_end > check.exports[owner].raw_tail.size())) {
                error = "bulk relocation outside recorded export"; return false;
            }
            if (comparison) {
                auto& view = check.exports[owner].raw_tail;
                std::memcpy(view.data() + view.size() - from_end, old.data() + old.size() - from_end, 8);
            }
            if (opts.receipt && std::ranges::any_of(edits, [owner](const auto& edit) { return edit.export_index == owner; })) {
                std::memcpy(old.data() + old.size() - from_end, now.data() + now.size() - from_end, 8);
                record.exports.emplace(owner, PackageEditReceipt::Change{package_blake3(old), package_blake3(now)});
            }
        }
    }
    if (opts.receipt) {
        record.package = {package_blake3(original), package_blake3(candidate)};
        if (edits.size() == 1) record.removed_ordinal = edits.front().removed_ordinal;
        for (const auto& edit : edits) {
            const auto& rec = before.exports.at(edit.export_index);
            record.exports.emplace(edit.export_index, PackageEditReceipt::Change{
                package_blake3(original.subspan(rec.serial_offset, rec.serial_size)), package_blake3(edit.bytes)});
        }
        *opts.receipt = std::move(record);
    }
    if (comparison) *comparison = std::move(check);
    out.swap(candidate);
    return true;
}

namespace {

const ImportEntry* import_at(const PackageData& pkg, i32 index) {
    return index < 0 && size_t(-(index + 1)) < pkg.imports.size() ? &pkg.imports[-(index + 1)] : nullptr;
}

bool core_import(const ImportEntry* entry, std::string_view type) {
    return entry && entry->class_package == "/Script/CoreUObject" && entry->class_name == type &&
           !entry->is_optional && entry->package_name == "None";
}

bool package_import(const ImportEntry* entry) {
    return core_import(entry, "Package") && !entry->outer_index;
}

std::string_view native_class(const PackageData& pkg, const ExportEntry& exp, std::string_view module) {
    const auto* type = import_at(pkg, exp.class_index);
    if (!core_import(type, "Class")) return {};
    const auto* outer = import_at(pkg, type->outer_index);
    if (!package_import(outer) || outer->object_name != module) return {};
    return type->object_name;
}

bool material_source(const PackageData& pkg, size_t selected, i32 old_index) {
    if (selected >= pkg.exports.size() || pkg.exports[selected].outer_index) return false;
    bool found = false;
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& exp = pkg.exports[i];
        const auto type = native_class(pkg, exp, "/Script/Engine");
        size_t tail_size = 0;
        if (i == selected && type == "Material") tail_size = 16;
        else if (i != selected && type == "MaterialEditorOnlyData") tail_size = 8;
        else if (i != selected && (type == "MaterialExpressionScalarParameter" ||
                                   type == "MaterialExpressionVectorParameter")) tail_size = 4;
        else return false;
        if (exp.script_start_offset || exp.script_end_offset + tail_size != exp.raw_tail.size() ||
            !std::all_of(exp.raw_tail.end() - tail_size, exp.raw_tail.end(), [](u8 v) { return !v; })) return false;
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        std::string error;
        if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || tail.size() != tail_size) return false;
        if (i != selected) continue;
        for (const auto& prop : block.props) {
            if (prop.type_display == "ObjectProperty" && prop.raw_value.size() == 4 &&
                !std::memcmp(prop.raw_value.data(), &old_index, 4)) found = true;
        }
    }
    return found;
}

struct ImportDependencies {
    size_t row = 0, row_end = 0, bits = 0, bits_end = 0;
    i32 row_count = 0;
    bool contains = false;
};

size_t import_width(const PackageSummary& s) {
    return 28 + (s.ue4_version >= kUE4NonOuterPackageImport ? 8 : 0) + (s.ue5_version >= kUE5OptionalResources ? 4 : 0);
}

bool inspect_dependencies(std::span<const u8> bytes, const PackageData& pkg, const RealPackageLayout& layout,
                          size_t selected, i32 wanted, ImportDependencies& result, std::string_view registered_type = {}) {
    if (layout.total_header_size > bytes.size() || selected >= pkg.exports.size()) return false;
    const auto header = bytes.first(layout.total_header_size);
    const auto& summary = pkg.summary;
    const auto version = summary.ue5_version;
    const i64 export_width = 88 + (version < kUE5RemoveExportPackageGuid ? 16 : 0) + (version >= kUE5TrackIsInherited ? 4 : 0) +
        (version >= kUE5OptionalResources ? 4 : 0) + (version >= kUE5ScriptSerializationOffset ? 16 : 0);
    const bool hierarchies = version >= kUE5ImportTypeHierarchies && layout.hierarchy_offset != 0;
    const auto soft_end = i64(layout.soft_package_offset) + 8 * i64(layout.soft_package_count);
    if (layout.import_offset <= 0 || layout.name_map_end > u64(layout.import_offset) ||
        layout.has_names_ref_count != (version >= kUE5NamesReferencedFromExportData) ||
        layout.names_ref_count < 0 || layout.names_ref_count > layout.name_count ||
        i64(layout.import_offset) + i64(import_width(summary)) * i64(pkg.imports.size()) != layout.export_offset ||
        i64(layout.export_offset) + export_width * i64(pkg.exports.size()) != summary.depends_offset ||
        summary.depends_offset >= layout.soft_package_offset || layout.soft_package_count < 0 ||
        soft_end != layout.searchable_names_offset || soft_end + 4 > (hierarchies ? layout.hierarchy_offset : layout.asset_registry_offset) ||
        layout.hierarchy_count || (hierarchies && i64(layout.hierarchy_offset) + 4 > layout.asset_registry_offset) ||
        layout.asset_registry_offset >= summary.total_header_size || layout.world_tile_offset ||
        layout.preload_count != -1 || layout.preload_offset != summary.total_header_size ||
        layout.data_resource_offset > 0 || layout.cell_import_count || layout.cell_export_count) return false;
    if (version >= kUE5VerseCells) {
        size_t cell = layout.import_count_pos + 12;
        i32 cell_offset = 0;
        if (!get_i32(header, cell, cell_offset) || cell_offset != summary.depends_offset) return false;
        cell += 4;
        if (!get_i32(header, cell, cell_offset) || cell_offset != summary.depends_offset) return false;
    }
    if (hierarchies) {
        size_t hierarchy = layout.hierarchy_offset;
        i32 hierarchy_count = 0;
        if (!get_i32(header, hierarchy, hierarchy_count) || hierarchy_count ||
            (!layout.thumbnail_offset && hierarchy != size_t(layout.asset_registry_offset))) return false;
    } else if (version >= kUE5ImportTypeHierarchies) {
        size_t pos = size_t(soft_end);
        i32 entries = 0;
        if (!get_i32(header, pos, entries) || entries) return false;
        i32 start = layout.thumbnail_offset ? layout.thumbnail_offset : layout.asset_registry_offset;
        for (const auto& slot : layout.header_offsets) {
            if (slot.pos >= u64(layout.thumbnail_offset) && slot.pos < u64(layout.asset_registry_offset) && layout.thumbnail_offset)
                start = std::min(start, slot.value);
        }
        if (size_t(start) != pos) return false;
    }
    u64 end = layout.total_header_size;
    for (const auto& exp : pkg.exports) {
        if (exp.serial_offset != end) return false;
        end += exp.raw_tail.size();
    }
    if (end != u64(layout.bulk_data_start_offset) &&
        (end != u64(layout.payload_toc_offset) || !valid_legacy_directory(pkg, layout, bytes))) return false;
    for (const auto& entry : pkg.imports) {
        if (entry.outer_index < -i64(pkg.imports.size()) || entry.outer_index > i64(pkg.exports.size())) return false;
    }
    size_t pos = summary.depends_offset;
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        i32 count = 0;
        if (!get_i32(header, pos, count) || count < 0 || size_t(count) > (header.size() - pos) / 4) return false;
        if (i == selected) {
            result.row = pos - 4;
            result.row_count = count;
            result.row_end = pos + 4 * size_t(count);
        }
        for (i32 j = 0; j < count; ++j) {
            i32 index = 0;
            if (!get_i32(header, pos, index) || !index || index < -i64(pkg.imports.size()) ||
                index > i64(pkg.exports.size())) return false;
            if (i == selected && index == wanted) result.contains = true;
        }
    }
    if (pos != size_t(layout.soft_package_offset)) return false;
    pos = layout.asset_registry_offset;
    const bool flags = summary.ue4_version >= kUE4AssetRegistryDependencyFlags;
    i64 dep = summary.total_header_size;
    if (flags && (!get_i64_le(header, pos, dep) || dep < i64(pos) || dep >= summary.total_header_size)) return false;
    const auto assets = header.first(size_t(dep));
    i32 asset_count = 0;
    if (!get_i32(assets, pos, asset_count) || asset_count < 0 || size_t(asset_count) > (assets.size() - pos) / 12 ||
        (!registered_type.empty() && asset_count != 1)) return false;
    std::string text;
    for (i32 i = 0; i < asset_count; ++i) {
        i32 tags = 0;
        if (!get_fstring(assets, pos, text) || (!registered_type.empty() && text != pkg.exports[selected].object_name) ||
            !get_fstring(assets, pos, text) || (!registered_type.empty() && text != registered_type) ||
            !get_i32(assets, pos, tags) || tags < 0 || size_t(tags) > (assets.size() - pos) / 8) return false;
        for (i32 j = 0; j < tags; ++j) {
            if (!get_fstring(assets, pos, text) || !get_fstring(assets, pos, text)) return false;
        }
    }
    if (pos != assets.size()) return false;
    if (!flags) return true;
    auto bit_array = [&](i32 expected) {
        i32 count = 0;
        if (!get_i32(header, pos, count) || count != expected) return false;
        pos += ((size_t(count) + 31) / 32) * 4;
        return pos <= header.size();
    };
    pos = result.bits = size_t(dep);
    if (!bit_array(i32(pkg.imports.size()))) return false;
    result.bits_end = pos;
    if (!bit_array(layout.soft_package_count)) return false;
    if (version < kUE5AssetRegistryPackageBuildDependencies) return pos == header.size();
    i32 extra = 0;
    return get_i32(header, pos, extra) && extra >= 0 && pos + 12 * u64(extra) == header.size();
}

bool import_game_bit(std::span<const u8> bytes, const ImportDependencies& deps, i32 index) {
    const auto bit = size_t(-(index + 1));
    return bytes[deps.bits + 4 + bit / 8] & (1u << (bit % 8));
}

bool registry_tag(std::span<const u8> bytes, const RealPackageLayout& layout, const ExportEntry& asset,
                  std::string_view class_path, std::string_view key, std::string_view expected, size_t& begin, size_t& end) {
    if (!layout.has_registry_dependencies || layout.asset_registry_offset <= 0) return false;
    size_t pos = layout.asset_registry_offset;
    i64 limit;
    if (!get_i64_le(bytes, pos, limit) || limit <= i64(pos) || u64(limit) > layout.total_header_size || u64(limit) > bytes.size()) return false;
    bytes = bytes.first(size_t(limit));
    std::string name, type;
    i32 count, tags;
    if (!get_i32(bytes, pos, count) || count != 1 || !get_fstring(bytes, pos, name) || name != asset.object_name ||
        !get_fstring(bytes, pos, type) || type != class_path || !get_i32(bytes, pos, tags) || tags < 1 ||
        size_t(tags) > (bytes.size() - pos) / 8) return false;
    begin = end = 0;
    for (i32 i = 0; i < tags; ++i) {
        if (!get_fstring(bytes, pos, name)) return false;
        const auto start = pos;
        std::string value;
        if (!get_fstring(bytes, pos, value)) return false;
        if (name != key) continue;
        if (begin || value != expected || !std::ranges::equal(bytes.subspan(start, pos - start), encode_fstring_bytes(value))) return false;
        begin = start;
        end = pos;
    }
    return begin && pos == bytes.size();
}

bool update_body_count(std::span<const u8> original, const ExportRewrite& plan, std::vector<u8>& bytes, PackageData& check,
                       const PackageReadOptions& opts, std::string& error) {
    const auto owner = plan.export_index;
    PackageData pkg;
    RealPackageLayout layout;
    if (plan.physics_body_count != (opts.undo ? 1 : 0) || !read_ue_uasset(original, pkg, error, opts) || owner >= pkg.exports.size() ||
        !read_ue_uasset_inner(bytes, check, error, opts, &layout) || check.exports.size() != pkg.exports.size()) return false;
    const auto& exp = check.exports[owner];
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (!read_export_properties(check, exp, exp.raw_tail, block, tail, error)) return false;
    const auto tag = std::ranges::find(block.props, "SkeletalBodySetups", &TaggedProperty::name);
    if (tag == block.props.end()) return false;
    auto parsed = text::parse_text("Value = " + tag->vsl_value);
    const auto& m = parsed.model;
    ExportRewrite expected;
    if (parsed.diags.has_errors() || m.root_entries.size() != 1 || !prepare_field_edit(pkg, owner, {"SkeletalBodySetups", 0, "ArrayProperty", m,
        m.value_of_entry(m.root_entries.front()), nullptr, true, size_t(tag - block.props.begin()), opts.undo}, expected, error) ||
        expected.physics_body_count != plan.physics_body_count || expected.bytes != exp.raw_tail || expected.script_end_offset != exp.script_end_offset)
        return false;
    constexpr auto type = "/Script/Engine.PhysicsAsset";
    size_t begin, end;
    if (!registry_tag(bytes, layout, exp, type, "Constraints", "0", begin, end) ||
        !registry_tag(bytes, layout, exp, type, "Bodies", opts.undo ? "0" : "1", begin, end) || end - begin != 6) {
        error = "inconsistent PhysicsAsset body or constraint count"; return false;
    }
    bytes[begin + 4] = u8('0' + plan.physics_body_count);
    return update_package_saved_hash(bytes, layout) && read_ue_uasset_inner(bytes, check, error, opts, &layout) &&
           check_write_layout(check, layout, bytes, error) && registry_tag(bytes, layout, check.exports[owner], type, "Bodies",
                                                                        opts.undo ? "1" : "0", begin, end);
}

bool replace_registry_string(std::vector<u8>& bytes, RealPackageLayout& layout, size_t start, size_t end, std::string_view next) {
    if (start >= end || end > bytes.size() || end - start > 65536 || next.size() > 65536) return false;
    const auto replacement = encode_fstring_bytes(next);
    if (replacement.size() > 65536) return false;
    const auto delta = i32(replacement.size()) - i32(end - start);
    bytes.erase(bytes.begin() + start, bytes.begin() + end);
    bytes.insert(bytes.begin() + start, replacement.begin(), replacement.end());
    return !delta || apply_insert_relocations(bytes, layout, i64(end), delta, false, false, start);
}

bool update_notify_list(std::span<const u8> original, const ExportRewrite& plan, std::vector<u8>& bytes, PackageData& check,
                        const PackageReadOptions& opts, std::string& error) {
    PackageData pkg;
    RealPackageLayout layout;
    ImportDependencies deps;
    const auto owner = plan.export_index;
    if (!opts.reflection || original.size() != bytes.size() || original.size() > size_t(INT32_MAX - 65536) ||
        !read_ue_uasset_inner(original, pkg, error, opts, &layout) || owner >= pkg.exports.size() ||
        !prepare_header_growth(original, layout, error) || !check_export_relocation(pkg, layout, original.size(), error) ||
        !inspect_dependencies(original, pkg, layout, owner, plan.notify_object, deps) || !deps.contains) return false;
    const auto& exp = pkg.exports[owner];
    TaggedPropertyBlock block;
    std::span<const u8> tail;
    if (plan.bytes.size() != exp.raw_tail.size() || !read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) ||
        std::ranges::count(block.props, "Notifies", &TaggedProperty::name) != 1) return false;
    const auto& p = *std::ranges::find(block.props, "Notifies", &TaggedProperty::name);
    const auto pos = exp.raw_tail.size() - tail.size() - block.bytes_consumed + p.value_offset;
    const auto base = std::span(exp.raw_tail), next = std::span(plan.bytes);
    detail::NotifyListChange list;
    if (pos > base.size() || p.value_size > base.size() - pos || !std::ranges::equal(base.first(pos), next.first(pos)) ||
        !std::ranges::equal(base.subspan(pos + p.value_size), next.subspan(pos + p.value_size)) ||
        !detail::notify_list_change(pkg, exp, p, next.subspan(pos, p.value_size), plan.notify_object, opts.undo != nullptr, list)) return false;
    size_t start, end;
    if (!registry_tag(bytes, layout, exp, list.asset_class, "AnimNotifyList", list.before, start, end) ||
        !replace_registry_string(bytes, layout, start, end, list.after)) {
        error = "inconsistent animation registry notify list"; return false;
    }
    RealPackageLayout after;
    ImportDependencies fresh;
    if (!read_ue_uasset_inner(bytes, check, error, opts, &after) || !update_package_saved_hash(bytes, after) ||
        !read_ue_uasset_inner(bytes, check, error, opts, &after) || !check_write_layout(check, after, bytes, error) ||
        !inspect_dependencies(bytes, check, after, owner, plan.notify_object, fresh) || !fresh.contains ||
        !registry_tag(bytes, after, check.exports[owner], list.asset_class, "AnimNotifyList", list.after, start, end) ||
        check.exports.size() != pkg.exports.size()) return false;
    for (size_t i = 0; i < pkg.exports.size(); ++i)
        if (check.exports[i].raw_tail != (i == owner ? plan.bytes : pkg.exports[i].raw_tail)) return false;
    return true;
}

bool update_row_structure(std::span<const u8> original, const ExportRewrite& plan, std::vector<u8>& bytes, PackageData& check,
                          const PackageReadOptions& opts, i32 restore, i32& previous, std::string& error) {
    PackageData pkg;
    RealPackageLayout layout;
    DataTablePage page;
    ImportDependencies deps;
    const auto owner = plan.export_index;
    const auto index = plan.row_structure;
    if (!opts.reflection || index >= 0 || original.size() != bytes.size() || original.size() > size_t(INT32_MAX - 4096) ||
        !read_ue_uasset_inner(original, pkg, error, opts, &layout) || owner >= pkg.exports.size() || size_t(-i64(index)) > pkg.imports.size() ||
        !layout.has_names_ref_count || !prepare_header_growth(original, layout, error) || !check_export_relocation(pkg, layout, original.size(), error) ||
        !inspect_dependencies(original, pkg, layout, owner, index, deps) || (!opts.undo && !deps.contains) ||
        !read_data_table_page(pkg, pkg.exports[owner], 0, 0, page, error) || page.total_rows) return false;
    auto parsed = text::parse_text("Value = " + field_detail::object_ref(pkg, index));
    const auto& m = parsed.model;
    ExportRewrite expected;
    if (parsed.diags.has_errors() || m.root_entries.size() != 1 || !prepare_field_edit(pkg, owner, {"RowStruct", 0, "ObjectProperty", m,
        m.value_of_entry(m.root_entries.front()), nullptr, true}, expected, error) || expected.row_structure != index || expected.bytes != plan.bytes)
        return false;
    const auto old = asset_object_path(pkg, page.row_struct_index), next = asset_object_path(pkg, index);
    size_t start, end;
    constexpr auto type = "/Script/Engine.DataTable";
    if (!registry_tag(bytes, layout, pkg.exports[owner], type, "RowStructure", old, start, end)) {
        error = "inconsistent DataTable RowStructure tag"; return false;
    }
    if (next.size() > 4091 || end - start > 4096) return false;
    const auto& target = pkg.imports[-(index + 1)];
    const auto& module = pkg.imports[-(target.outer_index + 1)];
    previous = layout.names_ref_count;
    i32 required = 0;
    for (const auto* name : {&target.object_name, &module.object_name}) {
        const auto it = std::ranges::find(pkg.names, *name);
        if (it == pkg.names.end()) return false;
        required = std::max(required, i32(it - pkg.names.begin() + 1));
    }
    const auto referenced = opts.undo ? restore : std::max(previous, required);
    if (referenced < required || referenced > layout.name_count) return false;
    write_i32_at(bytes, layout.names_ref_count_pos, referenced);
    if (!replace_registry_string(bytes, layout, start, end, next)) return false;
    RealPackageLayout after;
    ImportDependencies fresh;
    if (!read_ue_uasset_inner(bytes, check, error, opts, &after) || !update_package_saved_hash(bytes, after) ||
        !read_ue_uasset_inner(bytes, check, error, opts, &after) || !check_write_layout(check, after, bytes, error) ||
        !inspect_dependencies(bytes, check, after, owner, index, fresh) || fresh.contains != deps.contains ||
        !registry_tag(bytes, after, check.exports[owner], type, "RowStructure", next, start, end) || after.names_ref_count != referenced ||
        check.exports[owner].raw_tail != plan.bytes || !read_data_table_page(check, check.exports[owner], 0, 0, page, error) ||
        page.row_struct_index != index || page.total_rows || check.exports.size() != pkg.exports.size()) return false;
    for (size_t i = 0; i < check.exports.size(); ++i)
        if (i != owner && check.exports[i].raw_tail != pkg.exports[i].raw_tail) return false;
    return true;
}

struct ImportEdit {
    std::vector<u8> bytes;
    PackageData pkg;
    RealPackageLayout layout;
    ImportDependencies deps;

    bool refresh(std::string& error) {
        return read_ue_uasset_inner(bytes, pkg, error, {}, &layout) && prepare_header_growth(bytes, layout, error);
    }

    bool tables(size_t owner, i32 reference, std::string& error) {
        deps = {};
        const auto& s = pkg.summary;
        size_t end = bytes.size() >= 4 ? bytes.size() - 4 : 0;
        u32 magic = 0;
        const bool legacy = reference < 0 && s.ue4_version == 513 && s.legacy_file_version == -7 && !s.ue5_version &&
            !layout.soft_package_count && !layout.has_registry_dependencies && !layout.has_trailer &&
            layout.bulk_data_start_offset == i64(end) && get_u32(bytes, end, magic) && magic == kUePackageMagic;
        if ((!legacy && s.ue4_version < kUE4LocalizationId) || s.ue4_version > 522 || s.licensee_version ||
            (s.ue4_version < kUE4AddedPackageOwner && s.ue5_version) ||
            (s.ue5_version && (s.ue5_version < 1000 || s.ue5_version > kUE5ImportTypeHierarchies)) ||
            pkg.imports.empty() || bytes.size() >= size_t(INT32_MAX) ||
            !inspect_dependencies(bytes, pkg, layout, owner, reference, deps)) {
            error = "unsupported reference dependency layout"; return false;
        }
        return check_write_layout(pkg, layout, bytes, error);
    }

    bool validate(size_t owner, i32 reference, std::string& error) {
        return tables(owner, reference, error) && check_export_relocation(pkg, layout, bytes.size(), error);
    }

    bool soft_tables(size_t owner, std::string& error) {
        if (!validate(owner, 0, error)) return false;
        const auto count = layout.soft_path_count;
        if (pkg.summary.ue4_version != 522 || pkg.summary.ue5_version < kUE5AddSoftObjectPathList || !deps.bits ||
            !layout.soft_package_count_pos || layout.soft_package_count < 1 || !layout.soft_path_count_pos ||
            count < 1 || size_t(count) != pkg.soft_object_paths.size() || layout.soft_path_offset <= 0 ||
            u64(layout.soft_path_offset) < layout.name_map_end || layout.soft_path_end > u64(layout.import_offset) ||
            layout.soft_path_end < u64(layout.soft_path_offset) + u64(count) * 20 ||
            std::ranges::any_of(layout.header_offsets, [&](const auto& slot) {
                return (slot.value > layout.soft_path_offset && u64(slot.value) < layout.soft_path_end) ||
                       (slot.value > layout.soft_package_offset && slot.value < layout.searchable_names_offset);
            })) {
            error = "unsupported soft path dependency layout"; return false;
        }
        return true;
    }

    bool soft_game(size_t index) const {
        return bytes[deps.bits_end + 4 + index / 8] & (1u << (index % 8));
    }

    bool splice(size_t end, size_t remove, std::span<const u8> add, std::string& error, bool last_export = false) {
        if (end > layout.total_header_size || end > bytes.size() || remove > end || add.size() > INT32_MAX || remove > INT32_MAX) {
            error = "invalid dependency boundary"; return false;
        }
        const auto delta = i32(add.size()) - i32(remove);
        if (remove) bytes.erase(bytes.begin() + end - remove, bytes.begin() + end);
        if (!add.empty()) bytes.insert(bytes.begin() + end - remove, add.begin(), add.end());
        if (!apply_insert_relocations(bytes, layout, i64(end), delta, false, remove != 0, 0, last_export)) {
            error = "dependency relocation overflow"; return false;
        }
        return refresh(error);
    }
};

bool import_bytes(const PackageData& pkg, std::span<const ImportEntry> records, std::vector<u8>& out, std::string& error) {
    auto name = [&](const std::string& value) {
        const auto it = std::ranges::find(pkg.names, value);
        if (it == pkg.names.end()) { error = "missing import name"; return false; }
        put_i32(out, i32(it - pkg.names.begin()));
        put_i32(out, 0);
        return true;
    };
    for (const auto& entry : records) {
        if (!name(entry.class_package) || !name(entry.class_name)) return false;
        put_i32(out, entry.outer_index);
        if (!name(entry.object_name) || (pkg.summary.ue4_version >= kUE4NonOuterPackageImport && !name(entry.package_name))) return false;
        if (pkg.summary.ue5_version >= kUE5OptionalResources) put_i32(out, 0);
    }
    return true;
}

}

bool detail::single_asset_registration(std::span<const u8> bytes, const PackageData& pkg, const RealPackageLayout& layout,
                                       size_t index, std::string_view registered_type) {
    ImportDependencies deps;
    return !registered_type.empty() && !layout.soft_package_count && !layout.unversioned &&
           inspect_dependencies(bytes, pkg, layout, index, 0, deps, registered_type);
}

bool prepare_ue_reference_import(std::span<const u8> source, size_t export_index, std::string_view path,
                                 std::span<const u8> target_package, std::vector<u8>& out, i32& new_index,
                                 PackageImportReceipt& receipt, std::string& error, const PackageReadOptions& opts, ReferenceUse use) {
    auto fail = [&](std::string_view text) { error = text; return false; };
    const bool game = use == ReferenceUse::Game;
    if (!game && use != ReferenceUse::EditorOnly) return fail("unknown dependency use");
    if (opts.receipt || opts.undo || !opts.reflection || source.size() > size_t(INT32_MAX - 8192))
        return fail("reference import requires reflection and a separate field edit");
    RealPackageLayout original;
    PackageData base;
    std::vector<ImportEntry> records;
    if (!read_ue_uasset_inner(source, base, error, opts, &original) || !check_write_layout(base, original, source, error) ||
        !detail::reference_imports(base, export_index, path, target_package, records, error)) return false;
    if (export_index >= base.exports.size() || records.empty() || records.size() > 2) return fail("invalid reference owner");
    std::vector<std::string> names;
    for (const auto& entry : records) {
        for (const auto* value : {&entry.class_package, &entry.class_name, &entry.object_name, &entry.package_name}) {
            if (std::ranges::find(base.names, *value) != base.names.end()) continue;
            if (std::ranges::any_of(base.names, [&](const auto& existing) {
                    return existing.size() == value->size() && std::ranges::equal(existing, *value,
                        [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
                })) return fail("case-conflicting import name");
            names.push_back(*value);
        }
    }
    ImportEdit edit;
    VerifiedBulk bulk;
    std::vector<i32> indices;
    std::vector<u8> inserted;
    i32 added = 0;
    const auto count = i32(base.imports.size() + records.size());
    PackageImportReceipt saved;
    if (!bulk.prepare(base, original, source, opts, error, &saved.directory_bias) ||
        !encode_appended_names(base, original, names, indices, inserted, added, error)) return false;
    edit.bytes.assign(source.begin(), source.end());
    if (!edit.refresh(error) || !edit.tables(export_index, -count, error)) return false;
    saved.relocated = !bulk.pointers.empty();
    saved.owner = export_index;
    saved.imports = i32(base.imports.size());
    saved.names = original.name_count;
    saved.name_end = original.name_map_end;
    saved.referenced = original.names_ref_count;
    if (original.generation_name_count_pos) std::memcpy(&saved.generation, source.data() + original.generation_name_count_pos, 4);
    auto& b = edit.bytes;
    const auto& deps = edit.deps;
    const auto& layout = edit.layout;
    if (added) {
        write_i32_at(b, layout.name_count_pos, saved.names + added);
        if (layout.generation_name_count_pos) write_i32_at(b, layout.generation_name_count_pos, saved.names + added);
        if (!edit.splice(layout.name_map_end, 0, inserted, error) || !update_package_saved_hash(b, layout) ||
            !edit.tables(export_index, -count, error)) return false;
    }
    std::vector<u8> imports, edge;
    if (!import_bytes(edit.pkg, records, imports, error)) return false;
    if (deps.bits) {
        std::memcpy(&saved.last_word, b.data() + deps.bits_end - 4, 4);
        if ((count + 31) / 32 != (saved.imports + 31) / 32 && !edit.splice(deps.bits_end, 0, std::array<u8, 4>{}, error)) return false;
        write_i32_at(b, deps.bits, count);
        for (auto i = saved.imports; i < count; ++i) {
            auto& byte = b[deps.bits + 4 + i / 8];
            const auto mask = u8(1u << (i % 8));
            byte = game ? u8(byte | mask) : u8(byte & ~mask);
        }
    }
    put_i32(edge, -count);
    write_i32_at(b, deps.row, deps.row_count + 1);
    if (!edit.splice(deps.row_end, 0, edge, error)) return false;
    write_i32_at(b, layout.import_count_pos, count);
    if (!edit.splice(layout.export_offset, 0, imports, error)) return false;
    edit.deps = {};
    if (!bulk.verify(b, layout, edit.pkg, opts, error) || !edit.tables(export_index, -count, error)) return false;
    if (!deps.contains || edit.pkg.imports.size() != size_t(count) || layout.name_count != saved.names + added ||
        layout.names_ref_count != saved.referenced ||
        edit.pkg.names.size() != size_t(layout.name_count) || !std::ranges::equal(base.names, std::span(edit.pkg.names).first(base.names.size())) ||
        !std::ranges::equal(edit.pkg.exports, base.exports, {}, &ExportEntry::raw_tail, &ExportEntry::raw_tail) ||
        (!saved.relocated && !std::ranges::equal(source.subspan(original.total_header_size), std::span(b).subspan(layout.total_header_size))))
        return fail("reference import changed package data");
    for (size_t i = 0; i < names.size(); ++i)
        if (edit.pkg.names[indices[i]] != names[i]) return fail("invalid import name index");
    for (size_t i = 0; i < records.size(); ++i) {
        const auto& want = records[i];
        const auto& got = edit.pkg.imports[saved.imports + i];
        if (want.class_package != got.class_package || want.class_name != got.class_name || want.object_name != got.object_name ||
            want.outer_index != got.outer_index || got.is_optional || (deps.bits && import_game_bit(b, deps, -saved.imports - i32(i) - 1) != game))
            return fail("incorrect import table entry");
    }
    saved.before = package_blake3(source);
    saved.after = package_blake3(b);
    std::vector<u8> check;
    if (!saved.restore(b, check, error) || !std::ranges::equal(check, source)) return false;
    receipt = std::move(saved);
    new_index = -count;
    out.swap(b);
    return true;
}

bool PackageImportReceipt::restore(std::span<const u8> prepared, std::vector<u8>& out, std::string& error) const {
    if (after.empty() || package_blake3(prepared) != after) { error = "import receipt does not match this package"; return false; }
    ImportEdit edit;
    auto& b = edit.bytes;
    b.assign(prepared.begin(), prepared.end());
    if (!edit.refresh(error)) return false;
    const auto count = i32(edit.pkg.imports.size());
    const auto& layout = edit.layout;
    const auto& deps = edit.deps;
    VerifiedBulk bulk;
    PackageData stable;
    if (relocated) {
        if (!edit.tables(owner, -count, error) || !read_ue_uasset(prepared, stable, error) || !bulk.inspect(stable, layout, prepared) ||
            bulk.directory_bias || (directory_bias && !bulk.directory_size)) { error = "invalid import payload boundary"; return false; }
    } else if (!edit.validate(owner, -count, error)) return false;
    if (!deps.contains || imports < 1 || imports >= count || count - imports > 2 ||
        name_end > layout.name_map_end || !deps.row_count) { error = "invalid import receipt boundary"; return false; }
    if (deps.bits) {
        const auto growth = (count + 31) / 32 != (imports + 31) / 32 ? 4 : 0;
        std::memcpy(b.data() + deps.bits_end - growth - 4, &last_word, 4);
        write_i32_at(b, deps.bits, imports);
        if (growth && !edit.splice(deps.bits_end, growth, {}, error)) return false;
    }
    write_i32_at(b, deps.row, deps.row_count - 1);
    if (!edit.splice(deps.row_end, 4, {}, error)) return false;
    write_i32_at(b, layout.import_count_pos, imports);
    if (!edit.splice(layout.export_offset, import_width(edit.pkg.summary) * (count - imports), {}, error)) return false;
    if (layout.name_map_end > name_end) {
        write_i32_at(b, layout.name_count_pos, names);
        if (layout.has_names_ref_count) write_i32_at(b, layout.names_ref_count_pos, referenced);
        if (layout.generation_name_count_pos) write_i32_at(b, layout.generation_name_count_pos, generation);
        if (!edit.splice(layout.name_map_end, layout.name_map_end - name_end, {}, error)) return false;
    }
    if (relocated && !bulk.verify(b, layout, edit.pkg, {}, error)) return false;
    if (directory_bias && !restore_directory(b, directory_bias, error)) return false;
    if ((!relocated && !update_package_saved_hash(b, layout)) || package_blake3(b) != before) {
        error = "reference import reversal mismatch"; return false;
    }
    out.swap(b);
    return true;
}

bool prepare_ue_soft_asset_path(std::span<const u8> source, const SoftAssetPath& path, std::vector<u8>& out,
                                PackageSoftPathReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    const auto fail = [&](std::string_view reason) { error = reason; return false; };
    if (!opts.reflection || opts.undo || opts.receipt || source.size() >= size_t(INT32_MAX - 8192))
        return fail("soft asset preparation requires reflection and a separate field edit");
    ImportEdit edit;
    auto& b = edit.bytes;
    const auto& layout = edit.layout;
    b.assign(source.begin(), source.end());
    if (!read_ue_uasset_inner(b, edit.pkg, error, opts, &edit.layout) || !prepare_header_growth(b, edit.layout, error) ||
        !edit.soft_tables(path.export_index, error) || !detail::valid_soft_target(edit.pkg, path, error)) return false;
    const auto old = path.current.substr(0, path.current.find('.'));
    const auto dot = path.target.find('.');
    const std::array<std::string, 2> names{std::string(path.target.substr(0, dot)), std::string(path.target.substr(dot + 1))};
    const auto package = detail::asset::folded(names.front());
    for (const auto& entry : edit.pkg.soft_object_paths) {
        const auto key = detail::asset::folded(std::string_view(entry).substr(0, entry.find('.')));
        if (key == package || (entry != path.current && key == detail::asset::folded(old)))
            return fail("ambiguous or already present soft package path");
    }
    if (std::ranges::count(edit.pkg.names, names.front()) > 1 || std::ranges::count(edit.pkg.names, names.back()) > 1 ||
        std::ranges::any_of(edit.pkg.names, [&](const auto& name) {
            return name.starts_with('/') && name != names.front() && detail::asset::folded(name) == package;
        })) return fail("ambiguous soft asset name");
    const auto count = layout.soft_package_count;
    size_t pos = layout.soft_package_offset;
    std::unordered_set<std::string> packages{package};
    i32 prior = -1;
    for (i32 i = 0; i < count; ++i) {
        u32 id, suffix;
        if (!get_u32(b, pos, id) || !get_u32(b, pos, suffix) || suffix || id >= edit.pkg.names.size())
            return fail("invalid soft package name reference");
        const auto& key = edit.pkg.names[id];
        if (!key.starts_with('/') || !packages.insert(detail::asset::folded(key)).second)
            return fail("invalid or duplicate soft package");
        if (key == old) prior = i;
    }
    if (prior < 0) return fail("missing soft package dependency");
    const bool game = edit.soft_game(prior);
    const auto original = layout;
    const auto depends = edit.pkg.summary.depends_offset;
    auto paths = std::move(edit.pkg.soft_object_paths);
    paths.emplace_back(path.target);
    PackageSoftPathReceipt saved;
    saved.owner = path.export_index;
    saved.names = layout.name_count;
    saved.name_end = layout.name_map_end;
    saved.referenced = layout.names_ref_count;
    if (layout.generation_name_count_pos) std::memcpy(&saved.generation, b.data() + layout.generation_name_count_pos, 4);
    std::vector<i32> ids;
    std::vector<u8> added_names;
    i32 added = 0;
    if (!encode_appended_names(edit.pkg, layout, names, ids, added_names, added, error)) return false;
    write_i32_at(b, layout.names_ref_count_pos, std::max(saved.referenced, std::max(ids[0], ids[1]) + 1));
    if (added) {
        write_i32_at(b, layout.name_count_pos, saved.names + added);
        if (layout.generation_name_count_pos) write_i32_at(b, layout.generation_name_count_pos, saved.names + added);
        if (!edit.splice(layout.name_map_end, 0, added_names, error)) return false;
    }
    std::vector<u8> slot(20);
    write_i32_at(slot, 0, ids.front());
    write_i32_at(slot, 8, ids.back());
    write_i32_at(b, layout.soft_path_count_pos, layout.soft_path_count + 1);
    if (!edit.splice(layout.soft_path_end, 0, slot, error) || !update_package_saved_hash(b, layout) ||
        !edit.soft_tables(saved.owner, error)) return false;
    const auto bits = edit.deps.bits_end;
    const auto end = bits + 4 + 4 * ((size_t(count) + 31) / 32);
    std::memcpy(&saved.last_word, b.data() + end - 4, 4);
    if (count % 32 == 0 && !edit.splice(end, 0, std::array<u8, 4>{}, error)) return false;
    write_i32_at(b, bits, count + 1);
    auto& byte = b[bits + 4 + count / 8];
    const auto mask = u8(1u << (count % 8));
    byte = game ? u8(byte | mask) : u8(byte & ~mask);
    write_i32_at(b, layout.soft_package_count_pos, count + 1);
    if (!edit.splice(layout.searchable_names_offset, 0, std::span(slot).first(8), error) || !update_package_saved_hash(b, layout) ||
        !edit.soft_tables(saved.owner, error)) return false;
    if (edit.pkg.soft_object_paths != paths || layout.soft_package_count != count + 1 || edit.soft_game(count) != game ||
        layout.name_count != saved.names + added || ids[0] >= layout.names_ref_count || ids[1] >= layout.names_ref_count ||
        !std::ranges::equal(std::span(b).subspan(layout.searchable_names_offset - 8, 8), std::span(slot).first(8)) ||
        !std::ranges::equal(source.subspan(original.import_offset, original.export_offset - original.import_offset),
                            std::span(b).subspan(layout.import_offset, layout.export_offset - layout.import_offset)) ||
        !std::ranges::equal(source.subspan(depends, original.searchable_names_offset - depends),
                            std::span(b).subspan(edit.pkg.summary.depends_offset, layout.searchable_names_offset - 8 - edit.pkg.summary.depends_offset)) ||
        !std::ranges::equal(source.subspan(original.total_header_size), std::span(b).subspan(layout.total_header_size)))
        return fail("soft path changed package data or dependencies");
    saved.before = package_blake3(source);
    saved.after = package_blake3(b);
    std::vector<u8> restored;
    if (!saved.restore(b, restored, error) || !std::ranges::equal(restored, source)) return false;
    receipt = std::move(saved);
    out.swap(b);
    return true;
}

bool PackageSoftPathReceipt::restore(std::span<const u8> prepared, std::vector<u8>& out, std::string& error) const {
    if (after.empty() || package_blake3(prepared) != after) { error = "soft path receipt does not match this package"; return false; }
    ImportEdit edit;
    auto& b = edit.bytes;
    const auto& layout = edit.layout;
    b.assign(prepared.begin(), prepared.end());
    if (!edit.refresh(error) || !edit.soft_tables(owner, error)) return false;
    const auto count = layout.soft_package_count - 1;
    if (layout.soft_path_count < 2 || count < 1 || name_end > layout.name_map_end || names > layout.name_count) {
        error = "invalid soft path receipt boundary"; return false;
    }
    const auto bits = edit.deps.bits_end;
    const auto end = bits + 4 + 4 * ((size_t(count) + 31) / 32);
    write_i32_at(b, bits, count);
    std::memcpy(b.data() + end - 4, &last_word, 4);
    if (count % 32 == 0 && !edit.splice(end + 4, 4, {}, error)) return false;
    write_i32_at(b, layout.soft_package_count_pos, count);
    if (!edit.splice(layout.searchable_names_offset, 8, {}, error)) return false;
    write_i32_at(b, layout.soft_path_count_pos, layout.soft_path_count - 1);
    if (!edit.splice(layout.soft_path_end, 20, {}, error)) return false;
    write_i32_at(b, layout.names_ref_count_pos, referenced);
    if (layout.name_map_end > name_end) {
        write_i32_at(b, layout.name_count_pos, names);
        if (layout.generation_name_count_pos) write_i32_at(b, layout.generation_name_count_pos, generation);
        if (!edit.splice(layout.name_map_end, layout.name_map_end - name_end, {}, error)) return false;
    }
    if (!update_package_saved_hash(b, layout) || package_blake3(b) != before) {
        error = "soft path reversal mismatch"; return false;
    }
    out.swap(b);
    return true;
}

namespace {

bool child_header(ImportEdit& edit, size_t owner, i32 dependency, bool remove, i32& generation, std::string& error,
                  i32 existing_class = 0, i32 second = 0, bool script_node = false) {
    const auto& layout = edit.layout;
    const auto& summary = edit.pkg.summary;
    const auto& deps = edit.deps;
    auto& bytes = edit.bytes;
    const auto count = i32(edit.pkg.exports.size());
    const auto child = remove ? count : count + 1;
    const auto last_import = -i32(edit.pkg.imports.size());
    const auto type = existing_class ? existing_class : last_import;
    if (count < 1 || type >= 0 || type < last_import || dependency >= child || dependency <= last_import ||
        (second && (existing_class || !dependency || second == dependency || second >= 0 || second <= last_import)) ||
        !edit.validate(owner, remove ? child : script_node ? dependency : type, error) || deps.row_count <= 0 ||
        layout.import_count_pos < 8 || layout.generation_name_count_pos < 4) return false;
    const auto width = (summary.depends_offset - layout.export_offset) / count;
    if (width != 112 && width != 104 && width != 96) return false;
    size_t pos = deps.row_end - 4;
    i32 previous = 0;
    if (!get_i32(bytes, pos, previous) || previous != (remove ? child : script_node ? dependency : last_import)) return false;
    if (script_node) {
        if (!existing_class || owner + 4 != size_t(child) || dependency != child - 1 || deps.row_count != 2 || !deps.contains ||
            deps.row_end + (remove ? 24 : 12) != size_t(layout.soft_package_offset)) return false;
        const auto root = i32(owner + 1);
        const std::array<i32, 6> attached{2, root, child, 0, 1, dependency};
        const std::array<i32, 3> detached{1, root, 0};
        if (remove ? std::memcmp(bytes.data() + deps.row_end, attached.data(), 24) :
                     std::memcmp(bytes.data() + deps.row_end, detached.data(), 12)) return false;
        write_i32_at(bytes, deps.row_end - 4, remove ? dependency : child);
        std::memcpy(bytes.data() + deps.row_end, remove ? detached.data() : attached.data(), 12);
    } else if (existing_class) {
        if (owner + 2 != size_t(child) || dependency >= 0 || deps.contains != remove || deps.row_count != 1 + remove ||
            deps.row_end + (remove ? 8 : 0) != size_t(layout.soft_package_offset)) return false;
        write_i32_at(bytes, deps.row, remove ? 1 : 2);
    } else {
        if (!deps.contains) return false;
        write_i32_at(bytes, deps.row_end - 4, remove ? type : child);
    }
    std::vector<u8> entry;
    if (remove) {
        const auto& last = layout.exports.back();
        if (count <= 1 || last.serial_size || last.serial_offset != u64(layout.bulk_data_start_offset) ||
            last.serial_size_pos != u64(summary.depends_offset - width + 28) || edit.pkg.exports.back().class_index != type) return false;
        edit.layout.exports.pop_back();
        write_i32_at(bytes, layout.import_count_pos - 8, count - 1);
        write_i32_at(bytes, layout.generation_name_count_pos - 4, generation);
        if (!edit.splice(summary.depends_offset, size_t(width), {}, error, true)) return false;
        for (int i = 0; i < 1 + bool(dependency) + bool(existing_class) + bool(second); ++i) {
            if (!edit.splice(layout.soft_package_offset, 4, {}, error)) return false;
        }
    } else {
        if (existing_class) put_i32(entry, script_node ? 0 : child);
        put_i32(entry, int(bool(dependency)) + int(bool(second)));
        if (dependency) put_i32(entry, dependency);
        if (second) put_i32(entry, second);
        if (!edit.splice(layout.soft_package_offset, 0, entry, error)) return false;
        std::memcpy(&generation, bytes.data() + layout.generation_name_count_pos - 4, 4);
        write_i32_at(bytes, layout.generation_name_count_pos - 4, child);
        write_i32_at(bytes, layout.import_count_pos - 8, child);
    }
    return true;
}

bool append_child(ImportEdit& edit, size_t owner, i32 cls, i32 outer, u32 flags, bool expression, i32 dependency,
                  i32& generation, std::string& error, bool reuse_class = false, i32 second = 0,
                  const detail::PreviewArrow* preview = nullptr) {
    const auto& pkg = edit.pkg;
    const auto& layout = edit.layout;
    const auto& s = pkg.summary;
    const i32 child = i32(pkg.exports.size()) + 1;
    if (pkg.exports.empty() || outer <= 0 || outer >= child || cls >= 0 || (!reuse_class && cls != -i32(pkg.imports.size())) ||
        !child_header(edit, owner, dependency, false, generation, error, reuse_class ? cls : 0, second, preview && reuse_class)) {
        if (error.empty()) error = "invalid local export dependency layout";
        return false;
    }
    const auto width = (s.depends_offset - layout.export_offset) / (child - 1);
    std::vector<u8> entry;
    const auto name = preview && !reuse_class ? preview->variable + "_GEN_VARIABLE" : pkg.imports[-(cls + 1)].object_name;
    const u32 number = reuse_class ? 2 : preview ? 0 : 1;
    if (!encode_fname_bytes(pkg, name, entry, error, number)) return false;
    std::vector<u8> record;
    for (i32 word : {cls, 0, 0, outer}) put_i32(record, word);
    record.insert(record.end(), entry.begin(), entry.end());
    put_u32(record, flags);
    put_u64(record, 0);
    put_u64(record, u64(layout.bulk_data_start_offset) + width);
    for (i32 word : {0, 0, expression ? 1 : 0}) put_i32(record, word);
    if (s.ue5_version < kUE5RemoveExportPackageGuid) record.resize(record.size() + 16);
    if (s.ue5_version >= kUE5TrackIsInherited) put_i32(record, 0);
    for (i32 word : {0, preview ? 0 : 1, 0}) put_i32(record, word);
    if (s.ue5_version >= kUE5OptionalResources) put_i32(record, 0);
    for (i32 word : {-1, 0, 0, 0, 0}) put_i32(record, word);
    if (s.ue5_version >= kUE5ScriptSerializationOffset) record.resize(record.size() + 16);
    edit.deps = {};
    if (record.size() != size_t(width) || !edit.splice(s.depends_offset, 0, record, error) ||
        !update_package_saved_hash(edit.bytes, layout) || !edit.validate(owner, child, error) || !edit.deps.contains ||
        pkg.exports.size() != size_t(child) || pkg.exports.back().class_index != cls || pkg.exports.back().outer_index != outer ||
        pkg.exports.back().object_name != name + (number ? "_" + std::to_string(number - 1) : "")) {
        if (error.empty()) error = "invalid appended local export";
        return false;
    }
    return true;
}

}

bool detail::DestructionBody::directory(std::span<const u8> source, size_t owner, size_t original, std::span<const u8> guid,
                                        std::vector<u8>& out, std::string& error) {
    const bool remove = guid.empty();
    ImportEdit edit;
    auto& bytes = edit.bytes;
    bytes.assign(source.begin(), source.end());
    auto& layout = edit.layout;
    const auto& pkg = edit.pkg;
    const auto& s = pkg.summary;
    if (bytes.size() >= size_t(INT32_MAX - 128) || !edit.refresh(error) || !check_write_layout(pkg, layout, bytes, error) ||
        s.legacy_file_version != -3 || s.ue4_version != 401 || s.ue5_version || s.package_flags || s.licensee_version ||
        layout.has_trailer || layout.world_tile_offset || layout.soft_package_count || layout.has_registry_dependencies ||
        layout.import_count_pos < 8 || layout.generation_name_count_pos < 4 || layout.import_offset <= 0 ||
        layout.name_map_end != size_t(layout.import_offset) || layout.import_offset + pkg.imports.size() * 28 != size_t(layout.export_offset) ||
        layout.export_offset + pkg.exports.size() * 68 != size_t(s.depends_offset) || s.depends_offset >= layout.soft_package_offset ||
        layout.soft_package_offset >= layout.thumbnail_offset || layout.thumbnail_offset >= layout.asset_registry_offset ||
        layout.asset_registry_offset >= s.total_header_size || layout.bulk_data_start_offset < s.total_header_size ||
        layout.bulk_data_start_offset >= i64(bytes.size()) || pkg.exports.empty() || owner >= pkg.exports.size() - size_t(remove) ||
        (!remove && (guid.size() != 16 || original >= pkg.exports.size()))) return false;
    const auto count = i32(pkg.exports.size());
    const auto child = count + !remove;
    size_t pos = layout.generation_name_count_pos - 4;
    i32 generation;
    if (!get_i32(bytes, pos, generation) || generation != count) return false;
    size_t end = s.total_header_size;
    size_t row = 0, after = 0;
    i32 entries = 0;
    pos = s.depends_offset;
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& e = pkg.exports[i];
        if (e.serial_offset != end || layout.exports[i].is_64bit ||
            layout.exports[i].serial_size_pos != size_t(layout.export_offset) + 68 * i + 24) return false;
        end += e.raw_tail.size();
        const auto start = pos;
        i32 n;
        if (!get_i32(bytes, pos, n) || n < 0 || pos > size_t(layout.soft_package_offset) ||
            size_t(n) > (size_t(layout.soft_package_offset) - pos) / 4 || (remove && i + 1 == size_t(count) && n)) return false;
        bool linked = false;
        for (i32 j = 0; j < n; ++j) {
            i32 id;
            if (!get_i32(bytes, pos, id) || !id || id < -i64(pkg.imports.size()) || id > count ||
                (id == child && (i != owner || j + 1 != n))) return false;
            if (i == owner && id == (remove ? child : i32(original + 1))) {
                if (linked) return false;
                linked = true;
            }
        }
        if (i == owner) {
            if (!linked) return false;
            row = start;
            after = pos;
            entries = n;
        }
    }
    if (pos != size_t(layout.soft_package_offset) || end != size_t(layout.bulk_data_start_offset)) return false;
    if (remove) {
        if (pkg.exports.back().raw_tail.size() != 32) return false;
        bytes.erase(bytes.begin() + end - 32, bytes.begin() + end);
        layout.bulk_data_start_offset -= 32;
        write_i64_at(bytes, layout.bulk_data_start_pos, layout.bulk_data_start_offset);
        layout.exports.pop_back();
        write_i32_at(bytes, layout.import_count_pos - 8, count - 1);
        write_i32_at(bytes, layout.generation_name_count_pos - 4, count - 1);
        if (!edit.splice(s.depends_offset, 68, {}, error, true) || !edit.splice(layout.soft_package_offset, 4, {}, error)) return false;
        write_i32_at(bytes, row - 68, entries - 1);
        if (!edit.splice(after - 68, 4, {}, error)) return false;
    } else {
        const size_t start = layout.export_offset + 68 * original;
        std::vector<u8> record(bytes.begin() + start, bytes.begin() + start + 68);
        std::vector<u8> body = pkg.exports[original].raw_tail;
        pos = 16;
        i32 number;
        if (body.size() != 32 || !get_i32(record, pos, number) || number <= 0 || number == INT32_MAX) return false;
        write_i32_at(record, 16, number + 1);
        std::ranges::copy(guid, body.begin() + 12);
        write_i32_at(bytes, row, entries + 1);
        if (!edit.splice(after, 0, encode_object_property_bytes(child), error) ||
            !edit.splice(layout.soft_package_offset, 0, encode_object_property_bytes(0), error)) return false;
        write_i32_at(record, 28, i32(layout.bulk_data_start_offset) + 68);
        bytes.insert(bytes.begin() + layout.bulk_data_start_offset, body.begin(), body.end());
        layout.bulk_data_start_offset += 32;
        write_i64_at(bytes, layout.bulk_data_start_pos, layout.bulk_data_start_offset);
        write_i32_at(bytes, layout.import_count_pos - 8, child);
        write_i32_at(bytes, layout.generation_name_count_pos - 4, child);
        if (!edit.splice(s.depends_offset, 0, record, error)) return false;
    }
    if (!check_write_layout(pkg, layout, bytes, error)) return false;
    out.swap(bytes);
    return true;
}

bool detail::LocalExportPlan::prepare(std::span<const u8> source, std::vector<u8>& out, i32& index,
                                      LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) {
    LocalExportReceipt saved;
    saved.owner = owner;
    saved.expression = expression;
    saved.dependency = dependency;
    saved.second_dependency = second_dependency;
    ImportEdit edit;
    const auto& pkg = edit.pkg;
    i32 cls = 0;
    if (!prepare_ue_reference_import(source, owner, type, {}, edit.bytes, cls, saved.type, error, opts, use) || !edit.refresh(error) ||
        !append_child(edit, owner, cls, outer, flags, expression, dependency, saved.generation, error, false, second_dependency)) return false;
    const i32 child = i32(pkg.exports.size());
    if (renderer_class) {
        saved.renderer_class = renderer_class;
        saved.renderer_material = renderer_material;
        std::vector<u8> staged;
        if (!prepare_ue_reference_import(edit.bytes, child - 1, "/Script/Niagara.Default__NiagaraStatelessEmitterDefault", {},
                                         staged, emitter_template, saved.emitter_template, error, opts)) return false;
        edit.bytes.swap(staged);
        if (!edit.refresh(error) || !append_child(edit, child - 1, renderer_class, child, 8, false, renderer_material,
                                                  saved.renderer_generation, error, true)) return false;
    }
    edit.pkg.reflection = opts.reflection;
    std::vector<ExportRewrite> writes;
    auto options = opts;
    options.receipt = &saved.data;
    std::vector<u8> check;
    if (!(renderer_class ? encode_emitter(edit.pkg, writes, error) : encode(edit.pkg, writes, error)) ||
        !rewrite_ue_uasset_exports(edit.bytes, writes, check, error, options)) return false;
    edit.bytes.swap(check);
    edit.deps = {};
    if (!edit.refresh(error) || !edit.validate(owner, child, error) || !edit.deps.contains) return false;
    edit.pkg.reflection = opts.reflection;
    if (!(renderer_class ? verify_emitter(pkg) : verify(pkg, error)) || !saved.restore(edit.bytes, check, error) ||
        !std::ranges::equal(check, source)) {
        if (error.empty()) error = "local export failed verification or restoration";
        return false;
    }
    index = child;
    receipt = std::move(saved);
    out.swap(edit.bytes);
    return true;
}

bool detail::PreviewArrow::prepare(std::span<const u8> source, size_t defaults, std::vector<u8>& out, i32& index,
                                   LocalExportReceipt& receipt, std::string& error, const PackageReadOptions& opts) const {
    ImportEdit edit;
    ExportRewrite names;
    if (!read_ue_uasset(source, edit.pkg, error, opts) || !validate(edit.pkg, defaults, names, error)) return false;
    LocalExportReceipt saved;
    const auto root = names.export_index;
    saved.owner = root;
    const auto cls = edit.pkg.exports[defaults].class_index;
    const auto node = edit.pkg.exports[root].class_index;
    const auto script = i32(root + 2);
    const auto component = script + 1;
    i32 arrow = 0, generation = 0;
    std::vector<u8> staged;
    auto options = opts;
    options.receipt = &saved.preview_names.emplace();
    if (!rewrite_ue_uasset_exports(source, std::span(&names, 1), staged, error, options) ||
        !prepare_ue_reference_import(staged, root, type, {}, edit.bytes, arrow, saved.type, error, opts) || !edit.refresh(error) ||
        !append_child(edit, root, arrow, cls, 41, false, 0, saved.generation, error, false, 0, this) ||
        !append_child(edit, root, node, script, 8, false, component, generation, error, true, 0, this) || generation != component) return false;
    edit.pkg.reflection = opts.reflection;
    std::vector<ExportRewrite> writes;
    options.receipt = &saved.data;
    if (!encode(edit.pkg, writes, error) || !rewrite_ue_uasset_exports(edit.bytes, writes, staged, error, options)) return false;
    std::vector<u8> restored;
    if (!saved.restore(staged, restored, error) || !std::ranges::equal(restored, source)) return false;
    index = component;
    receipt = std::move(saved);
    out.swap(staged);
    return true;
}

bool detail::PreviewArrow::restore(const LocalExportReceipt& saved, std::span<const u8> prepared,
                                   std::vector<u8>& out, std::string& error) {
    PackageData pkg;
    PackageReadOptions opts;
    opts.undo = &saved.data;
    std::vector<ExportRewrite> writes;
    const auto root = saved.owner;
    if (!read_ue_uasset(prepared, pkg, error, opts) || root + 4 != pkg.exports.size() || !detach(pkg, writes, error) ||
        !std::ranges::all_of(writes, [&](const auto& change) { return saved.data.reverses(pkg, change); })) return false;
    ImportEdit edit;
    std::vector<u8> named;
    i32 component = i32(root + 3), generation = saved.generation;
    if (!rewrite_ue_uasset_exports(prepared, writes, edit.bytes, error, opts) || !edit.refresh(error) ||
        !child_header(edit, root, component, true, component, error, pkg.exports[root].class_index, 0, true) ||
        !update_package_saved_hash(edit.bytes, edit.layout) || !child_header(edit, root, 0, true, generation, error) ||
        !update_package_saved_hash(edit.bytes, edit.layout) || !saved.type.restore(edit.bytes, named, error)) return false;
    opts.undo = &*saved.preview_names;
    ExportRewrite unchanged{root, writes[0].bytes};
    return rewrite_ue_uasset_exports(named, std::span(&unchanged, 1), out, error, opts);
}

bool LocalExportReceipt::restore(std::span<const u8> prepared, std::vector<u8>& out, std::string& error) const {
    if (preview_names) {
        if (detail::PreviewArrow::restore(*this, prepared, out, error)) return true;
        if (error.empty()) error = "preview arrow receipt mismatch";
        return false;
    }
    if (!body_prepared.empty()) {
        std::vector<u8> restored;
        if (package_blake3(prepared) != body_prepared || !detail::DestructionBody::directory(prepared, owner, 0, {}, restored, error) ||
            package_blake3(restored) != body_source) {
            error = "destructible body receipt mismatch";
            return false;
        }
        out.swap(restored);
        return true;
    }
    ImportEdit edit;
    PackageReadOptions options;
    options.undo = &data;
    PackageData pkg;
    if (!read_ue_uasset(prepared, pkg, error, options) || pkg.exports.size() < 2 || owner >= pkg.exports.size() - 1) {
        error = "invalid local export receipt source"; return false;
    }
    std::vector<ExportRewrite> writes(1);
    writes[0].export_index = pkg.exports.size() - 1;
    writes[0].update_script_offsets = pkg.summary.ue5_version >= kUE5ScriptSerializationOffset;
    if (!data.reverses(pkg, writes[0])) { error = "local export receipt mismatch"; return false; }
    if (renderer_class) {
        auto& emitter = writes.emplace_back();
        emitter.export_index = pkg.exports.size() - 2;
        emitter.update_script_offsets = true;
        if (!data.reverses(pkg, emitter)) { error = "emitter receipt mismatch"; return false; }
    }
    if (expression) {
        auto& change = writes.emplace_back();
        const auto& editor = pkg.exports[owner];
        change.export_index = owner;
        TaggedPropertyBlock block;
        if (!decode_tagged_properties(pkg, editor.raw_tail, block, error) || block.props.empty() ||
            block.bytes_consumed != editor.script_end_offset || block.bytes_consumed > editor.raw_tail.size()) return false;
        const auto& last = block.props.back();
        if (last.name != "ExpressionCollection" || last.type_display != "StructProperty(MaterialExpressionCollection(/Script/Engine))" ||
            last.tag_offset >= last.total_end_offset || last.total_end_offset != block.terminator_offset ||
            block.terminator_offset > block.bytes_consumed) return false;
        change.bytes.assign(editor.raw_tail.begin(), editor.raw_tail.begin() + last.tag_offset);
        change.bytes.insert(change.bytes.end(), editor.raw_tail.begin() + last.total_end_offset, editor.raw_tail.end());
        change.update_script_offsets = true;
        change.script_end_offset = editor.script_end_offset - (editor.raw_tail.size() - change.bytes.size());
        if (!data.reverses(pkg, change)) { error = "local expression collection mismatch"; return false; }
    }
    i32 previous = generation;
    if (!rewrite_ue_uasset_exports(prepared, writes, edit.bytes, error, options) || !edit.refresh(error)) return false;
    if (renderer_class) {
        i32 renderer_previous = renderer_generation;
        std::vector<u8> staged;
        if (!child_header(edit, pkg.exports.size() - 2, renderer_material, true, renderer_previous, error, renderer_class) ||
            !update_package_saved_hash(edit.bytes, edit.layout) || !emitter_template.restore(edit.bytes, staged, error)) {
            if (error.empty()) error = "renderer header reversal failed";
            return false;
        }
        edit.bytes.swap(staged);
        if (!edit.refresh(error)) return false;
    }
    if (!child_header(edit, owner, dependency, true, previous, error, 0, second_dependency) || !update_package_saved_hash(edit.bytes, edit.layout) ||
        !type.restore(edit.bytes, out, error)) {
        if (error.empty()) error = "local export header reversal failed";
        return false;
    }
    return true;
}

bool ensure_ue_uasset_import(std::span<const u8> source, size_t export_index, i32 old_index,
                             std::string_view target_path, std::span<const u8> target_package,
                             std::vector<u8>& out, i32& new_index, std::string& error) {
    auto fail = [&](std::string_view reason) { error = reason; return false; };
    PackageData pkg, target;
    RealPackageLayout layout, target_layout;
    if (!read_ue_uasset_inner(source, pkg, error, {}, &layout) || !check_write_layout(pkg, layout, source, error) ||
        !read_ue_uasset_inner(target_package, target, error, {}, &target_layout) ||
        !check_write_layout(target, target_layout, target_package, error)) return false;
    auto supported = [](const PackageSummary& s) {
        return s.legacy_file_version == -9 && s.ue4_version == 522 && s.ue5_version == kUE5ImportTypeHierarchies &&
               !s.licensee_version && s.saved_by.major == 5 && s.saved_by.minor == 8 && s.saved_by.patch == 4;
    };
    if (!supported(pkg.summary) || !supported(target.summary) || !layout.has_trailer ||
        !layout.trailer.payloads.empty() || layout.bulk_data_start_offset < 0 ||
        u64(layout.bulk_data_start_offset) + 4 != layout.trailer.trailer_offset ||
        layout.data_resource_pos + 4 != u64(layout.name_offset) || source.size() > INT32_MAX - 4096u)
        return fail("external imports require a supported UE 5.8.4 editor package without bulk data");
    const auto* old = import_at(pkg, old_index);
    const auto* parent = old ? import_at(pkg, old->outer_index) : nullptr;
    if (!package_import(parent) || (!parent->object_name.starts_with("/Game/") && !parent->object_name.starts_with("/Engine/")) ||
        old->is_optional || old->package_name != "None" ||
        !old->class_package.starts_with("/Script/") || !material_source(pkg, export_index, old_index))
        return fail("expected a direct material object reference with a native import and recognized export tails");
    const auto dot = target_path.rfind('.');
    if (dot == std::string_view::npos) return fail("target must be a full object path");
    const std::string path(target_path.substr(0, dot));
    const std::string name(target_path.substr(dot + 1));
    if (name.empty() || path.empty() || path.size() >= 1024 ||
        (!path.starts_with("/Game/") && !path.starts_with("/Engine/")) || path.find("//") != std::string::npos ||
        path.find_first_not_of("/ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos ||
        path.substr(path.rfind('/') + 1) != name || target.summary.folder_name != path || pkg.summary.folder_name == path)
        return fail("expected an external top-level object path matching the target package");
    const auto suffix = name.rfind('_');
    if (suffix != std::string::npos && suffix + 1 < name.size() && name.find_first_not_of("0123456789", suffix + 1) == std::string::npos)
        return fail("numbered import names are unsupported");
    auto same_name = [](std::string_view a, std::string_view b) {
        return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
    };
    if (same_name(name, "None") || same_name(pkg.summary.folder_name, path)) return fail("invalid external import identity");
    for (const auto& existing : pkg.names) {
        if ((existing != path && same_name(existing, path)) || (existing != name && same_name(existing, name)))
            return fail("case-conflicting target name");
    }
    bool matched = false;
    for (const auto& exp : target.exports) {
        if (exp.outer_index || !same_name(exp.object_name, name)) continue;
        if (matched || exp.object_name != name || !(exp.object_flags & 1) || exp.raw_tail.empty() ||
            native_class(target, exp, old->class_package) != old->class_name)
            return fail("target is ambiguous, private or not the same native class");
        matched = true;
    }
    if (!matched) return fail("target package has no matching top-level export");
    i32 outer = 0, object = 0;
    for (size_t i = 0; i < pkg.imports.size(); ++i) {
        const auto& entry = pkg.imports[i];
        if (entry.object_name != path) continue;
        if (outer || !package_import(&entry)) return fail("conflicting package import");
        outer = -i32(i) - 1;
    }
    const i32 original_count = i32(pkg.imports.size());
    i32 count = original_count;
    const bool add_package = !outer;
    if (add_package) outer = -(++count);
    for (size_t i = 0; i < pkg.imports.size(); ++i) {
        const auto& entry = pkg.imports[i];
        if (entry.outer_index != outer || entry.object_name != name) continue;
        if (object || entry.class_package != old->class_package || entry.class_name != old->class_name ||
            entry.package_name != "None" || entry.is_optional) return fail("conflicting object import");
        object = -i32(i) - 1;
    }
    const bool add_object = !object;
    if (add_object) object = -(++count);
    ImportDependencies deps;
    if (!inspect_dependencies(source, pkg, layout, export_index, object, deps)) return fail("unsupported import dependency layout");
    const bool package_game = import_game_bit(source, deps, old->outer_index) || (!add_package && import_game_bit(source, deps, outer));
    const bool object_game = import_game_bit(source, deps, old_index) || (!add_object && import_game_bit(source, deps, object));
    const std::array<std::string, 2> names{path, name};
    std::vector<i32> indices;
    std::vector<u8> bytes;
    const auto names_referenced = layout.names_ref_count;
    if (!append_ue_uasset_names(source, names, bytes, indices, error)) return false;
    PackageData current;
    auto refresh = [&] {
        return read_ue_uasset_inner(bytes, current, error, {}, &layout) && prepare_header_growth(bytes, layout, error);
    };
    if (!refresh()) return false;
    deps = {};
    if (!inspect_dependencies(bytes, current, layout, export_index, object, deps)) return fail("relocated dependency layout mismatch");
    write_i32_at(bytes, layout.names_ref_count_pos, names_referenced);
    std::vector<u8> additions;
    auto clone = [&](i32 index, i32 parent_index, i32 name_index) {
        const size_t start = layout.import_offset + 40 * size_t(-(index + 1));
        const size_t pos = additions.size();
        additions.insert(additions.end(), bytes.begin() + start, bytes.begin() + start + 40);
        write_i32_at(additions, pos + 16, parent_index);
        write_i32_at(additions, pos + 20, name_index);
        write_i32_at(additions, pos + 24, 0);
    };
    if (add_package) clone(old->outer_index, 0, indices[0]);
    if (add_object) clone(old_index, outer, indices[1]);
    // Descending insertions keep the remaining edit positions in the original coordinate space.
    auto insert = [&](size_t pos, const std::vector<u8>& data) {
        bytes.insert(bytes.begin() + pos, data.begin(), data.end());
        if (!apply_insert_relocations(bytes, layout, i64(pos), i32(data.size()), false)) return fail("import relocation overflow");
        return refresh();
    };
    if ((count + 31) / 32 > (original_count + 31) / 32 && !insert(deps.bits_end, std::vector<u8>(4))) return false;
    write_i32_at(bytes, deps.bits, count);
    auto set_bit = [&](i32 to, bool value) {
        const auto bit = size_t(-(to + 1));
        auto& word = bytes[deps.bits + 4 + bit / 8];
        const auto mask = u8(1u << (bit % 8));
        if (value) word |= mask;
        else word &= ~mask;
    };
    set_bit(outer, package_game);
    set_bit(object, object_game);
    if (!deps.contains) {
        std::vector<u8> edge;
        put_i32(edge, object);
        write_i32_at(bytes, deps.row, deps.row_count + 1);
        if (!insert(deps.row_end, edge)) return false;
    }
    if (!additions.empty()) {
        write_i32_at(bytes, layout.import_count_pos, count);
        if (!insert(layout.export_offset, additions)) return false;
    }
    ImportDependencies verify;
    if (!update_package_saved_hash(bytes, layout) || !check_write_layout(current, layout, bytes, error) ||
        !inspect_dependencies(bytes, current, layout, export_index, object, verify) || !verify.contains ||
        current.exports.size() != pkg.exports.size() || current.imports.size() != size_t(count) ||
        import_game_bit(bytes, verify, outer) != package_game || import_game_bit(bytes, verify, object) != object_game ||
        import_at(current, object)->object_name != name || import_at(current, object)->outer_index != outer ||
        import_at(current, outer)->object_name != path) return fail("import rewrite verification failed");
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        if (current.exports[i].raw_tail != pkg.exports[i].raw_tail) return fail("import relocation changed export data");
    }
    out.swap(bytes);
    new_index = object;
    return true;
}

bool set_ue_uasset_custom_version(std::span<const u8> original_bytes,
                                  std::string_view guid_or_name,
                                  i32 version,
                                  std::vector<u8>& out_bytes,
                                  std::string& err_out,
                                  const PackageReadOptions& opts) {
    const std::string key = resolve_custom_version_key(guid_or_name);
    if (key.empty() || key.rfind("enum:", 0) == 0) {
        err_out = "invalid CustomVersion GUID or name: " + std::string(guid_or_name);
        return false;
    }
    std::array<u8, 16> guid_disk{};
    if (!parse_ue_guid_to_disk(key, guid_disk)) {
        err_out = "failed to parse CustomVersion GUID: " + key;
        return false;
    }

    PackageData pkg;
    RealPackageLayout layout;
    if (!read_ue_uasset_inner(original_bytes, pkg, err_out, opts, &layout)) return false;

    if (!check_write_layout(pkg, layout, original_bytes, err_out)) return false;
    for (const auto& rec : layout.custom_versions) {
        if (rec.key == key) {
            std::vector<u8> result(original_bytes.begin(), original_bytes.end());
            write_i32_at(result, rec.version_pos, version);
            if (!update_package_saved_hash(result, layout)) {
                err_out = "failed to update SavedHash";
                return false;
            }
            out_bytes.swap(result);
            return true;
        }
    }

    if (!layout.has_custom_versions_optimized || layout.custom_version_end > original_bytes.size()) {
        err_out = "inserting CustomVersion is only supported for optimized format (LegacyFileVersion <= -6)";
        return false;
    }

    if (!check_export_relocation(pkg, layout, original_bytes.size(), err_out)) return false;
    constexpr i32 kDelta = 20;
    const i64 cv_end = static_cast<i64>(layout.custom_version_end);
    std::vector<u8> result;
    result.reserve(original_bytes.size() + kDelta);
    result.insert(result.end(), original_bytes.begin(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(layout.custom_version_end));
    result.insert(result.end(), guid_disk.begin(), guid_disk.end());
    result.resize(result.size() + 4);
    std::memcpy(result.data() + result.size() - 4, &version, 4);
    result.insert(result.end(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(layout.custom_version_end),
                  original_bytes.end());

    write_i32_at(result, layout.custom_version_count_pos, static_cast<i32>(layout.custom_version_count + 1));
    RealPackageLayout updated = layout;
    if (!apply_insert_relocations(result, updated, cv_end, kDelta, true)) {
        err_out = "CustomVersion relocation overflow"; return false;
    }

    if (!update_package_saved_hash(result, updated)) {
        err_out = "failed to update SavedHash";
        return false;
    }
    PackageData verify;
    if (!read_ue_uasset(result, verify, err_out, opts) || verify.names != pkg.names ||
        verify.summary.find_custom_version(key) != version || verify.exports.size() != pkg.exports.size()) {
        err_out = "CustomVersion relocation verification failed"; return false;
    }
    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        if (verify.exports[i].raw_tail != pkg.exports[i].raw_tail) {
            err_out = "CustomVersion relocation changed export bytes"; return false;
        }
    }
    out_bytes.swap(result);
    return true;
}

bool read_package(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                  const PackageReadOptions& opts) {
    // Auto-detect real UE 4.x / 5.x `.uasset` (LegacyFileVersion in [-9, -2])
    if (bytes.size() >= 12) {
        u32 tag = 0;
        i32 legacy_ver = 0, next_i32 = 0;
        std::memcpy(&tag, bytes.data(), 4);
        std::memcpy(&legacy_ver, bytes.data() + 4, 4);
        std::memcpy(&next_i32, bytes.data() + 8, 4);
        const bool likely_real_ue =
            (tag == kUePackageMagic) && (legacy_ver <= -2 && legacy_ver >= -9) &&
            (legacy_ver == -9 || next_i32 == 864 || (legacy_ver == -8 && next_i32 == 0) ||
             legacy_ver >= -7);
        if (likely_real_ue) {
            std::string ue_err;
            if (read_ue_uasset(bytes, out, ue_err, opts)) return true;
            // Fallback to compact format if it happens to be a compact fixture with legacy_ver >= -7
            std::string compact_err;
            if (read_compact_package(bytes, out, compact_err)) return true;
            err_out = ue_err;
            return false;
        }
    }
    return read_compact_package(bytes, out, err_out);
}

static void project_special(std::ostream& out, const json::Value& value) {
    using Kind = json::Value::Kind;
    if (value.kind == Kind::Object) {
        out << "{ ";
        bool first = true;
        for (const auto& [name, child] : value.o) {
            if (!first) out << ", ";
            first = false;
            out << name << " = ";
            project_special(out, child);
        }
        out << " }";
    } else if (value.kind == Kind::Array) {
        out << '[';
        for (size_t i = 0; i < value.a.size(); ++i) {
            if (i) out << ", ";
            project_special(out, value.a[i]);
        }
        out << ']';
    } else if (value.kind == Kind::String) out << escape_vsl_str(value.s);
    else if (value.kind == Kind::UInt && value.u > INT64_MAX) out << '"' << value.u << '"';
    else out << json::dump(value);
}

std::string detail::special_asset_fields(const PackageData& pkg, const ExportEntry& exp) {
    SpecialExport special;
    std::string error;
    if (!read_special_export(pkg, exp, exp.raw_tail, special, error)) return {};
    std::ostringstream out;
    for (const auto* key : {"SourcePinPath", "TargetPinPath", "TargetRuntimes", "FileType", "ExecuteContextPath",
                            "ExternalPropertyPathDescriptions", "FunctionNamesStorage", "ElementKeys", "ElementKeyPrefix"}) {
        if (const auto* value = special.fields.get(key)) {
            out << key << " = ";
            project_special(out, *value);
            out << '\n';
        }
    }
    return out.str();
}

static Model project_package(const PackageData& pkg, std::string_view vsl_package_path,
                             bool decode_properties, const CodecRegistry* codecs,
                             SerializationContext* context, bool serialization,
                             std::string_view digest = {}, std::string* error = nullptr) {
    if (context) context->reset(pkg.exports.size());
    std::ostringstream oss;
    oss << "package " << vsl_package_path << "\n"
        << "using /ue/bootstrap/core\n\n"
        << "Summary : UEPackage {\n"
        << "    LegacyVer = " << pkg.summary.legacy_file_version << "\n"
        << "    UE4Ver = " << pkg.summary.ue4_version << "\n"
        << "    UE5Ver = " << pkg.summary.ue5_version << "\n";
    if (!digest.empty()) {
        oss << "    SourceBlake3 = " << escape_vsl_str(digest) << "\n"
            << "    EditMode = \"" << (serialization ? "Raw" : "Fields") << "\"\n";
    }
    auto engine_version = [&](const char* key, const EngineVersionRecord& v) {
        if (!v.major && !v.minor && !v.patch && !v.changelist && v.branch.empty()) return;
        oss << "    " << key << " { Major = " << v.major << ", Minor = " << v.minor
            << ", Patch = " << v.patch << ", RawChangelist = " << v.changelist
            << ", Branch = " << escape_vsl_str(v.branch) << " }\n";
    };
    engine_version("SavedByEngineVersion", pkg.summary.saved_by);
    engine_version("CompatibleWithEngineVersion", pkg.summary.compatible_with);
    if (pkg.summary.licensee_version != 0) {
        oss << "    LicenseeVer = " << pkg.summary.licensee_version << "\n";
    }
    oss << "    Flags = " << pkg.summary.package_flags << "\n"
        << "    Folder = " << escape_vsl_str(pkg.summary.folder_name) << "\n";
    if (!pkg.summary.saved_hash_hex.empty()) {
        oss << "    SavedHash = " << escape_vsl_str(pkg.summary.saved_hash_hex) << "\n";
    }
    if (!pkg.summary.custom_versions.empty()) {
        oss << "    CustomVersions = [\n";
        for (const auto& cv : pkg.summary.custom_versions) {
            oss << "        { Key = " << escape_vsl_str(cv.key);
            if (!cv.friendly_name.empty()) {
                oss << ", Name = " << escape_vsl_str(cv.friendly_name);
            }
            oss << ", Version = " << cv.version << " }\n";
        }
        oss << "    ]\n";
    }
    oss << "}\n\n";

    for (size_t i = 0; i < pkg.imports.size(); ++i) {
        const auto& imp = pkg.imports[i];
        oss << "Import_" << i << " : UEImport {\n"
            << "    ClassPackage = " << escape_vsl_str(imp.class_package) << "\n"
            << "    ClassName = " << escape_vsl_str(imp.class_name) << "\n"
            << "    OuterIndex = " << imp.outer_index << "\n"
            << "    ObjectName = " << escape_vsl_str(imp.object_name) << "\n"
            << "}\n";
    }
    if (!pkg.imports.empty()) oss << "\n";

    for (size_t i = 0; i < pkg.exports.size(); ++i) {
        const auto& exp = pkg.exports[i];
        auto* record = context && context->keep_exports ? &context->exports[i] : nullptr;
        if (record) record->raw_tail = exp.raw_tail;
        if (serialization) oss << "#[RawTail{ size = " << exp.raw_tail.size() << " }]\n";
        oss << "Export_" << i << " : UEExport {\n"
            << "    ObjectName = " << escape_vsl_str(exp.object_name) << "\n"
            << "    ClassIndex = " << exp.class_index << "\n"
            << "    SuperIndex = " << exp.super_index << "\n"
            << "    OuterIndex = " << exp.outer_index << "\n"
            << "    ObjectFlags = " << exp.object_flags << "\n";

        bool decoded_ok = false;
        if (decode_properties && !exp.raw_tail.empty()) {
            std::span<const u8> rem;
            TaggedPropertyBlock block;
            std::string perr;
            if (read_export_properties(pkg, exp, exp.raw_tail, block, rem, perr)) {
                decoded_ok = true;
                oss << "    Properties {\n";
                const auto keys = block.projected_keys();
                for (size_t k = 0; k < block.props.size(); ++k) {
                    const auto& pr = block.props[k];
                    oss << "        #[Prop{ type = " << escape_vsl_str(pr.type_display);
                    if (pr.array_index != 0) oss << ", index = " << pr.array_index;
                    if (!pr.reflected_type.empty()) oss << ", typeFromReflection = true";
                    if (pr.opaque_value) oss << ", opaque = true";
                    if (pr.has_opaque_children) oss << ", opaqueChildren = true";
                    oss << " }]\n";
                    oss << "        " << keys[k] << " = " << pr.vsl_value << "\n";
                }
                oss << "    }\n";
                // Remaining object-specific tail after Tagged Properties
                if (!rem.empty()) {
                    auto result = codecs ? codecs->read_export_tail(pkg, exp, rem) : TailReadResult{};
                    if (!serialization) {
                        const auto& fields = digest.empty() ? result.asset_fields_vsl : result.fields_vsl;
                        if (result.status == TailReadResult::Status::Decoded && !fields.empty())
                            oss << "    NativeFields {\n" << fields << "    }\n";
                        if (!digest.empty() && result.status == TailReadResult::Status::Rejected)
                            oss << "    TailError = " << escape_vsl_str(result.schema + ": " + result.error) << "\n";
                        if (record) record->tail = std::move(result);
                    } else if (result.status == TailReadResult::Status::Decoded) {
                        oss << "    DecodedTail {\n"
                            << "        Schema = " << escape_vsl_str(result.schema) << "\n"
                            << "        TargetClass = " << escape_vsl_str(result.target) << "\n"
                            << "        Fields {\n" << result.fields_vsl << "        }\n"
                            << "        RawHex = " << escape_vsl_str(bytes_to_hex(rem)) << "\n    }\n";
                    } else {
                        if (!result.error.empty())
                            oss << "    TailError = " << escape_vsl_str(result.schema + ": " + result.error) << "\n";
                        oss << "    ObjectTailHex = " << escape_vsl_str(bytes_to_hex(rem)) << "\n";
                    }
                }
            } else {
                SpecialExport special;
                std::string detail_error;
                if (read_special_export(pkg, exp, exp.raw_tail, special, detail_error) && !special.fields.get("Json")) {
                    oss << "    SpecialExport { ReadOnly = true, Complete = " << (special.complete ? "true" : "false")
                        << ", BytesConsumed = " << special.bytes_consumed << ", Fields = ";
                    project_special(oss, special.fields);
                    oss << " }\n";
                    perr.clear();
                } else if (serialization || !digest.empty()) {
                    oss << "    PropertyError = " << escape_vsl_str(perr.empty() ? "invalid property block" : perr) << "\n";
                }
                if (record) record->property_error = std::move(perr);
            }
        }
        if (serialization && !decoded_ok) {
            oss << "    TailHex = " << escape_vsl_str(bytes_to_hex(exp.raw_tail)) << "\n";
        }
        oss << "}\n";
    }

    if (!pkg.payload_ids.empty()) {
        oss << "Payloads = [";
        for (size_t i = 0; i < pkg.payload_ids.size(); ++i) {
            if (i > 0) oss << ", ";
            const size_t n = std::min<size_t>(pkg.payload_ids[i].size(), 16);
            oss << "@" << pkg.payload_ids[i].substr(0, n);
        }
        oss << "]\n";
    }

    auto parsed = text::parse_text(oss.str());
    if (parsed.diags.has_errors()) {
        if (error) *error = "package projection: " + parsed.diags.items.front().message;
        return {};
    }
    return std::move(parsed.model);
}

bool detail::project_edit(const PackageData& pkg, std::string_view path, std::string_view digest,
                          PackageEditView view, const CodecRegistry* codecs, Model& out, std::string& error,
                          SerializationContext* context) {
    if (view == PackageEditView::Asset) return project_asset(pkg, path, digest, codecs, out, error, nullptr, context);
    const bool raw = view == PackageEditView::Raw;
    auto candidate = project_package(pkg, path, !raw, codecs, context, raw, digest, &error);
    if (candidate.root_entries.empty()) return false;
    if (!candidate.package_ref || candidate.format_ref(candidate.package_ref) != path ||
        candidate.root_entries.size() != 1 + pkg.imports.size() + pkg.exports.size() + !pkg.payload_ids.empty()) {
        error = "invalid package path or projected root count";
        return false;
    }
    out = std::move(candidate);
    return true;
}

Model export_package_tables(const PackageData& pkg, std::string_view path, bool decode,
                            const CodecRegistry* codecs, SerializationContext* context) {
    return project_package(pkg, path, decode, codecs, context, false);
}

Model export_serialization_model(const PackageData& pkg, std::string_view path, bool decode,
                                 const CodecRegistry* codecs) {
    return project_package(pkg, path, decode, codecs, nullptr, true);
}

static bool read_fixture_model(const Model& m, PackageData& out, std::string& err_out,
                               const PackageData* incremental_base) {
    if (!validate(m, &err_out, {.max_depth = 128})) return false;
    if (incremental_base && incremental_base->summary.total_header_size != 0) {
        err_out = "real packages require rewrite_ue_edit_model with original bytes"; return false;
    }
    if (incremental_base) out.names = incremental_base->names;

    bool summary = false;
    for (u32 eid : m.root_entries) {
        const auto& e = m.entries[eid];
        if (e.tail == kNullId || m.tails[e.tail].kind != TailKind::Typed) {
            err_out = "unsupported fixture model entry"; return false;
        }
        u32 ty_id = m.tails[e.tail].a;
        if (ty_id == kNullId || m.types[ty_id].kind != TypeKind::Named) {
            err_out = "expected named fixture entry"; return false;
        }
        std::string ty_name = m.format_ref(m.types[ty_id].a);
        const auto expected = !summary ? std::string("Summary") : ty_name == "UEImport" && out.exports.empty()
            ? "Import_" + std::to_string(out.imports.size()) : "Export_" + std::to_string(out.exports.size());
        if (!e.head || m.format_ref(e.head) != expected || (ty_name == "UEPackage") != !summary ||
            (ty_name == "UEImport" && !out.exports.empty())) {
            err_out = "unexpected fixture root or entry order"; return false;
        }

        std::unordered_map<std::string, std::string> sf;
        std::unordered_map<std::string, i64> inf;
        std::unordered_map<std::string, u32> cf;
        read_fields(m, child_container_of(m, e), sf, inf, &cf);
        std::unordered_set<std::string> seen;
        for (auto child : m.container_entries(m.body_container_of(e))) {
            const auto& field = m.entries[child];
            const auto key = m.format_ref(field.head);
            bool known = false;
            if (ty_name == "UEPackage") {
                known = ((key == "LegacyVer" || key == "UE4Ver" || key == "UE5Ver" ||
                          key == "LicenseeVer" || key == "Flags") && inf.contains(key)) ||
                        ((key == "Folder" || key == "SavedHash") && sf.contains(key)) ||
                        (key == "CustomVersions" && cf.contains(key));
            } else if (ty_name == "UEImport") {
                known = ((key == "ClassPackage" || key == "ClassName" || key == "ObjectName") && sf.contains(key)) ||
                        (key == "OuterIndex" && inf.contains(key));
            } else if (ty_name == "UEExport") {
                known = ((key == "ObjectName" || key == "TailHex") && sf.contains(key)) ||
                        ((key == "ClassIndex" || key == "SuperIndex" || key == "OuterIndex" || key == "ObjectFlags") && inf.contains(key));
            }
            if (!known || !seen.insert(key).second) {
                err_out = "unsupported or duplicate fixture field: " + key;
                return false;
            }
            if (inf.contains(key)) {
                const auto number = inf.at(key);
                const bool flags = key == "Flags" || key == "ObjectFlags";
                if (flags ? number < 0 || number > UINT32_MAX : number < INT32_MIN || number > INT32_MAX) {
                    err_out = "fixture field out of range: " + key; return false;
                }
            }
        }

        if (ty_name == "UEPackage") {
            if (summary) { err_out = "duplicate UEPackage"; return false; }
            summary = true;
            if (inf.count("LegacyVer")) out.summary.legacy_file_version = static_cast<i32>(inf["LegacyVer"]);
            if (inf.count("UE4Ver")) out.summary.ue4_version = static_cast<i32>(inf["UE4Ver"]);
            if (inf.count("UE5Ver")) out.summary.ue5_version = static_cast<i32>(inf["UE5Ver"]);
            if (inf.count("LicenseeVer")) out.summary.licensee_version = static_cast<i32>(inf["LicenseeVer"]);
            if (inf.count("Flags")) out.summary.package_flags = static_cast<u32>(inf["Flags"]);
            if (sf.count("Folder")) out.summary.folder_name = sf["Folder"];
            if (sf.count("SavedHash")) out.summary.saved_hash_hex = sf["SavedHash"];
            if (cf.count("CustomVersions")) {
                const auto& arr = m.containers[cf["CustomVersions"]];
                if (arr.kind != ContainerKind::Bracket) { err_out = "expected CustomVersions array"; return false; }
                std::unordered_set<std::string> keys;
                for (u32 i = 0; i < arr.entries_cnt; ++i) {
                    const auto& item = m.entries[m.chld[arr.entries_off + i]];
                    if (item.tail == kNullId || m.tails[item.tail].kind != TailKind::Bare) {
                        err_out = "expected CustomVersion entry"; return false;
                    }
                    u32 vid = m.tails[item.tail].a;
                    if (vid == kNullId || m.values[vid].kind != ValueKind::Container) {
                        err_out = "expected CustomVersion object"; return false;
                    }
                    std::unordered_map<std::string, std::string> cv_sf;
                    std::unordered_map<std::string, i64> cv_inf;
                    const auto body = static_cast<u32>(m.values[vid].payload);
                    read_fields(m, body, cv_sf, cv_inf);
                    if (m.containers[body].kind != ContainerKind::Brace || !cv_sf.contains("Key") || cv_sf["Key"].empty() ||
                        !keys.insert(cv_sf["Key"]).second || !cv_inf.contains("Version") || cv_inf["Version"] < INT32_MIN ||
                        cv_inf["Version"] > INT32_MAX || m.containers[body].entries_cnt != 2 + cv_sf.count("Name")) {
                        err_out = "invalid or duplicate CustomVersion"; return false;
                    }
                    CustomVersionEntry cv;
                    cv.key = cv_sf["Key"];
                    cv.friendly_name = cv_sf["Name"];
                    cv.version = static_cast<i32>(cv_inf["Version"]);
                    if (cv.key.rfind("enum:", 0) == 0) cv.format = CustomVersionFormat::Enums;
                    out.summary.custom_versions.push_back(std::move(cv));
                }
            }
        } else if (ty_name == "UEImport") {
            ImportEntry imp;
            imp.class_package = sf["ClassPackage"];
            imp.class_name = sf["ClassName"];
            imp.outer_index = static_cast<i32>(inf["OuterIndex"]);
            imp.object_name = sf["ObjectName"];
            out.imports.push_back(std::move(imp));
        } else if (ty_name == "UEExport") {
            ExportEntry exp;
            exp.object_name = sf["ObjectName"];
            exp.class_index = static_cast<i32>(inf["ClassIndex"]);
            exp.super_index = static_cast<i32>(inf["SuperIndex"]);
            exp.outer_index = static_cast<i32>(inf["OuterIndex"]);
            exp.object_flags = static_cast<u32>(inf["ObjectFlags"]);
            auto th = sf.find("TailHex");
            if (th == sf.end()) {
                size_t idx = out.exports.size();
                if (incremental_base && idx < incremental_base->exports.size() && seen.size() == 5 &&
                    m.format_ref(e.head) == "Export_" + std::to_string(idx)) {
                    const auto& original = incremental_base->exports[idx];
                    if (exp.object_name != original.object_name || exp.class_index != original.class_index ||
                        exp.super_index != original.super_index || exp.outer_index != original.outer_index ||
                        exp.object_flags != original.object_flags) {
                        err_out = "missing TailHex with mismatched base export"; return false;
                    }
                    exp = original;
                } else {
                    err_out = "missing TailHex on export " + exp.object_name;
                    return false;
                }
            } else if (!hex_to_bytes(th->second, exp.raw_tail)) {
                err_out = "invalid TailHex on export " + exp.object_name;
                return false;
            }
            out.exports.push_back(std::move(exp));
        } else { err_out = "unsupported fixture type " + ty_name; return false; }
    }
    if (!summary) { err_out = "missing UEPackage summary"; return false; }
    if (incremental_base && (out.exports.size() != incremental_base->exports.size() ||
                             out.imports.size() != incremental_base->imports.size())) {
        err_out = "fixture base table sizes do not match"; return false;
    }
    return true;
}

bool rebuild_package_from_model(const Model& model, PackageData& out, std::string& error,
                                const PackageData* base) {
    PackageData candidate;
    if (!read_fixture_model(model, candidate, error, base)) return false;
    out = std::move(candidate);
    return true;
}

}  // namespace vsl::ext::ue_asset
