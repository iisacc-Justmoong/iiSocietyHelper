#include "../TestWorkspace.h"
#include "../../src/Sync/NativeControlPaths_p.h"
#include "../SignalRecorder.h"
#include "../QtEventWait.h"
#include <iiSocietyHelper/Sync/RemoteFiles.h>
#include <iiSocietyHelper/Sync/RemoteUpload.h>
#include <iiSocietyHelper/Sync/Synchronizer.h>
#include <SocietyDrive.h>
#include <DirectoryMetadataIndex.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUuid>
#include <filesystem>

using namespace iiSocietyHelper::Sync;
namespace {
const QString scope(64, 'a');
void put(const QString &path, const QByteArray &bytes) {
    CTEST_CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile file(path); CTEST_CHECK(file.open(QIODevice::WriteOnly)); CTEST_COMPARE(file.write(bytes), bytes.size());
}
QByteArray get(const QString &path) { QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray(); }

// Each cycle uses only the caller's in-memory authenticated transport fixture.
// No app, daemon, external account, or user-owned container is contacted.
void cycle(Replica &client, Replica &host, const QString &peer = QStringLiteral("client")) {
    Synchronizer sync(&client); helper_ctest::SignalRecorder completed(&sync, &Synchronizer::finished);
    bool scopeMatches = true;
    QObject::connect(&sync, &Synchronizer::requestReady, &sync, [&](const QString &id, const QString &, const QJsonObject &wire) {
        scopeMatches &= wire.value("scope").toString() == scope;
        sync.receive(id, {{"ok", true}, {"result", host.handle(peer, wire.value("message").toObject())}});
    });
    CTEST_CHECK(sync.start("host")); CTEST_WAIT_COMPARE_TIMEOUT(completed.size(), 1, 20000);
    CTEST_CHECK(scopeMatches); CTEST_CHECK_MESSAGE(completed[0][1].toBool(), qPrintable(completed[0][2].toString()));
}

// A metadata companion may extend an otherwise valid logical path, while an
// unrelated overlong path or a component above the native byte limit cannot.
void nativeNamesAndCompanionPathBounds() {
    const auto makeRecord = [](const QString &path) {
        QJsonObject record{{"path", path}, {"kind", "file"}, {"size", "0"},
            {"hash", QString::fromLatin1(QCryptographicHash::hash(QByteArray(), QCryptographicHash::Sha256).toHex())},
            {"clock", QJsonObject{{QUuid::createUuid().toString(QUuid::WithoutBraces), "1"}}}};
        record.insert("version", QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(record).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex()));
        return record;
    };
    CTEST_CHECK(Replica::validRecord(makeRecord("files/" + QString(255, 'n'))));
    CTEST_CHECK(!Replica::validRecord(makeRecord("files/" + QString(256, 'n'))));
    QString base = "files";
    for (int i = 0; i < 16; ++i) base += '/' + QString(200, 'd');
    base += '/' + QString(57, 'd'); base += '/' + QString(220, 'n');
    CTEST_COMPARE(base.size(), 3500);
    CTEST_CHECK(Replica::validRecord(makeRecord(base)));
    CTEST_CHECK(Replica::validRecord(makeRecord(base + ".iisacc.json")));
    CTEST_CHECK(!Replica::validRecord(makeRecord(base + 'n')));
    CTEST_CHECK(!Replica::validRecord(makeRecord(base + 'n' + ".iisacc.json")));
}

// Files-relative paths need room for their logical section prefix in the
// replica journal. No filesystem access is needed to test this boundary.
QString longestFilesRelativePath() {
    QString path;
    for (int i = 0; i < 16; ++i) {
        if (!path.isEmpty()) path += '/';
        path += QString(200, 'd');
    }
    path += '/' + QString(57, 'e') + '/' + QString(220, 'n');
    return path;
}
void uploadValidationSharesReplicaPathBound() {
    const auto accepted = longestFilesRelativePath();
    CTEST_COMPARE((QStringLiteral("files/") + accepted).size(), 3500);
    CTEST_CHECK(RemoteUpload::validRemotePath(accepted));
    CTEST_CHECK(!RemoteUpload::validRemotePath(accepted + 'n'));
}

// A rejected create must not make a new unreplicable file or directory. The
// legacy read path remains available for an existing out-of-range entry.
void legacyCreatesRejectBeyondReplicaPathBound() {
    const auto fixtureRoot = society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
    QTemporaryDir root(fixtureRoot + QStringLiteral("/long-path-host-XXXXXX.societycontainer"));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
    const auto path = longestFilesRelativePath() + 'n';
    const auto files = filesHandler(root.path());
    const auto read = files("phone", {{"op", "stat"}, {"path", path}});
    CTEST_CHECK(read.value("error").toString() != QStringLiteral("invalid_path"));
    for (const auto &operation : {QStringLiteral("write"), QStringLiteral("mkdir")}) {
        const auto result = files("phone", {{"op", operation}, {"path", path}, {"data", QStringLiteral("eA==")}});
        CTEST_CHECK(!result.value("ok").toBool());
        CTEST_COMPARE(result.value("error").toString(), QStringLiteral("invalid_path"));
    }
    const auto upload = uploadingFilesHandler(root.path(), files);
    const auto checksum = QString::fromLatin1(QCryptographicHash::hash(QByteArray("x"), QCryptographicHash::Sha256).toHex());
    const auto result = upload("phone", {{"op", "uploadBegin"}, {"path", path}, {"size", "1"}, {"sha256", checksum}});
    CTEST_CHECK(!result.value("ok").toBool());
    CTEST_COMPARE(result.value("error").toString(), QStringLiteral("invalid_path"));
    CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/" + path)));
}

// The provider accepts a 220-byte asset name and appends its own suffix. The
// original and longer document must converge with device-local ownership.
void longestManagedNamesAndCompanionsReachOtherDevices() {
    const auto fixtureRoot = society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
    QTemporaryDir hostRoot(fixtureRoot + QStringLiteral("/long-classification-host-XXXXXX.societycontainer"));
    QTemporaryDir firstRoot(fixtureRoot + QStringLiteral("/long-classification-first-XXXXXX.societycontainer"));
    QTemporaryDir secondRoot(fixtureRoot + QStringLiteral("/long-classification-second-XXXXXX.societycontainer"));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(firstRoot.path()));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(secondRoot.path()));
    const QStringList names{QString(220, 'a'), QString(73, QChar(0x4e00)) + 'z'};
    const QByteArray payload("managed long-name payload"); QList<QByteArray> documents;
    {
        iiFileProvider::DirectoryMetadataIndex owner(std::filesystem::path(hostRoot.path().toStdU16String()),
            iiFileProvider::DirectoryMetadataIndex::Access::Create);
        for (const auto &name : names) {
            CTEST_COMPARE(name.toUtf8().size(), 220);
            put(hostRoot.filePath("Files/" + name), payload);
            documents.append(QByteArray::fromStdString(owner.observeAsset(("Files/" + name).toUtf8().toStdString())));
            CTEST_CHECK(QFileInfo::exists(hostRoot.filePath("Files/" + name + ".iisacc.json")));
        }
    }
    Replica host, first, second;
    CTEST_CHECK(host.open(hostRoot.path(), scope)); CTEST_CHECK(first.open(firstRoot.path(), scope)); CTEST_CHECK(second.open(secondRoot.path(), scope));
    CTEST_CHECK_MESSAGE(host.scan(), qPrintable(host.errorString()));
    cycle(first, host, "first"); cycle(second, host, "second");
    for (const auto &root : {firstRoot.path(), secondRoot.path()}) {
        iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(root.toStdU16String()),
            iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        for (qsizetype i = 0; i < names.size(); ++i) {
            const auto address = QStringLiteral("Files/") + names[i];
            CTEST_COMPARE(get(QDir(root).filePath(address)), payload);
            CTEST_COMPARE(get(QDir(root).filePath(address + ".iisacc.json")), documents[i]);
            const auto accepted = index.read(address.toUtf8().toStdString());
            CTEST_CHECK(accepted.has_value()); CTEST_COMPARE(QByteArray::fromStdString(*accepted), documents[i]);
        }
    }
}

// Native-length names must travel both ways. Concurrent edits retain both
// byte streams without appending a conflict suffix to the full-length name.
void maximumNativeNamesSynchronizeAndPreserveConflicts() {
    const auto fixtureRoot = society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY));
    QTemporaryDir clientRoot(fixtureRoot + QStringLiteral("/long-name-client-XXXXXX.societycontainer"));
    QTemporaryDir hostRoot(fixtureRoot + QStringLiteral("/long-name-host-XXXXXX.societycontainer"));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(clientRoot.path()));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(hostRoot.path()));
    const auto name = QString(255, 'x'); put(hostRoot.filePath("Files/" + name), "initial");
    Replica client, host; CTEST_CHECK(client.open(clientRoot.path(), scope)); CTEST_CHECK(host.open(hostRoot.path(), scope));
    cycle(client, host); CTEST_COMPARE(get(clientRoot.filePath("Files/" + name)), QByteArray("initial"));
    put(clientRoot.filePath("Files/" + name), "client revision"); put(hostRoot.filePath("Files/" + name), "host revision");
    cycle(client, host); cycle(client, host); cycle(client, host);
    // Unlike Unix, a leading dot does not set Windows' Hidden attribute.
    // Keep checking every actual conflict, including unexpected extra copies.
    auto copies = QDir(clientRoot.filePath("Files")).entryList({"*.sync-conflict-*"}, QDir::Files);
    copies.removeIf([](const QString &name) {
        const std::filesystem::path file(name.toStdU16String());
        return name.startsWith('.') && (name.endsWith(".iisacc-preview") || detail::transientPreviewPath(file));
    });
    CTEST_CHECK_MESSAGE(copies.size() == 1,
        qPrintable(QString("Observed %1 conflict entries: %2").arg(copies.size()).arg(copies.join(", "))));
    CTEST_CHECK(copies[0].toUtf8().size() <= 255);
    const auto active = get(clientRoot.filePath("Files/" + name)), conflict = get(clientRoot.filePath("Files/" + copies[0]));
    CTEST_CHECK((active == "client revision" && conflict == "host revision") || (active == "host revision" && conflict == "client revision"));
    CTEST_COMPARE(get(hostRoot.filePath("Files/" + name)), active); CTEST_COMPARE(get(hostRoot.filePath("Files/" + copies[0])), conflict);
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("nativeNamesAndCompanionPathBounds", [] { nativeNamesAndCompanionPathBounds(); });
    runner.run("uploadValidationSharesReplicaPathBound", [] { uploadValidationSharesReplicaPathBound(); });
    runner.run("legacyCreatesRejectBeyondReplicaPathBound", [] { legacyCreatesRejectBeyondReplicaPathBound(); });
    runner.run("longestManagedNamesAndCompanionsReachOtherDevices", [] { longestManagedNamesAndCompanionsReachOtherDevices(); });
    runner.run("maximumNativeNamesSynchronizeAndPreserveConflicts", [] { maximumNativeNamesSynchronizeAndPreserveConflicts(); });
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return runner.result();
}
