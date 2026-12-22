#pragma once

#include <vsl/vsl_edit.h>
#include <vsl/vsl_publish.h>
#include <vsl/vsl_snapshot.h>
#include <vsl/vsl_package.h>
#include <vsl/vsl_workspace.h>
#include <vsl/vsl_link.h>
#include <vsl/vsl_named.h>
#include <vsl/vsl_policy.h>
#include <vsl/vsl_package_metadata.h>
#include <vsl/vsl_schema.h>
#include <vsl/vsl_compose.h>
#include <vsl/vsl_temporal.h>
#include <vsl/vsl_artifact.h>
#include <vsl/vsl_delivery.h>
#include <vsl/vsl_host.h>
#include <atomic>
#include <cstdint>
#include <new>
#include <stdexcept>

namespace vsl::abi {
const vsl_base_api& base_api() noexcept;
const vsl_document_api& document_api() noexcept;
const vsl_codec_api& codec_api() noexcept;
const vsl_metadata_api& metadata_api() noexcept;
const vsl_builder_api& builder_api() noexcept;
const vsl_patch_api& patch_api() noexcept;
const vsl_repository_api& repository_api() noexcept;
const vsl_transaction_api& transaction_api() noexcept;
const vsl_publish_api& publish_api() noexcept;
const vsl_snapshot_api& snapshot_api() noexcept;
const vsl_package_api& package_api() noexcept;
const vsl_workspace_api& workspace_api() noexcept;
const vsl_link_api& link_api() noexcept;
const vsl_package_metadata_api& package_metadata_api() noexcept;
const vsl_schema_api& schema_api() noexcept;
const vsl_shape_api& shape_api() noexcept;
const vsl_named_api& named_api() noexcept;
const vsl_policy_api& policy_api() noexcept;
const vsl_compose_api& compose_api() noexcept;
const vsl_temporal_api& temporal_api() noexcept;
const vsl_artifact_api& artifact_api() noexcept;
const vsl_artifact_build_api& artifact_build_api() noexcept;
const vsl_delivery_api& delivery_api() noexcept;
const vsl_delivery_build_api& delivery_build_api() noexcept;
const vsl_host_api& host_api() noexcept;
const vsl_live_api& live_api() noexcept;

template<class F> vsl_status guarded(F f) noexcept {
    try { return f(); }
    catch (const std::bad_alloc&) { return VSL_STATUS_NO_MEMORY; }
    catch (const std::length_error&) { return VSL_STATUS_RANGE; }
    catch (const std::runtime_error&) { return VSL_STATUS_INVALID_DATA; }
    catch (const std::logic_error&) { return VSL_STATUS_INVALID_DATA; }
    catch (...) { return VSL_STATUS_INTERNAL; }
}

template<class T, class F> vsl_status output(T** out, F f) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    return guarded(f);
}

template<class T> vsl_status VSL_CALL retain(T* handle) noexcept {
    if (!handle) return VSL_STATUS_ARGUMENT;
    auto refs = handle->refs.load(std::memory_order_relaxed);
    do {
        if (refs == UINT32_MAX) return VSL_STATUS_RANGE;
    } while (!handle->refs.compare_exchange_weak(refs, refs + 1, std::memory_order_relaxed));
    return VSL_STATUS_OK;
}

template<class T> void VSL_CALL release(T* handle) noexcept {
    if (handle && handle->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete handle;
}
}
