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

#pragma once

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

#include "container_base.hpp"
#include "safecpp_containa.hpp"

namespace stdb::container {

/*
 * pod_vectra is a database-oriented contiguous buffer for trivially copyable (POD) types.
 *
 * Design goals (inspired by ClickHouse PODArray & ClapDB PlainColumn):
 *   - 16-byte header: { T* _data; uint32_t load_size(); uint32_t load_cap(); } (vs 24B std::vector).
 *     size() is a single 32-bit load — never an expensive division for non-power-of-two sizeof(T).
 *   - Uninitialized growth APIs: uninitialized(n), resize_uninitialized(n), resize_for_overwrite(n),
 *     reserve_for_overwrite(n), append_uninitialized(n) avoid redundant memset(0) passes.
 *   - realloc() fast path for standard alignments (in-place growth without copy when supported)
 *     and over-aligned allocation (e.g. 64B cache-line / AVX-512 alignment) when requested.
 *   - Optional PadRight trailing bytes (e.g. 16B/64B) so SIMD loops can read/write full vectors
 *     past data() + size() without scalar tail branches or out-of-bounds memory access.
 *   - Zero element destruction loop in ~pod_vectra() (single free).
 *   - Raw pointer iterators (T* / const T*) for minimal abstraction overhead.
 */
template <typename T, std::size_t PadRight = 0, std::size_t Alignment = alignof(T)>
class pod_vectra
{
    static_assert(std::is_trivially_copyable_v<T>, "pod_vectra requires std::is_trivially_copyable_v<T>");
    static_assert(Alignment >= alignof(T) && (Alignment & (Alignment - 1U)) == 0U,
                  "pod_vectra Alignment must be a power of two >= alignof(T)");

   public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using pointer = T*;
    using const_pointer = const T*;
    using reference = T&;
    using const_reference = const T&;
    using iterator = T*;
    using const_iterator = const T*;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    static constexpr std::size_t pad_right_bytes = PadRight;
    static constexpr std::size_t alignment_bytes = Alignment;

   private:
    static constexpr bool kOverAligned = (Alignment > alignof(std::max_align_t));
    static constexpr size_type kMaxElements =
      std::min<size_type>(std::numeric_limits<std::uint32_t>::max(), (kFastVectorMaxSize - PadRight) / sizeof(T));
    static constexpr std::uint32_t kMinInitialCap =
      sizeof(T) >= 64 ? 4U : static_cast<std::uint32_t>(std::max<std::size_t>(4U, 64U / sizeof(T)));

    // Distinct scoped enum prevents C++ TBAA aliasing with uint32_t* element stores in hot push_back loops.
    enum class Size32 : std::uint32_t
    {
    };

    T* _data = nullptr;
    Size32 _size_raw{0};
    Size32 _cap_raw{0};

    [[nodiscard, gnu::always_inline]] constexpr auto load_size() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(_size_raw);
    }
    [[nodiscard, gnu::always_inline]] constexpr auto load_cap() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(_cap_raw);
    }
    [[gnu::always_inline]] constexpr void store_size(std::uint32_t v) noexcept { _size_raw = static_cast<Size32>(v); }
    [[gnu::always_inline]] constexpr void store_cap(std::uint32_t v) noexcept { _cap_raw = static_cast<Size32>(v); }

    [[gnu::always_inline]] static void check_max_size(size_type count) {
        if (count > kMaxElements) [[unlikely]] {
            CONTAINA_THROW_LENGTH_ERROR("pod_vectra: size exceeds max_size");
        }
    }

    [[nodiscard, gnu::always_inline]] static auto alloc_bytes(size_type cap) noexcept -> size_type {
        return safe::checked_add_or_trap(safe::checked_mul_or_trap(cap, sizeof(T)), PadRight);
    }

    [[nodiscard]] static auto allocate_raw(size_type cap) -> T* {
        check_max_size(cap);
        const size_type bytes = alloc_bytes(cap);
        void* p = nullptr;
        if constexpr (kOverAligned) {
            p = ::operator new(bytes, std::align_val_t{Alignment});
        } else {
            p = std::malloc(bytes);
            if (p == nullptr) [[unlikely]] {
                CONTAINA_THROW_BAD_ALLOC();
            }
        }
        if constexpr (PadRight > 0) {
            std::memset(static_cast<std::byte*>(p) + cap * sizeof(T), 0, PadRight);
        }
        return static_cast<T*>(p);
    }

    static void deallocate_raw(T* ptr) noexcept {
        if (ptr == nullptr) return;
        if constexpr (kOverAligned) {
            ::operator delete(ptr, std::align_val_t{Alignment});
        } else {
            std::free(ptr);
        }
    }

    [[nodiscard]] auto next_capacity(size_type min_required) const -> size_type {
        check_max_size(min_required);
        size_type cap =
          load_cap() == 0 ? static_cast<size_type>(kMinInitialCap) : static_cast<size_type>(load_cap()) * 2U;
        if (cap < min_required) {
            cap = min_required;
        }
        if (cap > kMaxElements) {
            cap = kMaxElements;
        }
        return cap;
    }

    [[gnu::noinline, gnu::cold]] void grow_to(size_type new_cap) {
        check_max_size(new_cap);
        if (new_cap <= load_cap()) return;

        if constexpr (!kOverAligned) {
            if (_data != nullptr) {
                const size_type bytes = alloc_bytes(new_cap);
                void* p = std::realloc(_data, bytes);
                if (p == nullptr) [[unlikely]] {
                    CONTAINA_THROW_BAD_ALLOC();
                }
                _data = static_cast<T*>(p);
                store_cap(static_cast<std::uint32_t>(new_cap));
                if constexpr (PadRight > 0) {
                    std::memset(reinterpret_cast<std::byte*>(_data) + new_cap * sizeof(T), 0, PadRight);
                }
                return;
            }
        }

        T* new_data = allocate_raw(new_cap);
        if (load_size() > 0) {
            std::memcpy(new_data, _data, static_cast<size_type>(load_size()) * sizeof(T));
        }
        deallocate_raw(_data);
        _data = new_data;
        store_cap(static_cast<std::uint32_t>(new_cap));
    }

    using slow_param_t = std::conditional_t<sizeof(T) <= 16, T, const T&>;

    [[gnu::noinline, gnu::cold]] void grow_and_push_back(slow_param_t value) {
        const size_type sz = load_size();
        const size_type new_size = sz + 1U;
        check_max_size(new_size);
        const T saved = value;
        grow_to(next_capacity(new_size));
        _data[sz] = saved;
        store_size(static_cast<std::uint32_t>(new_size));
    }

   public:
    constexpr pod_vectra() noexcept = default;

    // Value-initialized (zeroed) constructor for STL parity
    explicit pod_vectra(size_type count) : pod_vectra() {
        if (count > 0) {
            _data = allocate_raw(count);
            store_cap(static_cast<std::uint32_t>(count));
            construct_range(_data, _data + count);
            store_size(static_cast<std::uint32_t>(count));
        }
    }

    // Fill constructor
    pod_vectra(size_type count, const T& value) : pod_vectra() {
        if (count > 0) {
            _data = allocate_raw(count);
            store_cap(static_cast<std::uint32_t>(count));
            construct_range_with_cref(_data, _data + count, value);
            store_size(static_cast<std::uint32_t>(count));
        }
    }

    // Uninitialized factory (zero memset overhead)
    [[nodiscard]] static auto uninitialized(size_type count) -> pod_vectra {
        pod_vectra out;
        if (count > 0) {
            out._data = allocate_raw(count);
            out.store_cap(static_cast<std::uint32_t>(count));
            out.store_size(static_cast<std::uint32_t>(count));
        }
        return out;
    }

    template <std::forward_iterator InputIt>
    pod_vectra(InputIt first, InputIt last) : pod_vectra() {
        auto dist = std::distance(first, last);
        CONTAINA_CHECK(dist >= 0);
        const size_type count = static_cast<size_type>(dist);
        if (count > 0) {
            _data = allocate_raw(count);
            store_cap(static_cast<std::uint32_t>(count));
            copy_from_iterator(_data, first, last);
            store_size(static_cast<std::uint32_t>(count));
        }
    }

    pod_vectra(std::initializer_list<T> init) : pod_vectra(init.begin(), init.end()) {}

    pod_vectra(const pod_vectra& other) : pod_vectra() {
        if (other.load_size() > 0) {
            _data = allocate_raw(other.load_size());
            store_cap(other.load_size());
            std::memcpy(_data, other._data, static_cast<size_type>(other.load_size()) * sizeof(T));
            store_size(other.load_size());
        }
    }

    pod_vectra(pod_vectra&& other) noexcept
        : _data(std::exchange(other._data, nullptr)),
          _size_raw(std::exchange(other._size_raw, Size32{0})),
          _cap_raw(std::exchange(other._cap_raw, Size32{0})) {}

    auto operator=(const pod_vectra& other) -> pod_vectra& {
        if (this == &other) [[unlikely]] {
            return *this;
        }
        if (other.load_size() > load_cap()) {
            T* new_data = allocate_raw(other.load_size());
            deallocate_raw(_data);
            _data = new_data;
            store_cap(other.load_size());
        }
        store_size(other.load_size());
        if (load_size() > 0) {
            std::memcpy(_data, other._data, static_cast<size_type>(load_size()) * sizeof(T));
        }
        return *this;
    }

    auto operator=(pod_vectra&& other) noexcept -> pod_vectra& {
        if (this == &other) [[unlikely]] {
            return *this;
        }
        deallocate_raw(_data);
        _data = std::exchange(other._data, nullptr);
        _size_raw = std::exchange(other._size_raw, Size32{0});
        _cap_raw = std::exchange(other._cap_raw, Size32{0});
        return *this;
    }

    ~pod_vectra() noexcept { deallocate_raw(_data); }

    // Capacity
    [[nodiscard, gnu::always_inline]] constexpr auto size() const noexcept -> size_type { return load_size(); }
    [[nodiscard, gnu::always_inline]] constexpr auto capacity() const noexcept -> size_type { return load_cap(); }
    [[nodiscard, gnu::always_inline]] constexpr auto empty() const noexcept -> bool { return load_size() == 0; }
    [[nodiscard, gnu::always_inline]] static constexpr auto max_size() noexcept -> size_type { return kMaxElements; }

    void reserve(size_type new_cap) {
        if (new_cap > load_cap()) {
            grow_to(new_cap);
        }
    }

    // Reserve capacity without preserving old contents (drops existing elements without copy)
    void reserve_for_overwrite(size_type new_cap) {
        store_size(0);
        if (new_cap > load_cap()) {
            check_max_size(new_cap);
            T* new_data = allocate_raw(new_cap);
            deallocate_raw(_data);
            _data = new_data;
            store_cap(static_cast<std::uint32_t>(new_cap));
        }
    }

    void shrink_to_fit() {
        if (load_size() == load_cap()) return;
        if (load_size() == 0) {
            deallocate_raw(_data);
            _data = nullptr;
            store_cap(0);
            return;
        }
        T* new_data = allocate_raw(load_size());
        std::memcpy(new_data, _data, static_cast<size_type>(load_size()) * sizeof(T));
        deallocate_raw(_data);
        _data = new_data;
        store_cap(load_size());
    }

    // Element access
    [[nodiscard, gnu::always_inline]] constexpr auto data() noexcept -> pointer { return _data; }
    [[nodiscard, gnu::always_inline]] constexpr auto data() const noexcept -> const_pointer { return _data; }

    [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type index) noexcept -> reference {
        CONTAINA_CHECK(index < load_size());
        return _data[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type index) const noexcept -> const_reference {
        CONTAINA_CHECK(index < load_size());
        return _data[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto at(size_type index) -> reference {
        if (index >= load_size()) [[unlikely]] {
            CONTAINA_THROW_OUT_OF_RANGE("pod_vectra::at: index out of range");
        }
        return _data[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto at(size_type index) const -> const_reference {
        if (index >= load_size()) [[unlikely]] {
            CONTAINA_THROW_OUT_OF_RANGE("pod_vectra::at: index out of range");
        }
        return _data[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto front() noexcept -> reference {
        CONTAINA_CHECK(load_size() > 0);
        return _data[0];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto front() const noexcept -> const_reference {
        CONTAINA_CHECK(load_size() > 0);
        return _data[0];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto back() noexcept -> reference {
        CONTAINA_CHECK(load_size() > 0);
        return _data[load_size() - 1U];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto back() const noexcept -> const_reference {
        CONTAINA_CHECK(load_size() > 0);
        return _data[load_size() - 1U];
    }

    // Raw pointer iterators
    [[nodiscard, gnu::always_inline]] constexpr auto begin() noexcept -> iterator { return _data; }
    [[nodiscard, gnu::always_inline]] constexpr auto begin() const noexcept -> const_iterator { return _data; }
    [[nodiscard, gnu::always_inline]] constexpr auto cbegin() const noexcept -> const_iterator { return _data; }
    [[nodiscard, gnu::always_inline]] constexpr auto end() noexcept -> iterator { return _data + load_size(); }
    [[nodiscard, gnu::always_inline]] constexpr auto end() const noexcept -> const_iterator {
        return _data + load_size();
    }
    [[nodiscard, gnu::always_inline]] constexpr auto cend() const noexcept -> const_iterator {
        return _data + load_size();
    }
    [[nodiscard, gnu::always_inline]] auto rbegin() noexcept -> reverse_iterator { return reverse_iterator(end()); }
    [[nodiscard, gnu::always_inline]] auto rbegin() const noexcept -> const_reverse_iterator {
        return const_reverse_iterator(end());
    }
    [[nodiscard, gnu::always_inline]] auto rend() noexcept -> reverse_iterator { return reverse_iterator(begin()); }
    [[nodiscard, gnu::always_inline]] auto rend() const noexcept -> const_reverse_iterator {
        return const_reverse_iterator(begin());
    }

    // SIMD-accelerated linear search and count
    [[nodiscard]] auto find(const T& value) noexcept(noexcept(*_data == value)) -> iterator {
        const std::uint32_t sz = load_size();
        if constexpr (simd::is_simd_comparable_v<T>) {
            return _data + simd::simd_find(_data, sz, value);
        } else {
            for (std::uint32_t i = 0; i < sz; ++i) {
                if (_data[i] == value) return _data + i;
            }
            return _data + sz;
        }
    }

    [[nodiscard]] auto find(const T& value) const noexcept(noexcept(*_data == value)) -> const_iterator {
        const std::uint32_t sz = load_size();
        if constexpr (simd::is_simd_comparable_v<T>) {
            return _data + simd::simd_find(_data, sz, value);
        } else {
            for (std::uint32_t i = 0; i < sz; ++i) {
                if (_data[i] == value) return _data + i;
            }
            return _data + sz;
        }
    }

    [[nodiscard]] auto contains(const T& value) const noexcept(noexcept(*_data == value)) -> bool {
        const std::uint32_t sz = load_size();
        if constexpr (simd::is_simd_comparable_v<T>) {
            return simd::simd_find(_data, sz, value) < sz;
        } else {
            for (std::uint32_t i = 0; i < sz; ++i) {
                if (_data[i] == value) return true;
            }
            return false;
        }
    }

    [[nodiscard]] auto count(const T& value) const noexcept(noexcept(*_data == value)) -> size_type {
        const std::uint32_t sz = load_size();
        if constexpr (simd::is_simd_comparable_v<T>) {
            return simd::simd_count(_data, sz, value);
        } else {
            size_type total = 0;
            for (std::uint32_t i = 0; i < sz; ++i) {
                total += static_cast<size_type>(_data[i] == value);
            }
            return total;
        }
    }

    // RAII register-local batch writer: reserves capacity ONCE, writes via local T* in register, commits _size ONCE.
    class AppendWriter
    {
       public:
        AppendWriter(pod_vectra* owner, T* base) noexcept : _owner(owner), _base(base), _cur(base) {}
        AppendWriter(const AppendWriter&) = delete;
        auto operator=(const AppendWriter&) -> AppendWriter& = delete;
        AppendWriter(AppendWriter&& other) noexcept
            : _owner(std::exchange(other._owner, nullptr)), _base(other._base), _cur(other._cur) {}
        ~AppendWriter() noexcept { commit(); }

        [[gnu::always_inline]] void write_unchecked(const T& value) noexcept {
            *_cur = value;
            ++_cur;
        }

        // Branchless predicated store for selective filter/gather loops.
        // Caller must invoke write_if at most `max_additional` times.
        [[gnu::always_inline]] void write_if(bool cond, const T& value) noexcept {
            *_cur = value;
            _cur += static_cast<std::size_t>(cond);
        }

        // AVX2 8-wide compress-store (requires begin_append_simd or PadRight >= 32)
        [[gnu::always_inline]] void write_masked8(const T* src, std::uint8_t mask) noexcept
        requires(sizeof(T) == 4)
        {
            _cur += simd::compress_store8(_cur, src, mask);
        }

        // AVX2 8-wide row-ID selection-vector compress-store (3 instructions for 8 rows!)
        [[gnu::always_inline]] void write_masked8_iota(std::uint32_t base_idx, std::uint8_t mask) noexcept
        requires(std::is_same_v<T, std::uint32_t>)
        {
            _cur += simd::compress_store8_iota(_cur, base_idx, mask);
        }

#if defined(__AVX2__)
        // Zero-Port-5 AVX2 8-wide row-ID compress-store using a pre-broadcasted vector base counter
        [[gnu::always_inline]] void write_masked8_iota_vec(__m256i vbase, std::uint8_t mask) noexcept
        requires(std::is_same_v<T, std::uint32_t>)
        {
            _cur += simd::compress_store8_iota_vec(_cur, vbase, mask);
        }
#endif

        // AVX2 4-wide compress-store for 8-byte elements (requires begin_append_simd or PadRight >= 32)
        [[gnu::always_inline]] void write_masked4(const T* src, std::uint8_t mask) noexcept
        requires(sizeof(T) == 8)
        {
            _cur += simd::compress_store4(_cur, src, mask);
        }

        template <typename... Args>
        [[gnu::always_inline]] auto emplace_unchecked(Args&&... args) noexcept(
          std::is_nothrow_constructible_v<T, Args...>) -> reference {
            T* slot = _cur;
            new (slot) T(std::forward<Args>(args)...);
            ++_cur;
            return *slot;
        }

        [[nodiscard, gnu::always_inline]] auto written() const noexcept -> size_type {
            return static_cast<size_type>(_cur - _base);
        }

        [[gnu::always_inline]] void commit() noexcept {
            if (_owner != nullptr) {
                const auto count = static_cast<std::uint32_t>(_cur - _base);
                _owner->store_size(_owner->load_size() + count);
                _owner = nullptr;
            }
        }

       private:
        pod_vectra* _owner;
        T* _base;
        T* _cur;
    };

    [[nodiscard, gnu::always_inline]] auto begin_append(size_type max_additional) -> AppendWriter {
        const size_type old_size = load_size();
        const size_type needed = safe::checked_add_or_trap(old_size, max_additional);
        check_max_size(needed);
        if (needed > load_cap()) [[unlikely]] {
            grow_to(next_capacity(needed));
        }
        return AppendWriter(this, _data + old_size);
    }

    // Reserve max_additional plus 32B trailing slack for 256-bit SIMD compress-stores (zero extra slack if PadRight >=
    // 32)
    [[nodiscard, gnu::always_inline]] auto begin_append_simd(size_type max_additional) -> AppendWriter {
        constexpr size_type kSimdSlack = PadRight >= 32U ? 0U : (32U + sizeof(T) - 1U) / sizeof(T);
        const size_type old_size = load_size();
        const size_type needed =
          safe::checked_add_or_trap(safe::checked_add_or_trap(old_size, max_additional), kSimdSlack);
        check_max_size(needed);
        if (needed > load_cap()) [[unlikely]] {
            grow_to(next_capacity(needed));
        }
        return AppendWriter(this, _data + old_size);
    }

    // Hot-path unchecked push_back (caller guarantees capacity() > size())
    [[gnu::always_inline]] auto unchecked_push_back(const T& value) noexcept -> reference {
        const std::uint32_t sz = load_size();
        CONTAINA_CHECK(sz < load_cap());
        VECTRA_ASSUME(sz < load_cap());
        T* slot = _data + sz;
        *slot = value;
        store_size(sz + 1U);
        return *slot;
    }

    template <typename... Args>
    [[gnu::always_inline]] auto unchecked_emplace_back(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) -> reference {
        const std::uint32_t sz = load_size();
        CONTAINA_CHECK(sz < load_cap());
        VECTRA_ASSUME(sz < load_cap());
        T* slot = _data + sz;
        new (slot) T(std::forward<Args>(args)...);
        store_size(sz + 1U);
        return *slot;
    }

    [[gnu::always_inline]] void push_back(const T& value) {
        const std::uint32_t sz = load_size();
        if (sz != load_cap()) [[likely]] {
            _data[sz] = value;
            store_size(sz + 1U);
        } else {
            grow_and_push_back(value);
        }
    }

    template <typename... Args>
    [[gnu::always_inline]] auto emplace_back(Args&&... args) -> reference {
        const std::uint32_t sz = load_size();
        if (sz != load_cap()) [[likely]] {
            T* slot = _data + sz;
            new (slot) T(std::forward<Args>(args)...);
            store_size(sz + 1U);
            return *slot;
        }
        grow_and_push_back(T(std::forward<Args>(args)...));
        return _data[load_size() - 1U];
    }

    // Batch append via memcpy/memmove (safe when src aliases elements of *this)
    void append(const T* src, size_type count) {
        if (count == 0) return;
        const size_type old_size = load_size();
        const size_type new_size = safe::checked_add_or_trap(old_size, count);
        check_max_size(new_size);
        const std::less<const T*> less{};
        const bool aliased = (old_size > 0) && !less(src, _data) && less(src, _data + old_size);
        const difference_type offset = aliased ? (src - _data) : 0;
        if (new_size > load_cap()) {
            grow_to(next_capacity(new_size));
            if (aliased) {
                src = _data + offset;
            }
        }
        if (aliased) {
            std::memmove(_data + old_size, src, count * sizeof(T));
        } else {
            std::memcpy(_data + old_size, src, count * sizeof(T));
        }
        store_size(static_cast<std::uint32_t>(new_size));
    }

    // Expand a packed bitmask (LSB-first) directly into matching uint32_t row IDs using zero-Port-5 AVX2.
    void append_indices_from_bitmask(const std::uint8_t* bitmask, size_type n_bits, std::uint32_t base_idx = 0)
    requires(std::is_same_v<T, std::uint32_t>)
    {
        if (n_bits == 0) return;
        const size_type old_size = load_size();
        const auto* const old_bytes = reinterpret_cast<const std::uint8_t*>(_data);
        const std::less<const std::uint8_t*> less_b{};
        const bool mask_aliased =
          (old_size > 0) && !less_b(bitmask, old_bytes) && less_b(bitmask, old_bytes + old_size * sizeof(T));
        const std::ptrdiff_t mask_offset = mask_aliased ? (bitmask - old_bytes) : 0;
        auto w = begin_append_simd(n_bits);
        if (mask_aliased) {
            bitmask = reinterpret_cast<const std::uint8_t*>(_data) + mask_offset;
        }
        const size_type full_bytes = n_bits >> 3U;
#if defined(__AVX2__)
        __m256i vbase = _mm256_set1_epi32(static_cast<int>(base_idx));
        const __m256i vstep = _mm256_set1_epi32(8);
        for (size_type b = 0; b < full_bytes; ++b) {
            w.write_masked8_iota_vec(vbase, bitmask[b]);
            vbase = _mm256_add_epi32(vbase, vstep);
        }
#else
        for (size_type b = 0; b < full_bytes; ++b) {
            w.write_masked8_iota(base_idx + static_cast<std::uint32_t>(b << 3U), bitmask[b]);
        }
#endif
        const size_type i = full_bytes << 3U;
        if (i < n_bits) {
            const std::uint8_t tail_mask = static_cast<std::uint8_t>(bitmask[full_bytes] & ((1U << (n_bits - i)) - 1U));
            w.write_masked8_iota(base_idx + static_cast<std::uint32_t>(i), tail_mask);
        }
        w.commit();
    }

    // Filter `src[0..count)` by a packed LSB-first bitmask using AVX2 compress-stores (4B/8B) or branchless write_if.
    void append_masked(const T* src, const std::uint8_t* bitmask, size_type count) {
        if (count == 0) return;
        const size_type old_size = load_size();
        const std::less<const T*> less_t{};
        const bool src_aliased = (old_size > 0) && !less_t(src, _data) && less_t(src, _data + old_size);
        const difference_type src_offset = src_aliased ? (src - _data) : 0;
        const auto* const old_bytes = reinterpret_cast<const std::uint8_t*>(_data);
        const std::less<const std::uint8_t*> less_b{};
        const bool mask_aliased =
          (old_size > 0) && !less_b(bitmask, old_bytes) && less_b(bitmask, old_bytes + old_size * sizeof(T));
        const std::ptrdiff_t mask_offset = mask_aliased ? (bitmask - old_bytes) : 0;
        auto w = begin_append_simd(count);
        if (src_aliased) {
            src = _data + src_offset;
        }
        if (mask_aliased) {
            bitmask = reinterpret_cast<const std::uint8_t*>(_data) + mask_offset;
        }
        const size_type full_bytes = count >> 3U;
        size_type i = 0;
        if constexpr (sizeof(T) == 4) {
            for (size_type b = 0; b < full_bytes; ++b) {
                w.write_masked8(src + (b << 3U), bitmask[b]);
            }
            i = full_bytes << 3U;
        } else if constexpr (sizeof(T) == 8) {
            for (size_type b = 0; b < full_bytes; ++b) {
                const std::uint8_t byte = bitmask[b];
                const T* p = src + (b << 3U);
                w.write_masked4(p, byte);
                w.write_masked4(p + 4, static_cast<std::uint8_t>(byte >> 4U));
            }
            i = full_bytes << 3U;
        }
        for (; i < count; ++i) {
            const bool keep = ((bitmask[i >> 3U] >> (i & 7U)) & 1U) != 0U;
            w.write_if(keep, src[i]);
        }
        w.commit();
    }

    // Reserve and return writable pointer to `count` uninitialized slots at the end
    [[nodiscard]] auto append_uninitialized(size_type count) -> pointer {
        const size_type old_size = load_size();
        const size_type new_size = safe::checked_add_or_trap(old_size, count);
        check_max_size(new_size);
        if (new_size > load_cap()) {
            grow_to(next_capacity(new_size));
        }
        store_size(static_cast<std::uint32_t>(new_size));
        return _data + old_size;
    }

    // Resize preserving existing elements, skipping zero-init for newly exposed elements
    void resize_uninitialized(size_type count) {
        if (count > load_cap()) {
            grow_to(count);
        }
        store_size(static_cast<std::uint32_t>(count));
    }

    // Resize without preserving old elements or zero-initializing (scratch buffer reuse)
    void resize_for_overwrite(size_type count) {
        if (count > load_cap()) {
            reserve_for_overwrite(count);
        }
        store_size(static_cast<std::uint32_t>(count));
    }

    // Zero-fill trailing PadRight bytes directly after _data + load_size() (for SIMD tail loads)
    void zero_pad_after_size() noexcept
    requires(PadRight > 0)
    {
        if (_data != nullptr) {
            std::memset(reinterpret_cast<std::byte*>(_data + load_size()), 0, PadRight);
        }
    }

    void resize(size_type count) {
        const size_type old_size = load_size();
        if (count > old_size) {
            if (count > load_cap()) {
                grow_to(count);
            }
            construct_range(_data + old_size, _data + count);
        }
        store_size(static_cast<std::uint32_t>(count));
    }

    void resize(size_type count, const T& value) {
        const size_type old_size = load_size();
        if (count > old_size) {
            const T saved = value;
            if (count > load_cap()) {
                grow_to(count);
            }
            construct_range_with_cref(_data + old_size, _data + count, saved);
        }
        store_size(static_cast<std::uint32_t>(count));
    }

    void assign(size_type count, const T& value) {
        const T saved = value;
        reserve_for_overwrite(count);
        if (count > 0) {
            construct_range_with_cref(_data, _data + count, saved);
            store_size(static_cast<std::uint32_t>(count));
        }
    }

    void pop_back() noexcept {
        CONTAINA_CHECK(load_size() > 0);
        store_size(load_size() - 1U);
    }

    constexpr void clear() noexcept { store_size(0); }

    void swap(pod_vectra& other) noexcept {
        std::swap(_data, other._data);
        std::swap(_size_raw, other._size_raw);
        std::swap(_cap_raw, other._cap_raw);
    }
};

template <typename T, std::size_t PadRight, std::size_t Alignment>
auto operator==(const pod_vectra<T, PadRight, Alignment>& lhs, const pod_vectra<T, PadRight, Alignment>& rhs) -> bool {
    if (lhs.size() != rhs.size()) return false;
    if (lhs.empty()) return true;
    if constexpr ((std::is_integral_v<T> || std::is_pointer_v<T>) && std::has_unique_object_representations_v<T>) {
        return std::memcmp(lhs.data(), rhs.data(), lhs.size() * sizeof(T)) == 0;
    } else {
        return std::equal(lhs.begin(), lhs.end(), rhs.begin());
    }
}

template <typename T, std::size_t PadRight, std::size_t Alignment>
auto operator<=>(const pod_vectra<T, PadRight, Alignment>& lhs, const pod_vectra<T, PadRight, Alignment>& rhs) {
    return std::lexicographical_compare_three_way(lhs.begin(), lhs.end(), rhs.begin(), rhs.end());
}

}  // namespace stdb::container

namespace std {

template <typename T, std::size_t PadRight, std::size_t Alignment>
constexpr void swap(stdb::container::pod_vectra<T, PadRight, Alignment>& lhs,
                    stdb::container::pod_vectra<T, PadRight, Alignment>& rhs) noexcept {
    lhs.swap(rhs);
}

}  // namespace std
