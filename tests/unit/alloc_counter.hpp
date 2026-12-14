#pragma once

#include <cstddef>

// The unit binary replaces the global allocation operators once (test_main.cpp)
// so a "this path allocates nothing" claim is measured, not asserted.
namespace testsupport {

std::size_t testAllocationCount() noexcept;

} // namespace testsupport
