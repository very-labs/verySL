extern "C" {
#include <lore.h>
}
#include <vsl/vsl_transaction.h>
#include <vsl/vsl_snapshot.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + ": " #x); } while (0)
namespace fs = std::filesystem;
struct Temp {
    fs::path root = fs::temp_directory_path() / ("vsl-lore-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { CHECK(fs::create_directory(root)); }
    ~Temp() { std::error_code ec; fs::remove_all(root, ec); }
};
struct Result {
    lore_partition_t id{};
    lore_branch_id_t branch{};
    lore_address_t address{};
    lore_hash_t hash{};
    uint64_t handle{};
    int error{}, completed{};
    static void receive(const lore_event_t* e, uint64_t p) noexcept {
        auto& r = *reinterpret_cast<Result*>(static_cast<uintptr_t>(p));
        switch (e->tag) {
        case LORE_EVENT_COMPLETE: ++r.completed; r.error |= e->complete.status; break;
        case LORE_EVENT_REPOSITORY_DATA: r.id = e->repository_data.id; r.branch = e->repository_data.default_branch; break;
        case LORE_EVENT_STORAGE_OPENED: r.handle = e->storage_opened.handle_id; break;
        case LORE_EVENT_REVISION_TREE_LOADED: r.handle = e->revision_tree_loaded.handle_id; break;
        case LORE_EVENT_STORAGE_PUT_ITEM_COMPLETE:
            r.address = e->storage_put_item_complete.address;
            r.error |= e->storage_put_item_complete.error.error_code;
            break;
        case LORE_EVENT_REVISION_TREE_COMMIT_COMPLETE: r.hash = e->revision_tree_commit_complete.revision_hash; break;
        case LORE_EVENT_REVISION_TREE_BATCH_COMPLETE: r.error |= e->revision_tree_batch_complete.error_code; break;
        default: break;
        }
    }
};
constexpr char payload[] = {'a', 0, 'b'};
lore_hash_t seed(vsl_string root) {
    lore_global_args_t g{};
    g.repository_path = {root.data, root.size};
    g.offline = g.local = g.sync_data = 1;
    auto call = [&](auto fn, const auto& args) {
        Result r;
        CHECK(!fn(&g, &args, {reinterpret_cast<uintptr_t>(&r), Result::receive}));
        CHECK(!r.error && r.completed == 1);
        return r;
    };
    lore_repository_create_args_t create{};
    create.use_shared_store = LORE_SHARED_STORE_MODE_DISABLED;
    call(lore_repository_create, create);
    auto info = call(lore_repository_info, lore_repository_info_args_t{});
    lore_storage_open_args_t open{};
    open.repository_path = g.repository_path;
    lore_store_t store{call(lore_storage_open, open).handle};
    lore_revision_tree_load_args_t load{};
    load.store = store;
    load.repository = info.id;
    lore_revision_tree_t tree{call(lore_revision_tree_load, load).handle};
    lore_revision_tree_metadata_set_entry_t meta{};
    meta.key = {"branch", 6};
    meta.value.tag = LORE_METADATA_TYPE_CONTEXT;
    meta.value.context = info.branch;
    lore_revision_tree_metadata_set_args_t set{};
    set.handle = tree;
    set.entries = {&meta, 1};
    call(lore_revision_tree_metadata_set, set);
    lore_storage_put_item_t item{};
    item.partition = info.id;
    item.data = {payload, sizeof payload};
    lore_storage_put_args_t put{store, {&item, 1}};
    lore_revision_tree_add_entry_t entries[3]{};
    entries[0].name = {"dir", 3};
    entries[1].entry_id = 1;
    entries[1].parent_node_id = UINT32_MAX;
    entries[1].name = {"file", 4};
    entries[1].kind = 1;
    entries[1].size = sizeof payload;
    entries[1].address = call(lore_storage_put, put).address;
    entries[2].entry_id = 2;
    entries[2].name = {"empty", 5};
    entries[2].kind = 1;
    lore_revision_tree_add_args_t add{};
    add.handle = tree;
    add.entries = {entries, 3};
    call(lore_revision_tree_add, add);
    lore_revision_tree_commit_args_t commit{};
    commit.handle = tree;
    auto key = call(lore_revision_tree_commit, commit).hash;
    lore_revision_tree_close_args_t close{};
    close.handle = tree;
    call(lore_revision_tree_close, close);
    lore_storage_close_args_t end{};
    end.handle = store;
    call(lore_storage_close, end);
    return key;
}
void transactions(const vsl_repository_api& api, vsl_registry* registry, vsl_string location, vsl_bytes base) {
    vsl_transaction_api w{};
    CHECK(!vsl_get_api(2, VSL_MODULE_TRANSACTION, sizeof w, &w));
    vsl_string provider{"lore", 4};
    vsl_repository* repo{};
    vsl_repo_options opt{sizeof opt, VSL_CAP_WRITE | VSL_CAP_ATOMIC | VSL_CAP_CONDITIONAL | VSL_CAP_MOVE, location, nullptr};
    opt.required |= VSL_CAP_PUBLISH;
    CHECK(api.open(registry, &provider, &opt, &repo) == VSL_STATUS_UNSUPPORTED && !repo);
    opt.required &= ~uint64_t(VSL_CAP_PUBLISH);
    CHECK(!api.open(registry, &provider, &opt, &repo));
    vsl_bytes empty{};
    vsl_string a{"dir/file", 8}, b{"empty", 5}, c{"new/raw", 7}, d{"changed", 7};
    vsl_transaction* tx{};
    auto begin = [&](vsl_bytes key, vsl_transaction** out) {
        auto s = w.begin(repo, &empty, &key, out);
        if (s) throw std::runtime_error("begin status " + std::to_string(s));
    };
    std::vector<uint8_t> bytes(2 * 1024 * 1024 + 7, 42);
    bytes[0] = 0;
    bytes.back() = 255;
    const vsl_bytes data{bytes.data(), bytes.size()};
    begin(base, &tx);
    CHECK(!w.put(tx, &a, &data));
    CHECK(!w.put(tx, &b, &empty));
    CHECK(!w.put(tx, &d, &data));
    vsl_commit_result first{};
    CHECK(!w.commit(tx, &first) && first.state == VSL_COMMITTED_LOCAL && first.revision.size == 32);
    std::array<uint8_t, 32> key{};
    std::memcpy(key.data(), first.revision.data, key.size());
    w.release(tx);
    vsl_bytes expected{key.data(), key.size()};
    vsl_revision_spec head{VSL_REV_HEAD, {}};
    vsl_revision* old{};
    CHECK(!api.resolve(repo, &head, &old));
    begin(expected, &tx);
    vsl_commit_result failed{};
    CHECK(w.commit(tx, &failed) == VSL_STATUS_ARGUMENT && failed.state == VSL_NOT_COMMITTED);
    w.release(tx);
    begin(expected, &tx);
    CHECK(!w.remove(tx, &a));
    CHECK(w.remove(tx, &c) == VSL_STATUS_NOT_FOUND);
    CHECK(w.commit(tx, &failed) == VSL_STATUS_ARGUMENT && failed.state == VSL_NOT_COMMITTED);
    w.release(tx);
    begin(expected, &tx);
    CHECK(!w.remove(tx, &a));
    w.release(tx);
    vsl_transaction* writers[2]{};
    uint8_t values[2]{1, 2};
    for (int i = 0; i < 2; ++i) {
        begin(expected, &writers[i]);
        CHECK(!w.move(writers[i], &a, &c));
        CHECK(!w.remove(writers[i], &b));
        const vsl_bytes value{&values[i], 1};
        CHECK(!w.put(writers[i], &d, &value));
    }
    vsl_commit_result result[2]{};
    vsl_status status[2]{};
    auto commit = [&](int i) { status[i] = w.commit(writers[i], &result[i]); };
    std::thread other(commit, 1);
    commit(0);
    other.join();
    const int win = status[0] == 0 ? 0 : 1;
    CHECK(!status[win] && status[1-win] == VSL_STATUS_CONFLICT);
    CHECK(result[win].state == VSL_COMMITTED_LOCAL && result[1-win].state == VSL_NOT_COMMITTED);
    CHECK(result[1-win].actual_tip.size == 32 && !std::memcmp(result[win].revision.data, result[1-win].actual_tip.data, 32));
    std::array<uint8_t, 32> tip{};
    std::memcpy(tip.data(), result[win].revision.data, tip.size());
    for (auto writer : writers) w.release(writer);
    auto verify = [&](vsl_revision* rev, vsl_string path, vsl_bytes value) {
        vsl_blob* blob{};
        vsl_bytes actual{};
        CHECK(!api.read(rev, &path, &blob));
        CHECK(!api.blob_view(blob, &actual) && actual.size == value.size);
        CHECK(!actual.size || !std::memcmp(actual.data, value.data, value.size));
        api.blob_release(blob);
    };
    verify(old, a, data);
    verify(old, b, empty);
    vsl_snapshot_api snapshots{};
    vsl_base_api buffers{};
    CHECK(!vsl_get_api(2, VSL_MODULE_SNAPSHOT, sizeof snapshots, &snapshots));
    CHECK(!vsl_get_api(2, VSL_MODULE_BASE, sizeof buffers, &buffers));
    vsl_snapshot_mount mount{sizeof mount, 0, old, {"pinned", 6}, 0, nullptr, 0, nullptr, 0};
    vsl_snapshot* snapshot{};
    CHECK(!snapshots.create(&mount, 1, &snapshot));
    vsl_buffer* saved{};
    CHECK(!snapshots.manifest(snapshot, &saved));
    snapshots.release(snapshot);
    api.revision_release(old);
    if (base.size) {
        api.close(repo);
        CHECK(!api.open(registry, &provider, &opt, &repo));
        vsl_revision_spec original{VSL_REV_KEY, expected};
        CHECK(!api.resolve(repo, &original, &old));
        verify(old, a, data);
        api.revision_release(old);
    }
    vsl_bytes manifest{};
    CHECK(!buffers.buffer_view(saved, &manifest));
    CHECK(!snapshots.replay(&manifest, &repo, 1, &snapshot));
    buffers.buffer_release(saved);
    vsl_string pinned{"pinned/dir/file", 15};
    vsl_blob* historical{};
    CHECK(!snapshots.read(snapshot, &pinned, &historical));
    snapshots.release(snapshot);
    vsl_bytes actual{};
    CHECK(!api.blob_view(historical, &actual) && actual.size == data.size);
    CHECK(!std::memcmp(actual.data, data.data, actual.size));
    api.blob_release(historical);
    vsl_revision* latest{};
    CHECK(!api.resolve(repo, &head, &latest));
    vsl_revision_identity id{};
    CHECK(!api.identity(latest, &id) && !std::memcmp(id.key.data, tip.data(), tip.size()));
    verify(latest, c, data);
    verify(latest, d, {&values[win], 1});
    vsl_blob* absent{};
    CHECK(api.read(latest, &a, &absent) == VSL_STATUS_NOT_FOUND);
    CHECK(api.read(latest, &b, &absent) == VSL_STATUS_NOT_FOUND);
    api.revision_release(latest);
    api.close(repo);
}

void run() {
    Temp temp;
    auto path = fs::canonical(temp.root).u8string();
    vsl_string root{reinterpret_cast<const char*>(path.data()), path.size()};
    auto hash = seed(root);
    vsl_repository_api api{};
    CHECK(!vsl_get_api(2, VSL_MODULE_REPOSITORY, sizeof api, &api));
    vsl_registry* registry{};
    CHECK(!api.registry_create(&registry));
    vsl_string name{"lore", 4};
    vsl_repo_options opt{sizeof opt, VSL_CAP_LIST, {":memory:", 8}, nullptr};
    vsl_repository* repo{};
    CHECK(!api.open(registry, &name, &opt, &repo));
    vsl_revision_spec head{VSL_REV_HEAD, {}};
    vsl_revision* rev{};
    CHECK(api.resolve(repo, &head, &rev) == VSL_STATUS_NOT_FOUND);
    api.close(repo);
    transactions(api, registry, opt.location, {});
    opt.location = root;
    CHECK(!api.open(registry, &name, &opt, &repo));
    CHECK(!api.resolve(repo, &head, &rev));
    vsl_revision_identity id{};
    CHECK(!api.identity(rev, &id) && id.repository.size == 16 && id.key.size == 32);
    CHECK(!std::memcmp(hash.data, id.key.data, 32));
    vsl_revision_spec key{VSL_REV_KEY, id.key};
    vsl_revision* fixed{};
    CHECK(!api.resolve(repo, &key, &fixed));
    api.revision_release(rev);
    api.close(repo);
    vsl_string file{"dir/file", 8}, empty{"empty", 5}, missing{"missing", 7};
    vsl_blob* blob{};
    vsl_bytes data{};
    CHECK(api.read(fixed, &missing, &blob) == VSL_STATUS_NOT_FOUND);
    CHECK(!api.read(fixed, &empty, &blob) && !api.blob_view(blob, &data) && !data.size);
    api.blob_release(blob);
    CHECK(!api.read(fixed, &file, &blob));
    vsl_file_cursor* cursor{};
    CHECK(!api.list(fixed, &cursor));
    api.revision_release(fixed);
    vsl_string entry{};
    uint32_t more{};
    for (auto expected : {"dir/file", "empty"}) {
        CHECK(!api.next(cursor, &entry, &more) && more && std::string_view(entry.data, entry.size) == expected);
    }
    CHECK(!api.next(cursor, &entry, &more) && !more);
    api.cursor_release(cursor);
    CHECK(!api.blob_view(blob, &data) && data.size == sizeof payload && !std::memcmp(data.data, payload, data.size));
    api.blob_release(blob);
    transactions(api, registry, root, {hash.data, sizeof hash.data});
    api.registry_release(registry);
}
}
int main() try {
    run();
    return lore_shutdown() != 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
