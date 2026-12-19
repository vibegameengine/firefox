#include "VgeWrapperStand.h"

#include <stdio.h>

#include <string>

#include "VgeJsInternal.h"
#include "js/GCVector.h"
#include "js/Object.h"
#include "js/PropertyAndElement.h"
#include "js/RootingAPI.h"
#include "js/String.h"
#include "js/Wrapper.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/HTMLBodyElement.h"
#include "mozilla/dom/ScriptSettings.h"
#include "nsIGlobalObject.h"
#include "nsJSEnvironment.h"
#include "nsTextNode.h"
#include "xpcpublic.h"

namespace vge::bedrock {

namespace {

constexpr size_t kReuseLimit = 100000;
constexpr int32_t kObjectValue = 7391041;
constexpr int32_t kNodeValue = 7391042;

void CollectRounds() {
  for (int round = 0; round < 3; round++) {
    nsJSContext::GarbageCollectNow(JS::GCReason::API);
    nsJSContext::CycleCollectNow(mozilla::CCReason::API);
    nsJSContext::GarbageCollectNow(JS::GCReason::API);
  }
}

JSObject* WrapIntoSystem(JSContext* aCx, JSObject* aScope, JSObject* aTarget,
                         const char* aName) {
  JSAutoRealm inSystem(aCx, aScope);
  JS::Rooted<JSObject*> wrapper(aCx, aTarget);
  if (!JS_WrapObject(aCx, &wrapper)) {
    printf("wrapper stand: %s FAIL JS_WrapObject\n", aName);
    return nullptr;
  }
  const bool isXray = xpc::IsXrayWrapper(wrapper);
  const bool unwrapsToTarget = js::UncheckedUnwrap(wrapper) == aTarget;
  printf("wrapper stand: %s wrapper is Xray %s, unwraps to target %s\n", aName,
         isXray ? "yes" : "no", unwrapsToTarget ? "yes" : "no");
  return isXray && unwrapsToTarget ? wrapper.get() : nullptr;
}

bool ReadValue(JSObject* aScope, JS::Handle<JSObject*> aXray,
               const char* aName, const char* aProperty, int32_t aExpected) {
  mozilla::dom::AutoJSAPI jsapi;
  if (!jsapi.Init(aScope)) {
    printf("wrapper stand: %s cannot enter system scope\n", aName);
    return false;
  }
  JSContext* cx = jsapi.cx();
  JS::Rooted<JS::Value> value(cx);
  if (!JS_GetProperty(cx, aXray, aProperty, &value)) {
    printf("wrapper stand: %s read through Xray threw\n", aName);
    return false;
  }
  if (value.isString()) {
    bool matches = false;
    const std::string expected = std::to_string(aExpected);
    if (!JS_StringEqualsAscii(cx, value.toString(), expected.c_str(),
                              expected.size(), &matches)) {
      return false;
    }
    printf("wrapper stand: %s %s through Xray %s\n", aName, aProperty,
           matches ? expected.c_str() : "WRONG string");
    return matches;
  }
  const bool matches = value.isInt32() && value.toInt32() == aExpected;
  printf("wrapper stand: %s %s through Xray %s\n", aName, aProperty,
         matches ? std::to_string(aExpected).c_str()
         : value.isInt32() ? ("WRONG " + std::to_string(value.toInt32())).c_str()
                           : "WRONG type");
  return matches;
}

bool CheckRetained(JSObject* aScope, JS::Handle<JSObject*> aXray,
                   JSObject* aTarget, const char* aName,
                   const char* aProperty, int32_t aExpected) {
  const bool live = vge::jsapi::ObjectCellLive(aTarget);
  printf("wrapper stand: %s target cell after collections %s\n", aName,
         live ? "live" : "DEAD");
  if (!live) {
    printf("wrapper stand: %s FAIL Xray did not hold its target\n", aName);
    return false;
  }
  if (!ReadValue(aScope, aXray, aName, aProperty, aExpected)) {
    printf("wrapper stand: %s FAIL read through Xray\n", aName);
    return false;
  }
  printf("wrapper stand: %s PASS\n", aName);
  return true;
}

}

bool RunWrapperStand(mozilla::dom::Document* aDocument) {
  nsIGlobalObject* pageGlobal = aDocument->GetScopeObject();
  JSObject* scope = xpc::PrivilegedJunkScope();
  mozilla::dom::Element* body = aDocument->GetBody();
  if (!pageGlobal || !scope || !body) {
    printf("wrapper stand: FAIL no page global, system scope or body\n");
    return false;
  }
  JS::Compartment* systemCompartment = JS::GetCompartment(scope);
  JS::PersistentRooted<JSObject*> objectXray;
  JS::PersistentRooted<JSObject*> nodeXray;
  JSObject* objectTarget = nullptr;
  JSObject* nodeTarget = nullptr;
  {
    mozilla::dom::AutoJSAPI jsapi;
    if (!jsapi.Init(pageGlobal)) {
      printf("wrapper stand: FAIL cannot enter page realm\n");
      return false;
    }
    JSContext* cx = jsapi.cx();
    JS::Rooted<JSObject*> plain(cx, JS_NewPlainObject(cx));
    if (!plain || !JS_DefineProperty(cx, plain, "vgeValue", kObjectValue,
                                     JSPROP_ENUMERATE)) {
      printf("wrapper stand: FAIL content object\n");
      return false;
    }
    objectTarget = plain;
    JSObject* wrapper = WrapIntoSystem(cx, scope, objectTarget, "object");
    if (!wrapper) {
      return false;
    }
    objectXray.init(cx, wrapper);

    RefPtr<nsTextNode> text =
        aDocument->CreateTextNode(NS_ConvertASCIItoUTF16(
            std::to_string(kNodeValue).c_str()));
    mozilla::IgnoredErrorResult rv;
    body->AppendChild(*text, rv);
    if (rv.Failed()) {
      printf("wrapper stand: FAIL append text\n");
      return false;
    }
    JS::Rooted<JS::Value> reflector(cx);
    if (!mozilla::dom::GetOrCreateDOMReflector(cx, text.get(), &reflector)) {
      printf("wrapper stand: FAIL no reflector\n");
      return false;
    }
    nodeTarget = &reflector.toObject();
    wrapper = WrapIntoSystem(cx, scope, nodeTarget, "node");
    if (!wrapper) {
      return false;
    }
    nodeXray.init(cx, wrapper);
    body->RemoveChild(*text, rv);
    if (rv.Failed()) {
      printf("wrapper stand: FAIL remove text\n");
      return false;
    }
    printf("wrapper stand: node preserving wrapper before collections %s\n",
           text->PreservingWrapper() ? "YES" : "no");
  }

  CollectRounds();
  const bool objectPassed = CheckRetained(scope, objectXray, objectTarget,
                                          "object", "vgeValue", kObjectValue);
  const bool nodePassed =
      CheckRetained(scope, nodeXray, nodeTarget, "node", "data", kNodeValue);
  if (!objectPassed || !nodePassed) {
    objectXray.reset();
    nodeXray.reset();
    printf("wrapper stand: part 1 FAIL\n");
    printf("wrapper stand: part 2 not run\n");
    return false;
  }
  printf("wrapper stand: part 1 PASS\n");

  const size_t sizeWithEntry = vge::jsapi::WrapperMapSize(systemCompartment);
  const bool hadEntry =
      vge::jsapi::WrapperMapHas(systemCompartment, nodeTarget);
  objectXray.reset();
  nodeXray.reset();
  CollectRounds();
  const bool targetDied = !vge::jsapi::ObjectCellLive(nodeTarget);
  const size_t sizeAfter = vge::jsapi::WrapperMapSize(systemCompartment);
  const bool hasEntry =
      vge::jsapi::WrapperMapHas(systemCompartment, nodeTarget);
  printf("wrapper stand: node target died %s; map entry before %s, after %s; "
         "map size %zu -> %zu\n",
         targetDied ? "yes" : "NO", hadEntry ? "yes" : "no",
         hasEntry ? "YES" : "no", sizeWithEntry, sizeAfter);

  mozilla::dom::AutoJSAPI jsapi;
  if (!jsapi.Init(pageGlobal)) {
    printf("wrapper stand: FAIL cannot enter page realm\n");
    return false;
  }
  JSContext* cx = jsapi.cx();
  JS::RootedVector<JSObject*> fresh(cx);
  nsTArray<RefPtr<nsTextNode>> freshNodes;
  JS::Rooted<JSObject*> reused(cx);
  for (size_t i = 0; i < kReuseLimit && !reused; i++) {
    RefPtr<nsTextNode> node = aDocument->CreateTextNode(u"vge-reuse"_ns);
    JS::Rooted<JS::Value> reflector(cx);
    if (!mozilla::dom::GetOrCreateDOMReflector(cx, node.get(), &reflector) ||
        !fresh.append(&reflector.toObject())) {
      printf("wrapper stand: FAIL allocating reuse reflectors\n");
      return false;
    }
    freshNodes.AppendElement(node);
    if (&reflector.toObject() == nodeTarget) {
      reused = &reflector.toObject();
    }
  }
  printf("wrapper stand: address reused %s after %zu reflectors\n",
         reused ? "yes" : "no", fresh.length());
  if (!reused) {
    printf("wrapper stand: FAIL condition not reproduced\n");
    return false;
  }
  bool leadsToNew = false;
  {
    JSAutoRealm inSystem(cx, scope);
    JS::Rooted<JSObject*> wrapper(cx, reused);
    if (!JS_WrapObject(cx, &wrapper)) {
      printf("wrapper stand: FAIL JS_WrapObject of reused address\n");
      return false;
    }
    leadsToNew = js::UncheckedUnwrap(wrapper) == reused.get();
  }
  printf("wrapper stand: wrapper of reused address leads to new target %s\n",
         leadsToNew ? "yes" : "NO");
  const bool part2 = targetDied && hadEntry && !hasEntry && leadsToNew;
  printf("wrapper stand: part 2 %s\n", part2 ? "PASS" : "FAIL");
  return part2;
}

}
