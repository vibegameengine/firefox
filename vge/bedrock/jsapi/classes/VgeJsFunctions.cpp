#include "VgeJsClassesState.h"

#include "v8-fast-api-calls.h"
#include "v8-vge.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "js/String.h"
#include "js/Symbol.h"
#include "js/experimental/JitInfo.h"
#include "jsfriendapi.h"

namespace vge::jsapi {

JSScript* ScriptForFunction(JSContext* aCx, v8::Local<v8::Function> aFunction);

namespace {

constexpr uint32_t kFlagExtended = 1 << 3;
constexpr uint32_t kFlagConstructor = 1 << 8;
constexpr uint32_t kArgCountShift = 16;

constexpr size_t kFlagsSlot = JS::shadow::Function::FlagsAndArgCountSlot;
constexpr size_t kNativeSlot = JS::shadow::Function::NativeFuncOrInterpretedEnvSlot;
constexpr size_t kJitInfoSlot =
    JS::shadow::Function::NativeJitInfoOrInterpretedScriptSlot;
constexpr size_t kAtomSlot = JS::shadow::Function::AtomSlot;
constexpr size_t kFirstExtendedSlot = 4;

#define VGE_SYMBOL_NAME(name) #name,
const char* const kWellKnownSymbolNames[] = {
    JS_FOR_EACH_WELL_KNOWN_SYMBOL(VGE_SYMBOL_NAME)};
#undef VGE_SYMBOL_NAME

JS::Value* Slots(JSObject* aFun) { return ObjectCell::from(aFun)->fixedSlots(); }

bool IsNativeCell(JSObject* aFun) {
  return JS::GetClass(aFun)->isJSFunction() && Slots(aFun)[kFlagsSlot].isInt32();
}

uint32_t FlagsAndArgs(JSObject* aFun) {
  return uint32_t(Slots(aFun)[kFlagsSlot].toInt32());
}

struct BindingCallCount {
  std::string name;
  uint64_t generic = 0;
  uint64_t fallback = 0;
};

bool BindingStatsEnabled() {
  static const bool sEnabled = !!getenv("VGE_BINDING_STATS");
  return sEnabled;
}

std::unordered_map<const void*, BindingCallCount>& BindingStats() {
  static auto* sStats = new std::unordered_map<const void*, BindingCallCount>();
  return *sStats;
}

void PrintBindingStats() {
  std::vector<const BindingCallCount*> rows;
  uint64_t generic = 0;
  uint64_t fallback = 0;
  for (auto& [key, entry] : BindingStats()) {
    rows.push_back(&entry);
    generic += entry.generic;
    fallback += entry.fallback;
  }
  std::sort(rows.begin(), rows.end(), [](auto* a, auto* b) {
    return a->generic + a->fallback > b->generic + b->fallback;
  });
  printf("bindingstats total generic %llu fallback %llu\n",
         (unsigned long long)generic, (unsigned long long)fallback);
  for (size_t i = 0; i < rows.size() && i < 150; i++) {
    printf("bindingstats %s generic %llu fallback %llu\n", rows[i]->name.c_str(),
           (unsigned long long)rows[i]->generic,
           (unsigned long long)rows[i]->fallback);
  }
  fflush(stdout);
}

void CountBindingCall(JSContext* aCx, ObjectCell* aCell, bool aFallback) {
  const JS::Value& atom = aCell->fixedSlots()[kAtomSlot];
  const void* key = atom.isString() ? static_cast<const void*>(atom.toString())
                                    : static_cast<const void*>(aCell);
  auto& stats = BindingStats();
  if (stats.empty()) {
    atexit(PrintBindingStats);
  }
  BindingCallCount& entry = stats[key];
  if (entry.name.empty()) {
    if (atom.isString()) {
      JS::UniqueChars bytes = JS_EncodeStringToUTF8(
          aCx, JS::Rooted<JSString*>(aCx, atom.toString()));
      entry.name = bytes ? bytes.get() : "?";
    } else {
      entry.name = "<anonymous>";
    }
  }
  (aFallback ? entry.fallback : entry.generic)++;
}

v8::Local<v8::Function> V8Function(JSContext* aCx, JSObject* aFun) {
  return ToV8(aCx, aFun).As<v8::Function>();
}

JSString* NameFromV8(JSContext* aCx, v8::Local<v8::Value> aName) {
  if (aName.IsEmpty() || !aName->IsString() ||
      aName.As<v8::String>()->Length() == 0) {
    return nullptr;
  }
  return AtomFromV8(aCx, aName.As<v8::String>());
}

bool IsBuiltinOf(JSObject* aFun, v8::Global<v8::Function> RealmExtra::*aMember) {
  JSContext* cx = CurrentContext();
  v8::HandleScope scope(cx->isolate);
  v8::Local<v8::Object> fn = ToV8(cx, aFun);
  ClassesState& state = State(cx);
  for (auto& [realm, extra] : state.realms) {
    v8::Global<v8::Function>& g = extra->*aMember;
    if (!g.IsEmpty() && g.Get(cx->isolate) == fn) {
      return true;
    }
  }
  return false;
}

}

bool DirectNewTargetIsCallee(const v8::FunctionCallbackInfo<v8::Value>& aInfo);

void DirectSlowPath(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  if (BindingStatsEnabled()) {
    JSContext* cx = CurrentContext();
    ObjectCell* callee = CalleeCell(cx, aInfo);
    CountBindingCall(cx, callee, true);
    cx->bindingStatsFallback = true;
    NativeFunctionCallback(aInfo);
    cx->bindingStatsFallback = false;
    return;
  }
  NativeFunctionCallback(aInfo);
}

void DirectCountGeneral(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  if (!BindingStatsEnabled()) {
    return;
  }
  JSContext* cx = CurrentContext();
  CountBindingCall(cx, CalleeCell(cx, aInfo), true);
}

bool DirectNewTargetIsCallee(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  if (!aInfo.IsConstructCall()) {
    return false;
  }
  v8::Local<v8::Value> newTarget = aInfo.NewTarget();
  if (!newTarget->IsObject()) {
    return false;
  }
  JSContext* cx = CurrentContext();
  ObjectCell* callee = CalleeCell(cx, aInfo);
  return callee && newTarget.As<v8::Object>() == ToV8(cx, callee->asObject());
}

void DirectThrowPending(JSContext* aCx) { ThrowPendingToV8(aCx); }

JS::Realm* DirectRealm(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  return CalleeRealm(CurrentContext(), aInfo);
}

DirectKey::DirectKey(const char* aName) : name(aName) {
  static std::atomic<uint32_t> sNextSlot{0};
  slot = sNextSlot.fetch_add(1, std::memory_order_relaxed);
}

v8::Local<v8::String> DirectName(JSContext* aCx, const DirectKey& aKey) {
  auto& names = aCx->runtime->directNames;
  if (aKey.slot >= names.size()) {
    names.resize(aKey.slot + 1);
  }
  v8::Global<v8::String>& cached = names[aKey.slot];
  if (!cached.IsEmpty()) {
    return cached.Get(aCx->isolate);
  }
  v8::Local<v8::String> name =
      v8::String::NewFromUtf8(aCx->isolate, aKey.name,
                              v8::NewStringType::kInternalized)
          .ToLocalChecked();
  cached.Reset(aCx->isolate, name);
  return name;
}

const DirectKey& NextKey() {
  static const DirectKey sKey("next");
  return sKey;
}

bool DirectPlainObject(JS::Realm* aRealm, v8::Local<v8::Value> aValue,
                       v8::Local<v8::Object>* aOut) {
  if (!aValue->IsObject() || aValue->IsProxy()) {
    return false;
  }
  v8::Local<v8::Object> object = aValue.As<v8::Object>();
  if (object->HasNamedLookupInterceptor() ||
      object->HasIndexedLookupInterceptor()) {
    return false;
  }
  *aOut = object;
  return true;
}

bool DirectReadMembers(JSContext* aCx, v8::Local<v8::Context> aCtx,
                       v8::Local<v8::Object> aObject, const DirectKey* aKeys,
                       size_t aCount, v8::Local<v8::Value>* aValues) {
  constexpr size_t kMax = 64;
  if (aCount > kMax) {
    return false;
  }
  v8::Local<v8::Name> names[kMax];
  for (size_t i = 0; i < aCount; ++i) {
    names[i] = DirectName(aCx, aKeys[i]);
  }
  return v8::vge::ReadDataProperties(aCtx, aObject, names, aCount, aValues);
}

bool DirectPlainArray(JSContext* aCx, JS::Realm* aRealm,
                      v8::Local<v8::Context> aCtx, v8::Local<v8::Value> aValue,
                      v8::Local<v8::Array>* aOut) {
  if (!aValue->IsArray() || aValue->IsProxy()) {
    return false;
  }
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Array> array = aValue.As<v8::Array>();
  RealmExtra& extra = RealmData(aRealm);
  if (extra.protos[JSProto_Array].IsEmpty() ||
      array->GetPrototype() != extra.protos[JSProto_Array].Get(isolate)) {
    return false;
  }
  v8::Local<v8::Object> arrayProto = extra.protos[JSProto_Array].Get(isolate);
  v8::Local<v8::Symbol> iterator = v8::Symbol::GetIterator(isolate);
  if (extra.arrayIteratorProto.IsEmpty()) {
    v8::Local<v8::Value> values;
    v8::Local<v8::Value> probe;
    v8::Local<v8::Value> next;
    if (!arrayProto->GetRealNamedProperty(aCtx, iterator).ToLocal(&values) ||
        !values->IsFunction() ||
        !values.As<v8::Function>()
             ->Call(aCtx, v8::Array::New(isolate), 0, nullptr)
             .ToLocal(&probe) ||
        !probe->IsObject()) {
      return false;
    }
    v8::Local<v8::Value> iterProto = probe.As<v8::Object>()->GetPrototype();
    if (!iterProto->IsObject() ||
        !iterProto.As<v8::Object>()
             ->GetRealNamedProperty(aCtx, DirectName(aCx, NextKey()))
             .ToLocal(&next)) {
      return false;
    }
    v8::Local<v8::Value> held[] = {iterProto, values, next};
    KeepOnRealmGlobal(aCx, aRealm, aCtx, "vge.jsapi.realm.arrayIteration",
                      v8::Array::New(isolate, held, 3));
    extra.arrayIteratorProto.Reset(isolate, iterProto.As<v8::Object>());
    extra.arrayIteratorProto.SetWeak();
    extra.arrayValues.Reset(isolate, values);
    extra.arrayValues.SetWeak();
    extra.arrayIteratorNext.Reset(isolate, next);
    extra.arrayIteratorNext.SetWeak();
  }
  bool ownIterator = true;
  if (!array->HasRealNamedProperty(aCtx, iterator).To(&ownIterator) ||
      ownIterator) {
    return false;
  }
  v8::Local<v8::Value> values;
  v8::Local<v8::Value> next;
  if (v8::vge::LookupDataProperty(aCtx, arrayProto, iterator, &values) !=
          v8::vge::DataLookup::kOwnData ||
      values != extra.arrayValues.Get(isolate) ||
      v8::vge::LookupDataProperty(aCtx, extra.arrayIteratorProto.Get(isolate),
                                  DirectName(aCx, NextKey()), &next) !=
          v8::vge::DataLookup::kOwnData ||
      next != extra.arrayIteratorNext.Get(isolate)) {
    return false;
  }
  *aOut = array;
  return true;
}

JS::Symbol* WellKnownSymbol(JSContext* aCx, JS::SymbolCode aCode) {
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope outerScope(isolate);
  v8::EscapableHandleScope scope(isolate);
  uint32_t code = uint32_t(aCode);
  v8::Local<v8::Symbol> symbol;
  JS::Realm* realm = aCx->realm();
  v8::Local<v8::Context> ctx = aCx->v8Context();
  if (realm && !ctx.IsEmpty()) {
    RealmExtra& extra = RealmData(realm);
    v8::Local<v8::Object> ctor;
    if (!extra.ctors[JSProto_Symbol].IsEmpty()) {
      ctor = extra.ctors[JSProto_Symbol].Get(isolate);
    }
    if (!ctor.IsEmpty() && code < uint32_t(JS::SymbolCode::Limit)) {
      v8::Local<v8::Value> value;
      if (ctor->GetRealNamedProperty(
                  ctx, v8::String::NewFromUtf8(isolate,
                                               kWellKnownSymbolNames[code])
                           .ToLocalChecked())
              .ToLocal(&value) &&
          value->IsSymbol()) {
        symbol = value.As<v8::Symbol>();
      }
    }
  }
  if (symbol.IsEmpty()) {
    switch (aCode) {
      case JS::SymbolCode::isConcatSpreadable:
        symbol = v8::Symbol::GetIsConcatSpreadable(isolate);
        break;
      case JS::SymbolCode::iterator:
        symbol = v8::Symbol::GetIterator(isolate);
        break;
      case JS::SymbolCode::match:
        symbol = v8::Symbol::GetMatch(isolate);
        break;
      case JS::SymbolCode::replace:
        symbol = v8::Symbol::GetReplace(isolate);
        break;
      case JS::SymbolCode::search:
        symbol = v8::Symbol::GetSearch(isolate);
        break;
      case JS::SymbolCode::hasInstance:
        symbol = v8::Symbol::GetHasInstance(isolate);
        break;
      case JS::SymbolCode::split:
        symbol = v8::Symbol::GetSplit(isolate);
        break;
      case JS::SymbolCode::toPrimitive:
        symbol = v8::Symbol::GetToPrimitive(isolate);
        break;
      case JS::SymbolCode::toStringTag:
        symbol = v8::Symbol::GetToStringTag(isolate);
        break;
      case JS::SymbolCode::unscopables:
        symbol = v8::Symbol::GetUnscopables(isolate);
        break;
      case JS::SymbolCode::asyncIterator:
        symbol = v8::Symbol::GetAsyncIterator(isolate);
        break;
      default: {
        ClassesState& state = State(aCx);
        v8::Global<v8::Symbol>& fallback = state.fallbackSymbols[code];
        if (fallback.IsEmpty()) {
          std::string description = "Symbol.";
          if (code < uint32_t(JS::SymbolCode::Limit)) {
            description += kWellKnownSymbolNames[code];
          }
          fallback.Reset(
              isolate,
              v8::Symbol::New(isolate, v8::String::NewFromUtf8(
                                           isolate, description.c_str())
                                           .ToLocalChecked()));
        }
        symbol = fallback.Get(isolate);
        break;
      }
    }
  }
  JS::Symbol* result = SymbolFromV8(aCx, scope.Escape(symbol));
  SymbolCell::from(result)->code = code;
  return result;
}

bool PropertyNameToId(JSContext* aCx, JSPropertySpec::Name aName,
                      JS::MutableHandleId aId) {
  if (aName.isSymbol()) {
    aId.set(JS::PropertyKey::Symbol(WellKnownSymbol(aCx, aName.symbol())));
    return true;
  }
  v8::HandleScope scope(aCx->isolate);
  v8::Local<v8::String> name;
  if (!v8::String::NewFromUtf8(aCx->isolate, aName.string()).ToLocal(&name)) {
    JS_ReportOutOfMemory(aCx);
    return false;
  }
  return IdFromV8(aCx, name, aId);
}

bool IdToFunctionName(JSContext* aCx, JS::HandleId aId,
                      JS::MutableHandleString aName) {
  if (aId.isString()) {
    aName.set(aId.toString());
    return true;
  }
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope scope(isolate);
  if (aId.isInt()) {
    v8::Local<v8::String> text =
        v8::Integer::New(isolate, aId.toInt())
            ->ToString(isolate->GetCurrentContext())
            .ToLocalChecked();
    aName.set(AtomFromV8(aCx, text));
    return true;
  }
  if (aId.isSymbol()) {
    v8::Local<v8::Symbol> symbol = ToV8(aCx, aId.toSymbol());
    v8::Local<v8::Value> description = symbol->Description(isolate);
    v8::Local<v8::String> text = v8::String::Empty(isolate);
    if (description->IsString()) {
      text = v8::String::Concat(
          isolate, v8::String::NewFromUtf8Literal(isolate, "["),
          v8::String::Concat(isolate, description.As<v8::String>(),
                             v8::String::NewFromUtf8Literal(isolate, "]")));
    }
    aName.set(AtomFromV8(aCx, text));
    return true;
  }
  aName.set(nullptr);
  return true;
}

JSFunction* NewNativeFunctionImpl(JSContext* aCx, JSNative aNative,
                                  unsigned aNargs, unsigned aFlags,
                                  JS::HandleString aName,
                                  const JSJitInfo* aInfo, bool aExtended,
                                  JS::HandleObject aProto,
                                  v8::FunctionCallback aDirect) {
  AutoV8 v8(aCx);
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Context> ctx = v8.context();
  v8::TryCatch tryCatch(isolate);
  bool constructor = aFlags & JSFUN_CONSTRUCTOR;
  v8::Local<v8::Object> holder;
  if (!HolderTemplate(aCx)->NewInstance(ctx).ToLocal(&holder)) {
    v8.Check(tryCatch);
    return nullptr;
  }
  v8::Local<v8::Function> fn;
  static const bool sDirectOff = !!getenv("VGE_V8_DIRECT_OFF");
  v8::FunctionCallback direct = aDirect ? aDirect
                                : aInfo   ? aInfo->vgeDirect
                                          : nullptr;
  v8::FunctionCallback callback =
      direct && !sDirectOff ? direct : NativeFunctionCallback;
  if (!v8::Function::New(ctx, callback, holder, int(aNargs),
                         constructor ? v8::ConstructorBehavior::kAllow
                                     : v8::ConstructorBehavior::kThrow)
           .ToLocal(&fn)) {
    v8.Check(tryCatch);
    return nullptr;
  }
  JS::RootedString atom(aCx);
  if (aName) {
    atom = AtomizeCell(aCx, aName);
    fn->SetName(ToV8(aCx, atom.get()));
  }
  if (aProto) {
    if (fn->SetPrototype(ctx, ToV8(aCx, aProto)).IsNothing()) {
      v8.Check(tryCatch);
      return nullptr;
    }
  }
  Shape* shape =
      ShapeFor(aExtended ? &FunctionExtendedClass : &FunctionClass, aCx->realm());
  ObjectCell* cell = NewObjectCell(aCx, shape, fn, false);
  uint32_t flags = (constructor ? kFlagConstructor : 0) |
                   (aExtended ? kFlagExtended : 0) |
                   (uint32_t(aNargs) << kArgCountShift);
  JS::Value* slots = cell->fixedSlots();
  slots[kFlagsSlot] = JS::PrivateUint32Value(flags);
  slots[kNativeSlot] = JS::PrivateValue(reinterpret_cast<void*>(aNative));
  slots[kJitInfoSlot] = JS::PrivateValue(const_cast<JSJitInfo*>(aInfo));
  slots[kAtomSlot] = atom ? JS::StringValue(atom) : JS::UndefinedValue();
  AnchorCellOn(aCx, cell, holder);
  return reinterpret_cast<JSFunction*>(cell->asObject());
}

JSFunction* NewNativeFunction(JSContext* aCx, JSNative aNative,
                              unsigned aNargs, unsigned aFlags,
                              JS::HandleString aName, const JSJitInfo* aInfo) {
  return NewNativeFunctionImpl(aCx, aNative, aNargs, aFlags, aName, aInfo,
                               false, nullptr);
}

namespace {

const JSJitInfo* NormalizeTemplateInfo(const JSJitInfo* aInfo) {
  if (aInfo && aInfo->type() == JSJitInfo::OpType::TrampolineNative) {
    return nullptr;
  }
  return aInfo;
}

NativeTemplateKey TemplateKey(JSNative aNative, const JSJitInfo* aInfo,
                              unsigned aNargs, JS::HandleId aId,
                              unsigned aKind) {
  return NativeTemplateKey(aNative, NormalizeTemplateInfo(aInfo), aNargs, aKind,
                           aId.toString());
}

}  // namespace

NativeTemplate* FindNativeTemplate(JSContext* aCx, JSNative aNative,
                                   const JSJitInfo* aInfo, unsigned aNargs,
                                   JS::HandleId aId, unsigned aKind) {
  if (!aId.isString() || !StringCell::from(aId.toString())->tail.pinned) {
    return nullptr;
  }
  ClassesState& state = State(aCx);
  auto found = state.nativeTemplates.find(
      TemplateKey(aNative, aInfo, aNargs, aId, aKind));
  return found == state.nativeTemplates.end() ? nullptr : found->second.get();
}

NativeTemplate* CreateNativeTemplate(JSContext* aCx, JSNative aNative,
                                     const JSJitInfo* aInfo, unsigned aNargs,
                                     JS::HandleId aId, unsigned aKind,
                                     JS::HandleString aName) {
  if (!aId.isString() || !StringCell::from(aId.toString())->tail.pinned ||
      !aName) {
    return nullptr;
  }
  aInfo = NormalizeTemplateInfo(aInfo);
  v8::Isolate* isolate = aCx->isolate;
  v8::HandleScope scope(isolate);
  auto owned = std::make_unique<NativeTemplate>();
  NativeTemplate* record = owned.get();
  record->native = aNative;
  record->info = aInfo;
  record->nargs = aNargs;
  record->atom = PinAtom(AtomizeCell(aCx, aName));
  static const bool sDirectOff = !!getenv("VGE_V8_DIRECT_OFF");
  v8::FunctionCallback direct = aInfo ? aInfo->vgeDirect : nullptr;
  v8::FunctionCallback callback =
      direct && !sDirectOff ? direct : NativeFunctionCallback;
  const v8::CFunction* fast =
      direct && !sDirectOff && aInfo && aInfo->vgeFast ? aInfo->vgeFast()
                                                       : nullptr;
  v8::Local<v8::FunctionTemplate> tpl = v8::FunctionTemplate::New(
      isolate, callback,
      v8::External::New(isolate, record, kNativeTemplateExtTag),
      v8::Local<v8::Signature>(), int(aNargs),
      v8::ConstructorBehavior::kThrow,
      v8::SideEffectType::kHasSideEffect, fast);
  tpl->SetClassName(ToV8(aCx, record->atom));
  record->tpl.Reset(isolate, tpl);
  ClassesState& state = State(aCx);
  state.nativeTemplateSet.insert(record);
  state.nativeTemplates.emplace(
      TemplateKey(aNative, aInfo, aNargs, aId, aKind), std::move(owned));
  return record;
}

v8::Local<v8::Function> NativeTemplateFunction(JSContext* aCx,
                                               const NativeTemplate* aTemplate) {
  v8::Isolate* isolate = aCx->isolate;
  v8::Local<v8::Function> fn;
  if (!aTemplate->tpl.Get(isolate)
           ->GetFunction(isolate->GetCurrentContext())
           .ToLocal(&fn)) {
    return {};
  }
  return fn;
}

void NativeFunctionCallback(const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  JSContext* cx = CurrentContext();
  if (const NativeTemplate* record = NativeTemplateOfData(cx, aInfo.Data())) {
    v8::Local<v8::Function> callee = NativeTemplateFunction(cx, record);
    if (BindingStatsEnabled() && !cx->bindingStatsFallback) {
      CountBindingCall(cx, ObjectCell::from(ObjectFromV8(cx, callee)), false);
    }
    InvokeNative(cx, record->native,
                 RealmOfV8Context(cx, aInfo.GetIsolate()->GetCurrentContext()),
                 callee, aInfo);
    return;
  }
  v8::Local<v8::Object> holder = aInfo.Data().As<v8::Object>();
  Anchor* anchor = v8::Object::Unwrap<kAnchorTag, Anchor>(cx->isolate, holder);
  ObjectCell* cell = anchor->Cell();
  if (BindingStatsEnabled() && !cx->bindingStatsFallback) {
    CountBindingCall(cx, cell, false);
  }
  JSNative native =
      reinterpret_cast<JSNative>(cell->fixedSlots()[kNativeSlot].toPrivate());
  InvokeNative(cx, native, cell->shape->base.realm,
               ToV8(cx, cell->asObject()), aInfo);
}

const NativeTemplate* NativeTemplateOfData(JSContext* aCx,
                                           v8::Local<v8::Value> aData) {
  if (aData.IsEmpty()) {
    return nullptr;
  }
  if (aData->IsInt32()) {
    int32_t idx = aData.As<v8::Int32>()->Value();
    return idx >= 0 ? PrebakedNativeTemplateAt(aCx, uint32_t(idx)) : nullptr;
  }
  if (!aData->IsExternal()) {
    return nullptr;
  }
  return static_cast<const NativeTemplate*>(
      aData.As<v8::External>()->Value(kNativeTemplateExtTag));
}

const NativeTemplate* NativeTemplateOfFunction(JSContext* aCx,
                                               v8::Local<v8::Function> aFunction) {
  v8::Local<v8::Value> data = v8::vge::ApiFunctionData(aFunction);
  const NativeTemplate* record = NativeTemplateOfData(aCx, data);
  return record && State(aCx).nativeTemplateSet.count(record) ? record : nullptr;
}

ObjectCell* NativeTemplateCell(JSContext* aCx, const NativeTemplate* aTemplate,
                               v8::Local<v8::Function> aFunction) {
  JS::Realm* realm = aCx->realm();
  v8::Local<v8::Context> creation;
  if (aFunction->GetCreationContext(aCx->isolate).ToLocal(&creation)) {
    if (JS::Realm* owner = RealmOfV8Context(aCx, creation)) {
      realm = owner;
    }
  }
  Shape* shape = ShapeFor(&FunctionClass, realm);
  ObjectCell* cell = NewObjectCell(aCx, shape, aFunction, false);
  JS::Value* slots = cell->fixedSlots();
  slots[kFlagsSlot] =
      JS::PrivateUint32Value(uint32_t(aTemplate->nargs) << kArgCountShift);
  slots[kNativeSlot] =
      JS::PrivateValue(reinterpret_cast<void*>(aTemplate->native));
  slots[kJitInfoSlot] =
      JS::PrivateValue(const_cast<JSJitInfo*>(aTemplate->info));
  slots[kAtomSlot] = JS::StringValue(aTemplate->atom);
  cell->tail().managed = true;
  cell->tail().marked = 7;
  aCx->runtime->managedObjects.push_back(cell);
  return cell;
}

ObjectCell* CalleeCell(JSContext* aCx,
                       const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  v8::Local<v8::Value> data = aInfo.Data();
  if (const NativeTemplate* record = NativeTemplateOfData(aCx, data)) {
    v8::Local<v8::Function> fn = NativeTemplateFunction(aCx, record);
    return fn.IsEmpty() ? nullptr
                        : ObjectCell::from(ObjectFromV8(aCx, fn));
  }
  Anchor* anchor =
      v8::Object::Unwrap<kAnchorTag, Anchor>(aCx->isolate, data.As<v8::Object>());
  return anchor->Cell();
}

JS::Realm* CalleeRealm(JSContext* aCx,
                       const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
  v8::Local<v8::Value> data = aInfo.Data();
  if (NativeTemplateOfData(aCx, data)) {
    return RealmOfV8Context(aCx, aInfo.GetIsolate()->GetCurrentContext());
  }
  Anchor* anchor =
      v8::Object::Unwrap<kAnchorTag, Anchor>(aCx->isolate, data.As<v8::Object>());
  return anchor->Cell()->shape->base.realm;
}

JSFunction* SelfHostedFunction(JSContext* aCx, const char* aSelfHostedName,
                               JS::HandleId aId, unsigned aNargs) {
  JS::Realm* realm = aCx->realm();
  if (realm) {
    RealmExtra& extra = RealmData(realm);
    auto found = extra.selfHosted.find(aSelfHostedName);
    if (found != extra.selfHosted.end()) {
      v8::HandleScope scope(aCx->isolate);
      return reinterpret_cast<JSFunction*>(
          ObjectFromV8(aCx, found->second.Get(aCx->isolate)));
    }
  }
  JS_ReportErrorASCII(aCx, "self-hosted function %s is not available",
                      aSelfHostedName);
  return nullptr;
}

}

using namespace vge::jsapi;

JSFunction* JS_NewFunction(JSContext* aCx, JSNative aNative, unsigned aNargs,
                           unsigned aFlags, const char* aName) {
  JS::RootedString name(aCx);
  if (aName) {
    name = JS_AtomizeString(aCx, aName);
    if (!name) {
      return nullptr;
    }
  }
  return NewNativeFunctionImpl(aCx, aNative, aNargs, aFlags, name, nullptr,
                               false, nullptr);
}

JSFunction* JS::GetSelfHostedFunction(JSContext* aCx,
                                      const char* aSelfHostedName,
                                      JS::HandleId aId, unsigned aNargs) {
  return SelfHostedFunction(aCx, aSelfHostedName, aId, aNargs);
}

JSFunction* JS::NewFunctionFromSpec(JSContext* aCx, const JSFunctionSpec* aFs,
                                    JS::HandleId aId) {
  if (aFs->selfHostedName) {
    return SelfHostedFunction(aCx, aFs->selfHostedName, aId, aFs->nargs);
  }
  JS::RootedString name(aCx);
  if (!IdToFunctionName(aCx, aId, &name)) {
    return nullptr;
  }
  const JSJitInfo* info = aFs->call.info;
  if (info && info->type() == JSJitInfo::OpType::TrampolineNative) {
    info = nullptr;
  }
  return NewNativeFunctionImpl(aCx, aFs->call.op, aFs->nargs, aFs->flags, name,
                               info, false, nullptr);
}

JSFunction* JS::NewFunctionFromSpec(JSContext* aCx, const JSFunctionSpec* aFs) {
  JS::RootedId id(aCx);
  if (!PropertyNameToId(aCx, aFs->name, &id)) {
    return nullptr;
  }
  return JS::NewFunctionFromSpec(aCx, aFs, id);
}

JSObject* JS_GetFunctionObject(JSFunction* aFun) {
  return reinterpret_cast<JSObject*>(aFun);
}

JSFunction* JS_GetObjectFunction(JSObject* aObj) {
  if (JS::GetClass(aObj)->isJSFunction()) {
    return reinterpret_cast<JSFunction*>(aObj);
  }
  return nullptr;
}

bool JS_ObjectIsFunction(JSObject* aObj) {
  return JS::GetClass(aObj)->isJSFunction();
}

bool js::IsFunctionObject(JSObject* aObj) {
  return JS::GetClass(aObj)->isJSFunction();
}

bool JS_IsNativeFunction(JSObject* aFunObj, JSNative aCall) {
  if (!IsNativeCell(aFunObj)) {
    return false;
  }
  return Slots(aFunObj)[kNativeSlot].toPrivate() ==
         reinterpret_cast<void*>(aCall);
}

uint16_t JS_GetFunctionArity(JSFunction* aFun) {
  JSObject* obj = reinterpret_cast<JSObject*>(aFun);
  if (IsNativeCell(obj)) {
    return uint16_t(FlagsAndArgs(obj) >> kArgCountShift);
  }
  JSContext* cx = CurrentContext();
  AutoV8 v8(cx);
  v8::Local<v8::Value> length;
  v8::TryCatch tryCatch(cx->isolate);
  if (!V8Function(cx, obj)
           ->GetRealNamedProperty(v8.context(),
                                  v8::String::NewFromUtf8Literal(cx->isolate,
                                                                 "length"))
           .ToLocal(&length) ||
      !length->IsNumber()) {
    return 0;
  }
  return uint16_t(length.As<v8::Number>()->Value());
}

bool JS_GetFunctionLength(JSContext* aCx, JS::HandleFunction aFun,
                          uint16_t* aLength) {
  JSObject* obj = reinterpret_cast<JSObject*>(aFun.get());
  if (IsNativeCell(obj)) {
    *aLength = uint16_t(FlagsAndArgs(obj) >> kArgCountShift);
    return true;
  }
  AutoV8 v8(aCx);
  v8::TryCatch tryCatch(aCx->isolate);
  v8::Local<v8::Value> length;
  if (!V8Function(aCx, obj)
           ->Get(v8.context(),
                 v8::String::NewFromUtf8Literal(aCx->isolate, "length"))
           .ToLocal(&length)) {
    return v8.Check(tryCatch);
  }
  uint32_t value = 0;
  if (length->IsNumber()) {
    value = uint32_t(length.As<v8::Number>()->Value());
  }
  *aLength = uint16_t(value);
  return true;
}

bool JS_GetFunctionId(JSContext* aCx, JS::Handle<JSFunction*> aFun,
                      JS::MutableHandle<JSString*> aName) {
  aName.set(JS_GetMaybePartialFunctionId(aFun));
  return true;
}

JSString* JS_GetMaybePartialFunctionId(JSFunction* aFun) {
  JSObject* obj = reinterpret_cast<JSObject*>(aFun);
  if (IsNativeCell(obj)) {
    const JS::Value& atom = Slots(obj)[kAtomSlot];
    return atom.isString() ? atom.toString() : nullptr;
  }
  JSContext* cx = CurrentContext();
  v8::HandleScope scope(cx->isolate);
  return NameFromV8(cx, V8Function(cx, obj)->GetName());
}

bool JS_GetFunctionDisplayId(JSContext* aCx, JS::Handle<JSFunction*> aFun,
                             JS::MutableHandle<JSString*> aName) {
  aName.set(JS_GetMaybePartialFunctionDisplayId(aFun));
  return true;
}

JSString* JS_GetMaybePartialFunctionDisplayId(JSFunction* aFun) {
  JSObject* obj = reinterpret_cast<JSObject*>(aFun);
  if (IsNativeCell(obj)) {
    const JS::Value& atom = Slots(obj)[kAtomSlot];
    return atom.isString() ? atom.toString() : nullptr;
  }
  JSContext* cx = CurrentContext();
  v8::HandleScope scope(cx->isolate);
  return NameFromV8(cx, V8Function(cx, obj)->GetDebugName());
}

bool JS_IsBuiltinEvalFunction(JSFunction* aFun) {
  return IsBuiltinOf(reinterpret_cast<JSObject*>(aFun), &RealmExtra::eval);
}

bool JS_IsBuiltinFunctionConstructor(JSFunction* aFun) {
  return IsBuiltinOf(reinterpret_cast<JSObject*>(aFun),
                     &RealmExtra::functionCtor);
}

JSFunction* JS_ValueToFunction(JSContext* aCx, JS::HandleValue aValue) {
  if (aValue.isObject() && JS::GetClass(&aValue.toObject())->isJSFunction()) {
    return reinterpret_cast<JSFunction*>(&aValue.toObject());
  }
  js::ReportIsNotFunction(aCx, aValue);
  return nullptr;
}

bool js::ReportIsNotFunction(JSContext* aCx, JS::HandleValue aValue) {
  JS::RootedString source(aCx, JS_ValueToSource(aCx, aValue));
  if (!source) {
    return false;
  }
  JS::UniqueChars bytes = JS_EncodeStringToUTF8(aCx, source);
  if (!bytes) {
    return false;
  }
  return ReportJSError(aCx, JSMSG_NOT_FUNCTION, bytes.get());
}

bool js::ForwardToNative(JSContext* aCx, JSNative aNative,
                         const JS::CallArgs& aArgs) {
  return aNative(aCx, aArgs.length(), aArgs.base());
}

JSFunction* js::DefineFunctionWithReserved(JSContext* aCx, JSObject* aObjArg,
                                           const char* aName, JSNative aCall,
                                           unsigned aNargs, unsigned aAttrs) {
  JS::RootedObject obj(aCx, aObjArg);
  JS::RootedString name(aCx, JS_AtomizeString(aCx, aName));
  if (!name) {
    return nullptr;
  }
  JS::RootedId id(aCx, JS::PropertyKey::NonIntAtom(name));
  JS::RootedObject fun(aCx, reinterpret_cast<JSObject*>(NewNativeFunctionImpl(
                                aCx, aCall, aNargs, aAttrs, name, nullptr, true,
                                nullptr)));
  if (!fun) {
    return nullptr;
  }
  if (!JS_DefinePropertyById(aCx, obj, id, fun, aAttrs & ~JSFUN_FLAGS_MASK)) {
    return nullptr;
  }
  return reinterpret_cast<JSFunction*>(fun.get());
}

JSFunction* js::NewFunctionWithReserved(JSContext* aCx, JSNative aNative,
                                        unsigned aNargs, unsigned aFlags,
                                        const char* aName) {
  JS::RootedString name(aCx);
  if (aName) {
    name = JS_AtomizeString(aCx, aName);
    if (!name) {
      return nullptr;
    }
  }
  return NewNativeFunctionImpl(aCx, aNative, aNargs, aFlags, name, nullptr,
                               true, nullptr);
}

JSFunction* js::NewFunctionByIdWithReserved(JSContext* aCx, JSNative aNative,
                                            unsigned aNargs, unsigned aFlags,
                                            jsid aId) {
  JS::RootedString name(aCx, aId.isString() ? aId.toString() : nullptr);
  return NewNativeFunctionImpl(aCx, aNative, aNargs, aFlags, name, nullptr,
                               true, nullptr);
}

JSFunction* js::NewFunctionByIdWithReservedAndProto(
    JSContext* aCx, JSNative aNative, JS::HandleObject aProto, unsigned aNargs,
    unsigned aFlags, jsid aId) {
  JS::RootedString name(aCx, aId.isString() ? aId.toString() : nullptr);
  return NewNativeFunctionImpl(aCx, aNative, aNargs, aFlags, name, nullptr,
                               true, aProto);
}

namespace vge::jsapi {

JSFunction* NewDirectConstructor(
    JSContext* aCx, JSNative aNative, JS::Handle<JSObject*> aProto,
    unsigned aNargs, jsid aName,
    void (*aDirect)(const v8::FunctionCallbackInfo<v8::Value>&)) {
  JS::RootedString name(aCx, aName.isString() ? aName.toString() : nullptr);
  return NewNativeFunctionImpl(aCx, aNative, aNargs, JSFUN_CONSTRUCTOR, name,
                               nullptr, true, aProto, aDirect);
}

}

const JS::Value& js::GetFunctionNativeReserved(JSObject* aFun, size_t aWhich) {
  return Slots(aFun)[kFirstExtendedSlot + aWhich];
}

void js::SetFunctionNativeReserved(JSObject* aFun, size_t aWhich,
                                   const JS::Value& aVal) {
  Slots(aFun)[kFirstExtendedSlot + aWhich] = aVal;
  SlotWriteBarrier(CurrentContext(), aVal);
}

bool js::FunctionHasNativeReserved(JSObject* aFun) {
  return JS::GetClass(aFun) == &FunctionExtendedClass;
}

JSScript* JS_GetFunctionScript(JSContext* aCx, JS::HandleFunction aFun) {
  JSObject* obj = reinterpret_cast<JSObject*>(aFun.get());
  if (IsNativeCell(obj)) {
    return nullptr;
  }
  v8::HandleScope scope(aCx->isolate);
  return ScriptForFunction(aCx, V8Function(aCx, obj));
}

bool JS::PropertySpecNameToPermanentId(JSContext* aCx,
                                       JSPropertySpec::Name aName,
                                       jsid* aIdp) {
  JS::MutableHandleId id = JS::MutableHandleId::fromMarkedLocation(aIdp);
  if (aName.isSymbol()) {
    return PropertyNameToId(aCx, aName, id);
  }
  std::unordered_map<const char*, JSString*>& names =
      aCx->runtime->permanentNames;
  auto found = names.find(aName.string());
  if (found != names.end()) {
    id.set(JS::PropertyKey::NonIntAtom(found->second));
    return true;
  }
  if (!PropertyNameToId(aCx, aName, id)) {
    return false;
  }
  if (id.isString()) {
    names.emplace(aName.string(), PinAtom(id.toString()));
  }
  return true;
}

bool JS::PropertySpecNameEqualsId(JSPropertySpec::Name aName,
                                  JS::HandleId aId) {
  if (aName.isSymbol()) {
    if (!aId.isSymbol()) {
      return false;
    }
    SymbolCell* cell = SymbolCell::from(aId.toSymbol());
    if (cell->code == uint32_t(aName.symbol())) {
      return true;
    }
    if (cell->code != uint32_t(JS::SymbolCode::WellKnownAPILimit)) {
      return false;
    }
    JSContext* cx = CurrentContext();
    JS::Symbol* wellKnown = WellKnownSymbol(cx, aName.symbol());
    return wellKnown == aId.toSymbol();
  }
  return IdIsAsciiName(aId, aName.string());
}
