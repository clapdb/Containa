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

#include "container/chunked_vectra.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <compare>
#include <concepts>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <memory>
#include <memory_resource>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace stdb::container {
// NOLINTBEGIN

static_assert(std::random_access_iterator<chunked_vectra<int>::iterator>);
static_assert(std::random_access_iterator<chunked_vectra<int>::const_iterator>);
static_assert(chunked_vectra<uint32_t>::kChunkCapacity == 8192);
static_assert(chunked_vectra<uint64_t>::kChunkCapacity == 4096);
static_assert(chunked_vectra<std::array<char, 56>>::kChunkCapacity == 512);
static_assert(chunked_vectra<std::array<char, 40000>>::kChunkCapacity == 1);

namespace {

struct TrackedObj
{
    static inline int s_live = 0;
    static inline int s_throw_after = -1;  // -1 = disabled

    int value = 0;
    bool moved_from = false;

    static void check_throw() {
        if (s_throw_after == 0) {
            throw std::runtime_error("TrackedObj injected throw");
        }
        if (s_throw_after > 0) {
            --s_throw_after;
        }
    }

    TrackedObj() : value(0) {
        check_throw();
        ++s_live;
    }

    explicit TrackedObj(int v) : value(v) {
        check_throw();
        ++s_live;
    }

    TrackedObj(const TrackedObj& other) : value(other.value) {
        check_throw();
        ++s_live;
    }

    TrackedObj(TrackedObj&& other) noexcept : value(other.value) {
        other.moved_from = true;
        ++s_live;
    }

    auto operator=(const TrackedObj& other) -> TrackedObj& {
        if (this != &other) {
            check_throw();
            value = other.value;
            moved_from = false;
        }
        return *this;
    }

    auto operator=(TrackedObj&& other) noexcept -> TrackedObj& {
        if (this != &other) {
            value = other.value;
            moved_from = false;
            other.moved_from = true;
        }
        return *this;
    }

    ~TrackedObj() { --s_live; }

    auto operator==(const TrackedObj& other) const -> bool { return value == other.value; }
    auto operator<=>(const TrackedObj& other) const { return value <=> other.value; }
};

struct alignas(64) OverAligned64
{
    uint64_t a = 0;
    uint64_t b = 0;

    auto operator==(const OverAligned64&) const -> bool = default;
};

struct Mod10Int
{
    int v = 0;

    friend auto operator==(const Mod10Int& a, const Mod10Int& b) noexcept -> bool { return (a.v % 10) == (b.v % 10); }
};
static_assert(std::has_unique_object_representations_v<Mod10Int>);

enum class Mod2Enum : int
{
    Zero = 0,
    One = 1,
    Two = 2,
};
static_assert(std::has_unique_object_representations_v<Mod2Enum>);

constexpr auto operator==(Mod2Enum a, Mod2Enum b) noexcept -> bool {
    return (static_cast<int>(a) % 2) == (static_cast<int>(b) % 2);
}

struct LegacyLessOnly
{
    int v = 0;

    friend auto operator<(const LegacyLessOnly& a, const LegacyLessOnly& b) noexcept -> bool { return a.v < b.v; }
};

struct NonComparable
{
    int v = 0;
};
static_assert(!std::three_way_comparable<chunked_vectra<NonComparable, 4>>);

struct HookCounts
{
    size_t construct_count = 0;
    size_t destroy_count = 0;
};

template <typename T>
class CountingHookAllocator
{
   public:
    using value_type = T;

    HookCounts* counts = nullptr;

    CountingHookAllocator() noexcept = default;
    explicit CountingHookAllocator(HookCounts* c) noexcept : counts(c) {}

    template <typename U>
    CountingHookAllocator(const CountingHookAllocator<U>& other) noexcept : counts(other.counts) {}

    [[nodiscard]] auto allocate(size_t n) -> T* { return std::allocator<T>{}.allocate(n); }
    void deallocate(T* p, size_t n) noexcept { std::allocator<T>{}.deallocate(p, n); }

    template <typename U, typename... Args>
    void construct(U* p, Args&&... args) {
        if (counts != nullptr) {
            ++counts->construct_count;
        }
        std::construct_at(p, std::forward<Args>(args)...);
    }

    template <typename U>
    void destroy(U* p) noexcept {
        if (counts != nullptr) {
            ++counts->destroy_count;
        }
        std::destroy_at(p);
    }

    template <typename U>
    auto operator==(const CountingHookAllocator<U>& other) const noexcept -> bool {
        return counts == other.counts;
    }
};

class CountingResource : public std::pmr::memory_resource
{
   public:
    size_t alloc_count = 0;
    size_t dealloc_count = 0;
    size_t bytes_allocated = 0;
    size_t bytes_deallocated = 0;
    size_t max_single_alloc = 0;
    bool fail_allocations = false;

    [[nodiscard]] auto balanced() const -> bool {
        return alloc_count == dealloc_count && bytes_allocated == bytes_deallocated;
    }

   protected:
    auto do_allocate(size_t bytes, size_t alignment) -> void* override {
        if (fail_allocations) {
            throw std::bad_alloc();
        }
        ++alloc_count;
        bytes_allocated += bytes;
        max_single_alloc = std::max(max_single_alloc, bytes);
        return std::pmr::get_default_resource()->allocate(bytes, alignment);
    }

    void do_deallocate(void* p, size_t bytes, size_t alignment) override {
        ++dealloc_count;
        bytes_deallocated += bytes;
        std::pmr::get_default_resource()->deallocate(p, bytes, alignment);
    }

    auto do_is_equal(const memory_resource& other) const noexcept -> bool override { return this == &other; }
};

}  // namespace

TEST_CASE("chunked_vectra::basic_and_stability") {
    SUBCASE("default constructor allocates nothing") {
        chunked_vectra<int, 16> v;
        CHECK(v.empty());
        CHECK_EQ(v.size(), 0);
        CHECK_EQ(v.capacity(), 0);
        CHECK_EQ(v.chunk_count(), 0);
        CHECK_EQ(v.allocated_chunk_count(), 0);
        CHECK(v.begin() == v.end());
    }

    SUBCASE("pointer, reference, and iterator stability across many chunks") {
        chunked_vectra<int, 16> v;
        std::vector<const int*> ptrs;
        std::vector<chunked_vectra<int, 16>::iterator> iters;
        constexpr int kCount = 1000;
        for (int i = 0; i < kCount; ++i) {
            auto& ref = v.emplace_back(i * 3);
            ptrs.push_back(&ref);
            iters.push_back(v.begin() + i);
        }
        CHECK_EQ(v.size(), kCount);
        CHECK_EQ(v.chunk_count(), (kCount + 15) / 16);
        for (int i = 0; i < kCount; ++i) {
            CHECK_EQ(ptrs[i], &v[i]);
            CHECK_EQ(*ptrs[i], i * 3);
            CHECK_EQ(*iters[i], i * 3);
            CHECK_EQ(v.at(i), i * 3);
        }
        CHECK_EQ(v.front(), 0);
        CHECK_EQ(v.back(), (kCount - 1) * 3);
        CHECK_THROWS_AS((void)v.at(kCount), std::out_of_range);
    }

    SUBCASE("exact chunk boundary sizes") {
        for (size_t n : {size_t{0}, size_t{1}, size_t{7}, size_t{8}, size_t{9}, size_t{15}, size_t{16}, size_t{17},
                         size_t{64}, size_t{65}}) {
            chunked_vectra<int, 8> v;
            for (size_t i = 0; i < n; ++i) {
                v.push_back(static_cast<int>(i));
            }
            CHECK_EQ(v.size(), n);
            CHECK_EQ(static_cast<size_t>(v.end() - v.begin()), n);
            if (n > 0) {
                auto it = v.end();
                --it;
                CHECK_EQ(*it, static_cast<int>(n - 1));
            }
            std::vector<int> rev(v.rbegin(), v.rend());
            CHECK_EQ(rev.size(), n);
            for (size_t i = 0; i < n; ++i) {
                CHECK_EQ(rev[i], static_cast<int>(n - 1 - i));
            }
        }
    }
}

TEST_CASE("chunked_vectra::constructors_and_assignment") {
    SUBCASE("count and fill constructors") {
        chunked_vectra<int, 8> v1(20);
        CHECK_EQ(v1.size(), 20);
        for (int x : v1) {
            CHECK_EQ(x, 0);
        }

        chunked_vectra<int, 8> v2(20, 42);
        CHECK_EQ(v2.size(), 20);
        for (int x : v2) {
            CHECK_EQ(x, 42);
        }
    }

    SUBCASE("initializer_list and iterator range") {
        chunked_vectra<int, 4> v1{1, 2, 3, 4, 5, 6, 7, 8, 9};
        CHECK_EQ(v1.size(), 9);
        CHECK_EQ(v1.chunk_count(), 3);

        std::deque<int> dq{10, 20, 30, 40, 50};
        chunked_vectra<int, 4> v2(dq.begin(), dq.end());
        CHECK_EQ(v2.size(), 5);
        CHECK_EQ(v2[0], 10);
        CHECK_EQ(v2[4], 50);
    }

    SUBCASE("copy, move, self-assignment") {
        chunked_vectra<std::string, 4> v1;
        for (int i = 0; i < 25; ++i) {
            v1.push_back("str_" + std::to_string(i) + "_padding_past_sso_threshold");
        }
        chunked_vectra<std::string, 4> v2(v1);
        CHECK(v1 == v2);

        const auto* first_ptr = &v2[0];
        chunked_vectra<std::string, 4> v3(std::move(v2));
        CHECK(v2.empty());
        CHECK(v3 == v1);
        CHECK_EQ(&v3[0], first_ptr);

        v3 = v3;  // self copy-assign
        CHECK(v3 == v1);

        auto& self_ref = v3;
        v3 = std::move(self_ref);  // self move-assign
        CHECK(v3 == v1);

        chunked_vectra<std::string, 4> v4;
        v4 = v1;
        CHECK(v4 == v1);

        // Aliased assign(count, v4[3])
        std::string expected = v4[3];
        v4.assign(10, v4[3]);
        CHECK_EQ(v4.size(), 10);
        for (const auto& s : v4) {
            CHECK_EQ(s, expected);
        }
    }
}

TEST_CASE("chunked_vectra::columnar_chunk_apis_and_bulk_append") {
    chunked_vectra<uint32_t, 8> v;
    std::vector<uint32_t> batch1(13);
    std::iota(batch1.begin(), batch1.end(), 100U);
    v.append_span(batch1);
    v.append_fill(10, 777U);

    CHECK_EQ(v.size(), 23);
    CHECK_EQ(v.chunk_count(), 3);
    CHECK_EQ(v.chunk_span(0).size(), 8);
    CHECK_EQ(v.chunk_span(1).size(), 8);
    CHECK_EQ(v.chunk_span(2).size(), 7);

    // Self-overlapping append_span is safe because chunks never relocate.
    v.append_span(v.chunk_span(0));
    CHECK_EQ(v.size(), 31);
    for (size_t i = 0; i < 8; ++i) {
        CHECK_EQ(v[23 + i], 100U + static_cast<uint32_t>(i));
    }

    // for_each_chunk full
    std::vector<uint32_t> flattened;
    v.for_each_chunk([&](std::span<const uint32_t> s) { flattened.insert(flattened.end(), s.begin(), s.end()); });
    CHECK_EQ(flattened.size(), v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        CHECK_EQ(flattened[i], v[i]);
    }

    // for_each_chunk subrange across chunk boundaries
    std::vector<uint32_t> sub;
    v.for_each_chunk(5, 25, [&](std::span<const uint32_t> s) { sub.insert(sub.end(), s.begin(), s.end()); });
    CHECK_EQ(sub.size(), 20);
    for (size_t i = 0; i < 20; ++i) {
        CHECK_EQ(sub[i], v[5 + i]);
    }

    // Empty subrange invokes callback 0 times
    size_t calls = 0;
    v.for_each_chunk(10, 10, [&](std::span<const uint32_t>) { ++calls; });
    CHECK_EQ(calls, 0);
}

TEST_CASE("chunked_vectra::truncate_resize_shrink_to_fit") {
    TrackedObj::s_live = 0;
    TrackedObj::s_throw_after = -1;
    {
        chunked_vectra<TrackedObj, 8> v;
        for (int i = 0; i < 30; ++i) {
            v.emplace_back(i);
        }
        CHECK_EQ(TrackedObj::s_live, 30);
        const size_t cap_before = v.capacity();
        CHECK_EQ(cap_before, 32);

        // No-op when new_size >= size
        v.truncate(50);
        CHECK_EQ(v.size(), 30);
        CHECK_EQ(TrackedObj::s_live, 30);

        // Shrink across multiple chunks without releasing capacity
        v.truncate(10);
        CHECK_EQ(v.size(), 10);
        CHECK_EQ(v.capacity(), cap_before);
        CHECK_EQ(TrackedObj::s_live, 10);
        for (int i = 0; i < 10; ++i) {
            CHECK_EQ(v[i].value, i);
        }

        // shrink_to_fit frees unused trailing chunks
        v.shrink_to_fit();
        CHECK_EQ(v.allocated_chunk_count(), 2);
        CHECK_EQ(v.capacity(), 16);
        CHECK_EQ(TrackedObj::s_live, 10);

        // Grow back with resize
        v.resize(20, TrackedObj(99));
        CHECK_EQ(v.size(), 20);
        CHECK_EQ(TrackedObj::s_live, 20);
        CHECK_EQ(v[9].value, 9);
        CHECK_EQ(v[10].value, 99);
        CHECK_EQ(v[19].value, 99);

        v.clear();
        CHECK(v.empty());
        CHECK_EQ(TrackedObj::s_live, 0);
        CHECK_GT(v.capacity(), 0);

        v.shrink_to_fit();
        CHECK_EQ(v.capacity(), 0);
        CHECK_EQ(v.allocated_chunk_count(), 0);
    }
    CHECK_EQ(TrackedObj::s_live, 0);
}

TEST_CASE("chunked_vectra::insert_emplace_erase_and_stl_algorithms") {
    SUBCASE("trivial int insert/erase/sort/binary_search") {
        chunked_vectra<int, 4> v{1, 2, 3, 4, 5, 6};
        v.insert(v.begin(), 0);
        v.insert(v.end(), 7);
        v.insert(v.begin() + 4, 3, 99);
        // [0, 1, 2, 3, 99, 99, 99, 4, 5, 6, 7]
        std::vector<int> expected{0, 1, 2, 3, 99, 99, 99, 4, 5, 6, 7};
        CHECK(std::equal(v.begin(), v.end(), expected.begin(), expected.end()));

        // Aliased insert from own element
        v.insert(v.begin() + 2, v[5]);
        expected.insert(expected.begin() + 2, expected[5]);
        CHECK(std::equal(v.begin(), v.end(), expected.begin(), expected.end()));

        // Erase single & range
        auto it = v.erase(v.begin() + 2);
        expected.erase(expected.begin() + 2);
        CHECK_EQ(it - v.begin(), 2);
        CHECK(std::equal(v.begin(), v.end(), expected.begin(), expected.end()));

        auto it2 = v.erase(v.begin() + 4, v.begin() + 7);
        expected.erase(expected.begin() + 4, expected.begin() + 7);
        CHECK_EQ(it2 - v.begin(), 4);
        CHECK(std::equal(v.begin(), v.end(), expected.begin(), expected.end()));

        // std::erase / std::erase_if
        v.push_back(3);
        CHECK_EQ(std::erase(v, 3), 2);
        CHECK_EQ(std::erase_if(v, [](int x) { return x % 2 == 0; }), 4);

        // std::sort & std::lower_bound across chunks
        chunked_vectra<int, 8> unsorted;
        for (int i = 50; i >= 1; --i) {
            unsorted.push_back(i);
        }
        std::sort(unsorted.begin(), unsorted.end());
        CHECK(std::is_sorted(unsorted.begin(), unsorted.end()));
        auto lb = std::lower_bound(unsorted.begin(), unsorted.end(), 27);
        CHECK(lb != unsorted.end());
        CHECK_EQ(*lb, 27);
        CHECK_EQ(lb - unsorted.begin(), 26);
    }

    SUBCASE("non-trivial std::string insert/emplace/erase") {
        chunked_vectra<std::string, 4> v;
        for (int i = 0; i < 10; ++i) {
            v.push_back("item_" + std::to_string(i) + "_long_string_to_allocate_heap");
        }
        std::vector<std::string> ref(v.begin(), v.end());

        v.insert(v.begin() + 3, v[7]);
        ref.insert(ref.begin() + 3, ref[7]);
        CHECK(std::equal(v.begin(), v.end(), ref.begin(), ref.end()));

        v.emplace(v.begin(), v.back());
        ref.emplace(ref.begin(), ref.back());
        CHECK(std::equal(v.begin(), v.end(), ref.begin(), ref.end()));

        v.erase(v.begin() + 2, v.begin() + 6);
        ref.erase(ref.begin() + 2, ref.begin() + 6);
        CHECK(std::equal(v.begin(), v.end(), ref.begin(), ref.end()));
    }

    SUBCASE("move-only unique_ptr and over-aligned 64-byte type") {
        chunked_vectra<std::unique_ptr<int>, 4> ptrs;
        for (int i = 0; i < 15; ++i) {
            ptrs.push_back(std::make_unique<int>(i * 10));
        }
        ptrs.insert(ptrs.begin() + 5, std::make_unique<int>(999));
        CHECK_EQ(*ptrs[5], 999);
        CHECK_EQ(*ptrs[6], 50);
        ptrs.erase(ptrs.begin() + 5);
        CHECK_EQ(*ptrs[5], 50);

        chunked_vectra<OverAligned64, 4> aligned;
        for (uint64_t i = 0; i < 20; ++i) {
            auto& elem = aligned.emplace_back(OverAligned64{i, i * 2});
            CHECK_EQ(reinterpret_cast<uintptr_t>(&elem) % 64, 0);
        }
        CHECK_EQ(aligned[19].b, 38);
    }
}

TEST_CASE("chunked_vectra::exception_safety") {
    TrackedObj::s_live = 0;
    TrackedObj::s_throw_after = -1;

    SUBCASE("constructor throws mid-fill without leaking") {
        TrackedObj::s_throw_after = 11;
        CHECK_THROWS_AS((chunked_vectra<TrackedObj, 4>(20, TrackedObj(7))), std::runtime_error);
        TrackedObj::s_throw_after = -1;
        CHECK_EQ(TrackedObj::s_live, 0);
    }

    SUBCASE("copy constructor throws mid-copy without leaking") {
        chunked_vectra<TrackedObj, 4> src;
        for (int i = 0; i < 15; ++i) {
            src.emplace_back(i);
        }
        CHECK_EQ(TrackedObj::s_live, 15);
        TrackedObj::s_throw_after = 9;
        CHECK_THROWS_AS((chunked_vectra<TrackedObj, 4>(src)), std::runtime_error);
        TrackedObj::s_throw_after = -1;
        CHECK_EQ(TrackedObj::s_live, 15);
    }
    CHECK_EQ(TrackedObj::s_live, 0);

    SUBCASE("emplace_back strong guarantee on throw") {
        chunked_vectra<TrackedObj, 4> v;
        for (int i = 0; i < 8; ++i) {
            v.emplace_back(i);
        }
        CHECK_EQ(v.size(), 8);
        TrackedObj::s_throw_after = 0;
        CHECK_THROWS_AS(v.emplace_back(999), std::runtime_error);
        TrackedObj::s_throw_after = -1;
        CHECK_EQ(v.size(), 8);
        CHECK_EQ(TrackedObj::s_live, 8);
        for (int i = 0; i < 8; ++i) {
            CHECK_EQ(v[i].value, i);
        }
    }
    CHECK_EQ(TrackedObj::s_live, 0);

    SUBCASE("shrink_to_fit bad_alloc syncs tail cursor before subsequent push_back") {
        CountingResource res;
        {
            stdb::pmr::chunked_vectra<int, 4> v(&res);
            v.resize(4);
            v[0] = 10;
            v[1] = 20;
            v[2] = 30;
            v[3] = 40;
            v.reserve(12);
            CHECK_EQ(v.size(), 4);
            CHECK_EQ(v.allocated_chunk_count(), 3);

            res.fail_allocations = true;
            CHECK_THROWS_AS(v.shrink_to_fit(), std::bad_alloc);
            res.fail_allocations = false;

            CHECK_EQ(v.size(), 4);
            CHECK_EQ(v.allocated_chunk_count(), 1);
            v.push_back(50);
            v.push_back(60);
            CHECK_EQ(v.size(), 6);
            CHECK_EQ(v[0], 10);
            CHECK_EQ(v[3], 40);
            CHECK_EQ(v[4], 50);
            CHECK_EQ(v[5], 60);
        }
        CHECK(res.balanced());
    }

    SUBCASE("bulk growth guards against size_t overflow") {
        constexpr size_t kMax = std::numeric_limits<size_t>::max();
        chunked_vectra<int, 4> v{1};

        CHECK_THROWS_AS(v.append_fill(kMax, 2), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        CHECK_THROWS_AS(v.resize(kMax), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        CHECK_THROWS_AS(v.resize(kMax, 2), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        CHECK_THROWS_AS(v.insert(v.begin(), kMax, 2), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        CHECK_THROWS_AS(v.insert(v.end(), kMax, 2), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        CHECK_THROWS_AS(v.assign(kMax, 2), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        CHECK_THROWS_AS(v.reserve(v.max_size() + 1), std::length_error);
        CHECK_EQ(v.size(), 1);
        CHECK_EQ(v[0], 1);

        // Non-trivial element path (else branch in shift_right_and_insert_fill)
        chunked_vectra<std::string, 4> vs{"keep"};
        CHECK_THROWS_AS(vs.insert(vs.begin(), kMax, "overflow"), std::length_error);
        CHECK_EQ(vs.size(), 1);
        CHECK_EQ(vs[0], "keep");
    }
}

TEST_CASE("chunked_vectra::comparisons_and_swap") {
    chunked_vectra<int, 4> a{1, 2, 3, 4, 5};
    chunked_vectra<int, 4> b{1, 2, 3, 4, 6};
    chunked_vectra<int, 4> c{1, 2, 3, 4, 5, 0};
    CHECK(a == a);
    CHECK(a != b);
    CHECK(a < b);
    CHECK(b > a);
    CHECK(a < c);
    CHECK(c > a);

    std::swap(a, b);
    CHECK_EQ(a[4], 6);
    CHECK_EQ(b[4], 5);

    // Custom operator== on padding-free user struct and enum must not be bypassed by memcmp.
    CHECK(chunked_vectra<Mod10Int, 4>{Mod10Int{1}} == chunked_vectra<Mod10Int, 4>{Mod10Int{11}});
    chunked_vectra<Mod10Int, 4> m1{Mod10Int{1}, Mod10Int{2}, Mod10Int{3}, Mod10Int{4}, Mod10Int{5}};
    chunked_vectra<Mod10Int, 4> m2{Mod10Int{11}, Mod10Int{22}, Mod10Int{33}, Mod10Int{44}, Mod10Int{55}};
    CHECK(m1 == m2);
    m2[4] = Mod10Int{56};
    CHECK(m1 != m2);

    CHECK(chunked_vectra<Mod2Enum, 4>{Mod2Enum::Zero} == chunked_vectra<Mod2Enum, 4>{Mod2Enum::Two});
    CHECK(chunked_vectra<Mod2Enum, 4>{Mod2Enum::Zero} != chunked_vectra<Mod2Enum, 4>{Mod2Enum::One});

    // Pointer fast path still works cleanly.
    int x = 1;
    int y = 2;
    chunked_vectra<int*, 4> p1{&x, &y};
    chunked_vectra<int*, 4> p2{&x, &y};
    chunked_vectra<int*, 4> p3{&y, &x};
    CHECK(p1 == p2);
    CHECK(p1 != p3);

    // Comparison category propagation: int -> strong_ordering.
    static_assert(std::same_as<decltype(a <=> b), std::strong_ordering>);
    CHECK_EQ(a <=> a, std::strong_ordering::equal);

    // Floating-point partial_ordering and NaN unordered semantics.
    constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
    chunked_vectra<double, 4> d_nan{kNaN};
    chunked_vectra<double, 4> d_zero{0.0};
    chunked_vectra<double, 4> d_neg_zero{-0.0};
    static_assert(std::same_as<decltype(d_nan <=> d_zero), std::partial_ordering>);

    // NaN vs 0.0
    CHECK_EQ(d_nan <=> d_zero, std::partial_ordering::unordered);
    CHECK_FALSE(d_nan < d_zero);
    CHECK_FALSE(d_nan <= d_zero);
    CHECK_FALSE(d_nan > d_zero);
    CHECK_FALSE(d_nan >= d_zero);
    CHECK(d_nan != d_zero);

    // NaN vs NaN
    CHECK_EQ(d_nan <=> d_nan, std::partial_ordering::unordered);
    CHECK_FALSE(d_nan < d_nan);
    CHECK_FALSE(d_nan <= d_nan);
    CHECK_FALSE(d_nan > d_nan);
    CHECK_FALSE(d_nan >= d_nan);
    CHECK(d_nan != d_nan);

    // -0.0 vs +0.0
    CHECK_EQ(d_neg_zero <=> d_zero, std::partial_ordering::equivalent);
    CHECK(d_neg_zero == d_zero);
    CHECK(d_neg_zero <= d_zero);
    CHECK(d_neg_zero >= d_zero);
    CHECK_FALSE(d_neg_zero < d_zero);
    CHECK_FALSE(d_neg_zero > d_zero);

    // Multi-chunk floats with NaN in chunk 2 (remainder chunk, index 8)
    chunked_vectra<double, 4> mc_nan_rem{1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, kNaN};
    chunked_vectra<double, 4> mc_ok_rem{1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0};
    CHECK_EQ(mc_nan_rem <=> mc_ok_rem, std::partial_ordering::unordered);
    CHECK_FALSE(mc_nan_rem < mc_ok_rem);
    CHECK_FALSE(mc_nan_rem <= mc_ok_rem);
    CHECK_FALSE(mc_nan_rem > mc_ok_rem);
    CHECK_FALSE(mc_nan_rem >= mc_ok_rem);
    CHECK(mc_nan_rem != mc_ok_rem);

    // Multi-chunk floats with NaN in full chunk 2 (index 9 of 12)
    chunked_vectra<double, 4> mc_nan_full{1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, kNaN, 11.0, 12.0};
    chunked_vectra<double, 4> mc_ok_full{1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0, 12.0};
    CHECK_EQ(mc_nan_full <=> mc_ok_full, std::partial_ordering::unordered);
    CHECK_FALSE(mc_nan_full < mc_ok_full);
    CHECK_FALSE(mc_nan_full <= mc_ok_full);
    CHECK_FALSE(mc_nan_full > mc_ok_full);
    CHECK_FALSE(mc_nan_full >= mc_ok_full);
    CHECK(mc_nan_full != mc_ok_full);

    // Legacy struct defining only operator< yields std::weak_ordering.
    chunked_vectra<LegacyLessOnly, 4> l1{LegacyLessOnly{1}, LegacyLessOnly{2}, LegacyLessOnly{3}, LegacyLessOnly{4},
                                         LegacyLessOnly{5}};
    chunked_vectra<LegacyLessOnly, 4> l2{LegacyLessOnly{1}, LegacyLessOnly{2}, LegacyLessOnly{3}, LegacyLessOnly{4},
                                         LegacyLessOnly{5}};
    chunked_vectra<LegacyLessOnly, 4> l3{LegacyLessOnly{1}, LegacyLessOnly{2}, LegacyLessOnly{3}, LegacyLessOnly{4},
                                         LegacyLessOnly{6}};
    chunked_vectra<LegacyLessOnly, 4> l4{LegacyLessOnly{1}, LegacyLessOnly{2}, LegacyLessOnly{3}, LegacyLessOnly{4}};
    static_assert(std::same_as<decltype(l1 <=> l2), std::weak_ordering>);
    CHECK_EQ(l1 <=> l2, std::weak_ordering::equivalent);
    CHECK_EQ(l1 <=> l3, std::weak_ordering::less);
    CHECK_EQ(l3 <=> l1, std::weak_ordering::greater);
    CHECK_EQ(l4 <=> l1, std::weak_ordering::less);
    CHECK_EQ(l1 <=> l4, std::weak_ordering::greater);
    CHECK(l1 < l3);
    CHECK(l1 <= l2);
    CHECK(l3 > l1);
    CHECK(l1 >= l2);
}

TEST_CASE("chunked_vectra::pmr_allocator_and_bounded_allocations") {
    CountingResource r1;
    CountingResource r2;
    {
        stdb::pmr::chunked_vectra<uint64_t, 64> v1(&r1);
        for (uint64_t i = 0; i < 5000; ++i) {
            v1.push_back(i);
        }
        // Each chunk is 64 * 8 = 512 bytes; dir max is 128 * 8 = 1024 bytes.
        // Never allocates a monolithic 40KB+ buffer.
        CHECK_LE(r1.max_single_alloc, 2048);

        // Allocator-extended copy into different resource
        stdb::pmr::chunked_vectra<uint64_t, 64> v2(v1, &r2);
        CHECK(v1 == v2);
        CHECK_GT(r2.alloc_count, 0);

        // Move-assign across unequal memory resources copies/moves elements into target resource
        stdb::pmr::chunked_vectra<uint64_t, 64> v3(&r2);
        v3 = std::move(v1);
        CHECK(v3 == v2);
        CHECK_EQ(v3.get_allocator().resource(), &r2);

        // Move-construct with different resource
        stdb::pmr::chunked_vectra<uint64_t, 64> v4(std::move(v3), &r1);
        CHECK(v4 == v2);
        CHECK_EQ(v4.get_allocator().resource(), &r1);
    }
    CHECK(r1.balanced());
    CHECK(r2.balanced());
}

TEST_CASE("chunked_vectra::custom_allocator_construct_destroy_hooks") {
    HookCounts counts;
    CountingHookAllocator<int> alloc(&counts);
    {
        chunked_vectra<int, 4, CountingHookAllocator<int>> v(alloc);

        v.resize(3);
        CHECK_EQ(counts.construct_count, 3);
        CHECK_EQ(counts.destroy_count, 0);

        v.truncate(1);
        CHECK_EQ(counts.destroy_count, 2);

        v.clear();
        CHECK_EQ(counts.construct_count, 3);
        CHECK_EQ(counts.destroy_count, 3);

        v.push_back(10);
        v.emplace_back(20);
        const std::array<int, 5> batch{1, 2, 3, 4, 5};
        v.append_span(batch);
        v.append_fill(3, 99);
        CHECK_EQ(v.size(), 10);
        CHECK_EQ(counts.construct_count - counts.destroy_count, v.size());

        v.insert(v.begin() + 2, 2, 77);
        CHECK_EQ(v.size(), 12);
        CHECK_EQ(counts.construct_count - counts.destroy_count, v.size());

        v.erase(v.begin() + 1, v.begin() + 5);
        CHECK_EQ(v.size(), 8);
        CHECK_EQ(counts.construct_count - counts.destroy_count, v.size());

        v.pop_back();
        CHECK_EQ(v.size(), 7);
        CHECK_EQ(counts.construct_count - counts.destroy_count, v.size());

        v.resize(2);
        CHECK_EQ(v.size(), 2);
        CHECK_EQ(counts.construct_count - counts.destroy_count, v.size());
    }
    CHECK_GT(counts.construct_count, 0);
    CHECK_EQ(counts.construct_count, counts.destroy_count);
}

TEST_CASE("chunked_vectra::differential_fuzz_vs_std_vector") {
    CountingResource res;
    {
        stdb::pmr::chunked_vectra<std::string, 16> cv(&res);
        std::vector<std::string> ref;
        std::mt19937_64 rng(0xC0FFEE1234ULL);

        for (int step = 0; step < 5000; ++step) {
            const int op = static_cast<int>(rng() % 100);
            if (op < 40) {
                std::string s = "v_" + std::to_string(step) + "_" + std::string(rng() % 32, 'x');
                cv.push_back(s);
                ref.push_back(std::move(s));
            } else if (op < 55) {
                const size_t n = static_cast<size_t>(rng() % 20);
                std::string s = "fill_" + std::to_string(step);
                cv.append_fill(n, s);
                ref.insert(ref.end(), n, s);
            } else if (op < 65 && !ref.empty()) {
                cv.pop_back();
                ref.pop_back();
            } else if (op < 75) {
                const size_t idx = ref.empty() ? 0 : static_cast<size_t>(rng() % (ref.size() + 1));
                std::string s = "ins_" + std::to_string(step);
                cv.insert(cv.begin() + static_cast<std::ptrdiff_t>(idx), s);
                ref.insert(ref.begin() + static_cast<std::ptrdiff_t>(idx), std::move(s));
            } else if (op < 85 && !ref.empty()) {
                const size_t a = static_cast<size_t>(rng() % ref.size());
                const size_t b = std::min(ref.size(), a + static_cast<size_t>(rng() % 8) + 1);
                cv.erase(cv.begin() + static_cast<std::ptrdiff_t>(a), cv.begin() + static_cast<std::ptrdiff_t>(b));
                ref.erase(ref.begin() + static_cast<std::ptrdiff_t>(a), ref.begin() + static_cast<std::ptrdiff_t>(b));
            } else if (op < 92 && !ref.empty()) {
                const size_t new_sz = static_cast<size_t>(rng() % (ref.size() + 1));
                cv.truncate(new_sz);
                ref.resize(new_sz);
            } else if (op < 96) {
                cv.shrink_to_fit();
            } else {
                const size_t new_sz = static_cast<size_t>(rng() % 40);
                cv.resize(new_sz, "rz");
                ref.resize(new_sz, "rz");
            }

            REQUIRE_EQ(cv.size(), ref.size());
            if ((step & 63) == 0) {
                for (size_t i = 0; i < ref.size(); ++i) {
                    REQUIRE_EQ(cv[i], ref[i]);
                }
            }
        }
        CHECK(std::equal(cv.begin(), cv.end(), ref.begin(), ref.end()));
    }
    CHECK(res.balanced());
}

// NOLINTEND
}  // namespace stdb::container
