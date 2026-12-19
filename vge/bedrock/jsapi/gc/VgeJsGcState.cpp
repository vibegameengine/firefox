#include "VgeJsGcInternal.h"

#include "js/shadow/Zone.h"
#include "v8-vge.h"

namespace vge::jsapi::gc {

namespace {

std::mutex sStatesLock;

struct ZoneBits : public JS::shadow::Zone {
  static void SetMarking(JS::Zone* aZone, bool aOn) {
    ZoneBits* zone = static_cast<ZoneBits*>(JS::shadow::Zone::from(aZone));
    zone->needsMarkingBarrier_ = aOn ? uint32_t(Incremental) : 0;
    zone->gcState_ = aOn ? MarkBlackOnly : NoGC;
  }
  static void SetBarrier(JS::Zone* aZone, bool aOn) {
    ZoneBits* zone = static_cast<ZoneBits*>(JS::shadow::Zone::from(aZone));
    zone->needsMarkingBarrier_ = aOn ? uint32_t(Incremental) : 0;
  }
};

class WeakSweepTracer final : public JS::CallbackTracer {
 public:
  explicit WeakSweepTracer(JSRuntime* aRuntime)
      : JS::CallbackTracer(aRuntime, JS::TracerKind::Callback,
                           JS::WeakEdgeTraceAction::Trace) {}
  bool onChild(JS::GCCellPtr aThing, const char* aName) override {
    return bool(LiveRef(aThing));
  }
};

bool IsMajor(v8::GCType aType) {
  return aType & v8::kGCTypeMarkSweepCompact;
}

bool IsMinor(v8::GCType aType) {
  return aType & (v8::kGCTypeScavenge | v8::kGCTypeMinorMarkSweep);
}

JS::GCReason ReasonFor(GcState& aState, v8::GCCallbackFlags aFlags) {
  if (aState.drivingGc) {
    return aState.currentReason;
  }
  if (aFlags & v8::kGCCallbackFlagForced) {
    return JS::GCReason::API;
  }
  if (aFlags & (v8::kGCCallbackFlagCollectAllAvailableGarbage |
                v8::kGCCallbackFlagCollectAllExternalMemory)) {
    return JS::GCReason::MEM_PRESSURE;
  }
  return JS::GCReason::ALLOC_TRIGGER;
}

void FireSlice(GcState& aState, JS::GCProgress aProgress) {
  JSContext* cx = aState.runtime->mainContext;
  if (!aState.sliceCallback || !cx) {
    return;
  }
  JS::GCDescription desc(false, aProgress == JS::GC_CYCLE_END,
                         aState.currentOptions, aState.currentReason);
  aState.sliceCallback(cx, aProgress, desc);
}

void OpenCycle(GcState& aState, v8::Isolate* aIsolate) {
  if (aState.cycleOpen) {
    return;
  }
  aState.cycleOpen = true;
  aState.cycleStart = mozilla::TimeStamp::Now();
  aState.heapBeforeCycle = V8HeapUsed(aIsolate);
  FireSlice(aState, JS::GC_CYCLE_BEGIN);
}

void BeginSlice(GcState& aState) {
  aState.sliceNumber++;
  aState.sliceStart = mozilla::TimeStamp::Now();
  FireSlice(aState, JS::GC_SLICE_BEGIN);
}

void EndSlice(GcState& aState) {
  aState.sliceEnd = mozilla::TimeStamp::Now();
  FireSlice(aState, JS::GC_SLICE_END);
}

void RunWeakPointerCallbacks(GcState& aState) {
  JSRuntime* rt = aState.runtime;
  WeakSweepTracer tracer(rt);
  for (auto& [cb, data] : aState.weakZoneCallbacks) {
    cb(&tracer, data);
  }
  if (aState.weakCompartmentCallbacks.empty()) {
    return;
  }
  std::vector<JS::Compartment*> compartments;
  for (JS::Realm* realm : rt->realms) {
    JS::Compartment* comp = JS::GetCompartmentForRealm(realm);
    bool seen = false;
    for (JS::Compartment* c : compartments) {
      seen = seen || c == comp;
    }
    if (!seen) {
      compartments.push_back(comp);
    }
  }
  for (JS::Compartment* comp : compartments) {
    for (auto& [cb, data] : aState.weakCompartmentCallbacks) {
      cb(&tracer, comp, data);
    }
  }
}

void SweepWeakPointers(JSRuntime* aRuntime) {
  GcState* state = MaybeStateOf(aRuntime);
  if (!state ||
      (!IsMajor(state->currentType) && !IsMinor(state->currentType))) {
    return;
  }
  RunWeakPointerCallbacks(*state);
}

void Trampoline(JSContext* aCx, JSGCStatus aStatus, JS::GCReason aReason,
                void* aData) {
  GcState& state = *static_cast<GcState*>(aData);
  if (aStatus != JSGC_END) {
    return;
  }
  if (!IsMajor(state.currentType) && !IsMinor(state.currentType)) {
    return;
  }
  if (IsMajor(state.currentType) && state.embedderGcCallback) {
    if (state.inV8Gc) {
      state.endPending = true;
      return;
    }
    state.embedderGcCallback(aCx, JSGC_END, state.currentReason,
                             state.embedderGcData);
  }
}

void Prologue(v8::Isolate* aIsolate, v8::GCType aType,
              v8::GCCallbackFlags aFlags, void* aData) {
  GcState& state = *static_cast<GcState*>(aData);
  JSContext* cx = state.runtime->mainContext;
  MOZ_ASSERT(state.noGcDepth == 0, "V8 GC inside JS::AutoAssertNoGC");
  state.currentType = aType;
  state.inV8Gc = true;
  InvalidateUbiGraph(state);
  if (aType & v8::kGCTypeIncrementalMarking) {
    state.currentReason = ReasonFor(state, aFlags);
    if (!state.cycleOpen && state.embedderGcCallback && cx) {
      state.embedderGcCallback(cx, JSGC_BEGIN, state.currentReason,
                               state.embedderGcData);
    }
    state.v8Marking = true;
    ZoneBits::SetMarking(state.runtime->zone, true);
    OpenCycle(state, aIsolate);
    BeginSlice(state);
    return;
  }
  if (IsMajor(aType)) {
    const bool cycleWasOpen = state.cycleOpen;
    state.lastWasIncremental = cycleWasOpen;
    if (!cycleWasOpen) {
      state.currentReason = ReasonFor(state, aFlags);
    }
    if (!cycleWasOpen && state.embedderGcCallback && cx) {
      state.embedderGcCallback(cx, JSGC_BEGIN, state.currentReason,
                               state.embedderGcData);
    }
    InvalidateGrayBits(state);
    OpenCycle(state, aIsolate);
    BeginSlice(state);
    return;
  }
  if (IsMinor(aType)) {
    state.lastMinorReason = state.drivingGc ? state.currentReason
                                            : JS::GCReason::OUT_OF_NURSERY;
    state.lastMinorStart = mozilla::TimeStamp::Now();
    state.minorBefore = V8HeapUsed(aIsolate);
    for (auto& [cb, data] : state.nurseryCallbacks) {
      if (cx) {
        cb(cx, JS::GCNurseryProgress::GC_NURSERY_COLLECTION_START,
           state.lastMinorReason, data);
      }
    }
  }
}

void Epilogue(v8::Isolate* aIsolate, v8::GCType aType,
              v8::GCCallbackFlags aFlags, void* aData) {
  GcState& state = *static_cast<GcState*>(aData);
  JSContext* cx = state.runtime->mainContext;
  FlushAssociatedMemory(aIsolate, state);
  if (aType & v8::kGCTypeIncrementalMarking) {
    EndSlice(state);
    state.inV8Gc = false;
    return;
  }
  state.inV8Gc = false;
  if (IsMajor(aType)) {
    state.majorNumber++;
    state.v8Marking = false;
    ZoneBits::SetMarking(state.runtime->zone, false);
    if (state.grayPending) {
      ZoneBits::SetBarrier(state.runtime->zone, true);
    }
    EndSlice(state);
    state.cycleEnd = mozilla::TimeStamp::Now();
    state.heapAfterCycle = V8HeapUsed(aIsolate);
    state.cycleOpen = false;
    FireSlice(state, JS::GC_CYCLE_END);
    if (state.telemetryCallback) {
      state.telemetryCallback(
          JSMetric::GC_MS,
          JSTelemetryData(mozilla::TimeDuration(state.cycleEnd -
                                                state.cycleStart)));
      state.telemetryCallback(JSMetric::GC_REASON_2,
                              JSTelemetryData(size_t(state.currentReason)));
      state.telemetryCallback(JSMetric::GC_NON_INCREMENTAL,
                              JSTelemetryData(!state.lastWasIncremental));
    }
    if (state.endPending) {
      state.endPending = false;
      if (state.embedderGcCallback && cx) {
        state.embedderGcCallback(cx, JSGC_END, state.currentReason,
                                 state.embedderGcData);
      }
    }
    return;
  }
  if (IsMinor(aType)) {
    state.minorNumber++;
    state.lastMinorEnd = mozilla::TimeStamp::Now();
    state.minorAfter = V8HeapUsed(aIsolate);
    for (auto& [cb, data] : state.nurseryCallbacks) {
      if (cx) {
        cb(cx, JS::GCNurseryProgress::GC_NURSERY_COLLECTION_END,
           state.lastMinorReason, data);
      }
    }
    if (state.tenuredCallback) {
      state.tenuredCallback(reinterpret_cast<JS::GCContext*>(state.runtime),
                            state.tenuredData);
    }
    if (state.telemetryCallback) {
      state.telemetryCallback(
          JSMetric::GC_MINOR_US,
          JSTelemetryData(mozilla::TimeDuration(state.lastMinorEnd -
                                                state.lastMinorStart)));
      state.telemetryCallback(JSMetric::GC_MINOR_REASON,
                              JSTelemetryData(size_t(state.lastMinorReason)));
    }
  }
}

}

GcState* MaybeStateOf(JSRuntime* aRuntime) {
  return aRuntime->gcState.load(std::memory_order_acquire);
}

GcState& StateOf(JSRuntime* aRuntime) {
  if (GcState* state = aRuntime->gcState.load(std::memory_order_acquire)) {
    return *state;
  }
  std::lock_guard<std::mutex> lock(sStatesLock);
  GcState* state = aRuntime->gcState.load(std::memory_order_relaxed);
  if (!state) {
    state = new GcState(aRuntime);
    aRuntime->gcState.store(state, std::memory_order_release);
  }
  return *state;
}

void EnsureHooks(JSContext* aCx) {
  JSRuntime* rt = aCx->runtime;
  GcState& state = StateOf(rt);
  if (state.hooksInstalled) {
    return;
  }
  state.hooksInstalled = true;
  rt->isolate->AddGCPrologueCallback(Prologue, &state);
  rt->isolate->AddGCEpilogueCallback(Epilogue, &state);
  rt->gcCallback = Trampoline;
  rt->gcCallbackData = &state;
  rt->weakPointerSweep = SweepWeakPointers;
  InstallGrayMarkingClient(state);
}

size_t V8HeapUsed(v8::Isolate* aIsolate) {
  v8::HeapStatistics stats;
  aIsolate->GetHeapStatistics(&stats);
  return stats.used_heap_size();
}

size_t V8ExternalMemory(v8::Isolate* aIsolate) {
  v8::HeapStatistics stats;
  aIsolate->GetHeapStatistics(&stats);
  return stats.external_memory();
}

size_t V8TotalMemoryUsed(v8::Isolate* aIsolate) {
  v8::HeapStatistics stats;
  aIsolate->GetHeapStatistics(&stats);
  return stats.used_heap_size() + stats.external_memory();
}

void ClearRealmReflectGet(JSRuntime* aRuntime) {
  if (!aRuntime) {
    return;
  }
  for (JS::Realm* realm : aRuntime->realms) {
    if (realm) {
      realm->reflectGet.Reset();
    }
  }
}

void RunFullGC(JSContext* aCx, JS::GCOptions aOptions, JS::GCReason aReason) {
  EnsureHooks(aCx);
  static const bool sLog = !!getenv("VGE_GC_LOG");
  if (sLog) {
    fprintf(stderr, "VGEGC full reason=%s options=%d\n",
            JS::ExplainGCReason(aReason), int(aOptions));
    fflush(stderr);
  }
  GcState& state = StateOf(aCx->runtime);
  bool wasDriving = state.drivingGc;
  state.drivingGc = true;
  state.currentReason = aReason;
  state.currentOptions = aOptions;
  v8::Isolate* isolate = aCx->isolate;
  JSRuntime* rt = aCx->runtime;
  if (aOptions == JS::GCOptions::Shrink ||
      aOptions == JS::GCOptions::Shutdown ||
      aReason == JS::GCReason::MEM_PRESSURE ||
      aReason == JS::GCReason::API || state.lowMemory ||
      V8ExternalMemory(isolate) >= 128ULL * 1024 * 1024 ||
      V8HeapUsed(isolate) >= 512ULL * 1024 * 1024) {
    ClearRealmReflectGet(rt);
  }
  if (aOptions == JS::GCOptions::Shutdown) {
    bool wasSynchronous = rt->synchronousGc;
    rt->synchronousGc = true;
    isolate->LowMemoryNotification();
    EnsureGrayBits(state);
    FinishPhantomSweep(rt);
    rt->synchronousGc = wasSynchronous;
  } else {
    if (!v8::IsIncrementalMarking(isolate)) {
      v8::vge::StartIncrementalGarbageCollection(
          isolate, aOptions == JS::GCOptions::Shrink);
    }
    if (v8::IsIncrementalMarking(isolate)) {
      v8::FinishIncrementalMarking(isolate);
    } else {
      isolate->LowMemoryNotification();
    }
    EnsureGrayBits(state);
    FinishPhantomSweep(rt);
  }
  state.drivingGc = wasDriving;
  if (sLog) {
    fprintf(stderr, "VGEGC done majors=%llu grayValid=%d marking=%d\n",
            static_cast<unsigned long long>(state.majorNumber),
            state.grayBitsValid, state.v8Marking);
    fflush(stderr);
  }
}

void SetZoneReadBarrier(GcState& aState, bool aOn) {
  ZoneBits::SetBarrier(aState.runtime->zone, aOn);
}

void MarkingBarrier(JS::GCCellPtr aThing) {
  if (!aThing) {
    return;
  }
  CellRef ref = LiveRef(aThing);
  if (!ref) {
    return;
  }
  JSContext* cx = CurrentContext();
  if (!cx) {
    return;
  }
  GcState* state = MaybeStateOf(cx->runtime);
  if (!state) {
    return;
  }
  if (state->grayPending) {
    state->exposedWhileGrayPending.push_back(aThing);
  }
  if (!state->v8Marking) {
    return;
  }
  if (cx->runtime->inGC) {
    gBarrierMarksInGC[0]++;
  }
  ref.MarkDuringMarking(cx->isolate);
}

}
