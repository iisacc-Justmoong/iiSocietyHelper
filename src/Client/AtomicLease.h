#pragma once

#include <atomic>
#include <memory>
#include <utility>

namespace iiSocietyHelper::detail {

// A lease slot is caller-owned storage. Every concurrent access to the same
// slot must use these operations; the returned shared pointer keeps the
// resource alive even after another thread retires it from the slot.
// The C++23 shared_ptr atomic operations are used because some supported
// standard libraries do not yet implement atomic<shared_ptr<T>>.

/// Acquire a sequentially consistent snapshot without changing the slot.
/// The slot and its synchronization lifetime are owned by the caller.
template <typename T>
[[nodiscard]] std::shared_ptr<T> loadAtomicLease(const std::shared_ptr<T> &slot) noexcept {
    return std::atomic_load_explicit(&slot, std::memory_order_seq_cst);
}

/// Publish a lease; existing snapshots continue to own the previous resource.
/// Concurrent readers and the retiring thread must use the same atomic API.
template <typename T>
void storeAtomicLease(std::shared_ptr<T> &slot, std::shared_ptr<T> value) noexcept {
    std::atomic_store_explicit(&slot, std::move(value), std::memory_order_seq_cst);
}

/// Atomically empty the slot and transfer its previous lease to the caller.
/// Destroying that lease does not invalidate snapshots held by other threads.
template <typename T>
[[nodiscard]] std::shared_ptr<T> takeAtomicLease(std::shared_ptr<T> &slot) noexcept {
    return std::atomic_exchange_explicit(&slot, std::shared_ptr<T>{}, std::memory_order_seq_cst);
}

} // namespace iiSocietyHelper::detail
