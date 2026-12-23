#include "../../src/Discovery/DnsSdFunctions.h"
#include "../../src/Discovery/DnsSdDiscoveryService.h"
#include "../../src/Discovery/HybridDiscoveryService.h"
#include "../CTestSupport.h"
#include "../QtEventWait.h"
#include "../client/PairingCredentialsFixture.h"
#include <iiSocietyHelper/DiscoveryService.h>
#include <iiSocietyHelper/NearbyDevices.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QEvent>
#include <QPointer>
#include <QScopeGuard>
#include <QSet>
#include <QString>
#include <QUuid>
#include <memory>
#include <vector>
#ifdef Q_OS_UNIX
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
void fixtureSymbol() {}

// The fake resolver never calls these pointers. It checks the complete ABI
// table and the lifetime contract without loading a Bonjour implementation.
void symbolsAndLease() {
    QSet<QString> required{"DNSServiceRegister", "DNSServiceBrowse", "DNSServiceResolve",
        "DNSServiceRefSockFD", "DNSServiceProcessResult", "DNSServiceRefDeallocate",
        "TXTRecordCreate", "TXTRecordSetValue", "TXTRecordGetLength", "TXTRecordGetBytesPtr",
        "TXTRecordGetValuePtr", "TXTRecordDeallocate"};
#if defined(Q_OS_DARWIN) || defined(Q_OS_WIN)
    required.insert("DNSServiceGetAddrInfo");
#endif
    QSet<QString> requested;
    const auto resolver = [&](const char *name) -> QFunctionPointer {
        const auto symbol = QString::fromLatin1(name); requested.insert(symbol);
        return required.contains(symbol) ? &fixtureSymbol : nullptr;
    };
    int released = 0;
    auto lease = std::shared_ptr<void>(new int(1), [&](void *p) { delete static_cast<int *>(p); ++released; });
    auto functions = resolveDnsSdFunctions(resolver, lease);
    CTEST_CHECK(dnsSdFunctionsAvailable(functions));
    CTEST_CHECK(requested == required);
    lease.reset();
    auto operation = std::make_shared<DnsSdFunctions>(functions);
    functions.library.reset();
    CTEST_COMPARE(released, 0);
    operation.reset();
    CTEST_COMPARE(released, 1);

    for (const auto &missing : required) {
        const auto incomplete = resolveDnsSdFunctions([&](const char *name) -> QFunctionPointer {
            const auto symbol = QString::fromLatin1(name);
            return required.contains(symbol) && symbol != missing ? &fixtureSymbol : nullptr;
        });
        CTEST_CHECK(!dnsSdFunctionsAvailable(incomplete));
    }
    CTEST_CHECK(!dnsSdFunctionsAvailable(resolveDnsSdFunctions({})));
#if !defined(Q_OS_WIN)
    CTEST_CHECK(dnsSdFunctionsAvailable(loadDnsSdFunctions()));
#endif
}

// Missing or incomplete optional libraries must report a retryable discovery
// failure without using a partial function table. Stopped generations cannot
// emit stale failures into a newly configured discovery session.
void unavailableServiceRetries() {
    int loads = 0, errors = 0, released = 0;
    std::unique_ptr<DiscoveryService> service(createDnsSdDiscovery([&] {
        ++loads;
        auto lease = std::shared_ptr<void>(new int(1), [&](void *p) { delete static_cast<int *>(p); ++released; });
        return resolveDnsSdFunctions([](const char *) -> QFunctionPointer { return nullptr; }, std::move(lease));
    }, nullptr));
    QObject::connect(service.get(), &DiscoveryService::failed, service.get(), [&](const QString &) { ++errors; });
    service->start({}, 1234);
    service->stop();
    QCoreApplication::processEvents();
    CTEST_COMPARE(loads, 1);
    CTEST_COMPARE(released, 1);
    CTEST_COMPARE(errors, 0);
    service->start({}, 1234);
    QCoreApplication::processEvents();
    CTEST_COMPARE(loads, 2);
    CTEST_COMPARE(released, 2);
    CTEST_COMPARE(errors, 1);
    service->start({}, 1234);
    QCoreApplication::processEvents();
    CTEST_COMPARE(loads, 3);
    CTEST_COMPARE(released, 3);
    CTEST_COMPARE(errors, 2);
}

#ifdef Q_OS_UNIX
// The C callback API has no caller-owned test context for its function table.
// This thread-local fixture is installed only for the synchronous test and
// owns all fake refs until the event loop and deferred deletes have drained.
struct CallbackFixture {
    struct Ref {
        CallbackFixture *fixture = nullptr;
        int sockets[2] = {-1, -1};
        DNSServiceBrowseReply callback = nullptr;
        void *context = nullptr;
        bool processing = false, released = false;
    };
    std::vector<std::unique_ptr<Ref>> refs;
    Ref *browse = nullptr, *retired = nullptr;
    int releasesDuringProcess = 0, resolutions = 0, staleResolutions = 0, processed = 0;
    ~CallbackFixture() {
        for (const auto &ref : refs) {
            if (ref->sockets[0] >= 0) ::close(ref->sockets[0]);
            if (ref->sockets[1] >= 0) ::close(ref->sockets[1]);
        }
    }
    Ref *make() {
        auto ref = std::make_unique<Ref>(); ref->fixture = this;
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ref->sockets) != 0) return nullptr;
        auto *result = ref.get(); refs.push_back(std::move(ref)); return result;
    }
};
thread_local CallbackFixture *callbackFixture = nullptr;

DNSServiceErrorType DNSSD_API fakeRegister(DNSServiceRef *result, DNSServiceFlags, uint32_t,
        const char *, const char *, const char *, const char *, uint16_t, uint16_t, const void *,
        DNSServiceRegisterReply, void *) {
    auto *ref = callbackFixture->make();
    if (!ref) return kDNSServiceErr_Unknown;
    *result = reinterpret_cast<DNSServiceRef>(ref); return kDNSServiceErr_NoError;
}
DNSServiceErrorType DNSSD_API fakeBrowse(DNSServiceRef *result, DNSServiceFlags, uint32_t,
        const char *, const char *, DNSServiceBrowseReply callback, void *context) {
    auto *ref = callbackFixture->make();
    if (!ref) return kDNSServiceErr_Unknown;
    ref->callback = callback; ref->context = context; callbackFixture->browse = ref;
    *result = reinterpret_cast<DNSServiceRef>(ref); return kDNSServiceErr_NoError;
}
DNSServiceErrorType DNSSD_API fakeResolve(DNSServiceRef *, DNSServiceFlags, uint32_t,
        const char *, const char *, const char *, DNSServiceResolveReply, void *) {
    ++callbackFixture->resolutions;
    return kDNSServiceErr_Unknown;
}
auto DNSSD_API fakeSocket(DNSServiceRef ref) -> decltype(DNSServiceRefSockFD(ref)) {
    return reinterpret_cast<CallbackFixture::Ref *>(ref)->sockets[0];
}
void DNSSD_API fakeDeallocate(DNSServiceRef ref) {
    auto *value = reinterpret_cast<CallbackFixture::Ref *>(ref);
    if (value->processing) ++value->fixture->releasesDuringProcess;
    value->released = true;
}
DNSServiceErrorType DNSSD_API fakeProcess(DNSServiceRef ref) {
    auto *value = reinterpret_cast<CallbackFixture::Ref *>(ref);
    char byte = 0; (void)::read(value->sockets[0], &byte, 1);
    value->processing = true;
    value->callback(ref, kDNSServiceFlagsAdd, 1, kDNSServiceErr_NoError,
                    "fixture-peer", "_society-pair._udp", "local.", value->context);
    value->callback(ref, 0, 1, kDNSServiceErr_NoError,
                    "fixture-peer", "_society-pair._udp", "local.", value->context);
    if (value == value->fixture->retired && !value->released) {
        const auto before = value->fixture->resolutions;
        value->callback(ref, kDNSServiceFlagsAdd, 1, kDNSServiceErr_NoError,
                        "late-peer", "_society-pair._udp", "local.", value->context);
        value->fixture->staleResolutions += value->fixture->resolutions - before;
    }
    value->processing = false; ++value->fixture->processed;
    return value == value->fixture->retired ? kDNSServiceErr_Unknown : kDNSServiceErr_NoError;
}

// Stop/restart and destruction are delivered directly from a discovery
// observer while the native function is still on the stack. Deferred Qt
// deletion is forced during that observer to exercise nested event loops.
void callbackLifetime(bool destroy) {
    CallbackFixture fixture; callbackFixture = &fixture;
    const auto resetFixture = qScopeGuard([] { callbackFixture = nullptr; });
    auto functions = loadDnsSdFunctions();
    functions.registerService = &fakeRegister; functions.browse = &fakeBrowse;
    functions.resolve = &fakeResolve; functions.socket = &fakeSocket;
    functions.process = &fakeProcess; functions.deallocate = &fakeDeallocate;
    CTEST_CHECK(dnsSdFunctionsAvailable(functions));
    std::unique_ptr<DiscoveryService> service(createDnsSdDiscovery([functions] { return functions; }, nullptr));
    QObject lifetime;
    bool interrupted = false;
    QObject::connect(service.get(), &DiscoveryService::lost, &lifetime, [&](const QString &) {
        if (interrupted) return;
        interrupted = true; fixture.retired = fixture.browse;
        if (destroy) service.reset();
        else { service->stop(); service->start({}, 1234); }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    });
    service->start({}, 1234);
    auto *first = fixture.browse;
    CTEST_CHECK(first && ::write(first->sockets[1], "x", 1) == 1);
    CTEST_WAIT_VERIFY(interrupted && fixture.processed >= 1, 5000);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    CTEST_COMPARE(fixture.releasesDuringProcess, 0);
    CTEST_COMPARE(fixture.staleResolutions, 0);
    CTEST_CHECK(first->released);
    if (!destroy) {
        auto *next = fixture.browse;
        CTEST_CHECK(next && next != first && !next->released);
        CTEST_CHECK(::write(next->sockets[1], "y", 1) == 1);
        CTEST_WAIT_VERIFY(fixture.processed >= 2, 5000);
        CTEST_COMPARE(fixture.resolutions, 2);
        service.reset();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}
#endif

QVariantMap device(const NearbyDevices &nearby, const QString &id) {
    for (const auto &value : nearby.devices()) {
        const auto row = value.toMap();
        if (row.value("id").toString() == id) return row;
    }
    return {};
}

// Opt-in synthetic LAN test: the actual DNS-SD service receives an empty
// optional-library table, while the composite service must continue using
// authenticated multicast discovery and retry the missing service.
void unavailableServiceUsesBeacon() {
    if (qEnvironmentVariableIntValue("IISOCIETYHELPER_DISCOVERY_NETWORK_TEST") != 1)
        helper_ctest::skip("LAN discovery integration is opt-in");
    const auto previous = qgetenv("IISOCIETYSYNC_DISABLE_BLE");
    const bool hadPrevious = qEnvironmentVariableIsSet("IISOCIETYSYNC_DISABLE_BLE");
    qputenv("IISOCIETYSYNC_DISABLE_BLE", "1");
    const auto restore = qScopeGuard([&] {
        if (hadPrevious) qputenv("IISOCIETYSYNC_DISABLE_BLE", previous);
        else qunsetenv("IISOCIETYSYNC_DISABLE_BLE");
    });
    int hostLoads = 0, clientLoads = 0, failures = 0;
    std::unique_ptr<DiscoveryService> hostNetwork(createDnsSdDiscovery([&] { ++hostLoads; return DnsSdFunctions{}; }, nullptr));
    std::unique_ptr<DiscoveryService> clientNetwork(createDnsSdDiscovery([&] { ++clientLoads; return DnsSdFunctions{}; }, nullptr));
    HybridDiscoveryService hostService(hostNetwork.get()), clientService(clientNetwork.get());
    NearbyDevices host(&hostService, QHostAddress::AnyIPv4), client(&clientService, QHostAddress::AnyIPv4);
    QObject::connect(&hostService, &DiscoveryService::failed, &host, [&](const QString &) { ++failures; });
    QObject::connect(&clientService, &DiscoveryService::failed, &client, [&](const QString &) { ++failures; });
    const auto scope = QString::fromLatin1(QCryptographicHash::hash(QUuid::createUuid().toByteArray(), QCryptographicHash::Sha256).toHex());
    const auto credentials = localPairingCredentialsFixture(scope);
    host.setIdentity(scope, "missing-runtime-host", "Fixture host", "pc", true);
    host.setCredentials(credentials, true, "missing-runtime-host");
    client.setIdentity(scope, "missing-runtime-client", "Fixture client", "pc", false);
    client.setCredentials(credentials, false, "missing-runtime-host");
    const auto initialHostLoads = hostLoads, initialClientLoads = clientLoads;
    CTEST_WAIT_VERIFY(device(host, "missing-runtime-client").value("verified").toBool()
                      && device(client, "missing-runtime-host").value("verified").toBool(), 12000);
    CTEST_WAIT_VERIFY(hostLoads > initialHostLoads && clientLoads > initialClientLoads, 8000);
    CTEST_COMPARE(failures, 0);
    CTEST_CHECK(!host.connectionHints("missing-runtime-client").isEmpty());
    host.clear(); client.clear();
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("symbols-and-lease", symbolsAndLease);
    runner.run("unavailable-service", unavailableServiceRetries);
    runner.run("unavailable-beacon", unavailableServiceUsesBeacon);
#ifdef Q_OS_UNIX
    runner.run("callback-restart", [] { callbackLifetime(false); });
    runner.run("callback-destruction", [] { callbackLifetime(true); });
#endif
    return runner.result();
}
