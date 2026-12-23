#pragma once
#include "iiSocietyHelper/Export.h"
#include <iiWebServer.h>
#include <functional>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <memory>

namespace iiSocietyHelper::Sync {
// Same alias as Controller.h; repeated so this header stands alone.
using RequestSender = std::function<QString(const QString &peer, const QJsonObject &payload)>;
// Host side of device-to-device uploads into Files. Operations uploadBegin,
// uploadChunk, uploadCommit and uploadAbort are handled here; every other
// request is forwarded unchanged to `files` (normally filesHandler()). The
// handler runs behind the authenticated peer transport. A session belongs to
// the peer that began it, writes a hidden temporary file in the target folder,
// verifies its size and SHA-256 and publishes it with a no-replace hard link.
// An idle session is removed after 120 seconds even if no further request
// arrives; destroying the last handler copy also releases all sessions.
// If publication succeeds but metadata registration fails, the error is
// received_but_index_failed and path identifies the preserved destination.
// POSIX and Windows hosts; other platforms answer upload_unsupported_platform.
IISOCIETYHELPER_EXPORT iiWebServer::RequestHandler uploadingFilesHandler(const QString &container,
                                                                        iiWebServer::RequestHandler files);

// Client side: sends one regular local file to an authorized device's Files.
// Hashing and reads run on a worker thread; requests and signals stay on the
// owner's thread. The remote path is relative to Files and must not exist.
class IISOCIETYHELPER_EXPORT RemoteUpload final : public QObject {
    Q_OBJECT
public:
    static constexpr qint64 MaximumBytes = qint64(8) * 1024 * 1024 * 1024;
    explicit RemoteUpload(RequestSender send, QObject *parent = nullptr);
    ~RemoteUpload() override;
    bool busy() const;
    QString status() const { return m_status; }
    QString host() const { return m_host; }
    QString remotePath() const { return m_remotePath; }
    qint64 sent() const { return m_sent; }
    qint64 total() const { return m_size; }
    // Returns false without a request when busy or when an argument is invalid.
    bool upload(const QString &host, const QString &localFile, const QString &remotePath);
    void cancel();
    void receive(const QString &id, const QJsonObject &result, const QString &transport);
    // Lexically checks a Files-relative destination, including the Files
    // section prefix in the replica path limit. Does not access the filesystem
    // or promise that the destination is supported or available on the host.
    static bool validRemotePath(const QString &path);
signals:
    void stateChanged();
    void uploadFinished(QString host, QString remotePath);
    void uploadFailed(QString message);
private:
    class Reader;
    void fail(const QString &message);
    void finish();
    void readNext();
    QString request(const QJsonObject &payload);
    RequestSender m_send;
    QString m_status, m_host, m_remotePath, m_request, m_operation, m_upload, m_sha256;
    qint64 m_size = 0, m_sent = 0, m_pending = 0;
    std::unique_ptr<Reader> m_reader;
};
}
