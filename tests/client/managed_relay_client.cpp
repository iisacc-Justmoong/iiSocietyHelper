#include "../TestWorkspace.h"
#include <iiSocietyHelper/Client.h>
#include <iiSocietyHelper/FileDownload.h>
#include <iiSocietyHelper/FileHost.h>
#include <iiSocietyHelper/LocalClient.h>
#include <iiSocietyHelper/LocalService.h>
#include <iiSocietyHelper.h>
#include <iiSocietyHelper/GroupSessionStore.h>
#include <QScopeGuard>
#include <iiSocietyHelper/PairingCredentials.h>
#include <iiSocietyHelper/AccountSession.h>
#include <iiSocietyHelper/NearbyDevices.h>
#include <iiSocietyHelper/AutomaticPairing.h>
#include <iiSocietyHelper/Sync/Sync.h>
#include <Container.h>
#include <StorageMap.h>
#include "AccountServer.h"
#include "MemorySessionStore.h"
#include "FakeDiscoveryService.h"
#include "PairingCredentialsFixture.h"
#include "../../src/Client/LocalFrame.h"
#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QLockFile>
#include <QLocalSocket>
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include <QCoreApplication>
#include <QEvent>
#include <QTemporaryDir>
#include <QImage>
#include <QBuffer>
#include <filesystem>
#include <utility>
#include <iiFileProviderPresentation.h>
class ManagedRelayClientTests : public QObject {
    template <typename Recorder>
    static QJsonObject driveResponse(Recorder &responses, const QString &id) {
        const auto find = [&]() {
            for (const auto &row : responses) if (row[0].toString() == id) return row[1].toJsonObject();
            return QJsonObject();
        };
        if (id.isEmpty() || !helper_ctest::waitFor([&] { return !find().isEmpty(); }, 30000))
            return QJsonObject{{"ok", false}, {"error", "test_response_timeout"}};
        return find();
    }
public:
    // Only an unambiguous endpoint from the current verified account may
    // become a managed connection; invalid advertisements expose no URL.
    void managedRelayUrlRejectsAmbiguousAdvertisements() {
        AccountServer authority; CTEST_CHECK(authority.server.listen(QHostAddress::LocalHost));
        authority.relayPath = "/Account/SocietyRelay";
        MemorySessionStore state; AccountSession account(authority.url(), &state, nullptr);
        CTEST_CHECK(account.login("builder@example.com", "FixtureOnly1!")); CTEST_WAIT_DEFAULT(account.signedIn() && !account.busy());
        account.setManagedRelayDiscoveryEnabled(true);
        auto expected = authority.url(); expected.setScheme("ws"); expected.setPath(authority.relayPath);
        CTEST_WAIT_VERIFY(account.managedRelayUrl() == expected, 5000);
        auto *timer = account.findChild<QTimer *>(QStringLiteral("AccountSession.managedRelayDiscovery")); CTEST_CHECK(timer);
        for (const auto &invalid : {QString("//unrelated.invalid/relay"), QString("/Account/../Relay"),
                                   QString("/Account/%2e%2e/Relay"), QString("/Account/Relay?value=x"),
                                   QString("wss://unrelated.invalid/Relay")}) {
            authority.relayPath = invalid; timer->start(1);
            CTEST_WAIT_VERIFY(account.pairingCredentials().value("relayEndpoint").toString() == invalid, 5000);
            CTEST_CHECK(account.managedRelayUrl().isEmpty());
        }
        account.setManagedRelayDiscoveryEnabled(false);
    }

    // Shared account discovery survives individual runtime owners and releases
    // its timer only after both explicit owners and the legacy switch end.
    void managedRelayDiscoveryTracksIndependentOwners() {
        AccountServer authority; CTEST_CHECK(authority.server.listen(QHostAddress::LocalHost));
        MemorySessionStore state; AccountSession account(authority.url(), &state, nullptr);
        CTEST_CHECK(account.login("builder@example.com", "FixtureOnly1!")); CTEST_WAIT_DEFAULT(account.signedIn() && !account.busy());
        auto *timer = account.findChild<QTimer *>(QStringLiteral("AccountSession.managedRelayDiscovery")); CTEST_CHECK(timer);
        auto first = std::make_unique<QObject>(); auto second = std::make_unique<QObject>();
        CTEST_CHECK(account.setManagedRelayDiscoveryEnabled(first.get(), true));
        CTEST_CHECK(account.setManagedRelayDiscoveryEnabled(second.get(), true));
        CTEST_WAIT_DEFAULT(timer->isActive());
        first.reset(); CTEST_CHECK(timer->isActive());
        account.setManagedRelayDiscoveryEnabled(true);
        CTEST_CHECK(account.setManagedRelayDiscoveryEnabled(second.get(), false)); CTEST_CHECK(timer->isActive());
        CTEST_CHECK(account.setManagedRelayDiscoveryEnabled(second.get(), true));
        account.setManagedRelayDiscoveryEnabled(false); CTEST_CHECK(timer->isActive());
        second.reset(); CTEST_WAIT_DEFAULT(!timer->isActive());
    }

    // Independent clients must discover the account-managed relay themselves,
    // retain separate requests, and share discovery lifetime safely.
    void independentClientsDiscoverTheDeviceBoundRelay() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY)) + QStringLiteral("/managed-direct-host-XXXXXX.societycontainer")));
        const auto drive = iiSocietyContainer::SocietyDrive::create(hostRoot.path()); CTEST_CHECK(drive);
        QFile file(hostRoot.filePath("Files/managed.txt")); CTEST_CHECK(file.open(QIODevice::WriteOnly));
        CTEST_COMPARE(file.write("managed account relay"), qint64(21)); file.close();

        AccountServer authority; CTEST_CHECK(authority.server.listen(QHostAddress::LocalHost)); CTEST_CHECK(!authority.profile.isEmpty());
        const auto hostId = QString(64, '1'), deviceId = QString(64, '2');
        authority.profile.insert("societyContainerDrive", QJsonObject{{"hostDeviceId", hostId}, {"containerId", drive->identifier()},
            {"revision", "1d02e288-9704-4c5a-979e-f9b60d1799ca"}, {"imagePath", hostRoot.path()}});
        MemorySessionStore state; AccountSession account(authority.url(), &state, nullptr);
        auto device = account.manager()->deviceInfo(); device["id"] = deviceId;
        CTEST_CHECK(account.manager()->setDeviceInfo(device));
        CTEST_CHECK(account.login("builder@example.com", "FixtureOnly1!"));
        CTEST_WAIT_DEFAULT(account.signedIn() && !account.busy());
        bool refreshed = false;
        CTEST_WAIT_DEFAULT(refreshed || (refreshed = account.manager()->refreshContainerDrive()));
        CTEST_WAIT_COMPARE(account.manager()->account()->societyContainerDrive().value("hostDeviceId").toString(), hostId);
        account.requestPairingCredentials(); CTEST_WAIT_DEFAULT(!account.pairingCredentials().isEmpty());
        CTEST_CHECK(!account.pairingCredentials().contains("relayEndpoint"));

        int clientVerifications = 0;
        iiWebServer::DeviceAuthenticator verify = [&](const QByteArray &credential, iiWebServer::DeviceAuthCompletion done) {
            const auto id = credential == "host-token" ? hostId
                : credential.contains("iisacc_auth_id=fixture-id") ? deviceId : QString();
            if (id == deviceId) ++clientVerifications;
            done({{id.isEmpty() ? QString() : authority.profile.value("sub").toString(),
                   QDateTime::currentDateTimeUtc().addSecs(60)}, id});
        };
        iiWebServer::RelayServer relay(verify, iiWebServer::RelayServer::DeviceBound);
        CTEST_CHECK(relay.listen(iiWebServer::Address::loopback()));
        authority.relayPort = relay.port(); authority.relayPath = "/Account/SocietyRelay";
        QTemporaryDir replicaRoot((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY)) + QStringLiteral("/managed-replica-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(replicaRoot.path()));
        {
            iiSocietyHelper::Sync::Replica source, destination;
            CTEST_CHECK(source.open(hostRoot.path(), authority.scope())); CTEST_CHECK(destination.open(replicaRoot.path(), authority.scope()));
            iiSocietyHelper::Sync::Synchronizer initial(&destination);
            initial.setContentPolicy(iiSocietyHelper::Sync::Synchronizer::ContentPolicy::MetadataFirst);
            helper_ctest::SignalRecorder done(&initial, &iiSocietyHelper::Sync::Synchronizer::finished);
            connect(&initial, &iiSocietyHelper::Sync::Synchronizer::requestReady, this, [&](auto id, auto, auto wire) {
                initial.receive(id, {{"ok", true}, {"result", source.handle(deviceId, wire.value("message").toObject())}});
            });
            CTEST_CHECK(initial.start(hostId)); CTEST_WAIT_COMPARE(done.size(), 1); CTEST_CHECK(done[0][1].toBool());
        }
        iiSocietyHelper::Sync::Controller hosting({}); hosting.open(hostRoot.path(), authority.scope());
        CTEST_WAIT_DEFAULT(hosting.available()); hosting.setPeers({deviceId}, {});
        iiWebServer::Peer host; CTEST_CHECK(host.requireDeviceBinding(true));
        iiWebServer::PeerOptions options;
        options.relayUrl = QUrl(QString("ws://127.0.0.1:%1").arg(relay.port())); options.credential = "host-token";
        options.peerId = hostId; options.name = "Society host"; options.service = "com.iisacc.society.files";
        options.localEnabled = false;
        int relayWrites = 0, relayStats = 0, lanWrites = 0, lanStats = 0;
        QSet<QString> authorized{deviceId};
        const auto handle = [&](const QString &peer, const QJsonObject &payload) {
            authorized.insert(peer); hosting.setPeers(authorized.values(), {});
            return hosting.handle(peer, payload);
        };
        CTEST_CHECK(host.start(options, [&](const QString &peer, const QJsonObject &payload) {
            const auto message = payload.value("message").toObject();
            if (message.value("action") == "drive.stat" && message.value("path") == "files/managed.txt") ++relayStats;
            if (message.value("action") == "drive.write" && message.value("path") == "files/switch.txt") {
                ++relayWrites;
                if (relayWrites == 1) {
                    // Simulate an accepted publication whose reply is still
                    // pending when the preferred route changes.
                    QFile committed(hostRoot.filePath("Files/switch.txt"));
                    if (!committed.open(QIODevice::WriteOnly) || committed.write("committed") != 9)
                        return QJsonObject{{"ok", false}, {"error", "fixture_write_failed"}};
                }
                return QJsonObject{{"ok", true}, {"pending", true}};
            }
            return handle(peer, payload);
        }));
        CTEST_WAIT_DEFAULT(host.isReady());

        FakeDiscoveryService firstDiscovery, secondDiscovery, replicaDiscovery;
        iiSocietyHelper::Client first(&account, &firstDiscovery, QHostAddress::LocalHost);
        iiSocietyHelper::Client second(&account, &secondDiscovery, QHostAddress::LocalHost);
        iiSocietyHelper::Client replica(&account, &replicaDiscovery, QHostAddress::LocalHost);
        CTEST_CHECK(first.connectHost()); CTEST_CHECK(second.connectHost()); CTEST_CHECK(replica.start(replicaRoot.path()));
        auto *timer = account.findChild<QTimer *>(QStringLiteral("AccountSession.managedRelayDiscovery"));
        CTEST_CHECK(timer); CTEST_WAIT_VERIFY(timer->isActive(), 3000);
        CTEST_WAIT_VERIFY(first.connected() && second.connected() && replica.connected(), 20000);
        CTEST_CHECK(account.serverConfiguration().isEmpty());
        CTEST_COMPARE(account.pairingCredentials().value("relayEndpoint").toString(), authority.relayPath);
        helper_ctest::SignalRecorder firstResponses(&first, &iiSocietyHelper::Client::hostDriveResponse);
        helper_ctest::SignalRecorder secondResponses(&second, &iiSocietyHelper::Client::hostDriveResponse);
        const auto firstResult = driveResponse(firstResponses, first.statHostEntry("files/managed.txt"));
        const auto secondResult = driveResponse(secondResponses, second.statHostEntry("files/managed.txt"));
        CTEST_CHECK(firstResult.value("ok").toBool()); CTEST_CHECK(secondResult.value("ok").toBool());
        CTEST_COMPARE(firstResult.value("path").toString(), "files/managed.txt");
        CTEST_COMPARE(secondResult.value("path").toString(), "files/managed.txt");
        QFile replicaFile(replicaRoot.filePath("Files/from-replica.txt")); CTEST_CHECK(replicaFile.open(QIODevice::WriteOnly));
        CTEST_COMPARE(replicaFile.write("replica edit"), qint64(12)); replicaFile.close(); replica.synchronizeNow();
        CTEST_WAIT_VERIFY(QFileInfo::exists(hostRoot.filePath("Files/from-replica.txt")), 30000);
        QFile uploaded(hostRoot.filePath("Files/from-replica.txt")); CTEST_CHECK(uploaded.open(QIODevice::ReadOnly));
        CTEST_COMPARE(uploaded.readAll(), QByteArray("replica edit"));

        const auto uncertain = first.writeHostFile("files/switch.txt", QByteArray("committed"));
        CTEST_CHECK(!uncertain.isEmpty()); CTEST_WAIT_DEFAULT(relayWrites > 0);
        FakeDiscoveryService hostDiscovery; hostDiscovery.publishDepartures = firstDiscovery.publishDepartures = true;
        NearbyDevices hostNearby(&hostDiscovery, QHostAddress::LocalHost);
        iiWebServer::LanPeer hostLan;
        hostLan.setPairingAuthentication([&](const QByteArray &context) { return SocietyPairingCredentials::sign(account.pairingCredentials(), context); },
            [&](const QByteArray &context, const QJsonObject &proof) { return SocietyPairingCredentials::verify(account.pairingCredentials(), context, proof); });
        AutomaticPairing hostPairing(&hostNearby, &hostLan, [&] {
            return hostLan.hosting() || hostLan.startHost(hostId, "Society host", [&](const QString &peer, const QJsonObject &payload) {
                if (payload.value("op") == "list") return QJsonObject{{"ok", true}, {"entries", QJsonArray()}};
                const auto message = payload.value("message").toObject();
                if (message.value("action") == "drive.write" && message.value("path") == "files/switch.txt") ++lanWrites;
                if (message.value("action") == "drive.stat" && message.value("path") == "files/managed.txt") ++lanStats;
                return handle(peer, payload);
            }, {"127.0.0.1"}, iiWebServer::Address::loopback());
        }, [](auto) { return false; }, [&] { hostLan.stop(); });
        hostNearby.setIdentity(authority.scope(), hostId, "Society host", "pc", true);
        hostNearby.setCredentials(account.pairingCredentials(), true, hostId); CTEST_CHECK(hostNearby.authenticated());
        QTimer announcements;
        connect(&announcements, &QTimer::timeout, this, [&] {
            if (!firstDiscovery.record.isEmpty()) firstDiscovery.announceTo(hostDiscovery);
            if (!hostDiscovery.record.isEmpty()) hostDiscovery.announceTo(firstDiscovery);
        });
        announcements.start(50);
        CTEST_WAIT_VERIFY(!hostLan.pairedDeviceIds().isEmpty() && first.connected(), 20000);
        const auto interrupted = driveResponse(firstResponses, uncertain);
        CTEST_COMPARE(interrupted.value("error").toString(), "host_disconnected");
        CTEST_CHECK(driveResponse(firstResponses, first.statHostEntry("files/managed.txt")).value("ok").toBool());
        CTEST_CHECK(lanStats > 0); CTEST_COMPARE(lanWrites, 0);
        QFile committed(hostRoot.filePath("Files/switch.txt")); CTEST_CHECK(committed.open(QIODevice::ReadOnly));
        CTEST_COMPARE(committed.readAll(), QByteArray("committed"));

        // If the authenticated LAN route disappears, the same client returns
        // to its account-discovered device-bound relay without another input.
        const auto beforeReconnect = clientVerifications;
        announcements.stop(); hostPairing.setEnabled(false); hostLan.stop();
        CTEST_WAIT_VERIFY(clientVerifications > beforeReconnect && first.connected(), 20000);
        const auto beforeRelayStat = relayStats;
        CTEST_CHECK(driveResponse(firstResponses, first.statHostEntry("files/managed.txt")).value("ok").toBool());
        CTEST_CHECK(relayStats > beforeRelayStat); CTEST_COMPARE(lanWrites, 0);

        account.setManagedRelayDiscoveryEnabled(true);
        first.stop(); account.setManagedRelayDiscoveryEnabled(false);
        CTEST_CHECK(timer->isActive()); CTEST_CHECK(second.connected());
        CTEST_CHECK(driveResponse(secondResponses, second.statHostEntry("files/managed.txt")).value("ok").toBool());
        second.stop(); CTEST_CHECK(timer->isActive()); CTEST_CHECK(replica.connected());
        replica.stop(); CTEST_WAIT_DEFAULT(!timer->isActive());

        // Consumers may release a Client in its failed-request callback. The
        // route transition must not touch the destroyed owner afterwards.
        FakeDiscoveryService retiringDiscovery;
        auto retiring = std::make_unique<iiSocietyHelper::Client>(&account, &retiringDiscovery, QHostAddress::LocalHost);
        CTEST_CHECK(retiring->connectHost()); CTEST_WAIT_VERIFY(retiring->connected(), 20000);
        const auto beforeRetiringWrite = relayWrites;
        const auto pending = retiring->writeHostFile("files/switch.txt", QByteArray("committed")); CTEST_CHECK(!pending.isEmpty());
        connect(retiring.get(), &iiSocietyHelper::Client::hostDriveResponse, this,
            [&](const QString &id, const QJsonObject &reply) {
                if (id == pending && reply.value("error") == "host_disconnected") retiring.reset();
            });
        CTEST_WAIT_VERIFY(relayWrites > beforeRetiringWrite, 5000);
        account.setAutomaticPairingEnabled(false);
        // The public synchronous refresh may itself emit the cancellation
        // callback that releases its Client.
        retiring->synchronizeNow();
        CTEST_WAIT_VERIFY(!retiring, 5000);
        CTEST_WAIT_DEFAULT(!timer->isActive());
        announcements.stop(); hostLan.stop();
        hosting.closeAndWait(); host.stop(); relay.stop();
    }

    // An account is borrowed by each Client. Losing that owner must retire
    // every connection and pending request even if one failure callback also
    // destroys its Client synchronously.
    void accountDestructionStopsBorrowedClientsAndCancelsRequests() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                                + QStringLiteral("/account-lifetime-host-XXXXXX.societycontainer")));
        const auto drive = iiSocietyContainer::SocietyDrive::create(hostRoot.path()); CTEST_CHECK(drive);
        AccountServer authority; CTEST_CHECK(authority.server.listen(QHostAddress::LocalHost));
        const auto hostId = QString(64, '1'), deviceId = QString(64, '2');
        authority.profile.insert("societyContainerDrive", QJsonObject{{"hostDeviceId", hostId},
            {"containerId", drive->identifier()}, {"revision", "1d02e288-9704-4c5a-979e-f9b60d1799ca"},
            {"imagePath", hostRoot.path()}});
        iiWebServer::DeviceAuthenticator verify = [&](const QByteArray &credential, iiWebServer::DeviceAuthCompletion done) {
            const auto id = credential == "host-token" ? hostId
                : (credential == "replacement-token" || credential.contains("iisacc_auth_id=fixture-id")) ? deviceId : QString();
            done({{id.isEmpty() ? QString() : authority.profile.value("sub").toString(),
                   QDateTime::currentDateTimeUtc().addSecs(60)}, id});
        };
        iiWebServer::RelayServer relay(verify, iiWebServer::RelayServer::DeviceBound);
        CTEST_CHECK(relay.listen(iiWebServer::Address::loopback()));
        authority.relayPort = relay.port(); authority.relayPath = "/Account/SocietyRelay";
        MemorySessionStore state;
        auto account = std::make_unique<AccountSession>(authority.url(), &state, nullptr);
        auto device = account->manager()->deviceInfo(); device["id"] = deviceId;
        CTEST_CHECK(account->manager()->setDeviceInfo(device));
        CTEST_CHECK(account->login("builder@example.com", "FixtureOnly1!"));
        CTEST_WAIT_DEFAULT(account->signedIn() && !account->busy());
        bool refreshed = false;
        CTEST_WAIT_DEFAULT(refreshed || (refreshed = account->manager()->refreshContainerDrive()));
        CTEST_WAIT_COMPARE(account->manager()->account()->societyContainerDrive().value("hostDeviceId").toString(), hostId);

        QTemporaryDir replicaRoot((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                                   + QStringLiteral("/account-lifetime-replica-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(replicaRoot.path()));
        {
            iiSocietyHelper::Sync::Replica source, destination;
            CTEST_CHECK(source.open(hostRoot.path(), authority.scope())); CTEST_CHECK(destination.open(replicaRoot.path(), authority.scope()));
            iiSocietyHelper::Sync::Synchronizer initial(&destination);
            initial.setContentPolicy(iiSocietyHelper::Sync::Synchronizer::ContentPolicy::MetadataFirst);
            helper_ctest::SignalRecorder done(&initial, &iiSocietyHelper::Sync::Synchronizer::finished);
            connect(&initial, &iiSocietyHelper::Sync::Synchronizer::requestReady, this, [&](auto id, auto, auto wire) {
                initial.receive(id, {{"ok", true}, {"result", source.handle(deviceId, wire.value("message").toObject())}});
            });
            CTEST_CHECK(initial.start(hostId)); CTEST_WAIT_COMPARE(done.size(), 1); CTEST_CHECK(done[0][1].toBool());
        }
        iiSocietyHelper::Sync::Controller hosting({}); hosting.open(hostRoot.path(), authority.scope());
        CTEST_WAIT_DEFAULT(hosting.available()); hosting.setPeers({deviceId}, {});
        iiWebServer::Peer host; CTEST_CHECK(host.requireDeviceBinding(true));
        iiWebServer::PeerOptions options;
        options.relayUrl = QUrl(QString("ws://127.0.0.1:%1").arg(relay.port()));
        options.credential = "host-token"; options.peerId = hostId; options.name = "Society host";
        options.service = "com.iisacc.society.files"; options.localEnabled = false; options.localHostingEnabled = false;
        CTEST_CHECK(host.start(options, [&](const QString &peer, const QJsonObject &payload) {
            return hosting.handle(peer, payload);
        }));
        CTEST_WAIT_DEFAULT(host.isReady());

        FakeDiscoveryService firstDiscovery, secondDiscovery, replicaDiscovery;
        auto retiring = std::make_unique<iiSocietyHelper::Client>(account.get(), &firstDiscovery, QHostAddress::LocalHost);
        iiSocietyHelper::Client remaining(account.get(), &secondDiscovery, QHostAddress::LocalHost);
        iiSocietyHelper::Client replica(account.get(), &replicaDiscovery, QHostAddress::LocalHost);
        CTEST_CHECK(retiring->connectHost()); CTEST_CHECK(remaining.connectHost()); CTEST_CHECK(replica.start(replicaRoot.path()));
        CTEST_WAIT_VERIFY(retiring->connected() && remaining.connected() && replica.connected(), 20000);
        CTEST_WAIT_VERIFY(retiring->hostSections().size() == 9 && remaining.hostSections().size() == 9, 20000);
        QLockFile competingLease(replicaRoot.filePath(".society-sync/client-session.lock"));
        competingLease.setStaleLockTime(0); CTEST_CHECK(!competingLease.tryLock(0));

        QString firstFailure;
        const auto firstRequest = retiring->statHostEntry("files/pending.txt"); CTEST_CHECK(!firstRequest.isEmpty());
        connect(retiring.get(), &iiSocietyHelper::Client::hostDriveResponse, this,
            [&](const QString &id, const QJsonObject &result) {
                if (id == firstRequest) { firstFailure = result.value("error").toString(); retiring.reset(); }
            });
        helper_ctest::SignalRecorder responses(&remaining, &iiSocietyHelper::Client::hostDriveResponse);
        const auto secondRequest = remaining.statHostEntry("files/pending.txt"); CTEST_CHECK(!secondRequest.isEmpty());
        QFile localEdit(replicaRoot.filePath("Files/unsent.txt")); CTEST_CHECK(localEdit.open(QIODevice::WriteOnly));
        CTEST_COMPARE(localEdit.write("preserved local edit"), qint64(20)); localEdit.close();

        // No event-loop turn is allowed between submitting requests and losing
        // their account, so neither request has reached the transport yet.
        account.reset();
        CTEST_CHECK(!retiring); CTEST_COMPARE(firstFailure, QString("host_disconnected"));
        CTEST_CHECK(!remaining.connected()); CTEST_CHECK(remaining.hostSections().isEmpty());
        CTEST_CHECK(!replica.connected());
        CTEST_CHECK(competingLease.tryLock(0)); competingLease.unlock();
        CTEST_CHECK(localEdit.open(QIODevice::ReadOnly)); CTEST_COMPARE(localEdit.readAll(), QByteArray("preserved local edit")); localEdit.close();
        CTEST_COMPARE(responses.size(), 1); CTEST_COMPARE(responses[0][0].toString(), secondRequest);
        CTEST_COMPARE(responses[0][1].toJsonObject().value("error").toString(), QString("host_disconnected"));

        // A verified host cannot claim this device/service while a non-host
        // session still owns it. Registration proves the old sockets closed.
        helper_ctest::processFor(200);
        iiWebServer::Peer replacement; CTEST_CHECK(replacement.requireDeviceBinding(true));
        options.credential = "replacement-token"; options.peerId = deviceId; options.name = "Replacement";
        CTEST_CHECK(replacement.start(options));
        CTEST_WAIT_MESSAGE_TIMEOUT(replacement.isReady(), qPrintable(replacement.errorString()), 5000);
        replacement.stop(); helper_ctest::processFor(200);

        // A consumer may end the account from a route-change cancellation
        // callback. The interrupted update must not reopen the retired relay.
        MemorySessionStore secondState;
        auto secondAccount = std::make_unique<AccountSession>(authority.url(), &secondState, nullptr);
        device = secondAccount->manager()->deviceInfo(); device["id"] = deviceId;
        CTEST_CHECK(secondAccount->manager()->setDeviceInfo(device));
        CTEST_CHECK(secondAccount->login("builder@example.com", "FixtureOnly1!"));
        CTEST_WAIT_DEFAULT(secondAccount->signedIn() && !secondAccount->busy());
        refreshed = false;
        CTEST_WAIT_DEFAULT(refreshed || (refreshed = secondAccount->manager()->refreshContainerDrive()));
        CTEST_WAIT_COMPARE(secondAccount->manager()->account()->societyContainerDrive().value("hostDeviceId").toString(), hostId);
        FakeDiscoveryService thirdDiscovery, fourthDiscovery;
        iiSocietyHelper::Client transitioning(secondAccount.get(), &thirdDiscovery, QHostAddress::LocalHost);
        iiSocietyHelper::Client sibling(secondAccount.get(), &fourthDiscovery, QHostAddress::LocalHost);
        CTEST_CHECK(transitioning.connectHost()); CTEST_CHECK(sibling.connectHost());
        CTEST_WAIT_VERIFY(transitioning.connected() && sibling.connected(), 20000);
        CTEST_WAIT_VERIFY(transitioning.hostSections().size() == 9 && sibling.hostSections().size() == 9, 20000);
        const auto changingRequest = transitioning.statHostEntry("files/transition.txt"); CTEST_CHECK(!changingRequest.isEmpty());
        QString changingFailure;
        connect(&transitioning, &iiSocietyHelper::Client::hostDriveResponse, this,
            [&](const QString &id, const QJsonObject &result) {
                if (id == changingRequest) { changingFailure = result.value("error").toString(); secondAccount.reset(); }
            });
        helper_ctest::SignalRecorder siblingResponses(&sibling, &iiSocietyHelper::Client::hostDriveResponse);
        const auto siblingRequest = sibling.statHostEntry("files/transition.txt"); CTEST_CHECK(!siblingRequest.isEmpty());
        secondAccount->setAutomaticPairingEnabled(false);
        transitioning.synchronizeNow();
        CTEST_CHECK(!secondAccount); CTEST_COMPARE(changingFailure, QString("host_disconnected"));
        CTEST_CHECK(!transitioning.connected() && transitioning.hostSections().isEmpty());
        CTEST_CHECK(!sibling.connected() && sibling.hostSections().isEmpty());
        CTEST_COMPARE(siblingResponses.size(), 1); CTEST_COMPARE(siblingResponses[0][0].toString(), siblingRequest);
        CTEST_COMPARE(siblingResponses[0][1].toJsonObject().value("error").toString(), QString("host_disconnected"));
        helper_ctest::processFor(200);
        CTEST_CHECK(replacement.start(options));
        CTEST_WAIT_MESSAGE_TIMEOUT(replacement.isReady(), qPrintable(replacement.errorString()), 5000);
        replacement.stop(); hosting.closeAndWait(); host.stop(); relay.stop();
    }

    // The same borrowed-account boundary also applies to a pinned LAN peer.
    // The host retains its independent proof after the client account is gone.
    void accountDestructionStopsTheLanConnection() {
        QTemporaryDir hostRoot((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                                + QStringLiteral("/account-lifetime-lan-XXXXXX.societycontainer")));
        const auto drive = iiSocietyContainer::SocietyDrive::create(hostRoot.path()); CTEST_CHECK(drive);
        AccountServer authority; CTEST_CHECK(authority.server.listen(QHostAddress::LocalHost));
        const auto hostId = QString(64, '1'), deviceId = QString(64, '2');
        authority.profile.insert("societyContainerDrive", QJsonObject{{"hostDeviceId", hostId},
            {"containerId", drive->identifier()}, {"revision", "1d02e288-9704-4c5a-979e-f9b60d1799ca"},
            {"imagePath", hostRoot.path()}});
        MemorySessionStore state;
        auto account = std::make_unique<AccountSession>(authority.url(), &state, nullptr);
        auto device = account->manager()->deviceInfo(); device["id"] = deviceId;
        CTEST_CHECK(account->manager()->setDeviceInfo(device));
        CTEST_CHECK(account->login("builder@example.com", "FixtureOnly1!"));
        CTEST_WAIT_DEFAULT(account->signedIn() && !account->busy());
        bool refreshed = false;
        CTEST_WAIT_DEFAULT(refreshed || (refreshed = account->manager()->refreshContainerDrive()));
        CTEST_WAIT_COMPARE(account->manager()->account()->societyContainerDrive().value("hostDeviceId").toString(), hostId);
        account->requestPairingCredentials(); CTEST_WAIT_DEFAULT(!account->pairingCredentials().isEmpty());
        const auto proof = account->pairingCredentials();

        iiSocietyHelper::Sync::Controller hosting({}); hosting.open(hostRoot.path(), authority.scope());
        CTEST_WAIT_DEFAULT(hosting.available());
        QSet<QString> authorized;
        FakeDiscoveryService clientDiscovery, hostDiscovery;
        clientDiscovery.publishDepartures = hostDiscovery.publishDepartures = true;
        NearbyDevices hostNearby(&hostDiscovery, QHostAddress::LocalHost);
        iiWebServer::LanPeer hostLan;
        hostLan.setPairingAuthentication([proof](const QByteArray &context) { return SocietyPairingCredentials::sign(proof, context); },
            [proof](const QByteArray &context, const QJsonObject &candidate) { return SocietyPairingCredentials::verify(proof, context, candidate); });
        AutomaticPairing hostPairing(&hostNearby, &hostLan, [&] {
            return hostLan.hosting() || hostLan.startHost(hostId, "Society host", [&](const QString &peer, const QJsonObject &payload) {
                if (payload.value("op") == "list") return QJsonObject{{"ok", true}, {"entries", QJsonArray()}};
                authorized.insert(peer); hosting.setPeers(authorized.values(), {});
                return hosting.handle(peer, payload);
            }, {"127.0.0.1"}, iiWebServer::Address::loopback());
        }, [](auto) { return false; }, [&] { hostLan.stop(); });
        hostNearby.setIdentity(authority.scope(), hostId, "Society host", "pc", true);
        hostNearby.setCredentials(proof, true, hostId); CTEST_CHECK(hostNearby.authenticated());
        QTimer announcements;
        connect(&announcements, &QTimer::timeout, this, [&] {
            if (!clientDiscovery.record.isEmpty()) clientDiscovery.announceTo(hostDiscovery);
            if (!hostDiscovery.record.isEmpty()) hostDiscovery.announceTo(clientDiscovery);
        });
        announcements.start(50);
        iiSocietyHelper::Client client(account.get(), &clientDiscovery, QHostAddress::LocalHost);
        CTEST_CHECK(client.connectHost()); CTEST_WAIT_VERIFY(client.connected(), 20000);
        CTEST_WAIT_VERIFY(client.hostSections().size() == 9 && !hostLan.pairedDeviceIds().isEmpty(), 20000);
        helper_ctest::SignalRecorder responses(&client, &iiSocietyHelper::Client::hostDriveResponse);
        const auto pending = client.statHostEntry("files/pending.txt"); CTEST_CHECK(!pending.isEmpty());
        account.reset();
        CTEST_CHECK(!client.connected() && client.hostSections().isEmpty());
        CTEST_COMPARE(responses.size(), 1); CTEST_COMPARE(responses[0][0].toString(), pending);
        CTEST_COMPARE(responses[0][1].toJsonObject().value("error").toString(), QString("host_disconnected"));
        CTEST_WAIT_VERIFY(hostLan.pairedDeviceIds().isEmpty(), 5000);
        CTEST_CHECK(clientDiscovery.record.isEmpty());
        announcements.stop(); hostPairing.setEnabled(false); hostLan.stop(); hosting.closeAndWait();
    }

};
int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    ManagedRelayClientTests tests;
    struct FlushDeferredDeletes {
        ~FlushDeferredDeletes() { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); }
    };
    runner.run("managedRelayUrlRejectsAmbiguousAdvertisements", [&] { FlushDeferredDeletes cleanup; tests.managedRelayUrlRejectsAmbiguousAdvertisements(); });
    runner.run("managedRelayDiscoveryTracksIndependentOwners", [&] { FlushDeferredDeletes cleanup; tests.managedRelayDiscoveryTracksIndependentOwners(); });
    runner.run("independentClientsDiscoverTheDeviceBoundRelay", [&] { FlushDeferredDeletes cleanup; tests.independentClientsDiscoverTheDeviceBoundRelay(); });
    runner.run("accountDestructionStopsBorrowedClientsAndCancelsRequests", [&] { FlushDeferredDeletes cleanup; tests.accountDestructionStopsBorrowedClientsAndCancelsRequests(); });
    runner.run("accountDestructionStopsTheLanConnection", [&] { FlushDeferredDeletes cleanup; tests.accountDestructionStopsTheLanConnection(); });
    return runner.result();
}
