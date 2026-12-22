#include <cstddef>
#include <cstdlib>
#include <new>

namespace {
thread_local size_t countdown = 0;
thread_local bool fired = false;
thread_local size_t allocated = 0;
}

extern "C" void fail_nth(size_t n) {
    countdown = n;
    fired = false;
    allocated = 0;
}
extern "C" size_t allocated_bytes() { return allocated; }
extern "C" int stop_failure() {
    countdown = 0;
    return fired;
}

void* operator new(size_t size) {
    allocated += size;
    if (countdown && !--countdown) {
        fired = true;
        throw std::bad_alloc();
    }
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
