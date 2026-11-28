#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem.hpp>
#include <boost/type_traits.hpp>
#include <exceptionex.h>
#include <gtest/gtest.h>
#include <injectlib.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>
#include <winapi.h>

using namespace usvfs::shared;
using namespace InjectLib;

#if BOOST_ARCH_X86_64
static const wchar_t INJECT_BIN[]       = L"testinject_bin_x64.exe";
static const wchar_t OTHER_INJECT_BIN[] = L"testinject_bin_x86.exe";
#else
static const wchar_t INJECT_BIN[]       = L"testinject_bin_x86.exe";
static const wchar_t OTHER_INJECT_BIN[] = L"testinject_bin_x64.exe";
#endif

#if BOOST_ARCH_X86_64
static const wchar_t INJECT_LIB[] = L"testinject_dll_x64.dll";
#else
static const wchar_t INJECT_LIB[] = L"testinject_dll_x86.dll";
#endif

// the exit codes with which the test binary reports what the injection did before its
// entry point
static const DWORD DLL_LOADED_EXIT_CODE = 10003;
static const DWORD INIT_RAN_EXIT_CODE   = 10004;

bool spawn(HANDLE& processHandle, HANDLE& threadHandle)
{
  ::SetEnvironmentVariableW(L"TESTINJECT_INIT_RAN", nullptr);

  STARTUPINFO si;
  ::ZeroMemory(&si, sizeof(si));
  si.cb = sizeof(si);

  PROCESS_INFORMATION pi;
  BOOL success = ::CreateProcess(INJECT_BIN, nullptr, nullptr, nullptr, FALSE,
                                 CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);

  if (!success) {
    throw windows_error("failed to start process");
  }

  processHandle = pi.hProcess;
  threadHandle  = pi.hThread;

  return true;
}

TEST(InjectingTest, InjectionNoInit)
{
  // Verify lib can inject without a init function, even if the parent environment
  // carries a stale marker from an earlier run
  ::SetEnvironmentVariableW(L"TESTINJECT_INIT_RAN", L"1");

  HANDLE process, thread;
  spawn(process, thread);
  EXPECT_NO_THROW(InjectLib::InjectDLL(process, thread, INJECT_LIB));
  ResumeThread(thread);

  DWORD res      = WaitForSingleObject(process, INFINITE);
  DWORD exitCode = NO_ERROR;
  res            = GetExitCodeProcess(process, &exitCode);
  EXPECT_EQ(DLL_LOADED_EXIT_CODE, exitCode);

  CloseHandle(process);
  CloseHandle(thread);
}

TEST(InjectingTest, InjectionSimpleInit)
{
  // Verify lib can inject with a init function with null parameters

  HANDLE process, thread;
  spawn(process, thread);
  EXPECT_NO_THROW(InjectLib::InjectDLL(process, thread, INJECT_LIB, "InitNoParam"));
  ResumeThread(thread);

  DWORD res      = WaitForSingleObject(process, INFINITE);
  DWORD exitCode = NO_ERROR;
  res            = GetExitCodeProcess(process, &exitCode);
  EXPECT_EQ(10001, exitCode);  // used init function exits process with this exit code

  CloseHandle(process);
  CloseHandle(thread);
}

TEST(InjectingTest, InjectionComplexInit)
{
  // Verify lib can inject with a init function with null parameters

  static const WCHAR param[] = L"magic_parameter";
  HANDLE process, thread;
  spawn(process, thread);
  EXPECT_NO_THROW(InjectLib::InjectDLL(process, thread, INJECT_LIB, "InitComplexParam",
                                       reinterpret_cast<LPCVOID>(param),
                                       wcslen(param) * sizeof(WCHAR)));

  ResumeThread(thread);

  DWORD res      = WaitForSingleObject(process, INFINITE);
  DWORD exitCode = NO_ERROR;
  res            = GetExitCodeProcess(process, &exitCode);
  EXPECT_EQ(10002, exitCode);  // used init function exits process with this exit code

  CloseHandle(process);
  CloseHandle(thread);
}

TEST(InjectingTest, InjectionNoQuitInit)
{
  // Verify lib can inject with a init function with null parameters

  HANDLE process, thread;
  spawn(process, thread);
  EXPECT_NO_THROW(InjectLib::InjectDLL(process, thread, INJECT_LIB, "InitNoQuit"));
  ResumeThread(thread);

  DWORD res      = WaitForSingleObject(process, INFINITE);
  DWORD exitCode = NO_ERROR;
  res            = GetExitCodeProcess(process, &exitCode);
  EXPECT_EQ(INIT_RAN_EXIT_CODE, exitCode);

  CloseHandle(process);
  CloseHandle(thread);
}

TEST(InjectingTest, InjectionSkipInit)
{
  // verify the skip-on-missing mechanism for init function works

  HANDLE process, thread;
  spawn(process, thread);
  EXPECT_NO_THROW(InjectLib::InjectDLL(process, thread, INJECT_LIB, "__InitInvalid",
                                       nullptr, 0, true));
  ResumeThread(thread);

  DWORD res      = WaitForSingleObject(process, INFINITE);
  DWORD exitCode = NO_ERROR;
  res            = GetExitCodeProcess(process, &exitCode);
  EXPECT_EQ(DLL_LOADED_EXIT_CODE, exitCode);

  CloseHandle(process);
  CloseHandle(thread);
}

TEST(InjectingTest, MissingInitBreaksIntoDebuggerAndContinuesCleanly)
{
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  ASSERT_TRUE(::CreateProcessW(INJECT_BIN, nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED | DEBUG_ONLY_THIS_PROCESS, nullptr,
                               nullptr, &si, &pi));
  ON_BLOCK_EXIT([&]() {
    ::DebugActiveProcessStop(pi.dwProcessId);
    ::TerminateProcess(pi.hProcess, 1);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
  });

  ASSERT_NO_THROW(InjectLib::InjectDLL(pi.hProcess, pi.hThread, INJECT_LIB,
                                       "__InitInvalid", nullptr, 0, false));
  ::ResumeThread(pi.hThread);

  bool sawStubBreakpoint = false;
  DWORD exitCode         = STILL_ACTIVE;
  for (DEBUG_EVENT event{}; ::WaitForDebugEvent(&event, 15000);) {
    DWORD continueStatus = DBG_CONTINUE;
    if (event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
      const auto& record = event.u.Exception.ExceptionRecord;
      if (record.ExceptionCode == EXCEPTION_BREAKPOINT ||
          record.ExceptionCode == 0x4000001f /* STATUS_WX86_BREAKPOINT */) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQueryEx(pi.hProcess, record.ExceptionAddress, &mbi, sizeof(mbi)) ==
                sizeof(mbi) &&
            mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_EXECUTE_READ) {
          sawStubBreakpoint = true;
        }
      } else {
        ADD_FAILURE() << "unexpected exception in target: 0x" << std::hex
                      << record.ExceptionCode;
        continueStatus = DBG_EXCEPTION_NOT_HANDLED;
      }
    } else if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) {
      exitCode = event.u.ExitProcess.dwExitCode;
      ::ContinueDebugEvent(event.dwProcessId, event.dwThreadId, DBG_CONTINUE);
      break;
    }
    ::ContinueDebugEvent(event.dwProcessId, event.dwThreadId, continueStatus);
  }

  EXPECT_TRUE(sawStubBreakpoint);
  EXPECT_EQ(DLL_LOADED_EXIT_CODE, exitCode);
}

TEST(InjectingTest, InjectionWithoutThreadIsRefused)
{
  EXPECT_THROW(
      InjectLib::InjectDLL(GetCurrentProcess(), INVALID_HANDLE_VALUE, INJECT_LIB),
      usage_error);
}

/// Ends the process if it is still running, as a failed test may leave it suspended.
struct ProcessGuard
{
  PROCESS_INFORMATION info;

  ~ProcessGuard()
  {
    TerminateProcess(info.hProcess, 1);
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
  }
};

TEST(InjectingTest, InjectionWithTooLongInitFunctionIsRefused)
{
  HANDLE process, thread;
  spawn(process, thread);
  const ProcessGuard guard{{process, thread, 0, 0}};

  // one character more than the 20 that InjectDLL takes
  const std::string initFunction(21, 'x');
  EXPECT_THROW(InjectLib::InjectDLL(process, thread, INJECT_LIB, initFunction.c_str()),
               usage_error);
}

TEST(InjectingTest, InjectionWithMaxLengthInitFunctionSucceeds)
{
  HANDLE process, thread;
  spawn(process, thread);
  ASSERT_NO_THROW(
      InjectLib::InjectDLL(process, thread, INJECT_LIB, "InitNameOf20CharsMax"));
  ResumeThread(thread);

  ASSERT_EQ(WAIT_OBJECT_0, WaitForSingleObject(process, 15000));
  DWORD exitCode = STILL_ACTIVE;
  GetExitCodeProcess(process, &exitCode);
  EXPECT_EQ(10020u, exitCode);

  CloseHandle(process);
  CloseHandle(thread);
}

TEST(InjectingTest, InjectionWithNullOrTooLongDllPathIsRefused)
{
  HANDLE process, thread;
  spawn(process, thread);
  const ProcessGuard guard{{process, thread, 0, 0}};

  EXPECT_THROW(InjectLib::InjectDLL(process, thread, nullptr), usage_error);
  const std::wstring tooLongDllPath(MAX_PATH, L'x');
  EXPECT_THROW(InjectLib::InjectDLL(process, thread, tooLongDllPath.c_str()),
               usage_error);
  EXPECT_THROW(
      InjectLib::InjectDLL(process, thread, INJECT_LIB, "InitNoParam", nullptr, 4),
      usage_error);
}

TEST(InjectingTest, InjectionThroughThreadOfAnotherProcessIsRefused)
{
  HANDLE process, thread;
  spawn(process, thread);
  const ProcessGuard guard{{process, thread, 0, 0}};
  HANDLE otherProcess, otherThread;
  spawn(otherProcess, otherThread);
  const ProcessGuard otherGuard{{otherProcess, otherThread, 0, 0}};

  EXPECT_THROW(InjectLib::InjectDLL(process, otherThread, INJECT_LIB), usage_error);
}

TEST(InjectingTest, InjectionIntoProcessOfDifferentArchitectureIsRefused)
{
  if (!boost::filesystem::exists(OTHER_INJECT_BIN)) {
    GTEST_SKIP() << "other-architecture test binary is not built";
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  ASSERT_TRUE(::CreateProcessW(OTHER_INJECT_BIN, nullptr, nullptr, nullptr, FALSE,
                               CREATE_SUSPENDED, nullptr, nullptr, &si, &pi));
  const ProcessGuard guard{pi};

  EXPECT_THROW(InjectLib::InjectDLL(pi.hProcess, pi.hThread, INJECT_LIB), usage_error);
}

/// Lists the base address and size of every region of private memory in the process.
static std::vector<std::pair<PVOID, SIZE_T>> privateRegionsOf(HANDLE process)
{
  std::vector<std::pair<PVOID, SIZE_T>> regions;
  MEMORY_BASIC_INFORMATION region{};
  for (auto address = static_cast<const BYTE*>(nullptr);
       VirtualQueryEx(process, address, &region, sizeof(region)) == sizeof(region);
       address = static_cast<const BYTE*>(region.BaseAddress) + region.RegionSize) {
    if (region.Type == MEM_PRIVATE) {
      regions.emplace_back(region.BaseAddress, region.RegionSize);
    }
  }
  return regions;
}

TEST(InjectingTest, FailedInjectionFreesItsMemory)
{
  HANDLE process, thread;
  spawn(process, thread);
  const ProcessGuard guard{{process, thread, 0, 0}};
  // QueueUserAPC needs THREAD_SET_CONTEXT, so the injection fails once it has copied
  // the routine and its data to the process
  const HANDLE queryOnlyThread =
      OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetThreadId(thread));
  ASSERT_NE(nullptr, queryOnlyThread);
  ON_BLOCK_EXIT([queryOnlyThread]() {
    CloseHandle(queryOnlyThread);
  });

  const auto regionsBefore = privateRegionsOf(process);
  try {
    InjectLib::InjectDLL(process, queryOnlyThread, INJECT_LIB, "InitNoQuit");
    ADD_FAILURE() << "the injection did not fail";
  } catch (const windows_error& error) {
    EXPECT_EQ(ERROR_ACCESS_DENIED, error.getErrorCode());
  }
  EXPECT_EQ(regionsBefore, privateRegionsOf(process));
}

#if BOOST_ARCH_X86_64

static const wchar_t INJECT_CET_BIN[] = L"testinject_bin_cet_x64.exe";

/// Reports whether this machine runs 64-bit processes with user shadow stacks, which
/// takes a CPU with CET and a recent enough Windows.
static bool isUserShadowStackAvailable()
{
  // looked up at runtime, since older Windows does not export it
  using IsUserCetAvailableFn    = BOOL(WINAPI*)(DWORD);
  const auto isUserCetAvailable = reinterpret_cast<IsUserCetAvailableFn>(GetProcAddress(
      GetModuleHandleW(L"kernel32.dll"), "IsUserCetAvailableInEnvironment"));
  return isUserCetAvailable != nullptr &&
         isUserCetAvailable(USER_CET_ENVIRONMENT_WIN32_PROCESS);
}

/// Starts the CETCOMPAT test binary suspended, with user shadow stacks in strict mode
/// if `isStrict`, or else in the compatibility mode that CETCOMPAT gives it.
static PROCESS_INFORMATION spawnWithShadowStacks(bool isStrict)
{
  ::SetEnvironmentVariableW(L"TESTINJECT_INIT_RAN", nullptr);

  STARTUPINFOEXW startupInfo{};
  startupInfo.StartupInfo.cb = sizeof(startupInfo);
  DWORD creationFlags        = CREATE_SUSPENDED;

  std::vector<BYTE> attributes;
  DWORD64 policy[2] = {
      0, PROCESS_CREATION_MITIGATION_POLICY2_CET_USER_SHADOW_STACKS_STRICT_MODE};
  if (isStrict) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    attributes.resize(size);
    startupInfo.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(startupInfo.lpAttributeList, 1, 0, &size) ||
        !UpdateProcThreadAttribute(startupInfo.lpAttributeList, 0,
                                   PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, policy,
                                   sizeof(policy), nullptr, nullptr)) {
      throw windows_error("failed to set the shadow stack policy");
    }
    creationFlags |= EXTENDED_STARTUPINFO_PRESENT;
  }

  PROCESS_INFORMATION info{};
  const BOOL isCreated =
      CreateProcessW(INJECT_CET_BIN, nullptr, nullptr, nullptr, FALSE, creationFlags,
                     nullptr, nullptr, &startupInfo.StartupInfo, &info);
  if (isStrict) {
    DeleteProcThreadAttributeList(startupInfo.lpAttributeList);
  }
  if (!isCreated) {
    throw windows_error("failed to start process");
  }
  return info;
}

/// Injects into the CETCOMPAT test binary with InitNoQuit, which returns so that the
/// process goes on to its entry point, and expects the entry point to report that
/// InitNoQuit ran.
static void expectInjectionUnderShadowStacks(bool isStrict)
{
  const ProcessGuard process{spawnWithShadowStacks(isStrict)};

  PROCESS_MITIGATION_CONTROL_FLOW_GUARD_POLICY cfgPolicy{};
  ASSERT_TRUE(GetProcessMitigationPolicy(process.info.hProcess,
                                         ProcessControlFlowGuardPolicy, &cfgPolicy,
                                         sizeof(cfgPolicy)));
  ASSERT_TRUE(cfgPolicy.EnableControlFlowGuard);

  PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY policy{};
  ASSERT_TRUE(GetProcessMitigationPolicy(
      process.info.hProcess, ProcessUserShadowStackPolicy, &policy, sizeof(policy)));
  ASSERT_TRUE(policy.EnableUserShadowStack);
  ASSERT_EQ(isStrict, policy.EnableUserShadowStackStrictMode != 0);

  ASSERT_NO_THROW(InjectLib::InjectDLL(process.info.hProcess, process.info.hThread,
                                       INJECT_LIB, "InitNoQuit"));
  ResumeThread(process.info.hThread);

  ASSERT_EQ(WAIT_OBJECT_0, WaitForSingleObject(process.info.hProcess, 30000));
  DWORD exitCode = STILL_ACTIVE;
  GetExitCodeProcess(process.info.hProcess, &exitCode);
  EXPECT_EQ(INIT_RAN_EXIT_CODE, exitCode);
}

TEST(InjectingTest, InjectionUnderShadowStacks)
{
  if (!isUserShadowStackAvailable()) {
    GTEST_SKIP() << "this machine runs no process with user shadow stacks";
  }
  expectInjectionUnderShadowStacks(false);
}

TEST(InjectingTest, InjectionUnderStrictShadowStacks)
{
  if (!isUserShadowStackAvailable()) {
    GTEST_SKIP() << "this machine runs no process with user shadow stacks";
  }
  expectInjectionUnderShadowStacks(true);
}

#endif  // BOOST_ARCH_X86_64

int main(int argc, char** argv)
{
  auto logger = spdlog::stdout_logger_mt("usvfs");
  logger->set_level(spdlog::level::warn);

  boost::filesystem::path filePath(winapi::wide::getModuleFileName(nullptr));
  SetCurrentDirectoryW(filePath.parent_path().wstring().c_str());

  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
