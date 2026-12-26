#include "CTestSupport.h"
#include "QtEventWait.h"
#include "TestWorkspace.h"
#include "iiSocietyHelper.h"
#include <QCoreApplication>
#include <QTemporaryDir>
#include <future>
#include <memory>
#include <stdexcept>

using namespace iiSocietyHelper;

// No configured drive is discovered. Two requests arrive before the first
// response, so delivery must progress through both failure notifications.
static void failedMirrorAllowsPendingRefresh()
{
    FileSystem files(FileSystem::Initialization::Deferred);
    int completed = 0;
    QObject::connect(&files, &FileSystem::errorChanged, &files, [] { throw 61; });
    QObject::connect(&files, &FileSystem::synchronizationFinished, &files, [&](bool success) {
        if (!success) ++completed;
        throw std::runtime_error("subscriber closed");
    });
    files.requestSynchronization();
    files.requestSynchronization();
    CTEST_WAIT_COMPARE(completed, 2);
    CTEST_CHECK(!files.errorString().isEmpty());
    CTEST_CHECK(files.callbackFailureCount() >= 3);
}

// Closing the process-wide admission barrier is irreversible, so this case
// runs last in its own test process. No real storage has been selected.
static void shutdownRejectionReleasesTheRequest()
{
    std::async(std::launch::async, [] { FileSystem::quiesceBackgroundWork(); }).get();
    FileSystem late(FileSystem::Initialization::Deferred);
    int rejected = 0;
    QObject::connect(&late, &FileSystem::synchronizationFinished, &late, [&](bool ok) {
        if (!ok) ++rejected;
    });
    late.requestSynchronization();
    CTEST_WAIT_COMPARE(rejected, 1);
    late.requestSynchronization();
    CTEST_WAIT_COMPARE(rejected, 2);
}

// The failed start is followed by an accepted start and a failed shutdown
// hook. All I/O is limited to this fixture and every phase completes once.
static void failingObserverStillReceivesTerminalEvents()
{
    QTemporaryDir directory(society_test::root(QString::fromUtf8(HELPER_TEST_DIRECTORY)) + "/event-owner-XXXXXX");
    CTEST_CHECK(directory.isValid());
    Helper helper(FileSystem::Initialization::Deferred);
    int rejected = 0, accepted = 0, stopped = 0;
    QObject::connect(&helper, &Helper::errorChanged, &helper, [] { throw 62; });
    QObject::connect(&helper, &Helper::lifecycleChanged, &helper, [] { throw 63; });
    QObject::connect(&helper, &Helper::runningChanged, &helper, [] { throw 64; });
    QObject::connect(&helper, &Helper::dataQueued, &helper, [] { throw 65; });
    QObject::connect(&helper, &Helper::startFinished, &helper, [&](bool ok) {
        if (ok) ++accepted; else ++rejected;
        throw 66;
    });
    QObject::connect(&helper, &Helper::stopFinished, &helper, [&] { ++stopped; throw 67; });
    const ApplicationInfo app{"com.iisacc.events", "Local fixture", "1"};
    const ObservationOptions options{directory.path(), 100, 5000};
    HelperLifecycleHooks failStart;
    failStart.beforeStartIo = [] { throw 68; };
    CTEST_CHECK(helper.startAsync(app, options, std::move(failStart)));
    CTEST_WAIT_COMPARE(rejected, 1);
    CTEST_CHECK(!helper.isStarting() && !helper.isRunning());
    HelperLifecycleHooks failStop;
    failStop.beforeStopIo = [] { throw std::runtime_error("fixture stop"); };
    CTEST_CHECK(helper.startAsync(app, options, std::move(failStop)));
    CTEST_WAIT_COMPARE_TIMEOUT(accepted, 1, 15000);
    CTEST_CHECK(helper.isRunning());
    CTEST_CHECK(helper.stopAsync());
    CTEST_WAIT_COMPARE_TIMEOUT(stopped, 1, 15000);
    CTEST_CHECK(!helper.isStopping() && !helper.isRunning());
    CTEST_CHECK(helper.errorString().contains("fixture stop"));
    CTEST_CHECK(rejected == 1 && accepted == 1);
    CTEST_CHECK(helper.callbackFailureCount() >= 8);
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner tests;
    tests.run("failingObserverStillReceivesTerminalEvents", failingObserverStillReceivesTerminalEvents);
    tests.run("failedMirrorAllowsPendingRefresh", failedMirrorAllowsPendingRefresh);
    tests.run("shutdownRejectionReleasesTheRequest", shutdownRejectionReleasesTheRequest);
    return tests.result();
}
