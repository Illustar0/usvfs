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
#include <exceptionex.h>
#include <fstream>
#include <hooks/kernel32.h>
#include <limits>
#include <sharedparameters.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <test_helpers.h>
#include <usvfsparametersprivate.h>
#include <vfs_namespace.h>

namespace
{
namespace ush    = usvfs::shared;
namespace scanfs = std::filesystem;

ush::VfsNamespace attach(const char* instance)
{
  ush::SharedMemoryT config(bi::open_only, instance);
  const auto* params = config.find<usvfs::SharedParameters>("parameters").first;
  if (!params) {
    throw std::runtime_error("missing shared VFS parameters");
  }
  const auto identity = params->vfsIdentity();
  return ush::VfsNamespace::openAttached(instance, identity.session,
                                         identity.generation);
}

ush::VfsNamespace publish(const char* instance = defaultUsvfsParams()->instanceName)
{
  char name[128]{};
  usvfsGetCurrentVFSName(name, sizeof(name));
  EXPECT_NE('\0', name[0]);
  return attach(instance);
}

class VfsDumpTest : public USVFSTest
{
protected:
  test::TemporaryDirectory temporary{L"usvfs_dump_"};
  std::string dump;

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(USVFSTest::SetUp());
    ASSERT_TRUE(usvfsCreateVFS(defaultUsvfsParams().get()));
    const auto source = temporary.root / L"source.ini";
    const auto mapped = temporary.root / L"mapped.ini";
    ASSERT_TRUE(std::ofstream(source).good());
    ASSERT_TRUE(usvfsVirtualLinkFile(source.c_str(), mapped.c_str(), 0));
    std::ostringstream output;
    publish().dumpTree(output);
    dump = output.str();
    ASSERT_FALSE(dump.empty());
  }

  void TearDown() override
  {
    usvfsDisconnectVFS();
    USVFSTest::TearDown();
  }
};

class VfsDumpSizeQueryTest : public VfsDumpTest,
                             public testing::WithParamInterface<size_t>
{};

TEST_P(VfsDumpSizeQueryTest, NullBufferReportsSizeIncludingTerminator)
{
  size_t size = GetParam();

  const BOOL result = usvfsCreateVFSDump(nullptr, &size);

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(dump.size() + 1, size);
}

INSTANTIATE_TEST_SUITE_P(InitialCapacity, VfsDumpSizeQueryTest,
                         testing::Values(size_t{0}, std::numeric_limits<size_t>::max()),
                         [](const testing::TestParamInfo<size_t>& info) {
                           return info.param == 0 ? "Zero" : "MoreThanRequired";
                         });

TEST_F(VfsDumpTest, ZeroCapacityLeavesBufferUntouched)
{
  char buffer = '#';
  size_t size = 0;

  const BOOL result = usvfsCreateVFSDump(&buffer, &size);

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(dump.size() + 1, size);
  EXPECT_EQ('#', buffer);
}

struct VfsDumpBufferCase
{
  const char* name;
  size_t bytesBeyondText;
  size_t omittedBytes;
  BOOL success;
};

class VfsDumpBufferTest : public VfsDumpTest,
                          public testing::WithParamInterface<VfsDumpBufferCase>
{};

TEST_P(VfsDumpBufferTest, TerminatesTheFittingTextAndReportsFullSize)
{
  const auto& scenario = GetParam();
  const auto capacity  = dump.size() + scenario.bytesBeyondText;
  const auto expected  = dump.substr(0, dump.size() - scenario.omittedBytes);
  std::string buffer(capacity + 1, '#');
  size_t size = capacity;

  const BOOL result = usvfsCreateVFSDump(buffer.data(), &size);

  EXPECT_EQ(scenario.success, result);
  EXPECT_EQ(dump.size() + 1, size);
  EXPECT_EQ(expected, std::string_view(buffer.data(), expected.size()));
  EXPECT_EQ('\0', buffer[expected.size()]);
  EXPECT_EQ('#', buffer[capacity]);
}

INSTANTIATE_TEST_SUITE_P(Capacity, VfsDumpBufferTest,
                         testing::Values(VfsDumpBufferCase{"OneByteShort", 0, 1, FALSE},
                                         VfsDumpBufferCase{"ExactFit", 1, 0, TRUE},
                                         VfsDumpBufferCase{"ExtraSpace", 2, 0, TRUE}),
                         [](const testing::TestParamInfo<VfsDumpBufferCase>& info) {
                           return info.param.name;
                         });

class VfsValidationTest : public USVFSTest
{
protected:
  test::TemporaryDirectory temporary{L"usvfs_validation_"};
  const scanfs::path mod      = temporary.root / L"mod";
  const scanfs::path source   = mod / L"source.dll";
  const scanfs::path existing = temporary.root / L"existing.dll";
  const scanfs::path data     = temporary.root / L"data";
  std::string originalTree;

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(USVFSTest::SetUp());
    ASSERT_TRUE(usvfsCreateVFS(defaultUsvfsParams().get()));
    ASSERT_TRUE(scanfs::create_directory(mod));
    ASSERT_TRUE(scanfs::create_directory(data));
    ASSERT_TRUE(std::ofstream(source).good());
    ASSERT_TRUE(usvfsVirtualLinkFile(source.c_str(), existing.c_str(), 0));
    auto reader = publish();
    ASSERT_EQ(existing.native(), reader.findInverse(source.native()));
    ASSERT_FALSE(reader.findNode(data.native()));
    std::ostringstream output;
    reader.dumpTree(output);
    originalTree = output.str();
  }

  void TearDown() override
  {
    usvfsDisconnectVFS();
    USVFSTest::TearDown();
  }

  void expectMappingsUnchanged(const ush::VfsNamespace& reader)
  {
    std::ostringstream output;
    reader.dumpTree(output);
    EXPECT_EQ(originalTree, output.str());
    EXPECT_EQ(existing.native(), reader.findInverse(source.native()));
    EXPECT_FALSE(reader.findNode(data.native()));
    EXPECT_TRUE(scanfs::is_empty(data));
  }
};

using LinkExport = decltype(&usvfsVirtualLinkFile);

class InvalidLinkTest : public VfsValidationTest,
                        public testing::WithParamInterface<LinkExport>
{
protected:
  LPCWSTR validSource() const
  {
    return GetParam() == usvfsVirtualLinkFile ? source.c_str() : mod.c_str();
  }
};

TEST_P(InvalidLinkTest, RejectsDisconnectedVfs)
{
  auto reader            = publish();
  const auto link        = GetParam();
  const auto linkSource  = validSource();
  const auto destination = data / L"new";
  usvfsDisconnectVFS();
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = link(linkSource, destination.c_str(), 0);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
  ASSERT_NO_FATAL_FAILURE(expectMappingsUnchanged(reader));
}

TEST_P(InvalidLinkTest, RejectsNullSourceBeforeAddingParents)
{
  auto reader            = publish();
  const auto link        = GetParam();
  const auto destination = data / L"new";
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = link(nullptr, destination.c_str(), 0);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
  ASSERT_NO_FATAL_FAILURE(expectMappingsUnchanged(reader));
}

TEST_P(InvalidLinkTest, RejectsNullDestination)
{
  auto reader           = publish();
  const auto link       = GetParam();
  const auto linkSource = validSource();
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = link(linkSource, nullptr, 0);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
  ASSERT_NO_FATAL_FAILURE(expectMappingsUnchanged(reader));
}

INSTANTIATE_TEST_SUITE_P(Exports, InvalidLinkTest,
                         testing::Values(&usvfsVirtualLinkFile,
                                         &usvfsVirtualLinkDirectoryStatic),
                         [](const testing::TestParamInfo<LinkExport>& info) {
                           return info.param == usvfsVirtualLinkFile ? "File"
                                                                     : "Directory";
                         });

struct InvalidDirectorySource
{
  const wchar_t* relativePath;
  DWORD error;
  const char* name;
};

class InvalidDirectorySourceTest
    : public VfsValidationTest,
      public testing::WithParamInterface<InvalidDirectorySource>
{};

TEST_P(InvalidDirectorySourceTest, RecursiveLinkRejectsInvalidSourceWithoutMutatingVfs)
{
  auto reader            = publish();
  const auto linkSource  = mod / GetParam().relativePath;
  const auto destination = data / L"new";
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = usvfsVirtualLinkDirectoryStatic(
      linkSource.c_str(), destination.c_str(), LINKFLAG_RECURSIVE);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(GetParam().error, error);
  EXPECT_FALSE(reader.findNode(destination.native()));
  expectMappingsUnchanged(reader);
}

INSTANTIATE_TEST_SUITE_P(
    Recursive, InvalidDirectorySourceTest,
    testing::Values(
        InvalidDirectorySource{L"missing", ERROR_FILE_NOT_FOUND, "Missing"},
        InvalidDirectorySource{L"missing\\sub", ERROR_PATH_NOT_FOUND, "MissingParent"},
        InvalidDirectorySource{L"source.dll", ERROR_DIRECTORY, "RegularFile"}),
    [](const testing::TestParamInfo<InvalidDirectorySource>& info) {
      return info.param.name;
    });

TEST_F(VfsValidationTest, DirectoryMergeRejectsMissingParentWithoutAddingDummies)
{
  auto reader            = publish();
  const auto destination = data / L"missing" / L"new";
  ::SetLastError(ERROR_SUCCESS);

  const BOOL linked = usvfsVirtualLinkDirectoryStatic(mod.c_str(), destination.c_str(),
                                                      LINKFLAG_RECURSIVE);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, linked);
  EXPECT_EQ(ERROR_PATH_NOT_FOUND, error);
  expectMappingsUnchanged(reader);
}

TEST_F(VfsValidationTest, DumpRejectsDisconnectedVfs)
{
  auto reader = publish();
  usvfsDisconnectVFS();
  char buffer = '#';
  size_t size = sizeof(buffer);
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = usvfsCreateVFSDump(&buffer, &size);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
  EXPECT_EQ('#', buffer);
  EXPECT_EQ(sizeof(buffer), size);
  ASSERT_NO_FATAL_FAILURE(expectMappingsUnchanged(reader));
}

TEST_F(VfsValidationTest, DumpRejectsNullSize)
{
  auto reader = publish();
  char buffer = '#';
  ::SetLastError(ERROR_SUCCESS);

  const BOOL result = usvfsCreateVFSDump(&buffer, nullptr);
  const DWORD error = ::GetLastError();

  EXPECT_EQ(FALSE, result);
  EXPECT_EQ(ERROR_INVALID_PARAMETER, error);
  EXPECT_EQ('#', buffer);
  ASSERT_NO_FATAL_FAILURE(expectMappingsUnchanged(reader));
}

TEST_F(USVFSTest, RecreatingLongNamedVfsKeepsPreviousReadersIsolated)
{
  auto instance = "usvfs_session_" + std::to_string(::GetCurrentProcessId());
  instance.resize(64, 'x');
  auto params = defaultUsvfsParams(instance.c_str());
  test::TemporaryDirectory temporary{L"usvfs_session_"};
  const auto first  = temporary.root / L"first.ini";
  const auto second = temporary.root / L"second.ini";
  const auto path   = temporary.root / L"virtual.ini";
  ASSERT_TRUE(std::ofstream(first).good());
  ASSERT_TRUE(std::ofstream(second).good());
  ASSERT_TRUE(usvfsCreateVFS(params.get()));
  ON_BLOCK_EXIT([] {
    usvfsDisconnectVFS();
  });
  auto early = attach(instance.c_str());
  ASSERT_TRUE(early.addFile(L"early", L"old session"));
  ASSERT_TRUE(usvfsVirtualLinkFile(first.c_str(), path.c_str(), 0));
  auto previous = publish(instance.c_str());
  ush::SharedMemoryT previousConfig(bi::open_only, instance.c_str());
  usvfsAddSkipFileSuffix(L".ini");
  ASSERT_FALSE(
      usvfsVirtualLinkFile(second.c_str(), path.c_str(), LINKFLAG_FAILIFSKIPPED));

  ASSERT_TRUE(usvfsCreateVFS(params.get()));
  auto nextEarly = attach(instance.c_str());
  EXPECT_FALSE(nextEarly.findNode(L"early"));
  EXPECT_FALSE(nextEarly.findNode(path.native()));
  ASSERT_TRUE(
      usvfsVirtualLinkFile(second.c_str(), path.c_str(), LINKFLAG_FAILIFSKIPPED));
  auto current       = publish(instance.c_str());
  const auto oldFile = previous.findNode(path.native());
  const auto newFile = current.findNode(path.native());
  ASSERT_TRUE(oldFile);
  ASSERT_TRUE(newFile);
  EXPECT_EQ(first.native(), oldFile->target);
  EXPECT_EQ(second.native(), newFile->target);

  char name[128]{};
  usvfsGetCurrentVFSName(name, sizeof(name));
  EXPECT_EQ(current.shmName(), name);
  ASSERT_TRUE(usvfsConnectVFS(params.get()));
  const auto added = temporary.root / L"added.ini";
  ASSERT_TRUE(usvfsVirtualLinkFile(second.c_str(), added.c_str(), 0));
  EXPECT_TRUE(current.findNode(added.native()));
  EXPECT_FALSE(previous.findNode(added.native()));
}

TEST_F(USVFSTestAuto, VirtualLinkFileKeepsBothMappingsOnConflict)
{
  constexpr auto destination = LR"(C:\usvfs_link.exe)";
  constexpr auto otherSource = LR"(C:\Windows\System32\kernel32.dll)";
  ASSERT_TRUE(usvfsVirtualLinkFile(REAL_FILEW, destination, 0));
  ::SetLastError(ERROR_SUCCESS);
  const BOOL linked =
      usvfsVirtualLinkFile(otherSource, destination, LINKFLAG_FAILIFEXISTS);
  const DWORD error = ::GetLastError();
  EXPECT_FALSE(linked);
  EXPECT_EQ(ERROR_FILE_EXISTS, error);
  auto reader     = publish();
  const auto file = reader.findNode(destination);
  ASSERT_TRUE(file);
  EXPECT_FALSE(file->flags & ush::VFS_FLAG_DIRECTORY);
  EXPECT_EQ(REAL_FILEW, file->target);
  EXPECT_EQ(destination, reader.findInverse(REAL_FILEW));
  EXPECT_FALSE(reader.findInverse(otherSource));
  ASSERT_TRUE(usvfsVirtualLinkFile(otherSource, destination, 0));
  const auto replacement = reader.findNode(destination);
  ASSERT_TRUE(replacement);
  EXPECT_FALSE(replacement->flags & ush::VFS_FLAG_DIRECTORY);
  EXPECT_EQ(otherSource, replacement->target);
  EXPECT_EQ(destination, reader.findInverse(otherSource));
}

TEST_F(USVFSTestAuto, VirtualLinkFileExcludesTrailingDotsFromInverseTree)
{
  constexpr auto source      = LR"(\\?\C:\test.)";
  constexpr auto destination = LR"(C:\usvfs_link.txt)";
  ASSERT_TRUE(usvfsVirtualLinkFile(source, destination, 0));
  auto reader     = publish();
  const auto file = reader.findNode(destination);
  ASSERT_TRUE(file);
  EXPECT_EQ(source, file->target);
  EXPECT_FALSE(reader.findInverse(LR"(C:\test.)"));
  EXPECT_FALSE(reader.findInverse(LR"(C:\test)"));
}

TEST_F(USVFSTestAuto, MixedCaseModuleExtensionsHaveInverseMappings)
{
  constexpr auto executable = LR"(C:\app.ExE)";
  constexpr auto library    = LR"(C:\plugin.DlL)";
  ASSERT_TRUE(usvfsVirtualLinkFile(executable, LR"(C:\linked.exe)", 0));
  auto reader = publish();
  ASSERT_TRUE(usvfsVirtualLinkFile(library, LR"(C:\linked.dll)", 0));
  EXPECT_EQ(LR"(C:\linked.exe)", reader.findInverse(executable));
  EXPECT_EQ(LR"(C:\linked.dll)", reader.findInverse(library));
}

TEST_F(USVFSTestAuto, VirtualLinkDirectoryStaticStoresModulesAsFiles)
{
  const auto library =
      test::path_of_usvfs_lib(test::platform_dependant_executable("usvfs", "dll"));
  const scanfs::path destination = LR"(C:\usvfs_modules)";
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(library.parent_path().c_str(),
                                              destination.c_str(), LINKFLAG_RECURSIVE));
  auto reader            = publish();
  const auto virtualFile = destination / library.filename();
  const auto file        = reader.findNode(virtualFile.native());
  ASSERT_TRUE(file);
  EXPECT_FALSE(file->flags & ush::VFS_FLAG_DIRECTORY);
  EXPECT_EQ(library.native(), file->target);
  EXPECT_EQ(virtualFile.native(), reader.findInverse(library.native()));
}

TEST_F(USVFSTestAuto, RecursiveLinkFailsOnNestedSkippedFile)
{
  const auto source =
      test::path_of_test_fixtures(LR"(usvfs_global_test\SkipFilesTest\source\data)");
  ASSERT_TRUE(scanfs::is_regular_file(source / L"docs" / L"doc.skip"));
  usvfsAddSkipFileSuffix(L".skip");
  ON_BLOCK_EXIT([] {
    usvfsClearSkipFileSuffixes();
  });
  EXPECT_FALSE(
      usvfsVirtualLinkDirectoryStatic(source.c_str(), LR"(C:\usvfs_data)",
                                      LINKFLAG_RECURSIVE | LINKFLAG_FAILIFSKIPPED));
}

TEST_F(USVFSTestAuto, RecursiveLinkFailsOnNestedSkippedDirectory)
{
  const auto source =
      test::path_of_test_fixtures(LR"(usvfs_global_test\SkipFilesTest\source\mods)");
  ASSERT_TRUE(scanfs::is_directory(source / L"mod1" / L"docs"));
  usvfsAddSkipDirectory(L"docs");
  ON_BLOCK_EXIT([] {
    usvfsClearSkipDirectories();
  });
  EXPECT_FALSE(
      usvfsVirtualLinkDirectoryStatic(source.c_str(), LR"(C:\usvfs_mods)",
                                      LINKFLAG_RECURSIVE | LINKFLAG_FAILIFSKIPPED));
}

TEST_F(USVFSTestAuto, RecursiveLinkPreservesNestedDirectoryConflict)
{
  const auto root = test::path_of_test_fixtures(LR"(usvfs_global_test\SkipFilesTest)");
  const auto source      = root / L"source" / L"data";
  const auto destination = root / L"expected" / L"data";
  ASSERT_TRUE(scanfs::is_directory(source / L"docs"));
  ASSERT_TRUE(scanfs::is_directory(destination / L"docs"));
  // Keep the final dot for the root check so the conflict occurs in docs.
  const auto verbatim = LR"(\\?\)" + (destination / L".").wstring();
  ASSERT_EQ(INVALID_FILE_ATTRIBUTES, ::GetFileAttributesW(verbatim.c_str()));
  ::SetLastError(ERROR_SUCCESS);
  const BOOL linked = usvfsVirtualLinkDirectoryStatic(
      source.c_str(), verbatim.c_str(), LINKFLAG_RECURSIVE | LINKFLAG_FAILIFEXISTS);
  const DWORD error = ::GetLastError();
  EXPECT_FALSE(linked);
  EXPECT_EQ(ERROR_FILE_EXISTS, error);
}

class StaticDirectoryLinkTest : public USVFSTestAuto
{
protected:
  test::TemporaryDirectory directory{L"usvfs_mount_"};
  const scanfs::path destination = directory.root / L"Data";
  const scanfs::path first       = directory.root / L"mod1";
  const scanfs::path second      = directory.root / L"mod2";
  const scanfs::path overwrite   = directory.root / L"Overwrite";

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(USVFSTestAuto::SetUp());
    ASSERT_TRUE(scanfs::create_directories(first / L"sub"));
  }

  void TearDown() override
  {
    USVFSTestAuto::TearDown();
    directory.clear();
  }
};

class DirectoryMergeConflictTest : public StaticDirectoryLinkTest,
                                   public testing::WithParamInterface<bool>
{
protected:
  const scanfs::path sub     = destination / L"sub";
  const scanfs::path sibling = second / L"root_sibling.dll";
  const scanfs::path keep    = first / L"keep.dll";

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(StaticDirectoryLinkTest::SetUp());
    ASSERT_TRUE(scanfs::create_directory(second));
    ASSERT_TRUE(std::ofstream(sibling).good());
    ASSERT_TRUE(std::ofstream(keep).good());
    ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(first.c_str(), destination.c_str(), 0));
    ASSERT_TRUE(
        usvfsVirtualLinkFile(keep.c_str(), (destination / L"keep.dll").c_str(), 0));
  }

  void expectRejectedLink(unsigned int flags, DWORD expectedError)
  {
    if (GetParam()) {
      publish();
    }
    ASSERT_FALSE(scanfs::exists(destination));
    size_t size = 0;
    ASSERT_FALSE(usvfsCreateVFSDump(nullptr, &size));
    ASSERT_GT(size, 1u);
    std::string before(size, '\0');
    ASSERT_TRUE(usvfsCreateVFSDump(before.data(), &size));
    before.pop_back();
    ::SetLastError(ERROR_SUCCESS);

    const BOOL linked =
        usvfsVirtualLinkDirectoryStatic(second.c_str(), destination.c_str(), flags);
    const DWORD error = ::GetLastError();

    EXPECT_EQ(FALSE, linked);
    EXPECT_EQ(expectedError, error);
    auto reader = publish();
    std::ostringstream after;
    reader.dumpTree(after);
    EXPECT_EQ(before, after.str());
    EXPECT_EQ((destination / L"keep.dll").native(), reader.findInverse(keep.native()));
    EXPECT_FALSE(reader.findNode((destination / L"root_sibling.dll").native()));
    EXPECT_FALSE(reader.findInverse(sibling.native()));
    EXPECT_FALSE(scanfs::exists(destination));
  }
};

TEST_P(DirectoryMergeConflictTest, FailIfExistsRejectsVirtualRoot)
{
  expectRejectedLink(LINKFLAG_FAILIFEXISTS, ERROR_FILE_EXISTS);
}

TEST_P(DirectoryMergeConflictTest, FailIfExistsRejectsNestedVirtualDirectory)
{
  ASSERT_TRUE(
      usvfsVirtualLinkDirectoryStatic((first / L"sub").c_str(), sub.c_str(), 0));
  ASSERT_TRUE(scanfs::create_directory(second / L"sub"));

  expectRejectedLink(LINKFLAG_RECURSIVE | LINKFLAG_FAILIFEXISTS, ERROR_FILE_EXISTS);
}

TEST_P(DirectoryMergeConflictTest, DirectoryOverFilePreservesSiblings)
{
  const auto file = first / L"blocker.txt";
  ASSERT_TRUE(std::ofstream(file).good());
  ASSERT_TRUE(usvfsVirtualLinkFile(file.c_str(), sub.c_str(), 0));
  ASSERT_TRUE(scanfs::create_directory(second / L"sub"));

  expectRejectedLink(LINKFLAG_RECURSIVE, ERROR_INVALID_DATA);
}

TEST_P(DirectoryMergeConflictTest, FileOverNonEmptyDirectoryPreservesSiblings)
{
  ASSERT_TRUE(std::ofstream(first / L"sub" / L"leaf.txt").good());
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic((first / L"sub").c_str(), sub.c_str(),
                                              LINKFLAG_RECURSIVE));
  ASSERT_TRUE(std::ofstream(second / L"sub").good());

  expectRejectedLink(LINKFLAG_RECURSIVE, ERROR_INVALID_DATA);
}

INSTANTIATE_TEST_SUITE_P(Mount, DirectoryMergeConflictTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Published" : "Staged";
                         });

TEST_F(StaticDirectoryLinkTest, SkipsJunctionBackToModRootButKeepsRealDescendants)
{
  ASSERT_TRUE(scanfs::create_directory(first / L"sub" / L"real"));
  ASSERT_TRUE(std::ofstream(first / L"root.txt").good());
  ASSERT_TRUE(std::ofstream(first / L"sub" / L"real" / L"leaf.txt").good());
  directory.createJunction(first / L"sub" / L"loop", first);
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(
      first.c_str(), destination.c_str(), LINKFLAG_RECURSIVE | LINKFLAG_FAILIFSKIPPED));
  auto reader = publish();
  EXPECT_FALSE(reader.findNode((destination / L"sub" / L"loop").native()));
  EXPECT_TRUE(reader.findNode((destination / L"root.txt").native()));
  const auto leaf =
      reader.findNode((destination / L"sub" / L"real" / L"leaf.txt").native());
  ASSERT_TRUE(leaf);
  EXPECT_EQ((first / L"sub" / L"real" / L"leaf.txt").native(), leaf->target);
}

TEST_F(StaticDirectoryLinkTest, MergesModsUnderTheFirstDirectoryAndPublishesModuleKeys)
{
  const auto sub = destination / L"sub";
  ASSERT_TRUE(scanfs::create_directories(second / L"SUB" / L"new"));
  ASSERT_TRUE(std::ofstream(first / L"sub" / L"first.txt").good());
  ASSERT_TRUE(std::ofstream(first / L"sub" / L"plugin.dll").good());
  ASSERT_TRUE(std::ofstream(second / L"SUB" / L"Plugin.DLL").good());
  ASSERT_TRUE(std::ofstream(second / L"SUB" / L"new" / L"tool.Exe").good());
  for (const auto& mod : {first, second}) {
    ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(mod.c_str(), destination.c_str(),
                                                LINKFLAG_RECURSIVE));
  }
  auto reader       = publish();
  const auto parent = reader.findNode(sub.native());
  ASSERT_TRUE(parent);
  EXPECT_EQ(L"sub", parent->name);
  EXPECT_EQ((first / L"sub").wstring() + L"\\", parent->target);
  EXPECT_TRUE(reader.findNode((sub / L"first.txt").native()));
  const auto plugin = reader.findNode((sub / L"plugin.dll").native());
  ASSERT_TRUE(plugin);
  EXPECT_EQ(L"Plugin.DLL", plugin->name);
  EXPECT_EQ((second / L"SUB" / L"Plugin.DLL").native(), plugin->target);
  EXPECT_EQ((destination / L"SUB" / L"Plugin.DLL").native(),
            reader.findInverse(plugin->target));
  const auto tool = reader.findNode((sub / L"new" / L"tool.exe").native());
  ASSERT_TRUE(tool);
  EXPECT_EQ((destination / L"SUB" / L"new" / L"tool.Exe").native(),
            reader.findInverse(tool->target));
}

TEST_F(StaticDirectoryLinkTest, PublishedCreateTargetMergesNewModulesWithoutLosingFiles)
{
  const auto sub = destination / L"sub";
  ASSERT_TRUE(scanfs::create_directory(overwrite));
  ASSERT_TRUE(std::ofstream(first / L"sub" / L"first.txt").good());
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(first.c_str(), destination.c_str(),
                                              LINKFLAG_RECURSIVE));
  constexpr auto flags = LINKFLAG_RECURSIVE | LINKFLAG_CREATETARGET;
  ASSERT_TRUE(
      usvfsVirtualLinkDirectoryStatic(overwrite.c_str(), destination.c_str(), flags));
  auto reader = publish();
  EXPECT_EQ((overwrite / L"sub" / L"generated.ini").native(),
            reader.resolveCreateTarget((sub / L"generated.ini").native()));
  ASSERT_TRUE(scanfs::create_directory(overwrite / L"sub"));
  ASSERT_TRUE(std::ofstream(overwrite / L"sub" / L"runtime.dll").good());
  ASSERT_TRUE(
      usvfsVirtualLinkDirectoryStatic(overwrite.c_str(), destination.c_str(), flags));
  const auto updated = reader.findNode(sub.native());
  ASSERT_TRUE(updated);
  EXPECT_NE(0, updated->flags & ush::VFS_FLAG_CREATETARGET);
  EXPECT_EQ((overwrite / L"sub").wstring() + L"\\", updated->target);
  EXPECT_TRUE(reader.findNode((sub / L"first.txt").native()));
  EXPECT_TRUE(reader.findNode((sub / L"runtime.dll").native()));
  EXPECT_EQ((sub / L"runtime.dll").native(),
            reader.findInverse((overwrite / L"sub" / L"runtime.dll").native()));
}

TEST_F(StaticDirectoryLinkTest, NonRecursiveLinkOnlyMapsRootAndLaterScanMergesChildren)
{
  ASSERT_TRUE(std::ofstream(first / L"sub" / L"file.txt").good());
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(first.c_str(), destination.c_str(), 0));
  auto reader    = publish();
  const auto dir = reader.findNode(destination.native());
  ASSERT_TRUE(dir);
  EXPECT_EQ(first.wstring() + L"\\", dir->target);
  EXPECT_FALSE(reader.findNode((destination / L"sub").native()));
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(first.c_str(), destination.c_str(),
                                              LINKFLAG_RECURSIVE));
  EXPECT_TRUE(reader.findNode((destination / L"sub" / L"file.txt").native()));
}

TEST_F(StaticDirectoryLinkTest, RejectsExistingFileInPlaceOfNestedDirectory)
{
  ASSERT_TRUE(usvfsVirtualLinkDirectoryStatic(first.c_str(), destination.c_str(), 0));
  ASSERT_TRUE(usvfsVirtualLinkFile(REAL_FILEW, (destination / L"sub").c_str(), 0));
  const BOOL linked = usvfsVirtualLinkDirectoryStatic(
      first.c_str(), destination.c_str(), LINKFLAG_RECURSIVE);
  const DWORD error = ::GetLastError();
  EXPECT_FALSE(linked);
  EXPECT_EQ(ERROR_INVALID_DATA, error);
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
  test::TemporaryDirectory source{L"usvfs_short_link_"};
  ASSERT_TRUE(std::ofstream(source.root / L"linked.ini").good());
  constexpr LPCWSTR LINK_NAME = L"\\usvfs_short_name_link";

  ASSERT_EQ(TRUE, usvfsVirtualLinkDirectoryStatic(source.root.c_str(),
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
}  // namespace
