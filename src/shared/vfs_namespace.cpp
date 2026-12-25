#include "vfs_namespace.h"

#include "stringcast.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace usvfs::shared
{
namespace
{
  uint64_t nextSession()
  {
    static std::atomic<uint64_t> counter{[] {
      LARGE_INTEGER ticks{};
      ::QueryPerformanceCounter(&ticks);
      return (uint64_t{::GetCurrentProcessId()} << 32) ^
             static_cast<uint64_t>(ticks.QuadPart);
    }()};
    uint64_t session;
    do {
      session = counter.fetch_add(1, std::memory_order_relaxed);
    } while (session == 0);
    return session;
  }

  std::wstring childPath(std::wstring_view parent, std::wstring_view name)
  {
    std::wstring path(parent);
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
      path.push_back(L'\\');
    }
    path.append(name);
    return path;
  }

  DecodedChildEntry copyNode(const DecodedBaseNode& node)
  {
    return {std::wstring(node.name), node.target.copy(), node.flags};
  }
}  // namespace

VfsNamespace VfsNamespace::createHost(std::string instanceName)
{
  return VfsNamespace(std::move(instanceName), nextSession(), 0, true);
}

VfsNamespace VfsNamespace::openAttached(std::string instanceName, uint64_t session,
                                        uint32_t generation)
{
  return VfsNamespace(std::move(instanceName), session, generation, false);
}

VfsPublication VfsNamespace::names(uint32_t generation) const
{
  const auto prefix = std::format("Local\\{}_{:016x}_vfs_", m_instance, m_session);
  const auto suffix = std::to_string(generation);
  return {m_session, generation, generation ? prefix + "base_" + suffix : std::string{},
          prefix + "delta_" + suffix};
}

VfsNamespace::VfsNamespace(std::string instanceName, uint64_t session,
                           uint32_t generation, bool host)
    : m_instance(std::move(instanceName)), m_session(session), m_host(host),
      m_frozen(!host), m_publication(names(generation))
{
  if (generation) {
    const auto name =
        string_cast<std::wstring>(m_publication.baseShmName, CodePage::UTF8);
    auto snapshot = BaseSnapshot::openReadOnly(name.c_str(), generation);
    if (!snapshot) {
      throw std::runtime_error("cannot open VFS base " + m_publication.baseShmName);
    }
    m_base = std::make_shared<BaseSnapshot>(std::move(*snapshot));
  }
  // Direct injection may attach before the first mount is published.
  const auto prefix =
      string_cast<std::wstring>(m_publication.deltaShmPrefix, CodePage::UTF8);
  m_delta = host ? DeltaShm::create(prefix.c_str(), 0)
                 : DeltaShm::openReadWrite(prefix.c_str(), generation);
  if (!m_delta) {
    throw std::runtime_error("cannot initialize VFS delta " +
                             m_publication.deltaShmPrefix);
  }
  m_materialized = std::make_unique<MaterializedDelta>(*m_delta);
}

VfsPublication VfsNamespace::ensurePublished()
{
  std::unique_lock lock(m_mutex);
  if (m_frozen) {
    return m_publication;
  }
  if (m_publication.generation == UINT32_MAX) {
    throw std::overflow_error("VFS generation exhausted");
  }
  auto publication = names(m_publication.generation + 1);
  const auto name  = string_cast<std::wstring>(publication.baseShmName, CodePage::UTF8);
  const auto prefix =
      string_cast<std::wstring>(publication.deltaShmPrefix, CodePage::UTF8);
  auto snapshot =
      BaseSnapshot::compile(m_staging, name.c_str(), publication.generation);
  if (!snapshot) {
    throw std::runtime_error("cannot compile VFS base " + publication.baseShmName);
  }
  auto delta = DeltaShm::create(prefix.c_str(), publication.generation);
  if (!delta) {
    throw std::runtime_error("cannot create VFS delta " + publication.deltaShmPrefix);
  }
  for (auto& [path, tombstone] : m_tombstones) {
    tombstone.deletionSequence = delta->appendTombstone(path, tombstone.target);
    if (!tombstone.deletionSequence) {
      throw std::runtime_error("cannot publish VFS tombstone");
    }
  }
  // Prepare both layers before releasing either the last publication or staging.
  auto materialized = std::make_unique<MaterializedDelta>(*delta);
  m_base            = std::make_shared<BaseSnapshot>(std::move(*snapshot));
  m_delta           = std::move(delta);
  m_materialized    = std::move(materialized);
  m_publication     = std::move(publication);
  m_frozen          = true;
  m_staging.clear();
  return m_publication;
}

void VfsNamespace::clear()
{
  std::unique_lock lock(m_mutex);
  if (!m_host) {
    if (!m_delta->append(DeltaOp::ClearAll)) {
      throw std::runtime_error("cannot clear VFS delta");
    }
    m_tombstones.clear();
    return;
  }
  m_frozen = false;
  m_staging.clear();
  m_tombstones.clear();
}

const BaseSnapshotView* VfsNamespace::base() const noexcept
{
  return m_base ? &m_base->view() : nullptr;
}

const MaterializedDelta* VfsNamespace::overlay() const
{
  return m_delta->committedSeq() ? &replayedDelta() : nullptr;
}

const MaterializedDelta& VfsNamespace::replayedDelta() const
{
  if (!m_materialized->replay(base())) {
    throw std::runtime_error("cannot replay VFS delta " + m_publication.deltaShmPrefix);
  }
  return *m_materialized;
}

std::optional<DecodedChildEntry> VfsNamespace::lookup(std::wstring_view path) const
{
  if (!m_frozen) {
    if (const auto* node = m_staging.findNode(path)) {
      return DecodedChildEntry{node->name, node->target, node->flags};
    }
  } else if (const auto* delta = overlay()) {
    return delta->findNode(path, base());
  } else if (m_base) {
    if (const auto node = m_base->nodeAt(m_base->findNodeId(path))) {
      return copyNode(*node);
    }
  }
  return std::nullopt;
}

std::optional<DecodedChildEntry> VfsNamespace::findNode(std::wstring_view path) const
{
  std::shared_lock lock(m_mutex);
  return lookup(path);
}

std::optional<std::wstring> VfsNamespace::findInverse(std::wstring_view source) const
{
  std::shared_lock lock(m_mutex);
  if (!m_frozen) {
    return m_staging.findInverse(source);
  }
  if (const auto* delta = overlay()) {
    return delta->findInverse(source, base());
  }
  if (m_base) {
    if (const auto target = m_base->findInverse(source)) {
      return std::wstring(*target);
    }
  }
  return std::nullopt;
}

std::optional<std::wstring> VfsNamespace::localTombstone(std::wstring_view path) const
{
  if (m_tombstones.empty()) {
    return std::nullopt;
  }
  const auto found = m_tombstones.find(normalizeVfsPathKey(path));
  if (found == m_tombstones.end()) {
    return std::nullopt;
  }
  return found->second.target;
}

std::optional<std::wstring> VfsNamespace::findTombstone(std::wstring_view path) const
{
  std::shared_lock lock(m_mutex);
  if (!m_frozen) {
    return localTombstone(path);
  }
  if (const auto* delta = overlay()) {
    if (auto deleted = delta->findTombstone(path)) {
      return std::move(deleted->target);
    }
  }
  return std::nullopt;
}

std::optional<std::wstring>
VfsNamespace::findRecreateTarget(std::wstring_view path) const
{
  std::shared_lock lock(m_mutex);
  if (!m_frozen) {
    return localTombstone(path);
  }
  const auto* delta = overlay();
  if (!delta) {
    return std::nullopt;
  }
  auto deleted = delta->findTombstone(path);
  if (!deleted) {
    return std::nullopt;
  }
  // Only the deleting process may rewrite the original mod in place. Other
  // processes use the normal create-target path, including parent creation.
  const auto local = m_tombstones.find(normalizeVfsPathKey(path));
  if ((local == m_tombstones.end() ||
       local->second.deletionSequence != deleted->deletionSequence) &&
      delta->resolveCreateTarget(path, base())) {
    return std::nullopt;
  }
  return std::move(deleted->target);
}

std::optional<std::wstring>
VfsNamespace::resolveCreateTarget(std::wstring_view path) const
{
  std::shared_lock lock(m_mutex);
  if (!m_frozen) {
    return m_staging.resolveCreateTarget(path);
  }
  if (const auto* delta = overlay()) {
    return delta->resolveCreateTarget(path, base());
  }
  return m_base ? m_base->resolveCreateTarget(path) : std::nullopt;
}

std::optional<std::vector<DecodedChildEntry>>
VfsNamespace::childrenOf(std::wstring_view path) const
{
  std::vector<DecodedChildEntry> result;
  if (!m_frozen) {
    const auto* dir = m_staging.findNode(path);
    if (!dir || !(dir->flags & VFS_FLAG_DIRECTORY)) {
      return std::nullopt;
    }
    result.reserve(dir->children.size());
    for (const auto& [key, child] : dir->children) {
      result.push_back({child->name, child->target, child->flags});
    }
    std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) {
      return ntCiLess(lhs.name, rhs.name);
    });
  } else if (const auto* delta = overlay()) {
    return delta->listDirectoryChildren(path, base());
  } else if (m_base) {
    const auto id  = m_base->findNodeId(path);
    const auto dir = m_base->nodeAt(id);
    if (!dir || !(dir->flags & VFS_FLAG_DIRECTORY)) {
      return std::nullopt;
    }
    result.reserve(dir->childCount);
    m_base->forEachChild(id, [&](uint32_t, const DecodedBaseNode& child) {
      result.push_back(copyNode(child));
    });
  } else {
    return std::nullopt;
  }
  return result;
}

std::optional<std::vector<DecodedChildEntry>>
VfsNamespace::listDirectoryChildren(std::wstring_view path) const
{
  std::shared_lock lock(m_mutex);
  return childrenOf(path);
}

std::optional<DirectorySnapshot>
VfsNamespace::snapshotDirectory(std::wstring_view path) const
{
  std::shared_lock lock(m_mutex);
  if (m_frozen) {
    return replayedDelta().snapshotDirectory(path, base());
  }
  DirectorySnapshot snapshot;
  auto children = childrenOf(path);
  if (children) {
    snapshot.children = std::move(*children);
  } else if (m_tombstones.empty() || m_staging.findNode(path)) {
    return std::nullopt;
  }
  if (!m_tombstones.empty()) {
    const auto prefix = childPath(normalizeVfsPathKey(path), {});
    for (const auto& [key, tombstone] : m_tombstones) {
      if (!ntCiStartsWith(key, prefix)) {
        continue;
      }
      const auto name = std::wstring_view(key).substr(prefix.size());
      if (!name.empty() && name.find(L'\\') == std::wstring_view::npos) {
        snapshot.tombstones.emplace_back(name);
      }
    }
  }
  if (!children && snapshot.tombstones.empty()) {
    return std::nullopt;
  }
  return snapshot;
}

DWORD VfsNamespace::checkDirectoryMerge(const ScannedDirectory& directory,
                                        const DirectoryMergeOptions& options) const
{
  const auto& key     = directory.destinationKey;
  const auto existing = lookup(key);
  if (!existing) {
    return ERROR_SUCCESS;
  }
  if (options.failIfExists) {
    return ERROR_FILE_EXISTS;
  }
  if (!(existing->flags & VFS_FLAG_DIRECTORY)) {
    return options.createTarget ? ERROR_SUCCESS : ERROR_INVALID_DATA;
  }

  const auto* staged = m_frozen ? nullptr : m_staging.findNode(key);
  for (const auto& file : directory.files) {
    if (staged) {
      const auto child = staged->children.find(file.name);
      if (child != staged->children.end() && !child->second->children.empty()) {
        return ERROR_INVALID_DATA;
      }
    } else {
      const auto path = childPath(key, file.name);
      const auto node = lookup(path);
      if (node && (node->flags & VFS_FLAG_DIRECTORY)) {
        const auto children = childrenOf(path);
        if (children && !children->empty()) {
          return ERROR_INVALID_DATA;
        }
      }
    }
  }
  for (const auto& child : directory.directories) {
    const DWORD error = checkDirectoryMerge(child, options);
    if (error != ERROR_SUCCESS) {
      return error;
    }
  }
  return ERROR_SUCCESS;
}

DWORD VfsNamespace::mergeDirectory(const ScannedDirectory& directory,
                                   const DirectoryMergeOptions& options)
{
  // Scan before taking this lock. Staging pointers are valid only until the next
  // clear or publication, and must never escape the merge.
  std::unique_lock lock(m_mutex);
  VfsPathComponents parts(directory.destinationKey);
  auto name = parts.next();
  std::wstring prefix;
  for (auto next = parts.next(); !next.empty(); next = parts.next()) {
    prefix              = childPath(prefix, name);
    const auto ancestor = lookup(prefix);
    if (!ancestor) {
      break;
    }
    if (!(ancestor->flags & VFS_FLAG_DIRECTORY)) {
      return ERROR_INVALID_DATA;
    }
    name = next;
  }
  const DWORD error = checkDirectoryMerge(directory, options);
  if (error != ERROR_SUCCESS) {
    return error;
  }

  for (const auto& parent : options.dummyParents) {
    if (!upsertLocked(parent.key, parent.target, VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY,
                      false)) {
      return ERROR_INVALID_DATA;
    }
  }
  const bool createTarget = options.createTarget;
  const VfsNodeFlags flags =
      VFS_FLAG_DIRECTORY | (createTarget ? VFS_FLAG_CREATETARGET : 0);
  const auto merge = [&](auto& self, const ScannedDirectory& dir,
                         StagingNode* parent) -> bool {
    const auto& key      = dir.destinationKey;
    auto source          = childPath(dir.source, {});
    StagingNode* current = nullptr;
    if (m_frozen) {
      if (!upsertLocked(key, source, flags, createTarget)) {
        const auto existing = lookup(key);
        if (createTarget || !existing || !(existing->flags & VFS_FLAG_DIRECTORY)) {
          return false;
        }
      }
    } else {
      const auto pathOrName =
          parent ? std::wstring_view(key).substr(key.find_last_of(L'\\') + 1)
                 : std::wstring_view(key);
      current = m_staging.mergeDirectory(parent, pathOrName, source, createTarget);
      if (!current) {
        return false;
      }
      if (!m_tombstones.empty()) {
        m_tombstones.erase(normalizeVfsPathKey(key));
      }
    }

    const auto prefixSize = source.size();
    for (const auto& file : dir.files) {
      source.resize(prefixSize);
      source.append(file.name);
      std::wstring destination;
      if (m_frozen || file.linkInverse || !m_tombstones.empty()) {
        destination = childPath(key, file.name);
      }
      if (m_frozen) {
        if (!upsertLocked(destination, source, 0, true)) {
          return false;
        }
      } else {
        if (!m_staging.addChildFile(current, file.name, source)) {
          return false;
        }
        if (!m_tombstones.empty()) {
          m_tombstones.erase(normalizeVfsPathKey(destination));
        }
      }
      if (file.linkInverse &&
          !setInverseLocked(childPath(dir.sourceKey, file.name), destination, true)) {
        return false;
      }
    }
    for (const auto& child : dir.directories) {
      if (!self(self, child, current)) {
        return false;
      }
    }
    return true;
  };
  return merge(merge, directory, nullptr) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

bool VfsNamespace::upsertLocked(std::wstring_view path, std::wstring_view target,
                                VfsNodeFlags flags, bool overwrite)
{
  const bool directory = (flags & VFS_FLAG_DIRECTORY) != 0;
  if (m_frozen) {
    const auto op = directory ? DeltaOp::UpsertDirectory : DeltaOp::UpsertFile;
    if (!m_materialized->appendIfApplicable(base(), op, path, target, flags,
                                            overwrite)) {
      return false;
    }
  } else if (!(directory ? m_staging.addDirectory(path, target, flags, overwrite)
                         : m_staging.addFile(path, target, flags, overwrite))) {
    return false;
  }
  if (!m_tombstones.empty()) {
    m_tombstones.erase(normalizeVfsPathKey(path));
  }
  return true;
}

bool VfsNamespace::addFile(std::wstring_view path, std::wstring_view target,
                           VfsNodeFlags flags, bool overwrite)
{
  std::unique_lock lock(m_mutex);
  return upsertLocked(path, target, flags & ~VFS_FLAG_DIRECTORY, overwrite);
}

bool VfsNamespace::addDirectory(std::wstring_view path, std::wstring_view target,
                                VfsNodeFlags flags, bool overwrite)
{
  std::unique_lock lock(m_mutex);
  return upsertLocked(path, target, flags | VFS_FLAG_DIRECTORY, overwrite);
}

bool VfsNamespace::addChildFile(std::wstring_view parent, std::wstring_view name,
                                std::wstring_view target, VfsNodeFlags flags,
                                bool overwrite)
{
  return addFile(childPath(parent, name), target, flags, overwrite);
}

bool VfsNamespace::addChildDirectory(std::wstring_view parent, std::wstring_view name,
                                     std::wstring_view target, VfsNodeFlags flags,
                                     bool overwrite)
{
  return addDirectory(childPath(parent, name), target, flags, overwrite);
}

bool VfsNamespace::setInverse(std::wstring_view source, std::wstring_view target,
                              bool overwrite)
{
  std::unique_lock lock(m_mutex);
  return setInverseLocked(source, target, overwrite);
}

bool VfsNamespace::setInverseLocked(std::wstring_view source, std::wstring_view target,
                                    bool overwrite)
{
  if (!m_frozen) {
    return m_staging.setInverse(source, target, overwrite);
  }
  return m_materialized->appendIfApplicable(base(), DeltaOp::UpsertInverse, source,
                                            target, 0, overwrite);
}

bool VfsNamespace::removeMapping(std::wstring_view path,
                                 std::wstring_view expectedTarget)
{
  std::unique_lock lock(m_mutex);
  if (!m_frozen) {
    return m_staging.removeNode(path, expectedTarget);
  }
  return m_materialized->appendIfApplicable(base(), DeltaOp::RemoveMapping, path,
                                            expectedTarget);
}

bool VfsNamespace::removeWithTombstone(std::wstring_view path,
                                       std::optional<std::wstring_view> expectedTarget)
{
  std::unique_lock lock(m_mutex);
  if (expectedTarget && expectedTarget->empty()) {
    return false;
  }
  Tombstone tombstone{std::wstring(expectedTarget.value_or(path))};
  if (m_frozen) {
    tombstone.deletionSequence =
        m_materialized->appendConditionalTombstone(base(), path, expectedTarget);
    if (!tombstone.deletionSequence) {
      return false;
    }
  } else if (expectedTarget) {
    if (!m_staging.removeNode(path, *expectedTarget)) {
      return false;
    }
  } else if (m_staging.findNode(path) || !m_staging.resolveCreateTarget(path)) {
    return false;
  }
  m_tombstones.insert_or_assign(normalizeVfsPathKey(path), std::move(tombstone));
  return true;
}

bool VfsNamespace::addTombstone(std::wstring_view path,
                                std::wstring_view recreateTarget)
{
  std::unique_lock lock(m_mutex);
  Tombstone tombstone{std::wstring(recreateTarget)};
  if (m_frozen) {
    tombstone.deletionSequence = m_delta->appendTombstone(path, recreateTarget);
    if (!tombstone.deletionSequence) {
      return false;
    }
  } else {
    m_staging.removeNode(path);
  }
  m_tombstones.insert_or_assign(normalizeVfsPathKey(path), std::move(tombstone));
  return true;
}

void VfsNamespace::dumpTree(std::ostream& output) const
{
  std::ostringstream dump;
  std::shared_lock lock(m_mutex);
  const auto visit = [&](auto& self, std::wstring_view path, size_t depth) -> void {
    if (const auto entries = childrenOf(path)) {
      for (const auto& entry : *entries) {
        dump << std::string(depth, ' ')
             << string_cast<std::string>(entry.name, CodePage::UTF8) << " -> "
             << string_cast<std::string>(entry.target, CodePage::UTF8) << '\n';
        if (entry.flags & VFS_FLAG_DIRECTORY) {
          self(self, childPath(path, entry.name), depth + 1);
        }
      }
    }
  };
  visit(visit, {}, 0);
  lock.unlock();
  output << dump.view();
}

std::string VfsNamespace::shmName() const
{
  std::shared_lock lock(m_mutex);
  return m_publication.baseShmName;
}

std::shared_ptr<const BaseSnapshot> VfsNamespace::getBuffer(const void*& buffer,
                                                            size_t& size) const
{
  std::shared_lock lock(m_mutex);
  buffer = m_base ? m_base->bytes().data() : nullptr;
  size   = m_base ? m_base->bytes().size() : 0;
  return m_base;
}
}  // namespace usvfs::shared
