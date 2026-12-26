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
#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <type_traits>

#include "container_base.hpp"
#include "safecpp_containa.hpp"

namespace stdb::container {

/*
 * static_vectra is a fixed-capacity, pure-stack vector with embedded storage.
 * It NEVER performs dynamic memory allocation.
 *
 * Key properties:
 *   - Compact size field: uint8_t (N <= 255), uint16_t (N <= 65535), uint32_t (N <= 2^32-1), else size_t
 *   - Storage at offset 0 so data() has zero address arithmetic
 *   - Preserves trivial copyability and trivial destructibility when T is trivial
 *   - Hot-path APIs: unchecked_push_back / unchecked_emplace_back / try_push_back /
 *     try_emplace_back / resize_uninitialized / append_unchecked
 *   - Full -fno-exceptions and CONTAINA_USE_SAFECPP compatibility
 */
namespace detail {

template <typename T, std::size_t N>
struct static_vectra_storage
{
    alignas(T) std::byte _bytes[N * sizeof(T)];

    [[nodiscard, gnu::always_inline]] auto ptr() noexcept -> T* { return reinterpret_cast<T*>(_bytes); }
    [[nodiscard, gnu::always_inline]] auto ptr() const noexcept -> const T* {
        return reinterpret_cast<const T*>(_bytes);
    }
};

template <typename T, std::size_t N>
requires std::is_trivial_v<T>
struct static_vectra_storage<T, N>
{
    T _elems[N];

    constexpr static_vectra_storage() noexcept {
        if (std::is_constant_evaluated()) {
            for (std::size_t i = 0; i < N; ++i) _elems[i] = T{};
        }
    }
    constexpr static_vectra_storage(const static_vectra_storage&) noexcept = default;
    constexpr static_vectra_storage(static_vectra_storage&&) noexcept = default;
    constexpr auto operator=(const static_vectra_storage&) noexcept -> static_vectra_storage& = default;
    constexpr auto operator=(static_vectra_storage&&) noexcept -> static_vectra_storage& = default;
    constexpr ~static_vectra_storage() = default;
    [[nodiscard, gnu::always_inline]] constexpr auto ptr() noexcept -> T* { return _elems; }
    [[nodiscard, gnu::always_inline]] constexpr auto ptr() const noexcept -> const T* { return _elems; }
};

}  // namespace detail

template <typename T, std::size_t N>
class static_vectra
{
    static_assert(N > 0, "static_vectra capacity must be greater than 0");

   public:
    using size_type = std::size_t;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = T*;
    using const_pointer = const T*;
    using reference = T&;
    using const_reference = const T&;
    using rvalue_reference = T&&;

    static constexpr size_type static_capacity = N;

   private:
    enum class SizeU8 : std::uint8_t
    {
    };
    enum class SizeU16 : std::uint16_t
    {
    };
    enum class SizeU32 : std::uint32_t
    {
    };
    enum class SizeU64 : std::size_t
    {
    };

    // Distinct scoped enum prevents C++ TBAA aliasing with T* element stores (especially uint8_t/uint32_t).
    using size_storage_type = std::conditional_t<
      (N <= 255ULL), SizeU8,
      std::conditional_t<(N <= 65535ULL), SizeU16, std::conditional_t<(N <= 0xFFFFFFFFULL), SizeU32, SizeU64>>>;
    using internal_size_type = std::underlying_type_t<size_storage_type>;

    detail::static_vectra_storage<T, N> _storage;
    size_storage_type _size_raw{0};

    [[nodiscard, gnu::always_inline]] constexpr auto load_size() const noexcept -> internal_size_type {
        return static_cast<internal_size_type>(_size_raw);
    }

    [[gnu::always_inline]] constexpr void store_size(size_type sz) noexcept {
        _size_raw = static_cast<size_storage_type>(static_cast<internal_size_type>(sz));
    }

    [[nodiscard, gnu::always_inline]] constexpr auto data_ptr() noexcept -> T* { return _storage.ptr(); }

    [[nodiscard, gnu::always_inline]] constexpr auto data_ptr() const noexcept -> const T* { return _storage.ptr(); }

    [[gnu::always_inline]] constexpr void throw_if_full() const {
        if (load_size() >= N) [[unlikely]] {
            CONTAINA_THROW_LENGTH_ERROR("static_vectra capacity exceeded");
        }
    }

    [[gnu::always_inline]] constexpr void throw_if_insufficient(size_type required) const {
        if (required > N) [[unlikely]] {
            CONTAINA_THROW_LENGTH_ERROR("static_vectra capacity exceeded");
        }
    }

   public:
    // Default constructor
    constexpr static_vectra() noexcept = default;

    // Constructor with size (value-initialized elements)
    constexpr explicit static_vectra(size_type count) : _size_raw{0} {
        throw_if_insufficient(count);
        if (count > 0) {
            construct_range(data_ptr(), data_ptr() + count);
            store_size(static_cast<internal_size_type>(count));
        }
    }

    // Constructor with size and value
    constexpr static_vectra(size_type count, const T& value) : _size_raw{0} {
        throw_if_insufficient(count);
        if (count > 0) {
            construct_range_with_cref(data_ptr(), data_ptr() + count, value);
            store_size(static_cast<internal_size_type>(count));
        }
    }

    // Constructor from iterators
    template <std::forward_iterator InputIt>
    constexpr static_vectra(InputIt first, InputIt last) : _size_raw{0} {
        auto dist = std::distance(first, last);
        CONTAINA_CHECK(dist >= 0);
        size_type count = static_cast<size_type>(dist);
        throw_if_insufficient(count);
        if (count > 0) {
            copy_from_iterator(data_ptr(), first, last);
            store_size(static_cast<internal_size_type>(count));
        }
    }

    // Constructor from initializer list
    constexpr static_vectra(std::initializer_list<T> init) : static_vectra(init.begin(), init.end()) {}

    // Copy constructor — preserves trivial copyability for trivial T
    constexpr static_vectra(const static_vectra&)
    requires(std::is_copy_constructible_v<T> && std::is_trivially_copy_constructible_v<T>)
    = default;

    static_vectra(const static_vectra& other)
    requires(std::is_copy_constructible_v<T> && !std::is_trivially_copy_constructible_v<T>)
        : _size_raw{0} {
        if (other.load_size() > 0) {
            copy_range(data_ptr(), other.data_ptr(), other.data_ptr() + other.load_size());
            store_size(other.load_size());
        }
    }

    // Move constructor — preserves trivial moveability for trivial T
    constexpr static_vectra(static_vectra&&) noexcept
    requires(std::is_move_constructible_v<T> && std::is_trivially_move_constructible_v<T>)
    = default;

    static_vectra(static_vectra&& other) noexcept
    requires(std::is_move_constructible_v<T> && !std::is_trivially_move_constructible_v<T>)
        : _size_raw{0} {
        if (other.load_size() > 0) {
            (void)move_range_without_overlap(data_ptr(), other.data_ptr(), other.data_ptr() + other.load_size());
            destroy_range(other.data_ptr(), other.data_ptr() + other.load_size());
            store_size(other.load_size());
            other.store_size(0);
        }
    }

    // Copy assignment — preserves trivial copy assignment for trivial T
    constexpr auto operator=(const static_vectra&) -> static_vectra&
    requires(std::is_copy_assignable_v<T> && std::is_trivially_copy_assignable_v<T> &&
             std::is_trivially_copy_constructible_v<T> && std::is_trivially_destructible_v<T>)
    = default;

    auto operator=(const static_vectra& other) -> static_vectra&
    requires(std::is_copy_constructible_v<T> &&
             !(std::is_copy_assignable_v<T> && std::is_trivially_copy_assignable_v<T> &&
               std::is_trivially_copy_constructible_v<T> && std::is_trivially_destructible_v<T>))
    {
        if (this == &other) [[unlikely]] {
            return *this;
        }
        destroy_range(data_ptr(), data_ptr() + load_size());
        store_size(0);
        if (other.load_size() > 0) {
            copy_range(data_ptr(), other.data_ptr(), other.data_ptr() + other.load_size());
            store_size(other.load_size());
        }
        return *this;
    }

    // Move assignment — preserves trivial move assignment for trivial T
    constexpr auto operator=(static_vectra&&) noexcept -> static_vectra&
    requires(std::is_move_assignable_v<T> && std::is_trivially_move_assignable_v<T> &&
             std::is_trivially_move_constructible_v<T> && std::is_trivially_destructible_v<T>)
    = default;

    auto operator=(static_vectra&& other) noexcept -> static_vectra&
    requires(std::is_move_constructible_v<T> &&
             !(std::is_move_assignable_v<T> && std::is_trivially_move_assignable_v<T> &&
               std::is_trivially_move_constructible_v<T> && std::is_trivially_destructible_v<T>))
    {
        if (this == &other) [[unlikely]] {
            return *this;
        }
        destroy_range(data_ptr(), data_ptr() + load_size());
        store_size(0);
        if (other.load_size() > 0) {
            (void)move_range_without_overlap(data_ptr(), other.data_ptr(), other.data_ptr() + other.load_size());
            destroy_range(other.data_ptr(), other.data_ptr() + other.load_size());
            store_size(other.load_size());
            other.store_size(0);
        }
        return *this;
    }

    // Destructor — preserves trivial destructibility for trivial T
    constexpr ~static_vectra()
    requires(std::is_trivially_destructible_v<T>)
    = default;

    constexpr ~static_vectra()
    requires(!std::is_trivially_destructible_v<T>)
    {
        destroy_range(data_ptr(), data_ptr() + load_size());
    }

    // Capacity
    [[nodiscard, gnu::always_inline]] constexpr auto size() const noexcept -> size_type {
        return static_cast<size_type>(load_size());
    }

    [[nodiscard, gnu::always_inline]] static constexpr auto capacity() noexcept -> size_type { return N; }

    [[nodiscard, gnu::always_inline]] static constexpr auto max_size() noexcept -> size_type { return N; }

    [[nodiscard, gnu::always_inline]] constexpr auto empty() const noexcept -> bool { return load_size() == 0; }

    [[nodiscard, gnu::always_inline]] constexpr auto full() const noexcept -> bool { return load_size() == N; }

    [[nodiscard, gnu::always_inline]] constexpr auto available() const noexcept -> size_type {
        return N - static_cast<size_type>(load_size());
    }

    constexpr void reserve(size_type new_cap) {
        if (new_cap > N) [[unlikely]] {
            CONTAINA_THROW_LENGTH_ERROR("static_vectra::reserve: capacity exceeded");
        }
    }

    constexpr void shrink_to_fit() noexcept {}

    // Element access
    [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type index) noexcept -> reference {
        CONTAINA_CHECK(index < load_size());
        return data_ptr()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type index) const noexcept -> const_reference {
        CONTAINA_CHECK(index < load_size());
        return data_ptr()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto at(size_type index) -> reference {
        if (index >= load_size()) [[unlikely]] {
            CONTAINA_THROW_OUT_OF_RANGE("static_vectra::at: index out of range");
        }
        return data_ptr()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto at(size_type index) const -> const_reference {
        if (index >= load_size()) [[unlikely]] {
            CONTAINA_THROW_OUT_OF_RANGE("static_vectra::at: index out of range");
        }
        return data_ptr()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto data() noexcept -> pointer { return data_ptr(); }

    [[nodiscard, gnu::always_inline]] constexpr auto data() const noexcept -> const_pointer { return data_ptr(); }

    [[nodiscard, gnu::always_inline]] constexpr auto front() noexcept -> reference {
        CONTAINA_CHECK(load_size() > 0);
        return data_ptr()[0];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto front() const noexcept -> const_reference {
        CONTAINA_CHECK(load_size() > 0);
        return data_ptr()[0];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto back() noexcept -> reference {
        CONTAINA_CHECK(load_size() > 0);
        return data_ptr()[load_size() - 1];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto back() const noexcept -> const_reference {
        CONTAINA_CHECK(load_size() > 0);
        return data_ptr()[load_size() - 1];
    }

    // Iterator support
    template <bool Const>
    struct IteratorT
    {
        using iterator_category = std::contiguous_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = std::conditional_t<Const, const T, T>;
        using pointer = std::conditional_t<Const, const T*, T*>;
        using reference = std::conditional_t<Const, const T&, T&>;

       private:
        pointer _ptr;

       public:
        constexpr IteratorT() noexcept : _ptr(nullptr) {}
        constexpr ~IteratorT() = default;
        constexpr explicit IteratorT(pointer ptr) noexcept : _ptr(ptr) {}
        constexpr IteratorT(IteratorT&& rhs) noexcept : _ptr(std::exchange(rhs._ptr, nullptr)) {}
        constexpr IteratorT(const IteratorT&) noexcept = default;

        template <bool OtherConst>
        requires(!OtherConst && Const)
        constexpr IteratorT(IteratorT<OtherConst> rhs) noexcept : _ptr(rhs.operator->()) {}

        constexpr auto operator=(IteratorT&& rhs) noexcept -> IteratorT& {
            _ptr = std::exchange(rhs._ptr, nullptr);
            return *this;
        }
        constexpr auto operator=(const IteratorT&) noexcept -> IteratorT& = default;

        [[gnu::always_inline]] constexpr auto operator++() noexcept -> IteratorT& {
            ++_ptr;
            return *this;
        }
        [[gnu::always_inline, nodiscard]] constexpr auto operator++(int) noexcept -> IteratorT {
            auto tmp = *this;
            ++_ptr;
            return tmp;
        }
        [[gnu::always_inline]] constexpr auto operator--() noexcept -> IteratorT& {
            --_ptr;
            return *this;
        }
        [[gnu::always_inline, nodiscard]] constexpr auto operator--(int) noexcept -> IteratorT {
            auto tmp = *this;
            --_ptr;
            return tmp;
        }
        [[gnu::always_inline]] constexpr auto operator+=(difference_type n) noexcept -> IteratorT& {
            _ptr += n;
            return *this;
        }
        [[gnu::always_inline]] constexpr auto operator-=(difference_type n) noexcept -> IteratorT& {
            _ptr -= n;
            return *this;
        }

        [[nodiscard, gnu::always_inline]] constexpr auto operator*() const noexcept -> reference { return *_ptr; }
        [[nodiscard, gnu::always_inline]] constexpr auto operator->() const noexcept -> pointer { return _ptr; }
        [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type pos) const noexcept -> reference {
            return *(_ptr + pos);
        }

        friend constexpr auto operator<=>(const IteratorT& lhs, const IteratorT& rhs) noexcept
          -> std::strong_ordering = default;
        friend constexpr auto operator-(const IteratorT& lhs, const IteratorT& rhs) noexcept -> difference_type {
            return lhs._ptr - rhs._ptr;
        }
        friend constexpr auto operator+(const IteratorT& lhs, difference_type offset) noexcept -> IteratorT {
            return IteratorT{lhs._ptr + offset};
        }
        friend constexpr auto operator-(const IteratorT& lhs, difference_type offset) noexcept -> IteratorT {
            return IteratorT{lhs._ptr - offset};
        }
        friend constexpr auto operator+(difference_type offset, const IteratorT& rhs) noexcept -> IteratorT {
            return IteratorT{rhs._ptr + offset};
        }
    };

    using iterator = IteratorT<false>;
    using const_iterator = IteratorT<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    [[nodiscard]] constexpr auto begin() noexcept -> iterator { return iterator(data_ptr()); }
    [[nodiscard]] constexpr auto begin() const noexcept -> const_iterator { return const_iterator(data_ptr()); }
    [[nodiscard]] constexpr auto cbegin() const noexcept -> const_iterator { return const_iterator(data_ptr()); }
    [[nodiscard]] constexpr auto end() noexcept -> iterator { return iterator(data_ptr() + load_size()); }
    [[nodiscard]] constexpr auto end() const noexcept -> const_iterator {
        return const_iterator(data_ptr() + load_size());
    }
    [[nodiscard]] constexpr auto cend() const noexcept -> const_iterator {
        return const_iterator(data_ptr() + load_size());
    }
    [[nodiscard]] constexpr auto rbegin() noexcept -> reverse_iterator { return std::make_reverse_iterator(end()); }
    [[nodiscard]] constexpr auto rbegin() const noexcept -> const_reverse_iterator {
        return std::make_reverse_iterator(end());
    }
    [[nodiscard]] constexpr auto crbegin() const noexcept -> const_reverse_iterator {
        return std::make_reverse_iterator(cend());
    }
    [[nodiscard]] constexpr auto rend() noexcept -> reverse_iterator { return std::make_reverse_iterator(begin()); }
    [[nodiscard]] constexpr auto rend() const noexcept -> const_reverse_iterator {
        return std::make_reverse_iterator(begin());
    }
    [[nodiscard]] constexpr auto crend() const noexcept -> const_reverse_iterator {
        return std::make_reverse_iterator(cbegin());
    }

    // SIMD-accelerated search operations
    [[nodiscard]] constexpr auto find(const_reference value) noexcept(noexcept(*data_ptr() == value)) -> iterator {
        if constexpr (simd::is_simd_comparable_v<T>) {
            std::size_t idx = simd::simd_find(data_ptr(), load_size(), value);
            return iterator(data_ptr() + idx);
        } else {
            for (T* p = data_ptr(); p != data_ptr() + load_size(); ++p) {
                if (*p == value) return iterator(p);
            }
            return end();
        }
    }

    [[nodiscard]] constexpr auto find(const_reference value) const noexcept(noexcept(*data_ptr() == value))
      -> const_iterator {
        if constexpr (simd::is_simd_comparable_v<T>) {
            std::size_t idx = simd::simd_find(data_ptr(), load_size(), value);
            return const_iterator(data_ptr() + idx);
        } else {
            for (const T* p = data_ptr(); p != data_ptr() + load_size(); ++p) {
                if (*p == value) return const_iterator(p);
            }
            return cend();
        }
    }

    [[nodiscard]] constexpr auto contains(const_reference value) const noexcept(noexcept(*data_ptr() == value))
      -> bool {
        if constexpr (simd::is_simd_comparable_v<T>) {
            return simd::simd_find(data_ptr(), load_size(), value) < load_size();
        } else {
            for (const T* p = data_ptr(); p != data_ptr() + load_size(); ++p) {
                if (*p == value) return true;
            }
            return false;
        }
    }

    [[nodiscard]] constexpr auto count(const_reference value) const noexcept(noexcept(*data_ptr() == value))
      -> size_type {
        if constexpr (simd::is_simd_comparable_v<T>) {
            return simd::simd_count(data_ptr(), load_size(), value);
        } else {
            size_type result = 0;
            for (const T* p = data_ptr(); p != data_ptr() + load_size(); ++p) {
                if (*p == value) ++result;
            }
            return result;
        }
    }

    // Hot-path unchecked modifiers (no exception path, compiler assumes capacity)
    [[gnu::always_inline]] constexpr auto unchecked_push_back(const value_type& value) noexcept(
      std::is_nothrow_copy_constructible_v<T>) -> reference {
        const auto sz = load_size();
        CONTAINA_CHECK(sz < N);
        VECTRA_ASSUME(sz < N);
        T* slot = data_ptr() + sz;
        copy_cref(slot, value);
        store_size(static_cast<size_type>(sz) + 1U);
        return *slot;
    }

    [[gnu::always_inline]] constexpr auto unchecked_push_back(value_type&& value) noexcept(
      std::is_nothrow_move_constructible_v<T>) -> reference {
        const auto sz = load_size();
        CONTAINA_CHECK(sz < N);
        VECTRA_ASSUME(sz < N);
        T* slot = data_ptr() + sz;
        copy_value(slot, std::move(value));
        store_size(static_cast<size_type>(sz) + 1U);
        return *slot;
    }

    template <typename... Args>
    [[gnu::always_inline]] constexpr auto unchecked_emplace_back(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) -> reference {
        const auto sz = load_size();
        CONTAINA_CHECK(sz < N);
        VECTRA_ASSUME(sz < N);
        T* slot = data_ptr() + sz;
        std::construct_at(slot, std::forward<Args>(args)...);
        store_size(static_cast<size_type>(sz) + 1U);
        return *slot;
    }

    // RAII register-local batch writer: checks capacity ONCE, writes via raw T* in a register, commits _size ONCE.
    class AppendWriter
    {
       public:
        constexpr AppendWriter(static_vectra* owner, T* base) noexcept : _owner(owner), _base(base), _cur(base) {}
        AppendWriter(const AppendWriter&) CONTAINA_DELETE("AppendWriter is move-only");
        auto operator=(const AppendWriter&) -> AppendWriter& CONTAINA_DELETE("AppendWriter is move-only");
        constexpr AppendWriter(AppendWriter&& other) noexcept
            : _owner(std::exchange(other._owner, nullptr)), _base(other._base), _cur(other._cur) {}
        constexpr ~AppendWriter() noexcept { commit(); }

        [[gnu::always_inline]] constexpr void write_unchecked(const T& value) noexcept(
          std::is_nothrow_copy_constructible_v<T>) {
            copy_cref(_cur, value);
            ++_cur;
        }

        // Branchless predicated store for selective filter/gather loops (requires trivially copyable T).
        // Caller must invoke write_if at most `max_additional` times.
        [[gnu::always_inline]] constexpr void write_if(bool cond, const T& value) noexcept
        requires(std::is_trivially_copyable_v<T>)
        {
            *_cur = value;
            _cur += static_cast<std::size_t>(cond);
        }

        [[gnu::always_inline]] void write_masked8(const T* src, std::uint8_t mask) noexcept
        requires(sizeof(T) == 4 && std::is_trivially_copyable_v<T>)
        {
            T* const end = _owner->data_ptr() + N;
            if constexpr (N >= 8U) {
                if (static_cast<size_type>(end - _cur) >= 8U) [[likely]] {
                    _cur += simd::compress_store8(_cur, src, mask);
                    return;
                }
            }
            for (std::uint32_t lane = 0; lane < 8U; ++lane) {
                if ((mask & (1U << lane)) != 0U) {
                    CONTAINA_CHECK(_cur < end);
                    *_cur++ = src[lane];
                }
            }
        }

        [[gnu::always_inline]] void write_masked8_iota(std::uint32_t base_idx, std::uint8_t mask) noexcept
        requires(std::is_same_v<T, std::uint32_t>)
        {
            T* const end = _owner->data_ptr() + N;
            if constexpr (N >= 8U) {
                if (static_cast<size_type>(end - _cur) >= 8U) [[likely]] {
                    _cur += simd::compress_store8_iota(_cur, base_idx, mask);
                    return;
                }
            }
            for (std::uint32_t lane = 0; lane < 8U; ++lane) {
                if ((mask & (1U << lane)) != 0U) {
                    CONTAINA_CHECK(_cur < end);
                    *_cur++ = base_idx + lane;
                }
            }
        }

        [[gnu::always_inline]] void write_masked4(const T* src, std::uint8_t mask) noexcept
        requires(sizeof(T) == 8 && std::is_trivially_copyable_v<T>)
        {
            T* const end = _owner->data_ptr() + N;
            if constexpr (N >= 4U) {
                if (static_cast<size_type>(end - _cur) >= 4U) [[likely]] {
                    _cur += simd::compress_store4(_cur, src, mask);
                    return;
                }
            }
            const std::uint8_t m = mask & 0x0FU;
            for (std::uint32_t lane = 0; lane < 4U; ++lane) {
                if ((m & (1U << lane)) != 0U) {
                    CONTAINA_CHECK(_cur < end);
                    *_cur++ = src[lane];
                }
            }
        }

        [[gnu::always_inline]] constexpr void write_unchecked(T&& value) noexcept(
          std::is_nothrow_move_constructible_v<T>) {
            copy_value(_cur, std::move(value));
            ++_cur;
        }

        template <typename... Args>
        [[gnu::always_inline]] constexpr auto emplace_unchecked(Args&&... args) noexcept(
          std::is_nothrow_constructible_v<T, Args...>) -> reference {
            T* slot = _cur;
            std::construct_at(slot, std::forward<Args>(args)...);
            ++_cur;
            return *slot;
        }

        [[nodiscard, gnu::always_inline]] constexpr auto written() const noexcept -> size_type {
            return static_cast<size_type>(_cur - _base);
        }

        [[gnu::always_inline]] constexpr void commit() noexcept {
            if (_owner != nullptr) {
                const auto count = static_cast<size_type>(_cur - _base);
                _owner->store_size(static_cast<size_type>(_owner->load_size()) + count);
                _owner = nullptr;
            }
        }

       private:
        static_vectra* _owner;
        T* _base;
        T* _cur;
    };

    [[nodiscard, gnu::always_inline]] constexpr auto begin_append(size_type max_additional) -> AppendWriter {
        const size_type sz = load_size();
        throw_if_insufficient(safe::checked_add_or_trap(sz, max_additional));
        return AppendWriter(this, data_ptr() + sz);
    }

    // Non-throwing try_* modifiers (std::inplace_vector-compatible)
    [[nodiscard, gnu::always_inline]] constexpr auto try_push_back(const value_type& value) noexcept(
      std::is_nothrow_copy_constructible_v<T>) -> pointer {
        if (load_size() >= N) [[unlikely]] {
            return nullptr;
        }
        return std::addressof(unchecked_push_back(value));
    }

    [[nodiscard, gnu::always_inline]] constexpr auto try_push_back(value_type&& value) noexcept(
      std::is_nothrow_move_constructible_v<T>) -> pointer {
        if (load_size() >= N) [[unlikely]] {
            return nullptr;
        }
        return std::addressof(unchecked_push_back(std::move(value)));
    }

    template <typename... Args>
    [[nodiscard, gnu::always_inline]] constexpr auto try_emplace_back(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) -> pointer {
        if (load_size() >= N) [[unlikely]] {
            return nullptr;
        }
        return std::addressof(unchecked_emplace_back(std::forward<Args>(args)...));
    }

    // Batch unchecked append for trivially copyable types
    [[gnu::always_inline]] constexpr void append_unchecked(const T* src, size_type count) noexcept
    requires(std::is_trivially_copyable_v<T>)
    {
        CONTAINA_CHECK(count <= N - load_size());
        VECTRA_ASSUME(count <= N - load_size());
        if (count > 0) {
            if (!std::is_constant_evaluated()) {
                std::memcpy(data_ptr() + load_size(), src, count * sizeof(T));
            } else {
                T* dst = data_ptr() + load_size();
                for (size_type i = 0; i < count; ++i) dst[i] = src[i];
            }
            store_size(static_cast<internal_size_type>(load_size() + count));
        }
    }

    // Modifiers
    template <Safety safety = Safety::Safe>
    constexpr void push_back(const value_type& value) {
        if constexpr (safety == Safety::Safe) {
            throw_if_full();
        }
        (void)unchecked_push_back(value);
    }

    template <Safety safety = Safety::Safe>
    constexpr void push_back(value_type&& value) {
        if constexpr (safety == Safety::Safe) {
            throw_if_full();
        }
        (void)unchecked_push_back(std::move(value));
    }

    template <Safety safety = Safety::Safe, typename... Args>
    constexpr auto emplace_back(Args&&... args) -> reference {
        if constexpr (safety == Safety::Safe) {
            throw_if_full();
        }
        return unchecked_emplace_back(std::forward<Args>(args)...);
    }

    constexpr void pop_back() noexcept {
        CONTAINA_CHECK(load_size() > 0);
        store_size(load_size() - 1U);
        destroy_ptr(data_ptr() + load_size());
    }

    constexpr void clear() noexcept {
        destroy_range(data_ptr(), data_ptr() + load_size());
        store_size(0);
    }

    // Skip zero-initialization when caller immediately overwrites the buffer
    constexpr void resize_uninitialized(size_type count)
    requires(std::is_trivially_default_constructible_v<T> && std::is_trivially_destructible_v<T>)
    {
        throw_if_insufficient(count);
        store_size(static_cast<internal_size_type>(count));
    }

    [[nodiscard, gnu::always_inline]] constexpr auto try_resize_uninitialized(size_type count) noexcept -> bool
    requires(std::is_trivially_default_constructible_v<T> && std::is_trivially_destructible_v<T>)
    {
        if (count > N) [[unlikely]] {
            return false;
        }
        store_size(static_cast<internal_size_type>(count));
        return true;
    }

    constexpr void resize(size_type count) {
        if (count > load_size()) {
            throw_if_insufficient(count);
            construct_range(data_ptr() + load_size(), data_ptr() + count);
        } else if (count < load_size()) {
            destroy_range(data_ptr() + count, data_ptr() + load_size());
        }
        store_size(static_cast<internal_size_type>(count));
    }

    constexpr void resize(size_type count, const value_type& value) {
        if (count > load_size()) {
            throw_if_insufficient(count);
            construct_range_with_cref(data_ptr() + load_size(), data_ptr() + count, value);
        } else if (count < load_size()) {
            destroy_range(data_ptr() + count, data_ptr() + load_size());
        }
        store_size(static_cast<internal_size_type>(count));
    }

    constexpr void assign(size_type count, const value_type& value) {
        throw_if_insufficient(count);
        if (count > 0) {
            if (std::is_constant_evaluated()) {
                value_type snapshot(value);
                destroy_range(data_ptr(), data_ptr() + load_size());
                store_size(0);
                construct_range_with_cref(data_ptr(), data_ptr() + count, snapshot);
                store_size(static_cast<internal_size_type>(count));
                return;
            }
            const auto* source = std::addressof(value);
            const std::less<const value_type*> less;
            if (!less(source, data_ptr()) && less(source, data_ptr() + load_size())) {
                value_type snapshot(value);
                assign(count, snapshot);
                return;
            }
        }
        destroy_range(data_ptr(), data_ptr() + load_size());
        store_size(0);
        if (count > 0) {
            construct_range_with_cref(data_ptr(), data_ptr() + count, value);
            store_size(static_cast<internal_size_type>(count));
        }
    }

    template <std::forward_iterator InputIt>
    constexpr void assign(InputIt first, InputIt last) {
        auto dist = std::distance(first, last);
        CONTAINA_CHECK(dist >= 0);
        size_type count = static_cast<size_type>(dist);
        throw_if_insufficient(count);
        destroy_range(data_ptr(), data_ptr() + load_size());
        store_size(0);
        if (count > 0) {
            copy_from_iterator(data_ptr(), first, last);
            store_size(static_cast<internal_size_type>(count));
        }
    }

    constexpr void assign(std::initializer_list<T> ilist) { assign(ilist.begin(), ilist.end()); }

    // Erase operations
    constexpr auto erase(const_iterator pos) -> iterator {
        CONTAINA_CHECK(pos >= cbegin() && pos < cend());
        T* pos_ptr = const_cast<T*>(pos.operator->());
        destroy_ptr(pos_ptr);
        move_range_forward(pos_ptr, pos_ptr + 1, data_ptr() + load_size());
        store_size(load_size() - 1U);
        return iterator(pos_ptr);
    }

    constexpr auto erase(const_iterator first, const_iterator last) -> iterator {
        CONTAINA_CHECK(first >= cbegin() && last <= cend() && last >= first);
        T* first_ptr = const_cast<T*>(first.operator->());
        T* last_ptr = const_cast<T*>(last.operator->());
        if (first_ptr != last_ptr) {
            destroy_range(first_ptr, last_ptr);
            move_range_forward(first_ptr, last_ptr, data_ptr() + load_size());
            store_size(static_cast<internal_size_type>(load_size() - static_cast<size_type>(last_ptr - first_ptr)));
        }
        return iterator(first_ptr);
    }

    // Insert operations
    template <Safety safety = Safety::Safe>
    constexpr auto insert(const_iterator pos, const value_type& value) -> iterator {
        if (!std::is_constant_evaluated()) {
            const auto* source = std::addressof(value);
            const std::less<const value_type*> less;
            if (!less(source, data_ptr()) && less(source, data_ptr() + load_size())) {
                value_type snapshot(value);
                return insert<safety>(pos, snapshot);
            }
        }
        if constexpr (safety == Safety::Safe) {
            throw_if_full();
        } else {
            CONTAINA_CHECK(load_size() < N);
        }

        if (std::is_constant_evaluated()) {
            value_type snapshot(value);
            T* pos_ptr = const_cast<T*>(pos.operator->());
            T* end_ptr = data_ptr() + load_size();
            if (pos_ptr == end_ptr) {
                copy_cref(end_ptr, snapshot);
            } else if (pos_ptr < end_ptr - 1) {
                move_backward(pos_ptr + 1, pos_ptr, end_ptr);
                copy_cref(pos_ptr, snapshot);
            } else {
                move_range_forward(pos_ptr + 1, pos_ptr, end_ptr);
                copy_cref(pos_ptr, snapshot);
            }
            store_size(load_size() + 1U);
            return iterator(pos_ptr);
        }

        T* pos_ptr = const_cast<T*>(pos.operator->());
        T* end_ptr = data_ptr() + load_size();

        if (pos_ptr == end_ptr) {
            copy_cref(end_ptr, value);
            store_size(load_size() + 1U);
            return iterator(pos_ptr);
        }

        if (pos_ptr < end_ptr - 1) {
            move_backward(pos_ptr + 1, pos_ptr, end_ptr);
        } else {
            move_range_forward(pos_ptr + 1, pos_ptr, end_ptr);
        }
        copy_cref(pos_ptr, value);
        store_size(load_size() + 1U);
        return iterator(pos_ptr);
    }

    template <Safety safety = Safety::Safe>
    constexpr auto insert(const_iterator pos, value_type&& value) -> iterator {
        if (!std::is_constant_evaluated()) {
            const auto* source = std::addressof(value);
            const std::less<const value_type*> less;
            if (!less(source, data_ptr()) && less(source, data_ptr() + load_size())) {
                value_type snapshot(std::move(value));
                return insert<safety>(pos, std::move(snapshot));
            }
        }
        if constexpr (safety == Safety::Safe) {
            throw_if_full();
        } else {
            CONTAINA_CHECK(load_size() < N);
        }

        T* pos_ptr = const_cast<T*>(pos.operator->());
        T* end_ptr = data_ptr() + load_size();

        if (pos_ptr == end_ptr) {
            copy_value(end_ptr, std::move(value));
            store_size(load_size() + 1U);
            return iterator(pos_ptr);
        }

        value_type moved_val(std::move(value));
        if (pos_ptr < end_ptr - 1) {
            move_backward(pos_ptr + 1, pos_ptr, end_ptr);
        } else {
            move_range_forward(pos_ptr + 1, pos_ptr, end_ptr);
        }
        copy_value(pos_ptr, std::move(moved_val));
        store_size(load_size() + 1U);
        return iterator(pos_ptr);
    }

    template <Safety safety = Safety::Safe>
    constexpr auto insert(const_iterator pos, size_type count, const value_type& value) -> iterator {
        CONTAINA_CHECK(pos >= cbegin() && pos <= cend());
        size_type new_size = 0;
        const bool overflow = !safe::checked_add_size(load_size(), count, &new_size);
        if constexpr (safety == Safety::Safe) {
            if (overflow || new_size > N) [[unlikely]] {
                CONTAINA_THROW_LENGTH_ERROR("static_vectra capacity exceeded");
            }
        } else {
            CONTAINA_CHECK(!overflow && new_size <= N);
        }

        T* pos_ptr = const_cast<T*>(pos.operator->());
        if (count == 0) {
            return iterator(pos_ptr);
        }
        T* end_ptr = data_ptr() + load_size();

        if (std::is_constant_evaluated()) {
            value_type snapshot(value);
            if (pos_ptr + count >= end_ptr) {
                move_range_forward(pos_ptr + count, pos_ptr, end_ptr);
            } else {
                move_backward(pos_ptr + count, pos_ptr, end_ptr);
            }
            construct_range_with_cref(pos_ptr, pos_ptr + count, snapshot);
            store_size(static_cast<internal_size_type>(new_size));
            return iterator(pos_ptr);
        }

        const auto* source = std::addressof(value);
        const std::less<const value_type*> less;
        if (!less(source, data_ptr()) && less(source, data_ptr() + load_size())) {
            value_type snapshot(value);
            return insert<safety>(pos, count, snapshot);
        }

        if (pos_ptr + count >= end_ptr) {
            move_range_forward(pos_ptr + count, pos_ptr, end_ptr);
        } else {
            move_backward(pos_ptr + count, pos_ptr, end_ptr);
        }
        construct_range_with_cref(pos_ptr, pos_ptr + count, value);
        store_size(static_cast<internal_size_type>(new_size));
        return iterator(pos_ptr);
    }

    constexpr void swap(static_vectra& other) noexcept {
        if constexpr (std::is_trivially_copyable_v<T>) {
            static_vectra tmp = *this;
            *this = other;
            other = tmp;
            return;
        }
        size_type min_size = std::min(size(), other.size());

        for (size_type i = 0; i < min_size; ++i) {
            std::swap(data_ptr()[i], other.data_ptr()[i]);
        }

        if (load_size() > other.load_size()) {
            (void)move_range_without_overlap(other.data_ptr() + min_size, data_ptr() + min_size,
                                             data_ptr() + load_size());
            destroy_range(data_ptr() + min_size, data_ptr() + load_size());
        } else if (other.load_size() > load_size()) {
            (void)move_range_without_overlap(data_ptr() + min_size, other.data_ptr() + min_size,
                                             other.data_ptr() + other.load_size());
            destroy_range(other.data_ptr() + min_size, other.data_ptr() + other.load_size());
        }

        std::swap(_size_raw, other._size_raw);
    }

   private:
    constexpr void move_backward(T* dst, T* src, T* src_end) {
        CONTAINA_CHECK(dst != nullptr && src != nullptr && src < src_end);

        size_type count = static_cast<size_type>(src_end - src);
        T* dst_end = dst + count - 1;
        T* src_ptr = src_end - 1;

        if (!std::is_constant_evaluated()) {
            if constexpr (IsRelocatable<T>) {
                std::memmove(dst, src, count * sizeof(T));
                return;
            }
        }
        if constexpr (std::is_trivially_copyable_v<T>) {
            while (src_ptr >= src) {
                *dst_end = *src_ptr;
                --dst_end;
                --src_ptr;
            }
        } else if constexpr (std::is_move_constructible_v<T>) {
            static_assert(std::is_nothrow_move_constructible_v<T>);
            while (src_ptr >= src) {
                std::construct_at(dst_end--, std::move(*src_ptr));
                if constexpr (NeedsCleanUp<T>) {
                    src_ptr->~T();
                }
                --src_ptr;
            }
        } else {
            static_assert(std::is_copy_constructible_v<T>);
            while (src_ptr >= src) {
                std::construct_at(dst_end, *src_ptr);
                src_ptr->~T();
                --dst_end;
                --src_ptr;
            }
        }
    }
};

// Comparison operators
template <typename T, std::size_t N>
constexpr auto operator==(const static_vectra<T, N>& lhs, const static_vectra<T, N>& rhs) -> bool {
    if (lhs.size() != rhs.size()) return false;
    if (lhs.size() == 0) return true;
    if (!std::is_constant_evaluated()) {
        if constexpr ((std::is_integral_v<T> || std::is_pointer_v<T>) && std::has_unique_object_representations_v<T>) {
            return std::memcmp(lhs.data(), rhs.data(), safe::checked_byte_size<T>(lhs.size())) == 0;
        }
    }
    return std::equal(lhs.begin(), lhs.end(), rhs.begin());
}

template <typename T, std::size_t N>
constexpr auto operator<=>(const static_vectra<T, N>& lhs, const static_vectra<T, N>& rhs) -> std::strong_ordering {
    for (std::size_t i = 0; i < std::min(lhs.size(), rhs.size()); ++i) {
        if (lhs[i] < rhs[i]) return std::strong_ordering::less;
        if (lhs[i] > rhs[i]) return std::strong_ordering::greater;
    }
    if (lhs.size() < rhs.size()) return std::strong_ordering::less;
    if (lhs.size() > rhs.size()) return std::strong_ordering::greater;
    return std::strong_ordering::equal;
}

// Cross-size comparison (different N values)
template <typename T, std::size_t N1, std::size_t N2>
requires(N1 != N2)
constexpr auto operator==(const static_vectra<T, N1>& lhs, const static_vectra<T, N2>& rhs) -> bool {
    if (lhs.size() != rhs.size()) return false;
    if (lhs.size() == 0) return true;
    if (!std::is_constant_evaluated()) {
        if constexpr ((std::is_integral_v<T> || std::is_pointer_v<T>) && std::has_unique_object_representations_v<T>) {
            return std::memcmp(lhs.data(), rhs.data(), safe::checked_byte_size<T>(lhs.size())) == 0;
        }
    }
    return std::equal(lhs.begin(), lhs.end(), rhs.begin());
}

}  // namespace stdb::container

namespace std {

template <typename T, std::size_t N>
constexpr void swap(stdb::container::static_vectra<T, N>& lhs, stdb::container::static_vectra<T, N>& rhs) noexcept {
    lhs.swap(rhs);
}

template <typename T, std::size_t N, typename U>
constexpr auto erase(stdb::container::static_vectra<T, N>& vec, const U& value) -> std::size_t {
    auto it = std::remove(vec.begin(), vec.end(), value);
    auto count = vec.end() - it;
    vec.erase(it, vec.end());
    return count;
}

template <typename T, std::size_t N, typename Pred>
constexpr auto erase_if(stdb::container::static_vectra<T, N>& vec, Pred pred) -> std::size_t {
    auto it = std::remove_if(vec.begin(), vec.end(), pred);
    auto count = vec.end() - it;
    vec.erase(it, vec.end());
    return count;
}

}  // namespace std
