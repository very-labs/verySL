#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/sema/uid.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace vsl::sema {

struct AbiOptions {
    /// Include decorator values when contract-bearing, e.g. `#[Range{ min, max }]`.
    bool include_decorator_values = false;
    /// Include scalar / string values. Off by default; values are data, not ABI.
    bool include_values = false;
};

struct EntityAbi {
    std::string canonical_path;
    u32 entry_id = 0;
    std::string uid;
    u64 abi = 0;
};

/// Per-entry ABI: the entry's own interface shell, excluding its descendants.
std::vector<EntityAbi> abi_entities(const Model& m, const AbiOptions& opts = {});

/// File-level ABI hash over the package and every entity ABI in canonical order.
///
/// Included: package path, canonical paths, explicit UIDs, declared types,
/// type-argument shapes, parameter shapes, tail kinds and typed tail type
/// names, and decorator type names plus bag field names.
/// Excluded: scalar/string values, decorator bag values (unless opted in),
/// spans, source text, comments.
u64 abi_hash(const Model& m, const AbiOptions& opts = {});

enum class ChangeClass : u8 {
    Identical,  // model_hash equal
    Cosmetic,   // model differs, ABI identical
    Breaking,   // ABI differs
};

/// Classify a change for an ABI gate: a value-only edit is cosmetic, an
/// interface edit is breaking.
ChangeClass classify_change(const Model& before, const Model& after,
                            const AbiOptions& opts = {});

const char* change_class_name(ChangeClass c);

}  // namespace vsl::sema
