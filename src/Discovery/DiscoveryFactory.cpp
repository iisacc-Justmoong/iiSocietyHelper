#include "HybridDiscoveryService.h"

DiscoveryService *DiscoveryService::create(QObject *parent) {
    return new HybridDiscoveryService(nullptr, parent);
}
