#include "pch.h"

#include <bit>
#include <cstring>
#include <exceptionex.h>
#include <filesystem>
#include <gtest/gtest.h>
#include <test_helpers.h>
#include <usvfs.h>

namespace
{
enum class MissingProcessInput
{
  Connection,
  StartupInfo,
  ProcessInformation
};

class InvalidProcessCreation : public testing::TestWithParam<MissingProcessInput>
{
protected:
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  LPSTARTUPINFOW startupInfo               = &startup;
  LPPROCESS_INFORMATION processInformation = &child;

  void SetUp() override
  {
    usvfsInitLogging(false);
    if (GetParam() == MissingProcessInput::Connection) {
      usvfsDisconnectVFS();
      return;
    }
    std::unique_ptr<usvfsParameters, decltype(&usvfsFreeParameters)> params(
        usvfsCreateParameters(), &usvfsFreeParameters);
    ASSERT_TRUE(params);
    const auto instance =
        std::format("usvfs_invalid_spawn_{}", ::GetCurrentProcessId());
    usvfsSetInstanceName(params.get(), instance.c_str());
    ASSERT_TRUE(usvfsCreateVFS(params.get()));
    if (GetParam() == MissingProcessInput::StartupInfo) {
      startupInfo = nullptr;
    } else {
      processInformation = nullptr;
    }
  }

  void TearDown() override { usvfsDisconnectVFS(); }
};

TEST_P(InvalidProcessCreation, RejectsMissingInput)
{
  const auto exe =
      test::path_of_test_bin(test::platform_dependant_executable("usvfs_exit_child"));
  ASSERT_TRUE(std::filesystem::is_regular_file(exe));
  auto command = std::format(L"\"{}\"", exe.wstring());
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result =
      usvfsCreateProcessHooked(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                               nullptr, nullptr, startupInfo, processInformation);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
}

INSTANTIATE_TEST_SUITE_P(Exports, InvalidProcessCreation,
                         testing::Values(MissingProcessInput::Connection,
                                         MissingProcessInput::StartupInfo,
                                         MissingProcessInput::ProcessInformation),
                         [](const testing::TestParamInfo<MissingProcessInput>& info) {
                           switch (info.param) {
                           case MissingProcessInput::Connection:
                             return "DisconnectedVfs";
                           case MissingProcessInput::StartupInfo:
                             return "NullStartupInfo";
                           case MissingProcessInput::ProcessInformation:
                             return "NullProcessInformation";
                           }
                           return "Unknown";
                         });

template <class Function>
Function loadExport(HMODULE module, Function, const char* name,
                    const char* x86Name = nullptr)
{
  const auto symbol = sizeof(void*) == 4 && x86Name ? x86Name : name;
  return std::bit_cast<Function>(::GetProcAddress(module, symbol));
}

TEST(ProcessCreation, MissingInjectionDllClosesChildHandlesAndClearsProcessInformation)
{
  test::TemporaryDirectory temporary{L"usvfs_spawn_"};
  const auto dllName  = test::platform_dependant_executable("usvfs", "dll");
  const auto isolated = temporary.root / L"isolated_usvfs.dll";
  ASSERT_TRUE(std::filesystem::copy_file(test::path_of_usvfs_lib(dllName), isolated));
  ASSERT_FALSE(std::filesystem::exists(temporary.root / dllName));
  test::ScopedLoadLibrary library(isolated.c_str());
  ASSERT_NE(nullptr, static_cast<HMODULE>(library));
  const auto createParams =
      loadExport(library, &usvfsCreateParameters, "usvfsCreateParameters");
  const auto freeParams =
      loadExport(library, &usvfsFreeParameters, "usvfsFreeParameters");
  const auto setInstance =
      loadExport(library, &usvfsSetInstanceName, "usvfsSetInstanceName");
  const auto initLogging =
      loadExport(library, &usvfsInitLogging, "usvfsInitLogging", "_usvfsInitLogging@4");
  const auto createVfs =
      loadExport(library, &usvfsCreateVFS, "usvfsCreateVFS", "_usvfsCreateVFS@4");
  const auto disconnect = loadExport(library, &usvfsDisconnectVFS, "usvfsDisconnectVFS",
                                     "_usvfsDisconnectVFS@0");
  const auto createProcess =
      loadExport(library, &usvfsCreateProcessHooked, "usvfsCreateProcessHooked",
                 "_usvfsCreateProcessHooked@40");
  ASSERT_TRUE(createParams && freeParams && setInstance && initLogging && createVfs &&
              disconnect && createProcess);

  initLogging(true);
  std::unique_ptr<usvfsParameters, decltype(&usvfsFreeParameters)> params(
      createParams(), freeParams);
  ASSERT_TRUE(params);
  const auto instance = temporary.root.filename().string();
  setInstance(params.get(), instance.c_str());
  const auto exe =
      test::path_of_test_bin(test::platform_dependant_executable("usvfs_exit_child"));
  ASSERT_TRUE(std::filesystem::is_regular_file(exe));
  auto command = std::format(L"\"{}\"", exe.wstring());
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, 1, 2};
  ASSERT_TRUE(createVfs(params.get()));
  PROCESS_INFORMATION expected{};
  std::memset(&child, 0x5a, sizeof(child));
  const auto sentinel = child;
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = createProcess(exe.c_str(), command.data(), nullptr, nullptr,
                                    FALSE, 0, nullptr, nullptr, &startup, &child);
  const DWORD error = ::GetLastError();
  disconnect();
  DWORD afterDisconnect = 0;
  ASSERT_TRUE(::GetProcessHandleCount(::GetCurrentProcess(), &afterDisconnect));
  ASSERT_TRUE(createVfs(params.get()));
  disconnect();
  DWORD controlDisconnect = 0;
  ASSERT_TRUE(::GetProcessHandleCount(::GetCurrentProcess(), &controlDisconnect));

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
  EXPECT_EQ(expected.hProcess, child.hProcess);
  EXPECT_EQ(expected.hThread, child.hThread);
  EXPECT_EQ(expected.dwProcessId, child.dwProcessId);
  EXPECT_EQ(expected.dwThreadId, child.dwThreadId);
  EXPECT_NE(sentinel.hProcess, child.hProcess);
  EXPECT_NE(sentinel.hThread, child.hThread);
  EXPECT_EQ(afterDisconnect, controlDisconnect);
}
}  // namespace

class ProcessExit : public testing::TestWithParam<bool>
{};

TEST_P(ProcessExit, HostReapsSignaledProcess)
{
  auto params = std::unique_ptr<usvfsParameters, decltype(&usvfsFreeParameters)>(
      usvfsCreateParameters(), &usvfsFreeParameters);
  const auto instance = std::format("usvfs_exit_{}_instance", ::GetCurrentProcessId());
  usvfsSetInstanceName(params.get(), instance.c_str());
  usvfsSetLogLevel(params.get(), LogLevel::Warning);
  usvfsInitLogging(false);
  ASSERT_TRUE(usvfsCreateVFS(params.get()));
  ON_BLOCK_EXIT([]() {
    usvfsDisconnectVFS();
  });

  const auto exe =
      test::path_of_test_bin(test::platform_dependant_executable("usvfs_exit_child"));
  const auto virtualPath = exe.parent_path() / (instance + ".exe");
  ASSERT_EQ(::GetFileAttributesW(virtualPath.c_str()), INVALID_FILE_ATTRIBUTES);
  ASSERT_TRUE(usvfsVirtualLinkFile(exe.c_str(), virtualPath.c_str(), 0));

  SECURITY_ATTRIBUTES inheritance{sizeof(inheritance), nullptr, TRUE};
  using Event = std::unique_ptr<void, decltype(&::CloseHandle)>;
  Event started(::CreateEventW(&inheritance, TRUE, FALSE, nullptr), &::CloseHandle);
  Event exitAllowed(::CreateEventW(&inheritance, TRUE, FALSE, nullptr), &::CloseHandle);
  Event nativePathObserved(::CreateEventW(&inheritance, TRUE, FALSE, nullptr),
                           &::CloseHandle);
  ASSERT_TRUE(started && exitAllowed && nativePathObserved);

  constexpr DWORD timeout = 10'000;
  auto command = std::format(L"\"{}\" {} {} {} \"{}\"", exe.wstring(),
                             reinterpret_cast<std::uintptr_t>(started.get()),
                             reinterpret_cast<std::uintptr_t>(exitAllowed.get()),
                             reinterpret_cast<std::uintptr_t>(nativePathObserved.get()),
                             virtualPath.wstring());
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  ASSERT_TRUE(usvfsCreateProcessHooked(exe.c_str(), command.data(), nullptr, nullptr,
                                       TRUE, 0, nullptr, nullptr, &startup, &child));
  ON_BLOCK_EXIT([&]() {
    if (::WaitForSingleObject(child.hProcess, 0) == WAIT_TIMEOUT) {
      ::TerminateProcess(child.hProcess, 1);
    }
    ::CloseHandle(child.hProcess);
    ::CloseHandle(child.hThread);
  });

  ASSERT_EQ(::WaitForSingleObject(started.get(), timeout), WAIT_OBJECT_0);
  DWORD pid    = 0;
  size_t count = 1;
  ASSERT_TRUE(usvfsGetVFSProcessList(&count, &pid));
  EXPECT_EQ(count, 1);
  EXPECT_EQ(pid, child.dwProcessId);

  const bool forceExit = GetParam();
  if (forceExit) {
    ASSERT_TRUE(::TerminateProcess(child.hProcess, STILL_ACTIVE));
  } else {
    ASSERT_TRUE(::SetEvent(exitAllowed.get()));
  }
  ASSERT_EQ(::WaitForSingleObject(child.hProcess, timeout), WAIT_OBJECT_0);
  DWORD exitCode = 0;
  ASSERT_TRUE(::GetExitCodeProcess(child.hProcess, &exitCode));
  EXPECT_EQ(exitCode, STILL_ACTIVE);
  // TerminateProcess skips the loader shutdown, so the child's FLS callback never runs.
  EXPECT_EQ(::WaitForSingleObject(nativePathObserved.get(), 0),
            forceExit ? WAIT_TIMEOUT : WAIT_OBJECT_0);

  // The child has exited even though its handle remains open and its exit code is 259.
  DWORD* pids = nullptr;
  ASSERT_TRUE(usvfsGetVFSProcessList2(&count, &pids));
  EXPECT_EQ(count, 0);
  std::free(pids);
}

INSTANTIATE_TEST_SUITE_P(SegmentHeap, ProcessExit, testing::Values(false, true),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Terminated" : "Exited";
                         });
