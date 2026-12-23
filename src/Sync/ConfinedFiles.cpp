#include <iiFileProviderStorage.h>
#include <iiFileProviderPresentation.h>
#include "ConfinedFiles.h"
#include "FilePresentation_p.h"
#include <DiskImage.h>
#include <TemporaryLease.h>
#include <QCryptographicHash>
#ifdef Q_OS_DARWIN
#include <CommonCrypto/CommonDigest.h>
#include <copyfile.h>
#endif
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QScopeGuard>
#include <QSet>
#include <cerrno>
#include <optional>
#ifdef Q_OS_UNIX
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
#if defined(Q_OS_DARWIN)
#include <stdio.h>
#elif defined(Q_OS_LINUX)
#include <sys/syscall.h>
#endif
#endif

namespace iiSocietyHelper::Sync::detail {
namespace {
#ifdef Q_OS_UNIX
struct Fd { int fd; explicit Fd(int value) : fd(value) {} ~Fd() { if (fd >= 0) ::close(fd); } };
// Both parents are pinned by the caller. The destination must be claimed
// atomically: a prior existence check cannot protect another writer's data.
// If this filesystem or platform cannot guarantee that contract, fail closed.
bool renameWithoutReplacement(int from, const QByteArray &source, int to, const QByteArray &target) {
#if defined(Q_OS_DARWIN)
    return ::renameatx_np(from, source.constData(), to, target.constData(), RENAME_EXCL) == 0;
#elif defined(Q_OS_LINUX) && defined(SYS_renameat2)
    return ::syscall(SYS_renameat2, from, source.constData(), to, target.constData(), 1 /* RENAME_NOREPLACE */) == 0;
#else
    Q_UNUSED(from); Q_UNUSED(source); Q_UNUSED(to); Q_UNUSED(target);
    errno = ENOTSUP;
    return false;
#endif
}
bool removeOwnedPresentation(int parent, const QByteArray &name) {
    const auto preview = QByteArray(".") + name + ".iisacc-preview";
    Fd file(iiFileProvider::native::openFileAt(parent, preview.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0));
    if(file.fd < 0) return errno == ENOENT || errno == ELOOP;
    struct stat state{};
    if(::fstat(file.fd, &state) || !S_ISREG(state.st_mode)) return true;
    if(state.st_size < 0 || std::uint64_t(state.st_size) > iiFileProvider::native::Presentation::maximumDocumentBytes) return true;
    QFile input;
    if(!input.open(file.fd, QIODevice::ReadOnly, QFileDevice::DontCloseHandle)) return false;
    const auto bytes = input.read(qint64(iiFileProvider::native::Presentation::maximumDocumentBytes) + 1);
    if(!ownedPresentation(bytes)) return true;
    struct stat current{};
    if(::fstatat(parent, preview.constData(), &current, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT;
    if(current.st_dev != state.st_dev || current.st_ino != state.st_ino || !S_ISREG(current.st_mode)) return false;
    return ::unlinkat(parent, preview.constData(), 0) == 0 || errno == ENOENT;
}
QString stamp(const struct stat &s) {
#ifdef Q_OS_DARWIN
    const auto time = s.st_mtimespec; const auto change = s.st_ctimespec;
#else
    const auto time = s.st_mtim; const auto change = s.st_ctim;
#endif
    const auto changeToken = iiFileProvider::native::Presentation::normalizeChangeTime(
        std::uint64_t(s.st_dev), std::uint64_t(s.st_ino), change.tv_sec, change.tv_nsec);
    return QString("%1:%2:%3:%4:%5:%6").arg(quint64(s.st_dev)).arg(quint64(s.st_ino)).arg(s.st_size)
        .arg(time.tv_sec).arg(time.tv_nsec).arg(QString::fromStdString(changeToken));
}
// File identity is local to the filesystem and must be paired with a verified
// installation record; matching it alone is not evidence of remote origin.
QString nativeIdentity(const struct stat &s) {
    return QString("%1:%2").arg(quint64(s.st_dev)).arg(quint64(s.st_ino));
}
// A rename updates ctime, but it does not change the file identity, size or
// content modification time. These fields detect ordinary edits while a
// public name is moved into protected recovery.
bool sameObservedFile(const struct stat &before, const struct stat &after) {
#ifdef Q_OS_DARWIN
    const auto a = before.st_mtimespec, b = after.st_mtimespec;
#else
    const auto a = before.st_mtim, b = after.st_mtim;
#endif
    return S_ISREG(after.st_mode) && before.st_dev == after.st_dev && before.st_ino == after.st_ino
        && before.st_size == after.st_size && a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}
qint64 modifiedSeconds(const struct stat &s) {
#ifdef Q_OS_DARWIN
    return s.st_mtimespec.tv_sec;
#else
    return s.st_mtim.tv_sec;
#endif
}
qint64 modifiedNanoseconds(const struct stat &s) {
#ifdef Q_OS_DARWIN
    return s.st_mtimespec.tv_nsec;
#else
    return s.st_mtim.tv_nsec;
#endif
}
bool validContentHash(const QString &value) {
    if (value.size() != 64) return false;
    for (const auto character : value) {
        const auto c = character.unicode();
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}
#endif
bool relative(const QString &path) {
    if (path.size() > 4096 || !path.isValidUtf16() || QDir::isAbsolutePath(path) || path.contains('\\') || path.contains(':') || path.contains(QChar::Null)) return false;
    for (const auto &part : path.split('/')) if (part.isEmpty() || part == "." || part == ".." || part.toUtf8().size() > 255) return false;
    return true;
}
}
bool ConfinedFiles::fail(const QString &message) { error = message; return false; }
#ifndef Q_OS_WIN
std::optional<QString> ConfinedFiles::publicFilesRoot() const {
    if (m_publicFilesResolver) return m_publicFilesResolver(root);
    if (const auto files = iiSocietyContainer::DiskImage::filesRoot(root.toStdString()))
        return QString::fromStdString(files->string());
    return std::nullopt;
}
bool ConfinedFiles::open(const QString &path) {
    root.clear(); error.clear();
#ifdef Q_OS_UNIX
    const QFileInfo info(path); struct stat s{};
    if (!QDir::isAbsolutePath(path) || !info.isDir() || info.isSymLink() || info.canonicalFilePath() != QDir::cleanPath(path)
        || ::lstat(QFile::encodeName(path).constData(), &s) != 0 || !S_ISDIR(s.st_mode)) return fail("container_unavailable");
    root = info.canonicalFilePath(); m_device = s.st_dev; m_inode = s.st_ino;
    m_publicFiles.reset();
    if (const auto files = publicFilesRoot()) {
        m_publicFiles = std::make_unique<ConfinedFiles>();
        if (!m_publicFiles->open(*files)) return fail("files_volume_unavailable");
    }
    if (!m_publicFiles && QFileInfo::exists(root + "/.society-disk.plist")) return fail("files_volume_unavailable");
    return true;
#else
    Q_UNUSED(path); return fail("native_sync_filesystem_unsupported_platform");
#endif
}
bool ConfinedFiles::intact() {
    if (cancelled && cancelled()) return fail("cancelled");
    if (m_publicFiles) {
        const auto files = publicFilesRoot();
        if (!files || *files != m_publicFiles->root || !m_publicFiles->intact())
            return fail("files_volume_replaced_or_unavailable");
    }
#ifdef Q_OS_UNIX
    struct stat s{};
    if (!root.isEmpty() && ::lstat(QFile::encodeName(root).constData(), &s) == 0 && S_ISDIR(s.st_mode)
        && quint64(s.st_dev) == m_device && quint64(s.st_ino) == m_inode) return true;
#endif
    return fail("container_replaced_or_unavailable");
}
int ConfinedFiles::openAt(const QString &path, int flags, bool parents) {
#ifdef Q_OS_UNIX
    if (!intact() || (!path.isEmpty() && !relative(path))) { errno = EINVAL; fail("invalid_path"); return -1; }
    if (m_publicFiles && (path == "Files" || path.startsWith("Files/"))) {
        const auto fd = m_publicFiles->openAt(path == "Files" ? QString() : path.mid(6), flags, parents);
        if (fd < 0) error = m_publicFiles->error;
        return fd;
    }
    int fd = iiFileProvider::native::openFile(QFile::encodeName(root).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { fail("container_unavailable"); return -1; }
    struct stat s{};
    if (::fstat(fd, &s) || quint64(s.st_dev) != m_device || quint64(s.st_ino) != m_inode) { ::close(fd); fail("container_replaced"); return -1; }
    if (path.isEmpty()) return fd;
    const auto parts = path.split('/');
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const auto name = QFile::encodeName(parts[i]); const bool last = i + 1 == parts.size();
        if (parents && !last) iiFileProvider::native::makeDirectoryAt(fd, name.constData(), 0700);
        const int next = iiFileProvider::native::openFileAt(fd, name.constData(), (last ? flags : O_RDONLY | O_DIRECTORY)
            | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        ::close(fd); fd = next;
        if (fd < 0) { fail("path_unavailable_or_redirected"); return -1; }
    }
    return fd;
#else
    Q_UNUSED(path); Q_UNUSED(flags); Q_UNUSED(parents); fail("native_sync_filesystem_unsupported_platform"); return -1;
#endif
}
int ConfinedFiles::parent(const QString &path, bool create) {
#ifdef Q_OS_UNIX
    if (!relative(path)) { errno = EINVAL; fail("invalid_path"); return -1; }
    const auto name = path.contains('/') ? path.left(path.lastIndexOf('/')) : QString();
    if (create && !name.isEmpty() && !mkdir(name)) return -1;
    return openAt(name, O_RDONLY | O_DIRECTORY);
#else
    Q_UNUSED(path); Q_UNUSED(create); return -1;
#endif
}
bool ConfinedFiles::state(const QString &path, FileState *value) {
    *value = {};
#ifdef Q_OS_UNIX
    if (path == "Files" && m_publicFiles) {
        if (!intact()) return false;
        struct stat s{};
        if (::lstat(QFile::encodeName(m_publicFiles->root).constData(), &s)) return fail("files_volume_unavailable");
        value->kind = "directory"; value->stamp = stamp(s); value->identity = nativeIdentity(s); return true;
    }
    Fd directory(parent(path, false));
    if (directory.fd < 0) {
        if (errno == ENOENT && intact()) { error.clear(); value->kind = "deleted"; return true; }
        return false;
    }
    struct stat s{};
    if (::fstatat(directory.fd, QFile::encodeName(path.section('/', -1)).constData(), &s, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) { value->kind = "deleted"; return true; }
        return fail("stat_failed");
    }
    if (!S_ISREG(s.st_mode) && !S_ISDIR(s.st_mode)) return fail("symlink_or_special_file");
    value->kind = S_ISDIR(s.st_mode) ? "directory" : "file";
    value->stamp = stamp(s); value->size = S_ISREG(s.st_mode) ? s.st_size : 0;
    value->identity = nativeIdentity(s); return true;
#else
    Q_UNUSED(path); return false;
#endif
}
QStringList ConfinedFiles::list(const QString &path, bool *ok) {
    *ok = false; QStringList names;
#ifdef Q_OS_UNIX
    const int fd = openAt(path, O_RDONLY | O_DIRECTORY); if (fd < 0) return {};
    DIR *dir = ::fdopendir(fd); if (!dir) { ::close(fd); fail("directory_unavailable"); return {}; }
    errno = 0;
    while (const auto *entry = ::readdir(dir)) {
        const QByteArray name(entry->d_name); if (name == "." || name == "..") continue;
        if (path == "Files" && m_publicFiles && (name == ".Spotlight-V100" || name == ".fseventsd"
            || name == ".Trashes" || name == ".TemporaryItems" || name == ".DocumentRevisions-V100"
            || name == ".DS_Store")) continue;
        const auto text = QFile::decodeName(name);
        if (!relative(text) || QFile::encodeName(text) != name) { ::closedir(dir); fail("unsupported_filename"); return {}; }
        names.append(text);
    }
    const bool readOk = errno == 0; ::closedir(dir);
    if (!readOk) { fail("directory_read_failed"); return {}; }
    if (path.isEmpty() && m_publicFiles && !names.contains("Files")) names.append("Files");
    names.sort(); *ok = true;
#else
    Q_UNUSED(path);
#endif
    return names;
}
QByteArray ConfinedFiles::read(const QString &path, qint64 offset, qint64 length, const QString &expected) {
    error.clear();
#ifdef Q_OS_UNIX
    Fd fd(openAt(path, O_RDONLY)); struct stat s{};
    if (fd.fd < 0 || ::fstat(fd.fd, &s) || !S_ISREG(s.st_mode)) { fail("not_file"); return {}; }
    const auto before = stamp(s);
    if ((!expected.isEmpty() && expected != before) || offset < 0 || offset > s.st_size || length < 0 || length > 1024 * 1024) { fail("file_changed_or_invalid_offset"); return {}; }
    QByteArray bytes(qMin(length, s.st_size - offset), Qt::Uninitialized);
    const auto count = ::pread(fd.fd, bytes.data(), bytes.size(), offset);
    if (count < 0 || ::fstat(fd.fd, &s) || stamp(s) != before) { fail("file_changed"); return {}; }
    bytes.resize(count); return bytes;
#else
    Q_UNUSED(path); Q_UNUSED(offset); Q_UNUSED(length); Q_UNUSED(expected); fail("unsupported_filesystem"); return {};
#endif
}
QString ConfinedFiles::hash(const QString &path, const QString &expected) {
    error.clear();
#ifdef Q_OS_UNIX
    Fd fd(openAt(path, O_RDONLY)); struct stat s{};
    if (fd.fd < 0 || ::fstat(fd.fd, &s) || !S_ISREG(s.st_mode)) { fail("not_file"); return {}; }
    const auto before = stamp(s);
    if (!expected.isEmpty() && expected != before) { fail("file_changed"); return {}; }
#ifdef Q_OS_DARWIN
    // CommonCrypto uses the platform's SHA implementation. The Qt distribution
    // used by our Apple builds otherwise hashes large models in software.
    CC_SHA256_CTX hash;
    if (!CC_SHA256_Init(&hash)) { fail("hash_initialization_failed"); return {}; }
#else
    QCryptographicHash hash(QCryptographicHash::Sha256);
#endif
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    qint64 processed = 0;
    if (hashProgress) hashProgress(path, 0, s.st_size);
    while (true) {
        if (cancelled && cancelled()) { fail("cancelled"); return {}; }
        const auto size = ::read(fd.fd, buffer.data(), buffer.size());
        if (size < 0) { fail("read_failed"); return {}; }
        if (!size) break;
#ifdef Q_OS_DARWIN
        if (!CC_SHA256_Update(&hash, buffer.constData(), CC_LONG(size))) { fail("hash_update_failed"); return {}; }
#else
        hash.addData(QByteArrayView(buffer.constData(), size));
#endif
        processed += size;
        if (hashProgress) hashProgress(path, processed, s.st_size);
    }
    if (::fstat(fd.fd, &s) || stamp(s) != before) { fail("file_changed"); return {}; }
#ifdef Q_OS_DARWIN
    QByteArray result(CC_SHA256_DIGEST_LENGTH, Qt::Uninitialized);
    if (!CC_SHA256_Final(reinterpret_cast<unsigned char *>(result.data()), &hash)) { fail("hash_finalization_failed"); return {}; }
    return QString::fromLatin1(result.toHex());
#else
    return QString::fromLatin1(hash.result().toHex());
#endif
#else
    Q_UNUSED(path); Q_UNUSED(expected); fail("unsupported_filesystem"); return {};
#endif
}
bool ConfinedFiles::mkdir(const QString &path) {
#ifdef Q_OS_UNIX
    if (!relative(path)) return fail("invalid_path");
    QString prefix;
    for (const auto &part : path.split('/')) {
        if (prefix.isEmpty() && part == "Files" && m_publicFiles) {
            if (!intact()) return false;
            prefix = "Files"; continue;
        }
        Fd dir(openAt(prefix, O_RDONLY | O_DIRECTORY)); if (dir.fd < 0) return false;
        if (iiFileProvider::native::makeDirectoryAt(dir.fd, QFile::encodeName(part).constData(), 0700) && errno != EEXIST) return fail("mkdir_failed");
        prefix += (prefix.isEmpty() ? "" : "/") + part;
        Fd check(openAt(prefix, O_RDONLY | O_DIRECTORY)); if (check.fd < 0) return false;
    }
    return true;
#else
    Q_UNUSED(path); return false;
#endif
}
bool ConfinedFiles::append(const QString &path, qint64 offset, const QByteArray &bytes) {
#ifdef Q_OS_UNIX
    Fd fd(openAt(path, O_RDWR | O_CREAT)); struct stat s{};
    if (fd.fd < 0 || ::fstat(fd.fd, &s) || !S_ISREG(s.st_mode)) return fail("transfer_unavailable");
    if (offset < 0 || offset > s.st_size) return fail("invalid_offset");
    if (offset < s.st_size) {
        if (offset + bytes.size() > s.st_size) return fail("overlapping_chunk");
        QByteArray previous(bytes.size(), Qt::Uninitialized);
        return (::pread(fd.fd, previous.data(), previous.size(), offset) == bytes.size() && previous == bytes) || fail("different_chunk_retry");
    }
    qint64 done = 0;
    while (done < bytes.size()) {
        if (cancelled && cancelled()) return fail("cancelled");
        const auto n = ::pwrite(fd.fd, bytes.data() + done, bytes.size() - done, offset + done);
        if (n <= 0) return fail("write_failed"); done += n;
    }
    return ::fsync(fd.fd) == 0 || fail("flush_failed");
#else
    Q_UNUSED(path); Q_UNUSED(offset); Q_UNUSED(bytes); return false;
#endif
}
bool ConfinedFiles::preserve(const QString &path, const QString &copy) {
#ifdef Q_OS_UNIX
    Fd source(parent(path, false)), dest(parent(copy, true));
    if (source.fd < 0 || dest.fd < 0) return false;
    struct stat s{}; const auto name = QFile::encodeName(path.section('/', -1));
    if (::fstatat(source.fd, name.constData(), &s, AT_SYMLINK_NOFOLLOW) || !S_ISREG(s.st_mode)) return fail("not_file");
    if (::linkat(source.fd, name.constData(), dest.fd, QFile::encodeName(copy.section('/', -1)).constData(), 0)) {
#ifdef Q_OS_MACOS
        if (errno != EXDEV) return fail("preserve_failed");
        Fd input(openAt(path, O_RDONLY));
        Fd output(openAt(copy, O_WRONLY | O_CREAT | O_EXCL));
        struct stat after{};
        if (input.fd < 0 || output.fd < 0 || ::fcopyfile(input.fd, output.fd, nullptr, COPYFILE_ALL)
            || ::fstat(input.fd, &after) || stamp(after) != stamp(s) || ::fsync(output.fd)) {
            if (output.fd >= 0) ::unlinkat(dest.fd, QFile::encodeName(copy.section('/', -1)).constData(), 0);
            return fail("preserve_failed");
        }
#else
        return fail("preserve_failed");
#endif
    }
    return ::fsync(dest.fd) == 0 || fail("flush_failed");
#else
    Q_UNUSED(path); Q_UNUSED(copy); return false;
#endif
}
bool ConfinedFiles::install(const QString &source, const QString &target, const QString &expectedSourceStamp,
                            FileState *verified, const FileState *expectedTarget) {
#ifdef Q_OS_UNIX
    if (verified) *verified = {};
    if (verified && expectedSourceStamp.isEmpty()) return fail("verified_install_requires_source_stamp");
    if (!intact()) return false;
    Fd from(parent(source, false)), to(parent(target, true)); if (from.fd < 0 || to.fd < 0) return false;
    const auto sourceName = QFile::encodeName(source.section('/', -1));
    Fd pinned(::openat(from.fd, sourceName.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat pinnedBefore{}, sourceNamed{}, fromDirectory{}, toDirectory{};
    if (pinned.fd < 0 || ::fstat(pinned.fd, &pinnedBefore) || !S_ISREG(pinnedBefore.st_mode)
        || ::fstatat(from.fd, sourceName.constData(), &sourceNamed, AT_SYMLINK_NOFOLLOW)
        || !sameObservedFile(pinnedBefore, sourceNamed) || stamp(pinnedBefore) != stamp(sourceNamed)
        || (!expectedSourceStamp.isEmpty() && stamp(pinnedBefore) != expectedSourceStamp)
        || ::fstat(from.fd, &fromDirectory) || ::fstat(to.fd, &toDirectory)) return fail("install_source_changed");
    const auto name = QFile::encodeName(target.section('/', -1)); struct stat s{};
    const bool targetExists = ::fstatat(to.fd, name.constData(), &s, AT_SYMLINK_NOFOLLOW) == 0;
    if (!targetExists && errno != ENOENT) return fail("target_unavailable");
    if (targetExists && !S_ISREG(s.st_mode)) return fail("target_is_not_file");
    if (targetExists && s.st_dev == pinnedBefore.st_dev && s.st_ino == pinnedBefore.st_ino) return fail("install_source_is_target");
    if (expectedTarget && (expectedTarget->kind != (targetExists ? QStringLiteral("file") : QStringLiteral("deleted"))
        || (targetExists && expectedTarget->stamp != stamp(s)))) return fail("publication_target_changed");
    const auto targetHash = expectedTarget ? expectedTarget->contentHash : QString();
    if (!targetHash.isEmpty() && (!targetExists || !validContentHash(targetHash))) return fail("invalid_publication_target_hash");
    const auto quietHash = [&](const QString &path, const QString &expected) {
        auto previous = std::move(hashProgress);
        const auto restoreProgress = qScopeGuard([&] { hashProgress = std::move(previous); });
        return hash(path, expected);
    };

    // Cross-volume copies are staged on the destination volume while the
    // public name is still intact. A stage is removed only if its pinned inode
    // still owns the private name; an independently replaced name survives.
    const bool copiedAcrossVolumes = fromDirectory.st_dev != toDirectory.st_dev;
    const auto operation = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto stage = target.left(target.lastIndexOf('/') + 1) + ".society-install-" + operation;
    const auto stageName = QFile::encodeName(stage.section('/', -1));
    std::optional<iiFileProvider::TemporaryLease> temporaryLease;
    std::unique_ptr<Fd> staged;
    bool stageCreated = false, retainStage = false;
    const auto cleanupStage = qScopeGuard([&] {
        if (!stageCreated || retainStage || !staged || staged->fd < 0) return;
        struct stat held{}, named{};
        if (!::fstat(staged->fd, &held) && !::fstatat(to.fd, stageName.constData(), &named, AT_SYMLINK_NOFOLLOW)
            && held.st_dev == named.st_dev && held.st_ino == named.st_ino) {
            (void)::unlinkat(to.fd, stageName.constData(), 0); (void)::fsync(to.fd);
        }
    });
    if (copiedAcrossVolumes) {
#ifdef Q_OS_MACOS
        const auto parentPath = target.left(target.lastIndexOf('/'));
        const auto temporaryDirectory = m_publicFiles && (parentPath == "Files" || parentPath.startsWith("Files/"))
            ? QDir(m_publicFiles->root).filePath(parentPath == "Files" ? QString() : parentPath.mid(6))
            : QDir(root).filePath(parentPath);
        try {
            temporaryLease.emplace(std::filesystem::path(temporaryDirectory.toStdU16String()),
                iiFileProvider::TemporaryLease::Mode::Shared);
        } catch (...) { return fail("temporary_area_unavailable"); }
        if (!temporaryLease->locked()) return fail("temporary_area_unavailable");
        if (!preserve(source, stage)) return false;
        staged = std::make_unique<Fd>(::openat(to.fd, stageName.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (staged->fd < 0) return fail("install_stage_unavailable");
        stageCreated = true;
        struct stat stageState{};
        if (::fstat(staged->fd, &stageState) || !S_ISREG(stageState.st_mode)) return fail("install_stage_unavailable");
        const auto sourceHash = quietHash(source, stamp(pinnedBefore));
        if (sourceHash.isEmpty()) return false;
        const auto stageHash = quietHash(stage, stamp(stageState));
        if (stageHash.isEmpty()) return false;
        if (stageHash != sourceHash) return fail("install_stage_corrupt");
#else
        return fail("publication_cross_volume_unsupported");
#endif
    }

    const auto publishDirectory = copiedAcrossVolumes ? to.fd : from.fd;
    const auto publishName = copiedAcrossVolumes ? stageName : sourceName;
    const auto publishPath = copiedAcrossVolumes ? stage : source;
    const auto publishHandle = copiedAcrossVolumes ? staged->fd : pinned.fd;
    struct stat publishBefore{};
    if (::fstat(publishHandle, &publishBefore) || !S_ISREG(publishBefore.st_mode)) return fail("install_source_changed");

    std::unique_ptr<Fd> pendingDirectory, recoveryDirectory, backupDirectory, marker;
    QByteArray markerName, backupName;
    QString claimedStamp;
    bool markerCreated = false, targetMoved = false;
    const auto eraseUnclaimedMarker = qScopeGuard([&] {
        if (!markerCreated || targetMoved || !marker || marker->fd < 0 || !pendingDirectory) return;
        struct stat held{}, named{};
        if (!::fstat(marker->fd, &held) && !::fstatat(pendingDirectory->fd, markerName.constData(), &named, AT_SYMLINK_NOFOLLOW)
            && held.st_dev == named.st_dev && held.st_ino == named.st_ino) {
            (void)::unlinkat(pendingDirectory->fd, markerName.constData(), 0); (void)::fsync(pendingDirectory->fd);
        }
    });
    const auto restore = [&] {
        if (!targetMoved || !backupDirectory) return true;
        if (!renameWithoutReplacement(backupDirectory->fd, backupName, to.fd, name)) return false;
        const bool durable = ::fsync(backupDirectory->fd) == 0 && ::fsync(to.fd) == 0;
        if (durable) { targetMoved = false; retainStage = false; }
        return durable;
    };
    const auto abortAfterMove = [&](const QString &reason) {
        return restore() ? fail(reason) : fail("publication_recovery_required");
    };

    if (targetExists) {
        if (!mkdir(".society-sync/pending-publications") || !mkdir(".society-sync/recovery")) return false;
        pendingDirectory = std::make_unique<Fd>(openAt(".society-sync/pending-publications", O_RDONLY | O_DIRECTORY));
        recoveryDirectory = std::make_unique<Fd>(openAt(".society-sync/recovery", O_RDONLY | O_DIRECTORY));
        Fd control(openAt(".society-sync", O_RDONLY | O_DIRECTORY));
        if (pendingDirectory->fd < 0 || recoveryDirectory->fd < 0 || control.fd < 0 || ::fsync(control.fd))
            return fail("publication_recovery_unavailable");
        struct stat recoveryState{};
        if (::fstat(recoveryDirectory->fd, &recoveryState)) return fail("publication_recovery_unavailable");
        QString backup = ".society-sync/recovery/" + operation;
        if (recoveryState.st_dev != toDirectory.st_dev) {
            if (!target.contains('/')) return fail("publication_cross_volume_recovery_unsupported");
            const auto directory = target.section('/', 0, 0) + "/.society-recovery";
            if (!mkdir(directory)) return false;
            Fd directoryParent(parent(directory, false));
            if (directoryParent.fd < 0 || ::fsync(directoryParent.fd)) return fail("publication_recovery_unavailable");
            backup = directory + '/' + operation;
        }
        backupDirectory = std::make_unique<Fd>(parent(backup, false));
        struct stat backupState{};
        if (backupDirectory->fd < 0 || ::fstat(backupDirectory->fd, &backupState)
            || backupState.st_dev != toDirectory.st_dev) return fail("publication_cross_volume_recovery_unsupported");
        markerName = QFile::encodeName(operation + ".json"); backupName = QFile::encodeName(operation);
        const auto record = QJsonDocument(QJsonObject{{"format", "iiSocietyHelper.ProtectedInstall"}, {"schema", 2},
            {"path", target}, {"backup", backup}, {"source", source}, {"publish", publishPath},
            {"publishIdentity", nativeIdentity(publishBefore)}, {"targetIdentity", nativeIdentity(s)},
            {"targetSize", QString::number(s.st_size)}, {"targetModifiedSeconds", QString::number(modifiedSeconds(s))},
            {"targetModifiedNanoseconds", QString::number(modifiedNanoseconds(s))},
            {"targetHash", targetHash},
            {"savedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}}).toJson(QJsonDocument::Compact);
        if (record.size() > 65536) return fail("publication_recovery_record_too_large");
        marker = std::make_unique<Fd>(::openat(pendingDirectory->fd, markerName.constData(),
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (marker->fd < 0) return fail("publication_recovery_unavailable");
        markerCreated = true;
        qint64 written = 0;
        while (written < record.size()) {
            const auto count = ::write(marker->fd, record.constData() + written, record.size() - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return fail("publication_recovery_unavailable");
            written += count;
        }
        if (::fsync(marker->fd) || ::fsync(pendingDirectory->fd)) return fail("flush_failed");
        // Claim the actual current destination without replacement. If an
        // editor saved after our observation, restore that exact file instead
        // of publishing over it or misidentifying an earlier backup.
        if (!intact()) return false;
        if (!renameWithoutReplacement(to.fd, name, backupDirectory->fd, backupName))
            return fail(errno == EEXIST || errno == ENOENT ? "publication_target_changed" : "publication_atomic_rename_unavailable");
        targetMoved = true; retainStage = copiedAcrossVolumes;
        if (::fsync(to.fd) || ::fsync(backupDirectory->fd)) return abortAfterMove("flush_failed");
        if (!intact()) return abortAfterMove(error);
        struct stat claimed{};
        if (::fstatat(backupDirectory->fd, backupName.constData(), &claimed, AT_SYMLINK_NOFOLLOW)
            || !sameObservedFile(s, claimed)) return abortAfterMove("publication_target_changed");
        claimedStamp = stamp(claimed);
        if (!targetHash.isEmpty()) {
            const auto actual = quietHash(backup, claimedStamp);
            if (actual.isEmpty()) return abortAfterMove(error.isEmpty() ? QStringLiteral("publication_target_changed") : error);
            if (actual != targetHash) return abortAfterMove("publication_target_changed");
        }
    }

    // A newly created destination is never replaced. If an editor saved while
    // the previous name was claimed, both its file and the backup remain.
    if (!intact()) return targetMoved ? abortAfterMove(error) : false;
    struct stat held{}, named{}, publishHeld{}, publishNamed{};
    if (::fstat(pinned.fd, &held) || ::fstatat(from.fd, sourceName.constData(), &named, AT_SYMLINK_NOFOLLOW)
        || !sameObservedFile(pinnedBefore, held) || !sameObservedFile(held, named)
        || stamp(held) != stamp(pinnedBefore) || stamp(named) != stamp(pinnedBefore)
        || ::fstat(publishHandle, &publishHeld) || ::fstatat(publishDirectory, publishName.constData(), &publishNamed, AT_SYMLINK_NOFOLLOW)
        || !sameObservedFile(publishBefore, publishHeld) || !sameObservedFile(publishHeld, publishNamed)
        || stamp(publishHeld) != stamp(publishBefore) || stamp(publishNamed) != stamp(publishBefore))
        return targetMoved ? abortAfterMove("install_source_changed") : fail("install_source_changed");
    if (!renameWithoutReplacement(publishDirectory, publishName, to.fd, name)) {
        const auto reason = errno == EEXIST || errno == ENOENT ? QStringLiteral("publication_target_changed")
                                                              : QStringLiteral("publication_atomic_rename_unavailable");
        return targetMoved ? abortAfterMove(reason) : fail(reason);
    }
    stageCreated = false;
    if (::fsync(to.fd) || ::fsync(publishDirectory)) return fail("publication_recovery_required");
    if (targetExists && !intact()) return fail("publication_recovery_required");
    if (targetExists) {
        struct stat retained{};
        if (::fstatat(backupDirectory->fd, backupName.constData(), &retained, AT_SYMLINK_NOFOLLOW)
            || !sameObservedFile(s, retained) || stamp(retained) != claimedStamp) return fail("publication_recovery_required");
        // The permanent recovery record is published only after both names are
        // durable. A crash before this point leaves the pending record intact.
        if (!renameWithoutReplacement(pendingDirectory->fd, markerName, recoveryDirectory->fd, markerName)
            || ::fsync(pendingDirectory->fd) || ::fsync(recoveryDirectory->fd)) return fail("publication_recovery_required");
    }
    if (copiedAcrossVolumes) {
        struct stat sourceAfter{}, sourcePath{};
        if (!::fstat(pinned.fd, &sourceAfter) && !::fstatat(from.fd, sourceName.constData(), &sourcePath, AT_SYMLINK_NOFOLLOW)
            && sourceAfter.st_dev == sourcePath.st_dev && sourceAfter.st_ino == sourcePath.st_ino
            && stamp(sourceAfter) == stamp(pinnedBefore) && stamp(sourcePath) == stamp(pinnedBefore)) {
            (void)::unlinkat(from.fd, sourceName.constData(), 0); (void)::fsync(from.fd);
        }
    }
    if (verified && !copiedAcrossVolumes) {
        struct stat held{}, named{};
        if (::fstat(pinned.fd, &held) || ::fstatat(to.fd, name.constData(), &named, AT_SYMLINK_NOFOLLOW)
            || !S_ISREG(named.st_mode) || held.st_dev != named.st_dev || held.st_ino != named.st_ino
            || stamp(held) != stamp(named)) return fail("installed_file_changed");
        *verified = {QStringLiteral("file"), stamp(named), named.st_size, nativeIdentity(named)};
    }
    return true;
#else
    Q_UNUSED(source); Q_UNUSED(target); Q_UNUSED(expectedSourceStamp); Q_UNUSED(verified); Q_UNUSED(expectedTarget); return false;
#endif
}
bool ConfinedFiles::recoverPendingInstallations() {
#ifdef Q_OS_UNIX
    // Only an authenticated container owner holding its operation lock may
    // resolve these private records. Unknown or ambiguous evidence remains in
    // place; no recovery action follows symlinks or replaces a current name.
    FileState directory;
    const QString pendingPath = ".society-sync/pending-publications";
    if (!state(pendingPath, &directory)) return false;
    if (directory.kind == "deleted") return true;
    if (directory.kind != "directory") return fail("publication_recovery_required");
    bool listed = false; const auto names = list(pendingPath, &listed);
    if (!listed) return false;
    if (names.isEmpty()) return true;
    Fd pending(openAt(pendingPath, O_RDONLY | O_DIRECTORY));
    Fd recovery(openAt(".society-sync/recovery", O_RDONLY | O_DIRECTORY));
    if (pending.fd < 0 || recovery.fd < 0) return fail("publication_recovery_required");
    for (const auto &name : names) {
        if (!name.endsWith(".json")) return fail("publication_recovery_required");
        const auto operation = name.left(name.size() - 5);
        const QUuid id(operation);
        if (id.isNull() || id.toString(QUuid::WithoutBraces) != operation) return fail("publication_recovery_required");
        const auto markerName = QFile::encodeName(name);
        Fd marker(::openat(pending.fd, markerName.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        struct stat markerBefore{}, markerAfter{}, markerNamed{};
        if (marker.fd < 0 || ::fstat(marker.fd, &markerBefore) || !S_ISREG(markerBefore.st_mode)
            || markerBefore.st_size < 2 || markerBefore.st_size > 65536) return fail("publication_recovery_required");
        QByteArray bytes(qsizetype(markerBefore.st_size), Qt::Uninitialized);
        qint64 offset = 0;
        while (offset < bytes.size()) {
            const auto count = ::pread(marker.fd, bytes.data() + offset, bytes.size() - offset, offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return fail("publication_recovery_required");
            offset += count;
        }
        if (::fstat(marker.fd, &markerAfter) || stamp(markerBefore) != stamp(markerAfter)) return fail("publication_recovery_required");
        QJsonParseError parse; const auto document = QJsonDocument::fromJson(bytes, &parse);
        if (parse.error != QJsonParseError::NoError || !document.isObject()) return fail("publication_recovery_required");
        const auto record = document.object();
        const bool removal = record.value("format") == "iiSocietyHelper.ProtectedRemove";
        QSet<QString> allowed{"format", "schema", "path", "backup", "targetIdentity", "targetSize",
            "targetModifiedSeconds", "targetModifiedNanoseconds", "savedAt"};
        const auto schema = record.value("schema").toInt();
        if (removal) allowed.insert("targetHash");
        else {
            allowed.insert("source"); allowed.insert("publish"); allowed.insert("publishIdentity");
            if (schema == 2) allowed.insert("targetHash");
        }
        const auto keys = record.keys();
        if (QSet<QString>(keys.begin(), keys.end()) != allowed || record.value("schema") != schema
            || (removal ? schema != 1 : (record.value("format") != "iiSocietyHelper.ProtectedInstall" || (schema != 1 && schema != 2)))
            || ((removal || schema == 2) && !record.value("targetHash").isString()))
            return fail("publication_recovery_required");
        for (const auto *field : {"path", "backup", "targetIdentity", "targetSize",
                                  "targetModifiedSeconds", "targetModifiedNanoseconds", "savedAt"})
            if (!record.value(field).isString()) return fail("publication_recovery_required");
        if (!removal) for (const auto *field : {"source", "publish", "publishIdentity"})
            if (!record.value(field).isString()) return fail("publication_recovery_required");
        const auto target = record.value("path").toString(), backup = record.value("backup").toString();
        const auto source = record.value("source").toString(), publish = record.value("publish").toString();
        const auto targetHash = record.value("targetHash").toString();
        const auto expectedBackup = ".society-sync/recovery/" + operation;
        const auto externalBackup = target.section('/', 0, 0) + "/.society-recovery/" + operation;
        const auto stage = target.left(target.lastIndexOf('/') + 1) + ".society-install-" + operation;
        if (!relative(target) || detail::indexControlPath(target)
            || (backup != expectedBackup && (!target.contains('/') || backup != externalBackup))
            || (!removal && (!relative(source) || !relative(publish) || (publish != source && publish != stage)
                             || record.value("publishIdentity").toString().isEmpty()))
            || record.value("targetIdentity").toString().isEmpty() || (!targetHash.isEmpty() && !validContentHash(targetHash)))
            return fail("publication_recovery_required");
        if (removal && !validContentHash(targetHash)) return fail("publication_recovery_required");
        bool sizeOk = false, secondsOk = false, nanosOk = false;
        const auto size = record.value("targetSize").toString().toLongLong(&sizeOk);
        const auto seconds = record.value("targetModifiedSeconds").toString().toLongLong(&secondsOk);
        const auto nanos = record.value("targetModifiedNanoseconds").toString().toLongLong(&nanosOk);
        if (!sizeOk || size < 0 || !secondsOk || !nanosOk || nanos < 0 || nanos >= 1000000000)
            return fail("publication_recovery_required");
        Fd destination(parent(target, false)), saved(parent(backup, false));
        if (destination.fd < 0 || saved.fd < 0) return fail("publication_recovery_required");
        const auto targetName = QFile::encodeName(target.section('/', -1));
        const auto backupName = QFile::encodeName(operation);
        struct stat current{}, old{};
        const bool currentExists = ::fstatat(destination.fd, targetName.constData(), &current, AT_SYMLINK_NOFOLLOW) == 0;
        if (!currentExists && errno != ENOENT) return fail("publication_recovery_required");
        const bool oldExists = ::fstatat(saved.fd, backupName.constData(), &old, AT_SYMLINK_NOFOLLOW) == 0;
        if (!oldExists && errno != ENOENT) return fail("publication_recovery_required");
        bool candidatePresent = removal;
        if (!removal) {
            FileState candidate;
            if (!state(publish, &candidate)) return fail("publication_recovery_required");
            candidatePresent = candidate.kind == "file" && candidate.identity == record.value("publishIdentity").toString();
        }
        const auto markerIntact = [&] {
            return ::fstat(marker.fd, &markerAfter) == 0
                && ::fstatat(pending.fd, markerName.constData(), &markerNamed, AT_SYMLINK_NOFOLLOW) == 0
                && markerAfter.st_dev == markerNamed.st_dev && markerAfter.st_ino == markerNamed.st_ino
                && stamp(markerAfter) == stamp(markerBefore) && stamp(markerNamed) == stamp(markerBefore);
        };
        const auto discardMarker = [&] {
            return markerIntact() && ::unlinkat(pending.fd, markerName.constData(), 0) == 0 && ::fsync(pending.fd) == 0;
        };
        if (!oldExists) {
            if (!currentExists || !candidatePresent || !discardMarker()) return fail("publication_recovery_required");
            continue;
        }
        if (!S_ISREG(old.st_mode)) return fail("publication_recovery_required");
        if (!currentExists) {
            // For an install, the incoming inode must still be staged. For a
            // removal, a pending marker means the deletion was not finalized.
            // Never replace an independently created destination while restoring.
            if (!candidatePresent || !markerIntact()
                || !renameWithoutReplacement(saved.fd, backupName, destination.fd, targetName)
                || ::fsync(saved.fd) || ::fsync(destination.fd) || !discardMarker())
                return fail("publication_recovery_required");
            continue;
        }
        // If the captured file differs from the original observation, expose
        // it as a no-clobber conflict before allowing the ordinary scanner to
        // resume. The protected backup remains independently addressable.
        bool changed = nativeIdentity(old) != record.value("targetIdentity").toString()
            || old.st_size != size || modifiedSeconds(old) != seconds || modifiedNanoseconds(old) != nanos;
        if (!targetHash.isEmpty()) {
            auto previous = std::move(hashProgress);
            const auto restoreProgress = qScopeGuard([&] { hashProgress = std::move(previous); });
            const auto actual = hash(backup, stamp(old));
            if (actual.isEmpty()) return fail("publication_recovery_required");
            changed = changed || actual != targetHash;
        }
        if (changed) {
            auto base = target.section('/', -1);
            const auto parentPath = target.left(target.lastIndexOf('/') + 1);
            if (base.toUtf8().size() > 200 || (parentPath + base + ".sync-conflict-" + operation).size() > maximumPublicSyncPathUnits)
                base = "file";
            if ((parentPath + base + ".sync-conflict-" + operation).size() > maximumPublicSyncPathUnits)
                return fail("publication_recovery_required");
            const auto conflictName = QFile::encodeName(base + ".sync-conflict-" + operation);
            if (::linkat(saved.fd, backupName.constData(), destination.fd, conflictName.constData(), 0)) {
                struct stat conflict{};
                if (errno != EEXIST || ::fstatat(destination.fd, conflictName.constData(), &conflict, AT_SYMLINK_NOFOLLOW)
                    || !S_ISREG(conflict.st_mode) || conflict.st_dev != old.st_dev || conflict.st_ino != old.st_ino)
                    return fail("publication_recovery_required");
            }
            if (::fsync(destination.fd)) return fail("publication_recovery_required");
        }
        if (!markerIntact() || !renameWithoutReplacement(pending.fd, markerName, recovery.fd, markerName)
            || ::fsync(pending.fd) || ::fsync(recovery.fd)) return fail("publication_recovery_required");
    }
    return true;
#else
    return fail("publication_recovery_unsupported");
#endif
}
bool ConfinedFiles::detach(const QString &path, const QString &destination) {
#ifdef Q_OS_UNIX
    if (!destination.startsWith(".society-sync/detached/")) return fail("invalid_recovery_path");
    Fd from(parent(path, false)), to(parent(destination, true));
    if (from.fd < 0 || to.fd < 0) return false;
    const auto source = QFile::encodeName(path.section('/', -1));
    const auto target = QFile::encodeName(destination.section('/', -1));
    struct stat a{}, b{};
    const bool exists = ::fstatat(from.fd, source.constData(), &a, AT_SYMLINK_NOFOLLOW) == 0;
    if (!exists && errno != ENOENT) return fail("recovery_source_unavailable");
    const bool saved = ::fstatat(to.fd, target.constData(), &b, AT_SYMLINK_NOFOLLOW) == 0;
    if (!saved && errno != ENOENT) return fail("recovery_destination_unavailable");
    if (!exists) return saved || fail("recovery_entry_missing");
#ifdef Q_OS_MACOS
    if (m_publicFiles && (path.startsWith("Files/") || path == "Files")) {
        if (S_ISDIR(a.st_mode)) {
            if (saved && !S_ISDIR(b.st_mode)) return fail("recovery_destination_occupied");
            if (!saved && !mkdir(destination)) return false;
            bool ok; const auto names = list(path, &ok); if (!ok) return false;
            for (const auto &child : names) if (!detach(path + '/' + child, destination + '/' + child)) return false;
            if (::unlinkat(from.fd, source.constData(), AT_REMOVEDIR)) return fail("recovery_move_failed");
        } else if (S_ISREG(a.st_mode)) {
            if (detail::indexControlPath(path)) {
                // Provider control entries are excluded from public file
                // synchronization. Keep their existing adoption handling;
                // protected remove() deliberately rejects these paths and
                // does not yet provide a lease-aware recovery protocol.
                if (saved) {
                    const auto original = hash(path, stamp(a));
                    if (!S_ISREG(b.st_mode) || original.isEmpty() || original != hash(destination, stamp(b)))
                        return fail("recovery_destination_occupied");
                } else if (!preserve(path, destination)) return false;
                if (::unlinkat(from.fd, source.constData(), 0)) return fail("recovery_move_failed");
                return (::fsync(from.fd) == 0 && ::fsync(to.fd) == 0) || fail("flush_failed");
            }
            // A copy (including one retained by an interrupted attempt) does
            // not authorize unlinking whatever now occupies the public name.
            // Compare the saved bytes with the initially observed file, then
            // pin and hash that same identity again before protected removal.
            // remove() journals and claims the actual inode without replacing
            // another writer's name; its recovery survives an interruption.
            if (saved && !S_ISREG(b.st_mode)) return fail("recovery_destination_occupied");
            const auto original = hash(path, stamp(a));
            if (original.isEmpty()) return fail(error.isEmpty() ? QStringLiteral("recovery_source_changed") : error);
            if (!saved && !preserve(path, destination)) return false;
            FileState copy;
            if (!state(destination, &copy) || copy.kind != "file" || copy.identity.isEmpty())
                return fail("recovery_destination_unavailable");
            if (hash(destination, copy.stamp) != original) return fail("recovery_destination_occupied");
            FileState current;
            if (!state(path, &current) || current.kind != "file" || current.identity != nativeIdentity(a))
                return fail("recovery_source_changed");
            if (hash(path, current.stamp) != original) return fail("recovery_source_changed");
            current.contentHash = original;
            if (!removeEntry(path, &current, false)) return false;
            FileState retained;
            if (!state(destination, &retained) || retained.kind != "file" || retained.identity != copy.identity
                || hash(destination, retained.stamp) != original) return fail("recovery_destination_changed");
        } else return fail("unsupported_native_recovery_entry");
        return (::fsync(from.fd) == 0 && ::fsync(to.fd) == 0) || fail("flush_failed");
    }
#endif
    if (saved) return fail("recovery_destination_occupied");
    if (!intact()) return false;
    if (!renameWithoutReplacement(from.fd, source, to.fd, target))
        return fail(errno == EEXIST ? "recovery_destination_occupied" : "recovery_move_failed");
    return (::fsync(from.fd) == 0 && ::fsync(to.fd) == 0) || fail("flush_failed");
#else
    Q_UNUSED(path); Q_UNUSED(destination); return fail("unsupported_filesystem");
#endif
}
bool ConfinedFiles::remove(const QString &path, const FileState *expectedTarget) {
    return removeEntry(path, expectedTarget, true);
}
bool ConfinedFiles::removeEntry(const QString &path, const FileState *expectedTarget, bool cleanupPresentation) {
#ifdef Q_OS_UNIX
    Fd directory(parent(path, false));
    if (directory.fd < 0) {
        if (errno == ENOENT && intact()) {
            if (expectedTarget && expectedTarget->kind != "deleted") return fail("publication_target_changed");
            error.clear(); return true;
        }
        return false;
    }
    struct stat s{}; const auto name = QFile::encodeName(path.section('/', -1));
    if (::fstatat(directory.fd, name.constData(), &s, AT_SYMLINK_NOFOLLOW)) {
        if (errno != ENOENT) return fail("stat_failed");
        if (expectedTarget && expectedTarget->kind != "deleted") return fail("publication_target_changed");
        return !cleanupPresentation || removeOwnedPresentation(directory.fd, name) || fail("presentation_cleanup_failed");
    }
    if (!S_ISREG(s.st_mode) && !S_ISDIR(s.st_mode)) return fail("symlink_or_special_file");
    const auto kind = S_ISREG(s.st_mode) ? QStringLiteral("file") : QStringLiteral("directory");
    if (expectedTarget && (expectedTarget->kind != kind || expectedTarget->stamp != stamp(s)))
        return fail("publication_target_changed");
    if(S_ISDIR(s.st_mode)) {
        bool listed = false;
        const auto names = list(path, &listed);
        if(!listed) return false;
        if(names == QStringList{".iisacc-temporary.lock"}) {
            iiFileProvider::native::Presentation::cancelPending(std::filesystem::path(root.toStdU16String()) / std::filesystem::path(path.toStdU16String()));
            Fd child(::openat(directory.fd, name.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if(child.fd < 0) return fail("directory_changed");
            Fd sentinel(iiFileProvider::native::openFileAt(child.fd, ".iisacc-temporary.lock", O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0));
            struct stat lockState{};
            if(sentinel.fd < 0 || ::fstat(sentinel.fd, &lockState) || !S_ISREG(lockState.st_mode)
                || lockState.st_size || lockState.st_nlink != 1 || ::flock(sentinel.fd, LOCK_EX | LOCK_NB)) return fail("directory_in_use");
            // Retain the stable lease inode. Unlinking it while writers wait
            // would split the lock domain; moving the empty folder preserves it.
            return detach(path, ".society-sync/detached/empty-" + QUuid::createUuid().toString(QUuid::WithoutBraces));
        }
    }
    if (S_ISREG(s.st_mode) && !path.startsWith(".society-sync/")) {
        // Persist the operation before claiming the actual current inode. A
        // crash or an independently created public name leaves enough evidence
        // to restore or expose the captured bytes without overwriting anything.
        if (detail::indexControlPath(path)) return fail("deletion_control_path_unsupported");
        const auto quietHash = [&](const QString &file, const QString &expected) {
            auto previous = std::move(hashProgress);
            const auto restoreProgress = qScopeGuard([&] { hashProgress = std::move(previous); });
            return hash(file, expected);
        };
        const auto expectedHash = expectedTarget && !expectedTarget->contentHash.isEmpty()
            ? expectedTarget->contentHash : quietHash(path, stamp(s));
        if (!validContentHash(expectedHash))
            return fail(error.isEmpty() ? QStringLiteral("local_payload_hash_unavailable") : error);
        if (!mkdir(".society-sync/pending-publications") || !mkdir(".society-sync/recovery")) return false;
        Fd pending(openAt(".society-sync/pending-publications", O_RDONLY | O_DIRECTORY));
        Fd recovery(openAt(".society-sync/recovery", O_RDONLY | O_DIRECTORY));
        Fd control(openAt(".society-sync", O_RDONLY | O_DIRECTORY));
        struct stat destinationState{}, recoveryState{};
        if (pending.fd < 0 || recovery.fd < 0 || control.fd < 0 || ::fsync(control.fd)
            || ::fstat(directory.fd, &destinationState) || ::fstat(recovery.fd, &recoveryState))
            return fail("publication_recovery_unavailable");
        const auto operation = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QString backup = ".society-sync/recovery/" + operation;
        if (recoveryState.st_dev != destinationState.st_dev) {
            if (!path.contains('/')) return fail("publication_cross_volume_recovery_unsupported");
            const auto recoveryPath = path.section('/', 0, 0) + "/.society-recovery";
            if (!mkdir(recoveryPath)) return false;
            Fd recoveryParent(parent(recoveryPath, false));
            if (recoveryParent.fd < 0 || ::fsync(recoveryParent.fd)) return fail("publication_recovery_unavailable");
            backup = recoveryPath + '/' + operation;
        }
        Fd backupDirectory(parent(backup, false)); struct stat backupState{};
        if (backupDirectory.fd < 0 || ::fstat(backupDirectory.fd, &backupState)
            || backupState.st_dev != destinationState.st_dev) return fail("publication_cross_volume_recovery_unsupported");
        const auto markerName = QFile::encodeName(operation + ".json"), backupName = QFile::encodeName(operation);
        const auto record = QJsonDocument(QJsonObject{{"format", "iiSocietyHelper.ProtectedRemove"}, {"schema", 1},
            {"path", path}, {"backup", backup}, {"targetIdentity", nativeIdentity(s)},
            {"targetSize", QString::number(s.st_size)}, {"targetModifiedSeconds", QString::number(modifiedSeconds(s))},
            {"targetModifiedNanoseconds", QString::number(modifiedNanoseconds(s))}, {"targetHash", expectedHash},
            {"savedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}}).toJson(QJsonDocument::Compact);
        if (record.size() > 65536) return fail("publication_recovery_record_too_large");
        Fd marker(::openat(pending.fd, markerName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (marker.fd < 0) return fail("publication_recovery_unavailable");
        bool targetMoved = false;
        const auto eraseUnclaimedMarker = qScopeGuard([&] {
            if (targetMoved) return;
            struct stat held{}, named{};
            if (!::fstat(marker.fd, &held) && !::fstatat(pending.fd, markerName.constData(), &named, AT_SYMLINK_NOFOLLOW)
                && held.st_dev == named.st_dev && held.st_ino == named.st_ino) {
                (void)::unlinkat(pending.fd, markerName.constData(), 0); (void)::fsync(pending.fd);
            }
        });
        qint64 written = 0;
        while (written < record.size()) {
            const auto count = ::write(marker.fd, record.constData() + written, record.size() - written);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return fail("publication_recovery_unavailable");
            written += count;
        }
        if (::fsync(marker.fd) || ::fsync(pending.fd)) return fail("flush_failed");
        const auto restore = [&] {
            if (!targetMoved) return true;
            if (!renameWithoutReplacement(backupDirectory.fd, backupName, directory.fd, name)) return false;
            const bool durable = ::fsync(backupDirectory.fd) == 0 && ::fsync(directory.fd) == 0;
            if (durable) targetMoved = false;
            return durable;
        };
        const auto abortAfterMove = [&](const QString &reason) {
            return restore() ? fail(reason) : fail("publication_recovery_required");
        };
        if (!intact()) return false;
        if (!renameWithoutReplacement(directory.fd, name, backupDirectory.fd, backupName))
            return fail(errno == EEXIST || errno == ENOENT ? "publication_target_changed" : "publication_atomic_rename_unavailable");
        targetMoved = true;
        if (::fsync(directory.fd) || ::fsync(backupDirectory.fd)) return abortAfterMove("flush_failed");
        if (!intact()) return abortAfterMove(error);
        struct stat claimed{};
        if (::fstatat(backupDirectory.fd, backupName.constData(), &claimed, AT_SYMLINK_NOFOLLOW)
            || !sameObservedFile(s, claimed)) return abortAfterMove("publication_target_changed");
        const auto claimedStamp = stamp(claimed);
        const auto actualHash = quietHash(backup, claimedStamp);
        if (actualHash.isEmpty()) return abortAfterMove(error.isEmpty() ? QStringLiteral("publication_target_changed") : error);
        if (actualHash != expectedHash) return abortAfterMove("publication_target_changed");
        if (!intact()) return abortAfterMove(error);
        struct stat current{}, retained{};
        if (::fstatat(directory.fd, name.constData(), &current, AT_SYMLINK_NOFOLLOW) == 0)
            return abortAfterMove("publication_target_changed");
        if (errno != ENOENT || ::fstatat(backupDirectory.fd, backupName.constData(), &retained, AT_SYMLINK_NOFOLLOW)
            || !sameObservedFile(s, retained) || stamp(retained) != claimedStamp)
            return abortAfterMove("publication_target_changed");
        if (!renameWithoutReplacement(pending.fd, markerName, recovery.fd, markerName)
            || ::fsync(pending.fd) || ::fsync(recovery.fd)) return fail("publication_recovery_required");
        iiFileProvider::native::Presentation::cancelPending(std::filesystem::path(root.toStdU16String()) / std::filesystem::path(path.toStdU16String()));
        if (cleanupPresentation && !removeOwnedPresentation(directory.fd, name)) return fail("presentation_cleanup_failed");
        return ::fsync(directory.fd) == 0 || fail("flush_failed");
    }
    if(S_ISREG(s.st_mode))
        iiFileProvider::native::Presentation::cancelPending(std::filesystem::path(root.toStdU16String()) / std::filesystem::path(path.toStdU16String()));
    if (!intact() || ::unlinkat(directory.fd, name.constData(), S_ISDIR(s.st_mode) ? AT_REMOVEDIR : 0)) return fail("delete_failed_or_directory_not_empty");
    if(S_ISREG(s.st_mode) && cleanupPresentation && !removeOwnedPresentation(directory.fd, name)) return fail("presentation_cleanup_failed");
    return ::fsync(directory.fd) == 0 || fail("flush_failed");
#else
    Q_UNUSED(path); Q_UNUSED(expectedTarget); Q_UNUSED(cleanupPresentation); return false;
#endif
}
#endif
bool ConfinedFiles::recordArchive(const QString &path, const QString &copy) {
    const auto metadata = QJsonDocument(QJsonObject{{"path", path}, {"backup", copy},
        {"savedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}}).toJson(QJsonDocument::Compact);
    return append(copy + ".json", 0, metadata);
}
bool ConfinedFiles::archive(const QString &path) {
    const auto copy = ".society-sync/recovery/" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!preserve(path, copy)) return false;
    return recordArchive(path, copy);
}
bool ConfinedFiles::exactPath(const QString &path) {
    QString parent;
    for (const auto &part : path.split('/')) {
        bool ok; const auto names = list(parent, &ok);
        if (!ok) return false;
        if (!names.contains(part, Qt::CaseSensitive)) {
            FileState existing;
            const auto candidate = parent + (parent.isEmpty() ? "" : "/") + part;
            if (!state(candidate, &existing)) return false;
            if (existing.kind == "deleted") return true; // The remaining suffix can be created with its exact name.
            return fail("filename_normalization_collision");
        }
        parent += (parent.isEmpty() ? "" : "/") + part;
    }
    return true;
}
}
