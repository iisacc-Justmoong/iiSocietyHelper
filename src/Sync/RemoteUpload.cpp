#include <iiFileProviderDevice.h>
#include <iiFileProviderStorage.h>
#include <iiFileProviderPresentation.h>
#include "RemoteUpload.h"
#include "FilePresentation_p.h"
#include "NativeControlPaths_p.h"
#include <SharedStorage.h>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#include "ConfinedFiles.h"
#include <QStorageInfo>
#endif

namespace iiSocietyHelper::Sync {
namespace {
QJsonObject failure(const QString &error) { return {{"ok", false}, {"error", error}}; }
constexpr qint64 ChunkBytes = iiWebServer::FileShare::ChunkBytes;
#if defined(Q_OS_UNIX) || defined(Q_OS_WIN)
constexpr std::size_t MaximumSessions = 4;
constexpr qint64 IdleMilliseconds = 120000;
struct Session final {
    QString peer, path;
#ifdef Q_OS_UNIX
    int directory = -1, file = -1;
    QByteArray temporary, name;
#else
    std::unique_ptr<detail::ConfinedFiles::Upload> file;
#endif
    QByteArray expected;
    qint64 size = 0, received = 0;
    QCryptographicHash hash{QCryptographicHash::Sha256};
    QElapsedTimer idle;
    Session() = default;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    ~Session() {
#ifdef Q_OS_UNIX
        if (file >= 0) ::close(file);
        if (directory >= 0) { if (!temporary.isEmpty()) ::unlinkat(directory, temporary.constData(), 0); ::close(directory); }
#endif
    }
};
// Confined to the Files root pinned at construction (device and inode). Every
// path component is opened without following links.
class Sessions final {
public:
    explicit Sessions(const QString &root, const QString &container) {
#ifdef Q_OS_UNIX
        Q_UNUSED(container);
        const QFileInfo info(root);
        if (!QDir::isAbsolutePath(root) || !info.isDir() || info.isSymLink() || info.canonicalFilePath() != QDir::cleanPath(root)) return;
        struct stat s{};
        if (::lstat(iiFileProvider::FileDevice::encodeName(root).constData(), &s) != 0) return;
        m_root = info.canonicalFilePath(); m_device = quint64(s.st_dev); m_inode = quint64(s.st_ino);
#else
        if (!m_files.open(container)) return;
        m_root = QDir::cleanPath(root);
#endif
        // The handler can outlive an individual connection. A disconnected
        // sender may never send another request, so expiration must not depend
        // on the next call to handle(). The worker sleeps until a deadline or
        // a session change, and is joined before any pinned handles are freed.
        m_reaper = std::thread([this] { reap(); });
    }
    ~Sessions() {
        {
            std::scoped_lock lock(m_mutex);
            m_stopping = true;
        }
        m_changed.notify_one();
        if (m_reaper.joinable()) m_reaper.join();
    }
    QJsonObject handle(const QString &peer, const QJsonObject &request) {
        std::scoped_lock lock(m_mutex);
        if (m_root.isEmpty()) return failure("container_unavailable");
        expire();
        const auto op = request.value("op").toString();
        if (op == "uploadBegin") return begin(peer, request);
        const auto found = m_sessions.find(request.value("upload").toString());
        if (found == m_sessions.end() || found->second->peer != peer) return failure("upload_not_found");
        auto &session = *found->second; session.idle.restart();
        m_changed.notify_one();
        if (op == "uploadAbort") { m_sessions.erase(found); return {{"ok", true}}; }
        if (op == "uploadChunk") {
            bool valid = false; const auto offset = request.value("offset").toString().toLongLong(&valid);
            if (!valid || offset != session.received) return failure("invalid_offset");
            const auto encoded = request.value("data").toString().toLatin1();
            if (!request.value("data").isString() || encoded.size() > ((ChunkBytes + 2) / 3) * 4) return failure("write_too_large");
            const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded || decoded.decoded.isEmpty() || decoded.decoded.size() > ChunkBytes
                || decoded.decoded.size() > session.size - session.received) {
                m_sessions.erase(found); return failure("invalid_data");
            }
#ifdef Q_OS_UNIX
            qint64 written = 0;
            while (written < decoded.decoded.size()) {
                const auto count = ::write(session.file, decoded.decoded.constData() + written, size_t(decoded.decoded.size() - written));
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) { m_sessions.erase(found); return failure("write_failed"); }
                written += count;
            }
#else
            const qint64 written = decoded.decoded.size();
            if (!session.file->append(decoded.decoded)) { m_sessions.erase(found); return failure("write_failed"); }
#endif
            session.hash.addData(decoded.decoded); session.received += written;
            return {{"ok", true}, {"received", QString::number(session.received)}};
        }
        if (op == "uploadCommit") {
            if (session.received != session.size) return failure("upload_incomplete");
            if (session.hash.result().toHex() != session.expected) { m_sessions.erase(found); return failure("checksum_mismatch"); }
#ifdef Q_OS_UNIX
            if (::fsync(session.file) != 0) { m_sessions.erase(found); return failure("write_failed"); }
            // A no-replace hard link publishes only the complete, verified file.
            if (::linkat(session.directory, session.temporary.constData(), session.directory, session.name.constData(), 0) != 0) {
                const bool exists = errno == EEXIST; m_sessions.erase(found);
                return failure(exists ? "exists" : "write_failed");
            }
#else
            if (!session.file->publish()) {
                const auto error = session.file->error(); m_sessions.erase(found);
                return failure(error.isEmpty() ? QStringLiteral("write_failed") : error);
            }
#endif
            const auto path = session.path, size = QString::number(session.size);
            m_sessions.erase(found); // Removes the temporary link.
            iiFileProvider::native::Presentation::enqueue(std::filesystem::path(QDir(m_root).filePath(path).toStdU16String()));
            return {{"ok", true}, {"path", path}, {"size", size}};
        }
        return failure("unsupported_operation");
    }
private:
    QJsonObject begin(const QString &peer, const QJsonObject &request) {
        const auto path = request.value("path").toString();
        if (!request.value("path").isString() || !RemoteUpload::validRemotePath(path)) return failure("invalid_path");
        bool valid = false; const auto size = request.value("size").toString().toLongLong(&valid);
        if (!valid || size < 0 || size > RemoteUpload::MaximumBytes) return failure("invalid_size");
        const auto expected = request.value("sha256").toString().toLatin1();
        if (expected.size() != 64 || !std::ranges::all_of(expected, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            return failure("invalid_checksum");
        if (m_sessions.size() >= MaximumSessions) return failure("busy");
        auto session = std::make_unique<Session>();
#ifdef Q_OS_UNIX
        const auto parent = path.contains('/') ? path.left(path.lastIndexOf('/')) : QString();
        session->directory = confined(parent);
        if (session->directory < 0) return failure("not_directory");
        session->name = iiFileProvider::FileDevice::encodeName(path.section('/', -1));
        struct stat existing{};
        if (::fstatat(session->directory, session->name.constData(), &existing, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
            return failure("exists");
        struct statvfs space{};
        if (::fstatvfs(session->directory, &space) == 0 && qint64(space.f_bavail) * qint64(space.f_frsize) < size)
            return failure("insufficient_space");
        session->temporary = QByteArray(".iiwebserver-upload-") + QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
        session->file = iiFileProvider::native::openFileAt(session->directory, session->temporary.constData(),
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (session->file < 0) { session->temporary.clear(); return failure("write_failed"); }
#else
        const QStorageInfo space(m_root);
        if (space.isValid() && space.isReady() && space.bytesAvailable() >= 0 && space.bytesAvailable() < size)
            return failure("insufficient_space");
        session->file = m_files.beginUpload(QStringLiteral("Files/") + path);
        if (!session->file) return failure(m_files.error.isEmpty() ? QStringLiteral("write_failed") : m_files.error);
#endif
        session->peer = peer; session->path = path; session->size = size; session->expected = expected; session->idle.start();
        const auto id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        m_sessions.emplace(id, std::move(session));
        m_changed.notify_one();
        return {{"ok", true}, {"upload", id}, {"chunkBytes", QString::number(ChunkBytes)}};
    }
#ifdef Q_OS_UNIX
    int confined(const QString &path) const {
        int fd = iiFileProvider::native::openFile(iiFileProvider::FileDevice::encodeName(m_root).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return -1;
        struct stat s{};
        if (::fstat(fd, &s) != 0 || quint64(s.st_dev) != m_device || quint64(s.st_ino) != m_inode) { ::close(fd); return -1; }
        for (const auto &part : path.isEmpty() ? QStringList() : path.split('/')) {
            const int next = iiFileProvider::native::openFileAt(fd, iiFileProvider::FileDevice::encodeName(part).constData(),
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            ::close(fd); fd = next; if (fd < 0) return -1;
        }
        return fd;
    }
#endif
    void expire() {
        std::erase_if(m_sessions, [](const auto &item) { return item.second->idle.hasExpired(IdleMilliseconds); });
    }
    // Session state and native handles are accessed only under m_mutex. The
    // monotonic elapsed timers are rechecked after every wake, including an
    // early/spurious wake or an activity notification that extends a deadline.
    void reap() {
        std::unique_lock lock(m_mutex);
        while (!m_stopping) {
            expire();
            if (m_sessions.empty()) {
                m_changed.wait(lock, [this] { return m_stopping || !m_sessions.empty(); });
                continue;
            }
            qint64 remaining = IdleMilliseconds + 1;
            for (const auto &item : m_sessions)
                remaining = std::min(remaining, qMax<qint64>(1, IdleMilliseconds - item.second->idle.elapsed() + 1));
            m_changed.wait_for(lock, std::chrono::milliseconds(remaining));
        }
    }
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_stopping = false;
    QString m_root;
#ifdef Q_OS_UNIX
    quint64 m_device = 0, m_inode = 0;
#else
    detail::ConfinedFiles m_files;
#endif
    std::map<QString, std::unique_ptr<Session>> m_sessions;
    std::thread m_reaper;
};
#endif
}

bool RemoteUpload::validRemotePath(const QString &path) {
    if (path.isEmpty() || !detail::publicSyncOrdinaryPathLength(path) || !path.isValidUtf16() || QDir::isAbsolutePath(path) || path.contains('\\')
        || path.contains(':') || path.contains(QChar::Null)) return false;
    const auto logical = iiSocietyContainer::storeSectionKey(iiSocietyContainer::StoreSection::Files) + '/' + path;
    if (!detail::publicSyncOrdinaryPathLength(logical)) return false;
    for (const auto &part : path.split('/'))
        if (part.isEmpty() || part == "." || part == ".." || part.toUtf8().size() > 255
            || detail::providerIndexControlName(std::filesystem::path(part.toStdU16String()))
            || iiFileProvider::native::Presentation::isControlFile(std::filesystem::path(part.toStdU16String()))) return false;
    return true;
}

iiWebServer::RequestHandler uploadingFilesHandler(const QString &container, iiWebServer::RequestHandler files) {
    const auto forward = [files](const QString &peer, const QJsonObject &message) {
        return files ? files(peer, message) : failure("unsupported_operation");
    };
#if defined(Q_OS_UNIX) || defined(Q_OS_WIN)
    const auto storage = iiSocietyContainer::SharedStorage::open(container);
    if (!storage) return [forward](const QString &peer, const QJsonObject &message) {
        return message.value("op").toString().startsWith("upload") ? failure("container_unavailable") : forward(peer, message);
    };
    const auto pinned = *storage;
    const auto sessions = std::make_shared<Sessions>(pinned.filePath(iiSocietyContainer::StoreSection::Files), pinned.drive().rootPath());
    return [forward, pinned, sessions](const QString &peer, const QJsonObject &message) -> QJsonObject {
        const auto op = message.value("op").toString();
        if (!op.startsWith("upload")) return forward(peer, message);
        if (!pinned.drive().isValid()) return failure("container_unavailable");
        auto result = sessions->handle(peer, message);
        if (op == "uploadCommit" && result.value("ok").toBool()) {
            QString error;
            if (!pinned.recordFile(iiSocietyContainer::StoreSection::Files, result.value("path").toString(), &error)) {
                // Publication already succeeded. Preserve the file and report
                // the separate metadata failure without inviting a blind retry.
                return {{"ok", false}, {"error", "received_but_index_failed"}, {"path", result.value("path")}};
            }
        }
        return result;
    };
#else
    Q_UNUSED(container);
    return [forward](const QString &peer, const QJsonObject &message) {
        return message.value("op").toString().startsWith("upload") ? failure("upload_unsupported_platform") : forward(peer, message);
    };
#endif
}

// File hashing and chunk reads are confined to this worker.
class UploadReader final : public QObject {
    Q_OBJECT
public:
    std::shared_ptr<std::atomic_bool> cancelled;
    std::unique_ptr<QFile> file;
    qint64 size = 0; QDateTime modified;
    void prepare(const QString &path) {
        if (*cancelled) return;
        const QFileInfo info(path);
        if (!info.exists() || info.isSymLink() || !info.isFile()) { emit prepared(0, {}, RemoteUpload::tr("Choose a regular file to send.")); return; }
        if (info.size() > RemoteUpload::MaximumBytes) { emit prepared(0, {}, RemoteUpload::tr("The file is too large to send.")); return; }
        file = std::make_unique<QFile>(path);
        if (!file->open(QIODevice::ReadOnly)) { emit prepared(0, {}, RemoteUpload::tr("The file cannot be read.")); return; }
        size = info.size(); modified = info.lastModified();
        QCryptographicHash hash(QCryptographicHash::Sha256); QByteArray block(1024 * 1024, Qt::Uninitialized); qint64 total = 0;
        while (!*cancelled) {
            const auto count = file->read(block.data(), block.size());
            if (count < 0) { emit prepared(0, {}, RemoteUpload::tr("The file cannot be read.")); return; }
            if (count == 0) break;
            hash.addData(QByteArrayView(block.constData(), count)); total += count;
        }
        if (*cancelled) return;
        if (total != size) { emit prepared(0, {}, RemoteUpload::tr("The file changed while it was prepared.")); return; }
        emit prepared(size, QString::fromLatin1(hash.result().toHex()), {});
    }
    void read(qint64 offset) {
        if (*cancelled) return;
        const QFileInfo info(file ? file->fileName() : QString());
        if (!file || info.size() != size || info.lastModified() != modified || !file->seek(offset)) {
            emit chunk(offset, 0, {}, RemoteUpload::tr("The file changed while it was sent.")); return;
        }
        const auto bytes = file->read(qMin(ChunkBytes, size - offset));
        if (bytes.size() != qMin(ChunkBytes, size - offset)) { emit chunk(offset, 0, {}, RemoteUpload::tr("The file cannot be read.")); return; }
        if (!*cancelled) emit chunk(offset, bytes.size(), QString::fromLatin1(bytes.toBase64()), {});
    }
signals:
    void prepared(qint64 size, QString sha256, QString error);
    void chunk(qint64 offset, qint64 length, QString data, QString error);
};

class RemoteUpload::Reader {
public:
    QThread *thread = new QThread;
    UploadReader *worker = new UploadReader;
    std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
    Reader() {
        worker->cancelled = cancelled; worker->moveToThread(thread);
        thread->setObjectName("iiSocietyHelper::Sync-upload");
        QObject::connect(thread, &QThread::finished, worker, &QObject::deleteLater);
        QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        thread->start();
    }
    ~Reader() {
        *cancelled = true;
        QMetaObject::invokeMethod(worker, [w = worker] { w->file.reset(); QThread::currentThread()->quit(); });
    }
};

RemoteUpload::RemoteUpload(RequestSender send, QObject *parent) : QObject(parent), m_send(std::move(send)) {}
RemoteUpload::~RemoteUpload() {
    // Silent: owners may be partly destroyed. The host also expires idle sessions.
    if (!m_upload.isEmpty()) (void)request({{"op", "uploadAbort"}, {"upload", m_upload}});
}
bool RemoteUpload::busy() const { return bool(m_reader) || !m_request.isEmpty(); }
QString RemoteUpload::request(const QJsonObject &payload) { return m_send ? m_send(m_host, payload) : QString(); }
void RemoteUpload::fail(const QString &message) {
    if (!m_upload.isEmpty()) (void)request({{"op", "uploadAbort"}, {"upload", m_upload}});
    m_reader.reset(); m_request.clear(); m_upload.clear(); m_operation.clear(); m_status = message;
    emit stateChanged(); emit uploadFailed(message);
}
void RemoteUpload::cancel() {
    if (!busy()) return;
    if (!m_upload.isEmpty()) (void)request({{"op", "uploadAbort"}, {"upload", m_upload}});
    m_reader.reset(); m_request.clear(); m_upload.clear(); m_operation.clear(); m_status = tr("Sending was cancelled.");
    emit stateChanged();
}
bool RemoteUpload::upload(const QString &host, const QString &localFile, const QString &remotePath) {
    if (busy() || host.isEmpty() || !m_send || !validRemotePath(remotePath) || !QDir::isAbsolutePath(localFile)) return false;
    m_host = host; m_remotePath = remotePath; m_sent = m_size = m_pending = 0; m_upload.clear(); m_sha256.clear();
    m_operation = "preparing"; m_status = tr("Preparing the file.");
    m_reader = std::make_unique<Reader>();
    const auto cancelled = m_reader->cancelled;
    connect(m_reader->worker, &UploadReader::prepared, this, [this, cancelled](qint64 size, const QString &sha256, const QString &error) {
        if (*cancelled) return;
        if (!error.isEmpty()) { fail(error); return; }
        m_size = size; m_sha256 = sha256; m_operation = "begin";
        m_request = request({{"op", "uploadBegin"}, {"path", m_remotePath}, {"size", QString::number(size)}, {"sha256", sha256}});
        if (m_request.isEmpty()) { fail(tr("The device is not connected.")); return; }
        m_status = tr("Sending the file."); emit stateChanged();
    });
    connect(m_reader->worker, &UploadReader::chunk, this,
        [this, cancelled](qint64 offset, qint64 length, const QString &data, const QString &error) {
            if (*cancelled) return;
            if (!error.isEmpty()) { fail(error); return; }
            if (offset != m_sent) { fail(tr("The transfer is out of order.")); return; }
            m_operation = "chunk"; m_pending = length;
            m_request = request({{"op", "uploadChunk"}, {"upload", m_upload}, {"offset", QString::number(offset)}, {"data", data}});
            if (m_request.isEmpty()) fail(tr("The device is not connected."));
        });
    const auto path = localFile;
    QMetaObject::invokeMethod(m_reader->worker, [w = m_reader->worker, path] { w->prepare(path); });
    emit stateChanged();
    return true;
}
void RemoteUpload::readNext() {
    if (m_sent == m_size) {
        m_operation = "commit";
        m_request = request({{"op", "uploadCommit"}, {"upload", m_upload}});
        if (m_request.isEmpty()) fail(tr("The device is not connected."));
        return;
    }
    const auto offset = m_sent;
    QMetaObject::invokeMethod(m_reader->worker, [w = m_reader->worker, offset] { w->read(offset); });
}
void RemoteUpload::finish() {
    const auto host = m_host, path = m_remotePath;
    m_reader.reset(); m_request.clear(); m_upload.clear(); m_operation.clear(); m_status = tr("The file was sent.");
    emit stateChanged(); emit uploadFinished(host, path);
}
void RemoteUpload::receive(const QString &id, const QJsonObject &result, const QString &transport) {
    Q_UNUSED(transport);
    if (m_request.isEmpty() || id != m_request) return;
    m_request.clear();
    if (!result.value("ok").toBool()) {
        const auto error = result.value("error").toString();
        // Some rejections leave the host session alive (for example an
        // invalid offset). Abort it as well; an already discarded session
        // safely treats that abort as a no-op.
        fail(error == "received_but_index_failed" ? tr("The device received the file but could not register it. Check the destination before retrying.")
             : error == "exists" ? tr("A file with this name already exists on the device.")
             : error == "insufficient_space" ? tr("The device does not have enough free space.")
             : error.isEmpty() ? tr("The device rejected the file.") : error);
        return;
    }
    if (m_operation == "begin") {
        m_upload = result.value("upload").toString();
        if (m_upload.isEmpty()) { fail(tr("The device returned an invalid upload.")); return; }
        readNext(); emit stateChanged(); return;
    }
    if (m_operation == "chunk") {
        bool valid = false; const auto received = result.value("received").toString().toLongLong(&valid);
        if (!valid || received != m_sent + m_pending) { fail(tr("The device acknowledged an unexpected offset.")); return; }
        m_sent = received; m_pending = 0; readNext(); emit stateChanged(); return;
    }
    if (m_operation == "commit") { m_upload.clear(); finish(); }
}
}

#include "RemoteUpload.moc"
