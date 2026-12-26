#include "vsl/live/sync.hpp"
#include "vsl/live/sync_policy.hpp"

#include <cstdlib>
#include <iostream>
#include <vector>

using namespace vsl::live;

static void check(bool ok, const char* msg) {
    if (!ok) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

static StateWatermark watermark_of(const Ack& ack) noexcept {
    return {ack.epoch, ack.revision};
}

int main() {
    constexpr auto rt = SyncPolicy::realtime();
    constexpr auto st = SyncPolicy::stream();
    constexpr auto sx = SyncPolicy::strict();

    static_assert(rt.coalesce == CoalesceMode::Latest);
    static_assert(rt.commit == CommitMode::Immediate);
    static_assert(rt.fallback == FallbackMode::DefaultLod);
    static_assert(st.coalesce == CoalesceMode::Batch);
    static_assert(st.commit == CommitMode::Staged);
    static_assert(st.batch_window_ms == 32);
    static_assert(sx.coalesce == CoalesceMode::None);
    static_assert(sx.commit == CommitMode::Barrier);

    SyncPolicyRegistry reg;
    check(reg.find("realtime") != nullptr, "realtime preset");
    check(reg.find("stream") != nullptr, "stream preset");
    check(reg.find("strict") != nullptr, "strict preset");
    check(reg.find("missing") == nullptr, "missing preset");
    check(reg.resolve_or("missing", st).coalesce == CoalesceMode::Batch, "resolve_or fallback");

    SyncPolicy custom = st;
    custom.priority = 77;
    reg.register_policy("custom", custom);
    check(reg.find("custom") != nullptr && reg.find("custom")->priority == 77, "custom preset");

    const Ack a{1, 2, 10, 0, 0};
    const StateWatermark target = watermark_of(a);
    check(target.check({2, 10}) == WatermarkStatus::Ready, "exact watermark");
    check(target.check({2, 15}) == WatermarkStatus::Ready, "ahead watermark");
    check(target.check({2, 9}) == WatermarkStatus::Waiting, "behind watermark");
    check(target.check({3, 99}) == WatermarkStatus::EpochMismatch, "epoch mismatch");

    std::vector<ResolveUpdate> seen;
    ResolveObserver obs = [&](const ResolveUpdate& u) { seen.push_back(u); };
    obs({ResolveState::Streaming, 1, target, "asset_a", {}});
    obs({ResolveState::Ready, 2, target, "asset_a", {}});
    check(seen.size() == 2, "observer count");
    check(seen[0].watermark == target, "observer watermark");
    check(seen[1].state == ResolveState::Ready, "observer state");

    std::cout << "test_sync_policy: ok\n";
    return 0;
}
