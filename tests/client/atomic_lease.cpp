#include "../../src/Client/AtomicLease.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <cassert>
#include <future>
#include <memory>
#include <thread>
#include <vector>

namespace {
using iiSocietyHelper::detail::loadAtomicLease;
using iiSocietyHelper::detail::storeAtomicLease;
using iiSocietyHelper::detail::takeAtomicLease;

// The counter outlives all leases and makes destruction observable without
// giving a lease owner access to the slot or its execution order.
struct Resource {
    Resource(int value, std::atomic<int> &destroyed) : value(value), destroyed(destroyed) {}
    ~Resource() { destroyed.fetch_add(1); }
    const int value;
    std::atomic<int> &destroyed;
};

void retiredResourceRemainsAliveForReader() {
    std::atomic<int> destroyed{0};
    std::shared_ptr<Resource> slot;
    storeAtomicLease(slot, std::make_shared<Resource>(7, destroyed));

    std::promise<void> acquired;
    auto acquiredFuture = acquired.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    std::thread reader([&] {
        auto lease = loadAtomicLease(slot);
        assert(lease && lease->value == 7);
        acquired.set_value();
        releaseFuture.wait();
        assert(lease->value == 7);
    });

    acquiredFuture.wait();
    auto retired = takeAtomicLease(slot);
    assert(retired && retired->value == 7);
    assert(!loadAtomicLease(slot));
    retired.reset();
    assert(destroyed.load() == 0);
    release.set_value();
    reader.join();
    assert(destroyed.load() == 1);
}

void replacementPreservesExistingSnapshot() {
    std::atomic<int> destroyed{0};
    std::shared_ptr<Resource> slot;
    storeAtomicLease(slot, std::make_shared<Resource>(1, destroyed));
    auto previous = loadAtomicLease(slot);
    storeAtomicLease(slot, std::make_shared<Resource>(2, destroyed));
    assert(previous && previous->value == 1);
    assert(loadAtomicLease(slot)->value == 2);
    previous.reset();
    assert(destroyed.load() == 1);
    auto current = takeAtomicLease(slot);
    assert(current && current->value == 2);
    current.reset();
    assert(destroyed.load() == 2);
}

void concurrentSnapshotsKeepValidResources() {
    constexpr int count = 2000;
    std::atomic<int> destroyed{0};
    std::shared_ptr<Resource> slot;
    std::atomic<bool> start{false};
    std::vector<std::thread> readers;
    for (int reader = 0; reader < 4; ++reader) {
        readers.emplace_back([&] {
            while (!start.load()) std::this_thread::yield();
            for (int index = 0; index < count; ++index) {
                auto lease = loadAtomicLease(slot);
                if (lease) assert(lease->value >= 0 && lease->value < count);
            }
        });
    }
    start.store(true);
    for (int value = 0; value < count; ++value)
        storeAtomicLease(slot, std::make_shared<Resource>(value, destroyed));
    for (auto &reader : readers) reader.join();
    auto last = takeAtomicLease(slot);
    last.reset();
    assert(destroyed.load() == count);
}
} // namespace

int main() {
    retiredResourceRemainsAliveForReader();
    replacementPreservesExistingSnapshot();
    concurrentSnapshotsKeepValidResources();
}
