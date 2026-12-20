#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_ENABLE_BETA_EXTENSIONS

#include "MagmaNRAbi.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <volk.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "kernels.h"
#include "nr_graph.h"
#include "nr_model.h"
#include "numeric.h"
#include "reference.h"
#include "vk_context.h"

using Microsoft::WRL::ComPtr;

namespace {

struct ParamsBlock {
  uint32_t fullWidth, fullHeight, validWidth, validHeight;
  uint32_t sourceWidth, sourceHeight;
  float autoMask, paperWhite, colorStrength, intensity, localTone, localStructure, skinStructure, style;
  uint32_t historyValid, seed, nrEnabled, pad0;
  float blendScale, pad1;
  float styleExposure, styleContrast, styleGamma, styleSaturation;
  float styleHue, styleVibrance, styleStrength;
  uint32_t styleMode;
};

static VkFormat DxgiToVkFormat(uint32_t dxgiFmt) {
  switch (static_cast<DXGI_FORMAT>(dxgiFmt)) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return VK_FORMAT_R8G8B8A8_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
      return VK_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16_FLOAT:
      return VK_FORMAT_R16G16_SFLOAT;
    case DXGI_FORMAT_R32G32_FLOAT:
      return VK_FORMAT_R32G32_SFLOAT;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

static bool IsU8OutputFormat(uint32_t dxgiFmt) {
  switch (static_cast<DXGI_FORMAT>(dxgiFmt)) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
      return true;
    default:
      return false;
  }
}

static std::string GetSelfDir() {
  HMODULE mod = nullptr;
  if (!GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&GetSelfDir), &mod) ||
      !mod) {
    return ".";
  }
  wchar_t path[MAX_PATH] = {};
  DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return ".";
  std::filesystem::path p(std::wstring(path, len));
  return p.parent_path().string();
}

static std::string ResolveKernelDir() {
  if (const char* env = std::getenv("MAGMA_NR_KERNEL_DIR"); env && *env) {
    if (std::filesystem::exists(std::string(env) + "/shaders")) return env;
  }
  std::string self = GetSelfDir();
  if (std::filesystem::exists(self + "/nr_kernels/shaders")) {
    return self + "/nr_kernels";
  }
  return self;
}

static std::string ResolveModelDir(const char*) {
  if (const char* env = std::getenv("MAGMA_NR_MODEL_DIR"); env && *env) {
    if (std::filesystem::exists(std::string(env) + "/manifest.json")) {
      return env;
    }
  }
  std::string self = GetSelfDir();
  if (std::filesystem::exists(self + "/nr_model/manifest.json")) {
    return self + "/nr_model";
  }
  if (const char* localApp = std::getenv("LOCALAPPDATA"); localApp && *localApp) {
    std::string ext = std::string(localApp) + "/Megabrowser/extensions/magma-nr/model";
    if (std::filesystem::exists(ext + "/manifest.json")) return ext;
  }
  return "";
}

struct SharedImage {
  ComPtr<ID3D12Resource> d3dRes;
  HANDLE ntHandle = nullptr;
  VkImage vkImage = VK_NULL_HANDLE;
  VkDeviceMemory vkMemory = VK_NULL_HANDLE;
  VkImageView vkView = VK_NULL_HANDLE;
  VkFormat vkFormat = VK_FORMAT_UNDEFINED;
  uint32_t width = 0;
  uint32_t height = 0;
};

struct LocalImage {
  VkImage vkImage = VK_NULL_HANDLE;
  VkDeviceMemory vkMemory = VK_NULL_HANDLE;
  VkImageView vkView = VK_NULL_HANDLE;
};

struct SharedEngine {
  std::mutex mutex;
  bool initialized = false;
  bool supported = false;
  LUID matchedLuid = {};
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queueFamily = UINT32_MAX;
  VkPhysicalDeviceMemoryProperties memProps = {};
  std::unique_ptr<vk::Context> context;
  std::string kernelDir;
  std::unique_ptr<nr::Kernels> kernels;
  std::unordered_map<std::string, std::unique_ptr<nr::Model>> models;
  VkSampler linearSampler = VK_NULL_HANDLE;
  VkSampler nearestSampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout computeSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout computeLayout = VK_NULL_HANDLE;
  VkPipeline preprocessPipeline = VK_NULL_HANDLE;
  VkPipeline compositeF16Pipeline = VK_NULL_HANDLE;
  VkPipeline compositeU8Pipeline = VK_NULL_HANDLE;
  VkPipeline flowPipeline = VK_NULL_HANDLE;
  LocalImage zeroMotionImage;
  VkCommandPool initPool = VK_NULL_HANDLE;

  uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags required) const {
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
      if ((typeBits & (1u << i)) &&
          (memProps.memoryTypes[i].propertyFlags & required) == required) {
        return i;
      }
    }
    throw std::runtime_error("no suitable Vulkan memory type");
  }

  VkPipeline LoadComputePipeline(const std::string& spvPath) {
    VkShaderModule mod = context->loadShaderModule(spvPath);
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = computeLayout;
    VkPipeline pipe = VK_NULL_HANDLE;
    VK_CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe));
    return pipe;
  }

  LocalImage CreateLocalImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage) {
    LocalImage out;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(device, &ii, nullptr, &out.vkImage));
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device, out.vkImage, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(device, &ai, nullptr, &out.vkMemory));
    VK_CHECK(vkBindImageMemory(device, out.vkImage, out.vkMemory, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.vkImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(device, &vi, nullptr, &out.vkView));
    return out;
  }

  void DestroyLocalImage(LocalImage& img) {
    if (img.vkView) vkDestroyImageView(device, img.vkView, nullptr);
    if (img.vkImage) vkDestroyImage(device, img.vkImage, nullptr);
    if (img.vkMemory) vkFreeMemory(device, img.vkMemory, nullptr);
    img = {};
  }

  bool EnsureInitializedByLuid(LUID targetLuid) {
    if (initialized) return supported;
    initialized = true;
    try {
      if (volkInitialize() != VK_SUCCESS) return false;
      kernelDir = ResolveKernelDir();
      if (!std::filesystem::exists(kernelDir + "/shaders/magma_nr_preprocess.spv")) {
        return false;
      }

      VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
      app.pApplicationName = "magma-nr";
      app.apiVersion = VK_API_VERSION_1_3;
      VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
      ici.pApplicationInfo = &app;
      VK_CHECK(vkCreateInstance(&ici, nullptr, &instance));
      volkLoadInstance(instance);

      uint32_t devCount = 0;
      VK_CHECK(vkEnumeratePhysicalDevices(instance, &devCount, nullptr));
      std::vector<VkPhysicalDevice> devs(devCount);
      VK_CHECK(vkEnumeratePhysicalDevices(instance, &devCount, devs.data()));

      for (VkPhysicalDevice cand : devs) {
        VkPhysicalDeviceIDProperties idProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &idProps;
        vkGetPhysicalDeviceProperties2(cand, &p2);
        if (!idProps.deviceLUIDValid) continue;
        if (std::memcmp(idProps.deviceLUID, &targetLuid, sizeof(LUID)) != 0) continue;

        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(cand, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(cand, nullptr, &extCount, exts.data());
        bool hasCoop = false, hasFp8 = false, hasExtMem = false, hasExtSem = false;
        for (const auto& e : exts) {
          if (!std::strcmp(e.extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) hasCoop = true;
          if (!std::strcmp(e.extensionName, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) hasFp8 = true;
          if (!std::strcmp(e.extensionName, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME)) hasExtMem = true;
          if (!std::strcmp(e.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME)) hasExtSem = true;
        }
        if (hasCoop && hasFp8 && hasExtMem && hasExtSem) {
          physical = cand;
          matchedLuid = targetLuid;
          break;
        }
      }
      if (!physical) return false;

      vkGetPhysicalDeviceMemoryProperties(physical, &memProps);
      uint32_t famCount = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(physical, &famCount, nullptr);
      std::vector<VkQueueFamilyProperties> fams(famCount);
      vkGetPhysicalDeviceQueueFamilyProperties(physical, &famCount, fams.data());
      for (uint32_t i = 0; i < famCount; ++i) {
        if ((fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && fams[i].timestampValidBits) {
          if (queueFamily == UINT32_MAX || (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            queueFamily = i;
          }
        }
      }
      if (queueFamily == UINT32_MAX) return false;

      vk::DeviceRequirements req;
      req.f12.timelineSemaphore = VK_TRUE;
      req.extensions.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
      req.extensions.push_back(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);

      float prio = 1.0f;
      VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      qci.queueFamilyIndex = queueFamily;
      qci.queueCount = 1;
      qci.pQueuePriorities = &prio;

      VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
      dci.pNext = &req.features;
      dci.queueCreateInfoCount = 1;
      dci.pQueueCreateInfos = &qci;
      dci.enabledExtensionCount = static_cast<uint32_t>(req.extensions.size());
      dci.ppEnabledExtensionNames = req.extensions.data();
      VK_CHECK(vkCreateDevice(physical, &dci, nullptr, &device));
      volkLoadDevice(device);

      context = std::make_unique<vk::Context>(instance, physical, device, queueFamily, 0);
      if (std::filesystem::exists(kernelDir + "/ptx")) {
        _putenv_s("DLSS5VK_PTX_DIR", (kernelDir + "/ptx").c_str());
      }
      kernels = std::make_unique<nr::Kernels>(*context, kernelDir + "/shaders");
      kernels->setSiluTable(ref::siluTable());

      VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      si.magFilter = si.minFilter = VK_FILTER_LINEAR;
      si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.maxLod = 1.0f;
      VK_CHECK(vkCreateSampler(device, &si, nullptr, &linearSampler));
      si.magFilter = si.minFilter = VK_FILTER_NEAREST;
      VK_CHECK(vkCreateSampler(device, &si, nullptr, &nearestSampler));

      VkDescriptorSetLayoutBinding bindings[7] = {
          {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
      VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dsl.bindingCount = 7;
      dsl.pBindings = bindings;
      VK_CHECK(vkCreateDescriptorSetLayout(device, &dsl, nullptr, &computeSetLayout));

      VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      pl.setLayoutCount = 1;
      pl.pSetLayouts = &computeSetLayout;
      VK_CHECK(vkCreatePipelineLayout(device, &pl, nullptr, &computeLayout));

      preprocessPipeline = LoadComputePipeline(kernelDir + "/shaders/magma_nr_preprocess.spv");
      compositeF16Pipeline = LoadComputePipeline(kernelDir + "/shaders/magma_nr_composite_f16.spv");
      compositeU8Pipeline = LoadComputePipeline(kernelDir + "/shaders/magma_nr_composite_u8.spv");
      if (std::filesystem::exists(kernelDir + "/shaders/magma_nr_flow.spv")) {
        flowPipeline = LoadComputePipeline(kernelDir + "/shaders/magma_nr_flow.spv");
      }

      zeroMotionImage = CreateLocalImage(
          1, 1, VK_FORMAT_R16G16B16A16_SFLOAT,
          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      uint16_t zeroMotPx[4] = {0, 0, 0x3C00u, 0x3C00u};
      vk::Buffer stage = context->createBuffer(sizeof(zeroMotPx), true, "zeroMotionStage");
      std::memcpy(stage.mapped, zeroMotPx, sizeof(zeroMotPx));
      VkCommandBuffer cb = context->beginCommands();
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      b.image = zeroMotionImage.vkImage;
      b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &b);
      VkBufferImageCopy reg{};
      reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      reg.imageExtent = {1, 1, 1};
      vkCmdCopyBufferToImage(cb, stage.buffer, zeroMotionImage.vkImage,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
      b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &b);
      context->endAndSubmit(cb, true);
      context->destroyBuffer(stage);

      supported = true;
      return true;
    } catch (const std::exception& ex) {
      std::fprintf(stderr, "[magma_nr] init failed: %s\n", ex.what());
      supported = false;
      return false;
    }
  }

  bool EnsureInitialized(ID3D12Device* d3dDevice) {
    if (!d3dDevice) return false;
    return EnsureInitializedByLuid(d3dDevice->GetAdapterLuid());
  }

  bool EnsureInitializedD3D11(ID3D11Device* d3d11Device) {
    if (!d3d11Device) return false;
    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || !dxgiDev) return false;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDev->GetAdapter(&adapter)) || !adapter) return false;
    DXGI_ADAPTER_DESC desc = {};
    if (FAILED(adapter->GetDesc(&desc))) return false;
    return EnsureInitializedByLuid(desc.AdapterLuid);
  }

  nr::Model* GetOrLoadModel(const std::string& dir) {
    auto it = models.find(dir);
    if (it != models.end()) return it->second.get();
    auto m = std::make_unique<nr::Model>(*context, dir, false);
    nr::Model* raw = m.get();
    models.emplace(dir, std::move(m));
    return raw;
  }
};

static SharedEngine& GetEngine() {
  static SharedEngine sEngine;
  return sEngine;
}

struct MagmaNRSession {
  SharedEngine* engine = nullptr;
  ID3D12Device* d3dDevice = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t nrWidth = 0;
  uint32_t nrHeight = 0;
  uint32_t colorDxgi = 0;
  uint32_t outputDxgi = 0;
  uint32_t motionDxgi = 0;
  bool outputIsU8 = false;
  float blendScale = 0.7397f;

  SharedImage colorShared;
  SharedImage outputShared;
  SharedImage motionShared;
  bool hasMotionShared = false;

  ComPtr<ID3D12Fence> d3dFence;
  HANDLE fenceNtHandle = nullptr;
  VkSemaphore vkTimelineSem = VK_NULL_HANDLE;
  uint64_t fenceValue = 0;

  LocalImage history[2];
  vk::Buffer paramsBuf[2];
  std::unique_ptr<nr::Graph> graph;
  nr::Geometry geometry = {};
  nr::Activation* features = nullptr;

  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkDescriptorSet descSets[2][2] = {};
  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cmdBufs[2] = {};

  uint32_t frameIndex = 0;
  uint32_t framesSinceReset = 0;
};

static bool CreateSharedImage(SharedEngine& eng, ID3D12Device* d3dDev, uint32_t w, uint32_t h,
                              uint32_t dxgiFmt, D3D12_RESOURCE_FLAGS d3dFlags,
                              VkImageUsageFlags vkUsage, SharedImage& out) {
  VkFormat vkFmt = DxgiToVkFormat(dxgiFmt);
  if (vkFmt == VK_FORMAT_UNDEFINED) return false;

  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC rd = {};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rd.Width = w;
  rd.Height = h;
  rd.DepthOrArraySize = 1;
  rd.MipLevels = 1;
  rd.Format = static_cast<DXGI_FORMAT>(dxgiFmt);
  rd.SampleDesc.Count = 1;
  rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  rd.Flags = d3dFlags;

  HRESULT hr = d3dDev->CreateCommittedResource(
      &hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
      IID_PPV_ARGS(&out.d3dRes));
  if (FAILED(hr)) return false;

  hr = d3dDev->CreateSharedHandle(out.d3dRes.Get(), nullptr, GENERIC_ALL, nullptr, &out.ntHandle);
  if (FAILED(hr) || !out.ntHandle) return false;

  VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.pNext = &emi;
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = vkFmt;
  ii.extent = {w, h, 1};
  ii.mipLevels = 1;
  ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_OPTIMAL;
  ii.usage = vkUsage;
  ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VK_CHECK(vkCreateImage(eng.device, &ii, nullptr, &out.vkImage));

  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(eng.device, out.vkImage, &req);

  VkMemoryWin32HandlePropertiesKHR hpProps{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
  VK_CHECK(vkGetMemoryWin32HandlePropertiesKHR(
      eng.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, out.ntHandle, &hpProps));

  VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.image = out.vkImage;
  VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
  imp.pNext = &ded;
  imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
  imp.handle = out.ntHandle;

  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.pNext = &imp;
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = eng.FindMemoryType(req.memoryTypeBits & hpProps.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VK_CHECK(vkAllocateMemory(eng.device, &ai, nullptr, &out.vkMemory));
  VK_CHECK(vkBindImageMemory(eng.device, out.vkImage, out.vkMemory, 0));

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = out.vkImage;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = vkFmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VK_CHECK(vkCreateImageView(eng.device, &vi, nullptr, &out.vkView));

  out.vkFormat = vkFmt;
  out.width = w;
  out.height = h;
  return true;
}

static void DestroySharedImage(SharedEngine& eng, SharedImage& img) {
  if (img.vkView) vkDestroyImageView(eng.device, img.vkView, nullptr);
  if (img.vkImage) vkDestroyImage(eng.device, img.vkImage, nullptr);
  if (img.vkMemory) vkFreeMemory(eng.device, img.vkMemory, nullptr);
  if (img.ntHandle) CloseHandle(img.ntHandle);
  img.d3dRes.Reset();
  img = {};
}

static void RecordImgBarrier(VkCommandBuffer cb, VkImage img, VkImageLayout oldL,
                             VkImageLayout newL, VkPipelineStageFlags srcS, VkAccessFlags srcA,
                             VkPipelineStageFlags dstS, VkAccessFlags dstA) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.image = img;
  b.oldLayout = oldL;
  b.newLayout = newL;
  b.srcAccessMask = srcA;
  b.dstAccessMask = dstA;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static void TransitionD3D(ID3D12GraphicsCommandList* cl, ID3D12Resource* res,
                          D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = res;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  b.Transition.StateBefore = before;
  b.Transition.StateAfter = after;
  cl->ResourceBarrier(1, &b);
}

static void CopyTexClamped(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst,
                           ID3D12Resource* src, uint32_t maxW, uint32_t maxH) {
  auto sd = src->GetDesc();
  auto dd = dst->GetDesc();
  uint32_t cw = std::min<uint32_t>(maxW, std::min<uint32_t>((uint32_t)sd.Width, (uint32_t)dd.Width));
  uint32_t ch = std::min<uint32_t>(maxH, std::min<uint32_t>(sd.Height, dd.Height));
  D3D12_TEXTURE_COPY_LOCATION dLoc = {};
  dLoc.pResource = dst;
  dLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dLoc.SubresourceIndex = 0;
  D3D12_TEXTURE_COPY_LOCATION sLoc = {};
  sLoc.pResource = src;
  sLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  sLoc.SubresourceIndex = 0;
  D3D12_BOX box = {0, 0, 0, cw, ch, 1};
  cl->CopyTextureRegion(&dLoc, 0, 0, 0, &sLoc, &box);
}

static bool IsDeviceSupportedImpl(void* aD3d12Device) {
  if (!aD3d12Device) return false;
  auto* d3dDev = static_cast<ID3D12Device*>(aD3d12Device);
  SharedEngine& eng = GetEngine();
  std::lock_guard<std::mutex> lock(eng.mutex);
  return eng.EnsureInitialized(d3dDev);
}

static void DestroySessionImpl(void* aSession) {
  if (!aSession) return;
  auto* s = static_cast<MagmaNRSession*>(aSession);
  SharedEngine& eng = *s->engine;
  std::lock_guard<std::mutex> lock(eng.mutex);
  if (eng.device) {
    vkDeviceWaitIdle(eng.device);
    if (s->cmdPool) vkDestroyCommandPool(eng.device, s->cmdPool, nullptr);
    if (s->descPool) vkDestroyDescriptorPool(eng.device, s->descPool, nullptr);
    s->graph.reset();
    for (int i = 0; i < 2; ++i) {
      eng.context->destroyBuffer(s->paramsBuf[i]);
      eng.DestroyLocalImage(s->history[i]);
    }
    if (s->vkTimelineSem) vkDestroySemaphore(eng.device, s->vkTimelineSem, nullptr);
    if (s->fenceNtHandle) CloseHandle(s->fenceNtHandle);
    DestroySharedImage(eng, s->colorShared);
    DestroySharedImage(eng, s->outputShared);
    if (s->hasMotionShared) DestroySharedImage(eng, s->motionShared);
  }
  delete s;
}

static void* CreateSessionImpl(void* aD3d12Device, const MagmaNRSessionDesc* aDesc) {
  if (!aD3d12Device || !aDesc || aDesc->width < 33 || aDesc->height < 33) {
    return nullptr;
  }
  auto* d3dDev = static_cast<ID3D12Device*>(aD3d12Device);
  SharedEngine& eng = GetEngine();
  std::lock_guard<std::mutex> lock(eng.mutex);
  if (!eng.EnsureInitialized(d3dDev)) return nullptr;

  std::string modelDir = ResolveModelDir(aDesc->modelPath);
  if (modelDir.empty()) {
    std::fprintf(stderr, "[magma_nr] model directory not found (set MAGMA_NR_MODEL_DIR)\n");
    return nullptr;
  }

  auto s = std::make_unique<MagmaNRSession>();
  s->engine = &eng;
  s->d3dDevice = d3dDev;
  s->width = aDesc->width;
  s->height = aDesc->height;
  s->nrWidth = s->width;
  s->nrHeight = s->height;
  s->colorDxgi = aDesc->colorDxgiFormat ? aDesc->colorDxgiFormat
                                        : static_cast<uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT);
  s->outputDxgi = aDesc->outputDxgiFormat ? aDesc->outputDxgiFormat : s->colorDxgi;
  s->motionDxgi = aDesc->motionDxgiFormat;
  s->outputIsU8 = IsU8OutputFormat(s->outputDxgi);

  try {
    nr::Model* model = eng.GetOrLoadModel(modelDir);
    try {
      const nr::Tensor& blend = model->tensor(70, 0, "blend_scale");
      if (blend.byteLength >= 2) {
        s->blendScale = num::f16ToF32(static_cast<uint16_t>(blend.bytes[0] | (blend.bytes[1] << 8)));
      }
    } catch (...) {
      s->blendScale = 0.7397f;
    }

    if (!CreateSharedImage(eng, d3dDev, s->width, s->height, s->colorDxgi,
                           D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                           VK_IMAGE_USAGE_SAMPLED_BIT, s->colorShared)) {
      throw std::runtime_error("failed to create shared color image");
    }
    if (!CreateSharedImage(eng, d3dDev, s->width, s->height, s->outputDxgi,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                               D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           s->outputShared)) {
      throw std::runtime_error("failed to create shared output image");
    }
    if (s->motionDxgi != 0) {
      if (!CreateSharedImage(eng, d3dDev, s->width, s->height, s->motionDxgi,
                             D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
                             VK_IMAGE_USAGE_SAMPLED_BIT, s->motionShared)) {
        throw std::runtime_error("failed to create shared motion image");
      }
      s->hasMotionShared = true;
    }

    if (FAILED(d3dDev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s->d3dFence)))) {
      throw std::runtime_error("CreateFence(SHARED) failed");
    }
    if (FAILED(d3dDev->CreateSharedHandle(s->d3dFence.Get(), nullptr, GENERIC_ALL, nullptr,
                                          &s->fenceNtHandle))) {
      throw std::runtime_error("CreateSharedHandle(fence) failed");
    }
    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &stci;
    VK_CHECK(vkCreateSemaphore(eng.device, &sci, nullptr, &s->vkTimelineSem));

    VkImportSemaphoreWin32HandleInfoKHR isem{
        VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    isem.semaphore = s->vkTimelineSem;
    isem.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    isem.handle = s->fenceNtHandle;
    VK_CHECK(vkImportSemaphoreWin32HandleKHR(eng.device, &isem));

    for (int i = 0; i < 2; ++i) {
      s->history[i] = eng.CreateLocalImage(
          s->width, s->height, VK_FORMAT_R16G16B16A16_SFLOAT,
          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
      s->paramsBuf[i] = eng.context->createBuffer(
          sizeof(ParamsBlock), true, "nrParams", VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    }

    s->geometry = nr::Geometry::fromValid(s->nrWidth, s->nrHeight);
    nr::Graph::Options opts;
    opts.fusedBlocks = true;
    s->graph = std::make_unique<nr::Graph>(*eng.context, *model, *eng.kernels, s->geometry, opts);
    s->features = s->graph->allocate(
        "nr features", s->geometry.fullWidth * s->geometry.fullHeight, 16, nr::Format::F32);
    {
      eng.context->fillZero(s->features->buffer);
      VkCommandBuffer warmCb = eng.context->beginCommands();
      s->graph->record(warmCb, *s->features);
      eng.context->endAndSubmit(warmCb, true);
    }

    VkDescriptorPoolSize poolSizes[4] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 10}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 8;
    dpci.poolSizeCount = 4;
    dpci.pPoolSizes = poolSizes;
    VK_CHECK(vkCreateDescriptorPool(eng.device, &dpci, nullptr, &s->descPool));

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = s->descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &eng.computeSetLayout;
    for (int p = 0; p < 2; ++p) {
      for (int k = 0; k < 2; ++k) {
        VK_CHECK(vkAllocateDescriptorSets(eng.device, &dsai, &s->descSets[p][k]));
      }
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = eng.queueFamily;
    VK_CHECK(vkCreateCommandPool(eng.device, &cpci, nullptr, &s->cmdPool));

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = s->cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 2;
    VK_CHECK(vkAllocateCommandBuffers(eng.device, &cbai, s->cmdBufs));

    VkCommandBuffer initCb = eng.context->beginCommands();
    RecordImgBarrier(initCb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (s->hasMotionShared) {
      RecordImgBarrier(initCb, s->motionShared.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    RecordImgBarrier(initCb, s->outputShared.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    for (int i = 0; i < 2; ++i) {
      RecordImgBarrier(initCb, s->history[i].vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    eng.context->endAndSubmit(initCb, true);

    const nr::Activation& headAct = s->graph->head();

    for (int p = 0; p < 2; ++p) {
      VkImageView motView = s->hasMotionShared ? s->motionShared.vkView : eng.zeroMotionImage.vkView;
      VkDescriptorImageInfo colorImg{eng.nearestSampler, s->colorShared.vkView,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo colorLinImg{eng.linearSampler, s->colorShared.vkView,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo histPrev{eng.linearSampler, s->history[p].vkView,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo motImg{eng.nearestSampler, motView,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo outImg{VK_NULL_HANDLE, s->outputShared.vkView,
                                   VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo histNext{VK_NULL_HANDLE, s->history[p ^ 1].vkView,
                                     VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo featBuf{s->features->buffer.buffer, 0, VK_WHOLE_SIZE};
      VkDescriptorBufferInfo headBuf{headAct.buffer.buffer, 0, VK_WHOLE_SIZE};
      VkDescriptorBufferInfo ubo{s->paramsBuf[p].buffer, 0, sizeof(ParamsBlock)};

      VkWriteDescriptorSet writes[12] = {};
      auto setW = [&](int idx, VkDescriptorSet set, uint32_t binding, VkDescriptorType type,
                      const VkDescriptorImageInfo* img, const VkDescriptorBufferInfo* buf) {
        writes[idx].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[idx].dstSet = set;
        writes[idx].dstBinding = binding;
        writes[idx].descriptorCount = 1;
        writes[idx].descriptorType = type;
        writes[idx].pImageInfo = img;
        writes[idx].pBufferInfo = buf;
      };
      setW(0, s->descSets[p][0], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &colorLinImg, nullptr);
      setW(1, s->descSets[p][0], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histPrev, nullptr);
      setW(2, s->descSets[p][0], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &motImg, nullptr);
      setW(3, s->descSets[p][0], 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &featBuf);
      setW(4, s->descSets[p][0], 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ubo);

      setW(5, s->descSets[p][1], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &colorImg, nullptr);
      setW(6, s->descSets[p][1], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histPrev, nullptr);
      setW(7, s->descSets[p][1], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &motImg, nullptr);
      setW(8, s->descSets[p][1], 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &headBuf);
      setW(9, s->descSets[p][1], 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ubo);
      setW(10, s->descSets[p][1], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outImg, nullptr);
      setW(11, s->descSets[p][1], 6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &histNext, nullptr);
      vkUpdateDescriptorSets(eng.device, 12, writes, 0, nullptr);

      eng.context->resetDescriptorPool(static_cast<uint32_t>(p));
      VkCommandBuffer cb = s->cmdBufs[p];
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      VK_CHECK(vkBeginCommandBuffer(cb, &bi));

      RecordImgBarrier(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      if (s->hasMotionShared) {
        RecordImgBarrier(cb, s->motionShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      }
      RecordImgBarrier(cb, s->outputShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                       VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
      RecordImgBarrier(cb, s->history[p ^ 1].vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);

      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.preprocessPipeline);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.computeLayout, 0, 1,
                              &s->descSets[p][0], 0, nullptr);
      vkCmdDispatch(cb, (s->geometry.fullWidth + 7) / 8, (s->geometry.fullHeight + 7) / 8, 1);
      eng.context->computeBarrier(cb);

      s->graph->record(cb, *s->features);
      eng.context->computeBarrier(cb);

      VkPipeline compPipe = s->outputIsU8 ? eng.compositeU8Pipeline : eng.compositeF16Pipeline;
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, compPipe);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.computeLayout, 0, 1,
                              &s->descSets[p][1], 0, nullptr);
      vkCmdDispatch(cb, (s->width + 7) / 8, (s->height + 7) / 8, 1);

      RecordImgBarrier(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
      if (s->hasMotionShared) {
        RecordImgBarrier(cb, s->motionShared.vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
      }
      RecordImgBarrier(cb, s->history[p ^ 1].vkImage, VK_IMAGE_LAYOUT_GENERAL,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      RecordImgBarrier(cb, s->outputShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                       VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
      VK_CHECK(vkEndCommandBuffer(cb));
    }

    return s.release();
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "[magma_nr] createSession failed: %s\n", ex.what());
    DestroySessionImpl(s.release());
    return nullptr;
  }
}

static bool PrepareInputCopyImpl(void* aD3d12CommandList, void* aSession,
                                 const MagmaNREvalDesc* aDesc) {
  if (!aD3d12CommandList || !aSession || !aDesc || !aDesc->colorResource) {
    return false;
  }
  auto* cl = static_cast<ID3D12GraphicsCommandList*>(aD3d12CommandList);
  auto* s = static_cast<MagmaNRSession*>(aSession);
  auto* srcColor = static_cast<ID3D12Resource*>(aDesc->colorResource);

  TransitionD3D(cl, s->colorShared.d3dRes.Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_COPY_DEST);
  CopyTexClamped(cl, s->colorShared.d3dRes.Get(), srcColor, s->width, s->height);
  TransitionD3D(cl, s->colorShared.d3dRes.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_COMMON);

  if (s->hasMotionShared && aDesc->motionResource) {
    auto* srcMotion = static_cast<ID3D12Resource*>(aDesc->motionResource);
    TransitionD3D(cl, s->motionShared.d3dRes.Get(), D3D12_RESOURCE_STATE_COMMON,
                  D3D12_RESOURCE_STATE_COPY_DEST);
    CopyTexClamped(cl, s->motionShared.d3dRes.Get(), srcMotion, s->width, s->height);
    TransitionD3D(cl, s->motionShared.d3dRes.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                  D3D12_RESOURCE_STATE_COMMON);
  }
  return true;
}

static bool DispatchAndSyncImpl(void* aD3d12CommandQueue, void* aSession,
                                const MagmaNREvalDesc* aDesc) {
  if (!aD3d12CommandQueue || !aSession || !aDesc) return false;
  auto* queue = static_cast<ID3D12CommandQueue*>(aD3d12CommandQueue);
  auto* s = static_cast<MagmaNRSession*>(aSession);
  SharedEngine& eng = *s->engine;
  std::lock_guard<std::mutex> lock(eng.mutex);

  if (aDesc->flags & kMagmaNRFlagReset) {
    s->framesSinceReset = 0;
  }
  const uint32_t parity = s->frameIndex & 1u;

  ParamsBlock pb = {};
  pb.fullWidth = s->geometry.fullWidth;
  pb.fullHeight = s->geometry.fullHeight;
  pb.validWidth = s->nrWidth;
  pb.validHeight = s->nrHeight;
  pb.sourceWidth = s->width;
  pb.sourceHeight = s->height;
  pb.autoMask = (aDesc->flags & kMagmaNRFlagAutoMask) ? 1.0f : -1.0f;
  pb.paperWhite = aDesc->paperWhite > 0.0f ? aDesc->paperWhite : 1.0f;
  pb.colorStrength = aDesc->colorStrength >= 0.0f ? aDesc->colorStrength : 1.0f;
  pb.intensity = std::clamp(aDesc->intensity, 0.0f, 1.0f);
  pb.localTone = aDesc->localToneStrength;
  pb.localStructure = aDesc->localStructureStrength;
  pb.skinStructure = aDesc->skinStructureStrength;
  pb.style = static_cast<float>(aDesc->style);
  pb.historyValid = ((aDesc->flags & kMagmaNRFlagTemporal) && s->framesSinceReset > 0) ? 1u : 0u;
  pb.seed = s->frameIndex;
  pb.nrEnabled = (aDesc->flags & kMagmaNRFlagEnabled) ? 1u : 0u;
  pb.pad0 = (aDesc->flags & kMagmaNRFlagOutputSrgb) ? 1u : 0u;
  pb.blendScale = s->blendScale;
  pb.styleGamma = 1.0f;
  pb.styleVibrance = 1.0f;
  pb.styleStrength = 1.0f;
  std::memcpy(s->paramsBuf[parity].mapped, &pb, sizeof(pb));

  const uint64_t waitVal = ++s->fenceValue;
  const uint64_t doneVal = ++s->fenceValue;
  if (FAILED(queue->Signal(s->d3dFence.Get(), waitVal))) return false;

  VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
  tsi.waitSemaphoreValueCount = 1;
  tsi.pWaitSemaphoreValues = &waitVal;
  tsi.signalSemaphoreValueCount = 1;
  tsi.pSignalSemaphoreValues = &doneVal;

  VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  sub.pNext = &tsi;
  sub.waitSemaphoreCount = 1;
  sub.pWaitSemaphores = &s->vkTimelineSem;
  sub.pWaitDstStageMask = &waitStage;
  sub.commandBufferCount = 1;
  sub.pCommandBuffers = &s->cmdBufs[parity];
  sub.signalSemaphoreCount = 1;
  sub.pSignalSemaphores = &s->vkTimelineSem;

  if (vkQueueSubmit(eng.context->queue(), 1, &sub, VK_NULL_HANDLE) != VK_SUCCESS) {
    return false;
  }
  if (FAILED(queue->Wait(s->d3dFence.Get(), doneVal))) return false;

  ++s->frameIndex;
  ++s->framesSinceReset;
  return true;
}

static bool CopyOutputImpl(void* aD3d12CommandList, void* aSession,
                           const MagmaNREvalDesc* aDesc) {
  if (!aD3d12CommandList || !aSession || !aDesc || !aDesc->outputResource) {
    return false;
  }
  auto* cl = static_cast<ID3D12GraphicsCommandList*>(aD3d12CommandList);
  auto* s = static_cast<MagmaNRSession*>(aSession);
  auto* dstOutput = static_cast<ID3D12Resource*>(aDesc->outputResource);

  TransitionD3D(cl, s->outputShared.d3dRes.Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
  CopyTexClamped(cl, dstOutput, s->outputShared.d3dRes.Get(), s->width, s->height);
  TransitionD3D(cl, s->outputShared.d3dRes.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COMMON);
  return true;
}

static uint32_t NormalizeSharedDxgiFormat(uint32_t dxgiFmt) {
  switch (static_cast<DXGI_FORMAT>(dxgiFmt)) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return static_cast<uint32_t>(DXGI_FORMAT_B8G8R8A8_UNORM);
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return static_cast<uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      return static_cast<uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT);
    default:
      return dxgiFmt;
  }
}

struct SharedImageD3D11 {
  ComPtr<ID3D11Texture2D> d3dTex;
  HANDLE ntHandle = nullptr;
  VkImage vkImage = VK_NULL_HANDLE;
  VkDeviceMemory vkMemory = VK_NULL_HANDLE;
  VkImageView vkView = VK_NULL_HANDLE;
  VkFormat vkFormat = VK_FORMAT_UNDEFINED;
  bool isBgraStorage = false;
  uint32_t width = 0;
  uint32_t height = 0;
};

struct MagmaNRD3D11Session {
  SharedEngine* engine = nullptr;
  ID3D11Device* d3dDevice = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t nrWidth = 0;
  uint32_t nrHeight = 0;
  uint32_t flowWidth = 0;
  uint32_t flowHeight = 0;
  uint32_t colorDxgi = 0;
  uint32_t outputDxgi = 0;
  bool outputIsU8 = false;
  float blendScale = 0.7397f;

  SharedImageD3D11 colorShared;
  SharedImageD3D11 outputShared;

  ComPtr<ID3D11Fence> d3dFence;
  HANDLE fenceNtHandle = nullptr;
  VkSemaphore vkTimelineSem = VK_NULL_HANDLE;
  uint64_t fenceValue = 0;
  uint64_t lastCopyDoneVal = 0;

  LocalImage prevColor;
  LocalImage autoMotion;
  LocalImage history[3][2];
  vk::Buffer paramsBuf[3][2];
  std::unique_ptr<nr::Graph> graph;
  nr::Geometry geometry = {};
  nr::Activation* features = nullptr;

  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkDescriptorSet descSets[3][2][3] = {};
  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cmdBufs[3][2] = {};

  uint32_t frameIndex = 0;
  uint32_t framesSinceReset = 0;
  uint32_t validHistoryPasses = 0;
};

static bool CreateSharedImageD3D11(SharedEngine& eng, ID3D11Device* d3dDev, uint32_t w, uint32_t h,
                                   uint32_t dxgiFmt, UINT d3dBindFlags, VkImageUsageFlags vkUsage,
                                   bool forStorageWrite, SharedImageD3D11& out) {
  uint32_t normFmt = NormalizeSharedDxgiFormat(dxgiFmt);
  VkFormat vkFmt = DxgiToVkFormat(normFmt);
  if (vkFmt == VK_FORMAT_UNDEFINED) return false;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = static_cast<DXGI_FORMAT>(normFmt);
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = d3dBindFlags;
  td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

  HRESULT hr = d3dDev->CreateTexture2D(&td, nullptr, &out.d3dTex);
  if (FAILED(hr) || !out.d3dTex) return false;

  ComPtr<IDXGIResource1> dxgiRes;
  hr = out.d3dTex.As(&dxgiRes);
  if (FAILED(hr) || !dxgiRes) return false;

  hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &out.ntHandle);
  if (FAILED(hr) || !out.ntHandle) return false;

  const bool bgraStorage = forStorageWrite && (vkFmt == VK_FORMAT_B8G8R8A8_UNORM);
  VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.pNext = &emi;
  ii.flags = bgraStorage ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = vkFmt;
  ii.extent = {w, h, 1};
  ii.mipLevels = 1;
  ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_OPTIMAL;
  ii.usage = vkUsage;
  ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VK_CHECK(vkCreateImage(eng.device, &ii, nullptr, &out.vkImage));

  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(eng.device, out.vkImage, &req);

  VkMemoryWin32HandlePropertiesKHR hpProps{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
  VK_CHECK(vkGetMemoryWin32HandlePropertiesKHR(
      eng.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, out.ntHandle, &hpProps));

  VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  ded.image = out.vkImage;
  VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
  imp.pNext = &ded;
  imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
  imp.handle = out.ntHandle;

  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.pNext = &imp;
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = eng.FindMemoryType(req.memoryTypeBits & hpProps.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VK_CHECK(vkAllocateMemory(eng.device, &ai, nullptr, &out.vkMemory));
  VK_CHECK(vkBindImageMemory(eng.device, out.vkImage, out.vkMemory, 0));

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = out.vkImage;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = bgraStorage ? VK_FORMAT_R8G8B8A8_UNORM : vkFmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VK_CHECK(vkCreateImageView(eng.device, &vi, nullptr, &out.vkView));

  out.vkFormat = vkFmt;
  out.isBgraStorage = bgraStorage;
  out.width = w;
  out.height = h;
  return true;
}

static void DestroySharedImageD3D11(SharedEngine& eng, SharedImageD3D11& img) {
  if (img.vkView) vkDestroyImageView(eng.device, img.vkView, nullptr);
  if (img.vkImage) vkDestroyImage(eng.device, img.vkImage, nullptr);
  if (img.vkMemory) vkFreeMemory(eng.device, img.vkMemory, nullptr);
  if (img.ntHandle) CloseHandle(img.ntHandle);
  img.d3dTex.Reset();
  img = {};
}

static bool IsD3D11SupportedImpl(void* aD3d11Device) {
  if (!aD3d11Device) return false;
  auto* d3dDev = static_cast<ID3D11Device*>(aD3d11Device);
  ComPtr<ID3D11Device5> dev5;
  if (FAILED(d3dDev->QueryInterface(IID_PPV_ARGS(&dev5))) || !dev5) return false;
  SharedEngine& eng = GetEngine();
  std::lock_guard<std::mutex> lock(eng.mutex);
  return eng.EnsureInitializedD3D11(d3dDev);
}

static void DestroyD3D11SessionImpl(void* aSession) {
  if (!aSession) return;
  auto* s = static_cast<MagmaNRD3D11Session*>(aSession);
  SharedEngine& eng = *s->engine;
  std::lock_guard<std::mutex> lock(eng.mutex);
  if (eng.device) {
    vkDeviceWaitIdle(eng.device);
    if (s->cmdPool) vkDestroyCommandPool(eng.device, s->cmdPool, nullptr);
    if (s->descPool) vkDestroyDescriptorPool(eng.device, s->descPool, nullptr);
    s->graph.reset();
    for (int pass = 0; pass < 3; ++pass) {
      for (int i = 0; i < 2; ++i) {
        eng.context->destroyBuffer(s->paramsBuf[pass][i]);
        eng.DestroyLocalImage(s->history[pass][i]);
      }
    }
    eng.DestroyLocalImage(s->autoMotion);
    eng.DestroyLocalImage(s->prevColor);
    if (s->vkTimelineSem) vkDestroySemaphore(eng.device, s->vkTimelineSem, nullptr);
    if (s->fenceNtHandle) CloseHandle(s->fenceNtHandle);
    DestroySharedImageD3D11(eng, s->colorShared);
    DestroySharedImageD3D11(eng, s->outputShared);
  }
  delete s;
}

static void* CreateD3D11SessionImpl(void* aD3d11Device, const MagmaNRSessionDesc* aDesc) {
  if (!aD3d11Device || !aDesc || aDesc->width < 33 || aDesc->height < 33) {
    return nullptr;
  }
  auto* d3dDev = static_cast<ID3D11Device*>(aD3d11Device);
  ComPtr<ID3D11Device5> dev5;
  if (FAILED(d3dDev->QueryInterface(IID_PPV_ARGS(&dev5))) || !dev5) return nullptr;

  SharedEngine& eng = GetEngine();
  std::lock_guard<std::mutex> lock(eng.mutex);
  if (!eng.EnsureInitializedD3D11(d3dDev)) return nullptr;

  std::string modelDir = ResolveModelDir(aDesc->modelPath);
  if (modelDir.empty()) {
    std::fprintf(stderr, "[magma_nr] model directory not found\n");
    return nullptr;
  }

  auto s = std::make_unique<MagmaNRD3D11Session>();
  s->engine = &eng;
  s->d3dDevice = d3dDev;
  s->width = aDesc->width;
  s->height = aDesc->height;
  s->nrWidth = s->width;
  s->nrHeight = s->height;
  float scale = 1.0f;
  if (aDesc->preset == 1) scale = 0.75f;
  else if (aDesc->preset == 2) scale = 0.67f;
  else if (aDesc->preset == 3) scale = 0.50f;
  s->nrWidth = std::max<uint32_t>(
      64u, std::min<uint32_t>(s->width, static_cast<uint32_t>(s->width * scale) & ~1u));
  s->nrHeight = std::max<uint32_t>(
      64u, std::min<uint32_t>(s->height, static_cast<uint32_t>(s->height * scale) & ~1u));
  s->flowWidth = std::max<uint32_t>(32u, s->width / 2u);
  s->flowHeight = std::max<uint32_t>(32u, s->height / 2u);
  s->colorDxgi = NormalizeSharedDxgiFormat(
      aDesc->colorDxgiFormat ? aDesc->colorDxgiFormat
                             : static_cast<uint32_t>(DXGI_FORMAT_B8G8R8A8_UNORM));
  s->outputDxgi = NormalizeSharedDxgiFormat(
      aDesc->outputDxgiFormat ? aDesc->outputDxgiFormat : s->colorDxgi);
  s->outputIsU8 = IsU8OutputFormat(s->outputDxgi);

  try {
    nr::Model* model = eng.GetOrLoadModel(modelDir);
    try {
      const nr::Tensor& blend = model->tensor(70, 0, "blend_scale");
      if (blend.byteLength >= 2) {
        s->blendScale = num::f16ToF32(static_cast<uint16_t>(blend.bytes[0] | (blend.bytes[1] << 8)));
      }
    } catch (...) {
      s->blendScale = 0.7397f;
    }

    if (!CreateSharedImageD3D11(eng, d3dDev, s->width, s->height, s->colorDxgi,
                                D3D11_BIND_SHADER_RESOURCE,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                false, s->colorShared)) {
      throw std::runtime_error("failed to create D3D11 shared color image");
    }
    if (!CreateSharedImageD3D11(eng, d3dDev, s->width, s->height, s->outputDxgi,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                true, s->outputShared)) {
      throw std::runtime_error("failed to create D3D11 shared output image");
    }

    if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s->d3dFence)))) {
      throw std::runtime_error("D3D11 CreateFence(SHARED) failed");
    }
    if (FAILED(s->d3dFence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &s->fenceNtHandle)) ||
        !s->fenceNtHandle) {
      throw std::runtime_error("D3D11 fence CreateSharedHandle failed");
    }

    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &stci;
    VK_CHECK(vkCreateSemaphore(eng.device, &sci, nullptr, &s->vkTimelineSem));

    VkImportSemaphoreWin32HandleInfoKHR isem{
        VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
    isem.semaphore = s->vkTimelineSem;
    isem.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE_BIT;
    isem.handle = s->fenceNtHandle;
    VK_CHECK(vkImportSemaphoreWin32HandleKHR(eng.device, &isem));

    s->prevColor = eng.CreateLocalImage(
        s->width, s->height, s->colorShared.vkFormat,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    s->autoMotion = eng.CreateLocalImage(
        s->flowWidth, s->flowHeight, VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);

    for (int pass = 0; pass < 3; ++pass) {
      for (int i = 0; i < 2; ++i) {
        s->history[pass][i] = eng.CreateLocalImage(
            s->width, s->height, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
        s->paramsBuf[pass][i] = eng.context->createBuffer(
            sizeof(ParamsBlock), true, "nrD3D11Params", VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
      }
    }

    s->geometry = nr::Geometry::fromValid(s->nrWidth, s->nrHeight);
    nr::Graph::Options opts;
    opts.fusedBlocks = true;
    s->graph = std::make_unique<nr::Graph>(*eng.context, *model, *eng.kernels, s->geometry, opts);
    s->features = s->graph->allocate(
        "nr d3d11 features", s->geometry.fullWidth * s->geometry.fullHeight, 16, nr::Format::F32);
    {
      eng.context->fillZero(s->features->buffer);
      VkCommandBuffer warmCb = eng.context->beginCommands();
      s->graph->record(warmCb, *s->features);
      eng.context->endAndSubmit(warmCb, true);
    }

    VkDescriptorPoolSize poolSizes[4] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 24},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 24},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 36}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 24;
    dpci.poolSizeCount = 4;
    dpci.pPoolSizes = poolSizes;
    VK_CHECK(vkCreateDescriptorPool(eng.device, &dpci, nullptr, &s->descPool));

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = s->descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &eng.computeSetLayout;
    for (int pass = 0; pass < 3; ++pass) {
      for (int p = 0; p < 2; ++p) {
        for (int k = 0; k < 3; ++k) {
          VK_CHECK(vkAllocateDescriptorSets(eng.device, &dsai, &s->descSets[pass][p][k]));
        }
      }
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = eng.queueFamily;
    VK_CHECK(vkCreateCommandPool(eng.device, &cpci, nullptr, &s->cmdPool));

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = s->cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 6;
    VK_CHECK(vkAllocateCommandBuffers(eng.device, &cbai, &s->cmdBufs[0][0]));

    VkCommandBuffer initCb = eng.context->beginCommands();
    RecordImgBarrier(initCb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    RecordImgBarrier(initCb, s->outputShared.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    RecordImgBarrier(initCb, s->prevColor.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    RecordImgBarrier(initCb, s->autoMotion.vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    for (int pass = 0; pass < 3; ++pass) {
      for (int i = 0; i < 2; ++i) {
        RecordImgBarrier(initCb, s->history[pass][i].vkImage, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      }
    }
    eng.context->endAndSubmit(initCb, true);

    const nr::Activation& headAct = s->graph->head();
    const bool useFlow = (eng.flowPipeline != VK_NULL_HANDLE);

    for (int p = 0; p < 2; ++p) {
      eng.context->resetDescriptorPool(static_cast<uint32_t>(p));
      for (int pass = 0; pass < 3; ++pass) {
        VkImageView motView = useFlow ? s->autoMotion.vkView : eng.zeroMotionImage.vkView;
        VkDescriptorImageInfo colorImg{eng.nearestSampler, s->colorShared.vkView,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo colorLinImg{eng.linearSampler, s->colorShared.vkView,
                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo prevLinImg{eng.linearSampler, s->prevColor.vkView,
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo histPrev{eng.linearSampler, s->history[pass][p].vkView,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo motImg{useFlow ? eng.linearSampler : eng.nearestSampler, motView,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo motOutImg{VK_NULL_HANDLE, s->autoMotion.vkView,
                                        VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo outImg{VK_NULL_HANDLE, s->outputShared.vkView,
                                     VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo histNext{VK_NULL_HANDLE, s->history[pass][p ^ 1].vkView,
                                       VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo featBuf{s->features->buffer.buffer, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo headBuf{headAct.buffer.buffer, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo ubo{s->paramsBuf[pass][p].buffer, 0, sizeof(ParamsBlock)};

        VkWriteDescriptorSet writes[16] = {};
        auto setW = [&](int idx, VkDescriptorSet set, uint32_t binding, VkDescriptorType type,
                        const VkDescriptorImageInfo* img, const VkDescriptorBufferInfo* buf) {
          writes[idx].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
          writes[idx].dstSet = set;
          writes[idx].dstBinding = binding;
          writes[idx].descriptorCount = 1;
          writes[idx].descriptorType = type;
          writes[idx].pImageInfo = img;
          writes[idx].pBufferInfo = buf;
        };
        setW(0, s->descSets[pass][p][0], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &colorLinImg, nullptr);
        setW(1, s->descSets[pass][p][0], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histPrev, nullptr);
        setW(2, s->descSets[pass][p][0], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &motImg, nullptr);
        setW(3, s->descSets[pass][p][0], 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &featBuf);
        setW(4, s->descSets[pass][p][0], 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ubo);
        setW(5, s->descSets[pass][p][1], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &colorImg, nullptr);
        setW(6, s->descSets[pass][p][1], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &histPrev, nullptr);
        setW(7, s->descSets[pass][p][1], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &motImg, nullptr);
        setW(8, s->descSets[pass][p][1], 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &headBuf);
        setW(9, s->descSets[pass][p][1], 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ubo);
        setW(10, s->descSets[pass][p][1], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outImg, nullptr);
        setW(11, s->descSets[pass][p][1], 6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &histNext, nullptr);
        setW(12, s->descSets[pass][p][2], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &colorLinImg, nullptr);
        setW(13, s->descSets[pass][p][2], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &prevLinImg, nullptr);
        setW(14, s->descSets[pass][p][2], 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ubo);
        setW(15, s->descSets[pass][p][2], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &motOutImg, nullptr);
        vkUpdateDescriptorSets(eng.device, 16, writes, 0, nullptr);

        VkCommandBuffer cb = s->cmdBufs[pass][p];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK_CHECK(vkBeginCommandBuffer(cb, &bi));

        RecordImgBarrier(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        RecordImgBarrier(cb, s->outputShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        RecordImgBarrier(cb, s->history[pass][p ^ 1].vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);

        if (useFlow && pass == 0) {
          RecordImgBarrier(cb, s->autoMotion.vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
          vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.flowPipeline);
          vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.computeLayout, 0, 1,
                                  &s->descSets[pass][p][2], 0, nullptr);
          vkCmdDispatch(cb, (s->flowWidth + 7) / 8, (s->flowHeight + 7) / 8, 1);
          RecordImgBarrier(cb, s->autoMotion.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }

        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.preprocessPipeline);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.computeLayout, 0, 1,
                                &s->descSets[pass][p][0], 0, nullptr);
        vkCmdDispatch(cb, (s->geometry.fullWidth + 7) / 8, (s->geometry.fullHeight + 7) / 8, 1);
        eng.context->computeBarrier(cb);

        s->graph->record(cb, *s->features);
        eng.context->computeBarrier(cb);

        VkPipeline compPipe = s->outputIsU8 ? eng.compositeU8Pipeline : eng.compositeF16Pipeline;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, compPipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, eng.computeLayout, 0, 1,
                                &s->descSets[pass][p][1], 0, nullptr);
        vkCmdDispatch(cb, (s->width + 7) / 8, (s->height + 7) / 8, 1);

        if (useFlow && pass == 0) {
          RecordImgBarrier(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
          RecordImgBarrier(cb, s->prevColor.vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
          VkImageCopy copyReg = {};
          copyReg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          copyReg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          copyReg.extent = {s->width, s->height, 1};
          vkCmdCopyImage(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         s->prevColor.vkImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyReg);
          RecordImgBarrier(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
          RecordImgBarrier(cb, s->prevColor.vkImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        } else {
          RecordImgBarrier(cb, s->colorShared.vkImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_GENERAL,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        }

        RecordImgBarrier(cb, s->history[pass][p ^ 1].vkImage, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        RecordImgBarrier(cb, s->outputShared.vkImage, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_GENERAL,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        VK_CHECK(vkEndCommandBuffer(cb));
      }
    }

    return s.release();
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "[magma_nr] createD3D11Session failed: %s\n", ex.what());
    DestroyD3D11SessionImpl(s.release());
    return nullptr;
  }
}

static bool ProcessD3D11Impl(void* aD3d11Context, void* aSession,
                             const MagmaNRD3D11EvalDesc* aDesc) {
  if (!aD3d11Context || !aSession || !aDesc || !aDesc->srcTexture || !aDesc->dstTexture) {
    return false;
  }
  auto* ctx = static_cast<ID3D11DeviceContext*>(aD3d11Context);
  ComPtr<ID3D11DeviceContext4> ctx4;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4))) || !ctx4) return false;

  auto* s = static_cast<MagmaNRD3D11Session*>(aSession);
  auto* srcTex = static_cast<ID3D11Texture2D*>(aDesc->srcTexture);
  auto* dstTex = static_cast<ID3D11Texture2D*>(aDesc->dstTexture);

  D3D11_TEXTURE2D_DESC sd = {};
  D3D11_TEXTURE2D_DESC dd = {};
  srcTex->GetDesc(&sd);
  dstTex->GetDesc(&dd);
  uint32_t cw = std::min<uint32_t>(s->width, std::min<uint32_t>(sd.Width, dd.Width));
  uint32_t ch = std::min<uint32_t>(s->height, std::min<uint32_t>(sd.Height, dd.Height));
  if (cw == 0 || ch == 0) return false;

  SharedEngine& eng = *s->engine;
  std::lock_guard<std::mutex> lock(eng.mutex);

  uint32_t rawStyle = static_cast<uint32_t>(aDesc->style);
  uint32_t styleId = std::min<uint32_t>(rawStyle & 0xFFu, 2u);
  uint32_t passCount = (rawStyle >> 8u) & 0xFFu;
  if (passCount < 1u) passCount = 1u;
  if (passCount > 3u) passCount = 3u;
  if ((aDesc->flags & kMagmaNRFlagEnabled) == 0u) passCount = 1u;

  if (aDesc->flags & kMagmaNRFlagReset) {
    s->framesSinceReset = 0;
    s->validHistoryPasses = 0;
  }

  uint32_t basePad0 = 0;
  if (aDesc->flags & kMagmaNRFlagOutputSrgb) basePad0 |= 1u;
  if (aDesc->flags & kMagmaNRFlagInputSrgb) basePad0 |= 2u;
  if ((aDesc->flags & kMagmaNRFlagOutputBgra) || s->outputShared.isBgraStorage) basePad0 |= 8u;
  if (aDesc->flags & kMagmaNRFlagFlipY) basePad0 |= 16u;

  const bool wantsSplit = (aDesc->flags & kMagmaNRFlagSplitView) != 0u;
  const bool temporalOn = (aDesc->flags & kMagmaNRFlagTemporal) != 0u;
  const bool nrOn = (aDesc->flags & kMagmaNRFlagEnabled) != 0u;
  const uint32_t parity = s->frameIndex & 1u;
  uint64_t lastDoneVal = 0;

  for (uint32_t pass = 0; pass < passCount; ++pass) {
    if (pass == 0) {
      if (s->lastCopyDoneVal > 0) {
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &s->vkTimelineSem;
        wi.pValues = &s->lastCopyDoneVal;
        vkWaitSemaphores(eng.device, &wi, 500000000ULL);
      }
      D3D11_BOX box = {0, 0, 0, cw, ch, 1};
      ctx->CopySubresourceRegion(s->colorShared.d3dTex.Get(), 0, 0, 0, 0, srcTex, 0, &box);
    } else {
      D3D11_BOX box = {0, 0, 0, cw, ch, 1};
      ctx->CopySubresourceRegion(s->colorShared.d3dTex.Get(), 0, 0, 0, 0,
                                 s->outputShared.d3dTex.Get(), 0, &box);
    }

    uint32_t pad0 = basePad0;
    if (passCount == 1u && wantsSplit) pad0 |= 4u;
    const bool hasPassHistory =
        temporalOn && (s->framesSinceReset > 0) && (pass < s->validHistoryPasses);

    ParamsBlock pb = {};
    pb.fullWidth = s->geometry.fullWidth;
    pb.fullHeight = s->geometry.fullHeight;
    pb.validWidth = s->nrWidth;
    pb.validHeight = s->nrHeight;
    pb.sourceWidth = s->width;
    pb.sourceHeight = s->height;
    pb.autoMask = (aDesc->flags & kMagmaNRFlagAutoMask) ? 1.0f : -1.0f;
    pb.paperWhite = aDesc->paperWhite > 0.0f ? aDesc->paperWhite : 1.0f;
    pb.colorStrength = aDesc->colorStrength >= 0.0f ? aDesc->colorStrength : 1.0f;
    pb.intensity = std::clamp(aDesc->intensity, 0.0f, 1.0f);
    pb.localTone = aDesc->localToneStrength;
    pb.localStructure = aDesc->localStructureStrength;
    pb.skinStructure = aDesc->skinStructureStrength;
    pb.style = static_cast<float>(styleId);
    pb.historyValid = hasPassHistory ? 1u : 0u;
    pb.seed = temporalOn ? (pass * 17u) : (s->frameIndex * 3u + pass);
    pb.nrEnabled = nrOn ? 1u : 0u;
    pb.pad0 = pad0;
    pb.blendScale = s->blendScale;
    pb.pad1 = std::clamp(aDesc->splitPosition, 0.0f, 1.0f);
    pb.styleGamma = 1.0f;
    pb.styleVibrance = 1.0f;
    pb.styleStrength = 1.0f;
    std::memcpy(s->paramsBuf[pass][parity].mapped, &pb, sizeof(pb));

    const uint64_t waitVal = ++s->fenceValue;
    const uint64_t doneVal = ++s->fenceValue;
    if (FAILED(ctx4->Signal(s->d3dFence.Get(), waitVal))) return false;
    ctx->Flush();

    VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tsi.waitSemaphoreValueCount = 1;
    tsi.pWaitSemaphoreValues = &waitVal;
    tsi.signalSemaphoreValueCount = 1;
    tsi.pSignalSemaphoreValues = &doneVal;

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    sub.pNext = &tsi;
    sub.waitSemaphoreCount = 1;
    sub.pWaitSemaphores = &s->vkTimelineSem;
    sub.pWaitDstStageMask = &waitStage;
    sub.commandBufferCount = 1;
    sub.pCommandBuffers = &s->cmdBufs[pass][parity];
    sub.signalSemaphoreCount = 1;
    sub.pSignalSemaphores = &s->vkTimelineSem;

    if (vkQueueSubmit(eng.context->queue(), 1, &sub, VK_NULL_HANDLE) != VK_SUCCESS) {
      return false;
    }
    if (FAILED(ctx4->Wait(s->d3dFence.Get(), doneVal))) return false;

    lastDoneVal = doneVal;
  }

  ++s->frameIndex;
  s->validHistoryPasses = nrOn ? passCount : 0u;

  D3D11_BOX copyBox = {0, 0, 0, cw, ch, 1};
  ctx->CopySubresourceRegion(dstTex, 0, 0, 0, 0, s->outputShared.d3dTex.Get(), 0, &copyBox);
  if (passCount > 1u && wantsSplit) {
    uint32_t splitPx = static_cast<uint32_t>(std::clamp(aDesc->splitPosition, 0.0f, 1.0f) * float(cw));
    if (splitPx > 0) {
      D3D11_BOX leftBox = {0, 0, 0, splitPx, ch, 1};
      ctx->CopySubresourceRegion(dstTex, 0, 0, 0, 0, srcTex, 0, &leftBox);
    }
  }
  const uint64_t copyDoneVal = ++s->fenceValue;
  if (SUCCEEDED(ctx4->Signal(s->d3dFence.Get(), copyDoneVal))) {
    ctx->Flush();
    s->lastCopyDoneVal = copyDoneVal;
  } else {
    s->lastCopyDoneVal = lastDoneVal;
  }
  ++s->framesSinceReset;
  return true;
}

static const MagmaNRApi kApi = {
    kMagmaNRAbiVersion,
    static_cast<uint32_t>(sizeof(MagmaNRApi)),
    &IsDeviceSupportedImpl,
    &CreateSessionImpl,
    &PrepareInputCopyImpl,
    &DispatchAndSyncImpl,
    &CopyOutputImpl,
    &DestroySessionImpl,
    &IsD3D11SupportedImpl,
    &CreateD3D11SessionImpl,
    &ProcessD3D11Impl,
    &DestroyD3D11SessionImpl,
};

}

extern "C" __declspec(dllexport) const MagmaNRApi* MagmaNR_GetApi(void) {
  return &kApi;
}
