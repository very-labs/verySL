#include "vsl/vcs/version_store.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl::vcs {

namespace {

constexpr u32 kRecordVersion = 1;

void put_u32(std::string& b, u32 v) { b.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
void put_u64(std::string& b, u64 v) { b.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
void put_i64(std::string& b, i64 v) { b.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
void put_str(std::string& b, std::string_view s) {
    put_u32(b, static_cast<u32>(s.size()));
    b.append(s.data(), s.size());
}
bool get_u32(std::string_view b, size_t& p, u32& v) {
    if (p + sizeof(v) > b.size()) return false;
    std::memcpy(&v, b.data() + p, sizeof(v));
    p += sizeof(v);
    return true;
}
bool get_u64(std::string_view b, size_t& p, u64& v) {
    if (p + sizeof(v) > b.size()) return false;
    std::memcpy(&v, b.data() + p, sizeof(v));
    p += sizeof(v);
    return true;
}
bool get_i64(std::string_view b, size_t& p, i64& v) {
    if (p + sizeof(v) > b.size()) return false;
    std::memcpy(&v, b.data() + p, sizeof(v));
    p += sizeof(v);
    return true;
}
bool get_str(std::string_view b, size_t& p, std::string& out) {
    u32 n = 0;
    if (!get_u32(b, p, n) || n > b.size() - p) return false;
    out.assign(b.data() + p, n);
    p += n;
    return true;
}

std::string hex64(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

bool read_all(const std::string& path, std::string& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    return true;
}

bool is_safe_branch_name(std::string_view name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == '\0') return false;
    }
    return name.find("..") == std::string_view::npos;
}

bool write_atomic(const std::string& path, std::string_view data) {
    static std::atomic<u64> seq{0};
    const std::string tmp = path + ".tmp." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!ofs) return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

std::string encode_record(const Revision& rev, const std::vector<FileEntry>& entries) {
    std::string b;
    b.reserve(128 + entries.size() * 128);
    b.append("VSLR");
    put_u32(b, kRecordVersion);
    put_i64(b, rev.id);
    put_str(b, rev.vcs_ref);
    put_i64(b, rev.parent_id);
    put_str(b, rev.parent_ref);
    put_str(b, rev.branch);
    put_str(b, rev.author);
    put_str(b, rev.message);
    put_i64(b, rev.timestamp);
    put_u32(b, static_cast<u32>(entries.size()));
    for (const auto& e : entries) {
        put_str(b, e.path);
        b.push_back(static_cast<char>(static_cast<u8>(e.action)));
        put_str(b, e.from_path);
        put_str(b, e.blob.hash);
        put_u64(b, e.blob.size);
        put_u64(b, e.model_hash);
        put_u64(b, e.export_hash);
    }
    return b;
}

bool decode_record(std::string_view b, Revision& rev, std::vector<FileEntry>& entries, bool strict = false) {
    if (b.size() < 8 || b.compare(0, 4, "VSLR") != 0) return false;
    size_t p = 4;
    u32 version = 0;
    if (!get_u32(b, p, version) || version != kRecordVersion) return false;
    if (!get_i64(b, p, rev.id) || !get_str(b, p, rev.vcs_ref) ||
        !get_i64(b, p, rev.parent_id) || !get_str(b, p, rev.parent_ref) ||
        !get_str(b, p, rev.branch) || !get_str(b, p, rev.author) ||
        !get_str(b, p, rev.message) || !get_i64(b, p, rev.timestamp)) {
        return false;
    }
    u32 count = 0;
    if (!get_u32(b, p, count)) return false;
    // Each entry needs at least 4+1+4+4+8+8+8 bytes; reject impossible counts
    // before reserving, so a corrupt record cannot trigger a huge allocation.
    constexpr size_t kMinEntryBytes = 4 + 1 + 4 + 4 + 8 + 8 + 8;
    if (p > b.size() || count > (b.size() - p) / kMinEntryBytes) return false;
    entries.clear();
    entries.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        FileEntry e;
        if (!get_str(b, p, e.path)) return false;
        if (p + 1 > b.size()) return false;
        e.action = static_cast<FileAction>(static_cast<u8>(b[p++]));
        if (!get_str(b, p, e.from_path) || !get_str(b, p, e.blob.hash) ||
            !get_u64(b, p, e.blob.size) || !get_u64(b, p, e.model_hash) ||
            !get_u64(b, p, e.export_hash)) {
            return false;
        }
        entries.push_back(std::move(e));
    }
    return !strict || p == b.size();
}

bool valid_digest(std::string_view hash) {
    return hash.size() == 16 && hash.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool valid_branch(std::string_view branch) {
    return is_safe_branch_name(branch) && branch.find(':') == std::string_view::npos;
}

bool valid_entry(const FileEntry& e) {
    if (e.path.empty() || e.path.find('\0') != std::string::npos) return false;
    switch (e.action) {
        case FileAction::Delete:
            return e.from_path.empty() && e.blob.hash.empty() && !e.blob.size && !e.model_hash && !e.export_hash;
        case FileAction::Add:
        case FileAction::Keep:
            return e.from_path.empty() && valid_digest(e.blob.hash);
        case FileAction::Move:
        case FileAction::Copy:
            return !e.from_path.empty() && e.from_path != e.path &&
                   e.from_path.find('\0') == std::string::npos && valid_digest(e.blob.hash);
    }
    return false;
}

LocalReadStatus read_error(std::error_code ec) {
    if (ec == std::errc::no_such_file_or_directory) return LocalReadStatus::Missing;
    if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
        return LocalReadStatus::Permission;
    if (ec == std::errc::not_a_directory || ec == std::errc::invalid_argument ||
        ec == std::errc::illegal_byte_sequence || ec == std::errc::filename_too_long)
        return LocalReadStatus::Invalid;
    return LocalReadStatus::Offline;
}

template<class Buffer>
LocalReadStatus read_file(const std::filesystem::path& path, Buffer& bytes, u64 minimum, u64 maximum) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec) return read_error(ec);
    if (!std::filesystem::exists(status)) return LocalReadStatus::Missing;
    if (!std::filesystem::is_regular_file(status)) return LocalReadStatus::Invalid;
    errno = 0;
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) return read_error({errno, std::generic_category()});
    const std::streamoff size = stream.tellg();
    if (size < 0) return LocalReadStatus::Offline;
    const auto length = static_cast<u64>(size);
    if (length < minimum || length > maximum || length > bytes.max_size() ||
        length > static_cast<u64>(std::numeric_limits<std::streamsize>::max())) return LocalReadStatus::Invalid;
    bytes.resize(static_cast<size_t>(length));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(length)))
        return stream.bad() ? LocalReadStatus::Offline : LocalReadStatus::Invalid;
    if (stream.peek() != std::char_traits<char>::eof()) return LocalReadStatus::Invalid;
    return stream.bad() ? LocalReadStatus::Offline : LocalReadStatus::Ok;
}

std::filesystem::path native_path(std::string_view value) {
    return std::u8string(value.begin(), value.end());
}

}  // namespace

// ---------------------------------------------------------------------------
// LocalVersionStore
// ---------------------------------------------------------------------------

LocalReadStatus LocalVersionStore::snapshot(const std::string& root, std::string_view branch, int64_t id,
                                             Revision& rev, std::vector<FileEntry>& files) try {
    using Status = LocalReadStatus;
    if (root.empty() || root.find('\0') != std::string::npos || id < 0) return Status::Invalid;
    const auto dir = native_path(root);
    const bool head = id == 0;
    if (head) {
        if (branch.empty()) branch = "main";
        if (!valid_branch(branch)) return Status::Invalid;
        std::string ref;
        auto status = read_file(dir / "refs" / native_path(branch), ref, 1, 19);
        if (status != Status::Ok) return status;
        const auto end = ref.data() + ref.size();
        const auto parsed = std::from_chars(ref.data(), end, id);
        if (parsed.ec != std::errc{} || parsed.ptr != end || id <= 0 || ref.front() == '0') return Status::Invalid;
    }
    std::string record;
    auto status = read_file(dir / "rev" / (std::to_string(id) + ".rev"), record, 8, UINT64_MAX);
    if (head && status == Status::Missing) return Status::Offline;
    if (status != Status::Ok) return status;
    Revision candidate;
    std::vector<FileEntry> entries;
    if (!decode_record(record, candidate, entries, true) || candidate.id != id ||
        candidate.parent_id < 0 || candidate.parent_id >= id || !valid_branch(candidate.branch) ||
        (head && candidate.branch != branch)) return Status::Invalid;
    {
        std::unordered_set<std::string_view> seen;
        seen.reserve(entries.size());
        for (const auto& entry : entries) {
            if (!valid_entry(entry) || !seen.insert(entry.path).second) return Status::Invalid;
        }
    }
    std::erase_if(entries, [](const FileEntry& e) { return e.action == FileAction::Delete; });
    rev = std::move(candidate);
    files = std::move(entries);
    return Status::Ok;
} catch (const std::filesystem::filesystem_error& e) {
    return read_error(e.code());
}

LocalReadStatus LocalVersionStore::read_exact(const std::string& root, const BlobRef& blob,
                                               std::vector<u8>& out) try {
    using Status = LocalReadStatus;
    if (root.empty() || root.find('\0') != std::string::npos || !valid_digest(blob.hash)) return Status::Invalid;
    std::vector<u8> data;
    auto status = read_file(native_path(root) / "cas" / (blob.hash + ".vslb"), data, blob.size, blob.size);
    if (status == Status::Missing) return Status::Offline;
    if (status != Status::Ok) return status;
    if (hex64(xxh3_64(data.data(), data.size())) != blob.hash) return Status::Invalid;
    out = std::move(data);
    return Status::Ok;
} catch (const std::filesystem::filesystem_error& e) {
    return read_error(e.code());
}

std::string LocalVersionStore::rev_path(int64_t rev_id) const {
    std::filesystem::path p(root_);
    p /= "rev";
    p /= (std::to_string(rev_id) + ".rev");
    return p.string();
}

std::string LocalVersionStore::blob_path(std::string_view hash) const {
    std::filesystem::path p(root_);
    p /= "cas";
    p /= (std::string(hash) + ".vslb");
    return p.string();
}

std::string LocalVersionStore::ref_path(std::string_view branch) const {
    std::filesystem::path p(root_);
    p /= "refs";
    p /= std::string(branch.empty() ? "main" : branch);
    return p.string();
}

bool LocalVersionStore::open(const std::string& root, std::string& err) {
    root_ = root;
    std::error_code ec;
    for (const char* sub : {"rev", "cas", "refs"}) {
        std::filesystem::create_directories(std::filesystem::path(root_) / sub, ec);
        if (ec) {
            err = "cannot create " + std::string(sub) + ": " + ec.message();
            open_ = false;
            return false;
        }
    }
    open_ = true;
    return true;
}

int64_t LocalVersionStore::next_revision_id() const {
    int64_t max_id = 0;
    std::error_code ec;
    std::filesystem::path dir(root_);
    dir /= "rev";
    if (!std::filesystem::exists(dir, ec) || ec) return 1;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!e.is_regular_file(ec) || ec) continue;
        if (e.path().extension() != ".rev") continue;
        try {
            const int64_t id = std::stoll(e.path().stem().string());
            max_id = std::max(max_id, id);
        } catch (...) {
            // Ignore non-numeric filenames.
        }
    }
    return max_id + 1;
}

bool LocalVersionStore::load_revision_from_file(const std::string& path, Revision& rev,
                                                std::vector<FileEntry>& entries) const {
    std::string data;
    if (!read_all(path, data)) return false;
    return decode_record(data, rev, entries);
}

bool LocalVersionStore::load_revision(int64_t rev_id, Revision& rev,
                                      std::vector<FileEntry>& entries) const {
    return load_revision_from_file(rev_path(rev_id), rev, entries);
}

bool LocalVersionStore::store_blob(const std::vector<u8>& bytes, BlobRef& out,
                                   std::string& err) {
    const std::string hash = hex64(xxh3_64(bytes.data(), bytes.size()));
    out.hash = hash;
    out.size = bytes.size();
    const std::string path = blob_path(hash);
    std::error_code ec;
    if (std::filesystem::exists(path, ec) && !ec) return true;  // dedup
    if (!write_atomic(path, std::string_view(reinterpret_cast<const char*>(bytes.data()),
                                             bytes.size()))) {
        err = "cannot write blob " + hash;
        return false;
    }
    return true;
}

bool LocalVersionStore::commit(const CommitRequest& req, CommitResult& out) {
    out = CommitResult{};
    if (!open_) {
        out.error = "store not open";
        return false;
    }
    if (!is_safe_branch_name(req.branch)) {
        out.error = "invalid branch name: " + req.branch;
        return false;
    }

    // Parent = current head of the target branch.
    Revision parent;
    std::vector<FileEntry> parent_entries;
    int64_t parent_id = 0;
    {
        std::string head;
        if (read_all(ref_path(req.branch), head)) {
            try {
                parent_id = std::stoll(head);
            } catch (...) {
                parent_id = 0;
            }
        }
        if (parent_id > 0) (void)load_revision(parent_id, parent, parent_entries);
    }

    std::unordered_map<std::string, const FileEntry*> parent_by_path;
    for (const auto& e : parent_entries) parent_by_path[e.path] = &e;

    Revision rev;
    rev.id = next_revision_id();
    rev.vcs_ref = req.vcs_ref;
    rev.parent_id = parent_id;
    rev.parent_ref = parent.vcs_ref;
    rev.branch = req.branch;
    rev.author = req.author;
    rev.message = req.message;
    rev.timestamp = req.timestamp;

    std::vector<FileEntry> entries;
    entries.reserve(req.files.size() + req.deletes.size());

    for (const auto& [path, model] : req.files) {
        FileEntry e;
        e.path = path;
        e.model_hash = vsl::hash_model(model);
        // V0: export_hash stays 0; it needs a Profile/Workspace context (see docs/18).
        e.export_hash = 0;
        const std::vector<u8> bytes = wire::encode(model, wire::EncodeOptions{});
        if (!store_blob(bytes, e.blob, out.error)) return false;
        const auto it = parent_by_path.find(path);
        if (it == parent_by_path.end()) {
            e.action = FileAction::Add;
        } else if (it->second->blob.hash == e.blob.hash) {
            e.action = FileAction::Keep;
        } else {
            e.action = FileAction::Keep;  // modified in place
        }
        entries.push_back(std::move(e));
    }

    for (const auto& path : req.deletes) {
        FileEntry e;
        e.path = path;
        e.action = FileAction::Delete;
        entries.push_back(std::move(e));
    }

    if (!write_atomic(rev_path(rev.id), encode_record(rev, entries))) {
        out.error = "cannot write revision " + std::to_string(rev.id);
        return false;
    }
    if (!write_atomic(ref_path(req.branch), std::to_string(rev.id))) {
        out.error = "cannot update branch head";
        return false;
    }

    out.ok = true;
    out.revision = rev;
    out.entries = std::move(entries);
    return true;
}

bool LocalVersionStore::resolve(int64_t rev_id, Revision& out) const {
    std::vector<FileEntry> entries;
    return load_revision(rev_id, out, entries);
}

bool LocalVersionStore::resolve_ref(std::string_view vcs_ref, Revision& out) const {
    std::error_code ec;
    std::filesystem::path dir(root_);
    dir /= "rev";
    if (!std::filesystem::exists(dir, ec) || ec) return false;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!e.is_regular_file(ec) || ec) continue;
        if (e.path().extension() != ".rev") continue;
        Revision r;
        std::vector<FileEntry> entries;
        if (!load_revision_from_file(e.path().string(), r, entries)) continue;
        if (r.vcs_ref == vcs_ref) {
            out = r;
            return true;
        }
    }
    return false;
}

std::vector<Revision> LocalVersionStore::list_revisions(std::string_view branch,
                                                        size_t limit) const {
    std::vector<Revision> all;
    std::error_code ec;
    std::filesystem::path dir(root_);
    dir /= "rev";
    if (!std::filesystem::exists(dir, ec) || ec) return all;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!e.is_regular_file(ec) || ec) continue;
        if (e.path().extension() != ".rev") continue;
        Revision r;
        std::vector<FileEntry> entries;
        if (!load_revision_from_file(e.path().string(), r, entries)) continue;
        if (!branch.empty() && r.branch != branch) continue;
        all.push_back(std::move(r));
    }
    std::sort(all.begin(), all.end(),
              [](const Revision& a, const Revision& b) { return a.id > b.id; });
    if (limit != 0 && all.size() > limit) all.resize(limit);
    return all;
}

bool LocalVersionStore::read_blob(int64_t rev_id, std::string_view path, Model& out,
                                  std::string& err) const {
    Revision rev;
    std::vector<FileEntry> entries;
    if (!load_revision(rev_id, rev, entries)) {
        err = "unknown revision " + std::to_string(rev_id);
        return false;
    }
    for (const auto& e : entries) {
        if (e.path != path) continue;
        if (e.action == FileAction::Delete) {
            err = "path deleted in revision " + std::to_string(rev_id);
            return false;
        }
        std::string data;
        if (!read_all(blob_path(e.blob.hash), data)) {
            err = "missing blob " + e.blob.hash;
            return false;
        }
        try {
            out = wire::decode(std::span<const u8>(
                reinterpret_cast<const u8*>(data.data()), data.size()));
        } catch (const std::exception& ex) {
            err = std::string("decode failed: ") + ex.what();
            return false;
        }
        return true;
    }
    err = "path not in revision " + std::to_string(rev_id);
    return false;
}

std::vector<FileEntry> LocalVersionStore::list_files(int64_t rev_id) const {
    Revision rev;
    std::vector<FileEntry> entries;
    if (!load_revision(rev_id, rev, entries)) return {};
    return entries;
}

std::vector<FileEntry> LocalVersionStore::history(std::string_view path,
                                                  size_t limit) const {
    std::vector<FileEntry> out;
    for (const auto& rev : list_revisions({}, 0)) {
        Revision r;
        std::vector<FileEntry> entries;
        if (!load_revision(rev.id, r, entries)) continue;
        for (const auto& e : entries) {
            if (e.path == path) {
                out.push_back(e);
                break;
            }
        }
        if (out.size() >= limit) break;
    }
    return out;
}

size_t LocalVersionStore::blob_count() const {
    size_t n = 0;
    std::error_code ec;
    std::filesystem::path dir(root_);
    dir /= "cas";
    if (!std::filesystem::exists(dir, ec) || ec) return 0;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (e.is_regular_file(ec) && !ec && e.path().extension() == ".vslb") ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

VersionStoreRegistry::VersionStoreRegistry() {
    register_provider("local", [](const VersionStoreConfig& cfg, std::string& err) {
        auto store = std::make_unique<LocalVersionStore>();
        if (!store->open(cfg.root, err)) return std::unique_ptr<IVersionStore>{};
        return std::unique_ptr<IVersionStore>(std::move(store));
    });
}

VersionStoreRegistry& VersionStoreRegistry::get() {
    static VersionStoreRegistry instance;
    return instance;
}

void VersionStoreRegistry::register_provider(std::string name, Factory factory) {
    factories_[std::move(name)] = std::move(factory);
}

bool VersionStoreRegistry::unregister_provider(std::string_view name) {
    return factories_.erase(std::string(name)) > 0;
}

bool VersionStoreRegistry::has_provider(std::string_view name) const {
    return factories_.find(std::string(name)) != factories_.end();
}

std::vector<std::string> VersionStoreRegistry::providers() const {
    std::vector<std::string> out;
    out.reserve(factories_.size());
    for (const auto& [name, _] : factories_) out.push_back(name);
    std::sort(out.begin(), out.end());
    return out;
}

std::unique_ptr<IVersionStore> VersionStoreRegistry::create(const VersionStoreConfig& cfg,
                                                            std::string& err) const {
    auto it = factories_.find(cfg.provider);
    if (it == factories_.end()) {
        err = "unknown version store provider `" + cfg.provider + "`";
        return nullptr;
    }
    return it->second(cfg, err);
}

}  // namespace vsl::vcs
