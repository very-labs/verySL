#include "vsl/vsl_base.h"
#include "abi_internal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

struct vsl_buffer {
    std::atomic<uint32_t> refs{1};
    std::unique_ptr<uint8_t[]> bytes;
    size_t size = 0;
};

namespace {
const char* VSL_CALL status_name(vsl_status status) noexcept {
    static constexpr const char* names[] = {
        "OK", "ARGUMENT", "ABI_MISMATCH", "UNSUPPORTED", "BUFFER_TOO_SMALL", "NO_MEMORY",
        "NOT_FOUND", "TYPE", "RANGE", "INVALID_DATA", "PERMISSION", "OFFLINE", "CONFLICT",
        "CANCELLED", "OUTCOME_UNKNOWN", "INTERNAL"
    };
    static_assert(sizeof(names) / sizeof(*names) == VSL_STATUS_INTERNAL + 1);
    return status >= 0 && status <= VSL_STATUS_INTERNAL ? names[status] : "UNKNOWN";
}

vsl_status VSL_CALL copy(const vsl_bytes* source, vsl_buffer** out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    if (!source || (source->size && !source->data)) return VSL_STATUS_ARGUMENT;
    if (source->size > static_cast<size_t>(std::numeric_limits<ptrdiff_t>::max())) return VSL_STATUS_RANGE;
    try {
        auto buffer = std::make_unique<vsl_buffer>();
        if (source->size) {
            buffer->bytes = std::make_unique_for_overwrite<uint8_t[]>(source->size);
            std::memcpy(buffer->bytes.get(), source->data, source->size);
        }
        buffer->size = source->size;
        *out = buffer.release();
        return VSL_STATUS_OK;
    } catch (const std::bad_alloc&) {
        return VSL_STATUS_NO_MEMORY;
    } catch (...) {
        return VSL_STATUS_INTERNAL;
    }
}

vsl_status VSL_CALL view(const vsl_buffer* buffer, vsl_bytes* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = buffer ? vsl_bytes{buffer->bytes.get(), buffer->size} : vsl_bytes{};
    return buffer ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
}

const vsl_base_api& vsl::abi::base_api() noexcept {
    static constexpr vsl_base_api base = {
        {sizeof(vsl_base_api), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_BASE},
        status_name, copy, retain<vsl_buffer>, release<vsl_buffer>, view
    };
    return base;
}

extern "C" vsl_status VSL_CALL vsl_get_api(uint32_t major, uint32_t module,
                                           size_t table_size, void* out_table) {
    if (!out_table) return VSL_STATUS_ARGUMENT;
    if (major != VSL_API_MAJOR) return VSL_STATUS_ABI_MISMATCH;
    auto publish = [&](const auto& table) -> vsl_status {
        if (table_size < sizeof(table)) return VSL_STATUS_BUFFER_TOO_SMALL;
        std::memcpy(out_table, &table, sizeof(table));
        return VSL_STATUS_OK;
    };
    switch (module) {
        case VSL_MODULE_BASE: return publish(vsl::abi::base_api());
        case VSL_MODULE_DOCUMENT: return publish(vsl::abi::document_api());
        case VSL_MODULE_ARTIFACT: return publish(vsl::abi::artifact_api());
        case VSL_MODULE_HOST: return publish(vsl::abi::host_api());
        case VSL_MODULE_LIVE: return publish(vsl::abi::live_api());
        case VSL_MODULE_SCHEMA: return publish(vsl::abi::schema_api());
        case VSL_MODULE_SHAPE: return publish(vsl::abi::shape_api());
        case VSL_MODULE_POLICY: return publish(vsl::abi::policy_api());
        case VSL_MODULE_DELIVERY: return publish(vsl::abi::delivery_api());
#ifndef VSL_OFFLINE_ONLY
        case VSL_MODULE_DELIVERY_BUILD: return publish(vsl::abi::delivery_build_api());
        case VSL_MODULE_ARTIFACT_BUILD: return publish(vsl::abi::artifact_build_api());
        case VSL_MODULE_CODEC: return publish(vsl::abi::codec_api());
        case VSL_MODULE_METADATA: return publish(vsl::abi::metadata_api());
        case VSL_MODULE_BUILDER: return publish(vsl::abi::builder_api());
        case VSL_MODULE_PATCH: return publish(vsl::abi::patch_api());
        case VSL_MODULE_REPOSITORY: return publish(vsl::abi::repository_api());
        case VSL_MODULE_TRANSACTION: return publish(vsl::abi::transaction_api());
        case VSL_MODULE_PUBLISH: return publish(vsl::abi::publish_api());
        case VSL_MODULE_SNAPSHOT: return publish(vsl::abi::snapshot_api());
        case VSL_MODULE_PACKAGE: return publish(vsl::abi::package_api());
        case VSL_MODULE_WORKSPACE: return publish(vsl::abi::workspace_api());
        case VSL_MODULE_LINK: return publish(vsl::abi::link_api());
        case VSL_MODULE_PACKAGE_METADATA: return publish(vsl::abi::package_metadata_api());
        case VSL_MODULE_NAMED: return publish(vsl::abi::named_api());
        case VSL_MODULE_COMPOSE: return publish(vsl::abi::compose_api());
        case VSL_MODULE_TEMPORAL: return publish(vsl::abi::temporal_api());
#endif
        default: return VSL_STATUS_UNSUPPORTED;
    }
}
