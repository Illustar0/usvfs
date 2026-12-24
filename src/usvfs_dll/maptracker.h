#pragma once

#include "dos_path.h"
#include "hookcallcontext.h"
#include "hookcontext.h"
#include "ntdll_declarations.h"
#include "stringcast.h"

#include <algorithm>
#include <cstdint>
#include <nt_case.h>
#include <string_view>
#include <unordered_map>

namespace usvfs
{

// The current directory the hooks track for the drive the relative `path` names, or for
// the current drive; empty while they track none, as the process's own one is current.
std::wstring trackedCurrentDirectory(const wchar_t* path);

// returns true iff the path exists (checks only real paths)
static inline bool pathExists(LPCWSTR fileName)
{
  FunctionGroupLock lock(MutExHookGroup::FILE_ATTRIBUTES);
  DWORD attrib = GetFileAttributesW(fileName);
  return attrib != INVALID_FILE_ATTRIBUTES;
}

// returns true iff the path exists and is a file (checks only real paths)
static inline bool pathIsFile(LPCWSTR fileName)
{
  FunctionGroupLock lock(MutExHookGroup::FILE_ATTRIBUTES);
  DWORD attrib = GetFileAttributesW(fileName);
  return attrib != INVALID_FILE_ATTRIBUTES && (attrib & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// returns true iff the path exists and is a file (checks only real paths)
static inline bool pathIsDirectory(LPCWSTR fileName)
{
  FunctionGroupLock lock(MutExHookGroup::FILE_ATTRIBUTES);
  DWORD attrib = GetFileAttributesW(fileName);
  return attrib != INVALID_FILE_ATTRIBUTES && (attrib & FILE_ATTRIBUTE_DIRECTORY);
}

// returns true iff the path does not exist but it parent directory does (checks only
// real paths)
static inline bool pathDirectlyAvailable(LPCWSTR pathName)
{
  FunctionGroupLock lock(MutExHookGroup::FILE_ATTRIBUTES);
  DWORD attrib = GetFileAttributesW(pathName);
  return attrib == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
}

// The long form of `path`, a DOS path, as the disk resolves it with no hook answering
// for it; nothing for a path the disk does not hold.
static inline std::optional<std::wstring> longPathOnDisk(std::wstring_view path)
{
  const std::wstring win32Path = shared::toWin32Path(path);
  PreserveGetLastError callerError;
  FunctionGroupLock lock(MutExHookGroup::ALL_GROUPS);
  std::wstring longPath(::GetLongPathNameW(win32Path.c_str(), nullptr, 0), L'\0');
  const DWORD length = longPath.empty()
                           ? 0
                           : ::GetLongPathNameW(win32Path.c_str(), longPath.data(),
                                                static_cast<DWORD>(longPath.size()));
  if (length == 0 || length >= longPath.size()) {
    return std::nullopt;
  }
  longPath.resize(length);
  const auto longDosPath = shared::DosPath::fromFullPath(longPath);
  return longDosPath ? std::optional(longDosPath->str()) : std::nullopt;
}

// The key the redirection tree files what `path` names under: `path` with its 8.3
// aliases replaced by the long names they stand for. GetShortPathNameW builds paths of
// the aliases that directory listings return, so a program may name a virtual file
// through the alias of a directory on disk, while the tree holds only long names. Only
// entries on disk have aliases, so the disk resolves the longest prefix of `path` that
// ends in a component with a tilde, as the aliases the file systems generate have; an
// alias set by hand without one is left as it is.
static inline std::wstring treeKeyOf(const shared::DosPath& path)
{
  const std::wstring& text = path.str();
  for (size_t searchEnd = text.size(); searchEnd > 0;) {
    const size_t tilde = text.find_last_of(L'~', searchEnd - 1);
    if (tilde == std::wstring::npos) {
      break;
    }
    const size_t componentEnd = std::min(text.find(L'\\', tilde), text.size());
    if (const auto longPrefix = longPathOnDisk(text.substr(0, componentEnd))) {
      return *longPrefix + text.substr(componentEnd);
    }
    const size_t componentStart = text.rfind(L'\\', tilde);
    searchEnd = componentStart == std::wstring::npos ? 0 : componentStart;
  }
  return text;
}

class MapTracker
{
public:
  std::wstring lookup(const std::wstring& fromPath) const
  {
    if (!fromPath.empty()) {
      std::shared_lock<std::shared_mutex> lock(m_mutex);
      auto find = m_map.find(fromPath);
      if (find != m_map.end())
        return find->second;
    }
    return std::wstring();
  }

  bool contains(const std::wstring& fromPath) const
  {
    if (!fromPath.empty()) {
      std::shared_lock<std::shared_mutex> lock(m_mutex);
      auto find = m_map.find(fromPath);
      if (find != m_map.end())
        return true;
    }
    return false;
  }

  void insert(const std::wstring& fromPath, const std::wstring& toPath)
  {
    if (fromPath.empty())
      return;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    m_map[fromPath] = toPath;
  }

  bool erase(const std::wstring& fromPath)
  {
    if (fromPath.empty())
      return false;
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    return m_map.erase(fromPath);
  }

private:
  static WCHAR fold(WCHAR codeUnit) noexcept
  {
    if (codeUnit >= 0x80) {
      return RtlUpcaseUnicodeChar(codeUnit);
    }
    return codeUnit >= L'a' && codeUnit <= L'z'
               ? static_cast<WCHAR>(codeUnit - (L'a' - L'A'))
               : codeUnit;
  }

  struct FoldedHash
  {
    using is_transparent = void;

    size_t operator()(std::wstring_view path) const noexcept
    {
      std::uint64_t hash = 0xcbf29ce484222325;
      for (const WCHAR codeUnit : path) {
        hash = (hash ^ fold(codeUnit)) * 0x100000001b3;
      }
      return static_cast<size_t>(hash);
    }
  };

  struct FoldedEqual
  {
    using is_transparent = void;

    bool operator()(std::wstring_view lhs, std::wstring_view rhs) const noexcept
    {
      return std::ranges::equal(lhs, rhs, {}, fold, fold);
    }
  };

  mutable std::shared_mutex m_mutex;
  std::unordered_map<std::wstring, std::wstring, FoldedHash, FoldedEqual> m_map;
};

extern MapTracker k32FakeDirTracker;

class RerouteW
{
  // the key the redirection tree and the trackers file the caller's path under:
  // treeKeyOf() the path resolvePath() gives for it
  std::wstring m_RealPath{};
  // where the caller's path leads in the virtual file system, when that is elsewhere
  std::optional<shared::DosPath> m_ReroutedPath{};
  // what fileName() points to
  std::wstring m_Buffer{};
  bool m_HasFileName{false};
  bool m_PathCreated{false};
  bool m_NewReroute{false};
  bool m_MappedDirectory{false};

public:
  RerouteW() = default;

  RerouteW(RerouteW&&)            = default;
  RerouteW& operator=(RerouteW&&) = default;

  RerouteW(const RerouteW& reference)  = delete;
  RerouteW& operator=(const RerouteW&) = delete;

  // The rerouted target, or the resolved Win32 path for createFromResolved().
  // Other callers keep their original input, including a null path.
  LPCWSTR fileName() const { return m_HasFileName ? m_Buffer.c_str() : nullptr; }

  // The path of fileName() as a DOS path, for what is not a file function: the caller
  // it is handed back to, the loader or a process to start.
  LPCWSTR plainFileName() const
  {
    return m_ReroutedPath ? m_ReroutedPath->str().c_str() : fileName();
  }

  // where the caller's path leads in the virtual file system, when that is elsewhere
  const std::optional<shared::DosPath>& reroutedPath() const { return m_ReroutedPath; }

  bool wasRerouted() const { return m_ReroutedPath.has_value(); }

  bool newReroute() const { return m_NewReroute; }

  bool mappedDirectory() const noexcept { return m_MappedDirectory; }

  // the key the redirection tree files the caller's path under, once create() or
  // createNew() resolved it
  const std::wstring& treeKey() const { return m_RealPath; }

  void insertMapping(const HookContext::Ptr& context, bool directory = false)
  {
    const std::wstring& reroutedPath = m_ReroutedPath->str();
    if (directory) {
      addDirectoryMapping(context, m_RealPath, reroutedPath);

      // In case we have just created a "fake" directory, it is no longer fake and need
      // to remove it and all its parent folders from the fake map:
      std::wstring dir = reroutedPath;
      while (k32FakeDirTracker.erase(dir))
        dir = fs::path(dir).parent_path().wstring();
    } else {
      spdlog::get("hooks")->info(
          "mapping file in vfs: {}, {}",
          shared::string_cast<std::string>(m_RealPath, shared::CodePage::UTF8),
          shared::string_cast<std::string>(reroutedPath, shared::CodePage::UTF8));
      context->vfs().addFile(m_RealPath, reroutedPath);
    }
  }

  // A replacement installed since the lookup must survive deletion of the old file.
  void removeMapping(const HookContext::Ptr& context, bool directory = false)
  {
    auto& vfs            = context->vfs();
    bool dontAddToDelete = false;
    bool addToDelete     = false;
    if (wasRerouted()) {
      addToDelete = vfs.removeMapping(m_RealPath, m_ReroutedPath->str());
      if (!directory) {
        // check if this file was the last file inside a "fake" directory then remove it
        // and possibly also its fake empty parent folders:
        std::wstring parent = m_ReroutedPath->str();
        while (true) {
          parent = fs::path(parent).parent_path().wstring();
          if (k32FakeDirTracker.contains(parent)) {
            dontAddToDelete = true;
            if (RemoveDirectoryW(shared::toWin32Path(parent).c_str())) {
              k32FakeDirTracker.erase(parent);
              spdlog::get("usvfs")->info("removed empty fake directory: {}",
                                         shared::string_cast<std::string>(parent));
            } else if (GetLastError() != ERROR_DIR_NOT_EMPTY) {
              auto error = GetLastError();
              spdlog::get("usvfs")->warn("removing fake directory failed: {}, error={}",
                                         shared::string_cast<std::string>(parent),
                                         error);
              break;
            }
          } else
            break;
        }
      }
    } else {
      addToDelete = vfs.resolveCreateTarget(m_RealPath).has_value();
    }
    if (addToDelete && !dontAddToDelete) {
      vfs.addTombstone(m_RealPath, m_ReroutedPath ? m_ReroutedPath->str() : m_RealPath);
    }
  }

  static bool createFakePath(fs::path path, LPSECURITY_ATTRIBUTES securityAttributes)
  {
    // sanity and guaranteed recursion end:
    if (!path.has_relative_path())
      throw shared::windows_error(
          "createFakePath() refusing to create non-existing top level path: " +
          path.string());

    const std::wstring fileFunctionPath = shared::toWin32Path(path.wstring());
    DWORD attr                          = GetFileAttributesW(fileFunctionPath.c_str());
    DWORD err                           = GetLastError();
    if (attr != INVALID_FILE_ATTRIBUTES) {
      if (attr & FILE_ATTRIBUTE_DIRECTORY)
        return false;  // if directory already exists all is good
      else
        throw shared::windows_error("createFakePath() called on a file: " +
                                    path.string());
    }
    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
      throw shared::windows_error(
          "createFakePath() GetFileAttributesW failed on: " + path.string(), err);

    if (err != ERROR_FILE_NOT_FOUND)  // ERROR_FILE_NOT_FOUND means parent directory
                                      // already exists
      createFakePath(
          path.parent_path(),
          securityAttributes);  // otherwise create parent directory (recursively)

    BOOL res = CreateDirectoryW(fileFunctionPath.c_str(), securityAttributes);
    if (res)
      k32FakeDirTracker.insert(path.wstring(), std::wstring());
    else {
      err = GetLastError();
      throw shared::windows_error(
          "createFakePath() CreateDirectoryW failed on: " + path.string(), err);
    }
    return true;
  }

  static bool addDirectoryMapping(const HookContext::Ptr& context,
                                  const fs::path& originalPath,
                                  const fs::path& reroutedPath)
  {
    if (originalPath.empty() || reroutedPath.empty()) {
      spdlog::get("hooks")->error("RerouteW::addDirectoryMapping failed: {}, {}",
                                  shared::string_cast<std::string>(
                                      originalPath.wstring(), shared::CodePage::UTF8)
                                      .c_str(),
                                  shared::string_cast<std::string>(
                                      reroutedPath.wstring(), shared::CodePage::UTF8)
                                      .c_str());
      return false;
    }

    const auto lookupParent =
        context->vfs().findNode(originalPath.parent_path().native());
    if (!lookupParent || lookupParent->target.empty()) {
      if (!addDirectoryMapping(context, originalPath.parent_path(),
                               reroutedPath.parent_path())) {
        spdlog::get("hooks")->error("RerouteW::addDirectoryMapping failed: {}, {}",
                                    shared::string_cast<std::string>(
                                        originalPath.wstring(), shared::CodePage::UTF8)
                                        .c_str(),
                                    shared::string_cast<std::string>(
                                        reroutedPath.wstring(), shared::CodePage::UTF8)
                                        .c_str());
        return false;
      }
    }

    auto target = reroutedPath.wstring();
    if (target.back() != L'\\') {
      target.push_back(L'\\');
    }
    context->vfs().addDirectory(originalPath.native(), target,
                                shared::VFS_FLAG_CREATETARGET);

    fs::directory_iterator end_itr;

    // cycle through the directory; the tree names its entries after reroutedPath, not
    // after the form the iterator takes it in
    for (fs::directory_iterator itr(shared::toWin32Path(reroutedPath.wstring()));
         itr != end_itr; ++itr) {
      // If it's not a directory, add it to the VFS, if it is recurse into it
      if (is_regular_file(itr->path())) {
        const auto name = itr->path().filename();
        context->vfs().addFile((originalPath / name).native(),
                               (reroutedPath / name).native());
      } else {
        addDirectoryMapping(context, originalPath / itr->path().filename(),
                            reroutedPath / itr->path().filename());
      }
    }

    return true;
  }

  template <class char_t>
  static bool interestingPathImpl(const char_t* inPath)
  {
    if (!inPath || !inPath[0])
      return false;
    // ignore \\.\ unless its a \\.\?:
    if (inPath[0] == '\\' && inPath[1] == '\\' && inPath[2] == '.' &&
        inPath[3] == '\\' && (!inPath[4] || inPath[5] != ':'))
      return false;
    // ignore L"hid#":
    if ((inPath[0] == 'h' || inPath[0] == 'H') &&
        ((inPath[1] == 'i' || inPath[1] == 'I')) &&
        ((inPath[2] == 'd' || inPath[2] == 'D')) && inPath[3] == '#')
      return false;
    return true;
  }

  static bool interestingPath(const char* inPath)
  {
    return interestingPathImpl(inPath);
  }
  static bool interestingPath(const wchar_t* inPath)
  {
    return interestingPathImpl(inPath);
  }

  // The caller's path as the file functions resolve it, but with the current directory
  // the hooks track; nothing for a null path or one to no drive or share.
  static std::optional<shared::DosPath> resolvePath(const wchar_t* inPath)
  {
    if (inPath == nullptr) {
      return std::nullopt;
    }
    const auto path =
        shared::DosPath::fromWin32(inPath, trackedCurrentDirectory(inPath));
    return path ? localDrivePath(*path) : path;
  }

  static RerouteW create(const HookContext::ConstPtr& context,
                         const HookCallContext& callContext, const wchar_t* inPath,
                         bool inverse = false)
  {
    RerouteW result(inPath);
    if (!interestingPath(inPath) || !callContext.active()) {
      return result;
    }
    if (const auto path = resolvePath(inPath)) {
      result.applyMapping(context->vfs(), *path, inverse);
    }
    return result;
  }

  static RerouteW createFromNtDosPath(const HookContext::ConstPtr& context,
                                      const HookCallContext& callContext,
                                      const wchar_t* inPath,
                                      const shared::DosPath& ntDosPath)
  {
    RerouteW result(inPath);
    if (!interestingPath(inPath) || !callContext.active()) {
      return result;
    }
    result.applyMapping(context->vfs(), localDrivePath(ntDosPath), false);
    return result;
  }

  static RerouteW createFromResolved(const HookContext::ConstPtr& context,
                                     const HookCallContext& callContext,
                                     const wchar_t* inPath,
                                     const std::optional<shared::DosPath>& resolvedPath,
                                     bool inverse = false)
  {
    if (!interestingPath(inPath) || !callContext.active() || !resolvedPath) {
      return RerouteW(inPath);
    }
    RerouteW result;
    result.applyMapping(context->vfs(), *resolvedPath, inverse);
    if (!result.wasRerouted()) {
      // The tracked working directory may differ from the process's. Preserve
      // verbatim names that Win32 would otherwise normalize a second time.
      result.m_Buffer      = resolvedPath->win32Path();
      result.m_HasFileName = true;
    }
    return result;
  }

  static RerouteW createNew(const HookContext::ConstPtr& context,
                            const HookCallContext& callContext, LPCWSTR inPath,
                            bool createPath                          = true,
                            LPSECURITY_ATTRIBUTES securityAttributes = nullptr)
  {
    RerouteW result(inPath);
    if (!interestingPath(inPath) || !callContext.active()) {
      return result;
    }
    const auto path = resolvePath(inPath);
    if (!path) {
      return result;
    }
    result.m_RealPath = treeKeyOf(*path);

    const auto& vfs = context->vfs();
    auto target     = vfs.findTombstone(result.m_RealPath,
                                        shared::VfsNamespace::TombstoneUse::Recreate);
    if (!target) {
      target = vfs.resolveCreateTarget(result.m_RealPath);
    }
    if (!target) {
      return result;
    }
    result.rerouteTo(*target);
    if (!result.wasRerouted()) {
      return result;
    }
    if (createPath) {
      try {
        FunctionGroupLock lock(MutExHookGroup::ALL_GROUPS);
        result.m_PathCreated = createFakePath(
            fs::path(result.m_ReroutedPath->str()).parent_path(), securityAttributes);
      } catch (const std::exception& e) {
        spdlog::get("hooks")->error("failed to create {}: {}",
                                    shared::string_cast<std::string>(*target),
                                    e.what());
      }
    }
    result.m_NewReroute = true;
    return result;
  }

  static RerouteW createOrNew(const HookContext::ConstPtr& context,
                              const HookCallContext& callContext, LPCWSTR inPath,
                              bool createPath                          = true,
                              LPSECURITY_ATTRIBUTES securityAttributes = nullptr)
  {
    {
      auto res = create(context, callContext, inPath);
      if (res.wasRerouted() || !interestingPath(inPath) || !callContext.active() ||
          pathExists(inPath))
        return std::move(res);
    }
    return createNew(context, callContext, inPath, createPath, securityAttributes);
  }

  static RerouteW noReroute(LPCWSTR inPath)
  {
    RerouteW result;
    if (inPath)
      result.m_Buffer = inPath;
    if (inPath && inPath[0] && !shared::startswith(inPath, L"hid#"))
      std::replace(result.m_Buffer.begin(), result.m_Buffer.end(), L'/', L'\\');
    result.m_HasFileName = true;
    return result;
  }

private:
  // the caller's path as it is, for fileName() to take until it is rerouted
  explicit RerouteW(const wchar_t* inPath)
      : m_Buffer(inPath != nullptr ? inPath : L""), m_HasFileName(inPath != nullptr)
  {}

  // An administrative share of this machine, "\\localhost\C$\dir", names the path on
  // the drive the redirection tree keys it by.
  static shared::DosPath localDrivePath(const shared::DosPath& path)
  {
    if (!path.isUnc()) {
      return path;
    }
    const std::wstring_view text = path.str();
    for (const std::wstring_view host : {LR"(\\localhost\)", LR"(\\127.0.0.1\)"}) {
      if (!shared::ntCiStartsWith(text, host)) {
        continue;
      }
      // "C$" followed by nothing or the path on the drive
      const std::wstring_view share = text.substr(host.size());
      if (share.size() < 2 || share[1] != L'$' ||
          (share.size() > 2 && share[2] != L'\\')) {
        continue;
      }
      const std::wstring drivePath =
          std::wstring{share[0], L':', L'\\'} +
          std::wstring(share.substr(std::min<size_t>(share.size(), 3)));
      return shared::DosPath::fromFullPath(drivePath).value_or(path);
    }
    return path;
  }

  void applyMapping(const shared::VfsNamespace& vfs, const shared::DosPath& path,
                    bool inverse)
  {
    m_RealPath = treeKeyOf(path);
    if (const auto deleted = vfs.findTombstone(
            m_RealPath, shared::VfsNamespace::TombstoneUse::Recreate)) {
      rerouteTo(*deleted);
      m_NewReroute = wasRerouted();
    } else if (inverse) {
      if (const auto target = vfs.findInverse(m_RealPath)) {
        rerouteTo(*target);
      }
    } else if (const auto node = vfs.findNode(m_RealPath);
               node && !(node->flags & shared::VFS_FLAG_DUMMY) &&
               !node->target.empty()) {
      rerouteTo(node->target);
      m_MappedDirectory = wasRerouted() && (node->flags & shared::VFS_FLAG_DIRECTORY);
    }
  }

  // reroutes to `target`, a path usvfs holds itself
  void rerouteTo(const std::wstring& target)
  {
    m_ReroutedPath = shared::DosPath::fromFullPath(target);
    if (!m_ReroutedPath) {
      spdlog::get("hooks")->warn("not rerouting to a path to no drive or share: {}",
                                 shared::string_cast<std::string>(target));
      return;
    }
    m_Buffer      = m_ReroutedPath->win32Path();
    m_HasFileName = true;
  }
};

class CreateRerouter
{
public:
  bool rerouteCreate(
      const HookContext::ConstPtr& context, const HookCallContext& callContext,
      LPCWSTR lpFileName, DWORD& dwCreationDisposition, DWORD dwDesiredAccess,
      LPSECURITY_ATTRIBUTES lpSecurityAttributes, bool nonDirectoryFile = false,
      const std::optional<shared::DosPath>& resolvedNtPath = std::nullopt)
  {
    if (dwCreationDisposition == OPEN_EXISTING) {
      // Probe disk attributes only when a directory mapping may share a physical
      // counterpart, a tombstone hides a deleted entry, or the caller allows
      // opening a directory on a rerouted path.
      m_reroute = resolvedNtPath
                      ? RerouteW::createFromNtDosPath(context, callContext, lpFileName,
                                                      *resolvedNtPath)
                      : RerouteW::create(context, callContext, lpFileName);
      if (!m_reroute.wasRerouted() ||
          (!m_reroute.newReroute() && !m_reroute.mappedDirectory() &&
           nonDirectoryFile)) {
        return true;
      }
      const DWORD virtAttr = GetFileAttributesW(lpFileName);
      m_isDir =
          virtAttr != INVALID_FILE_ATTRIBUTES && (virtAttr & FILE_ATTRIBUTE_DIRECTORY);
      if (m_isDir && pathIsDirectory(lpFileName)) {
        m_reroute = RerouteW::noReroute(lpFileName);
      }
      return true;
    }
    enum class Open
    {
      existing,
      create,
      empty
    };
    Open open = Open::existing;

    // Notice since we are calling our patched GetFileAttributesW here this will also
    // check virtualized paths
    DWORD virtAttr = GetFileAttributesW(lpFileName);
    bool isFile    = virtAttr != INVALID_FILE_ATTRIBUTES &&
                     (virtAttr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    m_isDir =
        virtAttr != INVALID_FILE_ATTRIBUTES && (virtAttr & FILE_ATTRIBUTE_DIRECTORY);

    switch (dwCreationDisposition) {
    case CREATE_ALWAYS:
      open = Open::create;
      if (isFile || m_isDir) {
        m_error = ERROR_ALREADY_EXISTS;
      }
      break;

    case CREATE_NEW:
      if (isFile || m_isDir) {
        m_error = ERROR_FILE_EXISTS;
        return false;
      } else {
        open = Open::create;
      }
      break;

    case OPEN_ALWAYS:
      if (isFile || m_isDir) {
        m_error = ERROR_ALREADY_EXISTS;
      } else {
        open = Open::create;
      }
      break;

    case TRUNCATE_EXISTING:
      if ((dwDesiredAccess & GENERIC_WRITE) == 0) {
        m_error = ERROR_INVALID_PARAMETER;
        return false;
      }
      if (isFile || m_isDir)
        open = Open::empty;
      break;
    }

    if (m_isDir && pathIsDirectory(lpFileName))
      m_reroute = RerouteW::noReroute(lpFileName);
    else
      m_reroute = RerouteW::create(context, callContext, lpFileName);

    if (m_reroute.wasRerouted() && open == Open::create &&
        pathIsDirectory(m_reroute.fileName()))
      m_reroute = RerouteW::createNew(context, callContext, lpFileName, true,
                                      lpSecurityAttributes);

    if (!m_isDir && !isFile && !m_reroute.wasRerouted() &&
        (open == Open::create || open == Open::empty)) {
      m_reroute = RerouteW::createNew(context, callContext, lpFileName, true,
                                      lpSecurityAttributes);

      bool newFile =
          !m_reroute.wasRerouted() && pathDirectlyAvailable(m_reroute.fileName());
      if (newFile && open == Open::empty)
        // TRUNCATE_EXISTING will fail since the new file doesn't exist, so change
        // disposition:
        dwCreationDisposition = CREATE_ALWAYS;
    }

    return true;
  }

  // rerouteNew is used for rerouting the destination of copy/move operations. Assumes
  // that the call will be skipped if false is returned.
  bool rerouteNew(const HookContext::ConstPtr& context, HookCallContext& callContext,
                  LPCWSTR lpFileName, bool replaceExisting, const char* hookName)
  {
    DWORD disposition = replaceExisting ? CREATE_ALWAYS : CREATE_NEW;
    if (!rerouteCreate(context, callContext, lpFileName, disposition, GENERIC_WRITE,
                       nullptr)) {
      spdlog::get("hooks")->info(
          "{} guaranteed failure, skipping original call: {}, replaceExisting={}, "
          "error={}",
          hookName,
          shared::string_cast<std::string>(lpFileName, shared::CodePage::UTF8),
          replaceExisting ? "true" : "false", error());

      callContext.updateLastError(error());
      return false;
    }
    return true;
  }

  void updateResult(HookCallContext& callContext, bool success)
  {
    m_originalError = callContext.lastError();
    if (success) {
      // m_error != ERROR_SUCCESS means we are overriding the error on success
      if (m_error == ERROR_SUCCESS)
        m_error = m_originalError;
    } else if (m_originalError == ERROR_PATH_NOT_FOUND && m_directlyAvailable)
      m_error = ERROR_FILE_NOT_FOUND;
    else
      m_error = m_originalError;
    if (m_error != m_originalError)
      callContext.updateLastError(m_error);
  }

  DWORD error() const { return m_error; }
  DWORD originalError() const { return m_originalError; }
  bool changedError() const { return m_error != m_originalError; }

  bool isDir() const { return m_isDir; }
  bool newReroute() const { return m_reroute.newReroute(); }
  bool wasRerouted() const { return m_reroute.wasRerouted(); }
  const std::wstring& treeKey() const { return m_reroute.treeKey(); }
  LPCWSTR fileName() const { return m_reroute.fileName(); }
  LPCWSTR plainFileName() const { return m_reroute.plainFileName(); }
  const std::optional<shared::DosPath>& reroutedPath() const
  {
    return m_reroute.reroutedPath();
  }

  void insertMapping(const HookContext::Ptr& context, bool directory = false)
  {
    m_reroute.insertMapping(context, directory);
  }

private:
  DWORD m_error            = ERROR_SUCCESS;
  DWORD m_originalError    = ERROR_SUCCESS;
  bool m_directlyAvailable = false;
  bool m_isDir             = false;
  RerouteW m_reroute;
};

}  // namespace usvfs
