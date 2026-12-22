#include "vsl/vcs/artifact.hpp"

#include "vsl/model/xxh3.hpp"
#include "vsl/wire/pack_view.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_set>

namespace vsl::vcs {

namespace {

void put_u32(std::vector<u8>& b, u32 v) {
    const size_t o = b.size();
    b.resize(o + sizeof(v));
    std::memcpy(b.data() + o, &v, sizeof(v));
}
void put_u64(std::vector<u8>& b, u64 v) {
    const size_t o = b.size();
    b.resize(o + sizeof(v));
    std::memcpy(b.data() + o, &v, sizeof(v));
}
u32 rd_u32(const std::vector<u8>& b, size_t o) {
    u32 v = 0;
    std::memcpy(&v, b.data() + o, sizeof(v));
    return v;
}
u64 rd_u64(const std::vector<u8>& b, size_t o) {
    u64 v = 0;
    std::memcpy(&v, b.data() + o, sizeof(v));
    return v;
}

u64 digest_of(const u8* data, size_t size) { return xxh3_64(data, size, 0x5041434Bull); }

}  // namespace

double ArtifactManifest::dedup_saved_pct() const {
    if (logical_bytes == 0 || stored_bytes >= logical_bytes) return 0.0;
    return 100.0 * static_cast<double>(logical_bytes - stored_bytes) /
           static_cast<double>(logical_bytes);
}

// ---------------------------------------------------------------------------
// Pack building
// ---------------------------------------------------------------------------

bool build_pack(const std::vector<PackInputFile>& files, std::vector<u8>& out,
                u64* logical_bytes, u64* stored_bytes, std::string* err) {
    // Intra-pack dedup: identical content maps to one blob.
    std::vector<u64> blob_hashes;
    std::vector<std::span<const u8>> blob_payloads;
    std::unordered_map<u64, u32> hash_to_idx;

    struct EntryTmp {
        std::string_view path;
        u32 blob_idx;
    };
    std::vector<EntryTmp> entries;
    if (files.size() > UINT32_MAX) {
        if (err) *err = "too many pack entries";
        return false;
    }
    // Assign blob indices by first use in path order, independent of input order.
    std::vector<const PackInputFile*> sorted;
    sorted.reserve(files.size());
    for (const auto& file : files) sorted.push_back(&file);
    std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->path < b->path; });
    entries.reserve(files.size());

    u64 logical = 0;
    for (const auto* file : sorted) {
        const auto& f = *file;
        if (f.path.empty() || f.path.find('\0') != std::string::npos ||
            (!entries.empty() && entries.back().path == f.path)) {
            if (err) *err = "invalid or duplicate pack path: " + f.path;
            return false;
        }
        logical += f.data.size();
        const u64 h = digest_of(f.data.data(), f.data.size());
        auto it = hash_to_idx.find(h);
        u32 idx;
        if (it == hash_to_idx.end()) {
            idx = static_cast<u32>(blob_payloads.size());
            hash_to_idx.emplace(h, idx);
            blob_hashes.push_back(h);
            blob_payloads.push_back(f.data);
        } else {
            idx = it->second;
            if (!std::ranges::equal(blob_payloads[idx], f.data)) {
                if (err) *err = "pack blob digest collision";
                return false;
            }
        }
        entries.push_back({f.path, idx});
    }

    std::string path_table;
    std::vector<u32> path_offs;
    path_offs.reserve(entries.size());
    for (const auto& e : entries) {
        if (e.path.size() > UINT32_MAX - path_table.size()) {
            if (err) *err = "pack path table exceeds 32-bit offsets";
            return false;
        }
        path_offs.push_back(static_cast<u32>(path_table.size()));
        path_table += e.path;
    }

    u64 stored = 0;
    for (const auto& p : blob_payloads) stored += p.size();

    PackHeader hdr;
    hdr.entry_count = static_cast<u32>(entries.size());
    hdr.unique_blob_count = static_cast<u32>(blob_payloads.size());
    hdr.logical_bytes = logical;
    hdr.stored_bytes = stored;
    hdr.blob_table_off = sizeof(PackHeader);
    hdr.entry_table_off = hdr.blob_table_off + static_cast<u64>(blob_payloads.size()) * 24;
    hdr.path_table_off = hdr.entry_table_off + static_cast<u64>(entries.size()) * 12;
    const u64 payload_off = hdr.path_table_off + path_table.size();

    std::vector<u8> packed(sizeof(PackHeader));
    std::memcpy(packed.data(), &hdr, sizeof(PackHeader));

    // Blob offsets are absolute. The zero padding is excluded from stored_bytes.
    u64 running = payload_off;
    for (size_t i = 0; i < blob_payloads.size(); ++i) {
        running = wire::PackView::align_blob(running);
        put_u64(packed, blob_hashes[i]);
        put_u64(packed, running);
        put_u64(packed, blob_payloads[i].size());
        running += blob_payloads[i].size();
    }

    // Entry table: {u32 path_off, u32 path_len, u32 blob_idx}.
    for (size_t i = 0; i < entries.size(); ++i) {
        put_u32(packed, path_offs[i]);
        put_u32(packed, static_cast<u32>(entries[i].path.size()));
        put_u32(packed, entries[i].blob_idx);
    }

    if (running > packed.max_size()) {
        if (err) *err = "pack exceeds addressable size";
        return false;
    }
    packed.reserve(static_cast<size_t>(running));
    packed.insert(packed.end(), path_table.begin(), path_table.end());
    for (const auto p : blob_payloads) {
        packed.resize(static_cast<size_t>(wire::PackView::align_blob(packed.size())), 0);
        packed.insert(packed.end(), p.begin(), p.end());
    }
    out = std::move(packed);

    if (logical_bytes) *logical_bytes = logical;
    if (stored_bytes) *stored_bytes = stored;
    return true;
}

// ---------------------------------------------------------------------------
// PackStore
// ---------------------------------------------------------------------------

std::shared_ptr<PackStore> PackStore::from_bytes(std::vector<u8> bytes, std::string& err) {
    auto store = std::make_shared<PackStore>();
    if (bytes.size() < sizeof(PackHeader)) {
        err = "pack too small for a header";
        return nullptr;
    }
    std::memcpy(&store->header_, bytes.data(), sizeof(PackHeader));
    if (std::memcmp(store->header_.magic, "VSPK", 4) != 0) {
        err = "bad pack magic";
        return nullptr;
    }
    if (store->header_.version != 1) {
        err = "unsupported pack version";
        return nullptr;
    }

    const u64 blob_bytes = static_cast<u64>(store->header_.unique_blob_count) * 24;
    const u64 entry_bytes = static_cast<u64>(store->header_.entry_count) * 12;
    const u64 blob_off = store->header_.blob_table_off;
    const u64 entry_off = store->header_.entry_table_off;
    const u64 path_off = store->header_.path_table_off;
    if (blob_off < sizeof(PackHeader) || blob_off > bytes.size() || blob_bytes > bytes.size() - blob_off ||
        entry_off > bytes.size() || entry_bytes > bytes.size() - entry_off ||
        path_off > bytes.size() ||
        blob_off + blob_bytes > entry_off || entry_off + entry_bytes > path_off) {
        err = "pack section offsets are out of range";
        return nullptr;
    }

    store->blobs_.reserve(store->header_.unique_blob_count);
    for (u32 i = 0; i < store->header_.unique_blob_count; ++i) {
        const size_t o = static_cast<size_t>(store->header_.blob_table_off) + i * 24;
        BlobDesc b;
        b.hash = rd_u64(bytes, o);
        b.off = rd_u64(bytes, o + 8);
        b.size = rd_u64(bytes, o + 16);
        if (b.off > bytes.size() || b.size > bytes.size() - b.off) {
            err = "pack blob offset out of range";
            return nullptr;
        }
        store->blobs_.push_back(b);
    }

    store->entries_.reserve(store->header_.entry_count);
    for (u32 i = 0; i < store->header_.entry_count; ++i) {
        const size_t o = static_cast<size_t>(store->header_.entry_table_off) + i * 12;
        const u32 poff = rd_u32(bytes, o);
        const u32 plen = rd_u32(bytes, o + 4);
        const u32 bidx = rd_u32(bytes, o + 8);
        const u64 abs = store->header_.path_table_off + poff;
        if (abs + plen > bytes.size()) {
            err = "pack path offset out of range";
            return nullptr;
        }
        if (bidx >= store->blobs_.size()) {
            err = "pack entry references an unknown blob";
            return nullptr;
        }
        EntryDesc e;
        e.path.assign(reinterpret_cast<const char*>(bytes.data() + abs), plen);
        e.blob_idx = bidx;
        store->entries_.push_back(std::move(e));
    }
    std::sort(store->entries_.begin(), store->entries_.end(),
              [](const EntryDesc& a, const EntryDesc& b) { return a.path < b.path; });

    store->raw_ = std::move(bytes);
    store->valid_ = true;
    return store;
}

bool PackStore::commit(const CommitRequest&, CommitResult& out) {
    out.error = "pack store is read-only";
    return false;
}

bool PackStore::resolve(int64_t rev_id, Revision& out) const {
    if (!valid_ || rev_id != 1) return false;
    out = Revision{};
    out.id = 1;
    out.vcs_ref = "pack";
    out.branch = "main";
    out.message = "immutable pack";
    return true;
}

std::vector<Revision> PackStore::list_revisions(std::string_view, size_t) const {
    std::vector<Revision> out;
    Revision r;
    if (resolve(1, r)) out.push_back(r);
    return out;
}

bool PackStore::read_blob(int64_t rev_id, std::string_view path, Model& out,
                          std::string& err) const {
    if (!valid_ || rev_id != 1) {
        err = "pack has only revision 1";
        return false;
    }
    auto it = std::lower_bound(entries_.begin(), entries_.end(), path,
                               [](const EntryDesc& e, std::string_view p) { return e.path < p; });
    if (it == entries_.end() || it->path != path) {
        err = "path not in pack: " + std::string(path);
        return false;
    }
    const BlobDesc& b = blobs_[it->blob_idx];
    try {
        out = wire::decode(std::span<const u8>(raw_.data() + b.off, static_cast<size_t>(b.size)));
    } catch (const std::exception& ex) {
        err = std::string("pack decode failed: ") + ex.what();
        return false;
    }
    return true;
}

std::vector<FileEntry> PackStore::list_files(int64_t rev_id) const {
    std::vector<FileEntry> out;
    if (!valid_ || rev_id != 1) return out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) {
        FileEntry fe;
        fe.path = e.path;
        fe.action = FileAction::Add;
        const BlobDesc& b = blobs_[e.blob_idx];
        fe.blob.size = b.size;
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(b.hash));
        fe.blob.hash = buf;
        out.push_back(std::move(fe));
    }
    return out;
}

std::vector<FileEntry> PackStore::history(std::string_view path, size_t) const {
    std::vector<FileEntry> out;
    for (const auto& e : list_files(1)) {
        if (e.path == path) {
            out.push_back(e);
            break;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// ArtifactRegistry
// ---------------------------------------------------------------------------

bool ArtifactRegistry::publish_layer(const std::string& pack_id,
                                     const std::string& mount_prefix, int priority,
                                     const std::vector<PackInputFile>& files,
                                     ArtifactLayerRef& out, std::string& err) {
    if (pack_id.empty()) {
        err = "pack_id must not be empty";
        return false;
    }
    for (const auto& l : layers_) {
        if (l.pack_id == pack_id) {
            err = "pack_id already published: " + pack_id;
            return false;
        }
    }

    std::vector<u8> bytes;
    u64 logical = 0, stored = 0;
    if (!build_pack(files, bytes, &logical, &stored, &err)) return false;

    auto store = PackStore::from_bytes(std::move(bytes), err);
    if (!store) return false;

    LayerIndex layer;
    layer.pack_id = pack_id;
    layer.store = store;
    layer.ref.mount_prefix = mount_prefix;
    layer.ref.pack_id = pack_id;
    layer.ref.priority = priority;
    layer.ref.logical_bytes = logical;
    layer.ref.stored_bytes = stored;
    layer.ref.file_count = static_cast<u32>(files.size());

    // Shared-CAS accounting: a blob already present is not stored again.
    std::unordered_set<u64> seen;
    for (const auto& f : files) {
        const u64 h = digest_of(f.data.data(), f.data.size());
        layer.blob_hashes.push_back(h);
        if (seen.insert(h).second) {
            bool present = false;
            for (const auto& [d, _] : shared_cas_) {
                if (d == h) {
                    present = true;
                    break;
                }
            }
            if (!present) shared_cas_.emplace_back(h, f.data);
        }
    }

    out = layer.ref;
    layers_.push_back(std::move(layer));
    return true;
}

bool ArtifactRegistry::register_artifact(const ArtifactManifest& manifest) {
    if (manifest.artifact_id.empty()) return false;
    for (const auto& a : artifacts_) {
        if (a.artifact_id == manifest.artifact_id) return false;
    }
    artifacts_.push_back(manifest);
    return true;
}

bool ArtifactRegistry::delete_artifact(std::string_view artifact_id) {
    auto it = std::find_if(artifacts_.begin(), artifacts_.end(),
                           [&](const ArtifactManifest& a) { return a.artifact_id == artifact_id; });
    if (it == artifacts_.end()) return false;
    artifacts_.erase(it);
    return true;
}

const ArtifactManifest* ArtifactRegistry::find_artifact(std::string_view artifact_id) const {
    for (const auto& a : artifacts_) {
        if (a.artifact_id == artifact_id) return &a;
    }
    return nullptr;
}

std::vector<ArtifactManifest> ArtifactRegistry::query_artifacts(std::string_view stream,
                                                                std::string_view kind,
                                                                size_t limit) const {
    std::vector<ArtifactManifest> out;
    for (const auto& a : artifacts_) {
        if (!stream.empty() && a.stream != stream) continue;
        if (!kind.empty() && a.kind != kind) continue;
        out.push_back(a);
        if (out.size() >= limit) break;
    }
    return out;
}

bool ArtifactRegistry::mount_artifact(std::string_view artifact_id, MountedVfs& out,
                                      std::string& err) const {
    const ArtifactManifest* a = find_artifact(artifact_id);
    if (!a) {
        err = "unknown artifact: " + std::string(artifact_id);
        return false;
    }
    if (a->layers.empty()) {
        err = "artifact references no published layer";
        return false;
    }
    std::vector<VfsMount> staged;
    staged.reserve(a->layers.size());
    for (const auto& lref : a->layers) {
        size_t found_idx = layers_.size();
        for (size_t i = 0; i < layers_.size(); ++i) {
            if (layers_[i].pack_id == lref.pack_id) {
                found_idx = i;
                break;
            }
        }
        if (found_idx == layers_.size()) {
            err = "artifact references missing layer: " + lref.pack_id;
            return false;
        }
        const auto& found = layers_[found_idx];
        VfsMount m;
        m.prefix = lref.mount_prefix.empty() ? ("/" + found.pack_id) : lref.mount_prefix;
        m.priority = lref.priority;
        m.writable = false;
        m.store = found.store;
        m.revision = 1;  // a pack presents exactly one revision
        staged.push_back(std::move(m));
    }
    for (auto& m : staged) out.mount(std::move(m));
    return true;
}

GcReport ArtifactRegistry::run_gc() {
    GcReport report;

    // Mark: packs referenced by any live artifact.
    std::unordered_set<std::string> live_packs;
    for (const auto& a : artifacts_) {
        for (const auto& l : a.layers) live_packs.insert(l.pack_id);
    }

    // Sweep: drop layers no live artifact references.
    std::vector<LayerIndex> kept;
    std::unordered_set<u64> live_hashes;
    for (auto& layer : layers_) {
        if (live_packs.find(layer.pack_id) != live_packs.end()) {
            for (u64 h : layer.blob_hashes) live_hashes.insert(h);
            kept.push_back(std::move(layer));
        } else {
            report.freed_pack_bytes += layer.ref.stored_bytes;
        }
    }
    layers_ = std::move(kept);

    // Sweep the shared CAS down to blobs still referenced by a live layer.
    std::vector<std::pair<u64, std::vector<u8>>> kept_cas;
    for (auto& entry : shared_cas_) {
        if (live_hashes.find(entry.first) != live_hashes.end()) {
            kept_cas.push_back(std::move(entry));
        } else {
            report.freed_cas_bytes += entry.second.size();
            ++report.freed_blobs;
        }
    }
    shared_cas_ = std::move(kept_cas);
    report.freed_bytes = report.freed_pack_bytes + report.freed_cas_bytes;
    report.live_blobs = static_cast<u32>(shared_cas_.size());
    return report;
}

u64 ArtifactRegistry::total_cas_bytes() const {
    u64 n = 0;
    for (const auto& [_, b] : shared_cas_) n += b.size();
    return n;
}

}  // namespace vsl::vcs
