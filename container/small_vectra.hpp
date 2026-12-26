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
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <memory_resource>
#include <type_traits>

#include "container_base.hpp"
#include "safecpp_containa.hpp"

namespace stdb::container {

/*
 * small_vectra is a compact union-based Small Buffer Optimized (SBO) vector.
 *
 * Layout (no self-referential pointers):
 *   union Storage {
 *       struct { T* ptr; uint32_t cap; } heap;       // 16B
 *       alignas(T) std::byte inline_buf[N * sizeof(T)];
 *   };
 *   uint32_t load_sf();                         // bit 0 = is_heap, bits [1..31] = size
 *   [[no_unique_address]] Alloc _alloc;
 *
 * Key properties:
 *   - Compact footprint: small_vectra<uint32_t, 4>, small_vectra<uint64_t, 2>, and
 *     small_vectra<uint8_t, 16> are all 24 bytes — identical to std::vector, with ZERO
 *     heap allocation while size <= N.
 *   - Default construction writes a single 32-bit zero (no self-referential pointer setup).
 *   - Inline-to-inline move for trivially copyable T is a flat memcpy with no pointer fixups.
 *   - Supports PMR allocators, aliased insert/assign/resize, -fno-exceptions, and safecpp.
 *   - Hot-path database APIs: resize_uninitialized, append_uninitialized, unchecked_push_back,
 *     and fast memcpy batch append for trivially copyable types.
 */
template <typename T, std::size_t N = (sizeof(T) >= 64 ? 1 : 64 / sizeof(T)), typename Alloc = std::allocator<T>>
class small_vectra
{
    static_assert(N > 0, "small_vectra inline capacity N must be greater than 0");
    static_assert(N <= (std::numeric_limits<std::uint32_t>::max() >> 1U),
                  "small_vectra inline capacity N exceeds 31-bit size limit");

   public:
    using size_type = std::size_t;
    using value_type = T;
    using difference_type = std::ptrdiff_t;
    using pointer = T*;
    using const_pointer = const T*;
    using reference = T&;
    using const_reference = const T&;
    using rvalue_reference = T&&;
    using allocator_type = Alloc;

    static constexpr size_type inline_capacity = N;

   private:
    using AllocTraits = std::allocator_traits<Alloc>;
    // Bit 31 encodes heap mode so unsigned `(sf < N)` simultaneously verifies
    // "inline AND has capacity" in a single compare with zero shift/mask.
    static constexpr std::uint32_t kHeapFlag = std::uint32_t{1} << 31U;
    static constexpr std::uint32_t kSizeMask = kHeapFlag - 1U;
    static constexpr std::uint32_t kSizeStep = 1U;
    static constexpr size_type kMaxElements = std::min<size_type>(kSizeMask, kFastVectorMaxSize / sizeof(T));

    struct EmptyTag
    {};

    struct HeapRepr
    {
        T* ptr;
        std::uint32_t cap;
    };

    union Storage
    {
        EmptyTag empty;
        HeapRepr heap;
        alignas(T) std::byte inline_buf[N * sizeof(T)];

        constexpr Storage() noexcept : empty{} {}
        ~Storage() noexcept {}
    };

    enum class SizeFlag32 : std::uint32_t
    {
    };

    Storage _storage;
    SizeFlag32 _size_and_flag_raw{0};
    [[no_unique_address]] Alloc _alloc;

    [[nodiscard, gnu::always_inline]] constexpr auto load_sf() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(_size_and_flag_raw);
    }
    [[gnu::always_inline]] constexpr void store_sf(std::uint32_t v) noexcept {
        _size_and_flag_raw = static_cast<SizeFlag32>(v);
    }

    [[nodiscard, gnu::always_inline]] static constexpr auto pack_size_flag(std::uint32_t sz, bool is_heap) noexcept
      -> std::uint32_t {
        return sz | (is_heap ? kHeapFlag : 0U);
    }

    [[nodiscard, gnu::always_inline]] auto is_heap() const noexcept -> bool {
        return static_cast<std::int32_t>(load_sf()) < 0;
    }

    [[nodiscard, gnu::always_inline]] auto is_inline() const noexcept -> bool { return !is_heap(); }

    [[nodiscard, gnu::always_inline]] auto size_u32() const noexcept -> std::uint32_t { return load_sf() & kSizeMask; }

    [[nodiscard, gnu::always_inline]] auto cap_u32() const noexcept -> std::uint32_t {
        return is_heap() ? _storage.heap.cap : static_cast<std::uint32_t>(N);
    }

    [[nodiscard, gnu::always_inline]] auto inline_ptr() noexcept -> T* {
        return reinterpret_cast<T*>(_storage.inline_buf);
    }

    [[nodiscard, gnu::always_inline]] auto inline_ptr() const noexcept -> const T* {
        return reinterpret_cast<const T*>(_storage.inline_buf);
    }

    [[nodiscard, gnu::always_inline]] auto raw_data() noexcept -> T* {
        return is_heap() ? _storage.heap.ptr : inline_ptr();
    }

    [[nodiscard, gnu::always_inline]] auto raw_data() const noexcept -> const T* {
        return is_heap() ? _storage.heap.ptr : inline_ptr();
    }

    [[gnu::always_inline]] static void check_max_size(size_type count) {
        if (count > kMaxElements) [[unlikely]] {
            CONTAINA_THROW_LENGTH_ERROR("small_vectra: capacity exceeds max_size");
        }
    }

    void allocate_heap(size_type cap) {
        CONTAINA_CHECK(cap > N);
        check_max_size(cap);
        T* ptr = AllocTraits::allocate(_alloc, cap);
        _storage.heap.ptr = ptr;
        _storage.heap.cap = static_cast<std::uint32_t>(cap);
        store_sf(pack_size_flag(0, true));
    }

    void free_heap_raw(T* ptr, std::uint32_t cap) noexcept { AllocTraits::deallocate(_alloc, ptr, cap); }

    [[gnu::noinline, gnu::cold]] void destroy_and_free_heap() noexcept {
        if constexpr (NeedsCleanUp<T>) {
            const std::uint32_t sz = size_u32();
            if (sz > 0) {
                destroy_range(_storage.heap.ptr, _storage.heap.ptr + sz);
            }
        }
        free_heap_raw(_storage.heap.ptr, _storage.heap.cap);
    }

    void free_heap() noexcept {
        if (is_heap()) {
            free_heap_raw(_storage.heap.ptr, _storage.heap.cap);
            store_sf(0);
        }
    }

    [[nodiscard]] auto compute_next_capacity(size_type min_required = 0) const -> size_type {
        check_max_size(min_required);
        const size_type cap = capacity();
        size_type next = (cap < N) ? (N * 2U) : (cap * 2U);
        if (next < min_required) {
            next = min_required;
        }
        if (next > kMaxElements) {
            next = kMaxElements;
        }
        return next;
    }

    struct HeapAllocGuard
    {
        small_vectra* self;
        T* ptr;
        std::uint32_t cap;
        std::uint32_t new_elem_idx;
        std::uint32_t moved_count;
        bool constructed_new;

        ~HeapAllocGuard() noexcept {
            if (ptr != nullptr) {
                if constexpr (NeedsCleanUp<T>) {
                    for (std::uint32_t i = moved_count; i > 0; --i) {
                        AllocTraits::destroy(self->_alloc, ptr + (i - 1U));
                    }
                    if (constructed_new) {
                        AllocTraits::destroy(self->_alloc, ptr + new_elem_idx);
                    }
                }
                self->free_heap_raw(ptr, cap);
            }
        }
    };

    [[gnu::noinline, gnu::cold]] void grow_buffer(size_type new_cap) {
        check_max_size(new_cap);
        CONTAINA_CHECK(new_cap > capacity());

        const std::uint32_t old_size = size_u32();
        const bool was_heap = is_heap();
        T* old_data = was_heap ? _storage.heap.ptr : inline_ptr();
        const std::uint32_t old_cap = was_heap ? _storage.heap.cap : static_cast<std::uint32_t>(N);

        T* new_data = AllocTraits::allocate(_alloc, new_cap);
        HeapAllocGuard guard{this, new_data, static_cast<std::uint32_t>(new_cap), 0, 0, false};
        if (old_size > 0) {
            (void)move_range_without_overlap(new_data, old_data, old_data + old_size);
            destroy_range(old_data, old_data + old_size);
        }

        guard.ptr = nullptr;
        _storage.heap.ptr = new_data;
        _storage.heap.cap = static_cast<std::uint32_t>(new_cap);
        store_sf(pack_size_flag(old_size, true));

        if (was_heap) {
            free_heap_raw(old_data, old_cap);
        }
    }

    [[gnu::noinline, gnu::cold]] void shrink_heap(size_type new_cap) {
        CONTAINA_CHECK(is_heap());
        const std::uint32_t old_size = size_u32();
        const std::uint32_t old_cap = _storage.heap.cap;
        CONTAINA_CHECK(new_cap >= old_size && new_cap < old_cap);

        T* old_data = _storage.heap.ptr;
        T* new_data = AllocTraits::allocate(_alloc, new_cap);
        HeapAllocGuard guard{this, new_data, static_cast<std::uint32_t>(new_cap), 0, 0, false};
        if (old_size > 0) {
            (void)move_range_without_overlap(new_data, old_data, old_data + old_size);
            destroy_range(old_data, old_data + old_size);
        }

        guard.ptr = nullptr;
        _storage.heap.ptr = new_data;
        _storage.heap.cap = static_cast<std::uint32_t>(new_cap);
        free_heap_raw(old_data, old_cap);
    }

    // Reallocate and emplace an element at the end.
    // Constructs the new element BEFORE moving/destroying old elements so aliased push_back(v[0]) is safe.
    template <typename... Args>
    [[gnu::noinline, gnu::cold]] void realloc_and_emplace_back(size_type new_cap, Args&&... args) {
        const std::uint32_t old_size = size_u32();
        if (new_cap <= old_size) {
            check_max_size(static_cast<size_type>(old_size) + 1U);
            new_cap = static_cast<size_type>(old_size) + 1U;
        }
        check_max_size(new_cap);

        const bool was_heap = is_heap();
        T* old_data = was_heap ? _storage.heap.ptr : inline_ptr();
        const std::uint32_t old_cap = was_heap ? _storage.heap.cap : static_cast<std::uint32_t>(N);

        T* new_data = AllocTraits::allocate(_alloc, new_cap);
        HeapAllocGuard guard{this, new_data, static_cast<std::uint32_t>(new_cap), old_size, 0, false};

        AllocTraits::construct(_alloc, new_data + old_size, std::forward<Args>(args)...);
        guard.constructed_new = true;

        if (old_size > 0) {
            if constexpr (IsRelocatable<T>) {
                std::memcpy(new_data, old_data, static_cast<size_type>(old_size) * sizeof(T));
            } else {
                for (std::uint32_t i = 0; i < old_size; ++i) {
                    AllocTraits::construct(_alloc, new_data + i, std::move(old_data[i]));
                    guard.moved_count = i + 1U;
                }
                if constexpr (NeedsCleanUp<T>) {
                    for (std::uint32_t i = 0; i < old_size; ++i) {
                        AllocTraits::destroy(_alloc, old_data + i);
                    }
                }
            }
        }

        guard.ptr = nullptr;
        _storage.heap.ptr = new_data;
        _storage.heap.cap = static_cast<std::uint32_t>(new_cap);
        store_sf(pack_size_flag(old_size + 1U, true));

        if (was_heap) {
            free_heap_raw(old_data, old_cap);
        }
    }

    void move_from_other(small_vectra& other) noexcept {
        if (other.is_inline()) {
            const std::uint32_t other_size = other.size_u32();
            if (other_size > 0) {
                (void)move_range_without_overlap(inline_ptr(), other.inline_ptr(), other.inline_ptr() + other_size);
                destroy_range(other.inline_ptr(), other.inline_ptr() + other_size);
            }
            store_sf(pack_size_flag(other_size, false));
            other.store_sf(0);
        } else {
            _storage.heap = other._storage.heap;
            store_sf(other.load_sf());
            other.store_sf(0);
        }
    }

   public:
    // Default constructor — single 32-bit zero store
    constexpr small_vectra() noexcept : _storage(), _size_and_flag_raw{0}, _alloc() {}

    // Allocator-only constructor (required for PMR support)
    constexpr explicit small_vectra(const Alloc& alloc) noexcept : _storage(), _size_and_flag_raw{0}, _alloc(alloc) {}

    // Constructor with size (value-initialized)
    explicit small_vectra(size_type count) : small_vectra() {
        check_max_size(count);
        T* dst = inline_ptr();
        bool heap = false;
        if (count > N) {
            allocate_heap(count);
            dst = _storage.heap.ptr;
            heap = true;
        }
        if (count > 0) {
            construct_range(dst, dst + count);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), heap));
    }

    // Constructor with size and value
    small_vectra(size_type count, const T& value) : small_vectra() {
        check_max_size(count);
        T* dst = inline_ptr();
        bool heap = false;
        if (count > N) {
            allocate_heap(count);
            dst = _storage.heap.ptr;
            heap = true;
        }
        if (count > 0) {
            construct_range_with_cref(dst, dst + count, value);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), heap));
    }

    // Constructor with size, value, and allocator
    small_vectra(size_type count, const T& value, const Alloc& alloc) : small_vectra(alloc) {
        check_max_size(count);
        T* dst = inline_ptr();
        bool heap = false;
        if (count > N) {
            allocate_heap(count);
            dst = _storage.heap.ptr;
            heap = true;
        }
        if (count > 0) {
            construct_range_with_cref(dst, dst + count, value);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), heap));
    }

    // Constructor from iterators
    template <std::forward_iterator InputIt>
    small_vectra(InputIt first, InputIt last) : small_vectra() {
        auto dist = std::distance(first, last);
        CONTAINA_CHECK(dist >= 0);
        size_type count = static_cast<size_type>(dist);
        check_max_size(count);
        T* dst = inline_ptr();
        bool heap = false;
        if (count > N) {
            allocate_heap(count);
            dst = _storage.heap.ptr;
            heap = true;
        }
        if (count > 0) {
            copy_from_iterator(dst, first, last);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), heap));
    }

    // Constructor from initializer list
    small_vectra(std::initializer_list<T> init) : small_vectra(init.begin(), init.end()) {}

    // Copy constructor — fast inline-to-inline path avoids heap check/branch
    small_vectra(const small_vectra& other)
        : small_vectra(AllocTraits::select_on_container_copy_construction(other._alloc)) {
        const std::uint32_t other_sf = other.load_sf();
        if (static_cast<std::int32_t>(other_sf) >= 0) [[likely]] {
            if (other_sf > 0) {
                copy_range(inline_ptr(), other.inline_ptr(), other.inline_ptr() + other_sf);
                store_sf(other_sf);
            }
            return;
        }
        const std::uint32_t other_size = other_sf & kSizeMask;
        T* dst = inline_ptr();
        bool heap = false;
        if (other_size > N) {
            allocate_heap(other_size);
            dst = _storage.heap.ptr;
            heap = true;
        }
        if (other_size > 0) {
            const T* src = other._storage.heap.ptr;
            copy_range(dst, src, src + other_size);
        }
        store_sf(pack_size_flag(other_size, heap));
    }

    // Allocator-extended copy constructor (required for PMR support)
    small_vectra(const small_vectra& other, const Alloc& alloc) : small_vectra(alloc) {
        const std::uint32_t other_size = other.size_u32();
        T* dst = inline_ptr();
        bool heap = false;
        if (other_size > N) {
            allocate_heap(other_size);
            dst = _storage.heap.ptr;
            heap = true;
        }
        if (other_size > 0) {
            const T* src = other.raw_data();
            copy_range(dst, src, src + other_size);
        }
        store_sf(pack_size_flag(other_size, heap));
    }

    // Move constructor
    small_vectra(small_vectra&& other) noexcept : _storage(), _size_and_flag_raw{0}, _alloc(std::move(other._alloc)) {
        move_from_other(other);
    }

    // Allocator-extended move constructor (required for PMR support)
    small_vectra(small_vectra&& other, const Alloc& alloc) : small_vectra(alloc) {
        if constexpr (AllocTraits::is_always_equal::value) {
            move_from_other(other);
        } else {
            if (_alloc == other._alloc) {
                move_from_other(other);
            } else {
                const std::uint32_t other_size = other.size_u32();
                T* dst = inline_ptr();
                bool heap = false;
                if (other_size > N) {
                    allocate_heap(other_size);
                    dst = _storage.heap.ptr;
                    heap = true;
                }
                if (other_size > 0) {
                    T* src = other.raw_data();
                    (void)move_range_without_overlap(dst, src, src + other_size);
                    destroy_range(src, src + other_size);
                }
                store_sf(pack_size_flag(other_size, heap));
                // Keep other's heap buffer valid (empty) if it was on heap, or empty inline
                other.store_sf(pack_size_flag(0, other.is_heap()));
            }
        }
    }

    // Copy assignment — fast inline-to-inline path avoids heap branches
    auto operator=(const small_vectra& other) -> small_vectra& {
        if (this == &other) [[unlikely]] {
            return *this;
        }

        const std::uint32_t cur_sf = load_sf();
        const std::uint32_t other_sf = other.load_sf();
        if (static_cast<std::int32_t>(cur_sf | other_sf) >= 0) [[likely]] {
            if constexpr (AllocTraits::propagate_on_container_copy_assignment::value) {
                _alloc = other._alloc;
            }
            if constexpr (NeedsCleanUp<T>) {
                if (cur_sf > 0) {
                    destroy_range(inline_ptr(), inline_ptr() + cur_sf);
                    store_sf(0);
                }
            }
            if (other_sf > 0) {
                copy_range(inline_ptr(), other.inline_ptr(), other.inline_ptr() + other_sf);
            }
            store_sf(other_sf);
            return *this;
        }

        const std::uint32_t other_size = other_sf & kSizeMask;
        T* cur_data = raw_data();
        destroy_range(cur_data, cur_data + size_u32());
        store_sf(pack_size_flag(0, is_heap()));

        if constexpr (AllocTraits::propagate_on_container_copy_assignment::value) {
            if (_alloc != other._alloc) {
                free_heap();
                _alloc = other._alloc;
            }
        }

        if (other_size > capacity()) {
            free_heap();
            if (other_size > N) {
                allocate_heap(other_size);
            }
        }

        if (other_size > 0) {
            const T* src = other.raw_data();
            copy_range(raw_data(), src, src + other_size);
        }
        store_sf(pack_size_flag(other_size, is_heap()));

        return *this;
    }

    // Move assignment
    auto operator=(small_vectra&& other) noexcept(AllocTraits::propagate_on_container_move_assignment::value ||
                                                  AllocTraits::is_always_equal::value) -> small_vectra& {
        if (this == &other) [[unlikely]] {
            return *this;
        }

        T* cur_data = raw_data();
        destroy_range(cur_data, cur_data + size_u32());
        store_sf(pack_size_flag(0, is_heap()));

        if constexpr (AllocTraits::propagate_on_container_move_assignment::value) {
            free_heap();
            _alloc = std::move(other._alloc);
            move_from_other(other);
        } else if constexpr (AllocTraits::is_always_equal::value) {
            free_heap();
            move_from_other(other);
        } else {
            if (_alloc == other._alloc) {
                free_heap();
                move_from_other(other);
            } else {
                const std::uint32_t other_size = other.size_u32();
                if (other_size > capacity()) {
                    free_heap();
                    if (other_size > N) {
                        allocate_heap(other_size);
                    }
                }
                if (other_size > 0) {
                    T* src = other.raw_data();
                    (void)move_range_without_overlap(raw_data(), src, src + other_size);
                    destroy_range(src, src + other_size);
                }
                store_sf(pack_size_flag(other_size, is_heap()));
                other.store_sf(pack_size_flag(0, other.is_heap()));
            }
        }

        return *this;
    }

    ~small_vectra() {
        if constexpr (!NeedsCleanUp<T>) {
            if (is_heap()) [[unlikely]] {
                destroy_and_free_heap();
            }
        } else {
            if (is_heap()) [[unlikely]] {
                destroy_and_free_heap();
            } else {
                const std::uint32_t sz = load_sf();
                if (sz > 0) {
                    destroy_range(inline_ptr(), inline_ptr() + sz);
                }
            }
        }
    }

    // Capacity
    [[nodiscard, gnu::always_inline]] constexpr auto size() const noexcept -> size_type {
        return static_cast<size_type>(load_sf() & kSizeMask);
    }

    [[nodiscard, gnu::always_inline]] constexpr auto capacity() const noexcept -> size_type {
        return static_cast<size_type>(cap_u32());
    }

    [[nodiscard, gnu::always_inline]] constexpr auto empty() const noexcept -> bool {
        return (load_sf() & kSizeMask) == 0U;
    }

    [[nodiscard, gnu::always_inline]] constexpr auto max_size() const noexcept -> size_type { return kMaxElements; }

    [[nodiscard, gnu::always_inline]] auto is_small() const noexcept -> bool { return is_inline(); }

    void reserve(size_type new_cap) {
        if (new_cap > capacity()) {
            grow_buffer(new_cap);
        }
    }

    void shrink_to_fit() {
        const std::uint32_t sz = size_u32();
        if (!is_heap() || sz == _storage.heap.cap) {
            return;
        }

        if (sz <= N) {
            T* old_data = _storage.heap.ptr;
            const std::uint32_t old_cap = _storage.heap.cap;
            if (sz > 0) {
                struct HeapRestoreGuard
                {
                    small_vectra* self;
                    T* ptr;
                    std::uint32_t cap;
                    ~HeapRestoreGuard() noexcept {
                        if (ptr != nullptr) {
                            self->_storage.heap.ptr = ptr;
                            self->_storage.heap.cap = cap;
                        }
                    }
                } guard{this, old_data, old_cap};
                (void)move_range_without_overlap(inline_ptr(), old_data, old_data + sz);
                guard.ptr = nullptr;
                destroy_range(old_data, old_data + sz);
            }
            store_sf(pack_size_flag(sz, false));
            free_heap_raw(old_data, old_cap);
        } else {
            shrink_heap(sz);
        }
    }

    // Element access
    [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type index) noexcept -> reference {
        CONTAINA_CHECK(index < size());
        return raw_data()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto operator[](size_type index) const noexcept -> const_reference {
        CONTAINA_CHECK(index < size());
        return raw_data()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto at(size_type index) -> reference {
        if (index >= size()) [[unlikely]] {
            CONTAINA_THROW_OUT_OF_RANGE("small_vectra::at: index out of range");
        }
        return raw_data()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto at(size_type index) const -> const_reference {
        if (index >= size()) [[unlikely]] {
            CONTAINA_THROW_OUT_OF_RANGE("small_vectra::at: index out of range");
        }
        return raw_data()[index];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto data() noexcept -> pointer { return raw_data(); }
    [[nodiscard, gnu::always_inline]] constexpr auto data() const noexcept -> const_pointer { return raw_data(); }

    [[nodiscard, gnu::always_inline]] constexpr auto front() noexcept -> reference {
        CONTAINA_CHECK(size() > 0);
        return raw_data()[0];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto front() const noexcept -> const_reference {
        CONTAINA_CHECK(size() > 0);
        return raw_data()[0];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto back() noexcept -> reference {
        const std::uint32_t sz = size_u32();
        CONTAINA_CHECK(sz > 0);
        return raw_data()[sz - 1U];
    }

    [[nodiscard, gnu::always_inline]] constexpr auto back() const noexcept -> const_reference {
        const std::uint32_t sz = size_u32();
        CONTAINA_CHECK(sz > 0);
        return raw_data()[sz - 1U];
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
        IteratorT() : _ptr(nullptr) {}
        ~IteratorT() = default;
        explicit IteratorT(pointer ptr) : _ptr(ptr) {}
        IteratorT(IteratorT&& rhs) noexcept : _ptr(std::exchange(rhs._ptr, nullptr)) {}
        IteratorT(const IteratorT&) noexcept = default;

        template <bool OtherConst>
        requires(!OtherConst && Const)
        IteratorT(IteratorT<OtherConst> rhs) noexcept : _ptr(rhs.operator->()) {}

        auto operator=(IteratorT&& rhs) noexcept -> IteratorT& {
            _ptr = std::exchange(rhs._ptr, nullptr);
            return *this;
        }
        auto operator=(const IteratorT&) noexcept -> IteratorT& = default;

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

        friend auto operator<=>(const IteratorT& lhs, const IteratorT& rhs) noexcept -> std::strong_ordering = default;
        friend auto operator-(const IteratorT& lhs, const IteratorT& rhs) noexcept -> difference_type {
            return lhs._ptr - rhs._ptr;
        }
        friend auto operator+(const IteratorT& lhs, difference_type offset) noexcept -> IteratorT {
            return IteratorT{lhs._ptr + offset};
        }
        friend auto operator-(const IteratorT& lhs, difference_type offset) noexcept -> IteratorT {
            return IteratorT{lhs._ptr - offset};
        }
        friend auto operator+(difference_type offset, const IteratorT& rhs) noexcept -> IteratorT {
            return IteratorT{rhs._ptr + offset};
        }
    };

    using iterator = IteratorT<false>;
    using const_iterator = IteratorT<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    [[nodiscard]] auto begin() noexcept -> iterator { return iterator(raw_data()); }
    [[nodiscard]] auto begin() const noexcept -> const_iterator { return const_iterator(raw_data()); }
    [[nodiscard]] auto cbegin() const noexcept -> const_iterator { return const_iterator(raw_data()); }
    [[nodiscard]] auto end() noexcept -> iterator { return iterator(raw_data() + size_u32()); }
    [[nodiscard]] auto end() const noexcept -> const_iterator { return const_iterator(raw_data() + size_u32()); }
    [[nodiscard]] auto cend() const noexcept -> const_iterator { return const_iterator(raw_data() + size_u32()); }
    [[nodiscard]] auto rbegin() noexcept -> reverse_iterator { return std::make_reverse_iterator(end()); }
    [[nodiscard]] auto rbegin() const noexcept -> const_reverse_iterator { return std::make_reverse_iterator(end()); }
    [[nodiscard]] auto crbegin() const noexcept -> const_reverse_iterator { return std::make_reverse_iterator(cend()); }
    [[nodiscard]] auto rend() noexcept -> reverse_iterator { return std::make_reverse_iterator(begin()); }
    [[nodiscard]] auto rend() const noexcept -> const_reverse_iterator { return std::make_reverse_iterator(begin()); }
    [[nodiscard]] auto crend() const noexcept -> const_reverse_iterator { return std::make_reverse_iterator(cbegin()); }

    // SIMD-accelerated search operations
    [[nodiscard]] auto find(const_reference value) noexcept(noexcept(*raw_data() == value)) -> iterator {
        T* d = raw_data();
        const std::uint32_t sz = size_u32();
        if constexpr (simd::is_simd_comparable_v<T>) {
            std::size_t idx = simd::simd_find(d, sz, value);
            return iterator(d + idx);
        } else {
            for (T* p = d; p != d + sz; ++p) {
                if (*p == value) return iterator(p);
            }
            return iterator(d + sz);
        }
    }

    [[nodiscard]] auto find(const_reference value) const noexcept(noexcept(*raw_data() == value)) -> const_iterator {
        const T* d = raw_data();
        const std::uint32_t sz = size_u32();
        if constexpr (simd::is_simd_comparable_v<T>) {
            std::size_t idx = simd::simd_find(d, sz, value);
            return const_iterator(d + idx);
        } else {
            for (const T* p = d; p != d + sz; ++p) {
                if (*p == value) return const_iterator(p);
            }
            return const_iterator(d + sz);
        }
    }

    [[nodiscard]] auto contains(const_reference value) const noexcept(noexcept(*raw_data() == value)) -> bool {
        const T* d = raw_data();
        const std::uint32_t sz = size_u32();
        if constexpr (simd::is_simd_comparable_v<T>) {
            return simd::simd_find(d, sz, value) < sz;
        } else {
            for (const T* p = d; p != d + sz; ++p) {
                if (*p == value) return true;
            }
            return false;
        }
    }

    [[nodiscard]] auto count(const_reference value) const noexcept(noexcept(*raw_data() == value)) -> size_type {
        const T* d = raw_data();
        const std::uint32_t sz = size_u32();
        if constexpr (simd::is_simd_comparable_v<T>) {
            return simd::simd_count(d, sz, value);
        } else {
            size_type result = 0;
            for (const T* p = d; p != d + sz; ++p) {
                if (*p == value) ++result;
            }
            return result;
        }
    }

    // RAII register-local batch writer: reserves capacity ONCE, writes via local T* in register, commits size ONCE.
    class AppendWriter
    {
       public:
        AppendWriter(small_vectra* owner, T* base, T* cap_end) noexcept
            : _owner(owner), _base(base), _cur(base), _cap_end(cap_end) {}
        AppendWriter(const AppendWriter&) = delete;
        auto operator=(const AppendWriter&) -> AppendWriter& = delete;
        AppendWriter(AppendWriter&& other) noexcept
            : _owner(std::exchange(other._owner, nullptr)),
              _base(other._base),
              _cur(other._cur),
              _cap_end(other._cap_end) {}
        ~AppendWriter() noexcept { commit(); }

        [[gnu::always_inline]] void write_unchecked(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
            copy_cref(_cur, value);
            ++_cur;
        }

        // Branchless predicated store for selective filter/gather loops (requires trivially copyable T).
        [[gnu::always_inline]] void write_if(bool cond, const T& value) noexcept
        requires(std::is_trivially_copyable_v<T>)
        {
            *_cur = value;
            _cur += static_cast<std::size_t>(cond);
        }

        [[gnu::always_inline]] void write_masked8(const T* src, std::uint8_t mask) noexcept
        requires(sizeof(T) == 4 && std::is_trivially_copyable_v<T>)
        {
            if (static_cast<size_type>(_cap_end - _cur) >= 8U) [[likely]] {
                _cur += simd::compress_store8(_cur, src, mask);
                return;
            }
            for (std::uint32_t lane = 0; lane < 8U; ++lane) {
                if ((mask & (1U << lane)) != 0U) {
                    CONTAINA_CHECK(_cur < _cap_end);
                    *_cur++ = src[lane];
                }
            }
        }

        [[gnu::always_inline]] void write_masked8_iota(std::uint32_t base_idx, std::uint8_t mask) noexcept
        requires(std::is_same_v<T, std::uint32_t>)
        {
            if (static_cast<size_type>(_cap_end - _cur) >= 8U) [[likely]] {
                _cur += simd::compress_store8_iota(_cur, base_idx, mask);
                return;
            }
            for (std::uint32_t lane = 0; lane < 8U; ++lane) {
                if ((mask & (1U << lane)) != 0U) {
                    CONTAINA_CHECK(_cur < _cap_end);
                    *_cur++ = base_idx + lane;
                }
            }
        }

        [[gnu::always_inline]] void write_masked4(const T* src, std::uint8_t mask) noexcept
        requires(sizeof(T) == 8 && std::is_trivially_copyable_v<T>)
        {
            if (static_cast<size_type>(_cap_end - _cur) >= 4U) [[likely]] {
                _cur += simd::compress_store4(_cur, src, mask);
                return;
            }
            const std::uint8_t m = mask & 0x0FU;
            for (std::uint32_t lane = 0; lane < 4U; ++lane) {
                if ((m & (1U << lane)) != 0U) {
                    CONTAINA_CHECK(_cur < _cap_end);
                    *_cur++ = src[lane];
                }
            }
        }

        [[gnu::always_inline]] void write_unchecked(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
            copy_value(_cur, std::move(value));
            ++_cur;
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
                _owner->store_sf(_owner->load_sf() + count);
                _owner = nullptr;
            }
        }

       private:
        small_vectra* _owner;
        T* _base;
        T* _cur;
        T* _cap_end;
    };

    [[nodiscard, gnu::always_inline]] auto begin_append(size_type max_additional) -> AppendWriter {
        const size_type old_size = size();
        const size_type needed = safe::checked_add_or_trap(old_size, max_additional);
        check_max_size(needed);
        if (needed > capacity()) [[unlikely]] {
            grow_buffer(compute_next_capacity(needed));
        }
        T* const d = raw_data();
        return AppendWriter(this, d + old_size, d + capacity());
    }

    // Reserve max_additional plus 32B SIMD store slack for write_masked8/write_masked4
    [[nodiscard, gnu::always_inline]] auto begin_append_simd(size_type max_additional) -> AppendWriter
    requires(std::is_trivially_copyable_v<T>)
    {
        constexpr size_type kSimdSlack = (32U + sizeof(T) - 1U) / sizeof(T);
        const size_type old_size = size();
        const size_type needed =
          safe::checked_add_or_trap(safe::checked_add_or_trap(old_size, max_additional), kSimdSlack);
        check_max_size(needed);
        if (needed > capacity()) [[unlikely]] {
            grow_buffer(compute_next_capacity(needed));
        }
        T* const d = raw_data();
        return AppendWriter(this, d + old_size, d + capacity());
    }

    // Non-allocating inline push (returns false if inline buffer is full or already on heap)
    [[nodiscard, gnu::always_inline]] auto try_push_back_inline(const value_type& value) noexcept(
      std::is_nothrow_copy_constructible_v<T>) -> bool {
        const std::uint32_t sf = load_sf();
        if (sf < static_cast<std::uint32_t>(N)) [[likely]] {
            copy_cref(inline_ptr() + sf, value);
            store_sf(sf + kSizeStep);
            return true;
        }
        return false;
    }

    // Hot-path unchecked modifiers (caller guarantees capacity() > size())
    [[gnu::always_inline]] auto unchecked_push_back(const value_type& value) noexcept(
      std::is_nothrow_copy_constructible_v<T>) -> reference {
        const std::uint32_t sf = load_sf();
        const std::uint32_t sz = sf & kSizeMask;
        CONTAINA_CHECK(sz < cap_u32());
        T* slot = (static_cast<std::int32_t>(sf) < 0 ? _storage.heap.ptr : inline_ptr()) + sz;
        copy_cref(slot, value);
        store_sf(sf + kSizeStep);
        return *slot;
    }

    [[gnu::always_inline]] auto unchecked_push_back(value_type&& value) noexcept(
      std::is_nothrow_move_constructible_v<T>) -> reference {
        const std::uint32_t sf = load_sf();
        const std::uint32_t sz = sf & kSizeMask;
        CONTAINA_CHECK(sz < cap_u32());
        T* slot = (static_cast<std::int32_t>(sf) < 0 ? _storage.heap.ptr : inline_ptr()) + sz;
        copy_value(slot, std::move(value));
        store_sf(sf + kSizeStep);
        return *slot;
    }

    template <typename... Args>
    [[gnu::always_inline]] auto unchecked_emplace_back(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) -> reference {
        const std::uint32_t sf = load_sf();
        const std::uint32_t sz = sf & kSizeMask;
        CONTAINA_CHECK(sz < cap_u32());
        T* slot = (static_cast<std::int32_t>(sf) < 0 ? _storage.heap.ptr : inline_ptr()) + sz;
        new (slot) T(std::forward<Args>(args)...);
        store_sf(sf + kSizeStep);
        return *slot;
    }

   private:
    using slow_copy_param_t =
      std::conditional_t<std::is_trivially_copyable_v<T> && sizeof(T) <= 16, value_type, const value_type&>;

    [[gnu::noinline]] void push_back_heap_or_grow(std::uint32_t sf, slow_copy_param_t value) {
        const std::uint32_t sz = sf & kSizeMask;
        if (static_cast<std::int32_t>(sf) < 0 && sz != _storage.heap.cap) [[likely]] {
            copy_cref(_storage.heap.ptr + sz, value);
            store_sf(sf + kSizeStep);
            return;
        }
        realloc_and_emplace_back(compute_next_capacity(static_cast<size_type>(sz) + 1U), value);
    }

    [[gnu::noinline]] void push_back_move_heap_or_grow(std::uint32_t sf, value_type&& value) {
        const std::uint32_t sz = sf & kSizeMask;
        if (static_cast<std::int32_t>(sf) < 0 && sz != _storage.heap.cap) [[likely]] {
            copy_value(_storage.heap.ptr + sz, std::move(value));
            store_sf(sf + kSizeStep);
            return;
        }
        realloc_and_emplace_back(compute_next_capacity(static_cast<size_type>(sz) + 1U), std::move(value));
    }

    template <typename... Args>
    [[gnu::noinline]] auto emplace_back_heap_or_grow(std::uint32_t sf, Args&&... args) -> reference {
        const std::uint32_t sz = sf & kSizeMask;
        if (static_cast<std::int32_t>(sf) < 0 && sz != _storage.heap.cap) [[likely]] {
            T* slot = _storage.heap.ptr + sz;
            new (slot) T(std::forward<Args>(args)...);
            store_sf(sf + kSizeStep);
            return *slot;
        }
        realloc_and_emplace_back(compute_next_capacity(static_cast<size_type>(sz) + 1U), std::forward<Args>(args)...);
        return _storage.heap.ptr[sz];
    }

   public:
    // Modifiers — single unsigned compare `(sf < N)` checks BOTH inline mode AND capacity!
    template <Safety safety = Safety::Safe>
    [[gnu::always_inline]] void push_back(const value_type& value) {
        if constexpr (safety == Safety::Safe) {
            const std::uint32_t sf = load_sf();
            if (sf < static_cast<std::uint32_t>(N)) [[likely]] {
                copy_cref(inline_ptr() + sf, value);
                store_sf(sf + kSizeStep);
            } else {
                push_back_heap_or_grow(sf, value);
            }
        } else {
            (void)unchecked_push_back(value);
        }
    }

    template <Safety safety = Safety::Safe>
    [[gnu::always_inline]] void push_back(value_type&& value) {
        if constexpr (safety == Safety::Safe) {
            const std::uint32_t sf = load_sf();
            if (sf < static_cast<std::uint32_t>(N)) [[likely]] {
                copy_value(inline_ptr() + sf, std::move(value));
                store_sf(sf + kSizeStep);
            } else if constexpr (std::is_trivially_copyable_v<T> && sizeof(T) <= 16) {
                push_back_heap_or_grow(sf, value);
            } else {
                push_back_move_heap_or_grow(sf, std::move(value));
            }
        } else {
            (void)unchecked_push_back(std::move(value));
        }
    }

    template <Safety safety = Safety::Safe, typename... Args>
    [[gnu::always_inline]] auto emplace_back(Args&&... args) -> reference {
        if constexpr (safety == Safety::Safe) {
            const std::uint32_t sf = load_sf();
            if (sf < static_cast<std::uint32_t>(N)) [[likely]] {
                T* slot = inline_ptr() + sf;
                new (slot) T(std::forward<Args>(args)...);
                store_sf(sf + kSizeStep);
                return *slot;
            }
            return emplace_back_heap_or_grow(sf, std::forward<Args>(args)...);
        } else {
            return unchecked_emplace_back(std::forward<Args>(args)...);
        }
    }

    // Batch append for trivially copyable types (safe when src aliases elements of *this)
    void append(const T* src, size_type count)
    requires(std::is_trivially_copyable_v<T>)
    {
        if (count == 0) return;
        const size_type old_size = size();
        const size_type new_size = safe::checked_add_or_trap(old_size, count);
        check_max_size(new_size);
        const T* const old_data = raw_data();
        const std::less<const T*> less{};
        const bool aliased = (old_size > 0) && !less(src, old_data) && less(src, old_data + old_size);
        const difference_type offset = aliased ? (src - old_data) : 0;
        if (new_size > capacity()) {
            grow_buffer(compute_next_capacity(new_size));
            if (aliased) {
                src = raw_data() + offset;
            }
        }
        if (aliased) {
            std::memmove(raw_data() + old_size, src, count * sizeof(T));
        } else {
            std::memcpy(raw_data() + old_size, src, count * sizeof(T));
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(new_size), is_heap()));
    }

    void pop_back() noexcept {
        const std::uint32_t sz = size_u32();
        CONTAINA_CHECK(sz > 0);
        store_sf(load_sf() - kSizeStep);
        destroy_ptr(raw_data() + (sz - 1U));
    }

    void clear() noexcept {
        const std::uint32_t sz = size_u32();
        if constexpr (NeedsCleanUp<T>) {
            if (sz > 0) {
                T* d = raw_data();
                destroy_range(d, d + sz);
            }
        }
        store_sf(load_sf() & kHeapFlag);
    }

    // Uninitialized resize/append for trivially default-constructible & destructible types
    void resize_uninitialized(size_type count)
    requires(std::is_trivially_default_constructible_v<T> && std::is_trivially_destructible_v<T>)
    {
        check_max_size(count);
        if (count > capacity()) {
            grow_buffer(count);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
    }

    [[nodiscard]] auto append_uninitialized(size_type count) -> pointer
    requires(std::is_trivially_default_constructible_v<T> && std::is_trivially_destructible_v<T>)
    {
        const size_type old_size = size();
        const size_type new_size = safe::checked_add_or_trap(old_size, count);
        check_max_size(new_size);
        if (new_size > capacity()) {
            grow_buffer(compute_next_capacity(new_size));
        }
        T* dst = raw_data() + old_size;
        store_sf(pack_size_flag(static_cast<std::uint32_t>(new_size), is_heap()));
        return dst;
    }

    void resize(size_type count) {
        const std::uint32_t old_size = size_u32();
        if (count > old_size) {
            check_max_size(count);
            if (count > capacity()) {
                grow_buffer(count);
            }
            T* d = raw_data();
            construct_range(d + old_size, d + count);
            store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
        } else if (count < old_size) {
            T* d = raw_data();
            destroy_range(d + count, d + old_size);
            store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
        }
    }

    void resize(size_type count, const value_type& value) {
        const std::uint32_t old_size = size_u32();
        if (count > old_size) {
            check_max_size(count);
            if (count > capacity()) {
                const T* d = raw_data();
                const auto* source = std::addressof(value);
                const std::less<const value_type*> less;
                if (!less(source, d) && less(source, d + old_size)) {
                    value_type snapshot(value);
                    resize(count, snapshot);
                    return;
                }
                grow_buffer(count);
            }
            T* d = raw_data();
            construct_range_with_cref(d + old_size, d + count, value);
            store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
        } else if (count < old_size) {
            T* d = raw_data();
            destroy_range(d + count, d + old_size);
            store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
        }
    }

    void assign(size_type count, const value_type& value) {
        check_max_size(count);
        const std::uint32_t old_size = size_u32();
        T* d = raw_data();
        if (count > 0 && old_size > 0) {
            const auto* source = std::addressof(value);
            const std::less<const value_type*> less;
            if (!less(source, d) && less(source, d + old_size)) {
                value_type snapshot(value);
                assign(count, snapshot);
                return;
            }
        }
        destroy_range(d, d + old_size);
        store_sf(pack_size_flag(0, is_heap()));
        if (count > capacity()) {
            free_heap();
            if (count > N) {
                allocate_heap(count);
            }
        }
        if (count > 0) {
            T* dst = raw_data();
            construct_range_with_cref(dst, dst + count, value);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
    }

    template <std::forward_iterator InputIt>
    void assign(InputIt first, InputIt last) {
        auto dist = std::distance(first, last);
        CONTAINA_CHECK(dist >= 0);
        size_type count = static_cast<size_type>(dist);
        check_max_size(count);

        T* d = raw_data();
        destroy_range(d, d + size_u32());
        store_sf(pack_size_flag(0, is_heap()));
        if (count > capacity()) {
            free_heap();
            if (count > N) {
                allocate_heap(count);
            }
        }
        if (count > 0) {
            copy_from_iterator(raw_data(), first, last);
        }
        store_sf(pack_size_flag(static_cast<std::uint32_t>(count), is_heap()));
    }

    void assign(std::initializer_list<T> ilist) { assign(ilist.begin(), ilist.end()); }

    // Erase operations
    auto erase(const_iterator pos) -> iterator {
        CONTAINA_CHECK(pos >= cbegin() && pos < cend());
        T* d = raw_data();
        T* end_ptr = d + size_u32();
        T* pos_ptr = const_cast<T*>(pos.operator->());
        destroy_ptr(pos_ptr);
        move_range_forward(pos_ptr, pos_ptr + 1, end_ptr);
        store_sf(load_sf() - kSizeStep);
        return iterator(pos_ptr);
    }

    auto erase(const_iterator first, const_iterator last) -> iterator {
        CONTAINA_CHECK(first >= cbegin() && last <= cend() && last >= first);
        T* d = raw_data();
        T* end_ptr = d + size_u32();
        T* first_ptr = const_cast<T*>(first.operator->());
        T* last_ptr = const_cast<T*>(last.operator->());
        if (first_ptr != last_ptr) {
            const auto erased = static_cast<std::uint32_t>(last_ptr - first_ptr);
            destroy_range(first_ptr, last_ptr);
            move_range_forward(first_ptr, last_ptr, end_ptr);
            store_sf(load_sf() - erased);
        }
        return iterator(first_ptr);
    }

    // Insert operations
    template <Safety safety = Safety::Safe>
    auto insert(const_iterator pos, const value_type& value) -> iterator {
        T* d = raw_data();
        const std::uint32_t sz = size_u32();
        const auto* source = std::addressof(value);
        const std::less<const value_type*> less;
        if (sz > 0 && !less(source, d) && less(source, d + sz)) {
            value_type snapshot(value);
            return insert<safety>(pos, snapshot);
        }
        difference_type pos_index = pos.operator->() - d;
        if constexpr (safety == Safety::Safe) {
            if (sz == cap_u32()) [[unlikely]] {
                grow_buffer(compute_next_capacity(static_cast<size_type>(sz) + 1U));
                d = raw_data();
            }
        }
        CONTAINA_CHECK(sz < cap_u32());

        T* pos_ptr = d + pos_index;
        T* end_ptr = d + sz;
        if (pos_ptr == end_ptr) {
            copy_cref(end_ptr, value);
            store_sf(load_sf() + kSizeStep);
            return iterator(pos_ptr);
        }

        if (pos_ptr < end_ptr - 1) {
            move_backward(pos_ptr + 1, pos_ptr, end_ptr);
        } else {
            move_range_forward(pos_ptr + 1, pos_ptr, end_ptr);
        }
        copy_cref(pos_ptr, value);
        store_sf(load_sf() + kSizeStep);
        return iterator(pos_ptr);
    }

    template <Safety safety = Safety::Safe>
    auto insert(const_iterator pos, value_type&& value) -> iterator {
        T* d = raw_data();
        const std::uint32_t sz = size_u32();
        const auto* source = std::addressof(value);
        const std::less<const value_type*> less;
        if (sz > 0 && !less(source, d) && less(source, d + sz)) {
            value_type snapshot(std::move(value));
            return insert<safety>(pos, std::move(snapshot));
        }
        difference_type pos_index = pos.operator->() - d;
        if constexpr (safety == Safety::Safe) {
            if (sz == cap_u32()) [[unlikely]] {
                grow_buffer(compute_next_capacity(static_cast<size_type>(sz) + 1U));
                d = raw_data();
            }
        }
        CONTAINA_CHECK(sz < cap_u32());

        T* pos_ptr = d + pos_index;
        T* end_ptr = d + sz;
        if (pos_ptr == end_ptr) {
            copy_value(end_ptr, std::move(value));
            store_sf(load_sf() + kSizeStep);
            return iterator(pos_ptr);
        }

        if (pos_ptr < end_ptr - 1) {
            move_backward(pos_ptr + 1, pos_ptr, end_ptr);
        } else {
            move_range_forward(pos_ptr + 1, pos_ptr, end_ptr);
        }
        copy_value(pos_ptr, std::move(value));
        store_sf(load_sf() + kSizeStep);
        return iterator(pos_ptr);
    }

    void swap(small_vectra& other) noexcept {
        if (this == &other) [[unlikely]] {
            return;
        }
        if (is_inline() && other.is_inline()) {
            const std::uint32_t this_size = size_u32();
            const std::uint32_t other_size = other.size_u32();
            const std::uint32_t min_size = std::min(this_size, other_size);
            T* a = inline_ptr();
            T* b = other.inline_ptr();

            for (std::uint32_t i = 0; i < min_size; ++i) {
                std::swap(a[i], b[i]);
            }
            if (this_size > other_size) {
                (void)move_range_without_overlap(b + min_size, a + min_size, a + this_size);
                destroy_range(a + min_size, a + this_size);
            } else if (other_size > this_size) {
                (void)move_range_without_overlap(a + min_size, b + min_size, b + other_size);
                destroy_range(b + min_size, b + other_size);
            }
            std::swap(_size_and_flag_raw, other._size_and_flag_raw);
        } else if (is_heap() && other.is_heap()) {
            std::swap(_storage.heap, other._storage.heap);
            std::swap(_size_and_flag_raw, other._size_and_flag_raw);
        } else {
            small_vectra temp(std::move(*this));
            *this = std::move(other);
            other = std::move(temp);
            return;
        }

        if constexpr (AllocTraits::propagate_on_container_swap::value) {
            std::swap(_alloc, other._alloc);
        }
    }

    [[nodiscard]] allocator_type get_allocator() const noexcept { return _alloc; }

   private:
    void move_backward(T* dst, T* src, T* src_end) {
        CONTAINA_CHECK(dst != nullptr && src != nullptr && src < src_end);

        size_type count = static_cast<size_type>(src_end - src);
        T* dst_end = dst + count - 1;
        T* src_ptr = src_end - 1;

        if constexpr (IsRelocatable<T>) {
            std::memmove(dst, src, count * sizeof(T));
        } else if constexpr (std::is_move_constructible_v<T>) {
            static_assert(std::is_nothrow_move_constructible_v<T>);
            while (src_ptr >= src) {
                new (dst_end--) T(std::move(*src_ptr));
                if constexpr (NeedsCleanUp<T>) {
                    src_ptr->~T();
                }
                --src_ptr;
            }
        } else {
            static_assert(std::is_copy_constructible_v<T>);
            while (src_ptr >= src) {
                new (dst_end) T(*src_ptr);
                src_ptr->~T();
                --dst_end;
                --src_ptr;
            }
        }
    }
};

// Comparison operators
template <typename T, std::size_t N, typename Alloc>
auto operator==(const small_vectra<T, N, Alloc>& lhs, const small_vectra<T, N, Alloc>& rhs) -> bool {
    if (lhs.size() != rhs.size()) return false;
    if (lhs.size() == 0) return true;
    if constexpr ((std::is_integral_v<T> || std::is_pointer_v<T>) && std::has_unique_object_representations_v<T>) {
        return std::memcmp(lhs.data(), rhs.data(), safe::checked_byte_size<T>(lhs.size())) == 0;
    } else {
        return std::equal(lhs.begin(), lhs.end(), rhs.begin());
    }
}

template <typename T, std::size_t N, typename Alloc>
auto operator<=>(const small_vectra<T, N, Alloc>& lhs, const small_vectra<T, N, Alloc>& rhs) -> std::strong_ordering {
    for (std::size_t i = 0; i < std::min(lhs.size(), rhs.size()); ++i) {
        if (lhs[i] < rhs[i]) return std::strong_ordering::less;
        if (lhs[i] > rhs[i]) return std::strong_ordering::greater;
    }
    if (lhs.size() < rhs.size()) return std::strong_ordering::less;
    if (lhs.size() > rhs.size()) return std::strong_ordering::greater;
    return std::strong_ordering::equal;
}

}  // namespace stdb::container

// ============================================================================
// PMR (Polymorphic Memory Resource) type aliases
// ============================================================================
namespace stdb::pmr {

template <typename T, std::size_t N = (sizeof(T) >= 64 ? 1 : 64 / sizeof(T))>
using small_vectra = container::small_vectra<T, N, std::pmr::polymorphic_allocator<T>>;

}  // namespace stdb::pmr

namespace std {

template <typename T, std::size_t N, typename Alloc>
constexpr void swap(stdb::container::small_vectra<T, N, Alloc>& lhs,
                    stdb::container::small_vectra<T, N, Alloc>& rhs) noexcept {
    lhs.swap(rhs);
}

template <typename T, std::size_t N, typename Alloc, typename U>
constexpr auto erase(stdb::container::small_vectra<T, N, Alloc>& vec, const U& value) -> std::size_t {
    auto it = std::remove(vec.begin(), vec.end(), value);
    auto count = vec.end() - it;
    vec.erase(it, vec.end());
    return count;
}

template <typename T, std::size_t N, typename Alloc, typename Pred>
constexpr auto erase_if(stdb::container::small_vectra<T, N, Alloc>& vec, Pred pred) -> std::size_t {
    auto it = std::remove_if(vec.begin(), vec.end(), pred);
    auto count = vec.end() - it;
    vec.erase(it, vec.end());
    return count;
}

}  // namespace std
