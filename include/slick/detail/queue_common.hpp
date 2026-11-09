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

// Helpers shared by slick::queue and slick::spsc_queue.

// Prevent Windows min/max macros from conflicting with std::numeric_limits
// This must be defined BEFORE any Windows headers (including those from slick-shm)
#if defined(_MSC_VER) || defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <slick/shm/shared_memory.hpp>

// Undef Windows min/max macros that slick-shm may have pulled in
#if defined(_WIN32) || defined(_MSC_VER)
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
#include <immintrin.h>
#endif

namespace slick::detail {

// Deliberately not std::hardware_destructive_interference_size. Its value tracks -mtune
// and -mcpu, so two translation units built with different flags would disagree about
// alignof(SlickQueue<T>) and its member offsets - an ODR violation in a header-only
// library, where every consumer compiles this fresh with whatever flags it uses. That is
// exactly what GCC's -Winterference-size reports, and its advice is to define the
// constant yourself; a warning raised in a header is also the consumer's problem, not
// only ours, so suppressing it rather than fixing it would push it downstream into
// builds that may use -Werror.
//
// This is a local-padding constant, not part of the shared-memory contract: each queue's
// header layout fixes that independently, so the value may differ per platform without
// breaking a segment shared between them.
#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr std::size_t cacheline_size = 128;  // Apple silicon reports 128
#else
inline constexpr std::size_t cacheline_size = 64;
#endif

constexpr bool is_power_of_two(uint32_t value) noexcept {
    return value != 0 && ((value & (value - 1)) == 0);
}

/// One spin-wait hint: pause on x86, yield on ARM, a thread yield elsewhere.
inline void cpu_pause() noexcept {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
    _mm_pause();
#elif defined(__i386__) || defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

inline std::string to_hex(uint32_t value) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out("0x00000000");
    for (int i = 0; i < 8; ++i) {
        out[9 - i] = digits[(value >> (i * 4)) & 0xF];
    }
    return out;
}

// Header fields every slick segment keeps at the same offset, so an attacher of one queue
// type recognises a segment of another by its marker instead of timing out on it.
inline constexpr std::size_t header_magic_offset = 24;
inline constexpr std::size_t init_state_offset = 48;

// Marker: three ASCII bytes, then a digit whose low nibble carries feature bits.
inline constexpr uint32_t magic_feature_mask = 0x0000000Fu;
inline constexpr uint32_t queue_magic_prefix = 0x534C5130;  // 'SLQ0', slick::queue
inline constexpr uint32_t spsc_magic_prefix = 0x534C5330;   // 'SLS0', slick::spsc_queue

// Init protocol: the creator CASes init_state from uninitialized to initializing, writes
// the header, then stores ready (release). Attachers wait for ready (acquire).
inline constexpr uint32_t init_state_uninitialized = 0;
inline constexpr uint32_t init_state_initializing = 2;
inline constexpr uint32_t init_state_ready = 3;

/// Poll init_state for up to ~2s. accept_other(state, elapsed_ms) may accept a state other
/// than ready, which slick::queue uses to recognise pre-v1.4.0 segments.
template <typename AcceptOther>
bool wait_for_ready(const std::atomic<uint32_t>& init_state, AcceptOther&& accept_other) noexcept {
    constexpr int kMaxWaitMs = 2000;
    for (int ms = 0; ms < kMaxWaitMs; ++ms) {
        const uint32_t state = init_state.load(std::memory_order_acquire);
        if (state == init_state_ready || accept_other(state, ms)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

inline bool wait_for_ready(const std::atomic<uint32_t>& init_state) noexcept {
    return wait_for_ready(init_state, [](uint32_t, int) noexcept { return false; });
}

/// Throw std::runtime_error if the segment opened but has no mapping.
inline void check_mapped(const slick::shm::shared_memory& shm) {
    if (!shm.data()) {
        throw std::runtime_error("Failed to map shared memory");
    }
}

inline slick::shm::shared_memory create_shm(const char* name, std::size_t bytes) {
    try {
        slick::shm::shared_memory shm(name, bytes, slick::shm::open_or_create,
                                      slick::shm::access_mode::read_write);
        check_mapped(shm);
        return shm;
    } catch (const slick::shm::shared_memory_error& e) {
        throw std::runtime_error(std::string("Failed to create/open shared memory: ") + e.what());
    }
}

inline slick::shm::shared_memory open_shm(const char* name) {
    try {
        slick::shm::shared_memory shm(name, slick::shm::open_existing,
                                      slick::shm::access_mode::read_write);
        check_mapped(shm);
        return shm;
    } catch (const slick::shm::shared_memory_error& e) {
        throw std::runtime_error(std::string("Failed to open shared memory: ") + e.what());
    }
}

}  // namespace slick::detail
