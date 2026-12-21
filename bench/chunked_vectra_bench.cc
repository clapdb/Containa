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

#define ANKERL_NANOBENCH_IMPLEMENT
#include <chrono>
#include <cstdint>
#include <deque>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "../nanobench/src/include/nanobench.h"
#include "container/chunked_vectra.hpp"

using namespace stdb::container;

namespace {

struct Record56
{
    uint64_t a = 0;
    uint64_t b = 0;
    uint64_t c = 0;
    uint64_t d = 0;
    uint64_t e = 0;
    uint64_t f = 0;
    uint64_t g = 0;
};
static_assert(sizeof(Record56) == 56);

void run_push_back_u32_benchmark(size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(3).epochs(5).relative(true);
    std::cout << "\n=== push_back uint32_t: " << n << " elements ===\n";

    bench.run("std::vector", [&]() {
        std::vector<uint32_t> v;
        for (size_t i = 0; i < n; ++i) {
            v.push_back(static_cast<uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("std::deque", [&]() {
        std::deque<uint32_t> v;
        for (size_t i = 0; i < n; ++i) {
            v.push_back(static_cast<uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(v.back());
    });

    bench.run("chunked_vectra<uint32_t>", [&]() {
        chunked_vectra<uint32_t> v;
        for (size_t i = 0; i < n; ++i) {
            v.push_back(static_cast<uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(v.back());
    });

    bench.run("std::vector (reserved)", [&]() {
        std::vector<uint32_t> v;
        v.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            v.push_back(static_cast<uint32_t>(i));
        }
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });
}

void run_push_back_record56_benchmark(size_t n) {
    ankerl::nanobench::Bench bench;
    bench.warmup(2).epochs(5).relative(true);
    std::cout << "\n=== push_back Record56 (56B): " << n << " elements ===\n";

    const Record56 sample{1, 2, 3, 4, 5, 6, 7};

    bench.run("std::vector<Record56>", [&]() {
        std::vector<Record56> v;
        for (size_t i = 0; i < n; ++i) {
            v.push_back(sample);
        }
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("std::deque<Record56>", [&]() {
        std::deque<Record56> v;
        for (size_t i = 0; i < n; ++i) {
            v.push_back(sample);
        }
        ankerl::nanobench::doNotOptimizeAway(v.back());
    });

    bench.run("chunked_vectra<Record56>", [&]() {
        chunked_vectra<Record56> v;
        for (size_t i = 0; i < n; ++i) {
            v.push_back(sample);
        }
        ankerl::nanobench::doNotOptimizeAway(v.back());
    });
}

void run_batch_append_u32_benchmark(size_t batch_size, size_t num_batches) {
    std::vector<uint32_t> batch(batch_size);
    std::iota(batch.begin(), batch.end(), 1U);

    ankerl::nanobench::Bench bench;
    bench.warmup(3).epochs(5).relative(true);
    std::cout << "\n=== Batch append (" << num_batches << " x " << batch_size << " uint32_t) ===\n";

    bench.run("std::vector::insert(end)", [&]() {
        std::vector<uint32_t> v;
        for (size_t b = 0; b < num_batches; ++b) {
            v.insert(v.end(), batch.begin(), batch.end());
        }
        ankerl::nanobench::doNotOptimizeAway(v.data());
    });

    bench.run("std::deque::insert(end)", [&]() {
        std::deque<uint32_t> v;
        for (size_t b = 0; b < num_batches; ++b) {
            v.insert(v.end(), batch.begin(), batch.end());
        }
        ankerl::nanobench::doNotOptimizeAway(v.back());
    });

    bench.run("chunked_vectra::append_span", [&]() {
        chunked_vectra<uint32_t> v;
        for (size_t b = 0; b < num_batches; ++b) {
            v.append_span(batch);
        }
        ankerl::nanobench::doNotOptimizeAway(v.back());
    });
}

void run_scan_and_random_access_benchmark(size_t n) {
    std::vector<uint32_t> vec(n);
    std::iota(vec.begin(), vec.end(), 1U);
    std::deque<uint32_t> dq(vec.begin(), vec.end());
    chunked_vectra<uint32_t> cv(vec.begin(), vec.end());

    ankerl::nanobench::Bench scan_bench;
    scan_bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== Sequential scan sum: " << n << " uint32_t ===\n";

    scan_bench.run("std::vector", [&]() {
        uint64_t sum = 0;
        for (uint32_t x : vec) {
            sum += x;
        }
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    scan_bench.run("std::deque", [&]() {
        uint64_t sum = 0;
        for (uint32_t x : dq) {
            sum += x;
        }
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    scan_bench.run("chunked_vectra (iterator)", [&]() {
        uint64_t sum = 0;
        for (uint32_t x : cv) {
            sum += x;
        }
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    scan_bench.run("chunked_vectra (for_each_chunk)", [&]() {
        uint64_t sum = 0;
        cv.for_each_chunk([&](std::span<const uint32_t> s) {
            for (uint32_t x : s) {
                sum += x;
            }
        });
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    std::mt19937_64 rng(42);
    std::vector<size_t> indices(100000);
    for (auto& idx : indices) {
        idx = static_cast<size_t>(rng() % n);
    }

    ankerl::nanobench::Bench rand_bench;
    rand_bench.warmup(5).epochs(7).relative(true);
    std::cout << "\n=== Random access (100K lookups in " << n << " uint32_t) ===\n";

    rand_bench.run("std::vector", [&]() {
        uint64_t sum = 0;
        for (size_t idx : indices) {
            sum += vec[idx];
        }
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    rand_bench.run("std::deque", [&]() {
        uint64_t sum = 0;
        for (size_t idx : indices) {
            sum += dq[idx];
        }
        ankerl::nanobench::doNotOptimizeAway(sum);
    });

    rand_bench.run("chunked_vectra", [&]() {
        uint64_t sum = 0;
        for (size_t idx : indices) {
            sum += cv[idx];
        }
        ankerl::nanobench::doNotOptimizeAway(sum);
    });
}

void measure_max_batch_tail_latency(size_t batch_size, size_t num_batches) {
    std::vector<Record56> batch(batch_size, Record56{1, 2, 3, 4, 5, 6, 7});
    std::cout << "\n=== Max Single-Batch Append Latency (" << num_batches << " x " << batch_size
              << " Record56 = " << (num_batches * batch_size) << " rows) ===\n";

    auto measure = [&](const char* name, auto&& append_fn) {
        int64_t max_us = 0;
        int64_t total_us = 0;
        for (size_t b = 0; b < num_batches; ++b) {
            const auto t0 = std::chrono::steady_clock::now();
            append_fn();
            const auto us =
              std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            total_us += us;
            if (us > max_us) {
                max_us = us;
            }
        }
        std::cout << "  " << name << ": total=" << (static_cast<double>(total_us) / 1000.0)
                  << " ms, max_batch_stall=" << (static_cast<double>(max_us) / 1000.0) << " ms\n";
    };

    {
        std::vector<Record56> v;
        measure("std::vector<Record56>   ", [&]() { v.insert(v.end(), batch.begin(), batch.end()); });
        ankerl::nanobench::doNotOptimizeAway(v.data());
    }
    {
        std::deque<Record56> v;
        measure("std::deque<Record56>    ", [&]() { v.insert(v.end(), batch.begin(), batch.end()); });
        ankerl::nanobench::doNotOptimizeAway(v.back());
    }
    {
        chunked_vectra<Record56> v;
        measure("chunked_vectra<Record56>", [&]() { v.append_span(batch); });
        ankerl::nanobench::doNotOptimizeAway(v.back());
    }
}

}  // namespace

int main() {
    std::cout << "============================================================\n";
    std::cout << "chunked_vectra vs std::vector vs std::deque Benchmark\n";
    std::cout << "============================================================\n";

    run_push_back_u32_benchmark(100000);
    run_push_back_u32_benchmark(1000000);
    run_push_back_record56_benchmark(500000);
    run_batch_append_u32_benchmark(2048, 500);
    run_scan_and_random_access_benchmark(1000000);
    measure_max_batch_tail_latency(2048, 500);

    return 0;
}
