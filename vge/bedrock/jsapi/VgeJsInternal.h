#ifndef vge_bedrock_jsapi_VgeJsInternal_h
#define vge_bedrock_jsapi_VgeJsInternal_h

#include <atomic>
#include <mutex>
#include <stdint.h>

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jsapi.h"
#include "jsfriendapi.h"
#include "js/Class.h"
#include "js/GCAPI.h"
#include "js/Promise.h"
#include "js/Warnings.h"
#include "js/friend/CycleCollector.h"
#include "mozilla/Maybe.h"
#include "js/HeapAPI.h"
#include "js/Proxy.h"
#include "js/TracingAPI.h"
#include "js/shadow/Object.h"
#include "js/shadow/Realm.h"
#include "js/shadow/Shape.h"
#include "js/shadow/String.h"
#include "js/shadow/Symbol.h"
#include "js/shadow/Zone.h"
#include "mozilla/LinkedList.h"
#include "cppgc/allocation.h"
#include "cppgc/garbage-collected.h"
#include "cppgc/persistent.h"
#include "cppgc/prefinalizer.h"
#include "cppgc/visitor.h"
#include "v8-cppgc.h"
#include "v8-gray-marking.h"
#include "v8.h"

namespace vge::jsapi {

bool InitGeckoSharedICU();
void SetCdpRealmHooks(void (*aOnCreate)(JSContext*, JS::Realm*),
                      void (*aOnDestroy)(JS::Realm*));
void NotifyCdpRealmCreated(JSContext* aCx, JS::Realm* aRealm);
void NotifyCdpRealmDestroyed(JS::Realm* aRealm);

class Anchor;
struct Shape;

enum class CellKind : uint8_t { Object, String, Symbol, BigInt, Script };

constexpr size_t kObjectHeaderWords = 3;
constexpr size_t kFixedSlots = JS::shadow::Object::MAX_FIXED_SLOTS;

struct DirectNamedProperty {
  v8::Local<v8::Value> name;
  v8::Local<v8::Object> holder;
};

struct CellTail {
  CellKind kind;
  bool rootedThisGC;
  bool isAtom;
  bool classFinalized;
  bool managed;
  uint8_t marked;
  bool wrapperKey;
  bool pinned;
  uint32_t serial;
  uint32_t liveIndex;
  uint32_t youngIndex;
  v8::Global<v8::Value> handle;
  Anchor* anchor;
  CellTail* nextFree;
};

struct ObjectCell {
  Shape* shape;
  uintptr_t words[kObjectHeaderWords - 1 + kFixedSlots];

  CellTail& tail() { return reinterpret_cast<CellTail*>(this)[-1]; }
  static ObjectCell* fromTail(CellTail* aTail) {
    return reinterpret_cast<ObjectCell*>(aTail + 1);
  }

  inline JS::Value* fixedSlots();
  JS::Value* slots() { return reinterpret_cast<JS::Value*>(words[0]); }
  static constexpr size_t kMaxBytes = sizeof(Shape*) +
                                      sizeof(uintptr_t) * (kObjectHeaderWords - 1 + kFixedSlots);
  js::detail::ProxyDataLayout* proxyData() {
    return reinterpret_cast<js::detail::ProxyDataLayout*>(&words[0]);
  }
  JSObject* asObject() { return reinterpret_cast<JSObject*>(this); }
  static ObjectCell* from(const JSObject* aObj) {
    return reinterpret_cast<ObjectCell*>(const_cast<JSObject*>(aObj));
  }
};

struct StringCell {
  uintptr_t flags;
  const void* chars;
  const JSExternalStringCallbacks* external;
  std::atomic<uint32_t> charRefs;
  uint32_t spare;
  CellTail tail;

  JSString* asString() { return reinterpret_cast<JSString*>(this); }
  static StringCell* from(const JSString* aStr) {
    return reinterpret_cast<StringCell*>(const_cast<JSString*>(aStr));
  }
  uint32_t length() const { return uint32_t(flags >> 32); }
  bool latin1() const {
    return flags & JS::shadow::String::LATIN1_CHARS_BIT;
  }
};

template <typename Base, typename Char>
class CellStringResource final : public Base {
 public:
  CellStringResource(StringCell* aCell, const Char* aChars, size_t aLength,
                     bool aCounted)
      : mCell(aCell), mChars(aChars), mLength(aLength), mCounted(aCounted) {
    if (aCounted) {
      aCell->charRefs.fetch_add(1, std::memory_order_relaxed);
    }
  }
  const Char* data() const override { return mChars; }
  size_t length() const override { return mLength; }
  StringCell* Cell() const { return mCell; }
  void SetCell(StringCell* aCell) { mCell = aCell; }
  void Release() { Dispose(); }

  static const void* Vtable() {
    static CellStringResource probe(nullptr, nullptr, 0, false);
    return *reinterpret_cast<const void* const*>(&probe);
  }

 protected:
  void Dispose() override {
    if (mCounted) {
      mCell->charRefs.fetch_sub(1, std::memory_order_release);
    }
    delete this;
  }

 private:
  StringCell* mCell;
  const Char* mChars;
  size_t mLength;
  bool mCounted;
};

using CellOneByteResource =
    CellStringResource<v8::String::ExternalOneByteStringResource, char>;
using CellTwoByteResource =
    CellStringResource<v8::String::ExternalStringResource, uint16_t>;

StringCell* CellOfV8String(v8::Isolate* aIsolate,
                           v8::Local<v8::String> aString);

struct SymbolCell {
  void* header;
  uint32_t code;
  uint32_t pad;
  uintptr_t pad2[2];
  CellTail tail;

  JS::Symbol* asSymbol() { return reinterpret_cast<JS::Symbol*>(this); }
  static SymbolCell* from(const JS::Symbol* aSym) {
    return reinterpret_cast<SymbolCell*>(const_cast<JS::Symbol*>(aSym));
  }
};

struct BigIntCell {
  uintptr_t header;
  uintptr_t pad[3];
  CellTail tail;

  JS::BigInt* asBigInt() { return reinterpret_cast<JS::BigInt*>(this); }
  static BigIntCell* from(const JS::BigInt* aBig) {
    return reinterpret_cast<BigIntCell*>(const_cast<JS::BigInt*>(aBig));
  }
};

struct AtomKeyHash {
  using is_transparent = void;
  size_t operator()(std::u16string_view aKey) const {
    return std::hash<std::u16string_view>{}(aKey);
  }
};

struct AtomKeyEqual {
  using is_transparent = void;
  bool operator()(std::u16string_view aLeft, std::u16string_view aRight) const {
    return aLeft == aRight;
  }
};

using AtomTable =
    std::unordered_map<std::u16string, StringCell*, AtomKeyHash, AtomKeyEqual>;

void ForgetAtom(JSRuntime* aRuntime, StringCell* aCell);
JSString* PinAtom(JSString* aAtom);

struct DeferredObjectFree {
  ObjectCell* cell;
  JS::Value* slots;
  uint32_t bytes;
};

constexpr size_t kObjectPoolCount =
    (sizeof(CellTail) + ObjectCell::kMaxBytes) / sizeof(uintptr_t) + 1;

void* AllocObjectCell(size_t aBytes);
void FreeObjectCellMemory(ObjectCell* aCell, size_t aBytes);

struct CellPool {
  CellTail* freeList = nullptr;
  uint8_t* cursor = nullptr;
  uint8_t* limit = nullptr;
  uint8_t* committed = nullptr;
};

constexpr size_t kCompactCellBytes = sizeof(Shape*) + sizeof(uintptr_t);
constexpr uintptr_t kCompactDeadBit = 0x1;
constexpr uintptr_t kCompactWrapperKeyBit = 0x2;
constexpr uintptr_t kCompactTagMask = kCompactDeadBit | kCompactWrapperKeyBit;

struct CompactPool {
  ObjectCell* freeList = nullptr;
  uint8_t* cursor = nullptr;
  uint8_t* limit = nullptr;
  uint8_t* committed = nullptr;
};

ObjectCell* AllocCompactCell(size_t aBytes);
void FreeDeadCompactCells(JSRuntime* aRuntime);

struct Shape {
  JS::shadow::Shape shadow;
  JS::shadow::BaseShape base;
  uint32_t reservedSlots;
  bool isProxy;
  bool isFunction;
  bool instanceProtoSet;
  bool anchorSlots;
  bool compactProxy;
  uint32_t anchorWord;
  const v8::Global<v8::FunctionTemplate>* classTemplate;
  uint32_t fixedSlots;
  uint32_t cellBytes;
  v8::Global<v8::Object> boilerplate;
  JSObject* boilerplateProto;
};

inline JS::Value* ObjectCell::fixedSlots() {
  MOZ_ASSERT(!shape->anchorSlots);
  return reinterpret_cast<JS::Value*>(&words[kObjectHeaderWords - 1]);
}

struct ShapeCacheEntry {
  const JSClass* clasp;
  JS::Realm* realm;
  Shape* shape;
};

constexpr size_t kShapeCacheSize = 256;

Shape* ShapeFor(const JSClass* aClass, JS::Realm* aRealm);

extern const JSClass ArrayClass;

namespace buffers {
const JSClass* ClassForV8(v8::Local<v8::Object> aObject);
}

JS::Value* DynamicSlots(ObjectCell* aCell);
JS::Realm* RealmOfScript(const JSScript* aScript);
void FreeObjectCell(ObjectCell* aCell);
void DrainDeferredObjectFrees(JSRuntime* aRuntime, size_t aLimit);
void FreeStringChars(StringCell* aCell);

JSContext* CurrentContext();
struct DirectKey {
  explicit DirectKey(const char* aName);
  const char* name;
  uint32_t slot;
};

bool IsLazyGlobalName(v8::Local<v8::Context> aContext, v8::Local<v8::Object> aGlobal,
                      v8::Local<v8::Name> aName);
v8::Isolate* MainIsolate();
v8::Platform* CurrentPlatform();
void BindCellHandle(JSContext* aCx, CellTail* aTail, v8::Local<v8::Value> aValue, bool aStrong);
void ForgetTail(CellTail* aTail);
constexpr uint16_t kCellHandleClassId = 0x5643;
void TraceAnchoredCell(ObjectCell* aCell, JSTracer* aTracer);
namespace gc {
bool IsVgeCell(const void* aPtr);
}

inline void MarkManagedCell(CellTail* aTail, uint8_t aSite) {
  if (aTail && aTail->managed && !aTail->marked) {
    aTail->marked = aSite;
  }
}
void TraceCellSlots(ObjectCell* aCell, JSTracer* aTracer);
void TraceCellHooks(ObjectCell* aCell, JSTracer* aTracer);
void DetachManagedObjectCell(JSContext* aCx, ObjectCell* aCell);
JSObject* PinCell(JSObject* aObj);
ObjectCell* CellOfExternal(v8::Local<v8::Object> aObject,
                           v8::Local<v8::Value> aExternal);
void ForgetWrapperKey(JSContext* aCx, JSObject* aTarget);
void NoteWrapperKey(JSObject* aTarget);
size_t WrapperMapSize(JS::Compartment* aCompartment);
bool WrapperMapHas(JS::Compartment* aCompartment, JSObject* aTarget);
bool ObjectCellLive(JSObject* aObject);void NoteDeadAnchoredCell(CellTail* aTail);
void MakeCellWeak(CellTail* aTail);
JSString* AtomFromV8(JSContext* aCx, v8::Local<v8::String> aString);
JSString* AtomizeCell(JSContext* aCx, JSString* aStr);

void* AllocCell(size_t aSize);
void FreeCell(void* aCell, size_t aSize);
bool IsCellAddress(const void* aPtr);
bool CellChunkHoldsObjects(const void* aCell);
void ReleaseCellChunks(JSRuntime* aRuntime);

CellTail* NonObjectTailOf(js::gc::Cell* aCell, JS::TraceKind aKind);

ObjectCell* NewObjectCell(JSContext* aCx, Shape* aShape,
                          v8::Local<v8::Object> aObject, bool aAnchored);
JSObject* ObjectFromV8(JSContext* aCx, v8::Local<v8::Object> aObject);
JSObject* ExistingObjectFromV8(JSContext* aCx, v8::Local<v8::Object> aObject);
struct NativeTemplate;
const NativeTemplate* NativeTemplateOfFunction(JSContext* aCx,
                                               v8::Local<v8::Function> aFunction);
ObjectCell* NativeTemplateCell(JSContext* aCx, const NativeTemplate* aTemplate,
                               v8::Local<v8::Function> aFunction);
NativeTemplate* FindNativeTemplate(JSContext* aCx, JSNative aNative,
                                   const JSJitInfo* aInfo, unsigned aNargs,
                                   JS::HandleId aId, unsigned aKind);
NativeTemplate* CreateNativeTemplate(JSContext* aCx, JSNative aNative,
                                     const JSJitInfo* aInfo, unsigned aNargs,
                                     JS::HandleId aId, unsigned aKind,
                                     JS::HandleString aName);
v8::Local<v8::Function> NativeTemplateFunction(JSContext* aCx,
                                               const NativeTemplate* aTemplate);
v8::Local<v8::Object> ToV8(JSContext* aCx, JSObject* aObj);
v8::Local<v8::Object> OwnV8(JSContext* aCx, JSObject* aObj);
v8::Local<v8::Value> OwnV8Value(JSContext* aCx, const JS::Value& aValue);
JSObject* AttachedWindowProxy(JSObject* aGlobal);
bool IsGlobalProxyWindow(JSObject* aObj);
bool IsWebCompartment(JS::Compartment* aCompartment);
bool IsWindowOrLocation(JSObject* aObj);
JSObject* WebCrossOriginTarget(JSObject* aWrapper);
bool WrapCrossOriginForCaller(JSContext* aCx, JS::MutableHandleObject aObj);
bool IsWindowGlobalClass(const JSClass* aClass);
v8::Local<v8::Object> TakeNextGlobalProxy(JSContext* aCx);
v8::Local<v8::Value> RealmSecurityToken(JSContext* aCx, JS::Realm* aRealm);
namespace proxy {
void InstallWindowAccessCheck(v8::Local<v8::ObjectTemplate> aTemplate);
void AppendWindowAccessCheckExternalRefs(std::vector<intptr_t>& aRefs);
}

const intptr_t* GetPrebakedSnapshotExternalReferences();
bool EnsurePrebakedCustomSnapshot(v8::StartupData* aOutBlob);
void MarkCustomSnapshotImported(const v8::StartupData& aBlob);
const v8::StartupData* GetActiveCustomSnapshotBlob();

JSString* StringFromV8(JSContext* aCx, v8::Local<v8::String> aString);
v8::Local<v8::String> ToV8(JSContext* aCx, JSString* aStr);
JS::Symbol* SymbolFromV8(JSContext* aCx, v8::Local<v8::Symbol> aSymbol);
v8::Local<v8::Symbol> ToV8(JSContext* aCx, JS::Symbol* aSym);
JS::BigInt* BigIntFromV8(JSContext* aCx, v8::Local<v8::BigInt> aBigInt);
v8::Local<v8::BigInt> ToV8(JSContext* aCx, JS::BigInt* aBig);

bool ValueFromV8(JSContext* aCx, v8::Local<v8::Value> aValue,
                 JS::MutableHandleValue aResult);
JS::Value ValueFromV8(JSContext* aCx, v8::Local<v8::Value> aValue);
v8::Local<v8::Value> ToV8(JSContext* aCx, const JS::Value& aValue);

bool IdFromV8(JSContext* aCx, v8::Local<v8::Value> aKey,
              JS::MutableHandleId aResult);
v8::Local<v8::Value> ToV8(JSContext* aCx, jsid aId);

class Anchor final : public v8::Object::Wrappable {
  CPPGC_USING_PRE_FINALIZER(Anchor, PreFinalize);

 public:
  static constexpr uint32_t kNoIndex = (1u << 26) - 1;

  explicit Anchor(ObjectCell* aCell)
      : mCell(aCell),
        mShape(nullptr),
        mIndex(kNoIndex),
        mClassFinalized(0),
        mRootedThisGC(0),
        mWrapperKey(0),
        mCellDemanded(0),
        mGray(0),
        mExposedWhileGrayPending(0) {}
  ~Anchor();
  const char* GetHumanReadableName() const override { return "VgeAnchor"; }
  void Trace(cppgc::Visitor* aVisitor) const override;
  void TraceGray(JSRuntime* aRuntime, v8::GrayWrapperMarker& aMarker) const;
  ObjectCell* Cell() const { return mCell; }
  void SetCell(ObjectCell* aCell) { mCell = aCell; }
  Shape* ReflectorShape() const { return mShape; }
  void SetReflectorShape(Shape* aShape) { mShape = aShape; }
  bool IsGray() const { return mGray != 0; }
  void SetGray(bool aValue) { mGray = aValue ? 1 : 0; }
  bool MarkExposedWhileGrayPending() {
    if (mExposedWhileGrayPending) {
      return false;
    }
    mExposedWhileGrayPending = 1;
    return true;
  }
  void ClearExposedWhileGrayPending() { mExposedWhileGrayPending = 0; }
  JS::Value* Slots() const {
    return reinterpret_cast<JS::Value*>(const_cast<Anchor*>(this) + 1);
  }
  void SetWrapper(v8::Isolate* aIsolate, v8::Local<v8::Object> aWrapper);
  const v8::TracedReference<v8::Object>& Wrapper() const { return mWrapper; }
  uint32_t Index() const { return mIndex; }
  void SetIndex(uint32_t aIndex) { mIndex = aIndex; }
  bool ClassFinalized() const { return mClassFinalized; }
  void SetClassFinalized() { mClassFinalized = 1; }
  bool RootedThisGC() const { return mRootedThisGC; }
  void SetRootedThisGC(bool aValue) { mRootedThisGC = aValue; }
  bool WrapperKey() const { return mWrapperKey; }
  void SetWrapperKey() { mWrapperKey = 1; }
  bool NoteCellDemand() {
    if (mCellDemanded) {
      return false;
    }
    mCellDemanded = 1;
    return true;
  }
  uint32_t& Serial() { return mSerial; }

 private:
  void PreFinalize();

  ObjectCell* mCell;
  Shape* mShape;
  uint32_t mIndex : 26;
  uint32_t mClassFinalized : 1;
  uint32_t mRootedThisGC : 1;
  uint32_t mWrapperKey : 1;
  uint32_t mCellDemanded : 1;
  uint32_t mGray : 1;
  uint32_t mExposedWhileGrayPending : 1;
  uint32_t mSerial = 0;
  v8::TracedReference<v8::Object> mWrapper;
};

extern const bool gDirectPathStats;

inline bool IsCompactCell(const ObjectCell* aCell) {
  return aCell->shape->anchorSlots || aCell->shape->compactProxy;
}

inline bool CompactCellDead(const ObjectCell* aCell) {
  return aCell->words[0] & kCompactDeadBit;
}

inline Anchor* CompactAnchor(const ObjectCell* aCell) {
  MOZ_ASSERT(!CompactCellDead(aCell));
  if (aCell->shape->compactProxy) {
    return reinterpret_cast<Anchor*>(aCell->words[aCell->shape->anchorWord]);
  }
  return reinterpret_cast<Anchor*>(aCell->words[0]) - 1;
}

void NoteCellDemandReason(const void* aAnchor, const char* aReason);
void ForgetCellDemandReasons(const void* aAnchor);
size_t CellDemandMaskCount();
extern bool (*gDocumentNamesBlockBuiltins)();
extern thread_local Anchor* gFinalizingAnchor;
extern thread_local ObjectCell* gFinalizingTempCell;
extern thread_local v8::GrayRootMarker* gActiveGrayRootMarker;
extern thread_local JSRuntime* gActiveRootMarkerRuntime;

ObjectCell* EnsureAnchorCell(Anchor* aAnchor, const char* aReason);
void AnchorExposeToActiveJS(JSContext* aCx, Anchor* aAnchor);
void FinalizeCelllessAnchor(JSRuntime* aRuntime, Anchor* aAnchor);

struct V8WrapRequest {
  const void* target = nullptr;
  v8::Local<v8::Object>* out = nullptr;
  JS::Realm** realm = nullptr;
  V8WrapRequest* prev = nullptr;
};
extern thread_local V8WrapRequest* gV8WrapRequest;

class AutoV8WrapScope {
 public:
  AutoV8WrapScope(const void* aTarget, v8::Local<v8::Object>* aOut,
                  JS::Realm** aRealm)
      : mReq{aTarget, aOut, aRealm, gV8WrapRequest} {
    gV8WrapRequest = &mReq;
  }
  ~AutoV8WrapScope() { gV8WrapRequest = mReq.prev; }
  AutoV8WrapScope(const AutoV8WrapScope&) = delete;
  AutoV8WrapScope& operator=(const AutoV8WrapScope&) = delete;

 private:
  V8WrapRequest mReq;
};

inline void NoteCellDemandOf(ObjectCell* aCell, const char* aReason) {
  if (!gDirectPathStats || !aCell || !IsCompactCell(aCell) ||
      CompactCellDead(aCell)) {
    return;
  }
  Anchor* anchor = CompactAnchor(aCell);
  if (anchor == gFinalizingAnchor) {
    return;
  }
  if (anchor->NoteCellDemand()) {
    DirectCountPath(aReason);
  }
  NoteCellDemandReason(anchor, aReason);
}

void RegisterAnchor(JSRuntime* aRuntime, Anchor* aAnchor);
void FinishPhantomSweep(JSRuntime* aRuntime);
void ScheduleGraveyardDrain(JSRuntime* aRuntime);
void TakeGrayAnchors(JSRuntime* aRuntime, std::vector<Anchor*>* aOut);
void ClearGrayAnchors(JSRuntime* aRuntime);
void ForgetGrayAnchors(JSRuntime* aRuntime);
extern size_t gBarrierMarksInGC[3];
void UnregisterAnchor(JSRuntime* aRuntime, Anchor* aAnchor);

inline bool CellHasV8(const CellTail* aTail) {
  return aTail->anchor ? !aTail->anchor->Wrapper().IsEmpty()
                       : !aTail->handle.IsEmpty();
}

inline v8::Local<v8::Value> CellV8(v8::Isolate* aIsolate,
                                   const CellTail* aTail) {
  if (aTail->anchor) {
    return aTail->anchor->Wrapper().Get(aIsolate);
  }
  return aTail->handle.Get(aIsolate);
}

inline bool CellIs(const CellTail* aTail, v8::Local<v8::Object> aObject) {
  if (aTail->anchor) {
    return aTail->anchor->Wrapper() == aObject;
  }
  return aTail->handle == aObject;
}

inline void MarkCellDuringMarking(v8::Isolate* aIsolate,
                                  const CellTail* aTail) {
  if (aTail->anchor) {
    v8::MarkTracedDuringMarking(aIsolate, aTail->anchor->Wrapper());
  } else if (!aTail->handle.IsEmpty()) {
    v8::MarkGlobalDuringMarking(aIsolate, aTail->handle);
  }
}

template <typename Marker>
inline void MarkCellWith(Marker& aMarker, const CellTail* aTail) {
  if (aTail->anchor) {
    aMarker.Mark(aTail->anchor->Wrapper());
  } else if (!aTail->handle.IsEmpty()) {
    aMarker.Mark(aTail->handle);
  }
}

struct CellRef {
  CellTail* tail = nullptr;
  Anchor* anchor = nullptr;

  explicit operator bool() const { return tail || anchor; }
  bool HasV8() const {
    return anchor ? !anchor->Wrapper().IsEmpty() : tail && CellHasV8(tail);
  }
  v8::Local<v8::Value> V8(v8::Isolate* aIsolate) const {
    return anchor ? anchor->Wrapper().Get(aIsolate).As<v8::Value>()
                  : CellV8(aIsolate, tail);
  }
  bool Is(v8::Local<v8::Object> aObject) const {
    return anchor ? anchor->Wrapper() == aObject : CellIs(tail, aObject);
  }
  void MarkDuringMarking(v8::Isolate* aIsolate) const {
    if (anchor) {
      v8::MarkTracedDuringMarking(aIsolate, anchor->Wrapper());
    } else if (tail) {
      MarkCellDuringMarking(aIsolate, tail);
    }
  }
  template <typename Marker>
  void Mark(Marker& aMarker) const {
    if (anchor) {
      aMarker.Mark(anchor->Wrapper());
    } else if (tail) {
      MarkCellWith(aMarker, tail);
    }
  }
  void MarkManaged(uint8_t aSite) const {
    if (tail) {
      MarkManagedCell(tail, aSite);
    }
  }
};

CellRef RefOf(js::gc::Cell* aCell, JS::TraceKind aKind);

inline CellRef ObjectRef(ObjectCell* aCell) {
  if (IsCompactCell(aCell)) {
    return CompactCellDead(aCell) ? CellRef{} : CellRef{nullptr, CompactAnchor(aCell)};
  }
  return CellRef{&aCell->tail(), nullptr};
}

constexpr v8::CppHeapPointerTag kAnchorTag =
    v8::CppHeapPointerTag::kFirstEmbedderWrappableTag;


}

namespace vge::jsapi::gc {
struct GcState;
}

struct JSRuntime {
  JSRuntime();

  uint64_t id = 0;
  std::atomic<vge::jsapi::gc::GcState*> gcState{nullptr};

  v8::Isolate* isolate = nullptr;
  v8::ArrayBuffer::Allocator* arrayBufferAllocator = nullptr;
  v8::CppHeap* cppHeap = nullptr;
  JSContext* mainContext = nullptr;
  JS::Zone* zone = nullptr;
  vge::jsapi::CellPool cellPools[2];
  vge::jsapi::CellPool objectPools[vge::jsapi::kObjectPoolCount];
  vge::jsapi::CompactPool compactPools[vge::jsapi::kObjectPoolCount];
  vge::jsapi::ObjectCell* compactDead = nullptr;
  std::vector<void*> cellChunks;
  v8::Global<v8::Private> cellKey;
  v8::Global<v8::Private> slotsKey;
  v8::Global<v8::Private> expandoKey;
  std::vector<std::pair<const char*, v8::Global<v8::Private>>> privateKeys;
  v8::Global<v8::Symbol> pinDetachKey;
  v8::Global<v8::Context> compilerContext;
  std::vector<v8::Global<v8::String>> directNames;
  struct StaticAtomCacheEntry {
    const void* atom = nullptr;
    v8::Global<v8::String> str;
  };
  static constexpr size_t kStaticAtomCacheSize = 2048;
  StaticAtomCacheEntry staticAtomCache[kStaticAtomCacheSize];
  mozilla::LinkedList<js::PersistentRootedBase>
      heapRoots[size_t(JS::RootKind::Limit)];
  std::vector<std::pair<JSTraceDataOp, void*>> blackRootTracers;
  bool (*blackGlobalCallback)(JSObject*) = nullptr;
  JSGrayRootsTracer grayRootTracer = nullptr;
  void* grayRootTracerData = nullptr;
  std::vector<std::pair<JSGCCallback, void*>> gcCallbacks;
  std::vector<std::pair<JSFinalizeCallback, void*>> finalizeCallbacks;
  JSGCCallback gcCallback = nullptr;
  void* gcCallbackData = nullptr;
  const JSWrapObjectCallbacks* wrapObjectCallbacks = nullptr;
  JSDestroyCompartmentCallback destroyCompartmentCallback = nullptr;
  JSDestroyZoneCallback destroyZoneCallback = nullptr;
  JSSizeOfIncludingThisCompartmentCallback sizeOfCompartmentCallback = nullptr;
  JS::DestroyRealmCallback destroyRealmCallback = nullptr;
  JS::RealmNameCallback realmNameCallback = nullptr;
  const JSSecurityCallbacks* securityCallbacks = nullptr;
  const JSPrincipals* trustedPrincipals = nullptr;
  std::vector<vge::jsapi::CellTail*> strongThisGC;
  std::vector<vge::jsapi::DirectHandle*> strongDirectHandles;
  vge::jsapi::DirectHandle* promotedDirectHead = nullptr;
  size_t promotedDirectCount = 0;
  std::vector<vge::jsapi::DirectHandle*> youngDirectHandles;
  std::vector<vge::jsapi::CellTail*> youngTails;
  std::vector<vge::jsapi::CellTail*> deadTails;
  std::vector<vge::jsapi::StringCell*> managedStrings;
  std::vector<vge::jsapi::ObjectCell*> managedObjects;
  std::vector<vge::jsapi::StringCell*> managedScripts;
  bool graveyardDrainPosted = false;
  bool sweepingManaged = false;
  bool synchronousGc = false;
  bool phantomSweepPosted = false;
  std::vector<JS::Realm*> realms;
  std::vector<JS::Realm*> dyingRealms;
  std::vector<vge::jsapi::ObjectCell*> objectCells;
  std::vector<vge::jsapi::DeferredObjectFree> deferredObjectFrees;
  std::vector<vge::jsapi::ObjectCell*> pendingFinalize;
  std::vector<vge::jsapi::ObjectCell*> deadAnchored;
  std::vector<vge::jsapi::Anchor*> anchors;
  std::vector<cppgc::Persistent<vge::jsapi::Anchor>> rootedAnchors;
  void (*weakPointerSweep)(JSRuntime*) = nullptr;
  bool sweepingWeakPointers = false;
  std::unordered_map<const JSClass*, std::vector<vge::jsapi::Shape*>> shapes;
  vge::jsapi::ShapeCacheEntry shapeCache[vge::jsapi::kShapeCacheSize] = {};
  vge::jsapi::AtomTable atoms;
  std::unordered_map<const char*, JSString*> permanentNames;
  std::unordered_multimap<int, vge::jsapi::SymbolCell*> symbols;
  uint32_t gcNumber = 0;
  bool inGC = false;
};

namespace JS {

class Zone : public JS::shadow::Zone {
 public:
  explicit Zone(JSRuntime* aRuntime)
      : JS::shadow::Zone(aRuntime, nullptr, NormalZone) {}
  void* data = nullptr;
};

class Compartment {
 public:
  explicit Compartment(JS::Zone* aZone) : zone(aZone) {}
  JS::Zone* zone;
  void* data = nullptr;
  std::vector<JS::Realm*> realms;
  bool systemCompartment = false;
};

class Realm : public JS::shadow::Realm {
 public:
  Realm(JS::Compartment* aCompartment, JSRuntime* aRuntime)
      : JS::shadow::Realm(aCompartment), runtime(aRuntime) {}
  JSRuntime* runtime;
  v8::Global<v8::Context> context;
  v8::Global<v8::Function> reflectGet;
  JSObject* global = nullptr;
  const JSClass* globalClass = nullptr;
  JSPrincipals* principals = nullptr;
  void* data = nullptr;
  void* classesExtra = nullptr;
  void* nativeGlobal = nullptr;
  bool isSystem = false;
  bool contextDead = false;
  uint32_t enterDepth = 0;
  size_t liveCells = 0;
  RealmCreationOptions creationOptions;
  RealmBehaviors behaviors;
};

}

struct JSContext : public JS::RootingContext {
  explicit JSContext(JSRuntime* aRuntime);

  JSRuntime* runtime;
  v8::Isolate* isolate;
  void* data = nullptr;
  alignas(v8::HandleScope) unsigned char taskScope[sizeof(v8::HandleScope)];
  JS::Value pendingException;
  bool exceptionPending = false;
  bool bindingStatsFallback = false;
  bool throwingOutOfMemory = false;
  std::vector<JS::Realm*> realmStack;
  std::vector<uint8_t> realmEnteredStack;
  JS::WarningReporter warningReporter = nullptr;
  JSInterruptCallback interruptCallbacks[4] = {};
  size_t interruptCallbackCount = 0;
  JS::JobQueue* jobQueue = nullptr;

  void enterRealm(JS::Realm* aRealm);
  void leaveRealm(JS::Realm* aOld);
  void enterCurrentV8Realm(JS::Realm* aRealm) {
    aRealm->enterDepth++;
    realm_ = aRealm;
    zone_ = runtime->zone;
  }
  void leaveCurrentV8Realm(JS::Realm* aEntered, JS::Realm* aOld) {
    aEntered->enterDepth--;
    realm_ = aOld;
  }
  JS::Realm* realm() const { return realm_; }
  JS::Zone* zone() const { return zone_; }
  v8::Local<v8::Context> v8Context();
  void setPending(v8::Local<v8::Value> aException);
};

namespace vge::jsapi {

class AutoV8 {
 public:
  explicit AutoV8(JSContext* aCx);
  ~AutoV8();

  v8::Isolate* isolate() const { return mIsolate; }
  v8::Local<v8::Context> context() const { return mContext; }
  bool Check(const v8::TryCatch& aTry);

 private:
  JSContext* mCx;
  v8::Isolate* mIsolate;
  v8::HandleScope mScope;
  v8::Local<v8::Context> mContext;
  mozilla::Maybe<v8::Context::Scope> mContextScope;
};

bool ReportPending(JSContext* aCx, v8::TryCatch& aTry);

void PushNoResolve(JSContext* aCx, JSObject* aObj, jsid aId);
void PopNoResolve(JSContext* aCx);

class AutoNoResolve {
 public:
  AutoNoResolve(JSContext* aCx, JSObject* aObj, jsid aId) : mCx(aCx) {
    PushNoResolve(aCx, aObj, aId);
  }
  ~AutoNoResolve() { PopNoResolve(mCx); }

 private:
  JSContext* mCx;
};

JSObject* NewClassObject(JSContext* aCx, const JSClass* aClass,
                         JS::HandleObject aProto);
v8::Local<v8::FunctionTemplate> ClassTemplate(JSContext* aCx,
                                              const JSClass* aClass);
JSFunction* NewNativeFunction(JSContext* aCx, JSNative aNative,
                              unsigned aNargs, unsigned aFlags,
                              JS::HandleString aName, const JSJitInfo* aInfo);
JSObject* NewProxyCell(JSContext* aCx, const js::BaseProxyHandler* aHandler,
                       JS::HandleValue aPrivate, JS::HandleObject aProto,
                       const JSClass* aClass);
constexpr int kRealmEmbedderIndex = 24;
constexpr v8::EmbedderDataTypeTag kRealmEmbedderTag = 1;
constexpr v8::ExternalPointerTypeTag kObjectCellExtTag = 1;
constexpr v8::ExternalPointerTypeTag kJSClassExtTag = 2;
constexpr v8::ExternalPointerTypeTag kNativeTemplateExtTag = 3;
constexpr v8::ExternalPointerTypeTag kErrorInfoExtTag = 4;
constexpr v8::ExternalPointerTypeTag kCTypesDeclaredExtTag = 5;
constexpr v8::ExternalPointerTypeTag kCTypesLibraryExtTag = 6;

inline JS::Realm* RealmOfV8Context(JSContext* aCx,
                                   v8::Local<v8::Context> aContext) {
  if (aContext.IsEmpty()) {
    return nullptr;
  }
  return static_cast<JS::Realm*>(aContext->GetAlignedPointerFromEmbedderData(
      kRealmEmbedderIndex, kRealmEmbedderTag));
}

class DirectRealmScope {
 public:
  DirectRealmScope(JSContext* aCx, v8::Local<v8::Context> aContext)
      : mCx(aCx), mOld(aCx->realm()) {
    JS::Realm* realm = RealmOfV8Context(aCx, aContext);
    if (realm && realm != mOld) {
      if (aContext == aCx->isolate->GetCurrentContext()) {
        mFastEntered = realm;
        mCx->enterCurrentV8Realm(realm);
      } else {
        mSlowEntered = true;
        mCx->enterRealm(realm);
      }
    }
  }
  DirectRealmScope(JSContext* aCx, JS::Realm* aRealm)
      : mCx(aCx), mOld(aCx->realm()) {
    if (aRealm && aRealm != mOld) {
      JS::Realm* current =
          RealmOfV8Context(aCx, aCx->isolate->GetCurrentContext());
      if (aRealm == current) {
        mFastEntered = aRealm;
        mCx->enterCurrentV8Realm(aRealm);
      } else {
        mSlowEntered = true;
        mCx->enterRealm(aRealm);
      }
    }
  }
  ~DirectRealmScope() {
    if (mFastEntered) {
      mCx->leaveCurrentV8Realm(mFastEntered, mOld);
    } else if (mSlowEntered) {
      mCx->leaveRealm(mOld);
    }
  }
  DirectRealmScope(const DirectRealmScope&) = delete;
  DirectRealmScope& operator=(const DirectRealmScope&) = delete;

 private:
  JSContext* mCx;
  JS::Realm* mOld;
  JS::Realm* mFastEntered = nullptr;
  bool mSlowEntered = false;
};

void KeepBoilerplateInRealm(JSContext* aCx, v8::Local<v8::Context> aCtx,
                            v8::Local<v8::Object> aClone);

static_assert(sizeof(v8::Local<v8::Object>) == sizeof(void*));

inline v8::Local<v8::Object> DirectHandleObject(v8::Isolate* aIsolate,
                                                const DirectHandle& aHandle) {
  if (!aHandle) {
    return v8::Local<v8::Object>();
  }
  if (aHandle.mIsLocal) {
    return *reinterpret_cast<const v8::Local<v8::Object>*>(&aHandle.mSlot);
  }
  return reinterpret_cast<const v8::Global<v8::Object>*>(&aHandle.mSlot)
      ->Get(aIsolate);
}

bool DirectHasExpando(JSContext* aCx, v8::Local<v8::Object> aHolder);
void NoteProxyExpando(JSObject* aProxy, JSObject* aExpando);
bool DirectHandleEquals(const DirectHandle& aLeft, const DirectHandle& aRight);
JSObject* DirectHandleToObject(const DirectHandle& aHandle);
void DirectHandleTraceGC(const DirectHandle& aHandle, JSTracer* aTracer);
bool DirectHandleIsGray(const DirectHandle& aHandle);
void DirectHandleExpose(const DirectHandle& aHandle);
JSObject* DirectHandleNoteCC(const DirectHandle& aHandle);
bool DirectIncumbentIsCurrent(JSContext* aCx);

void WatchRealmContext(JS::Realm* aRealm);
void InstallMemoryReport(v8::Isolate* aIsolate, v8::Local<v8::Context> aContext,
                         v8::Local<v8::Object> aGlobal);
void TraceEnteredRealmGlobals(JSRuntime* aRuntime, JSTracer* aTracer);
void ForgetRealmClasses(JS::Realm* aRealm);
void ForgetCompartmentClasses(JS::Compartment* aCompartment);
void ForgetRealmProxies(JS::Realm* aRealm);
void ForgetCompartmentProxies(JS::Compartment* aCompartment);
void ForgetRealmScripts(JS::Realm* aRealm);

uint64_t PrimaryRuntimeId();
v8::Isolate* RetainRuntimeIsolate(uint64_t aRuntimeId);
void ReleaseRuntimeIsolate(uint64_t aRuntimeId);
void PurgeRuntimeStreams(uint64_t aRuntimeId);
v8::Local<v8::Context> EnsureCompilerContext(JSContext* aCx);

JSString* NewManagedLatin1String(JSContext* aCx, const uint8_t* aChars,
                                 size_t aLength);
JSString* NewManagedTwoByteString(JSContext* aCx, const char16_t* aChars,
                                  size_t aLength);

JSRuntime* Runtime();

}

#endif
