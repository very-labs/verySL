extern "C" {
#include <lore.h>
}
#include <vsl/vsl_publish.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + ": " #x); } while (0)
void check(vsl_status code, int line) {
    if (code) throw std::runtime_error(std::to_string(line) + ": status " + std::to_string(code));
}
#define OK(x) check((x), __LINE__)
std::string env(const char* name) {
    auto value = std::getenv(name);
    CHECK(value && *value);
    return value;
}
void create(const std::string& root, const std::string& url) {
    lore_global_args_t g{};
    g.repository_path = {root.data(), root.size()};
    lore_repository_create_args_t args{};
    args.repository_url = {url.data(), url.size()};
    args.use_shared_store = LORE_SHARED_STORE_MODE_DISABLED;
    int complete{};
    lore_event_callback_config_t cb{reinterpret_cast<uintptr_t>(&complete), [](const lore_event_t* e, uint64_t p) {
        if (e->tag == LORE_EVENT_COMPLETE && !e->complete.status)
            ++*reinterpret_cast<int*>(static_cast<uintptr_t>(p));
    }};
    CHECK(!lore_repository_create(&g, &args, cb) && complete == 1);
}
void run(std::string_view mode) {
    auto root = env("VSL_LORE_ROOT"), endpoint = env("VSL_LORE_ENDPOINT");
    CHECK(endpoint.starts_with("lore://127.0.0.1:") && endpoint.size() > 17);
    CHECK(endpoint.find_first_not_of("0123456789", 17) == endpoint.npos);
    if (mode == "init") create(root, endpoint + "/p4");
    vsl_base_api buffer{};
    vsl_repository_api api{};
    vsl_transaction_api writer{};
    vsl_publish_api pub{};
    OK(vsl_get_api(2, VSL_MODULE_BASE, sizeof buffer, &buffer));
    OK(vsl_get_api(2, VSL_MODULE_REPOSITORY, sizeof api, &api));
    OK(vsl_get_api(2, VSL_MODULE_TRANSACTION, sizeof writer, &writer));
    OK(vsl_get_api(2, VSL_MODULE_PUBLISH, sizeof pub, &pub));
    vsl_registry* reg{};
    OK(api.registry_create(&reg));
    const vsl_string name{"lore", 4};
    vsl_repo_options opts{sizeof opts, VSL_CAP_WRITE | VSL_CAP_PUBLISH, {root.data(), root.size()}, nullptr};
    vsl_remote_options remote{sizeof remote, {endpoint.data(), endpoint.size()}, {"tester", 6}};
    vsl_repository* repo{};
    OK(pub.open(reg, &name, &opts, &remote, &repo));
    api.registry_release(reg);
    const vsl_revision_spec head{VSL_REV_HEAD, {}};
    vsl_revision* previous{};
    vsl_revision_identity base{};
    if (mode != "init") {
        OK(api.resolve(repo, &head, &previous));
        OK(api.identity(previous, &base));
    }
    if (mode != "retry" && mode != "verify") {
        vsl_transaction* tx{};
        vsl_bytes empty{};
        OK(writer.begin(repo, &empty, &base.key, &tx));
        const vsl_string path{"nested/value", 12};
        const vsl_bytes data{reinterpret_cast<const uint8_t*>(mode.data()), mode.size()};
        OK(writer.put(tx, &path, &data));
        vsl_commit_result commit{};
        OK(writer.commit(tx, &commit));
        CHECK(commit.state == VSL_COMMITTED_LOCAL);
        writer.release(tx);
    }
    api.revision_release(previous);
    vsl_revision* current{};
    OK(api.resolve(repo, &head, &current));
    vsl_revision_identity id{};
    OK(api.identity(current, &id));
    if (mode == "retry" || mode == "verify") {
        vsl_blob* blob{};
        vsl_bytes bytes{};
        const vsl_string path{"nested/value", 12};
        OK(api.read(current, &path, &blob));
        OK(api.blob_view(blob, &bytes));
        CHECK(bytes.size == 7 && !std::memcmp(bytes.data, "offline", 7));
        api.blob_release(blob);
    }
    vsl_publish_result result{};
    auto status = pub.publish(current, &result);
    std::printf("%.*s status=%d state=%u attempted=%u push=%d probe=%d\n", int(mode.size()), mode.data(),
                status, result.state, result.attempted, result.push_status, result.probe_status);
    if (mode == "offline") {
        CHECK(status == VSL_STATUS_OFFLINE && !result.attempted && result.state == VSL_COMMITTED_LOCAL);
    } else {
        vsl_bytes key{};
        OK(buffer.buffer_view(result.remote_tip, &key));
        CHECK(key.size == id.key.size);
        if (mode == "diverge") {
            CHECK(status == VSL_STATUS_CONFLICT && result.state != VSL_PUBLISHED);
            CHECK(std::memcmp(key.data, id.key.data, key.size));
        } else {
            OK(status);
            CHECK(result.state == VSL_PUBLISHED && result.attempted == (mode != "verify") && !result.push_status);
            CHECK(!std::memcmp(key.data, id.key.data, key.size));
            buffer.buffer_release(result.remote_tip);
            OK(pub.publish(current, &result));
            CHECK(result.state == VSL_PUBLISHED && !result.attempted);
        }
    }
    buffer.buffer_release(result.remote_tip);
    api.revision_release(current);
    api.close(repo);
}
}
int main(int argc, char** argv) try {
    run(argc > 1 ? argv[1] : "init");
    return lore_shutdown() != 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
