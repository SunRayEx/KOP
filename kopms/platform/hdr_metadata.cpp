#include "hdr_metadata.hpp"

#include <algorithm>
#include <cmath>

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

OutputHdrMetadata build_output_hdr_metadata(const KopawColorMetadata* content,
                                            const DisplayConfig& display) {
    OutputHdrMetadata out{};
    // Rec.2020 primaries / D65 as HDR10 defaults (0.00002 units).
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
        for (size_t i = 0; i < 3; ++i) {
            out.display_primaries_x[i] = coordinate_0_00002(
                content->hdr.display_primaries[i * 2]);
            out.display_primaries_y[i] = coordinate_0_00002(
                content->hdr.display_primaries[i * 2 + 1]);
        }
        out.white_point_x = coordinate_0_00002(content->hdr.white_point[0]);
        out.white_point_y = coordinate_0_00002(content->hdr.white_point[1]);
        if (content->hdr.max_luminance > 0) {
            out.max_display_mastering_luminance =
                clamp_u16(content->hdr.max_luminance / 1000.0);
        }
        out.min_display_mastering_luminance =
            clamp_u16(static_cast<double>(content->hdr.min_luminance) * 10.0);
    }
    if (content && (content->hdr.flags & KOPAW_HDR_FLAG_CONTENT_LIGHT)) {
        out.max_cll = clamp_u16(content->hdr.max_cll);
        out.max_fall = clamp_u16(content->hdr.max_fall);
    }
    return out;
}

}  // namespace kopms
