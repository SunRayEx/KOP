#include "hdr_metadata.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace kopms {
namespace {

uint16_t clamp_u16(double value) {
    if (!(value > 0.0) || !std::isfinite(value)) return 0;
    return static_cast<uint16_t>(std::min(65535.0, std::round(value)));
}

uint16_t coordinate_0_00002(uint32_t value_0_00001) {
    return clamp_u16(static_cast<double>(value_0_00001) / 2.0);
}

}  // namespace

HdrOutputMetadataBlob build_hdr_output_metadata_blob(
    const OutputHdrMetadata& meta) {
    HdrOutputMetadataBlob blob{};
    blob.metadata_type = 0;  // HDMI_STATIC_METADATA_TYPE1
    blob.eotf = 2;           // HDMI_EOTF_SMPTE_ST2084 (PQ)
    blob.infoframe_metadata_type = 0;  // Static_Metadata_Descriptor_ID
    for (size_t i = 0; i < 3; ++i) {
        blob.display_primaries[i][0] = meta.display_primaries_x[i];
        blob.display_primaries[i][1] = meta.display_primaries_y[i];
    }
    blob.white_point[0] = meta.white_point_x;
    blob.white_point[1] = meta.white_point_y;
    blob.max_display_mastering_luminance =
        meta.max_display_mastering_luminance;
    blob.min_display_mastering_luminance =
        meta.min_display_mastering_luminance;
    blob.max_cll = meta.max_cll;
    blob.max_fall = meta.max_fall;
    return blob;
}

OutputHdrMetadata build_output_hdr_metadata(const KopawColorMetadata* content,
                                            const DisplayConfig& display) {
    OutputHdrMetadata out{};
    // Rec.2020 primaries / D65 as HDR10 defaults (0.00002 units), R, G, B order.
    out.display_primaries_x[0] = 35400;  // R 0.708
    out.display_primaries_y[0] = 14600;  // R 0.292
    out.display_primaries_x[1] = 8500;   // G 0.170
    out.display_primaries_y[1] = 39850;  // G 0.797
    out.display_primaries_x[2] = 6550;   // B 0.131
    out.display_primaries_y[2] = 2300;   // B 0.046
    out.white_point_x = 15635;           // D65 0.3127
    out.white_point_y = 16450;           // D65 0.3290
    out.max_display_mastering_luminance =
        clamp_u16(static_cast<double>(display.peak_nits));
    out.min_display_mastering_luminance = 50;  // 0.005 cd/m²
    out.max_cll = out.max_display_mastering_luminance;
    out.max_fall = out.max_display_mastering_luminance;

    if (content && (content->hdr.flags & KOPAW_HDR_FLAG_MASTERING_DISPLAY)) {
        // 部分 MDCV SEI 可能只有亮度没有原色（原色与白点为 0），只对非零白点
        // 的完整原色组做覆盖，避免把 (0,0) 写进 HDMI/DP HDR InfoFrame。
        if (content->hdr.white_point[0] > 0) {
            for (size_t i = 0; i < 3; ++i) {
                out.display_primaries_x[i] = coordinate_0_00002(
                    content->hdr.display_primaries[i * 2]);
                out.display_primaries_y[i] = coordinate_0_00002(
                    content->hdr.display_primaries[i * 2 + 1]);
            }
            out.white_point_x = coordinate_0_00002(content->hdr.white_point[0]);
            out.white_point_y = coordinate_0_00002(content->hdr.white_point[1]);
        }
        if (content->hdr.max_luminance > 0) {
            out.max_display_mastering_luminance =
                clamp_u16(content->hdr.max_luminance / 1000.0);
        }
        if (content->hdr.min_luminance > 0) {
            out.min_display_mastering_luminance =
                clamp_u16(static_cast<double>(content->hdr.min_luminance) * 10.0);
        }
    }
    if (content && (content->hdr.flags & KOPAW_HDR_FLAG_CONTENT_LIGHT) &&
        content->hdr.max_cll > 0) {
        out.max_cll = clamp_u16(content->hdr.max_cll);
        out.max_fall = clamp_u16(content->hdr.max_fall);
    }
    return out;
}

bool merge_frame_hdr_metadata(const KopawColorMetadata& frame_color,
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

uint64_t colorspace_enum_value_from_list(
    const std::vector<std::pair<std::string, uint64_t>>& values,
    const char* name, uint64_t fallback) {
    if (!name) return fallback;
    for (const auto& entry : values) {
        if (entry.first == name) return entry.second;
    }
    return fallback;
}

}  // namespace kopms
