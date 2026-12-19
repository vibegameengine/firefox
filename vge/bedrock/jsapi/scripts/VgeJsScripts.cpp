#include "VgeJsScripts.h"

#include <windows.h>

#include <stdio.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <unordered_set>

#include "js/BuildId.h"
#include "js/friend/ErrorMessages.h"
#include "js/friend/JSMEnvironment.h"
#include "js/Principals.h"
#include "mozilla/Compression.h"
#include "platform/VgeJsPlatform.h"
#include "v8-platform.h"
#include "v8-vge.h"

namespace vge::jsapi {

std::atomic<int64_t> gLiveScriptData{0};

namespace {

struct Burial {
  uint64_t owner;
  std::function<void()> deleter;
};

std::mutex gGraveyardLock;
std::vector<Burial> gGraveyard;
std::unordered_set<uint64_t> gDeadOwners;
thread_local std::unordered_map<JSRuntime*, ScriptsRuntime*> gRuntimeStates;
thread_local std::unordered_map<JSContext*, ScriptsContext*> gContextStates;
thread_local std::unordered_multimap<int, ScriptData*> gScriptsByV8Id;
thread_local std::unordered_multimap<int, ScriptData*> gRetiredScriptsByV8Id;

struct V8IdAndRealm {
  int id;
  JS::Realm* realm;
  bool operator==(const V8IdAndRealm& aOther) const {
    return id == aOther.id && realm == aOther.realm;
  }
};

struct V8IdAndRealmHash {
  size_t operator()(const V8IdAndRealm& aKey) const {
    return std::hash<uint64_t>()((uint64_t(uint32_t(aKey.id)) << 32) ^
                                 uint64_t(uintptr_t(aKey.realm)));
  }
};

thread_local std::unordered_multimap<V8IdAndRealm, ScriptData*, V8IdAndRealmHash>
    gScriptsByV8IdAndRealm;
thread_local std::unordered_map<uint32_t, ScriptData*> gReferrers;
thread_local uint32_t gLastReferrerId = 0;

struct ScriptLink {
  uint32_t referrerId;
  v8::Global<v8::Data> options;
};

template <typename Map, typename Key>
void EraseEntry(Map& aMap, const Key& aKey, const ScriptData* aData) {
  auto range = aMap.equal_range(aKey);
  for (auto it = range.first; it != range.second; ++it) {
    if (it->second == aData) {
      aMap.erase(it);
      return;
    }
  }
}
thread_local std::unordered_set<ScriptLink*> gScriptLinks;
thread_local std::vector<v8::Isolate*> gSetUpIsolates;
JS::FilenameValidationCallback gFilenameValidationCallback = nullptr;
JS::BuildIdOp gBuildIdOp = nullptr;

struct JsmFunction {
  v8::Global<v8::Object> environment;
};
thread_local std::unordered_map<int, JsmFunction*> gJsmByScriptId;

}

ScriptsRuntime& RuntimeState(JSRuntime* aRuntime) {
  ScriptsRuntime*& state = gRuntimeStates[aRuntime];
  if (!state) {
    state = new ScriptsRuntime();
  }
  return *state;
}

ScriptsContext& ContextState(JSContext* aCx) {
  static thread_local JSContext* tLastCx = nullptr;
  static thread_local ScriptsContext* tLastState = nullptr;
  if (tLastCx == aCx && tLastState) {
    return *tLastState;
  }
  ScriptsContext*& state = gContextStates[aCx];
  if (!state) {
    state = new ScriptsContext();
  }
  tLastCx = aCx;
  tLastState = state;
  return *state;
}

void EnsureIsolateSetup(JSContext* aCx) {
  for (v8::Isolate* isolate : gSetUpIsolates) {
    if (isolate == aCx->isolate) {
      return;
    }
  }
  gSetUpIsolates.push_back(aCx->isolate);
  if (const char* capture = getenv("VGE_CAPTURE_UNCAUGHT_STACKS");
      capture && *capture && strcmp(capture, "0") != 0) {
    aCx->isolate->SetCaptureStackTraceForUncaughtExceptions(
        true, 128, v8::StackTrace::kDetailed);
  }
  InstallModuleCallbacks(aCx->isolate);
  if (RuntimeState(aCx->runtime).consumeStream) {
    InstallWasmStreaming(aCx);
  }
}

bool Bury(std::function<void()> aDeleter) {
  JSContext* cx = CurrentContext();
  MOZ_DIAGNOSTIC_ASSERT(cx);
  return Bury(cx ? cx->runtime->id : 0, std::move(aDeleter));
}

bool Bury(uint64_t aOwner, std::function<void()> aDeleter) {
  {
    std::lock_guard<std::mutex> lock(gGraveyardLock);
    if (gDeadOwners.count(aOwner)) {
      return false;
    }
    gGraveyard.push_back(Burial{aOwner, std::move(aDeleter)});
  }
  JSContext* cx = CurrentContext();
  if (cx && cx->runtime->id == aOwner) {
    ScheduleGraveyardDrain(cx->runtime);
  }
  return true;
}

void DrainGraveyard() {
  JSContext* cx = CurrentContext();
  if (!cx) {
    return;
  }
  std::vector<std::function<void()>> pending;
  {
    std::lock_guard<std::mutex> lock(gGraveyardLock);
    auto owned = std::stable_partition(
        gGraveyard.begin(), gGraveyard.end(),
        [owner = cx->runtime->id](const Burial& aBurial) {
          return aBurial.owner != owner;
        });
    for (auto it = owned; it != gGraveyard.end(); ++it) {
      pending.push_back(std::move(it->deleter));
    }
    gGraveyard.erase(owned, gGraveyard.end());
  }
  for (auto& deleter : pending) {
    deleter();
  }
}

void ForgetGraveyard(uint64_t aOwner) {
  std::vector<Burial> forgotten;
  {
    std::lock_guard<std::mutex> lock(gGraveyardLock);
    gDeadOwners.insert(aOwner);
    auto owned = std::stable_partition(
        gGraveyard.begin(), gGraveyard.end(),
        [aOwner](const Burial& aBurial) { return aBurial.owner != aOwner; });
    std::move(owned, gGraveyard.end(), std::back_inserter(forgotten));
    gGraveyard.erase(owned, gGraveyard.end());
  }
  for (auto& burial : forgotten) {
    burial.deleter();
  }
}

namespace {

bool ScriptDataInUse(const ScriptData* aData) {
  return aData->cell || aData->liveV8Scripts || aData->holders;
}

void ForgetJsmFunction(int aScriptId) {
  auto it = gJsmByScriptId.find(aScriptId);
  if (it != gJsmByScriptId.end()) {
    delete it->second;
    gJsmByScriptId.erase(it);
  }
}

void DeleteScriptData(ScriptData* aData) {
  if (ScriptDataInUse(aData)) {
    aData->releasing = false;
    return;
  }
  for (int id : aData->v8ScriptIds) {
    EraseEntry(gScriptsByV8Id, id, aData);
    EraseEntry(gRetiredScriptsByV8Id, id, aData);
    EraseEntry(gScriptsByV8IdAndRealm, V8IdAndRealm{id, aData->realm}, aData);
    ForgetJsmFunction(id);
  }
  if (aData->referrerId) {
    gReferrers.erase(aData->referrerId);
  }
  ReleaseScriptPrivate(CurrentContext(), aData->privateValue);
  delete aData;
}

void OnScriptOptionsDead(const v8::WeakCallbackInfo<ScriptLink>& aInfo) {
  ScriptLink* link = aInfo.GetParameter();
  link->options.Reset();
  gScriptLinks.erase(link);
  auto it = gReferrers.find(link->referrerId);
  if (it != gReferrers.end()) {
    MOZ_ASSERT(it->second->liveV8Scripts > 0);
    it->second->liveV8Scripts--;
    MaybeReleaseScriptData(it->second);
  }
  delete link;
}

void OnScriptFunctionDead(const v8::WeakCallbackInfo<ScriptData>& aInfo) {
  ScriptData* data = aInfo.GetParameter();
  data->function.Reset();
  MOZ_ASSERT(data->liveV8Scripts > 0);
  data->liveV8Scripts--;
  MaybeReleaseScriptData(data);
}

}  // namespace

void LinkCompiledScript(v8::Isolate* aIsolate, ScriptData* aData,
                        v8::Local<v8::Data> aOptions) {
  if (!aData->referrerId || aOptions.IsEmpty()) {
    return;
  }
  aData->liveV8Scripts++;
  ScriptLink* link = new ScriptLink{aData->referrerId, {}};
  link->options.Reset(aIsolate, aOptions);
  link->options.SetWeak(link, OnScriptOptionsDead,
                        v8::WeakCallbackType::kParameter);
  gScriptLinks.insert(link);
}

JSScript* NewScriptCell(JSContext* aCx, ScriptData* aData) {
  ScriptCell* cell = static_cast<ScriptCell*>(AllocCell(sizeof(ScriptCell)));
  cell->data = aData;
  cell->tail.kind = CellKind::Script;
  cell->tail.managed = true;
  cell->tail.marked = 7;
  aCx->runtime->managedScripts.push_back(reinterpret_cast<StringCell*>(cell));
  aData->cell = cell->asScript();
  return cell->asScript();
}

void FreeDeadScriptCell(StringCell* aCell) {
  ScriptCell* cell = reinterpret_cast<ScriptCell*>(aCell);
  if (ScriptData* data = cell->data) {
    if (data->cell == cell->asScript()) {
      data->cell = nullptr;
      data->unbound.Reset();
    }
    MaybeReleaseScriptData(data);
  }
  FreeCell(aCell, sizeof(StringCell));
}

void HoldScriptData(ScriptData* aData) { aData->holders++; }

void DropScriptData(ScriptData* aData) {
  MOZ_ASSERT(aData->holders > 0);
  aData->holders--;
  MaybeReleaseScriptData(aData);
}

void MaybeReleaseScriptData(ScriptData* aData) {
  if (ScriptDataInUse(aData) || aData->releasing) {
    return;
  }
  aData->releasing = true;
  Bury([aData] { DeleteScriptData(aData); });
}

ScriptDataCensus CountThreadScriptData() {
  ScriptDataCensus census;
  std::unordered_set<ScriptData*> all;
  for (auto& [id, data] : gScriptsByV8Id) {
    all.insert(data);
  }
  for (auto& [id, data] : gRetiredScriptsByV8Id) {
    all.insert(data);
  }
  for (auto& [id, data] : gReferrers) {
    all.insert(data);
  }
  for (ScriptData* data : all) {
    census.total++;
    census.withCell += data->cell != nullptr;
    census.withLiveV8 += data->liveV8Scripts > 0;
    census.held += data->holders > 0;
    census.releasing += data->releasing;
    census.withoutRealm += data->realm == nullptr;
  }
  census.links = gScriptLinks.size();
  census.retired = gRetiredScriptsByV8Id.size();
  std::unordered_map<int, size_t> perId;
  std::map<std::pair<int, JS::Realm*>, size_t> perIdAndRealm;
  for (auto& [id, data] : gScriptsByV8Id) {
    perId[id]++;
    size_t& pair = perIdAndRealm[{id, data->realm}];
    pair++;
    census.maxPerIdAndRealm = std::max(census.maxPerIdAndRealm, pair);
  }
  int maxId = 0;
  for (auto& [id, count] : perId) {
    if (count > census.maxPerId) {
      census.maxPerId = count;
      maxId = id;
    }
  }
  for (auto& [key, count] : perIdAndRealm) {
    census.realmsOfMaxId += key.first == maxId;
  }
  return census;
}

void ForgetThreadScriptData() {
  for (ScriptLink* link : gScriptLinks) {
    link->options.Reset();
    delete link;
  }
  gScriptLinks.clear();
  std::unordered_set<ScriptData*> all;
  for (auto& [id, data] : gScriptsByV8Id) {
    all.insert(data);
  }
  for (auto& [id, data] : gRetiredScriptsByV8Id) {
    all.insert(data);
  }
  for (auto& [id, data] : gReferrers) {
    all.insert(data);
  }
  gScriptsByV8Id.clear();
  gRetiredScriptsByV8Id.clear();
  gScriptsByV8IdAndRealm.clear();
  gReferrers.clear();
  for (auto& [id, jsm] : gJsmByScriptId) {
    delete jsm;
  }
  gJsmByScriptId.clear();
  for (ScriptData* data : all) {
    if (data->cell) {
      ScriptCell::from(data->cell)->data = nullptr;
      data->cell = nullptr;
    }
    data->releasing = true;
  }
  JSContext* cx = CurrentContext();
  for (ScriptData* data : all) {
    JS::Value value = data->privateValue;
    data->privateValue = JS::UndefinedValue();
    ReleaseScriptPrivate(cx, value);
  }
  for (ScriptData* data : all) {
    delete data;
  }
}

ScriptData* ScriptDataOf(const JSScript* aScript) {
  return aScript ? ScriptCell::from(aScript)->data : nullptr;
}

void SetScriptDataPrivate(JSContext* aCx, ScriptData* aData,
                          const JS::Value& aValue) {
  JS::Value old = aData->privateValue;
  RetainScriptPrivate(aCx, aValue);
  aData->privateValue = aValue;
  if (aValue.isGCThing() && aCx) {
    v8::HandleScope scope(aCx->isolate);
    aData->privateKeep.Reset(aCx->isolate, OwnV8Value(aCx, aValue));
  } else {
    aData->privateKeep.Reset();
  }
  ReleaseScriptPrivate(aCx, old);
}

ScriptData* ScriptDataByV8Id(int aScriptId, JS::Realm* aRealm) {
  if (aRealm) {
    auto it = gScriptsByV8IdAndRealm.find(V8IdAndRealm{aScriptId, aRealm});
    return it != gScriptsByV8IdAndRealm.end() ? it->second : nullptr;
  }
  auto live = gScriptsByV8Id.find(aScriptId);
  if (live != gScriptsByV8Id.end()) {
    return live->second;
  }
  auto retired = gRetiredScriptsByV8Id.find(aScriptId);
  return retired != gRetiredScriptsByV8Id.end() ? retired->second : nullptr;
}

void SetScriptDataRealm(ScriptData* aData, JS::Realm* aRealm) {
  if (aData->realm == aRealm) {
    return;
  }
  for (int id : aData->v8ScriptIds) {
    EraseEntry(gScriptsByV8IdAndRealm, V8IdAndRealm{id, aData->realm}, aData);
    gScriptsByV8IdAndRealm.emplace(V8IdAndRealm{id, aRealm}, aData);
  }
  aData->realm = aRealm;
}

void RegisterV8ScriptId(ScriptData* aData, int aScriptId) {
  aData->v8ScriptId = aScriptId;
  if (aScriptId <= 0 ||
      std::find(aData->v8ScriptIds.begin(), aData->v8ScriptIds.end(),
                aScriptId) != aData->v8ScriptIds.end()) {
    return;
  }
  gScriptsByV8Id.emplace(aScriptId, aData);
  gScriptsByV8IdAndRealm.emplace(V8IdAndRealm{aScriptId, aData->realm}, aData);
  aData->v8ScriptIds.push_back(aScriptId);
}

ScriptData* ScriptDataForImport(JS::Realm* aRealm,
                                v8::Local<v8::Data> aOptions) {
  if (aOptions.IsEmpty()) {
    return nullptr;
  }
  if (aOptions->IsFixedArray()) {
    v8::Isolate* isolate = v8::Isolate::GetCurrent();
    auto arr = aOptions.As<v8::PrimitiveArray>();
    if (isolate && arr->Length() >= 2) {
      v8::Local<v8::Primitive> idVal = arr->Get(isolate, 1);
      if (!idVal.IsEmpty() && idVal->IsNumber()) {
        uint32_t referrerId =
            static_cast<uint32_t>(idVal.As<v8::Number>()->Value());
        auto it = gReferrers.find(referrerId);
        if (it != gReferrers.end() && it->second &&
            it->second->realm == aRealm) {
          return it->second;
        }
      }
    }
  }
  for (ScriptLink* link : gScriptLinks) {
    if (link->options != aOptions) {
      continue;
    }
    auto it = gReferrers.find(link->referrerId);
    if (it != gReferrers.end() && it->second->realm == aRealm) {
      return it->second;
    }
  }
  return nullptr;
}

uint32_t NewReferrerId(ScriptData* aData) {
  aData->referrerId = ++gLastReferrerId;
  gReferrers[aData->referrerId] = aData;
  return aData->referrerId;
}

JSScript* ScriptForFunction(JSContext* aCx, v8::Local<v8::Function> aFunction) {
  int id = aFunction->ScriptId();
  v8::Local<v8::Context> creation;
  JS::Realm* realm = aFunction->GetCreationContext(aCx->isolate).ToLocal(&creation)
                         ? RealmOfV8Context(aCx, creation)
                         : nullptr;
  if (ScriptData* data = ScriptDataByV8Id(id, realm)) {
    if (!data->cell) {
      NewScriptCell(aCx, data);
    }
    return data->cell;
  }
  ScriptData* data = new ScriptData();
  data->realm = aCx->realm();
  data->isFunction = true;
  data->filename =
      Utf8Of(aCx->isolate, aFunction->GetScriptOrigin().ResourceName());
  data->lineno = uint32_t(aFunction->GetScriptLineNumber() + 1);
  data->column = uint32_t(aFunction->GetScriptColumnNumber() + 1);
  data->function.Reset(aCx->isolate, aFunction);
  data->liveV8Scripts = 1;
  data->function.SetWeak(data, OnScriptFunctionDead,
                         v8::WeakCallbackType::kParameter);
  RegisterV8ScriptId(data, id);
  return NewScriptCell(aCx, data);
}

namespace {

constexpr size_t kMinimumExternalSource = 4096;
constexpr size_t kSourcePageChars = 65536;
constexpr size_t kMinCompressSourceBytes = 16384;

std::atomic<uint64_t> gHelperIsolatesCreated{0};
std::atomic<uint64_t> gStreamedCompiles{0};
std::atomic<uint64_t> gColdCompressions{0};
std::atomic<uint64_t> gPageDecompressions{0};
std::atomic<int64_t> gSourceRawBytes{0};
std::atomic<int64_t> gSourceCompressedBytes{0};

bool ScriptStreamLogEnabled() {
  static const bool sLog = [] {
    const char* v = getenv("VGE_SCRIPT_STREAM_LOG");
    return v && *v && strcmp(v, "0") != 0;
  }();
  return sLog;
}

uint64_t SourceColdDelayMs() {
  static const uint64_t sDelayMs = []() -> uint64_t {
    if (const char* v = getenv("VGE_SOURCE_COLD_MS"); v && *v) {
      long long parsed = atoll(v);
      if (parsed >= 50) {
        return uint64_t(parsed);
      }
    }
    return 10000ULL;
  }();
  return sDelayMs;
}

void LogSourceTelemetry(const char* aPhase) {
  if (!ScriptStreamLogEnabled()) {
    return;
  }
  printf(
      "vge_script_stream phase=%s helper_isolates=%llu streamed_compiles=%llu "
      "cold_compressions=%llu page_decompressions=%llu raw_bytes=%lld "
      "compressed_bytes=%lld\n",
      aPhase,
      static_cast<unsigned long long>(
          gHelperIsolatesCreated.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(
          gStreamedCompiles.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(
          gColdCompressions.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(
          gPageDecompressions.load(std::memory_order_relaxed)),
      static_cast<long long>(gSourceRawBytes.load(std::memory_order_relaxed)),
      static_cast<long long>(
          gSourceCompressedBytes.load(std::memory_order_relaxed)));
  fflush(stdout);
}

}

struct SourcePayload : public std::enable_shared_from_this<SourcePayload> {
  size_t length = 0;
  bool oneByte = true;
  mutable std::mutex mutex;
  mutable std::shared_ptr<const std::string> raw1;
  mutable std::shared_ptr<const std::u16string> raw2;
  mutable std::shared_ptr<const std::string> lockedRaw1;
  mutable std::shared_ptr<const std::u16string> lockedRaw2;
  mutable std::vector<uint8_t> compressed;
  mutable std::vector<uint32_t> pageOffsets;
  mutable std::atomic<uint32_t> lockDepth{0};
  mutable std::atomic<uint64_t> lastAccessTick{0};
  mutable v8::Isolate* boundIsolate = nullptr;
  mutable bool multiIsolate = false;
  mutable bool compressionScheduled = false;

  size_t byteLength() const {
    return oneByte ? length : length * sizeof(char16_t);
  }

  ~SourcePayload() {
    if (raw1) {
      gSourceRawBytes.fetch_sub(int64_t(raw1->size()),
                                std::memory_order_relaxed);
    }
    if (raw2) {
      gSourceRawBytes.fetch_sub(int64_t(raw2->size() * sizeof(char16_t)),
                                std::memory_order_relaxed);
    }
    if (!compressed.empty()) {
      gSourceCompressedBytes.fetch_sub(int64_t(compressed.size()),
                                       std::memory_order_relaxed);
    }
  }
};

namespace {

void ScheduleColdCompression(const std::shared_ptr<SourcePayload>& aPayload,
                             uint64_t aDelayMs);

void ClearCompressedLocked(SourcePayload* aPayload) {
  if (!aPayload->compressed.empty()) {
    gSourceCompressedBytes.fetch_sub(int64_t(aPayload->compressed.size()),
                                     std::memory_order_relaxed);
    std::vector<uint8_t>().swap(aPayload->compressed);
    std::vector<uint32_t>().swap(aPayload->pageOffsets);
  }
}

void DropRawIfColdLocked(SourcePayload* aPayload) {
  if (aPayload->multiIsolate) {
    ClearCompressedLocked(aPayload);
    aPayload->compressionScheduled = false;
    return;
  }
  if (aPayload->compressed.empty()) {
    aPayload->compressionScheduled = false;
    return;
  }
  uint64_t now = GetTickCount64();
  uint64_t last = aPayload->lastAccessTick.load(std::memory_order_relaxed);
  uint64_t coldMs = SourceColdDelayMs();
  if (aPayload->lockDepth.load(std::memory_order_acquire) != 0 ||
      now - last < coldMs) {
    aPayload->compressionScheduled = false;
    uint64_t waitMs = now - last < coldMs
                          ? (coldMs - (now - last))
                          : std::max<uint64_t>(coldMs / 4, 250);
    ScheduleColdCompression(aPayload->shared_from_this(),
                            std::max<uint64_t>(waitMs, 50));
    return;
  }
  bool dropped = false;
  if (aPayload->raw1) {
    gSourceRawBytes.fetch_sub(int64_t(aPayload->raw1->size()),
                              std::memory_order_relaxed);
    aPayload->raw1.reset();
    dropped = true;
  }
  if (aPayload->raw2) {
    gSourceRawBytes.fetch_sub(
        int64_t(aPayload->raw2->size() * sizeof(char16_t)),
        std::memory_order_relaxed);
    aPayload->raw2.reset();
    dropped = true;
  }
  aPayload->compressionScheduled = false;
  if (dropped) {
    gColdCompressions.fetch_add(1, std::memory_order_relaxed);
    LogSourceTelemetry("cold_compressed");
  }
}

class DropSourceRawTask final : public v8::Task {
 public:
  explicit DropSourceRawTask(std::weak_ptr<SourcePayload> aPayload)
      : mPayload(std::move(aPayload)) {}

  void Run() override {
    std::shared_ptr<SourcePayload> payload = mPayload.lock();
    if (!payload) {
      return;
    }
    std::lock_guard<std::mutex> lock(payload->mutex);
    DropRawIfColdLocked(payload.get());
  }

 private:
  std::weak_ptr<SourcePayload> mPayload;
};

class CompressSourceTask final : public v8::Task {
 public:
  explicit CompressSourceTask(std::weak_ptr<SourcePayload> aPayload)
      : mPayload(std::move(aPayload)) {}

  void Run() override {
    std::shared_ptr<SourcePayload> payload = mPayload.lock();
    if (!payload) {
      return;
    }
    std::shared_ptr<const std::string> raw1;
    std::shared_ptr<const std::u16string> raw2;
    bool needCompress = false;
    {
      std::lock_guard<std::mutex> lock(payload->mutex);
      if (payload->multiIsolate) {
        ClearCompressedLocked(payload.get());
        payload->compressionScheduled = false;
        return;
      }
      uint64_t now = GetTickCount64();
      uint64_t last = payload->lastAccessTick.load(std::memory_order_relaxed);
      uint64_t coldMs = SourceColdDelayMs();
      if (payload->lockDepth.load(std::memory_order_acquire) != 0 ||
          now - last < coldMs) {
        payload->compressionScheduled = false;
        uint64_t waitMs = now - last < coldMs
                              ? (coldMs - (now - last))
                              : std::max<uint64_t>(coldMs / 4, 250);
        ScheduleColdCompression(payload, std::max<uint64_t>(waitMs, 50));
        return;
      }
      if (payload->compressed.empty()) {
        raw1 = payload->raw1;
        raw2 = payload->raw2;
        needCompress = (raw1 != nullptr || raw2 != nullptr);
      }
    }

    std::vector<uint8_t> compBuf;
    std::vector<uint32_t> offsets;
    if (needCompress && payload->length > 0) {
      size_t elemSize = payload->oneByte ? 1 : sizeof(char16_t);
      const char* base =
          payload->oneByte
              ? raw1->data()
              : reinterpret_cast<const char*>(raw2->data());
      size_t numPages =
          (payload->length + kSourcePageChars - 1) / kSourcePageChars;
      offsets.resize(numPages + 1, 0);
      size_t maxPageBytes = kSourcePageChars * elemSize;
      std::vector<char> scratch(
          mozilla::Compression::LZ4::maxCompressedSize(maxPageBytes));
      compBuf.reserve((payload->length * elemSize) / 3);
      bool ok = true;
      for (size_t p = 0; p < numPages; p++) {
        size_t startChar = p * kSourcePageChars;
        size_t chars = std::min(kSourcePageChars, payload->length - startChar);
        size_t inBytes = chars * elemSize;
        size_t written = mozilla::Compression::LZ4::compress(
            base + startChar * elemSize, inBytes, scratch.data());
        if (!written) {
          ok = false;
          break;
        }
        compBuf.insert(compBuf.end(),
                       reinterpret_cast<const uint8_t*>(scratch.data()),
                       reinterpret_cast<const uint8_t*>(scratch.data()) +
                           written);
        offsets[p + 1] = uint32_t(compBuf.size());
      }
      if (!ok || compBuf.size() >= payload->byteLength()) {
        compBuf.clear();
        offsets.clear();
      } else {
        compBuf.shrink_to_fit();
      }
    }

    raw1.reset();
    raw2.reset();

    std::unique_lock<std::mutex> lock(payload->mutex);
    if (payload->multiIsolate) {
      ClearCompressedLocked(payload.get());
      payload->compressionScheduled = false;
      return;
    }
    if (payload->compressed.empty() && !compBuf.empty()) {
      gSourceCompressedBytes.fetch_add(int64_t(compBuf.size()),
                                       std::memory_order_relaxed);
      payload->compressed = std::move(compBuf);
      payload->pageOffsets = std::move(offsets);
    }
    if (payload->compressed.empty()) {
      payload->compressionScheduled = false;
      return;
    }
    v8::Isolate* isolate = payload->boundIsolate;
    lock.unlock();

    if (isolate && PostToAttachedIsolate(
                       CurrentPlatform(), isolate,
                       std::make_unique<DropSourceRawTask>(payload))) {
      return;
    }
    lock.lock();
    DropRawIfColdLocked(payload.get());
    if ((payload->raw1 || payload->raw2) && !payload->compressionScheduled) {
      ClearCompressedLocked(payload.get());
    }
  }

 private:
  std::weak_ptr<SourcePayload> mPayload;
};

void ScheduleColdCompression(const std::shared_ptr<SourcePayload>& aPayload,
                             uint64_t aDelayMs) {
  if (!aPayload || aPayload->byteLength() < kMinCompressSourceBytes) {
    return;
  }
  v8::Platform* platform = CurrentPlatform();
  if (!platform) {
    return;
  }
  if (aPayload->compressionScheduled) {
    return;
  }
  aPayload->compressionScheduled = true;
  platform->PostDelayedTaskOnWorkerThread(
      v8::TaskPriority::kBestEffort,
      std::make_unique<CompressSourceTask>(aPayload),
      double(aDelayMs) / 1000.0);
}

std::shared_ptr<const std::string> EnsureRaw1Locked(
    const std::shared_ptr<SourcePayload>& aPayload) {
  aPayload->lastAccessTick.store(GetTickCount64(), std::memory_order_relaxed);
  if (aPayload->raw1) {
    return aPayload->raw1;
  }
  auto inflated = std::make_shared<std::string>(aPayload->length, '\0');
  size_t numPages =
      (aPayload->length + kSourcePageChars - 1) / kSourcePageChars;
  for (size_t p = 0; p < numPages; p++) {
    size_t startChar = p * kSourcePageChars;
    size_t chars = std::min(kSourcePageChars, aPayload->length - startChar);
    uint32_t cStart = aPayload->pageOffsets[p];
    uint32_t cEnd = aPayload->pageOffsets[p + 1];
    size_t outBytes = 0;
    bool ok = mozilla::Compression::LZ4::decompress(
        reinterpret_cast<const char*>(aPayload->compressed.data() + cStart),
        cEnd - cStart, inflated->data() + startChar, chars, &outBytes);
    MOZ_RELEASE_ASSERT(ok && outBytes == chars);
  }
  gPageDecompressions.fetch_add(numPages, std::memory_order_relaxed);
  gSourceRawBytes.fetch_add(int64_t(inflated->size()),
                            std::memory_order_relaxed);
  ClearCompressedLocked(aPayload.get());
  aPayload->raw1 = inflated;
  aPayload->compressionScheduled = false;
  LogSourceTelemetry("raw_inflated");
  ScheduleColdCompression(aPayload, SourceColdDelayMs());
  return inflated;
}

std::shared_ptr<const std::u16string> EnsureRaw2Locked(
    const std::shared_ptr<SourcePayload>& aPayload) {
  aPayload->lastAccessTick.store(GetTickCount64(), std::memory_order_relaxed);
  if (aPayload->raw2) {
    return aPayload->raw2;
  }
  auto inflated = std::make_shared<std::u16string>(aPayload->length, u'\0');
  size_t numPages =
      (aPayload->length + kSourcePageChars - 1) / kSourcePageChars;
  char* dstBase = reinterpret_cast<char*>(inflated->data());
  for (size_t p = 0; p < numPages; p++) {
    size_t startChar = p * kSourcePageChars;
    size_t bytes =
        std::min(kSourcePageChars, aPayload->length - startChar) *
        sizeof(char16_t);
    uint32_t cStart = aPayload->pageOffsets[p];
    uint32_t cEnd = aPayload->pageOffsets[p + 1];
    size_t outBytes = 0;
    bool ok = mozilla::Compression::LZ4::decompress(
        reinterpret_cast<const char*>(aPayload->compressed.data() + cStart),
        cEnd - cStart, dstBase + startChar * sizeof(char16_t), bytes,
        &outBytes);
    MOZ_RELEASE_ASSERT(ok && outBytes == bytes);
  }
  gPageDecompressions.fetch_add(numPages, std::memory_order_relaxed);
  gSourceRawBytes.fetch_add(int64_t(inflated->size() * sizeof(char16_t)),
                            std::memory_order_relaxed);
  ClearCompressedLocked(aPayload.get());
  aPayload->raw2 = inflated;
  aPayload->compressionScheduled = false;
  LogSourceTelemetry("raw_inflated");
  ScheduleColdCompression(aPayload, SourceColdDelayMs());
  return inflated;
}

bool ReadPayloadSliceOneByte(const std::shared_ptr<SourcePayload>& aPayload,
                             size_t aOffset, size_t aCount, char* aOut) {
  if (!aPayload || !aPayload->oneByte || aOffset + aCount > aPayload->length) {
    return false;
  }
  if (!aCount) {
    return true;
  }
  std::lock_guard<std::mutex> lock(aPayload->mutex);
  if (aPayload->raw1) {
    memcpy(aOut, aPayload->raw1->data() + aOffset, aCount);
    return true;
  }
  if (aPayload->compressed.empty()) {
    return false;
  }
  std::vector<char> pageBuf;
  size_t pos = 0;
  while (pos < aCount) {
    size_t absIdx = aOffset + pos;
    size_t pageIdx = absIdx / kSourcePageChars;
    size_t inPageOff = absIdx % kSourcePageChars;
    size_t pageChars =
        std::min(kSourcePageChars, aPayload->length - pageIdx * kSourcePageChars);
    size_t take = std::min(aCount - pos, pageChars - inPageOff);
    size_t needed = inPageOff + take;
    if (pageBuf.size() < needed) {
      pageBuf.resize(needed);
    }
    uint32_t cStart = aPayload->pageOffsets[pageIdx];
    uint32_t cEnd = aPayload->pageOffsets[pageIdx + 1];
    size_t outBytes = 0;
    if (!mozilla::Compression::LZ4::decompressPartial(
            reinterpret_cast<const char*>(aPayload->compressed.data() + cStart),
            cEnd - cStart, pageBuf.data(), needed, &outBytes) ||
        outBytes < needed) {
      return false;
    }
    gPageDecompressions.fetch_add(1, std::memory_order_relaxed);
    memcpy(aOut + pos, pageBuf.data() + inPageOff, take);
    pos += take;
  }
  LogSourceTelemetry("slice_read");
  return true;
}

bool ReadPayloadSliceTwoByte(const std::shared_ptr<SourcePayload>& aPayload,
                             size_t aOffset, size_t aCount, char16_t* aOut) {
  if (!aPayload || aPayload->oneByte || aOffset + aCount > aPayload->length) {
    return false;
  }
  if (!aCount) {
    return true;
  }
  std::lock_guard<std::mutex> lock(aPayload->mutex);
  if (aPayload->raw2) {
    memcpy(aOut, aPayload->raw2->data() + aOffset, aCount * sizeof(char16_t));
    return true;
  }
  if (aPayload->compressed.empty()) {
    return false;
  }
  std::vector<char> pageBuf;
  size_t pos = 0;
  while (pos < aCount) {
    size_t absIdx = aOffset + pos;
    size_t pageIdx = absIdx / kSourcePageChars;
    size_t inPageOff = absIdx % kSourcePageChars;
    size_t pageChars =
        std::min(kSourcePageChars, aPayload->length - pageIdx * kSourcePageChars);
    size_t take = std::min(aCount - pos, pageChars - inPageOff);
    size_t neededBytes = (inPageOff + take) * sizeof(char16_t);
    if (pageBuf.size() < neededBytes) {
      pageBuf.resize(neededBytes);
    }
    uint32_t cStart = aPayload->pageOffsets[pageIdx];
    uint32_t cEnd = aPayload->pageOffsets[pageIdx + 1];
    size_t outBytes = 0;
    if (!mozilla::Compression::LZ4::decompressPartial(
            reinterpret_cast<const char*>(aPayload->compressed.data() + cStart),
            cEnd - cStart, pageBuf.data(), neededBytes, &outBytes) ||
        outBytes < neededBytes) {
      return false;
    }
    gPageDecompressions.fetch_add(1, std::memory_order_relaxed);
    memcpy(aOut + pos, pageBuf.data() + inPageOff * sizeof(char16_t),
           take * sizeof(char16_t));
    pos += take;
  }
  LogSourceTelemetry("slice_read");
  return true;
}

class UncachedOneByteSourceResource;
class UncachedTwoByteSourceResource;
std::mutex gUncachedResourceLock;
std::unordered_set<const v8::String::ExternalOneByteStringResource*>
    gUncachedOneByteResources;
std::unordered_set<const v8::String::ExternalStringResource*>
    gUncachedTwoByteResources;

class UncachedOneByteSourceResource final
    : public v8::String::ExternalOneByteStringResource {
 public:
  UncachedOneByteSourceResource(std::shared_ptr<SourcePayload> aPayload,
                                v8::Isolate* aIsolate)
      : mPayload(std::move(aPayload)) {
    {
      std::lock_guard<std::mutex> rlock(gUncachedResourceLock);
      gUncachedOneByteResources.insert(this);
    }
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    if (!mPayload->boundIsolate) {
      mPayload->boundIsolate = aIsolate;
    } else if (mPayload->boundIsolate != aIsolate) {
      mPayload->multiIsolate = true;
      ClearCompressedLocked(mPayload.get());
    }
    if (!mPayload->multiIsolate) {
      ScheduleColdCompression(mPayload, SourceColdDelayMs());
    }
  }

  ~UncachedOneByteSourceResource() override {
    std::lock_guard<std::mutex> rlock(gUncachedResourceLock);
    gUncachedOneByteResources.erase(this);
  }

  const std::shared_ptr<SourcePayload>& payload() const { return mPayload; }

  bool IsCacheable() const override { return false; }

  const char* data() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    return EnsureRaw1Locked(mPayload)->data();
  }

  size_t length() const override { return mPayload->length; }

  size_t EstimateMemoryUsage() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    size_t total = mPayload->compressed.size();
    if (mPayload->raw1) {
      total += mPayload->raw1->size();
    }
    return total;
  }

 protected:
  void Lock() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    if (mPayload->lockDepth.fetch_add(1, std::memory_order_acq_rel) == 0) {
      mPayload->lockedRaw1 = EnsureRaw1Locked(mPayload);
    }
  }

  void Unlock() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    if (mPayload->lockDepth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      mPayload->lockedRaw1.reset();
    }
  }

 private:
  std::shared_ptr<SourcePayload> mPayload;
};

class UncachedTwoByteSourceResource final
    : public v8::String::ExternalStringResource {
 public:
  UncachedTwoByteSourceResource(std::shared_ptr<SourcePayload> aPayload,
                                v8::Isolate* aIsolate)
      : mPayload(std::move(aPayload)) {
    {
      std::lock_guard<std::mutex> rlock(gUncachedResourceLock);
      gUncachedTwoByteResources.insert(this);
    }
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    if (!mPayload->boundIsolate) {
      mPayload->boundIsolate = aIsolate;
    } else if (mPayload->boundIsolate != aIsolate) {
      mPayload->multiIsolate = true;
      ClearCompressedLocked(mPayload.get());
    }
    if (!mPayload->multiIsolate) {
      ScheduleColdCompression(mPayload, SourceColdDelayMs());
    }
  }

  ~UncachedTwoByteSourceResource() override {
    std::lock_guard<std::mutex> rlock(gUncachedResourceLock);
    gUncachedTwoByteResources.erase(this);
  }

  const std::shared_ptr<SourcePayload>& payload() const { return mPayload; }

  bool IsCacheable() const override { return false; }

  const uint16_t* data() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    return reinterpret_cast<const uint16_t*>(
        EnsureRaw2Locked(mPayload)->data());
  }

  size_t length() const override { return mPayload->length; }

  size_t EstimateMemoryUsage() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    size_t total = mPayload->compressed.size();
    if (mPayload->raw2) {
      total += mPayload->raw2->size() * sizeof(char16_t);
    }
    return total;
  }

 protected:
  void Lock() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    if (mPayload->lockDepth.fetch_add(1, std::memory_order_acq_rel) == 0) {
      mPayload->lockedRaw2 = EnsureRaw2Locked(mPayload);
    }
  }

  void Unlock() const override {
    std::lock_guard<std::mutex> lock(mPayload->mutex);
    if (mPayload->lockDepth.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      mPayload->lockedRaw2.reset();
    }
  }

 private:
  std::shared_ptr<SourcePayload> mPayload;
};

bool ReadOneByteSourceResourceSlice(
    const v8::String::ExternalOneByteStringResource* aRes, size_t aOffset,
    size_t aLength, uint8_t* aDst) {
  std::shared_ptr<SourcePayload> payload;
  {
    std::lock_guard<std::mutex> rlock(gUncachedResourceLock);
    if (!gUncachedOneByteResources.count(aRes)) {
      return false;
    }
    payload = static_cast<const UncachedOneByteSourceResource*>(aRes)->payload();
  }
  return ReadPayloadSliceOneByte(payload, aOffset, aLength,
                                 reinterpret_cast<char*>(aDst));
}

bool ReadTwoByteSourceResourceSlice(
    const v8::String::ExternalStringResource* aRes, size_t aOffset,
    size_t aLength, uint16_t* aDst) {
  std::shared_ptr<SourcePayload> payload;
  {
    std::lock_guard<std::mutex> rlock(gUncachedResourceLock);
    if (!gUncachedTwoByteResources.count(aRes)) {
      return false;
    }
    payload = static_cast<const UncachedTwoByteSourceResource*>(aRes)->payload();
  }
  return ReadPayloadSliceTwoByte(payload, aOffset, aLength,
                                 reinterpret_cast<char16_t*>(aDst));
}

void EnsureSliceReadersInstalled() {
  static std::once_flag sOnce;
  std::call_once(sOnce, [] {
    v8::vge::SetExternalSourceSliceReaders(ReadOneByteSourceResourceSlice,
                                           ReadTwoByteSourceResourceSlice);
  });
}

}

SharedSource SharedSource::FromLatin1(std::string&& aLatin1) {
  if (aLatin1.empty()) {
    return SharedSource();
  }
  auto payload = std::make_shared<SourcePayload>();
  payload->length = aLatin1.size();
  payload->oneByte = true;
  payload->lastAccessTick.store(GetTickCount64(), std::memory_order_relaxed);
  gSourceRawBytes.fetch_add(int64_t(aLatin1.size()), std::memory_order_relaxed);
  payload->raw1 = std::make_shared<const std::string>(std::move(aLatin1));
  std::lock_guard<std::mutex> lock(payload->mutex);
  ScheduleColdCompression(payload, SourceColdDelayMs());
  return SharedSource(std::move(payload));
}

SharedSource SharedSource::FromUtf8(const char* aUtf8, size_t aLength) {
  if (!aUtf8 || !aLength) {
    return SharedSource();
  }
  if (mozilla::IsAscii(mozilla::Span(aUtf8, aLength))) {
    std::string latin1(aUtf8, aLength);
    return FromLatin1(std::move(latin1));
  }
  std::u16string utf16 = Utf16FromUtf8(aUtf8, aLength);
  return FromUtf16(utf16.data(), utf16.size());
}

SharedSource SharedSource::FromUtf16(const char16_t* aChars, size_t aLength) {
  if (!aChars || !aLength) {
    return SharedSource();
  }
  auto span = mozilla::Span<const char16_t>(aChars, aLength);
  if (mozilla::IsUtf16Latin1(span)) {
    std::string latin1(aLength, '\0');
    mozilla::LossyConvertUtf16toLatin1(
        span, mozilla::Span<char>(latin1.data(), latin1.size()));
    return FromLatin1(std::move(latin1));
  }
  auto payload = std::make_shared<SourcePayload>();
  payload->length = aLength;
  payload->oneByte = false;
  payload->lastAccessTick.store(GetTickCount64(), std::memory_order_relaxed);
  gSourceRawBytes.fetch_add(int64_t(aLength * sizeof(char16_t)),
                            std::memory_order_relaxed);
  payload->raw2 = std::make_shared<const std::u16string>(aChars, aLength);
  std::lock_guard<std::mutex> lock(payload->mutex);
  ScheduleColdCompression(payload, SourceColdDelayMs());
  return SharedSource(std::move(payload));
}

SharedSource& SharedSource::operator=(std::u16string aText) {
  if (aText.empty()) {
    mPayload.reset();
    return *this;
  }
  auto span = mozilla::Span<const char16_t>(aText.data(), aText.size());
  if (mozilla::IsUtf16Latin1(span)) {
    std::string latin1(aText.size(), '\0');
    mozilla::LossyConvertUtf16toLatin1(
        span, mozilla::Span<char>(latin1.data(), latin1.size()));
    *this = FromLatin1(std::move(latin1));
    return *this;
  }
  auto payload = std::make_shared<SourcePayload>();
  payload->length = aText.size();
  payload->oneByte = false;
  payload->lastAccessTick.store(GetTickCount64(), std::memory_order_relaxed);
  gSourceRawBytes.fetch_add(int64_t(aText.size() * sizeof(char16_t)),
                            std::memory_order_relaxed);
  payload->raw2 = std::make_shared<const std::u16string>(std::move(aText));
  std::lock_guard<std::mutex> lock(payload->mutex);
  ScheduleColdCompression(payload, SourceColdDelayMs());
  mPayload = std::move(payload);
  return *this;
}

size_t SharedSource::size() const { return mPayload ? mPayload->length : 0; }

bool SharedSource::empty() const {
  return !mPayload || mPayload->length == 0;
}

bool SharedSource::isOneByte() const {
  return !mPayload || mPayload->oneByte;
}

size_t SharedSource::residentBytes() const {
  if (!mPayload) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(mPayload->mutex);
  size_t bytes = mPayload->compressed.capacity() +
                 mPayload->pageOffsets.capacity() * sizeof(uint32_t);
  if (mPayload->raw1) {
    bytes += mPayload->raw1->capacity();
  }
  if (mPayload->raw2) {
    bytes += mPayload->raw2->capacity() * sizeof(char16_t);
  }
  return bytes;
}

std::shared_ptr<const std::string> SharedSource::pinOneByte() const {
  if (!mPayload || !mPayload->oneByte) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(mPayload->mutex);
  return EnsureRaw1Locked(mPayload);
}

std::shared_ptr<const std::u16string> SharedSource::pinTwoByte() const {
  if (!mPayload || mPayload->oneByte) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(mPayload->mutex);
  return EnsureRaw2Locked(mPayload);
}

bool SharedSource::readSliceOneByte(size_t aOffset, size_t aCount,
                                    char* aOut) const {
  return ReadPayloadSliceOneByte(mPayload, aOffset, aCount, aOut);
}

bool SharedSource::readSliceTwoByte(size_t aOffset, size_t aCount,
                                    char16_t* aOut) const {
  return ReadPayloadSliceTwoByte(mPayload, aOffset, aCount, aOut);
}

std::u16string SharedSource::copyUtf16() const {
  if (!mPayload || !mPayload->length) {
    return std::u16string();
  }
  if (mPayload->oneByte) {
    auto s = pinOneByte();
    std::u16string out(s->size(), u'\0');
    const auto* bytes = reinterpret_cast<const uint8_t*>(s->data());
    for (size_t i = 0; i < s->size(); i++) {
      out[i] = bytes[i];
    }
    return out;
  }
  return *pinTwoByte();
}

std::string SharedSource::toUtf8() const {
  if (!mPayload || !mPayload->length) {
    return std::string();
  }
  if (mPayload->oneByte) {
    auto s = pinOneByte();
    auto span = mozilla::Span(s->data(), s->size());
    if (mozilla::IsAscii(span)) {
      return *s;
    }
    size_t utf8Len = s->size();
    for (unsigned char c : *s) {
      utf8Len += (c >= 0x80);
    }
    std::string out(utf8Len, '\0');
    mozilla::ConvertLatin1toUtf8Partial(
        span, mozilla::Span<char>(out.data(), out.size()));
    return out;
  }
  auto s = pinTwoByte();
  return Utf8FromUtf16(s->data(), s->size());
}

SourceTelemetry GetSourceTelemetry() {
  SourceTelemetry t;
  t.helperIsolatesCreated =
      gHelperIsolatesCreated.load(std::memory_order_relaxed);
  t.streamedCompiles = gStreamedCompiles.load(std::memory_order_relaxed);
  t.coldCompressions = gColdCompressions.load(std::memory_order_relaxed);
  t.pageDecompressions = gPageDecompressions.load(std::memory_order_relaxed);
  t.rawBytes = gSourceRawBytes.load(std::memory_order_relaxed);
  t.compressedBytes = gSourceCompressedBytes.load(std::memory_order_relaxed);
  return t;
}

void NoteHelperIsolateCreated() {
  gHelperIsolatesCreated.fetch_add(1, std::memory_order_relaxed);
  LogSourceTelemetry("helper_isolate_created");
}

void NoteStreamedCompile() {
  gStreamedCompiles.fetch_add(1, std::memory_order_relaxed);
  LogSourceTelemetry("streamed_compile");
}

v8::Local<v8::String> V8Source(v8::Isolate* aIsolate,
                               const SharedSource& aSource) {
  if (aSource.empty()) {
    return v8::String::Empty(aIsolate);
  }
  EnsureSliceReadersInstalled();
  if (aSource.isOneByte()) {
    if (aSource.size() >= kMinimumExternalSource) {
      auto* resource =
          new UncachedOneByteSourceResource(aSource.payload(), aIsolate);
      v8::Local<v8::String> external;
      if (v8::String::NewExternalOneByte(aIsolate, resource).ToLocal(&external)) {
        return external;
      }
      delete resource;
      return v8::String::Empty(aIsolate);
    }
    auto s = aSource.pinOneByte();
    v8::Local<v8::String> out;
    if (v8::String::NewFromOneByte(
            aIsolate, reinterpret_cast<const uint8_t*>(s->data()),
            v8::NewStringType::kNormal, int(s->size()))
            .ToLocal(&out)) {
      return out;
    }
    return v8::String::Empty(aIsolate);
  }
  if (aSource.size() >= kMinimumExternalSource) {
    auto* resource =
        new UncachedTwoByteSourceResource(aSource.payload(), aIsolate);
    v8::Local<v8::String> external;
    if (v8::String::NewExternalTwoByte(aIsolate, resource).ToLocal(&external)) {
      return external;
    }
    delete resource;
    return v8::String::Empty(aIsolate);
  }
  auto s = aSource.pinTwoByte();
  return V8String(aIsolate, s->data(), s->size());
}

v8::Local<v8::String> V8String(v8::Isolate* aIsolate, const char* aUtf8) {
  return V8String(aIsolate, aUtf8, aUtf8 ? strlen(aUtf8) : 0);
}

v8::Local<v8::String> V8String(v8::Isolate* aIsolate, const char* aUtf8,
                               size_t aLength) {
  if (!aUtf8) {
    return v8::String::Empty(aIsolate);
  }
  v8::Local<v8::String> out;
  if (!v8::String::NewFromUtf8(aIsolate, aUtf8, v8::NewStringType::kNormal,
                               int(aLength))
           .ToLocal(&out)) {
    return v8::String::Empty(aIsolate);
  }
  return out;
}

v8::Local<v8::String> V8String(v8::Isolate* aIsolate, const char16_t* aChars,
                               size_t aLength) {
  v8::Local<v8::String> out;
  if (!v8::String::NewFromTwoByte(aIsolate,
                                  reinterpret_cast<const uint16_t*>(aChars),
                                  v8::NewStringType::kNormal, int(aLength))
           .ToLocal(&out)) {
    return v8::String::Empty(aIsolate);
  }
  return out;
}

std::string Utf8Of(v8::Isolate* aIsolate, v8::Local<v8::Value> aValue) {
  if (aValue.IsEmpty() || aValue->IsUndefined() || aValue->IsNull()) {
    return std::string();
  }
  v8::String::Utf8Value utf8(aIsolate, aValue);
  return *utf8 ? std::string(*utf8, utf8.length()) : std::string();
}

std::u16string Utf16Of(v8::Isolate* aIsolate, v8::Local<v8::Value> aValue) {
  if (aValue.IsEmpty() || aValue->IsUndefined() || aValue->IsNull()) {
    return std::u16string();
  }
  v8::String::Value chars(aIsolate, aValue);
  return *chars ? std::u16string(reinterpret_cast<const char16_t*>(*chars),
                                 chars.length())
                : std::u16string();
}

std::u16string Utf16FromUtf8(const char* aUtf8, size_t aLength) {
  std::u16string out;
  if (!aLength) {
    return out;
  }
  int count = MultiByteToWideChar(CP_UTF8, 0, aUtf8, int(aLength), nullptr, 0);
  out.resize(size_t(count));
  MultiByteToWideChar(CP_UTF8, 0, aUtf8, int(aLength),
                      reinterpret_cast<wchar_t*>(out.data()), count);
  return out;
}

std::string Utf8FromUtf16(const char16_t* aChars, size_t aLength) {
  std::string out;
  if (!aLength) {
    return out;
  }
  const wchar_t* wide = reinterpret_cast<const wchar_t*>(aChars);
  int count = WideCharToMultiByte(CP_UTF8, 0, wide, int(aLength), nullptr, 0,
                                  nullptr, nullptr);
  out.resize(size_t(count));
  WideCharToMultiByte(CP_UTF8, 0, wide, int(aLength), out.data(), count,
                      nullptr, nullptr);
  return out;
}

JSString* NewJSStringUtf8(JSContext* aCx, const char* aUtf8) {
  v8::HandleScope scope(aCx->isolate);
  return StringFromV8(aCx, V8String(aCx->isolate, aUtf8));
}

JSString* NewJSStringUtf16(JSContext* aCx, const std::u16string& aText) {
  v8::HandleScope scope(aCx->isolate);
  return StringFromV8(aCx, V8String(aCx->isolate, aText.data(), aText.size()));
}

JSString* NewJSStringFromSource(JSContext* aCx, const SharedSource& aSource) {
  v8::HandleScope scope(aCx->isolate);
  return StringFromV8(aCx, V8Source(aCx->isolate, aSource));
}

void FillScriptData(JSContext* aCx, ScriptData* aData,
                    const JS::ReadOnlyCompileOptions& aOptions) {
  aData->realm = aCx->realm();
  if (aOptions.filename()) {
    aData->filename = aOptions.filename().c_str();
  }
  if (aOptions.introducerFilename()) {
    aData->introducerFilename = aOptions.introducerFilename().c_str();
  }
  if (aOptions.sourceMapURL()) {
    aData->sourceMapURL = aOptions.sourceMapURL();
  }
  aData->introductionType = aOptions.introductionType;
  aData->lineno = aOptions.lineno;
  aData->column = aOptions.column.oneOriginValue();
  aData->mutedErrors = aOptions.mutedErrors();
  aData->nonSyntacticScope = aOptions.nonSyntacticScope;
  aData->noScriptRval = aOptions.noScriptRval;
  aData->hideFromDebugger =
      JS::InstantiateOptions(aOptions).hideScriptFromDebugger;
}

v8::ScriptOrigin OriginFor(v8::Isolate* aIsolate, const ScriptData* aData,
                           bool aIsModule) {
  // V8's CompilationCacheScript compares host_defined_options element-by-element
  // (ScriptCacheKey::IsMatch) for BOTH classic scripts and ES modules. Keep
  // host_defined_options constant so identical scripts/modules reuse compiled
  // bytecode and JIT tiers across iframes; ImportDynamically resolves the exact
  // referrer via the active V8 stack frame's (scriptId, realm).
  v8::Local<v8::PrimitiveArray> hostDefined =
      v8::PrimitiveArray::New(aIsolate, 1);
  hostDefined->Set(aIsolate, 0, v8::Integer::New(aIsolate, aIsModule ? 2 : 1));
  v8::Local<v8::Value> sourceMap;
  if (!aData->sourceMapURL.empty()) {
    sourceMap = V8String(aIsolate, aData->sourceMapURL.data(),
                         aData->sourceMapURL.size());
  }
  return v8::ScriptOrigin(
      V8String(aIsolate, aData->filename.c_str()),
      int(aData->lineno) - 1, int(aData->column) - 1, !aData->mutedErrors, -1,
      sourceMap, false, false, aIsModule, hostDefined);
}

bool ValidateFilename(JSContext* aCx, const char* aFilename,
                      bool aSkipValidation) {
  if (!gFilenameValidationCallback || !aFilename || aSkipValidation) {
    return true;
  }
  if (gFilenameValidationCallback(aCx, aFilename)) {
    return true;
  }
  const char* name = aFilename;
  if (!mozilla::IsUtf8(mozilla::MakeStringSpan(aFilename))) {
    name = "(invalid UTF-8 filename)";
  }
  ThrowNumberedError(aCx, js::GetErrorMessage, nullptr, JSMSG_UNSAFE_FILENAME,
                     name);
  return false;
}

JSScript* CompileScriptSource(JSContext* aCx,
                              const JS::ReadOnlyCompileOptions& aOptions,
                              SharedSource&& aSource,
                              v8::ScriptCompiler::CachedData* aCache) {
  EnsureIsolateSetup(aCx);
  DrainGraveyard();
  if (!ValidateFilename(aCx, aOptions.filename().c_str(),
                        JS::InstantiateOptions(aOptions).skipFilenameValidation)) {
    delete aCache;
    return nullptr;
  }
  AutoV8 scope(aCx);
  v8::Isolate* isolate = aCx->isolate;
  ScriptData* data = new ScriptData();
  FillScriptData(aCx, data, aOptions);
  data->source = std::move(aSource);
  NewReferrerId(data);
  v8::ScriptCompiler::Source source(
      V8Source(isolate, data->source),
      OriginFor(isolate, data, false), aCache);
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::UnboundScript> unbound;
  if (!v8::ScriptCompiler::CompileUnboundScript(
           isolate, &source,
           aCache ? v8::ScriptCompiler::kConsumeCodeCache
                  : v8::ScriptCompiler::kNoCompileOptions)
           .ToLocal(&unbound)) {
    MaybeReleaseScriptData(data);
    ReportPending(aCx, tryCatch);
    return nullptr;
  }
  data->unbound.Reset(isolate, unbound);
  LinkCompiledScript(isolate, data, v8::vge::ScriptHostDefinedOptions(unbound));
  RegisterV8ScriptId(data, unbound->GetId());
  return NewScriptCell(aCx, data);
}

JSScript* CompileScriptText(JSContext* aCx,
                            const JS::ReadOnlyCompileOptions& aOptions,
                            std::u16string&& aSource,
                            v8::ScriptCompiler::CachedData* aCache) {
  SharedSource src;
  src = std::move(aSource);
  return CompileScriptSource(aCx, aOptions, std::move(src), aCache);
}

bool ExecuteScriptCell(JSContext* aCx, JSScript* aScript,
                       const std::vector<JSObject*>& aChain,
                       JSObject* aJsmEnvironment,
                       JS::MutableHandleValue aRval) {
  EnsureIsolateSetup(aCx);
  DrainGraveyard();
  ScriptData* data = ScriptDataOf(aScript);
  AutoV8 scope(aCx);
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Context> context = scope.context();
  v8::TryCatch tryCatch(isolate);
  aRval.setUndefined();
  if (aChain.empty() && !aJsmEnvironment) {
    v8::Local<v8::Value> result;
    if (!data->unbound.IsEmpty()) {
      v8::Local<v8::Script> script =
          data->unbound.Get(isolate)->BindToCurrentContext();
      if (!script->Run(context).ToLocal(&result)) {
        return ReportPending(aCx, tryCatch);
      }
    } else if (!data->function.IsEmpty()) {
      if (!data->function.Get(isolate)
               ->Call(context, context->Global(), 0, nullptr)
               .ToLocal(&result)) {
        return ReportPending(aCx, tryCatch);
      }
    }
    if (!data->noScriptRval) {
      return ValueFromV8(aCx, result, aRval);
    }
    return true;
  }
  std::vector<v8::Local<v8::Object>> extensions;
  if (aJsmEnvironment) {
    extensions.push_back(ToV8(aCx, aJsmEnvironment));
  }
  for (size_t i = aChain.size(); i > 0;) {
    extensions.push_back(ToV8(aCx, aChain[--i]));
  }
  v8::ScriptCompiler::Source source(
      V8Source(isolate, data->source),
      OriginFor(isolate, data, false));
  v8::Local<v8::Function> body;
  if (!v8::ScriptCompiler::CompileFunction(context, &source, 0, nullptr,
                                           extensions.size(),
                                           extensions.data())
           .ToLocal(&body)) {
    return ReportPending(aCx, tryCatch);
  }
  LinkCompiledScript(isolate, data,
                     body->GetScriptOrigin().GetHostDefinedOptions());
  RegisterV8ScriptId(data, body->ScriptId());
  ScriptsContext& state = ContextState(aCx);
  if (aJsmEnvironment) {
    JsmFunction*& entry = gJsmByScriptId[body->ScriptId()];
    if (!entry) {
      entry = new JsmFunction();
    }
    entry->environment.Reset(isolate, extensions[0]);
    entry->environment.SetWeak();
    state.jsmStack.emplace_back(aJsmEnvironment,
                                v8::Global<v8::Value>(isolate, extensions[0]));
  }
  v8::Local<v8::Value> result;
  bool ok =
      body->Call(context, context->Global(), 0, nullptr).ToLocal(&result);
  if (aJsmEnvironment) {
    state.jsmStack.pop_back();
  }
  if (!ok) {
    return ReportPending(aCx, tryCatch);
  }
  return true;
}

JSObject* JsmEnvironmentOfScriptedCaller(JSContext* aCx) {
  v8::HandleScope scope(aCx->isolate);
  v8::Local<v8::StackTrace> trace = v8::StackTrace::CurrentStackTrace(
      aCx->isolate, 64, v8::StackTrace::kScriptId);
  for (int i = 0; i < trace->GetFrameCount(); i++) {
    v8::Local<v8::StackFrame> frame =
        trace->GetFrame(aCx->isolate, uint32_t(i));
    auto it = gJsmByScriptId.find(frame->GetScriptId());
    if (it != gJsmByScriptId.end() && !it->second->environment.IsEmpty()) {
      return ObjectFromV8(aCx, it->second->environment.Get(aCx->isolate));
    }
    if (frame->IsUserJavaScript()) {
      break;
    }
  }
  ScriptsContext& state = ContextState(aCx);
  if (trace->GetFrameCount() == 0 && !state.jsmStack.empty()) {
    return state.jsmStack.back().first;
  }
  return nullptr;
}

const JSClass JSMEnvironmentClass = {
    "JSMEnvironment",
    JSCLASS_HAS_RESERVED_SLOTS(0),
};

}

using namespace vge::jsapi;

void JS::TransitiveCompileOptions::copyPODTransitiveOptions(
    const TransitiveCompileOptions& rhs) {
  mutedErrors_ = rhs.mutedErrors_;
  forceStrictMode_ = rhs.forceStrictMode_;
  alwaysUseFdlibm_ = rhs.alwaysUseFdlibm_;
  skipFilenameValidation_ = rhs.skipFilenameValidation_;
  hideScriptFromDebugger_ = rhs.hideScriptFromDebugger_;
  deferDebugMetadata_ = rhs.deferDebugMetadata_;
  eagerDelazificationStrategy_ = rhs.eagerDelazificationStrategy_;
  selfHostingMode = rhs.selfHostingMode;
  discardSource = rhs.discardSource;
  sourceIsLazy = rhs.sourceIsLazy;
  allowHTMLComments = rhs.allowHTMLComments;
  nonSyntacticScope = rhs.nonSyntacticScope;
  allowRedeclaringExistingLexicalBinding =
      rhs.allowRedeclaringExistingLexicalBinding;
  topLevelAwait = rhs.topLevelAwait;
  borrowBuffer = rhs.borrowBuffer;
  usePinnedBytecode = rhs.usePinnedBytecode;
  prefableOptions_ = rhs.prefableOptions_;
  introductionType = rhs.introductionType;
  introductionLineno = rhs.introductionLineno;
  introductionOffset = rhs.introductionOffset;
  hasIntroductionInfo = rhs.hasIntroductionInfo;
}

void JS::ReadOnlyCompileOptions::copyPODNonTransitiveOptions(
    const ReadOnlyCompileOptions& rhs) {
  lineno = rhs.lineno;
  column = rhs.column;
  scriptSourceOffset = rhs.scriptSourceOffset;
  isRunOnce = rhs.isRunOnce;
  noScriptRval = rhs.noScriptRval;
}

namespace {

char* DuplicateUtf8(const char* aText) {
  size_t length = strlen(aText);
  char* copy = static_cast<char*>(js_malloc(length + 1));
  if (copy) {
    memcpy(copy, aText, length + 1);
  }
  return copy;
}

char16_t* DuplicateUtf16(const char16_t* aText) {
  size_t length = std::char_traits<char16_t>::length(aText);
  char16_t* copy =
      static_cast<char16_t*>(js_malloc((length + 1) * sizeof(char16_t)));
  if (copy) {
    memcpy(copy, aText, (length + 1) * sizeof(char16_t));
  }
  return copy;
}

}

JS::OwningCompileOptions::OwningCompileOptions(JSContext* cx) {}

void JS::OwningCompileOptions::release() {
  js_free(const_cast<char*>(filename_.c_str()));
  js_free(const_cast<char16_t*>(sourceMapURL_));
  js_free(const_cast<char*>(introducerFilename_.c_str()));
  filename_ = JS::ConstUTF8CharsZ();
  sourceMapURL_ = nullptr;
  introducerFilename_ = JS::ConstUTF8CharsZ();
}

JS::OwningCompileOptions::~OwningCompileOptions() { release(); }

size_t JS::OwningCompileOptions::sizeOfExcludingThis(
    mozilla::MallocSizeOf mallocSizeOf) const {
  return mallocSizeOf(filename_.c_str()) + mallocSizeOf(sourceMapURL_) +
         mallocSizeOf(introducerFilename_.c_str());
}

void JS::OwningCompileOptions::steal(JS::OwningCompileOptions&& rhs) {
  release();
  copyPODNonTransitiveOptions(rhs);
  copyPODTransitiveOptions(rhs);
  filename_ = rhs.filename_;
  rhs.filename_ = JS::ConstUTF8CharsZ();
  introducerFilename_ = rhs.introducerFilename_;
  rhs.introducerFilename_ = JS::ConstUTF8CharsZ();
  sourceMapURL_ = rhs.sourceMapURL_;
  rhs.sourceMapURL_ = nullptr;
}

void JS::OwningCompileOptions::steal(JS::OwningDecodeOptions&& rhs) {
  release();
  rhs.copyPODOptionsTo(*this);
  introducerFilename_ = rhs.introducerFilename_;
  rhs.introducerFilename_ = JS::ConstUTF8CharsZ();
}

template <typename ContextT>
bool JS::OwningCompileOptions::copyImpl(ContextT* cx,
                                        const ReadOnlyCompileOptions& rhs) {
  release();
  copyPODNonTransitiveOptions(rhs);
  copyPODTransitiveOptions(rhs);
  if (rhs.filename()) {
    const char* str = DuplicateUtf8(rhs.filename().c_str());
    if (!str) {
      return false;
    }
    filename_ = JS::ConstUTF8CharsZ(str);
  }
  if (rhs.sourceMapURL()) {
    sourceMapURL_ = DuplicateUtf16(rhs.sourceMapURL());
    if (!sourceMapURL_) {
      return false;
    }
  }
  if (rhs.introducerFilename()) {
    const char* str = DuplicateUtf8(rhs.introducerFilename().c_str());
    if (!str) {
      return false;
    }
    introducerFilename_ = JS::ConstUTF8CharsZ(str);
  }
  return true;
}

bool JS::OwningCompileOptions::copy(JSContext* cx,
                                    const ReadOnlyCompileOptions& rhs) {
  if (!copyImpl(cx, rhs)) {
    ReportOutOfMemoryWithStack(cx);
    return false;
  }
  return true;
}

bool JS::OwningCompileOptions::copy(JS::FrontendContext* fc,
                                    const ReadOnlyCompileOptions& rhs) {
  return copyImpl(fc, rhs);
}

JS::CompileOptions::CompileOptions(JSContext* cx) {
  prefableOptions_ = ContextState(cx).options.compileOptions();
  if (JS::Realm* realm = cx->realm()) {
    alwaysUseFdlibm_ = realm->creationOptions.alwaysUseFdlibm();
    discardSource = realm->behaviors.discardSource();
  }
  if (ContextState(cx).options.disableFilenameSecurityChecks()) {
    skipFilenameValidation_ = true;
  }
}

JS::InstantiateOptions::InstantiateOptions() {}

JS::CompileOptions& JS::CompileOptions::setIntroductionInfoToCaller(
    JSContext* cx, const char* introductionType,
    JS::MutableHandle<JSScript*> introductionScript) {
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::StackTrace> trace =
      v8::StackTrace::CurrentStackTrace(cx->isolate, 16);
  for (int i = 0; i < trace->GetFrameCount(); i++) {
    v8::Local<v8::StackFrame> frame =
        trace->GetFrame(cx->isolate, uint32_t(i));
    if (!frame->IsUserJavaScript()) {
      continue;
    }
    ScriptData* data = ScriptDataByV8Id(frame->GetScriptId());
    if (!data) {
      return setIntroductionType(introductionType);
    }
    if (!data->cell) {
      NewScriptCell(cx, data);
    }
    introductionScript.set(data->cell);
    return setIntroductionInfo(data->filename.c_str(), introductionType,
                               uint32_t(frame->GetLineNumber()), 0);
  }
  return setIntroductionType(introductionType);
}

void JS::CompileOptions::warnAboutConflictingDelazification() const {
  fprintf(stderr,
          "WARNING: Parsing Everything Eagerly is already set "
          "and it cannot be disabled by other parsing strategy.\n"
          "The provided strategy is going to be ignored.\n\n"
          "Parse Everything Eagerly might be used by Code Coverage "
          "to ensure that all functions are known when the report is "
          "generated.\n");
}

JS::OwningDecodeOptions::~OwningDecodeOptions() { release(); }

void JS::OwningDecodeOptions::release() {
  js_free(const_cast<char*>(introducerFilename_.c_str()));
  introducerFilename_ = JS::ConstUTF8CharsZ();
}

bool JS::OwningDecodeOptions::copy(JS::FrontendContext* maybeFc,
                                   const JS::ReadOnlyDecodeOptions& rhs) {
  copyPODOptionsFrom(rhs);
  if (rhs.introducerFilename()) {
    const char* str = DuplicateUtf8(rhs.introducerFilename().c_str());
    if (!str) {
      return false;
    }
    introducerFilename_ = JS::ConstUTF8CharsZ(str);
  }
  return true;
}

void JS::OwningDecodeOptions::infallibleCopy(
    const JS::ReadOnlyDecodeOptions& rhs) {
  copyPODOptionsFrom(rhs);
}

size_t JS::OwningDecodeOptions::sizeOfExcludingThis(
    mozilla::MallocSizeOf mallocSizeOf) const {
  return mallocSizeOf(introducerFilename_.c_str());
}

JS::ContextOptions& JS::ContextOptions::setWasmDisablesDenormals() {
  wasmDisablesDenormals_ = true;
  return *this;
}

JS::ContextOptions& JS::ContextOptionsRef(JSContext* cx) {
  return ContextState(cx).options;
}

void JS::SetFilenameValidationCallback(JS::FilenameValidationCallback cb) {
  gFilenameValidationCallback = cb;
}

namespace {

bool ReadFileUtf8(FILE* aFile, std::string* aOut) {
  char buffer[16384];
  size_t count;
  while ((count = fread(buffer, 1, sizeof(buffer), aFile)) > 0) {
    aOut->append(buffer, count);
  }
  return !ferror(aFile);
}

template <typename Unit>
bool EvaluateSource(JSContext* cx, const JS::ReadOnlyCompileOptions& options,
                    JS::SourceText<Unit>& srcBuf, JS::MutableHandleValue rval) {
  EnsureIsolateSetup(cx);
  DrainGraveyard();
  if (!ValidateFilename(cx, options.filename().c_str(),
                        JS::InstantiateOptions(options).skipFilenameValidation)) {
    return false;
  }
  AutoV8 scope(cx);
  v8::Isolate* isolate = cx->isolate;
  ScriptData data;
  FillScriptData(cx, &data, options);
  SharedSource src = SharedSource::FromSourceText(srcBuf);
  v8::ScriptCompiler::Source source(V8Source(isolate, src),
                                    OriginFor(isolate, &data, false));
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Script> script;
  if (!v8::ScriptCompiler::Compile(scope.context(), &source).ToLocal(&script)) {
    return ReportPending(cx, tryCatch);
  }
  v8::Local<v8::Value> result;
  if (!script->Run(scope.context()).ToLocal(&result)) {
    return ReportPending(cx, tryCatch);
  }
  if (options.noScriptRval) {
    rval.setUndefined();
    return true;
  }
  return ValueFromV8(cx, result, rval);
}

template <typename Unit>
JSFunction* CompileFunctionSource(JSContext* cx,
                                  const JS::EnvironmentChain& envChain,
                                  const JS::ReadOnlyCompileOptions& options,
                                  const char* name, unsigned nargs,
                                  const char* const* argnames,
                                  JS::SourceText<Unit>& srcBuf) {
  EnsureIsolateSetup(cx);
  DrainGraveyard();
  if (!ValidateFilename(cx, options.filename().c_str(),
                        JS::InstantiateOptions(options).skipFilenameValidation)) {
    return nullptr;
  }
  AutoV8 scope(cx);
  v8::Isolate* isolate = cx->isolate;
  ScriptData* data = new ScriptData();
  FillScriptData(cx, data, options);
  data->isFunction = true;
  NewReferrerId(data);
  SharedSource src = SharedSource::FromSourceText(srcBuf);
  v8::ScriptCompiler::Source source(V8Source(isolate, src),
                                    OriginFor(isolate, data, false));
  std::vector<v8::Local<v8::String>> arguments;
  for (unsigned i = 0; i < nargs; i++) {
    arguments.push_back(V8String(isolate, argnames[i]));
  }
  std::vector<v8::Local<v8::Object>> extensions;
  for (size_t i = envChain.length(); i > 0;) {
    extensions.push_back(ToV8(cx, envChain.chain()[--i]));
  }
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Function> function;
  if (!v8::ScriptCompiler::CompileFunction(
           scope.context(), &source, arguments.size(), arguments.data(),
           extensions.size(), extensions.data())
           .ToLocal(&function)) {
    MaybeReleaseScriptData(data);
    ReportPending(cx, tryCatch);
    return nullptr;
  }
  if (name) {
    function->SetName(V8String(isolate, name));
  }
  data->source = std::move(src);
  data->function.Reset(isolate, function);
  data->function.SetWeak();
  LinkCompiledScript(isolate, data,
                     function->GetScriptOrigin().GetHostDefinedOptions());
  RegisterV8ScriptId(data, function->ScriptId());
  return reinterpret_cast<JSFunction*>(ObjectFromV8(cx, function));
}

std::vector<JSObject*> ChainVector(const JS::EnvironmentChain& envChain) {
  std::vector<JSObject*> out;
  for (size_t i = 0; i < envChain.length(); i++) {
    out.push_back(envChain.chain()[i]);
  }
  return out;
}

}

JSScript* JS::Compile(JSContext* cx, const ReadOnlyCompileOptions& options,
                      SourceText<char16_t>& srcBuf) {
  return CompileScriptSource(cx, options, SharedSource::FromSourceText(srcBuf),
                             nullptr);
}

JSScript* JS::Compile(JSContext* cx, const ReadOnlyCompileOptions& options,
                      SourceText<mozilla::Utf8Unit>& srcBuf) {
  return CompileScriptSource(cx, options, SharedSource::FromSourceText(srcBuf),
                             nullptr);
}

JSScript* JS::CompileUtf8File(JSContext* cx,
                              const ReadOnlyCompileOptions& options,
                              FILE* file) {
  std::string bytes;
  if (!ReadFileUtf8(file, &bytes)) {
    JS_ReportErrorUTF8(cx, "can't read script file");
    return nullptr;
  }
  SharedSource src = mozilla::IsAscii(mozilla::Span(bytes.data(), bytes.size()))
                         ? SharedSource::FromLatin1(std::move(bytes))
                         : SharedSource::FromUtf8(bytes.data(), bytes.size());
  return CompileScriptSource(cx, options, std::move(src), nullptr);
}

JSScript* JS::CompileUtf8Path(JSContext* cx,
                              const ReadOnlyCompileOptions& optionsArg,
                              const char* filename) {
  std::u16string widePath = Utf16FromUtf8(filename, strlen(filename));
  FILE* file =
      _wfopen(reinterpret_cast<const wchar_t*>(widePath.c_str()), L"rb");
  if (!file) {
    ThrowNumberedError(cx, js::GetErrorMessage, nullptr, JSMSG_CANT_OPEN,
                       filename, strerror(errno));
    return nullptr;
  }
  JS::CompileOptions options(cx, optionsArg);
  options.setFileAndLine(filename, 1);
  JSScript* script = CompileUtf8File(cx, options, file);
  fclose(file);
  return script;
}

bool JS::Evaluate(JSContext* cx, const ReadOnlyCompileOptions& options,
                  SourceText<char16_t>& srcBuf, MutableHandle<Value> rval) {
  return EvaluateSource(cx, options, srcBuf, rval);
}

bool JS::Evaluate(JSContext* cx, const ReadOnlyCompileOptions& options,
                  SourceText<mozilla::Utf8Unit>& srcBuf,
                  MutableHandle<Value> rval) {
  return EvaluateSource(cx, options, srcBuf, rval);
}

JSFunction* JS::CompileFunction(JSContext* cx,
                                const JS::EnvironmentChain& envChain,
                                const ReadOnlyCompileOptions& options,
                                const char* name, unsigned nargs,
                                const char* const* argnames,
                                SourceText<char16_t>& srcBuf) {
  return CompileFunctionSource(cx, envChain, options, name, nargs, argnames,
                               srcBuf);
}

bool JS_ExecuteScript(JSContext* cx, JS::Handle<JSScript*> script,
                      JS::MutableHandle<JS::Value> rval) {
  return ExecuteScriptCell(cx, script, {}, nullptr, rval);
}

bool JS_ExecuteScript(JSContext* cx, JS::Handle<JSScript*> script) {
  JS::Rooted<JS::Value> rval(cx);
  return ExecuteScriptCell(cx, script, {}, nullptr, &rval);
}

bool JS_ExecuteScript(JSContext* cx, const JS::EnvironmentChain& envChain,
                      JS::Handle<JSScript*> script,
                      JS::MutableHandle<JS::Value> rval) {
  return ExecuteScriptCell(cx, script, ChainVector(envChain), nullptr, rval);
}

bool JS_Utf8BufferIsCompilableUnit(JSContext* cx, JS::Handle<JSObject*> obj,
                                   const char* utf8, size_t length) {
  AutoV8 scope(cx);
  v8::Isolate* isolate = cx->isolate;
  v8::ScriptCompiler::Source source(V8String(isolate, utf8, length));
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::UnboundScript> unbound;
  if (v8::ScriptCompiler::CompileUnboundScript(isolate, &source)
          .ToLocal(&unbound)) {
    return true;
  }
  if (tryCatch.Message().IsEmpty()) {
    return true;
  }
  std::string message = Utf8Of(isolate, tryCatch.Message()->Get());
  int end = tryCatch.Message()->GetEndPosition();
  size_t charLen = mozilla::IsAscii(mozilla::Span(utf8, length))
                       ? length
                       : Utf16FromUtf8(utf8, length).size();
  bool atEnd = end >= int(charLen);
  return !(atEnd || message.find("end of input") != std::string::npos ||
           message.find("Unterminated") != std::string::npos);
}

bool JS::UpdateDebugMetadata(JSContext* cx, Handle<JSScript*> script,
                             const InstantiateOptions& options,
                             HandleValue privateValue,
                             HandleString elementAttributeName,
                             HandleScript introScript,
                             HandleScript scriptOrModule) {
  ScriptData* data = ScriptDataOf(script);
  if (!ValidateFilename(cx, data->filename.c_str(),
                        options.skipFilenameValidation)) {
    return false;
  }
  data->hideFromDebugger = options.hideScriptFromDebugger;
  JS::Value value = privateValue;
  if (value.isUndefined()) {
    if (ScriptData* source = ScriptDataOf(scriptOrModule)) {
      value = source->privateValue;
    }
  }
  SetScriptDataPrivate(cx, data, value);
  return true;
}

void JS::SetScriptPrivate(JSScript* script, const JS::Value& value) {
  SetScriptDataPrivate(CurrentContext(), ScriptDataOf(script), value);
}

bool JS::ExecuteInJSMEnvironment(JSContext* cx, Handle<JSScript*> script,
                                 Handle<JSObject*> jsmEnv) {
  JS::Rooted<JS::Value> rval(cx);
  return ExecuteScriptCell(cx, script, {}, jsmEnv, &rval);
}

bool JS::ExecuteInJSMEnvironment(JSContext* cx, Handle<JSScript*> script,
                                 Handle<JSObject*> jsmEnv,
                                 const EnvironmentChain& targetObj) {
  JS::Rooted<JS::Value> rval(cx);
  return ExecuteScriptCell(cx, script, ChainVector(targetObj), jsmEnv, &rval);
}

JSObject* JS::GetJSMEnvironmentOfScriptedCaller(JSContext* cx) {
  return JsmEnvironmentOfScriptedCaller(cx);
}

bool JS::IsJSMEnvironment(JSObject* obj) {
  return JS::GetClass(obj) == &JSMEnvironmentClass;
}

JSObject* JS_ExtensibleLexicalEnvironment(JSObject* obj) { return obj; }

void JS::SetProcessBuildIdOp(JS::BuildIdOp buildIdOp) {
  gBuildIdOp = buildIdOp;
}

namespace {

bool AppendHex(JS::BuildIdCharVector* aBuildId, uint32_t aValue) {
  static const char kDigits[] = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) {
    if (!aBuildId->append(kDigits[(aValue >> shift) & 0xf])) {
      return false;
    }
  }
  return true;
}

}

bool JS::GetOptimizedEncodingBuildId(JS::BuildIdCharVector* buildId) {
  if (!gBuildIdOp || !gBuildIdOp(buildId)) {
    return false;
  }
  return buildId->append("(v8:", 4) &&
         AppendHex(buildId, v8::ScriptCompiler::CachedDataVersionTag()) &&
         buildId->append(')');
}

bool JS::GetScriptTranscodingBuildId(JS::BuildIdCharVector* buildId) {
  if (!gBuildIdOp || !gBuildIdOp(buildId)) {
    return false;
  }
  return buildId->append('-') &&
         buildId->append(sizeof(uintptr_t) == 4 ? '4' : '8') &&
         buildId->append('l') && buildId->append('-') &&
         AppendHex(buildId, v8::ScriptCompiler::CachedDataVersionTag());
}

void JS_SetNativeStackQuota(JSContext* cx,
                            JS::NativeStackSize systemCodeStackSize,
                            JS::NativeStackSize trustedScriptStackSize,
                            JS::NativeStackSize untrustedScriptStackSize) {
  if (!trustedScriptStackSize) {
    trustedScriptStackSize = systemCodeStackSize;
  }
  if (!untrustedScriptStackSize) {
    untrustedScriptStackSize = trustedScriptStackSize;
  }
  ULONG_PTR low = 0;
  ULONG_PTR high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  ScriptsContext& state = ContextState(cx);
  state.stackBase = JS::NativeStackBase(high);
  JS::NativeStackSize sizes[JS::StackKindCount] = {
      systemCodeStackSize, trustedScriptStackSize, untrustedScriptStackSize};
  JS::RootingContext* rc = JS::RootingContext::get(cx);
  for (size_t kind = 0; kind < JS::StackKindCount; kind++) {
    if (sizes[kind] == 0) {
      rc->nativeStackLimit[kind] = JS::NativeStackLimitMax;
    } else {
      JS::NativeStackSize size =
          std::min<JS::NativeStackSize>(sizes[kind], high - low);
      rc->nativeStackLimit[kind] =
          JS::GetNativeStackLimit(state.stackBase, size - 1);
    }
  }
  if (untrustedScriptStackSize) {
    cx->isolate->SetStackLimit(
        uintptr_t(rc->nativeStackLimit[JS::StackForUntrustedScript]));
  }
  EnsureIsolateSetup(cx);
}

JS::NativeStackSize JS::ThreadStackQuotaForSize(size_t stackSize) {
  return JS::NativeStackSize(double(stackSize) * 0.9);
}

void js::SetSourceHook(JSContext* cx,
                       mozilla::UniquePtr<js::SourceHook> hook) {
  ContextState(cx).sourceHook = std::move(hook);
}

void JS::detail::ReportSourceTooLong(JSContext* cx) {
  ThrowNumberedError(cx, js::GetErrorMessage, nullptr, JSMSG_SOURCE_TOO_LONG);
}

JS::Realm* vge::jsapi::RealmOfScript(const JSScript* aScript) {
  ScriptData* data = ScriptDataOf(aScript);
  return data ? data->realm : nullptr;
}

void vge::jsapi::ForgetRealmScripts(JS::Realm* aRealm) {
  std::unordered_set<uint32_t> dead;
  std::vector<ScriptData*> released;
  std::unordered_set<ScriptData*> forgotten;
  for (auto& [id, data] : gReferrers) {
    if (data && data->realm == aRealm) {
      SetScriptDataRealm(data, nullptr);
      dead.insert(id);
      released.push_back(data);
      forgotten.insert(data);
    }
  }
  for (auto it = gScriptsByV8Id.begin(); it != gScriptsByV8Id.end();) {
    ScriptData* data = it->second;
    if (data && (data->realm == aRealm || forgotten.count(data))) {
      SetScriptDataRealm(data, nullptr);
      gRetiredScriptsByV8Id.emplace(it->first, data);
      it = gScriptsByV8Id.erase(it);
    } else {
      ++it;
    }
  }
  if (dead.empty()) {
    return;
  }
  std::vector<ScriptLink*> links;
  for (ScriptLink* link : gScriptLinks) {
    if (dead.count(link->referrerId)) {
      links.push_back(link);
    }
  }
  for (ScriptLink* link : links) {
    gScriptLinks.erase(link);
    link->options.Reset();
    ScriptData* data = gReferrers[link->referrerId];
    MOZ_ASSERT(data->liveV8Scripts > 0);
    data->liveV8Scripts--;
    delete link;
  }
  for (ScriptData* data : released) {
    MaybeReleaseScriptData(data);
  }
}
