#include <File.h>
#include <iiFileProviderDevice.h>
#include "Replica.h"
#include "ConfinedFiles.h"
#include "NamespaceJournal.h"
#include "ObjectProvider.h"
#include "FilePresentation_p.h"
#include <SocietyDrive.h>
#include <SharedStorage.h>
#include <StorageMap.h>
#include <DirectoryMetadataIndex.h>
#include <TemporaryLease.h>
#include <iiFileProviderPresentation.h>
#include <QBuffer>
#include <QImageReader>
#include <QImage>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QUuid>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <mutex>
#include <stdexcept>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace iiSocietyHelper::Sync {
namespace {
#ifdef Q_OS_WIN
// Older Windows providers cannot exchange the two retained names. Resolve
// the optional capability only on the already linked catalog, never load an
// arbitrary library or leave a durable recovery intent without support.
bool classificationExchangeAvailable(const QString &root) {
    const auto module=GetModuleHandleW(L"iiFileProviderCatalog.dll");
    using Available=int (*)(const wchar_t *);
    const auto probe=module ? reinterpret_cast<Available>(GetProcAddress(
        module,"iifp_directory_metadata_windows_exchange_available")) : nullptr;
    return probe && probe(root.toStdWString().c_str())==1;
}
#endif
// A native preview writes an alternate data stream on Windows. Its own
// ChangeTime is valid for cache lookup but cannot replace raw publication
// evidence. Serialize only the local writer for this exact file identity.
// SourceAccess is recursive so a new proposal can also run recovery.
struct ClassificationPublication {
#ifdef Q_OS_WIN
    iiFileProvider::native::SourceAccess source;
    std::unique_lock<iiFileProvider::native::SourceAccess> lock;
    ClassificationPublication(const QString &root, const QString &name)
        : source(std::filesystem::path(root.toStdU16String()) / std::filesystem::path(name.toStdU16String())),
          lock(source) {}
#else
    ClassificationPublication(const QString &, const QString &) {}
#endif
};
constexpr qint64 MaxCounter = 9007199254740991LL;
QByteArray json(const QJsonObject &o) { return QJsonDocument(o).toJson(QJsonDocument::Compact); }
QString digest(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); }
bool hex(const QString &s) { static const QRegularExpression rx("\\A[a-f0-9]{64}\\z"); return rx.match(s).hasMatch(); }
bool number(const QJsonValue &v, qint64 *n) { bool ok = false; *n = v.toString().toLongLong(&ok); return ok && *n >= 0 && *n <= MaxCounter; }
QJsonObject payload(const QJsonObject &e) {
    return {{"path", e.value("path")}, {"kind", e.value("kind")}, {"size", e.value("size")}, {"hash", e.value("hash")}, {"clock", e.value("clock")}};
}
QJsonObject versioned(QJsonObject e) { e = payload(e); e.insert("version", digest(json(e))); return e; }
QString physical(const QString &key, bool historical = false) {
    const auto section = key.section('/', 0, 0), tail = key.section('/', 1);
    if (tail.isEmpty() || !key.contains('/') || !detail::publicSyncPathLength(key) || !key.isValidUtf16() || key.contains('\\') || key.contains(':') || key.contains(QChar::Null)) return {};
    for (const auto &part : key.split('/'))
        // Accept the same public namespace that the local scanner can emit.
        // The predicate deliberately preserves user .iisacc.json documents.
        if (part.isEmpty() || part == "." || part == ".." || !detail::publicSyncComponentLength(part)
            || (historical ? part.startsWith(".society-") || part.startsWith(".iiwebserver-")
                    || part == ".iisacc-temporary.lock" : detail::indexControlName(part))) return {};
    for (const auto s : iiSocietyContainer::allStoreSections())
        if (section == iiSocietyContainer::storeSectionKey(s)) return iiSocietyContainer::storeSectionName(s) + '/' + tail;
    return {};
}
// Convert a provider-owned physical address back to a public section key.
// A round trip prevents unusual paths from escaping the advertised sections.
QString logical(const QString &name) {
    const auto section=name.section('/',0,0),tail=name.section('/',1);
    if(tail.isEmpty() || !name.contains('/'))return {};
    for(const auto value:iiSocietyContainer::allStoreSections()) {
        if(section!=iiSocietyContainer::storeSectionName(value))continue;
        const auto key=iiSocietyContainer::storeSectionKey(value)+'/'+tail;
        return physical(key)==name?key:QString();
    }
    return {};
}
bool contentEqual(const QJsonObject &a, const QJsonObject &b) {
    return a.value("kind") == b.value("kind") && a.value("hash") == b.value("hash") && a.value("size") == b.value("size");
}
bool validSnapshot(const QJsonObject &snapshot) {
    qint64 captured = 0, base = 0;
    const QSet<QString> allowed{"schema", "id", "capturedAt", "baseSequence", "baseRevision"};
    const auto keys = snapshot.keys();
    return snapshot.value("schema") == 1 && !QUuid(snapshot.value("id").toString()).isNull()
        && number(snapshot.value("capturedAt"), &captured) && captured > 0
        && number(snapshot.value("baseSequence"), &base) && snapshot.value("baseRevision").isString()
        && (base ? hex(snapshot.value("baseRevision").toString()) : snapshot.value("baseRevision").toString().isEmpty())
        && QSet<QString>(keys.begin(), keys.end()) == allowed;
}
// 1: incoming dominates; -1: local dominates; 0: equal; 2: concurrent.
int compare(const QJsonObject &incoming, const QJsonObject &local) {
    bool greater = false, less = false; QSet<QString> keys;
    for (const auto &k : incoming.keys()) keys.insert(k);
    for (const auto &k : local.keys()) keys.insert(k);
    for (const auto &k : keys) {
        const auto a = incoming.value(k).toString().toLongLong(), b = local.value(k).toString().toLongLong();
        greater |= a > b; less |= a < b;
    }
    return greater && less ? 2 : greater ? 1 : less ? -1 : 0;
}
QJsonObject joined(QJsonObject a, const QJsonObject &b) {
    for (auto i = b.begin(); i != b.end(); ++i)
        if (i.value().toString().toLongLong() > a.value(i.key()).toString().toLongLong()) a.insert(i.key(), i.value());
    return a;
}
int rank(const QJsonObject &e) { return e.value("kind") == "directory" ? 2 : e.value("kind") == "file" ? 1 : 0; }
QString conflictPath(const QJsonObject &loser) {
    const auto path = loser.value("path").toString();
    const auto name = path.section('/', -1);
    return path.left(path.lastIndexOf('/') + 1) + (name.toUtf8().size() <= 160 ? name : QString("file"))
        + ".sync-conflict-" + loser.value("version").toString().left(32);
}
}

class Replica::Private {
public:
    struct Manifest {
        QString id, replica;
        QJsonObject snapshot;
        QHash<QString, QString> members;
        QSet<QString> applied;
        int added = 0, updated = 0, deleted = 0, unchanged = 0, conflicts = 0;
        QJsonObject diff() const {
            return {{"added", added}, {"updated", updated}, {"deleted", deleted},
                {"unchanged", unchanged}, {"conflicts", conflicts}};
        }
        qint64 next = 0, total = 0, after = 0, through = 0, sequence = 0;
        bool complete = false;
        QCryptographicHash digest{QCryptographicHash::Sha256};
    };
    QHash<QString, std::shared_ptr<Manifest>> manifests;
    QHash<QString, std::shared_ptr<iiFileProvider::TemporaryLease>> transferLeases;
    detail::ConfinedFiles files;
    std::optional<iiSocietyContainer::SocietyDrive> drive;
    QSqlDatabase db; QString connection, scope, id, journalIdentity; mutable QString error;
    // Provider cancellation may be copied to a transport thread. It never
    // borrows the connection, the owner thread or the replica's lifetime.
    std::shared_ptr<std::atomic<quint64>> callbackFailures = std::make_shared<std::atomic<quint64>>(0);
    QString proposal, proposalBase;
    std::stop_token verificationCancellation;
    qint64 publishedDataVersion = -1, publishedChanges = -1;
    detail::NamespaceJournal journal() const {
        detail::NamespaceJournal j;
        j.db = db; j.space = drive ? drive->identifier() : QString();
        j.authority = meta("host").isEmpty() ? id : meta("hostReplica");
        return j;
    }
    bool fail(const QString &e) const { error = e; return false; }
    bool sql(const QString &text) const { QSqlQuery q(db); return q.exec(text) || fail(q.lastError().text()); }
    // SQLite can keep a valid descriptor after its directory has been
    // replaced. Only the journal admitted under the operation lock belongs to
    // this connection. Metadata-only changes do not change FileState::identity.
    bool journalIntact() {
        detail::FileState state;
        if (!db.isOpen() || journalIdentity.isEmpty()
            || !files.state(".society-sync/journal.sqlite", &state)
            || state.kind != "file" || state.identity != journalIdentity)
            return fail("sync_journal_unavailable_or_replaced");
        return true;
    }
    // A disappearing volume can fault on a WAL-index load before SQLite
    // can return an I/O error. Disable both database mapping and the shared
    // WAL index. SQLite alone checkpoints legacy WALs. An active reader must
    // make open fail without deleting sidecars or publishing a new identity.
    bool configureJournal() {
        QSqlQuery mode(db);
        if (!mode.exec("PRAGMA journal_mode=DELETE") || !mode.next()
            || mode.value(0).toString().compare("delete", Qt::CaseInsensitive) != 0)
            return fail("sync_journal_mode_unavailable");
        mode.finish();
        return sql("PRAGMA synchronous=EXTRA");
    }
    bool ready() {
        error.clear(); files.error.clear();
        if (!db.isOpen() || scope.isEmpty() || id.isEmpty() || !drive || !drive->isValid()) return fail("container_unavailable_or_replaced");
#ifdef Q_OS_WIN
        // Keep the same checked ancestor handles until the journal has
        // been identified. No cached validity survives this admission.
        const auto rootChain = files.pinRoot();
        if (!rootChain) return fail("container_unavailable_or_replaced");
#else
        if (!files.intact()) return fail("container_unavailable_or_replaced");
#endif
        detail::FileState state;
        if (!files.state(".society-sync", &state) || state.kind != "directory") return fail("sync_state_redirected");
        for (const auto *name : {"journal.sqlite", "journal.sqlite-wal", "journal.sqlite-shm", "journal.sqlite-journal", "operation.lock"}) {
            const QFileInfo f(iiFileProvider::Directory(files.root).filePath(".society-sync/" + QString::fromLatin1(name)));
            if (f.isSymLink() || f.isJunction()) return fail("sync_state_redirected");
        }
        return journalIntact();
    }
    std::unique_ptr<iiFileProvider::LockFile> lock(int timeoutMs = 0, const std::atomic_bool *authority = nullptr) {
        if (!ready()) return {};
        return lockAfterValidation(timeoutMs, authority);
    }
    // Only for synchronous dispatch immediately after ready(). Recheck the
    // lease and journal after obtaining the cross-process operation lock.
    std::unique_ptr<iiFileProvider::LockFile> lockAfterValidation(int timeoutMs, const std::atomic_bool *authority) {
        auto lock = std::make_unique<iiFileProvider::LockFile>(iiFileProvider::Directory(files.root).filePath(".society-sync/operation.lock"));
        lock->setStaleLockTime(0);
        if (!lock->tryLock(timeoutMs)) { fail("sync_store_busy"); return {}; }
        // A retry may have waited for disk between the dispatch check and
        // successful admission. A new connection never renews an old lease.
        if (authority && !authority->load(std::memory_order_acquire)) {
            fail("sync_peer_not_authorized");
            return {};
        }
        if (!journalIntact()) return {};
        if (!files.recoverPendingInstallations()) { fail(files.error); return {}; }
        return lock;
    }
    QJsonObject readSnapshot(const std::function<QJsonObject()>& read) {
        if (!ready()) return failed();
        return readValidatedSnapshot(read);
    }
    // Only for synchronous reads after ready(), before a callback or scan.
    // Keep the journal and classification barriers around each snapshot.
    QJsonObject readValidatedSnapshot(const std::function<QJsonObject()>& read) {
        if(!journalIntact()||!classificationReady(".iisacc.json")||!sql("SAVEPOINT protocol_read"))return failed();
        bool released=false;const auto cleanup=qScopeGuard([&]{if(!released)sql("RELEASE protocol_read");});
        auto result=read();if(!classificationReady(".iisacc.json")||!sql("RELEASE protocol_read"))return failed();released=true;return result;
    }
    QJsonObject validatedNamespace() {
        if (!journalIntact() || !classificationReady(".iisacc.json")) return {};
        auto state = journal().state();
        if (state.isEmpty()) { fail("namespace_read_failed"); return {}; }
        if (!classificationReady(".iisacc.json")) return {};
        state.insert("role", meta("host").isEmpty() ? "authority" : "replica");
        return error.isEmpty() ? state : QJsonObject();
    }
    QJsonObject hostChanges(qint64 after, qint64 through) {
        auto result = journal().changes(after, through, false);
        result.insert("container", drive->identifier());
        result.insert("replica", id);
        return result;
    }
    QJsonObject driveRequest(const QJsonObject &request, const std::atomic_bool *authority) {
        const auto action = request.value("action").toString();
        // Version-pinned payload reads check the native identity on the open
        // handle. Unpinned reads and mutations retain the cross-process lock.
        std::unique_ptr<iiFileProvider::LockFile> operation;
        const bool pinnedRead = action == "drive.read" && request.value("version").isString()
            && !request.value("version").toString().isEmpty();
        if (pinnedRead) {
            if (!ready()) return failed();
        } else {
            operation = lock(0, authority); if (!operation) return failed();
        }
        if(!classificationReady(".iisacc.json"))return failed();
        if (!meta("host").isEmpty()) return failed("mirror_cannot_be_primary_host");
        if (!error.isEmpty()) return failed();
        if (request.value("container").toString() != drive->identifier() || !drive->isReady())
            return failed("remote_container_changed");
        const auto success = [this](QJsonObject result) {
            if(!classificationReady(".iisacc.json"))return failed();
            result.insert("ok", true); result.insert("container", drive->identifier()); return result;
        };
        QJsonArray sections;
        for (const auto section : iiSocietyContainer::allStoreSections())
            sections.append(QJsonObject{{"path", iiSocietyContainer::storeSectionKey(section)},
                {"key", iiSocietyContainer::storeSectionKey(section)}, {"name", iiSocietyContainer::storeSectionName(section)},
                {"kind", "directory"}, {"size", "0"}});
        if (action == "drive.describe")
            return success({{"driveProtocol", 1}, {"sections", sections}, {"chunkBytes", QString::number(Replica::ChunkBytes)},
                {"fileInformationSchema", 1}, {"classificationBindingVersion", 1},
                {"operations", QJsonArray{"catalog", "list", "stat", "inspect", "read", "write", "mkdir", "classificationBinding"}}});
        if (action == "drive.catalog") {
            // A keyset cursor and namespace revision prevent mixed snapshots.
            // This reads committed metadata only, without hashing file bodies.
            const auto revision = journal().state().value("sequence").toString();
            const auto cursor = request.value("cursor").toString();
            if ((request.contains("cursor") && !request.value("cursor").isString())
                || (!cursor.isEmpty() && physical(cursor).isEmpty())) return failed("invalid_drive_cursor");
            if ((!cursor.isEmpty() || request.contains("revision")) && request.value("revision").toString() != revision)
                return failed("drive_snapshot_changed");
            QSqlQuery query(db); query.prepare("SELECT path,data,stamp FROM entries WHERE path>? ORDER BY path");
            query.addBindValue(cursor.isEmpty() ? QStringLiteral("") : cursor);
            if (!query.exec()) return failed("drive_catalog_unavailable");
            QJsonArray entries; QString last; bool more = false; qsizetype bytes = 0;
            while (query.next()) {
                const auto entry = QJsonDocument::fromJson(query.value(1).toByteArray()).object();
                const auto key = query.value(0).toString(), native = physical(key);
                if (entry.value("kind") == "deleted" || native.isEmpty() || detail::providerControlPath(key)) continue;
                // Do not export private clocks, local addresses or provider credentials.
                QJsonObject value{{"path", entry.value("path")}, {"kind", entry.value("kind")},
                    {"size", entry.value("size")}, {"version", entry.value("version")}, {"hash", entry.value("hash")}};
                if (entry.value("kind") == "file") value.insert("information", QJsonObject{{"provider", "iiFileProvider"}, {"action", "drive.inspect"}, {"schema", 1}});
                detail::FileState current;
#ifdef Q_OS_WIN
                // The confined handle already supplies LastWriteTime. Opening
                // the path again would revalidate the drive per row and mix
                // two observations if an item changed during enumeration.
                if (files.state(native, &current) && current.kind == entry.value("kind").toString()
                    && !current.stamp.isEmpty() && current.stamp == query.value(2).toString())
                    value.insert("modified", QString::number(current.windowsModifiedMs));
#else
                const auto metadata = drive->entry(native);
                if (metadata && files.state(native, &current) && current.stamp == query.value(2).toString()) {
                    const auto time = std::filesystem::file_time_type::clock::to_sys(metadata.value->lastModified);
                    value.insert("modified", QString::number(std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count()));
                }
#endif
                const auto length = json(value).size();
                if (entries.size() == 128 || bytes + length > 240 * 1024) { more = true; break; }
                entries.append(value); bytes += length; last = query.value(0).toString();
            }
            if (more && last.isEmpty()) return failed("drive_entry_too_large");
            return success({{"entries", entries}, {"revision", revision}, {"nextCursor", more ? last : QString()}});
        }
        const auto path = request.value("path").toString();
        if (request.contains("path") && !request.value("path").isString()) return failed("invalid_drive_path");
        QString native = physical(path);
        if (!path.contains('/')) for (const auto section : iiSocietyContainer::allStoreSections())
            if (path == iiSocietyContainer::storeSectionKey(section)) native = iiSocietyContainer::storeSectionName(section);
        if (path.isEmpty() && action == "drive.list") return success({{"entries", sections}, {"nextCursor", ""}, {"version", drive->identifier()}});
        if (native.isEmpty() || detail::providerControlPath(path)) return failed("invalid_drive_path");
        detail::FileState state;
        if (!files.state(native, &state)) return failed(files.error);
        if (action == "drive.classificationBinding") {
            // This assertion is meaningful only within the authenticated host
            // channel: it is not an independent signature. Both revisions and
            // the provider-owned document must still describe the live files.
            const auto assetRevision = request.value("assetRevision"), documentRevision = request.value("documentRevision");
            if (!assetRevision.isString() || !documentRevision.isString()
                || !hex(assetRevision.toString()) || !hex(documentRevision.toString())) return failed("invalid_classification_revision");
            const auto documentPath = path + ".iisacc.json", documentNative = native + ".iisacc.json";
            if (physical(documentPath) != documentNative) return failed("classification_unavailable");
            const auto ledger = journal(); const auto asset = ledger.object(path), document = ledger.object(documentPath);
            if (asset.value("kind") != "file" || document.value("kind") != "file"
                || asset.value("revision") != assetRevision || document.value("revision") != documentRevision)
                return failed("classification_revision_changed");
            QString assetStamp, documentStamp;
            const auto currentAsset = entry(path, &assetStamp), currentDocument = entry(documentPath, &documentStamp);
            detail::FileState documentState; qint64 assetSize = 0, documentSize = 0;
            if (currentAsset.value("version") != asset.value("version") || currentDocument.value("version") != document.value("version")
                || state.kind != "file" || state.stamp != assetStamp || !files.state(documentNative, &documentState)
                || documentState.kind != "file" || documentState.stamp != documentStamp
                || !number(asset.value("size"), &assetSize) || !number(document.value("size"), &documentSize)
                || state.size != assetSize || documentState.size != documentSize
                || documentState.size <= 0 || documentState.size > 256 * 1024)
                return failed("classification_uncommitted_or_changed");
            const auto bytes = files.read(documentNative, 0, documentState.size, documentState.stamp);
            if (!files.error.isEmpty() || bytes.size() != documentState.size || digest(bytes) != document.value("hash").toString())
                return failed("classification_uncommitted_or_changed");
            try {
                const auto root = std::filesystem::path(files.root.toStdU16String());
                iiFileProvider::DirectoryMetadataIndex index(root, iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
                const auto address = native.toUtf8().toStdString();
                if (!index.contains(address)) return failed("classification_owner_unverified");
                const auto original = index.read(address);
                if (!original || QByteArray::fromStdString(*original) != bytes) return failed("classification_owner_unverified");
                const auto documentObject = QJsonDocument::fromJson(bytes).object();
                const auto declaredIdentity = documentObject.value("nativeIdentity").toString();
                const auto observedIdentity = QString::fromStdString(index.inspectAsset(address).identity);
                if (declaredIdentity.isEmpty() || declaredIdentity != observedIdentity || index.read(address) != original)
                    return failed("classification_owner_unverified");
            } catch (...) { return failed("classification_owner_unverified"); }
            detail::FileState assetAfter, documentAfter;
            if (!files.state(native, &assetAfter) || !files.state(documentNative, &documentAfter)
                || assetAfter.stamp != state.stamp || documentAfter.stamp != documentState.stamp)
                return failed("classification_uncommitted_or_changed");
            const auto namespaceState = ledger.state();
            return success({{"schema", 1}, {"path", path}, {"namespace", namespaceState.value("namespace")},
                {"authority", namespaceState.value("authority")}, {"assetRevision", asset.value("revision")},
                {"documentRevision", document.value("revision")}, {"assetVersion", asset.value("version")},
                {"documentVersion", document.value("version")}, {"assetHash", asset.value("hash")},
                {"documentHash", document.value("hash")}, {"assetSize", asset.value("size")}, {"documentSize", document.value("size")}});
        }
        if (action == "drive.inspect") {
            if (state.kind != "file") return failed(state.kind == "deleted" ? "drive_entry_unavailable" : "not_file");
            qint64 offset = 0;
            if (request.contains("offset") && !number(request.value("offset"), &offset)) return failed("invalid_offset");
            const auto expected = request.value("version").toString(), informationVersion = request.value("informationVersion").toString();
            if ((request.contains("version") && (!request.value("version").isString() || expected != state.stamp))) return failed("drive_file_changed");
            if (offset && (expected.isEmpty() || !hex(informationVersion))) return failed("inspection_version_required");
            if (request.contains("informationVersion") && !hex(informationVersion)) return failed("invalid_information_version");
            const auto storage = iiSocietyContainer::SharedStorage::open(files.root);
            if (!storage || storage->drive().identifier() != drive->identifier()) return failed("remote_container_changed");
            std::optional<iiSocietyContainer::StoreSection> section;
            for (const auto value : iiSocietyContainer::allStoreSections())
                if (iiSocietyContainer::storeSectionKey(value) == path.section('/', 0, 0)) section = value;
            if (!section || !path.contains('/')) return failed("invalid_drive_path");
            const auto information = storage->fileInformation(*section, path.section('/', 1));
            if (information.isEmpty()) return failed("drive_information_unavailable");
            detail::FileState after;
            if (!files.state(native, &after) || after.stamp != state.stamp) return failed("drive_file_changed");
            const auto document = json(information);
            const auto token = digest(document);
            if (!informationVersion.isEmpty() && token != informationVersion) return failed("drive_information_changed");
            if (offset > document.size()) return failed("invalid_offset");
            const auto bytes = document.mid(offset, Replica::ChunkBytes);
            return success({{"path", path}, {"kind", "file"}, {"version", after.stamp}, {"informationVersion", token},
                {"format", "iiFileProvider.FileInformation"}, {"schema", 1}, {"offset", QString::number(offset)},
                {"size", QString::number(document.size())}, {"data", QString::fromLatin1(bytes.toBase64())},
                {"eof", offset + bytes.size() == document.size()}});
        }
        if (action == "drive.stat" && state.kind == "file") {
            // Finish derived metadata before issuing a pinned native version.
            // Preview attribute publication must not interrupt a later read.
            try { (void)iiFileProvider::native::Presentation::prepare(std::filesystem::path(
                iiFileProvider::Directory(files.root).filePath(native).toStdU16String())); } catch (...) {}
            if (!files.state(native, &state)) return failed(files.error);
        }
        const auto metadata = [&](const QString &key, const detail::FileState &value) {
            QJsonObject result{{"path", key}, {"name", key.section('/', -1)}, {"kind", value.kind},
                {"size", QString::number(value.size)}, {"version", value.stamp}};
            if (value.kind == "file") result.insert("information", QJsonObject{{"provider", "iiFileProvider"}, {"action", "drive.inspect"}, {"schema", 1}});
            return result;
        };
        if (action == "drive.list") {
            if (state.kind != "directory") return failed("not_directory");
            const auto cursor = request.value("cursor").toString();
            if ((request.contains("cursor") && !request.value("cursor").isString()) || cursor.contains('/')
                || (!cursor.isEmpty() && physical(path + '/' + cursor).isEmpty())) return failed("invalid_drive_cursor");
            if ((!cursor.isEmpty() || request.contains("version")) && request.value("version").toString() != state.stamp)
                return failed("drive_directory_changed");
            bool ok = false; const auto names = files.list(native, &ok); if (!ok) return failed(files.error);
            QJsonArray entries; QString last; bool more = false; qsizetype bytes = 0;
            for (const auto &name : names) {
                const auto key = path + '/' + name;
                if (name <= cursor || detail::indexControlName(name) || detail::providerControlPath(key)) continue;
                // An unaddressable public child must not turn a partial page
                // into an apparently complete listing. Private provider state
                // remains hidden, as it is outside the public namespace.
                if (physical(key).isEmpty()) return failed("unsupported_or_unavailable_entry");
                detail::FileState child; if (!files.state(native + '/' + name, &child) || child.kind == "deleted") continue;
                const auto value = metadata(key, child); const auto length = json(value).size();
                if (entries.size() == 128 || bytes + length > 240 * 1024) { more = true; break; }
                entries.append(value); bytes += length; last = name;
            }
            detail::FileState after;
            if (!files.state(native, &after) || after.stamp != state.stamp) return failed("drive_directory_changed");
            return success({{"entries", entries}, {"nextCursor", more ? last : QString()}, {"version", state.stamp}});
        }
        if (action == "drive.stat" || action == "drive.read") {
            if (state.kind == "deleted") return failed("drive_entry_unavailable");
            if (request.contains("version") && request.value("version").toString() != state.stamp) return failed("drive_file_changed");
            auto result = metadata(path, state);
            if (action == "drive.stat") return success(result);
            qint64 offset = 0;
            if (state.kind != "file") return failed("not_file");
            if (!number(request.value("offset"), &offset) || offset > state.size) return failed("invalid_offset");
            const auto data = files.read(native, offset, Replica::ChunkBytes, state.stamp);
            if (!files.error.isEmpty()) return failed(files.error);
            // A rename or drive/binding replacement can race a descriptor read.
            // Revalidate both the path and authority before exposing bytes.
            if (!ready() || !classificationReady(".iisacc.json")) return failed();
            if (!meta("host").isEmpty()) return failed("mirror_cannot_be_primary_host");
            if (request.value("container").toString() != drive->identifier() || !drive->isReady())
                return failed("remote_container_changed");
            detail::FileState after;
            if (!files.state(native, &after) || after.kind != "file" || after.stamp != state.stamp)
                return failed("drive_file_changed");
            result.insert("data", QString::fromLatin1(data.toBase64())); result.insert("offset", QString::number(offset));
            result.insert("eof", offset + data.size() == state.size); return success(result);
        }
        if (action != "drive.write" && action != "drive.mkdir") return failed("unsupported_drive_action");
        // Section roots are immutable. Only an immediate child of an existing
        // directory can be created, and publication never replaces a target.
        if (!path.contains('/') || state.kind != "deleted") return failed("drive_entry_exists_or_protected");
        const auto parent = native.left(native.lastIndexOf('/')); detail::FileState directory;
        if (!files.state(parent, &directory) || directory.kind != "directory") return failed("not_directory");
        if (action == "drive.mkdir") {
            if (!files.mkdir(native)) return failed(files.error);
        } else {
            const auto data = request.value("data");
            if (!data.isString() || data.toString().size() > ((Replica::ChunkBytes + 2) / 3) * 4) return failed("invalid_drive_data");
            const auto decoded = QByteArray::fromBase64Encoding(data.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded || decoded.decoded.size() > Replica::ChunkBytes) return failed("invalid_drive_data");
            // Staging shares the destination filesystem, including separate Files
            // volumes. A no-replace hard link publishes only complete bytes.
            std::optional<iiFileProvider::TemporaryLease> lease;
            try {
                lease.emplace(std::filesystem::path(drive->resolvePath(parent).toStdU16String()), iiFileProvider::TemporaryLease::Mode::Shared);
            } catch (...) { return failed("temporary_area_unavailable"); }
            if (!lease->locked()) return failed("temporary_area_unavailable");
            const auto temporary = parent + "/.society-write-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
            const auto cleanup = qScopeGuard([&] { files.remove(temporary); });
            if (!files.append(temporary, 0, decoded.decoded) || !files.preserve(temporary, native)) return failed("drive_write_failed_or_exists");
        }
        const bool indexed = refresh(path);
        if (!files.state(native, &state)) return success({{"path", path}, {"indexPending", true}});
        auto result = metadata(path, state); result.insert("indexPending", !indexed); return success(result);
    }
    QString meta(const QString &key) const {
        QSqlQuery q(db); q.prepare("SELECT value FROM metadata WHERE key=?"); q.addBindValue(key);
        if (q.exec() && q.next()) return q.value(0).toString();
        if (q.lastError().isValid()) fail(q.lastError().text());
        return {};
    }
    bool setMeta(const QString &key, const QString &value) {
        QSqlQuery q(db); q.prepare("INSERT INTO metadata(key,value) VALUES(?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value WHERE metadata.value<>excluded.value");
        q.addBindValue(key); q.addBindValue(value); return q.exec() || fail(q.lastError().text());
    }
    QJsonObject binding() const {
        const auto host = meta("host");
        if (host.isEmpty()) return {};
        const QJsonObject result{{"schema", 1}, {"host", host}, {"replica", meta("hostReplica")},
            {"container", meta("target")}, {"scope", meta("scope")},
            {"complete", meta("bootstrapComplete") == "1"}, {"recovery", meta("detached")}};
        return error.isEmpty() ? result : QJsonObject();
    }
    bool writeBinding() {
        const auto value = binding(); if (value.isEmpty()) return error.isEmpty();
        detail::FileState state;
        if (!files.state(".society-sync/mirror.json", &state)) return fail(files.error);
        const auto bytes = json(value);
        if(state.kind=="file"&&state.size==bytes.size()) {
            const auto existing=files.read(".society-sync/mirror.json",0,bytes.size(),state.stamp);
            if(!files.error.isEmpty())return fail(files.error);
            if(existing==bytes)return true;
        }
        iiFileProvider::SaveFile output(iiFileProvider::Directory(files.root).filePath(".society-sync/mirror.json"));
        if (!output.open(QIODevice::WriteOnly) || !output.setPermissions(iiFileProvider::FileDevice::ReadOwner | iiFileProvider::FileDevice::WriteOwner)
            || output.write(bytes) != bytes.size() || !output.commit()) return fail("mirror_binding_write_failed");
        return true;
    }
    // A committed plan precedes every rename. Section roots never disappear,
    // so SocietyDrive can still open the source after a crash at any step.
    bool resumeAdoption() {
        if (meta("adoption") != "detaching") return writeBinding();
        if (!writeBinding()) return false;
        const auto adopted = iiSocietyContainer::SocietyDrive::adoptReplicaIdentity(
            files.root, meta("container"), meta("target"), &error);
        if (!adopted) return false;
        drive = adopted;
        QSqlQuery plan(db);
        if (!plan.exec("SELECT path,target FROM detach ORDER BY path")) return fail(plan.lastError().text());
        while (plan.next()) {
            if (!files.detach(plan.value(0).toString(), plan.value(1).toString())) return fail(files.error);
        }
        plan.finish();
        if (!db.transaction()) return fail("journal_transaction_failed");
        const bool ok = sql("DELETE FROM entries") && sql("DELETE FROM peers") && sql("DELETE FROM detach") && sql("DELETE FROM sync_snapshots") && journal().clear()
            && setMeta("container", drive->identifier()) && setMeta("sequence", "0") && setMeta("counter", "0")
            && setMeta("replica", QUuid::createUuid().toString(QUuid::WithoutBraces))
            && setMeta("adoption", "pulling");
        if (!ok || !db.commit()) { db.rollback(); return fail("adoption_commit_failed"); }
        id = meta("replica"); return writeBinding();
    }
    QJsonObject entry(const QString &path, QString *stamp = nullptr) const {
        QSqlQuery q(db); q.prepare("SELECT data,stamp,sequence FROM entries WHERE path=?"); q.addBindValue(path);
        if (!q.exec()) { fail(q.lastError().text()); return {}; } if (!q.next()) return {};
        auto e = QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        if (stamp) *stamp = q.value(1).toString(); e.insert("sequence", QString::number(q.value(2).toLongLong())); return e;
    }
    // Record only an actual host transfer installed at this path. Equal bytes
    // that were already present on the device are not installation evidence.
    // The caller encloses this update and the entry update in one savepoint.
    bool recordHostMaterialization(const QString &peer, const QJsonObject &entry, const detail::FileState &state) {
        if (state.kind != "file" || state.stamp.isEmpty() || state.identity.isEmpty()) return fail("installed_file_identity_unavailable");
        QSqlQuery q(db);
        q.prepare("INSERT INTO sync_host_materializations(path,scope,peer,container,authority,revision,stamp,identity) VALUES(?,?,?,?,?,?,?,?) "
                  "ON CONFLICT(path,scope,peer,container,authority) DO UPDATE SET revision=excluded.revision,stamp=excluded.stamp,identity=excluded.identity");
        q.addBindValue(entry.value("path").toString()); q.addBindValue(scope); q.addBindValue(peer);
        q.addBindValue(meta("target")); q.addBindValue(meta("hostReplica"));
        q.addBindValue(entry.value("revision").toString()); q.addBindValue(state.stamp); q.addBindValue(state.identity);
        return q.exec() || fail(q.lastError().text());
    }
    // Match durable transfer provenance against the currently authenticated
    // host, committed revision, and still-present native state. A false result
    // never authorizes adoption; callers distinguish storage errors via ok.
    bool hostMaterializationMatches(const QString &peer, const QJsonObject &entry, const detail::FileState &state, bool *matches) const {
        return hostInstallationRecorded(peer, entry, state.stamp, state.identity, matches);
    }
    bool hostInstallationRecorded(const QString &peer, const QJsonObject &entry, const QString &stamp,
                                  const QString &identity, bool *matches) const {
        *matches = false; QSqlQuery q(db);
        q.prepare("SELECT revision,stamp,identity FROM sync_host_materializations WHERE path=? AND scope=? AND peer=? AND container=? AND authority=?");
        q.addBindValue(entry.value("path").toString()); q.addBindValue(scope); q.addBindValue(peer);
        q.addBindValue(meta("target")); q.addBindValue(meta("hostReplica"));
        if (!q.exec()) return fail(q.lastError().text());
        if (!q.next()) return true;
        *matches = !identity.isEmpty() && q.value(0).toString() == entry.value("revision").toString()
            && q.value(1).toString() == stamp && q.value(2).toString() == identity;
        return true;
    }
    // Advance an existing installation observation only after the caller has
    // rehashed identical bytes on the same native file. Rows with no recorded
    // identity (including older schema rows) remain unverified, never adopted.
    bool refreshHostMaterialization(const QString &path, const QJsonObject &entry,
                                    const QString &oldStamp, const detail::FileState &state) {
        if (meta("host").isEmpty() || state.identity.isEmpty() || !entry.contains("revision")
            || journal().object(path).value("revision") != entry.value("revision")) return true;
        QSqlQuery q(db);
        q.prepare("UPDATE sync_host_materializations SET stamp=? WHERE path=? AND scope=? AND peer=? AND container=? "
                  "AND authority=? AND revision=? AND stamp=? AND identity=?");
        q.addBindValue(state.stamp); q.addBindValue(path); q.addBindValue(scope); q.addBindValue(meta("host"));
        q.addBindValue(meta("target")); q.addBindValue(meta("hostReplica")); q.addBindValue(entry.value("revision").toString());
        q.addBindValue(oldStamp); q.addBindValue(state.identity);
        return q.exec() || fail(q.lastError().text());
    }
    struct ClassificationRebind final {
        QString path, peer, operation;
        QJsonObject entry, proof;
        QByteArray document;
    };
    // The stored assertion is meaningful only for this already authenticated
    // mirror. Both revisions must be present in its verified host journal;
    // the assertion and the operation digest are never treated as credentials.
    bool classificationEvidence(const QString &peer,const QJsonObject &proof,QJsonObject *assetOut,QJsonObject *documentOut) {
        const QSet<QString> allowed{"ok","container","schema","path","namespace","authority","assetRevision","documentRevision",
            "assetVersion","documentVersion","assetHash","documentHash","assetSize","documentSize"};
        const auto keys=proof.keys();const auto path=proof.value("path").toString(),native=physical(path);
        const auto ledger=journal();const auto state=ledger.state();
        if(peer.isEmpty() || peer!=meta("host") || native.isEmpty() || path.endsWith(".iisacc.json",Qt::CaseInsensitive) ||
           physical(path+".iisacc.json")!=native+".iisacc.json" || QSet<QString>(keys.begin(),keys.end())!=allowed ||
           proof.value("schema")!=1 || !proof.value("ok").toBool() || proof.value("container")!=drive->identifier() ||
           proof.value("namespace")!=state.value("namespace") || proof.value("authority")!=state.value("authority") ||
           proof.value("authority")!=meta("hostReplica"))return fail("invalid_classification_binding");
        const auto projected=[&](const QString &revision) {
            const auto stored=ledger.revision(revision);auto value=stored.value("object").toObject();
            for(const auto *key:{"namespace","authority","revision","sequence"})value.insert(key,stored.value(key));
            return value;
        };
        const auto asset=projected(proof.value("assetRevision").toString());
        const auto document=projected(proof.value("documentRevision").toString());
        qint64 assetSize=0,documentSize=0;
        if(!Replica::validRecord(asset) || !Replica::validRecord(document) || !ledger.contains(asset) || !ledger.contains(document) ||
           asset.value("path")!=path || document.value("path")!=path+".iisacc.json" ||
           asset.value("kind")!="file" || document.value("kind")!="file" ||
           proof.value("assetRevision")!=asset.value("revision") || proof.value("documentRevision")!=document.value("revision") ||
           proof.value("assetVersion")!=asset.value("version") || proof.value("documentVersion")!=document.value("version") ||
           proof.value("assetHash")!=asset.value("hash") || proof.value("documentHash")!=document.value("hash") ||
           proof.value("assetSize")!=asset.value("size") || proof.value("documentSize")!=document.value("size") ||
           !number(proof.value("assetSize"),&assetSize) || !number(proof.value("documentSize"),&documentSize) ||
           documentSize<=0 || documentSize>256*1024)return fail("invalid_classification_binding");
        *assetOut=asset;*documentOut=document;return true;
    }
    QString classificationOperation(const QString &peer,const QJsonObject &proof) const {
        return digest(json({{"scope",scope},{"peer",peer},{"container",drive->identifier()},{"authority",meta("hostReplica")},
            {"assetRevision",proof.value("assetRevision")},{"documentRevision",proof.value("documentRevision")}}));
    }
    bool classificationPendingMatches(const ClassificationRebind &item) {
        QSqlQuery q(db);q.prepare("SELECT peer,entry,proof,document,operation FROM sync_classification_rebinds WHERE path=?");
        q.addBindValue(item.path);if(!q.exec())return fail(q.lastError().text());
        return q.next() && q.value(0).toString()==item.peer && q.value(1).toByteArray()==json(item.entry) &&
            q.value(2).toByteArray()==json(item.proof) && q.value(3).toByteArray()==item.document && q.value(4).toString()==item.operation;
    }
    bool classificationOriginalMatches(const QString &peer,const QJsonObject &asset,detail::FileState *matched=nullptr) {
        const auto path=asset.value("path").toString();QString stamp;const auto local=entry(path,&stamp);
        detail::FileState state;bool installed=false;
        if(local.value("revision")!=asset.value("revision") || local.value("version")!=asset.value("version") ||
           !files.state(physical(path),&state) || state.kind!="file" || state.stamp!=stamp ||
           state.size!=asset.value("size").toString().toLongLong() ||
           !hostMaterializationMatches(peer,asset,state,&installed) || !installed)
            return fail("classification_binding_unavailable");
        if(matched)*matched=std::move(state);
        return true;
    }
    bool classificationOldDocumentMatches(const QString &peer,const QString &path) {
        const auto companion=path+".iisacc.json";QString stamp;const auto local=entry(companion,&stamp);
        detail::FileState state;bool installed=false;
        if(!local.contains("revision") || !files.state(physical(companion),&state) || state.kind!="file" || state.stamp!=stamp ||
           !hostMaterializationMatches(peer,local,state,&installed) || !installed)
            return fail("classification_binding_unavailable");
        return true;
    }
    bool classificationCompletedElsewhere(const ClassificationRebind &item,const QJsonObject &document) {
        QSqlQuery remaining(db);remaining.prepare("SELECT 1 FROM sync_classification_rebinds WHERE path=?");
        remaining.addBindValue(item.path);if(!remaining.exec())return fail(remaining.lastError().text());
        const bool exists=remaining.next();remaining.finish();
        detail::FileState state;bool installed=false;QString stamp;
        const auto local=entry(item.path+".iisacc.json",&stamp);
        return !exists && local.value("revision")==document.value("revision") &&
            files.state(physical(item.path+".iisacc.json"),&state) && state.kind=="file" && state.stamp==stamp &&
            hostMaterializationMatches(item.peer,document,state,&installed) && installed;
    }
    // Record the bounded candidate before touching either public document.
    // A different operation at the same path is a conflict, never an update.
    bool rememberClassificationRebind(const ClassificationRebind &item) {
        QSqlQuery q(db);q.prepare("INSERT OR IGNORE INTO sync_classification_rebinds(path,peer,entry,proof,document,operation) VALUES(?,?,?,?,?,?)");
        q.addBindValue(item.path);q.addBindValue(item.peer);q.addBindValue(json(item.entry));q.addBindValue(json(item.proof));
        q.addBindValue(item.document);q.addBindValue(item.operation);
        if(!q.exec())return fail(q.lastError().text());
        return classificationPendingMatches(item) || fail("classification_rebind_conflict");
    }
    // The caller owns the operation lock. The provider's barrier remains in
    // place while the potentially large original is hashed without that lock.
    // Journal installation is durable before the barrier can be released.
    bool resumeClassificationRebind(const ClassificationRebind &item,std::unique_ptr<iiFileProvider::LockFile> &operation) {
        QJsonObject asset,document;detail::FileState original;
        if(!classificationEvidence(item.peer,item.proof,&asset,&document) || item.path!=item.proof.value("path").toString() ||
           item.entry!=document || item.operation!=classificationOperation(item.peer,item.proof) ||
           item.document.size()!=document.value("size").toString().toLongLong() ||
           digest(item.document)!=document.value("hash").toString() || !classificationPendingMatches(item) ||
           !classificationOriginalMatches(item.peer,asset,&original))return fail("classification_rebind_conflict");
        try {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(files.root.toStdU16String()),
                                                        iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
            const auto native=physical(item.path);
            std::optional<ClassificationPublication> publishing(std::in_place,files.root,native);
            iiFileProvider::ReplicaRebindRequest request;request.asset=native.toUtf8().toStdString();
            request.operation=item.operation.toStdString();request.document=item.document.toStdString();
            request.accepted={scope.toStdString(),item.peer.toUtf8().toStdString(),drive->identifier().toStdString(),
                meta("hostReplica").toStdString(),asset.value("revision").toString().toStdString(),
                document.value("revision").toString().toStdString(),asset.value("hash").toString().toStdString(),
                document.value("hash").toString().toStdString(),std::uint64_t(asset.value("size").toString().toULongLong()),
                std::uint64_t(document.value("size").toString().toULongLong())};
            using Action=iiFileProvider::ReplicaRebindRequest::Action;using Phase=iiFileProvider::ReplicaRebindResult::Phase;
            request.action=Action::Inspect;auto result=index.replicaRebind(request,verificationCancellation);
            if(result.phase==Phase::Absent || result.phase==Phase::Conflict) {
                if(!classificationOldDocumentMatches(item.peer,item.path))return false;
                request.action=Action::Prepare;result=index.replicaRebind(request,verificationCancellation);
            }
            if(result.phase==Phase::Prepared) {request.action=Action::Publish;result=index.replicaRebind(request,verificationCancellation);}
            for(int attempt=0;result.phase==Phase::Published || result.phase==Phase::Bound;++attempt) {
                operation.reset();request.action=Action::Bind;
                try {result=index.replicaRebind(request,verificationCancellation);}
                catch(...) {publishing.reset();operation=lock(2000);throw;}
                // An operation owner can be waiting on the same source.
                // Never invert operation -> source on re-entry.
                publishing.reset();
                operation=lock(2000);if(!operation)return false;
                publishing.emplace(files.root,native);
                QJsonObject checkedAsset,checkedDocument;detail::FileState checked;
                if(!classificationEvidence(item.peer,item.proof,&checkedAsset,&checkedDocument) ||
                   checkedAsset!=asset || checkedDocument!=document || !classificationOriginalMatches(item.peer,asset,&checked))
                    return fail("classification_rebind_conflict");
                if(!classificationPendingMatches(item)) {
                    // A second recovery may have completed while this caller
                    // streamed the original. It must have removed exactly
                    // this row and durably recorded the installed revision.
                    if(result.phase==Phase::Completed && classificationCompletedElsewhere(item,document))return true;
                    return fail("classification_rebind_conflict");
                }
#ifdef Q_OS_WIN
                // A local preview can publish its ADS during the handoff.
                // A normalized stamp does not authorize Finalize. Bind again
                // without the operation lock, verifying every original byte.
                // Sustained churn leaves the durable request for recovery.
                if(result.phase==Phase::Bound && checked.windowsChangeTime!=original.windowsChangeTime) {
                    if(attempt!=0)return fail("classification_rebind_unavailable");
                    original=std::move(checked);
                    continue;
                }
#endif
                break;
            }
            if(result.phase==Phase::Completed) {request.action=Action::Finalize;result=index.replicaRebind(request,verificationCancellation);}
            if(result.phase!=Phase::Bound && result.phase!=Phase::Completed)return fail("classification_rebind_conflict");
            detail::FileState state;
            if(!files.state(physical(item.path+".iisacc.json"),&state) || state.kind!="file" ||
               state.catalogIdentity().isEmpty() || state.catalogIdentity()!=QString::fromStdString(result.documentIdentity) || state.size!=item.document.size() ||
               files.read(physical(item.path+".iisacc.json"),0,state.size,state.stamp)!=item.document ||
               !files.error.isEmpty())return fail("classification_rebind_conflict");
            if(!sql("SAVEPOINT classification_rebind"))return false;
            if(!save(item.entry,state.stamp) || !recordHostMaterialization(item.peer,item.entry,state)) {
                sql("ROLLBACK TO classification_rebind");sql("RELEASE classification_rebind");return false;
            }
            if(!sql("RELEASE classification_rebind"))return false;
            if(result.phase==Phase::Bound) {
                request.action=Action::Finalize;result=index.replicaRebind(request,verificationCancellation);
                if(result.phase!=Phase::Completed)return fail("classification_rebind_conflict");
            }
            // A draft is archived only after this exact document is the
            // verified host-confirmed binding. A newer draft remains intact.
            iiFileProvider::ReplicaEditRequest draft;draft.asset=request.asset;
            draft.action=iiFileProvider::ReplicaEditRequest::Action::Inspect;
            // Inspect/acknowledge may need a full recheck after a native
            // preview changes ctime, so do not hold the Society lock for it.
            operation.reset();
            try {
                const auto staged=index.replicaEdit(draft);
                if(staged.found && staged.document==request.document) {
                    draft.action=iiFileProvider::ReplicaEditRequest::Action::Acknowledge;draft.document=request.document;
                    if(!index.replicaEdit(draft).acknowledged)throw std::runtime_error("classification acknowledgement failed");
                }
            } catch(...) {publishing.reset();operation=lock(2000);throw;}
            publishing.reset();
            operation=lock(2000);if(!operation)return false;
            QJsonObject checkedAsset,checkedDocument;
            if(!classificationEvidence(item.peer,item.proof,&checkedAsset,&checkedDocument) || checkedAsset!=asset ||
               checkedDocument!=document || !classificationOriginalMatches(item.peer,asset))return fail("classification_rebind_conflict");
            if(!classificationPendingMatches(item)) {
                if(classificationCompletedElsewhere(item,document))return true;
                return fail("classification_rebind_conflict");
            }
            QSqlQuery remove(db);remove.prepare("DELETE FROM sync_classification_rebinds WHERE path=? AND peer=? AND entry=? AND proof=? AND document=? AND operation=?");
            remove.addBindValue(item.path);remove.addBindValue(item.peer);remove.addBindValue(json(item.entry));
            remove.addBindValue(json(item.proof));remove.addBindValue(item.document);remove.addBindValue(item.operation);
            return (remove.exec() && remove.numRowsAffected()==1) || fail("classification_rebind_commit_failed");
        } catch(...) {
            if(verificationCancellation.stop_requested() || (files.cancelled && files.cancelled()))return fail("cancelled");
            return fail("classification_rebind_unavailable");
        }
    }
    bool recoverClassificationRebinds() {
        QSqlQuery probe(db);if(!probe.exec("SELECT 1 FROM sync_classification_rebinds LIMIT 1"))return fail(probe.lastError().text());
        const bool pending=probe.next();probe.finish();if(!pending)return true;
        auto operation=lock(2000);if(!operation)return false;
        for(;;) {
            QSqlQuery q(db);if(!q.exec("SELECT path,peer,entry,proof,document,operation FROM sync_classification_rebinds ORDER BY path LIMIT 1"))return fail(q.lastError().text());
            if(!q.next())return true;
            ClassificationRebind item{q.value(0).toString(),q.value(1).toString(),q.value(5).toString(),
                QJsonDocument::fromJson(q.value(2).toByteArray()).object(),QJsonDocument::fromJson(q.value(3).toByteArray()).object(),q.value(4).toByteArray()};
            q.finish();if(!resumeClassificationRebind(item,operation))return false;
        }
    }
    struct HostClassificationEdit final {
        QString operation,status,receipt,revision;
        QJsonObject evidence;
    };
    // Authenticate through the existing controller session; these bounded
    // fields and the deterministic operation key only bind the request to a
    // particular host journal state and make a lost reply safely repeatable.
    bool validateHostClassificationRequest(const QJsonObject &request,QByteArray *candidate,QString *context) {
        const QSet<QString> allowed{"action","container","authority","path","assetRevision","documentRevision",
            "assetHash","documentHash","assetSize","documentSize","candidate","operation"};
        const auto keys=request.keys();const auto path=request.value("path").toString();
        qint64 assetSize=0,documentSize=0;
        if(json(request).size()>400000 || QSet<QString>(keys.begin(),keys.end())!=allowed || request.value("action")!="classification.propose" ||
           !meta("host").isEmpty() || request.value("container")!=drive->identifier() || request.value("authority")!=id ||
           physical(path).isEmpty() || path.endsWith(".iisacc.json",Qt::CaseInsensitive) ||
           !hex(request.value("assetRevision").toString()) || !hex(request.value("documentRevision").toString()) ||
           !hex(request.value("assetHash").toString()) || !hex(request.value("documentHash").toString()) ||
           !number(request.value("assetSize"),&assetSize) || !number(request.value("documentSize"),&documentSize) ||
           documentSize<=0 || documentSize>256*1024 || !request.value("candidate").isString())
            return fail("invalid_classification_proposal");
        const auto encoded=request.value("candidate").toString().toLatin1();
        const auto decoded=QByteArray::fromBase64Encoding(encoded,QByteArray::AbortOnBase64DecodingErrors);
        if(!decoded || decoded.decoded.isEmpty() || decoded.decoded.size()>256*1024 || decoded.decoded.toBase64()!=encoded)
            return fail("invalid_classification_proposal");
        const auto candidateHash=digest(decoded.decoded);
        const QJsonObject fields{{"scope",scope},{"container",drive->identifier()},{"authority",id},{"path",path},
            {"assetRevision",request.value("assetRevision")},{"documentRevision",request.value("documentRevision")},
            {"candidateHash",candidateHash}};
        if(request.value("operation").toString()!=digest(json(fields)))return fail("invalid_classification_proposal");
        *candidate=decoded.decoded;
        *context=digest(json({{"scope",scope},{"container",drive->identifier()},{"authority",id}}));
        return true;
    }
    bool hostClassificationBaseMatches(const QJsonObject &request,QJsonObject *assetOut,QJsonObject *documentOut) {
        const auto ledger=journal();const auto path=request.value("path").toString();
        auto asset=ledger.object(path),document=ledger.object(path+".iisacc.json");
        asset.remove("locations");document.remove("locations");
        if(asset.value("kind")!="file" || document.value("kind")!="file" ||
           asset.value("revision")!=request.value("assetRevision") || document.value("revision")!=request.value("documentRevision") ||
           asset.value("hash")!=request.value("assetHash") || document.value("hash")!=request.value("documentHash") ||
           asset.value("size")!=request.value("assetSize") || document.value("size")!=request.value("documentSize"))
            return fail("classification_proposal_stale");
        *assetOut=asset;*documentOut=document;return true;
    }
    bool hostClassificationRow(const QString &operation,HostClassificationEdit *item,bool *found) {
        QSqlQuery q(db);q.prepare("SELECT evidence,status,receipt,revision FROM sync_classification_host_edits WHERE operation=?");
        q.addBindValue(operation);if(!q.exec())return fail(q.lastError().text());
        *found=q.next();if(!*found)return true;
        item->operation=operation;item->evidence=QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        item->status=q.value(1).toString();item->receipt=q.value(2).toString();item->revision=q.value(3).toString();
        return true;
    }
    QString hostClassificationReceipt(const HostClassificationEdit &item,const QJsonObject &request,const QByteArray &candidate) const {
        return digest(json({{"operation",item.operation},{"context",item.evidence.value("context")},
            {"assetRevision",request.value("assetRevision")},{"documentRevision",item.revision},{"documentHash",digest(candidate)}}));
    }
    // Resume the exact durable intent under the host operation lock. The
    // provider retains both documents while the SQLite transaction commits
    // the new journal revision and its receipt as one durable decision.
    bool resumeHostClassificationEdit(HostClassificationEdit item) {
        const auto request=item.evidence.value("request").toObject();QByteArray candidate;QString context;
        if(!validateHostClassificationRequest(request,&candidate,&context) || request.value("operation")!=item.operation ||
           item.evidence.value("context")!=context || !item.evidence.value("expected").isString() ||
           !item.evidence.value("identity").isString() || !item.evidence.value("version").isString() ||
           !item.evidence.value("size").isString() ||
           (item.status!="prepared" && item.status!="committed" && item.status!="completed"))
            return fail("classification_proposal_conflict");
        const auto path=request.value("path").toString(),native=physical(path);
        const auto expected=item.evidence.value("expected").toString().toUtf8();
        qint64 originalSize=0;
        if(expected.size()!=request.value("documentSize").toString().toLongLong() || digest(expected)!=request.value("documentHash").toString() ||
           !number(item.evidence.value("size"),&originalSize) || originalSize!=request.value("assetSize").toString().toLongLong())
            return fail("classification_proposal_conflict");
        try {
            iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(files.root.toStdU16String()),
                                                        iiFileProvider::DirectoryMetadataIndex::Access::ReadWrite);
            std::optional<ClassificationPublication> publishing;
            if(item.status!="completed")publishing.emplace(files.root,native);
            iiFileProvider::HostMetadataEditRequest edit;edit.asset=native.toUtf8().toStdString();
            edit.operation=item.operation.toStdString();edit.context=context.toStdString();
            edit.expected=expected.toStdString();edit.document=candidate.toStdString();
            edit.original={item.evidence.value("identity").toString().toStdString(),item.evidence.value("version").toString().toStdString(),
                           std::uint64_t(originalSize)};
            using Action=iiFileProvider::HostMetadataEditRequest::Action;using Phase=iiFileProvider::HostMetadataEditResult::Phase;
            edit.action=Action::Inspect;auto result=index.hostMetadataEdit(edit);
            if(item.status=="prepared") {
                QJsonObject asset,document;if(!hostClassificationBaseMatches(request,&asset,&document))return false;
                if(result.phase==Phase::Absent || result.phase==Phase::Conflict) {
                    edit.action=Action::Prepare;result=index.hostMetadataEdit(edit);
                }
                if(result.expected!=edit.expected || result.document!=edit.document)return fail("classification_proposal_conflict");
                if(result.phase==Phase::Prepared) {edit.action=Action::Publish;result=index.hostMetadataEdit(edit);}
                if(result.phase!=Phase::Published)return fail("classification_proposal_conflict");
                const auto companion=path+".iisacc.json";detail::FileState state;
                if(!files.state(physical(companion),&state) || state.kind!="file" || state.size!=candidate.size() ||
                   files.read(physical(companion),0,state.size,state.stamp)!=candidate || !files.error.isEmpty())
                    return fail("classification_proposal_conflict");
                if(!db.transaction())return fail("journal_transaction_failed");
                bool committed=false;const auto rollback=qScopeGuard([&] {if(!committed)db.rollback();});
                QString oldStamp;auto old=entry(companion,&oldStamp);
                auto clock=old.value("clock").toObject();const auto counter=qMax(meta("counter").toLongLong(),clock.value(id).toString().toLongLong())+1;
                if(old.value("version")!=document.value("version") || counter>MaxCounter ||
                   (clock.size()>63 && !clock.contains(id)) || !setMeta("counter",QString::number(counter)))
                    return fail("classification_proposal_conflict");
                clock.insert(id,QString::number(counter));old.insert("clock",clock);
                old.insert("size",QString::number(candidate.size()));old.insert("hash",digest(candidate));
                if(!save(old,state.stamp))return false;
                const auto recorded=journal().object(companion);item.revision=recorded.value("revision").toString();
                item.receipt=hostClassificationReceipt(item,request,candidate);
                if(!hex(item.revision) || recorded.value("hash")!=digest(candidate) || recorded.value("size")!=QString::number(candidate.size()))
                    return fail("classification_proposal_conflict");
                QSqlQuery update(db);update.prepare("UPDATE sync_classification_host_edits SET status='committed',receipt=?,revision=? WHERE operation=? AND status='prepared' AND evidence=?");
                update.addBindValue(item.receipt);update.addBindValue(item.revision);update.addBindValue(item.operation);
                update.addBindValue(json(item.evidence));
                if(!update.exec() || update.numRowsAffected()!=1)return fail("classification_proposal_conflict");
                detail::FileState after;edit.action=Action::Inspect;result=index.hostMetadataEdit(edit);
                if(result.phase!=Phase::Published || !files.state(physical(companion),&after) || after.stamp!=state.stamp ||
                   after.identity!=state.identity)return fail("classification_proposal_conflict");
                if(!db.commit())return fail("journal_transaction_failed");committed=true;item.status="committed";
            }
            if(!hex(item.revision) || !hex(item.receipt) || item.receipt!=hostClassificationReceipt(item,request,candidate))
                return fail("classification_proposal_conflict");
            const auto stored=journal().revision(item.revision),object=stored.value("object").toObject();
            if(stored.value("authority")!=id || stored.value("namespace")!=drive->identifier() ||
               object.value("path")!=path+".iisacc.json" || object.value("hash")!=digest(candidate) ||
               object.value("size")!=QString::number(candidate.size()) ||
               !stored.value("parents").toArray().contains(request.value("documentRevision")))
                return fail("classification_proposal_conflict");
            edit.action=Action::Complete;edit.receipt=item.receipt.toStdString();result=index.hostMetadataEdit(edit);
            if(result.phase!=Phase::Completed || result.expected!=edit.expected || result.document!=edit.document || result.receipt!=edit.receipt)
                return fail("classification_proposal_conflict");
            if(item.status!="completed") {
                QSqlQuery update(db);update.prepare("UPDATE sync_classification_host_edits SET status='completed' WHERE operation=? AND status='committed' AND evidence=? AND receipt=? AND revision=?");
                update.addBindValue(item.operation);update.addBindValue(json(item.evidence));update.addBindValue(item.receipt);update.addBindValue(item.revision);
                if(!update.exec() || update.numRowsAffected()!=1)return fail("classification_proposal_conflict");
            }
            return true;
        } catch(...) {return fail("classification_proposal_unavailable");}
    }
    QJsonObject hostClassificationProposal(const QJsonObject &request) {
        QByteArray candidate;QString context;if(!validateHostClassificationRequest(request,&candidate,&context))return failed();
        std::optional<ClassificationPublication> publishing;
        const auto operation=request.value("operation").toString();HostClassificationEdit item;bool found=false;
        if(!hostClassificationRow(operation,&item,&found))return failed();
        if(found) {
            if(item.evidence.value("request").toObject()!=request || item.evidence.value("context")!=context)
                return failed("classification_proposal_conflict");
        } else {
            if(!classificationReady(".iisacc.json"))return failed();
            QJsonObject asset,document;if(!hostClassificationBaseMatches(request,&asset,&document))return failed();
            const auto path=request.value("path").toString(),native=physical(path),companion=path+".iisacc.json";
            QString assetStamp,documentStamp;const auto localAsset=entry(path,&assetStamp),localDocument=entry(companion,&documentStamp);
            detail::FileState assetState,documentState;
            if(localAsset.value("version")!=asset.value("version") || localDocument.value("version")!=document.value("version") ||
               !files.state(native,&assetState) || !files.state(physical(companion),&documentState) || assetState.kind!="file" ||
               documentState.kind!="file" || assetState.stamp!=assetStamp || documentState.stamp!=documentStamp ||
               assetState.size!=asset.value("size").toString().toLongLong() || documentState.size!=document.value("size").toString().toLongLong())
                return failed("classification_proposal_stale");
            const auto expected=files.read(physical(companion),0,documentState.size,documentState.stamp);
            if(!files.error.isEmpty() || digest(expected)!=document.value("hash").toString())return failed("classification_proposal_stale");
            try {
                iiFileProvider::DirectoryMetadataIndex index(std::filesystem::path(files.root.toStdU16String()),
                                                            iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
                publishing.emplace(files.root,native);
                const auto original=index.read(native.toUtf8().toStdString());const auto state=index.inspectAsset(native.toUtf8().toStdString());
                if(!original || QByteArray::fromStdString(*original)!=expected || assetState.catalogIdentity().isEmpty() ||
                   state.identity!=assetState.catalogIdentity().toStdString() ||
                   state.size!=std::uint64_t(assetState.size))return failed("classification_proposal_stale");
                try {iiFileProvider::DirectoryMetadataIndex::validateHostMetadataEdit(native.toUtf8().toStdString(),*original,candidate.toStdString());}
                catch(...) {return failed("invalid_classification_proposal");}
                item.operation=operation;item.status="prepared";
                item.evidence={{"request",request},{"expected",QString::fromUtf8(expected)},{"context",context},
                    {"identity",QString::fromStdString(state.identity)},{"version",QString::fromStdString(state.contentVersion)},
                    {"size",QString::number(qulonglong(state.size))}};
            } catch(...) {return failed("classification_proposal_unavailable");}
#ifdef Q_OS_WIN
            if(!classificationExchangeAvailable(files.root))return failed("classification_edit_unsupported");
#endif
            QSqlQuery insert(db);insert.prepare("INSERT INTO sync_classification_host_edits(operation,evidence,status,receipt,revision) VALUES(?,?,'prepared','','')");
            insert.addBindValue(operation);insert.addBindValue(json(item.evidence));
            if(!insert.exec())return failed("classification_proposal_conflict");
        }
        if(!resumeHostClassificationEdit(item))return failed();
        if(!hostClassificationRow(operation,&item,&found) || !found || item.status!="completed")return failed("classification_proposal_conflict");
        return {{"ok",true},{"operation",operation},{"documentRevision",item.revision},{"receipt",item.receipt}};
    }
    bool recoverHostClassificationEdits() {
        QSqlQuery probe(db);if(!probe.exec("SELECT 1 FROM sync_classification_host_edits WHERE status!='completed' LIMIT 1"))return fail(probe.lastError().text());
        const bool pending=probe.next();probe.finish();if(!pending)return true;
        auto operation=lock(2000);if(!operation)return false;
        for(;;) {
            QSqlQuery q(db);if(!q.exec("SELECT operation,evidence,status,receipt,revision FROM sync_classification_host_edits WHERE status!='completed' ORDER BY operation LIMIT 1"))return fail(q.lastError().text());
            if(!q.next())return true;
            HostClassificationEdit item{q.value(0).toString(),q.value(2).toString(),q.value(3).toString(),q.value(4).toString(),
                QJsonDocument::fromJson(q.value(1).toByteArray()).object()};
            q.finish();if(!resumeHostClassificationEdit(item))return false;
        }
    }
    bool save(QJsonObject e, const QString &stamp) {
        const auto input = e; e = versioned(e); const auto previous = entry(e.value("path").toString());
        if (!sql("SAVEPOINT namespace_write")) return false;
        auto abort = [&] { sql("ROLLBACK TO namespace_write"); sql("RELEASE namespace_write"); return false; };
        auto ledger = journal();
        if (meta("host").isEmpty()) {
            e = ledger.commit(e, proposal, proposalBase);
            if (e.isEmpty()) { fail(ledger.error); return abort(); }
        } else if (input.contains("revision")) {
            for (const auto *key : {"namespace", "authority", "revision", "sequence"}) e.insert(key, input.value(key));
        } else {
            // Retain the original confirmed base through repeated offline edits.
            const auto base = input.contains("baseRevision") ? input.value("baseRevision")
                : previous.contains("baseRevision") ? previous.value("baseRevision")
                : previous.contains("revision") ? previous.value("revision")
                : ledger.object(e.value("path").toString()).value("revision");
            e.insert("baseRevision", base.toString());
        }
        qint64 seq = previous.value("sequence").toString().toLongLong();
        if (previous.value("version") != e.value("version")) {
            seq = meta("sequence").toLongLong() + 1;
            if (seq > MaxCounter || !setMeta("sequence", QString::number(seq))) { fail("journal_sequence_limit"); return abort(); }
        }
        QSqlQuery q(db); q.prepare("INSERT INTO entries(path,data,stamp,sequence) VALUES(?,?,?,?) ON CONFLICT(path) DO UPDATE SET data=excluded.data,stamp=excluded.stamp,sequence=excluded.sequence");
        q.addBindValue(e.value("path").toString()); q.addBindValue(json(e)); q.addBindValue(stamp.isNull() ? QString("") : stamp); q.addBindValue(seq);
        if (!q.exec()) { fail(q.lastError().text()); return abort(); }
        if (stamp != "remote" && e.value("kind") == "file" && e.contains("revision")
            && !ledger.locate(e.value("version").toString(), {{"provider", "local"}, {"kind", "local"}, {"key", physical(e.value("path").toString())}})) {
            fail(ledger.error); return abort();
        }
        return sql("RELEASE namespace_write");
    }
    bool observed(const QString &path, const detail::FileState &state, const QString &verifiedHash = {}) {
        if (!classificationReady(path)) return false;
        QString oldStamp; const auto old = entry(path, &oldStamp);
        if (!error.isEmpty()) return false;
        // A catalog entry without a local payload is not a user deletion.
        if (oldStamp == "remote" && state.kind == "deleted") return true;
        if (old.isEmpty() && state.kind == "deleted") return true;
        if (old.value("kind").toString() == state.kind && oldStamp == state.stamp) return true;
        const auto hash = state.kind == "file" ? (verifiedHash.isEmpty() ? files.hash(physical(path), state.stamp) : verifiedHash) : QString("");
        if (state.kind == "file" && hash.isEmpty()) return fail(files.error);
        if (state.kind == "file") {
            detail::FileState after;
            if (!files.state(physical(path), &after) || after.kind != "file" || after.stamp != state.stamp || after.identity != state.identity)
                return fail(files.error.isEmpty() ? QStringLiteral("file_changed") : files.error);
        }
        QJsonObject e{{"path", path}, {"kind", state.kind}, {"size", QString::number(state.size)}, {"hash", hash}, {"clock", old.value("clock").toObject()}};
        if (contentEqual(e, old)) {
            if (!sql("SAVEPOINT host_materialization_observation")) return false;
            if (!save(old, state.stamp) || (state.kind == "file" && !refreshHostMaterialization(path, old, oldStamp, state))) {
                sql("ROLLBACK TO host_materialization_observation"); sql("RELEASE host_materialization_observation"); return false;
            }
            return sql("RELEASE host_materialization_observation");
        }
        auto clock = e.value("clock").toObject();
        const auto counter = qMax(meta("counter").toLongLong(), clock.value(id).toString().toLongLong()) + 1;
        if (counter > MaxCounter || clock.size() > 63 && !clock.contains(id) || !setMeta("counter", QString::number(counter))) return fail("replica_clock_limit");
        clock.insert(id, QString::number(counter)); e.insert("clock", clock); return save(e, state.stamp);
    }
    // The provider's durable host intent is independent of this SQLite
    // journal. Call under the operation lock whenever the result can be
    // committed or served; a missing index is not itself an error.
    bool classificationReady(const QString &path) {
        constexpr auto suffix = ".iisacc.json";
        if (!path.endsWith(suffix, Qt::CaseInsensitive)) return true;
        try {
            const auto root = std::filesystem::path(files.root.toStdU16String());
            if (iiFileProvider::DirectoryMetadataIndex::hostMetadataEditsPending(root))
                return fail("classification_edit_pending");
        } catch (...) { return fail("classification_edit_unavailable"); }
        QSqlQuery pending(db);
        if(!pending.exec("SELECT 1 FROM sync_classification_host_edits WHERE status!='completed' LIMIT 1"))
            return fail("classification_edit_unavailable");
        if(pending.next())return fail("classification_edit_pending");
        return true;
    }
    bool refresh(const QString &path) {
        detail::FileState state;
        if (!classificationReady(path)) return false;
        if (!files.exactPath(physical(path)) || !files.state(physical(path), &state)) return fail(files.error);
        return observed(path, state);
    }
    QString transfer(const QString &peer, const QJsonObject &e) const {
        return ".society-sync/transfers/" + digest(peer.toUtf8() + '\n' + e.value("version").toString().toUtf8()) + ".part";
    }
    bool protectTransfer(const QString &part) {
        if (transferLeases.contains(part)) return true;
        try {
            auto lease = std::make_shared<iiFileProvider::TemporaryLease>(
                std::filesystem::path(iiFileProvider::Directory(files.root).filePath(".society-sync/transfers").toStdU16String()),
                iiFileProvider::TemporaryLease::Mode::Shared);
            if (!lease->locked()) return fail("temporary_area_unavailable");
            transferLeases.insert(part, std::move(lease));
        } catch (...) { return fail("temporary_area_unavailable"); }
        return true;
    }
    QJsonObject failed(const QString &message = {}) { return {{"ok", false}, {"error", message.isEmpty() ? error : message}}; }
    QJsonObject result() { return {{"ok", true}, {"complete", true}}; }
    // A delayed receipt for our own upload is not an instruction to install
    // an old document over a newer working copy. Recognize only a host
    // revision of this exact one-replica proposal, never another author's
    // change, a competing base, a tombstone or a generic classification edit.
    bool earlierClassificationReceipt(const QJsonObject &working,const QJsonObject &confirmed) const {
        const auto path=working.value("path").toString();
        if(!path.endsWith(".iisacc.json",Qt::CaseInsensitive) || working.value("kind")!="file" ||
           confirmed.value("kind")!="file" || confirmed.value("path")!=path || contentEqual(working,confirmed) ||
           !working.contains("baseRevision") || working.contains("revision") || meta("host").isEmpty())return false;
        const auto revision=confirmed.value("revision").toString(),base=working.value("baseRevision").toString();
        const auto local=working.value("clock").toObject(),previous=confirmed.value("clock").toObject();
        if(revision.isEmpty() || (!base.isEmpty() && base!=revision) || local.size()!=1 || previous.size()!=1 ||
           !local.contains(id) || !previous.contains(id) || compare(local,previous)!=1)return false;
        const auto ledger=journal();
        return ledger.contains(confirmed) && ledger.object(path).value("revision")==revision &&
               ledger.revision(revision).value("proposal")==confirmed.value("version");
    }
    // On first pass determine whether bytes are required. On commit apply the
    // same decision against a freshly observed destination, preserving conflicts.
    QJsonObject merge(const QString &peer,const QJsonObject &incoming,bool commit,const QJsonObject &classification,
                      std::unique_ptr<iiFileProvider::LockFile> &operation) {
        const auto path = incoming.value("path").toString();
        if (!refresh(path)) return failed();
        QString localStamp; auto local = entry(path, &localStamp);
        const bool absentPayload = localStamp == "remote";
        const auto a = incoming.value("clock").toObject(), b = local.value("clock").toObject();
        const bool mirror = !meta("host").isEmpty();
        const bool proposed = !mirror && incoming.contains("baseRevision");
        if (mirror && (peer != meta("host") || !journal().contains(incoming))) return failed("host_revision_required");
        // A generic tombstone carries no atomic transition for an existing
        // replica classification, its pending edits, and the original file.
        // Until that coordinated deletion exists, keep the entire local pair
        // intact rather than leaving an orphaned binding or losing a draft.
        if(mirror && incoming.value("kind")=="deleted" && !path.endsWith(".iisacc.json",Qt::CaseInsensitive)) {
            try {
                if(iiFileProvider::DirectoryMetadataIndex::replicaBindingPresentAt(
                    std::filesystem::path(files.root.toStdU16String()),physical(path).toUtf8().toStdString()))
                    return failed("classification_delete_requires_authority");
            } catch(...) {return failed("classification_binding_unavailable");}
        }
        // Generic transfer binds only the companion's revision. Neither a
        // proposal nor a committed download establishes a crash-recoverable
        // transition for the original and its local ownership binding.
        // Preserve both versions until the dedicated authority path handles it.
        const bool classificationChange=path.endsWith(".iisacc.json",Qt::CaseInsensitive) && !local.isEmpty() && !contentEqual(incoming,local);
        const bool coordinated=classificationChange && mirror && incoming.value("kind")=="file" && local.value("kind")=="file" &&
            local.contains("revision") && !classification.isEmpty();
        if(classificationChange && mirror && !absentPayload && earlierClassificationReceipt(local,incoming)) {
            if(local.value("baseRevision")==incoming.value("revision"))return result();
            local.insert("baseRevision",incoming.value("revision"));
            return save(local,localStamp) ? result() : failed();
        }
        if(classificationChange && !coordinated)return failed("classification_edit_requires_authority");
#ifdef Q_OS_WIN
        if(coordinated && !classificationExchangeAvailable(files.root))return failed("classification_edit_unsupported");
#endif
        if (mirror && !local.contains("revision") && compare(b, a) == 1) {
            // The user edited again while the host acknowledged an earlier
            // proposal. Keep the newer working edit and advance only its base.
            local.insert("baseRevision", incoming.value("revision"));
            QString stamp; entry(path, &stamp);
            return save(local, stamp) ? result() : failed();
        }
        const auto confirmed = journal().object(path);
        const auto relation = mirror ? (local.value("version") == incoming.value("version") && !absentPayload ? 0 : 1)
            : proposed ? (local.value("version") == incoming.value("version") ? 0
                : incoming.value("baseRevision").toString() == confirmed.value("revision").toString() ? 1 : 2)
            : local.isEmpty() ? 1 : compare(a, b);
        if (relation == 0 && !contentEqual(incoming, local)) return failed("inconsistent_version_clock");
        if (relation <= 0) {
            if (mirror) { QString stamp; entry(path, &stamp); if (!save(incoming, stamp)) return failed(); }
            return result();
        }
        auto clock = mirror ? a : joined(a, b); if (clock.size() > 64) return failed("replica_clock_limit");
        const bool same = !absentPayload && contentEqual(incoming, local);
        // A nonempty local directory must never be replaced by a file/deletion.
        bool retainDirectory = false;
        if (local.value("kind") == "directory" && incoming.value("kind") != "directory") {
            bool ok; const auto children = files.list(physical(path), &ok);
            if (!ok) return failed(files.error);
            // The stable provider lease inode is not user content. Removal
            // still validates its ownership and acquires its exclusive lock;
            // a live writer therefore prevents detaching the directory.
            retainDirectory = std::any_of(children.begin(),children.end(),[](const auto& name) {
                return name != ".iisacc-temporary.lock";
            });
        }
        if (mirror && retainDirectory && !same) {
            // Unsynchronized children cannot be destroyed to materialize a
            // parent. Submit the directory against this host revision first;
            // the authority preserves a replaced file as a conflict copy.
            for (const auto *key : {"namespace", "authority", "revision", "sequence"}) local.remove(key);
            local.insert("baseRevision", incoming.value("revision")); local.insert("clock", joined(a, b));
            QString stamp; entry(path, &stamp);
            return save(local, stamp) ? result() : failed();
        }
        // A mirror materializes only its host's choice. On the host, a stale
        // proposal cannot replace a newer committed object, regardless of clocks.
        const bool pending = mirror && !local.isEmpty() && !local.contains("revision");
        const bool structural = (incoming.value("kind") == "directory" && local.value("kind") == "file")
            || (incoming.value("kind") == "file" && local.value("kind") == "directory");
        const bool concurrent = relation == 2 || retainDirectory || pending || structural;
        const bool incomingWins = !retainDirectory && (mirror || relation == 1 || same || incoming.value("kind") == "directory" || (!proposed && (rank(incoming) > rank(local)
            || (rank(incoming) == rank(local) && incoming.value("hash").toString() > local.value("hash").toString()))));
        auto winner = incomingWins ? incoming : local;
        const auto loser = incomingWins ? local : incoming;
        const bool conflict = concurrent && !same && loser.value("kind") == "file" && !(incomingWins && absentPayload);
        const bool bytesNeeded = incoming.value("kind") == "file" && !same && (incomingWins || conflict);
        const auto part = transfer(peer, incoming);
        if (bytesNeeded && !commit) {
            detail::FileState partial;
            if (!files.state(part, &partial)) return failed(files.error);
            if (partial.kind == "deleted" && !files.append(part, 0, {})) return failed(files.error);
            if (partial.size > incoming.value("size").toString().toLongLong()) return failed("invalid_partial_transfer");
            return {{"ok", true}, {"complete", false}, {"offset", QString::number(partial.size)}};
        }
        QString verifiedPartStamp;
        if (bytesNeeded) {
            detail::FileState partial;
            if (!files.state(part, &partial) || partial.kind != "file" || partial.size != incoming.value("size").toString().toLongLong())
                return failed("incomplete_or_corrupt_transfer");
            const auto hash = files.hash(part, partial.stamp);
            if (hash.isEmpty()) return failed(files.error);
            if (hash != incoming.value("hash").toString()) {
                // Keep the destination intact and let the next attempt start
                // again, instead of endlessly resuming a corrupt complete part.
                if (!files.remove(part)) return failed(files.error);
                return failed("incomplete_or_corrupt_transfer");
            }
            verifiedPartStamp = partial.stamp;
        }
        if(coordinated) {
            const auto assetPath=path.left(path.size()-qsizetype(sizeof(".iisacc.json")-1));
            QJsonObject asset,document;
            if(!bytesNeeded || !classificationEvidence(peer,classification,&asset,&document) ||
               classification.value("path")!=assetPath || document!=incoming ||
               !classificationOriginalMatches(peer,asset) || !classificationOldDocumentMatches(peer,assetPath))
                return failed("classification_binding_unavailable");
            try {
                if(!iiFileProvider::DirectoryMetadataIndex::replicaBindingPresentAt(
                    std::filesystem::path(files.root.toStdU16String()),physical(assetPath).toUtf8().toStdString()))
                    return failed("classification_binding_unavailable");
            } catch(...) {return failed("classification_binding_unavailable");}
            const auto candidate=files.read(part,0,incoming.value("size").toString().toLongLong(),verifiedPartStamp);
            if(!files.error.isEmpty() || candidate.size()!=incoming.value("size").toString().toLongLong() ||
               digest(candidate)!=incoming.value("hash").toString())return failed("incomplete_or_corrupt_transfer");
            ClassificationRebind pending{assetPath,peer,classificationOperation(peer,classification),incoming,classification,candidate};
            if(!rememberClassificationRebind(pending) || !resumeClassificationRebind(pending,operation))return failed();
            return {{"ok",true},{"complete",true},{"classificationRebound",true}};
        }
        if (conflict) {
            detail::FileState losingBefore;
            if (incomingWins && (!files.state(physical(path), &losingBefore) || losingBefore.kind != "file"
                || losingBefore.stamp != localStamp)) return failed("publication_target_changed");
            auto copy = loser; copy.insert("path", conflictPath(loser)); copy.insert("clock", clock);
            for (const auto *key : {"namespace", "authority", "revision", "sequence"}) copy.remove(key);
            copy.insert("baseRevision", "");
            const auto target = physical(copy.value("path").toString()); if (target.isEmpty()) return failed("conflict_path_too_long");
            detail::FileState existing; if (!files.state(target, &existing)) return failed(files.error);
            if (existing.kind != "deleted") {
                if (existing.kind != "file" || files.hash(target, existing.stamp) != loser.value("hash").toString()) return failed("conflict_name_collision");
            } else {
                detail::FileState missing; missing.kind = "deleted";
                if (!(incomingWins ? files.preserve(physical(path), target)
                                   : files.install(part, target, verifiedPartStamp, nullptr, &missing))) return failed(files.error);
            }
            if (!files.state(target, &existing) || existing.kind != "file"
                || files.hash(target, existing.stamp) != loser.value("hash").toString()) return failed("conflict_file_changed");
            if (incomingWins) {
                // Preserving a same-volume conflict uses a hard link, which
                // changes the source ctime. Accept the new stamp only after
                // confirming the same inode and original verified contents.
                detail::FileState after, confirmed;
                if (!files.state(physical(path), &after) || after.kind != "file" || after.identity != losingBefore.identity
                    || files.hash(physical(path), after.stamp) != loser.value("hash").toString()
                    || !files.state(physical(path), &confirmed) || confirmed.identity != after.identity || confirmed.stamp != after.stamp)
                    return failed("publication_target_changed");
                localStamp = after.stamp;
            }
            if (!save(copy, existing.stamp)) return failed(files.error);
        }
        const auto target = physical(path);
        bool installedFromHost = false, installedHostPayload = false;
        detail::FileState verifiedInstallation;
        if (incomingWins && !same) {
            const auto kind = winner.value("kind").toString();
            detail::FileState observedTarget;
            if (local.value("kind") == "file" && !absentPayload) {
                observedTarget.kind = "file"; observedTarget.stamp = localStamp;
                observedTarget.contentHash = local.value("hash").toString();
                if (!hex(observedTarget.contentHash)) return failed("local_payload_hash_unavailable");
            } else if (local.value("kind") == "directory") {
                observedTarget.kind = "directory"; observedTarget.stamp = localStamp;
            } else observedTarget.kind = "deleted";
            if (kind == "file") {
                if (local.value("kind") == "directory" && !files.remove(target, &observedTarget)) return failed(files.error);
                auto expected = observedTarget;
                if (expected.kind == "directory") expected = detail::FileState{QStringLiteral("deleted")};
                if (!files.install(part, target, verifiedPartStamp, mirror ? &verifiedInstallation : nullptr, &expected)) return failed(files.error);
                installedHostPayload = mirror; installedFromHost = mirror && verifiedInstallation.kind == "file" && !verifiedInstallation.identity.isEmpty();
            } else if (kind == "directory") {
                if (local.value("kind") == "file" && !files.remove(target, &observedTarget)) return failed(files.error);
                if (!files.mkdir(target)) return failed(files.error);
            } else if (!files.remove(target, &observedTarget)) return failed(files.error);
        }
        winner.insert("clock", clock);
        detail::FileState state; if (!files.state(target, &state)) return failed(files.error);
        if (incomingWins && !same && ((winner.value("kind") == "deleted" && state.kind != "deleted")
            || (winner.value("kind") == "directory" && state.kind != "directory")))
            return failed("publication_target_changed");
        if (installedFromHost && (state.stamp != verifiedInstallation.stamp || state.identity != verifiedInstallation.identity)) return failed("installed_file_changed");
        if (installedHostPayload && !installedFromHost) {
            // Cross-volume copies can be materialized but cannot yet prove the
            // original pinned identity. Rehash them and do not create an owner
            // binding until a verified cross-volume publication is available.
            const auto currentHash = files.hash(target, state.stamp);
            if (currentHash.isEmpty() || currentHash != incoming.value("hash").toString())
                return failed(files.error.isEmpty() ? QStringLiteral("installed_file_changed") : files.error);
        }
        if (installedFromHost) {
            if (!sql("SAVEPOINT host_materialization")) return failed();
            if (!save(winner, state.stamp) || !recordHostMaterialization(peer, winner, verifiedInstallation)) {
                sql("ROLLBACK TO host_materialization"); sql("RELEASE host_materialization"); return failed();
            }
            if (!sql("RELEASE host_materialization")) return failed();
        } else if (!save(winner, state.stamp)) return failed();
        return result();
    }
};

Replica::Replica() : d(std::make_unique<Private>()) {}
Replica::~Replica() { close(); }
void Replica::close() {
    d->publishedDataVersion = d->publishedChanges = -1;
    d->manifests.clear(); d->transferLeases.clear(); d->drive.reset();
    d->db.close(); d->db = {};
    if (!d->connection.isEmpty()) QSqlDatabase::removeDatabase(d->connection);
    d->connection.clear(); d->scope.clear(); d->id.clear(); d->journalIdentity.clear();
}
QString Replica::errorString() const { return d->error; }
bool Replica::isOpen() const { return d->db.isOpen() && !d->scope.isEmpty() && !d->id.isEmpty(); }
QString Replica::containerId() const { return d->drive ? d->drive->identifier() : QString(); }
QString Replica::replicaId() const { return d->id; }
QString Replica::accountScope() const { return d->scope; }
quint64 Replica::callbackFailureCount() const noexcept { return d->callbackFailures->load(std::memory_order_relaxed); }
void Replica::setCancellation(std::function<bool()> cancelled) {
    if (!cancelled) { d->files.cancelled = {}; return; }
    // A broken cancellation predicate cannot grant permission to continue.
    d->files.cancelled = [failures=d->callbackFailures, check=std::move(cancelled)]() noexcept {
        try { return check(); }
        catch (...) { failures->fetch_add(1, std::memory_order_relaxed); return true; }
    };
}
void Replica::setVerificationStopToken(std::stop_token cancellation) { d->verificationCancellation = cancellation; }
void Replica::setVerificationProgress(std::function<void(const QString &, qint64, qint64)> progress) {
    if (!progress) { d->files.hashProgress = {}; return; }
    d->files.hashProgress = [failures=d->callbackFailures, report=std::move(progress)](
            const QString &path, qint64 done, qint64 total) noexcept {
        try { report(path, done, total); }
        catch (...) { failures->fetch_add(1, std::memory_order_relaxed); }
    };
}
bool Replica::open(const QString &container, const QString &accountScope) {
    close(); d->error.clear();
    if (!hex(accountScope)) return d->fail("invalid_account_scope");
    const auto filesystem = QStorageInfo(container).fileSystemType().toLower();
#if defined(Q_OS_DARWIN)
    // On Apple platforms Qt leaves the type empty if its filesystem query
    // fails. An unknown volume cannot establish the local-only journal
    // precondition, so reject it before opening or creating any sync state.
    if (filesystem.isEmpty()) return d->fail("sync_requires_device_local_storage");
#endif
    for (const auto *type : {"nfs", "smb", "cifs", "afp", "sshfs", "webdav", "9p"})
        if (filesystem.contains(type)) return d->fail("sync_requires_device_local_storage");
    d->drive = iiSocietyContainer::SocietyDrive::open(container, &d->error);
    if (!d->drive || !d->files.open(d->drive->rootPath())) return d->fail(d->error.isEmpty() ? d->files.error : d->error);
    if (!d->files.mkdir(".society-sync/transfers") || !d->files.mkdir(".society-sync/recovery")) return d->fail(d->files.error);
    const auto state = iiFileProvider::Directory(d->files.root).filePath(".society-sync");
    for (const auto *name : {"journal.sqlite", "journal.sqlite-wal", "journal.sqlite-shm", "journal.sqlite-journal", "operation.lock"}) {
        const QFileInfo file(iiFileProvider::Directory(state).filePath(name));
        if (file.isSymLink() || file.isJunction()) return d->fail("sync_state_redirected");
    }
    iiFileProvider::LockFile lock(iiFileProvider::Directory(state).filePath("operation.lock")); lock.setStaleLockTime(0);
    if (!lock.tryLock(2000)) return d->fail("sync_store_busy");
    if (d->files.cancelled && d->files.cancelled()) return d->fail("cancelled");
    // Registered connections must be released after all local queries and
    // transaction guards, including failures late in adoption or recovery.
    bool opened = false;
    const auto cleanup = qScopeGuard([&] { if (!opened) close(); });
    d->connection = "society-sync-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    d->db = QSqlDatabase::addDatabase("QSQLITE", d->connection); d->db.setDatabaseName(iiFileProvider::Directory(state).filePath("journal.sqlite"));
    d->db.setConnectOptions("QSQLITE_BUSY_TIMEOUT=1000");
    if (!iiFileProvider::File::prepareDatabase(d->db.databaseName())) return d->fail("state_creation_failed");
    detail::FileState journal;
    if (!d->files.state(".society-sync/journal.sqlite", &journal) || journal.kind != "file" || journal.identity.isEmpty())
        return d->fail("sync_journal_unavailable_or_replaced");
    d->journalIdentity = journal.identity;
    if (!d->db.open()) return d->fail(d->db.lastError().text());
    if (!d->journalIntact() || !d->sql("PRAGMA mmap_size=0")) return false;
    if (!iiFileProvider::FileDevice::setPermissions(d->db.databaseName(), iiFileProvider::FileDevice::ReadOwner | iiFileProvider::FileDevice::WriteOwner)) return d->fail("state_permissions_failed");
    int schema = -1;
    { QSqlQuery q(d->db); if (q.exec("PRAGMA user_version") && q.next()) schema = q.value(0).toInt(); }
    if (schema < 0 || schema > 3) return d->fail("unsupported_journal_schema");
    if (!d->configureJournal()) return false;
    if (!d->db.transaction()) return d->fail("journal_transaction_failed");
    bool initialized=false;
    const auto rollback=qScopeGuard([&]{if(!initialized)d->db.rollback();});
    if (schema == 0) {
        const QStringList statements{
            "CREATE TABLE metadata(key TEXT PRIMARY KEY,value TEXT NOT NULL)",
            "CREATE TABLE entries(path TEXT PRIMARY KEY,data BLOB NOT NULL,stamp TEXT NOT NULL,sequence INTEGER NOT NULL)",
            "CREATE INDEX entry_sequence ON entries(sequence)",
            "CREATE TABLE peers(peer TEXT PRIMARY KEY,replica TEXT NOT NULL,container TEXT NOT NULL,pulled INTEGER NOT NULL,pushed INTEGER NOT NULL)",
            "CREATE TABLE detach(path TEXT PRIMARY KEY,target TEXT NOT NULL)",
            "PRAGMA user_version=3"};
        for (const auto &s : statements) if (!d->sql(s)) return false;
        if (!d->setMeta("scope", accountScope) || !d->setMeta("container", containerId())
            || !d->setMeta("replica", QUuid::createUuid().toString(QUuid::WithoutBraces)) || !d->setMeta("sequence", "0") || !d->setMeta("counter", "0")) {
            return d->fail("journal_initialization_failed");
        }
        schema=3;
    }
    if (schema < 2 && (!d->sql("CREATE TABLE IF NOT EXISTS detach(path TEXT PRIMARY KEY,target TEXT NOT NULL)")
        || !d->sql("PRAGMA user_version=2"))) return false;
    if (!d->journal().initialize()) return d->fail("namespace_initialization_failed");
    if (!d->sql("CREATE TABLE IF NOT EXISTS sync_snapshots(peer TEXT PRIMARY KEY,data BLOB NOT NULL)")) return false;
    if (!d->sql("CREATE TABLE IF NOT EXISTS sync_host_materializations(path TEXT NOT NULL,scope TEXT NOT NULL,peer TEXT NOT NULL,"
                "container TEXT NOT NULL,authority TEXT NOT NULL,revision TEXT NOT NULL,stamp TEXT NOT NULL,identity TEXT NOT NULL,"
                "PRIMARY KEY(path,scope,peer,container,authority)) WITHOUT ROWID")) return false;
    if (!d->sql("CREATE TABLE IF NOT EXISTS sync_classification_rebinds(path TEXT PRIMARY KEY,peer TEXT NOT NULL,entry BLOB NOT NULL,"
                "proof BLOB NOT NULL,document BLOB NOT NULL,operation TEXT NOT NULL)")) return false;
    if (!d->sql("CREATE TABLE IF NOT EXISTS sync_classification_host_edits(operation TEXT PRIMARY KEY,evidence BLOB NOT NULL,"
                "status TEXT NOT NULL,receipt TEXT NOT NULL,revision TEXT NOT NULL)")) return false;
    if (!d->sql("CREATE INDEX IF NOT EXISTS sync_classification_host_pending ON sync_classification_host_edits(status) WHERE status!='completed'")) return false;
    {
        QSqlQuery q(d->db);
        if (!q.exec("PRAGMA table_info(sync_host_materializations)")) return d->fail(q.lastError().text());
        bool hasIdentity = false;
        while (q.next()) if (q.value(1).toString() == "identity") hasIdentity = true;
        q.finish();
        if (!hasIdentity && !d->sql("ALTER TABLE sync_host_materializations ADD COLUMN identity TEXT NOT NULL DEFAULT ''")) return false;
    }
    if (!d->db.commit()) return d->fail("journal_initialization_commit_failed");
    initialized=true;
    if (d->meta("scope") != accountScope
        || (d->meta("container") != containerId()
            && !(d->meta("adoption") == "detaching" && d->meta("target") == containerId()))) {
        return d->fail("container_account_binding_mismatch");
    }
    d->scope = accountScope;
    if (!d->files.recoverPendingInstallations()) return d->fail(d->files.error);
    if (!d->resumeAdoption()) return false;
    d->scope = accountScope; d->id = d->meta("replica");
    if (QUuid(d->id).isNull()) return d->fail("invalid_replica_identity");
    if (schema < 3) {
        if (!d->db.transaction()) return d->fail("journal_transaction_failed");
        bool ok = true;
        if (d->meta("host").isEmpty()) {
            QList<QPair<QJsonObject, QString>> baseline; QSqlQuery q(d->db);
            if (!q.exec("SELECT data,stamp FROM entries ORDER BY sequence")) ok = false;
            while (ok && q.next()) baseline.append({QJsonDocument::fromJson(q.value(0).toByteArray()).object(), q.value(1).toString()});
            q.finish();
            for (const auto &item : baseline) {
                // Old journals may have indexed a now-private provider file.
                // Preserve the row and bytes; do not create a new host revision.
                if (detail::indexControlPath(item.first.value("path").toString())) continue;
                if (!d->save(item.first, item.second)) { ok = false; break; }
            }
        } else {
            // Reconcile the whole canonical snapshot after upgrading a mirror;
            // its existing local edits remain proposals until the host decides.
            ok = d->sql("UPDATE peers SET pulled=0,pushed=0");
        }
        if (!ok || !d->sql("PRAGMA user_version=3") || !d->db.commit()) { d->db.rollback(); return d->fail("namespace_migration_failed"); }
    }
    // Initialization already owns this non-recursive process lock. Recovery
    // acquires its own lease and temporarily releases it during hashing.
    lock.unlock();
    opened = d->recoverHostClassificationEdits() && d->recoverClassificationRebinds();
    return opened;
}
QJsonObject Replica::binding() const { return isOpen() && d->ready() ? d->binding() : QJsonObject(); }
QJsonObject Replica::binding(const QString &containerPath) {
    const auto drive = iiSocietyContainer::SocietyDrive::open(containerPath);
    if (!drive) return {};
    const QFileInfo directory(iiFileProvider::Directory(drive->rootPath()).filePath(".society-sync"));
    const QFileInfo info(iiFileProvider::Directory(directory.filePath()).filePath("mirror.json"));
    if (!directory.isDir() || directory.isSymLink() || directory.isJunction()
        || !info.isFile() || info.isSymLink() || info.isJunction() || info.size() > 8192) return {};
    iiFileProvider::FileDevice input(info.filePath()); if (!input.open(QIODevice::ReadOnly)) return {};
    const auto value = QJsonDocument::fromJson(input.readAll()).object();
    if (value.value("schema") != 1 || value.value("host").toString().isEmpty()
        || value.value("host").toString().size() > 256 || QUuid(value.value("container").toString()).isNull()
        || !hex(value.value("scope").toString()) || !value.value("complete").isBool()) return {};
    return value;
}
bool Replica::bootstrapping() const {
    if (!isOpen() || !d->ready()) return false;
    return !d->meta("host").isEmpty() && d->meta("bootstrapComplete") != "1" && d->error.isEmpty();
}
QString Replica::primaryHost(const QString &containerPath, const QString &scope) {
    const auto drive = iiSocietyContainer::SocietyDrive::open(containerPath);
    if (!drive || !hex(scope)) return {};
    const QFileInfo dir(iiFileProvider::Directory(drive->rootPath()).filePath(".society-sync"));
    const QFileInfo info(iiFileProvider::Directory(dir.filePath()).filePath("primary.json"));
    if (dir.isSymLink() || dir.isJunction() || !info.isFile() || info.isSymLink() || info.size() > 8192) return {};
    iiFileProvider::FileDevice input(info.filePath()); if (!input.open(QIODevice::ReadOnly)) return {};
    const auto value = QJsonDocument::fromJson(input.readAll()).object();
    if (value.value("schema") != 1 || value.value("scope") != scope || value.value("container") != drive->identifier()
        || value.value("host").toString().size() > 128) return {};
    return value.value("host").toString();
}
bool Replica::claimPrimaryHost(const QString &containerPath, const QString &scope, const QString &device) {
    const auto drive = iiSocietyContainer::SocietyDrive::open(containerPath);
    if (!drive || !hex(scope) || device.isEmpty() || device.size() > 128 || !binding(containerPath).isEmpty()) return false;
    const auto existing = primaryHost(containerPath, scope);
    if (!existing.isEmpty()) return existing == device;
    detail::ConfinedFiles files;
    if (!files.open(drive->rootPath()) || !files.mkdir(".society-sync")) return false;
    iiFileProvider::LockFile lock(iiFileProvider::Directory(files.root).filePath(".society-sync/operation.lock")); lock.setStaleLockTime(0);
    if (!lock.tryLock()) return false;
    detail::FileState state; if (!files.state(".society-sync/primary.json", &state)) return false;
    // Recheck after taking the lock; a concurrent claimant may have committed
    // between the optimistic read above and lock acquisition.
    if (state.kind != "deleted") return primaryHost(containerPath, scope) == device;
    const auto data = json({{"schema", 1}, {"scope", scope}, {"container", drive->identifier()}, {"host", device}});
    iiFileProvider::SaveFile output(iiFileProvider::Directory(files.root).filePath(".society-sync/primary.json"));
    return output.open(QIODevice::WriteOnly) && output.setPermissions(iiFileProvider::FileDevice::ReadOwner | iiFileProvider::FileDevice::WriteOwner)
        && output.write(data) == data.size() && output.commit();
}
bool Replica::completeBootstrap() {
    auto lock = d->lock(); if (!lock) return false;
    if (d->meta("adoption") != "pulling" || d->meta("target") != containerId()) return d->fail("mirror_not_initialized");
    if (!iiSocietyContainer::SocietyDrive::completeReplica(d->files.root, containerId(), &d->error)) return false;
    if (!d->setMeta("bootstrapComplete", "1")) return false;
    return d->writeBinding();
}
bool Replica::bindHost(const QString &peer, const QString &replica, const QString &container, bool replaceHost) {
    return bindHost(peer, replica, container, replaceHost, false);
}
bool Replica::bindHost(const QString &peer, const QString &replica, const QString &container, bool replaceHost, bool mergeInitialLocalFiles) {
    auto lock = d->lock(); if (!lock) return false;
    if (!primaryHost(d->files.root, d->scope).isEmpty()) return d->fail("authority_cannot_become_mirror");
    if (peer.isEmpty() || peer.size() > 256 || QUuid(replica).isNull() || replica == replicaId()
        || QUuid(container).isNull() || QUuid(container).toString(QUuid::WithoutBraces) != container) return d->fail("invalid_host_identity");
    if (!replaceHost && !d->meta("host").isEmpty() && d->meta("host") != peer) return d->fail("different_primary_host");
    if (!d->resumeAdoption()) return false;
    if (d->meta("host") == peer && d->meta("target") == container) {
        if (d->meta("hostReplica") != replica) {
            // The same logical host restored its journal. Start its cursors from
            // zero, retaining this replica's durable clocks and offline edits.
            QSqlQuery q(d->db); q.prepare("DELETE FROM peers WHERE peer=?"); q.addBindValue(peer);
            if (!d->db.transaction()) return d->fail("journal_transaction_failed");
            if (!q.exec() || !d->journal().clear() || !d->setMeta("hostReplica", replica) || !d->db.commit()) {
                d->db.rollback(); return d->fail("host_checkpoint_reset_failed");
            }
        }
        return d->writeBinding();
    }
    const auto recovery = ".society-sync/detached/" + containerId() + '-' + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!d->files.mkdir(recovery) || !d->files.preserve(".society-drive.json", recovery + "/manifest.json")) return d->fail(d->files.error);
    if (!d->db.transaction()) return d->fail("journal_transaction_failed");
    bool ok = d->sql("DELETE FROM detach"); qint64 count = 0;
    QSqlQuery detach(d->db);
    ok = ok && detach.prepare("INSERT INTO detach(path,target) VALUES(?,?)");
    // An application-owned logical disk is a bootstrap workspace, not an
    // unrelated selected package. Its pre-Society files remain resident and
    // become ordinary proposals after the authenticated host bootstrap.
    const bool preserveApplicationFiles = d->meta("host").isEmpty()
        && (d->drive->storageKind() == iiSocietyContainer::SocietyDrive::StorageKind::LogicalDisk
            || (replaceHost && mergeInitialLocalFiles));
    for (const auto section : iiSocietyContainer::allStoreSections()) {
        if (preserveApplicationFiles) break;
        const auto native = iiSocietyContainer::storeSectionName(section); bool listed;
        const auto names = d->files.list(native, &listed); if (!listed) { ok = false; break; }
        for (const auto &name : names) {
            if (!ok || ++count > 250000) { ok = false; break; }
            const auto path = native + '/' + name;
            detach.bindValue(0, path); detach.bindValue(1, recovery + '/' + path);
            if (!detach.exec()) { ok = false; break; }
        }
        if (!ok) break;
    }
    detach.finish();
    ok = ok && d->setMeta("host", peer) && d->setMeta("hostReplica", replica) && d->setMeta("target", container)
        && d->setMeta("detached", recovery) && d->setMeta("bootstrapComplete", "0")
        && d->setMeta("initialScan", preserveApplicationFiles ? "pending" : "done") && d->setMeta("adoption", "detaching");
    if (!ok || !d->db.commit()) { d->db.rollback(); return d->fail("mirror_plan_failed"); }
    return d->resumeAdoption();
}
bool Replica::prepareInitialLocalFiles() {
    if (d->meta("initialScan") != "pending") return true;
    // No host snapshot has been requested yet. If scanning or recording the
    // marker fails, the next attempt safely repeats the local-only walk.
    if (!scan()) return false;
    auto lock = d->lock(); if (!lock) return false;
    return d->setMeta("initialScan", "done");
}
namespace {
bool validRecordContents(const QJsonObject &e, bool historical) {
    if (physical(e.value("path").toString(), historical).isEmpty() || e.value("version").toString() != versioned(e).value("version").toString()) return false;
    const auto kind = e.value("kind").toString(); qint64 size;
    if (!number(e.value("size"), &size) || (kind != "file" && kind != "directory" && kind != "deleted")) return false;
    if (kind == "file" ? !hex(e.value("hash").toString()) : size != 0 || !e.value("hash").toString().isEmpty()) return false;
    if (e.contains("baseRevision") && (!e.value("baseRevision").isString()
        || (!e.value("baseRevision").toString().isEmpty() && !hex(e.value("baseRevision").toString())))) return false;
    const auto clock = e.value("clock").toObject(); if (clock.isEmpty() || clock.size() > 64) return false;
    for (auto i = clock.begin(); i != clock.end(); ++i) { qint64 n; if (QUuid(i.key()).isNull() || !number(i.value(), &n) || !n) return false; }
    return json(e).size() <= 16384;
}
}
bool detail::validHistoricalRecord(const QJsonObject &e) { return validRecordContents(e, true); }
bool Replica::validRecord(const QJsonObject &e) { return validRecordContents(e, false); }
bool Replica::scan() {
    if(!d->ready() || !d->recoverHostClassificationEdits())return false;
#ifdef Q_OS_WIN
    const auto rootChain = d->files.pinRoot();
    if (!rootChain) return d->fail(d->files.error);
#endif
    struct Work { QString path; detail::FileState state; QString hash; };
    QList<Work> work, pending;
    // A metadata writer may atomically replace a small document during
    // enumeration. Retry only that document, preserving all identity checks.
    const auto retryDocument = [](const Work &item) {
        return item.state.kind == "file" && item.state.size <= 256 * 1024
            && item.path.endsWith(".iisacc.json", Qt::CaseInsensitive);
    };
    QSet<QString> seen; bool ok = true;
    QHash<QString, QSet<QString>> walkedChildren;
    std::function<void(QString, QString)> visit = [&](const QString &native, const QString &key) {
        bool read; const auto names = d->files.list(native, &read); if (!read) { ok = d->fail(d->files.error); return; }
        for (const auto &name : names) {
            // Presentations include the local file identity and change token.
            // Receivers regenerate them; syncing them would cause a feedback loop.
            // User-edited .iisacc.json classification documents remain replicated.
            if (detail::indexControlName(name) || detail::transientPreview(name)) continue;
            walkedChildren[key].insert(name);
            const auto path = key + '/' + name; detail::FileState state;
            if (physical(path).isEmpty() || seen.size() >= 250000 || !d->files.state(native + '/' + name, &state)) { ok = d->fail("unsupported_or_unavailable_entry"); return; }
            if (state.kind == "deleted") { ok = d->fail("directory_changed_during_scan"); return; }
            seen.insert(path); work.append({path, state, {}});
            if (state.kind == "directory") visit(native + '/' + name, path);
            if (!ok) return;
        }
    };
    for (const auto section : iiSocietyContainer::allStoreSections()) {
        visit(iiSocietyContainer::storeSectionName(section), iiSocietyContainer::storeSectionKey(section)); if (!ok) break;
    }
    if (!ok) return false;
    // Enumerate first, then make directories and small metadata/previews durable
    // before reading a multi-GB model. No database or operation lock spans a hash.
    std::sort(work.begin(), work.end(), [](const Work &a, const Work &b) {
        if (a.state.kind != b.state.kind) return a.state.kind == "directory";
        if (a.state.kind == "directory" && a.path.count('/') != b.path.count('/'))
            return a.path.count('/') < b.path.count('/');
        if (a.state.size != b.state.size) return a.state.size < b.state.size;
        return a.path < b.path;
    });
    QElapsedTimer batch; batch.start();
    const auto flush = [&]() {
        if (pending.isEmpty()) return true;
        auto lock = d->lock(2000); if (!lock) return false;
        if (!d->db.transaction()) return d->fail("journal_transaction_failed");
        for (const auto &item : std::as_const(pending)) {
            if (!d->classificationReady(item.path)) { d->db.rollback(); return false; }
            detail::FileState current;
            if (!d->files.state(physical(item.path), &current)) { d->db.rollback(); return d->fail(d->files.error); }
            bool sameDirectory = false;
            if(current.kind == "directory" && item.state.kind == "directory" && current.stamp != item.state.stamp) {
                bool listed = false;
                const auto names = d->files.list(physical(item.path), &listed);
                QSet<QString> visible;
                for(const auto &name : names)
                    if(!detail::indexControlName(name) && !detail::transientPreview(name)) visible.insert(name);
                sameDirectory = listed && visible == walkedChildren.value(item.path);
            }
            if (current.kind != item.state.kind || (current.stamp != item.state.stamp && !sameDirectory)) {
                if (retryDocument(item) && current.kind == "file" && current.size <= 256 * 1024) {
                    if (!d->observed(item.path, current)) { d->db.rollback(); return false; }
                    continue;
                }
                d->db.rollback(); return d->fail("file_changed_during_scan");
            }
            if (!d->observed(item.path, current, item.hash)) { d->db.rollback(); return false; }
        }
        if (!d->db.commit()) { d->db.rollback(); return d->fail(d->db.lastError().text()); }
        pending.clear(); batch.restart(); return true;
    };
    for (auto &item : work) {
        if (!d->classificationReady(item.path)) return false;
        QString stamp; const auto old = d->entry(item.path, &stamp);
        if (!d->error.isEmpty()) return false;
        if (old.value("kind") == item.state.kind && stamp == item.state.stamp) continue;
        if (item.state.kind == "file") {
            if (item.state.size > 1024 * 1024 && !flush()) return false;
            item.hash = d->files.hash(physical(item.path), item.state.stamp);
            if (item.hash.isEmpty() && retryDocument(item) && d->files.error == "file_changed") {
                if (!d->files.state(physical(item.path), &item.state) || !retryDocument(item))
                    return d->fail("file_changed_during_scan");
                item.hash = d->files.hash(physical(item.path), item.state.stamp);
            }
            if (item.hash.isEmpty()) return d->fail(d->files.error);
        }
        pending.append(item);
        if ((pending.size() >= 64 || batch.elapsed() >= 50 || item.state.size > 1024 * 1024) && !flush()) return false;
    }
    if (!flush()) return false;
    // Absence from the earlier walk is only a candidate deletion. An upload or
    // another local app may have recreated the path while a model was hashing.
    QStringList absent; QSqlQuery q(d->db);
    if (!q.exec("SELECT path,data FROM entries")) return d->fail(q.lastError().text());
    while (q.next()) {
        const auto path = q.value(0).toString();
        // A former receiver could persist a name that this scanner excludes.
        // Absence from the walk is not a deletion; retain its row and bytes.
        if (detail::indexControlPath(path) || detail::transientPreview(path)) continue;
        if (!seen.contains(path) && QJsonDocument::fromJson(q.value(1).toByteArray()).object().value("kind") != "deleted")
            absent.append(path);
    }
    q.finish();
    // Enumeration and an unchanged result need no durable lock-file write.
    // Every mutation still revalidates physical state under the operation lock.
    if(absent.isEmpty())return true;
    auto lock = d->lock(2000); if (!lock) return false;
    if (!d->db.transaction()) return d->fail("journal_transaction_failed");
    for (const auto &path : absent) {
        if (!d->classificationReady(path)) { d->db.rollback(); return false; }
        detail::FileState current;
        if (!d->files.state(physical(path), &current)) { d->db.rollback(); return d->fail(d->files.error); }
        if (current.kind == "deleted" && !d->observed(path, current)) { d->db.rollback(); return false; }
    }
    if (!d->db.commit()) { d->db.rollback(); return d->fail(d->db.lastError().text()); }
    return true;
}
QJsonObject Replica::record(const QString &path) const { return isOpen() && d->journalIntact() ? d->entry(path) : QJsonObject(); }
bool Replica::resident(const QString &path) const {
    return residentOrBindingCandidate(path, {});
}
bool Replica::residentOrBindingCandidate(const QString &path, const QString &peer) const {
    if (!isOpen() || !d->journalIntact()) return false;
    QString stamp; const auto e = d->entry(path, &stamp);
    if (e.value("kind") != "file" || stamp == "remote" || stamp.isEmpty()) return false;
    detail::FileState state;
    if (!d->files.state(physical(path), &state) || state.kind != "file") return false;
    if (state.stamp == stamp) return true;
#ifdef Q_OS_WIN
    // A different process may have stored a preview stream between the
    // asset and companion downloads. Only the original installation can
    // enter full content verification in bindVerifiedClassification().
    qint64 size = 0;
    bool recorded = false;
    return !peer.isEmpty() && peer == d->meta("host") && e.contains("revision")
        && number(e.value("size"), &size) && size == state.size
        && d->hostInstallationRecorded(peer, e, stamp, state.identity, &recorded) && recorded;
#else
    Q_UNUSED(peer);
    return false;
#endif
}
bool Replica::acceptMetadata(const QString &peer, const QJsonObject &incoming) {
    auto lock = d->lock(); if (!lock) return false;
    return acceptMetadataLocked(peer, incoming);
}
bool Replica::acceptMetadataBatch(const QString &peer, const QList<QJsonObject> &incoming) {
    if (incoming.isEmpty() || incoming.size() > MetadataBatchLimit) return d->fail("invalid_metadata_batch");
#ifdef Q_OS_WIN
    const auto rootChain = d->files.pinRoot();
    if (!rootChain) return d->fail(d->files.error);
#endif
    auto operation = d->lock();
    if (!operation) return false;
    if (!d->db.transaction()) return d->fail("journal_transaction_failed");
    bool committed = false;
    const auto rollback = qScopeGuard([&] { if (!committed) d->db.rollback(); });
    for (const auto &entry : incoming) {
        if (d->files.cancelled && d->files.cancelled()) return d->fail("cancelled");
        if (entry.value("path").toString().endsWith(".iisacc.json", Qt::CaseInsensitive))
            return d->fail("invalid_metadata_batch");
        if (!acceptMetadataLocked(peer, entry)) return false;
    }
    if (!d->ready()) return false;
    if (!d->db.commit()) return d->fail("journal_transaction_failed");
    committed = true;
    return true;
}
bool Replica::acceptMetadataLocked(const QString &peer, const QJsonObject &incoming) {
    if (!validRecord(incoming) || incoming.value("kind") != "file" || peer != d->meta("host")
        || peer.isEmpty() || !d->journal().contains(incoming)) return d->fail("host_revision_required");
    const auto path = incoming.value("path").toString();
    if (!d->refresh(path)) return false;
    QString stamp; const auto old = d->entry(path, &stamp);
    if (!old.isEmpty() && !old.contains("revision")) return d->fail("pending_local_change_requires_merge");
    // A classification companion may carry an identity-bound owner record.
    // Evicting it as an ordinary remote cache would leave that record pointing
    // at a missing document. The authority path must reconcile it instead.
    if (path.endsWith(".iisacc.json",Qt::CaseInsensitive) && !old.isEmpty() && !contentEqual(old,incoming))
        return d->fail("classification_edit_requires_authority");
    if (old.value("kind") == "directory") return d->fail("structural_change_requires_merge");
    if (old.value("kind") == "file" && stamp != "remote") {
        // A metadata-only update cannot safely remove a resident payload. The
        // synchronizer must first verify the successor and use the existing
        // conflict-preserving publication path; a changed native file instead
        // requires a fresh observation before either operation may proceed.
        if (!resident(path)) return d->fail("local_payload_changed");
        if (!contentEqual(old, incoming)) return d->fail("resident_payload_requires_transfer");
        return d->save(incoming, stamp);
    }
    return d->save(incoming, "remote");
}
bool Replica::publishStorageMap() {
    if(!d->ready() || !d->classificationReady(".iisacc.json"))return false;
    {
        QSqlQuery version(d->db),changes(d->db);
        if(!version.exec("PRAGMA data_version")||!version.next()||!changes.exec("SELECT total_changes()")||!changes.next())
            return d->fail("catalog_revision_unavailable");
        if(d->publishedDataVersion==version.value(0).toLongLong()&&d->publishedChanges==changes.value(0).toLongLong()
            &&QFileInfo::exists(iiFileProvider::Directory(d->drive->rootPath()).filePath(".society-sync/catalog.json")))return true;
    }
    auto lock = d->lock(); if (!lock) return false;
    if(!d->classificationReady(".iisacc.json"))return false;
    QSqlQuery version(d->db), changes(d->db);
    if (!version.exec("PRAGMA data_version") || !version.next()
        || !changes.exec("SELECT total_changes()") || !changes.next()) return d->fail("catalog_revision_unavailable");
    const auto dataVersion = version.value(0).toLongLong(), localChanges = changes.value(0).toLongLong();
    if (d->publishedDataVersion == dataVersion && d->publishedChanges == localChanges
        && QFileInfo::exists(iiFileProvider::Directory(d->drive->rootPath()).filePath(".society-sync/catalog.json"))) return true;
    QSqlQuery q(d->db); if (!q.exec("SELECT data,stamp FROM entries ORDER BY path")) return d->fail(q.lastError().text());
    QJsonArray objects;
    while (q.next()) {
        auto e = QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        if (physical(e.value("path").toString()).isEmpty()) continue;
        e.insert("resident", e.value("kind") == "file" && q.value(1).toString() != "remote");
        objects.append(e);
    }
    if (!d->classificationReady(".iisacc.json") || !iiSocietyContainer::StorageMap(*d->drive).publish(objects, &d->error)) return false;
    d->publishedDataVersion = dataVersion; d->publishedChanges = localChanges; return true;
}
namespace {
// A request pins a version, not just a pathname. Use one queue snapshot per
// operation so that arrivals after validation cannot be completed by that pass.
QString selectedDownloadPath(const Replica &replica, const QJsonObject &object) {
    const auto path = object.value("path").toString();
    if (physical(path).isEmpty() || !hex(object.value("version").toString())) return {};
    auto current = replica.objectMetadata(path);
    if (current.isEmpty()) current = replica.record(path);
    if (current.value("kind") != "file" || current.value("version") != object.value("version")) return {};
    return path;
}
}
QStringList Replica::requestedPaths() {
    if (!isOpen() || !d->ready()) return {};
    iiSocietyContainer::StorageMap map(*d->drive); QStringList result;
    for (const auto &value : map.pendingRequests()) {
        const auto request = value.toObject(); QStringList paths;
        for (const auto &item : request.value("objects").toArray()) {
            const auto path = selectedDownloadPath(*this, item.toObject());
            if (path.isEmpty()) { paths.clear(); break; }
            paths.append(path);
        }
        if (paths.isEmpty()) map.finishRequest(request.value("id").toString(), "object_changed_select_again");
        else result.append(paths);
    }
    result.removeDuplicates(); return result;
}
void Replica::completeRequests() {
    if (!isOpen() || !d->ready()) return;
    iiSocietyContainer::StorageMap map(*d->drive);
    for (const auto &value : map.pendingRequests()) {
        const auto request = value.toObject();
        const auto id = request.value("id").toString();
        const auto objects = request.value("objects").toArray();
        bool stale = objects.isEmpty(), ready = true;
        for (const auto &item : objects) {
            const auto object = item.toObject();
            const auto path = selectedDownloadPath(*this, object);
            if (path.isEmpty()) { stale = true; break; }
            if (!resident(path)) { ready = false; continue; }
            // A valid resident file can be an unacknowledged local proposal.
            if (record(path).value("version") != object.value("version")) { stale = true; break; }
        }
        if (stale) map.finishRequest(id, "object_changed_select_again");
        else if (ready) map.finishRequest(id);
    }
}
QJsonArray Replica::missingDesktopFiles() const {
    QJsonArray result;
    if (!isOpen() || !d->journalIntact()) return result;
    QSqlQuery q(d->db);
    if (!q.exec("SELECT data FROM entries WHERE stamp='remote' ORDER BY path")) return result;
    while (q.next() && result.size() < 16) {
        const auto item = QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        const auto path = item.value("path").toString();
        if (item.value("kind") != "file" || physical(path).isEmpty()) continue;
        if (path.startsWith("models/") && item.value("size").toString().toLongLong() > 1024 * 1024) continue;
        auto current = objectMetadata(path);
        if (current.value("revision") != item.value("revision") || current.value("kind") != "file") continue;
        current.remove("locations");
        result.append(current);
    }
    return result;
}
QJsonArray Replica::missingPhotoIdentities() const {
    QJsonArray result;
    if (!isOpen() || !d->journalIntact()) return result;
    QSqlQuery q(d->db); if (!q.exec("SELECT data FROM entries WHERE stamp='remote' ORDER BY path")) return result;
    while (q.next()) {
        const auto local = QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        const auto path = local.value("path").toString();
        if (physical(path).isEmpty()) continue;
        if (!path.startsWith("photos/") || (!path.endsWith(".societyphoto") && !path.startsWith("photos/.previews/"))) continue;
        auto entry = objectMetadata(path); entry.remove("locations");
        if (entry.value("kind") != "file" || entry.value("size").toString().toLongLong() > 512 * 1024) continue;
        result.append(entry);
        if (result.size() >= 16) break;
    }
    return result;
}
QJsonArray Replica::missingPreviews() const {
    QJsonArray result;
    if (!isOpen() || !d->journalIntact()) return result;
    QSqlQuery q(d->db); if (!q.exec("SELECT data FROM entries")) return result;
    const QStringList extensions{"png", "jpg", "jpeg", "webp", "heic", "heif"};
    while (q.next()) {
        auto e = QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        const auto path = e.value("path").toString(); const auto hash = e.value("hash").toString();
        if (physical(path).isEmpty() || e.value("kind") != "file" || !e.contains("revision") || path.contains("/.previews/")
            || !extensions.contains(QFileInfo(path).suffix().toLower())) continue;
        detail::FileState state;
        if (d->files.state(".society-sync/previews/" + hash + ".jpg", &state) && state.kind == "file") continue;
        if (d->files.state(".society-sync/previews/" + hash + ".none", &state) && state.kind == "file") continue;
        e = objectMetadata(path); e.remove("locations"); result.append(e);
        // Yield between bounded preview batches so a large gallery cannot
        // postpone a newly requested model or a completed image upload.
        if (result.size() >= 16) break;
    }
    return result;
}
bool Replica::savePreview(const QJsonObject &entry, const QJsonObject &response) {
#ifdef Q_OS_WIN
    const auto rootChain = d->files.pinRoot();
    if (!rootChain) return d->fail(d->files.error);
#endif
    auto lock = d->lock(); if (!lock) return false;
    if (!validRecord(entry) || response.value("version") != entry.value("version")) return d->fail("invalid_preview_version");
    const auto decoded = QByteArray::fromBase64Encoding(response.value("data").toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.size() > 512 * 1024) return d->fail("invalid_preview");
    const auto prefix = ".society-sync/previews/" + entry.value("hash").toString();
    if (!d->files.mkdir(".society-sync/previews")) return d->fail(d->files.error);
    if (!decoded.decoded.isEmpty()) {
        QBuffer buffer; buffer.setData(decoded.decoded); buffer.open(QIODevice::ReadOnly); QImageReader reader(&buffer, "JPEG");
        reader.setAutoDetectImageFormat(false);
        if (reader.size().width() > 512 || reader.size().height() > 512 || !reader.size().isValid()) return d->fail("invalid_preview_dimensions");
    }
    const auto target = prefix + (decoded.decoded.isEmpty() ? ".none" : ".jpg");
    detail::FileState state; if (!d->files.state(target, &state)) return d->fail(d->files.error);
    iiFileProvider::SaveFile output(iiFileProvider::Directory(d->files.root).filePath(target));
    return output.open(QIODevice::WriteOnly) && output.write(decoded.decoded) == decoded.decoded.size() && output.commit();
}
QJsonObject Replica::namespaceState() const {
    if (!isOpen() || !d->ready()) return {};
    return d->validatedNamespace();
}
QJsonObject Replica::objectMetadata(const QString &path) const {
    if(!isOpen() || physical(path).isEmpty() || !d->journalIntact() || !d->classificationReady(".iisacc.json"))return {};
    const auto value=d->journal().object(path);return d->classificationReady(".iisacc.json")?value:QJsonObject();
}
QJsonObject Replica::pendingClassificationProposal(const QString &peer) {
    auto operation=d->lock();if(!operation)return d->failed();
    if(peer.isEmpty() || peer!=d->meta("host"))return d->failed("host_revision_required");
    const auto root=std::filesystem::path(d->files.root.toStdU16String());
    const auto account=d->scope,container=containerId(),authority=d->meta("hostReplica");
    operation.reset();
    try {
        namespace fs=std::filesystem;
        const auto control=root/".iisacc-file-provider",drafts=control/"replica-edits";
        std::error_code error;const auto controlState=fs::symlink_status(control,error);
        if(error==std::errc::no_such_file_or_directory || (!error && !fs::exists(controlState)))return {{"ok",true},{"pending",false}};
        if(error || fs::is_symlink(controlState) || !fs::is_directory(controlState) || fs::canonical(control)!=control)
            return d->failed("classification_edit_unavailable");
        const auto draftState=fs::symlink_status(drafts,error);
        if(error==std::errc::no_such_file_or_directory || (!error && !fs::exists(draftState)))return {{"ok",true},{"pending",false}};
        if(error || fs::is_symlink(draftState) || !fs::is_directory(draftState) || fs::canonical(drafts)!=drafts)
            return d->failed("classification_edit_unavailable");
        iiFileProvider::DirectoryMetadataIndex index(root,iiFileProvider::DirectoryMetadataIndex::Access::ReadOnly);
        iiFileProvider::ReplicaEditRequest page;page.action=iiFileProvider::ReplicaEditRequest::Action::Page;page.limit=1;
        const auto listing=index.replicaEdit(page);
        if(listing.assets.empty())return {{"ok",true},{"pending",false}};
        iiFileProvider::ReplicaEditRequest inspect;inspect.action=iiFileProvider::ReplicaEditRequest::Action::Inspect;inspect.asset=listing.assets.front();
        const auto draft=index.replicaEdit(inspect);
        if(!draft.found || !draft.applicable || !draft.base)return d->failed("classification_edit_requires_reconciliation");
        const auto &proof=*draft.base;const auto native=QString::fromStdString(inspect.asset),path=logical(native);
        if(path.isEmpty() || proof.accountScope!=account.toStdString() || proof.hostPeer!=peer.toUtf8().toStdString() ||
           proof.container!=container.toStdString() || proof.authority!=authority.toStdString())
            return d->failed("classification_edit_requires_reconciliation");
        operation=d->lock(2000);if(!operation)return d->failed();
        const auto ledger=d->journal();const auto asset=ledger.object(path),document=ledger.object(path+".iisacc.json");
        if(d->scope!=account || peer!=d->meta("host") || containerId()!=container || d->meta("hostReplica")!=authority ||
           asset.value("revision").toString().toStdString()!=proof.assetRevision ||
           document.value("revision").toString().toStdString()!=proof.documentRevision ||
           asset.value("hash").toString().toStdString()!=proof.assetHash ||
           document.value("hash").toString().toStdString()!=proof.documentHash ||
           asset.value("size").toString().toULongLong()!=proof.assetSize ||
           document.value("size").toString().toULongLong()!=proof.documentSize ||
           !d->classificationReady(".iisacc.json") || !d->classificationOriginalMatches(peer,asset) ||
           !d->classificationOldDocumentMatches(peer,path))
            return d->failed("classification_edit_requires_reconciliation");
        const auto bytes=QByteArray::fromStdString(draft.document);
        const auto candidateHash=digest(bytes);
        QJsonObject request{{"action","classification.propose"},{"container",container},{"authority",authority},{"path",path},
            {"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")},
            {"assetHash",asset.value("hash")},{"documentHash",document.value("hash")},{"assetSize",asset.value("size")},
            {"documentSize",document.value("size")},{"candidate",QString::fromLatin1(bytes.toBase64())}};
        const QJsonObject fields{{"scope",account},{"container",container},{"authority",authority},{"path",path},
            {"assetRevision",asset.value("revision")},{"documentRevision",document.value("revision")},{"candidateHash",candidateHash}};
        request.insert("operation",digest(json(fields)));
        if(json(request).size()>400000)return d->failed("classification_proposal_too_large");
        return {{"ok",true},{"pending",true},{"request",request}};
    } catch(...) {
        if(d->verificationCancellation.stop_requested() || (d->files.cancelled && d->files.cancelled()))return d->failed("cancelled");
        return d->failed("classification_edit_unavailable");
    }
}
// Reconcile a host assertion only with the same authenticated peer, accepted
// namespace objects and files that this mirror itself installed from the host.
// The provider independently rehashes those files under a cancellable operation.
bool Replica::bindVerifiedClassification(const QString &peer, const QJsonObject &assertion) {
    auto lock = d->lock(); if (!lock) return false;
    if (peer.isEmpty() || peer != d->meta("host") || assertion.value("schema") != 1 || !assertion.value("ok").toBool())
        return d->fail("invalid_classification_binding");
    const QSet<QString> allowed{"ok", "container", "schema", "path", "namespace", "authority", "assetRevision", "documentRevision",
        "assetVersion", "documentVersion", "assetHash", "documentHash", "assetSize", "documentSize"};
    const auto keys = assertion.keys();
    if (QSet<QString>(keys.begin(), keys.end()) != allowed) return d->fail("invalid_classification_binding");
    const auto path = assertion.value("path").toString(), native = physical(path);
    const auto documentPath = path + ".iisacc.json", documentNative = native + ".iisacc.json";
    if (native.isEmpty() || path.endsWith(".iisacc.json") || physical(documentPath) != documentNative)
        return d->fail("invalid_classification_binding");
    const auto ledger = d->journal(); const auto state = ledger.state();
    const auto asset = ledger.object(path), document = ledger.object(documentPath);
    qint64 assetSize = 0, documentSize = 0;
    if (assertion.value("container") != containerId() || assertion.value("namespace") != state.value("namespace")
        || assertion.value("authority") != state.value("authority") || assertion.value("authority") != d->meta("hostReplica")
        || asset.value("kind") != "file" || document.value("kind") != "file"
        || assertion.value("assetRevision") != asset.value("revision") || assertion.value("documentRevision") != document.value("revision")
        || assertion.value("assetVersion") != asset.value("version") || assertion.value("documentVersion") != document.value("version")
        || assertion.value("assetHash") != asset.value("hash") || assertion.value("documentHash") != document.value("hash")
        || assertion.value("assetSize") != asset.value("size") || assertion.value("documentSize") != document.value("size")
        || !number(assertion.value("assetSize"), &assetSize) || !number(assertion.value("documentSize"), &documentSize)
        || documentSize <= 0 || documentSize > 256 * 1024)
        return d->fail("invalid_classification_binding");
    QString assetStamp, documentStamp;
    const auto localAsset = d->entry(path, &assetStamp), localDocument = d->entry(documentPath, &documentStamp);
    detail::FileState observedAsset, observedDocument; bool assetInstalled = false, documentInstalled = false;
    if (localAsset.value("revision") != asset.value("revision") || localDocument.value("revision") != document.value("revision")
        || localAsset.value("version") != asset.value("version") || localDocument.value("version") != document.value("version")
        || !d->files.state(native, &observedAsset) || !d->files.state(documentNative, &observedDocument)
        || observedAsset.kind != "file" || observedDocument.kind != "file" || assetStamp.isEmpty() || assetStamp == "remote"
        || observedDocument.stamp != documentStamp || observedAsset.size != assetSize || observedDocument.size != documentSize)
        return d->fail("classification_binding_unavailable");
#ifndef Q_OS_WIN
    if (observedAsset.stamp != assetStamp) return d->fail("classification_binding_unavailable");
#endif
    // On NTFS another process may have attached a preview while the proof
    // was in flight. Require the previous installation AND the live file ID.
    // The provider must verify the complete contents before we move its stamp.
    if (!d->hostInstallationRecorded(peer, asset, assetStamp, observedAsset.identity, &assetInstalled)
        || !d->hostMaterializationMatches(peer, document, observedDocument, &documentInstalled)) return false;
    if (!assetInstalled || !documentInstalled) return d->fail("classification_binding_unavailable");
    if (d->verificationCancellation.stop_requested() || (d->files.cancelled && d->files.cancelled())) return d->fail("cancelled");
    const auto root=std::filesystem::path(d->files.root.toStdU16String());
    const iiFileProvider::ReplicaMetadataProof proof{d->scope.toStdString(), peer.toUtf8().toStdString(),
        containerId().toStdString(), d->meta("hostReplica").toStdString(), asset.value("revision").toString().toStdString(),
        document.value("revision").toString().toStdString(), asset.value("hash").toString().toStdString(),
        document.value("hash").toString().toStdString(), std::uint64_t(assetSize), std::uint64_t(documentSize)};
    // The provider rechecks both named files and the verified handle after
    // streaming. Do not hold the shared Society operation lock for that I/O.
    lock.reset();
    try {
        iiFileProvider::DirectoryMetadataIndex index(root,iiFileProvider::DirectoryMetadataIndex::Access::Create);
        index.acceptReplicaBinding(native.toUtf8().toStdString(), proof, d->verificationCancellation);
    } catch (...) {
        if (d->verificationCancellation.stop_requested() || (d->files.cancelled && d->files.cancelled())) return d->fail("cancelled");
        return d->fail("classification_binding_unavailable");
    }
    lock=d->lock(2000);if(!lock)return false;
    detail::FileState assetAfter, documentAfter;
    if (d->verificationCancellation.stop_requested() || (d->files.cancelled && d->files.cancelled())) return d->fail("cancelled");
    const auto latestAsset=d->journal().object(path),latestDocument=d->journal().object(documentPath);
    bool assetStillInstalled=false,documentStillInstalled=false;
    if (peer!=d->meta("host") || d->scope.toStdString()!=proof.accountScope || containerId().toStdString()!=proof.container ||
        d->meta("hostReplica").toStdString()!=proof.authority || latestAsset.value("revision")!=asset.value("revision") ||
        latestDocument.value("revision")!=document.value("revision") || d->entry(path).value("version")!=asset.value("version") ||
        d->entry(documentPath).value("version")!=document.value("version") ||
        !d->files.state(native, &assetAfter) || !d->files.state(documentNative, &documentAfter)
        || assetAfter.stamp != observedAsset.stamp || assetAfter.identity != observedAsset.identity
        || documentAfter.stamp != observedDocument.stamp || documentAfter.identity != observedDocument.identity ||
        !d->hostMaterializationMatches(peer,document,documentAfter,&documentStillInstalled) || !documentStillInstalled)
        return d->fail("classification_binding_unavailable");
#ifdef Q_OS_WIN
    if (assetAfter.stamp != assetStamp) {
        // The digest above was verified without holding the operation lock.
        // Recheck the local row and transfer record after reacquiring it.
        QString currentStamp;
        if (d->entry(path, &currentStamp) != localAsset || currentStamp != assetStamp
            || !d->hostInstallationRecorded(peer, asset, assetStamp, assetAfter.identity, &assetStillInstalled)
            || !assetStillInstalled || !d->observed(path, assetAfter, asset.value("hash").toString()))
            return d->fail("classification_binding_unavailable");
    }
#endif
    if (!d->hostMaterializationMatches(peer,asset,assetAfter,&assetStillInstalled) || !assetStillInstalled)
        return d->fail("classification_binding_unavailable");
    return true;
}
QJsonObject Replica::revision(const QString &id) const {
    if(!isOpen() || !d->journalIntact() || !d->classificationReady(".iisacc.json"))return {};
    const auto value=d->journal().revision(id);return d->classificationReady(".iisacc.json")?value:QJsonObject();
}
bool Replica::placeObject(const QString &path, ObjectProvider &provider) {
    auto lock = d->lock(2000); if (!lock) return false;
    if (!d->meta("host").isEmpty()) return d->fail("provider_requires_authority");
    if (physical(path).isEmpty() || !d->refresh(path)) return d->fail("invalid_provider_object");
    const auto e = d->journal().object(path);
    if (e.value("kind") != "file") return d->fail("provider_requires_file");
    const ObjectIdentity object{containerId(), e.value("hash").toString(), e.value("size").toString().toLongLong()};
    // A receipt belongs only to the verified version, even if the file changes
    // during I/O. Remote storage never holds the authority's database lock.
    lock.reset();
    QString providerId, providerKind;
    try {
        if (!provider.put(object, d->drive->resolvePath(physical(path)), &d->error, d->files.cancelled)) return false;
        providerId = provider.id();
        providerKind = provider.kind();
    } catch (...) { return d->fail("provider_write_failed"); }
    lock = d->lock(2000); if (!lock) return false;
    auto ledger = d->journal();
    return ledger.locate(e.value("version").toString(), {{"provider", providerId}, {"kind", providerKind}, {"key", object.key()}})
        || d->fail(ledger.error);
}
bool Replica::restoreObject(const QString &path, ObjectProvider &provider) {
    auto lock = d->lock(2000); if (!lock) return false;
    if (!d->meta("host").isEmpty()) return d->fail("provider_requires_authority");
    auto e = d->journal().object(path); detail::FileState state;
    if (physical(path).isEmpty() || e.value("kind") != "file" || !d->files.state(physical(path), &state)
        || state.kind != "deleted" || d->entry(path).value("version") != e.value("version")) return d->fail("provider_restore_would_overwrite_change");
    const ObjectIdentity object{containerId(), e.value("hash").toString(), e.value("size").toString().toLongLong()};
    const auto temporary = ".society-sync/transfers/provider-" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".part";
    const auto absolute = iiFileProvider::Directory(d->files.root).filePath(temporary);
    std::optional<iiFileProvider::TemporaryLease> temporaryLease;
    try {
        temporaryLease.emplace(std::filesystem::path(QFileInfo(absolute).absolutePath().toStdU16String()),
            iiFileProvider::TemporaryLease::Mode::Shared);
    } catch (...) { return d->fail("temporary_area_unavailable"); }
    if (!temporaryLease->locked()) return d->fail("temporary_area_unavailable");
    lock.reset();
    bool downloaded = false;
    try { downloaded = provider.get(object, absolute, &d->error, d->files.cancelled); }
    catch (...) { d->fail("provider_read_failed"); }
    if (!downloaded) { iiFileProvider::FileDevice::remove(absolute); return false; }
    lock = d->lock(2000);
    if (!lock || !d->files.state(physical(path), &state) || state.kind != "deleted"
        || d->entry(path).value("version") != e.value("version")) { iiFileProvider::FileDevice::remove(absolute); return d->fail("provider_restore_would_overwrite_change"); }
    detail::FileState missing; missing.kind = "deleted";
    // A failed publication may have a durable recovery record referring to
    // this exact staged source. Keep it until recovery resolves that record.
    if (!d->files.install(temporary, physical(path), {}, nullptr, &missing)
        || !d->files.state(physical(path), &state)) return d->fail(d->files.error);
    return d->save(e, state.stamp);
}
QJsonObject Replica::journal(qint64 after, qint64 through) {
    return d->readSnapshot([&]{return d->journal().changes(after,through,true);});
}
bool Replica::acceptJournal(const QString &peer, const QJsonObject &page) {
    if(!d->ready())return false;
    if (peer != d->meta("host") || peer.isEmpty()) return d->fail("host_revision_required");
    if(page.value("entries").isArray()&&page.value("entries").toArray().isEmpty()) {
        auto ledger=d->journal();
        return ledger.accept(page)||d->fail(ledger.error);
    }
    auto lock = d->lock(); if (!lock) return false;
    if (peer != d->meta("host") || peer.isEmpty()) return d->fail("host_revision_required");
    if (!d->db.transaction()) return d->fail("journal_transaction_failed");
    auto ledger = d->journal();
    if (!ledger.accept(page) || !d->db.commit()) { d->db.rollback(); return d->fail(ledger.error.isEmpty() ? "namespace_commit_failed" : ledger.error); }
    return true;
}
std::optional<qsizetype> Replica::confirmMatchingFiles(const QString &peer,
        const QList<QJsonObject> &received, qsizetype first) {
    // A run of local uploads can come back in one verified changes page.
    // Keep DELETE journal durability without a lock and fsync per confirmation.
    // The speculative read only rejects ineligible rows. Every accepted row
    // is checked again under the operation lock and the same transaction.
    if (first < 0 || first + 1 >= received.size()) return 0;
    const auto &candidate = received.at(first);
    if (candidate.value("kind") != "file" ||
        !record(candidate.value("path").toString()).contains("baseRevision")) return 0;
#ifdef Q_OS_WIN
    const auto rootChain = d->files.pinRoot();
    if (!rootChain) { d->fail(d->files.error); return std::nullopt; }
#endif
    auto operation = d->lock();
    if (!operation) return std::nullopt;
    const auto reject = [&](const QString &error) -> std::optional<qsizetype> {
        d->fail(error);
        return std::nullopt;
    };
    if (!d->db.transaction()) return reject("journal_transaction_failed");
    bool committed = false;
    const auto rollback = qScopeGuard([&] { if (!committed) d->db.rollback(); });
    if (peer.isEmpty() || peer != d->meta("host")) return reject("host_revision_required");
    const auto ledger = d->journal();
    constexpr qsizetype limit = 32;
    qsizetype count = 0;
    for (; count < limit && first + count < received.size(); ++count) {
        if (d->files.cancelled && d->files.cancelled()) return reject("cancelled");
        const auto &incoming = received.at(first + count);
        const auto path = incoming.value("path").toString();
        // Companion bindings, remote-only files, changes since upload and all
        // conflicts require merge() and its ordinary per-entry follow-up.
        if (incoming.value("kind") != "file" || path.endsWith(".iisacc.json", Qt::CaseInsensitive)) break;
        if (!validRecord(incoming) || !ledger.contains(incoming)) return reject("host_revision_required");
        QString stamp;
        const auto local = d->entry(path, &stamp);
        if (!d->error.isEmpty()) return std::nullopt;
        if (!local.contains("baseRevision") || stamp.isEmpty() || stamp == "remote" ||
            local.value("version") != incoming.value("version") || !contentEqual(incoming, local)) break;
        if (!d->entry(path + ".iisacc.json").isEmpty()) break;
        if (!d->error.isEmpty()) return std::nullopt;
        detail::FileState state;
        const auto native = physical(path);
        if (!d->files.exactPath(native) || !d->files.state(native, &state)) return reject(d->files.error);
        if (state.kind != "file" || state.stamp != stamp) break;
        if (!d->save(incoming, stamp)) return std::nullopt;
    }
    if (!count) return 0;
    if (!d->journalIntact()) return std::nullopt;
    if (!d->db.commit()) return reject("journal_transaction_failed");
    committed = true;
    return count;
}
bool Replica::verifyHostChanges(const QString &peer, qint64 after, qint64 through,
                                const QList<QJsonObject> &received, QJsonObject *unchangedCheckpoint) {
    if (unchangedCheckpoint) *unchangedCheckpoint = {};
    // One SQLite read snapshot keeps every locally reconstructed page on the
    // same accepted journal. A later host revision is outside this bound.
    const auto result = d->readSnapshot([&]() -> QJsonObject {
        if (peer.isEmpty() || peer != d->meta("host")) return d->failed("host_revision_required");
        if (after < 0 || through < after || received.size() > 250000)
            return d->failed("invalid_host_change_range");
        // Only an established mirror at the exact verified head can reuse
        // its durable cursor. Never carry this check over a network callback.
        const auto verified = [&]() -> QJsonObject {
            if (unchangedCheckpoint && received.isEmpty() && after == through && d->meta("bootstrapComplete") == "1") {
                const auto state = d->journal().state();
                if (state.isEmpty()) return d->failed("namespace_read_failed");
                const auto saved = peerState(peer);
                if (!d->error.isEmpty()) return d->failed();
                if (state.value("sequence") == QString::number(through)
                    && state.value("namespace") == saved.value("container")
                    && state.value("authority") == saved.value("replica")
                    && saved.value("pulled") == QString::number(through))
                    *unchangedCheckpoint = saved;
            }
            return {{"ok", true}};
        };
        // NamespaceJournal uses zero as its current-head sentinel. Here zero
        // is instead an explicitly captured empty range, even if the journal
        // advanced between the remote changes response and its import.
        if (through == 0)
            return received.isEmpty() ? verified() : d->failed("host_change_list_mismatch");
        auto ledger = d->journal(); qint64 cursor = after; qsizetype index = 0;
        while (true) {
            if (d->files.cancelled && d->files.cancelled()) return d->failed("cancelled");
            const auto page = ledger.changes(cursor, through, false);
            if (!page.value("ok").toBool()) return d->failed(page.value("error").toString("host_journal_unavailable"));
            for (const auto &value : page.value("entries").toArray()) {
                if (index >= received.size() || value.toObject() != received[index++])
                    return d->failed("host_change_list_mismatch");
            }
            if (!page.value("more").toBool()) break;
            bool ok = false; const auto next = page.value("next").toString().toLongLong(&ok);
            if (!ok || next <= cursor || next >= through) return d->failed("host_journal_unavailable");
            cursor = next;
        }
        return index == received.size() ? verified() : d->failed("host_change_list_mismatch");
    });
    if (!result.value("ok").toBool()) return d->fail(result.value("error").toString("host_change_verification_failed"));
    return true;
}
QJsonObject Replica::changes(qint64 after, qint64 through) {
    return changePage(after, through, nullptr);
}
QJsonObject Replica::changePage(qint64 after, qint64 through, QJsonObject *manifestBase) {
    return d->readSnapshot([&]()->QJsonObject {
    if (manifestBase) {
        const auto base = d->validatedNamespace();
        if (base.isEmpty()) return d->failed();
        if (base.value("role") != "replica") return d->failed("host_revision_required");
        if (!manifestBase->isEmpty() && *manifestBase != base) return d->failed("namespace_changed");
        *manifestBase = base;
        // Do not propose any files from the previous drive during adoption.
        if (d->meta("bootstrapComplete") != "1") {
            if (!d->error.isEmpty()) return d->failed();
            return QJsonObject{{"ok", true}, {"entries", QJsonArray()}, {"through", QString::number(after)},
                    {"next", QString::number(after)}, {"more", false}};
        }
    }
    if (d->meta("host").isEmpty()) {
        return d->hostChanges(after, through);
    }
    const auto current = d->meta("sequence").toLongLong(); if (!through) through = current;
    if (after < 0 || after > through || through > current) return d->failed("invalid_change_cursor");
    QSqlQuery q(d->db); q.prepare("SELECT data,sequence FROM entries WHERE sequence>? AND sequence<=? ORDER BY sequence LIMIT 128");
    q.addBindValue(after); q.addBindValue(through); if (!q.exec()) return d->failed(q.lastError().text());
    QJsonArray entries,held; qint64 next = after, bytes = 0; int rows = 0; bool limited = false;
    while (q.next()) {
        auto e = QJsonDocument::fromJson(q.value(0).toByteArray()).object();
        const auto sequence = q.value(1).toLongLong(); e.insert("sequence", QString::number(sequence));
        ++rows;
        // Do not propose old private rows, but advance past them so a page
        // containing only such rows cannot stall later public changes.
        if (detail::indexControlPath(e.value("path").toString()) || detail::transientPreview(e.value("path").toString())) {
            next = sequence; continue;
        }
        if (e.contains("revision")) { next = sequence; continue; }
        if (!e.contains("baseRevision")) e.insert("baseRevision", "");
        const auto length = json(e).size() + 1;
        if (bytes + length > 256 * 1024) { limited = true; break; }
        // Keep the draft visible to local observers. The generic wire path
        // cannot commit it. Its sequence pins the durable upload cursor.
        if(e.value("path").toString().endsWith(".iisacc.json",Qt::CaseInsensitive) && e.value("kind")=="file") {
            auto confirmed=d->journal().object(e.value("path").toString());
            confirmed.remove("locations");
            if(d->earlierClassificationReceipt(e,confirmed))held.append(QString::number(sequence));
        }
        entries.append(e); next = sequence; bytes += length;
    }
    const bool more = limited || (rows == 128 && next < through);
    QJsonObject page{{"ok", true}, {"container", containerId()}, {"replica", replicaId()}, {"entries", entries},
        {"through", QString::number(through)}, {"next", QString::number(more ? next : through)}, {"more", more}};
    if(!held.isEmpty())page.insert("heldClassifications",held);
    return page;
    });
}
QJsonObject Replica::handle(const QString &peer, const QJsonObject &request) {
    return handle(peer, request, true);
}
QJsonObject Replica::handle(const QString &peer, const QJsonObject &request, bool refreshIndex) {
    return handleRequest(peer, request, refreshIndex, nullptr);
}
QJsonObject Replica::handleRequest(const QString &peer, const QJsonObject &request, bool refreshIndex,
                                  const std::atomic_bool *authority, const QByteArray *localBytes) {
    if (peer.isEmpty() || peer.size() > 256 || json(request).size() > 400000) return d->failed("invalid_peer_or_request");
#ifdef Q_OS_WIN
    const auto rootChain = d->files.pinRoot();
    if (!rootChain) return d->failed(d->files.error);
#endif
    if (!d->ready()) return d->failed();
    // The worker's admitted peer may only talk to the authority. Validate
    // the binding under this request's root pin, with no intervening dispatch.
    if (authority) {
        if (!authority->load(std::memory_order_acquire)) return d->failed("sync_peer_not_authorized");
        if (!d->binding().isEmpty()) return d->failed("mirror_cannot_be_primary_host");
        if (!d->error.isEmpty()) return d->failed();
        if (!authority->load(std::memory_order_acquire)) return d->failed("sync_peer_not_authorized");
    }
    const auto action = request.value("action").toString();
    if (request.contains("container") && request.value("container").toString() != containerId()) return d->failed("remote_container_changed");
    if (action.startsWith("drive.")) return d->driveRequest(request, authority);
    if(action=="classification.propose") {
        auto operation=d->lockAfterValidation(0, authority);if(!operation)return d->failed();
        return d->hostClassificationProposal(request);
    }
    if (action == "describe") {
        const auto state = d->validatedNamespace();
        if (state.isEmpty()) return d->failed();
        if (state.value("role") != "authority") return d->failed("mirror_cannot_be_primary_host");
        return {{"ok", true}, {"protocol", 2}, {"namespaceVersion", 1}, {"namespace", state}, {"manifestVersion", 1}, {"snapshotVersion", 1}, {"classificationBindingVersion", 1}, {"classificationEditVersion",1}, {"transferWindow", 4}, {"inlineBytes", int(InlineBytes)},
            {"container", containerId()}, {"replica", replicaId()}};
    }
    if (action == "journal") {
        qint64 after = 0, through = 0;
        if (!d->meta("host").isEmpty()) return d->failed("mirror_cannot_be_primary_host");
        if (!d->error.isEmpty()) return d->failed();
        if (!number(request.value("after"), &after) || !number(request.value("through"), &through)) return d->failed("invalid_namespace_cursor");
        return d->readValidatedSnapshot([&]{return d->journal().changes(after,through,true);});
    }
    if (action == "changes") {
        qint64 after = 0, through = 0;
        if ((request.contains("after") && !number(request.value("after"), &after)) || (request.contains("through") && !number(request.value("through"), &through))) return d->failed("invalid_change_cursor");
        if (authority && !refreshIndex) {
            return d->readValidatedSnapshot([&] {
                if (!d->meta("host").isEmpty()) return d->failed("mirror_cannot_be_primary_host");
                return d->error.isEmpty() ? d->hostChanges(after, through) : d->failed();
            });
        }
        if (refreshIndex && !through && !scan()) return d->failed();
        return changes(after, through);
    }
    if (action == "manifest") {
        const auto snapshot = request.value("snapshot").toObject();
        if (request.contains("snapshot") && (!validSnapshot(snapshot) || !d->meta("host").isEmpty())) return d->failed("invalid_snapshot");
        if (!d->error.isEmpty()) return d->failed();
        qint64 offset, total, after, through;
        const auto id = request.value("manifest").toString(), replica = request.value("replica").toString();
        const auto entries = request.value("entries").toArray();
        if (!hex(id) || QUuid(replica).isNull() || replica == replicaId()
            || !number(request.value("offset"), &offset) || !number(request.value("total"), &total)
            || !number(request.value("after"), &after) || !number(request.value("through"), &through) || after > through
            || total > 250000 || offset > total || entries.size() > 128 || entries.size() > total - offset
            || !request.value("entries").isArray() || (entries.isEmpty() && total != 0)) return d->failed("invalid_manifest_page");
        if (offset == 0) {
            if (!snapshot.isEmpty()) {
                const auto base = snapshot.value("baseSequence").toString().toLongLong();
                if (base && d->journal().revision(snapshot.value("baseRevision").toString()).value("sequence") != snapshot.value("baseSequence"))
                    return d->failed("snapshot_base_unknown");
            }
            if (!d->manifests.contains(peer) && d->manifests.size() >= 32) return d->failed("manifest_capacity");
            auto state = std::make_shared<Private::Manifest>();
            state->id = id; state->replica = replica; state->total = total;
            state->snapshot = snapshot;
            state->after = state->sequence = after; state->through = through; d->manifests.insert(peer, state);
        }
        const auto state = d->manifests.value(peer);
        if (!state || state->complete || state->id != id || state->replica != replica || state->next != offset
            || state->total != total || state->after != after || state->through != through || state->snapshot != snapshot) return d->failed("manifest_page_out_of_order");
        for (const auto &value : entries) {
            const auto entry = value.toObject(); qint64 sequence;
            const QSet<QString> allowed{"path", "kind", "size", "hash", "clock", "version", "sequence", "baseRevision"};
            const auto keys = entry.keys();
            if (!validRecord(entry) || !number(entry.value("sequence"), &sequence) || sequence <= state->sequence || sequence > through
                || !QSet<QString>(keys.begin(), keys.end()).subtract(allowed).isEmpty()) {
                d->manifests.remove(peer); return d->failed("invalid_manifest_entry");
            }
            state->digest.addData(json(entry)); state->digest.addData(QByteArrayView("\n")); state->sequence = sequence;
            if (!snapshot.isEmpty()) {
                const auto path = entry.value("path").toString();
                if (!entry.contains("baseRevision") || state->members.contains(path)) {
                    d->manifests.remove(peer); return d->failed("invalid_snapshot_entry");
                }
                state->members.insert(path, digest(json(entry)));
                // This is a read-only plan. merge() rechecks physical state and
                // the confirmed base under the operation lock before applying.
                const auto current = d->journal().object(path);
                if (!current.isEmpty() && contentEqual(entry, current)) ++state->unchanged;
                else if (entry.value("baseRevision").toString() != current.value("revision").toString()) ++state->conflicts;
                else if (entry.value("kind") == "deleted") ++state->deleted;
                else if (current.isEmpty() || current.value("kind") == "deleted") ++state->added;
                else ++state->updated;
            }
        }
        state->next += entries.size();
        if (state->next == total) {
            if (QString::fromLatin1(state->digest.result().toHex()) != id) {
                d->manifests.remove(peer); return d->failed("manifest_hash_mismatch");
            }
            state->complete = true;
        }
        // Metadata never creates destination files, transfers, or journal entries.
        QJsonObject response{{"ok", true}, {"manifest", id}, {"next", QString::number(state->next)}, {"complete", state->complete}};
        if (state->complete && !snapshot.isEmpty()) {
            response.insert("snapshot", snapshot); response.insert("diff", state->diff());
        }
        return response;
    }
    auto lock = d->lockAfterValidation(0, authority); if (!lock) return d->failed();
    if (action == "snapshot.complete") {
        const auto state = d->manifests.value(peer);
        if (!state || !state->complete || state->snapshot.isEmpty() || state->id != request.value("manifest")
            || state->snapshot.value("id") != request.value("snapshot")) {
            const auto previous = lastSnapshot(peer);
            if (!previous.isEmpty() && previous.value("manifest") == request.value("manifest")
                && previous.value("snapshot").toObject().value("id") == request.value("snapshot"))
                return {{"ok", true}, {"receipt", previous}};
            return d->failed("manifest_required_before_transfer");
        }
        if (state->applied.size() != state->members.size()) return d->failed("snapshot_transfers_incomplete");
        const auto previous = lastSnapshot(peer);
        if (previous.value("snapshot") == state->snapshot && previous.value("manifest") == state->id)
            return {{"ok", true}, {"receipt", previous}};
        const QJsonObject receipt{{"snapshot", state->snapshot}, {"manifest", state->id}, {"replica", state->replica},
            {"container", containerId()}, {"after", QString::number(state->after)}, {"through", QString::number(state->through)},
            {"diff", state->diff()}, {"receivedAt", QString::number(QDateTime::currentMSecsSinceEpoch())}};
        QSqlQuery save(d->db); save.prepare("INSERT INTO sync_snapshots(peer,data) VALUES(?,?) ON CONFLICT(peer) DO UPDATE SET data=excluded.data");
        save.addBindValue(peer); save.addBindValue(json(receipt));
        if (!save.exec()) return d->failed("snapshot_receipt_write_failed");
        return {{"ok", true}, {"receipt", receipt}};
    }
    std::shared_ptr<Private::Manifest> manifest;
    const bool transfer = action == "begin" || action == "chunk" || action == "commit" || action == "apply";
    const auto announced = d->manifests.value(peer);
    if (transfer && announced && !announced->snapshot.isEmpty() && !request.contains("manifest"))
        return d->failed("manifest_required_before_transfer");
    if (request.contains("manifest")) {
        manifest = d->manifests.value(peer);
        if (!manifest || !manifest->complete || manifest->id != request.value("manifest").toString()) return d->failed("manifest_required_before_transfer");
    }
    const auto e = request.value("entry").toObject(); if (!validRecord(e)) return d->failed("invalid_entry");
    const auto path = e.value("path").toString();
    if (request.contains("snapshot") && (!manifest || manifest->snapshot.isEmpty())) return d->failed("manifest_required_before_transfer");
    if (manifest && !manifest->snapshot.isEmpty() && (manifest->snapshot.value("id") != request.value("snapshot")
        || manifest->members.value(path) != digest(json(e)))) return d->failed("snapshot_entry_mismatch");
    // A targeted download may share the store with another indexer/session.
    // Check the pinned revision under the operation lock, including physical
    // edits discovered since the caller prepared its transfer.
    if (request.contains("expectedVersion")) {
        if (!request.value("expectedVersion").isString() || !d->refresh(path)) return d->failed("object_changed_select_again");
        if (d->entry(path).value("version") != request.value("expectedVersion")
            || e.value("version") != request.value("expectedVersion")) return d->failed("object_changed_select_again");
    }
    if (action == "preview") {
        if (!d->meta("host").isEmpty() || !d->refresh(path)) return d->failed("preview_requires_authority");
        if (d->entry(path).value("version") != e.value("version")) return d->failed("file_changed_or_invalid_offset");
        QByteArray preview;
        detail::FileState state;
        if (!d->files.state(physical(path), &state)) return d->failed(d->files.error);
        const QStringList formats{"png", "jpg", "jpeg", "webp", "heic", "heif"};
        if (state.kind == "file" && state.size <= 32 * 1024 * 1024 && formats.contains(QFileInfo(path).suffix().toLower())) {
            QByteArray source;
            for (qint64 offset = 0; offset < state.size; offset += 1024 * 1024) {
                const auto block = d->files.read(physical(path), offset, qMin<qint64>(1024 * 1024, state.size - offset), state.stamp);
                if (!d->files.error.isEmpty()) return d->failed(d->files.error);
                source.append(block);
            }
            QBuffer input(&source); input.open(QIODevice::ReadOnly); QImageReader reader(&input);
            // The suffix is a cheap filter only. A replica may run without a
            // GUI, so never invoke a vector handler for a renamed file.
            reader.setDecideFormatFromContent(true);
            const auto size = formats.contains(QString::fromLatin1(reader.format().toLower()))
                ? reader.size() : QSize{};
            if (size.isValid() && qint64(size.width()) * size.height() <= 64000000) {
                reader.setScaledSize(size.scaled(256, 256, Qt::KeepAspectRatio)); reader.setAutoTransform(true);
                const auto image = reader.read(); QBuffer output(&preview); output.open(QIODevice::WriteOnly);
                if (!image.isNull()) image.scaled(256, 256, Qt::KeepAspectRatio, Qt::SmoothTransformation).save(&output, "JPEG", 75);
            }
        }
        return {{"ok", true}, {"version", e.value("version")}, {"data", QString::fromLatin1(preview.toBase64())}};
    }
    if (action == "read") {
        if (!d->refresh(path)) return d->failed();
        const auto current = d->entry(path); qint64 offset;
        if (current.value("version") != e.value("version") || e.value("kind") != "file" || !number(request.value("offset"), &offset)) return d->failed("file_changed_or_invalid_offset");
        QString stamp; d->entry(path, &stamp);
        const auto bytes = d->files.read(physical(path), offset, ChunkBytes, stamp);
        if (!d->files.error.isEmpty()) return d->failed(d->files.error);
        return {{"ok", true}, {"offset", QString::number(offset)}, {"data", QString::fromLatin1(bytes.toBase64())}, {"version", e.value("version")}};
    }
    if (action == "begin" || action == "commit" || action == "apply") {
        if (action == "apply" && e.value("kind") == "file") return d->failed("file_requires_transfer");
        const auto part = d->transfer(peer, e);
        const bool inlineCommit=action=="commit"&&request.contains("inlineData");
        QByteArray inlinePayload;
        if(inlineCommit) {
            const auto encoded=request.value("inlineData");
            const auto bytes=QByteArray::fromBase64Encoding(encoded.toString().toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
            qint64 size=0;
            if(!encoded.isString()||e.value("kind")!="file"||!number(e.value("size"),&size)||size>InlineBytes
                ||!bytes||bytes.decoded.size()!=size||digest(bytes.decoded)!=e.value("hash").toString())return d->failed("invalid_inline_payload");
            const auto free=QStorageInfo(d->files.root).bytesAvailable();
            if(free>=0&&free<size+1024*1024)return d->failed("insufficient_storage");
            inlinePayload=bytes.decoded;
        }
        if (e.value("kind") == "file" && !d->protectTransfer(part)) return d->failed();
        if(inlineCommit) {
            detail::FileState staged;
            if(!d->files.state(part,&staged))return d->failed(d->files.error);
            if(staged.kind!="deleted"&&!d->files.remove(part))return d->failed(d->files.error);
            if(!d->files.append(part,0,inlinePayload))return d->failed(d->files.error);
        }
        // Do not leak an interrupted operation's proposal into a later scan.
        const auto clearProposal = qScopeGuard([&] { d->proposal.clear(); d->proposalBase.clear(); });
        d->proposal = e.value("version").toString(); d->proposalBase = e.value("baseRevision").toString();
        const auto result = d->merge(peer,e,action != "begin"||inlineCommit,request.value("classification").toObject(),lock);
        if(inlineCommit&&result.value("complete").toBool()&&!d->files.remove(part))return d->failed(d->files.error);
        if (result.value("complete").toBool() || (action == "begin" && !result.value("ok").toBool())) {
            d->transferLeases.remove(part);
        } else if (!result.value("ok").toBool()) {
            detail::FileState partial;
            if (!d->files.state(part, &partial) || partial.kind != "file") d->transferLeases.remove(part);
        }
        if (manifest && !manifest->snapshot.isEmpty() && result.value("ok").toBool() && result.value("complete").toBool())
            manifest->applied.insert(path);
        return result;
    }
    if (action == "chunk") {
        qint64 offset;
        if (e.value("kind") != "file" || !number(request.value("offset"), &offset)) return d->failed("invalid_chunk");
        QByteArray bytes;
        if (localBytes) {
            // Only the in-process synchronizer has this argument. Network
            // callers always use the bounded, single-chunk base64 protocol.
            if (authority || request.contains("data") || localBytes->isEmpty() || localBytes->size() > 4 * ChunkBytes)
                return d->failed("invalid_chunk");
            if (localBytes->size() > ChunkBytes && (!path.startsWith("models/") || peer != d->meta("host")
                || !d->journal().contains(e))) return d->failed("host_revision_required");
            bytes = *localBytes;
        } else {
            const auto data = request.value("data");
            if (!data.isString()) return d->failed("invalid_chunk");
            const auto decoded = QByteArray::fromBase64Encoding(data.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded || decoded.decoded.size() > ChunkBytes) return d->failed("invalid_chunk");
            bytes = decoded.decoded;
        }
        if (offset > e.value("size").toString().toLongLong() - bytes.size()) return d->failed("invalid_chunk");
        const auto part = d->transfer(peer, e); detail::FileState state;
        if (!d->protectTransfer(part)) return d->failed();
        if (!d->files.state(part, &state) || state.kind != "file") {
            d->transferLeases.remove(part);
            return d->failed("begin_transfer_first");
        }
        const auto free = QStorageInfo(d->files.root).bytesAvailable();
        if (free >= 0 && free < bytes.size() + 1024 * 1024) return d->failed("insufficient_storage");
        if (!d->files.append(part, offset, bytes)) return d->failed(d->files.error);
        return {{"ok", true}, {"offset", QString::number(offset + bytes.size())}};
    }
    return d->failed("unsupported_sync_action");
}
QJsonObject Replica::peerState(const QString &peer) const {
    if (!isOpen() || !d->journalIntact()) return {};
    QSqlQuery q(d->db); q.prepare("SELECT replica,container,pulled,pushed FROM peers WHERE peer=?"); q.addBindValue(peer);
    if (!q.exec() || !q.next()) {
        if (q.lastError().isValid()) d->fail(q.lastError().text());
        return {};
    }
    return {{"replica", q.value(0).toString()}, {"container", q.value(1).toString()}, {"pulled", QString::number(q.value(2).toLongLong())}, {"pushed", QString::number(q.value(3).toLongLong())}};
}
QJsonObject Replica::lastSnapshot(const QString &peer) const {
    if (!isOpen() || !d->journalIntact()) return {};
    QSqlQuery query(d->db); query.prepare("SELECT data FROM sync_snapshots WHERE peer=?"); query.addBindValue(peer);
    return query.exec() && query.next() ? QJsonDocument::fromJson(query.value(0).toByteArray()).object() : QJsonObject();
}
bool Replica::savePeerState(const QString &peer, const QString &replica, const QString &container, qint64 pulled, qint64 pushed) {
    if(!d->ready())return false;
    if (peer.isEmpty() || peer.size() > 256 || QUuid(replica).isNull() || QUuid(container).isNull() || pulled < 0 || pushed < 0) return d->fail("invalid_peer_state");
    const auto before = peerState(peer);
    if (!d->error.isEmpty()) return false;
    if (!before.isEmpty() && (before.value("replica").toString() != replica || before.value("container").toString() != container)) return d->fail("remote_container_changed");
    if(!before.isEmpty()&&before.value("pulled").toString().toLongLong()>=pulled
        &&before.value("pushed").toString().toLongLong()>=pushed)return true;
    auto lock=d->lock();if(!lock)return false;
    const auto lockedBefore=peerState(peer);
    if (!d->error.isEmpty()) return false;
    if(!lockedBefore.isEmpty()&&(lockedBefore.value("replica").toString()!=replica||lockedBefore.value("container").toString()!=container))
        return d->fail("remote_container_changed");
    QSqlQuery q(d->db); q.prepare("INSERT INTO peers(peer,replica,container,pulled,pushed) VALUES(?,?,?,?,?) ON CONFLICT(peer) DO UPDATE SET pulled=MAX(pulled,excluded.pulled),pushed=MAX(pushed,excluded.pushed)");
    q.addBindValue(peer); q.addBindValue(replica); q.addBindValue(container); q.addBindValue(pulled); q.addBindValue(pushed);
    return q.exec() || d->fail(q.lastError().text());
}
}
