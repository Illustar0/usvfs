#include "vfs_tree_delta.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <shared_mutex>

namespace usvfs::shared
{
namespace
{
  size_t recordSize(const DeltaRecordHeader& record) noexcept
  {
    const size_t bytes =
        sizeof(record) + (record.pathCharLen + record.targetCharLen) * sizeof(wchar_t);
    return (bytes + 3) & ~size_t{3};
  }

  struct Record
  {
    DeltaRecordHeader header;
    std::wstring_view path;
    std::wstring_view target;
  };

  bool validRecord(const Record& record) noexcept
  {
    const auto& header = record.header;
    if (header.reserved != 0 || header.overwrite > 1) {
      return false;
    }
    switch (header.op) {
    case DeltaOp::ClearAll:
      return record.path.empty() && record.target.empty();
    case DeltaOp::UpsertFile:
    case DeltaOp::UpsertDirectory:
    case DeltaOp::RemoveMapping:
    case DeltaOp::DeleteTombstone:
    case DeltaOp::UpsertInverse:
      return !VfsPathComponents(record.path).next().empty();
    default:
      return false;
    }
  }

  std::optional<Record> decodeRecord(SpanReader bytes) noexcept
  {
    const auto* header = bytes.ptrAt<DeltaRecordHeader>(0);
    if (!header || recordSize(*header) > bytes.size()) {
      return std::nullopt;
    }
    const auto payload = bytes.sliceAt<wchar_t>(
        sizeof(*header), header->pathCharLen + header->targetCharLen);
    if (!payload) {
      return std::nullopt;
    }
    Record record{*header, {}, {}};
    if (!payload->empty()) {
      const std::wstring_view text(payload->data(), payload->size());
      record.path   = text.substr(0, header->pathCharLen);
      record.target = text.substr(header->pathCharLen);
    }
    if (!validRecord(record)) {
      return std::nullopt;
    }
    return record;
  }

  struct WriterLock
  {
    explicit WriterLock(HANDLE mutex)
        : handle(mutex), result(::WaitForSingleObject(mutex, INFINITE))
    {}
    WriterLock(const WriterLock&)            = delete;
    WriterLock& operator=(const WriterLock&) = delete;
    bool acquired() const noexcept
    {
      return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    }
    ~WriterLock()
    {
      if (acquired()) {
        ::ReleaseMutex(handle);
      }
    }
    HANDLE handle;
    DWORD result;
  };

  constexpr uint32_t windowBytes = DeltaLogHeader::windowBytes;
  constexpr uint32_t headerBytes = sizeof(DeltaLogHeader);
  constexpr uint32_t maxRecordBytes =
      sizeof(DeltaRecordHeader) + 2 * UINT16_MAX * sizeof(wchar_t);
  static_assert(maxRecordBytes <= windowBytes - headerBytes);

  struct Position
  {
    uint32_t end;
    uint32_t sequence;

    uint64_t packed() const noexcept { return (uint64_t{sequence} << 32) | end; }
    static Position unpack(uint64_t value) noexcept
    {
      return {static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32)};
    }
    bool valid(uint32_t capacity) const noexcept
    {
      return end >= headerBytes && end <= capacity && end % 4 == 0 &&
             (sequence == 0) == (end == headerBytes) &&
             sequence <= (end - headerBytes) / sizeof(DeltaRecordHeader);
    }
  };

  struct Padding
  {
    static constexpr uint32_t tag = 0x50445655;
    uint32_t magic;
    uint32_t remaining;
  };
  static_assert(sizeof(Padding) == sizeof(DeltaRecordHeader));

  struct UnmapView
  {
    void operator()(std::byte* address) const noexcept { ::UnmapViewOfFile(address); }
  };

  // A view only borrows section storage. Moving the window does not discard
  // committed pages, even after the process that wrote them has exited.
  struct Window
  {
    std::unique_ptr<std::byte, UnmapView> view;
    uint32_t start = 0;

    bool map(HANDLE section, uint32_t offset, DWORD access, bool commit)
    {
      if (view && start == offset) {
        return true;
      }
      std::unique_ptr<std::byte, UnmapView> mapped(static_cast<std::byte*>(
          ::MapViewOfFile(section, access, 0, offset, windowBytes)));
      if (!mapped) {
        return false;
      }
      if (commit) {
        if (!::VirtualAlloc(mapped.get(), windowBytes, MEM_COMMIT, PAGE_READWRITE)) {
          return false;
        }
      } else {
        MEMORY_BASIC_INFORMATION region{};
        if (!::VirtualQuery(mapped.get(), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || region.RegionSize < windowBytes ||
            (region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
          return false;
        }
      }
      view  = std::move(mapped);
      start = offset;
      return true;
    }
  };
}  // namespace

struct DeltaShm::State
{
  HANDLE section = nullptr;
  HANDLE mutex   = nullptr;
  Window root;
  Window writer;
  uint32_t generation = 0;
  uint32_t capacity   = 0;

  uint32_t append(DeltaOp op, std::wstring_view path, std::wstring_view target,
                  VfsNodeFlags flags, bool overwrite, auto canCommit);

  ~State()
  {
    if (mutex)
      ::CloseHandle(mutex);
    if (section)
      ::CloseHandle(section);
  }

  DeltaLogHeader& header() const noexcept
  {
    return *reinterpret_cast<DeltaLogHeader*>(root.view.get());
  }

  bool attach(const wchar_t* prefix, uint32_t expectedGeneration, bool writable,
              uint32_t createBytes = 0)
  {
    const std::wstring name = prefix ? prefix : L"";
    if (writable) {
      mutex =
          ::CreateMutexW(nullptr, FALSE, prefix ? (name + L"_mtx").c_str() : nullptr);
      if (!mutex)
        return false;
    }
    const DWORD access = writable ? FILE_MAP_WRITE : FILE_MAP_READ;
    if (createBytes) {
      section = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                     PAGE_READWRITE | SEC_RESERVE, 0, createBytes,
                                     prefix ? name.c_str() : nullptr);
      if (!section || (prefix && ::GetLastError() == ERROR_ALREADY_EXISTS))
        return false;
    } else {
      section = ::OpenFileMappingW(FILE_MAP_READ | access, FALSE, name.c_str());
      if (!section)
        return false;
    }
    if (!root.map(section, 0, access, createBytes != 0))
      return false;
    if (createBytes) {
      auto* initial =
          std::construct_at(reinterpret_cast<DeltaLogHeader*>(root.view.get()));
      initial->baseGeneration = expectedGeneration;
      initial->capacityBytes  = createBytes;
      initial->committedState.store(Position{headerBytes, 0}.packed(),
                                    std::memory_order_release);
    }
    const auto& info = header();
    const auto published =
        Position::unpack(info.committedState.load(std::memory_order_acquire));
    generation = info.baseGeneration;
    capacity   = info.capacityBytes;
    return info.magic == 0x31445655 && info.windowSize == windowBytes &&
           (!expectedGeneration || expectedGeneration == generation) &&
           capacity <= DeltaLogHeader::maxCapacity && capacity % windowBytes == 0 &&
           published.valid(capacity);
  }

  std::byte* at(Window& window, uint32_t offset, bool write) const
  {
    if (offset >= capacity)
      return nullptr;
    if (offset < windowBytes)
      return root.view.get() + offset;
    const auto within = offset % windowBytes;
    if (!window.map(section, offset - within, write ? FILE_MAP_WRITE : FILE_MAP_READ,
                    write)) {
      return nullptr;
    }
    return window.view.get() + within;
  }

  std::optional<Record> readNext(Window& window, Position& cursor, Position limit) const
  {
    const auto remaining = windowBytes - cursor.end % windowBytes;
    const auto available = limit.end - cursor.end;
    const auto* data     = at(window, cursor.end, false);
    if (!data)
      return std::nullopt;
    const auto length = std::min(remaining, available);
    if (length >= sizeof(Padding)) {
      Padding padding;
      std::memcpy(&padding, data, sizeof(padding));
      if (padding.magic != Padding::tag) {
        return decodeRecord(SpanReader({data, length}));
      }
      if (padding.remaining != remaining || remaining >= maxRecordBytes)
        return std::nullopt;
    }
    // Only four trailing bytes can be skipped without an explicit padding header.
    if (available <= remaining)
      return std::nullopt;
    cursor.end += remaining;
    data = at(window, cursor.end, false);
    if (!data)
      return std::nullopt;
    auto record =
        decodeRecord(SpanReader({data, std::min(windowBytes, limit.end - cursor.end)}));
    if (!record || recordSize(record->header) <= remaining)
      return std::nullopt;
    return record;
  }
};

std::optional<DeltaShm> DeltaShm::create(const wchar_t* prefix, uint32_t baseGeneration,
                                         uint64_t capacityBytes)
{
  if ((prefix && !*prefix) || !capacityBytes ||
      capacityBytes > DeltaLogHeader::maxCapacity || capacityBytes % windowBytes) {
    return std::nullopt;
  }
  auto state = std::make_shared<State>();
  if (!state->attach(prefix, baseGeneration, true,
                     static_cast<uint32_t>(capacityBytes))) {
    return std::nullopt;
  }
  return DeltaShm(std::move(state));
}

std::optional<DeltaShm> DeltaShm::open(const wchar_t* prefix, uint32_t generation,
                                       bool writable)
{
  if (!prefix || !*prefix)
    return std::nullopt;
  auto state = std::make_shared<State>();
  if (!state->attach(prefix, generation, writable))
    return std::nullopt;
  return DeltaShm(std::move(state));
}

std::optional<DeltaShm> DeltaShm::openReadOnly(const wchar_t* prefix,
                                               uint32_t expectedGeneration)
{
  return open(prefix, expectedGeneration, false);
}

std::optional<DeltaShm> DeltaShm::openReadWrite(const wchar_t* prefix,
                                                uint32_t expectedGeneration)
{
  return open(prefix, expectedGeneration, true);
}

uint64_t DeltaShm::committedSeq() const noexcept
{
  return Position::unpack(
             m_state->header().committedState.load(std::memory_order_acquire))
      .sequence;
}

bool DeltaShm::append(DeltaOp op, std::wstring_view path, std::wstring_view target,
                      VfsNodeFlags flags, bool overwrite)
{
  const auto sequence = m_state->append(op, path, target, flags, overwrite, [] {
    return true;
  });
  return sequence != 0;
}

uint32_t DeltaShm::appendTombstone(std::wstring_view path, std::wstring_view target)
{
  return m_state->append(DeltaOp::DeleteTombstone, path, target, 0, true, [] {
    return true;
  });
}

uint32_t DeltaShm::State::append(DeltaOp op, std::wstring_view path,
                                 std::wstring_view target, VfsNodeFlags flags,
                                 bool overwrite, auto canCommit)
{
  if (!mutex || path.size() > UINT16_MAX || target.size() > UINT16_MAX) {
    return 0;
  }
  const DeltaRecordHeader header{op,
                                 flags,
                                 static_cast<uint8_t>(overwrite),
                                 0,
                                 static_cast<uint16_t>(path.size()),
                                 static_cast<uint16_t>(target.size())};
  if (!validRecord({header, path, target})) {
    return 0;
  }
  const WriterLock lock(mutex);
  if (!lock.acquired() || !canCommit())
    return 0;

  auto& published = this->header().committedState;
  auto position   = Position::unpack(published.load(std::memory_order_acquire));
  if (!position.valid(capacity))
    return 0;
  const auto size      = static_cast<uint32_t>(recordSize(header));
  const auto remaining = windowBytes - position.end % windowBytes;
  const auto skip      = size > remaining ? remaining : 0;
  if (skip + size > capacity - position.end)
    return 0;
  if (skip >= sizeof(Padding)) {
    auto* padding = at(writer, position.end, true);
    if (!padding)
      return 0;
    const Padding marker{Padding::tag, skip};
    std::memcpy(padding, &marker, sizeof(marker));
  }
  position.end += skip;
  auto* output = at(writer, position.end, true);
  if (!output)
    return 0;
  std::memcpy(output, &header, sizeof(header));
  size_t used = sizeof(header);
  for (const auto text : {path, target}) {
    if (!text.empty()) {
      const auto length = text.size() * sizeof(wchar_t);
      std::memcpy(output + used, text.data(), length);
      used += length;
    }
  }
  std::memset(output + used, 0, size - used);
  // Even after WAIT_ABANDONED only this prefix is visible. A successor can
  // overwrite any unfinished padding or record without scanning the log.
  const Position committed{position.end + size, position.sequence + 1};
  published.store(committed.packed(), std::memory_order_release);
  return committed.sequence;
}

namespace
{
  struct OverlayNode
  {
    std::wstring name;
    std::wstring target;
    std::wstring tombstoneTarget;
    uint32_t deletionSequence = 0;
    VfsNodeFlags flags        = VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY;
    bool explicitOverlay      = false;
    bool removed              = false;
    bool hideBase             = false;
    std::unordered_map<std::wstring, std::unique_ptr<OverlayNode>, NtCiHash, NtCiEqual>
        children;

    void removeMappings()
    {
      std::erase_if(children, [](const auto& entry) {
        auto& child = *entry.second;
        child.removeMappings();
        return !child.deletionSequence && child.children.empty();
      });
      target.clear();
      flags           = VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY;
      explicitOverlay = false;
      removed         = true;
      hideBase        = true;
    }

    const OverlayNode* child(std::wstring_view component) const
    {
      const auto found = children.find(component);
      return found == children.end() ? nullptr : found->second.get();
    }
  };

  struct EffectiveNode
  {
    const OverlayNode* overlay;
    uint32_t baseId;
    std::wstring_view name;
    TargetPathView target;
    VfsNodeFlags flags;

    DecodedChildEntry copy() const
    {
      return {std::wstring(name), target.copy(), flags};
    }
  };

  // A parent created only to reach an overlay descendant contributes children,
  // never a replacement for a base directory's name, target or flags.
  std::optional<EffectiveNode> mergeNode(const OverlayNode* overlay,
                                         const BaseSnapshotView* base, uint32_t baseId)
  {
    if (overlay && overlay->removed) {
      return std::nullopt;
    }
    if (overlay && overlay->hideBase) {
      baseId = 0;
    }
    if (baseId && (!overlay || !overlay->explicitOverlay)) {
      if (const auto node = base->nodeAt(baseId)) {
        return EffectiveNode{overlay, baseId, node->name, node->target, node->flags};
      }
    }
    if (!overlay) {
      return std::nullopt;
    }
    return EffectiveNode{overlay, baseId, overlay->name,
                         TargetPathView{overlay->target}, overlay->flags};
  }

  uint32_t baseChild(const BaseSnapshotView* base, uint32_t parentId,
                     std::wstring_view name)
  {
    if (!parentId) {
      return 0;
    }
    const auto parent = base->nodeAt(parentId);
    if (!parent) {
      return 0;
    }
    uint32_t first = 0;
    uint32_t last  = parent->childCount;
    while (first < last) {
      const auto middle = first + (last - first) / 2;
      const auto id     = base->childNodeIdAt(*parent, middle);
      const auto entry  = base->nodeAt(id);
      if (!entry) {
        return 0;
      }
      const auto order = ntCiCompare(name, entry->name);
      if (order == 0) {
        return id;
      }
      if (order < 0) {
        last = middle;
      } else {
        first = middle + 1;
      }
    }
    return 0;
  }

  std::optional<EffectiveNode> descend(const EffectiveNode& parent,
                                       std::wstring_view name,
                                       const BaseSnapshotView* base)
  {
    if (!(parent.flags & VFS_FLAG_DIRECTORY)) {
      return std::nullopt;
    }
    const auto* overlay = parent.overlay ? parent.overlay->child(name) : nullptr;
    return mergeNode(overlay, base, baseChild(base, parent.baseId, name));
  }

  bool hasChildren(const EffectiveNode& node, const BaseSnapshotView* base)
  {
    if (node.overlay &&
        std::ranges::any_of(node.overlay->children, [](const auto& entry) {
          return !entry.second->removed;
        })) {
      return true;
    }
    const auto dir = node.baseId ? base->nodeAt(node.baseId) : std::nullopt;
    if (!dir) {
      return false;
    }
    for (uint32_t index = 0; index < dir->childCount; ++index) {
      const auto child = base->nodeAt(base->childNodeIdAt(*dir, index));
      if (child && (!node.overlay || !node.overlay->child(child->name))) {
        return true;
      }
    }
    return false;
  }

  bool canReplace(const EffectiveNode& node, bool directory, bool overwrite,
                  const BaseSnapshotView* base)
  {
    return overwrite && (directory || !(node.flags & VFS_FLAG_DIRECTORY) ||
                         !hasChildren(node, base));
  }

  using PathTable = std::unordered_map<std::wstring, std::wstring, NtCiHash, NtCiEqual>;
}  // namespace

struct MaterializedDelta::State
{
  explicit State(std::shared_ptr<DeltaShm::State> source) : log(std::move(source)) {}

  std::shared_ptr<DeltaShm::State> log;
  Window reader;
  std::atomic<uint64_t> position{Position{headerBytes, 0}.packed()};
  mutable std::shared_mutex mutex;
  OverlayNode root;
  bool baseCleared = false;
  PathTable inverse;

  EffectiveNode start(const BaseSnapshotView* base) const
  {
    return {&root,
            base && !baseCleared ? base->header().rootNodeId : 0,
            {},
            {},
            VFS_FLAG_DIRECTORY};
  }

  std::optional<EffectiveNode> lookup(std::wstring_view path,
                                      const BaseSnapshotView* base) const
  {
    std::optional<EffectiveNode> current = start(base);
    VfsPathComponents parts(path);
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      current = descend(*current, name, base);
      if (!current) {
        break;
      }
    }
    return current;
  }

  const OverlayNode* overlayAt(std::wstring_view path) const
  {
    const auto* node = &root;
    VfsPathComponents parts(path);
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      if (node->explicitOverlay && !(node->flags & VFS_FLAG_DIRECTORY)) {
        return nullptr;
      }
      node = node->child(name);
      if (!node) {
        return nullptr;
      }
    }
    return node;
  }

  // A removed subtree must not resurface when a later upsert recreates only
  // one descendant. Its implicit parent keeps the old base branch hidden.
  OverlayNode* ensurePath(std::wstring_view path, const BaseSnapshotView* base,
                          DeltaOp op)
  {
    VfsPathComponents parts(path);
    auto parent = start(base);
    auto* node  = &root;
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      if (op != DeltaOp::DeleteTombstone && !(parent.flags & VFS_FLAG_DIRECTORY)) {
        return nullptr;
      }
      const auto baseId = baseChild(base, parent.baseId, name);
      auto found        = node->children.find(name);
      if (found == node->children.end()) {
        auto child     = std::make_unique<OverlayNode>();
        child->name    = name;
        child->removed = op == DeltaOp::DeleteTombstone && !baseId;
        found          = node->children.emplace(name, std::move(child)).first;
      }
      node = found->second.get();
      if (op == DeltaOp::DeleteTombstone) {
        parent.baseId = node->hideBase ? 0 : baseId;
        continue;
      }
      if (node->removed) {
        node->removed = false;
        node->tombstoneTarget.clear();
        node->deletionSequence = 0;
      }
      parent = *mergeNode(node, base, baseId);
    }
    return node;
  }

  void apply(const Record& record, const BaseSnapshotView* base, uint32_t sequence)
  {
    const auto op = record.header.op;
    if (op == DeltaOp::ClearAll) {
      root.children.clear();
      inverse.clear();
      baseCleared = true;
      return;
    }
    const auto key = normalizeVfsPathKey(record.path);
    if (op == DeltaOp::UpsertInverse) {
      if (record.header.overwrite ||
          (!inverse.contains(key) &&
           (baseCleared || !base || !base->findInverse(key)))) {
        inverse.insert_or_assign(key, std::wstring(record.target));
      }
      return;
    }

    if (op == DeltaOp::DeleteTombstone) {
      auto* node = ensurePath(key, base, op);
      node->removeMappings();
      node->tombstoneTarget  = record.target;
      node->deletionSequence = sequence;
      return;
    }

    const auto existing = lookup(key, base);
    if (op == DeltaOp::RemoveMapping) {
      if (!existing || (!record.target.empty() &&
                        !ntCiEquals(normalizeVfsPathKey(existing->target.copy()),
                                    normalizeVfsPathKey(record.target)))) {
        return;
      }
      ensurePath(key, base, op)->removeMappings();
      return;
    }

    const bool directory = op == DeltaOp::UpsertDirectory;
    if (existing && !canReplace(*existing, directory, record.header.overwrite, base)) {
      return;
    }
    auto* node = ensurePath(key, base, op);
    if (!node) {
      return;
    }
    if (directory && existing && (existing->flags & VFS_FLAG_DIRECTORY)) {
      node->name = existing->name;
    } else {
      const std::wstring_view path(key);
      node->name = path == L"\\\\" ? path : path.substr(path.find_last_of(L'\\') + 1);
    }
    if (!directory) {
      node->children.clear();
      node->hideBase = true;
    }
    node->tombstoneTarget.clear();
    node->deletionSequence = 0;
    node->target           = record.target;
    node->flags            = directory ? record.header.flags | VFS_FLAG_DIRECTORY
                                       : record.header.flags & ~VFS_FLAG_DIRECTORY;
    node->explicitOverlay  = true;
  }
};

MaterializedDelta::MaterializedDelta(const DeltaShm& log)
    : m_state(std::make_unique<State>(log.m_state))
{}
MaterializedDelta::~MaterializedDelta() = default;

uint64_t MaterializedDelta::localSeq() const noexcept
{
  return Position::unpack(m_state->position.load(std::memory_order_acquire)).sequence;
}

bool MaterializedDelta::replay(const BaseSnapshotView* base)
{
  auto& state = *m_state;
  if (base && base->header().generation != state.log->generation) {
    return false;
  }
  const auto& published = state.log->header().committedState;
  if (state.position.load(std::memory_order_acquire) ==
      published.load(std::memory_order_acquire)) {
    return true;
  }
  std::unique_lock lock(state.mutex);
  const auto limit = Position::unpack(published.load(std::memory_order_acquire));
  auto cursor      = Position::unpack(state.position.load(std::memory_order_relaxed));
  if (!limit.valid(state.log->capacity) || cursor.sequence > limit.sequence ||
      cursor.end > limit.end)
    return false;
  while (cursor.sequence < limit.sequence) {
    const auto record = state.log->readNext(state.reader, cursor, limit);
    if (!record)
      return false;
    cursor.end += static_cast<uint32_t>(recordSize(record->header));
    ++cursor.sequence;
    if ((cursor.sequence == limit.sequence) != (cursor.end == limit.end))
      return false;
    state.apply(*record, base, cursor.sequence);
    state.position.store(cursor.packed(), std::memory_order_release);
  }
  return cursor.end == limit.end;
}

uint32_t MaterializedDelta::appendConditionalTombstone(
    const BaseSnapshotView* base, std::wstring_view path,
    std::optional<std::wstring_view> expectedTarget)
{
  const auto canCommit = [&] {
    if (!replay(base)) {
      return false;
    }
    const auto node = findNode(path, base);
    if (!expectedTarget) {
      return !node && resolveCreateTarget(path, base).has_value();
    }
    return node && ntCiEquals(normalizeVfsPathKey(node->target),
                              normalizeVfsPathKey(*expectedTarget));
  };
  return m_state->log->append(DeltaOp::DeleteTombstone, path,
                              expectedTarget.value_or(path), 0, true, canCommit);
}

bool MaterializedDelta::appendIfApplicable(const BaseSnapshotView* base, DeltaOp op,
                                           std::wstring_view path,
                                           std::wstring_view target, VfsNodeFlags flags,
                                           bool overwrite)
{
  const auto canCommit = [&] {
    if (!replay(base)) {
      return false;
    }
    switch (op) {
    case DeltaOp::UpsertFile:
    case DeltaOp::UpsertDirectory:
      return canUpsert(path, op == DeltaOp::UpsertDirectory, overwrite, base);
    case DeltaOp::UpsertInverse:
      return overwrite || !findInverse(path, base);
    case DeltaOp::RemoveMapping: {
      const auto node = findNode(path, base);
      return node && (target.empty() || ntCiEquals(normalizeVfsPathKey(node->target),
                                                   normalizeVfsPathKey(target)));
    }
    default:
      return false;
    }
  };
  return m_state->log->append(op, path, target, flags, overwrite, canCommit) != 0;
}

bool MaterializedDelta::canUpsert(std::wstring_view path, bool directory,
                                  bool overwrite, const BaseSnapshotView* base) const
{
  std::shared_lock lock(m_state->mutex);
  auto parent = m_state->start(base);
  VfsPathComponents parts(path);
  auto name = parts.next();
  while (!name.empty()) {
    const auto child = descend(parent, name, base);
    if (!child) {
      return true;
    }
    name = parts.next();
    if (name.empty()) {
      return canReplace(*child, directory, overwrite, base);
    }
    if (!(child->flags & VFS_FLAG_DIRECTORY)) {
      return false;
    }
    parent = *child;
  }
  return false;
}

std::optional<DecodedChildEntry>
MaterializedDelta::findNode(std::wstring_view path, const BaseSnapshotView* base) const
{
  std::shared_lock lock(m_state->mutex);
  const auto node = m_state->lookup(path, base);
  if (!node) {
    return std::nullopt;
  }
  return node->copy();
}

std::optional<std::wstring>
MaterializedDelta::resolveCreateTarget(std::wstring_view path,
                                       const BaseSnapshotView* base) const
{
  std::shared_lock lock(m_state->mutex);
  auto parent = m_state->start(base);
  VfsPathComponents parts(path);
  auto suffix = parts;
  std::optional<TargetPathView> target;
  for (auto name = parts.next(); !name.empty(); name = parts.next()) {
    const auto node = descend(parent, name, base);
    if (!node) {
      break;
    }
    parent = *node;
    if (node->flags & VFS_FLAG_CREATETARGET) {
      target = node->target;
      suffix = parts;
    }
  }
  if (!target) {
    return std::nullopt;
  }
  auto result = target->copy();
  for (auto name = suffix.next(); !name.empty(); name = suffix.next()) {
    if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
      result.push_back(L'\\');
    }
    result.append(name);
  }
  return result;
}

static std::vector<DecodedChildEntry> collectChildren(const EffectiveNode& dir,
                                                      const BaseSnapshotView* base)
{
  std::vector<DecodedChildEntry> entries;
  if (dir.baseId) {
    base->forEachChild(dir.baseId, [&](uint32_t id, const DecodedBaseNode& child) {
      const auto* overlay = dir.overlay ? dir.overlay->child(child.name) : nullptr;
      if (const auto merged = mergeNode(overlay, base, id)) {
        entries.push_back(merged->copy());
      }
    });
  }
  if (dir.overlay) {
    for (const auto& [name, child] : dir.overlay->children) {
      if (!child->removed && !baseChild(base, dir.baseId, name)) {
        entries.push_back({child->name, child->target, child->flags});
      }
    }
  }
  std::sort(entries.begin(), entries.end(), [](const auto& lhs, const auto& rhs) {
    return ntCiLess(lhs.name, rhs.name);
  });
  return entries;
}

std::optional<std::vector<DecodedChildEntry>>
MaterializedDelta::listDirectoryChildren(std::wstring_view path,
                                         const BaseSnapshotView* base) const
{
  std::shared_lock lock(m_state->mutex);
  const auto dir = m_state->lookup(path, base);
  if (!dir || !(dir->flags & VFS_FLAG_DIRECTORY)) {
    return std::nullopt;
  }
  return collectChildren(*dir, base);
}

std::optional<DirectorySnapshot>
MaterializedDelta::snapshotDirectory(std::wstring_view path,
                                     const BaseSnapshotView* base) const
{
  std::shared_lock lock(m_state->mutex);
  const auto dir = m_state->lookup(path, base);
  if (dir && !(dir->flags & VFS_FLAG_DIRECTORY)) {
    return std::nullopt;
  }
  DirectorySnapshot snapshot;
  if (dir) {
    snapshot.children = collectChildren(*dir, base);
  }
  const auto* overlay = dir ? dir->overlay : m_state->overlayAt(path);
  if (overlay) {
    for (const auto& [name, child] : overlay->children) {
      if (child->deletionSequence) {
        snapshot.tombstones.push_back(name);
      }
    }
  }
  if (!dir && snapshot.tombstones.empty()) {
    return std::nullopt;
  }
  return snapshot;
}

std::optional<Tombstone> MaterializedDelta::findTombstone(std::wstring_view path) const
{
  std::shared_lock lock(m_state->mutex);
  const auto* node = m_state->overlayAt(path);
  if (!node || !node->deletionSequence) {
    return std::nullopt;
  }
  return Tombstone{node->tombstoneTarget, node->deletionSequence};
}

std::optional<std::wstring>
MaterializedDelta::findInverse(std::wstring_view path,
                               const BaseSnapshotView* base) const
{
  const auto key = normalizeVfsPathKey(path);
  std::shared_lock lock(m_state->mutex);
  const auto found = m_state->inverse.find(key);
  if (found != m_state->inverse.end()) {
    return found->second;
  }
  if (base && !m_state->baseCleared) {
    if (const auto target = base->findInverse(key)) {
      return std::wstring(*target);
    }
  }
  return std::nullopt;
}

}  // namespace usvfs::shared
