#include "vsl/vcs/vfs.hpp"

#include <algorithm>

namespace vsl::vcs {

void MountedVfs::mount(VfsMount m) {
    for (auto& existing : mounts_) {
        if (existing.prefix == m.prefix) {
            existing = std::move(m);
            return;
        }
    }
    mounts_.push_back(std::move(m));
}

bool MountedVfs::unmount(std::string_view prefix) {
    auto it = std::find_if(mounts_.begin(), mounts_.end(),
                           [&](const VfsMount& m) { return m.prefix == prefix; });
    if (it == mounts_.end()) return false;
    mounts_.erase(it);
    return true;
}

std::vector<const VfsMount*> MountedVfs::mounts() const {
    std::vector<const VfsMount*> out;
    out.reserve(mounts_.size());
    for (const auto& m : mounts_) out.push_back(&m);
    std::stable_sort(out.begin(), out.end(),
                     [](const VfsMount* a, const VfsMount* b) { return a->priority > b->priority; });
    return out;
}

const VfsMount* MountedVfs::find_mount(std::string_view prefix) const {
    for (const auto& m : mounts_) {
        if (m.prefix == prefix) return &m;
    }
    return nullptr;
}

int64_t MountedVfs::effective_revision(const VfsMount& m) {
    if (m.revision > 0) return m.revision;
    if (!m.store) return 0;
    const auto revs = m.store->list_revisions({}, 1);
    return revs.empty() ? 0 : revs.front().id;
}

const VfsMount* MountedVfs::top_writable() const {
    for (const auto* m : mounts()) {
        if (m->writable) return m;
    }
    return nullptr;
}

bool MountedVfs::is_tombstoned(std::string_view path) const {
    return tombstones_.find(std::string(path)) != tombstones_.end();
}

bool MountedVfs::read(std::string_view path, Model& out, std::string& err) const {
    if (is_tombstoned(path)) {
        err = "path is tombstoned: " + std::string(path);
        return false;
    }
    std::string last_err = "path not provided by any layer: " + std::string(path);
    for (const auto* m : mounts()) {
        if (!m->store) continue;
        const int64_t rev = effective_revision(*m);
        if (rev <= 0) continue;
        std::string e;
        if (m->store->read_blob(rev, path, out, e)) return true;
        last_err = e;
    }
    err = last_err;
    return false;
}

bool MountedVfs::exists(std::string_view path) const {
    if (is_tombstoned(path)) return false;
    for (const auto* m : mounts()) {
        if (!m->store) continue;
        const int64_t rev = effective_revision(*m);
        if (rev <= 0) continue;
        Model tmp;
        std::string e;
        if (m->store->read_blob(rev, path, tmp, e)) return true;
    }
    return false;
}

int64_t MountedVfs::write(std::string_view path, const Model& m, std::string& err) {
    const VfsMount* w = top_writable();
    if (!w) {
        err = "no writable layer mounted";
        return 0;
    }
    // `top_writable` returns a pointer into `mounts_`; mutate through the vector.
    for (auto& layer : mounts_) {
        if (layer.prefix != w->prefix) continue;
        if (!layer.store) {
            err = "writable layer has null store";
            return 0;
        }
        CommitRequest req;
        req.vcs_ref = "vfs-write";
        req.branch = "main";
        req.message = "vfs write " + std::string(path);
        // Carry forward existing live files from the layer's current revision so
        // consecutive writes do not drop previously committed files.
        const int64_t prev_rev = effective_revision(layer);
        if (prev_rev > 0) {
            for (const auto& existing : layer.store->list_files(prev_rev)) {
                if (existing.action == FileAction::Delete || existing.path == path) continue;
                Model prev_model;
                std::string read_err;
                if (layer.store->read_blob(prev_rev, existing.path, prev_model, read_err)) {
                    req.files.emplace_back(existing.path, std::move(prev_model));
                }
            }
        }
        req.files.emplace_back(std::string(path), m);
        CommitResult res;
        if (!layer.store->commit(req, res)) {
            err = res.error.empty() ? "commit failed" : res.error;
            return 0;
        }
        layer.revision = res.revision.id;
        tombstones_.erase(std::string(path));
        return res.revision.id;
    }
    err = "writable layer disappeared";
    return 0;
}

bool MountedVfs::remove(std::string_view path, std::string& err) {
    if (!top_writable()) {
        err = "no writable layer mounted";
        return false;
    }
    tombstones_.insert(std::string(path));
    return true;
}

std::vector<std::string> MountedVfs::list(std::string_view prefix) const {
    std::unordered_set<std::string> seen;
    for (const auto* m : mounts()) {
        if (!m->store) continue;
        const int64_t rev = effective_revision(*m);
        if (rev <= 0) continue;
        for (const auto& e : m->store->list_files(rev)) {
            if (e.action == FileAction::Delete) continue;
            if (e.path.compare(0, prefix.size(), prefix) != 0) continue;
            seen.insert(e.path);
        }
    }
    std::vector<std::string> out;
    out.reserve(seen.size());
    for (const auto& p : seen) {
        if (!is_tombstoned(p)) out.push_back(p);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace vsl::vcs
