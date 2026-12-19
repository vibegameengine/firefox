#include "VgeJsGcInternal.h"
#include "v8-vge.h"
#include "../../runtime/VgeColdMemory.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <thread>

#include "cppgc/heap-statistics.h"

#include "js/MemoryMetrics.h"

namespace vge::jsapi {
void GetWindowRealmInitTimingStats(uint64_t* aCount, double* aTotalMs,
                                   double* aLastMs);
}

namespace vge::jsapi::gc {

namespace {

std::vector<JS::Compartment*> Compartments(JSRuntime* aRuntime) {
  std::vector<JS::Compartment*> out;
  for (JS::Realm* realm : aRuntime->realms) {
    JS::Compartment* comp = JS::GetCompartmentForRealm(realm);
    if (std::find(out.begin(), out.end(), comp) == out.end()) {
      out.push_back(comp);
    }
  }
  return out;
}

class SnapshotIndex {
 public:
  explicit SnapshotIndex(const v8::HeapSnapshot* aSnapshot)
      : mSnapshot(aSnapshot) {
    int count = aSnapshot->GetNodesCount();
    mNodes.reserve(count);
    for (int i = 0; i < count; i++) {
      const v8::HeapGraphNode* node = aSnapshot->GetNode(i);
      mIndex.emplace(node, uint32_t(i));
      mNodes.push_back(node);
    }
  }
  ~SnapshotIndex() { const_cast<v8::HeapSnapshot*>(mSnapshot)->Delete(); }

  int32_t Find(const v8::HeapGraphNode* aNode) const {
    auto it = mIndex.find(aNode);
    return it == mIndex.end() ? -1 : int32_t(it->second);
  }

  const v8::HeapSnapshot* mSnapshot;
  std::vector<const v8::HeapGraphNode*> mNodes;
  std::unordered_map<const v8::HeapGraphNode*, uint32_t> mIndex;
};

void Attribute(JSContext* aCx, SnapshotIndex& aIndex,
               const std::vector<JS::Realm*>& aRealms,
               std::vector<int32_t>& aOwner) {
  v8::HeapProfiler* profiler = aCx->isolate->GetHeapProfiler();
  aOwner.assign(aIndex.mNodes.size(), -1);
  std::vector<uint32_t> frontier;
  for (size_t r = 0; r < aRealms.size(); r++) {
    JSObject* global = aRealms[r]->global;
    if (!global) {
      continue;
    }
    v8::HandleScope scope(aCx->isolate);
    v8::Local<v8::Value> handle = HandleOf(aCx->isolate, JS::GCCellPtr(global));
    if (handle.IsEmpty()) {
      continue;
    }
    const v8::HeapGraphNode* node =
        aIndex.mSnapshot->GetNodeById(profiler->GetObjectId(handle));
    int32_t idx = node ? aIndex.Find(node) : -1;
    if (idx >= 0 && aOwner[idx] < 0) {
      aOwner[idx] = int32_t(r);
      frontier.push_back(uint32_t(idx));
    }
  }
  while (!frontier.empty()) {
    std::vector<uint32_t> next;
    for (uint32_t n : frontier) {
      const v8::HeapGraphNode* node = aIndex.mNodes[n];
      int children = node->GetChildrenCount();
      for (int i = 0; i < children; i++) {
        const v8::HeapGraphEdge* edge = node->GetChild(i);
        if (edge->GetType() == v8::HeapGraphEdge::kWeak) {
          continue;
        }
        int32_t m = aIndex.Find(edge->GetToNode());
        if (m >= 0 && aOwner[m] < 0) {
          aOwner[m] = aOwner[n];
          next.push_back(uint32_t(m));
        }
      }
    }
    frontier = std::move(next);
  }
}

size_t Measure(JSContext* aCx, const v8::HeapSnapshot* snapshot,
               JS::ObjectPrivateVisitor* aOpv,
               const std::vector<JS::Realm*>& aRealms, JS::ZoneStats& aZone,
               JS::RealmStats* aRealmStats) {
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope scope(isolate);
  v8::HeapProfiler* profiler = isolate->GetHeapProfiler();
  if (!snapshot) {
    return 0;
  }
  SnapshotIndex index(snapshot);
  std::vector<int32_t> owner;
  Attribute(aCx, index, aRealms, owner);
  size_t gcThings = 0;
  for (size_t n = 0; n < index.mNodes.size(); n++) {
    const v8::HeapGraphNode* node = index.mNodes[n];
    size_t size = node->GetShallowSize();
    int32_t realmIndex = owner[n] >= 0 ? owner[n] : (aRealms.empty() ? -1 : 0);
    JS::RealmStats* realm = realmIndex >= 0 ? &aRealmStats[realmIndex] : nullptr;
    v8::HeapGraphNode::Type type = node->GetType();
    if (type == v8::HeapGraphNode::kNative && (node->GetId() & 1)) {
      type = v8::HeapGraphNode::kObject;
    }
    switch (type) {
      case v8::HeapGraphNode::kString:
      case v8::HeapGraphNode::kConsString:
      case v8::HeapGraphNode::kSlicedString: {
        v8::Local<v8::String> name = node->GetName();
        if (name->IsOneByte()) {
          aZone.stringInfo.gcHeapLatin1 += size;
        } else {
          aZone.stringInfo.gcHeapTwoByte += size;
        }
        gcThings += size;
        break;
      }
      case v8::HeapGraphNode::kSymbol:
        aZone.symbolsGCHeap += size;
        gcThings += size;
        break;
      case v8::HeapGraphNode::kBigInt:
        aZone.bigIntsGCHeap += size;
        gcThings += size;
        break;
      case v8::HeapGraphNode::kCode:
        aZone.jitCodesGCHeap += size;
        gcThings += size;
        break;
      case v8::HeapGraphNode::kObjectShape:
        aZone.shapeInfo.shapesGCHeapShared += size;
        gcThings += size;
        break;
      case v8::HeapGraphNode::kNative:
        if (realm) {
          realm->classInfo.objectsMallocHeapMisc += size;
        } else {
          aZone.zoneObject += size;
        }
        break;
      case v8::HeapGraphNode::kSynthetic:
        break;
      default: {
        if (!realm) {
          aZone.compartmentObjects += size;
          break;
        }
        realm->classInfo.objectsGCHeap += size;
        gcThings += size;
        break;
      }
    }
  }
  if (aOpv && !aRealms.empty()) {
    auto addPrivate = [&](ObjectCell* aCell) {
      CellRef ref = ObjectRef(aCell);
      if (!ref.HasV8()) {
        return;
      }
      nsISupports* iface = nullptr;
      if (!aOpv->getISupports_(aCell->asObject(), &iface) || !iface) {
        return;
      }
      v8::HandleScope inner(isolate);
      v8::Local<v8::Value> handle = ref.V8(isolate);
      const v8::HeapGraphNode* node =
          snapshot->GetNodeById(profiler->GetObjectId(handle));
      int32_t n = node ? index.Find(node) : -1;
      int32_t realmIndex = n >= 0 && owner[n] >= 0 ? owner[n] : 0;
      aRealmStats[realmIndex].objectsPrivate += aOpv->sizeOfIncludingThis(iface);
    };
    for (ObjectCell* cell : aCx->runtime->objectCells) {
      addPrivate(cell);
    }
    for (Anchor* anchor : aCx->runtime->anchors) {
      if (anchor->Cell() && IsCompactCell(anchor->Cell())) {
        addPrivate(anchor->Cell());
      }
    }
  }
  return gcThings;
}

}

}

using namespace vge::jsapi;
using namespace vge::jsapi::gc;

void JS::ZoneStats::initStrings() {
  isTotals = false;
  allStrings.emplace();
}

void JS::RealmStats::initClasses() {
  isTotals = false;
  allClasses.emplace();
}

JS_PUBLIC_API bool JS::CollectGlobalStats(JS::GlobalStats* gStats) {
  unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  gStats->helperThread.idleThreadCount = threads > 1 ? threads - 1 : 1;
  gStats->helperThread.activeThreadCount = 0;
  return true;
}

JS_PUBLIC_API bool JS::CollectRuntimeStats(JSContext* cx,
                                           JS::RuntimeStats* rtStats,
                                           JS::ObjectPrivateVisitor* opv,
                                           bool anonymize) {
  JSRuntime* rt = cx->runtime;
  const v8::HeapSnapshot* snapshot =
      TakeReportSnapshot(cx, v8::HeapProfiler::HeapSnapshotOptions());
  std::vector<JS::Realm*> realms = rt->realms;
  if (!rtStats->realmStatsVector.reserve(realms.size()) ||
      !rtStats->zoneStatsVector.reserve(1)) {
    return false;
  }
  for (size_t i = 0; i < realms.size(); i++) {
    rtStats->realmStatsVector.infallibleAppend(JS::RealmStats());
  }
  rtStats->zoneStatsVector.infallibleAppend(JS::ZoneStats());
  JS::ZoneStats& zone = rtStats->zoneStatsVector.back();
  size_t gcThings = Measure(cx, snapshot, opv, realms, zone,
                            rtStats->realmStatsVector.begin());

  JS::AutoCheckCannotGC nogc;
  zone.initStrings();
  zone.allStrings.reset();
  rtStats->currZoneStats = &zone;
  rtStats->initExtraZoneStats(rt->zone, &zone, nogc);
  for (size_t i = 0; i < realms.size(); i++) {
    JS::RealmStats& stats = rtStats->realmStatsVector[i];
    stats.initClasses();
    stats.allClasses.reset();
    stats.realmObject += rtStats->mallocSizeOf_(realms[i]);
    rtStats->initExtraRealmStats(realms[i], &stats, nogc);
  }

  v8::HeapStatistics heap;
  cx->isolate->GetHeapStatistics(&heap);
  rtStats->runtime.object = rtStats->mallocSizeOf_(rt);
  rtStats->runtime.contexts = rtStats->mallocSizeOf_(cx);
  rtStats->runtime.temporary = heap.malloced_memory();

  rtStats->zTotals.addSizes(zone);
  for (size_t i = 0; i < realms.size(); i++) {
    rtStats->realmTotals.addSizes(rtStats->realmStatsVector[i]);
  }
  rtStats->gcHeapGCThings = rtStats->zTotals.sizeOfLiveGCThings() +
                            rtStats->realmTotals.sizeOfLiveGCThings();
  size_t total = std::max<size_t>(heap.total_heap_size(), gcThings);
  total = std::max(total, rtStats->gcHeapGCThings);
  rtStats->gcHeapChunkTotal =
      (total + js::gc::ChunkSize - 1) / js::gc::ChunkSize * js::gc::ChunkSize;
  rtStats->gcHeapDecommittedPages = 0;
  rtStats->gcHeapUnusedChunks = 0;
  rtStats->gcHeapChunkAdmin = 0;
  rtStats->gcHeapUnusedArenas =
      rtStats->gcHeapChunkTotal - rtStats->gcHeapGCThings;
  return true;
}

JS_PUBLIC_API bool JS::AddSizeOfTab(JSContext* cx, JS::Zone* zone,
                                    mozilla::MallocSizeOf mallocSizeOf,
                                    JS::ObjectPrivateVisitor* opv,
                                    JS::TabSizes* sizes,
                                    const JS::AutoRequireNoGC& nogc) {
  v8::Isolate* isolate = cx->isolate;
  size_t count = isolate->NumberOfHeapSpaces();
  for (size_t i = 0; i < count; i++) {
    v8::HeapSpaceStatistics stats;
    if (!isolate->GetHeapSpaceStatistics(&stats, i)) {
      continue;
    }
    const char* name = stats.space_name();
    if (strstr(name, "code")) {
      sizes->add(JS::TabSizes::Other, stats.space_used_size());
    } else {
      sizes->add(JS::TabSizes::Objects, stats.space_used_size());
    }
  }
  v8::HeapStatistics heap;
  isolate->GetHeapStatistics(&heap);
  sizes->add(JS::TabSizes::Other, heap.malloced_memory());
  sizes->add(JS::TabSizes::Private, heap.external_memory());
  return true;
}

JS_PUBLIC_API size_t JS::PeakSizeOfTemporary(const JSContext* cx) {
  v8::HeapStatistics heap;
  cx->isolate->GetHeapStatistics(&heap);
  return heap.peak_malloced_memory();
}

JS_PUBLIC_API size_t JS::SystemCompartmentCount(JSContext* cx) {
  size_t n = 0;
  for (JS::Compartment* comp : Compartments(cx->runtime)) {
    if (comp->systemCompartment) {
      n++;
    }
  }
  return n;
}

JS_PUBLIC_API size_t JS::UserCompartmentCount(JSContext* cx) {
  size_t n = 0;
  for (JS::Compartment* comp : Compartments(cx->runtime)) {
    if (!comp->systemCompartment) {
      n++;
    }
  }
  return n;
}

JS_PUBLIC_API size_t JS::SystemRealmCount(JSContext* cx) {
  size_t n = 0;
  for (JS::Realm* realm : cx->runtime->realms) {
    if (realm->isSystem) {
      n++;
    }
  }
  return n;
}

JS_PUBLIC_API size_t JS::UserRealmCount(JSContext* cx) {
  size_t n = 0;
  for (JS::Realm* realm : cx->runtime->realms) {
    if (!realm->isSystem) {
      n++;
    }
  }
  return n;
}

JS_PUBLIC_API size_t js::MemoryReportingSundriesThreshold() { return 8 * 1024; }

namespace vge::jsapi {

extern std::atomic<int64_t> gLiveStringCells;

namespace {

constexpr size_t kCppgcHeaderBytes = 8;

void MemoryReport(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  v8::Isolate* isolate = aInfo.GetIsolate();
  isolate->LowMemoryNotification();
  JSRuntime* rt = Runtime();
  const char* path = getenv("VGE_SHIM_MEMORY_REPORT");
  if (!rt || !path) {
    return;
  }
  size_t objectCells = 0, objectBytes = 0, proxyCells = 0, proxyBytes = 0,
         slotArrayBytes = 0;
  for (ObjectCell* cell : rt->objectCells) {
    const size_t bytes = sizeof(CellTail) + cell->shape->cellBytes;
    if (cell->shape->isProxy) {
      proxyCells++;
      proxyBytes += bytes;
    } else {
      objectCells++;
      objectBytes += bytes;
      if (cell->shape->reservedSlots > cell->shape->fixedSlots) {
        slotArrayBytes += sizeof(JS::Value) * cell->shape->reservedSlots;
      }
    }
  }
  size_t compactCells = 0, compactBytes = 0, anchors = rt->anchors.size(),
         anchorBytes = 0;
  for (Anchor* anchor : rt->anchors) {
    anchorBytes += kCppgcHeaderBytes + sizeof(Anchor);
    ObjectCell* cell = anchor->Cell();
    if (cell && IsCompactCell(cell)) {
      compactCells++;
      compactBytes += cell->shape->cellBytes;
      if (cell->shape->anchorSlots) {
        anchorBytes += sizeof(JS::Value) * cell->shape->reservedSlots;
      }
    } else if (!cell && anchor->ReflectorShape()) {
      anchorBytes += sizeof(JS::Value) * anchor->ReflectorShape()->reservedSlots;
    }
  }
  v8::HeapStatistics heap;
  isolate->GetHeapStatistics(&heap);
  cppgc::HeapStatistics cpp = isolate->GetCppHeap()->CollectStatistics(
      cppgc::HeapStatistics::DetailLevel::kBrief);
  cppgc::HeapStatistics detail = isolate->GetCppHeap()->CollectStatistics(
      cppgc::HeapStatistics::DetailLevel::kDetailed);
  size_t cppObjects = 0, cppObjectBytes = 0, cppFree = 0;
  std::vector<std::pair<size_t, size_t>> byType(detail.type_names.size());
  for (const auto& space : detail.space_stats) {
    for (const auto& page : space.page_stats) {
      for (size_t i = 0; i < page.object_statistics.size(); i++) {
        const auto& entry = page.object_statistics[i];
        cppObjects += entry.object_count;
        cppObjectBytes += entry.allocated_bytes;
        if (i < byType.size()) {
          byType[i].first += entry.object_count;
          byType[i].second += entry.allocated_bytes;
        }
      }
    }
    for (size_t bytes : space.free_list_stats.free_size) {
      cppFree += bytes;
    }
  }
  PROCESS_MEMORY_COUNTERS_EX counters = {};
  counters.cb = sizeof(counters);
  K32GetProcessMemoryInfo(GetCurrentProcess(),
                          reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                          sizeof(counters));
  FILE* out = fopen(path, "w");
  if (!out) {
    return;
  }
  fprintf(out, "process_private %zu\n", size_t(counters.PrivateUsage));
  fprintf(out, "process_working_set %zu\n", size_t(counters.WorkingSetSize));
  fprintf(out, "v8_used_heap %zu\n", heap.used_heap_size());
  fprintf(out, "v8_total_heap %zu\n", heap.total_heap_size());
  fprintf(out, "v8_malloced %zu\n", heap.malloced_memory());
  fprintf(out, "v8_external %zu\n", heap.external_memory());
  fprintf(out, "cppgc_used %zu\n", cpp.used_size_bytes);
  fprintf(out, "cppgc_committed %zu\n", cpp.committed_size_bytes);
  fprintf(out, "cppgc_objects %zu %zu\n", cppObjects, cppObjectBytes);
  fprintf(out, "cppgc_free_list %zu\n", cppFree);
  for (size_t i = 0; i < byType.size(); i++) {
    if (byType[i].first) {
      std::string name = detail.type_names[i];
      for (char& c : name) {
        if (c == ' ') {
          c = '_';
        }
      }
      fprintf(out, "cppgc_type_%s %zu %zu\n", name.c_str(), byType[i].first,
              byType[i].second);
    }
  }
  fprintf(out, "computed_cells_object %zu %zu\n", objectCells, objectBytes);
  fprintf(out, "computed_cells_proxy %zu %zu\n", proxyCells, proxyBytes);
  fprintf(out, "computed_cells_compact %zu %zu\n", compactCells, compactBytes);
  fprintf(out, "computed_slot_arrays %zu\n", slotArrayBytes);
  fprintf(out, "computed_anchors %zu %zu\n", anchors, anchorBytes);
  if (gDirectPathStats) {
    fprintf(out, "stats_cell_demand_masks %zu\n", CellDemandMaskCount());
  }
  fprintf(out, "computed_cells_string %lld %lld\n",
          static_cast<long long>(gLiveStringCells.load()),
          static_cast<long long>(gLiveStringCells.load()) *
              static_cast<long long>(sizeof(StringCell)));
  fprintf(out, "computed_cell_chunks %zu %zu\n", rt->cellChunks.size(),
          rt->cellChunks.size() * size_t(js::gc::ChunkSize));
  fclose(out);
}

void SharedV8StatsReport(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  v8::Isolate* isolate = aInfo.GetIsolate();
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  v8::vge::SharedMemoryStats sm = v8::vge::GetSharedMemoryStats(isolate);
  vge::bedrock::ColdMemoryCounters cm = vge::bedrock::GetColdMemoryCounters();
  v8::Local<v8::Object> obj = v8::Object::New(isolate);
  auto setNum = [&](const char* k, double v) {
    (void)obj->Set(ctx, v8::String::NewFromUtf8(isolate, k).ToLocalChecked(),
                   v8::Number::New(isolate, v));
  };
  auto setHex = [&](const char* k, uintptr_t v) {
    char buf[32] = {};
    snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    (void)obj->Set(ctx, v8::String::NewFromUtf8(isolate, k).ToLocalChecked(),
                   v8::String::NewFromUtf8(isolate, buf).ToLocalChecked());
  };
  auto setBool = [&](const char* k, bool v) {
    (void)obj->Set(ctx, v8::String::NewFromUtf8(isolate, k).ToLocalChecked(),
                   v8::Boolean::New(isolate, v));
  };
  setNum("pid", double(GetCurrentProcessId()));
  setHex("codeRangeBase", sm.code_range_base);
  setNum("codeRangeSize", double(sm.code_range_size));
  setHex("embeddedBlobCode", sm.embedded_blob_code);
  setNum("embeddedBlobCodeSize", double(sm.embedded_blob_code_size));
  setBool("embeddedBlobInSharedImage", sm.embedded_blob_in_shared_image);
  setHex("cageBase", sm.cage_base);
  setHex("roSpaceBase", sm.ro_space_base);
  setNum("roSpaceBytes", double(sm.ro_space_bytes));
  setBool("roSpaceMappedShared", sm.ro_space_mapped_shared);
  setNum("coldTotalPasses", double(cm.totalPasses));
  setNum("coldSkippedActivePasses", double(cm.skippedActivePasses));
  setNum("coldSweepPasses", double(cm.sweepPasses));
  setNum("coldEvictedPages", double(cm.evictedPages));
  uint64_t winCount = 0;
  double winTotalMs = 0.0;
  double winLastMs = 0.0;
  vge::jsapi::GetWindowRealmInitTimingStats(&winCount, &winTotalMs, &winLastMs);
  setNum("windowRealmInitCount", double(winCount));
  setNum("windowRealmInitMeanMs",
         winCount > 0 ? (winTotalMs / double(winCount)) : 0.0);
  setNum("windowRealmInitLastMs", winLastMs);
  aInfo.GetReturnValue().Set(obj);
}

}

void InstallMemoryReport(v8::Isolate* aIsolate, v8::Local<v8::Context> aContext,
                         v8::Local<v8::Object> aGlobal) {
#if defined(RELEASE_OR_BETA) && !defined(VGE_ENABLE_DEBUG_HOOKS)
  return;
#else
  static const bool sSharedReport = !!getenv("VGE_SHARED_V8_REPORT");
  if (sSharedReport) {
    v8::Local<v8::Function> statsFn;
    if (v8::FunctionTemplate::New(aIsolate, SharedV8StatsReport)
            ->GetFunction(aContext)
            .ToLocal(&statsFn)) {
      (void)aGlobal->Set(
          aContext, v8::String::NewFromUtf8Literal(aIsolate, "vgeSharedV8Stats"),
          statsFn);
    }
  }
  static const bool sEnabled = !!getenv("VGE_SHIM_MEMORY_REPORT");
  if (!sEnabled) {
    return;
  }
  v8::Local<v8::Function> fn;
  if (!v8::FunctionTemplate::New(aIsolate, MemoryReport)
           ->GetFunction(aContext)
           .ToLocal(&fn)) {
    return;
  }
  (void)aGlobal->Set(aContext,
                     v8::String::NewFromUtf8Literal(aIsolate, "vgeMemoryReport"),
                     fn);
#endif
}

}
