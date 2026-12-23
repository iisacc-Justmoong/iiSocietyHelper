#include "../TestWorkspace.h"
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include <iiSocietyHelper/Sync/Synchronizer.h>
#include <SocietyDrive.h>
#include <StorageMap.h>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <cstdio>

using namespace iiSocietyHelper::Sync;
namespace {
// Fixtures only touch the private workspace supplied by resource_runner.py.
void put(const QString &path, const QByteArray &bytes) {
    CTEST_CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile file(path); CTEST_CHECK(file.open(QIODevice::WriteOnly));
    CTEST_COMPARE(file.write(bytes), bytes.size());
}
QByteArray get(const QString &path) {
    QFile file(path); CTEST_CHECK(file.open(QIODevice::ReadOnly)); return file.readAll();
}

// The synthetic transport is synchronous; the synchronizer still schedules
// its individual operations and owns all request IDs and completion signals.
void cycle(Replica &phone, Replica &host, QStringList *reads = nullptr) {
    Synchronizer sync(&phone);
    CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
    helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
    QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                     [&](const QString &id, const QString &, const QJsonObject &wire) {
        const auto message = wire.value("message").toObject();
        if (reads && message.value("action") == "read") reads->append(message.value("entry").toObject().value("path").toString());
        sync.receive(id, {{"ok", true}, {"result", host.handle("phone", message)}});
    });
    CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000);
    CTEST_CHECK_MESSAGE(finished[0][1].toBool(), qPrintable(finished[0][2].toString()));
}

// Both replicas and their files remain fixture-owned for the entire test.
struct Fixture final {
    const QString accountScope = QString(64, 'a');
    const QString objectPath = QStringLiteral("models/resident.bin");
    const QByteArray original = QByteArray(100013, 'a');
    const QByteArray successor = QByteArray(350017, 'b');
    QTemporaryDir hostRoot{society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/resident-host-XXXXXX.societycontainer")};
    QTemporaryDir phoneRoot{society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/resident-phone-XXXXXX.societycontainer")};
    Replica host, phone;
    Fixture() {
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(phoneRoot.path()));
        put(hostRoot.filePath("Models/resident.bin"), original);
        CTEST_CHECK(host.open(hostRoot.path(), accountScope));
        CTEST_CHECK(phone.open(phoneRoot.path(), accountScope));
        cycle(phone, host);
        const auto drive = iiSocietyContainer::SocietyDrive::open(phoneRoot.path()); CTEST_CHECK(drive);
        iiSocietyContainer::StorageMap map(*drive);
        const auto request = map.request({objectPath}); CTEST_CHECK(!request.isEmpty());
        cycle(phone, host);
        CTEST_COMPARE(map.requestState(request).value("state"), "ready");
        CTEST_CHECK(phone.resident(objectPath));
        CTEST_COMPARE(get(phoneRoot.filePath("Models/resident.bin")), original);
    }
};

// The metadata-only API must not discard a resident file, even if called
// directly after the new authority journal has already been accepted.
void metadataCannotEvictAnExistingResident() {
    Fixture f;
    const auto &objectPath = f.objectPath; const auto &original = f.original; const auto &successor = f.successor;
    const auto old = f.phone.record(objectPath);
    put(f.hostRoot.filePath("Models/resident.bin"), successor); CTEST_CHECK(f.host.scan());
    const auto after = f.phone.namespaceState().value("sequence").toString().toLongLong();
    const auto journal = f.host.journal(after, 0); CTEST_CHECK(journal.value("ok").toBool());
    CTEST_CHECK_MESSAGE(f.phone.acceptJournal("host", journal), qPrintable(f.phone.errorString()));
    auto incoming = f.host.objectMetadata(objectPath); incoming.remove("locations");
    CTEST_CHECK(!f.phone.acceptMetadata("host", incoming));
    CTEST_COMPARE(f.phone.errorString(), QStringLiteral("resident_payload_requires_transfer"));
    CTEST_COMPARE(f.phone.record(objectPath).value("version"), old.value("version"));
    CTEST_CHECK(f.phone.resident(objectPath));
    CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), original);
}

// An interrupted refresh leaves the last selected version usable. A later
// successful round verifies the new bytes before replacing that version.
void interruptedResidentUpdateKeepsThePreviousFile() {
    Fixture f;
    const auto &objectPath = f.objectPath; const auto &original = f.original; const auto &successor = f.successor;
    const auto old = f.phone.record(objectPath);
    put(f.hostRoot.filePath("Models/resident.bin"), successor);
    {
        Synchronizer sync(&f.phone);
        CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
        bool waitingForPayload = false; int payloadRequests = 0;
        QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                         [&](const QString &id, const QString &, const QJsonObject &wire) {
            const auto message = wire.value("message").toObject();
            if (message.value("action") == "read" && message.value("entry").toObject().value("path") == objectPath) {
                if (++payloadRequests == 2) { waitingForPayload = true; return; }
            }
            sync.receive(id, {{"ok", true}, {"result", f.host.handle("phone", message)}});
        });
        CTEST_CHECK(sync.start("host"));
        CTEST_WAIT_VERIFY(waitingForPayload || !finished.isEmpty(), 20000);
        CTEST_CHECK(waitingForPayload); CTEST_COMPARE(payloadRequests, 2); CTEST_CHECK(finished.isEmpty());
        CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), original);
        CTEST_COMPARE(f.phone.record(objectPath).value("version"), old.value("version"));
        sync.stop();
    }
    CTEST_CHECK(f.phone.resident(objectPath));
    CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), original);
    QStringList reads; cycle(f.phone, f.host, &reads);
    CTEST_CHECK(reads.contains(objectPath)); CTEST_CHECK(f.phone.resident(objectPath));
    CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), successor);
    CTEST_CHECK(f.phone.record(objectPath).value("version") != old.value("version"));
    const QDir recovery(f.phoneRoot.filePath(".society-sync/recovery")); bool previousRetained = false;
    for (const auto &name : recovery.entryList({"*.json"}, QDir::Files)) {
        const auto metadata = QJsonDocument::fromJson(get(recovery.filePath(name))).object();
        if (metadata.value("path") == "Models/resident.bin")
            previousRetained |= get(f.phoneRoot.filePath(metadata.value("backup").toString())) == original;
    }
    CTEST_CHECK(previousRetained);
    reads.clear(); cycle(f.phone, f.host, &reads); CTEST_CHECK(!reads.contains(objectPath));
}

// Malformed content is kept in private transfer state and must not replace
// the selected file; the same operation can subsequently fetch clean bytes.
void corruptResidentUpdateKeepsThePreviousFile() {
    Fixture f;
    const auto &objectPath = f.objectPath; const auto &original = f.original; const auto &successor = f.successor;
    const auto old = f.phone.record(objectPath);
    put(f.hostRoot.filePath("Models/resident.bin"), successor);
    {
        Synchronizer sync(&f.phone);
        CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
        bool corrupted = false;
        QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                         [&](const QString &id, const QString &, const QJsonObject &wire) {
            const auto message = wire.value("message").toObject();
            auto result = f.host.handle("phone", message);
            if (!corrupted && message.value("action") == "read" && result.value("ok").toBool()
                && message.value("entry").toObject().value("path") == objectPath) {
                const auto bytes = QByteArray::fromBase64(result.value("data").toString().toLatin1());
                result.insert("data", QString::fromLatin1(QByteArray(bytes.size(), '?').toBase64()));
                corrupted = true;
            }
            sync.receive(id, {{"ok", true}, {"result", result}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000);
        CTEST_CHECK(corrupted); CTEST_CHECK(!finished[0][1].toBool());
        CTEST_COMPARE(finished[0][2].toString(), QStringLiteral("incomplete_or_corrupt_transfer"));
    }
    CTEST_CHECK(f.phone.resident(objectPath));
    CTEST_COMPARE(f.phone.record(objectPath).value("version"), old.value("version"));
    CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), original);
    cycle(f.phone, f.host);
    CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), successor);
}

// A local edit made after transfer starts is a separate pending version, not
// an evictable cache. It must survive while the host version is materialized.
void concurrentEditDuringResidentUpdateIsPreserved() {
    Fixture f;
    const auto &objectPath = f.objectPath; const auto &successor = f.successor;
    const QByteArray localEdit("independent local edit during transfer");
    put(f.hostRoot.filePath("Models/resident.bin"), successor);
    Synchronizer sync(&f.phone);
    CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
    helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
    bool edited = false, editSucceeded = false;
    QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                     [&](const QString &id, const QString &, const QJsonObject &wire) {
        const auto message = wire.value("message").toObject();
        if (!edited && message.value("action") == "read" && message.value("entry").toObject().value("path") == objectPath) {
            QFile file(f.phoneRoot.filePath("Models/resident.bin"));
            editSucceeded = file.open(QIODevice::WriteOnly) && file.write(localEdit) == localEdit.size();
            file.close(); edited = true;
        }
        sync.receive(id, {{"ok", true}, {"result", f.host.handle("phone", message)}});
    });
    CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000);
    CTEST_CHECK_MESSAGE(finished[0][1].toBool(), qPrintable(finished[0][2].toString()));
    CTEST_CHECK(edited); CTEST_CHECK(editSucceeded);
    CTEST_COMPARE(get(f.phoneRoot.filePath("Models/resident.bin")), successor);
    const QDir models(f.phoneRoot.filePath("Models"));
    const auto conflicts = models.entryList({"resident.bin.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(get(models.filePath(conflicts.first())), localEdit);
    cycle(f.phone, f.host);
    CTEST_COMPARE(get(f.hostRoot.filePath("Models/" + conflicts.first())), localEdit);
}

#ifdef Q_OS_UNIX
// The real synchronizer must retry after an editor atomically replaces the
// public file between observation and protected publication. The next round
// preserves that edit as a conflict and delivers it to the same host.
void editorSaveDuringPublicationRetriesAndReachesTheHost() {
    Fixture f;
    const QByteArray localEdit("editor saved during protected publication");
    put(f.hostRoot.filePath("Models/resident.bin"), f.successor);
    const auto editorTemporary = f.phoneRoot.filePath(".society-sync/editor-payload");
    const auto destination = f.phoneRoot.filePath("Models/resident.bin");
    put(editorTemporary, localEdit);
    const QDir pending(f.phoneRoot.filePath(".society-sync/pending-publications"));
    bool attempted = false, replaced = false;
    f.phone.setCancellation([&] {
        if (!attempted && !pending.entryList({"*.json"}, QDir::Files).isEmpty()) {
            attempted = true;
            replaced = ::rename(QFile::encodeName(editorTemporary).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    });
    {
        Synchronizer sync(&f.phone);
        CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
        QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                         [&](const QString &id, const QString &, const QJsonObject &wire) {
            sync.receive(id, {{"ok", true}, {"result", f.host.handle("phone", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000);
        CTEST_CHECK(!finished[0][1].toBool());
        CTEST_COMPARE(finished[0][2].toString(), QStringLiteral("publication_target_changed"));
    }
    f.phone.setCancellation({});
    CTEST_CHECK(attempted); CTEST_CHECK(replaced);
    CTEST_COMPARE(get(destination), localEdit);
    cycle(f.phone, f.host);
    cycle(f.phone, f.host);
    CTEST_COMPARE(get(destination), f.successor);
    const QDir files(f.phoneRoot.filePath("Models"));
    const auto conflicts = files.entryList({"resident.bin.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(get(files.filePath(conflicts.first())), localEdit);
    CTEST_COMPARE(get(f.hostRoot.filePath("Models/" + conflicts.first())), localEdit);
}

// A host deletion must not silently consume an editor's later atomic save.
// The interrupted round is retried as a conflict through the normal peer path.
void editorSaveDuringHostDeletionRetriesAndReachesTheHost() {
    Fixture f;
    const QByteArray localEdit("editor saved while host deletion was applied");
    CTEST_CHECK(QFile::remove(f.hostRoot.filePath("Models/resident.bin")));
    const auto editorTemporary = f.phoneRoot.filePath(".society-sync/editor-deletion-payload");
    const auto destination = f.phoneRoot.filePath("Models/resident.bin");
    put(editorTemporary, localEdit);
    const QDir pending(f.phoneRoot.filePath(".society-sync/pending-publications"));
    bool attempted = false, replaced = false;
    f.phone.setCancellation([&] {
        if (!attempted && !pending.entryList({"*.json"}, QDir::Files).isEmpty()) {
            attempted = true;
            replaced = ::rename(QFile::encodeName(editorTemporary).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    });
    {
        Synchronizer sync(&f.phone);
        CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
        QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                         [&](const QString &id, const QString &, const QJsonObject &wire) {
            sync.receive(id, {{"ok", true}, {"result", f.host.handle("phone", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000);
        CTEST_CHECK(!finished[0][1].toBool());
        CTEST_COMPARE(finished[0][2].toString(), QStringLiteral("publication_target_changed"));
    }
    f.phone.setCancellation({});
    CTEST_CHECK(attempted); CTEST_CHECK(replaced);
    CTEST_COMPARE(get(destination), localEdit);
    cycle(f.phone, f.host); cycle(f.phone, f.host);
    CTEST_CHECK(!QFile::exists(destination));
    const QDir files(f.phoneRoot.filePath("Models"));
    const auto conflicts = files.entryList({"resident.bin.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(get(files.filePath(conflicts.first())), localEdit);
    CTEST_COMPARE(get(f.hostRoot.filePath("Models/" + conflicts.first())), localEdit);
}

// If an editor creates the name after the previous inode was claimed, the
// pending record must be recovered before the next synchronization round.
void editorCreatesFileAfterRemovalClaimAndReachesTheHost() {
    Fixture f;
    const QByteArray localEdit("editor created a file after the deletion claim");
    CTEST_CHECK(QFile::remove(f.hostRoot.filePath("Models/resident.bin")));
    const auto editorTemporary = f.phoneRoot.filePath(".society-sync/editor-after-claim");
    const auto destination = f.phoneRoot.filePath("Models/resident.bin");
    put(editorTemporary, localEdit);
    const QDir recovery(f.phoneRoot.filePath(".society-sync/recovery"));
    bool attempted = false, replaced = false;
    f.phone.setCancellation([&] {
        if (!attempted && !QFile::exists(destination) && !recovery.entryList(QDir::Files).isEmpty()) {
            attempted = true;
            replaced = ::rename(QFile::encodeName(editorTemporary).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    });
    {
        Synchronizer sync(&f.phone);
        CTEST_CHECK(sync.setContentPolicy(Synchronizer::ContentPolicy::MetadataFirst));
        helper_ctest::SignalRecorder finished(&sync, &Synchronizer::finished);
        QObject::connect(&sync, &Synchronizer::requestReady, &sync,
                         [&](const QString &id, const QString &, const QJsonObject &wire) {
            sync.receive(id, {{"ok", true}, {"result", f.host.handle("phone", wire.value("message").toObject())}});
        });
        CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(finished.size(), 1, 20000);
        CTEST_CHECK(!finished[0][1].toBool());
        CTEST_COMPARE(finished[0][2].toString(), QStringLiteral("publication_recovery_required"));
    }
    f.phone.setCancellation({});
    CTEST_CHECK(attempted); CTEST_CHECK(replaced);
    CTEST_COMPARE(get(destination), localEdit);
    cycle(f.phone, f.host); cycle(f.phone, f.host);
    CTEST_CHECK(!QFile::exists(destination));
    const QDir files(f.phoneRoot.filePath("Models"));
    const auto conflicts = files.entryList({"resident.bin.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(get(files.filePath(conflicts.first())), localEdit);
    CTEST_COMPARE(get(f.hostRoot.filePath("Models/" + conflicts.first())), localEdit);
}
#endif
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    struct FlushDeferredDeletes { ~FlushDeferredDeletes() { QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); } };
    runner.run("metadataCannotEvictAnExistingResident", [&] { FlushDeferredDeletes cleanup; metadataCannotEvictAnExistingResident(); });
    runner.run("interruptedResidentUpdateKeepsThePreviousFile", [&] { FlushDeferredDeletes cleanup; interruptedResidentUpdateKeepsThePreviousFile(); });
    runner.run("corruptResidentUpdateKeepsThePreviousFile", [&] { FlushDeferredDeletes cleanup; corruptResidentUpdateKeepsThePreviousFile(); });
    runner.run("concurrentEditDuringResidentUpdateIsPreserved", [&] { FlushDeferredDeletes cleanup; concurrentEditDuringResidentUpdateIsPreserved(); });
#ifdef Q_OS_UNIX
    runner.run("editorSaveDuringPublicationRetriesAndReachesTheHost", [&] { FlushDeferredDeletes cleanup; editorSaveDuringPublicationRetriesAndReachesTheHost(); });
    runner.run("editorSaveDuringHostDeletionRetriesAndReachesTheHost", [&] { FlushDeferredDeletes cleanup; editorSaveDuringHostDeletionRetriesAndReachesTheHost(); });
    runner.run("editorCreatesFileAfterRemovalClaimAndReachesTheHost", [&] { FlushDeferredDeletes cleanup; editorCreatesFileAfterRemovalClaimAndReachesTheHost(); });
#endif
    return runner.result();
}
