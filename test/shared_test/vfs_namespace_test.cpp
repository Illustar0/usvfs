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

#include <algorithm>
#include <array>
#include <barrier>
#include <thread>

#include <gtest/gtest.h>
#include <vfs_namespace.h>

namespace
{
using usvfs::shared::VFS_FLAG_CREATETARGET;
using usvfs::shared::VfsNamespace;

class VfsNamespaceTest : public testing::Test
{
protected:
  const std::string instance =
      "usvfs_namespace_" + std::to_string(::GetCurrentProcessId());
  VfsNamespace host = VfsNamespace::createHost(instance);

  VfsNamespace attach()
  {
    const auto publication = host.ensurePublished();
    return VfsNamespace::openAttached(instance, publication.session,
                                      publication.generation);
  }
};

class ConcurrentNamespaceTest : public VfsNamespaceTest
{
protected:
  static constexpr size_t rounds = 32;
  static constexpr std::array targets{L"first", L"second", L"third", L"fourth"};
  using Results = std::array<bool, targets.size()>;

  static std::wstring pathFor(size_t round)
  {
    return L"Data/file" + std::to_wstring(round);
  }

  auto race(auto mutate)
  {
    VfsNamespace writers[]{attach(), attach(), attach(), attach()};
    std::barrier start(targets.size());
    std::array<Results, rounds> results{};
    std::array<std::jthread, targets.size()> threads;
    for (size_t index = 0; index < threads.size(); ++index) {
      threads[index] = std::jthread([&, index] {
        for (size_t round = 0; round < rounds; ++round) {
          const auto path = pathFor(round);
          start.arrive_and_wait();
          results[round][index] = mutate(writers[index], path, index);
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    return results;
  }
};

TEST_F(ConcurrentNamespaceTest, OnlyTheVisibleFileWriterSucceedsWithoutOverwrite)
{
  const auto results = race([](VfsNamespace& writer, const auto& path, size_t index) {
    return writer.addFile(path, targets[index], 0, false);
  });
  for (size_t round = 0; round < rounds; ++round) {
    SCOPED_TRACE(round);
    const auto& successes = results[round];
    EXPECT_EQ(1, std::ranges::count(successes, true));
    const auto node = host.findNode(pathFor(round));
    ASSERT_TRUE(node);
    for (size_t index = 0; index < targets.size(); ++index) {
      EXPECT_EQ(successes[index], node->target == targets[index]);
    }
  }
}

TEST_F(ConcurrentNamespaceTest, OnlyTheVisibleInverseWriterSucceedsWithoutOverwrite)
{
  const auto results = race([](VfsNamespace& writer, const auto& path, size_t index) {
    return writer.setInverse(path, targets[index], false);
  });
  for (size_t round = 0; round < rounds; ++round) {
    SCOPED_TRACE(round);
    const auto& successes = results[round];
    EXPECT_EQ(1, std::ranges::count(successes, true));
    const auto inverse = host.findInverse(pathFor(round));
    ASSERT_TRUE(inverse);
    for (size_t index = 0; index < targets.size(); ++index) {
      EXPECT_EQ(successes[index], *inverse == targets[index]);
    }
  }
}

TEST_F(ConcurrentNamespaceTest, OnlyOneWriterCanRemoveTheExpectedMapping)
{
  for (size_t round = 0; round < rounds; ++round) {
    ASSERT_TRUE(host.addFile(pathFor(round), L"original"));
  }
  const auto results = race([](VfsNamespace& writer, const auto& path, size_t) {
    return writer.removeMapping(path, L"original");
  });
  for (size_t round = 0; round < rounds; ++round) {
    SCOPED_TRACE(round);
    EXPECT_EQ(1, std::ranges::count(results[round], true));
    EXPECT_FALSE(host.findNode(pathFor(round)));
  }
}

TEST_F(ConcurrentNamespaceTest, ConditionalRemoversPreserveAConcurrentReplacement)
{
  for (size_t round = 0; round < rounds; ++round) {
    ASSERT_TRUE(host.addFile(pathFor(round), L"original"));
  }
  const auto results = race([](VfsNamespace& writer, const auto& path, size_t index) {
    return index == 0 ? writer.addFile(path, L"replacement")
                      : writer.removeMapping(path, L"original");
  });
  for (size_t round = 0; round < rounds; ++round) {
    SCOPED_TRACE(round);
    const auto& successes = results[round];
    EXPECT_TRUE(successes.front());
    EXPECT_LE(std::count(successes.begin() + 1, successes.end(), true), 1);
    const auto node = host.findNode(pathFor(round));
    ASSERT_TRUE(node);
    EXPECT_EQ(L"replacement", node->target);
  }
}

TEST_F(ConcurrentNamespaceTest, MappedDeletionCannotTombstoneAConcurrentReplacement)
{
  for (size_t round = 0; round < rounds; ++round) {
    ASSERT_TRUE(host.addFile(pathFor(round), L"original"));
  }
  const auto results = race([](VfsNamespace& writer, const auto& path, size_t index) {
    if (index == 0) {
      return writer.addFile(path, L"replacement");
    }
    return writer.removeWithTombstone(path, L"original");
  });
  for (size_t round = 0; round < rounds; ++round) {
    SCOPED_TRACE(round);
    const auto& successes = results[round];
    EXPECT_TRUE(successes.front());
    EXPECT_LE(std::count(successes.begin() + 1, successes.end(), true), 1);
    const auto path = pathFor(round);
    EXPECT_FALSE(host.findTombstone(path));
    const auto node = host.findNode(path);
    ASSERT_TRUE(node);
    EXPECT_EQ(L"replacement", node->target);
  }
}

TEST_F(ConcurrentNamespaceTest, PhysicalDeletionCannotTombstoneAConcurrentMapping)
{
  ASSERT_TRUE(host.addDirectory(L"Data", L"output", VFS_FLAG_CREATETARGET));
  const auto results = race([](VfsNamespace& writer, const auto& path, size_t index) {
    if (index == 0) {
      return writer.removeWithTombstone(path);
    }
    return writer.addFile(path, L"replacement");
  });
  for (size_t round = 0; round < rounds; ++round) {
    SCOPED_TRACE(round);
    const auto& successes = results[round];
    EXPECT_EQ(0, std::count(successes.begin() + 1, successes.end(), false));
    const auto path = pathFor(round);
    EXPECT_FALSE(host.findTombstone(path));
    const auto node = host.findNode(path);
    ASSERT_TRUE(node);
    EXPECT_EQ(L"replacement", node->target);
  }
}

enum class NamespaceMode
{
  Staging,
  PublishedHost,
  Attached
};

class NamespaceStructureTest : public VfsNamespaceTest,
                               public testing::WithParamInterface<NamespaceMode>
{
protected:
  void checkNamespace(auto scenario)
  {
    if (GetParam() == NamespaceMode::Attached) {
      auto attached = attach();
      ASSERT_NO_FATAL_FAILURE(scenario(attached));
      return;
    }
    if (GetParam() == NamespaceMode::PublishedHost) {
      host.ensurePublished();
    }
    ASSERT_NO_FATAL_FAILURE(scenario(host));
  }
};

TEST_P(NamespaceStructureTest, FileCannotReplaceDirectoryUntilLastChildIsRemoved)
{
  ASSERT_TRUE(host.addDirectory(L"Data", L"original"));
  ASSERT_TRUE(host.addFile(L"Data/base", L"first"));
  ASSERT_NO_FATAL_FAILURE(checkNamespace([](VfsNamespace& tree) {
    EXPECT_FALSE(tree.addFile(L"DATA", L"replacement"));
    const auto directory = tree.findNode(L"Data");
    ASSERT_TRUE(directory);
    EXPECT_EQ(L"original", directory->target);
    const auto child = tree.findNode(L"Data/base");
    ASSERT_TRUE(child);
    EXPECT_EQ(L"first", child->target);

    ASSERT_TRUE(tree.addFile(L"Data/added", L"second"));
    ASSERT_TRUE(tree.removeMapping(L"Data/base"));
    EXPECT_FALSE(tree.addFile(L"Data", L"replacement"));
    EXPECT_TRUE(tree.findNode(L"Data/added"));
    ASSERT_TRUE(tree.removeMapping(L"Data/added"));
    EXPECT_TRUE(tree.addFile(L"Data", L"replacement"));
    const auto file = tree.findNode(L"Data");
    ASSERT_TRUE(file);
    EXPECT_EQ(L"replacement", file->target);
    EXPECT_FALSE(tree.listDirectoryChildren(L"Data"));
  }));
}

TEST_P(NamespaceStructureTest, FilesBlockDescendantsButAllowReplacement)
{
  ASSERT_TRUE(host.addFile(L"Data/file", L"original"));
  ASSERT_NO_FATAL_FAILURE(checkNamespace([](VfsNamespace& tree) {
    EXPECT_FALSE(tree.addFile(L"data/FILE/sub/child", L"blocked"));
    EXPECT_FALSE(tree.addDirectory(L"Data/file/sub", L"blocked"));
    EXPECT_FALSE(tree.findNode(L"Data/file/sub"));
    EXPECT_FALSE(tree.addFile(L"Data/file", L"blocked", 0, false));
    const auto original = tree.findNode(L"Data/file");
    ASSERT_TRUE(original);
    EXPECT_EQ(L"original", original->target);

    EXPECT_TRUE(tree.addFile(L"Data/file", L"replacement"));
    const auto replaced = tree.findNode(L"Data/file");
    ASSERT_TRUE(replaced);
    EXPECT_EQ(L"replacement", replaced->target);
    EXPECT_FALSE(tree.addFile(L"Data/file/child", L"blocked"));
    ASSERT_TRUE(tree.addDirectory(L"Data/file", L"directory"));
    EXPECT_TRUE(tree.addFile(L"Data/file/child", L"allowed"));
    EXPECT_TRUE(tree.findNode(L"Data/file/child"));
  }));
}

INSTANTIATE_TEST_SUITE_P(WriteModes, NamespaceStructureTest,
                         testing::Values(NamespaceMode::Staging,
                                         NamespaceMode::PublishedHost,
                                         NamespaceMode::Attached));

class DirectoryMergeTest : public NamespaceStructureTest
{};

TEST_P(DirectoryMergeTest, NestedConflictPreservesTombstoneAndInverse)
{
  ASSERT_TRUE(host.addDirectory(L"Data", L"original"));
  ASSERT_TRUE(host.addFile(L"Data/sub", L"blocker"));
  ASSERT_TRUE(host.addTombstone(L"Data/root_sibling.dll", L"deleted"));
  ASSERT_TRUE(host.setInverse(L"mod/root_sibling.dll", L"previous"));
  usvfs::shared::ScannedDirectory root{L"mod", L"mod", L"Data"};
  root.files.push_back({L"root_sibling.dll", true});
  root.directories.push_back({LR"(mod\sub)", LR"(mod\sub)", LR"(Data\sub)"});

  checkNamespace([&](VfsNamespace& tree) {
    EXPECT_EQ(ERROR_INVALID_DATA, tree.mergeDirectory(root, {}));

    EXPECT_FALSE(tree.findNode(L"Data/root_sibling.dll"));
    EXPECT_EQ(L"deleted", tree.findTombstone(L"Data/root_sibling.dll"));
    EXPECT_EQ(L"previous", tree.findInverse(L"mod/root_sibling.dll"));
    const auto blocker = tree.findNode(L"Data/sub");
    ASSERT_TRUE(blocker);
    EXPECT_EQ(L"blocker", blocker->target);
    EXPECT_EQ(0, blocker->flags);
  });
}

TEST_P(DirectoryMergeTest, FileAncestorBlocksCreateTarget)
{
  ASSERT_TRUE(host.addFile(L"Data/file", L"blocker"));
  const usvfs::shared::ScannedDirectory root{L"mod", L"mod", LR"(Data\file\sub)"};

  checkNamespace([&](VfsNamespace& tree) {
    EXPECT_EQ(ERROR_INVALID_DATA, tree.mergeDirectory(root, {.createTarget = true}));

    EXPECT_FALSE(tree.findNode(root.destinationKey));
    const auto blocker = tree.findNode(L"Data/file");
    ASSERT_TRUE(blocker);
    EXPECT_EQ(L"blocker", blocker->target);
    EXPECT_EQ(0, blocker->flags);
  });
}

std::string namespaceModeName(const testing::TestParamInfo<NamespaceMode>& info)
{
  constexpr std::array names{"Staged", "Published", "Attached"};
  return names[static_cast<size_t>(info.param)];
}

INSTANTIATE_TEST_SUITE_P(WriteModes, DirectoryMergeTest,
                         testing::Values(NamespaceMode::Staging,
                                         NamespaceMode::PublishedHost,
                                         NamespaceMode::Attached),
                         namespaceModeName);

class RecreatedHostTest : public testing::TestWithParam<bool>
{};

TEST_P(RecreatedHostTest, OldReaderAndNewHostKeepIndependentMappings)
{
  const auto instance = "usvfs_recreated_" + std::to_string(::GetCurrentProcessId());
  const auto openPrevious = [&] {
    auto first            = VfsNamespace::createHost(instance);
    const auto generation = GetParam() ? first.ensurePublished().generation : 0u;
    return VfsNamespace::openAttached(instance, first.session(), generation);
  };
  auto previous = openPrevious();
  ASSERT_TRUE(previous.addFile(L"Data/file", L"old"));

  auto current = VfsNamespace::createHost(instance);
  ASSERT_TRUE(current.addFile(L"Data/file", L"new"));
  const auto publication = current.ensurePublished();
  ASSERT_EQ(1u, publication.generation);
  auto reader =
      VfsNamespace::openAttached(instance, publication.session, publication.generation);
  const auto oldFile = previous.findNode(L"Data/file");
  const auto newFile = reader.findNode(L"Data/file");
  ASSERT_TRUE(oldFile);
  ASSERT_TRUE(newFile);
  EXPECT_EQ(L"old", oldFile->target);
  EXPECT_EQ(L"new", newFile->target);
  ASSERT_TRUE(previous.addFile(L"Data/old", L"only old"));
  ASSERT_TRUE(reader.addFile(L"Data/new", L"only new"));
  EXPECT_FALSE(current.findNode(L"Data/old"));
  EXPECT_FALSE(previous.findNode(L"Data/new"));
  EXPECT_TRUE(current.findNode(L"Data/new"));
}

INSTANTIATE_TEST_SUITE_P(PreviousSession, RecreatedHostTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Published" : "Early";
                         });

TEST_F(VfsNamespaceTest, EarlyAttachmentCannotSeeStagedFiles)
{
  auto early = VfsNamespace::openAttached(instance, host.session(), 0);
  ASSERT_TRUE(early.addFile(L"early", L"before publication"));
  EXPECT_TRUE(early.findNode(L"early"));
  ASSERT_TRUE(host.addFile(L"staged", L"target"));
  EXPECT_TRUE(host.findNode(L"staged"));
  EXPECT_FALSE(early.findNode(L"staged"));
}

TEST_F(VfsNamespaceTest, RepeatedPublicationKeepsTheSameGeneration)
{
  ASSERT_TRUE(host.addFile(L"file", L"target"));
  ASSERT_EQ(1u, host.ensurePublished().generation);
  EXPECT_EQ(1u, host.ensurePublished().generation);
}

TEST_F(VfsNamespaceTest, ReaderListsAllStagedChildrenIgnoringDirectoryCase)
{
  ASSERT_TRUE(host.addDirectory(L"C:/temp", L"D:/Output"));
  for (wchar_t first = L'a'; first <= L'z'; ++first) {
    for (wchar_t second = L'a'; second <= L'z'; ++second) {
      ASSERT_TRUE(host.addChildFile(L"C:/temp", std::wstring{first, second}, L"gaga"));
    }
  }
  auto reader        = attach();
  const auto entries = reader.listDirectoryChildren(L"c:/TEMP");
  ASSERT_TRUE(entries);
  EXPECT_EQ(26u * 26u, entries->size());
  for (const auto path : {L"C:/temp/aa", L"C:/temp/az"}) {
    const auto node = reader.findNode(path);
    ASSERT_TRUE(node);
    EXPECT_EQ(L"gaga", node->target);
  }
}

TEST_F(VfsNamespaceTest, OnlyTheDeletingHostRecreatesAtTheOriginalTarget)
{
  ASSERT_TRUE(host.addDirectory(L"C:/temp", L"D:\\Output", VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(host.addTombstone(L"C:/temp/deleted", L"D:\\deleted"));
  auto reader = attach();
  EXPECT_EQ(L"D:\\deleted", reader.findTombstone(L"c:/TEMP/DELETED"));
  EXPECT_EQ(L"D:\\deleted", host.findRecreateTarget(L"C:/temp/deleted"));
  EXPECT_FALSE(reader.findRecreateTarget(L"C:/temp/deleted"));
  EXPECT_EQ(L"D:\\Output\\deleted", reader.resolveCreateTarget(L"C:/temp/deleted"));
  EXPECT_EQ(L"D:\\Output\\new", reader.resolveCreateTarget(L"C:/temp/new"));
}

TEST_F(VfsNamespaceTest, MappedDeletionRequiresTheExpectedTargetAndGrantsOwnership)
{
  constexpr auto path = L"Data/mapped.ini";
  ASSERT_TRUE(host.addDirectory(L"Data", L"output", VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(host.addFile(path, L"original"));
  auto other = attach();
  EXPECT_FALSE(other.removeWithTombstone(path, L"stale"));
  EXPECT_FALSE(host.findTombstone(path));
  ASSERT_TRUE(other.removeWithTombstone(path, L"original"));
  EXPECT_FALSE(host.findNode(path));
  EXPECT_EQ(L"original", host.findTombstone(path));
  EXPECT_FALSE(host.findRecreateTarget(path));
  EXPECT_EQ(L"original", other.findRecreateTarget(path));
}

TEST_F(VfsNamespaceTest, PhysicalDeletionRequiresAnUnmappedPathUnderACreateTarget)
{
  constexpr auto path = L"Data/physical.ini";
  auto other          = attach();
  EXPECT_FALSE(other.removeWithTombstone(path));
  EXPECT_FALSE(host.findTombstone(path));
  ASSERT_TRUE(host.addDirectory(L"Data", L"output", VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(other.removeWithTombstone(path));
  EXPECT_EQ(path, host.findTombstone(path));
  EXPECT_EQ(path, other.findRecreateTarget(path));
  ASSERT_TRUE(host.addFile(path, L"replacement"));
  EXPECT_FALSE(other.removeWithTombstone(path));
  EXPECT_FALSE(host.findTombstone(path));
  const auto node = host.findNode(path);
  ASSERT_TRUE(node);
  EXPECT_EQ(L"replacement", node->target);
}

TEST_F(VfsNamespaceTest, OnlyTheLatestDeleterCanRecreateAtTheSameTarget)
{
  constexpr auto path   = L"Data/plugin.ini";
  constexpr auto target = LR"(D:\Mod\plugin.ini)";
  ASSERT_TRUE(host.addDirectory(L"Data", LR"(D:\Output)", VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(host.addFile(path, target));
  ASSERT_TRUE(host.removeWithTombstone(path, target));
  auto other = attach();
  ASSERT_EQ(target, host.findRecreateTarget(path));
  EXPECT_FALSE(other.findRecreateTarget(path));

  ASSERT_TRUE(other.addFile(path, target));
  ASSERT_TRUE(other.removeWithTombstone(path, target));

  EXPECT_EQ(target, host.findTombstone(path));
  EXPECT_FALSE(host.findRecreateTarget(path));
  EXPECT_EQ(LR"(D:\Output\plugin.ini)", host.resolveCreateTarget(path));
  EXPECT_EQ(target, other.findRecreateTarget(path));
}

TEST_F(VfsNamespaceTest, ReaderSeesTombstonesAddedAfterPublication)
{
  auto reader = attach();
  ASSERT_TRUE(host.addTombstone(L"C:/temp/from_host", L"D:\\from_host"));
  EXPECT_EQ(L"D:\\from_host", reader.findTombstone(L"c:/TEMP/FROM_HOST"));
}

TEST_F(VfsNamespaceTest, ChildTombstoneSurvivesAnAbsentOrRemovedParent)
{
  auto reader          = attach();
  constexpr auto child = L"Data/sub/deleted.ini";
  ASSERT_TRUE(host.addTombstone(child, L"original"));
  EXPECT_FALSE(reader.findNode(L"Data"));
  EXPECT_EQ(L"original", reader.findTombstone(child));

  ASSERT_TRUE(host.addDirectory(L"Data", L"directory"));
  ASSERT_TRUE(host.addFile(L"Data/sub/live.ini", L"live"));
  ASSERT_TRUE(host.removeMapping(L"Data"));
  EXPECT_FALSE(reader.findNode(L"Data"));
  EXPECT_EQ(L"original", reader.findTombstone(child));
  ASSERT_TRUE(host.addDirectory(L"Data", L"new directory"));
  EXPECT_FALSE(reader.findNode(L"Data/sub"));
  EXPECT_EQ(L"original", reader.findTombstone(child));
}

TEST_F(VfsNamespaceTest, ReplacingAnEmptyDirectoryWithAFileClearsChildTombstones)
{
  constexpr auto child = L"Data/deleted.ini";
  ASSERT_TRUE(host.addDirectory(L"Data", L"directory"));
  auto reader = attach();
  ASSERT_TRUE(host.addTombstone(child, L"original"));
  ASSERT_EQ(L"original", reader.findTombstone(child));

  ASSERT_TRUE(host.addFile(L"Data", L"file"));
  EXPECT_FALSE(reader.findTombstone(child));
  ASSERT_TRUE(host.addDirectory(L"Data", L"new directory"));
  EXPECT_FALSE(reader.findTombstone(child));
}

TEST_F(VfsNamespaceTest, ReplacementClearsTheReadersTombstone)
{
  ASSERT_TRUE(host.addFile(L"C:/temp/aa", L"gaga"));
  auto reader = attach();
  EXPECT_FALSE(reader.removeMapping(L"C:/temp/aa", L"other"));
  ASSERT_TRUE(reader.removeMapping(L"C:/temp/aa", L"GAGA"));
  ASSERT_TRUE(reader.addTombstone(L"C:/temp/aa", L"D:\\gaga"));
  EXPECT_FALSE(host.findNode(L"C:/temp/aa"));
  EXPECT_EQ(L"D:\\gaga", host.findTombstone(LR"(c:\TEMP\AA)"));
  ASSERT_TRUE(host.addFile(L"C:/temp/AA", L"replacement"));
  EXPECT_FALSE(reader.findTombstone(L"C:/temp/aa"));
  const auto replacement = reader.findNode(L"c:/temp/aa");
  ASSERT_TRUE(replacement);
  EXPECT_EQ(L"replacement", replacement->target);
}

TEST_F(VfsNamespaceTest, ClearingHostLeavesPreviousReadersOnTheirGeneration)
{
  ASSERT_TRUE(host.addFile(L"C:/temp/aa", L"first"));
  ASSERT_TRUE(host.addTombstone(L"C:/temp/deleted", L"D:\\deleted"));
  auto reader = attach();
  host.clear();
  EXPECT_FALSE(host.findNode(L"C:/temp/aa"));
  EXPECT_FALSE(host.findTombstone(L"C:/temp/deleted"));
  ASSERT_TRUE(host.addFile(L"C:/next", L"second"));
  ASSERT_EQ(2u, host.ensurePublished().generation);
  auto fresh = attach();
  EXPECT_TRUE(fresh.findNode(L"C:/next"));
  EXPECT_FALSE(fresh.findTombstone(L"C:/temp/deleted"));
  EXPECT_FALSE(fresh.findNode(L"C:/temp/aa"));
  EXPECT_TRUE(reader.findNode(L"C:/temp/aa"));
}

TEST_F(VfsNamespaceTest, AttachedReaderResolvesNewChildCreateTarget)
{
  ASSERT_TRUE(host.addFile(L"C:/next", L"second"));
  auto reader = attach();
  ASSERT_TRUE(
      host.addChildDirectory(L"C:", L"Extra", L"D:\\Extra", VFS_FLAG_CREATETARGET));
  EXPECT_EQ(L"D:\\Extra\\New", reader.resolveCreateTarget(L"C:/extra/New"));
}
}  // namespace
