#include "../CTestSupport.h"
#include "../QtEventWait.h"
#include "../SignalRecorder.h"
#include "../TestWorkspace.h"
#include "FakeDiscoveryService.h"
#include "MemorySessionStore.h"
#include <iiSocietyHelper/AccountSession.h>
#include <iiSocietyHelper/Client.h>
#include <iiSocietyHelper/Sync/Sync.h>
#include <SocietyDrive.h>
#include <QCoreApplication>
#include <QEvent>
#include <QTemporaryDir>
#include <QUrl>

class ClientLifecycleTests : public QObject {
public:
    // A direct changed observer can cancel the start during its preliminary
    // stop notification. The original request must not open the drive later.
    void cancelledStartDoesNotResumeAfterStopNotification() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                            + QStringLiteral("/client-cancel-start-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        FakeDiscoveryService discovery;
        iiSocietyHelper::Client client(nullptr, &discovery, QHostAddress::LocalHost);
        bool cancelled = false;
        connect(&client, &iiSocietyHelper::Client::changed, this, [&] {
            if (!cancelled) { cancelled = true; client.stop(); }
        });
        const bool accepted = client.start(root.path());
        CTEST_CHECK(cancelled); CTEST_CHECK(!accepted);
        CTEST_CHECK(client.status().isEmpty()); CTEST_CHECK(!client.connected());
        CTEST_CHECK(discovery.record.isEmpty());
    }
    // A newer start called by the stop observer owns the resulting state; the
    // older request must not replace its status with a failed path lookup.
    void newerStartSurvivesAnOlderStopNotification() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                            + QStringLiteral("/client-newer-start-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        FakeDiscoveryService discovery;
        iiSocietyHelper::Client client(nullptr, &discovery, QHostAddress::LocalHost);
        bool requested = false, newerAccepted = false;
        connect(&client, &iiSocietyHelper::Client::changed, this, [&] {
            if (!requested) { requested = true; newerAccepted = client.start(root.path()); }
        });
        const bool olderAccepted = client.start(root.filePath("missing.societycontainer"));
        CTEST_CHECK(requested); CTEST_CHECK(newerAccepted); CTEST_CHECK(!olderAccepted);
        CTEST_COMPARE(client.status(), QString("Using the local Society host storage."));
        CTEST_CHECK(discovery.record.isEmpty());
    }
    // Starting inside the actual teardown notification is rejected while the
    // previous transport still owns cleanup; a subsequent call may retry.
    void startDuringTransportCleanupIsNotAccepted() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                            + QStringLiteral("/client-cleanup-start-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        FakeDiscoveryService discovery;
        iiSocietyHelper::Client client(nullptr, &discovery, QHostAddress::LocalHost);
        bool attempted = false, accepted = true;
        connect(client.container(), &iiSocietyContainer::Container::stateChanged, this, [&] {
            if (!attempted) { attempted = true; accepted = client.start(root.path()); }
        });
        client.stop(); CTEST_CHECK(attempted); CTEST_CHECK(!accepted); CTEST_CHECK(client.status().isEmpty());
        CTEST_CHECK(client.start(root.path()));
    }
    // The direct-host entry follows the same cancellation boundary even when
    // no valid account is available, without consulting the user's session.
    void cancelledDirectHostStartDoesNotResume() {
        MemorySessionStore state; AccountSession account(QUrl("http://127.0.0.1:1"), &state, nullptr);
        FakeDiscoveryService discovery;
        iiSocietyHelper::Client client(&account, &discovery, QHostAddress::LocalHost);
        bool cancelled = false;
        connect(&client, &iiSocietyHelper::Client::changed, this, [&] {
            if (!cancelled) { cancelled = true; client.stop(); }
        });
        CTEST_CHECK(!client.connectHost()); CTEST_CHECK(cancelled);
        CTEST_CHECK(client.status().isEmpty()); CTEST_CHECK(!client.connected()); CTEST_CHECK(discovery.record.isEmpty());
    }
    // Repeated stop requests from the stop observer must coalesce, otherwise a
    // routine observer can recursively emit changed without a termination bound.
    void recursiveStopEmitsOneNotification() {
        FakeDiscoveryService discovery;
        iiSocietyHelper::Client client(nullptr, &discovery, QHostAddress::LocalHost);
        int notifications = 0;
        connect(&client, &iiSocietyHelper::Client::changed, this, [&] {
            ++notifications;
            if (notifications < 5) client.stop();
        });
        client.stop(); CTEST_COMPARE(notifications, 1);
    }
    // A different observer may stop a newer active run before the first stop
    // notification returns. That newer run still has to be closed.
    void stopObserverCanCloseANewerActiveRun() {
        QTemporaryDir primary((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                               + QStringLiteral("/client-primary-XXXXXX.societycontainer")));
        QTemporaryDir replica((society_test::root(QString::fromUtf8(CLIENT_TEST_DIRECTORY))
                               + QStringLiteral("/client-replica-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(primary.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(replica.path()));
        {
            iiSocietyHelper::Sync::Replica host, clientStore;
            CTEST_CHECK(host.open(primary.path(), QString(64, 'a')));
            CTEST_CHECK(clientStore.open(replica.path(), QString(64, 'a')));
            iiSocietyHelper::Sync::Synchronizer initial(&clientStore);
            helper_ctest::SignalRecorder ready(&initial, &iiSocietyHelper::Sync::Synchronizer::finished);
            connect(&initial, &iiSocietyHelper::Sync::Synchronizer::requestReady, this, [&](auto id, auto, auto wire) {
                initial.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
            });
            CTEST_CHECK(initial.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(ready.size(), 1, 20000);
            CTEST_CHECK_MESSAGE(ready[0][1].toBool(), qPrintable(ready[0][2].toString()));
        }
        MemorySessionStore state; AccountSession account(QUrl("http://127.0.0.1:1"), &state, nullptr);
        FakeDiscoveryService discovery;
        iiSocietyHelper::Client client(&account, &discovery, QHostAddress::LocalHost);
        bool started = false, accepted = false, stopped = false;
        const auto first = connect(&client, &iiSocietyHelper::Client::changed, this, [&] {
            if (!started) { started = true; accepted = client.start(replica.path()); }
        });
        const auto second = connect(&client, &iiSocietyHelper::Client::changed, this, [&] {
            if (accepted && !stopped) { stopped = true; client.stop(); }
        });
        client.stop(); CTEST_CHECK(started); CTEST_CHECK_MESSAGE(accepted, qPrintable(client.status())); CTEST_CHECK(stopped);
        disconnect(first); disconnect(second);
        int notifications = 0;
        connect(&client, &iiSocietyHelper::Client::changed, this, [&] { ++notifications; });
        CTEST_CHECK(client.start(replica.path())); CTEST_CHECK(notifications > 0);
    }
};

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    ClientLifecycleTests tests;
    struct FlushDeferredDeletes {
        ~FlushDeferredDeletes() { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); }
    };
    runner.run("cancelledStartDoesNotResumeAfterStopNotification", [&] { FlushDeferredDeletes cleanup; tests.cancelledStartDoesNotResumeAfterStopNotification(); });
    runner.run("newerStartSurvivesAnOlderStopNotification", [&] { FlushDeferredDeletes cleanup; tests.newerStartSurvivesAnOlderStopNotification(); });
    runner.run("startDuringTransportCleanupIsNotAccepted", [&] { FlushDeferredDeletes cleanup; tests.startDuringTransportCleanupIsNotAccepted(); });
    runner.run("cancelledDirectHostStartDoesNotResume", [&] { FlushDeferredDeletes cleanup; tests.cancelledDirectHostStartDoesNotResume(); });
    runner.run("recursiveStopEmitsOneNotification", [&] { FlushDeferredDeletes cleanup; tests.recursiveStopEmitsOneNotification(); });
    runner.run("stopObserverCanCloseANewerActiveRun", [&] { FlushDeferredDeletes cleanup; tests.stopObserverCanCloseANewerActiveRun(); });
    return runner.result();
}
