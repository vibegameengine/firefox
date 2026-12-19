#include "VgeJsInternal.h"

#include <string>
#include <unordered_map>

#include "js/Id.h"
#include "js/Value.h"

namespace vge::jsapi {

std::atomic<int64_t> gLiveStringCells{0};
std::atomic<int64_t> gCreatedStringCells{0};

namespace {

v8::Local<v8::Private> CellKey(JSContext* aCx) {
  return aCx->runtime->cellKey.Get(aCx->isolate);
}

}

void BindCellHandle(JSContext* aCx, CellTail* aTail, v8::Local<v8::Value> aValue,
                bool aStrong) {
  aTail->handle.Reset(aCx->isolate, aValue);
  aTail->handle.SetWrapperClassId(kCellHandleClassId);
  if (!aStrong) {
    MakeCellWeak(aTail);
    if (aTail->youngIndex == 0) {
      aTail->youngIndex = uint32_t(aCx->runtime->youngTails.size()) + 1;
      aCx->runtime->youngTails.push_back(aTail);
    }
  }
}

namespace {

const JSClass* ClassForScriptObject(v8::Local<v8::Object> aObject) {
  if (aObject->IsArrayBuffer() || aObject->IsSharedArrayBuffer() ||
      aObject->IsArrayBufferView()) {
    return buffers::ClassForV8(aObject);
  }
  if (aObject->IsFunction()) {
    return js::FunctionClassPtr;
  }
  if (aObject->IsArray()) {
    return &ArrayClass;
  }
  return js::ObjectClassPtr;
}

StringCell* FillString(JSContext* aCx, v8::Local<v8::String> aString,
                       bool aAtom) {
  StringCell* cell = static_cast<StringCell*>(AllocCell(sizeof(StringCell)));
  ++gLiveStringCells;
  ++gCreatedStringCells;
  uint32_t length = aString->Length();
  uintptr_t flags = JS::shadow::String::LINEAR_BIT;
  if (aString->IsOneByte()) {
    const size_t allocBytes = size_t(length) + 1;
    auto* chars = static_cast<uint8_t*>(malloc(allocBytes));
    MOZ_RELEASE_ASSERT(chars);
    aString->WriteOneByteV2(aCx->isolate, 0, uint32_t(length), chars);
    chars[length] = 0;
    cell->chars = chars;
    flags |= JS::shadow::String::LATIN1_CHARS_BIT;
  } else {
    const size_t allocBytes = (size_t(length) + 1) * sizeof(uint16_t);
    auto* chars = static_cast<uint16_t*>(malloc(allocBytes));
    MOZ_RELEASE_ASSERT(chars);
    aString->WriteV2(aCx->isolate, 0, uint32_t(length), chars);
    chars[length] = 0;
    cell->chars = chars;
  }
  if (aAtom) {
    flags |= JS::shadow::String::ATOM_BIT;
  }
  cell->flags = flags | (uintptr_t(length) << 32);
  cell->tail.kind = CellKind::String;
  cell->tail.isAtom = aAtom;
  return cell;
}

v8::Local<v8::Context> ContextForObject(JSContext* aCx,
                                        v8::Local<v8::Object> aObject) {
  v8::Local<v8::Context> ctx;
  if (aObject->GetCreationContext().ToLocal(&ctx)) {
    return ctx;
  }
  ctx = aCx->v8Context();
  if (!ctx.IsEmpty()) {
    return ctx;
  }
  for (JS::Realm* realm : aCx->runtime->realms) {
    if (!realm->context.IsEmpty()) {
      return realm->context.Get(aCx->isolate);
    }
  }
  return ctx;
}

}

namespace {

ObjectCell* NewCompactReflectorCell(JSContext* aCx, Shape* aShape,
                                    v8::Local<v8::Object> aObject) {
  MOZ_RELEASE_ASSERT(aObject->IsApiWrapper());
  Anchor* anchor = cppgc::MakeGarbageCollected<Anchor>(
      aCx->isolate->GetCppHeap()->GetAllocationHandle(),
      cppgc::AdditionalBytes(sizeof(JS::Value) * aShape->reservedSlots),
      nullptr);
  MOZ_RELEASE_ASSERT(reinterpret_cast<uint8_t*>(anchor->Slots()) ==
                     reinterpret_cast<uint8_t*>(anchor) + sizeof(Anchor));
  JS::Value* slots = anchor->Slots();
  for (size_t i = 0; i < aShape->reservedSlots; i++) {
    slots[i] = JS::UndefinedValue();
  }
  ObjectCell* cell = AllocCompactCell(aShape->cellBytes);
  cell->shape = aShape;
  cell->words[0] = reinterpret_cast<uintptr_t>(slots);
  if (aShape->base.realm) {
    aShape->base.realm->liveCells++;
  }
  anchor->SetCell(cell);
  anchor->SetReflectorShape(aShape);
  RegisterAnchor(aCx->runtime, anchor);
  v8::Object::Wrap(aCx->isolate, aObject, anchor, kAnchorTag);
  anchor->SetWrapper(aCx->isolate, aObject);
  return cell;
}

ObjectCell* NewCompactProxyCell(JSContext* aCx, Shape* aShape,
                                v8::Local<v8::Object> aObject) {
  MOZ_RELEASE_ASSERT(aObject->IsApiWrapper());
  Anchor* anchor = cppgc::MakeGarbageCollected<Anchor>(
      aCx->isolate->GetCppHeap()->GetAllocationHandle(), nullptr);
  ObjectCell* cell = AllocCompactCell(aShape->cellBytes);
  cell->shape = aShape;
  cell->proxyData()->handler = nullptr;
  cell->proxyData()->expando = nullptr;
  cell->proxyData()->values()->init(aShape->reservedSlots);
  cell->words[aShape->anchorWord] = reinterpret_cast<uintptr_t>(anchor);
  if (aShape->base.realm) {
    aShape->base.realm->liveCells++;
  }
  anchor->SetCell(cell);
  RegisterAnchor(aCx->runtime, anchor);
  v8::Object::Wrap(aCx->isolate, aObject, anchor, kAnchorTag);
  anchor->SetWrapper(aCx->isolate, aObject);
  return cell;
}

}

ObjectCell* NewObjectCell(JSContext* aCx, Shape* aShape,
                          v8::Local<v8::Object> aObject, bool aAnchored) {
  if (aShape->anchorSlots) {
    MOZ_RELEASE_ASSERT(aAnchored);
    return NewCompactReflectorCell(aCx, aShape, aObject);
  }
  if (aShape->compactProxy) {
    MOZ_RELEASE_ASSERT(aAnchored);
    return NewCompactProxyCell(aCx, aShape, aObject);
  }
  ObjectCell* cell = static_cast<ObjectCell*>(AllocObjectCell(aShape->cellBytes));
  cell->shape = aShape;
  cell->tail().kind = CellKind::Object;
  if (aShape->base.realm) {
    aShape->base.realm->liveCells++;
  }
  cell->tail().liveIndex = uint32_t(aCx->runtime->objectCells.size());
  aCx->runtime->objectCells.push_back(cell);
  Anchor* anchor = nullptr;
  if (aAnchored) {
    anchor = cppgc::MakeGarbageCollected<Anchor>(
        aCx->isolate->GetCppHeap()->GetAllocationHandle(), cell);
  }
  if (aShape->isProxy) {
    cell->proxyData()->handler = nullptr;
    cell->proxyData()->expando = nullptr;
    cell->proxyData()->values()->init(aShape->reservedSlots);
  } else {
    JS::Value* slots = cell->fixedSlots();
    for (size_t i = 0; i < aShape->fixedSlots; i++) {
      slots[i] = JS::UndefinedValue();
    }
    if (aShape->reservedSlots > aShape->fixedSlots) {
      slots = new JS::Value[aShape->reservedSlots];
      for (size_t i = 0; i < aShape->reservedSlots; i++) {
        slots[i] = JS::UndefinedValue();
      }
    }
    cell->words[0] = reinterpret_cast<uintptr_t>(slots);
  }
  const bool global = aShape->base.clasp &&
                      (aShape->base.clasp->flags & JSCLASS_IS_GLOBAL);
  if (!aAnchored || global || aShape->isProxy) {
    v8::Local<v8::Context> ctx = ContextForObject(aCx, aObject);
    aObject->SetPrivate(ctx, CellKey(aCx), v8::External::New(aCx->isolate, cell, kObjectCellExtTag))
        .Check();
  }
  if (anchor) {
    cell->tail().anchor = anchor;
    RegisterAnchor(aCx->runtime, anchor);
    v8::Object::Wrap(aCx->isolate, aObject, anchor, kAnchorTag);
    anchor->SetWrapper(aCx->isolate, aObject);
    return cell;
  }
  BindCellHandle(aCx, &cell->tail(), aObject, false);
  return cell;
}

namespace {

v8::Local<v8::Object> ProxyBackingApiObject(v8::Local<v8::Proxy> aProxy) {
  v8::Local<v8::Value> target = aProxy->GetTarget();
  if (!target.IsEmpty() && target->IsObject()) {
    v8::Local<v8::Object> targetObj = target.As<v8::Object>();
    if (targetObj->IsApiWrapper()) {
      return targetObj;
    }
  }
  v8::Local<v8::Value> handler = aProxy->GetHandler();
  if (!handler.IsEmpty() && handler->IsObject() &&
      handler.As<v8::Object>()->InternalFieldCount() > 0) {
    v8::Local<v8::Data> slot = handler.As<v8::Object>()->GetInternalField(0);
    if (!slot.IsEmpty() && slot->IsValue()) {
      v8::Local<v8::Value> val = slot.As<v8::Value>();
      if (val->IsObject() && val.As<v8::Object>()->IsApiWrapper()) {
        return val.As<v8::Object>();
      }
    }
  }
  return {};
}

bool IsProxyTargetOf(v8::Local<v8::Value> aWrapper,
                     v8::Local<v8::Object> aTarget) {
  if (aWrapper.IsEmpty() || !aWrapper->IsProxy()) {
    return false;
  }
  v8::Local<v8::Proxy> px = aWrapper.As<v8::Proxy>();
  if (px->GetTarget() == aTarget) {
    return true;
  }
  v8::Local<v8::Object> backing = ProxyBackingApiObject(px);
  return !backing.IsEmpty() && backing == aTarget;
}

}

JSObject* ExistingObjectFromV8(JSContext* aCx, v8::Local<v8::Object> aObject) {
  if (aObject.IsEmpty()) {
    return nullptr;
  }
  if (aObject->IsProxy()) {
    v8::Local<v8::Object> targetObj =
        ProxyBackingApiObject(aObject.As<v8::Proxy>());
    if (!targetObj.IsEmpty()) {
      Anchor* anchor =
          v8::Object::Unwrap<kAnchorTag, Anchor>(aCx->isolate, targetObj);
      if (anchor) {
        if (ObjectCell* cell = anchor->Cell()) {
          if (ObjectRef(cell).Is(aObject)) {
            NoteCellDemandOf(cell, "cell-demand-v8-to-cell");
            return cell->asObject();
          }
        }
      }
    }
  }
  if (aObject->IsApiWrapper()) {
    Anchor* anchor =
        v8::Object::Unwrap<kAnchorTag, Anchor>(aCx->isolate, aObject);
    if (anchor) {
      if (ObjectCell* cell = anchor->Cell()) {
        if (ObjectRef(cell).Is(aObject) ||
            IsProxyTargetOf(ObjectRef(cell).V8(aCx->isolate), aObject)) {
          NoteCellDemandOf(cell, "cell-demand-v8-to-cell");
          return cell->asObject();
        }
      } else if (anchor->ReflectorShape() && anchor->Wrapper() == aObject) {
        ObjectCell* cell = EnsureAnchorCell(anchor, "cell-demand-v8-to-cell");
        if (cell) {
          return cell->asObject();
        }
      }
    }
  }
  v8::Local<v8::Context> ctx = ContextForObject(aCx, aObject);
  v8::Local<v8::Value> existing;
  if (aObject->GetPrivate(ctx, CellKey(aCx)).ToLocal(&existing)) {
    if (ObjectCell* cell = CellOfExternal(aObject, existing)) {
      return cell->asObject();
    }
  }
  return nullptr;
}

JSObject* ObjectFromV8(JSContext* aCx, v8::Local<v8::Object> aObject) {
  if (aObject.IsEmpty()) {
    return nullptr;
  }
  if (JSObject* existing = ExistingObjectFromV8(aCx, aObject)) {
    return existing;
  }
  if (aObject->IsFunction()) {
    v8::Local<v8::Function> fn = aObject.As<v8::Function>();
    if (const NativeTemplate* record = NativeTemplateOfFunction(aCx, fn)) {
      return NativeTemplateCell(aCx, record, fn)->asObject();
    }
  }
  JS::Realm* realm = aCx->realm();
  v8::Local<v8::Context> creation;
  if (aObject->GetCreationContext().ToLocal(&creation)) {
    for (JS::Realm* r : aCx->runtime->realms) {
      if (r->context.Get(aCx->isolate) == creation) {
        realm = r;
        break;
      }
    }
  }
  Shape* shape = ShapeFor(ClassForScriptObject(aObject), realm);
  ObjectCell* cell = NewObjectCell(aCx, shape, aObject, false);
  cell->tail().managed = true;
  cell->tail().marked = 7;
  aCx->runtime->managedObjects.push_back(cell);
  return cell->asObject();
}

ObjectCell* CellOfExternal(v8::Local<v8::Object> aObject,
                           v8::Local<v8::Value> aExternal) {
  if (aExternal.IsEmpty() || !aExternal->IsExternal()) {
    return nullptr;
  }
  ObjectCell* cell = static_cast<ObjectCell*>(
      aExternal.As<v8::External>()->Value(kObjectCellExtTag));
  if (!cell || !cell->shape || !CellHasV8(&cell->tail())) {
    return nullptr;
  }
  MOZ_RELEASE_ASSERT(!IsCompactCell(cell));
  if (CellIs(&cell->tail(), aObject) ||
      (cell->shape->isProxy &&
       IsProxyTargetOf(CellV8(v8::Isolate::GetCurrent(), &cell->tail()),
                       aObject))) {
    return cell;
  }
  const JSClass* clasp = cell->shape ? cell->shape->base.clasp : nullptr;
  if (clasp && (clasp->flags & JSCLASS_IS_GLOBAL)) {
    v8::Isolate* isolate = v8::Isolate::GetCurrent();
    v8::Local<v8::Value> inner =
        v8::InnerGlobalOfProxy(isolate, CellV8(isolate, &cell->tail()));
    if (!inner.IsEmpty() && inner == aObject) {
      return cell;
    }
  }
  return nullptr;
}

JSObject* PinCell(JSObject* aObj) {
  if (aObj && !IsCompactCell(ObjectCell::from(aObj))) {
    ObjectCell::from(aObj)->tail().managed = false;
  }
  return aObj;
}

void DetachManagedObjectCell(JSContext* aCx, ObjectCell* aCell) {
  aCell->tail().handle.Reset();
}

v8::Local<v8::Object> ToV8(JSContext* aCx, JSObject* aObj) {
  if (aObj && ObjectCell::from(aObj)->shape->isProxy &&
      !IsCompactCell(ObjectCell::from(aObj))) {
    if (JSObject* target = WebCrossOriginTarget(aObj)) {
      return OwnV8(aCx, target);
    }
  }
  return OwnV8(aCx, aObj);
}

v8::Local<v8::Value> OwnV8Value(JSContext* aCx, const JS::Value& aValue) {
  if (aValue.isObject()) {
    return OwnV8(aCx, &aValue.toObject());
  }
  return ToV8(aCx, aValue);
}

v8::Local<v8::Object> OwnV8(JSContext* aCx, JSObject* aObj) {
  if (!aObj) {
    return v8::Local<v8::Object>();
  }
  ObjectCell* cell = ObjectCell::from(aObj);
  if (IsCompactCell(cell)) {
    return CompactAnchor(cell)->Wrapper().Get(aCx->isolate);
  }
  v8::Local<v8::Object> object =
      CellV8(aCx->isolate, &cell->tail()).As<v8::Object>();
  if (!(cell->shape->base.clasp->flags & JSCLASS_IS_GLOBAL) ||
      !IsWindowGlobalClass(cell->shape->base.clasp) || object.IsEmpty() ||
      !v8::InnerGlobalOfProxy(aCx->isolate, object).IsEmpty()) {
    return object;
  }
  v8::Local<v8::Context> ctx;
  if (!object->GetCreationContext().ToLocal(&ctx)) {
    return object;
  }
  v8::Local<v8::Object> proxy = ctx->Global();
  return v8::InnerGlobalOfProxy(aCx->isolate, proxy) == object ? proxy
                                                               : object;
}

StringCell* CellOfV8String(v8::Isolate* aIsolate,
                           v8::Local<v8::String> aString) {
  v8::String::Encoding encoding;
  v8::String::ExternalStringResourceBase* resource =
      aString->GetExternalStringResourceBase(aIsolate, &encoding);
  if (!resource) {
    return nullptr;
  }
  const void* vtable = *reinterpret_cast<const void* const*>(resource);
  if (encoding == v8::String::ONE_BYTE_ENCODING &&
      vtable == CellOneByteResource::Vtable()) {
    return static_cast<CellOneByteResource*>(resource)->Cell();
  }
  if (encoding == v8::String::TWO_BYTE_ENCODING &&
      vtable == CellTwoByteResource::Vtable()) {
    return static_cast<CellTwoByteResource*>(resource)->Cell();
  }
  return nullptr;
}

namespace {

bool ExternalizeIntoCell(JSContext* aCx, v8::Local<v8::String> aString,
                         StringCell* aCell) {
  if (aCell->latin1()) {
    if (!aString->CanMakeExternal(v8::String::ONE_BYTE_ENCODING)) {
      return false;
    }
    auto* resource = new CellOneByteResource(
        aCell, static_cast<const char*>(aCell->chars), aCell->length(), true);
    if (aString->MakeExternal(aCx->isolate, resource)) {
      return true;
    }
    resource->Release();
    return false;
  }
  if (!aString->CanMakeExternal(v8::String::TWO_BYTE_ENCODING)) {
    return false;
  }
  auto* resource = new CellTwoByteResource(
      aCell, static_cast<const uint16_t*>(aCell->chars), aCell->length(), true);
  if (aString->MakeExternal(aCx->isolate, resource)) {
    return true;
  }
  resource->Release();
  return false;
}

v8::Local<v8::String> NewExternalFromCell(JSContext* aCx, StringCell* aCell) {
  v8::Local<v8::String> s;
  if (aCell->latin1()) {
    auto* resource = new CellOneByteResource(
        aCell, static_cast<const char*>(aCell->chars), aCell->length(), true);
    if (!v8::String::NewExternalOneByte(aCx->isolate, resource).ToLocal(&s)) {
      resource->Release();
      return {};
    }
    return s;
  }
  auto* resource = new CellTwoByteResource(
      aCell, static_cast<const uint16_t*>(aCell->chars), aCell->length(), true);
  if (!v8::String::NewExternalTwoByte(aCx->isolate, resource).ToLocal(&s)) {
    resource->Release();
    return {};
  }
  return s;
}

v8::Local<v8::String> NewCopyFromCell(
    JSContext* aCx, StringCell* aCell,
    v8::NewStringType aType = v8::NewStringType::kNormal) {
  if (aCell->latin1()) {
    return v8::String::NewFromOneByte(
               aCx->isolate, static_cast<const uint8_t*>(aCell->chars), aType,
               int(aCell->length()))
        .ToLocalChecked();
  }
  return v8::String::NewFromTwoByte(
             aCx->isolate, static_cast<const uint16_t*>(aCell->chars), aType,
             int(aCell->length()))
      .ToLocalChecked();
}

constexpr uint32_t kMinExternalStringLength = 64;

}

JSString* NewManagedLatin1String(JSContext* aCx, const uint8_t* aChars,
                                 size_t aLength) {
  if (aLength > size_t(v8::String::kMaxLength)) {
    JS_ReportOutOfMemory(aCx);
    return nullptr;
  }
  StringCell* cell = static_cast<StringCell*>(AllocCell(sizeof(StringCell)));
  ++gLiveStringCells;
  ++gCreatedStringCells;
  auto* copy = static_cast<uint8_t*>(malloc(aLength + 1));
  MOZ_RELEASE_ASSERT(copy);
  if (aLength) {
    memcpy(copy, aChars, aLength);
  }
  copy[aLength] = 0;
  cell->chars = copy;
  uintptr_t flags =
      JS::shadow::String::LINEAR_BIT | JS::shadow::String::LATIN1_CHARS_BIT;
  cell->flags = flags | (uintptr_t(uint32_t(aLength)) << 32);
  cell->tail.kind = CellKind::String;
  cell->tail.managed = true;
  cell->tail.marked = 7;
  aCx->runtime->managedStrings.push_back(cell);
  return cell->asString();
}

JSString* NewManagedTwoByteString(JSContext* aCx, const char16_t* aChars,
                                  size_t aLength) {
  if (aLength > size_t(v8::String::kMaxLength)) {
    JS_ReportOutOfMemory(aCx);
    return nullptr;
  }
  StringCell* cell = static_cast<StringCell*>(AllocCell(sizeof(StringCell)));
  ++gLiveStringCells;
  ++gCreatedStringCells;
  auto* copy = static_cast<uint16_t*>(malloc((aLength + 1) * sizeof(uint16_t)));
  MOZ_RELEASE_ASSERT(copy);
  if (aLength) {
    memcpy(copy, aChars, aLength * sizeof(uint16_t));
  }
  copy[aLength] = 0;
  cell->chars = copy;
  uintptr_t flags = JS::shadow::String::LINEAR_BIT;
  cell->flags = flags | (uintptr_t(uint32_t(aLength)) << 32);
  cell->tail.kind = CellKind::String;
  cell->tail.managed = true;
  cell->tail.marked = 7;
  aCx->runtime->managedStrings.push_back(cell);
  return cell->asString();
}

JSString* StringFromV8(JSContext* aCx, v8::Local<v8::String> aString) {
  if (StringCell* known = CellOfV8String(aCx->isolate, aString)) {
    MarkManagedCell(&known->tail, 7);
    return known->asString();
  }
  StringCell* cell = FillString(aCx, aString, false);
  cell->tail.managed = true;
  cell->tail.marked = 7;
  aCx->runtime->managedStrings.push_back(cell);
  if (cell->length() >= kMinExternalStringLength) {
    ExternalizeIntoCell(aCx, aString, cell);
  }
  return cell->asString();
}

namespace {

constexpr size_t kAtomStackChars = 128;

class AtomKeyBuffer {
 public:
  AtomKeyBuffer(v8::Isolate* aIsolate, v8::Local<v8::String> aString)
      : mLength(aString->Length()) {
    uint16_t* chars = mLength <= kAtomStackChars ? mStack : Heap(mLength);
    aString->WriteV2(aIsolate, 0, uint32_t(mLength), chars);
    mChars = chars;
  }

  AtomKeyBuffer(const StringCell* aCell) : mLength(aCell->length()) {
    if (!aCell->latin1()) {
      mChars = static_cast<const uint16_t*>(aCell->chars);
      return;
    }
    uint16_t* chars = mLength <= kAtomStackChars ? mStack : Heap(mLength);
    const uint8_t* latin1 = static_cast<const uint8_t*>(aCell->chars);
    for (size_t i = 0; i < mLength; i++) {
      chars[i] = latin1[i];
    }
    mChars = chars;
  }

  std::u16string_view View() const {
    return std::u16string_view(reinterpret_cast<const char16_t*>(mChars),
                               mLength);
  }

 private:
  uint16_t* Heap(size_t aLength) {
    mHeap.resize(aLength);
    return mHeap.data();
  }

  size_t mLength;
  const uint16_t* mChars = nullptr;
  uint16_t mStack[kAtomStackChars];
  std::vector<uint16_t> mHeap;
};

void LinkAtom(JSContext* aCx, StringCell* aCell,
              v8::Local<v8::String> aInternalized) {
  if (aCell->tail.handle.IsEmpty()) {
    BindCellHandle(aCx, &aCell->tail, aInternalized, aCell->tail.pinned);
  }
  if (!CellOfV8String(aCx->isolate, aInternalized)) {
    ExternalizeIntoCell(aCx, aInternalized, aCell);
  }
}

}

JSString* AtomFromV8(JSContext* aCx, v8::Local<v8::String> aString) {
  if (StringCell* known = CellOfV8String(aCx->isolate, aString)) {
    if (known->tail.isAtom) {
      MarkManagedCell(&known->tail, 7);
      return known->asString();
    }
  }
  AtomKeyBuffer key(aCx->isolate, aString);
  AtomTable& atoms = aCx->runtime->atoms;
  auto it = atoms.find(key.View());
  if (it != atoms.end()) {
    MarkManagedCell(&it->second->tail, 7);
    return it->second->asString();
  }
  v8::Local<v8::String> internalized = aString->InternalizeString(aCx->isolate);
  StringCell* cell = FillString(aCx, internalized, true);
  cell->tail.managed = true;
  cell->tail.marked = 7;
  aCx->runtime->managedStrings.push_back(cell);
  atoms.emplace(std::u16string(key.View()), cell);
  LinkAtom(aCx, cell, internalized);
  return cell->asString();
}

void ForgetAtom(JSRuntime* aRuntime, StringCell* aCell) {
  AtomKeyBuffer key(aCell);
  auto it = aRuntime->atoms.find(key.View());
  if (it != aRuntime->atoms.end() && it->second == aCell) {
    aRuntime->atoms.erase(it);
  }
}

JSString* PinAtom(JSString* aAtom) {
  if (!aAtom) {
    return nullptr;
  }
  StringCell* cell = StringCell::from(aAtom);
  cell->tail.pinned = true;
  cell->tail.managed = false;
  if (!cell->tail.handle.IsEmpty()) {
    cell->tail.handle.ClearWeak();
    ForgetTail(&cell->tail);
  }
  return aAtom;
}

JSString* AtomizeCell(JSContext* aCx, JSString* aStr) {
  StringCell* cell = StringCell::from(aStr);
  if (cell->tail.isAtom) {
    return aStr;
  }
  return AtomFromV8(aCx, ToV8(aCx, aStr));
}

v8::Local<v8::String> ToV8(JSContext* aCx, JSString* aStr) {
  StringCell* cell = StringCell::from(aStr);
  if (cell->tail.handle.IsEmpty()) {
    if (cell->tail.isAtom) {
      v8::Local<v8::String> internalized =
          NewCopyFromCell(aCx, cell, v8::NewStringType::kInternalized);
      LinkAtom(aCx, cell, internalized);
      return internalized;
    }
    v8::Local<v8::String> s;
    if (cell->tail.managed && cell->length() >= kMinExternalStringLength) {
      s = NewExternalFromCell(aCx, cell);
    }
    if (s.IsEmpty()) {
      s = NewCopyFromCell(aCx, cell);
    }
    BindCellHandle(aCx, &cell->tail, s, false);
    return s;
  }
  return cell->tail.handle.Get(aCx->isolate).As<v8::String>();
}

JS::Symbol* SymbolFromV8(JSContext* aCx, v8::Local<v8::Symbol> aSymbol) {
  int hash = aSymbol->GetIdentityHash();
  auto range = aCx->runtime->symbols.equal_range(hash);
  for (auto it = range.first; it != range.second; ++it) {
    if (it->second->tail.handle.Get(aCx->isolate) == aSymbol) {
      return it->second->asSymbol();
    }
  }
  SymbolCell* cell = static_cast<SymbolCell*>(AllocCell(sizeof(SymbolCell)));
  cell->tail.kind = CellKind::Symbol;
  cell->code = JS::shadow::Symbol::WellKnownAPILimit;
  BindCellHandle(aCx, &cell->tail, aSymbol, true);
  aCx->runtime->symbols.emplace(hash, cell);
  return cell->asSymbol();
}

v8::Local<v8::Symbol> ToV8(JSContext* aCx, JS::Symbol* aSym) {
  return SymbolCell::from(aSym)->tail.handle.Get(aCx->isolate).As<v8::Symbol>();
}

JS::BigInt* BigIntFromV8(JSContext* aCx, v8::Local<v8::BigInt> aBigInt) {
  BigIntCell* cell = static_cast<BigIntCell*>(AllocCell(sizeof(BigIntCell)));
  cell->tail.kind = CellKind::BigInt;
  BindCellHandle(aCx, &cell->tail, aBigInt, false);
  return cell->asBigInt();
}

v8::Local<v8::BigInt> ToV8(JSContext* aCx, JS::BigInt* aBig) {
  return BigIntCell::from(aBig)->tail.handle.Get(aCx->isolate).As<v8::BigInt>();
}

JS::Value ValueFromV8(JSContext* aCx, v8::Local<v8::Value> aValue) {
  if (aValue.IsEmpty() || aValue->IsUndefined()) {
    return JS::UndefinedValue();
  }
  if (aValue->IsNull()) {
    return JS::NullValue();
  }
  if (aValue->IsBoolean()) {
    return JS::BooleanValue(aValue->IsTrue());
  }
  if (aValue->IsInt32()) {
    return JS::Int32Value(aValue.As<v8::Int32>()->Value());
  }
  if (aValue->IsNumber()) {
    return JS::DoubleValue(aValue.As<v8::Number>()->Value());
  }
  if (aValue->IsString()) {
    return JS::StringValue(StringFromV8(aCx, aValue.As<v8::String>()));
  }
  if (aValue->IsSymbol()) {
    return JS::SymbolValue(SymbolFromV8(aCx, aValue.As<v8::Symbol>()));
  }
  if (aValue->IsBigInt()) {
    return JS::BigIntValue(BigIntFromV8(aCx, aValue.As<v8::BigInt>()));
  }
  JS::RootedObject object(aCx, ObjectFromV8(aCx, aValue.As<v8::Object>()));
  if (!WrapCrossOriginForCaller(aCx, &object)) {
    return JS::UndefinedValue();
  }
  return JS::ObjectValue(*object);
}

bool WrapCrossOriginForCaller(JSContext* aCx, JS::MutableHandleObject aObj) {
  if (!aObj) {
    return true;
  }
  const Shape* shape = ObjectCell::from(aObj.get())->shape;
  JS::Compartment* here = js::GetContextCompartment(aCx);
  JS::Realm* realm = shape->base.realm;
  JS::Compartment* there = realm ? JS::GetCompartmentForRealm(realm) : nullptr;
  if (!here || !there || here == there) {
    return true;
  }
  return JS_WrapObject(aCx, aObj);
}

bool ValueFromV8(JSContext* aCx, v8::Local<v8::Value> aValue,
                 JS::MutableHandleValue aResult) {
  if (!aValue.IsEmpty() && aValue->IsObject()) {
    JS::RootedObject object(aCx, ObjectFromV8(aCx, aValue.As<v8::Object>()));
    if (!WrapCrossOriginForCaller(aCx, &object)) {
      return false;
    }
    aResult.setObject(*object);
    return true;
  }
  aResult.set(ValueFromV8(aCx, aValue));
  return true;
}

v8::Local<v8::Value> ToV8(JSContext* aCx, const JS::Value& aValue) {
  v8::Isolate* isolate = aCx->isolate;
  if (aValue.isUndefined() || aValue.isMagic()) {
    return v8::Undefined(isolate);
  }
  if (aValue.isNull()) {
    return v8::Null(isolate);
  }
  if (aValue.isBoolean()) {
    return v8::Boolean::New(isolate, aValue.toBoolean());
  }
  if (aValue.isInt32()) {
    return v8::Integer::New(isolate, aValue.toInt32());
  }
  if (aValue.isDouble()) {
    return v8::Number::New(isolate, aValue.toDouble());
  }
  if (aValue.isString()) {
    return ToV8(aCx, aValue.toString());
  }
  if (aValue.isSymbol()) {
    return ToV8(aCx, aValue.toSymbol());
  }
  if (aValue.isBigInt()) {
    return ToV8(aCx, aValue.toBigInt());
  }
  if (aValue.isObject()) {
    return ToV8(aCx, &aValue.toObject());
  }
  return v8::Undefined(isolate);
}

bool IdFromV8(JSContext* aCx, v8::Local<v8::Value> aKey,
              JS::MutableHandleId aResult) {
  if (aKey->IsSymbol()) {
    aResult.set(JS::PropertyKey::Symbol(SymbolFromV8(aCx, aKey.As<v8::Symbol>())));
    return true;
  }
  if (aKey->IsUint32()) {
    uint32_t index = aKey.As<v8::Uint32>()->Value();
    if (index <= JS::PropertyKey::IntMax) {
      aResult.set(JS::PropertyKey::Int(int32_t(index)));
      return true;
    }
  }
  v8::Local<v8::String> name;
  if (!aKey->ToString(aCx->v8Context()).ToLocal(&name)) {
    return false;
  }
  int length = name->Length();
  uint16_t chars[10];
  uint32_t index = 0;
  bool isIndex = length > 0 && length <= 10;
  if (isIndex) {
    name->WriteV2(aCx->isolate, 0, uint32_t(length), chars);
  }
  for (int i = 0; isIndex && i < length; i++) {
    char16_t c = chars[i];
    if (c < '0' || c > '9' || (i == 0 && c == '0' && length > 1)) {
      isIndex = false;
      break;
    }
    index = index * 10 + (c - '0');
  }
  if (isIndex && index <= JS::PropertyKey::IntMax) {
    aResult.set(JS::PropertyKey::Int(int32_t(index)));
    return true;
  }
  aResult.set(JS::PropertyKey::NonIntAtom(AtomFromV8(aCx, name)));
  return true;
}

v8::Local<v8::Value> ToV8(JSContext* aCx, jsid aId) {
  if (aId.isInt()) {
    return v8::Integer::New(aCx->isolate, aId.toInt());
  }
  if (aId.isSymbol()) {
    return ToV8(aCx, aId.toSymbol());
  }
  if (aId.isString()) {
    return ToV8(aCx, aId.toString());
  }
  return v8::Undefined(aCx->isolate);
}

}
