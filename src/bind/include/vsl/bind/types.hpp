#pragma once

#include "vsl/model/arena.hpp"
#include "vsl/model/xxh3.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace vsl::bind {

using i32 = std::int32_t;
using TypeId = u64;
using FieldId = u64;
using ObjectId = u64;
using GroupId = u64;
using ObserverId = u64;
using ChunkId = u64;
using InterestMask = u64;

inline constexpr InterestMask kInterestAll = ~InterestMask{0};
inline constexpr u32 kInvalidFieldIndex = 0xFFFFFFFFu;
inline constexpr u32 kInvalidSlotIndex = 0xFFFFFFFFu;

enum class SyncDirection : u8 {
    None = 0,
    MemoryToVsl = 1u << 0,
    VslToMemory = 1u << 1,
    Bidirectional = MemoryToVsl | VslToMemory,
};

constexpr SyncDirection operator|(SyncDirection a, SyncDirection b) noexcept {
    return static_cast<SyncDirection>(static_cast<u8>(a) | static_cast<u8>(b));
}

constexpr SyncDirection operator&(SyncDirection a, SyncDirection b) noexcept {
    return static_cast<SyncDirection>(static_cast<u8>(a) & static_cast<u8>(b));
}

constexpr bool has_direction(SyncDirection mask, SyncDirection flag) noexcept {
    return (static_cast<u8>(mask) & static_cast<u8>(flag)) == static_cast<u8>(flag);
}

enum class FieldKind : u8 {
    Bool,
    I32,
    I64,
    U32,
    U64,
    F32,
    F64,
    String,
    Bytes,
    Custom,
};

constexpr size_t field_element_size(FieldKind kind) noexcept {
    switch (kind) {
        case FieldKind::Bool: return sizeof(u8);
        case FieldKind::I32: return sizeof(i32);
        case FieldKind::I64: return sizeof(i64);
        case FieldKind::U32: return sizeof(u32);
        case FieldKind::U64: return sizeof(u64);
        case FieldKind::F32: return sizeof(float);
        case FieldKind::F64: return sizeof(double);
        case FieldKind::String: return sizeof(std::string);
        case FieldKind::Bytes: return sizeof(std::vector<u8>);
        case FieldKind::Custom: return 0;
    }
    return 0;
}

constexpr bool is_pod_field(FieldKind kind) noexcept {
    return kind != FieldKind::String && kind != FieldKind::Bytes && kind != FieldKind::Custom;
}

enum class ComparePolicy : u8 {
    BitExact,
    Epsilon,
};

enum class FieldFlags : u8 {
    None = 0,
    InitialOnly = 1u << 0,
    NoPoll = 1u << 1,
};

constexpr FieldFlags operator|(FieldFlags a, FieldFlags b) noexcept {
    return static_cast<FieldFlags>(static_cast<u8>(a) | static_cast<u8>(b));
}

constexpr FieldFlags operator&(FieldFlags a, FieldFlags b) noexcept {
    return static_cast<FieldFlags>(static_cast<u8>(a) & static_cast<u8>(b));
}

constexpr bool has_flag(FieldFlags mask, FieldFlags flag) noexcept {
    return (static_cast<u8>(mask) & static_cast<u8>(flag)) == static_cast<u8>(flag);
}

enum class SchedulePolicy : u8 {
    RoundRobin,
    Priority,
};

using Value = std::variant<std::monostate, bool, i64, u64, double, std::string, std::vector<u8>>;

inline TypeId make_type_id(std::string_view name) noexcept {
    return xxh3_64(name.data(), name.size(), 0x56534C5459504531ull);
}

inline FieldId make_field_id(std::string_view path) noexcept {
    return xxh3_64(path.data(), path.size(), 0x56534C4649454C44ull);
}

inline GroupId make_group_id(std::string_view name) noexcept {
    return xxh3_64(name.data(), name.size(), 0x56534C47524F5550ull);
}

inline ChunkId make_chunk_id(std::string_view name) noexcept {
    return xxh3_64(name.data(), name.size(), 0x56534C4348554E4Bull);
}

class ChangeMask {
public:
    ChangeMask() = default;

    explicit ChangeMask(size_t bit_count) { resize(bit_count); }

    void resize(size_t bit_count) {
        bits_ = bit_count;
        if (bit_count <= 64) {
            overflow_.clear();
        } else {
            const size_t words = (bit_count + 63u) / 64u;
            overflow_.assign(words - 1u, 0u);
        }
        clear();
    }

    void clear() noexcept {
        inline_word_ = 0;
        for (u64& w : overflow_) w = 0;
    }

    void set(size_t idx) {
        if (idx >= bits_) {
            const size_t need_words = (idx / 64u) + 1u;
            bits_ = idx + 1u;
            if (need_words > 1u && overflow_.size() < need_words - 1u) {
                overflow_.resize(need_words - 1u, 0u);
            }
        }
        if (idx < 64u) {
            inline_word_ |= (u64{1} << idx);
        } else {
            overflow_[(idx / 64u) - 1u] |= (u64{1} << (idx & 63u));
        }
    }

    void reset(size_t idx) noexcept {
        if (idx >= bits_) return;
        if (idx < 64u) {
            inline_word_ &= ~(u64{1} << idx);
        } else {
            overflow_[(idx / 64u) - 1u] &= ~(u64{1} << (idx & 63u));
        }
    }

    bool test(size_t idx) const noexcept {
        if (idx >= bits_) return false;
        if (idx < 64u) return (inline_word_ & (u64{1} << idx)) != 0;
        return (overflow_[(idx / 64u) - 1u] & (u64{1} << (idx & 63u))) != 0;
    }

    bool any() const noexcept {
        if (inline_word_ != 0) return true;
        for (u64 w : overflow_) {
            if (w != 0) return true;
        }
        return false;
    }

    size_t count() const noexcept {
        size_t total = static_cast<size_t>(std::popcount(inline_word_));
        for (u64 w : overflow_) {
            total += static_cast<size_t>(std::popcount(w));
        }
        return total;
    }

    size_t bit_capacity() const noexcept { return bits_; }

    void merge_from(const ChangeMask& other) {
        if (other.bits_ > bits_) {
            const size_t old_bits = bits_;
            const u64 saved_inline = inline_word_;
            std::vector<u64> saved_overflow = overflow_;
            resize(other.bits_);
            inline_word_ = saved_inline;
            for (size_t i = 0; i < saved_overflow.size(); ++i) overflow_[i] = saved_overflow[i];
            if (old_bits > bits_) bits_ = old_bits;
        }
        inline_word_ |= other.inline_word_;
        for (size_t i = 0; i < other.overflow_.size(); ++i) {
            overflow_[i] |= other.overflow_[i];
        }
    }

    template <class Fn>
    void for_each_set(Fn&& fn) const {
        scan_word(inline_word_, 0, fn);
        for (size_t i = 0; i < overflow_.size(); ++i) {
            scan_word(overflow_[i], (i + 1u) * 64u, fn);
        }
    }

private:
    template <class Fn>
    static void scan_word(u64 w, size_t base, Fn&& fn) {
        while (w != 0) {
            const size_t bit = static_cast<size_t>(std::countr_zero(w));
            fn(base + bit);
            w &= (w - 1u);
        }
    }

    size_t bits_ = 0;
    u64 inline_word_ = 0;
    std::vector<u64> overflow_;
};

struct FieldDelta {
    u32 field_index = kInvalidFieldIndex;
    FieldId field_id = 0;
    std::string field_path;
    Value value;
};

struct ObjectDiff {
    ObjectId object_id = 0;
    TypeId type_id = 0;
    ChangeMask mask;
    std::vector<FieldDelta> fields;
};

struct SyncDiff {
    std::vector<ObjectDiff> objects;

    bool empty() const noexcept { return objects.empty(); }
    size_t field_count() const noexcept {
        size_t total = 0;
        for (const auto& obj : objects) total += obj.fields.size();
        return total;
    }
};

}  // namespace vsl::bind
