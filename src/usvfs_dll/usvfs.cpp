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
#include "usvfs.h"
#include "hookmanager.h"
#include "loghelpers.h"
#include "maptracker.h"
#include "redirectiontree.h"
#include "usvfs_version.h"
#include "usvfsparametersprivate.h"
#include <dos_path.h>
#include <inject.h>
#include <ntdll_declarations.h>
#include <sharedparameters.h>
#include <shmlogger.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <stringcast.h>
#include <ttrampolinepool.h>
#include <winapi.h>

// note that there's a mix of boost and std filesystem stuff in this file and
// that they're not completely compatible
#include <array>
#include <filesystem>
#include <mutex>

namespace ush = usvfs::shared;

using usvfs::log::ConvertLogLevel;

usvfs::HookManager* manager    = nullptr;
usvfs::HookContext* context    = nullptr;
HMODULE dllModule              = nullptr;
PVOID exceptionHandler         = nullptr;
CrashDumpsType usvfs_dump_type = CrashDumpsType::None;
std::wstring usvfs_dump_path;

namespace
{

/// Serializes the calls that create and destroy `manager` and `context`. It wraps an
/// SRW lock, which needs no constructor or destructor, for use with std::unique_lock.
struct ConnectionMutex
{
  SRWLOCK srwLock = SRWLOCK_INIT;

  void lock() { ::AcquireSRWLockExclusive(&srwLock); }
  bool try_lock() { return ::TryAcquireSRWLockExclusive(&srwLock) != 0; }
  void unlock() { ::ReleaseSRWLockExclusive(&srwLock); }
} connectionMutex;

/// Takes `connectionMutex`. A thread that cannot wait for running hooks only tries to,
/// since the holder may be waiting for those hooks, and gets an unowned lock if another
/// thread holds it.
std::unique_lock<ConnectionMutex> lockConnection(bool canWaitForHooks)
{
  if (canWaitForHooks) {
    return std::unique_lock(connectionMutex);
  }
  return std::unique_lock(connectionMutex, std::try_to_lock);
}

}  // namespace

bool shouldAddToInverseTree(std::wstring_view name)
{
  return ush::ntCiEndsWith(name, L".exe") || ush::ntCiEndsWith(name, L".dll");
}

//
// Logging
//

namespace
{

/// Registers a logger under `name` that discards every message, unless one is
/// registered already, so that code can log through spdlog::get(name) before
/// usvfsInitLogging() sets up the real one. Threads may call it at once.
void ensureLogger(const char* name)
{
  if (spdlog::get(name)) {
    return;
  }
  try {
    spdlog::create<spdlog::sinks::null_sink_mt>(name);
  } catch (const spdlog::spdlog_ex&) {
    // another thread registered one between the lookup and the registration
  }
}

}  // namespace

void InitLoggingInternal(bool toConsole, bool connectExistingSHM)
{
  try {
    if (!toConsole && !SHMLogger::isInstantiated()) {
      if (connectExistingSHM) {
        SHMLogger::open("usvfs");
      } else {
        SHMLogger::create("usvfs");
      }
    }

    // a temporary logger was created in DllMain
    spdlog::drop("usvfs");
#pragma message("need a customized name for the shm")
    auto logger = spdlog::get("usvfs");
    if (logger.get() == nullptr) {
      logger = toConsole ? spdlog::create<spdlog::sinks::stdout_sink_mt>("usvfs")
                         : spdlog::create<usvfs::sinks::shm_sink>("usvfs", "usvfs");
      logger->set_pattern("%H:%M:%S.%e [%L] %v");
    }
    logger->set_level(spdlog::level::debug);

    spdlog::drop("hooks");
    logger = spdlog::get("hooks");
    if (logger.get() == nullptr) {
      logger = toConsole ? spdlog::create<spdlog::sinks::stdout_sink_mt>("hooks")
                         : spdlog::create<usvfs::sinks::shm_sink>("hooks", "usvfs");
      logger->set_pattern("%H:%M:%S.%e <%P:%t> [%L] %v");
    }
    logger->set_level(spdlog::level::debug);
  } catch (const std::exception&) {
    // TODO should really report this
    // OutputDebugStringA((boost::format("init exception: %1%\n") %
    // e.what()).str().c_str());
    ensureLogger("usvfs");
    ensureLogger("hooks");
  }

  spdlog::get("usvfs")->info("usvfs dll {} initialized in process {}",
                             USVFS_VERSION_STRING, GetCurrentProcessId());
}

void WINAPI usvfsInitLogging(bool toConsole)
{
  InitLoggingInternal(toConsole, false);
}

extern "C" DLLEXPORT bool WINAPI usvfsGetLogMessages(LPSTR buffer, size_t size,
                                                     bool blocking)
{
  buffer[0] = '\0';
  try {
    if (blocking) {
      SHMLogger::instance().get(buffer, size);
      return true;
    } else {
      return SHMLogger::instance().tryGet(buffer, size);
    }
  } catch (const std::exception& e) {
    _snprintf_s(buffer, size, _TRUNCATE, "Failed to retrieve log messages: %s",
                e.what());
    return false;
  }
}

void SetLogLevel(LogLevel level)
{
  spdlog::get("usvfs")->set_level(ConvertLogLevel(level));
  spdlog::get("hooks")->set_level(ConvertLogLevel(level));
}

void WINAPI usvfsUpdateParameters(usvfsParameters* p)
{
  spdlog::get("usvfs")->info("updating parameters:\n"
                             " . debugMode: {}\n"
                             " . log level: {}\n"
                             " . dump type: {}\n"
                             " . dump path: {}\n"
                             " . delay process: {}ms",
                             p->debugMode, usvfsLogLevelToString(p->logLevel),
                             usvfsCrashDumpTypeToString(p->crashDumpsType),
                             p->crashDumpsPath, p->delayProcessMs);

  // update actual values used:
  usvfs_dump_type = p->crashDumpsType;
  usvfs_dump_path =
      ush::string_cast<std::wstring>(p->crashDumpsPath, ush::CodePage::UTF8);
  SetLogLevel(p->logLevel);

  // update parameters in context so spawned process will inherit changes:
  context->setDebugParameters(p->logLevel, p->crashDumpsType, p->crashDumpsPath,
                              std::chrono::milliseconds(p->delayProcessMs));
}

//
// Structured Exception handling
//

std::wstring generate_minidump_name(const wchar_t* dumpPath)
{
  DWORD pid = GetCurrentProcessId();
  wchar_t pname[100];
  if (GetModuleBaseName(GetCurrentProcess(), NULL, pname, _countof(pname)) == 0)
    return std::wstring();

  // find an available name:
  wchar_t dmpFile[MAX_PATH];
  int count = 0;
  _snwprintf_s(dmpFile, _TRUNCATE, L"%s\\%s-%lu.dmp", dumpPath, pname, pid);
  while (winapi::ex::wide::fileExists(dmpFile)) {
    if (++count > 99)
      return std::wstring();
    _snwprintf_s(dmpFile, _TRUNCATE, L"%s\\%s-%lu_%02d.dmp", dumpPath, pname, pid,
                 count);
  }
  return dmpFile;
}

int createMiniDumpImpl(PEXCEPTION_POINTERS exceptionPtrs, CrashDumpsType type,
                       const wchar_t* dumpPath, HMODULE dbgDLL)
{
  typedef BOOL(WINAPI * FuncMiniDumpWriteDump)(
      HANDLE process, DWORD pid, HANDLE file, MINIDUMP_TYPE dumpType,
      const PMINIDUMP_EXCEPTION_INFORMATION exceptionParam,
      const PMINIDUMP_USER_STREAM_INFORMATION userStreamParam,
      const PMINIDUMP_CALLBACK_INFORMATION callbackParam);

  // notice we avoid logging here on purpose because this is called from the VEHandler
  // and the logger can crash it in extreme cases.
  // additionally it is also called for MO crashes which use it's own logging.
  winapi::ex::wide::createPath(dumpPath);

  auto dmpName = generate_minidump_name(dumpPath);
  if (dmpName.empty())
    return 4;

  FuncMiniDumpWriteDump funcDump = reinterpret_cast<FuncMiniDumpWriteDump>(
      GetProcAddress(dbgDLL, "MiniDumpWriteDump"));
  if (!funcDump)
    return 5;

  HANDLE dumpFile = winapi::wide::createFile(dmpName)
                        .createAlways()
                        .access(GENERIC_WRITE)
                        .share(FILE_SHARE_WRITE)();
  if (dumpFile != INVALID_HANDLE_VALUE) {
    DWORD dumpType = MiniDumpNormal | MiniDumpWithHandleData |
                     MiniDumpWithUnloadedModules | MiniDumpWithProcessThreadData;
    if (type == CrashDumpsType::Data)
      dumpType |= MiniDumpWithDataSegs;
    if (type == CrashDumpsType::Full)
      dumpType |= MiniDumpWithFullMemory;

    _MINIDUMP_EXCEPTION_INFORMATION exceptionInfo;
    exceptionInfo.ThreadId          = GetCurrentThreadId();
    exceptionInfo.ExceptionPointers = exceptionPtrs;
    exceptionInfo.ClientPointers    = FALSE;

    BOOL success = funcDump(GetCurrentProcess(), GetCurrentProcessId(), dumpFile,
                            static_cast<MINIDUMP_TYPE>(dumpType), &exceptionInfo,
                            nullptr, nullptr);

    CloseHandle(dumpFile);

    return success ? 0 : 7;
  } else
    return 6;
}

int WINAPI usvfsCreateMiniDump(PEXCEPTION_POINTERS exceptionPtrs, CrashDumpsType type,
                               const wchar_t* dumpPath)
{
  if (type == CrashDumpsType::None)
    return 0;

  int res = 1;
  if (HMODULE dbgDLL = LoadLibraryW(L"dbghelp.dll")) {
    try {
      res = createMiniDumpImpl(exceptionPtrs, type, dumpPath, dbgDLL);
    } catch (...) {
      res = 2;
    }
    FreeLibrary(dbgDLL);
  }
  return res;
}

static bool exceptionInUSVFS(PEXCEPTION_POINTERS exceptionPtrs)
{
  if (!dllModule)  // shouldn't happen, check just in case
    return true;   // create dump to better understand how this could happen

  std::pair<uintptr_t, uintptr_t> range = winapi::ex::getSectionRange(dllModule);

  uintptr_t exceptionAddress =
      reinterpret_cast<uintptr_t>(exceptionPtrs->ExceptionRecord->ExceptionAddress);

  return range.first <= exceptionAddress && exceptionAddress < range.second;
}

LONG WINAPI VEHandler(PEXCEPTION_POINTERS exceptionPtrs)
{
  // NOTICE: don't use logger in VEHandler as it can cause another fault causing
  // VEHandler to be called again and so on.

  if (HookLib::TrampolinePool::processShutdownInProgress() ||
      (exceptionPtrs->ExceptionRecord->ExceptionCode < 0x80000000)  // non-critical
      ||
      (exceptionPtrs->ExceptionRecord->ExceptionCode == 0xe06d7363)) {  // cpp exception
    // don't report non-critical exceptions
    return EXCEPTION_CONTINUE_SEARCH;
  }
  /*
  if (((exceptionPtrs->ExceptionRecord->ExceptionFlags & EXCEPTION_NONCONTINUABLE) != 0)
  || (exceptionPtrs->ExceptionRecord->ExceptionCode == 0xe06d7363)) {
    // don't want to break on non-critical exceptions. 0xe06d7363 indicates a C++
  exception. why are those marked non-continuable? return EXCEPTION_CONTINUE_SEARCH;
  }
  */

  // VEHandler is called on "first-chance" exceptions which might be caught and handled.
  // Ideally we would like to use an UnhandledExceptionFilter but that fails to catch
  // crashes inside our hooks at least on x64, which is the main reason why want a crash
  // collection from usvfs. As a workaround/compromise we catch vectored exception but
  // only ones that originate directly within the usvfs code:
  if (!exceptionInUSVFS(exceptionPtrs))
    return EXCEPTION_CONTINUE_SEARCH;

  // disable our hooking mechanism to increase chances the dump writing won't crash
  HookLib::TrampolinePool& trampPool = HookLib::TrampolinePool::instance();
  if (&trampPool) {  // need to test this in case of crash before TrampolinePool
                     // initialized
    trampPool.setBlock(true);
  }

  usvfsCreateMiniDump(exceptionPtrs, usvfs_dump_type, usvfs_dump_path.c_str());

  return EXCEPTION_CONTINUE_SEARCH;
}

//
// Exported functions
//

void __cdecl InitHooks(LPVOID parameters, size_t)
{
  InitLoggingInternal(false, true);

  const usvfsParameters* params = reinterpret_cast<usvfsParameters*>(parameters);

  // there is already a wait in the constructor of HookManager, but this one is useful
  // to debug code here (from experience... ), should not wait twice since the second
  // will return true immediately
  if (params->debugMode) {
    while (!::IsDebuggerPresent()) {
      // wait for debugger to attach
      ::Sleep(100);
    }
  }

  usvfs_dump_type = params->crashDumpsType;
  usvfs_dump_path =
      ush::string_cast<std::wstring>(params->crashDumpsPath, ush::CodePage::UTF8);

  if (params->delayProcessMs > 0) {
    ::Sleep(static_cast<unsigned long>(params->delayProcessMs));
  }

  SetLogLevel(params->logLevel);

  if (exceptionHandler == nullptr) {
    if (usvfs_dump_type != CrashDumpsType::None)
      exceptionHandler = ::AddVectoredExceptionHandler(0, VEHandler);
  } else {
    spdlog::get("usvfs")->info("vectored exception handler already active");
    // how did this happen??
  }

  spdlog::get("usvfs")->info(
      "inithooks called {0} in process {1}:{2} (log level {3}, dump type {4}, dump "
      "path {5})",
      params->instanceName, winapi::ansi::getModuleFileName(nullptr),
      ::GetCurrentProcessId(), static_cast<int>(params->logLevel),
      static_cast<int>(params->crashDumpsType), params->crashDumpsPath);

  try {
    std::vector<std::wstring> libraries;
    {
      // Released before loading the libraries, whose DllMain may connect or disconnect.
      std::unique_lock lock(connectionMutex);
      manager = new usvfs::HookManager(*params, dllModule);

      auto exePath = boost::dll::program_location();
      libraries = manager->context()->librariesToForceLoad(exePath.filename().c_str());
    }
    for (auto library : libraries) {
      if (std::filesystem::exists(library)) {
        const auto ret = LoadLibraryExW(library.c_str(), NULL, 0);
        if (ret) {
          spdlog::get("usvfs")->info("inithooks succeeded to force load {0}",
                                     ush::string_cast<std::string>(library).c_str());
        } else {
          spdlog::get("usvfs")->critical(
              "inithooks failed to force load {0}",
              ush::string_cast<std::string>(library).c_str());
        }
      }
    }

    spdlog::get("usvfs")->info("inithooks in process {0} successful",
                               ::GetCurrentProcessId());

  } catch (const std::exception& e) {
    spdlog::get("usvfs")->debug("failed to initialise hooks: {0}", e.what());
  }
}

void WINAPI usvfsGetCurrentVFSName(char* buffer, size_t size)
{
  const auto name = context->publishedParameters().currentSHMName();
  ush::strncpy_sz(buffer, name.c_str(), size);
}

/// Removes the hooks and frees the context, with `connectionMutex` held. Returns false,
/// leaving the VFS connected, when hooks are installed and the calling thread cannot
/// wait for them to return.
static bool disconnectLocked(bool canWaitForHooks)
{
  ensureLogger("usvfs");
  spdlog::get("usvfs")->debug("remove from process {}", GetCurrentProcessId());

  if (manager != nullptr) {
    if (!canWaitForHooks) {
      return false;
    }
    HookLib::TrampolinePool::instance().blockAndWait();
    delete manager;
    manager = nullptr;
  }

  if (context != nullptr) {
    delete context;
    context = nullptr;
    spdlog::get("usvfs")->debug("vfs unloaded");
  }
  return true;
}

static BOOL connectVfs(const usvfsParameters* params, usvfs::HookContext::Mode mode)
{
  // before the try, as its handler logs
  ensureLogger("usvfs");
  try {
    const bool canWaitForHooks = HookLib::TrampolinePool::canBlockAndWait();
    const auto lock            = lockConnection(canWaitForHooks);
    if (!lock.owns_lock() || !disconnectLocked(canWaitForHooks)) {
      SetLastError(ERROR_BUSY);
      return FALSE;
    }
    context = new usvfs::HookContext(*params, dllModule, mode);

    return TRUE;
  } catch (const std::exception& e) {
    spdlog::get("usvfs")->debug("failed to connect to vfs: {}", e.what());
    return FALSE;
  }
}

BOOL WINAPI usvfsCreateVFS(const usvfsParameters* params)
{
  return connectVfs(params, usvfs::HookContext::Mode::Create);
}

BOOL WINAPI usvfsConnectVFS(const usvfsParameters* params)
{
  return connectVfs(params, usvfs::HookContext::Mode::Connect);
}

void WINAPI usvfsDisconnectVFS()
{
  // Guards external callers, such as a DllMain detach handler, since usvfs itself never
  // disconnects during process shutdown. Windows may already have ended threads that
  // hold hook locks, so waiting for the running hooks could never finish.
  if (HookLib::TrampolinePool::processShutdownInProgress()) {
    return;
  }

  const bool canWaitForHooks = HookLib::TrampolinePool::canBlockAndWait();
  const auto lock            = lockConnection(canWaitForHooks);
  if (!lock.owns_lock() || !disconnectLocked(canWaitForHooks)) {
    SetLastError(ERROR_BUSY);
  }
}

BOOL WINAPI usvfsGetVFSProcessList(size_t* count, LPDWORD processIDs)
{
  if (count == nullptr) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  const auto pids = context ? context->runningProcesses() : std::vector<DWORD>{};
  if (processIDs != nullptr) {
    std::copy_n(pids.begin(), std::min(*count, pids.size()), processIDs);
  }
  *count = pids.size();
  return TRUE;
}

BOOL WINAPI usvfsGetVFSProcessList2(size_t* count, DWORD** buffer)
{
  if (!count || !buffer) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  *count  = 0;
  *buffer = nullptr;

  const auto pids = context ? context->runningProcesses() : std::vector<DWORD>{};

  if (pids.empty()) {
    return TRUE;
  }

  auto* result = static_cast<DWORD*>(std::calloc(pids.size(), sizeof(DWORD)));
  if (result == nullptr) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
  }
  std::copy(pids.begin(), pids.end(), result);
  *count  = pids.size();
  *buffer = result;

  return TRUE;
}

void WINAPI usvfsClearVirtualMappings()
{
  context->vfs().clear();
}

// A missing parent can be real below the last mapped directory. Dummies keep
// that physical prefix for later links without redirecting opens.
static DWORD checkLinkParents(ush::VfsNamespace& vfs, std::wstring_view path,
                              ush::DirectoryMergeOptions* merge = nullptr)
{
  ush::VfsPathComponents parts(path);
  auto name = parts.next();
  std::wstring key;
  std::wstring physical;
  if (name == L"\\\\") {
    const auto server = parts.next();
    const auto share  = parts.next();
    if (server.empty() || share.empty()) {
      return ERROR_PATH_NOT_FOUND;
    }
    key = L"\\\\";
    key.append(server).push_back(L'\\');
    name = share;
  }
  for (auto next = parts.next(); !next.empty(); next = parts.next()) {
    key.append(name);
    if (const auto node = vfs.findNode(key)) {
      if (!(node->flags & ush::VFS_FLAG_DIRECTORY)) {
        return ERROR_INVALID_DATA;
      }
      physical = node->target.empty() ? key : node->target;
    } else {
      if (physical.empty()) {
        physical = key;
      } else {
        if (physical.back() != L'\\' && physical.back() != L'/') {
          physical.push_back(L'\\');
        }
        physical.append(name);
      }
      if (physical.size() == 2 && physical[1] == L':') {
        physical.push_back(L'\\');
      }
      const auto attributes = ::GetFileAttributesW(ush::toWin32Path(physical).c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES ||
          !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return ERROR_PATH_NOT_FOUND;
      }
      if (merge) {
        merge->dummyParents.push_back({key, physical});
      } else {
        vfs.addDirectory(key, physical, ush::VFS_FLAG_DUMMY, false);
      }
    }
    key.push_back(L'\\');
    name = next;
  }
  return ERROR_SUCCESS;
}

// The key the redirection tree files `path`, a fully qualified path a caller links,
// under, as the hooks key the paths they look up; `path` as it is for one to no drive
// or share.
static std::wstring treeKeyOfLinkPath(LPCWSTR path)
{
  const auto dosPath = ush::DosPath::fromFullPath(path);
  return dosPath ? usvfs::treeKeyOf(*dosPath) : std::wstring(path);
}

static std::vector<std::wstring> wideSkipList(const std::vector<std::string>& entries)
{
  std::vector<std::wstring> result;
  result.reserve(entries.size());
  for (const auto& entry : entries) {
    result.push_back(ush::string_cast<std::wstring>(entry, ush::CodePage::UTF8));
  }
  return result;
}

static bool fileNameInSkipSuffixes(std::wstring_view name,
                                   const std::vector<std::wstring>& suffixes)
{
  return std::ranges::any_of(suffixes, [&](const auto& suffix) {
    return ush::ntCiEndsWith(name, suffix);
  });
}

BOOL WINAPI usvfsVirtualLinkFile(LPCWSTR source, LPCWSTR destination,
                                 unsigned int flags)
{
  if (context == nullptr || source == nullptr || destination == nullptr) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  // TODO difference between winapi and ntdll api regarding system32 vs syswow64
  // (and other windows links?)
  try {
    auto& vfs                 = context->vfs();
    const auto destinationKey = treeKeyOfLinkPath(destination);
    if (checkLinkParents(vfs, destinationKey) != ERROR_SUCCESS) {
      SetLastError(ERROR_PATH_NOT_FOUND);
      return FALSE;
    }
    if (fileNameInSkipSuffixes(source, wideSkipList(context->skipFileSuffixes()))) {
      return (flags & LINKFLAG_FAILIFSKIPPED) ? FALSE : TRUE;
    }
    if (!vfs.addFile(destinationKey, source, 0, !(flags & LINKFLAG_FAILIFEXISTS))) {
      SetLastError(ERROR_FILE_EXISTS);
      return FALSE;
    }
    if (shouldAddToInverseTree(source) &&
        !vfs.setInverse(treeKeyOfLinkPath(source), destination)) {
      SetLastError(ERROR_INVALID_DATA);
      return FALSE;
    }
    return TRUE;
  } catch (const std::exception& e) {
    spdlog::get("usvfs")->error("failed to copy file {}", e.what());
    // TODO: no clue what's wrong
    SetLastError(ERROR_INVALID_DATA);
    return FALSE;
  }
}

namespace
{
struct DirectoryScanner
{
  const std::vector<std::wstring> skipDirectories;
  const std::vector<std::wstring> skipFileSuffixes;
  const unsigned int flags;
  winapi::ex::wide::ReparseCycleGuard ancestors;
  alignas(FILE_FULL_DIR_INFORMATION)
      std::array<std::byte, winapi::ex::wide::kDirectoryScanBufferSize> buffer;

  DirectoryScanner(const usvfs::HookContext& hooks, unsigned int linkFlags)
      : skipDirectories(wideSkipList(hooks.skipDirectories())),
        skipFileSuffixes(wideSkipList(hooks.skipFileSuffixes())), flags(linkFlags)
  {}

  DWORD scan(ush::ScannedDirectory& root)
  {
    // Descendants may cross MAX_PATH even when the mount root is short.
    const auto dosPath = ush::DosPath::fromFullPath(root.source);
    const auto path    = dosPath ? dosPath->verbatimWin32Path() : root.source;
    if (!ancestors.enterRoot(path.c_str())) {
      return ERROR_PATH_NOT_FOUND;
    }
    return scanChildren(root, path);
  }

private:
  static std::wstring below(const std::wstring& parent, std::wstring_view name)
  {
    std::wstring result(parent);
    if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
      result.push_back(L'\\');
    }
    result.append(name);
    return result;
  }

  DWORD scanChildren(ush::ScannedDirectory& parent, const std::wstring& path)
  {
    auto result = winapi::ex::wide::scanDirectory(path.c_str(), L"*", buffer);
    if (result.error != ERROR_SUCCESS) {
      return result.error;
    }
    for (auto& entry : result.entries) {
      auto& name = entry.fileName;
      if (name == L"." || name == L"..") {
        continue;
      }
      const bool directory = (entry.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      const bool skipped =
          directory ? std::ranges::any_of(skipDirectories,
                                          [&](const auto& skip) {
                                            return ush::ntCiEquals(name, skip);
                                          })
                    : fileNameInSkipSuffixes(name, skipFileSuffixes);
      if (skipped) {
        if (flags & LINKFLAG_FAILIFSKIPPED) {
          return ERROR_INVALID_DATA;
        }
        continue;
      }
      if (!directory) {
        const bool inverse = shouldAddToInverseTree(name);
        parent.files.push_back({std::move(name), inverse});
        continue;
      }

      // Directory enumeration supplies long names, including below an aliased root.
      auto destination = below(parent.destinationKey, name);
      if ((flags & LINKFLAG_FAILIFEXISTS) &&
          winapi::ex::wide::fileExists(destination.c_str())) {
        return ERROR_FILE_EXISTS;
      }
      const auto childPath = below(path, name);
      if (!ancestors.tryEnterChild(childPath.c_str(), entry.attributes)) {
        continue;
      }
      auto& child          = parent.directories.emplace_back();
      child.source         = below(parent.source, name);
      child.sourceKey      = below(parent.sourceKey, name);
      child.destinationKey = std::move(destination);
      const DWORD error    = scanChildren(child, childPath);
      ancestors.leave();
      if (error != ERROR_SUCCESS) {
        return error;
      }
    }
    return ERROR_SUCCESS;
  }
};
}  // namespace

BOOL WINAPI usvfsVirtualLinkDirectoryStatic(LPCWSTR source, LPCWSTR destination,
                                            unsigned int flags)
{
  if (context == nullptr || source == nullptr || destination == nullptr) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  try {
    if ((flags & LINKFLAG_FAILIFEXISTS) && winapi::ex::wide::fileExists(destination)) {
      SetLastError(ERROR_FILE_EXISTS);
      return FALSE;
    }

    auto& vfs = context->vfs();
    ush::ScannedDirectory root;
    root.destinationKey = treeKeyOfLinkPath(destination);
    root.source         = source;
    if (flags & LINKFLAG_RECURSIVE) {
      root.sourceKey    = treeKeyOfLinkPath(source);
      const DWORD error = DirectoryScanner(*context, flags).scan(root);
      if (error != ERROR_SUCCESS) {
        SetLastError(error);
        return FALSE;
      }
    }
    ush::DirectoryMergeOptions options;
    options.createTarget    = (flags & LINKFLAG_CREATETARGET) != 0;
    options.failIfExists    = (flags & LINKFLAG_FAILIFEXISTS) != 0;
    const DWORD parentError = checkLinkParents(vfs, root.destinationKey, &options);
    if (parentError != ERROR_SUCCESS) {
      SetLastError(parentError);
      return FALSE;
    }
    const DWORD mergeError = vfs.mergeDirectory(root, options);
    if (mergeError != ERROR_SUCCESS) {
      SetLastError(mergeError);
      return FALSE;
    }
    return TRUE;
  } catch (const std::exception& e) {
    spdlog::get("usvfs")->error("failed to link directory {}", e.what());
    SetLastError(ERROR_INVALID_DATA);
    return FALSE;
  }
}

BOOL WINAPI usvfsCreateProcessHooked(LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
                                     LPSECURITY_ATTRIBUTES lpProcessAttributes,
                                     LPSECURITY_ATTRIBUTES lpThreadAttributes,
                                     BOOL bInheritHandles, DWORD dwCreationFlags,
                                     LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory,
                                     LPSTARTUPINFOW lpStartupInfo,
                                     LPPROCESS_INFORMATION lpProcessInformation)
{
  if (context == nullptr || lpStartupInfo == nullptr ||
      lpProcessInformation == nullptr) {
    ::SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  bool blacklisted;
  std::wstring dllPath;
  usvfsParameters callParameters;
  try {
    blacklisted = context->executableBlacklisted(lpApplicationName, lpCommandLine);
    if (!blacklisted) {
      dllPath        = context->dllPath();
      callParameters = context->callParameters();
    }
  } catch (const std::exception& e) {
    spdlog::get("usvfs")->error("failed to prepare process: {}", e.what());
    logExtInfo(e, LogLevel::Error);
    ::SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  BOOL susp   = dwCreationFlags & CREATE_SUSPENDED;
  DWORD flags = dwCreationFlags | CREATE_SUSPENDED;

  BOOL res = CreateProcessW(lpApplicationName, lpCommandLine, lpProcessAttributes,
                            lpThreadAttributes, bInheritHandles, flags, lpEnvironment,
                            lpCurrentDirectory, lpStartupInfo, lpProcessInformation);
  if (!res) {
    spdlog::get("usvfs")->error("failed to spawn {}",
                                ush::string_cast<std::string>(lpCommandLine));
    return FALSE;
  }

  if (!blacklisted) {
    try {
      usvfs::injectProcess(dllPath, callParameters, *lpProcessInformation);
    } catch (const std::exception& e) {
      ::TerminateProcess(lpProcessInformation->hProcess, 1);
      ::CloseHandle(lpProcessInformation->hProcess);
      ::CloseHandle(lpProcessInformation->hThread);
      *lpProcessInformation = {};
      spdlog::get("usvfs")->error("failed to inject: {}", e.what());
      logExtInfo(e, LogLevel::Error);
      ::SetLastError(ERROR_INVALID_PARAMETER);
      return FALSE;
    }
  }

  if (!susp) {
    ResumeThread(lpProcessInformation->hThread);
  }

  return TRUE;
}

BOOL WINAPI usvfsCreateVFSDump(LPSTR buffer, size_t* size)
{
  if (context == nullptr || size == nullptr) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }

  std::ostringstream output;
  context->vfs().dumpTree(output);
  const auto str        = output.str();
  const size_t required = str.size() + 1;
  const bool success    = buffer != nullptr && *size >= required;
  if (buffer != nullptr && *size > 0) {
    strncpy_s(buffer, *size, str.c_str(), _TRUNCATE);
  }
  *size = required;
  return success ? TRUE : FALSE;
}

VOID WINAPI usvfsBlacklistExecutable(LPCWSTR executableName)
{
  context->blacklistExecutable(executableName);
}

VOID WINAPI usvfsClearExecutableBlacklist()
{
  context->clearExecutableBlacklist();
}

VOID WINAPI usvfsAddSkipFileSuffix(LPCWSTR fileSuffix)
{
  context->addSkipFileSuffix(fileSuffix);
}

VOID WINAPI usvfsClearSkipFileSuffixes()
{
  context->clearSkipFileSuffixes();
}

VOID WINAPI usvfsAddSkipDirectory(LPCWSTR directory)
{
  context->addSkipDirectory(directory);
}

VOID WINAPI usvfsClearSkipDirectories()
{
  context->clearSkipDirectories();
}

VOID WINAPI usvfsForceLoadLibrary(LPCWSTR processName, LPCWSTR libraryPath)
{
  context->forceLoadLibrary(processName, libraryPath);
}

VOID WINAPI usvfsClearLibraryForceLoads()
{
  context->clearLibraryForceLoads();
}

VOID WINAPI usvfsPrintDebugInfo()
{
  context->callParameters();
  const auto& vfs = context->vfs();
  spdlog::get("usvfs")->warn("===== debug {} =====", vfs.shmName());
  const void* buffer = nullptr;
  size_t bufferSize  = 0;
  const auto owner   = vfs.getBuffer(buffer, bufferSize);
  std::ostringstream temp;
  for (size_t i = 0; i < bufferSize; ++i) {
    temp << std::hex << std::setfill('0') << std::setw(2)
         << static_cast<unsigned>(static_cast<const unsigned char*>(buffer)[i]) << " ";
    if ((i % 16) == 15) {
      spdlog::get("usvfs")->info("{}", temp.str());
      temp.str("");
      temp.clear();
    }
  }
  if (!temp.str().empty()) {
    spdlog::get("usvfs")->info("{}", temp.str());
  }
  spdlog::get("usvfs")->warn("===== / debug {} =====", vfs.shmName());
}

const char* WINAPI usvfsVersionString()
{
  return USVFS_VERSION_STRING;
}

//
// DllMain
//

BOOL APIENTRY DllMain(HMODULE module, DWORD reasonForCall, LPVOID reserved)
{
  switch (reasonForCall) {
  case DLL_PROCESS_ATTACH: {
    dllModule = module;
  } break;
  case DLL_PROCESS_DETACH: {
    // A null `reserved` means the DLL is unloaded, or failed to load, while the process
    // keeps handling exceptions, so the handler must not outlive the code it points to.
    // A terminating process takes the handler with it.
    if (reserved == nullptr && exceptionHandler)
      ::RemoveVectoredExceptionHandler(exceptionHandler);
  } break;
  case DLL_THREAD_ATTACH: {
  } break;
  case DLL_THREAD_DETACH: {
    HookLib::TrampolinePool::releaseThreadState();
  } break;
  }

  return TRUE;
}
