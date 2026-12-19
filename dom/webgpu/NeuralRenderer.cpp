#include "NeuralRenderer.h"

#include "Device.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(NeuralRenderer, mParent)
GPU_IMPL_JS_WRAP(NeuralRenderer)

NeuralRenderer::NeuralRenderer(Device* const aParent, WGPUNeuralRenderer aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuNeuralRendererRelease),
      ChildOf(aParent) {}

NeuralRenderer::~NeuralRenderer() = default;

void NeuralRenderer::Destroy() {
  wgpuNeuralRendererDestroy(GetHandle<WGPUNeuralRenderer>());
}

}
