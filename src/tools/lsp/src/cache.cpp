#include "vsl/lsp/cache.hpp"

#include "vsl/model/xxh3.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <sstream>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace vsl::lsp {

namespace {

constexpr const char* kCacheVersion = "v3";
constexpr const char* kManifestName = "manifest.vslm";

void put_u32(std::string& b, u32 v) {
    b.append(reinterpret_cast<const char*>(&v), sizeof(v));
}
void put_u64(std::string& b, u64 v) {
    b.append(reinterpret_cast<const char*>(&v), sizeof(v));
}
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
bool get_str(std::string_view b, size_t& p, std::string& out) {
    u32 n = 0;
    if (!get_u32(b, p, n) || p + n > b.size()) return false;
    out.assign(b.data() + p, n);
    p += n;
    return true;
}

/// Reject element counts that cannot possibly fit in the remaining bytes.
/// Cache files are on-disk data that other processes may write, so a count field
/// must be cross-checked against the buffer BEFORE it is used to reserve() capacity;
/// otherwise a 12-byte file with count=0xFFFFFFFF triggers a multi-GB allocation attempt.
/// `min_elem_bytes` is the smallest encoding a single element can occupy.
bool count_fits(std::string_view b, size_t p, u64 count, u64 min_elem_bytes) {
    if (p > b.size()) return false;
    return count <= static_cast<u64>(b.size() - p) / min_elem_bytes;
}

// Minimum encoded size of one element, derived from the readers below.
// Bundle entry: str(4+0) + u64 + u64
constexpr u64 kMinBundleEntryBytes = 4 + 8 + 8;
constexpr u64 kMinSnapshotDocBytes = 4 + 4 + 4 + 8 + 8 + 4;
// Snapshot symbol: 4x str + u8 kind + u64 + u64 + u8 bool + str
constexpr u64 kMinSnapshotSymbolBytes = 4 * 4 + 1 + 8 + 8 + 1 + 4;

}  // namespace

void ProjectCache::set_dir(std::string dir) {
    dir_ = std::move(dir);
    manifest_.clear();
    hits_ = misses_ = stores_ = 0;
    preamble_hits_ = preamble_misses_ = preamble_stores_ = 0;
    snapshot_hits_ = snapshot_misses_ = snapshot_stores_ = 0;
    bundle_hits_ = bundle_stores_ = 0;
    preamble_manifest_.clear();
    last_error_.clear();
    if (dir_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir_) / "preamble", ec);
    if (!ec) std::filesystem::create_directories(std::filesystem::path(dir_) / "project", ec);
    if (ec) {
        last_error_ = ec.message();
        return;
    }
    (void)load_manifest();
    (void)load_preamble_manifest();
}

std::string ProjectCache::shard_path(std::string_view content_hash_hex) const {
    std::filesystem::path p(dir_);
    p /= (std::string(kCacheVersion) + "-" + std::string(content_hash_hex) + ".vslb");
    return p.string();
}

std::string ProjectCache::bundle_path(std::string_view project_key) const {
    std::filesystem::path p(dir_);
    p /= "project";
    p /= (std::string(kCacheVersion) + "-" + std::string(project_key) + ".vslc");
    return p.string();
}

std::string ProjectCache::project_snapshot_path(std::string_view project_key) const {
    std::filesystem::path p(dir_);
    p /= "project";
    p /= (std::string(kCacheVersion) + "-" + std::string(project_key) + ".vslp");
    return p.string();
}

std::string ProjectCache::preamble_path(std::string_view content_hash_hex) const {
    std::filesystem::path p(dir_);
    p /= "preamble";
    p /= (std::string(kCacheVersion) + "-" + std::string(content_hash_hex) + ".vslb");
    return p.string();
}

bool ProjectCache::load_manifest() {
    manifest_.clear();
    if (dir_.empty()) return false;
    std::ifstream ifs(std::filesystem::path(dir_) / kManifestName);
    if (!ifs) return false;
    std::string line;
    if (!std::getline(ifs, line) || line != "VSLM 3") return false;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string hash, name;
        if (!(ss >> hash >> name)) continue;
        manifest_[hash] = name;
    }
    return true;
}

bool ProjectCache::save_manifest() {
    if (dir_.empty()) return false;
    std::ostringstream out;
    out << "VSLM 3\n";
    for (const auto& [hash, name] : manifest_) out << hash << ' ' << name << '\n';
    return write_atomic((std::filesystem::path(dir_) / kManifestName).string(), out.str());
}

bool ProjectCache::load_preamble_manifest() {
    preamble_manifest_.clear();
    if (dir_.empty()) return false;
    std::ifstream ifs(std::filesystem::path(dir_) / "preamble.manifest.vslm");
    if (!ifs) return false;
    std::string line;
    if (!std::getline(ifs, line) || line != "VSLM 3") return false;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string hash, name;
        if (!(ss >> hash >> name)) continue;
        preamble_manifest_[hash] = name;
    }
    return true;
}

bool ProjectCache::save_preamble_manifest() {
    if (dir_.empty()) return false;
    std::ostringstream out;
    out << "VSLM 3\n";
    for (const auto& [hash, name] : preamble_manifest_) out << hash << ' ' << name << '\n';
    return write_atomic((std::filesystem::path(dir_) / "preamble.manifest.vslm").string(), out.str());
}

bool ProjectCache::write_atomic(const std::string& path, std::string_view data) {
    static std::atomic<u64> seq{0};
#ifdef _WIN32
    const auto pid = static_cast<unsigned long>(_getpid());
#else
    const auto pid = static_cast<unsigned long>(::getpid());
#endif
    const std::string tmp =
        path + ".tmp." + std::to_string(pid) + "." +
        std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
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

bool ProjectCache::load(std::string_view content_hash_hex, Model& out_model,
                        std::string* source_out) {
    if (dir_.empty()) return false;
    const std::string key(content_hash_hex);
    std::string filename;
    auto it = manifest_.find(key);
    if (it != manifest_.end()) {
        filename = it->second;
    } else {
        std::filesystem::path p = shard_path(key);
        if (!std::filesystem::exists(p)) {
            ++misses_;
            return false;
        }
        filename = p.filename().string();
    }
    const std::string path = (std::filesystem::path(dir_) / filename).string();
    wire::MmapFile mf = wire::MmapFile::open(path);
    if (!mf.valid() || !wire::is_vslb(mf.bytes())) {
        ++misses_;
        last_error_ = "invalid cached shard: " + path;
        return false;
    }
    try {
        out_model = wire::decode(mf.bytes());
    } catch (const std::exception& ex) {
        ++misses_;
        last_error_ = std::string("corrupt cached shard: ") + ex.what();
        return false;
    }
    if (source_out && !out_model.source.empty()) *source_out = out_model.source;
    ++hits_;
    return true;
}

bool ProjectCache::store(std::string_view content_hash_hex, const Model& model,
                         std::string_view /*source*/) {
    if (dir_.empty()) return false;
    const std::string key(content_hash_hex);
    const std::string name = std::string(kCacheVersion) + "-" + key + ".vslb";
    wire::EncodeOptions opts;
    opts.include_hashes = true;
    opts.include_spans = true;
    opts.include_source = true;
    opts.include_index = false;
    const std::vector<u8> bytes = wire::encode(model, opts);
    if (!write_atomic((std::filesystem::path(dir_) / name).string(),
                      std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))) {
        last_error_ = "failed to write shard";
        return false;
    }
    manifest_[key] = name;
    if (!save_manifest()) {
        last_error_ = "failed to write manifest";
        return false;
    }
    ++stores_;
    return true;
}

bool ProjectCache::load_preamble(std::string_view content_hash_hex, Model& out_model) {
    if (dir_.empty()) return false;
    const std::string key(content_hash_hex);
    std::string filename;
    auto it = preamble_manifest_.find(key);
    if (it != preamble_manifest_.end()) {
        filename = it->second;
    } else {
        std::filesystem::path p = preamble_path(key);
        if (!std::filesystem::exists(p)) {
            ++preamble_misses_;
            return false;
        }
        filename = p.filename().string();
    }
    const std::string path =
        (std::filesystem::path(dir_) / "preamble" / filename).string();
    wire::MmapFile mf = wire::MmapFile::open(path);
    if (!mf.valid() || !wire::is_vslb(mf.bytes())) {
        ++preamble_misses_;
        last_error_ = "invalid cached preamble: " + path;
        return false;
    }
    try {
        out_model = wire::decode(mf.bytes());
    } catch (const std::exception& ex) {
        ++preamble_misses_;
        last_error_ = std::string("corrupt cached preamble: ") + ex.what();
        return false;
    }
    ++preamble_hits_;
    return true;
}

bool ProjectCache::store_preamble(std::string_view content_hash_hex, const Model& model) {
    if (dir_.empty()) return false;
    const std::string key(content_hash_hex);
    const std::string name = std::string(kCacheVersion) + "-" + key + ".vslb";
    wire::EncodeOptions opts;
    opts.include_hashes = true;
    opts.include_spans = true;
    opts.include_source = true;
    opts.include_index = false;
    const std::vector<u8> bytes = wire::encode(model, opts);
    if (!write_atomic((std::filesystem::path(dir_) / "preamble" / name).string(),
                      std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))) {
        last_error_ = "failed to write preamble";
        return false;
    }
    preamble_manifest_[key] = name;
    if (!save_preamble_manifest()) {
        last_error_ = "failed to write preamble manifest";
        return false;
    }
    ++preamble_stores_;
    return true;
}

bool ProjectCache::load_project_snapshot(std::string_view project_key,
                                         sema::WorkspaceSnapshot& out) {
    if (dir_.empty()) return false;
    const std::string path = project_snapshot_path(project_key);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        ++snapshot_misses_;
        return false;
    }
    wire::MmapFile mf = wire::MmapFile::open(path);
    if (!mf.valid()) {
        ++snapshot_misses_;
        return false;
    }
    std::string_view data(reinterpret_cast<const char*>(mf.bytes().data()), mf.bytes().size());
    if (data.size() < 8 || data.compare(0, 4, "VSLP") != 0) {
        ++snapshot_misses_;
        return false;
    }
    size_t p = 4;
    u32 version = 0;
    if (!get_u32(data, p, version) || version != 2) {
        ++snapshot_misses_;
        return false;
    }
    u32 doc_count = 0;
    if (!get_u32(data, p, doc_count)) {
        ++snapshot_misses_;
        return false;
    }
    out.docs.clear();
    out.symbols.clear();
    if (!count_fits(data, p, doc_count, kMinSnapshotDocBytes)) {
        ++snapshot_misses_;
        return false;
    }
    out.docs.reserve(doc_count);
    for (u32 i = 0; i < doc_count; ++i) {
        sema::WorkspaceSnapshot::Doc d;
        u32 n = 0;
        if (!get_str(data, p, d.doc_id) || !get_str(data, p, d.package) ||
            !get_u32(data, p, n)) {
            ++snapshot_misses_;
            return false;
        }
        // Each `using` entry is at least a 4-byte length prefix.
        if (!count_fits(data, p, n, 4)) {
            ++snapshot_misses_;
            return false;
        }
        d.using_pkgs.reserve(n);
        for (u32 j = 0; j < n; ++j) {
            std::string u;
            if (!get_str(data, p, u)) {
                ++snapshot_misses_;
                return false;
            }
            d.using_pkgs.push_back(std::move(u));
        }
        if (!get_u64(data, p, d.model_hash) || !get_u64(data, p, d.export_hash)) {
            ++snapshot_misses_;
            return false;
        }
        u32 size = 0;
        if (!get_u32(data, p, size) || size > data.size() - p) {
            ++snapshot_misses_;
            return false;
        }
        if (size) {
            try {
                const std::span<const u8> bytes(reinterpret_cast<const u8*>(data.data() + p), size);
                d.metadata = std::make_shared<const Model>(wire::decode(bytes));
                p += size;
            } catch (const std::exception&) {
                ++snapshot_misses_;
                return false;
            }
        }
        out.docs.push_back(std::move(d));
    }
    u32 sym_count = 0;
    if (!get_u32(data, p, sym_count)) {
        ++snapshot_misses_;
        return false;
    }
    if (!count_fits(data, p, sym_count, kMinSnapshotSymbolBytes)) {
        ++snapshot_misses_;
        return false;
    }
    out.symbols.reserve(sym_count);
    for (u32 i = 0; i < sym_count; ++i) {
        sema::WorkspaceSnapshot::Symbol s;
        u8 kind = 0;
        if (!get_str(data, p, s.doc_id) || !get_str(data, p, s.package) ||
            !get_str(data, p, s.canonical_path) || !get_str(data, p, s.type_name) ||
            p + 1 > data.size()) {
            ++snapshot_misses_;
            return false;
        }
        kind = static_cast<u8>(data[p++]);
        s.value.kind = static_cast<sema::EvalKind>(kind);
        u64 iv = 0;
        if (!get_u64(data, p, iv)) {
            ++snapshot_misses_;
            return false;
        }
        std::memcpy(&s.value.int_val, &iv, sizeof(iv));
        u64 fbits = 0;
        if (!get_u64(data, p, fbits)) {
            ++snapshot_misses_;
            return false;
        }
        s.value.float_val = std::bit_cast<double>(fbits);
        if (p + 1 > data.size()) {
            ++snapshot_misses_;
            return false;
        }
        s.value.bool_val = data[p++] != 0;
        if (!get_str(data, p, s.value.str_val)) {
            ++snapshot_misses_;
            return false;
        }
        out.symbols.push_back(std::move(s));
    }
    ++snapshot_hits_;
    return true;
}

bool ProjectCache::store_project_snapshot(std::string_view project_key,
                                          const sema::WorkspaceSnapshot& snapshot) {
    if (dir_.empty()) return false;
    std::string b;
    b.reserve(64 + snapshot.docs.size() * 64 + snapshot.symbols.size() * 96);
    b.append("VSLP");
    put_u32(b, 2);
    put_u32(b, static_cast<u32>(snapshot.docs.size()));
    for (const auto& d : snapshot.docs) {
        put_str(b, d.doc_id);
        put_str(b, d.package);
        put_u32(b, static_cast<u32>(d.using_pkgs.size()));
        for (const auto& u : d.using_pkgs) put_str(b, u);
        put_u64(b, d.model_hash);
        put_u64(b, d.export_hash);
        if (!d.metadata) put_u32(b, 0);
        else {
            const auto bytes = wire::encode(*d.metadata);
            if (bytes.size() > std::numeric_limits<u32>::max()) return false;
            put_str(b, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        }
    }
    put_u32(b, static_cast<u32>(snapshot.symbols.size()));
    for (const auto& s : snapshot.symbols) {
        put_str(b, s.doc_id);
        put_str(b, s.package);
        put_str(b, s.canonical_path);
        put_str(b, s.type_name);
        b.push_back(static_cast<char>(static_cast<u8>(s.value.kind)));
        u64 iv = 0;
        std::memcpy(&iv, &s.value.int_val, sizeof(iv));
        put_u64(b, iv);
        put_u64(b, std::bit_cast<u64>(s.value.float_val));
        b.push_back(s.value.bool_val ? '\1' : '\0');
        put_str(b, s.value.str_val);
    }
    if (!write_atomic(project_snapshot_path(project_key), b)) {
        last_error_ = "failed to write project snapshot";
        return false;
    }
    ++snapshot_stores_;
    return true;
}

bool ProjectCache::Bundle::open(const std::string& path, u64* shard_hit_counter) {
    shard_hits_ = shard_hit_counter;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) return false;
    try {
        file_ = wire::MmapFile::open(path);
    } catch (...) {
        return false;
    }
    if (!file_.valid()) return false;
    const auto bytes = file_.bytes();
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "VSLC", 4) != 0) return false;
    std::string_view data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    size_t p = 4;
    u32 version = 0, count = 0;
    if (!get_u32(data, p, version) || version != 1 || !get_u32(data, p, count)) return false;
    if (!count_fits(data, p, count, kMinBundleEntryBytes)) return false;
    entries_.clear();
    entries_.reserve(static_cast<size_t>(count) * 2 + 1);
    for (u32 i = 0; i < count; ++i) {
        std::string hash;
        u64 off = 0, len = 0;
        if (!get_str(data, p, hash) || !get_u64(data, p, off) || !get_u64(data, p, len)) {
            entries_.clear();
            return false;
        }
        entries_[std::move(hash)] = {off, len};
    }
    raw_ = bytes;
    return true;
}

bool ProjectCache::Bundle::load(std::string_view content_hash_hex, Model& out_model) {
    auto it = entries_.find(std::string(content_hash_hex));
    if (it == entries_.end()) return false;
    const u64 off = it->second.first;
    const u64 len = it->second.second;
    if (off > raw_.size() || len > raw_.size() - off) return false;
    auto bytes = raw_.subspan(static_cast<size_t>(off), static_cast<size_t>(len));
    if (!wire::is_vslb(bytes)) return false;
    try {
        out_model = wire::decode(bytes);
    } catch (...) {
        return false;
    }
    if (shard_hits_) ++*shard_hits_;
    return true;
}

bool ProjectCache::open_bundle(std::string_view project_key, Bundle& out) {
    if (dir_.empty()) return false;
    // Opening a bundle is not a hit; `Bundle::load` counts each decoded shard so
    // `bundle_hits()` stays comparable with `load_bundle_entry`.
    return out.open(bundle_path(project_key), &bundle_hits_);
}

bool ProjectCache::load_bundle(std::string_view project_key,
                               std::unordered_map<std::string, Model>& out_models) {
    if (dir_.empty()) return false;
    const std::string path = bundle_path(project_key);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) return false;
    wire::MmapFile mf = wire::MmapFile::open(path);
    if (!mf.valid()) return false;
    const auto raw = mf.bytes();
    std::string_view data(reinterpret_cast<const char*>(raw.data()), raw.size());
    if (data.size() < 12 || data.compare(0, 4, "VSLC") != 0) return false;
    size_t p = 4;
    u32 version = 0, count = 0;
    if (!get_u32(data, p, version) || version != 1 || !get_u32(data, p, count)) return false;
    if (!count_fits(data, p, count, kMinBundleEntryBytes)) return false;
    struct Entry { std::string hash; u64 off = 0; u64 len = 0; };
    std::vector<Entry> entries;
    entries.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        Entry e;
        if (!get_str(data, p, e.hash) || !get_u64(data, p, e.off) || !get_u64(data, p, e.len)) {
            return false;
        }
        entries.push_back(std::move(e));
    }
    for (const auto& e : entries) {
        if (e.off > raw.size() || e.len > raw.size() - e.off) return false;
        auto bytes = raw.subspan(static_cast<size_t>(e.off), static_cast<size_t>(e.len));
        if (!wire::is_vslb(bytes)) return false;
        try {
            out_models[e.hash] = wire::decode(bytes);
        } catch (...) {
            return false;
        }
    }
    ++bundle_hits_;
    return true;
}

bool ProjectCache::load_bundle_entry(std::string_view project_key,
                                     std::string_view content_hash_hex,
                                     Model& out_model) {
    if (dir_.empty()) return false;
    const std::string path = bundle_path(project_key);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) return false;
    wire::MmapFile mf = wire::MmapFile::open(path);
    if (!mf.valid()) return false;
    const auto raw = mf.bytes();
    std::string_view data(reinterpret_cast<const char*>(raw.data()), raw.size());
    if (data.size() < 12 || data.compare(0, 4, "VSLC") != 0) return false;
    size_t p = 4;
    u32 version = 0, count = 0;
    if (!get_u32(data, p, version) || version != 1 || !get_u32(data, p, count)) return false;
    for (u32 i = 0; i < count; ++i) {
        std::string hash;
        u64 off = 0, len = 0;
        if (!get_str(data, p, hash) || !get_u64(data, p, off) || !get_u64(data, p, len)) {
            return false;
        }
        if (hash == content_hash_hex) {
            if (off > raw.size() || len > raw.size() - off) return false;
            auto bytes = raw.subspan(static_cast<size_t>(off), static_cast<size_t>(len));
            if (!wire::is_vslb(bytes)) return false;
            try {
                out_model = wire::decode(bytes);
            } catch (...) {
                return false;
            }
            ++bundle_hits_;
            return true;
        }
    }
    return false;
}

bool ProjectCache::store_bundle(std::string_view project_key,
                                const std::vector<std::string>& content_hash_hexes) {
    if (dir_.empty()) return false;
    struct Entry { std::string hash; std::string bytes; };
    std::vector<Entry> entries;
    entries.reserve(content_hash_hexes.size());
    for (const auto& hash : content_hash_hexes) {
        std::ifstream ifs(shard_path(hash), std::ios::binary);
        if (!ifs) continue;
        std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (bytes.empty()) continue;
        entries.push_back({hash, std::move(bytes)});
    }
    if (entries.empty()) return false;

    std::string header;
    header.append("VSLC");
    put_u32(header, 1);
    put_u32(header, static_cast<u32>(entries.size()));
    u64 off = 0;
    // Header size depends on the encoded hash lengths and fixed offsets.
    u64 header_size = 12;
    for (const auto& e : entries) header_size += 4 + e.hash.size() + 8 + 8;
    off = header_size;
    for (const auto& e : entries) {
        put_str(header, e.hash);
        put_u64(header, off);
        put_u64(header, static_cast<u64>(e.bytes.size()));
        off += e.bytes.size();
    }
    std::string out = std::move(header);
    for (const auto& e : entries) out += e.bytes;
    if (!write_atomic(bundle_path(project_key), out)) {
        last_error_ = "failed to write project bundle";
        return false;
    }
    ++bundle_stores_;
    return true;
}

u64 ProjectCache::prune(u64 max_bytes, bool include_project) {
    if (dir_.empty()) return 0;
    enum class Bucket : u8 { Shard, Preamble, Project };
    struct Entry {
        std::filesystem::path path;
        Bucket bucket = Bucket::Shard;
        u64 size = 0;
        std::filesystem::file_time_type mtime;
    };
    std::vector<Entry> entries;
    u64 total = 0;
    std::error_code ec;

    auto collect_dir = [&](const std::filesystem::path& subdir, Bucket bucket) {
        if (!std::filesystem::exists(subdir, ec) || ec) return;
        for (const auto& e : std::filesystem::directory_iterator(subdir, ec)) {
            if (ec) break;
            if (!e.is_regular_file(ec) || ec) continue;
            const auto& p = e.path();
            const std::string ext = p.extension().string();
            const std::string fname = p.filename().string();
            if (!fname.starts_with(std::string(kCacheVersion) + "-")) continue;
            if (bucket == Bucket::Shard || bucket == Bucket::Preamble) {
                if (ext != ".vslb") continue;
            } else {
                if (ext != ".vslp" && ext != ".vslc") continue;
            }
            Entry ent;
            ent.path = p;
            ent.bucket = bucket;
            ent.size = static_cast<u64>(std::filesystem::file_size(p, ec));
            if (ec) continue;
            ent.mtime = std::filesystem::last_write_time(p, ec);
            if (ec) continue;
            total += ent.size;
            entries.push_back(std::move(ent));
        }
    };

    collect_dir(std::filesystem::path(dir_), Bucket::Shard);
    if (include_project) {
        collect_dir(std::filesystem::path(dir_) / "project", Bucket::Project);
        collect_dir(std::filesystem::path(dir_) / "preamble", Bucket::Preamble);
    }

    if (total <= max_bytes) return 0;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.mtime < b.mtime;
    });
    u64 removed = 0;
    bool shard_manifest_dirty = false;
    bool preamble_manifest_dirty = false;
    for (const auto& ent : entries) {
        if (total <= max_bytes) break;
        std::filesystem::remove(ent.path, ec);
        if (ec) continue;
        total -= ent.size;
        ++removed;
        const std::string fname = ent.path.filename().string();
        if (ent.bucket == Bucket::Shard) {
            for (auto it = manifest_.begin(); it != manifest_.end();) {
                if (it->second == fname) { it = manifest_.erase(it); shard_manifest_dirty = true; }
                else ++it;
            }
        } else if (ent.bucket == Bucket::Preamble) {
            for (auto it = preamble_manifest_.begin(); it != preamble_manifest_.end();) {
                if (it->second == fname) { it = preamble_manifest_.erase(it); preamble_manifest_dirty = true; }
                else ++it;
            }
        }
    }
    if (shard_manifest_dirty) (void)save_manifest();
    if (preamble_manifest_dirty) (void)save_preamble_manifest();
    return removed;
}

}  // namespace vsl::lsp
