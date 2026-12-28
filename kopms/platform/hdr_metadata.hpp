// HDR10 内容 side data → DRM/KMS hdr_output_metadata 的纯数据转换。
#pragma once

#include <cstdint>

#include "display_config.hpp"
#include "kopaw_abi.h"

namespace kopms {

// 与 <drm/drm_mode.h> 的 hdr_metadata_infoframe 数值布局对齐，但保持
// libdrm 可选构建时也可测试。颜色坐标为 0.00002 单位，亮度单位分别为
// 1 cd/m²（mastering max / CLL / FALL）和 0.0001 cd/m²（mastering min）。
struct OutputHdrMetadata {
    uint16_t display_primaries_x[3] = {};
    uint16_t display_primaries_y[3] = {};
    uint16_t white_point_x = 0;
    uint16_t white_point_y = 0;
    uint16_t max_display_mastering_luminance = 0;
    uint16_t min_display_mastering_luminance = 0;
    uint16_t max_cll = 0;
    uint16_t max_fall = 0;
};

// content 可为空或缺少 HDR mastering side data：此时使用 Rec.2020 / D65 与
// display.peak_nits 作为安全的 HDR10 输出元数据。
OutputHdrMetadata build_output_hdr_metadata(const KopawColorMetadata* content,
                                            const DisplayConfig& display);

}  // namespace kopms
