// HDR10 内容 side data → DRM/KMS hdr_output_metadata 的纯数据转换。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "display_config.hpp"
#include "kopaw_abi.h"

namespace kopms {

// 与 <drm/drm_mode.h> 的 hdr_metadata_infoframe 数值布局对齐（不含外层
// metadata_type 和尾部对齐填充），libdrm 可选构建时也可测试。
// display_primaries 顺序为 DRM / CTA-861 HDR InfoFrame 的 R, G, B（与 VA-API
// VAHdrMetaDataHDR10 / HEVC MDCV SEI 的 G, B, R 不同，切勿混用）。
// 颜色坐标单位为 0.00002，亮度单位分别为 1 cd/m²（mastering max / CLL /
// FALL）和 0.0001 cd/m²（mastering min）。
struct OutputHdrMetadata {
    uint16_t display_primaries_x[3] = {};  // [0]=R, [1]=G, [2]=B
    uint16_t display_primaries_y[3] = {};
    uint16_t white_point_x = 0;
    uint16_t white_point_y = 0;
    uint16_t max_display_mastering_luminance = 0;
    uint16_t min_display_mastering_luminance = 0;
    uint16_t max_cll = 0;
    uint16_t max_fall = 0;
};

// 与 <drm/drm_mode.h> struct hdr_output_metadata 字节布局完全一致的 32 字节
// blob。内核 drm_property_replace_blob_from_id 对 HDR_OUTPUT_METADATA 传入
// 期望长度 sizeof(hdr_output_metadata) == 32（4 字节 metadata_type + 26 字节
// hdmi_metadata_type1 + 2 字节结构体对齐填充），长度不等于 32 会被 -EINVAL 拒收。
struct HdrOutputMetadataBlob {
    uint32_t metadata_type = 0;           // HDMI_STATIC_METADATA_TYPE1 = 0
    uint8_t eotf = 2;                     // HDMI_EOTF_SMPTE_ST2084 = 2
    uint8_t infoframe_metadata_type = 0;  // Static_Metadata_Descriptor_ID = 0
    uint16_t display_primaries[3][2] = {};
    uint16_t white_point[2] = {};
    uint16_t max_display_mastering_luminance = 0;
    uint16_t min_display_mastering_luminance = 0;
    uint16_t max_cll = 0;
    uint16_t max_fall = 0;
};
static_assert(sizeof(HdrOutputMetadataBlob) == 32,
              "HDR_OUTPUT_METADATA blob must be 32 bytes");
static_assert(offsetof(HdrOutputMetadataBlob, eotf) == 4, "eotf offset");
static_assert(offsetof(HdrOutputMetadataBlob, display_primaries) == 6,
              "display_primaries offset");
static_assert(offsetof(HdrOutputMetadataBlob, white_point) == 18,
              "white_point offset");
static_assert(offsetof(HdrOutputMetadataBlob, max_cll) == 26, "max_cll offset");
static_assert(offsetof(HdrOutputMetadataBlob, max_fall) == 28,
              "max_fall offset");

HdrOutputMetadataBlob build_hdr_output_metadata_blob(
    const OutputHdrMetadata& meta);

// content 可为空或缺少 HDR mastering side data：此时使用 Rec.2020 / D65 与
// display.peak_nits 作为安全的 HDR10 输出元数据。
OutputHdrMetadata build_output_hdr_metadata(const KopawColorMetadata* content,
                                            const DisplayConfig& display);

// 把单帧携带的 HDR 静态元数据按字段块合并进 accumulated：
// - 只有帧确实声明了 MDCV（且白点/亮度非零）或 CLL 时才更新对应字段，避免
//   部分 MDCV（只有原色或只有亮度）把另一组有效值清零；
// - 不带 HDR 静态元数据的 SDR 帧（例如 OSD / 普通窗口）返回 false 且不修改
//   accumulated，避免后绘制的 SDR 层覆盖视频的 mastering 元数据。
bool merge_frame_hdr_metadata(const KopawColorMetadata& frame_color,
                              KopawColorMetadata* accumulated);

// 在 DRM 枚举属性的 (枚举名, 枚举值) 列表中按名称取值；找不到时返回 fallback。
// Colorspace 属性的 enum 下标与 UAPI 值并不总相等（如 BT2020_RGB 在 i915 的
// 下标是 8、值为 9），必须取 value 而不是下标。
uint64_t colorspace_enum_value_from_list(
    const std::vector<std::pair<std::string, uint64_t>>& values,
    const char* name, uint64_t fallback);

}  // namespace kopms
