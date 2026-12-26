/*
 * Copyright 2026 ClapDB, Inc.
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

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <numeric>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "container/arena_pod_vectra.hpp"
#include "container/pod_vectra.hpp"
#include "container/small_vectra.hpp"
#include "container/static_vectra.hpp"

namespace stdb::container {
// NOLINTBEGIN

namespace {

struct Record24
{
    std::uint64_t a;
    std::uint64_t b;
    std::uint64_t c;
    auto operator<=>(const Record24&) const = default;
};
static_assert(sizeof(Record24) == 24);
static_assert(std::is_trivially_copyable_v<Record24>);

// Counting memory resource to assert arena_pod_vectra never calls deallocate()
class CountingArenaResource : public std::pmr::memory_resource
{
   public:
    explicit CountingArenaResource(std::pmr::memory_resource* upstream) : _upstream(upstream) {}

    std::size_t alloc_calls = 0;
    std::size_t dealloc_calls = 0;

   private:
    std::pmr::memory_resource* _upstream;

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        ++alloc_calls;
        return _upstream->allocate(bytes, alignment);
    }

    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
        ++dealloc_calls;
        _upstream->deallocate(p, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
};

struct MockArena
{
    std::pmr::memory_resource* mr;
    auto get_memory_resource() noexcept -> std::pmr::memory_resource* { return mr; }
};

}  // namespace

TEST_CASE("db_vectors::layout_and_traits") {
    // static_vectra compact size + triviality
    static_assert(sizeof(static_vectra<std::uint8_t, 15>) == 16);
    static_assert(sizeof(static_vectra<std::uint32_t, 7>) == 32);
    static_assert(sizeof(static_vectra<std::uint32_t, 8>) == 36);
    static_assert(std::is_trivially_copyable_v<static_vectra<std::uint32_t, 8>>);
    static_assert(std::is_trivially_destructible_v<static_vectra<std::uint32_t, 8>>);
    static_assert(!std::is_trivially_destructible_v<static_vectra<std::string, 4>>);
    static_assert(!std::is_copy_constructible_v<static_vectra<std::unique_ptr<int>, 4>>);

    // small_vectra Union-SBO 24B minimum footprint (identical to std::vector!)
    static_assert(sizeof(small_vectra<std::uint32_t, 4>) == 24);
    static_assert(sizeof(small_vectra<std::uint64_t, 2>) == 24);
    static_assert(sizeof(small_vectra<std::uint8_t, 16>) == 24);
    static_assert(sizeof(small_vectra<std::uint32_t, 8>) == 40);
    static_assert(sizeof(stdb::pmr::small_vectra<std::uint32_t, 4>) == 32);

    // pod_vectra 16B header
    static_assert(sizeof(pod_vectra<std::uint32_t>) == 16);
    static_assert(sizeof(pod_vectra<std::uint8_t, 64>) == 16);
    static_assert(sizeof(pod_vectra<Record24, 64, 64>) == 16);

    // arena_pod_vectra 24B header + 0ns destructor
    static_assert(sizeof(arena_pod_vectra<std::uint32_t>) == 24);
    static_assert(sizeof(arena_pod_vectra<std::uint8_t, 64>) == 24);
    static_assert(std::is_trivially_destructible_v<arena_pod_vectra<std::uint32_t>>);
    static_assert(std::is_trivially_destructible_v<arena_pod_vectra<Record24>>);
    CHECK(true);
}

TEST_CASE("static_vectra::hot_path_apis") {
    static_vectra<std::uint32_t, 8> v;
    for (std::uint32_t i = 0; i < 4; ++i) {
        auto& ref = v.unchecked_push_back(i * 10U);
        CHECK_EQ(ref, i * 10U);
    }
    CHECK_EQ(v.size(), 4U);

    for (std::uint32_t i = 4; i < 8; ++i) {
        auto* p = v.try_push_back(i * 10U);
        REQUIRE(p != nullptr);
        CHECK_EQ(*p, i * 10U);
    }
    CHECK(v.full());
    CHECK_EQ(v.try_push_back(80U), nullptr);
    CHECK_EQ(v.try_emplace_back(90U), nullptr);

    // Trivial copy & swap
    static_vectra<std::uint32_t, 8> copy = v;
    CHECK_EQ(copy, v);

    static_vectra<std::uint32_t, 8> scratch;
    CHECK(scratch.try_resize_uninitialized(6));
    CHECK_FALSE(scratch.try_resize_uninitialized(9));
    for (std::uint32_t i = 0; i < 6; ++i) scratch[i] = i + 100U;
    CHECK_EQ(scratch.size(), 6U);
    CHECK_EQ(scratch[5], 105U);

    scratch.clear();
    const std::array<std::uint32_t, 4> batch{7, 8, 9, 10};
    scratch.append_unchecked(batch.data(), batch.size());
    CHECK_EQ(scratch.size(), 4U);
    CHECK_EQ(scratch[0], 7U);
    CHECK_EQ(scratch[3], 10U);
}

TEST_CASE("small_vectra::union_sbo_hot_path") {
    small_vectra<std::uint32_t, 4> v;
    CHECK(v.is_small());
    v.resize_uninitialized(4);
    for (std::uint32_t i = 0; i < 4; ++i) v[i] = i + 1U;
    CHECK(v.is_small());

    auto* tail = v.append_uninitialized(6);
    CHECK_FALSE(v.is_small());
    CHECK_EQ(v.size(), 10U);
    for (std::uint32_t i = 0; i < 6; ++i) tail[i] = i + 5U;
    for (std::uint32_t i = 0; i < 10; ++i) CHECK_EQ(v[i], i + 1U);

    const std::array<std::uint32_t, 3> extra{11, 12, 13};
    v.append(extra.data(), extra.size());
    CHECK_EQ(v.size(), 13U);
    CHECK_EQ(v.back(), 13U);

    // Reserve + unchecked_push_back
    v.reserve(32);
    for (std::uint32_t i = 14; i <= 20; ++i) {
        v.unchecked_push_back(i);
    }
    CHECK_EQ(v.size(), 20U);
    CHECK_EQ(v[19], 20U);

    // Shrink back to inline
    v.resize(3);
    v.shrink_to_fit();
    CHECK(v.is_small());
    CHECK_EQ(v.size(), 3U);
    CHECK_EQ(v[2], 3U);
}

TEST_CASE("pod_vectra::basic_uninitialized_and_realloc") {
    auto v = pod_vectra<std::uint32_t>::uninitialized(100);
    CHECK_EQ(v.size(), 100U);
    std::iota(v.begin(), v.end(), 1U);
    CHECK_EQ(v.front(), 1U);
    CHECK_EQ(v.back(), 100U);

    // Grow across realloc boundaries
    for (std::uint32_t i = 101; i <= 5000; ++i) {
        v.push_back(i);
    }
    CHECK_EQ(v.size(), 5000U);
    for (std::uint32_t i = 0; i < 5000; ++i) {
        CHECK_EQ(v[i], i + 1U);
    }

    // append_uninitialized + append
    auto* dst = v.append_uninitialized(4);
    dst[0] = 5001;
    dst[1] = 5002;
    dst[2] = 5003;
    dst[3] = 5004;
    CHECK_EQ(v.size(), 5004U);
    CHECK_EQ(v.back(), 5004U);

    // resize_for_overwrite (no copy)
    v.resize_for_overwrite(16);
    CHECK_EQ(v.size(), 16U);
    std::iota(v.begin(), v.end(), 10U);
    CHECK_EQ(v[15], 25U);

    // Copy, move, compare
    pod_vectra<std::uint32_t> copy = v;
    CHECK_EQ(copy, v);
    pod_vectra<std::uint32_t> moved = std::move(copy);
    CHECK(copy.empty());
    CHECK_EQ(moved, v);
}

TEST_CASE("pod_vectra::simd_padding_and_over_alignment") {
    pod_vectra<std::uint8_t, 64, 64> buf;
    buf.resize_uninitialized(17);
    CHECK_EQ(reinterpret_cast<std::uintptr_t>(buf.data()) % 64U, 0U);
    std::memset(buf.data(), 0x5A, 17);
    buf.zero_pad_after_size();

    // Verify all 64 padding bytes past size() are readable and zero (checked under ASan!)
    for (std::size_t i = 0; i < 64; ++i) {
        CHECK_EQ(buf.data()[17 + i], 0U);
    }

    // Grow and verify alignment + padding still hold
    buf.resize_uninitialized(257);
    CHECK_EQ(reinterpret_cast<std::uintptr_t>(buf.data()) % 64U, 0U);
    buf.zero_pad_after_size();
    for (std::size_t i = 0; i < 64; ++i) {
        CHECK_EQ(buf.data()[257 + i], 0U);
    }
}

TEST_CASE("arena_pod_vectra::zero_deallocate_and_hot_path") {
    std::array<std::byte, 64 * 1024> backing;
    std::pmr::monotonic_buffer_resource mono(backing.data(), backing.size(), std::pmr::null_memory_resource());
    CountingArenaResource counting(&mono);
    MockArena arena{&counting};

    {
        arena_pod_vectra<std::uint64_t, 64> v(arena);
        for (std::uint64_t i = 0; i < 1000; ++i) {
            v.push_back(i * 3ULL);
        }
        CHECK_EQ(v.size(), 1000U);
        CHECK_EQ(v[999], 2997ULL);
        v.zero_pad_after_size();
        for (std::size_t i = 0; i < 8; ++i) {
            CHECK_EQ(v.data()[1000 + i], 0ULL);
        }

        auto u = arena_pod_vectra<std::uint32_t>::uninitialized(256, arena);
        std::iota(u.begin(), u.end(), 1U);
        CHECK_EQ(u.size(), 256U);
        CHECK_EQ(u.back(), 256U);

        auto cloned = u.clone(&counting);
        CHECK_EQ(cloned, u);
        CHECK_NE(cloned.data(), u.data());
    }

    // 0ns destructor: must never have invoked deallocate() even across growths & destruction!
    CHECK_GT(counting.alloc_calls, 0U);
    CHECK_EQ(counting.dealloc_calls, 0U);
}

TEST_CASE("db_vectors::begin_append_writer") {
    // static_vectra
    {
        static_vectra<std::uint32_t, 16> sv;
        sv.push_back(100U);
        {
            auto w = sv.begin_append(8);
            for (std::uint32_t i = 0; i < 8; ++i) {
                if ((i & 1U) == 0U) w.write_unchecked(i);
            }
            CHECK_EQ(w.written(), 4U);
        }
        CHECK_EQ(sv.size(), 5U);
        CHECK_EQ(sv[0], 100U);
        CHECK_EQ(sv[1], 0U);
        CHECK_EQ(sv[4], 6U);
    }

    // small_vectra (inline -> heap via begin_append)
    {
        small_vectra<std::uint32_t, 4> sm;
        {
            auto w = sm.begin_append(10);
            for (std::uint32_t i = 0; i < 10; ++i) w.write_unchecked(i * 2U);
            w.commit();
        }
        CHECK_FALSE(sm.is_small());
        CHECK_EQ(sm.size(), 10U);
        CHECK_EQ(sm[9], 18U);
    }

    // pod_vectra
    {
        pod_vectra<std::uint32_t> pv;
        {
            auto w = pv.begin_append(64);
            for (std::uint32_t i = 0; i < 64; ++i) {
                if (i % 3U == 0U) w.write_unchecked(i);
            }
        }
        CHECK_EQ(pv.size(), 22U);
        CHECK_EQ(pv.back(), 63U);
    }

    // arena_pod_vectra
    {
        std::array<std::byte, 4096> buf;
        std::pmr::monotonic_buffer_resource mr(buf.data(), buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<std::uint32_t> av(&mr);
        {
            auto w = av.begin_append(32);
            for (std::uint32_t i = 0; i < 32; ++i) {
                if ((i & 3U) == 0U) w.write_unchecked(i + 1U);
            }
        }
        CHECK_EQ(av.size(), 8U);
        CHECK_EQ(av.back(), 29U);
    }

    // Branchless write_if across selectivity boundaries (0%, 50%, 100%) under ASan
    for (std::uint32_t mode : {0U, 1U, 2U}) {
        pod_vectra<std::uint32_t> pv;
        auto w = pv.begin_append(64);
        std::uint32_t expected = 0;
        for (std::uint32_t i = 0; i < 64; ++i) {
            const bool keep = (mode == 0U) ? false : (mode == 1U ? ((i & 1U) == 0U) : true);
            w.write_if(keep, i + 10U);
            if (keep) ++expected;
        }
        w.commit();
        CHECK_EQ(pv.size(), expected);
        if (mode == 2U) {
            CHECK_EQ(pv.front(), 10U);
            CHECK_EQ(pv.back(), 73U);
        }
    }
}

TEST_CASE("db_vectors::simd_find_and_count_all_widths") {
    auto check_type = []<typename T>() {
        for (std::size_t n : {0U, 1U, 3U, 4U, 7U, 8U, 15U, 16U, 31U, 32U, 33U, 137U}) {
            pod_vectra<T> v;
            v.resize_uninitialized(n);
            for (std::size_t i = 0; i < n; ++i) {
                v[i] = static_cast<T>((i % 13U) + 1U);
            }
            // Absent value
            CHECK_EQ(v.find(static_cast<T>(99)), v.end());
            CHECK_FALSE(v.contains(static_cast<T>(99)));
            CHECK_EQ(v.count(static_cast<T>(99)), 0U);

            // Present values at start, middle, end
            for (std::size_t target = 1; target <= 13; ++target) {
                std::size_t expected_first = n;
                std::size_t expected_count = 0;
                for (std::size_t i = 0; i < n; ++i) {
                    if (v[i] == static_cast<T>(target)) {
                        if (expected_first == n) expected_first = i;
                        ++expected_count;
                    }
                }
                CHECK_EQ(static_cast<std::size_t>(v.find(static_cast<T>(target)) - v.begin()), expected_first);
                CHECK_EQ(v.contains(static_cast<T>(target)), expected_count > 0);
                CHECK_EQ(v.count(static_cast<T>(target)), expected_count);
            }
        }
    };
    check_type.template operator()<std::uint8_t>();
    check_type.template operator()<std::uint16_t>();
    check_type.template operator()<std::uint32_t>();
    check_type.template operator()<std::uint64_t>();
}

TEST_CASE("db_vectors::simd_compress_store_exhaustive") {
    // Exhaustively verify all 256 8-bit masks for write_masked8 and write_masked8_iota under ASan
    pod_vectra<std::uint32_t, 32> padded_out;
    pod_vectra<std::uint32_t> unpadded_out;
    const std::array<std::uint32_t, 8> src32{100, 101, 102, 103, 104, 105, 106, 107};

    for (std::uint32_t mask = 0; mask < 256U; ++mask) {
        padded_out.clear();
        unpadded_out.clear();

        auto w1 = padded_out.begin_append_simd(8);
        w1.write_masked8(src32.data(), static_cast<std::uint8_t>(mask));
        w1.commit();

        auto w2 = unpadded_out.begin_append_simd(8);
        w2.write_masked8_iota(100U, static_cast<std::uint8_t>(mask));
        w2.commit();

        std::vector<std::uint32_t> expected;
        for (std::uint32_t lane = 0; lane < 8U; ++lane) {
            if (((mask >> lane) & 1U) != 0U) expected.push_back(100U + lane);
        }
        REQUIRE_EQ(padded_out.size(), expected.size());
        REQUIRE_EQ(unpadded_out.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK_EQ(padded_out[i], expected[i]);
            CHECK_EQ(unpadded_out[i], expected[i]);
        }
    }

    // Exhaustively verify all 16 4-bit masks for write_masked4 (64-bit elements)
    std::array<std::byte, 4096> buf;
    std::pmr::monotonic_buffer_resource mr(buf.data(), buf.size(), std::pmr::null_memory_resource());
    arena_pod_vectra<std::uint64_t, 32> out64(&mr);
    const std::array<std::uint64_t, 4> src64{1000ULL, 2000ULL, 3000ULL, 4000ULL};
    for (std::uint32_t mask = 0; mask < 16U; ++mask) {
        out64.clear();
        auto w = out64.begin_append_simd(4);
        w.write_masked4(src64.data(), static_cast<std::uint8_t>(mask));
        w.commit();
        std::vector<std::uint64_t> expected;
        for (std::uint32_t lane = 0; lane < 4U; ++lane) {
            if (((mask >> lane) & 1U) != 0U) expected.push_back(src64[lane]);
        }
        REQUIRE_EQ(out64.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) CHECK_EQ(out64[i], expected[i]);
    }

    // small_vectra::try_push_back_inline & fast inline copy-assign
    small_vectra<std::uint32_t, 4> sv;
    for (std::uint32_t i = 0; i < 4U; ++i) CHECK(sv.try_push_back_inline(i));
    CHECK_FALSE(sv.try_push_back_inline(4U));
    CHECK(sv.is_small());
    CHECK_EQ(sv.size(), 4U);
    small_vectra<std::uint32_t, 4> sv_copy;
    sv_copy = sv;
    CHECK(sv_copy.is_small());
    CHECK_EQ(sv_copy, sv);
}

TEST_CASE("db_vectors::append_indices_from_bitmask_and_append_masked") {
    for (std::size_t n : {0U, 1U, 7U, 8U, 9U, 31U, 32U, 33U, 137U, 1025U}) {
        std::vector<std::uint8_t> bitmask((n + 7U) / 8U, 0);
        std::vector<std::uint32_t> src32(n);
        std::vector<std::uint64_t> src64(n);
        std::vector<std::uint32_t> expected_idx;
        std::vector<std::uint32_t> expected_v32;
        std::vector<std::uint64_t> expected_v64;

        for (std::size_t i = 0; i < n; ++i) {
            src32[i] = static_cast<std::uint32_t>(i * 7U + 3U);
            src64[i] = static_cast<std::uint64_t>(i * 11ULL + 5ULL);
            if (((i * 2654435761ULL) >> 29U) == 0U) {
                bitmask[i >> 3U] |= static_cast<std::uint8_t>(1U << (i & 7U));
                expected_idx.push_back(static_cast<std::uint32_t>(1000U + i));
                expected_v32.push_back(src32[i]);
                expected_v64.push_back(src64[i]);
            }
        }

        pod_vectra<std::uint32_t, 32> idx_out;
        idx_out.append_indices_from_bitmask(bitmask.data(), n, 1000U);
        REQUIRE_EQ(idx_out.size(), expected_idx.size());
        for (std::size_t i = 0; i < expected_idx.size(); ++i) CHECK_EQ(idx_out[i], expected_idx[i]);

        pod_vectra<std::uint32_t, 32> v32_out;
        v32_out.append_masked(src32.data(), bitmask.data(), n);
        REQUIRE_EQ(v32_out.size(), expected_v32.size());
        for (std::size_t i = 0; i < expected_v32.size(); ++i) CHECK_EQ(v32_out[i], expected_v32[i]);

        std::vector<std::byte> arena_buf(n * 16U + 4096U);
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<std::uint64_t, 32> v64_out(&mr);
        v64_out.append_masked(src64.data(), bitmask.data(), n);
        REQUIRE_EQ(v64_out.size(), expected_v64.size());
        for (std::size_t i = 0; i < expected_v64.size(); ++i) CHECK_EQ(v64_out[i], expected_v64[i]);
    }

    // Verify 1B/2B 4x-unrolled AVX2 simd_find & simd_count across > 255*128B flush boundary
    pod_vectra<std::uint8_t> big_u8 = pod_vectra<std::uint8_t>::uninitialized(40000);
    std::memset(big_u8.data(), 1, 40000);
    std::size_t expected = 0;
    for (std::size_t i = 0; i < 40000; i += 17) {
        big_u8[i] = 42;
        ++expected;
    }
    CHECK_EQ(big_u8.count(42), expected);
    CHECK_EQ(static_cast<std::size_t>(big_u8.find(42) - big_u8.begin()), 0U);
    CHECK_EQ(big_u8.find(99), big_u8.end());
}

TEST_CASE("static_vectra::append_writer_write_masked_bounds") {
    // N = 1 (< 8): must not read past active lanes or write past static storage under ASan
    {
        static_vectra<std::uint32_t, 1> v;
        const std::array<std::uint32_t, 1> src1{42U};
        {
            auto w = v.begin_append(1);
            w.write_masked8(src1.data(), 0x01U);
        }
        REQUIRE_EQ(v.size(), 1U);
        CHECK_EQ(v[0], 42U);

        v.clear();
        {
            auto w = v.begin_append(1);
            w.write_masked8_iota(77U, 0x01U);
        }
        REQUIRE_EQ(v.size(), 1U);
        CHECK_EQ(v[0], 77U);
    }

    // N = 7 (< 8): partial masks across all 8 lanes
    {
        static_vectra<std::uint32_t, 7> v;
        const std::array<std::uint32_t, 8> src{10, 20, 30, 40, 50, 60, 70, 80};
        {
            auto w = v.begin_append(7);
            w.write_masked8(src.data(), 0b10101010U);  // 4 elements: 20, 40, 60, 80
            w.write_masked8_iota(100U, 0b00010101U);   // 3 elements: 100, 102, 104
        }
        REQUIRE_EQ(v.size(), 7U);
        const std::array<std::uint32_t, 7> expected{20, 40, 60, 80, 100, 102, 104};
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK_EQ(v[i], expected[i]);
        }
    }

    // N = 9 (>= 8): exercises both AVX2 fast path (remaining >= 8) and scalar fallback (remaining < 8)
    {
        static_vectra<std::uint32_t, 9> v;
        const std::array<std::uint32_t, 8> src{1, 2, 3, 4, 5, 6, 7, 8};
        {
            auto w = v.begin_append(9);
            w.write_unchecked(99U);                    // remaining == 8 -> SIMD fast path allowed
            w.write_masked8(src.data(), 0b00001111U);  // writes 4 -> remaining == 4 -> next must use scalar fallback
            w.write_masked8_iota(200U, 0b11000011U);   // writes 4 -> fills to 9 exactly
        }
        REQUIRE_EQ(v.size(), 9U);
        const std::array<std::uint32_t, 9> expected{99, 1, 2, 3, 4, 200, 201, 206, 207};
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK_EQ(v[i], expected[i]);
        }
    }

    // 64-bit write_masked4 with N = 2 (< 4) and N = 5 (>= 4, crossing remaining < 4 boundary)
    {
        static_vectra<std::uint64_t, 2> v2;
        const std::array<std::uint64_t, 4> src4{11ULL, 22ULL, 33ULL, 44ULL};
        {
            auto w = v2.begin_append(2);
            w.write_masked4(src4.data(), 0b1010U);  // 22, 44
        }
        REQUIRE_EQ(v2.size(), 2U);
        CHECK_EQ(v2[0], 22ULL);
        CHECK_EQ(v2[1], 44ULL);

        static_vectra<std::uint64_t, 5> v5;
        {
            auto w = v5.begin_append(5);
            w.write_unchecked(100ULL);              // remaining == 4 -> SIMD fast path allowed
            w.write_masked4(src4.data(), 0b0101U);  // writes 2 (11, 33) -> remaining == 2 -> scalar fallback
            w.write_masked4(src4.data(), 0b1010U);  // writes 2 (22, 44) -> fills to 5
        }
        REQUIRE_EQ(v5.size(), 5U);
        const std::array<std::uint64_t, 5> expected{100ULL, 11ULL, 33ULL, 22ULL, 44ULL};
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK_EQ(v5[i], expected[i]);
        }
    }

    // small_vectra::AppendWriter inline-mode bounded write_masked* without begin_append_simd
    {
        small_vectra<std::uint32_t, 4> sv32;
        const std::array<std::uint32_t, 8> src8{10, 20, 30, 40, 50, 60, 70, 80};
        {
            auto w = sv32.begin_append(4);
            w.write_masked8(src8.data(), 0b00000101U);  // 10, 30
            w.write_masked8_iota(500U, 0b10000001U);    // 500, 507
        }
        CHECK(sv32.is_small());
        REQUIRE_EQ(sv32.size(), 4U);
        CHECK_EQ(sv32[0], 10U);
        CHECK_EQ(sv32[1], 30U);
        CHECK_EQ(sv32[2], 500U);
        CHECK_EQ(sv32[3], 507U);

        small_vectra<std::uint64_t, 2> sv64;
        const std::array<std::uint64_t, 4> src4{111ULL, 222ULL, 333ULL, 444ULL};
        {
            auto w = sv64.begin_append(2);
            w.write_masked4(src4.data(), 0b1001U);  // 111, 444
        }
        CHECK(sv64.is_small());
        REQUIRE_EQ(sv64.size(), 2U);
        CHECK_EQ(sv64[0], 111ULL);
        CHECK_EQ(sv64[1], 444ULL);
    }
}

TEST_CASE("pod_vectra::aliased_push_back_large_record") {
    auto verify = []<typename Vec>(Vec& v) {
        v.push_back(Record24{1, 2, 3});
        v.push_back(Record24{4, 5, 6});
        std::vector<Record24> expected{{1, 2, 3}, {4, 5, 6}};

        // Drive multiple full-capacity reallocations pushing both v[0] and v.back()
        for (std::size_t step = 0; step < 64; ++step) {
            if ((step & 1U) == 0U) {
                const Record24 snap = v[0];
                v.push_back(v[0]);
                expected.push_back(snap);
            } else {
                const Record24 snap = v.back();
                v.push_back(v.back());
                expected.push_back(snap);
            }
            v.back().c += step + 1U;
            expected.back().c += step + 1U;
        }
        REQUIRE_EQ(v.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            CHECK_EQ(v[i], expected[i]);
        }
    };

    pod_vectra<Record24> default_aligned;
    verify(default_aligned);

    pod_vectra<Record24, 0, 64> over_aligned;
    verify(over_aligned);
    CHECK_EQ(reinterpret_cast<std::uintptr_t>(over_aligned.data()) % 64U, 0U);

    small_vectra<Record24, 2> small_rec;
    verify(small_rec);

    std::array<std::byte, 32 * 1024> arena_buf;
    std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
    arena_pod_vectra<Record24> arena_rec(&mr);
    verify(arena_rec);
}

#if defined(__cpp_exceptions)
namespace {

struct ThrowingTracked
{
    inline static int live_count = 0;
    inline static int ctor_count = 0;
    inline static int dtor_count = 0;
    inline static int throw_on_ctor = -1;

    int value;

    static void reset(int fail_at) noexcept {
        live_count = 0;
        ctor_count = 0;
        dtor_count = 0;
        throw_on_ctor = fail_at;
    }

    ThrowingTracked() : ThrowingTracked(0) {}

    explicit ThrowingTracked(int v) : value(v) {
        if (ctor_count == throw_on_ctor) {
            throw std::runtime_error("emplace boom");
        }
        ++ctor_count;
        ++live_count;
    }

    ThrowingTracked(const ThrowingTracked& other) : value(other.value) {
        if (ctor_count == throw_on_ctor) {
            throw std::runtime_error("copy boom");
        }
        ++ctor_count;
        ++live_count;
    }

    ThrowingTracked(ThrowingTracked&& other) : value(other.value) {
        if (ctor_count == throw_on_ctor) {
            throw std::runtime_error("move boom");
        }
        other.value = -1;
        ++ctor_count;
        ++live_count;
    }

    auto operator=(const ThrowingTracked&) -> ThrowingTracked& = default;
    auto operator=(ThrowingTracked&&) noexcept -> ThrowingTracked& = default;

    ~ThrowingTracked() {
        --live_count;
        ++dtor_count;
    }
};

}  // namespace

TEST_CASE("db_vectors::append_writer_exception_safety") {
    auto test_container = []<typename Vec>() {
        // 1. Throwing copy in write_unchecked(const T&)
        ThrowingTracked::reset(3);  // 1 source + 2 copies succeed, 3rd copy throws
        {
            ThrowingTracked src(10);
            Vec v;
            bool threw = false;
            try {
                auto w = v.begin_append(5);
                w.write_unchecked(src);
                w.write_unchecked(src);
                w.write_unchecked(src);  // throws before advancing _cur
                w.write_unchecked(src);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            CHECK(threw);
            REQUIRE_EQ(v.size(), 2U);
            CHECK_EQ(v[0].value, 10);
            CHECK_EQ(v[1].value, 10);
            CHECK_EQ(ThrowingTracked::live_count, 3);  // src + 2 elements
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // 2. Throwing move in write_unchecked(T&&)
        ThrowingTracked::reset(-1);
        {
            ThrowingTracked s1(101);
            ThrowingTracked s2(102);
            ThrowingTracked s3(103);
            ThrowingTracked::throw_on_ctor = 5;  // 3 sources + 2 moves succeed, 3rd move throws
            Vec v;
            bool threw = false;
            try {
                auto w = v.begin_append(4);
                w.write_unchecked(std::move(s1));
                w.write_unchecked(std::move(s2));
                w.write_unchecked(std::move(s3));  // throws before advancing _cur
            } catch (const std::runtime_error&) {
                threw = true;
            }
            CHECK(threw);
            REQUIRE_EQ(v.size(), 2U);
            CHECK_EQ(v[0].value, 101);
            CHECK_EQ(v[1].value, 102);
            CHECK_EQ(ThrowingTracked::live_count, 5);  // s1, s2, s3 + 2 elements
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // 3. Throwing emplace_unchecked(Args&&...)
        ThrowingTracked::reset(2);  // 2 emplaces succeed, 3rd throws
        {
            Vec v;
            bool threw = false;
            try {
                auto w = v.begin_append(6);
                w.emplace_unchecked(11);
                w.emplace_unchecked(22);
                w.emplace_unchecked(33);  // throws before advancing _cur
                w.emplace_unchecked(44);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            CHECK(threw);
            REQUIRE_EQ(v.size(), 2U);
            CHECK_EQ(v[0].value, 11);
            CHECK_EQ(v[1].value, 22);
            CHECK_EQ(ThrowingTracked::live_count, 2);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);
    };

    test_container.template operator()<static_vectra<ThrowingTracked, 8>>();
    test_container.template operator()<small_vectra<ThrowingTracked, 8>>();  // inline mode
    test_container.template operator()<small_vectra<ThrowingTracked, 2>>();  // heap promotion via begin_append
}
#endif

TEST_CASE("db_vectors::self_append_and_self_append_masked") {
    // 1. pod_vectra<int> growing and non-growing self-append (full and subslice)
    {
        pod_vectra<int> v{1, 2, 3, 4};
        v.shrink_to_fit();
        CHECK_EQ(v.capacity(), 4U);
        v.append(v.data(), v.size());  // triggers growth
        REQUIRE_EQ(v.size(), 8U);
        const std::array<int, 8> exp1{1, 2, 3, 4, 1, 2, 3, 4};
        for (std::size_t i = 0; i < exp1.size(); ++i) CHECK_EQ(v[i], exp1[i]);

        v.shrink_to_fit();
        v.append(v.data() + 1, v.size() - 1);  // triggers growth with offset > 0
        REQUIRE_EQ(v.size(), 15U);
        const std::array<int, 15> exp2{1, 2, 3, 4, 1, 2, 3, 4, 2, 3, 4, 1, 2, 3, 4};
        for (std::size_t i = 0; i < exp2.size(); ++i) CHECK_EQ(v[i], exp2[i]);

        // Non-growing self-append
        v.reserve(64);
        v.append(v.data() + 2, 4);
        REQUIRE_EQ(v.size(), 19U);
        CHECK_EQ(v[15], 3);
        CHECK_EQ(v[16], 4);
        CHECK_EQ(v[17], 1);
        CHECK_EQ(v[18], 2);
    }

    // 2. pod_vectra<Record24> (default & over-aligned 64B) self-append across growth
    {
        auto test_rec = []<typename Vec>(Vec& v) {
            for (std::uint64_t i = 0; i < 4; ++i) {
                v.push_back(Record24{i, i * 10ULL, i * 100ULL});
            }
            v.shrink_to_fit();
            v.append(v.data(), v.size());
            REQUIRE_EQ(v.size(), 8U);
            for (std::size_t i = 0; i < 4; ++i) CHECK_EQ(v[i + 4], v[i]);

            v.shrink_to_fit();
            v.append(v.data() + 1, v.size() - 1);
            REQUIRE_EQ(v.size(), 15U);
            for (std::size_t i = 0; i < 7; ++i) CHECK_EQ(v[8 + i], v[1 + i]);
        };
        pod_vectra<Record24> p1;
        test_rec(p1);
        pod_vectra<Record24, 0, 64> p2;
        test_rec(p2);
    }

    // 3. small_vectra<int, 4> inline non-growing, inline->heap, and heap->heap self-append
    {
        small_vectra<int, 4> sv{10, 20};
        CHECK(sv.is_small());
        sv.append(sv.data(), sv.size());  // non-growing inline self-append -> {10, 20, 10, 20}
        CHECK(sv.is_small());
        REQUIRE_EQ(sv.size(), 4U);
        CHECK_EQ(sv[2], 10);
        CHECK_EQ(sv[3], 20);

        sv.append(sv.data(), sv.size());  // inline -> heap transition!
        CHECK_FALSE(sv.is_small());
        REQUIRE_EQ(sv.size(), 8U);
        for (std::size_t i = 0; i < 4; ++i) CHECK_EQ(sv[4 + i], sv[i]);

        sv.shrink_to_fit();
        CHECK_EQ(sv.capacity(), 8U);
        sv.append(sv.data() + 1, sv.size() - 1);  // heap -> heap transition with subslice!
        REQUIRE_EQ(sv.size(), 15U);
        for (std::size_t i = 0; i < 7; ++i) CHECK_EQ(sv[8 + i], sv[1 + i]);
    }

    // 4. pod_vectra::append_masked & arena_pod_vectra self-append_masked (and byte-aliased bitmask)
    {
        pod_vectra<std::uint32_t> v32;
        for (std::uint32_t i = 0; i < 19U; ++i) v32.push_back(i + 1U);
        v32.shrink_to_fit();
        const std::array<std::uint8_t, 3> mask{0b10101010U, 0b01010101U, 0b00000111U};
        v32.append_masked(v32.data(), mask.data(), v32.size());

        std::vector<std::uint32_t> expected;
        for (std::uint32_t i = 0; i < 19U; ++i) expected.push_back(i + 1U);
        for (std::uint32_t i = 0; i < 19U; ++i) {
            if (((mask[i >> 3U] >> (i & 7U)) & 1U) != 0U) expected.push_back(i + 1U);
        }
        REQUIRE_EQ(v32.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) CHECK_EQ(v32[i], expected[i]);

        // Byte-aliased bitmask living inside pod_vectra itself during reallocation
        pod_vectra<std::uint32_t> bm_self;
        bm_self.push_back(0x000000A5U);  // bits 0,2,5,7 set in byte 0
        bm_self.shrink_to_fit();
        bm_self.append_indices_from_bitmask(reinterpret_cast<const std::uint8_t*>(bm_self.data()), 8U, 100U);
        REQUIRE_EQ(bm_self.size(), 5U);
        CHECK_EQ(bm_self[1], 100U);
        CHECK_EQ(bm_self[2], 102U);
        CHECK_EQ(bm_self[3], 105U);
        CHECK_EQ(bm_self[4], 107U);

        // 8-byte pod_vectra::append_masked self-append
        pod_vectra<std::uint64_t> v64;
        for (std::uint64_t i = 0; i < 11ULL; ++i) v64.push_back(i * 10ULL + 1ULL);
        v64.shrink_to_fit();
        const std::array<std::uint8_t, 2> mask64{0b11001010U, 0b00000101U};
        v64.append_masked(v64.data() + 1, mask64.data(), 10U);
        std::vector<std::uint64_t> exp64;
        for (std::uint64_t i = 0; i < 11ULL; ++i) exp64.push_back(i * 10ULL + 1ULL);
        for (std::size_t i = 0; i < 10U; ++i) {
            if (((mask64[i >> 3U] >> (i & 7U)) & 1U) != 0U) exp64.push_back((i + 1U) * 10ULL + 1ULL);
        }
        REQUIRE_EQ(v64.size(), exp64.size());
        for (std::size_t i = 0; i < exp64.size(); ++i) CHECK_EQ(v64[i], exp64[i]);

        // arena_pod_vectra self-append and self-append_masked
        std::array<std::byte, 16 * 1024> arena_buf;
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<std::uint32_t> av(&mr);
        for (std::uint32_t i = 0; i < 9U; ++i) av.push_back(i + 10U);
        av.append(av.data(), av.size());
        REQUIRE_EQ(av.size(), 18U);
        for (std::size_t i = 0; i < 9U; ++i) CHECK_EQ(av[9 + i], av[i]);
        const std::array<std::uint8_t, 2> av_mask{0b01010101U, 0b00000001U};
        av.append_masked(av.data(), av_mask.data(), 9U);
        REQUIRE_EQ(av.size(), 23U);
        CHECK_EQ(av[18], 10U);
        CHECK_EQ(av[19], 12U);
        CHECK_EQ(av[20], 14U);
        CHECK_EQ(av[21], 16U);
        CHECK_EQ(av[22], 18U);
    }
}

namespace {

struct IdOnlyRecord
{
    std::uint32_t id;
    std::uint32_t meta;

    friend constexpr auto operator==(const IdOnlyRecord& lhs, const IdOnlyRecord& rhs) noexcept -> bool {
        return lhs.id == rhs.id;
    }
    friend constexpr auto operator<=>(const IdOnlyRecord& lhs, const IdOnlyRecord& rhs) noexcept
      -> std::strong_ordering {
        return lhs.id <=> rhs.id;
    }
};
static_assert(std::is_trivially_copyable_v<IdOnlyRecord>);
static_assert(std::has_unique_object_representations_v<IdOnlyRecord>);

}  // namespace

TEST_CASE("db_vectors::custom_equality_unique_object_repr") {
    auto verify = []<typename Vec>(Vec& a, Vec& b, Vec& c) {
        a.push_back(IdOnlyRecord{1U, 100U});
        a.push_back(IdOnlyRecord{2U, 200U});
        b.push_back(IdOnlyRecord{1U, 999U});
        b.push_back(IdOnlyRecord{2U, 888U});
        c.push_back(IdOnlyRecord{1U, 100U});
        c.push_back(IdOnlyRecord{3U, 200U});

        CHECK(a == b);
        CHECK_FALSE(a != b);
        CHECK((a <=> b) == std::strong_ordering::equal);

        CHECK(a != c);
        CHECK_FALSE(a == c);
        CHECK((a <=> c) == std::strong_ordering::less);
    };

    {
        pod_vectra<IdOnlyRecord> a, b, c;
        verify(a, b, c);
    }
    {
        std::array<std::byte, 4096> buf;
        std::pmr::monotonic_buffer_resource mr(buf.data(), buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<IdOnlyRecord> a(&mr), b(&mr), c(&mr);
        verify(a, b, c);
    }
    {
        static_vectra<IdOnlyRecord, 4> a, b, c;
        verify(a, b, c);

        // Cross-size static_vectra operator==
        static_vectra<IdOnlyRecord, 8> wide;
        wide.push_back(IdOnlyRecord{1U, 777U});
        wide.push_back(IdOnlyRecord{2U, 666U});
        CHECK(a == wide);
        CHECK_FALSE(c == wide);
    }
    {
        small_vectra<IdOnlyRecord, 4> a, b, c;
        verify(a, b, c);
    }
}

#if defined(__cpp_exceptions)
namespace {

class SparseDummyResource : public std::pmr::memory_resource
{
   public:
    std::size_t alloc_calls = 0;

   private:
    alignas(64) std::byte _dummy[64]{};

    void* do_allocate(std::size_t /*bytes*/, std::size_t /*alignment*/) override {
        ++alloc_calls;
        return _dummy;
    }
    void do_deallocate(void*, std::size_t, std::size_t) override {}
    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override { return this == &other; }
};

}  // namespace

TEST_CASE("arena_pod_vectra::reject_push_and_emplace_at_max_size") {
    SparseDummyResource sparse_mr;
    constexpr auto kMax = arena_pod_vectra<unsigned char>::max_size();
    auto v = arena_pod_vectra<unsigned char>::uninitialized(kMax, &sparse_mr);
    REQUIRE_EQ(v.size(), kMax);
    REQUIRE_EQ(v.capacity(), kMax);
    const std::size_t allocs_before = sparse_mr.alloc_calls;

    CHECK_THROWS_AS(v.push_back(static_cast<unsigned char>(1)), std::length_error);
    CHECK_EQ(v.size(), kMax);
    CHECK_EQ(sparse_mr.alloc_calls, allocs_before);

    CHECK_THROWS_AS((void)v.emplace_back(static_cast<unsigned char>(2)), std::length_error);
    CHECK_EQ(v.size(), kMax);
    CHECK_EQ(sparse_mr.alloc_calls, allocs_before);

    const unsigned char byte = 3;
    CHECK_THROWS_AS(v.append(&byte, 1U), std::length_error);
    CHECK_EQ(v.size(), kMax);
}
#endif

TEST_CASE("db_vectors::simd_find_and_count_non_integral") {
    // 4-byte float (12 elements >= 8 to exercise AVX2/SSE2 guard)
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const std::array<float, 12> arr{1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f, 8.f, -0.0f, +0.0f, nan, 1.f};
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), 1.f), 0U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), 1.f), 2U);
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), 8.f), 7U);
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), 9.f), arr.size());
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), 9.f), 0U);
        // -0.0f == +0.0f under IEEE-754 scalar equality
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), +0.0f), 8U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), +0.0f), 2U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), -0.0f), 2U);
        // NaN != NaN under IEEE-754 scalar equality
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), nan), arr.size());
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), nan), 0U);
    }

    // 8-byte double (8 elements >= 4)
    {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const std::array<double, 8> arr{1.0, 2.0, 3.0, 4.0, -0.0, +0.0, nan, 4.0};
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), 1.0), 0U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), 4.0), 2U);
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), +0.0), 4U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), +0.0), 2U);
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), nan), arr.size());
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), nan), 0U);
    }

    // 8-byte struct with custom operator== (IdOnlyRecord)
    {
        const std::array<IdOnlyRecord, 8> arr{
          IdOnlyRecord{10U, 1U}, IdOnlyRecord{20U, 2U}, IdOnlyRecord{30U, 3U}, IdOnlyRecord{20U, 999U},
          IdOnlyRecord{40U, 4U}, IdOnlyRecord{50U, 5U}, IdOnlyRecord{60U, 6U}, IdOnlyRecord{20U, 777U},
        };
        const IdOnlyRecord needle{20U, 0U};
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), needle), 1U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), needle), 3U);
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), IdOnlyRecord{99U, 1U}), arr.size());
    }

    // 4-byte struct with custom operator==
    {
        struct SmallIdRecord
        {
            std::uint16_t id;
            std::uint16_t meta;
            constexpr auto operator==(const SmallIdRecord& other) const noexcept -> bool { return id == other.id; }
        };
        static_assert(sizeof(SmallIdRecord) == 4);
        const std::array<SmallIdRecord, 8> arr{
          SmallIdRecord{1U, 10U}, SmallIdRecord{2U, 20U}, SmallIdRecord{3U, 30U}, SmallIdRecord{2U, 99U},
          SmallIdRecord{4U, 40U}, SmallIdRecord{5U, 50U}, SmallIdRecord{6U, 60U}, SmallIdRecord{7U, 70U},
        };
        CHECK_EQ(simd::simd_find(arr.data(), arr.size(), SmallIdRecord{2U, 0U}), 1U);
        CHECK_EQ(simd::simd_count(arr.data(), arr.size(), SmallIdRecord{2U, 0U}), 2U);
    }
}

#if defined(__cpp_exceptions)
namespace {

struct ThrowingDefaultPod
{
    inline static int ctor_count = 0;
    inline static int throw_on_ctor = -1;

    int value;

    static void reset(int fail_at) noexcept {
        ctor_count = 0;
        throw_on_ctor = fail_at;
    }

    ThrowingDefaultPod() : value(0) {
        if (ctor_count == throw_on_ctor) {
            throw std::runtime_error("pod default ctor boom");
        }
        ++ctor_count;
    }
    ThrowingDefaultPod(const ThrowingDefaultPod&) = default;
    auto operator=(const ThrowingDefaultPod&) -> ThrowingDefaultPod& = default;
    ~ThrowingDefaultPod() = default;
};
static_assert(std::is_trivially_copyable_v<ThrowingDefaultPod>);
static_assert(std::is_trivially_destructible_v<ThrowingDefaultPod>);
static_assert(!std::is_trivially_default_constructible_v<ThrowingDefaultPod>);

struct ThrowingForwardIt
{
    using iterator_category = std::forward_iterator_tag;
    using difference_type = std::ptrdiff_t;
    using value_type = int;

    int idx = 0;
    int fail_at = -1;

    auto operator*() const -> int {
        if (idx == fail_at) {
            throw std::runtime_error("iterator deref boom");
        }
        return idx;
    }
    auto operator++() noexcept -> ThrowingForwardIt& {
        ++idx;
        return *this;
    }
    auto operator++(int) noexcept -> ThrowingForwardIt {
        auto tmp = *this;
        ++idx;
        return tmp;
    }
    auto operator==(const ThrowingForwardIt& other) const noexcept -> bool { return idx == other.idx; }
};
static_assert(std::forward_iterator<ThrowingForwardIt>);

}  // namespace

TEST_CASE("db_vectors::constructor_exception_safety_and_no_leak") {
    // 1. pod_vectra(count) with throwing default constructor — must free allocated buffer (0 bytes leaked under LSan)
    {
        ThrowingDefaultPod::reset(17);
        CHECK_THROWS_AS((void)pod_vectra<ThrowingDefaultPod>(1024), std::runtime_error);
    }

    // 2. pod_vectra(first, last) with throwing iterator — must free allocated buffer (0 bytes leaked under LSan)
    {
        ThrowingForwardIt first{0, 13};
        ThrowingForwardIt last{1024, 13};
        CHECK_THROWS_AS((void)pod_vectra<int>(first, last), std::runtime_error);
    }

    // 3. pod_vectra::resize(count) throwing preserves old size cleanly
    {
        ThrowingDefaultPod::reset(-1);
        pod_vectra<ThrowingDefaultPod> pv(4);
        REQUIRE_EQ(pv.size(), 4U);
        ThrowingDefaultPod::reset(10);
        CHECK_THROWS_AS(pv.resize(128), std::runtime_error);
        CHECK_EQ(pv.size(), 4U);
    }

    // 4. small_vectra inline & heap constructors, copy ctor, copy assign, assign, and realloc_and_emplace_back
    {
        // Default-construct inline (count=3 <= 4) throwing on 2nd element
        ThrowingTracked::reset(2);
        CHECK_THROWS_AS((void)(small_vectra<ThrowingTracked, 4>(3)), std::runtime_error);
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // Default-construct heap (count=16 > 4) throwing on 5th element — must free heap allocation & destroy 0..4
        ThrowingTracked::reset(5);
        CHECK_THROWS_AS((void)(small_vectra<ThrowingTracked, 4>(16)), std::runtime_error);
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // Fill-construct heap throwing on 6th copy
        ThrowingTracked::reset(-1);
        {
            ThrowingTracked src(42);
            ThrowingTracked::throw_on_ctor = 7;  // 1 src + 6 copies succeed, 7th throws
            CHECK_THROWS_AS((void)(small_vectra<ThrowingTracked, 4>(16, src)), std::runtime_error);
            CHECK_EQ(ThrowingTracked::live_count, 1);  // only src alive
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // Copy-construct heap small_vectra throwing mid-copy
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> orig;
            for (int i = 0; i < 12; ++i) orig.emplace_back(i);
            const int before = ThrowingTracked::ctor_count;
            ThrowingTracked::throw_on_ctor = before + 5;
            CHECK_THROWS_AS((void)(small_vectra<ThrowingTracked, 4>(orig)), std::runtime_error);
            CHECK_EQ(ThrowingTracked::live_count, 12);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // Copy-assign and assign(count, value) throwing mid-copy
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> orig;
            for (int i = 0; i < 10; ++i) orig.emplace_back(i);
            small_vectra<ThrowingTracked, 4> dst;
            dst.emplace_back(99);
            dst.emplace_back(100);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 3;
            CHECK_THROWS_AS((dst = orig), std::runtime_error);
            CHECK_EQ(dst.size(), 0U);
            CHECK_EQ(ThrowingTracked::live_count, 10);

            ThrowingTracked::throw_on_ctor = -1;
            ThrowingTracked src(7);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 4;
            CHECK_THROWS_AS(dst.assign(16, src), std::runtime_error);
            CHECK_EQ(dst.size(), 0U);
            CHECK_EQ(ThrowingTracked::live_count, 11);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // realloc_and_emplace_back throwing during growth must free new_data and preserve existing elements
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> v;
            for (int i = 0; i < 4; ++i) v.emplace_back(i);
            ThrowingTracked src(999);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count;  // throw on copy into new_data[4]
            CHECK_THROWS_AS(v.push_back(src), std::runtime_error);
            CHECK_EQ(v.size(), 4U);
            CHECK_EQ(v[0].value, 0);
            CHECK_EQ(v[3].value, 3);
            CHECK_EQ(ThrowingTracked::live_count, 5);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // realloc_and_emplace_back throwing mid-move (k = 2) AFTER new_data[old_size] was already constructed:
        // must destroy new_data[old_size] and new_data[0..1], free new_data, and NOT double-destroy old_data[0..1]
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> v;
            for (int i = 0; i < 4; ++i) v.emplace_back(i + 10);
            ThrowingTracked src(999);
            // +0 constructs new_data[4], +1 moves old[0], +2 moves old[1], +3 throws on move of old[2]
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 3;
            CHECK_THROWS_AS(v.push_back(src), std::runtime_error);
            CHECK_EQ(v.size(), 4U);
            CHECK_EQ(ThrowingTracked::live_count, 5);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // grow_buffer (via reserve) throwing mid-move must free new_data and destroy moved elements
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> v;
            for (int i = 0; i < 4; ++i) v.emplace_back(i + 20);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 2;
            CHECK_THROWS_AS(v.reserve(16), std::runtime_error);
            CHECK_EQ(v.size(), 4U);
            CHECK(v.is_small());
            CHECK_EQ(ThrowingTracked::live_count, 4);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // shrink_heap (via shrink_to_fit when sz > N) throwing mid-move must free new_data
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> v;
            v.reserve(16);
            for (int i = 0; i < 6; ++i) v.emplace_back(i + 30);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 3;
            CHECK_THROWS_AS(v.shrink_to_fit(), std::runtime_error);
            CHECK_EQ(v.size(), 6U);
            CHECK_EQ(v.capacity(), 16U);
            CHECK_EQ(ThrowingTracked::live_count, 6);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        // shrink_to_fit (heap -> inline when sz <= N) throwing mid-move must restore _storage.heap
        ThrowingTracked::reset(-1);
        {
            small_vectra<ThrowingTracked, 4> v;
            v.reserve(16);
            for (int i = 0; i < 3; ++i) v.emplace_back(i + 40);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 2;
            CHECK_THROWS_AS(v.shrink_to_fit(), std::runtime_error);
            CHECK_EQ(v.size(), 3U);
            CHECK_FALSE(v.is_small());
            CHECK_EQ(v.capacity(), 16U);
            CHECK_EQ(ThrowingTracked::live_count, 3);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);
    }

    // 5. static_vectra default, fill, and copy constructors throwing mid-way
    {
        ThrowingTracked::reset(3);
        CHECK_THROWS_AS((void)(static_vectra<ThrowingTracked, 8>(6)), std::runtime_error);
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        ThrowingTracked::reset(-1);
        {
            ThrowingTracked src(55);
            ThrowingTracked::throw_on_ctor = 4;  // 1 src + 3 copies succeed, 4th throws
            CHECK_THROWS_AS((void)(static_vectra<ThrowingTracked, 8>(6, src)), std::runtime_error);
            CHECK_EQ(ThrowingTracked::live_count, 1);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);

        ThrowingTracked::reset(-1);
        {
            static_vectra<ThrowingTracked, 8> orig;
            for (int i = 0; i < 6; ++i) orig.emplace_back(i);
            ThrowingTracked::throw_on_ctor = ThrowingTracked::ctor_count + 2;
            CHECK_THROWS_AS((void)(static_vectra<ThrowingTracked, 8>(orig)), std::runtime_error);
            CHECK_EQ(ThrowingTracked::live_count, 6);
        }
        CHECK_EQ(ThrowingTracked::live_count, 0);
        CHECK_EQ(ThrowingTracked::ctor_count, ThrowingTracked::dtor_count);
    }
}

TEST_CASE("db_vectors::conditional_noexcept_emplace_and_search") {
    // 1. unchecked_emplace_back conditional noexcept on pod_vectra & arena_pod_vectra
    {
        pod_vectra<ThrowingDefaultPod> pv;
        pod_vectra<std::uint32_t> u32_pv;
        static_assert(!noexcept(pv.unchecked_emplace_back()));
        static_assert(noexcept(u32_pv.unchecked_emplace_back(1U)));

        pv.reserve(1);
        ThrowingDefaultPod::reset(0);
        CHECK_THROWS_AS((void)pv.unchecked_emplace_back(), std::runtime_error);
        CHECK_EQ(pv.size(), 0U);

        std::array<std::byte, 1024> arena_buf;
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<ThrowingDefaultPod> av(&mr);
        arena_pod_vectra<std::uint32_t> u32_av(&mr);
        static_assert(!noexcept(av.unchecked_emplace_back()));
        static_assert(noexcept(u32_av.unchecked_emplace_back(1U)));

        av.reserve(1);
        ThrowingDefaultPod::reset(0);
        CHECK_THROWS_AS((void)av.unchecked_emplace_back(), std::runtime_error);
        CHECK_EQ(av.size(), 0U);
    }

    // 2. find / contains / count conditional noexcept on throwing operator==
    {
        struct ThrowingEqPod
        {
            int x;
            auto operator==(const ThrowingEqPod& other) const -> bool {
                if (x == 99 || other.x == 99) {
                    throw std::runtime_error("eq boom");
                }
                return x == other.x;
            }
        };
        static_assert(std::is_trivially_copyable_v<ThrowingEqPod>);

        auto check_search = []<typename Vec>(Vec& v) {
            const ThrowingEqPod needle{99};
            static_assert(!noexcept(v.find(needle)));
            static_assert(!noexcept(v.contains(needle)));
            static_assert(!noexcept(v.count(needle)));
            v.push_back(ThrowingEqPod{1});
            CHECK_THROWS_AS((void)v.find(needle), std::runtime_error);
            CHECK_THROWS_AS((void)v.contains(needle), std::runtime_error);
            CHECK_THROWS_AS((void)v.count(needle), std::runtime_error);
        };

        pod_vectra<ThrowingEqPod> pv;
        check_search(pv);
        pod_vectra<std::uint32_t> u32_pv;
        static_assert(noexcept(u32_pv.find(1U)));
        static_assert(noexcept(u32_pv.contains(1U)));
        static_assert(noexcept(u32_pv.count(1U)));

        std::array<std::byte, 1024> arena_buf;
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<ThrowingEqPod> av(&mr);
        check_search(av);

        static_vectra<ThrowingEqPod, 4> sv;
        check_search(sv);

        small_vectra<ThrowingEqPod, 4> sm;
        check_search(sm);
    }
}
#endif

// NOLINTEND
}  // namespace stdb::container
