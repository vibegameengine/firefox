#ifndef vge_bedrock_jsapi_VgeJsGlobalNames_h
#define vge_bedrock_jsapi_VgeJsGlobalNames_h

#include "js/GCVector.h"
#include "js/Id.h"
#include "js/RootingAPI.h"

struct JSContext;
class JSObject;

namespace vge::jsapi {

bool InstallLazyGlobalNames(JSContext* aCx, JS::Handle<JSObject*> aGlobal,
                            JS::Handle<JS::StackGCVector<jsid>> aNames);

}

#endif
