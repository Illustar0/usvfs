#include "pch.h"

#include <format>
#include <string>

#include <exceptionex.h>
#include <gtest/gtest.h>
#include <inject.h>
#include <injectlib.h>
#include <test_helpers.h>

#include "tvfs_test.h"

namespace
{

#ifdef _WIN64
constexpr const char* OTHER_PLATFORM = "x86";
#else
constexpr const char* OTHER_PLATFORM = "x64";
#endif

std::wstring readEnvironmentVariable(const wchar_t* name)
{
  std::wstring value(::GetEnvironmentVariableW(name, nullptr, 0), L'\0');
  value.resize(
      ::GetEnvironmentVariableW(name, value.data(), static_cast<DWORD>(value.size())));
  return value;
}

}  // namespace

// A process of the other bitness is injected through the proxy, so a proxy that fails
// has to fail the injection rather than leave the process to start without the VFS.
TEST_F(USVFSTest, InjectionFailsWhenTheProxyFails)
{
  // usvfs passes the directory of its dll, where the proxy is looked up
  const auto libPath =
      test::path_of_usvfs_lib(test::platform_dependant_executable("usvfs", "dll"))
          .parent_path();
  // the proxy loads the usvfs dll of its bitness, which is in lib, not beside it
  const std::wstring path = readEnvironmentVariable(L"Path");
  ASSERT_TRUE(
      ::SetEnvironmentVariableW(L"Path", (libPath.wstring() + L";" + path).c_str()));
  ON_BLOCK_EXIT([&]() {
    ::SetEnvironmentVariableW(L"Path", path.c_str());
  });

  const auto exe = test::path_of_test_bin(
      test::platform_dependant_executable("testinject_bin", "exe", OTHER_PLATFORM));
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  ASSERT_TRUE(::CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED, nullptr, nullptr, &startup, &child));
  ON_BLOCK_EXIT([&]() {
    ::TerminateProcess(child.hProcess, 1);
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  });

  // no VFS has this instance, so the proxy fails to connect to it
  const auto parameters = defaultUsvfsParams(
      std::format("usvfs_missing_{}", ::GetCurrentProcessId()).c_str());
  EXPECT_THROW(usvfs::injectProcess(libPath.wstring(), *parameters, child),
               unknown_error);
}

// A blacklisted process of the other bitness is checked inside the proxy, whose static
// spdlog registry is separate from usvfs_dll's, and must exit cleanly without
// injecting.
TEST_F(USVFSTest, ProxySkipsBlacklistedProcess)
{
  const auto libPath =
      test::path_of_usvfs_lib(test::platform_dependant_executable("usvfs", "dll"))
          .parent_path();
  const std::wstring path = readEnvironmentVariable(L"Path");
  ASSERT_TRUE(
      ::SetEnvironmentVariableW(L"Path", (libPath.wstring() + L";" + path).c_str()));
  ON_BLOCK_EXIT([&]() {
    ::SetEnvironmentVariableW(L"Path", path.c_str());
  });

  const auto instanceName = std::format("usvfs_blacklist_{}", ::GetCurrentProcessId());
  const auto parameters   = defaultUsvfsParams(instanceName.c_str());
  usvfsSetDebugMode(parameters.get(), false);
  ASSERT_TRUE(usvfsCreateVFS(parameters.get()));
  ON_BLOCK_EXIT([]() {
    usvfsDisconnectVFS();
  });

  const auto exe = test::path_of_test_bin(
      test::platform_dependant_executable("testinject_bin", "exe", OTHER_PLATFORM));
  usvfsBlacklistExecutable(exe.filename().c_str());

  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  ASSERT_TRUE(::CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED, nullptr, nullptr, &startup, &child));
  ON_BLOCK_EXIT([&]() {
    ::TerminateProcess(child.hProcess, 1);
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  });

  ASSERT_NO_THROW(usvfs::injectProcess(libPath.wstring(), *parameters, child));
  ::ResumeThread(child.hThread);
  ASSERT_EQ(WAIT_OBJECT_0, ::WaitForSingleObject(child.hProcess, 15000));
  DWORD exitCode = STILL_ACTIVE;
  ASSERT_TRUE(::GetExitCodeProcess(child.hProcess, &exitCode));
  EXPECT_EQ(0u, exitCode);
}

TEST_F(USVFSTest, CrossBitnessInjectionWithoutValidThreadIsRefused)
{
  const auto libPath =
      test::path_of_usvfs_lib(test::platform_dependant_executable("usvfs", "dll"))
          .parent_path();
  const auto exe = test::path_of_test_bin(
      test::platform_dependant_executable("testinject_bin", "exe", OTHER_PLATFORM));

  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  ASSERT_TRUE(::CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED, nullptr, nullptr, &startup, &child));
  ON_BLOCK_EXIT([&]() {
    ::TerminateProcess(child.hProcess, 1);
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  });

  const auto parameters = defaultUsvfsParams();
  EXPECT_THROW(usvfs::injectProcess(libPath.wstring(), *parameters, child.hProcess,
                                    INVALID_HANDLE_VALUE),
               usage_error);
  EXPECT_THROW(
      usvfs::injectProcess(libPath.wstring(), *parameters, child.hProcess, nullptr),
      usage_error);
  EXPECT_THROW(usvfs::injectProcess(libPath.wstring(), *parameters, child.hProcess,
                                    ::GetCurrentThread()),
               usage_error);
}

TEST_F(USVFSTest, InitHooksReturnsCleanlyOnInvalidInputInApc)
{
  const auto usvfsDll =
      test::path_of_usvfs_lib(test::platform_dependant_executable("usvfs", "dll"));
  const auto exe = test::path_of_test_bin(
      test::platform_dependant_executable("testinject_bin", "exe"));

  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  ASSERT_TRUE(::CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED, nullptr, nullptr, &startup, &child));
  ON_BLOCK_EXIT([&]() {
    ::TerminateProcess(child.hProcess, 1);
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  });

  ASSERT_NO_THROW(InjectLib::InjectDLL(child.hProcess, child.hThread, usvfsDll.c_str(),
                                       "InitHooks", nullptr, 0));
  ::ResumeThread(child.hThread);
  ASSERT_EQ(WAIT_OBJECT_0, ::WaitForSingleObject(child.hProcess, 15000));
  DWORD exitCode = STILL_ACTIVE;
  ASSERT_TRUE(::GetExitCodeProcess(child.hProcess, &exitCode));
  EXPECT_EQ(0u, exitCode);
}

TEST_F(USVFSTest, CrossBitnessInjectionThroughProxySucceeds)
{
  const auto libPath =
      test::path_of_usvfs_lib(test::platform_dependant_executable("usvfs", "dll"))
          .parent_path();
  const std::wstring path = readEnvironmentVariable(L"Path");
  ASSERT_TRUE(
      ::SetEnvironmentVariableW(L"Path", (libPath.wstring() + L";" + path).c_str()));
  ON_BLOCK_EXIT([&]() {
    ::SetEnvironmentVariableW(L"Path", path.c_str());
  });

  const auto instanceName = std::format("usvfs_xbit_{}", ::GetCurrentProcessId());
  const auto parameters   = defaultUsvfsParams(instanceName.c_str());
  usvfsSetDebugMode(parameters.get(), false);
  ASSERT_TRUE(usvfsCreateVFS(parameters.get()));
  ON_BLOCK_EXIT([]() {
    usvfsDisconnectVFS();
  });

  const auto exe = test::path_of_test_bin(
      test::platform_dependant_executable("testinject_bin", "exe", OTHER_PLATFORM));
  STARTUPINFOW startup{sizeof(startup)};
  PROCESS_INFORMATION child{};
  ASSERT_TRUE(::CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED, nullptr, nullptr, &startup, &child));
  ON_BLOCK_EXIT([&]() {
    ::TerminateProcess(child.hProcess, 1);
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
  });

  ASSERT_NO_THROW(usvfs::injectProcess(libPath.wstring(), *parameters, child));
  ::ResumeThread(child.hThread);
  ASSERT_EQ(WAIT_OBJECT_0, ::WaitForSingleObject(child.hProcess, 15000));
  DWORD exitCode = STILL_ACTIVE;
  ASSERT_TRUE(::GetExitCodeProcess(child.hProcess, &exitCode));
  EXPECT_EQ(0u, exitCode);
}

TEST_F(USVFSTest, CreateProcessHookedClosesHandlesWhenInjectionFails)
{
  // Without lib on Path, the other-bitness proxy fails to load its usvfs dll regardless
  // of caller privileges (such as SeDebugPrivilege on CI runners).
  const std::wstring path = readEnvironmentVariable(L"Path");
  ASSERT_TRUE(::SetEnvironmentVariableW(L"Path", L""));
  ON_BLOCK_EXIT([&]() {
    ::SetEnvironmentVariableW(L"Path", path.c_str());
  });

  const auto instanceName = std::format("usvfs_fail_clean_{}", ::GetCurrentProcessId());
  const auto parameters   = defaultUsvfsParams(instanceName.c_str());
  usvfsSetDebugMode(parameters.get(), false);
  ASSERT_TRUE(usvfsCreateVFS(parameters.get()));
  ON_BLOCK_EXIT([]() {
    usvfsDisconnectVFS();
  });

  const auto exe = test::path_of_test_bin(
      test::platform_dependant_executable("testinject_bin", "exe", OTHER_PLATFORM));
  STARTUPINFOW startup{sizeof(startup)};

  // Warm up one-time OS caches opened on the first CreateProcessW() call in a process.
  PROCESS_INFORMATION warmup{};
  ASSERT_FALSE(usvfsCreateProcessHooked(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                                        0, nullptr, nullptr, &startup, &warmup));

  DWORD handlesBefore = 0;
  ASSERT_TRUE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesBefore));

  constexpr int ATTEMPTS = 8;
  for (int i = 0; i < ATTEMPTS; ++i) {
    PROCESS_INFORMATION child{INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, 1, 1};
    EXPECT_FALSE(usvfsCreateProcessHooked(exe.c_str(), nullptr, nullptr, nullptr, FALSE,
                                          0, nullptr, nullptr, &startup, &child));
    EXPECT_EQ(nullptr, child.hProcess);
    EXPECT_EQ(nullptr, child.hThread);
  }

  DWORD handlesAfter = 0;
  ASSERT_TRUE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesAfter));
  // Each leaked failure leaves 2 handles (+16 over 8 attempts); allow tiny OS
  // threadpool noise on virtualized CI runners.
  EXPECT_LE(handlesAfter, handlesBefore + 2);
}
