#pragma once

#include "nt_case.h"
#include "win32_shm.h"

#include <memory>
#include <string>
#include <unordered_map>

namespace usvfs::shared
{
using VfsNodeFlags                                  = uint8_t;
inline constexpr VfsNodeFlags VFS_FLAG_DIRECTORY    = 0x01;
inline constexpr VfsNodeFlags VFS_FLAG_DUMMY        = 0x02;
inline constexpr VfsNodeFlags VFS_FLAG_CREATETARGET = 0x10;

// Empty means end of input. A UNC root is a distinct synthetic component.
class VfsPathComponents
{
public:
  explicit VfsPathComponents(std::wstring_view path) noexcept;
  std::wstring_view next() noexcept;

private:
  std::wstring_view m_remaining;
  bool m_unc;
};

std::wstring normalizeVfsPathKey(std::wstring_view path);

struct StagingNode
{
  std::wstring name;
  std::wstring target;
  VfsNodeFlags flags = VFS_FLAG_DIRECTORY;
  std::unordered_map<std::wstring, std::unique_ptr<StagingNode>, NtCiHash, NtCiEqual>
      children;
};

class StagingTree
{
public:
  // Returned pointers survive sibling insertion and overlays, but not subtree removal.
  StagingNode* addFile(std::wstring_view virtualPath, std::wstring_view target,
                       VfsNodeFlags flags = 0, bool overwrite = true);
  StagingNode* addDirectory(std::wstring_view virtualPath, std::wstring_view target,
                            VfsNodeFlags flags = VFS_FLAG_DIRECTORY,
                            bool overwrite     = true);
  StagingNode* addChildFile(StagingNode* parent, std::wstring_view childName,
                            std::wstring_view target, VfsNodeFlags flags = 0,
                            bool overwrite = true);
  StagingNode* addChildDirectory(StagingNode* parent, std::wstring_view childName,
                                 std::wstring_view target,
                                 VfsNodeFlags flags = VFS_FLAG_DIRECTORY,
                                 bool overwrite     = true);
  // A null parent starts a mount at a full path. Descendants use just their name.
  StagingNode* mergeDirectory(StagingNode* parent, std::wstring_view pathOrName,
                              std::wstring_view target, bool createTarget);
  bool removeNode(std::wstring_view virtualPath, std::wstring_view expectedTarget = {});
  void clear();
  const StagingNode* findNode(std::wstring_view virtualPath) const noexcept;
  std::optional<std::wstring> resolveCreateTarget(std::wstring_view virtualPath) const;
  bool setInverse(std::wstring_view physicalSource, std::wstring_view virtualTarget,
                  bool overwrite = true);
  std::optional<std::wstring> findInverse(std::wstring_view physicalSource) const;

private:
  friend class BaseSnapshot;
  StagingNode* addPath(std::wstring_view path, std::wstring_view target,
                       VfsNodeFlags flags, bool overwrite);
  StagingNode m_root;
  std::unordered_map<std::wstring, std::wstring, NtCiHash, NtCiEqual> m_inverse;
};

struct alignas(64) BaseSnapshotHeader
{
  uint32_t magic   = 0x31425655;
  uint32_t version = 1;
  uint64_t totalBytes;
  uint32_t generation;
  uint32_t rootNodeId = 1;
  uint32_t nodeCount;
  uint32_t childIndexCount;
  uint32_t inverseCount;
  uint32_t stringCharCount;
  // Nodes always follow this cache line. Storing a fourth offset would grow the
  // aligned header to 128 bytes on both architectures.
  static constexpr uint64_t nodesByteOffset = 64;
  uint64_t childIndicesByteOffset;
  uint64_t inverseByteOffset;
  uint64_t stringsByteOffset;
};

struct alignas(8) BaseNode
{
  uint32_t parentId;
  uint32_t nameCharOffset;
  uint16_t nameCharLen;
  VfsNodeFlags flags;
  uint8_t targetUsesName;
  uint32_t targetCharOffset;
  uint16_t targetCharLen;
  uint16_t pad;
  uint32_t firstChildIndex;
  uint32_t childCount;
  uint32_t nearestCreateTargetId;
};

struct alignas(8) InverseEntry
{
  uint32_t sourceKeyCharOffset;
  uint16_t sourceKeyCharLen;
  uint16_t pad0;
  uint32_t virtualTargetCharOffset;
  uint16_t virtualTargetCharLen;
  uint16_t pad1;
};

static_assert(sizeof(BaseSnapshotHeader) == 64 && alignof(BaseSnapshotHeader) == 64);
static_assert(sizeof(BaseNode) == 32 && alignof(BaseNode) == 8);
static_assert(sizeof(InverseEntry) == 16 && alignof(InverseEntry) == 8);

// Both parts borrow their storage. Only callers returning an owned path need
// to join them, so tree traversal and validation remain allocation-free.
struct TargetPathView
{
  std::wstring_view prefix;
  std::wstring_view fileName{};

  bool empty() const noexcept { return prefix.empty() && fileName.empty(); }
  std::wstring copy() const;
};

struct DecodedBaseNode
{
  std::wstring_view name;
  TargetPathView target;
  VfsNodeFlags flags;
  uint32_t parentId;
  uint32_t firstChildIndex;
  uint32_t childCount;
  uint32_t nearestCreateTargetId;
};

// The backing bytes must remain immutable and mapped for the lifetime of this view
// and all string views obtained from it.
class BaseSnapshotView
{
public:
  static std::optional<BaseSnapshotView> open(std::span<const std::byte> bytes,
                                              uint32_t expectedGeneration = 0) noexcept;
  std::span<const std::byte> bytes() const noexcept { return m_reader.bytes(); }
  const BaseSnapshotHeader& header() const noexcept { return *m_header; }
  uint32_t findNodeId(std::wstring_view virtualPath) const noexcept;
  std::optional<DecodedBaseNode> nodeAt(uint32_t nodeId) const noexcept;
  uint32_t childNodeIdAt(const DecodedBaseNode& dir, uint32_t index) const noexcept;
  template <typename Visitor>
  void forEachChild(uint32_t dirNodeId, Visitor&& visit) const
  {
    const auto dir = nodeAt(dirNodeId);
    if (!dir) {
      return;
    }
    for (uint32_t index = 0; index < dir->childCount; ++index) {
      const auto id = childNodeIdAt(*dir, index);
      if (const auto child = nodeAt(id)) {
        visit(id, *child);
      }
    }
  }
  std::optional<std::wstring> resolveCreateTarget(std::wstring_view virtualPath) const;
  std::optional<std::wstring_view>
  findInverse(std::wstring_view physicalSource) const noexcept;

private:
  BaseSnapshotView() = default;
  bool validate() const noexcept;
  uint32_t findChild(uint32_t parent, std::wstring_view name) const noexcept;
  std::optional<std::wstring_view> stringAt(uint32_t offset,
                                            uint16_t length) const noexcept;
  SpanReader m_reader;
  const BaseSnapshotHeader* m_header = nullptr;
  std::span<const BaseNode> m_nodes;
  std::span<const uint32_t> m_children;
  std::span<const InverseEntry> m_inverse;
};

class BaseSnapshot : private BaseSnapshotView
{
public:
  static std::optional<BaseSnapshot>
  compile(const StagingTree& staging, const wchar_t* shmName, uint32_t generation);
  static std::optional<BaseSnapshot> openReadOnly(const wchar_t* shmName,
                                                  uint32_t expectedGeneration = 0);
  const BaseSnapshotView& view() const noexcept { return *this; }
  using BaseSnapshotView::bytes;
  using BaseSnapshotView::childNodeIdAt;
  using BaseSnapshotView::findInverse;
  using BaseSnapshotView::findNodeId;
  using BaseSnapshotView::forEachChild;
  using BaseSnapshotView::header;
  using BaseSnapshotView::nodeAt;
  using BaseSnapshotView::resolveCreateTarget;

private:
  BaseSnapshot(Win32SharedMapping mapping, BaseSnapshotView view)
      : BaseSnapshotView(view), m_mapping(std::move(mapping))
  {}
  Win32SharedMapping m_mapping;
};

}  // namespace usvfs::shared
