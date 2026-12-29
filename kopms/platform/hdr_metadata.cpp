#include "hdr_metadata.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "kop/hdr_metadata.hpp"

namespace kopms {
namespace {

uint16_t clamp_u16(double value) {
    if (!(value > 0.0) || !std::isfinite(value)) return 0;
    return static_cast<uint16_t>(std::min(65535.0, std::round(value)));
}

// CIE xy（0..1）→ HDMI/DRM 的 0.00002 单位。
uint16_t coordinate_0_00002(double value) {
    return clamp_u16(value * 50000.0);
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
    const kop::Hdr10Metadata meta =
        kop::build_hdr10_metadata(content, display.peak_nits);
    OutputHdrMetadata out{};
    // DRM/CTA-861 HDR InfoFrame 顺序 R, G, B（0.00002 单位）。
    out.display_primaries_x[0] = coordinate_0_00002(meta.primary_r[0]);
    out.display_primaries_y[0] = coordinate_0_00002(meta.primary_r[1]);
    out.display_primaries_x[1] = coordinate_0_00002(meta.primary_g[0]);
    out.display_primaries_y[1] = coordinate_0_00002(meta.primary_g[1]);
    out.display_primaries_x[2] = coordinate_0_00002(meta.primary_b[0]);
    out.display_primaries_y[2] = coordinate_0_00002(meta.primary_b[1]);
    out.white_point_x = coordinate_0_00002(meta.white_point[0]);
    out.white_point_y = coordinate_0_00002(meta.white_point[1]);
    out.max_display_mastering_luminance = clamp_u16(meta.max_luminance);
    // mastering min 单位 0.0001 cd/m²，CLL/FALL 单位 1 cd/m²。
    out.min_display_mastering_luminance =
        clamp_u16(meta.min_luminance * 10000.0);
    out.max_cll = clamp_u16(meta.max_cll);
    out.max_fall = clamp_u16(meta.max_fall);
    return out;
}

bool merge_frame_hdr_metadata(const KopawColorMetadata& frame_color,
                              KopawColorMetadata* accumulated) {
    return kop::merge_frame_hdr_metadata(frame_color, accumulated);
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
