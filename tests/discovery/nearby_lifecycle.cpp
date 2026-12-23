#include "../CTestSupport.h"
#include "../QtEventWait.h"
#include "../client/FakeDiscoveryService.h"
#include "../client/PairingCredentialsFixture.h"
#include <iiSocietyHelper/DeviceInfo.h>
#include <iiSocietyHelper/NearbyDevices.h>
#include <iiWebServer.h>
#include <QCoreApplication>
#include <QPointer>

namespace {
QString testScope() { return QString(64, 'a'); }

// The account record must describe the consuming application, not the SDK's
// binary version. Supply an explicit synthetic device ID so this test never
// reads or creates the user's installation identity.
void accountDeviceKeepsTheSuppliedApplicationVersion() {
    QVariantMap detected{{"id", "synthetic-device"}, {"appVersion", "1.2.3"}};
    const auto identified = societyAccountDevice(detected);
    CTEST_COMPARE(identified.value("appVersion").toString(), QString("1.2.3"));
    detected.remove("appVersion");
    CTEST_COMPARE(societyAccountDevice(detected).value("appVersion").toString(), QString("unknown"));
}

// Only synthetic account data and an injected discovery service are used.
// The UDP endpoint is restricted to loopback; no physical LAN is inspected.
void install(NearbyDevices &nearby, const QString &id, const QString &accountScope = testScope()) {
    nearby.setIdentity(accountScope, id, id, "pc", true);
    nearby.setCredentials(localPairingCredentialsFixture(accountScope), true, id);
}

void checkIdentity(const NearbyDevices &nearby, const FakeDiscoveryService &service, const QString &id,
                   const QString &accountScope = testScope()) {
    CTEST_CHECK(nearby.active());
    CTEST_CHECK(nearby.authenticated());
    CTEST_COMPARE(nearby.deviceId(), id);
    CTEST_COMPARE(service.record.value("id").toString(), id);
    CTEST_COMPARE(service.record.value("scope").toString(), accountScope);
    CTEST_COMPARE(service.port != 0, true);
}

// A later request made by an identity-ending observer owns the new session.
void replacementDuringIdentityEndingSurvivesClear() {
    FakeDiscoveryService service;
    bool replace = true;
    const QString replacementScope(64, 'b');
    NearbyDevices nearby(&service, QHostAddress::LocalHost);
    install(nearby, "old");
    QObject::connect(&nearby, &NearbyDevices::identityEnding, &nearby, [&] {
        if (!replace) return;
        replace = false;
        install(nearby, "new", replacementScope);
    });
    nearby.clear();
    CTEST_CHECK(!replace);
    checkIdentity(nearby, service, "new", replacementScope);
}

// Reasserting identical account/device data during teardown starts a new
// session instead of mistaking the identity being retired for an active one.
void sameIdentityCanBeReassertedDuringClear() {
    FakeDiscoveryService service;
    bool replace = true;
    NearbyDevices nearby(&service, QHostAddress::LocalHost);
    install(nearby, "same");
    QObject::connect(&nearby, &NearbyDevices::identityEnding, &nearby, [&] {
        if (!replace) return;
        replace = false;
        install(nearby, "same");
    });
    nearby.clear();
    CTEST_CHECK(!replace);
    checkIdentity(nearby, service, "same");
}

// A newer request wins even if an earlier setIdentity is still on the stack.
void replacementSupersedesAnOlderSetIdentity() {
    FakeDiscoveryService service;
    bool replace = true;
    NearbyDevices nearby(&service, QHostAddress::LocalHost);
    install(nearby, "old");
    QObject::connect(&nearby, &NearbyDevices::identityEnding, &nearby, [&] {
        if (!replace) return;
        replace = false;
        install(nearby, "latest");
    });
    nearby.setIdentity(testScope(), "superseded", "superseded", "pc", true);
    CTEST_CHECK(!replace);
    checkIdentity(nearby, service, "latest");
}

// A direct changed observer may continually reconcile the desired account.
// Bound callbacks ensure a regression reports a failure instead of recursing
// indefinitely; a stable installed identity must stop further replacement.
void changedObserverCanReconcileWithoutRecursiveTeardown() {
    FakeDiscoveryService service;
    int callbacks = 0;
    bool reconcile = true;
    NearbyDevices nearby(&service, QHostAddress::LocalHost);
    install(nearby, "old");
    QObject::connect(&nearby, &NearbyDevices::changed, &nearby, [&] {
        if (!reconcile) return;
        if (++callbacks <= 12) install(nearby, "latest");
    });
    nearby.clear();
    reconcile = false;
    CTEST_CHECK(callbacks > 0 && callbacks < 12);
    checkIdentity(nearby, service, "latest");
}

// This synthetic offer is never used to open a server or a TLS connection.
QString offer(const QString &host, int lifetimeMs = 60000) {
    iiWebServer::LanLink link;
    link.addresses = {"127.0.0.1"}; link.port = 12345;
    link.hostId = host; link.name = host;
    link.fingerprint = QString(64, 'a'); link.code = QString(64, 'b');
    link.expiresAt = QDateTime::currentDateTimeUtc().addMSecs(lifetimeMs);
    return link.encode();
}

// The old cancel must not erase a new identity's invitation if a direct
// observer replaces the identity while the old decline is announced.
void oldCancelDoesNotEraseAReplacementInvitation() {
    FakeDiscoveryService hostService, phoneService;
    bool replace = false, invited = false;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    install(host, "old"); install(phone, "phone");
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (!replace) return;
        replace = false;
        install(host, "new"); phoneService.announceTo(hostService);
        invited = host.invite("phone", offer("new"));
    });
    replace = true;
    host.cancel();
    CTEST_CHECK(invited);
    checkIdentity(host, hostService, "new");
    CTEST_COMPARE(host.outgoingName(), QString("phone"));
}

// An invitation prepared for the retiring host must not be sent or stored
// after the cancellation callback has installed a different host identity.
void oldInvitationCannotContinueOnAReplacementIdentity() {
    FakeDiscoveryService hostService, phoneService;
    bool replace = false;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    install(host, "old"); install(phone, "phone");
    phoneService.announceTo(hostService);
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (!replace) return;
        replace = false;
        install(host, "new");
    });
    replace = true;
    CTEST_CHECK(!host.invite("phone", offer("old")));
    checkIdentity(host, hostService, "new");
    CTEST_CHECK(host.outgoingName().isEmpty());
}

// A direct authentication-ending observer may retire the object; no later
// advertisement may use the freed discovery state.
void destructionDuringAuthenticationEndingIsSafe() {
    FakeDiscoveryService service;
    auto *nearby = new NearbyDevices(&service, QHostAddress::LocalHost);
    QPointer<NearbyDevices> alive(nearby);
    install(*nearby, "old");
    QObject::connect(nearby, &NearbyDevices::authenticationEnding, &service, [&] {
        if (alive) { auto *retired = alive.data(); alive.clear(); delete retired; }
    });
    nearby->setCredentials({});
    CTEST_CHECK(!alive);
    CTEST_CHECK(service.record.isEmpty());
    CTEST_COMPARE(service.port, quint16(0));
}

// Destruction from a direct observer must stop the injected discovery service
// and leave the older stack frame without a dangling object reference.
void destructionDuringIdentityEndingIsSafe() {
    FakeDiscoveryService service;
    auto *nearby = new NearbyDevices(&service, QHostAddress::LocalHost);
    QPointer<NearbyDevices> alive(nearby);
    install(*nearby, "old");
    QObject::connect(nearby, &NearbyDevices::identityEnding, &service, [&] {
        if (alive) { auto *retired = alive.data(); alive.clear(); delete retired; }
    });
    nearby->clear();
    CTEST_CHECK(!alive);
    CTEST_CHECK(service.record.isEmpty());
    CTEST_COMPARE(service.port, quint16(0));
}

// A bounded, synthetic proof expires during the discovery timer. Its key is
// local test data and does not refer to the user's account or session store.
QJsonObject expiringCredentials(const QString &scope) {
    auto credentials = pairingCredentialsFixture(scope);
    credentials.insert("expiresAt", QDateTime::currentDateTimeUtc().addMSecs(800).toString(Qt::ISODateWithMs));
    return credentials;
}

// A timer belonging to the expired proof must not consume an invitation that
// an authentication-ending observer creates under a replacement or refresh.
void authenticationExpiryCannotRetireANewerInvitation(bool replaceIdentity) {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    const QString newScope = replaceIdentity ? QString(64, 'b') : testScope();
    install(host, "old"); install(phone, "phone", newScope);
    host.setCredentials(expiringCredentials(testScope()), true, "old");
    CTEST_CHECK(host.authenticated());
    bool renewed = false, invited = false;
    QObject::connect(&host, &NearbyDevices::authenticationEnding, &host, [&] {
        if (renewed) return;
        if (replaceIdentity) install(host, "new", newScope);
        else host.setCredentials(localPairingCredentialsFixture(newScope), true, "old");
        phoneService.announceTo(hostService);
        invited = host.invite("phone", offer(replaceIdentity ? "new" : "old", 100));
        // Let the new invitation's deadline pass while the old timer callback
        // is still on the stack; the new timer owns its eventual expiry.
        helper_ctest::processFor(150);
        renewed = true;
    });
    CTEST_WAIT_VERIFY(renewed, 5000);
    CTEST_CHECK(invited);
    checkIdentity(host, hostService, replaceIdentity ? "new" : "old", newScope);
    CTEST_COMPARE(host.outgoingName(), QString("phone"));
}

// A timeout notification for an old identity must not announce that timeout
// again after its observer creates and advertises a replacement invitation.
void invitationExpiryDoesNotAnnounceAgainstTheReplacement() {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    install(host, "old"); install(phone, "phone");
    phoneService.announceTo(hostService);
    CTEST_CHECK(host.invite("phone", offer("old", 800)));
    bool replaced = false, invited = false, staleChanged = false;
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (replaced) staleChanged = true;
    });
    QObject::connect(&host, &NearbyDevices::invitationEnded, &host, [&] {
        if (replaced) return;
        install(host, "new"); phoneService.announceTo(hostService);
        invited = host.invite("phone", offer("new"));
        replaced = true;
    });
    CTEST_WAIT_VERIFY(replaced, 5000);
    CTEST_CHECK(invited);
    CTEST_CHECK(!staleChanged);
    checkIdentity(host, hostService, "new");
    CTEST_COMPARE(host.outgoingName(), QString("phone"));
}

// Signal observers may own and destroy discovery immediately. Its timer must
// not access the retired object after announcing expired authentication.
void authenticationExpiryMayDestroyDiscovery() {
    FakeDiscoveryService service;
    auto *nearby = new NearbyDevices(&service, QHostAddress::LocalHost);
    QPointer<NearbyDevices> alive(nearby);
    install(*nearby, "old");
    nearby->setCredentials(expiringCredentials(testScope()), true, "old");
    CTEST_CHECK(nearby->authenticated());
    QObject::connect(nearby, &NearbyDevices::authenticationEnding, &service, [&] { delete alive.data(); });
    CTEST_WAIT_VERIFY(!alive, 5000);
    CTEST_CHECK(service.record.isEmpty()); CTEST_COMPARE(service.port, quint16(0));
}

// The same ownership rule holds when an expired invitation is announced.
void invitationExpiryMayDestroyDiscovery() {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    auto *host = new NearbyDevices(&hostService, QHostAddress::LocalHost);
    QPointer<NearbyDevices> alive(host);
    install(*host, "old"); install(phone, "phone");
    phoneService.announceTo(hostService);
    CTEST_CHECK(host->invite("phone", offer("old", 800)));
    QObject::connect(host, &NearbyDevices::invitationEnded, &hostService, [&] { delete alive.data(); });
    CTEST_WAIT_VERIFY(!alive, 5000);
    CTEST_CHECK(hostService.record.isEmpty()); CTEST_COMPARE(hostService.port, quint16(0));
}

// Receiving an old account's invitation may synchronously switch accounts
// through the changed signal. The old receive frame cannot announce the
// invitation to the newly installed identity.
void receivedInvitationCannotOutliveItsIdentity() {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    install(host, "host"); install(phone, "old-phone");
    hostService.announceTo(phoneService); phoneService.announceTo(hostService);
    bool replaced = false, staleInvitation = false;
    QObject::connect(&phone, &NearbyDevices::changed, &phone, [&] {
        if (!replaced && phone.hasIncoming()) { replaced = true; install(phone, "new-phone"); }
    });
    QObject::connect(&phone, &NearbyDevices::invitationReceived, &phone, [&] {
        if (replaced) staleInvitation = true;
    });
    CTEST_CHECK(host.invite("old-phone", offer("host")));
    CTEST_WAIT_VERIFY(replaced, 5000);
    CTEST_CHECK(!staleInvitation);
    checkIdentity(phone, phoneService, "new-phone");
    CTEST_CHECK(!phone.hasIncoming());
}

// A declined old invitation can notify observers which install a new host and
// start another invitation. Do not end the new attempt from the old frame.
void declinedInvitationCannotEndTheReplacement() {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    install(host, "old-host"); install(phone, "phone");
    hostService.announceTo(phoneService); phoneService.announceTo(hostService);
    QObject::connect(&phone, &NearbyDevices::invitationReceived, &phone, [&] { phone.decline(); });
    CTEST_CHECK(host.invite("phone", offer("old-host")));
    bool watch = true, replaced = false, invited = false, staleEnding = false;
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (!watch || !host.outgoingName().isEmpty()) return;
        watch = false;
        install(host, "new-host"); phoneService.announceTo(hostService);
        invited = host.invite("phone", offer("new-host"));
        replaced = true;
    });
    QObject::connect(&host, &NearbyDevices::invitationEnded, &host, [&] {
        if (replaced) staleEnding = true;
    });
    CTEST_WAIT_VERIFY(replaced, 5000);
    CTEST_CHECK(invited); CTEST_CHECK(!staleEnding);
    checkIdentity(host, hostService, "new-host");
    CTEST_COMPARE(host.outgoingName(), QString("phone"));
}

// The receiver is also allowed to be destroyed by the direct notification;
// no subsequent datagram or invitation signal may use the retired object.
void incomingInvitationObserverMayDestroyDiscovery() {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    auto *phone = new NearbyDevices(&phoneService, QHostAddress::LocalHost);
    QPointer<NearbyDevices> alive(phone);
    install(host, "host"); install(*phone, "phone");
    hostService.announceTo(phoneService); phoneService.announceTo(hostService);
    QObject::connect(phone, &NearbyDevices::changed, &phoneService, [&] {
        if (alive && alive->hasIncoming()) delete alive.data();
    });
    CTEST_CHECK(host.invite("phone", offer("host")));
    CTEST_WAIT_VERIFY(!alive, 5000);
    CTEST_CHECK(phoneService.record.isEmpty()); CTEST_COMPARE(phoneService.port, quint16(0));
}

// A cancellation observer can refresh account credentials and immediately
// begin a newer authenticated invitation without changing the device ID.
void cancellationCannotEraseARefreshedInvitation() {
    FakeDiscoveryService hostService, phoneService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices phone(&phoneService, QHostAddress::LocalHost);
    install(host, "host"); install(phone, "phone");
    phoneService.announceTo(hostService);
    bool refresh = false, invited = false;
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (!refresh) return;
        refresh = false;
        const auto credentials = localPairingCredentialsFixture(testScope(), 'b');
        host.setCredentials(credentials, true, "host");
        phone.setCredentials(credentials, false, "host");
        phoneService.announceTo(hostService);
        invited = host.invite("phone", offer("host"), true);
    });
    refresh = true;
    host.cancel();
    CTEST_CHECK(invited);
    checkIdentity(host, hostService, "host");
    CTEST_COMPARE(host.outgoingName(), QString("phone"));
}

// A later invitation for a different verified device takes precedence even
// when it is started by an observer on the same account and host identity.
void newerInvitationSupersedesAnOlderCallOnTheSameIdentity() {
    FakeDiscoveryService hostService, firstService, secondService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices first(&firstService, QHostAddress::LocalHost);
    NearbyDevices second(&secondService, QHostAddress::LocalHost);
    install(host, "host"); install(first, "first"); install(second, "second");
    firstService.announceTo(hostService); secondService.announceTo(hostService);
    bool replace = false, invited = false;
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (!replace) return;
        replace = false;
        invited = host.invite("second", offer("host"), true);
    });
    replace = true;
    CTEST_CHECK(!host.invite("first", offer("host"), true));
    CTEST_CHECK(invited);
    checkIdentity(host, hostService, "host");
    CTEST_COMPARE(host.outgoingName(), QString("second"));
}

// A restarted device retires its old invitation. If the cancellation observer
// begins another attempt, the old restart notice cannot end that new attempt.
void restartedPeerCannotEndANewerInvitation() {
    FakeDiscoveryService hostService, oldService, restartedService, secondService;
    NearbyDevices host(&hostService, QHostAddress::LocalHost);
    NearbyDevices oldPhone(&oldService, QHostAddress::LocalHost);
    NearbyDevices restartedPhone(&restartedService, QHostAddress::LocalHost);
    NearbyDevices second(&secondService, QHostAddress::LocalHost);
    install(host, "host"); install(oldPhone, "phone"); install(second, "second");
    oldService.announceTo(hostService); secondService.announceTo(hostService);
    CTEST_CHECK(host.invite("phone", offer("host"), true));
    bool replace = false, invited = false, staleEnding = false;
    QObject::connect(&host, &NearbyDevices::changed, &host, [&] {
        if (!replace) return;
        replace = false;
        invited = host.invite("second", offer("host"), true);
    });
    QObject::connect(&host, &NearbyDevices::invitationEnded, &host, [&] {
        if (invited) staleEnding = true;
    });
    install(restartedPhone, "phone");
    replace = true; restartedService.announceTo(hostService);
    CTEST_CHECK(invited); CTEST_CHECK(!staleEnding);
    checkIdentity(host, hostService, "host");
    CTEST_COMPARE(host.outgoingName(), QString("second"));
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    helper_ctest::CTestRunner runner(argc == 2 ? argv[1] : "");
    runner.run("application-version", accountDeviceKeepsTheSuppliedApplicationVersion);
    runner.run("identity-ending-replacement", replacementDuringIdentityEndingSurvivesClear);
    runner.run("same-identity-reassertion", sameIdentityCanBeReassertedDuringClear);
    runner.run("newer-request-wins", replacementSupersedesAnOlderSetIdentity);
    runner.run("changed-reconciliation", changedObserverCanReconcileWithoutRecursiveTeardown);
    runner.run("replacement-invitation-survives", oldCancelDoesNotEraseAReplacementInvitation);
    runner.run("old-invitation-stops", oldInvitationCannotContinueOnAReplacementIdentity);
    runner.run("authentication-ending-destruction", destructionDuringAuthenticationEndingIsSafe);
    runner.run("identity-ending-destruction", destructionDuringIdentityEndingIsSafe);
    runner.run("authentication-expiry-replacement", [] { authenticationExpiryCannotRetireANewerInvitation(true); });
    runner.run("authentication-expiry-refresh", [] { authenticationExpiryCannotRetireANewerInvitation(false); });
    runner.run("invitation-expiry-replacement", invitationExpiryDoesNotAnnounceAgainstTheReplacement);
    runner.run("authentication-expiry-destruction", authenticationExpiryMayDestroyDiscovery);
    runner.run("invitation-expiry-destruction", invitationExpiryMayDestroyDiscovery);
    runner.run("received-invitation-replacement", receivedInvitationCannotOutliveItsIdentity);
    runner.run("declined-invitation-replacement", declinedInvitationCannotEndTheReplacement);
    runner.run("received-invitation-destruction", incomingInvitationObserverMayDestroyDiscovery);
    runner.run("cancel-refreshes-invitation", cancellationCannotEraseARefreshedInvitation);
    runner.run("same-identity-newer-invitation", newerInvitationSupersedesAnOlderCallOnTheSameIdentity);
    runner.run("restarted-peer-newer-invitation", restartedPeerCannotEndANewerInvitation);
    return runner.result();
}
