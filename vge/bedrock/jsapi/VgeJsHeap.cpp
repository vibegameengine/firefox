#include <algorithm>
#include "VgeJsInternal.h"
#include "gc/VgeJsGcInternal.h"

#include <windows.h>

#include "js/Proxy.h"
#include "mozilla/Assertions.h"
#include "mozilla/mozalloc_oom.h"

namespace vge::jsapi {


namespace {

struct Chunk : public js::gc::ArenaChunkBase {
  Chunk(JSRuntime* aRuntime, bool aHoldsObjects)
      : js::gc::ArenaChunkBase(aRuntime), holdsObjects(aHoldsObjects) {}
  bool holdsObjects;
};

static_assert(sizeof(Chunk) <= js::gc::FirstArenaOffset);

static_assert(sizeof(StringCell) == sizeof(SymbolCell));
static_assert(sizeof(StringCell) == sizeof(BigIntCell));
static_assert(offsetof(StringCell, tail) == offsetof(SymbolCell, tail));
static_assert(offsetof(StringCell, tail) == offsetof(BigIntCell, tail));
static_assert(sizeof(StringCell) % js::gc::CellAlignBytes == 0);
static_assert(sizeof(CellTail) % js::gc::CellAlignBytes == 0);

void ClearCellColor(uint8_t* aCell) {
  js::gc::Cell* cell = reinterpret_cast<js::gc::Cell*>(aCell);
  gc::SetColorBit(cell, js::gc::ColorBit::BlackBit, false);
  gc::SetColorBit(cell, js::gc::ColorBit::GrayOrBlackBit, false);
}

CellPool& PoolFor(JSRuntime* aRuntime, size_t aSize) {
  MOZ_RELEASE_ASSERT(aSize == sizeof(StringCell));
  return aRuntime->cellPools[0];
}

constexpr size_t kCommitStep = 64 * 1024;
constexpr size_t kHeaderCommit =
    (js::gc::FirstArenaOffset + kCommitStep - 1) & ~(kCommitStep - 1);
static_assert(js::gc::ChunkSize % kCommitStep == 0);

Chunk* NewChunk(JSRuntime* aRuntime, uint8_t** aCommitted, bool aHoldsObjects) {
  void* reserve = VirtualAlloc(nullptr, js::gc::ChunkSize * 2, MEM_RESERVE,
                               PAGE_NOACCESS);
  MOZ_RELEASE_ASSERT(reserve);
  uintptr_t aligned = (uintptr_t(reserve) + js::gc::ChunkMask) &
                      ~uintptr_t(js::gc::ChunkMask);
  VirtualFree(reserve, 0, MEM_RELEASE);
  void* chunk = VirtualAlloc(reinterpret_cast<void*>(aligned),
                             js::gc::ChunkSize, MEM_RESERVE, PAGE_NOACCESS);
  if (!chunk) {
    return NewChunk(aRuntime, aCommitted, aHoldsObjects);
  }
  if (!VirtualAlloc(chunk, kHeaderCommit, MEM_COMMIT, PAGE_READWRITE)) {
    mozalloc_handle_oom(kHeaderCommit);
  }
  Chunk* c = new (chunk) Chunk(aRuntime, aHoldsObjects);
  c->info.zone = aRuntime->zone;
  aRuntime->cellChunks.push_back(c);
  *aCommitted = static_cast<uint8_t*>(chunk) + kHeaderCommit;
  return c;
}

uint8_t* BumpCell(JSRuntime* aRuntime, uint8_t*& aCursor, uint8_t*& aLimit,
                  uint8_t*& aCommitted, size_t aBytes, bool aHoldsObjects) {
  if (!aCursor || aCursor + aBytes > aLimit) {
    Chunk* chunk = NewChunk(aRuntime, &aCommitted, aHoldsObjects);
    aCursor = reinterpret_cast<uint8_t*>(chunk) + js::gc::FirstArenaOffset;
    aLimit = reinterpret_cast<uint8_t*>(chunk) + js::gc::ChunkSize;
  }
  uint8_t* block = aCursor;
  aCursor += aBytes;
  while (aCursor > aCommitted) {
    if (!VirtualAlloc(aCommitted, kCommitStep, MEM_COMMIT, PAGE_READWRITE)) {
      mozalloc_handle_oom(kCommitStep);
    }
    aCommitted += kCommitStep;
  }
  return block;
}

}

void* AllocCell(size_t aSize) {
  JSRuntime* rt = Runtime();
  CellPool& c = PoolFor(rt, aSize);
  if (c.freeList) {
    CellTail* tail = c.freeList;
    c.freeList = tail->nextFree;
    uint8_t* cell = reinterpret_cast<uint8_t*>(tail) - offsetof(StringCell, tail);
    memset(cell, 0, aSize);
    return cell;
  }
  void* cell = BumpCell(rt, c.cursor, c.limit, c.committed, aSize, false);
  memset(cell, 0, aSize);
  return cell;
}

void FreeCell(void* aCell, size_t aSize) {
  CellPool& c = PoolFor(Runtime(), aSize);
  CellTail* tail = &static_cast<StringCell*>(aCell)->tail;
  tail->handle.~Global();
  ForgetTail(tail);
  tail->nextFree = c.freeList;
  c.freeList = tail;
}

void* AllocObjectCell(size_t aBytes) {
  JSRuntime* rt = Runtime();
  const size_t total = sizeof(CellTail) + aBytes;
  CellPool& c = rt->objectPools[total / sizeof(uintptr_t)];
  uint8_t* block;
  if (c.freeList) {
    CellTail* tail = c.freeList;
    c.freeList = tail->nextFree;
    block = reinterpret_cast<uint8_t*>(tail);
  } else {
    block = BumpCell(rt, c.cursor, c.limit, c.committed, total, true);
  }
  memset(block, 0, total);
  ClearCellColor(block + sizeof(CellTail));
  return block + sizeof(CellTail);
}

ObjectCell* AllocCompactCell(size_t aBytes) {
  JSRuntime* rt = Runtime();
  CompactPool& c = rt->compactPools[aBytes / sizeof(uintptr_t)];
  uint8_t* block;
  if (c.freeList) {
    block = reinterpret_cast<uint8_t*>(c.freeList);
    c.freeList = reinterpret_cast<ObjectCell*>(c.freeList->words[0] &
                                               ~kCompactTagMask);
  } else {
    block = BumpCell(rt, c.cursor, c.limit, c.committed, aBytes, true);
  }
  memset(block, 0, aBytes);
  ClearCellColor(block);
  return reinterpret_cast<ObjectCell*>(block);
}

void FreeDeadCompactCells(JSRuntime* aRuntime) {
  while (ObjectCell* cell = aRuntime->compactDead) {
    const uintptr_t word = cell->words[0];
    aRuntime->compactDead =
        reinterpret_cast<ObjectCell*>(word & ~kCompactTagMask);
#ifndef VGE_MUTATION_SKIP_FORGET_WRAPPER_KEY
    if ((word & kCompactWrapperKeyBit) && aRuntime->mainContext) {
      ForgetWrapperKey(aRuntime->mainContext, cell->asObject());
    }
#endif
    const uint32_t cellBytes = cell->shape->cellBytes;
    if (JS::Realm* realm = cell->shape->base.realm) {
      MOZ_ASSERT(realm->liveCells > 0);
      realm->liveCells--;
    }
    cell->shape = nullptr;
    CompactPool& c =
        aRuntime->compactPools[cellBytes / sizeof(uintptr_t)];
    cell->words[0] = reinterpret_cast<uintptr_t>(c.freeList) | kCompactDeadBit;
    c.freeList = cell;
  }
}

void FreeObjectCellMemory(ObjectCell* aCell, size_t aBytes) {
  CellPool& c =
      Runtime()->objectPools[(sizeof(CellTail) + aBytes) / sizeof(uintptr_t)];
  CellTail* tail = &aCell->tail();
  tail->handle.~Global();
  ForgetTail(tail);
  tail->nextFree = c.freeList;
  c.freeList = tail;
}

bool IsCellAddress(const void* aPtr) {
  JSRuntime* rt = Runtime();
  if (!rt) {
    return false;
  }
  uintptr_t chunk = uintptr_t(aPtr) & ~uintptr_t(js::gc::ChunkMask);
  for (void* c : rt->cellChunks) {
    if (uintptr_t(c) == chunk) {
      return true;
    }
  }
  return false;
}

bool CellChunkHoldsObjects(const void* aCell) {
  return reinterpret_cast<const Chunk*>(uintptr_t(aCell) &
                                        ~uintptr_t(js::gc::ChunkMask))
      ->holdsObjects;
}

void ReleaseCellChunks(JSRuntime* aRuntime) {
  for (void* c : aRuntime->cellChunks) {
    VirtualFree(c, 0, MEM_RELEASE);
  }
  aRuntime->cellChunks.clear();
}

CellRef RefOf(js::gc::Cell* aCell, JS::TraceKind aKind) {
  if (aKind == JS::TraceKind::Object) {
    return ObjectRef(reinterpret_cast<ObjectCell*>(aCell));
  }
  return CellRef{NonObjectTailOf(aCell, aKind), nullptr};
}

CellTail* NonObjectTailOf(js::gc::Cell* aCell, JS::TraceKind aKind) {
  switch (aKind) {
    case JS::TraceKind::String:
      return &reinterpret_cast<StringCell*>(aCell)->tail;
    case JS::TraceKind::Symbol:
      return &reinterpret_cast<SymbolCell*>(aCell)->tail;
    case JS::TraceKind::BigInt:
      return &reinterpret_cast<BigIntCell*>(aCell)->tail;
    case JS::TraceKind::Script:
      return &reinterpret_cast<StringCell*>(aCell)->tail;
    default:
      return nullptr;
  }
}

Shape* ShapeFor(const JSClass* aClass, JS::Realm* aRealm) {
  JSRuntime* rt = Runtime();
  const size_t slot = ((reinterpret_cast<uintptr_t>(aClass) >> 4) ^
                       (reinterpret_cast<uintptr_t>(aRealm) >> 6)) &
                      (kShapeCacheSize - 1);
  ShapeCacheEntry& cached = rt->shapeCache[slot];
  if (cached.clasp == aClass && cached.realm == aRealm) {
    return cached.shape;
  }
  std::vector<Shape*>& list = rt->shapes[aClass];
  for (Shape* s : list) {
    if (s->base.realm == aRealm) {
      cached = {aClass, aRealm, s};
      return s;
    }
  }
  Shape* s = new Shape();
  s->base.clasp = aClass;
  s->base.realm = aRealm;
  s->shadow.base = &s->base;
  s->isProxy = aClass->isProxyObject();
  MOZ_RELEASE_ASSERT(!s->isProxy || aClass->cOps == &js::ProxyClassOps);
  s->isFunction = aClass == js::FunctionClassPtr ||
                  aClass == js::FunctionExtendedClassPtr;
  s->reservedSlots = JSCLASS_RESERVED_SLOTS(aClass);
  s->anchorSlots = aClass->isDOMClass() && !s->isProxy &&
                   !(aClass->flags & JSCLASS_IS_GLOBAL);
  constexpr uint32_t kProxyHeaderWords = 3;
  s->compactProxy = s->isProxy && aClass->isDOMClass() &&
                    !(aClass->flags & JSCLASS_IS_GLOBAL) &&
                    kProxyHeaderWords + s->reservedSlots <
                        kObjectHeaderWords - 1 + kFixedSlots;
  s->anchorWord = s->compactProxy ? kProxyHeaderWords + s->reservedSlots : 0;
  uint32_t kind = s->isProxy ? uint32_t(JS::shadow::Shape::Kind::Proxy)
                             : uint32_t(JS::shadow::Shape::Kind::Shared);
  uint32_t fixed =
      s->isProxy || s->anchorSlots ? 0
      : s->isFunction
          ? uint32_t(kFixedSlots)
          : uint32_t(std::min<size_t>(s->reservedSlots, kFixedSlots));
  s->fixedSlots = fixed;
  s->cellBytes = s->compactProxy
                     ? uint32_t(sizeof(Shape*) +
                                sizeof(uintptr_t) * (s->anchorWord + 1))
                 : s->isProxy     ? uint32_t(ObjectCell::kMaxBytes)
                 : s->anchorSlots ? uint32_t(kCompactCellBytes)
                                  : uint32_t(sizeof(Shape*) +
                                             sizeof(uintptr_t) *
                                                 (kObjectHeaderWords - 1 + fixed));
  s->shadow.immutableFlags =
      (kind << JS::shadow::Shape::KIND_SHIFT) |
      (fixed << JS::shadow::Shape::FIXED_SLOTS_SHIFT);
  list.push_back(s);
  cached = {aClass, aRealm, s};
  return s;
}

JS::Value* DynamicSlots(ObjectCell* aCell) {
  if (aCell->shape->isProxy) {
    return nullptr;
  }
  if (aCell->shape->anchorSlots) {
    return nullptr;
  }
  JS::Value* slots = aCell->slots();
  return slots == aCell->fixedSlots() ? nullptr : slots;
}

void FreeObjectCell(ObjectCell* aCell) {
  MOZ_RELEASE_ASSERT(!IsCompactCell(aCell));
#ifndef VGE_MUTATION_SKIP_FORGET_WRAPPER_KEY
  if (aCell->tail().wrapperKey) {
    JSRuntime* rt = Runtime();
    if (rt && rt->mainContext) {
      ForgetWrapperKey(rt->mainContext, aCell->asObject());
    }
  }
#endif
  const uint32_t cellBytes = aCell->shape->cellBytes;
  if (JS::Realm* realm = aCell->shape->base.realm) {
    MOZ_ASSERT(realm->liveCells > 0);
    realm->liveCells--;
  }
  JS::Value* slots = DynamicSlots(aCell);
  aCell->shape = nullptr;
  aCell->tail().managed = false;
  if (JSRuntime* rt = Runtime()) {
    std::vector<ObjectCell*>& live = rt->objectCells;
    ObjectCell* last = live.back();
    live[aCell->tail().liveIndex] = last;
    last->tail().liveIndex = aCell->tail().liveIndex;
    live.pop_back();
    rt->deferredObjectFrees.push_back({aCell, slots, cellBytes});
    return;
  }
  delete[] slots;
  FreeObjectCellMemory(aCell, cellBytes);
}

void DrainDeferredObjectFrees(JSRuntime* aRuntime, size_t aLimit) {
  auto& queue = aRuntime->deferredObjectFrees;
  size_t count = std::min(aLimit, queue.size());
  for (size_t i = 0; i < count; i++) {
    DeferredObjectFree entry = queue.back();
    queue.pop_back();
    delete[] entry.slots;
    FreeObjectCellMemory(entry.cell, entry.bytes);
  }
}

extern std::atomic<int64_t> gLiveStringCells;

void FreeStringChars(StringCell* aCell) {
  --gLiveStringCells;
  if (!aCell->external) {
    free(const_cast<void*>(aCell->chars));
    return;
  }
  if (aCell->latin1()) {
    aCell->external->finalize(const_cast<JS::Latin1Char*>(
        static_cast<const JS::Latin1Char*>(aCell->chars)));
  } else {
    aCell->external->finalize(
        const_cast<char16_t*>(static_cast<const char16_t*>(aCell->chars)));
  }
}

}
