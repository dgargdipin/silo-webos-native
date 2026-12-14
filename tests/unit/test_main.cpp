#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>

#include "alloc_counter.hpp"

// One counting allocator for the whole unit binary: two test files that both
// claimed the global operators would not link, and a file-local counter could
// not see a background thread's traffic.
namespace {
std::atomic<std::size_t> g_allocations{0};
} // namespace

namespace testsupport {
std::size_t testAllocationCount() noexcept {
    return g_allocations.load(std::memory_order_relaxed);
}
} // namespace testsupport

void* operator new(std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
