#include "vfs_tree_base.h"

#include <cstring>
#include <vector>

namespace usvfs::shared
{
namespace
{
  constexpr std::wstring_view uncRoot    = L"\\\\";
  constexpr std::wstring_view separators = L"\\/";

  bool isSeparator(wchar_t unit) noexcept
  {
    return unit == L'/' || unit == L'\\';
  }
}  // namespace

VfsPathComponents::VfsPathComponents(std::wstring_view path) noexcept
    : m_remaining(path),
      m_unc(path.size() >= 2 && isSeparator(path[0]) && isSeparator(path[1]))
{}

std::wstring_view VfsPathComponents::next() noexcept
{
  if (std::exchange(m_unc, false)) {
    return uncRoot;
  }
  while (!m_remaining.empty()) {
    const auto start = m_remaining.find_first_not_of(separators);
    if (start == std::wstring_view::npos) {
      m_remaining = {};
      break;
    }
    m_remaining.remove_prefix(start);
    const auto component = m_remaining.substr(0, m_remaining.find_first_of(separators));
    m_remaining.remove_prefix(component.size());
    if (component != L".") {
      return component;
    }
  }
  return {};
}

namespace
{
  // Stream the canonical key so inverse lookups can compare a noncanonical path
  // with sorted pool strings without allocating a temporary key.
  template <typename Visitor>
  void visitKeyParts(std::wstring_view path, Visitor visit)
  {
    VfsPathComponents parts(path);
    bool separator = false;
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      if ((separator && !visit(L"\\")) || !visit(name)) {
        return;
      }
      separator = name != uncRoot;
    }
  }

  std::strong_ordering comparePathToKey(std::wstring_view path,
                                        std::wstring_view key) noexcept
  {
    auto order = std::strong_ordering::equal;
    visitKeyParts(path, [&](std::wstring_view part) {
      order = ntCiCompare(part, key.substr(0, part.size()));
      if (order != 0) {
        return false;
      }
      key.remove_prefix(part.size());
      return true;
    });
    return order != 0 || key.empty() ? order : std::strong_ordering::less;
  }

  template <typename Lookup>
  std::optional<std::wstring> resolveTarget(std::wstring_view path, Lookup descend)
  {
    VfsPathComponents parts(path);
    auto suffix = parts;
    std::optional<TargetPathView> target;
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      const auto node = descend(name);
      if (!node) {
        break;
      }
      if (node->flags & VFS_FLAG_CREATETARGET) {
        target = TargetPathView{node->target};
        suffix = parts;
      }
    }
    if (!target) {
      return std::nullopt;
    }
    auto result = target->copy();
    for (auto name = suffix.next(); !name.empty(); name = suffix.next()) {
      if (!result.empty() && !isSeparator(result.back())) {
        result.push_back(L'\\');
      }
      result.append(name);
    }
    return result;
  }

  StagingNode* insertChild(StagingNode* parent, std::wstring_view name,
                           std::wstring_view target, VfsNodeFlags flags, bool overwrite)
  {
    if (!parent || !(parent->flags & VFS_FLAG_DIRECTORY) || name.empty() ||
        name == L"." ||
        (name != uncRoot &&
         name.find_first_of(separators) != std::wstring_view::npos)) {
      return nullptr;
    }
    const auto found = parent->children.find(name);
    if (found == parent->children.end()) {
      auto child    = std::make_unique<StagingNode>();
      child->name   = name;
      child->target = target;
      child->flags  = flags;
      return parent->children.emplace(name, std::move(child)).first->second.get();
    }
    auto* node = found->second.get();
    if (!overwrite || (!(flags & VFS_FLAG_DIRECTORY) && !node->children.empty())) {
      return nullptr;
    }
    if (!(flags & VFS_FLAG_DIRECTORY)) {
      node->name = name;
    }
    node->target = target;
    node->flags  = flags;
    return node;
  }
}  // namespace

std::wstring TargetPathView::copy() const
{
  if (fileName.empty()) {
    return std::wstring(prefix);
  }
  std::wstring result;
  result.reserve(prefix.size() + fileName.size());
  result.append(prefix);
  result.append(fileName);
  return result;
}

std::wstring normalizeVfsPathKey(std::wstring_view path)
{
  std::wstring result;
  result.reserve(path.size());
  visitKeyParts(path, [&](std::wstring_view part) {
    result.append(part);
    return true;
  });
  return result;
}

StagingNode* StagingTree::addPath(std::wstring_view path, std::wstring_view target,
                                  VfsNodeFlags flags, bool overwrite)
{
  VfsPathComponents parts(path);
  auto* parent = &m_root;
  auto name    = parts.next();
  for (auto next = parts.next(); !next.empty(); next = parts.next()) {
    const auto found = parent->children.find(name);
    parent =
        found == parent->children.end()
            ? insertChild(parent, name, {}, VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY, false)
            : found->second.get();
    if (!parent || !(parent->flags & VFS_FLAG_DIRECTORY)) {
      return nullptr;
    }
    name = next;
  }
  return insertChild(parent, name, target, flags, overwrite);
}

StagingNode* StagingTree::addFile(std::wstring_view path, std::wstring_view target,
                                  VfsNodeFlags flags, bool overwrite)
{
  return addPath(path, target, flags & ~VFS_FLAG_DIRECTORY, overwrite);
}

StagingNode* StagingTree::addDirectory(std::wstring_view path, std::wstring_view target,
                                       VfsNodeFlags flags, bool overwrite)
{
  return addPath(path, target, flags | VFS_FLAG_DIRECTORY, overwrite);
}

StagingNode* StagingTree::addChildFile(StagingNode* parent, std::wstring_view name,
                                       std::wstring_view target, VfsNodeFlags flags,
                                       bool overwrite)
{
  return insertChild(parent, name, target, flags & ~VFS_FLAG_DIRECTORY, overwrite);
}

StagingNode* StagingTree::addChildDirectory(StagingNode* parent, std::wstring_view name,
                                            std::wstring_view target,
                                            VfsNodeFlags flags, bool overwrite)
{
  return insertChild(parent, name, target, flags | VFS_FLAG_DIRECTORY, overwrite);
}

bool StagingTree::removeNode(std::wstring_view path, std::wstring_view expectedTarget)
{
  VfsPathComponents parts(path);
  auto* parent = &m_root;
  auto name    = parts.next();
  while (!name.empty()) {
    const auto found = parent->children.find(name);
    if (found == parent->children.end()) {
      return false;
    }
    auto* node = found->second.get();
    name       = parts.next();
    if (name.empty()) {
      if (!expectedTarget.empty() && !ntCiEquals(normalizeVfsPathKey(node->target),
                                                 normalizeVfsPathKey(expectedTarget))) {
        return false;
      }
      parent->children.erase(found);
      return true;
    }
    parent = node;
  }
  return false;
}

void StagingTree::clear()
{
  m_root.children.clear();
  m_inverse.clear();
}

namespace
{
  template <typename Node>
  Node* findFrom(Node* parent, std::wstring_view path) noexcept
  {
    VfsPathComponents parts(path);
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      const auto found = parent->children.find(name);
      if (found == parent->children.end()) {
        return nullptr;
      }
      parent = found->second.get();
    }
    return parent;
  }
}  // namespace

const StagingNode* StagingTree::findNode(std::wstring_view path) const noexcept
{
  return findFrom(&m_root, path);
}

StagingNode* StagingTree::mergeDirectory(StagingNode* parent,
                                         std::wstring_view pathOrName,
                                         std::wstring_view target, bool createTarget)
{
  // Earlier mods own directory targets. Later mods still contribute children.
  if (!createTarget) {
    if (auto* existing = findFrom(parent ? parent : &m_root, pathOrName)) {
      return (existing->flags & VFS_FLAG_DIRECTORY) ? existing : nullptr;
    }
  }
  const auto flags = createTarget ? VFS_FLAG_CREATETARGET : VfsNodeFlags{0};
  return parent ? addChildDirectory(parent, pathOrName, target, flags, createTarget)
                : addDirectory(pathOrName, target, flags, createTarget);
}

std::optional<std::wstring>
StagingTree::resolveCreateTarget(std::wstring_view path) const
{
  const auto* parent = &m_root;
  return resolveTarget(path, [&](std::wstring_view name) -> const StagingNode* {
    const auto found = parent->children.find(name);
    if (found == parent->children.end()) {
      return nullptr;
    }
    parent = found->second.get();
    return parent;
  });
}

bool StagingTree::setInverse(std::wstring_view source, std::wstring_view target,
                             bool overwrite)
{
  auto [entry, inserted] = m_inverse.try_emplace(normalizeVfsPathKey(source), target);
  if (!inserted && overwrite) {
    entry->second = target;
  }
  return inserted || overwrite;
}

std::optional<std::wstring> StagingTree::findInverse(std::wstring_view source) const
{
  const auto found = m_inverse.find(normalizeVfsPathKey(source));
  if (found == m_inverse.end()) {
    return std::nullopt;
  }
  return found->second;
}

namespace
{
  // All counts are 32-bit. Widen before multiplication even in the x86 compiler.
  void setLayout(BaseSnapshotHeader& header) noexcept
  {
    header.childIndicesByteOffset =
        header.nodesByteOffset + uint64_t{header.nodeCount} * sizeof(BaseNode);
    const auto endOfChildren = header.childIndicesByteOffset +
                               uint64_t{header.childIndexCount} * sizeof(uint32_t);
    constexpr uint64_t mask  = alignof(InverseEntry) - 1;
    header.inverseByteOffset = (endOfChildren + mask) & ~mask;
    header.stringsByteOffset =
        header.inverseByteOffset + uint64_t{header.inverseCount} * sizeof(InverseEntry);
    header.totalBytes =
        header.stringsByteOffset + uint64_t{header.stringCharCount} * sizeof(wchar_t);
  }

  bool appendString(std::wstring& pool, std::wstring_view text, uint32_t& offset,
                    uint16_t& length)
  {
    if (text.empty()) {
      offset = 0;
      length = 0;
      return true;
    }
    if (text.size() > UINT16_MAX || pool.size() > UINT32_MAX - text.size() - 1) {
      return false;
    }
    offset = static_cast<uint32_t>(pool.size());
    length = static_cast<uint16_t>(text.size());
    pool.append(text);
    pool.push_back(L'\0');
    return true;
  }
}  // namespace

std::optional<BaseSnapshot> BaseSnapshot::compile(const StagingTree& staging,
                                                  const wchar_t* shmName,
                                                  uint32_t generation)
{
  std::wstring pool(1, L'\0');
  std::vector<uint32_t> children;
  std::vector<BaseNode> nodes(2);
  // Keys borrow the immutable staging strings. Pool reallocations only change
  // addresses, so store offsets for exact, case-sensitive prefix matches.
  std::unordered_map<std::wstring_view, uint32_t> parentOffsets;
  std::wstring_view lastParent;
  uint32_t lastParentOffset = 0;
  const auto appendTarget   = [&](std::wstring_view target, BaseNode& node) {
    if (target.empty() || !isSeparator(target.back())) {
      return appendString(pool, target, node.targetCharOffset, node.targetCharLen);
    }
    if (target != lastParent) {
      const auto [parent, inserted] =
          parentOffsets.try_emplace(target, static_cast<uint32_t>(pool.size()));
      lastParent       = parent->first;
      lastParentOffset = parent->second;
      if (inserted) {
        return appendString(pool, target, node.targetCharOffset, node.targetCharLen);
      }
    }
    node.targetCharOffset = lastParentOffset;
    node.targetCharLen    = static_cast<uint16_t>(target.size());
    return true;
  };

  // Assign parents before their children so the nearest target is already known.
  std::vector<const StagingNode*> pending{nullptr, &staging.m_root};
  for (uint32_t id = 1; id < pending.size(); ++id) {
    const auto& source = *pending[id];
    if (source.children.size() > UINT32_MAX - pending.size()) {
      return std::nullopt;
    }
    auto& record = nodes[id];
    if (source.target.size() > UINT16_MAX ||
        !appendString(pool, source.name, record.nameCharOffset, record.nameCharLen)) {
      return std::nullopt;
    }

    // The virtual lookup is case-insensitive, but the physical spelling is observable.
    std::wstring_view target = source.target;
    if (!(source.flags & VFS_FLAG_DIRECTORY) && target.size() > source.name.size() &&
        isSeparator(target[target.size() - source.name.size() - 1]) &&
        target.ends_with(source.name)) {
      target.remove_suffix(source.name.size());
      record.targetUsesName = 1;
    }
    if (!appendTarget(target, record)) {
      return std::nullopt;
    }
    record.flags                 = source.flags;
    record.nearestCreateTargetId = (source.flags & VFS_FLAG_CREATETARGET)
                                       ? id
                                       : nodes[record.parentId].nearestCreateTargetId;
    record.firstChildIndex       = static_cast<uint32_t>(children.size());
    record.childCount            = static_cast<uint32_t>(source.children.size());
    for (const auto& [name, child] : source.children) {
      children.push_back(static_cast<uint32_t>(pending.size()));
      pending.push_back(child.get());
    }
    std::sort(children.begin() + record.firstChildIndex, children.end(),
              [&](uint32_t lhs, uint32_t rhs) {
                return ntCiLess(pending[lhs]->name, pending[rhs]->name);
              });
    BaseNode childRecord{};
    childRecord.parentId = id;
    nodes.resize(pending.size(), childRecord);
  }

  if (staging.m_inverse.size() > UINT32_MAX) {
    return std::nullopt;
  }
  std::vector<InverseEntry> inverse;
  inverse.reserve(staging.m_inverse.size());
  for (const auto& [key, target] : staging.m_inverse) {
    InverseEntry entry{};
    if (!appendString(pool, key, entry.sourceKeyCharOffset, entry.sourceKeyCharLen) ||
        !appendString(pool, target, entry.virtualTargetCharOffset,
                      entry.virtualTargetCharLen)) {
      return std::nullopt;
    }
    inverse.push_back(entry);
  }
  const auto keyOf = [&](const InverseEntry& entry) {
    return std::wstring_view(pool).substr(entry.sourceKeyCharOffset,
                                          entry.sourceKeyCharLen);
  };
  std::sort(inverse.begin(), inverse.end(), [&](const auto& lhs, const auto& rhs) {
    return ntCiLess(keyOf(lhs), keyOf(rhs));
  });

  BaseSnapshotHeader header{};
  header.generation      = generation;
  header.nodeCount       = static_cast<uint32_t>(nodes.size());
  header.childIndexCount = static_cast<uint32_t>(children.size());
  header.inverseCount    = static_cast<uint32_t>(inverse.size());
  header.stringCharCount = static_cast<uint32_t>(pool.size());
  setLayout(header);
  auto mapping = Win32SharedMapping::createNewReadWrite(shmName, header.totalBytes);
  if (!mapping) {
    return std::nullopt;
  }
  auto* bytes = mapping->writableData();
  std::memcpy(bytes, &header, sizeof(header));
  const auto writeTable = [&](uint64_t offset, const auto& table) {
    if (!table.empty()) {
      std::memcpy(bytes + static_cast<size_t>(offset), table.data(),
                  table.size() * sizeof(table[0]));
    }
  };
  writeTable(header.nodesByteOffset, nodes);
  writeTable(header.childIndicesByteOffset, children);
  writeTable(header.inverseByteOffset, inverse);
  writeTable(header.stringsByteOffset, pool);
  if (!mapping->remapReadOnly()) {
    return std::nullopt;
  }
  const auto view = BaseSnapshotView::open(mapping->bytes(), generation);
  if (!view) {
    return std::nullopt;
  }
  return BaseSnapshot(std::move(*mapping), *view);
}

std::optional<BaseSnapshot> BaseSnapshot::openReadOnly(const wchar_t* shmName,
                                                       uint32_t expectedGeneration)
{
  auto mapping = Win32SharedMapping::openReadOnly(shmName);
  if (!mapping) {
    return std::nullopt;
  }
  const auto view = BaseSnapshotView::open(mapping->bytes(), expectedGeneration);
  if (!view) {
    return std::nullopt;
  }
  return BaseSnapshot(std::move(*mapping), *view);
}

std::optional<BaseSnapshotView>
BaseSnapshotView::open(std::span<const std::byte> bytes,
                       uint32_t expectedGeneration) noexcept
{
  const SpanReader input(bytes);
  const auto* header = input.ptrAt<BaseSnapshotHeader>(0);
  constexpr BaseSnapshotHeader defaults{};
  if (!header || header->magic != defaults.magic ||
      header->version != defaults.version ||
      (expectedGeneration && header->generation != expectedGeneration) ||
      header->rootNodeId != 1 || header->nodeCount < 2 ||
      header->childIndexCount != header->nodeCount - 2 || !header->stringCharCount) {
    return std::nullopt;
  }
  auto expected = *header;
  setLayout(expected);
  if (header->childIndicesByteOffset != expected.childIndicesByteOffset ||
      header->inverseByteOffset != expected.inverseByteOffset ||
      header->stringsByteOffset != expected.stringsByteOffset ||
      header->totalBytes != expected.totalBytes) {
    return std::nullopt;
  }
  // VirtualQuery reports whole pages. Never let the last page's padding extend a table.
  const auto reader = input.subspan(0, header->totalBytes);
  if (!reader) {
    return std::nullopt;
  }
  const auto nodes =
      reader->sliceAt<BaseNode>(header->nodesByteOffset, header->nodeCount);
  const auto children = reader->sliceAt<uint32_t>(header->childIndicesByteOffset,
                                                  header->childIndexCount);
  const auto inverse =
      reader->sliceAt<InverseEntry>(header->inverseByteOffset, header->inverseCount);
  if (!nodes || !children || !inverse ||
      !reader->wstringAt(header->stringsByteOffset, header->stringCharCount, 0, 0)) {
    return std::nullopt;
  }
  BaseSnapshotView view;
  view.m_reader   = *reader;
  view.m_header   = header;
  view.m_nodes    = *nodes;
  view.m_children = *children;
  view.m_inverse  = *inverse;
  if (!view.validate()) {
    return std::nullopt;
  }
  return view;
}

std::optional<std::wstring_view>
BaseSnapshotView::stringAt(uint32_t offset, uint16_t length) const noexcept
{
  return m_reader.wstringAt(m_header->stringsByteOffset, m_header->stringCharCount,
                            offset, length);
}

std::optional<DecodedBaseNode> BaseSnapshotView::nodeAt(uint32_t id) const noexcept
{
  if (!id || id >= m_nodes.size()) {
    return std::nullopt;
  }
  const auto& node  = m_nodes[id];
  const auto name   = stringAt(node.nameCharOffset, node.nameCharLen);
  const auto target = stringAt(node.targetCharOffset, node.targetCharLen);
  if (!name || !target) {
    return std::nullopt;
  }
  TargetPathView path{*target};
  if (node.targetUsesName) {
    if (node.targetUsesName != 1 || (node.flags & VFS_FLAG_DIRECTORY) ||
        target->empty() || !isSeparator(target->back()) || name->empty() ||
        target->size() + name->size() > UINT16_MAX) {
      return std::nullopt;
    }
    path.fileName = *name;
  }
  return DecodedBaseNode{*name,
                         path,
                         node.flags,
                         node.parentId,
                         node.firstChildIndex,
                         node.childCount,
                         node.nearestCreateTargetId};
}

uint32_t BaseSnapshotView::childNodeIdAt(const DecodedBaseNode& dir,
                                         uint32_t index) const noexcept
{
  if (index >= dir.childCount || dir.firstChildIndex > m_children.size() ||
      index >= m_children.size() - dir.firstChildIndex) {
    return 0;
  }
  const auto id = m_children[dir.firstChildIndex + index];
  return id < m_nodes.size() ? id : 0;
}

bool BaseSnapshotView::validate() const noexcept
{
  constexpr BaseNode sentinel{};
  if (std::memcmp(&m_nodes[0], &sentinel, sizeof(sentinel)) != 0) {
    return false;
  }
  // Parent IDs precede children. Strictly sorted slices and matching back-links
  // account for every non-root node exactly once without a visited set.
  size_t nextChild = 0;
  for (uint32_t id = 1; id < m_nodes.size(); ++id) {
    const auto node = nodeAt(id);
    if (!node || node->firstChildIndex != nextChild ||
        node->childCount > m_children.size() - nextChild ||
        (node->childCount && !(node->flags & VFS_FLAG_DIRECTORY))) {
      return false;
    }
    if (id == 1) {
      if (node->parentId || !node->name.empty() || !node->target.empty() ||
          node->flags != VFS_FLAG_DIRECTORY) {
        return false;
      }
    } else if (!node->parentId || node->parentId >= id || node->name.empty()) {
      return false;
    }
    const auto nearest = (node->flags & VFS_FLAG_CREATETARGET)
                             ? id
                             : m_nodes[node->parentId].nearestCreateTargetId;
    if (node->nearestCreateTargetId != nearest) {
      return false;
    }
    std::wstring_view previous;
    for (uint32_t index = 0; index < node->childCount; ++index) {
      const auto child = nodeAt(m_children[nextChild++]);
      if (!child || child->parentId != id || !ntCiLess(previous, child->name)) {
        return false;
      }
      previous = child->name;
    }
  }
  if (nextChild != m_children.size()) {
    return false;
  }
  std::optional<std::wstring_view> previous;
  for (const auto& entry : m_inverse) {
    const auto key = stringAt(entry.sourceKeyCharOffset, entry.sourceKeyCharLen);
    if (!key || (previous && !ntCiLess(*previous, *key)) ||
        !stringAt(entry.virtualTargetCharOffset, entry.virtualTargetCharLen)) {
      return false;
    }
    previous = key;
  }
  return true;
}

uint32_t BaseSnapshotView::findChild(uint32_t parent,
                                     std::wstring_view name) const noexcept
{
  const auto& directory = m_nodes[parent];
  const auto children =
      m_children.subspan(directory.firstChildIndex, directory.childCount);
  size_t first = 0;
  size_t last  = children.size();
  while (first < last) {
    const auto middle = first + (last - first) / 2;
    const auto id     = children[middle];
    const auto& child = m_nodes[id];
    const auto key    = stringAt(child.nameCharOffset, child.nameCharLen);
    if (!key) {
      return 0;
    }
    const auto order = ntCiCompare(name, *key);
    if (order == 0) {
      return id;
    }
    if (order < 0) {
      last = middle;
    } else {
      first = middle + 1;
    }
  }
  return 0;
}

uint32_t BaseSnapshotView::findNodeId(std::wstring_view path) const noexcept
{
  VfsPathComponents parts(path);
  auto parent = m_header->rootNodeId;
  for (auto name = parts.next(); !name.empty(); name = parts.next()) {
    parent = findChild(parent, name);
    if (!parent) {
      break;
    }
  }
  return parent;
}

std::optional<std::wstring>
BaseSnapshotView::resolveCreateTarget(std::wstring_view path) const
{
  auto parent = m_header->rootNodeId;
  return resolveTarget(path, [&](std::wstring_view name) {
    parent = findChild(parent, name);
    return nodeAt(parent);
  });
}

std::optional<std::wstring_view>
BaseSnapshotView::findInverse(std::wstring_view source) const noexcept
{
  size_t first = 0;
  size_t last  = m_inverse.size();
  while (first < last) {
    const auto middle = first + (last - first) / 2;
    const auto& entry = m_inverse[middle];
    const auto key    = stringAt(entry.sourceKeyCharOffset, entry.sourceKeyCharLen);
    if (!key) {
      return std::nullopt;
    }
    const auto order = comparePathToKey(source, *key);
    if (order == 0) {
      return stringAt(entry.virtualTargetCharOffset, entry.virtualTargetCharLen);
    }
    if (order < 0) {
      last = middle;
    } else {
      first = middle + 1;
    }
  }
  return std::nullopt;
}

}  // namespace usvfs::shared
