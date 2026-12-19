#include "VgeJsInternal.h"
#include "buffers/VgeJsBuffers.h"
#include "gc/VgeJsGcInternal.h"
#include "platform/VgeJsPlatform.h"
#include "scripts/VgeJsScripts.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>

#include "unicode/udata.h"

#include "js/Context.h"
#include "js/GCAPI.h"
#include "js/friend/DOMProxy.h"
#include "js/Initialization.h"
#include "js/RootingAPI.h"
#include "js/TracingAPI.h"
#include "cppgc/heap-state.h"
#include "libplatform/libplatform.h"
#include "v8-gray-marking.h"
#include "v8-vge.h"
#include "mozilla/Maybe.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/StackWalk_windows.h"
#include "mozilla/ThreadLocal.h"

JS::detail::InitState JS::detail::libraryInitState =
    JS::detail::InitState::Uninitialized;

namespace vge::jsapi {

void WeakDirectHandleReset(
    const v8::WeakCallbackInfo<vge::jsapi::DirectHandle>& aData);

namespace {

std::unique_ptr<v8::Platform> sPlatform;
MOZ_THREAD_LOCAL(JSContext*) tlsContext;

#if defined(V8_ENABLE_SANDBOX)
class VgeInSandboxAllocator final : public v8::Allocator {
 public:
  explicit VgeInSandboxAllocator(v8::VirtualAddressSpace* aSpace)
      : mSpace(aSpace),
        mGranularity(std::max<size_t>(aSpace->allocation_granularity(), 4096)),
        mSlabSize(std::max<size_t>(256 * 1024, mGranularity)),
        mSlabMask(~(mSlabSize - 1)) {
    mPartialSlabs.fill(nullptr);
    mClassSlabCount.fill(0);
  }

  ~VgeInSandboxAllocator() override {
    std::lock_guard lock(mMutex);
    for (const auto& [addr, size] : mDirectAllocs) {
      mSpace->FreePages(addr, size);
    }
    mDirectAllocs.clear();
    for (const auto& [base, slab] : mSlabs) {
      mSpace->FreePages(base, mSlabSize);
    }
    mSlabs.clear();
    mPartialSlabs.fill(nullptr);
    mClassSlabCount.fill(0);
  }

  void* Allocate(size_t aSize) override { return AllocateImpl(aSize, true); }

  void* AllocateUninitialized(size_t aSize) override {
    return AllocateImpl(aSize, false);
  }

  void* AllocateUninitializedOrCrash(size_t aSize) override {
    void* ptr = AllocateImpl(aSize, false);
    if (!ptr) {
      MOZ_CRASH("VgeInSandboxAllocator OOM");
    }
    return ptr;
  }

  void Free(void* aPtr) override {
    if (!aPtr) {
      return;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(aPtr);
    uintptr_t freeAddr = 0;
    size_t freeSize = 0;
    {
      std::lock_guard lock(mMutex);
      auto slabIt = mSlabs.find(addr & mSlabMask);
      if (slabIt != mSlabs.end()) {
        Slab* slab = slabIt->second.get();
        const size_t offset = addr - slab->base;
        MOZ_RELEASE_ASSERT(offset < mSlabSize &&
                           (offset % slab->slotSize) == 0);
        const uint32_t slotIdx = static_cast<uint32_t>(offset / slab->slotSize);
        const bool wasFull = slab->liveCount == slab->capacity;
        slab->freeSlots.push_back(slotIdx);
        MOZ_RELEASE_ASSERT(slab->liveCount > 0);
        --slab->liveCount;
        const size_t cls = slab->classIdx;
        if (slab->liveCount == 0 && mClassSlabCount[cls] > 1) {
          if (!wasFull) {
            UnlinkPartial(slab);
          }
          freeAddr = slab->base;
          freeSize = mSlabSize;
          mSlabs.erase(slabIt);
          --mClassSlabCount[cls];
        } else if (wasFull) {
          LinkPartial(slab);
        }
      } else {
        auto directIt = mDirectAllocs.find(addr);
        if (directIt != mDirectAllocs.end()) {
          freeAddr = directIt->first;
          freeSize = directIt->second;
          mDirectAllocs.erase(directIt);
        }
      }
    }
    if (freeSize > 0) {
      mSpace->FreePages(freeAddr, freeSize);
    }
  }

 private:
  static constexpr size_t kClassCount = 12;
  static constexpr size_t kMaxSlabClass = size_t(16) << (kClassCount - 1);
  static constexpr size_t kMaxAllocSize = 1ULL << 36;

  struct Slab {
    uintptr_t base = 0;
    uint8_t classIdx = 0;
    uint32_t slotSize = 0;
    uint32_t capacity = 0;
    uint32_t bumpCursor = 0;
    uint32_t liveCount = 0;
    Slab* prevPartial = nullptr;
    Slab* nextPartial = nullptr;
    std::vector<uint32_t> freeSlots;
  };

  static size_t ClassIndex(size_t aSize) {
    size_t cls = 0;
    size_t slot = 16;
    while (slot < aSize && cls + 1 < kClassCount) {
      slot <<= 1;
      ++cls;
    }
    return cls;
  }

  void LinkPartial(Slab* aSlab) {
    Slab*& head = mPartialSlabs[aSlab->classIdx];
    aSlab->prevPartial = nullptr;
    aSlab->nextPartial = head;
    if (head) {
      head->prevPartial = aSlab;
    }
    head = aSlab;
  }

  void UnlinkPartial(Slab* aSlab) {
    Slab*& head = mPartialSlabs[aSlab->classIdx];
    if (aSlab->prevPartial) {
      aSlab->prevPartial->nextPartial = aSlab->nextPartial;
    } else if (head == aSlab) {
      head = aSlab->nextPartial;
    }
    if (aSlab->nextPartial) {
      aSlab->nextPartial->prevPartial = aSlab->prevPartial;
    }
    aSlab->prevPartial = nullptr;
    aSlab->nextPartial = nullptr;
  }

  void* AllocateImpl(size_t aSize, bool aZeroInit) {
    if (aSize > kMaxAllocSize) {
      return nullptr;
    }
    if (aSize > kMaxSlabClass) {
      const size_t rounded = (aSize + mGranularity - 1) & ~(mGranularity - 1);
      const uintptr_t addr = mSpace->AllocatePages(
          v8::VirtualAddressSpace::kNoHint, rounded, mGranularity,
          v8::PagePermissions::kReadWrite);
      if (!addr) {
        return nullptr;
      }
      {
        std::lock_guard lock(mMutex);
        mDirectAllocs.emplace(addr, rounded);
      }
      return reinterpret_cast<void*>(addr);
    }

    const size_t cls = ClassIndex(aSize);
    const size_t slotSize = size_t(16) << cls;
    void* reusedPtr = nullptr;
    bool fromFreeList = false;
    {
      std::lock_guard lock(mMutex);
      if (Slab* head = mPartialSlabs[cls]) {
        uint32_t slotIdx = 0;
        if (!head->freeSlots.empty()) {
          slotIdx = head->freeSlots.back();
          head->freeSlots.pop_back();
          fromFreeList = true;
        } else {
          slotIdx = head->bumpCursor++;
        }
        ++head->liveCount;
        if (head->liveCount == head->capacity) {
          UnlinkPartial(head);
        }
        reusedPtr =
            reinterpret_cast<void*>(head->base + size_t(slotIdx) * slotSize);
      }
    }
    if (reusedPtr) {
      if (aZeroInit && fromFreeList && aSize > 0) {
        std::memset(reusedPtr, 0, aSize);
      }
      return reusedPtr;
    }

    const uintptr_t base = mSpace->AllocatePages(
        v8::VirtualAddressSpace::kNoHint, mSlabSize, mSlabSize,
        v8::PagePermissions::kReadWrite);
    if (!base) {
      return nullptr;
    }
    auto slab = std::make_unique<Slab>();
    slab->base = base;
    slab->classIdx = static_cast<uint8_t>(cls);
    slab->slotSize = static_cast<uint32_t>(slotSize);
    slab->capacity = static_cast<uint32_t>(mSlabSize / slotSize);
    slab->bumpCursor = 1;
    slab->liveCount = 1;
    {
      std::lock_guard lock(mMutex);
      Slab* raw = slab.get();
      mSlabs.emplace(base, std::move(slab));
      ++mClassSlabCount[cls];
      if (raw->liveCount < raw->capacity) {
        LinkPartial(raw);
      }
    }
    return reinterpret_cast<void*>(base);
  }

  v8::VirtualAddressSpace* mSpace = nullptr;
  size_t mGranularity = 65536;
  size_t mSlabSize = 256 * 1024;
  uintptr_t mSlabMask = ~(uintptr_t(256 * 1024) - 1);
  std::mutex mMutex;
  std::unordered_map<uintptr_t, size_t> mDirectAllocs;
  std::unordered_map<uintptr_t, std::unique_ptr<Slab>> mSlabs;
  std::array<Slab*, kClassCount> mPartialSlabs;
  std::array<size_t, kClassCount> mClassSlabCount;
};
#endif

struct LiveRuntimeEntry {
  v8::Isolate* isolate = nullptr;
  uint32_t backgroundUsers = 0;
  bool disposing = false;
};

std::mutex gLiveRuntimesLock;
std::condition_variable gLiveRuntimesCv;
std::unordered_map<uint64_t, LiveRuntimeEntry> gLiveRuntimes;
uint64_t gPrimaryRuntimeId = 0;

class RootMarker final : public JS::CallbackTracer {
 public:
  explicit RootMarker(JSRuntime* aRuntime)
      : JS::CallbackTracer(aRuntime, JS::TracerKind::Callback,
                           JS::WeakMapTraceAction::TraceKeysAndValues) {}

  bool onChild(JS::GCCellPtr aThing, const char* aName) override {
    CellRef ref = RefOf(aThing.asCell(), aThing.kind());
    if (ref.anchor) {
      if (!ref.anchor->RootedThisGC() && ref.HasV8()) {
        ref.anchor->SetRootedThisGC(true);
        runtime()->rootedAnchors.emplace_back(ref.anchor);
      }
      return true;
    }
    CellTail* tail = ref.tail;
    MarkManagedCell(tail, 1);
    if (!tail || tail->rootedThisGC || !CellHasV8(tail)) {
      return true;
    }
    tail->rootedThisGC = true;
    if (tail->anchor) {
      runtime()->rootedAnchors.emplace_back(tail->anchor);
    } else {
      tail->handle.ClearWeak();
    }
    runtime()->strongThisGC.push_back(tail);
    return true;
  }
};

void MakeWeak(CellTail* aTail) {
  if (!aTail->pinned) {
    aTail->handle.SetWeak();
  }
}

void FreeDeadCell(CellTail* aTail) {
  if (aTail->kind == CellKind::Object) {
    FreeObjectCell(ObjectCell::fromTail(aTail));
    return;
  }
  StringCell* cell = reinterpret_cast<StringCell*>(
      reinterpret_cast<uint8_t*>(aTail) - offsetof(StringCell, tail));
  if (aTail->kind == CellKind::String) {
    FreeStringChars(cell);
  }
  FreeCell(cell, sizeof(StringCell));
}

void ReleaseUnmarkedManagedCells(JSRuntime* aRuntime) {
  size_t objectSites[8] = {};
  size_t stringSites[8] = {};
  size_t externalStrings = 0;
  std::vector<ObjectCell*>& objects = aRuntime->managedObjects;
  size_t keptObjects = 0;
  for (ObjectCell* cell : objects) {
    if (!cell->tail().managed) {
      continue;
    }
    objectSites[cell->tail().marked & 7]++;
    if (cell->tail().marked) {
      cell->tail().marked = 0;
      objects[keptObjects++] = cell;
      continue;
    }
    if (aRuntime->mainContext) {
      DetachManagedObjectCell(aRuntime->mainContext, cell);
    }
    FreeObjectCell(cell);
  }
  objects.resize(keptObjects);
  std::vector<StringCell*>& scripts = aRuntime->managedScripts;
  size_t keptScripts = 0;
  for (StringCell* cell : scripts) {
    if (cell->tail.marked) {
      cell->tail.marked = 0;
      scripts[keptScripts++] = cell;
    } else {
      FreeDeadScriptCell(cell);
    }
  }
  scripts.resize(keptScripts);
  std::vector<StringCell*>& cells = aRuntime->managedStrings;
  size_t kept = 0;
  for (StringCell* cell : cells) {
    if (!cell->tail.managed) {
      continue;
    }
    stringSites[cell->tail.marked & 7]++;
    if (cell->charRefs.load(std::memory_order_relaxed)) {
      externalStrings++;
    }
    if (cell->tail.marked) {
      cell->tail.marked = 0;
      cells[kept++] = cell;
    } else if (cell->charRefs.load(std::memory_order_acquire)) {
      cells[kept++] = cell;
    } else {
      if (cell->tail.isAtom) {
        ForgetAtom(aRuntime, cell);
      }
      FreeDeadCell(&cell->tail);
    }
  }
  cells.resize(kept);
  static const bool sLog = !!getenv("VGE_GC_LOG");
  if (sLog) {
    fprintf(stderr,
            "VGEMANAGED inGC %d objects free %zu root %zu wrap %zu slotw %zu "
            "heapw %zu gray %zu proxy %zu new %zu strings free %zu root %zu "
            "wrap %zu slotw %zu heapw %zu gray %zu proxy %zu new %zu "
            "external %zu total %zu\n",
            aRuntime->inGC, objectSites[0], objectSites[1], objectSites[2],
            objectSites[3], objectSites[4], objectSites[5], objectSites[6],
            objectSites[7], stringSites[0], stringSites[1], stringSites[2],
            stringSites[3], stringSites[4], stringSites[5], stringSites[6],
            stringSites[7], externalStrings, cells.size());
    ScriptDataCensus scripts = CountThreadScriptData();
    fprintf(stderr,
            "VGESCRIPTS rt %llu process %lld cells %zu thread %zu "
            "with_cell %zu live_v8 %zu held %zu releasing %zu links %zu "
            "without_realm %zu realms %zu retired %zu max_per_id %zu "
            "realms_of_max_id %zu max_per_id_realm %zu\n",
            static_cast<unsigned long long>(aRuntime->id),
            static_cast<long long>(gLiveScriptData.load()),
            aRuntime->managedScripts.size(), scripts.total, scripts.withCell,
            scripts.withLiveV8, scripts.held, scripts.releasing, scripts.links,
            scripts.withoutRealm, aRuntime->realms.size(), scripts.retired,
            scripts.maxPerId, scripts.realmsOfMaxId, scripts.maxPerIdAndRealm);
    size_t dyingCells = 0;
    size_t dyingEntered = 0;
    for (JS::Realm* realm : aRuntime->dyingRealms) {
      dyingCells += realm->liveCells;
      dyingEntered += realm->enterDepth > 0;
    }
    size_t realmsWithScripts = 0;
    size_t blackGlobals = 0;
    for (JS::Realm* realm : aRuntime->realms) {
      realmsWithScripts += realm->liveCells > 0;
      if (realm->global && !realm->contextDead &&
          aRuntime->blackGlobalCallback &&
          aRuntime->blackGlobalCallback(realm->global)) {
        blackGlobals++;
      }
    }
    v8::HeapStatistics heapStats;
    aRuntime->isolate->GetHeapStatistics(&heapStats);
    fprintf(stderr,
            "VGEREALMS live %zu with_cells %zu black_globals %zu dying %zu "
            "dying_cells %zu dying_entered %zu v8_used %.1fMiB v8_ext %.1fMiB\n",
            aRuntime->realms.size(), realmsWithScripts, blackGlobals,
            aRuntime->dyingRealms.size(), dyingCells, dyingEntered,
            heapStats.used_heap_size() / 1048576.0,
            heapStats.external_memory() / 1048576.0);
    fflush(stderr);
  }
}

void SweepPhantomCells(JSRuntime* aRuntime) {
  aRuntime->phantomSweepPosted = false;
  mozilla::TimeStamp sweepStart = mozilla::TimeStamp::Now();
  std::vector<CellTail*> dead;
  dead.swap(aRuntime->deadTails);
  for (CellTail* tail : dead) {
    FreeDeadCell(tail);
  }
  DrainDeferredObjectFrees(aRuntime, SIZE_MAX);
  static const bool sCensus = !!getenv("VGE_GC_LOG");
  if (sCensus) {
    size_t anchored = 0, plainWeak = 0, plainStrong = 0, empty = 0;
    for (ObjectCell* cell : aRuntime->objectCells) {
      if (cell->tail().anchor) {
        anchored++;
      } else if (cell->tail().handle.IsEmpty()) {
        empty++;
      } else if (cell->tail().handle.IsWeak()) {
        plainWeak++;
      } else {
        plainStrong++;
      }
    }
    size_t compact = 0;
    for (Anchor* anchor : aRuntime->anchors) {
      if (anchor->Cell() && IsCompactCell(anchor->Cell())) {
        compact++;
      }
    }
    v8::HeapStatistics stats;
    aRuntime->isolate->GetHeapStatistics(&stats);
    fprintf(stderr, "VGESWEEP total %.3f\n",
            (mozilla::TimeStamp::Now() - sweepStart).ToMilliseconds());
    fprintf(stderr,
            "VGECENSUS objects %zu compact %zu anchored %zu plain_weak %zu "
            "plain_strong %zu empty %zu strings %lld atoms %zu symbols %zu "
            "global_handles %zu\n",
            aRuntime->objectCells.size(), compact, anchored, plainWeak,
            plainStrong, empty, static_cast<long long>(gLiveStringCells.load()),
            aRuntime->atoms.size(), aRuntime->symbols.size(),
            stats.used_global_handles_size() / 32);
    fflush(stderr);
  }
}

void CollectResetCells(JSRuntime* aRuntime) {
  std::vector<uintptr_t> globals;
  v8::TakeResetHandles(aRuntime->isolate, &globals);
  for (uintptr_t global : globals) {
    CellTail* tail =
        reinterpret_cast<CellTail*>(global - offsetof(CellTail, handle));
    if (tail->managed || tail->anchor) {
      continue;
    }
    aRuntime->deadTails.push_back(tail);
  }
}

class PhantomSweepTask final : public v8::Task {
 public:
  explicit PhantomSweepTask(JSRuntime* aRuntime) : mRuntime(aRuntime) {}
  void Run() override { SweepPhantomCells(mRuntime); }

 private:
  JSRuntime* mRuntime;
};

class GraveyardDrainTask final : public v8::Task {
 public:
  explicit GraveyardDrainTask(JSRuntime* aRuntime) : mRuntime(aRuntime) {}
  void Run() override {
    mRuntime->graveyardDrainPosted = false;
    DrainGraveyard();
  }

 private:
  JSRuntime* mRuntime;
};

void SchedulePhantomSweep(JSRuntime* aRuntime) {
  if (aRuntime->phantomSweepPosted || aRuntime->deadTails.empty() ||
      aRuntime->synchronousGc) {
    return;
  }
  aRuntime->phantomSweepPosted = true;
  sPlatform->GetForegroundTaskRunner(aRuntime->isolate)
      ->PostTask(std::make_unique<PhantomSweepTask>(aRuntime));
}

void TraceStackRoots(JSContext* aCx, JSTracer* aTracer) {
  JS::RootingContext* rc = JS::RootingContext::get(aCx);
  rc->traceStackRoots(aTracer);
  rc->traceAllGCRooters(aTracer);
}

void TracePersistentRoot(JSTracer* aTracer, JS::RootKind aKind,
                         js::PersistentRootedBase* aRoot) {
  void* address = reinterpret_cast<uint8_t*>(aRoot) +
                  sizeof(mozilla::LinkedListElement<js::PersistentRootedBase>);
  switch (aKind) {
    case JS::RootKind::Object:
      if (*static_cast<JSObject**>(address)) {
        JS::TraceRoot(aTracer, static_cast<JSObject**>(address), "persistent");
      }
      break;
    case JS::RootKind::String:
      if (*static_cast<JSString**>(address)) {
        JS::TraceRoot(aTracer, static_cast<JSString**>(address), "persistent");
      }
      break;
    case JS::RootKind::Symbol:
      if (*static_cast<JS::Symbol**>(address)) {
        JS::TraceRoot(aTracer, static_cast<JS::Symbol**>(address),
                      "persistent");
      }
      break;
    case JS::RootKind::BigInt:
      if (*static_cast<JS::BigInt**>(address)) {
        JS::TraceRoot(aTracer, static_cast<JS::BigInt**>(address),
                      "persistent");
      }
      break;
    case JS::RootKind::Script:
      if (*static_cast<JSScript**>(address)) {
        JS::TraceRoot(aTracer, static_cast<JSScript**>(address), "persistent");
      }
      break;
    case JS::RootKind::Value:
      JS::TraceRoot(aTracer, static_cast<JS::Value*>(address), "persistent");
      break;
    case JS::RootKind::Id:
      JS::TraceRoot(aTracer, static_cast<jsid*>(address), "persistent");
      break;
    case JS::RootKind::Traceable:
      static_cast<js::PersistentRootedTraceableBase*>(aRoot)->trace(
          aTracer, "persistent");
      break;
    default:
      break;
  }
}

void TraceAllRoots(JSRuntime* aRuntime, JSTracer* aTracer) {
  if (aRuntime->mainContext) {
    TraceStackRoots(aRuntime->mainContext, aTracer);
    JS::TraceRoot(aTracer, &aRuntime->mainContext->pendingException,
                  "pending exception");
  }
  for (size_t k = 0; k < size_t(JS::RootKind::Limit); k++) {
    for (js::PersistentRootedBase* r : aRuntime->heapRoots[k]) {
      TracePersistentRoot(aTracer, JS::RootKind(k), r);
    }
  }
  for (auto& [op, data] : aRuntime->blackRootTracers) {
    op(aTracer, data);
  }
  TraceEnteredRealmGlobals(aRuntime, aTracer);
}

void TraceBlackGlobals(JSRuntime* aRuntime, JSTracer* aTracer) {
  if (!aRuntime->blackGlobalCallback) {
    return;
  }
  for (JS::Realm* realm : aRuntime->realms) {
    if (realm->global && !realm->contextDead &&
        aRuntime->blackGlobalCallback(realm->global)) {
      JS::TraceRoot(aTracer, &realm->global, "live window global");
    }
  }
}

bool IsMinorGC(v8::GCType aType) {
  return aType & (v8::kGCTypeScavenge | v8::kGCTypeMinorMarkSweep);
}

void HoldYoungCells(JSRuntime* aRuntime) {
  for (CellTail* tail : aRuntime->youngTails) {
    if (!tail->handle.IsEmpty()) {
      tail->handle.ClearWeak();
    }
  }
  for (DirectHandle* dh : aRuntime->youngDirectHandles) {
    auto* global = reinterpret_cast<v8::Global<v8::Object>*>(&dh->mSlot);
    if (!global->IsEmpty()) {
      global->ClearWeak();
    }
  }
}

void ReleaseYoungCells(JSRuntime* aRuntime) {
  for (size_t i = 0; i < aRuntime->youngTails.size();) {
    CellTail* tail = aRuntime->youngTails[i];
    if (tail->handle.IsEmpty() || !v8::IsGlobalInYoungGeneration(tail->handle)) {
      if (!tail->handle.IsEmpty()) {
        MakeWeak(tail);
      }
      CellTail* last = aRuntime->youngTails.back();
      aRuntime->youngTails[i] = last;
      last->youngIndex = uint32_t(i) + 1;
      aRuntime->youngTails.pop_back();
      tail->youngIndex = 0;
      continue;
    }
    MakeWeak(tail);
    ++i;
  }
  for (size_t i = 0; i < aRuntime->youngDirectHandles.size();) {
    DirectHandle* dh = aRuntime->youngDirectHandles[i];
    auto* global = reinterpret_cast<v8::Global<v8::Object>*>(&dh->mSlot);
    if (global->IsEmpty() ||
        !v8::IsGlobalInYoungGeneration(
            *reinterpret_cast<const v8::Global<v8::Value>*>(global))) {
      if (!global->IsEmpty() && !(dh->mFlags & DirectHandle::kFlagRooted)) {
        global->SetWeak(dh, WeakDirectHandleReset,
                        v8::WeakCallbackType::kParameter);
      }
      DirectHandle* last = aRuntime->youngDirectHandles.back();
      aRuntime->youngDirectHandles[i] = last;
      last->mYoungIdx = uint32_t(i);
      aRuntime->youngDirectHandles.pop_back();
      dh->mYoungIdx = DirectHandle::kNoIndex;
      dh->mFlags &= ~DirectHandle::kFlagYoung;
      continue;
    }
    if (!(dh->mFlags & DirectHandle::kFlagRooted)) {
      global->SetWeak(dh, WeakDirectHandleReset,
                      v8::WeakCallbackType::kParameter);
    }
    ++i;
  }
}

void RealmContextDied(const v8::WeakCallbackInfo<JS::Realm>& aInfo) {
  JS::Realm* realm = aInfo.GetParameter();
  realm->context.Reset();
  realm->contextDead = true;
  realm->global = nullptr;
  realm->nativeGlobal = nullptr;
  realm->runtime->dyingRealms.push_back(realm);
}

void RunClassFinalizer(JSRuntime* aRuntime, ObjectCell* aCell) {
  if (IsCompactCell(aCell)) {
    Anchor* anchor = CompactAnchor(aCell);
    if (anchor->ClassFinalized()) {
      return;
    }
    anchor->SetClassFinalized();
  } else {
    if (aCell->tail().classFinalized) {
      return;
    }
    aCell->tail().classFinalized = true;
  }
  const JSClass* clasp = aCell->shape->base.clasp;
  if ((clasp->flags & JSCLASS_IS_GLOBAL) && aCell->shape->base.realm) {
    aCell->shape->base.realm->nativeGlobal = nullptr;
  }
  if (clasp->hasFinalize()) {
    clasp->doFinalize(reinterpret_cast<JS::GCContext*>(aRuntime),
                      aCell->asObject());
  }
}

void FinalizeDeadAnchoredCells(JSRuntime* aRuntime) {
  std::vector<ObjectCell*> dead;
  dead.swap(aRuntime->deadAnchored);
  for (ObjectCell* cell : dead) {
    RunClassFinalizer(aRuntime, cell);
  }
}

void FinalizeAnchoredCell(JSRuntime* aRuntime, ObjectCell* aCell) {
  RunClassFinalizer(aRuntime, aCell);
  std::erase(aRuntime->deadAnchored, aCell);
  aCell->tail().anchor = nullptr;
  aCell->tail().handle.Reset();
  FreeObjectCell(aCell);
}

void FinalizePendingCells(JSRuntime* aRuntime) {
  while (!aRuntime->pendingFinalize.empty()) {
    std::vector<ObjectCell*> pending;
    pending.swap(aRuntime->pendingFinalize);
    for (ObjectCell* cell : pending) {
      FinalizeAnchoredCell(aRuntime, cell);
    }
  }
}

void DeleteRealmShapes(JSRuntime* aRuntime, JS::Realm* aRealm) {
  for (ShapeCacheEntry& entry : aRuntime->shapeCache) {
    if (entry.realm == aRealm) {
      entry = {};
    }
  }
  for (auto& [clasp, list] : aRuntime->shapes) {
    std::vector<Shape*> kept;
    for (Shape* shape : list) {
      if (shape->base.realm == aRealm) {
        delete shape;
      } else {
        kept.push_back(shape);
      }
    }
    list = std::move(kept);
  }
}

void DestroyRealm(JSRuntime* aRuntime, JS::Realm* aRealm,
                  bool aDestroyingRuntime) {
  vge::jsapi::NotifyCdpRealmDestroyed(aRealm);
  JS::GCContext* gcx = reinterpret_cast<JS::GCContext*>(aRuntime);
  if (aRuntime->destroyRealmCallback) {
    aRuntime->destroyRealmCallback(gcx, aRealm);
  }
  if (aRealm->principals) {
    JS_DropPrincipals(aRuntime->mainContext, aRealm->principals);
    aRealm->principals = nullptr;
  }
  ForgetRealmClasses(aRealm);
  ForgetRealmProxies(aRealm);
  ForgetRealmScripts(aRealm);
  std::erase(aRuntime->realms, aRealm);
  std::erase(aRuntime->dyingRealms, aRealm);
  JS::Compartment* comp = aRealm->compartment();
  std::erase(comp->realms, aRealm);
  if (!aDestroyingRuntime) {
    DeleteRealmShapes(aRuntime, aRealm);
  }
  aRealm->reflectGet.Reset();
  aRealm->context.Reset();
  if (!aDestroyingRuntime && aRuntime->isolate) {
    aRuntime->isolate->ContextDisposedNotification(false);
  }
  delete aRealm;
  if (!comp->realms.empty()) {
    return;
  }
  if (aRuntime->destroyCompartmentCallback) {
    aRuntime->destroyCompartmentCallback(gcx, comp);
  }
  ForgetCompartmentClasses(comp);
  ForgetCompartmentProxies(comp);
  delete comp;
}

void SweepDyingRealms(JSRuntime* aRuntime) {
  std::vector<JS::Realm*> dead;
  for (JS::Realm* realm : aRuntime->dyingRealms) {
    if (realm->liveCells == 0 && realm->enterDepth == 0) {
      dead.push_back(realm);
    }
  }
  for (JS::Realm* realm : dead) {
    DestroyRealm(aRuntime, realm, false);
  }
}

size_t GlobalHandleCount(v8::Isolate* aIsolate) {
  v8::HeapStatistics stats;
  aIsolate->GetHeapStatistics(&stats);
  return stats.used_global_handles_size() / 32;
}

void GCPrologue(v8::Isolate* aIsolate, v8::GCType aType,
                v8::GCCallbackFlags aFlags, void* aData) {
  JSRuntime* rt = static_cast<JSRuntime*>(aData);
  if (IsMinorGC(aType)) {
    rt->gcNumber++;
    HoldYoungCells(rt);
    return;
  }
  static const bool sLog = !!getenv("VGE_GC_LOG");
  const size_t strongBefore = rt->strongThisGC.size();
  const size_t anchorsBefore = rt->rootedAnchors.size();
  if (aType & v8::kGCTypeIncrementalMarking) {
    RootMarker marker(rt);
    gActiveRootMarkerRuntime = rt;
    TraceAllRoots(rt, &marker);
    TraceBlackGlobals(rt, &marker);
    gActiveRootMarkerRuntime = nullptr;
    if (sLog) {
      fprintf(stderr, "VGEPROLOGUE start strong +%zu anchors +%zu globals %zu\n",
              rt->strongThisGC.size() - strongBefore,
              rt->rootedAnchors.size() - anchorsBefore,
              GlobalHandleCount(aIsolate));
    }
    return;
  }
  if (!(aType & v8::kGCTypeMarkSweepCompact) || rt->inGC) {
    return;
  }
  rt->inGC = true;
  rt->gcNumber++;
  if (rt->gcCallback && rt->mainContext) {
    rt->gcCallback(rt->mainContext, JSGC_BEGIN, JS::GCReason::API,
                   rt->gcCallbackData);
  }
  RootMarker marker(rt);
  gActiveRootMarkerRuntime = rt;
  TraceAllRoots(rt, &marker);
  TraceBlackGlobals(rt, &marker);
  gActiveRootMarkerRuntime = nullptr;
  if (sLog) {
    fprintf(stderr,
            "VGEPROLOGUE final strong +%zu anchors +%zu total %zu/%zu "
            "scope_handles %d in_context %d globals %zu live_anchors %zu cells %zu\n",
            rt->strongThisGC.size() - strongBefore,
            rt->rootedAnchors.size() - anchorsBefore, rt->strongThisGC.size(),
            rt->rootedAnchors.size(), v8::HandleScope::NumberOfHandles(aIsolate),
            aIsolate->InContext(), GlobalHandleCount(aIsolate),
            rt->anchors.size(), rt->objectCells.size());
  }
}

constexpr size_t kDeferredFreesPerScavenge = 512;

void GCEpilogue(v8::Isolate* aIsolate, v8::GCType aType,
                v8::GCCallbackFlags aFlags, void* aData) {
  JSRuntime* rt = static_cast<JSRuntime*>(aData);
  if (IsMinorGC(aType)) {
    ReleaseYoungCells(rt);
    DrainDeferredObjectFrees(rt, kDeferredFreesPerScavenge);
    return;
  }
  if (!(aType & v8::kGCTypeMarkSweepCompact)) {
    return;
  }
  ReleaseYoungCells(rt);
  CollectResetCells(rt);
  SchedulePhantomSweep(rt);
  if (!rt->inGC) {
    for (DirectHandle* dh : rt->strongDirectHandles) {
      dh->mStrongIdx = DirectHandle::kNoIndex;
      dh->mFlags &= ~DirectHandle::kFlagRooted;
      auto* handle = reinterpret_cast<v8::Global<v8::Object>*>(&dh->mSlot);
      if (!handle->IsEmpty()) {
        handle->SetWeak(dh, WeakDirectHandleReset,
                        v8::WeakCallbackType::kParameter);
      }
    }
    rt->strongDirectHandles.clear();
    for (cppgc::Persistent<Anchor>& anchor : rt->rootedAnchors) {
      anchor->SetRootedThisGC(false);
    }
    rt->rootedAnchors.clear();
    ClearGrayAnchors(rt);
    ReleaseUnmarkedManagedCells(rt);
    FinalizeDeadAnchoredCells(rt);
    FreeDeadCompactCells(rt);
    return;
  }
  for (CellTail* tail : rt->strongThisGC) {
    tail->rootedThisGC = false;
    if (!tail->handle.IsEmpty()) {
      MakeWeak(tail);
    }
  }
  rt->strongThisGC.clear();
  for (DirectHandle* dh : rt->strongDirectHandles) {
    dh->mStrongIdx = DirectHandle::kNoIndex;
    dh->mFlags &= ~DirectHandle::kFlagRooted;
    auto* handle = reinterpret_cast<v8::Global<v8::Object>*>(&dh->mSlot);
    if (!handle->IsEmpty()) {
      handle->SetWeak(dh, WeakDirectHandleReset,
                      v8::WeakCallbackType::kParameter);
    }
  }
  rt->strongDirectHandles.clear();
  for (cppgc::Persistent<Anchor>& anchor : rt->rootedAnchors) {
    anchor->SetRootedThisGC(false);
  }
  rt->rootedAnchors.clear();
  ClearGrayAnchors(rt);
  static const bool sBarrierLog = !!getenv("VGE_GC_LOG");
  if (sBarrierLog) {
    fprintf(stderr, "VGEINGCBARRIER exposure %zu slot %zu heap %zu\n",
            gBarrierMarksInGC[0], gBarrierMarksInGC[1], gBarrierMarksInGC[2]);
  }
  gBarrierMarksInGC[0] = gBarrierMarksInGC[1] = gBarrierMarksInGC[2] = 0;
  rt->inGC = false;
  if (rt->mainContext) {
    JS::GCContext* gcx = reinterpret_cast<JS::GCContext*>(rt);
    for (auto& [cb, data] : rt->finalizeCallbacks) {
      cb(gcx, JSFINALIZE_GROUP_PREPARE, data);
    }
    if (rt->weakPointerSweep) {
      rt->sweepingManaged = true;
      rt->sweepingWeakPointers = true;
      rt->weakPointerSweep(rt);
      rt->sweepingWeakPointers = false;
      rt->sweepingManaged = false;
    }
    ReleaseUnmarkedManagedCells(rt);
    for (auto& [cb, data] : rt->finalizeCallbacks) {
      cb(gcx, JSFINALIZE_GROUP_START, data);
    }
    FinalizeDeadAnchoredCells(rt);
    FinalizePendingCells(rt);
    for (auto& [cb, data] : rt->finalizeCallbacks) {
      cb(gcx, JSFINALIZE_GROUP_END, data);
      cb(gcx, JSFINALIZE_COLLECTION_END, data);
    }
    if (rt->gcCallback) {
      rt->gcCallback(rt->mainContext, JSGC_END, JS::GCReason::API,
                     rt->gcCallbackData);
    }
  }
  FreeDeadCompactCells(rt);
  MOZ_RELEASE_ASSERT(!rt->compactDead);
  if (rt->mainContext) {
    SweepDyingRealms(rt);
  }
}

}

void ScheduleGraveyardDrain(JSRuntime* aRuntime) {
  if (aRuntime->graveyardDrainPosted) {
    return;
  }
  aRuntime->graveyardDrainPosted = true;
  sPlatform->GetForegroundTaskRunner(aRuntime->isolate)
      ->PostTask(std::make_unique<GraveyardDrainTask>(aRuntime));
}

void FinishPhantomSweep(JSRuntime* aRuntime) {
  if (!aRuntime->phantomSweepPosted && !aRuntime->deadTails.empty()) {
    SweepPhantomCells(aRuntime);
  }
}

void TraceEnteredRealmGlobals(JSRuntime* aRuntime, JSTracer* aTracer) {
  for (JS::Realm* realm : aRuntime->realms) {
    if (realm->enterDepth > 0 && realm->global) {
      JS::TraceRoot(aTracer, &realm->global, "on-stack realm global");
    }
  }
}

void MakeCellWeak(CellTail* aTail) { MakeWeak(aTail); }

void NoteDeadAnchoredCell(CellTail* aTail) {
  Runtime()->deadAnchored.push_back(ObjectCell::fromTail(aTail));
}

void ForgetTail(CellTail* aTail) {
  if (JSRuntime* rt = Runtime(); rt && aTail && aTail->youngIndex != 0) {
    uint32_t idx = aTail->youngIndex - 1;
    if (idx < rt->youngTails.size() && rt->youngTails[idx] == aTail) {
      CellTail* last = rt->youngTails.back();
      rt->youngTails[idx] = last;
      last->youngIndex = idx + 1;
      rt->youngTails.pop_back();
    }
    aTail->youngIndex = 0;
  }
}

void WatchRealmContext(JS::Realm* aRealm) {
  aRealm->context.SetWeak(aRealm, RealmContextDied,
                          v8::WeakCallbackType::kParameter);
}

static void (*sCdpRealmCreatedHook)(JSContext*, JS::Realm*) = nullptr;
static void (*sCdpRealmDestroyedHook)(JS::Realm*) = nullptr;

void SetCdpRealmHooks(void (*aOnCreate)(JSContext*, JS::Realm*),
                      void (*aOnDestroy)(JS::Realm*)) {
  sCdpRealmCreatedHook = aOnCreate;
  sCdpRealmDestroyedHook = aOnDestroy;
}

void NotifyCdpRealmCreated(JSContext* aCx, JS::Realm* aRealm) {
  if (sCdpRealmCreatedHook) {
    sCdpRealmCreatedHook(aCx, aRealm);
  }
}

void NotifyCdpRealmDestroyed(JS::Realm* aRealm) {
  if (sCdpRealmDestroyedHook) {
    sCdpRealmDestroyedHook(aRealm);
  }
}

size_t gBarrierMarksInGC[3] = {};
thread_local Anchor* gFinalizingAnchor = nullptr;
thread_local ObjectCell* gFinalizingTempCell = nullptr;
thread_local v8::GrayRootMarker* gActiveGrayRootMarker = nullptr;
thread_local JSRuntime* gActiveRootMarkerRuntime = nullptr;
thread_local V8WrapRequest* gV8WrapRequest = nullptr;

namespace {

struct GrayAnchorBuffer {
  std::atomic<uint64_t> runtime{0};
  std::vector<Anchor*> anchors;
};

std::mutex sGrayAnchorBuffersLock;
std::vector<GrayAnchorBuffer*> sGrayAnchorBuffers;

struct ThreadGrayAnchorBuffers {
  std::vector<GrayAnchorBuffer*> buffers;

  ~ThreadGrayAnchorBuffers() {
    std::lock_guard<std::mutex> lock(sGrayAnchorBuffersLock);
    for (GrayAnchorBuffer* buffer : buffers) {
      std::erase(sGrayAnchorBuffers, buffer);
      delete buffer;
    }
  }
};

thread_local ThreadGrayAnchorBuffers tThreadGrayAnchorBuffers;

GrayAnchorBuffer* GrayAnchorBufferFor(uint64_t aRuntime) {
  std::vector<GrayAnchorBuffer*>& tGrayAnchorBuffers =
      tThreadGrayAnchorBuffers.buffers;
  for (GrayAnchorBuffer* candidate : tGrayAnchorBuffers) {
    if (candidate->runtime.load(std::memory_order_acquire) == aRuntime) {
      return candidate;
    }
  }
  for (GrayAnchorBuffer* candidate : tGrayAnchorBuffers) {
    uint64_t free = 0;
    if (candidate->runtime.compare_exchange_strong(
            free, aRuntime, std::memory_order_acq_rel)) {
      return candidate;
    }
  }
  GrayAnchorBuffer* buffer = new GrayAnchorBuffer();
  buffer->runtime.store(aRuntime, std::memory_order_release);
  tGrayAnchorBuffers.push_back(buffer);
  std::lock_guard<std::mutex> lock(sGrayAnchorBuffersLock);
  sGrayAnchorBuffers.push_back(buffer);
  return buffer;
}

void RecordGrayAnchor(JSRuntime* aRuntime, Anchor* aAnchor) {
  GrayAnchorBufferFor(aRuntime->id)->anchors.push_back(aAnchor);
}

}

void TakeGrayAnchors(JSRuntime* aRuntime, std::vector<Anchor*>* aOut) {
  std::lock_guard<std::mutex> lock(sGrayAnchorBuffersLock);
  for (GrayAnchorBuffer* buffer : sGrayAnchorBuffers) {
    if (buffer->runtime.load(std::memory_order_acquire) != aRuntime->id) {
      continue;
    }
    aOut->insert(aOut->end(), buffer->anchors.begin(), buffer->anchors.end());
    buffer->anchors.clear();
  }
}

void ClearGrayAnchors(JSRuntime* aRuntime) {
  std::lock_guard<std::mutex> lock(sGrayAnchorBuffersLock);
  for (GrayAnchorBuffer* buffer : sGrayAnchorBuffers) {
    if (buffer->runtime.load(std::memory_order_acquire) == aRuntime->id) {
      buffer->anchors.clear();
    }
  }
}

void ForgetGrayAnchors(JSRuntime* aRuntime) {
  std::lock_guard<std::mutex> lock(sGrayAnchorBuffersLock);
  for (GrayAnchorBuffer* buffer : sGrayAnchorBuffers) {
    if (buffer->runtime.load(std::memory_order_acquire) == aRuntime->id) {
      std::vector<Anchor*>().swap(buffer->anchors);
      buffer->runtime.store(0, std::memory_order_release);
    }
  }
}

void RegisterAnchor(JSRuntime* aRuntime, Anchor* aAnchor) {
  MOZ_RELEASE_ASSERT(aRuntime->anchors.size() < Anchor::kNoIndex);
  aAnchor->SetIndex(uint32_t(aRuntime->anchors.size()));
  aRuntime->anchors.push_back(aAnchor);
}

void UnregisterAnchor(JSRuntime* aRuntime, Anchor* aAnchor) {
  uint32_t index = aAnchor->Index();
  if (!aRuntime || index == Anchor::kNoIndex) {
    return;
  }
  Anchor* last = aRuntime->anchors.back();
  aRuntime->anchors[index] = last;
  last->SetIndex(index);
  aRuntime->anchors.pop_back();
  aAnchor->SetIndex(Anchor::kNoIndex);
}

namespace {

void FinalizeCompactCell(JSRuntime* aRuntime, Anchor* aAnchor) {
  ObjectCell* cell = aAnchor->Cell();
  gFinalizingAnchor = aAnchor;
  RunClassFinalizer(aRuntime, cell);
  gFinalizingAnchor = nullptr;
  aAnchor->SetCell(nullptr);
  aAnchor->SetReflectorShape(nullptr);
  if (aRuntime) {
    cell->words[0] = reinterpret_cast<uintptr_t>(aRuntime->compactDead) |
                     kCompactDeadBit |
                     (aAnchor->WrapperKey() ? kCompactWrapperKeyBit : 0);
    aRuntime->compactDead = cell;
  }
}

}

void FinalizeCelllessAnchor(JSRuntime* aRuntime, Anchor* aAnchor) {
  if (aAnchor->ClassFinalized()) {
    return;
  }
  aAnchor->SetClassFinalized();
  Shape* shape = aAnchor->ReflectorShape();
  aAnchor->SetReflectorShape(nullptr);
  if (!shape) {
    return;
  }
  const JSClass* clasp = shape->base.clasp;
  if (clasp && clasp->hasFinalize()) {
    ObjectCell tmp{};
    tmp.shape = shape;
    tmp.words[0] = reinterpret_cast<uintptr_t>(aAnchor->Slots());
    gFinalizingAnchor = aAnchor;
    gFinalizingTempCell = &tmp;
    clasp->doFinalize(reinterpret_cast<JS::GCContext*>(aRuntime),
                      tmp.asObject());
    gFinalizingTempCell = nullptr;
    gFinalizingAnchor = nullptr;
  }
  if (shape->base.realm && shape->base.realm->liveCells > 0) {
    shape->base.realm->liveCells--;
  }
}

ObjectCell* EnsureAnchorCell(Anchor* aAnchor, const char* aReason) {
  if (!aAnchor) {
    return nullptr;
  }
  if (ObjectCell* cell = aAnchor->Cell()) {
    NoteCellDemandOf(cell, aReason);
    return cell;
  }
  Shape* shape = aAnchor->ReflectorShape();
  if (!shape || !shape->anchorSlots) {
    return nullptr;
  }
  ObjectCell* cell = AllocCompactCell(shape->cellBytes);
  cell->shape = shape;
  cell->words[0] = reinterpret_cast<uintptr_t>(aAnchor->Slots());
  // Cellless Anchor already accounted for shape->base.realm->liveCells on creation;
  // ownership of that count transfers to the materialized ObjectCell.
  aAnchor->SetCell(cell);
  if (aAnchor->IsGray()) {
    gc::SetColorBit(reinterpret_cast<js::gc::Cell*>(cell),
                    js::gc::ColorBit::BlackBit, false);
    gc::SetColorBit(reinterpret_cast<js::gc::Cell*>(cell),
                    js::gc::ColorBit::GrayOrBlackBit, true);
    gc::NoteMaterializedGrayCell(Runtime(), cell->asObject());
  }
  if (gDirectPathStats) {
    DirectCountPath("dom-objectcell-materialized");
  }
  NoteCellDemandOf(cell, aReason);
  return cell;
}

void AnchorExposeToActiveJS(JSContext* aCx, Anchor* aAnchor) {
  if (!aAnchor || aAnchor->Wrapper().IsEmpty()) {
    return;
  }
  if (aAnchor->IsGray()) {
    aAnchor->SetGray(false);
    if (ObjectCell* cell = aAnchor->Cell()) {
      JS::UnmarkGrayGCThingRecursively(JS::GCCellPtr(cell->asObject()));
    }
  }
  if (!aCx) {
    return;
  }
  gc::GcState* state = gc::MaybeStateOf(aCx->runtime);
  if (!state) {
    return;
  }
  if (state->grayPending && aAnchor->MarkExposedWhileGrayPending()) {
    state->exposedAnchorsWhileGrayPending.push_back(aAnchor);
  }
  if (state->v8Marking) {
    if (aCx->runtime->inGC) {
      gBarrierMarksInGC[0]++;
    }
    v8::MarkTracedDuringMarking(aCx->isolate, aAnchor->Wrapper());
  }
}

void Anchor::PreFinalize() {
  auto forgetDemand = mozilla::MakeScopeExit([this] {
    if (gDirectPathStats) {
      ForgetCellDemandReasons(this);
    }
  });
  JSRuntime* rt = Runtime();
  UnregisterAnchor(rt, this);
  if (!mCell) {
    if (mShape) {
      FinalizeCelllessAnchor(rt, this);
    }
    return;
  }
  if (IsCompactCell(mCell)) {
    FinalizeCompactCell(rt, this);
    return;
  }
  if (mCell->tail().anchor == this) {
    mCell->tail().anchor = nullptr;
    if (rt) {
      rt->deadAnchored.push_back(mCell);
    }
  }
}

Anchor::~Anchor() {
  auto forgetDemand = mozilla::MakeScopeExit([this] {
    if (gDirectPathStats) {
      ForgetCellDemandReasons(this);
    }
  });
  ObjectCell* cell = mCell;
  JSRuntime* rt = Runtime();
  UnregisterAnchor(rt, this);
  if (!cell) {
    if (mShape) {
      FinalizeCelllessAnchor(rt, this);
    }
    return;
  }
  if (IsCompactCell(cell)) {
    FinalizeCompactCell(rt, this);
    return;
  }
  if (rt && rt->inGC) {
    if (cell->tail().anchor == this) {
      cell->tail().anchor = nullptr;
      rt->deadAnchored.push_back(cell);
    }
    return;
  }
  FinalizeAnchoredCell(rt, cell);
}

class GrayWrapperSlotTracer final : public JS::CallbackTracer {
 public:
  GrayWrapperSlotTracer(JSRuntime* aRuntime, v8::GrayWrapperMarker& aMarker)
      : JS::CallbackTracer(aRuntime, JS::TracerKind::Callback,
                           JS::WeakMapTraceAction::TraceKeysAndValues),
        mMarker(aMarker) {}

  bool onChild(JS::GCCellPtr aThing, const char* aName) override {
    CellRef ref = RefOf(aThing.asCell(), aThing.kind());
    ref.MarkManaged(2);
    ref.Mark(mMarker);
    return true;
  }

 private:
  v8::GrayWrapperMarker& mMarker;
};

void TraceCellSlots(ObjectCell* aCell, JSTracer* aTracer) {
  ObjectCell* cell = aCell;
  JSTracer& tracer = *aTracer;
  Shape* shape = cell->shape;
  if (!shape || shape->isProxy) {
    return;
  }
  JS::Value* slots = cell->slots();
  for (size_t i = 0; i < shape->reservedSlots; i++) {
    JS::Value& slot = slots[i];
    if (slot.isGCThing()) {
      JS::TraceEdge(&tracer, reinterpret_cast<JS::Heap<JS::Value>*>(&slot),
                    "slot");
    }
  }
}

void TraceCellHooks(ObjectCell* aCell, JSTracer* aTracer) {
  Shape* shape = aCell->shape;
  if (!shape) {
    return;
  }
  const JSClass* clasp = shape->base.clasp;
  if (clasp && clasp->hasTrace()) {
    clasp->doTrace(aTracer, aCell->asObject());
  }
}

void TraceAnchoredCell(ObjectCell* aCell, JSTracer* aTracer) {
  TraceCellSlots(aCell, aTracer);
  TraceCellHooks(aCell, aTracer);
}

void Anchor::Trace(cppgc::Visitor* aVisitor) const {
  static_cast<v8::JSVisitor*>(aVisitor)->Trace(mWrapper);
}

void Anchor::TraceGray(JSRuntime* aRuntime,
                       v8::GrayWrapperMarker& aMarker) const {
  RecordGrayAnchor(aRuntime, const_cast<Anchor*>(this));
  GrayWrapperSlotTracer tracer(aRuntime, aMarker);
  if (mCell) {
    TraceAnchoredCell(mCell, &tracer);
  } else if (mShape && !mShape->isProxy) {
    JS::Value* slots = Slots();
    for (size_t i = 0; i < mShape->reservedSlots; i++) {
      if (slots[i].isGCThing()) {
        JS::TraceEdge(&tracer, reinterpret_cast<JS::Heap<JS::Value>*>(&slots[i]),
                      "slot");
      }
    }
    const JSClass* clasp = mShape->base.clasp;
    if (clasp && clasp->hasTrace()) {
      ObjectCell tmp{};
      tmp.shape = mShape;
      tmp.words[0] = reinterpret_cast<uintptr_t>(slots);
      clasp->doTrace(&tracer, tmp.asObject());
    }
  }
  aMarker.Mark(mWrapper);
}

void Anchor::SetWrapper(v8::Isolate* aIsolate,
                        v8::Local<v8::Object> aWrapper) {
  mWrapper.Reset(aIsolate, aWrapper);
}

void* ReflectorAnchorOf(JSObject* aCell) {
  ObjectCell* cell = ObjectCell::from(aCell);
  if (!gc::IsVgeCell(cell) || !cell->shape || !IsCompactCell(cell) ||
      CompactCellDead(cell)) {
    return nullptr;
  }
  return CompactAnchor(cell);
}

JSObject* AnchorReflectorCell(void* aAnchor) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (ObjectCell* cell = anchor->Cell()) {
    NoteCellDemandOf(cell, "cell-demand-maybe-dead");
    return cell->asObject();
  }
  if (!anchor->ReflectorShape()) {
    return nullptr;
  }
  ObjectCell* cell = EnsureAnchorCell(anchor, "cell-demand-maybe-dead");
  return cell ? cell->asObject() : nullptr;
}

JSObject* AnchorMaterializeCell(void* aAnchor, const char* aReason) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (ObjectCell* cell = anchor->Cell()) {
    NoteCellDemandOf(cell, aReason);
    return cell->asObject();
  }
  if (!anchor->ReflectorShape()) {
    return nullptr;
  }
  ObjectCell* cell = EnsureAnchorCell(anchor, aReason);
  return cell ? cell->asObject() : nullptr;
}

bool AnchorIsKnownLive(void* aAnchor) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  return anchor && !anchor->Wrapper().IsEmpty() && !anchor->IsGray();
}

void AnchorMarkLive(void* aAnchor) {
  AnchorExposeToActiveJS(CurrentContext(), static_cast<Anchor*>(aAnchor));
}

bool AnchorMatchesObject(void* aAnchor, JSObject* aObject) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (!anchor || !aObject) {
    return false;
  }
  if (anchor == gFinalizingAnchor && gFinalizingTempCell &&
      aObject == gFinalizingTempCell->asObject()) {
    return true;
  }
  ObjectCell* cell = anchor->Cell();
  return cell && cell->asObject() == aObject;
}

JS::Zone* AnchorPreserveZone(void* aAnchor) {
  JSContext* cx = CurrentContext();
  AnchorExposeToActiveJS(cx, static_cast<Anchor*>(aAnchor));
  return cx->runtime->zone;
}

bool AnchorSlotIsUndefined(void* aAnchor, size_t aSlot) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (!anchor) {
    return false;
  }
  Shape* shape = anchor->ReflectorShape();
  if (!shape || shape->isProxy || aSlot >= shape->reservedSlots) {
    return false;
  }
  return anchor->Slots()[aSlot].isUndefined();
}

JSObject* AnchorGlobal(void* aAnchor) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (!anchor || anchor->Wrapper().IsEmpty()) {
    return nullptr;
  }
  Shape* shape = anchor->ReflectorShape();
  if (!shape) {
    ObjectCell* cell = anchor->Cell();
    shape = cell ? cell->shape : nullptr;
  }
  if (!shape || !shape->base.realm) {
    return nullptr;
  }
  JSObject* global = shape->base.realm->global;
  if (global && (JS::ObjectIsMarkedGray(global) ||
                 CurrentContext()->zone()->needsMarkingBarrier())) {
    JS::ExposeObjectToActiveJS(global);
  }
  return global;
}

bool IsV8WrapTarget(const void* aCache) {
  return gV8WrapRequest && gV8WrapRequest->target == aCache;
}

bool FinishExistingV8Wrap(JSContext* aCx, void* aAnchor) {
  V8WrapRequest* req = gV8WrapRequest;
  if (!req || !aAnchor) {
    return false;
  }
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  Shape* shape = anchor->ReflectorShape();
  if (!shape || anchor->Wrapper().IsEmpty()) {
    return false;
  }
  AnchorExposeToActiveJS(aCx, anchor);
  *req->out = anchor->Wrapper().Get(aCx->isolate);
  *req->realm = shape->base.realm;
  return true;
}

void TraceAnchorEdge(JSTracer* aTracer, void* aAnchor, const char* aName) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (gActiveGrayRootMarker) {
    if (!anchor->Wrapper().IsEmpty()) {
      gActiveGrayRootMarker->Mark(anchor->Wrapper());
    }
    return;
  }
  if (gActiveRootMarkerRuntime) {
    if (!anchor->RootedThisGC() && !anchor->Wrapper().IsEmpty()) {
      anchor->SetRootedThisGC(true);
      gActiveRootMarkerRuntime->rootedAnchors.emplace_back(anchor);
    }
    return;
  }
  ObjectCell* cellPtr = anchor->Cell();
  if (!cellPtr) {
    if (!anchor->ReflectorShape()) {
      return;
    }
    cellPtr = EnsureAnchorCell(anchor, "cell-demand-trace-outside-gc");
  } else if (gDirectPathStats) {
    gc::GcState* state = gc::MaybeStateOf(aTracer->runtime());
    NoteCellDemandOf(cellPtr, state && state->inV8Gc
                                  ? "cell-demand-trace-in-gc"
                                  : "cell-demand-trace-outside-gc");
  }
  JSObject* cell = cellPtr ? cellPtr->asObject() : nullptr;
  if (cell) {
    js::UnsafeTraceManuallyBarrieredEdge(aTracer, &cell, aName);
  }
}

JSRuntime* Runtime() {
  JSContext* cx = tlsContext.get();
  return cx ? cx->runtime : nullptr;
}

JSContext* CurrentContext() { return tlsContext.get(); }

AutoV8::AutoV8(JSContext* aCx)
    : mCx(aCx), mIsolate(aCx->isolate), mScope(aCx->isolate) {
  mContext = aCx->v8Context();
  if (!mContext.IsEmpty()) {
    mContextScope.emplace(mContext);
  }
}

AutoV8::~AutoV8() = default;

bool AutoV8::Check(const v8::TryCatch& aTry) {
  if (!aTry.HasCaught()) {
    return true;
  }
  if (aTry.HasTerminated()) {
    return false;
  }
  mCx->setPending(aTry.Exception());
  return false;
}

}

using namespace vge::jsapi;

JSRuntime::JSRuntime() = default;

JSContext::JSContext(JSRuntime* aRuntime)
    : JS::RootingContext(nullptr),
      runtime(aRuntime),
      isolate(aRuntime->isolate) {}

void JSContext::enterRealm(JS::Realm* aRealm) {
  bool entered = false;
  if (aRealm) {
    aRealm->enterDepth++;
    if (!aRealm->context.IsEmpty()) {
      v8::HandleScope scope(isolate);
      v8::Local<v8::Context> ctx = aRealm->context.Get(isolate);
      if (isolate->GetEnteredOrMicrotaskContext() != ctx) {
        ctx->Enter();
        entered = true;
      }
    }
  }
  realmStack.push_back(realm_);
  realmEnteredStack.push_back(entered);
  realm_ = aRealm;
  zone_ = aRealm ? runtime->zone : zone_;
}

void JSContext::leaveRealm(JS::Realm* aOld) {
  bool entered = false;
  if (!realmEnteredStack.empty()) {
    entered = realmEnteredStack.back();
    realmEnteredStack.pop_back();
  }
  if (realm_) {
    MOZ_ASSERT(realm_->enterDepth > 0);
    realm_->enterDepth--;
    if (entered && !realm_->context.IsEmpty()) {
      v8::HandleScope scope(isolate);
      realm_->context.Get(isolate)->Exit();
    }
  }
  realm_ = aOld;
  if (!realmStack.empty()) {
    realmStack.pop_back();
  }
}

v8::Local<v8::Context> JSContext::v8Context() {
  if (realm_ && !realm_->context.IsEmpty()) {
    return realm_->context.Get(isolate);
  }
  return isolate->GetCurrentContext();
}

void JSContext::setPending(v8::Local<v8::Value> aException) {
  pendingException = ValueFromV8(this, aException);
  exceptionPending = true;
}

JS::RootingContext::RootingContext(js::Nursery* aNursery)
    : nursery_(aNursery), zone_(nullptr), realm_(nullptr) {
  for (auto& head : stackRoots_) {
    head = nullptr;
  }
  for (auto& head : autoGCRooters_) {
    head = nullptr;
  }
  for (auto& limit : nativeStackLimit) {
    limit = JS::NativeStackLimitMin;
  }
}

js::GeckoProfilerThread::GeckoProfilerThread()
    : profilingStack_(nullptr), profilingStackIfEnabled_(nullptr) {}

namespace vge::jsapi {

bool InitGeckoSharedICU() {
  static std::once_flag sOnce;
  static bool sLoaded = false;
  std::call_once(sOnce, []() {
    HMODULE thisModule = nullptr;
    wchar_t modulePath[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&InitGeckoSharedICU),
                            &thisModule) ||
        !GetModuleFileNameW(thisModule, modulePath, MAX_PATH)) {
      return;
    }
    std::wstring path(modulePath);
    size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
      return;
    }
    path.resize(slash + 1);
    path += L"icudtl.dat";

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      return;
    }
    HANDLE mapping =
        CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping) {
      return;
    }
    // Keep read-only view mapped for process lifetime; OS shares clean pages.
    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    if (!view) {
      return;
    }
    UErrorCode status = U_ZERO_ERROR;
    udata_setCommonData(view, &status);
    sLoaded = U_SUCCESS(status);
  });
  return sLoaded;
}

std::atomic<void*> gSharedV8SectionHandle{nullptr};
bool gImportedSharedV8Section = false;

void TryImportSharedV8SectionFromEnv() {
  const char* noShare = getenv("VGE_NO_SHARED_V8");
  if (noShare && *noShare && strcmp(noShare, "0") != 0) {
    return;
  }
  const char* text = getenv("VGE_SHARED_V8_HANDLE");
  if (!text || !*text) {
    return;
  }
  uintptr_t raw = static_cast<uintptr_t>(strtoull(text, nullptr, 16));
  if (!raw) {
    return;
  }
  v8::StartupData importedBlob = {nullptr, 0};
  if (v8::vge::ImportSharedReadOnlySnapshotSection(reinterpret_cast<void*>(raw),
                                                   &importedBlob)) {
    gImportedSharedV8Section = true;
    gSharedV8SectionHandle.store(reinterpret_cast<void*>(raw),
                                 std::memory_order_release);
    MarkCustomSnapshotImported(importedBlob);
  }
}

}

extern "C" MOZ_EXPORT void* VgeJs_GetSharedV8SectionHandle() {
  return vge::jsapi::gSharedV8SectionHandle.load(std::memory_order_acquire);
}

const char* JS::detail::InitWithFailureDiagnostic(
    bool aIsDebugBuild, JS::detail::FrontendOnly aFrontendOnly) {
  if (aFrontendOnly == JS::detail::FrontendOnly::Yes) {
    libraryInitState = InitState::Running;
    return nullptr;
  }
  if (!tlsContext.init()) {
    return "vge jsapi: thread-local context";
  }
  vge::jsapi::InitGeckoSharedICU();
  const auto envFlagEnabled = [](const char* aName) {
    const char* v = getenv(aName);
    return v && *v && strcmp(v, "0") != 0;
  };
  const bool isShell = envFlagEnabled("VGE_SHELL");
  const bool benchHeap = envFlagEnabled("VGE_BENCH_HEAP");
  if (isShell) {
    static const char kShellFlags[] =
        "--no-cppheap-concurrent-marking "
        "--retain-maps-for-n-gc=0 --optimize-for-size "
        "--flush-baseline-code --bytecode-old-time=30";
    v8::V8::SetFlagsFromString(kShellFlags, sizeof(kShellFlags) - 1);
  } else if (benchHeap) {
    static const char kBenchFlags[] =
        "--no-cppheap-concurrent-marking "
        "--flush-baseline-code "
        "--bytecode-old-time=30 --initial-old-space-size=768 "
        "--heap-growing-percent=500 --turbolev "
        "--turbolev-escape-analysis --homomorphic-ic "
        "--homomorphic-ic-count=16";
    v8::V8::SetFlagsFromString(kBenchFlags, sizeof(kBenchFlags) - 1);
  } else {
    static const char kDesktopFlags[] =
        "--no-cppheap-concurrent-marking "
        "--flush-baseline-code "
        "--bytecode-old-time=30 --initial-old-space-size=768 "
        "--heap-growing-percent=500 --turbolev "
        "--turbolev-escape-analysis --homomorphic-ic "
        "--homomorphic-ic-count=16";
    v8::V8::SetFlagsFromString(kDesktopFlags, sizeof(kDesktopFlags) - 1);
  }
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
  if (const char* extraFlags = getenv("VGE_V8_FLAGS")) {
    v8::V8::SetFlagsFromString(extraFlags);
  }
#endif
  sPlatform = NewEventLoopPlatform();
  HMODULE thisModule = nullptr;
  char modulePath[MAX_PATH];
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCSTR>(&JS_NewContext),
                          &thisModule) ||
      !GetModuleFileNameA(thisModule, modulePath, MAX_PATH) ||
      !v8::V8::InitializeICUDefaultLocation(modulePath)) {
    return "vge jsapi: icudtl.dat was not found next to the engine module";
  }
  v8::V8::InitializePlatform(sPlatform.get());
  cppgc::InitializeProcess(sPlatform->GetPageAllocator());
  vge::jsapi::TryImportSharedV8SectionFromEnv();
  if (!v8::V8::Initialize()) {
    return "vge jsapi: v8::V8::Initialize failed";
  }
#if defined(V8_ENABLE_SANDBOX)
  if (v8::VirtualAddressSpace* space = v8::V8::GetSandboxAddressSpace()) {
    v8::V8::SetInSandboxAllocator(
        std::make_shared<VgeInSandboxAllocator>(space));
  }
#endif
  libraryInitState = InitState::Running;
  return nullptr;
}

void JS_ShutDown() {
  if (!sPlatform) {
    JS::detail::libraryInitState = JS::detail::InitState::ShutDown;
    return;
  }
  DisposeHelperIsolates();
  v8::V8::Dispose();
  v8::V8::DisposePlatform();
  cppgc::ShutdownProcess();
  sPlatform.reset();
  JS::detail::libraryInitState = JS::detail::InitState::ShutDown;
}

JSContext* JS_NewContext(uint32_t aMaxBytes, JSRuntime* aParentRuntime) {
  static std::atomic<uint64_t> sNextRuntimeId{1};
  JSRuntime* rt = new JSRuntime();
  rt->id = sNextRuntimeId++;
  v8::Isolate::CreateParams params;
  static std::shared_ptr<v8::ArrayBuffer::Allocator> sSharedAbAllocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  rt->arrayBufferAllocator = nullptr;
  params.array_buffer_allocator_shared = sSharedAbAllocator;
  MEMORYSTATUSEX memoryStatus = {sizeof(memoryStatus)};
  if (GlobalMemoryStatusEx(&memoryStatus)) {
    params.constraints.ConfigureDefaults(memoryStatus.ullTotalPhys, 0);
  }
  const auto envFlagEnabled = [](const char* aName) {
    const char* v = getenv(aName);
    return v && *v && strcmp(v, "0") != 0;
  };
  if (!envFlagEnabled("VGE_SHELL") && !aParentRuntime) {
    if (envFlagEnabled("VGE_BENCH_HEAP")) {
      params.constraints.set_initial_young_generation_size_in_bytes(
          128ULL * 1024 * 1024);
      params.constraints.set_max_young_generation_size_in_bytes(
          256ULL * 1024 * 1024);
      params.constraints.set_initial_old_generation_size_in_bytes(
          768ULL * 1024 * 1024);
    } else {
      params.constraints.set_initial_young_generation_size_in_bytes(
          64ULL * 1024 * 1024);
      params.constraints.set_max_young_generation_size_in_bytes(
          128ULL * 1024 * 1024);
    }
    rt->anchors.reserve(32768);
  }
  rt->cppHeap =
      v8::CppHeap::Create(sPlatform.get(), v8::CppHeapCreateParams({}))
          .release();
  params.cpp_heap = rt->cppHeap;
  const bool useCustomSnapshot =
      !envFlagEnabled("VGE_SHELL") && !aParentRuntime &&
      !envFlagEnabled("VGE_NO_CUSTOM_SNAPSHOT") &&
      vge::jsapi::EnsurePrebakedCustomSnapshot(nullptr);
  const v8::StartupData* activeBlobPtr =
      useCustomSnapshot ? vge::jsapi::GetActiveCustomSnapshotBlob() : nullptr;
  if (activeBlobPtr) {
    params.snapshot_blob = activeBlobPtr;
    params.external_references =
        vge::jsapi::GetPrebakedSnapshotExternalReferences();
  }
  rt->isolate = v8::Isolate::Allocate();
  AttachIsolateToCurrentThread(sPlatform.get(), rt->isolate);
  v8::Isolate::Initialize(rt->isolate, params);
  if (!aParentRuntime && !envFlagEnabled("VGE_NO_SHARED_V8") &&
      !vge::jsapi::gImportedSharedV8Section &&
      !vge::jsapi::gSharedV8SectionHandle.load(std::memory_order_acquire)) {
    if (void* exported = v8::vge::CreateSharedReadOnlySnapshotSection(
            rt->isolate, activeBlobPtr)) {
      vge::jsapi::gSharedV8SectionHandle.store(exported,
                                               std::memory_order_release);
    }
  }
  {
    std::lock_guard<std::mutex> lock(gLiveRuntimesLock);
    gLiveRuntimes[rt->id] = LiveRuntimeEntry{rt->isolate, 0, false};
    if (!aParentRuntime && gPrimaryRuntimeId == 0) {
      gPrimaryRuntimeId = rt->id;
    }
  }
  v8::SetResetHandleRecording(rt->isolate, kCellHandleClassId);
  rt->isolate->Enter();
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
  if (!aParentRuntime && getenv("VGE_DUMP_BUILTINS_PGO")) {
    static v8::Isolate* sDumpIsolate = nullptr;
    sDumpIsolate = rt->isolate;
    std::atexit([]() {
      if (sDumpIsolate) {
        sDumpIsolate->Exit();
        sDumpIsolate->Dispose();
        sDumpIsolate = nullptr;
      }
    });
  }
#endif
  static bool sCodeRegionRegistered = false;
  if (!sCodeRegionRegistered) {
    void* codeStart = nullptr;
    size_t codeSize = 0;
    rt->isolate->GetCodeRange(&codeStart, &codeSize);
    if (codeStart && codeSize) {
      sCodeRegionRegistered = true;
      RegisterJitCodeRegion(static_cast<uint8_t*>(codeStart), codeSize);
    }
  }
  rt->zone = new JS::Zone(rt);
  JSContext* cx = new JSContext(rt);
  rt->mainContext = cx;
  tlsContext.set(cx);
  ::new (cx->taskScope) v8::HandleScope(rt->isolate);
  {
    v8::HandleScope scope(rt->isolate);
    rt->cellKey.Reset(rt->isolate,
                      v8::Private::New(rt->isolate,
                                       v8::String::NewFromUtf8Literal(
                                           rt->isolate, "vge.jsapi.cell")));
    rt->slotsKey.Reset(rt->isolate,
                       v8::Private::New(rt->isolate,
                                        v8::String::NewFromUtf8Literal(
                                            rt->isolate, "vge.jsapi.slots")));
    rt->expandoKey.Reset(rt->isolate,
                         v8::Private::New(rt->isolate,
                                          v8::String::NewFromUtf8Literal(
                                              rt->isolate, "vge.jsapi.expando")));
  }
  rt->isolate->AddGCPrologueCallback(GCPrologue, rt);
  rt->isolate->AddGCEpilogueCallback(GCEpilogue, rt);
  return cx;
}

static_assert(sizeof(v8::Global<v8::Object>) == sizeof(void*));

namespace {

void UnlinkPromotedDirectHandle(JSRuntime* aRuntime,
                                vge::jsapi::DirectHandle& aHandle) {
  using vge::jsapi::DirectHandle;
  if (!aRuntime || aHandle.mRuntime != aRuntime ||
      !(aHandle.mFlags & DirectHandle::kFlagPromoted)) {
    return;
  }
  if (aHandle.mPrev) {
    aHandle.mPrev->mNext = aHandle.mNext;
  } else if (aRuntime->promotedDirectHead == &aHandle) {
    aRuntime->promotedDirectHead = aHandle.mNext;
  }
  if (aHandle.mNext) {
    aHandle.mNext->mPrev = aHandle.mPrev;
  }
  aHandle.mPrev = nullptr;
  aHandle.mNext = nullptr;
  if (aRuntime->promotedDirectCount > 0) {
    aRuntime->promotedDirectCount--;
  }
  if (aHandle.mYoungIdx != DirectHandle::kNoIndex &&
      aHandle.mYoungIdx < aRuntime->youngDirectHandles.size() &&
      aRuntime->youngDirectHandles[aHandle.mYoungIdx] == &aHandle) {
    uint32_t idx = aHandle.mYoungIdx;
    DirectHandle* last = aRuntime->youngDirectHandles.back();
    aRuntime->youngDirectHandles[idx] = last;
    last->mYoungIdx = idx;
    aRuntime->youngDirectHandles.pop_back();
  }
  aHandle.mYoungIdx = DirectHandle::kNoIndex;
  if (aHandle.mStrongIdx != DirectHandle::kNoIndex &&
      aHandle.mStrongIdx < aRuntime->strongDirectHandles.size() &&
      aRuntime->strongDirectHandles[aHandle.mStrongIdx] == &aHandle) {
    uint32_t idx = aHandle.mStrongIdx;
    DirectHandle* last = aRuntime->strongDirectHandles.back();
    aRuntime->strongDirectHandles[idx] = last;
    last->mStrongIdx = idx;
    aRuntime->strongDirectHandles.pop_back();
  }
  aHandle.mStrongIdx = DirectHandle::kNoIndex;
  if (vge::jsapi::gc::GcState* state = vge::jsapi::gc::MaybeStateOf(aRuntime)) {
    if (aHandle.mGrayIdx != DirectHandle::kNoIndex &&
        aHandle.mGrayIdx < state->grayDirectHandles.size() &&
        state->grayDirectHandles[aHandle.mGrayIdx] == &aHandle) {
      uint32_t idx = aHandle.mGrayIdx;
      const DirectHandle* last = state->grayDirectHandles.back();
      state->grayDirectHandles[idx] = last;
      last->mGrayIdx = idx;
      state->grayDirectHandles.pop_back();
    }
    aHandle.mGrayIdx = DirectHandle::kNoIndex;
    if (state->grayPending) {
      state->destroyedDirectHandlesWhileGrayPending.push_back(&aHandle);
    }
    state->lazyGraph.directHandleToNode.erase(&aHandle);
  }
  aHandle.mRuntime = nullptr;
  aHandle.mFlags = 0;
}

}

void vge::jsapi::WeakDirectHandleReset(
    const v8::WeakCallbackInfo<vge::jsapi::DirectHandle>& aData) {
  vge::jsapi::DirectHandle* handle = aData.GetParameter();
  if (!handle) {
    return;
  }
  JSRuntime* rt = handle->mRuntime ? handle->mRuntime : vge::jsapi::Runtime();
  reinterpret_cast<v8::Global<v8::Object>*>(&handle->mSlot)->Reset();
  handle->mSlot = nullptr;
  handle->mIsLocal = false;
  UnlinkPromotedDirectHandle(rt, *handle);
}

namespace {

void RegisterPromotedDirectHandle(JSRuntime* aRuntime,
                                  vge::jsapi::DirectHandle& aHandle,
                                  v8::Local<v8::Object> aObject) {
  using vge::jsapi::DirectHandle;
  if (aHandle.mFlags & DirectHandle::kFlagPromoted) {
    UnlinkPromotedDirectHandle(aHandle.mRuntime, aHandle);
  }
  aHandle.mSlot = nullptr;
  aHandle.mRuntime = aRuntime;
  aHandle.mIsLocal = false;
  aHandle.mFlags = DirectHandle::kFlagPromoted;
  aHandle.mYoungIdx = DirectHandle::kNoIndex;
  aHandle.mStrongIdx = DirectHandle::kNoIndex;
  aHandle.mGrayIdx = DirectHandle::kNoIndex;
  aHandle.mPrev = nullptr;
  aHandle.mNext = aRuntime->promotedDirectHead;
  if (aRuntime->promotedDirectHead) {
    aRuntime->promotedDirectHead->mPrev = &aHandle;
  }
  aRuntime->promotedDirectHead = &aHandle;
  aRuntime->promotedDirectCount++;
  auto* global =
      new (&aHandle.mSlot) v8::Global<v8::Object>(aRuntime->isolate, aObject);
  global->SetWeak(&aHandle, vge::jsapi::WeakDirectHandleReset,
                  v8::WeakCallbackType::kParameter);
  const auto& asVal = *reinterpret_cast<const v8::Global<v8::Value>*>(global);
  if (v8::IsGlobalInYoungGeneration(asVal)) {
    aHandle.mFlags |= DirectHandle::kFlagYoung;
    aHandle.mYoungIdx = uint32_t(aRuntime->youngDirectHandles.size());
    aRuntime->youngDirectHandles.push_back(&aHandle);
  }
  if (vge::jsapi::gc::GcState* state = vge::jsapi::gc::MaybeStateOf(aRuntime);
      state && state->v8Marking) {
    v8::MarkGlobalDuringMarking(aRuntime->isolate, asVal);
  }
}

}  // namespace

void vge::jsapi::DirectHandleSetObject(DirectHandle& aHandle,
                                       JSObject* aObject) {
  DirectHandleClear(aHandle);
  JSContext* cx = CurrentContext();
  if (!aObject || !cx) {
    return;
  }
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> object = ToV8(cx, aObject);
  if (object.IsEmpty()) {
    return;
  }
  RegisterPromotedDirectHandle(cx->runtime, aHandle, object);
}

void vge::jsapi::DirectHandlePromote(DirectHandle& aHandle) {
  if (!aHandle || !aHandle.mIsLocal) {
    return;
  }
  JSContext* cx = CurrentContext();
  v8::Local<v8::Object> object = DirectHandleObject(cx->isolate, aHandle);
  RegisterPromotedDirectHandle(cx->runtime, aHandle, object);
}

void vge::jsapi::DirectHandleCopy(DirectHandle& aTarget,
                                  const DirectHandle& aSource) {
  DirectHandleClear(aTarget);
  if (!aSource) {
    return;
  }
  JSContext* cx = CurrentContext();
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> object = DirectHandleObject(cx->isolate, aSource);
  if (object.IsEmpty()) {
    return;
  }
  RegisterPromotedDirectHandle(cx->runtime, aTarget, object);
}

JSObject* vge::jsapi::DirectRealmGlobal(JS::Realm* aRealm) {
  return aRealm ? aRealm->global : nullptr;
}

void* vge::jsapi::DirectRealmNativeGlobal(JS::Realm* aRealm) {
  return aRealm ? aRealm->nativeGlobal : nullptr;
}

void vge::jsapi::DirectSetRealmNativeGlobal(JS::Realm* aRealm,
                                            void* aNativeGlobal) {
  if (aRealm) {
    aRealm->nativeGlobal = aNativeGlobal;
  }
}

JS::Realm* vge::jsapi::DirectHandleRealm(const DirectHandle& aHandle) {
  JSContext* cx = CurrentContext();
  if (!aHandle || !cx) {
    return nullptr;
  }
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> object = DirectHandleObject(cx->isolate, aHandle);
  v8::Local<v8::Context> context;
  if (object.IsEmpty() ||
      !object->GetCreationContext(cx->isolate).ToLocal(&context)) {
    return nullptr;
  }
  return RealmOfV8Context(cx, context);
}

void vge::jsapi::DirectHandleClear(DirectHandle& aHandle) {
  if (aHandle.mIsLocal) {
    aHandle.mSlot = nullptr;
    aHandle.mIsLocal = false;
    return;
  }
  if (aHandle.mFlags & DirectHandle::kFlagPromoted) {
    UnlinkPromotedDirectHandle(aHandle.mRuntime, aHandle);
  }
  if (!aHandle.mSlot) {
    return;
  }
  reinterpret_cast<v8::Global<v8::Object>*>(&aHandle.mSlot)->Reset();
  aHandle.mSlot = nullptr;
}

bool vge::jsapi::DirectHandleEquals(const DirectHandle& aLeft,
                                    const DirectHandle& aRight) {
  if (aLeft.mSlot == aRight.mSlot && aLeft.mIsLocal == aRight.mIsLocal) {
    return true;
  }
  if (!aLeft || !aRight) {
    return false;
  }
  JSContext* cx = CurrentContext();
  if (!cx) {
    return false;
  }
  v8::HandleScope scope(cx->isolate);
  return DirectHandleObject(cx->isolate, aLeft) ==
         DirectHandleObject(cx->isolate, aRight);
}

JSObject* vge::jsapi::DirectHandleToObject(const DirectHandle& aHandle) {
  if (!aHandle) {
    return nullptr;
  }
  JSContext* cx = CurrentContext();
  if (!cx) {
    return nullptr;
  }
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> obj = DirectHandleObject(cx->isolate, aHandle);
  return obj.IsEmpty() ? nullptr : ObjectFromV8(cx, obj);
}

void vge::jsapi::DirectHandleTraceGC(const DirectHandle& aHandle,
                                     JSTracer* aTracer) {
  if (!aHandle || aHandle.mIsLocal) {
    return;
  }
  auto* global = const_cast<v8::Global<v8::Object>*>(
      reinterpret_cast<const v8::Global<v8::Object>*>(&aHandle.mSlot));
  if (global->IsEmpty()) {
    return;
  }
  if (gActiveGrayRootMarker) {
    gActiveGrayRootMarker->Mark(
        *reinterpret_cast<const v8::Global<v8::Value>*>(global));
    return;
  }
  if (gActiveRootMarkerRuntime) {
    if (global->IsWeak()) {
      global->ClearWeak();
      if (!(aHandle.mFlags & DirectHandle::kFlagRooted)) {
        aHandle.mFlags |= DirectHandle::kFlagRooted;
        aHandle.mStrongIdx =
            uint32_t(gActiveRootMarkerRuntime->strongDirectHandles.size());
        gActiveRootMarkerRuntime->strongDirectHandles.push_back(
            const_cast<DirectHandle*>(&aHandle));
      }
    }
    return;
  }
  if (JSObject* obj = DirectHandleToObject(aHandle)) {
    JS::TraceRoot(aTracer, &obj, "mDirectCallback");
  }
}

bool vge::jsapi::DirectHandleIsGray(const DirectHandle& aHandle) {
  if (!aHandle || aHandle.mIsLocal) {
    return false;
  }
  return (aHandle.mFlags & DirectHandle::kFlagGray) != 0;
}

void vge::jsapi::DirectHandleExpose(const DirectHandle& aHandle) {
  if (!aHandle || aHandle.mIsLocal) {
    return;
  }
  JSRuntime* rt = Runtime();
  gc::GcState* state = rt ? gc::MaybeStateOf(rt) : nullptr;
  if (!state) {
    aHandle.mFlags &= ~DirectHandle::kFlagGray;
    return;
  }
  if (aHandle.mGrayIdx != DirectHandle::kNoIndex &&
      aHandle.mGrayIdx < state->grayDirectHandles.size() &&
      state->grayDirectHandles[aHandle.mGrayIdx] == &aHandle) {
    uint32_t idx = aHandle.mGrayIdx;
    const DirectHandle* last = state->grayDirectHandles.back();
    state->grayDirectHandles[idx] = last;
    last->mGrayIdx = idx;
    state->grayDirectHandles.pop_back();
  }
  aHandle.mGrayIdx = DirectHandle::kNoIndex;
  const bool wasGray = (aHandle.mFlags & DirectHandle::kFlagGray) != 0;
  aHandle.mFlags &= ~DirectHandle::kFlagGray;
  if (state->grayPending) {
    aHandle.mFlags |= DirectHandle::kFlagExposedWhileGrayPending;
  } else if (wasGray) {
    gc::UnmarkGrayDirectHandle(rt, &aHandle);
  }
  if (state->v8Marking) {
    const auto* global =
        reinterpret_cast<const v8::Global<v8::Value>*>(&aHandle.mSlot);
    if (!global->IsEmpty()) {
      v8::MarkGlobalDuringMarking(rt->isolate, *global);
    }
  }
}

JSObject* vge::jsapi::DirectHandleNoteCC(const DirectHandle& aHandle) {
  JSObject* obj = DirectHandleToObject(aHandle);
  if (!obj) {
    return nullptr;
  }
  JSRuntime* rt = Runtime();
  gc::GcState* state = rt ? gc::MaybeStateOf(rt) : nullptr;
  if (state && (aHandle.mFlags & DirectHandle::kFlagGray)) {
    gc::SetColorBit(reinterpret_cast<js::gc::Cell*>(obj),
                    js::gc::ColorBit::BlackBit, false);
    gc::SetColorBit(reinterpret_cast<js::gc::Cell*>(obj),
                    js::gc::ColorBit::GrayOrBlackBit, true);
    gc::NoteMaterializedGrayCell(rt, obj);
    auto it = state->lazyGraph.directHandleToNode.find(&aHandle);
    if (it != state->lazyGraph.directHandleToNode.end()) {
      uint32_t node = it->second;
      if (node < state->lazyGraph.cellAt.size() &&
          !state->lazyGraph.cellAt[node]) {
        state->lazyGraph.cellAt[node] = JS::GCCellPtr(obj);
      }
      state->lazyGraph.cellToNode.emplace(
          reinterpret_cast<js::gc::Cell*>(obj), node);
    }
  }
  return obj;
}

bool vge::jsapi::DirectIncumbentIsCurrent(JSContext* aCx) {
  if (!aCx || !aCx->isolate) {
    return false;
  }
  v8::HandleScope scope(aCx->isolate);
  v8::Local<v8::Context> cur = aCx->isolate->GetCurrentContext();
  v8::Local<v8::Context> inc = aCx->isolate->GetIncumbentContext();
  return !cur.IsEmpty() && (inc.IsEmpty() || inc == cur);
}

bool vge::jsapi::DirectHasExpando(JSContext* aCx,
                                  v8::Local<v8::Object> aHolder) {
  if (aHolder->IsApiWrapper()) {
    if (Anchor* anchor =
            v8::Object::Unwrap<kAnchorTag, Anchor>(aCx->isolate, aHolder)) {
      if (ObjectCell* cell = anchor->Cell()) {
        if (cell->shape && cell->shape->isProxy &&
            (cell->shape->base.clasp->flags & JSCLASS_IS_DOMJSCLASS)) {
          const JS::Value& priv = cell->proxyData()->values()->privateSlot;
          if (priv.isUndefined()) {
            return false;
          }
          if (priv.isObject()) {
            return true;
          }
          if (!priv.isDouble()) {
            return false;
          }
          return static_cast<JS::ExpandoAndGeneration*>(priv.toPrivate())
              ->expando.isObject();
        }
      }
    }
  }
  return aHolder
      ->HasPrivate(aHolder->GetCreationContextChecked(aCx->isolate),
                   aCx->runtime->expandoKey.Get(aCx->isolate))
      .FromMaybe(false);
}

void vge::jsapi::NoteProxyExpando(JSObject* aProxy, JSObject* aExpando) {
  JSContext* cx = CurrentContext();
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> holder = OwnV8(cx, aProxy);
  if (holder.IsEmpty()) {
    return;
  }
  holder
      ->SetPrivate(holder->GetCreationContextChecked(cx->isolate),
                   cx->runtime->expandoKey.Get(cx->isolate), ToV8(cx, aExpando))
      .Check();
}

v8::Local<v8::Context> vge::jsapi::EnsureCompilerContext(JSContext* aCx) {
  v8::Local<v8::Context> current = aCx->v8Context();
  if (!current.IsEmpty()) {
    return current;
  }
  current = aCx->isolate->GetCurrentContext();
  if (!current.IsEmpty()) {
    return current;
  }
  if (aCx->runtime->compilerContext.IsEmpty()) {
    v8::Local<v8::Context> created = v8::Context::New(aCx->isolate);
    created->SetAlignedPointerInEmbedderData(
        kRealmEmbedderIndex, nullptr, kRealmEmbedderTag);
    aCx->runtime->compilerContext.Reset(aCx->isolate, created);
    return created;
  }
  return aCx->runtime->compilerContext.Get(aCx->isolate);
}

void JS_DestroyContext(JSContext* aCx) {
  JSRuntime* rt = aCx->runtime;
  JS::FinishIncrementalGC(aCx, JS::GCReason::DESTROY_RUNTIME);
  rt->graveyardDrainPosted = true;
  std::vector<Anchor*> anchors = rt->anchors;
  for (Anchor* anchor : anchors) {
    if (anchor->Cell()) {
      RunClassFinalizer(rt, anchor->Cell());
    } else if (anchor->ReflectorShape()) {
      FinalizeCelllessAnchor(rt, anchor);
    }
  }
  FinalizeDeadAnchoredCells(rt);
  DrainGraveyard();
  rt->isolate->RemoveGCPrologueCallback(GCPrologue, rt);
  rt->isolate->RemoveGCEpilogueCallback(GCEpilogue, rt);
  DrainDeferredObjectFrees(rt, SIZE_MAX);
  rt->cellKey.Reset();
  rt->slotsKey.Reset();
  rt->expandoKey.Reset();
  rt->privateKeys.clear();
  rt->pinDetachKey.Reset();
  rt->compilerContext.Reset();
  rt->directNames.clear();
  for (auto& entry : rt->staticAtomCache) {
    entry.atom = nullptr;
    entry.str.Reset();
  }
  while (DirectHandle* dh = rt->promotedDirectHead) {
    rt->promotedDirectHead = dh->mNext;
    if (dh->mSlot && !dh->mIsLocal) {
      reinterpret_cast<v8::Global<v8::Object>*>(&dh->mSlot)->Reset();
    }
    dh->mSlot = nullptr;
    dh->mRuntime = nullptr;
    dh->mPrev = nullptr;
    dh->mNext = nullptr;
    dh->mYoungIdx = DirectHandle::kNoIndex;
    dh->mStrongIdx = DirectHandle::kNoIndex;
    dh->mGrayIdx = DirectHandle::kNoIndex;
    dh->mIsLocal = false;
    dh->mFlags = 0;
  }
  rt->promotedDirectCount = 0;
  rt->youngDirectHandles.clear();
  rt->strongDirectHandles.clear();
  rt->youngTails.clear();
  std::vector<JS::Realm*> realms = rt->realms;
  for (JS::Realm* realm : realms) {
    DestroyRealm(rt, realm, true);
  }
  ForgetGraveyard(rt->id);
  {
    std::unique_lock<std::mutex> lock(gLiveRuntimesLock);
    if (gPrimaryRuntimeId == rt->id) {
      gPrimaryRuntimeId = 0;
    }
    auto it = gLiveRuntimes.find(rt->id);
    if (it != gLiveRuntimes.end()) {
      it->second.disposing = true;
      gLiveRuntimesCv.wait(lock, [&] { return it->second.backgroundUsers == 0; });
      gLiveRuntimes.erase(it);
    }
  }
  PurgeRuntimeStreams(rt->id);
  ForgetThreadScriptData();
  reinterpret_cast<v8::HandleScope*>(aCx->taskScope)->~HandleScope();
  DetachIsolate(sPlatform.get(), rt->isolate);
  rt->isolate->Exit();
  MOZ_RELEASE_ASSERT(!JS::IsIncrementalGCInProgress(rt),
                     "GC cycle still open when the isolate is disposed");
  rt->isolate->Dispose();
  delete rt->arrayBufferAllocator;
  rt->arrayBufferAllocator = nullptr;
  buffers::ForgetPromiseRuntime(rt);
  ForgetGrayAnchors(rt);
  rt->cppHeap = nullptr;
  ReleaseCellChunks(rt);
  tlsContext.set(nullptr);
  delete aCx;
}

void js::SetBlackGlobalCallback(JSContext* aCx, bool (*aCallback)(JSObject*)) {
  aCx->runtime->blackGlobalCallback = aCallback;
}

void js::ReleaseTaskHandles(JSContext* aCx) {
  if (aCx->isolate->InContext()) {
    return;
  }
  reinterpret_cast<v8::HandleScope*>(aCx->taskScope)->~HandleScope();
  ::new (aCx->taskScope) v8::HandleScope(aCx->isolate);
}

void* JS_GetContextPrivate(JSContext* aCx) { return aCx->data; }

void JS_SetContextPrivate(JSContext* aCx, void* aData) { aCx->data = aData; }

JSRuntime* JS_GetParentRuntime(JSContext* aCx) { return aCx->runtime; }

JSRuntime* JS_GetRuntime(JSContext* aCx) { return aCx->runtime; }

void JS_SetFutexCanWait(JSContext* aCx) {}

bool JS::InitSelfHostedCode(JSContext* aCx, JS::SelfHostedCache aCache,
                            JS::SelfHostedWriter aWriter) {
  return true;
}

void js::AssertHeapIsIdle() {}

JSAutoRealm::JSAutoRealm(JSContext* aCx, JSObject* aTarget)
    : cx_(aCx), oldRealm_(aCx->realm()) {
  aCx->enterRealm(JS::GetObjectRealmOrNull(aTarget));
}

JSAutoRealm::JSAutoRealm(JSContext* aCx, JSScript* aTarget)
    : cx_(aCx), oldRealm_(aCx->realm()) {
  aCx->enterRealm(RealmOfScript(aTarget));
}

JSAutoRealm::~JSAutoRealm() { cx_->leaveRealm(oldRealm_); }

JSAutoNullableRealm::JSAutoNullableRealm(JSContext* aCx,
                                         JSObject* aTargetOrNull)
    : cx_(aCx), oldRealm_(aCx->realm()) {
  aCx->enterRealm(aTargetOrNull ? JS::GetObjectRealmOrNull(aTargetOrNull)
                                : nullptr);
}

JSAutoNullableRealm::~JSAutoNullableRealm() { cx_->leaveRealm(oldRealm_); }

JS::Realm* JS::EnterRealm(JSContext* aCx, JSObject* aTarget) {
  JS::Realm* old = aCx->realm();
  aCx->enterRealm(JS::GetObjectRealmOrNull(aTarget));
  return old;
}

void JS::LeaveRealm(JSContext* aCx, JS::Realm* aOldRealm) {
  aCx->leaveRealm(aOldRealm);
}

v8::Platform* vge::jsapi::CurrentPlatform() { return sPlatform.get(); }

v8::Isolate* vge::jsapi::MainIsolate() {
  JSContext* cx = CurrentContext();
  return cx ? cx->isolate : nullptr;
}

uint64_t vge::jsapi::PrimaryRuntimeId() {
  std::lock_guard<std::mutex> lock(gLiveRuntimesLock);
  return gPrimaryRuntimeId;
}

v8::Isolate* vge::jsapi::RetainRuntimeIsolate(uint64_t aRuntimeId) {
  if (!aRuntimeId) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(gLiveRuntimesLock);
  auto it = gLiveRuntimes.find(aRuntimeId);
  if (it == gLiveRuntimes.end() || it->second.disposing) {
    return nullptr;
  }
  it->second.backgroundUsers++;
  return it->second.isolate;
}

void vge::jsapi::ReleaseRuntimeIsolate(uint64_t aRuntimeId) {
  if (!aRuntimeId) {
    return;
  }
  bool notify = false;
  {
    std::lock_guard<std::mutex> lock(gLiveRuntimesLock);
    auto it = gLiveRuntimes.find(aRuntimeId);
    if (it != gLiveRuntimes.end() && it->second.backgroundUsers > 0) {
      it->second.backgroundUsers--;
      notify = it->second.backgroundUsers == 0;
    }
  }
  if (notify) {
    gLiveRuntimesCv.notify_all();
  }
}

void JS::RootingContext::traceStackRoots(JSTracer* aTracer) {
  for (size_t k = 0; k < size_t(JS::RootKind::Limit); k++) {
    JS::RootKind kind = JS::RootKind(k);
    for (js::StackRootedBase* r = stackRoots_[kind]; r; r = r->previous()) {
      void* address = reinterpret_cast<uint8_t*>(r) +
                      sizeof(js::StackRootedBase*) * 2;
      switch (kind) {
        case JS::RootKind::Object:
          if (*static_cast<JSObject**>(address)) {
            JS::TraceRoot(aTracer, static_cast<JSObject**>(address), "rooted");
          }
          break;
        case JS::RootKind::String:
          if (*static_cast<JSString**>(address)) {
            JS::TraceRoot(aTracer, static_cast<JSString**>(address), "rooted");
          }
          break;
        case JS::RootKind::Symbol:
          if (*static_cast<JS::Symbol**>(address)) {
            JS::TraceRoot(aTracer, static_cast<JS::Symbol**>(address),
                          "rooted");
          }
          break;
        case JS::RootKind::BigInt:
          if (*static_cast<JS::BigInt**>(address)) {
            JS::TraceRoot(aTracer, static_cast<JS::BigInt**>(address),
                          "rooted");
          }
          break;
        case JS::RootKind::Script:
          if (*static_cast<JSScript**>(address)) {
            JS::TraceRoot(aTracer, static_cast<JSScript**>(address),
                          "rooted");
          }
          break;
        case JS::RootKind::Value:
          JS::TraceRoot(aTracer, static_cast<JS::Value*>(address), "rooted");
          break;
        case JS::RootKind::Id:
          JS::TraceRoot(aTracer, static_cast<jsid*>(address), "rooted");
          break;
        case JS::RootKind::Traceable:
          static_cast<js::StackRootedTraceableBase*>(r)->trace(aTracer,
                                                               "rooted");
          break;
        default:
          break;
      }
    }
  }
}

void JS::RootingContext::traceAllGCRooters(JSTracer* aTracer) {
  for (size_t k = 0; k < size_t(JS::AutoGCRooterKind::Limit); k++) {
    traceGCRooterList(aTracer, autoGCRooters_[JS::AutoGCRooterKind(k)]);
  }
}

void JS::RootingContext::traceGCRooterList(JSTracer* aTracer,
                                           JS::AutoGCRooter* aHead) {
  for (JS::AutoGCRooter* r = aHead; r; r = r->down) {
    r->trace(aTracer);
  }
}
