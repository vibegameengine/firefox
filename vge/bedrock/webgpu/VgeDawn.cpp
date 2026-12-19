#include "vge/webgpu/VgeDawn.h"

#include <chrono>
#include <cstdio>
#include <cstring>

#include "dawn/dawn_proc.h"
#include "dawn/native/DawnNative.h"
#include "dawn/webgpu.h"

namespace vge::webgpu {

namespace {

WGPUStringView Str(const char* aText) {
  return WGPUStringView{aText, strlen(aText)};
}

void PrintView(const char* aPrefix, WGPUStringView aView) {
  printf("%s%.*s\n", aPrefix, static_cast<int>(aView.length),
         aView.data ? aView.data : "");
}

struct SmokeState {
  WGPUAdapter adapter = nullptr;
  WGPUDevice device = nullptr;
  bool adapterDone = false;
  bool deviceDone = false;
  int errors = 0;
};

void OnAdapter(WGPURequestAdapterStatus aStatus, WGPUAdapter aAdapter,
               WGPUStringView aMessage, void* aUserdata1, void*) {
  auto* state = static_cast<SmokeState*>(aUserdata1);
  state->adapterDone = true;
  if (aStatus != WGPURequestAdapterStatus_Success) {
    PrintView("VGEDAWN adapter failed: ", aMessage);
    return;
  }
  state->adapter = aAdapter;
}

void OnDevice(WGPURequestDeviceStatus aStatus, WGPUDevice aDevice,
              WGPUStringView aMessage, void* aUserdata1, void*) {
  auto* state = static_cast<SmokeState*>(aUserdata1);
  state->deviceDone = true;
  if (aStatus != WGPURequestDeviceStatus_Success) {
    PrintView("VGEDAWN device failed: ", aMessage);
    return;
  }
  state->device = aDevice;
}

void OnError(WGPUDevice const*, WGPUErrorType aType, WGPUStringView aMessage,
             void* aUserdata1, void*) {
  auto* state = static_cast<SmokeState*>(aUserdata1);
  state->errors++;
  printf("VGEDAWN error type %d: ", static_cast<int>(aType));
  PrintView("", aMessage);
}

constexpr const char* kSmokeShader = R"(
enable clip_distances;

struct VertexOut {
  @builtin(position) position : vec4f,
  @builtin(clip_distances) clip : array<f32, 6>,
};

@vertex
fn vs(@builtin(vertex_index) index : u32) -> VertexOut {
  var out : VertexOut;
  let x = f32(index % 2u) * 2.0 - 1.0;
  let y = f32(index / 2u) * 2.0 - 1.0;
  out.position = vec4f(x, y, 0.0, 1.0);
  for (var i = 0u; i < 6u; i++) {
    out.clip[i] = x + f32(i) * 0.1;
  }
  return out;
}

@fragment
fn fs() -> @location(0) vec4f {
  return vec4f(1.0, 0.5, 0.0, 1.0);
}
)";

}

bool RunDawnSmoke() {
  dawnProcSetProcs(&dawn::native::GetProcs());
  dawn::native::Instance native;
  WGPUInstance instance = native.Get();
  SmokeState state;

  WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
  options.backendType = WGPUBackendType_D3D12;
  options.powerPreference = WGPUPowerPreference_HighPerformance;
  WGPURequestAdapterCallbackInfo adapterCallback = {};
  adapterCallback.mode = WGPUCallbackMode_AllowProcessEvents;
  adapterCallback.callback = OnAdapter;
  adapterCallback.userdata1 = &state;
  wgpuInstanceRequestAdapter(instance, &options, adapterCallback);
  while (!state.adapterDone) {
    wgpuInstanceProcessEvents(instance);
  }
  if (!state.adapter) {
    return false;
  }
  printf("VGEDAWN adapter clip-distances %d\n",
         wgpuAdapterHasFeature(state.adapter, WGPUFeatureName_ClipDistances));

  WGPUFeatureName features[] = {WGPUFeatureName_ClipDistances};
  WGPUDeviceDescriptor deviceDesc = WGPU_DEVICE_DESCRIPTOR_INIT;
  deviceDesc.requiredFeatureCount = 1;
  deviceDesc.requiredFeatures = features;
  deviceDesc.uncapturedErrorCallbackInfo.callback = OnError;
  deviceDesc.uncapturedErrorCallbackInfo.userdata1 = &state;
  WGPURequestDeviceCallbackInfo deviceCallback = {};
  deviceCallback.mode = WGPUCallbackMode_AllowProcessEvents;
  deviceCallback.callback = OnDevice;
  deviceCallback.userdata1 = &state;
  wgpuAdapterRequestDevice(state.adapter, &deviceDesc, deviceCallback);
  while (!state.deviceDone) {
    wgpuInstanceProcessEvents(instance);
  }
  if (!state.device) {
    wgpuAdapterRelease(state.adapter);
    return false;
  }

  WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
  wgsl.code = Str(kSmokeShader);
  WGPUShaderModuleDescriptor moduleDesc = {};
  moduleDesc.nextInChain = &wgsl.chain;
  auto start = std::chrono::steady_clock::now();
  WGPUShaderModule module =
      wgpuDeviceCreateShaderModule(state.device, &moduleDesc);

  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = WGPUTextureFormat_BGRA8Unorm;
  WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
  fragment.module = module;
  fragment.entryPoint = Str("fs");
  fragment.targetCount = 1;
  fragment.targets = &target;
  WGPURenderPipelineDescriptor pipelineDesc =
      WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
  pipelineDesc.vertex.module = module;
  pipelineDesc.vertex.entryPoint = Str("vs");
  pipelineDesc.fragment = &fragment;
  WGPURenderPipeline pipeline =
      wgpuDeviceCreateRenderPipeline(state.device, &pipelineDesc);
  for (int i = 0; i < 20; i++) {
    wgpuInstanceProcessEvents(instance);
  }
  double ms = std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - start)
                  .count();
  printf("VGEDAWN pipeline %s errors %d %.1f ms\n",
         pipeline ? "created" : "null", state.errors, ms);

  bool ok = pipeline && state.errors == 0;
  wgpuRenderPipelineRelease(pipeline);
  wgpuShaderModuleRelease(module);
  wgpuDeviceRelease(state.device);
  wgpuAdapterRelease(state.adapter);
  return ok;
}

}
