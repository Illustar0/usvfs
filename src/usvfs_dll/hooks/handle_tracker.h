#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <ntdll_declarations.h>
#include <unicodestring.h>

#include "handle_registry.h"

inline bool isValidHandle(HANDLE handle)
{
  return handle && handle != INVALID_HANDLE_VALUE;
}

// The paths that handles were opened with, for the hooks that query a handle for its
// path, or open a path relative to it.
class HandleTracker
{
public:
  using handle_type = HANDLE;
  using info_type   = usvfs::UnicodeString;

  struct Entry
  {
    explicit Entry(info_type openedPath) : path(std::move(openedPath)) {}

    const info_type path;

    // Serialize the first probe for this handle only. A query keeps its name
    // alive across a context change, independently of the registry slot.
    std::shared_ptr<const std::wstring>
    objectName(std::uint64_t generation,
               std::wstring (*resolve)(std::wstring_view)) const
    {
      std::lock_guard lock(m_mutex);
      if (!m_name || m_contextGeneration != generation) {
        const std::wstring_view text(static_cast<LPCWSTR>(path), path.size());
        m_name              = std::make_shared<const std::wstring>(resolve(text));
        m_contextGeneration = generation;
      }
      return m_name;
    }

  private:
    mutable std::mutex m_mutex;
    mutable std::uint64_t m_contextGeneration = 0;
    mutable std::shared_ptr<const std::wstring> m_name;
  };

  HandleTracker() { insert_current_directory(); }

  std::shared_ptr<const Entry> find(handle_type handle) const
  {
    return m_paths.find(handle);
  }

  info_type lookup(handle_type handle) const
  {
    const auto entry = find(handle);
    return entry ? entry->path : info_type();
  }

  void insert(handle_type handle, info_type info)
  {
    m_paths.insert(handle, std::make_shared<const Entry>(std::move(info)));
  }

  // Wait-free, so that NtClose can call it wherever it is called (see HandleRegistry).
  void erase(handle_type handle) noexcept { m_paths.erase(handle); }

private:
  void insert_current_directory()
  {
    ntdll_declarations_init();

    UNICODE_STRING p{0};
    RTL_RELATIVE_NAME r{0};
    NTSTATUS status =
        RtlDosPathNameToRelativeNtPathName_U_WithStatus(L"x", &p, nullptr, &r);
    if (status >= 0) {
      if (r.ContainingDirectory && p.Buffer) {
        size_t len  = p.Length / sizeof(WCHAR);
        size_t trim = strlen("\\x") + (p.Buffer[len - 1] ? 0 : 1);
        if (len > trim)
          insert(r.ContainingDirectory, info_type(p.Buffer, len - trim));
      }
      RtlReleaseRelativeName(&r);
      if (p.Buffer)
        HeapFree(GetProcessHeap(), 0, p.Buffer);
    }
  }

  HandleRegistry<const Entry> m_paths;
};

// Never destroyed, so that hooks still running while the DLL unloads do not touch a
// destroyed tracker.
extern HandleTracker& ntdllHandleTracker;
