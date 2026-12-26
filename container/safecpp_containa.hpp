/*
 * Copyright 2026 Rutlang / ClapDB Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Bridges rutlang-ai/safecpp (checked_arithmetic, byte_span, range_int, trap)
// into Containa with zero C++ stdlib runtime dependencies, full -fno-exceptions
// compatibility, and cold-path trap checks.

#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <type_traits>
#include <version>

#if !defined(CONTAINA_USE_SAFECPP) && defined(RE2_USE_SAFECPP)
#define CONTAINA_USE_SAFECPP 1
#endif

#if defined(CONTAINA_USE_SAFECPP)
#include "safecpp/byte_span.h"
#include "safecpp/checked_arithmetic.h"
#include "safecpp/checked_index_range.h"
#include "safecpp/integer_conversion.h"
#include "safecpp/integer_types.h"
#include "safecpp/range_int.h"
#include "safecpp/trap.h"
#endif

namespace stdb::container::safe {

[[noreturn, gnu::cold, gnu::noinline]] inline void trap() noexcept {
#if defined(CONTAINA_USE_SAFECPP)
    SAFECPP_TRAP("containa invariant violation");
#elif defined(__GNUC__) || defined(__clang__)
    __builtin_trap();
#else
    std::abort();
#endif
}

[[nodiscard, gnu::always_inline]] constexpr bool checked_add_size(std::size_t a, std::size_t b,
                                                                  std::size_t* out) noexcept {
#if defined(CONTAINA_USE_SAFECPP)
    return !safecpp::add_overflow(a, b, out);
#elif defined(__GNUC__) || defined(__clang__)
    return !__builtin_add_overflow(a, b, out);
#else
    if (b > (std::numeric_limits<std::size_t>::max)() - a) {
        return false;
    }
    *out = a + b;
    return true;
#endif
}

[[nodiscard, gnu::always_inline]] constexpr bool checked_sub_size(std::size_t a, std::size_t b,
                                                                  std::size_t* out) noexcept {
#if defined(CONTAINA_USE_SAFECPP)
    return !safecpp::sub_overflow(a, b, out);
#elif defined(__GNUC__) || defined(__clang__)
    return !__builtin_sub_overflow(a, b, out);
#else
    if (b > a) {
        return false;
    }
    *out = a - b;
    return true;
#endif
}

[[nodiscard, gnu::always_inline]] constexpr bool checked_mul_size(std::size_t a, std::size_t b,
                                                                  std::size_t* out) noexcept {
#if defined(CONTAINA_USE_SAFECPP)
    return !safecpp::mul_overflow(a, b, out);
#elif defined(__GNUC__) || defined(__clang__)
    return !__builtin_mul_overflow(a, b, out);
#else
    if (a != 0 && b > (std::numeric_limits<std::size_t>::max)() / a) {
        return false;
    }
    *out = a * b;
    return true;
#endif
}

[[nodiscard, gnu::always_inline]] constexpr std::size_t checked_add_or_trap(std::size_t a, std::size_t b) noexcept {
    std::size_t out = 0;
    if (!checked_add_size(a, b, &out)) [[unlikely]] {
        trap();
    }
    return out;
}

[[nodiscard, gnu::always_inline]] constexpr std::size_t checked_sub_or_trap(std::size_t a, std::size_t b) noexcept {
    std::size_t out = 0;
    if (!checked_sub_size(a, b, &out)) [[unlikely]] {
        trap();
    }
    return out;
}

[[nodiscard, gnu::always_inline]] constexpr std::size_t checked_mul_or_trap(std::size_t a, std::size_t b) noexcept {
    std::size_t out = 0;
    if (!checked_mul_size(a, b, &out)) [[unlikely]] {
        trap();
    }
    return out;
}

template <typename T>
[[nodiscard, gnu::always_inline]] constexpr std::size_t checked_byte_size(std::size_t count) noexcept {
    return checked_mul_or_trap(count, sizeof(T));
}

template <typename T>
[[nodiscard, gnu::always_inline]] constexpr std::size_t checked_range_count(const T* first, const T* last) noexcept {
    if (last < first) [[unlikely]] {
        trap();
    }
    return static_cast<std::size_t>(last - first);
}

// C++26 saturation arithmetic wrappers (using <numeric> std::saturating_* when available)
template <typename T>
requires std::is_integral_v<T>
[[nodiscard, gnu::always_inline]] constexpr auto saturating_add(T a, T b) noexcept -> T {
#if defined(__cpp_lib_saturation_arithmetic) && __cpp_lib_saturation_arithmetic >= 202603L
    return std::saturating_add(a, b);
#elif defined(__cpp_lib_saturation_arithmetic)
    return std::add_sat(a, b);
#else
    if constexpr (std::is_unsigned_v<T>) {
        constexpr T kMax = (std::numeric_limits<T>::max)();
        return b > kMax - a ? kMax : static_cast<T>(a + b);
    } else {
        constexpr T kMax = (std::numeric_limits<T>::max)();
        constexpr T kMin = (std::numeric_limits<T>::min)();
        if (b > 0 && a > kMax - b) return kMax;
        if (b < 0 && a < kMin - b) return kMin;
        return static_cast<T>(a + b);
    }
#endif
}

template <typename T>
requires std::is_integral_v<T>
[[nodiscard, gnu::always_inline]] constexpr auto saturating_sub(T a, T b) noexcept -> T {
#if defined(__cpp_lib_saturation_arithmetic) && __cpp_lib_saturation_arithmetic >= 202603L
    return std::saturating_sub(a, b);
#elif defined(__cpp_lib_saturation_arithmetic)
    return std::sub_sat(a, b);
#else
    if constexpr (std::is_unsigned_v<T>) {
        return a < b ? T{0} : static_cast<T>(a - b);
    } else {
        constexpr T kMax = (std::numeric_limits<T>::max)();
        constexpr T kMin = (std::numeric_limits<T>::min)();
        if (b < 0 && a > kMax + b) return kMax;
        if (b > 0 && a < kMin + b) return kMin;
        return static_cast<T>(a - b);
    }
#endif
}

template <typename T>
requires std::is_integral_v<T>
[[nodiscard, gnu::always_inline]] constexpr auto saturating_mul(T a, T b) noexcept -> T {
#if defined(__cpp_lib_saturation_arithmetic) && __cpp_lib_saturation_arithmetic >= 202603L
    return std::saturating_mul(a, b);
#elif defined(__cpp_lib_saturation_arithmetic)
    return std::mul_sat(a, b);
#else
    if constexpr (std::is_unsigned_v<T>) {
        constexpr T kMax = (std::numeric_limits<T>::max)();
        return (a != 0 && b > kMax / a) ? kMax : static_cast<T>(a * b);
    } else {
        T out{};
        if (!__builtin_mul_overflow(a, b, &out)) return out;
        return ((a < 0) == (b < 0)) ? (std::numeric_limits<T>::max)() : (std::numeric_limits<T>::min)();
    }
#endif
}

[[nodiscard, gnu::always_inline]] inline bool ptr_within(const void* base, std::size_t capacity_bytes, const void* ptr,
                                                         std::size_t len_bytes) noexcept {
#if defined(CONTAINA_USE_SAFECPP)
    return safecpp::byte_span_within(static_cast<const char*>(base), capacity_bytes, static_cast<const char*>(ptr),
                                     len_bytes);
#else
    const auto base_addr = reinterpret_cast<std::uintptr_t>(base);
    const auto ptr_addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (ptr_addr < base_addr) return false;
    const auto off = ptr_addr - base_addr;
    return off <= capacity_bytes && len_bytes <= capacity_bytes - off;
#endif
}

[[noreturn, gnu::cold, gnu::noinline]] inline void throw_out_of_range(const char* msg) {
#if defined(__cpp_exceptions)
    throw std::out_of_range(msg);
#else
    (void)msg;
    trap();
#endif
}

[[noreturn, gnu::cold, gnu::noinline]] inline void throw_length_error(const char* msg) {
#if defined(__cpp_exceptions)
    throw std::length_error(msg);
#else
    (void)msg;
    trap();
#endif
}

[[noreturn, gnu::cold, gnu::noinline]] inline void throw_bad_alloc() {
#if defined(__cpp_exceptions)
    throw std::bad_alloc();
#else
    trap();
#endif
}

}  // namespace stdb::container::safe

#if defined(CONTAINA_USE_SAFECPP)
#define CONTAINA_CHECK(cond)                                  \
    do {                                                      \
        if (!(cond)) [[unlikely]] {                           \
            SAFECPP_TRAP("containa check failed: %s", #cond); \
        }                                                     \
    } while (0)
#else
#define CONTAINA_CHECK(cond) assert((cond))
#endif

#define CONTAINA_THROW_OUT_OF_RANGE(msg) ::stdb::container::safe::throw_out_of_range(msg)
#define CONTAINA_THROW_LENGTH_ERROR(msg) ::stdb::container::safe::throw_length_error(msg)
#define CONTAINA_THROW_BAD_ALLOC() ::stdb::container::safe::throw_bad_alloc()
