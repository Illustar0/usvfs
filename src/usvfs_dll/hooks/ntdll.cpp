#include "ntdll.h"

#include <algorithm>
#include <boost/filesystem.hpp>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include <loghelpers.h>
#include <stringcast.h>
#include <stringutils.h>
#include <unicodestring.h>
#include <usvfs.h>

#include "../hookcallcontext.h"
#include "../hookcontext.h"
#include "../maptracker.h"
#include "../stringcast_boost.h"

#include "directory_scan.h"
#include "handle_tracker.h"

namespace ulog = usvfs::log;
namespace ush  = usvfs::shared;

using usvfs::UnicodeString;

// flag definitions below are copied from winternl.h
#define FILE_SUPERSEDE 0x00000000
#define FILE_OPEN 0x00000001
#define FILE_CREATE 0x00000002
#define FILE_OPEN_IF 0x00000003
#define FILE_OVERWRITE 0x00000004
#define FILE_OVERWRITE_IF 0x00000005
#define FILE_MAXIMUM_DISPOSITION 0x00000005

class RedirectionInfo
{
public:
  UnicodeString path;
  bool redirected;

  RedirectionInfo() {}
  RedirectionInfo(UnicodeString path, bool redirected)
      : path(std::move(path)), redirected(redirected)
  {}
};

HandleTracker& ntdllHandleTracker = *new HandleTracker;

UnicodeString CreateUnicodeString(const OBJECT_ATTRIBUTES* objectAttributes)
{
  const HANDLE root = objectAttributes->RootDirectory;
  UnicodeString result =
      root != nullptr ? ntdllHandleTracker.lookup(root) : UnicodeString();
  if (objectAttributes->ObjectName != nullptr) {
    result.appendPath(objectAttributes->ObjectName);
  }
  return result;
}

std::ostream& operator<<(std::ostream& os, const _UNICODE_STRING& str)
{
  try {
    // TODO this does not correctly support surrogate pairs
    // since the size used here is the number of 16-bit characters in the buffer
    // whereas
    // toNarrow expects the actual number of characters.
    // It will always underestimate though, so worst case scenario we truncate
    // the string
    os << ush::string_cast<std::string>(str.Buffer, ush::CodePage::UTF8,
                                        str.Length / sizeof(WCHAR));
  } catch (const std::exception& e) {
    os << e.what();
  }

  return os;
}

std::ostream& operator<<(std::ostream& os, POBJECT_ATTRIBUTES attr)
{
  if (!attr || !attr->ObjectName) {
    return os << "<null>";
  }
  return operator<<(os, *attr->ObjectName);
}

RedirectionInfo applyReroute(const usvfs::HookContext::ConstPtr& context,
                             const usvfs::HookCallContext& callContext,
                             const UnicodeString& inPath)
{
  if (!callContext.active()) {
    return {inPath, false};
  }
  // a name relative to a directory handle the hooks do not track names no path the
  // redirection tree holds
  const auto path = ush::DosPath::fromNt(
      std::wstring_view(static_cast<LPCWSTR>(inPath), inPath.size()));
  if (!path) {
    return {inPath, false};
  }

  const auto key = usvfs::treeKeyOf(path->localDrivePath());
  auto target    = context->vfs().findTombstone(key);
  if (!target) {
    auto node = context->vfs().findNode(key);
    if (!node || (node->flags & ush::VFS_FLAG_DUMMY) || node->target.empty()) {
      return {inPath, false};
    }
    target = std::move(node->target);
  }
  if (const auto reroutedPath = ush::DosPath::fromFullPath(*target)) {
    return {reroutedPath->ntPath(), true};
  }
  return {inPath, false};
}

RedirectionInfo applyReroute(const usvfs::CreateRerouter& rerouter,
                             const UnicodeString& inPath)
{
  const auto& reroutedPath = rerouter.reroutedPath();
  return reroutedPath ? RedirectionInfo(reroutedPath->ntPath(), true)
                      : RedirectionInfo(inPath, false);
}

RedirectionInfo applyReroute(const usvfs::HookContext::ConstPtr& context,
                             const usvfs::HookCallContext& callContext,
                             POBJECT_ATTRIBUTES inAttributes)
{
  return applyReroute(context, callContext, CreateUnicodeString(inAttributes));
}

int NextDividableBy(int number, int divider)
{
  return static_cast<int>(
      ceilf(static_cast<float>(number) / static_cast<float>(divider)) * divider);
}

// Something is trying to create a variety of files starting with "\Device\",
// such as "\Device\DeviceApi\Dev\Query", "\Device\MMCSS\MmThread",
// "\Device\DeviceApi\CMNotify", etc.
//
// This used to create a bunch of spurious "Device" and "MMCSS" folders when
// using Explorer++. Some of these names seem to part of PnP, others from the
// "Multimedia Class Scheduler Service".
//
// There's basically zero information on this stuff online.
//
// Regardless, these files ended up being rerouted, so they became something
// like C:\game\Data\Somewhere\Device\MMCSS\MmThread, which ended up being
// rerouted to overwrite and created as a fake path
// "overwrite\Somewhere\Device\MMCSS"
//
// These paths are weird, they feel like pipes or something. It's not clear how
// they should be reliably recognized, so this is a hardcoded check for any
// path that starts with "\Device\". These paths will be forwarded directly
// to NtCreateFile/NtOpenFile
//
bool isDeviceFile(std::wstring_view name)
{
  static const std::wstring_view DevicePrefix(L"\\Device\\");

  // starts with
  if (name.size() < DevicePrefix.size()) {
    return false;
  } else {
    return (_wcsnicmp(name.data(), DevicePrefix.data(), DevicePrefix.size()) == 0);
  }
}

NTSTATUS WINAPI usvfs::hook_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    FILE_INFORMATION_CLASS FileInformationClass, BOOLEAN ReturnSingleEntry,
    PUNICODE_STRING FileName, BOOLEAN RestartScan)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;
  const ULONG queryFlags = (ReturnSingleEntry ? SL_RETURN_SINGLE_ENTRY : 0) |
                           (RestartScan ? SL_RESTART_SCAN : 0);
  const DirectoryQuery query{.handle           = FileHandle,
                             .event            = Event,
                             .apcRoutine       = ApcRoutine,
                             .apcContext       = ApcContext,
                             .statusBlock      = IoStatusBlock,
                             .buffer           = FileInformation,
                             .length           = Length,
                             .informationClass = FileInformationClass,
                             .fileName         = FileName,
                             .flags            = queryFlags,
                             .isEx             = false};

  HOOK_START_GROUP(MutExHookGroup::FIND_FILES)
  if (!callContext.active()) {
    return queryNative(query);
  }
  return queryDirectory(query);
  HOOK_END_WITH_RESULT(STATUS_UNEXPECTED_IO_ERROR)
}

NTSTATUS WINAPI usvfs::hook_NtQueryDirectoryFileEx(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    FILE_INFORMATION_CLASS FileInformationClass, ULONG QueryFlags,
    PUNICODE_STRING FileName)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;
  const DirectoryQuery query{.handle           = FileHandle,
                             .event            = Event,
                             .apcRoutine       = ApcRoutine,
                             .apcContext       = ApcContext,
                             .statusBlock      = IoStatusBlock,
                             .buffer           = FileInformation,
                             .length           = Length,
                             .informationClass = FileInformationClass,
                             .fileName         = FileName,
                             .flags            = QueryFlags,
                             .isEx             = true};

  HOOK_START_GROUP(MutExHookGroup::FIND_FILES)
  if (!callContext.active()) {
    return queryNative(query);
  }
  return queryDirectory(query);
  HOOK_END_WITH_RESULT(STATUS_UNEXPECTED_IO_ERROR)
}

// The name the system gives the file or directory at `path`, an NT path, when it
// exists.
static std::optional<std::wstring> existingObjectNameOf(std::wstring_view path)
{
  UnicodeString name(path.data(), path.size());
  OBJECT_ATTRIBUTES attributes{
      sizeof(OBJECT_ATTRIBUTES), nullptr, static_cast<PUNICODE_STRING>(name),
      OBJ_CASE_INSENSITIVE,      nullptr, nullptr};
  IO_STATUS_BLOCK status;
  HANDLE handle = INVALID_HANDLE_VALUE;
  // opened natively, as the hooks would reroute a path the redirection tree holds
  usvfs::FunctionGroupLock lock(usvfs::MutExHookGroup::ALL_GROUPS);
  if (::NtOpenFile(&handle, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &status,
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                   FILE_OPEN_FOR_BACKUP_INTENT | FILE_SYNCHRONOUS_IO_NONALERT) < 0) {
    return std::nullopt;
  }
  struct NtCloseDeleter
  {
    void operator()(HANDLE file) const noexcept { ::NtClose(file); }
  };
  const std::unique_ptr<void, NtCloseDeleter> probe(handle);
  alignas(OBJECT_NAME_INFORMATION) std::byte stackBuffer[4096];
  ULONG requiredBytes = 0;
  NTSTATUS queried =
      ::NtQueryObject(probe.get(), ObjectNameInformation, stackBuffer,
                      static_cast<ULONG>(sizeof(stackBuffer)), &requiredBytes);
  std::unique_ptr<std::byte[]> heapBuffer;
  if (queried == STATUS_BUFFER_OVERFLOW || queried == STATUS_INFO_LENGTH_MISMATCH) {
    static_assert(alignof(OBJECT_NAME_INFORMATION) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
    const auto heapBytes =
        std::max<size_t>(requiredBytes, sizeof(OBJECT_NAME_INFORMATION) +
                                            std::numeric_limits<USHORT>::max() + 1);
    heapBuffer = std::make_unique_for_overwrite<std::byte[]>(heapBytes);
    queried    = ::NtQueryObject(probe.get(), ObjectNameInformation, heapBuffer.get(),
                                 static_cast<ULONG>(heapBytes), nullptr);
  }
  if (queried < 0) {
    return std::nullopt;
  }
  const auto* information = reinterpret_cast<const OBJECT_NAME_INFORMATION*>(
      heapBuffer ? heapBuffer.get() : stackBuffer);
  return std::wstring(information->Name.Buffer,
                      information->Name.Length / sizeof(wchar_t));
}

// The name NtQueryObject gives a file at `path`, the NT path the hooks track for it:
// the name the system gives its deepest ancestor that exists, followed by the rest of
// the path, or `path` itself where none exists. Only the system knows that name, which
// depends on what the path crosses, such as a subst drive, a mount point or a junction,
// and on the system itself: Windows names files \Device\HarddiskVolume1\..., Wine
// \??\C:\....
static std::wstring objectNameOf(std::wstring_view path)
{
  for (size_t prefixLength = path.size(); prefixLength > 1;) {
    if (auto name = existingObjectNameOf(path.substr(0, prefixLength))) {
      const std::wstring_view rest = path.substr(prefixLength);
      if (!rest.empty() && !name->ends_with(L'\\')) {
        name->push_back(L'\\');
      }
      return name->append(rest);
    }
    // the parent with its separator, which keeps a drive's root "\??\C:\"
    const size_t separator = path.find_last_of(L'\\', prefixLength - 2);
    if (separator == std::wstring_view::npos) {
      break;
    }
    prefixLength = separator + 1;
  }
  return std::wstring(path);
}

DLLEXPORT NTSTATUS WINAPI usvfs::hook_NtQueryObject(
    HANDLE Handle, OBJECT_INFORMATION_CLASS ObjectInformationClass,
    PVOID ObjectInformation, ULONG ObjectInformationLength, PULONG ReturnLength)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;
  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::FILE_ATTRIBUTES)
  if (!callContext.active()) {
    return ::NtQueryObject(Handle, ObjectInformationClass, ObjectInformation,
                           ObjectInformationLength, ReturnLength);
  }

  PRE_REALCALL
  res = ::NtQueryObject(Handle, ObjectInformationClass, ObjectInformation,
                        ObjectInformationLength, ReturnLength);
  POST_REALCALL

  // we handle both SUCCESS and BUFFER_OVERFLOW since the fixed name might be
  // smaller than the original one
  //
  // we only handle STATUS_INFO_LENGTH_MISMATCH if ReturnLength is not NULL since
  // this is only returned if the length is too small to hold the structure itself
  // (regardless of the name), in which case, we need to compute our own ReturnLength
  //
  if ((res == STATUS_SUCCESS || res == STATUS_BUFFER_OVERFLOW ||
       (res == STATUS_INFO_LENGTH_MISMATCH && ReturnLength)) &&
      (ObjectInformationClass == ObjectNameInformation)) {
    const auto entry = ntdllHandleTracker.find(Handle);
    if (!entry) {
      return res;
    }
    // A handle can outlive its mapping. Only the virtual name is cached.
    const auto redir = applyReroute(READ_CONTEXT(), callContext, entry->path);

    OBJECT_NAME_INFORMATION* info =
        reinterpret_cast<OBJECT_NAME_INFORMATION*>(ObjectInformation);

    if (redir.redirected) {
      const auto name    = entry->objectName(HookContext::generation(), objectNameOf);
      const auto& buffer = *name;

      const auto requiredLength =
          sizeof(OBJECT_NAME_INFORMATION) + (buffer.size() + 1) * sizeof(WCHAR);
      if (ReturnLength) {
        *ReturnLength = static_cast<ULONG>(requiredLength);
      }

      if (ObjectInformationLength < requiredLength) {
        if (res != STATUS_INFO_LENGTH_MISMATCH) {
          res = STATUS_BUFFER_OVERFLOW;
        }
      } else {
        const auto capacity =
            (ObjectInformationLength - sizeof(OBJECT_NAME_INFORMATION)) / sizeof(WCHAR);
        auto* unicodeBuffer = reinterpret_cast<LPWSTR>(info + 1);
        wmemcpy_s(unicodeBuffer, capacity, buffer.c_str(), buffer.size() + 1);

        constexpr size_t kMaxUnicodeChars =
            std::numeric_limits<USHORT>::max() / sizeof(WCHAR);
        info->Name.Buffer = unicodeBuffer;
        info->Name.Length = static_cast<USHORT>(
            std::min(buffer.size(), kMaxUnicodeChars) * sizeof(WCHAR));
        info->Name.MaximumLength = static_cast<USHORT>(
            std::min(buffer.size() + 1, kMaxUnicodeChars) * sizeof(WCHAR));

        res = STATUS_SUCCESS;
      }
    }

    auto logger = LOG_CALL()
                      .PARAMWRAP(res)
                      .PARAM(ObjectInformationLength)
                      .addParam("return_length", ReturnLength ? *ReturnLength : -1)
                      .addParam("tracker_path", entry->path)
                      .PARAM(ObjectInformationClass)
                      .PARAM(redir.redirected)
                      .PARAM(redir.path);

    if (res == STATUS_SUCCESS) {
      logger.addParam("name_info", info->Name);
    } else {
      logger.addParam("name_info", "");
    }
  }

  HOOK_END
  return res;
}

DLLEXPORT NTSTATUS WINAPI usvfs::hook_NtQueryInformationFile(
    HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
    ULONG Length, FILE_INFORMATION_CLASS FileInformationClass)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;
  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::FILE_ATTRIBUTES)
  if (!callContext.active()) {
    return ::NtQueryInformationFile(FileHandle, IoStatusBlock, FileInformation, Length,
                                    FileInformationClass);
  }

  PRE_REALCALL
  res = ::NtQueryInformationFile(FileHandle, IoStatusBlock, FileInformation, Length,
                                 FileInformationClass);
  POST_REALCALL

  // we handle both SUCCESS and BUFFER_OVERFLOW since the fixed name might be
  // smaller than the original one
  //
  // we do not handle STATUS_INFO_LENGTH_MISMATCH because this is only returned if
  // the length is too small to old the structure itself (regardless of the name)
  //
  // TODO: currently, this does not handle STATUS_BUFFER_OVERLOW for ALL information
  // because most of the structures would need to be manually filled, which is very
  // complicated - this should not pose huge issue
  //
  if (((res == STATUS_SUCCESS || res == STATUS_BUFFER_OVERFLOW) &&
       (FileInformationClass == FileNameInformation ||
        FileInformationClass == FileNormalizedNameInformation)) ||
      (res == STATUS_SUCCESS && FileInformationClass == FileAllInformation)) {

    const auto trackerInfo = ntdllHandleTracker.lookup(FileHandle);
    const auto redir       = applyReroute(READ_CONTEXT(), callContext, trackerInfo);

    // TODO: difference between FileNameInformation and FileNormalizedNameInformation

    // maximum length in bytes - the required length is
    // - for ALL, 100 + the number of bytes in the name (not account for null character)
    // - for NAME, 4 + the number of bytes in the name (not accounting for null
    // character)
    //
    // it is close to the sizeof the structure + the number of bytes in the name, except
    // for the alignment that gives us a bit more space
    //
    ULONG prefixStructLength;
    FILE_NAME_INFORMATION* info;
    if (FileInformationClass == FileAllInformation) {
      info = &reinterpret_cast<FILE_ALL_INFORMATION*>(FileInformation)->NameInformation;
      prefixStructLength = sizeof(FILE_ALL_INFORMATION) - 4;
    } else {
      info               = reinterpret_cast<FILE_NAME_INFORMATION*>(FileInformation);
      prefixStructLength = sizeof(FILE_NAME_INFORMATION) - 4;
    }

    if (redir.redirected) {
      const auto path = ush::DosPath::fromNt(
          std::wstring_view(static_cast<LPCWSTR>(trackerInfo), trackerInfo.size()));
      if (!path) {
        return res;
      }
      const auto name           = path->deviceRelativePath();
      const auto nameBytes      = name.size() * sizeof(WCHAR);
      const auto requiredLength = prefixStructLength + nameBytes;
      if (Length < requiredLength) {
        res = STATUS_BUFFER_OVERFLOW;
      } else {
        // not using SetInfoFilename because the length is not set and we do not need to
        // 0-out the memory here
        info->FileNameLength = static_cast<ULONG>(nameBytes);
        wmemcpy(info->FileName, name.data(), name.size());
        res = STATUS_SUCCESS;

        // update status block, Information is the number of bytes written, basically
        // the required length
        IoStatusBlock->Status      = STATUS_SUCCESS;
        IoStatusBlock->Information = static_cast<ULONG_PTR>(requiredLength);
      }
    }

    LOG_CALL()
        .PARAMWRAP(res)
        .addParam("tracker_path", trackerInfo)
        .PARAM(FileInformationClass)
        .PARAM(redir.redirected)
        .PARAM(redir.path)
        .addParam("name_info", res == STATUS_SUCCESS
                                   ? std::wstring{info->FileName,
                                                  info->FileNameLength / sizeof(WCHAR)}
                                   : std::wstring{});
  }

  HOOK_END
  return res;
}

class AdjustedObjectAttributes
{
public:
  // ObjectName borrows redirInfo.path, so redirInfo must outlive this object.
  AdjustedObjectAttributes(RedirectionInfo& redirInfo,
                           POBJECT_ATTRIBUTES attributeTemplate) noexcept
      : m_attributes(attributeTemplate)
  {
    if (redirInfo.redirected && attributeTemplate != nullptr) {
      m_storage               = *attributeTemplate;
      m_storage.RootDirectory = nullptr;
      m_storage.ObjectName    = static_cast<PUNICODE_STRING>(redirInfo.path);
      m_attributes            = &m_storage;
    }
  }

  AdjustedObjectAttributes(const AdjustedObjectAttributes&)            = delete;
  AdjustedObjectAttributes& operator=(const AdjustedObjectAttributes&) = delete;
  AdjustedObjectAttributes(AdjustedObjectAttributes&&)                 = delete;
  AdjustedObjectAttributes& operator=(AdjustedObjectAttributes&&)      = delete;

  POBJECT_ATTRIBUTES get() const noexcept { return m_attributes; }

private:
  OBJECT_ATTRIBUTES m_storage{};
  POBJECT_ATTRIBUTES m_attributes{nullptr};
};

DLLEXPORT NTSTATUS WINAPI usvfs::hook_NtQueryInformationByName(
    POBJECT_ATTRIBUTES ObjectAttributes, PIO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, FILE_INFORMATION_CLASS FileInformationClass)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;
  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::FILE_ATTRIBUTES)

  if (!callContext.active() || ObjectAttributes == nullptr) {
    return ::NtQueryInformationByName(ObjectAttributes, IoStatusBlock, FileInformation,
                                      Length, FileInformationClass);
  }

  RedirectionInfo redir =
      applyReroute(READ_CONTEXT(), callContext, CreateUnicodeString(ObjectAttributes));

  if (redir.redirected) {
    const AdjustedObjectAttributes adjustedAttributes(redir, ObjectAttributes);

    PRE_REALCALL
    res = ::NtQueryInformationByName(adjustedAttributes.get(), IoStatusBlock,
                                     FileInformation, Length, FileInformationClass);
    POST_REALCALL

    LOG_CALL()
        .PARAMWRAP(res)
        .addParam("input_path", ObjectAttributes)
        .addParam("reroute_path", redir.path);
  } else {
    PRE_REALCALL
    res = ::NtQueryInformationByName(ObjectAttributes, IoStatusBlock, FileInformation,
                                     Length, FileInformationClass);
    POST_REALCALL
  }

  HOOK_END
  return res;
}

NTSTATUS ntdll_mess_NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
                               POBJECT_ATTRIBUTES ObjectAttributes,
                               PIO_STATUS_BLOCK IoStatusBlock, ULONG ShareAccess,
                               ULONG OpenOptions,
                               std::optional<UnicodeString>& trackedPath)
{
  using namespace usvfs;

  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::OPEN_FILE)
  if (!callContext.active() || ObjectAttributes == nullptr) {
    return ::NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                        ShareAccess, OpenOptions);
  }

  UnicodeString fullName = CreateUnicodeString(ObjectAttributes);
  ON_BLOCK_EXIT([&] {
    trackedPath = std::move(fullName);
  });
  if (fullName.size() == 0 || isDeviceFile(static_cast<LPCWSTR>(fullName))) {
    return ::NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                        ShareAccess, OpenOptions);
  }

  const HANDLE root = ObjectAttributes->RootDirectory;
  if (root != nullptr && GetFileSize(root, nullptr) != INVALID_FILE_SIZE) {
    const UnicodeString rootPath = ntdllHandleTracker.lookup(root);
    if (GetFileAttributesW(static_cast<LPCWSTR>(rootPath)) == INVALID_FILE_ATTRIBUTES) {
      return ::NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                          ShareAccess, OpenOptions);
    }
  }

  RedirectionInfo redir = applyReroute(READ_CONTEXT(), callContext, fullName);
  const AdjustedObjectAttributes adjustedAttributes(redir, ObjectAttributes);

  PRE_REALCALL
  res = ::NtOpenFile(FileHandle, DesiredAccess, adjustedAttributes.get(), IoStatusBlock,
                     ShareAccess, OpenOptions);
  POST_REALCALL

  if (redir.redirected) {
    LOG_CALL()
        .addParam("source", ObjectAttributes)
        .addParam("rerouted", adjustedAttributes.get())
        .PARAM(*FileHandle)
        .PARAM(OpenOptions)
        .PARAMWRAP(res);
  }
  HOOK_END

  return res;
}

static void trackOpenedDiskHandle(NTSTATUS result, PHANDLE fileHandle,
                                  POBJECT_ATTRIBUTES attributes,
                                  std::optional<UnicodeString>& trackedPath)
{
  if (result < 0 || !attributes || !fileHandle ||
      GetFileType(*fileHandle) != FILE_TYPE_DISK) {
    return;
  }
  // Inactive hooks bypass resolution. Otherwise the root handle may already
  // have closed, so keep the virtual name resolved before the native open.
  ntdllHandleTracker.insert(*fileHandle, trackedPath ? std::move(*trackedPath)
                                                     : CreateUnicodeString(attributes));
}

NTSTATUS WINAPI usvfs::hook_NtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
                                       POBJECT_ATTRIBUTES ObjectAttributes,
                                       PIO_STATUS_BLOCK IoStatusBlock,
                                       ULONG ShareAccess, ULONG OpenOptions)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;

  if (isInternalDirectoryIo()) {
    return ::NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                        ShareAccess, OpenOptions);
  }
  std::optional<UnicodeString> trackedPath;
  NTSTATUS res =
      ntdll_mess_NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                            ShareAccess, OpenOptions, trackedPath);
  if (res >= 0 && FileHandle) {
    eraseDirectoryScan(*FileHandle);
    destroyErasedDirectoryScans();
  }
  trackOpenedDiskHandle(res, FileHandle, ObjectAttributes, trackedPath);
  return res;
}

NTSTATUS ntdll_mess_NtCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
                                 POBJECT_ATTRIBUTES ObjectAttributes,
                                 PIO_STATUS_BLOCK IoStatusBlock,
                                 PLARGE_INTEGER AllocationSize, ULONG FileAttributes,
                                 ULONG ShareAccess, ULONG CreateDisposition,
                                 ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength,
                                 std::optional<UnicodeString>& trackedPath)
{
  using namespace usvfs;

  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::OPEN_FILE)
  if (!callContext.active() || ObjectAttributes == nullptr) {
    return ::NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                          AllocationSize, FileAttributes, ShareAccess,
                          CreateDisposition, CreateOptions, EaBuffer, EaLength);
  }

  UnicodeString inPath = CreateUnicodeString(ObjectAttributes);
  ON_BLOCK_EXIT([&] {
    trackedPath = std::move(inPath);
  });
  LPCWSTR inPathW = static_cast<LPCWSTR>(inPath);

  if (inPath.size() == 0) {
    if (const auto logger = spdlog::get("hooks")) {
      const auto* name = ObjectAttributes->ObjectName;
      const auto text  = !name || !name->Buffer ? "<null>"
                         : name->Length == 0    ? "<empty>"
                                                : ulog::to_string(name);
      logger->info("failed to set from handle: {0}", text);
    }
    return ::NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                          AllocationSize, FileAttributes, ShareAccess,
                          CreateDisposition, CreateOptions, EaBuffer, EaLength);
  }

  // only a path in the DOS device namespace may be one the redirection tree holds; the
  // Win32 functions the rerouter calls would take any other, such as a device's
  // "\Device\..." or a name relative to an untracked handle, for a path on the drive
  const auto dosPath = ush::DosPath::fromNt(std::wstring_view(inPathW, inPath.size()));
  if (!dosPath) {
    return ::NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                          AllocationSize, FileAttributes, ShareAccess,
                          CreateDisposition, CreateOptions, EaBuffer, EaLength);
  }

  DWORD convertedDisposition = OPEN_EXISTING;
  switch (CreateDisposition) {
  case FILE_SUPERSEDE:
    convertedDisposition = CREATE_ALWAYS;
    break;
  case FILE_OPEN:
    convertedDisposition = OPEN_EXISTING;
    break;
  case FILE_CREATE:
    convertedDisposition = CREATE_NEW;
    break;
  case FILE_OPEN_IF:
    convertedDisposition = OPEN_ALWAYS;
    break;
  case FILE_OVERWRITE:
    convertedDisposition = TRUNCATE_EXISTING;
    break;
  case FILE_OVERWRITE_IF:
    convertedDisposition = CREATE_ALWAYS;
    break;
  default:
    spdlog::get("hooks")->error("invalid disposition: {0}", CreateDisposition);
    break;
  }

  DWORD convertedAccess = 0;
  if ((DesiredAccess & FILE_GENERIC_READ) == FILE_GENERIC_READ)
    convertedAccess |= GENERIC_READ;
  if ((DesiredAccess & FILE_GENERIC_WRITE) == FILE_GENERIC_WRITE)
    convertedAccess |= GENERIC_WRITE;
  if ((DesiredAccess & FILE_GENERIC_EXECUTE) == FILE_GENERIC_EXECUTE)
    convertedAccess |= GENERIC_EXECUTE;
  if ((DesiredAccess & FILE_ALL_ACCESS) == FILE_ALL_ACCESS)
    convertedAccess |= GENERIC_ALL;

  ULONG originalDisposition = CreateDisposition;
  CreateRerouter rerouter;
  if (rerouter.rerouteCreate(
          READ_CONTEXT(), callContext, inPathW, convertedDisposition, convertedAccess,
          (LPSECURITY_ATTRIBUTES)ObjectAttributes->SecurityDescriptor,
          (CreateOptions & FILE_NON_DIRECTORY_FILE) != 0, dosPath)) {
    switch (convertedDisposition) {
    case CREATE_NEW:
      CreateDisposition = FILE_CREATE;
      break;
    case CREATE_ALWAYS:
      if (CreateDisposition != FILE_SUPERSEDE)
        CreateDisposition = FILE_OVERWRITE_IF;
      break;
    case OPEN_EXISTING:
      CreateDisposition = FILE_OPEN;
      break;
    case OPEN_ALWAYS:
      CreateDisposition = FILE_OPEN_IF;
      break;
    case TRUNCATE_EXISTING:
      CreateDisposition = FILE_OVERWRITE;
      break;
    }

    RedirectionInfo redir = applyReroute(rerouter, inPath);

    const AdjustedObjectAttributes adjustedAttributes(redir, ObjectAttributes);

    PRE_REALCALL
    res = ::NtCreateFile(FileHandle, DesiredAccess, adjustedAttributes.get(),
                         IoStatusBlock, AllocationSize, FileAttributes, ShareAccess,
                         CreateDisposition, CreateOptions, EaBuffer, EaLength);
    POST_REALCALL
    rerouter.updateResult(callContext, res == STATUS_SUCCESS);

    if (res == STATUS_SUCCESS && rerouter.newReroute()) {
      rerouter.insertMapping(WRITE_CONTEXT());
    }

    if (rerouter.wasRerouted() || rerouter.changedError() ||
        originalDisposition != CreateDisposition) {
      LOG_CALL()
          .PARAM(inPathW)
          .PARAM(rerouter.fileName())
          .PARAMHEX(DesiredAccess)
          .PARAMHEX(originalDisposition)
          .PARAMHEX(CreateDisposition)
          .PARAMHEX(FileAttributes)
          .PARAMHEX(res)
          .PARAMHEX(*FileHandle)
          .PARAM(rerouter.originalError())
          .PARAM(rerouter.error());
    }
  } else {
    // make the original call to set up the proper errors and return statuses
    PRE_REALCALL
    res = ::NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
                         AllocationSize, FileAttributes, ShareAccess, CreateDisposition,
                         CreateOptions, EaBuffer, EaLength);
    POST_REALCALL
  }

  HOOK_END

  return res;
}

NTSTATUS WINAPI usvfs::hook_NtCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
                                         POBJECT_ATTRIBUTES ObjectAttributes,
                                         PIO_STATUS_BLOCK IoStatusBlock,
                                         PLARGE_INTEGER AllocationSize,
                                         ULONG FileAttributes, ULONG ShareAccess,
                                         ULONG CreateDisposition, ULONG CreateOptions,
                                         PVOID EaBuffer, ULONG EaLength)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;

  std::optional<UnicodeString> trackedPath;
  NTSTATUS res = ntdll_mess_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes,
                                         IoStatusBlock, AllocationSize, FileAttributes,
                                         ShareAccess, CreateDisposition, CreateOptions,
                                         EaBuffer, EaLength, trackedPath);
  if (res >= 0 && FileHandle) {
    eraseDirectoryScan(*FileHandle);
    destroyErasedDirectoryScans();
  }
  trackOpenedDiskHandle(res, FileHandle, ObjectAttributes, trackedPath);
  return res;
}

NTSTATUS WINAPI usvfs::hook_NtClose(HANDLE Handle)
{
  // Runs wherever NtClose is called: under the lock of the process heap, inside ntdll,
  // or while a library installing hooks holds every other thread suspended. So it takes
  // no lock, allocates nothing and logs nothing, and calls nothing that could wait for
  // another thread; erasing from the registries is wait-free (see HandleRegistry), and
  // so is closing the directory a scan opened, a system call. Not in a hook call
  // context either, as making one allocates on the first hook a thread calls.
  eraseDirectoryScan(Handle);
  ntdllHandleTracker.erase(Handle);
  return ::NtClose(Handle);
}

NTSTATUS WINAPI usvfs::hook_NtQueryAttributesFile(
    POBJECT_ATTRIBUTES ObjectAttributes, PFILE_BASIC_INFORMATION FileInformation)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;

  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::FILE_ATTRIBUTES)
  if (!callContext.active() || ObjectAttributes == nullptr) {
    return ::NtQueryAttributesFile(ObjectAttributes, FileInformation);
  }

  UnicodeString inPath = CreateUnicodeString(ObjectAttributes);

  RedirectionInfo redir = applyReroute(READ_CONTEXT(), callContext, inPath);
  const AdjustedObjectAttributes adjustedAttributes(redir, ObjectAttributes);

  PRE_REALCALL
  res = ::NtQueryAttributesFile(adjustedAttributes.get(), FileInformation);
  POST_REALCALL

  if (redir.redirected) {
    LOG_CALL()
        .addParam("source", ObjectAttributes)
        .addParam("rerouted", adjustedAttributes.get())
        .PARAMWRAP(res);
  }

  HOOK_END

  return res;
}

NTSTATUS WINAPI usvfs::hook_NtQueryFullAttributesFile(
    POBJECT_ATTRIBUTES ObjectAttributes, PFILE_NETWORK_OPEN_INFORMATION FileInformation)
{
  PreserveGetLastError ntFunctionsDoNotChangeGetLastError;

  NTSTATUS res = STATUS_UNEXPECTED_IO_ERROR;

  HOOK_START_GROUP(MutExHookGroup::FILE_ATTRIBUTES)

  if (!callContext.active() || ObjectAttributes == nullptr) {
    return ::NtQueryFullAttributesFile(ObjectAttributes, FileInformation);
  }

  UnicodeString inPath = CreateUnicodeString(ObjectAttributes);

  RedirectionInfo redir = applyReroute(READ_CONTEXT(), callContext, inPath);
  const AdjustedObjectAttributes adjustedAttributes(redir, ObjectAttributes);

  PRE_REALCALL
  res = ::NtQueryFullAttributesFile(adjustedAttributes.get(), FileInformation);
  POST_REALCALL

  if (redir.redirected) {
    LOG_CALL()
        .addParam("source", ObjectAttributes)
        .addParam("rerouted", adjustedAttributes.get())
        .PARAMWRAP(res);
  }

  HOOK_END

  return res;
}
