#include "../Core/Diagnostic.h"
#include <QtCore/QSet>
#include "Synchronizer.h"
#include "FilePresentation_p.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QPointer>
#include <QTimer>
#include <QDateTime>
#include <QMap>
#include <QUuid>
#include <algorithm>
#include <limits>
#include <optional>

namespace iiSocietyHelper::Sync {
namespace {
constexpr qint64 MaxSequence = 9007199254740991LL;
QByteArray json(const QJsonObject &value) {return QJsonDocument(value).toJson(QJsonDocument::Compact);}
QString digest(const QByteArray &bytes) {return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());}
bool nonnegative(const QJsonValue &v, qint64 *value) { bool ok; *value = v.toString().toLongLong(&ok); return ok && *value >= 0; }
// The namespace journal identifies a nonempty head with a lowercase SHA-256
// digest. Validate its wire representation before adopting an independent host.
bool revisionHash(const QString &value) {
    if (value.size() != 64) return false;
    for (const auto ch : value)
        if (!((ch >= QLatin1Char('0') && ch <= QLatin1Char('9'))
              || (ch >= QLatin1Char('a') && ch <= QLatin1Char('f')))) return false;
    return true;
}
void order(QList<QJsonObject> &entries) {
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        const auto rank = [](const auto &e) { return e.value("kind") == "directory" ? 0 : e.value("kind") == "file" ? 2 : 1; };
        if (rank(a) != rank(b)) return rank(a) < rank(b);
        if (rank(a) == 2) {
            const auto sa = a.value("size").toString().toLongLong(), sb = b.value("size").toString().toLongLong();
            if (sa != sb) return sa < sb;
        }
        const auto pa = a.value("path").toString(), pb = b.value("path").toString();
        if (pa.count('/') != pb.count('/')) return rank(a) == 1 ? pa.count('/') > pb.count('/') : pa.count('/') < pb.count('/');
        return pa < pb;
    });
}
}
class Synchronizer::Private {
public:
    Synchronizer *q; Replica *store; QTimer timeout; QElapsedTimer requestClock;
    StatusSource status;
    QJsonObject snapshot;
    bool snapshotAcknowledged = false;
    bool active = false, retiring = false;
    quint64 generation = 0, callbackFailures = 0;
    ContentPolicy policy = ContentPolicy::FullReplica;
    bool mergeInitialLocalFiles = false;
    QStringList requested, photoIdentities;
    QSet<QString> hydratedPhotoIdentities, desktopBatch;
    bool classificationBinding = false, classificationEdits = false;
    QStringList classificationCandidates;
    qsizetype classificationIndex = 0;
    QSet<QString> selectedClassifications;
    QHash<QString, QJsonObject> classificationProofs;
    QSet<QString> classificationAttempts, reboundClassifications;
    QJsonArray previews;
    qsizetype previewIndex = 0;
    bool previewsDone = false;
    bool metadataPublished = false;
    bool earlyPush = false;
    struct Request {
        QJsonObject envelope;
        std::function<void(QJsonObject)> callback;
        int pollDelay = 1;
        qint64 deadline = 0;
    };
    QString peer, remoteId, remoteContainer, expectedHost, expectedContainer, advertisedRevision;
    QHash<QString, std::shared_ptr<Request>> requests;
    int configuredWindow = 4, window = 1, pendingChunks = 0;
    qint64 inlineBytes=0;
    QMap<qint64, QByteArray> receivedChunks;
    QMap<qint64, qint64> acknowledgedChunks;
    QList<QJsonObject> entries; qsizetype index = 0;
    qint64 pulled = 0, pushed = 0, through = 0, offset = 0, advertisedHead = 0;
    QJsonObject current;
    bool manifests = false;
    QList<QJsonObject> outgoing;
    qint64 pushThrough = 0, pushCursor = 0;
    qsizetype manifestIndex = 0;
    QString manifestId;
    std::function<void()> manifestReady;
    QElapsedTimer transferSlice;
    bool transferredInSlice = false;
    bool initialFullDownload = false;
    bool selectionOnly = false;
    // Direct signal receivers may cancel, restart, or destroy the owner. Do
    // not let a previous run continue through such an external callback.
    static bool isCurrentRun(const QPointer<Synchronizer> &owner, quint64 revision) {
        return owner && owner->d->active && owner->d->generation == revision;
    }
    // Advisory notifications carry an already determined result. A receiver
    // may delete the sender before throwing, so only a live handle may record it.
    template<class Notify>
    void observe(Notify &&notify) const noexcept {
        const QPointer<Synchronizer> owner(q);
        try { notify(); }
        catch (...) { if (owner) ++owner->d->callbackFailures; }
    }
    // A failing continuation invalidates only its own run. The user can
    // synchronously cancel, restart or destroy us inside any direct receiver.
    template<class Action>
    static void step(const QPointer<Synchronizer> &owner, quint64 revision, Action &&action) {
        if (!isCurrentRun(owner, revision)) return;
        try { action(); }
        catch (...) {
            if (isCurrentRun(owner, revision)) owner->d->finish(false, QStringLiteral("sync_step_failed"));
        }
    }
    void armRequestDeadline() {
        if (!active || requests.isEmpty()) { timeout.stop(); return; }
        qint64 earliest = (std::numeric_limits<qint64>::max)();
        for (const auto &request : std::as_const(requests)) earliest = qMin(earliest, request->deadline);
        const auto remaining = qBound(qint64(0), earliest - requestClock.elapsed(), qint64((std::numeric_limits<int>::max)()));
        timeout.start(int(remaining));
    }
    explicit Private(Synchronizer *owner, Replica *replica) : q(owner), store(replica) {
        requestClock.start(); timeout.setParent(q); timeout.setObjectName(QStringLiteral("Sync.requestDeadline"));
        timeout.setSingleShot(true); timeout.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timeout, &QTimer::timeout, owner, [this] {
            const auto now = requestClock.elapsed();
            for (const auto &request : std::as_const(requests))
                if (request->deadline <= now) { finish(false, "sync_request_timeout"); return; }
            armRequestDeadline();
        });
    }
    void finish(bool ok, const QString &error = {}) {
        if (!active) return;
        if (ok && !snapshotAcknowledged) {
            acknowledgeSnapshot([this] { finish(true); }); return;
        }
        if (ok && !store->publishStorageMap()) { finish(false, store->errorString()); return; }
        if (ok) store->completeRequests();
        if (ok && policy == ContentPolicy::MetadataFirst && !previewsDone) {
            previewsDone = true; previews = store->missingPreviews(); previewIndex = 0; previewNext(); return;
        }
        active = false; earlyPush = false; ++generation; requests.clear(); pendingChunks = 0; receivedChunks.clear(); acknowledgedChunks.clear();
        manifestReady = {}; entries.clear(); outgoing.clear(); classificationProofs.clear(); selectedClassifications.clear();
        classificationAttempts.clear(); reboundClassifications.clear();
        classificationCandidates.clear(); timeout.stop();
        status.publish(ok ? StatusCode::Complete : error == "cancelled" ? StatusCode::Cancelled : StatusCode::Failed);
        observe([&] { emit q->finished(peer, ok, error); });
    }
    void acknowledgeSnapshot(std::function<void()> done) {
        send({{"action", "snapshot.complete"}, {"manifest", manifestId}, {"snapshot", snapshot.value("id")}}, [this, done = std::move(done)](const auto &response) {
            if (!accepted(response)) return;
            const auto receipt = response.value("receipt").toObject();
            if (receipt.value("snapshot") != snapshot || receipt.value("manifest") != manifestId
                || receipt.value("replica") != store->replicaId() || receipt.value("container") != remoteContainer) {
                finish(false, "invalid_snapshot_receipt"); return;
            }
            snapshotAcknowledged = true; done();
        });
    }
    void previewNext() {
        if (previewIndex >= previews.size()) { finish(true); return; }
        const auto entry = previews[previewIndex++].toObject();
        send({{"action", "preview"}, {"entry", entry}}, [this, entry](const auto &response) {
            // A preview is optional; a concurrent edit must not prevent metadata
            // or completed uploads from becoming visible.
            if (response.value("ok").toBool()) store->savePreview(entry, response);
            schedule([this] { previewNext(); });
        });
    }
    bool accepted(const QJsonObject &r) {
        if (r.value("ok").toBool()) return true;
        finish(false, r.value("error").toString("sync_request_failed")); return false;
    }
    // A failed status read cannot validate the host or enable uploads. A
    // null result has already finished this run, so callers must return
    // immediately (finished observers may destroy or restart the owner).
    std::optional<bool> bootstrapState() {
        const bool active = store->bootstrapping();
        if (store->isOpen() && store->errorString().isEmpty()) return active;
        finish(false, store->errorString().isEmpty() ? QStringLiteral("sync_store_unavailable") : store->errorString());
        return std::nullopt;
    }
    void transmit(const QString &id) {
        if (!active) return;
        const auto revision = generation; QPointer<Synchronizer> guard(q);
        QTimer::singleShot(0, q, [guard, revision, id] {
            if (!Private::isCurrentRun(guard, revision) || !guard->d->requests.contains(id)) return;
            try {
                emit guard->requestReady(id, guard->d->peer, guard->d->requests.value(id)->envelope);
            } catch (...) {
                if (guard) ++guard->d->callbackFailures;
                // A receiver may have delivered a reply and then thrown. Do
                // not reject its successor or replay an acknowledged write.
                if (Private::isCurrentRun(guard, revision) && guard->d->requests.contains(id))
                    guard->d->finish(false, QStringLiteral("sync_request_callback_failed"));
            }
        });
    }
    void send(QJsonObject message, std::function<void(QJsonObject)> done) {
        if (!active) return;
        if (!remoteContainer.isEmpty()) message.insert("container", remoteContainer);
        if (manifests && (message.value("action") == "begin" || message.value("action") == "chunk" || message.value("action") == "commit"))
        { message.insert("manifest", manifestId); message.insert("snapshot", snapshot.value("id")); }
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        auto request = std::make_shared<Request>(); request->callback = std::move(done);
        request->envelope = {{"op", "society.sync"}, {"protocol", 2}, {"namespaceVersion", 1}, {"scope", store->accountScope()},
            {"token", QUuid::createUuid().toString(QUuid::WithoutBraces)}, {"message", message}};
        request->deadline = requestClock.elapsed() + 120000;
        requests.insert(id, request); armRequestDeadline(); transmit(id);
    }
    void describe() {
        remoteContainer.clear(); remoteId.clear(); earlyPush = false;
        send({{"action", "describe"}}, [this](const auto &r) {
            if (!accepted(r)) return;
            const auto authority = r.value("namespace").toObject(); const auto head = authority.value("head"); qint64 observedHead = 0;
            if (r.value("namespaceVersion") != 1 || authority.value("role") != "authority"
                || authority.value("namespace") != r.value("container") || authority.value("authority") != r.value("replica")
                || !nonnegative(authority.value("sequence"), &observedHead) || observedHead > MaxSequence
                || !head.isString() || (observedHead == 0 ? !head.toString().isEmpty() : !revisionHash(head.toString()))) {
                finish(false, "namespace_authority_protocol_required"); return;
            }
            advertisedHead = observedHead; advertisedRevision = head.toString();
            if ((!expectedHost.isEmpty() || !expectedContainer.isEmpty())
                && (peer != expectedHost || r.value("container").toString() != expectedContainer)) {
                finish(false, "account_host_mismatch"); return;
            }
            if (r.value("protocol") != 2) { finish(false, "host_mirror_protocol_required"); return; }
            // Negotiation must succeed before bindHost can adopt an identity or
            // detach an independent container's existing contents for recovery.
            manifests = r.value("manifestVersion").toInt() == 1;
            if (!manifests || r.value("snapshotVersion") != 1) { finish(false, "snapshot_protocol_required"); return; }
            classificationBinding = r.value("classificationBindingVersion").toInt() == 1;
            classificationEdits = r.value("classificationEditVersion").toInt() == 1;
            const bool verifiedAccountHost = !expectedHost.isEmpty() && !expectedContainer.isEmpty();
            if (!store->bindHost(peer, r.value("replica").toString(), r.value("container").toString(),
                verifiedAccountHost, verifiedAccountHost && mergeInitialLocalFiles)) {
                finish(false, store->errorString()); return;
            }
            const QPointer<Synchronizer> guard(q); const auto revision = generation;
            const auto binding = store->binding();
            if (!store->errorString().isEmpty()) { finish(false, store->errorString()); return; }
            observe([&] { emit q->mirrorChanged(binding); });
            if (!Private::isCurrentRun(guard, revision)) return;
            if (!store->prepareInitialLocalFiles()) { finish(false, store->errorString()); return; }
            const auto initial = bootstrapState();
            if (!initial) return;
            if (!*initial) {
                observe([&] { emit q->hostValidated(peer); });
                if (!Private::isCurrentRun(guard, revision)) return;
            }
            inlineBytes=qBound(qint64(0),qint64(r.value("inlineBytes").toInt()),Replica::InlineBytes);
            window = qMin(configuredWindow, qBound(1, r.value("transferWindow").toInt(1), 4));
            remoteId = r.value("replica").toString(); remoteContainer = r.value("container").toString();
            const auto state = store->peerState(peer);
            if (!store->errorString().isEmpty()) { finish(false, store->errorString()); return; }
            pulled = state.value("pulled").toString().toLongLong(); pushed = state.value("pushed").toString().toLongLong();
            // An established mirror may have an explicit model request
            // while a background indexer is replacing unrelated files. Verify
            // the host and its full journal before serving that request, but
            // defer the filesystem-wide scan until the pinned transfer ends.
            selectionOnly = false;
            if (!*initial && policy != ContentPolicy::FullReplica) {
                const auto waiting = store->requestedPaths();
                selectionOnly = std::any_of(waiting.cbegin(), waiting.cend(), [](const auto &path) {
                    return path.startsWith("models/") && !path.endsWith(".iisacc.json", Qt::CaseInsensitive);
                });
            }
            if (!*initial && !selectionOnly && !store->scan()) { finish(false, store->errorString()); return; }
            page(pulled, 0);
        });
    }
    void page(qint64 after, qint64 upper) {
        send({{"action", "changes"}, {"after", QString::number(after)}, {"through", QString::number(upper)}}, [this, after, upper](const auto &r) {
            if (!accepted(r)) return;
            const auto replica = r.value("replica").toString(), container = r.value("container").toString(); qint64 next, limit;
            if (QUuid(replica).isNull() || QUuid(container).isNull() || replica == store->replicaId()
                || (!remoteId.isEmpty() && (remoteId != replica || remoteContainer != container))
                || !r.value("entries").isArray() || r.value("entries").toArray().size() > 128
                || QJsonDocument(r).toJson(QJsonDocument::Compact).size() > 400000
                || !r.value("more").isBool() || !nonnegative(r.value("next"), &next) || !nonnegative(r.value("through"), &limit)
                || next > MaxSequence || limit > MaxSequence || limit < advertisedHead
                || next < after || next > limit || (upper && upper != limit)
                || (r.value("more").toBool() ? next <= after || next >= limit : next != limit)) {
                finish(false, "remote_container_or_manifest_changed"); return;
            }
            remoteId = replica; remoteContainer = container;
            if (!store->savePeerState(peer, remoteId, remoteContainer, pulled, pushed)) { finish(false, store->errorString()); return; }
            qint64 previous = after;
            for (const auto &item : r.value("entries").toArray()) {
                const auto e = item.toObject(); qint64 sequence;
                if (!Replica::validRecord(e) || !nonnegative(e.value("sequence"), &sequence) || sequence <= previous || sequence > next || entries.size() >= 250000) {
                    finish(false, "invalid_remote_manifest"); return;
                }
                previous = sequence; entries.append(e);
            }
            through = limit;
            if (r.value("more").toBool()) page(next, limit);
            else journalPage(0);
        });
    }
    // A host assertion is accepted only when every advertised field agrees
    // with this mirror's already imported authority journal. Authentication is
    // supplied by the request envelope and Controller, not by these hashes.
    bool matchesClassification(const QString &path, const QJsonObject &proof) const {
        const QSet<QString> allowed{"ok", "container", "schema", "path", "namespace", "authority", "assetRevision", "documentRevision",
            "assetVersion", "documentVersion", "assetHash", "documentHash", "assetSize", "documentSize"};
        const auto keys = proof.keys();
        if (QSet<QString>(keys.begin(), keys.end()) != allowed || !proof.value("ok").toBool() || proof.value("schema") != 1
            || proof.value("container") != remoteContainer || proof.value("path") != path) return false;
        const auto state = store->namespaceState(), asset = store->objectMetadata(path);
        const auto document = store->objectMetadata(path + ".iisacc.json");
        qint64 assetSize = 0, documentSize = 0;
        return proof.value("namespace") == state.value("namespace") && proof.value("authority") == state.value("authority")
            && asset.value("kind") == "file" && document.value("kind") == "file"
            && proof.value("assetRevision") == asset.value("revision") && proof.value("documentRevision") == document.value("revision")
            && proof.value("assetVersion") == asset.value("version") && proof.value("documentVersion") == document.value("version")
            && proof.value("assetHash") == asset.value("hash") && proof.value("documentHash") == document.value("hash")
            && proof.value("assetSize") == asset.value("size") && proof.value("documentSize") == document.value("size")
            && nonnegative(proof.value("assetSize"), &assetSize) && nonnegative(proof.value("documentSize"), &documentSize)
            && documentSize > 0 && documentSize <= 256 * 1024;
    }
    // The host may legitimately have no verified classification. Only an
    // affirmative but inconsistent assertion terminates the synchronization.
    void requestClassification(const QString &path, std::function<void(bool)> done) {
        const auto asset = store->objectMetadata(path), document = store->objectMetadata(path + ".iisacc.json");
        if (asset.value("kind") != "file" || document.value("kind") != "file") { done(false); return; }
        send({{"action", "drive.classificationBinding"}, {"path", path}, {"assetRevision", asset.value("revision")},
              {"documentRevision", document.value("revision")}}, [this, path, done = std::move(done)](const auto &proof) {
            if (!proof.value("ok").toBool()) { done(false); return; }
            if (!matchesClassification(path, proof)) { finish(false, "invalid_classification_binding"); return; }
            classificationProofs.insert(path, proof); done(true);
        });
    }
    // Metadata-first downloads request only the selected asset's verified
    // companion, never all classification payloads in the remote namespace.
    void prepareClassificationNext() {
        if (classificationIndex >= classificationCandidates.size()) {
            // With nothing to pull, a full replica does not consume a plan
            // here. Its post-scan manifest below still precedes every upload.
            if (selectionOnly || (policy == ContentPolicy::FullReplica && entries.isEmpty())) {
                outgoing.clear(); orderDownloads(); index = 0; pullNext(); return;
            }
            announceLocal([this] { orderDownloads(); index = 0; pullNext(); }); return;
        }
        const auto path = classificationCandidates[classificationIndex++];
        requestClassification(path, [this, path](bool verified) {
            if (verified) {
                const auto companion = path + ".iisacc.json";
                selectedClassifications.insert(companion);
                if (!store->resident(companion) && std::none_of(entries.cbegin(), entries.cend(), [&](const auto &e) { return e.value("path") == companion; })) {
                    auto entry = store->objectMetadata(companion); entry.remove("locations"); entries.append(entry);
                }
            }
            schedule([this] { prepareClassificationNext(); });
        });
    }
    void prepareClassifications() {
        classificationCandidates.clear(); classificationIndex = 0; selectedClassifications.clear(); classificationProofs.clear();
        classificationAttempts.clear(); reboundClassifications.clear();
        if (classificationBinding && policy != ContentPolicy::FullReplica) {
            for (const auto &path : requested) {
                if (path.endsWith(".iisacc.json")) continue;
                const auto asset = store->objectMetadata(path), document = store->objectMetadata(path + ".iisacc.json");
                const auto localAsset = store->record(path), localDocument = store->record(path + ".iisacc.json");
                const bool pending = (!localAsset.isEmpty() && !localAsset.contains("revision"))
                    || (!localDocument.isEmpty() && !localDocument.contains("revision"));
                qint64 size = 0;
                if (!pending && asset.value("kind") == "file" && document.value("kind") == "file"
                    && nonnegative(document.value("size"), &size) && size > 0 && size <= 256 * 1024)
                    classificationCandidates.append(path);
            }
            // A locally resident classification cannot be evicted as an
            // ordinary cache entry. Fetch its authenticated successor instead.
            constexpr auto suffix=".iisacc.json";
            for(const auto &entry:std::as_const(entries)) {
                const auto companion=entry.value("path").toString();
                if(entry.value("kind")!="file" || !companion.endsWith(suffix) || !store->resident(companion))continue;
                const auto path=companion.left(companion.size()-qsizetype(sizeof(".iisacc.json")-1));
                const auto local=store->record(companion);
                if(store->resident(path) && local.contains("revision") && local.value("version")!=entry.value("version"))
                    classificationCandidates.append(path);
            }
            classificationCandidates.removeDuplicates(); classificationCandidates.sort();
        }
        prepareClassificationNext();
    }
    void journalPage(qint64 upper) {
        const auto after = store->namespaceState().value("sequence").toString();
        if (after.isEmpty()) { finish(false, store->errorString()); return; }
        send({{"action", "journal"}, {"after", after}, {"through", QString::number(upper)}}, [this, upper](const auto &r) {
            if (!accepted(r)) return;
            if ((upper && r.value("through").toString() != QString::number(upper)) || !store->acceptJournal(peer, r)) {
                finish(false, store->errorString().isEmpty() ? "invalid_namespace_page" : store->errorString()); return;
            }
            if (r.value("more").toBool()) { journalPage(r.value("through").toString().toLongLong()); return; }
            // A later journal page may extend beyond the described revision,
            // but it must still contain that exact advertised chain member.
            if (advertisedHead > 0 && store->revision(advertisedRevision).value("sequence").toString() != QString::number(advertisedHead)) {
                finish(false, "host_advertised_revision_mismatch"); return;
            }
            // A self-consistent entry is not enough: an omitted entry would
            // otherwise be skipped permanently when the receive cursor advances.
            QJsonObject saved;
            if (!store->verifyHostChanges(peer, pulled, through, entries,
                                          policy == ContentPolicy::FullReplica ? &saved : nullptr)) {
                finish(false, store->errorString().isEmpty() ? "host_change_verification_failed" : store->errorString()); return;
            }
            // An empty, already committed range needs neither downloads nor
            // another cursor write. Still scan for edits made during the pull.
            if (!saved.isEmpty() && saved.value("container") == remoteContainer
                && saved.value("replica") == remoteId && saved.value("pushed") == QString::number(pushed)) {
                rescanAndUpload(); return;
            }
            // Preserve the historical change list and verify it in full above.
            // Older hosts may have recorded a transient Windows preview backup.
            // Never resurrect its bytes, even on a fresh replica.
            entries.removeIf([](const QJsonObject &item) {
                return detail::transientPreview(item.value("path").toString());
            });
            requested = store->requestedPaths();
            photoIdentities.clear();
            if (selectionOnly) {
                // Only hydrate original files already known at this revision.
                // Never save either peer cursor for this subset. Stale versions,
                // local edits and unmaterialized parent directories use the
                // ordinary reconciliation path on the next pass.
                entries.clear(); outgoing.clear(); desktopBatch.clear();
                QStringList selected;
                for (const auto &path : std::as_const(requested)) {
                    if (!path.startsWith("models/") || path.endsWith(".iisacc.json", Qt::CaseInsensitive)
                        || store->resident(path)) continue;
                    const auto local = store->record(path);
                    auto entry = store->objectMetadata(path);
                    if (entry.value("kind") != "file" || !local.contains("revision")
                        || local.value("revision") != entry.value("revision")
                        || local.value("version") != entry.value("version")) continue;
                    entry.remove("locations"); entries.append(entry); selected.append(path);
                }
                requested = std::move(selected);
                prepareClassifications();
                return;
            }
            if (policy != ContentPolicy::FullReplica) {
                for (const auto &path : requested) {
                    if (store->resident(path)) continue;
                    if (std::any_of(entries.cbegin(), entries.cend(), [&](const auto &e) { return e.value("path") == path; })) continue;
                    auto e = store->objectMetadata(path); e.remove("locations");
                    if (e.value("kind") == "file") entries.append(e);
                }
            }
            const auto initial = bootstrapState();
            if (!initial) return;
            initialFullDownload = *initial && policy == ContentPolicy::FullReplica;
            desktopBatch.clear();
            // Share at the verified namespace checkpoint. Ordinary payloads
            // resume from durable remote stamps only after that checkpoint.
            if (policy == ContentPolicy::DesktopReplica && !*initial) {
                for (const auto &value : store->missingDesktopFiles()) {
                    const auto entry = value.toObject();
                    const auto path = entry.value("path").toString();
                    if(detail::transientPreview(path)) continue;
                    const auto same = std::find_if(entries.cbegin(), entries.cend(),
                        [&](const auto &e) { return e.value("path") == path; });
                    if (same != entries.cend() && same->value("revision") != entry.value("revision")) continue;
                    desktopBatch.insert(path);
                    if (same == entries.cend()) entries.append(entry);
                }
            }
            if (policy == ContentPolicy::MetadataFirst && !*initial) {
                for (const auto &value : store->missingPhotoIdentities()) {
                    const auto entry = value.toObject(); const auto path = entry.value("path").toString();
                    if (hydratedPhotoIdentities.contains(path)) continue;
                    if (photoIdentities.size() >= 16 - hydratedPhotoIdentities.size()) break;
                    photoIdentities.append(path);
                    if (std::none_of(entries.cbegin(), entries.cend(), [&](const auto &e) { return e.value("path") == path; }))
                        entries.append(entry);
                }
            }
            prepareClassifications();
        });
    }
    bool metadataOnly(const QJsonObject &entry) const {
        if (policy == ContentPolicy::FullReplica || entry.value("kind") != "file") return false;
        const auto path = entry.value("path").toString();
        const auto local = store->record(path);
        const auto bytes = entry.value("size").toString().toLongLong();
        // A large gallery must not gate first connection. Its small identities
        // hydrate in bounded later rounds; model indexes remain immediately usable.
        const bool identity = desktopBatch.contains(path) || photoIdentities.contains(path)
            || (path.startsWith("models/") && path.endsWith("/model_index.json") && bytes <= 1024 * 1024);
        const bool pending = !local.isEmpty() && !local.contains("revision");
        // A previously selected resident file remains usable until the new
        // host payload is verified and published. An unselected remote-only
        // file still needs only its metadata during this round.
        const bool residentReplacement = local.value("kind") == "file"
            && (local.value("hash") != entry.value("hash") || local.value("size") != entry.value("size"))
            && store->resident(path);
        return !identity && !requested.contains(path) && !selectedClassifications.contains(path)
            && !pending && !residentReplacement && local.value("kind") != "directory";
    }
    bool hasLocalPayload(const QJsonObject &entry) const {
        if (entry.value("kind") != "file") return false;
        const auto path = entry.value("path").toString();
        const auto local = store->record(path);
        return local.value("kind") == "file" && local.value("hash") == entry.value("hash")
            && local.value("size") == entry.value("size") && store->resident(path);
    }
    void orderDownloads() {
        order(entries); metadataPublished = false;
        if (policy == ContentPolicy::FullReplica) return;
        QHash<QString, int> priorities;
        for (const auto &entry : entries) {
            const auto kind = entry.value("kind").toString(), path = entry.value("path").toString();
            priorities.insert(path, kind == "directory" ? 0 : kind != "file" ? 1
                : policy == ContentPolicy::DesktopReplica && path.endsWith(".iisacc.json", Qt::CaseInsensitive)
                    && !selectedClassifications.contains(path) && !requested.contains(path) ? 8
                : metadataOnly(entry) ? 2 : hasLocalPayload(entry) ? 3
                : selectedClassifications.contains(path) ? 4 : requested.contains(path) ? 5
                : desktopBatch.contains(path) && !path.endsWith(".iisacc.json", Qt::CaseInsensitive) ? 6 : 7);
        }
        // Keep structural ordering, then expose remote-only objects before
        // fetching identities or reconciling older local edits. Explicit pulls
        // must not queue behind an unrelated gallery's conflict payloads.
        std::stable_sort(entries.begin(), entries.end(), [&](const auto &a, const auto &b) {
            return priorities.value(a.value("path").toString()) < priorities.value(b.value("path").toString());
        });
    }
    bool publishMetadata() {
        if (policy == ContentPolicy::FullReplica || metadataPublished) return true;
        if (!store->publishStorageMap()) { finish(false, store->errorString()); return false; }
        metadataPublished = true; return true;
    }
    bool completeSelected() {
        if (policy == ContentPolicy::FullReplica || !requested.contains(current.value("path").toString())) return true;
        if (!store->publishStorageMap()) { finish(false, store->errorString()); return false; }
        // The requested original has already passed commit's size/hash check.
        // Its consumer need not wait for unrelated uploads or conflict copies.
        store->completeRequests(); return true;
    }
    bool beginNewUploads() {
        if (policy == ContentPolicy::FullReplica) return false;
        const auto initial = bootstrapState();
        if (!initial) return true;
        if (*initial) return false;
        QList<QJsonObject> fresh;
        for (const auto &entry : outgoing) {
            const auto kind = entry.value("kind").toString();
            const auto path = entry.value("path").toString();
            // A changing classification document must not repeatedly preempt
            // unrelated user files. It remains in the normal manifest/commit
            // pass; never advance the upload cursor for this early subset.
            if (policy == ContentPolicy::DesktopReplica && path.endsWith(".iisacc.json", Qt::CaseInsensitive)) continue;
            if ((kind == "directory" || kind == "file") && store->objectMetadata(path).isEmpty())
                fresh.append(entry);
        }
        if (fresh.isEmpty()) return false;
        order(fresh);
        std::stable_sort(fresh.begin(), fresh.end(), [](const auto &a, const auto &b) {
            const bool directoryA = a.value("kind") == "directory", directoryB = b.value("kind") == "directory";
            if (directoryA != directoryB) return directoryA;
            // A newly completed local output precedes older unsubmitted files.
            return !directoryA && a.value("sequence").toString().toLongLong() > b.value("sequence").toString().toLongLong();
        });
        // The complete outgoing manifest was already acknowledged. Send its
        // new objects without advancing either cursor past pending conflicts.
        earlyPush = true; entries = std::move(fresh); index = 0; pushNext(); return true;
    }
    void announceLocal(std::function<void()> done) {
        outgoing.clear(); pushThrough = pushCursor = pushed;
        QJsonObject base;
        {
            qint64 cursor = pushed, upper = 0, firstHeld = 0;
            while (true) {
                const auto page = store->changePage(cursor, upper, &base); if (!accepted(page)) return;
                upper = page.value("through").toString().toLongLong(); cursor = page.value("next").toString().toLongLong();
                const auto held=page.value("heldClassifications").toArray();
                for (const auto &e : page.value("entries").toArray()) {
                    const auto item=e.toObject();
                    if(held.contains(item.value("sequence"))) {
                        if(!firstHeld)firstHeld=item.value("sequence").toString().toLongLong();
                        continue;
                    }
                    outgoing.append(item);
                }
                if (outgoing.size() > 250000) { finish(false, "manifest_capacity"); return; }
                if (!page.value("more").toBool()) break;
            }
            pushThrough = upper;
            // The manifest may contain newer independent files. Do not claim
            // a local draft has been acknowledged or skip it on the next run.
            pushCursor = firstHeld ? firstHeld-1 : upper;
        }
        // After receiving the canonical revisions for a completed upload,
        // keep that receipt instead of replacing it with a redundant empty plan.
        if (!manifests || (outgoing.isEmpty() && snapshotAcknowledged)) { done(); return; }
        QCryptographicHash digest(QCryptographicHash::Sha256);
        for (const auto &entry : outgoing) {
            digest.addData(QJsonDocument(entry).toJson(QJsonDocument::Compact)); digest.addData(QByteArrayView("\n"));
        }
        manifestId = QString::fromLatin1(digest.result().toHex()); manifestIndex = 0; manifestReady = std::move(done);
        snapshot = {{"schema", 1}, {"id", QUuid::createUuid().toString(QUuid::WithoutBraces)},
            {"capturedAt", QString::number(QDateTime::currentMSecsSinceEpoch())},
            {"baseSequence", base.value("sequence")}, {"baseRevision", base.value("head")}};
        snapshotAcknowledged = false;
        announcePage();
    }
    void announcePage() {
        QJsonArray page; qint64 bytes = 0;
        const auto start = manifestIndex;
        while (manifestIndex < outgoing.size() && page.size() < 128) {
            const auto &entry = outgoing[manifestIndex]; const auto size = QJsonDocument(entry).toJson(QJsonDocument::Compact).size();
            if (bytes + size > 256 * 1024) break;
            page.append(entry); bytes += size; ++manifestIndex;
        }
        send({{"action", "manifest"}, {"manifest", manifestId}, {"replica", store->replicaId()},
              {"offset", QString::number(start)}, {"total", QString::number(outgoing.size())},
              {"after", QString::number(pushed)}, {"through", QString::number(pushThrough)}, {"entries", page}, {"snapshot", snapshot}}, [this](const auto &r) {
            if (!accepted(r)) return;
            const bool complete = manifestIndex == outgoing.size();
            if (r.value("manifest") != manifestId || r.value("next").toString() != QString::number(manifestIndex)
                || !r.value("complete").isBool() || r.value("complete").toBool() != complete) {
                finish(false, "invalid_manifest_acknowledgement"); return;
            }
            if (!complete) { announcePage(); return; }
            if (r.value("snapshot") != snapshot || !r.value("diff").isObject()) {
                finish(false, "invalid_snapshot_analysis"); return;
            }
            const auto done = std::move(manifestReady); manifestReady = {}; if (done) done();
        });
    }
    // Once both committed files are resident, bind only an affirmative host
    // assertion and verified transfer provenance. A missing classification is
    // not a file-transfer failure; a malformed affirmative assertion is.
    void finishPulledEntry() {
        const auto path = current.value("path").toString();
        const auto proceed = [this, path] {
            if (!completeSelected()) return;
            if (photoIdentities.contains(path)) hydratedPhotoIdentities.insert(path);
            ++index; schedule([this] { pullNext(); });
        };
        constexpr auto suffix = ".iisacc.json";
        const auto asset = path.endsWith(suffix) ? path.left(path.size() - qsizetype(sizeof(".iisacc.json") - 1)) : path;
        if (!classificationBinding || current.value("kind") != "file" || asset.endsWith(suffix)
            || !store->resident(asset + suffix) || !store->residentOrBindingCandidate(asset, peer)) { proceed(); return; }
        const auto bind = [this, asset, proceed](bool verified) {
            if(verified && reboundClassifications.contains(asset)) {proceed();return;}
            if (verified && !store->bindVerifiedClassification(peer, classificationProofs.value(asset))) {
                const auto error = store->errorString();
                if (error == "cancelled" || error == "invalid_classification_binding") { finish(false, error); return; }
            }
            proceed();
        };
        if (classificationProofs.contains(asset) && matchesClassification(asset, classificationProofs.value(asset))) {
            bind(true); return;
        }
        classificationProofs.remove(asset); requestClassification(asset, bind);
    }
    // Submit one explicit local draft only after importing the host's current
    // journal. A successful reply causes another pull; local acknowledgement
    // happens only after the accepted document has been rebound and recorded.
    void submitClassificationDraft(std::function<void()> done) {
        const auto pending=store->pendingClassificationProposal(peer);
        if(!pending.value("ok").toBool()) {finish(false,pending.value("error").toString("classification_edit_unavailable"));return;}
        if(!pending.value("pending").toBool()) {done();return;}
        if(!classificationEdits) {finish(false,"classification_edit_protocol_required");return;}
        const auto request=pending.value("request").toObject();
        if(request.value("action")!="classification.propose" || !revisionHash(request.value("operation").toString())) {
            finish(false,"invalid_classification_proposal");return;
        }
        send(request,[this,request](const auto &response) {
            if(!accepted(response))return;
            const auto encoded=request.value("candidate").toString().toLatin1();
            const auto decoded=QByteArray::fromBase64Encoding(encoded,QByteArray::AbortOnBase64DecodingErrors);
            const auto context=digest(json({{"scope",store->accountScope()},{"container",request.value("container")},{"authority",request.value("authority")}}));
            const auto receipt=digest(json({{"operation",request.value("operation")},{"context",context},
                {"assetRevision",request.value("assetRevision")},{"documentRevision",response.value("documentRevision")},
                {"documentHash",decoded?digest(decoded.decoded):QString()}}));
            if(!decoded || response.value("operation")!=request.value("operation") ||
               !revisionHash(response.value("documentRevision").toString()) || response.value("receipt")!=receipt) {
                finish(false,"invalid_classification_receipt");return;
            }
            entries.clear();page(pulled,0);
        });
    }
    void rescanAndUpload() {
        if (!store->scan()) { finish(false, store->errorString()); return; }
        submitClassificationDraft([this] {
            announceLocal([this] { entries = outgoing; through = pushCursor; index = 0; order(entries); pushNext(); });
        });
    }
    void pullNext() {
        if (!active) return;
        if (index >= entries.size()) {
            if (!publishMetadata()) return;
            if (selectionOnly) {
                selectionOnly = false;
                entries.clear(); index = 0;
                transferSlice.invalidate(); transferredInSlice = false;
                if (!store->scan()) { finish(false, store->errorString()); return; }
                page(pulled, 0);
                return;
            }
            if (beginNewUploads()) return;
            qint64 confirmedHead = 0;
            if (!nonnegative(store->namespaceState().value("sequence"), &confirmedHead)
                || confirmedHead > MaxSequence || confirmedHead < through) {
                finish(false, "invalid_namespace_state"); return;
            }
            // A journal response can already contain revisions newer than the
            // bounded changes page. Do not announce an initial mirror as ready
            // until those known revisions have their own changes round.
            const bool caughtUp = through == pulled && entries.isEmpty() && confirmedHead == through;
            pulled = through;
            if (!store->savePeerState(peer, remoteId, remoteContainer, pulled, pushed)) { finish(false, store->errorString()); return; }
            entries.clear();
            const auto initial = bootstrapState();
            if (!initial) return;
            if (*initial) {
                // Rescan the host after the bounded snapshot. Updates made
                // during a download must arrive before the mirror is usable.
                if (!caughtUp) { page(pulled, 0); return; }
                if (!store->completeBootstrap()) { finish(false, store->errorString()); return; }
                const QPointer<Synchronizer> guard(q); const auto revision = generation;
                const auto binding = store->binding();
                if (!store->errorString().isEmpty()) { finish(false, store->errorString()); return; }
                observe([&] { emit q->mirrorChanged(binding); });
                if (!Private::isCurrentRun(guard, revision)) return;
                observe([&] { emit q->hostValidated(peer); });
                if (!Private::isCurrentRun(guard, revision)) return;
            }
            rescanAndUpload(); return;
        }
        // Metadata-first consumers still need the per-item request and photo
        // notifications. A full replica can retire a group of identical local
        // proposals without requesting bytes or publishing progress twice.
        if (policy == ContentPolicy::FullReplica && index + 1 < entries.size()) {
            const auto confirmed = store->confirmMatchingFiles(peer, entries, index);
            if (!confirmed) { finish(false, store->errorString()); return; }
            if (*confirmed) {
                index += *confirmed;
                schedule([this] { pullNext(); });
                return;
            }
        }
        current = entries[index];
        const auto currentPath=current.value("path").toString();
        constexpr auto suffix=".iisacc.json";
        if(classificationBinding && current.value("kind")=="file" && currentPath.endsWith(suffix) && store->resident(currentPath)) {
            const auto asset=currentPath.left(currentPath.size()-qsizetype(sizeof(".iisacc.json")-1));
            if(store->resident(asset) && (!classificationProofs.contains(asset) || !matchesClassification(asset,classificationProofs.value(asset)))
               && !classificationAttempts.contains(asset)) {
                classificationProofs.remove(asset);classificationAttempts.insert(asset);
                requestClassification(asset,[this](bool) {schedule([this] {pullNext();});});return;
            }
        }
        if (metadataOnly(current)) {
            QList<QJsonObject> batch{current};
            if (!currentPath.endsWith(suffix, Qt::CaseInsensitive)) {
                while (batch.size() < Replica::MetadataBatchLimit && index + batch.size() < entries.size()) {
                    const auto &candidate = entries.at(index + batch.size());
                    if (candidate.value("path").toString().endsWith(suffix, Qt::CaseInsensitive)
                        || !metadataOnly(candidate)) break;
                    batch.append(candidate);
                }
            }
            const bool saved = batch.size() == 1 ? store->acceptMetadata(peer, current)
                                                 : store->acceptMetadataBatch(peer, batch);
            if (!saved) { finish(false, store->errorString()); return; }
            index += batch.size(); schedule([this] { pullNext(); }); return;
        }
        const bool localPayload = policy != ContentPolicy::FullReplica && hasLocalPayload(current);
        if (current.value("kind") == "file" && !localPayload) {
            if (!publishMetadata()) return;
            if (!requested.contains(current.value("path").toString())
                && !selectedClassifications.contains(current.value("path").toString()) && beginNewUploads()) return;
        }
        QJsonObject begin{{"action","begin"},{"entry",current}};
        if(currentPath.endsWith(suffix)) {
            const auto asset=currentPath.left(currentPath.size()-qsizetype(sizeof(".iisacc.json")-1));
            if(classificationProofs.contains(asset) && matchesClassification(asset,classificationProofs.value(asset)))
                begin.insert("classification",classificationProofs.value(asset));
        }
        if (selectionOnly && requested.contains(currentPath)) begin.insert("expectedVersion", current.value("version"));
        const auto r = store->handle(peer, begin);
        if (!accepted(r)) return;
        if (r.value("complete").toBool()) {
            finishPulledEntry(); return;
        }
        if (!publishMetadata()) return;
        if (!nonnegative(r.value("offset"), &offset) || offset > current.value("size").toString().toLongLong()) { finish(false, "invalid_transfer_offset"); return; }
        pullChunk();
    }
    void schedule(std::function<void()> action) {
        const auto revision = generation; QPointer<Synchronizer> guard(q);
        QTimer::singleShot(0, q, [guard, revision, action = std::move(action)] {
            Private::step(guard, revision, action);
        });
    }
    bool refreshBetweenChunks() {
        if (!transferSlice.isValid()) transferSlice.start();
        if (!transferredInSlice || !transferSlice.hasExpired(1000)) return false;
        // Keep partial payloads on disk and cursors uncommitted. A fresh bounded
        // snapshot lets new small edits/deletions precede the resumed bulk file.
        transferSlice.invalidate(); transferredInSlice = false;
        entries.clear(); outgoing.clear(); index = 0; earlyPush = false;
        const auto initial = bootstrapState();
        if (!initial) return true;
        if (!*initial && !store->scan()) { finish(false, store->errorString()); return true; }
        page(pulled, 0);
        return true;
    }
    // First adoption already rechecks the host before publishing readiness.
    // Finish a short tail of whole files rather than replaying the directory
    // plan after each slow response. Never defer a partial or bulk transfer.
    bool boundedInitialTail() const {
        if (!initialFullDownload || offset != 0 || entries.size() - index > 16) return false;
        qint64 remaining = Replica::ChunkBytes;
        for (auto i = index; i < entries.size(); ++i) {
            const auto &entry = entries.at(i);
            qint64 bytes = 0;
            if (entry.value("kind") != "file" || !nonnegative(entry.value("size"), &bytes) || bytes > remaining)
                return false;
            remaining -= bytes;
        }
        return true;
    }
    void pullChunk() {
        const auto path = current.value("path").toString();
        const auto selectedAsset = selectedClassifications.contains(path) ? path.left(path.size() - qsizetype(sizeof(".iisacc.json") - 1)) : path;
        if (policy != ContentPolicy::FullReplica && requested.contains(selectedAsset)
            && !store->requestedPaths().contains(selectedAsset)) {
            // Cancellation takes effect after the current bounded window. A
            // completed private part must not become an original after cancel.
            ++index; schedule([this] { pullNext(); }); return;
        }
        const auto size = current.value("size").toString().toLongLong();
        if (offset == size) {
            QJsonObject commit{{"action","commit"},{"entry",current}};
            constexpr auto suffix=".iisacc.json";
            if(path.endsWith(suffix)) {
                const auto asset=path.left(path.size()-qsizetype(sizeof(".iisacc.json")-1));
                if(classificationProofs.contains(asset) && matchesClassification(asset,classificationProofs.value(asset)))
                    commit.insert("classification",classificationProofs.value(asset));
            }
            if (selectionOnly && requested.contains(path)) commit.insert("expectedVersion",current.value("version"));
            const auto result=store->handle(peer,commit);
            if (!accepted(result)) return;
            if(result.value("classificationRebound").toBool() && path.endsWith(suffix))
                reboundClassifications.insert(path.left(path.size()-qsizetype(sizeof(".iisacc.json")-1)));
            finishPulledEntry(); return;
        }
        // The response version, bounded window, cancellation and commit
        // checks remain mandatory. Do not restart a selected model every second.
        const bool explicitModel = policy != ContentPolicy::FullReplica
            && selectedAsset.startsWith("models/") && requested.contains(selectedAsset);
        // A gallery round already yields after at most 16 identities. Restarting
        // its namespace for each small, single-window file can starve the batch.
        const bool boundedIdentity = !offset && size <= qMin<qint64>(512 * 1024, window * Replica::ChunkBytes)
            && photoIdentities.contains(path);
        if (!explicitModel && !boundedIdentity && !boundedInitialTail() && refreshBetweenChunks()) return;
        const auto start = offset;
        const bool joinWindow = explicitModel && path == selectedAsset && !path.endsWith(".iisacc.json", Qt::CaseInsensitive);
        pendingChunks = int(qMin<qint64>(window, (size - start + Replica::ChunkBytes - 1) / Replica::ChunkBytes));
        for (int i = 0; i < pendingChunks; ++i) {
            const auto position = start + i * Replica::ChunkBytes;
            send({{"action", "read"}, {"entry", current}, {"offset", QString::number(position)}}, [this, size, position, joinWindow](const auto &r) {
                if (!accepted(r)) return;
                const auto bytes = QByteArray::fromBase64Encoding(r.value("data").toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors); qint64 received;
                if (!bytes || bytes.decoded.size() != qMin(Replica::ChunkBytes, size - position)
                    || !nonnegative(r.value("offset"), &received) || received != position || r.value("version") != current.value("version")) {
                    finish(false, "invalid_download_chunk"); return;
                }
                receivedChunks.insert(position, bytes.decoded); --pendingChunks;
                // The selected model is restartable at a durable window boundary.
                // Validate each response above, then append up to four replies in
                // offset order with one lock, free-space check and disk flush.
                if (joinWindow && pendingChunks) return;
                while (active && receivedChunks.contains(offset)) {
                    auto chunk = receivedChunks.take(offset);
                    if (joinWindow) {
                        while (receivedChunks.contains(offset + chunk.size()))
                            chunk.append(receivedChunks.take(offset + chunk.size()));
                        if (!receivedChunks.isEmpty()) { finish(false, "invalid_download_chunk"); return; }
                    }
                    const QJsonObject request{{"action", "chunk"}, {"entry", current}, {"offset", QString::number(offset)}};
                    if (!accepted(store->handleRequest(peer, request, false, nullptr, &chunk))) return;
                    offset += chunk.size(); transferredInSlice = true;
                    const QPointer<Synchronizer> guard(q); const auto revision = generation;
                    observe([&] { emit q->progress(current.value("path").toString(), offset, size); });
                    if (!Private::isCurrentRun(guard, revision)) return;
                }
                if (active && !pendingChunks) schedule([this] { pullChunk(); });
            });
        }
    }
    void pushNext() {
        if (!active) return;
        if (index >= entries.size()) {
            if (earlyPush) {
                earlyPush = false; entries.clear();
                // Receive the authority's acknowledgement before returning to
                // unrelated reconciliation. The old pull cursor stays intact.
                page(pulled, 0); return;
            }
            if (!snapshotAcknowledged) { acknowledgeSnapshot([this] { pushNext(); }); return; }
            pushed = through;
            const bool ok = store->savePeerState(peer, remoteId, remoteContainer, pulled, pushed);
            if (!ok) { finish(false, store->errorString()); return; }
            // An upload is only a proposal. Completion includes the authority's
            // resulting revision, including its conflict decision, back on disk.
            if (!entries.isEmpty()) { entries.clear(); page(pulled, 0); return; }
            finish(true); return;
        }
        current = entries[index];
        QJsonObject begin{{"action","begin"},{"entry",current}};
        const auto size=current.value("size").toString().toLongLong();
        const bool inlined=inlineBytes>0&&current.value("kind")=="file"&&size<=inlineBytes;
        if(inlined) {
            const auto data=store->handle(peer,{{"action","read"},{"entry",current},{"offset","0"}});
            if(!accepted(data))return;
            const auto bytes=QByteArray::fromBase64Encoding(data.value("data").toString().toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
            if(!bytes||bytes.decoded.size()!=size){finish(false,"invalid_local_chunk");return;}
            begin.insert("action","commit");
            begin.insert("inlineData",data.value("data"));
        }
        send(begin, [this,inlined,size](const auto &r) {
            if (!accepted(r)) return;
            if (r.value("complete").toBool()) {
                if (inlined && size > 0) {
                    transferredInSlice = true;
                    const QPointer<Synchronizer> guard(q); const auto revision = generation;
                    observe([&] { emit q->progress(current.value("path").toString(), size, size); });
                    if (!Private::isCurrentRun(guard, revision)) return;
                }
                ++index;pushNext();return;
            }
            if(inlined){finish(false,"invalid_inline_acknowledgement");return;}
            if (current.value("kind") != "file" || !nonnegative(r.value("offset"), &offset) || offset > current.value("size").toString().toLongLong()) { finish(false, "invalid_transfer_offset"); return; }
            pushChunk();
        });
    }
    void pushChunk() {
        const auto size = current.value("size").toString().toLongLong();
        if (offset == size) {
            send({{"action", "commit"}, {"entry", current}}, [this](const auto &r) { if (accepted(r)) { ++index; pushNext(); } }); return;
        }
        if (refreshBetweenChunks()) return;
        const auto start = offset;
        pendingChunks = int(qMin<qint64>(window, (size - start + Replica::ChunkBytes - 1) / Replica::ChunkBytes));
        for (int i = 0; i < pendingChunks; ++i) {
            const auto position = start + i * Replica::ChunkBytes;
            const auto r = store->handle(peer, {{"action", "read"}, {"entry", current}, {"offset", QString::number(position)}});
            if (!accepted(r)) return;
            const auto bytes = QByteArray::fromBase64Encoding(r.value("data").toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
            if (!bytes || bytes.decoded.size() != qMin(Replica::ChunkBytes, size - position)) { finish(false, "invalid_local_chunk"); return; }
            const auto next = position + bytes.decoded.size();
            send({{"action", "chunk"}, {"entry", current}, {"offset", QString::number(position)}, {"data", r.value("data")}}, [this, position, next, size](const auto &reply) {
                if (!accepted(reply)) return;
                if (reply.value("offset").toString() != QString::number(next)) { finish(false, "invalid_upload_acknowledgement"); return; }
                acknowledgedChunks.insert(position, next); --pendingChunks;
                while (active && acknowledgedChunks.contains(offset)) {
                    offset = acknowledgedChunks.take(offset); transferredInSlice = true;
                    const QPointer<Synchronizer> guard(q); const auto revision = generation;
                    observe([&] { emit q->progress(current.value("path").toString(), offset, size); });
                    if (!Private::isCurrentRun(guard, revision)) return;
                }
                if (active && !pendingChunks) schedule([this] { pushChunk(); });
            });
        }
    }
};
Synchronizer::Synchronizer(Replica *replica, QObject *parent) : QObject(parent), d(std::make_unique<Private>(this, replica)) {}
Synchronizer::~Synchronizer() { d->retiring = true; stop(); }
bool Synchronizer::busy() const { return d->active; }
quint64 Synchronizer::callbackFailureCount() const noexcept { return d->callbackFailures; }
Status &Synchronizer::status() { return d->status.status(); }
bool Synchronizer::setContentPolicy(ContentPolicy policy) {
    if (d->active) return false;
    d->policy = policy; return true;
}
bool Synchronizer::setMergeInitialLocalFiles(bool enabled) {
    if (d->active) return false;
    d->mergeInitialLocalFiles = enabled; return true;
}
bool Synchronizer::setTransferWindow(int chunks) {
    if (d->active || chunks < 1 || chunks > 4) return false;
    d->configuredWindow = chunks; return true;
}
bool Synchronizer::start(const QString &peer) {
    if (d->retiring || d->active || !d->store || !d->store->isOpen() || peer.isEmpty()) return false;
    d->active = true; ++d->generation; d->peer = peer; d->entries.clear();
    d->snapshot = {}; d->snapshotAcknowledged = false; d->status.publish(StatusCode::InProgress);
    d->transferSlice.invalidate(); d->transferredInSlice = false; d->initialFullDownload = false;
    d->previewsDone = false; d->previews = {}; d->previewIndex = 0;
    d->photoIdentities.clear(); d->hydratedPhotoIdentities.clear();
    d->pulled = 0; d->pushed = 0; d->advertisedHead = 0; d->advertisedRevision.clear(); d->describe(); return true;
}
void Synchronizer::setExpectedHost(QString host, QString container) {
    const QPointer<Synchronizer> guard(this);
    stop();
    if (!guard || guard->d->active) return;
    d->expectedHost = std::move(host); d->expectedContainer = std::move(container);
}
void Synchronizer::stop() { if (d->active) d->finish(false, "cancelled"); }
void Synchronizer::receive(const QString &requestId, const QJsonObject &response) {
    if (!d->active || !d->requests.contains(requestId)) return;
    const auto request = d->requests.value(requestId);
    if (!response.value("ok").toBool()) { d->finish(false, response.value("error").toString("transport_failed")); return; }
    if (response.value("pending").toBool()) {
        const auto revision = d->generation; QPointer<Synchronizer> guard(this);
        const auto delay = request->pollDelay; request->pollDelay = qMin(100, delay * 2);
        QTimer::singleShot(delay, this, [guard, revision, requestId] {
            Private::step(guard, revision, [&] { guard->d->transmit(requestId); });
        }); return;
    }
    if (!response.value("result").isObject()) { d->finish(false, "invalid_sync_response"); return; }
    d->requests.remove(requestId); d->armRequestDeadline();
    if (qEnvironmentVariableIntValue("SOCIETY_SYNC_TRACE") == 1) {
        // A custom message sink may stop or replace the active sync inline.
        const QPointer<Synchronizer> guard(this);
        const auto revision = d->generation;
        (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
            qInfo("Society sync request action=%s elapsed_ms=%lld",qPrintable(request->envelope.value("message").toObject().value("action").toString()),
                120000-(request->deadline-d->requestClock.elapsed()));
        });
        if (!guard || revision != d->generation) return;
    }
    const auto done = std::move(request->callback);
    if (done) Private::step(this, d->generation, [&] { done(response.value("result").toObject()); });
}
}
