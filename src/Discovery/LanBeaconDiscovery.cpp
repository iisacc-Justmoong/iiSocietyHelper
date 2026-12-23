#include "LanBeaconDiscovery.h"

#include <iiWebServer.h>
#include <QJsonDocument>
#include <QNetworkDatagram>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <utility>

namespace {
constexpr quint16 BeaconPort = 45967;
constexpr qsizetype MaximumPacket = 1400;
const QHostAddress &group() {
    static const QHostAddress address(QStringLiteral("239.255.42.67"));
    return address;
}

// Account cookies, bearer tokens and file names are not accepted here. A
// peer-provided record is untrusted even when its shape is valid.
bool validRecord(const QJsonObject &record) {
    static const QSet<QString> fields{"v", "scope", "id", "name", "kind", "host", "nonce", "epoch", "proof", "autoHost", "primary"};
    static const QRegularExpression token(QStringLiteral("\\A[A-Za-z0-9_.:-]{1,128}\\z"));
    static const QRegularExpression hash(QStringLiteral("\\A[a-f0-9]{64}\\z"));
    static const QRegularExpression controls(QStringLiteral("[\\x00-\\x1f\\x7f]"));
    for (auto it = record.begin(); it != record.end(); ++it)
        if (!fields.contains(it.key()) || !it.value().isString()) return false;
    const auto name = record.value("name").toString();
    const auto primary = record.value("primary").toString();
    if (record.value("v") != "1" || !hash.match(record.value("scope").toString()).hasMatch()
        || !token.match(record.value("id").toString()).hasMatch()
        || !token.match(record.value("nonce").toString()).hasMatch()
        || name.isEmpty() || name.size() > 128 || name.contains(controls)
        || !QStringList{"pc", "phone", "tablet"}.contains(record.value("kind").toString())
        || !QStringList{"0", "1"}.contains(record.value("host").toString())
        || (record.contains("autoHost") && !QStringList{"0", "1"}.contains(record.value("autoHost").toString()))
        || (!primary.isEmpty() && !token.match(primary).hasMatch())
        || QJsonDocument(record).toJson(QJsonDocument::Compact).size() > 1024) return false;
    return true;
}

bool usableAddress(const QHostAddress &address) {
    return address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback()
        && iiWebServer::LanLink::localAddress(address.toString());
}
}

QByteArray LanBeacon::encode() const {
    if (!port || !validRecord(record)) return {};
    const auto bytes = QJsonDocument(QJsonObject{{"protocol", "society-lan-v1"}, {"record", record}, {"port", int(port)}})
                           .toJson(QJsonDocument::Compact);
    return bytes.size() <= MaximumPacket ? bytes : QByteArray{};
}

std::optional<LanBeacon> LanBeacon::decode(const QByteArray &bytes) {
    if (bytes.isEmpty() || bytes.size() > MaximumPacket) return {};
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return {};
    const auto object = document.object();
    if (object.size() != 3 || object.value("protocol") != "society-lan-v1" || !object.value("record").isObject()) return {};
    const auto port = object.value("port").toInt();
    if (port <= 0 || port > 65535 || object.value("port").toDouble() != port) return {};
    LanBeacon result{object.value("record").toObject(), quint16(port)};
    return validRecord(result.record) ? std::optional(result) : std::nullopt;
}

LanBeaconDiscovery::LanBeaconDiscovery(QObject *parent) : DiscoveryService(parent) {
    m_timer.setInterval(4000);
    connect(&m_timer, &QTimer::timeout, this, &LanBeaconDiscovery::announce);
    connect(&m_socket, &QUdpSocket::readyRead, this, &LanBeaconDiscovery::receive);
}

LanBeaconDiscovery::~LanBeaconDiscovery() { stop(); }

void LanBeaconDiscovery::start(const QJsonObject &record, quint16 port) {
    stop();
    m_packet = LanBeacon{record, port}.encode();
    if (m_packet.isEmpty()) return;
    if (!m_socket.bind(QHostAddress::AnyIPv4, BeaconPort, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        m_packet.clear(); return;
    }
    m_identity = record;
    m_socket.setSocketOption(QAbstractSocket::MulticastTtlOption, 1);
    m_socket.setSocketOption(QAbstractSocket::MulticastLoopbackOption, 1);
    announce();
    m_timer.start();
}

void LanBeaconDiscovery::stop() {
    m_timer.stop();
    for (const auto &joined : std::as_const(m_joined)) m_socket.leaveMulticastGroup(group(), joined.first);
    m_joined.clear(); m_socket.close(); m_identity = {}; m_packet.clear();
}

bool LanBeaconDiscovery::listening() const { return m_socket.state() == QAbstractSocket::BoundState; }
bool LanBeaconDiscovery::available() const { return listening() && !m_joined.isEmpty(); }

void LanBeaconDiscovery::announce() {
    if (!listening()) return;
    QHash<int, QPair<QNetworkInterface, QString>> available;
    for (const auto &interface : QNetworkInterface::allInterfaces()) {
        const auto flags = interface.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning)
            || !flags.testFlag(QNetworkInterface::CanMulticast) || flags.testFlag(QNetworkInterface::IsLoopBack)
            || flags.testFlag(QNetworkInterface::IsPointToPoint)) continue;
        QStringList addresses;
        for (const auto &entry : interface.addressEntries()) if (usableAddress(entry.ip())) addresses.append(entry.ip().toString());
        addresses.sort();
        if (!addresses.isEmpty()) available.insert(interface.index(), {interface, addresses.join(',')});
    }
    for (const auto index : m_joined.keys()) {
        if (!available.contains(index) || m_joined.value(index).second != available.value(index).second) {
            m_socket.leaveMulticastGroup(group(), m_joined.take(index).first);
        }
    }
    for (auto it = available.cbegin(); it != available.cend(); ++it) {
        if (!m_joined.contains(it.key()) && m_socket.joinMulticastGroup(group(), it.value().first))
            m_joined.insert(it.key(), it.value());
    }
    for (const auto &joined : std::as_const(m_joined)) {
        m_socket.setMulticastInterface(joined.first);
        m_socket.writeDatagram(m_packet, group(), BeaconPort);
    }
}

void LanBeaconDiscovery::receive() {
    int count = 0;
    while (m_socket.hasPendingDatagrams() && ++count <= 64) {
        if (m_socket.pendingDatagramSize() > MaximumPacket) { m_socket.readDatagram(nullptr, 0); continue; }
        const auto datagram = m_socket.receiveDatagram();
        if (!usableAddress(datagram.senderAddress())) continue;
        const auto beacon = LanBeacon::decode(datagram.data());
        if (!beacon || beacon->record.value("scope") != m_identity.value("scope")
            || beacon->record.value("id") == m_identity.value("id")) continue;
        const auto service = QStringLiteral("lan:") + beacon->record.value("id").toString()
            + '/' + beacon->record.value("nonce").toString();
        const QPointer<LanBeaconDiscovery> self(this);
        emit found(service, beacon->record, datagram.senderAddress(), beacon->port);
        if (!self || !listening()) return;
    }
    if (m_socket.hasPendingDatagrams()) QTimer::singleShot(0, this, &LanBeaconDiscovery::receive);
}
