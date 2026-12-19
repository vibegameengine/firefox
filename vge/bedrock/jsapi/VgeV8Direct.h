#ifndef vge_bedrock_jsapi_VgeV8Direct_h
#define vge_bedrock_jsapi_VgeV8Direct_h

#include <cmath>
#include <stdint.h>

#include <type_traits>

#include "VgeJsInternal.h"
#include "js/TracingAPI.h"
#include "v8-fast-api-calls.h"
#include "v8-vge.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/BufferSourceView.h"
#include "mozilla/dom/DOMJSClass.h"
#include "mozilla/dom/DOMString.h"
#include "mozilla/dom/Exceptions.h"
#include "mozilla/FloatingPoint.h"
#include "mozilla/Latin1.h"
#include "nsAtom.h"
#include "nsString.h"

namespace mozilla::dom {
struct AtomStringConverter;
namespace binding_detail {
void V8DirectHTMLConstructor(
    const v8::FunctionCallbackInfo<v8::Value>& aInfo,
    constructors::id::ID aConstructorId, prototypes::id::ID aProtoId,
    CreateInterfaceObjectsMethod aCreator);
}
}

namespace vge::jsapi {

using DirectInfo = v8::FunctionCallbackInfo<v8::Value>;

class LazyContext {
 public:
  explicit LazyContext(v8::Isolate* aIsolate) : mIsolate(aIsolate) {}
  operator v8::Local<v8::Context>() {
    if (mCtx.IsEmpty()) {
      mCtx = mIsolate->GetCurrentContext();
    }
    return mCtx;
  }

 private:
  v8::Isolate* mIsolate;
  v8::Local<v8::Context> mCtx;
};

inline JSPrincipals* DirectCurrentRealmPrincipals(v8::Isolate* aIsolate) {
  v8::HandleScope scope(aIsolate);
  JSContext* cx = CurrentContext();
  JS::Realm* realm = RealmOfV8Context(cx, aIsolate->GetCurrentContext());
  return realm ? JS::GetRealmPrincipals(realm) : nullptr;
}

void DirectSlowPath(const DirectInfo& aInfo);
JS_PUBLIC_API void* CreateDOMReflectorV8Unforgeable(
    JSContext* aCx, const JSClass* aClass, JS::Handle<JSObject*> aProto,
    void* aNative, JS::Handle<JSObject*> aUnforgeableHolder);
void DirectCountGeneral(const DirectInfo& aInfo);
bool DirectNewTargetIsCallee(const DirectInfo& aInfo);
JSFunction* NewDirectConstructor(JSContext* aCx, JSNative aNative,
                                 JS::Handle<JSObject*> aProto, unsigned aNargs,
                                 jsid aName,
                                 void (*aDirect)(const DirectInfo&));
void DirectThrowPending(JSContext* aCx);
JS::Realm* DirectRealm(const DirectInfo& aInfo);
ObjectCell* CalleeCell(JSContext* aCx, const DirectInfo& aInfo);
v8::Local<v8::String> DirectName(JSContext* aCx, const DirectKey& aKey);
bool DirectPlainObject(JS::Realm* aRealm, v8::Local<v8::Value> aValue,
                       v8::Local<v8::Object>* aOut);
bool DirectReadMembers(JSContext* aCx, v8::Local<v8::Context> aCtx,
                       v8::Local<v8::Object> aObject, const DirectKey* aKeys,
                       size_t aCount, v8::Local<v8::Value>* aValues);
bool DirectPlainArray(JSContext* aCx, JS::Realm* aRealm,
                      v8::Local<v8::Context> aCtx, v8::Local<v8::Value> aValue,
                      v8::Local<v8::Array>* aOut);
bool DirectTableIterator(JSContext* aCx, v8::Local<v8::Object> aTable,
                         bool aMap, int aKind, v8::Local<v8::Value>* aOut);
bool DirectTableForEach(JSContext* aCx, v8::Local<v8::Object> aTable,
                        bool aMap, v8::Local<v8::Value> aCallback,
                        v8::Local<v8::Value> aThisArg,
                        v8::Local<v8::Value> aOwner);

struct DirectPresence : mozilla::dom::MaybeEmptyDictionaryBase {
  static void Mark(mozilla::dom::MaybeEmptyDictionaryBase& aDictionary) {
    aDictionary.*(&DirectPresence::mIsAnyMemberPresent) = true;
  }
};

inline void DirectMarkPresent(mozilla::dom::MaybeEmptyDictionaryBase& aDictionary) {
  DirectPresence::Mark(aDictionary);
}

inline ObjectCell* DirectCell(v8::Isolate* aIsolate,
                              v8::Local<v8::Value> aValue) {
  if (!aValue->IsObject()) {
    return nullptr;
  }
  v8::Local<v8::Object> object = aValue.As<v8::Object>();
  if (!object->IsApiWrapper()) {
    return nullptr;
  }
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(aIsolate, object);
  if (!anchor) {
    return nullptr;
  }
  ObjectCell* cell = anchor->Cell();
  if (!cell) {
    cell = EnsureAnchorCell(anchor, "cell-demand-direct-cell");
    if (!cell) {
      return nullptr;
    }
  }
  if (!cell->shape->isProxy) {
    return cell;
  }
  v8::Local<v8::Value> inner = v8::InnerGlobalOfProxy(aIsolate, object);
  if (inner.IsEmpty() || !inner->IsObject()) {
    return cell;
  }
  Anchor* window = v8::Object::Unwrap<kAnchorTag, Anchor>(
      aIsolate, inner.As<v8::Object>());
  return window ? window->Cell() : cell;
}

enum class DirectFields { Found, Mismatch, Unknown };

inline void* ReflectorNative(ObjectCell* aCell) {
  const JS::Value& native =
      aCell->shape->isProxy
          ? aCell->proxyData()->values()->reservedSlots[DOM_OBJECT_SLOT]
          : aCell->slots()[DOM_OBJECT_SLOT];
  return native.isUndefined() ? nullptr : native.toPrivate();
}

inline bool DirectForeignGlobalRealm(v8::Isolate* aIsolate,
                                     JS::Realm* aRealm) {
  v8::HandleScope scope(aIsolate);
  JS::Realm* current =
      RealmOfV8Context(CurrentContext(), aIsolate->GetCurrentContext());
  const bool foreign = !aRealm || !current ||
                       JS::GetCompartmentForRealm(aRealm) !=
                           JS::GetCompartmentForRealm(current);
  if (foreign) {
    DirectCountPath("argument-foreign-global");
  }
  return foreign;
}

inline bool DirectForeignGlobal(v8::Isolate* aIsolate,
                                const ObjectCell* aCell) {
  if (!(aCell->shape->base.clasp->flags & JSCLASS_IS_GLOBAL)) {
    return false;
  }
  return DirectForeignGlobalRealm(aIsolate, aCell->shape->base.realm);
}

inline bool DirectForeignGlobalValue(v8::Isolate* aIsolate,
                                     v8::Local<v8::Value> aValue) {
  if (!aValue->IsObject()) {
    return false;
  }
  v8::Local<v8::Object> object = aValue.As<v8::Object>();
  if (!object->IsApiWrapper()) {
    return false;
  }
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(aIsolate, object);
  if (!anchor) {
    return false;
  }
  if (Shape* shape = anchor->ReflectorShape()) {
    const JSClass* clasp = shape->base.clasp;
    return clasp->isDOMClass() && (clasp->flags & JSCLASS_IS_GLOBAL) &&
           DirectForeignGlobalRealm(aIsolate, shape->base.realm);
  }
  ObjectCell* cell = DirectCell(aIsolate, aValue);
  return cell && cell->shape->base.clasp->isDOMClass() &&
         DirectForeignGlobal(aIsolate, cell);
}

MOZ_ALWAYS_INLINE DirectFields DirectReflectorFields(v8::Isolate* aIsolate,
                                                     v8::Local<v8::Object> aObject,
                                                     uint32_t aProtoID, uint32_t aDepth,
                                                     void** aNative,
                                                     ObjectCell** aCell) {
  if (!aObject->IsApiWrapper()) {
    return DirectFields::Unknown;
  }
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(aIsolate, aObject);
  if (!anchor) {
    return DirectFields::Unknown;
  }
  if (Shape* shape = anchor->ReflectorShape()) {
    const JSClass* clasp = shape->base.clasp;
    if (!clasp->isDOMClass()) {
      return DirectFields::Unknown;
    }
    if (uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                     ->mInterfaceChain[aDepth]) != aProtoID ||
        ((clasp->flags & JSCLASS_IS_GLOBAL) &&
         DirectForeignGlobalRealm(aIsolate, shape->base.realm))) {
      return DirectFields::Mismatch;
    }
    const JS::Value& native = anchor->Slots()[DOM_OBJECT_SLOT];
    if (!native.isDouble()) {
      return DirectFields::Unknown;
    }
    *aNative = native.toPrivate();
    if (aCell) {
      *aCell = EnsureAnchorCell(anchor, "cell-demand-this");
    }
    return DirectFields::Found;
  }
  ObjectCell* cell = anchor->Cell();
  if (!cell) {
    return DirectFields::Unknown;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!clasp->isDOMClass()) {
    return DirectFields::Unknown;
  }
  if (uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                   ->mInterfaceChain[aDepth]) != aProtoID ||
      DirectForeignGlobal(aIsolate, cell)) {
    return DirectFields::Mismatch;
  }
  void* native = ReflectorNative(cell);
  if (!native) {
    return DirectFields::Unknown;
  }
  *aNative = native;
  if (aCell) {
    *aCell = cell;
  }
  return DirectFields::Found;
}

inline void* DirectUnwrap(v8::Isolate* aIsolate, v8::Local<v8::Value> aValue,
                          uint32_t aProtoID, uint32_t aDepth) {
  if (!aValue->IsObject()) {
    return nullptr;
  }
  void* fieldNative = nullptr;
  switch (DirectReflectorFields(aIsolate, aValue.As<v8::Object>(), aProtoID,
                                aDepth, &fieldNative, nullptr)) {
    case DirectFields::Found:
      return fieldNative;
    case DirectFields::Mismatch:
      return nullptr;
    case DirectFields::Unknown:
      break;
  }
  ObjectCell* cell = DirectCell(aIsolate, aValue);
  if (!cell) {
    return nullptr;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!clasp->isDOMClass() && cell->shape->isProxy &&
      js::IsWrapper(cell->asObject())) {
    DirectCountPath("argument-unwrap-wrapper");
    JSObject* inner = js::CheckedUnwrapDynamic(cell->asObject(),
                                               CurrentContext(), false);
    if (!inner) {
      return nullptr;
    }
    cell = ObjectCell::from(inner);
    clasp = cell->shape->base.clasp;
  }
  if (!clasp->isDOMClass() || DirectForeignGlobal(aIsolate, cell)) {
    return nullptr;
  }
  const mozilla::dom::DOMJSClass* domClass =
      mozilla::dom::DOMJSClass::FromJSClass(clasp);
  if (uint32_t(domClass->mInterfaceChain[aDepth]) != aProtoID) {
    return nullptr;
  }
  return ReflectorNative(cell);
}

inline void* DirectFastUnwrapThis(v8::Isolate* aIsolate,
                                  v8::Local<v8::Object> aReceiver,
                                  uint32_t aProtoID, uint32_t aDepth) {
  if (aReceiver.IsEmpty() || !aReceiver->IsApiWrapper()) {
    return nullptr;
  }
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(aIsolate, aReceiver);
  if (!anchor) {
    return nullptr;
  }
  v8::Local<v8::Context> curCtx = aIsolate->GetCurrentContext();
  JS::Realm* curRealm =
      curCtx.IsEmpty()
          ? nullptr
          : static_cast<JS::Realm*>(curCtx->GetAlignedPointerFromEmbedderData(
                kRealmEmbedderIndex, kRealmEmbedderTag));
  if (Shape* shape = anchor->ReflectorShape()) {
    if (!curRealm || !shape->base.realm ||
        shape->base.realm->compartment() != curRealm->compartment()) {
      return nullptr;
    }
    const JSClass* clasp = shape->base.clasp;
    if (!clasp->isDOMClass() ||
        uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                     ->mInterfaceChain[aDepth]) != aProtoID) {
      return nullptr;
    }
    const JS::Value& native = anchor->Slots()[DOM_OBJECT_SLOT];
    return native.isDouble() ? native.toPrivate() : nullptr;
  }
  ObjectCell* cell = anchor->Cell();
  if (!cell) {
    return nullptr;
  }
  if (!curRealm || !cell->shape->base.realm ||
      cell->shape->base.realm->compartment() != curRealm->compartment()) {
    return nullptr;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!clasp->isDOMClass() ||
      uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                   ->mInterfaceChain[aDepth]) != aProtoID) {
    return nullptr;
  }
  return ReflectorNative(cell);
}

inline void DirectFastThrowWrongThis(v8::Isolate* aIsolate,
                                     const char* aLabel) {
  v8::HandleScope scope(aIsolate);
  v8::Local<v8::String> msg;
  if (v8::String::NewFromUtf8(
          aIsolate, aLabel ? aLabel : "Illegal invocation")
          .ToLocal(&msg)) {
    aIsolate->ThrowException(v8::Exception::TypeError(msg));
  }
}

inline void DirectFastThrowNonFinite(v8::Isolate* aIsolate,
                                     const char* aLabel) {
  v8::HandleScope scope(aIsolate);
  v8::Local<v8::String> msg;
  if (v8::String::NewFromUtf8(
          aIsolate, aLabel ? aLabel : "Value is not finite")
          .ToLocal(&msg)) {
    aIsolate->ThrowException(v8::Exception::TypeError(msg));
  }
}

inline void DirectAssignFastOneByteString(const v8::FastOneByteString& aSrc,
                                          nsAString& aOut) {
  aOut.SetLength(aSrc.length);
  if (aSrc.length > 0) {
    mozilla::ConvertLatin1toUtf16(
        mozilla::Span<const char>(aSrc.data, aSrc.length),
        mozilla::Span<char16_t>(aOut.BeginWriting(), aSrc.length));
  }
}

inline void DirectAssignFastOneByteToUTF8String(
    const v8::FastOneByteString& aSrc, nsACString& aOut) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(aSrc.data);
  uint32_t len = aSrc.length;
  uint32_t nonAscii = 0;
  for (uint32_t i = 0; i < len; i++) {
    nonAscii += (p[i] >> 7);
  }
  if (nonAscii == 0) [[likely]] {
    aOut.Assign(aSrc.data, len);
    return;
  }
  aOut.SetLength(len + nonAscii);
  char* dst = aOut.BeginWriting();
  for (uint32_t i = 0; i < len; i++) {
    uint8_t b = p[i];
    if (b < 0x80) {
      *dst++ = char(b);
    } else {
      *dst++ = char(0xC0 | (b >> 6));
      *dst++ = char(0x80 | (b & 0x3F));
    }
  }
}

inline void* DirectFastUnwrapArg(v8::Isolate* aIsolate,
                                 v8::Local<v8::Value> aValue,
                                 uint32_t aProtoID, uint32_t aDepth) {
  if (aValue.IsEmpty() || !aValue->IsObject()) {
    return nullptr;
  }
  v8::Local<v8::Object> obj = aValue.As<v8::Object>();
  if (void* fast = DirectFastUnwrapThis(aIsolate, obj, aProtoID, aDepth)) {
    return fast;
  }
  return DirectUnwrap(aIsolate, aValue, aProtoID, aDepth);
}

MOZ_ALWAYS_INLINE void* DirectUnwrapThis(const DirectInfo& aInfo, uint32_t aProtoID,
                                         uint32_t aDepth, bool aGlobal,
                                         JSObject** aThisObject) {
  v8::Local<v8::Value> thisValue = aInfo.This();
  if (!aGlobal && thisValue->IsObject()) {
    void* fieldNative = nullptr;
    ObjectCell* fieldCell = nullptr;
    switch (DirectReflectorFields(aInfo.GetIsolate(),
                                  thisValue.As<v8::Object>(), aProtoID, aDepth,
                                  &fieldNative,
                                  aThisObject ? &fieldCell : nullptr)) {
      case DirectFields::Found:
        if (!aThisObject) {
          return fieldNative;
        }
        if (fieldCell) {
          NoteCellDemandOf(fieldCell, "cell-demand-this");
          *aThisObject = fieldCell->asObject();
          return fieldNative;
        }
        break;
      case DirectFields::Mismatch:
        return nullptr;
      case DirectFields::Unknown:
        break;
    }
  }
  ObjectCell* cell = nullptr;
  if (thisValue->IsObject()) {
    cell = DirectCell(aInfo.GetIsolate(), thisValue);
  } else if (aGlobal && (thisValue->IsUndefined() || thisValue->IsNull())) {
    JS::Realm* realm = DirectRealm(aInfo);
    cell = realm->global ? ObjectCell::from(realm->global) : nullptr;
  }
  if (!cell) {
    return nullptr;
  }
  if (aGlobal && cell->shape->base.realm != DirectRealm(aInfo)) {
    return nullptr;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!clasp->isDOMClass()) {
    return nullptr;
  }
  const mozilla::dom::DOMJSClass* domClass =
      mozilla::dom::DOMJSClass::FromJSClass(clasp);
  if (uint32_t(domClass->mInterfaceChain[aDepth]) != aProtoID) {
    return nullptr;
  }
  const JS::Value& native = cell->shape->isProxy
                                ? cell->proxyData()->values()->reservedSlots[DOM_OBJECT_SLOT]
                                : cell->slots()[DOM_OBJECT_SLOT];
  if (native.isUndefined()) {
    return nullptr;
  }
  if (aThisObject) {
    NoteCellDemandOf(cell, "cell-demand-this");
    *aThisObject = cell->asObject();
  }
  return native.toPrivate();
}

class DirectCallArgs {
 public:
  DirectCallArgs(JSContext* aCx, const DirectInfo& aInfo, JSObject* aThisObject)
      : mCx(aCx), mInfo(aInfo), mThisObject(aThisObject), mVp(aCx) {}
  bool Init() {
    mArgc = unsigned(mInfo.Length());
    if (!mVp.resize(2 + mArgc)) {
      JS_ReportOutOfMemory(mCx);
      return false;
    }
    ObjectCell* callee = CalleeCell(mCx, mInfo);
    if (!callee) {
      JS_ReportOutOfMemory(mCx);
      return false;
    }
    mVp[0].setObject(*callee->asObject());
    mVp[1].setObject(*mThisObject);
    for (unsigned i = 0; i < mArgc; i++) {
      mVp[2 + i].set(ValueFromV8(mCx, mInfo[int(i)]));
    }
    return true;
  }
  JS::CallArgs Args() { return JS::CallArgsFromVp(mArgc, mVp.begin()); }

 private:
  JSContext* mCx;
  const DirectInfo& mInfo;
  JSObject* mThisObject;
  JS::RootedValueVector mVp;
  unsigned mArgc = 0;
};

inline bool DirectSlotIsUndefined(const DirectInfo& aInfo, uint32_t aProtoID,
                                  uint32_t aDepth, size_t aSlot) {
  v8::Local<v8::Value> thisValue = aInfo.This();
  if (!thisValue->IsObject()) {
    return false;
  }
  v8::Local<v8::Object> object = thisValue.As<v8::Object>();
  if (object->IsApiWrapper()) {
    if (Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(
            aInfo.GetIsolate(), object)) {
      if (Shape* shape = anchor->ReflectorShape()) {
        if (shape->isProxy) {
          return false;
        }
        const JSClass* clasp = shape->base.clasp;
        if (!clasp->isDOMClass() ||
            uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                         ->mInterfaceChain[aDepth]) != aProtoID) {
          return false;
        }
        return aSlot < shape->reservedSlots &&
               anchor->Slots()[aSlot].isUndefined();
      }
    }
  }
  return false;
}

template <typename T, typename Array>
inline bool DirectReadInterfaceArray(const DirectInfo& aInfo,
                                     v8::Local<v8::Value> aValue,
                                     uint32_t aProtoID, uint32_t aDepth,
                                     Array& aOut) {
  v8::Isolate* isolate = aInfo.GetIsolate();
  v8::Local<v8::Context> ctx = isolate->GetCurrentContext();
  v8::Local<v8::Array> array;
  if (!DirectPlainArray(CurrentContext(), DirectRealm(aInfo), ctx, aValue,
                        &array)) {
    return false;
  }
  if (!aOut.SetCapacity(array->Length(), mozilla::fallible)) {
    return false;
  }
  struct State {
    v8::Isolate* isolate;
    uint32_t protoID;
    uint32_t depth;
    Array* out;
    bool ok;
  } state{isolate, aProtoID, aDepth, &aOut, true};
  v8::vge::FastArrayResult result = v8::vge::IterateFastArray(
      ctx, array,
      [](uint32_t, v8::Local<v8::Value> aElement,
         void* aData) -> v8::Array::CallbackResult {
        State* st = static_cast<State*>(aData);
        void* raw =
            DirectUnwrap(st->isolate, aElement, st->protoID, st->depth);
        if (!raw) {
          st->ok = false;
          return v8::Array::CallbackResult::kBreak;
        }
        if (!st->out->AppendElement(static_cast<T*>(raw), mozilla::fallible)) {
          st->ok = false;
          return v8::Array::CallbackResult::kBreak;
        }
        return v8::Array::CallbackResult::kContinue;
      },
      &state);
  return result == v8::vge::FastArrayResult::kFinished && state.ok;
}

inline bool DirectCachedSlot(const DirectInfo& aInfo, uint32_t aProtoID,
                             uint32_t aDepth, size_t aSlot, JS::Value* aOut) {
  v8::Local<v8::Value> thisValue = aInfo.This();
  ObjectCell* cell = nullptr;
  if (thisValue->IsObject()) {
    v8::Local<v8::Object> object = thisValue.As<v8::Object>();
    if (object->IsApiWrapper()) {
      if (Anchor* anchor =
              v8::Object::Unwrap<kAnchorTag, Anchor>(aInfo.GetIsolate(), object)) {
        if (Shape* shape = anchor->ReflectorShape()) {
          if (shape->isProxy) {
            return false;
          }
          const JSClass* clasp = shape->base.clasp;
          if (!clasp->isDOMClass() ||
              uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                           ->mInterfaceChain[aDepth]) != aProtoID ||
              shape->base.realm != DirectRealm(aInfo)) {
            return false;
          }
          if (aSlot >= shape->reservedSlots) {
            return false;
          }
          *aOut = anchor->Slots()[aSlot];
          return !aOut->isUndefined();
        }
      }
    }
    cell = DirectCell(aInfo.GetIsolate(), thisValue);
  } else if (thisValue->IsNullOrUndefined()) {
    JS::Realm* realm = DirectRealm(aInfo);
    cell = realm && realm->global ? ObjectCell::from(realm->global) : nullptr;
  }
  if (!cell || cell->shape->isProxy) {
    return false;
  }
  const JSClass* clasp = cell->shape->base.clasp;
  if (!clasp->isDOMClass() ||
      uint32_t(mozilla::dom::DOMJSClass::FromJSClass(clasp)
                   ->mInterfaceChain[aDepth]) != aProtoID ||
      cell->shape->base.realm != DirectRealm(aInfo)) {
    return false;
  }
  *aOut = JS::GetNativeObjectReservedSlot(cell->asObject(), aSlot);
  return !aOut->isUndefined();
}

inline bool DirectSameRealm(const DirectInfo& aInfo, JSObject* aObject) {
  ObjectCell* cell = ObjectCell::from(aObject);
  return !cell->shape->isProxy && cell->shape->base.realm == DirectRealm(aInfo);
}

inline v8::Local<v8::Object> DirectCollectionTable(JSContext* aCx,
                                                   JSObject* aThis,
                                                   size_t aSlot, bool aMap,
                                                   bool* aCreated) {
  JS::Value slot = JS::GetReservedSlot(aThis, aSlot);
  if (!slot.isUndefined()) {
    *aCreated = false;
    return ToV8(aCx, &slot.toObject());
  }
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Object> table =
      aMap ? v8::Local<v8::Object>(v8::Map::New(isolate))
           : v8::Local<v8::Object>(v8::Set::New(isolate));
  JS::SetReservedSlot(aThis, aSlot, JS::ObjectValue(*ObjectFromV8(aCx, table)));
  *aCreated = true;
  return table;
}

inline v8::MaybeLocal<v8::String> DirectNewV8String(v8::Isolate* aIsolate,
                                                    const char16_t* aChars,
                                                    uint32_t aLen) {
  if (aLen == 0) {
    return v8::String::Empty(aIsolate);
  }
  return v8::vge::NewStringFromUtf16Compress(
      aIsolate, reinterpret_cast<const uint16_t*>(aChars), aLen);
}

inline bool DirectToV8Value(JSContext* aCx, const nsAString& aValue,
                            v8::Local<v8::Value>* aOut) {
  v8::Local<v8::String> string;
  if (!DirectNewV8String(aCx->isolate, aValue.BeginReading(), aValue.Length())
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx);
    return false;
  }
  *aOut = string;
  return true;
}

inline bool DirectToV8Value(JSContext* aCx, const nsACString& aValue,
                            v8::Local<v8::Value>* aOut) {
  v8::Local<v8::String> string;
  if (!v8::String::NewFromUtf8(aCx->isolate, aValue.BeginReading(),
                               v8::NewStringType::kNormal, int(aValue.Length()))
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx);
    return false;
  }
  *aOut = string;
  return true;
}

inline bool DirectByteStringToV8(JSContext* aCx, const nsACString& aValue,
                                 v8::Local<v8::Value>* aOut) {
  v8::Local<v8::String> string;
  if (!v8::String::NewFromOneByte(
           aCx->isolate, reinterpret_cast<const uint8_t*>(aValue.BeginReading()),
           v8::NewStringType::kNormal, int(aValue.Length()))
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx);
    return false;
  }
  *aOut = string;
  return true;
}

template <typename Enum>
bool DirectEnumToV8(JSContext* aCx, Enum aValue, v8::Local<v8::Value>* aOut) {
  const nsLiteralCString& name = mozilla::dom::GetEnumString(aValue);
  v8::Local<v8::String> string;
  if (!v8::String::NewFromOneByte(
           aCx->isolate, reinterpret_cast<const uint8_t*>(name.BeginReading()),
           v8::NewStringType::kInternalized, int(name.Length()))
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx);
    return false;
  }
  *aOut = string;
  return true;
}

inline v8::Local<v8::Object> DirectReflectorObject(JSContext* aCx,
                                                   JSObject* aReflector) {
  ObjectCell* cell = ObjectCell::from(aReflector);
  if (IsCompactCell(cell)) {
    return CompactAnchor(cell)->Wrapper().Get(aCx->isolate);
  }
  const CellTail& tail = cell->tail();
  if (tail.anchor) {
    return tail.anchor->Wrapper().Get(aCx->isolate);
  }
  return ToV8(aCx, aReflector);
}

template <typename T>
T* DirectRawPointer(T* aPointer) {
  return aPointer;
}

template <typename T>
T* DirectRawPointer(const RefPtr<T>& aPointer) {
  return aPointer.get();
}

template <typename T>
T* DirectRawPointer(const nsCOMPtr<T>& aPointer) {
  return aPointer.get();
}

template <typename T>
T* DirectRawPointer(const mozilla::OwningNonNull<T>& aPointer) {
  return aPointer.get();
}

template <typename T>
T* DirectRawPointer(const mozilla::dom::NonNull<T>& aPointer) {
  return static_cast<T*>(aPointer);
}

template <typename T,
          std::enable_if_t<std::is_base_of_v<nsWrapperCache, T>, int> = 0>
T* DirectRawPointer(const T& aObject) {
  return const_cast<T*>(&aObject);
}

template <typename P>
bool DirectReflectorToV8(JSContext* aCx, const P& aPointer,
                         v8::Local<v8::Value>* aOut) {
  auto* object = DirectRawPointer(aPointer);
  using T = std::remove_cv_t<std::remove_pointer_t<decltype(object)>>;
  static_assert(std::is_base_of_v<nsWrapperCache, T>,
                "only wrapper-cached interfaces have a native reflector path");
  if (object->WrapperIsAnchor()) {
    Anchor* anchor = static_cast<Anchor*>(object->WrapperAnchor());
    if (Shape* shape = anchor->ReflectorShape()) {
      if (!(shape->base.clasp->flags & JSCLASS_IS_GLOBAL) &&
          !anchor->Wrapper().IsEmpty() &&
          JS::GetCompartmentForRealm(shape->base.realm) ==
              js::GetContextCompartment(aCx)) {
        if (anchor->IsGray() || aCx->zone()->needsMarkingBarrier()) {
          AnchorExposeToActiveJS(aCx, anchor);
        }
        *aOut = anchor->Wrapper().Get(aCx->isolate);
        return true;
      }
    }
  } else if constexpr (!mozilla::dom::binding_detail::TypeNeedsOuterization<
                           T>::value) {
    if (!object->HasWrapperMaybeDead()) {
      v8::Local<v8::Object> v8Obj;
      JS::Realm* wrapRealm = nullptr;
      JSObject* reflector = nullptr;
      {
        AutoV8WrapScope wrapScope(static_cast<const nsWrapperCache*>(object),
                                  &v8Obj, &wrapRealm);
        reflector = object->WrapObject(aCx, nullptr);
      }
      if (!v8Obj.IsEmpty()) {
        if (JS::GetCompartmentForRealm(wrapRealm) !=
            js::GetContextCompartment(aCx)) {
          JS::Rooted<JSObject*> wrapped(aCx, object->GetWrapper());
          if (!wrapped || !JS_WrapObject(aCx, &wrapped)) {
            return false;
          }
          *aOut = ToV8(aCx, wrapped.get());
          return true;
        }
        *aOut = v8Obj;
        return true;
      }
      if (!reflector) {
        return false;
      }
      if (JS::GetCompartment(reflector) != js::GetContextCompartment(aCx)) {
        JS::Rooted<JSObject*> wrapped(aCx, reflector);
        if (!JS_WrapObject(aCx, &wrapped)) {
          return false;
        }
        *aOut = ToV8(aCx, wrapped.get());
        return true;
      }
      *aOut = DirectReflectorObject(aCx, reflector);
      return true;
    }
  }
  JSObject* reflector = object->GetWrapper();
  if (!reflector) {
    reflector = object->WrapObject(aCx, nullptr);
    if (!reflector) {
      return false;
    }
  }
  if (JS::GetCompartment(reflector) != js::GetContextCompartment(aCx)) {
    JS::Rooted<JSObject*> wrapped(aCx, reflector);
    if (!JS_WrapObject(aCx, &wrapped)) {
      return false;
    }
    *aOut = ToV8(aCx, wrapped.get());
    return true;
  }
  if constexpr (mozilla::dom::binding_detail::TypeNeedsOuterization<T>::value) {
    *aOut = ToV8(aCx, js::ToWindowProxyIfWindow(reflector));
    return true;
  } else if constexpr (std::is_same_v<T, nsWrapperCache>) {
    if (JS::GetClass(reflector)->flags & JSCLASS_IS_GLOBAL) {
      *aOut = ToV8(aCx, js::ToWindowProxyIfWindow(reflector));
      return true;
    }
  }
  *aOut = DirectReflectorObject(aCx, reflector);
  return true;
}

inline bool DirectReadNewTargetProto(JSContext* aCx, const DirectInfo& aInfo,
                                     v8::Local<v8::Object>* aOutProto) {
  v8::Local<v8::Value> newTarget = aInfo.NewTarget();
  if (!newTarget->IsObject()) {
    return false;
  }
  v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
  static const DirectKey kPrototypeKey("prototype");
  v8::Local<v8::Name> key = DirectName(aCx, kPrototypeKey);
  v8::Local<v8::Value> protoVal;
  v8::TryCatch tc(aCx->isolate);
  if (!newTarget.As<v8::Object>()->GetRealNamedProperty(ctx, key).ToLocal(
          &protoVal) ||
      tc.HasCaught() || !protoVal->IsObject()) {
    return false;
  }
  *aOutProto = protoVal.As<v8::Object>();
  return true;
}

inline bool DirectCanConstruct(const DirectInfo& aInfo) {
  if (!aInfo.IsConstructCall()) {
    return false;
  }
  if (DirectNewTargetIsCallee(aInfo)) {
    return true;
  }
  v8::Local<v8::Object> proto;
  return DirectReadNewTargetProto(CurrentContext(), aInfo, &proto);
}

inline bool DirectApplyNewTargetProto(JSContext* aCx, const DirectInfo& aInfo,
                                      v8::Local<v8::Value> aOut) {
  if (DirectNewTargetIsCallee(aInfo)) {
    return true;
  }
  v8::Local<v8::Object> proto;
  if (!DirectReadNewTargetProto(aCx, aInfo, &proto) || !aOut->IsObject()) {
    return false;
  }
  v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
  return aOut.As<v8::Object>()->SetPrototype(ctx, proto).IsJust();
}

template <typename T>
T* DirectRawPointer(const mozilla::UniquePtr<T>& aPointer) {
  return aPointer.get();
}

template <typename P>
bool DirectNewReflectorToV8(JSContext* aCx, JSObject* aScope, P&& aPointer,
                            v8::Local<v8::Value>* aOut) {
  auto* object = DirectRawPointer(aPointer);
  JS::Rooted<JSObject*> reflector(aCx);
  if (aScope) {
    JS::Rooted<JSObject*> scope(aCx, aScope);
    JSAutoRealm realm(aCx, scope);
    if (!object->WrapObject(aCx, nullptr, &reflector)) {
      return false;
    }
  } else {
    if (!object->WrapObject(aCx, nullptr, &reflector)) {
      return false;
    }
  }
  if constexpr (requires { aPointer.release(); }) {
    static_assert(!std::is_const_v<std::remove_reference_t<P>>,
                  "an owned object must be released to its reflector");
    (void)aPointer.release();
  }
  if (JS::GetCompartment(reflector) != js::GetContextCompartment(aCx) &&
      !JS_WrapObject(aCx, &reflector)) {
    return false;
  }
  *aOut = DirectReflectorObject(aCx, reflector.get());
  return true;
}

template <typename Holder>
bool DirectWindowProxyToV8(JSContext* aCx, const Holder& aHolder,
                           v8::Local<v8::Value>* aOut) {
  auto* context = aHolder.get();
  if (!context) {
    *aOut = v8::Null(aCx->isolate);
    return true;
  }
  JS::Rooted<JSObject*> windowProxy(aCx);
  if (context->IsInProcess()) {
    windowProxy = context->GetWindowProxy();
    if (!windowProxy) {
      auto* window = context->GetDOMWindow();
      if (!window) {
        *aOut = v8::Null(aCx->isolate);
        return true;
      }
      if (!window->EnsureInnerWindow()) {
        return mozilla::dom::Throw(aCx, NS_ERROR_UNEXPECTED);
      }
      windowProxy = context->GetWindowProxy();
    }
  } else if (!GetRemoteOuterWindowProxy(aCx, context, nullptr, &windowProxy)) {
    return false;
  }
  if (!windowProxy) {
    *aOut = v8::Null(aCx->isolate);
    return true;
  }
  if (JS::GetCompartment(windowProxy) != js::GetContextCompartment(aCx) &&
      !JS_WrapObject(aCx, &windowProxy)) {
    return false;
  }
  *aOut = ToV8(aCx, windowProxy.get());
  return true;
}

inline bool DirectStorageToV8(JSContext* aCx, const nsAString& aValue,
                              v8::Local<v8::Value>* aOut) {
  return DirectToV8Value(aCx, aValue, aOut);
}

inline bool DirectStorageToV8(JSContext* aCx, const nsACString& aValue,
                              v8::Local<v8::Value>* aOut) {
  return DirectToV8Value(aCx, aValue, aOut);
}

inline bool DirectStorageToV8(JSContext* aCx, const RefPtr<nsAtom>& aAtom,
                              v8::Local<v8::Value>* aOut) {
  if (aAtom && aAtom->IsStatic()) [[likely]] {
    const void* key = aAtom.get();
    size_t idx = (reinterpret_cast<uintptr_t>(key) >> 4) &
                 (JSRuntime::kStaticAtomCacheSize - 1);
    auto& entry = aCx->runtime->staticAtomCache[idx];
    if (entry.atom == key && !entry.str.IsEmpty()) [[likely]] {
      *aOut = entry.str.Get(aCx->isolate);
      return true;
    }
    v8::Local<v8::String> s;
    if (!DirectNewV8String(aCx->isolate, aAtom->GetUTF16String(),
                           aAtom->GetLength())
             .ToLocal(&s)) {
      JS_ReportOutOfMemory(aCx);
      return false;
    }
    entry.atom = key;
    entry.str.Reset(aCx->isolate, s);
    *aOut = s;
    return true;
  }
  return DirectToV8Value(aCx, nsDependentAtomString(aAtom), aOut);
}

template <typename T>
bool DirectStorageToV8(JSContext* aCx, const RefPtr<T>& aObject,
                       v8::Local<v8::Value>* aOut) {
  return DirectReflectorToV8(aCx, aObject, aOut);
}

inline v8::Local<v8::Value> DirectSpiderMonkeyToV8(JSContext* aCx,
                                                   JSObject* aObj) {
  return ToV8(aCx, aObj);
}

template <typename T>
inline v8::Local<v8::Value> DirectSpiderMonkeyToV8(JSContext* aCx,
                                                   const T& aValue) {
  if constexpr (std::is_convertible_v<const T&, JSObject*>) {
    return ToV8(aCx, static_cast<JSObject*>(aValue));
  } else {
    return ToV8(aCx, aValue.Obj());
  }
}

MOZ_ALWAYS_INLINE JSObject* AnchorGlobalInline(void* aAnchor) {
  Anchor* anchor = static_cast<Anchor*>(aAnchor);
  if (!anchor || anchor->Wrapper().IsEmpty()) {
    return nullptr;
  }
  Shape* shape = anchor->ReflectorShape();
  if (!shape) {
    ObjectCell* cell = anchor->Cell();
    shape = cell ? cell->shape : nullptr;
  }
  return (shape && shape->base.realm) ? shape->base.realm->global : nullptr;
}

template <typename T>
inline JSObject* DirectFindAssociatedGlobal(JSContext* aCx, const T& aParent) {
  auto* raw = mozilla::dom::GetParentPointer(aParent);
  if (raw && mozilla::dom::GetReflectionScope(aParent) ==
                 mozilla::dom::ReflectionScope::Content) {
    nsWrapperCache* cache = mozilla::dom::GetWrapperCache(aParent);
    if (!cache) {
      if constexpr (std::is_same_v<
                        std::remove_cv_t<std::remove_pointer_t<decltype(raw)>>,
                        nsISupports>) {
        CallQueryInterface(raw, &cache);
      }
    }
    if (cache && cache->WrapperIsAnchor()) {
      if (JSObject* global = AnchorGlobalInline(cache->WrapperAnchor())) {
        return global;
      }
    }
  }
  return mozilla::dom::FindAssociatedGlobal(aCx, aParent);
}

inline bool DirectSupportsToV8(JSContext* aCx, nsISupports* aObject,
                               v8::Local<v8::Value>* aOut) {
  if (!aObject) {
    *aOut = v8::Null(aCx->isolate);
    return true;
  }
  nsWrapperCache* cache = nullptr;
  CallQueryInterface(aObject, &cache);
  if (cache) {
    return DirectReflectorToV8(aCx, cache, aOut);
  }
  JS::Rooted<JS::Value> val(aCx);
  if (!mozilla::dom::WrapObject(aCx, aObject, &val)) {
    return false;
  }
  *aOut = ToV8(aCx, val.get());
  return true;
}

template <typename T>
bool DirectStorageToV8(JSContext* aCx, T* aObject, v8::Local<v8::Value>* aOut) {
  return DirectReflectorToV8(aCx, aObject, aOut);
}

template <typename Owner, typename K>
bool DirectStorageKeyToV8(JSContext* aCx, const K& aKey,
                          v8::Local<v8::Value>* aOut) {
  if constexpr (requires { typename Owner::KeyConverter; }) {
    static_assert(std::is_same_v<typename Owner::KeyConverter,
                                 mozilla::dom::AtomStringConverter>,
                  "storage key converter without a native V8 form");
  }
  return DirectStorageToV8(aCx, aKey, aOut);
}

class DirectJSONValue {
 public:
  class Slot {
   public:
    Slot(v8::Isolate* aIsolate, v8::Local<v8::Value>* aValue)
        : mIsolate(aIsolate), mValue(aValue) {}
    template <typename T>
    void Set(v8::Local<T> aValue) const {
      *mValue = aValue;
    }
    void Set(bool aValue) const { *mValue = v8::Boolean::New(mIsolate, aValue); }
    void Set(double aValue) const { *mValue = v8::Number::New(mIsolate, aValue); }
    void Set(int32_t aValue) const { *mValue = v8::Integer::New(mIsolate, aValue); }
    void Set(uint32_t aValue) const {
      *mValue = v8::Integer::NewFromUnsigned(mIsolate, aValue);
    }
    void SetNull() const { *mValue = v8::Null(mIsolate); }
    void SetUndefined() const { *mValue = v8::Undefined(mIsolate); }

   private:
    v8::Isolate* mIsolate;
    v8::Local<v8::Value>* mValue;
  };

  explicit DirectJSONValue(v8::Isolate* aIsolate)
      : mIsolate(aIsolate), mValue(v8::Undefined(aIsolate)) {}
  Slot GetReturnValue() const { return Slot(mIsolate, &mValue); }
  v8::Isolate* GetIsolate() const { return mIsolate; }
  v8::Local<v8::Value> Value() const { return mValue; }

 private:
  v8::Isolate* mIsolate;
  mutable v8::Local<v8::Value> mValue;
};

class DirectFrame {
 public:
  explicit DirectFrame(const DirectInfo& aInfo)
      : mCx(CurrentContext()), mOld(mCx->realm()) {
    JS::Realm* realm =
        RealmOfV8Context(mCx, mCx->isolate->GetCurrentContext());
    if (realm && realm != mOld) {
      mEnteredRealm = realm;
      mCx->enterCurrentV8Realm(realm);
    }
  }
  ~DirectFrame() {
    if (mEnteredRealm) {
      mCx->leaveCurrentV8Realm(mEnteredRealm, mOld);
    }
  }
  JSContext* cx() const { return mCx; }

 private:
  JSContext* mCx;
  JS::Realm* mOld;
  JS::Realm* mEnteredRealm = nullptr;
};

template <typename ErrorT>
inline void DirectThrowErrorResult(JSContext* aCx, const DirectInfo& aInfo,
                                   ErrorT& aRv, const char* aContext) {
  if (aCx) {
    aRv.ThrowDirect(aCx, aContext);
    return;
  }
  DirectFrame frame(aInfo);
  aRv.ThrowDirect(frame.cx(), aContext);
}

template <typename ErrorT>
inline void DirectThrowErrorResult(JSContext* aCx, const DirectJSONValue&,
                                   ErrorT& aRv, const char* aContext) {
  aRv.ThrowDirect(aCx ? aCx : CurrentContext(), aContext);
}

inline void DirectAssignString(v8::Isolate* aIsolate,
                               v8::Local<v8::Value> aValue, nsAString& aOut) {
  v8::Local<v8::String> string = aValue.As<v8::String>();
  const uint8_t* flat = nullptr;
  uint32_t flatLen = 0;
  if (v8::vge::TryGetFlatOneByteSpan(string, &flat, &flatLen)) [[likely]] {
    if (flatLen == 0) {
      aOut.Truncate();
      return;
    }
    aOut.SetLength(flatLen);
    mozilla::ConvertLatin1toUtf16(
        mozilla::Span<const char>(reinterpret_cast<const char*>(flat), flatLen),
        mozilla::Span<char16_t>(aOut.BeginWriting(), flatLen));
    return;
  }
  int length = string->Length();
  if (length == 0) {
    aOut.Truncate();
    return;
  }
  aOut.SetLength(length);
  string->WriteV2(aIsolate, 0, uint32_t(length),
                  reinterpret_cast<uint16_t*>(aOut.BeginWriting()));
}

inline bool DirectFastAssignString(v8::Isolate* aIsolate,
                                   v8::Local<v8::Value> aValue,
                                   nsAString& aOut, bool aNullIsEmpty,
                                   bool aNullable) {
  if (aValue->IsString()) [[likely]] {
    DirectAssignString(aIsolate, aValue, aOut);
    return true;
  }
  if (aValue->IsInt32()) {
    aOut.AppendInt(aValue.As<v8::Int32>()->Value());
    return true;
  }
  if (aValue->IsNull()) {
    if (aNullable) {
      aOut.SetIsVoid(true);
    } else if (aNullIsEmpty) {
      aOut.Truncate();
    } else {
      aOut.AssignLiteral(u"null");
    }
    return true;
  }
  if (aValue->IsUndefined()) {
    if (aNullable) {
      aOut.SetIsVoid(true);
    } else {
      aOut.AssignLiteral(u"undefined");
    }
    return true;
  }
  v8::HandleScope scope(aIsolate);
  v8::Local<v8::String> str;
  if (!aValue->ToString(aIsolate->GetCurrentContext()).ToLocal(&str)) {
    return false;
  }
  DirectAssignString(aIsolate, str, aOut);
  return true;
}

inline void DirectAssignUTF8String(v8::Isolate* aIsolate,
                                   v8::Local<v8::Value> aValue,
                                   nsACString& aOut) {
  v8::Local<v8::String> string = aValue.As<v8::String>();
  size_t length = string->Utf8LengthV2(aIsolate);
  aOut.SetLength(length);
  string->WriteUtf8V2(aIsolate, aOut.BeginWriting(), length,
                      v8::String::WriteFlags::kReplaceInvalidUtf8);
}

template <typename Info>
inline bool DirectReturnUTF8String(JSContext* aCx, const Info& aInfo,
                                   const nsACString& aValue, bool aNullable) {
  if (aNullable && aValue.IsVoid()) {
    aInfo.GetReturnValue().SetNull();
    return true;
  }
  v8::Local<v8::String> string;
  if (!v8::String::NewFromUtf8(aInfo.GetIsolate(), aValue.BeginReading(),
                               v8::NewStringType::kNormal, int(aValue.Length()))
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx ? aCx : CurrentContext());
    return false;
  }
  aInfo.GetReturnValue().Set(string);
  return true;
}

template <typename Info>
inline bool DirectReturnUTF8String(const Info& aInfo, const nsACString& aValue,
                                   bool aNullable) {
  return DirectReturnUTF8String(nullptr, aInfo, aValue, aNullable);
}

inline bool DirectIsByteString(v8::Local<v8::Value> aValue) {
  return aValue->IsString() && aValue.As<v8::String>()->ContainsOnlyOneByte();
}

inline void DirectAssignByteString(v8::Isolate* aIsolate,
                                   v8::Local<v8::Value> aValue,
                                   nsACString& aOut) {
  v8::Local<v8::String> string = aValue.As<v8::String>();
  uint32_t length = uint32_t(string->Length());
  aOut.SetLength(length);
  string->WriteOneByteV2(aIsolate, 0, length,
                         reinterpret_cast<uint8_t*>(aOut.BeginWriting()));
}

template <typename Info>
inline bool DirectReturnByteString(JSContext* aCx, const Info& aInfo,
                                   const nsACString& aValue, bool aNullable) {
  if (aNullable && aValue.IsVoid()) {
    aInfo.GetReturnValue().SetNull();
    return true;
  }
  v8::Local<v8::String> string;
  if (!v8::String::NewFromOneByte(
           aInfo.GetIsolate(),
           reinterpret_cast<const uint8_t*>(aValue.BeginReading()),
           v8::NewStringType::kNormal, int(aValue.Length()))
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx ? aCx : CurrentContext());
    return false;
  }
  aInfo.GetReturnValue().Set(string);
  return true;
}

template <typename Info>
inline bool DirectReturnByteString(const Info& aInfo, const nsACString& aValue,
                                   bool aNullable) {
  return DirectReturnByteString(nullptr, aInfo, aValue, aNullable);
}

template <typename Info>
inline bool DirectReturnString(JSContext* aCx, const Info& aInfo,
                               const nsAString& aValue, bool aNullable) {
  if (aNullable && aValue.IsVoid()) {
    aInfo.GetReturnValue().SetNull();
    return true;
  }
  v8::Local<v8::String> string;
  if (!DirectNewV8String(aInfo.GetIsolate(), aValue.BeginReading(),
                         aValue.Length())
           .ToLocal(&string)) {
    JS_ReportOutOfMemory(aCx ? aCx : CurrentContext());
    return false;
  }
  aInfo.GetReturnValue().Set(string);
  return true;
}

template <typename Info>
inline bool DirectReturnString(const Info& aInfo, const nsAString& aValue,
                               bool aNullable) {
  return DirectReturnString(nullptr, aInfo, aValue, aNullable);
}

inline bool DirectFitsInt32(v8::Local<v8::Value> aValue, int32_t aMin,
                            int32_t aMax) {
  if (!aValue->IsInt32()) {
    return false;
  }
  int32_t value = aValue.As<v8::Int32>()->Value();
  return value >= aMin && value <= aMax;
}

inline bool DirectIsFiniteDouble(v8::Local<v8::Value> aValue) {
  return aValue->IsNumber() &&
         std::isfinite(aValue.As<v8::Number>()->Value());
}

inline bool DirectIsFiniteFloat(v8::Local<v8::Value> aValue) {
  return aValue->IsNumber() &&
         std::isfinite(float(aValue.As<v8::Number>()->Value()));
}

inline bool DirectPresent(const DirectInfo& aInfo, int aIndex) {
  return aInfo.Length() > aIndex && !aInfo[aIndex]->IsUndefined();
}

inline bool DirectInEnforcedRange(v8::Local<v8::Value> aValue, double aMin,
                                  double aMax) {
  if (!aValue->IsNumber()) {
    return false;
  }
  double value = aValue.As<v8::Number>()->Value();
  if (!std::isfinite(value)) {
    return false;
  }
  value = std::trunc(value);
  return value >= aMin && value <= aMax;
}

inline uint64_t DirectToUint64(v8::Local<v8::Value> aValue) {
  constexpr double kTwoTo64 = 18446744073709551616.0;
  double value = aValue.As<v8::Number>()->Value();
  if (!std::isfinite(value)) {
    return 0;
  }
  double wrapped = std::fmod(std::trunc(value), kTwoTo64);
  if (wrapped < 0) {
    wrapped += kTwoTo64;
  }
  return wrapped >= kTwoTo64 ? 0 : uint64_t(wrapped);
}

inline int64_t DirectToInt64(v8::Local<v8::Value> aValue) {
  return int64_t(DirectToUint64(aValue));
}

inline double DirectEnforcedValue(v8::Local<v8::Value> aValue) {
  double value = std::trunc(aValue.As<v8::Number>()->Value());
  return value == 0 ? 0 : value;
}

inline bool DirectViewUsable(v8::Local<v8::Value> aValue, bool aAllowShared,
                             bool aAllowLarge) {
  constexpr size_t kLarge = size_t(INT32_MAX);
  if (aValue->IsArrayBufferView()) {
    v8::Local<v8::ArrayBufferView> view = aValue.As<v8::ArrayBufferView>();
    if (!view->HasBuffer()) {
      return true;
    }
    v8::Local<v8::ArrayBuffer> buffer = view->Buffer();
    if (buffer->WasDetached() || buffer->IsResizableByUserJavaScript() ||
        (!aAllowShared && buffer->IsSharedArrayBuffer())) {
      return false;
    }
    return aAllowLarge || view->ByteLength() <= kLarge;
  }
  if (aValue->IsArrayBuffer()) {
    v8::Local<v8::ArrayBuffer> buffer = aValue.As<v8::ArrayBuffer>();
    return !buffer->WasDetached() && !buffer->IsResizableByUserJavaScript() &&
           (aAllowLarge || buffer->ByteLength() <= kLarge);
  }
  if (aValue->IsSharedArrayBuffer()) {
    v8::Local<v8::SharedArrayBuffer> buffer = aValue.As<v8::SharedArrayBuffer>();
    return aAllowShared && !buffer->GetBackingStore()->IsResizableByUserJavaScript() &&
           (aAllowLarge || buffer->ByteLength() <= kLarge);
  }
  return false;
}

template <typename T, typename Array = nsTArray<T>>
inline bool DirectReadNumberArray(const DirectInfo& aInfo,
                                  v8::Local<v8::Value> aValue,
                                  bool aUnrestricted, Array* aOut) {
  v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
  v8::Local<v8::Array> array;
  if (!DirectPlainArray(CurrentContext(), DirectRealm(aInfo), ctx, aValue,
                        &array)) {
    return false;
  }
  if (aOut && !aOut->SetCapacity(array->Length(), mozilla::fallible)) {
    return false;
  }
  struct State {
    Array* out;
    bool unrestricted;
    bool ok;
  } state{aOut, aUnrestricted, true};
  v8::vge::FastArrayResult result = v8::vge::IterateFastArray(
      ctx, array,
      [](uint32_t, v8::Local<v8::Value> aElement,
         void* aData) -> v8::Array::CallbackResult {
        State* current = static_cast<State*>(aData);
        if (!aElement->IsNumber()) {
          current->ok = false;
          return v8::Array::CallbackResult::kBreak;
        }
        double number = aElement.As<v8::Number>()->Value();
        if (!current->unrestricted && !std::isfinite(double(T(number)))) {
          current->ok = false;
          return v8::Array::CallbackResult::kBreak;
        }
        if (current->out) {
          (void)current->out->AppendElement(T(number), mozilla::fallible);
        }
        return v8::Array::CallbackResult::kContinue;
      },
      &state);
  return result == v8::vge::FastArrayResult::kFinished && state.ok;
}

template <typename T>
inline bool DirectReadNumberArray(const DirectInfo& aInfo,
                                  v8::Local<v8::Value> aValue,
                                  bool aUnrestricted, std::nullptr_t) {
  return DirectReadNumberArray<T, nsTArray<T>>(aInfo, aValue, aUnrestricted,
                                               nullptr);
}

struct DirectBufferSource {
  mozilla::dom::BufferSourceView view;
  uint8_t storage[64];
};

inline size_t DirectElementSize(v8::Local<v8::ArrayBufferView> aView) {
  if (aView->IsFloat32Array() || aView->IsInt32Array() ||
      aView->IsUint32Array()) {
    return 4;
  }
  if (aView->IsUint8Array() || aView->IsInt8Array() ||
      aView->IsUint8ClampedArray() || aView->IsDataView()) {
    return 1;
  }
  if (aView->IsUint16Array() || aView->IsInt16Array() ||
      aView->IsFloat16Array()) {
    return 2;
  }
  return 8;
}

inline bool DirectReadBufferSource(v8::Local<v8::Value> aValue,
                                   bool aAllowShared,
                                   DirectBufferSource& aOut) {
  if (aValue->IsArrayBufferView()) {
    v8::Local<v8::ArrayBufferView> view = aValue.As<v8::ArrayBufferView>();
    if (view->HasBuffer()) {
      v8::Local<v8::ArrayBuffer> buffer = view->Buffer();
      if (buffer->IsResizableByUserJavaScript() ||
          (!aAllowShared && buffer->IsSharedArrayBuffer())) {
        return false;
      }
    }
    std::span<uint8_t> bytes =
        view->GetContents(std::span<uint8_t>(aOut.storage));
    aOut.view.mBytes = mozilla::Span<const uint8_t>(bytes.data(), bytes.size());
    aOut.view.mElementSize = DirectElementSize(view);
    return true;
  }
  if (aValue->IsArrayBuffer()) {
    v8::Local<v8::ArrayBuffer> buffer = aValue.As<v8::ArrayBuffer>();
    if (buffer->IsResizableByUserJavaScript()) {
      return false;
    }
    aOut.view.mBytes = mozilla::Span<const uint8_t>(
        static_cast<const uint8_t*>(buffer->Data()), buffer->ByteLength());
    aOut.view.mElementSize = 1;
    return true;
  }
  if (aAllowShared && aValue->IsSharedArrayBuffer()) {
    v8::Local<v8::SharedArrayBuffer> buffer = aValue.As<v8::SharedArrayBuffer>();
    if (buffer->GetBackingStore()->IsResizableByUserJavaScript()) {
      return false;
    }
    aOut.view.mBytes = mozilla::Span<const uint8_t>(
        static_cast<const uint8_t*>(buffer->Data()), buffer->ByteLength());
    aOut.view.mElementSize = 1;
    return true;
  }
  return false;
}

template <size_t N>
inline int DirectEnumIndex(v8::Isolate* aIsolate, v8::Local<v8::Value> aValue,
                           const nsLiteralCString (&aValues)[N]) {
  if (!aValue->IsString()) {
    return -1;
  }
  v8::Local<v8::String> string = aValue.As<v8::String>();
  const uint32_t length = uint32_t(string->Length());
  char buffer[64];
  if (length > sizeof(buffer) || !string->IsOneByte()) {
    return -1;
  }
  string->WriteOneByteV2(aIsolate, 0, length,
                         reinterpret_cast<uint8_t*>(buffer));
  for (size_t i = 0; i < N; i++) {
    if (aValues[i].Length() == length &&
        memcmp(aValues[i].BeginReading(), buffer, length) == 0) {
      return int(i);
    }
  }
  return -1;
}

inline void DirectThrowTypeError(v8::Isolate* aIsolate, const char* aMessage) {
  v8::Local<v8::String> message;
  if (v8::String::NewFromUtf8(aIsolate, aMessage).ToLocal(&message)) {
    aIsolate->ThrowException(v8::Exception::TypeError(message));
  }
}

inline void DirectNoteV8Exception(JSContext* aCx, v8::TryCatch& aTry) {
  if (!aTry.HasCaught() || aTry.HasTerminated()) {
    return;
  }
  aCx->setPending(aTry.Exception());
  aTry.Reset();
}

inline void DirectHandleSet(DirectHandle& aHandle,
                            v8::Local<v8::Object> aObject) {
  DirectHandleClear(aHandle);
  *reinterpret_cast<v8::Local<v8::Object>*>(&aHandle.mSlot) = aObject;
  aHandle.mIsLocal = true;
}

inline v8::Local<v8::Object> DirectHandleGet(v8::Isolate* aIsolate,
                                             const DirectHandle& aHandle) {
  return DirectHandleObject(aIsolate, aHandle);
}

inline bool DirectHandleCallable(const DirectHandle& aHandle) {
  v8::Isolate* isolate = MainIsolate();
  v8::HandleScope scope(isolate);
  v8::Local<v8::Object> object = DirectHandleGet(isolate, aHandle);
  return !object.IsEmpty() && object->IsCallable();
}

enum class DirectPrototypeLookup { Absent, Found, Unknown };

inline DirectPrototypeLookup DirectNameOnPrototype(
    JSContext* aCx, v8::Local<v8::Object> aHolder, v8::Local<v8::Value> aName) {
  v8::Local<v8::Context> context =
      aHolder->GetCreationContextChecked(aCx->isolate);
  v8::Local<v8::Name> name = aName.As<v8::Name>();
  v8::Local<v8::Value> proto = aHolder->GetPrototype();
  while (proto->IsObject()) {
    v8::Local<v8::Object> object = proto.As<v8::Object>();
    if (object->IsProxy() || object->HasNamedLookupInterceptor()) {
      return DirectPrototypeLookup::Unknown;
    }
    v8::Local<v8::Context> objectContext;
    if (!object->GetCreationContext(aCx->isolate).ToLocal(&objectContext) ||
        objectContext != context) {
      return DirectPrototypeLookup::Unknown;
    }
    bool has = false;
    if (!object->HasRealNamedProperty(context, name).To(&has)) {
      return DirectPrototypeLookup::Unknown;
    }
    if (has) {
      return DirectPrototypeLookup::Found;
    }
    proto = object->GetPrototype();
  }
  return DirectPrototypeLookup::Absent;
}

inline void DirectThrowMoreArgs(v8::Isolate* aIsolate, const char* aName,
                                unsigned aRequired, unsigned aActual) {
  char message[512];
  snprintf(message, sizeof(message),
           "%s: At least %u argument%s required, but only %u passed", aName,
           aRequired, aRequired == 1 ? "" : "s", aActual);
  DirectThrowTypeError(aIsolate, message);
}

inline void DirectThrowInvalidEnum(v8::Isolate* aIsolate, const char* aPrefix,
                                   v8::Local<v8::Value> aValue,
                                   const char* aSuffix) {
  v8::Local<v8::String> prefix;
  v8::Local<v8::String> suffix;
  if (!v8::String::NewFromUtf8(aIsolate, aPrefix).ToLocal(&prefix) ||
      !v8::String::NewFromUtf8(aIsolate, aSuffix).ToLocal(&suffix)) {
    return;
  }
  v8::Local<v8::String> value = aValue.As<v8::String>();
  aIsolate->ThrowException(v8::Exception::TypeError(v8::String::Concat(
      aIsolate, v8::String::Concat(aIsolate, prefix, value), suffix)));
}

inline void DirectThrowByteString(v8::Isolate* aIsolate, const char* aPrefix,
                                  v8::Local<v8::String> aValue) {
  uint32_t length = uint32_t(aValue->Length());
  nsAutoString chars;
  chars.SetLength(length);
  aValue->WriteV2(aIsolate, 0, length,
                  reinterpret_cast<uint16_t*>(chars.BeginWriting()));
  for (uint32_t i = 0; i < length; i++) {
    if (chars[i] > 255) {
      char message[512];
      snprintf(message, sizeof(message),
               "%sthe character at index %u has value %u which is greater "
               "than 255.",
               aPrefix, unsigned(i), unsigned(chars[i]));
      DirectThrowTypeError(aIsolate, message);
      return;
    }
  }
}

inline bool DirectNumber(v8::Local<v8::Context> aContext,
                         v8::Local<v8::Value> aValue, double* aOut) {
  if (aValue->IsNumber()) {
    *aOut = aValue.As<v8::Number>()->Value();
    return true;
  }
  return aValue->NumberValue(aContext).To(aOut);
}

inline uint64_t DirectWrapUint64(double aValue) {
  constexpr double kTwoTo64 = 18446744073709551616.0;
  if (!std::isfinite(aValue)) {
    return 0;
  }
  double wrapped = std::fmod(std::trunc(aValue), kTwoTo64);
  if (wrapped < 0) {
    wrapped += kTwoTo64;
  }
  return wrapped >= kTwoTo64 ? 0 : uint64_t(wrapped);
}

inline uint32_t DirectWrapUint32(double aValue) {
  constexpr double kTwoTo32 = 4294967296.0;
  if (!std::isfinite(aValue)) {
    return 0;
  }
  double wrapped = std::fmod(std::trunc(aValue), kTwoTo32);
  if (wrapped < 0) {
    wrapped += kTwoTo32;
  }
  return uint32_t(wrapped);
}

inline double DirectClampValue(double aValue, double aMin, double aMax) {
  if (std::isnan(aValue)) {
    return 0;
  }
  double clamped = std::min(std::max(aValue, aMin), aMax);
  return std::nearbyint(clamped) + 0.0;
}

}

#endif
