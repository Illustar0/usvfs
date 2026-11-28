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
#include <format>
#include <string>
#include <utility>

#include <spdlog/spdlog.h>

#include <boost/filesystem.hpp>

#include "inject.h"
#include <exceptionex.h>
#include <formatters.h>
#include <injectlib.h>
#include <loghelpers.h>
#include <pch.h>
#include <stringcast.h>
#include <stringutils.h>
#include <usvfsparametersprivate.h>
#include <winapi.h>

namespace ush = usvfs::shared;

using namespace winapi;

void usvfs::injectProcess(const std::wstring& applicationPath,
                          const usvfsParameters& parameters,
                          const PROCESS_INFORMATION& processInfo)
{
  injectProcess(applicationPath, parameters, processInfo.hProcess, processInfo.hThread);
}

void usvfs::injectProcess(const std::wstring& applicationPath,
                          const usvfsParameters& parameters, HANDLE processHandle,
                          HANDLE threadHandle)
{
  if (threadHandle == nullptr || threadHandle == INVALID_HANDLE_VALUE) {
    USVFS_THROW_EXCEPTION(usage_error()
                          << ex_msg("injection needs the initial thread of a process "
                                    "created suspended"));
  }
  const DWORD processId       = ::GetProcessId(processHandle);
  const DWORD threadProcessId = ::GetProcessIdOfThread(threadHandle);
  const DWORD threadId        = ::GetThreadId(threadHandle);
  if (processId == 0 || threadProcessId == 0 || threadId == 0) {
    throw ush::windows_error("failed to identify the process or thread to inject");
  }
  if (threadProcessId != processId) {
    USVFS_THROW_EXCEPTION(usage_error()
                          << ex_msg("the thread is not in the process to inject"));
  }

#ifdef _WIN64
  constexpr USHORT CURRENT_MACHINE = IMAGE_FILE_MACHINE_AMD64;
#else
  constexpr USHORT CURRENT_MACHINE = IMAGE_FILE_MACHINE_I386;
#endif
  const USHORT targetMachine = winapi::ex::getProcessMachine(processHandle);
  if (targetMachine != IMAGE_FILE_MACHINE_AMD64 &&
      targetMachine != IMAGE_FILE_MACHINE_I386) {
    USVFS_THROW_EXCEPTION(
        incompatibility_error() << ex_msg(std::format(
            "unsupported target process architecture: {:#x}", targetMachine)));
  }
  const bool sameBitness = (targetMachine == CURRENT_MACHINE);

  boost::filesystem::path binPath = boost::filesystem::path(applicationPath);
  spdlog::get("usvfs")->info("injecting to process {} with {} bitness", processId,
                             sameBitness ? "same" : "different");

  if (sameBitness) {
    static constexpr auto USVFS_DLL =
#ifdef _WIN64
        L"usvfs_x64.dll";
#else
        L"usvfs_x86.dll";
#endif
    const auto& preferedDll         = binPath / USVFS_DLL;
    boost::filesystem::path dllPath = preferedDll;
    bool dllFound                   = boost::filesystem::exists(dllPath);
    // support for runing tests using a usvfs dll in lib folder (and proxy under bin):
    if (!dllFound && binPath.filename() == L"bin") {
      dllPath  = binPath.parent_path() / L"lib" / USVFS_DLL;
      dllFound = boost::filesystem::exists(dllPath);
    }
    if (!dllFound) {
      USVFS_THROW_EXCEPTION(
          file_not_found_error()
          << ex_msg(std::string("dll missing: ") +
                    ush::string_cast<std::string>(preferedDll.wstring()).c_str()));
    }

    spdlog::get("usvfs")->info("dll path: {}", dllPath.wstring());

    InjectLib::InjectDLL(processHandle, threadHandle, dllPath.c_str(), "InitHooks",
                         &parameters, sizeof(parameters));

    spdlog::get("usvfs")->info("injection to same bitness process {} successful",
                               processId);
  } else {
    // first try platform specific proxy exe:
    static constexpr auto USVFS_PREFERED_EXE =
#ifdef _WIN64
        L"usvfs_proxy_x86.exe";
#else
        L"usvfs_proxy_x64.exe";
#endif
    const auto& preferedExe         = binPath / USVFS_PREFERED_EXE;
    boost::filesystem::path exePath = preferedExe;
    bool exeFound                   = boost::filesystem::exists(exePath);
    // support for runing tests using a usvfs dll in lib folder (and proxy under bin):
    if (!exeFound && binPath.filename() == L"lib") {
      exePath  = binPath.parent_path() / L"bin" / USVFS_PREFERED_EXE;
      exeFound = boost::filesystem::exists(exePath);
    }
    // finally fallback to old proxy naming (but only for 64bit as we don't have a 64bit
    // proxy in this case):
#ifdef _WIN64
    if (!exeFound) {
      exePath  = binPath / L"usvfs_proxy.exe";
      exeFound = boost::filesystem::exists(exePath);
    }
#endif
    if (!exeFound) {
      USVFS_THROW_EXCEPTION(file_not_found_error() << ex_msg(
                                std::string("usvfs proxy not found: ") +
                                ush::string_cast<std::string>(preferedExe.wstring())));
    } else
      spdlog::get("usvfs")->info("using usvfs proxy: {}",
                                 ush::string_cast<std::string>(preferedExe.wstring()));
    // need to use proxy aplication to inject
    auto proxyProcess =
        std::move(wide::createProcess(exePath.wstring())
                      .arg(L"--instance")
                      .arg(ush::string_cast<std::wstring>(parameters.instanceName))
                      .arg(L"--pid")
                      .arg(processId)
                      .arg(L"--tid")
                      .arg(threadId));

    process::Result result = proxyProcess();
    if (!result.valid) {
      USVFS_THROW_EXCEPTION(unknown_error()
                            << ex_msg(std::string("failed to start proxy ") +
                                      ush::string_cast<std::string>(exePath.wstring()))
                            << ex_win_errcode(result.errorCode));
    } else {
      // wait for proxy completion. this shouldn't take long, 15 seconds is very
      // generous
      switch (WaitForSingleObject(result.processInfo.hProcess, 15000)) {
      case WAIT_TIMEOUT: {
        spdlog::get("usvfs")->debug("proxy timeout");
        TerminateProcess(result.processInfo.hProcess, 1);
        USVFS_THROW_EXCEPTION(timeout_error()
                              << ex_msg(std::string("proxy didn't complete in time")));
      } break;
      case WAIT_FAILED: {
        spdlog::get("usvfs")->debug("proxy wait failed");
        TerminateProcess(result.processInfo.hProcess, 1);
        USVFS_THROW_EXCEPTION(unknown_error()
                              << ex_msg(
                                     std::string("failed to wait for proxy completion"))
                              << ex_win_errcode(result.errorCode));
      } break;
      default: {
        DWORD exitCode = 0;
        if (!GetExitCodeProcess(result.processInfo.hProcess, &exitCode)) {
          USVFS_THROW_EXCEPTION(unknown_error()
                                << ex_msg("failed to read the exit code of the proxy")
                                << ex_win_errcode(GetLastError()));
        }
        // the proxy logs why it failed
        if (exitCode != 0) {
          USVFS_THROW_EXCEPTION(unknown_error() << ex_msg(std::format(
                                    "proxy failed with exit code {:#x}", exitCode)));
        }
        spdlog::get("usvfs")->debug("proxy run successful");
      } break;
      }
    }
  }
}
