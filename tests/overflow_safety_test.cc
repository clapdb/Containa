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

#include <cstddef>
#include <limits>
#include <stdexcept>

#include "container/bitmap.hpp"
#include "container/boolean_vector.hpp"
#include "container/dense_map.hpp"
#include "container/devectra.hpp"
#include "container/flat_map.hpp"
#include "container/small_vectra.hpp"
#include "container/static_vectra.hpp"
#include "doctest/doctest.h"

namespace stdb::container {

TEST_CASE("overflow_safety::checked_arithmetic") {
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    std::size_t out = 0;

    CHECK_FALSE(safe::checked_add_size(kMax, 1, &out));
    CHECK_FALSE(safe::checked_add_size(kMax / 2 + 1, kMax / 2 + 1, &out));
    CHECK(safe::checked_add_size(40, 2, &out));
    CHECK(out == 42);

    CHECK_FALSE(safe::checked_sub_size(0, 1, &out));
    CHECK_FALSE(safe::checked_sub_size(5, 6, &out));
    CHECK(safe::checked_sub_size(42, 2, &out));
    CHECK(out == 40);

    CHECK_FALSE(safe::checked_mul_size(kMax, 2, &out));
    CHECK_FALSE(safe::checked_mul_size(kMax / 2 + 1, 2, &out));
    CHECK(safe::checked_mul_size(6, 7, &out));
    CHECK(out == 42);
}

TEST_CASE("overflow_safety::static_vectra_insert_wraparound") {
    static_vectra<int, 8> sv;
    sv.push_back(1);
    sv.push_back(2);

    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    // Previously `_size + count` wrapped to 1 (<= 8) and bypassed throw_if_insufficient.
    CHECK_THROWS_AS(sv.insert(sv.end(), kMax, 99), std::length_error);
    CHECK_THROWS_AS(sv.insert(sv.begin(), kMax - 1, 99), std::length_error);
    CHECK(sv.size() == 2);
    CHECK(sv[0] == 1);
    CHECK(sv[1] == 2);

    // Zero-count insert at valid iterator is a safe no-op.
    auto it = sv.insert(sv.begin() + 1, 0, 77);
    CHECK(it == sv.begin() + 1);
    CHECK(sv.size() == 2);
}

TEST_CASE("overflow_safety::devectra_capacity_overflow") {
    devectra<int> dv;
    dv.push_back(1);
    dv.push_back(2);

    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    // Previously `count * kShiftThreshold` wrapped in make_room_front/back.
    CHECK_THROWS_AS(dv.reserve_front(kMax / 2), std::length_error);
    CHECK_THROWS_AS(dv.reserve_back(kMax / 2), std::length_error);
    CHECK_THROWS_AS(dv.reserve(kMax), std::length_error);
    CHECK_THROWS_AS(dv.resize(kMax), std::length_error);
    CHECK(dv.size() == 2);
    CHECK(dv[0] == 1);
    CHECK(dv[1] == 2);
}

TEST_CASE("overflow_safety::small_vectra_and_dense_map_overflow") {
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();

    small_vectra<int, 4> sv;
    sv.push_back(10);
    CHECK_THROWS_AS(sv.reserve(kMax), std::length_error);
    CHECK(sv.size() == 1);
    CHECK(sv[0] == 10);

    dense_map<int, int> dm;
    dm.emplace(1, 2);
    CHECK_THROWS_AS(dm.reserve(kMax), std::length_error);
    CHECK_THROWS_AS(dm.rehash(kMax), std::length_error);
    CHECK(dm.size() == 1);
    CHECK(dm.at(1) == 2);
}

TEST_CASE("overflow_safety::bitmap_boolean_vector_and_flat_map") {
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();

    // bitmap::words_for_bits previously wrapped to 0 for n > SIZE_MAX - 63.
    CHECK(bitmap_detail::words_for_bits(0) == 0);
    CHECK(bitmap_detail::words_for_bits(1) == 1);
    CHECK(bitmap_detail::words_for_bits(64) == 1);
    CHECK(bitmap_detail::words_for_bits(65) == 2);
    CHECK(bitmap_detail::words_for_bits(kMax) == (kMax - 1) / 64 + 1);
    CHECK_THROWS_AS((void)bitmap_detail::allocate_aligned(kMax / sizeof(uint64_t) + 1), std::length_error);
    CHECK_THROWS_AS((void)bitmap_detail::allocate_aligned(kMax / sizeof(uint64_t)), std::length_error);

    // boolean_vector::insert previously wrapped `_size + count` and allocate_heap wrapped alignment rounding.
    boolean_vector bv;
    bv.push_back(true);
    bv.push_back(false);
    CHECK_THROWS_AS(bv.reserve(kMax), std::length_error);
    CHECK_THROWS_AS(bv.reserve(kMax - 1), std::length_error);
    CHECK_THROWS_AS(bv.insert(bv.end(), kMax, true), std::length_error);
    CHECK_THROWS_AS(bv.insert(bv.begin(), kMax - 1, true), std::length_error);
    CHECK(bv.size() == 2);
    CHECK(bv[0] == true);
    CHECK(bv[1] == false);

    // flat_map::next_power_of_2 previously wrapped to 0 for count > SIZE_MAX / 2.
    flat_map<int, int> fm;
    fm.emplace(7, 42);
    CHECK_THROWS_AS(fm.rehash(kMax), std::length_error);
    CHECK_THROWS_AS(fm.rehash((kMax >> 1) + 2), std::length_error);
    CHECK_THROWS_AS(fm.reserve(kMax), std::length_error);
    CHECK(fm.size() == 1);
    CHECK(fm.at(7) == 42);
}

}  // namespace stdb::container
