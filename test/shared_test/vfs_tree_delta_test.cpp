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

TEST(DeltaShmTest, IndependentCursorsReplayOnlyNewCommits)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 7, 512);
  ASSERT_TRUE(writer);
  EXPECT_FALSE(DeltaShm::create(prefix.c_str(), 7, 512));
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

TEST(DeltaShmTest, ReplayDoesNotWaitForTheWriterMutexEvenWhenOpeningChunks)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 5, 128);
  auto reader       = DeltaShm::openReadOnly(prefix.c_str(), 5);
  ASSERT_TRUE(writer);
  ASSERT_TRUE(reader);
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
  auto log          = DeltaShm::create(prefix.c_str(), 1, 512);
  auto section      = Win32SharedMapping::openReadWrite((prefix + L"_0").c_str());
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
    log  = DeltaShm::create(nullptr, 9, 512);
    ASSERT_TRUE(log);
    overlay = std::make_unique<MaterializedDelta>(*log);
  }

  std::optional<BaseSnapshot> snapshot;
  const BaseSnapshotView* base = nullptr;
  std::optional<DeltaShm> log;
  std::unique_ptr<MaterializedDelta> overlay;
};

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
  ASSERT_TRUE(writer->append(DeltaOp::DeleteTombstone, path, L"recreate"));
  ASSERT_TRUE(consumer.replay(base));
  EXPECT_EQ(L"recreate", consumer.findTombstone(LR"(c:\DATA\skse\OLD.ini)"));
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

TEST(DeltaShmTest, RejectsInvalidRecordsAndGrowsForOneLargeRecord)
{
  EXPECT_FALSE(DeltaShm::create(nullptr, 1, sizeof(DeltaLogHeader)));
  auto log = DeltaShm::create(nullptr, 1, 256);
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
}

TEST(DeltaShmTest, RejectsCorruptRecordsWithoutAdvancingPastTheLastValidEntry)
{
  const auto prefix = deltaName();
  auto log          = DeltaShm::create(prefix.c_str(), 7, 512);
  ASSERT_TRUE(log);
  auto section = Win32SharedMapping::openReadWrite((prefix + L"_0").c_str());
  ASSERT_TRUE(section);
  auto* header = reinterpret_cast<DeltaLogHeader*>(section->writableData());
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"ok", L"first"));
  const auto offset = header->committedBytes.load();
  ASSERT_TRUE(log->append(DeltaOp::UpsertFile, L"next", L"second"));
  auto* record = reinterpret_cast<DeltaRecordHeader*>(section->writableData() +
                                                      sizeof(DeltaLogHeader) + offset);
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
  *record = original;
  header->committedBytes.store(offset + 4);
  MaterializedDelta truncated(*log);
  EXPECT_FALSE(truncated.replay());
  EXPECT_EQ(1u, truncated.localSeq());
  header->committedBytes.store(UINT64_MAX);
  EXPECT_FALSE(DeltaShm::openReadOnly(prefix.c_str()));
  EXPECT_FALSE(log->append(DeltaOp::ClearAll));
  header->committedBytes.store(0);
  header->nextChunkId.store(2);
  EXPECT_FALSE(MaterializedDelta(*log).replay());
  header->capacityBytes = UINT64_MAX;
  EXPECT_FALSE(DeltaShm::openReadOnly(prefix.c_str()));
}

TEST(DeltaShmTest, AbandonedWriterOverwritesUncommittedTailAndRepairsPublicationGap)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 5, 512);
  auto reader       = DeltaShm::openReadOnly(prefix.c_str());
  auto section      = Win32SharedMapping::openReadWrite((prefix + L"_0").c_str());
  ASSERT_TRUE(writer);
  ASSERT_TRUE(reader);
  ASSERT_TRUE(section);
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"before", L"one"));
  MaterializedDelta overlay(*reader);
  ASSERT_TRUE(overlay.replay());
  auto* header       = reinterpret_cast<DeltaLogHeader*>(section->writableData());
  const auto abandon = [&](bool publishBytes) {
    const auto mutex = ::OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE,
                                    (prefix + L"_mtx").c_str());
    ASSERT_NE(nullptr, mutex);
    DWORD wait = WAIT_FAILED;
    std::thread worker([&] {
      wait = ::WaitForSingleObject(mutex, 5000);
      if (wait != WAIT_OBJECT_0) {
        return;
      }
      const auto offset = header->committedBytes.load();
      auto* tail        = section->writableData() + sizeof(DeltaLogHeader) + offset;
      if (publishBytes) {
        const DeltaRecordHeader clear{DeltaOp::ClearAll, 0, 1, 0, 0, 0};
        std::memcpy(tail, &clear, sizeof(clear));
        header->committedBytes.store(offset + sizeof(clear), std::memory_order_release);
      } else {
        std::memset(tail, 0xff, 16);
      }
      // Deliberately exit while owning the mutex, as a crashed writer would.
    });
    worker.join();
    ::CloseHandle(mutex);
    ASSERT_EQ(WAIT_OBJECT_0, wait);
  };

  ASSERT_NO_FATAL_FAILURE(abandon(false));
  EXPECT_TRUE(overlay.replay());
  EXPECT_EQ(1u, overlay.localSeq());
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"after", L"two"));
  ASSERT_TRUE(overlay.replay());
  EXPECT_EQ(2u, overlay.localSeq());
  EXPECT_TRUE(overlay.findNode(L"before"));
  const auto after = overlay.findNode(L"after");
  ASSERT_TRUE(after);
  EXPECT_EQ(L"two", after->target);

  ASSERT_NO_FATAL_FAILURE(abandon(true));
  MaterializedDelta delayed(*reader);
  ASSERT_TRUE(delayed.replay());
  EXPECT_EQ(2u, delayed.localSeq());
  EXPECT_TRUE(delayed.findNode(L"before"));
  ASSERT_TRUE(writer->append(DeltaOp::UpsertFile, L"last", L"three"));
  ASSERT_TRUE(overlay.replay());
  EXPECT_EQ(4u, overlay.localSeq());
  EXPECT_FALSE(overlay.findNode(L"after"));
  EXPECT_TRUE(overlay.findNode(L"last"));
}

TEST_F(MaterializedDeltaTest, ConcurrentReadersFollowPublishedChunksWithoutLosingBase)
{
  const auto prefix = deltaName();
  auto writer       = DeltaShm::create(prefix.c_str(), 9, 512);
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
                        L"D:/Output/" + file)) {
      valid = false;
      break;
    }
    std::this_thread::yield();
  }
  finished = true;
  first.join();
  second.join();
  ASSERT_TRUE(valid.load());
  EXPECT_TRUE(Win32SharedMapping::openReadOnly((prefix + L"_2").c_str()));
  auto late = DeltaShm::openReadOnly(prefix.c_str());
  ASSERT_TRUE(late);
  MaterializedDelta overlayAfterWrites(*late);
  ASSERT_TRUE(overlayAfterWrites.replay(base));
  ASSERT_EQ(count, overlayAfterWrites.localSeq());
  for (unsigned index = 0; index < count; ++index) {
    const auto file = std::to_wstring(index) + L".log";
    const auto node = overlayAfterWrites.findNode(L"C:/Data/SKSE/" + file, base);
    ASSERT_TRUE(node);
    EXPECT_EQ(L"D:/Output/" + file, node->target);
  }
}

TEST(DeltaShmTest, IndependentWritersSerializeAcrossChunkBoundaries)
{
  const auto prefix = deltaName();
  auto first        = DeltaShm::create(prefix.c_str(), 1, 256);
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
                         std::wstring(directory) + std::to_wstring(index), L"target")) {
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
