#include "provider_internal.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace vsl::abi;

struct Registration {
    std::string name;
    vsl_provider api;
    vsl_writer writer{};
    vsl_publisher publisher{};
    Registration(const vsl_provider& p, const vsl_writer* w, const vsl_publisher* pub)
        : name(p.name.data, p.name.size), api(p) {
        if (w) writer = *w;
        if (pub) publisher = *pub;
        api.name = slice(name);
        api.retain(api.user);
    }
    ~Registration() { api.release(api.user); }
};

using Pin = std::shared_ptr<const Registration>;
using Providers = std::map<std::string, Pin, std::less<>>;
}

struct vsl_registry {
    std::mutex lock;
    Providers providers;
};

struct vsl_repository {
    std::atomic<uint32_t> refs{1};
    Pin pin;
    bool writable = false;
    bool remote = false;
    bool publish_allowed = false;
    std::shared_mutex publication;
    vsl_provider_object object{};
    ~vsl_repository() { if (object.handle) pin->api.close(object.handle); }
};

bool vsl::abi::matches_repository(const vsl_repository* repo, std::string_view name, std::string_view id) noexcept {
    if (!repo || repo->pin->name != name) return false;
    const auto key = repo->object.identity;
    return id.size() == key.size && !std::memcmp(id.data(), key.data, key.size);
}

struct vsl_transaction {
    vsl_repository* repo = nullptr;
    void* handle = nullptr;
    bool ended = false;
    ~vsl_transaction() {
        if (handle) repo->pin->writer.drop(handle);
        vsl::abi::release(repo);
    }
};

struct vsl_revision {
    std::atomic<uint32_t> refs{1};
    vsl_repository* repo = nullptr;
    vsl_provider_object object{};
    ~vsl_revision() {
        if (object.handle) repo->pin->api.drop_revision(object.handle);
        vsl::abi::release(repo);
    }
};

struct vsl_blob {
    std::atomic<uint32_t> refs{1};
    vsl_revision* revision = nullptr;
    vsl_blob_lease lease{};
    ~vsl_blob() {
        if (lease.release) lease.release(lease.user);
        vsl::abi::release(revision);
    }
};

struct vsl_file_cursor {
    vsl_revision* revision = nullptr;
    void* handle = nullptr;
    bool done = false;
    ~vsl_file_cursor() {
        if (handle) revision->repo->pin->api.drop_cursor(handle);
        vsl::abi::release(revision);
    }
};

namespace {
bool valid(const vsl_provider_object& obj) {
    return obj.handle && obj.identity.data && obj.identity.size && obj.identity.size <= PTRDIFF_MAX;
}

vsl_status register_impl(vsl_registry* reg, const vsl_provider* p, const vsl_writer* w,
                         const vsl_publisher* pub = nullptr) noexcept {
    if (!reg || !p) return VSL_STATUS_ARGUMENT;
    if (p->struct_size < sizeof(*p)) return VSL_STATUS_BUFFER_TOO_SMALL;
    if (p->abi != VSL_PROVIDER_ABI) return VSL_STATUS_ABI_MISMATCH;
    uint64_t supported = VSL_CAP_READ | VSL_CAP_HEAD | VSL_CAP_REF | VSL_CAP_LIST;
    if (w) {
        if (w->struct_size < sizeof(*w)) return VSL_STATUS_BUFFER_TOO_SMALL;
        if (!(p->capabilities & VSL_CAP_WRITE) || !w->begin || !w->put || !w->remove || !w->commit ||
            !w->drop || ((p->capabilities & VSL_CAP_MOVE) && !w->move)) return VSL_STATUS_ARGUMENT;
        supported |= VSL_CAP_WRITE | VSL_CAP_ATOMIC | VSL_CAP_CONDITIONAL | VSL_CAP_MOVE;
    }
    if (pub) {
        if (pub->struct_size < sizeof(*pub)) return VSL_STATUS_BUFFER_TOO_SMALL;
        if (!w || !(p->capabilities & VSL_CAP_HEAD) || !(p->capabilities & VSL_CAP_PUBLISH) ||
            !pub->open || !pub->remote_head || !pub->push) return VSL_STATUS_ARGUMENT;
        supported |= VSL_CAP_PUBLISH;
    }
    if (p->capabilities & ~supported) return VSL_STATUS_UNSUPPORTED;
    if (!valid_text(p->name) || !p->retain || !p->release || !p->open || !p->close ||
        !p->resolve || !p->drop_revision || !p->read || !(p->capabilities & VSL_CAP_READ))
        return VSL_STATUS_ARGUMENT;
    if ((p->capabilities & VSL_CAP_LIST) && (!p->list || !p->next || !p->drop_cursor))
        return VSL_STATUS_ARGUMENT;
    return guarded([&] {
        auto pin = std::make_shared<Registration>(*p, w, pub);
        std::lock_guard guard(reg->lock);
        return reg->providers.try_emplace(pin->name, pin).second ? VSL_STATUS_OK : VSL_STATUS_CONFLICT;
    });
}

vsl_status VSL_CALL add(vsl_registry* reg, const vsl_provider* p) noexcept {
    return register_impl(reg, p, nullptr);
}

vsl_status VSL_CALL add_writer(vsl_registry* reg, const vsl_provider* p, const vsl_writer* w) noexcept {
    return w ? register_impl(reg, p, w) : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL add_publisher(vsl_registry* reg, const vsl_provider* p, const vsl_writer* w,
                                  const vsl_publisher* pub) noexcept {
    return pub ? register_impl(reg, p, w, pub) : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL remove_provider(vsl_registry* reg, const vsl_string* name) noexcept {
    if (!reg || !name || !valid_text(*name)) return VSL_STATUS_ARGUMENT;
    const std::string_view key(name->data, name->size);
    if (key == "local" || key == "pack") return VSL_STATUS_PERMISSION;
#ifdef VSL_WITH_LORE
    if (key == "lore") return VSL_STATUS_PERMISSION;
#endif
    return guarded([&] {
        Providers::node_type retired;
        std::lock_guard guard(reg->lock);
        auto it = reg->providers.find(key);
        if (it == reg->providers.end()) return VSL_STATUS_NOT_FOUND;
        retired = reg->providers.extract(it);
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL create(vsl_registry** out) noexcept {
    return output(out, [&]() -> vsl_status {
        auto reg = std::make_unique<vsl_registry>();
        if (auto s = add(reg.get(), &local_provider())) return s;
        if (auto s = add(reg.get(), &pack_provider())) return s;
#ifdef VSL_WITH_LORE
        if (auto s = add_publisher(reg.get(), &lore_provider(), &lore_writer(), &lore_publisher())) return s;
#endif
        *out = reg.release();
        return VSL_STATUS_OK;
    });
}

void VSL_CALL destroy(vsl_registry* reg) noexcept { delete reg; }

vsl_status open_impl(vsl_registry* reg, const vsl_string* name, const vsl_repo_options* options,
                     const vsl_remote_options* remote, vsl_repository** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!reg || !name || !valid_text(*name) || !options) return VSL_STATUS_ARGUMENT;
        if (options->struct_size < sizeof(*options)) return VSL_STATUS_BUFFER_TOO_SMALL;
        if (options->location.size && !valid_text(options->location)) return VSL_STATUS_ARGUMENT;
        if (remote) {
            if (remote->struct_size < sizeof(*remote)) return VSL_STATUS_BUFFER_TOO_SMALL;
            if (!valid_text(remote->endpoint) || (remote->identity.size && !valid_text(remote->identity)))
                return VSL_STATUS_ARGUMENT;
        }
        auto repo = std::make_unique<vsl_repository>();
        {
            std::lock_guard guard(reg->lock);
            auto it = reg->providers.find(std::string_view(name->data, name->size));
            if (it == reg->providers.end()) return VSL_STATUS_NOT_FOUND;
            repo->pin = it->second;
        }
        const auto& api = repo->pin->api;
        repo->writable = (options->required & VSL_CAP_WRITE) != 0;
        if (repo->writable && !(api.capabilities & VSL_CAP_WRITE)) return VSL_STATUS_PERMISSION;
        if (options->required & ~api.capabilities) return VSL_STATUS_UNSUPPORTED;
        repo->remote = remote != nullptr;
        repo->publish_allowed = (options->required & VSL_CAP_PUBLISH) != 0;
        if (repo->remote && !repo->pin->publisher.open) return VSL_STATUS_UNSUPPORTED;
        if ((options->required & VSL_CAP_PUBLISH) && !remote) return VSL_STATUS_UNSUPPORTED;
        vsl_provider_object object{};
        auto s = remote ? repo->pin->publisher.open(api.user, options, remote, &object)
                        : api.open(api.user, options, &object);
        if (s) return s;
        repo->object = object;
        if (!valid(repo->object)) return VSL_STATUS_INVALID_DATA;
        *out = repo.release();
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL open_repo(vsl_registry* reg, const vsl_string* name, const vsl_repo_options* options,
                              vsl_repository** out) noexcept {
    return open_impl(reg, name, options, nullptr, out);
}

vsl_status VSL_CALL open_remote(vsl_registry* reg, const vsl_string* name, const vsl_repo_options* options,
                                const vsl_remote_options* remote, vsl_repository** out) noexcept {
    if (!remote) {
        if (out) *out = nullptr;
        return VSL_STATUS_ARGUMENT;
    }
    return open_impl(reg, name, options, remote, out);
}

vsl_status VSL_CALL begin(vsl_repository* repo, const vsl_bytes* branch, const vsl_bytes* expected,
                          vsl_transaction** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!repo || !branch || !expected || (branch->size && !branch->data) ||
            (expected->size && !expected->data)) return VSL_STATUS_ARGUMENT;
        if (!repo->writable) return VSL_STATUS_PERMISSION;
        if (branch->size > PTRDIFF_MAX || expected->size > PTRDIFF_MAX) return VSL_STATUS_RANGE;
        auto tx = std::make_unique<vsl_transaction>();
        if (auto s = retain(repo)) return s;
        tx->repo = repo;
        void* handle{};
        if (auto s = repo->pin->writer.begin(repo->object.handle, branch, expected, &handle)) return s;
        if (!handle) return VSL_STATUS_INVALID_DATA;
        tx->handle = handle;
        *out = tx.release();
        return VSL_STATUS_OK;
    });
}

template<class F> vsl_status stage(vsl_transaction* tx, const vsl_string* path, F f) noexcept {
    if (!tx || tx->ended) return VSL_STATUS_ARGUMENT;
    tx->ended = true;
    if (!path || !valid_text(*path)) return VSL_STATUS_ARGUMENT;
    auto status = guarded([&] { return f(tx->repo->pin->writer); });
    if (!status) tx->ended = false;
    return status;
}

vsl_status VSL_CALL put(vsl_transaction* tx, const vsl_string* path, const vsl_bytes* data) noexcept {
    return stage(tx, path, [&](const vsl_writer& w) -> vsl_status {
        if (!data || (data->size && !data->data)) return VSL_STATUS_ARGUMENT;
        if (data->size > PTRDIFF_MAX) return VSL_STATUS_RANGE;
        return w.put(tx->handle, path, data);
    });
}
vsl_status VSL_CALL erase(vsl_transaction* tx, const vsl_string* path) noexcept {
    return stage(tx, path, [&](const vsl_writer& w) { return w.remove(tx->handle, path); });
}
vsl_status VSL_CALL move_file(vsl_transaction* tx, const vsl_string* from, const vsl_string* to) noexcept {
    return stage(tx, from, [&](const vsl_writer& w) -> vsl_status {
        if (!to || !valid_text(*to)) return VSL_STATUS_ARGUMENT;
        if (!(tx->repo->pin->api.capabilities & VSL_CAP_MOVE)) return VSL_STATUS_UNSUPPORTED;
        return w.move(tx->handle, from, to);
    });
}
vsl_status VSL_CALL commit(vsl_transaction* tx, vsl_commit_result* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!tx || tx->ended) return VSL_STATUS_ARGUMENT;
    tx->ended = true;
    vsl_commit_result result{VSL_COMMIT_UNKNOWN, {}, {}};
    auto s = guarded([&]() -> vsl_status {
        std::shared_lock lock(tx->repo->publication, std::defer_lock);
        if (tx->repo->publish_allowed && !lock.try_lock()) {
            result.state = VSL_NOT_COMMITTED;
            return VSL_STATUS_CONFLICT;
        }
        return tx->repo->pin->writer.commit(tx->handle, &result);
    });
    auto valid_slice = [](vsl_bytes b) { return !b.size || (b.data && b.size <= PTRDIFF_MAX); };
    if (!valid_slice(result.revision) || !valid_slice(result.actual_tip) ||
        (s ? result.state != VSL_NOT_COMMITTED : result.state != VSL_COMMITTED_LOCAL || !result.revision.size)) {
        out->state = VSL_COMMIT_UNKNOWN;
        return VSL_STATUS_OUTCOME_UNKNOWN;
    }
    *out = result;
    return s;
}
void VSL_CALL release_tx(vsl_transaction* tx) noexcept { delete tx; }

vsl_status VSL_CALL caps(const vsl_repository* repo, uint64_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = repo ? repo->pin->api.capabilities : 0;
    if (repo && !repo->remote) *out &= ~uint64_t(VSL_CAP_PUBLISH);
    return repo ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL resolve(vsl_repository* repo, const vsl_revision_spec* spec, vsl_revision** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!repo || !spec || (spec->value.size && !spec->value.data)) return VSL_STATUS_ARGUMENT;
        if (spec->value.size > PTRDIFF_MAX) return VSL_STATUS_RANGE;
        const auto& api = repo->pin->api;
        switch (spec->kind) {
            case VSL_REV_HEAD: if (!(api.capabilities & VSL_CAP_HEAD)) return VSL_STATUS_UNSUPPORTED; break;
            case VSL_REV_REF: if (!(api.capabilities & VSL_CAP_REF)) return VSL_STATUS_UNSUPPORTED; break;
            case VSL_REV_KEY: break;
            default: return VSL_STATUS_UNSUPPORTED;
        }
        if (spec->kind != VSL_REV_HEAD && !spec->value.size) return VSL_STATUS_ARGUMENT;
        auto rev = std::make_unique<vsl_revision>();
        if (auto s = retain(repo)) return s;
        rev->repo = repo;
        vsl_provider_object object{};
        if (auto s = api.resolve(repo->object.handle, spec, &object)) return s;
        rev->object = object;
        if (!valid(rev->object)) return VSL_STATUS_INVALID_DATA;
        const auto key = rev->object.identity;
        if (spec->kind == VSL_REV_KEY && (key.size != spec->value.size ||
            std::memcmp(key.data, spec->value.data, key.size))) return VSL_STATUS_INVALID_DATA;
        *out = rev.release();
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL identity(const vsl_revision* rev, vsl_revision_identity* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!rev) return VSL_STATUS_ARGUMENT;
    *out = {rev->repo->pin->api.name, rev->repo->object.identity, rev->object.identity};
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL read_blob(vsl_revision* rev, const vsl_string* path, vsl_blob** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!rev || !path || !valid_text(*path)) return VSL_STATUS_ARGUMENT;
        auto blob = std::make_unique<vsl_blob>();
        if (auto s = retain(rev)) return s;
        blob->revision = rev;
        vsl_blob_lease lease{};
        if (auto s = rev->repo->pin->api.read(rev->object.handle, path, &lease)) return s;
        blob->lease = lease;
        auto data = blob->lease.bytes;
        if (!blob->lease.release || (data.size && !data.data) || data.size > PTRDIFF_MAX)
            return VSL_STATUS_INVALID_DATA;
        *out = blob.release();
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL view(const vsl_blob* blob, vsl_bytes* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = blob ? blob->lease.bytes : vsl_bytes{};
    return blob ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL list(vsl_revision* rev, vsl_file_cursor** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!rev) return VSL_STATUS_ARGUMENT;
        const auto& api = rev->repo->pin->api;
        if (!(api.capabilities & VSL_CAP_LIST)) return VSL_STATUS_UNSUPPORTED;
        auto cursor = std::make_unique<vsl_file_cursor>();
        if (auto s = retain(rev)) return s;
        cursor->revision = rev;
        void* handle = nullptr;
        if (auto s = api.list(rev->object.handle, &handle)) return s;
        cursor->handle = handle;
        if (!cursor->handle) return VSL_STATUS_INVALID_DATA;
        *out = cursor.release();
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL next(vsl_file_cursor* c, vsl_string* path, uint32_t* available) noexcept {
    if (path) *path = {};
    if (available) *available = 0;
    if (!c || !path || !available) return VSL_STATUS_ARGUMENT;
    if (c->done) return VSL_STATUS_OK;
    return guarded([&]() -> vsl_status {
        vsl_string item{};
        uint32_t more = 0;
        if (auto s = c->revision->repo->pin->api.next(c->handle, &item, &more)) return s;
        if (!more) c->done = true;
        else {
            if (more != 1 || !valid_text(item)) return VSL_STATUS_INVALID_DATA;
            *path = item;
            *available = 1;
        }
        return VSL_STATUS_OK;
    });
}

void VSL_CALL cursor_release(vsl_file_cursor* c) noexcept { delete c; }
}

namespace {
vsl_status VSL_CALL remote_head(vsl_repository* repo, vsl_buffer** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!repo) return VSL_STATUS_ARGUMENT;
        if (!repo->remote) return VSL_STATUS_UNSUPPORTED;
        vsl_buffer* key{};
        if (auto s = repo->pin->publisher.remote_head(repo->object.handle, &key)) return s;
        vsl_bytes bytes{};
        if (base_api().buffer_view(key, &bytes) || !bytes.size) {
            base_api().buffer_release(key);
            return VSL_STATUS_INVALID_DATA;
        }
        *out = key;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL publish(vsl_revision* revision, vsl_publish_result* result) noexcept {
    if (!result) return VSL_STATUS_ARGUMENT;
    *result = {};
    if (!revision) return VSL_STATUS_ARGUMENT;
    auto* repo = revision->repo;
    result->state = VSL_COMMITTED_LOCAL;
    if (!repo->remote) return VSL_STATUS_UNSUPPORTED;
    if (!repo->writable || !repo->publish_allowed) return VSL_STATUS_PERMISSION;
    return guarded([&]() -> vsl_status {
        std::unique_lock lock(repo->publication, std::try_to_lock);
        if (!lock) return VSL_STATUS_CONFLICT;
        const auto target = revision->object.identity;
        auto matches = [&](vsl_bytes key) {
            return key.size == target.size && !std::memcmp(key.data, target.data, key.size);
        };
        auto confirmed = [&] {
            result->probe_status = remote_head(repo, &result->remote_tip);
            vsl_bytes key{};
            if (result->probe_status || base_api().buffer_view(result->remote_tip, &key) || !matches(key))
                return false;
            result->state = VSL_PUBLISHED;
            return true;
        };
        if (confirmed()) return VSL_STATUS_OK;
        if (result->probe_status && result->probe_status != VSL_STATUS_NOT_FOUND) return result->probe_status;
        const vsl_revision_spec head{VSL_REV_HEAD, {}};
        vsl_revision* local{};
        if (auto s = resolve(repo, &head, &local)) return s;
        const bool current = matches(local->object.identity);
        release(local);
        if (!current) return VSL_STATUS_CONFLICT;
        base_api().buffer_release(result->remote_tip);
        result->remote_tip = nullptr;
        result->attempted = 1;
        result->state = VSL_COMMIT_UNKNOWN;
        result->push_status = guarded([&] { return repo->pin->publisher.push(repo->object.handle, &target); });
        if (confirmed()) return VSL_STATUS_OK;
        if (result->push_status == VSL_STATUS_CONFLICT || result->push_status == VSL_STATUS_PERMISSION) {
            result->state = VSL_COMMITTED_LOCAL;
            return result->push_status;
        }
        return VSL_STATUS_OUTCOME_UNKNOWN;
    });
}
}

const vsl_publish_api& vsl::abi::publish_api() noexcept {
    static constexpr vsl_publish_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_PUBLISH},
        add_publisher, open_remote, remote_head, publish
    };
    return table;
}

const vsl_transaction_api& vsl::abi::transaction_api() noexcept {
    static constexpr vsl_transaction_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_TRANSACTION},
        add_writer, begin, put, erase, move_file, commit, release_tx
    };
    return table;
}

const vsl_repository_api& vsl::abi::repository_api() noexcept {
    static constexpr vsl_repository_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_REPOSITORY},
        create, destroy, add, remove_provider, open_repo, release<vsl_repository>, caps, resolve,
        retain<vsl_revision>, release<vsl_revision>, identity, read_blob, retain<vsl_blob>,
        release<vsl_blob>, view, list, next, cursor_release
    };
    return table;
}
