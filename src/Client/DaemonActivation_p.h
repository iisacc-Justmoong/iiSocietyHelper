#pragma once

#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if !defined(__EMSCRIPTEN__) && (defined(__unix__) || defined(__APPLE__))
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if (defined(__APPLE__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char **environ;
#endif
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace iiSocietyHelper::activation {
namespace fs = std::filesystem;

/// Absence permits activation. A failed inspection, link or public endpoint
/// must never grant permission to start a process or to repair another owner.
enum class Endpoint { absent, trusted, unsafe };

#if !defined(__EMSCRIPTEN__) && (defined(__unix__) || defined(__APPLE__))
/// Snapshot the two private local IPC entries. Peer identity is checked
/// independently after connect, even if the path has since been replaced.
inline Endpoint inspect(const fs::path &path) {
    if (!path.is_absolute() || path.native().find('\0') != std::string::npos) return Endpoint::unsafe;
    struct stat entry{};
    if (::lstat(path.parent_path().c_str(), &entry))
        return errno == ENOENT ? Endpoint::absent : Endpoint::unsafe;
    if (!S_ISDIR(entry.st_mode) || entry.st_uid != ::geteuid() || (entry.st_mode & 0077))
        return Endpoint::unsafe;
    if (::lstat(path.c_str(), &entry))
        return errno == ENOENT ? Endpoint::absent : Endpoint::unsafe;
    return S_ISSOCK(entry.st_mode) && entry.st_uid == ::geteuid() && !(entry.st_mode & 0077)
        ? Endpoint::trusted : Endpoint::unsafe;
}
#endif

/// Explicit broker roots are isolated from the installed per-user service.
inline bool defaultBroker() {
    const auto *directory = std::getenv("SOCIETY_LOCAL_BROKER_DIR");
    return !directory || !*directory;
}

/// Use only known installation layouts or a host-selected absolute executable.
/// An invalid override fails closed. Neither PATH nor the current directory
/// participates in discovery. No application or login service is registered.
inline fs::path executable() {
    std::vector<fs::path> paths;
#if defined(_WIN32)
    if (const auto *configured = _wgetenv(L"SOCIETY_DAEMON_EXECUTABLE"); configured && *configured)
        paths.emplace_back(configured);
    else if (const auto *base = _wgetenv(L"ProgramFiles"); base && *base) {
        const auto root = fs::path(base) / "iisacc" / "Society";
        paths = {root / "Society.exe/bin/SocietyDaemon.exe", root / "Daemon.exe/bin/Daemon.exe",
                 root / "SocietyDaemon.exe"};
    }
#else
    if (const auto *configured = std::getenv("SOCIETY_DAEMON_EXECUTABLE"); configured && *configured)
        paths.emplace_back(configured);
    else {
#if defined(__APPLE__) && TARGET_OS_OSX
        const auto *home = std::getenv("HOME");
        for (const auto &base : {home && *home ? fs::path(home) / "Applications" : fs::path{}, fs::path("/Applications")}) {
            if (!base.is_absolute()) continue;
            for (const auto *bundle : {"Society/iisacc Society.app", "Society/Society.app", "iisacc Society.app", "Society.app"})
                paths.push_back(base / bundle / "Contents/MacOS/SocietyDaemon");
        }
#elif defined(__linux__) && !defined(__ANDROID__)
        paths = {"/usr/local/bin/SocietyDaemon", "/usr/bin/SocietyDaemon", "/opt/iisacc/Society/Daemon/bin/Daemon"};
#endif
    }
#endif
    for (const auto &path : paths) {
        std::error_code error;
        if (!path.is_absolute() || !fs::is_regular_file(path, error)) continue;
#if defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
        if (::access(path.c_str(), X_OK)) continue;
#endif
        return path;
    }
    return {};
}

/// Submit one headless launch. The caller still has to establish a verified
/// connection. The service outlives the client and owns its own broker lease.
inline std::expected<void, std::string> start() {
#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))
    const auto path = executable();
    if (path.empty()) return std::unexpected("Cannot locate the installed Society daemon.");
#if defined(_WIN32)
    auto command = L"\"" + path.wstring() + L"\" --sync";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, path.parent_path().c_str(), &startup, &process))
        return std::unexpected("Cannot start the Society daemon.");
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
#else
    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions))
        return std::unexpected("Cannot prepare Society daemon startup.");
    auto program = path.string();
    char option[] = "--license-broker";
    char *arguments[]{program.data(), option, nullptr};
#if defined(__APPLE__)
    auto environment = *_NSGetEnviron();
#else
    auto environment = environ;
#endif
    pid_t child{};
    const bool started = !::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0)
        && !::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0)
        && !::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0)
        && !::posix_spawn(&child, program.c_str(), &actions, nullptr, arguments, environment);
    ::posix_spawn_file_actions_destroy(&actions);
    if (!started) return std::unexpected("Cannot start the Society daemon.");
    // Reap only our child, including a loser of a simultaneous broker claim.
    try {
        std::thread([child] { while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {} }).detach();
    } catch (const std::system_error &) {
        // The launch already succeeded. Do not retry it or terminate the service.
    }
#endif
    return {};
#else
    return std::unexpected("Society daemon startup is unsupported on this platform.");
#endif
}
}
