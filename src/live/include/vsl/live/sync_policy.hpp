#pragma once

#include "vsl/model/arena.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace vsl::live {

enum class CommitMode : u8 { Immediate, Staged, Barrier };
enum class FallbackMode : u8 { DefaultLod, Placeholder, Fail };
enum class OrderMode : u8 { None, Sequence, Dependency };
enum class PrefetchMode : u8 { Budget, Viewport, Eager };
enum class VerifyMode : u8 { None, Size, Digest };
enum class CoalesceMode : u8 { None, Latest, Batch };
enum class ResolveState : u8 { Pending, Streaming, Ready, Failed };
enum class WatermarkStatus : u8 { Ready, Waiting, EpochMismatch };

struct StateWatermark {
    u64 epoch = 0;
    u64 revision = 0;

    bool operator==(const StateWatermark&) const = default;

    constexpr WatermarkStatus check(StateWatermark current) const noexcept {
        if (current.epoch != epoch) return WatermarkStatus::EpochMismatch;
        return current.revision >= revision ? WatermarkStatus::Ready : WatermarkStatus::Waiting;
    }
};

struct SyncPolicy {
    CommitMode commit = CommitMode::Barrier;
    FallbackMode fallback = FallbackMode::Fail;
    OrderMode order = OrderMode::Dependency;
    PrefetchMode prefetch = PrefetchMode::Eager;
    VerifyMode verify = VerifyMode::Digest;
    CoalesceMode coalesce = CoalesceMode::None;
    u32 priority = 0;
    u32 batch_window_ms = 0;
    size_t frame_budget_bytes = 0;

    static constexpr SyncPolicy realtime() noexcept {
        return {CommitMode::Immediate, FallbackMode::DefaultLod, OrderMode::None,
                PrefetchMode::Budget, VerifyMode::Size, CoalesceMode::Latest, 100, 0,
                2 * 1024 * 1024};
    }

    static constexpr SyncPolicy stream() noexcept {
        return {CommitMode::Staged, FallbackMode::Placeholder, OrderMode::Sequence,
                PrefetchMode::Viewport, VerifyMode::Digest, CoalesceMode::Batch, 50, 32, 0};
    }

    static constexpr SyncPolicy strict() noexcept {
        return {CommitMode::Barrier, FallbackMode::Fail, OrderMode::Dependency,
                PrefetchMode::Eager, VerifyMode::Digest, CoalesceMode::None, 0, 0, 0};
    }
};

struct ResourceHint {
    u32 width = 0;
    u32 height = 0;
    u64 raw_size = 0;
    u32 priority = 0;
};

struct ResolveUpdate {
    ResolveState state = ResolveState::Pending;
    u64 seq = 0;
    StateWatermark watermark{};
    std::string_view id;
    std::string_view error;
};

using ResolveObserver = std::function<void(const ResolveUpdate&)>;

class SyncPolicyRegistry {
public:
    SyncPolicyRegistry() {
        register_policy("realtime", SyncPolicy::realtime());
        register_policy("stream", SyncPolicy::stream());
        register_policy("strict", SyncPolicy::strict());
    }

    void register_policy(std::string name, SyncPolicy policy) {
        policies_.insert_or_assign(std::move(name), policy);
    }

    const SyncPolicy* find(std::string_view name) const {
        auto it = policies_.find(std::string(name));
        return it == policies_.end() ? nullptr : &it->second;
    }

    SyncPolicy resolve_or(std::string_view name, SyncPolicy fallback) const {
        const auto* p = find(name);
        return p ? *p : fallback;
    }

private:
    std::unordered_map<std::string, SyncPolicy> policies_;
};

}  // namespace vsl::live
