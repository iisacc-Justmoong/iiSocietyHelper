#include "../Core/Diagnostic.h"
#include <iiSocietyHelper/NearbyDevices.h>
#include <iiSocietyHelper/PairingCredentials.h>
#include <iiWebServer.h>
#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <QJsonDocument>
#include <QNetworkDatagram>
#include <QPointer>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QUuid>
#include <QDebug>
#include <algorithm>

namespace {
qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }
void trace(const char *message) {
    if (qEnvironmentVariableIntValue("SOCIETY_DISCOVERY_TRACE") == 1)
        (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] { qInfo("Society pairing: %s", message); });
}
bool token(const QString &s) { static const QRegularExpression re("\\A[A-Za-z0-9_.:-]{1,128}\\z"); return re.match(s).hasMatch(); }
bool hash(const QString &s) { static const QRegularExpression re("\\A[a-f0-9]{64}\\z"); return re.match(s).hasMatch(); }
QString nonce() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
bool validRecord(const QJsonObject &r) {
    const auto name = r.value("name").toString();
    static const QRegularExpression controls("[\\x00-\\x1f\\x7f]");
    return r.value("v") == "1" && hash(r.value("scope").toString()) && token(r.value("id").toString())
        && token(r.value("nonce").toString()) && !name.isEmpty() && name.size() <= 128 && !name.contains(controls)
        && QStringList{"pc", "phone", "tablet"}.contains(r.value("kind").toString())
        && QStringList{"0", "1"}.contains(r.value("host").toString())
        && (!r.contains("primary") || r.value("primary").toString().isEmpty() || token(r.value("primary").toString()))
        && QJsonDocument(r).toJson(QJsonDocument::Compact).size() <= 1024;
}
}
NearbyDevices::NearbyDevices(QObject *parent) : NearbyDevices(nullptr, QHostAddress::AnyIPv4, parent) {}
NearbyDevices::NearbyDevices(DiscoveryService *service, QHostAddress bindAddress, QObject *parent)
    : QObject(parent), m_service(service ? service : DiscoveryService::create(this)), m_bindAddress(bindAddress) {
    connect(m_service, &DiscoveryService::found, this, [this](const QString &service, const QJsonObject &record,
        const QHostAddress &address, quint16 port) { found(service, record, address, port); });
    connect(m_service, &DiscoveryService::lost, this, [this](const QString &key) {
        const auto removed = m_endpoints.removeIf([&](const auto &item) { return item.value().service == key; });
        if (removed) emit changed();
    });
    connect(m_service, &DiscoveryService::failed, this, [this](const QString &error) {
        if (!active()) return;
        m_error = error; if (!m_retryAt) m_retryAt = now() + 5000; emit changed();
    });
    // A discovery observer may destroy this object while handling an incoming
    // invitation. Drain datagrams only after Qt has finished delivering the
    // socket's native ready-read event, so its emitter remains alive until then.
    connect(&m_socket, &QUdpSocket::readyRead, this, &NearbyDevices::receive, Qt::QueuedConnection);
    m_timer.setInterval(1000); connect(&m_timer, &QTimer::timeout, this, &NearbyDevices::tick);
}
NearbyDevices::~NearbyDevices() { m_destroying = true; clear(); }
QString NearbyDevices::accountScope(const QString &origin, const QString &userId) {
    if (origin.isEmpty() || userId.isEmpty()) return {};
    return QString::fromLatin1(QCryptographicHash::hash("society-nearby-v1\n" + origin.toUtf8() + '\n' + userId.toUtf8(), QCryptographicHash::Sha256).toHex());
}
void NearbyDevices::setIdentity(const QString &scope, const QString &id, const QString &name, const QString &kind, bool desktop) {
    if (m_destroying) return;
    if (active() && m_installedGeneration == m_identityGeneration
        && m_record.value("scope") == scope && deviceId() == id && deviceName() == name
        && m_record.value("kind") == kind && m_record.value("host") == (desktop ? "1" : "0")) return;
    const QPointer<NearbyDevices> self(this);
    const auto previousGeneration = m_identityGeneration;
    clear();
    // A direct observer may have installed or cleared a newer account while
    // the old identity was ending. The older request must not overwrite it.
    if (!self || m_destroying || m_identityGeneration != previousGeneration + 1) return;
    QJsonObject record{{"v", "1"}, {"scope", scope}, {"id", id}, {"name", name.left(128)},
                       {"kind", kind}, {"host", desktop ? "1" : "0"}, {"nonce", nonce()}};
    if (!validRecord(record)) return;
    m_record = record; m_installedGeneration = m_identityGeneration;
    if (!m_socket.bind(m_bindAddress, 0)) { m_error = tr("Local device discovery could not start: %1").arg(m_socket.errorString()); emit changed(); return; }
    const auto installed = m_identityGeneration;
    m_timer.start(); m_service->start(m_record, m_socket.localPort());
    if (self && m_identityGeneration == installed) emit changed();
}
void NearbyDevices::clear() {
    const QPointer<NearbyDevices> self(this);
    const auto generation = ++m_identityGeneration;
    ++m_clearDepth;
    const auto leave = qScopeGuard([self] { if (self) --self->m_clearDepth; });
    const bool hadIdentity = active() || !m_record.isEmpty();
    // A nested setIdentity can encounter the already-detached old state from
    // a changed observer. Do not recursively announce an empty teardown.
    if (m_clearDepth > 1 && !hadIdentity) return;
    if (m_clearDepth == 1 && hadIdentity) {
        emit identityEnding();
        if (!self || m_identityGeneration != generation) return;
    }
    // Retire old invitations without intermediate changed signals: observers
    // must see either the old identity ending or a fully detached state.
    { const QSignalBlocker blocker(this); cancel(); }
    if (!self || m_identityGeneration != generation) return;
    m_timer.stop(); m_socket.close(); m_record = {};
    m_endpoints.clear(); m_seenRequests.clear(); m_retiredInstances.clear(); m_error.clear(); m_retryAt = 0;
    m_resumeHost.clear(); m_resumeChallenge.clear(); m_resumeRoutes = {}; m_resumeAt = 0; m_resumeDeadline = 0;
    m_credentials = {};
    m_service->stop();
    if (self && m_identityGeneration == generation) emit changed();
}
bool NearbyDevices::authenticated() const {
    return active() && m_credentials.value("scope") == m_record.value("scope")
        && SocietyPairingCredentials::key(m_credentials, now() / 300000).size() == 32;
}
QJsonObject NearbyDevices::sign(QJsonObject packet) const {
    packet.remove("proof");
    if (!authenticated()) return packet;
    const auto epoch = QString::number(now() / 300000); packet.insert("epoch", epoch);
    const auto key = SocietyPairingCredentials::key(m_credentials, epoch.toLongLong());
    packet.insert("proof", QString::fromLatin1(QMessageAuthenticationCode::hash("society-auto-v1\n"
        + QJsonDocument(packet).toJson(QJsonDocument::Compact), key, QCryptographicHash::Sha256).toHex()));
    return packet;
}
bool NearbyDevices::verify(QJsonObject packet) const {
    if (!authenticated()) return false;
    const auto epoch = packet.value("epoch").toString(); const auto current = now() / 300000;
    if (epoch != QString::number(current) && !(now() % 300000 < 30000 && epoch == QString::number(current - 1))) return false;
    const auto key = SocietyPairingCredentials::key(m_credentials, epoch.toLongLong());
    if (key.size() != 32) return false;
    const auto proof = packet.take("proof").toString();
    if (!hash(proof)) return false;
    const auto expected = QMessageAuthenticationCode::hash("society-auto-v1\n" + QJsonDocument(packet).toJson(QJsonDocument::Compact),
        key, QCryptographicHash::Sha256).toHex(), actual = proof.toLatin1();
    unsigned char difference = 0;
    for (int i = 0; i < 64; ++i) difference |= expected[i] ^ actual[i];
    return difference == 0;
}
void NearbyDevices::setCredentials(const QJsonObject &credentials, bool hostAvailable, const QString &primaryHost) {
    if (m_destroying) return;
    const auto available = hostAvailable && desktop() ? QString("1") : QString("0");
    if (credentials == m_credentials && m_record.value("autoHost") == available && m_record.value("primary").toString() == primaryHost) return;
    const bool hadCredentials = !m_credentials.isEmpty();
    const auto previousEpoch = QString::number(now() / 300000 - 1);
    const auto previousKey = m_credentials.value("keys").toObject().value(previousEpoch);
    m_credentials = credentials;
    if (previousKey.isString() && !credentials.isEmpty() && credentials.value("version").toInt(1) == 1) {
        auto keys = m_credentials.value("keys").toObject(); keys.insert(previousEpoch, previousKey); m_credentials.insert("keys", keys);
    }
    m_record.insert("autoHost", available);
    if (primaryHost.isEmpty()) m_record.remove("primary"); else m_record.insert("primary", primaryHost);
    if (!authenticated()) {
        m_credentials = {};
        if (hadCredentials) {
            const QPointer<NearbyDevices> self(this);
            const auto generation = m_identityGeneration;
            emit authenticationEnding();
            if (!self || m_identityGeneration != generation) return;
        }
    }
    advertiseAuthentication();
}
void NearbyDevices::advertiseAuthentication() {
    if (!active()) return;
    auto record = m_record; record.remove("epoch"); record.remove("proof");
    if (authenticated()) record = sign(record);
    if (record == m_record) return;
    const QPointer<NearbyDevices> self(this);
    const auto generation = m_identityGeneration;
    const auto credentials = m_credentials;
    m_record = record; m_service->start(m_record, m_socket.localPort());
    // Starting an injected discovery service can synchronously notify an
    // observer. Only announce the record that still owns this session.
    if (self && m_identityGeneration == generation && m_record == record && m_credentials == credentials) emit changed();
}
bool NearbyDevices::localAddress(const QHostAddress &address) const {
    return iiWebServer::LanLink::localAddress(address.toString()) && (!address.isLoopback() || m_bindAddress.isLoopback());
}
void NearbyDevices::found(const QString &service, const QJsonObject &record, const QHostAddress &address, quint16 port, bool freshProof) {
    if (!active() || service.size() > 512 || !validRecord(record) || !port || !localAddress(address)
        || record.value("scope") != m_record.value("scope") || record.value("id") == m_record.value("id")) return;
    // Keep every address of this DNS-SD instance, while replacing endpoints
    // belonging to an older process/port when the instance changes.
    const bool verified = verify(record);
    const auto instance = record.value("id").toString() + '/' + record.value("nonce").toString();
    if (freshProof) m_retiredInstances.remove(instance);
    else if (m_retiredInstances.value(instance) > now()) return;
    const auto key = service + '/' + address.toString();
    const auto previous = m_endpoints.constFind(key);
    // A forged or stale advertisement cannot downgrade a still-live signed
    // route. It also must not refresh the protected route's lifetime.
    if (!verified && previous != m_endpoints.cend() && now() - previous->seen < 25000
        && verify(previous->record)) return;
    bool restarted = false;
    m_endpoints.removeIf([&](const auto &item) {
        const auto &old = item.value();
        if (!verified && now() - old.seen < 25000 && verify(old.record)) return false;
        if (verified && old.record.value("id") == record.value("id")
            && old.record.value("nonce") != record.value("nonce")) {
            if (freshProof) {
                if (m_retiredInstances.size() >= 128) m_retiredInstances.erase(m_retiredInstances.begin());
                m_retiredInstances.insert(old.record.value("id").toString() + '/' + old.record.value("nonce").toString(), now() + 70000);
            }
            restarted = true; return true;
        }
        return old.service == service && (old.port != port || old.record.value("id") != record.value("id")
            || old.record.value("nonce") != record.value("nonce"));
    });
    if (!m_endpoints.contains(key) && m_endpoints.size() >= 128) {
        if (!verified) return;
        // Reserve space for a signed route by evicting an unverified route,
        // choosing the oldest when several untrusted candidates are present.
        auto oldest = m_endpoints.end();
        for (auto it = m_endpoints.begin(); it != m_endpoints.end(); ++it) {
            if (verify(it->record)) continue;
            if (oldest == m_endpoints.end() || it->seen < oldest->seen) oldest = it;
        }
        if (oldest == m_endpoints.end()) return;
        m_endpoints.erase(oldest);
    }
    m_endpoints.insert(key, {service, record, address, port, now()}); m_error.clear();
    // A fresh process cannot answer an invitation bound to its old nonce.
    // Retire that attempt immediately instead of waiting for its 20s timeout.
    if (restarted && (m_outgoing.value("to") == record.value("id")
        || m_incoming.value("from") == record.value("id") || m_accepted.value("from") == record.value("id"))) {
        const QPointer<NearbyDevices> self(this);
        const auto generation = m_identityGeneration;
        const auto ownRecord = m_record, credentials = m_credentials;
        cancel();
        // Cancellation can synchronously start another invitation even when
        // the host identity has not changed. The old peer's restart must not
        // terminate or announce over that newer work.
        if (!self || m_identityGeneration != generation || m_record != ownRecord || m_credentials != credentials
            || !m_outgoing.isEmpty() || !m_incoming.isEmpty() || !m_accepted.isEmpty() || !m_remoteVerificationCode.isEmpty()) return;
        emit invitationEnded(tr("The other device restarted. Reconnecting."));
        if (!self || m_identityGeneration != generation || m_record != ownRecord || m_credentials != credentials
            || !m_outgoing.isEmpty() || !m_incoming.isEmpty() || !m_accepted.isEmpty() || !m_remoteVerificationCode.isEmpty()) return;
    }
    emit changed();
}
std::optional<NearbyDevices::Endpoint> NearbyDevices::endpoint(const QString &id, const QHostAddress &address, quint16 port) const {
    std::optional<Endpoint> selected;
    bool selectedVerified = false;
    const auto time = now();
    for (const auto &e : m_endpoints) {
        if (e.record.value("id") != id || time - e.seen >= 25000
            || (!address.isNull() && e.address != address) || (port && e.port != port)) continue;
        const bool verified = verify(e.record);
        if (!selected || (verified && !selectedVerified)
            || (verified == selectedVerified && e.seen > selected->seen)) {
            selected = e; selectedVerified = verified;
        }
    }
    return selected;
}
QVariantList NearbyDevices::devices() const {
    // Discovery is keyed by transport and address, while the UI and pairing
    // queue are keyed by device ID. Prefer a live authenticated advertisement
    // before deduplicating so an untrusted copy cannot hide a valid device.
    struct Candidate { Endpoint endpoint; bool verified; };
    QHash<QString, Candidate> candidates;
    const auto time = now();
    for (const auto &e : m_endpoints) {
        if (time - e.seen >= 25000) continue;
        const auto id = e.record.value("id").toString();
        const bool verified = verify(e.record);
        const auto previous = candidates.constFind(id);
        if (previous == candidates.cend() || (verified && !previous->verified)
            || (verified == previous->verified && e.seen > previous->endpoint.seen))
            candidates.insert(id, {e, verified});
    }
    QVariantList result;
    for (const auto &candidate : candidates) {
        const auto &e = candidate.endpoint;
        const auto id = e.record.value("id").toString();
        result.append(QVariantMap{{"id", id}, {"name", e.record.value("name").toString()}, {"kind", e.record.value("kind").toString()},
                                 {"address", e.address.toString()}, {"desktop", e.record.value("host") == "1"},
                                 {"verified", candidate.verified}, {"autoHost", e.record.value("autoHost") == "1"},
                                 {"primary", e.record.value("primary").toString()}});
    }
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.toMap().value("name").toString().localeAwareCompare(b.toMap().value("name").toString()) < 0; });
    return result;
}
QString NearbyDevices::status() const {
    if (!m_error.isEmpty()) return m_error;
    if (!active()) return tr("Sign in to iisacc on both devices to discover nearby devices.");
    return devices().isEmpty() ? tr("Searching your local network… Keep Society open on your other device.")
                               : tr("Nearby devices on your iisacc account. The list updates automatically.");
}
void NearbyDevices::send(const QJsonObject &packet, const Endpoint &e) {
    const auto bytes = QJsonDocument(packet).toJson(QJsonDocument::Compact);
    if (bytes.size() <= 4096) {
        const auto sent = m_socket.writeDatagram(bytes, e.address, e.port);
        trace(sent == bytes.size() ? "datagram sent" : "datagram send failed");
    }
}
QJsonArray NearbyDevices::connectionHints(const QString &id) const {
    QJsonArray result;
    for (const auto &e : m_endpoints) {
        if (e.record.value("id") != id || now() - e.seen >= 25000 || !verify(e.record)) continue;
        const QJsonObject hint{{"address", e.address.toString()}, {"port", e.port}};
        if (!result.contains(hint) && result.size() < 8) result.append(hint);
    }
    return result;
}
void NearbyDevices::resumeHost(const QString &host, const QJsonArray &routes) {
    if (host.isEmpty()) { m_resumeHost.clear(); m_resumeRoutes = {}; m_resumeChallenge.clear(); return; }
    // A desktop that follows another registered host is also a client. A
    // primary host must never challenge itself or use a client's saved route.
    if (!authenticated() || automaticHostAvailable() || host == deviceId()
        || host != primaryHost() || !token(host)) return;
    QJsonArray safe;
    for (const auto &value : routes) {
        const auto route = value.toObject(); const QHostAddress address(route.value("address").toString());
        const int port = route.value("port").toInt();
        if (localAddress(address) && port > 0 && port <= 65535 && safe.size() < 8)
            safe.append(QJsonObject{{"address", address.toString()}, {"port", port}});
    }
    if (host == m_resumeHost && safe == m_resumeRoutes) return;
    m_resumeHost = host; m_resumeRoutes = safe; m_resumeAt = 0; sendResume();
}
void NearbyDevices::sendResume() {
    if (!authenticated() || automaticHostAvailable() || m_resumeHost == deviceId()
        || m_resumeHost != primaryHost() || m_resumeRoutes.isEmpty() || now() < m_resumeAt) return;
    m_resumeChallenge = nonce(); m_resumeDeadline = now() + 5000; m_resumeAt = now() + 5000;
    const auto packet = sign({{"v", "1"}, {"op", "resume"}, {"scope", m_record.value("scope")},
        {"from", deviceId()}, {"to", m_resumeHost}, {"request", m_resumeChallenge},
        {"expires", QString::number(m_resumeDeadline)}, {"record", m_record}});
    for (const auto &value : m_resumeRoutes) {
        const auto route = value.toObject();
        send(packet, {{}, {}, QHostAddress(route.value("address").toString()), quint16(route.value("port").toInt()), now()});
    }
}
bool NearbyDevices::receiveResume(const QJsonObject &p, const QHostAddress &address, quint16 port) {
    const auto op = p.value("op").toString();
    if (op != "resume" && op != "resume-ready") return false;
    const auto record = p.value("record").toObject();
    const auto request = p.value("request").toString();
    const auto expires = p.value("expires").toString().toLongLong();
    if (p.value("v") != "1" || p.value("to") != deviceId() || p.value("scope") != m_record.value("scope")
        || !token(request) || expires <= now() || expires > now() + 6000 || !validRecord(record)
        || record.value("id") != p.value("from") || record.value("id") == deviceId()
        || record.value("scope") != m_record.value("scope") || !verify(p) || !verify(record)) return true;
    if (op == "resume") {
        // Reacquire fresh discovery only, never grant Files or skip TLS pairing.
        // A registered host can hear its returning client without Bonjour delay.
        if (!automaticHostAvailable() || primaryHost() != deviceId() || record.value("primary") != deviceId()
            || record.value("autoHost") != "0" || m_seenRequests.contains(request) || m_seenRequests.size() >= 128) return true;
        m_seenRequests.insert(request, expires);
        send(sign({{"v", "1"}, {"op", "resume-ready"}, {"scope", m_record.value("scope")},
            {"from", deviceId()}, {"to", record.value("id")}, {"request", request},
            {"expires", p.value("expires")}, {"record", m_record}}), {{}, {}, address, port, now()});
    } else {
        // The account's primary can change while this response is in flight.
        // A previously valid challenge cannot revive the old host afterwards.
        if (automaticHostAvailable() || m_resumeHost == deviceId()
            || m_resumeHost != primaryHost()
            || p.value("from") != m_resumeHost || request != m_resumeChallenge || now() >= m_resumeDeadline
            || record.value("autoHost") != "1" || record.value("primary") != m_resumeHost) return true;
        bool expected = false;
        for (const auto &value : m_resumeRoutes) {
            const auto route = value.toObject();
            expected |= QHostAddress(route.value("address").toString()) == address && route.value("port").toInt() == port;
        }
        if (!expected) return true;
        m_resumeChallenge.clear();
    }
    found("resume:" + record.value("id").toString(), record, address, port, true);
    return true;
}
bool NearbyDevices::invite(const QString &id, const QString &text, bool automatic) {
    const auto peer = endpoint(id); iiWebServer::LanLink link;
    if (!active() || m_record.value("host") != "1" || !peer || !iiWebServer::LanLink::decode(text, &link)
        || link.hostId != deviceId() || link.expiresAt.toMSecsSinceEpoch() <= now()
        || (automatic && !verify(peer->record))) return false;
    const QPointer<NearbyDevices> self(this);
    const auto generation = m_identityGeneration;
    const auto record = m_record, credentials = m_credentials;
    cancel();
    if (!self || m_identityGeneration != generation || m_record != record || m_credentials != credentials
        || !m_outgoing.isEmpty() || !m_incoming.isEmpty() || !m_accepted.isEmpty() || !m_remoteVerificationCode.isEmpty()) return false;
    // The old endpoint may have disappeared or restarted during cancellation.
    // Bind the invitation to the current verified route, not the stale copy.
    const auto currentPeer = endpoint(id);
    if (!currentPeer || link.expiresAt.toMSecsSinceEpoch() <= now()
        || (automatic && !verify(currentPeer->record))) return false;
    m_outgoing = {{"v", "1"}, {"op", "invite"}, {"scope", m_record.value("scope")}, {"from", deviceId()},
                  {"to", id}, {"nonce", currentPeer->record.value("nonce")}, {"request", nonce()}, {"link", text},
                  {"name", currentPeer->record.value("name")}, {"expires", QString::number(link.expiresAt.toMSecsSinceEpoch())}};
    if (automatic) {
        m_outgoing.insert("automatic", "1"); m_outgoing.insert("senderNonce", m_record.value("nonce"));
        m_outgoing = sign(m_outgoing);
    }
    send(m_outgoing, *currentPeer); m_nextSend = now() + 2000; emit changed(); return true;
}
void NearbyDevices::receive() {
    const QPointer<NearbyDevices> self(this);
    const auto generation = m_identityGeneration;
    const auto record = m_record, credentials = m_credentials;
    // Direct signal observers may replace the account, refresh credentials, or
    // destroy this object. Pending datagrams on a surviving socket belong to
    // a fresh receive frame, never to the session currently being retired.
    const auto resumePending = [self] {
        if (self && self->m_socket.hasPendingDatagrams()) QTimer::singleShot(0, self.data(), &NearbyDevices::receive);
    };
    const auto retired = [self, generation, record, credentials, resumePending] {
        if (!self) return true;
        if (self->m_identityGeneration == generation && self->m_record == record && self->m_credentials == credentials) return false;
        resumePending(); return true;
    };
    int count = 0;
    while (m_socket.hasPendingDatagrams() && ++count <= 64) {
        if (m_socket.pendingDatagramSize() > 4096) { m_socket.readDatagram(nullptr, 0); continue; }
        const auto datagram = m_socket.receiveDatagram();
        if (!localAddress(datagram.senderAddress())) continue;
        const auto p = QJsonDocument::fromJson(datagram.data()).object();
        const bool resumed = receiveResume(p, datagram.senderAddress(), datagram.senderPort());
        if (retired()) return;
        if (resumed) continue;
        // Bonjour can discover one device on several interfaces. The received
        // source must match an observed endpoint, not an arbitrary hash entry.
        const auto peer = endpoint(p.value("from").toString(), datagram.senderAddress(), datagram.senderPort());
        if (!peer) {
            if (qEnvironmentVariableIntValue("SOCIETY_DISCOVERY_TRACE") == 1) {
                QStringList expected;
                for (const auto &candidate : m_endpoints) if (candidate.record.value("id") == p.value("from"))
                    expected.append(candidate.address.toString() + ':' + QString::number(candidate.port));
                (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
                    qInfo().noquote() << "Society pairing: source" << datagram.senderAddress().toString() << datagram.senderPort()
                        << "observed routes" << expected.join(',');
                });
            }
            continue;
        }
        if (p.value("v") != "1" || p.value("scope") != m_record.value("scope") || p.value("to") != m_record.value("id")
            || !token(p.value("request").toString())) { trace("datagram envelope rejected"); continue; }
        const auto op = p.value("op").toString();
        const bool automatic = p.value("automatic") == "1";
        if (automatic && (!verify(p) || !verify(peer->record) || p.value("nonce") != m_record.value("nonce")
            || p.value("senderNonce") != peer->record.value("nonce"))) {
            if (qEnvironmentVariableIntValue("SOCIETY_DISCOVERY_TRACE") == 1)
                (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
                    qInfo() << "Society pairing: rejected" << op << "host" << desktop()
                        << "packetProof" << verify(p) << "recordProof" << verify(peer->record)
                        << "recipientInstance" << (p.value("nonce") == m_record.value("nonce"))
                        << "senderInstance" << (p.value("senderNonce") == peer->record.value("nonce"));
                });
            continue;
        }
        if (op == "invite") {
            iiWebServer::LanLink link; const auto request = p.value("request").toString();
            if (peer->record.value("host") != "1" || p.value("nonce") != m_record.value("nonce") || m_seenRequests.contains(request)
                || !m_incoming.isEmpty() || !iiWebServer::LanLink::decode(p.value("link").toString(), &link)
                || link.hostId != peer->record.value("id") || link.expiresAt.toMSecsSinceEpoch() <= now()
                || link.expiresAt.toMSecsSinceEpoch() > now() + 65000) { trace("invitation identity, lifetime or duplicate rejected"); continue; }
            // A discovered peer cannot redirect this device to another LAN host.
            if (!link.addresses.contains(peer->address.toString())) { trace("invitation route rejected"); continue; }
            link.addresses = {peer->address.toString()};
            m_incoming = p; m_incoming.insert("link", link.encode()); m_incoming.insert("name", peer->record.value("name"));
            m_incoming.insert("expires", QString::number(link.expiresAt.toMSecsSinceEpoch()));
            m_seenRequests.insert(request, now() + 70000); emit changed();
            if (retired()) return;
            if (m_incoming.value("request") != request) { resumePending(); return; }
            emit invitationReceived(); if (retired()) return;
            trace("invitation received");
        } else if ((op == "decline" || op == "accept" || op == "verify") && !m_outgoing.isEmpty() && p.value("request") == m_outgoing.value("request")
                   && p.value("from") == m_outgoing.value("to") && automatic == (m_outgoing.value("automatic") == "1")) {
            if (op == "verify") {
                static const QRegularExpression code("\\A[A-F0-9]{4}-[A-F0-9]{4}-[A-F0-9]{4}\\z");
                if (automatic && code.match(p.value("code").toString()).hasMatch()) {
                    m_remoteVerificationCode = p.value("code").toString(); emit changed();
                    if (retired()) return;
                }
                continue;
            }
            if (op == "decline") {
                m_outgoing = {}; emit changed(); if (retired()) return;
                if (!m_outgoing.isEmpty()) { resumePending(); return; }
                emit invitationEnded(tr("The other device declined the request.")); if (retired()) return;
            }
            else m_nextSend = now() + 65000;
        } else if (op == "cancel" && !m_incoming.isEmpty() && p.value("request") == m_incoming.value("request")
                   && p.value("from") == m_incoming.value("from") && automatic == incomingAutomatic()) {
            m_incoming = {}; emit changed(); if (retired()) return;
        }
    }
    if (m_socket.hasPendingDatagrams()) QTimer::singleShot(0, this, &NearbyDevices::receive);
}
QString NearbyDevices::accept() {
    if (m_incoming.isEmpty() || m_incoming.value("expires").toString().toLongLong() <= now()) { decline(); return {}; }
    const auto peer = endpoint(m_incoming.value("from").toString());
    if (!peer) { decline(); return {}; }
    if (incomingAutomatic() && (!authenticated() || !verify(peer->record))) { decline(); return {}; }
    send(reply(m_incoming, "accept"), *peer);
    m_accepted = incomingAutomatic() ? m_incoming : QJsonObject{};
    const auto link = m_incoming.value("link").toString(); m_incoming = {}; emit changed(); return link;
}
void NearbyDevices::decline() {
    if (const auto peer = endpoint(m_incoming.value("from").toString()))
        send(reply(m_incoming, "decline"), *peer);
    m_incoming = {}; emit changed();
}
void NearbyDevices::cancel() {
    const QPointer<NearbyDevices> self(this);
    const auto generation = m_identityGeneration;
    const auto outgoing = m_outgoing, accepted = m_accepted;
    const auto verificationCode = m_remoteVerificationCode;
    decline();
    // Direct observers of decline may have begun a newer invitation on the
    // same identity. Retire only the state that belonged to this cancellation.
    if (!self || m_identityGeneration != generation || m_outgoing != outgoing || m_accepted != accepted
        || m_remoteVerificationCode != verificationCode || !m_incoming.isEmpty()) return;
    if (const auto peer = endpoint(m_outgoing.value("to").toString()))
    {
        auto packet = m_outgoing; packet.insert("op", "cancel");
        send(packet.value("automatic") == "1" ? sign(packet) : packet, *peer);
    }
    m_outgoing = {}; m_accepted = {}; m_remoteVerificationCode.clear(); emit changed();
}
void NearbyDevices::complete() { m_outgoing = {}; m_accepted = {}; m_remoteVerificationCode.clear(); emit changed(); }
QJsonObject NearbyDevices::reply(const QJsonObject &invitation, const QString &operation) const {
    QJsonObject packet{{"v", "1"}, {"op", operation}, {"scope", m_record.value("scope")}, {"from", deviceId()},
        {"to", invitation.value("from")}, {"request", invitation.value("request")}};
    if (invitation.value("automatic") == "1") {
        packet.insert("automatic", "1"); packet.insert("nonce", invitation.value("senderNonce"));
        packet.insert("senderNonce", m_record.value("nonce")); return sign(packet);
    }
    return packet;
}
void NearbyDevices::proveConnection(const QString &code) {
    if (!authenticated() || m_accepted.isEmpty() || m_accepted.value("expires").toString().toLongLong() <= now()) return;
    if (const auto peer = endpoint(m_accepted.value("from").toString())) {
        auto packet = reply(m_accepted, "verify"); packet.insert("code", code); send(sign(packet), *peer);
    }
}
void NearbyDevices::tick() {
    const QPointer<NearbyDevices> self(this);
    const auto generation = m_identityGeneration;
    if (!m_credentials.isEmpty() && !authenticated()) {
        const auto record = m_record;
        m_credentials = {}; emit authenticationEnding();
        // A direct observer may have renewed this identity's credentials or
        // installed a different account while the expired proof was ending.
        if (!self || m_identityGeneration != generation || !m_credentials.isEmpty() || m_record != record) return;
    }
    const auto record = m_record, credentials = m_credentials;
    advertiseAuthentication();
    // Advertising itself can synchronously notify observers. A changed
    // advertisement is processed by the next timer generation instead.
    if (!self || m_identityGeneration != generation || m_record != record || m_credentials != credentials) return;
    sendResume();
    bool removed = false;
    for (const auto &key : m_endpoints.keys()) if (now() - m_endpoints.value(key).seen >= 25000) { m_endpoints.remove(key); removed = true; }
    for (const auto &key : m_seenRequests.keys()) if (m_seenRequests.value(key) <= now()) m_seenRequests.remove(key);
    for (const auto &key : m_retiredInstances.keys()) if (m_retiredInstances.value(key) <= now()) m_retiredInstances.remove(key);
    if (m_seenRequests.size() > 128) m_seenRequests.clear();
    if (m_retryAt && now() >= m_retryAt) {
        m_retryAt = 0; m_service->stop();
        if (!self || m_identityGeneration != generation || m_record != record || m_credentials != credentials) return;
        m_service->start(m_record, m_socket.localPort());
        if (!self || m_identityGeneration != generation || m_record != record || m_credentials != credentials) return;
    }
    if (!m_incoming.isEmpty() && m_incoming.value("expires").toString().toLongLong() <= now()) { m_incoming = {}; removed = true; }
    if (!m_outgoing.isEmpty()) {
        if (m_outgoing.value("expires").toString().toLongLong() <= now()) {
            m_outgoing = {}; removed = true;
            emit invitationEnded(tr("The connection request expired. Select the device to try again."));
            if (!self || m_identityGeneration != generation || m_record != record || m_credentials != credentials || !m_outgoing.isEmpty()) return;
        }
        else if (m_nextSend <= now()) { if (const auto peer = endpoint(m_outgoing.value("to").toString())) send(m_outgoing, *peer); m_nextSend = now() + 2000; }
    }
    if (removed) emit changed();
}
