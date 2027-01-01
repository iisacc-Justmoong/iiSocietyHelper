#include "../TestWorkspace.h"
#include "iiSocietyHelper/Sync/Sync.h"
#include "TestLink.h"
#include "../../example/ManualStatusExecutor.h"
#include <SocietyDrive.h>
#include <SharedStorage.h>
#include <QDir>
#include <QFile>
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include "../QtWarningCapture.h"
#include <QCoreApplication>
#include <QEvent>
#include <QScopeGuard>
#include <memory>
#include <QTemporaryDir>
#include <QUuid>
#include <QElapsedTimer>
#include <QThread>
#include <QTimer>
#include <cstdio>
#include <QLockFile>

using namespace iiSocietyHelper::Sync;
class ControllerTests : public QObject {
public:
#ifdef Q_OS_WIN
    void desktopPollDoesNotReplayWhileBusy() {
        QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + "/cadence-XXXXXX.societycontainer");
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        const auto requests = root.filePath(".society-sync/requests");
        CTEST_CHECK(QDir().mkpath(requests));
        int attempts = 0;
        Controller sync([&](const QString &, const QJsonObject &) { return QString::number(++attempts); });
        sync.setContentPolicy(Synchronizer::ContentPolicy::DesktopReplica);
        sync.open(root.path(), QString(64, 'a'));
        CTEST_WAIT_DEFAULT(sync.available());
        sync.setPeers({"host"}, {"host"});
        CTEST_WAIT_DEFAULT(attempts == 1 && sync.busy());
        // Exceed the one-second poll while the authenticated response is outstanding.
        helper_ctest::processFor(1350);
        const QJsonObject failure{{"ok",false},{"error","test_retry"}};
        sync.receive("1", failure);
        CTEST_WAIT_DEFAULT(!sync.busy() && !sync.errorString().isEmpty());
        helper_ctest::processFor(440);
        CTEST_COMPARE(attempts, 1);
        CTEST_WAIT_VERIFY(attempts == 2 && sync.busy(), 2500);
        // An explicit request received during the next operation must still run promptly.
        sync.synchronizeNow();
        sync.receive("2", failure);
        CTEST_WAIT_VERIFY(attempts == 3 && sync.busy(), 800);
        // A change to Files must also bypass the next periodic poll.
        QFile file(root.filePath("Files/wake.txt"));
        CTEST_CHECK(file.open(QIODevice::WriteOnly));
        CTEST_CHECK(file.write("wake") == 4);
        file.close();
        helper_ctest::processFor(180);
        sync.receive("3", failure);
        CTEST_WAIT_VERIFY(attempts == 4 && sync.busy(), 800);
        // A selection from another process lives outside the content roots.
        // It is only a wakeup here; the fake host never admits a download.
        QFile selection(QDir(requests).filePath("wake.json"));
        CTEST_CHECK(selection.open(QIODevice::WriteOnly) && selection.write("{}") == 2);
        selection.close();
        helper_ctest::processFor(180);
        sync.receive("4", failure);
        CTEST_WAIT_VERIFY(attempts == 5 && sync.busy(), 800);
        sync.closeAndWait();
    }
    void unchangedDesktopMirrorActuallyReachesIdleInterval() {
        const auto base = society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
        QTemporaryDir source(base + "/idle-host-XXXXXX.societycontainer");
        QTemporaryDir mirror(base + "/idle-mirror-XXXXXX.societycontainer");
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(source.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(mirror.path()));
        CTEST_CHECK(QDir().mkpath(mirror.filePath(".society-sync/requests")));
        const QString scope(64, 'a');
        Replica host;
        CTEST_CHECK(host.open(source.path(), scope));
        int requests = 0, successes = 0;
        QElapsedTimer afterSuccess;
        qint64 longestQuietPeriod = 0;
        Controller sync([&](const QString &, const QJsonObject &wire) {
            // Only the first request after a successful round counts. Time
            // spent waiting for the host or committing the last page does not.
            if (afterSuccess.isValid()) {
                const auto gap = afterSuccess.elapsed();
                afterSuccess.invalidate();
                longestQuietPeriod = qMax(longestQuietPeriod, gap);
                qInfo() << "desktop_idle_gap_ms=" << gap;
            }
            const auto id = QString::number(++requests);
            const auto reply = host.handle("client", wire.value("message").toObject());
            QTimer::singleShot(0, &sync, [&, id, reply] {
                sync.receive(id, {{"ok", true}, {"result", reply}});
            });
            return id;
        });
        connect(&sync, &Controller::synchronized, &sync, [&] { ++successes; afterSuccess.start(); });
        sync.setContentPolicy(Synchronizer::ContentPolicy::DesktopReplica);
        sync.open(mirror.path(), scope);
        CTEST_WAIT_DEFAULT(sync.available());
        sync.setPeers({"host"}, {"host"});
        // Each successful handshake republishes the same mirror binding.
        // It must not turn an unchanged result into a new transfer.
        CTEST_WAIT_MESSAGE_TIMEOUT(successes >= 3 && longestQuietPeriod >= 3500 && afterSuccess.isValid(),
                                   qPrintable(sync.errorString()), 45000);
        // A real local edit must bypass even the longest quiet interval.
        const auto beforeEdit = requests;
        QFile result(mirror.filePath("Files/new-result.txt"));
        CTEST_CHECK(result.open(QIODevice::WriteOnly) && result.write("new") == 3);
        result.close();
        CTEST_WAIT_VERIFY(requests > beforeEdit, 2200);
        sync.closeAndWait();
    }
#endif
    // Faults from injected transports and provider descriptors belong to the
    // request. The owner remains able to open the replica and submit again.
    void failingAdaptersDoNotStopTheController() {
        struct BadId final : ObjectProvider {
            QString id() const override { throw 11; }
            QString kind() const override { return "nas"; }
            bool put(const ObjectIdentity &, const QString &, QString *, ProviderCancellation) override { return false; }
            bool get(const ObjectIdentity &, const QString &, QString *, ProviderCancellation) override { return false; }
        };
        int attempts = 0;
        Controller sync([&](const QString &, const QJsonObject &) -> QString {
            if (++attempts == 1) throw 8;
            return {};
        });
        helper_ctest::SignalRecorder finished(&sync, &Controller::providerFinished);
        int completions = 0, changes = 0;
        connect(&sync, &Controller::providerFinished, &sync, [&] { ++completions; throw 17; });
        bool escaped = false;
        try { sync.placeObject("files/test", std::make_shared<BadId>()); }
        catch (...) { escaped = true; }
        CTEST_CHECK(!escaped && completions == 1);
        CTEST_WAIT_DEFAULT(finished.size() == 1);
        CTEST_CHECK(!finished[0][3].toBool() && !finished[0][4].toString().isEmpty());
        connect(&sync, &Controller::changed, &sync, [&] { ++changes; throw 18; });
        QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + "/adapter-XXXXXX.societycontainer");
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        sync.open(root.path(), QString(64, 'a'));
        CTEST_WAIT_DEFAULT(sync.available());
        sync.setPeers({"host"}, {"host"});
        CTEST_WAIT_DEFAULT(attempts > 0 && !sync.busy() && !sync.errorString().isEmpty());
        sync.synchronizeNow();
        CTEST_WAIT_DEFAULT(attempts > 1 && !sync.busy() && !sync.errorString().isEmpty());
        CTEST_CHECK(sync.available());
        sync.closeAndWait();
        CTEST_CHECK(changes >= 2);
        CTEST_COMPARE(sync.callbackFailureCount(), quint64(changes + completions + 1));

        // The close notification can release the last owner synchronously.
        // The worker must be retired exactly once even if the observer throws.
        auto disposable = std::make_unique<Controller>(RequestSender{});
        disposable->open(root.path(), QString(64, 'a'));
        CTEST_WAIT_DEFAULT(disposable->available());
        connect(disposable.get(), &Controller::changed, this, [&] {
            if (disposable && !disposable->available()) { disposable.reset(); throw 19; }
        });
        disposable->closeAndWait();
        CTEST_CHECK(!disposable);
    }
    void transientOperationLockKeepsTheOriginalRequestPending() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/pending-lock-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));const QString scope(64,'a');
        Controller hosting({});hosting.open(root.path(),scope);CTEST_WAIT_DEFAULT(hosting.available());hosting.setPeers({"phone"},{});
        QLockFile lock(root.filePath(".society-sync/operation.lock"));lock.setStaleLockTime(0);CTEST_CHECK(lock.tryLock(3000));
        const QJsonObject envelope{{"op","society.sync"},{"protocol",2},{"namespaceVersion",1},{"scope",scope},
            {"token",QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"message",QJsonObject{{"action","drive.list"},{"container",iiSocietyContainer::SocietyDrive::open(root.path())->identifier()},{"path","files"}}}};
        CTEST_CHECK(hosting.handle("phone",envelope).value("pending").toBool());helper_ctest::processFor(25);
        CTEST_CHECK(hosting.handle("phone",envelope).value("pending").toBool());lock.unlock();
        QJsonObject reply;CTEST_WAIT_DEFAULT(!(reply=hosting.handle("phone",envelope)).value("pending").toBool());
        CTEST_CHECK(reply.value("ok").toBool());CTEST_CHECK(reply.value("result").toObject().value("ok").toBool());hosting.closeAndWait();
    }
    void hostSelectionRetriesTheLocalOperationLockWithoutBlockingTheCaller() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/primary-claim-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path())); const QString scope(64, 'a');
        Controller sync({}); sync.open(root.path(), scope); CTEST_WAIT_DEFAULT(sync.available());
        QLockFile lock(root.filePath(".society-sync/operation.lock")); lock.setStaleLockTime(0); CTEST_CHECK(lock.tryLock(3000));
        const auto priorTrace = qgetenv("SOCIETY_SYNC_TRACE");
        const auto restoreTrace = qScopeGuard([&] { priorTrace.isNull() ? qunsetenv("SOCIETY_SYNC_TRACE") : qputenv("SOCIETY_SYNC_TRACE", priorTrace); });
        qputenv("SOCIETY_SYNC_TRACE", "1");
        helper_ctest::ExpectedWarning expectedWarning(QStringLiteral("Society sync error: primary_host_unavailable"));
        QElapsedTimer elapsed; elapsed.start(); sync.claimPrimaryHost("desktop"); CTEST_CHECK(elapsed.elapsed() < 100);
        CTEST_WAIT_COMPARE(sync.errorString(), QString("primary_host_unavailable"));
        CTEST_CHECK(expectedWarning.seen());
        qunsetenv("SOCIETY_SYNC_TRACE");
        CTEST_CHECK(Replica::primaryHost(root.path(), scope).isEmpty());
        lock.unlock(); CTEST_WAIT_COMPARE(Replica::primaryHost(root.path(), scope), QString("desktop"));
        CTEST_WAIT_DEFAULT(sync.errorString().isEmpty()); sync.closeAndWait();
    }
    void failedStartupCanRetryTheSameContainer() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/startup-retry-XXXXXX")));
        const auto path = root.filePath("later.societycontainer"); const QString scope(64, 'a');
        Controller sync({}); sync.open(path, scope);
        CTEST_WAIT_DEFAULT(!sync.errorString().isEmpty()); CTEST_CHECK(!sync.available());
        CTEST_CHECK(QDir().mkpath(path));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(path));
        sync.open(path, scope);
        CTEST_WAIT_MESSAGE_DEFAULT(sync.available(), qPrintable(sync.errorString()));
        CTEST_CHECK(sync.errorString().isEmpty());
    }
    // A rejected or interrupted page must not look like a successful listing
    // or discard the only cursor available for a safe retry.
    void remoteBrowseReportsFailureAndRetainsRetryPosition() {
        QList<QJsonObject> requests;
        bool reject = false;
        int serial = 0;
        RemoteFiles remote([&](const QString &, const QJsonObject &payload) {
            requests.append(payload);
            return reject ? QString() : QString::number(++serial);
        });
        helper_ctest::SignalRecorder states(&remote, &RemoteFiles::stateChanged);
        helper_ctest::SignalRecorder listings(&remote, &RemoteFiles::entriesChanged);
        remote.browse("desktop", "folder");
        remote.receive("1", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "first"}}}},
                             {"nextCursor", "next"}}, "local");
        CTEST_COMPARE(remote.entries().size(), 1);
        CTEST_COMPARE(remote.nextCursor(), QString("next"));

        reject = true;
        const auto stateCount = states.size();
        remote.browse("desktop", "folder", remote.nextCursor());
        CTEST_CHECK(!remote.busy());
        CTEST_COMPARE(remote.status(), RemoteFiles::tr("The file request failed."));
        CTEST_CHECK(states.size() > stateCount); // The owning UI observes the failure.
        CTEST_COMPARE(remote.entries().size(), 1);
        CTEST_COMPARE(remote.nextCursor(), QString("next"));

        reject = false;
        remote.browse("desktop", "folder", remote.nextCursor());
        CTEST_CHECK(remote.busy()); CTEST_CHECK(remote.status().isEmpty());
        CTEST_COMPARE(requests.last().value("cursor").toString(), QString("next"));
        remote.receive("2", {{"ok", false}, {"error", "connection_lost"}}, "local");
        CTEST_CHECK(!remote.busy()); CTEST_COMPARE(remote.status(), QString("connection_lost"));
        CTEST_COMPARE(remote.entries().size(), 1); CTEST_COMPARE(remote.nextCursor(), QString("next"));

        remote.browse("desktop", "folder", remote.nextCursor());
        remote.receive("3", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "second"}}}},
                             {"nextCursor", ""}}, "local");
        CTEST_COMPARE(remote.entries().size(), 2); CTEST_CHECK(remote.nextCursor().isEmpty());

        // Starting a different host or directory at a cursor must not mix the
        // previous host's entries into the new listing.
        const auto listingCount = listings.size();
        remote.browse("other", "folder", "another-page");
        CTEST_CHECK(remote.entries().isEmpty()); CTEST_CHECK(remote.nextCursor().isEmpty());
        CTEST_CHECK(!requests.last().contains("cursor")); // The new host starts at its first page.
        CTEST_CHECK(listings.size() > listingCount);
        remote.receive("4", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "other"}}}},
                             {"nextCursor", ""}}, "local");
        CTEST_COMPARE(remote.entries().size(), 1);

        // A cursor also belongs to the current directory and the last page,
        // not merely to a host with the same name.
        QList<QJsonObject> contextRequests; int contextSerial = 0;
        RemoteFiles contexts([&](const QString &, const QJsonObject &payload) {
            contextRequests.append(payload); return QString::number(++contextSerial);
        });
        contexts.browse("host-a", "one");
        contexts.receive("1", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "a"}}}},
                               {"nextCursor", "one-next"}}, "local");
        contexts.browse("host-a", "two", "one-next");
        CTEST_CHECK(!contextRequests.last().contains("cursor"));
        CTEST_CHECK(contexts.entries().isEmpty());
        contexts.receive("2", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "b"}}}},
                               {"nextCursor", "two-next"}}, "local");
        contexts.browse("host-a", "two", "stale");
        CTEST_CHECK(!contextRequests.last().contains("cursor"));
        CTEST_CHECK(contexts.entries().isEmpty());
        contexts.receive("3", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "c"}}}},
                               {"nextCursor", "current"}}, "local");
        contexts.browse("host-b", "two", "current");
        CTEST_CHECK(!contextRequests.last().contains("cursor"));
        CTEST_CHECK(contexts.entries().isEmpty());
        contexts.receive("4", {{"ok", true}, {"entries", QJsonArray{}}, {"nextCursor", ""}}, "local");

        // A malformed page must leave the last valid page and its cursor
        // available for retry, even when the host marked the response as OK.
        int malformedSerial = 0;
        RemoteFiles malformed([&](const QString &, const QJsonObject &) { return QString::number(++malformedSerial); });
        malformed.browse("host", "folder");
        malformed.receive("1", {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "kept"}}}},
                                {"nextCursor", "retry"}}, "local");
        const QList<QJsonObject> invalidPages{
            {{"ok", true}, {"entries", "not-an-array"}, {"nextCursor", "wrong"}},
            {{"ok", true}, {"entries", QJsonArray{}}, {"nextCursor", 7}},
            {{"ok", true}, {"nextCursor", "wrong"}},
        };
        for (const auto &page : invalidPages) {
            malformed.browse("host", "folder", malformed.nextCursor());
            malformed.receive(QString::number(malformedSerial), page, "local");
            CTEST_CHECK(!malformed.busy());
            CTEST_COMPARE(malformed.status(), RemoteFiles::tr("The host returned an invalid file listing."));
            CTEST_COMPARE(malformed.entries().size(), 1);
            CTEST_COMPARE(malformed.nextCursor(), QString("retry"));
        }
        malformed.browse("host", "folder", malformed.nextCursor());
        malformed.receive(QString::number(malformedSerial),
                          {{"ok", true}, {"entries", QJsonArray{QJsonObject{{"name", "added"}}}}}, "local");
        CTEST_COMPARE(malformed.entries().size(), 2); CTEST_CHECK(malformed.nextCursor().isEmpty());
        CTEST_CHECK(malformed.status() != RemoteFiles::tr("The host returned an invalid file listing."));

        RemoteFiles unavailable({});
        unavailable.browse("desktop");
        CTEST_CHECK(!unavailable.busy());
        CTEST_COMPARE(unavailable.status(), RemoteFiles::tr("The file request failed."));
        CTEST_CHECK(unavailable.entries().isEmpty());
    }
    void remoteDownloadsOpenWriteAndCommitAsynchronously() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/async-download-XXXXXX")));
        QList<QPair<QString, QJsonObject>> requests;
        RemoteFiles remote([&](const QString &, const QJsonObject &payload) {
            const auto id = QUuid::createUuid().toString(); requests.append({id, payload}); return id;
        });
        remote.browse("desktop");
        remote.receive(requests.last().first, {{"ok", true}, {"entries", QJsonArray{}}}, "local");
        helper_ctest::SignalRecorder completed(&remote, &RemoteFiles::downloadFinished);
        const auto destination = QUrl::fromLocalFile(root.filePath("result"));
        remote.download("remote", destination);
        CTEST_COMPARE(requests.size(), 1); // Opening the destination cannot synchronously call the transport.
        CTEST_CHECK(remote.busy());
        CTEST_WAIT_COMPARE(requests.size(), 2);
        CTEST_COMPARE(requests.last().second.value("op").toString(), "stat");
        remote.receive(requests.last().first, {{"ok", true}, {"size", "6"}, {"version", "v1"}}, "local");
        CTEST_COMPARE(requests.last().second.value("op").toString(), "read");
        remote.receive(requests.last().first, {{"ok", true}, {"data", "YWJjZGVm"}, {"offset", "0"},
            {"size", "6"}, {"version", "v1"}, {"eof", true}}, "local");
        CTEST_CHECK(remote.busy()); CTEST_CHECK(completed.isEmpty());
        CTEST_WAIT_COMPARE(completed.size(), 1); CTEST_CHECK(!remote.busy());
        QFile file(destination.toLocalFile()); CTEST_CHECK(file.open(QIODevice::ReadOnly)); CTEST_COMPARE(file.readAll(), "abcdef"); file.close();

        remote.download("remote", destination);
        CTEST_WAIT_COMPARE(requests.last().second.value("op").toString(), "stat");
        remote.receive(requests.last().first, {{"ok", true}, {"size", "6"}, {"version", "v1"}}, "local");
        remote.receive(requests.last().first, {{"ok", true}, {"data", "eHl6"}, {"offset", "0"},
            {"size", "6"}, {"version", "v1"}, {"eof", true}}, "local");
        CTEST_WAIT_DEFAULT(!remote.busy()); CTEST_COMPARE(completed.size(), 1);
        CTEST_CHECK(file.open(QIODevice::ReadOnly)); CTEST_COMPARE(file.readAll(), "abcdef"); file.close();

        const auto sent = requests.size();
        remote.download("cancelled", destination); remote.reset();
        helper_ctest::processFor(30); CTEST_COMPARE(requests.size(), sent); CTEST_COMPARE(completed.size(), 1);
        CTEST_CHECK(file.open(QIODevice::ReadOnly)); CTEST_COMPARE(file.readAll(), "abcdef");
    }
    // Every synthetic response stays in the isolated test directory. A failed
    // transfer must leave the caller's old destination intact; valid empty and
    // maximum-sized chunks must still publish after the protocol checks.
    void remoteDownloadRejectsMalformedChunksAndPreservesDestination() {
        QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/download-integrity-XXXXXX"));
        CTEST_CHECK(root.isValid());
        QList<QPair<QString, QJsonObject>> requests;
        RemoteFiles remote([&](const QString &, const QJsonObject &payload) {
            const auto id = QUuid::createUuid().toString(); requests.append({id, payload}); return id;
        });
        remote.browse("desktop");
        remote.receive(requests.last().first, {{"ok", true}, {"entries", QJsonArray{}}}, "local");
        helper_ctest::SignalRecorder completed(&remote, &RemoteFiles::downloadFinished);
        const auto destination = QUrl::fromLocalFile(root.filePath("result"));
        QFile file(destination.toLocalFile()); CTEST_CHECK(file.open(QIODevice::WriteOnly));
        const QByteArray original("preserve existing bytes"); CTEST_COMPARE(file.write(original), original.size()); file.close();
        const auto begin = [&](const QString &size) {
            const auto prior = requests.size();
            remote.download("remote", destination);
            CTEST_WAIT_COMPARE(requests.size(), prior + 1);
            CTEST_COMPARE(requests.last().second.value("op").toString(), "stat");
            remote.receive(requests.last().first, {{"ok", true}, {"size", size}, {"version", "v1"}}, "local");
            CTEST_COMPARE(requests.last().second.value("op").toString(), "read");
        };
        const auto chunkBytes = iiWebServer::FileShare::ChunkBytes;
        const auto maxEncoded = ((chunkBytes + 2) / 3) * 4;
        const QList<QPair<QString, QJsonObject>> invalid{
            {"0", {{"ok", true}, {"offset", "0"}, {"size", "0"}, {"version", "v1"}, {"eof", true}}},
            {"0", {{"ok", true}, {"data", 17}, {"offset", "0"}, {"size", "0"}, {"version", "v1"}, {"eof", true}}},
            {"2", {{"ok", true}, {"data", "YQ=="}, {"offset", "0"}, {"size", "2"}, {"version", "v1"}}},
            {"2", {{"ok", true}, {"data", "YQ=="}, {"offset", "0"}, {"size", "2"}, {"version", "v1"}, {"eof", "no"}}},
            {"1", {{"ok", true}, {"data", "?"}, {"offset", "0"}, {"size", "1"}, {"version", "v1"}, {"eof", true}}},
            {QString::number(chunkBytes), {{"ok", true}, {"data", QString(qsizetype(maxEncoded + 4), QLatin1Char('A'))},
                {"offset", "0"}, {"size", QString::number(chunkBytes)}, {"version", "v1"}, {"eof", true}}},
        };
        for (const auto &entry : invalid) {
            begin(entry.first);
            const auto count = requests.size();
            remote.receive(requests.last().first, entry.second, "local");
            CTEST_WAIT_DEFAULT(!remote.busy());
            CTEST_COMPARE(requests.size(), count); CTEST_CHECK(completed.isEmpty());
            CTEST_CHECK(file.open(QIODevice::ReadOnly)); CTEST_COMPARE(file.readAll(), original); file.close();
        }

        begin("0");
        remote.receive(requests.last().first, {{"ok", true}, {"data", ""}, {"offset", "0"},
            {"size", "0"}, {"version", "v1"}, {"eof", true}}, "local");
        CTEST_WAIT_COMPARE(completed.size(), 1);
        CTEST_CHECK(file.open(QIODevice::ReadOnly)); CTEST_CHECK(file.readAll().isEmpty()); file.close();

        const QByteArray first(qsizetype(chunkBytes), 'x');
        const auto total = QString::number(chunkBytes + 1);
        begin(total); const auto firstCount = requests.size();
        remote.receive(requests.last().first, {{"ok", true}, {"data", QString::fromLatin1(first.toBase64())},
            {"offset", "0"}, {"size", total}, {"version", "v1"}, {"eof", false}}, "local");
        CTEST_WAIT_COMPARE(requests.size(), firstCount + 1);
        CTEST_COMPARE(requests.last().second.value("offset").toString(), QString::number(chunkBytes));
        remote.receive(requests.last().first, {{"ok", true}, {"data", "eg=="}, {"offset", QString::number(chunkBytes)},
            {"size", total}, {"version", "v1"}, {"eof", true}}, "local");
        CTEST_WAIT_COMPARE(completed.size(), 2);
        CTEST_CHECK(file.open(QIODevice::ReadOnly)); CTEST_COMPARE(file.readAll(), first + 'z');
    }
    // Exclusive publication is decided at the atomic commit boundary, not
    // when the async transfer is scheduled. Legacy replacement remains opt-in
    // through the unchanged download() API.
    void exclusiveRemoteDownloadPreservesConcurrentDestination() {
        QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/exclusive-download-XXXXXX"));
        CTEST_CHECK(root.isValid());
        QList<QPair<QString, QJsonObject>> requests;
        RemoteFiles remote([&](const QString &, const QJsonObject &payload) {
            const auto id = QUuid::createUuid().toString(); requests.append({id, payload}); return id;
        });
        remote.browse("desktop");
        remote.receive(requests.last().first, {{"ok", true}, {"entries", QJsonArray{}}}, "local");
        helper_ctest::SignalRecorder completed(&remote, &RemoteFiles::downloadFinished);
        const auto destination = QUrl::fromLocalFile(root.filePath("result"));
        remote.downloadNew("remote", destination);
        CTEST_WAIT_COMPARE(requests.size(), 2);
        remote.receive(requests.last().first, {{"ok", true}, {"size", "6"}, {"version", "v1"}}, "local");
        QFile collision(destination.toLocalFile()); CTEST_CHECK(collision.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        CTEST_COMPARE(collision.write("other"), qint64(5)); collision.close();
        remote.receive(requests.last().first, {{"ok", true}, {"data", "YWJjZGVm"}, {"offset", "0"},
            {"size", "6"}, {"version", "v1"}, {"eof", true}}, "local");
        CTEST_WAIT_DEFAULT(!remote.busy()); CTEST_CHECK(completed.isEmpty());
        CTEST_CHECK(collision.open(QIODevice::ReadOnly)); CTEST_COMPARE(collision.readAll(), "other"); collision.close();

        // Existing users can still explicitly replace a destination through
        // the original method; the exclusive behavior is an additive API.
        const auto before = requests.size();
        remote.download("remote", destination); CTEST_WAIT_COMPARE(requests.size(), before + 1);
        remote.receive(requests.last().first, {{"ok", true}, {"size", "6"}, {"version", "v1"}}, "local");
        remote.receive(requests.last().first, {{"ok", true}, {"data", "YWJjZGVm"}, {"offset", "0"},
            {"size", "6"}, {"version", "v1"}, {"eof", true}}, "local");
        CTEST_WAIT_COMPARE(completed.size(), 1);
        CTEST_CHECK(collision.open(QIODevice::ReadOnly)); CTEST_COMPARE(collision.readAll(), "abcdef");
    }
    void inspectionsAreQueuedReadOnlyAndDiscardSupersededContainers() {
        QTemporaryDir first((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/inspect-first-XXXXXX.societycontainer"))), second((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/inspect-next-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(first.path()));
        const auto drive = iiSocietyContainer::SocietyDrive::create(second.path()); CTEST_CHECK(drive);
        Controller sync({}); helper_ctest::SignalRecorder inspected(&sync, &Controller::containerInspected);
        auto inspectionOnOwner = std::make_shared<bool>(true);
        connect(&sync, &Controller::containerInspected, this, [this, inspectionOnOwner] { *inspectionOnOwner = *inspectionOnOwner && QThread::currentThread() == thread(); });
        sync.inspectContainer(first.path(), QString(64, 'a'));
        sync.inspectContainer(second.path(), QString(64, 'b'));
        CTEST_CHECK(inspected.isEmpty());
        CTEST_WAIT_COMPARE(inspected.size(), 1);
        CTEST_CHECK(*inspectionOnOwner);
        CTEST_COMPARE(inspected[0][0].toString(), second.path());
        CTEST_COMPARE(inspected[0][1].toString(), QString(64, 'b'));
        CTEST_COMPARE(inspected[0][3].toString(), drive->identifier());
        CTEST_CHECK(!QFileInfo::exists(second.filePath(".society-sync"))); // No replica/database creation for a UI snapshot.
        sync.inspectContainer(first.path(), {});
        sync.shutdownAsync();
        helper_ctest::processFor(20); CTEST_COMPARE(inspected.size(), 1);
        sync.open(second.path(), QString(64, 'b')); CTEST_CHECK(!sync.available());
    }
    void asynchronousShutdownDoesNotWaitForAnActiveScan() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/async-stop-XXXXXX.societycontainer")));
        const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
        QFile file(root.filePath("Models/large")); CTEST_CHECK(file.open(QIODevice::WriteOnly));
        CTEST_CHECK(file.resize(1024LL * 1024 * 1024)); file.close();
        auto sync = std::make_unique<Controller>(RequestSender{});
        helper_ctest::SignalRecorder verification(sync.get(), &Controller::verificationProgress);
        const QString scope(64, 'a'); sync->open(root.path(), scope); CTEST_WAIT_DEFAULT(sync->available());
        sync->setPeers({"trusted"}, {});
        CTEST_CHECK(sync->handle("trusted", {{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", scope},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"message", QJsonObject{{"action", "changes"}, {"container", drive->identifier()}}}}).value("pending").toBool());
        CTEST_WAIT_DEFAULT(!verification.isEmpty());
        QElapsedTimer elapsed; elapsed.start(); sync->shutdownAsync(); sync.reset();
        CTEST_CHECK_MESSAGE(elapsed.elapsed() < 100, "Mobile shutdown waited for the replica worker");
        CTEST_WAIT_DEFAULT(!QFileInfo::exists(root.filePath(".society-sync/operation.lock")));
        Replica next; CTEST_CHECK(next.open(root.path(), scope));
    }
    void processHandoffDrainsAnActiveFileScan() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/handoff-XXXXXX.societycontainer")));
        const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
        QFile file(root.filePath("Models/large")); CTEST_CHECK(file.open(QIODevice::WriteOnly));
        CTEST_CHECK(file.resize(1024LL * 1024 * 1024)); file.close();
        Controller sync({}); helper_ctest::SignalRecorder verification(&sync, &Controller::verificationProgress);
        const QString scope(64, 'a'); sync.open(root.path(), scope); CTEST_WAIT_DEFAULT(sync.available());
        sync.setPeers({"trusted"}, {});
        const QJsonObject request{{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", scope},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"message", QJsonObject{{"action", "changes"}, {"container", drive->identifier()}}}};
        CTEST_CHECK(sync.handle("trusted", request).value("pending").toBool());
        CTEST_WAIT_VERIFY(!verification.isEmpty(), 5000);
        sync.closeAndWait(); CTEST_CHECK(!sync.available());
        CTEST_CHECK(!QFileInfo::exists(root.filePath(".society-sync/operation.lock")));
        Replica successor; CTEST_CHECK_MESSAGE(successor.open(root.path(), scope), qPrintable(successor.errorString()));
        CTEST_CHECK(!sync.handle("trusted", request).value("ok").toBool());
    }
    void filesProjectionSupportsCreateReadAndPaginationWithoutExposingOtherSections() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/files-service-XXXXXX.societycontainer"))); CTEST_CHECK(root.isValid());
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        QFile model(root.filePath("Models/private")); CTEST_CHECK(model.open(QIODevice::WriteOnly)); model.write("model"); model.close();
        const auto files = filesHandler(root.path());
        const auto defaults = files("peer", {{"op", "list"}, {"path", ""}}).value("entries").toArray();
        CTEST_CHECK(defaults.isEmpty());
        CTEST_CHECK(!files("peer", {{"op", "list"}, {"path", "../Models"}}).value("ok").toBool());
        CTEST_CHECK(!files("peer", {{"op", "stat"}, {"path", QJsonArray{}}}).value("ok").toBool());
        CTEST_CHECK(!files("peer", {{"op", "list"}, {"cursor", "-1"}}).value("ok").toBool());
        CTEST_CHECK(files("peer", {{"op", "mkdir"}, {"path", "folder"}}).value("ok").toBool());
        CTEST_CHECK(!files("peer", {{"op", "mkdir"}, {"path", "folder"}}).value("ok").toBool());
        CTEST_CHECK(!files("peer", {{"op", "write"}, {"path", "missing/child"}, {"data", "Ynl0ZXM="}}).value("ok").toBool());
        CTEST_CHECK(files("peer", {{"op", "write"}, {"path", "folder/item"}, {"data", "Ynl0ZXM="}}).value("ok").toBool());
        CTEST_CHECK(!files("peer", {{"op", "write"}, {"path", "folder/item"}, {"data", "bmV3"}}).value("ok").toBool());
        const auto metadata = files("peer", {{"op", "stat"}, {"path", "folder/item"}});
        CTEST_CHECK(metadata.value("ok").toBool()); CTEST_COMPARE(metadata.value("size").toString(), "5");
        const auto data = files("peer", {{"op", "read"}, {"path", "folder/item"}, {"version", metadata.value("version")}, {"offset", "1"}});
        CTEST_CHECK(data.value("ok").toBool()); CTEST_COMPARE(QByteArray::fromBase64(data.value("data").toString().toLatin1()), QByteArray("ytes"));
        CTEST_CHECK(data.value("eof").toBool());
        CTEST_CHECK(!files("peer", {{"op", "read"}, {"path", "folder/item"}, {"version", "old"}}).value("ok").toBool());
        CTEST_CHECK(nativeTestLink(root.filePath("Models/private"), root.filePath("Files/link")));
        CTEST_CHECK(!files("peer", {{"op", "read"}, {"path", "link"}}).value("ok").toBool());
        for (int i = 0; i < 260; ++i) {
            QFile file(root.filePath("Files/" + QString::number(i))); CTEST_CHECK(file.open(QIODevice::WriteOnly)); file.write("data");
        }
        auto page = files("peer", {{"op", "list"}, {"path", ""}}); CTEST_CHECK(page.value("ok").toBool());
        CTEST_COMPARE(page.value("entries").toArray().size(), 256); CTEST_CHECK(!page.value("nextCursor").toString().isEmpty());
        auto next = files("peer", {{"op", "list"}, {"path", ""}, {"cursor", page.value("nextCursor")}});
        CTEST_COMPARE(next.value("entries").toArray().size(), 5); CTEST_CHECK(next.value("nextCursor").toString().isEmpty());
        for (const auto &entry : page.value("entries").toArray() + next.value("entries").toArray())
            CTEST_CHECK(entry.toObject().value("name").toString() != "link");
        CTEST_CHECK(removeNativeTestLink(root.filePath("Files/link")));
    }
    void endpointRequiresTheAuthenticatedPeerAndRejectsTokenMutation() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/endpoint-XXXXXX.societycontainer"))); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        Controller sync({}); sync.open(root.path(), QString(64, 'a')); CTEST_WAIT_DEFAULT(sync.available());
        QFile payload(root.filePath("Models/progress")); CTEST_CHECK(payload.open(QIODevice::WriteOnly));
        payload.write(QByteArray(2 * 1024 * 1024 + 51, 'p')); payload.close();
        helper_ctest::SignalRecorder verification(&sync, &Controller::verificationProgress);
        auto verificationOnOwner = std::make_shared<bool>(true);
        connect(&sync, &Controller::verificationProgress, this, [this, verificationOnOwner] { *verificationOnOwner = *verificationOnOwner && QThread::currentThread() == thread(); });
        QJsonObject message{{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", QString(64, 'a')},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"message", QJsonObject{{"action", "changes"}, {"container", iiSocietyContainer::SocietyDrive::open(root.path())->identifier()}}}};
        CTEST_CHECK(!sync.handle("other", message).value("ok").toBool());
        sync.setPeers({"trusted"}, {});
        auto legacy = message; legacy.remove("namespaceVersion");
        CTEST_COMPARE(sync.handle("trusted", legacy).value("error"), "namespace_authority_protocol_required");
        auto forged = message; forged.insert("message", QJsonObject{{"action", "begin"}, {"entry", QJsonObject{{"revision", QString(64, 'f')}}}});
        CTEST_COMPARE(sync.handle("trusted", forged).value("error"), "namespace_proposal_required");
        auto otherScope = message; otherScope.insert("scope", QString(64, 'b'));
        CTEST_CHECK(!sync.handle("trusted", otherScope).value("ok").toBool());
        CTEST_CHECK(sync.handle("trusted", message).value("pending").toBool());
        CTEST_WAIT_DEFAULT(sync.handle("trusted", message).value("result").toObject().value("ok").toBool());
        CTEST_WAIT_DEFAULT(verification.size() >= 2);
        CTEST_CHECK(*verificationOnOwner);
        CTEST_COMPARE(verification.last()[1].toLongLong(), qint64(2 * 1024 * 1024 + 51));
        CTEST_COMPARE(verification.last()[1], verification.last()[2]);
        auto changed = message; changed.insert("message", QJsonObject{{"action", "changes"}, {"container", iiSocietyContainer::SocietyDrive::open(root.path())->identifier()}, {"after", "1"}});
        CTEST_COMPARE(sync.handle("trusted", changed).value("error").toString(), "different_request_token_reuse");
        sync.close(); CTEST_CHECK(!sync.available()); CTEST_CHECK(!sync.handle("trusted", message).value("ok").toBool());
    }
    void aClientSynchronizesBothDirectionsOverRealLocalTls() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/tls-host-XXXXXX.societycontainer"))), mobile((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/tls-client-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(mobile.path()));
        QFile file(root.filePath("Models/host.bin")); CTEST_CHECK(file.open(QIODevice::WriteOnly)); file.write(QByteArray(700000, 'h')); file.close();
        QFile local(mobile.filePath("Files/mobile.txt")); CTEST_CHECK(local.open(QIODevice::WriteOnly)); local.write("mobile edit"); local.close();
        iiWebServer::LanPeer host, client;
        QElapsedTimer clock;
        clock.start();
        const bool trace = qEnvironmentVariableIntValue("SOCIETY_SYNC_TRACE") == 1;
        const auto mark = [&](const char *event) {
            if (trace) std::fprintf(stderr, "local_tls elapsed_ms=%lld event=%s\n", static_cast<long long>(clock.elapsed()), event);
        };
        Controller hosting({}), syncing([&](const auto &peer, const auto &message) {
            if (trace) mark(qPrintable(message.value("message").toObject().value("action").toString()));
            return client.request(peer, message);
        });
        connect(&syncing, &Controller::synchronized, &syncing, [&] { mark("synchronized"); });
        ManualStatusExecutor receiver;
        QList<int> hostStates, clientStates;
        auto hostWatch = hosting.status().subscribe(receiver, [&](auto event) { hostStates.append(event.value); });
        auto clientWatch = syncing.status().subscribe(receiver, [&](auto event) { clientStates.append(event.value); });
        CTEST_CHECK(hostWatch); CTEST_CHECK(clientWatch);
        syncing.setContentPolicy(Synchronizer::ContentPolicy::FullReplica);
        const auto files = filesHandler(root.path());
        CTEST_CHECK(host.startHost("desktop", "Desktop", [&](const auto &peer, const auto &message) {
            return message.value("op") == "society.sync" ? hosting.handle(peer, message) : files(peer, message);
        }, {"127.0.0.1"}, iiWebServer::Address::loopback()));
        CTEST_CHECK_MESSAGE(client.join(host.createOffer(), "phone", "Phone"), qPrintable(client.errorString()));
        CTEST_WAIT_MESSAGE_DEFAULT(client.connected(), qPrintable(client.errorString()));
        hosting.open(root.path(), QString(64, 'a')); syncing.open(mobile.path(), QString(64, 'a'));
        CTEST_WAIT_DEFAULT(hosting.available() && syncing.available());
        // The product obtains these peers from account-authenticated pairing.
        // This transport test supplies an isolated synthetic authorization set.
        hosting.setPeers({"phone"}, {});
        auto allTransportsLocal = std::make_shared<bool>(true);
        connect(&client, &iiWebServer::LanPeer::completed, &syncing, [&, allTransportsLocal](auto id, auto result, auto transport) {
            *allTransportsLocal = *allTransportsLocal && transport == "local"; syncing.receive(id, result);
        });
        helper_ctest::SignalRecorder completed(&syncing, &Controller::synchronized);
        syncing.setPeers({"desktop"}, {"desktop"});
        CTEST_WAIT_MESSAGE_TIMEOUT(completed.size() > 0, qPrintable(syncing.errorString()), 30000);
        receiver.drain();
        CTEST_CHECK(hostStates.contains(1)); CTEST_CHECK(hostStates.contains(2));
        CTEST_CHECK(clientStates.contains(1)); CTEST_CHECK(clientStates.contains(2));
        // A completed snapshot can precede the authority's next indexing batch.
        // Wait for the actual payload, not the first empty metadata round trip.
        CTEST_WAIT_MESSAGE_TIMEOUT(QFileInfo::exists(mobile.filePath("Models/host.bin")), qPrintable(syncing.errorString()), 30000);
        QFile copy(mobile.filePath("Models/host.bin")); CTEST_CHECK(copy.open(QIODevice::ReadOnly)); CTEST_COMPARE(copy.readAll(), QByteArray(700000, 'h'));
        CTEST_COMPARE(iiSocietyContainer::SocietyDrive::open(mobile.path())->identifier(), iiSocietyContainer::SocietyDrive::open(root.path())->identifier());
        CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/mobile.txt")));
        CTEST_CHECK(local.open(QIODevice::WriteOnly)); local.write("mobile edit"); local.close();
        mark("upload_first");
        completed.clear();
        // A local filesystem edit must propagate without a UI/manual sync call.
        CTEST_WAIT_VERIFY(QFileInfo::exists(root.filePath("Files/mobile.txt")), 5000);
        QFile uploaded(root.filePath("Files/mobile.txt")); CTEST_CHECK(uploaded.open(QIODevice::ReadOnly)); CTEST_COMPARE(uploaded.readAll(), QByteArray("mobile edit"));
        uploaded.close();
        // Host file visibility precedes the canonical revision round trip.
        // Measure each idle filesystem event after that round trip completes;
        // NamespaceTests separately edits during the upload acknowledgement.
        CTEST_WAIT_VERIFY(!completed.isEmpty(), 30000); completed.clear();
        CTEST_CHECK(local.open(QIODevice::WriteOnly | QIODevice::Truncate)); local.write("same file changed"); local.close();
        mark("update_ready");
        CTEST_WAIT_VERIFY(([&] { QFile f(root.filePath("Files/mobile.txt")); return f.open(QIODevice::ReadOnly) && f.readAll() == "same file changed"; })(), 1800);
        mark("update_visible");
        CTEST_WAIT_VERIFY(!completed.isEmpty(), 30000); completed.clear();
        QFile hostEdit(root.filePath("Files/host-edit")); CTEST_CHECK(hostEdit.open(QIODevice::WriteOnly)); hostEdit.write("host event"); hostEdit.close();
        CTEST_WAIT_VERIFY(QFileInfo::exists(mobile.filePath("Files/host-edit")), 5000);
        CTEST_WAIT_VERIFY(([&] { QFile f(mobile.filePath("Files/host-edit")); return f.open(QIODevice::ReadOnly) && f.readAll() == "host event"; })(), 5000);
        CTEST_WAIT_VERIFY(!completed.isEmpty(), 30000); completed.clear();
        CTEST_CHECK(hostEdit.open(QIODevice::WriteOnly | QIODevice::Truncate)); hostEdit.write("host update"); hostEdit.close();
        CTEST_WAIT_VERIFY(([&] { QFile f(mobile.filePath("Files/host-edit")); return f.open(QIODevice::ReadOnly) && f.readAll() == "host update"; })(), 5000);
        CTEST_CHECK(!client.hosting());
        CTEST_CHECK(!files("phone", {{"op", "list"}, {"path", "../Models"}}).value("ok").toBool());
        CTEST_CHECK(*allTransportsLocal);
        // A connected peer is authorized to sync, but an established mirror
        // cannot serve its local proposal log as the host's change list.
        const QJsonObject reverse{{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1},
            {"scope", QString(64, 'a')}, {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"message", QJsonObject{{"action", "changes"},
                {"container", iiSocietyContainer::SocietyDrive::open(mobile.path())->identifier()}}}};
        CTEST_CHECK(syncing.handle("desktop", reverse).value("pending").toBool());
        QJsonObject refused;
        CTEST_WAIT_DEFAULT((refused = syncing.handle("desktop", reverse)).contains("result"));
        CTEST_COMPARE(refused.value("result").toObject().value("error").toString(), QString("mirror_cannot_be_primary_host"));
        syncing.close(); hosting.close(); client.stop(); host.stop();
    }
    void anIdleHostArchivesExternalFilesAfterPublishingItsNamespace() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/provider-intake-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        QFile file(root.filePath("Files/external.txt")); CTEST_CHECK(file.open(QIODevice::WriteOnly)); file.write("external input"); file.close();
        Controller controller({}); controller.open(root.path(), QString(64, 'a'));
        CTEST_WAIT_DEFAULT(controller.available());
        Replica observer; CTEST_CHECK(observer.open(root.path(), QString(64, 'a')));
        CTEST_WAIT_VERIFY(observer.objectMetadata("files/external.txt").value("kind") == "file", 30000);
        const auto storage = iiSocietyContainer::SharedStorage::open(root.path()); CTEST_CHECK(storage);
        CTEST_COMPARE(storage->fileTracking(iiSocietyContainer::StoreSection::Files, "external.txt").value("status"), "pending");
        CTEST_CHECK(!QFileInfo::exists(root.filePath(".society-file-provider/store/objects.sqlite3")));
        QString error;
        CTEST_CHECK_MESSAGE(storage->recordFileForUserJob(iiSocietyContainer::StoreSection::Files, "external.txt", &error), qPrintable(error));
        const auto tracked = storage->fileTracking(iiSocietyContainer::StoreSection::Files, "external.txt", &error);
        CTEST_COMPARE(tracked.value("status"), "ready");
        CTEST_COMPARE(tracked.value("resourceStatus"), "directory-metadata-only");
        CTEST_CHECK(!tracked.value("catalogKey").toString().isEmpty());
        CTEST_CHECK(tracked.value("rawKey").toString().isEmpty());
        CTEST_CHECK(tracked.value("sessionKey").toString().isEmpty());
        CTEST_CHECK(!QFileInfo::exists(root.filePath(".society-file-provider/store/objects.sqlite3")));
        QFile original(root.filePath("Files/external.txt"));
        CTEST_CHECK(original.open(QIODevice::ReadOnly)); CTEST_COMPARE(original.readAll(), QByteArray("external input"));
        observer.close(); controller.close();
    }
};
int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    ControllerTests tests;
    struct FlushDeferredDeletes {
        ~FlushDeferredDeletes() { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); }
    };
#ifdef Q_OS_WIN
    runner.run("desktopPollDoesNotReplayWhileBusy", [&] { FlushDeferredDeletes cleanup; tests.desktopPollDoesNotReplayWhileBusy(); });
    runner.run("unchangedDesktopMirrorActuallyReachesIdleInterval", [&] { FlushDeferredDeletes cleanup; tests.unchangedDesktopMirrorActuallyReachesIdleInterval(); });
#endif
    runner.run("failingAdaptersDoNotStopTheController", [&] { FlushDeferredDeletes cleanup; tests.failingAdaptersDoNotStopTheController(); });
    runner.run("transientOperationLockKeepsTheOriginalRequestPending", [&] { FlushDeferredDeletes cleanup; tests.transientOperationLockKeepsTheOriginalRequestPending(); });
    runner.run("hostSelectionRetriesTheLocalOperationLockWithoutBlockingTheCaller", [&] { FlushDeferredDeletes cleanup; tests.hostSelectionRetriesTheLocalOperationLockWithoutBlockingTheCaller(); });
    runner.run("failedStartupCanRetryTheSameContainer", [&] { FlushDeferredDeletes cleanup; tests.failedStartupCanRetryTheSameContainer(); });
    runner.run("remoteBrowseReportsFailureAndRetainsRetryPosition", [&] { FlushDeferredDeletes cleanup; tests.remoteBrowseReportsFailureAndRetainsRetryPosition(); });
    runner.run("remoteDownloadsOpenWriteAndCommitAsynchronously", [&] { FlushDeferredDeletes cleanup; tests.remoteDownloadsOpenWriteAndCommitAsynchronously(); });
    runner.run("remoteDownloadRejectsMalformedChunksAndPreservesDestination", [&] { FlushDeferredDeletes cleanup; tests.remoteDownloadRejectsMalformedChunksAndPreservesDestination(); });
    runner.run("exclusiveRemoteDownloadPreservesConcurrentDestination", [&] { FlushDeferredDeletes cleanup; tests.exclusiveRemoteDownloadPreservesConcurrentDestination(); });
    runner.run("inspectionsAreQueuedReadOnlyAndDiscardSupersededContainers", [&] { FlushDeferredDeletes cleanup; tests.inspectionsAreQueuedReadOnlyAndDiscardSupersededContainers(); });
    runner.run("asynchronousShutdownDoesNotWaitForAnActiveScan", [&] { FlushDeferredDeletes cleanup; tests.asynchronousShutdownDoesNotWaitForAnActiveScan(); });
    runner.run("processHandoffDrainsAnActiveFileScan", [&] { FlushDeferredDeletes cleanup; tests.processHandoffDrainsAnActiveFileScan(); });
    runner.run("filesProjectionSupportsCreateReadAndPaginationWithoutExposingOtherSections", [&] { FlushDeferredDeletes cleanup; tests.filesProjectionSupportsCreateReadAndPaginationWithoutExposingOtherSections(); });
    runner.run("endpointRequiresTheAuthenticatedPeerAndRejectsTokenMutation", [&] { FlushDeferredDeletes cleanup; tests.endpointRequiresTheAuthenticatedPeerAndRejectsTokenMutation(); });
    runner.run("aClientSynchronizesBothDirectionsOverRealLocalTls", [&] { FlushDeferredDeletes cleanup; tests.aClientSynchronizesBothDirectionsOverRealLocalTls(); });
    runner.run("anIdleHostArchivesExternalFilesAfterPublishingItsNamespace", [&] { FlushDeferredDeletes cleanup; tests.anIdleHostArchivesExternalFilesAfterPublishingItsNamespace(); });
    return runner.result();
}
