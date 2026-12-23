#pragma once

#include "DnsSdFunctions.h"
#include <functional>

class DiscoveryService;
class QObject;

// The caller owns the returned QObject through parent, or explicitly when
// parent is null. The loader is invoked again after an unavailable result so
// a subsequently installed Bonjour runtime can become available on retry.
using DnsSdLoader = std::function<DnsSdFunctions()>;
[[nodiscard]] DiscoveryService *createDnsSdDiscovery(DnsSdLoader loader, QObject *parent);
