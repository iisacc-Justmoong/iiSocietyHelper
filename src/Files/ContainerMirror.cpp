#include "ContainerMirror.h"
#include "ParallelSections_p.h"
#include <StorageMap.h>
#include <iiFileProviderPresentation.h>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QLocale>
#include <stdexcept>

namespace iiSocietyHelper::detail {
using iiSocietyContainer::SharedStorage;
using iiSocietyContainer::StorageMap;
using iiSocietyContainer::StoreSection;

bool providerControl(const QString &relative) {
    for (const auto &part : relative.split('/'))
        if (iiFileProvider::native::Presentation::isControlFile(std::filesystem::path(part.toStdU16String()))) return true;
    return false;
}
namespace {
// Section readers collect only file facts. System-locale number formatting
// can enter platform services and belongs to the caller after all joins.
QVariantMap readAlias(const SharedStorage &storage, StoreSection section,
                      const QString &sectionKey, const QString &relativePath,
                      const QString &native, const QJsonObject &object = {})
{
    const QFileInfo info(native);
    const bool available = info.isFile() && !info.isSymLink() && !info.isJunction() && info.canonicalFilePath() == native;
    const auto key = sectionKey + '/' + relativePath;
    const bool exists = available || (!object.isEmpty() && object.value("kind").toString() == "file");
    const auto size = available ? info.size() : object.value("size").toVariant().toLongLong();
    const auto suffix = info.suffix().toLower();
    const bool image = QStringList{"png","jpg","jpeg","webp","bmp","gif","tif","tiff","avif","heic","heif"}.contains(suffix);
    const auto source = available ? QUrl::fromLocalFile(native) : QUrl{};
    auto preview = image ? source : QUrl{};
    if (!preview.isEmpty()) preview.setQuery(QString("v=%1-%2").arg(info.lastModified().toMSecsSinceEpoch()).arg(info.size()));
    QVariantMap value{{"id", storage.drive().identifier() + '/' + key}, {"containerId", storage.drive().identifier()}, {"key", key},
        {"informationKey", key}, {"informationAvailable", exists},
        {"section", sectionKey}, {"relativePath", relativePath}, {"name", info.fileName()},
        {"exists", exists}, {"available", available}, {"path", available ? native : QString{}},
        {"source", source}, {"previewSource", preview}, {"thumbnailSource", preview},
        {"isImage", image}, {"size", size},
        {"modified", info.lastModified().toUTC()}, {"folderPath", info.absolutePath()},
        {"history", sectionKey == "generation-history"},
        {"iconName", image ? "fileTypesimage" : suffix == "iisc" ? "application" : "fileTypestext"},
        {"description", iiSocietyContainer::storeSectionName(section) + " · " + (image ? "Image" : suffix == "iisc" ? "Canvas" : "Document")},
        {"metadata1", suffix.toUpper() + " · "},
        {"metadata2", "Society / " + iiSocietyContainer::storeSectionName(section)}};
    if (available) value["version"] = QString::number(info.lastModified().toMSecsSinceEpoch()) + ':' + QString::number(info.size());
    else if (!object.isEmpty()) value["version"] = object.value("version").toString();
    if (!available && !object.isEmpty()) {
        const auto remotePreview = iiSocietyContainer::StorageMap(storage.drive()).previewPath(object);
        value["previewSource"] = remotePreview.isEmpty() ? QUrl{} : QUrl::fromLocalFile(remotePreview);
        value["thumbnailSource"] = value["previewSource"];
    }
    return value;
}
void appendSize(QVariantMap &alias, const QString &label) {
    auto &line = alias[QStringLiteral("metadata1")];
    line = line.toString() + label;
}
} // namespace

QVariantMap fileAlias(const SharedStorage &storage, StoreSection section,
                      const QString &sectionKey, const QString &relativePath,
                      const QString &native, const QJsonObject &object)
{
    auto alias = readAlias(storage, section, sectionKey, relativePath, native, object);
    appendSize(alias, QLocale().formattedDataSize(alias.value("size").toLongLong()));
    return alias;
}

/// The legacy recent-file API covers only these sections. Nested generation
/// folders belong to the tree but never contribute resident history rows.
bool listed(StoreSection section, const QString &relative, bool remote)
{
    return section == StoreSection::Files || section == StoreSection::Published
        || (section == StoreSection::GenerationHistory && (remote || !relative.contains('/')));
}

namespace {
constexpr qsizetype depthLimit = 128;

/// Owned by a single reader until join. Separate lists preserve resident
/// priority across sections even when catalog processing finishes first.
struct SectionRead {
    ContainerNode root;
    QVariantList local, remote;
    // Record enumeration order before walking the sorted tree. No pointer
    // into an implicitly shared map survives an insertion or a worker move.
    struct Position { qsizetype index; bool remote; };
    QHash<QString, Position> positions;
    void include(const QString &relative, bool catalog) {
        auto &rows = catalog ? remote : local;
        positions.insert(relative, Position{rows.size(), catalog});
        rows.append(QVariant{});
    }
    qsizetype files = 0, directories = 0;
    bool truncated = false;
};

void finishAliases(ContainerNode &node, SectionRead &out, const QLocale &locale,
                   QHash<qint64, QString> &labels)
{
    if (node.alias.isEmpty()) {
        for (auto &child : node.children) finishAliases(child, out, locale, labels);
        return;
    }
    const auto size = node.alias.value("size").toLongLong();
    auto label = labels.value(size);
    if (label.isEmpty()) {
        label = locale.formattedDataSize(size);
        if (labels.size() < entryLimit) labels.insert(size, label);
    }
    appendSize(node.alias, label);
    if (out.positions.isEmpty()) return;
    const auto pos = out.positions.constFind(node.alias.value("relativePath").toString());
    if (pos != out.positions.cend())
        (pos->remote ? out.remote : out.local)[pos->index] = node.alias;
}

/// Visit direct children only. Validate a directory before descending so
/// private control folders, links and junctions never become traversal roots.
void readDirectory(const SharedStorage &storage, StoreSection section, const QString &key,
                   const QString &path, const QString &prefix, ContainerNode &parent,
                   SectionRead &out, qsizetype depth)
{
    const QFileInfo directory(path);
    if (!directory.isDir() || directory.isSymLink() || directory.isJunction()
        || directory.canonicalFilePath() != path || !directory.isReadable()) {
        out.truncated = true;
        return;
    }
    parent.available = true;
    QDirIterator it(path, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    while (it.hasNext()) {
        const auto info = it.nextFileInfo();
        const auto name = info.fileName();
        if (name.startsWith('.') || info.isSymLink() || info.isJunction() || providerControl(name)) continue;
        const auto relative = prefix + name;
        if (StorageMap::physicalPath(key + '/' + relative).isEmpty()) continue;
        if (info.isDir()) {
            if (depth >= depthLimit || out.directories >= entryLimit) {
                out.truncated = true;
                continue;
            }
            ++out.directories;
            ContainerNode child{name};
            readDirectory(storage, section, key, info.filePath(), relative + '/', child, out, depth + 1);
            if (child.available) parent.children.insert(name, std::move(child));
        } else if (info.isFile()) {
            if (out.files >= entryLimit) { out.truncated = true; return; }
            auto alias = readAlias(storage, section, key, relative, info.filePath());
            if (!alias.value("available").toBool()) continue;
            if (listed(section, relative, false)) out.include(relative, false);
            parent.children.insert(name, ContainerNode{name, true, std::move(alias)});
            ++out.files;
        }
    }
}

/// Materialize missing catalog parents only in memory. A resident node wins
/// over a duplicate or conflicting record and a file can never gain children.
void mergeCatalog(const SharedStorage &storage, StoreSection section, const QString &key,
                  const QString &path, const QJsonObject &object, SectionRead &out)
{
    const auto logical = object.value("path").toString();
    const auto kind = object.value("kind").toString();
    if ((kind != "directory" && kind != "file") || StorageMap::physicalPath(logical).isEmpty()
        || providerControl(logical)) return;
    const auto relative = logical.mid(key.size() + 1);
    const auto parts = relative.split('/');
    const auto directories = parts.size() - (kind == "file" ? 1 : 0);
    if (directories > depthLimit) { out.truncated = true; return; }
    for (const auto &name : parts) if (name.startsWith('.')) return;
    auto *parent = &out.root;
    for (qsizetype i = 0; i < directories; ++i) {
        auto child = parent->children.find(parts[i]);
        if (child == parent->children.end()) {
            if (out.directories >= entryLimit) { out.truncated = true; return; }
            child = parent->children.insert(parts[i], ContainerNode{parts[i]});
            ++out.directories;
        }
        if (!child->alias.isEmpty()) return;
        parent = &child.value();
    }
    if (kind != "file" || parent->children.contains(parts.last())) return;
    if (out.files >= entryLimit) { out.truncated = true; return; }
    auto alias = readAlias(storage, section, key, relative, QDir(path).filePath(relative), object);
    if (listed(section, relative, true)) out.include(relative, true);
    const bool available = alias.value("available").toBool();
    parent->children.insert(parts.last(), ContainerNode{parts.last(), available, std::move(alias)});
    ++out.files;
}
} // namespace

MirrorSnapshot scanMirror(const std::optional<SharedStorage> &storage)
{
    MirrorSnapshot result;
    if (!storage || !storage->drive().isReady()) {
        result.error = QStringLiteral("The selected Society drive is unavailable or changed.");
        return result;
    }
    const auto &drive = storage->drive();
    result.tree.containerId = drive.identifier();
    result.tree.rootPath = drive.rootPath();
    const auto sections = iiSocietyContainer::allStoreSections();
    const StorageMap map(drive);
    // Read the selected replica's catalog once. The immutable partition can
    // be consumed in parallel without sharing a mutable iterator or QObject.
    const auto catalog = [&] {
        QMap<QString, QList<QJsonObject>> groups;
        if (!map.isLocalAuthority()) {
            QString catalogError;
            const auto entries = map.objects(&catalogError);
            if (!catalogError.isEmpty()) result.tree.truncated = true;
            for (const auto &entry : entries) {
                const auto object = entry.toObject();
                groups[object.value("path").toString().section('/', 0, 0)].append(object);
            }
        }
        return groups;
    }();
    auto reads = readSections(sections.size(), [&](std::size_t i) {
        const auto section = sections.at(i);
        const auto key = iiSocietyContainer::storeSectionKey(section);
        SectionRead out;
        out.root.name = iiSocietyContainer::storeSectionName(section);
        // Display names need not be physical paths. Resolve once per reader,
        // never let a missing section fall back to the working directory.
        const auto path = drive.sectionPath(section);
        if (path.isEmpty()) throw std::runtime_error("The Society section is unavailable.");
        readDirectory(*storage, section, key, path, {}, out.root, out, 0);
        const auto group = catalog.constFind(key);
        if (group != catalog.cend())
            for (const auto &object : *group) mergeCatalog(*storage, section, key, path, object, out);
        return out;
    });
    if (!drive.isReady()) {
        result.tree = {};
        result.error = QStringLiteral("The selected Society drive changed during synchronization.");
        return result;
    }
    const QLocale locale;
    QHash<qint64, QString> labels;
    for (qsizetype i = 0; i < sections.size(); ++i) {
        auto &read = reads[i];
        finishAliases(read.root, read, locale, labels);
        read.positions.clear();
        result.tree.truncated |= read.truncated;
        result.tree.sections.insert(iiSocietyContainer::storeSectionKey(sections[i]), std::move(read.root));
    }
    // Merge in the old section order regardless of worker completion order.
    for (const auto section : {StoreSection::Files, StoreSection::Published, StoreSection::GenerationHistory}) {
        const auto index = sections.indexOf(section);
        if (index < 0) continue;
        for (const auto &alias : std::as_const(reads[index].local)) {
            if (result.aliases.size() >= entryLimit) break;
            result.aliases.append(alias);
        }
    }
    for (const auto &read : reads) for (const auto &alias : read.remote) {
        if (result.aliases.size() >= entryLimit) break;
        result.aliases.append(alias);
    }
    result.available = true;
    return result;
}
} // namespace iiSocietyHelper::detail

iiSocietyHelper::ContainerTree iiSocietyHelper::inspectContainerTree(const QString &path, QString *error)
{
    try {
        const auto storage = iiSocietyContainer::SharedStorage::inspect(path, error);
        if (!storage) return {};
        auto snapshot = detail::scanMirror(storage);
        if (error) *error = snapshot.error;
        return std::move(snapshot.tree);
    } catch (...) {
        if (error) *error = QStringLiteral("Cannot read the selected Society drive.");
        return {};
    }
}
