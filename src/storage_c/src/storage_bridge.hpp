#pragma once
#include <vsl/storage/persistent.hpp>
#include <vsl/vsl_storage_c.h>

struct VslStoragePublisher { vsl::storage::PersistentPublisher value; vsl::compose::Scalar scratch{}; };
struct VslStorageReplica { vsl::storage::PersistentReplica value; vsl::compose::Scalar scratch{}; };

namespace vsl::storage_c {
void open(const VslStorageOptions*, const VslLiveSchema*, const VslStorageLimits*, VslStoragePublisher**, storage::Options);
void open(const VslStorageOptions*, const VslLiveSchema*, const VslStorageLimits*, VslStorageReplica**, storage::Options);
}
