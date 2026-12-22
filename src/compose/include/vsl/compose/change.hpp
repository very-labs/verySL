#pragma once
#include "vsl/model/arena.hpp"
#include <string>
#include <variant>
#include <vector>

namespace vsl::compose {
using Scalar = std::variant<i64, double, std::string>;
struct Instance {
    u64 id = 0;
    std::string prototype;
    bool operator==(const Instance&) const = default;
};
struct SetField {
    u64 id;
    std::string field;
    Scalar value;
    bool operator==(const SetField&) const = default;
};
struct ResetField {
    u64 id;
    std::string field;
    bool operator==(const ResetField&) const = default;
};
struct Splice {
    std::string list;
    u32 start, remove;
    std::vector<Instance> insert;
    bool operator==(const Splice&) const = default;
};
struct Move {
    u64 id;
    std::string list;
    u32 index; // Destination after removal.
    bool operator==(const Move&) const = default;
};
struct AppendText {
    u64 id;
    std::string field;
    u64 offset;
    std::string suffix;
    bool operator==(const AppendText&) const = default;
};
struct ReplaceRange {
    u64 id;
    std::string field;
    u64 offset, remove;
    std::string text;
    bool operator==(const ReplaceRange&) const = default;
};
struct InsertRange {
    u64 id;
    std::string field;
    u64 offset;
    std::string text;
    bool operator==(const InsertRange&) const = default;
};
struct EraseRange {
    u64 id;
    std::string field;
    u64 offset, remove;
    bool operator==(const EraseRange&) const = default;
};
using Change = std::variant<SetField, ResetField, Splice, Move, AppendText, ReplaceRange, InsertRange, EraseRange>;
using ChangeSet = std::vector<Change>;
} // namespace vsl::compose
