#if defined(_WIN32)
// Bonjour's socket type is a Winsock SOCKET. Include it before any header
// that might otherwise introduce the older Winsock declarations.
#include <winsock2.h>
#endif
#include "../Core/Diagnostic.h"
#include <iiSocietyHelper/DiscoveryService.h>
#include <iiWebServer.h>
#include "DnsSdDiscoveryService.h"
#include <QHostInfo>
#include <QPointer>
#include <QSocketNotifier>
#include <QTimer>
#include <QtEndian>
#include <QDebug>
#ifdef Q_OS_DARWIN
#include <netinet/in.h>
#endif

namespace {
constexpr char serviceType[] = "_society-pair._udp";
void trace(const QString &message) {
    if (qEnvironmentVariableIntValue("SOCIETY_DISCOVERY_TRACE") == 1)
        (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] { qInfo().noquote() << "Society DNS-SD:" << message; });
}
class DnsSdService final : public DiscoveryService {
    struct Operation : QObject {
        DNSServiceRef ref = nullptr;
        QSocketNotifier *notifier = nullptr;
        QPointer<DnsSdService> owner;
        std::shared_ptr<const DnsSdFunctions> functions;
        QString key;
        QJsonObject record;
        quint16 port = 0;
        quint64 generation = 0;
        bool processing = false, retired = false;
        explicit Operation(DnsSdService *service, std::shared_ptr<const DnsSdFunctions> api, quint64 current)
            : QObject(service), owner(service), functions(std::move(api)), generation(current) {}
        ~Operation() override { if (ref) functions->deallocate(ref); }
    };
    struct Service { QByteArray name, type, domain; uint32_t interfaceIndex; QPointer<Operation> resolving; };
    QHash<QString, Service> services;
    QList<Operation *> operations;
    QTimer refresh;
    QJsonObject identity;
    DnsSdLoader loader;
    std::shared_ptr<const DnsSdFunctions> functions;
    quint64 generation = 0;
    Operation *make() { auto *op = new Operation(this, functions, generation); operations.append(op); return op; }
    // Native callbacks can outlive a stop/restart while DNSServiceProcessResult
    // is still unwinding. They must not publish into the replacement session.
    static DnsSdService *live(Operation *op) {
        auto *service = op->owner.data();
        return service && !op->retired && op->generation == service->generation ? service : nullptr;
    }
    void retire(Operation *op) {
        if (op->retired) return;
        op->retired = true;
        if (op->notifier) op->notifier->setEnabled(false);
        operations.removeAll(op);
        // A direct observer can stop or destroy the owner from a DNS callback.
        // Retain the context, native ref and DLL until the native call returns.
        if (!op->processing) op->deleteLater();
    }
    void error(DNSServiceErrorType code) {
#ifdef Q_OS_DARWIN
        // The local-network policy error is an Apple DNS-SD extension;
        // Avahi's compatible API does not declare this value.
        const auto message = code == kDNSServiceErr_PolicyDenied
            ? tr("Allow Society to access the local network in system settings.")
            : tr("Local device discovery is unavailable (%1). Retrying…").arg(code);
#else
        const auto message = tr("Local device discovery is unavailable (%1). Retrying…").arg(code);
#endif
        const auto current = generation;
        QTimer::singleShot(0, this, [this, message, current] { if (generation == current) emit failed(message); });
    }
    bool watch(Operation *op, DNSServiceErrorType code) {
        if (code != kDNSServiceErr_NoError) { error(code); retire(op); return false; }
        const auto fd = op->functions->socket(op->ref);
        // DNS-SD returns -1 on failure. On Windows its socket type can be
        // unsigned, so a signed less-than-zero check does not detect it.
        if (fd == static_cast<decltype(fd)>(-1)) { error(kDNSServiceErr_Unknown); retire(op); return false; }
        op->notifier = new QSocketNotifier(fd, QSocketNotifier::Read, op);
        connect(op->notifier, &QSocketNotifier::activated, this, [this, op] {
            const QPointer<DnsSdService> service(this);
            op->processing = true;
            op->notifier->setEnabled(false);
            // The owner may be destroyed by a synchronous found/lost observer.
            // Detach only for the native call; retire() marks it without
            // destroying its callback context or deallocating its DNS ref.
            op->setParent(nullptr);
            const auto result = op->functions->process(op->ref);
            op->processing = false;
            if (service) op->setParent(service.data());
            if (!service || op->retired || op->generation != service->generation) {
                op->deleteLater(); return;
            }
            if (result != kDNSServiceErr_NoError) { service->error(result); service->retire(op); }
            else op->notifier->setEnabled(true);
        });
        return true;
    }
    void resolve(const QString &key) {
        if (!services.contains(key) || services.value(key).resolving) return;
        auto &service = services[key]; auto *op = make(); op->key = key; service.resolving = op;
        const auto result = op->functions->resolve(&op->ref, 0, service.interfaceIndex, service.name.constData(), service.type.constData(),
            service.domain.constData(), [](DNSServiceRef, DNSServiceFlags, uint32_t interfaceIndex, DNSServiceErrorType code,
                                         const char *, const char *hostname, uint16_t port, uint16_t length,
                                         const unsigned char *txt, void *context) {
                auto *operation = static_cast<Operation *>(context); auto *self = live(operation);
                if (!self) return;
                const auto key = operation->key; const auto current = self->generation;
                trace(QStringLiteral("resolve result %1, TXT bytes %2").arg(code).arg(length));
                if (code == kDNSServiceErr_NoError && length <= 1024) {
                    QJsonObject record;
                    for (const auto *field : {"v", "scope", "id", "name", "kind", "host", "nonce", "epoch", "proof", "autoHost", "primary"}) {
                        uint8_t size = 0; const auto *value = operation->functions->txtValue(length, txt, field, &size);
                        if (value) record.insert(field, QString::fromUtf8(static_cast<const char *>(value), size));
                    }
                    const auto host = QString::fromUtf8(hostname);
                    trace(QStringLiteral("same account scope %1, local hostname %2").arg(record.value("scope") == self->identity.value("scope")).arg(host.endsWith(".local.", Qt::CaseInsensitive)));
                    if (record.value("scope") == self->identity.value("scope") && record.value("id") != self->identity.value("id")
                        && host.endsWith(".local.", Qt::CaseInsensitive) && host.size() <= 255) {
#if defined(Q_OS_DARWIN) || defined(Q_OS_WIN)
                        auto *addressOp = self->make(); addressOp->key = key; addressOp->record = record; addressOp->port = qFromBigEndian(port);
                        if (self->services.contains(key)) self->services[key].resolving = addressOp;
                        const auto result = addressOp->functions->addressInfo(&addressOp->ref, 0, interfaceIndex, kDNSServiceProtocol_IPv4, hostname,
                            [](DNSServiceRef, DNSServiceFlags flags, uint32_t, DNSServiceErrorType error, const char *,
                               const struct sockaddr *address, uint32_t, void *context) {
                                auto *op = static_cast<Operation *>(context); auto *owner = live(op);
                                if (!owner) return;
                                trace(QStringLiteral("IPv4 result %1").arg(error));
                                if (!error && (flags & kDNSServiceFlagsAdd) && address && address->sa_family == AF_INET) {
                                    const auto *ipv4 = reinterpret_cast<const sockaddr_in *>(address);
                                    const QHostAddress ip(qFromBigEndian(ipv4->sin_addr.s_addr));
                                    if (owner->services.contains(op->key) && iiWebServer::LanLink::localAddress(ip.toString()) && !ip.isLoopback())
                                        emit owner->found(op->key, op->record, ip, op->port);
                                }
                                if (!live(op)) return;
                                // Keep the bounded query alive: additional A
                                // records can arrive in a later DNS batch.
                                if (error) {
                                    if (owner->services.contains(op->key) && owner->services[op->key].resolving == op) owner->services[op->key].resolving = nullptr;
                                    owner->retire(op);
                                }
                            }, addressOp);
                        if (self->watch(addressOp, result)) QTimer::singleShot(8000, addressOp, [addressOp] {
                            auto *self = live(addressOp); if (!self) return;
                            if (self->services.contains(addressOp->key) && self->services[addressOp->key].resolving == addressOp)
                                self->services[addressOp->key].resolving = nullptr;
                            self->retire(addressOp);
                        });
#else
                        QHostInfo::lookupHost(host, self, [self, current, key, record, port](const QHostInfo &info) {
                            trace(QStringLiteral("address result %1, addresses %2").arg(info.error()).arg(info.addresses().size()));
                            if (current != self->generation || !self->services.contains(key)) return;
                            const QPointer<DnsSdService> alive(self);
                            for (const auto &address : info.addresses()) {
                                if (iiWebServer::LanLink::localAddress(address.toString()) && !address.isLoopback()) {
                                    emit self->found(key, record, address, qFromBigEndian(port));
                                    if (!alive || current != alive->generation) return;
                                }
                            }
                        });
#endif
                    }
                }
                if (self->services.contains(key) && self->services[key].resolving == operation) self->services[key].resolving = nullptr;
                self->retire(operation);
            }, op);
        if (!watch(op, result)) service.resolving = nullptr;
        else QTimer::singleShot(8000, op, [op, key] {
            auto *self = live(op); if (!self) return;
            if (self->services.contains(key) && self->services[key].resolving == op) self->services[key].resolving = nullptr;
            self->retire(op);
        });
    }
public:
    explicit DnsSdService(DnsSdLoader load, QObject *parent) : DiscoveryService(parent), loader(std::move(load)) {
        refresh.setInterval(6000);
        connect(&refresh, &QTimer::timeout, this, [this] { for (const auto &key : services.keys()) resolve(key); });
    }
    ~DnsSdService() override { stop(); }
    void start(const QJsonObject &record, quint16 port) override {
        stop(); identity = record;
        if (!functions || !dnsSdFunctionsAvailable(*functions))
            functions = std::make_shared<DnsSdFunctions>(loader ? loader() : DnsSdFunctions{});
        if (!dnsSdFunctionsAvailable(*functions)) {
            // A partial DLL cannot service any operation. Release it before
            // retrying so a replaced runtime is not held open indefinitely.
            functions.reset(); error(kDNSServiceErr_ServiceNotRunning); return;
        }
        const auto api = functions;
        TXTRecordRef txt; api->txtCreate(&txt, 0, nullptr);
        for (auto it = record.begin(); it != record.end(); ++it) {
            const auto value = it.value().toString().toUtf8();
            if (value.size() > 255 || api->txtSetValue(&txt, it.key().toUtf8().constData(), uint8_t(value.size()), value.constData()) != kDNSServiceErr_NoError) {
                api->txtDeallocate(&txt); error(kDNSServiceErr_BadParam); return;
            }
        }
        auto *registration = make();
        const auto name = ("Society-" + record.value("nonce").toString().left(12)).toUtf8();
        const auto code = api->registerService(&registration->ref, 0, 0, name.constData(), serviceType, "local.", nullptr,
            qToBigEndian(port), api->txtLength(&txt), api->txtBytes(&txt),
            [](DNSServiceRef, DNSServiceFlags, DNSServiceErrorType result, const char *, const char *, const char *, void *context) {
                if (auto *self = live(static_cast<Operation *>(context)); self && result != kDNSServiceErr_NoError) self->error(result);
            }, registration);
        api->txtDeallocate(&txt);
        if (!watch(registration, code)) return;
        auto *browse = make();
        if (!watch(browse, api->browse(&browse->ref, 0, 0, serviceType, "local.",
            [](DNSServiceRef, DNSServiceFlags flags, uint32_t interfaceIndex, DNSServiceErrorType result,
               const char *name, const char *type, const char *domain, void *context) {
                auto *self = live(static_cast<Operation *>(context)); if (!self) return;
                trace(QStringLiteral("browse result %1, added %2").arg(result).arg(bool(flags & kDNSServiceFlagsAdd)));
                if (result != kDNSServiceErr_NoError) { self->error(result); return; }
                const auto key = QString::number(interfaceIndex) + ':' + QString::fromUtf8(name);
                if (!(flags & kDNSServiceFlagsAdd)) {
                    if (auto op = self->services.value(key).resolving) self->retire(op);
                    self->services.remove(key); emit self->lost(key); return;
                }
                if (!self->services.contains(key) && self->services.size() < 128)
                    self->services.insert(key, {name, type, domain, interfaceIndex, nullptr});
                self->resolve(key);
            }, browse))) return;
        refresh.start();
    }
    void stop() override {
        ++generation; refresh.stop(); services.clear(); identity = {};
        const auto pending = operations; for (auto *op : pending) retire(op);
    }
};
}
DiscoveryService *createDnsSdDiscovery(DnsSdLoader loader, QObject *parent) {
    return new DnsSdService(std::move(loader), parent);
}
#ifndef IISOCIETYHELPER_DNSSD_TEST_WITHOUT_PUBLIC_FACTORY
DiscoveryService *DiscoveryService::createNetwork(QObject *parent) {
    return createDnsSdDiscovery(loadDnsSdFunctions, parent);
}
#endif
