#pragma once

#include "windows_sane.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace usvfs::shared
{

// Readers and decoded views borrow storage. The producer must have established the
// lifetime of the requested objects before publishing them to readers.
class SpanReader
{
public:
  explicit SpanReader(std::span<const std::byte> bytes = {}) noexcept : m_bytes(bytes)
  {}

  const std::byte* data() const noexcept { return m_bytes.data(); }
  size_t size() const noexcept { return m_bytes.size(); }
  bool empty() const noexcept { return m_bytes.empty(); }
  std::span<const std::byte> bytes() const noexcept { return m_bytes; }

  std::optional<SpanReader> subspan(uint64_t byteOffset,
                                    uint64_t byteLength) const noexcept
  {
    if (byteOffset > size() || byteLength > size() - byteOffset) {
      return std::nullopt;
    }
    return SpanReader(m_bytes.subspan(static_cast<size_t>(byteOffset),
                                      static_cast<size_t>(byteLength)));
  }

  template <typename T>
    requires(std::is_standard_layout_v<T> && std::is_trivially_destructible_v<T>)
  const T* ptrAt(uint64_t byteOffset) const noexcept
  {
    if (byteOffset > size() || sizeof(T) > size() - byteOffset) {
      return nullptr;
    }
    return alignedPointer<T>(static_cast<size_t>(byteOffset));
  }

  template <typename T>
    requires std::is_trivially_copyable_v<T>
  std::optional<std::span<const T>> sliceAt(uint64_t byteOffset,
                                            uint64_t count) const noexcept
  {
    if (byteOffset > size() || count > (size() - byteOffset) / sizeof(T)) {
      return std::nullopt;
    }
    if (count == 0) {
      return std::span<const T>{};
    }
    const auto* first = alignedPointer<T>(static_cast<size_t>(byteOffset));
    if (!first) {
      return std::nullopt;
    }
    return std::span<const T>(first, static_cast<size_t>(count));
  }

  std::optional<std::wstring_view> wstringAt(uint64_t poolByteOffset,
                                             uint32_t poolCharCount,
                                             uint32_t charOffset,
                                             uint32_t charLen) const noexcept
  {
    const auto pool = sliceAt<wchar_t>(poolByteOffset, poolCharCount);
    if (!pool || charOffset > pool->size() || charLen >= pool->size() - charOffset ||
        (*pool)[charOffset + charLen] != L'\0') {
      return std::nullopt;
    }
    return std::wstring_view(pool->data() + charOffset, charLen);
  }

private:
  template <typename T>
  const T* alignedPointer(size_t byteOffset) const noexcept
  {
    const auto* address = data() + byteOffset;
    if (reinterpret_cast<uintptr_t>(address) % alignof(T) != 0) {
      return nullptr;
    }
    return reinterpret_cast<const T*>(address);
  }

  std::span<const std::byte> m_bytes;
};

// Both views and handles keep a pagefile-backed section alive. Windows reclaims it
// once the last process releases both kinds of references.
class Win32SharedMapping
{
public:
  Win32SharedMapping() noexcept                            = default;
  Win32SharedMapping(const Win32SharedMapping&)            = delete;
  Win32SharedMapping& operator=(const Win32SharedMapping&) = delete;

  Win32SharedMapping(Win32SharedMapping&& other) noexcept { swap(other); }

  Win32SharedMapping& operator=(Win32SharedMapping&& other) noexcept
  {
    Win32SharedMapping incoming(std::move(other));
    swap(incoming);
    return *this;
  }

  ~Win32SharedMapping() noexcept
  {
    if (m_view) {
      ::UnmapViewOfFile(m_view);
    }
    if (m_section) {
      ::CloseHandle(m_section);
    }
  }

  static std::optional<Win32SharedMapping>
  createNewReadWrite(const wchar_t* name, uint64_t sizeBytes) noexcept
  {
    return create(name, sizeBytes, true, nullptr);
  }

  static std::optional<Win32SharedMapping>
  createOrOpenReadWrite(const wchar_t* name, uint64_t sizeBytes,
                        bool* createdNew = nullptr) noexcept
  {
    return create(name, sizeBytes, false, createdNew);
  }

  static std::optional<Win32SharedMapping> openReadOnly(const wchar_t* name) noexcept
  {
    return open(name, FILE_MAP_READ);
  }

  static std::optional<Win32SharedMapping> openReadWrite(const wchar_t* name) noexcept
  {
    return open(name, FILE_MAP_WRITE);
  }

  // A successful remap invalidates all borrowed addresses. Protection is local to
  // this view; other processes may still hold writable views of the same section.
  bool remapReadOnly() noexcept
  {
    if (!isWritable()) {
      return valid();
    }
    auto* readOnly =
        static_cast<std::byte*>(::MapViewOfFile(m_section, FILE_MAP_READ, 0, 0, 0));
    if (!readOnly) {
      return false;
    }
    if (!::UnmapViewOfFile(m_view)) {
      ::UnmapViewOfFile(readOnly);
      return false;
    }
    m_view     = readOnly;
    m_writable = false;
    return true;
  }

  bool valid() const noexcept { return m_view != nullptr; }
  explicit operator bool() const noexcept { return valid(); }
  bool isWritable() const noexcept { return m_writable; }
  const std::byte* data() const noexcept { return m_view; }
  std::byte* writableData() noexcept { return m_writable ? m_view : nullptr; }
  size_t size() const noexcept { return m_size; }
  std::span<const std::byte> bytes() const noexcept { return {m_view, m_size}; }
  std::span<std::byte> writableBytes() noexcept
  {
    return {writableData(), m_writable ? m_size : 0};
  }
  SpanReader reader() const noexcept { return SpanReader(bytes()); }

private:
  void swap(Win32SharedMapping& other) noexcept
  {
    std::swap(m_section, other.m_section);
    std::swap(m_view, other.m_view);
    std::swap(m_size, other.m_size);
    std::swap(m_writable, other.m_writable);
  }

  static std::optional<Win32SharedMapping> create(const wchar_t* name,
                                                  uint64_t sizeBytes, bool exclusive,
                                                  bool* createdNew) noexcept
  {
    if (sizeBytes == 0 || sizeBytes > std::numeric_limits<SIZE_T>::max()) {
      return std::nullopt;
    }
    Win32SharedMapping mapping;
    mapping.m_section =
        ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                             static_cast<DWORD>(sizeBytes >> 32),
                             static_cast<DWORD>(sizeBytes & 0xFFFFFFFFu), name);
    if (!mapping.m_section) {
      return std::nullopt;
    }
    const bool existing = name != nullptr && ::GetLastError() == ERROR_ALREADY_EXISTS;
    if (existing && exclusive) {
      return std::nullopt;
    }
    if (!mapping.mapView(FILE_MAP_WRITE,
                         existing ? 0 : static_cast<size_t>(sizeBytes)) ||
        mapping.size() < sizeBytes) {
      return std::nullopt;
    }
    if (createdNew) {
      *createdNew = !existing;
    }
    return mapping;
  }

  static std::optional<Win32SharedMapping> open(const wchar_t* name,
                                                DWORD access) noexcept
  {
    if (!name) {
      return std::nullopt;
    }
    Win32SharedMapping mapping;
    mapping.m_section = ::OpenFileMappingW(FILE_MAP_READ | access, FALSE, name);
    if (!mapping.m_section || !mapping.mapView(access, 0)) {
      return std::nullopt;
    }
    return mapping;
  }

  bool mapView(DWORD access, size_t knownSize) noexcept
  {
    m_view =
        static_cast<std::byte*>(::MapViewOfFile(m_section, access, 0, 0, knownSize));
    if (!m_view) {
      return false;
    }
    // Existing sections ignore the size passed to CreateFileMappingW. Only the
    // page-rounded extent is available here, not the producer's logical data size.
    if (knownSize == 0) {
      MEMORY_BASIC_INFORMATION region{};
      if (!::VirtualQuery(m_view, &region, sizeof(region))) {
        return false;
      }
      knownSize = region.RegionSize;
    }
    m_size     = knownSize;
    m_writable = access == FILE_MAP_WRITE;
    return true;
  }

  HANDLE m_section  = nullptr;
  std::byte* m_view = nullptr;
  size_t m_size     = 0;
  bool m_writable   = false;
};

}  // namespace usvfs::shared
