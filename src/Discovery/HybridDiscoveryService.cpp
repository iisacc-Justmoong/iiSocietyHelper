#include "HybridDiscoveryService.h"

HybridDiscoveryService::HybridDiscoveryService(DiscoveryService *network, QObject *parent)
    : DiscoveryService(parent), m_network(network ? network : createNetwork(this)) {
    connect(m_network, &DiscoveryService::found, this, &DiscoveryService::found);
    connect(m_network, &DiscoveryService::lost, this, &DiscoveryService::lost);
#if !defined(Q_OS_IOS) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WASM)
    connect(&m_beacon, &DiscoveryService::found, this, &DiscoveryService::found);
    m_networkRetry.setSingleShot(true);
    connect(&m_networkRetry, &QTimer::timeout, this, [this] {
        if (m_invitationPort) m_network->start(m_identity, m_invitationPort);
    });
    connect(m_network, &DiscoveryService::failed, this, [this](const QString &message) {
        if (!m_invitationPort) return;
        // Retry Bonjour independently so its failure cannot repeatedly tear
        // down a working multicast or Bluetooth discovery path.
        if (m_beacon.available()) { if (!m_networkRetry.isActive()) m_networkRetry.start(5000); }
        else emit failed(message);
    });
#else
    connect(m_network, &DiscoveryService::failed, this, &DiscoveryService::failed);
#endif
    connect(&m_bluetooth, &iiSocietyHelper::Sync::BleDiscovery::found, this, &DiscoveryService::found);
}

void HybridDiscoveryService::start(const QJsonObject &record, quint16 port) {
#if !defined(Q_OS_IOS) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WASM)
    m_networkRetry.stop(); m_identity = record; m_invitationPort = port; m_beacon.start(record, port);
#endif
    m_network->start(record, port); m_bluetooth.start(record, port);
}

void HybridDiscoveryService::stop() {
#if !defined(Q_OS_IOS) && !defined(Q_OS_ANDROID) && !defined(Q_OS_WASM)
    m_invitationPort = 0; m_identity = {}; m_networkRetry.stop(); m_beacon.stop();
#endif
    m_bluetooth.stop(); m_network->stop();
}
