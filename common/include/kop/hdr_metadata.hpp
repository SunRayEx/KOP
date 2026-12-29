// HDR10 静态元数据（mastering display + content light）的共享纯数据逻辑。
// KOPAW 窗口渲染后端、KOPMS 窗口合成场景与 DRM 直出都从同一份
// KopawColorMetadata 推导默认值与逐帧合并结果，避免各输出路径在
// Rec.2020/D65 默认、单位换算和字段块合并规则上发生漂移。
#pragma once

#include <algorithm>
#include <cmath>
#include <iterator>

#include "kopaw_abi.h"

namespace kop {

// HDR10 输出的默认峰值亮度与 mastering min luminance（cd/m²）。
inline constexpr double kDefaultHdrPeakNits = 1000.0;
inline constexpr double kDefaultHdrMinLuminanceNits = 0.005;

// 归一化后的 HDR10 静态元数据：色度坐标为 CIE 1931 xy，亮度单位为 cd/m²。
// 原色顺序为 R、G、B（与 DRM HDR_OUTPUT_METADATA、VkHdrMetadataEXT 一致；
// 注意不是 HEVC MDCV SEI / VAAPI 的 G、B、R）。
struct Hdr10Metadata {
    double primary_r[2] = {0.708, 0.292};  // Rec.2020
    double primary_g[2] = {0.170, 0.797};
    double primary_b[2] = {0.131, 0.046};
    double white_point[2] = {0.3127, 0.3290};  // D65
    double max_luminance = kDefaultHdrPeakNits;
    double min_luminance = kDefaultHdrMinLuminanceNits;
    double max_cll = kDefaultHdrPeakNits;
    double max_fall = kDefaultHdrPeakNits;
};

// 把单帧携带的 HDR 静态元数据按字段块合并进 accumulated：
// - 只有帧确实声明了 MDCV（且白点/亮度非零）或 CLL 时才更新对应字段，避免
//   部分 MDCV（只有原色或只有亮度）把另一组有效值清零；
// - 不带 HDR 静态元数据的 SDR 帧（例如 OSD / 普通窗口）返回 false 且不修改
//   accumulated，避免后绘制的 SDR 层覆盖视频的 mastering 元数据。
inline bool merge_frame_hdr_metadata(const KopawColorMetadata& frame_color,
                                     KopawColorMetadata* accumulated) {
    if (!accumulated) return false;
    bool merged = false;
    const uint32_t flags = frame_color.hdr.flags;
    if (flags & KOPAW_HDR_FLAG_MASTERING_DISPLAY) {
        if (frame_color.hdr.white_point[0] > 0) {
            std::copy(std::begin(frame_color.hdr.display_primaries),
                      std::end(frame_color.hdr.display_primaries),
                      std::begin(accumulated->hdr.display_primaries));
            accumulated->hdr.white_point[0] = frame_color.hdr.white_point[0];
            accumulated->hdr.white_point[1] = frame_color.hdr.white_point[1];
        }
        if (frame_color.hdr.max_luminance > 0) {
            accumulated->hdr.max_luminance = frame_color.hdr.max_luminance;
            accumulated->hdr.min_luminance = frame_color.hdr.min_luminance;
        }
        accumulated->hdr.flags |= KOPAW_HDR_FLAG_MASTERING_DISPLAY;
        merged = true;
    }
    if ((flags & KOPAW_HDR_FLAG_CONTENT_LIGHT) && frame_color.hdr.max_cll > 0) {
        accumulated->hdr.max_cll = frame_color.hdr.max_cll;
        accumulated->hdr.max_fall = frame_color.hdr.max_fall;
        accumulated->hdr.flags |= KOPAW_HDR_FLAG_CONTENT_LIGHT;
        merged = true;
    }
    return merged;
}

// 由内容元数据构建 HDR10 静态元数据：缺失的字段块回退到
// Rec.2020/D65、peak_nits、0.005 cd/m²；未声明或为 0 的 MaxCLL/MaxFALL
// 回退到 mastering max。ABI 单位：原色/白点为 0.00001，max_luminance /
// min_luminance 为 milli-cd/m²，max_cll / max_fall 为 cd/m²。
inline Hdr10Metadata build_hdr10_metadata(const KopawColorMetadata* content,
                                          double peak_nits) {
    Hdr10Metadata out;
    const double peak =
        (std::isfinite(peak_nits) && peak_nits > 0.0)
            ? peak_nits
            : kDefaultHdrPeakNits;
    out.max_luminance = peak;
    out.min_luminance = kDefaultHdrMinLuminanceNits;
    out.max_cll = peak;
    out.max_fall = peak;

    if (content && (content->hdr.flags & KOPAW_HDR_FLAG_MASTERING_DISPLAY)) {
        // 部分 MDCV SEI 可能只有亮度没有原色（原色与白点为 0），只对非零白点
        // 的完整原色组做覆盖，避免把 (0,0) 写进 HDMI/DP HDR InfoFrame。
        if (content->hdr.white_point[0] > 0) {
            out.primary_r[0] = content->hdr.display_primaries[0] / 100000.0;
            out.primary_r[1] = content->hdr.display_primaries[1] / 100000.0;
            out.primary_g[0] = content->hdr.display_primaries[2] / 100000.0;
            out.primary_g[1] = content->hdr.display_primaries[3] / 100000.0;
            out.primary_b[0] = content->hdr.display_primaries[4] / 100000.0;
            out.primary_b[1] = content->hdr.display_primaries[5] / 100000.0;
            out.white_point[0] = content->hdr.white_point[0] / 100000.0;
            out.white_point[1] = content->hdr.white_point[1] / 100000.0;
        }
        if (content->hdr.max_luminance > 0) {
            out.max_luminance = content->hdr.max_luminance / 1000.0;
            if (content->hdr.min_luminance > 0)
                out.min_luminance = content->hdr.min_luminance / 1000.0;
        }
    }
    if (content && (content->hdr.flags & KOPAW_HDR_FLAG_CONTENT_LIGHT) &&
        content->hdr.max_cll > 0) {
        out.max_cll = static_cast<double>(content->hdr.max_cll);
        out.max_fall = static_cast<double>(content->hdr.max_fall);
    } else {
        out.max_cll = out.max_luminance;
        out.max_fall = out.max_luminance;
    }
    return out;
}

}  // namespace kop
