#include <vsl/wire/vslb.hpp>
#include <vsl/wire/pack_view.hpp>
#include <vsl/rules/command_view.hpp>
#include <vsl/runtime/runtime.h>
#include <chrono>
#include <cstdio>
#ifndef _WIN32
#include <sys/resource.h>
#endif

extern "C" int measure_runtime(const char* path, const char* member) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto* asset = vsl_runtime_open(path, member);
    const auto elapsed = std::chrono::duration<double,std::micro>(Clock::now()-start).count();
    if (!asset) return 1;
    std::size_t bytes = 0;
    const auto* p = vsl_runtime_bytes(asset, &bytes);
    auto graph = vsl::wire::VslbView::open_verified({p,bytes});
    if (!graph.is_aligned() || !graph.has_index() || graph.has_source() || graph.has_spans()) return 2;
    std::printf("open_us=%.2f bytes=%zu entries=%u", elapsed, bytes, graph.entry_count());
#ifndef _WIN32
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#ifdef __APPLE__
        usage.ru_maxrss /= 1024;
#endif
        std::printf(" peak_rss_kib=%ld", usage.ru_maxrss);
    }
#endif
    std::puts("");
    vsl_runtime_close(asset);
    return 0;
}
