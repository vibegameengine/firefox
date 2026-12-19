#ifndef GPU_NeuralRenderer_H_
#define GPU_NeuralRenderer_H_

#include "ObjectModel.h"
#include "mozilla/webgpu/WebGPUTypes.h"

struct WGPUNeuralRendererImpl;

namespace mozilla::webgpu {

class Device;

class NeuralRenderer final : public nsWrapperCache,
                             public ObjectBase,
                             public ChildOf<Device> {
 public:
  GPU_DECL_CYCLE_COLLECTION(NeuralRenderer)
  GPU_DECL_JS_WRAP(NeuralRenderer)

  NeuralRenderer() = delete;
  NeuralRenderer(Device* const aParent, WGPUNeuralRendererImpl* aHandle);

  void Destroy();

 private:
  virtual ~NeuralRenderer();
};

}

#endif
