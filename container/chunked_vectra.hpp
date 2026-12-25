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
#include <bit>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "container_base.hpp"

namespace stdb::container {

namespace detail {

// Choose a power-of-two chunk element count targeting 32 KiB per chunk:
// - Fits cleanly in L1/L2 cache during chunk scans and stays well below Seastar's 128 KiB
//   oversized-allocation threshold.
// - Power-of-two element count makes index -> (chunk, offset) a single shift + bitmask.
constexpr auto default_chunk_capacity(std::size_t elem_size) noexcept -> std::size_t {
    constexpr std::size_t kTargetChunkBytes = std::size_t{32} * 1024;
    if (elem_size == 0 || elem_size >= kTargetChunkBytes) {
        return 1;
    }
    return std::bit_floor(kTargetChunkBytes / elem_size);
}

struct synth_three_way
{
    template <typename T, typename U>
    [[nodiscard]] constexpr auto operator()(const T& lhs, const U& rhs) const
    requires requires {
        { lhs < rhs } -> std::convertible_to<bool>;
        { rhs < lhs } -> std::convertible_to<bool>;
    }
    {
        if constexpr (std::three_way_comparable_with<T, U>) {
            return lhs <=> rhs;
        } else {
            if (lhs < rhs) {
                return std::weak_ordering::less;
            }
            if (rhs < lhs) {
                return std::weak_ordering::greater;
            }
            return std::weak_ordering::equivalent;
        }
    }
};

template <typename T, typename U = T>
using synth_three_way_result = decltype(synth_three_way{}(std::declval<const T&>(), std::declval<const U&>()));

}  // namespace detail

/*
 * chunked_vectra is a segmented, power-of-two chunked vector designed for append-heavy
 * workloads and reactor-based runtimes where large contiguous reallocations cause tail-latency
 * stalls and peak-memory spikes.
 *
 * Template parameters:
 *   T             - Element type
 *   ChunkCapacity - Elements per fixed-size chunk (must be a non-zero power of two;
 *                   defaults to floor_pow2(32 KiB / sizeof(T)), minimum 1)
 *   Alloc         - Allocator type (supports std::allocator and std::pmr::polymorphic_allocator)
 *
 * Key properties:
 *   - Zero element relocation on growth: push_back, emplace_back, reserve, append_*, and growing
 *     resize never move existing elements and never invalidate pointers, references, or iterators.
 *   - Bounded allocation size: each chunk is a fixed-size allocation of ChunkCapacity elements,
 *     avoiding oversized contiguous allocations and 3x doubling memory spikes.
 *   - O(1) branchless indexing: (index >> kChunkShift) and (index & kChunkMask).
 *   - Columnar chunk APIs: chunk_span(c) and for_each_chunk(...) expose contiguous std::span
 *     slices for SIMD / memcpy / bulk-scan hot loops without per-element boundary checks.
 *   - Allocation-free noexcept truncate(n) for OOM rollback invariants.
 */
template <typename T, std::size_t ChunkCapacity = detail::default_chunk_capacity(sizeof(T)),
          typename Alloc = std::allocator<T>>
class chunked_vectra
{
    static_assert(ChunkCapacity > 0 && std::has_single_bit(ChunkCapacity),
                  "chunked_vectra ChunkCapacity must be a non-zero power of two");

   public:
    using value_type = T;
    using allocator_type = Alloc;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using AllocTraits = std::allocator_traits<Alloc>;
    using pointer = typename AllocTraits::pointer;
    using const_pointer = typename AllocTraits::const_pointer;

    static constexpr size_type kChunkCapacity = ChunkCapacity;
    static constexpr unsigned kChunkShift = static_cast<unsigned>(std::countr_zero(ChunkCapacity));
    static constexpr size_type kChunkMask = ChunkCapacity - 1;

   private:
    using PtrAlloc = typename AllocTraits::template rebind_alloc<T*>;
    using PtrAllocTraits = std::allocator_traits<PtrAlloc>;

    T** _chunks = nullptr;
    size_type _chunk_count = 0;  // Allocated chunks [0, _chunk_count)
    size_type _chunks_cap = 0;   // Capacity of _chunks pointer directory
    size_type _size = 0;         // Constructed elements [0, _size)
    T* _tail_cur = nullptr;      // Fast-path write cursor into active tail chunk (or == _tail_end)
    T* _tail_end = nullptr;      // End of active tail chunk (triggers slow path when _tail_cur == _tail_end)
    [[no_unique_address]] Alloc _alloc{};

    static constexpr size_type kMinDirCapacity = 8;

    [[nodiscard, gnu::always_inline]] static constexpr auto chunk_of(size_type idx) noexcept -> size_type {
        return idx >> kChunkShift;
    }

    [[nodiscard, gnu::always_inline]] static constexpr auto offset_of(size_type idx) noexcept -> size_type {
        return idx & kChunkMask;
    }

    [[nodiscard, gnu::always_inline]] static constexpr auto chunks_for_count(size_type count) noexcept -> size_type {
        if (count == 0) {
            return 0;
        }
        if constexpr (kChunkShift == 0) {
            return count;
        }
        return ((count - 1) >> kChunkShift) + 1;
    }

    [[nodiscard, gnu::always_inline]] auto ptr_at(size_type idx) noexcept -> T* {
        return _chunks[chunk_of(idx)] + offset_of(idx);
    }

    [[nodiscard, gnu::always_inline]] auto ptr_at(size_type idx) const noexcept -> const T* {
        return _chunks[chunk_of(idx)] + offset_of(idx);
    }

    // RAII guard for constructors that may throw after allocating chunks or constructing elements.
    struct CleanupGuard
    {
        chunked_vectra* owner;
        bool committed = false;

        ~CleanupGuard() {
            if (!committed) {
                owner->destroy_all_and_deallocate();
            }
        }
    };

    void ensure_dir_capacity(size_type min_chunks) {
        if (min_chunks <= _chunks_cap) {
            return;
        }
        const size_type max_dir = max_chunks();
        if (min_chunks > max_dir) {
            throw std::length_error("chunked_vectra capacity overflow");
        }
        size_type new_cap = _chunks_cap == 0 ? std::min(kMinDirCapacity, max_dir) : _chunks_cap;
        while (new_cap < min_chunks) {
            if (new_cap > max_dir / 2) {
                new_cap = min_chunks;
                break;
            }
            new_cap *= 2;
        }
        PtrAlloc ptr_alloc(_alloc);
        T** new_dir = PtrAllocTraits::allocate(ptr_alloc, new_cap);
        if (_chunk_count > 0) {
            std::memcpy(new_dir, _chunks, safe::checked_byte_size<T*>(_chunk_count));
        }
        if (_chunks != nullptr) {
            PtrAllocTraits::deallocate(ptr_alloc, _chunks, _chunks_cap);
        }
        _chunks = new_dir;
        _chunks_cap = new_cap;
    }

    struct TailSyncGuard
    {
        chunked_vectra* owner;
        ~TailSyncGuard() noexcept { owner->sync_tail_cursor(); }
    };

    void sync_tail_cursor() noexcept {
        const size_type c = chunk_of(_size);
        if (c < _chunk_count) {
            T* base = _chunks[c];
            _tail_cur = base + offset_of(_size);
            _tail_end = base + kChunkCapacity;
        } else {
            _tail_cur = nullptr;
            _tail_end = nullptr;
        }
    }

    [[gnu::noinline]] void prepare_tail_for_push() {
        if (_size >= max_size()) {
            throw std::length_error("chunked_vectra capacity overflow");
        }
        const size_type c = chunk_of(_size);
        if (c == _chunk_count) {
            allocate_one_chunk();
        }
        T* base = _chunks[c];
        _tail_cur = base + offset_of(_size);
        _tail_end = base + kChunkCapacity;
    }

    void allocate_one_chunk() {
        if (_chunk_count >= max_chunks()) {
            throw std::length_error("chunked_vectra capacity overflow");
        }
        if (_chunk_count == _chunks_cap) {
            ensure_dir_capacity(_chunk_count + 1);
        }
        T* chunk = AllocTraits::allocate(_alloc, kChunkCapacity);
        _chunks[_chunk_count] = chunk;
        ++_chunk_count;
    }

    void ensure_capacity_for(size_type min_elements) {
        if (min_elements > max_size()) {
            throw std::length_error("chunked_vectra::reserve exceeds max_size");
        }
        const size_type needed_chunks = chunks_for_count(min_elements);
        if (needed_chunks <= _chunk_count) {
            return;
        }
        ensure_dir_capacity(needed_chunks);
        while (_chunk_count < needed_chunks) {
            T* chunk = AllocTraits::allocate(_alloc, kChunkCapacity);
            _chunks[_chunk_count] = chunk;
            ++_chunk_count;
        }
    }

    void ensure_additional_capacity(size_type additional) {
        if (additional > max_size() - _size) {
            throw std::length_error("chunked_vectra capacity overflow");
        }
        ensure_capacity_for(_size + additional);
    }

    [[nodiscard]] auto max_chunks() const noexcept -> size_type {
        const size_type alloc_max = AllocTraits::max_size(_alloc);
        const size_type capped = std::min(kFastVectorMaxSize, alloc_max);
        const PtrAlloc ptr_alloc(_alloc);
        const size_type dir_max = PtrAllocTraits::max_size(ptr_alloc);
        return std::min(capped >> kChunkShift, dir_max);
    }

    void destroy_elements_from(size_type new_size) noexcept {
        if constexpr (NeedsCleanUp<T> || (!std::is_same_v<Alloc, std::allocator<T>> &&
                                          !std::is_same_v<Alloc, std::pmr::polymorphic_allocator<T>>)) {
            while (_size > new_size) {
                const size_type last_idx = _size - 1;
                const size_type c = chunk_of(last_idx);
                const size_type end_off = offset_of(last_idx) + 1;
                const size_type chunk_base = c << kChunkShift;
                const size_type start_off = new_size > chunk_base ? (new_size - chunk_base) : 0;
                T* base = _chunks[c];
                for (size_type off = end_off; off > start_off; --off) {
                    AllocTraits::destroy(_alloc, base + (off - 1));
                }
                _size = chunk_base + start_off;
            }
        } else {
            _size = new_size;
        }
        sync_tail_cursor();
    }

    void destroy_all_and_deallocate() noexcept {
        destroy_elements_from(0);
        for (size_type c = _chunk_count; c > 0; --c) {
            AllocTraits::deallocate(_alloc, _chunks[c - 1], kChunkCapacity);
        }
        _chunk_count = 0;
        if (_chunks != nullptr) {
            PtrAlloc ptr_alloc(_alloc);
            PtrAllocTraits::deallocate(ptr_alloc, _chunks, _chunks_cap);
            _chunks = nullptr;
            _chunks_cap = 0;
        }
        _tail_cur = nullptr;
        _tail_end = nullptr;
    }

    void reset_moved_from() noexcept {
        _chunks = nullptr;
        _chunk_count = 0;
        _chunks_cap = 0;
        _size = 0;
        _tail_cur = nullptr;
        _tail_end = nullptr;
    }

    // Construct `count` default-initialized elements at the back (strong-ish: _size tracks live count).
    void append_default_n(size_type count) {
        if (count == 0) {
            return;
        }
        TailSyncGuard tail_guard{this};
        ensure_additional_capacity(count);
        size_type remaining = count;
        while (remaining > 0) {
            const size_type c = chunk_of(_size);
            const size_type off = offset_of(_size);
            const size_type take = std::min(remaining, kChunkCapacity - off);
            T* dst = _chunks[c] + off;
            if constexpr (std::is_trivially_default_constructible_v<T> && std::is_same_v<Alloc, std::allocator<T>>) {
                std::memset(dst, 0, safe::checked_byte_size<T>(take));
                _size += take;
            } else {
                for (size_type i = 0; i < take; ++i) {
                    AllocTraits::construct(_alloc, dst + i);
                    ++_size;
                }
            }
            remaining -= take;
        }
    }

    // Shift elements in [index, old_size) right by `count` slots, leaving slots [index, index + count)
    // constructed (moved-from) for indices < old_size and uninitialized for indices >= old_size.
    // Returns the old size prior to shifting.
    // Precondition: count > 0 and index < _size.
    void shift_right_and_insert_fill(size_type index, size_type count, const T& value) {
        if (count > max_size() - _size) {
            throw std::length_error("chunked_vectra capacity overflow");
        }
        // Copy value first in case `value` aliases an element in *this.
        T local_value(value);
        const size_type old_size = _size;
        const size_type tail_len = old_size - index;
        TailSyncGuard tail_guard{this};
        ensure_additional_capacity(count);

        // Extend size step-by-step by moving/copying into uninitialized tail slots first,
        // then moving overlapping slots, then filling [index, index + count).
        if constexpr (IsRelocatable<T> && std::is_same_v<Alloc, std::allocator<T>>) {
            // Shift chunks/subranges from back to front using memmove/memcpy.
            size_type moved = 0;
            while (moved < tail_len) {
                const size_type src_end = old_size - moved;
                const size_type dst_end = old_size + count - moved;
                const size_type src_last = src_end - 1;
                const size_type dst_last = dst_end - 1;
                const size_type src_avail = offset_of(src_last) + 1;
                const size_type dst_avail = offset_of(dst_last) + 1;
                const size_type step = std::min({tail_len - moved, src_avail, dst_avail});
                T* src_ptr = _chunks[chunk_of(src_last)] + (src_avail - step);
                T* dst_ptr = _chunks[chunk_of(dst_last)] + (dst_avail - step);
                std::memmove(dst_ptr, src_ptr, safe::checked_byte_size<T>(step));
                moved += step;
            }
            // Fill the gap [index, index + count).
            size_type filled = 0;
            while (filled < count) {
                const size_type pos = index + filled;
                const size_type c = chunk_of(pos);
                const size_type off = offset_of(pos);
                const size_type step = std::min(count - filled, kChunkCapacity - off);
                construct_range_with_cref(_chunks[c] + off, _chunks[c] + off + step, local_value);
                filled += step;
            }
            _size = old_size + count;
        } else {
            // Exception-safe general path: append `count` copies at back, then rotate [index, old_size, new_size).
            append_fill(count, local_value);
            std::rotate(begin() + static_cast<difference_type>(index), begin() + static_cast<difference_type>(old_size),
                        end());
        }
    }

   public:
    // =========================================================================
    // Random-Access Iterator
    // =========================================================================
    template <bool IsConst>
    class IteratorImpl
    {
       public:
        using iterator_category = std::random_access_iterator_tag;
        using iterator_concept = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = std::conditional_t<IsConst, const T*, T*>;
        using reference = std::conditional_t<IsConst, const T&, T&>;

       private:
        using OwnerPtr = std::conditional_t<IsConst, const chunked_vectra*, chunked_vectra*>;
        OwnerPtr _owner = nullptr;
        size_type _index = 0;

        friend class chunked_vectra;
        template <bool OtherConst>
        friend class IteratorImpl;

       public:
        constexpr IteratorImpl() noexcept = default;
        constexpr IteratorImpl(OwnerPtr owner, size_type index) noexcept : _owner(owner), _index(index) {}

        // Implicit conversion from iterator -> const_iterator.
        template <bool OtherConst>
        requires(IsConst && !OtherConst)
        constexpr IteratorImpl(const IteratorImpl<OtherConst>& other) noexcept
            : _owner(other._owner), _index(other._index) {}

        [[nodiscard, gnu::always_inline]] auto operator*() const noexcept -> reference {
            return *_owner->ptr_at(_index);
        }

        [[nodiscard, gnu::always_inline]] auto operator->() const noexcept -> pointer { return _owner->ptr_at(_index); }

        [[nodiscard, gnu::always_inline]] auto operator[](difference_type n) const noexcept -> reference {
            return *_owner->ptr_at(static_cast<size_type>(static_cast<difference_type>(_index) + n));
        }

        [[gnu::always_inline]] auto operator++() noexcept -> IteratorImpl& {
            ++_index;
            return *this;
        }

        [[gnu::always_inline]] auto operator++(int) noexcept -> IteratorImpl {
            IteratorImpl tmp = *this;
            ++_index;
            return tmp;
        }

        [[gnu::always_inline]] auto operator--() noexcept -> IteratorImpl& {
            --_index;
            return *this;
        }

        [[gnu::always_inline]] auto operator--(int) noexcept -> IteratorImpl {
            IteratorImpl tmp = *this;
            --_index;
            return tmp;
        }

        [[gnu::always_inline]] auto operator+=(difference_type n) noexcept -> IteratorImpl& {
            _index = static_cast<size_type>(static_cast<difference_type>(_index) + n);
            return *this;
        }

        [[gnu::always_inline]] auto operator-=(difference_type n) noexcept -> IteratorImpl& {
            _index = static_cast<size_type>(static_cast<difference_type>(_index) - n);
            return *this;
        }

        [[nodiscard, gnu::always_inline]] auto operator+(difference_type n) const noexcept -> IteratorImpl {
            return IteratorImpl(_owner, static_cast<size_type>(static_cast<difference_type>(_index) + n));
        }

        [[nodiscard, gnu::always_inline]] friend auto operator+(difference_type n, const IteratorImpl& it) noexcept
          -> IteratorImpl {
            return it + n;
        }

        [[nodiscard, gnu::always_inline]] auto operator-(difference_type n) const noexcept -> IteratorImpl {
            return IteratorImpl(_owner, static_cast<size_type>(static_cast<difference_type>(_index) - n));
        }

        template <bool OtherConst>
        [[nodiscard, gnu::always_inline]] auto operator-(const IteratorImpl<OtherConst>& other) const noexcept
          -> difference_type {
            return static_cast<difference_type>(_index) - static_cast<difference_type>(other._index);
        }

        template <bool OtherConst>
        [[nodiscard, gnu::always_inline]] auto operator==(const IteratorImpl<OtherConst>& other) const noexcept
          -> bool {
            return _owner == other._owner && _index == other._index;
        }

        template <bool OtherConst>
        [[nodiscard, gnu::always_inline]] auto operator<=>(const IteratorImpl<OtherConst>& other) const noexcept
          -> std::strong_ordering {
            return _index <=> other._index;
        }

        [[nodiscard, gnu::always_inline]] auto index() const noexcept -> size_type { return _index; }
    };

    using iterator = IteratorImpl<false>;
    using const_iterator = IteratorImpl<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    // =========================================================================
    // Constructors & Destructor
    // =========================================================================

    chunked_vectra() noexcept(std::is_nothrow_default_constructible_v<Alloc>) = default;

    explicit chunked_vectra(const Alloc& alloc) noexcept(std::is_nothrow_copy_constructible_v<Alloc>) : _alloc(alloc) {}

    explicit chunked_vectra(size_type count, const Alloc& alloc = Alloc()) : _alloc(alloc) {
        CleanupGuard guard{this};
        append_default_n(count);
        guard.committed = true;
    }

    chunked_vectra(size_type count, const T& value, const Alloc& alloc = Alloc()) : _alloc(alloc) {
        CleanupGuard guard{this};
        append_fill(count, value);
        guard.committed = true;
    }

    template <std::input_iterator InputIt>
    chunked_vectra(InputIt first, InputIt last, const Alloc& alloc = Alloc()) : _alloc(alloc) {
        CleanupGuard guard{this};
        append_range(first, last);
        guard.committed = true;
    }

    chunked_vectra(std::initializer_list<T> init, const Alloc& alloc = Alloc()) : _alloc(alloc) {
        CleanupGuard guard{this};
        append_span(std::span<const T>(init.begin(), init.size()));
        guard.committed = true;
    }

    chunked_vectra(const chunked_vectra& other)
        : _alloc(AllocTraits::select_on_container_copy_construction(other._alloc)) {
        CleanupGuard guard{this};
        if (other._size > 0) {
            ensure_capacity_for(other._size);
            const size_type active = other.chunk_count();
            for (size_type c = 0; c < active; ++c) {
                append_span(other.chunk_span(c));
            }
        }
        guard.committed = true;
    }

    chunked_vectra(const chunked_vectra& other, const Alloc& alloc) : _alloc(alloc) {
        CleanupGuard guard{this};
        if (other._size > 0) {
            ensure_capacity_for(other._size);
            const size_type active = other.chunk_count();
            for (size_type c = 0; c < active; ++c) {
                append_span(other.chunk_span(c));
            }
        }
        guard.committed = true;
    }

    chunked_vectra(chunked_vectra&& other) noexcept(std::is_nothrow_move_constructible_v<Alloc>)
        : _chunks(other._chunks),
          _chunk_count(other._chunk_count),
          _chunks_cap(other._chunks_cap),
          _size(other._size),
          _tail_cur(other._tail_cur),
          _tail_end(other._tail_end),
          _alloc(std::move(other._alloc)) {
        other.reset_moved_from();
    }

    chunked_vectra(chunked_vectra&& other, const Alloc& alloc) : _alloc(alloc) {
        if constexpr (AllocTraits::is_always_equal::value) {
            _chunks = other._chunks;
            _chunk_count = other._chunk_count;
            _chunks_cap = other._chunks_cap;
            _size = other._size;
            _tail_cur = other._tail_cur;
            _tail_end = other._tail_end;
            other.reset_moved_from();
        } else if (_alloc == other._alloc) {
            _chunks = other._chunks;
            _chunk_count = other._chunk_count;
            _chunks_cap = other._chunks_cap;
            _size = other._size;
            _tail_cur = other._tail_cur;
            _tail_end = other._tail_end;
            other.reset_moved_from();
        } else {
            CleanupGuard guard{this};
            if (other._size > 0) {
                ensure_capacity_for(other._size);
                const size_type active = other.chunk_count();
                for (size_type c = 0; c < active; ++c) {
                    auto src = other.chunk_span(c);
                    for (auto& elem : src) {
                        emplace_back(std::move(elem));
                    }
                }
            }
            guard.committed = true;
        }
    }

    ~chunked_vectra() noexcept { destroy_all_and_deallocate(); }

    // =========================================================================
    // Assignment
    // =========================================================================

    auto operator=(const chunked_vectra& other) -> chunked_vectra& {
        if (this == &other) {
            return *this;
        }
        if constexpr (AllocTraits::propagate_on_container_copy_assignment::value) {
            if constexpr (!AllocTraits::is_always_equal::value) {
                if (_alloc != other._alloc) {
                    destroy_all_and_deallocate();
                }
            }
            _alloc = other._alloc;
        }
        clear();
        if (other._size > 0) {
            TailSyncGuard tail_guard{this};
            ensure_capacity_for(other._size);
            const size_type active = other.chunk_count();
            for (size_type c = 0; c < active; ++c) {
                append_span(other.chunk_span(c));
            }
        }
        return *this;
    }

    auto operator=(chunked_vectra&& other) noexcept(AllocTraits::propagate_on_container_move_assignment::value ||
                                                    AllocTraits::is_always_equal::value) -> chunked_vectra& {
        if (this == &other) {
            return *this;
        }
        if constexpr (AllocTraits::propagate_on_container_move_assignment::value) {
            destroy_all_and_deallocate();
            _alloc = std::move(other._alloc);
            _chunks = other._chunks;
            _chunk_count = other._chunk_count;
            _chunks_cap = other._chunks_cap;
            _size = other._size;
            _tail_cur = other._tail_cur;
            _tail_end = other._tail_end;
            other.reset_moved_from();
        } else if constexpr (AllocTraits::is_always_equal::value) {
            destroy_all_and_deallocate();
            _chunks = other._chunks;
            _chunk_count = other._chunk_count;
            _chunks_cap = other._chunks_cap;
            _size = other._size;
            _tail_cur = other._tail_cur;
            _tail_end = other._tail_end;
            other.reset_moved_from();
        } else if (_alloc == other._alloc) {
            destroy_all_and_deallocate();
            _chunks = other._chunks;
            _chunk_count = other._chunk_count;
            _chunks_cap = other._chunks_cap;
            _size = other._size;
            _tail_cur = other._tail_cur;
            _tail_end = other._tail_end;
            other.reset_moved_from();
        } else {
            clear();
            if (other._size > 0) {
                TailSyncGuard tail_guard{this};
                ensure_capacity_for(other._size);
                const size_type active = other.chunk_count();
                for (size_type c = 0; c < active; ++c) {
                    auto src = other.chunk_span(c);
                    for (auto& elem : src) {
                        emplace_back(std::move(elem));
                    }
                }
            }
        }
        return *this;
    }

    auto operator=(std::initializer_list<T> init) -> chunked_vectra& {
        assign(init);
        return *this;
    }

    void assign(size_type count, const T& value) {
        if (count > max_size()) {
            throw std::length_error("chunked_vectra capacity overflow");
        }
        // Copy first in case `value` aliases an element inside *this.
        T local_value(value);
        clear();
        append_fill(count, local_value);
    }

    template <std::input_iterator InputIt>
    void assign(InputIt first, InputIt last) {
        clear();
        append_range(first, last);
    }

    void assign(std::initializer_list<T> init) {
        clear();
        append_span(std::span<const T>(init.begin(), init.size()));
    }

    [[nodiscard]] auto get_allocator() const noexcept -> allocator_type { return _alloc; }

    // =========================================================================
    // Element Access
    // =========================================================================

    [[nodiscard]] auto at(size_type pos) -> reference {
        if (pos >= _size) {
            throw std::out_of_range("chunked_vectra::at out of range");
        }
        return *ptr_at(pos);
    }

    [[nodiscard]] auto at(size_type pos) const -> const_reference {
        if (pos >= _size) {
            throw std::out_of_range("chunked_vectra::at out of range");
        }
        return *ptr_at(pos);
    }

    [[nodiscard, gnu::always_inline]] auto operator[](size_type pos) noexcept -> reference {
        Assert(pos < _size, "chunked_vectra index out of range");
        return *ptr_at(pos);
    }

    [[nodiscard, gnu::always_inline]] auto operator[](size_type pos) const noexcept -> const_reference {
        Assert(pos < _size, "chunked_vectra index out of range");
        return *ptr_at(pos);
    }

    [[nodiscard, gnu::always_inline]] auto front() noexcept -> reference {
        Assert(_size > 0, "chunked_vectra::front on empty container");
        return _chunks[0][0];
    }

    [[nodiscard, gnu::always_inline]] auto front() const noexcept -> const_reference {
        Assert(_size > 0, "chunked_vectra::front on empty container");
        return _chunks[0][0];
    }

    [[nodiscard, gnu::always_inline]] auto back() noexcept -> reference {
        Assert(_size > 0, "chunked_vectra::back on empty container");
        return *ptr_at(_size - 1);
    }

    [[nodiscard, gnu::always_inline]] auto back() const noexcept -> const_reference {
        Assert(_size > 0, "chunked_vectra::back on empty container");
        return *ptr_at(_size - 1);
    }

    // =========================================================================
    // Columnar Chunk Access
    // =========================================================================

    /// Number of active chunks containing live elements [0, size()).
    [[nodiscard, gnu::always_inline]] auto chunk_count() const noexcept -> size_type { return chunks_for_count(_size); }

    /// Number of currently allocated chunks (capacity() == allocated_chunk_count() * kChunkCapacity).
    [[nodiscard, gnu::always_inline]] auto allocated_chunk_count() const noexcept -> size_type { return _chunk_count; }

    /// Contiguous span of live elements in active chunk `chunk_idx`.
    [[nodiscard, gnu::always_inline]] auto chunk_span(size_type chunk_idx) noexcept -> std::span<T> {
        Assert(chunk_idx < chunk_count(), "chunked_vectra::chunk_span index out of range");
        const size_type base = chunk_idx << kChunkShift;
        const size_type len = std::min(kChunkCapacity, _size - base);
        return std::span<T>(_chunks[chunk_idx], len);
    }

    /// Const contiguous span of live elements in active chunk `chunk_idx`.
    [[nodiscard, gnu::always_inline]] auto chunk_span(size_type chunk_idx) const noexcept -> std::span<const T> {
        Assert(chunk_idx < chunk_count(), "chunked_vectra::chunk_span index out of range");
        const size_type base = chunk_idx << kChunkShift;
        const size_type len = std::min(kChunkCapacity, _size - base);
        return std::span<const T>(_chunks[chunk_idx], len);
    }

    /// Invoke `fn(std::span<T>)` on every active chunk in order.
    template <typename Func>
    void for_each_chunk(Func&& fn) {
        const size_type active = chunk_count();
        for (size_type c = 0; c < active; ++c) {
            fn(chunk_span(c));
        }
    }

    /// Invoke `fn(std::span<const T>)` on every active chunk in order.
    template <typename Func>
    void for_each_chunk(Func&& fn) const {
        const size_type active = chunk_count();
        for (size_type c = 0; c < active; ++c) {
            fn(chunk_span(c));
        }
    }

    /// Invoke `fn(std::span<T>)` on contiguous slices covering [begin_idx, end_idx).
    template <typename Func>
    void for_each_chunk(size_type begin_idx, size_type end_idx, Func&& fn) {
        Assert(begin_idx <= end_idx && end_idx <= _size, "chunked_vectra::for_each_chunk invalid range");
        size_type pos = begin_idx;
        while (pos < end_idx) {
            const size_type c = chunk_of(pos);
            const size_type off = offset_of(pos);
            const size_type len = std::min(end_idx - pos, kChunkCapacity - off);
            fn(std::span<T>(_chunks[c] + off, len));
            pos += len;
        }
    }

    /// Invoke `fn(std::span<const T>)` on contiguous slices covering [begin_idx, end_idx).
    template <typename Func>
    void for_each_chunk(size_type begin_idx, size_type end_idx, Func&& fn) const {
        Assert(begin_idx <= end_idx && end_idx <= _size, "chunked_vectra::for_each_chunk invalid range");
        size_type pos = begin_idx;
        while (pos < end_idx) {
            const size_type c = chunk_of(pos);
            const size_type off = offset_of(pos);
            const size_type len = std::min(end_idx - pos, kChunkCapacity - off);
            fn(std::span<const T>(_chunks[c] + off, len));
            pos += len;
        }
    }

    // =========================================================================
    // Iterators
    // =========================================================================

    [[nodiscard, gnu::always_inline]] auto begin() noexcept -> iterator { return iterator(this, 0); }
    [[nodiscard, gnu::always_inline]] auto begin() const noexcept -> const_iterator { return const_iterator(this, 0); }
    [[nodiscard, gnu::always_inline]] auto cbegin() const noexcept -> const_iterator { return const_iterator(this, 0); }

    [[nodiscard, gnu::always_inline]] auto end() noexcept -> iterator { return iterator(this, _size); }
    [[nodiscard, gnu::always_inline]] auto end() const noexcept -> const_iterator {
        return const_iterator(this, _size);
    }
    [[nodiscard, gnu::always_inline]] auto cend() const noexcept -> const_iterator {
        return const_iterator(this, _size);
    }

    [[nodiscard, gnu::always_inline]] auto rbegin() noexcept -> reverse_iterator { return reverse_iterator(end()); }
    [[nodiscard, gnu::always_inline]] auto rbegin() const noexcept -> const_reverse_iterator {
        return const_reverse_iterator(end());
    }
    [[nodiscard, gnu::always_inline]] auto crbegin() const noexcept -> const_reverse_iterator {
        return const_reverse_iterator(cend());
    }

    [[nodiscard, gnu::always_inline]] auto rend() noexcept -> reverse_iterator { return reverse_iterator(begin()); }
    [[nodiscard, gnu::always_inline]] auto rend() const noexcept -> const_reverse_iterator {
        return const_reverse_iterator(begin());
    }
    [[nodiscard, gnu::always_inline]] auto crend() const noexcept -> const_reverse_iterator {
        return const_reverse_iterator(cbegin());
    }

    // =========================================================================
    // Capacity
    // =========================================================================

    [[nodiscard, gnu::always_inline]] auto empty() const noexcept -> bool { return _size == 0; }
    [[nodiscard, gnu::always_inline]] auto size() const noexcept -> size_type { return _size; }
    [[nodiscard, gnu::always_inline]] auto capacity() const noexcept -> size_type {
        return _chunk_count << kChunkShift;
    }

    [[nodiscard]] auto max_size() const noexcept -> size_type { return max_chunks() << kChunkShift; }

    void reserve(size_type new_cap) {
        TailSyncGuard tail_guard{this};
        ensure_capacity_for(new_cap);
    }

    void shrink_to_fit() {
        TailSyncGuard tail_guard{this};
        const size_type active = chunk_count();
        while (_chunk_count > active) {
            AllocTraits::deallocate(_alloc, _chunks[_chunk_count - 1], kChunkCapacity);
            --_chunk_count;
        }
        if (_chunk_count == 0) {
            if (_chunks != nullptr) {
                PtrAlloc ptr_alloc(_alloc);
                PtrAllocTraits::deallocate(ptr_alloc, _chunks, _chunks_cap);
                _chunks = nullptr;
                _chunks_cap = 0;
            }
            return;
        }
        if (_chunks_cap > _chunk_count) {
            PtrAlloc ptr_alloc(_alloc);
            T** shrunk = PtrAllocTraits::allocate(ptr_alloc, _chunk_count);
            std::memcpy(shrunk, _chunks, safe::checked_byte_size<T*>(_chunk_count));
            PtrAllocTraits::deallocate(ptr_alloc, _chunks, _chunks_cap);
            _chunks = shrunk;
            _chunks_cap = _chunk_count;
        }
    }

    // =========================================================================
    // Modifiers
    // =========================================================================

    void clear() noexcept { destroy_elements_from(0); }

    /// Allocation-free shrink to `new_size` (no-op if `new_size >= size()`).
    /// Retains allocated chunk capacity so rollback paths remain allocation-free and noexcept.
    void truncate(size_type new_size) noexcept {
        if (new_size < _size) {
            destroy_elements_from(new_size);
        }
    }

    template <typename... Args>
    [[gnu::always_inline]] auto emplace_back(Args&&... args) -> reference {
        if (_tail_cur == _tail_end) [[unlikely]] {
            prepare_tail_for_push();
        }
        T* slot = _tail_cur;
        AllocTraits::construct(_alloc, slot, std::forward<Args>(args)...);
        ++_tail_cur;
        ++_size;
        return *slot;
    }

    [[gnu::always_inline]] void push_back(const T& value) { (void)emplace_back(value); }

    [[gnu::always_inline]] void push_back(T&& value) { (void)emplace_back(std::move(value)); }

    void pop_back() noexcept {
        Assert(_size > 0, "chunked_vectra::pop_back on empty container");
        const size_type last = _size - 1;
        AllocTraits::destroy(_alloc, ptr_at(last));
        --_size;
        sync_tail_cursor();
    }

    /// Bulk-append a contiguous span of elements in chunk-sized batches.
    /// Safe even if `src` overlaps a chunk inside *this because existing chunks never relocate.
    void append_span(std::span<const T> src) {
        if (src.empty()) {
            return;
        }
        TailSyncGuard tail_guard{this};
        ensure_additional_capacity(src.size());
        const T* cur = src.data();
        size_type remaining = src.size();
        while (remaining > 0) {
            const size_type c = chunk_of(_size);
            const size_type off = offset_of(_size);
            const size_type take = std::min(remaining, kChunkCapacity - off);
            T* dst = _chunks[c] + off;
            if constexpr (std::is_trivially_copyable_v<T> && std::is_same_v<Alloc, std::allocator<T>>) {
                std::memcpy(dst, cur, safe::checked_byte_size<T>(take));
                _size += take;
            } else {
                for (size_type i = 0; i < take; ++i) {
                    AllocTraits::construct(_alloc, dst + i, cur[i]);
                    ++_size;
                }
            }
            cur += take;
            remaining -= take;
        }
    }

    /// Bulk-append `count` copies of `value` in chunk-sized batches.
    void append_fill(size_type count, const T& value) {
        if (count == 0) {
            return;
        }
        TailSyncGuard tail_guard{this};
        ensure_additional_capacity(count);
        size_type remaining = count;
        while (remaining > 0) {
            const size_type c = chunk_of(_size);
            const size_type off = offset_of(_size);
            const size_type take = std::min(remaining, kChunkCapacity - off);
            T* dst = _chunks[c] + off;
            if constexpr (std::is_trivially_copyable_v<T> && std::is_same_v<Alloc, std::allocator<T>>) {
                construct_range_with_cref(dst, dst + take, value);
                _size += take;
            } else {
                for (size_type i = 0; i < take; ++i) {
                    AllocTraits::construct(_alloc, dst + i, value);
                    ++_size;
                }
            }
            remaining -= take;
        }
    }

    /// Append elements from an input iterator range [first, last).
    template <std::input_iterator InputIt>
    void append_range(InputIt first, InputIt last) {
        if constexpr (std::contiguous_iterator<InputIt> &&
                      std::is_same_v<std::remove_cv_t<std::iter_value_t<InputIt>>, T>) {
            const auto dist = static_cast<size_type>(std::distance(first, last));
            if (dist > 0) {
                append_span(std::span<const T>(std::to_address(first), dist));
            }
            return;
        }
        if constexpr (std::forward_iterator<InputIt>) {
            const auto dist = static_cast<size_type>(std::distance(first, last));
            if (dist > 0) {
                TailSyncGuard tail_guard{this};
                ensure_additional_capacity(dist);
            }
        }
        for (; first != last; ++first) {
            emplace_back(*first);
        }
    }

    void resize(size_type count) {
        if (count < _size) {
            destroy_elements_from(count);
        } else if (count > _size) {
            append_default_n(count - _size);
        }
    }

    void resize(size_type count, const T& value) {
        if (count < _size) {
            destroy_elements_from(count);
        } else if (count > _size) {
            append_fill(count - _size, value);
        }
    }

    template <typename... Args>
    auto emplace(const_iterator pos, Args&&... args) -> iterator {
        const size_type index = pos._index;
        Assert(pos._owner == this && index <= _size, "chunked_vectra::emplace invalid iterator");
        if (index == _size) {
            (void)emplace_back(std::forward<Args>(args)...);
            return iterator(this, index);
        }
        // Materialize locally first in case args reference an element in *this.
        T local(std::forward<Args>(args)...);
        (void)emplace_back(std::move(local));
        std::rotate(begin() + static_cast<difference_type>(index), end() - 1, end());
        return iterator(this, index);
    }

    auto insert(const_iterator pos, const T& value) -> iterator {
        const size_type index = pos._index;
        Assert(pos._owner == this && index <= _size, "chunked_vectra::insert invalid iterator");
        if (index == _size) {
            push_back(value);
            return iterator(this, index);
        }
        shift_right_and_insert_fill(index, 1, value);
        return iterator(this, index);
    }

    auto insert(const_iterator pos, T&& value) -> iterator {
        const size_type index = pos._index;
        Assert(pos._owner == this && index <= _size, "chunked_vectra::insert invalid iterator");
        if (index == _size) {
            push_back(std::move(value));
            return iterator(this, index);
        }
        return emplace(pos, std::move(value));
    }

    auto insert(const_iterator pos, size_type count, const T& value) -> iterator {
        const size_type index = pos._index;
        Assert(pos._owner == this && index <= _size, "chunked_vectra::insert invalid iterator");
        if (count == 0) {
            return iterator(this, index);
        }
        if (index == _size) {
            append_fill(count, value);
            return iterator(this, index);
        }
        shift_right_and_insert_fill(index, count, value);
        return iterator(this, index);
    }

    template <std::input_iterator InputIt>
    auto insert(const_iterator pos, InputIt first, InputIt last) -> iterator {
        const size_type index = pos._index;
        Assert(pos._owner == this && index <= _size, "chunked_vectra::insert invalid iterator");
        if (first == last) {
            return iterator(this, index);
        }
        const size_type old_size = _size;
        append_range(first, last);
        if (index < old_size) {
            std::rotate(begin() + static_cast<difference_type>(index), begin() + static_cast<difference_type>(old_size),
                        end());
        }
        return iterator(this, index);
    }

    auto insert(const_iterator pos, std::initializer_list<T> init) -> iterator {
        return insert(pos, init.begin(), init.end());
    }

    auto erase(const_iterator pos) -> iterator {
        Assert(pos._owner == this && pos._index < _size, "chunked_vectra::erase invalid iterator");
        return erase(pos, pos + 1);
    }

    auto erase(const_iterator first, const_iterator last) -> iterator {
        Assert(first._owner == this && last._owner == this && first._index <= last._index && last._index <= _size,
               "chunked_vectra::erase invalid iterator range");
        const size_type start = first._index;
        const size_type stop = last._index;
        if (start == stop) {
            return iterator(this, start);
        }
        const size_type count = stop - start;
        const size_type tail = _size - stop;
        if (tail > 0) {
            if constexpr (IsRelocatable<T> && std::is_same_v<Alloc, std::allocator<T>>) {
                size_type moved = 0;
                while (moved < tail) {
                    const size_type dst_pos = start + moved;
                    const size_type src_pos = stop + moved;
                    const size_type dst_off = offset_of(dst_pos);
                    const size_type src_off = offset_of(src_pos);
                    const size_type step = std::min({tail - moved, kChunkCapacity - dst_off, kChunkCapacity - src_off});
                    std::memmove(_chunks[chunk_of(dst_pos)] + dst_off, _chunks[chunk_of(src_pos)] + src_off,
                                 safe::checked_byte_size<T>(step));
                    moved += step;
                }
            } else {
                std::move(begin() + static_cast<difference_type>(stop), end(),
                          begin() + static_cast<difference_type>(start));
            }
        }
        destroy_elements_from(_size - count);
        return iterator(this, start);
    }

    void swap(chunked_vectra& other) noexcept(AllocTraits::propagate_on_container_swap::value ||
                                              AllocTraits::is_always_equal::value) {
        if (this == &other) {
            return;
        }
        if constexpr (AllocTraits::propagate_on_container_swap::value) {
            using std::swap;
            swap(_alloc, other._alloc);
        } else if constexpr (!AllocTraits::is_always_equal::value) {
            Assert(_alloc == other._alloc, "chunked_vectra::swap requires equal allocators when POCS is false");
        }
        std::swap(_chunks, other._chunks);
        std::swap(_chunk_count, other._chunk_count);
        std::swap(_chunks_cap, other._chunks_cap);
        std::swap(_size, other._size);
        std::swap(_tail_cur, other._tail_cur);
        std::swap(_tail_end, other._tail_end);
    }
};

// =============================================================================
// Non-member comparisons
// =============================================================================

template <typename T, std::size_t ChunkCapacity, typename Alloc>
[[nodiscard]] auto operator==(const chunked_vectra<T, ChunkCapacity, Alloc>& lhs,
                              const chunked_vectra<T, ChunkCapacity, Alloc>& rhs) -> bool {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    const std::size_t active = lhs.chunk_count();
    for (std::size_t c = 0; c < active; ++c) {
        const auto lspan = lhs.chunk_span(c);
        const auto rspan = rhs.chunk_span(c);
        if constexpr ((std::is_integral_v<T> || std::is_pointer_v<T>) && std::has_unique_object_representations_v<T>) {
            if (std::memcmp(lspan.data(), rspan.data(), safe::checked_byte_size<T>(lspan.size())) != 0) {
                return false;
            }
        } else {
            for (std::size_t i = 0; i < lspan.size(); ++i) {
                if (!(lspan[i] == rspan[i])) {
                    return false;
                }
            }
        }
    }
    return true;
}

template <typename T, std::size_t ChunkCapacity, typename Alloc>
[[nodiscard]] auto operator<=>(const chunked_vectra<T, ChunkCapacity, Alloc>& lhs,
                               const chunked_vectra<T, ChunkCapacity, Alloc>& rhs)
  -> detail::synth_three_way_result<T> {
    const std::size_t min_size = std::min(lhs.size(), rhs.size());
    const std::size_t full_chunks = min_size >> chunked_vectra<T, ChunkCapacity, Alloc>::kChunkShift;
    for (std::size_t c = 0; c < full_chunks; ++c) {
        const auto lspan = lhs.chunk_span(c);
        const auto rspan = rhs.chunk_span(c);
        for (std::size_t i = 0; i < lspan.size(); ++i) {
            if (auto cmp = detail::synth_three_way{}(lspan[i], rspan[i]); cmp != 0) {
                return cmp;
            }
        }
    }
    const std::size_t rem = min_size & chunked_vectra<T, ChunkCapacity, Alloc>::kChunkMask;
    if (rem > 0) {
        const auto lspan = lhs.chunk_span(full_chunks);
        const auto rspan = rhs.chunk_span(full_chunks);
        for (std::size_t i = 0; i < rem; ++i) {
            if (auto cmp = detail::synth_three_way{}(lspan[i], rspan[i]); cmp != 0) {
                return cmp;
            }
        }
    }
    return lhs.size() <=> rhs.size();
}

}  // namespace stdb::container

// PMR type alias
namespace stdb::pmr {

template <typename T, std::size_t ChunkCapacity = container::detail::default_chunk_capacity(sizeof(T))>
using chunked_vectra = container::chunked_vectra<T, ChunkCapacity, std::pmr::polymorphic_allocator<T>>;

}  // namespace stdb::pmr

namespace std {

template <typename T, std::size_t ChunkCapacity, typename Alloc>
constexpr void swap(stdb::container::chunked_vectra<T, ChunkCapacity, Alloc>& lhs,
                    stdb::container::chunked_vectra<T, ChunkCapacity, Alloc>& rhs) noexcept(noexcept(lhs.swap(rhs))) {
    lhs.swap(rhs);
}

template <typename T, std::size_t ChunkCapacity, typename Alloc, typename U>
constexpr auto erase(stdb::container::chunked_vectra<T, ChunkCapacity, Alloc>& vec, const U& value) -> std::size_t {
    auto it = std::remove(vec.begin(), vec.end(), value);
    const auto count = static_cast<std::size_t>(vec.end() - it);
    vec.erase(it, vec.end());
    return count;
}

template <typename T, std::size_t ChunkCapacity, typename Alloc, typename Pred>
constexpr auto erase_if(stdb::container::chunked_vectra<T, ChunkCapacity, Alloc>& vec, Pred pred) -> std::size_t {
    auto it = std::remove_if(vec.begin(), vec.end(), pred);
    const auto count = static_cast<std::size_t>(vec.end() - it);
    vec.erase(it, vec.end());
    return count;
}

}  // namespace std
