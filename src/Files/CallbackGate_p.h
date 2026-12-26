#pragma once
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace iiSocietyHelper::detail {
// The QObject and counter live on the same thread. Each direct notification
// has a separate boundary, so failure of one phase cannot skip its terminal
// signal. False means that the subscriber released the owner during delivery.
struct Notification final {
    quint64 failures = 0;

    template<class Publish> bool operator()(QObject *owner, Publish &&publish) noexcept {
        const QPointer<QObject> guard(owner);
        try { std::forward<Publish>(publish)(); }
        catch (...) { if (guard) ++failures; }
        return !guard.isNull();
    }
};

// Serializes posting against owner destruction. Queued callbacks also check
// the gate on the owner's thread before accessing any owner state.
class CallbackGate final : public std::enable_shared_from_this<CallbackGate> {
public:
    explicit CallbackGate(QObject *owner) : owner_(owner) {}
    void close() { std::lock_guard lock(mutex_); owner_ = nullptr; }
    // The submitting worker may need to release an acknowledgement barrier
    // immediately if the owner closed or Qt rejected the queued operation.
    template<class F> bool post(F &&callback) noexcept {
        try {
            auto gate = shared_from_this();
            auto deliver = [gate, callback = std::forward<F>(callback)]() mutable {
                { std::lock_guard guard(gate->mutex_); if (!gate->owner_) return; }
                try { callback(); }
                catch (...) { gate->failures_.fetch_add(1, std::memory_order_relaxed); }
            };
            std::lock_guard lock(mutex_);
            return owner_ && QMetaObject::invokeMethod(owner_, std::move(deliver), Qt::QueuedConnection);
        } catch (...) {
            failures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    [[nodiscard]] quint64 failureCount() const noexcept { return failures_.load(std::memory_order_relaxed); }
private:
    std::atomic<quint64> failures_{0};
    std::mutex mutex_;
    QObject *owner_;
};
}
