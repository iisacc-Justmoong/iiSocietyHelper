#include "../TestWorkspace.h"
#include "WatchPaths.h"
#include "IdleSchedule_p.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <chrono>

namespace fs = std::filesystem;
static void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}
int main() {
    const auto root = society_test::rootPath(fs::path(SYNC_TEST_DIRECTORY)) / ("watch-paths-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); } } cleanup{root};
    try {
        using iiSocietyHelper::Sync::detail::desktopPollDelay;
        using iiSocietyHelper::Sync::detail::watchDiscoveryDue;
        require(desktopPollDelay(1000, true, false, true) == 2000, "unchanged desktop");
        require(desktopPollDelay(2000, true, false, true) == 4000, "repeated unchanged desktop");
        require(desktopPollDelay(4000, true, false, true) == 4000, "bounded recovery after a lost event");
        require(desktopPollDelay(4000, false, false, true) == 1000, "new data, errors or incomplete work");
        require(desktopPollDelay(4000, true, true, true) == 1000, "pending edit wins over an empty result");
        require(desktopPollDelay(4000, true, false, false) == 1000, "missing or rejected watches require active polling");
        require(watchDiscoveryDue(false, -1), "first discovery");
        require(!watchDiscoveryDue(false, 29999), "do not walk an unchanged tree for each remote reply");
        require(watchDiscoveryDue(false, 30000), "event loss recovery");
        require(watchDiscoveryDue(true, 1), "edit or new container");
        fs::create_directories(root / "visible");
        fs::create_directories(root / ".society-private");
        fs::create_directories(root / ".iiwebserver-private");
        fs::create_directories(root / ".iisacc-file-provider");
        std::ofstream(root / ".iisacc-file-provider" / "catalog.sqlite3-wal") << "private database";
        std::ofstream(root / ".iisacc-temporary.lock");
        std::ofstream(root / "visible" / "file.iisacc-preview") << "derived preview";
        std::ofstream(root / "visible" / "file.iisacc.json") << "user annotation";
        std::ofstream(root / "visible" / "file") << "payload";
        std::ofstream(root / ".society-private" / "secret") << "internal";
        std::ofstream(root / ".hidden") << "visible hidden file";
#ifdef _WIN32
        require(CreateSymbolicLinkW((root / "link").c_str(), (root / "visible").c_str(),
            SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE), "native directory symlink");
#else
        fs::create_directory_symlink(root / "visible", root / "link");
#endif
        const auto all = iiSocietyHelper::Sync::detail::collectWatchPaths({root}, 64, [] { return false; });
        require(!all.cancelled && all.paths.size() == 5, "exclude internal/provider state and previews, retain user annotations and hidden files");
        for (const auto &path : all.paths) require(!iiSocietyHelper::Sync::detail::providerIndexControlName(path), "private provider WAL files never trigger synchronization feedback");
        for (int i = 0; i < 100; ++i) fs::create_directory(root / ("directory-" + std::to_string(i)));
        const auto bounded = iiSocietyHelper::Sync::detail::collectWatchPaths({root}, 3, [] { return false; });
        require(bounded.paths.size() == 3 && bounded.visitedEntries <= 24, "stop enumeration at bounded work budget");
        require(iiSocietyHelper::Sync::detail::collectWatchPaths({root}, 0, [] { return false; }).paths.empty(), "zero budget");
        const auto cancelled = iiSocietyHelper::Sync::detail::collectWatchPaths({root}, 64, [] { return true; });
        require(cancelled.cancelled && cancelled.paths.empty() && cancelled.visitedEntries == 0, "cancel before filesystem access");
        unsigned checks = 0;
        const auto interrupted = iiSocietyHelper::Sync::detail::collectWatchPaths({root}, 64, [&] { return ++checks >= 5; });
        require(interrupted.cancelled && interrupted.visitedEntries < 10, "check cancellation during a directory");
        const auto symlink = iiSocietyHelper::Sync::detail::collectWatchPaths({root / "link"}, 64, [] { return false; });
        require(symlink.paths.empty(), "do not follow a symlink root");
        const auto sections = iiSocietyHelper::Sync::detail::collectWatchPaths({root, root / "visible"}, 2, [] { return false; });
        require(sections.paths.size() == 2 && sections.visitedEntries == 0, "prioritize section roots over descendants");
        fs::create_directory(root / "excluded-only");
        for (int i = 0; i < 20; ++i) std::ofstream(root / "excluded-only" / (".society-" + std::to_string(i))) << "internal";
        const auto excluded = iiSocietyHelper::Sync::detail::collectWatchPaths({root / "excluded-only"}, 2, [] { return false; });
        require(excluded.paths.size() == 1 && excluded.visitedEntries == 16, "bound inspection even when no entries are eligible");
#ifdef _WIN32
        require(RemoveDirectoryW((root / "link").c_str()), "remove native directory symlink");
#endif
        std::cout << "bounded watch traversal contracts passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n'; return 1;
    }
}
