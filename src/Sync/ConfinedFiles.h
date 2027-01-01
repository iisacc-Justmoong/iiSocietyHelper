#pragma once
#include <QByteArray>
#include <QStringList>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace iiSocietyHelper::Sync::detail {
// A state token detects changes; identity denotes the same native file across
// metadata-only changes. An optional caller-provided contentHash strengthens
// an installation precondition; state() itself does not compute it. None of
// these fields authenticates a remote sender.
struct FileState {
    QString kind, stamp;
    qint64 size = 0;
    QString identity, contentHash;
#ifdef Q_OS_WIN
    // Preserve the FILE_ID_INFO journal format. DirectoryMetadataIndex
    // uses BY_HANDLE_FILE_INFORMATION, collected on the same pinned handle.
    QString windowsCatalogIdentity;
    // Publication uses the unnormalized handle time. A preview can leave
    // stamp stable while invalidating the last full-file verification.
    qint64 windowsChangeTime = 0;
    qint64 windowsModifiedMs = 0;
    const QString &catalogIdentity() const noexcept { return windowsCatalogIdentity; }
#else
    const QString &catalogIdentity() const noexcept { return identity; }
#endif
};
class ConfinedFiles final {
#ifdef Q_OS_WIN
    struct WinPath;
#endif
public:
    // The optional resolver supplies an already-selected public Files root
    // for each container. Its result is rechecked on every confined access;
    // the caller owns the resolver and must keep its captured state alive.
    // Without one, the platform's Society disk mapping remains authoritative.
    using PublicFilesResolver = std::function<std::optional<QString>(const QString &)>;
    explicit ConfinedFiles(PublicFilesResolver resolver = {}) : m_publicFilesResolver(std::move(resolver)) {}
    QString root, error;
    std::function<bool()> cancelled;
    std::function<void(const QString &, qint64, qint64)> hashProgress;
    bool open(const QString &path);
    bool intact();
    bool state(const QString &path, FileState *value);
    QStringList list(const QString &path, bool *ok);
    QByteArray read(const QString &path, qint64 offset, qint64 length, const QString &stamp = {});
    QString hash(const QString &path, const QString &stamp = {});
    bool mkdir(const QString &path);
    bool append(const QString &path, qint64 offset, const QByteArray &bytes);
    // Optionally pin an already-hashed source and return the exact installed
    // file state. A cross-volume copy may succeed without a verified state;
    // callers must not infer provenance from a missing result. When supplied,
    // expectedTarget is the caller's latest observed file state or "deleted".
    // The caller serializes this operation with other Society writers.
    bool install(const QString &source, const QString &target,
                 const QString &expectedSourceStamp = {}, FileState *verified = nullptr,
                 const FileState *expectedTarget = nullptr);
    // Reconcile interrupted private publication records under the caller's
    // exclusive operation lock. Ambiguous evidence remains intact and fails.
    bool recoverPendingInstallations();
    bool preserve(const QString &path, const QString &copy);
    // Move a legacy entry into private recovery without following it. Retrying
    // an already completed move is safe; an occupied destination is rejected.
    bool detach(const QString &path, const QString &destination);
    // Remove only the observed entry when an expected state is supplied.
    // Public regular files are retained in recovery; the caller owns the
    // operation lock and must re-observe the name before recording deletion.
    bool remove(const QString &path, const FileState *expectedTarget = nullptr);
    bool exactPath(const QString &path);
#ifdef Q_OS_WIN
    // Scoped strictly to one operation. The last owner releases every
    // ancestor so replacement is observable at the next admission.
    [[nodiscard]] std::shared_ptr<const WinPath> pinRoot();
    // A receiver keeps its directory chain and exclusive temporary file open
    // for the entire transfer. Publication links that exact handle into the
    // existing parent without replacing an independently created destination.
    // Destruction removes only the private name belonging to this transfer.
    class Upload final {
    public:
        ~Upload();
        bool append(const QByteArray &bytes);
        bool publish();
        QString error() const;
    private:
        struct State;
        explicit Upload(std::unique_ptr<State> state);
        std::unique_ptr<State> m_state;
        friend class ConfinedFiles;
    };
    std::unique_ptr<Upload> beginUpload(const QString &path);
#endif
private:
    quint64 m_device = 0, m_inode = 0;
    std::unique_ptr<ConfinedFiles> m_publicFiles;
    PublicFilesResolver m_publicFilesResolver;
#ifdef Q_OS_WIN
    QByteArray m_fileId;
    quint32 m_nativeError = 0;
    std::weak_ptr<const WinPath> m_pinnedRoot;
    std::unique_ptr<WinPath> openPath(const QString &path, quint32 access, quint32 options = 0,
        bool create = false, bool allowReparse = false, quint32 sharing = 1);
    std::unique_ptr<WinPath> parentPath(const QString &path, bool create);
    // The borrowed native handle remains open and identifies the exact file
    // selected for deletion. A failed archive must not delete that file.
    bool archiveOpened(const QString &path, void *handle);
#else
    // Return the current public volume identity supplied by the owner or by
    // Society's native mapping. A missing value means no public Files volume.
    std::optional<QString> publicFilesRoot() const;
    // Detachment retains a companion that may already be in the caller's
    // directory move plan. Ordinary deletion still removes owned companions.
    bool removeEntry(const QString &path, const FileState *expectedTarget, bool cleanupPresentation);
    int openAt(const QString &path, int flags, bool parents = false);
    int parent(const QString &path, bool create);
#endif
    bool fail(const QString &message);
    // Record an already-created private backup; failure leaves it in place.
    bool recordArchive(const QString &path, const QString &copy);
    bool archive(const QString &path);
};
}
