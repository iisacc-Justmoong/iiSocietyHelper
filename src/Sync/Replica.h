#pragma once
#include "iiSocietyHelper/Export.h"
#include <QJsonObject>
#include <QJsonArray>
#include <QList>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>

namespace iiSocietyHelper::Sync {
class ObjectProvider;
class Synchronizer;
// One local container replica, used on one thread. Its SQLite journal is local
// bookkeeping, never a file to replicate. Call handle only on an authenticated
// Society channel; Controller supplies that boundary and runs I/O off the UI.
class IISOCIETYHELPER_EXPORT Replica final {
public:
    static constexpr qint64 InlineBytes = 64 * 1024;
    Replica();
    ~Replica();
    Replica(const Replica &) = delete;
    Replica &operator=(const Replica &) = delete;
    bool open(const QString &container, const QString &accountScope);
    void close();
    bool isOpen() const;
    QString errorString() const;
    QString containerId() const;
    QString replicaId() const;
    QString accountScope() const;
    void setCancellation(std::function<bool()> cancelled);
    // Owner-thread diagnostic over this replica's lifetime. A failed
    // cancellation decision cancels that operation. A failed progress
    // notification never changes the bytes being verified.
    [[nodiscard]] quint64 callbackFailureCount() const noexcept;
    // A controller-owned token interrupts long provider verification when the
    // account, authorized peers, or replica lifetime changes. The caller owns
    // the stop source; setting a token does not start or cancel any work.
    void setVerificationStopToken(std::stop_token cancellation);
    void setVerificationProgress(std::function<void(const QString &, qint64, qint64)> progress);
    // Called only after the app's authenticated host descriptor handshake.
    // First adoption archives the former independent contents, then changes
    // the logical UUID. Uploads remain disabled until completeBootstrap().
    bool bindHost(const QString &peer, const QString &replica, const QString &container, bool replaceHost = false);
    // An authenticated first join may retain the local working files as
    // proposals. Replacing an existing host always retains the old recovery
    // behavior; the caller must verify the host and container before choosing it.
    bool bindHost(const QString &peer, const QString &replica, const QString &container,
                  bool replaceHost, bool mergeInitialLocalFiles);
    // Index retained files before the first remote snapshot. A durable marker
    // makes interruption safe and prevents rescanning partially pulled metadata.
    bool prepareInitialLocalFiles();
    // Inspect errorString() when false before treating the replica as ready.
    // An unavailable or replaced journal never authorizes a host operation.
    bool bootstrapping() const;
    bool completeBootstrap();
    QJsonObject binding() const;
    static QJsonObject binding(const QString &containerPath);
    static QString primaryHost(const QString &containerPath, const QString &scope);
    static bool claimPrimaryHost(const QString &containerPath, const QString &scope, const QString &device);
    // Small verified batches commit independently. Cancellation retains completed
    // hashes; deletion reconciliation runs only after the full walk succeeds.
    bool scan();
    bool publishStorageMap();
    // Accept host metadata without removing a locally resident payload. A
    // differing resident version requires verified transfer and publication;
    // independently changed files are left for observation and reconciliation.
    bool acceptMetadata(const QString &peer, const QJsonObject &record);
    bool resident(const QString &path) const;
    QStringList requestedPaths();
    void completeRequests();
    QJsonArray missingPhotoIdentities() const;
    QJsonArray missingPreviews() const;
    bool savePreview(const QJsonObject &entry, const QJsonObject &response);
    // Confirmed namespace metadata is distinct from the device's working files.
    // Only the authority appends revisions; a mirror imports its host's journal.
    QJsonObject namespaceState() const;
    QJsonObject objectMetadata(const QString &path) const;
    // Accept a host's classification assertion only after the authenticated
    // caller has received it on peer's channel. The local journal, actual host
    // materialization and current files are rechecked before provider binding.
    bool bindVerifiedClassification(const QString &peer, const QJsonObject &assertion);
    QJsonObject revision(const QString &id) const;
    QJsonObject journal(qint64 after = 0, qint64 through = 0);
    bool acceptJournal(const QString &peer, const QJsonObject &page);
    // Add verified backing copies without changing logical object identity.
    // Restore only a missing projection; never overwrite a pending local edit.
    bool placeObject(const QString &path, ObjectProvider &provider);
    bool restoreObject(const QString &path, ObjectProvider &provider);
    QJsonObject record(const QString &path) const;
    QJsonObject changes(qint64 after = 0, qint64 through = 0);
    // drive.describe/catalog/list/stat/inspect/read/write/mkdir use this same authorized
    // channel. Paths are logical section keys, never host filesystem addresses.
    // inspect transfers provider file information in version-pinned chunks,
    // independently of the original payload or replication index.
    QJsonObject handle(const QString &peer, const QJsonObject &request);
    // Optional expectedVersion on begin/chunk/commit pins a targeted hydration
    // to the current local revision under the operation lock. Stale revisions
    // and unindexed physical edits fail before changing the public file.
    // A controller with a background indexer serves the latest committed snapshot
    // without starting an expensive scan on the replication worker.
    QJsonObject handle(const QString &peer, const QJsonObject &request, bool refreshIndex);
    QJsonObject peerState(const QString &peer) const;
    // Latest fully applied, host-acknowledged snapshot from this authenticated peer.
    QJsonObject lastSnapshot(const QString &peer) const;
    bool savePeerState(const QString &peer, const QString &replica, const QString &container,
                       qint64 pulled, qint64 pushed);
    static bool validRecord(const QJsonObject &record);
    static constexpr qint64 ChunkBytes = 256 * 1024;
private:
    friend class Synchronizer;
    QJsonArray missingDesktopFiles() const;
    // A Windows stamp change can justify asking for a proof, never accepting it.
    bool residentOrBindingCandidate(const QString &path, const QString &peer) const;
    friend class SyncWorker;
    // The worker retains this lease for the synchronous call only. Check it
    // again after lock acquisition, before recovery, indexing or publication.
    // Direct authenticated callers own admission at the public entry point.
    QJsonObject handleRequest(const QString &peer, const QJsonObject &request, bool refreshIndex,
                              const std::atomic_bool *authority, const QByteArray *localBytes = nullptr);
    // Prepare one bounded, revision-pinned draft for this authenticated host.
    // No candidate is acknowledged until its host-confirmed rebind completes.
    QJsonObject pendingClassificationProposal(const QString &peer);
    // Compare a host's complete bounded changes against this mirror's already
    // accepted authority journal. This reads no payloads and changes neither
    // the receive cursor nor the public filesystem. Call on the owning thread.
    bool verifyHostChanges(const QString &peer, qint64 after, qint64 through,
                           const QList<QJsonObject> &received, QJsonObject *unchangedCheckpoint);
    // Capture the upload page and its namespace base in the same read snapshot.
    QJsonObject changePage(qint64 after, qint64 through, QJsonObject *manifestBase);
    // Admit only contiguous, non-companion metadata under a single operation
    // lock. A failed row rolls back the group and leaves the peer cursor alone.
    static constexpr qsizetype MetadataBatchLimit = 16;
    bool acceptMetadataBatch(const QString &peer, const QList<QJsonObject> &incoming);
    bool acceptMetadataLocked(const QString &peer, const QJsonObject &incoming);
    // Confirm a bounded prefix of unchanged, already resident proposals. No
    // payload writes or cursor changes. Zero resumes the ordinary merge path,
    // nullopt rolls the group back and leaves the cursor retryable.
    std::optional<qsizetype> confirmMatchingFiles(const QString &peer,
        const QList<QJsonObject> &received, qsizetype first);
    class Private;
    std::unique_ptr<Private> d;
};
}
