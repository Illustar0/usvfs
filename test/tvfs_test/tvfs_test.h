#pragma once

#include <array>
#include <iostream>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include <hooks/ntdll.h>
#include <shmlogger.h>
#include <unicodestring.h>
#include <usvfs.h>

// a real file on disc that has to exist
inline constexpr LPCWSTR REAL_FILEW = L"C:/windows/notepad.exe";
inline constexpr LPCWSTR REAL_DIRW  = L"C:/windows/Logs";

// a real directory with an 8.3 alias on most volumes; the tests that need an alias
// skip where it has none
inline constexpr LPCWSTR ALIASED_DIRW           = L"C:\\Program Files";
inline constexpr LPCWSTR ALIASED_DIR_FILE_NAMEW = L"usvfs_short_name.exe";
inline constexpr LPCWSTR ALIASED_DIR_FILEW = L"C:\\Program Files\\usvfs_short_name.exe";

// the 8.3 form of a real path, which is the path itself without aliases
inline std::wstring shortPathOf(LPCWSTR path)
{
  std::array<wchar_t, MAX_PATH> buffer{};
  const DWORD length =
      ::GetShortPathNameW(path, buffer.data(), static_cast<DWORD>(buffer.size()));
  return length > 0 && length < buffer.size() ? std::wstring(buffer.data(), length)
                                              : std::wstring(path);
}

inline auto defaultUsvfsParams(const char* instanceName = "usvfs_test")
{
  std::unique_ptr<usvfsParameters, decltype(&usvfsFreeParameters)> parameters{
      usvfsCreateParameters(), &usvfsFreeParameters};

  usvfsSetInstanceName(parameters.get(), instanceName);
  usvfsSetDebugMode(parameters.get(), true);
  usvfsSetLogLevel(parameters.get(), LogLevel::Debug);
  usvfsSetCrashDumpType(parameters.get(), CrashDumpsType::None);
  usvfsSetCrashDumpPath(parameters.get(), "");

  return std::move(parameters);
}

class USVFSTest : public testing::Test
{
public:
  void SetUp() override
  {
    SHMLogger::create("usvfs");
    m_hasLogger = true;
    // need to initialize logging in the context of the dll
    usvfsInitLogging();
  }

  void TearDown() override
  {
    if (m_hasLogger && SHMLogger::isInstantiated()) {
      std::array<char, 1024> buffer;
      while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
        std::cout << buffer.data() << std::endl;
      }
      SHMLogger::free();
    }
    m_hasLogger = false;
  }

private:
  bool m_hasLogger = false;
};

class USVFSTestAuto : public testing::Test
{
public:
  void SetUp() override
  {
    auto params = defaultUsvfsParams();
    ASSERT_TRUE(usvfsConnectVFS(params.get()));
    m_isConnected = true;
    SHMLogger::create("usvfs");
    m_hasLogger = true;
  }

  void TearDown() override
  {
    if (m_isConnected) {
      usvfsDisconnectVFS();
      m_isConnected = false;
    }
    if (m_hasLogger && SHMLogger::isInstantiated()) {
      std::array<char, 1024> buffer;
      while (SHMLogger::instance().tryGet(buffer.data(), buffer.size())) {
        std::cout << buffer.data() << std::endl;
      }
      SHMLogger::free();
    }
    m_hasLogger = false;
  }

private:
  bool m_isConnected = false;
  bool m_hasLogger   = false;
};

// small wrapper to call usvfs::hook_NtOpenFile with a path
//
// at some point in time, changes were made to USVFS such that calling a hooked
// function from a handle obtained from a non-hooked function would not work anymore,
// meaning that function such as CreateFileW that have no hook equivalent cannot
// be used to test hook functions
//
// this function is useful to simulate a CreateFileW by internally using the hook
// version of NtOpenFile
//
inline HANDLE hooked_NtOpenFile(LPCWSTR path, ACCESS_MASK accessMask, ULONG shareAccess,
                                ULONG openOptions)
{
  IO_STATUS_BLOCK statusBlock{};
  usvfs::UnicodeString objectName(std::wstring(LR"(\??\)") + path);
  OBJECT_ATTRIBUTES attributes{};
  attributes.Length     = sizeof(OBJECT_ATTRIBUTES);
  attributes.ObjectName = static_cast<PUNICODE_STRING>(objectName);

  HANDLE ret = INVALID_HANDLE_VALUE;
  if (usvfs::hook_NtOpenFile(&ret, accessMask, &attributes, &statusBlock, shareAccess,
                             openOptions) != STATUS_SUCCESS) {
    return INVALID_HANDLE_VALUE;
  }

  return ret;
}
