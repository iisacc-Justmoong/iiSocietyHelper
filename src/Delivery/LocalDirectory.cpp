#include "LocalDirectory.h"
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QStorageInfo>
#include <SharedStorage.h>

namespace iiSocietyHelper::local {
bool validateDirectory(const QString &path, QString *error) {
    const auto fail = [error](const QString &message) { if (error) *error = message; return false; };
    if (!QDir::isAbsolutePath(path) || path.startsWith("//") || path.startsWith("\\\\"))
        return fail(QStringLiteral("Society Helper needs a directory on this device."));
    const auto clean = QDir::cleanPath(path);
    QString existing = clean;
    while (!QFileInfo::exists(existing) && !QDir(existing).isRoot()) existing = QFileInfo(existing).absolutePath();
    const auto canonical = QFileInfo(existing).canonicalFilePath();
    QSet<QString> visited;
    for (const auto &start : {clean, canonical}) {
        if (start.isEmpty()) continue;
        QDir ancestor(start);
        do {
            // Both lexical and canonical ancestors must be inspected, but
            // their shared suffix needs to be validated only once per call.
            const auto directory = ancestor.absolutePath();
            if (visited.contains(directory)) break;
            visited.insert(directory);
            const QFileInfo manifest(ancestor.filePath(".society-drive.json"));
            if (manifest.exists() || manifest.isSymLink()) {
                const auto storage = iiSocietyContainer::SharedStorage::open(directory, nullptr, true);
                // Derive the candidate base without a second full drive scan;
                // runtimePath below still checks identity and every component.
                const auto runtime = storage ? QDir(storage->drive().rootPath()).filePath(".society-runtime") : QString();
                const auto relative = runtime.isEmpty() ? QString() : QDir(runtime).relativeFilePath(clean);
                if (!storage || runtime.isEmpty() || storage->runtimePath(relative == "." ? QString() : relative) != clean)
                    return fail(QStringLiteral("Local Helper presence and messages require the Society container's private runtime directory."));
            }
        } while (ancestor.cdUp());
    }
    const auto type = QStorageInfo(existing).fileSystemType().toLower();
    for (const auto *remote : {"nfs", "smb", "cifs", "afp", "sshfs", "webdav", "9p"})
        if (type.contains(remote))
            return fail(QStringLiteral("Society Helper does not transport messages through a network filesystem. Use iiSocietyHelper::Sync between devices."));
    return true;
}
}
