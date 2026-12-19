#include "VgeJsGcInternal.h"

#include <algorithm>

#include "mozilla/ScopeExit.h"
#include "js/Proxy.h"
#include "js/Wrapper.h"
#include "js/friend/CycleCollector.h"

namespace vge::jsapi {
extern std::atomic<int64_t> gLiveStringCells;
extern std::atomic<int64_t> gCreatedStringCells;
}

namespace vge::jsapi::gc {

namespace {

class CellCollector final : public JS::CallbackTracer {
 public:
  CellCollector(JSRuntime* aRuntime, std::vector<JS::GCCellPtr>& aOut)
      : JS::CallbackTracer(aRuntime, JS::TracerKind::Callback,
                           JS::WeakMapTraceAction::TraceKeysAndValues),
        mOut(aOut) {}

  bool onChild(JS::GCCellPtr aThing, const char* aName) override {
    if (aThing && IsVgeCell(aThing.asCell())) {
      mOut.push_back(aThing);
    }
    return true;
  }

 private:
  std::vector<JS::GCCellPtr>& mOut;
};

class HeapGraph {
 public:
  HeapGraph(JSContext* aCx, const v8::HeapSnapshot* aSnapshot)
      : mCx(aCx),
        mProfiler(aCx->isolate->GetHeapProfiler()),
        mSnapshot(aSnapshot) {
    int count = mSnapshot->GetNodesCount();
    mNodes.reserve(count);
    mIndex.reserve(count);
    for (int i = 0; i < count; i++) {
      const v8::HeapGraphNode* node = mSnapshot->GetNode(i);
      mIndex.emplace(node, uint32_t(i));
      mNodes.push_back(node);
    }
    mCellState.assign(count, 0);
    mCells.assign(count, JS::GCCellPtr());
    mStamp.assign(count, 0);
    IndexCells();
  }

  void IndexCells() {
    v8::Isolate* isolate = mCx->isolate;
    v8::HandleScope scope(isolate);
    for (ObjectCell* cell : mCx->runtime->objectCells) {
      if (!CellHasV8(&cell->tail())) {
        continue;
      }
      v8::Local<v8::Value> value = CellV8(isolate, &cell->tail());
      JS::GCCellPtr thing(cell->asObject());
      v8::SnapshotObjectId id = mProfiler->GetObjectId(value);
      if (id != v8::HeapProfiler::kUnknownObjectId) {
        mCellById.emplace(id, thing);
      }
      const JSClass* clasp = cell->shape ? cell->shape->base.clasp : nullptr;
      if (clasp && (clasp->flags & JSCLASS_IS_GLOBAL) && value->IsObject()) {
        v8::Local<v8::Value> inner = v8::InnerGlobalOfProxy(isolate, value);
        v8::SnapshotObjectId innerId = inner.IsEmpty()
                                           ? v8::HeapProfiler::kUnknownObjectId
                                           : mProfiler->GetObjectId(inner);
        if (innerId != v8::HeapProfiler::kUnknownObjectId) {
          mCellById.emplace(innerId, thing);
        }
      }
    }
    for (Anchor* anchor : mCx->runtime->anchors) {
      ObjectCell* cell = anchor->Cell();
      if (!cell || !IsCompactCell(cell) || anchor->Wrapper().IsEmpty()) {
        continue;
      }
      v8::SnapshotObjectId id =
          mProfiler->GetObjectId(anchor->Wrapper().Get(isolate).As<v8::Value>());
      if (id != v8::HeapProfiler::kUnknownObjectId) {
        mCellById.emplace(id, JS::GCCellPtr(cell->asObject()));
      }
    }
  }

  size_t size() const { return mNodes.size(); }

  int32_t IndexOfValue(v8::Local<v8::Value> aValue) {
    if (aValue.IsEmpty()) {
      return -1;
    }
    v8::SnapshotObjectId id = mProfiler->GetObjectId(aValue);
    if (id == v8::HeapProfiler::kUnknownObjectId) {
      return -1;
    }
    const v8::HeapGraphNode* node = mSnapshot->GetNodeById(id);
    if (!node) {
      return -1;
    }
    auto it = mIndex.find(node);
    return it == mIndex.end() ? -1 : int32_t(it->second);
  }

  int32_t IndexOfCell(JS::GCCellPtr aThing) {
    v8::HandleScope scope(mCx->isolate);
    return IndexOfValue(HandleOf(mCx->isolate, aThing));
  }

  JS::GCCellPtr CellAt(uint32_t aIndex) {
    if (mCellState[aIndex]) {
      return mCells[aIndex];
    }
    mCellState[aIndex] = 1;
    const v8::HeapGraphNode* node = mNodes[aIndex];
    v8::HeapGraphNode::Type type = node->GetType();
    if (type != v8::HeapGraphNode::kObject &&
        type != v8::HeapGraphNode::kClosure &&
        type != v8::HeapGraphNode::kRegExp &&
        type != v8::HeapGraphNode::kNative) {
      return JS::GCCellPtr();
    }
    auto found = mCellById.find(node->GetId());
    if (found != mCellById.end()) {
      mCells[aIndex] = found->second;
    }
    return mCells[aIndex];
  }

  int32_t RootIndex() const {
    auto it = mIndex.find(mSnapshot->GetRoot());
    return it == mIndex.end() ? -1 : int32_t(it->second);
  }

  size_t ShallowSize(uint32_t aIndex) const {
    return mNodes[aIndex]->GetShallowSize();
  }

  void CellChildren(uint32_t aStart, std::vector<uint32_t>& aOut) {
    mGeneration++;
    std::vector<uint32_t> stack;
    stack.push_back(aStart);
    mStamp[aStart] = mGeneration;
    while (!stack.empty()) {
      uint32_t n = stack.back();
      stack.pop_back();
      const v8::HeapGraphNode* node = mNodes[n];
      int children = node->GetChildrenCount();
      for (int i = 0; i < children; i++) {
        const v8::HeapGraphEdge* edge = node->GetChild(i);
        if (edge->GetType() == v8::HeapGraphEdge::kWeak) {
          continue;
        }
        auto it = mIndex.find(edge->GetToNode());
        if (it == mIndex.end()) {
          continue;
        }
        uint32_t m = it->second;
        if (mStamp[m] == mGeneration) {
          continue;
        }
        mStamp[m] = mGeneration;
        if (CellAt(m)) {
          aOut.push_back(m);
          continue;
        }
        stack.push_back(m);
      }
    }
  }

 private:
  JSContext* mCx;
  v8::HeapProfiler* mProfiler;
  const v8::HeapSnapshot* mSnapshot;
  std::vector<const v8::HeapGraphNode*> mNodes;
  std::unordered_map<const v8::HeapGraphNode*, uint32_t> mIndex;
  std::vector<uint8_t> mCellState;
  std::vector<JS::GCCellPtr> mCells;
  std::vector<uint32_t> mStamp;
  std::unordered_map<v8::SnapshotObjectId, JS::GCCellPtr> mCellById;
  uint32_t mGeneration = 0;
};

inline void SyncAnchorGray(JS::GCCellPtr aThing, bool aGray) {
  if (aThing.is<JSObject>()) {
    ObjectCell* cell = ObjectCell::from(&aThing.as<JSObject>());
    if (cell->shape && IsCompactCell(cell) && !CompactCellDead(cell)) {
      CompactAnchor(cell)->SetGray(aGray);
    }
  }
}

void Color(GcState& aState, JS::GCCellPtr aThing, bool aGray) {
  js::gc::Cell* cell = aThing.asCell();
  if (aGray) {
    SetColorBit(cell, js::gc::ColorBit::BlackBit, false);
    SetColorBit(cell, js::gc::ColorBit::GrayOrBlackBit, true);
    SyncAnchorGray(aThing, true);
    aState.grayCells.push_back(aThing);
  } else {
    SetColorBit(cell, js::gc::ColorBit::BlackBit, true);
    SyncAnchorGray(aThing, false);
  }
  aState.coloredCells.push_back(aThing);
}

void ClearColor(JS::GCCellPtr aThing) {
  SetColorBit(aThing.asCell(), js::gc::ColorBit::BlackBit, false);
  SetColorBit(aThing.asCell(), js::gc::ColorBit::GrayOrBlackBit, false);
  SyncAnchorGray(aThing, false);
}

uint64_t GcCount(GcState& aState) {
  return aState.majorNumber + aState.minorNumber;
}

class GrayRootTracer final : public JS::CallbackTracer {
 public:
  GrayRootTracer(JSRuntime* aRuntime, v8::GrayRootMarker& aMarker)
      : JS::CallbackTracer(aRuntime, JS::TracerKind::Callback,
                           JS::WeakMapTraceAction::TraceKeysAndValues),
        mMarker(aMarker) {}

  bool onChild(JS::GCCellPtr aThing, const char* aName) override {
    if (aThing && IsVgeCell(aThing.asCell())) {
      RefOf(aThing.asCell(), aThing.kind()).MarkManaged(5);
    }
    LiveRef(aThing).Mark(mMarker);
    return true;
  }

 private:
  v8::GrayRootMarker& mMarker;
};

class AddressIndex final {
 public:
  static constexpr uint32_t kNone = 0xFFFFFFFFu;

  explicit AddressIndex(size_t aExpected) {
    size_t capacity = 16;
    while (capacity < aExpected * 2) {
      capacity <<= 1;
    }
    mSlots.assign(capacity, Slot{0, kNone});
    mMask = capacity - 1;
  }

  bool Insert(uintptr_t aKey, uint32_t aValue) {
    for (size_t i = Hash(aKey);; i = (i + 1) & mMask) {
      Slot& slot = mSlots[i];
      if (slot.key == aKey) {
        return false;
      }
      if (slot.key == 0) {
        slot = Slot{aKey, aValue};
        return true;
      }
    }
  }

  uint32_t Find(uintptr_t aKey) const {
    for (size_t i = Hash(aKey);; i = (i + 1) & mMask) {
      const Slot& slot = mSlots[i];
      if (slot.key == aKey) {
        return slot.value;
      }
      if (slot.key == 0) {
        return kNone;
      }
    }
  }

 private:
  struct Slot {
    uintptr_t key;
    uint32_t value;
  };

  size_t Hash(uintptr_t aKey) const {
    return static_cast<size_t>((aKey >> 2) * 0x9E3779B97F4A7C15ull >> 20) &
           mMask;
  }

  std::vector<Slot> mSlots;
  size_t mMask = 0;
};

struct CellSnapshot {
  JS::GCCellPtr thing;
  uintptr_t address;
  uintptr_t inner;
};

struct GrayInput {
  std::vector<std::vector<uintptr_t>> objectChunks;
  std::vector<std::vector<v8::GrayMarkingEdge>> edgeChunks;
  std::vector<uintptr_t> tables;
  std::vector<v8::GrayMarkingEphemeron> ephemerons;
  std::vector<v8::GrayMarkingWeakRef> weakRefs;
  std::vector<CellSnapshot> cells;
  std::vector<std::pair<Anchor*, uintptr_t>> anchors;
  std::vector<std::pair<const DirectHandle*, uintptr_t>> directHandles;
  std::vector<uintptr_t> reblackSeeds;
};

JSObject* ObjectOf(const CellSnapshot& aCell) {
  return reinterpret_cast<JSObject*>(aCell.thing.asCell());
}

std::vector<uint8_t> ReblackFromSeeds(
    const AddressIndex& aGray, uint32_t aNodeCount,
    const std::vector<uint32_t>& aFrom, const std::vector<uint32_t>& aTo,
    const std::vector<std::pair<uint32_t, uint32_t>>& aTableEdges,
    const GrayInput& aIn) {
  constexpr uint32_t kNone = AddressIndex::kNone;
  std::vector<uint32_t> offsets(aNodeCount + 1, 0);
  for (uint32_t from : aFrom) {
    offsets[from + 1]++;
  }
  for (const auto& [from, to] : aTableEdges) {
    offsets[from + 1]++;
  }
  for (uint32_t i = 0; i < aNodeCount; i++) {
    offsets[i + 1] += offsets[i];
  }
  std::vector<uint32_t> targets(offsets[aNodeCount]);
  std::vector<uint32_t> fill(offsets.begin(), offsets.end() - 1);
  for (size_t e = 0; e < aFrom.size(); e++) {
    targets[fill[aFrom[e]]++] = aTo[e];
  }
  for (const auto& [from, to] : aTableEdges) {
    targets[fill[from]++] = to;
  }

  struct Ephemeron {
    uint32_t table;
    uint32_t key;
    uint32_t value;
  };
  std::vector<Ephemeron> ephemerons;
  if (!aIn.ephemerons.empty()) {
    ephemerons.reserve(aIn.ephemerons.size());
    for (const v8::GrayMarkingEphemeron& entry : aIn.ephemerons) {
      uint32_t value = aGray.Find(entry.value);
      if (value == kNone) {
        continue;
      }
      ephemerons.push_back(
          {aGray.Find(entry.table), aGray.Find(entry.key), value});
    }
  }
  std::vector<uint32_t> byKeyOff;
  std::vector<uint32_t> byKeyIdx;
  std::vector<uint32_t> byTableOff;
  std::vector<uint32_t> byTableIdx;
  const bool hasEphem = !ephemerons.empty();
  if (hasEphem) {
    byKeyOff.assign(aNodeCount + 1, 0);
    byTableOff.assign(aNodeCount + 1, 0);
    for (const Ephemeron& ep : ephemerons) {
      if (ep.key != kNone) {
        byKeyOff[ep.key + 1]++;
      }
      if (ep.table != kNone) {
        byTableOff[ep.table + 1]++;
      }
    }
    for (uint32_t i = 0; i < aNodeCount; i++) {
      byKeyOff[i + 1] += byKeyOff[i];
      byTableOff[i + 1] += byTableOff[i];
    }
    byKeyIdx.resize(byKeyOff[aNodeCount]);
    byTableIdx.resize(byTableOff[aNodeCount]);
    std::vector<uint32_t> kFill(byKeyOff.begin(), byKeyOff.end() - 1);
    std::vector<uint32_t> tFill(byTableOff.begin(), byTableOff.end() - 1);
    for (uint32_t i = 0; i < ephemerons.size(); i++) {
      if (ephemerons[i].key != kNone) {
        byKeyIdx[kFill[ephemerons[i].key]++] = i;
      }
      if (ephemerons[i].table != kNone) {
        byTableIdx[tFill[ephemerons[i].table]++] = i;
      }
    }
  }

  std::vector<uint8_t> black(aNodeCount, 0);
  std::vector<uint32_t> stack;
  stack.reserve(std::min<size_t>(aNodeCount, aIn.reblackSeeds.size() * 4 + 64));
  auto isBlack = [&](uint32_t aNode) { return aNode == kNone || black[aNode]; };
  auto paint = [&](uint32_t aNode) {
    if (aNode != kNone && !black[aNode]) {
      black[aNode] = 1;
      stack.push_back(aNode);
    }
  };
  for (uintptr_t seed : aIn.reblackSeeds) {
    paint(aGray.Find(seed));
  }
  while (!stack.empty()) {
    uint32_t node = stack.back();
    stack.pop_back();
    for (uint32_t e = offsets[node]; e < offsets[node + 1]; e++) {
      paint(targets[e]);
    }
    if (hasEphem) {
      for (uint32_t k = byKeyOff[node]; k < byKeyOff[node + 1]; k++) {
        const Ephemeron& ephemeron = ephemerons[byKeyIdx[k]];
        if (isBlack(ephemeron.table)) {
          paint(ephemeron.value);
        }
      }
      for (uint32_t t = byTableOff[node]; t < byTableOff[node + 1]; t++) {
        const Ephemeron& ephemeron = ephemerons[byTableIdx[t]];
        if (isBlack(ephemeron.key)) {
          paint(ephemeron.value);
        }
      }
    }
  }
  return black;
}

GrayResult BuildGrayResult(GrayInput&& aIn,
                           const std::shared_ptr<PendingGrayBuild>& aPending) {
  mozilla::TimeStamp start = mozilla::TimeStamp::Now();
  GrayResult out;
  constexpr uint32_t kNone = AddressIndex::kNone;
  auto cancelled = [&]() {
    return aPending && aPending->cancelled.load(std::memory_order_relaxed);
  };
  if (cancelled()) {
    return out;
  }

  size_t recorded = 0;
  for (const std::vector<uintptr_t>& chunk : aIn.objectChunks) {
    recorded += chunk.size();
  }
  size_t recordedEdges = 0;
  for (const std::vector<v8::GrayMarkingEdge>& chunk : aIn.edgeChunks) {
    recordedEdges += chunk.size();
  }
  AddressIndex gray(recorded);
  uint32_t nodeCount = 0;
  for (const std::vector<uintptr_t>& chunk : aIn.objectChunks) {
    for (uintptr_t address : chunk) {
      if (gray.Insert(address, nodeCount)) {
        nodeCount++;
      }
    }
  }
  aIn.objectChunks = {};
  if (cancelled()) {
    return out;
  }

  AddressIndex tables(aIn.tables.size());
  for (uint32_t i = 0; i < aIn.tables.size(); i++) {
    tables.Insert(aIn.tables[i], i);
  }
  std::vector<uintptr_t> tableOwner(aIn.tables.size(), 0);
  std::vector<uint32_t> fromIndex;
  std::vector<uint32_t> toIndex;
  std::vector<std::pair<uint32_t, uint32_t>> tableFromEdges;
  fromIndex.reserve(recordedEdges);
  toIndex.reserve(recordedEdges);
  const bool hasTables = !aIn.tables.empty();
  for (const std::vector<v8::GrayMarkingEdge>& chunk : aIn.edgeChunks) {
    for (const v8::GrayMarkingEdge& edge : chunk) {
      uint32_t from = gray.Find(edge.from);
      if (from == kNone) {
        continue;
      }
      uint32_t to = gray.Find(edge.to);
      if (to == kNone) {
        continue;
      }
      if (hasTables) {
        if (tables.Find(edge.from) != kNone) {
          tableFromEdges.emplace_back(from, to);
          continue;
        }
        uint32_t table = tables.Find(edge.to);
        if (table != kNone) {
          tableOwner[table] = edge.from;
        }
      }
      fromIndex.push_back(from);
      toIndex.push_back(to);
    }
  }
  aIn.edgeChunks = {};
  if (cancelled()) {
    return out;
  }

  out.reblackSeeds = aIn.reblackSeeds.size();
  std::vector<uint8_t> reblacked;
  if (!aIn.reblackSeeds.empty()) {
    reblacked = ReblackFromSeeds(gray, nodeCount, fromIndex, toIndex,
                                 tableFromEdges, aIn);
    size_t reblackCount = 0;
    for (uint8_t b : reblacked) {
      reblackCount += b;
    }
    out.reblacked = reblackCount;
  }
  tableFromEdges.clear();
  if (cancelled()) {
    return out;
  }
  auto isGrayNode = [&](uint32_t aNode) {
    return aNode != kNone && (reblacked.empty() || !reblacked[aNode]);
  };
  auto findGray = [&](uintptr_t aAddress) -> uint32_t {
    uint32_t n = gray.Find(aAddress);
    return isGrayNode(n) ? n : kNone;
  };

  const bool needCells = !aIn.ephemerons.empty() || !aIn.weakRefs.empty();
  AddressIndex cellIndex(needCells ? aIn.cells.size() * 2 : 0);
  std::vector<JS::GCCellPtr> cellAt(nodeCount);
  std::unordered_map<js::gc::Cell*, uint32_t> cellToNode;
  out.gray.reserve(aIn.cells.size());
  cellToNode.reserve(aIn.cells.size());
  for (uint32_t i = 0; i < aIn.cells.size(); i++) {
    const CellSnapshot& cell = aIn.cells[i];
    uint32_t n = findGray(cell.address);
    if (n != kNone) {
      out.gray.push_back(cell.thing);
      if (!cellAt[n]) {
        cellAt[n] = cell.thing;
        cellToNode.emplace(cell.thing.asCell(), n);
      }
    }
    if (cell.inner) {
      uint32_t m = findGray(cell.inner);
      if (m != kNone && !cellAt[m]) {
        cellAt[m] = cell.thing;
        cellToNode.emplace(cell.thing.asCell(), m);
      }
    }
    if (needCells) {
      cellIndex.Insert(cell.address, i);
      if (cell.inner) {
        cellIndex.Insert(cell.inner, i);
      }
    }
  }
  std::vector<Anchor*> anchorAt(nodeCount, nullptr);
  std::unordered_map<Anchor*, uint32_t> anchorToNode;
  out.grayAnchors.reserve(aIn.anchors.size());
  anchorToNode.reserve(aIn.anchors.size());
  for (const auto& [anchor, address] : aIn.anchors) {
    uint32_t n = findGray(address);
    if (n != kNone) {
      out.grayAnchors.push_back(anchor);
      if (!cellAt[n] && !anchorAt[n]) {
        anchorAt[n] = anchor;
        anchorToNode.emplace(anchor, n);
      }
    }
  }

  std::unordered_map<const DirectHandle*, uint32_t> directHandleToNode;
  out.grayDirectHandles.reserve(aIn.directHandles.size());
  directHandleToNode.reserve(aIn.directHandles.size());
  for (const auto& [handle, address] : aIn.directHandles) {
    uint32_t n = findGray(address);
    if (n != kNone) {
      out.grayDirectHandles.push_back(handle);
      directHandleToNode.emplace(handle, n);
    }
  }

  out.colorsMs = (mozilla::TimeStamp::Now() - start).ToMilliseconds();

  // Compact surviving gray edges in place (drops ~93% when reblacked).
  if (!reblacked.empty()) {
    size_t kept = 0;
    for (size_t e = 0; e < fromIndex.size(); e++) {
      if (!reblacked[fromIndex[e]] && !reblacked[toIndex[e]]) {
        fromIndex[kept] = fromIndex[e];
        toIndex[kept] = toIndex[e];
        kept++;
      }
    }
    fromIndex.resize(kept);
    toIndex.resize(kept);
  }

  auto cellOf = [&](uintptr_t aAddress) -> const CellSnapshot* {
    if (!aAddress) {
      return nullptr;
    }
    uint32_t i = cellIndex.Find(aAddress);
    return i == kNone ? nullptr : &aIn.cells[i];
  };
  for (const v8::GrayMarkingEphemeron& entry : aIn.ephemerons) {
    uint32_t valNode = findGray(entry.value);
    if (valNode == kNone) {
      continue;
    }
    uint32_t table = tables.Find(entry.table);
    uintptr_t owner = table == kNone ? 0 : tableOwner[table];
    const CellSnapshot* key = cellOf(entry.key);
    const CellSnapshot* value = cellOf(entry.value);
    const CellSnapshot* map = cellOf(owner);
    if (key && value && (!owner || map)) {
      out.weakMapEntries.push_back(
          {map ? ObjectOf(*map) : nullptr, key->thing, value->thing});
      continue;
    }
    uint32_t keyNode = findGray(entry.key);
    if (keyNode != kNone) {
      fromIndex.push_back(keyNode);
      toIndex.push_back(valNode);
    }
    uint32_t tableNode = findGray(entry.table);
    if (tableNode != kNone) {
      fromIndex.push_back(tableNode);
      toIndex.push_back(valNode);
    }
  }

  AddressIndex seenRefs(aIn.weakRefs.size());
  for (const v8::GrayMarkingWeakRef& ref : aIn.weakRefs) {
    if (findGray(ref.target) == kNone || !seenRefs.Insert(ref.ref, 0)) {
      continue;
    }
    const CellSnapshot* refCell = cellOf(ref.ref);
    const CellSnapshot* targetCell = cellOf(ref.target);
    if (refCell && targetCell) {
      out.weakRefTargets.emplace_back(ObjectOf(*refCell),
                                      ObjectOf(*targetCell));
    }
  }

  if (cancelled()) {
    return out;
  }
  std::vector<uint8_t> keep(nodeCount, 0);
  std::vector<uint32_t> revStack;
  std::vector<uint32_t> fwdStack;
  const size_t terminalReserve =
      cellToNode.size() + anchorToNode.size() + directHandleToNode.size();
  revStack.reserve(terminalReserve);
  fwdStack.reserve(terminalReserve);
  for (uint32_t n = 0; n < nodeCount; n++) {
    if (cellAt[n] || anchorAt[n]) {
      keep[n] = 3;
      revStack.push_back(n);
      fwdStack.push_back(n);
    }
  }
  for (const auto& [handle, n] : directHandleToNode) {
    if (!(keep[n] & 2)) {
      keep[n] |= 3;
      fwdStack.push_back(n);
    }
  }
  {
    std::vector<uint32_t> revOffsets(nodeCount + 1, 0);
    for (uint32_t to : toIndex) {
      revOffsets[to + 1]++;
    }
    for (uint32_t i = 0; i < nodeCount; i++) {
      revOffsets[i + 1] += revOffsets[i];
    }
    std::vector<uint32_t> revTargets(fromIndex.size());
    std::vector<uint32_t> revFill(revOffsets.begin(), revOffsets.end() - 1);
    for (size_t e = 0; e < fromIndex.size(); e++) {
      revTargets[revFill[toIndex[e]]++] = fromIndex[e];
    }
    while (!revStack.empty()) {
      uint32_t v = revStack.back();
      revStack.pop_back();
      for (uint32_t e = revOffsets[v]; e < revOffsets[v + 1]; e++) {
        uint32_t u = revTargets[e];
        if (!(keep[u] & 1)) {
          keep[u] |= 1;
          revStack.push_back(u);
        }
      }
    }
  }
  {
    std::vector<uint32_t> fwdOffsets(nodeCount + 1, 0);
    size_t revEdgeCount = 0;
    for (size_t e = 0; e < fromIndex.size(); e++) {
      uint32_t u = fromIndex[e];
      uint32_t v = toIndex[e];
      if ((keep[u] & 1) && (keep[v] & 1)) {
        fwdOffsets[u + 1]++;
        revEdgeCount++;
      }
    }
    for (uint32_t i = 0; i < nodeCount; i++) {
      fwdOffsets[i + 1] += fwdOffsets[i];
    }
    std::vector<uint32_t> fwdTargets(revEdgeCount);
    std::vector<uint32_t> fwdFill(fwdOffsets.begin(), fwdOffsets.end() - 1);
    for (size_t e = 0; e < fromIndex.size(); e++) {
      uint32_t u = fromIndex[e];
      uint32_t v = toIndex[e];
      if ((keep[u] & 1) && (keep[v] & 1)) {
        fwdTargets[fwdFill[u]++] = v;
      }
    }
    while (!fwdStack.empty()) {
      uint32_t u = fwdStack.back();
      fwdStack.pop_back();
      for (uint32_t e = fwdOffsets[u]; e < fwdOffsets[u + 1]; e++) {
        uint32_t v = fwdTargets[e];
        if (!(keep[v] & 2)) {
          keep[v] |= 2;
          fwdStack.push_back(v);
        }
      }
    }
  }
  std::vector<uint32_t> remap(nodeCount, kNone);
  uint32_t compactCount = 0;
  for (uint32_t n = 0; n < nodeCount; n++) {
    if (keep[n] == 3) {
      remap[n] = compactCount++;
    }
  }
  std::vector<JS::GCCellPtr> compactCellAt(compactCount);
  std::vector<Anchor*> compactAnchorAt(compactCount, nullptr);
  for (uint32_t n = 0; n < nodeCount; n++) {
    uint32_t m = remap[n];
    if (m != kNone) {
      compactCellAt[m] = cellAt[n];
      compactAnchorAt[m] = anchorAt[n];
    }
  }
  for (auto& [c, n] : cellToNode) {
    n = remap[n];
  }
  for (auto& [a, n] : anchorToNode) {
    n = remap[n];
  }
  for (auto& [h, n] : directHandleToNode) {
    n = remap[n];
  }
  size_t keptEdges = 0;
  for (size_t e = 0; e < fromIndex.size(); e++) {
    uint32_t u = remap[fromIndex[e]];
    uint32_t v = remap[toIndex[e]];
    if (u != kNone && v != kNone) {
      fromIndex[keptEdges] = u;
      toIndex[keptEdges] = v;
      keptEdges++;
    }
  }
  fromIndex.resize(keptEdges);
  toIndex.resize(keptEdges);

  std::vector<uint32_t> offsets(compactCount + 1, 0);
  for (uint32_t from : fromIndex) {
    offsets[from + 1]++;
  }
  for (uint32_t i = 0; i < compactCount; i++) {
    offsets[i + 1] += offsets[i];
  }
  std::vector<uint32_t> targets(fromIndex.size());
  std::vector<uint32_t> fill(offsets.begin(), offsets.end() - 1);
  for (size_t e = 0; e < fromIndex.size(); e++) {
    targets[fill[fromIndex[e]]++] = toIndex[e];
  }
  fromIndex = {};
  toIndex = {};
  fill = {};

  if (cancelled()) {
    return out;
  }
  auto isSpecial = [&](uint32_t aNode) {
    return bool(compactCellAt[aNode]) || compactAnchorAt[aNode] != nullptr;
  };
  std::vector<uint32_t> sccId(compactCount, kNone);
  uint32_t sccCount = 0;
  for (uint32_t n = 0; n < compactCount; n++) {
    if (isSpecial(n)) {
      sccId[n] = sccCount++;
    }
  }
  {
    std::vector<uint32_t> disc(compactCount, 0);
    std::vector<uint32_t> low(compactCount, 0);
    std::vector<uint8_t> onStack(compactCount, 0);
    std::vector<uint32_t> tarjanStack;
    struct TarjanFrame {
      uint32_t node;
      uint32_t edge;
    };
    std::vector<TarjanFrame> dfs;
    uint32_t timer = 0;
    for (uint32_t start = 0; start < compactCount; start++) {
      if (isSpecial(start) || disc[start] != 0) {
        continue;
      }
      disc[start] = low[start] = ++timer;
      tarjanStack.push_back(start);
      onStack[start] = 1;
      dfs.push_back({start, offsets[start]});
      while (!dfs.empty()) {
        TarjanFrame& top = dfs.back();
        uint32_t u = top.node;
        if (top.edge < offsets[u + 1]) {
          uint32_t v = targets[top.edge++];
          if (isSpecial(v)) {
            continue;
          }
          if (disc[v] == 0) {
            disc[v] = low[v] = ++timer;
            tarjanStack.push_back(v);
            onStack[v] = 1;
            dfs.push_back({v, offsets[v]});
          } else if (onStack[v]) {
            if (disc[v] < low[u]) {
              low[u] = disc[v];
            }
          }
        } else {
          dfs.pop_back();
          if (low[u] == disc[u]) {
            const uint32_t comp = sccCount++;
            while (true) {
              uint32_t w = tarjanStack.back();
              tarjanStack.pop_back();
              onStack[w] = 0;
              sccId[w] = comp;
              if (w == u) {
                break;
              }
            }
          }
          if (!dfs.empty()) {
            uint32_t parent = dfs.back().node;
            if (low[u] < low[parent]) {
              low[parent] = low[u];
            }
          }
        }
      }
    }
  }

  std::vector<JS::GCCellPtr> sccCellAt(sccCount);
  std::vector<Anchor*> sccAnchorAt(sccCount, nullptr);
  for (uint32_t n = 0; n < compactCount; n++) {
    if (isSpecial(n)) {
      uint32_t c = sccId[n];
      sccCellAt[c] = compactCellAt[n];
      sccAnchorAt[c] = compactAnchorAt[n];
    }
  }
  for (auto& [c, n] : cellToNode) {
    n = sccId[n];
  }
  for (auto& [a, n] : anchorToNode) {
    n = sccId[n];
  }
  for (auto& [h, n] : directHandleToNode) {
    n = sccId[n];
  }

  std::vector<uint32_t> sccOffsets(sccCount + 1, 0);
  std::vector<uint32_t> sccTargets;
  {
    std::vector<uint32_t> membersOff(sccCount + 1, 0);
    for (uint32_t n = 0; n < compactCount; n++) {
      membersOff[sccId[n] + 1]++;
    }
    for (uint32_t c = 0; c < sccCount; c++) {
      membersOff[c + 1] += membersOff[c];
    }
    std::vector<uint32_t> members(compactCount);
    std::vector<uint32_t> mFill(membersOff.begin(), membersOff.end() - 1);
    for (uint32_t n = 0; n < compactCount; n++) {
      members[mFill[sccId[n]]++] = n;
    }
    std::vector<uint32_t> seenTarget(sccCount, 0);
    sccTargets.reserve(targets.size());
    for (uint32_t c = 0; c < sccCount; c++) {
      sccOffsets[c] = uint32_t(sccTargets.size());
      const uint32_t stamp = c + 1;
      seenTarget[c] = stamp;
      for (uint32_t mi = membersOff[c]; mi < membersOff[c + 1]; mi++) {
        uint32_t u = members[mi];
        for (uint32_t e = offsets[u]; e < offsets[u + 1]; e++) {
          uint32_t sv = sccId[targets[e]];
          if (seenTarget[sv] != stamp) {
            seenTarget[sv] = stamp;
            sccTargets.push_back(sv);
          }
        }
      }
    }
    sccOffsets[sccCount] = uint32_t(sccTargets.size());
  }

  out.lazyGraph.cellAt = std::move(sccCellAt);
  out.lazyGraph.anchorAt = std::move(sccAnchorAt);
  out.lazyGraph.offsets = std::move(sccOffsets);
  out.lazyGraph.targets = std::move(sccTargets);
  out.lazyGraph.cellToNode = std::move(cellToNode);
  out.lazyGraph.anchorToNode = std::move(anchorToNode);
  out.lazyGraph.directHandleToNode = std::move(directHandleToNode);
  out.lazyGraph.unmarkedNode.assign(sccCount, 0);
  out.buildMs = (mozilla::TimeStamp::Now() - start).ToMilliseconds();
  return out;
}

class GrayApplyTask final : public v8::Task {
 public:
  GrayApplyTask(JSRuntime* aRuntime, uint64_t aEpoch)
      : mRuntime(aRuntime), mEpoch(aEpoch) {}

  void Run() override {
    GcState* state = MaybeStateOf(mRuntime);
    if (state && state->grayPending && state->grayEpoch == mEpoch) {
      EnsureGrayBits(*state);
    }
  }

 private:
  JSRuntime* mRuntime;
  uint64_t mEpoch;
};

class BuildGrayTask final : public v8::Task {
 public:
  BuildGrayTask(GrayInput&& aInput, std::shared_ptr<PendingGrayBuild> aPending,
                std::shared_ptr<v8::TaskRunner> aRunner, JSRuntime* aRuntime,
                uint64_t aEpoch, bool aPostApply)
      : mInput(std::move(aInput)),
        mPending(std::move(aPending)),
        mRunner(std::move(aRunner)),
        mRuntime(aRuntime),
        mEpoch(aEpoch),
        mPostApply(aPostApply) {}

  void Run() override {
    if (mPending->cancelled.load(std::memory_order_relaxed)) {
      return;
    }
    GrayResult result = BuildGrayResult(std::move(mInput), mPending);
    if (mPending->cancelled.load(std::memory_order_relaxed)) {
      return;
    }
    {
      std::lock_guard<std::mutex> lk(mPending->lock);
      mPending->result = std::move(result);
      mPending->done = true;
    }
    mPending->cv.notify_all();
    if (mPostApply && !mPending->cancelled.load(std::memory_order_relaxed)) {
      mRunner->PostTask(std::make_unique<GrayApplyTask>(mRuntime, mEpoch));
    }
  }

 private:
  GrayInput mInput;
  std::shared_ptr<PendingGrayBuild> mPending;
  std::shared_ptr<v8::TaskRunner> mRunner;
  JSRuntime* mRuntime;
  uint64_t mEpoch;
  bool mPostApply;
};

}

bool TryApplyGrayBits(GcState& aState) {
  if (!aState.grayPending) {
    return true;
  }
  if (!aState.pendingGray) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(aState.pendingGray->lock);
    if (!aState.pendingGray->done) {
      return false;
    }
  }
  EnsureGrayBits(aState);
  return true;
}

void NoteMaterializedGrayCell(JSRuntime* aRuntime, JSObject* aObj) {
  if (!aRuntime || !aObj) {
    return;
  }
  if (GcState* state = MaybeStateOf(aRuntime)) {
    state->coloredCells.push_back(JS::GCCellPtr(aObj));
  }
}

const std::vector<JS::GCCellPtr>* GetJsEdgesFor(GcState& aState,
                                                js::gc::Cell* aCell) {
  auto existing = aState.jsEdges.find(aCell);
  if (existing != aState.jsEdges.end()) {
    return &existing->second;
  }
  LazyGrayGraph& g = aState.lazyGraph;
  uint32_t start = AddressIndex::kNone;
  auto found = g.cellToNode.find(aCell);
  if (found != g.cellToNode.end()) {
    start = found->second;
  } else if (CellChunkHoldsObjects(aCell)) {
    ObjectCell* objCell = ObjectCell::from(reinterpret_cast<JSObject*>(aCell));
    if (objCell->shape && IsCompactCell(objCell) && !CompactCellDead(objCell)) {
      Anchor* anchor = CompactAnchor(objCell);
      auto foundAnchor = g.anchorToNode.find(anchor);
      if (foundAnchor != g.anchorToNode.end()) {
        start = foundAnchor->second;
        g.cellAt[start] = JS::GCCellPtr(objCell->asObject());
        g.cellToNode.emplace(aCell, start);
      }
    }
  }
  if (start == AddressIndex::kNone) {
    return nullptr;
  }
  if (g.stamp.size() != g.cellAt.size()) {
    g.stamp.assign(g.cellAt.size(), 0);
    g.generation = 0;
  }
  const uint32_t gen = ++g.generation;
  if (gen == 0) {
    std::fill(g.stamp.begin(), g.stamp.end(), 0);
    g.generation = 1;
  }
  const uint32_t activeGen = g.generation;
  JS::GCCellPtr from = g.cellAt[start];
  std::vector<uint32_t> stack;
  g.stamp[start] = activeGen;
  stack.push_back(start);
  std::vector<JS::GCCellPtr> edges;
  while (!stack.empty()) {
    uint32_t n = stack.back();
    stack.pop_back();
    for (uint32_t e = g.offsets[n]; e < g.offsets[n + 1]; e++) {
      uint32_t m = g.targets[e];
      if (g.stamp[m] == activeGen) {
        continue;
      }
      if (m < g.unmarkedNode.size() && g.unmarkedNode[m]) {
        continue;
      }
      g.stamp[m] = activeGen;
      JS::GCCellPtr target = g.cellAt[m];
      if (!target && m < g.anchorAt.size() && g.anchorAt[m]) {
        Anchor* anchor = g.anchorAt[m];
        if (!anchor->Wrapper().IsEmpty() &&
            (anchor->Cell() || anchor->ReflectorShape())) {
          if (ObjectCell* cell = EnsureAnchorCell(anchor, "cc-gray-edge")) {
            target = JS::GCCellPtr(cell->asObject());
            g.cellAt[m] = target;
            g.cellToNode.emplace(target.asCell(), m);
          }
        }
      }
      if (!target) {
        stack.push_back(m);
      } else if (target != from) {
        edges.push_back(target);
      }
    }
  }
  auto [it, _] = aState.jsEdges.emplace(aCell, std::move(edges));
  return &it->second;
}

size_t UnmarkGrayBatch(GcState& aState,
                       const std::vector<JS::GCCellPtr>& aExposed,
                       const std::vector<Anchor*>& aExposedAnchors);

void EnsureGrayBits(GcState& aState) {
  if (!aState.grayPending || !aState.pendingGray) {
    return;
  }
  mozilla::TimeStamp start = mozilla::TimeStamp::Now();
  std::shared_ptr<PendingGrayBuild> pending = std::move(aState.pendingGray);
  bool ready = false;
  GrayResult result;
  {
    std::unique_lock<std::mutex> lk(pending->lock);
    ready = pending->done;
    if (!ready) {
      pending->cv.wait(lk, [&] { return pending->done; });
    }
    result = std::move(pending->result);
  }
  aState.grayPending = false;
  mozilla::TimeStamp got = mozilla::TimeStamp::Now();
  for (JS::GCCellPtr thing : result.gray) {
    Color(aState, thing, true);
  }
  for (Anchor* anchor : result.grayAnchors) {
    anchor->SetGray(true);
    aState.coloredAnchors.push_back(anchor);
  }
  for (const DirectHandle* dh : aState.grayDirectHandles) {
    dh->mFlags &= ~DirectHandle::kFlagGray;
    dh->mGrayIdx = DirectHandle::kNoIndex;
  }
  aState.grayDirectHandles.clear();
  std::vector<const DirectHandle*> destroyed;
  destroyed.swap(aState.destroyedDirectHandlesWhileGrayPending);
  if (!destroyed.empty()) {
    std::sort(destroyed.begin(), destroyed.end());
  }
  for (const DirectHandle* dh : result.grayDirectHandles) {
    if (!destroyed.empty() &&
        std::binary_search(destroyed.begin(), destroyed.end(), dh)) {
      continue;
    }
    if (dh->mFlags & DirectHandle::kFlagExposedWhileGrayPending) {
      dh->mFlags &= ~DirectHandle::kFlagExposedWhileGrayPending;
      continue;
    }
    if ((dh->mFlags & DirectHandle::kFlagPromoted) &&
        !(dh->mFlags & DirectHandle::kFlagGray)) {
      dh->mFlags |= DirectHandle::kFlagGray;
      dh->mGrayIdx = uint32_t(aState.grayDirectHandles.size());
      aState.grayDirectHandles.push_back(dh);
    }
  }
  struct FreeGrayTask final : public v8::Task {
    std::unordered_map<js::gc::Cell*, std::vector<JS::GCCellPtr>> edges;
    LazyGrayGraph graph;
    void Run() override {
      edges.clear();
      graph.Clear();
    }
  };
  if (!aState.jsEdges.empty() || !aState.lazyGraph.cellAt.empty()) {
    auto task = std::make_unique<FreeGrayTask>();
    task->edges = std::move(aState.jsEdges);
    task->graph = std::move(aState.lazyGraph);
    aState.jsEdges.clear();
    aState.lazyGraph.Clear();
    CurrentPlatform()->PostTaskOnWorkerThread(
        v8::TaskPriority::kBestEffort, std::move(task));
  }
  aState.lazyGraph = std::move(result.lazyGraph);
  for (const DirectHandle* dh : destroyed) {
    aState.lazyGraph.directHandleToNode.erase(dh);
  }
  aState.weakMapEntries = std::move(result.weakMapEntries);
  aState.weakRefTargets = std::move(result.weakRefTargets);
  aState.grayBitsValid = true;
  if (!aState.v8Marking) {
    SetZoneReadBarrier(aState, false);
  }
  std::vector<JS::GCCellPtr> exposed;
  exposed.swap(aState.exposedWhileGrayPending);
  std::vector<Anchor*> exposedAnchors;
  exposedAnchors.swap(aState.exposedAnchorsWhileGrayPending);
  for (Anchor* anchor : exposedAnchors) {
    anchor->ClearExposedWhileGrayPending();
  }
  size_t unmarked = UnmarkGrayBatch(aState, exposed, exposedAnchors);
  static const bool sLog = !!getenv("VGE_GC_LOG");
  if (sLog) {
    mozilla::TimeStamp end = mozilla::TimeStamp::Now();
    fprintf(stderr,
            "VGEGRAYAPPLY build %.3f colors %.3f wait %.3f apply %.3f ready %d "
            "gray %zu nodes %zu edges %zu exposed %zu unmarked %zu reblack_seeds %zu reblacked %zu\n",
            result.buildMs, result.colorsMs, (got - start).ToMilliseconds(),
            (end - got).ToMilliseconds(), ready, result.gray.size(),
            aState.lazyGraph.cellAt.size(), aState.lazyGraph.targets.size(),
            exposed.size(), unmarked, result.reblackSeeds, result.reblacked);
    fflush(stderr);
  }
}

namespace {

class CellGrayMarkingClient final : public v8::GrayMarkingClient {
 public:
  explicit CellGrayMarkingClient(GcState& aState) : mState(aState) {}

  void MarkGrayRoots(v8::GrayRootMarker& aMarker) override {
    JSRuntime* rt = mState.runtime;
    if (!rt->grayRootTracer) {
      return;
    }
    mozilla::TimeStamp start = mozilla::TimeStamp::Now();
    GrayRootTracer tracer(rt, aMarker);
    JS::SliceBudget budget = JS::SliceBudget::unlimited();
    gActiveGrayRootMarker = &aMarker;
    rt->grayRootTracer(&tracer, budget, rt->grayRootTracerData);
    gActiveGrayRootMarker = nullptr;
    mRootsEnd = mozilla::TimeStamp::Now();
    mRootsMs = (mRootsEnd - start).ToMilliseconds();
  }

  bool TracesWrappers() const override { return true; }

  uint16_t GrayHandleClassId() const override { return kCellHandleClassId; }

  void TraceWrapper(void* aWrappable, v8::GrayWrapperMarker& aMarker) override {
    static_cast<Anchor*>(static_cast<v8::Object::Wrappable*>(aWrappable))
        ->TraceGray(mState.runtime, aMarker);
  }

  void GrayMarkingFinished(const v8::GrayMarkingResult& aResult) override {
    mozilla::TimeStamp start = mozilla::TimeStamp::Now();
    GrayInput input;
    size_t count = 0;
    aResult.TakeRecords(&input.objectChunks, &input.edgeChunks);
    size_t nodeCount = 0;
    for (const std::vector<uintptr_t>& chunk : input.objectChunks) {
      nodeCount += chunk.size();
    }
    size_t edgeCount = 0;
    for (const std::vector<v8::GrayMarkingEdge>& chunk : input.edgeChunks) {
      edgeCount += chunk.size();
    }
    const uintptr_t* tables = aResult.EphemeronTables(&count);
    input.tables.assign(tables, tables + count);
    const v8::GrayMarkingEphemeron* ephemerons = aResult.Ephemerons(&count);
    input.ephemerons.assign(ephemerons, ephemerons + count);
    const size_t ephemeronCount = count;
    const v8::GrayMarkingWeakRef* refs = aResult.WeakRefs(&count);
    input.weakRefs.assign(refs, refs + count);
    const uintptr_t* seeds = aResult.ReblackSeeds(&count);
    input.reblackSeeds.assign(seeds, seeds + count);
    mozilla::TimeStamp copied = mozilla::TimeStamp::Now();
    size_t handleCount = 0;
    const v8::GrayMarkingHandle* handles = aResult.GrayHandles(&handleCount);
    input.cells.reserve(handleCount);
    for (size_t i = 0; i < handleCount; i++) {
      CellTail* tail = reinterpret_cast<CellTail*>(
          handles[i].global - offsetof(CellTail, handle));
      if (tail->kind != CellKind::Object) {
        continue;
      }
      if (tail->managed && !tail->marked) {
        continue;
      }
      ObjectCell* cell = ObjectCell::fromTail(tail);
      if (!cell->shape) {
        continue;
      }
      uintptr_t inner = 0;
      const JSClass* clasp = cell->shape->base.clasp;
      if (clasp && (clasp->flags & JSCLASS_IS_GLOBAL)) {
        inner = aResult.InnerGlobalOfProxy(handles[i].object);
      }
      input.cells.push_back(
          {JS::GCCellPtr(cell->asObject()), handles[i].object, inner});
    }
    std::vector<Anchor*> grayAnchors;
    TakeGrayAnchors(mState.runtime, &grayAnchors);
    for (Anchor* anchor : grayAnchors) {
      uintptr_t address = aResult.AddressOf(anchor->Wrapper());
      if (!address) {
        continue;
      }
      ObjectCell* cell = anchor->Cell();
      if (!cell) {
        input.anchors.emplace_back(anchor, address);
        continue;
      }
      uintptr_t inner = 0;
      const JSClass* clasp = cell->shape ? cell->shape->base.clasp : nullptr;
      if (clasp && (clasp->flags & JSCLASS_IS_GLOBAL)) {
        inner = aResult.InnerGlobalOfProxy(address);
      }
      input.cells.push_back({JS::GCCellPtr(cell->asObject()), address, inner});
    }
    input.directHandles.reserve(mState.runtime->promotedDirectCount);
    for (DirectHandle* dh = mState.runtime->promotedDirectHead; dh;
         dh = dh->mNext) {
      dh->mFlags &= ~DirectHandle::kFlagExposedWhileGrayPending;
      if (!*dh || dh->mIsLocal) {
        continue;
      }
      const auto* global =
          reinterpret_cast<const v8::Global<v8::Value>*>(&dh->mSlot);
      if (uintptr_t address = aResult.AddressOf(*global)) {
        input.directHandles.emplace_back(dh, address);
      }
    }
    mozilla::TimeStamp snapped = mozilla::TimeStamp::Now();
    const size_t snappedCount = input.cells.size();
    JSRuntime* rt = mState.runtime;
    uint64_t epoch = ++mState.grayEpoch;
    std::shared_ptr<v8::TaskRunner> runner =
        CurrentPlatform()->GetForegroundTaskRunner(rt->isolate);
    auto pending = std::make_shared<PendingGrayBuild>();
    mState.pendingGray = pending;
    CurrentPlatform()->PostTaskOnWorkerThread(
        v8::TaskPriority::kUserVisible,
        std::make_unique<BuildGrayTask>(std::move(input), std::move(pending),
                                        std::move(runner), rt, epoch,
                                        !rt->synchronousGc));
    mState.grayPending = true;
    SetZoneReadBarrier(mState, true);
    static const bool sLog = !!getenv("VGE_GC_LOG");
    if (sLog) {
      mozilla::TimeStamp end = mozilla::TimeStamp::Now();
      fprintf(stderr,
              "VGEGRAY roots %.3f closure %.3f client %.3f copy %.3f snap "
              "%.3f gray %zu edges %zu ephemerons %zu cells %zu snapped %zu "
              "young %zu strings %lld created_strings %lld dead %zu\n",
              mRootsMs, (start - mRootsEnd).ToMilliseconds(),
              (end - start).ToMilliseconds(),
              (copied - start).ToMilliseconds(),
              (snapped - copied).ToMilliseconds(), nodeCount, edgeCount,
              ephemeronCount, mState.runtime->objectCells.size(),
              snappedCount, mState.runtime->youngTails.size(),
              static_cast<long long>(gLiveStringCells.load()),
              static_cast<long long>(gCreatedStringCells.load()),
              mState.runtime->deadTails.size());
      fflush(stderr);
    }
  }

 private:
  double mRootsMs = 0;
  mozilla::TimeStamp mRootsEnd;
  GcState& mState;
};

}

void InstallGrayMarkingClient(GcState& aState) {
  aState.grayMarkingClient = std::make_unique<CellGrayMarkingClient>(aState);
  v8::SetGrayMarkingClient(aState.runtime->isolate,
                           aState.grayMarkingClient.get());
}

void InvalidateGrayBits(GcState& aState) {
  for (JS::GCCellPtr thing : aState.coloredCells) {
    if (IsVgeCell(thing.asCell())) {
      ClearColor(thing);
    }
  }
  aState.coloredCells.clear();
  aState.grayCells.clear();
  for (Anchor* anchor : aState.coloredAnchors) {
    anchor->SetGray(false);
  }
  aState.coloredAnchors.clear();
  for (const DirectHandle* dh : aState.grayDirectHandles) {
    dh->mFlags &= ~DirectHandle::kFlagGray;
    dh->mGrayIdx = DirectHandle::kNoIndex;
  }
  aState.grayDirectHandles.clear();
  aState.destroyedDirectHandlesWhileGrayPending.clear();
  if (aState.pendingGray) {
    aState.pendingGray->cancelled.store(true, std::memory_order_relaxed);
    aState.pendingGray.reset();
  }
  aState.grayPending = false;
  aState.exposedWhileGrayPending.clear();
  for (Anchor* anchor : aState.exposedAnchorsWhileGrayPending) {
    anchor->ClearExposedWhileGrayPending();
  }
  aState.exposedAnchorsWhileGrayPending.clear();
  if (!aState.v8Marking) {
    SetZoneReadBarrier(aState, false);
  }
  if (!aState.jsEdges.empty() || !aState.lazyGraph.cellAt.empty()) {
    struct FreeGrayTask final : public v8::Task {
      std::unordered_map<js::gc::Cell*, std::vector<JS::GCCellPtr>> edges;
      LazyGrayGraph graph;
      void Run() override {
        edges.clear();
        graph.Clear();
      }
    };
    auto task = std::make_unique<FreeGrayTask>();
    task->edges = std::move(aState.jsEdges);
    task->graph = std::move(aState.lazyGraph);
    aState.jsEdges.clear();
    aState.lazyGraph.Clear();
    CurrentPlatform()->PostTaskOnWorkerThread(
        v8::TaskPriority::kBestEffort, std::move(task));
  } else {
    aState.jsEdges.clear();
    aState.lazyGraph.Clear();
  }
  aState.weakMapEntries.clear();
  aState.weakRefTargets.clear();
  aState.grayBitsValid = false;
}

void InvalidateUbiGraph(GcState& aState) {
  aState.ubiValid = false;
  aState.ubiEdges.clear();
  aState.ubiSizes.clear();
  aState.ubiRoots.clear();
}

bool BuildFullCellGraph(JSContext* aCx) {
  EnsureHooks(aCx);
  GcState& state = StateOf(aCx->runtime);
  JSRuntime* rt = aCx->runtime;
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope outer(isolate);
  const v8::HeapSnapshot* snapshot =
      TakeReportSnapshot(aCx, v8::HeapProfiler::HeapSnapshotOptions());
  if (!snapshot) {
    return false;
  }
  InvalidateUbiGraph(state);
  uint64_t startCount = GcCount(state);
  HeapGraph graph(aCx, snapshot);
  auto deleteSnapshot = mozilla::MakeScopeExit(
      [&] { const_cast<v8::HeapSnapshot*>(snapshot)->Delete(); });

  std::vector<JS::GCCellPtr> embedderRoots;
  {
    CellCollector collector(rt, embedderRoots);
    TraceBlackRoots(rt, &collector);
    if (rt->grayRootTracer) {
      JS::SliceBudget budget = JS::SliceBudget::unlimited();
      rt->grayRootTracer(&collector, budget, rt->grayRootTracerData);
    }
  }

  std::vector<uint8_t> seen(graph.size(), 0);
  std::vector<uint32_t> work;
  std::vector<uint32_t> children;
  for (JS::GCCellPtr thing : embedderRoots) {
    state.ubiRoots.push_back(thing);
    int32_t index = graph.IndexOfCell(thing);
    if (index >= 0 && !seen[index]) {
      seen[index] = 1;
      work.push_back(uint32_t(index));
    }
  }
  int32_t snapshotRoot = graph.RootIndex();
  if (snapshotRoot >= 0) {
    children.clear();
    graph.CellChildren(uint32_t(snapshotRoot), children);
    for (uint32_t m : children) {
      JS::GCCellPtr cell = graph.CellAt(m);
      state.ubiRoots.push_back(cell);
      if (!seen[m]) {
        seen[m] = 1;
        work.push_back(m);
      }
    }
  }
  while (!work.empty()) {
    uint32_t n = work.back();
    work.pop_back();
    JS::GCCellPtr from = graph.CellAt(n);
    if (!from) {
      continue;
    }
    state.ubiSizes[from.asCell()] = graph.ShallowSize(n);
    children.clear();
    graph.CellChildren(n, children);
    std::vector<JS::GCCellPtr>& edges = state.ubiEdges[from.asCell()];
    for (uint32_t m : children) {
      edges.push_back(graph.CellAt(m));
      if (!seen[m]) {
        seen[m] = 1;
        work.push_back(m);
      }
    }
  }
  if (GcCount(state) != startCount) {
    InvalidateUbiGraph(state);
    return false;
  }
  state.ubiValid = true;
  return true;
}

const v8::HeapSnapshot* TakeReportSnapshot(
    JSContext* aCx, const v8::HeapProfiler::HeapSnapshotOptions& aOptions) {
  EnsureHooks(aCx);
  return aCx->isolate->GetHeapProfiler()->TakeHeapSnapshot(aOptions);
}

}

using namespace vge::jsapi;
using namespace vge::jsapi::gc;

namespace {

class UnmarkGrayTracer final : public JS::CallbackTracer {
 public:
  explicit UnmarkGrayTracer(JSRuntime* aRuntime)
      : JS::CallbackTracer(aRuntime, JS::TracerKind::UnmarkGray,
                           JS::WeakMapTraceAction::TraceKeysAndValues) {}

  bool onChild(JS::GCCellPtr aThing, const char* aName) override {
    if (aThing && IsVgeCell(aThing.asCell()) && IsGray(aThing.asCell())) {
      SetColorBit(aThing.asCell(), js::gc::ColorBit::BlackBit, true);
      SyncAnchorGray(aThing, false);
      mUnmarked = true;
      mStack.push_back(aThing);
    }
    return true;
  }

  bool Run(JS::GCCellPtr aThing) {
    mUnmarked = false;
    GcState* state = runtime() ? MaybeStateOf(runtime()) : nullptr;
    onChild(aThing, "root");
    while (!mStack.empty()) {
      JS::GCCellPtr next = mStack.back();
      mStack.pop_back();
      if (!next || !IsVgeCell(next.asCell())) {
        continue;
      }
      if (next.is<JSObject>()) {
        TraceObjectCellChildren(this, ObjectCell::from(&next.as<JSObject>()));
      }
      if (!state) {
        continue;
      }
      if (state->ubiValid) {
        auto it = state->ubiEdges.find(next.asCell());
        if (it != state->ubiEdges.end()) {
          for (JS::GCCellPtr edge : it->second) {
            onChild(edge, "js edge");
          }
        }
        continue;
      }
      LazyGrayGraph& g = state->lazyGraph;
      uint32_t start = AddressIndex::kNone;
      auto found = g.cellToNode.find(next.asCell());
      if (found != g.cellToNode.end()) {
        start = found->second;
      } else if (next.is<JSObject>()) {
        ObjectCell* objCell = ObjectCell::from(&next.as<JSObject>());
        if (IsCompactCell(objCell) && !CompactCellDead(objCell)) {
          auto foundAnchor = g.anchorToNode.find(CompactAnchor(objCell));
          if (foundAnchor != g.anchorToNode.end()) {
            start = foundAnchor->second;
          }
        }
      }
      if (start == AddressIndex::kNone) {
        continue;
      }
      if (g.unmarkedNode.size() != g.cellAt.size()) {
        g.unmarkedNode.assign(g.cellAt.size(), 0);
      }
      if (g.unmarkedNode[start]) {
        continue;
      }
      g.unmarkedNode[start] = 1;
      mNodeStack.push_back(start);
      while (!mNodeStack.empty()) {
        uint32_t n = mNodeStack.back();
        mNodeStack.pop_back();
        for (uint32_t e = g.offsets[n]; e < g.offsets[n + 1]; e++) {
          uint32_t m = g.targets[e];
          if (g.unmarkedNode[m]) {
            continue;
          }
          g.unmarkedNode[m] = 1;
          if (g.cellAt[m]) {
            onChild(g.cellAt[m], "js edge");
          } else if (m < g.anchorAt.size() && g.anchorAt[m]) {
            Anchor* anchor = g.anchorAt[m];
            anchor->SetGray(false);
            if (ObjectCell* c = anchor->Cell()) {
              onChild(JS::GCCellPtr(c->asObject()), "js edge");
            } else {
              mNodeStack.push_back(m);
            }
          } else {
            mNodeStack.push_back(m);
          }
        }
      }
    }
    return mUnmarked;
  }

 private:
  std::vector<JS::GCCellPtr> mStack;
  std::vector<uint32_t> mNodeStack;
  bool mUnmarked = false;
};

}

namespace vge::jsapi::gc {

size_t UnmarkGrayBatch(GcState& aState,
                       const std::vector<JS::GCCellPtr>& aExposed,
                       const std::vector<Anchor*>& aExposedAnchors) {
  if (aExposed.empty() && aExposedAnchors.empty()) {
    return 0;
  }
  UnmarkGrayTracer tracer(aState.runtime);
  size_t unmarked = 0;
  for (JS::GCCellPtr thing : aExposed) {
    if (IsVgeCell(thing.asCell()) && IsGray(thing.asCell())) {
      unmarked += tracer.Run(thing);
    }
  }
  for (Anchor* anchor : aExposedAnchors) {
    if (anchor->IsGray()) {
      anchor->SetGray(false);
      if (ObjectCell* cell = anchor->Cell()) {
        unmarked += tracer.Run(JS::GCCellPtr(cell->asObject()));
      }
    }
  }
  return unmarked;
}

void UnmarkGrayDirectHandle(JSRuntime* aRuntime, const DirectHandle* aHandle) {
  if (!aRuntime || !aHandle) {
    return;
  }
  GcState* state = MaybeStateOf(aRuntime);
  if (!state || state->grayPending) {
    return;
  }
  LazyGrayGraph& g = state->lazyGraph;
  auto it = g.directHandleToNode.find(aHandle);
  if (it == g.directHandleToNode.end()) {
    return;
  }
  uint32_t start = it->second;
  if (start >= g.cellAt.size()) {
    return;
  }
  if (g.unmarkedNode.size() != g.cellAt.size()) {
    g.unmarkedNode.assign(g.cellAt.size(), 0);
  }
  if (g.unmarkedNode[start]) {
    return;
  }
  UnmarkGrayTracer tracer(aRuntime);
  g.unmarkedNode[start] = 1;
  std::vector<uint32_t> stack;
  stack.push_back(start);
  while (!stack.empty()) {
    uint32_t n = stack.back();
    stack.pop_back();
    for (uint32_t e = g.offsets[n]; e < g.offsets[n + 1]; e++) {
      uint32_t m = g.targets[e];
      if (g.unmarkedNode[m]) {
        continue;
      }
      g.unmarkedNode[m] = 1;
      if (g.cellAt[m]) {
        tracer.Run(g.cellAt[m]);
      } else if (m < g.anchorAt.size() && g.anchorAt[m]) {
        Anchor* anchor = g.anchorAt[m];
        anchor->SetGray(false);
        if (ObjectCell* c = anchor->Cell()) {
          tracer.Run(JS::GCCellPtr(c->asObject()));
        } else {
          stack.push_back(m);
        }
      } else {
        stack.push_back(m);
      }
    }
  }
}

}

JS_PUBLIC_API bool JS::UnmarkGrayGCThingRecursively(JS::GCCellPtr thing) {
  if (!thing || !IsVgeCell(thing.asCell())) {
    return false;
  }
  JSRuntime* rt = vge::jsapi::Runtime();
  if (!rt) {
    return false;
  }
  if (GcState* state = MaybeStateOf(rt)) {
    if (!TryApplyGrayBits(*state)) {
      state->exposedWhileGrayPending.push_back(thing);
      return false;
    }
  }
  UnmarkGrayTracer tracer(rt);
  return tracer.Run(thing);
}

JS_PUBLIC_API bool js::gc::detail::CanCheckGrayBits(
    const js::gc::TenuredCell* cell) {
  JSRuntime* rt = vge::jsapi::Runtime();
  GcState* state = rt ? MaybeStateOf(rt) : nullptr;
  if (state && !TryApplyGrayBits(*state)) {
    return false;
  }
  return state && state->grayBitsValid && !state->v8Marking;
}

JS_PUBLIC_API bool js::gc::detail::CellIsMarkedGrayIfKnown(
    const js::gc::TenuredCell* cell) {
  js::gc::Cell* c =
      reinterpret_cast<js::gc::Cell*>(const_cast<js::gc::TenuredCell*>(cell));
  if (!IsVgeCell(c)) {
    return false;
  }
  if (!CanCheckGrayBits(cell)) {
    return false;
  }
  return IsGray(c);
}

JS_PUBLIC_API void JS_SetGrayGCRootsTracer(JSContext* cx,
                                           JSGrayRootsTracer traceOp,
                                           void* data) {
  EnsureHooks(cx);
  GcState& state = StateOf(cx->runtime);
  state.embedderGrayTracer = traceOp;
  state.embedderGrayData = data;
  cx->runtime->grayRootTracer = traceOp;
  cx->runtime->grayRootTracerData = data;
}

JS_PUBLIC_API void JS_SetObjectsTenuredCallback(JSContext* cx,
                                                JSObjectsTenuredCallback cb,
                                                void* data) {
  EnsureHooks(cx);
  GcState& state = StateOf(cx->runtime);
  state.tenuredCallback = cb;
  state.tenuredData = data;
}

JS_PUBLIC_API JS::DoCycleCollectionCallback JS::SetDoCycleCollectionCallback(
    JSContext* cx, JS::DoCycleCollectionCallback callback) {
  GcState& state = StateOf(cx->runtime);
  JS::DoCycleCollectionCallback prior = state.cycleCollectionCallback;
  state.cycleCollectionCallback = callback;
  return prior;
}

JS_PUBLIC_API void JS::MaybeClearWeakRefTargets(
    JSRuntime* runtime, JS::ShouldClearWeakRefTargetCallback callback,
    void* data) {
  GcState& state = StateOf(runtime);
  EnsureGrayBits(state);
  std::vector<std::pair<JSObject*, JSObject*>> kept;
  for (auto& [ref, target] : state.weakRefTargets) {
    if (!callback(JS::GCCellPtr(target), data)) {
      kept.emplace_back(ref, target);
    }
  }
  state.weakRefTargets = std::move(kept);
}

JS_PUBLIC_API void js::TraceWeakMaps(js::WeakMapTracer* trc) {
  GcState& state = StateOf(trc->runtime);
  EnsureGrayBits(state);
  for (const WeakMapEntry& entry : state.weakMapEntries) {
    trc->trace(entry.map, entry.key, entry.value);
  }
}

JS_PUBLIC_API bool js::AreGCGrayBitsValid(JSRuntime* rt) {
  GcState* state = MaybeStateOf(rt);
  if (state) {
    EnsureGrayBits(*state);
  }
  return state && state->grayBitsValid;
}

JS_PUBLIC_API bool js::ZoneGlobalsAreAllGray(JS::Zone* zone) {
  JSRuntime* rt = JS::shadow::Zone::from(zone)->runtimeFromAnyThread();
  if (GcState* state = MaybeStateOf(rt)) {
    EnsureGrayBits(*state);
  }
  for (JS::Realm* realm : rt->realms) {
    if (realm->contextDead) {
      continue;
    }
    JSObject* global = realm->global;
    if (!global || !IsGray(reinterpret_cast<js::gc::Cell*>(global))) {
      return false;
    }
  }
  return true;
}

JS_PUBLIC_API void js::TraceGrayWrapperTargets(JSTracer* trc, JS::Zone* zone) {
  JSRuntime* rt = JS::shadow::Zone::from(zone)->runtimeFromAnyThread();
  GcState& state = StateOf(rt);
  EnsureGrayBits(state);
  std::vector<JS::GCCellPtr> gray = state.grayCells;
  for (JS::GCCellPtr thing : gray) {
    if (!thing.is<JSObject>()) {
      continue;
    }
    JSObject* wrapper = &thing.as<JSObject>();
    if (!js::IsCrossCompartmentWrapper(wrapper)) {
      continue;
    }
    JSObject* target = js::GetProxyTargetObject(wrapper);
    if (target && IsVgeCell(target) &&
        IsGray(reinterpret_cast<js::gc::Cell*>(target))) {
      js::UnsafeTraceManuallyBarrieredEdge(trc, &target, "gray CCW target");
    }
  }
}

JS_PUBLIC_API void js::IterateGrayObjects(JS::Zone* zone,
                                          js::IterateGCThingCallback cellCallback,
                                          void* data) {
  JSRuntime* rt = JS::shadow::Zone::from(zone)->runtimeFromAnyThread();
  GcState& state = StateOf(rt);
  EnsureGrayBits(state);
  JS::AutoCheckCannotGC nogc;
  std::vector<JS::GCCellPtr> gray = state.grayCells;
  for (JS::GCCellPtr thing : gray) {
    if (thing.is<JSObject>() && IsGray(thing.asCell()) && LiveRef(thing)) {
      cellCallback(data, thing, nogc);
    }
  }
  std::vector<Anchor*> anchors = state.coloredAnchors;
  for (Anchor* anchor : anchors) {
    if (anchor->IsGray() && !anchor->Wrapper().IsEmpty() && !anchor->Cell() &&
        anchor->ReflectorShape()) {
      if (ObjectCell* cell = EnsureAnchorCell(anchor, "cc-iterate-gray")) {
        cellCallback(data, JS::GCCellPtr(cell->asObject()), nogc);
      }
    }
  }
}

namespace {

uint32_t FindLazyCellNode(LazyGrayGraph& aGraph, js::gc::Cell* aCell) {
  auto found = aGraph.cellToNode.find(aCell);
  if (found != aGraph.cellToNode.end()) {
    return found->second;
  }
  if (CellChunkHoldsObjects(aCell)) {
    ObjectCell* objCell = ObjectCell::from(reinterpret_cast<JSObject*>(aCell));
    if (objCell->shape && IsCompactCell(objCell) && !CompactCellDead(objCell)) {
      Anchor* anchor = CompactAnchor(objCell);
      auto foundAnchor = aGraph.anchorToNode.find(anchor);
      if (foundAnchor != aGraph.anchorToNode.end()) {
        uint32_t node = foundAnchor->second;
        aGraph.cellAt[node] = JS::GCCellPtr(objCell->asObject());
        aGraph.cellToNode.emplace(aCell, node);
        return node;
      }
    }
  }
  return AddressIndex::kNone;
}

void EmitLazyDirectChildren(LazyGrayGraph& aGraph, uint32_t aNode,
                            JS::GCCellPtr aSkipSelf, JSTracer* aTracer,
                            js::VgeGrayPureNodeCallback aOnPureNode,
                            void* aData, bool aWantAllTraces) {
  if (aNode >= aGraph.cellAt.size() || aNode + 1 >= aGraph.offsets.size()) {
    return;
  }
  if (aGraph.unmarkedNode.size() != aGraph.cellAt.size()) {
    aGraph.unmarkedNode.assign(aGraph.cellAt.size(), 0);
  }
  for (uint32_t e = aGraph.offsets[aNode]; e < aGraph.offsets[aNode + 1]; e++) {
    uint32_t m = aGraph.targets[e];
    if (!aWantAllTraces && aGraph.unmarkedNode[m]) {
      continue;
    }
    JS::GCCellPtr target = aGraph.cellAt[m];
    if (!target && m < aGraph.anchorAt.size() && aGraph.anchorAt[m]) {
      Anchor* anchor = aGraph.anchorAt[m];
      if (!anchor->Wrapper().IsEmpty() &&
          (anchor->Cell() || anchor->ReflectorShape())) {
        if (ObjectCell* cell = EnsureAnchorCell(anchor, "cc-gray-edge")) {
          target = JS::GCCellPtr(cell->asObject());
          aGraph.cellAt[m] = target;
          aGraph.cellToNode.emplace(target.asCell(), m);
        }
      }
    }
    if (target) {
      if (target != aSkipSelf) {
        DispatchEdge(aTracer, &target, "js edge");
      }
    } else if (aOnPureNode) {
      aOnPureNode(aData, &aGraph.unmarkedNode[m]);
    }
  }
}

}

JS_PUBLIC_API bool js::VgeTraceLazyGrayCellChildren(
    JSRuntime* aRt, JS::GCCellPtr aThing, JSTracer* aTracer,
    VgeGrayPureNodeCallback aOnPureNode, void* aData, bool aWantAllTraces) {
  if (!aThing || !IsVgeCell(aThing.asCell())) {
    return true;
  }
  if (aThing.is<JSObject>()) {
    TraceObjectCellChildren(aTracer, ObjectCell::from(&aThing.as<JSObject>()));
  }
  GcState* state = aRt ? MaybeStateOf(aRt) : nullptr;
  if (!state) {
    return true;
  }
  if (state->ubiValid) {
    return false;
  }
  EnsureGrayBits(*state);
  uint32_t start = FindLazyCellNode(state->lazyGraph, aThing.asCell());
  if (start == AddressIndex::kNone) {
    return true;
  }
  EmitLazyDirectChildren(state->lazyGraph, start, aThing, aTracer, aOnPureNode,
                         aData, aWantAllTraces);
  return true;
}

JS_PUBLIC_API void js::VgeTraceLazyGrayPureNode(
    JSRuntime* aRt, void* aPureNodePtr, JSTracer* aTracer,
    VgeGrayPureNodeCallback aOnPureNode, void* aData, bool aWantAllTraces) {
  GcState* state = aRt ? MaybeStateOf(aRt) : nullptr;
  if (!state || state->grayPending || !state->grayBitsValid) {
    return;
  }
  LazyGrayGraph& g = state->lazyGraph;
  const uint8_t* base = g.unmarkedNode.data();
  const uint8_t* ptr = static_cast<const uint8_t*>(aPureNodePtr);
  if (!base || ptr < base || ptr >= base + g.unmarkedNode.size()) {
    return;
  }
  const uint32_t node = static_cast<uint32_t>(ptr - base);
  EmitLazyDirectChildren(g, node, JS::GCCellPtr(), aTracer, aOnPureNode, aData,
                         aWantAllTraces);
}

JS_PUBLIC_API bool js::VgeIsLazyGrayNodeStillGray(JSRuntime* aRt,
                                                  const void* aPureNodePtr) {
  GcState* state = aRt ? MaybeStateOf(aRt) : nullptr;
  if (!state || state->grayPending || !state->grayBitsValid) {
    return false;
  }
  const LazyGrayGraph& g = state->lazyGraph;
  const uint8_t* base = g.unmarkedNode.data();
  const uint8_t* ptr = static_cast<const uint8_t*>(aPureNodePtr);
  if (!base || ptr < base || ptr >= base + g.unmarkedNode.size()) {
    return false;
  }
  return *ptr == 0;
}
