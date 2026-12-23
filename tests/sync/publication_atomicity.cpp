#include "../TestWorkspace.h"
#include "../CTestSupport.h"
#include "ConfinedFiles.h"
#include <iiSocietyHelper/Sync/Replica.h>
#include <SocietyDrive.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

using iiSocietyHelper::Sync::detail::ConfinedFiles;
using iiSocietyHelper::Sync::detail::FileState;

namespace {
QByteArray readIfPresent(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// A normal editor can atomically save a new file at the selected name after
// the prior version was archived. Every displaced version must remain at a
// public name or a recorded recovery path, even if publication is rejected.
void editorSaveAfterBackupMustNotBeLost() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-race-XXXXXX"));
    CTEST_CHECK(fixture.isValid());
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.mkdir(".society-sync/recovery"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    const auto editorTemporary = fixture.filePath("Files/editor-save.tmp");
    { QFile file(editorTemporary); CTEST_CHECK(file.open(QIODevice::WriteOnly));
      CTEST_COMPARE(file.write("late editor save"), 16); }
    FileState source; CTEST_CHECK(files.state(".society-sync/transfers/incoming", &source));
    const auto destination = fixture.filePath("Files/document.txt");
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    const QDir pending(fixture.filePath(".society-sync/pending-publications"));
    bool attempted = false, replaced = false;
    files.cancelled = [&] {
        if (!attempted && (!recovery.entryList({"*.json"}, QDir::Files).isEmpty()
                           || !pending.entryList({"*.json"}, QDir::Files).isEmpty())) {
            attempted = true;
            replaced = ::rename(QFile::encodeName(editorTemporary).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    };
    FileState installed;
    const bool published = files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed);
    files.cancelled = {};
    CTEST_CHECK(attempted); CTEST_CHECK(replaced);
    bool editorSaved = readIfPresent(destination) == QByteArray("late editor save");
    for (const auto &name : recovery.entryList({"*.json"}, QDir::Files)) {
        const auto metadata = QJsonDocument::fromJson(readIfPresent(recovery.filePath(name))).object();
        const auto backup = metadata.value("backup").toString();
        if (!backup.isEmpty()) editorSaved |= readIfPresent(fixture.filePath(backup)) == QByteArray("late editor save");
    }
    CTEST_CHECK_MESSAGE(editorSaved, "the file saved by the editor was neither current nor retained in recovery");
    if (published) CTEST_COMPARE(readIfPresent(destination), QByteArray("host update"));
}

// An editor can also create a new destination after the previous file was
// safely claimed. The exclusive publication must leave both versions intact.
void editorSaveAfterClaimRemainsAtItsPublicName() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-late-create-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    const auto editorTemporary = fixture.filePath("Files/editor-save.tmp");
    { QFile file(editorTemporary); CTEST_CHECK(file.open(QIODevice::WriteOnly));
      CTEST_COMPARE(file.write("new editor file"), 15); }
    FileState source, expected; CTEST_CHECK(files.state(".society-sync/transfers/incoming", &source));
    CTEST_CHECK(files.state("Files/document.txt", &expected));
    const auto destination = fixture.filePath("Files/document.txt");
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    bool attempted = false, replaced = false;
    files.cancelled = [&] {
        if (!attempted && !QFile::exists(destination) && !recovery.entryList(QDir::Files).isEmpty()) {
            attempted = true;
            replaced = ::rename(QFile::encodeName(editorTemporary).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    };
    FileState installed;
    const auto published = files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed, &expected);
    files.cancelled = {};
    CTEST_CHECK(attempted); CTEST_CHECK(replaced); CTEST_CHECK(!published);
    CTEST_COMPARE(readIfPresent(destination), QByteArray("new editor file"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(".society-sync/transfers/incoming")), QByteArray("host update"));
    CTEST_CHECK_MESSAGE(files.recoverPendingInstallations(), qPrintable(files.error));
    bool originalRetained = false;
    for (const auto &name : recovery.entryList({"*.json"}, QDir::Files)) {
        const auto item = QJsonDocument::fromJson(readIfPresent(recovery.filePath(name))).object();
        originalRetained |= readIfPresent(fixture.filePath(item.value("backup").toString())) == QByteArray("initial");
    }
    CTEST_CHECK(originalRetained);
}

// Child-only fixture: terminate after the old file was moved to recovery but
// before the new name was published. No application or user data is involved.
int crashDuringPublication(const QString &root, bool afterPublish) {
    ConfinedFiles files; if (!files.open(root)) return 2;
    FileState source; if (!files.state(".society-sync/transfers/incoming", &source)) return 3;
    const QDir recovery(root + "/.society-sync/recovery");
    const auto destination = root + "/Files/document.txt";
    files.cancelled = [&] {
        if (!afterPublish && !QFile::exists(destination) && !recovery.entryList(QDir::Files).isEmpty()) std::_Exit(73);
        if (afterPublish && readIfPresent(destination) == QByteArray("host update")
            && !recovery.entryList(QDir::Files).isEmpty()) std::_Exit(74);
        return false;
    };
    FileState installed;
    (void)files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed);
    return 4;
}
int crashAfterUnobservedEditorSave(const QString &root) {
    ConfinedFiles files; if (!files.open(root)) return 2;
    FileState source; if (!files.state(".society-sync/transfers/incoming", &source)) return 3;
    const QDir pending(root + "/.society-sync/pending-publications");
    const QDir recovery(root + "/.society-sync/recovery");
    const auto destination = root + "/Files/document.txt", editor = root + "/Files/editor-save.tmp";
    bool saved = false;
    files.cancelled = [&] {
        if (!saved && !pending.entryList({"*.json"}, QDir::Files).isEmpty())
            saved = ::rename(QFile::encodeName(editor).constData(), QFile::encodeName(destination).constData()) == 0;
        if (saved && !QFile::exists(destination) && !recovery.entryList(QDir::Files).isEmpty()) std::_Exit(75);
        return false;
    };
    FileState installed;
    (void)files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed);
    return 4;
}
void interruptionAfterClaimRestoresTheOriginalBeforeRetry() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-crash-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    QProcess child; child.start(QCoreApplication::applicationFilePath(), {"--crash-child", fixture.path()});
    CTEST_CHECK(child.waitForStarted(5000)); CTEST_CHECK(child.waitForFinished(15000));
    CTEST_COMPARE(child.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(child.exitCode(), 73);
    CTEST_CHECK(!QFile::exists(fixture.filePath("Files/document.txt")));
    ConfinedFiles reopened; CTEST_CHECK(reopened.open(fixture.path()));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("initial"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(".society-sync/transfers/incoming")), QByteArray("host update"));
    const QDir pending(fixture.filePath(".society-sync/pending-publications"));
    CTEST_CHECK(pending.entryList(QDir::Files).isEmpty());
}
void interruptionAfterPublishRetainsBothVersions() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-post-crash-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    QProcess child; child.start(QCoreApplication::applicationFilePath(), {"--published-child", fixture.path()});
    CTEST_CHECK(child.waitForStarted(5000)); CTEST_CHECK(child.waitForFinished(15000));
    CTEST_COMPARE(child.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(child.exitCode(), 74);
    ConfinedFiles reopened; CTEST_CHECK(reopened.open(fixture.path()));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("host update"));
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    bool oldRetained = false;
    for (const auto &name : recovery.entryList({"*.json"}, QDir::Files)) {
        const auto item = QJsonDocument::fromJson(readIfPresent(recovery.filePath(name))).object();
        oldRetained |= readIfPresent(fixture.filePath(item.value("backup").toString())) == QByteArray("initial");
    }
    CTEST_CHECK(oldRetained);
    const QDir pending(fixture.filePath(".society-sync/pending-publications"));
    CTEST_CHECK(pending.entryList(QDir::Files).isEmpty());
}
void interruptedUnobservedEditBecomesAVisibleConflict() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-late-crash-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append("Files/editor-save.tmp", 0, "late editor save"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    QProcess child; child.start(QCoreApplication::applicationFilePath(), {"--late-child", fixture.path()});
    CTEST_CHECK(child.waitForStarted(5000)); CTEST_CHECK(child.waitForFinished(15000));
    CTEST_COMPARE(child.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(child.exitCode(), 75);
    CTEST_CHECK(files.append("Files/document.txt", 0, "newer editor save"));
    ConfinedFiles reopened; CTEST_CHECK(reopened.open(fixture.path()));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("newer editor save"));
    const QDir publicFiles(fixture.filePath("Files"));
    const auto conflicts = publicFiles.entryList({"document.txt.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(readIfPresent(publicFiles.filePath(conflicts.first())), QByteArray("late editor save"));
}
void malformedRecoveryRecordDoesNotTouchPublicFiles() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-bad-record-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/pending-publications"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "keep"));
    CTEST_CHECK(files.append(".society-sync/pending-publications/bad.json", 0, "{}"));
    CTEST_CHECK(!files.recoverPendingInstallations());
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("keep"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(".society-sync/pending-publications/bad.json")), QByteArray("{}"));
}
void editorWithAnOpenHandleGetsAConflictIfItWritesDuringPublication() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-open-editor-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    QFile editor(fixture.filePath("Files/document.txt")); CTEST_CHECK(editor.open(QIODevice::ReadWrite));
    FileState source; CTEST_CHECK(files.state(".society-sync/transfers/incoming", &source));
    bool attempted = false, wrote = false;
    files.cancelled = [&] {
        if (!attempted && readIfPresent(fixture.filePath("Files/document.txt")) == QByteArray("host update")) {
            attempted = true;
            wrote = editor.resize(0) && editor.seek(0) && editor.write("open editor update") == 18 && editor.flush();
        }
        return false;
    };
    FileState installed;
    CTEST_CHECK(!files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed));
    files.cancelled = {}; editor.close();
    CTEST_CHECK(attempted); CTEST_CHECK(wrote);
    CTEST_CHECK_MESSAGE(files.recoverPendingInstallations(), qPrintable(files.error));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("host update"));
    const QDir publicFiles(fixture.filePath("Files"));
    const auto conflicts = publicFiles.entryList({"document.txt.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(readIfPresent(publicFiles.filePath(conflicts.first())), QByteArray("open editor update"));
}
void changedBytesWithRestoredModificationTimeAreNotOverwritten() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-same-time-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    const auto destination = fixture.filePath("Files/document.txt");
    const auto originalTime = std::filesystem::last_write_time(std::filesystem::path(destination.toStdU16String()));
    QFile editor(destination); CTEST_CHECK(editor.open(QIODevice::ReadWrite));
    FileState source, expected; CTEST_CHECK(files.state(".society-sync/transfers/incoming", &source));
    CTEST_CHECK(files.state("Files/document.txt", &expected));
    expected.contentHash = QString::fromLatin1(QCryptographicHash::hash(QByteArray("initial"), QCryptographicHash::Sha256).toHex());
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    bool attempted = false, saved = false;
    files.cancelled = [&] {
        const auto names = recovery.entryList(QDir::Files);
        if (!attempted && !QFile::exists(destination) && !names.isEmpty()) {
            attempted = true;
            std::error_code error;
            saved = editor.seek(0) && editor.write("changed") == 7 && editor.flush();
            std::filesystem::last_write_time(std::filesystem::path(recovery.filePath(names.first()).toStdU16String()), originalTime, error);
            saved = saved && !error;
        }
        return false;
    };
    FileState installed;
    const auto published = files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed, &expected);
    files.cancelled = {}; editor.close();
    CTEST_CHECK(attempted); CTEST_CHECK(saved); CTEST_CHECK(!published);
    CTEST_COMPARE(readIfPresent(destination), QByteArray("changed"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(".society-sync/transfers/incoming")), QByteArray("host update"));
}
void reopeningReplicaRecoversBeforeServingTheContainer() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-replica-XXXXXX.societycontainer"));
    CTEST_CHECK(iiSocietyContainer::SocietyDrive::create(fixture.path()));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    QProcess child; child.start(QCoreApplication::applicationFilePath(), {"--crash-child", fixture.path()});
    CTEST_CHECK(child.waitForStarted(5000)); CTEST_CHECK(child.waitForFinished(15000));
    CTEST_COMPARE(child.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(child.exitCode(), 73);
    iiSocietyHelper::Sync::Replica replica;
    CTEST_CHECK_MESSAGE(replica.open(fixture.path(), QString(64, 'a')), qPrintable(replica.errorString()));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("initial"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(".society-sync/transfers/incoming")), QByteArray("host update"));
}
void alreadyCreatedTargetFailsWithoutOverwriting() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/publication-new-target-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/transfers"));
    CTEST_CHECK(files.append(".society-sync/transfers/incoming", 0, "host update"));
    FileState source, missing; CTEST_CHECK(files.state(".society-sync/transfers/incoming", &source));
    CTEST_CHECK(files.state("Files/document.txt", &missing)); CTEST_COMPARE(missing.kind, QStringLiteral("deleted"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "editor file"));
    FileState installed;
    CTEST_CHECK(!files.install(".society-sync/transfers/incoming", "Files/document.txt", source.stamp, &installed, &missing));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("editor file"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(".society-sync/transfers/incoming")), QByteArray("host update"));
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    if (argc == 3 && QString::fromUtf8(argv[1]) == "--crash-child") return crashDuringPublication(QString::fromUtf8(argv[2]), false);
    if (argc == 3 && QString::fromUtf8(argv[1]) == "--published-child") return crashDuringPublication(QString::fromUtf8(argv[2]), true);
    if (argc == 3 && QString::fromUtf8(argv[1]) == "--late-child") return crashAfterUnobservedEditorSave(QString::fromUtf8(argv[2]));
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("editorSaveAfterBackupMustNotBeLost", [] { editorSaveAfterBackupMustNotBeLost(); });
    runner.run("editorSaveAfterClaimRemainsAtItsPublicName", [] { editorSaveAfterClaimRemainsAtItsPublicName(); });
    runner.run("interruptionAfterClaimRestoresTheOriginalBeforeRetry", [] { interruptionAfterClaimRestoresTheOriginalBeforeRetry(); });
    runner.run("interruptionAfterPublishRetainsBothVersions", [] { interruptionAfterPublishRetainsBothVersions(); });
    runner.run("interruptedUnobservedEditBecomesAVisibleConflict", [] { interruptedUnobservedEditBecomesAVisibleConflict(); });
    runner.run("malformedRecoveryRecordDoesNotTouchPublicFiles", [] { malformedRecoveryRecordDoesNotTouchPublicFiles(); });
    runner.run("editorWithAnOpenHandleGetsAConflictIfItWritesDuringPublication", [] { editorWithAnOpenHandleGetsAConflictIfItWritesDuringPublication(); });
    runner.run("changedBytesWithRestoredModificationTimeAreNotOverwritten", [] { changedBytesWithRestoredModificationTimeAreNotOverwritten(); });
    runner.run("reopeningReplicaRecoversBeforeServingTheContainer", [] { reopeningReplicaRecoversBeforeServingTheContainer(); });
    runner.run("alreadyCreatedTargetFailsWithoutOverwriting", [] { alreadyCreatedTargetFailsWithoutOverwriting(); });
    return runner.result();
}
