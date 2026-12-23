#include "../TestWorkspace.h"
#include "../CTestSupport.h"
#include "ConfinedFiles.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

using iiSocietyHelper::Sync::detail::ConfinedFiles;

namespace {
QByteArray readIfPresent(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// Contract: when an editor saves a new inode after the old version is
// protected, the new bytes must survive either at the public path or in a
// recoverable entry. The fixture uses only its disposable test directory.
void editorSaveDuringRemovalMustNotBeLost() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-race-XXXXXX"));
    CTEST_CHECK(fixture.isValid());
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/recovery"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append("Files/editor-save.tmp", 0, "late editor save"));
    const auto destination = fixture.filePath("Files/document.txt");
    const auto editor = fixture.filePath("Files/editor-save.tmp");
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    const QDir pending(fixture.filePath(".society-sync/pending-publications"));
    bool attempted = false, saved = false;
    files.cancelled = [&] {
        if (!attempted && (!recovery.entryList(QDir::Files).isEmpty()
                           || !pending.entryList({"*.json"}, QDir::Files).isEmpty())) {
            attempted = true;
            saved = ::rename(QFile::encodeName(editor).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    };
    (void)files.remove("Files/document.txt");
    files.cancelled = {};
    CTEST_CHECK(attempted); CTEST_CHECK(saved);
    bool retained = readIfPresent(destination) == QByteArray("late editor save");
    for (const auto &name : recovery.entryList(QDir::Files))
        retained |= readIfPresent(recovery.filePath(name)) == QByteArray("late editor save");
    CTEST_CHECK_MESSAGE(retained, "the editor save disappeared from both the public path and recovery");
}

// The synchronizer may only remove the exact state it observed. In particular,
// an initially missing name is not permission to delete a newly created file.
void staleAndMissingExpectedStatesAreRejected() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-precondition-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    iiSocietyHelper::Sync::detail::FileState observed;
    CTEST_CHECK(files.state("Files/document.txt", &observed));
    CTEST_CHECK(files.append("Files/editor-save.tmp", 0, "new version"));
    CTEST_CHECK(::rename(QFile::encodeName(fixture.filePath("Files/editor-save.tmp")).constData(),
                         QFile::encodeName(fixture.filePath("Files/document.txt")).constData()) == 0);
    CTEST_CHECK(!files.remove("Files/document.txt", &observed));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("new version"));
    iiSocietyHelper::Sync::detail::FileState missing; missing.kind = "deleted";
    CTEST_CHECK(!files.remove("Files/document.txt", &missing));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("new version"));
}

// A new public file created after the old name is claimed must remain public;
// recovery may not overwrite it when restoring the previous file.
void newFileAfterClaimRemainsPublic() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-new-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append("Files/editor-save.tmp", 0, "new editor file"));
    const auto destination = fixture.filePath("Files/document.txt");
    const auto editor = fixture.filePath("Files/editor-save.tmp");
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    bool attempted = false, saved = false;
    files.cancelled = [&] {
        if (!attempted && !QFile::exists(destination) && !recovery.entryList(QDir::Files).isEmpty()) {
            attempted = true;
            saved = ::rename(QFile::encodeName(editor).constData(), QFile::encodeName(destination).constData()) == 0;
        }
        return false;
    };
    CTEST_CHECK(!files.remove("Files/document.txt"));
    files.cancelled = {};
    CTEST_CHECK(attempted); CTEST_CHECK(saved);
    CTEST_COMPARE(readIfPresent(destination), QByteArray("new editor file"));
    CTEST_CHECK_MESSAGE(files.recoverPendingInstallations(), qPrintable(files.error));
    CTEST_COMPARE(readIfPresent(destination), QByteArray("new editor file"));
    bool originalRetained = false;
    for (const auto &name : recovery.entryList(QDir::Files))
        originalRetained |= readIfPresent(recovery.filePath(name)) == QByteArray("initial");
    CTEST_CHECK(originalRetained);
}

// Editors can keep an old descriptor open and restore the original mtime.
// Equal identity, length and mtime are insufficient evidence of equal bytes.
void sameLengthAndTimeEditIsRestored() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-same-time-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    const auto destination = fixture.filePath("Files/document.txt");
    const auto originalTime = std::filesystem::last_write_time(std::filesystem::path(destination.toStdU16String()));
    QFile editor(destination); CTEST_CHECK(editor.open(QIODevice::ReadWrite));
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
    CTEST_CHECK(!files.remove("Files/document.txt"));
    files.cancelled = {}; editor.close();
    CTEST_CHECK(attempted); CTEST_CHECK(saved);
    CTEST_COMPARE(readIfPresent(destination), QByteArray("changed"));
}

// Child-only fixture: stop after the public name was moved to protected
// recovery. Reopening must restore it before ordinary synchronization runs.
int stopAfterClaim(const QString &root, bool saveFirst) {
    ConfinedFiles files; if (!files.open(root)) return 2;
    const auto destination = root + "/Files/document.txt";
    const auto editor = root + "/Files/editor-save.tmp";
    const QDir pending(root + "/.society-sync/pending-publications");
    const QDir recovery(root + "/.society-sync/recovery");
    bool saved = false;
    files.cancelled = [&] {
        if (saveFirst && !saved && !pending.entryList({"*.json"}, QDir::Files).isEmpty())
            saved = ::rename(QFile::encodeName(editor).constData(), QFile::encodeName(destination).constData()) == 0;
        if ((!saveFirst || saved) && !QFile::exists(destination) && !recovery.entryList(QDir::Files).isEmpty())
            std::_Exit(saveFirst ? 74 : 73);
        return false;
    };
    (void)files.remove("Files/document.txt");
    return 3;
}
void interruptedRemovalRestoresBeforeRetry() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-crash-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    QProcess child; child.start(QCoreApplication::applicationFilePath(), {"--stop-after-claim", fixture.path()});
    CTEST_CHECK(child.waitForStarted(5000)); CTEST_CHECK(child.waitForFinished(15000));
    CTEST_COMPARE(child.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(child.exitCode(), 73);
    ConfinedFiles reopened; CTEST_CHECK(reopened.open(fixture.path()));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("initial"));
    CTEST_CHECK_MESSAGE(reopened.remove("Files/document.txt"), qPrintable(reopened.error));
    CTEST_CHECK(!QFile::exists(fixture.filePath("Files/document.txt")));
}
void interruptedUnexpectedEditBecomesConflict() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-conflict-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.append("Files/document.txt", 0, "initial"));
    CTEST_CHECK(files.append("Files/editor-save.tmp", 0, "first editor save"));
    QProcess child; child.start(QCoreApplication::applicationFilePath(), {"--save-and-stop", fixture.path()});
    CTEST_CHECK(child.waitForStarted(5000)); CTEST_CHECK(child.waitForFinished(15000));
    CTEST_COMPARE(child.exitStatus(), QProcess::NormalExit); CTEST_COMPARE(child.exitCode(), 74);
    CTEST_CHECK(files.append("Files/document.txt", 0, "second editor save"));
    ConfinedFiles reopened; CTEST_CHECK(reopened.open(fixture.path()));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_CHECK_MESSAGE(reopened.recoverPendingInstallations(), qPrintable(reopened.error));
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("second editor save"));
    const QDir publicFiles(fixture.filePath("Files"));
    const auto conflicts = publicFiles.entryList({"document.txt.sync-conflict-*"}, QDir::Files);
    CTEST_COMPARE(conflicts.size(), 1);
    CTEST_COMPARE(readIfPresent(publicFiles.filePath(conflicts.first())), QByteArray("first editor save"));
}
void malformedRemovalRecordDoesNotTouchPublicFiles() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/remove-bad-record-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK(files.open(fixture.path()));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/pending-publications"));
    CTEST_CHECK(files.mkdir(".society-sync/recovery"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "keep"));
    const QString marker = ".society-sync/pending-publications/11111111-1111-4111-8111-111111111111.json";
    CTEST_CHECK(files.append(marker, 0, "{\"format\":\"iiSocietyHelper.ProtectedRemove\",\"schema\":1}"));
    CTEST_CHECK(!files.recoverPendingInstallations());
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("keep"));
    CTEST_CHECK(QFile::exists(fixture.filePath(marker)));
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    if (argc == 3 && QString::fromUtf8(argv[1]) == "--stop-after-claim") return stopAfterClaim(QString::fromUtf8(argv[2]), false);
    if (argc == 3 && QString::fromUtf8(argv[1]) == "--save-and-stop") return stopAfterClaim(QString::fromUtf8(argv[2]), true);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("editorSaveDuringRemovalMustNotBeLost", [] { editorSaveDuringRemovalMustNotBeLost(); });
    runner.run("staleAndMissingExpectedStatesAreRejected", [] { staleAndMissingExpectedStatesAreRejected(); });
    runner.run("newFileAfterClaimRemainsPublic", [] { newFileAfterClaimRemainsPublic(); });
    runner.run("sameLengthAndTimeEditIsRestored", [] { sameLengthAndTimeEditIsRestored(); });
    runner.run("interruptedRemovalRestoresBeforeRetry", [] { interruptedRemovalRestoresBeforeRetry(); });
    runner.run("interruptedUnexpectedEditBecomesConflict", [] { interruptedUnexpectedEditBecomesConflict(); });
    runner.run("malformedRemovalRecordDoesNotTouchPublicFiles", [] { malformedRemovalRecordDoesNotTouchPublicFiles(); });
    return runner.result();
}
