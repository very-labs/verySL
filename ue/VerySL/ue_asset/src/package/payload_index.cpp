#include "vsl/ext/ue_asset/payload_index.hpp"

#include <blake3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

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
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!ifs) {
        err_out = "cannot open file: " + path;
        return false;
    }
    const std::streamoff length = ifs.tellg();
    if (length < 0 || offset > u64(length) || size > u64(length) - offset ||
        size > u64(std::numeric_limits<std::streamsize>::max())) {
        err_out = "file range out of bounds"; return false;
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

bool read_trailer(u64 file_size, const auto& read, PackageTrailerLayout& output, std::string& err_out,
                  blake3_hasher* directory = nullptr) {
    constexpr size_t kFooterSize = 20;
    constexpr size_t kStaticHeaderSize = 28;
    if (file_size < kFooterSize + kStaticHeaderSize) {
        err_out = "file too small for FPackageTrailer";
        return false;
    }
    const auto footer = read(file_size - kFooterSize, kFooterSize);
    if (footer.size() != kFooterSize) return false;
    if (directory) blake3_hasher_update(directory, footer.data(), footer.size());
    u64 ftag = 0, tlen = 0;
    u32 end_tag = 0;
    std::memcpy(&ftag, footer.data(), 8);
    std::memcpy(&tlen, footer.data() + 8, 8);
    std::memcpy(&end_tag, footer.data() + 16, 4);
    if (ftag != 0x29BFCA045138DE76ull || end_tag != kUePackageMagic) {
        err_out = "no FPackageTrailer footer tag";
        return false;
    }
    if (tlen < kFooterSize + kStaticHeaderSize || tlen > file_size || tlen > INT64_MAX) {
        err_out = "FPackageTrailer length out of range";
        return false;
    }
    const u64 tstart = file_size - tlen;
    const auto head = read(tstart, kStaticHeaderSize + 1);
    if (head.size() != kStaticHeaderSize + 1) return false;
    u64 htag = 0, plen = 0;
    u32 ver = 0, hlen = 0, num = 0;
    std::memcpy(&htag, head.data(), 8);
    std::memcpy(&ver, head.data() + 8, 4);
    std::memcpy(&hlen, head.data() + 12, 4);
    std::memcpy(&plen, head.data() + 16, 8);
    const size_t header_size = kStaticHeaderSize + (ver == 0);
    const u8 legacy_access = ver == 0 ? head[24] : 0;
    std::memcpy(&num, head.data() + header_size - 4, 4);
    if (htag != 0xD1C43B2E80A5F697ull) {
        err_out = "FPackageTrailer header tag mismatch";
        return false;
    }
    if (ver > 2 || legacy_access > 2 || hlen < header_size || hlen > tlen - kFooterSize ||
        plen != tlen - kFooterSize - hlen || num > 1'000'000) {
        err_out = "invalid or unsupported FPackageTrailer header";
        return false;
    }
    PackageTrailerLayout out;
    out.trailer_offset = tstart;
    out.payload_segment_offset = tstart + hlen;
    out.payloads_data_length = static_cast<i64>(plen);
    out.version = static_cast<i32>(ver);
    const size_t entry_size = 44u + (ver >= 2u ? 4u : 0u) + (ver >= 1u ? 1u : 0u);
    const size_t table_bytes = hlen - header_size;
    if (table_bytes != entry_size * static_cast<size_t>(num)) {
        err_out = "FPackageTrailer lookup table size mismatch";
        return false;
    }
    if (directory) blake3_hasher_update(directory, head.data(), header_size);
    const auto table = read(tstart + header_size, table_bytes);
    if (table.size() != table_bytes) return false;
    if (directory && table_bytes) blake3_hasher_update(directory, table.data(), table_bytes);
    std::unordered_set<std::string> ids;
    std::vector<std::pair<i64, i64>> ranges;
    out.payloads.reserve(num);
    for (u32 i = 0; i < num; ++i) {
        const size_t e = static_cast<size_t>(i) * entry_size;
        TrailerPayloadRecord rec;
        rec.id_hex = bytes_to_hex(std::span<const u8>(table.data() + e, 20));
        rec.offset_field_pos = tstart + header_size + e + 20;
        std::memcpy(&rec.offset_in_file, table.data() + e + 20, 8);
        std::memcpy(&rec.compressed_size, table.data() + e + 28, 8);
        std::memcpy(&rec.raw_size, table.data() + e + 36, 8);
        if (ver >= 2u) {
            std::memcpy(&rec.flags, table.data() + e + 44, 2);
            std::memcpy(&rec.filter_flags, table.data() + e + 46, 2);
            rec.access_mode = table[e + 48];
        } else if (ver >= 1u) {
            rec.access_mode = table[e + 44];
        } else {
            rec.access_mode = rec.offset_in_file == -1 ? 2 : legacy_access;
        }
        if (rec.access_mode > 2 || rec.raw_size < 0 || rec.id_hex.find_first_not_of('0') == std::string::npos ||
            !ids.insert(rec.id_hex).second ||
            (rec.access_mode == 2 && (rec.offset_in_file != -1 || rec.compressed_size != -1)) ||
            (rec.access_mode != 2 && (rec.offset_in_file < 0 || rec.compressed_size <= 0 ||
                                      rec.offset_in_file > INT64_MAX - rec.compressed_size))) {
            err_out = "invalid or duplicate FPackageTrailer entry"; return false;
        }
        if (!rec.access_mode) {
            if (rec.offset_in_file + rec.compressed_size > out.payloads_data_length) {
                err_out = "local payload exceeds package trailer"; return false;
            }
            ranges.emplace_back(rec.offset_in_file, rec.offset_in_file + rec.compressed_size);
        }
        out.payloads.push_back(std::move(rec));
    }
    std::sort(ranges.begin(), ranges.end());
    for (size_t i = 1; i < ranges.size(); ++i) {
        if (ranges[i].first < ranges[i-1].second) { err_out = "overlapping local trailer payloads"; return false; }
    }
    output = std::move(out);
    return true;
}

bool decimal(std::string_view text, size_t& value) {
    if (text.empty()) return false;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && end == text.data() + text.size();
}

bool locate(const PackageTrailerLayout& tr, std::string_view locator, size_t& index, std::string& error) {
    if (locator.starts_with('#')) {
        if (decimal(locator.substr(1), index) && index < tr.payloads.size()) return true;
        error = "payload index out of range: " + std::string(locator); return false;
    }
    if (locator.empty() || locator.size() > 40) { error = "invalid payload id"; return false; }
    const auto prefix = to_lower(locator);
    index = tr.payloads.size();
    for (size_t i = 0; i < tr.payloads.size(); ++i) {
        if (!tr.payloads[i].id_hex.starts_with(prefix)) continue;
        if (index < tr.payloads.size()) { error = "ambiguous payload id prefix: " + prefix; return false; }
        index = i;
    }
    if (index == tr.payloads.size()) { error = "payload not found: " + prefix; return false; }
    return true;
}

u32 header_crc(std::span<const u8> data) {
    u32 crc = ~0u;
    for (auto byte : data) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}

bool buffer_header_size(std::span<const u8> bytes, const ResolvedPayload& meta, size_t& size, std::string& error) {
    constexpr size_t fixed = kCompressedBufferHeaderSize;
    if (meta.access_mode || bytes.size() < fixed || read_be32(bytes.data()) != kCompressedBufferMagic ||
        meta.compressed_size < fixed || read_be64(bytes.data() + 24) != meta.compressed_size ||
        read_be64(bytes.data() + 16) != meta.raw_size || bytes_to_hex(bytes.subspan(32, 20)) != meta.id_hex) {
        error = "invalid FCompressedBuffer magic, identity or sizes"; return false;
    }
    const auto method = bytes[8], exponent = bytes[11];
    const auto count = read_be32(bytes.data() + 12);
    size = fixed;
    if (!method) {
        if (count != 1 || meta.compressed_size - fixed != meta.raw_size) {
            error = "invalid uncompressed buffer size or count"; return false;
        }
    } else {
        if ((method != 3 && method != 4) || !meta.raw_size || exponent > 30 || !count ||
            count > (meta.compressed_size - fixed) / 4 || count > 4'194'304 ||
            count != 1 + ((meta.raw_size - 1) >> exponent)) {
            error = "unsupported or invalid compressed block layout"; return false;
        }
        size += 4 * size_t(count);
    }
    return true;
}

bool validate_header(std::span<const u8> bytes, const ResolvedPayload& meta, std::string& error) {
    size_t size;
    if (!buffer_header_size(bytes, meta, size, error)) return false;
    if (bytes.size() < size || read_be32(bytes.data() + 4) != header_crc(bytes.subspan(8, size - 8))) {
        error = "invalid FCompressedBuffer header CRC or truncated block table"; return false;
    }
    if (!bytes[8]) return true;
    const u64 block_size = u64{1} << bytes[11];
    u64 raw = meta.raw_size, stored = meta.compressed_size - size;
    for (size_t p = kCompressedBufferHeaderSize; p < size; p += 4) {
        const u32 compressed = read_be32(bytes.data() + p);
        const u64 expected = std::min(raw, block_size);
        if (!compressed || compressed > stored || compressed > expected) { error = "invalid compressed block size"; return false; }
        raw -= expected;
        stored -= compressed;
    }
    if (raw || stored) { error = "compressed block totals disagree with header"; return false; }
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
    std::vector<u8> candidate;
    if (!it->second(ref, index, candidate, err_out)) return false;
    for (const auto& [k, v] : ref.params) {
        const std::string lk = to_lower(k);
        if (lk == "raw" || lk == "size") {
            size_t expected_sz;
            if (!decimal(v, expected_sz)) {
                err_out = "invalid " + k + " parameter in DataRef: " + v;
                return false;
            }
            if (candidate.size() != expected_sz) {
                err_out = "size mismatch (expected " + std::to_string(expected_sz) +
                          ", got " + std::to_string(candidate.size()) + ")";
                return false;
            }
        }
    }
    if (!ref.digest_hex.empty()) {
        std::string algo = ref.digest_algo;
        if (algo.empty()) {
            algo = (ref.digest_hex.size() == 40) ? "iohash" : "blake3";
        }
        if (!verify_digest(candidate, algo, ref.digest_hex, err_out)) return false;
    }
    out.swap(candidate);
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

bool inspect_package_trailer(std::span<const u8> bytes, PackageTrailerLayout& out, std::string& error) {
    return read_trailer(bytes.size(), [&](u64 offset, size_t size) { return bytes.subspan(offset, size); }, out, error);
}

bool validate_local_buffer(std::span<const u8> bytes, const ResolvedPayload& meta, std::string& error) {
    if (bytes.size() != meta.compressed_size) { error = "incorrect local payload extent"; return false; }
    if (!validate_header(bytes, meta, error)) return false;
    if (!bytes[8] && blake3_digest_hex(bytes.subspan(kCompressedBufferHeaderSize), 32) != bytes_to_hex(bytes.subspan(32, 32))) {
        error = "source payload hash mismatch"; return false;
    }
    return true;
}

bool validate_local_payload_headers(std::span<const u8> bytes, const PackageTrailerLayout& tr, std::string& error) {
    if (tr.payload_segment_offset > bytes.size() || tr.payloads_data_length < 0 ||
        u64(tr.payloads_data_length) > bytes.size() - tr.payload_segment_offset) {
        error = "invalid payload data segment"; return false;
    }
    for (const auto& p : tr.payloads) {
        if (p.access_mode) continue;
        if (p.flags || p.offset_in_file < 0 || p.raw_size < 0 || p.compressed_size <= 0 ||
            p.offset_in_file > tr.payloads_data_length || p.compressed_size > tr.payloads_data_length - p.offset_in_file) {
            error = "unsupported or invalid local payload record"; return false;
        }
        const auto offset = tr.payload_segment_offset + u64(p.offset_in_file);
        const auto buf = bytes.subspan(offset, p.compressed_size);
        if (!validate_local_buffer(buf, {p.id_hex, offset, u64(p.compressed_size), u64(p.raw_size)}, error)) return false;
    }
    return true;
}

bool replace_trailer_payload(std::span<const u8> original_bytes,
                             std::string_view locator,
                             std::span<const u8> new_raw_bytes,
                             std::vector<u8>& out_bytes,
                             std::string& new_id_hex_out,
                             std::string& err_out,
                             const PackageReadOptions& opts) {
    RealPackageLayout layout;
    if (!inspect_writable_package_layout(original_bytes, layout, err_out, opts)) return false;
    const auto& tr = layout.trailer;
    if (!layout.has_trailer || !layout.has_payload_toc || layout.payload_toc_offset != i64(tr.trailer_offset)) {
        err_out = "inconsistent or unsupported package trailer layout"; return false;
    }
    if (tr.payloads.empty()) {
        err_out = "package trailer has no payloads";
        return false;
    }

    size_t target_idx;
    if (!locate(tr, locator, target_idx, err_out)) return false;

    const auto& target = tr.payloads[target_idx];
    if (target.access_mode != 0u || target.flags) {
        err_out = "replacing non-local or flagged trailer payload is not supported";
        return false;
    }
    const size_t seg_off = static_cast<size_t>(tr.payload_segment_offset);
    const size_t old_off = seg_off + static_cast<size_t>(target.offset_in_file);
    const size_t old_sz = static_cast<size_t>(target.compressed_size);
    constexpr size_t kFooterSize = 20;
    const auto limit = out_bytes.max_size() - kCompressedBufferHeaderSize;
    if (old_off > original_bytes.size() - kFooterSize || old_sz > original_bytes.size() - kFooterSize - old_off ||
        original_bytes.size() - old_sz > limit || new_raw_bytes.size() > limit - (original_bytes.size() - old_sz)) {
        err_out = "target payload range out of bounds";
        return false;
    }
    const auto old = original_bytes.subspan(old_off, old_sz);

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    if (!new_raw_bytes.empty()) blake3_hasher_update(&hasher, new_raw_bytes.data(), new_raw_bytes.size());
    std::array<u8, 32> raw_hash{};
    blake3_hasher_finalize(&hasher, raw_hash.data(), raw_hash.size());
    std::string new_id = bytes_to_hex(std::span<const u8>(raw_hash.data(), 20));
    if (new_id == target.id_hex) {
        if (new_raw_bytes.size() != u64(target.raw_size) || !std::ranges::equal(old.subspan(32, 32), raw_hash)) {
            err_out = "payload hash or size mismatch"; return false;
        }
        std::vector<u8> unchanged(original_bytes.begin(), original_bytes.end());
        out_bytes.swap(unchanged);
        new_id_hex_out.swap(new_id);
        return true;
    }
    if (std::ranges::any_of(tr.payloads, [&](const auto& rec) { return rec.id_hex == new_id; })) {
        err_out = "new payload id already exists in this trailer"; return false;
    }
    const auto prefix = original_bytes.first(tr.trailer_offset);
    if (!std::ranges::search(prefix, old.subspan(32, 20)).empty()) {
        err_out = "payload id is referenced by package data; requires a type-specific writer"; return false;
    }

    std::vector<u8> fcb(kCompressedBufferHeaderSize, 0);
    fcb[0] = 0xB7; fcb[1] = 0x75; fcb[2] = 0x63; fcb[3] = 0x62;
    fcb[8] = 0;  // Method = None
    fcb[15] = 1; // BlockCount = 1 (BE)
    const u64 rsz = new_raw_bytes.size();
    const u64 csz = kCompressedBufferHeaderSize + rsz;
    for (int i = 0; i < 8; ++i) {
        fcb[16 + i] = static_cast<u8>((rsz >> (56 - i * 8)) & 0xFFu);
        fcb[24 + i] = static_cast<u8>((csz >> (56 - i * 8)) & 0xFFu);
    }
    std::memcpy(fcb.data() + 32, raw_hash.data(), 32);
    const auto crc = header_crc(std::span(fcb).subspan(8));
    for (int i = 0; i < 4; ++i) fcb[4 + i] = static_cast<u8>(crc >> (24 - i * 8));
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

    PackageTrailerLayout verified;
    if (!inspect_package_trailer(result, verified, err_out) || verified.payloads.size() != tr.payloads.size() ||
        verified.payloads[target_idx].id_hex != new_id || !update_package_saved_hash(result, layout) ||
        !validate_header(std::span(result).subspan(old_off, csz), {new_id, old_off, csz, rsz}, err_out)) {
        err_out = "replacement failed trailer verification"; return false;
    }
    out_bytes.swap(result);
    new_id_hex_out.swap(new_id);
    return true;
}

static bool build_file_index(const std::string& path, AssetPayloadIndex& output, std::string& err_out,
                             blake3_hasher* directory) {
    AssetPayloadIndex out;
    std::error_code ec;
    const u64 fsize = std::filesystem::file_size(std::filesystem::path(path), ec);
    if (ec) {
        err_out = "cannot stat file: " + path;
        return false;
    }
    out.asset_path = path;
    out.file_size = fsize;
    read_saved_hash_if_present(path, fsize, out.saved_hash_hex);
    std::vector<u8> scratch;
    if (!read_trailer(fsize, [&](u64 offset, size_t size) -> std::span<const u8> {
        if (!size || !read_file_range(path, offset, size, scratch, err_out)) return {};
        return scratch;
    }, out.trailer, err_out, directory)) return false;
    out.id_to_entry.reserve(out.trailer.payloads.size());
    for (size_t i = 0; i < out.trailer.payloads.size(); ++i) {
        out.id_to_entry[to_lower(out.trailer.payloads[i].id_hex)] = i;
    }
    output = std::move(out);
    return true;
}

bool build_payload_index_from_file(const std::string& path, AssetPayloadIndex& output, std::string& err_out) {
    return build_file_index(path, output, err_out, nullptr);
}

bool resolve_payload(const AssetPayloadIndex& index,
                     std::string_view locator,
                     ResolvedPayload& out,
                     std::string& err_out) {
    size_t idx;
    const auto it = locator.size() == 40 ? index.id_to_entry.find(to_lower(locator)) : index.id_to_entry.end();
    if (it != index.id_to_entry.end()) {
        idx = it->second;
        if (idx >= index.trailer.payloads.size() || index.trailer.payloads[idx].id_hex != it->first) {
            err_out = "inconsistent payload id index"; return false;
        }
    } else if (!locate(index.trailer, locator, idx, err_out)) return false;
    const auto& rec = index.trailer.payloads[idx];
    if (rec.access_mode) {
        err_out = rec.access_mode == 1 ? "referenced payload belongs to another package" :
                                         "virtualized or unknown payload requires an external resolver";
        return false;
    }
    const auto& tr = index.trailer;
    if (rec.raw_size < 0 || rec.offset_in_file < 0 || rec.compressed_size <= 0 ||
        rec.offset_in_file > tr.payloads_data_length || rec.compressed_size > tr.payloads_data_length - rec.offset_in_file ||
        tr.payload_segment_offset > index.file_size || u64(tr.payloads_data_length) > index.file_size - tr.payload_segment_offset) {
        err_out = "invalid payload range"; return false;
    }
    out = {rec.id_hex, tr.payload_segment_offset + u64(rec.offset_in_file), u64(rec.compressed_size), u64(rec.raw_size)};
    return true;
}

bool read_payload_header(const std::string& path,
                         ResolvedPayload& resolved,
                         std::string& err_out) {
    if (resolved.access_mode || resolved.compressed_size < kCompressedBufferHeaderSize) {
        err_out = "nonlocal or truncated FCompressedBuffer header";
        return false;
    }
    std::vector<u8> head;
    if (!read_file_range(path, resolved.file_offset, kCompressedBufferHeaderSize, head, err_out)) {
        return false;
    }
    size_t size;
    if (!buffer_header_size(head, resolved, size, err_out) ||
        (size > head.size() && !read_file_range(path, resolved.file_offset, size, head, err_out)) ||
        !validate_header(head, resolved, err_out)) return false;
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
    constexpr u64 limit = 1ull << 30;
    if (resolved.access_mode || resolved.compressed_size > limit || (!raw_compressed && resolved.raw_size > limit)) {
        err_out = "external payload or payload exceeds in-memory limit"; return false;
    }
    std::vector<u8> buf;
    if (!read_file_range(path, resolved.file_offset, static_cast<size_t>(resolved.compressed_size), buf, err_out)) {
        return false;
    }
    if (!validate_header(buf, resolved, err_out)) return false;
    const auto valid_hash = [&](std::span<const u8> raw) {
        if (blake3_digest_hex(raw, 32) == bytes_to_hex(std::span(buf).subspan(32, 32))) return true;
        err_out = "uncompressed payload hash mismatch"; return false;
    };
    if (!buf[8] && !valid_hash(std::span(buf).subspan(kCompressedBufferHeaderSize))) return false;
    if (raw_compressed) {
        out.swap(buf);
        return true;
    }
    const u8 method = buf[8];
    const u8 block_exp = buf[11];
    const u32 block_count = read_be32(buf.data() + 12);
    const u64 total_raw_size = read_be64(buf.data() + 16);
    if (method == 0u) {
        out.assign(buf.begin() + kCompressedBufferHeaderSize, buf.end());
        return true;
    }

    DataRefExtensionRegistry fallback_reg;
    const DataRefExtensionRegistry& reg = registry ? *registry : fallback_reg;
    const std::string_view codec = compression_method_name(method);
    const size_t data_off = kCompressedBufferHeaderSize + static_cast<size_t>(block_count) * 4u;
    const u64 block_size = 1ULL << block_exp;
    std::vector<u8> candidate;
    size_t src = data_off;
    size_t dst = 0;
    for (u32 b = 0; b < block_count; ++b) {
        const u32 comp_sz = read_be32(buf.data() + kCompressedBufferHeaderSize + static_cast<size_t>(b) * 4u);
        const size_t raw_sz = static_cast<size_t>(std::min<u64>(block_size, total_raw_size - dst));
        if (comp_sz != raw_sz && !reg.has_decompressor(codec)) {
            err_out = "no PayloadDecompressor registered for codec '" + std::string(codec) + "'"; return false;
        }
        candidate.resize(dst + raw_sz);
        if (comp_sz == raw_sz) {
            std::memcpy(candidate.data() + dst, buf.data() + src, raw_sz);
        } else if (!reg.decompress(codec,
                                   std::span<const u8>(buf.data() + src, comp_sz),
                                   std::span<u8>(candidate.data() + dst, raw_sz),
                                   err_out)) {
            return false;
        }
        src += comp_sz;
        dst += raw_sz;
    }
    if (src != buf.size() || dst != total_raw_size || !valid_hash(candidate)) return false;
    out.swap(candidate);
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
    blake3_hasher directory;
    if (it != entries_.end() && it->second.index.file_size == fsize && it->second.index.saved_hash_hex == hash) {
        const auto& tr = it->second.index.trailer;
        std::vector<u8> bytes;
        if (!read_file_range(path, fsize - 20, 20, bytes, err_out)) return false;
        blake3_hasher_init(&directory);
        blake3_hasher_update(&directory, bytes.data(), bytes.size());
        if (!read_file_range(path, tr.trailer_offset, size_t(tr.payload_segment_offset - tr.trailer_offset), bytes, err_out)) return false;
        blake3_hasher_update(&directory, bytes.data(), bytes.size());
        std::array<u8, 32> digest;
        blake3_hasher_finalize(&directory, digest.data(), digest.size());
        if (digest == it->second.directory_hash) {
            out = &it->second.index;
            return true;
        }
    }
    Entry built;
    blake3_hasher_init(&directory);
    if (!build_file_index(path, built.index, err_out, &directory)) return false;
    blake3_hasher_finalize(&directory, built.directory_hash.data(), built.directory_hash.size());
    auto [pos, _] = entries_.insert_or_assign(path, std::move(built));
    out = &pos->second.index;
    return true;
}

void PayloadIndexCache::clear() {
    entries_.clear();
}

}  // namespace vsl::ext::ue_asset
