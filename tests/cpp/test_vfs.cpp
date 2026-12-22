#include "vsl/vcs/vfs.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

static Model P(const std::string& src) { return text::parse_text(src).model; }

/// Build a store with one revision containing `files`; returns the revision id.
static int64_t seed(const std::string& dir, const std::vector<std::pair<std::string, Model>>& files) {
    auto store = std::make_shared<vcs::LocalVersionStore>();
    std::string err;
    if (!store->open(dir, err)) return 0;
    vcs::CommitRequest req;
    req.vcs_ref = "seed";
    req.files = files;
    vcs::CommitResult res;
    if (!store->commit(req, res)) return 0;
    return res.revision.id;
}

static std::shared_ptr<vcs::LocalVersionStore> open_store(const std::string& dir) {
    auto store = std::make_shared<vcs::LocalVersionStore>();
    std::string err;
    if (!store->open(dir, err)) return nullptr;
    return store;
}

// ---------------------------------------------------------------------------
// 1. Priority shadowing: a higher layer wins without mutating the base
// ---------------------------------------------------------------------------
static void test_priority_shadowing() {
    namespace fs = std::filesystem;
    const fs::path base_dir = fs::temp_directory_path() / "vsl_test_vfs_base";
    const fs::path top_dir = fs::temp_directory_path() / "vsl_test_vfs_top";
    std::error_code ec;
    fs::remove_all(base_dir, ec);
    fs::remove_all(top_dir, ec);

    const Model base_model = P("package /g\nX : int32 = 1\n");
    const Model top_model = P("package /g\nX : int32 = 2\n");
    const int64_t base_rev = seed(base_dir.string(), {{"/g/X.vsl", base_model}});
    const int64_t top_rev = seed(top_dir.string(), {{"/g/X.vsl", top_model}});
    check(base_rev > 0 && top_rev > 0, "both layers seeded");

    vcs::MountedVfs vfs;
    vcs::VfsMount base;
    base.prefix = "/base";
    base.priority = 10;
    base.store = open_store(base_dir.string());
    base.revision = base_rev;
    vfs.mount(base);

    vcs::VfsMount top;
    top.prefix = "/top";
    top.priority = 100;
    top.store = open_store(top_dir.string());
    top.revision = top_rev;
    vfs.mount(top);

    check(vfs.mounts().size() == 2, "two layers mounted");
    check(vfs.mounts()[0]->prefix == "/top", "higher priority sorts first");

    Model got;
    std::string err;
    check(vfs.read("/g/X.vsl", got, err), "read succeeds");
    check(hash_model(got) == hash_model(top_model), "higher layer shadows the base");
    check(vfs.exists("/g/X.vsl"), "path exists");

    // The base layer itself is untouched.
    Model base_only;
    check(base.store->read_blob(base_rev, "/g/X.vsl", base_only, err), "base still readable");
    check(hash_model(base_only) == hash_model(base_model), "base layer was not mutated");

    check(!vfs.read("/g/missing.vsl", got, err), "unknown path fails");
    check(!vfs.exists("/g/missing.vsl"), "unknown path does not exist");

    fs::remove_all(base_dir, ec);
    fs::remove_all(top_dir, ec);
}

// ---------------------------------------------------------------------------
// 2. Tombstones hide lower layers without mutating them
// ---------------------------------------------------------------------------
static void test_tombstones() {
    namespace fs = std::filesystem;
    const fs::path base_dir = fs::temp_directory_path() / "vsl_test_vfs_tomb_base";
    const fs::path top_dir = fs::temp_directory_path() / "vsl_test_vfs_tomb_top";
    std::error_code ec;
    fs::remove_all(base_dir, ec);
    fs::remove_all(top_dir, ec);

    const Model m = P("package /g\nX : int32 = 1\n");
    const int64_t base_rev = seed(base_dir.string(), {{"/g/X.vsl", m}});
    seed(top_dir.string(), {{"/g/other.vsl", m}});

    vcs::MountedVfs vfs;
    vcs::VfsMount base;
    base.prefix = "/base";
    base.priority = 10;
    base.store = open_store(base_dir.string());
    base.revision = base_rev;
    vfs.mount(base);

    vcs::VfsMount top;
    top.prefix = "/top";
    top.priority = 100;
    top.writable = true;
    top.store = open_store(top_dir.string());
    vfs.mount(top);

    Model got;
    std::string err;
    check(vfs.read("/g/X.vsl", got, err), "readable before tombstone");

    check(vfs.remove("/g/X.vsl", err), "tombstone created");
    check(vfs.is_tombstoned("/g/X.vsl"), "path reports tombstoned");
    check(!vfs.read("/g/X.vsl", got, err), "tombstoned path is not readable");
    check(!vfs.exists("/g/X.vsl"), "tombstoned path does not exist");

    // The base layer still has the file; the tombstone only masks it in the VFS.
    Model base_only;
    check(base.store->read_blob(base_rev, "/g/X.vsl", base_only, err),
          "base layer still holds the file");

    // Listing hides tombstoned paths.
    const auto listed = vfs.list("/g/");
    bool has_x = false;
    for (const auto& p : listed) {
        if (p == "/g/X.vsl") has_x = true;
    }
    check(!has_x, "listing omits tombstoned paths");

    // Writing the path again clears the tombstone.
    const int64_t rev = vfs.write("/g/X.vsl", P("package /g\nX : int32 = 3\n"), err);
    check(rev > 0, "write into the writable layer succeeds");
    check(!vfs.is_tombstoned("/g/X.vsl"), "write clears the tombstone");
    check(vfs.read("/g/X.vsl", got, err), "path readable again after write");
    check(hash_model(got) == hash_model(P("package /g\nX : int32 = 3\n")),
          "read returns the newly written content");

    fs::remove_all(base_dir, ec);
    fs::remove_all(top_dir, ec);
}

// ---------------------------------------------------------------------------
// 3. Time-travel read via a pinned revision
// ---------------------------------------------------------------------------
static void test_time_travel_read() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "vsl_test_vfs_tt";
    std::error_code ec;
    fs::remove_all(dir, ec);

    auto store = std::make_shared<vcs::LocalVersionStore>();
    std::string err;
    check(store->open(dir.string(), err), "store opens");

    const Model v1 = P("package /g\nX : int32 = 1\n");
    const Model v2 = P("package /g\nX : int32 = 2\n");

    vcs::CommitRequest r1;
    r1.vcs_ref = "r1";
    r1.files.push_back({"/g/X.vsl", v1});
    vcs::CommitResult o1;
    check(store->commit(r1, o1), "commit r1");

    vcs::CommitRequest r2;
    r2.vcs_ref = "r2";
    r2.files.push_back({"/g/X.vsl", v2});
    vcs::CommitResult o2;
    check(store->commit(r2, o2), "commit r2");

    // Pinned to r1: reads the old content even though r2 is the head.
    vcs::MountedVfs pinned;
    vcs::VfsMount m;
    m.prefix = "/pinned";
    m.priority = 10;
    m.store = store;
    m.revision = o1.revision.id;
    pinned.mount(m);

    Model got;
    check(pinned.read("/g/X.vsl", got, err), "pinned read succeeds");
    check(hash_model(got) == hash_model(v1), "pinned revision returns the old content");

    // Unpinned: follows the head.
    vcs::MountedVfs head;
    vcs::VfsMount m2;
    m2.prefix = "/head";
    m2.priority = 10;
    m2.store = store;
    m2.revision = 0;  // latest
    head.mount(m2);

    check(head.read("/g/X.vsl", got, err), "head read succeeds");
    check(hash_model(got) == hash_model(v2), "unpinned mount follows the head");

    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// 4. Mount management and no-writable-layer errors
// ---------------------------------------------------------------------------
static void test_mount_management() {
    vcs::MountedVfs vfs;
    vcs::VfsMount a;
    a.prefix = "/a";
    a.priority = 1;
    vfs.mount(a);
    check(vfs.find_mount("/a") != nullptr, "mount is findable");

    // Re-mounting the same prefix replaces it.
    vcs::VfsMount a2;
    a2.prefix = "/a";
    a2.priority = 50;
    vfs.mount(a2);
    check(vfs.mounts().size() == 1, "same prefix replaces rather than duplicates");
    check(vfs.mounts()[0]->priority == 50, "replacement took effect");

    check(vfs.unmount("/a"), "unmount existing prefix");
    check(vfs.mounts().empty(), "no layers after unmount");
    check(!vfs.unmount("/a"), "unmount unknown prefix fails");

    Model m;
    std::string err;
    check(vfs.write("/x.vsl", P("package /x\n"), err) == 0, "write without a layer fails");
    check(!err.empty(), "write failure reports an error");
    check(!vfs.remove("/x.vsl", err), "remove without a writable layer fails");
}

// ---------------------------------------------------------------------------
// 5. Consecutive writes to a writable layer preserve earlier files
// ---------------------------------------------------------------------------
static void test_consecutive_writes_preserve_files() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "vsl_vfs_consecutive_writes";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    auto store = std::make_shared<vcs::LocalVersionStore>();
    std::string err;
    check(store->open(dir.string(), err), "open store for consecutive writes");

    vcs::MountedVfs vfs;
    vcs::VfsMount m;
    m.prefix = "/work";
    m.store = store;
    m.priority = 10;
    m.writable = true;
    vfs.mount(m);

    check(vfs.write("/a.vsl", P("package /a\nA : int32 = 1\n"), err) > 0, "first write succeeds");
    check(vfs.write("/b.vsl", P("package /b\nB : int32 = 2\n"), err) > 0, "second write succeeds");

    Model out_a, out_b;
    check(vfs.read("/a.vsl", out_a, err), "first file still readable after second write");
    check(vfs.read("/b.vsl", out_b, err), "second file readable");

    std::filesystem::remove_all(dir, ec);
}

int main() {
    test_priority_shadowing();
    test_tombstones();
    test_time_travel_read();
    test_mount_management();
    test_consecutive_writes_preserve_files();

    std::cout << "Mounted VFS tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
