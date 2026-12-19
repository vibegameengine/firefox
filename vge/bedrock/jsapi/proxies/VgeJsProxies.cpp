#include "VgeJsProxyInternal.h"
#include "v8-vge.h"

#include <vector>

#include "js/Object.h"
#include "js/PropertyDescriptor.h"
#include "js/TracingAPI.h"
#include "js/Wrapper.h"
#include "mozilla/dom/DOMJSClass.h"
#include "mozilla/dom/JSSlots.h"
#include "mozilla/dom/MaybeCrossOriginObject.h"
#include "mozilla/dom/ObservableArrayProxyHandler.h"
#include "mozilla/dom/PrototypeList.h"
#include "vm/PropertyResult.h"

namespace vge::jsapi::proxy {

const void* DOMProxyFamily();

RuntimeState& State() {
  static thread_local RuntimeState* sState = nullptr;
  JSRuntime* rt = Runtime();
  if (!sState || sState->runtime != rt) {
    sState = new RuntimeState();
    sState->runtime = rt;
  }
  return *sState;
}

bool IsLazyProto(JSObject* aProxy) {
  RuntimeState& st = State();
  auto it = st.proxies.find(ObjectCell::from(aProxy));
  return it != st.proxies.end() && it->second.lazyProto;
}

namespace {

struct Policy {
  bool allowed;
  bool rv;
};

Policy EnterPolicy(JSContext* aCx, const js::BaseProxyHandler* aHandler,
                   JS::HandleObject aProxy, JS::HandleId aId,
                   js::BaseProxyHandler::Action aAct, bool aMayThrow) {
  Policy policy{true, false};
  if (!aHandler->hasSecurityPolicy()) {
    return policy;
  }
  bool rv = false;
  policy.allowed = aHandler->enter(aCx, aProxy, aId, aAct, aMayThrow, &rv);
  policy.rv = rv;
  if (!policy.allowed && !rv && aMayThrow && !aCx->exceptionPending) {
    if (aId.isVoid()) {
      js::ReportAccessDenied(aCx);
    } else {
      std::string name = IdToUTF8(aCx, aId);
      ReportErrorNumber(aCx, JSMSG_PROPERTY_ACCESS_DENIED, {name.c_str()});
    }
  }
  return policy;
}

const js::BaseProxyHandler* HandlerOf(JSObject* aProxy) {
  return js::GetProxyHandler(aProxy);
}

JS::Value WindowProxyIfWindow(const JS::Value& aValue, JSObject* aProxy) {
  if (aValue.isObject() && aValue != JS::ObjectValue(*aProxy)) {
    return JS::ObjectValue(*js::ToWindowProxyIfWindow(&aValue.toObject()));
  }
  return aValue;
}

bool IsIndexId(jsid aId, uint32_t* aIndex) {
  if (aId.isInt()) {
    *aIndex = uint32_t(aId.toInt());
    return true;
  }
  if (!aId.isString()) {
    return false;
  }
  StringCell* str = StringCell::from(aId.toString());
  uint32_t length = str->length();
  if (length == 0 || length > 10) {
    return false;
  }
  uint64_t value = 0;
  for (uint32_t i = 0; i < length; i++) {
    char16_t c = str->latin1()
                     ? char16_t(static_cast<const uint8_t*>(str->chars)[i])
                     : static_cast<const char16_t*>(str->chars)[i];
    if (c < '0' || c > '9' || (i == 0 && c == '0' && length > 1)) {
      return false;
    }
    value = value * 10 + uint64_t(c - '0');
  }
  if (value > 4294967294ULL) {
    return false;
  }
  *aIndex = uint32_t(value);
  return true;
}

bool IndexToId(JSContext* aCx, uint32_t aIndex, JS::MutableHandleId aId) {
  if (aIndex <= uint32_t(JS::PropertyKey::IntMax)) {
    aId.set(JS::PropertyKey::Int(int32_t(aIndex)));
    return true;
  }
  return IdFromV8(aCx, v8::Integer::NewFromUnsigned(aCx->isolate, aIndex), aId);
}

const mozilla::dom::DOMProxyNativeHooks* NativeHooksOf(
    v8::Isolate* aIsolate, v8::Local<v8::Object> aHolder, void** aNative,
    JS::Realm** aRealm = nullptr, JSObject** aExpando = nullptr,
    const JSClass** aClasp = nullptr) {
  if (!aHolder->IsApiWrapper()) {
    return nullptr;
  }
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(aIsolate, aHolder);
  ObjectCell* cell = anchor ? anchor->Cell() : nullptr;
  if (!cell) {
    return nullptr;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!(clasp->flags & JSCLASS_IS_DOMJSCLASS)) {
    return nullptr;
  }
  const JS::Value& slot =
      cell->shape->isProxy
          ? cell->proxyData()->values()->reservedSlots[DOM_OBJECT_SLOT]
          : cell->slots()[DOM_OBJECT_SLOT];
  if (slot.isUndefined()) {
    return nullptr;
  }
  *aNative = slot.toPrivate();
  if (aRealm) {
    *aRealm = cell->shape->base.realm;
  }
  if (aClasp) {
    *aClasp = clasp;
  }
  if (aExpando) {
    JSObject* expObj = nullptr;
    if (cell->shape->isProxy) {
      const JS::Value& priv = cell->proxyData()->values()->privateSlot;
      if (priv.isObject()) {
        expObj = &priv.toObject();
      } else if (priv.isDouble()) {
        const JS::Value& exp =
            static_cast<JS::ExpandoAndGeneration*>(priv.toPrivate())->expando;
        if (exp.isObject()) {
          expObj = &exp.toObject();
        }
      }
    }
    *aExpando = expObj;
  }
  return mozilla::dom::DOMJSClass::FromJSClass(clasp)->mProxyNativeHooks;
}

v8::Local<v8::Function> ReflectGetFunction(JSContext* aCx, JS::Realm* aRealm,
                                           v8::Local<v8::Context> aCtx) {
  if (!aRealm) {
    return {};
  }
  v8::Isolate* isolate = aCx->isolate;
  if (!aRealm->reflectGet.IsEmpty()) {
    return aRealm->reflectGet.Get(isolate);
  }
  v8::Local<v8::Value> reflectVal;
  if (!aCtx->Global()
           ->Get(aCtx, v8::String::NewFromUtf8Literal(isolate, "Reflect"))
           .ToLocal(&reflectVal) ||
      !reflectVal->IsObject()) {
    return {};
  }
  v8::Local<v8::Value> getVal;
  if (!reflectVal.As<v8::Object>()
           ->Get(aCtx, v8::String::NewFromUtf8Literal(isolate, "get"))
           .ToLocal(&getVal) ||
      !getVal->IsFunction()) {
    return {};
  }
  v8::Local<v8::Function> fn = getVal.As<v8::Function>();
  aRealm->reflectGet.Reset(isolate, fn);
  return fn;
}

class InterceptorScope {
 public:
  InterceptorScope(JSContext* aCx, v8::Local<v8::Object> aHolder)
      : proxy(aCx, ObjectFromV8(aCx, aHolder)), mRealm(aCx, proxy.get()) {}

  JS::RootedObject proxy;

 private:
  AutoEnterRealmOf mRealm;
};

v8::Intercepted GetCommon(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
               const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JS::RootedValue receiver(aCx);
  JS::RootedValue vp(aCx);
  if (!ValueFromV8(aCx, aInfo.Holder(), &receiver) ||
      !ProxyGet(aCx, aProxy, receiver, aId, &vp)) {
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (vp.isUndefined()) {
    bool found = false;
    if (!ProxyHas(aCx, aProxy, aId, &found)) {
      ThrowPendingToV8(aCx);
      return v8::Intercepted::kYes;
    }
    if (!found) {
      return v8::Intercepted::kNo;
    }
  }
  aInfo.GetReturnValue().Set(ToV8(aCx, vp.get()));
  return v8::Intercepted::kYes;
}

v8::Intercepted SetCommon(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
               v8::Local<v8::Value> aValue,
               const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JS::RootedValue value(aCx);
  JS::RootedValue receiver(aCx);
  JS::ObjectOpResult result;
  if (!ValueFromV8(aCx, aValue, &value) ||
      !ValueFromV8(aCx, aInfo.Holder(), &receiver) ||
      !ProxySet(aCx, aProxy, aId, value, receiver, result)) {
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (!result.ok() && aInfo.ShouldThrowOnError()) {
    ReportOpFailure(aCx, aProxy, aId, result);
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (!result.ok()) {
    aInfo.GetReturnValue().Set(false);
  }
  return v8::Intercepted::kYes;
}

v8::Intercepted QueryCommon(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
                 const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(aCx);
  if (!ProxyGetOwnPropertyDescriptor(aCx, aProxy, aId, &desc)) {
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (desc.isNothing()) {
    return v8::Intercepted::kNo;
  }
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

v8::Intercepted DeleteCommon(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
                  const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JS::ObjectOpResult result;
  if (!ProxyDelete(aCx, aProxy, aId, result)) {
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (!result.ok() && aInfo.ShouldThrowOnError()) {
    ReportOpFailure(aCx, aProxy, aId, result);
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  aInfo.GetReturnValue().Set(result.ok());
  return v8::Intercepted::kYes;
}

void EnumerateCommon(JSContext* aCx, JS::HandleObject aProxy, bool aIndexed,
                     const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JS::RootedIdVector keys(aCx);
  if (!ProxyOwnPropertyKeys(aCx, aProxy, &keys)) {
    ThrowPendingToV8(aCx);
    return;
  }
  v8::Isolate* isolate = aCx->isolate;
  std::vector<v8::Local<v8::Value>> out;
  out.reserve(keys.length());
  for (size_t i = 0; i < keys.length(); i++) {
    uint32_t index = 0;
    bool isIndex = IsIndexId(keys[i], &index);
    if (aIndexed && isIndex) {
      out.push_back(v8::Integer::NewFromUnsigned(isolate, index));
    } else if (!aIndexed && !isIndex) {
      out.push_back(ToV8(aCx, keys[i].get()));
    }
  }
  aInfo.GetReturnValue().Set(v8::Array::New(isolate, out.data(), out.size()));
}

v8::Intercepted DefineCommon(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
                  const v8::PropertyDescriptor& aDesc,
                  const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JS::Rooted<JS::PropertyDescriptor> desc(aCx, JS::PropertyDescriptor::Empty());
  if (aDesc.has_value()) {
    JS::RootedValue value(aCx);
    if (!ValueFromV8(aCx, aDesc.value(), &value)) {
      ThrowPendingToV8(aCx);
      return v8::Intercepted::kYes;
    }
    desc.setValue(value);
  }
  if (aDesc.has_writable()) {
    desc.setWritable(aDesc.writable());
  }
  if (aDesc.has_get()) {
    v8::Local<v8::Value> getter = aDesc.get();
    desc.setGetter(getter->IsObject()
                       ? ObjectFromV8(aCx, getter.As<v8::Object>())
                       : nullptr);
  }
  if (aDesc.has_set()) {
    v8::Local<v8::Value> setter = aDesc.set();
    desc.setSetter(setter->IsObject()
                       ? ObjectFromV8(aCx, setter.As<v8::Object>())
                       : nullptr);
  }
  if (aDesc.has_enumerable()) {
    desc.setEnumerable(aDesc.enumerable());
  }
  if (aDesc.has_configurable()) {
    desc.setConfigurable(aDesc.configurable());
  }
  JS::ObjectOpResult result;
  if (!ProxyDefineProperty(aCx, aProxy, aId, desc, result)) {
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (!result.ok() && aInfo.ShouldThrowOnError()) {
    ReportOpFailure(aCx, aProxy, aId, result);
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (!result.ok()) {
    aInfo.GetReturnValue().Set(false);
  }
  return v8::Intercepted::kYes;
}

v8::Intercepted DescriptorCommon(JSContext* aCx, JS::HandleObject aProxy,
                      JS::HandleId aId,
                      const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(aCx);
  if (!ProxyGetOwnPropertyDescriptor(aCx, aProxy, aId, &desc)) {
    ThrowPendingToV8(aCx);
    return v8::Intercepted::kYes;
  }
  if (desc.isNothing()) {
    return v8::Intercepted::kNo;
  }
  JS::Rooted<JS::PropertyDescriptor> complete(aCx, *desc);
  aInfo.GetReturnValue().Set(DescriptorToV8(aCx, complete));
  return v8::Intercepted::kYes;
}

v8::Intercepted NamedGetter(v8::Local<v8::Name> aName,
                 const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  void* native = nullptr;
  JS::Realm* proxyRealm = nullptr;
  JSObject* expandoObj = nullptr;
  const mozilla::dom::DOMProxyNativeHooks* hooks =
      NativeHooksOf(aInfo.GetIsolate(), aInfo.Holder(), &native, &proxyRealm,
                    &expandoObj);
  if (hooks) {
    bool miss = aName->IsSymbol() || !hooks->hasNamedGetter;
    if (!miss && hooks->namedGet) {
      DirectRealmScope realm(cx, proxyRealm);
      DirectNamedProperty property{aName, aInfo.Holder()};
      v8::Local<v8::Value> out;
      int found = hooks->namedGet(cx, native, &property, &out);
      if (found > 0) {
        aInfo.GetReturnValue().Set(out);
        return v8::Intercepted::kYes;
      }
      if (found == -1) {
        return v8::Intercepted::kYes;
      }
      miss = found == 0;
    }
    if (miss) {
      if (!expandoObj) {
        return v8::Intercepted::kNo;
      }
      v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
      v8::Local<v8::Object> expando = OwnV8(cx, expandoObj);
      if (expando.IsEmpty()) {
        return v8::Intercepted::kNo;
      }
      v8::Local<v8::Value> expVal;
      v8::vge::DataLookup lookup =
          v8::vge::LookupDataProperty(ctx, expando, aName, &expVal);
      if (lookup == v8::vge::DataLookup::kAbsent) {
        return v8::Intercepted::kNo;
      }
      if (lookup == v8::vge::DataLookup::kOwnData) {
        aInfo.GetReturnValue().Set(expVal);
        return v8::Intercepted::kYes;
      }
      bool hasOwn = false;
      if (expando->HasRealNamedProperty(ctx, aName).To(&hasOwn)) {
        if (!hasOwn) {
          return v8::Intercepted::kNo;
        }
        v8::Local<v8::Function> reflectGet =
            ReflectGetFunction(cx, RealmOfV8Context(cx, ctx), ctx);
        if (!reflectGet.IsEmpty()) {
          v8::Local<v8::Value> argv[3] = {expando, aName, aInfo.Holder()};
          v8::Local<v8::Value> val;
          if (reflectGet
                  ->Call(ctx, v8::Undefined(aInfo.GetIsolate()), 3, argv)
                  .ToLocal(&val)) {
            aInfo.GetReturnValue().Set(val);
          }
          return v8::Intercepted::kYes;
        }
      }
    }
  }
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IdFromV8(cx, aName, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  const void* family = DOMProxyFamily();
  if (family && HandlerOf(scope.proxy)->family() == family) {
    JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(cx);
    if (!ProxyGetOwnPropertyDescriptor(cx, scope.proxy, id, &desc)) {
      ThrowPendingToV8(cx);
      return v8::Intercepted::kYes;
    }
    if (desc.isNothing()) {
      return v8::Intercepted::kNo;
    }
    if (desc->isDataDescriptor()) {
      aInfo.GetReturnValue().Set(ToV8(cx, desc->value()));
      return v8::Intercepted::kYes;
    }
  }
  return GetCommon(cx, scope.proxy, id, aInfo);
}

v8::Intercepted NamedSetter(v8::Local<v8::Name> aName, v8::Local<v8::Value> aValue,
                 const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  void* native = nullptr;
  const mozilla::dom::DOMProxyNativeHooks* hooks =
      aName->IsString() ? NativeHooksOf(aInfo.GetIsolate(), aInfo.Holder(), &native) : nullptr;
  if (hooks && hooks->namedSet) {
    DirectRealmScope realm(cx, aInfo.Holder()->GetCreationContextChecked(cx->isolate));
    DirectNamedProperty property{aName, aInfo.Holder()};
    v8::Local<v8::Value> value = aValue;
    if (hooks->namedSet(cx, native, &property, &value) != 0) {
      return v8::Intercepted::kYes;
    }
  }
  if (hooks && !hooks->namedSet && !DirectHasExpando(cx, aInfo.Holder())) {
    v8::Isolate* isolate = aInfo.GetIsolate();
    v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
    v8::Local<v8::Value> proto = aInfo.Holder()->GetPrototype();
    while (proto->IsObject()) {
      v8::Local<v8::Object> p = proto.As<v8::Object>();
      if (p->IsProxy() || p->HasNamedLookupInterceptor()) {
        break;
      }
      bool has = false;
      if (!p->HasRealNamedProperty(ctx, aName).To(&has)) {
        break;
      }
      if (has) {
        v8::Local<v8::Value> unused;
        if (v8::vge::LookupDataProperty(ctx, p, aName, &unused) ==
            v8::vge::DataLookup::kOther) {
          return v8::Intercepted::kNo;
        }
        break;
      }
      proto = p->GetPrototype();
    }
  }
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IdFromV8(cx, aName, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return SetCommon(cx, scope.proxy, id, aValue, aInfo);
}

v8::Intercepted NamedQuery(v8::Local<v8::Name> aName,
                const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  JSContext* cx = CurrentContext();
  void* native = nullptr;
  JSObject* expandoObj = nullptr;
  const mozilla::dom::DOMProxyNativeHooks* hooks = NativeHooksOf(
      aInfo.GetIsolate(), aInfo.Holder(), &native, nullptr, &expandoObj);
  if (hooks && (aName->IsSymbol() || !hooks->hasNamedGetter)) {
    if (!expandoObj) {
      return v8::Intercepted::kNo;
    }
    v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
    v8::Local<v8::Object> expando = OwnV8(cx, expandoObj);
    if (expando.IsEmpty()) {
      return v8::Intercepted::kNo;
    }
    v8::Local<v8::Value> expVal;
    if (v8::vge::LookupDataProperty(ctx, expando, aName, &expVal) ==
        v8::vge::DataLookup::kAbsent) {
      return v8::Intercepted::kNo;
    }
  }
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IdFromV8(cx, aName, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return QueryCommon(cx, scope.proxy, id, aInfo);
}

v8::Intercepted NamedDeleter(v8::Local<v8::Name> aName,
                  const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  void* native = nullptr;
  const mozilla::dom::DOMProxyNativeHooks* hooks =
      aName->IsString() ? NativeHooksOf(aInfo.GetIsolate(), aInfo.Holder(), &native) : nullptr;
  if (hooks && hooks->namedDelete) {
    DirectRealmScope realm(cx, aInfo.Holder()->GetCreationContextChecked(cx->isolate));
    DirectNamedProperty property{aName, aInfo.Holder()};
    int deleted = hooks->namedDelete(cx, native, &property);
    if (deleted > 0) {
      aInfo.GetReturnValue().Set(true);
      return v8::Intercepted::kYes;
    }
    if (deleted < 0) {
      return v8::Intercepted::kYes;
    }
  }
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IdFromV8(cx, aName, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return DeleteCommon(cx, scope.proxy, id, aInfo);
}

void NamedEnumerator(const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  EnumerateCommon(cx, scope.proxy, false, aInfo);
}

v8::Intercepted NamedDefiner(v8::Local<v8::Name> aName, const v8::PropertyDescriptor& aDesc,
                  const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IdFromV8(cx, aName, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return DefineCommon(cx, scope.proxy, id, aDesc, aInfo);
}

bool HasOwnThroughHandler(JSContext* aCx, JS::HandleObject aProxy,
                          JS::HandleId aId, bool* aFound) {
  JS::Rooted<mozilla::Maybe<JS::PropertyDescriptor>> desc(aCx);
  if (!ProxyGetOwnPropertyDescriptor(aCx, aProxy, aId, &desc)) {
    return false;
  }
  *aFound = desc.isSome();
  return true;
}

v8::Intercepted VisibleNamedSetter(
    v8::Local<v8::Name> aName, v8::Local<v8::Value> aValue,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  bool found = false;
  if (!IdFromV8(cx, aName, &id) ||
      !HasOwnThroughHandler(cx, scope.proxy, id, &found)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  if (!found) {
    return v8::Intercepted::kNo;
  }
  return SetCommon(cx, scope.proxy, id, aValue, aInfo);
}

v8::Intercepted VisibleNamedDefiner(
    v8::Local<v8::Name> aName, const v8::PropertyDescriptor& aDesc,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  bool found = false;
  if (!IdFromV8(cx, aName, &id) ||
      !HasOwnThroughHandler(cx, scope.proxy, id, &found)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  if (!found) {
    return v8::Intercepted::kNo;
  }
  return DefineCommon(cx, scope.proxy, id, aDesc, aInfo);
}

v8::Intercepted NamedDescriptor(v8::Local<v8::Name> aName,
                     const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IdFromV8(cx, aName, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return DescriptorCommon(cx, scope.proxy, id, aInfo);
}

MOZ_ALWAYS_INLINE const mozilla::dom::DOMProxyNativeHooks* IndexedHooksOf(
    v8::Isolate* aIsolate, v8::Local<v8::Object> aHolder, void** aNative,
    JS::Realm** aRealm) {
  if (!aHolder->IsApiWrapper()) [[unlikely]] {
    return nullptr;
  }
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(aIsolate, aHolder);
  ObjectCell* cell = anchor ? anchor->Cell() : nullptr;
  if (!cell || !cell->shape || !cell->shape->isProxy) [[unlikely]] {
    return nullptr;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!(clasp->flags & JSCLASS_IS_DOMJSCLASS)) [[unlikely]] {
    return nullptr;
  }
  const JS::Value& slot =
      cell->proxyData()->values()->reservedSlots[DOM_OBJECT_SLOT];
  if (!slot.isDouble()) [[unlikely]] {
    return nullptr;
  }
  *aNative = slot.toPrivate();
  *aRealm = cell->shape->base.realm;
  return mozilla::dom::DOMJSClass::FromJSClass(clasp)->mProxyNativeHooks;
}

v8::Intercepted IndexedGetter(uint32_t aIndex,
                   const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  void* native = nullptr;
  JS::Realm* proxyRealm = nullptr;
  const mozilla::dom::DOMProxyNativeHooks* hooks =
      IndexedHooksOf(aInfo.GetIsolate(), aInfo.Holder(), &native, &proxyRealm);
  if (hooks) [[likely]] {
    bool miss = !hooks->hasIndexedGetter && !hooks->hasNamedGetter;
    if (hooks->hasIndexedGetter && hooks->indexedGet) [[likely]] {
      DirectRealmScope realm(cx, proxyRealm);
      v8::Local<v8::Value> out;
      int found = hooks->indexedGet(cx, native, aIndex, &out);
      if (found > 0) [[likely]] {
        aInfo.GetReturnValue().Set(out);
        return v8::Intercepted::kYes;
      }
      if (found < 0) {
        return v8::Intercepted::kYes;
      }
      miss = true;
    }
    if (miss) {
      JSObject* expandoObj = nullptr;
      NativeHooksOf(aInfo.GetIsolate(), aInfo.Holder(), &native, nullptr,
                    &expandoObj);
      if (!expandoObj) {
        return v8::Intercepted::kNo;
      }
    }
  }
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IndexToId(cx, aIndex, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return GetCommon(cx, scope.proxy, id, aInfo);
}

v8::Intercepted IndexedSetter(uint32_t aIndex, v8::Local<v8::Value> aValue,
                   const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IndexToId(cx, aIndex, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return SetCommon(cx, scope.proxy, id, aValue, aInfo);
}

v8::Intercepted IndexedQuery(uint32_t aIndex,
                  const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  JSContext* cx = CurrentContext();
  void* native = nullptr;
  JS::Realm* proxyRealm = nullptr;
  JSObject* expandoObj = nullptr;
  const JSClass* clasp = nullptr;
  const mozilla::dom::DOMProxyNativeHooks* hooks =
      NativeHooksOf(aInfo.GetIsolate(), aInfo.Holder(), &native, &proxyRealm,
                    &expandoObj, &clasp);
  if (hooks) {
    bool miss = !hooks->hasIndexedGetter && !hooks->hasNamedGetter;
    if (hooks->hasIndexedGetter && hooks->indexedGet) {
      DirectRealmScope realm(cx, proxyRealm);
      int found = hooks->indexedGet(cx, native, aIndex, nullptr);
      if (found > 0) {
        int attrs = v8::ReadOnly;
        if (clasp && clasp->name &&
            (strcmp(clasp->name, "HTMLSelectElement") == 0 ||
             strcmp(clasp->name, "HTMLOptionsCollection") == 0)) {
          attrs = v8::None;
        }
        aInfo.GetReturnValue().Set(int32_t(attrs));
        return v8::Intercepted::kYes;
      }
      if (found < 0) {
        return v8::Intercepted::kYes;
      }
      miss = true;
    }
    if (miss && !expandoObj) {
      return v8::Intercepted::kNo;
    }
  }
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IndexToId(cx, aIndex, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return QueryCommon(cx, scope.proxy, id, aInfo);
}

v8::Intercepted IndexedDeleter(uint32_t aIndex,
                    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IndexToId(cx, aIndex, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return DeleteCommon(cx, scope.proxy, id, aInfo);
}

void IndexedEnumerator(const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  EnumerateCommon(cx, scope.proxy, true, aInfo);
}

v8::Intercepted IndexedDefiner(uint32_t aIndex, const v8::PropertyDescriptor& aDesc,
                    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IndexToId(cx, aIndex, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return DefineCommon(cx, scope.proxy, id, aDesc, aInfo);
}

v8::Intercepted IndexedDescriptor(uint32_t aIndex,
                       const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.Holder());
  JS::RootedId id(cx);
  if (!IndexToId(cx, aIndex, &id)) {
    ThrowPendingToV8(cx);
    return v8::Intercepted::kYes;
  }
  return DescriptorCommon(cx, scope.proxy, id, aInfo);
}

bool WindowAccessCheck(v8::Local<v8::Context> aAccessing,
                       v8::Local<v8::Object> aAccessed, v8::Local<v8::Value>) {
  JSContext* cx = CurrentContext();
  JS::Realm* from = RealmOfV8Context(cx, aAccessing);
  JSObject* target = ExistingObjectFromV8(cx, aAccessed);
  if (!from || !target) {
    return false;
  }
  if (!js::IsWindowProxy(target)) {
    target = AttachedWindowProxy(target);
    if (!target) {
      return false;
    }
  }
  AutoEnterRealmOf realm(cx, from);
  return mozilla::dom::MaybeCrossOriginObjectMixins::IsPlatformObjectSameOrigin(
      cx, target);
}

JSObject* CrossOriginTarget(JSContext* aCx, v8::Local<v8::Object> aHolder);

class CrossOriginScope {
 public:
  CrossOriginScope(JSContext* aCx, v8::Local<v8::Object> aHolder)
      : mRealm(aCx, RealmOfV8Context(aCx, aCx->isolate->GetCurrentContext())),
        proxy(aCx, CrossOriginTarget(aCx, aHolder)) {}

 private:
  AutoEnterRealmOf mRealm;

 public:
  JS::RootedObject proxy;
};

JSObject* CrossOriginTarget(JSContext* aCx, v8::Local<v8::Object> aHolder) {
  JSObject* obj = ExistingObjectFromV8(aCx, aHolder);
  if (!obj) {
    return nullptr;
  }
  if (js::IsWindowProxy(obj)) {
    return obj;
  }
  if (JS::GetClass(obj)->flags & JSCLASS_IS_GLOBAL) {
    return AttachedWindowProxy(obj);
  }
  return nullptr;
}

v8::Intercepted CrossOriginNamedGetter(
    v8::Local<v8::Name> aName, const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IdFromV8(cx, aName, &id)) {
    return v8::Intercepted::kNo;
  }
  return GetCommon(cx, proxy, id, aInfo);
}

v8::Intercepted CrossOriginNamedSetter(
    v8::Local<v8::Name> aName, v8::Local<v8::Value> aValue,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IdFromV8(cx, aName, &id)) {
    return v8::Intercepted::kNo;
  }
  return SetCommon(cx, proxy, id, aValue, aInfo);
}

v8::Intercepted CrossOriginNamedQuery(
    v8::Local<v8::Name> aName,
    const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IdFromV8(cx, aName, &id)) {
    return v8::Intercepted::kNo;
  }
  return QueryCommon(cx, proxy, id, aInfo);
}

v8::Intercepted CrossOriginNamedDeleter(
    v8::Local<v8::Name> aName,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IdFromV8(cx, aName, &id)) {
    return v8::Intercepted::kNo;
  }
  return DeleteCommon(cx, proxy, id, aInfo);
}

void CrossOriginNamedEnumerator(
    const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  if (proxy) {
    EnumerateCommon(cx, proxy, false, aInfo);
  }
}

v8::Intercepted CrossOriginNamedDefiner(
    v8::Local<v8::Name> aName, const v8::PropertyDescriptor& aDesc,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IdFromV8(cx, aName, &id)) {
    return v8::Intercepted::kNo;
  }
  return DefineCommon(cx, proxy, id, aDesc, aInfo);
}

v8::Intercepted CrossOriginNamedDescriptor(
    v8::Local<v8::Name> aName,
    const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IdFromV8(cx, aName, &id)) {
    return v8::Intercepted::kNo;
  }
  return DescriptorCommon(cx, proxy, id, aInfo);
}

v8::Intercepted CrossOriginIndexedGetter(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IndexToId(cx, aIndex, &id)) {
    return v8::Intercepted::kNo;
  }
  return GetCommon(cx, proxy, id, aInfo);
}

v8::Intercepted CrossOriginIndexedSetter(
    uint32_t aIndex, v8::Local<v8::Value> aValue,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IndexToId(cx, aIndex, &id)) {
    return v8::Intercepted::kNo;
  }
  return SetCommon(cx, proxy, id, aValue, aInfo);
}

v8::Intercepted CrossOriginIndexedQuery(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Integer>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IndexToId(cx, aIndex, &id)) {
    return v8::Intercepted::kNo;
  }
  return QueryCommon(cx, proxy, id, aInfo);
}

v8::Intercepted CrossOriginIndexedDeleter(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IndexToId(cx, aIndex, &id)) {
    return v8::Intercepted::kNo;
  }
  return DeleteCommon(cx, proxy, id, aInfo);
}

void CrossOriginIndexedEnumerator(
    const v8::PropertyCallbackInfo<v8::Array>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  if (proxy) {
    EnumerateCommon(cx, proxy, true, aInfo);
  }
}

v8::Intercepted CrossOriginIndexedDefiner(
    uint32_t aIndex, const v8::PropertyDescriptor& aDesc,
    const v8::PropertyCallbackInfo<v8::Boolean>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IndexToId(cx, aIndex, &id)) {
    return v8::Intercepted::kNo;
  }
  return DefineCommon(cx, proxy, id, aDesc, aInfo);
}

v8::Intercepted CrossOriginIndexedDescriptor(
    uint32_t aIndex, const v8::PropertyCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  CrossOriginScope scope(cx, aInfo.Holder());
  JS::HandleObject proxy = scope.proxy;
  JS::RootedId id(cx);
  if (!proxy || !IndexToId(cx, aIndex, &id)) {
    return v8::Intercepted::kNo;
  }
  return DescriptorCommon(cx, proxy, id, aInfo);
}

v8::Local<v8::Object> ProxyTargetOrSelf(v8::Local<v8::Object> aObject) {
  if (!aObject.IsEmpty() && aObject->IsProxy()) {
    v8::Local<v8::Proxy> px = aObject.As<v8::Proxy>();
    v8::Local<v8::Value> target = px->GetTarget();
    if (!target.IsEmpty() && target->IsObject()) {
      v8::Local<v8::Object> targetObj = target.As<v8::Object>();
      if (targetObj->IsApiWrapper()) {
        return targetObj;
      }
    }
    v8::Local<v8::Value> handler = px->GetHandler();
    if (!handler.IsEmpty() && handler->IsObject() &&
        handler.As<v8::Object>()->InternalFieldCount() > 0) {
      v8::Local<v8::Data> slot = handler.As<v8::Object>()->GetInternalField(0);
      if (!slot.IsEmpty() && slot->IsValue()) {
        v8::Local<v8::Value> val = slot.As<v8::Value>();
        if (val->IsObject()) {
          return val.As<v8::Object>();
        }
      }
    }
    if (!target.IsEmpty() && target->IsObject()) {
      return target.As<v8::Object>();
    }
  }
  return aObject;
}

void CallableProxyApply(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  if (aInfo.Length() < 3 || !aInfo[0]->IsObject() || !aInfo[2]->IsArray()) {
    return;
  }
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo[0].As<v8::Object>());
  JS::HandleObject proxy = scope.proxy;
  v8::Local<v8::Array> argArray = aInfo[2].As<v8::Array>();
  uint32_t argc = argArray->Length();
  JS::RootedValueVector vp(cx);
  if (!vp.resize(argc + 2)) {
    ThrowPendingToV8(cx);
    return;
  }
  vp[0].setObject(*proxy);
  if (!ValueFromV8(cx, aInfo[1], vp[1])) {
    ThrowPendingToV8(cx);
    return;
  }
  v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
  for (uint32_t i = 0; i < argc; i++) {
    v8::Local<v8::Value> elem;
    if (!argArray->Get(ctx, i).ToLocal(&elem)) {
      return;
    }
    if (!ValueFromV8(cx, elem, vp[2 + i])) {
      ThrowPendingToV8(cx);
      return;
    }
  }
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp.begin());
  JS::RootedValue callee(cx, JS::ObjectValue(*proxy));
  const js::BaseProxyHandler* handler = HandlerOf(proxy);
  if (!handler->isCallable(proxy)) {
    ReportNotFunction(cx, callee, JSMSG_NOT_FUNCTION);
    ThrowPendingToV8(cx);
    return;
  }
  if (!ProxyCall(cx, proxy, args)) {
    ThrowPendingToV8(cx);
    return;
  }
  aInfo.GetReturnValue().Set(ToV8(cx, args.rval().get()));
}

void CallableProxyConstruct(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  if (aInfo.Length() < 3 || !aInfo[0]->IsObject() || !aInfo[1]->IsArray()) {
    return;
  }
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo[0].As<v8::Object>());
  JS::HandleObject proxy = scope.proxy;
  v8::Local<v8::Array> argArray = aInfo[1].As<v8::Array>();
  uint32_t argc = argArray->Length();
  JS::RootedValueVector vp(cx);
  if (!vp.resize(argc + 3)) {
    ThrowPendingToV8(cx);
    return;
  }
  vp[0].setObject(*proxy);
  vp[1].set(JS::MagicValue(JS_IS_CONSTRUCTING));
  v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
  for (uint32_t i = 0; i < argc; i++) {
    v8::Local<v8::Value> elem;
    if (!argArray->Get(ctx, i).ToLocal(&elem)) {
      return;
    }
    if (!ValueFromV8(cx, elem, vp[2 + i])) {
      ThrowPendingToV8(cx);
      return;
    }
  }
  v8::Local<v8::Value> newTarget = aInfo[2];
  if (newTarget->IsObject()) {
    if (!ValueFromV8(cx, newTarget, vp[2 + argc])) {
      ThrowPendingToV8(cx);
      return;
    }
  } else {
    vp[2 + argc].setObject(*proxy);
  }
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp.begin());
  JS::RootedValue callee(cx, JS::ObjectValue(*proxy));
  const js::BaseProxyHandler* handler = HandlerOf(proxy);
  if (!handler->isConstructor(proxy)) {
    ReportNotFunction(cx, callee, JSMSG_NOT_CONSTRUCTOR);
    ThrowPendingToV8(cx);
    return;
  }
  if (!ProxyConstruct(cx, proxy, args)) {
    ThrowPendingToV8(cx);
    return;
  }
  aInfo.GetReturnValue().Set(ToV8(cx, args.rval().get()));
}

v8::Local<v8::Object> CallableProxyHandler(JSContext* aCx,
                                           v8::Local<v8::Context> aCtx) {
  RuntimeState& st = State();
  v8::Isolate* isolate = aCx->isolate;
  if (st.callableHandlerTemplate.IsEmpty()) {
    v8::Local<v8::ObjectTemplate> tpl = v8::ObjectTemplate::New(isolate);
    tpl->Set(isolate, "apply",
             v8::FunctionTemplate::New(isolate, CallableProxyApply));
    tpl->Set(isolate, "construct",
             v8::FunctionTemplate::New(isolate, CallableProxyConstruct));
    st.callableHandlerTemplate.Reset(isolate, tpl);
  }
  v8::Local<v8::Object> handler;
  if (!st.callableHandlerTemplate.Get(isolate)
           ->NewInstance(aCtx)
           .ToLocal(&handler)) {
    return {};
  }
  return handler;
}

v8::Local<v8::Object> ArrayProxyBacking(
    const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  v8::Local<v8::Object> self = aInfo.This();
  if (self.IsEmpty() || self->InternalFieldCount() < 1) {
    return {};
  }
  v8::Local<v8::Data> slot = self->GetInternalField(0);
  if (slot.IsEmpty() || !slot->IsValue()) {
    return {};
  }
  v8::Local<v8::Value> val = slot.As<v8::Value>();
  return val->IsObject() ? val.As<v8::Object>() : v8::Local<v8::Object>();
}

void ArrayProxyReflectTrap(const v8::FunctionCallbackInfo<v8::Value>& aInfo,
                           ReflectOp aOp, int aArgCount,
                           bool aReplaceReceiverWithBacking = false) {
  v8::Local<v8::Object> backing = ArrayProxyBacking(aInfo);
  if (backing.IsEmpty()) {
    return;
  }
  JSContext* cx = CurrentContext();
  v8::Local<v8::Value> res;
  bool ok = false;
  if (aArgCount == 0) {
    ok = CallReflect(cx, aOp, {backing}, &res);
  } else if (aArgCount == 1) {
    ok = CallReflect(cx, aOp, {backing, aInfo[1]}, &res);
  } else if (aArgCount == 2) {
    ok = CallReflect(cx, aOp, {backing, aInfo[1], aInfo[2]}, &res);
  } else {
    v8::Local<v8::Value> recv =
        aReplaceReceiverWithBacking ? v8::Local<v8::Value>(backing) : aInfo[3];
    ok = CallReflect(cx, aOp, {backing, aInfo[1], aInfo[2], recv}, &res);
  }
  if (!ok) {
    ThrowPendingToV8(cx);
    return;
  }
  aInfo.GetReturnValue().Set(res);
}

void ArrayProxyGet(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectGet, 2);
}

void ArrayProxySet(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectSet, 3, true);
}

void ArrayProxyHas(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectHas, 1);
}

void ArrayProxyDelete(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectDeleteProperty, 1);
}

void ArrayProxyOwnKeys(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectOwnKeys, 0);
}

void ArrayProxyGetOwnPropDesc(
    const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectGetOwnPropertyDescriptor, 1);
}

void ArrayProxyDefineProp(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectDefineProperty, 2);
}

void ArrayProxyGetProto(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectGetPrototypeOf, 0);
}

void ArrayProxySetProto(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectSetPrototypeOf, 1);
}

void ArrayProxyIsExtensible(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectIsExtensible, 0);
}

void ArrayProxyPreventExtensions(
    const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  ArrayProxyReflectTrap(aInfo, kReflectPreventExtensions, 0);
}

v8::Local<v8::Object> ArrayProxyHandler(JSContext* aCx,
                                        v8::Local<v8::Context> aCtx,
                                        v8::Local<v8::Object> aBacking) {
  RuntimeState& st = State();
  v8::Isolate* isolate = aCx->isolate;
  if (st.arrayHandlerTemplate.IsEmpty()) {
    v8::Local<v8::ObjectTemplate> tpl = v8::ObjectTemplate::New(isolate);
    tpl->SetInternalFieldCount(1);
    tpl->Set(isolate, "get", v8::FunctionTemplate::New(isolate, ArrayProxyGet));
    tpl->Set(isolate, "set", v8::FunctionTemplate::New(isolate, ArrayProxySet));
    tpl->Set(isolate, "has", v8::FunctionTemplate::New(isolate, ArrayProxyHas));
    tpl->Set(isolate, "deleteProperty",
             v8::FunctionTemplate::New(isolate, ArrayProxyDelete));
    tpl->Set(isolate, "ownKeys",
             v8::FunctionTemplate::New(isolate, ArrayProxyOwnKeys));
    tpl->Set(isolate, "getOwnPropertyDescriptor",
             v8::FunctionTemplate::New(isolate, ArrayProxyGetOwnPropDesc));
    tpl->Set(isolate, "defineProperty",
             v8::FunctionTemplate::New(isolate, ArrayProxyDefineProp));
    tpl->Set(isolate, "getPrototypeOf",
             v8::FunctionTemplate::New(isolate, ArrayProxyGetProto));
    tpl->Set(isolate, "setPrototypeOf",
             v8::FunctionTemplate::New(isolate, ArrayProxySetProto));
    tpl->Set(isolate, "isExtensible",
             v8::FunctionTemplate::New(isolate, ArrayProxyIsExtensible));
    tpl->Set(isolate, "preventExtensions",
             v8::FunctionTemplate::New(isolate, ArrayProxyPreventExtensions));
    st.arrayHandlerTemplate.Reset(isolate, tpl);
  }
  v8::Local<v8::Object> handler;
  if (!st.arrayHandlerTemplate.Get(isolate)
           ->NewInstance(aCtx)
           .ToLocal(&handler)) {
    return {};
  }
  handler->SetInternalField(0, aBacking);
  return handler;
}

void CallAsFunction(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  InterceptorScope scope(cx, aInfo.This());
  JS::HandleObject proxy = scope.proxy;
  unsigned argc = unsigned(aInfo.Length());
  bool constructing = aInfo.IsConstructCall();
  JS::RootedValueVector vp(cx);
  if (!vp.resize(argc + 3)) {
    ThrowPendingToV8(cx);
    return;
  }
  vp[0].setObject(*proxy);
  if (constructing) {
    vp[1].set(JS::MagicValue(JS_IS_CONSTRUCTING));
  } else {
    vp[1].setUndefined();
  }
  for (unsigned i = 0; i < argc; i++) {
    if (!ValueFromV8(cx, aInfo[int(i)], vp[2 + i])) {
      ThrowPendingToV8(cx);
      return;
    }
  }
  if (constructing) {
    v8::Local<v8::Value> newTarget = aInfo.NewTarget();
    if (newTarget->IsObject()) {
      if (!ValueFromV8(cx, newTarget, vp[2 + argc])) {
        ThrowPendingToV8(cx);
        return;
      }
    } else {
      vp[2 + argc].setObject(*proxy);
    }
  }
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp.begin());
  JS::RootedValue callee(cx, JS::ObjectValue(*proxy));
  const js::BaseProxyHandler* handler = HandlerOf(proxy);
  if (constructing) {
    if (!handler->isConstructor(proxy)) {
      ReportNotFunction(cx, callee, JSMSG_NOT_CONSTRUCTOR);
      ThrowPendingToV8(cx);
      return;
    }
    if (!ProxyConstruct(cx, proxy, args)) {
      ThrowPendingToV8(cx);
      return;
    }
  } else {
    if (!handler->isCallable(proxy)) {
      ReportNotFunction(cx, callee, JSMSG_NOT_FUNCTION);
      ThrowPendingToV8(cx);
      return;
    }
    if (!ProxyCall(cx, proxy, args)) {
      ThrowPendingToV8(cx);
      return;
    }
  }
  aInfo.GetReturnValue().Set(ToV8(cx, args.rval().get()));
}

bool UsesNamedVisibility(const JSClass* aClass) {
  using namespace mozilla::dom;
  if (!aClass->isDOMClass() || !vge::jsapi::gDocumentNamesBlockBuiltins ||
      !vge::jsapi::gDocumentNamesBlockBuiltins()) {
    return false;
  }
  constexpr prototypes::ID id = prototypes::id::HTMLDocument;
  return DOMJSClass::FromJSClass(aClass)
             ->mInterfaceChain[PrototypeTraits<id>::Depth] == id;
}

v8::Local<v8::ObjectTemplate> NamedVisibilityTemplate(JSContext* aCx) {
  RuntimeState& st = State();
  if (st.namedVisibilityTemplate.IsEmpty()) {
    v8::Local<v8::ObjectTemplate> tpl = v8::ObjectTemplate::New(aCx->isolate);
    tpl->SetHandler(v8::NamedPropertyHandlerConfiguration(
        NamedGetter, VisibleNamedSetter, NamedQuery, NamedDeleter,
        NamedEnumerator, VisibleNamedDefiner, NamedDescriptor,
        v8::Local<v8::Value>(),
        static_cast<v8::PropertyHandlerFlags>(
            static_cast<int>(v8::PropertyHandlerFlags::kNonMasking) |
            static_cast<int>(v8::PropertyHandlerFlags::kOnlyInterceptStrings))));
    tpl->SetHandler(v8::IndexedPropertyHandlerConfiguration(
        IndexedGetter, IndexedSetter, IndexedQuery, IndexedDeleter,
        IndexedEnumerator, IndexedDefiner, IndexedDescriptor));
    st.namedVisibilityTemplate.Reset(aCx->isolate, tpl);
  }
  return st.namedVisibilityTemplate.Get(aCx->isolate);
}

v8::Local<v8::ObjectTemplate> IndexedOnlyProxyTemplate(JSContext* aCx) {
  RuntimeState& st = State();
  if (st.indexedOnlyTemplate.IsEmpty()) {
    v8::Local<v8::ObjectTemplate> tpl = v8::ObjectTemplate::New(aCx->isolate);
    tpl->SetHandler(v8::IndexedPropertyHandlerConfiguration(
        IndexedGetter, IndexedSetter, IndexedQuery, IndexedDeleter,
        IndexedEnumerator, IndexedDefiner, IndexedDescriptor));
    st.indexedOnlyTemplate.Reset(aCx->isolate, tpl);
  }
  return st.indexedOnlyTemplate.Get(aCx->isolate);
}

bool IsIndexedOnlyDOMProxy(const JSClass* aClass) {
  if (!aClass->isDOMClass()) {
    return false;
  }
  const mozilla::dom::DOMProxyNativeHooks* hooks =
      mozilla::dom::DOMJSClass::FromJSClass(aClass)->mProxyNativeHooks;
  return hooks && hooks->hasIndexedGetter && !hooks->hasNamedGetter &&
         !hooks->namedSet && !hooks->namedDelete && !hooks->countsMissingProps;
}

v8::Local<v8::ObjectTemplate> ProxyTemplate(JSContext* aCx, bool aCallable,
                                            bool aUndetectable) {
  RuntimeState& st = State();
  v8::Global<v8::ObjectTemplate>& slot =
      aUndetectable ? st.undetectableTemplate
                    : (aCallable ? st.callableTemplate : st.plainTemplate);
  if (slot.IsEmpty()) {
    v8::Local<v8::ObjectTemplate> tpl = v8::ObjectTemplate::New(aCx->isolate);
    tpl->SetHandler(v8::NamedPropertyHandlerConfiguration(
        NamedGetter, NamedSetter, NamedQuery, NamedDeleter, NamedEnumerator,
        NamedDefiner, NamedDescriptor));
    tpl->SetHandler(v8::IndexedPropertyHandlerConfiguration(
        IndexedGetter, IndexedSetter, IndexedQuery, IndexedDeleter,
        IndexedEnumerator, IndexedDefiner, IndexedDescriptor));
    if (aCallable || aUndetectable) {
      tpl->SetCallAsFunctionHandler(CallAsFunction);
    }
    if (aUndetectable) {
      tpl->MarkAsUndetectable();
    }
    slot.Reset(aCx->isolate, tpl);
  }
  return slot.Get(aCx->isolate);
}

void ProxyFinalize(JS::GCContext* aGcx, JSObject* aObj) {
  const js::BaseProxyHandler* handler = js::GetProxyHandler(aObj);
  if (handler) {
    handler->finalize(aGcx, aObj);
  }
  if (!Runtime()) {
    return;
  }
  RuntimeState& st = State();
  ObjectCell* cell = ObjectCell::from(aObj);
  st.proxies.erase(cell);
  st.lazyPrivateSlots.erase(&cell->proxyData()->values()->privateSlot);
  st.syncingPrototype.erase(cell);
}

void ProxyTrace(JSTracer* aTrc, JSObject* aObj) {
  js::detail::ProxyDataLayout* data = js::detail::GetProxyDataLayout(aObj);
  if (data->expando) {
    js::UnsafeTraceManuallyBarrieredEdge(aTrc, &data->expando, "expando");
  }
  JS::Value* slots = &data->values()->privateSlot;
  size_t count = JSCLASS_RESERVED_SLOTS(JS::GetClass(aObj)) + 1;
  size_t first = 0;
#ifdef VGE_MUTATION_SKIP_WRAPPER_PRIVATE
  if (js::IsWrapper(aObj)) {
    first = 1;
  }
#endif
  for (size_t i = first; i < count; i++) {
    if (slots[i].isGCThing()) {
      JS::TraceEdge(aTrc, reinterpret_cast<JS::Heap<JS::Value>*>(&slots[i]),
                    "proxy slot");
    }
  }
  if (data->handler) {
    data->handler->trace(aTrc, aObj);
  }
}

size_t ProxyObjectMoved(JSObject* aObj, JSObject* aOld) {
  return js::GetProxyHandler(aObj)->objectMoved(aObj, aOld);
}

bool ProxyLookupProperty(JSContext* aCx, JS::HandleObject aObj,
                         JS::HandleId aId, JS::MutableHandleObject aObjp,
                         js::PropertyResult* aPropp) {
  bool found = false;
  if (!ProxyHas(aCx, aObj, aId, &found)) {
    return false;
  }
  if (found) {
    aPropp->setProxyProperty();
    aObjp.set(aObj);
  } else {
    aPropp->setNotFound();
    aObjp.set(nullptr);
  }
  return true;
}

}

bool ProxyGetOwnPropertyDescriptor(
    JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
    JS::MutableHandle<mozilla::Maybe<JS::PropertyDescriptor>> aDesc) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  aDesc.reset();
  Policy policy = EnterPolicy(aCx, handler, aProxy, aId,
                              js::BaseProxyHandler::GET_PROPERTY_DESCRIPTOR,
                              true);
  if (!policy.allowed) {
    return policy.rv;
  }
  return handler->getOwnPropertyDescriptor(aCx, aProxy, aId, aDesc);
}

bool ProxyDefineProperty(JSContext* aCx, JS::HandleObject aProxy,
                         JS::HandleId aId,
                         JS::Handle<JS::PropertyDescriptor> aDesc,
                         JS::ObjectOpResult& aResult) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  Policy policy =
      EnterPolicy(aCx, handler, aProxy, aId, js::BaseProxyHandler::SET, true);
  if (!policy.allowed) {
    if (!policy.rv) {
      return false;
    }
    return aResult.succeed();
  }
  return handler->defineProperty(aCx, aProxy, aId, aDesc, aResult);
}

bool ProxyOwnPropertyKeys(JSContext* aCx, JS::HandleObject aProxy,
                          JS::MutableHandleIdVector aProps) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::ENUMERATE, true);
  if (!policy.allowed) {
    return policy.rv;
  }
  return handler->ownPropertyKeys(aCx, aProxy, aProps);
}

bool ProxyDelete(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
                 JS::ObjectOpResult& aResult) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  Policy policy =
      EnterPolicy(aCx, handler, aProxy, aId, js::BaseProxyHandler::SET, true);
  if (!policy.allowed) {
    if (policy.rv) {
      aResult.succeed();
    }
    return policy.rv;
  }
  return handler->delete_(aCx, aProxy, aId, aResult);
}

bool ProxyHas(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
              bool* aFound) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  *aFound = false;
  Policy policy =
      EnterPolicy(aCx, handler, aProxy, aId, js::BaseProxyHandler::GET, true);
  if (!policy.allowed) {
    return policy.rv;
  }
  if (handler->hasPrototype()) {
    if (!handler->hasOwn(aCx, aProxy, aId, aFound)) {
      return false;
    }
    if (*aFound) {
      return true;
    }
    JS::RootedObject proto(aCx);
    if (!GetPrototype(aCx, aProxy, &proto)) {
      return false;
    }
    if (!proto) {
      return true;
    }
    return HasProperty(aCx, proto, aId, aFound);
  }
  return handler->has(aCx, aProxy, aId, aFound);
}

bool ProxyHasOwn(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
                 bool* aFound) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  *aFound = false;
  Policy policy =
      EnterPolicy(aCx, handler, aProxy, aId, js::BaseProxyHandler::GET, true);
  if (!policy.allowed) {
    return policy.rv;
  }
  return handler->hasOwn(aCx, aProxy, aId, aFound);
}

bool ProxyGet(JSContext* aCx, JS::HandleObject aProxy,
              JS::HandleValue aReceiver, JS::HandleId aId,
              JS::MutableHandleValue aVp) {
  JS::RootedValue receiver(aCx, WindowProxyIfWindow(aReceiver, aProxy));
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  aVp.setUndefined();
  Policy policy =
      EnterPolicy(aCx, handler, aProxy, aId, js::BaseProxyHandler::GET, true);
  if (!policy.allowed) {
    return policy.rv;
  }
  if (handler->hasPrototype()) {
    bool own = false;
    if (!handler->hasOwn(aCx, aProxy, aId, &own)) {
      return false;
    }
    if (!own) {
      JS::RootedObject proto(aCx);
      if (!GetPrototype(aCx, aProxy, &proto)) {
        return false;
      }
      if (!proto) {
        return true;
      }
      return GetProperty(aCx, proto, receiver, aId, aVp);
    }
  }
  return handler->get(aCx, aProxy, receiver, aId, aVp);
}

bool ProxySet(JSContext* aCx, JS::HandleObject aProxy, JS::HandleId aId,
              JS::HandleValue aValue, JS::HandleValue aReceiver,
              JS::ObjectOpResult& aResult) {
  JS::RootedValue receiver(aCx, WindowProxyIfWindow(aReceiver, aProxy));
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  Policy policy =
      EnterPolicy(aCx, handler, aProxy, aId, js::BaseProxyHandler::SET, true);
  if (!policy.allowed) {
    if (!policy.rv) {
      return false;
    }
    return aResult.succeed();
  }
  if (handler->hasPrototype()) {
    return handler->BaseProxyHandler::set(aCx, aProxy, aId, aValue, receiver,
                                          aResult);
  }
  return handler->set(aCx, aProxy, aId, aValue, receiver, aResult);
}

bool ProxyCall(JSContext* aCx, JS::HandleObject aProxy,
               const JS::CallArgs& aArgs) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::CALL, true);
  if (!policy.allowed) {
    aArgs.rval().setUndefined();
    return policy.rv;
  }
  return handler->call(aCx, aProxy, aArgs);
}

bool ProxyConstruct(JSContext* aCx, JS::HandleObject aProxy,
                    const JS::CallArgs& aArgs) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::CALL, true);
  if (!policy.allowed) {
    aArgs.rval().setUndefined();
    return policy.rv;
  }
  return handler->construct(aCx, aProxy, aArgs);
}

bool ProxyGetPrototype(JSContext* aCx, JS::HandleObject aProxy,
                       JS::MutableHandleObject aProto) {
  return HandlerOf(aProxy)->getPrototype(aCx, aProxy, aProto);
}

bool ProxySetPrototype(JSContext* aCx, JS::HandleObject aProxy,
                       JS::HandleObject aProto, JS::ObjectOpResult& aResult) {
  return HandlerOf(aProxy)->setPrototype(aCx, aProxy, aProto, aResult);
}

bool ProxyGetPrototypeIfOrdinary(JSContext* aCx, JS::HandleObject aProxy,
                                 bool* aIsOrdinary,
                                 JS::MutableHandleObject aProto) {
  return HandlerOf(aProxy)->getPrototypeIfOrdinary(aCx, aProxy, aIsOrdinary,
                                                   aProto);
}

bool ProxySetImmutablePrototype(JSContext* aCx, JS::HandleObject aProxy,
                                bool* aSucceeded) {
  return HandlerOf(aProxy)->setImmutablePrototype(aCx, aProxy, aSucceeded);
}

bool ProxyPreventExtensions(JSContext* aCx, JS::HandleObject aProxy,
                            JS::ObjectOpResult& aResult) {
  return HandlerOf(aProxy)->preventExtensions(aCx, aProxy, aResult);
}

bool ProxyIsExtensible(JSContext* aCx, JS::HandleObject aProxy,
                       bool* aExtensible) {
  return HandlerOf(aProxy)->isExtensible(aCx, aProxy, aExtensible);
}

bool ProxyGetOwnEnumerablePropertyKeys(JSContext* aCx, JS::HandleObject aProxy,
                                       JS::MutableHandleIdVector aProps) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::ENUMERATE, true);
  if (!policy.allowed) {
    return policy.rv;
  }
  return handler->getOwnEnumerablePropertyKeys(aCx, aProxy, aProps);
}

bool ProxyEnumerate(JSContext* aCx, JS::HandleObject aProxy,
                    JS::MutableHandleIdVector aProps) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  if (handler->hasPrototype()) {
    if (!ProxyGetOwnEnumerablePropertyKeys(aCx, aProxy, aProps)) {
      return false;
    }
    JS::RootedObject proto(aCx);
    if (!GetPrototype(aCx, aProxy, &proto)) {
      return false;
    }
    if (!proto) {
      return true;
    }
    return ForInKeys(aCx, proto, aProps);
  }
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::ENUMERATE, true);
  if (!policy.allowed) {
    return policy.rv;
  }
  return handler->enumerate(aCx, aProxy, aProps);
}

const char* ProxyClassName(JSContext* aCx, JS::HandleObject aProxy) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::GET, false);
  if (!policy.allowed) {
    return handler->BaseProxyHandler::className(aCx, aProxy);
  }
  return handler->className(aCx, aProxy);
}

JSString* ProxyFunToString(JSContext* aCx, JS::HandleObject aProxy,
                           bool aIsToSource) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::GET, false);
  if (!policy.allowed) {
    return handler->BaseProxyHandler::fun_toString(aCx, aProxy, aIsToSource);
  }
  return handler->fun_toString(aCx, aProxy, aIsToSource);
}

bool ProxyGetElements(JSContext* aCx, JS::HandleObject aProxy, uint32_t aBegin,
                      uint32_t aEnd, js::ElementAdder* aAdder) {
  const js::BaseProxyHandler* handler = HandlerOf(aProxy);
  JS::RootedId voidId(aCx, JS::PropertyKey::Void());
  Policy policy = EnterPolicy(aCx, handler, aProxy, voidId,
                              js::BaseProxyHandler::GET, true);
  if (!policy.allowed) {
    if (policy.rv) {
      return js::GetElementsWithAdder(aCx, aProxy, aProxy, aBegin, aEnd,
                                      aAdder);
    }
    return false;
  }
  return handler->getElements(aCx, aProxy, aBegin, aEnd, aAdder);
}

bool ProxyGetBuiltinClass(JSContext* aCx, JS::HandleObject aProxy,
                          js::ESClass* aCls) {
  return HandlerOf(aProxy)->getBuiltinClass(aCx, aProxy, aCls);
}

bool ProxyIsArray(JSContext* aCx, JS::HandleObject aProxy,
                  JS::IsArrayAnswer* aAnswer) {
  return HandlerOf(aProxy)->isArray(aCx, aProxy, aAnswer);
}

bool ProxyBoxedValueUnbox(JSContext* aCx, JS::HandleObject aProxy,
                          JS::MutableHandleValue aVp) {
  return HandlerOf(aProxy)->boxedValue_unbox(aCx, aProxy, aVp);
}

void SyncLazyPrototype(JSContext* aCx, JSObject* aProxy) {
  RuntimeState& st = State();
  if (!aCx || (st.runtime && st.runtime->inGC)) {
    return;
  }
  ObjectCell* cell = ObjectCell::from(aProxy);
  auto record = st.proxies.find(cell);
  if (record != st.proxies.end() && record->second.globalProxy) {
    return;
  }
  if (!st.syncingPrototype.insert(cell).second) {
    return;
  }
  JS::RootedObject proxy(aCx, aProxy);
  {
    AutoEnterRealmOf realm(aCx, proxy.get());
    bool wasPending = aCx->exceptionPending;
    JS::RootedValue savedException(aCx, aCx->pendingException);
    JS::RootedObject proto(aCx);
    if (ProxyGetPrototype(aCx, proxy, &proto)) {
      AutoV8 v8(aCx);
      v8::TryCatch tryCatch(aCx->isolate);
      v8::Local<v8::Value> protoV8 =
          proto ? v8::Local<v8::Value>(ToV8(aCx, proto.get()))
                : v8::Local<v8::Value>(v8::Null(aCx->isolate));
      v8::Maybe<bool> set =
          ProxyTargetOrSelf(OwnV8(aCx, proxy.get()))
              ->SetPrototype(v8.context(), protoV8);
      (void)set.IsJust();
    }
    aCx->exceptionPending = wasPending;
    aCx->pendingException = savedException;
  }
  st.syncingPrototype.erase(cell);
}

void SwapProxies(JSContext* aCx, JS::HandleObject aA, JS::HandleObject aB) {
  RuntimeState& st = State();
  ObjectCell* a = ObjectCell::from(aA);
  ObjectCell* b = ObjectCell::from(aB);
  MOZ_RELEASE_ASSERT(!IsCompactCell(a) && !IsCompactCell(b),
                     "compact proxy cells have no room to swap layouts");
  AutoV8 v8(aCx);
  v8::Local<v8::Object> va = ProxyTargetOrSelf(OwnV8(aCx, aA.get()));
  v8::Local<v8::Object> vb = ProxyTargetOrSelf(OwnV8(aCx, aB.get()));
  v8::Local<v8::Value> protoA = va->GetPrototype();
  v8::Local<v8::Value> protoB = vb->GetPrototype();
  std::swap(a->shape, b->shape);
  std::swap(a->words, b->words);
  ProxyRecord& ra = st.proxies[a];
  ProxyRecord& rb = st.proxies[b];
  std::swap(ra.lazyProto, rb.lazyProto);
  const JS::Value* slotA = &a->proxyData()->values()->privateSlot;
  const JS::Value* slotB = &b->proxyData()->values()->privateSlot;
  st.lazyPrivateSlots.erase(slotA);
  st.lazyPrivateSlots.erase(slotB);
  if (ra.lazyProto && !ra.globalProxy) {
    st.lazyPrivateSlots[slotA] = a;
  }
  if (rb.lazyProto && !rb.globalProxy) {
    st.lazyPrivateSlots[slotB] = b;
  }
  {
    v8::TryCatch tryCatch(aCx->isolate);
    if (!ra.lazyProto && !ra.globalProxy && !rb.globalProxy) {
      v8::Maybe<bool> set = va->SetPrototype(v8.context(), protoB);
      (void)set.IsJust();
    }
    if (!rb.lazyProto && !ra.globalProxy && !rb.globalProxy) {
      v8::Maybe<bool> set = vb->SetPrototype(v8.context(), protoA);
      (void)set.IsJust();
    }
  }
  if (ra.lazyProto) {
    SyncLazyPrototype(aCx, aA);
  }
  if (rb.lazyProto) {
    SyncLazyPrototype(aCx, aB);
  }
}

void InstallWindowAccessCheck(v8::Local<v8::ObjectTemplate> aTemplate) {
  aTemplate->SetAccessCheckCallbackAndHandler(
      WindowAccessCheck,
      v8::NamedPropertyHandlerConfiguration(
          CrossOriginNamedGetter, CrossOriginNamedSetter, CrossOriginNamedQuery,
          CrossOriginNamedDeleter, CrossOriginNamedEnumerator,
          CrossOriginNamedDefiner, CrossOriginNamedDescriptor),
      v8::IndexedPropertyHandlerConfiguration(
          CrossOriginIndexedGetter, CrossOriginIndexedSetter,
          CrossOriginIndexedQuery, CrossOriginIndexedDeleter,
          CrossOriginIndexedEnumerator, CrossOriginIndexedDefiner,
          CrossOriginIndexedDescriptor));
}

void AppendWindowAccessCheckExternalRefs(std::vector<intptr_t>& aRefs) {
  aRefs.push_back(reinterpret_cast<intptr_t>(&WindowAccessCheck));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedGetter));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedSetter));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedQuery));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedDeleter));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedEnumerator));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedDefiner));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginNamedDescriptor));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedGetter));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedSetter));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedQuery));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedDeleter));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedEnumerator));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedDefiner));
  aRefs.push_back(reinterpret_cast<intptr_t>(&CrossOriginIndexedDescriptor));
}

bool WindowGlobalProxyToClaim(JSContext* aCx, JS::HandleValue aPrivate,
                              v8::Local<v8::Object>* aProxy) {
  if (!aPrivate.isObject()) {
    return false;
  }
  JSObject* target = &aPrivate.toObject();
  if (!(JS::GetClass(target)->flags & JSCLASS_IS_GLOBAL)) {
    return false;
  }
  JS::Realm* realm = ObjectRealm(target);
  if (!realm || realm->global != target) {
    return false;
  }
  ObjectCell* cell = ObjectCell::from(target);
  if (!cell->tail().anchor) {
    return false;
  }
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Object> current = cell->tail().anchor->Wrapper().Get(isolate);
  v8::Local<v8::Value> inner = v8::InnerGlobalOfProxy(isolate, current);
  if (inner.IsEmpty() || !inner->IsObject()) {
    return false;
  }
  cell->tail().anchor->SetWrapper(isolate, inner.As<v8::Object>());
  *aProxy = current;
  return true;
}

}

using namespace vge::jsapi;
using namespace vge::jsapi::proxy;

bool (*vge::jsapi::gDocumentNamesBlockBuiltins)() = nullptr;

JSObject* vge::jsapi::NewProxyCell(JSContext* aCx,
                                   const js::BaseProxyHandler* aHandler,
                                   JS::HandleValue aPrivate,
                                   JS::HandleObject aProto,
                                   const JSClass* aClass) {
  Shape* shape = ShapeFor(aClass, aCx->realm());
  bool lazy = aProto.get() == kLazyProto;
  bool callable = false;
  {
    ObjectCell probe{};
    probe.shape = shape;
    probe.proxyData()->init(aHandler, shape->reservedSlots);
    probe.proxyData()->values()->privateSlot = aPrivate.get();
    callable = aHandler->isCallable(probe.asObject());
  }
  if (!lazy && !callable && shape->boilerplateProto == aProto.get() &&
      !shape->boilerplate.IsEmpty()) {
    v8::Isolate* isolate = aCx->isolate;
    v8::HandleScope scope(isolate);
    v8::Local<v8::Object> obj = shape->boilerplate.Get(isolate)->Clone(isolate);
    ObjectCell* cell = NewObjectCell(aCx, shape, obj, true);
    cell->proxyData()->handler = aHandler;
    cell->proxyData()->expando = nullptr;
    cell->proxyData()->values()->privateSlot = aPrivate.get();
    if (js::IsCrossCompartmentWrapper(cell->asObject())) {
      State().proxies[cell];
    }
    return cell->asObject();
  }
  AutoV8 v8(aCx);
  v8::TryCatch tryCatch(aCx->isolate);
  RuntimeState& st = State();
  v8::Local<v8::Object> globalProxy;
  if (aClass == st.windowProxyClass &&
      WindowGlobalProxyToClaim(aCx, aPrivate, &globalProxy)) {
    ObjectCell* cell = NewObjectCell(aCx, shape, globalProxy, true);
    cell->proxyData()->handler = aHandler;
    cell->proxyData()->expando = nullptr;
    cell->proxyData()->values()->privateSlot = aPrivate.get();
    ProxyRecord record;
    record.lazyProto = lazy;
    record.globalProxy = true;
    st.proxies[cell] = record;
    return cell->asObject();
  }
  v8::Local<v8::Object> obj;
  v8::Local<v8::ObjectTemplate> tpl =
      !callable && UsesNamedVisibility(shape->base.clasp)
          ? NamedVisibilityTemplate(aCx)
          : (!callable && !lazy && !shape->base.clasp->emulatesUndefined() &&
             IsIndexedOnlyDOMProxy(shape->base.clasp))
                ? IndexedOnlyProxyTemplate(aCx)
                : ProxyTemplate(aCx, callable,
                                shape->base.clasp->emulatesUndefined());
  if (!tpl->NewInstance(v8.context()).ToLocal(&obj)) {
    v8.Check(tryCatch);
    return nullptr;
  }
  v8::Local<v8::Value> protoV8 =
      (!lazy && aProto) ? v8::Local<v8::Value>(ToV8(aCx, aProto.get()))
                        : v8::Local<v8::Value>(v8::Null(aCx->isolate));
  v8::Maybe<bool> set = obj->SetPrototype(v8.context(), protoV8);
  if (set.IsNothing()) {
    v8.Check(tryCatch);
    return nullptr;
  }
  if (!lazy && aClass != st.windowProxyClass && !callable &&
      shape->boilerplate.IsEmpty()) {
    v8::Isolate* isolate = aCx->isolate;
    v8::Local<v8::Object> clone = obj->Clone(isolate);
    shape->boilerplate.Reset(isolate, clone);
    shape->boilerplate.SetWeak();
    shape->boilerplateProto = aProto.get();
    KeepBoilerplateInRealm(aCx, v8.context(), clone);
  }
  bool isArrayProxy =
      !callable &&
      aHandler->family() == &mozilla::dom::ObservableArrayProxyHandler::family;
  v8::Local<v8::Proxy> proxyWrapper;
  if (callable && !shape->base.clasp->emulatesUndefined()) {
    v8::Local<v8::Object> handler = CallableProxyHandler(aCx, v8.context());
    if (handler.IsEmpty() ||
        !v8::Proxy::New(v8.context(), obj, handler).ToLocal(&proxyWrapper)) {
      v8.Check(tryCatch);
      return nullptr;
    }
  } else if (isArrayProxy) {
    v8::Local<v8::Array> arrTarget = v8::Array::New(aCx->isolate, 0);
    v8::Local<v8::Object> handler = ArrayProxyHandler(aCx, v8.context(), obj);
    if (handler.IsEmpty() ||
        !v8::Proxy::New(v8.context(), arrTarget, handler)
             .ToLocal(&proxyWrapper)) {
      v8.Check(tryCatch);
      return nullptr;
    }
  }
  ObjectCell* cell = NewObjectCell(aCx, shape, obj, true);
  if (!proxyWrapper.IsEmpty()) {
    Anchor* anchor =
        IsCompactCell(cell) ? CompactAnchor(cell) : cell->tail().anchor;
    anchor->SetWrapper(aCx->isolate, proxyWrapper);
  }
  cell->proxyData()->handler = aHandler;
  cell->proxyData()->expando = nullptr;
  cell->proxyData()->values()->privateSlot = aPrivate.get();
  if (lazy) {
    st.proxies[cell].lazyProto = true;
    st.lazyPrivateSlots[&cell->proxyData()->values()->privateSlot] = cell;
  } else if (js::IsCrossCompartmentWrapper(cell->asObject())) {
    st.proxies[cell];
  }
  JSObject* result = cell->asObject();
  if (lazy) {
    SyncLazyPrototype(aCx, result);
  }
  return result;
}

JS_PUBLIC_API JSObject* js::NewProxyObject(JSContext* cx,
                                           const BaseProxyHandler* handler,
                                           JS::HandleValue priv,
                                           JSObject* proto_,
                                           const ProxyOptions& options) {
  if (options.lazyProto() || proto_ == kLazyProto) {
    JSObject* marker = kLazyProto;
    return NewProxyCell(cx, handler, priv,
                        JS::Handle<JSObject*>::fromMarkedLocation(&marker),
                        options.clasp());
  }
  JS::RootedObject proto(cx, proto_);
  return NewProxyCell(cx, handler, priv, proto, options.clasp());
}

JS_PUBLIC_API void js::detail::SetValueInProxy(JS::Value* slot,
                                               const JS::Value& value) {
  bool changed = *slot != value;
  *slot = value;
  if (value.isGCThing() &&
      vge::jsapi::gc::IsVgeCell(value.toGCThing())) {
    vge::jsapi::RefOf(reinterpret_cast<js::gc::Cell*>(value.toGCThing()),
                      value.traceKind())
        .MarkManaged(6);
  }
  if (!changed || !Runtime()) {
    return;
  }
  RuntimeState& st = State();
  auto it = st.lazyPrivateSlots.find(slot);
  if (it == st.lazyPrivateSlots.end()) {
    return;
  }
  SyncLazyPrototype(CurrentContext(), it->second->asObject());
}

JS_PUBLIC_API void js::NukeNonCCWProxy(JSContext* cx, JS::HandleObject proxy) {
  js::GetProxyHandler(proxy)->finalize(
      reinterpret_cast<JS::GCContext*>(cx->runtime), proxy);
  NukeProxy(cx, proxy);
}

const JSClassOps js::ProxyClassOps = {
    .finalize = ProxyFinalize,
    .trace = ProxyTrace,
};

const js::ClassExtension js::ProxyClassExtension = {
    ProxyObjectMoved,
};

const js::ObjectOps js::ProxyObjectOps = {
    ProxyLookupProperty,
    vge::jsapi::proxy::ProxyDefineProperty,
    vge::jsapi::proxy::ProxyHas,
    vge::jsapi::proxy::ProxyGet,
    vge::jsapi::proxy::ProxySet,
    vge::jsapi::proxy::ProxyGetOwnPropertyDescriptor,
    vge::jsapi::proxy::ProxyDelete,
    vge::jsapi::proxy::ProxyGetElements,
    vge::jsapi::proxy::ProxyFunToString,
};

const JSClass js::ProxyClass = PROXY_CLASS_DEF_WITH_CLASS_SPEC(
    "Proxy",
    JSCLASS_HAS_CACHED_PROTO(JSProto_Proxy) |
        JSCLASS_HAS_RESERVED_SLOTS(js::SwappableProxyReservedSlots),
    JS_NULL_CLASS_SPEC);

void vge::jsapi::ForgetRealmProxies(JS::Realm* aRealm) {
  State().nukedIncoming.erase(aRealm);
}

void vge::jsapi::ForgetCompartmentProxies(JS::Compartment* aCompartment) {
  State().nukedOutgoing.erase(aCompartment);
}
