#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/wire/vslb.hpp"

#include <string>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::lsp {

/// Per-file VSLB shard cache with a small text manifest.
///
/// Cache key is the file content hash (plus an internal format version), so a
/// cache hit can decode the L0 Model and skip the text parser entirely.
/// Phase 1 deliberately caches per-file shards, not a merged project Model.
class ProjectCache {
public:
    /// One mmap + one offset-table parse, reusable for many shard reads.
    class Bundle {
    public:
        bool load(std::string_view content_hash_hex, Model& out_model);
        bool valid() const { return raw_.size() > 0; }

    private:
        friend class ProjectCache;
        bool open(const std::string& path, u64* shard_hit_counter);
        wire::MmapFile file_;
        std::span<const u8> raw_;
        std::unordered_map<std::string, std::pair<u64, u64>> entries_;
        u64* shard_hits_ = nullptr;  // owner's `bundle_hits_`; counts decoded shards
    };

    void set_dir(std::string dir);
    const std::string& dir() const { return dir_; }
    bool enabled() const { return !dir_.empty(); }

    /// Decode a cached shard. `source_out` receives SRCE when present.
    bool load(std::string_view content_hash_hex, Model& out_model,
              std::string* source_out = nullptr);

    /// Encode and atomically store a shard; updates the manifest.
    bool store(std::string_view content_hash_hex, const Model& model,
               std::string_view source);

    /// Phase 2a: cache the parsed Profile Model (semantic preamble input).
    bool load_preamble(std::string_view content_hash_hex, Model& out_model);
    bool store_preamble(std::string_view content_hash_hex, const Model& model);

    /// Phase 2b/project: export-index snapshot keyed by the project manifest hash.
    bool load_project_snapshot(std::string_view project_key, sema::WorkspaceSnapshot& out);
    bool store_project_snapshot(std::string_view project_key,
                                const sema::WorkspaceSnapshot& snapshot);

    /// Phase 3: pack per-file shards into one project bundle; load via mmap zero-copy offset slice.
    bool load_bundle(std::string_view project_key,
                     std::unordered_map<std::string, Model>& out_models);
    /// Zero-copy mmap offset read of a single shard inside a project bundle without decoding others.
    bool load_bundle_entry(std::string_view project_key,
                           std::string_view content_hash_hex,
                           Model& out_model);
    bool open_bundle(std::string_view project_key, Bundle& out);
    bool store_bundle(std::string_view project_key,
                      const std::vector<std::string>& content_hash_hexes);

    /// Phase 4: evict oldest cache files (per-file shards, and when include_project=true also
    /// project snapshots/bundles and preamble shards) until total size fits max_bytes.
    /// Returns the number of removed cache files.
    u64 prune(u64 max_bytes, bool include_project = true);

    u64 hits() const { return hits_; }
    u64 misses() const { return misses_; }
    u64 stores() const { return stores_; }
    u64 preamble_hits() const { return preamble_hits_; }
    u64 preamble_misses() const { return preamble_misses_; }
    u64 preamble_stores() const { return preamble_stores_; }
    u64 snapshot_hits() const { return snapshot_hits_; }
    u64 snapshot_misses() const { return snapshot_misses_; }
    u64 snapshot_stores() const { return snapshot_stores_; }
    u64 bundle_hits() const { return bundle_hits_; }
    u64 bundle_stores() const { return bundle_stores_; }
    const std::string& last_error() const { return last_error_; }

private:
    std::string shard_path(std::string_view content_hash_hex) const;
    std::string preamble_path(std::string_view content_hash_hex) const;
    std::string project_snapshot_path(std::string_view project_key) const;
    std::string bundle_path(std::string_view project_key) const;
    bool load_manifest();
    bool save_manifest();
    bool load_preamble_manifest();
    bool save_preamble_manifest();
    static bool write_atomic(const std::string& path, std::string_view data);

    std::string dir_;
    std::unordered_map<std::string, std::string> manifest_;  // content hash -> filename
    std::unordered_map<std::string, std::string> preamble_manifest_;
    u64 hits_ = 0;
    u64 misses_ = 0;
    u64 stores_ = 0;
    u64 preamble_hits_ = 0;
    u64 preamble_misses_ = 0;
    u64 preamble_stores_ = 0;
    u64 snapshot_hits_ = 0;
    u64 snapshot_misses_ = 0;
    u64 snapshot_stores_ = 0;
    u64 bundle_hits_ = 0;
    u64 bundle_stores_ = 0;
    std::string last_error_;
};

}  // namespace vsl::lsp
