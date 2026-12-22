#include "provider_internal.hpp"
extern "C" {
#include <lore.h>
}

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <random>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
using namespace vsl::abi;
using Hash = lore_hash_t;
using NodeId = lore_node_id_t;
struct Node {
    NodeId id;
    uint32_t kind;
    uint16_t mode;
    uint64_t size;
    lore_address_t address;
};
using Files = std::map<std::string, Node, std::less<>>;

template<class T> bool equal(const T& a, const T& b = {}) {
    return !std::memcmp(a.data, b.data, sizeof a.data);
}
lore_string_t text(std::string_view s) { return {s.data(), s.size()}; }
void VSL_CALL noop(void*) noexcept {}
template<class T> void VSL_CALL drop(void* p) noexcept { delete static_cast<T*>(p); }

struct Result {
    uint64_t handle{}, size = UINT64_MAX;
    lore_partition_t partition{};
    lore_branch_id_t branch{};
    Hash hash{}, tip{};
    NodeId node{};
    lore_address_t address{};
    int error{}, completed{}, items{};
    int location = -1, locations{};
    uint64_t records{};
    vsl_status status = VSL_STATUS_OK;
    std::vector<std::pair<std::string, Node>> children;

    void fail(int code) { if (!error) error = code; }
    static void receive(const lore_event_t* e, uint64_t user) noexcept {
        auto& r = *reinterpret_cast<Result*>(static_cast<uintptr_t>(user));
        switch (e->tag) {
        case LORE_EVENT_COMPLETE: ++r.completed; r.fail(e->complete.status); break;
        case LORE_EVENT_REPOSITORY_DATA:
            r.partition = e->repository_data.id;
            r.branch = e->repository_data.default_branch;
            break;
        case LORE_EVENT_STORAGE_OPENED: r.handle = e->storage_opened.handle_id; break;
        case LORE_EVENT_REVISION_TREE_LOADED: r.handle = e->revision_tree_loaded.handle_id; break;
        case LORE_EVENT_REVISION_GRAPH_REVISION:
            ++r.items;
            r.location = e->revision_graph_revision.location;
            r.hash = e->revision_graph_revision.revision_hash;
            r.branch = e->revision_graph_revision.branch;
            break;
        case LORE_EVENT_REVISION_GRAPH_LOCATION_COMPLETE:
            ++r.locations;
            r.records = e->revision_graph_location_complete.records;
            if (r.location != -1 && r.location != e->revision_graph_location_complete.location)
                r.status = VSL_STATUS_INVALID_DATA;
            r.location = e->revision_graph_location_complete.location;
            r.fail(e->revision_graph_location_complete.error.error_code);
            break;
        case LORE_EVENT_REVISION_GRAPH_BRANCH_PUSHED:
            ++r.items;
            r.branch = e->revision_graph_branch_pushed.branch;
            r.hash = e->revision_graph_branch_pushed.revision_hash;
            r.tip = e->revision_graph_branch_pushed.remote_latest;
            break;
        case LORE_EVENT_REVISION_TREE_LIST_CHILDREN_BEGIN:
            ++r.items;
            r.fail(e->revision_tree_list_children_begin.error_code);
            r.partition = e->revision_tree_list_children_begin.repository;
            r.hash = e->revision_tree_list_children_begin.revision;
            break;
        case LORE_EVENT_REVISION_TREE_CHILD: {
            const auto& c = e->revision_tree_child;
            r.fail(c.error_code);
            if (r.error || r.status || c.staged_action == 3) break;
            r.status = guarded([&] {
                if (!c.name.length || !c.name.string || c.kind > 2) return VSL_STATUS_INVALID_DATA;
                std::string name(c.name.string, c.name.length);
                if (name == "." || name == ".." || name.find_first_of("/\\\0", 0, 3) != std::string::npos)
                    return VSL_STATUS_INVALID_DATA;
                r.children.emplace_back(std::move(name), Node{c.node_id, c.kind, c.mode, c.size, c.address});
                return VSL_STATUS_OK;
            });
            break;
        }
        case LORE_EVENT_STORAGE_PUT_ITEM_COMPLETE:
            ++r.items;
            r.address = e->storage_put_item_complete.address;
            r.fail(e->storage_put_item_complete.error.error_code);
            break;
        case LORE_EVENT_REVISION_TREE_BATCH_COMPLETE: r.fail(e->revision_tree_batch_complete.error_code); break;
        case LORE_EVENT_REVISION_TREE_METADATA_SET_COMPLETE:
            ++r.items; r.fail(e->revision_tree_metadata_set_complete.error_code); break;
        case LORE_EVENT_REVISION_TREE_ADD_COMPLETE:
            ++r.items; r.node = e->revision_tree_add_complete.node_id;
            r.fail(e->revision_tree_add_complete.error_code); break;
        case LORE_EVENT_REVISION_TREE_DELETE_COMPLETE:
            ++r.items; r.fail(e->revision_tree_delete_complete.error_code); break;
        case LORE_EVENT_REVISION_TREE_MODIFY_COMPLETE:
            ++r.items; r.fail(e->revision_tree_modify_complete.error_code); break;
        case LORE_EVENT_REVISION_TREE_MOVE_COMPLETE:
            ++r.items; r.fail(e->revision_tree_move_complete.error_code); break;
        case LORE_EVENT_REVISION_TREE_COMMIT_COMPLETE:
            ++r.items;
            r.hash = e->revision_tree_commit_complete.revision_hash;
            r.tip = e->revision_tree_commit_complete.new_tip_hash;
            r.fail(e->revision_tree_commit_complete.error_code);
            break;
        case LORE_EVENT_STORAGE_GET_HEADER: r.size = e->storage_get_header.size_content; break;
        case LORE_EVENT_STORAGE_GET_ITEM_COMPLETE:
            ++r.items;
            r.fail(e->storage_get_item_complete.error.error_code);
            break;
        default: break;
        }
    }
};

struct Store {
    std::string path, identity;
    lore_global_args_t globals{};
    lore_store_t handle{};
    lore_store_t peer{};
    lore_partition_t partition{};
    lore_branch_id_t branch{};

    std::shared_mutex& gate() const {
        static std::shared_mutex gates[256];
        return gates[partition.data[0]];
    }
    template<class F, class A> Result call(F fn, const A& args, const lore_global_args_t* scope = nullptr) const {
        Result r;
        r.fail(fn(scope ? scope : &globals, &args, {reinterpret_cast<uintptr_t>(&r), Result::receive}));
        if (r.completed != 1) r.status = VSL_STATUS_INTERNAL;
        if (!r.status && r.error) {
            switch (r.error) {
            case LORE_ERROR_CODE_REVISION_NOT_FOUND:
            case LORE_ERROR_CODE_BRANCH_NOT_FOUND:
            case LORE_ERROR_CODE_NOT_FOUND: r.status = VSL_STATUS_NOT_FOUND; break;
            case LORE_ERROR_CODE_BRANCH_ADVANCED:
            case LORE_ERROR_CODE_DIVERGENT:
            case LORE_ERROR_CODE_CONFLICT: r.status = VSL_STATUS_CONFLICT; break;
            case LORE_ERROR_CODE_NOT_AUTHENTICATED:
            case LORE_ERROR_CODE_NOT_AUTHORIZED:
            case LORE_ERROR_CODE_MISSING_IDENTITY:
            case LORE_ERROR_CODE_WRITE_REQUIRED: r.status = VSL_STATUS_PERMISSION; break;
            case LORE_ERROR_CODE_NO_REMOTE:
            case LORE_ERROR_CODE_DISCONNECTED:
            case LORE_ERROR_CODE_NOT_CONNECTED:
            case LORE_ERROR_CODE_MAINTENANCE:
            case LORE_ERROR_CODE_SLOW_DOWN:
            case LORE_ERROR_CODE_SERVICE_UNAVAILABLE:
            case LORE_ERROR_CODE_ADDRESS_NOT_FOUND: r.status = VSL_STATUS_OFFLINE; break;
            case LORE_ERROR_CODE_CANCELLED: r.status = VSL_STATUS_CANCELLED; break;
            case LORE_ERROR_CODE_INVALID_ARGUMENTS: r.status = VSL_STATUS_ARGUMENT; break;
            default: r.status = VSL_STATUS_INTERNAL;
            }
        }
        return r;
    }
    ~Store() {
        lore_storage_close_args_t args{};
        if (peer.handle_id) {
            args.handle = peer;
            call(lore_storage_close, args);
        }
        if (!handle.handle_id) return;
        args.handle = handle;
        call(lore_storage_close, args);
    }
};

struct Tree {
    Store& store;
    lore_revision_tree_t handle{};
    vsl_status load(Hash hash) {
        lore_revision_tree_load_args_t args{};
        args.store = store.handle;
        args.repository = store.partition;
        args.revision_hash = hash;
        auto result = store.call(lore_revision_tree_load, args);
        handle.handle_id = result.handle;
        if (result.status) return result.status;
        return result.handle ? VSL_STATUS_OK : VSL_STATUS_INTERNAL;
    }
    ~Tree() {
        if (!handle.handle_id) return;
        lore_revision_tree_close_args_t args{};
        args.handle = handle;
        store.call(lore_revision_tree_close, args);
    }
};

struct Snapshot {
    Store* store{};
    Hash hash{};
    Files files;
    vsl_status scan(Tree& tree) {
        std::vector<std::pair<std::string, NodeId>> pending{{"", 0}};
        while (!pending.empty()) {
            auto [prefix, parent] = std::move(pending.back());
            pending.pop_back();
            lore_revision_tree_list_children_args_t args{};
            args.handle = tree.handle;
            args.parent_node_id = parent;
            auto r = store->call(lore_revision_tree_list_children, args);
            if (r.status) return r.status == VSL_STATUS_NOT_FOUND ? VSL_STATUS_OFFLINE : r.status;
            if (r.items != 1 || !equal(r.hash, hash) || !equal(r.partition, store->partition))
                return VSL_STATUS_INVALID_DATA;
            for (auto& [name, node] : r.children) {
                auto path = prefix + name;
                if (!files.emplace(path, node).second) return VSL_STATUS_INVALID_DATA;
                if (!node.kind) pending.emplace_back(path + "/", node.id);
            }
        }
        return VSL_STATUS_OK;
    }
};

vsl_status VSL_CALL open_bound(void*, const vsl_repo_options* options, const vsl_remote_options* remote,
                               vsl_provider_object* out) {
    if (options->pack || !options->location.size) return VSL_STATUS_ARGUMENT;
    const std::string_view loc(options->location.data, options->location.size);
    auto s = std::make_unique<Store>();
    auto& g = s->globals;
    g.local = g.offline = g.sync_data = 1;
    lore_storage_open_args_t args{};
    if (loc == ":memory:") {
        if (remote) return VSL_STATUS_UNSUPPORTED;
        args.in_memory = 1;
        std::random_device random;
        for (auto& byte : s->partition.data) byte = static_cast<uint8_t>(random());
        s->branch.data[0] = 1;
    } else {
        namespace fs = std::filesystem;
        std::error_code ec;
        auto root = fs::canonical(std::u8string(loc.begin(), loc.end()), ec);
        if (ec) return ec == std::errc::no_such_file_or_directory ? VSL_STATUS_NOT_FOUND : VSL_STATUS_OFFLINE;
        if (!fs::is_directory(root / ".lore", ec)) return VSL_STATUS_INVALID_DATA;
        auto utf8 = root.u8string();
        s->path.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        g.repository_path = args.repository_path = text(s->path);
        auto info = s->call(lore_repository_info, lore_repository_info_args_t{});
        if (info.status) return info.status;
        s->partition = info.partition;
        s->branch = info.branch;
    }
    if (equal(s->partition) || equal(s->branch)) return VSL_STATUS_INVALID_DATA;
    if (remote && remote->identity.size) {
        s->identity.assign(remote->identity.data, remote->identity.size);
        g.identity = text(s->identity);
    }
    // A remote-bound tree can consult the peer for commit identity even with local-only flags.
    auto local = s->call(lore_storage_open, args);
    s->handle.handle_id = local.handle;
    if (local.status) return local.status;
    if (!local.handle) return VSL_STATUS_INTERNAL;
    if (remote) {
        auto scope = g;
        scope.local = scope.offline = 0;
        args.has_remote_config = 1;
        args.remote_config.remote_url = {remote->endpoint.data, remote->endpoint.size};
        auto result = s->call(lore_storage_open, args, &scope);
        s->peer.handle_id = result.handle;
        if (result.status) return result.status;
        if (!result.handle) return VSL_STATUS_INTERNAL;
    }
    out->identity = {s->partition.data, sizeof s->partition.data};
    out->handle = s.release();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL open_store(void* user, const vsl_repo_options* options, vsl_provider_object* out) {
    return open_bound(user, options, nullptr, out);
}

vsl_status head_of(Store& s, bool remote, Hash& key) {
    lore_revision_graph_revision_resolve_args_t args{};
    args.store = remote ? s.peer : s.handle;
    args.repository = s.partition;
    args.revision.branch = s.branch;
    auto scope = s.globals;
    if (remote) {
        scope.local = scope.offline = 0;
        scope.remote = 1;
    }
    auto r = s.call(lore_revision_graph_revision_resolve, args, &scope);
    if (r.status && r.status != VSL_STATUS_NOT_FOUND) return r.status;
    if (r.locations != 1 || r.location != (remote ? LORE_BRANCH_LOCATION_REMOTE : LORE_BRANCH_LOCATION_LOCAL) ||
        r.records != static_cast<uint64_t>(r.items)) return VSL_STATUS_INVALID_DATA;
    if (!r.items) return VSL_STATUS_NOT_FOUND;
    if (r.status || r.items != 1 || equal(r.hash)) return VSL_STATUS_INVALID_DATA;
    key = r.hash;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL remote_head(void* repo, vsl_buffer** out) {
    Hash key{};
    if (auto s = head_of(*static_cast<Store*>(repo), true, key)) return s;
    const vsl_bytes data{key.data, sizeof key.data};
    return base_api().buffer_copy(&data, out);
}

vsl_status VSL_CALL push(void* repo, const vsl_bytes* expected) {
    auto& s = *static_cast<Store*>(repo);
    std::unique_lock lock(s.gate());
    Hash local{};
    if (auto status = head_of(s, false, local)) return status;
    if (expected->size != sizeof local.data || std::memcmp(expected->data, local.data, sizeof local.data))
        return VSL_STATUS_CONFLICT;
    auto scope = s.globals;
    scope.local = scope.offline = 0;
    lore_revision_graph_branch_push_args_t args{};
    args.store = s.peer;
    args.repository = s.partition;
    args.branch = s.branch;
    auto r = s.call(lore_revision_graph_branch_push, args, &scope);
    if (r.status) return r.status;
    if (r.items != 1 || !equal(r.branch, s.branch) || !equal(r.hash, local) || !equal(r.tip, local))
        return VSL_STATUS_OUTCOME_UNKNOWN;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL resolve(void* repo, const vsl_revision_spec* spec, vsl_provider_object* out) {
    auto& s = *static_cast<Store*>(repo);
    lore_revision_graph_revision_resolve_args_t args{};
    args.store = s.handle;
    args.repository = s.partition;
    if (spec->kind == VSL_REV_KEY) {
        auto& hash = args.revision.hash;
        if (spec->value.size != sizeof hash.data) return VSL_STATUS_ARGUMENT;
        std::memcpy(hash.data, spec->value.data, sizeof hash.data);
        if (equal(hash)) return VSL_STATUS_ARGUMENT;
    } else {
        if (spec->value.size) return VSL_STATUS_UNSUPPORTED;
        args.revision.branch = s.branch;
    }
    auto result = s.call(lore_revision_graph_revision_resolve, args);
    if (result.status) return result.status;
    if (!result.items) return VSL_STATUS_NOT_FOUND;
    if (result.items != 1 || equal(result.hash)) return VSL_STATUS_INVALID_DATA;
    auto snapshot = std::make_unique<Snapshot>();
    snapshot->store = &s;
    snapshot->hash = result.hash;
    Tree tree{s};
    if (auto status = tree.load(result.hash)) return status == VSL_STATUS_NOT_FOUND ? VSL_STATUS_OFFLINE : status;
    if (auto status = snapshot->scan(tree)) return status;
    out->identity = {snapshot->hash.data, sizeof snapshot->hash.data};
    out->handle = snapshot.release();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL read_blob(void* handle, const vsl_string* path, vsl_blob_lease* out) {
    const auto& rev = *static_cast<Snapshot*>(handle);
    const std::string_view key(path->data, path->size);
    auto it = rev.files.find(key);
    if (it == rev.files.end()) {
        for (size_t i = key.find('/'); i != key.npos; i = key.find('/', i + 1)) {
            auto parent = rev.files.find(key.substr(0, i));
            if (parent != rev.files.end() && parent->second.kind == 2) return VSL_STATUS_UNSUPPORTED;
        }
        return VSL_STATUS_NOT_FOUND;
    }
    const auto& node = it->second;
    if (node.kind != 1) return node.kind ? VSL_STATUS_UNSUPPORTED : VSL_STATUS_TYPE;
    if (node.size > UINT32_MAX) return VSL_STATUS_RANGE;
    auto data = std::make_unique<std::vector<uint8_t>>(static_cast<size_t>(node.size));
    lore_storage_get_item_t item{};
    item.partition = rev.store->partition;
    item.address = node.address;
    item.data_out = {data->data(), data->size()};
    lore_storage_get_args_t args{rev.store->handle, {&item, 1}};
    auto r = rev.store->call(lore_storage_get, args);
    if (r.status) return r.status == VSL_STATUS_NOT_FOUND ? VSL_STATUS_OFFLINE : r.status;
    if (r.items != 1 || r.size != node.size) return VSL_STATUS_INVALID_DATA;
    out->bytes = {data->data(), data->size()};
    out->release = drop<std::vector<uint8_t>>;
    out->user = data.release();
    return VSL_STATUS_OK;
}

vsl_status one(const Result& r) {
    if (r.status) return r.status;
    return r.items == 1 ? VSL_STATUS_OK : VSL_STATUS_INTERNAL;
}

bool safe_path(std::string_view path) {
    if (path.find('\\') != path.npos) return false;
    for (;;) {
        auto sep = path.find('/');
        auto part = path.substr(0, sep);
        if (part.empty() || part == "." || part == "..") return false;
        if (sep == path.npos) return true;
        path.remove_prefix(sep + 1);
    }
}

struct Batch {
    Tree tree;
    Snapshot base;
    Hash result{};
    bool changed = false;
    explicit Batch(Store& store) : tree{store}, base{&store, {}, {}} {}

    vsl_status add(std::string_view name, NodeId parent, Node& node) {
        lore_revision_tree_add_entry_t entry{};
        entry.name = text(name);
        entry.parent_node_id = parent;
        entry.kind = node.kind;
        entry.size = node.size;
        entry.address = node.address;
        lore_revision_tree_add_args_t args{};
        args.handle = tree.handle;
        args.entries = {&entry, 1};
        auto r = tree.store.call(lore_revision_tree_add, args);
        if (auto s = one(r)) return s;
        node.id = r.node;
        return VSL_STATUS_OK;
    }
    vsl_status parent(std::string_view path, NodeId& id, std::string_view& name) {
        size_t start = 0;
        for (;;) {
            auto slash = path.find('/', start);
            if (slash == path.npos) {
                name = path.substr(start);
                return VSL_STATUS_OK;
            }
            auto [it, inserted] = base.files.try_emplace(std::string(path.substr(0, slash)), Node{});
            auto& node = it->second;
            if (node.kind) return VSL_STATUS_TYPE;
            if (inserted) {
                if (auto s = add(path.substr(start, slash - start), id, node)) return s;
            }
            id = node.id;
            start = slash + 1;
        }
    }
};

vsl_status VSL_CALL begin_batch(void* repo, const vsl_bytes* branch, const vsl_bytes* expected, void** out) {
    if (branch->size) return VSL_STATUS_UNSUPPORTED;
    auto& store = *static_cast<Store*>(repo);
    auto batch = std::make_unique<Batch>(store);
    auto& hash = batch->base.hash;
    if (expected->size) {
        if (expected->size != sizeof hash.data) return VSL_STATUS_ARGUMENT;
        std::memcpy(hash.data, expected->data, sizeof hash.data);
        if (equal(hash)) return VSL_STATUS_ARGUMENT;
        lore_revision_graph_revision_resolve_args_t query{};
        query.store = store.handle;
        query.repository = store.partition;
        query.revision.hash = hash;
        auto r = store.call(lore_revision_graph_revision_resolve, query);
        if (r.status) return r.status;
        if (!r.items) return VSL_STATUS_NOT_FOUND;
        if (r.items != 1 || !equal(hash, r.hash) || !equal(r.branch, store.branch)) return VSL_STATUS_ARGUMENT;
    }
    if (auto s = batch->tree.load(hash)) return s;
    if (expected->size) {
        if (auto s = batch->base.scan(batch->tree)) return s;
    } else {
        lore_revision_tree_metadata_set_entry_t entry{};
        entry.key = text("branch");
        entry.value.tag = LORE_METADATA_TYPE_CONTEXT;
        entry.value.context = store.branch;
        lore_revision_tree_metadata_set_args_t args{};
        args.handle = batch->tree.handle;
        args.entries = {&entry, 1};
        if (auto s = one(store.call(lore_revision_tree_metadata_set, args))) return s;
    }
    *out = batch.release();
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL put_file(void* tx, const vsl_string* file, const vsl_bytes* data) {
    auto& b = *static_cast<Batch*>(tx);
    const std::string_view path(file->data, file->size);
    if (!safe_path(path)) return VSL_STATUS_ARGUMENT;
    if (data->size > UINT32_MAX) return VSL_STATUS_RANGE;
    auto it = b.base.files.find(path);
    if (it != b.base.files.end() && it->second.kind != 1) return VSL_STATUS_TYPE;
    lore_storage_put_item_t item{};
    item.partition = b.tree.store.partition;
    item.data = {data->data, data->size};
    lore_storage_put_args_t put{b.tree.store.handle, {&item, 1}};
    auto r = b.tree.store.call(lore_storage_put, put);
    if (auto s = one(r)) return s;
    if (it == b.base.files.end()) {
        NodeId parent{};
        std::string_view name;
        if (auto s = b.parent(path, parent, name)) return s;
        Node node{0, 1, 0, data->size, r.address};
        if (auto s = b.add(name, parent, node)) return s;
        b.base.files.emplace(path, node);
    } else {
        auto& node = it->second;
        if (node.size == data->size && equal(node.address.hash, r.address.hash)) return VSL_STATUS_OK;
        lore_revision_tree_modify_entry_t entry{};
        entry.node_id = node.id;
        entry.mode = node.mode;
        entry.size = data->size;
        entry.address = r.address;
        lore_revision_tree_modify_args_t args{};
        args.handle = b.tree.handle;
        args.entries = {&entry, 1};
        if (auto s = one(b.tree.store.call(lore_revision_tree_modify, args))) return s;
        node.size = data->size;
        node.address = r.address;
    }
    b.changed = true;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL remove_file(void* tx, const vsl_string* file) {
    auto& b = *static_cast<Batch*>(tx);
    const std::string_view path(file->data, file->size);
    if (!safe_path(path)) return VSL_STATUS_ARGUMENT;
    auto it = b.base.files.find(path);
    if (it == b.base.files.end()) return VSL_STATUS_NOT_FOUND;
    if (it->second.kind != 1) return VSL_STATUS_TYPE;
    lore_revision_tree_delete_entry_t entry{};
    entry.node_id = it->second.id;
    lore_revision_tree_delete_args_t args{};
    args.handle = b.tree.handle;
    args.entries = {&entry, 1};
    if (auto s = one(b.tree.store.call(lore_revision_tree_delete, args))) return s;
    b.base.files.erase(it);
    b.changed = true;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL move_file(void* tx, const vsl_string* from, const vsl_string* to) {
    auto& b = *static_cast<Batch*>(tx);
    const std::string_view src(from->data, from->size), dst(to->data, to->size);
    if (!safe_path(src) || !safe_path(dst)) return VSL_STATUS_ARGUMENT;
    auto it = b.base.files.find(src);
    if (it == b.base.files.end()) return VSL_STATUS_NOT_FOUND;
    if (it->second.kind != 1) return VSL_STATUS_TYPE;
    if (b.base.files.contains(dst)) return VSL_STATUS_CONFLICT;
    lore_revision_tree_move_entry_t entry{};
    entry.node_id = it->second.id;
    std::string_view name;
    if (auto s = b.parent(dst, entry.destination_parent_id, name)) return s;
    entry.dst_name = text(name);
    lore_revision_tree_move_args_t args{};
    args.handle = b.tree.handle;
    args.entries = {&entry, 1};
    if (auto s = one(b.tree.store.call(lore_revision_tree_move, args))) return s;
    b.base.files.emplace(dst, it->second);
    b.base.files.erase(it);
    b.changed = true;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL commit_batch(void* tx, vsl_commit_result* out) {
    auto& b = *static_cast<Batch*>(tx);
    if (!b.changed) {
        out->state = VSL_NOT_COMMITTED;
        return VSL_STATUS_ARGUMENT;
    }
    lore_revision_tree_commit_args_t args{};
    args.handle = b.tree.handle;
    std::shared_lock lock(b.tree.store.gate());
    auto r = b.tree.store.call(lore_revision_tree_commit, args);
    if (r.items != 1 || r.completed != 1) return VSL_STATUS_OUTCOME_UNKNOWN;
    if (r.status && !equal(r.tip)) {
        b.result = r.tip;
        out->state = VSL_NOT_COMMITTED;
        out->actual_tip = {b.result.data, sizeof b.result.data};
        return VSL_STATUS_CONFLICT;
    }
    if (r.status || equal(r.hash)) return VSL_STATUS_OUTCOME_UNKNOWN;
    b.result = r.hash;
    out->state = VSL_COMMITTED_LOCAL;
    out->revision = {b.result.data, sizeof b.result.data};
    return VSL_STATUS_OK;
}

struct Cursor { Files::const_iterator it, end; };
vsl_status VSL_CALL list(void* handle, void** out) {
    const auto& files = static_cast<Snapshot*>(handle)->files;
    *out = new Cursor{files.begin(), files.end()};
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL next(void* handle, vsl_string* path, uint32_t* more) {
    auto& c = *static_cast<Cursor*>(handle);
    while (c.it != c.end && c.it->second.kind != 1) ++c.it;
    *more = c.it != c.end;
    if (*more) *path = slice((c.it++)->first);
    return VSL_STATUS_OK;
}
}

const vsl_provider& vsl::abi::lore_provider() noexcept {
    static constexpr vsl_provider provider = {
        sizeof(provider), VSL_PROVIDER_ABI, {"lore", 4}, VSL_CAP_READ | VSL_CAP_HEAD | VSL_CAP_LIST |
            VSL_CAP_WRITE | VSL_CAP_ATOMIC | VSL_CAP_CONDITIONAL | VSL_CAP_MOVE | VSL_CAP_PUBLISH,
        nullptr, noop, noop, open_store, drop<Store>, resolve, drop<Snapshot>, read_blob,
        list, next, drop<Cursor>
    };
    return provider;
}

const vsl_writer& vsl::abi::lore_writer() noexcept {
    static constexpr vsl_writer writer = {
        sizeof(writer), begin_batch, put_file, remove_file, move_file, commit_batch, drop<Batch>
    };
    return writer;
}

const vsl_publisher& vsl::abi::lore_publisher() noexcept {
    static constexpr vsl_publisher publisher = {sizeof(publisher), open_bound, remote_head, push};
    return publisher;
}
