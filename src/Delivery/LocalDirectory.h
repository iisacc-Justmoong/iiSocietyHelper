#pragma once
#include <QString>
#include <QElapsedTimer>

namespace iiSocietyHelper::local {
// IPC state belongs to this device, never to a replicated Society drive.
bool validateDirectory(const QString &path, QString *error);

// A value belonging to one open store or one presence generation. Only
// existing, canonical directories are eligible for accelerated checks.
class DirectoryValidation final {
public:
    bool validate(const QString &path, QString *error);
private:
#ifdef Q_OS_MACOS
    QString directory;
    QByteArray stamp;
    QElapsedTimer verified;
#endif
};
}
