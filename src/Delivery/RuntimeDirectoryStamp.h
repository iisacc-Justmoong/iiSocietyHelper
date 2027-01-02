#pragma once

#include <QtGlobal>
#ifdef Q_OS_MACOS
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <SharedStorage.h>
#include <cerrno>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

namespace iiSocietyHelper {

// An empty result always requires full validation. This observation is not
// an authorization to open storage, acquire a lease or accept new data.
// Only cache ordinary local package layouts. These stamps are compared
// within one connection/worker, never persisted or shared across threads.
[[nodiscard]] inline QByteArray runtimeDirectoryStamp(const QString &path)
{
    if (!QDir::isAbsolutePath(path) || path.startsWith("//") || QDir::cleanPath(path) != path) return {};
    const auto boundary = path.indexOf(QStringLiteral("/.society-runtime/"));
    if (boundary < 1) return {};
    const auto package = path.left(boundary);
    if (!package.endsWith(QStringLiteral(".societycontainer"), Qt::CaseInsensitive)) return {};
    const auto root = QFile::encodeName(package);
    struct statfs volume{};
    if (::statfs(root.constData(), &volume) || !(volume.f_flags & MNT_LOCAL)) return {};

    QByteArray stamp;
    const auto append = [&stamp](const auto &v) {
        stamp.append(reinterpret_cast<const char *>(&v), sizeof v);
    };
    append(volume.f_fsid);
    append(volume.f_flags);
    const auto record = [&](const QByteArray &name, bool manifest, bool trackChanges) {
        struct stat st{};
        if (::lstat(name.constData(), &st) || (manifest ? !S_ISREG(st.st_mode) : !S_ISDIR(st.st_mode))) return false;
        append(st.st_dev); append(st.st_ino); append(st.st_gen);
        append(st.st_mode); append(st.st_uid); append(st.st_gid); append(st.st_flags);
        if (trackChanges) {
            append(st.st_ctimespec); append(st.st_mtimespec); append(st.st_size);
        }
        return true;
    };
    const auto manifest = root + "/.society-drive.json";
    if (!record(manifest, true, true) || ::access(manifest.constData(), R_OK)) return {};
    for (const auto section : iiSocietyContainer::allStoreSections())
        if (!record(root + '/' + QFile::encodeName(iiSocietyContainer::storeSectionName(section)), false, false)) return {};

    // The presence file is atomically replaced each second. Ignore directory
    // timestamps below the package, but always reject nested manifests.
    auto current = QFile::encodeName(path);
    for (;;) {
        const bool runtime = current.size() > root.size();
        if (!record(current, false, !runtime)) return {};
        if (runtime) {
            struct stat nested{};
            if (::lstat((current + "/.society-drive.json").constData(), &nested) == 0 || errno != ENOENT) return {};
        }
        if (current == "/") break;
        current.truncate(qMax<qsizetype>(1, current.lastIndexOf('/')));
    }
    return stamp;
}

} // namespace iiSocietyHelper
#endif
