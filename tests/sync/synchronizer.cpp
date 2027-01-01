#include "../TestWorkspace.h"
#include "../../src/Sync/NativeControlPaths_p.h"
#include <iiSocietyHelper/Sync/Synchronizer.h>
#include <iiSocietyHelper/Sync/Controller.h>
#include <SocietyDrive.h>
#include <SharedStorage.h>
#include <StorageMap.h>
#include <DirectoryMetadataIndex.h>
#include <iiFileProviderPresentation.h>
#include <QDir>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QFile>
#include <QJsonArray>
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include <QCoreApplication>
#include <QEvent>
#include <exception>
#include <memory>
#include <QTemporaryDir>
#include <QTimer>
#include <QElapsedTimer>
#include <QProcess>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QScopeGuard>
#include <QUuid>

using namespace iiSocietyHelper::Sync;
static void put(const QString &path, QByteArray data) { QDir().mkpath(QFileInfo(path).absolutePath()); QFile f(path); CTEST_CHECK(f.open(QIODevice::WriteOnly)); CTEST_COMPARE(f.write(data), data.size()); }
static QByteArray get(const QString &path) { QFile f(path); if (!f.open(QIODevice::ReadOnly)) return {}; return f.readAll(); }
class SyncTests : public QObject {
    void cycle(Replica &client, Replica &host, QList<QJsonObject> *requests = nullptr,
               const QString &clientPeer = QStringLiteral("client")) {
        Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
        bool scopeMatches = true;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
            if (requests) requests->append(wire.value("message").toObject());
            scopeMatches &= wire.value("scope").toString() == QString(64, 'a');
            const auto reply = host.handle(clientPeer, wire.value("message").toObject());
            sync.receive(id, {{"ok", true}, {"result", reply}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
        CTEST_CHECK(scopeMatches);
        CTEST_CHECK_MESSAGE(completed[0][1].toBool(), qPrintable(completed[0][2].toString()));
    }
public:
    // Direct receivers can fail before issuing a reply or after consuming it.
    // Neither an old request nor its terminal signal may fail a new generation.
    void receiverExceptionsStayWithTheCurrentRequest() {
        const auto root = society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
        QTemporaryDir a(root + "/events-client-XXXXXX.societycontainer"), b(root + "/events-host-XXXXXX.societycontainer");
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path()) && iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host;
        CTEST_CHECK(client.open(a.path(), QString(64, 'a')) && host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        Synchronizer sync(&client);
        helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        int notifications = 0;
        connect(&sync, &Synchronizer::finished, &sync, [&] { ++notifications; throw 1; });
        CTEST_CHECK(sync.start("host"));
        bool escaped = false;
        try { sync.stop(); } catch (...) { escaped = true; }
        CTEST_CHECK(!escaped && !sync.busy() && done.size() == 1 && notifications == 1);
        bool reject = true;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, const auto &, const auto &wire) {
            if (reject) { reject = false; throw 2; }
            const auto request = wire.value("message").toObject();
            const auto response = host.handle("client", request);
            sync.receive(id, {{"ok", true}, {"result", response}});
            if (request.value("action") == "describe") throw 3;
        });
        CTEST_CHECK(sync.start("host"));
        CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 2, 5000);
        CTEST_CHECK(!sync.busy() && !done[1][1].toBool());
        CTEST_COMPARE(done[1][2].toString(), QStringLiteral("sync_request_callback_failed"));
        int bindings = 0, validations = 0, advances = 0;
        connect(&sync, &Synchronizer::mirrorChanged, &sync, [&] { ++bindings; throw 4; });
        connect(&sync, &Synchronizer::hostValidated, &sync, [&] { ++validations; throw 5; });
        connect(&sync, &Synchronizer::progress, &sync, [&] { ++advances; throw 6; });
        put(a.filePath("Files/next"), "after error");
        CTEST_CHECK(sync.start("host"));
        CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 3, 20000);
        CTEST_CHECK_MESSAGE(done[2][1].toBool(), qPrintable(done[2][2].toString()));
        CTEST_CHECK(!sync.busy() && notifications == 3 && bindings && validations && advances);
        CTEST_COMPARE(sync.callbackFailureCount(), quint64(notifications + bindings + validations + advances + 2));
        CTEST_COMPARE(get(b.filePath("Files/next")), QByteArray("after error"));

        auto disposable = std::make_unique<Synchronizer>(&client);
        connect(disposable.get(), &Synchronizer::finished, this, [&] { disposable.reset(); throw 7; });
        CTEST_CHECK(disposable->start("host"));
        disposable->setExpectedHost("replacement", host.containerId());
        CTEST_CHECK(!disposable);
    }

    // A fault in the second acknowledgement must leave both matching local
    // proposals retryable. The remote files have already been published.
    void matchingAcknowledgementsRollbackTogether() {
        const auto root = society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
        QTemporaryDir a(root + "/ack-client-XXXXXX.societycontainer"), b(root + "/ack-host-XXXXXX.societycontainer");
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path()) && iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host;
        CTEST_CHECK(client.open(a.path(), QString(64, 'a')) && host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        put(a.filePath("Files/ack-a"), "one");
        put(a.filePath("Files/ack-b"), "two");
        CTEST_CHECK(client.scan());
        const auto beforeA = client.record("files/ack-a"), beforeB = client.record("files/ack-b");
        CTEST_CHECK(!beforeA.isEmpty() && !beforeB.isEmpty());
        const auto name = QUuid::createUuid().toString();
        const auto clean = qScopeGuard([&] { QSqlDatabase::removeDatabase(name); });
        auto fault = QSqlDatabase::addDatabase("QSQLITE", name);
        fault.setDatabaseName(a.filePath(".society-sync/journal.sqlite"));
        CTEST_CHECK(fault.open());
        QSqlQuery sql(fault);
        CTEST_CHECK(sql.exec("CREATE TRIGGER reject_second BEFORE UPDATE ON entries "
            "WHEN NEW.path='files/ack-b' AND instr(CAST(NEW.data AS TEXT),'\"revision\"')>0 "
            "BEGIN SELECT RAISE(ABORT, 'acknowledgement unavailable'); END"));
        Synchronizer sync(&client);
        helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, const auto &, const auto &wire) {
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host"));
        CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(!done[0][1].toBool() && !sync.busy());
        CTEST_COMPARE(get(b.filePath("Files/ack-a")), QByteArray("one"));
        CTEST_COMPARE(get(b.filePath("Files/ack-b")), QByteArray("two"));
        CTEST_COMPARE(client.record("files/ack-a"), beforeA);
        CTEST_COMPARE(client.record("files/ack-b"), beforeB);
        CTEST_CHECK(sql.exec("DROP TRIGGER reject_second"));
        CTEST_CHECK(sync.start("host"));
        CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 2, 20000);
        CTEST_CHECK_MESSAGE(done[1][1].toBool(), qPrintable(done[1][2].toString()));
        for (const auto *path : {"files/ack-a", "files/ack-b"}) {
            CTEST_CHECK(!host.record(path).value("revision").toString().isEmpty());
            CTEST_COMPARE(client.record(path).value("revision"), host.record(path).value("revision"));
        }

        // Edit the second proposal after the host consumed its bytes. The
        // matching prefix can commit, but the new local bytes must survive.
        put(a.filePath("Files/ack-a"), "next a");
        put(a.filePath("Files/ack-b"), "next b");
        Synchronizer edited(&client);
        helper_ctest::SignalRecorder completed(&edited, &Synchronizer::finished);
        bool changed = false;
        connect(&edited, &Synchronizer::requestReady, &edited, [&](const auto &id, const auto &, const auto &wire) {
            const auto request = wire.value("message").toObject();
            const auto response = host.handle("client", request);
            if (!changed && request.value("action") == "commit" && response.value("complete").toBool()
                && request.value("entry").toObject().value("path") == "files/ack-b") {
                put(a.filePath("Files/ack-b"), "edited while awaiting confirmation");
                changed = true;
            }
            edited.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(edited.start("host"));
        CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
        CTEST_CHECK_MESSAGE(completed[0][1].toBool(), qPrintable(completed[0][2].toString()));
        CTEST_CHECK(changed);
        CTEST_COMPARE(get(a.filePath("Files/ack-b")), QByteArray("edited while awaiting confirmation"));
        cycle(client, host);
        CTEST_COMPARE(get(b.filePath("Files/ack-b")), QByteArray("edited while awaiting confirmation"));
    }

    // A direct observer may stop a ready mirror during the binding notification.
    // The cancelled generation must not announce a usable host afterwards.
    void cancellationFromMirrorNotificationDoesNotValidateHost() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/cancel-binding-a-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/cancel-binding-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool stopped = false; int validations = 0;
        connect(&sync, &Synchronizer::mirrorChanged, &sync, [&](const auto &) { stopped = true; sync.stop(); });
        connect(&sync, &Synchronizer::hostValidated, &sync, [&](const auto &) { ++validations; });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, auto, const auto &wire) {
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(stopped); CTEST_CHECK(!done[0][1].toBool()); CTEST_COMPARE(done[0][2].toString(), QString("cancelled"));
        CTEST_COMPARE(validations, 0); CTEST_CHECK(!sync.busy());
    }
    // The completion notification during first adoption has the same stop
    // boundary as the notification for an already established mirror.
    void cancellationAtBootstrapCompletionDoesNotValidateHost() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/cancel-bootstrap-a-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/cancel-bootstrap-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool stopped = false; int validations = 0;
        connect(&sync, &Synchronizer::mirrorChanged, &sync, [&](const QJsonObject &binding) {
            if (binding.value("complete").toBool()) { stopped = true; sync.stop(); }
        });
        connect(&sync, &Synchronizer::hostValidated, &sync, [&](const auto &) { ++validations; });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, auto, const auto &wire) {
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(stopped); CTEST_CHECK(!done[0][1].toBool()); CTEST_COMPARE(done[0][2].toString(), QString("cancelled"));
        CTEST_COMPARE(validations, 0); CTEST_CHECK(!sync.busy());
        cycle(client, host);
    }
    // Host-validation observers can immediately select another run. Only the
    // new run is allowed to request its first changes page.
    void restartFromHostValidationDoesNotRequestAnOldPage() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-host-a-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-host-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool restarted = false, restartSucceeded = false; int changes = 0;
        connect(&sync, &Synchronizer::hostValidated, &sync, [&](const auto &) {
            if (!restarted) { restarted = true; sync.stop(); restartSucceeded = sync.start("host"); }
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, auto, const auto &wire) {
            const auto message = wire.value("message").toObject();
            if (restarted && message.value("action") == "changes") ++changes;
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", message)}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_VERIFY(done.size() >= 2, 30000);
        CTEST_CHECK(restarted); CTEST_CHECK(restartSucceeded); CTEST_CHECK(!done[0][1].toBool());
        CTEST_CHECK_MESSAGE(done[1][1].toBool(), qPrintable(done[1][2].toString()));
        CTEST_COMPARE(changes, 1);
    }
    // Restarting from a progress observer must negotiate a fresh manifest
    // before the replacement generation is allowed to request file bytes.
    void restartFromProgressDoesNotSendStaleChunks() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-progress-a-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-progress-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        const QByteArray payload(900000, 'r'); put(b.filePath("Models/restart.bin"), payload);
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool restarted = false, restartSucceeded = false, freshManifest = false, prematureRead = false;
        connect(&sync, &Synchronizer::progress, &sync, [&](const QString &path, auto, auto) {
            if (!restarted && path == "models/restart.bin") {
                restarted = true; sync.stop(); restartSucceeded = sync.start("host");
            }
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, auto, const auto &wire) {
            const auto message = wire.value("message").toObject(); const auto action = message.value("action").toString();
            if (restarted && action == "manifest") freshManifest = true;
            if (restarted && action == "read" && !freshManifest) prematureRead = true;
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", message)}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 2, 30000);
        CTEST_CHECK(restarted); CTEST_CHECK(restartSucceeded); CTEST_CHECK(!done[0][1].toBool());
        CTEST_CHECK(!prematureRead); CTEST_CHECK(freshManifest);
        CTEST_CHECK_MESSAGE(done[1][1].toBool(), qPrintable(done[1][2].toString()));
        CTEST_COMPARE(get(a.filePath("Models/restart.bin")), payload);
    }
    // Inline and chunked uploads have separate completion paths. Neither may
    // continue an old manifest after an observer starts a replacement run.
    void restartFromUploadProgressDoesNotSendStaleWork(bool inlined) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-upload-a-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-upload-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        const QByteArray payload(inlined ? 64 : 900000, 'u'); put(a.filePath("Files/restart.bin"), payload);
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool restarted = false, restartSucceeded = false, freshManifest = false, prematureWork = false;
        connect(&sync, &Synchronizer::progress, &sync, [&](const QString &path, auto, auto) {
            if (!restarted && path == "files/restart.bin") {
                restarted = true; sync.stop(); restartSucceeded = sync.start("host");
            }
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, auto, const auto &wire) {
            const auto message = wire.value("message").toObject(); const auto action = message.value("action").toString();
            if (restarted && action == "manifest") freshManifest = true;
            if (restarted && !freshManifest && (action == "begin" || action == "chunk" || action == "commit" || action == "snapshot.complete")) prematureWork = true;
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", message)}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_VERIFY(done.size() >= 2, 30000);
        CTEST_CHECK(restarted); CTEST_CHECK(restartSucceeded); CTEST_CHECK(!done[0][1].toBool());
        CTEST_CHECK(!prematureWork); CTEST_CHECK(freshManifest);
        CTEST_CHECK_MESSAGE(done[1][1].toBool(), qPrintable(done[1][2].toString()));
        CTEST_COMPARE(get(b.filePath("Files/restart.bin")), payload);
    }
    // Account-authorized desktop adoption merges both working trees. A failed
    // identity check must not change either UUID or a single local file.
    void accountDesktopFirstJoinMergesExistingFiles() {
        QTemporaryDir local((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/desktop-merge-local-XXXXXX.societycontainer")));
        QTemporaryDir primary((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/desktop-merge-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(local.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(primary.path()));
        put(local.filePath("Files/local/note.txt"), "client original");
        put(primary.filePath("Models/host.bin"), "host original");
        put(local.filePath("Files/collision.txt"), "client collision");
        put(primary.filePath("Files/collision.txt"), "host collision");
        Replica client, host;
        CTEST_CHECK(client.open(local.path(), QString(64, 'a')));
        CTEST_CHECK(host.open(primary.path(), QString(64, 'a')));
        const auto oldId = client.containerId();
        const auto run = [&](const QString &expected) {
            Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
            CTEST_CHECK(sync.setMergeInitialLocalFiles(true));
            CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
            sync.setExpectedHost("host", expected);
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
                sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 30000);
            return completed[0][1].toBool();
        };
        CTEST_CHECK(!run(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        CTEST_COMPARE(client.containerId(), oldId);
        CTEST_COMPARE(get(local.filePath("Files/local/note.txt")), QByteArray("client original"));
        CTEST_CHECK(run(host.containerId()));
        CTEST_CHECK(run(host.containerId()));
        CTEST_CHECK(run(host.containerId()));
        CTEST_COMPARE(client.containerId(), host.containerId());
        CTEST_COMPARE(get(primary.filePath("Files/local/note.txt")), QByteArray("client original"));
        // MetadataFirst need not download an untouched model immediately.
        CTEST_CHECK(!client.record("models/host.bin").isEmpty());
        const auto copies = QDir(local.filePath("Files")).entryList({"collision.txt.sync-conflict-*"}, QDir::Files);
        CTEST_COMPARE(copies.size(), 1);
        const QSet<QByteArray> values{get(local.filePath("Files/collision.txt")), get(local.filePath("Files/" + copies[0]))};
        CTEST_COMPARE(values, (QSet<QByteArray>{"client collision", "host collision"}));
        CTEST_COMPARE(get(primary.filePath("Files/collision.txt")), get(local.filePath("Files/collision.txt")));
        CTEST_COMPARE(get(primary.filePath("Files/" + copies[0])), get(local.filePath("Files/" + copies[0])));
    }
    // A process interruption after a partial host download must not rescan a
    // partially imported snapshot as local deletions or discard old proposals.
    void accountDesktopFirstJoinResumesAfterInterruption() {
        QTemporaryDir local((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/desktop-resume-local-XXXXXX.societycontainer")));
        QTemporaryDir primary((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/desktop-resume-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(local.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(primary.path()));
        put(local.filePath("Files/nested/local.txt"), "offline original");
        const QByteArray hostBytes(900000, 'h'); put(primary.filePath("Models/host.bin"), hostBytes);
        Replica client, host;
        CTEST_CHECK(client.open(local.path(), QString(64, 'a')));
        CTEST_CHECK(host.open(primary.path(), QString(64, 'a')));
        {
            Synchronizer sync(&client); bool interrupted = false;
            CTEST_CHECK(sync.setMergeInitialLocalFiles(true));
            sync.setExpectedHost("host", host.containerId());
            connect(&sync, &Synchronizer::progress, &sync, [&](const QString &path, qint64, qint64) {
                if (path == "models/host.bin") { interrupted = true; sync.stop(); }
            });
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
                sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_VERIFY(interrupted, 30000);
        }
        CTEST_CHECK(client.bootstrapping());
        CTEST_COMPARE(get(local.filePath("Files/nested/local.txt")), QByteArray("offline original"));
        client.close(); CTEST_CHECK(client.open(local.path(), QString(64, 'a')));
        for (int round = 0; round < 2; ++round) {
            Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
            CTEST_CHECK(sync.setMergeInitialLocalFiles(true)); sync.setExpectedHost("host", host.containerId());
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
                sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 30000);
            CTEST_CHECK_MESSAGE(completed[0][1].toBool(), qPrintable(completed[0][2].toString()));
        }
        CTEST_CHECK(!client.bootstrapping());
        CTEST_COMPARE(get(local.filePath("Models/host.bin")), hostBytes);
        CTEST_COMPARE(get(primary.filePath("Files/nested/local.txt")), QByteArray("offline original"));
        CTEST_COMPARE(get(local.filePath("Files/nested/local.txt")), QByteArray("offline original"));
    }
    void accountHostReplacementPreservesOldEditsAndRejectsWrongContainer() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/account-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/account-b-XXXXXX.societycontainer"))), c((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/account-c-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(c.path()));
        Replica client, oldHost, newHost;
        CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(oldHost.open(b.path(), QString(64, 'a'))); CTEST_CHECK(newHost.open(c.path(), QString(64, 'a')));
        cycle(client, oldHost); put(a.filePath("Files/offline"), "old-host-only"); put(c.filePath("Files/new"), "new-host-data");
        Synchronizer sync(&client); helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            sync.receive(id, {{"ok", true}, {"result", newHost.handle("phone", wire.value("message").toObject())}});
        });
        sync.setExpectedHost("new-mac", oldHost.containerId()); CTEST_CHECK(sync.start("new-mac"));
        CTEST_WAIT_COMPARE(finished.size(), 1); CTEST_COMPARE(finished[0][2].toString(), QString("account_host_mismatch"));
        CTEST_COMPARE(client.containerId(), oldHost.containerId()); CTEST_COMPARE(get(a.filePath("Files/offline")), QByteArray("old-host-only"));
        finished.clear(); sync.setExpectedHost("new-mac", newHost.containerId()); CTEST_CHECK(sync.start("new-mac"));
        CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000); CTEST_CHECK_MESSAGE(finished[0][1].toBool(), qPrintable(finished[0][2].toString()));
        CTEST_COMPARE(client.binding().value("host").toString(), QString("new-mac")); CTEST_COMPARE(client.containerId(), newHost.containerId());
        CTEST_COMPARE(get(a.filePath("Files/new")), QByteArray("new-host-data")); CTEST_CHECK(!QFileInfo::exists(c.filePath("Files/offline")));
        CTEST_COMPARE(get(a.filePath(client.binding().value("recovery").toString() + "/Files/offline")), QByteArray("old-host-only"));
    }
    void boundedWindowHandlesReorderedReplies(int window, bool upload, bool legacy) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/window-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/window-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        QByteArray bytes(5 * 1024 * 1024 + 123, Qt::Uninitialized);
        for (qsizetype i = 0; i < bytes.size(); ++i) bytes[i] = char((i * 31 + i / 256) % 251);
        put((upload ? a : b).filePath("Models/window.bin"), bytes);
        Synchronizer sync(&client); CTEST_CHECK(sync.setTransferWindow(window)); CTEST_CHECK(!sync.setTransferWindow(0)); CTEST_CHECK(!sync.setTransferWindow(5));
        helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished); int outstanding = 0, peak = 0; qint64 previous = 0;
        bool progressOrderValid = true, progressTotalValid = true;
        connect(&sync, &Synchronizer::progress, &sync, [&](const auto &path, qint64 completed, qint64 total) {
            if (!path.endsWith("window.bin")) return;
            progressOrderValid &= completed > previous; previous = completed;
            progressTotalValid &= total == bytes.size();
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto message = wire.value("message").toObject(); auto result = host.handle("client", message);
            if (legacy) result.remove("transferWindow");
            const bool chunk = message.value("action") == (upload ? "chunk" : "read");
            const auto position = message.value("offset").toString().toLongLong() / Replica::ChunkBytes;
            if (chunk) { ++outstanding; peak = qMax(peak, outstanding); }
            QTimer::singleShot(chunk ? 40 + (3 - position % 4) * 8 : 0, &sync, [&, id, result, chunk] {
                if (chunk) --outstanding;
                const QJsonObject response{{"ok", true}, {"result", result}};
                sync.receive(id, response); sync.receive(id, response); // A duplicate must not advance the cursor twice.
            });
        });
        QElapsedTimer elapsed; elapsed.start(); CTEST_CHECK(sync.start("host")); CTEST_CHECK(!sync.setTransferWindow(1));
        CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 15000);
        CTEST_CHECK_MESSAGE(done[0][1].toBool(), qPrintable(done[0][2].toString()));
        CTEST_CHECK(progressOrderValid); CTEST_CHECK(progressTotalValid);
        CTEST_COMPARE(peak, legacy ? 1 : window); CTEST_COMPARE(outstanding, 0); CTEST_COMPARE(previous, bytes.size());
        CTEST_COMPARE(get((upload ? b : a).filePath("Models/window.bin")), bytes);
        qInfo("transfer window=%d legacy=%d upload=%d bytes=%lld elapsed_ms=%lld", window, legacy, upload, qlonglong(bytes.size()), elapsed.elapsed());
    }
    void smallChangesAndDeletionDoNotWaitForBulkTransfer(bool upload) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/fair-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/fair-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/z-note"), "old"); put(b.filePath("Files/z-delete"), "remove");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        const QByteArray large(Replica::ChunkBytes * 5, 'L');
        put((upload ? a : b).filePath("Files/a-large"), large);
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool changed = false, prioritized = false; QList<qint64> offsets;
        std::exception_ptr callbackFailure;
        connect(&sync, &Synchronizer::progress, &sync, [&](const QString &path, qint64 offset, qint64) {
            if (!path.endsWith("a-large") || offset <= Replica::ChunkBytes) return;
            const bool smallReady = get(a.filePath("Files/z-note")) == "new" && !QFileInfo::exists(a.filePath("Files/z-delete"));
            const bool uploadReady = !upload || get(b.filePath("Files/z-upload")) == "phone edit";
            prioritized |= smallReady && uploadReady && !QFileInfo::exists((upload ? b : a).filePath("Files/a-large"));
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto message = wire.value("message").toObject();
            const bool largeBytes = message.value("action") == (upload ? "chunk" : "read")
                && message.value("entry").toObject().value("path").toString().endsWith("a-large");
            if (largeBytes) offsets.append(message.value("offset").toString().toLongLong());
            const auto response = host.handle("client", message);
            if (largeBytes && !changed) {
                changed = true;
                try {
                    put(b.filePath("Files/z-note"), "new"); CTEST_CHECK(QFile::remove(b.filePath("Files/z-delete")));
                    if (upload) put(a.filePath("Files/z-upload"), "phone edit");
                } catch (...) { callbackFailure = std::current_exception(); sync.stop(); return; }
                // A slow payload must not hold later edits until the bulk file completes.
                QTimer::singleShot(1100, &sync, [&, id, response] { sync.receive(id, {{"ok", true}, {"result", response}}); });
            } else sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_VERIFY(done.size() == 1 || bool(callbackFailure), 15000);
        if (callbackFailure) std::rethrow_exception(callbackFailure);
        CTEST_COMPARE(done.size(), 1);
        CTEST_CHECK_MESSAGE(done[0][1].toBool(), qPrintable(done[0][2].toString()));
        CTEST_CHECK_MESSAGE(prioritized, "A small edit/deletion waited behind the entire bulk payload.");
        CTEST_COMPARE(get((upload ? b : a).filePath("Files/a-large")), large);
        CTEST_COMPARE(offsets.size(), 5);
        for (int i = 0; i < offsets.size(); ++i) CTEST_COMPARE(offsets[i], qint64(i) * Replica::ChunkBytes);
    }
    // A complete-looking page must not hide a committed host entry. The local
    // receive cursor and existing files remain usable for a later honest retry.
    void omittedHostChangeFailsWithoutAdvancingAndRetries() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/omitted-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/omitted-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/existing"), "preserve");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        const auto before = client.peerState("host").value("pulled");
        put(b.filePath("Files/omitted-a"), "first"); put(b.filePath("Files/omitted-b"), "second");
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool omitted = false, sentManifest = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); const auto action = request.value("action").toString();
            auto response = host.handle("client", request);
            if (action == "manifest") sentManifest = true;
            if (!omitted && action == "changes" && response.value("entries").isArray()) {
                QJsonArray retained;
                for (const auto &value : response.value("entries").toArray()) {
                    if (value.toObject().value("path") == "files/omitted-b") omitted = true;
                    else retained.append(value);
                }
                if (omitted) response.insert("entries", retained);
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(omitted); CTEST_CHECK(!done[0][1].toBool());
        CTEST_COMPARE(done[0][2].toString(), QString("host_change_list_mismatch"));
        CTEST_CHECK(!sentManifest); CTEST_COMPARE(client.peerState("host").value("pulled"), before);
        CTEST_COMPARE(get(a.filePath("Files/existing")), QByteArray("preserve"));
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/omitted-a"))); CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/omitted-b")));
        cycle(client, host);
        CTEST_COMPARE(get(a.filePath("Files/omitted-a")), QByteArray("first"));
        CTEST_COMPARE(get(a.filePath("Files/omitted-b")), QByteArray("second"));
    }
    // Malformed completion flags or cursors are rejected before importing a
    // journal or materializing a file; the same pending changes remain retryable.
    void malformedHostChangePageFailsWithoutAdvancing(int mode) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bad-page-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bad-page-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); const auto before = client.peerState("host").value("pulled");
        put(b.filePath("Files/pending"), "pending");
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool changed = false, requestedJournal = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); const auto action = request.value("action").toString();
            auto response = host.handle("client", request);
            if (action == "journal") requestedJournal = true;
            if (!changed && action == "changes" && !response.value("entries").toArray().isEmpty()) {
                changed = true;
                if (mode == 0) response.remove("more");
                else if (mode == 1) response.insert("more", "true");
                else if (mode == 2) { response.insert("more", false); response.insert("next", before); response.insert("entries", QJsonArray{}); }
                else response.insert("more", true);
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(changed); CTEST_CHECK(!done[0][1].toBool());
        CTEST_COMPARE(done[0][2].toString(), QString("remote_container_or_manifest_changed"));
        CTEST_CHECK(!requestedJournal); CTEST_COMPARE(client.peerState("host").value("pulled"), before);
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/pending")));
        cycle(client, host); CTEST_COMPARE(get(a.filePath("Files/pending")), QByteArray("pending"));
    }
    // Reject an invalid advertised sequence before binding or moving the
    // independent client's existing files into any recovery area.
    void invalidAdvertisedHeadDoesNotAdoptTheHost(int mode) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bad-head-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bad-head-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(a.filePath("Files/local"), "keep local");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        const auto original = client.containerId();
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished); bool changed = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); auto response = host.handle("client", request);
            if (!changed && request.value("action") == "describe") {
                changed = true; auto authority = response.value("namespace").toObject();
                if (mode == 0) authority.remove("sequence");
                else if (mode == 1) authority.insert("sequence", 1);
                else if (mode == 2) authority.insert("sequence", "9007199254740992");
                else authority.insert("head", QString(64, 'a'));
                response.insert("namespace", authority);
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(changed); CTEST_CHECK(!done[0][1].toBool());
        CTEST_COMPARE(done[0][2].toString(), QString("namespace_authority_protocol_required"));
        CTEST_COMPARE(client.containerId(), original); CTEST_CHECK(client.binding().isEmpty());
        CTEST_COMPARE(get(a.filePath("Files/local")), QByteArray("keep local"));
    }
    // A host that cannot complete snapshot negotiation must be rejected before
    // adopting its identity or moving an independent container's files.
    void invalidSnapshotProtocolDoesNotAdoptTheHost(bool missingManifest) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bad-protocol-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bad-protocol-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(a.filePath("Files/local"), "keep local");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        const auto original = client.containerId();
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished); bool changed = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); auto response = host.handle("client", request);
            if (!changed && request.value("action") == "describe") {
                changed = true; response.remove(missingManifest ? "manifestVersion" : "snapshotVersion");
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(changed); CTEST_CHECK(!done[0][1].toBool());
        CTEST_COMPARE(done[0][2].toString(), QString("snapshot_protocol_required"));
        CTEST_COMPARE(client.containerId(), original); CTEST_CHECK(client.binding().isEmpty());
        CTEST_COMPARE(get(a.filePath("Files/local")), QByteArray("keep local"));
    }
    // The imported hash chain must include the exact revision the host
    // advertised, not merely another chain with the same sequence number.
    void advertisedRevisionMustMatchTheImportedJournal() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/wrong-head-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/wrong-head-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); const auto before = client.peerState("host").value("pulled");
        put(b.filePath("Files/journal-item"), "confirmed host content"); CTEST_CHECK(host.scan());
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished); bool changed = false, manifest = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); const auto action = request.value("action").toString();
            auto response = host.handle("client", request);
            if (!changed && action == "describe") {
                changed = true; auto authority = response.value("namespace").toObject();
                authority.insert("head", QString(64, 'f')); response.insert("namespace", authority);
            }
            if (action == "manifest") manifest = true;
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(changed); CTEST_CHECK(!done[0][1].toBool());
        CTEST_COMPARE(done[0][2].toString(), QString("host_advertised_revision_mismatch"));
        CTEST_CHECK(!manifest); CTEST_COMPARE(client.peerState("host").value("pulled"), before);
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/journal-item")));
        cycle(client, host); CTEST_COMPARE(get(a.filePath("Files/journal-item")), QByteArray("confirmed host content"));
    }
    // A completed list cannot stop before the head that this same host
    // advertised during the authenticated descriptor exchange.
    void hostChangesCannotPredateAdvertisedHead() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/stale-head-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/stale-head-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); const auto before = client.peerState("host").value("pulled");
        put(b.filePath("Files/newer"), "host change"); CTEST_CHECK(host.scan());
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        qint64 advertised = 0; bool changed = false, requestedJournal = false;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); const auto action = request.value("action").toString();
            auto response = host.handle("client", request);
            if (action == "describe") advertised = response.value("namespace").toObject().value("sequence").toString().toLongLong();
            if (action == "journal") requestedJournal = true;
            if (!changed && action == "changes") {
                changed = true; response.insert("entries", QJsonArray{}); response.insert("next", before);
                response.insert("through", before); response.insert("more", false);
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(changed); CTEST_CHECK(advertised > before.toString().toLongLong()); CTEST_CHECK(!done[0][1].toBool());
        CTEST_COMPARE(done[0][2].toString(), QString("remote_container_or_manifest_changed"));
        CTEST_CHECK(!requestedJournal); CTEST_COMPARE(client.peerState("host").value("pulled"), before);
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/newer")));
        cycle(client, host); CTEST_COMPARE(get(a.filePath("Files/newer")), QByteArray("host change"));
    }
    // Later host revisions must not be mistaken for omissions from an earlier
    // bounded changes page. A second cycle receives the later file.
    void hostJournalMayAdvanceAfterTheChangesBound(bool initiallyEmpty, bool metadataFirst = false) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bounded-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bounded-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        if (!initiallyEmpty) { cycle(client, host); put(b.filePath("Files/early"), "early"); }
        Synchronizer sync(&client);
        if (metadataFirst) CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool added = false, scanSucceeded = false, readyObserved = false, lateAtReady = false; int reads = 0; QString capturedThrough;
        connect(&sync, &Synchronizer::mirrorChanged, &sync, [&](const QJsonObject &binding) {
            if (binding.value("complete").toBool()) {
                readyObserved = true;
                lateAtReady = metadataFirst ? client.record("files/later").value("kind") == "file"
                                            : get(a.filePath("Files/later")) == QByteArray("later");
            }
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject();
            if (request.value("action") == "read") ++reads;
            const bool emptySnapshot = initiallyEmpty && !added && request.value("action") == "changes";
            auto response = host.handle("client", request, !emptySnapshot);
            if (!added && request.value("action") == "changes" && response.value("ok").toBool()) {
                capturedThrough = response.value("through").toString();
                added = true; put(b.filePath("Files/later"), "later"); scanSucceeded = host.scan();
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 20000);
        CTEST_CHECK(added); CTEST_CHECK(scanSucceeded);
        if (initiallyEmpty) CTEST_COMPARE(capturedThrough, QString("0"));
        else CTEST_CHECK(capturedThrough.toLongLong() > 0);
        CTEST_CHECK_MESSAGE(done[0][1].toBool(), qPrintable(done[0][2].toString()));
        // First adoption must catch up with already imported later revisions
        // before reporting that the mirror is ready.
        if (initiallyEmpty) {
            CTEST_CHECK(readyObserved); CTEST_CHECK(lateAtReady);
            if (metadataFirst) { CTEST_COMPARE(reads, 0); CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/later"))); }
            else CTEST_COMPARE(get(a.filePath("Files/later")), QByteArray("later"));
        }
        if (!metadataFirst) { cycle(client, host); CTEST_COMPARE(get(a.filePath("Files/later")), QByteArray("later")); }
        if (!initiallyEmpty) CTEST_COMPARE(get(a.filePath("Files/early")), QByteArray("early"));
    }
    // A bounded host history can require several pages. Omitting an item from
    // the later page must fail before any of that range becomes local state.
    void hostChangesAcrossPagesRemainComplete(bool omitLaterPage) {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/pages-client-XXXXXX.societycontainer")));
        QTemporaryDir b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/pages-host-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); const auto before = client.peerState("host").value("pulled");
        for (int i = 0; i < 130; ++i) put(b.filePath(QString("Files/page-%1.txt").arg(i, 3, 10, QLatin1Char('0'))), "x");
        Synchronizer sync(&client); CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished); int pages = 0; QString omittedPath;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto request = wire.value("message").toObject(); auto response = host.handle("client", request);
            if (request.value("action") == "changes") {
                ++pages; const auto original = response.value("entries").toArray();
                if (omitLaterPage && pages == 2 && !original.isEmpty()) {
                    omittedPath = original.first().toObject().value("path").toString();
                    QJsonArray retained; for (qsizetype i = 1; i < original.size(); ++i) retained.append(original[i]);
                    response.insert("entries", retained);
                }
            }
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, 60000);
        CTEST_CHECK(pages >= 2);
        if (omitLaterPage) {
            CTEST_CHECK(!omittedPath.isEmpty()); CTEST_CHECK(!done[0][1].toBool());
            CTEST_COMPARE(done[0][2].toString(), QString("host_change_list_mismatch"));
            CTEST_COMPARE(client.peerState("host").value("pulled"), before); CTEST_CHECK(client.record(omittedPath).isEmpty());
            Synchronizer retry(&client); CTEST_CHECK(retry.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
            helper_ctest::SignalRecorder retried(&retry, &Synchronizer::finished);
            connect(&retry, &Synchronizer::requestReady, &retry, [&](auto id, auto, auto wire) {
                retry.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
            });
            CTEST_CHECK(retry.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(retried.size(), 1, 60000);
            CTEST_CHECK_MESSAGE(retried[0][1].toBool(), qPrintable(retried[0][2].toString()));
            CTEST_COMPARE(client.record(omittedPath).value("version"), host.objectMetadata(omittedPath).value("version"));
        } else {
            CTEST_CHECK_MESSAGE(done[0][1].toBool(), qPrintable(done[0][2].toString()));
            CTEST_COMPARE(client.record("files/page-129.txt").value("version"), host.objectMetadata("files/page-129.txt").value("version"));
        }
    }
    void exchangesEveryManifestPageBeforeAnyFileBytes() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/metadata-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/metadata-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        for (int i = 0; i < 140; ++i) put(a.filePath("Files/local-" + QString::number(i)), "upload");
        put(b.filePath("Models/remote"), "download");
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished);
        bool manifestComplete = false, sawBytes = false; int pages = 0, announced = 0;
        bool metadataOnly = true, validRecords = true, validHashes = true, bytesAfterManifest = true, enoughAnnounced = true;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto message = wire.value("message").toObject(); const auto action = message.value("action").toString();
            if (action == "manifest") {
                ++pages; announced += message.value("entries").toArray().size();
                metadataOnly &= !message.contains("data");
                for (const auto &entry : message.value("entries").toArray()) {
                    validRecords &= Replica::validRecord(entry.toObject());
                    validHashes &= entry.toObject().value("hash").toString().size() == 64;
                }
            }
            if (action == "read" || action == "chunk") {
                bytesAfterManifest &= manifestComplete;
                enoughAnnounced &= announced >= 140; sawBytes = true;
            }
            const auto response = host.handle("client", message);
            if (action == "manifest" && response.value("complete").toBool()) manifestComplete = true;
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host"));
#ifdef Q_OS_WIN
        constexpr int manifestTimeout = 60000; // Native metadata probes on NTFS.
#else
        constexpr int manifestTimeout = 20000;
#endif
        CTEST_WAIT_COMPARE_TIMEOUT(done.size(), 1, manifestTimeout);
        CTEST_CHECK_MESSAGE(done[0][1].toBool(), qPrintable(done[0][2].toString()));
        CTEST_CHECK(metadataOnly); CTEST_CHECK(validRecords); CTEST_CHECK(validHashes);
        CTEST_CHECK_MESSAGE(bytesAfterManifest, "File bytes were sent before all outgoing identity pages were acknowledged.");
        CTEST_CHECK(enoughAnnounced); CTEST_CHECK(pages >= 2); CTEST_CHECK(sawBytes);
        CTEST_COMPARE(get(a.filePath("Models/remote")), QByteArray("download"));
        CTEST_COMPARE(get(b.filePath("Files/local-139")), QByteArray("upload"));
    }
    void rejectedManifestAcknowledgementPreventsByteTransfer() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/rejected-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/rejected-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); put(a.filePath("Files/local"), "upload"); put(b.filePath("Models/remote"), "download");
        Synchronizer sync(&client); helper_ctest::SignalRecorder done(&sync, &Synchronizer::finished); int bytes = 0;
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            const auto message = wire.value("message").toObject();
            if (message.value("action") == "read" || message.value("action") == "chunk") ++bytes;
            auto response = host.handle("client", message);
            if (message.value("action") == "manifest") response.insert("manifest", QString(64, 'f'));
            sync.receive(id, {{"ok", true}, {"result", response}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE(done.size(), 1);
        CTEST_CHECK(!done[0][1].toBool()); CTEST_COMPARE(bytes, 0);
    }
    void smallInitialFilesCompleteWithoutReplayingTheManifest() {
        const QString scope(64,'a');
        const auto base=society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
        QTemporaryDir a(base+QStringLiteral("/short-a-XXXXXX.societycontainer"));
        QTemporaryDir b(base+QStringLiteral("/short-b-XXXXXX.societycontainer"));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/one"),"1");put(b.filePath("Files/two"),"22");
        Replica client,host;
        CTEST_CHECK(client.open(a.path(),scope));CTEST_CHECK(host.open(b.path(),scope));
        Synchronizer sync(&client);
        helper_ctest::SignalRecorder done(&sync,&Synchronizer::finished);
        int reads=0, restarts=0, catchups=0;
        connect(&sync,&Synchronizer::requestReady,&sync,[&](auto id,auto,auto wire) {
            const auto message=wire.value("message").toObject();
            const auto action=message.value("action").toString();
            if(action=="changes" && reads==1)++restarts;
            if(action=="changes" && reads==2)++catchups;
            const auto response=host.handle("client",message);
            if(action=="read" && ++reads==1) {
                // Exceed the bulk refresh interval between two tiny files.
                QTimer::singleShot(1100,&sync,[&,id,response] {sync.receive(id,{{"ok",true},{"result",response}});});
            } else sync.receive(id,{{"ok",true},{"result",response}});
        });
        CTEST_CHECK(sync.start("host"));CTEST_WAIT_COMPARE_TIMEOUT(done.size(),1,20000);
        CTEST_CHECK_MESSAGE(done[0][1].toBool(),qPrintable(done[0][2].toString()));
        CTEST_COMPARE(reads,2);
        CTEST_COMPARE(restarts,0);
        CTEST_CHECK(catchups>0);
        CTEST_COMPARE(get(a.filePath("Files/one")),QByteArray("1"));
        CTEST_COMPARE(get(a.filePath("Files/two")),QByteArray("22"));
    }
    void firstJoinAdoptsOneLogicalDriveAndPreservesFormerContentsPrivately() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/mirror-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/mirror-b-XXXXXX.societycontainer"))), c((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/mirror-c-XXXXXX.societycontainer")));
        const auto old = iiSocietyContainer::SocietyDrive::create(a.path()); CTEST_CHECK(old);
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(c.path()));
        for (const auto section : iiSocietyContainer::allStoreSections()) {
            const auto name = iiSocietyContainer::storeSectionName(section);
            put(a.filePath(name + "/legacy/old"), "private old content");
            put(b.filePath(name + "/from-host/nested/item"), name.toUtf8());
        }
        Replica client, host, second;
        CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a'))); CTEST_CHECK(second.open(c.path(), QString(64, 'a')));
        cycle(client, host); cycle(second, host);
        CTEST_COMPARE(client.containerId(), host.containerId()); CTEST_COMPARE(second.containerId(), host.containerId());
        CTEST_CHECK(client.replicaId() != host.replicaId()); CTEST_CHECK(second.replicaId() != client.replicaId());
        CTEST_CHECK(!old->isValid()); CTEST_CHECK(!client.bootstrapping());
        const auto binding = Replica::binding(a.path()); CTEST_CHECK(binding.value("complete").toBool());
        CTEST_COMPARE(binding.value("container").toString(), host.containerId());
        for (const auto section : iiSocietyContainer::allStoreSections()) {
            const auto name = iiSocietyContainer::storeSectionName(section);
            for (const auto &path : {a.path(), c.path()}) {
                CTEST_COMPARE(get(QDir(path).filePath(name + "/from-host/nested/item")), name.toUtf8());
                CTEST_CHECK(!QFileInfo::exists(QDir(path).filePath(name + "/legacy")));
            }
            CTEST_CHECK(!QFileInfo::exists(b.filePath(name + "/legacy")));
            CTEST_COMPARE(get(a.filePath(binding.value("recovery").toString() + '/' + name + "/legacy/old")), QByteArray("private old content"));
        }
        const auto deviceReplica = client.replicaId(); client.close(); CTEST_CHECK(client.open(a.path(), QString(64, 'a')));
        CTEST_COMPARE(client.containerId(), host.containerId()); CTEST_COMPARE(client.replicaId(), deviceReplica);
        put(a.filePath("Files/offline/new"), "new on phone"); cycle(client, host); cycle(second, host);
        CTEST_COMPARE(get(c.filePath("Files/offline/new")), QByteArray("new on phone"));
        CTEST_CHECK(QFile::remove(c.filePath("Files/offline/new"))); cycle(second, host); cycle(client, host);
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/offline/new"))); CTEST_CHECK(!QFileInfo::exists(b.filePath("Files/offline/new")));
    }
    void interruptedInitialDownloadResumesWithoutUploadingLegacyFiles() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bootstrap-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/bootstrap-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(a.filePath("Files/old"), "preserve me"); put(b.filePath("Models/large"), QByteArray(900000, 'h'));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        {
            Synchronizer sync(&client); bool interrupted = false, noChunks = true;
            connect(&sync, &Synchronizer::progress, &sync, [&](auto, auto, auto) { interrupted = true; sync.stop(); });
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const auto &id, auto, const auto &wire) {
                const auto message = wire.value("message").toObject();
                noChunks &= message.value("action") != "chunk";
                sync.receive(id, {{"ok", true}, {"result", host.handle("client", message)}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_DEFAULT(interrupted); CTEST_CHECK(noChunks);
        }
        CTEST_CHECK(client.bootstrapping()); CTEST_COMPARE(client.containerId(), host.containerId());
        const auto recovery = client.binding().value("recovery").toString();
        client.close(); CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(client.bootstrapping());
        QList<QJsonObject> requests; cycle(client, host, &requests);
        for (const auto &r : requests) if (r.value("action") == "read") CTEST_CHECK(r.value("offset").toString().toLongLong() >= Replica::ChunkBytes);
        CTEST_COMPARE(get(a.filePath("Models/large")), QByteArray(900000, 'h'));
        CTEST_CHECK(!QFileInfo::exists(b.filePath("Files/old")));
        CTEST_COMPARE(get(a.filePath(recovery + "/Files/old")), QByteArray("preserve me"));
        CTEST_CHECK(!client.bootstrapping());
    }
    void recoveryResumesAfterIdentityCommitAndOnlySomeEntriesMoved() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/adoption-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/adoption-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(a.filePath("Files/one"), "one"); put(a.filePath("Models/two"), "two");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        client.setCancellation([&] { return !QFileInfo::exists(a.filePath("Files/one")); });
        CTEST_CHECK(!client.bindHost("host", host.replicaId(), host.containerId()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::open(a.path()));
        const auto recovery = Replica::binding(a.path()).value("recovery").toString(); CTEST_CHECK(!recovery.isEmpty());
        client.close(); client.setCancellation({}); CTEST_CHECK_MESSAGE(client.open(a.path(), QString(64, 'a')), qPrintable(client.errorString()));
        cycle(client, host); CTEST_COMPARE(client.containerId(), host.containerId());
        CTEST_COMPARE(get(a.filePath(recovery + "/Files/one")), QByteArray("one"));
        CTEST_COMPARE(get(a.filePath(recovery + "/Models/two")), QByteArray("two"));
        CTEST_COMPARE(QDir(a.filePath("Files")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size(), 0);
        const QDir clientModels(a.filePath("Models")), hostModels(b.filePath("Models"));
        const auto modelFolders = hostModels.entryList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
        CTEST_COMPARE(clientModels.entryList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name), modelFolders);
        for (const auto &folder : modelFolders) {
            CTEST_CHECK(QFileInfo(clientModels.filePath(folder)).isDir());
            CTEST_CHECK(QDir(clientModels.filePath(folder)).isEmpty());
        }
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Models/two")));
    }
    void bootstrapCatchesHostChangesBeforePublishingTheMirror() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/catchup-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/catchup-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/changing"), "before");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished); bool changed = false;
        std::exception_ptr callbackFailure;
        int publications = 0;
        bool caughtUpAtPublication = true;
        QElapsedTimer elapsed;
        qint64 editTime = -1;
        connect(&sync, &Synchronizer::mirrorChanged, &sync, [&](const QJsonObject &binding) {
            if (!binding.value("complete").toBool()) return;
            ++publications;
            caughtUpAtPublication &= changed && get(a.filePath("Files/changing")) == "after"
                && get(a.filePath("Models/late")) == "late";
        });
        connect(&sync, &Synchronizer::progress, &sync, [&](auto, auto, auto) {
            if (!changed) {
                changed = true;
                editTime = elapsed.elapsed();
                try { put(b.filePath("Files/changing"), "after"); put(b.filePath("Models/late"), "late"); }
                catch (...) { callbackFailure = std::current_exception(); sync.stop(); }
            }
        });
        connect(&sync, &Synchronizer::requestReady, &sync, [&](auto id, auto, auto wire) {
            sync.receive(id, {{"ok", true}, {"result", host.handle("client", wire.value("message").toObject())}});
        });
        elapsed.start();
        CTEST_CHECK(sync.start("host"));
        // The initial read and the subsequent two-file catch-up are separate
        // transactions. Keep the normal five-second bound for each milestone.
        CTEST_WAIT_DEFAULT(changed || !completed.isEmpty() || bool(callbackFailure));
        if (callbackFailure) std::rethrow_exception(callbackFailure);
        CTEST_CHECK(changed);
        CTEST_WAIT_DEFAULT(completed.size() == 1 || bool(callbackFailure));
        if (callbackFailure) std::rethrow_exception(callbackFailure);
        if (qEnvironmentVariableIsSet("SOCIETY_SYNC_TRACE"))
            fprintf(stderr, "bootstrap first_ms=%lld catchup_ms=%lld ready=%d\n",
                    static_cast<long long>(editTime), static_cast<long long>(elapsed.elapsed()-editTime), publications);
        CTEST_COMPARE(completed.size(), 1); CTEST_CHECK(completed[0][1].toBool());
        CTEST_COMPARE(publications, 1);
        CTEST_CHECK(caughtUpAtPublication);
        CTEST_COMPARE(get(a.filePath("Files/changing")), QByteArray("after")); CTEST_COMPARE(get(a.filePath("Models/late")), QByteArray("late"));
        CTEST_CHECK(!client.bootstrapping());
    }
    void aPrimaryClaimIsPersistentAndCannotPromoteAMirror() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/primary-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/primary-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        const QString scope(64, 'a');
        CTEST_CHECK(Replica::claimPrimaryHost(b.path(), scope, "host")); CTEST_COMPARE(Replica::primaryHost(b.path(), scope), QString("host"));
        CTEST_CHECK(!Replica::claimPrimaryHost(b.path(), scope, "intruder")); CTEST_CHECK(Replica::primaryHost(b.path(), QString(64, 'b')).isEmpty());
        Replica client, host; CTEST_CHECK(client.open(a.path(), scope)); CTEST_CHECK(host.open(b.path(), scope)); cycle(client, host);
        CTEST_CHECK(!Replica::claimPrimaryHost(a.path(), scope, "client"));
    }
    void emptyHostAndHostDriveReplacementNeverMergeIndependentContents() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/replace-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/replace-b-XXXXXX.societycontainer"))), c((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/replace-c-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(c.path()));
        put(a.filePath("Files/independent"), "legacy");
        Replica client, host, replacement; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); CTEST_COMPARE(QDir(a.filePath("Files")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size(), 0);
        put(a.filePath("Files/pending"), "offline edit for old drive"); put(c.filePath("Files/new-host"), "new drive");
        CTEST_CHECK(replacement.open(c.path(), QString(64, 'a'))); cycle(client, replacement);
        CTEST_COMPARE(client.containerId(), replacement.containerId());
        CTEST_COMPARE(get(a.filePath("Files/new-host")), QByteArray("new drive"));
        CTEST_CHECK(!QFileInfo::exists(c.filePath("Files/pending")));
        CTEST_COMPARE(get(a.filePath(client.binding().value("recovery").toString() + "/Files/pending")), QByteArray("offline edit for old drive"));
        CTEST_CHECK(!client.bindHost("different-host", host.replicaId(), host.containerId()));
        CTEST_COMPARE(client.errorString(), QString("different_primary_host"));
    }
    void smallUploadsNegotiateInlineCommitAndRetainTheLegacyFallback() {
        for(const bool capable:{false,true}) {
            QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/inline-a-XXXXXX.societycontainer"))),b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/inline-b-XXXXXX.societycontainer")));
            CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path()));CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
            Replica client,host;CTEST_CHECK(client.open(a.path(),QString(64,'a')));CTEST_CHECK(host.open(b.path(),QString(64,'a')));cycle(client,host);
            put(a.filePath("Files/small"),capable ? "first local version" : "small verified payload");
            bool editedDuringJournal=false;
            Synchronizer sync(&client);helper_ctest::SignalRecorder done(&sync,&Synchronizer::finished);int inlined=0,chunks=0;
            connect(&sync,&Synchronizer::requestReady,&sync,[&](auto id,auto,auto wire){
                const auto request=wire.value("message").toObject();
                if(request.contains("inlineData"))++inlined;if(request.value("action")=="chunk")++chunks;
                auto response=host.handle("client",request);if(!capable)response.remove("inlineBytes");
                // Even an empty, unchanged host journal must not skip a local
                // edit that arrived after the first scan of this same pass.
                if(capable && !editedDuringJournal && request.value("action")=="journal") {
                    put(a.filePath("Files/small"),"small verified payload");
                    editedDuringJournal=true;
                }
                sync.receive(id,{{"ok",true},{"result",response}});
            });
            CTEST_CHECK(sync.start("host"));CTEST_WAIT_COMPARE_TIMEOUT(done.size(),1,20000);CTEST_CHECK(done[0][1].toBool());
            CTEST_COMPARE(get(b.filePath("Files/small")),QByteArray("small verified payload"));
            CTEST_COMPARE(editedDuringJournal,capable);
            CTEST_COMPARE(inlined,capable?1:0);CTEST_COMPARE(chunks,capable?0:1);
        }
    }
    void anIdleProviderLeaseSentinelDoesNotPreventDirectoryDeletion() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/lease-delete-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/lease-delete-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/sub/item"), "original");
        Replica client, host;CTEST_CHECK(client.open(a.path(),QString(64,'a')));CTEST_CHECK(host.open(b.path(),QString(64,'a')));
        cycle(client,host);cycle(client,host);
        // FileProvider keeps this stable, empty lease inode after its work ends.
        put(b.filePath("Files/sub/.iisacc-temporary.lock"),{});
        CTEST_CHECK(QDir(a.filePath("Files/sub")).removeRecursively());cycle(client,host);cycle(client,host);
        CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/sub")));CTEST_CHECK(!QFileInfo::exists(b.filePath("Files/sub")));
    }
    void bothDirectionsDirectoriesDeletionAndIncrementalRequests() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/sync-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/sync-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/sub/client"), QByteArray(700000, 'c')); put(b.filePath("Thinking Space/host"), "host");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); cycle(client, host);
        CTEST_COMPARE(get(b.filePath("Files/sub/client")), QByteArray(700000, 'c')); CTEST_COMPARE(get(a.filePath("Thinking Space/host")), QByteArray("host"));
        QList<QJsonObject> requests; cycle(client, host, &requests);
        for (const auto &r : requests) CTEST_CHECK(r.value("action") != "read" && r.value("action") != "chunk");
        put(b.filePath("Files/sub/client"), "edited on host"); cycle(client, host); CTEST_COMPARE(get(a.filePath("Files/sub/client")), QByteArray("edited on host"));
        CTEST_CHECK(QDir(a.filePath("Files/sub")).removeRecursively()); cycle(client, host); cycle(client, host);
        CTEST_CHECK(!QFileInfo::exists(b.filePath("Files/sub"))); CTEST_CHECK(!QFileInfo::exists(a.filePath("Files/sub")));
        // A newly joined device has never created the deleted parent. Old
        // tombstones must still be acknowledged so its first cycle can finish.
        QTemporaryDir c((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/late-join-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(c.path()));
        Replica late; CTEST_CHECK(late.open(c.path(), QString(64, 'a'))); cycle(late, host);
        CTEST_CHECK(!QFileInfo::exists(c.filePath("Files/sub")));
        CTEST_COMPARE(get(c.filePath("Thinking Space/host")), QByteArray("host"));
    }
    void concurrentEditsAndDeleteAgainstEditKeepBothResults() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/conflict-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/conflict-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        put(b.filePath("Files/note"), "initial");
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host); cycle(client, host);
        put(a.filePath("Files/note"), "client edit"); put(b.filePath("Files/note"), "host edit");
        cycle(client, host); cycle(client, host); cycle(client, host);
        CTEST_COMPARE(get(a.filePath("Files/note")), get(b.filePath("Files/note")));
        // On NTFS the provider's dot-prefixed preview is visible to QDir
        // and matches the same glob. Exclude only derived preview artifacts.
        const auto conflicts = [](const QTemporaryDir &root) {
            auto names = QDir(root.filePath("Files")).entryList({"*.sync-conflict-*"}, QDir::Files | QDir::Hidden);
            names.removeIf([](const QString &name) {
                return name.startsWith('.') && (name.endsWith(".iisacc-preview")
                    || detail::transientPreviewPath(std::filesystem::path(name.toStdU16String())));
            });
            return names;
        };
        const auto copies = conflicts(a);
        CTEST_CHECK_MESSAGE(copies.size() == 1, qPrintable(copies.join(", ")));
        CTEST_CHECK(copies[0].startsWith("note.sync-conflict-"));
        CTEST_COMPARE(conflicts(b), copies);
        CTEST_COMPARE(get(b.filePath("Files/" + copies[0])), get(a.filePath("Files/" + copies[0])));
        const QSet<QByteArray> values{get(a.filePath("Files/note")), get(a.filePath("Files/" + copies[0]))};
        CTEST_COMPARE(values, (QSet<QByteArray>{"client edit", "host edit"}));
        CTEST_CHECK(QFile::remove(a.filePath("Files/note"))); put(b.filePath("Files/note"), "concurrent rescue");
        cycle(client, host); cycle(client, host);
        CTEST_COMPARE(get(a.filePath("Files/note")), QByteArray("concurrent rescue")); CTEST_COMPARE(get(b.filePath("Files/note")), QByteArray("concurrent rescue"));
    }
    void lostAcknowledgementAndRestartDoNotResendCompletedBytes() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/restart-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        put(a.filePath("Models/large.bin"), QByteArray(900000, 'm'));
        {
            Synchronizer sync(&client); bool interrupted = false;
            connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
                const auto message = wire.value("message").toObject(); const auto reply = host.handle("client", message);
                if (message.value("action") == "chunk") { interrupted = true; sync.stop(); return; }
                sync.receive(id, {{"ok", true}, {"result", reply}});
            });
            CTEST_CHECK(sync.start("host")); CTEST_WAIT_DEFAULT(interrupted);
        }
        client.close(); host.close(); CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        QList<QJsonObject> requests; cycle(client, host, &requests);
        for (const auto &r : requests) if (r.value("action") == "chunk") CTEST_CHECK(r.value("offset").toString().toLongLong() >= Replica::ChunkBytes);
        CTEST_COMPARE(get(b.filePath("Models/large.bin")), QByteArray(900000, 'm'));
    }
    void directoryAndLongFilenameConflictsPreserveData() {
        QTemporaryDir a((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/types-a-XXXXXX.societycontainer"))), b((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/types-b-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(a.path())); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(b.path()));
        const QString name(200, 'x');
        Replica client, host; CTEST_CHECK(client.open(a.path(), QString(64, 'a'))); CTEST_CHECK(host.open(b.path(), QString(64, 'a')));
        cycle(client, host);
        put(a.filePath("Files/" + name), "file variant");
        put(b.filePath("Files/" + name + "/child"), "directory child");
        cycle(client, host); cycle(client, host); cycle(client, host);
        CTEST_COMPARE(get(a.filePath("Files/" + name + "/child")), QByteArray("directory child"));
        CTEST_COMPARE(get(b.filePath("Files/" + name + "/child")), QByteArray("directory child"));
        const auto copies = QDir(a.filePath("Files")).entryList({"*.sync-conflict-*"}, QDir::Files);
        CTEST_COMPARE(copies.size(), 1); CTEST_CHECK(copies[0].toUtf8().size() <= 220);
        CTEST_COMPARE(get(a.filePath("Files/" + copies[0])), QByteArray("file variant"));
        CTEST_COMPARE(get(b.filePath("Files/" + copies[0])), QByteArray("file variant"));
    }
};
int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    if (argc == 3 && QString::fromLocal8Bit(argv[1]) == "--prepare-preview") {
        try {
            const auto path = std::filesystem::path(QString::fromLocal8Bit(argv[2]).toStdU16String());
            iiFileProvider::native::Presentation::removeCompanion(path);
            (void)iiFileProvider::native::Presentation::prepare(path); return 0;
        }
        catch (...) { return 2; }
    }
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    SyncTests tests;
    struct FlushDeferredDeletes {
        ~FlushDeferredDeletes() { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); }
    };
    runner.run("receiverExceptionsStayWithTheCurrentRequest", [&] { FlushDeferredDeletes cleanup; tests.receiverExceptionsStayWithTheCurrentRequest(); });
    runner.run("matchingAcknowledgementsRollbackTogether", [&] { FlushDeferredDeletes cleanup; tests.matchingAcknowledgementsRollbackTogether(); });
    runner.run("cancellationFromMirrorNotificationDoesNotValidateHost", [&] { FlushDeferredDeletes cleanup; tests.cancellationFromMirrorNotificationDoesNotValidateHost(); });
    runner.run("cancellationAtBootstrapCompletionDoesNotValidateHost", [&] { FlushDeferredDeletes cleanup; tests.cancellationAtBootstrapCompletionDoesNotValidateHost(); });
    runner.run("restartFromHostValidationDoesNotRequestAnOldPage", [&] { FlushDeferredDeletes cleanup; tests.restartFromHostValidationDoesNotRequestAnOldPage(); });
    runner.run("restartFromProgressDoesNotSendStaleChunks", [&] { FlushDeferredDeletes cleanup; tests.restartFromProgressDoesNotSendStaleChunks(); });
    runner.run("restartFromUploadProgressDoesNotSendStaleWork:inline", [&] { FlushDeferredDeletes cleanup; tests.restartFromUploadProgressDoesNotSendStaleWork(true); });
    runner.run("restartFromUploadProgressDoesNotSendStaleWork:chunked", [&] { FlushDeferredDeletes cleanup; tests.restartFromUploadProgressDoesNotSendStaleWork(false); });
    runner.run("accountHostReplacementPreservesOldEditsAndRejectsWrongContainer", [&] { FlushDeferredDeletes cleanup; tests.accountHostReplacementPreservesOldEditsAndRejectsWrongContainer(); });
    runner.run("accountDesktopFirstJoinMergesExistingFiles", [&] { FlushDeferredDeletes cleanup; tests.accountDesktopFirstJoinMergesExistingFiles(); });
    runner.run("accountDesktopFirstJoinResumesAfterInterruption", [&] { FlushDeferredDeletes cleanup; tests.accountDesktopFirstJoinResumesAfterInterruption(); });
    runner.run("boundedWindowHandlesReorderedReplies:serial-download", [&] { FlushDeferredDeletes cleanup; tests.boundedWindowHandlesReorderedReplies(1, false, false); });
    runner.run("boundedWindowHandlesReorderedReplies:window-download", [&] { FlushDeferredDeletes cleanup; tests.boundedWindowHandlesReorderedReplies(4, false, false); });
    runner.run("boundedWindowHandlesReorderedReplies:window-upload", [&] { FlushDeferredDeletes cleanup; tests.boundedWindowHandlesReorderedReplies(4, true, false); });
    runner.run("boundedWindowHandlesReorderedReplies:legacy-download", [&] { FlushDeferredDeletes cleanup; tests.boundedWindowHandlesReorderedReplies(4, false, true); });
    runner.run("smallChangesAndDeletionDoNotWaitForBulkTransfer:download", [&] { FlushDeferredDeletes cleanup; tests.smallChangesAndDeletionDoNotWaitForBulkTransfer(false); });
    runner.run("smallChangesAndDeletionDoNotWaitForBulkTransfer:upload", [&] { FlushDeferredDeletes cleanup; tests.smallChangesAndDeletionDoNotWaitForBulkTransfer(true); });
    runner.run("omittedHostChangeFailsWithoutAdvancingAndRetries", [&] { FlushDeferredDeletes cleanup; tests.omittedHostChangeFailsWithoutAdvancingAndRetries(); });
    runner.run("malformedHostChangePageFailsWithoutAdvancing:missing", [&] { FlushDeferredDeletes cleanup; tests.malformedHostChangePageFailsWithoutAdvancing(0); });
    runner.run("malformedHostChangePageFailsWithoutAdvancing:string", [&] { FlushDeferredDeletes cleanup; tests.malformedHostChangePageFailsWithoutAdvancing(1); });
    runner.run("malformedHostChangePageFailsWithoutAdvancing:premature", [&] { FlushDeferredDeletes cleanup; tests.malformedHostChangePageFailsWithoutAdvancing(2); });
    runner.run("malformedHostChangePageFailsWithoutAdvancing:pastEnd", [&] { FlushDeferredDeletes cleanup; tests.malformedHostChangePageFailsWithoutAdvancing(3); });
    runner.run("invalidAdvertisedHeadDoesNotAdoptTheHost:missing", [&] { FlushDeferredDeletes cleanup; tests.invalidAdvertisedHeadDoesNotAdoptTheHost(0); });
    runner.run("invalidAdvertisedHeadDoesNotAdoptTheHost:number", [&] { FlushDeferredDeletes cleanup; tests.invalidAdvertisedHeadDoesNotAdoptTheHost(1); });
    runner.run("invalidAdvertisedHeadDoesNotAdoptTheHost:overflow", [&] { FlushDeferredDeletes cleanup; tests.invalidAdvertisedHeadDoesNotAdoptTheHost(2); });
    runner.run("invalidAdvertisedHeadDoesNotAdoptTheHost:emptyHead", [&] { FlushDeferredDeletes cleanup; tests.invalidAdvertisedHeadDoesNotAdoptTheHost(3); });
    runner.run("invalidSnapshotProtocolDoesNotAdoptTheHost:manifest", [&] { FlushDeferredDeletes cleanup; tests.invalidSnapshotProtocolDoesNotAdoptTheHost(true); });
    runner.run("invalidSnapshotProtocolDoesNotAdoptTheHost:snapshot", [&] { FlushDeferredDeletes cleanup; tests.invalidSnapshotProtocolDoesNotAdoptTheHost(false); });
    runner.run("advertisedRevisionMustMatchTheImportedJournal", [&] { FlushDeferredDeletes cleanup; tests.advertisedRevisionMustMatchTheImportedJournal(); });
    runner.run("hostChangesCannotPredateAdvertisedHead", [&] { FlushDeferredDeletes cleanup; tests.hostChangesCannotPredateAdvertisedHead(); });
    runner.run("hostJournalMayAdvanceAfterTheChangesBound:nonempty", [&] { FlushDeferredDeletes cleanup; tests.hostJournalMayAdvanceAfterTheChangesBound(false); });
    runner.run("hostJournalMayAdvanceAfterTheChangesBound:empty", [&] { FlushDeferredDeletes cleanup; tests.hostJournalMayAdvanceAfterTheChangesBound(true); });
    runner.run("hostJournalMayAdvanceAfterTheChangesBound:emptyMetadata", [&] { FlushDeferredDeletes cleanup; tests.hostJournalMayAdvanceAfterTheChangesBound(true, true); });
    runner.run("hostChangesAcrossPagesRemainComplete:complete", [&] { FlushDeferredDeletes cleanup; tests.hostChangesAcrossPagesRemainComplete(false); });
    runner.run("hostChangesAcrossPagesRemainComplete:omission", [&] { FlushDeferredDeletes cleanup; tests.hostChangesAcrossPagesRemainComplete(true); });
    runner.run("exchangesEveryManifestPageBeforeAnyFileBytes", [&] { FlushDeferredDeletes cleanup; tests.exchangesEveryManifestPageBeforeAnyFileBytes(); });
    runner.run("rejectedManifestAcknowledgementPreventsByteTransfer", [&] { FlushDeferredDeletes cleanup; tests.rejectedManifestAcknowledgementPreventsByteTransfer(); });
    runner.run("smallInitialFilesCompleteWithoutReplayingTheManifest", [&] { FlushDeferredDeletes cleanup; tests.smallInitialFilesCompleteWithoutReplayingTheManifest(); });
    runner.run("firstJoinAdoptsOneLogicalDriveAndPreservesFormerContentsPrivately", [&] { FlushDeferredDeletes cleanup; tests.firstJoinAdoptsOneLogicalDriveAndPreservesFormerContentsPrivately(); });
    runner.run("interruptedInitialDownloadResumesWithoutUploadingLegacyFiles", [&] { FlushDeferredDeletes cleanup; tests.interruptedInitialDownloadResumesWithoutUploadingLegacyFiles(); });
    runner.run("recoveryResumesAfterIdentityCommitAndOnlySomeEntriesMoved", [&] { FlushDeferredDeletes cleanup; tests.recoveryResumesAfterIdentityCommitAndOnlySomeEntriesMoved(); });
    runner.run("bootstrapCatchesHostChangesBeforePublishingTheMirror", [&] { FlushDeferredDeletes cleanup; tests.bootstrapCatchesHostChangesBeforePublishingTheMirror(); });
    runner.run("aPrimaryClaimIsPersistentAndCannotPromoteAMirror", [&] { FlushDeferredDeletes cleanup; tests.aPrimaryClaimIsPersistentAndCannotPromoteAMirror(); });
    runner.run("emptyHostAndHostDriveReplacementNeverMergeIndependentContents", [&] { FlushDeferredDeletes cleanup; tests.emptyHostAndHostDriveReplacementNeverMergeIndependentContents(); });
    runner.run("smallUploadsNegotiateInlineCommitAndRetainTheLegacyFallback", [&] { FlushDeferredDeletes cleanup; tests.smallUploadsNegotiateInlineCommitAndRetainTheLegacyFallback(); });
    runner.run("anIdleProviderLeaseSentinelDoesNotPreventDirectoryDeletion", [&] { FlushDeferredDeletes cleanup; tests.anIdleProviderLeaseSentinelDoesNotPreventDirectoryDeletion(); });
    runner.run("bothDirectionsDirectoriesDeletionAndIncrementalRequests", [&] { FlushDeferredDeletes cleanup; tests.bothDirectionsDirectoriesDeletionAndIncrementalRequests(); });
    runner.run("concurrentEditsAndDeleteAgainstEditKeepBothResults", [&] { FlushDeferredDeletes cleanup; tests.concurrentEditsAndDeleteAgainstEditKeepBothResults(); });
    runner.run("lostAcknowledgementAndRestartDoNotResendCompletedBytes", [&] { FlushDeferredDeletes cleanup; tests.lostAcknowledgementAndRestartDoNotResendCompletedBytes(); });
    runner.run("directoryAndLongFilenameConflictsPreserveData", [&] { FlushDeferredDeletes cleanup; tests.directoryAndLongFilenameConflictsPreserveData(); });
    return runner.result();
}
