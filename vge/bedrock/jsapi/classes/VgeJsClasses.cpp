#include "VgeJsClassesState.h"

#include "VgeJsGlobalNames.h"
#include "v8-vge.h"

#include <iterator>
#include <mutex>

#include "js/Prefs.h"
#include "js/experimental/JitInfo.h"
#include "mozilla/dom/DOMJSClass.h"
#include "mozilla/dom/JSSlots.h"
#include "mozilla/dom/PrototypeList.h"

namespace mozilla::dom {
namespace Window_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace EventTarget_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace Node_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace Element_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace HTMLElement_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace Document_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace HTMLDocument_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace CharacterData_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace Text_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
namespace CSSStyleProperties_Binding { extern const NativePropertyHooks sNativePropertyHooks; }
}
#include "js/ScalarType.h"
#include "js/String.h"
#include "js/TracingAPI.h"
#include "js/experimental/TypedData.h"

namespace vge::jsapi::buffers {
extern const JSClass ArrayBufferClasses[5];
extern const JSClass TypedArrayFixedClasses[JS::Scalar::MaxTypedArrayViewType];
}

namespace vge::jsapi {

extern const JSClass SavedFrameClass;


const JSClass PlainObjectClass = {"Object",
                                  JSCLASS_HAS_CACHED_PROTO(JSProto_Object)};
const JSClass FunctionClass = {
    "Function",
    JSCLASS_HAS_RESERVED_SLOTS(4) | JSCLASS_HAS_CACHED_PROTO(JSProto_Function)};
const JSClass FunctionExtendedClass = {
    "Function",
    JSCLASS_HAS_RESERVED_SLOTS(7) | JSCLASS_HAS_CACHED_PROTO(JSProto_Function)};
const JSClass DataViewClasses[3] = {
    {"DataView", JSCLASS_HAS_CACHED_PROTO(JSProto_DataView)},
    {"DataView", JSCLASS_HAS_CACHED_PROTO(JSProto_DataView)},
    {"DataView", JSCLASS_HAS_CACHED_PROTO(JSProto_DataView)},
};

namespace {

#define VGE_STD_CLASS(name, clasp) \
  {#name, JSCLASS_HAS_CACHED_PROTO(JSProto_##name)},
#define VGE_STD_NOCLASS(name, clasp) {nullptr, 0},
const JSClass kStandardClasses[JSProto_LIMIT] = {
    JS_FOR_PROTOTYPES(VGE_STD_CLASS, VGE_STD_NOCLASS)};
#undef VGE_STD_CLASS
#undef VGE_STD_NOCLASS

#define VGE_STD_NAME(name, clasp) #name,
#define VGE_STD_NONAME(name, clasp) nullptr,
const char* const kStandardNames[JSProto_LIMIT] = {
    JS_FOR_PROTOTYPES(VGE_STD_NAME, VGE_STD_NONAME)};
#undef VGE_STD_NAME
#undef VGE_STD_NONAME

std::mutex gStatesLock;
std::unordered_map<JSRuntime*, ClassesState*>& AllStates() {
  static std::unordered_map<JSRuntime*, ClassesState*> states;
  return states;
}
thread_local ClassesState* tCachedState = nullptr;

ClassesState& StateFor(JSRuntime* aRuntime) {
  if (tCachedState && tCachedState->runtime == aRuntime) {
    return *tCachedState;
  }
  std::lock_guard<std::mutex> lock(gStatesLock);
  ClassesState*& state = AllStates()[aRuntime];
  if (!state) {
    state = new ClassesState();
    state->runtime = aRuntime;
  }
  tCachedState = state;
  return *state;
}

const JSAtomState& DummyAtomState() {
  static const uintptr_t sStorage[1] = {0};
  return *reinterpret_cast<const JSAtomState*>(sStorage);
}

class AutoCellRealm {
 public:
  AutoCellRealm(JSContext* aCx, JS::Realm* aRealm)
      : mCx(aCx), mOld(aCx->realm()), mEntered(aRealm && aRealm != mOld) {
    if (mEntered) {
      mCx->enterRealm(aRealm);
    }
  }
  ~AutoCellRealm() {
    if (mEntered) {
      mCx->leaveRealm(mOld);
    }
  }

 private:
  JSContext* mCx;
  JS::Realm* mOld;
  bool mEntered;
};

bool HasPropertyHooks(const JSClass* aClass) {
  return aClass->getResolve() || aClass->getAddProperty() ||
         aClass->getDelProperty() || aClass->getEnumerate() ||
         aClass->getNewEnumerate();
}

const JSClass* ClassOfData(v8::Local<v8::Value> aData) {
  if (aData.IsEmpty() || !aData->IsExternal()) {
    return nullptr;
  }
  return static_cast<const JSClass*>(
      aData.As<v8::External>()->Value(kJSClassExtTag));
}

bool ResolveOwn(JSContext* aCx, JS::HandleObject aObj, const JSClass* aClass,
                JS::HandleId aId) {
  JSResolveOp resolve = aClass->getResolve();
  if (!resolve) {
    return true;
  }
  if (JSMayResolveOp mayResolve = aClass->getMayResolve()) {
    if (!mayResolve(DummyAtomState(), aId, aObj)) {
      return true;
    }
  }
  std::vector<std::pair<JSObject*, jsid>>& resolving = State(aCx).resolving;
  for (const auto& entry : resolving) {
    if (entry.first == aObj.get() && entry.second == aId.get()) {
      return true;
    }
  }
  resolving.emplace_back(aObj.get(), aId.get());
  bool resolved = false;
  bool ok = resolve(aCx, aObj, aId, &resolved);
  resolving.pop_back();
  return ok;
}

bool HasOwnReal(v8::Local<v8::Context> aContext, v8::Local<v8::Object> aHolder,
                v8::Local<v8::Value> aKey) {
  if (aKey->IsName()) {
    return aHolder->HasRealNamedProperty(aContext, aKey.As<v8::Name>())
        .FromMaybe(false);
  }
  return aHolder
      ->HasRealIndexedProperty(aContext, aKey.As<v8::Uint32>()->Value())
      .FromMaybe(false);
}

bool ProtoChainHasReal(v8::Local<v8::Context> aContext,
                       v8::Local<v8::Object> aHolder,
                       v8::Local<v8::Value> aKey) {
  v8::Local<v8::Value> proto = aHolder->GetPrototype();
  while (proto->IsObject()) {
    v8::Local<v8::Object> p = proto.As<v8::Object>();
    if (p->IsProxy()) {
      return true;
    }
    if (HasOwnReal(aContext, p, aKey)) {
      return true;
    }
    proto = p->GetPrototype();
  }
  return false;
}

v8::Local<v8::Object> HookTarget(v8::Isolate* aIsolate,
                                 v8::Local<v8::Object> aHolder) {
  v8::Local<v8::Value> inner = v8::InnerGlobalOfProxy(aIsolate, aHolder);
  return inner.IsEmpty() || !inner->IsObject() ? aHolder
                                               : inner.As<v8::Object>();
}

struct HookCall {
  JSContext* cx;
  JS::Rooted<JSObject*> obj;
  JS::Rooted<jsid> id;
  const JSClass* clasp;
  mozilla::Maybe<AutoCellRealm> realm;

  HookCall(JSContext* aCx, v8::Local<v8::Object> aHolder,
           v8::Local<v8::Value> aKey, v8::Local<v8::Value> aData)
      : cx(aCx),
        obj(aCx, ObjectFromV8(aCx, HookTarget(aCx->isolate, aHolder))),
        id(aCx),
        clasp(ClassOfData(aData) ? ClassOfData(aData)
                                 : (obj ? JS::GetClass(obj) : nullptr)) {
    realm.emplace(aCx, RealmOfCell(obj));
    if (!aKey.IsEmpty()) {
      IdFromV8(aCx, aKey, &id);
    }
  }
};

v8::Local<v8::Value> IndexKey(v8::Isolate* aIsolate, uint32_t aIndex) {
  return v8::Integer::NewFromUnsigned(aIsolate, aIndex);
}

v8::Local<v8::Name> IndexName(v8::Isolate* aIsolate, uint32_t aIndex) {
  char buf[16];
  int n = snprintf(buf, sizeof(buf), "%u", aIndex);
  return v8::String::NewFromUtf8(aIsolate, buf, v8::NewStringType::kNormal, n)
      .ToLocalChecked();
}

void LookupHook(v8::Local<v8::Object> aHolder, v8::Local<v8::Value> aKey,
                v8::Local<v8::Value> aData) {
  JSContext* cx = CurrentContext();
  v8::Local<v8::Context> ctx = cx->isolate->GetCurrentContext();
  if (HasOwnReal(ctx, aHolder, aKey)) {
    return;
  }
  HookCall call(cx, aHolder, aKey, aData);
  if (!ResolveOwn(cx, call.obj, call.clasp, call.id)) {
    ThrowPendingToV8(cx);
  }
}

bool QueryHook(v8::Local<v8::Object> aHolder, v8::Local<v8::Value> aKey,
               v8::Local<v8::Name> aName, v8::Local<v8::Value> aData,
               const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  JSContext* cx = CurrentContext();
  v8::Local<v8::Context> ctx = cx->isolate->GetCurrentContext();
  if (HasOwnReal(ctx, aHolder, aKey)) {
    return false;
  }
  {
    HookCall call(cx, aHolder, aKey, aData);
    if (!ResolveOwn(cx, call.obj, call.clasp, call.id)) {
      ThrowPendingToV8(cx);
      return false;
    }
  }
  if (!HasOwnReal(ctx, aHolder, aKey)) {
    return false;
  }
  v8::Maybe<v8::PropertyAttribute> attrs =
      aHolder->GetRealNamedPropertyAttributes(ctx, aName);
  if (attrs.IsNothing()) {
    return false;
  }
  aInfo.GetReturnValue().Set(int32_t(attrs.FromJust()));
  return true;
}

void AddHook(v8::Local<v8::Object> aHolder, v8::Local<v8::Value> aKey,
             v8::Local<v8::Value> aValue, v8::Local<v8::Value> aData,
             bool aCheckProtoChain) {
  JSContext* cx = CurrentContext();
  v8::Local<v8::Context> ctx = cx->isolate->GetCurrentContext();
  if (HasOwnReal(ctx, aHolder, aKey)) {
    return;
  }
  HookCall call(cx, aHolder, aKey, aData);
  if (!ResolveOwn(cx, call.obj, call.clasp, call.id)) {
    ThrowPendingToV8(cx);
    return;
  }
  JSAddPropertyOp add = call.clasp->getAddProperty();
  if (!add || HasOwnReal(ctx, aHolder, aKey)) {
    return;
  }
  if (aCheckProtoChain && ProtoChainHasReal(ctx, aHolder, aKey)) {
    return;
  }
  JS::Rooted<JS::Value> v(cx);
  if (!ValueFromV8(cx, aValue, &v) || !add(cx, call.obj, call.id, v)) {
    ThrowPendingToV8(cx);
  }
}

bool DeleteHook(v8::Local<v8::Object> aHolder, v8::Local<v8::Value> aKey,
                v8::Local<v8::Name> aName, v8::Local<v8::Value> aData,
                const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  v8::Local<v8::Context> ctx = cx->isolate->GetCurrentContext();
  HookCall call(cx, aHolder, aKey, aData);
  if (!HasOwnReal(ctx, aHolder, aKey)) {
    if (!ResolveOwn(cx, call.obj, call.clasp, call.id)) {
      ThrowPendingToV8(cx);
      return false;
    }
    if (!HasOwnReal(ctx, aHolder, aKey)) {
      return false;
    }
  }
  JSDeletePropertyOp del = call.clasp->getDelProperty();
  if (!del) {
    return false;
  }
  v8::Maybe<v8::PropertyAttribute> attrs =
      aHolder->GetRealNamedPropertyAttributes(ctx, aName);
  if (attrs.IsJust() && (attrs.FromJust() & v8::DontDelete)) {
    return false;
  }
  JS::ObjectOpResult result;
  if (!del(cx, call.obj, call.id, result)) {
    ThrowPendingToV8(cx);
    return false;
  }
  if (result.ok()) {
    return false;
  }
  aInfo.GetReturnValue().Set(false);
  return true;
}

void EnumerateHook(v8::Local<v8::Object> aHolder, v8::Local<v8::Value> aData,
                   bool aIndices,
                   const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JSContext* cx = CurrentContext();
  v8::Isolate* isolate = cx->isolate;
  HookCall call(cx, aHolder, v8::Local<v8::Value>(), aData);
  if (JSEnumerateOp enumerate = call.clasp->getEnumerate()) {
    if (!enumerate(cx, call.obj)) {
      ThrowPendingToV8(cx);
      return;
    }
  }
  JSNewEnumerateOp newEnumerate = call.clasp->getNewEnumerate();
  if (!newEnumerate) {
    return;
  }
  JS::RootedIdVector ids(cx);
  if (!newEnumerate(cx, call.obj, &ids, false)) {
    ThrowPendingToV8(cx);
    return;
  }
  std::vector<v8::Local<v8::Value>> keys;
  for (size_t i = 0; i < ids.length(); i++) {
    jsid id = ids[i];
    if (id.isInt() != aIndices) {
      continue;
    }
    if (id.isInt()) {
      keys.push_back(IndexKey(isolate, uint32_t(id.toInt())));
    } else {
      keys.push_back(ToV8(cx, id));
    }
  }
  aInfo.GetReturnValue().Set(
      v8::Array::New(isolate, keys.data(), keys.size()));
}

v8::Local<v8::Value> DescriptorValue(const v8::PropertyDescriptor& aDesc,
                                     v8::Isolate* aIsolate) {
  if (aDesc.has_value()) {
    return aDesc.value();
  }
  return v8::Undefined(aIsolate);
}

v8::Intercepted Intercept(bool aIntercepted) {
  return aIntercepted ? v8::Intercepted::kYes : v8::Intercepted::kNo;
}

v8::Intercepted NamedGetter(v8::Local<v8::Name> aName,
                            const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  LookupHook(aInfo.Holder(), aName, aInfo.Data());
  return v8::Intercepted::kNo;
}

v8::Intercepted NonMaskingNamedGetter(
    v8::Local<v8::Name> aName,
    const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  v8::Local<v8::Object> holder = aInfo.Holder();
  LookupHook(holder, aName, aInfo.Data());
  v8::Isolate* isolate = aInfo.GetIsolate();
  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  if (!HasOwnReal(ctx, holder, aName)) {
    return v8::Intercepted::kNo;
  }
  v8::Local<v8::Value> value;
  if (!holder->GetRealNamedProperty(ctx, aName).ToLocal(&value)) {
    return v8::Intercepted::kNo;
  }
  aInfo.GetReturnValue().Set(value);
  return v8::Intercepted::kYes;
}

v8::Intercepted NamedSetter(
    v8::Local<v8::Name> aName, v8::Local<v8::Value> aValue,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  AddHook(aInfo.Holder(), aName, aValue, aInfo.Data(), true);
  return v8::Intercepted::kNo;
}

v8::Intercepted NamedQuery(
    v8::Local<v8::Name> aName,
    const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  return Intercept(
      QueryHook(aInfo.Holder(), aName, aName, aInfo.Data(), aInfo));
}

v8::Intercepted NamedDeleter(
    v8::Local<v8::Name> aName,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  return Intercept(
      DeleteHook(aInfo.Holder(), aName, aName, aInfo.Data(), aInfo));
}

void NamedEnumerator(const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  EnumerateHook(aInfo.Holder(), aInfo.Data(), false, aInfo);
}

v8::Intercepted NamedDefiner(
    v8::Local<v8::Name> aName, const v8::PropertyDescriptor& aDesc,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  AddHook(aInfo.Holder(), aName, DescriptorValue(aDesc, aInfo.GetIsolate()),
          aInfo.Data(), false);
  return v8::Intercepted::kNo;
}

v8::Intercepted IndexedGetter(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  LookupHook(aInfo.Holder(), IndexKey(aInfo.GetIsolate(), aIndex),
             aInfo.Data());
  return v8::Intercepted::kNo;
}

v8::Intercepted IndexedSetter(
    uint32_t aIndex, v8::Local<v8::Value> aValue,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  AddHook(aInfo.Holder(), IndexKey(aInfo.GetIsolate(), aIndex), aValue,
          aInfo.Data(), true);
  return v8::Intercepted::kNo;
}

v8::Intercepted IndexedQuery(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  return Intercept(QueryHook(aInfo.Holder(),
                             IndexKey(aInfo.GetIsolate(), aIndex),
                             IndexName(aInfo.GetIsolate(), aIndex),
                             aInfo.Data(), aInfo));
}

v8::Intercepted IndexedDeleter(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  return Intercept(DeleteHook(aInfo.Holder(),
                              IndexKey(aInfo.GetIsolate(), aIndex),
                              IndexName(aInfo.GetIsolate(), aIndex),
                              aInfo.Data(), aInfo));
}

void IndexedEnumerator(const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  EnumerateHook(aInfo.Holder(), aInfo.Data(), true, aInfo);
}

v8::Intercepted IndexedDefiner(
    uint32_t aIndex, const v8::PropertyDescriptor& aDesc,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  AddHook(aInfo.Holder(), IndexKey(aInfo.GetIsolate(), aIndex),
          DescriptorValue(aDesc, aInfo.GetIsolate()), aInfo.Data(), false);
  return v8::Intercepted::kNo;
}

thread_local bool tInWindowIndexed = false;
const JSClass* sWindowGlobalClass = nullptr;

class WindowIndexedOp {
 public:
  WindowIndexedOp(v8::Local<v8::Object> aHolder, uint32_t aIndex)
      : mCx(CurrentContext()), mProxy(mCx), mId(mCx) {
    if (tInWindowIndexed || aIndex > uint32_t(JS::PropertyKey::IntMax)) {
      return;
    }
    JSObject* global =
        ObjectFromV8(mCx, HookTarget(mCx->isolate, aHolder));
    if (!global || !(JS::GetClass(global)->flags & JSCLASS_IS_GLOBAL)) {
      return;
    }
    mProxy = AttachedWindowProxy(global);
    if (mProxy) {
      mId = JS::PropertyKey::Int(int32_t(aIndex));
      tInWindowIndexed = true;
      mRealm.emplace(mCx, mProxy);
    }
  }
  ~WindowIndexedOp() {
    if (mProxy) {
      mRealm.reset();
      tInWindowIndexed = false;
    }
  }
  explicit operator bool() const { return mProxy.get() != nullptr; }
  const js::BaseProxyHandler* Handler() const {
    return js::GetProxyHandler(mProxy);
  }
  bool Finish(const JS::ObjectOpResult& aResult, bool aShouldThrow) {
    if (aResult.ok() || !aShouldThrow) {
      return aResult.ok();
    }
    JS::ObjectOpResult result = aResult;
    result.reportError(mCx, mProxy);
    ThrowPendingToV8(mCx);
    return false;
  }

  JSContext* mCx;
  JS::RootedObject mProxy;
  JS::RootedId mId;

 private:
  mozilla::Maybe<JSAutoRealm> mRealm;
};

v8::Intercepted WindowIndexedGetter(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  {
    WindowIndexedOp op(aInfo.Holder(), aIndex);
    if (op) {
      JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(op.mCx);
      if (!op.Handler()->getOwnPropertyDescriptor(op.mCx, op.mProxy, op.mId,
                                                  &desc)) {
        ThrowPendingToV8(op.mCx);
        return v8::Intercepted::kYes;
      }
      if (desc.isSome() && desc->hasValue()) {
        aInfo.GetReturnValue().Set(ToV8(op.mCx, desc->value()));
        return v8::Intercepted::kYes;
      }
    }
  }
  return IndexedGetter(aIndex, aInfo);
}

v8::Intercepted WindowIndexedQuery(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  {
    WindowIndexedOp op(aInfo.Holder(), aIndex);
    if (op) {
      JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(op.mCx);
      if (!op.Handler()->getOwnPropertyDescriptor(op.mCx, op.mProxy, op.mId,
                                                  &desc)) {
        ThrowPendingToV8(op.mCx);
        return v8::Intercepted::kYes;
      }
      if (desc.isSome()) {
        int attributes = v8::None;
        if (desc->hasEnumerable() && !desc->enumerable()) {
          attributes |= v8::DontEnum;
        }
        if (desc->hasConfigurable() && !desc->configurable()) {
          attributes |= v8::DontDelete;
        }
        if (desc->hasWritable() && !desc->writable()) {
          attributes |= v8::ReadOnly;
        }
        aInfo.GetReturnValue().Set(int32_t(attributes));
        return v8::Intercepted::kYes;
      }
    }
  }
  return IndexedQuery(aIndex, aInfo);
}

v8::Intercepted WindowIndexedSetter(
    uint32_t aIndex, v8::Local<v8::Value> aValue,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  {
    WindowIndexedOp op(aInfo.Holder(), aIndex);
    if (op) {
      JS::RootedValue value(op.mCx);
      JS::RootedValue receiver(op.mCx, JS::ObjectValue(*op.mProxy));
      JS::ObjectOpResult result;
      if (!ValueFromV8(op.mCx, aValue, &value) ||
          !op.Handler()->set(op.mCx, op.mProxy, op.mId, value, receiver,
                             result)) {
        ThrowPendingToV8(op.mCx);
        return v8::Intercepted::kYes;
      }
      aInfo.GetReturnValue().Set(op.Finish(result, aInfo.ShouldThrowOnError()));
      return v8::Intercepted::kYes;
    }
  }
  return IndexedSetter(aIndex, aValue, aInfo);
}

v8::Intercepted WindowIndexedDefiner(
    uint32_t aIndex, const v8::PropertyDescriptor& aDesc,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  {
    WindowIndexedOp op(aInfo.Holder(), aIndex);
    if (op) {
      JS::Rooted<JS::PropertyDescriptor> desc(op.mCx,
                                              JS::PropertyDescriptor::Empty());
      JS::RootedValue value(op.mCx);
      if (aDesc.has_value()) {
        if (!ValueFromV8(op.mCx, aDesc.value(), &value)) {
          ThrowPendingToV8(op.mCx);
          return v8::Intercepted::kYes;
        }
        desc.setValue(value);
      }
      JS::ObjectOpResult result;
      if (!op.Handler()->defineProperty(op.mCx, op.mProxy, op.mId, desc,
                                        result)) {
        ThrowPendingToV8(op.mCx);
        return v8::Intercepted::kYes;
      }
      aInfo.GetReturnValue().Set(op.Finish(result, aInfo.ShouldThrowOnError()));
      return v8::Intercepted::kYes;
    }
  }
  return IndexedDefiner(aIndex, aDesc, aInfo);
}

v8::Intercepted WindowIndexedDeleter(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  {
    WindowIndexedOp op(aInfo.Holder(), aIndex);
    if (op) {
      JS::ObjectOpResult result;
      if (!op.Handler()->delete_(op.mCx, op.mProxy, op.mId, result)) {
        ThrowPendingToV8(op.mCx);
        return v8::Intercepted::kYes;
      }
      aInfo.GetReturnValue().Set(op.Finish(result, aInfo.ShouldThrowOnError()));
      return v8::Intercepted::kYes;
    }
  }
  return IndexedDeleter(aIndex, aInfo);
}

void WindowIndexedEnumerator(const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JSContext* cx = CurrentContext();
  JSObject* global =
      ObjectFromV8(cx, HookTarget(cx->isolate, aInfo.Holder()));
  JS::RootedObject proxy(cx, global && !tInWindowIndexed
                                 ? AttachedWindowProxy(global)
                                 : nullptr);
  if (!proxy) {
    IndexedEnumerator(aInfo);
    return;
  }
  JS::RootedIdVector keys(cx);
  {
    tInWindowIndexed = true;
    JSAutoRealm realm(cx, proxy);
    bool ok = js::GetProxyHandler(proxy)->ownPropertyKeys(cx, proxy, &keys);
    tInWindowIndexed = false;
    if (!ok) {
      ThrowPendingToV8(cx);
      return;
    }
  }
  std::vector<v8::Local<v8::Value>> out;
  for (size_t i = 0; i < keys.length(); i++) {
    if (keys[i].isInt()) {
      out.push_back(v8::Integer::NewFromUnsigned(cx->isolate,
                                                 uint32_t(keys[i].toInt())));
    }
  }
  aInfo.GetReturnValue().Set(
      v8::Array::New(cx->isolate, out.data(), out.size()));
}

void CallHook(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  const JSClass* clasp = ClassOfData(aInfo.Data());
  bool constructing = aInfo.IsConstructCall();
  JSNative native = constructing ? clasp->getConstruct() : clasp->getCall();
  v8::Local<v8::Object> callee = aInfo.This();
  JSObject* obj = ObjectFromV8(cx, callee);
  if (!native) {
    ReportJSError(cx, constructing ? JSMSG_NOT_CONSTRUCTOR : JSMSG_NOT_FUNCTION,
                  clasp->name);
    ThrowPendingToV8(cx);
    return;
  }
  InvokeNative(cx, native, RealmOfCell(obj), callee, aInfo);
}

}

void SlotWriteBarrier(JSContext* aCx, const JS::Value& aValue) {
  if (!aValue.isGCThing() || !aCx) {
    return;
  }
  CellRef ref = RefOf(reinterpret_cast<js::gc::Cell*>(aValue.toGCThing()),
                      aValue.traceKind());
  ref.MarkManaged(3);
  if (!ref) {
    return;
  }
  if (aCx->runtime->inGC) {
    gBarrierMarksInGC[1]++;
  }
  ref.MarkDuringMarking(aCx->isolate);
}

JS::Value* SlotAddress(JSObject* aObj, uint32_t aIndex) {
  ObjectCell* cell = ObjectCell::from(aObj);
  if (cell->shape->isProxy) {
    return &cell->proxyData()->values()->reservedSlots[aIndex];
  }
  return &cell->slots()[aIndex];
}

bool IdIsName(jsid aId, const char* aName) {
  if (!aId.isString()) {
    return false;
  }
  StringCell* cell = StringCell::from(aId.toString());
  size_t length = strlen(aName);
  if (cell->length() != length) {
    return false;
  }
  if (cell->latin1()) {
    return memcmp(cell->chars, aName, length) == 0;
  }
  const char16_t* chars = static_cast<const char16_t*>(cell->chars);
  for (size_t i = 0; i < length; i++) {
    if (chars[i] != char16_t(static_cast<unsigned char>(aName[i]))) {
      return false;
    }
  }
  return true;
}

JSObject* NewPlainObjectWithProto(JSContext* aCx, JS::HandleObject aProto) {
  AutoV8 v8(aCx);
  v8::Isolate* isolate = aCx->isolate;
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Object> object = v8::Object::New(isolate);
  v8::Local<v8::Value> proto = aProto ? ToV8(aCx, aProto).As<v8::Value>()
                                      : v8::Null(isolate).As<v8::Value>();
  if (object->SetPrototype(v8.context(), proto).IsNothing()) {
    v8.Check(tryCatch);
    return nullptr;
  }
  return ObjectFromV8(aCx, object);
}

bool IdIsAsciiName(jsid aId, const char* aName) { return IdIsName(aId, aName); }

ClassesState& State(JSContext* aCx) { return StateFor(aCx->runtime); }

void PushNoResolve(JSContext* aCx, JSObject* aObj, jsid aId) {
  State(aCx).resolving.emplace_back(aObj, aId);
}

void PopNoResolve(JSContext* aCx) { State(aCx).resolving.pop_back(); }

RealmExtra& RealmData(JS::Realm* aRealm) {
  if (aRealm->classesExtra) {
    return *static_cast<RealmExtra*>(aRealm->classesExtra);
  }
  ClassesState& state = StateFor(aRealm->runtime);
  RealmExtra*& extra = state.realms[aRealm];
  if (!extra) {
    extra = new RealmExtra();
  }
  aRealm->classesExtra = extra;
  return *extra;
}

CompartmentExtra& CompartmentData(JS::Compartment* aCompartment) {
  ClassesState& state = State(CurrentContext());
  CompartmentExtra*& extra = state.compartments[aCompartment];
  if (!extra) {
    extra = new CompartmentExtra();
  }
  return *extra;
}

JS::Realm* RealmOfCell(JSObject* aObj) {
  if (!aObj) {
    return nullptr;
  }
  return ObjectCell::from(aObj)->shape->base.realm;
}

bool IsGlobalCell(JSObject* aObj) {
  return aObj && (JS::GetClass(aObj)->flags & JSCLASS_IS_GLOBAL);
}

v8::Local<v8::Object> ScriptTarget(JSContext* aCx, JSObject* aObj) {
  v8::Local<v8::Object> object = ToV8(aCx, aObj);
  if (IsGlobalCell(aObj)) {
    JS::Realm* realm = RealmOfCell(aObj);
    if (realm && realm->global == aObj) {
      RealmExtra& extra = RealmData(realm);
      if (!extra.innerGlobal.IsEmpty()) {
        return extra.innerGlobal.Get(aCx->isolate);
      }
    }
  }
  return object;
}

void ThrowPendingToV8(JSContext* aCx) {
  if (!JS_IsExceptionPending(aCx)) {
    aCx->isolate->TerminateExecution();
    return;
  }
  JS::Rooted<JS::Value> exception(aCx);
  if (!JS_GetPendingException(aCx, &exception)) {
    aCx->isolate->TerminateExecution();
    return;
  }
  JS_ClearPendingException(aCx);
  aCx->isolate->ThrowException(ToV8(aCx, exception));
}

bool ReportJSError(JSContext* aCx, unsigned aErrorNumber, const char* aArg0,
                   const char* aArg1, const char* aArg2) {
  const char* args[4] = {aArg0 ? aArg0 : "", aArg1 ? aArg1 : "",
                         aArg2 ? aArg2 : "", nullptr};
  JS_ReportErrorNumberUTF8Array(aCx, js::GetErrorMessage, nullptr,
                                aErrorNumber, args);
  return false;
}

v8::Local<v8::ObjectTemplate> HolderTemplate(JSContext* aCx) {
  ClassesState& state = State(aCx);
  if (state.holderTemplate.IsEmpty()) {
    v8::HandleScope scope(aCx->isolate);
    v8::Local<v8::ObjectTemplate> templ;
    if (!aCx->isolate->GetDataFromSnapshotOnce<v8::ObjectTemplate>(0).ToLocal(
            &templ)) {
      templ = v8::ObjectTemplate::New(aCx->isolate);
      templ->SetInternalFieldCount(2);
    }
    state.holderTemplate.Reset(aCx->isolate, templ);
  }
  return state.holderTemplate.Get(aCx->isolate);
}

void AnchorCellOn(JSContext* aCx, ObjectCell* aCell,
                  v8::Local<v8::Object> aHolder) {
  MOZ_RELEASE_ASSERT(!aCell->shape->anchorSlots);
  aCell->tail().managed = false;
  v8::Local<v8::Object> object =
      CellV8(aCx->isolate, &aCell->tail()).As<v8::Object>();
  if (!aCell->tail().anchor) {
    Anchor* anchor = cppgc::MakeGarbageCollected<Anchor>(
        aCx->isolate->GetCppHeap()->GetAllocationHandle(), aCell);
    aCell->tail().anchor = anchor;
    RegisterAnchor(aCx->runtime, anchor);
    aCell->tail().handle.Reset();
    ForgetTail(&aCell->tail());
  }
  v8::Object::Wrap(aCx->isolate, aHolder, aCell->tail().anchor, kAnchorTag);
  aCell->tail().anchor->SetWrapper(aCx->isolate, object);
}

void InvokeNative(JSContext* aCx, JSNative aNative, JS::Realm* aRealm,
                  v8::Local<v8::Object> aCallee,
                  const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  bool constructing = aInfo.IsConstructCall();
  unsigned argc = unsigned(aInfo.Length());
  JS::RootedValueVector vp(aCx);
  if (!vp.resize(2 + argc + (constructing ? 1 : 0))) {
    aCx->isolate->ThrowError("out of memory");
    return;
  }
  vp[0].setObject(*ObjectFromV8(aCx, aCallee));
  bool ok;
  {
    AutoCellRealm realm(aCx, aRealm);
    ok = true;
    if (constructing) {
      vp[1].setMagic(JS_IS_CONSTRUCTING);
    } else {
      ok = ValueFromV8(aCx, aInfo.This(), vp[1]);
    }
    for (unsigned i = 0; ok && i < argc; i++) {
      ok = ValueFromV8(aCx, aInfo[int(i)], vp[2 + i]);
    }
    if (ok && constructing) {
      ok = ValueFromV8(aCx, aInfo.NewTarget(), vp[2 + argc]);
    }
    if (ok) {
      ok = aNative(aCx, argc, vp.begin());
    }
  }
  if (!ok) {
    ThrowPendingToV8(aCx);
    return;
  }
  aInfo.GetReturnValue().Set(ToV8(aCx, vp[0]));
}

bool IsWindowGlobalClass(const JSClass* aClass) {
  if (!aClass) {
    return false;
  }
  if (aClass == sWindowGlobalClass) {
    return true;
  }
  if (sWindowGlobalClass || !(aClass->flags & JSCLASS_IS_GLOBAL) ||
      !aClass->isDOMClass()) {
    return false;
  }
  const mozilla::dom::DOMJSClass* domClass =
      mozilla::dom::DOMJSClass::FromJSClass(aClass);
  for (size_t i = 0; i < MAX_PROTOTYPE_CHAIN_LENGTH; i++) {
    if (domClass->mInterfaceChain[i] == mozilla::dom::prototypes::id::Window) {
      sWindowGlobalClass = aClass;
      return true;
    }
  }
  return false;
}

namespace objects {
v8::Local<v8::Name> NameOf(JSContext* aCx, JS::HandleId aId);
JSString* IdToFunctionName(JSContext* aCx, JS::HandleId aId,
                           const char* aPrefix);
}

namespace {

bool ResolveLazyGlobal(JSContext* aCx, v8::Local<v8::Object> aGlobal,
                       v8::Local<v8::Name> aName, v8::Local<v8::Value> aData) {
  v8::Local<v8::Context> ctx = aCx->isolate->GetCurrentContext();
  if (aGlobal->Delete(ctx, aName).IsNothing()) {
    return false;
  }
  HookCall call(aCx, aGlobal, aName, aData);
  return ResolveOwn(aCx, call.obj, call.clasp, call.id);
}

void LazyGlobalGetter(v8::Local<v8::Name> aName,
                      const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  v8::Local<v8::Object> global = HookTarget(cx->isolate, aInfo.Holder());
  if (!ResolveLazyGlobal(cx, global, aName, aInfo.Data())) {
    ThrowPendingToV8(cx);
    return;
  }
  v8::Local<v8::Value> value;
  if (v8::vge::LookupDataProperty(cx->isolate->GetCurrentContext(), global, aName,
                                  &value) == v8::vge::DataLookup::kOwnData) {
    aInfo.GetReturnValue().Set(value);
  } else {
    aInfo.GetReturnValue().SetUndefined();
  }
}

void LazyGlobalSetter(v8::Local<v8::Name> aName, v8::Local<v8::Value> aValue,
                      const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  v8::Local<v8::Object> global = HookTarget(cx->isolate, aInfo.Holder());
  if (!ResolveLazyGlobal(cx, global, aName, aInfo.Data())) {
    ThrowPendingToV8(cx);
    return;
  }
  (void)global->Set(cx->isolate->GetCurrentContext(), aName, aValue);
}

}

bool IsLazyGlobalName(v8::Local<v8::Context> aContext, v8::Local<v8::Object> aGlobal,
                      v8::Local<v8::Name> aName) {
  return v8::vge::IsNativeDataPropertyWith(aContext, aGlobal, aName, LazyGlobalGetter);
}

bool InstallLazyGlobalNames(JSContext* aCx, JS::Handle<JSObject*> aGlobal,
                            JS::Handle<JS::StackGCVector<jsid>> aNames) {
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope scope(isolate);
  v8::Local<v8::Object> global = HookTarget(isolate, ToV8(aCx, aGlobal));
  v8::Local<v8::Context> ctx;
  if (!global->GetCreationContext().ToLocal(&ctx)) {
    return false;
  }
  v8::Context::Scope contextScope(ctx);
  v8::Local<v8::Value> data = v8::External::New(
      isolate, const_cast<JSClass*>(JS::GetClass(aGlobal)), kJSClassExtTag);
  for (jsid id : aNames) {
    if (!id.isString()) {
      continue;
    }
    JS::Rooted<jsid> rooted(aCx, id);
    v8::Local<v8::Name> key = objects::NameOf(aCx, rooted);
    if (key.IsEmpty() || HasOwnReal(ctx, global, key)) {
      continue;
    }
    if (global
            ->SetNativeDataProperty(ctx, key, LazyGlobalGetter, LazyGlobalSetter,
                                    data, v8::DontEnum)
            .IsNothing()) {
      return false;
    }
  }
  return true;
}

v8::Local<v8::FunctionTemplate> ClassTemplate(JSContext* aCx,
                                              const JSClass* aClass) {
  ClassesState& state = State(aCx);
  v8::Isolate* isolate = aCx->isolate;
  auto found = state.templates.find(aClass);
  if (found != state.templates.end()) {
    return found->second.Get(isolate);
  }
  v8::EscapableHandleScope scope(isolate);
  v8::Local<v8::FunctionTemplate> ft = v8::FunctionTemplate::New(isolate);
  ft->SetClassName(v8::String::NewFromUtf8(
                       isolate, aClass->name ? aClass->name : "Object")
                       .ToLocalChecked());
  v8::Local<v8::ObjectTemplate> inst = ft->InstanceTemplate();
  v8::Local<v8::Value> data =
      v8::External::New(isolate, const_cast<JSClass*>(aClass), kJSClassExtTag);
  if (HasPropertyHooks(aClass)) {
    bool isGlobal = aClass->flags & JSCLASS_IS_GLOBAL;
    if (!IsWindowGlobalClass(aClass)) {
      inst->SetHandler(v8::NamedPropertyHandlerConfiguration(
          isGlobal ? NonMaskingNamedGetter : NamedGetter, NamedSetter, NamedQuery,
          NamedDeleter, NamedEnumerator, NamedDefiner,
          static_cast<v8::NamedPropertyDescriptorCallback>(nullptr), data,
          isGlobal ? v8::PropertyHandlerFlags::kNonMasking
                   : v8::PropertyHandlerFlags::kNone));
    }
    if (IsWindowGlobalClass(aClass)) {
      proxy::InstallWindowAccessCheck(inst);
    }
    if (isGlobal) {
      inst->SetHandler(v8::IndexedPropertyHandlerConfiguration(
          WindowIndexedGetter, WindowIndexedSetter, WindowIndexedQuery,
          WindowIndexedDeleter, WindowIndexedEnumerator, WindowIndexedDefiner,
          static_cast<v8::IndexedPropertyDescriptorCallback>(nullptr), data));
    } else {
      inst->SetHandler(v8::IndexedPropertyHandlerConfiguration(
          IndexedGetter, IndexedSetter, IndexedQuery, IndexedDeleter,
          IndexedEnumerator, IndexedDefiner,
          static_cast<v8::IndexedPropertyDescriptorCallback>(nullptr), data));
    }
  }
  if (aClass->getCall() || aClass->getConstruct()) {
    inst->SetCallAsFunctionHandler(CallHook, data);
  }
  if (aClass->flags & JSCLASS_EMULATES_UNDEFINED) {
    inst->MarkAsUndetectable();
  }
  state.templates[aClass].Reset(isolate, ft);
  return scope.Escape(ft);
}

void KeepBoilerplateInRealm(JSContext* aCx, v8::Local<v8::Context> aCtx,
                            v8::Local<v8::Object> aClone) {
  JS::Realm* realm = aCx->realm();
  if (!realm) {
    return;
  }
  v8::Isolate* isolate = aCx->isolate;
  RealmExtra& extra = RealmData(realm);
  if (extra.boilerplates.IsEmpty() && !extra.innerGlobal.IsEmpty()) {
    v8::Local<v8::Array> arr = v8::Array::New(isolate);
    KeepOnRealmGlobal(aCx, realm, aCtx, "vge.jsapi.realm.boilerplates", arr);
    extra.boilerplates.Reset(isolate, arr);
    extra.boilerplates.SetWeak();
  }
  if (!extra.boilerplates.IsEmpty()) {
    v8::Local<v8::Array> arr = extra.boilerplates.Get(isolate);
    (void)arr->Set(aCtx, arr->Length(), aClone);
  }
}

JSObject* NewClassObject(JSContext* aCx, const JSClass* aClass,
                         JS::HandleObject aProto) {
  Shape* shape = ShapeFor(aClass, aCx->realm());
  v8::Isolate* isolate = aCx->isolate;
  if (shape->boilerplateProto == aProto.get() && !shape->boilerplate.IsEmpty()) {
    v8::HandleScope scope(isolate);
    v8::Local<v8::Object> object = shape->boilerplate.Get(isolate)->Clone(isolate);
    return NewObjectCell(aCx, shape, object, true)->asObject();
  }
  AutoV8 v8(aCx);
  v8::Local<v8::Context> ctx = v8.context();
  v8::TryCatch tryCatch(isolate);
  if (!shape->classTemplate) {
    ClassTemplate(aCx, aClass);
    shape->classTemplate = &State(aCx).templates[aClass];
  }
  v8::Local<v8::FunctionTemplate> ft = shape->classTemplate->Get(isolate);
  v8::Local<v8::Value> proto = aProto ? ToV8(aCx, aProto).As<v8::Value>()
                                      : v8::Null(isolate).As<v8::Value>();
  if (!shape->instanceProtoSet && aProto) {
    shape->instanceProtoSet = true;
    v8::Local<v8::Function> constructor;
    if (ft->GetFunction(ctx).ToLocal(&constructor)) {
      (void)constructor->Set(ctx, v8::String::NewFromUtf8Literal(isolate, "prototype"), proto);
    }
  }
  v8::Local<v8::Object> object;
  if (!ft->InstanceTemplate()->NewInstance(ctx).ToLocal(&object)) {
    v8.Check(tryCatch);
    return nullptr;
  }
  if (object->GetPrototype() != proto && object->SetPrototype(ctx, proto).IsNothing()) {
    v8.Check(tryCatch);
    return nullptr;
  }
  if (shape->boilerplate.IsEmpty()) {
    v8::Local<v8::Object> clone = object->Clone(isolate);
    shape->boilerplate.Reset(isolate, clone);
    shape->boilerplate.SetWeak();
    shape->boilerplateProto = aProto.get();
    KeepBoilerplateInRealm(aCx, ctx, clone);
  }
  ObjectCell* cell = NewObjectCell(aCx, shape, object, true);
  return cell->asObject();
}

namespace {
void* CreateDOMReflectorV8Impl(JSContext* aCx, const JSClass* aClass,
                               JS::Handle<JSObject*> aProto, void* aNative,
                               JSObject* aUnforgeableHolder) {
  V8WrapRequest* req = gV8WrapRequest;
  if (!req) {
    return nullptr;
  }
  Shape* shape = ShapeFor(aClass, aCx->realm());
  MOZ_RELEASE_ASSERT(shape->anchorSlots);
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Object> object;
  v8::Global<v8::Object>* unforgeableBp = nullptr;
  v8::Global<v8::Object>* protoBp = nullptr;
  if (aUnforgeableHolder) {
    unforgeableBp = &RealmData(aCx->realm())
                         .unforgeableBoilerplates[aUnforgeableHolder];
  }
  if (!unforgeableBp && aProto && shape->boilerplateProto &&
      shape->boilerplateProto != aProto.get()) {
    protoBp = &RealmData(aCx->realm()).protoBoilerplates[{aClass, aProto.get()}];
  }
  v8::Global<v8::Object>* hitBp = nullptr;
  if (unforgeableBp && !unforgeableBp->IsEmpty()) {
    hitBp = unforgeableBp;
  } else if (!unforgeableBp && shape->boilerplateProto == aProto.get() &&
             !shape->boilerplate.IsEmpty()) {
    hitBp = &shape->boilerplate;
  } else if (protoBp && !protoBp->IsEmpty()) {
    hitBp = protoBp;
  }
  Anchor* anchor = nullptr;
  if (hitBp) [[likely]] {
    v8::Local<v8::Object> bpLocal = hitBp->Get(isolate);
    anchor = cppgc::MakeGarbageCollected<Anchor>(
        aCx->runtime->cppHeap->GetAllocationHandle(),
        cppgc::AdditionalBytes(sizeof(JS::Value) * shape->reservedSlots),
        nullptr);
    object = v8::vge::CloneAndWrap(isolate, bpLocal, anchor, kAnchorTag);
  } else {
    v8::Local<v8::Context> ctx = aCx->v8Context();
    v8::Context::Scope ctxScope(ctx);
    v8::TryCatch tryCatch(isolate);
    if (!shape->classTemplate) {
      ClassTemplate(aCx, aClass);
      shape->classTemplate = &State(aCx).templates[aClass];
    }
    v8::Local<v8::FunctionTemplate> ft = shape->classTemplate->Get(isolate);
    v8::Local<v8::Value> proto = aProto ? ToV8(aCx, aProto).As<v8::Value>()
                                        : v8::Null(isolate).As<v8::Value>();
    if (!shape->instanceProtoSet && aProto) {
      shape->instanceProtoSet = true;
      v8::Local<v8::Function> constructor;
      if (ft->GetFunction(ctx).ToLocal(&constructor)) {
        (void)constructor->Set(
            ctx, v8::String::NewFromUtf8Literal(isolate, "prototype"), proto);
      }
    }
    if (!ft->InstanceTemplate()->NewInstance(ctx).ToLocal(&object)) {
      if (tryCatch.HasCaught() && !tryCatch.HasTerminated()) {
        aCx->setPending(tryCatch.Exception());
      }
      return nullptr;
    }
    if (object->GetPrototype() != proto &&
        object->SetPrototype(ctx, proto).IsNothing()) {
      if (tryCatch.HasCaught() && !tryCatch.HasTerminated()) {
        aCx->setPending(tryCatch.Exception());
      }
      return nullptr;
    }
    if (aUnforgeableHolder &&
        !CopyUnforgeablePropertiesToV8(aCx, ctx, object, aUnforgeableHolder)) {
      return nullptr;
    }
    if (unforgeableBp) {
      v8::Local<v8::Object> clone = object->Clone(isolate);
      unforgeableBp->Reset(isolate, clone);
      unforgeableBp->SetWeak();
      KeepBoilerplateInRealm(aCx, ctx, clone);
    } else if (protoBp) {
      v8::Local<v8::Object> clone = object->Clone(isolate);
      protoBp->Reset(isolate, clone);
      protoBp->SetWeak();
      KeepBoilerplateInRealm(aCx, ctx, clone);
    } else if (shape->boilerplate.IsEmpty()) {
      v8::Local<v8::Object> clone = object->Clone(isolate);
      shape->boilerplate.Reset(isolate, clone);
      shape->boilerplate.SetWeak();
      shape->boilerplateProto = aProto.get();
      KeepBoilerplateInRealm(aCx, ctx, clone);
    }
    anchor = cppgc::MakeGarbageCollected<Anchor>(
        aCx->runtime->cppHeap->GetAllocationHandle(),
        cppgc::AdditionalBytes(sizeof(JS::Value) * shape->reservedSlots),
        nullptr);
    v8::Object::Wrap(isolate, object, anchor, kAnchorTag);
  }
  JS::Value* slots = anchor->Slots();
  static_assert(DOM_OBJECT_SLOT == 0);
  slots[DOM_OBJECT_SLOT] = JS::PrivateValue(aNative);
  for (size_t i = 1; i < shape->reservedSlots; i++) {
    slots[i] = JS::UndefinedValue();
  }
  anchor->SetReflectorShape(shape);
  if (shape->base.realm) {
    shape->base.realm->liveCells++;
  }
  RegisterAnchor(aCx->runtime, anchor);
  anchor->SetWrapper(isolate, object);
  *req->out = object;
  *req->realm = aCx->realm();
  if (gDirectPathStats) {
    DirectCountPath("dom-anchor-only-created");
  }
  return anchor;
}
}  // namespace

void* CreateDOMReflectorV8(JSContext* aCx, const JSClass* aClass,
                           JS::Handle<JSObject*> aProto, void* aNative) {
  return CreateDOMReflectorV8Impl(aCx, aClass, aProto, aNative, nullptr);
}

void* CreateDOMReflectorV8Unforgeable(
    JSContext* aCx, const JSClass* aClass, JS::Handle<JSObject*> aProto,
    void* aNative, JS::Handle<JSObject*> aUnforgeableHolder) {
  return CreateDOMReflectorV8Impl(aCx, aClass, aProto, aNative,
                                  aUnforgeableHolder.get());
}

namespace {

struct PrebakedCallableSpec {
  JSNative native = nullptr;
  const JSJitInfo* info = nullptr;
  unsigned nargs = 0;
  std::string fnName;
  size_t snapDataIndex = 0;
};

struct PrebakedInterfaceDesc {
  const mozilla::dom::NativePropertyHooks* hooks = nullptr;
  const char* tagName = nullptr;
  bool isWindowGlobal = false;
  size_t snapDataIndex = 0;
};

struct PrebakedRegistry {
  std::once_flag initOnce;
  std::vector<PrebakedCallableSpec> callables;
  std::vector<PrebakedInterfaceDesc> interfaces;
  std::vector<intptr_t> extRefs;
  std::mutex snapMutex;
  v8::StartupData customBlob = {nullptr, 0};
  bool blobReady = false;
};

PrebakedRegistry& GetPrebakedRegistry() {
  static PrebakedRegistry sReg;
  std::call_once(sReg.initOnce, []() {
    const PrebakedInterfaceDesc kDescs[] = {
        {&mozilla::dom::Window_Binding::sNativePropertyHooks, "Window", true, 0},
        {&mozilla::dom::EventTarget_Binding::sNativePropertyHooks, "EventTarget", false, 0},
        {&mozilla::dom::Node_Binding::sNativePropertyHooks, "Node", false, 0},
        {&mozilla::dom::Element_Binding::sNativePropertyHooks, "Element", false, 0},
        {&mozilla::dom::HTMLElement_Binding::sNativePropertyHooks, "HTMLElement", false, 0},
        {&mozilla::dom::Document_Binding::sNativePropertyHooks, "Document", false, 0},
        {&mozilla::dom::HTMLDocument_Binding::sNativePropertyHooks, "HTMLDocument", false, 0},
        {&mozilla::dom::CharacterData_Binding::sNativePropertyHooks, "CharacterData", false, 0},
        {&mozilla::dom::Text_Binding::sNativePropertyHooks, "Text", false, 0},
        {&mozilla::dom::CSSStyleProperties_Binding::sNativePropertyHooks, "CSSStyleProperties", false, 0},
    };
    for (const auto& d : kDescs) {
      sReg.interfaces.push_back(d);
    }

    std::unordered_set<intptr_t> seen;
    auto addRef = [&](intptr_t p) {
      if (p != 0 && seen.insert(p).second) {
        sReg.extRefs.push_back(p);
      }
    };
    std::vector<intptr_t> accessRefs;
    proxy::AppendWindowAccessCheckExternalRefs(accessRefs);
    for (intptr_t p : accessRefs) {
      addRef(p);
    }
    addRef(reinterpret_cast<intptr_t>(&WindowIndexedGetter));
    addRef(reinterpret_cast<intptr_t>(&WindowIndexedSetter));
    addRef(reinterpret_cast<intptr_t>(&WindowIndexedQuery));
    addRef(reinterpret_cast<intptr_t>(&WindowIndexedDeleter));
    addRef(reinterpret_cast<intptr_t>(&WindowIndexedEnumerator));
    addRef(reinterpret_cast<intptr_t>(&WindowIndexedDefiner));
    addRef(reinterpret_cast<intptr_t>(&NativeFunctionCallback));

    auto normInfo = [](const JSJitInfo* aInfo) -> const JSJitInfo* {
      if (aInfo && aInfo->type() == JSJitInfo::OpType::TrampolineNative) {
        return nullptr;
      }
      return aInfo;
    };

    auto registerCallable = [&](JSNative aNative, const JSJitInfo* aRawInfo,
                                unsigned aNargs, const std::string& aFnName) {
      const JSJitInfo* info = normInfo(aRawInfo);
      if (info && info->vgeDirect) {
        addRef(reinterpret_cast<intptr_t>(info->vgeDirect));
        if (info->vgeFast) {
          if (const v8::CFunction* cf = info->vgeFast()) {
            addRef(reinterpret_cast<intptr_t>(cf));
          }
        }
      }
      sReg.callables.push_back({aNative, info, aNargs, aFnName, 0});
    };

    auto scanProps = [&](const mozilla::dom::NativeProperties* np, bool includeUnforgeable) {
      if (!np) return;
      if (np->HasMethods()) {
        for (const auto* p = np->Methods(); p->specs; ++p) {
          if (p->disablers) continue;
          for (const JSFunctionSpec* fs = p->specs; fs->name; ++fs) {
            if (fs->selfHostedName || (fs->flags & JSFUN_CONSTRUCTOR) ||
                !fs->call.op || fs->name.isSymbol()) {
              continue;
            }
            registerCallable(fs->call.op, fs->call.info, fs->nargs,
                             fs->name.string());
          }
        }
      }
      auto scanAttrList = [&](const mozilla::dom::Prefable<const JSPropertySpec>* list) {
        for (const auto* p = list; p->specs; ++p) {
          if (p->disablers) continue;
          for (const JSPropertySpec* ps = p->specs; ps->name; ++ps) {
            if (!ps->isAccessor() || ps->isSelfHosted() || ps->name.isSymbol()) {
              continue;
            }
            const JSNativeWrapper& getW = ps->u.accessors.getter.native;
            const JSNativeWrapper& setW = ps->u.accessors.setter.native;
            if (!getW.op && !setW.op) continue;
            std::string baseName(ps->name.string());
            if (getW.op) {
              registerCallable(getW.op, getW.info, 0, "get " + baseName);
            }
            if (setW.op) {
              registerCallable(setW.op, setW.info, 1, "set " + baseName);
            }
          }
        }
      };
      if (np->HasAttributes()) {
        scanAttrList(np->Attributes());
      }
      if (includeUnforgeable && np->HasUnforgeableAttributes()) {
        scanAttrList(np->UnforgeableAttributes());
      }
    };

    for (const auto& iface : sReg.interfaces) {
      scanProps(iface.hooks ? iface.hooks->mNativeProperties.regular : nullptr,
                iface.isWindowGlobal);
    }
    sReg.extRefs.push_back(0);
  });
  return sReg;
}

const char kPrebakeIntrinsicsScript[] =
    "(() => {"
    " const gp = Object.getPrototypeOf;"
    " const agf = gp(async function*(){});"
    " return [gp(gp([][Symbol.iterator]())), gp(agf.prototype),"
    " gp(new Map().entries()), gp(new Set().values()),"
    " gp(function*(){}).constructor, gp(async function(){}).constructor,"
    " agf.constructor, gp(Int8Array), eval, Function, Object.isExtensible,"
    " Reflect.set,"
    " Array.prototype.values, Array.prototype.keys, Array.prototype.entries,"
    " Array.prototype.forEach, Object.prototype.valueOf];"
    "})()";

}

const intptr_t* GetPrebakedSnapshotExternalReferences() {
  return GetPrebakedRegistry().extRefs.data();
}

void MarkCustomSnapshotImported(const v8::StartupData& aBlob) {
  PrebakedRegistry& reg = GetPrebakedRegistry();
  std::lock_guard<std::mutex> lock(reg.snapMutex);
  if (aBlob.data && aBlob.raw_size > 0) {
    reg.customBlob = aBlob;
    reg.blobReady = true;
    size_t nextDataIdx = 1;
    for (size_t i = 0; i < reg.callables.size(); ++i) {
      reg.callables[i].snapDataIndex = nextDataIdx++;
    }
    for (size_t i = 0; i < reg.interfaces.size(); ++i) {
      if (!reg.interfaces[i].isWindowGlobal) {
        reg.interfaces[i].snapDataIndex = nextDataIdx++;
      }
    }
  }
}

const v8::StartupData* GetActiveCustomSnapshotBlob() {
  PrebakedRegistry& reg = GetPrebakedRegistry();
  return (reg.blobReady && reg.customBlob.data && reg.customBlob.raw_size > 0)
             ? &reg.customBlob
             : nullptr;
}

bool EnsurePrebakedCustomSnapshot(v8::StartupData* aOutBlob) {
  PrebakedRegistry& reg = GetPrebakedRegistry();
  std::lock_guard<std::mutex> lock(reg.snapMutex);
  if (reg.blobReady) {
    if (aOutBlob) *aOutBlob = reg.customBlob;
    return reg.customBlob.data != nullptr && reg.customBlob.raw_size > 0;
  }
  reg.blobReady = true;

  static const bool sDirectOff = !!getenv("VGE_V8_DIRECT_OFF");
  std::unique_ptr<v8::ArrayBuffer::Allocator> abAlloc(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams createParams;
  createParams.array_buffer_allocator = abAlloc.get();
  createParams.external_references = reg.extRefs.data();

  {
    v8::SnapshotCreator creator(createParams);
    v8::Isolate* isolate = creator.GetIsolate();
    v8::HandleScope hs(isolate);

    v8::Local<v8::ObjectTemplate> holderTpl = v8::ObjectTemplate::New(isolate);
    holderTpl->SetInternalFieldCount(2);
    size_t holderIdx = creator.AddData(holderTpl);
    MOZ_RELEASE_ASSERT(holderIdx == 0);

    std::vector<v8::Local<v8::FunctionTemplate>> callableTpls;
    callableTpls.resize(reg.callables.size());
    for (size_t i = 0; i < reg.callables.size(); ++i) {
      auto& c = reg.callables[i];
      v8::FunctionCallback direct = c.info ? c.info->vgeDirect : nullptr;
      v8::FunctionCallback cb =
          (direct && !sDirectOff) ? direct : NativeFunctionCallback;
      const v8::CFunction* fast =
          (direct && !sDirectOff && c.info && c.info->vgeFast)
              ? c.info->vgeFast()
              : nullptr;
      v8::Local<v8::FunctionTemplate> mt = v8::FunctionTemplate::New(
          isolate, cb, v8::Integer::New(isolate, static_cast<int32_t>(i)),
          v8::Local<v8::Signature>(), static_cast<int>(c.nargs),
          v8::ConstructorBehavior::kThrow, v8::SideEffectType::kHasSideEffect,
          fast);
      mt->SetClassName(
          v8::String::NewFromUtf8(isolate, c.fnName.c_str(),
                                  v8::NewStringType::kInternalized)
              .ToLocalChecked());
      c.snapDataIndex = creator.AddData(mt);
      callableTpls[i] = mt;
    }

    auto v8DataAttrs = [](unsigned aAttrs) -> v8::PropertyAttribute {
      int out = v8::None;
      if (aAttrs & JSPROP_READONLY) out |= v8::ReadOnly;
      if (!(aAttrs & JSPROP_ENUMERATE)) out |= v8::DontEnum;
      if (aAttrs & JSPROP_PERMANENT) out |= v8::DontDelete;
      return static_cast<v8::PropertyAttribute>(out);
    };
    auto v8AccessorAttrs = [](unsigned aAttrs) -> v8::PropertyAttribute {
      int out = v8::None;
      if (!(aAttrs & JSPROP_ENUMERATE)) out |= v8::DontEnum;
      if (aAttrs & JSPROP_PERMANENT) out |= v8::DontDelete;
      return static_cast<v8::PropertyAttribute>(out);
    };

    size_t callableCursor = 0;
    v8::Local<v8::FunctionTemplate> windowGlobalFt;
    size_t windowIfaceIdx = 0;
    size_t windowCallableStart = 0;
    bool hasWindowIface = false;

    for (size_t ifaceIdx = 0; ifaceIdx < reg.interfaces.size(); ++ifaceIdx) {
      auto& iface = reg.interfaces[ifaceIdx];
      const mozilla::dom::NativeProperties* np =
          iface.hooks ? iface.hooks->mNativeProperties.regular : nullptr;
      v8::Local<v8::FunctionTemplate> ft = v8::FunctionTemplate::New(isolate);
      ft->SetClassName(
          v8::String::NewFromUtf8(
              isolate,
              iface.isWindowGlobal ? "Window"
                                   : (std::string(iface.tagName) + "Prototype")
                                         .c_str(),
              v8::NewStringType::kInternalized)
              .ToLocalChecked());
      v8::Local<v8::ObjectTemplate> tpl = ft->InstanceTemplate();
      if (iface.isWindowGlobal) {
        hasWindowIface = true;
        windowIfaceIdx = ifaceIdx;
        windowCallableStart = callableCursor;
        proxy::InstallWindowAccessCheck(tpl);
        tpl->SetHandler(v8::IndexedPropertyHandlerConfiguration(
            WindowIndexedGetter, WindowIndexedSetter, WindowIndexedQuery,
            WindowIndexedDeleter, WindowIndexedEnumerator, WindowIndexedDefiner,
            static_cast<v8::IndexedPropertyDescriptorCallback>(nullptr),
            v8::Undefined(isolate)));
      }
      if (np) {
        if (np->HasMethods()) {
          for (const auto* p = np->Methods(); p->specs; ++p) {
            if (p->disablers) continue;
            for (const JSFunctionSpec* fs = p->specs; fs->name; ++fs) {
              if (fs->selfHostedName || (fs->flags & JSFUN_CONSTRUCTOR) ||
                  !fs->call.op || fs->name.isSymbol()) {
                continue;
              }
              v8::Local<v8::FunctionTemplate> mt =
                  callableTpls[callableCursor++];
              if (!iface.isWindowGlobal) {
                v8::Local<v8::String> propName =
                    v8::String::NewFromUtf8(isolate, fs->name.string(),
                                            v8::NewStringType::kInternalized)
                        .ToLocalChecked();
                tpl->Set(propName, mt,
                         v8DataAttrs(fs->flags & ~JSFUN_FLAGS_MASK));
              }
            }
          }
        }
        auto applyAttrs =
            [&](const mozilla::dom::Prefable<const JSPropertySpec>* list) {
              for (const auto* p = list; p->specs; ++p) {
                if (p->disablers) continue;
                for (const JSPropertySpec* ps = p->specs; ps->name; ++ps) {
                  if (!ps->isAccessor() || ps->isSelfHosted() ||
                      ps->name.isSymbol()) {
                    continue;
                  }
                  const JSNativeWrapper& getW = ps->u.accessors.getter.native;
                  const JSNativeWrapper& setW = ps->u.accessors.setter.native;
                  if (!getW.op && !setW.op) continue;
                  v8::Local<v8::FunctionTemplate> gt =
                      getW.op ? callableTpls[callableCursor++]
                              : v8::Local<v8::FunctionTemplate>();
                  v8::Local<v8::FunctionTemplate> st =
                      setW.op ? callableTpls[callableCursor++]
                              : v8::Local<v8::FunctionTemplate>();
                  if (!iface.isWindowGlobal) {
                    v8::Local<v8::String> propName =
                        v8::String::NewFromUtf8(
                            isolate, ps->name.string(),
                            v8::NewStringType::kInternalized)
                            .ToLocalChecked();
                    tpl->SetAccessorProperty(propName, gt, st,
                                             v8AccessorAttrs(ps->attributes()));
                  }
                }
              }
            };
        if (np->HasAttributes()) {
          applyAttrs(np->Attributes());
        }
        if (iface.isWindowGlobal && np->HasUnforgeableAttributes()) {
          applyAttrs(np->UnforgeableAttributes());
        }
        if (!iface.isWindowGlobal && np->HasConstants()) {
          for (const auto* p = np->Constants(); p->specs; ++p) {
            if (p->disablers) continue;
            for (const mozilla::dom::ConstantSpec* cs = p->specs; cs->name;
                 ++cs) {
              v8::Local<v8::Value> cval;
              if (cs->value.isInt32()) {
                cval = v8::Integer::New(isolate, cs->value.toInt32());
              } else if (cs->value.isDouble()) {
                cval = v8::Number::New(isolate, cs->value.toDouble());
              } else if (cs->value.isBoolean()) {
                cval = v8::Boolean::New(isolate, cs->value.toBoolean());
              } else if (cs->value.isNull()) {
                cval = v8::Null(isolate);
              } else {
                continue;
              }
              v8::Local<v8::String> cname =
                  v8::String::NewFromUtf8(isolate, cs->name,
                                          v8::NewStringType::kInternalized)
                      .ToLocalChecked();
              tpl->Set(cname, cval,
                       static_cast<v8::PropertyAttribute>(v8::ReadOnly |
                                                          v8::DontDelete));
            }
          }
        }
      }
      if (!iface.isWindowGlobal) {
        tpl->Set(v8::Symbol::GetToStringTag(isolate),
                 v8::String::NewFromUtf8(isolate, iface.tagName,
                                         v8::NewStringType::kInternalized)
                     .ToLocalChecked(),
                 static_cast<v8::PropertyAttribute>(v8::ReadOnly |
                                                    v8::DontEnum));
        iface.snapDataIndex = creator.AddData(ft);
      } else {
        windowGlobalFt = ft;
      }
    }
    MOZ_RELEASE_ASSERT(callableCursor == reg.callables.size());

    v8::Local<v8::Context> defCtx = v8::Context::New(isolate);
    creator.SetDefaultContext(defCtx);

    v8::Local<v8::Context> winCtx =
        v8::Context::New(isolate, nullptr, windowGlobalFt->InstanceTemplate());
    {
      v8::Context::Scope cs(winCtx);
      v8::Local<v8::Object> inner =
          v8::InnerGlobalOfProxy(isolate, winCtx->Global()).As<v8::Object>();
      (void)inner->Delete(winCtx,
                          v8::String::NewFromUtf8Literal(isolate, "console"));

      if (hasWindowIface) {
        const auto& wIface = reg.interfaces[windowIfaceIdx];
        const mozilla::dom::NativeProperties* wnp =
            wIface.hooks ? wIface.hooks->mNativeProperties.regular : nullptr;
        size_t wCursor = windowCallableStart;
        if (wnp) {
          if (wnp->HasMethods()) {
            for (const auto* p = wnp->Methods(); p->specs; ++p) {
              if (p->disablers) continue;
              for (const JSFunctionSpec* fs = p->specs; fs->name; ++fs) {
                if (fs->selfHostedName || (fs->flags & JSFUN_CONSTRUCTOR) ||
                    !fs->call.op || fs->name.isSymbol()) {
                  continue;
                }
                v8::Local<v8::Function> fn =
                    callableTpls[wCursor++]->GetFunction(winCtx).ToLocalChecked();
                v8::Local<v8::String> propName =
                    v8::String::NewFromUtf8(isolate, fs->name.string(),
                                            v8::NewStringType::kInternalized)
                        .ToLocalChecked();
                (void)inner->DefineOwnProperty(
                    winCtx, propName, fn,
                    v8DataAttrs(fs->flags & ~JSFUN_FLAGS_MASK));
              }
            }
          }
          auto applyWinAttrs =
              [&](const mozilla::dom::Prefable<const JSPropertySpec>* list) {
                for (const auto* p = list; p->specs; ++p) {
                  if (p->disablers) continue;
                  for (const JSPropertySpec* ps = p->specs; ps->name; ++ps) {
                    if (!ps->isAccessor() || ps->isSelfHosted() ||
                        ps->name.isSymbol()) {
                      continue;
                    }
                    const JSNativeWrapper& getW = ps->u.accessors.getter.native;
                    const JSNativeWrapper& setW = ps->u.accessors.setter.native;
                    if (!getW.op && !setW.op) continue;
                    v8::Local<v8::Function> gf =
                        getW.op
                            ? callableTpls[wCursor++]
                                  ->GetFunction(winCtx)
                                  .ToLocalChecked()
                            : v8::Local<v8::Function>();
                    v8::Local<v8::Function> sf =
                        setW.op
                            ? callableTpls[wCursor++]
                                  ->GetFunction(winCtx)
                                  .ToLocalChecked()
                            : v8::Local<v8::Function>();
                    v8::Local<v8::String> propName =
                        v8::String::NewFromUtf8(
                            isolate, ps->name.string(),
                            v8::NewStringType::kInternalized)
                            .ToLocalChecked();
                    inner->SetAccessorProperty(
                        propName, gf, sf, v8AccessorAttrs(ps->attributes()));
                  }
                }
              };
          if (wnp->HasAttributes()) {
            applyWinAttrs(wnp->Attributes());
          }
          if (wnp->HasUnforgeableAttributes()) {
            applyWinAttrs(wnp->UnforgeableAttributes());
          }
          if (wnp->HasConstants()) {
            for (const auto* p = wnp->Constants(); p->specs; ++p) {
              if (p->disablers) continue;
              for (const mozilla::dom::ConstantSpec* cs = p->specs; cs->name;
                   ++cs) {
                v8::Local<v8::Value> cval;
                if (cs->value.isInt32()) {
                  cval = v8::Integer::New(isolate, cs->value.toInt32());
                } else if (cs->value.isDouble()) {
                  cval = v8::Number::New(isolate, cs->value.toDouble());
                } else if (cs->value.isBoolean()) {
                  cval = v8::Boolean::New(isolate, cs->value.toBoolean());
                } else if (cs->value.isNull()) {
                  cval = v8::Null(isolate);
                } else {
                  continue;
                }
                v8::Local<v8::String> cname =
                    v8::String::NewFromUtf8(isolate, cs->name,
                                            v8::NewStringType::kInternalized)
                        .ToLocalChecked();
                (void)inner->DefineOwnProperty(
                    winCtx, cname, cval,
                    static_cast<v8::PropertyAttribute>(v8::ReadOnly |
                                                       v8::DontDelete));
              }
            }
          }
        }
      }

      std::vector<v8::Local<v8::Value>> bundle(2 * JSProto_LIMIT + 17,
                                               v8::Undefined(isolate));
      for (size_t k = 1; k < JSProto_LIMIT; ++k) {
        const char* cname = StandardClassName(JSProtoKey(k));
        if (!cname) continue;
        v8::Local<v8::Value> cval;
        if (inner
                ->GetRealNamedProperty(
                    winCtx,
                    v8::String::NewFromUtf8(isolate, cname).ToLocalChecked())
                .ToLocal(&cval) &&
            cval->IsObject()) {
          bundle[k] = cval;
          if (cval->IsFunction()) {
            v8::Local<v8::Value> pval;
            if (cval.As<v8::Object>()
                    ->GetRealNamedProperty(
                        winCtx,
                        v8::String::NewFromUtf8Literal(isolate, "prototype"))
                    .ToLocal(&pval) &&
                pval->IsObject()) {
              bundle[JSProto_LIMIT + k] = pval;
            }
          }
        }
      }
      v8::Local<v8::Script> scr;
      v8::Local<v8::Value> scrRes;
      if (v8::Script::Compile(
              winCtx,
              v8::String::NewFromUtf8Literal(isolate, kPrebakeIntrinsicsScript))
              .ToLocal(&scr) &&
          scr->Run(winCtx).ToLocal(&scrRes) && scrRes->IsArray()) {
        v8::Local<v8::Array> arr = scrRes.As<v8::Array>();
        for (uint32_t j = 0; j < 17; ++j) {
          v8::Local<v8::Value> elem;
          if (arr->Get(winCtx, j).ToLocal(&elem)) {
            bundle[2 * JSProto_LIMIT + j] = elem;
          }
        }
        const JSProtoKey fnKeys[4] = {JSProto_GeneratorFunction,
                                      JSProto_AsyncFunction,
                                      JSProto_AsyncGeneratorFunction,
                                      JSProto_TypedArray};
        for (uint32_t j = 0; j < 4; ++j) {
          v8::Local<v8::Value> fnVal = bundle[2 * JSProto_LIMIT + 4 + j];
          if (fnVal->IsObject()) {
            bundle[fnKeys[j]] = fnVal;
            v8::Local<v8::Value> pval;
            if (fnVal.As<v8::Object>()
                    ->GetRealNamedProperty(
                        winCtx,
                        v8::String::NewFromUtf8Literal(isolate, "prototype"))
                    .ToLocal(&pval) &&
                pval->IsObject()) {
              bundle[JSProto_LIMIT + fnKeys[j]] = pval;
            }
          }
        }
      }
      v8::Local<v8::Array> packed =
          v8::Array::New(isolate, bundle.data(), bundle.size());
      size_t winSnapIdx = creator.AddContext(winCtx);
      MOZ_RELEASE_ASSERT(winSnapIdx == 0);
      size_t dataIdx = creator.AddData(winCtx, packed);
      MOZ_RELEASE_ASSERT(dataIdx == 0);
    }

    reg.customBlob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  if (aOutBlob) *aOutBlob = reg.customBlob;
  return reg.customBlob.data != nullptr && reg.customBlob.raw_size > 0;
}

const NativeTemplate* PrebakedNativeTemplateAt(JSContext* aCx,
                                               uint32_t aIndex) {
  PrebakedRegistry& reg = GetPrebakedRegistry();
  if (aIndex >= reg.callables.size()) {
    return nullptr;
  }
  ClassesState& state = State(aCx);
  auto it = state.prebakedNativeTemplates.find(aIndex);
  if (it != state.prebakedNativeTemplates.end()) {
    return it->second.get();
  }
  const auto& spec = reg.callables[aIndex];
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope scope(isolate);
  v8::Local<v8::FunctionTemplate> tpl;
  if (!isolate
           ->GetDataFromSnapshotOnce<v8::FunctionTemplate>(spec.snapDataIndex)
           .ToLocal(&tpl)) {
    return nullptr;
  }
  auto owned = std::make_unique<NativeTemplate>();
  NativeTemplate* record = owned.get();
  record->native = spec.native;
  record->info = spec.info;
  record->nargs = spec.nargs;
  JSString* rawAtom = JS_AtomizeString(aCx, spec.fnName.c_str());
  record->atom = rawAtom ? PinAtom(rawAtom) : nullptr;
  record->tpl.Reset(isolate, tpl);
  state.nativeTemplateSet.insert(record);
  state.prebakedNativeTemplates.emplace(aIndex, std::move(owned));
  return record;
}

bool HasPrebakedWindowProperties(
    JSContext* aCx, JS::Handle<JSObject*> aObj,
    const mozilla::dom::NativeProperties* aProperties) {
  if (!aObj ||
      aProperties !=
          mozilla::dom::Window_Binding::sNativePropertyHooks.mNativeProperties
              .regular) {
    return false;
  }
  JS::Realm* realm = RealmOfCell(aObj);
  return realm && RealmData(realm).prebakedWindowProps;
}

bool HasPrebakedWindowUnforgeables(JSContext* aCx, JS::Handle<JSObject*> aObj) {
  if (!aObj || !IsWindowGlobalClass(JS::GetClass(aObj))) {
    return false;
  }
  JS::Realm* realm = RealmOfCell(aObj);
  return realm && RealmData(realm).prebakedWindowProps;
}

JSObject* CreateDOMPrototypeObject(
    JSContext* aCx, JS::Handle<JSObject*> aGlobal,
    JS::Handle<JSObject*> aParentProto, const JSClass* aProtoClass,
    const mozilla::dom::NativeProperties* aProperties,
    JS::Handle<JSString*> aName) {
  if (!aProtoClass || !aProperties || HasPropertyHooks(aProtoClass) ||
      aProtoClass->getCall() || aProtoClass->getConstruct() ||
      (aProtoClass->flags & JSCLASS_EMULATES_UNDEFINED) ||
      aProtoClass->isProxyObject()) {
    return nullptr;
  }

  ProtoEnabledMask enabledMask = {};
  constexpr uint32_t kMaxMaskBits = uint32_t(enabledMask.size() * 64);
  uint32_t bit = 0;
  auto scanPrefable = [&](auto* aProps) -> bool {
    for (; aProps->specs; ++aProps) {
      if (bit >= kMaxMaskBits) {
        return false;
      }
      if (aProps->isEnabled(aCx, aGlobal)) {
        enabledMask[bit >> 6] |= (1ull << (bit & 63));
      }
      ++bit;
    }
    return true;
  };
  if (aProperties->HasMethods() && !scanPrefable(aProperties->Methods())) {
    return nullptr;
  }
  if (aProperties->HasAttributes() &&
      !scanPrefable(aProperties->Attributes())) {
    return nullptr;
  }
  if (aProperties->HasConstants() && !scanPrefable(aProperties->Constants())) {
    return nullptr;
  }

  ClassesState& state = State(aCx);
  ProtoTemplateKey key(aProtoClass, enabledMask);
  auto it = state.protoTemplates.find(key);
  ProtoTemplateEntry* entry = nullptr;
  v8::Isolate* isolate = aCx->isolate;
  if (it != state.protoTemplates.end()) {
    entry = it->second.get();
  } else {
    auto owned = std::make_unique<ProtoTemplateEntry>();
    v8::HandleScope scope(isolate);
    const PrebakedInterfaceDesc* prebakedIface = nullptr;
    if (GetActiveCustomSnapshotBlob()) {
      for (const auto& cand : GetPrebakedRegistry().interfaces) {
        if (!cand.isWindowGlobal && cand.hooks &&
            cand.hooks->mNativeProperties.regular == aProperties) {
          prebakedIface = &cand;
          break;
        }
      }
    }
    const bool useProtoTemplate = JSCLASS_RESERVED_SLOTS(aProtoClass) == 0 &&
                                  !aProtoClass->hasTrace() &&
                                  !aProtoClass->hasFinalize();
    if (prebakedIface && !useProtoTemplate) {
      auto baseIt = state.prebakedProtoTemplates.find(aProperties);
      v8::Local<v8::FunctionTemplate> prebakedFt;
      if (baseIt != state.prebakedProtoTemplates.end()) {
        prebakedFt = baseIt->second.Get(isolate);
      } else if (isolate
                     ->GetDataFromSnapshotOnce<v8::FunctionTemplate>(
                         prebakedIface->snapDataIndex)
                     .ToLocal(&prebakedFt)) {
        state.prebakedProtoTemplates[aProperties].Reset(isolate, prebakedFt);
      }
      if (!prebakedFt.IsEmpty()) {
        owned->isProtoTemplate = false;
        auto isBitEnabled = [&](uint32_t aBit) -> bool {
          return (enabledMask[aBit >> 6] & (1ull << (aBit & 63))) != 0;
        };
        uint32_t curBit = 0;
        if (aProperties->HasMethods()) {
          for (const auto* props = aProperties->Methods(); props->specs;
               ++props, ++curBit) {
            if (!isBitEnabled(curBit)) continue;
            for (const JSFunctionSpec* fs = props->specs; fs->name; ++fs) {
              if (props->disablers || fs->selfHostedName ||
                  (fs->flags & JSFUN_CONSTRUCTOR) || !fs->call.op ||
                  fs->name.isSymbol()) {
                owned->extraFuncs.push_back(fs);
              }
            }
          }
        }
        if (aProperties->HasAttributes()) {
          for (const auto* props = aProperties->Attributes(); props->specs;
               ++props, ++curBit) {
            if (!isBitEnabled(curBit)) continue;
            for (const JSPropertySpec* ps = props->specs; ps->name; ++ps) {
              const JSNativeWrapper& getW = ps->u.accessors.getter.native;
              const JSNativeWrapper& setW = ps->u.accessors.setter.native;
              if (props->disablers || !ps->isAccessor() || ps->isSelfHosted() ||
                  ps->name.isSymbol() || (!getW.op && !setW.op)) {
                owned->extraProps.push_back(ps);
              }
            }
          }
        }
        if (aProperties->HasConstants()) {
          for (const auto* props = aProperties->Constants(); props->specs;
               ++props, ++curBit) {
            if (!isBitEnabled(curBit)) continue;
            for (const mozilla::dom::ConstantSpec* cs = props->specs; cs->name;
                 ++cs) {
              const bool isPrebaked =
                  !props->disablers &&
                  (cs->value.isInt32() || cs->value.isDouble() ||
                   cs->value.isBoolean() || cs->value.isNull());
              if (!isPrebaked) {
                owned->extraConsts.push_back(cs);
              }
            }
          }
        }
        owned->ft.Reset(isolate, prebakedFt);
        entry = owned.get();
        state.protoTemplates.emplace(key, std::move(owned));
      }
    }
  }
  if (!entry) {
    auto owned = std::make_unique<ProtoTemplateEntry>();
    v8::HandleScope scope(isolate);
    v8::Local<v8::FunctionTemplate> ft = v8::FunctionTemplate::New(isolate);
    if (aProtoClass->name) {
      ft->SetClassName(v8::String::NewFromUtf8(isolate, aProtoClass->name,
                                               v8::NewStringType::kInternalized)
                           .ToLocalChecked());
    }
    const bool useProtoTemplate = JSCLASS_RESERVED_SLOTS(aProtoClass) == 0 &&
                                  !aProtoClass->hasTrace() &&
                                  !aProtoClass->hasFinalize();
    owned->isProtoTemplate = useProtoTemplate;
    v8::Local<v8::ObjectTemplate> tpl =
        useProtoTemplate ? ft->PrototypeTemplate() : ft->InstanceTemplate();
    auto v8DataAttrs = [](unsigned aAttrs) -> v8::PropertyAttribute {
      int out = v8::None;
      if (aAttrs & JSPROP_READONLY) {
        out |= v8::ReadOnly;
      }
      if (!(aAttrs & JSPROP_ENUMERATE)) {
        out |= v8::DontEnum;
      }
      if (aAttrs & JSPROP_PERMANENT) {
        out |= v8::DontDelete;
      }
      return static_cast<v8::PropertyAttribute>(out);
    };
    auto v8AccessorAttrs = [](unsigned aAttrs) -> v8::PropertyAttribute {
      int out = v8::None;
      if (!(aAttrs & JSPROP_ENUMERATE)) {
        out |= v8::DontEnum;
      }
      if (aAttrs & JSPROP_PERMANENT) {
        out |= v8::DontDelete;
      }
      return static_cast<v8::PropertyAttribute>(out);
    };
    auto getOrCreateTemplate = [&](JSNative aNative, const JSJitInfo* aInfo,
                                   unsigned aNargs, JS::HandleId aId,
                                   unsigned aKind,
                                   const char* aPrefix) -> NativeTemplate* {
      if (NativeTemplate* found =
              FindNativeTemplate(aCx, aNative, aInfo, aNargs, aId, aKind)) {
        return found;
      }
      if (!aId.isString() || !StringCell::from(aId.toString())->tail.pinned) {
        return nullptr;
      }
      JS::Rooted<JSString*> fnName(aCx);
      if (aPrefix && *aPrefix) {
        fnName = objects::IdToFunctionName(aCx, aId, aPrefix);
      } else {
        fnName = aId.toString();
      }
      if (!fnName) {
        return nullptr;
      }
      return CreateNativeTemplate(aCx, aNative, aInfo, aNargs, aId, aKind,
                                  fnName);
    };

    auto isBitEnabled = [&](uint32_t aBit) -> bool {
      return (enabledMask[aBit >> 6] & (1ull << (aBit & 63))) != 0;
    };
    uint32_t curBit = 0;
    JS::Rooted<jsid> id(aCx);
    if (aProperties->HasMethods()) {
      for (const auto* props = aProperties->Methods(); props->specs;
           ++props, ++curBit) {
        if (!isBitEnabled(curBit)) {
          continue;
        }
        for (const JSFunctionSpec* fs = props->specs; fs->name; ++fs) {
          if (fs->selfHostedName || (fs->flags & JSFUN_CONSTRUCTOR) ||
              !fs->call.op || fs->name.isSymbol()) {
            owned->extraFuncs.push_back(fs);
            continue;
          }
          if (!JS::PropertySpecNameToPermanentId(aCx, fs->name, id.address())) {
            return nullptr;
          }
          NativeTemplate* mt = getOrCreateTemplate(
              fs->call.op, fs->call.info, fs->nargs, id, 0u, nullptr);
          if (!mt) {
            owned->extraFuncs.push_back(fs);
            continue;
          }
          tpl->Set(ToV8(aCx, id.toString()), mt->tpl.Get(isolate),
                   v8DataAttrs(fs->flags & ~JSFUN_FLAGS_MASK));
        }
      }
    }
    if (aProperties->HasAttributes()) {
      for (const auto* props = aProperties->Attributes(); props->specs;
           ++props, ++curBit) {
        if (!isBitEnabled(curBit)) {
          continue;
        }
        for (const JSPropertySpec* ps = props->specs; ps->name; ++ps) {
          if (!ps->isAccessor() || ps->isSelfHosted() || ps->name.isSymbol()) {
            owned->extraProps.push_back(ps);
            continue;
          }
          if (!JS::PropertySpecNameToPermanentId(aCx, ps->name, id.address())) {
            return nullptr;
          }
          const JSNativeWrapper& getW = ps->u.accessors.getter.native;
          const JSNativeWrapper& setW = ps->u.accessors.setter.native;
          NativeTemplate* gt =
              getW.op ? getOrCreateTemplate(getW.op, getW.info, 0, id, 1u,
                                            "get ")
                      : nullptr;
          NativeTemplate* st =
              setW.op ? getOrCreateTemplate(setW.op, setW.info, 1, id, 2u,
                                            "set ")
                      : nullptr;
          if ((!getW.op && !setW.op) || (getW.op && !gt) || (setW.op && !st)) {
            owned->extraProps.push_back(ps);
            continue;
          }
          tpl->SetAccessorProperty(
              ToV8(aCx, id.toString()),
              gt ? gt->tpl.Get(isolate) : v8::Local<v8::FunctionTemplate>(),
              st ? st->tpl.Get(isolate) : v8::Local<v8::FunctionTemplate>(),
              v8AccessorAttrs(ps->attributes()));
        }
      }
    }
    if (aProperties->HasConstants()) {
      for (const auto* props = aProperties->Constants(); props->specs;
           ++props, ++curBit) {
        if (!isBitEnabled(curBit)) {
          continue;
        }
        for (const mozilla::dom::ConstantSpec* cs = props->specs; cs->name;
             ++cs) {
          v8::Local<v8::String> cname =
              v8::String::NewFromUtf8(isolate, cs->name,
                                      v8::NewStringType::kInternalized)
                  .ToLocalChecked();
          v8::Local<v8::Value> cval = ToV8(aCx, cs->value);
          tpl->Set(cname, cval,
                   static_cast<v8::PropertyAttribute>(v8::ReadOnly |
                                                      v8::DontDelete));
        }
      }
    }
    if (aName) {
      tpl->Set(v8::Symbol::GetToStringTag(isolate), ToV8(aCx, aName.get()),
               static_cast<v8::PropertyAttribute>(v8::ReadOnly | v8::DontEnum));
    }
    owned->ft.Reset(isolate, ft);
    entry = owned.get();
    state.protoTemplates.emplace(key, std::move(owned));
  }

  JS::Rooted<JSObject*> protoObj(aCx);
  {
    AutoV8 v8(aCx);
    v8::Local<v8::Context> ctx = v8.context();
    v8::TryCatch tryCatch(isolate);
    v8::Local<v8::Object> obj;
    if (entry->isProtoTemplate) {
      v8::Local<v8::Function> dummyCtor;
      if (!entry->ft.Get(isolate)->GetFunction(ctx).ToLocal(&dummyCtor)) {
        v8.Check(tryCatch);
        return nullptr;
      }
      v8::Local<v8::Value> protoVal;
      if (!dummyCtor
               ->Get(ctx, v8::String::NewFromUtf8Literal(isolate, "prototype"))
               .ToLocal(&protoVal) ||
          !protoVal->IsObject()) {
        v8.Check(tryCatch);
        return nullptr;
      }
      obj = protoVal.As<v8::Object>();
      (void)obj->Delete(
          ctx, v8::String::NewFromUtf8Literal(isolate, "constructor"));
    } else {
      if (!entry->ft.Get(isolate)
               ->InstanceTemplate()
               ->NewInstance(ctx)
               .ToLocal(&obj)) {
        v8.Check(tryCatch);
        return nullptr;
      }
    }
    v8::Local<v8::Value> parent =
        aParentProto ? ToV8(aCx, aParentProto.get()).As<v8::Value>()
                     : v8::Null(isolate).As<v8::Value>();
    if (obj->GetPrototype() != parent &&
        obj->SetPrototype(ctx, parent).IsNothing()) {
      v8.Check(tryCatch);
      return nullptr;
    }
    v8::vge::MarkAsPrototype(obj);
    Shape* shape = ShapeFor(aProtoClass, aCx->realm());
    protoObj =
        NewObjectCell(aCx, shape, obj, !entry->isProtoTemplate)->asObject();
  }

  if (!entry->extraFuncs.empty()) {
    for (const JSFunctionSpec* fs : entry->extraFuncs) {
      JSFunctionSpec pair[2] = {*fs, JS_FS_END};
      if (!JS_DefineFunctions(aCx, protoObj, pair)) {
        return nullptr;
      }
    }
  }
  if (!entry->extraProps.empty()) {
    for (const JSPropertySpec* ps : entry->extraProps) {
      JSPropertySpec pair[2] = {*ps, JS_PS_END};
      if (!JS_DefineProperties(aCx, protoObj, pair)) {
        return nullptr;
      }
    }
  }
  if (!entry->extraConsts.empty()) {
    for (const void* rawCs : entry->extraConsts) {
      const auto* cs = static_cast<const mozilla::dom::ConstantSpec*>(rawCs);
      JS::Rooted<JS::Value> val(aCx, cs->value);
      if (!JS_DefineProperty(aCx, protoObj, cs->name, val,
                             JSPROP_ENUMERATE | JSPROP_READONLY |
                                 JSPROP_PERMANENT)) {
        return nullptr;
      }
    }
  }
  return protoObj;
}

const char* StandardClassName(JSProtoKey aKey) {
  if (aKey <= JSProto_Null || aKey >= JSProto_LIMIT) {
    return nullptr;
  }
  return kStandardNames[aKey];
}

}

using namespace vge::jsapi;

JS_PUBLIC_DATA const JSClass* const js::FunctionClassPtr = &FunctionClass;
JS_PUBLIC_DATA const JSClass* const js::FunctionExtendedClassPtr =
    &FunctionExtendedClass;
JS_PUBLIC_DATA const JSClass* const js::ObjectClassPtr = &PlainObjectClass;

const JSClass* const JS::DataView::FixedLengthClassPtr = &DataViewClasses[0];
const JSClass* const JS::DataView::ResizableClassPtr = &DataViewClasses[1];
const JSClass* const JS::DataView::ImmutableClassPtr = &DataViewClasses[2];

JS_PUBLIC_API const JSClass* js::ProtoKeyToClass(JSProtoKey aKey) {
  switch (aKey) {
    case JSProto_Object:
      return &PlainObjectClass;
    case JSProto_Function:
      return &FunctionClass;
    case JSProto_Array:
      return &ArrayClass;
    case JSProto_ArrayBuffer:
      return &buffers::ArrayBufferClasses[0];
    case JSProto_SharedArrayBuffer:
      return &buffers::ArrayBufferClasses[3];
    case JSProto_DataView:
      return &DataViewClasses[0];
    case JSProto_SavedFrame:
      return &SavedFrameClass;
    case JSProto_Int8Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Int8];
    case JSProto_Uint8Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Uint8];
    case JSProto_Int16Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Int16];
    case JSProto_Uint16Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Uint16];
    case JSProto_Int32Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Int32];
    case JSProto_Uint32Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Uint32];
    case JSProto_Float32Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Float32];
    case JSProto_Float64Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Float64];
    case JSProto_Uint8ClampedArray:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Uint8Clamped];
    case JSProto_BigInt64Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::BigInt64];
    case JSProto_BigUint64Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::BigUint64];
    case JSProto_Float16Array:
      return &buffers::TypedArrayFixedClasses[JS::Scalar::Float16];
    default:
      break;
  }
  if (aKey <= JSProto_Null || aKey >= JSProto_LIMIT ||
      !kStandardClasses[aKey].name) {
    return nullptr;
  }
  return &kStandardClasses[aKey];
}

JSObject* JS_NewPlainObject(JSContext* aCx) {
  AutoV8 v8(aCx);
  return ObjectFromV8(aCx, v8::Object::New(aCx->isolate));
}

JSObject* JS_NewObject(JSContext* aCx, const JSClass* aClass) {
  if (!aClass) {
    return JS_NewPlainObject(aCx);
  }
  JSProtoKey key = JSCLASS_CACHED_PROTO_KEY(aClass);
  if (key == JSProto_Null) {
    key = JSProto_Object;
  }
  JS::RootedObject proto(aCx);
  if (!JS_GetClassPrototype(aCx, key, &proto)) {
    return nullptr;
  }
  return NewClassObject(aCx, aClass, proto);
}

JSObject* JS_NewObjectWithGivenProto(JSContext* aCx, const JSClass* aClass,
                                     JS::HandleObject aProto) {
  if (!aClass) {
    return NewPlainObjectWithProto(aCx, aProto);
  }
  JSObject* object = NewClassObject(aCx, aClass, aProto);
  if (object && (aClass->flags & JSCLASS_IS_DOMIFACEANDPROTOJSCLASS) &&
      mozilla::dom::IsInterfacePrototype(
          mozilla::dom::DOMIfaceAndProtoJSClass::FromJSClass(aClass)->mType)) {
    AutoV8 v8(aCx);
    v8::vge::MarkAsPrototype(ToV8(aCx, object));
  }
  return object;
}

JSObject* JS_NewObjectWithGivenProtoAndUseAllocSite(JSContext* aCx,
                                                    const JSClass* aClass,
                                                    JS::HandleObject aProto) {
  return JS_NewObjectWithGivenProto(aCx, aClass, aProto);
}

JSObject* JS_NewObjectWithoutMetadata(JSContext* aCx, const JSClass* aClass,
                                      JS::Handle<JSObject*> aProto) {
  return JS_NewObjectWithGivenProto(aCx, aClass, aProto);
}

void JS_SetReservedSlot(JSObject* aObj, uint32_t aIndex,
                        const JS::Value& aValue) {
  *SlotAddress(aObj, aIndex) = aValue;
  SlotWriteBarrier(CurrentContext(), aValue);
}

void JS_SetAllNonReservedSlotsToUndefined(JS::HandleObject aObj) {
  ObjectCell* cell = ObjectCell::from(aObj);
  if (cell->shape->isProxy) {
    return;
  }
  uint32_t reserved = JSCLASS_RESERVED_SLOTS(cell->shape->base.clasp);
  for (uint32_t i = reserved; i < cell->shape->fixedSlots; i++) {
    cell->fixedSlots()[i] = JS::UndefinedValue();
  }
  JSContext* cx = CurrentContext();
  JSAutoRealm realm(cx, aObj);
  AutoV8 v8(cx);
  v8::Isolate* isolate = cx->isolate;
  v8::Local<v8::Context> ctx = v8.context();
  v8::TryCatch tryCatch(isolate);
  v8::Local<v8::Object> object = ScriptTarget(cx, aObj);
  v8::Local<v8::Array> names;
  if (!object
           ->GetPropertyNames(ctx, v8::KeyCollectionMode::kOwnOnly,
                              v8::ALL_PROPERTIES,
                              v8::IndexFilter::kIncludeIndices,
                              v8::KeyConversionMode::kConvertToString)
           .ToLocal(&names)) {
    return;
  }
  v8::Local<v8::Value> undefined = v8::Undefined(isolate);
  v8::Local<v8::String> valueKey =
      v8::String::NewFromUtf8Literal(isolate, "value");
  for (uint32_t i = 0; i < names->Length(); i++) {
    v8::Local<v8::Value> key;
    if (!names->Get(ctx, i).ToLocal(&key) || !key->IsName()) {
      continue;
    }
    v8::Local<v8::Name> name = key.As<v8::Name>();
    if (!object->HasRealNamedProperty(ctx, name).FromMaybe(false)) {
      continue;
    }
    v8::Local<v8::Value> descriptor;
    if (!object->GetOwnPropertyDescriptor(ctx, name).ToLocal(&descriptor) ||
        !descriptor->IsObject()) {
      continue;
    }
    if (!descriptor.As<v8::Object>()
             ->HasOwnProperty(ctx, valueKey)
             .FromMaybe(false)) {
      continue;
    }
    v8::Maybe<v8::PropertyAttribute> attrs =
        object->GetRealNamedPropertyAttributes(ctx, name);
    object
        ->DefineOwnProperty(ctx, name, undefined,
                            attrs.FromMaybe(v8::PropertyAttribute::None))
        .FromMaybe(false);
  }
}

bool JS::ObjectOpResult::failReadOnly() { return fail(JSMSG_READ_ONLY); }
bool JS::ObjectOpResult::failCantDelete() { return fail(JSMSG_CANT_DELETE); }
bool JS::ObjectOpResult::failCantDefineWindowElement() {
  return fail(JSMSG_CANT_DEFINE_WINDOW_ELEMENT);
}
bool JS::ObjectOpResult::failCantDeleteWindowElement() {
  return fail(JSMSG_CANT_DELETE_WINDOW_ELEMENT);
}
bool JS::ObjectOpResult::failCantDefineWindowNamedProperty() {
  return fail(JSMSG_CANT_DEFINE_WINDOW_NAMED_PROPERTY);
}
bool JS::ObjectOpResult::failCantDeleteWindowNamedProperty() {
  return fail(JSMSG_CANT_DELETE_WINDOW_NAMED_PROPERTY);
}
bool JS::ObjectOpResult::failCantPreventExtensions() {
  return fail(JSMSG_CANT_PREVENT_EXTENSIONS);
}
bool JS::ObjectOpResult::failCantSetProto() {
  return fail(JSMSG_CANT_SET_PROTO);
}
bool JS::ObjectOpResult::failNoNamedSetter() {
  return fail(JSMSG_NO_NAMED_SETTER);
}
bool JS::ObjectOpResult::failNoIndexedSetter() {
  return fail(JSMSG_NO_INDEXED_SETTER);
}
bool JS::ObjectOpResult::failNotDataDescriptor() {
  return fail(JSMSG_NOT_DATA_DESCRIPTOR);
}
bool JS::ObjectOpResult::failInvalidDescriptor() {
  return fail(JSMSG_INVALID_DESCRIPTOR);
}
bool JS::ObjectOpResult::failBadArrayLength() {
  return fail(JSMSG_BAD_ARRAY_LENGTH);
}
bool JS::ObjectOpResult::failBadIndex() { return fail(JSMSG_BAD_INDEX); }

bool JS::ObjectOpResult::reportError(JSContext* aCx, JS::HandleObject aObj) {
  JS_ReportErrorNumberASCII(aCx, js::GetErrorMessage, nullptr,
                            unsigned(code_));
  return false;
}

void JS::PropertyDescriptor::trace(JSTracer* aTrc) {
  if (getter_) {
    JS::TraceRoot(aTrc, &getter_, "Descriptor::getter");
  }
  if (setter_) {
    JS::TraceRoot(aTrc, &setter_, "Descriptor::setter");
  }
  JS::TraceRoot(aTrc, &value_, "Descriptor::value");
}

bool JSPropertySpec::getValue(JSContext* aCx,
                              JS::MutableHandleValue aVp) const {
  switch (u.value.type) {
    case ValueWrapper::Type::String: {
      JSString* atom = JS_AtomizeString(aCx, u.value.string);
      if (!atom) {
        return false;
      }
      aVp.setString(atom);
      return true;
    }
    case ValueWrapper::Type::Int32:
      aVp.setInt32(u.value.int32);
      return true;
    case ValueWrapper::Type::Double:
      aVp.setDouble(u.value.double_);
      return true;
  }
  return false;
}

bool js::ElementAdder::append(JSContext* aCx, JS::HandleValue aValue) {
  if (resObj_) {
    if (!JS_DefineElement(aCx, resObj_, index_, aValue, JSPROP_ENUMERATE)) {
      return false;
    }
  } else {
    vp_[index_] = aValue;
  }
  index_++;
  return true;
}

void js::ElementAdder::appendHole() {
  if (!resObj_) {
    vp_[index_].setMagic(JS_ELEMENTS_HOLE);
  }
  index_++;
}

JSProtoKey JS::IdentifyStandardInstance(JSObject* aObj) {
  bool isPrototype = false;
  JSProtoKey key = StandardKeyOf(CurrentContext(), aObj, &isPrototype);
  return key != JSProto_Null && !isPrototype ? key : JSProto_Null;
}

JSProtoKey JS::IdentifyStandardPrototype(JSObject* aObj) {
  bool isPrototype = false;
  JSProtoKey key = StandardKeyOf(CurrentContext(), aObj, &isPrototype);
  return key != JSProto_Null && isPrototype ? key : JSProto_Null;
}

JSProtoKey JS::IdentifyStandardInstanceOrPrototype(JSObject* aObj) {
  bool isPrototype = false;
  return StandardKeyOf(CurrentContext(), aObj, &isPrototype);
}

JSProtoKey JS::IdentifyStandardConstructor(JSObject* aObj) {
  JSContext* cx = CurrentContext();
  JS::Realm* realm = RealmOfCell(aObj);
  if (!realm || !JS::GetClass(aObj)->isJSFunction()) {
    return JSProto_Null;
  }
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> object = ToV8(cx, aObj);
  RealmExtra& extra = RealmData(realm);
  for (size_t k = 1; k < JSProto_LIMIT; k++) {
    if (!extra.ctors[k].IsEmpty() && extra.ctors[k].Get(cx->isolate) == object &&
        object->IsFunction()) {
      return JSProtoKey(k);
    }
  }
  return JSProto_Null;
}

bool js::ShouldIgnorePropertyDefinition(JSContext* aCx, JSProtoKey aKey,
                                        jsid aId) {
  if (aCx->realm() && !aCx->realm()->creationOptions.getToSourceEnabled() &&
      (IdIsName(aId, "toSource") || IdIsName(aId, "uneval"))) {
    return true;
  }
  if (aKey == JSProto_FinalizationRegistry &&
      !JS::Prefs::experimental_weakrefs_expose_cleanupSome() &&
      IdIsName(aId, "cleanupSome")) {
    return true;
  }
  if (aKey == JSProto_Function) {
    if (!JS::Prefs::experimental_error_iserror() && IdIsName(aId, "isError")) {
      return true;
    }
    if (!JS::Prefs::experimental_iterator_sequencing() &&
        IdIsName(aId, "concat")) {
      return true;
    }
    if (!JS::Prefs::experimental_joint_iteration() &&
        (IdIsName(aId, "zip") || IdIsName(aId, "zipKeyed"))) {
      return true;
    }
    if (!JS::Prefs::experimental_promise_allkeyed() &&
        (IdIsName(aId, "allKeyed") || IdIsName(aId, "allSettledKeyed"))) {
      return true;
    }
  }
#ifdef JS_HAS_INTL_API
  if (aKey == JSProto_Locale && !JS::Prefs::experimental_intl_locale_info()) {
    if (IdIsName(aId, "firstDayOfWeek") || IdIsName(aId, "getTextInfo") ||
        IdIsName(aId, "getNumberingSystems") ||
        IdIsName(aId, "getCollations") || IdIsName(aId, "getCalendars") ||
        IdIsName(aId, "getHourCycles") || IdIsName(aId, "getWeekInfo") ||
        IdIsName(aId, "getTimeZones")) {
      return true;
    }
  }
#endif
#ifdef NIGHTLY_BUILD
  if (aKey == JSProto_Function && !JS::Prefs::experimental_iterator_range() &&
      IdIsName(aId, "range")) {
    return true;
  }
  if (aKey == JSProto_ArrayBuffer &&
      !JS::Prefs::experimental_arraybuffer_immutable()) {
    if (IdIsName(aId, "immutable") || IdIsName(aId, "sliceToImmutable") ||
        IdIsName(aId, "transferToImmutable")) {
      return true;
    }
  }
#endif
  if (aKey == JSProto_Iterator) {
    if (!JS::Prefs::experimental_iterator_chunking() &&
        (IdIsName(aId, "chunks") || IdIsName(aId, "windows"))) {
      return true;
    }
    if (!JS::Prefs::experimental_iterator_includes() &&
        IdIsName(aId, "includes")) {
      return true;
    }
    if (!JS::Prefs::experimental_iterator_join() && IdIsName(aId, "join")) {
      return true;
    }
  }
  if (aKey == JSProto_Function &&
      !JS::Prefs::experimental_error_capture_stack_trace() &&
      IdIsName(aId, "captureStackTrace")) {
    return true;
  }
  if (aKey == JSProto_Function &&
      !JS::Prefs::experimental_error_stack_trace_limit() &&
      IdIsName(aId, "stackTraceLimit")) {
    return true;
  }
  if (aKey == JSProto_Atomics && !JS::Prefs::experimental_atomics_pause() &&
      IdIsName(aId, "pause")) {
    return true;
  }
  if (aKey == JSProto_Atomics && !JS::Prefs::atomics_wait_async() &&
      IdIsName(aId, "waitAsync")) {
    return true;
  }
  return false;
}

