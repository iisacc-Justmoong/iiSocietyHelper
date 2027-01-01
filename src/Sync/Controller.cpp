#include "../Core/Diagnostic.h"
#include "Controller.h"
#include <QElapsedTimer>
#include <QDebug>
#include "Synchronizer.h"
#include "ObjectProvider.h"
#include "WatchPaths.h"
#include "IdleSchedule_p.h"
#include <SharedStorage.h>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QPointer>
#include <QSet>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <atomic>
#include <limits>
#include <stop_token>
#include <utility>
#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

namespace iiSocietyHelper::Sync {
namespace {
qsizetype watchPathLimit() {
    qsizetype limit = 8192;
#ifdef Q_OS_UNIX
    struct rlimit descriptors{};
    if (getrlimit(RLIMIT_NOFILE, &descriptors) == 0 && descriptors.rlim_cur != RLIM_INFINITY)
        limit = qsizetype(qMin<rlim_t>(8192, descriptors.rlim_cur / 8));
#endif
#if defined(Q_OS_IOS) || defined(Q_OS_ANDROID)
    limit = qMin<qsizetype>(limit, 128);
#endif
    return limit;
}
}
// One lease represents a peer's current authorization tenure. The owner
// thread revokes it; queued worker attempts only read the atomic flag.
using PeerAuthority = std::shared_ptr<std::atomic<bool>>;
class ProviderWorker final : public QObject {
    Q_OBJECT
signals:
    void finished(bool success, QString error);
};
class SyncWorker final : public QObject {
    Q_OBJECT
public:
    std::shared_ptr<std::atomic<quint64>> cancellation;
    std::shared_ptr<std::atomic<quint64>> inspection;
    quint64 generation = 0;
    std::unique_ptr<Replica> store;
    Synchronizer *sync = nullptr;
    QTimer *timer = nullptr;
    QTimer *changedFiles = nullptr;
    QTimer *archiveTimer = nullptr;
    QFileSystemWatcher *watcher = nullptr;
    QString container;
    QString primaryClaim;
    bool pending = false, hostAccess = false;
    Synchronizer::ContentPolicy policy = Synchronizer::ContentPolicy::MetadataFirst;
    bool mergeInitialLocalFiles = false;
    QElapsedTimer verificationTimer;
    QStringList hosts, queue;
    QJsonObject namespaceSnapshot;
    QThread *indexThread = nullptr;
    std::shared_ptr<std::atomic<bool>> indexCancelled;
    std::shared_ptr<std::stop_source> providerCancellation;
    QThread *archiveThread = nullptr;
    bool archivePending = false;
    bool indexDirty = true;
    QElapsedTimer indexRefresh;
#ifdef Q_OS_WIN
    QElapsedTimer watchAge;
    bool watchesDirty = true;
    bool contentWatched = false;
    bool roundActive = false;
    QString requestDirectory;
    QJsonObject pollBinding;
#endif
    ~SyncWorker() override { stopIndexing(); }
    void stopIndexing() {
        if (archiveTimer) archiveTimer->stop();
        archivePending = false;
        if (archiveThread) {
            providerCancellation->request_stop(); auto task = archiveThread; archiveThread = nullptr;
            task->wait(); delete task; providerCancellation.reset();
        }
        if (!indexThread) return;
        indexCancelled->store(true);
        auto task = indexThread; indexThread = nullptr;
        task->wait(); delete task; indexCancelled.reset();
    }
    void archiveFiles() {
        // Namespace publication and active transfers take priority over a new
        // background archive. Direct SDK writes still record synchronously.
        if (!store || !store->isOpen()) return;
        if (indexThread || sync->busy() || !queue.isEmpty() || changedFiles->isActive()) {
            archiveTimer->start(); return;
        }
        if (archiveThread) { archivePending = true; return; }
        const auto revision = generation; const auto root = container;
        const auto stop = providerCancellation = std::make_shared<std::stop_source>();
        struct Result { bool ok = false; QString error; }; const auto result = std::make_shared<Result>();
        auto task = QThread::create([root, stop, result] {
            // Publish a result through the existing finished connection even
            // when an I/O adapter throws. No exception may escape QThread.
            try {
                const auto storage = iiSocietyContainer::SharedStorage::open(root, &result->error);
                result->ok = storage && storage->reconcileFiles(&result->error, stop->get_token());
            } catch (...) {
                result->ok = false;
                result->error = QStringLiteral("provider_reconciliation_failed");
            }
        });
        archiveThread = task; task->setParent(this); task->setObjectName("iiSocietyHelper::Provider-intake");
        connect(task, &QThread::finished, this, [this, task, revision, result] {
            if (archiveThread != task || generation != revision) return;
            archiveThread = nullptr; providerCancellation.reset(); task->deleteLater();
            if (cancellation->load() != revision || !store || !store->isOpen()) return;
            if (!result->ok) emit status(generation, true, false, result->error);
            if (std::exchange(archivePending, false)) archiveTimer->start();
        });
        task->start(QThread::LowPriority);
    }
    void indexHost() {
        if (indexThread || !store || !store->isOpen()) return;
        if (!indexDirty && indexRefresh.isValid() && indexRefresh.elapsed() < 30000) return;
        indexDirty = false; indexRefresh.start();
        const auto revision = generation;
        const auto root = container, account = store->accountScope();
        const auto cancelled = cancellation;
        const auto stopped = indexCancelled = std::make_shared<std::atomic<bool>>(false);
        struct Result { bool ok = false; QString error; };
        const auto result = std::make_shared<Result>();
        auto task = QThread::create([this, revision, root, account, cancelled, stopped, result] {
            try {
                QElapsedTimer progressTimer;
                Replica indexer;
                indexer.setCancellation([=] { return stopped->load() || cancelled->load() != revision; });
                indexer.setVerificationProgress([this, revision, &progressTimer](const QString &path, qint64 done, qint64 total) {
                    if (!done || done == total || !progressTimer.isValid() || progressTimer.elapsed() >= 100) {
                        progressTimer.start(); emit verificationProgress(revision, path, done, total);
                    }
                });
                result->ok = indexer.open(root, account) && indexer.binding().isEmpty()
                    && indexer.errorString().isEmpty() && indexer.scan();
                result->error = indexer.errorString();
            } catch (...) {
                result->ok = false;
                result->error = QStringLiteral("sync_index_failed");
            }
        });
        indexThread = task; task->setParent(this); task->setObjectName("iiSocietyHelper::Sync-indexer");
        connect(task, &QThread::finished, this, [this, task, revision, result] {
            if (indexThread != task || generation != revision) return;
            indexThread = nullptr; indexCancelled.reset(); task->deleteLater();
            if (cancellation->load() != revision || !store || !store->isOpen()) return;
            const bool ok = result->ok && store->publishStorageMap();
            if (!ok) { indexDirty = true; resumePolling(); }
            const auto error = result->ok ? store->errorString() : result->error;
            refreshWatches();
            if (ok) publishNamespace();
            emit status(generation, true, false, ok ? QString() : error);
            // RAW archival has an independent, coalesced I/O owner. Keeping
            // this out of the indexer lets the next local edit commit at once.
            if (ok) archiveTimer->start();
        });
        task->start();
    }
    bool pinPrimary() {
        if (primaryClaim.isEmpty()) return true;
        if (!store || !store->isOpen() || !Replica::claimPrimaryHost(container, store->accountScope(), primaryClaim)) return false;
        primaryClaim.clear(); return true;
    }
    void handleJob(quint64 revision, QString key, QString peer, QJsonObject message, qint64 deadline,
                   PeerAuthority authority, int delay=1) {
        if(generation!=revision||cancellation->load()!=revision)return;
        // A transient lock retry must not turn an earlier authorization into
        // permission to start after that peer was removed and reconnected.
        // Operations already executing may finish; their result stays cached.
        if(!authority || !authority->load(std::memory_order_acquire)) {
            emit result(revision,key,{{"ok",false},{"error","sync_peer_not_authorized"}});return;
        }
        if(QDateTime::currentMSecsSinceEpoch()>=deadline){emit result(revision,key,{{"ok",false},{"error","sync_request_timeout"}});return;}
        if (!store || !store->isOpen() || !pinPrimary()) {
            emit result(revision, key, {{"ok", false}, {"error", "primary_host_unavailable"}});
            return;
        }
        // Admission, including the host-only role check, belongs to the
        // replica that owns the pinned request and its journal.
        const auto response = store->handleRequest(peer, message, false, authority.get());
        // This error is returned before Replica performs any operation. Keep
        // the same idempotency token pending rather than caching a transient
        // lock collision and restarting the whole protocol on the next tick.
        if(response.value("error")=="sync_store_busy"&&QDateTime::currentMSecsSinceEpoch()<deadline) {
            QTimer::singleShot(delay,this,[this,revision,key,peer,message,deadline,authority,delay] {
                handleJob(revision,key,peer,message,deadline,authority,qMin(50,delay*2));
            });return;
        }
        if(response.value("ok").toBool()&&(message.value("action")=="drive.write"||message.value("action")=="drive.mkdir"
            ||message.value("action")=="classification.propose")) {
            store->publishStorageMap();publishNamespace();indexDirty=true;resumePolling();
        }
        emit result(revision,key,response);
    }
    // Only a successfully read, unchanged namespace can qualify for idle
    // scheduling. Never use an old snapshot to admit sync or storage work.
    bool publishNamespace() {
        const auto state = store->namespaceState();
        if (state.isEmpty()) return false;
        if (state == namespaceSnapshot) return true;
        namespaceSnapshot = state;
        emit namespaceChanged(generation, state);
        return false;
    }
    void resumePolling() {
#ifdef Q_OS_WIN
        roundActive = true;
        if (timer && timer->interval() != 1000) timer->setInterval(1000);
#endif
    }
    void schedulePoll(bool unchanged) {
#ifdef Q_OS_WIN
        if (policy != Synchronizer::ContentPolicy::DesktopReplica || !queue.isEmpty()) return;
        const bool busy = pending || changedFiles->isActive() || roundActive || indexThread || hosts.size() > 1;
        const bool watched = contentWatched && (hosts.isEmpty() || !requestDirectory.isEmpty());
        timer->start(detail::desktopPollDelay(timer->interval(), unchanged, busy, watched));
        roundActive = false;
#else
        (void)unchanged;
#endif
    }
    void initialize() {
        store = std::make_unique<Replica>(); sync = new Synchronizer(store.get(), this); timer = new QTimer(this);
        if (qEnvironmentVariableIntValue("SOCIETY_SYNC_TRACE") == 1)
            (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
                qInfo("Society sync: watcher budget=%lld", qlonglong(watchPathLimit()));
            });
        sync->setContentPolicy(policy);
        sync->setMergeInitialLocalFiles(mergeInitialLocalFiles);
        store->setVerificationProgress([this](const QString &path, qint64 done, qint64 total) {
            if (!done || done == total || !verificationTimer.isValid() || verificationTimer.elapsed() >= 100) {
                verificationTimer.start();
                emit verificationProgress(generation, path, done, total);
            }
        });
        timer->setInterval(1000);
        watcher = new QFileSystemWatcher(this); changedFiles = new QTimer(this);
        archiveTimer = new QTimer(this); archiveTimer->setSingleShot(true); archiveTimer->setInterval(2000);
        connect(archiveTimer, &QTimer::timeout, this, &SyncWorker::archiveFiles);
        changedFiles->setSingleShot(true); changedFiles->setInterval(75);
        const auto changed = [this](const QString &path) {
            resumePolling();
            pending = true;
            if (!changedFiles->isActive()) changedFiles->start();
#ifdef Q_OS_WIN
            if (!requestDirectory.isEmpty() && path == requestDirectory) {
                if (!watcher->directories().contains(path)) requestDirectory.clear();
                return; // A download request needs a sync round, not a RAW archive.
            }
            watchesDirty = true;
#else
            (void)path;
#endif
            indexDirty = true;
            archiveTimer->start();
        };
        connect(watcher, &QFileSystemWatcher::directoryChanged, this, changed);
        connect(watcher, &QFileSystemWatcher::fileChanged, this, changed);
        connect(changedFiles, &QTimer::timeout, this, &SyncWorker::tick);
        connect(timer, &QTimer::timeout, this, [this] {
#ifdef Q_OS_WIN
            // A full desktop journal/manifest round can outlive the polling
            // period. Only a real change or an explicit command should queue
            // another pass while that round owns the worker.
            if (policy == Synchronizer::ContentPolicy::DesktopReplica && sync->busy()) return;
#endif
            tick();
        });
        connect(sync, &Synchronizer::requestReady, this, [this](auto id, auto peer, auto payload) { emit request(generation, id, peer, payload); });
        connect(sync, &Synchronizer::progress, this, [this](auto path, auto done, auto total) {
            resumePolling();
            emit progress(generation, path, done, total);
        });
        connect(sync, &Synchronizer::mirrorChanged, this, [this](auto binding) {
#ifdef Q_OS_WIN
            // A successful handshake also publishes an unchanged binding.
            // Keep notifying observers, but only a transition resets the timer.
            if (binding != pollBinding) {
                pollBinding = binding;
                resumePolling();
            }
#endif
            stopIndexing(); emit mirrorChanged(generation, binding);
        });
        connect(sync, &Synchronizer::hostValidated, this, [this](const QString &peer) { emit hostValidated(generation, peer); });
        connect(sync, &Synchronizer::finished, this, [this](const QString &peer, bool ok, const QString &error) {
            refreshWatches();
            const bool unchanged = publishNamespace();
            schedulePoll(ok && unchanged);
            emit status(generation, store->isOpen(), false, ok ? QString() : error);
            if (ok) emit synchronized(generation, peer);
            QTimer::singleShot(0, this, &SyncWorker::next);
        });
        timer->start();
    }
    void configure(QString path, QString scope, quint64 revision, bool directHost, std::stop_token verificationStop) {
        if (cancellation->load() != revision) return;
        if (!store) initialize();
        stopIndexing();
        sync->setExpectedHost({}, {}); expectedHost.clear(); expectedContainer.clear();
        sync->stop(); generation = revision; queue.clear(); hosts.clear(); store->close();
        pending = false; changedFiles->stop(); container.clear(); primaryClaim.clear();
        hostAccess = directHost; indexDirty = true; indexRefresh.invalidate();
#ifdef Q_OS_WIN
        watchAge.invalidate(); watchesDirty = true; contentWatched = false; requestDirectory.clear();
        pollBinding = {};
        resumePolling();
#endif
        namespaceSnapshot = {};
        const auto paths = watcher->directories() + watcher->files(); if (!paths.isEmpty()) watcher->removePaths(paths);
        const auto shared = cancellation;
        store->setCancellation([shared, revision] { return shared->load() != revision; });
        store->setVerificationStopToken(verificationStop);
        if (scope.isEmpty()) { emit status(generation, false, false, {}); return; }
        const bool trace=qEnvironmentVariableIntValue("SOCIETY_SYNC_TRACE")==1;
        QElapsedTimer startup;if(trace)startup.start();
        QString error; const auto storage = iiSocietyContainer::SharedStorage::open(path, &error, true);
        if(trace) (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
            qInfo("Society sync startup shared_open_ms=%lld",startup.restart());
        });
        bool ok = storage && store->open(storage->drive().rootPath(), scope);
        const auto binding = ok ? store->binding() : QJsonObject{};
        if (ok && !store->errorString().isEmpty()) { store->close(); ok = false; }
        if(trace) (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] {
            qInfo("Society sync startup replica_open_ms=%lld",startup.restart());
        });
        if (ok) { container = storage->drive().rootPath(); if (!hostAccess) refreshWatches(); }
        if(trace) (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] { qInfo("Society sync startup watches_ms=%lld",startup.elapsed()); });
        if (ok) emit mirrorChanged(generation, binding);
        emit status(generation, ok, false, ok ? QString() : storage ? store->errorString() : error);
    }
    void inspect(QString path, QString scope, quint64 revision) {
        if (inspection->load() != revision) return;
        if (path.isEmpty()) { emit inspected(revision, path, scope, {}, {}, {}); return; }
        const auto binding = Replica::binding(path);
        const auto drive = iiSocietyContainer::SocietyDrive::open(path);
        const auto primary = binding.isEmpty() ? Replica::primaryHost(path, scope) : binding.value("host").toString();
        if (inspection->load() == revision)
            emit inspected(revision, path, scope, binding, drive ? drive->identifier() : QString(), primary);
    }
    QString expectedHost, expectedContainer;
    void setHosts(QStringList values, quint64 revision, QString accountHost, QString accountContainer,
                  std::stop_token verificationStop) {
        if (generation != revision || !store) return;
        store->setVerificationStopToken(verificationStop);
        values.removeDuplicates(); values.sort();
        if (hosts == values && expectedHost == accountHost && expectedContainer == accountContainer) return;
        expectedHost = accountHost; expectedContainer = accountContainer;
        resumePolling();
        sync->setExpectedHost(accountHost, accountContainer);
        sync->stop(); hosts = values; queue.clear(); tick();
    }
    void tick() {
        if (!store || !store->isOpen() || cancellation->load() != generation) return;
        if (hostAccess) return;
        if (!pinPrimary()) { resumePolling(); emit status(generation, true, false, "primary_host_unavailable"); return; }
        if (sync->busy()) { pending = true; return; }
        pending = false;
        if (hosts.isEmpty()) {
            const auto binding = store->binding();
            if (!store->errorString().isEmpty()) {
                resumePolling();
                emit status(generation, true, false, store->errorString());
                return;
            }
            if (!binding.isEmpty() && !binding.value("complete").toBool()) { resumePolling(); return; }
            // The host commits local changes even with every network offline.
            // Mirrors only stage proposals here and never become authorities.
            // The authority's long model reads have their own connection/thread.
            // Replication can serve each committed batch while hashing continues.
            bool ok;
            if (binding.isEmpty()) {
                ok = store->publishStorageMap();
                if (ok) indexHost();
            } else {
                ok = store->scan() && store->publishStorageMap(); refreshWatches();
            }
            const bool unchanged = ok && publishNamespace();
            schedulePoll(unchanged);
            emit status(generation, true, false, ok ? QString() : store->errorString());
        }
        queue = hosts; next();
    }
    void next() {
        if (!store || !store->isOpen() || sync->busy() || cancellation->load() != generation) return;
        if (queue.isEmpty()) { if (pending && !changedFiles->isActive()) changedFiles->start(); return; }
        const auto peer = queue.takeFirst(); emit status(generation, true, true, {}); sync->start(peer);
    }
    void refreshWatches() {
        if (container.isEmpty()) return;
#ifdef Q_OS_WIN
        if (policy == Synchronizer::ContentPolicy::DesktopReplica) {
            // The first published storage map creates requests/. Do not watch
            // the surrounding journal, whose own writes would wake every round.
            if (requestDirectory.isEmpty()) {
                const auto control = QDir(container).filePath(QStringLiteral(".society-sync"));
                const QFileInfo parent(control);
                const auto path = QDir(control).filePath(QStringLiteral("requests"));
                const QFileInfo info(path);
                if (parent.isDir() && !parent.isSymLink() && !parent.isJunction()
                    && info.isDir() && !info.isSymLink() && !info.isJunction() && info.canonicalFilePath() == path
                    && (watcher->directories().contains(path) || watcher->addPath(path)))
                    requestDirectory = path;
            }
            if (!detail::watchDiscoveryDue(watchesDirty, watchAge.isValid() ? watchAge.elapsed() : -1)) return;
        }
#endif
        std::vector<std::filesystem::path> roots;
        for (const auto section : iiSocietyContainer::allStoreSections()) {
            const auto path = QDir(container).filePath(iiSocietyContainer::storeSectionName(section));
#ifdef Q_OS_WIN
            roots.emplace_back(path.toStdU16String());
#else
            roots.emplace_back(QFile::encodeName(path).toStdString());
#endif
        }
        // Apple kqueue consumes file descriptors for watched paths. Preserve
        // room for TLS, SQLite and payloads even when the library is very large.
        // Periodic full indexing covers paths outside this bounded watch set.
        const auto limit = watchPathLimit();
        const auto discovered = detail::collectWatchPaths(roots, std::size_t(limit),
            [this] { return cancellation->load() != generation; });
        // Never replace a valid watch set with an interrupted partial result.
        if (discovered.cancelled) return;
        QSet<QString> wanted;
        for (const auto &path : discovered.paths) {
#ifdef Q_OS_WIN
            wanted.insert(QDir::fromNativeSeparators(QString::fromStdWString(path.native())));
#else
            wanted.insert(QFile::decodeName(path.c_str()));
#endif
        }
#ifdef Q_OS_WIN
        if (!requestDirectory.isEmpty()) wanted.insert(requestDirectory);
        watchAge.start();
        watchesDirty = false;
#endif
        const auto paths = watcher->directories() + watcher->files(); const QSet<QString> existing(paths.begin(), paths.end());
        const auto removed = existing - wanted, added = wanted - existing;
        if (!removed.isEmpty()) watcher->removePaths(removed.values());
        const auto rejected = added.isEmpty() ? QStringList{} : watcher->addPaths(added.values());
#ifdef Q_OS_WIN
        contentWatched = !discovered.paths.empty() && rejected.isEmpty();
#else
        (void)rejected;
#endif
    }
signals:
    void namespaceChanged(quint64 generation, QJsonObject state);
    void mirrorChanged(quint64 generation, QJsonObject binding);
    void request(quint64 generation, QString id, QString peer, QJsonObject payload);
    void result(quint64 generation, QString key, QJsonObject response);
    void status(quint64 generation, bool available, bool busy, QString error);
    void synchronized(quint64 generation, QString peer);
    void hostValidated(quint64 generation, QString peer);
    void progress(quint64 generation, QString path, qint64 done, qint64 total);
    void verificationProgress(quint64 generation, QString path, qint64 done, qint64 total);
    void inspected(quint64 revision, QString path, QString scope, QJsonObject binding, QString identifier, QString primary);
};
class Controller::Private {
public:
    struct Job {
        QJsonObject request, result; bool finished = false; qint64 created = 0;
        QString peer; PeerAuthority authority; quint64 snapshotGeneration = 0;
    };
    // Status belongs to a specific received snapshot, not every request from
    // the same device. A new descriptor receives a new owner-thread epoch.
    struct IncomingSnapshot { QJsonObject descriptor; qint64 deadline = 0; quint64 generation = 0; };
    Controller *q;
    // Pin the same stateful transport through calls that release the controller.
    std::shared_ptr<RequestSender> send;
    QThread *thread = new QThread;
    SyncWorker *worker;
    quint64 callbackFailures = 0;
    // Direct owner-thread notifications have no return channel. Preserve the
    // published state and never dereference this after a receiver destroys q.
    template<class Notify>
    void observe(Notify &&notify) const noexcept {
        const QPointer<Controller> owner(q);
        try { notify(); }
        catch (...) { if (owner) ++owner->d->callbackFailures; }
    }
    std::shared_ptr<std::atomic<quint64>> cancellation = std::make_shared<std::atomic<quint64>>(0);
    std::shared_ptr<std::atomic<quint64>> inspection = std::make_shared<std::atomic<quint64>>(0);
    std::stop_source verificationStop;
    QStringList verificationHosts;
    QString verificationAccountHost, verificationAccountContainer;
    QMap<QString, Job> jobs; QHash<QString, QString> transportIds; QSet<QString> authorized;
    QHash<QString, PeerAuthority> peerAuthorities;
    StatusSource syncStatus;
    QHash<QString, IncomingSnapshot> incomingSnapshots;
    quint64 snapshotGeneration = 0;
    QElapsedTimer snapshotClock;
    QTimer snapshotTimeout;
    QString path, scope, error; bool ready = false, busy = false, opening = false, shutdown = false, hostAccess = false;
    QSet<QThread *> providerThreads;
    // Invalidate borrowed worker leases before retiring this account binding.
    void revokePeerAuthorities() {
        for (const auto &authority : std::as_const(peerAuthorities)) authority->store(false, std::memory_order_release);
        peerAuthorities.clear();
    }
    void scheduleSnapshotTimeout() {
        if (incomingSnapshots.isEmpty() || shutdown) { snapshotTimeout.stop(); return; }
        qint64 earliest = (std::numeric_limits<qint64>::max)();
        for (const auto &snapshot : std::as_const(incomingSnapshots)) earliest = qMin(earliest, snapshot.deadline);
        const auto remaining = qBound(qint64(0), earliest - snapshotClock.elapsed(), qint64((std::numeric_limits<int>::max)()));
        snapshotTimeout.start(int(remaining));
    }
    void providerTask(const QString &objectPath, std::shared_ptr<ObjectProvider> provider, bool restore) {
        if (shutdown || !provider) return;
        // Read the adapter identity before admission. A failed descriptor
        // cannot strand a thread slot or suppress a completion notification.
        const QPointer<Controller> owner(q);
        const auto initialGeneration = cancellation->load();
        QString providerId;
        try { providerId = provider->id(); }
        catch (...) {
            if (owner && initialGeneration == cancellation->load())
                observe([&] { emit q->providerFinished(objectPath, {}, restore, false, QStringLiteral("provider_unavailable")); });
            return;
        }
        if (!owner || initialGeneration != cancellation->load()) return;
        if (!ready || providerThreads.size() >= 2) {
            observe([&] { emit q->providerFinished(objectPath, providerId, restore, false, !ready ? "sync_container_unavailable" : "provider_busy"); });
            return;
        }
        auto task = new QThread; auto job = new ProviderWorker;
        job->moveToThread(task); providerThreads.insert(task);
        const auto revision = cancellation->load(); const auto cancelled = cancellation;
        QObject::connect(task, &QThread::started, job, [job, root = path, account = scope, objectPath, provider, restore, revision, cancelled] {
            // Independent connection on its owning thread. A slow NAS/S3 job
            // must not stop the authority's scanner or node replication worker.
            bool ok = false;
            QString error;
            try {
                Replica store; store.setCancellation([cancelled, revision] { return cancelled->load() != revision; });
                ok = cancelled->load() == revision && store.open(root, account)
                    && (restore ? store.restoreObject(objectPath, *provider) : store.placeObject(objectPath, *provider));
                error = store.errorString();
            } catch (...) {
                ok = false;
                error = QStringLiteral("provider_operation_failed");
            }
            QThread::currentThread()->quit();
            emit job->finished(ok, error);
        });
        QObject::connect(job, &ProviderWorker::finished, q, [this, revision, objectPath, providerId, restore](bool ok, const QString &error) {
            if (revision == cancellation->load())
                observe([&] { emit q->providerFinished(objectPath, providerId, restore, ok, error); });
        });
        QObject::connect(task, &QThread::finished, job, &QObject::deleteLater);
        QObject::connect(task, &QThread::finished, q, [this, task] { providerThreads.remove(task); });
        QObject::connect(task, &QThread::finished, task, &QObject::deleteLater);
        task->start();
    }
    Private(Controller *owner, RequestSender sender)
        : q(owner), send(std::make_shared<RequestSender>(std::move(sender))), worker(new SyncWorker) {
        snapshotClock.start(); snapshotTimeout.setParent(q); snapshotTimeout.setObjectName(QStringLiteral("Sync.snapshotDeadline"));
        snapshotTimeout.setSingleShot(true); snapshotTimeout.setTimerType(Qt::PreciseTimer);
        QObject::connect(&snapshotTimeout, &QTimer::timeout, q, [this] {
            bool expired = false;
            for (auto it = incomingSnapshots.begin(); it != incomingSnapshots.end();) {
                if (it.value().deadline <= snapshotClock.elapsed()) { it = incomingSnapshots.erase(it); expired = true; }
                else ++it;
            }
            scheduleSnapshotTimeout();
            if (expired && incomingSnapshots.isEmpty() && !busy) syncStatus.publish(StatusCode::Failed);
        });
        worker->cancellation = cancellation; worker->inspection = inspection; worker->moveToThread(thread);
        thread->setObjectName("iiSocietyHelper::Sync-worker");
        QObject::connect(worker, &SyncWorker::namespaceChanged, q, [this](quint64 generation, QJsonObject state) {
            if (generation == cancellation->load()) observe([&] { emit q->namespaceChanged(state); });
        });
        QObject::connect(worker, &SyncWorker::mirrorChanged, q, [this](quint64 generation, const QJsonObject &binding) {
            if (generation == cancellation->load()) observe([&] { emit q->mirrorChanged(binding); });
        });
        QObject::connect(thread, &QThread::finished, worker, &QObject::deleteLater);
        QObject::connect(worker, &SyncWorker::inspected, q,
            [this](quint64 revision, const QString &path, const QString &scope, const QJsonObject &binding, const QString &identifier, const QString &primary) {
                if (!shutdown && inspection->load() == revision)
                    observe([&] { emit q->containerInspected(path, scope, binding, identifier, primary); });
            });
        QObject::connect(worker, &SyncWorker::status, q, [this](quint64 generation, bool available, bool active, const QString &message) {
            if (generation != cancellation->load()) return;
            if (active || !incomingSnapshots.isEmpty()) syncStatus.publish(StatusCode::InProgress);
            else if (!message.isEmpty()) syncStatus.publish(message == "cancelled" ? StatusCode::Cancelled : StatusCode::Failed);
            if (!opening && ready == available && busy == active && error == message) return;
            const QPointer<Controller> owner(q);
            if (!message.isEmpty() && qEnvironmentVariableIntValue("SOCIETY_SYNC_TRACE") == 1)
                (void)iiSocietyHelper::detail::deliverDiagnostic(stderr, [&] { qWarning().noquote() << "Society sync error:" << message; });
            if (!owner || generation != cancellation->load()) return;
            ready = available; busy = active; opening = false; error = message;
            observe([&] { emit q->changed(); });
        });
        QObject::connect(worker, &SyncWorker::request, q, [this](quint64 generation, const QString &id, const QString &peer, const QJsonObject &payload) {
            if (generation != cancellation->load() || !authorized.contains(peer)) return;
            QString networkId;
            const QPointer<Controller> owner(q);
            const auto transport = send;
            try { if (*transport) networkId = (*transport)(peer, payload); }
            catch (...) { if (owner) ++owner->d->callbackFailures; }
            if (!owner || generation != cancellation->load()) return;
            if (networkId.isEmpty()) {
                QMetaObject::invokeMethod(worker, [w = worker, id, generation] { if (w->generation == generation) w->sync->receive(id, {{"ok", false}, {"error", "transport_unavailable"}}); });
            } else transportIds.insert(networkId, id);
        });
        QObject::connect(worker, &SyncWorker::result, q, [this](quint64 generation, const QString &key, const QJsonObject &result) {
            if (generation != cancellation->load() || !jobs.contains(key)) return;
            jobs[key].result = result; jobs[key].finished = true;
            const auto message = jobs[key].request.value("message").toObject();
            const auto peer = jobs[key].peer;
            const auto authority = jobs[key].authority;
            const auto snapshotGeneration = jobs[key].snapshotGeneration;
            const auto snapshot = incomingSnapshots.constFind(peer);
            // The same peer can reconnect and start another snapshot before
            // this result reaches the owner thread, or start a newer snapshot
            // without disconnecting. Retain every result for idempotency, but
            // never end a different authorization or snapshot's status.
            if (authority && authority == peerAuthorities.value(peer) && authority->load(std::memory_order_acquire)
                && snapshotGeneration && snapshot != incomingSnapshots.cend() && snapshot->generation == snapshotGeneration
                && (!result.value("ok").toBool() || message.value("action") == "snapshot.complete")) {
                incomingSnapshots.remove(peer);
                scheduleSnapshotTimeout();
                if (!busy && incomingSnapshots.isEmpty()) syncStatus.publish(result.value("ok").toBool() ? StatusCode::Complete : StatusCode::Failed);
            }
        });
        QObject::connect(worker, &SyncWorker::hostValidated, q, [this](quint64 generation, const QString &peer) {
            if (generation == cancellation->load()) observe([&] { emit q->hostValidated(peer); });
        });
        QObject::connect(worker, &SyncWorker::synchronized, q, [this](quint64 generation, const QString &peer) {
            if (generation == cancellation->load()) {
                syncStatus.publish(incomingSnapshots.isEmpty() ? StatusCode::Complete : StatusCode::InProgress);
                observe([&] { emit q->synchronized(peer); });
            }
        });
        QObject::connect(worker, &SyncWorker::progress, q, [this](quint64 generation, const QString &path, qint64 done, qint64 total) {
            if (generation == cancellation->load()) observe([&] { emit q->progress(path, done, total); });
        });
        QObject::connect(worker, &SyncWorker::verificationProgress, q, [this](quint64 generation, const QString &path, qint64 done, qint64 total) {
            if (generation == cancellation->load()) observe([&] { emit q->verificationProgress(path, done, total); });
        });
        thread->start();
    }
    void stopWorker() {
        verificationStop.request_stop();
        ++*cancellation;
        ++*inspection;
        QObject::disconnect(worker, nullptr, q, nullptr);
        QMetaObject::invokeMethod(worker, [w = worker] { if (w->sync) w->sync->stop(); if (w->store) w->store->close(); QThread::currentThread()->quit(); });
    }
    ~Private() {
        if (shutdown) return; // The thread owns its remaining asynchronous cleanup.
        stopWorker(); thread->wait(); delete thread;
        for (auto task : std::as_const(providerThreads)) {
            QObject::disconnect(task, nullptr, q, nullptr); task->wait();
        }
    }
};
Controller::Controller(RequestSender sender, QObject *parent) : QObject(parent), d(std::make_unique<Private>(this, std::move(sender))) {}
Controller::~Controller() { close(); }
bool Controller::available() const { return d->ready; }
bool Controller::busy() const { return d->busy; }
quint64 Controller::callbackFailureCount() const noexcept { return d->callbackFailures; }
Status &Controller::status() { return d->syncStatus.status(); }
QString Controller::errorString() const { return d->error; }
void Controller::open(const QString &container, const QString &accountScope) {
    openInternal(container, accountScope, false);
}
void Controller::openHostAccess(const QString &container, const QString &accountScope) {
    openInternal(container, accountScope, true);
}
void Controller::openInternal(const QString &container, const QString &accountScope, bool hostAccess) {
    if (d->shutdown) return;
    if (d->path == container && d->scope == accountScope && d->hostAccess == hostAccess && !accountScope.isEmpty() && (d->ready || d->opening)) return;
    d->verificationStop.request_stop(); d->verificationStop = std::stop_source{};
    const auto verificationStop = d->verificationStop.get_token();
    d->verificationHosts.clear(); d->verificationAccountHost.clear(); d->verificationAccountContainer.clear();
    d->revokePeerAuthorities();
    const auto revision = ++*d->cancellation;
    const bool cancelled = container.isEmpty() && (d->busy || !d->incomingSnapshots.isEmpty());
    d->incomingSnapshots.clear(); d->scheduleSnapshotTimeout(); d->syncStatus.publish(cancelled ? StatusCode::Cancelled : StatusCode::Before);
    d->path = container; d->scope = accountScope; d->ready = false; d->busy = false; d->error.clear();
    d->opening = !accountScope.isEmpty(); d->hostAccess = hostAccess;
    d->jobs.clear(); d->transportIds.clear(); d->authorized.clear();
    QMetaObject::invokeMethod(d->worker, [w = d->worker, container, accountScope, revision, hostAccess, verificationStop] {
        w->configure(container, accountScope, revision, hostAccess, verificationStop);
    });
    d->observe([&] { emit changed(); });
}
void Controller::close() {
    if (d->scope.isEmpty() && d->path.isEmpty()) return;
    open({}, {});
}
void Controller::closeAndWait() {
    if (d->shutdown) return;
    const QPointer<Controller> owner(this);
    close();
    if (!owner || d->shutdown) return;
    // configure() and any cancelled filesystem operation precede this barrier
    // on the same worker queue. No old replica handle survives the return.
    QMetaObject::invokeMethod(d->worker, [] {}, Qt::BlockingQueuedConnection);
    for (auto task : std::as_const(d->providerThreads)) task->wait();
}
void Controller::inspectContainer(const QString &container, const QString &accountScope) {
    if (d->shutdown) return;
    const auto revision = ++*d->inspection;
    QMetaObject::invokeMethod(d->worker, [w = d->worker, container, accountScope, revision] { w->inspect(container, accountScope, revision); });
}
void Controller::shutdownAsync() {
    if (d->shutdown) return;
    d->shutdown = true;
    if (d->busy || !d->incomingSnapshots.isEmpty()) d->syncStatus.publish(StatusCode::Cancelled);
    d->incomingSnapshots.clear(); d->snapshotTimeout.stop();
    d->ready = false; d->busy = false; d->opening = false;
    d->revokePeerAuthorities(); d->jobs.clear(); d->transportIds.clear(); d->authorized.clear();
    QObject::connect(d->thread, &QThread::finished, d->thread, &QObject::deleteLater);
    d->stopWorker();
}
void Controller::setPeers(const QStringList &authorizedPeers, const QStringList &remoteHosts, const QString &accountHost, const QString &accountContainer) {
    if (d->shutdown) return;
    const auto previous = d->authorized;
    const QSet<QString> next(authorizedPeers.begin(), authorizedPeers.end());
    for (auto it = d->peerAuthorities.begin(); it != d->peerAuthorities.end();) {
        if (!next.contains(it.key())) {
            it.value()->store(false, std::memory_order_release);
            it = d->peerAuthorities.erase(it);
        } else ++it;
    }
    for (const auto &peer : next)
        if (!d->peerAuthorities.contains(peer)) d->peerAuthorities.insert(peer, std::make_shared<std::atomic<bool>>(true));
    d->authorized = next;
    bool cancelled = false;
    for (auto it = d->incomingSnapshots.begin(); it != d->incomingSnapshots.end();) {
        if (!d->authorized.contains(it.key())) { it = d->incomingSnapshots.erase(it); cancelled = true; }
        else ++it;
    }
    d->scheduleSnapshotTimeout();
    if (cancelled && d->incomingSnapshots.isEmpty() && !d->busy) d->syncStatus.publish(StatusCode::Cancelled);
    QStringList hosts; for (const auto &host : remoteHosts) if (d->authorized.contains(host)) hosts.append(host);
    hosts.removeDuplicates(); hosts.sort();
    if (previous != d->authorized || hosts != d->verificationHosts || accountHost != d->verificationAccountHost
        || accountContainer != d->verificationAccountContainer) {
        // Signal from the controller thread so a blocking bounded hash can stop
        // before the worker processes the queued peer change.
        d->verificationStop.request_stop(); d->verificationStop = std::stop_source{};
        d->verificationHosts = hosts; d->verificationAccountHost = accountHost; d->verificationAccountContainer = accountContainer;
    }
    const auto verificationStop = d->verificationStop.get_token();
    const auto revision = d->cancellation->load();
    QMetaObject::invokeMethod(d->worker, [w = d->worker, hosts, revision, accountHost, accountContainer, verificationStop] {
        w->setHosts(hosts, revision, accountHost, accountContainer, verificationStop);
    });
}
void Controller::synchronizeNow() {
    if (d->shutdown) return;
    const auto revision = d->cancellation->load();
    QMetaObject::invokeMethod(d->worker, [w = d->worker, revision] {
        if (w->generation == revision) { w->resumePolling(); w->indexDirty = true; w->tick(); }
    });
}
void Controller::setContentPolicy(Synchronizer::ContentPolicy policy) {
    if (d->shutdown) return;
    QMetaObject::invokeMethod(d->worker, [w = d->worker, policy] {
        w->resumePolling();
#ifdef Q_OS_WIN
        if (w->policy != policy) {
            if (w->watcher && !w->requestDirectory.isEmpty()) w->watcher->removePath(w->requestDirectory);
            w->requestDirectory.clear();
            w->contentWatched = false;
            w->watchesDirty = true;
        }
#endif
        w->policy = policy;
        if (w->sync) { w->sync->stop(); w->sync->setContentPolicy(policy); w->tick(); }
    });
}
void Controller::setMergeInitialLocalFiles(bool enabled) {
    if (d->shutdown) return;
    QMetaObject::invokeMethod(d->worker, [w = d->worker, enabled] {
        if (w->mergeInitialLocalFiles == enabled) return;
        w->mergeInitialLocalFiles = enabled;
        if (w->sync) { w->sync->stop(); w->sync->setMergeInitialLocalFiles(enabled); w->tick(); }
    });
}
void Controller::claimPrimaryHost(const QString &device) {
    if (d->shutdown || device.isEmpty()) return;
    const auto revision = d->cancellation->load();
    QMetaObject::invokeMethod(d->worker, [w = d->worker, device, revision] {
        if (w->generation != revision || w->cancellation->load() != revision) return;
        w->primaryClaim = device;
        if (!w->pinPrimary()) emit w->status(revision, w->store && w->store->isOpen(), false, "primary_host_unavailable");
    });
}
void Controller::placeObject(const QString &path, std::shared_ptr<ObjectProvider> provider) {
    d->providerTask(path, std::move(provider), false);
}
void Controller::restoreObject(const QString &path, std::shared_ptr<ObjectProvider> provider) {
    d->providerTask(path, std::move(provider), true);
}
QJsonObject Controller::handle(const QString &peer, const QJsonObject &envelope) {
    const auto fail = [](const QString &error) { return QJsonObject{{"ok", false}, {"error", error}}; };
    if (!d->authorized.contains(peer) || d->scope.isEmpty() || envelope.value("scope").toString() != d->scope) return fail("sync_peer_not_authorized");
    const auto authority = d->peerAuthorities.value(peer);
    if (!authority || !authority->load(std::memory_order_acquire)) return fail("sync_peer_not_authorized");
    if (!d->ready) return fail("sync_container_unavailable");
    if (envelope.value("namespaceVersion") != 1) return fail("namespace_authority_protocol_required");
    const auto token = envelope.value("token").toString();
    if (envelope.value("op") != "society.sync" || envelope.value("protocol").toInt() != 2 || QUuid(token).isNull()
        || !envelope.value("message").isObject() || QJsonDocument(envelope).toJson(QJsonDocument::Compact).size() > 410000) return fail("invalid_sync_envelope");
    const auto messageValue = envelope.value("message").toObject();
    const auto action = messageValue.value("action").toString();
    if (d->hostAccess && !action.startsWith("drive.")) return fail("host_access_operation_required");
    if (action == "begin" || action == "chunk" || action == "commit" || action == "apply") {
        const auto entry = messageValue.value("entry").toObject();
        if (!entry.contains("baseRevision") || entry.contains("revision") || !Replica::validRecord(entry))
            return fail("namespace_proposal_required");
    }
    if (messageValue.value("action") != "describe" && QUuid(messageValue.value("container").toString()).isNull())
        return fail("logical_container_required");
    const auto key = peer + '/' + token;
    if (auto found = d->jobs.find(key); found != d->jobs.end()) {
        if (found->request != envelope) return fail("different_request_token_reuse");
        return found->finished ? QJsonObject{{"ok", true}, {"result", found->result}} : QJsonObject{{"ok", true}, {"pending", true}};
    }
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = d->jobs.begin(); it != d->jobs.end();) {
        if (it->finished && now - it->created > 60000) it = d->jobs.erase(it); else ++it;
    }
    while (d->jobs.size() >= 32) {
        auto oldest = d->jobs.end();
        for (auto it = d->jobs.begin(); it != d->jobs.end(); ++it)
            if (it->finished && (oldest == d->jobs.end() || it->created < oldest->created)) oldest = it;
        if (oldest == d->jobs.end()) return fail("sync_endpoint_busy");
        d->jobs.erase(oldest);
    }
    const auto revision = d->cancellation->load(); const auto message = envelope.value("message").toObject();
    const auto snapshotValue = message.value("snapshot");
    const bool manifest = action == "manifest" && snapshotValue.isObject();
    const bool transfer = action == "begin" || action == "chunk" || action == "commit"
        || action == "apply" || action == "snapshot.complete";
    const auto descriptor = manifest ? snapshotValue.toObject() : QJsonObject{};
    const auto snapshotId = manifest ? descriptor.value("id").toString()
        : transfer && snapshotValue.isString() ? snapshotValue.toString() : QString{};
    if (manifest && !QUuid(snapshotId).isNull()) {
        const auto current = d->incomingSnapshots.constFind(peer);
        // Preserve the existing initial deadline even for a still-unvalidated
        // manifest. Only a first page can supersede an active descriptor.
        if (current == d->incomingSnapshots.cend()
            || (message.value("offset") == "0" && current->descriptor != descriptor)) {
            if (++d->snapshotGeneration == 0) ++d->snapshotGeneration;
            d->incomingSnapshots.insert(peer, {descriptor, d->snapshotClock.elapsed() + 120000, d->snapshotGeneration});
        }
    }
    quint64 snapshotGeneration = 0;
    auto current = d->incomingSnapshots.find(peer);
    if (current != d->incomingSnapshots.end() && !snapshotId.isEmpty()
        && current->descriptor.value("id").toString() == snapshotId && (!manifest || current->descriptor == descriptor)) {
        current->deadline = d->snapshotClock.elapsed() + 120000;
        snapshotGeneration = current->generation;
    }
    d->jobs.insert(key, {envelope, {}, false, now, peer, authority, snapshotGeneration});
    if (snapshotGeneration) {
        d->scheduleSnapshotTimeout();
        d->syncStatus.publish(StatusCode::InProgress);
    }
    QMetaObject::invokeMethod(d->worker, [w = d->worker, revision, key, peer, message,authority,deadline=now+120000] {
        w->handleJob(revision,key,peer,message,deadline,authority);
    });
    return {{"ok", true}, {"pending", true}};
}
void Controller::receive(const QString &transportRequestId, const QJsonObject &response) {
    if (d->shutdown) return;
    const auto id = d->transportIds.take(transportRequestId); if (id.isEmpty()) return;
    const auto revision = d->cancellation->load();
    QMetaObject::invokeMethod(d->worker, [w = d->worker, revision, id, response] { if (w->generation == revision) w->sync->receive(id, response); });
}
}
#include "Controller.moc"
