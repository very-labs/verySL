#pragma once

#include <atomic>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace vsl::perf {

/// Opt-in performance counters, gated by the `VSL_PERF` environment variable.
///
/// Disabled by default: `enabled()` is one cached bool check and every counter
/// update sits behind it, so a normal run pays nothing beyond that check.
/// When enabled, `report()` prints a summary.
bool enabled();

/// One instrumented site. Thread-safe via atomics.
struct Counter {
    std::atomic<std::int64_t> count{0};
    std::atomic<std::int64_t> ns{0};
    std::atomic<std::int64_t> bytes{0};
};

/// Process-wide counter registry keyed by name.
Counter& counter(const char* name);

/// RAII timer: accumulates count + elapsed time into `counter(name)`.
class Scope {
public:
    explicit Scope(const char* name);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    void add_bytes(std::int64_t n) { bytes_ += n; }

private:
    const char* name_;
    std::int64_t bytes_ = 0;
    std::int64_t start_ns_ = 0;
    bool active_ = false;
};

/// Reset all counters (used by tests and long-running tools between phases).
void reset();

/// Print a summary of every counter with a non-zero count.
void report(std::ostream& os);

/// Names of all registered counters, sorted (for tests).
std::vector<std::string> names();

}  // namespace vsl::perf
