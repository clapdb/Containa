/*
 * Copyright 2025 ClapDB, Inc.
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

#pragma once

#include <array>
#include <bit>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <version>

#if defined(__AVX2__) || defined(__SSE2__)
#include <immintrin.h>
#endif

#include "safecpp_containa.hpp"

namespace stdb::container {

// Safety mode for container operations
enum class Safety
{
    Safe,
    Unsafe
};

// Maximum size for containers (to avoid overflow issues)
inline constexpr std::size_t kFastVectorMaxSize = std::size_t{1} << 48;

// Type traits - use is_trivially_copyable for aggressive optimization
template <typename T>
inline constexpr bool IsRelocatable = std::is_trivially_copyable_v<T>;

template <typename T>
inline constexpr bool NeedsCleanUp = !std::is_trivially_destructible_v<T>;

// Assert macro - completely removed in release builds
#ifdef NDEBUG
#define Assert(cond, msg) ((void)0)
#else
#define Assert(cond, msg) assert((cond) && (msg))
#endif

// Compiler hint for optimization
#if defined(__GNUC__) || defined(__clang__)
#define VECTRA_ASSUME(cond)                   \
    do {                                      \
        if (!(cond)) __builtin_unreachable(); \
    } while (0)
#define VECTRA_ALWAYS_INLINE [[gnu::always_inline]] inline
#elif defined(_MSC_VER)
#define VECTRA_ASSUME(cond) __assume(cond)
#define VECTRA_ALWAYS_INLINE __forceinline
#else
#define VECTRA_ASSUME(cond) ((void)0)
#define VECTRA_ALWAYS_INLINE inline
#endif

// C++26 capability macros (gracefully degrade on C++20/C++23)
#if __cplusplus > 202302L
#define CONTAINA_CPP26 1
#else
#define CONTAINA_CPP26 0
#endif

#if defined(__cpp_constexpr) && __cpp_constexpr >= 202406L
#define CONTAINA_CONSTEXPR26 constexpr
#else
#define CONTAINA_CONSTEXPR26
#endif

#if defined(__cpp_deleted_function) && __cpp_deleted_function >= 202403L
#define CONTAINA_DELETE(reason) = delete (reason)
#else
#define CONTAINA_DELETE(reason) = delete
#endif

// ============================================================================
// Optimized helper functions
// ============================================================================

// Value construct a range of elements (zero-initialize for POD types)
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void construct_range(T* first, T* last) {
    if (first == last) return;
    if (!std::is_constant_evaluated()) {
        if constexpr (std::is_trivially_default_constructible_v<T>) {
            // Zero-initialize for trivial types (matches std::vector behavior)
            const std::size_t count = safe::checked_range_count(first, last);
            std::memset(first, 0, safe::checked_byte_size<T>(count));
            return;
        }
    }
    if constexpr (std::is_trivially_default_constructible_v<T>) {
        for (T* p = first; p != last; ++p) *p = T{};
    } else {
        std::uninitialized_value_construct(first, last);
    }
}

// Construct a range with a value
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void construct_range_with_cref(T* first, T* last, const T& value) {
    if (first == last) return;
    if (!std::is_constant_evaluated()) {
        if constexpr (sizeof(T) == 1 && std::is_trivially_copyable_v<T>) {
            // Use memset for single-byte trivial types
            const std::size_t count = safe::checked_range_count(first, last);
            std::memset(first, *reinterpret_cast<const unsigned char*>(&value), count);
            return;
        }
    }
    if constexpr (std::is_trivially_copyable_v<T>) {
        for (T* p = first; p != last; ++p) *p = value;
    } else {
        std::uninitialized_fill(first, last, value);
    }
}

// Destroy a range of elements - no-op for trivially destructible
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void destroy_range(T* first, T* last) {
    if constexpr (NeedsCleanUp<T>) {
        std::destroy(first, last);
    }
    // No-op for trivially destructible types
}

// Destroy a single element - no-op for trivially destructible
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void destroy_ptr(T* ptr) {
    if constexpr (NeedsCleanUp<T>) {
        ptr->~T();
    }
    // No-op for trivially destructible types
}

// Copy construct at a location - optimized for trivial types
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void copy_cref(T* dst, const T& value) {
    if constexpr (std::is_trivially_copyable_v<T>) {
        *dst = value;
    } else {
        std::construct_at(dst, value);
    }
}

// Move construct at a location - optimized for trivial types
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void copy_value(T* dst, T&& value) {
    if constexpr (std::is_trivially_copyable_v<T>) {
        *dst = value;
    } else {
        std::construct_at(dst, std::move(value));
    }
}

// Copy a range to uninitialized memory (no overlap)
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void copy_range(T* dst, const T* src_first, const T* src_last) {
    if (src_first == src_last) return;
    if (!std::is_constant_evaluated()) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            const std::size_t count = safe::checked_range_count(src_first, src_last);
            std::memcpy(dst, src_first, safe::checked_byte_size<T>(count));
            return;
        }
    }
    if constexpr (std::is_trivially_copyable_v<T>) {
        for (const T* s = src_first; s != src_last; ++s, ++dst) *dst = *s;
    } else {
        std::uninitialized_copy(src_first, src_last, dst);
    }
}

// Copy from iterator to uninitialized memory
template <typename T, typename InputIt>
VECTRA_ALWAYS_INLINE constexpr void copy_from_iterator(T* dst, InputIt first, InputIt last) {
    if (first == last) return;
    if (!std::is_constant_evaluated()) {
        if constexpr (std::is_trivially_copyable_v<T> && std::is_same_v<InputIt, const T*>) {
            const std::size_t count = safe::checked_range_count(first, last);
            std::memcpy(dst, first, safe::checked_byte_size<T>(count));
            return;
        }
    }
    if constexpr (std::is_trivially_copyable_v<T>) {
        for (auto it = first; it != last; ++it, ++dst) *dst = *it;
    } else {
        std::uninitialized_copy(first, last, dst);
    }
}

// Move a range to uninitialized memory (no overlap)
// Source objects are left in moved-from state, caller must destroy them if needed
// Returns pointer past last destination element
template <typename T>
VECTRA_ALWAYS_INLINE constexpr T* move_range_without_overlap(T* dst, T* src_first, T* src_last) {
    if (src_first == src_last) return dst;
    std::size_t count = safe::checked_range_count(src_first, src_last);
    if (!std::is_constant_evaluated()) {
        if constexpr (IsRelocatable<T>) {
            std::memcpy(dst, src_first, safe::checked_byte_size<T>(count));
            return dst + count;
        }
    }
    if constexpr (std::is_trivially_copyable_v<T>) {
        for (std::size_t idx = 0; idx < count; ++idx) dst[idx] = src_first[idx];
        return dst + count;
    } else {
        return std::uninitialized_move(src_first, src_last, dst);
    }
}

// Move a range forward (handles overlap when dst < src, destroys source)
template <typename T>
VECTRA_ALWAYS_INLINE constexpr void move_range_forward(T* dst, T* src_first, T* src_last) {
    if (src_first == src_last) return;

    if (!std::is_constant_evaluated()) {
        if constexpr (IsRelocatable<T>) {
            std::size_t count = safe::checked_range_count(src_first, src_last);
            std::memmove(dst, src_first, safe::checked_byte_size<T>(count));
            return;
        }
    }
    if constexpr (std::is_trivially_copyable_v<T>) {
        T* d = dst;
        for (T* s = src_first; s != src_last; ++s, ++d) *d = *s;
    } else {
        // Forward move for overlapping ranges where dst < src
        T* d = dst;
        for (T* s = src_first; s != src_last; ++s, ++d) {
            std::construct_at(d, std::move(*s));
            if constexpr (NeedsCleanUp<T>) {
                s->~T();
            }
        }
    }
}

// ============================================================================
// SIMD namespace for optimized search, count, and compress-store operations
// ============================================================================
namespace simd {

template <typename T>
inline constexpr bool is_simd_comparable_v =
  std::is_integral_v<T> && (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);

namespace detail {

// 32-bit aligned LUT (8KB, fits in L1D) eliminates Port-5 vpmovzxbd shuffles in both
// compress_store8 (direct vpermd) and compress_store8_iota (fused memory-operand vpaddd).
consteval auto make_compress_lut_8x32() -> std::array<std::array<std::uint32_t, 8>, 256> {
    std::array<std::array<std::uint32_t, 8>, 256> lut{};
    for (std::uint32_t mask = 0; mask < 256U; ++mask) {
        std::uint32_t out = 0;
        for (std::uint32_t lane = 0; lane < 8U; ++lane) {
            if (((mask >> lane) & 1U) != 0U) {
                lut[mask][out++] = lane;
            }
        }
    }
    return lut;
}

consteval auto make_compress_lut_4x64() -> std::array<std::array<std::uint32_t, 8>, 16> {
    std::array<std::array<std::uint32_t, 8>, 16> lut{};
    for (std::uint32_t mask = 0; mask < 16U; ++mask) {
        std::uint32_t out = 0;
        for (std::uint32_t lane = 0; lane < 4U; ++lane) {
            if (((mask >> lane) & 1U) != 0U) {
                lut[mask][out * 2U] = lane * 2U;
                lut[mask][out * 2U + 1U] = lane * 2U + 1U;
                ++out;
            }
        }
    }
    return lut;
}

alignas(64) inline constexpr auto kCompressLut8x32 = make_compress_lut_8x32();
alignas(64) inline constexpr auto kCompressLut4x64 = make_compress_lut_4x64();

}  // namespace detail

// AVX2 / SSE2 accelerated linear search for 1/2/4/8-byte integral types (4x unrolled = 128B/branch).
template <typename T>
[[nodiscard]] constexpr auto simd_find(const T* data, std::size_t size,
                                       const T& value) noexcept(noexcept(data[0] == value)) -> std::size_t {
    std::size_t i = 0;
    if (!std::is_constant_evaluated()) {
        if constexpr (is_simd_comparable_v<T>) {
#if defined(__AVX2__)
            if constexpr (sizeof(T) == 1) {
                const __m256i needle = _mm256_set1_epi8(static_cast<char>(value));
                for (; i + 128 <= size; i += 128) {
                    const __m256i c0 =
                      _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle);
                    const __m256i c1 =
                      _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32)), needle);
                    const __m256i c2 =
                      _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 64)), needle);
                    const __m256i c3 =
                      _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 96)), needle);
                    const __m256i any = _mm256_or_si256(_mm256_or_si256(c0, c1), _mm256_or_si256(c2, c3));
                    if (_mm256_testz_si256(any, any) == 0) [[unlikely]] {
                        if (const auto m0 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c0)); m0 != 0U) {
                            return i + static_cast<std::size_t>(std::countr_zero(m0));
                        }
                        if (const auto m1 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c1)); m1 != 0U) {
                            return i + 32U + static_cast<std::size_t>(std::countr_zero(m1));
                        }
                        if (const auto m2 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c2)); m2 != 0U) {
                            return i + 64U + static_cast<std::size_t>(std::countr_zero(m2));
                        }
                        const auto m3 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c3));
                        return i + 96U + static_cast<std::size_t>(std::countr_zero(m3));
                    }
                }
                for (; i + 32 <= size; i += 32) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask =
                      static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, needle)));
                    if (mask != 0U) {
                        return i + static_cast<std::size_t>(std::countr_zero(mask));
                    }
                }
            } else if constexpr (sizeof(T) == 2) {
                const __m256i needle = _mm256_set1_epi16(static_cast<short>(value));
                for (; i + 64 <= size; i += 64) {
                    const __m256i c0 =
                      _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle);
                    const __m256i c1 =
                      _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 16)), needle);
                    const __m256i c2 =
                      _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32)), needle);
                    const __m256i c3 =
                      _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 48)), needle);
                    const __m256i any = _mm256_or_si256(_mm256_or_si256(c0, c1), _mm256_or_si256(c2, c3));
                    if (_mm256_testz_si256(any, any) == 0) [[unlikely]] {
                        if (const auto m0 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c0)); m0 != 0U) {
                            return i + (static_cast<std::size_t>(std::countr_zero(m0)) >> 1U);
                        }
                        if (const auto m1 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c1)); m1 != 0U) {
                            return i + 16U + (static_cast<std::size_t>(std::countr_zero(m1)) >> 1U);
                        }
                        if (const auto m2 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c2)); m2 != 0U) {
                            return i + 32U + (static_cast<std::size_t>(std::countr_zero(m2)) >> 1U);
                        }
                        const auto m3 = static_cast<std::uint32_t>(_mm256_movemask_epi8(c3));
                        return i + 48U + (static_cast<std::size_t>(std::countr_zero(m3)) >> 1U);
                    }
                }
                for (; i + 16 <= size; i += 16) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask =
                      static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(chunk, needle)));
                    if (mask != 0U) {
                        return i + (static_cast<std::size_t>(std::countr_zero(mask)) >> 1U);
                    }
                }
            } else if constexpr (sizeof(T) == 4) {
                const __m256i needle = _mm256_set1_epi32(static_cast<int>(value));
                // 4x unrolled (128B / 32 elements per branch) via OR + vptest
                for (; i + 32 <= size; i += 32) {
                    const __m256i c0 =
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle);
                    const __m256i c1 =
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 8)), needle);
                    const __m256i c2 =
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 16)), needle);
                    const __m256i c3 =
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 24)), needle);
                    const __m256i any = _mm256_or_si256(_mm256_or_si256(c0, c1), _mm256_or_si256(c2, c3));
                    if (_mm256_testz_si256(any, any) == 0) [[unlikely]] {
                        if (const auto m0 = static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(c0)));
                            m0 != 0U) {
                            return i + static_cast<std::size_t>(std::countr_zero(m0));
                        }
                        if (const auto m1 = static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(c1)));
                            m1 != 0U) {
                            return i + 8U + static_cast<std::size_t>(std::countr_zero(m1));
                        }
                        if (const auto m2 = static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(c2)));
                            m2 != 0U) {
                            return i + 16U + static_cast<std::size_t>(std::countr_zero(m2));
                        }
                        const auto m3 = static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(c3)));
                        return i + 24U + static_cast<std::size_t>(std::countr_zero(m3));
                    }
                }
                for (; i + 8 <= size; i += 8) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(
                      _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(chunk, needle))));
                    if (mask != 0U) {
                        return i + static_cast<std::size_t>(std::countr_zero(mask));
                    }
                }
            } else if constexpr (sizeof(T) == 8) {
                const __m256i needle = _mm256_set1_epi64x(static_cast<long long>(value));
                for (; i + 16 <= size; i += 16) {
                    const __m256i c0 =
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle);
                    const __m256i c1 =
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 4)), needle);
                    const __m256i c2 =
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 8)), needle);
                    const __m256i c3 =
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 12)), needle);
                    const __m256i any = _mm256_or_si256(_mm256_or_si256(c0, c1), _mm256_or_si256(c2, c3));
                    if (_mm256_testz_si256(any, any) == 0) [[unlikely]] {
                        if (const auto m0 = static_cast<std::uint32_t>(_mm256_movemask_pd(_mm256_castsi256_pd(c0)));
                            m0 != 0U) {
                            return i + static_cast<std::size_t>(std::countr_zero(m0));
                        }
                        if (const auto m1 = static_cast<std::uint32_t>(_mm256_movemask_pd(_mm256_castsi256_pd(c1)));
                            m1 != 0U) {
                            return i + 4U + static_cast<std::size_t>(std::countr_zero(m1));
                        }
                        if (const auto m2 = static_cast<std::uint32_t>(_mm256_movemask_pd(_mm256_castsi256_pd(c2)));
                            m2 != 0U) {
                            return i + 8U + static_cast<std::size_t>(std::countr_zero(m2));
                        }
                        const auto m3 = static_cast<std::uint32_t>(_mm256_movemask_pd(_mm256_castsi256_pd(c3)));
                        return i + 12U + static_cast<std::size_t>(std::countr_zero(m3));
                    }
                }
                for (; i + 4 <= size; i += 4) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(
                      _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(chunk, needle))));
                    if (mask != 0U) {
                        return i + static_cast<std::size_t>(std::countr_zero(mask));
                    }
                }
            }
#elif defined(__SSE2__)
            if constexpr (sizeof(T) == 1) {
                const __m128i needle = _mm_set1_epi8(static_cast<char>(value));
                for (; i + 16 <= size; i += 16) {
                    const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, needle)));
                    if (mask != 0U) {
                        return i + static_cast<std::size_t>(std::countr_zero(mask));
                    }
                }
            } else if constexpr (sizeof(T) == 2) {
                const __m128i needle = _mm_set1_epi16(static_cast<short>(value));
                for (; i + 8 <= size; i += 8) {
                    const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi16(chunk, needle)));
                    if (mask != 0U) {
                        return i + (static_cast<std::size_t>(std::countr_zero(mask)) >> 1U);
                    }
                }
            } else if constexpr (sizeof(T) == 4) {
                const __m128i needle = _mm_set1_epi32(static_cast<int>(value));
                for (; i + 4 <= size; i += 4) {
                    const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi32(chunk, needle)));
                    if (mask != 0U) {
                        return i + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2U);
                    }
                }
            }
#endif
        }
    }
    for (; i < size; ++i) {
        if (data[i] == value) return i;
    }
    return size;
}

// AVX2 / SSE2 accelerated equality count for 1/2/4/8-byte integral types.
template <typename T>
[[nodiscard]] constexpr auto simd_count(const T* data, std::size_t size,
                                        const T& value) noexcept(noexcept(data[0] == value)) -> std::size_t {
    std::size_t i = 0;
    std::size_t total = 0;
    if (!std::is_constant_evaluated()) {
        if constexpr (is_simd_comparable_v<T>) {
#if defined(__AVX2__)
            if constexpr (sizeof(T) == 1) {
                const __m256i needle = _mm256_set1_epi8(static_cast<char>(value));
                const __m256i zero = _mm256_setzero_si256();
                // Flush every 255 iterations (each 8-bit lane holds up to 255 without overflow)
                while (i + 128 <= size) {
                    const std::size_t block_end = std::min(size, i + 255U * 128U);
                    __m256i acc0 = zero;
                    __m256i acc1 = zero;
                    __m256i acc2 = zero;
                    __m256i acc3 = zero;
                    for (; i + 128 <= block_end; i += 128) {
                        acc0 = _mm256_sub_epi8(
                          acc0,
                          _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle));
                        acc1 = _mm256_sub_epi8(
                          acc1, _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32)),
                                                  needle));
                        acc2 = _mm256_sub_epi8(
                          acc2, _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 64)),
                                                  needle));
                        acc3 = _mm256_sub_epi8(
                          acc3, _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 96)),
                                                  needle));
                    }
                    const __m256i sad =
                      _mm256_add_epi64(_mm256_add_epi64(_mm256_sad_epu8(acc0, zero), _mm256_sad_epu8(acc1, zero)),
                                       _mm256_add_epi64(_mm256_sad_epu8(acc2, zero), _mm256_sad_epu8(acc3, zero)));
                    alignas(32) std::uint64_t lanes[4];
                    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), sad);
                    total += static_cast<std::size_t>(lanes[0] + lanes[1] + lanes[2] + lanes[3]);
                }
                for (; i + 32 <= size; i += 32) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask =
                      static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, needle)));
                    total += static_cast<std::size_t>(std::popcount(mask));
                }
            } else if constexpr (sizeof(T) == 2) {
                const __m256i needle = _mm256_set1_epi16(static_cast<short>(value));
                const __m256i ones16 = _mm256_set1_epi16(1);
                while (i + 64 <= size) {
                    const std::size_t block_end = std::min(size, i + 32767U * 64U);
                    __m256i acc0 = _mm256_setzero_si256();
                    __m256i acc1 = _mm256_setzero_si256();
                    __m256i acc2 = _mm256_setzero_si256();
                    __m256i acc3 = _mm256_setzero_si256();
                    for (; i + 64 <= block_end; i += 64) {
                        acc0 = _mm256_sub_epi16(
                          acc0,
                          _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle));
                        acc1 = _mm256_sub_epi16(
                          acc1, _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 16)),
                                                   needle));
                        acc2 = _mm256_sub_epi16(
                          acc2, _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32)),
                                                   needle));
                        acc3 = _mm256_sub_epi16(
                          acc3, _mm256_cmpeq_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 48)),
                                                   needle));
                    }
                    const __m256i sum32 = _mm256_add_epi32(
                      _mm256_add_epi32(_mm256_madd_epi16(acc0, ones16), _mm256_madd_epi16(acc1, ones16)),
                      _mm256_add_epi32(_mm256_madd_epi16(acc2, ones16), _mm256_madd_epi16(acc3, ones16)));
                    alignas(32) std::uint32_t lanes[8];
                    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), sum32);
                    for (std::uint32_t c : lanes) total += c;
                }
                for (; i + 16 <= size; i += 16) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask =
                      static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(chunk, needle)));
                    total += static_cast<std::size_t>(std::popcount(mask)) >> 1U;
                }
            } else if constexpr (sizeof(T) == 4) {
                const __m256i needle = _mm256_set1_epi32(static_cast<int>(value));
                // 4x unrolled register-accumulated AVX2 count (cmpeq returns -1 on match -> sub adds +1, zero
                // movemask/popcount)
                __m256i acc0 = _mm256_setzero_si256();
                __m256i acc1 = _mm256_setzero_si256();
                __m256i acc2 = _mm256_setzero_si256();
                __m256i acc3 = _mm256_setzero_si256();
                for (; i + 32 <= size; i += 32) {
                    acc0 = _mm256_sub_epi32(
                      acc0, _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle));
                    acc1 = _mm256_sub_epi32(
                      acc1,
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 8)), needle));
                    acc2 = _mm256_sub_epi32(
                      acc2,
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 16)), needle));
                    acc3 = _mm256_sub_epi32(
                      acc3,
                      _mm256_cmpeq_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 24)), needle));
                }
                const __m256i sum = _mm256_add_epi32(_mm256_add_epi32(acc0, acc1), _mm256_add_epi32(acc2, acc3));
                alignas(32) std::uint32_t lanes[8];
                _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), sum);
                for (std::uint32_t c : lanes) total += c;
                for (; i + 8 <= size; i += 8) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(
                      _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(chunk, needle))));
                    total += static_cast<std::size_t>(std::popcount(mask));
                }
            } else if constexpr (sizeof(T) == 8) {
                const __m256i needle = _mm256_set1_epi64x(static_cast<long long>(value));
                __m256i acc0 = _mm256_setzero_si256();
                __m256i acc1 = _mm256_setzero_si256();
                __m256i acc2 = _mm256_setzero_si256();
                __m256i acc3 = _mm256_setzero_si256();
                for (; i + 16 <= size; i += 16) {
                    acc0 = _mm256_sub_epi64(
                      acc0, _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i)), needle));
                    acc1 = _mm256_sub_epi64(
                      acc1,
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 4)), needle));
                    acc2 = _mm256_sub_epi64(
                      acc2,
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 8)), needle));
                    acc3 = _mm256_sub_epi64(
                      acc3,
                      _mm256_cmpeq_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 12)), needle));
                }
                const __m256i sum = _mm256_add_epi64(_mm256_add_epi64(acc0, acc1), _mm256_add_epi64(acc2, acc3));
                alignas(32) std::uint64_t lanes[4];
                _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), sum);
                for (std::uint64_t c : lanes) total += static_cast<std::size_t>(c);
                for (; i + 4 <= size; i += 4) {
                    const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(
                      _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(chunk, needle))));
                    total += static_cast<std::size_t>(std::popcount(mask));
                }
            }
#elif defined(__SSE2__)
            if constexpr (sizeof(T) == 1) {
                const __m128i needle = _mm_set1_epi8(static_cast<char>(value));
                for (; i + 16 <= size; i += 16) {
                    const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
                    const auto mask = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, needle)));
                    total += static_cast<std::size_t>(std::popcount(mask));
                }
            } else if constexpr (sizeof(T) == 4) {
                const __m128i needle = _mm_set1_epi32(static_cast<int>(value));
                for (; i + 4 <= size; i += 4) {
                    const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
                    const auto mask =
                      static_cast<std::uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(chunk, needle))));
                    total += static_cast<std::size_t>(std::popcount(mask));
                }
            }
#endif
        }
    }
    for (; i < size; ++i) {
        total += static_cast<std::size_t>(data[i] == value);
    }
    return total;
}

// AVX2 8-wide compress-store for 4-byte trivially copyable elements (requires 32B writable at dst).
// Returns number of elements written (popcount(mask)).
template <typename T>
requires(sizeof(T) == 4 && std::is_trivially_copyable_v<T>)
[[nodiscard, gnu::always_inline]] inline auto compress_store8(T* dst, const T* src, std::uint8_t mask) noexcept
  -> std::size_t {
#if defined(__AVX2__)
    const __m256i vals = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
    const __m256i perm = _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kCompressLut8x32[mask].data()));
    const __m256i packed = _mm256_permutevar8x32_epi32(vals, perm);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), packed);
    return static_cast<std::size_t>(std::popcount(mask));
#else
    T* cur = dst;
    for (std::uint32_t lane = 0; lane < 8U; ++lane) {
        *cur = src[lane];
        cur += static_cast<std::size_t>((mask >> lane) & 1U);
    }
    return static_cast<std::size_t>(cur - dst);
#endif
}

// AVX2 8-wide selection-vector compress-store using a pre-broadcasted base vector (ZERO Port-5 ops!):
// fused memory-operand vpaddd + vmovdqu (2 instructions for 8 rows; requires 32B writable at dst).
#if defined(__AVX2__)
[[nodiscard, gnu::always_inline]] inline auto compress_store8_iota_vec(std::uint32_t* dst, __m256i vbase,
                                                                       std::uint8_t mask) noexcept -> std::size_t {
    const __m256i offsets = _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kCompressLut8x32[mask].data()));
    const __m256i row_ids = _mm256_add_epi32(vbase, offsets);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), row_ids);
    return static_cast<std::size_t>(std::popcount(mask));
}
#endif

// AVX2 8-wide selection-vector compress-store from scalar base_idx.
[[nodiscard, gnu::always_inline]] inline auto compress_store8_iota(std::uint32_t* dst, std::uint32_t base_idx,
                                                                   std::uint8_t mask) noexcept -> std::size_t {
#if defined(__AVX2__)
    return compress_store8_iota_vec(dst, _mm256_set1_epi32(static_cast<int>(base_idx)), mask);
#else
    std::uint32_t* cur = dst;
    for (std::uint32_t lane = 0; lane < 8U; ++lane) {
        *cur = base_idx + lane;
        cur += static_cast<std::size_t>((mask >> lane) & 1U);
    }
    return static_cast<std::size_t>(cur - dst);
#endif
}

// AVX2 4-wide compress-store for 8-byte trivially copyable elements (requires 32B writable at dst).
// Only low 4 bits of `mask` are used; returns popcount(mask & 0xF).
template <typename T>
requires(sizeof(T) == 8 && std::is_trivially_copyable_v<T>)
[[nodiscard, gnu::always_inline]] inline auto compress_store4(T* dst, const T* src, std::uint8_t mask) noexcept
  -> std::size_t {
    const std::uint8_t m = mask & 0x0FU;
#if defined(__AVX2__)
    const __m256i vals = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
    const __m256i perm = _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kCompressLut4x64[m].data()));
    const __m256i packed = _mm256_permutevar8x32_epi32(vals, perm);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), packed);
    return static_cast<std::size_t>(std::popcount(m));
#else
    T* cur = dst;
    for (std::uint32_t lane = 0; lane < 4U; ++lane) {
        *cur = src[lane];
        cur += static_cast<std::size_t>((m >> lane) & 1U);
    }
    return static_cast<std::size_t>(cur - dst);
#endif
}

}  // namespace simd

}  // namespace stdb::container
