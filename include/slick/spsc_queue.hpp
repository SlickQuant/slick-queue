/********************************************************************************
 * Copyright (c) 2020-2026 Slick Quant LLC
 * All rights reserved
 *
 * This file is part of the SlickQueue. Redistribution and use in source and
 * binary forms, with or without modification, are permitted exclusively under
 * the terms of the MIT license which is available at
 * https://github.com/SlickQuant/slick-queue/blob/main/LICENSE
 *
 ********************************************************************************/

#pragma once

#include "detail/queue_common.hpp"

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace slick {

/**
 * @brief Compile-time configuration for spsc_queue. Derive and override what you need.
 */
struct spsc_queue_traits {
    /// pause/yield while reserve() waits for space.
    static constexpr bool enable_cpu_relax = true;
};

template<typename Traits>
concept spsc_queue_traits_type = requires {
    requires std::same_as<std::remove_cv_t<decltype(Traits::enable_cpu_relax)>, bool>;
};

namespace detail {

/**
 * @brief spsc_queue's shared-memory header, followed by T[size] at offset 384.
 *
 * The layout is the cross-process contract, so the line spacing is a fixed 128 bytes, not
 * cacheline_size: the adjacent-line prefetcher on x86 pulls 64-byte lines in pairs, and
 * Apple silicon lines are 128. size, element_size, magic and init_state sit at
 * slick::queue's offsets, so each queue type rejects the other's segment by its marker.
 */
struct spsc_header {
    uint64_t reserved0;                       // slick::queue keeps its cursor here
    uint32_t size;
    uint32_t element_size;
    uint64_t reserved1;
    std::atomic<uint32_t> magic;
    uint32_t reserved2[5];
    std::atomic<uint32_t> init_state;
    alignas(128) std::atomic<uint64_t> tail;  // producer stores release, consumer loads acquire
    alignas(128) std::atomic<uint64_t> head;  // consumer stores release, producer loads acquire
};
static_assert(std::is_standard_layout_v<spsc_header>, "offsetof below needs a standard-layout header");
static_assert(offsetof(spsc_header, size) == 8 && offsetof(spsc_header, element_size) == 12);
static_assert(offsetof(spsc_header, magic) == header_magic_offset);
static_assert(offsetof(spsc_header, init_state) == init_state_offset);
static_assert(offsetof(spsc_header, tail) == 128 && offsetof(spsc_header, head) == 256);
static_assert(sizeof(spsc_header) == 384, "the data array starts at offset 384");
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free,
    "the header is shared between processes, so its atomics must not embed a lock");

}  // namespace detail

/**
 * @brief A lock-free single-producer single-consumer queue with optional shared memory.
 *
 * Lossless: try_reserve() reports a full ring instead of overwriting unread items. Exactly
 * one thread or process produces (reserve/publish) and one consumes (read/read_last/read_at).
 *
 * A pointer returned by read(), read_last() or read_at() stays valid until the consumer's
 * next read call or release(), which hands the slot back to the producer. Capacity
 * is size() items, and that one held item counts against it, so with size() == 1 the
 * producer waits for that call after every item.
 *
 * @tparam T Element type. Use a trivially copyable type with shared memory.
 * @tparam Traits Compile-time configuration, see slick::spsc_queue_traits.
 */
template<typename T, spsc_queue_traits_type Traits = spsc_queue_traits>
class spsc_queue {
    static_assert(alignof(T) <= 128, "the shared-memory data array is only 128-byte aligned");

    // Feature nibble 0: no optional layout features yet.
    static constexpr uint32_t header_magic = detail::spsc_magic_prefix;
    static constexpr std::size_t data_offset = sizeof(detail::spsc_header);

public:
    static constexpr uint64_t invalid_index = std::numeric_limits<uint64_t>::max();

    /**
     * @brief Create a queue, or open an existing shared-memory one with the same geometry
     * @param size Capacity, a power of 2.
     * @param shm_name Shared-memory segment name, or nullptr for local memory.
     * @throws std::invalid_argument if size is not a power of 2.
     * @throws std::runtime_error if shared memory fails or the existing segment differs.
     */
    explicit spsc_queue(uint32_t size, const char* shm_name = nullptr)
        : size_(size)
        , mask_(size - 1)
        , own_(shm_name == nullptr)
        , use_shm_(shm_name != nullptr)
    {
        if (!detail::is_power_of_two(size_)) {
            throw std::invalid_argument("size must power of 2");
        }
        if (shm_name) {
            create_shm(shm_name);
        } else {
            auto hdr = std::make_unique<detail::spsc_header>();
            hdr->size = size_;
            hdr->element_size = sizeof(T);
            hdr->magic.store(header_magic, std::memory_order_relaxed);
            hdr->init_state.store(detail::init_state_ready, std::memory_order_relaxed);
            data_ = new T[size_];
            assert(reinterpret_cast<std::uintptr_t>(data_) % alignof(T) == 0);
            hdr_ = hdr.release();
        }
        sync_cursors();
    }

    /**
     * @brief Attach to an existing shared-memory queue, adopting its size
     * @throws std::runtime_error if the segment is missing, not ready or incompatible.
     */
    explicit spsc_queue(const char* shm_name)
        : use_shm_(true)
    {
        attach_shm(shm_name);
        sync_cursors();
    }

    /// Never unlinks a shared segment, see remove_shm().
    ~spsc_queue() noexcept {
        if (!use_shm_) {
            delete[] data_;
            delete hdr_;
        }
    }

    spsc_queue(const spsc_queue&) = delete;
    spsc_queue& operator=(const spsc_queue&) = delete;

    uint32_t size() const noexcept { return size_; }
    bool own_buffer() const noexcept { return own_; }
    bool use_shm() const noexcept { return use_shm_; }
    const char* shm_name() const noexcept { return shm_name_.c_str(); }

    /**
     * @brief Remove the segment's name so the next queue created with it starts fresh.
     * Open mappings, including this one, stay valid.
     * @return false for a local queue or on failure. Always true for shm on Windows.
     */
    [[nodiscard]] bool remove_shm() const noexcept {
        return use_shm_ && slick::shm::shared_memory::remove(shm_name_.c_str());
    }

    /**
     * @brief Producer: reserve n items without waiting
     * @return Index of the first item, or invalid_index if the ring lacks room or n is 0 or > size().
     */
    [[nodiscard]] uint64_t try_reserve(uint32_t n = 1) noexcept {
        // n == 0 wraps to UINT32_MAX, so one compare rejects both n == 0 and n > size_.
        if (n - 1 >= size_) [[unlikely]] {
            return invalid_index;
        }
        return reserve_space(n);
    }

    /**
     * @brief Producer: reserve n items, spinning until the consumer frees room
     * @return Index of the first item. Write item i at (*this)[index + i]; a batch may wrap.
     * @throws std::invalid_argument if n is 0. std::runtime_error if n > size().
     */
    [[nodiscard]] uint64_t reserve(uint32_t n = 1) {
        if (n == 0) [[unlikely]] {
            throw std::invalid_argument("required size must be > 0");
        }
        if (n > size_) [[unlikely]] {
            throw std::runtime_error("required size " + std::to_string(n) + " > queue size " + std::to_string(size_));
        }
        uint64_t index;
        while ((index = reserve_space(n)) == invalid_index) {
            if constexpr (Traits::enable_cpu_relax) {
                detail::cpu_pause();
            }
        }
        return index;
    }

    T* operator[](uint64_t index) noexcept { return &data_[index & mask_]; }
    const T* operator[](uint64_t index) const noexcept { return &data_[index & mask_]; }

    /**
     * @brief Producer: make items [index, index + n) visible to the consumer
     *
     * Publish in reservation order. Publishing a later reservation first also exposes the
     * earlier, unwritten one, and publishing that earlier one afterwards is a no-op.
     */
    void publish(uint64_t index, uint32_t n = 1) noexcept {
        const uint64_t end = index + n;
        assert(end <= tail_local_);
        // Never rewind tail: the consumer may already have read past a smaller end.
        if (end > tail_published_) [[likely]] {
            tail_published_ = end;
            hdr_->tail.store(end, std::memory_order_release);
        }
    }

    /**
     * @brief Consumer: next item in FIFO order
     *
     * A consumer that reattaches to a shared-memory queue resumes at the shared head, so an
     * item the previous one still held is delivered again. Call release() before detaching
     * to avoid that.
     *
     * @return The item, valid until the next read call or release(), or nullptr if empty.
     */
    [[nodiscard]] T* read() noexcept {
        release_held();
        if (head_local_ == tail_cache_) {
            tail_cache_ = hdr_->tail.load(std::memory_order_acquire);
            if (head_local_ == tail_cache_) {
                return nullptr;
            }
        }
        return &data_[head_local_++ & mask_];
    }

    /**
     * @brief Consumer: newest item, dropping every older unread one
     *
     * O(1) whatever the backlog: the producer's tail already marks the newest item, so this
     * moves the read cursor there instead of walking the skipped slots.
     *
     * @return The item, valid until the next read call or release(), or nullptr if
     *         nothing was published since the last read.
     */
    [[nodiscard]] T* read_last() noexcept {
        uint64_t dropped;  // unused by this overload; the store is dead once inlined
        return read_last(dropped);
    }

    /**
     * @brief Consumer: read_last() that also reports what it skipped
     * @param dropped Set to the number of unread items older than the returned one, which
     *        are now gone; 0 when nullptr is returned. An item already handed out by an
     *        earlier read is not counted.
     */
    [[nodiscard]] T* read_last(uint64_t& dropped) noexcept {
        const uint64_t tail = hdr_->tail.load(std::memory_order_acquire);
        tail_cache_ = tail;
        if (tail == head_local_) {
            dropped = 0;
            release_held();
            return nullptr;
        }
        dropped = tail - head_local_ - 1;
        return take(tail - 1);
    }

    /**
     * @brief Consumer: item at index, dropping every older unread one
     *
     * Moves the read cursor to index in O(1), so the next read() returns index + 1. index
     * is the value reserve() returned for that item.
     *
     * @return The item, valid until the next read call or release(), or nullptr if index
     *         is not published yet or is behind the read cursor. The cursor stays put when
     *         it returns nullptr, so an unpublished index can be retried.
     */
    [[nodiscard]] T* read_at(uint64_t index) noexcept {
        uint64_t dropped;  // unused by this overload; the store is dead once inlined
        return read_at(index, dropped);
    }

    /**
     * @brief Consumer: read_at() that also reports what it skipped
     * @param dropped Set to the number of unread items older than index, which are now
     *        gone; 0 when nullptr is returned.
     */
    [[nodiscard]] T* read_at(uint64_t index, uint64_t& dropped) noexcept {
        // tail_cache_ was loaded with acquire, so anything below it is already visible.
        if (index >= tail_cache_) {
            tail_cache_ = hdr_->tail.load(std::memory_order_acquire);
        }
        if (index >= tail_cache_ || index < head_local_) [[unlikely]] {
            dropped = 0;
            release_held();
            return nullptr;
        }
        dropped = index - head_local_;
        return take(index);
    }

    /**
     * @brief Consumer: hand the slot returned by the previous read call back
     *
     * No-op when nothing is held. Lets a consumer finish with a pointer without having to
     * call read() again (which would consume an item), and lets it release before going
     * away so a later attacher does not receive the item again.
     */
    void release() noexcept { release_held(); }

    /**
     * @brief Empty the queue
     *
     * Not thread-safe: call it while neither side is in use. A peer attached in another
     * process keeps its old cursors and must reattach.
     */
    void reset() noexcept {
        hdr_->tail.store(0, std::memory_order_release);
        hdr_->head.store(0, std::memory_order_release);
        sync_cursors();
    }

private:
    uint64_t reserve_space(uint32_t n) noexcept {
        const uint64_t end = tail_local_ + n;
        if (end - head_cache_ > size_) {
            head_cache_ = hdr_->head.load(std::memory_order_acquire);
            if (end - head_cache_ > size_) {
                return invalid_index;
            }
        }
        const uint64_t index = tail_local_;
        tail_local_ = end;
        return index;
    }

    void store_head(uint64_t head) noexcept {
        hdr_->head.store(head, std::memory_order_release);
        head_released_ = head;
    }

    /// Hand the slot returned by the previous read back to the producer.
    void release_held() noexcept {
        if (head_released_ != head_local_) {
            store_head(head_local_);
        }
    }

    /// Hand out index: every slot before it goes back to the producer, index stays held.
    T* take(uint64_t index) noexcept {
        head_local_ = index + 1;
        if (head_released_ != index) {
            store_head(index);
        }
        return &data_[index & mask_];
    }

    /// Seed both sides' private cursors from the shared ones. A reattached consumer resumes
    /// at the shared head, so a slot it held when it went away is delivered again.
    void sync_cursors() noexcept {
        tail_local_ = tail_published_ = tail_cache_ = hdr_->tail.load(std::memory_order_acquire);
        head_local_ = head_released_ = head_cache_ = hdr_->head.load(std::memory_order_acquire);
    }

    void map_header(const char* name) {
        shm_name_ = name;
        hdr_ = static_cast<detail::spsc_header*>(shm_.data());
    }

    void create_shm(const char* name) {
        shm_ = detail::create_shm(name, data_offset + sizeof(T) * size_);
        map_header(name);

        uint32_t expected = detail::init_state_uninitialized;
        if (hdr_->init_state.compare_exchange_strong(expected, detail::init_state_initializing,
                                                     std::memory_order_acq_rel)) {
            own_ = true;
            // Only the atomics are placement-new'd. Constructing the whole header would
            // also rewrite init_state, which other creators may be CASing right now.
            new (&hdr_->tail) std::atomic<uint64_t>(0);
            new (&hdr_->head) std::atomic<uint64_t>(0);
            hdr_->size = size_;
            hdr_->element_size = sizeof(T);
            new (&hdr_->magic) std::atomic<uint32_t>(header_magic);
            data_ = reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(hdr_) + data_offset);
            std::uninitialized_default_construct_n(data_, size_);
            hdr_->init_state.store(detail::init_state_ready, std::memory_order_release);
            return;
        }

        own_ = false;
        validate_existing();
        if (hdr_->size != size_) {
            throw std::runtime_error("Shared memory size mismatch. Expected " +
                std::to_string(size_) + " but got " + std::to_string(hdr_->size));
        }
        adopt_data();
    }

    void attach_shm(const char* name) {
        shm_ = detail::open_shm(name);
        map_header(name);
        validate_existing();
        size_ = hdr_->size;
        if (!detail::is_power_of_two(size_)) {
            throw std::runtime_error("Shared memory size must be power of 2. Got " + std::to_string(size_));
        }
        mask_ = size_ - 1;
        adopt_data();
    }

    /// Wait for the creator, then reject a segment of another type or newer layout.
    void validate_existing() const {
        if (!detail::wait_for_ready(hdr_->init_state)) {
            throw std::runtime_error("Timed out waiting for shared memory initialization");
        }
        const uint32_t magic = hdr_->magic.load(std::memory_order_acquire);
        const uint32_t prefix = magic & ~detail::magic_feature_mask;
        if (prefix == detail::queue_magic_prefix) {
            throw std::runtime_error("Shared memory holds a slick::queue (marker " +
                detail::to_hex(magic) + "), not a slick::spsc_queue");
        }
        if (prefix != detail::spsc_magic_prefix) {
            throw std::runtime_error("Shared memory does not carry a slick::spsc_queue layout marker. "
                "Expected " + detail::to_hex(header_magic) + " but got " + detail::to_hex(magic));
        }
        if (magic != header_magic) {
            throw std::runtime_error("Shared memory was created with unknown spsc_queue layout features. "
                "Marker " + detail::to_hex(magic) + " is newer than this build understands (" +
                detail::to_hex(header_magic) + ")");
        }
        if (hdr_->element_size != sizeof(T)) {
            throw std::runtime_error("Shared memory element size mismatch. Expected " +
                std::to_string(sizeof(T)) + " but got " + std::to_string(hdr_->element_size));
        }
    }

    void adopt_data() {
        const std::size_t need = data_offset + sizeof(T) * static_cast<std::size_t>(size_);
        if (shm_.size() < need) {
            throw std::runtime_error("Shared memory segment is " + std::to_string(shm_.size()) +
                " bytes but its header describes " + std::to_string(need));
        }
        data_ = reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(hdr_) + data_offset);
        assert(reinterpret_cast<std::uintptr_t>(data_) % alignof(T) == 0);
    }

    // Read-only after construction, read by both sides.
    T* data_ = nullptr;
    detail::spsc_header* hdr_ = nullptr;
    uint32_t size_ = 0;
    uint32_t mask_ = 0;
    bool own_ = false;
    bool use_shm_ = false;

    // A local queue's producer and consumer threads share this object, so each side's
    // private cursors get a line of their own.
    alignas(detail::cacheline_size) uint64_t tail_local_ = 0;  // producer: next index to reserve
    uint64_t head_cache_ = 0;                                  // producer: head as last seen
    uint64_t tail_published_ = 0;                              // producer: last tail stored

    alignas(detail::cacheline_size) uint64_t head_local_ = 0;  // consumer: next index to read
    uint64_t tail_cache_ = 0;                                  // consumer: tail as last seen
    uint64_t head_released_ = 0;                               // consumer: last head stored

    // Cold: never touched after construction.
    slick::shm::shared_memory shm_;
    std::string shm_name_;
};

}  // namespace slick
