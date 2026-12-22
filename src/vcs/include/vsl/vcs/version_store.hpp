#pragma once

#include "vsl/model/arena.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::vcs {

/// Local monotonic revision id is the primary key; `vcs_ref` carries the
/// external identity (Perforce CL, git SHA, SVN rev, or custom revision hash).
struct Revision {
    int64_t id = 0;
    std::string vcs_ref;
    int64_t parent_id = 0;   // 0 = no parent
    std::string parent_ref;  // external parent ref, may be empty
    std::string branch = "main";
    std::string author;
    std::string message;
    int64_t timestamp = 0;
};

enum class FileAction : u8 {
    Keep = 0,
    Add = 1,
    Delete = 2,
    Move = 3,
    Copy = 4,
};

struct BlobRef {
    std::string hash;  // content hash of the VSLB bytes (hex)
    u64 size = 0;
};

struct FileEntry {
    std::string path;
    FileAction action = FileAction::Keep;
    std::string from_path;  // Move / Copy source
    BlobRef blob;
    u64 model_hash = 0;
    u64 export_hash = 0;
};

struct CommitRequest {
    std::string vcs_ref;
    std::string branch = "main";
    std::string author;
    std::string message;
    int64_t timestamp = 0;
    /// Logical path -> L0 Model. Encoded to VSLB and stored content-addressed.
    std::vector<std::pair<std::string, Model>> files;
    /// Paths removed relative to the parent revision.
    std::vector<std::string> deletes;
};

struct CommitResult {
    bool ok = false;
    Revision revision;
    std::vector<FileEntry> entries;
    std::string error;
};

/// Pluggable version store.
///
/// V0 scope: revision identity, content-addressed blob CAS, per-path history,
/// read-at-revision. Out of scope: dependency-as-of, ABI gate, rename lineage
/// resolution, external layer stacks (see docs/version-store.md).
class IVersionStore {
public:
    virtual ~IVersionStore() = default;

    virtual std::string backend_name() const = 0;
    virtual bool open(const std::string& root, std::string& err) = 0;
    virtual bool is_open() const = 0;

    virtual bool commit(const CommitRequest& req, CommitResult& out) = 0;

    virtual bool resolve(int64_t rev_id, Revision& out) const = 0;
    virtual bool resolve_ref(std::string_view vcs_ref, Revision& out) const = 0;
    /// Newest-first. Empty `branch` lists all branches; `limit == 0` means unlimited.
    virtual std::vector<Revision> list_revisions(std::string_view branch = {},
                                                 size_t limit = 100) const = 0;
    /// Decode the L0 Model stored at `path` in revision `rev_id`.
    virtual bool read_blob(int64_t rev_id, std::string_view path, Model& out,
                           std::string& err) const = 0;
    virtual std::vector<FileEntry> list_files(int64_t rev_id) const = 0;
    /// Newest-first history of a single logical path.
    virtual std::vector<FileEntry> history(std::string_view path, size_t limit = 100) const = 0;
};

enum class LocalReadStatus { Ok, Missing, Invalid, Permission, Offline };

/// Directory-backed provider: revisions as records under `rev/`, content-addressed
/// VSLB blobs under `cas/`, branch heads under `refs/`.
class LocalVersionStore final : public IVersionStore {
public:
    static LocalReadStatus snapshot(const std::string& root, std::string_view branch, int64_t id,
                                    Revision& rev, std::vector<FileEntry>& files);
    static LocalReadStatus read_exact(const std::string& root, const BlobRef& blob, std::vector<u8>& out);

    std::string backend_name() const override { return "local"; }
    bool open(const std::string& root, std::string& err) override;
    bool is_open() const override { return open_; }

    bool commit(const CommitRequest& req, CommitResult& out) override;

    bool resolve(int64_t rev_id, Revision& out) const override;
    bool resolve_ref(std::string_view vcs_ref, Revision& out) const override;
    std::vector<Revision> list_revisions(std::string_view branch = {},
                                         size_t limit = 100) const override;

    bool read_blob(int64_t rev_id, std::string_view path, Model& out,
                   std::string& err) const override;
    std::vector<FileEntry> list_files(int64_t rev_id) const override;
    std::vector<FileEntry> history(std::string_view path, size_t limit = 100) const override;

    /// Number of distinct blobs currently stored (dedup check).
    size_t blob_count() const;

private:
    std::string rev_path(int64_t rev_id) const;
    std::string blob_path(std::string_view hash) const;
    std::string ref_path(std::string_view branch) const;
    int64_t next_revision_id() const;
    bool load_revision(int64_t rev_id, Revision& rev, std::vector<FileEntry>& entries) const;
    bool load_revision_from_file(const std::string& path, Revision& rev,
                                 std::vector<FileEntry>& entries) const;
    bool store_blob(const std::vector<u8>& bytes, BlobRef& out, std::string& err);

    std::string root_;
    bool open_ = false;
};

struct VersionStoreConfig {
    std::string provider = "local";
    std::string root;
};

/// Provider registry so external backends (git / p4 / svn / custom) can be added
/// without touching the core, mirroring the Host SDK extension model.
class VersionStoreRegistry {
public:
    using Factory =
        std::function<std::unique_ptr<IVersionStore>(const VersionStoreConfig&, std::string&)>;

    static VersionStoreRegistry& get();

    VersionStoreRegistry();

    void register_provider(std::string name, Factory factory);
    bool unregister_provider(std::string_view name);
    bool has_provider(std::string_view name) const;
    std::vector<std::string> providers() const;

    std::unique_ptr<IVersionStore> create(const VersionStoreConfig& cfg, std::string& err) const;

private:
    std::unordered_map<std::string, Factory> factories_;
};

}  // namespace vsl::vcs
