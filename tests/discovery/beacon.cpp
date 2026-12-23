#include "../../src/Discovery/LanBeaconDiscovery.h"
#include "../../src/Discovery/HybridDiscoveryService.h"
#include "../CTestSupport.h"
#include "../QtEventWait.h"
#include "../client/PairingCredentialsFixture.h"
#include <iiSocietyHelper/NearbyDevices.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QUuid>
#include <iostream>

namespace {
QJsonObject record(const QString &scope, const QString &id) {
    return {{"v", "1"}, {"scope", scope}, {"id", id}, {"name", "Synthetic test device"},
            {"kind", "pc"}, {"host", "0"}, {"nonce", "test-nonce"}};
}

QVariantMap device(const NearbyDevices &nearby, const QString &id) {
    for (const auto &value : nearby.devices()) {
        const auto result = value.toMap();
        if (result.value("id") == id) return result;
    }
    return {};
}

// No account or container is accessed; all identity and proof data are made
// for this test. This test does not open a network socket.
void codecRejectsUnexpectedOrMalformedData() {
    const QString scope(64, 'a');
    const auto original = record(scope, "peer-1");
    const LanBeacon beacon{original, 12345};
    const auto encoded = beacon.encode();
    CTEST_CHECK(!encoded.isEmpty());
    const auto decoded = LanBeacon::decode(encoded);
    CTEST_CHECK(decoded.has_value());
    CTEST_COMPARE(decoded->record, original);
    CTEST_COMPARE(decoded->port, quint16(12345));
    CTEST_CHECK((LanBeacon{original, 0}.encode().isEmpty()));
    auto extra = original; extra.insert("cookie", "must-not-be-advertised");
    CTEST_CHECK((LanBeacon{extra, 12345}.encode().isEmpty()));
    auto badScope = original; badScope.insert("scope", "not-a-scope");
    CTEST_CHECK((LanBeacon{badScope, 12345}.encode().isEmpty()));
    auto badId = original; badId.insert("id", QString(129, 'x'));
    CTEST_CHECK((LanBeacon{badId, 12345}.encode().isEmpty()));
    auto badName = original; badName.insert("name", "bad\nname");
    CTEST_CHECK((LanBeacon{badName, 12345}.encode().isEmpty()));
    CTEST_CHECK(!LanBeacon::decode(QByteArray(1401, 'x')));
    CTEST_CHECK(!LanBeacon::decode("not-json"));
    for (const auto port : {0, -1, 65536}) {
        const auto bytes = QJsonDocument(QJsonObject{{"protocol", "society-lan-v1"}, {"record", original}, {"port", port}})
                               .toJson(QJsonDocument::Compact);
        CTEST_CHECK(!LanBeacon::decode(bytes));
    }
    const auto fraction = QJsonDocument(QJsonObject{{"protocol", "society-lan-v1"}, {"record", original}, {"port", 123.5}})
                              .toJson(QJsonDocument::Compact);
    CTEST_CHECK(!LanBeacon::decode(fraction));
}

// Opt-in only: the socket exchange uses synthetic records on the real LAN.
// The candidate's account signature is checked by the production NearbyDevices
// consumer; the beacon itself deliberately does not grant access or pair peers.
void actualMulticastPreservesAccountProof() {
    if (qEnvironmentVariableIntValue("IISOCIETYHELPER_DISCOVERY_NETWORK_TEST") != 1)
        helper_ctest::skip("LAN discovery integration is opt-in");
    const auto random = QUuid::createUuid().toByteArray();
    const auto scope = QString::fromLatin1(QCryptographicHash::hash(random, QCryptographicHash::Sha256).toHex());
    const auto otherScope = QString::fromLatin1(QCryptographicHash::hash(random + 'x', QCryptographicHash::Sha256).toHex());
    const auto credentials = localPairingCredentialsFixture(scope);
    LanBeaconDiscovery hostBeacon, clientBeacon, wrongKeyBeacon, otherAccountBeacon;
    NearbyDevices host(&hostBeacon, QHostAddress::AnyIPv4), client(&clientBeacon, QHostAddress::AnyIPv4);
    NearbyDevices wrongKey(&wrongKeyBeacon, QHostAddress::AnyIPv4), otherAccount(&otherAccountBeacon, QHostAddress::AnyIPv4);
    host.setIdentity(scope, "fixture-host", "Fixture host", "pc", true);
    host.setCredentials(credentials, true, "fixture-host");
    client.setIdentity(scope, "fixture-client", "Fixture client", "pc", false);
    client.setCredentials(credentials, false, "fixture-host");
    wrongKey.setIdentity(scope, "fixture-wrong-key", "Fixture wrong key", "pc", false);
    wrongKey.setCredentials(localPairingCredentialsFixture(scope, 'f'), false, "fixture-host");
    otherAccount.setIdentity(otherScope, "fixture-other-account", "Fixture other account", "pc", false);
    otherAccount.setCredentials(localPairingCredentialsFixture(otherScope), false, "fixture-host");
    CTEST_CHECK(hostBeacon.available() && clientBeacon.available() && wrongKeyBeacon.available() && otherAccountBeacon.available());
    CTEST_WAIT_VERIFY(device(host, "fixture-client").value("verified").toBool()
                      && device(client, "fixture-host").value("verified").toBool()
                      && !device(host, "fixture-wrong-key").isEmpty(), 15000);
    CTEST_CHECK(!device(host, "fixture-wrong-key").value("verified").toBool());
    CTEST_CHECK(host.connectionHints("fixture-wrong-key").isEmpty());
    CTEST_CHECK(device(host, "fixture-other-account").isEmpty());
    CTEST_CHECK(!host.connectionHints("fixture-client").isEmpty());
    host.clear(); client.clear(); wrongKey.clear(); otherAccount.clear();
    CTEST_CHECK(!hostBeacon.listening() && !clientBeacon.listening() && !hostBeacon.available() && !clientBeacon.available());
}

// A separate synthetic host verifies its peer before reporting readiness to
// the parent. It has no account session, container, TLS connection or files.
int processHost(QCoreApplication &application, const QString &scope) {
    LanBeaconDiscovery beacon;
    NearbyDevices host(&beacon, QHostAddress::AnyIPv4);
    bool reported = false;
    QObject::connect(&host, &NearbyDevices::changed, &application, [&] {
        if (!reported && device(host, "process-client").value("verified").toBool()) {
            reported = true;
            std::cout << "VERIFIED\n" << std::flush;
        }
    });
    host.setIdentity(scope, "process-host", "Synthetic process host", "pc", true);
    host.setCredentials(localPairingCredentialsFixture(scope), true, "process-host");
    if (!beacon.available()) return 77;
    std::cout << "READY\n" << std::flush;
    QTimer::singleShot(20000, &application, &QCoreApplication::quit);
    return application.exec();
}

void actualMulticastBetweenProcesses() {
    if (qEnvironmentVariableIntValue("IISOCIETYHELPER_DISCOVERY_NETWORK_TEST") != 1)
        helper_ctest::skip("LAN discovery integration is opt-in");
    const auto scope = QString::fromLatin1(QCryptographicHash::hash(QUuid::createUuid().toByteArray(), QCryptographicHash::Sha256).toHex());
    QProcess child;
    const auto cleanup = qScopeGuard([&] {
        if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(3000); }
    });
    child.start(QCoreApplication::applicationFilePath(), {"process-host", scope});
    CTEST_CHECK(child.waitForStarted(5000));
    QByteArray output;
    CTEST_WAIT_VERIFY((output += child.readAllStandardOutput(), output.contains("READY")), 7000);
    LanBeaconDiscovery clientBeacon;
    NearbyDevices client(&clientBeacon, QHostAddress::AnyIPv4);
    client.setIdentity(scope, "process-client", "Synthetic process client", "pc", false);
    client.setCredentials(localPairingCredentialsFixture(scope), false, "process-host");
    CTEST_CHECK(clientBeacon.available());
    CTEST_WAIT_VERIFY((output += child.readAllStandardOutput(), output.contains("VERIFIED"))
                      && device(client, "process-host").value("verified").toBool(), 15000);
    CTEST_CHECK(!client.connectionHints("process-host").isEmpty());
    client.clear();
}

class UnavailableNetwork final : public DiscoveryService {
public:
    int starts = 0;
    int stops = 0;
    void start(const QJsonObject &, quint16) override { ++starts; emit failed("fixture Bonjour unavailable"); }
    void stop() override { ++stops; }
};

// An injected failing Bonjour service exercises the real composite service.
// Its retry must not stop the authenticated multicast route or restart BLE.
void bonjourFailureKeepsBeaconAvailable() {
    if (qEnvironmentVariableIntValue("IISOCIETYHELPER_DISCOVERY_NETWORK_TEST") != 1)
        helper_ctest::skip("LAN discovery integration is opt-in");
    const auto previous = qgetenv("IISOCIETYSYNC_DISABLE_BLE");
    const bool hadPrevious = qEnvironmentVariableIsSet("IISOCIETYSYNC_DISABLE_BLE");
    qputenv("IISOCIETYSYNC_DISABLE_BLE", "1");
    const auto restore = qScopeGuard([&] {
        if (hadPrevious) qputenv("IISOCIETYSYNC_DISABLE_BLE", previous);
        else qunsetenv("IISOCIETYSYNC_DISABLE_BLE");
    });
    const auto scope = QString::fromLatin1(QCryptographicHash::hash(QUuid::createUuid().toByteArray(), QCryptographicHash::Sha256).toHex());
    UnavailableNetwork hostNetwork, clientNetwork;
    HybridDiscoveryService hostService(&hostNetwork), clientService(&clientNetwork);
    NearbyDevices host(&hostService, QHostAddress::AnyIPv4), client(&clientService, QHostAddress::AnyIPv4);
    int failures = 0;
    QObject::connect(&hostService, &DiscoveryService::failed, &host, [&](const QString &) { ++failures; });
    QObject::connect(&clientService, &DiscoveryService::failed, &client, [&](const QString &) { ++failures; });
    const auto credentials = localPairingCredentialsFixture(scope);
    host.setIdentity(scope, "fallback-host", "Fixture host", "pc", true);
    host.setCredentials(credentials, true, "fallback-host");
    client.setIdentity(scope, "fallback-client", "Fixture client", "pc", false);
    client.setCredentials(credentials, false, "fallback-host");
    const auto hostStarts = hostNetwork.starts, clientStarts = clientNetwork.starts;
    const auto hostStops = hostNetwork.stops, clientStops = clientNetwork.stops;
    CTEST_WAIT_VERIFY(device(host, "fallback-client").value("verified").toBool()
                      && device(client, "fallback-host").value("verified").toBool(), 12000);
    CTEST_WAIT_VERIFY(hostNetwork.starts > hostStarts && clientNetwork.starts > clientStarts, 8000);
    CTEST_COMPARE(hostNetwork.stops, hostStops);
    CTEST_COMPARE(clientNetwork.stops, clientStops);
    CTEST_COMPARE(failures, 0);
    CTEST_CHECK(!host.connectionHints("fallback-client").isEmpty());
    host.clear(); client.clear();
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    if (argc == 3 && QByteArray(argv[1]) == "process-host") return processHost(application, QString::fromUtf8(argv[2]));
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("codec", codecRejectsUnexpectedOrMalformedData);
    runner.run("network", actualMulticastPreservesAccountProof);
    runner.run("process", actualMulticastBetweenProcesses);
    runner.run("bonjour-failure", bonjourFailureKeepsBeaconAvailable);
    return runner.result();
}
