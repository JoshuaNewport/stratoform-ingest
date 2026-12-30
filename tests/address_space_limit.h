#pragma once

#include <cstddef>
#include <sys/resource.h>

#if defined(__SANITIZE_ADDRESS__)
#define SCI_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SCI_TEST_ASAN 1
#endif
#endif

namespace sci_test {

// Caps this process's address space, so a test fails when the code under test
// asks for far too much memory. Does nothing under AddressSanitizer, which
// reserves terabytes of address space for itself and cannot run with a cap.
inline void limitAddressSpace(std::size_t bytes) {
#ifndef SCI_TEST_ASAN
    const rlimit cap{bytes, bytes};
    setrlimit(RLIMIT_AS, &cap);
#else
    (void)bytes;
#endif
}

}  // namespace sci_test
