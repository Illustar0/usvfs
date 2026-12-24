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

// this file depends on so many stuff that the easiest way is to include
// pch.h from shared
#include "pch.h"

#include <test_helpers.h>

#include <algorithm>
#include <barrier>
#include <climits>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

#include <exceptionex.h>
#include <hooklib.h>
#include <inject.h>
#include <stringutils.h>
#include <ttrampolinepool.h>
#include <windows_sane.h>

#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

#include <hookcontext.h>
#include <hooks/kernel32.h>
#include <hooks/ntdll.h>
#include <logging.h>
#include <stringcast.h>
#include <unicodestring.h>
#include <usvfs.h>

#include <gtest/gtest.h>

#include "tvfs_test.h"

namespace spd = spdlog;

namespace ush = usvfs::shared;

// name of a file to be created in the virtual fs. Shouldn't exist on disc but the
// directory must exist
static LPCSTR VIRTUAL_FILEA  = "C:/np.exe";
static LPCWSTR VIRTUAL_FILEW = L"C:/np.exe";

static LPCSTR REAL_DIRA  = "C:/windows/Logs";
static LPCWSTR REAL_DIRW = L"C:/windows/Logs";

static std::shared_ptr<spdlog::logger> logger()
{
  std::shared_ptr<spdlog::logger> result = spdlog::get("test");
  if (result.get() == nullptr) {
    result = spdlog::stdout_logger_mt("test");
  }
  return result;
}

class USVFSTestWithReroute : public testing::Test
{
public:
  void SetUp()
  {
    SHMLogger::create("usvfs");
    // need to initialize logging in the context of the dll
    usvfsInitLogging();

    auto params = defaultUsvfsParams();
    m_Context.reset(usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
    usvfs::RedirectionTreeContainer& tree = m_Context->redirectionTable();
    tree.addFile(
        ush::string_cast<std::string>(VIRTUAL_FILEW, ush::CodePage::UTF8).c_str(),
        usvfs::RedirectionDataLocal(REAL_FILEA));
  }

  void TearDown()
  {
    std::array<char, 1024> buffer;
    while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
      std::cout << buffer.data() << std::endl;
    }
    m_Context.reset();
    SHMLogger::free();
  }

private:
  std::unique_ptr<usvfs::HookContext> m_Context;
};

/*
TEST_F(USVFSTest, CreateFileHookReportsCorrectErrorOnMissingFile)
{
  ASSERT_NO_THROW({
    USVFSParameters params;
    USVFSInitParameters(&params, "usvfs_test", true, LogLevel::Debug,
CrashDumpsType::None, ""); std::unique_ptr<usvfs::HookContext>
ctx(CreateHookContext(params, ::GetModuleHandle(nullptr))); HANDLE res =
usvfs::hook_CreateFileW(VIRTUAL_FILEW , GENERIC_READ , FILE_SHARE_READ |
FILE_SHARE_WRITE , nullptr , OPEN_EXISTING , FILE_ATTRIBUTE_NORMAL , nullptr);

    ASSERT_EQ(INVALID_HANDLE_VALUE, res);
    ASSERT_EQ(ERROR_FILE_NOT_FOUND, ::GetLastError());
  });
}
*/

/*
TEST_F(USVFSTestWithReroute, CreateFileHookRedirectsFile)
{
  ASSERT_NE(INVALID_HANDLE_VALUE
            , usvfs::hook_CreateFileW(VIRTUAL_FILEW
                                  , GENERIC_READ
                                  , FILE_SHARE_READ | FILE_SHARE_WRITE
                                  , nullptr
                                  , OPEN_EXISTING
                                  , FILE_ATTRIBUTE_NORMAL
                                  , nullptr));
}
*/

namespace
{

template <auto Replacement>
class ScopedProbe
{
public:
  using Function                  = decltype(Replacement);
  inline static Function original = nullptr;

  explicit ScopedProbe(Function target, const char* kernelBaseExport = nullptr)
  {
    HookLib::HookError error = HookLib::ERR_NONE;
    m_hook = HookLib::InstallHook(reinterpret_cast<LPVOID>(target),
                                  reinterpret_cast<LPVOID>(Replacement), &error);
    if (m_hook == HookLib::INVALID_HOOK && error == HookLib::ERR_JUMP &&
        kernelBaseExport) {
      m_hook =
          HookLib::InstallHook(::GetModuleHandleW(L"kernelbase.dll"), kernelBaseExport,
                               reinterpret_cast<LPVOID>(Replacement), &error);
    }
    if (m_hook == HookLib::INVALID_HOOK) {
      throw std::runtime_error(HookLib::GetErrorString(error));
    }
    original = reinterpret_cast<Function>(HookLib::GetDetour(m_hook));
  }

  ScopedProbe(const ScopedProbe&)            = delete;
  ScopedProbe& operator=(const ScopedProbe&) = delete;

  ~ScopedProbe() { HookLib::RemoveHook(m_hook); }

private:
  HookLib::HOOKHANDLE m_hook;
};

thread_local HANDLE lastDiskHandle = nullptr;

// GetFileType can leave the caller's last error intact on success. Force a change
// after the real disk query so the test exercises the outer hook's error guard.
DWORD WINAPI getFileTypeClearingLastError(HANDLE file)
{
  const DWORD type = ScopedProbe<getFileTypeClearingLastError>::original(file);
  if (type == FILE_TYPE_DISK) {
    lastDiskHandle = file;
    ::SetLastError(ERROR_SUCCESS);
  }
  return type;
}

void expectDiskOpenPreservesLastError(auto openFile)
{
  usvfs::UnicodeString name(LR"(\??\C:\np.exe)");
  OBJECT_ATTRIBUTES attributes{sizeof(OBJECT_ATTRIBUTES), nullptr,
                               static_cast<PUNICODE_STRING>(name)};
  IO_STATUS_BLOCK status{};
  HANDLE file = INVALID_HANDLE_VALUE;

  const ScopedProbe<getFileTypeClearingLastError> probe(::GetFileType, "GetFileType");

  lastDiskHandle = nullptr;
  ::SetLastError(ERROR_MORE_DATA);
  const NTSTATUS result = openFile(&file, &attributes, &status);
  const DWORD lastError = ::GetLastError();

  ASSERT_GE(result, 0);
  ASSERT_NE(INVALID_HANDLE_VALUE, file);
  ASSERT_NE(nullptr, file);
  EXPECT_EQ(file, lastDiskHandle);
  EXPECT_EQ(ERROR_MORE_DATA, lastError);
  EXPECT_EQ(STATUS_SUCCESS, usvfs::hook_NtClose(file));
}

}  // namespace

TEST_F(USVFSTestWithReroute, NtOpenFilePreservesLastErrorOnDiskOpen)
{
  expectDiskOpenPreservesLastError(
      [](PHANDLE file, POBJECT_ATTRIBUTES attributes, PIO_STATUS_BLOCK status) {
        return usvfs::hook_NtOpenFile(
            file, FILE_GENERIC_READ, attributes, status, FILE_SHARE_READ,
            FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      });
}

TEST_F(USVFSTestWithReroute, NtCreateFilePreservesLastErrorOnDiskOpen)
{
  expectDiskOpenPreservesLastError(
      [](PHANDLE file, POBJECT_ATTRIBUTES attributes, PIO_STATUS_BLOCK status) {
        constexpr ULONG openDisposition = 1;
        return usvfs::hook_NtCreateFile(
            file, FILE_GENERIC_READ, attributes, status, nullptr, FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ, openDisposition,
            FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
      });
}

static void expectNativeNtCreateFileResult(POBJECT_ATTRIBUTES attributes)
{
  const auto open = [attributes](NtCreateFile_type createFile, PHANDLE file) {
    constexpr ULONG openDisposition = 1;
    IO_STATUS_BLOCK status{};
    return createFile(
        file, FILE_GENERIC_READ, attributes, &status, nullptr, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, openDisposition,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
  };

  HANDLE native           = INVALID_HANDLE_VALUE;
  const NTSTATUS expected = open(::NtCreateFile, &native);
  if (expected >= 0) {
    ASSERT_NE(nullptr, native);
    ASSERT_NE(INVALID_HANDLE_VALUE, native);
    EXPECT_EQ(STATUS_SUCCESS, ::NtClose(native));
  }

  HANDLE hooked         = INVALID_HANDLE_VALUE;
  const NTSTATUS actual = open(usvfs::hook_NtCreateFile, &hooked);
  EXPECT_EQ(expected, actual);
  if (actual >= 0) {
    ASSERT_NE(nullptr, hooked);
    ASSERT_NE(INVALID_HANDLE_VALUE, hooked);
    EXPECT_EQ(STATUS_SUCCESS, usvfs::hook_NtClose(hooked));
  }
}

TEST_F(USVFSTest, NtCreateFileDelegatesNullObjectAttributes)
{
  expectNativeNtCreateFileResult(nullptr);
}

TEST_F(USVFSTest, NtCreateFileDelegatesNullObjectName)
{
  OBJECT_ATTRIBUTES attributes{sizeof(OBJECT_ATTRIBUTES)};
  expectNativeNtCreateFileResult(&attributes);
}

TEST_F(USVFSTest, NtCreateFileDelegatesEmptyObjectName)
{
  UNICODE_STRING empty{};
  OBJECT_ATTRIBUTES attributes{sizeof(OBJECT_ATTRIBUTES), nullptr, &empty};
  expectNativeNtCreateFileResult(&attributes);
}

TEST_F(USVFSTest, NtCreateFileReopensUntrackedHandleWithEmptyName)
{
  const HANDLE root = ::CreateFileW(
      REAL_FILEW, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, root);
  ON_BLOCK_EXIT([&] {
    ::CloseHandle(root);
  });
  UNICODE_STRING empty{};
  OBJECT_ATTRIBUTES attributes{sizeof(OBJECT_ATTRIBUTES), root, &empty};
  expectNativeNtCreateFileResult(&attributes);
}

static void checkEmptyNameLogging()
{
  WCHAR buffer[] = L"outside-name-length";
  UNICODE_STRING empty{0, sizeof(buffer), buffer};
  OBJECT_ATTRIBUTES attributes{sizeof(OBJECT_ATTRIBUTES), nullptr, &empty};
  expectNativeNtCreateFileResult(&attributes);

  usvfsInitLogging();
  expectNativeNtCreateFileResult(&attributes);

  char message[1024];
  bool loggedEmptyName = false;
  while (usvfsGetLogMessages(message, sizeof(message), false)) {
    const std::string_view line(message);
    EXPECT_EQ(std::string_view::npos, line.find("outside-name-length"));
    if (line.find("failed to set from handle: <empty>") != std::string_view::npos) {
      loggedEmptyName = true;
    }
  }
  EXPECT_TRUE(loggedEmptyName);
}

TEST(NtCreateFileDeathTest, NtCreateFileDelegatesEmptyNameBeforeAndAfterLoggingInit)
{
  // Only a fresh process has the DLL's original loggers before usvfsInitLogging.
  EXPECT_EXIT(
      {
        checkEmptyNameLogging();
        std::exit(testing::Test::HasFailure() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(USVFSTestWithReroute, NtOpenFileRedirectsAbsolutePathWithoutRoot)
{
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(VIRTUAL_FILEW));
  const HANDLE file =
      hooked_NtOpenFile(LR"(C:\np.exe)", FILE_GENERIC_READ, FILE_SHARE_READ,
                        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, file);
  EXPECT_EQ(STATUS_SUCCESS, usvfs::hook_NtClose(file));
}

TEST_F(USVFSTest, FailedRerouteDoesNotReportSuccessOrOpenTheOriginalFile)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> context(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  const auto publication = context->vfs().ensurePublished();
  const auto name =
      ush::string_cast<std::wstring>(publication.deltaShmPrefix, ush::CodePage::UTF8);
  auto section = ush::Win32SharedMapping::openReadWrite(name.c_str());
  ASSERT_TRUE(section);
  ASSERT_TRUE(context->vfs().addFile(VIRTUAL_FILEW, REAL_FILEW));
  section->writableBytes()[sizeof(ush::DeltaLogHeader)] = std::byte{0xff};

  const std::filesystem::path path(winapi::wide::getModuleFileName(nullptr));
  ASSERT_TRUE(std::filesystem::is_regular_file(path));
  usvfs::UnicodeString fileName((L"\\??\\" + path.native()).c_str());
  OBJECT_ATTRIBUTES attributes{sizeof(attributes), nullptr,
                               static_cast<PUNICODE_STRING>(fileName),
                               OBJ_CASE_INSENSITIVE};
  FILE_BASIC_INFORMATION basic{};
  FILE_NETWORK_OPEN_INFORMATION full{};
  FILE_STAT_INFORMATION stat{};
  IO_STATUS_BLOCK status{};
  ::SetLastError(ERROR_MORE_DATA);
  const auto query   = usvfs::hook_NtQueryAttributesFile(&attributes, &basic);
  const auto ntError = ::GetLastError();
  EXPECT_EQ(STATUS_UNEXPECTED_IO_ERROR, query);
  EXPECT_EQ(ERROR_MORE_DATA, ntError);
  EXPECT_EQ(STATUS_UNEXPECTED_IO_ERROR,
            usvfs::hook_NtQueryFullAttributesFile(&attributes, &full));
  EXPECT_EQ(STATUS_UNEXPECTED_IO_ERROR, usvfs::hook_NtQueryInformationByName(
                                            &attributes, &status, &stat, sizeof(stat),
                                            static_cast<FILE_INFORMATION_CLASS>(68)));
  HANDLE file             = nullptr;
  constexpr ULONG options = FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  EXPECT_EQ(STATUS_UNEXPECTED_IO_ERROR,
            usvfs::hook_NtOpenFile(&file, FILE_GENERIC_READ, &attributes, &status,
                                   FILE_SHARE_READ, options));
  if (file)
    usvfs::hook_NtClose(file);
  file = nullptr;
  EXPECT_EQ(STATUS_UNEXPECTED_IO_ERROR,
            usvfs::hook_NtCreateFile(&file, FILE_GENERIC_READ, &attributes, &status,
                                     nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, 1,
                                     options, nullptr, 0));
  if (file)
    usvfs::hook_NtClose(file);
  ::SetLastError(ERROR_SUCCESS);
  const auto result = usvfs::hook_GetFileAttributesW(path.c_str());
  const auto error  = ::GetLastError();
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, result);
  EXPECT_EQ(ERROR_UNHANDLED_EXCEPTION, error);
  WIN32_FILE_ATTRIBUTE_DATA data{};
  ::SetLastError(ERROR_SUCCESS);
  const auto extended =
      usvfs::hook_GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data);
  const auto extendedError = ::GetLastError();
  EXPECT_FALSE(extended);
  EXPECT_EQ(ERROR_UNHANDLED_EXCEPTION, extendedError);
}

TEST_F(USVFSTest, GetFileAttributesHookReportsCorrectErrorOnMissingFile)
{
  ASSERT_NO_THROW({
    try {
      auto params = defaultUsvfsParams();
      std::unique_ptr<usvfs::HookContext> ctx(
          usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
      DWORD res = usvfs::hook_GetFileAttributesW(VIRTUAL_FILEW);

      ASSERT_EQ(INVALID_FILE_ATTRIBUTES, res);
      ASSERT_EQ(ERROR_FILE_NOT_FOUND, ::GetLastError());
    } catch (const std::exception& e) {
      logger()->error("Exception: {}", e.what());
      throw;
    }
  });
}

TEST_F(USVFSTest, GetFileAttributesHookRedirectsFile)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();

  tree.addFile(
      ush::string_cast<std::string>(VIRTUAL_FILEW, ush::CodePage::UTF8).c_str(),
      usvfs::RedirectionDataLocal(REAL_FILEA));

  ASSERT_EQ(::GetFileAttributesW(REAL_FILEW),
            usvfs::hook_GetFileAttributesW(VIRTUAL_FILEW));
}

class RestoreCurrentDirectory
{
public:
  ~RestoreCurrentDirectory()
  {
    EXPECT_TRUE(usvfs::hook_SetCurrentDirectoryW(original.c_str()));
  }

private:
  const std::wstring original = winapi::wide::getCurrentDirectory();
};

TEST_F(USVFSTest, OnlyLocalAdministrativeSharesUseTheDriveMapping)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_NE(nullptr, ctx);
  constexpr auto drive       = LR"(C:\usvfs_virtual\Data\plugin.esp)";
  const DWORD fileAttributes = ::GetFileAttributesW(REAL_FILEW);
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, fileAttributes);
  ASSERT_TRUE(ctx->vfs().addFile(drive, REAL_FILEW));
  for (const auto path : {drive, LR"(\\LOCALHOST\c$\usvfs_virtual\Data\plugin.esp)",
                          LR"(\\LoCaLhOsT\C$\usvfs_virtual\Data\plugin.esp)",
                          LR"(\\127.0.0.1\C$\usvfs_virtual\Data\plugin.esp)"}) {
    EXPECT_EQ(fileAttributes, usvfs::hook_GetFileAttributesW(path)) << path;
  }

  // Give the UNC keys distinct local targets so these checks need no network share.
  const DWORD directoryAttributes = ::GetFileAttributesW(REAL_DIRW);
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, directoryAttributes);
  ASSERT_NE(fileAttributes, directoryAttributes);
  for (const auto path : {LR"(\\localhost\share\usvfs_virtual\Data\plugin.esp)",
                          LR"(\\otherhost\C$\usvfs_virtual\Data\plugin.esp)",
                          LR"(\\localhost\C$extra\usvfs_virtual\Data\plugin.esp)"}) {
    ASSERT_TRUE(ctx->vfs().addDirectory(path, REAL_DIRW));
    EXPECT_EQ(directoryAttributes, usvfs::hook_GetFileAttributesW(path)) << path;
  }
}

static void expectWideAttributes(LPCWSTR path, LPCWSTR physical)
{
  SCOPED_TRACE(path);
  WIN32_FILE_ATTRIBUTE_DATA expected{};
  ASSERT_TRUE(::GetFileAttributesExW(physical, GetFileExInfoStandard, &expected));
  EXPECT_EQ(expected.dwFileAttributes, usvfs::hook_GetFileAttributesW(path));

  WIN32_FILE_ATTRIBUTE_DATA actual{};
  ASSERT_TRUE(usvfs::hook_GetFileAttributesExW(path, GetFileExInfoStandard, &actual))
      << ::GetLastError();
  EXPECT_EQ(expected.dwFileAttributes, actual.dwFileAttributes);
  EXPECT_EQ(expected.nFileSizeHigh, actual.nFileSizeHigh);
  EXPECT_EQ(expected.nFileSizeLow, actual.nFileSizeLow);
}

static void expectWideAttributeError(LPCWSTR path, DWORD expected)
{
  SCOPED_TRACE(path);
  ::SetLastError(ERROR_SUCCESS);
  const DWORD attributes = usvfs::hook_GetFileAttributesW(path);
  const DWORD error      = ::GetLastError();
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, attributes);
  EXPECT_EQ(expected, error);

  WIN32_FILE_ATTRIBUTE_DATA data{};
  ::SetLastError(ERROR_SUCCESS);
  const BOOL success =
      usvfs::hook_GetFileAttributesExW(path, GetFileExInfoStandard, &data);
  const DWORD extendedError = ::GetLastError();
  EXPECT_FALSE(success);
  EXPECT_EQ(expected, extendedError);
}

class CurrentDirectoryTest : public USVFSTest
{};

TEST_F(CurrentDirectoryTest, NewSessionResolvesDriveRelativePathsLikeWindows)
{
  test::TemporaryDirectory target{L"usvfs_cwd_"};
  auto params = defaultUsvfsParams("usvfs_cwd_session");
  std::unique_ptr<usvfs::HookContext> context(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_NE(nullptr, context);
  RestoreCurrentDirectory restore;
  const auto directory = test::path(LR"(X:\)") / target.root.filename();
  ASSERT_TRUE(context->vfs().addDirectory(directory.native(), target.root.native()));
  ASSERT_TRUE(usvfs::hook_SetCurrentDirectoryW(directory.c_str()));

  constexpr auto relative = L"X:file.txt";
  wchar_t tracked[MAX_PATH]{};
  ASSERT_NE(0UL, usvfs::hook_GetFullPathNameW(relative, MAX_PATH, tracked, nullptr));
  ASSERT_EQ(directory / L"file.txt", test::path(tracked));

  context.reset();
  context.reset(usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_NE(nullptr, context);
  const auto expected = winapi::wide::getFullPathName(relative).first;
  ASSERT_FALSE(expected.empty());
  std::wstring resolved(expected.size() + 1, L'\0');
  const DWORD length = usvfs::hook_GetFullPathNameW(
      relative, static_cast<DWORD>(resolved.size()), resolved.data(), nullptr);
  EXPECT_EQ(expected.size(), length);
  EXPECT_EQ(expected, resolved.c_str());
}

TEST_F(CurrentDirectoryTest,
       WideAttributesUseTrackedDirectoryForPhysicalAndVirtualFiles)
{
  auto params = defaultUsvfsParams("usvfs_attribute_cwd");
  std::unique_ptr<usvfs::HookContext> context(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_NE(nullptr, context);
  const std::filesystem::path executable(winapi::wide::getModuleFileName(nullptr));
  const auto tracked         = executable.parent_path();
  constexpr auto virtualName = L"usvfs_attribute_virtual.ini";
  ASSERT_TRUE(context->vfs().addFile((tracked / virtualName).native(), REAL_FILEW));
  RestoreCurrentDirectory restore;
  ASSERT_TRUE(usvfs::hook_SetCurrentDirectoryW(tracked.c_str()));
  // Change only the process directory. Both relative names must still use tracked.
  ASSERT_TRUE(::SetCurrentDirectoryW(tracked.parent_path().c_str()));
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES,
            ::GetFileAttributesW(executable.filename().c_str()));
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(virtualName));
  expectWideAttributes(executable.filename().c_str(), executable.c_str());
  expectWideAttributes(virtualName, REAL_FILEW);
}

TEST_F(CurrentDirectoryTest, ConcurrentDriveChangesKeepRelativePathsConsistent)
{
  auto params = defaultUsvfsParams("usvfs_cwd_test");
  std::unique_ptr<usvfs::HookContext> context(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_NE(nullptr, context);

  RestoreCurrentDirectory restore;
  constexpr auto first  = LR"(X:\usvfs_first)";
  constexpr auto second = LR"(Y:\usvfs_second)";
  const auto target     = test::path_of_test_bin().wstring();
  for (const auto directory : {first, second}) {
    ASSERT_TRUE(context->vfs().addDirectory(directory, target));
    ASSERT_TRUE(usvfs::hook_SetCurrentDirectoryW(directory));
  }

  constexpr int rounds = 128;
  std::barrier phase(2);
  bool writesSucceeded = true;
  std::jthread writer([&] {
    for (int round = 0; round < rounds; ++round) {
      phase.arrive_and_wait();
      if (!usvfs::hook_SetCurrentDirectoryW(round % 2 == 0 ? first : second)) {
        writesSucceeded = false;
      }
      phase.arrive_and_wait();
    }
  });

  for (int round = 0; round < rounds; ++round) {
    phase.arrive_and_wait();
    wchar_t buffer[MAX_PATH + 1]{};
    const DWORD length = usvfs::hook_GetCurrentDirectoryW(MAX_PATH, buffer);
    const std::wstring_view directory(buffer);
    EXPECT_EQ(directory.size(), length);
    EXPECT_TRUE(directory == first || directory == second) << buffer;

    const DWORD resolved =
        usvfs::hook_GetFullPathNameW(L"file.txt", MAX_PATH, buffer, nullptr);
    const std::wstring_view path(buffer);
    EXPECT_EQ(path.size(), resolved);
    EXPECT_TRUE(path == LR"(X:\usvfs_first\file.txt)" ||
                path == LR"(Y:\usvfs_second\file.txt)")
        << buffer;

    EXPECT_NE(0UL,
              usvfs::hook_GetFullPathNameW(L"X:file.txt", MAX_PATH, buffer, nullptr));
    EXPECT_STREQ(LR"(X:\usvfs_first\file.txt)", buffer);

    phase.arrive_and_wait();
    EXPECT_NE(0UL, usvfs::hook_GetCurrentDirectoryW(MAX_PATH, buffer));
    EXPECT_STREQ(round % 2 == 0 ? first : second, buffer);
  }
  writer.join();
  EXPECT_TRUE(writesSucceeded);
}

TEST_F(USVFSTest, GetCurrentDirectoryAHookReportsRequiredSize)
{
  const DWORD expected = ::GetCurrentDirectoryA(0, nullptr);
  ASSERT_NE(0UL, expected);
  char tooSmall[1];

  EXPECT_EQ(expected, usvfs::hook_GetCurrentDirectoryA(0, nullptr));
  EXPECT_EQ(expected, usvfs::hook_GetCurrentDirectoryA(1, tooSmall));
}

TEST_F(USVFSTest, GetCurrentDirectoryAHookCopiesDirectory)
{
  char expected[MAX_PATH];
  const DWORD expectedLength = ::GetCurrentDirectoryA(MAX_PATH, expected);
  ASSERT_NE(0UL, expectedLength);
  char actual[MAX_PATH];

  EXPECT_EQ(expectedLength, usvfs::hook_GetCurrentDirectoryA(MAX_PATH, actual));
  EXPECT_STREQ(expected, actual);
}

TEST_F(USVFSTest, GetCurrentDirectoryAHookTakesBufferLengthBeyondInt)
{
  char expected[MAX_PATH];
  const DWORD expectedLength = ::GetCurrentDirectoryA(MAX_PATH, expected);
  ASSERT_NE(0UL, expectedLength);
  // the hook writes only the directory and its terminating null
  char actual[MAX_PATH];
  const DWORD beyondInt = static_cast<DWORD>(INT_MAX) + 1;

  EXPECT_EQ(expectedLength, usvfs::hook_GetCurrentDirectoryA(beyondInt, actual));
  EXPECT_STREQ(expected, actual);
}

TEST_F(USVFSTest, GetCurrentDirectoryAHookFailsWithConversionError)
{
  ::SetLastError(ERROR_SUCCESS);

  EXPECT_EQ(0UL, usvfs::hook_GetCurrentDirectoryA(MAX_PATH, nullptr));
  EXPECT_EQ(static_cast<DWORD>(ERROR_INVALID_PARAMETER), ::GetLastError());
}
/*
TEST_F(USVFSTest, GetFullPathNameOnRegularCurrentDirectory)
{
  USVFSParameters params;
  USVFSInitParameters(&params, "usvfs_test", true, LogLevel::Debug,
CrashDumpsType::None, ""); std::unique_ptr<usvfs::HookContext>
ctx(CreateHookContext(params, ::GetModuleHandle(nullptr)));

  std::wstring expected = winapi::wide::getCurrentDirectory() + L"\\filename.txt";

  DWORD bufferLength = 32767;
  std::unique_ptr<wchar_t[]> buffer(new wchar_t[bufferLength]);
  LPWSTR filePart = nullptr;

  DWORD res = usvfs::hook_GetFullPathNameW(L"filename.txt", bufferLength, buffer.get(),
&filePart);

  ASSERT_NE(0UL, res);
  ASSERT_EQ(expected, std::wstring(buffer.get()));
}*/

TEST_F(USVFSTest, NtQueryObjectVirtualFile)
{
  std::wstring c_drive_device;
  {
    // find the device path for C:
    HANDLE hdl = ::CreateFileW(
        L"C:\\", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

    char buffer[2048];
    ASSERT_EQ(STATUS_SUCCESS, ::NtQueryObject(hdl, ObjectNameInformation, buffer,
                                              sizeof(buffer), nullptr));

    OBJECT_NAME_INFORMATION* information =
        reinterpret_cast<OBJECT_NAME_INFORMATION*>(buffer);

    c_drive_device =
        std::wstring(information->Name.Buffer, information->Name.Length / 2);

    ::CloseHandle(hdl);
  }

  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  usvfs::RedirectionTreeContainer& tree = ctx->redirectionTable();

  tree.addFile(L"C:\\np.exe", usvfs::RedirectionDataLocal(REAL_FILEA));

  HANDLE hdl = hooked_NtOpenFile(L"C:\\np.exe", FILE_GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 FILE_NON_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl) << "last error=" << ::GetLastError();

  {
    char buffer[1024];
    IO_STATUS_BLOCK status;
    const auto res = usvfs::hook_NtQueryInformationFile(
        hdl, &status, buffer, sizeof(buffer), FileNameInformation);
    ASSERT_EQ(STATUS_SUCCESS, res);
    ASSERT_EQ(STATUS_SUCCESS, status.Status);

    FILE_NAME_INFORMATION* fileNameInfo =
        reinterpret_cast<FILE_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(L"\\np.exe",
              std::wstring(fileNameInfo->FileName, fileNameInfo->FileNameLength / 2));
  }

  {
    char buffer[1024];
    IO_STATUS_BLOCK status;
    const auto res = usvfs::hook_NtQueryInformationFile(
        hdl, &status, buffer, sizeof(buffer), FileNormalizedNameInformation);
    ASSERT_EQ(STATUS_SUCCESS, res);
    ASSERT_EQ(STATUS_SUCCESS, status.Status);
    ASSERT_EQ(sizeof(ULONG) + 7 * 2, status.Information);

    FILE_NAME_INFORMATION* fileNameInfo =
        reinterpret_cast<FILE_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(L"\\np.exe",
              std::wstring(fileNameInfo->FileName, fileNameInfo->FileNameLength / 2));
  }

  // buffer of size should be too small for the original path (\Windows\notepad.exe)
  // but not for \np.exe
  {
    // the required size should be sizeof(ULONG) + 7 * 2 but apparently that is
    // not enough for the CI so using 16 * 2 which should be large enough for
    // the hooked version, but still too short for the non-hooked one
    char buffer[sizeof(ULONG) + 7 * 2];
    IO_STATUS_BLOCK status;
    NTSTATUS res;

    res = ::NtQueryInformationFile(hdl, &status, buffer, sizeof(buffer),
                                   FileNameInformation);
    ASSERT_EQ(STATUS_BUFFER_OVERFLOW, res);
    ASSERT_EQ(STATUS_BUFFER_OVERFLOW, status.Status);

    res = usvfs::hook_NtQueryInformationFile(hdl, &status, buffer, sizeof(buffer),
                                             FileNameInformation);
    ASSERT_EQ(STATUS_SUCCESS, res);
    ASSERT_EQ(STATUS_SUCCESS, status.Status);
    ASSERT_EQ(sizeof(ULONG) + 7 * 2, status.Information);

    FILE_NAME_INFORMATION* fileNameInfo =
        reinterpret_cast<FILE_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(L"\\np.exe",
              std::wstring(fileNameInfo->FileName, fileNameInfo->FileNameLength / 2));
  }

  {
    char buffer[2048];
    const auto res = usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer,
                                               sizeof(buffer), nullptr);
    ASSERT_EQ(STATUS_SUCCESS, res);

    OBJECT_NAME_INFORMATION* information =
        reinterpret_cast<OBJECT_NAME_INFORMATION*>(buffer);
    ASSERT_EQ(c_drive_device + L"np.exe",
              std::wstring(information->Name.Buffer,
                           information->Name.Length / sizeof(wchar_t)));
  }

  const auto expectedName   = c_drive_device + L"np.exe";
  const auto expectedLength = static_cast<ULONG>(
      sizeof(OBJECT_NAME_INFORMATION) + (expectedName.size() + 1) * sizeof(WCHAR));
  const ULONG intermediateLength = expectedLength + sizeof(WCHAR);
  {
    char buffer[2048];
    ULONG physicalLength = 0;
    ASSERT_EQ(STATUS_SUCCESS, ::NtQueryObject(hdl, ObjectNameInformation, buffer,
                                              sizeof(buffer), &physicalLength));
    ASSERT_GT(physicalLength, intermediateLength);
  }

  constexpr ULONG largeLength = sizeof(OBJECT_NAME_INFORMATION) + 65536;
  for (const ULONG length : {largeLength, intermediateLength, expectedLength}) {
    SCOPED_TRACE(length);
    std::vector<char> buffer(length + 16, '\x55');
    ULONG returnedLength = 0;
    ASSERT_EQ(STATUS_SUCCESS,
              usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer.data(),
                                        length, &returnedLength));
    EXPECT_EQ(expectedLength, returnedLength);
    EXPECT_TRUE(std::all_of(buffer.begin() + length, buffer.end(), [](char value) {
      return value == '\x55';
    }));

    const auto& name =
        reinterpret_cast<const OBJECT_NAME_INFORMATION*>(buffer.data())->Name;
    ASSERT_EQ(reinterpret_cast<WCHAR*>(buffer.data() + sizeof(OBJECT_NAME_INFORMATION)),
              name.Buffer);
    EXPECT_EQ(expectedName.size() * sizeof(WCHAR), name.Length);
    EXPECT_EQ((expectedName.size() + 1) * sizeof(WCHAR), name.MaximumLength);
    EXPECT_EQ(expectedName, std::wstring_view(name.Buffer, expectedName.size()));
    EXPECT_EQ(L'\0', name.Buffer[expectedName.size()]);
  }

  {
    ULONG requiredLength;
    NTSTATUS res;
    char buffer[2048];

    res =
        usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer,
                                  sizeof(OBJECT_NAME_INFORMATION) - 1, &requiredLength);
    ASSERT_EQ(STATUS_INFO_LENGTH_MISMATCH, res);
    ASSERT_EQ(expectedLength, requiredLength);

    res = usvfs::hook_NtQueryObject(hdl, ObjectNameInformation, buffer,
                                    sizeof(OBJECT_NAME_INFORMATION), &requiredLength);
    ASSERT_EQ(STATUS_BUFFER_OVERFLOW, res);
    ASSERT_EQ(expectedLength, requiredLength);
  }

  usvfs::hook_NtClose(hdl);
}

namespace
{

std::wstring objectNameOf(HANDLE handle, NtQueryObject_type queryObject)
{
  // room for the longest name a UNICODE_STRING holds and its terminator
  std::vector<char> buffer(sizeof(OBJECT_NAME_INFORMATION) + 65536);
  EXPECT_EQ(STATUS_SUCCESS, queryObject(handle, ObjectNameInformation, buffer.data(),
                                        static_cast<ULONG>(buffer.size()), nullptr));
  const auto* information =
      reinterpret_cast<const OBJECT_NAME_INFORMATION*>(buffer.data());
  return std::wstring(information->Name.Buffer,
                      information->Name.Length / sizeof(wchar_t));
}

}  // namespace

TEST_F(USVFSTest, NtQueryObjectVirtualFileBelowVirtualDirectory)
{
  // the closest existing ancestor is a directory, which the system names without the
  // trailing separator it gives the root of a drive
  const std::wstring existingDirectory = LR"(C:\Users\Public)";
  const HANDLE directory =
      ::CreateFileW(existingDirectory.c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, directory) << "last error=" << ::GetLastError();
  const std::wstring directoryName = objectNameOf(directory, ::NtQueryObject);
  ::CloseHandle(directory);

  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> context(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  const std::wstring virtualFile =
      existingDirectory + LR"(\tvfs_virtual_dir\virtual.ini)";
  context->redirectionTable().addFile(virtualFile,
                                      usvfs::RedirectionDataLocal(REAL_FILEA));
  const HANDLE file =
      hooked_NtOpenFile(virtualFile.c_str(), FILE_GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_NON_DIRECTORY_FILE);
  ASSERT_NE(INVALID_HANDLE_VALUE, file) << "last error=" << ::GetLastError();

  EXPECT_EQ(directoryName + LR"(\tvfs_virtual_dir\virtual.ini)",
            objectNameOf(file, usvfs::hook_NtQueryObject));
  usvfs::hook_NtClose(file);
}

namespace
{

// a real directory with an 8.3 alias on most volumes; the tests that need an alias
// skip where it has none
constexpr LPCWSTR ALIASED_DIRW = L"C:\\Program Files";

// a virtual file in ALIASED_DIRW
constexpr LPCWSTR ALIASED_DIR_FILE_NAMEW = L"usvfs_short_name.exe";
constexpr LPCWSTR ALIASED_DIR_FILEW      = L"C:\\Program Files\\usvfs_short_name.exe";

// the 8.3 form of a real path, which is the path itself without aliases
std::wstring shortPathOf(LPCWSTR path)
{
  std::array<wchar_t, MAX_PATH> buffer{};
  const DWORD length =
      ::GetShortPathNameW(path, buffer.data(), static_cast<DWORD>(buffer.size()));
  return length > 0 && length < buffer.size() ? std::wstring(buffer.data(), length)
                                              : std::wstring(path);
}

}  // namespace

TEST_F(USVFSTest, GetFileAttributesHookRedirectsShortNamePath)
{
  const std::wstring shortDirectory = shortPathOf(ALIASED_DIRW);
  if (shortDirectory == ALIASED_DIRW) {
    GTEST_SKIP() << ALIASED_DIRW << " has no 8.3 alias";
  }

  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ctx->redirectionTable().addFile(ALIASED_DIR_FILEW,
                                  usvfs::RedirectionDataLocal(REAL_FILEA));

  const std::wstring shortFile = shortDirectory + L"\\" + ALIASED_DIR_FILE_NAMEW;
  ASSERT_EQ(::GetFileAttributesW(REAL_FILEW),
            usvfs::hook_GetFileAttributesW(shortFile.c_str()));
}

TEST_F(USVFSTest, NtOpenFileHookRedirectsShortNamePath)
{
  const std::wstring shortDirectory = shortPathOf(ALIASED_DIRW);
  if (shortDirectory == ALIASED_DIRW) {
    GTEST_SKIP() << ALIASED_DIRW << " has no 8.3 alias";
  }

  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ctx->redirectionTable().addFile(ALIASED_DIR_FILEW,
                                  usvfs::RedirectionDataLocal(REAL_FILEA));

  const std::wstring shortFile = shortDirectory + L"\\" + ALIASED_DIR_FILE_NAMEW;
  HANDLE hdl = hooked_NtOpenFile(shortFile.c_str(), FILE_GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 FILE_NON_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

  usvfs::hook_NtClose(hdl);
}

TEST_F(USVFSTest, NtQueryDirectoryFileFindsVirtualFileThroughShortNamePath)
{
  const std::wstring shortDirectory = shortPathOf(ALIASED_DIRW);
  if (shortDirectory == ALIASED_DIRW) {
    GTEST_SKIP() << ALIASED_DIRW << " has no 8.3 alias";
  }

  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> ctx(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ctx->redirectionTable().addFile(ALIASED_DIR_FILEW,
                                  usvfs::RedirectionDataLocal(REAL_FILEA));

  HANDLE hdl = hooked_NtOpenFile(shortDirectory.c_str(), FILE_GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

  IO_STATUS_BLOCK status;
  char buffer[1024];
  usvfs::UnicodeString fileName(ALIASED_DIR_FILE_NAMEW);
  ASSERT_EQ(STATUS_SUCCESS, usvfs::hook_NtQueryDirectoryFile(
                                hdl, nullptr, nullptr, nullptr, &status, buffer,
                                sizeof(buffer), FileDirectoryInformation, TRUE,
                                static_cast<PUNICODE_STRING>(fileName), TRUE));

  const auto* info = reinterpret_cast<FILE_DIRECTORY_INFORMATION*>(buffer);
  ASSERT_EQ(ALIASED_DIR_FILE_NAMEW,
            std::wstring(info->FileName, info->FileNameLength / sizeof(WCHAR)));

  usvfs::hook_NtClose(hdl);
}

namespace
{

std::wstring extendedLengthPath(const std::wstring& path)
{
  return LR"(\\?\)" + path;
}

void createDirectories(const std::wstring& path)
{
  for (size_t separator = path.find(L'\\', 3);;
       separator        = path.find(L'\\', separator + 1)) {
    ::CreateDirectoryW(extendedLengthPath(path.substr(0, separator)).c_str(), nullptr);
    if (separator == std::wstring::npos) {
      break;
    }
  }
}

void writeFile(const std::wstring& path, std::string_view content)
{
  HANDLE file = ::CreateFileW(extendedLengthPath(path).c_str(), GENERIC_WRITE, 0,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, file) << "last error=" << ::GetLastError();
  DWORD written = 0;
  ::WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written,
              nullptr);
  ::CloseHandle(file);
}

void removeTree(const std::wstring& path)
{
  WIN32_FIND_DATAW data;
  HANDLE find = ::FindFirstFileW(extendedLengthPath(path + L"\\*").c_str(), &data);
  if (find != INVALID_HANDLE_VALUE) {
    do {
      const std::wstring name = data.cFileName;
      if (name == L"." || name == L"..") {
        continue;
      }
      if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        removeTree(path + L"\\" + name);
      } else {
        ::DeleteFileW(extendedLengthPath(path + L"\\" + name).c_str());
      }
    } while (::FindNextFileW(find, &data));
    ::FindClose(find);
  }
  ::RemoveDirectoryW(extendedLengthPath(path).c_str());
}

std::string toUtf8(const std::wstring& path)
{
  return ush::string_cast<std::string>(path, ush::CodePage::UTF8);
}

bool findsName(HANDLE find, WIN32_FIND_DATAW& data, std::wstring_view name)
{
  if (find == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool isFound = false;
  do {
    isFound = isFound || name == data.cFileName;
  } while (::FindNextFileW(find, &data));
  ::FindClose(find);
  return isFound;
}

}  // namespace

// Files whose paths exceed MAX_PATH, kept in C:\Users\Public rather than the temporary
// directory, which a filter driver may sit in front of. This process is not long path
// aware, so the file functions take such paths only in their \\?\ form, as they do in
// most processes usvfs hooks.
class USVFSLongPathTest : public testing::Test
{
public:
  void SetUp() override
  {
    SHMLogger::create("usvfs");
    usvfsInitLogging();
    auto params = defaultUsvfsParams();
    m_context.reset(usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));

    m_root    = L"C:\\Users\\Public\\tvfs_long_path_" +
                std::to_wstring(::GetCurrentProcessId());
    m_longDir = m_root;
    for (wchar_t letter = L'a'; letter < L'g'; ++letter) {
      m_longDir += L'\\' + std::wstring(48, letter);
    }
    createDirectories(m_longDir);
    createDirectories(dataDir());
    writeFile(longFile(), "[section]\r\nkey=value\r\n");
  }

  void TearDown() override
  {
    removeTree(m_root);
    m_context.reset();

    std::array<char, 1024> buffer;
    while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
      std::cout << buffer.data() << std::endl;
    }
    SHMLogger::free();
  }

protected:
  // a short directory, where the tests map the long files in
  std::wstring dataDir() const { return m_root + L"\\data"; }
  std::wstring longFile() const { return m_longDir + L"\\real.ini"; }

  ush::VfsNamespace& vfs() { return m_context->vfs(); }
  usvfs::RedirectionTreeContainer& tree() { return m_context->redirectionTable(); }

  std::wstring m_root;
  // more than MAX_PATH characters long
  std::wstring m_longDir;

private:
  std::unique_ptr<usvfs::HookContext> m_context;
};

TEST_F(USVFSLongPathTest, WideAttributesPreserveVerbatimTrailingDots)
{
  const auto physical = dataDir() + L"\\physical.";
  const auto mapped   = dataDir() + L"\\virtual.";
  ASSERT_NO_FATAL_FAILURE(writeFile(physical, "physical"));
  ASSERT_TRUE(vfs().addFile(mapped, longFile()));
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(physical.c_str()));
  const auto verbatim = extendedLengthPath(physical);
  expectWideAttributes(verbatim.c_str(), verbatim.c_str());
  expectWideAttributes(extendedLengthPath(mapped).c_str(),
                       extendedLengthPath(longFile()).c_str());
  expectWideAttributeError(mapped.c_str(), ERROR_FILE_NOT_FOUND);
}

TEST_F(USVFSLongPathTest, WideAttributesKeepDeletedMappingOverPhysicalNamesake)
{
  const auto path = dataDir() + L"\\deleted.ini";
  ASSERT_NO_FATAL_FAILURE(writeFile(path, "physical"));
  ASSERT_TRUE(vfs().addFile(path, longFile()));
  ASSERT_TRUE(usvfs::hook_DeleteFileW(path.c_str()));
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(path.c_str()));
  expectWideAttributeError(path.c_str(), ERROR_FILE_NOT_FOUND);
}

TEST_F(USVFSLongPathTest, WideAttributesDistinguishVirtualParentFromMissingParent)
{
  const auto parent      = m_root + L"\\virtual_parent";
  const auto missing     = parent + L"\\missing.ini";
  const DWORD attributes = ::GetFileAttributesW(missing.c_str());
  const DWORD error      = ::GetLastError();
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, attributes);
  ASSERT_EQ(ERROR_PATH_NOT_FOUND, error);
  expectWideAttributeError(missing.c_str(), ERROR_PATH_NOT_FOUND);
  ASSERT_TRUE(vfs().addDirectory(parent, dataDir()));
  expectWideAttributeError(missing.c_str(), ERROR_FILE_NOT_FOUND);
}

TEST_F(USVFSLongPathTest, GetFileAttributesHookTakesExtendedLengthPath)
{
  const std::wstring path = extendedLengthPath(longFile());
  const DWORD expected    = ::GetFileAttributesW(path.c_str());
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, expected);

  EXPECT_EQ(expected, usvfs::hook_GetFileAttributesW(path.c_str()));
}

TEST_F(USVFSLongPathTest, GetFileAttributesExHookTakesExtendedLengthPath)
{
  const std::wstring path = extendedLengthPath(longFile());
  WIN32_FILE_ATTRIBUTE_DATA data{};

  ASSERT_TRUE(
      usvfs::hook_GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
      << "last error=" << ::GetLastError();
  EXPECT_EQ(::GetFileAttributesW(path.c_str()), data.dwFileAttributes);
}

TEST_F(USVFSLongPathTest, FindFirstFileExHookTakesExtendedLengthPath)
{
  const std::wstring pattern = extendedLengthPath(m_longDir + L"\\*");
  WIN32_FIND_DATAW data;

  const HANDLE find = usvfs::hook_FindFirstFileExW(
      pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);

  EXPECT_TRUE(findsName(find, data, L"real.ini")) << "last error=" << ::GetLastError();
}

TEST_F(USVFSLongPathTest, FindFirstFileExHookTakesExtendedLengthPathInShortDirectory)
{
  // a directory short enough for every file function to take it without a prefix,
  // holding a file whose path exceeds MAX_PATH
  const std::wstring directory = m_longDir.substr(0, m_root.size() + 4 * 49);
  const std::wstring name      = std::wstring(64, L'n') + L".ini";
  ASSERT_LT(directory.size(), MAX_PATH - 12);
  ASSERT_GT(directory.size() + 1 + name.size(), MAX_PATH);
  writeFile(directory + L"\\" + name, "");
  WIN32_FIND_DATAW data;

  const HANDLE find = usvfs::hook_FindFirstFileExW(
      extendedLengthPath(directory + L"\\" + name).c_str(), FindExInfoBasic, &data,
      FindExSearchNameMatch, nullptr, 0);

  EXPECT_TRUE(findsName(find, data, name)) << "last error=" << ::GetLastError();
}

TEST_F(USVFSLongPathTest, FindFirstFileExHookFindsVerbatimNameEndingInDot)
{
  writeFile(dataDir() + L"\\name.", "");
  WIN32_FIND_DATAW data;

  const HANDLE find = usvfs::hook_FindFirstFileExW(
      extendedLengthPath(dataDir() + L"\\name.").c_str(), FindExInfoBasic, &data,
      FindExSearchNameMatch, nullptr, 0);

  EXPECT_TRUE(findsName(find, data, L"name.")) << "last error=" << ::GetLastError();
}

TEST_F(USVFSLongPathTest, FindFirstFileExHookMatchesTrailingDotOfPlainPathAsDos)
{
  // the file functions take "*." for the names without an extension only in a path
  // they normalize
  writeFile(dataDir() + L"\\noextension", "");
  writeFile(dataDir() + L"\\extension.ini", "");
  const std::wstring pattern = dataDir() + L"\\*.";
  WIN32_FIND_DATAW data;

  const HANDLE withoutExtension = usvfs::hook_FindFirstFileExW(
      pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
  EXPECT_TRUE(findsName(withoutExtension, data, L"noextension"))
      << "last error=" << ::GetLastError();
  const HANDLE withExtension = usvfs::hook_FindFirstFileExW(
      pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
  EXPECT_FALSE(findsName(withExtension, data, L"extension.ini"));
}

TEST_F(USVFSLongPathTest, FindFirstFileExHookFindsNoFileLeftOutOfTree)
{
  // the directory maps the long one, whose file the redirection tree leaves out, as the
  // skip lists of usvfsVirtualLinkDirectoryStatic do
  tree().addDirectory(dataDir(), usvfs::RedirectionDataLocal(toUtf8(m_longDir) + "\\"),
                      usvfs::shared::FLAG_DIRECTORY);
  WIN32_FIND_DATAW data;

  const HANDLE find =
      usvfs::hook_FindFirstFileExW((dataDir() + L"\\real.ini").c_str(), FindExInfoBasic,
                                   &data, FindExSearchNameMatch, nullptr, 0);

  EXPECT_FALSE(findsName(find, data, L"real.ini"));
}

TEST_F(USVFSLongPathTest, DeleteFileHookTakesExtendedLengthPath)
{
  const std::wstring path = extendedLengthPath(longFile());

  ASSERT_TRUE(usvfs::hook_DeleteFileW(path.c_str()))
      << "last error=" << ::GetLastError();
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(path.c_str()));
}

TEST_F(USVFSLongPathTest, HooksTakeVolumeGuidPath)
{
  wchar_t volume[MAX_PATH];
  ASSERT_TRUE(::GetVolumeNameForVolumeMountPointW(L"C:\\", volume, MAX_PATH));
  // "\\?\Volume{GUID}\" followed by the path without its drive
  const std::wstring path = volume + dataDir().substr(3);
  const DWORD expected    = ::GetFileAttributesW(path.c_str());
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, expected);

  EXPECT_EQ(expected, usvfs::hook_GetFileAttributesW(path.c_str()));
  WIN32_FIND_DATAW data;
  const HANDLE find =
      usvfs::hook_FindFirstFileExW((path + L"\\*").c_str(), FindExInfoBasic, &data,
                                   FindExSearchNameMatch, nullptr, 0);
  EXPECT_TRUE(findsName(find, data, L".")) << "last error=" << ::GetLastError();
}

TEST_F(USVFSLongPathTest, GetFileAttributesHookFollowsLongReroute)
{
  const std::wstring virtualFile = dataDir() + L"\\virtual.ini";
  tree().addFile(virtualFile, usvfs::RedirectionDataLocal(toUtf8(longFile())));

  EXPECT_EQ(::GetFileAttributesW(extendedLengthPath(longFile()).c_str()),
            usvfs::hook_GetFileAttributesW(virtualFile.c_str()));
}

TEST_F(USVFSLongPathTest, GetFileAttributesExHookFollowsLongReroute)
{
  const std::wstring virtualFile = dataDir() + L"\\virtual.ini";
  tree().addFile(virtualFile, usvfs::RedirectionDataLocal(toUtf8(longFile())));
  WIN32_FILE_ATTRIBUTE_DATA data{};

  ASSERT_TRUE(usvfs::hook_GetFileAttributesExW(virtualFile.c_str(),
                                               GetFileExInfoStandard, &data))
      << "last error=" << ::GetLastError();
  EXPECT_EQ(::GetFileAttributesW(extendedLengthPath(longFile()).c_str()),
            data.dwFileAttributes);
}

namespace
{
using TrackedHandle = std::unique_ptr<void, decltype(&usvfs::hook_NtClose)>;

enum class NtOpenApi
{
  NtOpenFile,
  NtCreateFile
};

TrackedHandle openTrackedPath(NtOpenApi api, HANDLE root, const std::wstring& path,
                              ULONG type)
{
  usvfs::UnicodeString name(path);
  OBJECT_ATTRIBUTES attributes{sizeof(attributes), root,
                               static_cast<PUNICODE_STRING>(name),
                               OBJ_CASE_INSENSITIVE};
  constexpr ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  const ULONG options   = type | FILE_SYNCHRONOUS_IO_NONALERT;
  constexpr ULONG openDisposition = 1;
  IO_STATUS_BLOCK status{};
  HANDLE file = nullptr;
  const auto result =
      api == NtOpenApi::NtOpenFile
          ? usvfs::hook_NtOpenFile(&file, FILE_GENERIC_READ, &attributes, &status,
                                   share, options)
          : usvfs::hook_NtCreateFile(&file, FILE_GENERIC_READ, &attributes, &status,
                                     nullptr, FILE_ATTRIBUTE_NORMAL, share,
                                     openDisposition, options, nullptr, 0);
  EXPECT_EQ(STATUS_SUCCESS, result) << path;
  return TrackedHandle(result >= 0 ? file : nullptr, usvfs::hook_NtClose);
}

// Close the parent after the native open but before the child is registered.
thread_local TrackedHandle* parentToClose = nullptr;

DWORD WINAPI closeParentDuringFileTypeQuery(HANDLE file)
{
  const auto type = ScopedProbe<closeParentDuringFileTypeQuery>::original(file);
  if (type == FILE_TYPE_DISK && parentToClose) {
    std::exchange(parentToClose, nullptr)->reset();
  }
  return type;
}
}  // namespace

TEST_F(USVFSTest, NtQueryObjectReflectsMappingRemovalAndContextReplacement)
{
  auto params = defaultUsvfsParams();
  std::unique_ptr<usvfs::HookContext> context(
      usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_TRUE(context);
  const auto root = openTrackedPath(NtOpenApi::NtOpenFile, nullptr,
                                    LR"(\??\C:\Users\Public)", FILE_DIRECTORY_FILE);
  ASSERT_TRUE(root);
  const auto expected = objectNameOf(root.get(), ::NtQueryObject) + L"\\virtual.ini";
  constexpr auto path = LR"(C:\Users\Public\virtual.ini)";
  ASSERT_TRUE(context->vfs().addFile(path, REAL_FILEW));
  const auto file = openTrackedPath(NtOpenApi::NtOpenFile, root.get(), L"virtual.ini",
                                    FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(file);
  const auto physical = objectNameOf(file.get(), ::NtQueryObject);
  ASSERT_NE(expected, physical);

  ULONG required = 0;
  ASSERT_EQ(STATUS_INFO_LENGTH_MISMATCH,
            usvfs::hook_NtQueryObject(file.get(), ObjectNameInformation, nullptr, 0,
                                      &required));
  ASSERT_EQ(sizeof(OBJECT_NAME_INFORMATION) + (expected.size() + 1) * sizeof(WCHAR),
            required);
  std::vector<std::byte> buffer(required);
  ULONG returned = 0;
  ASSERT_EQ(STATUS_SUCCESS,
            usvfs::hook_NtQueryObject(file.get(), ObjectNameInformation, buffer.data(),
                                      required, &returned));
  EXPECT_EQ(required, returned);
  const auto& name =
      reinterpret_cast<const OBJECT_NAME_INFORMATION*>(buffer.data())->Name;
  ASSERT_EQ(expected.size() * sizeof(WCHAR), name.Length);
  EXPECT_EQ(expected, std::wstring_view(name.Buffer, name.Length / sizeof(WCHAR)));
  ASSERT_TRUE(context->vfs().removeMapping(path));
  EXPECT_EQ(physical, objectNameOf(file.get(), usvfs::hook_NtQueryObject));
  context.reset();
  context.reset(usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
  ASSERT_TRUE(context);
  ASSERT_TRUE(context->vfs().addFile(path, REAL_FILEW));
  EXPECT_EQ(expected, objectNameOf(file.get(), usvfs::hook_NtQueryObject));
}

TEST_F(USVFSLongPathTest, NtQueryObjectReturnsTheSameVirtualNameAcrossThreads)
{
  const auto root = openTrackedPath(NtOpenApi::NtOpenFile, nullptr,
                                    L"\\??\\" + dataDir(), FILE_DIRECTORY_FILE);
  ASSERT_TRUE(root);
  const auto expected = objectNameOf(root.get(), ::NtQueryObject) + L"\\virtual.ini";
  ASSERT_TRUE(vfs().addFile(dataDir() + L"\\virtual.ini", REAL_FILEW));
  const auto file = openTrackedPath(NtOpenApi::NtOpenFile, root.get(), L"virtual.ini",
                                    FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(file);
  constexpr int readers = 4;
  std::barrier start(readers);
  std::vector<std::jthread> workers;
  for (int index = 0; index < readers; ++index) {
    workers.emplace_back([&] {
      start.arrive_and_wait();
      for (int round = 0; round < 8; ++round) {
        EXPECT_EQ(expected, objectNameOf(file.get(), usvfs::hook_NtQueryObject));
      }
    });
  }
}

TEST_F(USVFSLongPathTest, NtQueryObjectReturnsCompleteNameBelowLongAncestor)
{
  auto parent = m_longDir;
  while (parent.size() <= 2048) {
    parent += L"\\" + std::wstring(200, L'x');
  }
  createDirectories(parent);
  const auto directory = openTrackedPath(NtOpenApi::NtOpenFile, nullptr,
                                         L"\\??\\" + parent, FILE_DIRECTORY_FILE);
  ASSERT_TRUE(directory);
  const auto parentName = objectNameOf(directory.get(), ::NtQueryObject);
  ASSERT_GT(parentName.size() * sizeof(WCHAR), 4096u);
  const auto path = parent + L"\\virtual.ini";
  ASSERT_TRUE(vfs().addFile(path, REAL_FILEW));
  const auto file = openTrackedPath(NtOpenApi::NtOpenFile, nullptr, L"\\??\\" + path,
                                    FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(file);
  EXPECT_EQ(parentName + L"\\virtual.ini",
            objectNameOf(file.get(), usvfs::hook_NtQueryObject));
}

TEST_F(USVFSLongPathTest, TracksVirtualNamesThroughChainedRelativeOpens)
{
  const auto directory = dataDir() + L"\\Virtual";
  const auto file      = directory + L"\\Plugin.ini";
  ASSERT_TRUE(vfs().addDirectory(directory, m_root));
  ASSERT_TRUE(vfs().addFile(file, longFile()));

  const ScopedProbe<closeParentDuringFileTypeQuery> probe(::GetFileType, "GetFileType");
  for (const auto api : {NtOpenApi::NtOpenFile, NtOpenApi::NtCreateFile}) {
    SCOPED_TRACE(api == NtOpenApi::NtOpenFile ? "NtOpenFile" : "NtCreateFile");
    const auto root =
        openTrackedPath(api, nullptr, L"\\??\\" + m_root, FILE_DIRECTORY_FILE);
    ASSERT_TRUE(root);
    auto data = openTrackedPath(api, root.get(), L"data", FILE_DIRECTORY_FILE);
    ASSERT_TRUE(data);
    const auto dataName = objectNameOf(data.get(), ::NtQueryObject);
    EXPECT_EQ(dataName, objectNameOf(data.get(), usvfs::hook_NtQueryObject));
    const auto absolute =
        openTrackedPath(api, nullptr, L"\\??\\" + file, FILE_NON_DIRECTORY_FILE);
    ASSERT_TRUE(absolute);
    const auto expected = dataName + L"\\Virtual\\Plugin.ini";
    EXPECT_EQ(expected, objectNameOf(absolute.get(), usvfs::hook_NtQueryObject));

    parentToClose = &data;
    ON_BLOCK_EXIT([] {
      parentToClose = nullptr;
    });
    const auto parent =
        openTrackedPath(api, data.get(), L"Virtual", FILE_DIRECTORY_FILE);
    ASSERT_TRUE(parent);
    ASSERT_FALSE(data);
    EXPECT_EQ(dataName + L"\\Virtual",
              objectNameOf(parent.get(), usvfs::hook_NtQueryObject));
    const auto relative = openTrackedPath(NtOpenApi::NtCreateFile, parent.get(),
                                          L"Plugin.ini", FILE_NON_DIRECTORY_FILE);
    ASSERT_TRUE(relative);
    EXPECT_EQ(expected, objectNameOf(relative.get(), usvfs::hook_NtQueryObject));
  }
}

TEST_F(USVFSLongPathTest, NtHooksPreserveRootRelativeObjectAttributes)
{
  const auto physical                 = dataDir() + L"\\physical.ini";
  const auto mapped                   = dataDir() + L"\\virtual.ini";
  constexpr std::string_view contents = "native";
  ASSERT_NO_FATAL_FAILURE(writeFile(physical, contents));
  ASSERT_TRUE(vfs().addFile(mapped, physical));
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(mapped.c_str()));

  constexpr ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  const HANDLE root =
      hooked_NtOpenFile(dataDir().c_str(), FILE_GENERIC_READ, share,
                        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_NE(INVALID_HANDLE_VALUE, root);
  ON_BLOCK_EXIT([&] {
    usvfs::hook_NtClose(root);
  });

  const DWORD expected = ::GetFileAttributesW(physical.c_str());
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, expected);
  for (const auto relative : {L"PHYSICAL.INI", L"VIRTUAL.INI"}) {
    SCOPED_TRACE(relative);
    usvfs::UnicodeString name(relative);
    const auto objectName   = static_cast<PUNICODE_STRING>(name);
    constexpr ULONG inherit = 0x02;  // OBJ_INHERIT
    constexpr ULONG flags   = OBJ_CASE_INSENSITIVE | inherit;
    OBJECT_ATTRIBUTES attributes{sizeof(attributes), root, objectName, flags};

    const auto checkOpen = [&](auto open) {
      HANDLE file = INVALID_HANDLE_VALUE;
      IO_STATUS_BLOCK status{};
      ASSERT_EQ(STATUS_SUCCESS, open(&file, &status));
      ON_BLOCK_EXIT([&] {
        usvfs::hook_NtClose(file);
      });
      DWORD handleFlags = 0;
      ASSERT_TRUE(::GetHandleInformation(file, &handleFlags));
      EXPECT_NE(0u, handleFlags & HANDLE_FLAG_INHERIT);
      EXPECT_EQ(contents.size(), ::GetFileSize(file, nullptr));
    };
    constexpr ULONG options = FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
    checkOpen([&](PHANDLE file, PIO_STATUS_BLOCK status) {
      return usvfs::hook_NtOpenFile(file, FILE_GENERIC_READ, &attributes, status, share,
                                    options);
    });
    checkOpen([&](PHANDLE file, PIO_STATUS_BLOCK status) {
      constexpr ULONG openDisposition = 1;
      return usvfs::hook_NtCreateFile(file, FILE_GENERIC_READ, &attributes, status,
                                      nullptr, FILE_ATTRIBUTE_NORMAL, share,
                                      openDisposition, options, nullptr, 0);
    });

    FILE_BASIC_INFORMATION basic{};
    ASSERT_EQ(STATUS_SUCCESS, usvfs::hook_NtQueryAttributesFile(&attributes, &basic));
    EXPECT_EQ(expected, basic.FileAttributes);
    FILE_NETWORK_OPEN_INFORMATION full{};
    ASSERT_EQ(STATUS_SUCCESS,
              usvfs::hook_NtQueryFullAttributesFile(&attributes, &full));
    EXPECT_EQ(expected, full.FileAttributes);
    EXPECT_EQ(static_cast<LONGLONG>(contents.size()), full.EndOfFile.QuadPart);

    constexpr auto fileStatInformation = static_cast<FILE_INFORMATION_CLASS>(68);
    FILE_STAT_INFORMATION stat{};
    IO_STATUS_BLOCK status{};
    ASSERT_EQ(STATUS_SUCCESS,
              usvfs::hook_NtQueryInformationByName(&attributes, &status, &stat,
                                                   sizeof(stat), fileStatInformation));
    EXPECT_EQ(expected, stat.FileAttributes);
    EXPECT_EQ(full.EndOfFile.QuadPart, stat.EndOfFile.QuadPart);
    EXPECT_EQ(root, attributes.RootDirectory);
    EXPECT_EQ(objectName, attributes.ObjectName);
    EXPECT_EQ(flags, attributes.Attributes);
    EXPECT_STREQ(relative, objectName->Buffer);
  }
}

TEST_F(USVFSLongPathTest, NtCreateFileHookOpensLongReroute)
{
  const std::wstring virtualFile = dataDir() + L"\\virtual.ini";
  tree().addFile(virtualFile, usvfs::RedirectionDataLocal(toUtf8(longFile())));
  usvfs::UnicodeString name(LR"(\??\)" + virtualFile);
  OBJECT_ATTRIBUTES attributes{sizeof(OBJECT_ATTRIBUTES), nullptr,
                               static_cast<PUNICODE_STRING>(name)};
  IO_STATUS_BLOCK status;
  HANDLE file = INVALID_HANDLE_VALUE;
  // the FILE_OPEN disposition of winternl.h, which this test does not include
  constexpr ULONG openDisposition = 0x00000001;

  ASSERT_EQ(STATUS_SUCCESS,
            usvfs::hook_NtCreateFile(
                &file, FILE_GENERIC_READ, &attributes, &status, nullptr,
                FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, openDisposition,
                FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0));
  usvfs::hook_NtClose(file);
}

TEST_F(USVFSLongPathTest, GetPrivateProfileStringHookFollowsLongReroute)
{
  const std::wstring virtualFile = dataDir() + L"\\virtual.ini";
  tree().addFile(virtualFile, usvfs::RedirectionDataLocal(toUtf8(longFile())));
  wchar_t value[16]{};

  usvfs::hook_GetPrivateProfileStringW(L"section", L"key", L"", value, 16,
                                       virtualFile.c_str());

  EXPECT_STREQ(L"value", value);
}

TEST_F(USVFSLongPathTest, CopyFileExHookFollowsLongReroute)
{
  const std::wstring virtualFile = dataDir() + L"\\virtual.ini";
  tree().addFile(virtualFile, usvfs::RedirectionDataLocal(toUtf8(longFile())));
  const std::wstring copy = dataDir() + L"\\copy.ini";

  ASSERT_TRUE(usvfs::hook_CopyFileExW(virtualFile.c_str(), copy.c_str(), nullptr,
                                      nullptr, nullptr, 0))
      << "last error=" << ::GetLastError();
  wchar_t value[16]{};
  ::GetPrivateProfileStringW(L"section", L"key", L"", value, 16, copy.c_str());
  EXPECT_STREQ(L"value", value);
}

TEST_F(USVFSLongPathTest, DeleteFileHookFollowsLongReroute)
{
  const std::wstring virtualFile = dataDir() + L"\\deleted.ini";
  tree().addFile(virtualFile, usvfs::RedirectionDataLocal(toUtf8(longFile())));

  ASSERT_TRUE(usvfs::hook_DeleteFileW(virtualFile.c_str()))
      << "last error=" << ::GetLastError();
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES,
            ::GetFileAttributesW(extendedLengthPath(longFile()).c_str()));
}

TEST_F(USVFSTestAuto, DeletedMappingFoldsCasePerUtf16CodeUnit)
{
  usvfsInitLogging();
  const auto root = test::path_of_test_temp(L"deleted_mapping_" +
                                            std::to_wstring(::GetCurrentProcessId()));
  ASSERT_TRUE(std::filesystem::create_directories(root));
  ON_BLOCK_EXIT([&] {
    removeTree(root.wstring());
  });

  const auto original         = root / L"ärger_\U00010428.ini";
  const auto alias            = root / L"ÄRGER_\U00010428.INI";
  const auto otherDeseretCase = root / L"ärger_\U00010400.ini";
  const auto source           = root / L"source.ini";
  const auto target           = root / L"target.ini";
  writeFile(source.wstring(), "replacement");
  writeFile(target.wstring(), "original");
  ASSERT_TRUE(usvfsVirtualLinkFile(target.c_str(), original.c_str(), 0));
  ASSERT_TRUE(usvfs::hook_DeleteFileW(original.c_str())) << ::GetLastError();
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(target.c_str()));

  ASSERT_TRUE(usvfs::hook_CopyFileExW(source.c_str(), otherDeseretCase.c_str(), nullptr,
                                      nullptr, nullptr, 0));
  EXPECT_NE(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(otherDeseretCase.c_str()));
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(target.c_str()));

  ASSERT_TRUE(usvfs::hook_CopyFileExW(source.c_str(), alias.c_str(), nullptr, nullptr,
                                      nullptr, 0));
  EXPECT_NE(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(target.c_str()));
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(alias.c_str()));
}

TEST_F(USVFSLongPathTest, LastFileDeletionRemovesFakeDirectoryAcrossCaseChanges)
{
  ASSERT_TRUE(
      vfs().addDirectory(dataDir(), m_root + L"\\", ush::VFS_FLAG_CREATETARGET));
  const auto source    = extendedLengthPath(longFile());
  const auto first     = dataDir() + L"\\generated\\first.ini";
  const auto second    = dataDir() + L"\\GENERATED\\second.ini";
  const auto directory = m_root + L"\\generated";
  for (const auto& file : {first, second}) {
    ASSERT_TRUE(usvfs::hook_CopyFileExW(source.c_str(), file.c_str(), nullptr, nullptr,
                                        nullptr, 0));
  }

  ASSERT_TRUE(usvfs::hook_DeleteFileW(first.c_str()));
  EXPECT_NE(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(directory.c_str()));
  ASSERT_TRUE(usvfs::hook_DeleteFileW(second.c_str()));
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(directory.c_str()));
}

TEST_F(USVFSLongPathTest, CreateDirectoryHookCreatesInLongCreateTarget)
{
  tree().addDirectory(dataDir(), usvfs::RedirectionDataLocal(toUtf8(m_longDir) + "\\"),
                      usvfs::shared::FLAG_CREATETARGET);

  ASSERT_TRUE(usvfs::hook_CreateDirectoryW((dataDir() + L"\\created").c_str(), nullptr))
      << "last error=" << ::GetLastError();
  const DWORD attributes =
      ::GetFileAttributesW(extendedLengthPath(m_longDir + L"\\created").c_str());
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, attributes);
  EXPECT_NE(0UL, attributes & FILE_ATTRIBUTE_DIRECTORY);
}

TEST_F(USVFSTestAuto, CannotCreateLinkToFileInNonexistantDirectory)
{
  ASSERT_EQ(FALSE, usvfsVirtualLinkFile(
                       REAL_FILEW, L"c:/this_directory_shouldnt_exist/np.exe", FALSE));
}

TEST_F(USVFSTestAuto, CanCreateMultipleLinks)
{
  static LPCWSTR outFile            = LR"(C:\np.exe)";
  static LPCWSTR outDir             = LR"(C:\logs)";
  static LPCWSTR outDirCanonizeTest = LR"(C:\.\not/../logs\.\a\.\b\.\c\..\.\..\.\..\)";
  ASSERT_EQ(TRUE, usvfsVirtualLinkFile(REAL_FILEW, outFile, 0));
  ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryStatic(REAL_DIRW, outDir, 0));

  // both file and dir exist and have the correct type
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(outFile));
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, usvfs::hook_GetFileAttributesW(outDir));
  ASSERT_EQ(0UL, usvfs::hook_GetFileAttributesW(outFile) & FILE_ATTRIBUTE_DIRECTORY);
  ASSERT_NE(0UL, usvfs::hook_GetFileAttributesW(outDir) & FILE_ATTRIBUTE_DIRECTORY);
  ASSERT_NE(0UL, usvfs::hook_GetFileAttributesW(outDirCanonizeTest) &
                     FILE_ATTRIBUTE_DIRECTORY);
}

TEST_F(USVFSTestAuto, FileLinkedThroughShortNamePathIsFoundThroughBothForms)
{
  const std::wstring shortDirectory = shortPathOf(ALIASED_DIRW);
  if (shortDirectory == ALIASED_DIRW) {
    GTEST_SKIP() << ALIASED_DIRW << " has no 8.3 alias";
  }
  const std::wstring shortFile = shortDirectory + L"\\" + ALIASED_DIR_FILE_NAMEW;

  ASSERT_EQ(TRUE, usvfsVirtualLinkFile(REAL_FILEW, shortFile.c_str(), 0));

  const DWORD attributes = ::GetFileAttributesW(REAL_FILEW);
  EXPECT_EQ(attributes, usvfs::hook_GetFileAttributesW(ALIASED_DIR_FILEW));
  EXPECT_EQ(attributes, usvfs::hook_GetFileAttributesW(shortFile.c_str()));
}

TEST_F(USVFSTestAuto, DirectoryLinkedThroughShortNamePathIsListedThroughBothForms)
{
  usvfsInitLogging();
  const std::wstring shortDirectory = shortPathOf(ALIASED_DIRW);
  if (shortDirectory == ALIASED_DIRW) {
    GTEST_SKIP() << ALIASED_DIRW << " has no 8.3 alias";
  }
  const std::filesystem::path source = test::path_of_test_temp(L"short_name_link");
  std::filesystem::remove_all(source);
  std::filesystem::create_directories(source);
  std::ofstream(source / L"linked.ini");
  constexpr LPCWSTR LINK_NAME = L"\\usvfs_short_name_link";

  ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryStatic(source.c_str(),
                                                  (shortDirectory + LINK_NAME).c_str(),
                                                  LINKFLAG_RECURSIVE));

  for (const std::wstring& directory : {std::wstring(ALIASED_DIRW), shortDirectory}) {
    SCOPED_TRACE(directory);
    HANDLE hdl = hooked_NtOpenFile((directory + LINK_NAME).c_str(), FILE_GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    ASSERT_NE(INVALID_HANDLE_VALUE, hdl);

    IO_STATUS_BLOCK status;
    char buffer[1024];
    usvfs::UnicodeString fileName(L"linked.ini");
    EXPECT_EQ(STATUS_SUCCESS, usvfs::hook_NtQueryDirectoryFile(
                                  hdl, nullptr, nullptr, nullptr, &status, buffer,
                                  sizeof(buffer), FileDirectoryInformation, TRUE,
                                  static_cast<PUNICODE_STRING>(fileName), TRUE));
    usvfs::hook_NtClose(hdl);
  }
}

int main(int argc, char** argv)
{
  using namespace test;

  auto dllPath = path_of_usvfs_lib(platform_dependant_executable("usvfs", "dll"));
  ScopedLoadLibrary loadDll(dllPath.c_str());
  if (!loadDll) {
    std::wcerr << L"failed to load usvfs dll: " << dllPath.c_str() << L", "
               << GetLastError() << std::endl;
    return 1;
  }

  // note: this makes the logger available only to functions statically linked to the
  // test binary, not those called in the dll
  auto logger = spdlog::stdout_logger_mt("usvfs");
  logger->set_level(spdlog::level::warn);
  spdlog::stdout_logger_mt("hooks")->set_level(spdlog::level::warn);
  HookLib::TrampolinePool::initialize();
  testing::InitGoogleTest(&argc, argv);
  int res = RUN_ALL_TESTS();

  return res;
}
