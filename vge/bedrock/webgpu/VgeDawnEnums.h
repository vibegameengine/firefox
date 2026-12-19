#ifndef VGE_WEBGPU_VGEDAWNENUMS_H_
#define VGE_WEBGPU_VGEDAWNENUMS_H_

#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace vge::webgpu {

inline WGPUAddressMode ToDawn(mozilla::dom::GPUAddressMode aValue) {
  switch (aValue) {
    case mozilla::dom::GPUAddressMode::Clamp_to_edge:
      return WGPUAddressMode_ClampToEdge;
    case mozilla::dom::GPUAddressMode::Repeat:
      return WGPUAddressMode_Repeat;
    case mozilla::dom::GPUAddressMode::Mirror_repeat:
      return WGPUAddressMode_MirrorRepeat;
  }
  return static_cast<WGPUAddressMode>(0);
}

inline WGPUBlendFactor ToDawn(mozilla::dom::GPUBlendFactor aValue) {
  switch (aValue) {
    case mozilla::dom::GPUBlendFactor::Zero:
      return WGPUBlendFactor_Zero;
    case mozilla::dom::GPUBlendFactor::One:
      return WGPUBlendFactor_One;
    case mozilla::dom::GPUBlendFactor::Src:
      return WGPUBlendFactor_Src;
    case mozilla::dom::GPUBlendFactor::One_minus_src:
      return WGPUBlendFactor_OneMinusSrc;
    case mozilla::dom::GPUBlendFactor::Src_alpha:
      return WGPUBlendFactor_SrcAlpha;
    case mozilla::dom::GPUBlendFactor::One_minus_src_alpha:
      return WGPUBlendFactor_OneMinusSrcAlpha;
    case mozilla::dom::GPUBlendFactor::Dst:
      return WGPUBlendFactor_Dst;
    case mozilla::dom::GPUBlendFactor::One_minus_dst:
      return WGPUBlendFactor_OneMinusDst;
    case mozilla::dom::GPUBlendFactor::Dst_alpha:
      return WGPUBlendFactor_DstAlpha;
    case mozilla::dom::GPUBlendFactor::One_minus_dst_alpha:
      return WGPUBlendFactor_OneMinusDstAlpha;
    case mozilla::dom::GPUBlendFactor::Src_alpha_saturated:
      return WGPUBlendFactor_SrcAlphaSaturated;
    case mozilla::dom::GPUBlendFactor::Constant:
      return WGPUBlendFactor_Constant;
    case mozilla::dom::GPUBlendFactor::One_minus_constant:
      return WGPUBlendFactor_OneMinusConstant;
    case mozilla::dom::GPUBlendFactor::Src1:
      return WGPUBlendFactor_Src1;
    case mozilla::dom::GPUBlendFactor::One_minus_src1:
      return WGPUBlendFactor_OneMinusSrc1;
    case mozilla::dom::GPUBlendFactor::Src1_alpha:
      return WGPUBlendFactor_Src1Alpha;
    case mozilla::dom::GPUBlendFactor::One_minus_src1_alpha:
      return WGPUBlendFactor_OneMinusSrc1Alpha;
  }
  return static_cast<WGPUBlendFactor>(0);
}

inline WGPUBlendOperation ToDawn(mozilla::dom::GPUBlendOperation aValue) {
  switch (aValue) {
    case mozilla::dom::GPUBlendOperation::Add:
      return WGPUBlendOperation_Add;
    case mozilla::dom::GPUBlendOperation::Subtract:
      return WGPUBlendOperation_Subtract;
    case mozilla::dom::GPUBlendOperation::Reverse_subtract:
      return WGPUBlendOperation_ReverseSubtract;
    case mozilla::dom::GPUBlendOperation::Min:
      return WGPUBlendOperation_Min;
    case mozilla::dom::GPUBlendOperation::Max:
      return WGPUBlendOperation_Max;
  }
  return static_cast<WGPUBlendOperation>(0);
}

inline WGPUBufferBindingType ToDawn(mozilla::dom::GPUBufferBindingType aValue) {
  switch (aValue) {
    case mozilla::dom::GPUBufferBindingType::Uniform:
      return WGPUBufferBindingType_Uniform;
    case mozilla::dom::GPUBufferBindingType::Storage:
      return WGPUBufferBindingType_Storage;
    case mozilla::dom::GPUBufferBindingType::Read_only_storage:
      return WGPUBufferBindingType_ReadOnlyStorage;
  }
  return static_cast<WGPUBufferBindingType>(0);
}

inline WGPUBufferMapState ToDawn(mozilla::dom::GPUBufferMapState aValue) {
  switch (aValue) {
    case mozilla::dom::GPUBufferMapState::Unmapped:
      return WGPUBufferMapState_Unmapped;
    case mozilla::dom::GPUBufferMapState::Pending:
      return WGPUBufferMapState_Pending;
    case mozilla::dom::GPUBufferMapState::Mapped:
      return WGPUBufferMapState_Mapped;
  }
  return static_cast<WGPUBufferMapState>(0);
}

inline WGPUCompareFunction ToDawn(mozilla::dom::GPUCompareFunction aValue) {
  switch (aValue) {
    case mozilla::dom::GPUCompareFunction::Never:
      return WGPUCompareFunction_Never;
    case mozilla::dom::GPUCompareFunction::Less:
      return WGPUCompareFunction_Less;
    case mozilla::dom::GPUCompareFunction::Equal:
      return WGPUCompareFunction_Equal;
    case mozilla::dom::GPUCompareFunction::Less_equal:
      return WGPUCompareFunction_LessEqual;
    case mozilla::dom::GPUCompareFunction::Greater:
      return WGPUCompareFunction_Greater;
    case mozilla::dom::GPUCompareFunction::Not_equal:
      return WGPUCompareFunction_NotEqual;
    case mozilla::dom::GPUCompareFunction::Greater_equal:
      return WGPUCompareFunction_GreaterEqual;
    case mozilla::dom::GPUCompareFunction::Always:
      return WGPUCompareFunction_Always;
  }
  return static_cast<WGPUCompareFunction>(0);
}

inline WGPUCompilationMessageType ToDawn(mozilla::dom::GPUCompilationMessageType aValue) {
  switch (aValue) {
    case mozilla::dom::GPUCompilationMessageType::Error:
      return WGPUCompilationMessageType_Error;
    case mozilla::dom::GPUCompilationMessageType::Warning:
      return WGPUCompilationMessageType_Warning;
    case mozilla::dom::GPUCompilationMessageType::Info:
      return WGPUCompilationMessageType_Info;
  }
  return static_cast<WGPUCompilationMessageType>(0);
}

inline WGPUCullMode ToDawn(mozilla::dom::GPUCullMode aValue) {
  switch (aValue) {
    case mozilla::dom::GPUCullMode::None:
      return WGPUCullMode_None;
    case mozilla::dom::GPUCullMode::Front:
      return WGPUCullMode_Front;
    case mozilla::dom::GPUCullMode::Back:
      return WGPUCullMode_Back;
  }
  return static_cast<WGPUCullMode>(0);
}

inline WGPUDeviceLostReason ToDawn(mozilla::dom::GPUDeviceLostReason aValue) {
  switch (aValue) {
    case mozilla::dom::GPUDeviceLostReason::Unknown:
      return WGPUDeviceLostReason_Unknown;
    case mozilla::dom::GPUDeviceLostReason::Destroyed:
      return WGPUDeviceLostReason_Destroyed;
  }
  return static_cast<WGPUDeviceLostReason>(0);
}

inline WGPUErrorFilter ToDawn(mozilla::dom::GPUErrorFilter aValue) {
  switch (aValue) {
    case mozilla::dom::GPUErrorFilter::Validation:
      return WGPUErrorFilter_Validation;
    case mozilla::dom::GPUErrorFilter::Out_of_memory:
      return WGPUErrorFilter_OutOfMemory;
    case mozilla::dom::GPUErrorFilter::Internal:
      return WGPUErrorFilter_Internal;
  }
  return static_cast<WGPUErrorFilter>(0);
}

inline WGPUFeatureName ToDawn(mozilla::dom::GPUFeatureName aValue) {
  switch (aValue) {
    case mozilla::dom::GPUFeatureName::Core_features_and_limits:
      return WGPUFeatureName_CoreFeaturesAndLimits;
    case mozilla::dom::GPUFeatureName::Depth_clip_control:
      return WGPUFeatureName_DepthClipControl;
    case mozilla::dom::GPUFeatureName::Depth32float_stencil8:
      return WGPUFeatureName_Depth32FloatStencil8;
    case mozilla::dom::GPUFeatureName::Texture_compression_bc:
      return WGPUFeatureName_TextureCompressionBC;
    case mozilla::dom::GPUFeatureName::Texture_compression_bc_sliced_3d:
      return WGPUFeatureName_TextureCompressionBCSliced3D;
    case mozilla::dom::GPUFeatureName::Texture_compression_etc2:
      return WGPUFeatureName_TextureCompressionETC2;
    case mozilla::dom::GPUFeatureName::Texture_compression_astc:
      return WGPUFeatureName_TextureCompressionASTC;
    case mozilla::dom::GPUFeatureName::Texture_compression_astc_sliced_3d:
      return WGPUFeatureName_TextureCompressionASTCSliced3D;
    case mozilla::dom::GPUFeatureName::Timestamp_query:
      return WGPUFeatureName_TimestampQuery;
    case mozilla::dom::GPUFeatureName::Indirect_first_instance:
      return WGPUFeatureName_IndirectFirstInstance;
    case mozilla::dom::GPUFeatureName::Shader_f16:
      return WGPUFeatureName_ShaderF16;
    case mozilla::dom::GPUFeatureName::Rg11b10ufloat_renderable:
      return WGPUFeatureName_RG11B10UfloatRenderable;
    case mozilla::dom::GPUFeatureName::Bgra8unorm_storage:
      return WGPUFeatureName_BGRA8UnormStorage;
    case mozilla::dom::GPUFeatureName::Float32_filterable:
      return WGPUFeatureName_Float32Filterable;
    case mozilla::dom::GPUFeatureName::Float32_blendable:
      return WGPUFeatureName_Float32Blendable;
    case mozilla::dom::GPUFeatureName::Clip_distances:
      return WGPUFeatureName_ClipDistances;
    case mozilla::dom::GPUFeatureName::Dual_source_blending:
      return WGPUFeatureName_DualSourceBlending;
    case mozilla::dom::GPUFeatureName::Subgroups:
      return WGPUFeatureName_Subgroups;
    case mozilla::dom::GPUFeatureName::Primitive_index:
      return WGPUFeatureName_PrimitiveIndex;
    case mozilla::dom::GPUFeatureName::Atomic_vec2u_min_max:
      return WGPUFeatureName_AtomicVec2uMinMax;
    case mozilla::dom::GPUFeatureName::Texture_formats_tier1:
      return WGPUFeatureName_TextureFormatsTier1;
    case mozilla::dom::GPUFeatureName::Texture_formats_tier2:
      return WGPUFeatureName_TextureFormatsTier2;
    case mozilla::dom::GPUFeatureName::Ray_query:
      return WGPUFeatureName_RayQuery;
    case mozilla::dom::GPUFeatureName::Magma_neural_rendering:
      return WGPUFeatureName_MagmaNeuralRendering;
  }
  return static_cast<WGPUFeatureName>(0);
}

inline WGPUFilterMode ToDawn(mozilla::dom::GPUFilterMode aValue) {
  switch (aValue) {
    case mozilla::dom::GPUFilterMode::Nearest:
      return WGPUFilterMode_Nearest;
    case mozilla::dom::GPUFilterMode::Linear:
      return WGPUFilterMode_Linear;
  }
  return static_cast<WGPUFilterMode>(0);
}

inline WGPUFrontFace ToDawn(mozilla::dom::GPUFrontFace aValue) {
  switch (aValue) {
    case mozilla::dom::GPUFrontFace::Ccw:
      return WGPUFrontFace_CCW;
    case mozilla::dom::GPUFrontFace::Cw:
      return WGPUFrontFace_CW;
  }
  return static_cast<WGPUFrontFace>(0);
}

inline WGPUIndexFormat ToDawn(mozilla::dom::GPUIndexFormat aValue) {
  switch (aValue) {
    case mozilla::dom::GPUIndexFormat::Uint16:
      return WGPUIndexFormat_Uint16;
    case mozilla::dom::GPUIndexFormat::Uint32:
      return WGPUIndexFormat_Uint32;
  }
  return static_cast<WGPUIndexFormat>(0);
}

inline WGPULoadOp ToDawn(mozilla::dom::GPULoadOp aValue) {
  switch (aValue) {
    case mozilla::dom::GPULoadOp::Load:
      return WGPULoadOp_Load;
    case mozilla::dom::GPULoadOp::Clear:
      return WGPULoadOp_Clear;
  }
  return static_cast<WGPULoadOp>(0);
}

inline WGPUMipmapFilterMode ToDawn(mozilla::dom::GPUMipmapFilterMode aValue) {
  switch (aValue) {
    case mozilla::dom::GPUMipmapFilterMode::Nearest:
      return WGPUMipmapFilterMode_Nearest;
    case mozilla::dom::GPUMipmapFilterMode::Linear:
      return WGPUMipmapFilterMode_Linear;
  }
  return static_cast<WGPUMipmapFilterMode>(0);
}

inline WGPUPowerPreference ToDawn(mozilla::dom::GPUPowerPreference aValue) {
  switch (aValue) {
    case mozilla::dom::GPUPowerPreference::Low_power:
      return WGPUPowerPreference_LowPower;
    case mozilla::dom::GPUPowerPreference::High_performance:
      return WGPUPowerPreference_HighPerformance;
  }
  return static_cast<WGPUPowerPreference>(0);
}

inline WGPUPrimitiveTopology ToDawn(mozilla::dom::GPUPrimitiveTopology aValue) {
  switch (aValue) {
    case mozilla::dom::GPUPrimitiveTopology::Point_list:
      return WGPUPrimitiveTopology_PointList;
    case mozilla::dom::GPUPrimitiveTopology::Line_list:
      return WGPUPrimitiveTopology_LineList;
    case mozilla::dom::GPUPrimitiveTopology::Line_strip:
      return WGPUPrimitiveTopology_LineStrip;
    case mozilla::dom::GPUPrimitiveTopology::Triangle_list:
      return WGPUPrimitiveTopology_TriangleList;
    case mozilla::dom::GPUPrimitiveTopology::Triangle_strip:
      return WGPUPrimitiveTopology_TriangleStrip;
  }
  return static_cast<WGPUPrimitiveTopology>(0);
}

inline WGPUQueryType ToDawn(mozilla::dom::GPUQueryType aValue) {
  switch (aValue) {
    case mozilla::dom::GPUQueryType::Occlusion:
      return WGPUQueryType_Occlusion;
    case mozilla::dom::GPUQueryType::Timestamp:
      return WGPUQueryType_Timestamp;
  }
  return static_cast<WGPUQueryType>(0);
}

inline WGPUSamplerBindingType ToDawn(mozilla::dom::GPUSamplerBindingType aValue) {
  switch (aValue) {
    case mozilla::dom::GPUSamplerBindingType::Filtering:
      return WGPUSamplerBindingType_Filtering;
    case mozilla::dom::GPUSamplerBindingType::Non_filtering:
      return WGPUSamplerBindingType_NonFiltering;
    case mozilla::dom::GPUSamplerBindingType::Comparison:
      return WGPUSamplerBindingType_Comparison;
  }
  return static_cast<WGPUSamplerBindingType>(0);
}

inline WGPUStencilOperation ToDawn(mozilla::dom::GPUStencilOperation aValue) {
  switch (aValue) {
    case mozilla::dom::GPUStencilOperation::Keep:
      return WGPUStencilOperation_Keep;
    case mozilla::dom::GPUStencilOperation::Zero:
      return WGPUStencilOperation_Zero;
    case mozilla::dom::GPUStencilOperation::Replace:
      return WGPUStencilOperation_Replace;
    case mozilla::dom::GPUStencilOperation::Invert:
      return WGPUStencilOperation_Invert;
    case mozilla::dom::GPUStencilOperation::Increment_clamp:
      return WGPUStencilOperation_IncrementClamp;
    case mozilla::dom::GPUStencilOperation::Decrement_clamp:
      return WGPUStencilOperation_DecrementClamp;
    case mozilla::dom::GPUStencilOperation::Increment_wrap:
      return WGPUStencilOperation_IncrementWrap;
    case mozilla::dom::GPUStencilOperation::Decrement_wrap:
      return WGPUStencilOperation_DecrementWrap;
  }
  return static_cast<WGPUStencilOperation>(0);
}

inline WGPUStorageTextureAccess ToDawn(mozilla::dom::GPUStorageTextureAccess aValue) {
  switch (aValue) {
    case mozilla::dom::GPUStorageTextureAccess::Write_only:
      return WGPUStorageTextureAccess_WriteOnly;
    case mozilla::dom::GPUStorageTextureAccess::Read_only:
      return WGPUStorageTextureAccess_ReadOnly;
    case mozilla::dom::GPUStorageTextureAccess::Read_write:
      return WGPUStorageTextureAccess_ReadWrite;
  }
  return static_cast<WGPUStorageTextureAccess>(0);
}

inline WGPUStoreOp ToDawn(mozilla::dom::GPUStoreOp aValue) {
  switch (aValue) {
    case mozilla::dom::GPUStoreOp::Store:
      return WGPUStoreOp_Store;
    case mozilla::dom::GPUStoreOp::Discard:
      return WGPUStoreOp_Discard;
  }
  return static_cast<WGPUStoreOp>(0);
}

inline WGPUTextureAspect ToDawn(mozilla::dom::GPUTextureAspect aValue) {
  switch (aValue) {
    case mozilla::dom::GPUTextureAspect::All:
      return WGPUTextureAspect_All;
    case mozilla::dom::GPUTextureAspect::Stencil_only:
      return WGPUTextureAspect_StencilOnly;
    case mozilla::dom::GPUTextureAspect::Depth_only:
      return WGPUTextureAspect_DepthOnly;
  }
  return static_cast<WGPUTextureAspect>(0);
}

inline WGPUTextureDimension ToDawn(mozilla::dom::GPUTextureDimension aValue) {
  switch (aValue) {
    case mozilla::dom::GPUTextureDimension::_1d:
      return WGPUTextureDimension_1D;
    case mozilla::dom::GPUTextureDimension::_2d:
      return WGPUTextureDimension_2D;
    case mozilla::dom::GPUTextureDimension::_3d:
      return WGPUTextureDimension_3D;
  }
  return static_cast<WGPUTextureDimension>(0);
}

inline WGPUTextureFormat ToDawn(mozilla::dom::GPUTextureFormat aValue) {
  switch (aValue) {
    case mozilla::dom::GPUTextureFormat::R8unorm:
      return WGPUTextureFormat_R8Unorm;
    case mozilla::dom::GPUTextureFormat::R8snorm:
      return WGPUTextureFormat_R8Snorm;
    case mozilla::dom::GPUTextureFormat::R8uint:
      return WGPUTextureFormat_R8Uint;
    case mozilla::dom::GPUTextureFormat::R8sint:
      return WGPUTextureFormat_R8Sint;
    case mozilla::dom::GPUTextureFormat::R16unorm:
      return WGPUTextureFormat_R16Unorm;
    case mozilla::dom::GPUTextureFormat::R16snorm:
      return WGPUTextureFormat_R16Snorm;
    case mozilla::dom::GPUTextureFormat::R16uint:
      return WGPUTextureFormat_R16Uint;
    case mozilla::dom::GPUTextureFormat::R16sint:
      return WGPUTextureFormat_R16Sint;
    case mozilla::dom::GPUTextureFormat::R16float:
      return WGPUTextureFormat_R16Float;
    case mozilla::dom::GPUTextureFormat::Rg8unorm:
      return WGPUTextureFormat_RG8Unorm;
    case mozilla::dom::GPUTextureFormat::Rg8snorm:
      return WGPUTextureFormat_RG8Snorm;
    case mozilla::dom::GPUTextureFormat::Rg8uint:
      return WGPUTextureFormat_RG8Uint;
    case mozilla::dom::GPUTextureFormat::Rg8sint:
      return WGPUTextureFormat_RG8Sint;
    case mozilla::dom::GPUTextureFormat::R32uint:
      return WGPUTextureFormat_R32Uint;
    case mozilla::dom::GPUTextureFormat::R32sint:
      return WGPUTextureFormat_R32Sint;
    case mozilla::dom::GPUTextureFormat::R32float:
      return WGPUTextureFormat_R32Float;
    case mozilla::dom::GPUTextureFormat::Rg16unorm:
      return WGPUTextureFormat_RG16Unorm;
    case mozilla::dom::GPUTextureFormat::Rg16snorm:
      return WGPUTextureFormat_RG16Snorm;
    case mozilla::dom::GPUTextureFormat::Rg16uint:
      return WGPUTextureFormat_RG16Uint;
    case mozilla::dom::GPUTextureFormat::Rg16sint:
      return WGPUTextureFormat_RG16Sint;
    case mozilla::dom::GPUTextureFormat::Rg16float:
      return WGPUTextureFormat_RG16Float;
    case mozilla::dom::GPUTextureFormat::Rgba8unorm:
      return WGPUTextureFormat_RGBA8Unorm;
    case mozilla::dom::GPUTextureFormat::Rgba8unorm_srgb:
      return WGPUTextureFormat_RGBA8UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Rgba8snorm:
      return WGPUTextureFormat_RGBA8Snorm;
    case mozilla::dom::GPUTextureFormat::Rgba8uint:
      return WGPUTextureFormat_RGBA8Uint;
    case mozilla::dom::GPUTextureFormat::Rgba8sint:
      return WGPUTextureFormat_RGBA8Sint;
    case mozilla::dom::GPUTextureFormat::Bgra8unorm:
      return WGPUTextureFormat_BGRA8Unorm;
    case mozilla::dom::GPUTextureFormat::Bgra8unorm_srgb:
      return WGPUTextureFormat_BGRA8UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Rgb9e5ufloat:
      return WGPUTextureFormat_RGB9E5Ufloat;
    case mozilla::dom::GPUTextureFormat::Rgb10a2uint:
      return WGPUTextureFormat_RGB10A2Uint;
    case mozilla::dom::GPUTextureFormat::Rgb10a2unorm:
      return WGPUTextureFormat_RGB10A2Unorm;
    case mozilla::dom::GPUTextureFormat::Rg11b10ufloat:
      return WGPUTextureFormat_RG11B10Ufloat;
    case mozilla::dom::GPUTextureFormat::Rg32uint:
      return WGPUTextureFormat_RG32Uint;
    case mozilla::dom::GPUTextureFormat::Rg32sint:
      return WGPUTextureFormat_RG32Sint;
    case mozilla::dom::GPUTextureFormat::Rg32float:
      return WGPUTextureFormat_RG32Float;
    case mozilla::dom::GPUTextureFormat::Rgba16unorm:
      return WGPUTextureFormat_RGBA16Unorm;
    case mozilla::dom::GPUTextureFormat::Rgba16snorm:
      return WGPUTextureFormat_RGBA16Snorm;
    case mozilla::dom::GPUTextureFormat::Rgba16uint:
      return WGPUTextureFormat_RGBA16Uint;
    case mozilla::dom::GPUTextureFormat::Rgba16sint:
      return WGPUTextureFormat_RGBA16Sint;
    case mozilla::dom::GPUTextureFormat::Rgba16float:
      return WGPUTextureFormat_RGBA16Float;
    case mozilla::dom::GPUTextureFormat::Rgba32uint:
      return WGPUTextureFormat_RGBA32Uint;
    case mozilla::dom::GPUTextureFormat::Rgba32sint:
      return WGPUTextureFormat_RGBA32Sint;
    case mozilla::dom::GPUTextureFormat::Rgba32float:
      return WGPUTextureFormat_RGBA32Float;
    case mozilla::dom::GPUTextureFormat::Stencil8:
      return WGPUTextureFormat_Stencil8;
    case mozilla::dom::GPUTextureFormat::Depth16unorm:
      return WGPUTextureFormat_Depth16Unorm;
    case mozilla::dom::GPUTextureFormat::Depth24plus:
      return WGPUTextureFormat_Depth24Plus;
    case mozilla::dom::GPUTextureFormat::Depth24plus_stencil8:
      return WGPUTextureFormat_Depth24PlusStencil8;
    case mozilla::dom::GPUTextureFormat::Depth32float:
      return WGPUTextureFormat_Depth32Float;
    case mozilla::dom::GPUTextureFormat::Depth32float_stencil8:
      return WGPUTextureFormat_Depth32FloatStencil8;
    case mozilla::dom::GPUTextureFormat::Bc1_rgba_unorm:
      return WGPUTextureFormat_BC1RGBAUnorm;
    case mozilla::dom::GPUTextureFormat::Bc1_rgba_unorm_srgb:
      return WGPUTextureFormat_BC1RGBAUnormSrgb;
    case mozilla::dom::GPUTextureFormat::Bc2_rgba_unorm:
      return WGPUTextureFormat_BC2RGBAUnorm;
    case mozilla::dom::GPUTextureFormat::Bc2_rgba_unorm_srgb:
      return WGPUTextureFormat_BC2RGBAUnormSrgb;
    case mozilla::dom::GPUTextureFormat::Bc3_rgba_unorm:
      return WGPUTextureFormat_BC3RGBAUnorm;
    case mozilla::dom::GPUTextureFormat::Bc3_rgba_unorm_srgb:
      return WGPUTextureFormat_BC3RGBAUnormSrgb;
    case mozilla::dom::GPUTextureFormat::Bc4_r_unorm:
      return WGPUTextureFormat_BC4RUnorm;
    case mozilla::dom::GPUTextureFormat::Bc4_r_snorm:
      return WGPUTextureFormat_BC4RSnorm;
    case mozilla::dom::GPUTextureFormat::Bc5_rg_unorm:
      return WGPUTextureFormat_BC5RGUnorm;
    case mozilla::dom::GPUTextureFormat::Bc5_rg_snorm:
      return WGPUTextureFormat_BC5RGSnorm;
    case mozilla::dom::GPUTextureFormat::Bc6h_rgb_ufloat:
      return WGPUTextureFormat_BC6HRGBUfloat;
    case mozilla::dom::GPUTextureFormat::Bc6h_rgb_float:
      return WGPUTextureFormat_BC6HRGBFloat;
    case mozilla::dom::GPUTextureFormat::Bc7_rgba_unorm:
      return WGPUTextureFormat_BC7RGBAUnorm;
    case mozilla::dom::GPUTextureFormat::Bc7_rgba_unorm_srgb:
      return WGPUTextureFormat_BC7RGBAUnormSrgb;
    case mozilla::dom::GPUTextureFormat::Etc2_rgb8unorm:
      return WGPUTextureFormat_ETC2RGB8Unorm;
    case mozilla::dom::GPUTextureFormat::Etc2_rgb8unorm_srgb:
      return WGPUTextureFormat_ETC2RGB8UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Etc2_rgb8a1unorm:
      return WGPUTextureFormat_ETC2RGB8A1Unorm;
    case mozilla::dom::GPUTextureFormat::Etc2_rgb8a1unorm_srgb:
      return WGPUTextureFormat_ETC2RGB8A1UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Etc2_rgba8unorm:
      return WGPUTextureFormat_ETC2RGBA8Unorm;
    case mozilla::dom::GPUTextureFormat::Etc2_rgba8unorm_srgb:
      return WGPUTextureFormat_ETC2RGBA8UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Eac_r11unorm:
      return WGPUTextureFormat_EACR11Unorm;
    case mozilla::dom::GPUTextureFormat::Eac_r11snorm:
      return WGPUTextureFormat_EACR11Snorm;
    case mozilla::dom::GPUTextureFormat::Eac_rg11unorm:
      return WGPUTextureFormat_EACRG11Unorm;
    case mozilla::dom::GPUTextureFormat::Eac_rg11snorm:
      return WGPUTextureFormat_EACRG11Snorm;
    case mozilla::dom::GPUTextureFormat::Astc_4x4_unorm:
      return WGPUTextureFormat_ASTC4x4Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_4x4_unorm_srgb:
      return WGPUTextureFormat_ASTC4x4UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_5x4_unorm:
      return WGPUTextureFormat_ASTC5x4Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_5x4_unorm_srgb:
      return WGPUTextureFormat_ASTC5x4UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_5x5_unorm:
      return WGPUTextureFormat_ASTC5x5Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_5x5_unorm_srgb:
      return WGPUTextureFormat_ASTC5x5UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_6x5_unorm:
      return WGPUTextureFormat_ASTC6x5Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_6x5_unorm_srgb:
      return WGPUTextureFormat_ASTC6x5UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_6x6_unorm:
      return WGPUTextureFormat_ASTC6x6Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_6x6_unorm_srgb:
      return WGPUTextureFormat_ASTC6x6UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_8x5_unorm:
      return WGPUTextureFormat_ASTC8x5Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_8x5_unorm_srgb:
      return WGPUTextureFormat_ASTC8x5UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_8x6_unorm:
      return WGPUTextureFormat_ASTC8x6Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_8x6_unorm_srgb:
      return WGPUTextureFormat_ASTC8x6UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_8x8_unorm:
      return WGPUTextureFormat_ASTC8x8Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_8x8_unorm_srgb:
      return WGPUTextureFormat_ASTC8x8UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_10x5_unorm:
      return WGPUTextureFormat_ASTC10x5Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_10x5_unorm_srgb:
      return WGPUTextureFormat_ASTC10x5UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_10x6_unorm:
      return WGPUTextureFormat_ASTC10x6Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_10x6_unorm_srgb:
      return WGPUTextureFormat_ASTC10x6UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_10x8_unorm:
      return WGPUTextureFormat_ASTC10x8Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_10x8_unorm_srgb:
      return WGPUTextureFormat_ASTC10x8UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_10x10_unorm:
      return WGPUTextureFormat_ASTC10x10Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_10x10_unorm_srgb:
      return WGPUTextureFormat_ASTC10x10UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_12x10_unorm:
      return WGPUTextureFormat_ASTC12x10Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_12x10_unorm_srgb:
      return WGPUTextureFormat_ASTC12x10UnormSrgb;
    case mozilla::dom::GPUTextureFormat::Astc_12x12_unorm:
      return WGPUTextureFormat_ASTC12x12Unorm;
    case mozilla::dom::GPUTextureFormat::Astc_12x12_unorm_srgb:
      return WGPUTextureFormat_ASTC12x12UnormSrgb;
  }
  return static_cast<WGPUTextureFormat>(0);
}

inline WGPUTextureSampleType ToDawn(mozilla::dom::GPUTextureSampleType aValue) {
  switch (aValue) {
    case mozilla::dom::GPUTextureSampleType::Float:
      return WGPUTextureSampleType_Float;
    case mozilla::dom::GPUTextureSampleType::Unfilterable_float:
      return WGPUTextureSampleType_UnfilterableFloat;
    case mozilla::dom::GPUTextureSampleType::Depth:
      return WGPUTextureSampleType_Depth;
    case mozilla::dom::GPUTextureSampleType::Sint:
      return WGPUTextureSampleType_Sint;
    case mozilla::dom::GPUTextureSampleType::Uint:
      return WGPUTextureSampleType_Uint;
  }
  return static_cast<WGPUTextureSampleType>(0);
}

inline WGPUTextureViewDimension ToDawn(mozilla::dom::GPUTextureViewDimension aValue) {
  switch (aValue) {
    case mozilla::dom::GPUTextureViewDimension::_1d:
      return WGPUTextureViewDimension_1D;
    case mozilla::dom::GPUTextureViewDimension::_2d:
      return WGPUTextureViewDimension_2D;
    case mozilla::dom::GPUTextureViewDimension::_2d_array:
      return WGPUTextureViewDimension_2DArray;
    case mozilla::dom::GPUTextureViewDimension::Cube:
      return WGPUTextureViewDimension_Cube;
    case mozilla::dom::GPUTextureViewDimension::Cube_array:
      return WGPUTextureViewDimension_CubeArray;
    case mozilla::dom::GPUTextureViewDimension::_3d:
      return WGPUTextureViewDimension_3D;
  }
  return static_cast<WGPUTextureViewDimension>(0);
}

inline WGPUVertexFormat ToDawn(mozilla::dom::GPUVertexFormat aValue) {
  switch (aValue) {
    case mozilla::dom::GPUVertexFormat::Uint8:
      return WGPUVertexFormat_Uint8;
    case mozilla::dom::GPUVertexFormat::Uint8x2:
      return WGPUVertexFormat_Uint8x2;
    case mozilla::dom::GPUVertexFormat::Uint8x4:
      return WGPUVertexFormat_Uint8x4;
    case mozilla::dom::GPUVertexFormat::Sint8:
      return WGPUVertexFormat_Sint8;
    case mozilla::dom::GPUVertexFormat::Sint8x2:
      return WGPUVertexFormat_Sint8x2;
    case mozilla::dom::GPUVertexFormat::Sint8x4:
      return WGPUVertexFormat_Sint8x4;
    case mozilla::dom::GPUVertexFormat::Unorm8:
      return WGPUVertexFormat_Unorm8;
    case mozilla::dom::GPUVertexFormat::Unorm8x2:
      return WGPUVertexFormat_Unorm8x2;
    case mozilla::dom::GPUVertexFormat::Unorm8x4:
      return WGPUVertexFormat_Unorm8x4;
    case mozilla::dom::GPUVertexFormat::Snorm8:
      return WGPUVertexFormat_Snorm8;
    case mozilla::dom::GPUVertexFormat::Snorm8x2:
      return WGPUVertexFormat_Snorm8x2;
    case mozilla::dom::GPUVertexFormat::Snorm8x4:
      return WGPUVertexFormat_Snorm8x4;
    case mozilla::dom::GPUVertexFormat::Uint16:
      return WGPUVertexFormat_Uint16;
    case mozilla::dom::GPUVertexFormat::Uint16x2:
      return WGPUVertexFormat_Uint16x2;
    case mozilla::dom::GPUVertexFormat::Uint16x4:
      return WGPUVertexFormat_Uint16x4;
    case mozilla::dom::GPUVertexFormat::Sint16:
      return WGPUVertexFormat_Sint16;
    case mozilla::dom::GPUVertexFormat::Sint16x2:
      return WGPUVertexFormat_Sint16x2;
    case mozilla::dom::GPUVertexFormat::Sint16x4:
      return WGPUVertexFormat_Sint16x4;
    case mozilla::dom::GPUVertexFormat::Unorm16:
      return WGPUVertexFormat_Unorm16;
    case mozilla::dom::GPUVertexFormat::Unorm16x2:
      return WGPUVertexFormat_Unorm16x2;
    case mozilla::dom::GPUVertexFormat::Unorm16x4:
      return WGPUVertexFormat_Unorm16x4;
    case mozilla::dom::GPUVertexFormat::Snorm16:
      return WGPUVertexFormat_Snorm16;
    case mozilla::dom::GPUVertexFormat::Snorm16x2:
      return WGPUVertexFormat_Snorm16x2;
    case mozilla::dom::GPUVertexFormat::Snorm16x4:
      return WGPUVertexFormat_Snorm16x4;
    case mozilla::dom::GPUVertexFormat::Float16:
      return WGPUVertexFormat_Float16;
    case mozilla::dom::GPUVertexFormat::Float16x2:
      return WGPUVertexFormat_Float16x2;
    case mozilla::dom::GPUVertexFormat::Float16x4:
      return WGPUVertexFormat_Float16x4;
    case mozilla::dom::GPUVertexFormat::Float32:
      return WGPUVertexFormat_Float32;
    case mozilla::dom::GPUVertexFormat::Float32x2:
      return WGPUVertexFormat_Float32x2;
    case mozilla::dom::GPUVertexFormat::Float32x3:
      return WGPUVertexFormat_Float32x3;
    case mozilla::dom::GPUVertexFormat::Float32x4:
      return WGPUVertexFormat_Float32x4;
    case mozilla::dom::GPUVertexFormat::Uint32:
      return WGPUVertexFormat_Uint32;
    case mozilla::dom::GPUVertexFormat::Uint32x2:
      return WGPUVertexFormat_Uint32x2;
    case mozilla::dom::GPUVertexFormat::Uint32x3:
      return WGPUVertexFormat_Uint32x3;
    case mozilla::dom::GPUVertexFormat::Uint32x4:
      return WGPUVertexFormat_Uint32x4;
    case mozilla::dom::GPUVertexFormat::Sint32:
      return WGPUVertexFormat_Sint32;
    case mozilla::dom::GPUVertexFormat::Sint32x2:
      return WGPUVertexFormat_Sint32x2;
    case mozilla::dom::GPUVertexFormat::Sint32x3:
      return WGPUVertexFormat_Sint32x3;
    case mozilla::dom::GPUVertexFormat::Sint32x4:
      return WGPUVertexFormat_Sint32x4;
    case mozilla::dom::GPUVertexFormat::Unorm10_10_10_2:
      return WGPUVertexFormat_Unorm10_10_10_2;
    case mozilla::dom::GPUVertexFormat::Unorm8x4_bgra:
      return WGPUVertexFormat_Unorm8x4BGRA;
  }
  return static_cast<WGPUVertexFormat>(0);
}

inline WGPUVertexStepMode ToDawn(mozilla::dom::GPUVertexStepMode aValue) {
  switch (aValue) {
    case mozilla::dom::GPUVertexStepMode::Vertex:
      return WGPUVertexStepMode_Vertex;
    case mozilla::dom::GPUVertexStepMode::Instance:
      return WGPUVertexStepMode_Instance;
  }
  return static_cast<WGPUVertexStepMode>(0);
}

}

#endif
