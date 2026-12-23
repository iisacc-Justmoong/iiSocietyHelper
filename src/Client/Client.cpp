#include <iiFileProviderDevice.h>
#include <iiSocietyHelper/Client.h>
#include <iiSocietyHelper/AccountSession.h>
#include <iiSocietyHelper/PairingCredentials.h>
#include <iiSocietyHelper/NearbyDevices.h>
#include <iiSocietyHelper/AutomaticPairing.h>
#include <iiSocietyHelper/Sync/Sync.h>
#include "../Sync/FilePresentation_p.h"
#include <SharedStorage.h>
#include <StorageMap.h>
#include <QDir>
#include <QSysInfo>
#include <QTimer>
#include <QScopeGuard>
#include <QPointer>
#include <QSet>
#include <QJsonArray>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <iiFileProviderPresentation.h>
#include <QTimeZone>
#include <QUuid>
#include <functional>
#include <utility>
#include <algorithm>

namespace iiSocietyHelper {
namespace {
constexpr int maximumFirstPageDirectoryRetries = 4;
bool drivePath(const QString &path, bool root = false) {
    if (path.isEmpty()) return root;
    if (!Sync::detail::publicSyncPathLength(path) || !path.isValidUtf16() || path.contains('\\') || path.contains(':') || path.contains(QChar::Null)) return false;
    for (const auto &part : path.split('/'))
        if (part.isEmpty() || part == "." || part == ".." || !Sync::detail::publicSyncComponentLength(part)
            || Sync::detail::providerIndexControlName(std::filesystem::path(part.toStdU16String()))
            || iiFileProvider::native::Presentation::isControlFile(std::filesystem::path(part.toStdU16String()))) return false;
    for (const auto section : iiSocietyContainer::allStoreSections())
        if (path.section('/', 0, 0) == iiSocietyContainer::storeSectionKey(section)) return true;
    return false;
}
QJsonObject driveError(const QString &error) { return {{"ok", false}, {"error", error}}; }
// Validate a direct directory page before forwarding it to an application.
// The host sorts child names as QStrings; catalog paths use a different order.
// This checks the page's framing and cursor, not whether the host omitted an
// otherwise self-consistent final entry. No external state is changed here.
bool validHostList(const QJsonObject &request, const QJsonObject &result) {
    if (!request.value("path").isString() || (request.contains("cursor") && !request.value("cursor").isString())
        || !result.value("entries").isArray() || !result.value("nextCursor").isString()
        || !result.value("version").isString()) return false;
    const auto path = request.value("path").toString(), cursor = request.value("cursor").toString();
    const auto version = result.value("version").toString(), next = result.value("nextCursor").toString();
    const auto entries = result.value("entries").toArray();
    if (version.isEmpty() || version.size() > 256 || entries.size() > 128
        || (request.contains("version") && request.value("version") != result.value("version"))) return false;
    if (path.isEmpty()) {
        if (!cursor.isEmpty() || !next.isEmpty() || result.value("version") != result.value("container")) return false;
        QSet<QString> remaining;
        for (const auto section : iiSocietyContainer::allStoreSections()) remaining.insert(iiSocietyContainer::storeSectionKey(section));
        for (const auto &value : entries) {
            if (!value.isObject()) return false;
            const auto entry = value.toObject();
            if (!entry.value("path").isString() || !remaining.remove(entry.value("path").toString())
                || entry.value("key") != entry.value("path") || !entry.value("name").isString()
                || entry.value("name").toString().isEmpty() || entry.value("kind") != "directory"
                || entry.value("size") != "0") return false;
        }
        return remaining.isEmpty();
    }
    auto previous = cursor;
    for (const auto &value : entries) {
        if (!value.isObject()) return false;
        const auto entry = value.toObject();
        if (!entry.value("name").isString() || !entry.value("path").isString()
            || !entry.value("size").isString() || !entry.value("version").isString()) return false;
        const auto name = entry.value("name").toString(), key = path + '/' + name;
        bool validSize = false; const auto size = entry.value("size").toString().toLongLong(&validSize);
        const auto nativeVersion = entry.value("version").toString();
        if (name.contains('/') || !drivePath(key) || entry.value("path").toString() != key || name <= previous
            || (entry.value("kind") != "file" && entry.value("kind") != "directory")
            || !validSize || size < 0 || nativeVersion.isEmpty() || nativeVersion.size() > 256) return false;
        previous = name;
    }
    return next.isEmpty() || (!entries.isEmpty() && next == previous);
}
// Check that one authenticated host response describes the requested byte
// range before exposing it to an application. This validates framing and
// version consistency; it is not a content-hash or end-to-end integrity proof.
bool validHostRead(const QJsonObject &request, const QJsonObject &result) {
    constexpr qint64 MaximumValue = 9007199254740991LL;
    constexpr qint64 ChunkBytes = iiSocietyHelper::Sync::Replica::ChunkBytes;
    constexpr qint64 MaximumEncoded = ((ChunkBytes + 2) / 3) * 4;
    if (result.value("path") != request.value("path") || result.value("kind") != "file"
        || !request.value("offset").isString() || !result.value("offset").isString()
        || !result.value("size").isString() || !result.value("version").isString()
        || !result.value("data").isString() || !result.value("eof").isBool()) return false;
    bool requestedOk = false, offsetOk = false, sizeOk = false;
    const auto requested = request.value("offset").toString().toLongLong(&requestedOk);
    const auto offset = result.value("offset").toString().toLongLong(&offsetOk);
    const auto size = result.value("size").toString().toLongLong(&sizeOk);
    const auto version = result.value("version").toString();
    if (!requestedOk || !offsetOk || !sizeOk || requested < 0 || offset != requested
        || size < 0 || size > MaximumValue || offset > size || version.isEmpty() || version.size() > 256
        || (request.contains("version") && result.value("version") != request.value("version"))) return false;
    const auto text = result.value("data").toString();
    if (text.size() > MaximumEncoded) return false;
    const auto encoded = text.toLatin1();
    const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.toBase64() != encoded || decoded.decoded.size() > ChunkBytes
        || decoded.decoded.size() > size - offset || (decoded.decoded.isEmpty() && offset < size)) return false;
    return result.value("eof").toBool() == (decoded.decoded.size() == size - offset);
}
}
class Client::Private {
public:
    Client *q;
    QPointer<AccountSession> account;
    DiscoveryService *discovery;
    QHostAddress bindAddress;
    std::unique_ptr<NearbyDevices> nearby;
    std::unique_ptr<AutomaticPairing> pairing;
    iiWebServer::LanPeer lan;
    iiWebServer::Peer relay;
    iiSocietyHelper::Sync::Controller sync;
    QTimer timer;
    std::unique_ptr<iiFileProvider::LockFile> lease;
    QString container, message, registeredHost, registeredContainer;
    QJsonObject binding;
    QUrl server;
    QByteArray credential;
    // LAN and account-only relay sessions need a distinct direct-consumer ID.
    // A managed device-bound relay instead uses the verified device ID and
    // keeps simultaneous non-host sessions separate by connection.
    const QString directPeerId = QString::fromLatin1(QCryptographicHash::hash(
        QUuid::createUuid().toRfc4122(), QCryptographicHash::Sha256).toHex());
    QSet<QString> hostRequests;
    iiSocietyContainer::Container mirror;
    QVariantList sections;
    struct DriveRequest {
        QJsonObject envelope;
        std::function<void(QJsonObject)> completion;
        QString transport;
        int pollDelay = 10, directoryRetries = 0;
    };
    struct Snapshot {
        QVariantList aliases, sections;
        QSet<QString> keys;
        QString revision, cursor;
    };
    QHash<QString, std::shared_ptr<DriveRequest>> driveRequests;
    struct Inspection {
        QString id, path, version, token;
        QByteArray bytes;
        qint64 size = -1;
        int restarts = 0;
    };
    QHash<QString, std::shared_ptr<Inspection>> inspections;
    QHash<QString, QString> driveTransports;
    std::shared_ptr<Snapshot> snapshot;
    bool active = false, updating = false, online = false, direct = false, local = false, refreshAgain = false;
    bool managedRelay = false, managedDiscoveryOwned = false, stoppingTransport = false;
    // Direct observers may replace or cancel a start from a stop notification.
    // A later request owns the state even before it has opened a transport.
    quint64 lifecycle = 0;
    bool notifyingStop = false;
    explicit Private(Client *owner, AccountSession *session, DiscoveryService *service, QHostAddress bind)
        : q(owner), account(session), discovery(service), bindAddress(bind), sync([this](auto peer, auto payload) {
            return server.isEmpty() ? lan.request(peer, payload) : relay.request(peer, payload);
        }), mirror(owner) {
        lan.setPairingAuthentication([this](const QByteArray &context) {
            return account && account->signedIn() && account->pairingCredentials().value("scope").toString() == account->storageScope()
                ? SocietyPairingCredentials::sign(account->pairingCredentials(), context) : QJsonObject{};
        }, [this](const QByteArray &context, const QJsonObject &proof) {
            return account && account->signedIn() && account->pairingCredentials().value("scope").toString() == account->storageScope()
                && SocietyPairingCredentials::verify(account->pairingCredentials(), context, proof);
        });
        timer.setInterval(1000);
        QObject::connect(&timer, &QTimer::timeout, q, [this] { update(); });
        QObject::connect(&sync, &iiSocietyHelper::Sync::Controller::progress, q, &Client::progress);
        QObject::connect(&mirror, &iiSocietyContainer::Container::refreshRequested, q, &Client::refreshContainer);
        QObject::connect(&sync, &iiSocietyHelper::Sync::Controller::synchronized, q, [this] { refreshHost(); emit q->synchronized(); });
        QObject::connect(&sync, &iiSocietyHelper::Sync::Controller::changed, q, [this] {
            if (!sync.errorString().isEmpty()) message = sync.errorString();
            if (local && active) { peers(); return; }
            emit q->changed();
        });
        const auto response = [this](const QString &id, const QJsonObject &result, const QString &) {
            if (const auto request = driveTransports.take(id); !request.isEmpty()) receiveDrive(request, result);
            else if (hostRequests.remove(id)) emit q->hostResponse(id, result);
            else sync.receive(id, result);
        };
        QObject::connect(&lan, &iiWebServer::LanPeer::completed, q, response);
        QObject::connect(&relay, &iiWebServer::Peer::completed, q, response);
        QObject::connect(&lan, &iiWebServer::LanPeer::paired, q, [this](const QString &host) {
            if (account && nearby && host == accountHost())
                account->rememberHostConnection(host, accountContainer(), nearby->connectionHints(host));
            if (nearby) nearby->complete(); update();
        });
        QObject::connect(&relay, &iiWebServer::Peer::peersChanged, q, [this] { update(); });
        QObject::connect(&relay, &iiWebServer::Peer::stateChanged, q, [this] { update(); });
    }
    // A consumer may destroy Client from a cancellation callback. The caller
    // must stop immediately when this returns false; pending requests are held
    // in local storage so their cleanup does not depend on the owner's lifetime.
    bool clearDrive(const QString &error) {
        const QPointer<Client> alive(q);
        snapshot.reset(); refreshAgain = false; sections.clear();
        auto pending = std::move(driveRequests); driveRequests.clear(); driveTransports.clear();
        mirror.synchronize({}, {}, {}, false, error);
        if (!alive) return false;
        for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
            if (!it.value()->completion) {
                emit q->hostDriveResponse(it.key(), driveError(error));
                if (!alive) return false;
            }
        }
        const auto cancelled = std::move(inspections); inspections.clear();
        for (auto it = cancelled.cbegin(); it != cancelled.cend(); ++it) {
            emit q->hostDriveResponse(it.key(), driveError(error));
            if (!alive) return false;
        }
        return true;
    }
    void finishInspection(const std::shared_ptr<Inspection> &state, QJsonObject result) {
        if (inspections.value(state->id) != state) return;
        inspections.remove(state->id); emit q->hostDriveResponse(state->id, result);
    }
    void inspectPage(const std::shared_ptr<Inspection> &state) {
        if (inspections.value(state->id) != state) return;
        QJsonObject message{{"action", "drive.inspect"}, {"path", state->path}, {"offset", QString::number(state->bytes.size())}};
        if (!state->version.isEmpty()) { message.insert("version", state->version); message.insert("informationVersion", state->token); }
        const auto request = requestDrive(message, [this, state](const QJsonObject &result) {
            if (inspections.value(state->id) != state) return;
            if (!result.value("ok").toBool()) {
                const auto error = result.value("error").toString();
                if (!state->bytes.isEmpty() && state->restarts < 2
                    && (error == "drive_information_changed" || error == "drive_file_changed")) {
                    // A new snapshot must never contain bytes from both versions.
                    ++state->restarts; state->bytes.clear(); state->version.clear(); state->token.clear(); state->size = -1;
                    QTimer::singleShot(0, q, [this, state] { inspectPage(state); });
                    return;
                }
                finishInspection(state, result); return;
            }
            bool validOffset = false, validSize = false;
            const auto offset = result.value("offset").toString().toLongLong(&validOffset);
            const auto size = result.value("size").toString().toLongLong(&validSize);
            const auto token = result.value("informationVersion").toString(), version = result.value("version").toString();
            const auto encoded = result.value("data").toString().toLatin1();
            if (!result.value("data").isString() || encoded.size() > ((iiSocietyHelper::Sync::Replica::ChunkBytes + 2) / 3) * 4) {
                finishInspection(state, driveError("invalid_host_information_chunk")); return;
            }
            const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
            const bool validToken = token.size() == 64 && std::all_of(token.cbegin(), token.cend(), [](QChar c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            });
            if (!validOffset || !validSize || offset != state->bytes.size() || size <= 0
                || size > iiSocietyContainer::SharedStorage::maximumFileInformationBytes || (state->size >= 0 && state->size != size)
                || !decoded || decoded.decoded.isEmpty() || decoded.decoded.size() > iiSocietyHelper::Sync::Replica::ChunkBytes
                || decoded.decoded.toBase64() != encoded || offset + decoded.decoded.size() > size
                || result.value("path").toString() != state->path || result.value("format") != "iiFileProvider.FileInformation"
                || result.value("schema") != 1 || !result.value("eof").isBool()
                || result.value("eof").toBool() != (offset + decoded.decoded.size() == size)
                || !validToken || version.isEmpty() || (!state->version.isEmpty() && (state->version != version || state->token != token))) {
                finishInspection(state, driveError("invalid_host_information_chunk")); return;
            }
            state->version = version; state->token = token; state->size = size; state->bytes += decoded.decoded;
            if (!result.value("eof").toBool()) { inspectPage(state); return; }
            QJsonParseError error;
            const auto information = QJsonDocument::fromJson(state->bytes, &error).object();
            if (error.error != QJsonParseError::NoError || information.value("format") != "iiFileProvider.FileInformation"
                || information.value("schema") != 1 || information.value("path").toString() != state->path
                || information.value("container").toString() != accountContainer()
                || QString::fromLatin1(QCryptographicHash::hash(state->bytes, QCryptographicHash::Sha256).toHex()) != token) {
                finishInspection(state, driveError("invalid_host_information_document")); return;
            }
            finishInspection(state, {{"ok", true}, {"container", accountContainer()}, {"path", state->path},
                {"version", version}, {"informationVersion", token}, {"information", information}});
        });
        if (request.isEmpty()) finishInspection(state, driveError("host_request_capacity"));
    }
    void finishDrive(const QString &id, QJsonObject result) {
        const auto request = driveRequests.take(id); if (!request) return;
        driveTransports.remove(request->transport);
        if (request->completion) request->completion(std::move(result));
        else {
            const auto action = request->envelope.value("message").toObject().value("action").toString();
            if (result.value("ok").toBool() && (action == "drive.write" || action == "drive.mkdir")) refreshHost();
            emit q->hostDriveResponse(id, result);
        }
    }
    void transmitDrive(const QString &id) {
        const auto request = driveRequests.value(id); if (!request) return;
        if (!q->connected()) { finishDrive(id, driveError("host_disconnected")); return; }
        if (local) { receiveDrive(id, sync.handle(QStringLiteral("local-application"), request->envelope)); return; }
        request->transport = server.isEmpty() ? lan.request(accountHost(), request->envelope) : relay.request(accountHost(), request->envelope);
        if (request->transport.isEmpty()) { finishDrive(id, driveError("host_transport_unavailable")); return; }
        driveTransports.insert(request->transport, id);
    }
    QString requestDrive(QJsonObject message, std::function<void(QJsonObject)> completion = {}) {
        if (!q->connected() || driveRequests.size() >= 16) return {};
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        auto request = std::make_shared<DriveRequest>(); request->completion = std::move(completion);
        message.insert("container", accountContainer());
        request->envelope = {{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", account->storageScope()},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"message", message}};
        driveRequests.insert(id, request);
        // Dispatch after returning the ID, including immediate transport failure.
        QTimer::singleShot(0, q, [this, id] { transmitDrive(id); });
        QTimer::singleShot(30000, q, [this, id] { finishDrive(id, driveError("host_request_timeout")); });
        return id;
    }
    void receiveDrive(const QString &id, const QJsonObject &response) {
        const auto request = driveRequests.value(id); if (!request) return;
        request->transport.clear();
        if (!q->connected()) { finishDrive(id, driveError("host_disconnected")); return; }
        const auto retryRejected = [&] {
            // Rejected jobs are cached by the host. Keep the public request ID
            // and original deadline, but send the unchanged message under a
            // fresh token so it can be evaluated again.
            request->envelope.insert("token", QUuid::createUuid().toString(QUuid::WithoutBraces));
            const auto delay = request->pollDelay; request->pollDelay = qMin(250, delay * 2);
            QTimer::singleShot(delay, q, [this, id] { transmitDrive(id); });
        };
        const auto retryBusy = [&](const QJsonObject &failure) {
            const auto error = failure.value("error").toString();
            if (error != "sync_store_busy" && error != "sync_endpoint_busy") return false;
            // Busy is reported before filesystem execution.
            retryRejected(); return true;
        };
        if (!response.value("ok").toBool()) {
            if (!retryBusy(response)) finishDrive(id, response);
            return;
        }
        if (response.value("pending").toBool() && !response.contains("result")) {
            const auto delay = request->pollDelay; request->pollDelay = qMin(250, delay * 2);
            QTimer::singleShot(delay, q, [this, id] { transmitDrive(id); }); return;
        }
        auto result = response.value("result").toObject();
        if (!result.value("ok").toBool() && retryBusy(result)) return;
        const auto message = request->envelope.value("message").toObject();
        const bool changedFirstPage = result.value("ok").isBool() && !result.value("ok").toBool()
            && result.value("error") == "drive_directory_changed" && message.value("action") == "drive.list"
            && message.value("cursor").toString().isEmpty() && !message.contains("version");
        // Only an unobserved first page can safely select a later version.
        // A caller-pinned version or cursor must retain the host's error.
        if (changedFirstPage && request->directoryRetries < maximumFirstPageDirectoryRetries) {
            ++request->directoryRetries; retryRejected(); return;
        }
        if (!result.value("ok").isBool() || (result.value("ok").toBool() && result.value("container").toString() != accountContainer()))
            result = driveError("host_drive_response_mismatch");
        else if (result.value("ok").toBool()) {
            if ((message.value("action") == "drive.read" && !validHostRead(message, result))
                || (message.value("action") == "drive.list" && !validHostList(message, result)))
                result = driveError("host_drive_response_mismatch");
        }
        finishDrive(id, result);
    }
    QString remoteRoot() const {
        // Device IDs are opaque; an all-numeric ID must not be parsed as IPv4.
        QUrl root; root.setScheme("society"); root.setHost("host");
        root.setPath('/' + accountHost() + '/' + accountContainer()); return root.toString();
    }
    void finishSnapshot(const std::shared_ptr<Snapshot> &state, const QString &error = {}) {
        if (snapshot != state) return;
        const QPointer<Client> alive(q);
        snapshot.reset(); sections = error.isEmpty() ? state->sections : QVariantList{};
        mirror.synchronize(accountContainer(), remoteRoot(), error.isEmpty() ? state->aliases : QVariantList{}, error.isEmpty(), error);
        if (!alive || !active || !account) return;
        emit q->changed();
        if (!alive || !active || !account) return;
        if (std::exchange(refreshAgain, false)) QTimer::singleShot(0, q, [this] { refreshHost(); });
    }
    void catalogPage(const std::shared_ptr<Snapshot> &state) {
        QJsonObject message{{"action", "drive.catalog"}};
        if (!state->cursor.isEmpty()) { message.insert("cursor", state->cursor); message.insert("revision", state->revision); }
        const auto id = requestDrive(message, [this, state](const QJsonObject &result) {
            if (snapshot != state) return;
            if (!result.value("ok").toBool()) { finishSnapshot(state, result.value("error").toString("host_catalog_unavailable")); return; }
            const auto revision = result.value("revision").toString(), cursor = result.value("nextCursor").toString();
            if (revision.isEmpty() || (!state->revision.isEmpty() && revision != state->revision) || !result.value("entries").isArray()
                || !result.value("nextCursor").isString() || (!cursor.isEmpty() && (!drivePath(cursor) || cursor.toUtf8() <= state->cursor.toUtf8()))) {
                finishSnapshot(state, "invalid_host_catalog"); return;
            }
            const auto entries = result.value("entries").toArray();
            if (entries.size() > 128 || state->keys.size() + entries.size() > 100000 || (!cursor.isEmpty() && entries.isEmpty())) {
                finishSnapshot(state, "host_catalog_limit"); return;
            }
            // The authority pages in SQLite's UTF-8 binary order. Without a
            // strict order and an exact last-entry cursor, a successful page
            // can silently skip files in a later continuation.
            auto previous = state->cursor.toUtf8();
            for (const auto &value : entries) {
                const auto entry = value.toObject(); const auto path = entry.value("path").toString(), kind = entry.value("kind").toString();
                bool validSize = false; const auto size = entry.value("size").toString().toLongLong(&validSize);
                if (!drivePath(path) || !path.contains('/') || state->keys.contains(path) || (kind != "file" && kind != "directory")
                    || !validSize || size < 0 || entry.value("version").toString().isEmpty()) { finishSnapshot(state, "invalid_host_catalog_entry"); return; }
                const auto current = path.toUtf8();
                if (current <= previous) { finishSnapshot(state, "invalid_host_catalog"); return; }
                previous = current;
                state->keys.insert(path);
                // Container Aliases describe files. Directories are navigated
                // through listHostDirectory and must not appear in recentFiles.
                if (kind == "directory") continue;
                const auto section = path.section('/', 0, 0), relative = path.mid(section.size() + 1), name = path.section('/', -1);
                const auto suffix = name.section('.', -1).toLower();
                const bool image = kind == "file" && QStringList{"png", "jpg", "jpeg", "webp", "bmp", "gif", "tif", "tiff", "avif", "heic", "heif"}.contains(suffix);
                bool validTime = false; const auto modified = entry.value("modified").toString().toLongLong(&validTime);
                state->aliases.append(QVariantMap{{"id", accountContainer() + '/' + path}, {"containerId", accountContainer()},
                    {"key", path}, {"section", section}, {"relativePath", relative}, {"name", name}, {"kind", kind},
                    {"isDirectory", kind == "directory"}, {"exists", true}, {"available", false}, {"source", QUrl{}},
                    {"previewSource", QUrl{}}, {"thumbnailSource", QUrl{}}, {"isImage", image}, {"size", size},
                    {"modified", validTime ? QDateTime::fromMSecsSinceEpoch(modified, QTimeZone::UTC) : QDateTime{}},
                    {"version", entry.value("version").toString()}, {"hash", entry.value("hash").toString()}});
                auto alias = state->aliases.takeLast().toMap();
                alias.insert("informationAvailable", entry.value("information").toObject().value("provider") == "iiFileProvider");
                alias.insert("informationKey", path); state->aliases.append(alias);
            }
            if (!cursor.isEmpty() && cursor.toUtf8() != previous) { finishSnapshot(state, "invalid_host_catalog"); return; }
            state->revision = revision; state->cursor = cursor;
            if (cursor.isEmpty()) finishSnapshot(state); else catalogPage(state);
        });
        if (id.isEmpty()) finishSnapshot(state, "host_request_capacity");
    }
    void refreshHost() {
        if (!q->connected()) return;
        if (snapshot) { refreshAgain = true; return; }
        const auto state = std::make_shared<Snapshot>(); snapshot = state;
        const auto id = requestDrive({{"action", "drive.describe"}}, [this, state](const QJsonObject &result) {
            if (snapshot != state) return;
            if (!result.value("ok").toBool()) { finishSnapshot(state, result.value("error").toString("host_drive_unavailable")); return; }
            const auto values = result.value("sections").toArray(); QSet<QString> keys;
            for (const auto &value : values) keys.insert(value.toObject().value("key").toString());
            if (result.value("driveProtocol") != 1 || values.size() != 9 || keys.size() != 9) { finishSnapshot(state, "host_drive_protocol_required"); return; }
            for (const auto section : iiSocietyContainer::allStoreSections()) {
                const auto key = iiSocietyContainer::storeSectionKey(section);
                if (!keys.contains(key)) { finishSnapshot(state, "invalid_host_sections"); return; }
                state->sections.append(QVariantMap{{"key", key}, {"name", iiSocietyContainer::storeSectionName(section)}, {"containerId", accountContainer()}});
            }
            catalogPage(state);
        });
        if (id.isEmpty()) finishSnapshot(state, "host_request_capacity");
    }
    void initialize() {
        if (nearby) return;
        if (!account) account = new AccountSession(q);
        nearby = std::make_unique<NearbyDevices>(discovery, bindAddress, q);
        pairing = std::make_unique<AutomaticPairing>(nearby.get(), &lan, [] { return false; }, [this](const QString &link) {
            iiWebServer::LanLink decoded;
            return account && iiWebServer::LanLink::decode(link, &decoded) && decoded.hostId == accountHost()
                && !accountContainer().isEmpty() && lan.join(link, nearby->deviceId(), nearby->deviceName());
        }, [this] { lan.stop(); }, q);
        QObject::connect(account->manager()->account(), &iisacc::accounts::Account::changed, q, [this] { update(); });
        QObject::connect(account, &AccountSession::changed, q, [this] { update(); });
        QObject::connect(account, &AccountSession::pairingCredentialsChanged, q, [this] { update(); });
        QObject::connect(account, &AccountSession::pairingStateRestored, q, [this] { update(); });
        QObject::connect(account, &AccountSession::pairingCredentialsRequired, account, &AccountSession::requestPairingCredentials);
        QObject::connect(account, &AccountSession::sessionEnding, q, [this] { transportStop(); });
        // AccountSession is borrowed and may end before this Client. QObject
        // clears the guarded account pointer before this direct notification;
        // stop never dereferences the account whose members are being destroyed.
        QObject::connect(account, &QObject::destroyed, q, [this] {
            message = "The Society account session is unavailable.";
            q->stop();
        });
        QObject::connect(nearby.get(), &NearbyDevices::identityEnding, &lan, &iiWebServer::LanPeer::stop);
        QObject::connect(nearby.get(), &NearbyDevices::changed, q, [this] { peers(); });
    }
    void transportStop() {
        const QPointer<Client> alive(q);
        // Cancellation callbacks can end the borrowed account and reenter
        // stop. The original teardown remains responsible for its resources.
        if (stoppingTransport) return;
        stoppingTransport = true;
        const auto guard = qScopeGuard([this, alive] { if (alive) stoppingTransport = false; });
        setManagedDiscovery(false);
        if (!alive) return;
        online = false;
        if (!clearDrive("host_disconnected")) return;
        hostRequests.clear();
        sync.closeAndWait();
        if (!alive) return;
        if (nearby) nearby->clear();
        if (!alive) return;
        lan.stop();
        if (!alive) return;
        relay.stop();
        if (!alive) return;
        server = QUrl(); credential.clear(); managedRelay = false;
        lease.reset();
    }
    // This Client borrows the account. Each runtime's registration is released
    // independently, including during logout and destruction.
    void setManagedDiscovery(bool enabled) {
        const QPointer<Client> alive(q);
        const QPointer<AccountSession> session(account);
        if (!session) { managedDiscoveryOwned = false; return; }
        if (managedDiscoveryOwned == enabled) return;
        const bool accepted = session->setManagedRelayDiscoveryEnabled(q, enabled);
        if (!alive) return;
        if (!session || account != session) { managedDiscoveryOwned = false; return; }
        if (accepted) managedDiscoveryOwned = enabled;
    }
    // A route change invalidates in-flight requests before another transport is
    // selected. A possibly committed write is never replayed on the new route.
    void selectRelay(const QUrl &url, const QByteArray &proof, bool managed,
                     const QString &peerId, const QString &name) {
        const QPointer<Client> alive(q);
        if (server == url && credential == proof && managedRelay == managed) return;
        // A disconnected LAN may already have cleared online before the
        // fallback starts. Retire that synchronization generation as well.
        if (online || !server.isEmpty() || !url.isEmpty()) {
            online = false;
            if (!clearDrive("host_disconnected")) return;
            if (!alive || !active || !account) return;
            hostRequests.clear(); sync.close();
            if (!alive || !active || !account) return;
        }
        relay.stop();
        if (!alive || !active || !account) return;
        server = url; credential = proof; managedRelay = managed;
        if (server.isEmpty()) return;
        if (!relay.requireDeviceBinding(managed)) {
            server = QUrl(); credential.clear(); managedRelay = false; return;
        }
        iiWebServer::PeerOptions options;
        options.relayUrl = server; options.credential = proof; options.peerId = peerId; options.name = name.left(128);
        options.service = "com.iisacc.society.files"; options.hostFiles = false; options.localHostingEnabled = false;
        if (!relay.start(options, [this](const QString &peer, const QJsonObject &payload) { return sync.handle(peer, payload); })) {
            server = QUrl(); credential.clear(); managedRelay = false;
        }
    }
    QString accountHost() const { return account && account->signedIn() ? account->manager()->account()->societyContainerDrive().value("hostDeviceId").toString() : QString(); }
    QString accountContainer() const { return account && account->signedIn() ? account->manager()->account()->societyContainerDrive().value("containerId").toString() : QString(); }
    void peers() {
        const QPointer<Client> alive(q);
        if (!active || !account || !account->signedIn() || (!direct && (!lease || !lease->isLocked()))) return;
        if (local) {
            const bool wasOnline = online; online = sync.available();
            if (wasOnline && !online && !clearDrive("host_disconnected")) return;
            if (!alive || !active || !account) return;
            if (!wasOnline && online) { refreshHost(); if (!alive || !active || !account) return; }
            message = online ? "Using the local Society host drive."
                : sync.errorString().isEmpty() ? "Opening the local Society host drive." : sync.errorString();
            emit q->changed(); return;
        }
        const auto host = accountHost(); QStringList authorized;
        if (server.isEmpty()) {
            if (nearby->authenticated() && lan.connected() && lan.pairedDeviceIds().contains(host)) authorized.append(host);
        } else if (relay.isReady() && relay.accountId() == account->manager()->account()->sub()) {
            for (const auto &value : relay.peers()) if (value.toObject().value("peerId") == host) authorized.append(host);
        }
        if (host.isEmpty() || accountContainer().isEmpty()) authorized.clear();
        if (!direct) { sync.setPeers(authorized, authorized, host, accountContainer()); if (!alive || !active || !account) return; }
        const bool wasOnline = online;
        online = !authorized.isEmpty();
        if (wasOnline && !online && !clearDrive("host_disconnected")) return;
        if (!alive || !active || !account) return;
        if (!wasOnline && online) { refreshHost(); if (!alive || !active || !account) return; }
        if (nearby && online) { nearby->resumeHost({}, {}); if (!alive || !active || !account) return; }
        message = authorized.isEmpty() ? "Waiting for the Society host." : "Connected to the Society host.";
        if (authorized.isEmpty() && server.isEmpty() && pairing) message = pairing->status();
        if (authorized.isEmpty() && !server.isEmpty() && !relay.errorString().isEmpty()) message = relay.errorString();
        if (authorized.isEmpty() && server.isEmpty() && !lan.errorString().isEmpty()) message = lan.errorString();
        emit q->changed();
    }
    void update() {
        if (!active || !account || updating) return;
        const QPointer<Client> alive(q);
        updating = true;
        const auto guard = qScopeGuard([this, alive] { if (alive) updating = false; });
        if (!account->signedIn()) { transportStop(); if (!alive || !active || !account) return; message = "Sign in to Society on this device to connect to its host."; emit q->changed(); return; }
        if (registeredHost != accountHost() || registeredContainer != accountContainer()) {
            registeredHost = accountHost(); registeredContainer = accountContainer(); transportStop();
            if (!alive || !active || !account) return;
        }
        if (lan.connected() && (!SocietyPairingCredentials::valid(account->pairingCredentials()) || !lan.pairedDeviceIds().contains(accountHost()))) {
            lan.stop(); if (!alive || !active || !account) return;
        }
        const auto scope = account->storageScope();
        if (scope != binding.value("scope").toString()) { transportStop(); if (!alive || !active || !account) return; message = "The Society storage belongs to a different account."; emit q->changed(); return; }
        const auto device = account->manager()->deviceInfo();
        if (!direct && !accountHost().isEmpty() && accountHost() == device.value("id").toString()) {
            transportStop(); if (!alive || !active || !account) return; message = "Use connectHost() to access this device's registered Society drive."; emit q->changed(); return;
        }
        if (direct && !accountHost().isEmpty() && accountHost() == device.value("id").toString()) {
            const auto storage = iiSocietyContainer::SharedStorage::open();
            const bool valid = storage && storage->drive().identifier() == accountContainer()
                && iiSocietyHelper::Sync::Replica::binding(storage->drive().rootPath()).isEmpty()
                && iiSocietyHelper::Sync::Replica::primaryHost(storage->drive().rootPath(), scope) == accountHost();
            if (!valid) {
                transportStop(); if (!alive || !active || !account) return; local = true;
                message = "The registered local Society host container is unavailable."; emit q->changed(); return;
            }
            const auto root = storage->drive().rootPath();
            if (!local || container != root) { transportStop(); if (!alive || !active || !account) return; local = true; container = root; }
            sync.openHostAccess(container, scope);
            if (!alive || !active || !account) return;
            sync.setPeers({QStringLiteral("local-application")}, {});
            if (!alive || !active || !account) return;
            peers(); return;
        }
        if (local) { transportStop(); if (!alive || !active || !account) return; local = false; container.clear(); }
        if (!direct) {
            if (!lease) {
                lease = std::make_unique<iiFileProvider::LockFile>(QDir(container).filePath(".society-sync/client-session.lock"));
                lease->setStaleLockTime(0);
            }
            if (!lease->isLocked() && !lease->tryLock()) { message = "Waiting for the other Society session to finish."; emit q->changed(); return; }
        }
        const auto name = device.value("name").toString().isEmpty() ? QSysInfo::machineHostName() : device.value("name").toString();
        const auto peerId = direct ? directPeerId : device.value("id").toString();
        const QUrl configured(account->serverConfiguration().value("url").toString());
        if (configured.isEmpty()) {
            nearby->setIdentity(scope, peerId, name, device.value("type").toString(), false);
            if (!alive || !active || !account) return;
            nearby->setCredentials(account->pairingCredentials(), false, accountHost());
            if (!alive || !active || !account) return;
            pairing->setEnabled(account->automaticPairingEnabled());
            if (!alive || !active || !account) return;
            if (pairing->enabled() && !lan.connected())
                nearby->resumeHost(accountHost(), account->savedHostConnection().value("routes").toArray());
            else nearby->resumeHost({}, {});
            if (!alive || !active || !account) return;
            account->requestPairingCredentials();
            if (!alive || !active || !account) return;
            const bool lanReady = nearby->authenticated() && lan.connected() && lan.pairedDeviceIds().contains(accountHost());
            const bool hasAdvertisedRelay = !account->pairingCredentials().value("relayEndpoint").toString().trimmed().isEmpty();
            const bool registered = !accountHost().isEmpty() && !accountContainer().isEmpty();
            setManagedDiscovery(pairing->enabled() && registered && (hasAdvertisedRelay || !lanReady));
            if (!alive || !active || !account) return;
            const auto discovered = pairing->enabled() && registered && !lanReady ? account->managedRelayUrl() : QUrl{};
            const auto proof = discovered.isEmpty() ? QByteArray{} : account->managedRelayCredential(discovered);
            const auto selected = proof.isEmpty() ? QUrl{} : discovered;
            selectRelay(selected, proof, !selected.isEmpty(), device.value("id").toString(), name);
            if (!alive || !active || !account) return;
        } else {
            setManagedDiscovery(false);
            if (!alive || !active || !account) return;
            pairing->setEnabled(false); if (!alive || !active || !account) return;
            nearby->clear(); if (!alive || !active || !account) return;
            const bool valid = configured.isValid() && !configured.host().isEmpty() && configured.userInfo().isEmpty()
                && !configured.hasQuery() && !configured.hasFragment()
                && (configured.scheme() == "wss" || (configured.scheme() == "ws" && QHostAddress(configured.host()).isLoopback()));
            const auto proof = account->relayCredential();
            if (!valid || proof.isEmpty()) {
                selectRelay({}, {}, false, {}, {});
                if (!alive || !active || !account) return;
                message = "The saved Society server session is unavailable."; emit q->changed(); return;
            }
            lan.stop(); if (!alive || !active || !account) return;
            selectRelay(configured, proof, false, peerId, name);
            if (!alive || !active || !account) return;
        }
        if (!direct) { sync.open(container, scope); if (!alive || !active || !account) return; }
        peers();
    }
};
Client::Client(QObject *parent) : Client(nullptr, nullptr, parent) {}
Client::Client(AccountSession *account, DiscoveryService *discovery, QObject *parent)
    : Client(account, discovery, QHostAddress::AnyIPv4, parent) {}
Client::Client(AccountSession *account, DiscoveryService *discovery, QHostAddress bindAddress, QObject *parent)
    : QObject(parent), d(std::make_unique<Private>(this, account, discovery, bindAddress)) {}
Client::~Client() {
    // Do not retain an account-destruction callback into Private while the
    // Client's own members and any internally owned account are being torn down.
    if (d->account) QObject::disconnect(d->account, nullptr, this, nullptr);
    stop();
}
bool Client::start(const QString &container) {
    // Teardown owns the previous transport until its callbacks have returned.
    // A caller can retry after stop() completes instead of opening inside it.
    if (d->stoppingTransport) return false;
    if (d->active && !d->direct && d->container == container) return true;
    const QPointer<Client> alive(this);
    const auto revision = d->lifecycle + 1;
    stop();
    if (!alive || alive->d->lifecycle != revision) return false;
    d->direct = false; d->local = false;
    const auto storage = iiSocietyContainer::SharedStorage::open(container);
    if (!storage) { d->message = "Open the Society storage map on this device first."; emit changed(); return false; }
    d->container = storage->drive().rootPath(); d->binding = iiSocietyHelper::Sync::Replica::binding(d->container);
    if (d->binding.isEmpty()) {
        d->message = "Using the local Society host storage."; emit changed();
        return alive && alive->d->lifecycle == revision;
    }
    d->active = true; d->initialize(); d->timer.start(); d->update();
    return alive && alive->d->lifecycle == revision && alive->d->active;
}
bool Client::connectHost() {
    if (d->stoppingTransport) return false;
    if (d->active && d->direct && d->account && d->account->signedIn()
        && d->binding.value("scope").toString() == d->account->storageScope()) return true;
    const QPointer<Client> alive(this);
    const auto revision = d->lifecycle + 1;
    stop(); if (!alive || alive->d->lifecycle != revision) return false;
    d->initialize();
    if (!d->account || !d->account->signedIn() || d->accountHost().isEmpty() || d->accountContainer().isEmpty()) {
        d->message = "Sign in with an account that has a registered Society host."; emit changed(); return false;
    }
    d->direct = true; d->container.clear(); d->binding = {{"scope", d->account->storageScope()}};
    d->active = true; d->timer.start(); d->update();
    return alive && alive->d->lifecycle == revision && alive->d->active;
}
void Client::stop() {
    const QPointer<Client> alive(this);
    const bool wasActive = d->active;
    ++d->lifecycle; d->active = false; d->timer.stop();
    // The outer call owns an in-progress teardown or notification. If an
    // observer has already started a new active run, still close that run.
    if (d->stoppingTransport || (d->notifyingStop && !wasActive)) return;
    d->transportStop();
    if (!alive || alive->d->notifyingStop) return;
    d->notifyingStop = true;
    const auto guard = qScopeGuard([alive] { if (alive) alive->d->notifyingStop = false; });
    emit changed();
}
void Client::synchronizeNow() {
    const QPointer<Client> alive(this);
    d->update();
    if (!alive || !d->active) return;
    if (d->direct) d->refreshHost(); else d->sync.synchronizeNow();
}
Sync::Status &Client::synchronizationStatus() { return d->sync.status(); }
QString Client::status() const { return d->message; }
bool Client::connected() const {
    return d->active && d->online && d->account && d->account->signedIn()
        && d->registeredHost == d->accountHost() && d->registeredContainer == d->accountContainer()
        && d->binding.value("scope").toString() == d->account->storageScope();
}
iiSocietyContainer::Container *Client::container() const { return &d->mirror; }
QJsonObject Client::hostBinding() const {
    return connected() ? QJsonObject{{"scope", d->account->storageScope()},
        {"host", d->accountHost()}, {"container", d->accountContainer()}} : QJsonObject{};
}
QVariantList Client::hostSections() const { return d->sections; }
void Client::refreshContainer() { d->refreshHost(); }
QString Client::listHostDirectory(const QString &path, const QString &cursor, const QString &version) {
    if (!drivePath(path, true) || (!cursor.isEmpty() && (cursor.contains('/') || !drivePath(path + '/' + cursor) || version.isEmpty()))) return {};
    QJsonObject message{{"action", "drive.list"}, {"path", path}};
    if (!cursor.isEmpty()) message.insert("cursor", cursor);
    if (!version.isEmpty()) message.insert("version", version);
    return d->requestDrive(message);
}
QString Client::statHostEntry(const QString &path) {
    return drivePath(path) ? d->requestDrive({{"action", "drive.stat"}, {"path", path}}) : QString{};
}
QString Client::inspectHostFile(const QString &path) {
    if (!drivePath(path) || !path.contains('/') || !connected() || d->inspections.size() >= 8) return {};
    auto state = std::make_shared<Private::Inspection>();
    state->id = QUuid::createUuid().toString(QUuid::WithoutBraces); state->path = path;
    d->inspections.insert(state->id, state);
    QTimer::singleShot(0, this, [this, state] { d->inspectPage(state); });
    QTimer::singleShot(30000, this, [this, id = state->id] {
        if (const auto pending = d->inspections.value(id)) d->finishInspection(pending, driveError("host_request_timeout"));
    });
    return state->id;
}
QString Client::readHostFile(const QString &path, qint64 offset, const QString &version) {
    if (!drivePath(path) || !path.contains('/') || offset < 0 || offset > 9007199254740991LL || version.size() > 256) return {};
    QJsonObject message{{"action", "drive.read"}, {"path", path}, {"offset", QString::number(offset)}};
    if (!version.isEmpty()) message.insert("version", version);
    return d->requestDrive(message);
}
QString Client::writeHostFile(const QString &path, const QByteArray &data) {
    if (!drivePath(path) || !path.contains('/') || data.size() > iiSocietyHelper::Sync::Replica::ChunkBytes) return {};
    return d->requestDrive({{"action", "drive.write"}, {"path", path}, {"data", QString::fromLatin1(data.toBase64())}});
}
QString Client::createHostDirectory(const QString &path) {
    return drivePath(path) && path.contains('/') ? d->requestDrive({{"action", "drive.mkdir"}, {"path", path}}) : QString{};
}
QString Client::requestHost(const QJsonObject &payload) {
    if (!connected() || d->local || d->hostRequests.size() >= 64 || payload.value("op") != "society.generation") return {};
    const auto host = d->accountHost();
    const auto id = d->server.isEmpty() ? d->lan.request(host, payload) : d->relay.request(host, payload);
    if (!id.isEmpty()) {
        d->hostRequests.insert(id);
        QTimer::singleShot(30000, this, [this, id] { d->hostRequests.remove(id); });
    }
    return id;
}
}
