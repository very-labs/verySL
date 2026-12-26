#include "vsl/ext/ue_asset/payload_index.hpp"

#include <blake3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall LoadLibraryA(const char* file_name);
extern "C" __declspec(dllimport) void* __stdcall GetProcAddress(void* module, const char* proc_name);
#else
#include <dlfcn.h>
#endif

namespace vsl::ext::ue_asset {
namespace {

constexpr u32 kCompressedBufferMagic = 0xB7756362u;
constexpr size_t kCompressedBufferHeaderSize = 64;

u32 read_be32(const u8* p) {
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | u32(p[3]);
}

u64 read_be64(const u8* p) {
    return (u64(read_be32(p)) << 32) | u64(read_be32(p + 4));
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string blake3_digest_hex(std::span<const u8> bytes, size_t out_len) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    if (!bytes.empty()) blake3_hasher_update(&hasher, bytes.data(), bytes.size());
    std::array<u8, 32> digest{};
    blake3_hasher_finalize(&hasher, digest.data(), out_len);
    return bytes_to_hex(std::span<const u8>(digest.data(), out_len));
}

bool read_file_range(const std::string& path, u64 offset, size_t size,
                     std::vector<u8>& out, std::string& err_out) {
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs) {
        err_out = "cannot open file: " + path;
        return false;
    }
    ifs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!ifs) {
        err_out = "seek failed at offset " + std::to_string(offset);
        return false;
    }
    out.resize(size);
    if (size > 0) {
        ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
        if (!ifs) {
            err_out = "read failed at offset " + std::to_string(offset);
            return false;
        }
    }
    return true;
}

bool read_saved_hash_if_present(const std::string& path, u64 file_size, std::string& hex_out) {
    hex_out.clear();
    if (file_size < 44) return false;
    std::vector<u8> head;
    std::string err;
    if (!read_file_range(path, 0, 44, head, err)) return false;
    u32 tag = 0;
    i32 legacy_ver = 0, ue5_ver = 0;
    std::memcpy(&tag, head.data(), 4);
    std::memcpy(&legacy_ver, head.data() + 4, 4);
    std::memcpy(&ue5_ver, head.data() + 16, 4);
    if (tag == kUePackageMagic && legacy_ver <= -8 && ue5_ver >= 1016) {
        hex_out = bytes_to_hex(std::span<const u8>(head.data() + 24, 20));
        return true;
    }
    return false;
}

bool read_trailer_from_file(const std::string& path, u64 file_size,
                            PackageTrailerLayout& out, std::string& err_out) {
    constexpr size_t kFooterSize = 20;
    constexpr size_t kStaticHeaderSize = 28;
    if (file_size < kFooterSize + kStaticHeaderSize) {
        err_out = "file too small for FPackageTrailer";
        return false;
    }
    std::vector<u8> footer;
    if (!read_file_range(path, file_size - kFooterSize, kFooterSize, footer, err_out)) return false;
    u64 ftag = 0, tlen = 0;
    std::memcpy(&ftag, footer.data(), 8);
    std::memcpy(&tlen, footer.data() + 8, 8);
    if (ftag != 0x29BFCA045138DE76ull) {
        err_out = "no FPackageTrailer footer tag";
        return false;
    }
    if (tlen == 0 || tlen > file_size || tlen > 16ull * 1024 * 1024) {
        // Fallback only for huge trailers; inspect header length first.
        if (tlen == 0 || tlen > file_size) {
            err_out = "FPackageTrailer length out of range";
            return false;
        }
    }
    const u64 tstart = file_size - tlen;
    std::vector<u8> head;
    if (!read_file_range(path, tstart, kStaticHeaderSize, head, err_out)) return false;
    u64 htag = 0, plen = 0;
    u32 ver = 0, hlen = 0, num = 0;
    std::memcpy(&htag, head.data(), 8);
    std::memcpy(&ver, head.data() + 8, 4);
    std::memcpy(&hlen, head.data() + 12, 4);
    std::memcpy(&plen, head.data() + 16, 8);
    std::memcpy(&num, head.data() + 24, 4);
    if (htag != 0xD1C43B2E80A5F697ull) {
        err_out = "FPackageTrailer header tag mismatch";
        return false;
    }
    if (hlen < kStaticHeaderSize || hlen > tlen) {
        err_out = "FPackageTrailer header length out of range";
        return false;
    }
    out = {};
    out.trailer_offset = tstart;
    out.payload_segment_offset = tstart + hlen;
    out.payloads_data_length = static_cast<i64>(plen);
    out.version = static_cast<i32>(ver);
    if (num == 0) return true;

    const size_t entry_size = 44u + (ver >= 2u ? 4u : 0u) + (ver >= 1u ? 1u : 0u);
    const size_t table_bytes = hlen - kStaticHeaderSize;
    if (table_bytes != entry_size * static_cast<size_t>(num)) {
        err_out = "FPackageTrailer lookup table size mismatch";
        return false;
    }
    std::vector<u8> table;
    if (!read_file_range(path, tstart + kStaticHeaderSize, table_bytes, table, err_out)) return false;
    out.payloads.reserve(num);
    for (u32 i = 0; i < num; ++i) {
        const size_t e = static_cast<size_t>(i) * entry_size;
        TrailerPayloadRecord rec;
        rec.id_hex = bytes_to_hex(std::span<const u8>(table.data() + e, 20));
        rec.offset_field_pos = tstart + kStaticHeaderSize + e + 20;
        std::memcpy(&rec.offset_in_file, table.data() + e + 20, 8);
        std::memcpy(&rec.compressed_size, table.data() + e + 28, 8);
        std::memcpy(&rec.raw_size, table.data() + e + 36, 8);
        if (ver >= 2u) {
            std::memcpy(&rec.flags, table.data() + e + 44, 2);
            std::memcpy(&rec.filter_flags, table.data() + e + 46, 2);
            rec.access_mode = table[e + 48];
        } else if (ver >= 1u) {
            rec.access_mode = table[e + 44];
        }
        out.payloads.push_back(std::move(rec));
    }
    return true;
}

using OodleDecompressFn = std::intptr_t(*)(const void* comp, std::intptr_t comp_size,
                                           void* raw, std::intptr_t raw_size,
                                           int fuzz_safe, int check_crc, int verbosity,
                                           void* dec_buf_base, std::intptr_t dec_buf_size,
                                           void* fp_callback, void* cb_user,
                                           void* dec_mem, std::intptr_t dec_mem_size,
                                           int thread_phase);

}  // namespace

DataRefExtensionRegistry::DataRefExtensionRegistry() {
    register_digest_verifier("blake3", [](std::span<const u8> bytes, std::string_view expected, std::string& err) {
        const std::string got = blake3_digest_hex(bytes, 32);
        if (got != to_lower(expected)) {
            err = "blake3 mismatch (expected " + std::string(expected) + ", got " + got + ")";
            return false;
        }
        return true;
    });
    register_digest_verifier("iohash", [](std::span<const u8> bytes, std::string_view expected, std::string& err) {
        const std::string got = blake3_digest_hex(bytes, 20);
        if (got != to_lower(expected)) {
            err = "iohash mismatch (expected " + std::string(expected) + ", got " + got + ")";
            return false;
        }
        return true;
    });
    register_decompressor("none", [](std::span<const u8> comp, std::span<u8> raw_out, std::string& err) {
        if (comp.size() != raw_out.size()) {
            err = "uncompressed block size mismatch";
            return false;
        }
        if (!comp.empty()) std::memcpy(raw_out.data(), comp.data(), comp.size());
        return true;
    });
    register_resolver("trailer", [this](const ParsedDataRef& ref, const AssetPayloadIndex* index,
                                        std::vector<u8>& out, std::string& err) {
        if (!ref.sub_entry.empty()) {
            AssetPayloadIndex local_idx;
            if (!build_payload_index_from_file(ref.locator, local_idx, err)) return false;
            ResolvedPayload resolved;
            if (!resolve_payload(local_idx, ref.sub_entry, resolved, err)) return false;
            return read_payload_bytes(local_idx.asset_path, resolved, false, out, err, this);
        }
        if (!index) {
            err = "trailer resolver requires an AssetPayloadIndex";
            return false;
        }
        ResolvedPayload resolved;
        if (!resolve_payload(*index, ref.locator, resolved, err)) return false;
        return read_payload_bytes(index->asset_path, resolved, false, out, err, this);
    });
}

void DataRefExtensionRegistry::register_resolver(std::string scheme, DataRefResolverFn fn) {
    resolvers_[to_lower(scheme)] = std::move(fn);
}

void DataRefExtensionRegistry::register_digest_verifier(std::string algo, DigestVerifierFn fn) {
    verifiers_[to_lower(algo)] = std::move(fn);
}

void DataRefExtensionRegistry::register_decompressor(std::string codec, PayloadDecompressFn fn) {
    decompressors_[to_lower(codec)] = std::move(fn);
}

bool DataRefExtensionRegistry::resolve(const ParsedDataRef& ref,
                                       const AssetPayloadIndex* index,
                                       std::vector<u8>& out,
                                       std::string& err_out) const {
    const std::string key = ref.scheme.empty() ? "trailer" : to_lower(ref.scheme);
    auto it = resolvers_.find(key);
    if (it == resolvers_.end()) {
        err_out = "no DataRefResolver registered for scheme '" + key + "'";
        return false;
    }
    if (!it->second(ref, index, out, err_out)) return false;
    for (const auto& [k, v] : ref.params) {
        const std::string lk = to_lower(k);
        if (lk == "raw" || lk == "size") {
            char* end = nullptr;
            const unsigned long long expected_sz = std::strtoull(v.c_str(), &end, 10);
            if (!end || *end != '\0') {
                err_out = "invalid " + k + " parameter in DataRef: " + v;
                return false;
            }
            if (out.size() != static_cast<size_t>(expected_sz)) {
                err_out = "size mismatch (expected " + std::to_string(expected_sz) +
                          ", got " + std::to_string(out.size()) + ")";
                return false;
            }
        }
    }
    if (!ref.digest_hex.empty()) {
        std::string algo = ref.digest_algo;
        if (algo.empty()) {
            algo = (ref.digest_hex.size() == 40) ? "iohash" : "blake3";
        }
        if (!verify_digest(out, algo, ref.digest_hex, err_out)) return false;
    }
    return true;
}

bool DataRefExtensionRegistry::verify_digest(std::span<const u8> bytes,
                                             std::string_view algo,
                                             std::string_view expected_hex,
                                             std::string& err_out) const {
    auto it = verifiers_.find(to_lower(algo));
    if (it == verifiers_.end()) {
        err_out = "no DigestVerifier registered for algorithm '" + std::string(algo) + "'";
        return false;
    }
    return it->second(bytes, expected_hex, err_out);
}

bool DataRefExtensionRegistry::decompress(std::string_view codec,
                                          std::span<const u8> comp,
                                          std::span<u8> raw_out,
                                          std::string& err_out) const {
    auto it = decompressors_.find(to_lower(codec));
    if (it == decompressors_.end()) {
        err_out = "no PayloadDecompressor registered for codec '" + std::string(codec) + "'";
        return false;
    }
    return it->second(comp, raw_out, err_out);
}

bool DataRefExtensionRegistry::has_decompressor(std::string_view codec) const {
    return decompressors_.find(to_lower(codec)) != decompressors_.end();
}

bool DataRefExtensionRegistry::load_oodle_library(const std::string& path, std::string& err_out) {
    std::string lib_path = path;
    if (lib_path.empty()) {
        if (const char* env = std::getenv("VSL_OODLE_LIB")) lib_path = env;
    }
    if (lib_path.empty()) {
#ifdef _WIN32
        lib_path = "oo2core_9_win64.dll";
#elif defined(__APPLE__)
        lib_path = "liboo2coremac64.2.9.dylib";
#else
        lib_path = "liboo2corelinux64.so.9";
#endif
    }
#ifdef _WIN32
    void* lib = LoadLibraryA(lib_path.c_str());
    if (!lib) { err_out = "cannot load Oodle library: " + lib_path; return false; }
    auto fn = reinterpret_cast<OodleDecompressFn>(GetProcAddress(lib, "OodleLZ_Decompress"));
#else
    void* lib = dlopen(lib_path.c_str(), RTLD_LAZY);
    if (!lib) { err_out = "cannot load Oodle library: " + lib_path; return false; }
    auto fn = reinterpret_cast<OodleDecompressFn>(dlsym(lib, "OodleLZ_Decompress"));
#endif
    if (!fn) {
        err_out = "OodleLZ_Decompress symbol not found in " + lib_path;
        return false;
    }
    oodle_handle_ = lib;
    register_decompressor("oodle", [fn](std::span<const u8> comp, std::span<u8> raw_out, std::string& err) {
        const auto got = fn(comp.data(), static_cast<std::intptr_t>(comp.size()),
                            raw_out.data(), static_cast<std::intptr_t>(raw_out.size()),
                            1, 1, 0, nullptr, 0, nullptr, nullptr, nullptr, 0, 3);
        if (got != static_cast<std::intptr_t>(raw_out.size())) {
            err = "OodleLZ_Decompress failed";
            return false;
        }
        return true;
    });
    return true;
}

bool parse_data_ref(std::string_view text, ParsedDataRef& out, std::string& err_out) {
    out = {};
    if (!text.empty() && text.front() == '@') text.remove_prefix(1);
    if (text.empty()) {
        err_out = "empty DataRef";
        return false;
    }

    size_t digest_pos = std::string_view::npos;
    int bracket_depth = 0;
    for (size_t i = (text.front() == '#' ? 1 : 0); i < text.size(); ++i) {
        if (text[i] == '[') ++bracket_depth;
        else if (text[i] == ']' && bracket_depth > 0) --bracket_depth;
        else if (text[i] == '#' && bracket_depth == 0) {
            digest_pos = i;
            break;
        }
    }
    std::string_view head = (digest_pos == std::string_view::npos) ? text : text.substr(0, digest_pos);
    std::string_view digest = (digest_pos == std::string_view::npos) ? std::string_view{} : text.substr(digest_pos + 1);

    const size_t lparen = head.find('(');
    std::string_view loc = head;
    if (lparen != std::string_view::npos) {
        const size_t rparen = head.rfind(')');
        if (rparen == std::string_view::npos || rparen <= lparen) {
            err_out = "unterminated '(' in DataRef";
            return false;
        }
        loc = head.substr(0, lparen);
        std::string_view param_body = head.substr(lparen + 1, rparen - lparen - 1);
        size_t pos = 0;
        while (pos < param_body.size()) {
            size_t comma = param_body.find(',', pos);
            std::string_view item = (comma == std::string_view::npos)
                                        ? param_body.substr(pos)
                                        : param_body.substr(pos, comma - pos);
            std::string trimmed = trim(item);
            if (!trimmed.empty()) {
                const size_t eq = trimmed.find('=');
                if (eq == std::string::npos) {
                    err_out = "invalid DataRef param (expected k=v): " + trimmed;
                    return false;
                }
                out.params.emplace_back(trim(trimmed.substr(0, eq)), trim(trimmed.substr(eq + 1)));
            }
            if (comma == std::string_view::npos) break;
            pos = comma + 1;
        }
    }

    out.locator = trim(loc);
    const size_t lbracket = out.locator.find('[');
    if (lbracket != std::string::npos) {
        const size_t rbracket = out.locator.rfind(']');
        if (rbracket == std::string::npos || rbracket <= lbracket) {
            err_out = "unterminated '[' in DataRef locator";
            return false;
        }
        out.sub_entry = trim(std::string_view(out.locator).substr(lbracket + 1, rbracket - lbracket - 1));
        out.locator = trim(std::string_view(out.locator).substr(0, lbracket));
        if (out.sub_entry.empty()) {
            err_out = "empty sub-entry inside '[...]' in DataRef locator";
            return false;
        }
    }
    if (out.locator.empty()) {
        err_out = "missing locator in DataRef";
        return false;
    }
    const size_t scheme_sep = out.locator.find("://");
    if (scheme_sep != std::string::npos) {
        out.scheme = to_lower(out.locator.substr(0, scheme_sep));
    }
    if (!digest.empty()) {
        const size_t colon = digest.find(':');
        if (colon != std::string_view::npos) {
            out.digest_algo = to_lower(trim(digest.substr(0, colon)));
            out.digest_hex = to_lower(trim(digest.substr(colon + 1)));
        } else {
            out.digest_hex = to_lower(trim(digest));
            out.digest_algo = (out.digest_hex.size() == 40) ? "iohash" : "blake3";
        }
    }
    return true;
}

std::string_view access_mode_name(u8 mode) {
    switch (mode) {
        case 0: return "local";
        case 1: return "referenced";
        case 2: return "virtualized";
        default: return "unknown";
    }
}

std::string_view compression_method_name(u8 method) {
    switch (method) {
        case 0: return "none";
        case 3: return "oodle";
        case 4: return "lz4";
        default: return "unknown";
    }
}

std::string format_data_ref(const ResolvedPayload& payload, bool with_params) {
    std::ostringstream oss;
    if (!with_params) {
        const size_t n = std::min<size_t>(payload.id_hex.size(), 16);
        oss << "@" << payload.id_hex.substr(0, n);
        return oss.str();
    }
    oss << "@" << payload.id_hex
        << "(codec = " << compression_method_name(payload.compression)
        << ", raw = " << payload.raw_size
        << ", comp = " << payload.compressed_size << ")"
        << "#iohash:" << payload.id_hex;
    return oss.str();
}

bool is_external_data_ref(const ParsedDataRef& ref) {
    if (!ref.scheme.empty() && ref.scheme != "trailer") return true;
    if (ref.locator.empty()) return false;
    if (ref.locator.front() == '#') return false;
    if (ref.locator.find('/') != std::string::npos ||
        ref.locator.find('\\') != std::string::npos ||
        ref.locator.find('.') != std::string::npos) {
        return true;
    }
    const bool all_hex = std::all_of(ref.locator.begin(), ref.locator.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
    return !all_hex;
}

bool replace_trailer_payload(std::span<const u8> original_bytes,
                             std::string_view locator,
                             std::span<const u8> new_raw_bytes,
                             std::vector<u8>& out_bytes,
                             std::string& new_id_hex_out,
                             std::string& err_out,
                             const PackageReadOptions& opts) {
    PackageTrailerLayout tr;
    if (!inspect_package_trailer(original_bytes, tr, err_out)) return false;
    if (tr.payloads.empty()) {
        err_out = "package trailer has no payloads";
        return false;
    }

    size_t target_idx = tr.payloads.size();
    if (!locator.empty() && locator.front() == '#') {
        std::string num_str(locator.substr(1));
        char* end = nullptr;
        unsigned long parsed = std::strtoul(num_str.c_str(), &end, 10);
        if (!end || *end != '\0' || parsed >= tr.payloads.size()) {
            err_out = "payload index out of range: " + std::string(locator);
            return false;
        }
        target_idx = static_cast<size_t>(parsed);
    } else {
        const std::string needle = to_lower(locator);
        size_t matches = 0;
        for (size_t i = 0; i < tr.payloads.size(); ++i) {
            if (to_lower(tr.payloads[i].id_hex).starts_with(needle)) {
                target_idx = i;
                ++matches;
            }
        }
        if (matches != 1) {
            err_out = matches == 0 ? ("payload not found: " + std::string(locator))
                                   : ("ambiguous payload id prefix: " + std::string(locator));
            return false;
        }
    }

    const auto& target = tr.payloads[target_idx];
    if (target.access_mode != 0u) {
        err_out = "replacing non-local trailer payload is not supported";
        return false;
    }
    const size_t seg_off = static_cast<size_t>(tr.payload_segment_offset);
    const size_t old_off = seg_off + static_cast<size_t>(target.offset_in_file);
    const size_t old_sz = static_cast<size_t>(target.compressed_size);
    constexpr size_t kFooterSize = 20;
    if (old_off > original_bytes.size() - kFooterSize || old_sz > original_bytes.size() - kFooterSize - old_off) {
        err_out = "target payload range out of bounds";
        return false;
    }

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    if (!new_raw_bytes.empty()) blake3_hasher_update(&hasher, new_raw_bytes.data(), new_raw_bytes.size());
    std::array<u8, 32> raw_hash{};
    blake3_hasher_finalize(&hasher, raw_hash.data(), raw_hash.size());
    new_id_hex_out = bytes_to_hex(std::span<const u8>(raw_hash.data(), 20));

    std::vector<u8> fcb(kCompressedBufferHeaderSize, 0);
    fcb[0] = 0xB7; fcb[1] = 0x75; fcb[2] = 0x63; fcb[3] = 0x62;
    fcb[8] = 0;  // Method = None
    fcb[15] = 1; // BlockCount = 1 (BE)
    const u64 rsz = new_raw_bytes.size();
    const u64 csz = kCompressedBufferHeaderSize + rsz;
    for (int i = 0; i < 8; ++i) {
        fcb[16 + i] = static_cast<u8>((rsz >> (56 - i * 8)) & 0xFFu);
        fcb[24 + i] = static_cast<u8>((rsz >> (56 - i * 8)) & 0xFFu);
    }
    std::memcpy(fcb.data() + 32, raw_hash.data(), 32);
    fcb.insert(fcb.end(), new_raw_bytes.begin(), new_raw_bytes.end());

    const i64 delta = static_cast<i64>(csz) - static_cast<i64>(old_sz);
    std::vector<u8> result;
    result.reserve(original_bytes.size() - old_sz + fcb.size());
    result.insert(result.end(), original_bytes.begin(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(old_off));
    result.insert(result.end(), fcb.begin(), fcb.end());
    result.insert(result.end(),
                  original_bytes.begin() + static_cast<std::ptrdiff_t>(old_off + old_sz),
                  original_bytes.end());

    const size_t entry_pos = static_cast<size_t>(target.offset_field_pos) - 20;
    std::memcpy(result.data() + entry_pos, raw_hash.data(), 20);
    std::memcpy(result.data() + entry_pos + 28, &csz, 8);
    std::memcpy(result.data() + entry_pos + 36, &rsz, 8);

    const i64 old_local_end = target.offset_in_file + target.compressed_size;
    for (size_t i = 0; i < tr.payloads.size(); ++i) {
        if (i == target_idx) continue;
        const auto& rec = tr.payloads[i];
        if (rec.access_mode == 0u && rec.offset_in_file >= old_local_end) {
            const i64 shifted = rec.offset_in_file + delta;
            std::memcpy(result.data() + static_cast<size_t>(rec.offset_field_pos), &shifted, 8);
        }
    }

    const u64 new_plen = static_cast<u64>(tr.payloads_data_length + delta);
    std::memcpy(result.data() + static_cast<size_t>(tr.trailer_offset) + 16, &new_plen, 8);
    const size_t new_fpos = result.size() - kFooterSize;
    const u64 new_tlen = static_cast<u64>(result.size() - static_cast<size_t>(tr.trailer_offset));
    std::memcpy(result.data() + new_fpos + 8, &new_tlen, 8);

    RealPackageLayout layout;
    std::string lerr;
    if (inspect_real_package_layout(result, layout, lerr, opts) && layout.has_saved_hash) {
        update_package_saved_hash(result, layout);
    }
    out_bytes.swap(result);
    return true;
}

bool build_payload_index_from_file(const std::string& path,
                                   AssetPayloadIndex& out,
                                   std::string& err_out) {
    out = {};
    std::error_code ec;
    const u64 fsize = std::filesystem::file_size(std::filesystem::path(path), ec);
    if (ec) {
        err_out = "cannot stat file: " + path;
        return false;
    }
    out.asset_path = path;
    out.file_size = fsize;
    read_saved_hash_if_present(path, fsize, out.saved_hash_hex);
    if (!read_trailer_from_file(path, fsize, out.trailer, err_out)) return false;
    out.id_to_entry.reserve(out.trailer.payloads.size());
    for (size_t i = 0; i < out.trailer.payloads.size(); ++i) {
        out.id_to_entry[to_lower(out.trailer.payloads[i].id_hex)] = i;
    }
    return true;
}

bool resolve_payload(const AssetPayloadIndex& index,
                     std::string_view locator,
                     ResolvedPayload& out,
                     std::string& err_out) {
    out = {};
    size_t idx = index.trailer.payloads.size();
    if (!locator.empty() && locator.front() == '#') {
        std::string num_str(locator.substr(1));
        char* end = nullptr;
        unsigned long parsed = std::strtoul(num_str.c_str(), &end, 10);
        if (!end || *end != '\0' || parsed >= index.trailer.payloads.size()) {
            err_out = "payload index out of range: " + std::string(locator);
            return false;
        }
        idx = static_cast<size_t>(parsed);
    } else {
        const std::string needle = to_lower(locator);
        auto it = index.id_to_entry.find(needle);
        if (it != index.id_to_entry.end()) {
            idx = it->second;
        } else {
            size_t matches = 0;
            for (size_t i = 0; i < index.trailer.payloads.size(); ++i) {
                if (to_lower(index.trailer.payloads[i].id_hex).starts_with(needle)) {
                    idx = i;
                    ++matches;
                }
            }
            if (matches == 0) {
                err_out = "payload not found: " + std::string(locator);
                return false;
            }
            if (matches > 1) {
                err_out = "ambiguous payload id prefix: " + std::string(locator);
                return false;
            }
        }
    }

    const auto& rec = index.trailer.payloads[idx];
    out.id_hex = rec.id_hex;
    out.compressed_size = static_cast<u64>(rec.compressed_size);
    out.raw_size = static_cast<u64>(rec.raw_size);
    out.access_mode = rec.access_mode;
    if (rec.access_mode == 2u) {
        err_out = "virtualized payload requires external DDC/IoStore: " + rec.id_hex;
        return false;
    }
    out.file_offset = (rec.access_mode == 1u)
                          ? static_cast<u64>(rec.offset_in_file)
                          : (index.trailer.payload_segment_offset + static_cast<u64>(rec.offset_in_file));
    return true;
}

bool read_payload_header(const std::string& path,
                         ResolvedPayload& resolved,
                         std::string& err_out) {
    if (resolved.compressed_size < kCompressedBufferHeaderSize) {
        err_out = "payload too small for FCompressedBuffer header";
        return false;
    }
    std::vector<u8> head;
    if (!read_file_range(path, resolved.file_offset, kCompressedBufferHeaderSize, head, err_out)) {
        return false;
    }
    if (read_be32(head.data()) != kCompressedBufferMagic) {
        err_out = "payload does not start with FCompressedBuffer magic";
        return false;
    }
    resolved.compression = head[8];
    resolved.header_parsed = true;
    return true;
}

bool read_payload_bytes(const std::string& path,
                        const ResolvedPayload& resolved,
                        bool raw_compressed,
                        std::vector<u8>& out,
                        std::string& err_out,
                        const DataRefExtensionRegistry* registry) {
    std::vector<u8> buf;
    if (!read_file_range(path, resolved.file_offset, static_cast<size_t>(resolved.compressed_size), buf, err_out)) {
        return false;
    }
    if (raw_compressed) {
        out.swap(buf);
        return true;
    }
    if (buf.size() < kCompressedBufferHeaderSize || read_be32(buf.data()) != kCompressedBufferMagic) {
        err_out = "payload does not start with FCompressedBuffer magic";
        return false;
    }
    const u8 method = buf[8];
    const u8 block_exp = buf[11];
    const u32 block_count = read_be32(buf.data() + 12);
    const u64 total_raw_size = read_be64(buf.data() + 16);
    if (method == 0u) {
        if (kCompressedBufferHeaderSize + total_raw_size > buf.size()) {
            err_out = "truncated uncompressed FCompressedBuffer payload";
            return false;
        }
        out.assign(buf.begin() + static_cast<std::ptrdiff_t>(kCompressedBufferHeaderSize),
                   buf.begin() + static_cast<std::ptrdiff_t>(kCompressedBufferHeaderSize + total_raw_size));
        return true;
    }

    DataRefExtensionRegistry fallback_reg;
    const DataRefExtensionRegistry& reg = registry ? *registry : fallback_reg;
    const std::string_view codec = compression_method_name(method);
    const size_t data_off = kCompressedBufferHeaderSize + static_cast<size_t>(block_count) * 4u;
    if (data_off > buf.size()) {
        err_out = "truncated FCompressedBuffer block table";
        return false;
    }
    const u64 block_size = (block_exp >= 10u && block_exp <= 30u) ? (1ULL << block_exp) : total_raw_size;
    out.resize(static_cast<size_t>(total_raw_size));
    size_t src = data_off;
    size_t dst = 0;
    for (u32 b = 0; b < block_count; ++b) {
        const u32 comp_sz = read_be32(buf.data() + kCompressedBufferHeaderSize + static_cast<size_t>(b) * 4u);
        const size_t raw_sz = static_cast<size_t>(std::min<u64>(block_size, total_raw_size - dst));
        if (src + comp_sz > buf.size()) {
            err_out = "truncated compressed block in FCompressedBuffer";
            return false;
        }
        if (comp_sz == raw_sz) {
            std::memcpy(out.data() + dst, buf.data() + src, raw_sz);
        } else if (!reg.decompress(codec,
                                   std::span<const u8>(buf.data() + src, comp_sz),
                                   std::span<u8>(out.data() + dst, raw_sz),
                                   err_out)) {
            return false;
        }
        src += comp_sz;
        dst += raw_sz;
    }
    return true;
}

bool PayloadIndexCache::get_or_build(const std::string& path,
                                     const AssetPayloadIndex*& out,
                                     std::string& err_out) {
    out = nullptr;
    std::error_code ec;
    const u64 fsize = std::filesystem::file_size(std::filesystem::path(path), ec);
    if (ec) {
        err_out = "cannot stat file: " + path;
        return false;
    }
    std::string hash;
    read_saved_hash_if_present(path, fsize, hash);
    auto it = entries_.find(path);
    if (it != entries_.end() && it->second.file_size == fsize &&
        !hash.empty() && it->second.saved_hash_hex == hash) {
        out = &it->second;
        return true;
    }
    AssetPayloadIndex built;
    if (!build_payload_index_from_file(path, built, err_out)) return false;
    auto [pos, _] = entries_.insert_or_assign(path, std::move(built));
    out = &pos->second;
    return true;
}

void PayloadIndexCache::clear() {
    entries_.clear();
}

}  // namespace vsl::ext::ue_asset
