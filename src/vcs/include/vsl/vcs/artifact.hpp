#pragma once

#include "vsl/vcs/version_store.hpp"
#include "vsl/vcs/vfs.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vsl::vcs {

/// 64-byte header for a contiguous packfile.
struct PackHeader {
    char magic[4] = {'V', 'S', 'P', 'K'};
    u32 version = 1;
    u32 entry_count = 0;
    u32 unique_blob_count = 0;
    u64 blob_table_off = 0;
    u64 entry_table_off = 0;
    u64 path_table_off = 0;
    u64 logical_bytes = 0;
    u64 stored_bytes = 0;
    u64 reserved = 0;
};
static_assert(sizeof(PackHeader) == 64, "PackHeader must be 64 bytes");

struct PackInputFile {
    std::string path;  // logical path inside the layer
    std::vector<u8> data;
};

struct ArtifactLayerRef {
    std::string mount_prefix;
    std::string pack_id;
    int priority = 0;
    u64 logical_bytes = 0;
    u64 stored_bytes = 0;
    u32 file_count = 0;
};

/// Aggregation manifest pointing at one or more layers.
struct ArtifactManifest {
    std::string artifact_id;
    std::string kind;
    std::string stream;
    int64_t changelist = 0;
    std::string created_at;
    std::vector<ArtifactLayerRef> layers;
    u64 logical_bytes = 0;
    u64 stored_bytes = 0;

    double dedup_saved_pct() const;
};

struct GcReport {
    u32 live_blobs = 0;
    u32 freed_blobs = 0;
    /// Total bytes reclaimed across dropped pack buffers (`freed_pack_bytes`)
    /// and unreferenced shared-CAS blobs (`freed_cas_bytes`).
    u64 freed_bytes = 0;
    u64 freed_pack_bytes = 0;
    u64 freed_cas_bytes = 0;
};

/// Build a self-contained packfile. Identical content inside the pack is
/// stored once (intra-pack dedup).
bool build_pack(const std::vector<PackInputFile>& files, std::vector<u8>& out,
               u64* logical_bytes = nullptr, u64* stored_bytes = nullptr,
               std::string* err = nullptr);

/// Read-only packfile-backed `IVersionStore`.
///
/// A pack is immutable, so it presents exactly one synthetic revision and
/// reports no history; write and revision queries return false.
class PackStore final : public IVersionStore {
public:
    /// Named `from_bytes` so it never collides with `IVersionStore::open`.
    static std::shared_ptr<PackStore> from_bytes(std::vector<u8> bytes, std::string& err);

    std::string backend_name() const override { return "pack"; }
    bool open(const std::string&, std::string&) override { return valid_; }
    bool is_open() const override { return valid_; }

    bool commit(const CommitRequest&, CommitResult& out) override;
    bool resolve(int64_t rev_id, Revision& out) const override;
    bool resolve_ref(std::string_view, Revision&) const override { return false; }
    std::vector<Revision> list_revisions(std::string_view = {}, size_t = 100) const override;

    bool read_blob(int64_t rev_id, std::string_view path, Model& out,
                   std::string& err) const override;
    std::vector<FileEntry> list_files(int64_t rev_id) const override;
    std::vector<FileEntry> history(std::string_view path, size_t = 100) const override;

    u64 logical_bytes() const { return header_.logical_bytes; }
    u64 stored_bytes() const { return header_.stored_bytes; }
    u32 entry_count() const { return header_.entry_count; }
    u32 unique_blob_count() const { return header_.unique_blob_count; }

private:
    struct BlobDesc {
        u64 hash = 0;
        u64 off = 0;
        u64 size = 0;
    };
    struct EntryDesc {
        std::string path;
        u32 blob_idx = 0;
    };

    bool valid_ = false;
    std::vector<u8> raw_;
    PackHeader header_{};
    std::vector<BlobDesc> blobs_;
    std::vector<EntryDesc> entries_;  // sorted by path
};

/// Shared CAS + artifact catalog with mark-and-sweep GC.
class ArtifactRegistry {
public:
    /// Publish a layer as a pack. Blobs already present in the shared CAS are
    /// counted as deduplicated and not re-stored there.
    bool publish_layer(const std::string& pack_id, const std::string& mount_prefix, int priority,
                       const std::vector<PackInputFile>& files, ArtifactLayerRef& out,
                       std::string& err);

    bool register_artifact(const ArtifactManifest& manifest);
    bool delete_artifact(std::string_view artifact_id);
    const ArtifactManifest* find_artifact(std::string_view artifact_id) const;
    std::vector<ArtifactManifest> query_artifacts(std::string_view stream = {},
                                                  std::string_view kind = {},
                                                  size_t limit = 50) const;

    /// Mount every layer of a registered artifact into `out`.
    bool mount_artifact(std::string_view artifact_id, MountedVfs& out, std::string& err) const;

    /// Mark-and-sweep: reclaim packs no live artifact references.
    GcReport run_gc();

    u64 total_cas_bytes() const;
    std::size_t unique_blob_count() const { return shared_cas_.size(); }

private:
    struct LayerIndex {
        std::string pack_id;
        std::shared_ptr<PackStore> store;
        ArtifactLayerRef ref;
        std::vector<u64> blob_hashes;  // shared-CAS digests this layer uses
    };

    std::vector<std::pair<u64, std::vector<u8>>> shared_cas_;  // digest -> bytes
    std::vector<LayerIndex> layers_;
    std::vector<ArtifactManifest> artifacts_;
};

}  // namespace vsl::vcs
