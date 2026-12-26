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

#include <cstdint>
#include <limits>
#include <numeric>
#include <type_traits>

#include "container/arena_pod_vectra.hpp"
#include "container/pod_vectra.hpp"
#include "container/small_vectra.hpp"
#include "container/static_vectra.hpp"
#include "doctest/doctest.h"

namespace stdb::container {

namespace {

constexpr auto build_constexpr_static_vectra() -> int {
    static_vectra<int, 8> v;
    v.push_back(10);
    v.emplace_back(20);
    (void)v.try_push_back(30);
    (void)v.unchecked_push_back(40);
    v.insert(v.begin() + 1, 15);
    v.insert(v.begin() + 2, 2, 17);
    (void)std::erase(v, 17);
    v.pop_back();  // removes 40 -> {10, 15, 20, 30}

    static_vectra<int, 8> other = {10, 15, 20, 30};
    if (v != other) return -1;
    if ((v <=> other) != std::strong_ordering::equal) return -2;

    static_vectra<int, 4> smaller = {10, 15, 20, 30};
    if (v != smaller) return -3;

    if (!v.contains(20)) return -4;
    if (v.count(15) != 1) return -5;
    if (v.find(30) != v.begin() + 3) return -6;

    {
        auto w = v.begin_append(2);
        w.write_unchecked(5);
        w.write_if(false, 999);
        w.write_if(true, 100);
        w.commit();
    }

    int sum = 0;
    for (int x : v) sum += x;
    return sum;  // 10 + 15 + 20 + 30 + 5 + 100 = 180
}

static_assert(build_constexpr_static_vectra() == 180);

constexpr auto test_constexpr_static_vectra_resize_and_assign() -> int {
    static_vectra<std::uint32_t, 8> v(3, 7U);
    v.resize(5);        // {7, 7, 7, 0, 0}
    v.assign(4, v[0]);  // self-aliased assign in constexpr -> {7, 7, 7, 7}
    const std::uint32_t extra[2] = {1U, 2U};
    v.append_unchecked(extra, 2);
    static_vectra<std::uint32_t, 8> a = {1U, 2U};
    std::swap(v, a);
    return static_cast<int>(a.size() * 100 + v[0] + v[1]);  // 603
}

static_assert(test_constexpr_static_vectra_resize_and_assign() == 603);

// Saturation & checked arithmetic in constant evaluation
static_assert(safe::saturating_add<std::uint32_t>(std::numeric_limits<std::uint32_t>::max(), 10U) ==
              std::numeric_limits<std::uint32_t>::max());
static_assert(safe::saturating_add<std::int32_t>(std::numeric_limits<std::int32_t>::max(), 1) ==
              std::numeric_limits<std::int32_t>::max());
static_assert(safe::saturating_add<std::int32_t>(std::numeric_limits<std::int32_t>::min(), -1) ==
              std::numeric_limits<std::int32_t>::min());
static_assert(safe::saturating_sub<std::uint32_t>(3U, 10U) == 0U);
static_assert(safe::saturating_mul<std::uint32_t>(std::numeric_limits<std::uint32_t>::max(), 2U) ==
              std::numeric_limits<std::uint32_t>::max());
static_assert(safe::checked_add_or_trap(10U, 32U) == 42U);
static_assert(safe::checked_mul_or_trap(6U, 7U) == 42U);

// Footprint & triviality preserved with constexpr storage
static_assert(sizeof(static_vectra<std::uint8_t, 15>) == 16);
static_assert(std::is_trivially_copyable_v<static_vectra<std::uint32_t, 8>>);
static_assert(std::is_trivially_destructible_v<static_vectra<std::uint32_t, 8>>);

}  // namespace

TEST_CASE("cpp26::constexpr_static_vectra_and_safe_arithmetic") {
    constexpr int sum = build_constexpr_static_vectra();
    CHECK(sum == 180);
    CHECK(test_constexpr_static_vectra_resize_and_assign() == 603);

#if CONTAINA_CPP26
    CHECK(__cplusplus > 202302L);
#endif

    // Runtime verification matches compile-time results
    CHECK(safe::saturating_add<std::uint64_t>(std::numeric_limits<std::uint64_t>::max(), 1U) ==
          std::numeric_limits<std::uint64_t>::max());
    CHECK(safe::saturating_sub<std::uint64_t>(0U, 1U) == 0U);
    CHECK(safe::saturating_mul<std::uint64_t>(std::numeric_limits<std::uint64_t>::max(), 3U) ==
          std::numeric_limits<std::uint64_t>::max());
}

}  // namespace stdb::container
