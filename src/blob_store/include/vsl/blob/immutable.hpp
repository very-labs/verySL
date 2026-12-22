#pragma once
#include <vsl/blob/store.hpp>
#include <filesystem>

namespace vsl::blob {
// Keep this file immutable for all outstanding readers and views. The caller
// supplies trusted metadata. Use verify() when the full digest must be checked.
Reader open_immutable(const std::filesystem::path&, BlobRef, const StoreOptions& = {});
}
