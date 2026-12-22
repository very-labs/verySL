#include <vsl/vsl_edit.h>
#include <vsl/vsl_package.h>
#include <vsl/vsl_link.h>
#include <vsl/vsl_package_metadata.h>
#include "vsl/text/parser.hpp"
#include "vsl/vcs/artifact.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + ": " #x); } while (0)
vsl_base_api buffers{};
vsl_repository_api repos{};
vsl_snapshot_api snapshots{};
vsl_document_api docs{};
vsl_metadata_api metadata{};
vsl_package_api packages{};

constexpr vsl_string str(std::string_view s) { return {s.data(), s.size()}; }
std::string_view view(vsl_string s) { return {s.data, s.size}; }
constexpr vsl_package_input text(std::string_view path, std::string_view package = {}) {
    return {str(path), str(package), VSL_PACKAGE_TEXT};
}
std::vector<uint8_t> raw(std::string_view s) { return {s.begin(), s.end()}; }

vsl_revision* pack(vsl_registry* reg, const std::vector<vsl::vcs::PackInputFile>& files) {
    std::vector<uint8_t> packed;
    CHECK(vsl::vcs::build_pack(files, packed));
    const vsl_bytes data{packed.data(), packed.size()};
    vsl_repo_options opts{sizeof opts, VSL_CAP_LIST, {}, nullptr};
    CHECK(!buffers.buffer_copy(&data, &opts.pack));
    const auto name = str("pack");
    vsl_repository* repo{};
    CHECK(!repos.open(reg, &name, &opts, &repo));
    buffers.buffer_release(opts.pack);
    vsl_revision* rev{};
    const vsl_revision_spec head{VSL_REV_HEAD, {}};
    CHECK(!repos.resolve(repo, &head, &rev));
    repos.close(repo);
    return rev;
}

vsl_snapshot* fixture() {
    vsl_registry* reg{};
    CHECK(!repos.registry_create(&reg));
    auto parsed = vsl::text::parse_text("package /game/scene\n!Scene = [!0]\n!0 = [Private]\nOther = 23\n"
                                        "Selected = Scene.Rows.#2.`A#1/B`\n");
    CHECK(!parsed.diags.has_errors());
    vsl::wire::EncodeOptions opts{};
    opts.include_index = false;
    auto* base = pack(reg, {
        {"scene.vsl", raw("package /game/scene\nOther = 0\n")},
        {"hidden.vsl", raw("package /game/scene\nGone = 1\n")},
        {"meta.vslb", vsl::wire::encode(parsed.model, opts)},
        {"fragment.vsl", raw("Other = 12\nImported = 77\n")},
        {"second.vsl", raw("package /second\nImported = 88\n")},
        {"ambiguous.vsl", raw("package /game/scene\nusing /game/shared\nusing /second\nLocal = 1\n")},
        {"other-meta.vsl", raw("package /game/scene\n!Scene = [Conflict]\n")},
        {"descendant.vsl", raw("package /game/scene/Scene/deeper\nX = 1\n")},
        {"bad.vsl", raw("A = [\n")}, {"bad.vslb", raw("VSLB")}
    });
    auto* overlay = pack(reg, {
        {"scene.vsl", raw("package /game/scene\nusing /game/shared\n!0 = [Local]\n#[!Scene] Scene {\n"
                          "Rows = [Row { Value = 1 }, 3, Row { `A#1/B` = 42 }]\n}\n")}
    });
    repos.registry_release(reg);
    const auto hidden = str("hidden.vsl");
    const vsl_snapshot_mount mounts[] = {
        {sizeof(vsl_snapshot_mount), 0, base, str("content"), 1, nullptr, 0, nullptr, 0},
        {sizeof(vsl_snapshot_mount), 0, overlay, str("content"), 2, nullptr, 0, &hidden, 1}
    };
    vsl_snapshot* snapshot{};
    CHECK(!snapshots.create(mounts, 2, &snapshot));
    repos.revision_release(base);
    repos.revision_release(overlay);
    return snapshot;
}

constexpr auto scene = text("content/scene.vsl");
constexpr vsl_package_input meta{str("content/meta.vslb"), {}, VSL_PACKAGE_VSLB};
constexpr auto fragment = text("content/fragment.vsl", "/game/shared");

void errors(vsl_context* ctx, vsl_snapshot* snapshot) {
    auto reject = [&](std::initializer_list<vsl_package_input> inputs, vsl_status expected,
                      size_t index, size_t other = SIZE_MAX) {
        vsl_package_diagnostic diag{};
        vsl_package* pkg{};
        auto status = packages.create(ctx, snapshot, inputs.begin(), inputs.size(), &pkg, &diag);
        CHECK(status == expected && !pkg && diag.input_index == index && diag.other_index == other);
    };
    reject({scene, scene}, VSL_STATUS_CONFLICT, 1, 0);
    reject({scene, meta, text("content/fragment.vsl", "/game/scene")}, VSL_STATUS_CONFLICT, 2, 1);
    reject({text("content/other-meta.vsl"), meta}, VSL_STATUS_CONFLICT, 1, 0);
    reject({text("content/descendant.vsl"), scene}, VSL_STATUS_CONFLICT, 1, 0);
    reject({scene, text("content/descendant.vsl")}, VSL_STATUS_CONFLICT, 1, 0);
    reject({text("content/scene.vsl", "/other")}, VSL_STATUS_CONFLICT, 0);
    reject({text("content/fragment.vsl")}, VSL_STATUS_INVALID_DATA, 0);
    reject({text("content/fragment.vsl", "/a/#1")}, VSL_STATUS_ARGUMENT, 0);
    reject({text("content/bad.vsl")}, VSL_STATUS_INVALID_DATA, 0);
    reject({{str("content/bad.vslb"), {}, VSL_PACKAGE_VSLB}}, VSL_STATUS_INVALID_DATA, 0);
    reject({text("content/hidden.vsl")}, VSL_STATUS_NOT_FOUND, 0);
    reject({scene, text("content/missing.vsl")}, VSL_STATUS_NOT_FOUND, 1);
}

void run() {
    CHECK(!vsl_get_api(2, VSL_MODULE_BASE, sizeof buffers, &buffers));
    CHECK(!vsl_get_api(2, VSL_MODULE_REPOSITORY, sizeof repos, &repos));
    CHECK(!vsl_get_api(2, VSL_MODULE_SNAPSHOT, sizeof snapshots, &snapshots));
    CHECK(!vsl_get_api(2, VSL_MODULE_DOCUMENT, sizeof docs, &docs));
    CHECK(!vsl_get_api(2, VSL_MODULE_METADATA, sizeof metadata, &metadata));
    CHECK(!vsl_get_api(2, VSL_MODULE_PACKAGE, sizeof packages, &packages));
    auto* snapshot = fixture();
    vsl_context* ctx{};
    const vsl_context_options opts{sizeof opts, 0, 0, 0};
    CHECK(!docs.context_create(&opts, &ctx));
    errors(ctx, snapshot);
    vsl_package* pkg{};
    const vsl_package_input inputs[]{scene, meta, fragment, text("content/second.vsl"), text("content/ambiguous.vsl")};
    CHECK(!packages.create(ctx, snapshot, inputs, 5, &pkg, nullptr));
    snapshots.release(snapshot);
    vsl_package_metadata_api graph{};
    CHECK(!vsl_get_api(2, VSL_MODULE_PACKAGE_METADATA, sizeof graph, &graph));
    vsl_document* expanded{};
    CHECK(!graph.expand(ctx, pkg, 0, &expanded, nullptr));
    vsl_entry_id root{};
    vsl_mount_info mount{};
    CHECK(!docs.child_at(expanded, 0, 0, &root));
    CHECK(!metadata.mount_at(expanded, root, 0, &mount) && !mount.is_ref && view(mount.name) == "Private");
    docs.release(expanded);
    vsl_link_api linker{};
    CHECK(!vsl_get_api(2, VSL_MODULE_LINK, sizeof linker, &linker));
    vsl_links* links{};
    CHECK(!linker.scan(pkg, VSL_LINK_VALUE, &links));
    size_t edges{}, failed{};
    CHECK(!linker.count(links, &edges, &failed) && edges == 1 && !failed);
    vsl_binding edge{};
    CHECK(!linker.at(links, 0, &edge) && edge.source.input_index == 1 && edge.target.input_index == 0);
    linker.release(links);
    docs.context_release(ctx);
    CHECK(!packages.retain(pkg));
    packages.release(pkg);
    size_t size{};
    CHECK(!packages.count(pkg, &size) && size == 5);
    const auto space = str("/game/scene"), shared = str("/game/shared");
    const auto name = str("Scene"), other = str("Other"), digits = str("0");
    vsl_package_hit hit{};
    const auto imported = str("Imported");
    CHECK(!packages.resolve(pkg, 0, VSL_PACKAGE_ROOT, &imported, nullptr, 0, &hit) && hit.input_index == 2);
    CHECK(packages.resolve(pkg, 1, VSL_PACKAGE_ROOT, &imported, nullptr, 0, &hit) == VSL_STATUS_NOT_FOUND);
    CHECK(packages.resolve(pkg, 4, VSL_PACKAGE_ROOT, &imported, nullptr, 0, &hit) == VSL_STATUS_CONFLICT);
    CHECK(!packages.resolve(pkg, 0, VSL_PACKAGE_ROOT, &other, nullptr, 0, &hit) && hit.input_index == 1);
    CHECK(!packages.resolve(pkg, 0, VSL_PACKAGE_METADATA, &name, nullptr, 0, &hit) && hit.input_index == 1);
    CHECK(!packages.resolve(pkg, 1, VSL_PACKAGE_METADATA, &digits, nullptr, 0, &hit) && hit.input_index == 1);
    CHECK(packages.resolve(pkg, 4, VSL_PACKAGE_METADATA, &digits, nullptr, 0, &hit) == VSL_STATUS_NOT_FOUND);
    CHECK(!packages.find(pkg, &shared, VSL_PACKAGE_ROOT, &other, nullptr, 0, &hit) && hit.input_index == 2);
    CHECK(!packages.find(pkg, &space, VSL_PACKAGE_ROOT, &other, nullptr, 0, &hit) && hit.input_index == 1);
    CHECK(!packages.find(pkg, &space, VSL_PACKAGE_METADATA, &name, nullptr, 0, &hit) && hit.input_index == 1);
    CHECK(packages.find(pkg, &space, VSL_PACKAGE_METADATA, &digits, nullptr, 0, &hit) == VSL_STATUS_NOT_FOUND);
    CHECK(hit.input_index == SIZE_MAX && !hit.entry);
    vsl_package_source source{};
    vsl_document* doc{};
    for (size_t i = 0; i < 2; ++i) {
        vsl_entry_id id{};
        CHECK(!packages.local_metadata(pkg, i, &digits, &id));
        CHECK(!packages.at(pkg, i, &source, &doc));
        CHECK(view(source.package_name) == "/game/scene" && view(source.identity.provider) == "pack");
        CHECK(source.entry.mount_index == 1-i && view(source.entry.path) == view(inputs[i].path));
        CHECK(view(source.entry.source) == (i ? "meta.vslb" : "scene.vsl"));
        vsl_mount_info mount{};
        CHECK(!metadata.mount_at(doc, id, 0, &mount));
        CHECK(view(mount.name) == (i ? "Private" : "Local"));
        docs.release(doc);
    }
    CHECK(packages.at(pkg, 5, &source, &doc) == VSL_STATUS_RANGE && !doc);
    vsl_package_step steps[]{
        {VSL_PACKAGE_MEMBER, str("Rows"), 0}, {VSL_PACKAGE_INDEX, {}, 2}, {VSL_PACKAGE_MEMBER, str("`A#1/B`"), 0}
    };
    auto find = [&] { return packages.find(pkg, &space, VSL_PACKAGE_ROOT, &name, steps, 3, &hit); };
    steps[1] = {VSL_PACKAGE_MEMBER, str("Row"), 0};
    CHECK(find() == VSL_STATUS_TYPE);
    steps[1] = {VSL_PACKAGE_INDEX, {}, 3};
    CHECK(find() == VSL_STATUS_RANGE);
    steps[1].index = 1;
    CHECK(find() == VSL_STATUS_TYPE);
    steps[1].index = 2;
    CHECK(!find() && hit.input_index == 0);
    CHECK(hit.entry == edge.target.entry);
    CHECK(!packages.at(pkg, hit.input_index, &source, &doc));
    packages.release(pkg);
    vsl_entry_info entry{};
    CHECK(!docs.read(doc, hit.entry, &entry) && entry.int_value == 42);
    docs.release(doc);
}
}

int main() try {
    run();
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
