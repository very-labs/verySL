#include "vsl/vcs/artifact.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/pack_view.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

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

static std::vector<u8> encode_model(const std::string& src) {
    return wire::encode(text::parse_text(src).model);
}

// ---------------------------------------------------------------------------
// 1. Pack building: intra-pack dedup and round-trip
// ---------------------------------------------------------------------------
static void test_pack_build_and_open() {
    std::vector<vcs::PackInputFile> files;
    files.push_back({"/g/a.vsl", encode_model("package /a\nX : int32 = 1\n")});
    files.push_back({"/g/b.vsl", encode_model("package /b\nY : int32 = 2\n")});
    // Byte-identical to /g/a.vsl -> must dedup to one blob.
    files.push_back({"/g/a_copy.vsl", files[0].data});

    std::vector<u8> bytes;
    u64 logical = 0, stored = 0;
    std::string err;
    check(vcs::build_pack(files, bytes, &logical, &stored, &err), "pack builds");
    check(bytes.size() >= sizeof(vcs::PackHeader), "pack has a header");

    const auto view = wire::PackView::open_verified(bytes);
    for (const auto& f : files) {
        const auto data = view.get(f.path);
        check(std::ranges::equal(data, f.data), "view returns exact bytes for " + f.path);
        check(!data.empty() && (data.data() - bytes.data()) % 16 == 0, "aligned pack extent");
    }
    check(view.get("/g/a.vsl").data() == view.get("/g/a_copy.vsl").data(), "zero-copy alias");
    check(view.get("/g/missing").empty(), "missing path returns empty span");
    std::vector<u8> reordered;
    std::swap(files[0], files[1]);
    check(vcs::build_pack(files, reordered) && reordered == bytes, "stable across input ordering");

    auto store = vcs::PackStore::from_bytes(bytes, err);
    check(store != nullptr, "pack opens");
    if (!store) return;

    check(store->entry_count() == 3, "three entries");
    check(store->unique_blob_count() == 2, "identical content dedups to two blobs");
    check(store->logical_bytes() == logical && logical > stored,
          "logical exceeds stored after dedup");
    check(store->backend_name() == "pack", "backend name");

    Model got;
    check(store->read_blob(1, "/g/a.vsl", got, err), "read a.vsl");
    check(hash_model(got) == hash_model(text::parse_text("package /a\nX : int32 = 1\n").model),
          "a.vsl decodes to the right model");
    check(store->read_blob(1, "/g/a_copy.vsl", got, err), "read the deduplicated entry");
    check(hash_model(got) == hash_model(text::parse_text("package /a\nX : int32 = 1\n").model),
          "deduplicated entry decodes identically");

    check(!store->read_blob(1, "/g/missing.vsl", got, err), "missing path fails");
    check(!store->read_blob(2, "/g/a.vsl", got, err), "pack has only revision 1");

    check(store->list_files(1).size() == 3, "list_files returns every entry");
    check(store->list_revisions().size() == 1, "pack presents one revision");

    vcs::CommitResult cr;
    check(!store->commit(vcs::CommitRequest{}, cr), "pack store is read-only");
    check(!cr.error.empty(), "read-only commit reports an error");
}

// ---------------------------------------------------------------------------
// 2. Malformed packs are rejected
// ---------------------------------------------------------------------------
static void test_pack_view() {
    std::vector<u8> bytes;
    check(vcs::build_pack({}, bytes) && wire::PackView::open_verified(bytes).get("a").empty(),
          "empty pack");
    check(!vcs::build_pack({{"a", {1}}, {"a", {2}}}, bytes), "duplicate path rejected");
    check(vcs::build_pack({{"a", {1}}, {"b", {}}, {"c", {2, 3}}}, bytes), "odd sizes and empty file");
    const auto view = wire::PackView::open_verified(bytes);
    check(view.get("b").empty() && view.get("c").size() == 2, "empty file leaves following blob intact");
    const auto first = view.get("a").data() - bytes.data();
    const auto last = view.get("c").data() - bytes.data();
    check(first % 16 == 0 && last - first == 16, "padding between blobs");
    auto rejects = [](std::span<const u8> bad) {
        try { (void)wire::PackView::open_verified(bad); }
        catch (const std::runtime_error&) { return true; }
        return false;
    };
    bool all_rejected = true;
    for (size_t i = 0; i < bytes.size(); ++i)
        all_rejected &= rejects(std::span<const u8>(bytes).first(i));
    check(all_rejected, "all truncations rejected");
    vcs::PackHeader h;
    std::memcpy(&h, bytes.data(), sizeof(h));
    auto corrupt = [&](size_t offset, u8 replacement, const char* message) {
        auto bad = bytes;
        bad[offset] = replacement;
        check(rejects(bad), message);
    };
    corrupt(0, 0, "invalid magic");
    corrupt(15, 255, "invalid count");
    corrupt(24, 0, "overlapping tables");
    corrupt(40, 10, "wrong logical size");
    corrupt(48, 10, "wrong stored size");
    corrupt(h.blob_table_off + 8, 1, "unaligned blob");
    corrupt(h.blob_table_off + 23, 255, "oversized blob");
    corrupt(h.entry_table_off + 4, 255, "invalid path length");
    corrupt(h.entry_table_off + 8, 3, "invalid blob index");
    corrupt(h.path_table_off, 'z', "unordered paths");
    corrupt(h.path_table_off, 'b', "duplicate paths");
    corrupt(first + 1, 1, "nonzero padding");
    corrupt(last, 0, "corrupt content");
    bytes.push_back(0);
    check(rejects(bytes), "trailing bytes");
}

static void test_rejects_malformed_pack() {
    std::string err;
    check(vcs::PackStore::from_bytes(std::vector<u8>{}, err) == nullptr, "empty pack rejected");

    std::vector<u8> tiny(10, 0);
    check(vcs::PackStore::from_bytes(tiny, err) == nullptr, "truncated pack rejected");

    std::vector<u8> bad_magic(sizeof(vcs::PackHeader), 0);
    std::memcpy(bad_magic.data(), "XXXX", 4);
    check(vcs::PackStore::from_bytes(bad_magic, err) == nullptr, "bad magic rejected");

    // Valid magic but an impossible blob count must not allocate wildly.
    std::vector<u8> ok(sizeof(vcs::PackHeader), 0);
    vcs::PackHeader h{};
    std::memcpy(ok.data(), &h, sizeof(h));
    std::memcpy(ok.data(), "VSPK", 4);
    std::memcpy(ok.data() + 12, &h, 4);  // placeholder
    vcs::PackHeader bad{};
    std::memcpy(bad.magic, "VSPK", 4);
    bad.version = 1;
    bad.unique_blob_count = 0xFFFFFFFFu;
    bad.entry_count = 0xFFFFFFFFu;
    bad.blob_table_off = sizeof(vcs::PackHeader);
    std::memcpy(ok.data(), &bad, sizeof(bad));
    check(vcs::PackStore::from_bytes(ok, err) == nullptr,
          "impossible blob/entry counts rejected without a huge allocation");
}

// ---------------------------------------------------------------------------
// 3. Registry: publish, manifest, mount
// ---------------------------------------------------------------------------
static void test_registry_publish_and_mount() {
    vcs::ArtifactRegistry reg;

    std::vector<vcs::PackInputFile> base_files;
    base_files.push_back({"/g/x.vsl", encode_model("package /g\nX : int32 = 1\n")});
    vcs::ArtifactLayerRef base_ref;
    std::string err;
    check(reg.publish_layer("base", "/base", 10, base_files, base_ref, err), "publish base");
    check(base_ref.file_count == 1, "base layer file count");

    std::vector<vcs::PackInputFile> top_files;
    top_files.push_back({"/g/x.vsl", encode_model("package /g\nX : int32 = 2\n")});
    vcs::ArtifactLayerRef top_ref;
    check(reg.publish_layer("top", "/top", 100, top_files, top_ref, err), "publish top");

    // Publishing the same pack_id again must fail.
    vcs::ArtifactLayerRef dup;
    check(!reg.publish_layer("base", "/base2", 5, base_files, dup, err),
          "duplicate pack_id rejected");

    vcs::ArtifactManifest manifest;
    manifest.artifact_id = "build-1";
    manifest.kind = "bundle";
    manifest.stream = "//main";
    manifest.changelist = 42;
    manifest.layers.push_back(base_ref);
    manifest.layers.push_back(top_ref);
    manifest.logical_bytes = base_ref.logical_bytes + top_ref.logical_bytes;
    manifest.stored_bytes = base_ref.stored_bytes + top_ref.stored_bytes;
    check(reg.register_artifact(manifest), "register artifact");
    check(!reg.register_artifact(manifest), "duplicate artifact_id rejected");
    check(reg.find_artifact("build-1") != nullptr, "artifact is findable");
    check(reg.find_artifact("nope") == nullptr, "unknown artifact not found");
    check(reg.query_artifacts("//main").size() == 1, "query by stream");
    check(reg.query_artifacts("other").empty(), "query filters by stream");

    vcs::MountedVfs vfs;
    check(reg.mount_artifact("build-1", vfs, err), "mount artifact");
    check(vfs.mounts().size() == 2, "both layers mounted");

    Model got;
    check(vfs.read("/g/x.vsl", got, err), "read through the mounted artifact");
    check(hash_model(got) == hash_model(text::parse_text("package /g\nX : int32 = 2\n").model),
          "higher priority layer wins");

    check(!reg.mount_artifact("nope", vfs, err), "mounting an unknown artifact fails");
}

// ---------------------------------------------------------------------------
// 4. Mark-and-sweep GC
// ---------------------------------------------------------------------------
static void test_gc() {
    vcs::ArtifactRegistry reg;
    std::string err;

    std::vector<vcs::PackInputFile> files;
    files.push_back({"/g/x.vsl", encode_model("package /g\nX : int32 = 1\n")});
    vcs::ArtifactLayerRef ref;
    check(reg.publish_layer("keep", "/keep", 10, files, ref, err), "publish keep");
    check(reg.publish_layer("drop", "/drop", 10, files, ref, err), "publish drop");
    check(reg.unique_blob_count() == 1, "identical content shares one CAS blob");

    vcs::ArtifactManifest manifest;
    manifest.artifact_id = "live";
    manifest.layers.push_back(ref);  // only references "drop"
    manifest.layers.back().pack_id = "keep";
    check(reg.register_artifact(manifest), "register live artifact");

    const u64 cas_before = reg.total_cas_bytes();
    const vcs::GcReport report = reg.run_gc();
    check(report.freed_bytes > 0, "GC reclaimed the unreferenced layer");
    check(reg.unique_blob_count() == 1, "blob referenced by the live layer survives");
    check(reg.total_cas_bytes() <= cas_before, "CAS did not grow");

    // The live layer must still be mountable after GC.
    vcs::MountedVfs vfs;
    check(reg.mount_artifact("live", vfs, err), "live artifact still mounts after GC");
    Model got;
    check(vfs.read("/g/x.vsl", got, err), "live layer still readable after GC");

    // Deleting the artifact then GC'ing reclaims everything.
    check(reg.delete_artifact("live"), "delete artifact");
    check(reg.find_artifact("live") == nullptr, "artifact removed");
    const vcs::GcReport report2 = reg.run_gc();
    check(report2.freed_bytes > 0, "GC after delete reclaims the last layer");
    check(reg.unique_blob_count() == 0, "no blobs remain");
    check(reg.total_cas_bytes() == 0, "CAS is empty");
}

int main() {
    test_pack_build_and_open();
    test_pack_view();
    test_rejects_malformed_pack();
    test_registry_publish_and_mount();
    test_gc();

    std::cout << "ArtifactStore tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
