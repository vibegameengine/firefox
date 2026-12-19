/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef GPU_OBJECT_MODEL_H_
#define GPU_OBJECT_MODEL_H_

#include "mozilla/webgpu/WebGPUTypes.h"
#include <functional>

#include "nsString.h"
#include "nsWrapperCache.h"

class nsIGlobalObject;

struct WGPUAdapterImpl;
struct WGPUBindGroupImpl;
struct WGPUBindGroupLayoutImpl;
struct WGPUBufferImpl;
struct WGPUCommandBufferImpl;
struct WGPUCommandEncoderImpl;
struct WGPUComputePassEncoderImpl;
struct WGPUComputePipelineImpl;
struct WGPUDeviceImpl;
struct WGPUExternalTextureImpl;
struct WGPUInstanceImpl;
struct WGPUPipelineLayoutImpl;
struct WGPUQuerySetImpl;
struct WGPUQueueImpl;
struct WGPURenderBundleImpl;
struct WGPURenderBundleEncoderImpl;
struct WGPURenderPassEncoderImpl;
struct WGPURenderPipelineImpl;
struct WGPUSamplerImpl;
struct WGPUShaderModuleImpl;
struct WGPUTextureImpl;
struct WGPUTextureViewImpl;

namespace mozilla::webgpu {
class WebGPUChild;

template <typename T>
class ChildOf {
 protected:
  explicit ChildOf(T* const parent);
  virtual ~ChildOf();

  RefPtr<T> mParent;

 public:
  nsIGlobalObject* GetParentObject() const;
};

class ObjectBase {
 protected:
  virtual ~ObjectBase();

 public:
  template <typename Handle>
  ObjectBase(WebGPUChild* const aChild, Handle aHandle,
             void (*aRelease)(Handle))
      : ObjectBase(aChild) {
    SetHandle(aHandle, aRelease);
  }

  explicit ObjectBase(WebGPUChild* const aChild);

  void GetLabel(nsAString& aValue) const;
  void SetLabel(const nsAString& aLabel);
  auto CLabel() const { return NS_ConvertUTF16toUTF8(mLabel); }

  WebGPUChild* GetChild() const;

  template <typename Handle>
  Handle GetHandle() const {
    return static_cast<Handle>(mHandle);
  }

 protected:
  template <typename Handle>
  void SetHandle(Handle aHandle, void (*aRelease)(Handle)) {
    ReleaseHandle();
    mHandle = aHandle;
    mReleaseFunction = reinterpret_cast<void (*)()>(aRelease);
    mReleaseThunk = [](void (*aFunction)(), void* aRaw) {
      reinterpret_cast<void (*)(Handle)>(aFunction)(static_cast<Handle>(aRaw));
    };
  }

  void ReleaseHandle();

 private:
  RefPtr<WebGPUChild> mChild;
  void* mHandle = nullptr;
  void (*mReleaseFunction)() = nullptr;
  void (*mReleaseThunk)(void (*)(), void*) = nullptr;
  nsString mLabel;
};

}  // namespace mozilla::webgpu

#define GPU_DECL_JS_WRAP(T)                                             \
  JSObject* WrapObject(JSContext* cx, JS::Handle<JSObject*> givenProto) \
      override;

// Declare cycle collection support in a normal WebGPU DOM class.
//
// This macro is not appropriate for classes that have base classes with their
// own cycle collection machinery: those require an `_INHERITED` variant of the
// macro. See `mozilla::webgpu::Device` for an example.
#define GPU_DECL_CYCLE_COLLECTION(T)                    \
  NS_DECL_CYCLE_COLLECTION_NATIVE_WRAPPERCACHE_CLASS(T) \
  NS_INLINE_DECL_CYCLE_COLLECTING_NATIVE_REFCOUNTING(T)

#define GPU_IMPL_JS_WRAP(T)                                                  \
  JSObject* T::WrapObject(JSContext* cx, JS::Handle<JSObject*> givenProto) { \
    return dom::GPU##T##_Binding::Wrap(cx, this, givenProto);                \
  }

// Implement cycle collection support for a normal WebGPU DOM class.
//
// This macro is not appropriate for classes that have base classes with their
// own cycle collection machinery: those require an `_INHERITED` variant of the
// macro. See `mozilla::webgpu::Device` for an example.
//
// This macro is not appropriate for classes that inherit from
// `SupportsWeakPtr`: those require a `_WEAK_PTR` variant of the macro. See
// `mozilla::webgpu::Device` for an example.
#define GPU_IMPL_CYCLE_COLLECTION(T, ...) \
  NS_IMPL_CYCLE_COLLECTION_WRAPPERCACHE(T, __VA_ARGS__)

template <typename T>
void ImplCycleCollectionTraverse(nsCycleCollectionTraversalCallback& callback,
                                 nsTArray<RefPtr<const T>>& field,
                                 const char* name, uint32_t flags) {
  for (auto& element : field) {
    CycleCollectionNoteChild(callback, const_cast<T*>(element.get()), name,
                             flags);
  }
}

template <typename T>
void ImplCycleCollectionUnlink(nsTArray<RefPtr<const T>>& field) {
  for (auto& element : field) {
    ImplCycleCollectionUnlink(element);
  }
  field.Clear();
}

#endif  // GPU_OBJECT_MODEL_H_
