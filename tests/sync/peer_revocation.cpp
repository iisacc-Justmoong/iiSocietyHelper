#include "../TestWorkspace.h"
#include "../QtEventWait.h"
#include "iiSocietyHelper/Sync/Controller.h"
#include <SocietyDrive.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QLockFile>
#include <QTemporaryDir>
#include <QUuid>

using iiSocietyHelper::Sync::Controller;

// The lock delays each synthetic request before any file is published. A
// revoked peer must not retain that pending authority across reconnection;
// an unrelated peer and already committed request tokens remain usable.
static void revokedPendingRequestDoesNotSurviveReconnection() {
    QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                       + QStringLiteral("/peer-revocation-XXXXXX.societycontainer"));
    const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
    const QString scope(64, 'a');
    Controller host({}); host.openHostAccess(root.path(), scope); CTEST_WAIT_DEFAULT(host.available());
    host.setPeers({"phone", "tablet"}, {});
    QLockFile lock(root.filePath(".society-sync/operation.lock")); lock.setStaleLockTime(0);
    CTEST_CHECK(lock.tryLock(3000));
    const auto write = [&](const QString &path, const QByteArray &bytes) {
        return QJsonObject{{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", scope},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"message", QJsonObject{{"action", "drive.write"}, {"container", drive->identifier()},
                                    {"path", path}, {"data", QString::fromLatin1(bytes.toBase64())}}}};
    };
    const auto revoked = write("files/cancelled.txt", "revoked");
    const auto retained = write("files/retained.txt", "retained");
    CTEST_CHECK(host.handle("phone", revoked).value("pending").toBool());
    CTEST_CHECK(host.handle("tablet", retained).value("pending").toBool());
    helper_ctest::processFor(50);
    CTEST_CHECK(host.handle("phone", revoked).value("pending").toBool());
    CTEST_CHECK(host.handle("tablet", retained).value("pending").toBool());
    host.setPeers({"tablet"}, {});
    CTEST_COMPARE(host.handle("phone", revoked).value("error").toString(), QStringLiteral("sync_peer_not_authorized"));
    host.setPeers({"phone", "tablet"}, {});
    lock.unlock();
    QJsonObject rejected, allowed;
    CTEST_WAIT_DEFAULT((rejected = host.handle("phone", revoked)).contains("result"));
    CTEST_WAIT_DEFAULT((allowed = host.handle("tablet", retained)).contains("result"));
    CTEST_CHECK(!rejected.value("result").toObject().value("ok").toBool());
    CTEST_COMPARE(rejected.value("result").toObject().value("error").toString(), QStringLiteral("sync_peer_not_authorized"));
    CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/cancelled.txt")));
    CTEST_CHECK(allowed.value("result").toObject().value("ok").toBool());
    QFile retainedFile(root.filePath("Files/retained.txt")); CTEST_CHECK(retainedFile.open(QIODevice::ReadOnly));
    CTEST_COMPARE(retainedFile.readAll(), QByteArray("retained")); retainedFile.close();

    // A newly authenticated request is permitted. A completed token remains
    // idempotent across a later disconnect rather than being executed twice.
    const auto fresh = write("files/cancelled.txt", "allowed");
    CTEST_CHECK(host.handle("phone", fresh).value("pending").toBool());
    QJsonObject completed; CTEST_WAIT_DEFAULT((completed = host.handle("phone", fresh)).contains("result"));
    CTEST_CHECK(completed.value("result").toObject().value("ok").toBool());
    host.setPeers({"tablet"}, {}); host.setPeers({"phone", "tablet"}, {});
    CTEST_COMPARE(host.handle("phone", fresh), completed);
    QFile freshFile(root.filePath("Files/cancelled.txt")); CTEST_CHECK(freshFile.open(QIODevice::ReadOnly));
    CTEST_COMPARE(freshFile.readAll(), QByteArray("allowed"));
    host.closeAndWait();
}

// A late completion from the old authorization must not end the new peer's
// in-progress snapshot. Both snapshots and writes use isolated test storage.
static void revokedRequestCannotFinishTheReconnectedPeersSnapshot() {
    QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                       + QStringLiteral("/peer-snapshot-XXXXXX.societycontainer"));
    const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
    const QString scope(64, 'a');
    Controller host({}); host.open(root.path(), scope); CTEST_WAIT_DEFAULT(host.available());
    host.setPeers({"phone"}, {});
    QLockFile lock(root.filePath(".society-sync/operation.lock")); lock.setStaleLockTime(0);
    CTEST_CHECK(lock.tryLock(3000));
    const auto envelope = [&](const QJsonObject &message) {
        return QJsonObject{{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", scope},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"message", message}};
    };
    const auto oldRequest = envelope({{"action", "drive.write"}, {"container", drive->identifier()},
                                      {"path", "files/old.txt"}, {"data", "eA=="}});
    CTEST_CHECK(host.handle("phone", oldRequest).value("pending").toBool());
    helper_ctest::processFor(50);
    CTEST_CHECK(host.handle("phone", oldRequest).value("pending").toBool());
    host.setPeers({}, {}); host.setPeers({"phone"}, {});
    const auto snapshotId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QJsonObject snapshot{{"schema", 1}, {"id", snapshotId}, {"capturedAt", "1"},
                               {"baseSequence", "0"}, {"baseRevision", ""}};
    const auto hash = QString::fromLatin1(QCryptographicHash::hash(QByteArray(), QCryptographicHash::Sha256).toHex());
    const auto manifest = envelope({{"action", "manifest"}, {"container", drive->identifier()}, {"manifest", hash},
        {"replica", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"offset", "0"}, {"total", "0"},
        {"after", "0"}, {"through", "0"}, {"entries", QJsonArray{}}, {"snapshot", snapshot}});
    CTEST_CHECK(host.handle("phone", manifest).value("pending").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(iiSocietyHelper::Sync::StatusCode::InProgress));
    lock.unlock();
    QJsonObject rejected, accepted;
    CTEST_WAIT_DEFAULT((rejected = host.handle("phone", oldRequest)).contains("result"));
    CTEST_WAIT_DEFAULT((accepted = host.handle("phone", manifest)).contains("result"));
    CTEST_CHECK_MESSAGE(!rejected.value("result").toObject().value("ok").toBool(),
        "A queued write started after its peer was revoked while the operation lock was held.");
    CTEST_COMPARE(rejected.value("result").toObject().value("error").toString(), QStringLiteral("sync_peer_not_authorized"));
    CTEST_CHECK(accepted.value("result").toObject().value("ok").toBool());
    CTEST_CHECK(accepted.value("result").toObject().value("complete").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(iiSocietyHelper::Sync::StatusCode::InProgress));
    CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/old.txt")));
    const auto complete = envelope({{"action", "snapshot.complete"}, {"container", drive->identifier()},
                                    {"manifest", hash}, {"snapshot", snapshotId}});
    CTEST_CHECK(host.handle("phone", complete).value("pending").toBool());
    QJsonObject finished; CTEST_WAIT_DEFAULT((finished = host.handle("phone", complete)).contains("result"));
    CTEST_CHECK(finished.value("result").toObject().value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(iiSocietyHelper::Sync::StatusCode::Complete));
    host.closeAndWait();
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("revokedPendingRequestDoesNotSurviveReconnection", [] { revokedPendingRequestDoesNotSurviveReconnection(); });
    runner.run("revokedRequestCannotFinishTheReconnectedPeersSnapshot", [] { revokedRequestCannotFinishTheReconnectedPeersSnapshot(); });
    return runner.result();
}
