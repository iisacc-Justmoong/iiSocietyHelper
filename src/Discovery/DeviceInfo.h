#pragma once
#include <iiSocietyHelper/Export.h>
#include <QVariantMap>

// Adds Society's app identity and native mobile identity/form factor while
// preserving the caller's application version; an absent version is unknown.
IISOCIETYHELPER_EXPORT QVariantMap societyAccountDevice(QVariantMap detected);
