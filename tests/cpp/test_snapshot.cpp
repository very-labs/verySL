#include <vsl/vsl_snapshot.h>
#include <vsl/vsl_workspace.h>
#include "vsl/model/xxh3.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/vcs/artifact.hpp"
#include "vsl/vcs/version_store.hpp"
#include "vsl/wire/vslb.hpp"

#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::vcs;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + ": " #x); } while (0)

vsl_base_api mem{};
vsl_repository_api repo{};
vsl_snapshot_api snap{};
constexpr vsl_revision_spec head{VSL_REV_HEAD, {}};
constexpr vsl_string str(std::string_view s) { return {s.data(), s.size()}; }
std::string_view view(vsl_string s) { return {s.data, s.size}; }
constexpr auto config = str("game/config.vslb");
constexpr auto removed = str("game/removed");
constexpr auto hidden = str("game/private");
constexpr auto raw = str("game/raw");

struct Temp {
    fs::path root = fs::temp_directory_path() / ("vsl-snapshot-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { CHECK(fs::create_directory(root)); }
    ~Temp() { std::error_code ec; fs::remove_all(root, ec); }
};

vsl_repository* open_local(vsl_registry* registry, const fs::path& dir) {
    auto name = str("local");
    auto utf8 = dir.generic_u8string();
    vsl_string location{reinterpret_cast<const char*>(utf8.data()), utf8.size()};
    vsl_repo_options opts{sizeof opts, VSL_CAP_READ, location, nullptr};
    vsl_repository* result{};
    CHECK(!repo.open(registry, &name, &opts, &result));
    return result;
}

vsl_repository* open_pack(vsl_registry* registry) {
    std::vector<u8> data;
    CHECK(build_pack({{"game/removed", {1}}, {"game/raw", {0, 255, 0}}, {"game/config.vslb", {2}},
                      {"z", {}}, {"a", {3}}}, data));
    vsl_bytes bytes{data.data(), data.size()};
    vsl_repo_options opts{sizeof opts, VSL_CAP_LIST, {}, nullptr};
    CHECK(!mem.buffer_copy(&bytes, &opts.pack));
    auto name = str("pack");
    vsl_repository* result{};
    CHECK(!repo.open(registry, &name, &opts, &result));
    mem.buffer_release(opts.pack);
    return result;
}

vsl_snapshot* mount(vsl_repository* local, vsl_repository* pack) {
    vsl_revision* upper{};
    vsl_revision* lower{};
    CHECK(!repo.resolve(local, &head, &upper));
    CHECK(!repo.resolve(pack, &head, &lower));
    auto file = str("/config.vslb");
    auto deletion = str("/removed");
    vsl_snapshot_mount layers[] = {
        {sizeof(vsl_snapshot_mount), VSL_MOUNT_EXPLICIT, upper, str("game"), 7, &file, 1, &deletion, 1},
        {sizeof(vsl_snapshot_mount), 0, lower, {}, 7, nullptr, 0, nullptr, 0}
    };
    vsl_snapshot* result{};
    CHECK(snap.create(layers, 2, &result) == VSL_STATUS_CONFLICT && !result);
    layers[1].priority = -1;
    layers[0].prefix = str("../game");
    CHECK(snap.create(layers, 2, &result) == VSL_STATUS_ARGUMENT && !result);
    layers[0].prefix = str("game");
    vsl_snapshot_mount repeated[] = {layers[0], layers[1], layers[1]};
    CHECK(snap.create(repeated, 3, &result) == VSL_STATUS_CONFLICT && !result);
    CHECK(!snap.create(layers, 2, &result));
    repo.revision_release(upper);
    repo.revision_release(lower);
    return result;
}

void expect_blob(vsl_blob* blob, const std::vector<u8>& expected) {
    vsl_bytes data{};
    CHECK(!repo.blob_view(blob, &data) && data.size == expected.size());
    CHECK(!data.size || !std::memcmp(data.data, expected.data(), data.size));
    repo.blob_release(blob);
}

void check_snapshot(vsl_snapshot* snapshot, const std::vector<u8>& original) {
    vsl_revision_identity id{};
    CHECK(!snap.identity(snapshot, 0, &id) && view(id.provider) == "local");
    CHECK(id.repository.size && id.key.size == 1 && id.key.data[0] == '1');
    CHECK(!snap.identity(snapshot, 1, &id) && view(id.provider) == "pack");
    const std::string_view expected[]{"a", "game/config.vslb", "game/raw", "z"};
    size_t n{};
    CHECK(!snap.count(snapshot, &n) && n == 4);
    vsl_snapshot_entry entry{};
    for (size_t i = 0; i < n; ++i) {
        CHECK(!snap.at(snapshot, i, &entry) && entry.state == VSL_PATH_FILE);
        CHECK(view(entry.path) == expected[i] && entry.mount_index == (i == 1 ? 0u : 1u));
    }
    CHECK(snap.at(snapshot, n, &entry) == VSL_STATUS_RANGE);
    CHECK(!snap.lookup(snapshot, &config, &entry) && entry.state == VSL_PATH_FILE);
    CHECK(entry.mount_index == 0 && view(entry.source) == "/config.vslb");
    CHECK(!snap.lookup(snapshot, &removed, &entry) && entry.state == VSL_PATH_DELETED && !entry.mount_index);
    CHECK(!snap.lookup(snapshot, &hidden, &entry) && entry.state == VSL_PATH_ABSENT);
    auto invalid = str("game/../raw");
    CHECK(snap.lookup(snapshot, &invalid, &entry) == VSL_STATUS_ARGUMENT);
    vsl_blob* blob{};
    CHECK(snap.read(snapshot, &hidden, &blob) == VSL_STATUS_NOT_FOUND && !blob);
    CHECK(snap.read(snapshot, &removed, &blob) == VSL_STATUS_NOT_FOUND && !blob);
    CHECK(!snap.read(snapshot, &config, &blob));
    expect_blob(blob, original);
}

vsl_snapshot* replay(vsl_buffer* manifest, vsl_repository* local, vsl_repository* pack, vsl_repository* wrong) {
    vsl_bytes bytes{};
    CHECK(!mem.buffer_view(manifest, &bytes) && bytes.size > 1);
    vsl_repository* bindings[]{wrong, pack};
    vsl_snapshot* result{};
    auto status = snap.replay(&bytes, bindings, 2, &result);
    CHECK((status == VSL_STATUS_CONFLICT || status == VSL_STATUS_NOT_FOUND) && !result);
    bindings[0] = local;
    std::vector<u8> bad(bytes.data, bytes.data + bytes.size);
    bad.front() ^= 1;
    vsl_bytes corrupt{bad.data(), bad.size()};
    CHECK(snap.replay(&corrupt, bindings, 2, &result) == VSL_STATUS_INVALID_DATA && !result);
    vsl_bytes truncated{bytes.data, bytes.size - 1};
    CHECK(snap.replay(&truncated, bindings, 2, &result) == VSL_STATUS_INVALID_DATA && !result);
    bad.front() ^= 1;
    auto checksum = [&] {
        const auto length = bad.size() - 8;
        auto hash = xxh3_64(bad.data(), length);
        for (unsigned i = 0; i < 8; ++i) bad[length + i] = static_cast<u8>(hash >> (8 * i));
    };
    bad[19] = 255;
    checksum();
    CHECK(snap.replay(&corrupt, bindings, 2, &result) == VSL_STATUS_INVALID_DATA && !result);
    bad[19] = 0;
    bad[4] = 2;
    checksum();
    CHECK(snap.replay(&corrupt, bindings, 2, &result) == VSL_STATUS_UNSUPPORTED && !result);
    CHECK(!snap.replay(&bytes, bindings, 2, &result));
    vsl_buffer* saved{};
    vsl_bytes again{};
    CHECK(!snap.manifest(result, &saved) && !mem.buffer_view(saved, &again));
    CHECK(again.size == bytes.size && !std::memcmp(again.data, bytes.data, bytes.size));
    mem.buffer_release(saved);
    return result;
}

void workspace(vsl_registry* reg, vsl_repository* local, vsl_repository* pack, vsl_snapshot* base) {
    vsl_workspace_api work{};
    CHECK(!vsl_get_api(2, VSL_MODULE_WORKSPACE, sizeof work, &work));
    vsl_workspace* w{};
    CHECK(!work.create(base, &w));
    vsl_snapshot* frozen{};
    vsl_buffer* overlay{};
    CHECK(!work.freeze(w, &frozen, &overlay) && frozen == base && !overlay);
    snap.release(frozen);
    CHECK(!work.remove(w, &config));
    CHECK(!work.freeze(w, &frozen, &overlay) && overlay);
    vsl_snapshot_entry entry{};
    CHECK(!snap.lookup(frozen, &config, &entry) && entry.state == VSL_PATH_DELETED);
    snap.release(frozen);
    mem.buffer_release(overlay);
    u8 input[]{11, 0, 42};
    vsl_bytes value{input, sizeof input}, empty{};
    CHECK(!work.put(w, &raw, &value));
    input[0] = 0;
    CHECK(!work.put(w, &removed, &empty));
    uint32_t change{};
    CHECK(!work.status(w, &raw, &change) && change == VSL_PATH_FILE);
    CHECK(!work.freeze(w, &frozen, &overlay) && overlay);
    CHECK(!work.reset(w, &raw) && !work.remove(w, &removed));
    CHECK(!work.status(w, &raw, &change) && change == VSL_PATH_ABSENT);
    work.release(w);
    vsl_buffer* saved{};
    CHECK(!snap.manifest(frozen, &saved));
    snap.release(frozen);
    vsl_bytes manifest{};
    CHECK(!mem.buffer_view(saved, &manifest));
    auto name = str("pack");
    vsl_repo_options opts{sizeof opts, VSL_CAP_LIST, {}, overlay};
    vsl_repository* layer{};
    CHECK(!repo.open(reg, &name, &opts, &layer));
    mem.buffer_release(overlay);
    vsl_repository* bindings[]{local, pack, layer};
    CHECK(!snap.replay(&manifest, bindings, 3, &frozen));
    repo.close(layer);
    mem.buffer_release(saved);
    vsl_blob* blob{};
    CHECK(!snap.read(frozen, &raw, &blob));
    expect_blob(blob, {11, 0, 42});
    CHECK(!snap.read(frozen, &removed, &blob));
    expect_blob(blob, {});
    CHECK(snap.read(frozen, &config, &blob) == VSL_STATUS_NOT_FOUND);
    snap.release(frozen);
}

void run() {
    Temp temp;
    auto dir = temp.root / "repo";
    auto other = temp.root / "other";
    LocalVersionStore store, another;
    std::string error;
    CHECK(store.open(dir.string(), error) && another.open(other.string(), error));
    auto original = text::parse_text("Count = 42\n");
    auto bytes = wire::encode(original.model, wire::EncodeOptions{});
    CommitRequest req;
    req.files.emplace_back("/config.vslb", original.model);
    req.files.emplace_back("private", original.model);
    CommitResult first, second, duplicate;
    CHECK(store.commit(req, first) && another.commit(req, duplicate));
    vsl_registry* registry{};
    CHECK(!repo.registry_create(&registry));
    auto* local = open_local(registry, dir);
    auto* pack = open_pack(registry);
    auto* snapshot = mount(local, pack);
    workspace(registry, local, pack, snapshot);
    CHECK(!snap.retain(snapshot));
    snap.release(snapshot);
    vsl_buffer* manifest{};
    CHECK(!snap.manifest(snapshot, &manifest));
    repo.close(local);
    repo.close(pack);
    req.files.clear();
    req.files.emplace_back("/config.vslb", text::parse_text("Count = 99\n").model);
    CHECK(store.commit(req, second));
    CHECK(first.entries.front().blob.hash != second.entries.front().blob.hash);
    check_snapshot(snapshot, bytes);
    snap.release(snapshot);

    local = open_local(registry, dir);
    pack = open_pack(registry);
    auto* wrong = open_local(registry, other);
    repo.registry_release(registry);
    auto* restored = replay(manifest, local, pack, wrong);
    mem.buffer_release(manifest);
    repo.close(wrong);
    repo.close(pack);
    repo.close(local);
    check_snapshot(restored, bytes);
    vsl_blob* saved{};
    vsl_blob* packed{};
    CHECK(!snap.read(restored, &config, &saved));
    CHECK(!snap.read(restored, &raw, &packed));
    fs::rename(dir / "cas" / (first.entries.front().blob.hash + ".vslb"), dir / "offline");
    vsl_blob* missing{};
    CHECK(snap.read(restored, &config, &missing) == VSL_STATUS_OFFLINE && !missing);
    snap.release(restored);
    expect_blob(saved, bytes);
    expect_blob(packed, {0, 255, 0});
}
}

int main() try {
    CHECK(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_BASE, sizeof mem, &mem));
    CHECK(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_REPOSITORY, sizeof repo, &repo));
    CHECK(!vsl_get_api(VSL_API_MAJOR, VSL_MODULE_SNAPSHOT, sizeof snap, &snap));
    run();
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
