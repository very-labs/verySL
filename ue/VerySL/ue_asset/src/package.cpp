#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl_string.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace vsl::ext::ue_asset {
static_assert(std::endian::native == std::endian::little, "UE package codec requires little-endian host");

namespace {

// UE4 / UE5 version gates matching UE ObjectVersion.h enumerator ordinals.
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

constexpr i32 kUE5OptionalResources = 1003;
constexpr i32 kUE5RemoveExportPackageGuid = 1005;
constexpr i32 kUE5TrackIsInherited = 1006;
constexpr i32 kUE5SoftObjectPathRemoveAssetPathFNames = 1007;
constexpr i32 kUE5AddSoftObjectPathList = 1008;
constexpr i32 kUE5ScriptSerializationOffset = 1010;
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

bool read_ue_uasset(std::span<const u8> bytes, PackageData& out, std::string& err_out,
                    const PackageReadOptions& opts) {
    out = {};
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
        out.summary.saved_hash_hex = bytes_to_hex(bytes.subspan(p, 20));
        p += 20;
        if (!get_i32(bytes, p, total_header_size)) { err_out = "truncated TotalHeaderSize"; return false; }
    }

    if (legacy_ver <= -2) {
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
                if (!get_i32(bytes, p, cv.version)) {
                    err_out = "truncated CustomVersion version";
                    return false;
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
    }

    if (ue5_ver < kUE5PackageSavedHash) {
        if (!get_i32(bytes, p, total_header_size)) { err_out = "truncated TotalHeaderSize"; return false; }
    }
    out.summary.total_header_size = total_header_size;

    if (!get_fstring(bytes, p, out.summary.folder_name)) {
        err_out = "truncated PackageName";
        return false;
    }
    if (!get_u32(bytes, p, out.summary.package_flags)) {
        err_out = "truncated PackageFlags";
        return false;
    }
    const bool filter_editor_only = (out.summary.package_flags & 0x80000000u) != 0;

    i32 name_cnt = 0, name_off = 0;
    if (!get_i32(bytes, p, name_cnt) || !get_i32(bytes, p, name_off)) {
        err_out = "truncated NameCount/Offset";
        return false;
    }
    i32 sop_cnt = 0, sop_off = 0;
    if (ue5_ver >= kUE5AddSoftObjectPathList) {
        if (!get_i32(bytes, p, sop_cnt) || !get_i32(bytes, p, sop_off)) {
            err_out = "truncated SoftObjectPaths";
            return false;
        }
    }
    if (!filter_editor_only && ue4_ver >= kUE4LocalizationId) {
        std::string loc_id;
        if (!get_fstring(bytes, p, loc_id)) { err_out = "truncated LocalizationId"; return false; }
    }
    if (ue4_ver >= kUE4SerializeTextInPackages) {
        i32 g_cnt = 0, g_off = 0;
        if (!get_i32(bytes, p, g_cnt) || !get_i32(bytes, p, g_off)) {
            err_out = "truncated GatherableTextData";
            return false;
        }
    }
    i32 export_cnt = 0, export_off = 0;
    i32 import_cnt = 0, import_off = 0;
    if (!get_i32(bytes, p, export_cnt) || !get_i32(bytes, p, export_off) ||
        !get_i32(bytes, p, import_cnt) || !get_i32(bytes, p, import_off)) {
        err_out = "truncated Export/Import directory";
        return false;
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
        if (ok && ue5_ver >= kUE5VerseCells) ok = skip_n(16);
        if (ok && ue5_ver >= kUE5MetaDataSerializationOffset) ok = get_i32(bytes, mp, meta_off);
        if (ok) ok = get_i32(bytes, mp, dep_off);
        if (ok && ue4_ver >= kUE4AddStringAssetReferencesMap) ok = skip_n(8);
        if (ok && ue4_ver >= kUE4AddedSearchableNames) ok = skip_n(4);
        if (ok) ok = skip_n(4);  // ThumbnailTableOffset
        if (ok && ue5_ver >= kUE5ImportTypeHierarchies) ok = skip_n(8);
        if (ok && ue5_ver < kUE5PackageSavedHash) ok = skip_n(16);  // Legacy PackageGuid
        if (ok && !filter_editor_only && ue4_ver >= kUE4AddedPackageOwner) ok = skip_n(16);
        if (ok && !filter_editor_only && ue4_ver >= kUE4AddedPackageOwner && ue4_ver < kUE4NonOuterPackageImport) {
            ok = skip_n(16);
        }
        i32 gen_cnt = 0;
        if (ok) ok = get_i32(bytes, mp, gen_cnt) && gen_cnt >= 0 &&
                     static_cast<size_t>(gen_cnt) <= (bytes.size() - mp) / 8 &&
                     skip_n(static_cast<size_t>(gen_cnt) * 8);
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
        if (ok) ok = get_i32(bytes, mp, ar_off);
        if (ok) {
            out.summary.metadata_offset = meta_off;
            out.summary.depends_offset = dep_off;
            if (ar_off >= 0 && static_cast<size_t>(ar_off) < bytes.size()) {
                out.summary.asset_registry_offset = ar_off;
            }
        }
    }

    // Sanity checks on table counts/offsets
    auto bad_cnt = [&](i32 c) { return c < 0 || static_cast<size_t>(c) > bytes.size(); };
    auto bad_off = [&](i32 o, i32 c) {
        return c > 0 && (o < 0 || static_cast<size_t>(o) >= bytes.size());
    };
    if (bad_cnt(name_cnt) || bad_cnt(import_cnt) || bad_cnt(export_cnt) ||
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
    for (i32 i = 0; i < export_cnt; ++i) {
        ExportEntry ee;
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
            i32 ss = 0, so = 0;
            if (!get_i32(bytes, ep, ss) || !get_i32(bytes, ep, so) || ss < 0 || so < 0) {
                err_out = "truncated 32-bit Export serial offsets";
                return false;
            }
            serial_size = static_cast<u64>(ss);
            serial_off = static_cast<u64>(so);
        } else {
            if (!get_u64(bytes, ep, serial_size) || !get_u64(bytes, ep, serial_off)) {
                err_out = "truncated 64-bit Export serial offsets";
                return false;
            }
        }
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
            if (!get_u64(bytes, ep, ee.script_start_offset) ||
                !get_u64(bytes, ep, ee.script_end_offset)) {
                err_out = "truncated Export ScriptSerialization offsets";
                return false;
            }
        }

        if (serial_off <= bytes.size() && serial_size <= bytes.size() - serial_off) {
            ee.serial_offset = serial_off;
            ee.raw_tail.assign(bytes.begin() + static_cast<std::ptrdiff_t>(serial_off),
                               bytes.begin() + static_cast<std::ptrdiff_t>(serial_off + serial_size));
        }
        out.exports.push_back(std::move(ee));
    }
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

static Model project_package(const PackageData& pkg, std::string_view vsl_package_path,
                             bool decode_properties, const CodecRegistry* codecs,
                             SerializationContext* context, bool serialization) {
    if (context) {
        context->exports.clear();
        context->exports.resize(pkg.exports.size());
    }
    std::ostringstream oss;
    oss << "package " << vsl_package_path << "\n"
        << "using /ue/bootstrap/core\n\n"
        << "Summary : UEPackage {\n"
        << "    LegacyVer = " << pkg.summary.legacy_file_version << "\n"
        << "    UE4Ver = " << pkg.summary.ue4_version << "\n"
        << "    UE5Ver = " << pkg.summary.ue5_version << "\n";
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
        auto* record = context ? &context->exports[i] : nullptr;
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
                    oss << " }]\n";
                    oss << "        " << keys[k] << " = " << pr.vsl_value << "\n";
                }
                oss << "    }\n";
                // Remaining object-specific tail after Tagged Properties
                if (!rem.empty()) {
                    auto result = codecs ? codecs->read_export_tail(pkg, exp, rem) : TailReadResult{};
                    if (!serialization) {
                        if (result.status == TailReadResult::Status::Decoded && !result.asset_fields_vsl.empty())
                            oss << "    NativeFields {\n" << result.asset_fields_vsl << "    }\n";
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
            } else if (record) {
                record->property_error = std::move(perr);
            }
        }
        if (serialization && !decoded_ok) {
            oss << "    TailHex = " << escape_vsl_str(bytes_to_hex(exp.raw_tail)) << "\n";
        }
        oss << "}\n";
    }

    auto parsed = text::parse_text(oss.str());
    return std::move(parsed.model);
}

Model export_package_to_model(const PackageData& pkg, std::string_view path, bool decode,
                              const CodecRegistry* codecs, SerializationContext* context) {
    return project_package(pkg, path, decode, codecs, context, false);
}

Model export_serialization_model(const PackageData& pkg, std::string_view path, bool decode,
                                 const CodecRegistry* codecs) {
    return project_package(pkg, path, decode, codecs, nullptr, true);
}

bool rebuild_package_from_model(const Model& m,
                                PackageData& out,
                                std::string& err_out,
                                const PackageData* incremental_base) {
    out = {};
    if (incremental_base) out.names = incremental_base->names;

    for (u32 eid : m.root_entries) {
        const auto& e = m.entries[eid];
        if (e.tail == kNullId || m.tails[e.tail].kind != TailKind::Typed) continue;
        u32 ty_id = m.tails[e.tail].a;
        if (ty_id == kNullId || m.types[ty_id].kind != TypeKind::Named) continue;
        std::string ty_name = m.format_ref(m.types[ty_id].a);

        std::unordered_map<std::string, std::string> sf;
        std::unordered_map<std::string, i64> inf;
        std::unordered_map<std::string, u32> cf;
        read_fields(m, child_container_of(m, e), sf, inf, &cf);

        if (ty_name == "UEPackage") {
            if (inf.count("LegacyVer")) out.summary.legacy_file_version = static_cast<i32>(inf["LegacyVer"]);
            if (inf.count("UE4Ver")) out.summary.ue4_version = static_cast<i32>(inf["UE4Ver"]);
            if (inf.count("UE5Ver")) out.summary.ue5_version = static_cast<i32>(inf["UE5Ver"]);
            if (inf.count("LicenseeVer")) out.summary.licensee_version = static_cast<i32>(inf["LicenseeVer"]);
            if (inf.count("Flags")) out.summary.package_flags = static_cast<u32>(inf["Flags"]);
            if (sf.count("Folder")) out.summary.folder_name = sf["Folder"];
            if (sf.count("SavedHash")) out.summary.saved_hash_hex = sf["SavedHash"];
            if (cf.count("CustomVersions")) {
                const auto& arr = m.containers[cf["CustomVersions"]];
                for (u32 i = 0; i < arr.entries_cnt; ++i) {
                    const auto& item = m.entries[m.chld[arr.entries_off + i]];
                    if (item.tail == kNullId || m.tails[item.tail].kind != TailKind::Bare) continue;
                    u32 vid = m.tails[item.tail].a;
                    if (vid == kNullId || m.values[vid].kind != ValueKind::Container) continue;
                    std::unordered_map<std::string, std::string> cv_sf;
                    std::unordered_map<std::string, i64> cv_inf;
                    read_fields(m, static_cast<u32>(m.values[vid].payload), cv_sf, cv_inf);
                    CustomVersionEntry cv;
                    cv.key = cv_sf["Key"];
                    cv.friendly_name = cv_sf["Name"];
                    cv.version = static_cast<i32>(cv_inf["Version"]);
                    if (cv.key.rfind("enum:", 0) == 0) cv.format = CustomVersionFormat::Enums;
                    if (!cv.key.empty()) out.summary.custom_versions.push_back(std::move(cv));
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
                if (incremental_base && idx < incremental_base->exports.size() &&
                    incremental_base->exports[idx].object_name == exp.object_name) {
                    exp.raw_tail = incremental_base->exports[idx].raw_tail;
                } else {
                    err_out = "missing TailHex on export " + exp.object_name;
                    return false;
                }
            } else if (!hex_to_bytes(th->second, exp.raw_tail)) {
                err_out = "invalid TailHex on export " + exp.object_name;
                return false;
            }
            out.exports.push_back(std::move(exp));
        }
    }
    return true;
}

}  // namespace vsl::ext::ue_asset
