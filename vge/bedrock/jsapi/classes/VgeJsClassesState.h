#ifndef vge_bedrock_jsapi_classes_VgeJsClassesState_h
#define vge_bedrock_jsapi_classes_VgeJsClassesState_h

#include <array>
#include <map>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <utility>
#include <vector>

#include "VgeJsInternal.h"
#include "js/CallAndConstruct.h"
#include "js/ErrorReport.h"
#include "js/Exception.h"
#include "js/GlobalObject.h"
#include "js/Principals.h"
#include "js/PropertyAndElement.h"
#include "js/PropertyDescriptor.h"
#include "js/PropertySpec.h"
#include "js/ProtoKey.h"
#include "js/Realm.h"
#include "js/RealmOptions.h"
#include "js/Wrapper.h"
#include "js/friend/ErrorMessages.h"
#include "js/friend/WindowProxy.h"

namespace vge::jsapi {

extern const JSClass FunctionClass;
extern const JSClass FunctionExtendedClass;
extern const JSClass PlainObjectClass;
extern const JSClass DataViewClasses[3];

struct CopiedProperty {
  v8::Global<v8::Name> name;
  v8::Global<v8::Value> getter;
  v8::Global<v8::Value> setter;
  v8::Global<v8::Value> value;
  v8::PropertyAttribute attributes = v8::None;
  bool accessor = false;
};

struct CopiedProperties {
  v8::Global<v8::Object> source;
  std::vector<CopiedProperty> properties;
};

struct RealmExtra {
  v8::Global<v8::Object> ctors[JSProto_LIMIT];
  v8::Global<v8::Object> protos[JSProto_LIMIT];
  JSObject* objectProto = nullptr;
  JSObject* functionProto = nullptr;
  v8::Global<v8::Function> eval;
  v8::Global<v8::Function> functionCtor;
  v8::Global<v8::Function> isExtensible;
  v8::Global<v8::Function> reflectSet;
  v8::Global<v8::Object> iteratorProto;
  v8::Global<v8::Object> asyncIteratorProto;
  v8::Global<v8::Object> mapIteratorProto;
  v8::Global<v8::Object> setIteratorProto;
  v8::Global<v8::Object> arrayIteratorProto;
  v8::Global<v8::Value> arrayValues;
  v8::Global<v8::Value> arrayIteratorNext;
  v8::Global<v8::Object> keyObject;
  v8::Global<v8::Object> innerGlobal;
  v8::Global<v8::Array> boilerplates;
  v8::Global<v8::Value> domainToken;
  std::unordered_map<std::string, v8::Global<v8::Function>> selfHosted;
  std::unordered_map<const void*, CopiedProperties> copiedProperties;
  std::unordered_map<const void*, v8::Global<v8::Object>> unforgeableBoilerplates;
  struct ProtoBoilerplateKeyHash {
    size_t operator()(const std::pair<const JSClass*, const void*>& aKey) const {
      return std::hash<const void*>()(aKey.first) ^
             (std::hash<const void*>()(aKey.second) * 0x9E3779B97F4A7C15ull);
    }
  };
  std::unordered_map<std::pair<const JSClass*, const void*>,
                     v8::Global<v8::Object>, ProtoBoilerplateKeyHash>
      protoBoilerplates;
  bool firedOnNewGlobal = false;
  bool prebakedWindowProps = false;
};

struct CompartmentExtra {
  std::unordered_map<JSObject*, v8::Global<v8::Object>> wrappers;
  v8::Global<v8::Value> securityToken;
};

struct NativeTemplate {
  JSNative native = nullptr;
  const JSJitInfo* info = nullptr;
  unsigned nargs = 0;
  unsigned flags = 0;
  JSString* atom = nullptr;
  v8::Global<v8::FunctionTemplate> tpl;
};

using NativeTemplateKey =
    std::tuple<JSNative, const JSJitInfo*, unsigned, unsigned, const void*>;

struct NativeTemplateKeyHash {
  size_t operator()(const NativeTemplateKey& aKey) const {
    size_t hash = std::hash<const void*>()(
        reinterpret_cast<const void*>(std::get<0>(aKey)));
    hash = hash * 31 + std::hash<const void*>()(std::get<1>(aKey));
    hash = hash * 31 + std::get<2>(aKey);
    hash = hash * 31 + std::get<3>(aKey);
    return hash * 31 + std::hash<const void*>()(std::get<4>(aKey));
  }
};

struct ProtoTemplateEntry {
  v8::Global<v8::FunctionTemplate> ft;
  bool isProtoTemplate = false;
  std::vector<const JSFunctionSpec*> extraFuncs;
  std::vector<const JSPropertySpec*> extraProps;
  std::vector<const void*> extraConsts;
};

using ProtoEnabledMask = std::array<uint64_t, 4>;
using ProtoTemplateKey = std::pair<const JSClass*, ProtoEnabledMask>;

struct ProtoTemplateKeyHash {
  size_t operator()(const ProtoTemplateKey& aKey) const {
    size_t h = std::hash<const void*>()(aKey.first);
    for (uint64_t w : aKey.second) {
      h ^= std::hash<uint64_t>()(w) * 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    }
    return h;
  }
};

struct ClassesState {
  JSRuntime* runtime = nullptr;
  std::unordered_map<NativeTemplateKey, std::unique_ptr<NativeTemplate>,
                     NativeTemplateKeyHash>
      nativeTemplates;
  std::unordered_set<const NativeTemplate*> nativeTemplateSet;
  std::unordered_map<ProtoTemplateKey, std::unique_ptr<ProtoTemplateEntry>,
                     ProtoTemplateKeyHash>
      protoTemplates;
  std::unordered_map<const JSClass*, v8::Global<v8::FunctionTemplate>>
      templates;
  v8::Global<v8::ObjectTemplate> holderTemplate;
  v8::Global<v8::Value> securityToken;
  v8::Global<v8::Private> immutableProtoKey;
  std::unordered_map<JS::Realm*, RealmExtra*> realms;
  std::unordered_map<JS::Compartment*, CompartmentExtra*> compartments;
  JSDestroyPrincipalsOp destroyPrincipals = nullptr;
  JSReadPrincipalsOp readPrincipals = nullptr;
  const js::DOMCallbacks* domCallbacks = nullptr;
  js::ScriptEnvironmentPreparer* environmentPreparer = nullptr;
  js::PreserveWrapperCallback preserveWrapper = nullptr;
  js::HasReleasedWrapperCallback hasReleasedWrapper = nullptr;
  std::vector<JSObject*> pendingPreservations;
  std::vector<std::pair<JS::Value*, const char*>> rawRoots;
  bool rawRootTracerInstalled = false;
  bool allowContentJS = true;
  void (*scriptPrivateAddRef)(const JS::Value&) = nullptr;
  void (*scriptPrivateRelease)(const JS::Value&) = nullptr;
  std::vector<uintptr_t> hiddenCallerDepths;
  std::vector<std::pair<JSObject*, jsid>> resolving;
  JSObject* testingFunctions = nullptr;
  std::unordered_map<uint32_t, v8::Global<v8::Symbol>> fallbackSymbols;
  std::unordered_map<uint32_t, std::unique_ptr<NativeTemplate>>
      prebakedNativeTemplates;
  std::unordered_map<const void*, v8::Global<v8::FunctionTemplate>>
      prebakedProtoTemplates;
};

ClassesState& State(JSContext* aCx);
RealmExtra& RealmData(JS::Realm* aRealm);
CompartmentExtra& CompartmentData(JS::Compartment* aCompartment);

JS::Realm* RealmOfCell(JSObject* aObj);
v8::Local<v8::Object> ScriptTarget(JSContext* aCx, JSObject* aObj);
bool IsGlobalCell(JSObject* aObj);

void ThrowPendingToV8(JSContext* aCx);
void SlotWriteBarrier(JSContext* aCx, const JS::Value& aValue);
bool IdIsAsciiName(jsid aId, const char* aName);
JSObject* NewPlainObjectWithProto(JSContext* aCx, JS::HandleObject aProto);
bool ReportJSError(JSContext* aCx, unsigned aErrorNumber, const char* aArg0 = nullptr,
                   const char* aArg1 = nullptr, const char* aArg2 = nullptr);
bool CopyUnforgeablePropertiesToV8(JSContext* aCx, v8::Local<v8::Context> aCtx,
                                   v8::Local<v8::Object> aDst, JSObject* aSrc);

v8::Local<v8::ObjectTemplate> HolderTemplate(JSContext* aCx);
void AnchorCellOn(JSContext* aCx, ObjectCell* aCell, v8::Local<v8::Object> aHolder);

void InvokeNative(JSContext* aCx, JSNative aNative, JS::Realm* aRealm,
                  v8::Local<v8::Object> aCallee,
                  const v8::FunctionCallbackInfo<v8::Value>& aInfo);
void NativeFunctionCallback(const v8::FunctionCallbackInfo<v8::Value>& aInfo);
const NativeTemplate* PrebakedNativeTemplateAt(JSContext* aCx, uint32_t aIndex);

const NativeTemplate* NativeTemplateOfData(JSContext* aCx,
                                           v8::Local<v8::Value> aData);
const NativeTemplate* NativeTemplateOfFunction(JSContext* aCx,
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
ObjectCell* NativeTemplateCell(JSContext* aCx, const NativeTemplate* aTemplate,
                               v8::Local<v8::Function> aFunction);
ObjectCell* CalleeCell(JSContext* aCx,
                       const v8::FunctionCallbackInfo<v8::Value>& aInfo);
JS::Realm* CalleeRealm(JSContext* aCx,
                       const v8::FunctionCallbackInfo<v8::Value>& aInfo);

JSFunction* NewNativeFunctionImpl(JSContext* aCx, JSNative aNative,
                                  unsigned aNargs, unsigned aFlags,
                                  JS::HandleString aName,
                                  const JSJitInfo* aInfo, bool aExtended,
                                  JS::HandleObject aProto,
                                  v8::FunctionCallback aDirect = nullptr);
JSFunction* SelfHostedFunction(JSContext* aCx, const char* aSelfHostedName,
                               JS::HandleId aId, unsigned aNargs);
bool IdToFunctionName(JSContext* aCx, JS::HandleId aId,
                      JS::MutableHandleString aName);
JS::Symbol* WellKnownSymbol(JSContext* aCx, JS::SymbolCode aCode);
bool PropertyNameToId(JSContext* aCx, JSPropertySpec::Name aName,
                      JS::MutableHandleId aId);

void CaptureRealmIntrinsics(JSContext* aCx, JS::Realm* aRealm,
                            v8::Local<v8::Context> aContext);
void KeepRealmIntrinsics(JSContext* aCx, JS::Realm* aRealm,
                         v8::Local<v8::Context> aContext);
v8::Local<v8::Private> RealmPrivateKey(v8::Isolate* aIsolate, const char* aName);
void KeepOnRealmGlobal(JSContext* aCx, JS::Realm* aRealm,
                       v8::Local<v8::Context> aContext, const char* aName,
                       v8::Local<v8::Value> aValue);
JSProtoKey StandardKeyOf(JSContext* aCx, JSObject* aObj, bool* aIsPrototype);
const char* StandardClassName(JSProtoKey aKey);
bool IsDeselectedConstructor(JS::Realm* aRealm, JSProtoKey aKey);

}

#endif
