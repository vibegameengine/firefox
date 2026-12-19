#ifndef js_friend_VgeSecurity_h
#define js_friend_VgeSecurity_h

#include "jstypes.h"

namespace JS {
class Realm;
}

namespace vge::jsapi {

JS_PUBLIC_API void RealmDocumentDomainChanged(JS::Realm* aRealm);

}

#endif
