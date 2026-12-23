#include "../TestWorkspace.h"
#include <iiSocietyHelper/Sync/RemoteFiles.h>
#include <iiSocietyHelper/Sync/RemoteUpload.h>
#include <SocietyDrive.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include "../CTestSupport.h"
#include "../QtEventWait.h"
#ifdef Q_OS_WIN
#include "TestLink.h"
#endif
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
    // Client and host upload paths share the scanner's case-insensitive
    // internal-name boundary, independently of the underlying filesystem.
    void rejectsControlNamesRegardlessOfCase() {
        for (const auto &path : QStringList{".SoCiEtY-sync/item", "folder/.IIWEBSERVER-upload-test",
                                            "folder/.IiSaCc-TeMpOrArY.LoCk", "folder/.IIFILE-STAGE-test",
                                            "folder/.IISACC-FILE-PROVIDER/catalog.sqlite", "folder/item.IISACC-LOCK"})
            CTEST_CHECK_MESSAGE(!RemoteUpload::validRemotePath(path), qPrintable(path));
        CTEST_CHECK(RemoteUpload::validRemotePath("folder/.ordinary-hidden.txt"));
    }
    // A page made only of private names must still advance the backend cursor
    // so later public entries remain reachable on both platform backends.
    void filesHandlerFiltersControlNamesWithoutLosingPagination() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                            + QStringLiteral("/files-control-boundary-XXXXXX.societycontainer")));
        CTEST_CHECK(root.isValid()); CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        for (int i = 0; i < 258; ++i)
            put(root.filePath("Files/.SoCiEtY-private-" + QString::number(i)), "internal");
        put(root.filePath("Files/public.txt"), "public");
        put(root.filePath("Files/.ordinary-hidden.txt"), "ordinary");
        const auto handler = filesHandler(root.path());
        QString cursor; QSet<QString> names; int pages = 0;
        do {
            QJsonObject request{{"op", "list"}, {"path", ""}};
            if (!cursor.isEmpty()) request.insert("cursor", cursor);
            const auto result = handler("peer", request);
            CTEST_CHECK_MESSAGE(result.value("ok").toBool(), qPrintable(result.value("error").toString()));
            CTEST_CHECK(result.value("entries").isArray());
            for (const auto &item : result.value("entries").toArray()) {
                const auto name = item.toObject().value("name").toString();
                CTEST_CHECK(!name.startsWith(".society-", Qt::CaseInsensitive));
                names.insert(name);
            }
            const auto next = result.value("nextCursor").toString();
            CTEST_CHECK(next.isEmpty() || next != cursor); cursor = next;
            CTEST_CHECK(++pages <= 4);
        } while (!cursor.isEmpty());
        CTEST_CHECK(names.contains("public.txt")); CTEST_CHECK(names.contains(".ordinary-hidden.txt"));
        CTEST_CHECK(!handler("peer", {{"op", "stat"}, {"path", ".SoCiEtY-private-1"}}).value("ok").toBool());
        CTEST_COMPARE(get(root.filePath("Files/.SoCiEtY-private-1")), QByteArray("internal"));
    }
    void clientUploadsAcrossChunksAndPublishesAtomically() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        QDir(root.filePath("Files")).mkpath("Inbox");
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        QTemporaryDir local(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-source-XXXXXX"));
        CTEST_CHECK(local.isValid());
        QByteArray bytes;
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
        QTemporaryDir outside((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-outside-XXXXXX")));
        CTEST_CHECK(outside.isValid());
        CTEST_COMPARE(::symlink(outside.path().toUtf8().constData(), root.filePath("Files/link").toUtf8().constData()), 0);
        CTEST_COMPARE(begin("phone", "link/x", "x").value("error").toString(), QString("not_directory"));
        CTEST_CHECK(QDir(outside.path()).isEmpty());
#endif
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
        // Another local writer can claim the name after begin. Publication
        // must not replace that file and must discard the private upload.
        const auto race = begin("phone", "race.txt", "new").value("upload").toString();
        CTEST_CHECK(!race.isEmpty());
        CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadChunk"}, {"upload", race}, {"offset", "0"},
            {"data", QString::fromLatin1(QByteArray("new").toBase64())}}).value("ok").toBool());
        put(root.filePath("Files/race.txt"), "existing");
        CTEST_COMPARE(handler("phone", QJsonObject{{"op", "uploadCommit"}, {"upload", race}}).value("error").toString(), QString("exists"));
        CTEST_COMPARE(get(root.filePath("Files/race.txt")), QByteArray("existing"));
        CTEST_CHECK(hidden(root.filePath("Files")).isEmpty());
    }
    void clientAbortsHostSessionAfterARejectedChunk() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-reject-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        QTemporaryDir local(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-source-XXXXXX"));
        CTEST_CHECK(local.isValid());
        put(local.filePath("source.bin"), "data");
        QStringList operations; bool failed = false;
        RemoteUpload *receiver = nullptr;
        RemoteUpload upload([&](const QString &, const QJsonObject &payload) {
            const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            const auto op = payload.value("op").toString(); operations.append(op);
            QTimer::singleShot(0, [&, id, payload, op] {
                const auto result = op == "uploadChunk" ? QJsonObject{{"ok", false}, {"error", "invalid_offset"}}
                                                        : handler("phone", payload);
                receiver->receive(id, result, "tls");
            });
            return id;
        });
        receiver = &upload;
        QObject::connect(&upload, &RemoteUpload::uploadFailed, [&] { failed = true; });
        CTEST_CHECK(upload.upload("host", local.filePath("source.bin"), "file.bin"));
        CTEST_WAIT_MESSAGE_DEFAULT(failed && operations.contains("uploadAbort"), "the rejected upload was not aborted");
        CTEST_WAIT_MESSAGE_DEFAULT(hidden(root.filePath("Files")).isEmpty(), "the host retained the temporary file");
        CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/file.bin")));
    }
    // Publishing the bytes and registering their metadata are separate effects.
    // A failed registration must not make the sender believe no file arrived.
    void clientReportsPublishedFileWhenHostIndexingFails() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-index-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        QTemporaryDir local(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-source-XXXXXX"));
        CTEST_CHECK(local.isValid());
        put(local.filePath("source.bin"), "received bytes");
        // An unowned metadata document is a genuine registration conflict. It
        // and the received bytes must both remain untouched for reconciliation.
        put(root.filePath("Files/file.bin.iisacc.json"), "unowned metadata");
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        RemoteUpload *receiver = nullptr;
        QJsonObject commit; bool abortCompleted = false;
        RemoteUpload upload([&](const QString &, const QJsonObject &payload) {
            const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            QTimer::singleShot(0, [&, id, payload] {
                const auto result = handler("phone", payload);
                if (payload.value("op") == "uploadCommit") commit = result;
                receiver->receive(id, result, "tls");
                if (payload.value("op") == "uploadAbort") abortCompleted = true;
            });
            return id;
        });
        receiver = &upload;
        QString failed; bool finished = false;
        QObject::connect(&upload, &RemoteUpload::uploadFailed, [&](const QString &message) { failed = message; });
        QObject::connect(&upload, &RemoteUpload::uploadFinished, [&] { finished = true; });
        CTEST_CHECK(upload.upload("host", local.filePath("source.bin"), "file.bin"));
        CTEST_WAIT_MESSAGE_DEFAULT(!failed.isEmpty() || finished, "the upload did not report its result");
        CTEST_CHECK(!finished);
        CTEST_CHECK(!commit.value("ok").toBool());
        CTEST_COMPARE(commit.value("error").toString(), QString("received_but_index_failed"));
        CTEST_COMPARE(commit.value("path").toString(), QString("file.bin"));
        CTEST_COMPARE(failed, QString("The device received the file but could not register it. Check the destination before retrying."));
        CTEST_COMPARE(get(root.filePath("Files/file.bin")), QByteArray("received bytes"));
        CTEST_COMPARE(get(root.filePath("Files/file.bin.iisacc.json")), QByteArray("unowned metadata"));
        CTEST_CHECK(hidden(root.filePath("Files")).isEmpty());
        CTEST_WAIT_MESSAGE_DEFAULT(abortCompleted, "the final cleanup request was not delivered");
    }
    // A direct small write uses the same post-publication receipt as a chunked
    // upload. Both the received bytes and unowned metadata remain available
    // for explicit reconciliation, while a failed create remains distinct.
    void directWriteReportsPublishedFileWhenHostIndexingFails() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/write-index-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        CTEST_CHECK(QDir(root.filePath("Files")).mkdir("Inbox"));
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        const auto write = [&](const QString &path, const QByteArray &bytes) {
            return handler("phone", QJsonObject{{"op", "write"}, {"path", path}, {"data", QString::fromLatin1(bytes.toBase64())}});
        };
        const auto accepted = write("Inbox/existing.bin", "existing bytes");
        CTEST_CHECK(accepted.value("ok").toBool());
        const auto empty = write("Inbox/empty.bin", QByteArray());
        CTEST_CHECK(empty.value("ok").toBool());
        const QFileInfo emptyFile(root.filePath("Files/Inbox/empty.bin"));
        CTEST_CHECK(emptyFile.isFile());
        CTEST_COMPARE(emptyFile.size(), qint64(0));
        CTEST_CHECK(hidden(root.filePath("Files/Inbox")).isEmpty());
        const auto rejected = write("Inbox/existing.bin", "replacement bytes");
        CTEST_CHECK(!rejected.value("ok").toBool());
        CTEST_CHECK(rejected.value("error").toString() != "received_but_index_failed");
        CTEST_COMPARE(get(root.filePath("Files/Inbox/existing.bin")), QByteArray("existing bytes"));

        put(root.filePath("Files/Inbox/file.bin.iisacc.json"), "unowned metadata");
        const auto result = write("Inbox/file.bin", "received bytes");
        CTEST_CHECK(!result.value("ok").toBool());
        CTEST_COMPARE(result.value("error").toString(), QString("received_but_index_failed"));
        CTEST_COMPARE(result.value("path").toString(), QString("Inbox/file.bin"));
        CTEST_COMPARE(get(root.filePath("Files/Inbox/file.bin")), QByteArray("received bytes"));
        CTEST_COMPARE(get(root.filePath("Files/Inbox/file.bin.iisacc.json")), QByteArray("unowned metadata"));
        CTEST_CHECK(hidden(root.filePath("Files/Inbox")).isEmpty());
    }
    // This deliberately exercises the real 120-second production deadline.
    // A second session is refreshed while the first remains abandoned; no
    // request is sent while the first expires and releases its native handles.
    void abandonedSessionExpiresWithoutAnotherRequest() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-expiry-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        CTEST_CHECK(QDir(root.filePath("Files")).mkdir("Inbox"));
        CTEST_CHECK(QDir(root.filePath("Files")).mkdir("Active"));
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        const auto begin = [&](const QString &path) {
            return handler("phone", QJsonObject{{"op", "uploadBegin"}, {"path", path},
                {"size", "1"}, {"sha256", sha("x")}}).value("upload").toString();
        };
        const auto abandoned = begin("Inbox/abandoned.bin");
        const auto active = begin("Active/active.bin");
        CTEST_CHECK(!abandoned.isEmpty());
        CTEST_CHECK(!active.isEmpty());
        const auto firstFiles = hidden(root.filePath("Files/Inbox"));
        const auto secondFiles = hidden(root.filePath("Files/Active"));
        CTEST_COMPARE(firstFiles.size(), 1);
        CTEST_COMPARE(secondFiles.size(), 1);
        const auto first = root.filePath("Files/Inbox/" + firstFiles.first());
        const auto second = root.filePath("Files/Active/" + secondFiles.first());
#ifdef Q_OS_WIN
        CTEST_CHECK(!QDir().rename(root.filePath("Files/Inbox"), root.filePath("Files/moved")));
#endif
        helper_ctest::processFor(10000);
        CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadChunk"}, {"upload", active},
            {"offset", "0"}, {"data", QString::fromLatin1(QByteArray("x").toBase64())}}).value("ok").toBool());
        QElapsedTimer wait; wait.start();
        while (QFileInfo::exists(first) && wait.elapsed() < 125000) helper_ctest::processFor(250);
        CTEST_CHECK_MESSAGE(!QFileInfo::exists(first), "the abandoned temporary file did not expire without a request");
        CTEST_CHECK(QFileInfo::exists(second));
        CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/Inbox/abandoned.bin")));
#ifdef Q_OS_WIN
        CTEST_CHECK(QDir().rename(root.filePath("Files/Inbox"), root.filePath("Files/moved")));
#endif
        CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadAbort"}, {"upload", active}}).value("ok").toBool());
        CTEST_CHECK(hidden(root.filePath("Files/Active")).isEmpty());
    }
#ifdef Q_OS_WIN
    // An open upload retains its parent until abort, regardless of whether
    // this Windows account can create a symbolic link for the separate test.
    void windowsUploadPinsParentUntilAbort() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-win-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        CTEST_CHECK(QDir(root.filePath("Files")).mkdir("Inbox"));
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        const auto upload = handler("phone", QJsonObject{{"op", "uploadBegin"}, {"path", "Inbox/x"},
            {"size", "1"}, {"sha256", sha("x")}}).value("upload").toString();
        CTEST_CHECK(!upload.isEmpty());
        CTEST_CHECK(!QDir().rename(root.filePath("Files/Inbox"), root.filePath("Files/moved")));
        CTEST_CHECK(handler("phone", QJsonObject{{"op", "uploadAbort"}, {"upload", upload}}).value("ok").toBool());
        CTEST_CHECK(hidden(root.filePath("Files/Inbox")).isEmpty());
        CTEST_CHECK(QDir().rename(root.filePath("Files/Inbox"), root.filePath("Files/moved")));
        CTEST_CHECK(!QFileInfo::exists(root.filePath("Files/moved/x")));
    }

    // A real reparse point needs Windows Developer Mode or symlink privilege;
    // only this case is skipped if that operating-system capability is absent.
    void windowsUploadRejectsReparsePoints() {
        QTemporaryDir root((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-win-link-XXXXXX.societycontainer")));
        CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(root.path()));
        QTemporaryDir outside((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/upload-win-outside-XXXXXX")));
        CTEST_CHECK(outside.isValid());
        const auto link = root.filePath("Files/link");
        if (!nativeTestLink(outside.path(), link)) helper_ctest::skip("Windows symlink privilege or Developer Mode is unavailable");
        const auto handler = uploadingFilesHandler(root.path(), filesHandler(root.path()));
        const auto response = handler("phone", QJsonObject{{"op", "uploadBegin"}, {"path", "link/x"},
            {"size", "1"}, {"sha256", sha("x")}});
        CTEST_COMPARE(response.value("error").toString(), QString("not_directory"));
        const auto direct = handler("phone", QJsonObject{{"op", "write"}, {"path", "link/x"},
            {"data", QString::fromLatin1(QByteArray("x").toBase64())}});
        CTEST_CHECK(!direct.value("ok").toBool());
        CTEST_CHECK(removeNativeTestLink(link));
        CTEST_CHECK(QDir(outside.path()).isEmpty());
    }
#endif
};
int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    RemoteUploadTests tests;
    runner.run("validatesRemotePaths", [&] { tests.validatesRemotePaths(); });
    runner.run("rejectsControlNamesRegardlessOfCase", [&] { tests.rejectsControlNamesRegardlessOfCase(); });
    runner.run("filesHandlerFiltersControlNamesWithoutLosingPagination", [&] { tests.filesHandlerFiltersControlNamesWithoutLosingPagination(); });
    runner.run("clientUploadsAcrossChunksAndPublishesAtomically", [&] { tests.clientUploadsAcrossChunksAndPublishesAtomically(); });
    runner.run("hostRejectsUnsafeRequests", [&] { tests.hostRejectsUnsafeRequests(); });
    runner.run("clientAbortsHostSessionAfterARejectedChunk", [&] { tests.clientAbortsHostSessionAfterARejectedChunk(); });
    runner.run("clientReportsPublishedFileWhenHostIndexingFails", [&] { tests.clientReportsPublishedFileWhenHostIndexingFails(); });
    runner.run("directWriteReportsPublishedFileWhenHostIndexingFails", [&] { tests.directWriteReportsPublishedFileWhenHostIndexingFails(); });
    // Keep the production-duration deadline test independently selectable so
    // the ordinary upload suite does not wait two minutes on every invocation.
    if (argc == 2 && QString::fromUtf8(argv[1]) == "abandonedSessionExpiresWithoutAnotherRequest")
        runner.run("abandonedSessionExpiresWithoutAnotherRequest", [&] { tests.abandonedSessionExpiresWithoutAnotherRequest(); });
#ifdef Q_OS_WIN
    runner.run("windowsUploadPinsParentUntilAbort", [&] { tests.windowsUploadPinsParentUntilAbort(); });
    runner.run("windowsUploadRejectsReparsePoints", [&] { tests.windowsUploadRejectsReparsePoints(); });
#endif
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return runner.result();
}
