/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef GPU_Blas_H_
#define GPU_Blas_H_

#include "ObjectModel.h"
#include "mozilla/webgpu/WebGPUTypes.h"

struct WGPUBlasImpl;

namespace mozilla::webgpu {

class Device;

class Blas final : public nsWrapperCache,
                   public ObjectBase,
                   public ChildOf<Device> {
 public:
  GPU_DECL_CYCLE_COLLECTION(Blas)
  GPU_DECL_JS_WRAP(Blas)

  Blas() = delete;
  Blas(Device* const aParent, WGPUBlasImpl* aHandle);

  void Destroy();

 private:
  virtual ~Blas();
};

}  // namespace mozilla::webgpu

#endif  // GPU_Blas_H_
