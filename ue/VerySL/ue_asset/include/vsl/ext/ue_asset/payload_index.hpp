#pragma once

#include "vsl/ext/ue_asset/package.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {

struct ParsedDataRef {
    std::string locator;
    std::string sub_entry;
    std::string scheme;
    std::string digest_algo;
    std::string digest_hex;
    std::vector<std::pair<std::string, std::string>> params;
};

struct ResolvedPayload {
    std::string id_hex;
    u64 file_offset = 0;
    u64 compressed_size = 0;
    u64 raw_size = 0;
    u8 access_mode = 0;
    u8 compression = 0;
    bool header_parsed = false;
};

struct AssetPayloadIndex {
    std::string asset_path;
    std::string saved_hash_hex;
    u64 file_size = 0;
    PackageTrailerLayout trailer;
    std::unordered_map<std::string, size_t> id_to_entry;
};

using DataRefResolverFn = std::function<bool(const ParsedDataRef&,
                                             const AssetPayloadIndex*,
                                             std::vector<u8>& out,
                                             std::string& err_out)>;
using DigestVerifierFn = std::function<bool(std::span<const u8> bytes,
                                            std::string_view expected_hex,
                                            std::string& err_out)>;
using PayloadDecompressFn = std::function<bool(std::span<const u8> comp,
                                               std::span<u8> raw_out,
                                               std::string& err_out)>;

/// Atomic extension registry: VSL supplies structure, C++ supplies pluggable primitives.
class DataRefExtensionRegistry {
public:
    DataRefExtensionRegistry();

    void register_resolver(std::string scheme, DataRefResolverFn fn);
    void register_digest_verifier(std::string algo, DigestVerifierFn fn);
    void register_decompressor(std::string codec, PayloadDecompressFn fn);

    bool resolve(const ParsedDataRef& ref,
                 const AssetPayloadIndex* index,
                 std::vector<u8>& out,
                 std::string& err_out) const;
    bool verify_digest(std::span<const u8> bytes,
                       std::string_view algo,
                       std::string_view expected_hex,
                       std::string& err_out) const;
    bool decompress(std::string_view codec,
                    std::span<const u8> comp,
                    std::span<u8> raw_out,
                    std::string& err_out) const;
    bool has_decompressor(std::string_view codec) const;

    /// Optionally load UE's Oodle dynamic library at runtime (zero link-time SDK dependency).
    bool load_oodle_library(const std::string& path, std::string& err_out);

private:
    std::unordered_map<std::string, DataRefResolverFn> resolvers_;
    std::unordered_map<std::string, DigestVerifierFn> verifiers_;
    std::unordered_map<std::string, PayloadDecompressFn> decompressors_;
    void* oodle_handle_ = nullptr;
};

/// Parse `@`-style data reference text (without leading `@`): `<locator>[(k=v,...)] [#<algo>:<hex>]`.
bool parse_data_ref(std::string_view text, ParsedDataRef& out, std::string& err_out);
std::string format_data_ref(const ResolvedPayload& payload, bool with_params = false);
bool is_external_data_ref(const ParsedDataRef& ref);

/// Replace a local payload, refusing changes to IDs referenced by package data.
/// Identical content retains the source compression and byte representation.
bool replace_trailer_payload(std::span<const u8> original_bytes,
                             std::string_view locator,
                             std::span<const u8> new_raw_bytes,
                             std::vector<u8>& out_bytes,
                             std::string& new_id_hex_out,
                             std::string& err_out,
                             const PackageReadOptions& opts = {});

std::string_view access_mode_name(u8 mode);
std::string_view compression_method_name(u8 method);

/// Build an O(1) payload lookup index by reading only the summary hash and file-tail trailer.
bool build_payload_index_from_file(const std::string& path,
                                   AssetPayloadIndex& out,
                                   std::string& err_out);

bool validate_local_buffer(std::span<const u8> bytes, const ResolvedPayload& meta, std::string& error);
bool validate_local_payload_headers(std::span<const u8> bytes, const PackageTrailerLayout& trailer,
                                    std::string& error);

bool resolve_payload(const AssetPayloadIndex& index,
                     std::string_view locator,
                     ResolvedPayload& out,
                     std::string& err_out);

bool read_payload_header(const std::string& path,
                         ResolvedPayload& resolved,
                         std::string& err_out);

bool read_payload_bytes(const std::string& path,
                        const ResolvedPayload& resolved,
                        bool raw_compressed,
                        std::vector<u8>& out,
                        std::string& err_out,
                        const DataRefExtensionRegistry* registry = nullptr);

class PayloadIndexCache {
public:
    bool get_or_build(const std::string& path,
                      const AssetPayloadIndex*& out,
                      std::string& err_out);
    void clear();
    size_t size() const { return entries_.size(); }

private:
    struct Entry {
        AssetPayloadIndex index;
        std::array<u8, 32> directory_hash{};
    };
    std::unordered_map<std::string, Entry> entries_;
};

}  // namespace vsl::ext::ue_asset
