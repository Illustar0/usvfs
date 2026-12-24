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
#include "hookcontext.h"
#include "exceptionex.h"
#include "hookcallcontext.h"
#include "hooks/kernel32.h"
#include "loghelpers.h"
#include "usvfs.h"
#include <shared_memory.h>
#include <sharedparameters.h>
#include <usvfsparameters.h>
#include <winapi.h>

namespace bi = boost::interprocess;
using usvfs::shared::SharedMemoryT;
using usvfs::shared::VoidAllocatorT;

using namespace usvfs;
namespace ush = usvfs::shared;

HookContext* HookContext::s_Instance = nullptr;
std::atomic<std::uint64_t> HookContext::s_Generation{0};

void printBuffer(const char* buffer, size_t size)
{
  static const int bufferSize = 16 * 3;
  char temp[bufferSize + 1];
  temp[bufferSize] = '\0';

  for (size_t i = 0; i < size; ++i) {
    size_t offset = i % 16;
    _snprintf(&temp[offset * 3], 3, "%02x ", (unsigned char)buffer[i]);
    if (offset == 15) {
      spdlog::get("hooks")->info("{0:x} - {1}", i - offset, temp);
    }
  }

  spdlog::get("hooks")->info(temp);
}

HookContext::HookContext(const usvfsParameters& params, HMODULE module)
    : m_ConfigurationSHM(bi::open_or_create, params.instanceName, 64 * 1024),
      m_vfs(retrieveParameters(params)), m_DLLModule(module)
{
  if (s_Instance != nullptr) {
    throw std::runtime_error("singleton duplicate instantiation (HookContext)");
  }

  spdlog::get("usvfs")->debug("context current shm: {}",
                              m_Parameters->currentSHMName());

  s_Instance = this;
  ++s_Generation;
}

void HookContext::remove(const char* instanceName)
{
  bi::shared_memory_object::remove(instanceName);
}

HookContext::~HookContext()
{
  spdlog::get("usvfs")->info("releasing hook context");

  clearDirectoryTrackers();
  s_Instance = nullptr;
}

shared::VfsNamespace HookContext::retrieveParameters(const usvfsParameters& params)
{
  std::pair<SharedParameters*, SharedMemoryT::size_type> res =
      m_ConfigurationSHM.find<SharedParameters>("parameters");

  const bool host = res.first == nullptr;
  if (host) {
    spdlog::get("usvfs")->info("create config in {}", ::GetCurrentProcessId());

    res.first = m_ConfigurationSHM.construct<SharedParameters>("parameters")(
        params, VoidAllocatorT(m_ConfigurationSHM.get_segment_manager()));

    if (res.first == nullptr) {
      USVFS_THROW_EXCEPTION(bi::bad_alloc());
    }
  } else {
    spdlog::get("usvfs")->info("access existing config in {}", ::GetCurrentProcessId());
  }

  spdlog::get("usvfs")->info("{} processes", res.first->registeredProcessCount());

  m_Parameters = res.first;
  if (host) {
    return shared::VfsNamespace::createHost(params.instanceName);
  }
  return shared::VfsNamespace::openAttached(params.instanceName,
                                            m_Parameters->vfsGeneration());
}

HookContext::ConstPtr HookContext::readAccess(const char*)
{
  BOOST_ASSERT(s_Instance != nullptr);

  s_Instance->m_Lock.lockShared();
  return ConstPtr(s_Instance, unlockShared);
}

HookContext::Ptr HookContext::writeAccess(const char*)
{
  BOOST_ASSERT(s_Instance != nullptr);

  s_Instance->m_Lock.lockExclusive();
  return Ptr(s_Instance, unlock);
}

std::uint64_t HookContext::generation()
{
  return s_Generation.load();
}

void HookContext::setDebugParameters(LogLevel level, CrashDumpsType dumpType,
                                     const std::string& dumpPath,
                                     std::chrono::milliseconds delayProcess)
{
  m_Parameters->setDebugParameters(level, dumpType, dumpPath, delayProcess);
}

usvfsParameters HookContext::callParameters() const
{
  if (m_vfs.isHost()) {
    const auto publication = m_vfs.ensurePublished();
    m_Parameters->setVfsGeneration(publication.generation, publication.baseShmName,
                                   publication.deltaShmPrefix);
  }
  return m_Parameters->makeLocal();
}

std::wstring HookContext::dllPath() const
{
  std::wstring path = winapi::wide::getModuleFileName(m_DLLModule);
  return boost::filesystem::path(path).parent_path().make_preferred().wstring();
}

void HookContext::registerProcess(DWORD pid)
{
  m_Parameters->registerProcess(pid);
}

void HookContext::unregisterCurrentProcess()
{
  m_Parameters->unregisterProcess(::GetCurrentProcessId());
}

std::vector<DWORD> HookContext::runningProcesses()
{
  m_Parameters->removeExitedProcesses();
  return m_Parameters->registeredProcesses();
}

void HookContext::blacklistExecutable(const std::wstring& wexe)
{
  const auto exe = shared::string_cast<std::string>(wexe, shared::CodePage::UTF8);

  spdlog::get("usvfs")->debug("blacklisting '{}'", exe);
  m_Parameters->blacklistExecutable(exe);
}

void HookContext::clearExecutableBlacklist()
{
  spdlog::get("usvfs")->debug("clearing blacklist");
  m_Parameters->clearExecutableBlacklist();
}

BOOL HookContext::executableBlacklisted(LPCWSTR wapp, LPCWSTR wcmd) const
{
  std::string app;
  if (wapp) {
    app = ush::string_cast<std::string>(wapp, ush::CodePage::UTF8);
  }

  std::string cmd;
  if (wcmd) {
    cmd = ush::string_cast<std::string>(wcmd, ush::CodePage::UTF8);
  }

  return m_Parameters->executableBlacklisted(app, cmd);
}

void usvfs::HookContext::addSkipFileSuffix(const std::wstring& fileSuffix)
{
  const auto fsuffix =
      shared::string_cast<std::string>(fileSuffix, shared::CodePage::UTF8);

  if (fsuffix.empty()) {
    return;
  }

  spdlog::get("usvfs")->debug("added skip file suffix '{}'", fsuffix);
  m_Parameters->addSkipFileSuffix(fsuffix);
}

void usvfs::HookContext::clearSkipFileSuffixes()
{
  spdlog::get("usvfs")->debug("clearing skip file suffixes");
  m_Parameters->clearSkipFileSuffixes();
}

std::vector<std::string> usvfs::HookContext::skipFileSuffixes() const
{
  return m_Parameters->skipFileSuffixes();
}

void usvfs::HookContext::addSkipDirectory(const std::wstring& directory)
{
  const auto dir = shared::string_cast<std::string>(directory, shared::CodePage::UTF8);

  if (dir.empty()) {
    return;
  }

  spdlog::get("usvfs")->debug("added skip directory '{}'", dir);
  m_Parameters->addSkipDirectory(dir);
}

void usvfs::HookContext::clearSkipDirectories()
{
  spdlog::get("usvfs")->debug("clearing skip directories");
  m_Parameters->clearSkipDirectories();
}

std::vector<std::string> usvfs::HookContext::skipDirectories() const
{
  return m_Parameters->skipDirectories();
}

void HookContext::forceLoadLibrary(const std::wstring& wprocess,
                                   const std::wstring& wpath)
{
  const auto process =
      shared::string_cast<std::string>(wprocess, shared::CodePage::UTF8);

  const auto path = shared::string_cast<std::string>(wpath, shared::CodePage::UTF8);

  spdlog::get("usvfs")->debug("adding forced library '{}' for process '{}'", path,
                              process);

  m_Parameters->addForcedLibrary(process, path);
}

void HookContext::clearLibraryForceLoads()
{
  spdlog::get("usvfs")->debug("clearing forced libraries");
  m_Parameters->clearForcedLibraries();
}

std::vector<std::wstring>
HookContext::librariesToForceLoad(const std::wstring& processName)
{
  const auto v = m_Parameters->forcedLibraries(
      shared::string_cast<std::string>(processName, shared::CodePage::UTF8));

  std::vector<std::wstring> wv;
  for (const auto& s : v) {
    wv.push_back(shared::string_cast<std::wstring>(s, shared::CodePage::UTF8));
  }

  return wv;
}

void HookContext::unlock(HookContext* instance)
{
  instance->m_Lock.unlock();
}

void HookContext::unlockShared(const HookContext* instance)
{
  instance->m_Lock.unlock();
}

// deprecated
//
extern "C" DLLEXPORT HookContext* __cdecl
CreateHookContext(const USVFSParameters& oldParams, HMODULE module)
{
  const usvfsParameters p(oldParams);
  return usvfsCreateHookContext(p, module);
}

extern "C" DLLEXPORT usvfs::HookContext* WINAPI
usvfsCreateHookContext(const usvfsParameters& params, HMODULE module)
{
  return new HookContext(params, module);
}
