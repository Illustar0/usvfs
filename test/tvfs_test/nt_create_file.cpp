// Userspace Virtual Filesystem
//
// Copyright (C) 2015 Sebastian Herbord. All rights reserved.
//
// This file is part of usvfs.
//
// usvfs is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// usvfs is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with usvfs. If not, see <http://www.gnu.org/licenses/>.

#include "tvfs_test.h"
#include <aclapi.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <hookcontext.h>
#include <hooks/kernel32.h>
#include <test_helpers.h>
#include <unicodestring.h>
#include <usvfsparametersprivate.h>
#include <vector>

namespace
{
class NtCreateFileTest : public USVFSTest
{
protected:
  test::TemporaryDirectory temporary{L"usvfs_create_"};
  const test::path data = temporary.root / L"data";
  const test::path mod  = temporary.root / L"mod";
  std::unique_ptr<usvfs::HookContext> context;
  std::unique_ptr<void, decltype(&usvfs::hook_NtClose)> opened{nullptr,
                                                               usvfs::hook_NtClose};

  void SetUp() override
  {
    USVFSTest::SetUp();
    auto params = defaultUsvfsParams();
    context.reset(usvfsCreateHookContext(*params, ::GetModuleHandle(nullptr)));
    ASSERT_TRUE(context);
    ASSERT_TRUE(std::filesystem::create_directory(data));
    ASSERT_TRUE(std::filesystem::create_directory(mod));
  }

  void TearDown() override
  {
    opened.reset();
    context.reset();
    USVFSTest::TearDown();
    temporary.clear();
  }

  static constexpr ULONG fileOpen        = 1;
  static constexpr ULONG fileCreate      = 2;
  static constexpr ULONG fileOpenIf      = 3;
  static constexpr ULONG fileOverwriteIf = 5;

  NTSTATUS open(const std::wstring& ntPath, ULONG disposition = fileOpen,
                ULONG type = FILE_NON_DIRECTORY_FILE)
  {
    opened.reset();
    usvfs::UnicodeString name(ntPath);
    OBJECT_ATTRIBUTES attributes{sizeof(attributes), nullptr,
                                 static_cast<PUNICODE_STRING>(name),
                                 OBJ_CASE_INSENSITIVE};
    IO_STATUS_BLOCK status{};
    HANDLE handle        = nullptr;
    const bool canCreate = disposition == fileOpenIf || disposition == fileCreate ||
                           disposition == fileOverwriteIf;
    const ACCESS_MASK access =
        canCreate ? FILE_GENERIC_READ | FILE_GENERIC_WRITE : FILE_GENERIC_READ;
    const auto result = usvfs::hook_NtCreateFile(
        &handle, access, &attributes, &status, nullptr, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition,
        type | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
    if (result >= 0) {
      opened.reset(handle);
    }
    return result;
  }

  void expectContents(std::string_view expected)
  {
    ASSERT_TRUE(opened);
    char buffer[64]{};
    DWORD read = 0;
    ASSERT_TRUE(::ReadFile(opened.get(), buffer, sizeof(buffer), &read, nullptr));
    EXPECT_EQ(expected, std::string_view(buffer, read));
  }

  void expectDirectory(const test::path& path,
                       const std::vector<std::wstring>& expected)
  {
    ASSERT_EQ(STATUS_SUCCESS,
              open(LR"(\??\)" + path.native(), fileOpen, FILE_DIRECTORY_FILE));
    std::vector<std::wstring> names;
    alignas(FILE_DIRECTORY_INFORMATION) std::byte buffer[1024];
    IO_STATUS_BLOCK status{};
    for (;;) {
      const auto result = usvfs::hook_NtQueryDirectoryFile(
          opened.get(), nullptr, nullptr, nullptr, &status, buffer, sizeof(buffer),
          FileDirectoryInformation, TRUE, nullptr, FALSE);
      if (result == STATUS_NO_MORE_FILES) {
        break;
      }
      ASSERT_EQ(STATUS_SUCCESS, result);
      const auto* record = reinterpret_cast<const FILE_DIRECTORY_INFORMATION*>(buffer);
      std::wstring name(record->FileName, record->FileNameLength / sizeof(WCHAR));
      if (name != L"." && name != L"..") {
        names.push_back(std::move(name));
      }
    }
    std::ranges::sort(names);
    EXPECT_EQ(expected, names);
  }
};

TEST_F(NtCreateFileTest, NullQueryAttributesFailAndPreserveLastError)
{
  const auto expectFailure = [](auto query) {
    ::SetLastError(ERROR_MORE_DATA);
    const auto result = query();
    const DWORD error = ::GetLastError();
    EXPECT_LT(result, 0);
    EXPECT_EQ(ERROR_MORE_DATA, error);
  };

  FILE_BASIC_INFORMATION basic{};
  expectFailure([&] {
    return usvfs::hook_NtQueryAttributesFile(nullptr, &basic);
  });
  FILE_NETWORK_OPEN_INFORMATION full{};
  expectFailure([&] {
    return usvfs::hook_NtQueryFullAttributesFile(nullptr, &full);
  });
  IO_STATUS_BLOCK status{};
  FILE_STAT_INFORMATION stat{};
  constexpr auto fileStatInformation = static_cast<FILE_INFORMATION_CLASS>(68);
  expectFailure([&] {
    return usvfs::hook_NtQueryInformationByName(nullptr, &status, &stat, sizeof(stat),
                                                fileStatInformation);
  });
}

TEST_F(NtCreateFileTest, ReadsUnmappedPhysicalFile)
{
  const auto path = data / L"physical.ini";
  ASSERT_TRUE((std::ofstream(path) << "physical").good());
  ASSERT_EQ(STATUS_SUCCESS, open(LR"(\??\)" + path.native()));
  expectContents("physical");
}

TEST_F(NtCreateFileTest, OpenExistingRejectsMissingFile)
{
  const auto path = data / L"missing.ini";
  EXPECT_LT(open(LR"(\??\)" + path.native()), 0);
  EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(NtCreateFileTest, DriveAndLocalAdministrativeShareReadTheMappedFile)
{
  const auto mapped = (data / L"virtual.ini").wstring();
  const auto target = mod / L"plugin.ini";
  ASSERT_TRUE((std::ofstream(target) << "mapped").good());
  ASSERT_TRUE(context->vfs().addFile(mapped, target.native()));
  const auto unc =
      LR"(\??\UNC\LOCALHOST\)" + std::wstring{mapped[0], L'$'} + mapped.substr(2);
  for (const auto& path : {LR"(\??\)" + mapped, unc}) {
    SCOPED_TRACE(path);
    ASSERT_EQ(STATUS_SUCCESS, open(path));
    expectContents("mapped");
  }
}

TEST_F(NtCreateFileTest, NameQueriesReportTheDeviceRelativeUncPath)
{
  const auto target = mod / L"plugin.ini";
  ASSERT_TRUE(std::ofstream(target).good());
  ASSERT_TRUE(
      context->vfs().addFile(LR"(\\server\share\dir\virtual.ini)", target.native()));
  ASSERT_EQ(STATUS_SUCCESS, open(LR"(\??\UNC\server\share\dir\virtual.ini)"));
  ASSERT_TRUE(opened);

  constexpr std::wstring_view expected = LR"(\server\share\dir\virtual.ini)";
  constexpr auto nameBytes             = expected.size() * sizeof(WCHAR);
  constexpr auto headerSize            = offsetof(FILE_NAME_INFORMATION, FileName);
  for (const auto infoClass : {FileNameInformation, FileNormalizedNameInformation}) {
    SCOPED_TRACE(infoClass);
    alignas(FILE_NAME_INFORMATION) std::byte buffer[1024]{};
    IO_STATUS_BLOCK status{};
    const auto result = usvfs::hook_NtQueryInformationFile(
        opened.get(), &status, buffer, sizeof(buffer), infoClass);
    ASSERT_EQ(STATUS_SUCCESS, result);
    EXPECT_EQ(STATUS_SUCCESS, status.Status);
    EXPECT_EQ(headerSize + nameBytes, status.Information);
    const auto* info = reinterpret_cast<const FILE_NAME_INFORMATION*>(buffer);
    ASSERT_LE(info->FileNameLength, sizeof(buffer) - headerSize);
    EXPECT_EQ(nameBytes, info->FileNameLength);
    EXPECT_EQ(expected,
              std::wstring_view(info->FileName, info->FileNameLength / sizeof(WCHAR)));
  }
}

struct NameQueryCase
{
  FILE_INFORMATION_CLASS infoClass;
  const wchar_t* physicalName;
  const wchar_t* virtualName;
  const char* boundary;
  ULONG header;
  bool includeName;
  int adjustment;

  ULONG length(ULONG nameBytes) const
  {
    return header + (includeName ? nameBytes : 0) + adjustment;
  }
};

class VirtualNameQueryTest : public NtCreateFileTest,
                             public testing::WithParamInterface<NameQueryCase>
{
protected:
  using Buffer = std::array<std::byte, 1024>;

  void useTargetMetadata(Buffer& expected, ULONG length)
  {
    if (GetParam().infoClass != FileAllInformation ||
        length < sizeof(FILE_ALL_INFORMATION)) {
      return;
    }
    alignas(FILE_ALL_INFORMATION) Buffer target;
    target.fill(std::byte{0xcc});
    IO_STATUS_BLOCK status{};
    const auto result =
        ::NtQueryInformationFile(opened.get(), &status, target.data(),
                                 static_cast<ULONG>(target.size()), FileAllInformation);
    ASSERT_EQ(STATUS_SUCCESS, result);
    const auto* all = reinterpret_cast<const FILE_ALL_INFORMATION*>(target.data());
    ASSERT_EQ(6, all->StandardInformation.EndOfFile.QuadPart);
    std::copy_n(target.begin(), offsetof(FILE_ALL_INFORMATION, NameInformation),
                expected.begin());
  }
};

TEST_P(VirtualNameQueryTest, MatchesNativeNameAndPreservesTargetMetadata)
{
  const auto& query = GetParam();
  const auto mapped = data / query.virtualName;
  const auto target = mod / query.physicalName;
  ASSERT_TRUE((std::ofstream(mapped) << "reference").good());
  ASSERT_TRUE((std::ofstream(target) << "mapped").good());
  ASSERT_EQ(STATUS_SUCCESS, open(LR"(\??\)" + mapped.native()));
  auto reference = std::move(opened);
  ASSERT_TRUE(reference);
  ASSERT_TRUE(context->vfs().addFile(mapped.native(), target.native()));
  ASSERT_EQ(STATUS_SUCCESS, open(LR"(\??\)" + mapped.native()));
  ASSERT_TRUE(opened);

  const auto relative = L"\\" + mapped.relative_path().wstring();
  const auto length = query.length(static_cast<ULONG>(relative.size() * sizeof(WCHAR)));
  alignas(FILE_ALL_INFORMATION) Buffer expected, actual;
  ASSERT_LT(length, expected.size());
  expected.fill(std::byte{0xcc});
  actual.fill(std::byte{0xcc});
  IO_STATUS_BLOCK nativeStatus{STATUS_UNEXPECTED_IO_ERROR, 123};
  IO_STATUS_BLOCK status  = nativeStatus;
  const auto nativeResult = ::NtQueryInformationFile(
      reference.get(), &nativeStatus, expected.data(), length, query.infoClass);
  ASSERT_NO_FATAL_FAILURE(useTargetMetadata(expected, length));

  const auto result = usvfs::hook_NtQueryInformationFile(
      opened.get(), &status, actual.data(), length, query.infoClass);

  EXPECT_EQ(nativeResult, result);
  EXPECT_EQ(nativeStatus.Status, status.Status);
  EXPECT_EQ(nativeStatus.Information, status.Information);
  const auto mismatch = std::ranges::mismatch(expected, actual);
  EXPECT_EQ(expected.end(), mismatch.in1)
      << "First differing byte at offset " << mismatch.in1 - expected.begin();
}

auto nameQueryCases(FILE_INFORMATION_CLASS infoClass, const wchar_t* physicalName,
                    const wchar_t* virtualName)
{
  const ULONG header = infoClass == FileAllInformation
                           ? offsetof(FILE_ALL_INFORMATION, NameInformation.FileName)
                           : offsetof(FILE_NAME_INFORMATION, FileName);

  const auto fromHeader = [=](const char* boundary, int bytes) {
    return NameQueryCase{infoClass, physicalName, virtualName, boundary,
                         header,    false,        bytes};
  };
  const auto fromRequired = [=](const char* boundary, int bytes) {
    return NameQueryCase{infoClass, physicalName, virtualName, boundary,
                         header,    true,         bytes};
  };
  return testing::Values(fromHeader("BelowHeader", -1), fromHeader("ZeroNameBytes", 0),
                         fromHeader("OneNameByte", 1), fromHeader("ThreeNameBytes", 3),
                         fromHeader("FourNameBytes", 4), fromHeader("FiveNameBytes", 5),
                         fromRequired("OneByteShort", -1), fromRequired("ExactFit", 0),
                         fromRequired("ExtraSpace", 32));
}

std::string nameQueryBoundary(const testing::TestParamInfo<NameQueryCase>& info)
{
  return info.param.boundary;
}

constexpr auto shortName = L"a.ini";
constexpr auto longName  = L"a-much-longer-virtual-or-physical-file-name.ini";
INSTANTIATE_TEST_SUITE_P(ShortPhysicalToLongVirtualName, VirtualNameQueryTest,
                         nameQueryCases(FileNameInformation, shortName, longName),
                         nameQueryBoundary);
INSTANTIATE_TEST_SUITE_P(ShortPhysicalToLongVirtualNormalized, VirtualNameQueryTest,
                         nameQueryCases(FileNormalizedNameInformation, shortName,
                                        longName),
                         nameQueryBoundary);
INSTANTIATE_TEST_SUITE_P(ShortPhysicalToLongVirtualAll, VirtualNameQueryTest,
                         nameQueryCases(FileAllInformation, shortName, longName),
                         nameQueryBoundary);
INSTANTIATE_TEST_SUITE_P(LongPhysicalToShortVirtualName, VirtualNameQueryTest,
                         nameQueryCases(FileNameInformation, longName, shortName),
                         nameQueryBoundary);
INSTANTIATE_TEST_SUITE_P(LongPhysicalToShortVirtualNormalized, VirtualNameQueryTest,
                         nameQueryCases(FileNormalizedNameInformation, longName,
                                        shortName),
                         nameQueryBoundary);
INSTANTIATE_TEST_SUITE_P(LongPhysicalToShortVirtualAll, VirtualNameQueryTest,
                         nameQueryCases(FileAllInformation, longName, shortName),
                         nameQueryBoundary);

TEST_F(NtCreateFileTest, RetryWithReportedNameLengthFitsTheVirtualPathExactly)
{
  const auto target = mod / L"a.ini";
  const auto mapped = data / L"a-much-longer-virtual-file-name.ini";
  ASSERT_TRUE(std::ofstream(target).good());
  ASSERT_TRUE(context->vfs().addFile(mapped.native(), target.native()));
  ASSERT_EQ(STATUS_SUCCESS, open(LR"(\??\)" + mapped.native()));
  ASSERT_TRUE(opened);
  const auto expected   = L"\\" + mapped.relative_path().wstring();
  constexpr auto header = offsetof(FILE_NAME_INFORMATION, FileName);
  FILE_NAME_INFORMATION first{};
  IO_STATUS_BLOCK status{};
  ASSERT_EQ(STATUS_BUFFER_OVERFLOW,
            usvfs::hook_NtQueryInformationFile(opened.get(), &status, &first,
                                               sizeof(first), FileNameInformation));
  ASSERT_EQ(expected.size() * sizeof(WCHAR), first.FileNameLength);
  std::vector<std::byte> buffer(header + first.FileNameLength);

  const auto result = usvfs::hook_NtQueryInformationFile(
      opened.get(), &status, buffer.data(), static_cast<ULONG>(buffer.size()),
      FileNameInformation);

  EXPECT_EQ(STATUS_SUCCESS, result);
  EXPECT_EQ(STATUS_SUCCESS, status.Status);
  EXPECT_EQ(buffer.size(), status.Information);
  const auto* info = reinterpret_cast<const FILE_NAME_INFORMATION*>(buffer.data());
  EXPECT_EQ(first.FileNameLength, info->FileNameLength);
  EXPECT_EQ(expected, std::wstring_view(info->FileName, expected.size()));
  EXPECT_TRUE(std::filesystem::is_empty(data));
}

class LocalAdminShareTest : public NtCreateFileTest,
                            public testing::WithParamInterface<const wchar_t*>
{
protected:
  static constexpr std::string_view contents = "mapped";
  const test::path target                    = mod / L"plugin.ini";
  DWORD expectedAttributes{};
  const std::wstring relative =
      std::wstring(L"\\") + GetParam() + LR"(\X$\data\virtual.ini)";
  const std::wstring ntPath = LR"(\??\UNC)" + relative;
  usvfs::UnicodeString name{ntPath};
  OBJECT_ATTRIBUTES attributes{sizeof(attributes), nullptr,
                               static_cast<PUNICODE_STRING>(name),
                               OBJ_CASE_INSENSITIVE};

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(NtCreateFileTest::SetUp());
    ASSERT_TRUE((std::ofstream(target) << contents).good());
    expectedAttributes = ::GetFileAttributesW(target.c_str());
    ASSERT_NE(INVALID_FILE_ATTRIBUTES, expectedAttributes);
    ASSERT_TRUE(context->vfs().addFile(LR"(X:\data\virtual.ini)", target.native()));
  }
};

TEST_P(LocalAdminShareTest, NtOpenFileReadsTheDriveMapping)
{
  HANDLE file = nullptr;
  IO_STATUS_BLOCK status{};
  const auto result =
      usvfs::hook_NtOpenFile(&file, FILE_GENERIC_READ, &attributes, &status,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_EQ(STATUS_SUCCESS, result);
  opened.reset(file);
  EXPECT_EQ(STATUS_SUCCESS, status.Status);
  ASSERT_NO_FATAL_FAILURE(expectContents(contents));
}

TEST_P(LocalAdminShareTest, NtQueryAttributesFileReportsMappedAttributes)
{
  FILE_BASIC_INFORMATION basic{};
  ASSERT_EQ(STATUS_SUCCESS, usvfs::hook_NtQueryAttributesFile(&attributes, &basic));
  EXPECT_EQ(expectedAttributes, basic.FileAttributes);
}

TEST_P(LocalAdminShareTest, NtQueryFullAttributesFileReportsMappedMetadata)
{
  FILE_NETWORK_OPEN_INFORMATION full{};
  ASSERT_EQ(STATUS_SUCCESS, usvfs::hook_NtQueryFullAttributesFile(&attributes, &full));
  EXPECT_EQ(expectedAttributes, full.FileAttributes);
  EXPECT_EQ(static_cast<LONGLONG>(contents.size()), full.EndOfFile.QuadPart);
}

TEST_P(LocalAdminShareTest, NtQueryInformationByNameReportsMappedMetadata)
{
  constexpr auto fileStatInformation = static_cast<FILE_INFORMATION_CLASS>(68);
  FILE_STAT_INFORMATION stat{};
  IO_STATUS_BLOCK status{};
  ASSERT_EQ(STATUS_SUCCESS,
            usvfs::hook_NtQueryInformationByName(&attributes, &status, &stat,
                                                 sizeof(stat), fileStatInformation));
  EXPECT_EQ(STATUS_SUCCESS, status.Status);
  EXPECT_EQ(expectedAttributes, stat.FileAttributes);
  EXPECT_EQ(static_cast<LONGLONG>(contents.size()), stat.EndOfFile.QuadPart);
}

TEST_P(LocalAdminShareTest, FileNameInformationKeepsTheVirtualShareName)
{
  ASSERT_EQ(STATUS_SUCCESS, open(ntPath));
  ASSERT_TRUE(opened);
  alignas(FILE_NAME_INFORMATION) std::byte buffer[1024]{};
  IO_STATUS_BLOCK status{};
  const auto result = usvfs::hook_NtQueryInformationFile(
      opened.get(), &status, buffer, sizeof(buffer), FileNameInformation);
  ASSERT_EQ(STATUS_SUCCESS, result);
  EXPECT_EQ(STATUS_SUCCESS, status.Status);
  const auto* info = reinterpret_cast<const FILE_NAME_INFORMATION*>(buffer);
  ASSERT_EQ(relative.size() * sizeof(WCHAR), info->FileNameLength);
  EXPECT_EQ(relative, std::wstring_view(info->FileName, relative.size()));
}

INSTANTIATE_TEST_SUITE_P(Loopback, LocalAdminShareTest,
                         testing::Values(L"localhost", L"127.0.0.1"));

void expectMissingNtFile(const std::wstring& ntPath)
{
  usvfs::UnicodeString name(ntPath);
  OBJECT_ATTRIBUTES attributes{sizeof(attributes), nullptr,
                               static_cast<PUNICODE_STRING>(name),
                               OBJ_CASE_INSENSITIVE};
  HANDLE file = nullptr;
  IO_STATUS_BLOCK status{};
  const auto result =
      usvfs::hook_NtOpenFile(&file, FILE_GENERIC_READ, &attributes, &status,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  if (result >= 0) {
    usvfs::hook_NtClose(file);
  }
  EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, result);

  FILE_BASIC_INFORMATION basic{};
  EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND,
            usvfs::hook_NtQueryAttributesFile(&attributes, &basic));
  FILE_NETWORK_OPEN_INFORMATION full{};
  EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND,
            usvfs::hook_NtQueryFullAttributesFile(&attributes, &full));
  constexpr auto fileStatInformation = static_cast<FILE_INFORMATION_CLASS>(68);
  FILE_STAT_INFORMATION stat{};
  EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND,
            usvfs::hook_NtQueryInformationByName(&attributes, &status, &stat,
                                                 sizeof(stat), fileStatInformation));
}

TEST_F(NtCreateFileTest, DeletedMappingHidesPhysicalNamesake)
{
  const auto path   = data / L"deleted.ini";
  const auto target = mod / L"deleted.ini";
  ASSERT_TRUE((std::ofstream(path) << "physical").good());
  ASSERT_TRUE((std::ofstream(target) << "mapped").good());
  ASSERT_TRUE(context->vfs().addFile(path.native(), target.native()));
  ASSERT_TRUE(usvfs::hook_DeleteFileW(path.c_str()));
  ASSERT_TRUE(std::filesystem::exists(path));
  const auto ntPath = LR"(\??\)" + path.native();
  EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, open(ntPath));
  expectMissingNtFile(ntPath);
}

TEST_F(NtCreateFileTest, RemoteDeletionHidesPhysicalFileAndRecreatesInOverwrite)
{
  const auto path      = data / L"deleted.ini";
  const auto target    = mod / L"deleted.ini";
  const auto overwrite = temporary.root / L"Overwrite";
  const auto ntPath    = LR"(\??\)" + path.native();
  ASSERT_TRUE(std::filesystem::create_directory(overwrite));
  ASSERT_TRUE((std::ofstream(path) << "physical").good());
  ASSERT_TRUE((std::ofstream(target) << "mapped").good());
  ASSERT_TRUE(context->vfs().addDirectory(data.native(), overwrite.native() + L"\\",
                                          usvfs::shared::VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(context->vfs().addFile(path.native(), target.native()));
  const auto publication = context->vfs().ensurePublished();
  auto other             = usvfs::shared::VfsNamespace::openAttached(
      defaultUsvfsParams()->instanceName, publication.session, publication.generation);
  ASSERT_TRUE(std::filesystem::remove(target));
  ASSERT_TRUE(other.removeWithTombstone(path.native(), target.native()));
  ASSERT_TRUE(std::filesystem::exists(path));
  expectMissingNtFile(ntPath);

  const DWORD attributes = usvfs::hook_GetFileAttributesW(path.c_str());
  const DWORD error      = ::GetLastError();
  EXPECT_EQ(INVALID_FILE_ATTRIBUTES, attributes);
  EXPECT_EQ(ERROR_FILE_NOT_FOUND, error);
  WIN32_FILE_ATTRIBUTE_DATA info{};
  const BOOL found =
      usvfs::hook_GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info);
  const DWORD extendedError = ::GetLastError();
  EXPECT_FALSE(found);
  EXPECT_EQ(ERROR_FILE_NOT_FOUND, extendedError);
  EXPECT_EQ(STATUS_OBJECT_NAME_NOT_FOUND, open(ntPath, fileOpen));

  ASSERT_EQ(STATUS_SUCCESS, open(ntPath, fileCreate));
  opened.reset();
  EXPECT_TRUE(std::filesystem::is_regular_file(overwrite / L"deleted.ini"));
  EXPECT_FALSE(std::filesystem::exists(target));
  std::string original;
  ASSERT_TRUE(std::ifstream(path) >> original);
  EXPECT_EQ("physical", original);
}

TEST_F(NtCreateFileTest, FileCreateCollidesWithMappedFile)
{
  const auto path                     = data / L"plugin.ini";
  const auto target                   = mod / L"plugin.ini";
  constexpr std::string_view contents = "mapped file";
  ASSERT_TRUE((std::ofstream(target) << contents).good());
  ASSERT_TRUE(context->vfs().addFile(path.native(), target.native()));

  const auto result =
      open(LR"(\??\)" + path.native(), fileCreate, FILE_NON_DIRECTORY_FILE);

  EXPECT_EQ(STATUS_OBJECT_NAME_COLLISION, result);
  EXPECT_TRUE(std::filesystem::is_empty(data));
  EXPECT_EQ(contents.size(), std::filesystem::file_size(target));
  const auto bytes = test::read_small_file(target);
  EXPECT_EQ(contents, std::string(bytes.begin(), bytes.end()));
  const auto node = context->vfs().findNode(path.native());
  ASSERT_TRUE(node);
  EXPECT_EQ(target.native(), node->target);
  EXPECT_EQ(0, node->flags);
}

TEST_F(NtCreateFileTest, FileCreateCollidesWithPureVirtualDirectory)
{
  const auto path   = data / L"virtual";
  const auto target = mod.native() + L"\\";
  ASSERT_TRUE(context->vfs().addDirectory(path.native(), target));

  const auto result = open(LR"(\??\)" + path.native(), fileCreate, FILE_DIRECTORY_FILE);

  EXPECT_EQ(STATUS_OBJECT_NAME_COLLISION, result);
  EXPECT_TRUE(std::filesystem::is_empty(data));
  EXPECT_TRUE(std::filesystem::is_directory(mod));
  EXPECT_TRUE(std::filesystem::is_empty(mod));
  const auto node = context->vfs().findNode(path.native());
  ASSERT_TRUE(node);
  EXPECT_EQ(target, node->target);
  EXPECT_EQ(usvfs::shared::VFS_FLAG_DIRECTORY, node->flags);
}

class VirtualDirectoryOverwriteTest : public NtCreateFileTest,
                                      public testing::WithParamInterface<bool>
{
protected:
  const test::path overwrite = temporary.root / L"overwrite";

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(NtCreateFileTest::SetUp());
    ASSERT_TRUE(std::filesystem::create_directory(overwrite));
    if (GetParam()) {
      ASSERT_TRUE(context->vfs().addDirectory(data.native(), overwrite.native() + L"\\",
                                              usvfs::shared::VFS_FLAG_CREATETARGET));
    }
  }
};

TEST_P(VirtualDirectoryOverwriteTest, FileOverwriteIfPreservesMappedDirectory)
{
  const auto path   = data / L"virtual";
  const auto target = mod.native() + L"\\";
  ASSERT_TRUE(context->vfs().addDirectory(path.native(), target));

  const auto result =
      open(LR"(\??\)" + path.native(), fileOverwriteIf, FILE_NON_DIRECTORY_FILE);

  EXPECT_EQ(STATUS_FILE_IS_A_DIRECTORY, result);
  EXPECT_FALSE(std::filesystem::is_regular_file(path));
  EXPECT_FALSE(std::filesystem::is_regular_file(overwrite / L"virtual"));
  EXPECT_TRUE(std::filesystem::is_empty(data));
  EXPECT_TRUE(std::filesystem::is_empty(overwrite));
  EXPECT_TRUE(std::filesystem::is_directory(mod));
  const auto node = context->vfs().findNode(path.native());
  ASSERT_TRUE(node);
  EXPECT_EQ(usvfs::shared::VFS_FLAG_DIRECTORY, node->flags);
  EXPECT_EQ(target, node->target);
}

INSTANTIATE_TEST_SUITE_P(CreateTarget, VirtualDirectoryOverwriteTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "WithCreateTarget"
                                             : "WithoutCreateTarget";
                         });

TEST_F(NtCreateFileTest, FileOverwriteWithWriteDataTruncatesOnlyTheMappedFile)
{
  const auto path   = data / L"plugin.ini";
  const auto target = mod / L"plugin.ini";
  ASSERT_TRUE((std::ofstream(path) << "physical").good());
  ASSERT_TRUE((std::ofstream(target) << "mapped").good());
  ASSERT_TRUE(context->vfs().addFile(path.native(), target.native()));
  usvfs::UnicodeString name(LR"(\??\)" + path.native());
  OBJECT_ATTRIBUTES attributes{sizeof(attributes), nullptr,
                               static_cast<PUNICODE_STRING>(name),
                               OBJ_CASE_INSENSITIVE};
  constexpr ULONG fileOverwrite   = 4;
  constexpr ULONG fileOverwritten = 3;
  IO_STATUS_BLOCK status{};
  HANDLE file = nullptr;

  const auto result = usvfs::hook_NtCreateFile(
      &file, FILE_WRITE_DATA | SYNCHRONIZE, &attributes, &status, nullptr,
      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      fileOverwrite, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr,
      0);
  ASSERT_EQ(STATUS_SUCCESS, result);
  opened.reset(file);
  EXPECT_EQ(STATUS_SUCCESS, status.Status);
  EXPECT_EQ(fileOverwritten, status.Information);
  DWORD written = 0;
  ASSERT_TRUE(::WriteFile(opened.get(), "new", 3, &written, nullptr));
  EXPECT_EQ(3u, written);
  opened.reset();

  const auto expectFile = [](const test::path& filePath, std::string_view expected) {
    SCOPED_TRACE(filePath.native());
    EXPECT_EQ(expected.size(), std::filesystem::file_size(filePath));
    const auto bytes = test::read_small_file(filePath);
    EXPECT_EQ(expected, std::string(bytes.begin(), bytes.end()));
  };
  expectFile(target, "new");
  expectFile(path, "physical");
  const auto node = context->vfs().findNode(path.native());
  ASSERT_TRUE(node);
  EXPECT_EQ(target.native(), node->target);
  EXPECT_EQ(0, node->flags);
}

TEST_F(NtCreateFileTest, FileCreateAppliesSecurityDescriptorOnlyToTargetFile)
{
  const auto overwrite = temporary.root / L"overwrite";
  const auto sub       = data / L"sub";
  const auto mapped    = mod / L"sub";
  const auto path      = sub / L"created.ini";
  const auto parent    = overwrite / L"sub";
  const auto target    = parent / L"created.ini";
  ASSERT_TRUE(std::filesystem::create_directory(overwrite));
  ASSERT_TRUE(std::filesystem::create_directory(mapped));
  ASSERT_TRUE(context->vfs().addDirectory(data.native(), overwrite.native() + L"\\",
                                          usvfs::shared::VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(context->vfs().addDirectory(sub.native(), mapped.native() + L"\\"));

  const auto readSecurity = [](const test::path& object) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    EXPECT_EQ(ERROR_SUCCESS,
              ::GetNamedSecurityInfoW(object.c_str(), SE_FILE_OBJECT,
                                      OWNER_SECURITY_INFORMATION |
                                          GROUP_SECURITY_INFORMATION |
                                          DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &descriptor));
    return std::unique_ptr<void, decltype(&::LocalFree)>(descriptor, ::LocalFree);
  };
  const auto security = readSecurity(mapped);
  ASSERT_TRUE(security);
  ASSERT_TRUE(::SetSecurityDescriptorControl(security.get(), SE_DACL_PROTECTED,
                                             SE_DACL_PROTECTED));
  usvfs::UnicodeString name(LR"(\??\)" + path.native());
  OBJECT_ATTRIBUTES attributes{sizeof(attributes), nullptr,
                               static_cast<PUNICODE_STRING>(name),
                               OBJ_CASE_INSENSITIVE};
  attributes.SecurityDescriptor = security.get();
  IO_STATUS_BLOCK status{};
  HANDLE file = nullptr;

  const auto result = usvfs::hook_NtCreateFile(
      &file, FILE_GENERIC_READ | FILE_GENERIC_WRITE, &attributes, &status, nullptr,
      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      fileCreate, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);

  ASSERT_EQ(STATUS_SUCCESS, result);
  opened.reset(file);
  ASSERT_TRUE(opened);
  EXPECT_EQ(STATUS_SUCCESS, status.Status);
  EXPECT_TRUE(std::filesystem::is_empty(data));
  EXPECT_TRUE(std::filesystem::is_empty(mapped));
  EXPECT_TRUE(std::filesystem::is_directory(parent));
  EXPECT_TRUE(std::filesystem::is_regular_file(target));
  EXPECT_EQ(0u, std::filesystem::file_size(target));
  const auto expectDaclProtection = [&](const test::path& object, bool isProtected) {
    const auto descriptor = readSecurity(object);
    ASSERT_TRUE(descriptor);
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    ASSERT_TRUE(::GetSecurityDescriptorControl(descriptor.get(), &control, &revision));
    EXPECT_EQ(isProtected, (control & SE_DACL_PROTECTED) != 0);
  };
  expectDaclProtection(parent, false);
  expectDaclProtection(target, true);
  const auto directory = context->vfs().findNode(sub.native());
  ASSERT_TRUE(directory);
  EXPECT_EQ(mapped.native() + L"\\", directory->target);
  EXPECT_EQ(usvfs::shared::VFS_FLAG_DIRECTORY, directory->flags);
  const auto node = context->vfs().findNode(path.native());
  ASSERT_TRUE(node);
  EXPECT_EQ(target.native(), node->target);
  EXPECT_EQ(0, node->flags);
}

TEST_F(NtCreateFileTest, OpenIfWritesToCreateTargetAndOpenExistingReadsItBack)
{
  const auto path   = data / L"created.ini";
  const auto ntPath = LR"(\??\)" + path.native();
  ASSERT_TRUE(context->vfs().addDirectory(data.native(), mod.native() + L"\\",
                                          usvfs::shared::VFS_FLAG_CREATETARGET));
  ASSERT_EQ(STATUS_SUCCESS, open(ntPath, fileOpenIf));
  DWORD written = 0;
  ASSERT_TRUE(::WriteFile(opened.get(), "new", 3, &written, nullptr));
  ASSERT_EQ(3u, written);
  opened.reset();
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_TRUE(std::filesystem::exists(mod / L"created.ini"));
  ASSERT_EQ(STATUS_SUCCESS, open(ntPath));
  expectContents("new");
}

class DirectoryMappingTest : public NtCreateFileTest,
                             public testing::WithParamInterface<bool>
{
protected:
  const test::path overwrite = temporary.root / L"overwrite";
  const test::path target    = overwrite / L"created_dir";
  ULONG disposition          = fileCreate;
  ULONG type                 = FILE_DIRECTORY_FILE;

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(NtCreateFileTest::SetUp());
    ASSERT_TRUE(std::filesystem::create_directory(overwrite));
    ASSERT_TRUE(context->vfs().addDirectory(data.native(), overwrite.native() + L"\\",
                                            usvfs::shared::VFS_FLAG_CREATETARGET));
    if (GetParam()) {
      ASSERT_TRUE(std::filesystem::create_directory(target));
      disposition = fileOpenIf;
      type        = 0;
    }
  }
};

TEST_P(DirectoryMappingTest, RegistersDirectoryAndMapsCreatedChild)
{
  const auto directory = data / L"created_dir";
  const auto child     = directory / L"child.ini";
  const auto file      = target / L"child.ini";

  ASSERT_EQ(STATUS_SUCCESS, open(LR"(\??\)" + directory.native(), disposition, type));
  const auto result = open(LR"(\??\)" + child.native(), fileCreate);

  EXPECT_EQ(STATUS_SUCCESS, result);
  EXPECT_TRUE(std::filesystem::is_empty(data));
  EXPECT_TRUE(std::filesystem::is_directory(target));
  const auto node = context->vfs().findNode(directory.native());
  ASSERT_TRUE(node);
  EXPECT_EQ(usvfs::shared::VFS_FLAG_DIRECTORY | usvfs::shared::VFS_FLAG_CREATETARGET,
            node->flags);
  EXPECT_EQ(target.native() + L"\\", node->target);
  expectDirectory(data, {L"created_dir"});
  expectDirectory(directory, {L"child.ini"});
  ASSERT_TRUE(std::filesystem::is_regular_file(file));
  EXPECT_EQ(0u, std::filesystem::file_size(file));
  const auto childNode = context->vfs().findNode(child.native());
  ASSERT_TRUE(childNode);
  EXPECT_EQ(file.native(), childNode->target);
  EXPECT_EQ(0, childNode->flags);
}

INSTANTIATE_TEST_SUITE_P(CreateTarget, DirectoryMappingTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "OpenExistingWithoutType"
                                             : "CreateDirectory";
                         });

TEST_F(NtCreateFileTest, ListsPhysicalAndMappedChildrenTogether)
{
  ASSERT_TRUE(std::ofstream(data / L"disk.txt").good());
  ASSERT_TRUE(std::ofstream(mod / L"mod.txt").good());
  ASSERT_TRUE(context->vfs().addDirectory(data.native(), mod.native() + L"\\"));
  ASSERT_TRUE(context->vfs().addFile((data / L"mod.txt").native(),
                                     (mod / L"mod.txt").native()));
  expectDirectory(data, {L"disk.txt", L"mod.txt"});
}

TEST_F(NtCreateFileTest, ListsChildrenOfPureVirtualDirectory)
{
  const auto path = data / L"virtual";
  ASSERT_TRUE(std::ofstream(mod / L"mod.txt").good());
  ASSERT_TRUE(context->vfs().addDirectory(path.native(), mod.native() + L"\\"));
  ASSERT_TRUE(context->vfs().addFile((path / L"mod.txt").native(),
                                     (mod / L"mod.txt").native()));
  expectDirectory(path, {L"mod.txt"});
}
}  // namespace
