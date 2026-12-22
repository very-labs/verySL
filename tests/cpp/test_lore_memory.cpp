extern "C" {
#include <lore.h>
}

#include <vsl/vsl_base.h>
#include <vsl/vsl_c.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {
const lore_global_args_t globals{};
const lore_partition_t repo{{1}};
const lore_branch_id_t branch{{2}};
using Tree = lore_revision_tree_t;
using Hash = lore_hash_t;

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

bool same(Hash a, Hash b) { return std::memcmp(a.data, b.data, sizeof a.data) == 0; }
lore_string_t text(std::string_view s) { return {s.data(), s.size()}; }

struct Result {
    uint64_t handle{};
    lore_node_id_t node{};
    lore_address_t address{};
    uint64_t size{UINT64_MAX};
    Hash revision{}, tip{};
    int status = -1, error = 0, items = 0, completed = 0;
    char message[512]{};

    static void receive(const lore_event_t* e, uint64_t user) noexcept {
        auto& r = *reinterpret_cast<Result*>(static_cast<uintptr_t>(user));
        switch (e->tag) {
        case LORE_EVENT_COMPLETE: {
            ++r.completed;
            r.status = e->complete.status;
            auto m = e->complete.error.message;
            if (m.length) std::snprintf(r.message, sizeof r.message, "%.*s", static_cast<int>(m.length), m.string);
            break;
        }
        case LORE_EVENT_STORAGE_OPENED: r.handle = e->storage_opened.handle_id; break;
        case LORE_EVENT_REVISION_TREE_LOADED: r.handle = e->revision_tree_loaded.handle_id; break;
        case LORE_EVENT_STORAGE_PUT_ITEM_COMPLETE:
            r.address = e->storage_put_item_complete.address;
            r.error |= e->storage_put_item_complete.error.error_code;
            ++r.items;
            break;
        case LORE_EVENT_STORAGE_GET_HEADER: r.size = e->storage_get_header.size_content; break;
        case LORE_EVENT_STORAGE_GET_ITEM_COMPLETE:
            r.error |= e->storage_get_item_complete.error.error_code;
            ++r.items;
            break;
        case LORE_EVENT_REVISION_TREE_ADD_COMPLETE:
            r.error |= e->revision_tree_add_complete.error_code;
            ++r.items;
            break;
        case LORE_EVENT_REVISION_TREE_MODIFY_COMPLETE:
            r.error |= e->revision_tree_modify_complete.error_code;
            ++r.items;
            break;
        case LORE_EVENT_REVISION_TREE_BATCH_COMPLETE: r.error |= e->revision_tree_batch_complete.error_code; break;
        case LORE_EVENT_REVISION_TREE_RESOLVE_PATH_COMPLETE:
            r.node = e->revision_tree_resolve_path_complete.node_id;
            r.error |= e->revision_tree_resolve_path_complete.error_code;
            break;
        case LORE_EVENT_REVISION_TREE_NODE_INFO:
            r.address = e->revision_tree_node_info.address;
            r.size = e->revision_tree_node_info.size;
            break;
        case LORE_EVENT_REVISION_TREE_COMMIT_COMPLETE:
            r.revision = e->revision_tree_commit_complete.revision_hash;
            r.tip = e->revision_tree_commit_complete.new_tip_hash;
            r.error |= e->revision_tree_commit_complete.error_code;
            ++r.items;
            break;
        case LORE_EVENT_REVISION_GRAPH_REVISION: r.revision = e->revision_graph_revision.revision_hash; break;
        default: break;
        }
    }
    lore_event_callback_config_t callback() { return {reinterpret_cast<uintptr_t>(this), receive}; }
};

template<class F, class Args>
Result invoke(F fn, const Args& args, const char* what) {
    Result r;
    int code = fn(&globals, &args, r.callback());
    if (code || r.completed != 1 || r.status || r.error)
        throw std::runtime_error(std::string(what) + " " + std::to_string(code) + ": " + r.message);
    return r;
}

Tree load(lore_store_t store, Hash base) {
    lore_revision_tree_load_args_t a{};
    a.store = store;
    a.repository = repo;
    a.revision_hash = base;
    return {invoke(lore_revision_tree_load, a, "load").handle};
}

void close_tree(Tree tree) {
    lore_revision_tree_close_args_t a{};
    a.handle = tree;
    invoke(lore_revision_tree_close, a, "close tree");
}

Hash head(lore_store_t store) {
    lore_revision_graph_revision_resolve_args_t a{};
    a.store = store;
    a.repository = repo;
    a.revision.branch = branch;
    return invoke(lore_revision_graph_revision_resolve, a, "resolve HEAD").revision;
}

lore_address_t put(lore_store_t store, std::string_view data) {
    lore_storage_put_item_t item{};
    item.partition = repo;
    item.data = {data.data(), data.size()};
    lore_storage_put_args_t a{store, {&item, 1}};
    auto result = invoke(lore_storage_put, a, "put");
    check(result.items == 1, "missing PUT result");
    return result.address;
}

lore_node_id_t resolve(Tree tree, const char* path) {
    lore_revision_tree_resolve_path_args_t a{};
    a.handle = tree;
    a.path = text(path);
    return invoke(lore_revision_tree_resolve_path, a, "resolve path").node;
}

void verify(lore_store_t store, Tree tree, const char* name, std::string_view expected) {
    lore_revision_tree_node_info_args_t info{};
    info.handle = tree;
    info.node_id = resolve(tree, name);
    auto node = invoke(lore_revision_tree_node_info, info, "node info");
    check(node.size == expected.size(), "unexpected size");
    std::string bytes(expected.size(), '\x7f');
    lore_storage_get_item_t item{};
    item.partition = repo;
    item.address = node.address;
    item.data_out = {bytes.data(), bytes.size()};
    lore_storage_get_args_t a{store, {&item, 1}};
    auto result = invoke(lore_storage_get, a, "get");
    check(result.items == 1 && result.size == node.size && bytes == expected, "read mismatch");
    if (expected.starts_with("VSLB")) {
        auto* view = vsl_view_open(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                                   VSL_VIEW_FLAG_VERIFY, nullptr);
        check(view && vsl_view_is_verified(view) && vsl_view_root_count(view) == 1, "VSLB view");
        vsl_view_close(view);
    }
}

void modify(lore_store_t store, Tree tree, std::string_view value) {
    lore_revision_tree_modify_entry_t edit{};
    edit.node_id = resolve(tree, "data.bin");
    edit.address = put(store, value);
    edit.size = value.size();
    lore_revision_tree_modify_args_t a{};
    a.handle = tree;
    a.entries = {&edit, 1};
    check(invoke(lore_revision_tree_modify, a, "modify").items == 1, "missing modify result");
}

void run() {
    lore_storage_open_args_t open{};
    open.in_memory = 1;
    lore_store_t store{invoke(lore_storage_open, open, "open").handle};
    auto initial = load(store, {});
    lore_revision_tree_metadata_set_entry_t key{};
    key.key = text("branch");
    key.value.tag = LORE_METADATA_TYPE_CONTEXT;
    key.value.context = branch;
    lore_revision_tree_metadata_set_args_t meta{};
    meta.handle = initial;
    meta.entries = {&key, 1};
    invoke(lore_revision_tree_metadata_set, meta, "branch");
    const std::string_view other("Value = 7\n");
    auto* model = vsl_model_parse_text(other.data(), other.size(), nullptr);
    check(model != nullptr, "parse");
    auto encoded = vsl_model_encode_vslb(model, 9);
    vsl_model_destroy(model);
    check(encoded.data && encoded.len, "encode VSLB");
    const std::string original(reinterpret_cast<const char*>(encoded.data), encoded.len);
    vsl_free_buf(encoded);
    check(original.starts_with("VSLB"), "VSLB magic");
    lore_revision_tree_add_entry_t files[2]{};
    for (int i = 0; i < 2; ++i) {
        auto bytes = i ? other : std::string_view(original);
        files[i].entry_id = i + 1;
        files[i].kind = 1;
        files[i].name = text(i ? "other.vsl" : "data.bin");
        files[i].size = bytes.size();
        files[i].address = put(store, bytes);
    }
    lore_revision_tree_add_args_t add{};
    add.handle = initial;
    add.entries = {files, 2};
    check(invoke(lore_revision_tree_add, add, "add").items == 2, "missing add results");
    lore_revision_tree_commit_args_t commit{};
    commit.handle = initial;
    auto base = invoke(lore_revision_tree_commit, commit, "first commit").revision;
    check(!same(base, {}) && same(head(store), base), "first HEAD");
    close_tree(initial);
    auto aborted = load(store, base);
    modify(store, aborted, "discarded");
    verify(store, aborted, "data.bin", "discarded");
    close_tree(aborted);
    check(same(head(store), base), "aborted tree published");
    auto history = load(store, base);
    verify(store, history, "data.bin", original);
    verify(store, history, "other.vsl", other);

    Result empty;
    commit.handle = history;
    check(lore_revision_tree_commit(&globals, &commit, empty.callback()) != 0 &&
          empty.completed == 1 && empty.items == 1 && empty.status && empty.error &&
          same(empty.tip, {}) && same(empty.revision, {}) && same(head(store), base), "empty commit");

    auto invalid = load(store, base);
    add.handle = invalid;
    files[0].name = text("extra.bin");
    files[1].name = text("");
    Result rejected;
    check(lore_revision_tree_add(&globals, &add, rejected.callback()) != 0 && rejected.completed == 1 &&
          rejected.status && rejected.error, "bad batch accepted");
    add.entries = {files, 1};
    check(invoke(lore_revision_tree_add, add, "retry first item").items == 1, "batch leaked first edit");
    close_tree(invalid);
    check(same(head(store), base), "bad batch published");

    Tree writers[] = {load(store, base), load(store, base)};
    const char* values[] = {"left", "right"};
    for (int i = 0; i < 2; ++i) modify(store, writers[i], values[i]);
    Result results[2];
    int codes[2]{};
    std::atomic<int> ready{0};
    auto race = [&](int i) {
        lore_revision_tree_commit_args_t args{};
        args.handle = writers[i];
        ++ready;
        while (ready.load() != 2) std::this_thread::yield();
        codes[i] = lore_revision_tree_commit(&globals, &args, results[i].callback());
    };
    std::thread contender(race, 1);
    race(0);
    contender.join();
    int winner = codes[0] == 0 ? 0 : 1;
    const auto& win = results[winner];
    const auto& loss = results[1 - winner];
    check(!codes[winner] && codes[1 - winner] && !win.status && loss.status && loss.error,
          "expected exactly one conflict");
    check(win.completed == 1 && loss.completed == 1 && win.items == 1 && loss.items == 1,
          "missing commit terminal");
    check(!same(win.revision, {}) && !same(win.revision, base) && same(loss.tip, win.revision) &&
          same(loss.revision, {}) && same(head(store), win.revision), "conflict tip mismatch");
    for (int i = 0; i < 2; ++i) {
        verify(store, writers[i], "data.bin", values[i]);
        close_tree(writers[i]);
    }
    verify(store, history, "data.bin", original);
    close_tree(history);
    auto latest = load(store, head(store));
    verify(store, latest, "data.bin", values[winner]);
    verify(store, latest, "other.vsl", other);
    close_tree(latest);
    lore_storage_close_args_t close{};
    close.handle = store;
    invoke(lore_storage_close, close, "close store");
    std::printf("PASS: memory, VSLB, abort, bad batch, history, empty=%d winner=%d conflict=%d tip matched\n",
                empty.error, winner, loss.error);
}
}

int main() try {
    run();
    return lore_shutdown() != 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    lore_shutdown();
    return 1;
}
