#include "../Core/Diagnostic.h"
#include "../Storage/SessionRequest.h"
#include <iiAccountManager/BoundedReply.h>
#include <iiAccountManager/GraphQL.h>
#include <iiSocietyHelper/AccountSession.h>
#include <iiSocietyHelper/DeviceInfo.h>
#include <iiSocietyHelper/GroupSessionStore.h>
#include <iiSocietyHelper/PairingCredentials.h>
#include <iiAccountManager/SessionStore.h>
#include <QCoreApplication>
#include <QTimer>
#include <QNetworkCookie>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QJsonDocument>
#include <QHostAddress>
#include <QRegularExpression>
#include <QHash>
#include <QCryptographicHash>
#include <QThread>
#include <iiWebServer.h>

using iisacc::accounts::AccountManager;
using iiSocietyHelper::detail::requestSession;

namespace {
// Notifications run synchronously on the account thread. A failing observer
// consumes only its delivery. Return the lifetime separately so callers can
// finish the transition without touching an owner released by a receiver.
bool notifySessionObserver(AccountSession *owner, void (AccountSession::*signal)()) noexcept {
    if (!owner) return false;
    const QPointer<AccountSession> guard(owner);
    try { (owner->*signal)(); }
    catch (...) { /* Do not call the failed observer again or log on its behalf. */ }
    return !guard.isNull();
}

// Account discovery is deliberately bounded: an outage must not create a
// request storm, while changes to the managed relay eventually reach peers.
constexpr int ManagedRelayRetryMs = 60 * 1000;
constexpr int ManagedRelayRefreshMs = 15 * 60 * 1000;
// The timer owns this registry so the public AccountSession object keeps its
// existing layout. Owners borrow the session and must stay on its Qt thread.
class ManagedRelayDiscoveryOwners final : public QObject {
public:
    explicit ManagedRelayDiscoveryOwners(QObject *parent) : QObject(parent) {
        setObjectName(QStringLiteral("AccountSession.managedRelayDiscoveryOwners"));
    }
    bool legacy = false;
    QHash<QObject *, QMetaObject::Connection> owners;
};
ManagedRelayDiscoveryOwners *managedRelayOwners(QTimer &timer) {
    return dynamic_cast<ManagedRelayDiscoveryOwners *>(timer.findChild<QObject *>(
        QStringLiteral("AccountSession.managedRelayDiscoveryOwners"), Qt::FindDirectChildrenOnly));
}
}

AccountSession::AccountSession(QObject *parent)
    : AccountSession(QUrl(qEnvironmentVariable("SOCIETY_ACCOUNT_URL", "https://iisacc.com")), parent) {
#ifndef SOCIETY_DISABLE_SESSION_RESTORE
    if (qEnvironmentVariableIntValue("SOCIETY_DISABLE_SESSION_RESTORE") == 1) return;
    initializePersistence(GroupSessionStore::create(this));
#endif
}

AccountSession::AccountSession(const QUrl &serviceUrl, QObject *parent)
    : QObject(parent), m_manager(serviceUrl, &m_network) {
    m_manager.setDeviceInfo(societyAccountDevice(m_manager.deviceInfo()));
    m_manager.setContainerDriveSyncEnabled(true);
    m_pairingExpiry.setSingleShot(true);
    connect(&m_pairingExpiry, &QTimer::timeout, this, [this] {
        if (validPairingCredentials(m_pairingCredentials)) { schedulePairingExpiry(); return; }
        m_pairingCredentials = {}; m_pairingRequestBlocked = false;
        const QPointer<AccountSession> guard(this);
        persistPairingState();
        if (notifySessionObserver(guard, &AccountSession::pairingCredentialsChanged)
            && signedIn() && !m_pairingSessionEnding)
            notifySessionObserver(this, &AccountSession::pairingCredentialsRequired);
    });
    m_managedRelayDiscoveryTimer.setParent(this);
    m_managedRelayDiscoveryTimer.setObjectName(QStringLiteral("AccountSession.managedRelayDiscovery"));
    m_managedRelayDiscoveryTimer.setSingleShot(true);
    new ManagedRelayDiscoveryOwners(&m_managedRelayDiscoveryTimer);
    connect(&m_managedRelayDiscoveryTimer, &QTimer::timeout, this, [this] {
        if (!m_managedRelayDiscoveryEnabled || !signedIn() || m_pairingSessionEnding) return;
        if (!m_verifiedThisRun) {
            m_managedRelayVerificationRequested = false;
            verifyManagedRelaySession();
            return;
        }
        m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate();
        m_pairingRequestBlocked = false;
        // Keep a retry scheduled even if the account is temporarily busy or
        // cannot create a request; successful responses replace this interval.
        m_managedRelayDiscoveryTimer.start(ManagedRelayRetryMs);
        requestPairingCredentials();
    });
    const auto announce = [this] { notifySessionObserver(this, &AccountSession::changed); };
    const auto loadingChanged = [this] {
        retryPendingPairing();
        if (notifySessionObserver(this, &AccountSession::changed) && !busy())
            QTimer::singleShot(0, this, &AccountSession::verifyManagedRelaySession);
    };
    connect(m_manager.account(), &iisacc::accounts::Account::changed, this, announce);
    connect(&m_manager, &AccountManager::loadingChanged, this, loadingChanged);
    connect(&m_manager, &AccountManager::errorChanged, this, announce);
    connect(&m_manager, &AccountManager::authenticatedChanged, this, [this] {
        if (signedIn()) m_pairingSessionEnding = false;
        else {
            m_serverConfiguration = {};
            m_hostConnection = {};
            m_verifiedThisRun = false; m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate();
            m_managedRelayVerificationRequested = false;
            m_managedRelayDiscoveryTimer.stop();
            ++m_pairingRevision; m_pairingLoadedSession.clear(); m_pairingLoading = false; m_pairingRequestPending = false; m_rememberedPeers = {};
            const QPointer<AccountSession> guard(this);
            clearPairingCredentials();
            if (!guard) return;
        }
        if (notifySessionObserver(this, &AccountSession::changed) && signedIn())
            QTimer::singleShot(0, this, &AccountSession::verifyManagedRelaySession);
    });
    connect(&m_manager, &AccountManager::loginSessionChanged, this, announce);
    connect(&m_manager, &AccountManager::loginChallengeChanged, this, announce);
    connect(&m_manager, &AccountManager::sessionEnding, this, &AccountSession::discardPairingState);
    connect(&m_manager, &AccountManager::sessionEnding, this, [this] {
        notifySessionObserver(this, &AccountSession::sessionEnding);
    });
    connect(&m_manager, &AccountManager::restoringSessionChanged, this, loadingChanged);
    connect(&m_manager, &AccountManager::sessionStorageErrorChanged, this, announce);
    connect(&m_manager, &AccountManager::sessionVerified, this, [this] {
        m_verifiedThisRun = true; m_managedRelayVerificationRequested = false; m_pairingRequestBlocked = false;
        if (m_managedRelayDiscoveryEnabled && m_managedRelayDiscoveryChecked) {
            // A restored account can fetch a new proof before this verification
            // finishes. Keep its remaining refresh interval only when it still
            // belongs to the now-verified session and is recent.
            const auto age = m_managedRelayDiscoveryAge.isValid() ? m_managedRelayDiscoveryAge.elapsed() : -1;
            if (age >= 0 && age < ManagedRelayRefreshMs && m_pairingCredentials.value("version").toInt() == 2
                && !m_pairingCredentials.value("relayEndpoint").toString().trimmed().isEmpty()
                && validPairingCredentials(m_pairingCredentials))
                m_managedRelayDiscoveryTimer.start(int(ManagedRelayRefreshMs - age));
            else { m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate(); }
        }
        if (m_managedRelayDiscoveryEnabled && !m_managedRelayDiscoveryTimer.isActive())
            m_managedRelayDiscoveryTimer.start(ManagedRelayRetryMs);
        const QPointer<AccountSession> guard(this);
        const auto binding = m_manager.sessionBinding();
        persistPairingState();
        if (!guard || !m_manager.matchesSessionBinding(binding)) return;
        if (notifySessionObserver(this, &AccountSession::pairingCredentialsRequired)
            && m_managedRelayDiscoveryEnabled && m_manager.matchesSessionBinding(binding))
            requestPairingCredentials();
    });
    connect(&m_manager, &AccountManager::loaded, this, [this] {
        if (signedIn() && !notifySessionObserver(this, &AccountSession::pairingCredentialsRequired)) return;
        QTimer::singleShot(0, this, &AccountSession::verifyManagedRelaySession);
    });
    connect(this, &AccountSession::changed, this, [this] {
        notifySessionObserver(this, &AccountSession::rememberedDevicesChanged);
    });
    connect(this, &AccountSession::changed, this, [this] {
        if (!signedIn() || m_pairingSessionEnding) return;
        const QPointer<AccountSession> guard(this);
        if (!m_pairingCredentials.isEmpty() && !m_manager.acceptsSessionCredential(m_pairingCredentials.toVariantMap()))
            clearPairingCredentials();
        if (guard) restorePairingState();
    });
}

AccountSession::AccountSession(const QUrl &serviceUrl, iisacc::accounts::SessionStore *store, QObject *parent)
    : AccountSession(serviceUrl, parent) { initializePersistence(store); }

void AccountSession::initializePersistence(iisacc::accounts::SessionStore *store) {
    if (!store || !m_manager.setSessionStore(store)) return;
    m_stateStore = store;
    QTimer::singleShot(0, this, &AccountSession::restoreCachedAccount);
}
void AccountSession::restoreCachedAccount() {
    if (!m_stateStore || busy() || signedIn()) return;
    const auto revision = m_pairingRevision;
    const QPointer<AccountSession> guard(this);
    // Only the SDK interprets this legacy account record. New account snapshots
    // are owned by the SDK in a separate record of the same encrypted group store.
    requestSession(m_stateStore, [key = pairingStateKey()](auto &store, auto done) {
        store.read(key, std::move(done));
    }, [guard, revision](iisacc::accounts::SessionStore::Result result) {
        if (!guard || revision != guard->m_pairingRevision || guard->busy() || guard->signedIn()) return;
        if (result.error == iisacc::accounts::SessionStore::Error::None
            && guard->m_manager.restoreSessionFromCache(result.data)) return;
        if (guard && revision == guard->m_pairingRevision && !guard->busy() && !guard->signedIn())
            guard->m_manager.restoreSession();
    });
}
QString AccountSession::pairingStateKey() const {
    const auto origin = m_manager.serviceUrl().adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::RemoveUserInfo).toEncoded();
    return "pairing-v1-" + QString::fromLatin1(QCryptographicHash::hash(origin + '\n'
        + m_manager.deviceInfo().value("id").toString().toUtf8(), QCryptographicHash::Sha256).toHex());
}
bool AccountSession::validPairingCredentials(const QJsonObject &proof) const {
    const auto expiry = QDateTime::fromString(proof.value("expiresAt").toString(), Qt::ISODate);
    const auto refresh = QDateTime::fromString(proof.value("refreshAt").toString(), Qt::ISODate);
    return SocietyPairingCredentials::valid(proof, QDateTime::currentDateTimeUtc())
        && m_manager.acceptsSessionCredential(proof.toVariantMap()) && refresh.isValid() && refresh <= expiry;
}
void AccountSession::schedulePairingExpiry() {
    m_pairingExpiry.stop();
    if (!validPairingCredentials(m_pairingCredentials)) return;
    const auto expiry = QDateTime::fromString(m_pairingCredentials.value("expiresAt").toString(), Qt::ISODate);
    m_pairingExpiry.start(int(qBound(qint64(1), QDateTime::currentDateTimeUtc().msecsTo(expiry), qint64(2147483647))));
}
void AccountSession::retryPendingPairing() {
    if (!m_pairingRequestPending || !signedIn() || busy() || m_pairingLoading || m_pairingSessionEnding) return;
    m_pairingRequestPending = false;
    QTimer::singleShot(0, this, &AccountSession::requestPairingCredentials);
}
void AccountSession::verifyManagedRelaySession() {
    if (!m_managedRelayDiscoveryEnabled || m_verifiedThisRun || !signedIn() || m_pairingSessionEnding
        || busy() || m_pairingReply || m_managedRelayVerificationRequested) return;
    // AccountManager owns the secure cookie and treats transient network
    // failures separately from a revoked session. Keep the existing LAN proof
    // while a single bounded retry waits for online verification.
    m_managedRelayVerificationRequested = true;
    m_managedRelayDiscoveryTimer.start(ManagedRelayRetryMs);
    m_manager.refresh();
}
void AccountSession::restorePairingState() {
    if (!m_stateStore || !signedIn() || m_pairingSessionEnding || m_pairingRestoreRetryAt > QDateTime::currentDateTimeUtc()) return;
    const auto session = m_manager.loginSession().value("id").toString();
    if (m_pairingLoadedSession == session) return;
    m_pairingLoadedSession = session; m_pairingLoading = true;
    const auto revision = ++m_pairingRevision;
    const QPointer<AccountSession> guard(this);
    requestSession(m_stateStore, [key = pairingStateKey()](auto &store, auto done) {
        store.read(key, std::move(done));
    }, [guard, session, revision](iisacc::accounts::SessionStore::Result result) {
        if (!guard || revision != guard->m_pairingRevision || !guard->signedIn()
            || guard->m_manager.loginSession().value("id").toString() != session) return;
        auto *self = guard.data();
        if (result.error == iisacc::accounts::SessionStore::Error::Unavailable) {
            self->m_pairingLoadedSession.clear(); self->m_pairingLoading = true;
            self->m_pairingRestoreRetryAt = QDateTime::currentDateTimeUtc().addSecs(30);
            self->m_pairingStorageError = tr("Saved pairing information could not be read. Unlock this device and try again.");
            QTimer::singleShot(30050, self, &AccountSession::restorePairingState);
            notifySessionObserver(self, &AccountSession::changed);
            return;
        }
        self->m_pairingLoading = false; self->m_pairingRestoreRetryAt = {};
        const auto record = QJsonDocument::fromJson(result.data).object();
        const auto proof = record.value("credentials").toObject();
        auto binding = record.value("binding").toObject().toVariantMap();
        if (record.value("schemaVersion").toInt() < 3) {
            for (const auto* field : {"origin", "subject", "userId", "deviceId"}) binding.insert(field, record.value(field).toVariant());
            binding.insert("sessionId", proof.value("sessionId").toVariant());
        }
        const bool valid = result.error == iisacc::accounts::SessionStore::Error::None
            && record.value("schemaVersion").toInt() >= 1 && record.value("schemaVersion").toInt() <= 3
            && self->m_manager.matchesSessionBinding(binding);
        if (valid) {
            self->m_automaticPairingEnabled = record.value("automaticEnabled").toBool(true);
            self->m_serverConfiguration = record.value("server").toObject();
            self->m_hostConnection = record.value("hostConnection").toObject();
            self->m_rememberedPeers = record.value("peers").toArray();
            if (self->m_rememberedPeers.size() > 128) self->m_rememberedPeers = {};
            if (self->validPairingCredentials(proof)) self->m_pairingCredentials = proof;
            self->m_pairingRequestBlocked = !self->m_verifiedThisRun
                && (record.value("requestBlocked").toBool() || record.value("pairingFailures").toInt() > 0);
            self->schedulePairingExpiry();
        }
        self->m_pairingStorageError.clear();
        const auto current = [&] {
            return guard && !guard->m_pairingSessionEnding && guard->signedIn()
                && guard->m_manager.loginSession().value("id").toString() == session;
        };
        if (valid && record.value("schemaVersion").toInt() < 3) self->persistPairingState();
        if (!current()) return;
        self->retryPendingPairing();
        if (!notifySessionObserver(self, &AccountSession::pairingStateRestored) || !current()) return;
        if (notifySessionObserver(self, &AccountSession::pairingCredentialsChanged) && current())
            notifySessionObserver(self, &AccountSession::changed);
    });
}
void AccountSession::persistPairingState() {
    if (!m_stateStore || !signedIn() || m_pairingLoading || m_pairingSessionEnding) return;
    const QJsonObject record{{"schemaVersion", 3}, {"binding", QJsonObject::fromVariantMap(m_manager.sessionBinding())},
        {"credentials", m_pairingCredentials}, {"automaticEnabled", m_automaticPairingEnabled},
        {"peers", m_rememberedPeers}, {"requestBlocked", m_pairingRequestBlocked}, {"server", m_serverConfiguration},
        {"hostConnection", m_hostConnection}};
    const auto revision = ++m_pairingRevision;
    const QPointer<AccountSession> guard(this);
    requestSession(m_stateStore, [key = pairingStateKey(), &record](auto &store, auto done) {
        store.write(key, QJsonDocument(record).toJson(QJsonDocument::Compact), std::move(done));
    }, [guard, revision](iisacc::accounts::SessionStore::Result result) {
        if (!guard || revision != guard->m_pairingRevision) return;
        guard->m_pairingStorageError = result.error == iisacc::accounts::SessionStore::Error::None ? QString()
            : tr("Pairing works for this run, but its group-container state could not be saved.");
        notifySessionObserver(guard, &AccountSession::changed);
    });
}
void AccountSession::discardPairingState() {
    m_pairingSessionEnding = true;
    m_managedRelayDiscoveryTimer.stop(); m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate();
    const auto revision = ++m_pairingRevision;
    m_pairingLoadedSession.clear(); m_pairingStorageError.clear(); m_pairingRestoreRetryAt = {};
    m_pairingLoading = false; m_pairingRequestPending = false; m_rememberedPeers = {}; m_automaticPairingEnabled = true;
    m_serverConfiguration = {};
    m_hostConnection = {};
    m_verifiedThisRun = false;
    const QPointer<AccountSession> guard(this);
    clearPairingCredentials();
    if (!guard || revision != m_pairingRevision || !m_pairingSessionEnding || !m_stateStore) return;
    requestSession(m_stateStore, [key = pairingStateKey()](auto &store, auto done) {
        store.remove(key, std::move(done));
    }, [](auto) {});
}
void AccountSession::setAutomaticPairingEnabled(bool enabled) {
    if (m_automaticPairingEnabled == enabled) return;
    m_automaticPairingEnabled = enabled; persistPairingState();
}
bool AccountSession::setServerConfiguration(const QJsonObject &configuration) {
    if (!signedIn() || m_pairingLoading || m_pairingSessionEnding) return false;
    if (m_serverConfiguration == configuration) return true;
    m_serverConfiguration = configuration; persistPairingState(); return true;
}
void AccountSession::rememberPairedDevice(const QString &id, const QString &name, const QString &kind) {
    if (!signedIn() || id.isEmpty() || id.size() > 256) return;
    for (qsizetype index = m_rememberedPeers.size(); index > 0; --index)
        if (m_rememberedPeers.at(index - 1).toObject().value("id").toString() == id) m_rememberedPeers.removeAt(index - 1);
    while (m_rememberedPeers.size() >= 128) m_rememberedPeers.removeAt(0);
    m_rememberedPeers.append(QJsonObject{{"id", id}, {"name", name.left(128)}, {"kind", kind.left(32)},
        {"lastPairedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
    const QPointer<AccountSession> guard(this);
    persistPairingState();
    notifySessionObserver(guard, &AccountSession::rememberedDevicesChanged);
}
QJsonObject AccountSession::savedHostConnection() const {
    const auto drive = m_manager.account()->societyContainerDrive();
    if (!signedIn() || m_hostConnection.value("scope").toString() != storageScope()
        || m_hostConnection.value("host").toString().isEmpty()
        || m_hostConnection.value("host").toString() != drive.value("hostDeviceId").toString()
        || m_hostConnection.value("container").toString().isEmpty()
        || m_hostConnection.value("container").toString() != drive.value("containerId").toString()) return {};
    return m_hostConnection;
}
bool AccountSession::rememberHostConnection(const QString &host, const QString &container, const QJsonArray &routes) {
    const auto drive = m_manager.account()->societyContainerDrive();
    if (!signedIn() || m_pairingLoading || m_pairingSessionEnding || host.isEmpty() || container.isEmpty()
        || host != drive.value("hostDeviceId").toString() || container != drive.value("containerId").toString()) return false;
    QJsonArray safe;
    for (const auto &value : routes) {
        const auto route = value.toObject();
        const auto address = route.value("address").toString(); const int port = route.value("port").toInt();
        if (iiWebServer::LanLink::localAddress(address) && port > 0 && port <= 65535 && safe.size() < 8)
            safe.append(QJsonObject{{"address", address}, {"port", port}});
    }
    if (safe.isEmpty()) safe = savedHostConnection().value("routes").toArray();
    const QJsonObject connection{{"scope", storageScope()}, {"host", host}, {"container", container}, {"routes", safe}};
    if (connection == m_hostConnection) return true;
    m_hostConnection = connection; persistPairingState(); return true;
}

void AccountSession::clearPairingCredentials() {
    const auto reply = std::exchange(m_pairingReply, {});
    const bool changed = !m_pairingCredentials.isEmpty();
    m_pairingCredentials = {};
    m_pairingExpiry.stop(); m_pairingRequestBlocked = false;
    m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate();
    const QPointer<AccountSession> guard(this);
    if (reply) reply->cancel();
    if (changed) notifySessionObserver(guard, &AccountSession::pairingCredentialsChanged);
}

void AccountSession::requestPairingCredentials() {
    if (!signedIn() || m_pairingSessionEnding) return;
    if (busy() || m_pairingLoading) { m_pairingRequestPending = true; return; }
    const bool cached = m_pairingCredentials.value("version").toInt() == 2 && validPairingCredentials(m_pairingCredentials);
    const bool discover = m_managedRelayDiscoveryEnabled && m_verifiedThisRun && !m_managedRelayDiscoveryChecked;
    if (m_pairingReply || m_pairingRequestBlocked || (cached && !discover)) return;
    if (m_managedRelayDiscoveryEnabled && m_verifiedThisRun)
        m_managedRelayDiscoveryTimer.start(ManagedRelayRetryMs);
    const auto service = m_manager.serviceUrl();
    if (service.scheme() != "https" && !(service.scheme() == "http" && QHostAddress(service.host()).isLoopback())) return;
    const auto binding = m_manager.sessionBinding();
    const QPointer<AccountSession> guard(this);
    auto device = m_manager.deviceInfo(); device.insert("pairingVersion", 2);
    // The account manager owns authenticated server transport and checks the
    // current session binding and origin before admitting the request.
    auto *reply = m_manager.postAuthenticated(service.resolved(QUrl("/Account/GraphQL")),
        iisacc::accounts::graphql::appSessionRequest(QJsonObject{{"intent", "pairing"},
            {"device", QJsonObject::fromVariantMap(device)}}));
    if (!reply) return;
    if (!guard || m_pairingSessionEnding || m_pairingReply || !m_manager.matchesSessionBinding(binding)) {
        iisacc::accounts::network::retireReply(reply, nullptr);
        return;
    }
    m_pairingRequestBlocked = true;
    // Retire the transport before publishing results. A destroyed, timed out
    // or truncated response cannot pass partial JSON to the account manager.
    using iisacc::accounts::network::ReplyData;
    m_pairingReply = new iisacc::accounts::network::BoundedReply(this, reply, 8192, 10000,
        [this, guard, binding](ReplyData response) {
        m_pairingReply = nullptr;
        QTimer::singleShot(0, this, &AccountSession::verifyManagedRelaySession);
        if (m_pairingSessionEnding || !m_manager.matchesSessionBinding(binding)) {
            m_pairingRequestBlocked = false;
            return;
        }
#ifdef SOCIETY_GROUP_STATE_RUNTIME_PROBE
        (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
            qInfo("Society pairing response status=%d networkError=%d", response.status, int(response.error));
        });
        if (!guard || m_pairingSessionEnding || !m_manager.matchesSessionBinding(binding)) return;
#endif
        if (response.failure != ReplyData::Failure::none) { persistPairingState(); return; }
        const auto decoded = iisacc::accounts::graphql::decode(response.body, "appSession", response.status);
        const auto status = decoded.status;
        const auto body = decoded.body;
        if (m_manager.handleSessionResponse(status, body, binding.value("sessionId").toString())) return;
        if (!guard || m_pairingSessionEnding || !m_manager.matchesSessionBinding(binding)) return;
        if (!decoded.valid || response.error != QNetworkReply::NoError || status != 200) { persistPairingState(); return; }
        const auto proof = QJsonDocument::fromJson(body).object().value("pairing").toObject();
#ifdef SOCIETY_GROUP_STATE_RUNTIME_PROBE
        (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
            qInfo("Society pairing metadata version=%d seeds=%lld valid=%d", proof.value("version").toInt(1),
                qlonglong(proof.value("seeds").toObject().size()), validPairingCredentials(proof));
        });
        if (!guard || m_pairingSessionEnding || !m_manager.matchesSessionBinding(binding)) return;
#endif
        if (!validPairingCredentials(proof)) { persistPairingState(); return; }
        m_pairingRequestBlocked = proof.value("version").toInt(1) == 1;
        m_managedRelayDiscoveryChecked = true; m_managedRelayDiscoveryAge.start();
        if (m_managedRelayDiscoveryEnabled && m_verifiedThisRun && !m_pairingSessionEnding)
            m_managedRelayDiscoveryTimer.start(ManagedRelayRefreshMs);
        m_pairingCredentials = proof;
        schedulePairingExpiry();
        persistPairingState();
        if (guard && !m_pairingSessionEnding && m_manager.matchesSessionBinding(binding))
            notifySessionObserver(this, &AccountSession::pairingCredentialsChanged);
    });
}

bool AccountSession::login(const QString &email, const QString &password) {
    return !busy() && m_manager.loginWithPassword(email.trimmed(), password);
}
bool AccountSession::refresh() { return !busy() && m_manager.refresh(); }
bool AccountSession::logout() {
    if (busy()) return false;
    return m_manager.logout();
}
void AccountSession::cancelLogin() { if (!signedIn()) m_manager.clear(); }
QByteArray AccountSession::relayCredential() const {
    if (!signedIn()) return {};
    QByteArray credential;
    const auto endpoint = m_manager.serviceUrl().resolved(QUrl("/Account/GraphQL"));
    for (const auto &cookie : m_network.cookieJar()->cookiesForUrl(endpoint)) {
        if (cookie.name() != "iisacc_auth_id" && cookie.name() != "iisacc_auth_refresh" && cookie.name() != "iisacc_login_session") continue;
        if (!credential.isEmpty()) credential += "; ";
        credential += cookie.toRawForm(QNetworkCookie::NameAndValueOnly);
    }
    return credential;
}
QByteArray AccountSession::managedRelayCredential(const QUrl &relay) const {
    if (!signedIn()) return {};
    const auto service = m_manager.serviceUrl();
    const bool secure = service.scheme() == "https" && relay.scheme() == "wss";
    const bool loopback = service.scheme() == "http" && relay.scheme() == "ws" && QHostAddress(service.host()).isLoopback();
    const bool sameOrigin = relay.host().compare(service.host(), Qt::CaseInsensitive) == 0
        && relay.port(secure ? 443 : 80) == service.port(secure ? 443 : 80);
    const auto source = service.host().toLower(), target = relay.host().toLower();
    static const QRegularExpression dnsPattern(QStringLiteral("\\A[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)+\\z"));
    const auto advertised = QUrl(m_pairingCredentials.value("relayEndpoint").toString(), QUrl::StrictMode);
    const bool trustedEndpoint = secure && validPairingCredentials(m_pairingCredentials) && advertised == relay
        && dnsPattern.match(source).hasMatch() && dnsPattern.match(target).hasMatch()
        && (target == source || target.endsWith(QStringLiteral(".") + source));
    if ((!secure && !loopback) || !relay.isValid() || relay.host().isEmpty() || !relay.userInfo().isEmpty()
        || relay.hasQuery() || relay.hasFragment() || (!sameOrigin && !trustedEndpoint)) return {};
    QByteArray credential;
    const auto endpoint = service.resolved(QUrl("/Account/GraphQL"));
    for (const auto &cookie : m_network.cookieJar()->cookiesForUrl(endpoint)) {
        const auto name = cookie.name();
        if (name != "iisacc_auth_id" && name != "iisacc_auth_refresh" && name != "iisacc_login_session"
            && name != "iisacc_auth_linked") continue;
        if (!credential.isEmpty()) credential += "; ";
        credential += cookie.toRawForm(QNetworkCookie::NameAndValueOnly);
    }
    return credential;
}
QUrl AccountSession::managedRelayUrl() const {
    if (!signedIn() || m_pairingCredentials.value("scope").toString() != storageScope()
        || !validPairingCredentials(m_pairingCredentials)) return {};
    const auto origin = m_manager.serviceUrl();
    const auto endpoint = m_pairingCredentials.value("relayEndpoint").toString();
    static const QRegularExpression pathPattern(QStringLiteral("\\A/(?:[A-Za-z0-9_-]+/)*[A-Za-z0-9_-]+\\z"));
    static const QRegularExpression dnsPattern(QStringLiteral("\\A[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)+\\z"));
    if (endpoint.toUtf8().size() > 2048 || !origin.isValid() || origin.host().isEmpty() || !origin.userInfo().isEmpty()
        || (origin.scheme() != "https" && !(origin.scheme() == "http" && QHostAddress(origin.host()).isLoopback()))) return {};
    QUrl relay;
    if (endpoint.startsWith('/')) {
        if (endpoint.toUtf8().size() > 256 || !pathPattern.match(endpoint).hasMatch()) return {};
        relay = origin.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::RemoveUserInfo);
        relay.setScheme(origin.scheme() == "https" ? "wss" : "ws"); relay.setPath(endpoint);
    } else {
        relay = QUrl(endpoint, QUrl::StrictMode);
        const auto authority = origin.host().toLower(), target = relay.host().toLower();
        if (origin.scheme() != "https" || relay.scheme() != "wss" || !dnsPattern.match(authority).hasMatch()
            || !dnsPattern.match(target).hasMatch() || (target != authority && !target.endsWith(QStringLiteral(".") + authority))
            || relay.path().toUtf8().size() > 256 || !pathPattern.match(relay.path()).hasMatch()) return {};
    }
    if (!relay.isValid() || relay.host().isEmpty() || relay.port() == 0 || relay.toEncoded().size() > 2048
        || !relay.userInfo().isEmpty() || relay.hasQuery() || relay.hasFragment()) return {};
    return relay;
}
void AccountSession::setManagedRelayDiscoveryEnabled(bool enabled) {
    auto *state = managedRelayOwners(m_managedRelayDiscoveryTimer);
    if (!state || state->legacy == enabled) return;
    state->legacy = enabled;
    updateManagedRelayDiscoveryState();
}
bool AccountSession::setManagedRelayDiscoveryEnabled(QObject *owner, bool enabled) {
    if (!owner || owner->thread() != thread() || QThread::currentThread() != thread()) return false;
    auto *state = managedRelayOwners(m_managedRelayDiscoveryTimer);
    if (!state) return false;
    auto it = state->owners.find(owner);
    if (enabled && it == state->owners.end()) {
        const auto connection = connect(owner, &QObject::destroyed, this, [this, owner] {
            if (auto *state = managedRelayOwners(m_managedRelayDiscoveryTimer)) state->owners.remove(owner);
            updateManagedRelayDiscoveryState();
        });
        state->owners.insert(owner, connection);
    } else if (!enabled && it != state->owners.end()) {
        disconnect(it.value());
        state->owners.erase(it);
    }
    updateManagedRelayDiscoveryState();
    return true;
}
void AccountSession::updateManagedRelayDiscoveryState() {
    const auto *state = managedRelayOwners(m_managedRelayDiscoveryTimer);
    const bool enabled = state && (state->legacy || !state->owners.isEmpty());
    if (m_managedRelayDiscoveryEnabled == enabled) return;
    m_managedRelayDiscoveryEnabled = enabled;
    if (!enabled) {
        m_managedRelayDiscoveryTimer.stop(); m_managedRelayVerificationRequested = false;
        m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate(); return;
    }
    if (m_verifiedThisRun && signedIn() && !m_pairingSessionEnding) {
        // A valid proof fetched in this run can reuse an actual relay
        // advertisement. An absent route must be rediscovered on enable,
        // because the account server may have deployed it since the fetch.
        // A restored proof never sets the in-memory checked flag; stopping the
        // runtime clears it so a later resume rediscovers changed routes.
        const auto age = m_managedRelayDiscoveryAge.isValid() ? m_managedRelayDiscoveryAge.elapsed() : -1;
        if (m_managedRelayDiscoveryChecked && age >= 0 && age < ManagedRelayRefreshMs
            && m_pairingCredentials.value("version").toInt() == 2
            && !m_pairingCredentials.value("relayEndpoint").toString().trimmed().isEmpty()
            && validPairingCredentials(m_pairingCredentials)) {
            m_managedRelayDiscoveryTimer.start(int(ManagedRelayRefreshMs - age));
            return;
        }
        m_managedRelayDiscoveryChecked = false; m_managedRelayDiscoveryAge.invalidate();
        m_pairingRequestBlocked = false;
        m_managedRelayDiscoveryTimer.start(ManagedRelayRetryMs);
        requestPairingCredentials();
    } else QTimer::singleShot(0, this, &AccountSession::verifyManagedRelaySession);
}
QString AccountSession::storageScope() const {
    if (!signedIn()) return {};
    const auto service = m_manager.serviceUrl();
    const auto origin = service.scheme() + "://" + service.host() + ':'
        + QString::number(service.port(service.scheme() == "https" ? 443 : 80));
    return QString::fromLatin1(QCryptographicHash::hash("society-auto-pair-v1\n" + origin.toUtf8() + '\n'
        + m_manager.account()->sub().toUtf8(), QCryptographicHash::Sha256).toHex());
}
