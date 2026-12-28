#pragma once
#include <algorithm>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace iiSocietyHelper {
/// Core and native adapters share a drive-scoped tree. Each adapter retains
/// its provider's metadata representation without adopting the provider ABI.
template<class Text, class Path, class Sections>
struct BasicContainerTree {
    Text containerId;
    Path rootPath;
    Sections sections;
    bool truncated = false;
    bool operator==(const BasicContainerTree &) const = default;
};

namespace native {
/// A section owns the directories actually queried by its consumer. Keys
/// are section-relative, with an empty key for the root. Missing directories
/// are unobserved. An empty vector denotes a directory observed to be empty.
/// Children retain provider order, including remote-only entries.
template<class Row>
struct ContainerSection {
    std::filesystem::path path;
    std::map<std::filesystem::path, std::vector<Row>> directories;
    std::string generation, revision;
    bool truncated = false;
};

/// One instance per storage binding, never a process-global selection.
/// Readers retain immutable trees. Publication replaces just the refreshed
/// section, or the whole tree on identity change. No payload or disk cache.
template<class Row>
class ContainerMemory final {
public:
    using Section = ContainerSection<Row>;
    using Tree = BasicContainerTree<std::string, std::filesystem::path,
        std::map<std::string, std::shared_ptr<const Section>>>;
    using Reference = std::shared_ptr<const Tree>;

    /// Reserve before I/O. No filesystem or IPC operation holds this lock.
    [[nodiscard]] std::uint64_t begin() {
        std::lock_guard guard(mutex_);
        return ++sequence_;
    }

    /// Only complete, validated provider results enter memory. A stale
    /// completion cannot displace a newer section or reselect an old drive.
    [[nodiscard]] Reference publish(std::uint64_t request, const std::string &id,
            const std::filesystem::path &root, const std::string &key, Section section) {
        auto incoming = std::make_shared<const Section>(std::move(section));
        std::lock_guard guard(mutex_);
        const bool same = current_ && current_->rootPath == root && current_->containerId == id;
        if (request <= cleared_ || request > sequence_ || id.empty() || root.empty() || key.empty()
            || (!same && request <= latest_) || (same && request <= revisions_[key])) return {};
        auto next = same ? std::make_shared<Tree>(*current_) : std::make_shared<Tree>();
        next->containerId = id;
        next->rootPath = root;
        next->sections[key] = std::move(incoming);
        next->truncated = std::ranges::any_of(next->sections, [](const auto &item) { return item.second->truncated; });
        if (!same) {
            if (current_) cleared_ = latest_;
            revisions_.clear();
        }
        latest_ = std::max(latest_, request);
        revisions_[key] = request;
        return current_ = std::move(next);
    }

    /// Copies only a lifetime token. Previously returned values remain valid
    /// even when another worker replaces the drive or the owner is destroyed.
    [[nodiscard]] Reference snapshot() const {
        std::lock_guard guard(mutex_);
        return current_;
    }

    /// Invalidate both the visible drive and all outstanding requests.
    void clear() {
        std::lock_guard guard(mutex_);
        cleared_ = sequence_;
        revisions_.clear();
        current_.reset();
    }

private:
    mutable std::mutex mutex_;
    std::uint64_t sequence_ = 0, latest_ = 0, cleared_ = 0;
    std::map<std::string, std::uint64_t> revisions_;
    Reference current_;
};

/// Local metadata for clients without an existing directory provider.
struct LocalEntry {
    std::filesystem::path path;
    bool directory = false;
};

/// Read a validated section, or one expanded folder within it. Reject
/// redirects at each directory boundary. No payload is opened or created.
/// A failed or oversized walk never returns a partial successful inventory.
inline std::expected<ContainerSection<LocalEntry>, std::string> readLocalSection(
        const std::filesystem::path &root, const std::filesystem::path &relative,
        bool recursive, std::size_t maximumEntries) {
    namespace fs = std::filesystem;
    if (!root.is_absolute() || root.lexically_normal() != root || relative.has_root_path()
        || relative.lexically_normal() != relative || !maximumEntries)
        return std::unexpected("Invalid Society section");
    for (const auto &part : relative)
        if (part.empty() || part.native().front() == '.' || part.native().find('\\') != fs::path::string_type::npos)
            return std::unexpected("Invalid Society directory");
    ContainerSection<LocalEntry> result{root};
    std::vector<std::pair<fs::path, unsigned>> pending{{relative, 0}};
    std::size_t count = 0;
    std::error_code error;
    while (!pending.empty()) {
        auto [folder, depth] = std::move(pending.back());
        pending.pop_back();
        const auto path = folder.empty() ? root : root / folder;
        if (fs::canonical(path, error) != path || error || !fs::is_directory(fs::symlink_status(path, error)))
            return std::unexpected("Society directory is unavailable or redirected");
        auto &rows = result.directories[folder];
        fs::directory_iterator cursor(path, error), end;
        for (; !error && cursor != end; cursor.increment(error)) {
            if (++count > maximumEntries || depth >= 64)
                return std::unexpected("Society directory exceeds its inspection limit");
            const auto leaf = cursor->path().filename();
            if (leaf.empty() || leaf.native().front() == '.') continue;
            const auto status = cursor->symlink_status(error);
            if (error) break;
            const bool directory = fs::is_directory(status);
            if (!directory && !fs::is_regular_file(status)) continue;
            if (fs::canonical(cursor->path(), error) != cursor->path() || error) {
                if (error) break;
                continue;
            }
            rows.push_back({cursor->path(), directory});
            if (directory && recursive) pending.emplace_back(folder / leaf, depth + 1);
        }
        if (error) return std::unexpected("Cannot read Society directory");
        std::ranges::sort(rows, [](const LocalEntry &left, const LocalEntry &right) {
            return left.directory != right.directory ? left.directory : left.path < right.path;
        });
    }
    return result;
}
} // namespace native
} // namespace iiSocietyHelper
