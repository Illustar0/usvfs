#include <gtest/gtest.h>
#include <win32_shm.h>

#include <atomic>
#include <string>

namespace
{
using usvfs::shared::SpanReader;
using usvfs::shared::Win32SharedMapping;

TEST(SpanReaderTest, SubspansStayInsideTheOriginalBytes)
{
  const std::byte storage[8]{};
  const SpanReader reader(storage);
  EXPECT_EQ(storage, reader.data());
  EXPECT_EQ(sizeof(storage), reader.size());
  EXPECT_FALSE(reader.empty());
  const auto tail = reader.subspan(3, 5);
  ASSERT_TRUE(tail);
  EXPECT_EQ(storage + 3, tail->bytes().data());
  EXPECT_EQ(5u, tail->bytes().size());
  const auto end = reader.subspan(8, 0);
  ASSERT_TRUE(end);
  EXPECT_TRUE(end->empty());
  EXPECT_FALSE(reader.subspan(9, 0));
  EXPECT_FALSE(reader.subspan(3, 6));
  EXPECT_FALSE(reader.subspan(UINT64_MAX, 2));
  EXPECT_FALSE(reader.subspan(2, UINT64_MAX));
  EXPECT_FALSE(reader.subspan(uint64_t{1} << 32, 1));
}

TEST(SpanReaderTest, ChecksRecordExtentAndAbsoluteAlignment)
{
  struct Header
  {
    std::atomic<uint32_t> count{7};
    uint32_t offset = 16;
  };
  Header header;
  const SpanReader reader(std::as_bytes(std::span(&header, 1)));
  const auto* decoded = reader.ptrAt<Header>(0);
  ASSERT_EQ(&header, decoded);
  EXPECT_EQ(7u, decoded->count.load());
  EXPECT_EQ(&header.offset, reader.ptrAt<uint32_t>(offsetof(Header, offset)));
  EXPECT_EQ(nullptr, reader.ptrAt<Header>(1));
  EXPECT_EQ(nullptr, reader.ptrAt<uint32_t>(1));
  EXPECT_EQ(nullptr, reader.ptrAt<uint32_t>(UINT64_MAX));
  EXPECT_EQ(nullptr, reader.ptrAt<uint32_t>(reader.size()));
  const auto shifted = reader.subspan(1, reader.size() - 1);
  ASSERT_TRUE(shifted);
  EXPECT_EQ(nullptr, shifted->ptrAt<uint32_t>(0));
  EXPECT_EQ(&header.offset, shifted->ptrAt<uint32_t>(offsetof(Header, offset) - 1));
}

TEST(SpanReaderTest, ChecksCountBeforeNarrowingOrMultiplication)
{
  const uint32_t values[] = {11, 22, 33};
  const SpanReader reader(std::as_bytes(std::span(values)));
  const auto tail = reader.sliceAt<uint32_t>(sizeof(uint32_t), 2);
  ASSERT_TRUE(tail);
  ASSERT_EQ(2u, tail->size());
  EXPECT_EQ(33u, tail->back());
  EXPECT_FALSE(reader.sliceAt<uint32_t>(sizeof(uint32_t), 3));
  EXPECT_FALSE(reader.sliceAt<uint32_t>(1, 1));
  EXPECT_FALSE(reader.sliceAt<uint32_t>(UINT64_MAX, 0));
  EXPECT_FALSE(reader.sliceAt<uint32_t>(0, UINT64_MAX));
  EXPECT_FALSE(reader.sliceAt<uint32_t>(0, uint64_t{1} << 62));
  EXPECT_FALSE(reader.sliceAt<uint32_t>(0, uint64_t{1} << 30));
  EXPECT_FALSE(reader.sliceAt<uint32_t>(0, uint64_t{1} << 32));
  for (const size_t offset : {size_t{1}, reader.size()}) {
    const auto empty = reader.sliceAt<uint32_t>(offset, 0);
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->empty());
  }
}

TEST(SpanReaderTest, RequiresTheTerminatorInsideTheDeclaredPool)
{
  constexpr wchar_t storage[] = L"#ab\0cd\0";
  const SpanReader reader(std::as_bytes(std::span(storage)));
  constexpr auto pool = sizeof(wchar_t);
  EXPECT_EQ(L"cd", reader.wstringAt(pool, 6, 3, 2));
  EXPECT_EQ(L"", reader.wstringAt(pool, 6, 5, 0));
  EXPECT_FALSE(reader.wstringAt(pool, 6, 0, 1));
  EXPECT_FALSE(reader.wstringAt(pool, 5, 3, 2));
  EXPECT_FALSE(reader.wstringAt(pool, 6, 6, 0));
  EXPECT_FALSE(reader.wstringAt(pool, 0, 0, 0));
  EXPECT_FALSE(reader.wstringAt(pool, 6, UINT32_MAX, 2));
  EXPECT_FALSE(reader.wstringAt(pool, 6, 3, UINT32_MAX));
  EXPECT_FALSE(reader.wstringAt(pool, UINT32_MAX, 0, 2));
  EXPECT_FALSE(reader.wstringAt(1, 6, 0, 2));
  EXPECT_FALSE(reader.wstringAt(UINT64_MAX, 6, 0, 2));
}

std::wstring mappingName()
{
  static unsigned sequence = 0;
  return L"Local\\usvfs_mapping_test_" + std::to_wstring(::GetCurrentProcessId()) +
         L"_" + std::to_wstring(++sequence);
}

void expectReadOnly(Win32SharedMapping& mapping)
{
  ASSERT_TRUE(mapping.valid());
  EXPECT_FALSE(mapping.isWritable());
  EXPECT_EQ(nullptr, mapping.writableData());
  EXPECT_TRUE(mapping.writableBytes().empty());
  MEMORY_BASIC_INFORMATION region{};
  ASSERT_NE(0u, ::VirtualQuery(mapping.data(), &region, sizeof(region)));
  EXPECT_EQ(PAGE_READONLY, region.Protect);
  EXPECT_GE(region.RegionSize, mapping.size());
}

TEST(Win32SharedMappingTest, LastOwnerReleasesTheNameEvenAfterDuplicateCreation)
{
  const auto name = mappingName();
  auto writer     = Win32SharedMapping::createNewReadWrite(name.c_str(), 37);
  ASSERT_TRUE(writer);
  ASSERT_TRUE(writer->isWritable());
  ASSERT_EQ(37u, writer->writableBytes().size());
  writer->writableBytes().back() = std::byte{42};
  auto reader                    = Win32SharedMapping::openReadOnly(name.c_str());
  ASSERT_TRUE(reader);
  expectReadOnly(*reader);
  ASSERT_GE(reader->size(), 37u);
  EXPECT_EQ(std::byte{42}, reader->reader().bytes()[36]);
  EXPECT_FALSE(Win32SharedMapping::createNewReadWrite(name.c_str(), 37));
  writer.reset();
  EXPECT_TRUE(Win32SharedMapping::openReadOnly(name.c_str()));
  reader.reset();
  EXPECT_FALSE(Win32SharedMapping::openReadOnly(name.c_str()));
  EXPECT_FALSE(Win32SharedMapping::openReadWrite(name.c_str()));
  EXPECT_TRUE(Win32SharedMapping::createNewReadWrite(name.c_str(), 37));
}

TEST(Win32SharedMappingTest, RemapsAnonymousViewWithoutLosingDataOrLogicalSize)
{
  auto mapping = Win32SharedMapping::createNewReadWrite(nullptr, 17);
  ASSERT_TRUE(mapping);
  ASSERT_NE(nullptr, mapping->writableData());
  mapping->writableData()[0] = std::byte{19};
  ASSERT_TRUE(mapping->remapReadOnly());
  expectReadOnly(*mapping);
  ASSERT_EQ(17u, mapping->bytes().size());
  EXPECT_EQ(std::byte{19}, mapping->bytes().front());
  EXPECT_TRUE(mapping->remapReadOnly());
}

TEST(Win32SharedMappingTest, CreateOrOpenChecksTheExistingRegionAndSharesWrites)
{
  const auto name = mappingName();
  bool created    = false;
  auto first = Win32SharedMapping::createOrOpenReadWrite(name.c_str(), 128, &created);
  ASSERT_TRUE(first);
  EXPECT_TRUE(created);
  auto existing =
      Win32SharedMapping::createOrOpenReadWrite(name.c_str(), 128, &created);
  ASSERT_TRUE(existing);
  EXPECT_FALSE(created);
  auto other = Win32SharedMapping::openReadWrite(name.c_str());
  ASSERT_TRUE(other);
  ASSERT_TRUE(other->isWritable());
  MEMORY_BASIC_INFORMATION region{};
  ASSERT_NE(0u, ::VirtualQuery(other->data(), &region, sizeof(region)));
  ASSERT_EQ(region.RegionSize, other->size());
  EXPECT_FALSE(
      Win32SharedMapping::createOrOpenReadWrite(name.c_str(), region.RegionSize + 1));
  ASSERT_TRUE(first->remapReadOnly());
  expectReadOnly(*first);
  other->writableBytes().front() = std::byte{71};
  EXPECT_EQ(std::byte{71}, first->bytes().front());
  EXPECT_EQ(std::byte{71}, existing->bytes().front());
}

TEST(Win32SharedMappingTest, MovesTransferOwnershipAndReleaseThePreviousSection)
{
  static_assert(!std::is_copy_constructible_v<Win32SharedMapping>);
  static_assert(!std::is_copy_assignable_v<Win32SharedMapping>);
  static_assert(std::is_nothrow_move_constructible_v<Win32SharedMapping>);
  static_assert(std::is_nothrow_move_assignable_v<Win32SharedMapping>);
  const auto name = mappingName();
  auto previous   = Win32SharedMapping::createNewReadWrite(name.c_str(), 64);
  auto source     = Win32SharedMapping::createNewReadWrite(nullptr, 32);
  ASSERT_TRUE(previous);
  ASSERT_TRUE(source);
  const auto* view = source->data();
  Win32SharedMapping moved(std::move(*source));
  EXPECT_FALSE(*source);
  EXPECT_TRUE(source->bytes().empty());
  EXPECT_FALSE(source->remapReadOnly());
  *previous = std::move(moved);
  EXPECT_FALSE(moved.valid());
  EXPECT_FALSE(moved.isWritable());
  EXPECT_TRUE(*previous);
  EXPECT_EQ(view, previous->data());
  EXPECT_EQ(32u, previous->size());
  EXPECT_FALSE(Win32SharedMapping::openReadOnly(name.c_str()));
}

TEST(Win32SharedMappingTest, RejectsEmptyAndUnaddressableMappings)
{
  EXPECT_FALSE(Win32SharedMapping::createNewReadWrite(nullptr, 0));
  EXPECT_FALSE(Win32SharedMapping::createOrOpenReadWrite(nullptr, 0));
  if constexpr (sizeof(SIZE_T) == 4) {
    constexpr uint64_t tooLarge = (uint64_t{1} << 32) + 1;
    EXPECT_FALSE(Win32SharedMapping::createNewReadWrite(nullptr, tooLarge));
    EXPECT_FALSE(Win32SharedMapping::createOrOpenReadWrite(nullptr, tooLarge));
  }
}

}  // namespace
