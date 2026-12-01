#pragma once

#include "types.hpp"
#include <cstdint>

#ifdef _M_X64
#ifdef _MSC_VER
extern "C" std::uint64_t __rdtsc();
#else
#include <immintrin.h>
#endif
#endif

namespace rx {
inline std::uint64_t get_tsc() {
#if defined(ARCH_ARM64)
  std::uint64_t r = 0;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(r));
  return r;
#elif defined(_M_X64)
  return __rdtsc();
#elif defined(ARCH_X64)
  return __builtin_ia32_rdtsc();
#else
#error "Missing rx::get_tsc() implementation"
#endif
}

// Convert a delay tuned in cycles of a ~3 GHz x86 TSC to get_tsc() ticks.
// The AArch64 generic timer is far slower than the CPU clock (commonly 19-25
// MHz), so using such constants directly makes every wait 100+ times longer.
inline std::uint64_t tsc_from_cycles(std::uint64_t cycles) {
#if defined(ARCH_ARM64)
  std::uint64_t freq = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  return cycles * freq / 3'000'000'000ull;
#else
  return cycles;
#endif
}
} // namespace rx
