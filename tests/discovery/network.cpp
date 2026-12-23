#include <iiSocietyHelper/DiscoveryService.h>
#include "../CTestSupport.h"
#include "../QtEventWait.h"
#include <QCoreApplication>
#include <QNetworkInterface>
#include <QSet>
#include <QUuid>
#include <memory>

// This opt-in test exercises the actual system DNS-SD service using two
// synthetic identities in one process. It never uses an account or a user
// container and does not establish an authenticated file connection.
int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    if (qEnvironmentVariableIntValue("IISOCIETYHELPER_DISCOVERY_NETWORK_TEST") != 1) return 77;
    helper_ctest::CTestRunner runner;
    runner.run("resolvesSyntheticPeerOnItsLocalInterface", [&] {
        QSet<QHostAddress> localAddresses;
        for (const auto &address : QNetworkInterface::allAddresses())
            if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback())
                localAddresses.insert(address);
        if (localAddresses.isEmpty()) helper_ctest::skip("No local IPv4 interface is available");

        const auto token = [] { return QUuid::createUuid().toString(QUuid::WithoutBraces).remove('-'); };
        const auto scope = token();
        const auto hostId = token();
        const auto observerId = token();
        const QJsonObject host{{"scope", scope}, {"id", hostId}, {"nonce", token()}, {"name", "Society test host"}};
        const QJsonObject observer{{"scope", scope}, {"id", observerId}, {"nonce", token()}, {"name", "Society test observer"}};
        constexpr quint16 hostPort = 41371;
        std::unique_ptr<DiscoveryService> advertised(DiscoveryService::createNetwork(nullptr));
        std::unique_ptr<DiscoveryService> browsing(DiscoveryService::createNetwork(nullptr));
        CTEST_CHECK(advertised && browsing);
        bool found = false;
        QString failure;
        QObject::connect(browsing.get(), &DiscoveryService::found, browsing.get(),
            [&](const QString &, const QJsonObject &record, const QHostAddress &address, quint16 port) {
                if (record.value("id").toString() == hostId && record.value("scope").toString() == scope
                    && port == hostPort && localAddresses.contains(address)) found = true;
            });
        QObject::connect(advertised.get(), &DiscoveryService::failed, advertised.get(),
            [&](const QString &message) { failure = message; });
        QObject::connect(browsing.get(), &DiscoveryService::failed, browsing.get(),
            [&](const QString &message) { failure = message; });
        advertised->start(host, hostPort);
        browsing->start(observer, hostPort + 1);
        CTEST_WAIT_VERIFY(found || !failure.isEmpty(), 25000);
        CTEST_CHECK_MESSAGE(failure.isEmpty(), qPrintable(failure));
        CTEST_CHECK(found);
        browsing->stop();
        advertised->stop();
    });
    return runner.result();
}
