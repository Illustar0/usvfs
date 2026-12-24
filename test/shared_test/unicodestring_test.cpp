#include <gtest/gtest.h>
#include <unicodestring.h>

#include <string>
#include <utility>

TEST(UnicodeStringTest, AppendPathClampsCapacityWithoutTruncatingThePath)
{
  const std::wstring parent(32'766, L'a');
  usvfs::UnicodeString path(parent);
  usvfs::UnicodeString suffix(L"b");
  path.appendPath(static_cast<PUNICODE_STRING>(suffix));

  const auto* data = static_cast<PUNICODE_STRING>(path);
  ASSERT_NE(nullptr, data);
  ASSERT_EQ(32'768u, path.size());
  EXPECT_EQ(parent + L"\\b", std::wstring(data->Buffer, path.size()));
  EXPECT_EQ(0xFFFEu, data->Length);
  EXPECT_EQ(0xFFFEu, data->MaximumLength);
}

TEST(UnicodeStringTest, ExactLimitUsesTheLargestEvenByteCount)
{
  usvfs::UnicodeString text(std::wstring(32'767, L'a'));
  const auto* data = static_cast<PUNICODE_STRING>(text);
  ASSERT_NE(nullptr, data);
  EXPECT_EQ(0xFFFEu, data->Length);
  EXPECT_EQ(0xFFFEu, data->MaximumLength);
}

TEST(UnicodeStringTest, OversizedStringClampsBothLengthsWithoutWrapping)
{
  usvfs::UnicodeString text(std::wstring(32'768, L'a'));
  const auto* data = static_cast<PUNICODE_STRING>(text);
  ASSERT_NE(nullptr, data);
  EXPECT_EQ(32'768u, text.size());
  EXPECT_EQ(0xFFFEu, data->Length);
  EXPECT_EQ(0xFFFEu, data->MaximumLength);
}

TEST(UnicodeStringTest, CopyOfMovedFromStringHasZeroByteLengths)
{
  usvfs::UnicodeString source(L"path");
  usvfs::UnicodeString owner(std::move(source));
  usvfs::UnicodeString copy(source);
  const auto* data = static_cast<PUNICODE_STRING>(copy);
  ASSERT_NE(nullptr, data);
  EXPECT_EQ(4u, owner.size());
  EXPECT_EQ(0u, copy.size());
  EXPECT_EQ(0u, data->Length);
  EXPECT_EQ(0u, data->MaximumLength);
}
