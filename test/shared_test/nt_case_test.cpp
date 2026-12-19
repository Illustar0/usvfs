#include <gtest/gtest.h>
#include <nt_case.h>

#include <map>
#include <string>
#include <string_view>
#include <unordered_map>

namespace
{
using namespace usvfs::shared;
using namespace std::literals::string_view_literals;

TEST(NtCaseTest, MatchesNativeUpcaseForEveryUtf16CodeUnit)
{
  ASSERT_NE(nullptr, RtlUpcaseUnicodeChar);
  for (uint32_t value = 0; value <= UINT16_MAX; ++value) {
    const auto codeUnit = static_cast<WCHAR>(value);
    ASSERT_EQ(RtlUpcaseUnicodeChar(codeUnit), ntUpcaseChar(codeUnit)) << value;
  }
}

TEST(NtCaseTest, FoldsAsciiLatinCyrillicAndGreekTogether)
{
  constexpr auto lower = L"aäбω"sv;
  constexpr auto upper = L"AÄБΩ"sv;
  EXPECT_TRUE(ntCiEquals(lower, upper));
  EXPECT_EQ(std::strong_ordering::equal, ntCiCompare(lower, upper));
  EXPECT_EQ(ntCiHash64(upper), ntCiHash64(lower));
  EXPECT_FALSE(ntCiEquals(L"ä", L"a\u0308"));
}

TEST(NtCaseTest, PreservesDeseretSurrogatePairs)
{
  constexpr auto lower = L"\U00010428"sv;
  constexpr auto upper = L"\U00010400"sv;
  static_assert(lower.size() == 2 && upper.size() == 2);
  for (const auto pair : {lower, upper}) {
    EXPECT_EQ(pair[0], ntUpcaseChar(pair[0]));
    EXPECT_EQ(pair[1], ntUpcaseChar(pair[1]));
  }
  EXPECT_FALSE(ntCiEquals(lower, upper));
  EXPECT_TRUE(ntCiLess(upper, lower));
  EXPECT_NE(ntCiHash64(lower), ntCiHash64(upper));
}

TEST(NtCaseTest, HashesFoldedCodeUnitsIncludingEmbeddedNulls)
{
  EXPECT_EQ(0xcbf29ce484222325ULL, ntCiHash64(L""));
  EXPECT_EQ(0x1776fd891ec70326ULL, ntCiHash64(L"aäбω"));
  EXPECT_EQ(0xfb029919a1274bf2ULL, ntCiHash64(L"a\0b"sv));
  EXPECT_EQ(0xe5e2fa0a23f68cccULL, ntCiHash64(L"\U00010428"));
  EXPECT_EQ(static_cast<size_t>(ntCiHash64(L"aäбω")), NtCiHash{}(L"AÄБΩ"));
}

TEST(NtCaseTest, OrdersFoldedUnsignedCodeUnitsThenLength)
{
  EXPECT_TRUE(ntCiLess(L"a", L"["));
  EXPECT_TRUE(ntCiLess(L"a", L"A\0"sv));
  EXPECT_TRUE(ntCiLess(L"A\0b"sv, L"a\0C"sv));
  EXPECT_TRUE(ntCiLess(L"\x7fff", L"\x8000"));
  EXPECT_TRUE(ntCiLess(L"\U00010428", L"\xe000"));
  EXPECT_TRUE(ntCiLess(L"\xfffe", L"\xffff"));
}

TEST(NtCaseTest, OrderingEquivalenceAgreesWithEqualityAndHashing)
{
  constexpr std::wstring_view names[] = {
      L"",  L"a", L"A", L"A\0"sv, L"ab",         L"aB",         L"ä",     L"Ä",
      L"б", L"Б", L"ω", L"Ω",     L"\U00010400", L"\U00010428", L"\xffff"};
  for (const auto lhs : names) {
    SCOPED_TRACE(testing::PrintToString(lhs));
    EXPECT_FALSE(ntCiLess(lhs, lhs));
    for (const auto rhs : names) {
      SCOPED_TRACE(testing::PrintToString(rhs));
      const bool less    = ntCiLess(lhs, rhs);
      const bool greater = ntCiLess(rhs, lhs);
      const bool equal   = ntCiEquals(lhs, rhs);
      EXPECT_FALSE(less && greater);
      EXPECT_EQ(!less && !greater, equal);
      EXPECT_EQ(ntCiCompare(lhs, rhs) > 0, greater);
      if (equal) {
        EXPECT_EQ(ntCiHash64(lhs), ntCiHash64(rhs));
      }
      for (const auto third : names) {
        if (less && ntCiLess(rhs, third)) {
          EXPECT_TRUE(ntCiLess(lhs, third)) << testing::PrintToString(third);
        }
        if (equal) {
          EXPECT_EQ(ntCiCompare(lhs, third), ntCiCompare(rhs, third))
              << testing::PrintToString(third);
        }
      }
    }
  }
}

TEST(NtCaseTest, MatchesOnlyCompletePrefixesAndSuffixes)
{
  constexpr auto path = LR"(DÄTA\Бeta.Ωsp)"sv;
  EXPECT_TRUE(ntCiStartsWith(path, LR"(däta\б)"));
  EXPECT_TRUE(ntCiEndsWith(path, L".ωSP"));
  EXPECT_FALSE(ntCiStartsWith(path, L"ÄTA"));
  EXPECT_FALSE(ntCiEndsWith(path, L".Ωs"));
  EXPECT_TRUE(ntCiStartsWith(path, L""));
  EXPECT_TRUE(ntCiEndsWith(path, L""));
  EXPECT_TRUE(ntCiStartsWith(L"ä", L"Ä"));
  EXPECT_TRUE(ntCiEndsWith(L"ä", L"Ä"));
  EXPECT_FALSE(ntCiStartsWith(L"a", L"ab"));
  EXPECT_FALSE(ntCiEndsWith(L"b", L"ab"));
}

TEST(NtCaseTest, LooksUpStringKeysByViewInOrderedAndHashedMaps)
{
  std::map<std::wstring, int, NtCiLess> ordered;
  std::unordered_map<std::wstring, int, NtCiHash, NtCiEqual> hashed;
  const auto checkLookup = [](auto& entries) {
    ASSERT_TRUE(entries.emplace(L"Ärger.esp", 7).second);
    EXPECT_FALSE(entries.emplace(L"ärger.ESP", 8).second);
    constexpr auto key = L"ärGER.esp"sv;
    const auto found   = entries.find(key);
    ASSERT_NE(entries.end(), found);
    EXPECT_EQ(7, found->second);
    EXPECT_FALSE(entries.contains(L"ärger.esm"sv));
  };
  checkLookup(ordered);
  checkLookup(hashed);
}

}  // namespace
