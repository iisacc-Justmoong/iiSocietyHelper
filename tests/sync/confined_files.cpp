#include "../TestWorkspace.h"
#include "ConfinedFiles.h"
#include <iiFileProviderPresentation.h>
#include "TestLink.h"
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QCoreApplication>
#include "../CTestSupport.h"
#include <SocietyDrive.h>
#include <QScopeGuard>
#include <cstdio>
#include <filesystem>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <winioctl.h>
#include <io.h>
#endif

using iiSocietyHelper::Sync::detail::ConfinedFiles;
using iiSocietyHelper::Sync::detail::FileState;

class ConfinedFilesTests final {
public:
    // A transfer may claim provenance only for the exact pinned source that
    // was installed. A stale source or a later replacement must be visible.
    void verifiedInstallPinsSourceAndReportsInstalledState() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/verified-install-XXXXXX")));
        CTEST_CHECK(dir.isValid()); ConfinedFiles files; CTEST_CHECK(files.open(dir.path()));
        CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
        CTEST_CHECK(files.append("Files/original.txt", 0, "preserved destination"));
        CTEST_CHECK(files.append(".society-sync/transfers/part", 0, "new"));
        FileState oldSource; CTEST_CHECK(files.state(".society-sync/transfers/part", &oldSource));
        CTEST_CHECK(files.append(".society-sync/transfers/part", 3, " bytes"));
        FileState installed;
        CTEST_CHECK(!files.install(".society-sync/transfers/part", "Files/original.txt", oldSource.stamp, &installed));
        CTEST_COMPARE(files.read("Files/original.txt", 0, 100), QByteArray("preserved destination"));
        CTEST_COMPARE(files.read(".society-sync/transfers/part", 0, 100), QByteArray("new bytes"));
        FileState current; CTEST_CHECK(files.state(".society-sync/transfers/part", &current));
        CTEST_CHECK_MESSAGE(files.install(".society-sync/transfers/part", "Files/original.txt", current.stamp, &installed), qPrintable(files.error));
        FileState named; CTEST_CHECK(files.state("Files/original.txt", &named));
        CTEST_COMPARE(installed.kind, QString("file")); CTEST_COMPARE(installed.stamp, named.stamp);
        CTEST_CHECK(!installed.identity.isEmpty()); CTEST_COMPARE(installed.identity, named.identity);
        CTEST_CHECK(!installed.catalogIdentity().isEmpty());
        CTEST_COMPARE(installed.catalogIdentity(), named.catalogIdentity());
#ifdef Q_OS_WIN
        // The catalog uses the serial and high/low index from the same
        // handle. Do not replace the journal's full FILE_ID_INFO with it.
        CTEST_CHECK(installed.catalogIdentity().count(':') == 2);
        CTEST_CHECK(installed.identity.count(':') == 1);
        CTEST_CHECK(installed.identity.section(':', 1).size() == 32);
#else
        CTEST_COMPARE(installed.catalogIdentity(), installed.identity);
#endif
        CTEST_CHECK(QFile::rename(dir.filePath("Files/original.txt"), dir.filePath("Files/held.txt")));
        CTEST_CHECK(files.append("Files/original.txt", 0, "new bytes")); CTEST_CHECK(files.state("Files/original.txt", &named));
        CTEST_CHECK(named.stamp != installed.stamp); CTEST_CHECK(named.identity != installed.identity);
        CTEST_CHECK(named.catalogIdentity() != installed.catalogIdentity());
        CTEST_COMPARE(files.read("Files/held.txt", 0, 100), QByteArray("new bytes"));
    }
    void previewPublicationPreservesPinnedStamp() {
        QTemporaryDir directory((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/preview-stamp-XXXXXX")));
        ConfinedFiles files; CTEST_CHECK(files.open(directory.path()));
        CTEST_CHECK(files.append("document.txt", 0, "original"));
        iiFileProvider::native::Presentation::cancelPending(std::filesystem::path(directory.path().toStdU16String()));
        const auto path = std::filesystem::path(directory.filePath("document.txt").toStdU16String());
        iiSocietyHelper::Sync::detail::FileState before, after;
        CTEST_CHECK(files.state("document.txt", &before));
        (void)iiFileProvider::native::Presentation::prepare(path);
        CTEST_CHECK(files.state("document.txt", &after));
        CTEST_COMPARE(after.stamp, before.stamp);
        const auto modified = std::filesystem::last_write_time(path);
        QFile changed(directory.filePath("document.txt")); CTEST_CHECK(changed.open(QIODevice::WriteOnly));
        CTEST_COMPARE(changed.write("modified"), 8); changed.close();
        std::filesystem::last_write_time(path, modified);
        CTEST_CHECK(files.state("document.txt", &after));
        CTEST_CHECK(after.stamp != before.stamp);
    }
    void ownPreviewAttributesPreservePinnedReadsWhileExternalChangesStillInvalidate() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/presentation-stamp-XXXXXX"))); CTEST_CHECK(dir.isValid());
        const auto path = dir.filePath("asset.txt");
        { QFile file(path); CTEST_CHECK(file.open(QIODevice::WriteOnly)); CTEST_COMPARE(file.write("original"), 8); }
        ConfinedFiles files; CTEST_CHECK(files.open(dir.path())); FileState before, after;
        CTEST_CHECK(files.state("asset.txt", &before));
        const auto native = std::filesystem::path(path.toStdU16String());
        (void)iiFileProvider::native::Presentation::prepare(native);
        CTEST_CHECK(files.state("asset.txt", &after)); CTEST_COMPARE(after.stamp, before.stamp);
        CTEST_COMPARE(files.read("asset.txt", 0, 8, before.stamp), QByteArray("original"));
        const auto time = std::filesystem::last_write_time(native);
        { QFile file(path); CTEST_CHECK(file.open(QIODevice::WriteOnly)); CTEST_COMPARE(file.write("modified"), 8); }
        std::filesystem::last_write_time(native, time);
        CTEST_CHECK(files.state("asset.txt", &after)); CTEST_CHECK(after.stamp != before.stamp);
        CTEST_CHECK(files.read("asset.txt", 0, 8, before.stamp).isEmpty());
    }
    void directoryPublicFilesRemainConfinedAndSupportPrivateRecovery() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/native-files-XXXXXX.societycontainer"))); CTEST_CHECK(dir.isValid());
        const auto root = dir.path();
        const auto drive = iiSocietyContainer::SocietyDrive::create(root); CTEST_CHECK(drive);
        const auto publicRoot = drive->sectionPath(iiSocietyContainer::StoreSection::Files);
        ConfinedFiles files; CTEST_CHECK_MESSAGE(files.open(root), qPrintable(files.error));
        CTEST_CHECK(files.mkdir("Files/Documents/Nested"));
        CTEST_COMPARE(publicRoot, root + "/Files"); CTEST_CHECK(QFileInfo(publicRoot).isDir());
        CTEST_CHECK(files.append("Files/Documents/Nested/example.txt", 0, "original"));
        CTEST_CHECK(QFileInfo::exists(publicRoot + "/Documents/Nested/example.txt"));
        CTEST_CHECK(files.mkdir(".society-sync/transfers"));
        CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "updated"));
        CTEST_CHECK_MESSAGE(files.install(".society-sync/transfers/incoming", "Files/Documents/Nested/example.txt"), qPrintable(files.error));
        CTEST_COMPARE(files.read("Files/Documents/Nested/example.txt", 0, 100), QByteArray("updated"));
        CTEST_COMPARE(QDir(root + "/.society-sync/recovery").entryList({"*.json"}, QDir::Files).size(), 1);
        const auto originalPath = std::filesystem::path((publicRoot + "/Documents/Nested/example.txt").toStdU16String());
        (void)iiFileProvider::native::Presentation::prepare(originalPath);
        const auto derived = iiFileProvider::native::Presentation::companionPath(originalPath);
        CTEST_CHECK(std::filesystem::exists(derived));
        CTEST_CHECK(files.remove("Files/Documents/Nested/example.txt"));
        CTEST_CHECK(!std::filesystem::exists(derived));
        CTEST_CHECK(!QFileInfo::exists(publicRoot + "/Documents/Nested/example.txt"));
        CTEST_CHECK_MESSAGE(files.remove("Files/Documents/Nested"), qPrintable(files.error));
        CTEST_CHECK(files.mkdir("Files/Documents/Nested"));
        CTEST_CHECK(files.append("Files/Documents/Nested/keep.txt", 0, "adoption recovery"));
        CTEST_CHECK_MESSAGE(files.detach("Files/Documents/Nested", ".society-sync/detached/test/Files/Documents/Nested"), qPrintable(files.error));
        CTEST_COMPARE(files.read(".society-sync/detached/test/Files/Documents/Nested/keep.txt", 0, 100), QByteArray("adoption recovery"));
        CTEST_CHECK(!QFileInfo::exists(publicRoot + "/Documents/Nested"));
        CTEST_CHECK(!files.read("Files/../Models/private", 0, 10).size());
        const auto retired = root + ".retired";
        const auto cleanup = qScopeGuard([&] { QDir(retired).removeRecursively(); });
        CTEST_CHECK(QDir().rename(root, retired));
        CTEST_CHECK(!files.intact());
    }
    void hashingReportsRealByteProgressAndCanStopAtAChunkBoundary() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/hash-progress-XXXXXX")));
        ConfinedFiles files; CTEST_CHECK(files.open(dir.path()));
        const QByteArray bytes(3 * 1024 * 1024 + 71, 'p');
        QFile output(dir.filePath("model")); CTEST_CHECK(output.open(QIODevice::WriteOnly));
        CTEST_COMPARE(output.write(bytes), bytes.size()); output.close();
        QList<qint64> observed;
        bool validProgress = true;
        files.hashProgress = [&](const QString &path, qint64 done, qint64 total) {
            if (path != QString("model") || total != bytes.size() ||
                (!observed.isEmpty() && done <= observed.last())) {
                validProgress = false;
                return;
            }
            observed.append(done);
        };
        CTEST_COMPARE(files.hash("model"), QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()));
        CTEST_CHECK(validProgress); CTEST_CHECK(!observed.isEmpty());
        CTEST_COMPARE(observed.first(), 0); CTEST_COMPARE(observed.last(), bytes.size());
        CTEST_CHECK(observed.size() > 2);
        observed.clear();
        files.cancelled = [&] { return !observed.isEmpty() && observed.last() > 0; };
        CTEST_CHECK(files.hash("model").isEmpty());
        CTEST_CHECK(validProgress); CTEST_CHECK(!observed.isEmpty());
        CTEST_COMPARE(files.error, QString("cancelled"));
        CTEST_CHECK(observed.last() < bytes.size());
    }
    void sha256MatchesAcrossPaddingAndReadBoundaries() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/files-digest-XXXXXX")));
        ConfinedFiles files; CTEST_CHECK(files.open(dir.path()));
        for (const int size : {0, 1, 55, 56, 63, 64, 65, 1024 * 1024, 1024 * 1024 + 333}) {
            QByteArray bytes(size, Qt::Uninitialized);
            for (int i = 0; i < size; ++i) bytes[i] = char(i % 251);
            const auto name = QString::number(size);
            QFile output(dir.filePath(name)); CTEST_CHECK(output.open(QIODevice::WriteOnly));
            CTEST_COMPARE(output.write(bytes), bytes.size()); output.close();
            FileState state; CTEST_CHECK(files.state(name, &state));
            CTEST_COMPARE(files.hash(name, state.stamp), QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()));
        }
        CTEST_COMPARE(files.hash("0"), QStringLiteral("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    }
    void chunksResumeAndReplacementKeepsOriginal() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/files-chunks-XXXXXX"))); CTEST_CHECK(dir.isValid());
        ConfinedFiles files; CTEST_CHECK_MESSAGE(files.open(dir.path()), qPrintable(files.error));
        CTEST_CHECK(files.mkdir("Files/nested")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
        CTEST_CHECK(files.append("Files/nested/item", 0, "old"));
        CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "abc"));
        CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "abc"));
        CTEST_CHECK(!files.append(".society-sync/transfers/incoming", 0, "xyz"));
        CTEST_CHECK(!files.append(".society-sync/transfers/incoming", 2, "cd"));
        CTEST_CHECK(!files.append(".society-sync/transfers/incoming", 4, "e"));
        ConfinedFiles resumed; CTEST_CHECK(resumed.open(dir.path()));
        CTEST_CHECK(resumed.append(".society-sync/transfers/incoming", 3, "def"));
        CTEST_CHECK_MESSAGE(resumed.install(".society-sync/transfers/incoming", "Files/nested/item"), qPrintable(resumed.error));
        CTEST_COMPARE(resumed.read("Files/nested/item", 0, 100), QByteArray("abcdef"));
        const QDir recovery(dir.filePath(".society-sync/recovery"));
        const auto saved = recovery.entryList({"*.json"}, QDir::Files); CTEST_COMPARE(saved.size(), 1);
        QFile metadata(recovery.filePath(saved[0])); CTEST_CHECK(metadata.open(QIODevice::ReadOnly));
        const auto backup = QJsonDocument::fromJson(metadata.readAll()).object().value("backup").toString();
        CTEST_COMPARE(resumed.read(backup, 0, 100), QByteArray("old"));
        CTEST_CHECK(resumed.remove("Files/nested/item")); CTEST_CHECK(resumed.remove("Files/nested/item"));
        CTEST_COMPARE(recovery.entryList({"*.json"}, QDir::Files).size(), 2);
        CTEST_CHECK(resumed.remove("Files/nested"));
    }
    void enumerationStampsAndCancellation() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/files-list-XXXXXX")));
        ConfinedFiles files; CTEST_CHECK(files.open(dir.path())); CTEST_CHECK(files.mkdir("Files"));
        for (int i = 0; i < 300; ++i) CTEST_CHECK(files.append("Files/항목-" + QString::number(i), 0, "entry"));
        bool ok = false; const auto names = files.list("Files", &ok); CTEST_CHECK_MESSAGE(ok, qPrintable(files.error)); CTEST_COMPARE(names.size(), 300);
        CTEST_CHECK(names.contains("항목-299"));
        const QByteArray bytes(1024 * 1024 + 333, 'x'); CTEST_CHECK(files.append("Files/large", 0, bytes));
        FileState original; CTEST_CHECK(files.state("Files/large", &original)); CTEST_COMPARE(original.size, bytes.size());
        CTEST_COMPARE(files.hash("Files/large", original.stamp), QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()));
        CTEST_COMPARE(files.read("Files/large", 1024 * 1024, 512, original.stamp), QByteArray(333, 'x'));
        CTEST_CHECK(files.read("Files/large", 0, 1024 * 1024 + 1).isEmpty()); CTEST_CHECK(!files.error.isEmpty());
        CTEST_CHECK(files.append("Files/large", bytes.size(), "changed"));
        CTEST_CHECK(files.hash("Files/large", original.stamp).isEmpty());
        files.cancelled = [] { return true; };
        CTEST_CHECK(files.hash("Files/large").isEmpty()); CTEST_CHECK(!files.mkdir("cancelled"));
        files.cancelled = {};
        CTEST_CHECK(files.state("missing/child", &original)); CTEST_COMPARE(original.kind, "deleted");
        CTEST_CHECK(!files.remove("Files")); // Nonempty directories must survive.
    }
    void pathsCannotEscapeAndLegacyLinksCanBeDetached() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/files-boundary-XXXXXX")));
        const auto root = dir.filePath("drive"); CTEST_CHECK(QDir().mkdir(root));
        ConfinedFiles files; CTEST_CHECK(files.open(root)); CTEST_CHECK(files.mkdir("Files"));
        QFile outside(dir.filePath("outside")); CTEST_CHECK(outside.open(QIODevice::WriteOnly)); outside.write("outside"); outside.close();
        CTEST_CHECK(nativeTestLink(outside.fileName(), root + "/Files/link"));
        CTEST_CHECK(nativeTestLink(dir.path(), root + "/Files/directory-link"));
        FileState state;
        for (const auto &path : {QString("../outside"), QString("Files/../../outside"), QString("Files/link"), QString("Files/directory-link/outside")}) {
            CTEST_CHECK_MESSAGE(!files.state(path, &state), qPrintable(path));
            CTEST_CHECK(files.read(path, 0, 10).isEmpty()); CTEST_CHECK(!files.append(path, 0, "overwrite"));
            CTEST_CHECK(!files.remove(path));
        }
        CTEST_CHECK(!files.append("Files/stream:secret", 0, "data"));
        CTEST_CHECK(!files.detach("Files/link", "Files/escaped"));
        CTEST_CHECK_MESSAGE(files.detach("Files/link", ".society-sync/detached/old/link"), qPrintable(files.error));
        CTEST_CHECK(files.detach("Files/link", ".society-sync/detached/old/link"));
        CTEST_CHECK(files.detach("Files/directory-link", ".society-sync/detached/old/directory-link"));
        CTEST_CHECK(outside.open(QIODevice::ReadOnly)); CTEST_COMPARE(outside.readAll(), QByteArray("outside")); outside.close();
        CTEST_CHECK(files.append("Files/new", 0, "new"));
        CTEST_CHECK(!files.detach("Files/new", ".society-sync/detached/old/link"));
        CTEST_COMPARE(files.read("Files/new", 0, 10), QByteArray("new"));
        CTEST_CHECK(removeNativeTestLink(root + "/.society-sync/detached/old/link"));
        CTEST_CHECK(removeNativeTestLink(root + "/.society-sync/detached/old/directory-link"));
        CTEST_CHECK(QDir(dir.path()).rename("drive", "old")); CTEST_CHECK(QDir().mkdir(root));
        CTEST_CHECK(!files.intact()); CTEST_CHECK(!files.append("Files/new", 0, "wrong root"));
    }
#ifdef Q_OS_MACOS
    // A separately selected Files root models the disk-image boundary with
    // disposable directories. No image is created or mounted by this test.
    // An editor's atomic save must survive while the prior copy is detached.
    void editorSaveDuringPublicFilesDetach(bool existingCopy) {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-race-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container"), publicRoot = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(publicRoot));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(publicRoot) : std::nullopt;
        });
        CTEST_CHECK_MESSAGE(files.open(container), qPrintable(files.error));
        CTEST_CHECK(files.mkdir("Files/Documents"));
        CTEST_CHECK(files.append("Files/Documents/item.txt", 0, "original"));
        CTEST_CHECK(files.append("Files/Documents/editor.tmp", 0, "editor save"));
        const QString detached = ".society-sync/detached/test/Files/Documents/item.txt";
        CTEST_CHECK(files.mkdir(".society-sync/detached/test/Files/Documents"));
        if (existingCopy) CTEST_CHECK(files.append(detached, 0, "original"));
        const auto publicName = QFile::encodeName(publicRoot + "/Documents/item.txt");
        const auto editorName = QFile::encodeName(publicRoot + "/Documents/editor.tmp");
        bool attempted = false, renamed = false;
        files.hashProgress = [&](const QString &path, qint64 processed, qint64 total) {
            if (!attempted && path == detached && total > 0 && processed == total) {
                attempted = true;
                renamed = ::rename(editorName.constData(), publicName.constData()) == 0;
            }
        };
        const bool moved = files.detach("Files/Documents/item.txt", detached);
        files.hashProgress = {};
        CTEST_CHECK(attempted); CTEST_CHECK(renamed);
        CTEST_CHECK_MESSAGE(files.read("Files/Documents/item.txt", 0, 100) == QByteArray("editor save"),
                            "the independent editor save disappeared from the public path");
        CTEST_COMPARE(files.read(detached, 0, 100), QByteArray("original"));
        CTEST_CHECK(!moved);
    }
    // A matching saved copy is a retry, not a conflict. Both an existing copy
    // and a newly created one must finish without discarding its bytes.
    void publicFilesDetachCompletesAndRetries(bool existingCopy) {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-normal-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container"), publicRoot = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(publicRoot));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(publicRoot) : std::nullopt;
        });
        CTEST_CHECK(files.open(container)); CTEST_CHECK(files.mkdir("Files/Documents"));
        CTEST_CHECK(files.append("Files/Documents/item.txt", 0, "original"));
        const QString detached = ".society-sync/detached/test/Files/Documents/item.txt";
        CTEST_CHECK(files.mkdir(".society-sync/detached/test/Files/Documents"));
        if (existingCopy) CTEST_CHECK(files.append(detached, 0, "original"));
        CTEST_CHECK_MESSAGE(files.detach("Files/Documents/item.txt", detached), qPrintable(files.error));
        CTEST_CHECK_MESSAGE(files.detach("Files/Documents/item.txt", detached), qPrintable(files.error));
        CTEST_COMPARE(files.read(detached, 0, 100), QByteArray("original"));
        CTEST_CHECK(!QFileInfo::exists(publicRoot + "/Documents/item.txt"));
    }
    // An in-place edit with restored mtime is still a different payload. The
    // saved copy and the newly edited public file must both remain available.
    void publicFilesDetachDetectsSameIdentityEdit() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-inplace-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container"), publicRoot = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(publicRoot));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(publicRoot) : std::nullopt;
        });
        CTEST_CHECK(files.open(container)); CTEST_CHECK(files.mkdir("Files/Documents"));
        CTEST_CHECK(files.append("Files/Documents/item.txt", 0, "original"));
        const QString detached = ".society-sync/detached/test/Files/Documents/item.txt";
        CTEST_CHECK(files.mkdir(".society-sync/detached/test/Files/Documents"));
        CTEST_CHECK(files.append(detached, 0, "original"));
        const auto publicName = publicRoot + "/Documents/item.txt";
        const auto native = std::filesystem::path(publicName.toStdU16String());
        std::error_code ec; const auto mtime = std::filesystem::last_write_time(native, ec);
        CTEST_CHECK(!ec);
        bool attempted = false, saved = false, restored = false;
        files.hashProgress = [&](const QString &path, qint64 processed, qint64 total) {
            if (!attempted && path == detached && total > 0 && processed == total) {
                attempted = true;
                QFile writer(publicName);
                saved = writer.open(QIODevice::WriteOnly | QIODevice::Truncate) && writer.write("modified") == 8;
                writer.close();
                std::filesystem::last_write_time(native, mtime, ec); restored = !ec;
            }
        };
        const bool moved = files.detach("Files/Documents/item.txt", detached);
        files.hashProgress = {};
        CTEST_CHECK(attempted); CTEST_CHECK(saved); CTEST_CHECK(restored); CTEST_CHECK(!moved);
        CTEST_COMPARE(files.read("Files/Documents/item.txt", 0, 100), QByteArray("modified"));
        CTEST_COMPARE(files.read(detached, 0, 100), QByteArray("original"));
    }
    // A new child appearing while a directory is being detached keeps the
    // directory public until a later retry has preserved that child too.
    void publicDirectoryDetachRetainsANewChild() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-child-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container"), publicRoot = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(publicRoot));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(publicRoot) : std::nullopt;
        });
        CTEST_CHECK(files.open(container)); CTEST_CHECK(files.mkdir("Files/Documents"));
        CTEST_CHECK(files.append("Files/Documents/item.txt", 0, "original"));
        const QString detached = ".society-sync/detached/test/Files/Documents";
        bool attempted = false, created = false;
        files.hashProgress = [&](const QString &path, qint64 processed, qint64 total) {
            if (!attempted && path == detached + "/item.txt" && total > 0 && processed == total) {
                attempted = true;
                QFile child(publicRoot + "/Documents/new.txt");
                created = child.open(QIODevice::WriteOnly | QIODevice::NewOnly) && child.write("new child") == 9;
            }
        };
        const bool moved = files.detach("Files/Documents", detached);
        files.hashProgress = {};
        CTEST_CHECK(attempted); CTEST_CHECK(created); CTEST_CHECK(!moved);
        CTEST_COMPARE(files.read("Files/Documents/new.txt", 0, 100), QByteArray("new child"));
        CTEST_COMPARE(files.read(detached + "/item.txt", 0, 100), QByteArray("original"));
        CTEST_CHECK_MESSAGE(files.detach("Files/Documents", detached), qPrintable(files.error));
        CTEST_COMPARE(files.read(detached + "/new.txt", 0, 100), QByteArray("new child"));
        CTEST_CHECK(!QFileInfo::exists(publicRoot + "/Documents"));
    }
    // Existing directory cleanup owns an empty temporary lease and must still
    // complete when the public Files root is separately selected.
    void publicEmptyLeaseDirectoryCanBeRemoved() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-lease-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container"), publicRoot = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(publicRoot));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(publicRoot) : std::nullopt;
        });
        CTEST_CHECK(files.open(container)); CTEST_CHECK(files.mkdir("Files/Empty"));
        CTEST_CHECK(files.append("Files/Empty/.iisacc-temporary.lock", 0, {}));
        CTEST_CHECK_MESSAGE(files.remove("Files/Empty"), qPrintable(files.error));
        CTEST_CHECK(!QFileInfo::exists(publicRoot + "/Empty"));
    }
    // A derived companion can sort after its owner. Detaching the owner must
    // not erase a companion already included in the directory's move plan.
    void publicDirectoryDetachKeepsOwnedCompanion() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-preview-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container"), publicRoot = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(publicRoot));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(publicRoot) : std::nullopt;
        });
        CTEST_CHECK(files.open(container)); CTEST_CHECK(files.mkdir("Files/Documents"));
        CTEST_CHECK(files.append("Files/Documents/!item.txt", 0, "original"));
        const auto native = std::filesystem::path((publicRoot + "/Documents/!item.txt").toStdU16String());
        (void)iiFileProvider::native::Presentation::prepare(native);
        const auto companion = iiFileProvider::native::Presentation::companionPath(native);
        CTEST_CHECK(std::filesystem::exists(companion));
        const QString detached = ".society-sync/detached/test/Files/Documents";
        CTEST_CHECK_MESSAGE(files.detach("Files/Documents", detached), qPrintable(files.error));
        CTEST_COMPARE(files.read(detached + "/!item.txt", 0, 100), QByteArray("original"));
        CTEST_CHECK(QFileInfo::exists(container + "/" + detached + "/.!item.txt.iisacc-preview"));
    }
    void publicFilesResolverIsRechecked() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/public-detach-resolver-XXXXXX"));
        CTEST_CHECK(dir.isValid());
        const auto container = dir.filePath("container");
        QString selected = dir.filePath("public");
        CTEST_CHECK(QDir().mkpath(container)); CTEST_CHECK(QDir().mkpath(selected));
        ConfinedFiles files([&](const QString &root) -> std::optional<QString> {
            return root == container ? std::optional<QString>(selected) : std::nullopt;
        });
        CTEST_CHECK(files.open(container)); CTEST_CHECK(files.append("Files/item", 0, "original"));
        selected = dir.filePath("different"); CTEST_CHECK(QDir().mkpath(selected));
        CTEST_CHECK(!files.intact());
        CTEST_CHECK(!files.detach("Files/item", ".society-sync/detached/test/item"));
        QFile original(dir.filePath("public/item")); CTEST_CHECK(original.open(QIODevice::ReadOnly));
        CTEST_COMPARE(original.readAll(), QByteArray("original"));
    }
#endif
#if defined(Q_OS_DARWIN) || defined(Q_OS_LINUX)
    void recoveryMoveDoesNotOverwriteALateDestination() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/recovery-collision-XXXXXX")));
        CTEST_CHECK(dir.isValid());
        ConfinedFiles files; CTEST_CHECK(files.open(dir.path()));
        CTEST_CHECK(files.append("source", 0, "original"));
        CTEST_CHECK(files.mkdir(".society-sync/detached/test"));
        const QString target = ".society-sync/detached/test/source";
        int checkpoints = 0;
        bool collisionCreated = false;
        // Use the existing cancellation checkpoint to place an independent
        // destination after the occupancy check and just before publication.
        // Neither the source nor the newly arrived destination may be lost.
        files.cancelled = [&] {
            if (++checkpoints == 9) {
                QFile collision(dir.filePath(target));
                collisionCreated = collision.open(QIODevice::WriteOnly | QIODevice::NewOnly)
                    && collision.write("other") == 5;
            }
            return false;
        };
        const bool moved = files.detach("source", target);
        files.cancelled = {};
        CTEST_CHECK(collisionCreated);
        CTEST_CHECK(!moved);
        CTEST_COMPARE(files.error, QString("recovery_destination_occupied"));
        CTEST_COMPARE(files.read("source", 0, 100), QByteArray("original"));
        CTEST_COMPARE(files.read(target, 0, 100), QByteArray("other"));
    }
#endif
#ifdef Q_OS_WIN
    void windowsSparseModelCrossesFourGiB() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + "/large-hash-XXXXXX");
        CTEST_CHECK(dir.isValid());
        ConfinedFiles files; CTEST_CHECK(files.open(dir.path()));
        const auto file = QStringLiteral("large.part");
        QFile part(dir.filePath(file));
        CTEST_CHECK(part.open(QIODevice::WriteOnly));
        DWORD returned = 0;
        const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(part.handle()));
        if (!DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) {
            const auto e = GetLastError();
            if (e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED)
                helper_ctest::skip("This volume does not support sparse files");
            CTEST_CHECK_MESSAGE(false, "Failed to mark synthetic model sparse");
        }
        constexpr qint64 boundary = 1LL << 32;
        CTEST_CHECK(part.seek(boundary));
        CTEST_COMPARE(part.write("win64", 5), qint64(5));
        part.close();
        FileState before; CTEST_CHECK(files.state(file, &before));
        CTEST_COMPARE(before.size, boundary + 5);
        qint64 last = -1;
        bool monotone = true;
        files.hashProgress = [&](const QString &name, qint64 done, qint64 total) {
            monotone = monotone && name == file && done >= 0 && done > last && done <= total && total == before.size;
            last = done;
        };
        // SHA-256 of 2^32 zero bytes and the five ASCII bytes "win64".
        CTEST_COMPARE(files.hash(file, before.stamp),
                      QStringLiteral("d0c4bb52aa81b765a35ed3b9c2a41c9b1f1387a2e13f5295fbf05ef4f2d9bd61"));
        CTEST_CHECK(monotone); CTEST_COMPARE(last, before.size);
        CTEST_CHECK(part.open(QIODevice::Append));
        CTEST_COMPARE(part.write("!", 1), qint64(1)); part.close();
        CTEST_CHECK(files.hash(file, before.stamp).isEmpty());
        CTEST_COMPARE(files.error, QStringLiteral("file_changed"));
    }
    void windowsScopedRootRejectsReplacementAndExpires() {
        QTemporaryDir dir(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + "/pin-XXXXXX");
        const auto root = dir.filePath("active");
        const auto moved = dir.filePath("retired");
        CTEST_CHECK(QDir().mkdir(root));
        ConfinedFiles files;
        CTEST_CHECK(files.open(root));
        CTEST_CHECK(files.append("first", 0, "bytes"));
        {
            const auto outer = files.pinRoot();
            CTEST_CHECK(outer);
            const auto nested = files.pinRoot();
            CTEST_CHECK(outer == nested);
            CTEST_CHECK(!QDir().rename(root, moved));
            CTEST_CHECK(!files.open(dir.path()));
            bool listed = false;
            CTEST_CHECK(files.list({}, &listed).contains("first") && listed);
            CTEST_CHECK(files.preserve("first", "second"));
            const auto again = files.list({}, &listed);
            CTEST_CHECK(listed && again.contains("first") && again.contains("second"));
            CTEST_CHECK(files.exactPath("first") && files.exactPath("second"));
            CTEST_COMPARE(files.read("second", 0, 5), QByteArray("bytes"));
            files.cancelled = [] { return true; };
            CTEST_CHECK(!files.pinRoot() && !files.intact());
            files.cancelled = {};
            CTEST_CHECK(files.intact());
        }
        CTEST_CHECK(QDir().rename(root, moved));
        CTEST_CHECK(QDir().mkdir(root));
        CTEST_CHECK(!files.pinRoot() && !files.intact());
        CTEST_CHECK(!files.append("first", 0, "wrong"));
        CTEST_CHECK(!QFileInfo::exists(root + "/first"));
    }
    void windowsAliasesAndOpenWritersFailClosed() {
        QTemporaryDir dir((society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY)) + QStringLiteral("/files-win-XXXXXX"))); ConfinedFiles files;
        CTEST_CHECK(files.open(dir.path())); CTEST_CHECK(files.mkdir("Files"));
        for (const auto *name : {"trailing.", "space ", "CON", "NUL.txt", "LPT1", "a?b", "a|b"})
            CTEST_CHECK(!files.append("Files/" + QString::fromLatin1(name), 0, "data"));
        CTEST_CHECK(files.append("Files/ITEM", 0, "original")); CTEST_CHECK(!files.exactPath("Files/item"));
        QFile writer(dir.filePath("Files/ITEM")); CTEST_CHECK(writer.open(QIODevice::ReadWrite));
        CTEST_CHECK(files.hash("Files/ITEM").isEmpty()); CTEST_CHECK(!files.append("Files/ITEM", 8, "x")); writer.close();
        CTEST_CHECK(!files.hash("Files/ITEM").isEmpty());
        bool attempted = false, renamed = false;
        // openPath checks cancellation before pinning. The callback in the hash
        // loop must run while the full directory chain is held.
        int calls = 0;
        files.cancelled = [&] {
            if (++calls > 1 && !attempted) { attempted = true; renamed = QDir().rename(dir.path(), dir.path() + "-moved"); }
            return false;
        };
        CTEST_CHECK(!files.hash("Files/ITEM").isEmpty()); CTEST_CHECK(attempted); CTEST_CHECK(!renamed);
        files.cancelled = {};
    }
#endif
};
int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    ConfinedFilesTests tests;
    runner.run("verifiedInstallPinsSourceAndReportsInstalledState", [&] { tests.verifiedInstallPinsSourceAndReportsInstalledState(); });
    runner.run("previewPublicationPreservesPinnedStamp", [&] { tests.previewPublicationPreservesPinnedStamp(); });
    runner.run("ownPreviewAttributesPreservePinnedReadsWhileExternalChangesStillInvalidate", [&] { tests.ownPreviewAttributesPreservePinnedReadsWhileExternalChangesStillInvalidate(); });
    runner.run("directoryPublicFilesRemainConfinedAndSupportPrivateRecovery", [&] { tests.directoryPublicFilesRemainConfinedAndSupportPrivateRecovery(); });
    runner.run("hashingReportsRealByteProgressAndCanStopAtAChunkBoundary", [&] { tests.hashingReportsRealByteProgressAndCanStopAtAChunkBoundary(); });
    runner.run("sha256MatchesAcrossPaddingAndReadBoundaries", [&] { tests.sha256MatchesAcrossPaddingAndReadBoundaries(); });
    runner.run("chunksResumeAndReplacementKeepsOriginal", [&] { tests.chunksResumeAndReplacementKeepsOriginal(); });
    runner.run("enumerationStampsAndCancellation", [&] { tests.enumerationStampsAndCancellation(); });
    runner.run("pathsCannotEscapeAndLegacyLinksCanBeDetached", [&] { tests.pathsCannotEscapeAndLegacyLinksCanBeDetached(); });
#ifdef Q_OS_MACOS
    runner.run("existingPublicCopyDoesNotDeleteEditorSave", [&] { tests.editorSaveDuringPublicFilesDetach(true); });
    runner.run("freshPublicCopyDoesNotDeleteEditorSave", [&] { tests.editorSaveDuringPublicFilesDetach(false); });
    runner.run("existingPublicCopyFinishesAndRetries", [&] { tests.publicFilesDetachCompletesAndRetries(true); });
    runner.run("freshPublicCopyFinishesAndRetries", [&] { tests.publicFilesDetachCompletesAndRetries(false); });
    runner.run("publicFilesDetachDetectsSameIdentityEdit", [&] { tests.publicFilesDetachDetectsSameIdentityEdit(); });
    runner.run("publicDirectoryDetachRetainsANewChild", [&] { tests.publicDirectoryDetachRetainsANewChild(); });
    runner.run("publicEmptyLeaseDirectoryCanBeRemoved", [&] { tests.publicEmptyLeaseDirectoryCanBeRemoved(); });
    runner.run("publicDirectoryDetachKeepsOwnedCompanion", [&] { tests.publicDirectoryDetachKeepsOwnedCompanion(); });
    runner.run("publicFilesResolverIsRechecked", [&] { tests.publicFilesResolverIsRechecked(); });
#endif
#if defined(Q_OS_DARWIN) || defined(Q_OS_LINUX)
    runner.run("recoveryMoveDoesNotOverwriteALateDestination", [&] { tests.recoveryMoveDoesNotOverwriteALateDestination(); });
#endif
#ifdef Q_OS_WIN
    runner.run("windowsSparseModelCrossesFourGiB", [&] { tests.windowsSparseModelCrossesFourGiB(); });
    runner.run("windowsScopedRootRejectsReplacementAndExpires", [&] { tests.windowsScopedRootRejectsReplacementAndExpires(); });
    runner.run("windowsAliasesAndOpenWritersFailClosed", [&] { tests.windowsAliasesAndOpenWritersFailClosed(); });
#endif
    return runner.result();
}
