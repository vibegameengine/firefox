/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef nsWrapperCacheInline_h_
#define nsWrapperCacheInline_h_

#include "js/RootingAPI.h"
#include "js/TracingAPI.h"
#include "nsWrapperCache.h"

inline JSObject* nsWrapperCache::GetWrapperPreserveColor() const {
  JSObject* obj = WrapperIsAnchor()
                      ? vge::jsapi::AnchorMaterializeCell(WrapperAnchor(),
                                                          "preserve-color")
                      : GetWrapperMaybeDead();
  if (obj && js::gc::EdgeNeedsSweepUnbarriered(&obj)) {
    // The object has been found to be dead and is in the process of being
    // finalized, so don't let the caller see it.
    // Don't clear the cache though: this happens when a new wrapper is created
    // for this native or when the wrapper is finalized.
    return nullptr;
  }
  return obj;
}

inline JSObject* nsWrapperCache::GetWrapper() const {
  JSObject* obj = GetWrapperPreserveColor();
  if (obj) {
    JS::ExposeObjectToActiveJS(obj);
  }
  return obj;
}

inline bool nsWrapperCache::HasKnownLiveWrapper() const {
  if (WrapperIsAnchor()) {
    return vge::jsapi::AnchorIsKnownLive(WrapperAnchor());
  }
  // If we have a wrapper and it's not gray in the GC-marking sense, that means
  // that we can't be cycle-collected.  That's because the wrapper is being kept
  // alive by the JS engine (and not just due to being traced from some
  // cycle-collectable thing), and the wrapper holds us alive, so we know we're
  // not collectable.
  JSObject* o = GetWrapperPreserveColor();
  return o && !JS::ObjectIsMarkedGray(o);
}

struct SearchGrayCallbacks final : public TraceCallbacks {
  static void Check(JS::GCCellPtr aGCThing, void* aClosure) {
    bool* hasGrayObjects = static_cast<bool*>(aClosure);
    if (!*hasGrayObjects && aGCThing && JS::GCThingIsMarkedGray(aGCThing)) {
      *hasGrayObjects = true;
    }
  }
  virtual void Trace(JS::Heap<JS::Value>* aPtr, const char*,
                     void* aClosure) const override {
    if (aPtr->unbarrieredGet().isGCThing()) {
      Check(aPtr->unbarrieredGet().toGCCellPtr(), aClosure);
    }
  }
  virtual void Trace(JS::Heap<jsid>* aPtr, const char*,
                     void* aClosure) const override {
    if (aPtr->unbarrieredGet().isGCThing()) {
      Check(aPtr->unbarrieredGet().toGCCellPtr(), aClosure);
    }
  }
  virtual void Trace(JS::Heap<JSObject*>* aPtr, const char*,
                     void* aClosure) const override {
    if (*aPtr) {
      Check(JS::GCCellPtr(aPtr->unbarrieredGet()), aClosure);
    }
  }
  virtual void Trace(nsWrapperCache* aPtr, const char*,
                     void* aClosure) const override {
    bool* hasGrayObjects = static_cast<bool*>(aClosure);
    if (*hasGrayObjects) {
      return;
    }
    if (aPtr->WrapperIsAnchor()) {
      if (!vge::jsapi::AnchorIsKnownLive(aPtr->WrapperAnchor())) {
        *hasGrayObjects = true;
      }
      return;
    }
    if (JSObject* obj = aPtr->GetWrapperPreserveColor()) {
      Check(JS::GCCellPtr(obj), aClosure);
    }
  }
  virtual void Trace(JS::TenuredHeap<JSObject*>* aPtr, const char*,
                     void* aClosure) const override {
    if (*aPtr) {
      Check(JS::GCCellPtr(aPtr->unbarrieredGetPtr()), aClosure);
    }
  }
  virtual void Trace(JS::Heap<JSString*>* aPtr, const char*,
                     void* aClosure) const override {
    if (*aPtr) {
      Check(JS::GCCellPtr(aPtr->unbarrieredGet()), aClosure);
    }
  }
  virtual void Trace(JS::Heap<JSScript*>* aPtr, const char*,
                     void* aClosure) const override {
    if (*aPtr) {
      Check(JS::GCCellPtr(aPtr->unbarrieredGet()), aClosure);
    }
  }
  virtual void Trace(JS::Heap<JSFunction*>* aPtr, const char*,
                     void* aClosure) const override {
    if (*aPtr) {
      Check(JS::GCCellPtr(aPtr->unbarrieredGet()), aClosure);
    }
  }
};

inline bool nsWrapperCache::HasNothingToTrace(nsISupports* aThis) {
  nsXPCOMCycleCollectionParticipant* participant = nullptr;
  CallQueryInterface(aThis, &participant);
  bool hasGrayObjects = false;
  participant->Trace(aThis, SearchGrayCallbacks(), &hasGrayObjects);
  return !hasGrayObjects;
}

inline bool nsWrapperCache::HasKnownLiveWrapperAndDoesNotNeedTracing(
    nsISupports* aThis) {
  return HasKnownLiveWrapper() && HasNothingToTrace(aThis);
}

inline void nsWrapperCache::MarkWrapperLive() {
  if (WrapperIsAnchor()) {
    vge::jsapi::AnchorMarkLive(WrapperAnchor());
    return;
  }
  // Just call GetWrapper and ignore the return value.  It will do the
  // gray-unmarking for us.
  GetWrapper();
}

#endif /* nsWrapperCache_h_ */
