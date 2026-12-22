#include <vsl/vsl.hpp>
#include <type_traits>
#include <utility>

namespace {
struct Token {};
int drops = 0;
void VSL_CALL drop(Token*) { ++drops; }
template<class T> bool probe() {
    T t{};
    const auto id = vsl::sdk::detail::module<T>::value;
    const auto status = vsl::sdk::load(t);
#ifdef TEST_OFFLINE
    if (id > 2 && id != 15 && id != 18 && id != 20 && id != 21 && id != 22 && id != 24 && id != 25)
        return status == VSL_STATUS_UNSUPPORTED && !t.header.struct_size;
#endif
    return !status && t.header.module == id && t.header.struct_size == sizeof t;
}
template<class... T> bool all() { return (probe<T>() && ...); }
}

int main() {
    using namespace vsl::sdk;
    if (!all<vsl_base_api, vsl_document_api, vsl_codec_api, vsl_metadata_api, vsl_builder_api,
             vsl_patch_api, vsl_repository_api, vsl_transaction_api, vsl_publish_api, vsl_snapshot_api,
             vsl_package_api, vsl_workspace_api, vsl_link_api, vsl_package_metadata_api, vsl_schema_api,
             vsl_compose_api, vsl_temporal_api, vsl_artifact_api, vsl_artifact_build_api, vsl_host_api,
             vsl_live_api, vsl_shape_api, vsl_named_api, vsl_policy_api, vsl_delivery_api, vsl_delivery_build_api>()) return 1;
    static_assert(view(text({"a\0b", 3})).size() == 3 && view({}).empty());
    Token a, b;
    {
        owner first(drop, &a), second(drop, &b);
        static_assert(!std::is_copy_constructible_v<decltype(first)>);
        second = std::move(first);
        owner third(std::move(second));
        if (drops != 1 || first || second || third.get() != &a) return 2;
        if (third.release() != &a || third) return 3;
        *first.put() = &a;
        if (*first.put() || drops != 2) return 4;
        *third.put() = &b;
    }
    return drops != 3;
}
