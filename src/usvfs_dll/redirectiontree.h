/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.

This file is part of usvfs.

usvfs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

usvfs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with usvfs. If not, see <http://www.gnu.org/licenses/>.
*/
#pragma once

#include <stringcast.h>
#include <stringutils.h>
#include <vfs_namespace.h>

namespace usvfs
{
namespace shared
{
  using TreeFlags                              = VfsNodeFlags;
  inline constexpr TreeFlags FLAG_DIRECTORY    = VFS_FLAG_DIRECTORY;
  inline constexpr TreeFlags FLAG_DUMMY        = VFS_FLAG_DUMMY;
  inline constexpr TreeFlags FLAG_CREATETARGET = VFS_FLAG_CREATETARGET;
}  // namespace shared

struct RedirectionDataLocal
{
  RedirectionDataLocal(const char* target) : linkTarget(target) {}
  RedirectionDataLocal(const std::string& target) : linkTarget(target) {}
  std::string linkTarget;
};

using RedirectionData = RedirectionDataLocal;
std::ostream& operator<<(std::ostream& stream, const RedirectionData& data);

// Legacy fixture inputs are UTF-8. The namespace itself only accepts UTF-16.
class RedirectionTreeContainer
{
public:
  explicit RedirectionTreeContainer(shared::VfsNamespace& vfs) : m_vfs(vfs) {}

  template <typename Path>
  const RedirectionTreeContainer*
  addFile(const Path& path, const RedirectionDataLocal& data,
          shared::TreeFlags flags = 0, bool overwrite = true)
  {
    return m_vfs.addFile(wide(path), wide(data.linkTarget), flags, overwrite) ? this
                                                                              : nullptr;
  }

  template <typename Path>
  const RedirectionTreeContainer*
  addDirectory(const Path& path, const RedirectionDataLocal& data,
               shared::TreeFlags flags = 0, bool overwrite = true)
  {
    return m_vfs.addDirectory(wide(path), wide(data.linkTarget), flags, overwrite)
               ? this
               : nullptr;
  }

private:
  static std::wstring wide(const std::string& path)
  {
    return shared::string_cast<std::wstring>(path, shared::CodePage::UTF8);
  }
  static std::wstring wide(const char* path)
  {
    return shared::string_cast<std::wstring>(path, shared::CodePage::UTF8);
  }
  static std::wstring_view wide(std::wstring_view path) { return path; }
  static std::wstring_view wide(const wchar_t* path) { return path; }
  static std::wstring_view wide(const std::wstring& path) { return path; }
  static std::wstring_view wide(const boost::filesystem::path& path)
  {
    return path.native();
  }

  shared::VfsNamespace& m_vfs;
};

}  // namespace usvfs
