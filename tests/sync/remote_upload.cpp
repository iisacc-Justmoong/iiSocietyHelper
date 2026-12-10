#include "../TestWorkspace.h"
#include <iiSocietyHelper/Sync/RemoteFiles.h>
#include <iiSocietyHelper/Sync/RemoteUpload.h>
#include <SocietyDrive.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include "../CTestSupport.h"
#include "../QtEventWait.h"
#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

using namespace iiSocietyHelper::Sync;
class RemoteUploadTests {
    static void put(const QString &path, const QByteArray &bytes) {
        QFile file(path); CTEST_CHECK(file.open(QIODevice::WriteOnly)); CTEST_COMPARE(file.write(bytes), bytes.size());
    }
    static QByteArray get(const QString &path) {
        QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    static QString sha(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }
    static QStringList hidden(const QString &directory) {
        return QDir(directory).entryList(QStringList{".iiwebserver-upload-*"}, QDir::Files | QDir::Hidden | QDir::System);
    }
public:
    void validatesRemotePaths() {
        CTEST_CHECK(RemoteUpload::validRemotePath("photo.jpg"));
        CTEST_CHECK(RemoteUpload::validRemotePath("Folder/Sub/photo.jpg"));
        for (const auto &path : {QString(), QString("/abs"), QString("../x"), QString("a/./b"), QString("a//b"), QString("a\\b"),
                                 QString("c:x"), QString(".iiwebserver-upload-1"), QString(".society-sync/x"), QString(300, 'n')})
            CTEST_CHECK_MESSAGE(!RemoteUpload::validRemotePath(path), qPrintable(path));
    }
    void clientUploadsAcrossChunksAndPublishesAtomically() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        QDir(root.filePath("Files")).mkpath("Inbox");
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        QTemporaryDir local; QByteArray bytes;
        for (int index = 0; bytes.size() < 600 * 1024; ++index) bytes += QByteArray::number(index) + ':';
        put(local.filePath("source.bin"), bytes);
        QStringList operations;
        RemoteUpload *uploadPointer = nullptr;
        RemoteUpload upload([&](const QString &peer, const QJsonObject &payload) {
            const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            operations << payload.value("op").toString();
            CTEST_COMPARE(peer, QString("host"));
            QTimer::singleShot(0, [&, id, payload] { uploadPointer->receive(id, handler("phone", payload), "tls"); });
            return id;
        });
        uploadPointer = &upload;
        QString finished, failed;
        QObject::connect(&upload, &RemoteUpload::uploadFinished, [&](const QString &, const QString &path) { finished = path; });
        QObject::connect(&upload, &RemoteUpload::uploadFailed, [&](const QString &message) { failed = message; });
        CTEST_CHECK(!upload.upload("host", "relative.bin", "Inbox/a.bin"));
        CTEST_CHECK(!upload.upload("host", local.filePath("source.bin"), "../a.bin"));
        CTEST_CHECK(upload.upload("host", local.filePath("source.bin"), "Inbox/a.bin"));
        CTEST_CHECK(!upload.upload("host", local.filePath("source.bin"), "Inbox/b.bin"));
        CTEST_WAIT_MESSAGE_DEFAULT(!finished.isEmpty() || !failed.isEmpty(), "upload did not finish");
        CTEST_COMPARE(failed, QString());
        CTEST_COMPARE(finished, QString("Inbox/a.bin"));
        CTEST_COMPARE(get(root.filePath("Files/Inbox/a.bin")), bytes);
        CTEST_COMPARE(operations.count("uploadChunk"), 3);
        CTEST_COMPARE(operations.last(), QString("uploadCommit"));
        CTEST_CHECK(hidden(root.filePath("Files/Inbox")).isEmpty());
        CTEST_COMPARE(upload.sent(), qint64(bytes.size()));
        CTEST_CHECK(!upload.busy());
        // An existing name is never replaced.
        CTEST_CHECK(upload.upload("host", local.filePath("source.bin"), "Inbox/a.bin"));
        failed.clear();
        CTEST_WAIT_MESSAGE_DEFAULT(!failed.isEmpty(), "existing name was not rejected");
        CTEST_COMPARE(get(root.filePath("Files/Inbox/a.bin")), bytes);
        // Folder listing through the wrapped Files handler still works.
        const auto listed = handler("phone", QJsonObject{{"op", "list"}, {"path", "Inbox"}});
        CTEST_CHECK(listed.value("ok").toBool());
    }
    void hostRejectsUnsafeRequests() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-guard-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        const auto begin = [&](const QString &peer, const QString &path, const QByteArray &bytes) {
            return handler(peer, QJsonObject{{"op", "uploadBegin"}, {"path", path}, {"size", QString::number(bytes.size())}, {"sha256", sha(bytes)}});
        };
        CTEST_COMPARE(begin("phone", "../escape", "x").value("error").toString(), QString("invalid_path"));
        CTEST_COMPARE(begin("phone", "Missing/x", "x").value("error").toString(), QString("not_directory"));
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadBegin"}, {"path", "big"}, {"size", QString::number(RemoteUpload::MaximumBytes + 1)},
            {"sha256", sha("x")}}).value("error").toString(), QString("invalid_size"));
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadBegin"}, {"path", "x"}, {"size", "1"}, {"sha256", "XYZ"}}).value("error").toString(),
                      QString("invalid_checksum"));
#ifdef Q_OS_UNIX
        QTemporaryDir outside;
        CTEST_COMPARE(::symlink(outside.path().toUtf8().constData(), root.filePath("Files/link").toUtf8().constData()), 0);
        CTEST_COMPARE(begin("phone", "link/x", "x").value("error").toString(), QString("not_directory"));
        CTEST_CHECK(QDir(outside.path()).isEmpty());
        // Sessions belong to the peer, require ordered offsets and verify content.
        const auto started = begin("phone", "x.bin", "hello");
        CTEST_CHECK(started.value("ok").toBool());
        const auto id = started.value("upload").toString();
        CTEST_COMPARE(hidden(root.filePath("Files")).size(), 1);
        CTEST_COMPARE(handler("tablet", QJsonObject{{"op", "uploadAbort"}, {"upload", id}}).value("error").toString(), QString("upload_not_found"));
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadChunk"}, {"upload", id}, {"offset", "1"}, {"data", QString::fromLatin1(QByteArray("hello").toBase64())}})
                          .value("error").toString(), QString("invalid_offset"));
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadCommit"}, {"upload", id}}).value("error").toString(), QString("upload_incomplete"));
        CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadChunk"}, {"upload", id}, {"offset", "0"}, {"data", QString::fromLatin1(QByteArray("HELLO").toBase64())}})
                        .value("ok").toBool());
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadCommit"}, {"upload", id}}).value("error").toString(), QString("checksum_mismatch"));
        CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/x.bin")));
        CTEST_CHECK(hidden(root.filePath("Files")).isEmpty());
        // Oversized chunks and concurrent session limits.
        const auto second = begin("phone", "y.bin", "hi").value("upload").toString();
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadChunk"}, {"upload", second}, {"offset", "0"}, {"data", QString::fromLatin1(QByteArray("too long").toBase64())}})
                          .value("error").toString(), QString("invalid_data"));
        QStringList sessions;
        for (int index = 0; index < 4; ++index) sessions << begin("phone", QString("s%1").arg(index), "z").value("upload").toString();
        CTEST_COMPARE(begin("phone", "s4", "z").value("error").toString(), QString("busy"));
        for (const auto &session : sessions) CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadAbort"}, {"upload", session}}).value("ok").toBool());
        CTEST_CHECK(hidden(root.filePath("Files")).isEmpty());
        // Empty files commit without chunks; existing names are refused at begin.
        const auto empty = begin("phone", "empty.txt", {}).value("upload").toString();
        CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadCommit"}, {"upload", empty}}).value("ok").toBool());
        CTEST_CHECK(QFileInfo(root.filePath("Files/empty.txt")).isFile());
        CTEST_COMPARE(begin("phone", "empty.txt", {}).value("error").toString(), QString("exists"));
#else
        CTEST_COMPARE(begin("phone", "x.bin", "x").value("error").toString(), QString("upload_unsupported_platform"));
#endif
    }
};
int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    RemoteUploadTests tests;
    runner.run("validatesRemotePaths", [&] { tests.validatesRemotePaths(); });
    runner.run("clientUploadsAcrossChunksAndPublishesAtomically", [&] { tests.clientUploadsAcrossChunksAndPublishesAtomically(); });
    runner.run("hostRejectsUnsafeRequests", [&] { tests.hostRejectsUnsafeRequests(); });
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return runner.result();
}
