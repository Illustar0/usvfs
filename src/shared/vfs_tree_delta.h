#pragma once

#include "vfs_tree_base.h"

#include <atomic>
#include <memory>
#include <vector>

namespace usvfs::shared
{

struct alignas(64) DeltaLogHeader
{
  static constexpr uint32_t windowBytes = 1024 * 1024;
  static constexpr uint32_t maxCapacity = 512 * windowBytes;

  uint32_t magic      = 0x31445655;
  uint32_t windowSize = windowBytes;
  uint32_t capacityBytes;
  uint32_t baseGeneration;
  alignas(8) std::atomic<uint64_t> committedState{0};
  uint8_t reserved[40]{};
};

static_assert(sizeof(DeltaLogHeader) == 64 && alignof(DeltaLogHeader) == 64);
static_assert(offsetof(DeltaLogHeader, committedState) == 16);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

enum class DeltaOp : uint8_t
{
  UpsertFile      = 1,
  UpsertDirectory = 2,
  RemoveMapping   = 3,
  DeleteTombstone = 4,
  ClearAll        = 5,
  UpsertInverse   = 6
};

// Two counted UTF-16 strings follow without terminators. Only the next record
// needs padding, so even odd-length paths keep the target WCHAR-aligned.
struct alignas(4) DeltaRecordHeader
{
  DeltaOp op;
  VfsNodeFlags flags;
  uint8_t overwrite;
  uint8_t reserved;
  uint16_t pathCharLen;
  uint16_t targetCharLen;
};
static_assert(sizeof(DeltaRecordHeader) == 8 && alignof(DeltaRecordHeader) == 4);

class DeltaShm
{
public:
  // One section per generation. Capacity includes the header and is reserved
  // up front, while writers commit one complete window at a time.
  static std::optional<DeltaShm>
  create(const wchar_t* prefix, uint32_t baseGeneration,
         uint64_t capacityBytes = DeltaLogHeader::maxCapacity);
  static std::optional<DeltaShm> openReadOnly(const wchar_t* prefix,
                                              uint32_t expectedGeneration = 0);
  static std::optional<DeltaShm> openReadWrite(const wchar_t* prefix,
                                               uint32_t expectedGeneration = 0);

  // Success means the operation was logged. Replay evaluates its condition against
  // the effective mapping at that position in the log.
  bool append(DeltaOp op, std::wstring_view path = {}, std::wstring_view target = {},
              VfsNodeFlags flags = 0, bool overwrite = true);
  uint32_t appendTombstone(std::wstring_view path, std::wstring_view target);
  uint64_t committedSeq() const noexcept;

private:
  friend class MaterializedDelta;
  struct State;
  explicit DeltaShm(std::shared_ptr<State> state) : m_state(std::move(state)) {}
  static std::optional<DeltaShm> open(const wchar_t* prefix, uint32_t generation,
                                      bool writable);
  std::shared_ptr<State> m_state;
};

// Owned strings remain valid after another thread replays an overwrite or ClearAll.
struct DecodedChildEntry
{
  std::wstring name;
  std::wstring target;
  VfsNodeFlags flags;
};

struct DirectorySnapshot
{
  std::vector<DecodedChildEntry> children;
  std::vector<std::wstring> tombstones;
};

struct Tombstone
{
  std::wstring target;
  uint32_t deletionSequence = 0;
};

// One cursor per materialization. Supply the same immutable base generation to
// replay and queries. Only the process-local overlay needs a reader/writer lock.
class MaterializedDelta
{
public:
  explicit MaterializedDelta(const DeltaShm& log);
  ~MaterializedDelta();
  bool replay(const BaseSnapshotView* base = nullptr);
  uint64_t localSeq() const noexcept;
  uint32_t appendConditionalTombstone(const BaseSnapshotView* base,
                                      std::wstring_view path,
                                      std::optional<std::wstring_view> expectedTarget);
  bool appendIfApplicable(const BaseSnapshotView* base, DeltaOp op,
                          std::wstring_view path, std::wstring_view target,
                          VfsNodeFlags flags = 0, bool overwrite = true);

  std::optional<DecodedChildEntry>
  findNode(std::wstring_view virtualPath, const BaseSnapshotView* base = nullptr) const;
  std::optional<std::wstring>
  resolveCreateTarget(std::wstring_view virtualPath,
                      const BaseSnapshotView* base = nullptr) const;
  std::optional<std::vector<DecodedChildEntry>>
  listDirectoryChildren(std::wstring_view dirPath,
                        const BaseSnapshotView* base = nullptr) const;
  std::optional<DirectorySnapshot>
  snapshotDirectory(std::wstring_view path, const BaseSnapshotView* base) const;
  std::optional<Tombstone> findTombstone(std::wstring_view virtualPath) const;
  std::optional<std::wstring> findInverse(std::wstring_view physicalSource,
                                          const BaseSnapshotView* base = nullptr) const;

private:
  bool canUpsert(std::wstring_view path, bool directory, bool overwrite,
                 const BaseSnapshotView* base) const;
  struct State;
  std::unique_ptr<State> m_state;
};

}  // namespace usvfs::shared
