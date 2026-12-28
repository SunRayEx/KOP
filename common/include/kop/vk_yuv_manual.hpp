// P010 手动双平面采样回退的共享能力探测（header-only，供 KOPAW 与 KOPMS 共用）。
//
// 背景：部分 Mesa 驱动（典型如 Intel ANV 的 P010 格式
// VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16）在
// VkDrmFormatModifierPropertiesEXT::drmFormatModifierTilingFeatures 中只暴露
// 0x1d001（SAMPLED_IMAGE | TRANSFER_* | SAMPLED_IMAGE_FILTER_LINEAR），不含
// MIDPOINT/COSITED_CHROMA_SAMPLES 与 YCBCR_CONVERSION_LINEAR_FILTER。
// 为这种格式创建带 VkSamplerYcbcrConversion 的 COLOR 视图违反规范（VUID-01650/
// 01651/01652 系列），但并非不能零拷贝：按 Vulkan 多平面表 1，P010 的
// PLANE_0 可用 VK_FORMAT_R10X6_UNORM_PACK16、PLANE_1 可用
// VK_FORMAT_R10X6G10X6_UNORM_2PACK16 建立“单平面视图”（multi-planar image +
// PLANE_n_BIT aspect + 对应单平面 format）。这两个视图格式不属于 Table 24 的
// YCbCr 格式，不需要 VkSamplerYcbcrConversionInfo，采样返回原始 UNORM
// （code10/1023），由片段着色器（quad_yuv_manual.frag）完成色度站点相位偏移、
// range 展开与 KDF YCbCr→R'G'B' 矩阵。
#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

namespace kop {
namespace vkmanual {

inline constexpr VkFormat kP010Format =
    VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
inline constexpr VkFormat kP010Plane0ViewFormat =
    VK_FORMAT_R10X6_UNORM_PACK16;
inline constexpr VkFormat kP010Plane1ViewFormat =
    VK_FORMAT_R10X6G10X6_UNORM_2PACK16;

// 查询指定格式在给定 DRM modifier 下的 tiling features 与 planeCount；
// 未找到匹配项返回 false。VkDrmFormatModifierPropertiesListEXT 与
// VK_EXT_image_drm_format_modifier 启用状态由调用端保证。
inline bool query_modifier_entry(VkPhysicalDevice physical, VkFormat format,
                                 uint64_t modifier, uint32_t expected_planes,
                                 VkFormatFeatureFlags* features_out,
                                 VkFormatFeatureFlags* optimal_out = nullptr) {
    VkDrmFormatModifierPropertiesListEXT list{};
    list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    VkFormatProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    props.pNext = &list;
    vkGetPhysicalDeviceFormatProperties2(physical, format, &props);
    std::vector<VkDrmFormatModifierPropertiesEXT> entries(
        list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = entries.data();
    vkGetPhysicalDeviceFormatProperties2(physical, format, &props);
    for (uint32_t i = 0; i < list.drmFormatModifierCount; ++i) {
        if (entries[i].drmFormatModifier == modifier &&
            entries[i].drmFormatModifierPlaneCount == expected_planes) {
            if (features_out) {
                *features_out = entries[i].drmFormatModifierTilingFeatures;
            }
            if (optimal_out) {
                *optimal_out = props.formatProperties.optimalTilingFeatures;
            }
            return true;
        }
    }
    return false;
}

// 色度站点相位对应的 UV 偏移（相对亮度采样 UV）。
// MIDPOINT：亮度 texel 中心 uv 直接对应色度样本间线性插值中点，偏移为 0；
// COSITED_EVEN：色度样本与偶数亮度 texel 中心重合，UV 偏移 0.5/帧宽（或帧高）。
inline float chroma_uv_offset(VkChromaLocation location, uint32_t extent) {
    if (extent == 0) return 0.0f;
    return location == VK_CHROMA_LOCATION_COSITED_EVEN
               ? 0.5f / static_cast<float>(extent)
               : 0.0f;
}

// 探测能否用 PLANE_0/PLANE_1 单平面视图零拷贝导入并采样 P010。
// 检查项：
//   1) P010 多平面格式在该 modifier 下 planeCount==2 且支持 SAMPLED_IMAGE；
//   2) 两个单平面视图格式在该 modifier 下 planeCount==1 且支持 SAMPLED_IMAGE；
//      UV 平面若支持 SAMPLED_IMAGE_FILTER_LINEAR 则 *uv_filter 返回 LINEAR，
//      否则 NEAREST（Y 平面固定用 NEAREST 采样器，避免亮度模糊）；
//   3) vkGetPhysicalDeviceImageFormatProperties2 以 MUTABLE_FORMAT +
//      VkImageFormatListCreateInfo(两个单平面格式) + 显式 DRM modifier +
//      DMA_BUF external info 预查询成功、可导入、尺寸不超过 maxExtent。
inline bool query_p010_manual_support(VkPhysicalDevice physical,
                                      uint64_t modifier, uint32_t width,
                                      uint32_t height, VkFilter* uv_filter,
                                      VkExtent2D* max_extent_out,
                                      std::string* error) {
    auto fail = [error](const char* msg) {
        if (error) *error = msg;
        return false;
    };
    VkFormatFeatureFlags p010_features = 0;
    if (!query_modifier_entry(physical, kP010Format, modifier, 2,
                              &p010_features) ||
        !(p010_features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        return fail("P010 modifier does not expose two-plane sampling");
    }
    VkFormatFeatureFlags y_features = 0, uv_features = 0;
    if (!query_modifier_entry(physical, kP010Plane0ViewFormat, modifier, 1,
                              &y_features) ||
        !(y_features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        return fail("P010 PLANE_0 view format cannot sample this modifier");
    }
    if (!query_modifier_entry(physical, kP010Plane1ViewFormat, modifier, 1,
                              &uv_features) ||
        !(uv_features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        return fail("P010 PLANE_1 view format cannot sample this modifier");
    }

    const VkFormat view_formats[2] = {kP010Plane0ViewFormat,
                                      kP010Plane1ViewFormat};
    VkImageFormatListCreateInfo format_list{};
    format_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    format_list.viewFormatCount = 2;
    format_list.pViewFormats = view_formats;
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_info{};
    modifier_info.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
    modifier_info.drmFormatModifier = modifier;
    modifier_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkPhysicalDeviceExternalImageFormatInfo external{};
    external.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    external.pNext = &modifier_info;

    VkPhysicalDeviceImageFormatInfo2 info{};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    // VUID-VkPhysicalDeviceImageFormatInfo2-tiling-02313
    info.pNext = &format_list;
    format_list.pNext = &external;
    info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    info.format = kP010Format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

    VkExternalImageFormatProperties imported{};
    imported.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 supported{};
    supported.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    supported.pNext = &imported;

    const VkResult status =
        vkGetPhysicalDeviceImageFormatProperties2(physical, &info, &supported);
    if (status != VK_SUCCESS ||
        !(imported.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
        (imported.externalMemoryProperties.compatibleHandleTypes &
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) == 0) {
        return fail("P010 manual two-plane image cannot import this DMA-BUF");
    }
    if (width > supported.imageFormatProperties.maxExtent.width ||
        height > supported.imageFormatProperties.maxExtent.height) {
        return fail("P010 manual dimensions exceed device format limits");
    }
    if (uv_filter) {
        *uv_filter =
            (uv_features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
                ? VK_FILTER_LINEAR
                : VK_FILTER_NEAREST;
    }
    if (max_extent_out) {
        max_extent_out->width = supported.imageFormatProperties.maxExtent.width;
        max_extent_out->height =
            supported.imageFormatProperties.maxExtent.height;
    }
    return true;
}

} // namespace vkmanual
} // namespace kop
