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
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <boost/filesystem.hpp>
#include <boost/predef.h>

#include "injectlib.h"
#include <exceptionex.h>
#include <stringcast.h>
#include <winapi.h>
// local version of asmjit with warning suppression
#include "asmjit_sane.h"

using namespace asmjit;
using namespace usvfs::shared;

#if BOOST_ARCH_X86_64
using namespace x86;
constexpr USHORT CURRENT_MACHINE = IMAGE_FILE_MACHINE_AMD64;
#elif BOOST_ARCH_X86_32
using namespace asmjit::x86;
constexpr USHORT CURRENT_MACHINE = IMAGE_FILE_MACHINE_I386;
#else
#error "unsupported architecture"
#endif

namespace
{

constexpr size_t MAX_INIT_FUNCTION_LENGTH = 20;

/// What the injection routine reads in the target process. The user data for the init
/// function follows it, aligned for any standard-layout payload.
struct alignas(std::max_align_t) RemoteData
{
  decltype(&::LoadLibraryW) loadLibrary;
  decltype(&::GetProcAddress) getProcAddress;
  char initFunction[MAX_INIT_FUNCTION_LENGTH + 1];
  WCHAR dllName[MAX_PATH];
};

int32_t displacementOf(size_t offset)
{
  return static_cast<int32_t>(offset);
}

/// Emits `VOID CALLBACK routine(RemoteData* data)`, which loads the dll and calls its
/// init function. It is an ordinary function: the APC dispatcher calls it and it
/// returns there, so it leaves the shadow stack of the thread balanced. It reaches
/// memory only through `data`, so it runs at whatever address it is copied to.
void emitInjectionRoutine(X86Assembler& assembler, LPCSTR initFunction,
                          bool hasUserData, size_t userDataSize, bool skipInit)
{
  Label done        = assembler.newLabel();
  Label missingInit = assembler.newLabel();

#if BOOST_ARCH_X86_64
  assembler.push(rbx);
  // home space for the callees; with the push above, rsp is 16-byte aligned at the
  // calls
  assembler.sub(rsp, 32);
  assembler.mov(rbx, rcx);

  assembler.lea(rcx, ptr(rbx, displacementOf(offsetof(RemoteData, dllName))));
  assembler.call(
      assembler.intptr_ptr(rbx, displacementOf(offsetof(RemoteData, loadLibrary))));
  assembler.test(rax, rax);
  assembler.jz(done);

  if (initFunction != nullptr) {
    assembler.mov(rcx, rax);
    assembler.lea(rdx, ptr(rbx, displacementOf(offsetof(RemoteData, initFunction))));
    assembler.call(assembler.intptr_ptr(
        rbx, displacementOf(offsetof(RemoteData, getProcAddress))));
    assembler.test(rax, rax);
    assembler.jz(skipInit ? done : missingInit);

    if (hasUserData) {
      assembler.lea(rcx, ptr(rbx, displacementOf(sizeof(RemoteData))));
      assembler.mov(rdx, imm(static_cast<int64_t>(userDataSize)));
    } else {
      assembler.xor_(ecx, ecx);
      assembler.xor_(edx, edx);
    }
    assembler.call(rax);
  }

  assembler.bind(done);
  assembler.add(rsp, 32);
  assembler.pop(rbx);
  assembler.ret();
#else
  assembler.push(ebx);
  // the argument, above the saved ebx and the return address
  assembler.mov(ebx, ptr(esp, 8));

  assembler.lea(eax, ptr(ebx, displacementOf(offsetof(RemoteData, dllName))));
  assembler.push(eax);
  assembler.call(
      assembler.intptr_ptr(ebx, displacementOf(offsetof(RemoteData, loadLibrary))));
  assembler.test(eax, eax);
  assembler.jz(done);

  if (initFunction != nullptr) {
    assembler.lea(ecx, ptr(ebx, displacementOf(offsetof(RemoteData, initFunction))));
    assembler.push(ecx);
    assembler.push(eax);
    assembler.call(assembler.intptr_ptr(
        ebx, displacementOf(offsetof(RemoteData, getProcAddress))));
    assembler.test(eax, eax);
    assembler.jz(skipInit ? done : missingInit);

    // the init function is __cdecl, so its arguments are removed here
    if (hasUserData) {
      assembler.push(imm(static_cast<int64_t>(userDataSize)));
      assembler.lea(ecx, ptr(ebx, displacementOf(sizeof(RemoteData))));
      assembler.push(ecx);
    } else {
      assembler.push(imm(0));
      assembler.push(imm(0));
    }
    assembler.call(eax);
    assembler.add(esp, 8);
  }

  assembler.bind(done);
  assembler.pop(ebx);
  // VOID CALLBACK removes its argument
  assembler.ret(imm(4));
#endif

  // a missing init function that may not be skipped breaks into an attached debugger
  // (which can continue cleanly) or else ends the process
  assembler.bind(missingInit);
  assembler.int3();
  assembler.jmp(done);
}

/// Frees memory that VirtualAllocEx allocated in `process`.
struct RemoteMemoryDeleter
{
  HANDLE process;

  void operator()(LPVOID address) const
  {
    ::VirtualFreeEx(process, address, 0, MEM_RELEASE);
  }
};

/// Memory in another process, which is freed when this goes out of scope unless it is
/// released. A windows_error thrown meanwhile keeps its error code, as it reads the
/// code before unwinding frees the memory.
using RemoteMemory = std::unique_ptr<void, RemoteMemoryDeleter>;

/// Copies `bytes` to newly allocated memory in `process` with the given protection.
RemoteMemory copyToProcess(HANDLE process, std::span<const BYTE> bytes,
                           DWORD protection)
{
  RemoteMemory remote(::VirtualAllocEx(process, nullptr, bytes.size(),
                                       MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE),
                      RemoteMemoryDeleter{process});
  if (remote == nullptr) {
    throw windows_error("failed to allocate memory in the target process");
  }

  SIZE_T written = 0;
  if (!::WriteProcessMemory(process, remote.get(), bytes.data(), bytes.size(),
                            &written) ||
      written != bytes.size()) {
    throw windows_error("failed to write to the target process");
  }

  DWORD previousProtection = 0;
  if (protection != PAGE_READWRITE &&
      !::VirtualProtectEx(process, remote.get(), bytes.size(), protection,
                          &previousProtection)) {
    throw windows_error("failed to protect memory in the target process");
  }
  return remote;
}

std::vector<BYTE> makeRemoteData(LPCWSTR dllName, LPCSTR initFunction, LPCVOID userData,
                                 size_t userDataSize)
{
  if (dllName == nullptr) {
    USVFS_THROW_EXCEPTION(usage_error() << ex_msg("dll path is null"));
  }
  if (userData == nullptr && userDataSize != 0) {
    USVFS_THROW_EXCEPTION(usage_error()
                          << ex_msg("userData is null while userDataSize is non-zero"));
  }

  RemoteData data{};

  const size_t dllNameLength = std::wcslen(dllName);
  if (dllNameLength >= MAX_PATH) {
    USVFS_THROW_EXCEPTION(usage_error() << ex_msg("dll path too long: " +
                                                  string_cast<std::string>(dllName)));
  }
  std::memcpy(data.dllName, dllName, dllNameLength * sizeof(WCHAR));

  if (initFunction != nullptr) {
    const size_t initFunctionLength = std::strlen(initFunction);
    if (initFunctionLength > MAX_INIT_FUNCTION_LENGTH) {
      USVFS_THROW_EXCEPTION(usage_error()
                            << ex_msg(std::string("init function name too long: ") +
                                      initFunction));
    }
    std::memcpy(data.initFunction, initFunction, initFunctionLength);
  }

  // kernel32 is mapped at the same address in every process of the same architecture
  const HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
  data.loadLibrary       = reinterpret_cast<decltype(&::LoadLibraryW)>(
      ::GetProcAddress(kernel32, "LoadLibraryW"));
  data.getProcAddress = reinterpret_cast<decltype(&::GetProcAddress)>(
      ::GetProcAddress(kernel32, "GetProcAddress"));
  if (data.loadLibrary == nullptr || data.getProcAddress == nullptr) {
    throw windows_error("failed to determine address for required functions");
  }

  std::vector<BYTE> bytes(sizeof(RemoteData) + userDataSize);
  std::memcpy(bytes.data(), &data, sizeof(RemoteData));
  if (userData != nullptr) {
    std::memcpy(bytes.data() + sizeof(RemoteData), userData, userDataSize);
  }
  return bytes;
}

}  // namespace

void InjectLib::InjectDLL(HANDLE processHandle, HANDLE threadHandle, LPCWSTR dllName,
                          LPCSTR initFunction, LPCVOID userData, size_t userDataSize,
                          bool skipInit)
{
  if (threadHandle == nullptr || threadHandle == INVALID_HANDLE_VALUE) {
    USVFS_THROW_EXCEPTION(usage_error()
                          << ex_msg("injection needs the initial thread of a process "
                                    "created suspended"));
  }
  const std::vector<BYTE> localData =
      makeRemoteData(dllName, initFunction, userData, userDataSize);
  if (!boost::filesystem::exists(boost::filesystem::path(dllName))) {
    USVFS_THROW_EXCEPTION(file_not_found_error()
                          << ex_msg(string_cast<std::string>(dllName)));
  }
  const DWORD processId       = ::GetProcessId(processHandle);
  const DWORD threadProcessId = ::GetProcessIdOfThread(threadHandle);
  if (processId == 0 || threadProcessId == 0) {
    throw windows_error("failed to identify the process to inject");
  }
  // the routine and its data are copied to the process, so the thread has to run there
  if (threadProcessId != processId) {
    USVFS_THROW_EXCEPTION(usage_error()
                          << ex_msg("the thread is not in the process to inject"));
  }
  if (winapi::ex::getProcessMachine(processHandle) != CURRENT_MACHINE) {
    USVFS_THROW_EXCEPTION(
        usage_error() << ex_msg("the process to inject has a different architecture"));
  }

  RemoteMemory remoteData = copyToProcess(processHandle, localData, PAGE_READWRITE);

  JitRuntime runtime;
  X86Assembler assembler(&runtime);
  emitInjectionRoutine(assembler, initFunction, userData != nullptr, userDataSize,
                       skipInit);
  const std::span<const BYTE> routine(assembler.getBuffer(), assembler.getCodeSize());
  RemoteMemory remoteRoutine = copyToProcess(processHandle, routine, PAGE_EXECUTE_READ);
  if (!::FlushInstructionCache(processHandle, remoteRoutine.get(), routine.size())) {
    throw windows_error("failed to flush the instruction cache of the target process");
  }

  // The thread has not run yet, so it runs the routine as soon as the loader has
  // initialized the process, before the entry point of the process.
  if (::QueueUserAPC(reinterpret_cast<PAPCFUNC>(remoteRoutine.get()), threadHandle,
                     reinterpret_cast<ULONG_PTR>(remoteData.get())) == 0) {
    throw windows_error("failed to queue the injection to the thread");
  }
  // the process has to run before it is done with them, so they stay allocated
  remoteRoutine.release();
  remoteData.release();
}
