#pragma once

#include <iiSocietyHelper/DiscoveryService.h>
#include <iiSocietyHelper/Sync/BleDiscovery.h>
#include "LanBeaconDiscovery.h"
#include <QTimer>

// Combines independent discovery hints without changing the account or TLS
// authorization contract. An injected network backend must outlive this object;
// otherwise the internally created backend is owned by this QObject.
class HybridDiscoveryService final : public DiscoveryService {
public:
    explicit HybridDiscoveryService(DiscoveryService *network = nullptr, QObject *parent = nullptr);
    void start(const QJsonObject &record, quint16 port) override;
    void stop() override;

private:
    DiscoveryService *m_network;
    iiSocietyHelper::Sync::BleDiscovery m_bluetooth;
#if !defined(Q_OS_IOS) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WASM)
    LanBeaconDiscovery m_beacon;
    QTimer m_networkRetry;
    QJsonObject m_identity;
    quint16 m_invitationPort = 0;
#endif
};
