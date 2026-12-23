#include "../TestWorkspace.h"
#include "../CTestSupport.h"
#include "ConfinedFiles.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <qt_windows.h>

using iiSocietyHelper::Sync::detail::ConfinedFiles;

namespace {
QByteArray readIfPresent(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// A normal removal must retain the selected bytes behind a usable record.
void ordinaryRemovalRetainsItsRecordedBytes() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/win-removal-record-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK_MESSAGE(files.open(fixture.path()), qPrintable(files.error));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.append("Files/document.txt", 0, "original"));
    CTEST_CHECK_MESSAGE(files.remove("Files/document.txt"), qPrintable(files.error));
    CTEST_CHECK(!QFile::exists(fixture.filePath("Files/document.txt")));
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    const auto names = recovery.entryList({"*.json"}, QDir::Files); CTEST_COMPARE(names.size(), 1);
    const auto record = QJsonDocument::fromJson(readIfPresent(recovery.filePath(names.first()))).object();
    CTEST_COMPARE(record.value("path").toString(), QStringLiteral("Files/document.txt"));
    CTEST_COMPARE(readIfPresent(fixture.filePath(record.value("backup").toString())), QByteArray("original"));
}

// Failure to write recovery metadata after the link was created is not
// permission to delete the original public file.
void recoveryRecordFailureLeavesOriginalPublic() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/win-removal-record-failure-XXXXXX"));
    ConfinedFiles files; CTEST_CHECK_MESSAGE(files.open(fixture.path()), qPrintable(files.error));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/recovery"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "original"));
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    bool cancelled = false;
    files.cancelled = [&] {
        if (!recovery.entryList(QDir::Files).isEmpty()) { cancelled = true; return true; }
        return false;
    };
    CTEST_CHECK(!files.remove("Files/document.txt"));
    files.cancelled = {};
    CTEST_CHECK(cancelled);
    CTEST_COMPARE(readIfPresent(fixture.filePath("Files/document.txt")), QByteArray("original"));
}

// Contract: deleting an opened file must retain that file, not merely whatever
// happens to occupy the same name when recovery is written. This injects a
// replacement in a disposable NTFS test directory after the delete handle is
// open and before the recovery operation starts.
void recoveryFollowsTheOpenedFileWhenItsNameChanges() {
    QTemporaryDir fixture(society_test::root(QString::fromUtf8(SYNC_TEST_DIRECTORY))
                          + QStringLiteral("/win-pinned-recovery-XXXXXX"));
    CTEST_CHECK(fixture.isValid());
    ConfinedFiles files; CTEST_CHECK_MESSAGE(files.open(fixture.path()), qPrintable(files.error));
    CTEST_CHECK(files.mkdir("Files")); CTEST_CHECK(files.mkdir(".society-sync/recovery"));
    CTEST_CHECK(files.append("Files/document.txt", 0, "original"));
    CTEST_CHECK(files.append("Files/editor-save.tmp", 0, "new editor save"));
    const auto original = QDir::toNativeSeparators(fixture.filePath("Files/document.txt"));
    const auto moved = QDir::toNativeSeparators(fixture.filePath("Files/editor-old.tmp"));
    const auto editor = QDir::toNativeSeparators(fixture.filePath("Files/editor-save.tmp"));
    int calls = 0; bool attempted = false, renamed = false, saved = false;
    files.cancelled = [&] {
        if (++calls == 2) {
            attempted = true;
            renamed = MoveFileExW(reinterpret_cast<LPCWSTR>(original.utf16()), reinterpret_cast<LPCWSTR>(moved.utf16()), 0);
            if (renamed)
                saved = MoveFileExW(reinterpret_cast<LPCWSTR>(editor.utf16()), reinterpret_cast<LPCWSTR>(original.utf16()), 0);
        }
        return false;
    };
    (void)files.remove("Files/document.txt");
    files.cancelled = {};
    CTEST_CHECK_MESSAGE(attempted && renamed && saved, "could not arrange the opened-file rename on this filesystem");
    bool retainedOriginal = readIfPresent(original) == QByteArray("original") || readIfPresent(moved) == QByteArray("original");
    bool retainedEdit = readIfPresent(original) == QByteArray("new editor save") || readIfPresent(editor) == QByteArray("new editor save");
    const QDir recovery(fixture.filePath(".society-sync/recovery"));
    for (const auto &name : recovery.entryList({"*.json"}, QDir::Files)) {
        const auto record = QJsonDocument::fromJson(readIfPresent(recovery.filePath(name))).object();
        const auto data = readIfPresent(fixture.filePath(record.value("backup").toString()));
        retainedOriginal |= data == QByteArray("original");
        retainedEdit |= data == QByteArray("new editor save");
    }
    CTEST_CHECK_MESSAGE(retainedOriginal, "the opened original was not retained at a public or recorded recovery path");
    CTEST_CHECK_MESSAGE(retainedEdit, "the independently saved file was not retained at a public or recorded recovery path");
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("ordinaryRemovalRetainsItsRecordedBytes", [] { ordinaryRemovalRetainsItsRecordedBytes(); });
    runner.run("recoveryRecordFailureLeavesOriginalPublic", [] { recoveryRecordFailureLeavesOriginalPublic(); });
    runner.run("recoveryFollowsTheOpenedFileWhenItsNameChanges", [] { recoveryFollowsTheOpenedFileWhenItsNameChanges(); });
    return runner.result();
}
