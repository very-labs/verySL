#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace vsl::parallel {

/// Default worker count: hardware concurrency, clamped to at least 1.
std::size_t default_thread_count();

struct ParallelResult {
    std::size_t completed = 0;
    std::vector<std::string> errors;  // one message per failing index, in index order
    bool ok() const { return errors.empty(); }
};

/// Run `fn(i)` for every i in [0, n) across `threads` workers and block until done.
///
/// Indices are distributed contiguously, so a caller can rely on locality. An
/// exception thrown by `fn` is captured and reported in `errors` rather than
/// terminating the process; other indices still run.
///
/// `threads == 0` uses `default_thread_count()`. `n == 0` returns immediately.
/// For small `n`, work runs inline on the calling thread to avoid pool overhead.
ParallelResult for_each(std::size_t n, std::size_t threads,
                        const std::function<void(std::size_t)>& fn);

/// Inline threshold: below this many items, for_each runs on the caller thread.
inline constexpr std::size_t kInlineThreshold = 64;

}  // namespace vsl::parallel
