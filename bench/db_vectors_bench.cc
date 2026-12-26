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

#define ANKERL_NANOBENCH_IMPLEMENT
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory_resource>
#include <numeric>
#include <vector>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "../nanobench/src/include/nanobench.h"
#include "container/arena_pod_vectra.hpp"
#include "container/pod_vectra.hpp"
#include "container/small_vectra.hpp"
#include "container/static_vectra.hpp"

using namespace stdb::container;

namespace {

struct Record24
{
    std::uint64_t a;
    std::uint64_t b;
    std::uint64_t c;
};
static_assert(sizeof(Record24) == 24);

void bench_small_create_fill_destroy(std::size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== 1. Small vector create + push_back(" << n << " x u32) + sum + destroy ===\n";

    bench.run("std::vector<u32>", [&]() {
        std::vector<std::uint32_t> v;
        for (std::uint32_t i = 0; i < n; ++i) v.push_back(i);
        std::uint64_t sum = 0;
        for (auto x : v) sum += x;
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    bench.run("std::vector<u32> (reserve)", [&]() {
        std::vector<std::uint32_t> v;
        v.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) v.push_back(i);
        std::uint64_t sum = 0;
        for (auto x : v) sum += x;
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    bench.run("small_vectra<u32, 16> (Union-SBO)", [&]() {
        small_vectra<std::uint32_t, 16> v;
        for (std::uint32_t i = 0; i < n; ++i) v.push_back(i);
        std::uint64_t sum = 0;
        for (auto x : v) sum += x;
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    bench.run("static_vectra<u32, 16> (push_back)", [&]() {
        static_vectra<std::uint32_t, 16> v;
        for (std::uint32_t i = 0; i < n; ++i) v.push_back(i);
        std::uint64_t sum = 0;
        for (auto x : v) sum += x;
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    bench.run("static_vectra<u32, 16> (unchecked)", [&]() {
        static_vectra<std::uint32_t, 16> v;
        for (std::uint32_t i = 0; i < n; ++i) v.unchecked_push_back(i);
        std::uint64_t sum = 0;
        for (auto x : v) sum += x;
        ankerl::nanobench::doNotOptimizeAway(sum);
    });
}

void bench_resize_and_fill(std::size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== 2. Allocate/resize(" << n << " x u32) + overwrite (zero-init tax) ===\n";

    std::vector<std::uint32_t> src(n);
    std::iota(src.begin(), src.end(), 1U);

    bench.run("std::vector(n) + memcpy", [&]() {
        std::vector<std::uint32_t> v(n);
        std::memcpy(v.data(), src.data(), n * sizeof(std::uint32_t));
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("pod_vectra::uninitialized(n) + memcpy", [&]() {
        auto v = pod_vectra<std::uint32_t>::uninitialized(n);
        std::memcpy(v.data(), src.data(), n * sizeof(std::uint32_t));
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("pod_vectra<u32,64,64>::uninit + memcpy", [&]() {
        auto v = pod_vectra<std::uint32_t, 64, 64>::uninitialized(n);
        std::memcpy(v.data(), src.data(), n * sizeof(std::uint32_t));
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    std::vector<std::byte> arena_buf(n * sizeof(std::uint32_t) + 4096);
    bench.run("arena_pod_vectra::uninit + memcpy", [&]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        auto v = arena_pod_vectra<std::uint32_t>::uninitialized(n, &mr);
        std::memcpy(v.data(), src.data(), n * sizeof(std::uint32_t));
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });
}

void bench_reserved_hot_loop(std::size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== 3. Reserved hot-loop push_back (" << n << " x u32) ===\n";

    std::vector<std::uint32_t> std_v;
    std_v.reserve(n);
    bench.run("std::vector::push_back (reserved)", [&]() {
        std_v.clear();
        for (std::uint32_t i = 0; i < n; ++i) std_v.push_back(i);
        ankerl::nanobench::doNotOptimizeAway(std_v.data());
    });

    pod_vectra<std::uint32_t> pod_v;
    pod_v.reserve(n);
    bench.run("pod_vectra::push_back (reserved)", [&]() {
        pod_v.clear();
        for (std::uint32_t i = 0; i < n; ++i) pod_v.push_back(i);
        ankerl::nanobench::doNotOptimizeAway(pod_v.data());
    });

    bench.run("pod_vectra::unchecked_push_back", [&]() {
        pod_v.clear();
        for (std::uint32_t i = 0; i < n; ++i) pod_v.unchecked_push_back(i);
        ankerl::nanobench::doNotOptimizeAway(pod_v.data());
    });

    bench.run("pod_vectra::resize_uninit + index", [&]() {
        pod_v.resize_uninitialized(n);
        std::uint32_t* p = pod_v.data();
        for (std::uint32_t i = 0; i < n; ++i) p[i] = i;
        ankerl::nanobench::doNotOptimizeAway(p);
    });
}

void bench_streaming_growth(std::size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(4).epochs(7).relative(true);
    std::cout << "\n=== 4. Unreserved streaming growth (" << n << " x Record24) ===\n";

    const Record24 sample{1, 2, 3};

    bench.run("std::vector<Record24>", [&]() {
        std::vector<Record24> v;
        for (std::size_t i = 0; i < n; ++i) v.push_back(sample);
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("pod_vectra<Record24> (realloc)", [&]() {
        pod_vectra<Record24> v;
        for (std::size_t i = 0; i < n; ++i) v.push_back(sample);
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    std::vector<std::byte> arena_buf(n * sizeof(Record24) * 4 + 65536);
    bench.run("std::pmr::vector<Record24>", [&]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        std::pmr::vector<Record24> v(&mr);
        for (std::size_t i = 0; i < n; ++i) v.push_back(sample);
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("arena_pod_vectra<Record24>", [&]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<Record24> v(&mr);
        for (std::size_t i = 0; i < n; ++i) v.push_back(sample);
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });
}

void bench_vec_of_small_vecs() {
    constexpr std::size_t kOuter = 1024;
    constexpr std::size_t kInner = 4;
    ankerl::nanobench::Bench bench;
    bench.warmup(4).epochs(7).relative(true);
    std::cout << "\n=== 5. Vector of " << kOuter << " small vectors (" << kInner << " x u32 each) ===\n";

    bench.run("std::vector<std::vector<u32>> (24B/ea)", [&]() {
        std::vector<std::vector<std::uint32_t>> outer;
        outer.reserve(kOuter);
        for (std::size_t i = 0; i < kOuter; ++i) {
            auto& v = outer.emplace_back();
            for (std::uint32_t j = 0; j < kInner; ++j) v.push_back(j + static_cast<std::uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(outer.data());
    });

    bench.run("std::vector<small_vectra<u32,4>> (24B/ea)", [&]() {
        std::vector<small_vectra<std::uint32_t, 4>> outer;
        outer.reserve(kOuter);
        for (std::size_t i = 0; i < kOuter; ++i) {
            auto& v = outer.emplace_back();
            for (std::uint32_t j = 0; j < kInner; ++j) v.push_back(j + static_cast<std::uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(outer.data());
    });

    bench.run("std::vector<static_vectra<u32,4>> (20B/ea)", [&]() {
        std::vector<static_vectra<std::uint32_t, 4>> outer;
        outer.reserve(kOuter);
        for (std::size_t i = 0; i < kOuter; ++i) {
            auto& v = outer.emplace_back();
            for (std::uint32_t j = 0; j < kInner; ++j) v.unchecked_push_back(j + static_cast<std::uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(outer.data());
    });
}

void bench_arena_many_vectors() {
    constexpr std::size_t kCount = 512;
    constexpr std::size_t kInner = 16;
    std::vector<std::byte> arena_buf(2 * 1024 * 1024);
    ankerl::nanobench::Bench bench;
    bench.warmup(4).epochs(7).relative(true);
    std::cout << "\n=== 6. Per-query Arena: " << kCount << " vectors x " << kInner << " u32 + teardown ===\n";

    bench.run("std::pmr::vector<u32> (32B, dtor loop)", [&]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        std::pmr::vector<std::pmr::vector<std::uint32_t>> list(&mr);
        list.reserve(kCount);
        for (std::size_t i = 0; i < kCount; ++i) {
            auto& v = list.emplace_back();
            v.resize(kInner);
            for (std::uint32_t j = 0; j < kInner; ++j) v[j] = j;
        }
        ankerl::nanobench::doNotOptimizeAway(list.data());
    });

    bench.run("arena_pod_vectra<u32> (24B, 0ns dtor)", [&]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        auto* list = static_cast<arena_pod_vectra<std::uint32_t>*>(
          mr.allocate(kCount * sizeof(arena_pod_vectra<std::uint32_t>), alignof(arena_pod_vectra<std::uint32_t>)));
        for (std::size_t i = 0; i < kCount; ++i) {
            new (list + i) arena_pod_vectra<std::uint32_t>(arena_pod_vectra<std::uint32_t>::uninitialized(kInner, &mr));
            for (std::uint32_t j = 0; j < kInner; ++j) list[i][j] = j;
        }
        ankerl::nanobench::doNotOptimizeAway(list);
    });
}

void bench_selective_filter_batch(std::size_t batch_size) {
    ankerl::nanobench::Bench bench;
    bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== 7. Selective filter batch (" << batch_size << " rows, ~25% selectivity) ===\n";

    std::vector<std::uint32_t> col(batch_size);
    for (std::size_t i = 0; i < batch_size; ++i) {
        col[i] = static_cast<std::uint32_t>((i * 2654435761ULL) >> 16U);
    }

    const std::uint32_t* col_ptr = col.data();
    const auto n_rows = static_cast<std::uint32_t>(batch_size);

    std::vector<std::uint32_t> std_out;
    std_out.reserve(batch_size);
    bench.run("std::vector::push_back (reserved)", [&, col_ptr, n_rows]() {
        std_out.clear();
        for (std::uint32_t i = 0; i < n_rows; ++i) {
            if ((col_ptr[i] & 3U) == 0U) std_out.push_back(i);
        }
        ankerl::nanobench::doNotOptimizeAway(std_out.data());
    });

    pod_vectra<std::uint32_t> pod_out;
    pod_out.reserve(batch_size);
    bench.run("pod_vectra::push_back (reserved)", [&, col_ptr, n_rows]() {
        pod_out.clear();
        for (std::uint32_t i = 0; i < n_rows; ++i) {
            if ((col_ptr[i] & 3U) == 0U) pod_out.push_back(i);
        }
        ankerl::nanobench::doNotOptimizeAway(pod_out.data());
    });

    bench.run("pod_vectra::begin_append (AppendWriter)", [&, col_ptr, n_rows]() {
        pod_out.clear();
        auto w = pod_out.begin_append(n_rows);
        for (std::uint32_t i = 0; i < n_rows; ++i) {
            if ((col_ptr[i] & 3U) == 0U) w.write_unchecked(i);
        }
        w.commit();
        ankerl::nanobench::doNotOptimizeAway(pod_out.data());
    });

    bench.run("pod_vectra::begin_append (branchless write_if)", [&, col_ptr, n_rows]() {
        pod_out.clear();
        auto w = pod_out.begin_append(n_rows);
        for (std::uint32_t i = 0; i < n_rows; ++i) {
            w.write_if((col_ptr[i] & 3U) == 0U, i);
        }
        w.commit();
        ankerl::nanobench::doNotOptimizeAway(pod_out.data());
    });

    std::vector<std::byte> arena_buf(batch_size * sizeof(std::uint32_t) + 4096);
    bench.run("arena_pod_vectra::begin_append (write_if)", [&, col_ptr, n_rows]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<std::uint32_t> out(&mr);
        auto w = out.begin_append(n_rows);
        for (std::uint32_t i = 0; i < n_rows; ++i) {
            w.write_if((col_ptr[i] & 3U) == 0U, i);
        }
        w.commit();
        ankerl::nanobench::doNotOptimizeAway(out.data());
    });

#if defined(__AVX2__)
    pod_vectra<std::uint32_t, 32> simd_pod_out;
    simd_pod_out.reserve(batch_size);
    bench.run("pod_vectra<u32,32> AVX2 write_masked8_iota_vec", [&, col_ptr, n_rows]() {
        simd_pod_out.clear();
        auto w = simd_pod_out.begin_append_simd(n_rows);
        const __m256i vmask3 = _mm256_set1_epi32(3);
        const __m256i vzero = _mm256_setzero_si256();
        __m256i vbase = _mm256_setzero_si256();
        const __m256i vstep = _mm256_set1_epi32(8);
        for (std::uint32_t i = 0; i < n_rows; i += 8U) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(col_ptr + i));
            const __m256i eq = _mm256_cmpeq_epi32(_mm256_and_si256(v, vmask3), vzero);
            const auto m = static_cast<std::uint8_t>(_mm256_movemask_ps(_mm256_castsi256_ps(eq)));
            w.write_masked8_iota_vec(vbase, m);
            vbase = _mm256_add_epi32(vbase, vstep);
        }
        w.commit();
        ankerl::nanobench::doNotOptimizeAway(simd_pod_out.data());
    });

    bench.run("arena_pod_vectra<u32,32> AVX2 masked8_iota_vec", [&, col_ptr, n_rows]() {
        std::pmr::monotonic_buffer_resource mr(arena_buf.data(), arena_buf.size(), std::pmr::null_memory_resource());
        arena_pod_vectra<std::uint32_t, 32> out(&mr);
        auto w = out.begin_append_simd(n_rows);
        const __m256i vmask3 = _mm256_set1_epi32(3);
        const __m256i vzero = _mm256_setzero_si256();
        __m256i vbase = _mm256_setzero_si256();
        const __m256i vstep = _mm256_set1_epi32(8);
        for (std::uint32_t i = 0; i < n_rows; i += 8U) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(col_ptr + i));
            const __m256i eq = _mm256_cmpeq_epi32(_mm256_and_si256(v, vmask3), vzero);
            const auto m = static_cast<std::uint8_t>(_mm256_movemask_ps(_mm256_castsi256_ps(eq)));
            w.write_masked8_iota_vec(vbase, m);
            vbase = _mm256_add_epi32(vbase, vstep);
        }
        w.commit();
        ankerl::nanobench::doNotOptimizeAway(out.data());
    });
#endif

    // Bitmask-driven bulk selection vector & column filter
    std::vector<std::uint8_t> bitmask(batch_size / 8U, 0);
    for (std::size_t i = 0; i < batch_size; ++i) {
        if ((col[i] & 3U) == 0U) bitmask[i >> 3U] |= static_cast<std::uint8_t>(1U << (i & 7U));
    }
    pod_vectra<std::uint32_t, 32> bm_out;
    bm_out.reserve(batch_size);
    bench.run("pod_vectra::append_indices_from_bitmask", [&]() {
        bm_out.clear();
        bm_out.append_indices_from_bitmask(bitmask.data(), batch_size, 0U);
        ankerl::nanobench::doNotOptimizeAway(bm_out.data());
    });
    bench.run("pod_vectra::append_masked (u32 col)", [&]() {
        bm_out.clear();
        bm_out.append_masked(col.data(), bitmask.data(), batch_size);
        ankerl::nanobench::doNotOptimizeAway(bm_out.data());
    });
}

void bench_simd_find_and_count(std::size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== 8. SIMD find (miss) & count (" << n << " x u32) ===\n";

    std::vector<std::uint32_t> std_v(n);
    pod_vectra<std::uint32_t> pod_v = pod_vectra<std::uint32_t>::uninitialized(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto val = static_cast<std::uint32_t>(i & 63U);
        std_v[i] = val;
        pod_v[i] = val;
    }

    bench.run("std::find (miss)", [&]() {
        auto it = std::find(std_v.begin(), std_v.end(), 999U);
        ankerl::nanobench::doNotOptimizeAway(it);
    });

    bench.run("pod_vectra::find (AVX2, miss)", [&]() {
        auto it = pod_v.find(999U);
        ankerl::nanobench::doNotOptimizeAway(it);
    });

    bench.run("std::count (hit ~1.5%)", [&]() {
        auto c = std::count(std_v.begin(), std_v.end(), 7U);
        ankerl::nanobench::doNotOptimizeAway(c);
    });

    bench.run("pod_vectra::count (AVX2)", [&]() {
        auto c = pod_v.count(7U);
        ankerl::nanobench::doNotOptimizeAway(c);
    });

    std::vector<std::uint8_t> std_u8(n);
    pod_vectra<std::uint8_t> pod_u8 = pod_vectra<std::uint8_t>::uninitialized(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto val = static_cast<std::uint8_t>(i & 63U);
        std_u8[i] = val;
        pod_u8[i] = val;
    }
    bench.run("std::count<u8> (64KB)", [&]() {
        auto c = std::count(std_u8.begin(), std_u8.end(), static_cast<std::uint8_t>(7U));
        ankerl::nanobench::doNotOptimizeAway(c);
    });
    bench.run("pod_vectra<u8>::count (AVX2 sad_epu8)", [&]() {
        auto c = pod_u8.count(static_cast<std::uint8_t>(7U));
        ankerl::nanobench::doNotOptimizeAway(c);
    });
}

}  // namespace

int main() {
    std::cout << "=== Container Footprints ===\n"
              << "  sizeof(std::vector<u32>)              = " << sizeof(std::vector<std::uint32_t>) << " B\n"
              << "  sizeof(pod_vectra<u32>)               = " << sizeof(pod_vectra<std::uint32_t>) << " B\n"
              << "  sizeof(std::pmr::vector<u32>)         = " << sizeof(std::pmr::vector<std::uint32_t>) << " B\n"
              << "  sizeof(arena_pod_vectra<u32>)         = " << sizeof(arena_pod_vectra<std::uint32_t>) << " B\n"
              << "  sizeof(small_vectra<u32, 4>)          = " << sizeof(small_vectra<std::uint32_t, 4>) << " B\n"
              << "  sizeof(small_vectra<u64, 2>)          = " << sizeof(small_vectra<std::uint64_t, 2>) << " B\n"
              << "  sizeof(small_vectra<u8, 16>)          = " << sizeof(small_vectra<std::uint8_t, 16>) << " B\n"
              << "  sizeof(static_vectra<u8, 15>)         = " << sizeof(static_vectra<std::uint8_t, 15>) << " B\n"
              << "  sizeof(static_vectra<u32, 7>)         = " << sizeof(static_vectra<std::uint32_t, 7>) << " B\n"
              << "  sizeof(static_vectra<u32, 8>)         = " << sizeof(static_vectra<std::uint32_t, 8>) << " B\n";

    bench_small_create_fill_destroy(4);
    bench_small_create_fill_destroy(8);
    bench_small_create_fill_destroy(16);
    bench_resize_and_fill(4096);
    bench_resize_and_fill(65536);
    bench_reserved_hot_loop(65536);
    bench_streaming_growth(10000);
    bench_vec_of_small_vecs();
    bench_arena_many_vectors();
    bench_selective_filter_batch(4096);
    bench_simd_find_and_count(65536);
    return 0;
}
