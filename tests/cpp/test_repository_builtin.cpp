#include <vsl/vsl_repository.h>
#include <vsl/vsl_document.h>
#include "vsl/text/parser.hpp"
#include "vsl/vcs/artifact.hpp"
#include "vsl/vcs/version_store.hpp"
#include "vsl/wire/vslb.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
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
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (0)
vsl_repository_api api{};
vsl_base_api mem{};
vsl_document_api docs{};
constexpr vsl_revision_spec head{VSL_REV_HEAD, {}};
constexpr vsl_string file{"config.vslb", 11};
constexpr vsl_string absent{"absent", 6};

struct Temp {
    fs::path root = fs::temp_directory_path() / ("vsl-p3-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { CHECK(fs::create_directory(root)); }
    ~Temp() { std::error_code ec; fs::remove_all(root, ec); }
};

vsl_buffer* copy(const std::vector<u8>& data) {
    vsl_bytes bytes{data.data(), data.size()};
    vsl_buffer* result{};
    CHECK(!mem.buffer_copy(&bytes, &result));
    return result;
}

void VSL_CALL drop_blob(void* blob) { api.blob_release(static_cast<vsl_blob*>(blob)); }

vsl_document* consume(vsl_repository* repo, const std::vector<u8>& expected, std::string_view first,
                      const uint8_t* address = nullptr) {
    vsl_revision* rev{};
    CHECK(!api.resolve(repo, &head, &rev));
    vsl_revision_identity identity{};
    CHECK(!api.identity(rev, &identity) && identity.repository.size && identity.key.size);
    vsl_revision_spec key{VSL_REV_KEY, identity.key};
    vsl_revision* fixed{};
    CHECK(!api.resolve(repo, &key, &fixed));
    api.revision_release(rev);
    vsl_blob* blob{};
    CHECK(api.read(fixed, &absent, &blob) == VSL_STATUS_NOT_FOUND && !blob);
    CHECK(!api.read(fixed, &file, &blob));
    vsl_file_cursor* cursor{};
    CHECK(!api.list(fixed, &cursor));
    api.revision_release(fixed);
    api.close(repo);
    vsl_string path{};
    uint32_t more{};
    CHECK(!api.next(cursor, &path, &more) && more && std::string_view(path.data, path.size) == first);
    while (more) CHECK(!api.next(cursor, &path, &more));
    CHECK(!api.next(cursor, &path, &more) && !more && !path.size);
    api.cursor_release(cursor);
    vsl_bytes data{};
    CHECK(!api.blob_view(blob, &data) && expected.size() == data.size);
    CHECK(!std::memcmp(data.data, expected.data(), data.size));
    if (address) CHECK(address == data.data);
    vsl_context* ctx{};
    vsl_document* doc{};
    CHECK(!docs.context_create(nullptr, &ctx));
    CHECK(!docs.open_external(ctx, &data, drop_blob, blob, &doc, nullptr));
    docs.context_release(ctx);
    return doc;
}

void check_doc(vsl_document* doc) {
    vsl_entry_id id{};
    vsl_entry_info info{};
    CHECK(!docs.child_at(doc, 0, 0, &id) && !docs.read(doc, id, &info));
    CHECK(info.int_value == 42);
    docs.release(doc);
}

void pack(const std::vector<u8>& bytes) {
    vsl_registry* registry{};
    CHECK(!api.registry_create(&registry));
    std::vector<u8> pack;
    CHECK(build_pack({{"config.vslb", bytes}, {"raw", {0, 255, 0}}, {"empty", {}}}, pack));
    vsl_string name{"pack", 4};
    vsl_repository* repo{};
    vsl_repo_options opt{sizeof(opt), VSL_CAP_WRITE, {}, copy(pack)};
    CHECK(api.open(registry, &name, &opt, &repo) == VSL_STATUS_PERMISSION && !repo);
    opt.required = VSL_CAP_LIST;
    CHECK(!api.open(registry, &name, &opt, &repo));
    vsl_bytes backing{};
    CHECK(!mem.buffer_view(opt.pack, &backing));
    mem.buffer_release(opt.pack);
    pack[0] = 0;
    opt.pack = copy(pack);
    vsl_repository* invalid{};
    CHECK(api.open(registry, &name, &opt, &invalid) == VSL_STATUS_INVALID_DATA && !invalid);
    mem.buffer_release(opt.pack);
    api.registry_release(registry);
    vsl_revision* rev{};
    CHECK(!api.resolve(repo, &head, &rev));
    vsl_blob* blob{};
    vsl_string path{"empty", 5};
    vsl_bytes data{};
    CHECK(!api.read(rev, &path, &blob) && !api.blob_view(blob, &data) && !data.size);
    api.blob_release(blob);
    path = {"raw", 3};
    CHECK(!api.read(rev, &path, &blob) && !api.blob_view(blob, &data));
    CHECK(data.size == 3 && !data.data[0] && data.data[1] == 255 && !data.data[2]);
    api.blob_release(blob);
    CHECK(!api.read(rev, &file, &blob) && !api.blob_view(blob, &data));
    CHECK(data.data >= backing.data && data.data + data.size <= backing.data + backing.size);
    api.blob_release(blob);
    api.revision_release(rev);
    check_doc(consume(repo, bytes, "config.vslb", data.data));
}

void local(const Model& model, const std::vector<u8>& bytes) {
    Temp temp;
    auto dir = temp.root / "repo";
    auto native = dir.generic_u8string();
    vsl_repo_options opt{sizeof(opt), VSL_CAP_READ, {reinterpret_cast<const char*>(native.data()), native.size()}, nullptr};
    vsl_registry* registry{};
    CHECK(!api.registry_create(&registry));
    vsl_string name{"local", 5};
    vsl_repository* repo{};
    CHECK(api.open(registry, &name, &opt, &repo) == VSL_STATUS_NOT_FOUND && !fs::exists(dir));
    LocalVersionStore store;
    std::string err;
    CHECK(store.open(dir.string(), err));
    CommitRequest req;
    req.files.emplace_back("config.vslb", model);
    req.files.emplace_back("old", model);
    CommitResult one, two;
    CHECK(store.commit(req, one));
    CHECK(!api.open(registry, &name, &opt, &repo));
    api.registry_release(registry);
    vsl_revision* before{};
    CHECK(!api.resolve(repo, &head, &before));
    req.files.pop_back();
    req.deletes.push_back("old");
    CHECK(store.commit(req, two));
    vsl_revision* after{};
    CHECK(!api.resolve(repo, &head, &after));
    vsl_revision_identity a{}, b{};
    CHECK(!api.identity(before, &a) && !api.identity(after, &b));
    CHECK(a.key.size == 1 && *a.key.data == '1' && b.key.size == 1 && *b.key.data == '2');
    vsl_string old{"old", 3};
    vsl_blob* blob{};
    CHECK(!api.read(before, &old, &blob));
    api.blob_release(blob);
    CHECK(api.read(after, &old, &blob) == VSL_STATUS_NOT_FOUND);
    api.revision_release(before);
    vsl_file_cursor* c{};
    vsl_string item{};
    uint32_t more{};
    CHECK(!api.list(after, &c));
    CHECK(!api.next(c, &item, &more) && more && !api.next(c, &item, &more) && !more);
    api.cursor_release(c);
    auto* doc = consume(repo, bytes, "config.vslb");
    const auto cas = dir / "cas" / (one.entries.front().blob.hash + ".vslb");
    fs::rename(cas, dir / "saved");
    CHECK(api.read(after, &file, &blob) == VSL_STATUS_OFFLINE && !blob);
    std::ofstream(cas, std::ios::binary) << std::string(bytes.size(), 'x');
    CHECK(api.read(after, &file, &blob) == VSL_STATUS_INVALID_DATA && !blob);
    api.revision_release(after);
    check_doc(doc);
}
}

int main() try {
    CHECK(!vsl_get_api(2, VSL_MODULE_REPOSITORY, sizeof api, &api));
    CHECK(!vsl_get_api(2, VSL_MODULE_DOCUMENT, sizeof docs, &docs));
    CHECK(!vsl_get_api(2, VSL_MODULE_BASE, sizeof mem, &mem));
    auto result = text::parse_text("Count = 42\n");
    auto bytes = wire::encode(result.model, true);
    pack(bytes);
    local(result.model, bytes);
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
