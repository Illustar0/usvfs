#include <dos_path.h>
#include <gtest/gtest.h>
#include <ntdll_declarations.h>
#include <test_helpers.h>
#include <winapi.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string_view>

namespace
{
using winapi::ex::wide::DirectoryId;
using winapi::ex::wide::queryDirectoryId;
using winapi::ex::wide::quickFindFiles;
using winapi::ex::wide::ReparseCycleGuard;
using winapi::ex::wide::scanDirectory;

class QuickFindFilesTest : public testing::Test
{
protected:
  static constexpr size_t headerSize = offsetof(FILE_FULL_DIR_INFORMATION, FileName);
  static constexpr size_t recordSize = headerSize + sizeof(WCHAR);
  FILE_FULL_DIR_INFORMATION records[2]{};
  size_t bytesReturned = recordSize;
  std::span<std::byte> callerBuffer;
  bool sentFirstPage = false;
  bool sentLastPage  = false;
  NTSTATUS endStatus = STATUS_NO_MORE_FILES;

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
                               FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING pattern,
                               BOOLEAN)
  {
    if (!active->callerBuffer.empty()) {
      EXPECT_EQ(active->callerBuffer.data(), buffer);
      EXPECT_EQ(active->callerBuffer.size(), length);
      if (active->sentFirstPage) {
        EXPECT_EQ(nullptr, pattern);
      } else {
        EXPECT_NE(nullptr, pattern);
        if (pattern) {
          EXPECT_EQ(L"*.esp", std::wstring_view(pattern->Buffer,
                                                pattern->Length / sizeof(WCHAR)));
        }
      }
    }
    if (active->sentLastPage) {
      return active->endStatus;
    }
    if (length < sizeof(active->records)) {
      ADD_FAILURE() << "Query buffer too small for test records";
      return STATUS_BUFFER_OVERFLOW;
    }
    if (active->sentFirstPage) {
      active->records[0]                = active->records[1];
      active->records[0].FileAttributes = FILE_ATTRIBUTE_HIDDEN;
    }
    active->sentLastPage  = active->callerBuffer.empty() || active->sentFirstPage;
    active->sentFirstPage = true;
    std::memcpy(buffer, active->records, sizeof(active->records));
    status->Information = active->bytesReturned;
    return STATUS_SUCCESS;
  }
};

TEST_F(QuickFindFilesTest, NullDirectorySkipsQuery)
{
  EXPECT_TRUE(quickFindFiles(nullptr, L"*").empty());
  EXPECT_FALSE(sentFirstPage);
}

TEST_F(QuickFindFilesTest, MissingDirectorySkipsQuery)
{
  const auto missing =
      std::filesystem::path(winapi::wide::getModuleFileName(nullptr)) / L"missing";
  EXPECT_TRUE(quickFindFiles(missing.c_str(), L"*").empty());
  EXPECT_FALSE(sentFirstPage);
}

TEST_F(QuickFindFilesTest, EmptySuccessEndsEnumeration)
{
  bytesReturned = 0;
  EXPECT_TRUE(quickFindFiles(L".", L"*").empty());
}

TEST_F(QuickFindFilesTest, OversizedByteCountEndsEnumeration)
{
  bytesReturned = std::numeric_limits<ULONG>::max();
  EXPECT_TRUE(quickFindFiles(L".", L"*").empty());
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

TEST_F(QuickFindFilesTest, ReusesCallerBufferAndBindsPatternOnlyOnFirstQuery)
{
  alignas(FILE_FULL_DIR_INFORMATION) std::byte buffer[sizeof(records)];
  callerBuffer     = buffer;
  const auto files = quickFindFiles(L".", L"*.esp", callerBuffer);
  ASSERT_EQ(2u, files.size());
  EXPECT_EQ(L"a", files[0].fileName);
  EXPECT_EQ(L"b", files[1].fileName);
  EXPECT_EQ(FILE_ATTRIBUTE_HIDDEN, files[1].attributes);
}

TEST_F(QuickFindFilesTest, RejectsShortAndMisalignedBuffersBeforeQuerying)
{
  alignas(FILE_FULL_DIR_INFORMATION)
      std::byte buffer[sizeof(FILE_FULL_DIR_INFORMATION) + 1];
  EXPECT_TRUE(
      quickFindFiles(L".", L"*",
                     std::span(buffer).first(sizeof(FILE_FULL_DIR_INFORMATION) - 1))
          .empty());
  EXPECT_TRUE(quickFindFiles(L".", L"*", std::span(buffer).subspan(1)).empty());
  EXPECT_FALSE(sentFirstPage);
}

TEST_F(QuickFindFilesTest, StopsBeforeMisalignedNextRecord)
{
  records[0].NextEntryOffset = recordSize;
  bytesReturned              = sizeof(records);
  const auto files           = quickFindFiles(L".", L"*");
  ASSERT_EQ(1u, files.size());
  EXPECT_EQ(L"a", files.front().fileName);
}

class DirectoryScanTest : public QuickFindFilesTest
{
protected:
  test::TemporaryDirectory directory{L"usvfs_scan_"};
  alignas(FILE_FULL_DIR_INFORMATION) std::byte buffer[sizeof(records)];
};

TEST_F(DirectoryScanTest, ReportsInvalidBufferBeforeQuerying)
{
  const auto shortBuffer = std::span(buffer).first(sizeof(records[0]) - 1);

  const auto result = scanDirectory(directory.root.c_str(), L"*", shortBuffer);

  EXPECT_EQ(ERROR_INVALID_PARAMETER, result.error);
  EXPECT_TRUE(result.entries.empty());
  EXPECT_FALSE(sentFirstPage);
}

TEST_F(DirectoryScanTest, NoMatchingFilesIsAnEmptySuccess)
{
  sentLastPage = true;
  endStatus    = STATUS_NO_SUCH_FILE;

  const auto result = scanDirectory(directory.root.c_str(), L"*",
                                    std::span(buffer).first(sizeof(records[0])));

  EXPECT_EQ(ERROR_SUCCESS, result.error);
  EXPECT_TRUE(result.entries.empty());
}

TEST_F(DirectoryScanTest, ReportsQueryFailureAfterValidPage)
{
  endStatus = STATUS_OBJECT_PATH_NOT_FOUND;

  const auto result = scanDirectory(directory.root.c_str(), L"*", buffer);

  EXPECT_EQ(ERROR_PATH_NOT_FOUND, result.error);
  ASSERT_EQ(1u, result.entries.size());
  EXPECT_EQ(L"a", result.entries.front().fileName);
}

struct DirectoryRecordCase
{
  const char* name;
  ULONG nameBytes;
  ULONG nextOffset;
  size_t returned;
  DWORD error;
  size_t entryCount;
};

class DirectoryRecordTest : public DirectoryScanTest,
                            public testing::WithParamInterface<DirectoryRecordCase>
{};

TEST_P(DirectoryRecordTest, ReportsInvalidDataAndKeepsValidPrefix)
{
  const auto& record         = GetParam();
  records[0].FileNameLength  = record.nameBytes;
  records[0].NextEntryOffset = record.nextOffset;
  bytesReturned              = record.returned;

  const auto result = scanDirectory(directory.root.c_str(), L"*", buffer);

  EXPECT_EQ(record.error, result.error);
  EXPECT_EQ(record.entryCount, result.entries.size());
}

constexpr ULONG headerBytes = offsetof(FILE_FULL_DIR_INFORMATION, FileName);
constexpr ULONG stride      = sizeof(FILE_FULL_DIR_INFORMATION);
constexpr ULONG nameBytes   = sizeof(WCHAR);
constexpr ULONG pageBytes   = stride + headerBytes + nameBytes;
constexpr DirectoryRecordCase directoryRecords[] = {
    {"ZeroBytes", nameBytes, 0, 0, ERROR_INVALID_DATA, 0},
    {"OversizedPage", nameBytes, 0, 2 * stride + 1, ERROR_INVALID_DATA, 0},
    {"TruncatedHeader", nameBytes, 0, headerBytes - 1, ERROR_INVALID_DATA, 0},
    {"OddNameLength", nameBytes - 1, 0, headerBytes + nameBytes, ERROR_INVALID_DATA, 0},
    {"TruncatedName", nameBytes, stride, pageBytes - 1, ERROR_INVALID_DATA, 1},
    {"ExactName", nameBytes, stride, pageBytes, ERROR_SUCCESS, 2},
    {"Overlapping", stride - headerBytes + nameBytes, stride, pageBytes,
     ERROR_INVALID_DATA, 0},
    {"ExactOffset", stride - headerBytes, stride, pageBytes, ERROR_SUCCESS, 2},
    {"Misaligned", nameBytes, headerBytes + nameBytes, pageBytes, ERROR_INVALID_DATA,
     1},
    {"BeyondEnd", nameBytes, stride, stride - 1, ERROR_INVALID_DATA, 1},
    {"MissingNextRecord", nameBytes, stride, stride, ERROR_INVALID_DATA, 1}};

INSTANTIATE_TEST_SUITE_P(Scan, DirectoryRecordTest, testing::ValuesIn(directoryRecords),
                         [](const testing::TestParamInfo<DirectoryRecordCase>& info) {
                           return info.param.name;
                         });

TEST(DirectoryIdTest, IncludesVolumeAndHighFileIdBytes)
{
  DirectoryId original{};
  auto other         = original;
  other.volumeSerial = uint64_t{1} << 48;
  EXPECT_NE(original, other);
  other               = original;
  other.fileId.back() = 1;
  EXPECT_NE(original, other);
}

TEST(ReparseCycleGuardTest, DefersIdentityQueriesUntilAReparsePoint)
{
  ReparseCycleGuard guard;
  ASSERT_TRUE(guard.enterRoot(L"?:\\missing"));
  ASSERT_TRUE(guard.tryEnterChild(L"?:\\missing\\child", FILE_ATTRIBUTE_DIRECTORY));
  EXPECT_FALSE(guard.tryEnterChild(
      L"?:\\missing\\child", FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
  guard.leave();
}

TEST(TemporaryDirectoryTest, ClearRemovesOnlyItsOwnLongTreeWithSamePrefix)
{
  test::TemporaryDirectory sibling{L"usvfs_cleanup_"};
  test::TemporaryDirectory directory{L"usvfs_cleanup_"};
  ASSERT_NE(sibling.root, directory.root);
  const auto marker = sibling.root / L"keep.txt";
  ASSERT_TRUE(std::ofstream(marker).good());
  directory.createJunction(directory.root / L"link", sibling.root);

  const auto root = usvfs::shared::DosPath::fromFullPath(directory.root.native());
  ASSERT_TRUE(root);
  const auto deep = test::path(root->verbatimWin32Path()) / std::wstring(150, L'a') /
                    std::wstring(140, L'b');
  ASSERT_TRUE(std::filesystem::create_directories(deep));
  const auto file = deep / L"entry.";
  ASSERT_TRUE(std::ofstream(file).good());
  ASSERT_TRUE(std::filesystem::exists(file));

  directory.clear();

  EXPECT_FALSE(std::filesystem::exists(directory.root));
  EXPECT_TRUE(std::filesystem::exists(marker));
}

class RecursiveDeleteJunctionTest : public testing::Test
{
protected:
  test::TemporaryDirectory targetDir{L"usvfs_target_"};
  test::TemporaryDirectory treeDir{L"usvfs_tree_"};

  void TearDown() override
  {
    treeDir.clear();
    targetDir.clear();
  }
};

TEST_F(RecursiveDeleteJunctionTest,
       RecursiveDeleteUnlinksChildJunctionWithoutDeletingTargetContents)
{
  const auto keptFile = targetDir.root / L"keep.txt";
  const auto ownFile  = treeDir.root / L"local.txt";
  ASSERT_TRUE((std::ofstream(keptFile) << "keep").good());
  ASSERT_TRUE((std::ofstream(ownFile) << "remove").good());
  treeDir.createJunction(treeDir.root / L"link", targetDir.root);

  test::recursive_delete_files(treeDir.root);

  EXPECT_FALSE(std::filesystem::exists(treeDir.root));
  EXPECT_TRUE(std::filesystem::exists(keptFile));
}

TEST_F(RecursiveDeleteJunctionTest, RecursiveDeleteOnDirectJunctionUnlinksOnlyLink)
{
  const auto keptFile = targetDir.root / L"keep.txt";
  const auto link     = treeDir.root / L"link";
  ASSERT_TRUE((std::ofstream(keptFile) << "keep").good());
  treeDir.createJunction(link, targetDir.root);

  test::recursive_delete_files(link);

  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(link.c_str()));
  EXPECT_TRUE(std::filesystem::exists(treeDir.root));
  EXPECT_TRUE(std::filesystem::exists(keptFile));
}

TEST(TestHelpersTest, ReadSmallFileThrowsOnReadErrorInsteadOfReturningTruncatedContent)
{
  test::TemporaryDirectory directory{L"usvfs_read_"};
  const auto file                    = directory.root / L"locked.bin";
  constexpr std::string_view payload = "locked payload";
  ASSERT_TRUE((std::ofstream(file, std::ios::binary) << payload).good());
  const HANDLE rawHandle =
      ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, rawHandle);
  const std::unique_ptr<void, decltype(&::CloseHandle)> lockHandle(rawHandle,
                                                                   &::CloseHandle);
  ASSERT_NE(FALSE,
            ::LockFile(lockHandle.get(), 0, 0, static_cast<DWORD>(payload.size()), 0));

  EXPECT_THROW(test::read_small_file(file), test::WinFuncFailed);

  ::UnlockFile(lockHandle.get(), 0, 0, static_cast<DWORD>(payload.size()), 0);
}

class JunctionScanTest : public testing::Test
{
protected:
  test::TemporaryDirectory directory{L"usvfs_scan_"};
  const test::path& root  = directory.root;
  const test::path target = root / L"target_dir";
  const test::path sub    = root / L"sub";

  void SetUp() override
  {
    ASSERT_TRUE(std::filesystem::create_directory(target));
    ASSERT_TRUE(std::filesystem::create_directory(sub));
  }

  void TearDown() override { directory.clear(); }
};

TEST_F(JunctionScanTest, TraversesJunctionToSiblingAndFindsFile)
{
  const auto link = root / L"link";
  ASSERT_TRUE(std::ofstream(target / L"hello.txt").good());
  directory.createJunction(link, target);
  const auto targetId = queryDirectoryId(target.c_str());
  ASSERT_TRUE(targetId);
  EXPECT_EQ(targetId, queryDirectoryId(link.c_str()));
  ReparseCycleGuard guard;
  ASSERT_TRUE(guard.enterRoot(root.c_str()));
  ASSERT_TRUE(guard.tryEnterChild(target.c_str(), FILE_ATTRIBUTE_DIRECTORY));
  guard.leave();
  const auto entries = quickFindFiles(root.c_str(), L"link");
  ASSERT_EQ(1u, entries.size());
  ASSERT_NE(0u, entries.front().attributes & FILE_ATTRIBUTE_REPARSE_POINT);
  ASSERT_TRUE(guard.tryEnterChild(link.c_str(), entries.front().attributes));
  const auto files = quickFindFiles(link.c_str(), L"*.txt");
  ASSERT_EQ(1u, files.size());
  EXPECT_EQ(L"hello.txt", files.front().fileName);
  guard.leave();
}

TEST_F(JunctionScanTest, RejectsJunctionsBackToRootAndOrdinaryAncestor)
{
  const auto loop = sub / L"loop";
  const auto self = sub / L"self";
  directory.createJunction(loop, root);
  directory.createJunction(self, sub);
  const auto rootId = queryDirectoryId(root.c_str());
  const auto subId  = queryDirectoryId(sub.c_str());
  ASSERT_TRUE(rootId);
  ASSERT_TRUE(subId);
  ASSERT_NE(rootId, subId);
  ASSERT_EQ(rootId, queryDirectoryId(loop.c_str()));
  ASSERT_EQ(subId, queryDirectoryId(self.c_str()));
  ReparseCycleGuard guard;
  ASSERT_TRUE(guard.enterRoot(root.c_str()));
  ASSERT_TRUE(guard.tryEnterChild(sub.c_str(), FILE_ATTRIBUTE_DIRECTORY));
  for (const auto& child : {loop, self}) {
    const DWORD attributes = ::GetFileAttributesW(child.c_str());
    ASSERT_NE(INVALID_FILE_ATTRIBUTES, attributes);
    ASSERT_NE(0u, attributes & FILE_ATTRIBUTE_REPARSE_POINT);
    EXPECT_FALSE(guard.tryEnterChild(child.c_str(), attributes));
  }
  guard.leave();
}
}  // namespace
