#pragma once
#include "iiSocietyHelper.h"

namespace iiSocietyHelper::detail {
/// Both views belong to one validated drive selection. Workers and prepared
/// transfers hold values only, with no writable binding or QObject references.
struct MirrorSnapshot {
    ContainerTree tree;
    QVariantList aliases;
    QString error;
    bool available = false;
};

// Keep the historical global file-list limit. Bound each section separately
// so a large model library cannot evict a Files document.
inline constexpr qsizetype entryLimit = 25000;
/// Shared selection policy for the flat Alias projection.
bool listed(iiSocietyContainer::StoreSection section, const QString &relative, bool remote);
/// Provider control components are private at every directory depth.
bool providerControl(const QString &relative);
/// Construct resident or catalog metadata without loading the asset body.
QVariantMap fileAlias(const iiSocietyContainer::SharedStorage &storage,
                      iiSocietyContainer::StoreSection section, const QString &sectionKey,
                      const QString &relativePath, const QString &native, const QJsonObject &object = {});
/// Read one native selection. The calling owner handles exceptions and epochs.
MirrorSnapshot scanMirror(const std::optional<iiSocietyContainer::SharedStorage> &storage);
} // namespace iiSocietyHelper::detail
