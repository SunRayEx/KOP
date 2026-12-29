// HDR10 归一化元数据 → VkHdrMetadataEXT 的共享转换。
// 仅由启用 Vulkan 的消费端包含；与具体交换链/设备管理解耦，便于纯单元测试。
#pragma once

#include <vulkan/vulkan.h>

#include "kop/hdr_metadata.hpp"

namespace kop {

inline VkHdrMetadataEXT to_vk_hdr_metadata(const Hdr10Metadata& meta) {
    VkHdrMetadataEXT out{};
    out.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
    out.displayPrimaryRed = {static_cast<float>(meta.primary_r[0]),
                             static_cast<float>(meta.primary_r[1])};
    out.displayPrimaryGreen = {static_cast<float>(meta.primary_g[0]),
                               static_cast<float>(meta.primary_g[1])};
    out.displayPrimaryBlue = {static_cast<float>(meta.primary_b[0]),
                              static_cast<float>(meta.primary_b[1])};
    out.whitePoint = {static_cast<float>(meta.white_point[0]),
                      static_cast<float>(meta.white_point[1])};
    out.maxLuminance = static_cast<float>(meta.max_luminance);
    out.minLuminance = static_cast<float>(meta.min_luminance);
    out.maxContentLightLevel = static_cast<float>(meta.max_cll);
    out.maxFrameAverageLightLevel = static_cast<float>(meta.max_fall);
    return out;
}

}  // namespace kop
