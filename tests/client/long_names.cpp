#include "../TestWorkspace.h"
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include "AccountServer.h"
#include "MemorySessionStore.h"
#include "FakeDiscoveryService.h"
#include <iiSocietyHelper/Client.h>
#include <iiSocietyHelper/AccountSession.h>
#include <iiSocietyHelper/AutomaticPairing.h>
#include <iiSocietyHelper/NearbyDevices.h>
#include <iiSocietyHelper/PairingCredentials.h>
#include <iiSocietyHelper/Sync/Sync.h>
#include <iiSocietyHelper.h>
#include <Container.h>
#include <SharedStorage.h>
#include <QCoreApplication>
#include <QEvent>
#include <QFile>
#include <QJsonArray>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>

namespace {
// Select one completed request without confusing concurrent catalog replies.
template <typename Recorder> QJsonObject response(Recorder &responses, const QString &id) {
    const auto find = [&] {
        for (const auto &row : responses) if (row[0].toString() == id) return row[1].toJsonObject();
        return QJsonObject();
    };
    if (id.isEmpty() || !helper_ctest::waitFor([&] { return !find().isEmpty(); }, 30000))
        return {{"ok", false}, {"error", "test_response_timeout"}};
    return find();
}

// The account authority, LAN discovery, and relay all live on loopback and
// own separate temporary containers. The real account service is never used.
void authenticatedClientListsAndReadsLongNames(bool useRelay, bool validationOnly = false) {
    const auto fixtureRoot = society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY));
    QTemporaryDir root(fixtureRoot + QStringLiteral("/long-direct-XXXXXX.societycontainer"));
    const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
    const auto longName = QString(255, 'x'), managedName = QString(220, 'm');
    if (!validationOnly) {
        QFile ordinary(root.filePath("Files/" + longName)); CTEST_CHECK(ordinary.open(QIODevice::WriteOnly));
        CTEST_COMPARE(ordinary.write("long direct payload"), qint64(19)); ordinary.close();
        QFile managed(root.filePath("Files/" + managedName)); CTEST_CHECK(managed.open(QIODevice::WriteOnly));
        CTEST_COMPARE(managed.write("managed"), qint64(7)); managed.close();
        QString error; const auto storage = iiSocietyContainer::SharedStorage::open(root.path(), &error);
        CTEST_CHECK_MESSAGE(storage.has_value(), qPrintable(error));
        CTEST_CHECK_MESSAGE(storage->recordFile(iiSocietyContainer::StoreSection::Files, managedName, &error), qPrintable(error));
    }

    AccountServer authority; CTEST_CHECK(authority.server.listen(QHostAddress::LocalHost)); CTEST_CHECK(!authority.profile.isEmpty());
    const auto hostId = QString(64, '1'), clientId = QString(64, '2'), accountScope = authority.scope();
    authority.profile.insert("societyContainerDrive", QJsonObject{{"hostDeviceId", hostId}, {"containerId", drive->identifier()},
        {"revision", "1d02e288-9704-4c5a-979e-f9b60d1799ca"}, {"imagePath", root.path()}});
    MemorySessionStore state; AccountSession account(authority.url(), &state, nullptr);
    auto device = account.manager()->deviceInfo(); device["id"] = clientId; CTEST_CHECK(account.manager()->setDeviceInfo(device));
    CTEST_CHECK(account.login("builder@example.com", "FixtureOnly1!")); CTEST_WAIT_DEFAULT(account.signedIn() && !account.busy());
    bool refreshed = false; CTEST_WAIT_DEFAULT(refreshed || (refreshed = account.manager()->refreshContainerDrive()));
    CTEST_WAIT_COMPARE(account.manager()->account()->societyContainerDrive().value("hostDeviceId").toString(), hostId);
    iiSocietyHelper::Sync::Replica seed; CTEST_CHECK(seed.open(root.path(), accountScope));
    CTEST_CHECK_MESSAGE(seed.scan(), qPrintable(seed.errorString())); seed.close();

    iiWebServer::RelayServer relay([&](const auto &, auto done) {
        done({authority.profile.value("sub").toString(), QDateTime::currentDateTimeUtc().addSecs(300)});
    });
    CTEST_CHECK(relay.listen(iiWebServer::Address::loopback()));
    const QUrl endpoint(QString("ws://127.0.0.1:%1").arg(relay.port()));
    if (useRelay) CTEST_WAIT_DEFAULT(account.setServerConfiguration({{"url", endpoint.toString()}, {"host", false}}));
    iiSocietyHelper::Sync::Controller hosting({}); hosting.open(root.path(), accountScope); CTEST_WAIT_DEFAULT(hosting.available());
    hosting.setPeers({clientId}, {}); QSet<QString> authorized{clientId};
    const auto handle = [&](const QString &peer, const QJsonObject &payload) {
        authorized.insert(peer); hosting.setPeers(authorized.values(), {}); return hosting.handle(peer, payload);
    };
    iiWebServer::Peer relayHost;
    if (useRelay) {
        iiWebServer::PeerOptions options; options.relayUrl = endpoint; options.credential = "fixture";
        options.peerId = hostId; options.name = "Society host"; options.service = "com.iisacc.society.files"; options.localEnabled = false;
        CTEST_CHECK(relayHost.start(options, handle)); CTEST_WAIT_DEFAULT(relayHost.isReady());
    }
    FakeDiscoveryService clientDiscovery, hostDiscovery;
    clientDiscovery.publishDepartures = hostDiscovery.publishDepartures = true;
    NearbyDevices hostNearby(&hostDiscovery, QHostAddress::LocalHost); iiWebServer::LanPeer hostLan;
    hostLan.setPairingAuthentication([&](const QByteArray &context) { return SocietyPairingCredentials::sign(account.pairingCredentials(), context); },
        [&](const QByteArray &context, const QJsonObject &proof) { return SocietyPairingCredentials::verify(account.pairingCredentials(), context, proof); });
    QObject::connect(&hostLan, &iiWebServer::LanPeer::completed, &hosting, [&](auto id, auto value, auto) { hosting.receive(id, value); });
    AutomaticPairing hostPairing(&hostNearby, &hostLan, [&] {
        return hostLan.hosting() || hostLan.startHost(hostId, "Society host", [&](auto peer, auto payload) {
            if (payload.value("op") == "list") return QJsonObject{{"ok", true}, {"entries", QJsonArray()}};
            return handle(peer, payload);
        }, {"127.0.0.1"}, iiWebServer::Address::loopback());
    }, [](auto) { return false; }, [&] { hostLan.stop(); });
    QTimer announcements;
    if (!useRelay) {
        account.requestPairingCredentials(); CTEST_WAIT_DEFAULT(!account.pairingCredentials().isEmpty());
        hostNearby.setIdentity(accountScope, hostId, "Society host", "pc", true);
        hostNearby.setCredentials(account.pairingCredentials(), true, hostId); CTEST_CHECK(hostNearby.authenticated());
        QObject::connect(&announcements, &QTimer::timeout, &announcements, [&] {
            if (!clientDiscovery.record.isEmpty()) clientDiscovery.announceTo(hostDiscovery);
            if (!hostDiscovery.record.isEmpty()) hostDiscovery.announceTo(clientDiscovery);
        });
        announcements.start(50);
    }
    iiSocietyHelper::Client client(&account, &clientDiscovery, QHostAddress::LocalHost);
    helper_ctest::SignalRecorder replies(&client, &iiSocietyHelper::Client::hostDriveResponse);
    CTEST_CHECK(client.connectHost()); CTEST_WAIT_VERIFY(client.connected(), 10000);
    CTEST_WAIT_MESSAGE_TIMEOUT(client.container()->available(), qPrintable(client.status()), 10000);
    if (validationOnly) {
        const auto request = client.statHostEntry("files/" + longName);
        CTEST_CHECK(!request.isEmpty()); CTEST_CHECK(!response(replies, request).value("ok").toBool());
        CTEST_CHECK(client.statHostEntry("files/" + QString(256, 'x')).isEmpty());
        client.stop(); hosting.closeAndWait(); relayHost.stop(); relay.stop(); return;
    }
    const auto listed = response(replies, client.listHostDirectory("files"));
    CTEST_CHECK_MESSAGE(listed.value("ok").toBool(), qPrintable(listed.value("error").toString()));
    QSet<QString> names; for (const auto &item : listed.value("entries").toArray()) names.insert(item.toObject().value("name").toString());
    CTEST_CHECK(names.contains(longName)); CTEST_CHECK(names.contains(managedName)); CTEST_CHECK(names.contains(managedName + ".iisacc.json"));
    const auto statId = client.statHostEntry("files/" + longName); CTEST_CHECK(!statId.isEmpty());
    const auto stat = response(replies, statId); CTEST_CHECK_MESSAGE(stat.value("ok").toBool(), qPrintable(stat.value("error").toString()));
    const auto read = response(replies, client.readHostFile("files/" + longName, 0, stat.value("version").toString()));
    CTEST_CHECK(read.value("ok").toBool()); CTEST_COMPARE(QByteArray::fromBase64(read.value("data").toString().toLatin1()), QByteArray("long direct payload"));
    CTEST_CHECK(client.statHostEntry("files/" + QString(256, 'x')).isEmpty());
    client.stop(); hosting.closeAndWait(); relayHost.stop(); relay.stop();
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("authenticatedClientListsAndReadsLongNames:relay", [] { authenticatedClientListsAndReadsLongNames(true); });
    runner.run("authenticatedClientListsAndReadsLongNames:lan", [] { authenticatedClientListsAndReadsLongNames(false); });
    runner.run("clientAcceptsNativeLengthRequests", [] { authenticatedClientListsAndReadsLongNames(true, true); });
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return runner.result();
}
