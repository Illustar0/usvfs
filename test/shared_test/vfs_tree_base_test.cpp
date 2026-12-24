#include <gtest/gtest.h>
#include <vfs_tree_base.h>

#include <array>
#include <cstring>
#include <vector>

namespace
{
using namespace usvfs::shared;
static_assert(sizeof(BaseSnapshotHeader) == 64 && alignof(BaseSnapshotHeader) == 64);
static_assert(sizeof(BaseNode) == 32 && alignof(BaseNode) == 8);
static_assert(sizeof(InverseEntry) == 16 && alignof(InverseEntry) == 8);

TEST(VfsTreeBaseTest, CopiesBorrowedTargetPartsWithoutNormalizingTheirSpelling)
{
  const TargetPathView split{LR"(\\server\mods/Ä\)", L"Mixed.ESP"};
  EXPECT_EQ(LR"(\\server\mods/Ä\Mixed.ESP)", split.copy());
  EXPECT_EQ(L"single", TargetPathView{L"single"}.copy());
  EXPECT_TRUE(TargetPathView{}.empty());
}

TEST(VfsTreeBaseTest, CanonicalKeysDistinguishUncFromRelativePaths)
{
  EXPECT_EQ(L"C:", normalizeVfsPathKey(L"C:\\"));
  EXPECT_EQ(L"C:", normalizeVfsPathKey(L"C:"));
  EXPECT_EQ(LR"(C:\Games\Data\foo.esp)",
            normalizeVfsPathKey(L"C:/Games/./Data//foo.esp/"));
  EXPECT_EQ(LR"(\\server\share\dir)", normalizeVfsPathKey(L"//server///share/./dir/"));
  EXPECT_EQ(LR"(server\share\dir)", normalizeVfsPathKey(L"server/share/dir"));
  VfsPathComponents parts(L"//server/share/./dir/");
  EXPECT_EQ(L"\\\\", parts.next());
  EXPECT_EQ(L"server", parts.next());
  EXPECT_EQ(L"share", parts.next());
  EXPECT_EQ(L"dir", parts.next());
  EXPECT_TRUE(parts.next().empty());
}

TEST(VfsTreeBaseTest, EmptyTreeHasOnlyRootAndSentinel)
{
  StagingTree tree;
  ASSERT_NE(nullptr, tree.findNode(L""));
  EXPECT_EQ(nullptr, tree.findNode(L"missing"));
  EXPECT_FALSE(tree.resolveCreateTarget(L"C:/missing"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 12);
  ASSERT_TRUE(snapshot);
  const auto& header = snapshot->header();
  EXPECT_EQ(0x31425655u, header.magic);
  EXPECT_EQ(1u, header.version);
  EXPECT_EQ(12u, header.generation);
  EXPECT_EQ(2u, header.nodeCount);
  EXPECT_EQ(1u, header.rootNodeId);
  EXPECT_EQ(1u, header.stringCharCount);
  EXPECT_EQ(64 + 2 * 32 + sizeof(wchar_t), snapshot->bytes().size());
  EXPECT_FALSE(snapshot->nodeAt(0));
  EXPECT_FALSE(snapshot->nodeAt(UINT32_MAX));
  EXPECT_EQ(1u, snapshot->findNodeId(L""));
  const auto root = snapshot->nodeAt(1);
  ASSERT_TRUE(root);
  EXPECT_TRUE(root->name.empty());
  EXPECT_TRUE(root->target.empty());
  EXPECT_EQ(0u, root->childCount);
  EXPECT_EQ(0u, snapshot->findNodeId(L"C:"));
  EXPECT_FALSE(snapshot->findInverse(L"missing"));
  EXPECT_FALSE(snapshot->resolveCreateTarget(L"C:/missing"));
}

TEST(VfsTreeBaseTest, StagingAndSnapshotAgreeOnUtf16PathsAndDummyParents)
{
  StagingTree tree;
  ASSERT_NE(nullptr, tree.addFile(L"C:/Games/./Data//Ärger.esp", L"D:/Ä.esp"));
  ASSERT_NE(nullptr, tree.addFile(L"C:/Games/Data/\U00010428", L"lower"));
  ASSERT_NE(nullptr, tree.addFile(L"C:/Games/Data/\U00010400", L"upper"));
  ASSERT_NE(nullptr, tree.addFile(LR"(\\server\share\mod\plugin.esp)", L"network"));
  ASSERT_NE(nullptr, tree.addFile(L"server/share/mod/plugin.esp", L"relative"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 3);
  ASSERT_TRUE(snapshot);
  const auto check = [&](std::wstring_view path, std::wstring_view target) {
    SCOPED_TRACE(testing::PrintToString(path));
    const auto* staged = tree.findNode(path);
    ASSERT_NE(nullptr, staged);
    const auto decoded = snapshot->nodeAt(snapshot->findNodeId(path));
    ASSERT_TRUE(decoded);
    EXPECT_EQ(staged->name, decoded->name);
    EXPECT_EQ(staged->flags, decoded->flags);
    EXPECT_EQ(target, staged->target);
    EXPECT_EQ(target, decoded->target.copy());
  };
  check(L"C:\\", L"");
  check(L"c:/games/Data/./ärger.ESP", L"D:/Ä.esp");
  check(L"c:/games/Data/\U00010428", L"lower");
  check(L"c:/games/Data/\U00010400", L"upper");
  check(L"//SERVER/share/mod/PLUGIN.esp", L"network");
  check(L"server/share/mod/plugin.esp", L"relative");
  EXPECT_EQ(snapshot->findNodeId(L"C:"), snapshot->findNodeId(L"c:\\"));
  const auto dummy = snapshot->nodeAt(snapshot->findNodeId(L"C:/Games"));
  ASSERT_TRUE(dummy);
  EXPECT_EQ(VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY, dummy->flags);
  EXPECT_EQ(0u, dummy->nearestCreateTargetId);
  EXPECT_EQ(0u, snapshot->findNodeId(L"C:/Games/Data/unknown"));
}

TEST(VfsTreeBaseTest, OverlaysPreserveDirectoryChildrenAndReplaceFileDisplayCase)
{
  StagingTree tree;
  auto* data = tree.addDirectory(L"C:/Data", L"old", 0);
  ASSERT_NE(nullptr, data);
  auto* mod = tree.addChildDirectory(data, L"Mod", L"source");
  ASSERT_NE(nullptr, mod);
  auto* file = tree.addChildFile(mod, L"plugin.esp", L"first");
  ASSERT_NE(nullptr, file);
  EXPECT_EQ(nullptr, tree.addFile(L"c:/data/mod/PLUGIN.ESP", L"second", 0, false));
  EXPECT_EQ(L"plugin.esp", file->name);
  EXPECT_EQ(L"first", file->target);
  EXPECT_EQ(nullptr,
            tree.addDirectory(L"C:/DATA", L"ignored", VFS_FLAG_CREATETARGET, false));
  EXPECT_EQ(L"old", data->target);
  EXPECT_EQ(VFS_FLAG_DIRECTORY, data->flags);
  ASSERT_EQ(data, tree.addDirectory(L"c:/DATA", L"output", VFS_FLAG_CREATETARGET));
  EXPECT_EQ(L"Data", data->name);
  EXPECT_EQ(VFS_FLAG_DIRECTORY | VFS_FLAG_CREATETARGET, data->flags);
  ASSERT_EQ(file, tree.findNode(L"C:/Data/Mod/plugin.esp"));
  ASSERT_EQ(file, tree.addFile(L"C:/Data/Mod/Plugin.ESP", L"second"));
  EXPECT_EQ(L"Plugin.ESP", file->name);
  EXPECT_EQ(nullptr, tree.addChildFile(file, L"bad", L"child"));
  EXPECT_EQ(nullptr, tree.addChildDirectory(data, L"not/a/component", L"bad"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto decoded =
      snapshot->nodeAt(snapshot->findNodeId(L"C:/DATA/MOD/PLUGIN.esp"));
  ASSERT_TRUE(decoded);
  EXPECT_EQ(L"Plugin.ESP", decoded->name);
  EXPECT_EQ(L"second", decoded->target.copy());
  EXPECT_EQ(snapshot->findNodeId(L"C:/Data"), decoded->nearestCreateTargetId);
}

TEST(VfsTreeBaseTest, ResolvesDeepestCreateTargetThroughExistingAndMissingDirectories)
{
  StagingTree tree;
  ASSERT_NE(nullptr,
            tree.addDirectory(L"C:/Data", L"D:\\Outer\\", VFS_FLAG_CREATETARGET));
  ASSERT_NE(nullptr, tree.addDirectory(L"C:/Data/Textures", L"unrelated"));
  ASSERT_NE(nullptr, tree.addDirectory(L"C:/Data/Textures/HD", L"E:\\Inner",
                                       VFS_FLAG_CREATETARGET));
  ASSERT_NE(nullptr, tree.addFile(L"C:/Data/Textures/HD/Old.dds", L"old"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto check = [&](std::wstring_view path, std::wstring_view expected) {
    EXPECT_EQ(expected, tree.resolveCreateTarget(path));
    EXPECT_EQ(expected, snapshot->resolveCreateTarget(path));
  };
  check(L"C:/Data", L"D:\\Outer\\");
  check(L"C:/Data/Textures", LR"(D:\Outer\Textures)");
  check(L"c:/Data/Textures//./New/file.dds", LR"(D:\Outer\Textures\New\file.dds)");
  check(L"C:/Data/Textures/hd", L"E:\\Inner");
  check(L"C:/Data/Textures/hd/New/file.dds", LR"(E:\Inner\New\file.dds)");
  check(L"C:/Data/Textures/hd/Old.dds", L"E:\\Inner\\Old.dds");
  EXPECT_FALSE(tree.resolveCreateTarget(L"C:/Unrelated"));
  EXPECT_FALSE(snapshot->resolveCreateTarget(L"C:/Unrelated"));
  const auto inner = snapshot->findNodeId(L"C:/Data/Textures/HD");
  const auto file =
      snapshot->nodeAt(snapshot->findNodeId(L"C:/Data/Textures/HD/Old.dds"));
  ASSERT_TRUE(file);
  EXPECT_EQ(inner, file->nearestCreateTargetId);
  EXPECT_EQ(inner, file->parentId);
}

TEST(VfsTreeBaseTest, EnumeratesSortedChildSlicesWithVisibleDummyFlags)
{
  StagingTree tree;
  for (const auto* name :
       {L"Data/z", L"Data/Ä", L"Data/b", L"Data/A", L"Data/m/leaf"}) {
    ASSERT_NE(nullptr, tree.addFile(name, L"source"));
  }
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto parent = snapshot->findNodeId(L"DATA");
  const auto dir    = snapshot->nodeAt(parent);
  ASSERT_TRUE(dir);
  ASSERT_EQ(5u, dir->childCount);
  std::vector<std::wstring_view> visible;
  std::wstring_view previous;
  uint32_t index = 0;
  snapshot->forEachChild(parent, [&](uint32_t id, const DecodedBaseNode& child) {
    EXPECT_EQ(parent, child.parentId);
    EXPECT_EQ(id, snapshot->childNodeIdAt(*dir, index++));
    EXPECT_TRUE(ntCiLess(previous, child.name));
    previous = child.name;
    if (!(child.flags & VFS_FLAG_DUMMY)) {
      visible.push_back(child.name);
    }
  });
  EXPECT_EQ(dir->childCount, index);
  EXPECT_EQ(0u, snapshot->childNodeIdAt(*dir, index));
  EXPECT_EQ(0u, snapshot->childNodeIdAt(*dir, UINT32_MAX));
  EXPECT_EQ((std::vector<std::wstring_view>{L"A", L"b", L"z", L"Ä"}), visible);
}

TEST(VfsTreeBaseTest, ConditionalRemovalAndClearLeavePublishedSnapshotIntact)
{
  StagingTree tree;
  ASSERT_NE(nullptr, tree.addFile(L"C:/data/file", L"D:\\Mod\\File"));
  ASSERT_TRUE(tree.setInverse(L"D:/Mod/File", L"C:/data/file"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  EXPECT_FALSE(tree.removeNode(L"C:/Data/File", L"other"));
  EXPECT_TRUE(tree.removeNode(L"C:/Data/File", L"d:/mod/./file"));
  EXPECT_FALSE(tree.removeNode(L"C:/Data/File"));
  EXPECT_EQ(nullptr, tree.findNode(L"C:/Data/File"));
  tree.clear();
  EXPECT_EQ(nullptr, tree.findNode(L"C:"));
  EXPECT_FALSE(tree.findInverse(L"D:/Mod/File"));
  EXPECT_NE(0u, snapshot->findNodeId(L"C:/Data/File"));
  EXPECT_EQ(L"C:/data/file", snapshot->findInverse(L"D:/Mod/File"));
}

TEST(VfsTreeBaseTest, InverseLookupUsesTheNormalizedFoldedKey)
{
  StagingTree tree;
  ASSERT_TRUE(tree.setInverse(LR"(C:\Windows\Notepad.exe)", L"initial"));
  EXPECT_FALSE(tree.setInverse(L"c:/windows/notepad.exe", L"ignored", false));
  EXPECT_EQ(L"initial", tree.findInverse(L"C:/Windows/Notepad.exe"));
  ASSERT_TRUE(tree.setInverse(L"C:/windows/notepad.exe", L"virtual"));
  ASSERT_TRUE(tree.setInverse(L"D:/Z.dll", L"last"));
  ASSERT_TRUE(tree.setInverse(L"//Server/Share/Ä.dll", L"network"));
  ASSERT_TRUE(tree.setInverse(L"server/share/Ä.dll", L"relative"));
  ASSERT_TRUE(tree.setInverse(L"C:/win", L"prefix"));
  ASSERT_TRUE(tree.setInverse(L"C:/win!", L"punctuation"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 3);
  ASSERT_TRUE(snapshot);
  const auto check = [&](std::wstring_view path, std::wstring_view expected) {
    EXPECT_EQ(expected, tree.findInverse(path));
    EXPECT_EQ(expected, snapshot->findInverse(path));
  };
  check(L"C:/windows/./NOTEPAD.exe", L"virtual");
  check(LR"(c:\WINDOWS\\notepad.exe)", L"virtual");
  check(L"c:/Win/", L"prefix");
  check(L"C:/Win!", L"punctuation");
  check(LR"(\\server\share\ä.dll)", L"network");
  check(L"SERVER/share/ä.dll", L"relative");
  check(L"d:/z.DLL", L"last");
  EXPECT_FALSE(snapshot->findInverse(L"C:/Windows/Notepad"));
  EXPECT_FALSE(snapshot->findInverse(L"C:/Win!/extra"));
}

TEST(VfsTreeBaseTest, NamedProducerAndReaderHaveReadOnlyPagesAndExactLogicalSizes)
{
  const auto name =
      L"Local\\usvfs_base_test_" + std::to_wstring(::GetCurrentProcessId());
  StagingTree tree;
  ASSERT_NE(nullptr, tree.addFile(L"C:/Data/mod.esp", L"target"));
  auto producer = BaseSnapshot::compile(tree, name.c_str(), 27);
  ASSERT_TRUE(producer);
  EXPECT_FALSE(BaseSnapshot::compile(tree, name.c_str(), 28));
  EXPECT_FALSE(BaseSnapshot::openReadOnly(name.c_str(), 28));
  auto reader = BaseSnapshot::openReadOnly(name.c_str(), 27);
  ASSERT_TRUE(reader);
  for (const auto* snapshot : {&*producer, &*reader}) {
    MEMORY_BASIC_INFORMATION region{};
    ASSERT_NE(0u, ::VirtualQuery(snapshot->bytes().data(), &region, sizeof(region)));
    EXPECT_EQ(PAGE_READONLY, region.Protect);
    EXPECT_EQ(snapshot->header().totalBytes, snapshot->bytes().size());
    EXPECT_EQ(producer->bytes().size(), snapshot->bytes().size());
  }
  producer.reset();
  const auto file = reader->nodeAt(reader->findNodeId(L"c:/data/MOD.ESP"));
  ASSERT_TRUE(file);
  EXPECT_EQ(L"target", file->target.copy());
  reader.reset();
  EXPECT_FALSE(BaseSnapshot::openReadOnly(name.c_str()));
}

TEST(VfsTreeBaseTest, FindsEveryChildAndInverseAcrossMultiplePages)
{
  StagingTree tree;
  auto* parent = tree.addDirectory(L"Data", L"source");
  ASSERT_NE(nullptr, parent);
  for (unsigned index = 0; index < 257; ++index) {
    const auto name   = std::to_wstring(index) + L".dll";
    const auto source = L"D:/Mods/" + name;
    ASSERT_NE(nullptr, tree.addChildFile(parent, name, source));
    ASSERT_TRUE(tree.setInverse(source, L"Data/" + name));
  }
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  for (unsigned index = 0; index < 257; ++index) {
    const auto name = std::to_wstring(index) + L".dll";
    const auto file = snapshot->nodeAt(snapshot->findNodeId(L"DATA/" + name));
    ASSERT_TRUE(file) << index;
    EXPECT_EQ(L"D:/Mods/" + name, file->target.copy());
    EXPECT_EQ(L"Data/" + name, snapshot->findInverse(L"d:/mods//./" + name));
  }
}

TEST(VfsTreeBaseTest, PreservesTargetSpellingForMatchingRenamedAndCaseDistinctFiles)
{
  StagingTree tree;
  ASSERT_TRUE(tree.addFile(L"Mix.esp", LR"(\\server\Mods/Ä\Mix.esp)"));
  ASSERT_TRUE(tree.addFile(L"alias", L"D:/Files/renamed"));
  ASSERT_TRUE(tree.addFile(L"case", L"D:/Files/Case"));
  ASSERT_TRUE(tree.addFile(L"tail", L"D:/Files/longtail"));
  ASSERT_TRUE(tree.addDirectory(L"Folder", L"D:/Files/Folder", VFS_FLAG_CREATETARGET));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto file = snapshot->nodeAt(snapshot->findNodeId(L"mix.ESP"));
  ASSERT_TRUE(file);
  EXPECT_EQ(L"Mix.esp", file->name);
  EXPECT_EQ(LR"(\\server\Mods/Ä\Mix.esp)", file->target.copy());
  for (const auto path : {L"alias", L"case", L"tail", L"Folder"}) {
    const auto node = snapshot->nodeAt(snapshot->findNodeId(path));
    ASSERT_TRUE(node);
    SCOPED_TRACE(path);
    EXPECT_EQ(tree.findNode(path)->target, node->target.copy());
  }
  EXPECT_EQ(tree.resolveCreateTarget(L"Folder/new"),
            snapshot->resolveCreateTarget(L"Folder/new"));
}

TEST(VfsTreeBaseTest, PreservesParentSpellingAcrossUnrelatedVirtualDirectories)
{
  StagingTree tree;
  const std::wstring prefix = LR"(D:\Mods\Ä\)";
  ASSERT_TRUE(tree.addDirectory(L"Data", prefix, VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(tree.addFile(L"Data/a", prefix + L"a"));
  ASSERT_TRUE(tree.addFile(L"Other/b", prefix + L"b"));
  ASSERT_TRUE(tree.addFile(L"Data/c", LR"(D:\mods\Ä\c)"));
  ASSERT_TRUE(tree.addFile(L"Data/d", LR"(D:\Mods\Ä/d)"));
  ASSERT_TRUE(tree.addFile(L"Data/alias", prefix + L"real"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto directory = snapshot->nodeAt(snapshot->findNodeId(L"Data"));
  ASSERT_TRUE(directory);
  EXPECT_EQ(prefix, directory->target.copy());
  for (const auto path : {L"Data/a", L"Other/b", L"Data/c", L"Data/d", L"Data/alias"}) {
    SCOPED_TRACE(path);
    const auto file = snapshot->nodeAt(snapshot->findNodeId(path));
    ASSERT_TRUE(file);
    const auto& target = tree.findNode(path)->target;
    EXPECT_EQ(target, file->target.copy());
  }
  EXPECT_EQ(prefix + L"new", snapshot->resolveCreateTarget(L"Data/new"));
}

TEST(VfsTreeBaseTest, ChecksFullTargetLengthBeforeSplittingOffFileName)
{
  StagingTree tree;
  std::wstring target(UINT16_MAX - 2, L'x');
  target += L"/Z";
  ASSERT_TRUE(tree.addFile(L"Z", target));
  auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto file = snapshot->nodeAt(snapshot->findNodeId(L"Z"));
  ASSERT_TRUE(file);
  EXPECT_EQ(target, file->target.copy());
  ASSERT_TRUE(tree.addFile(L"Z", L"/" + target));
  EXPECT_FALSE(BaseSnapshot::compile(tree, nullptr, 1));
}

TEST(VfsTreeBaseTest, RejectsOversizedIndividualStringsBeforeNarrowing)
{
  StagingTree tree;
  std::wstring text(UINT16_MAX, L'x');
  ASSERT_NE(nullptr, tree.addFile(text, text));
  ASSERT_TRUE(tree.setInverse(text, text));
  ASSERT_TRUE(BaseSnapshot::compile(tree, nullptr, 1));
  text.push_back(L'x');
  tree.clear();
  ASSERT_NE(nullptr, tree.addFile(text, L""));
  EXPECT_FALSE(BaseSnapshot::compile(tree, nullptr, 1));
  tree.clear();
  ASSERT_NE(nullptr, tree.addFile(L"file", text));
  EXPECT_FALSE(BaseSnapshot::compile(tree, nullptr, 1));
  tree.clear();
  ASSERT_TRUE(tree.setInverse(text, L"virtual"));
  EXPECT_FALSE(BaseSnapshot::compile(tree, nullptr, 1));
  tree.clear();
  ASSERT_TRUE(tree.setInverse(L"physical", text));
  EXPECT_FALSE(BaseSnapshot::compile(tree, nullptr, 1));
}

TEST(VfsTreeBaseTest, RejectsTruncationMisalignmentAndWrongGeneration)
{
  StagingTree tree;
  ASSERT_NE(nullptr, tree.addFile(L"file", L"target"));
  ASSERT_TRUE(tree.setInverse(L"source", L"virtual"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 42);
  ASSERT_TRUE(snapshot);
  const auto bytes = snapshot->bytes();
  ASSERT_TRUE(BaseSnapshotView::open(bytes, 42));
  EXPECT_FALSE(BaseSnapshotView::open(bytes, 41));
  EXPECT_FALSE(BaseSnapshotView::open(bytes.first(63)));
  EXPECT_FALSE(BaseSnapshotView::open(bytes.first(bytes.size() - 1)));
  EXPECT_FALSE(BaseSnapshotView::open(bytes.subspan(1)));
}

TEST(VfsTreeBaseTest, RejectsInvalidTableLayouts)
{
  StagingTree tree;
  ASSERT_NE(nullptr, tree.addFile(L"file", L"target"));
  ASSERT_TRUE(tree.setInverse(L"source", L"virtual"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 42);
  ASSERT_TRUE(snapshot);
  const auto bytes = snapshot->bytes();
  alignas(64) std::array<std::byte, 512> storage{};
  ASSERT_LE(bytes.size(), storage.size());
  std::memcpy(storage.data(), bytes.data(), bytes.size());
  const auto reject = [&](const char* corruption, auto mutate) {
    SCOPED_TRACE(corruption);
    auto header = snapshot->header();
    mutate(header);
    std::memcpy(storage.data(), &header, sizeof(header));
    EXPECT_FALSE(BaseSnapshotView::open(storage));
  };
  reject("unknown magic", [](auto& header) {
    ++header.magic;
  });
  reject("unsupported version", [](auto& header) {
    ++header.version;
  });
  reject("sentinel root", [](auto& header) {
    header.rootNodeId = 0;
  });
  reject("oversized node table", [](auto& header) {
    header.nodeCount = UINT32_MAX;
  });
  reject("oversized snapshot", [](auto& header) {
    header.totalBytes = UINT64_MAX;
  });
  reject("missing string pool", [](auto& header) {
    header.stringCharCount = 0;
  });
  reject("misaligned child indices", [](auto& header) {
    ++header.childIndicesByteOffset;
  });
  reject("inverse table outside snapshot", [](auto& header) {
    header.inverseByteOffset = UINT64_MAX;
  });
  reject("strings overlap nodes", [](auto& header) {
    header.stringsByteOffset = header.nodesByteOffset;
  });
}

TEST(VfsTreeBaseTest, RejectsInvalidNamesLinksAndSortOrderBeforeLookup)
{
  StagingTree tree;
  ASSERT_NE(nullptr, tree.addFile(L"a", L"first"));
  ASSERT_NE(nullptr, tree.addFile(L"b", L"second"));
  ASSERT_TRUE(tree.setInverse(L"first", L"a"));
  ASSERT_TRUE(tree.setInverse(L"second", L"b"));
  const auto snapshot = BaseSnapshot::compile(tree, nullptr, 1);
  ASSERT_TRUE(snapshot);
  const auto& header = snapshot->header();
  alignas(64) std::array<std::byte, 512> storage{};
  ASSERT_LE(snapshot->bytes().size(), storage.size());
  const auto reject = [&](const char* corruption, auto mutate) {
    SCOPED_TRACE(corruption);
    std::memcpy(storage.data(), snapshot->bytes().data(), snapshot->bytes().size());
    ASSERT_TRUE(BaseSnapshotView::open(storage));
    auto* nodes = reinterpret_cast<BaseNode*>(storage.data() + header.nodesByteOffset);
    auto* children =
        reinterpret_cast<uint32_t*>(storage.data() + header.childIndicesByteOffset);
    auto* inverse =
        reinterpret_cast<InverseEntry*>(storage.data() + header.inverseByteOffset);
    auto* pool = reinterpret_cast<wchar_t*>(storage.data() + header.stringsByteOffset);
    mutate(nodes, children, inverse, pool);
    EXPECT_FALSE(BaseSnapshotView::open(storage));
  };
  reject("nonempty sentinel string", [](auto, auto, auto, auto pool) {
    pool[0] = L'x';
  });
  reject("unterminated name", [](auto nodes, auto, auto, auto pool) {
    pool[nodes[2].nameCharOffset + nodes[2].nameCharLen] = L'x';
  });
  reject("invalid sentinel target", [](auto nodes, auto, auto, auto) {
    nodes[0].nearestCreateTargetId = UINT32_MAX;
  });
  reject("non-directory root", [](auto nodes, auto, auto, auto) {
    nodes[1].flags = 0;
  });
  reject("target outside pool", [](auto nodes, auto, auto, auto) {
    nodes[2].targetCharOffset = UINT32_MAX;
  });
  reject("file target without a separator", [](auto nodes, auto, auto, auto) {
    nodes[2].targetUsesName = 1;
  });
  reject("root target uses node name", [](auto nodes, auto, auto, auto) {
    nodes[1].targetUsesName = 1;
  });
  reject("invalid parent", [](auto nodes, auto, auto, auto) {
    nodes[2].parentId = UINT32_MAX;
  });
  reject("sibling as create target", [](auto nodes, auto, auto, auto) {
    nodes[2].nearestCreateTargetId = 3;
  });
  reject("oversized child range", [](auto nodes, auto, auto, auto) {
    nodes[1].childCount = UINT32_MAX;
  });
  reject("invalid child index", [](auto, auto children, auto, auto) {
    children[0] = UINT32_MAX;
  });
  reject("unsorted children", [](auto, auto children, auto, auto) {
    std::swap(children[0], children[1]);
  });
  reject("unsorted inverse table", [](auto, auto, auto inverse, auto) {
    std::swap(inverse[0], inverse[1]);
  });
  reject("invalid inverse target", [](auto, auto, auto inverse, auto) {
    inverse[0].virtualTargetCharOffset = UINT32_MAX;
  });
}

}  // namespace
