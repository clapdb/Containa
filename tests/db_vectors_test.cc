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
#include <memory>
#include <memory_resource>
#include <numeric>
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

// NOLINTEND
}  // namespace stdb::container
