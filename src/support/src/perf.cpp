#include "vsl/support/perf.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <ostream>
#include <vector>

namespace vsl::perf {

namespace {

std::mutex& registry_mu() {
    static std::mutex m;
    return m;
}

std::map<std::string, Counter*>& registry() {
    static std::map<std::string, Counter*> r;
    return r;
}

std::int64_t now_ns() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               clock::now().time_since_epoch())
        .count();
}

}  // namespace

bool enabled() {
    static const bool on = [] {
        const char* v = std::getenv("VSL_PERF");
        return v && v[0] == '1';
    }();
    return on;
}

Counter& counter(const char* name) {
    std::lock_guard<std::mutex> lk(registry_mu());
    auto& r = registry();
    auto it = r.find(name);
    if (it != r.end()) return *it->second;
    auto* c = new Counter();
    r.emplace(name, c);
    return *c;
}

Scope::Scope(const char* name) : name_(name) {
    active_ = enabled();
    if (active_) start_ns_ = now_ns();
}

Scope::~Scope() {
    if (!active_) return;
    Counter& c = counter(name_);
    c.count.fetch_add(1, std::memory_order_relaxed);
    c.ns.fetch_add(now_ns() - start_ns_, std::memory_order_relaxed);
    if (bytes_ != 0) c.bytes.fetch_add(bytes_, std::memory_order_relaxed);
}

void reset() {
    std::lock_guard<std::mutex> lk(registry_mu());
    for (auto& [_, c] : registry()) {
        c->count.store(0, std::memory_order_relaxed);
        c->ns.store(0, std::memory_order_relaxed);
        c->bytes.store(0, std::memory_order_relaxed);
    }
}

std::vector<std::string> names() {
    std::lock_guard<std::mutex> lk(registry_mu());
    std::vector<std::string> out;
    out.reserve(registry().size());
    for (const auto& [n, _] : registry()) out.push_back(n);
    return out;
}

void report(std::ostream& os) {
    if (!enabled()) {
        os << "[perf] disabled (set VSL_PERF=1)\n";
        return;
    }
    std::lock_guard<std::mutex> lk(registry_mu());
    std::vector<std::pair<std::string, Counter*>> rows(registry().begin(), registry().end());
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    os << "[perf] counters\n";
    for (const auto& [name, c] : rows) {
        const std::int64_t n = c->count.load(std::memory_order_relaxed);
        if (n == 0) continue;
        const std::int64_t ns = c->ns.load(std::memory_order_relaxed);
        const std::int64_t bytes = c->bytes.load(std::memory_order_relaxed);
        os << "  " << name << ": count=" << n << " total_ms=" << (ns / 1000000)
           << " avg_us=" << (n > 0 ? (ns / 1000) / n : 0);
        if (bytes != 0) os << " bytes=" << bytes;
        os << "\n";
    }
}

}  // namespace vsl::perf
