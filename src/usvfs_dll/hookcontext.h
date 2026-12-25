/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.

This file is part of usvfs.

usvfs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

usvfs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with usvfs. If not, see <http://www.gnu.org/licenses/>.
*/
#pragma once

#include "dllimport.h"
#include "recursive_shared_lock.h"
#include "redirectiontree.h"
#include <exceptionex.h>
#include <shared_memory.h>
#include <usvfsparameters.h>
#include <usvfsparametersprivate.h>
#include <winapi.h>

#include <atomic>
#include <cstdint>

namespace usvfs
{

class DLLEXPORT SharedParameters;

/**
 * @brief context available to hooks. This is protected by a many-reader
 * single-writer mutex
 */
class HookContext
{

public:
  typedef std::unique_ptr<const HookContext, void (*)(const HookContext*)> ConstPtr;
  typedef std::unique_ptr<HookContext, void (*)(HookContext*)> Ptr;
  typedef unsigned int DataIDT;

public:
  enum class Mode
  {
    Connect,
    Create
  };

  HookContext(const usvfsParameters& params, HMODULE module, Mode mode = Mode::Connect);

  HookContext(const HookContext& reference) = delete;

  DLLEXPORT ~HookContext();

  HookContext& operator=(const HookContext& reference) = delete;

  /**
   * @brief get read access to the context, which other readers share. A thread may
   * take it again while it holds read or write access.
   * @return smart ptr to the context. mutex will automatically be released when
   * this leaves scope
   */
  static ConstPtr readAccess(const char* source);

  /**
   * @brief get write access to the context. A thread may take it again while it holds
   * write access, but not while it holds read access, as that would deadlock.
   * @return smart ptr to the context. mutex will automatically be released when
   * this leaves scope
   * @throws std::logic_error if the calling thread holds read access
   */
  static Ptr writeAccess(const char* source);

  /**
   * @return a number that changes whenever a context is created, so that state the
   * hooks keep outside the context can tell whether the current context built it.
   * Read without the lock.
   */
  static std::uint64_t generation();

  shared::VfsNamespace& vfs() { return m_vfs; }
  const shared::VfsNamespace& vfs() const { return m_vfs; }
  RedirectionTreeContainer& redirectionTable() { return m_compatibilityTable; }

  /**
   * @return the parameters passed in on dll initialisation
   */
  usvfsParameters callParameters() const;
  const SharedParameters& publishedParameters() const;

  /**
   * @return path to the calling library itself
   */
  std::wstring dllPath() const;

  /**
   * @brief get access to custom data
   * @note the caller gains write access to the data, independent on the lock on
   * the context
   *       as a whole. The caller himself has to ensure thread safety
   */
  template <typename T>
  T& customData(DataIDT id) const
  {
    auto iter = m_CustomData.find(id);
    if (iter == m_CustomData.end()) {
      iter = m_CustomData.insert(std::make_pair(id, T())).first;
    }
    // std::map is supposed to not invalidate any iterators when elements are
    // added
    // so it should be safe to return a pointer here
    T* res = boost::any_cast<T>(&iter->second);
    return *res;
  }

  void registerProcess(DWORD pid);
  void unregisterCurrentProcess();
  /// Removes the registered processes that have exited and returns the others.
  std::vector<DWORD> runningProcesses();

  void blacklistExecutable(const std::wstring& executableName);
  void clearExecutableBlacklist();
  BOOL executableBlacklisted(LPCWSTR lpApplicationName, LPCWSTR lpCommandLine) const;

  void addSkipFileSuffix(const std::wstring& fileSuffix);
  void clearSkipFileSuffixes();
  std::vector<std::string> skipFileSuffixes() const;

  void addSkipDirectory(const std::wstring& directory);
  void clearSkipDirectories();
  std::vector<std::string> skipDirectories() const;

  void forceLoadLibrary(const std::wstring& processName,
                        const std::wstring& libraryPath);
  void clearLibraryForceLoads();
  std::vector<std::wstring> librariesToForceLoad(const std::wstring& processName);

  void setDebugParameters(LogLevel level, CrashDumpsType dumpType,
                          const std::string& dumpPath,
                          std::chrono::milliseconds delayProcess);

private:
  static void unlock(HookContext* instance);
  static void unlockShared(const HookContext* instance);

  shared::VfsNamespace retrieveParameters(const usvfsParameters& params, Mode mode);

private:
  static HookContext* s_Instance;
  static std::atomic<std::uint64_t> s_Generation;

  shared::SharedMemoryT m_ConfigurationSHM;
  SharedParameters* m_Parameters{nullptr};
  mutable shared::VfsNamespace m_vfs;
  RedirectionTreeContainer m_compatibilityTable{m_vfs};

  mutable std::map<DataIDT, boost::any> m_CustomData;

  HMODULE m_DLLModule;

  mutable RecursiveSharedLock m_Lock;
};

}  // namespace usvfs

extern "C" DLLEXPORT usvfs::HookContext* WINAPI
usvfsCreateHookContext(const usvfsParameters& params, HMODULE module);

class PreserveGetLastError
{
public:
  PreserveGetLastError() : m_err(GetLastError()) {}
  ~PreserveGetLastError() { SetLastError(m_err); }

private:
  DWORD m_err;
};

// declare an identifier that is guaranteed to be unique across the application
#define DATA_ID(name) static const usvfs::HookContext::DataIDT name = __COUNTER__

// set of macros. These ensure a call context is created but most of all these
// ensure exceptions are caught.

#define READ_CONTEXT() HookContext::readAccess(__MYFUNC__)
#define WRITE_CONTEXT() HookContext::writeAccess(__MYFUNC__)

// An exception before the system call must fail the hook. If bookkeeping
// throws afterwards, keep the completed call's result and last error.
#define HOOK_START_GROUP(group)                                                        \
  {                                                                                    \
    bool completedCall = false;                                                        \
    try {                                                                              \
      HookCallContext callContext(group);

#define HOOK_START                                                                     \
  {                                                                                    \
    bool completedCall = false;                                                        \
    try {                                                                              \
      HookCallContext callContext;

#define HOOK_CATCH(result, ...)                                                        \
  }                                                                                    \
  catch (const std::exception& e)                                                      \
  {                                                                                    \
    const DWORD error = completedCall ? ::GetLastError() : ERROR_UNHANDLED_EXCEPTION;  \
    spdlog::get("usvfs")->error(__VA_ARGS__);                                          \
    logExtInfo(e);                                                                     \
    ::SetLastError(error);                                                             \
    return result;                                                                     \
  }                                                                                    \
  }

#define HOOK_END_WITH_RESULT(result)                                                   \
  HOOK_CATCH(result, "exception in {0}: {1}", __MYFUNC__, e.what())
#define HOOK_END HOOK_END_WITH_RESULT(res)
#define HOOK_ENDP(param)                                                               \
  HOOK_CATCH(res, "exception in {0} ({1}): {2}", __MYFUNC__, param, e.what())

#define PRE_REALCALL callContext.restoreLastError();
#define POST_REALCALL                                                                  \
  callContext.updateLastError();                                                       \
  completedCall = true;
