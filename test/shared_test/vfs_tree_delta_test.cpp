#include <gtest/gtest.h>
#include <vfs_tree_delta.h>

#include <barrier>
#include <cstring>
#include <thread>

namespace
{
using namespace usvfs::shared;

static_assert(sizeof(DeltaLogHeader) == 64 && alignof(DeltaLogHeader) == 64);
static_assert(sizeof(DeltaRecordHeader) == 8 && alignof(DeltaRecordHeader) == 4);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

std::wstring deltaName()
{
  static unsigned sequence = 0;
  return L"Local\\usvfs_delta_test_" + std::to_wstring(::GetCurrentProcessId()) + L"_" +
         std::to_wstring(++sequence);
}

constexpr uint32_t windowBytes = DeltaLogHeader::windowBytes;

void fillFirstWindow(DeltaShm& log, uint32_t remaining)
{
  constexpr uint32_t recordBytes = windowBytes / 8;
  for (unsigned index = 0; index < 8; ++index) {
    const auto bytes = recordBytes - (index ? 0 : sizeof(DeltaLogHeader) + remaining);
    const std::wstring target((bytes - sizeof(DeltaRecordHeader)) / sizeof(wchar_t) - 1,
                              L'x');
    ASSERT_TRUE(log.append(DeltaOp::UpsertFile, L"A", target));
  }
}

TEST(DeltaShmTest, ShortLivedWriterLeavesNewWindowAvailableToOldAndNewReaders)
{
  const auto prefix = deltaName();
  auto host         = DeltaShm::create(prefix.c_str(), 1);
  ASSERT_TRUE(host);
  ASSERT_NO_FATAL_FAILURE(fillFirstWindow(*host, 8));
  auto reader = DeltaShm::openReadOnly(prefix.c_str(), 1);
  ASSERT_TRUE(reader);
  MaterializedDelta early(*reader);
  ASSERT_TRUE(early.replay());
  host.reset();

  std::wstring executable(32768, L'\0');
  const auto length = ::GetModuleFileNameW(nullptr, executable.data(),
                                           static_cast<DWORD>(executable.size()));
  ASSERT_GT(length, 0u);
  ASSERT_LT(length, executable.size());
  executable.resize(length);
  auto commandLine =
      L"\"" + executable + L"\" --append-delta \"" + prefix + L"\" 1 \"B\" \"child\"";
  STARTUPINFOW startup{sizeof(STARTUPINFOW)};
  PROCESS_INFORMATION process{};
  ASSERT_TRUE(::CreateProcessW(executable.c_str(), commandLine.data(), nullptr, nullptr,
                               FALSE, 0, nullptr, nullptr, &startup, &process));
  ::CloseHandle(process.hThread);
  const auto wait   = ::WaitForSingleObject(process.hProcess, 10000);
  DWORD result      = 1;
  const auto exited = ::GetExitCodeProcess(process.hProcess, &result);
  ::CloseHandle(process.hProcess);
  ASSERT_EQ(WAIT_OBJECT_0, wait);
  ASSERT_TRUE(exited);
  ASSERT_EQ(0u, result);

  auto late = DeltaShm::openReadWrite(prefix.c_str(), 1);
  ASSERT_TRUE(late);
  ASSERT_TRUE(late->append(DeltaOp::UpsertFile, L"C", L"last"));
  MaterializedDelta fresh(*late);
  for (auto* cursor : {&early, &fresh}) {
    ASSERT_TRUE(cursor->replay());
    EXPECT_EQ(10u, cursor->localSeq());
    ASSERT_TRUE(cursor->findNode(L"B"));
    EXPECT_EQ(L"child", cursor->findNode(L"B")->target);
    EXPECT_TRUE(cursor->findNode(L"C"));
  }
}

TEST(DeltaShmTest, CrossesExactImplicitAndExplicitWindowBoundaries)
{
  for (uint32_t remaining : {0u, 4u, 8u, 12u}) {
    auto log = DeltaShm::create(nullptr, 1, 2 * windowBytes);
    ASSERT_TRUE(log);
    ASSERT_NO_FATAL_FAILURE(fillFirstWindow(*log, remaining));
    ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"file", L"next"));
    MaterializedDelta view(*log);
    ASSERT_TRUE(view.replay());
    EXPECT_EQ(9u, view.localSeq());
    EXPECT_TRUE(view.findNode(L"file"));
  }
}

TEST(DeltaShmTest, FullSectionKeepsItsPublishedPrefix)
{
  auto log = DeltaShm::create(nullptr, 1, windowBytes);
  ASSERT_TRUE(log);
  ASSERT_NO_FATAL_FAILURE(fillFirstWindow(*log, 8));
  EXPECT_FALSE(log->append(DeltaOp::UpsertFile, L"B", L"overflow"));
  ASSERT_TRUE(log->append(DeltaOp::ClearAll));
  EXPECT_FALSE(log->append(DeltaOp::ClearAll));
  MaterializedDelta view(*log);
  ASSERT_TRUE(view.replay());
  EXPECT_EQ(9u, view.localSeq());
  EXPECT_FALSE(view.findNode(L"A"));
}

TEST(DeltaShmTest, RejectsClearedRecordAndInvalidPaddingBeforeApplyingNextWindow)
{
  const auto prefix = deltaName();
  auto log          = DeltaShm::create(prefix.c_str(), 1, 2 * windowBytes);
  ASSERT_TRUE(log);
  ASSERT_NO_FATAL_FAILURE(fillFirstWindow(*log, 24));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"B", L"Y"));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"C", L"next window"));
  auto section = Win32SharedMapping::openReadWrite(prefix.c_str());
  ASSERT_TRUE(section);
  auto* tail = section->writableData() + windowBytes - 24;
  uint32_t saved;
  std::memcpy(&saved, tail, sizeof(saved));
  std::memset(tail, 0, sizeof(saved));
  MaterializedDelta cleared(*log);
  EXPECT_FALSE(cleared.replay());
  EXPECT_EQ(8u, cleared.localSeq());
  EXPECT_FALSE(cleared.findNode(L"C"));
  std::memcpy(tail, &saved, sizeof(saved));
  std::memset(tail + 16, 0, sizeof(uint32_t));
  MaterializedDelta malformed(*log);
  EXPECT_FALSE(malformed.replay());
  EXPECT_EQ(9u, malformed.localSeq());
  EXPECT_FALSE(malformed.findNode(L"C"));
}

TEST(DeltaShmTest, RejectsPublishedOffsetIntoAnUncommittedWindow)
{
  const auto prefix = deltaName();
  auto log          = DeltaShm::create(prefix.c_str(), 1, 2 * windowBytes);
  ASSERT_TRUE(log);
  ASSERT_NO_FATAL_FAILURE(fillFirstWindow(*log, 0));
  MaterializedDelta view(*log);
  ASSERT_TRUE(view.replay());
  auto section = Win32SharedMapping::openReadWrite(prefix.c_str());
  ASSERT_TRUE(section);
  auto* header = reinterpret_cast<DeltaLogHeader*>(section->writableData());
  header->committedState.store((uint64_t{9} << 32) | (windowBytes + 8));
  EXPECT_FALSE(view.replay());
  EXPECT_EQ(8u, view.localSeq());
  EXPECT_TRUE(view.findNode(L"A"));
}

TEST(DeltaShmTest, AbandonedWriterLeavesUnpublishedBytesInvisible)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 5, 2 * windowBytes);
  auto section      = Win32SharedMapping::openReadWrite(prefix.c_str());
  ASSERT_TRUE(writer);
  ASSERT_TRUE(section);
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"before", L"one"));
  auto* header = reinterpret_cast<DeltaLogHeader*>(section->writableData());
  const auto mutex =
      ::OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, (prefix + L"_mtx").c_str());
  ASSERT_NE(nullptr, mutex);
  std::thread worker([&] {
    ASSERT_EQ(WAIT_OBJECT_0, ::WaitForSingleObject(mutex, 5000));
    const auto end = static_cast<uint32_t>(header->committedState.load());
    std::memset(section->writableData() + end, 0xff, 16);
  });
  worker.join();
  ::CloseHandle(mutex);
  MaterializedDelta view(*writer);
  ASSERT_TRUE(view.replay());
  EXPECT_EQ(1u, view.localSeq());
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"after", L"two"));
  ASSERT_TRUE(view.replay());
  EXPECT_EQ(2u, view.localSeq());
  EXPECT_TRUE(view.findNode(L"before"));
  EXPECT_TRUE(view.findNode(L"after"));
}

TEST(DeltaShmTest, IndependentCursorsReplayOnlyNewCommits)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 7, 4 * windowBytes);
  ASSERT_TRUE(writer);
  EXPECT_FALSE(DeltaShm::create(prefix.c_str(), 7, 4 * windowBytes));
  EXPECT_FALSE(DeltaShm::openReadOnly(prefix.c_str(), 8));
  auto reader = DeltaShm::openReadOnly(prefix.c_str(), 7);
  auto other  = DeltaShm::openReadWrite(prefix.c_str());
  ASSERT_TRUE(reader);
  ASSERT_TRUE(other);
  EXPECT_FALSE(reader->append(DeltaOp::ClearAll));
  MaterializedDelta early(*reader);
  MaterializedDelta late(*other);
  EXPECT_TRUE(early.replay());
  EXPECT_EQ(0u, early.localSeq());
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"Data/a", L"first"));
  ASSERT_TRUE(early.replay());
  ASSERT_EQ(1u, early.localSeq());
  ASSERT_TRUE(other->append(DeltaOp::UpsertFile, L"Data/A", L"second"));
  EXPECT_EQ(2u, reader->committedSeq());
  ASSERT_TRUE(early.findNode(L"DATA/a"));
  EXPECT_EQ(L"first", early.findNode(L"DATA/a")->target);
  EXPECT_FALSE(late.findNode(L"Data/a"));
  ASSERT_TRUE(late.replay());
  ASSERT_TRUE(early.replay());
  ASSERT_TRUE(early.replay());
  for (const auto* overlay : {&early, &late}) {
    EXPECT_EQ(2u, overlay->localSeq());
    const auto node = overlay->findNode(L"DATA/a");
    ASSERT_TRUE(node);
    EXPECT_EQ(L"A", node->name);
    EXPECT_EQ(L"second", node->target);
  }
}

TEST(DeltaShmTest, ReplayDoesNotWaitForTheWriterMutexEvenWhenOpeningWindows)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 5, 4 * windowBytes);
  auto reader       = DeltaShm::openReadOnly(prefix.c_str(), 5);
  ASSERT_TRUE(writer);
  ASSERT_TRUE(reader);
  ASSERT_NO_FATAL_FAILURE(fillFirstWindow(*writer, 4));
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"file", std::wstring(80, L'x')));
  MaterializedDelta overlay(*reader);
  const auto mutex =
      ::OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, (prefix + L"_mtx").c_str());
  ASSERT_NE(nullptr, mutex);
  const auto acquired = ::WaitForSingleObject(mutex, 5000);
  if (acquired != WAIT_OBJECT_0) {
    ::CloseHandle(mutex);
    FAIL() << acquired;
  }
  bool replayed = false;
  std::thread worker([&] {
    replayed = overlay.replay();
  });
  const auto completed = ::WaitForSingleObject(worker.native_handle(), 5000);
  ::ReleaseMutex(mutex);
  ::CloseHandle(mutex);
  worker.join();
  EXPECT_EQ(WAIT_OBJECT_0, completed);
  EXPECT_TRUE(replayed);
  EXPECT_TRUE(overlay.findNode(L"file"));
}

TEST(DeltaShmTest, IncrementalReplayNeverRevisitsTheConsumedPrefix)
{
  const auto prefix = deltaName();
  auto log          = DeltaShm::create(prefix.c_str(), 1, 4 * windowBytes);
  auto section      = Win32SharedMapping::openReadWrite(prefix.c_str());
  ASSERT_TRUE(log);
  ASSERT_TRUE(section);
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"first", L"old"));
  MaterializedDelta overlay(*log);
  ASSERT_TRUE(overlay.replay());
  // Poison only the consumed prefix. A fresh cursor must reject it.
  section->writableBytes()[sizeof(DeltaLogHeader)] = std::byte{0xff};
  EXPECT_FALSE(MaterializedDelta(*log).replay());
  EXPECT_TRUE(overlay.replay());
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"second", L"new"));
  ASSERT_TRUE(overlay.replay());
  EXPECT_EQ(2u, overlay.localSeq());
  EXPECT_TRUE(overlay.findNode(L"first"));
  EXPECT_TRUE(overlay.findNode(L"second"));
}

class MaterializedDeltaTest : public testing::Test
{
protected:
  void SetUp() override
  {
    StagingTree tree;
    ASSERT_TRUE(tree.addDirectory(L"C:/Data", L"D:\\Output", VFS_FLAG_CREATETARGET));
    ASSERT_TRUE(tree.addDirectory(L"C:/Data/SKSE", L"D:\\Mods\\SKSE"));
    ASSERT_TRUE(tree.addFile(L"C:/Data/SKSE/Old.ini", L"D:\\Mod\\old.ini"));
    ASSERT_TRUE(tree.addFile(L"C:/Data/SKSE/Z.ini", L"D:\\Mod\\Z.ini"));
    ASSERT_TRUE(tree.setInverse(L"D:/Mod/Old.dll", L"C:/Data/Old.dll"));
    snapshot = BaseSnapshot::compile(tree, nullptr, 9);
    ASSERT_TRUE(snapshot);
    base = &snapshot->view();
    log  = DeltaShm::create(nullptr, 9, 4 * windowBytes);
    ASSERT_TRUE(log);
    overlay = std::make_unique<MaterializedDelta>(*log);
  }

  std::optional<BaseSnapshot> snapshot;
  const BaseSnapshotView* base = nullptr;
  std::optional<DeltaShm> log;
  std::unique_ptr<MaterializedDelta> overlay;
};

TEST_F(MaterializedDeltaTest, ReplayingFileOverNonemptyDirectoryPreservesItsChildren)
{
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"C:/Data/SKSE", L"replacement"));
  ASSERT_TRUE(overlay->replay(base));
  const auto children = overlay->listDirectoryChildren(L"C:/Data/SKSE", base);
  ASSERT_TRUE(children);
  EXPECT_EQ(2u, children->size());
  EXPECT_TRUE(overlay->findNode(L"C:/Data/SKSE/Old.ini", base));
  EXPECT_TRUE(overlay->findNode(L"C:/Data/SKSE/Z.ini", base));
}

TEST_F(MaterializedDeltaTest, ImplicitParentsKeepBaseTargetsFlagsAndCasing)
{
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"c:/DATA/skse/new.log", L"D:/new.log"));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"C:/Data/temp/new.ini", L"D:/new.ini"));
  ASSERT_TRUE(overlay->replay(base));
  const auto data = overlay->findNode(L"c:/data", base);
  ASSERT_TRUE(data);
  EXPECT_EQ(L"Data", data->name);
  EXPECT_EQ(L"D:\\Output", data->target);
  EXPECT_EQ(VFS_FLAG_DIRECTORY | VFS_FLAG_CREATETARGET, data->flags);
  const auto skse = overlay->findNode(L"C:/data/skse", base);
  ASSERT_TRUE(skse);
  EXPECT_EQ(L"SKSE", skse->name);
  EXPECT_EQ(L"D:\\Mods\\SKSE", skse->target);
  EXPECT_EQ(VFS_FLAG_DIRECTORY, skse->flags);
  const auto temp = overlay->findNode(L"C:/Data/temp", base);
  ASSERT_TRUE(temp);
  EXPECT_EQ(VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY, temp->flags);
  EXPECT_EQ(LR"(D:\Output\SKSE\new.log)",
            overlay->resolveCreateTarget(L"C:/Data/SKSE/new.log", base));
  EXPECT_EQ(LR"(D:\Output\SKSE\more\f)",
            overlay->resolveCreateTarget(L"C:/Data/SKSE/more/f", base));
  ASSERT_TRUE(log->append(DeltaOp::UpsertDirectory, L"C:/data/skse", L"E:\\Inner",
                          VFS_FLAG_CREATETARGET));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_EQ(LR"(E:\Inner\logs\f)",
            overlay->resolveCreateTarget(L"c:/data/skse/logs/f", base));
  EXPECT_TRUE(overlay->findNode(L"C:/Data/SKSE/old.ini", base));
  EXPECT_TRUE(overlay->findNode(L"C:/Data/SKSE/new.log", base));
  const auto children = overlay->listDirectoryChildren(L"C:/Data", base);
  ASSERT_TRUE(children);
  ASSERT_EQ(2u, children->size());
  EXPECT_EQ(L"SKSE", children->front().name);
  EXPECT_EQ(VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY, children->back().flags);
}

TEST_F(MaterializedDeltaTest,
       HonorsOverwriteAndConditionalRemovalAgainstEffectiveTarget)
{
  constexpr auto file = L"C:/Data/SKSE/OLD.ini";
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, file, L"ignored", 0, false));
  ASSERT_TRUE(log->append(DeltaOp::RemoveMapping, file, L"wrong"));
  ASSERT_TRUE(overlay->replay(base));
  auto node = overlay->findNode(file, base);
  ASSERT_TRUE(node);
  EXPECT_EQ(L"Old.ini", node->name);
  EXPECT_EQ(L"D:\\Mod\\old.ini", node->target);
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, file, L"E:\\Other.ini"));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, file, L"ignored", 0, false));
  ASSERT_TRUE(log->append(DeltaOp::RemoveMapping, file, L"D:/Mod/Old.ini"));
  ASSERT_TRUE(
      log->append(DeltaOp::RemoveMapping, L"C:/Data/SKSE/z.ini", L"d:/MOD/./Z.ini"));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"C:/Data/SKSE/a.log", L"new"));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_FALSE(overlay->findNode(L"C:/DATA/SKSE/Z.ini", base));
  const auto entries = overlay->listDirectoryChildren(L"C:/Data/SKSE", base);
  ASSERT_TRUE(entries);
  ASSERT_EQ(2u, entries->size());
  EXPECT_EQ(L"a.log", entries->front().name);
  EXPECT_EQ(L"OLD.ini", entries->back().name);
  EXPECT_EQ(L"E:\\Other.ini", entries->back().target);
  EXPECT_FALSE(overlay->listDirectoryChildren(file, base));
  ASSERT_TRUE(log->append(DeltaOp::RemoveMapping, file, L"e:/OTHER.ini"));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_FALSE(overlay->findNode(file, base));
}

TEST_F(MaterializedDeltaTest, RemovedSubtreeStaysHiddenWhenOneChildIsRecreated)
{
  ASSERT_TRUE(log->append(DeltaOp::RemoveMapping, L"C:/Data"));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_FALSE(overlay->findNode(L"C:/Data/SKSE", base));
  EXPECT_FALSE(overlay->listDirectoryChildren(L"C:/Data", base));
  EXPECT_FALSE(overlay->resolveCreateTarget(L"C:/Data/SKSE/test", base));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"C:/Data/SKSE/new.txt", L"new"));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_FALSE(overlay->findNode(L"C:/Data/SKSE/old.ini", base));
  EXPECT_FALSE(overlay->resolveCreateTarget(L"C:/Data/SKSE/new.txt", base));
  const auto entries = overlay->listDirectoryChildren(L"C:/Data/SKSE", base);
  ASSERT_TRUE(entries);
  ASSERT_EQ(1u, entries->size());
  EXPECT_EQ(L"new.txt", entries->front().name);
}

TEST_F(MaterializedDeltaTest, TombstonesAreSharedAndClearedByFileAndDirectoryUpserts)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 9);
  auto reader       = DeltaShm::openReadOnly(prefix.c_str(), 9);
  ASSERT_TRUE(writer);
  ASSERT_TRUE(reader);
  MaterializedDelta consumer(*reader);
  constexpr auto path = L"C:/Data/SKSE/Old.ini";
  const auto sequence = writer->appendTombstone(path, L"recreate");
  ASSERT_NE(0u, sequence);
  ASSERT_TRUE(consumer.replay(base));
  const auto deleted = consumer.findTombstone(LR"(c:\DATA\skse\OLD.ini)");
  ASSERT_TRUE(deleted);
  EXPECT_EQ(L"recreate", deleted->target);
  EXPECT_EQ(sequence, deleted->deletionSequence);
  EXPECT_FALSE(consumer.findNode(path, base));
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"c:/data/SKSE/old.ini", L"new"));
  ASSERT_TRUE(consumer.replay(base));
  EXPECT_FALSE(consumer.findTombstone(path));
  EXPECT_TRUE(consumer.findNode(path, base));
  ASSERT_TRUE(writer->append(DeltaOp::DeleteTombstone, path, L"again"));
  ASSERT_TRUE(writer->append(DeltaOp::UpsertDirectory, path, L"dir"));
  ASSERT_TRUE(consumer.replay(base));
  EXPECT_FALSE(consumer.findTombstone(path));
  EXPECT_TRUE(consumer.listDirectoryChildren(path, base));
}

TEST_F(MaterializedDeltaTest, ClearAllHidesBaseAndResetsBothTables)
{
  constexpr auto module = L"D:/mod/OLD.dll";
  ASSERT_TRUE(log->append(DeltaOp::UpsertInverse, module, L"ignored", 0, false));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_EQ(L"C:/Data/Old.dll", overlay->findInverse(module, base));
  ASSERT_TRUE(log->append(DeltaOp::UpsertInverse, module, L"C:/Data/new.dll"));
  ASSERT_TRUE(log->append(DeltaOp::UpsertInverse, L"D:/new.exe", L"virtual"));
  ASSERT_TRUE(log->append(DeltaOp::DeleteTombstone, L"deleted", L"target"));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"extra", L"new"));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_EQ(L"C:/Data/new.dll", overlay->findInverse(LR"(d:\Mod\Old.dll)", base));
  ASSERT_TRUE(log->append(DeltaOp::ClearAll));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_FALSE(overlay->findNode(L"C:/Data", base));
  EXPECT_FALSE(overlay->findNode(L"extra", base));
  EXPECT_FALSE(overlay->findTombstone(L"deleted"));
  EXPECT_FALSE(overlay->findInverse(module, base));
  EXPECT_FALSE(overlay->findInverse(L"D:/new.exe", base));
  EXPECT_FALSE(overlay->resolveCreateTarget(L"C:/Data/child", base));
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"C:/Data/new", L"fresh", 0, false));
  ASSERT_TRUE(overlay->replay(base));
  EXPECT_TRUE(overlay->findNode(L"C:/Data/new", base));
  EXPECT_FALSE(overlay->findNode(L"C:/Data/SKSE", base));
}

TEST(DeltaShmTest, RejectsInvalidRecordsAndAcceptsMaximumLengthStrings)
{
  EXPECT_FALSE(DeltaShm::create(nullptr, 1, sizeof(DeltaLogHeader)));
  auto log = DeltaShm::create(nullptr, 1, 4 * windowBytes);
  ASSERT_TRUE(log);
  EXPECT_FALSE(log->append(DeltaOp::UpsertFile, L".", L"ignored"));
  EXPECT_FALSE(log->append(DeltaOp::ClearAll, L"bad"));
  EXPECT_FALSE(log->append(static_cast<DeltaOp>(0), L"path"));
  std::wstring target(UINT16_MAX + 1u, L'x');
  EXPECT_FALSE(log->append(DeltaOp::UpsertFile, L"path", target));
  EXPECT_FALSE(log->append(DeltaOp::UpsertFile, target));
  EXPECT_EQ(0u, log->committedSeq());
  target.pop_back();
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, LR"(\\server\share\Ä.ini)", target));
  MaterializedDelta overlay(*log);
  ASSERT_TRUE(overlay.replay());
  const auto node = overlay.findNode(L"//SERVER/share/ä.ini");
  ASSERT_TRUE(node);
  EXPECT_EQ(target, node->target);
  EXPECT_FALSE(overlay.findNode(L"server/share/ä.ini"));
  const std::wstring longest(UINT16_MAX, L'y');
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, longest, target));
  ASSERT_TRUE(overlay.replay());
  EXPECT_TRUE(overlay.findNode(longest));
}

TEST(DeltaShmTest, RejectsCorruptRecordsWithoutAdvancingPastTheLastValidEntry)
{
  const auto prefix = deltaName();
  auto log          = DeltaShm::create(prefix.c_str(), 7, 4 * windowBytes);
  ASSERT_TRUE(log);
  auto section = Win32SharedMapping::openReadWrite(prefix.c_str());
  ASSERT_TRUE(section);
  auto* header = reinterpret_cast<DeltaLogHeader*>(section->writableData());
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"ok", L"first"));
  const auto offset = static_cast<uint32_t>(header->committedState.load());
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"next", L"second"));
  auto* record = reinterpret_cast<DeltaRecordHeader*>(section->writableData() + offset);
  const auto original = *record;
  const auto reject   = [&](const char* corruption, auto mutate) {
    SCOPED_TRACE(corruption);
    *record = original;
    mutate(*record);
    MaterializedDelta overlay(*log);
    EXPECT_FALSE(overlay.replay());
    EXPECT_EQ(1u, overlay.localSeq());
    EXPECT_TRUE(overlay.findNode(L"ok"));
    EXPECT_FALSE(overlay.findNode(L"next"));
  };
  reject("unknown operation", [](auto& entry) {
    entry.op = static_cast<DeltaOp>(255);
  });
  reject("truncated path", [](auto& entry) {
    entry.pathCharLen = UINT16_MAX;
  });
  reject("truncated target", [](auto& entry) {
    entry.targetCharLen = UINT16_MAX;
  });
  reject("invalid overwrite flag", [](auto& entry) {
    entry.overwrite = 2;
  });
  reject("nonzero reserved bits", [](auto& entry) {
    entry.reserved = 1;
  });
}

TEST(DeltaShmTest, RejectsTruncatedAndOutOfRangePublicationStates)
{
  const auto prefix = deltaName();
  auto log          = DeltaShm::create(prefix.c_str(), 7, 4 * windowBytes);
  ASSERT_TRUE(log);
  auto section = Win32SharedMapping::openReadWrite(prefix.c_str());
  ASSERT_TRUE(section);
  auto* header = reinterpret_cast<DeltaLogHeader*>(section->writableData());
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"ok", L"first"));
  const auto offset = static_cast<uint32_t>(header->committedState.load());
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"next", L"second"));
  const auto validState = header->committedState.load();
  header->committedState.store((uint64_t{2} << 32) | (offset + 4));
  MaterializedDelta truncated(*log);
  EXPECT_FALSE(truncated.replay());
  EXPECT_EQ(1u, truncated.localSeq());
  header->committedState.store(UINT64_MAX);
  EXPECT_FALSE(DeltaShm::openReadOnly(prefix.c_str()));
  EXPECT_FALSE(log->append(DeltaOp::ClearAll));
  header->committedState.store((uint64_t{1} << 32) | (offset + 4));
  EXPECT_FALSE(MaterializedDelta(*log).replay());
  header->committedState.store(validState);
  ASSERT_TRUE(DeltaShm::openReadOnly(prefix.c_str()));
  header->capacityBytes = UINT32_MAX;
  EXPECT_FALSE(DeltaShm::openReadOnly(prefix.c_str()));
}

TEST_F(MaterializedDeltaTest, ConcurrentReadersFollowPublishedWindowsWithoutLosingBase)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 9, 4 * windowBytes);
  auto reader       = DeltaShm::openReadOnly(prefix.c_str(), 9);
  ASSERT_TRUE(writer);
  ASSERT_TRUE(reader);
  constexpr unsigned count = 96;
  std::barrier start(3);
  std::atomic<bool> finished{false};
  std::atomic<bool> valid{true};
  const auto read = [&] {
    MaterializedDelta view(*reader);
    start.arrive_and_wait();
    do {
      if (!view.replay(base)) {
        valid = false;
        return;
      }
      const auto entries = view.listDirectoryChildren(L"C:/Data/SKSE", base);
      if (!entries || entries->size() != view.localSeq() + 2 ||
          view.resolveCreateTarget(L"C:/Data/SKSE/new.log", base) !=
              L"D:\\Output\\SKSE\\new.log") {
        valid = false;
        return;
      }
      std::this_thread::yield();
    } while (!finished.load());
    if (!view.replay(base) || view.localSeq() != count) {
      valid = false;
    }
  };
  std::thread first(read);
  std::thread second(read);
  start.arrive_and_wait();
  for (unsigned index = 0; index < count; ++index) {
    const auto file = std::to_wstring(index) + L".log";
    if (!writer->append(DeltaOp::UpsertFile, L"C:/Data/SKSE/" + file,
                        std::wstring(8192, L'x') + file)) {
      valid = false;
      break;
    }
    std::this_thread::yield();
  }
  finished = true;
  first.join();
  second.join();
  ASSERT_TRUE(valid.load());

  auto late = DeltaShm::openReadOnly(prefix.c_str());
  ASSERT_TRUE(late);
  MaterializedDelta overlayAfterWrites(*late);
  ASSERT_TRUE(overlayAfterWrites.replay(base));
  ASSERT_EQ(count, overlayAfterWrites.localSeq());
  for (unsigned index = 0; index < count; ++index) {
    const auto file = std::to_wstring(index) + L".log";
    const auto node = overlayAfterWrites.findNode(L"C:/Data/SKSE/" + file, base);
    ASSERT_TRUE(node);
    EXPECT_EQ(std::wstring(8192, L'x') + file, node->target);
  }
}

TEST(DeltaShmTest, IndependentWritersSerializeAcrossWindowBoundaries)
{
  const auto prefix = deltaName();
  auto first        = DeltaShm::create(prefix.c_str(), 1, 4 * windowBytes);
  auto second       = DeltaShm::openReadWrite(prefix.c_str(), 1);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  constexpr unsigned count = 48;
  std::barrier start(2);
  std::atomic<bool> valid{true};
  const auto append = [&](DeltaShm& writer, std::wstring_view directory) {
    start.arrive_and_wait();
    for (unsigned index = 0; index < count; ++index) {
      if (!writer.append(DeltaOp::UpsertFile,
                         std::wstring(directory) + std::to_wstring(index),
                         std::wstring(8192, L'x'))) {
        valid = false;
        return;
      }
    }
  };
  std::thread worker(append, std::ref(*first), L"one/");
  append(*second, L"two/");
  worker.join();
  ASSERT_TRUE(valid.load());
  MaterializedDelta view(*first);
  ASSERT_TRUE(view.replay());
  EXPECT_EQ(2u * count, view.localSeq());
  for (const auto directory : {L"one", L"two"}) {
    const auto children = view.listDirectoryChildren(directory);
    ASSERT_TRUE(children);
    EXPECT_EQ(count, children->size());
  }
}

}  // namespace
