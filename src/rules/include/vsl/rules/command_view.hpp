#pragma once

#include "vsl/model/arena.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// Keep the existing public field types without importing the compiler graph.
namespace vsl::sema { enum class EdgeKind : u8; }

namespace vsl::rules {
enum class Stage : u8;

// VSLC v1 wire values. The writer checks these against the compiler enums.
namespace command_wire {
inline constexpr u8 kCommandMagic[4] = {'V', 'S', 'L', 'C'};
inline constexpr sema::EdgeKind kDataIn{0}, kFlowOut{1}, kInOut{2}, kDecorate{3};
inline constexpr Stage kNormalize{1}, kPreview{2}, kExpand{3}, kLower{4};

constexpr bool valid_command_edge(u8 raw) noexcept {
    return raw >= static_cast<u8>(kDataIn) && raw <= static_cast<u8>(kDecorate);
}

constexpr bool valid_command_stage(u8 raw) noexcept {
    return raw >= static_cast<u8>(kNormalize) && raw <= static_cast<u8>(kLower);
}
}  // namespace command_wire

inline constexpr u16 kCommandStreamVersion = 1;
inline constexpr size_t kCommandStreamHeaderBytes = 16;

/// Sequential variable-length inline command tags.
/// Each record occupies only its 1-byte tag + exact payload bytes (zero padding).
enum class CommandOpKind : u8 {
    EmitNode = 1,
    EmitEdge = 2,
    SetParam = 3,
    LowerOp = 4,
    Diagnostic = 5,
    StageMarker = 6,
};

/// Zero-copy view of a single decoded variable-length command record.
/// All `std::string_view` slices point directly into the backing command stream buffer.
struct CommandView {
    CommandOpKind kind = CommandOpKind::EmitNode;

    // Node / edge identifiers
    u32 node_id = 0;
    u32 from_id = 0;
    u32 to_id = 0;
    sema::EdgeKind edge_kind = command_wire::kFlowOut;
    Stage stage = command_wire::kNormalize;

    // Inline UTF-8 slices (zero heap allocation)
    std::string_view name;         // EmitNode: name | SetParam: key | LowerOp: target_op | StageMarker: label
    std::string_view type_name;    // EmitNode: type_name | SetParam: value
    std::string_view origin_path;  // EmitNode / Diagnostic: origin_path
    std::string_view rule_id;      // EmitNode / Diagnostic: rule_id
    std::string_view code;         // Diagnostic: code
    std::string_view message;      // Diagnostic: message

    // LowerOp inline parameter list (zero-copy sub-span, parsed on demand)
    u32 param_count = 0;
    std::span<const u8> params_blob;

    /// Iterate `LowerOp` `(key, value)` pairs without allocating.
    /// Callback signature: `void(std::string_view key, std::string_view value)`.
    template <typename Fn>
    bool for_each_param(Fn&& fn) const;
};

/// Zero-copy, O(n) pre-verified sequential reader for VSLC v1 command streams.
class CommandStreamView {
public:
    static bool is_command_stream(std::span<const u8> bytes) noexcept;

    /// Verify header and every variable-length record in a single O(n) linear pass.
    /// Returns true on success; on failure returns false and writes `err_out`.
    static bool open_verified(std::span<const u8> bytes,
                              CommandStreamView& out,
                              std::string* err_out = nullptr);

    bool verified() const noexcept { return verified_; }
    u16 version() const noexcept { return version_; }
    u16 flags() const noexcept { return flags_; }
    u32 op_count() const noexcept { return op_count_; }
    size_t byte_size() const noexcept { return bytes_.size(); }

    /// Sequential cursor over a verified command stream (zero allocations).
    class Cursor {
    public:
        Cursor() = default;
        explicit Cursor(std::span<const u8> payload, u32 op_count)
            : payload_(payload), remaining_(op_count) {}

        bool has_next() const noexcept { return remaining_ > 0; }
        bool next(CommandView& out) noexcept;

    private:
        std::span<const u8> payload_;
        size_t pos_ = 0;
        u32 remaining_ = 0;
    };

    Cursor cursor() const noexcept {
        if (!verified_) return Cursor{};
        return Cursor(bytes_.subspan(kCommandStreamHeaderBytes), op_count_);
    }

    /// Walk every command in order without allocating.
    /// Callback signature: `void(const CommandView&)`.
    template <typename Fn>
    u32 for_each(Fn&& fn) const {
        u32 count = 0;
        Cursor c = cursor();
        CommandView cmd;
        while (c.next(cmd)) {
            fn(cmd);
            ++count;
        }
        return count;
    }

private:
    std::span<const u8> bytes_;
    u16 version_ = 0;
    u16 flags_ = 0;
    u32 op_count_ = 0;
    bool verified_ = false;
};

namespace detail {
bool read_uleb32_raw(std::span<const u8> buf, size_t& pos, u32& out) noexcept;
bool read_str_raw(std::span<const u8> buf, size_t& pos, std::string_view& out) noexcept;
}  // namespace detail

template <typename Fn>
bool CommandView::for_each_param(Fn&& fn) const {
    if (kind != CommandOpKind::LowerOp) return false;
    size_t pos = 0;
    for (u32 i = 0; i < param_count; ++i) {
        std::string_view k;
        std::string_view v;
        if (!detail::read_str_raw(params_blob, pos, k)) return false;
        if (!detail::read_str_raw(params_blob, pos, v)) return false;
        fn(k, v);
    }
    return pos == params_blob.size();
}

}  // namespace vsl::rules
