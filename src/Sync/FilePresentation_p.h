#pragma once
#include "NativeControlPaths_p.h"
#include <iiFileProviderPresentation.h>
#include <QString>
#include <QJsonDocument>
#include <QJsonObject>

namespace iiSocietyHelper::Sync::detail {
inline constexpr qsizetype maximumPublicSyncPathUnits = 3500;
// Ordinary entries must fit before their optional classification suffix is
// appended. This also bounds newly created legacy Files paths.
inline bool publicSyncOrdinaryPathLength(const QString &path) {
    return path.size() <= maximumPublicSyncPathUnits;
}
// Public file names may occupy the native 255-byte component limit. A
// classification-named document may extend an otherwise valid asset path by
// the fixed suffix. The suffix alone never establishes metadata ownership.
inline bool publicSyncPathLength(const QString &path) {
    constexpr qsizetype companionSuffix = 12;
    return publicSyncOrdinaryPathLength(path) || (path.size() <= maximumPublicSyncPathUnits + companionSuffix
        && path.endsWith(QLatin1String(".iisacc.json"), Qt::CaseInsensitive));
}
inline bool publicSyncComponentLength(const QString &name) { return name.toUtf8().size() <= 255; }
inline bool transientPreview(const QString &path) {
    const auto name=path.sliced(path.lastIndexOf('/')+1);
    return name.startsWith('.') && name.endsWith(".tmp",Qt::CaseInsensitive)
        && transientPreviewName(name.toUtf8().toStdString());
}
inline bool indexControlName(const QString &name) {
    return providerIndexControlName(std::filesystem::path(name.toStdU16String()));
}
// Historical journal rows can contain paths excluded by today's scanner.
// Keep this component-wise check aligned with that scanner on all platforms.
inline bool indexControlPath(const QString &path) {
    for (const auto &part : path.split('/')) if (indexControlName(part)) return true;
    return false;
}
inline bool ownedPresentation(const QByteArray &bytes) {
    if(bytes.size() > qsizetype(iiFileProvider::native::Presentation::maximumDocumentBytes)) return false;
    const auto value = QJsonDocument::fromJson(bytes).object();
    return value.value("format") == "iiFileProvider.Presentation" && value.value("schema").toInt() == 1;
}
inline bool providerControlPath(const QString &path) {
    for (const auto &part : path.split('/'))
        if (iiFileProvider::native::Presentation::isControlFile(std::filesystem::path(part.toStdU16String()))) return true;
    return false;
}
}
