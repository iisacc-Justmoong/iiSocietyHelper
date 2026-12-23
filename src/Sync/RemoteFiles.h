#pragma once
#include "Controller.h"
#include <iiWebServer.h>
#include <QUrl>
#include <QVariantList>

namespace iiSocietyHelper::Sync {
// Remote drive browsing/downloads share the authenticated Society transport.
// This public file service exposes Files only. Full replication is Controller's
// separate, explicitly authorized protocol and includes all nine sections.
// The caller authenticates the peer before invoking the returned handler. A
// create-only write that publishes bytes but cannot register their metadata
// returns received_but_index_failed and the retained destination path; callers
// must inspect that destination before retrying. New files and directories
// must fit the replica's logical path limit including the Files section key;
// existing entries retain the Files service's prior read boundary.
IISOCIETYHELPER_EXPORT iiWebServer::RequestHandler filesHandler(const QString &container);
class IISOCIETYHELPER_EXPORT RemoteFiles final : public QObject {
    Q_OBJECT
public:
    explicit RemoteFiles(RequestSender send, QObject *parent = nullptr);
    ~RemoteFiles() override;
    bool busy() const { return m_download || !m_request.isEmpty(); }
    QString status() const { return m_status; }
    QString host() const { return m_host; }
    QString path() const { return m_path; }
    QString nextCursor() const { return m_cursor; }
    QString transport() const { return m_transport; }
    QVariantList entries() const { return m_entries; }
    // Appends and forwards a cursor only when host, path and cursor match the
    // visible listing's continuation; otherwise starts at the first page.
    // A rejected, failed or malformed continuation retains that cursor and
    // the already received entries; status() reports the failure for retry.
    void browse(const QString &host, const QString &path = {}, const QString &cursor = {});
    // Preserve the existing API's replacement behavior for callers that own
    // their destination and explicitly need atomic replacement.
    void download(const QString &path, const QUrl &destination);
    // Publish only if the destination is still absent at commit time. A
    // concurrent writer wins without having its bytes replaced. The result is
    // reported asynchronously through stateChanged/downloadFinished as usual.
    void downloadNew(const QString &path, const QUrl &destination);
    // Successful read replies require a bounded Base64 string and a boolean
    // end marker, including for an empty file. Invalid replies fail before
    // publication and leave an existing destination unchanged.
    void receive(const QString &id, const QJsonObject &result, const QString &transport);
    void reset();
signals:
    void stateChanged();
    void entriesChanged();
    void downloadFinished(QUrl file);
private:
    void beginDownload(const QString &path, const QUrl &destination, bool exclusive);
    void fail(const QString &message);
    void nextChunk();
    QString request(const QString &peer, const QJsonObject &payload);
    RequestSender m_send;
    QString m_status, m_host, m_path, m_cursor, m_transport;
    QVariantList m_entries;
    QString m_request, m_operation, m_downloadPath, m_version;
    qint64 m_received = 0, m_expected = 0;
    class Download;
    std::unique_ptr<Download> m_download;
};
}
