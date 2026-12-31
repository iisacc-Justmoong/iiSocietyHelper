#pragma once
#include <iiSocietyHelper/Export.h>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <expected>
#include <functional>
#include <memory>
#include <string>

namespace iiSocietyHelper {
// A per-application connection to the daemon-owned iisaccson inference service.
class IISOCIETYHELPER_EXPORT ResidentClient final : public QObject {
    Q_OBJECT
public:
    explicit ResidentClient(QString brokerDirectory = {}, QObject *parent = nullptr);
    ~ResidentClient() override;
    static QString serverAddress(const QString &brokerDirectory);
    /// A default desktop address allows one installed-daemon launch on absence.
    void connectToDaemon();
    /// Use the app's own prompt launcher on the owning event-loop thread.
    /// Empty means probe only. Disconnect cancels pending connection retries.
    void connectToDaemonOnDemand(std::function<std::expected<void,std::string>()> startDaemon);
    void disconnectFromDaemon();
    bool connected() const;
    QString generate(const QJsonArray &messages, const QJsonObject &options = {});
    bool cancel(const QString &requestId);
signals:
    void connectionChanged(bool connected);
    void residentChanged(const QJsonObject &status);
    void generationEvent(const QString &requestId, const QJsonObject &event);
    void requestFailed(const QString &requestId, const QString &error);
private:
    class Private;
    std::unique_ptr<Private> d;
};
}
