#pragma once

#include "vsl/model/arena.hpp"

#include <vector>

namespace vsl {

struct HashTable {
    u64 model_hash = 0;
    std::vector<u64> entry_hashes;      // indexed by EntryId (0 = 0)
    std::vector<u64> container_hashes;  // indexed by ContainerId (0 = 0)
};

u64 hash_ref(const Model& m, u32 ref_id);
u64 hash_type(const Model& m, u32 type_id);
u64 hash_value(const Model& m, u32 val_id);
u64 hash_mount(const Model& m, u32 mount_id);
u64 hash_mounts(const Model& m, u32 off, u32 cnt);
u64 hash_tail(const Model& m, u32 tail_id);
u64 hash_container(const Model& m, u32 cont_id);
u64 hash_entry(const Model& m, u32 entry_id);
u64 hash_model(const Model& m);

/// Model hash from cached per-root Merkle hashes (aligned with m.root_entries).
/// Avoids re-hashing unchanged roots; false/0 if the vector size is wrong.
bool hash_model_with_roots(const Model& m, const std::vector<u64>& root_hashes, u64& out_hash);

/// Compute model_hash + Merkle hash arrays for all entries and containers in O(N).
HashTable compute_hashes(const Model& m);

}  // namespace vsl
