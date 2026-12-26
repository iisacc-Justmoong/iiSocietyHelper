#pragma once
#include <iiAccountManager/SessionStore.h>
#include <QPointer>
#include <memory>
#include <utility>

namespace iiSocietyHelper::detail {
using SessionAdapter = iisacc::accounts::SessionStore;

// SessionStore callbacks are serialized on the owner thread. The first
// callback consumes the continuation, even when a provider subsequently
// throws or reports the same operation again. A missing provider is never
// treated as an absent record, which would authorize creating a new key.
template<class Start>
void requestSession(QPointer<SessionAdapter> adapter, Start start, SessionAdapter::Completion completion) {
    const auto pending = std::make_shared<SessionAdapter::Completion>(std::move(completion));
    const auto retired = std::make_shared<QMetaObject::Connection>();
    const auto reply = [pending, retired](SessionAdapter::Result result) {
        auto deliver = std::exchange(*pending, {});
        if (!deliver) return;
        QObject::disconnect(*retired);
        try { deliver(std::move(result)); }
        catch (...) {
            // The result has already been consumed. In particular, the
            // QObject::destroyed fallback must never propagate an exception.
        }
    };
    try {
        if (adapter) {
            // QObject drops outstanding queued calls during destruction.
            // Release the owner's file lock even if no reply can now arrive.
            *retired = QObject::connect(adapter, &QObject::destroyed, [reply] {
                reply({SessionAdapter::Error::Unavailable, {}});
            });
            start(*adapter, reply);
            return;
        }
    } catch (...) { /* Declined before handoff or threw after completing. */ }
    reply({SessionAdapter::Error::Unavailable, {}});
}

} // namespace iiSocietyHelper::detail
