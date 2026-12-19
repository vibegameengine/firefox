#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <new>
#include <unordered_map>

#include "VgeJsInternal.h"
#include "js/ErrorReport.h"
#include "js/Exception.h"
#include "js/Realm.h"
#include "js/TracingAPI.h"
#include "js/Wrapper.h"
#include "scripts/VgeJsScripts.h"

namespace vge::jsapi {

void DirectThrowPending(JSContext* aCx);

namespace {

static_assert(sizeof(v8::TryCatch) <= sizeof(DirectEntryState::mTryCatch));
static_assert(alignof(v8::TryCatch) <= 8);

v8::TryCatch& TryCatchOf(DirectEntryState& aState) {
  return *reinterpret_cast<v8::TryCatch*>(aState.mTryCatch);
}

const v8::TryCatch& TryCatchOf(const DirectEntryState& aState) {
  return *reinterpret_cast<const v8::TryCatch*>(aState.mTryCatch);
}

struct PathCounts {
  std::mutex lock;
  std::unordered_map<const char*, uint64_t> counts;
};

PathCounts& Paths() {
  static PathCounts* sPaths = new PathCounts();
  return *sPaths;
}

void PrintPathCounts() {
  PathCounts& paths = Paths();
  std::lock_guard<std::mutex> guard(paths.lock);
  for (auto& [name, count] : paths.counts) {
    printf("bindingpath %s %llu\n", name, (unsigned long long)count);
  }
  fflush(stdout);
}

bool PathStatsEnabled() {
  return gDirectPathStats;
}

}

const bool gDirectPathStats = !!getenv("VGE_BINDING_STATS");

namespace {

struct DemandReasons {
  std::mutex lock;
  std::deque<std::string> reasons;
  std::deque<std::string> names;
  std::unordered_map<const void*, uint32_t> masks;
};

DemandReasons& Reasons() {
  static DemandReasons* sReasons = new DemandReasons();
  return *sReasons;
}

}

void NoteCellDemandReason(const void* aAnchor, const char* aReason) {
  DemandReasons& r = Reasons();
  const char* name = nullptr;
  {
    std::lock_guard<std::mutex> guard(r.lock);
    size_t index = 0;
    while (index < r.reasons.size() && r.reasons[index] != aReason) {
      index++;
    }
    if (index == r.reasons.size()) {
      MOZ_RELEASE_ASSERT(index < 32);
      r.reasons.emplace_back(aReason);
      r.names.emplace_back(std::string("distinct-") + aReason);
    }
    uint32_t& mask = r.masks[aAnchor];
    if (mask & (1u << index)) {
      return;
    }
    mask |= 1u << index;
    name = r.names[index].c_str();
  }
  DirectCountPath(name);
}

size_t CellDemandMaskCount() {
  DemandReasons& r = Reasons();
  std::lock_guard<std::mutex> guard(r.lock);
  return r.masks.size();
}

void ForgetCellDemandReasons(const void* aAnchor) {
  DemandReasons& r = Reasons();
  std::lock_guard<std::mutex> guard(r.lock);
  r.masks.erase(aAnchor);
}

void DirectCountPath(const char* aName) {
  if (!PathStatsEnabled()) {
    return;
  }
  PathCounts& paths = Paths();
  std::lock_guard<std::mutex> guard(paths.lock);
  if (paths.counts.empty()) {
    atexit(PrintPathCounts);
  }
  uint64_t count = ++paths.counts[aName];
  if ((count & (count - 1)) == 0) {
    printf("bindingpath-progress %s %llu\n", aName, (unsigned long long)count);
    fflush(stdout);
  }
}

void DirectEnterEntry(JSContext* aCx, JS::Realm* aRealm,
                      DirectEntryReporter aReporter, DirectEntryState& aState) {
  MOZ_ASSERT(!aState.mActive);
  aState.mOldRealm = aCx->realm();
  aCx->enterRealm(aRealm);
  aState.mOldReporter = reinterpret_cast<void*>(aCx->warningReporter);
  aCx->warningReporter = aReporter;
  aState.mCallerHidden = false;
  ::new (aState.mTryCatch) v8::TryCatch(aCx->isolate);
  aState.mActive = true;
}

void DirectEntryUnhideCaller(JSContext* aCx, DirectEntryState& aState) {
  if (aState.mCallerHidden) {
    JS::UnhideScriptedCaller(aCx);
    aState.mCallerHidden = false;
  }
}

bool DirectEntryHasException(const DirectEntryState& aState) {
  return aState.mActive && TryCatchOf(aState).HasCaught();
}

JS::Realm* DirectEntryExceptionRealm(JSContext* aCx,
                                     DirectEntryState& aState) {
  v8::TryCatch& tryCatch = TryCatchOf(aState);
  if (!tryCatch.HasCaught() || tryCatch.HasTerminated()) {
    return nullptr;
  }
  v8::HandleScope scope(aCx->isolate);
  v8::Local<v8::Value> exception = tryCatch.Exception();
  if (!exception->IsObject()) {
    return nullptr;
  }
  v8::Local<v8::Object> object = exception.As<v8::Object>();
  if (object->IsProxy() || object->HasNamedLookupInterceptor()) {
    JSObject* proxy = ObjectFromV8(aCx, object);
    if (proxy && js::IsWrapper(proxy)) {
      DirectCountPath("callback-exception-unwrap");
      JSObject* unwrapped = js::UncheckedUnwrap(proxy, false);
      return unwrapped ? JS::GetObjectRealmOrNull(unwrapped) : nullptr;
    }
  }
  v8::Local<v8::Context> context;
  if (!object->GetCreationContext(aCx->isolate).ToLocal(&context)) {
    return nullptr;
  }
  return RealmOfV8Context(aCx, context);
}

void DirectEntryAdoptPending(JSContext* aCx, DirectEntryState& aState) {
  if (!aState.mActive || !aCx->exceptionPending) {
    return;
  }
  DirectCountPath("callback-exception-adopt-pending");
  DirectThrowPending(aCx);
}

void DirectEntryReport(JSContext* aCx, DirectEntryState& aState,
                       DirectExceptionSink aSink, void* aClosure) {
  v8::TryCatch& tryCatch = TryCatchOf(aState);
  if (!tryCatch.HasCaught() || tryCatch.HasTerminated()) {
    return;
  }
  ReportPending(aCx, tryCatch);
  tryCatch.Reset();
  if (!aCx->exceptionPending) {
    return;
  }
  JS::ExceptionStack exnStack(aCx);
  if (!JS::StealPendingExceptionStack(aCx, &exnStack)) {
    return;
  }
  JS::ErrorReportBuilder report(aCx);
  if (!report.init(aCx, exnStack, JS::ErrorReportBuilder::WithSideEffects)) {
    return;
  }
  aSink(aCx, report.report(), report.toStringResult().c_str(),
        exnStack.exception(), exnStack.stack(), aClosure);
}

void DirectEntryToPending(JSContext* aCx, DirectEntryState& aState) {
  v8::TryCatch& tryCatch = TryCatchOf(aState);
  if (!tryCatch.HasCaught()) {
    return;
  }
  ReportPending(aCx, tryCatch);
  tryCatch.Reset();
}

void* DirectEntryTakeException(JSContext* aCx, DirectEntryState& aState) {
  v8::TryCatch& tryCatch = TryCatchOf(aState);
  if (!tryCatch.HasCaught() || tryCatch.HasTerminated()) {
    return nullptr;
  }
  v8::HandleScope scope(aCx->isolate);
  auto* global =
      new v8::Global<v8::Value>(aCx->isolate, tryCatch.Exception());
  tryCatch.Reset();
  return global;
}

void DirectV8ExceptionFree(void* aException) {
  delete static_cast<v8::Global<v8::Value>*>(aException);
}

void* DirectV8ExceptionClone(void* aException) {
  JSContext* cx = CurrentContext();
  auto* source = static_cast<v8::Global<v8::Value>*>(aException);
  v8::HandleScope scope(cx->isolate);
  return new v8::Global<v8::Value>(cx->isolate, source->Get(cx->isolate));
}

void DirectV8ExceptionSetPending(JSContext* aCx, void* aException) {
  auto* global = static_cast<v8::Global<v8::Value>*>(aException);
  {
    v8::HandleScope scope(aCx->isolate);
    aCx->setPending(global->Get(aCx->isolate));
  }
  delete global;
}

void DirectV8ExceptionThrow(JSContext* aCx, void* aException) {
  auto* global = static_cast<v8::Global<v8::Value>*>(aException);
  {
    v8::HandleScope scope(aCx->isolate);
    aCx->isolate->ThrowException(global->Get(aCx->isolate));
  }
  delete global;
}

JS::Value DirectV8ExceptionValue(JSContext* aCx, void* aException) {
  auto* global = static_cast<v8::Global<v8::Value>*>(aException);
  v8::HandleScope scope(aCx->isolate);
  return ValueFromV8(aCx, global->Get(aCx->isolate));
}

void DirectLeaveEntry(JSContext* aCx, DirectEntryState& aState) {
  if (!aState.mActive) {
    return;
  }
  TryCatchOf(aState).~TryCatch();
  aState.mActive = false;
  DirectEntryUnhideCaller(aCx, aState);
  aCx->warningReporter =
      reinterpret_cast<JS::WarningReporter>(aState.mOldReporter);
  aCx->leaveRealm(aState.mOldRealm);
}

}
