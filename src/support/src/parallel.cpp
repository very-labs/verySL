#include "vsl/support/parallel.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>

namespace vsl::parallel {

std::size_t default_thread_count() {
    const unsigned hw = std::thread::hardware_concurrency();
    return hw == 0 ? 1u : static_cast<std::size_t>(hw);
}

ParallelResult for_each(std::size_t n, std::size_t threads,
                        const std::function<void(std::size_t)>& fn) {
    ParallelResult out;
    if (n == 0 || !fn) return out;

    // Small jobs are cheaper inline than spinning up a pool.
    if (n <= kInlineThreshold || threads == 1) {
        for (std::size_t i = 0; i < n; ++i) {
            try {
                fn(i);
            } catch (const std::exception& ex) {
                out.errors.push_back(ex.what());
            } catch (...) {
                out.errors.push_back("unknown exception");
            }
        }
        out.completed = n - out.errors.size();
        return out;
    }

    // `threads == 0` means "pick a sensible count" per the header; treating it as 1
    // silently turned every caller that passed 0 into a serial run.
    const std::size_t wanted = threads == 0 ? default_thread_count() : threads;
    const std::size_t workers = std::max<std::size_t>(1, std::min(wanted, n));
    std::vector<std::string> errs(n);
    std::vector<char> failed(n, 0);
    std::atomic<std::size_t> next{0};
    std::mutex err_mu;

    auto body = [&]() {
        while (true) {
            const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= n) return;
            try {
                fn(i);
            } catch (const std::exception& ex) {
                std::lock_guard<std::mutex> lk(err_mu);
                errs[i] = ex.what();
                failed[i] = 1;
            } catch (...) {
                std::lock_guard<std::mutex> lk(err_mu);
                errs[i] = "unknown exception";
                failed[i] = 1;
            }
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    struct JoinGuard {
        std::vector<std::thread>& threads;
        ~JoinGuard() {
            for (auto& t : threads) {
                if (t.joinable()) t.join();
            }
        }
    } join_guard{pool};
    for (std::size_t t = 1; t < workers; ++t) pool.emplace_back(body);
    body();  // calling thread participates
    for (auto& t : pool) {
        if (t.joinable()) t.join();
    }

    for (std::size_t i = 0; i < n; ++i) {
        if (failed[i]) out.errors.push_back(errs[i]);
    }
    out.completed = n - out.errors.size();
    return out;
}

}  // namespace vsl::parallel
