#pragma once

#include "iiSocietyHelper.h"

// Header capability for applications also built against earlier installed SDKs.
#define IISOCIETYHELPER_DELIVERY_CHANGE_HINTS 1

class QThread;

namespace iiSocietyHelper {

// Durable per-user outbox and daemon inbox. One object/SQL connection per thread.
// Senders enqueue; the Society daemon accepts; readers explicitly acknowledge.
class IISOCIETYHELPER_EXPORT DeliveryStore final {
public:
    DeliveryStore();
    ~DeliveryStore();
    DeliveryStore(const DeliveryStore &) = delete;
    DeliveryStore &operator=(const DeliveryStore &) = delete;

    [[nodiscard]] bool open(const QString &observationDirectory, QString *error = nullptr);
    void close();
    [[nodiscard]] bool isOpen() const;
    // Transfer only when no query is active, from the connection's thread.
    [[nodiscard]] bool moveToThread(QThread *thread);
    void swap(DeliveryStore &other) noexcept;
    [[nodiscard]] QString errorString() const;
    [[nodiscard]] QString enqueue(const Peer &sender, const QString &topic, const QVariantMap &payload);
    // Atomic outbox -> inbox move; a successful retry cannot create duplicate receipts.
    [[nodiscard]] int receivePending(int limit = 128);
    [[nodiscard]] qint64 pendingCount() const;
    // Advisory only. Consume before a scheduled read, never instead of an
    // initial/final drain, recovery deadline or a continuation. The first
    // call and an unavailable notifier both request a real read.
    [[nodiscard]] bool takeOutboxChangeHint();
    [[nodiscard]] bool takeInboxChangeHint();
    [[nodiscard]] QVariantList readAfter(qint64 sequence, int limit = 128) const;
    struct InboxPage {
        QVariantList messages;
        QVariantMap snapshot;
    };
    // One validated, consistent WAL read. On error neither result is published.
    [[nodiscard]] InboxPage readInboxPage(qint64 sequence, int limit = 128) const;
    [[nodiscard]] bool acknowledge(const QString &consumer, qint64 sequence);
    [[nodiscard]] qint64 acknowledged(const QString &consumer) const;
    [[nodiscard]] bool setDaemonSnapshot(const QVariantMap &snapshot);
    [[nodiscard]] QVariantMap daemonSnapshot() const;

private:
    class Private;
    std::unique_ptr<Private> d;
};
}
