#pragma once

#include "vfs_tree_delta.h"

#include <iosfwd>
#include <shared_mutex>

namespace usvfs::shared
{
struct VfsPublication
{
  uint64_t session;
  uint32_t generation;
  std::string baseShmName;
  std::string deltaShmPrefix;
};

// A scan owns its names until the merge. Only directories need full paths;
// files inherit their parent's prefixes regardless of which mod owns that node.
struct ScannedDirectory
{
  struct File
  {
    std::wstring name;
    bool linkInverse;
  };

  std::wstring source;
  std::wstring sourceKey;
  std::wstring destinationKey;
  std::vector<File> files;
  std::vector<ScannedDirectory> directories;
};

struct DirectoryMergeOptions
{
  struct DummyParent
  {
    std::wstring key;
    std::wstring target;
  };

  bool createTarget = false;
  bool failIfExists = false;
  std::vector<DummyParent> dummyParents;
};

// The host stages one mount at a time. Attached namespaces pin the generation they
// opened, even while the host builds the next one. Never acquire a HookContext
// lock from here: publication can run under shared context access.
class VfsNamespace
{
public:
  static VfsNamespace createHost(std::string instanceName);
  static VfsNamespace openAttached(std::string instanceName, uint64_t session,
                                   uint32_t generation);
  bool isHost() const noexcept { return m_host; }
  uint64_t session() const noexcept { return m_session; }
  VfsPublication ensurePublished();
  void clear();
  DWORD mergeDirectory(const ScannedDirectory& directory,
                       const DirectoryMergeOptions& options);

  bool addFile(std::wstring_view path, std::wstring_view target, VfsNodeFlags flags = 0,
               bool overwrite = true);
  bool addDirectory(std::wstring_view path, std::wstring_view target,
                    VfsNodeFlags flags = VFS_FLAG_DIRECTORY, bool overwrite = true);
  bool addChildFile(std::wstring_view parent, std::wstring_view name,
                    std::wstring_view target, VfsNodeFlags flags = 0,
                    bool overwrite = true);
  bool addChildDirectory(std::wstring_view parent, std::wstring_view name,
                         std::wstring_view target,
                         VfsNodeFlags flags = VFS_FLAG_DIRECTORY,
                         bool overwrite     = true);
  bool removeMapping(std::wstring_view path, std::wstring_view expectedTarget = {});
  bool
  removeWithTombstone(std::wstring_view path,
                      std::optional<std::wstring_view> expectedTarget = std::nullopt);
  bool addTombstone(std::wstring_view path, std::wstring_view recreateTarget);
  bool setInverse(std::wstring_view source, std::wstring_view target,
                  bool overwrite = true);

  std::optional<DecodedChildEntry> findNode(std::wstring_view path) const;
  std::optional<std::wstring> findInverse(std::wstring_view source) const;
  std::optional<std::wstring> findTombstone(std::wstring_view path) const;
  std::optional<std::wstring> findRecreateTarget(std::wstring_view path) const;
  std::optional<std::wstring> resolveCreateTarget(std::wstring_view path) const;
  std::optional<std::vector<DecodedChildEntry>>
  listDirectoryChildren(std::wstring_view path) const;
  std::optional<DirectorySnapshot> snapshotDirectory(std::wstring_view path) const;

  void dumpTree(std::ostream& output) const;
  std::string shmName() const;
  // The caller keeps the returned owner until it finishes reading the bytes.
  std::shared_ptr<const BaseSnapshot> getBuffer(const void*& buffer,
                                                size_t& size) const;

private:
  VfsNamespace(std::string instanceName, uint64_t session, uint32_t generation,
               bool host);
  VfsPublication names(uint32_t generation) const;
  const BaseSnapshotView* base() const noexcept;
  const MaterializedDelta* overlay() const;
  const MaterializedDelta& replayedDelta() const;
  std::optional<DecodedChildEntry> lookup(std::wstring_view path) const;
  std::optional<std::wstring> localTombstone(std::wstring_view path) const;
  std::optional<std::vector<DecodedChildEntry>>
  childrenOf(std::wstring_view path) const;
  DWORD checkDirectoryMerge(const ScannedDirectory& directory,
                            const DirectoryMergeOptions& options) const;
  bool setInverseLocked(std::wstring_view source, std::wstring_view target,
                        bool overwrite);
  bool upsertLocked(std::wstring_view path, std::wstring_view target,
                    VfsNodeFlags flags, bool overwrite);

  mutable std::shared_mutex m_mutex;
  const std::string m_instance;
  const uint64_t m_session;
  const bool m_host;
  bool m_frozen;
  VfsPublication m_publication;
  StagingTree m_staging;
  std::unordered_map<std::wstring, Tombstone, NtCiHash, NtCiEqual> m_tombstones;
  std::shared_ptr<BaseSnapshot> m_base;
  std::optional<DeltaShm> m_delta;
  std::unique_ptr<MaterializedDelta> m_materialized;
};
}  // namespace usvfs::shared
