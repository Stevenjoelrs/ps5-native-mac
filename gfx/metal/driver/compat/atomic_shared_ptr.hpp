// Metal driver build (item GX-CP-DRIVER-WIRE): std::atomic<std::shared_ptr<T>> for standard libraries that do not
// ship it. AnyPS5's driver headers hold devices and recipes in std::atomic<std::shared_ptr<...>> (C++20, P0718:
// DeviceAccess.hpp, DispatchCache.hpp, DrawCache.hpp); libc++ (Apple's and zig's) does not implement it yet
// (__cpp_lib_atomic_shared_ptr undefined), libstdc++ does. The driver build force-includes this header (-include);
// with a library that has the specialization it is empty.
//
// The specialization is built on the shared_ptr atomic access free functions (std::atomic_load_explicit & co.,
// [util.smartptr.shared.atomic]), which libc++ implements with a striped spin-lock pool: the same guarantees the
// standard gives std::atomic<shared_ptr> (every operation atomic, the given memory order honoured or strengthened),
// not lock-free (is_lock_free() is false, as in libstdc++). Only the members AnyPS5 uses plus the usual siblings are
// provided; a missing member is a compile error, never a silent fallback.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_DRIVER_COMPAT_ATOMIC_SHARED_PTR_HPP
#define ANYPS5_GFX_DRIVER_COMPAT_ATOMIC_SHARED_PTR_HPP

#include <atomic>
#include <memory>

#if !defined(__cpp_lib_atomic_shared_ptr)
#define ANYPS5_GFX_ATOMIC_SHARED_PTR_COMPAT 1

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace std {

template <class T>
struct atomic<shared_ptr<T>> {
    using value_type = shared_ptr<T>;
    static constexpr bool is_always_lock_free = false;

    constexpr atomic() noexcept = default;
    atomic(value_type desired) noexcept : value(std::move(desired)) {}
    atomic(const atomic&) = delete;
    atomic& operator=(const atomic&) = delete;

    bool is_lock_free() const noexcept { return false; }
    void store(value_type desired, memory_order order = memory_order_seq_cst) noexcept { std::atomic_store_explicit(&value, std::move(desired), order); }
    value_type load(memory_order order = memory_order_seq_cst) const noexcept { return std::atomic_load_explicit(&value, order); }
    operator value_type() const noexcept { return load(); }
    void operator=(value_type desired) noexcept { store(std::move(desired)); }
    value_type exchange(value_type desired, memory_order order = memory_order_seq_cst) noexcept { return std::atomic_exchange_explicit(&value, std::move(desired), order); }
    bool compare_exchange_strong(value_type& expected, value_type desired, memory_order success, memory_order failure) noexcept {
        return std::atomic_compare_exchange_strong_explicit(&value, &expected, std::move(desired), success, failure);
    }
    bool compare_exchange_strong(value_type& expected, value_type desired, memory_order order = memory_order_seq_cst) noexcept {
        return compare_exchange_strong(expected, std::move(desired), order, order == memory_order_acq_rel ? memory_order_acquire : order == memory_order_release ? memory_order_relaxed : order);
    }
    bool compare_exchange_weak(value_type& expected, value_type desired, memory_order success, memory_order failure) noexcept {
        return std::atomic_compare_exchange_weak_explicit(&value, &expected, std::move(desired), success, failure);
    }
    bool compare_exchange_weak(value_type& expected, value_type desired, memory_order order = memory_order_seq_cst) noexcept {
        return compare_exchange_weak(expected, std::move(desired), order, order == memory_order_acq_rel ? memory_order_acquire : order == memory_order_release ? memory_order_relaxed : order);
    }

private:
    value_type value;
};

}  // namespace std

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif  // !__cpp_lib_atomic_shared_ptr
#endif
