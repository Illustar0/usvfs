#include <gtest/gtest.h>
#include <ntdll_declarations.h>
#include <winapi.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>

namespace
{
using winapi::ex::wide::quickFindFiles;

class QuickFindFilesTest : public testing::Test
{
protected:
  static constexpr size_t headerSize = offsetof(FILE_FULL_DIR_INFORMATION, FileName);
  static constexpr size_t recordSize = headerSize + sizeof(WCHAR);
  FILE_FULL_DIR_INFORMATION records[2]{};
  size_t bytesReturned = recordSize;
  int queryCount       = 0;

  QuickFindFilesTest()
  {
    records[0].FileNameLength = sizeof(WCHAR);
    records[0].FileName[0]    = L'a';
    records[1].FileNameLength = sizeof(WCHAR);
    records[1].FileName[0]    = L'b';
    active                    = this;
    NtQueryDirectoryFile      = query;
  }

  ~QuickFindFilesTest() override
  {
    NtQueryDirectoryFile = original;
    active               = nullptr;
  }

private:
  const NtQueryDirectoryFile_type original = NtQueryDirectoryFile;
  static inline QuickFindFilesTest* active = nullptr;

  static NTSTATUS WINAPI query(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
                               PIO_STATUS_BLOCK status, PVOID buffer, ULONG length,
                               FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING,
                               BOOLEAN)
  {
    if (++active->queryCount > 1) {
      return STATUS_NO_MORE_FILES;
    }
    if (length < sizeof(active->records)) {
      ADD_FAILURE() << "Query buffer too small for test records";
      return STATUS_BUFFER_OVERFLOW;
    }
    std::memcpy(buffer, active->records, sizeof(active->records));
    status->Information = active->bytesReturned;
    return STATUS_SUCCESS;
  }
};

TEST_F(QuickFindFilesTest, NullDirectorySkipsQuery)
{
  EXPECT_TRUE(quickFindFiles(nullptr, L"*").empty());
  EXPECT_EQ(0, queryCount);
}

TEST_F(QuickFindFilesTest, MissingDirectorySkipsQuery)
{
  const auto missing =
      std::filesystem::path(winapi::wide::getModuleFileName(nullptr)) / L"missing";
  EXPECT_TRUE(quickFindFiles(missing.c_str(), L"*").empty());
  EXPECT_EQ(0, queryCount);
}

TEST_F(QuickFindFilesTest, EmptySuccessEndsEnumeration)
{
  bytesReturned = 0;
  EXPECT_TRUE(quickFindFiles(L".", L"*").empty());
  EXPECT_EQ(1, queryCount);
}

TEST_F(QuickFindFilesTest, OversizedByteCountEndsEnumeration)
{
  bytesReturned = std::numeric_limits<ULONG>::max();
  EXPECT_TRUE(quickFindFiles(L".", L"*").empty());
  EXPECT_EQ(1, queryCount);
}

TEST_F(QuickFindFilesTest, IgnoresTruncatedHeader)
{
  bytesReturned = headerSize - 1;
  EXPECT_TRUE(quickFindFiles(L".", L"*").empty());
}

TEST_F(QuickFindFilesTest, IgnoresTruncatedNameAfterValidRecord)
{
  records[0].NextEntryOffset = sizeof(records[0]);
  bytesReturned              = sizeof(records[0]) + recordSize - 1;
  const auto files           = quickFindFiles(L".", L"*");
  ASSERT_EQ(1u, files.size());
  EXPECT_EQ(L"a", files[0].fileName);
}

TEST_F(QuickFindFilesTest, StopsAtNextOffsetBeyondReturnedBytes)
{
  records[0].NextEntryOffset = sizeof(records[0]);
  const auto files           = quickFindFiles(L".", L"*");
  ASSERT_EQ(1u, files.size());
  EXPECT_EQ(L"a", files[0].fileName);
  EXPECT_EQ(1, queryCount);
}

TEST_F(QuickFindFilesTest, AcceptsFinalNameEndingAtReturnedByteCount)
{
  records[0].NextEntryOffset = sizeof(records[0]);
  bytesReturned              = sizeof(records[0]) + recordSize;
  const auto files           = quickFindFiles(L".", L"*");
  ASSERT_EQ(2u, files.size());
  EXPECT_EQ(L"a", files[0].fileName);
  EXPECT_EQ(L"b", files[1].fileName);
}

TEST(QuickFindFiles, FindsRunningExecutableInRealDirectory)
{
  const std::filesystem::path executable(winapi::wide::getModuleFileName(nullptr));
  const auto files = quickFindFiles(executable.parent_path().c_str(), L"*");
  const auto found = std::find_if(files.begin(), files.end(), [&](const auto& file) {
    return file.fileName == executable.filename().native();
  });
  ASSERT_NE(files.end(), found);
  EXPECT_EQ(0u, found->attributes & FILE_ATTRIBUTE_DIRECTORY);
}
}  // namespace
