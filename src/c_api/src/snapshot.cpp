#include "provider_internal.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/vcs/artifact.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl::abi;
using View = std::string_view;
const vsl_repository_api& repos() { return repository_api(); }
using Revision = std::unique_ptr<vsl_revision, decltype(vsl_repository_api::revision_release)>;
using Paths = std::vector<std::string>;

View view(vsl_string s) { return s.size ? View(s.data, s.size) : View{}; }
View view(vsl_bytes b) { return {reinterpret_cast<const char*>(b.data), b.size}; }

bool valid_path(View path) {
    if (path.find_first_of("\\\0", 0, 2) != View::npos) return false;
    for (;;) {
        auto slash = path.find('/');
        auto segment = path.substr(0, slash);
        if (segment.empty() || segment == "." || segment == "..") return false;
        if (slash == View::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

struct Mount {
    Revision revision{nullptr, repos().revision_release};
    std::string prefix;
    int32_t priority{};
    uint32_t flags{};
    Paths files, deletions;
};

struct Route {
    std::string path;
    View source;
    size_t mount;
    bool deleted;
    vsl_snapshot_entry entry() const {
        return {deleted ? VSL_PATH_DELETED : VSL_PATH_FILE, mount, slice(path), slice(source)};
    }
};

vsl_status enumerate(vsl_revision* revision, Paths& files) {
    vsl_file_cursor* cursor{};
    if (auto s = repos().list(revision, &cursor)) return s;
    std::unique_ptr<vsl_file_cursor, decltype(vsl_repository_api::cursor_release)> owner(cursor, repos().cursor_release);
    for (;;) {
        uint32_t available{};
        vsl_string path{};
        if (auto s = repos().next(cursor, &path, &available)) return s;
        if (!available) break;
        files.emplace_back(view(path));
    }
    std::sort(files.begin(), files.end());
    return VSL_STATUS_OK;
}

vsl_status copy_paths(const vsl_string* paths, size_t count, Paths& out) {
    if (count && !paths) return VSL_STATUS_ARGUMENT;
    if (count > UINT32_MAX || count > PTRDIFF_MAX / sizeof(*paths)) return VSL_STATUS_RANGE;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (!valid_text(paths[i])) return VSL_STATUS_ARGUMENT;
        out.emplace_back(view(paths[i]));
    }
    std::sort(out.begin(), out.end());
    return VSL_STATUS_OK;
}
}

struct vsl_snapshot {
    std::atomic<uint32_t> refs{1};
    std::vector<Mount> mounts;
    std::vector<Route> routes;
    std::vector<size_t> visible;

    vsl_status index() {
        uint64_t remaining = 256ull << 20;
        for (size_t i = 0; i < mounts.size(); ++i) {
            const auto& m = mounts[i];
            if (!m.prefix.empty() && !valid_path(m.prefix)) return VSL_STATUS_ARGUMENT;
            for (bool deleted : {false, true}) {
                for (const auto& source : deleted ? m.deletions : m.files) {
                    View relative = source;
                    if (relative.starts_with('/')) relative.remove_prefix(1);
                    if (!valid_path(relative)) return VSL_STATUS_ARGUMENT;
                    constexpr uint64_t route_overhead = 64;
                    const auto cost = m.prefix.size() + uint64_t(relative.size()) + 1 + route_overhead;
                    if (cost > remaining) return VSL_STATUS_RANGE;
                    remaining -= cost;
                    auto path = m.prefix;
                    if (!path.empty()) path += '/';
                    path += relative;
                    routes.push_back({std::move(path), source, i, deleted});
                }
            }
        }
        std::sort(routes.begin(), routes.end(), [&](const Route& a, const Route& b) {
            if (a.path != b.path) return a.path < b.path;
            return mounts[a.mount].priority > mounts[b.mount].priority;
        });
        for (size_t i = 1; i < routes.size(); ++i) {
            const auto& a = routes[i - 1];
            const auto& b = routes[i];
            if (a.path == b.path && mounts[a.mount].priority == mounts[b.mount].priority)
                return VSL_STATUS_CONFLICT;
        }
        auto last = std::unique(routes.begin(), routes.end(), [](const Route& a, const Route& b) {
            return a.path == b.path;
        });
        routes.erase(last, routes.end());
        for (size_t i = 0; i < routes.size(); ++i) if (!routes[i].deleted) visible.push_back(i);
        return VSL_STATUS_OK;
    }
};

namespace {
vsl_status VSL_CALL create(const vsl_snapshot_mount* inputs, size_t count, vsl_snapshot** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (count && !inputs) return VSL_STATUS_ARGUMENT;
        if (count > UINT32_MAX || count > PTRDIFF_MAX / sizeof(*inputs)) return VSL_STATUS_RANGE;
        auto snapshot = std::make_unique<vsl_snapshot>();
        snapshot->mounts.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto& in = inputs[i];
            if (in.struct_size < sizeof(in)) return VSL_STATUS_BUFFER_TOO_SMALL;
            if (in.flags & ~VSL_MOUNT_EXPLICIT) return VSL_STATUS_UNSUPPORTED;
            if ((in.prefix.size && !valid_text(in.prefix)) || (!in.flags && in.file_count)) return VSL_STATUS_ARGUMENT;
            auto& m = snapshot->mounts.emplace_back();
            if (auto s = repos().revision_retain(in.revision)) return s;
            m.revision.reset(in.revision);
            m.priority = in.priority;
            m.prefix = view(in.prefix);
            m.flags = in.flags;
            if (auto s = copy_paths(in.deletions, in.deletion_count, m.deletions)) return s;
            if (in.flags & VSL_MOUNT_EXPLICIT) {
                if (auto s = copy_paths(in.files, in.file_count, m.files)) return s;
            } else if (auto s = enumerate(in.revision, m.files)) return s;
        }
        if (auto s = snapshot->index()) return s;
        *out = snapshot.release();
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL identity(const vsl_snapshot* snapshot, size_t i, vsl_revision_identity* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!snapshot) return VSL_STATUS_ARGUMENT;
    if (i >= snapshot->mounts.size()) return VSL_STATUS_RANGE;
    return repos().identity(snapshot->mounts[i].revision.get(), out);
}

vsl_status VSL_CALL count(const vsl_snapshot* snapshot, size_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = snapshot ? snapshot->visible.size() : 0;
    return snapshot ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL at(const vsl_snapshot* snapshot, size_t i, vsl_snapshot_entry* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!snapshot) return VSL_STATUS_ARGUMENT;
    if (i >= snapshot->visible.size()) return VSL_STATUS_RANGE;
    *out = snapshot->routes[snapshot->visible[i]].entry();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL lookup(const vsl_snapshot* snapshot, const vsl_string* path, vsl_snapshot_entry* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!snapshot || !path || !valid_text(*path) || !valid_path(view(*path))) return VSL_STATUS_ARGUMENT;
    const auto& routes = snapshot->routes;
    auto it = std::lower_bound(routes.begin(), routes.end(), view(*path), [](const Route& r, View key) {
        return r.path < key;
    });
    if (it != routes.end() && it->path == view(*path)) *out = it->entry();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL read_blob(const vsl_snapshot* snapshot, const vsl_string* path, vsl_blob** out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    vsl_snapshot_entry hit{};
    if (auto s = lookup(snapshot, path, &hit)) return s;
    if (hit.state != VSL_PATH_FILE) return VSL_STATUS_NOT_FOUND;
    auto s = repos().read(snapshot->mounts[hit.mount_index].revision.get(), &hit.source, out);
    return s == VSL_STATUS_NOT_FOUND ? VSL_STATUS_OFFLINE : s;
}

struct Encoder {
    std::string data = "VSSN";
    void number(uint64_t n, unsigned width = 4) {
        for (unsigned i = 0; i < width; ++i) data.push_back(static_cast<char>((n >> (8 * i)) & 255));
    }
    void field(View value) {
        number(value.size(), 8);
        data.append(value);
    }
    void paths(const Paths& values) {
        number(values.size(), 8);
        for (const auto& p : values) field(p);
    }
};

vsl_status VSL_CALL manifest(const vsl_snapshot* snapshot, vsl_buffer** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!snapshot) return VSL_STATUS_ARGUMENT;
        Encoder e;
        e.number(1);
        e.number(snapshot->mounts.size());
        for (const auto& m : snapshot->mounts) {
            vsl_revision_identity id{};
            if (auto s = repos().identity(m.revision.get(), &id)) return s;
            e.field(view(id.provider));
            e.field(view(id.repository));
            e.field(view(id.key));
            e.field(m.prefix);
            e.number(std::bit_cast<uint32_t>(m.priority));
            e.number(m.flags);
            e.paths(m.files);
            e.paths(m.deletions);
        }
        e.number(vsl::xxh3_64(e.data.data(), e.data.size()), 8);
        auto data = bytes(e.data);
        return base_api().buffer_copy(&data, out);
    });
}

struct Decoder {
    View data;
    View take(uint64_t n) {
        if (n > data.size()) throw std::invalid_argument("truncated snapshot");
        auto item = data.substr(0, static_cast<size_t>(n));
        data.remove_prefix(item.size());
        return item;
    }
    uint64_t number(unsigned width = 4) {
        uint64_t n = 0;
        auto value = take(width);
        for (unsigned i = 0; i < width; ++i) n |= uint64_t(static_cast<uint8_t>(value[i])) << (8 * i);
        return n;
    }
    View field() { return take(number(8)); }
    bool paths(Paths& values) {
        auto n = number(8);
        if (n > data.size() / 9) return false;
        for (uint64_t i = 0; i < n; ++i) {
            auto path = field();
            if (path.empty() || path.size() > UINT32_MAX || (!values.empty() && values.back() >= path)) return false;
            values.emplace_back(path);
        }
        return true;
    }
};

vsl_status VSL_CALL replay(const vsl_bytes* input, vsl_repository* const* bindings, size_t n,
                           vsl_snapshot** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!input || !input->data || (n && !bindings)) return VSL_STATUS_ARGUMENT;
        if (input->size > PTRDIFF_MAX || n > PTRDIFF_MAX / sizeof(*bindings)) return VSL_STATUS_RANGE;
        if (input->size < 20) return VSL_STATUS_INVALID_DATA;
        Decoder d{view(*input).substr(0, input->size - 8)};
        Decoder trailer{view(*input).substr(input->size - 8)};
        if (trailer.number(8) != vsl::xxh3_64(d.data.data(), d.data.size()) || d.take(4) != "VSSN")
            return VSL_STATUS_INVALID_DATA;
        if (d.number() != 1) return VSL_STATUS_UNSUPPORTED;
        if (d.number() != n) return VSL_STATUS_ARGUMENT;
        if (n > d.data.size() / 59) return VSL_STATUS_INVALID_DATA;
        auto snapshot = std::make_unique<vsl_snapshot>();
        std::vector<View> keys;
        for (size_t i = 0; i < n; ++i) {
            auto name = d.field(), repo = d.field(), key = d.field();
            if (name.empty() || repo.empty() || key.empty()) return VSL_STATUS_INVALID_DATA;
            if (!bindings[i]) return VSL_STATUS_ARGUMENT;
            if (!matches_repository(bindings[i], name, repo)) return VSL_STATUS_CONFLICT;
            keys.push_back(key);
            auto& m = snapshot->mounts.emplace_back();
            auto prefix = d.field();
            if (prefix.size() > UINT32_MAX) return VSL_STATUS_INVALID_DATA;
            m.prefix = prefix;
            m.priority = std::bit_cast<int32_t>(static_cast<uint32_t>(d.number()));
            m.flags = static_cast<uint32_t>(d.number());
            if ((m.flags & ~VSL_MOUNT_EXPLICIT) || !d.paths(m.files) || !d.paths(m.deletions))
                return VSL_STATUS_INVALID_DATA;
        }
        if (!d.data.empty()) return VSL_STATUS_INVALID_DATA;
        if (auto s = snapshot->index()) return s == VSL_STATUS_RANGE ? s : VSL_STATUS_INVALID_DATA;
        for (size_t i = 0; i < n; ++i) {
            auto& m = snapshot->mounts[i];
            const vsl_revision_spec spec{VSL_REV_KEY, bytes(keys[i])};
            vsl_revision* fixed{};
            if (auto s = repos().resolve(bindings[i], &spec, &fixed)) return s;
            m.revision.reset(fixed);
            if (!(m.flags & VSL_MOUNT_EXPLICIT)) {
                Paths actual;
                if (auto s = enumerate(fixed, actual)) return s;
                if (actual != m.files) return VSL_STATUS_CONFLICT;
            }
        }
        *out = snapshot.release();
        return VSL_STATUS_OK;
    });
}
}

const vsl_snapshot_api& vsl::abi::snapshot_api() noexcept {
    static constexpr vsl_snapshot_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_SNAPSHOT},
        create, retain<vsl_snapshot>, release<vsl_snapshot>, identity, count, at, lookup, read_blob, manifest, replay
    };
    return table;
}

struct vsl_workspace {
    vsl_snapshot* base{};
    std::map<std::string, std::optional<std::vector<uint8_t>>, std::less<>> changes;
    ~vsl_workspace() { snapshot_api().release(base); }
};

namespace {
vsl_status VSL_CALL workspace_create(vsl_snapshot* base, vsl_workspace** out) noexcept {
    return output(out, [&]() -> vsl_status {
        auto workspace = std::make_unique<vsl_workspace>();
        if (auto s = snapshot_api().retain(base)) return s;
        workspace->base = base;
        *out = workspace.release();
        return VSL_STATUS_OK;
    });
}
void VSL_CALL workspace_release(vsl_workspace* w) noexcept { delete w; }

bool valid_change(const vsl_workspace* w, const vsl_string* path) {
    return w && path && valid_text(*path) && valid_path(view(*path));
}
vsl_status VSL_CALL workspace_put(vsl_workspace* w, const vsl_string* path, const vsl_bytes* data) noexcept {
    if (!valid_change(w, path) || !data || (data->size && !data->data)) return VSL_STATUS_ARGUMENT;
    if (data->size > PTRDIFF_MAX) return VSL_STATUS_RANGE;
    return guarded([&] {
        std::vector<uint8_t> copy;
        if (data->size) copy.assign(data->data, data->data + data->size);
        w->changes.insert_or_assign(std::string(view(*path)), std::move(copy));
        return VSL_STATUS_OK;
    });
}
vsl_status VSL_CALL workspace_remove(vsl_workspace* w, const vsl_string* path) noexcept {
    if (!valid_change(w, path)) return VSL_STATUS_ARGUMENT;
    return guarded([&] {
        w->changes.insert_or_assign(std::string(view(*path)), std::nullopt);
        return VSL_STATUS_OK;
    });
}
vsl_status VSL_CALL workspace_reset(vsl_workspace* w, const vsl_string* path) noexcept {
    if (!valid_change(w, path)) return VSL_STATUS_ARGUMENT;
    auto it = w->changes.find(view(*path));
    if (it != w->changes.end()) w->changes.erase(it);
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL workspace_status(const vsl_workspace* w, const vsl_string* path, uint32_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = VSL_PATH_ABSENT;
    if (!valid_change(w, path)) return VSL_STATUS_ARGUMENT;
    auto it = w->changes.find(view(*path));
    if (it != w->changes.end()) *out = it->second ? VSL_PATH_FILE : VSL_PATH_DELETED;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL freeze(const vsl_workspace* w, vsl_snapshot** out, vsl_buffer** pack) noexcept {
    if (pack) *pack = nullptr;
    return output(out, [&]() -> vsl_status {
        if (!w || !pack) return VSL_STATUS_ARGUMENT;
        if (w->changes.empty()) {
            if (auto s = snapshot_api().retain(w->base)) return s;
            *out = w->base;
            return VSL_STATUS_OK;
        }
        auto result = std::make_unique<vsl_snapshot>();
        if (w->base->mounts.size() >= UINT32_MAX) return VSL_STATUS_RANGE;
        result->mounts.reserve(w->base->mounts.size() + 1);
        int32_t priority = 0;
        for (const auto& base : w->base->mounts) {
            if (base.priority == INT32_MAX) return VSL_STATUS_RANGE;
            priority = std::max(priority, int32_t(base.priority + 1));
            auto& m = result->mounts.emplace_back();
            if (auto s = repos().revision_retain(base.revision.get())) return s;
            m.revision.reset(base.revision.get());
            m.prefix = base.prefix;
            m.priority = base.priority;
            m.flags = base.flags;
            m.files = base.files;
            m.deletions = base.deletions;
        }
        auto& top = result->mounts.emplace_back();
        top.priority = priority;
        std::vector<vsl::vcs::PackInputFile> files;
        for (const auto& [path, data] : w->changes) {
            if (data) {
                files.push_back({path, *data});
                top.files.push_back(path);
            } else top.deletions.push_back(path);
        }
        if (auto s = result->index()) return s;
        std::vector<uint8_t> encoded;
        if (!vsl::vcs::build_pack(files, encoded)) return VSL_STATUS_INVALID_DATA;
        const vsl_bytes data{encoded.data(), encoded.size()};
        vsl_buffer* raw{};
        if (auto s = base_api().buffer_copy(&data, &raw)) return s;
        std::unique_ptr<vsl_buffer, decltype(vsl_base_api::buffer_release)> owner(raw, base_api().buffer_release);
        const vsl_repo_options options{sizeof options, VSL_CAP_READ, {}, raw};
        const auto& provider = pack_provider();
        vsl_registry* registry{};
        if (auto s = repos().registry_create(&registry)) return s;
        vsl_repository* repo{};
        auto status = repos().open(registry, &provider.name, &options, &repo);
        repos().registry_release(registry);
        if (status) return status;
        const vsl_revision_spec head{VSL_REV_HEAD, {}};
        vsl_revision* revision{};
        status = repos().resolve(repo, &head, &revision);
        repos().close(repo);
        if (status) return status;
        top.revision.reset(revision);
        *pack = owner.release();
        *out = result.release();
        return VSL_STATUS_OK;
    });
}
}

const vsl_workspace_api& vsl::abi::workspace_api() noexcept {
    static constexpr vsl_workspace_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_WORKSPACE},
        workspace_create, workspace_release, workspace_put, workspace_remove, workspace_reset, workspace_status, freeze
    };
    return table;
}
