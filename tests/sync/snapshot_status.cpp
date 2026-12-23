#include "../TestWorkspace.h"
#include "../QtEventWait.h"
#include "iiSocietyHelper/Sync/Controller.h"
#include <SocietyDrive.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QLockFile>
#include <QTemporaryDir>
#include <QUuid>

using iiSocietyHelper::Sync::Controller;
using iiSocietyHelper::Sync::StatusCode;

namespace {
// Synthetic identities and descriptors are local to each test; they do not
// consult an account service or any real container.
QString testScope() { return QString(64, 'a'); }
QString id() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
QJsonObject envelope(const QJsonObject &message) {
    return {{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", testScope()},
            {"token", id()}, {"message", message}};
}
QJsonObject snapshot() {
    return {{"schema", 1}, {"id", id()}, {"capturedAt", "1"}, {"baseSequence", "0"}, {"baseRevision", ""}};
}
QString emptyManifestHash() {
    return QString::fromLatin1(QCryptographicHash::hash(QByteArray(), QCryptographicHash::Sha256).toHex());
}
QJsonObject manifest(const QString &container, const QJsonObject &view) {
    return envelope({{"action", "manifest"}, {"container", container}, {"manifest", emptyManifestHash()},
        {"replica", id()}, {"offset", "0"}, {"total", "0"}, {"after", "0"}, {"through", "0"},
        {"entries", QJsonArray{}}, {"snapshot", view}});
}
QJsonObject completion(const QString &container, const QJsonObject &view) {
    return envelope({{"action", "snapshot.complete"}, {"container", container},
                     {"manifest", emptyManifestHash()}, {"snapshot", view.value("id")}});
}
// Poll one accepted synthetic request on the owner thread until its explicit
// result arrives; a timeout fails the fixture rather than assuming success.
QJsonObject result(Controller &host, const QJsonObject &request) {
    QJsonObject response;
    CTEST_WAIT_DEFAULT((response = host.handle("phone", request)).contains("result"));
    return response.value("result").toObject();
}

// A separate file request may fail while the authenticated peer is uploading
// a snapshot. That error does not describe the snapshot's outcome.
void unrelatedFileFailureKeepsTheSnapshotInProgress() {
    QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                       + QStringLiteral("/snapshot-unrelated-XXXXXX.societycontainer"));
    const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
    Controller host({}); host.open(root.path(), testScope());
    CTEST_WAIT_MESSAGE_TIMEOUT(host.available(), qPrintable(QStringLiteral("host unavailable: ") + host.errorString()), 15000);
    host.setPeers({"phone"}, {});
    const auto view = snapshot(), start = manifest(drive->identifier(), view);
    CTEST_CHECK(host.handle("phone", start).value("pending").toBool());
    CTEST_CHECK(result(host, start).value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(StatusCode::InProgress));
    const auto missing = envelope({{"action", "drive.stat"}, {"container", drive->identifier()}, {"path", "files/missing"}});
    CTEST_CHECK(host.handle("phone", missing).value("pending").toBool());
    CTEST_CHECK(!result(host, missing).value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(StatusCode::InProgress));
    const auto finish = completion(drive->identifier(), view);
    CTEST_CHECK(host.handle("phone", finish).value("pending").toBool());
    CTEST_CHECK(result(host, finish).value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(StatusCode::Complete));
    host.closeAndWait();
}

// A delayed result from an older snapshot cannot finish or fail a newer one
// from the same authorized peer. The lock creates the ordering deterministically.
void olderSnapshotResultDoesNotEndTheNewerSnapshot() {
    QTemporaryDir root(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                       + QStringLiteral("/snapshot-superseded-XXXXXX.societycontainer"));
    const auto drive = iiSocietyContainer::SocietyDrive::create(root.path()); CTEST_CHECK(drive);
    Controller host({}); host.open(root.path(), testScope());
    CTEST_WAIT_MESSAGE_TIMEOUT(host.available(), qPrintable(QStringLiteral("host unavailable: ") + host.errorString()), 15000);
    host.setPeers({"phone"}, {});
    const auto first = snapshot(), firstManifest = manifest(drive->identifier(), first);
    CTEST_CHECK(host.handle("phone", firstManifest).value("pending").toBool());
    CTEST_CHECK(result(host, firstManifest).value("ok").toBool());
    QLockFile lock(root.filePath(".society-sync/operation.lock")); lock.setStaleLockTime(0);
    CTEST_WAIT_VERIFY(lock.tryLock(), 15000);
    const auto oldFinish = completion(drive->identifier(), first);
    CTEST_CHECK(host.handle("phone", oldFinish).value("pending").toBool());
    helper_ctest::processFor(50); CTEST_CHECK(host.handle("phone", oldFinish).value("pending").toBool());
    const auto second = snapshot(), secondManifest = manifest(drive->identifier(), second);
    CTEST_CHECK(host.handle("phone", secondManifest).value("pending").toBool());
    CTEST_CHECK(result(host, secondManifest).value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(StatusCode::InProgress));
    lock.unlock();
    CTEST_CHECK(!result(host, oldFinish).value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(StatusCode::InProgress));
    const auto newFinish = completion(drive->identifier(), second);
    CTEST_CHECK(host.handle("phone", newFinish).value("pending").toBool());
    CTEST_CHECK(result(host, newFinish).value("ok").toBool());
    CTEST_COMPARE(host.status().snapshot().value, int(StatusCode::Complete));
    host.closeAndWait();
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("unrelatedFileFailureKeepsTheSnapshotInProgress", [] { unrelatedFileFailureKeepsTheSnapshotInProgress(); });
    runner.run("olderSnapshotResultDoesNotEndTheNewerSnapshot", [] { olderSnapshotResultDoesNotEndTheNewerSnapshot(); });
    return runner.result();
}
