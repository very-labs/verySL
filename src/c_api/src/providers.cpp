#include "provider_internal.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/vcs/version_store.hpp"
#include "vsl/wire/pack_view.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::abi;
using namespace vsl::vcs;
namespace fs = std::filesystem;

void VSL_CALL noop(void*) noexcept {}
template<class T> void VSL_CALL drop(void* p) noexcept { delete static_cast<T*>(p); }

std::string_view value(const vsl_revision_spec* spec) {
    if (!spec->value.size) return {};
    return {reinterpret_cast<const char*>(spec->value.data), spec->value.size};
}

template<class T> struct Cursor {
    T* revision;
    size_t index = 0;
};

template<class T> vsl_status VSL_CALL list(void* revision, void** out) {
    *out = new Cursor<T>{static_cast<T*>(revision)};
    return VSL_STATUS_OK;
}

template<class T> vsl_status VSL_CALL next(void* handle, vsl_string* path, uint32_t* available) {
    auto& c = *static_cast<Cursor<T>*>(handle);
    *available = c.index < c.revision->size();
    if (*available) *path = slice(c.revision->path(c.index++));
    return VSL_STATUS_OK;
}

struct Pack {
    wire::PackView view;
    std::string id;
    vsl_buffer* buffer = nullptr;
    explicit Pack(vsl_bytes data) : view(wire::PackView::open_verified({data.data, data.size})),
        id("VSPK:" + std::to_string(data.size) + ":" + std::to_string(xxh3_64(data.data, data.size))) {}
    ~Pack() { base_api().buffer_release(buffer); }
    size_t size() const { return view.size(); }
    std::string_view path(size_t i) const { return view.path_at(static_cast<u32>(i)); }
};

vsl_status VSL_CALL pack_open(void*, const vsl_repo_options* options, vsl_provider_object* out) {
    vsl_bytes data{};
    if (options->location.size || base_api().buffer_view(options->pack, &data)) return VSL_STATUS_ARGUMENT;
    auto pack = std::make_unique<Pack>(data);
    if (auto s = base_api().buffer_retain(options->pack)) return s;
    pack->buffer = options->pack;
    out->identity = bytes(pack->id);
    out->handle = pack.release();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL pack_resolve(void* repo, const vsl_revision_spec* spec, vsl_provider_object* out) {
    const auto& id = static_cast<Pack*>(repo)->id;
    if (spec->kind == VSL_REV_HEAD ? spec->value.size != 0 : value(spec) != id)
        return VSL_STATUS_NOT_FOUND;
    *out = {repo, bytes(id)};
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL pack_read(void* handle, const vsl_string* path, vsl_blob_lease* lease) {
    const auto data = static_cast<Pack*>(handle)->view.get({path->data, path->size});
    if (!data.data()) return VSL_STATUS_NOT_FOUND;
    *lease = {{data.data(), data.size()}, nullptr, noop};
    return VSL_STATUS_OK;
}

struct LocalRevision {
    const std::string* root;
    std::string key;
    std::vector<FileEntry> files;
    size_t size() const { return files.size(); }
    std::string_view path(size_t i) const { return files[i].path; }
};

vsl_status status(LocalReadStatus result) {
    switch (result) {
        case LocalReadStatus::Ok: return VSL_STATUS_OK;
        case LocalReadStatus::Missing: return VSL_STATUS_NOT_FOUND;
        case LocalReadStatus::Invalid: return VSL_STATUS_INVALID_DATA;
        case LocalReadStatus::Permission: return VSL_STATUS_PERMISSION;
        case LocalReadStatus::Offline: return VSL_STATUS_OFFLINE;
    }
    return VSL_STATUS_INTERNAL;
}

vsl_status local_error(std::error_code ec) {
    if (ec == std::errc::no_such_file_or_directory) return VSL_STATUS_NOT_FOUND;
    if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted)
        return VSL_STATUS_PERMISSION;
    if (ec == std::errc::not_a_directory || ec == std::errc::invalid_argument ||
        ec == std::errc::illegal_byte_sequence || ec == std::errc::filename_too_long)
        return VSL_STATUS_INVALID_DATA;
    return VSL_STATUS_OFFLINE;
}

vsl_status VSL_CALL local_open(void*, const vsl_repo_options* options, vsl_provider_object* out) {
    const auto loc = options->location;
    if (!loc.size || options->pack) return VSL_STATUS_ARGUMENT;
    std::error_code ec;
    const auto dir = fs::canonical(std::u8string(loc.data, loc.data + loc.size), ec);
    if (ec) return local_error(ec);
    for (auto sub : {"refs", "rev", "cas"}) {
        auto state = fs::symlink_status(dir / sub, ec);
        if (ec) return local_error(ec);
        if (!fs::is_directory(state)) return VSL_STATUS_INVALID_DATA;
    }
    auto path = dir.generic_u8string();
    auto root = std::make_unique<std::string>(reinterpret_cast<const char*>(path.data()), path.size());
    out->identity = bytes(*root);
    out->handle = root.release();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL local_resolve(void* repo, const vsl_revision_spec* spec, vsl_provider_object* out) {
    std::string_view branch;
    int64_t id = 0;
    if (spec->kind == VSL_REV_KEY) {
        auto key = value(spec);
        const auto end = key.data() + key.size();
        const auto parsed = std::from_chars(key.data(), end, id);
        if (parsed.ec != std::errc{} || parsed.ptr != end || id <= 0 || key.front() == '0')
            return VSL_STATUS_ARGUMENT;
    } else branch = value(spec);
    auto rev = std::make_unique<LocalRevision>();
    rev->root = static_cast<const std::string*>(repo);
    Revision record;
    auto result = LocalVersionStore::snapshot(*rev->root, branch, id, record, rev->files);
    if (result != LocalReadStatus::Ok) return status(result);
    std::sort(rev->files.begin(), rev->files.end(), [](auto& a, auto& b) { return a.path < b.path; });
    rev->key = std::to_string(record.id);
    out->identity = bytes(rev->key);
    out->handle = rev.release();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL local_read(void* handle, const vsl_string* path, vsl_blob_lease* lease) {
    const auto& rev = *static_cast<const LocalRevision*>(handle);
    const std::string_view name(path->data, path->size);
    auto it = std::lower_bound(rev.files.begin(), rev.files.end(), name,
                               [](const auto& e, auto key) { return e.path < key; });
    if (it == rev.files.end() || it->path != name) return VSL_STATUS_NOT_FOUND;
    auto data = std::make_unique<std::vector<u8>>();
    auto result = LocalVersionStore::read_exact(*rev.root, it->blob, *data);
    if (result != LocalReadStatus::Ok) return status(result);
    lease->bytes = {data->data(), data->size()};
    lease->release = drop<std::vector<u8>>;
    lease->user = data.release();
    return VSL_STATUS_OK;
}
}

const vsl_provider& vsl::abi::pack_provider() noexcept {
    static constexpr vsl_provider table = {
        sizeof(table), VSL_PROVIDER_ABI, {"pack", 4}, VSL_CAP_READ | VSL_CAP_LIST | VSL_CAP_HEAD,
        nullptr, noop, noop, pack_open, drop<Pack>, pack_resolve, noop, pack_read,
        list<Pack>, next<Pack>, drop<Cursor<Pack>>
    };
    return table;
}

const vsl_provider& vsl::abi::local_provider() noexcept {
    static constexpr vsl_provider table = {
        sizeof(table), VSL_PROVIDER_ABI, {"local", 5}, VSL_CAP_READ | VSL_CAP_LIST | VSL_CAP_HEAD,
        nullptr, noop, noop, local_open, drop<std::string>, local_resolve, drop<LocalRevision>, local_read,
        list<LocalRevision>, next<LocalRevision>, drop<Cursor<LocalRevision>>
    };
    return table;
}
