#include "vsl/support/parallel.hpp"
#include "vsl/support/perf.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

// ---------------------------------------------------------------------------
// perf
// ---------------------------------------------------------------------------
static void test_perf_counters() {
    // Registration is unconditional; only accumulation is gated.
    auto& c = vsl::perf::counter("test.site");
    const std::int64_t before = c.count.load();
    {
        vsl::perf::Scope s("test.site");
        s.add_bytes(128);
    }
    if (vsl::perf::enabled()) {
        check(c.count.load() == before + 1, "enabled: Scope increments count");
        check(c.bytes.load() >= 128, "enabled: Scope records bytes");
    } else {
        check(c.count.load() == before, "disabled: Scope does not accumulate");
    }

    vsl::perf::reset();
    check(c.count.load() == 0 && c.ns.load() == 0 && c.bytes.load() == 0,
          "reset clears a counter");

    const auto names = vsl::perf::names();
    check(std::find(names.begin(), names.end(), "test.site") != names.end(),
          "registered counter appears in names()");
    check(std::is_sorted(names.begin(), names.end()), "names() is sorted");

    std::ostringstream os;
    vsl::perf::report(os);
    check(!os.str().empty(), "report writes something");
    if (!vsl::perf::enabled()) {
        check(os.str().find("disabled") != std::string::npos,
              "report says counters are disabled");
    }
}

// ---------------------------------------------------------------------------
// parallel::for_each
// ---------------------------------------------------------------------------
static void test_parallel_visits_every_index() {
    const std::size_t n = 1000;
    std::vector<std::atomic<int>> hits(n);
    for (auto& h : hits) h.store(0);

    const auto r = vsl::parallel::for_each(n, 4, [&](std::size_t i) { hits[i].fetch_add(1); });
    check(r.ok(), "no errors");
    check(r.completed == n, "all indices completed");
    bool all_once = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (hits[i].load() != 1) all_once = false;
    }
    check(all_once, "every index ran exactly once");
}

static void test_parallel_edge_cases() {
    check(vsl::parallel::for_each(0, 4, [](std::size_t) {}).completed == 0,
          "n == 0 completes nothing");
    check(vsl::parallel::for_each(10, 4, nullptr).completed == 0,
          "null fn completes nothing");

    // Below the inline threshold the caller thread does the work.
    std::atomic<int> sum{0};
    const auto r = vsl::parallel::for_each(10, 8, [&](std::size_t) { sum.fetch_add(1); });
    check(r.completed == 10 && sum.load() == 10, "small job runs inline and completes");

    check(vsl::parallel::default_thread_count() >= 1, "default thread count is at least 1");
}

static void test_parallel_captures_exceptions() {
    const std::size_t n = 500;
    std::atomic<int> ran{0};
    const auto r = vsl::parallel::for_each(n, 4, [&](std::size_t i) {
        ran.fetch_add(1);
        if (i % 100 == 0) throw std::runtime_error("boom " + std::to_string(i));
    });
    check(ran.load() == static_cast<int>(n), "a throwing index does not stop the others");
    check(!r.ok(), "errors are reported");
    check(r.errors.size() == 5, "one error per throwing index");
    check(r.completed == n - 5, "completed excludes the failures");

    bool saw_boom = false;
    for (const auto& e : r.errors) {
        if (e.find("boom") != std::string::npos) saw_boom = true;
    }
    check(saw_boom, "error text is preserved");
}

static void test_parallel_more_threads_than_items() {
    std::atomic<int> count{0};
    const auto r = vsl::parallel::for_each(3, 64, [&](std::size_t) { count.fetch_add(1); });
    check(r.ok() && count.load() == 3, "thread count is clamped to the item count");
}

int main() {
    test_perf_counters();
    test_parallel_visits_every_index();
    test_parallel_edge_cases();
    test_parallel_captures_exceptions();
    test_parallel_more_threads_than_items();

    std::cout << "Support (perf + parallel) tests: " << g_pass << " passed, " << g_fail
              << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
