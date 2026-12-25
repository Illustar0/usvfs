#pragma once

#include "dllimport.h"
#include "usvfsparameters.h"
#include <boost/container/flat_map.hpp>
#include <shared_memory.h>

namespace usvfs
{

namespace shared
{
  struct VfsPublication;
}

struct VfsIdentity
{
  uint64_t session;
  uint32_t generation;
};

class ForcedLibrary
{
public:
  ForcedLibrary(const std::string& processName, const std::string& libraryPath,
                const shared::VoidAllocatorT& allocator);

  std::string processName() const;
  std::string libraryPath() const;

private:
  shared::StringT m_processName;
  shared::StringT m_libraryPath;
};

class DLLEXPORT SharedParameters
{
public:
  SharedParameters()                                             = delete;
  SharedParameters(const SharedParameters& reference)            = delete;
  SharedParameters& operator=(const SharedParameters& reference) = delete;

  SharedParameters(const usvfsParameters& reference, uint64_t session,
                   const shared::VoidAllocatorT& allocator);

  usvfsParameters makeLocal() const;

  std::string instanceName() const;
  std::string currentSHMName() const;
  std::string currentInverseSHMName() const;
  VfsIdentity vfsIdentity() const;
  void resetSession(const usvfsParameters& reference, uint64_t session);
  void publishVfs(const shared::VfsPublication& publication);

  void setDebugParameters(LogLevel level, CrashDumpsType dumpType,
                          const std::string& dumpPath,
                          std::chrono::milliseconds delayProcess);

  std::size_t registeredProcessCount() const;
  /// Returns the registered processes, including any that exited since the last
  /// removeExitedProcesses().
  std::vector<DWORD> registeredProcesses() const;
  void registerProcess(DWORD pid);
  void unregisterProcess(DWORD pid);
  /// Removes the processes that have exited, including those that never unregistered.
  void removeExitedProcesses();

  void blacklistExecutable(const std::string& name);
  void clearExecutableBlacklist();
  bool executableBlacklisted(const std::string& app, const std::string& cmd) const;

  void addSkipFileSuffix(const std::string& fileSuffix);
  void clearSkipFileSuffixes();
  std::vector<std::string> skipFileSuffixes() const;

  void addSkipDirectory(const std::string& directory);
  void clearSkipDirectories();
  std::vector<std::string> skipDirectories() const;

  void addForcedLibrary(const std::string& process, const std::string& path);
  std::vector<std::string> forcedLibraries(const std::string& processName);
  void clearForcedLibraries();

private:
  using StringAllocatorT = shared::VoidAllocatorT::rebind<shared::StringT>::other;

  using ProcessAllocatorT =
      shared::VoidAllocatorT::rebind<std::pair<DWORD, FILETIME>>::other;

  using ForcedLibraryAllocatorT = shared::VoidAllocatorT::rebind<ForcedLibrary>::other;

  using ProcessBlacklist =
      boost::container::flat_set<shared::StringT, std::less<shared::StringT>,
                                 StringAllocatorT>;

  using ProcessList =
      boost::container::flat_map<DWORD, FILETIME, std::less<DWORD>, ProcessAllocatorT>;

  using FileSuffixSkipList =
      boost::container::flat_set<shared::StringT, std::less<shared::StringT>,
                                 StringAllocatorT>;

  using DirectorySkipList =
      boost::container::flat_set<shared::StringT, std::less<shared::StringT>,
                                 StringAllocatorT>;

  using ForcedLibraries =
      boost::container::slist<ForcedLibrary, ForcedLibraryAllocatorT>;

  mutable bi::interprocess_mutex m_mutex;
  uint64_t m_vfsSession;
  uint32_t m_vfsGeneration{0};
  shared::StringT m_instanceName;
  shared::StringT m_currentSHMName;
  shared::StringT m_currentInverseSHMName;
  bool m_debugMode;
  LogLevel m_logLevel;
  CrashDumpsType m_crashDumpsType;
  shared::StringT m_crashDumpsPath;
  std::chrono::milliseconds m_delayProcess;
  ProcessBlacklist m_processBlacklist;
  ProcessList m_processList;
  FileSuffixSkipList m_fileSuffixSkipList;
  DirectorySkipList m_directorySkipList;
  ForcedLibraries m_forcedLibraries;
};

}  // namespace usvfs
