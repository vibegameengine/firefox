/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "QuerySet.h"

#include "Device.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(QuerySet, mParent)
GPU_IMPL_JS_WRAP(QuerySet)

QuerySet::QuerySet(Device* const aParent,
                   const dom::GPUQuerySetDescriptor& aDesc,
                   WGPUQuerySet aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuQuerySetRelease),
      ChildOf(aParent),
      mType(aDesc.mType),
      mCount(aDesc.mCount) {}

QuerySet::~QuerySet() = default;

void QuerySet::Destroy() { wgpuQuerySetDestroy(GetHandle<WGPUQuerySet>()); }

dom::GPUQueryType QuerySet::Type() const { return mType; }

uint32_t QuerySet::Count() const { return mCount; }

}  // namespace mozilla::webgpu
