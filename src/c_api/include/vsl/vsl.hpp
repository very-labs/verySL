#pragma once

#include <vsl/vsl_artifact.h>
#include <vsl/vsl_delivery.h>
#include <vsl/vsl_compose.h>
#include <vsl/vsl_edit.h>
#include <vsl/vsl_host.h>
#include <vsl/vsl_link.h>
#include <vsl/vsl_named.h>
#include <vsl/vsl_policy.h>
#include <vsl/vsl_package_metadata.h>
#include <vsl/vsl_publish.h>
#include <vsl/vsl_schema.h>
#include <vsl/vsl_temporal.h>
#include <vsl/vsl_workspace.h>
#include <cstdint>
#include <string_view>
#include <utility>

namespace vsl::sdk {
namespace detail {
template<class T> struct module;
#define VSL_SDK_TABLE(name, id) template<> struct module<vsl_##name##_api> { \
    static constexpr std::uint32_t value = VSL_MODULE_##id; };
VSL_SDK_TABLE(base, BASE)
VSL_SDK_TABLE(document, DOCUMENT)
VSL_SDK_TABLE(codec, CODEC)
VSL_SDK_TABLE(metadata, METADATA)
VSL_SDK_TABLE(builder, BUILDER)
VSL_SDK_TABLE(patch, PATCH)
VSL_SDK_TABLE(repository, REPOSITORY)
VSL_SDK_TABLE(transaction, TRANSACTION)
VSL_SDK_TABLE(publish, PUBLISH)
VSL_SDK_TABLE(snapshot, SNAPSHOT)
VSL_SDK_TABLE(package, PACKAGE)
VSL_SDK_TABLE(workspace, WORKSPACE)
VSL_SDK_TABLE(link, LINK)
VSL_SDK_TABLE(package_metadata, PACKAGE_METADATA)
VSL_SDK_TABLE(schema, SCHEMA)
VSL_SDK_TABLE(compose, COMPOSE)
VSL_SDK_TABLE(temporal, TEMPORAL)
VSL_SDK_TABLE(artifact, ARTIFACT)
VSL_SDK_TABLE(artifact_build, ARTIFACT_BUILD)
VSL_SDK_TABLE(host, HOST)
VSL_SDK_TABLE(live, LIVE)
VSL_SDK_TABLE(shape, SHAPE)
VSL_SDK_TABLE(named, NAMED)
VSL_SDK_TABLE(policy, POLICY)
VSL_SDK_TABLE(delivery, DELIVERY)
VSL_SDK_TABLE(delivery_build, DELIVERY_BUILD)
#undef VSL_SDK_TABLE
}

template<class Table>
[[nodiscard]] vsl_status load(Table& table) noexcept {
    table = {};
    return vsl_get_api(VSL_API_MAJOR, detail::module<Table>::value, sizeof table, &table);
}

constexpr vsl_string text(std::string_view value) noexcept { return {value.data(), value.size()}; }
constexpr std::string_view view(vsl_string value) noexcept {
    return value.data && value.size ? std::string_view(value.data, value.size) : std::string_view{};
}

template<class T>
class owner {
    using deleter = void (VSL_CALL *)(T*);
    deleter drop_;
    T* ptr_;
public:
    explicit owner(deleter drop, T* ptr = nullptr) noexcept : drop_(drop), ptr_(ptr) {}
    owner(const owner&) = delete;
    owner& operator=(const owner&) = delete;
    owner(owner&& other) noexcept : drop_(other.drop_), ptr_(other.release()) {}
    owner& operator=(owner&& other) noexcept {
        if (this != &other) {
            reset();
            drop_ = other.drop_;
            ptr_ = other.release();
        }
        return *this;
    }
    ~owner() { reset(); }
    [[nodiscard]] T* get() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    [[nodiscard]] T* release() noexcept { return std::exchange(ptr_, nullptr); }
    void reset() noexcept { if (ptr_ && drop_) drop_(release()); else ptr_ = nullptr; }
    [[nodiscard]] T** put() noexcept { reset(); return &ptr_; }
};
template<class T> owner(void (VSL_CALL *)(T*), T* = nullptr) -> owner<T>;
}
