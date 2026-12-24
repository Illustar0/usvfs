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

  struct Chunk
  {
    uint32_t id;
    Window mapping;
    const DeltaLogHeader* header;
    SpanReader payload;
    std::atomic<Chunk*> next{nullptr};

    DeltaLogHeader* writableHeader() noexcept
    {
      return reinterpret_cast<DeltaLogHeader*>(mapping.view.get());
    }

    std::optional<SpanReader> committed() const noexcept
    {
      const auto size = header->committedBytes.load(std::memory_order_acquire);
      if (size % alignof(DeltaRecordHeader)) {
        return std::nullopt;
      }
      return payload.subspan(0, size);
    }
  };

  struct Cursor
  {
    Chunk* chunk;
    size_t offset = 0;
  };
}  // namespace

struct DeltaShm::State
{
  HANDLE section      = nullptr;
  HANDLE mutex        = nullptr;
  uint32_t generation = 0;
  uint32_t capacity   = 0;
  std::unique_ptr<Chunk> first;
  Chunk* tail = nullptr;

  ~State()
  {
    // A cursor pins this state, so cached mappings cannot disappear under a reader.
    while (first) {
      first.reset(first->next.load(std::memory_order_relaxed));
    }
    if (mutex)
      ::CloseHandle(mutex);
    if (section)
      ::CloseHandle(section);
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
    generation = expectedGeneration;
    capacity   = createBytes;
    first      = mapChunk(0, createBytes != 0);
    if (!first)
      return false;
    generation = first->header->baseGeneration;
    capacity   = first->header->capacityBytes;
    tail       = first.get();
    return true;
  }

  std::unique_ptr<Chunk> mapChunk(uint32_t id, bool create = false) const
  {
    if (id && id >= capacity / windowBytes)
      return {};
    auto chunk = std::make_unique<Chunk>();
    if (!chunk->mapping.map(section, id * windowBytes,
                            mutex ? FILE_MAP_WRITE : FILE_MAP_READ, create))
      return {};
    if (create) {
      auto* initial = std::construct_at(
          reinterpret_cast<DeltaLogHeader*>(chunk->mapping.view.get()));
      initial->capacityBytes  = capacity;
      initial->baseGeneration = generation;
    }
    chunk->id          = id;
    const auto* header = chunk->writableHeader();
    if (header->magic != 0x31445655 || header->windowSize != windowBytes ||
        ((generation || id) && header->baseGeneration != generation) ||
        !header->capacityBytes || header->capacityBytes > DeltaLogHeader::maxCapacity ||
        header->capacityBytes % windowBytes ||
        (id && header->capacityBytes != capacity))
      return {};
    chunk->header  = header;
    chunk->payload = SpanReader(
        {chunk->mapping.view.get() + headerBytes, windowBytes - headerBytes});
    if (!chunk->committed())
      return {};
    return chunk;
  }

  // Only the winning view stays pinned when readers follow a new window together.
  Chunk* follow(Chunk& current) const
  {
    const auto id = current.header->nextChunkId.load(std::memory_order_acquire);
    if (!id || id != current.id + 1) {
      return nullptr;
    }
    auto* cached = current.next.load(std::memory_order_acquire);
    if (cached) {
      return cached;
    }
    auto opened = mapChunk(id);
    if (!opened) {
      return nullptr;
    }
    if (current.next.compare_exchange_strong(cached, opened.get())) {
      return opened.release();
    }
    return cached;
  }

  // The root sequence is global. A reader stops at the sampled sequence even if
  // a later writer has already published its bytes but not its sequence.
  std::optional<Record> readNext(Cursor& cursor) const
  {
    for (;;) {
      const auto bytes = cursor.chunk->committed();
      if (!bytes || cursor.offset > bytes->size()) {
        return std::nullopt;
      }
      if (cursor.offset < bytes->size()) {
        return decodeRecord(
            *bytes->subspan(cursor.offset, bytes->size() - cursor.offset));
      }
      auto* next = follow(*cursor.chunk);
      if (!next) {
        return std::nullopt;
      }
      cursor = {next};
    }
  }

  // A writer can die between publishing the byte boundary and the global sequence.
  // Only an abandoned mutex warrants recounting the committed prefix.
  bool recover()
  {
    uint64_t count = 0;
    auto* chunk    = first.get();
    for (;;) {
      const auto bytes = chunk->committed();
      if (!bytes) {
        return false;
      }
      for (size_t offset = 0; offset < bytes->size();) {
        const auto record =
            decodeRecord(*bytes->subspan(offset, bytes->size() - offset));
        if (!record) {
          return false;
        }
        offset += recordSize(record->header);
        ++count;
      }
      if (!chunk->header->nextChunkId.load(std::memory_order_acquire)) {
        break;
      }
      chunk = follow(*chunk);
      if (!chunk) {
        return false;
      }
    }
    auto& sequence       = first->writableHeader()->committedSeq;
    const auto published = sequence.load(std::memory_order_acquire);
    if (count < published || count - published > 1) {
      return false;
    }
    tail = chunk;
    sequence.store(count, std::memory_order_release);
    return true;
  }

  std::optional<size_t> reserve(size_t required)
  {
    while (tail->header->nextChunkId.load(std::memory_order_acquire)) {
      auto* next = follow(*tail);
      if (!next) {
        return std::nullopt;
      }
      tail = next;
    }
    const auto committed = tail->committed();
    if (!committed) {
      return std::nullopt;
    }
    if (required <= tail->payload.size() - committed->size()) {
      return committed->size();
    }
    auto next = mapChunk(tail->id + 1, true);
    if (!next) {
      return std::nullopt;
    }
    auto* previous = tail;
    tail           = next.release();
    previous->next.store(tail, std::memory_order_release);
    previous->writableHeader()->nextChunkId.store(tail->id, std::memory_order_release);
    return 0;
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
  return m_state->first->header->committedSeq.load(std::memory_order_acquire);
}

bool DeltaShm::append(DeltaOp op, std::wstring_view path, std::wstring_view target,
                      VfsNodeFlags flags, bool overwrite)
{
  if (!m_state->mutex || path.size() > UINT16_MAX || target.size() > UINT16_MAX) {
    return false;
  }
  const DeltaRecordHeader header{op,
                                 flags,
                                 static_cast<uint8_t>(overwrite),
                                 0,
                                 static_cast<uint16_t>(path.size()),
                                 static_cast<uint16_t>(target.size())};
  if (!validRecord({header, path, target})) {
    return false;
  }
  const WriterLock lock(m_state->mutex);
  if (!lock.acquired() || (lock.result == WAIT_ABANDONED && !m_state->recover())) {
    return false;
  }
  const auto size     = recordSize(header);
  const auto sequence = committedSeq();
  if (sequence == UINT64_MAX) {
    return false;
  }
  const auto offset = m_state->reserve(size);
  if (!offset) {
    return false;
  }
  auto& tail        = *m_state->tail;
  auto* chunkHeader = tail.writableHeader();
  auto* output      = tail.mapping.view.get() + sizeof(DeltaLogHeader) + *offset;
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
  // No reader can enter this record until both strings and padding are complete.
  chunkHeader->committedBytes.store(*offset + size, std::memory_order_release);
  if (tail.id != 0) {
    chunkHeader->committedSeq.store(sequence + 1, std::memory_order_release);
  }
  m_state->first->writableHeader()->committedSeq.store(sequence + 1,
                                                       std::memory_order_release);
  return true;
}

namespace
{
  struct OverlayNode
  {
    std::wstring name;
    std::wstring target;
    VfsNodeFlags flags   = VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY;
    bool explicitOverlay = false;
    bool removed         = false;
    bool hideBase        = false;
    std::unordered_map<std::wstring, std::unique_ptr<OverlayNode>, NtCiHash, NtCiEqual>
        children;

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
    std::wstring_view target;
    VfsNodeFlags flags;

    DecodedChildEntry copy() const
    {
      return {std::wstring(name), std::wstring(target), flags};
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
    return EffectiveNode{overlay, baseId, overlay->name, overlay->target,
                         overlay->flags};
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

  using PathTable = std::unordered_map<std::wstring, std::wstring, NtCiHash, NtCiEqual>;
}  // namespace

struct MaterializedDelta::State
{
  explicit State(std::shared_ptr<DeltaShm::State> source)
      : log(std::move(source)), cursor{log->first.get()}
  {}

  std::shared_ptr<DeltaShm::State> log;
  Cursor cursor;
  std::atomic<uint64_t> sequence{0};
  mutable std::shared_mutex mutex;
  OverlayNode root;
  bool baseCleared = false;
  PathTable tombstones;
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

  // A removed subtree must not resurface when a later upsert recreates only
  // one descendant. Its implicit parent keeps the old base branch hidden.
  OverlayNode* ensurePath(std::wstring_view path, const BaseSnapshotView* base)
  {
    VfsPathComponents parts(path);
    auto parent = start(base);
    auto* node  = &root;
    for (auto name = parts.next(); !name.empty(); name = parts.next()) {
      if (!(parent.flags & VFS_FLAG_DIRECTORY)) {
        return nullptr;
      }
      auto found = node->children.find(name);
      if (found == node->children.end()) {
        auto child  = std::make_unique<OverlayNode>();
        child->name = name;
        found       = node->children.emplace(name, std::move(child)).first;
      }
      node          = found->second.get();
      node->removed = false;
      parent        = *mergeNode(node, base, baseChild(base, parent.baseId, name));
    }
    return node;
  }

  void apply(const Record& record, const BaseSnapshotView* base)
  {
    const auto op = record.header.op;
    if (op == DeltaOp::ClearAll) {
      root.children.clear();
      inverse.clear();
      tombstones.clear();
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

    const auto existing = lookup(key, base);
    if (op == DeltaOp::DeleteTombstone) {
      tombstones.insert_or_assign(key, std::wstring(record.target));
    }
    if (op == DeltaOp::RemoveMapping || op == DeltaOp::DeleteTombstone) {
      if (!existing || (op == DeltaOp::RemoveMapping && !record.target.empty() &&
                        !ntCiEquals(normalizeVfsPathKey(existing->target),
                                    normalizeVfsPathKey(record.target)))) {
        return;
      }
      auto* node = ensurePath(key, base);
      node->children.clear();
      node->target.clear();
      node->flags           = VFS_FLAG_DIRECTORY | VFS_FLAG_DUMMY;
      node->explicitOverlay = false;
      node->removed         = true;
      node->hideBase        = true;
      return;
    }

    if (existing && !record.header.overwrite) {
      return;
    }
    auto* node = ensurePath(key, base);
    if (!node) {
      return;
    }
    const bool directory = op == DeltaOp::UpsertDirectory;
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
    node->target          = record.target;
    node->flags           = directory ? record.header.flags | VFS_FLAG_DIRECTORY
                                      : record.header.flags & ~VFS_FLAG_DIRECTORY;
    node->explicitOverlay = true;
    tombstones.erase(key);
  }
};

MaterializedDelta::MaterializedDelta(const DeltaShm& log)
    : m_state(std::make_unique<State>(log.m_state))
{}
MaterializedDelta::~MaterializedDelta() = default;

uint64_t MaterializedDelta::localSeq() const noexcept
{
  return m_state->sequence.load(std::memory_order_acquire);
}

bool MaterializedDelta::replay(const BaseSnapshotView* base)
{
  auto& state = *m_state;
  if (base && base->header().generation != state.log->generation) {
    return false;
  }
  const auto& published = state.log->first->header->committedSeq;
  if (localSeq() == published.load(std::memory_order_acquire)) {
    return true;
  }
  std::unique_lock lock(state.mutex);
  const auto limit = published.load(std::memory_order_acquire);
  auto sequence    = localSeq();
  if (sequence > limit) {
    return false;
  }
  while (sequence < limit) {
    auto cursor       = state.cursor;
    const auto record = state.log->readNext(cursor);
    if (!record) {
      return false;
    }
    state.apply(*record, base);
    cursor.offset += recordSize(record->header);
    state.cursor = cursor;
    state.sequence.store(++sequence, std::memory_order_release);
  }
  return true;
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
  std::optional<std::wstring_view> target;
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
  std::wstring result(*target);
  for (auto name = suffix.next(); !name.empty(); name = suffix.next()) {
    if (!result.empty() && result.back() != L'\\' && result.back() != L'/') {
      result.push_back(L'\\');
    }
    result.append(name);
  }
  return result;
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
  std::vector<DecodedChildEntry> entries;
  if (dir->baseId) {
    base->forEachChild(dir->baseId, [&](uint32_t id, const DecodedBaseNode& child) {
      const auto* overlay = dir->overlay ? dir->overlay->child(child.name) : nullptr;
      if (const auto merged = mergeNode(overlay, base, id)) {
        entries.push_back(merged->copy());
      }
    });
  }
  if (dir->overlay) {
    for (const auto& [name, child] : dir->overlay->children) {
      if (!child->removed && !baseChild(base, dir->baseId, name)) {
        entries.push_back({child->name, child->target, child->flags});
      }
    }
  }
  std::sort(entries.begin(), entries.end(), [](const auto& lhs, const auto& rhs) {
    return ntCiLess(lhs.name, rhs.name);
  });
  return entries;
}

std::optional<std::wstring>
MaterializedDelta::findTombstone(std::wstring_view path) const
{
  const auto key = normalizeVfsPathKey(path);
  std::shared_lock lock(m_state->mutex);
  const auto found = m_state->tombstones.find(key);
  if (found == m_state->tombstones.end()) {
    return std::nullopt;
  }
  return found->second;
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
