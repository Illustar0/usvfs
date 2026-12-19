#pragma once

#include "ntdll_declarations.h"

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace usvfs::shared
{

// Windows file systems (NTFS, ReFS, FAT, exFAT) fold names one UTF-16 code unit at a
// time through the system upcase table. Surrogate pairs stay intact even when the
// corresponding code point has an uppercase mapping.
inline WCHAR ntUpcaseChar(WCHAR codeUnit) noexcept
{
  if (codeUnit < 0x80) {
    return codeUnit >= L'a' && codeUnit <= L'z'
               ? static_cast<WCHAR>(codeUnit - (L'a' - L'A'))
               : codeUnit;
  }
  if (!RtlUpcaseUnicodeChar) [[unlikely]] {
    ntdll_declarations_init();
  }
  return RtlUpcaseUnicodeChar(codeUnit);
}

inline std::strong_ordering ntCiCompare(std::wstring_view lhs,
                                        std::wstring_view rhs) noexcept
{
  const auto commonLength = std::min(lhs.size(), rhs.size());
  for (size_t index = 0; index < commonLength; ++index) {
    const auto left  = static_cast<uint16_t>(ntUpcaseChar(lhs[index]));
    const auto right = static_cast<uint16_t>(ntUpcaseChar(rhs[index]));
    if (left != right) {
      return left <=> right;
    }
  }
  return lhs.size() <=> rhs.size();
}

inline bool ntCiLess(std::wstring_view lhs, std::wstring_view rhs) noexcept
{
  return ntCiCompare(lhs, rhs) < 0;
}

inline bool ntCiEquals(std::wstring_view lhs, std::wstring_view rhs) noexcept
{
  return lhs.size() == rhs.size() && ntCiCompare(lhs, rhs) == 0;
}

inline bool ntCiStartsWith(std::wstring_view text, std::wstring_view prefix) noexcept
{
  return text.size() >= prefix.size() &&
         ntCiEquals(text.substr(0, prefix.size()), prefix);
}

inline bool ntCiEndsWith(std::wstring_view text, std::wstring_view suffix) noexcept
{
  return text.size() >= suffix.size() &&
         ntCiEquals(text.substr(text.size() - suffix.size()), suffix);
}

// FNV-1a mixes one folded code unit per step, independent of the host's word size.
inline uint64_t ntCiHash64(std::wstring_view text) noexcept
{
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (const WCHAR codeUnit : text) {
    hash = (hash ^ static_cast<uint16_t>(ntUpcaseChar(codeUnit))) * 0x100000001b3ULL;
  }
  return hash;
}

struct NtCiLess
{
  using is_transparent = void;

  bool operator()(std::wstring_view lhs, std::wstring_view rhs) const noexcept
  {
    return ntCiLess(lhs, rhs);
  }
};

struct NtCiEqual
{
  using is_transparent = void;

  bool operator()(std::wstring_view lhs, std::wstring_view rhs) const noexcept
  {
    return ntCiEquals(lhs, rhs);
  }
};

struct NtCiHash
{
  using is_transparent = void;

  size_t operator()(std::wstring_view text) const noexcept
  {
    return static_cast<size_t>(ntCiHash64(text));
  }
};

}  // namespace usvfs::shared
