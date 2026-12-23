#pragma once

#include <iiSocietyHelper/DiscoveryService.h>
#include <QHash>
#include <QNetworkInterface>
#include <QTimer>
#include <QUdpSocket>
#include <optional>

// A beacon is only a discovery hint. NearbyDevices must still verify the
// account proof and the transport must still authenticate and pin its peer.
// The codec has no I/O and accepts only the fields already used by DNS-SD.
struct LanBeacon {
    QJsonObject record;
    quint16 port = 0;

    [[nodiscard]] QByteArray encode() const;
    [[nodiscard]] static std::optional<LanBeacon> decode(const QByteArray &bytes);
};

// Runs on its owner's event-loop thread. The socket and joined interfaces are
// owned by this object; stop() closes them and prevents later announcements.
// Received source addresses, rather than peer-provided routes, become hints.
class LanBeaconDiscovery final : public DiscoveryService {
public:
    explicit LanBeaconDiscovery(QObject *parent = nullptr);
    ~LanBeaconDiscovery() override;

    void start(const QJsonObject &record, quint16 port) override;
    void stop() override;
    [[nodiscard]] bool listening() const;
    // A bound socket alone is insufficient when no LAN multicast group joined.
    [[nodiscard]] bool available() const;

private:
    void announce();
    void receive();

    QUdpSocket m_socket;
    QTimer m_timer;
    QJsonObject m_identity;
    QByteArray m_packet;
    // The address signature detects a network change on a reused interface.
    QHash<int, QPair<QNetworkInterface, QString>> m_joined;
};
