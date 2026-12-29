#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "display_config.hpp"
#include "drm_edid.hpp"
#include "hdr_metadata.hpp"

namespace {

bool expect(bool condition, const char* message) {
    if (!condition) std::fprintf(stderr, "hdr metadata test: %s\n", message);
    return condition;
}

std::vector<uint8_t> make_edid(uint8_t eotf, uint8_t descriptors, bool include_hdr) {
    std::vector<uint8_t> edid(256, 0);
    const uint8_t header[8] = {0x00, 0xff, 0xff, 0xff,
                               0xff, 0xff, 0xff, 0x00};
    std::memcpy(edid.data(), header, sizeof(header));
    // Base block checksum.
    uint8_t sum = 0;
    for (size_t i = 0; i < 127; ++i) sum = static_cast<uint8_t>(sum + edid[i]);
    edid[127] = static_cast<uint8_t>(0u - sum);

    uint8_t* cta = edid.data() + 128;
    cta[0] = 0x02;
    cta[1] = 0x03;  // CTA revision 3
    cta[2] = 4;     // DTD offset, no data blocks by default
    if (include_hdr) {
        // Extended tag 0x06 (HDR Static Metadata) with 5 payload bytes:
        // header length 6 includes the extended tag itself.
        size_t offset = 4;
        cta[offset++] = static_cast<uint8_t>((7u << 5) | 6u);
        cta[offset++] = 0x06;
        cta[offset++] = eotf;
        cta[offset++] = descriptors;
        cta[offset++] = 0;
        cta[offset++] = 0;
        cta[offset++] = 0;
        cta[2] = static_cast<uint8_t>(offset);
    }
    sum = 0;
    for (size_t i = 0; i < 127; ++i) sum = static_cast<uint8_t>(sum + cta[i]);
    cta[127] = static_cast<uint8_t>(0u - sum);
    return edid;
}

bool test_edid_parser() {
    kopms::EdidHdrCapabilities caps;
    const auto hdr10 = make_edid(0x04, 0x01, true);
    if (!expect(kopms::parse_edid_hdr_capabilities(hdr10.data(), hdr10.size(), &caps),
                "valid HDR10 EDID rejected")) return false;
    if (!expect(caps.hdr10 && caps.static_metadata_type1 && !caps.hlg,
                "HDR10/static metadata flags not decoded")) return false;

    const auto hlg = make_edid(0x08, 0x00, true);
    if (!expect(kopms::parse_edid_hdr_capabilities(hlg.data(), hlg.size(), &caps),
                "valid HLG EDID rejected")) return false;
    if (!expect(caps.hlg && !caps.hdr10 && !caps.static_metadata_type1,
                "HLG flags not decoded")) return false;

    const auto sdr = make_edid(0, 0, false);
    if (!expect(kopms::parse_edid_hdr_capabilities(sdr.data(), sdr.size(), &caps),
                "valid SDR EDID rejected")) return false;
    if (!expect(!caps.any(), "SDR EDID advertised HDR")) return false;

    auto bad = hdr10;
    bad[130] ^= 1;  // corrupt CTA checksum
    if (!expect(kopms::parse_edid_hdr_capabilities(bad.data(), bad.size(), &caps),
                "EDID container validity should ignore a bad extension checksum")) {
        return false;
    }
    if (!expect(!caps.any(), "bad extension checksum still yielded HDR capability")) {
        return false;
    }
    bad = hdr10;
    bad[0] = 0x01;
    if (!expect(!kopms::parse_edid_hdr_capabilities(bad.data(), bad.size(), &caps),
                "invalid EDID header accepted")) return false;
    if (!expect(!kopms::parse_edid_hdr_capabilities(hdr10.data(), 127, &caps),
                "truncated EDID accepted")) return false;
    if (!expect(!kopms::parse_edid_hdr_capabilities(nullptr, 256, &caps),
                "null EDID accepted")) return false;
    if (!expect(!kopms::parse_edid_hdr_capabilities(hdr10.data(), hdr10.size(), nullptr),
                "null output pointer accepted")) return false;
    return true;
}

bool test_negotiation_and_metadata() {
    kopms::EdidHdrCapabilities hdr10;
    hdr10.hdr10 = true;
    if (!expect(kopms::negotiate_hdr_output(kopms::HdrMode::Off, hdr10) ==
                    kopms::HdrMode::Off,
                "Off must remain SDR with HDR sink")) return false;
    if (!expect(kopms::negotiate_hdr_output(kopms::HdrMode::Auto, hdr10) ==
                    kopms::HdrMode::HDR10,
                "Auto did not enable HDR10 on capable sink")) return false;
    if (!expect(kopms::negotiate_hdr_output(kopms::HdrMode::HDR10, {}) ==
                    kopms::HdrMode::Off,
                "HDR10 did not fall back on SDR sink")) return false;
    kopms::EdidHdrCapabilities hlg_only;
    hlg_only.hlg = true;
    if (!expect(kopms::negotiate_hdr_output(kopms::HdrMode::Auto, hlg_only) ==
                    kopms::HdrMode::Off,
                "HLG-only sink must not claim HDR10 PQ output")) return false;

    kopms::DisplayConfig display;
    display.peak_nits = 1000.0f;
    const kopms::OutputHdrMetadata def =
        kopms::build_output_hdr_metadata(nullptr, display);
    if (!expect(def.display_primaries_x[0] == 35400 &&
                    def.display_primaries_y[1] == 39850 &&
                    def.max_display_mastering_luminance == 1000 &&
                    def.min_display_mastering_luminance == 50 &&
                    def.max_cll == 1000 && def.max_fall == 1000,
                "default Rec.2020 HDR metadata is wrong")) return false;

    KopawColorMetadata content{};
    content.hdr.flags = KOPAW_HDR_FLAG_MASTERING_DISPLAY |
                        KOPAW_HDR_FLAG_CONTENT_LIGHT;
    content.hdr.display_primaries[0] = 70800;
    content.hdr.display_primaries[1] = 29200;
    content.hdr.display_primaries[2] = 17000;
    content.hdr.display_primaries[3] = 79700;
    content.hdr.display_primaries[4] = 13100;
    content.hdr.display_primaries[5] = 4600;
    content.hdr.white_point[0] = 31270;
    content.hdr.white_point[1] = 32900;
    content.hdr.max_luminance = 4000000;  // 4000 cd/m² in milli-nits
    content.hdr.min_luminance = 50;       // 0.05 cd/m² (ABI uses milli-cd/m²)
    content.hdr.max_cll = 2500;
    content.hdr.max_fall = 900;
    const kopms::OutputHdrMetadata out =
        kopms::build_output_hdr_metadata(&content, display);
    if (!expect(out.display_primaries_x[0] == 35400 &&
                    out.display_primaries_y[1] == 39850 &&
                    out.white_point_x == 15635 &&
                    out.max_display_mastering_luminance == 4000 &&
                    out.min_display_mastering_luminance == 500 &&
                    out.max_cll == 2500 && out.max_fall == 900,
                "content HDR metadata conversion is wrong")) return false;

    kopms::DisplayConfig invalid = display;
    invalid.peak_nits = 100.0f;
    std::string error;
    if (!expect(!kopms::validate_display_config(invalid, &error),
                "peak below SDR white was accepted")) return false;

    // 部分 MDCV：只有原色/白点、没有亮度时，亮度回退 display.peak_nits 而不是
    // 被 0 覆盖（而有效非零原色写入 InfoFrame）。
    KopawColorMetadata primaries_only{};
    primaries_only.hdr.flags = KOPAW_HDR_FLAG_MASTERING_DISPLAY;
    primaries_only.hdr.display_primaries[0] = 12800;  // R x=0.128（刻意非默认）
    primaries_only.hdr.display_primaries[1] = 6400;
    primaries_only.hdr.display_primaries[2] = 44000;
    primaries_only.hdr.display_primaries[3] = 52000;
    primaries_only.hdr.display_primaries[4] = 26000;
    primaries_only.hdr.display_primaries[5] = 12000;
    primaries_only.hdr.white_point[0] = 31270;
    primaries_only.hdr.white_point[1] = 32900;
    const kopms::OutputHdrMetadata po =
        kopms::build_output_hdr_metadata(&primaries_only, display);
    if (!expect(po.display_primaries_x[0] == 6400 &&
                    po.display_primaries_y[0] == 3200 &&
                    po.display_primaries_x[1] == 22000 &&
                    po.display_primaries_x[2] == 13000 &&
                    po.max_display_mastering_luminance == 1000,
                "primaries-only MDCV lost defaults or mis-mapped primaries")) {
        return false;
    }

    // 只有亮度的 MDCV（原色/白点为 0）：绝不能把 (0,0) 原色写进 InfoFrame。
    KopawColorMetadata lum_only{};
    lum_only.hdr.flags = KOPAW_HDR_FLAG_MASTERING_DISPLAY;
    lum_only.hdr.max_luminance = 2500000;  // 2500 cd/m²
    lum_only.hdr.min_luminance = 5;        // 0.005 cd/m² → 50 * 0.0001
    const kopms::OutputHdrMetadata lo =
        kopms::build_output_hdr_metadata(&lum_only, display);
    if (!expect(lo.display_primaries_x[0] == 35400 &&
                    lo.display_primaries_y[1] == 39850 &&
                    lo.white_point_x == 15635 &&
                    lo.max_display_mastering_luminance == 2500 &&
                    lo.min_display_mastering_luminance == 50 &&
                    lo.max_cll == 2500 && lo.max_fall == 2500,
                "luminance-only MDCV clobbered primaries or bad luminance units")) {
        return false;
    }

    // 只有 CLL 的内容：mastering 原色/亮度保持默认，CLL/FALL 使用内容声明。
    KopawColorMetadata cll_only{};
    cll_only.hdr.flags = KOPAW_HDR_FLAG_CONTENT_LIGHT;
    cll_only.hdr.max_cll = 1200;
    cll_only.hdr.max_fall = 400;
    const kopms::OutputHdrMetadata co =
        kopms::build_output_hdr_metadata(&cll_only, display);
    if (!expect(co.display_primaries_x[0] == 35400 &&
                    co.display_primaries_y[1] == 39850 &&
                    co.max_display_mastering_luminance == 1000 &&
                    co.min_display_mastering_luminance == 50 &&
                    co.max_cll == 1200 && co.max_fall == 400,
                "CLL-only content did not preserve default mastering metadata")) {
        return false;
    }

    // min_luminance 溢出 u16 时必须截断到 65535（min_luminance 单位 0.0001 cd/m²）。
    KopawColorMetadata hi_min = lum_only;
    hi_min.hdr.min_luminance = 10000;  // 10 cd/m² → 100000 → clamp 65535
    if (!expect(kopms::build_output_hdr_metadata(&hi_min, display)
                        .min_display_mastering_luminance == 65535,
                "min mastering luminance did not saturate to uint16 max")) {
        return false;
    }
    return true;
}

bool test_wire_blob_layout() {
    // 故意使用互不对称的 R/G/B/WP 坐标，使任何 G,B,R 或列/行错位都会失败。
    kopms::OutputHdrMetadata meta{};
    meta.display_primaries_x[0] = 35400;  // R.x = 0.708
    meta.display_primaries_y[0] = 14700;  // R.y = 0.294
    meta.display_primaries_x[1] = 8500;   // G.x = 0.170
    meta.display_primaries_y[1] = 39800;  // G.y = 0.796
    meta.display_primaries_x[2] = 6550;   // B.x = 0.131
    meta.display_primaries_y[2] = 2350;   // B.y = 0.047
    meta.white_point_x = 15635;
    meta.white_point_y = 16450;
    meta.max_display_mastering_luminance = 4000;
    meta.min_display_mastering_luminance = 5;
    meta.max_cll = 2800;
    meta.max_fall = 900;

    const kopms::HdrOutputMetadataBlob blob =
        kopms::build_hdr_output_metadata_blob(meta);
    if (!expect(sizeof(blob) == 32, "wire blob size != 32")) return false;
    const auto* raw = reinterpret_cast<const uint8_t*>(&blob);
    const uint16_t expected_u16[12] = {
        35400, 14700,        // [6..9]   R.x, R.y
        8500,  39800,        // [10..13] G.x, G.y
        6550,  2350,         // [14..17] B.x, B.y
        15635, 16450,        // [18..21] WP.x, WP.y
        4000,  5,            // [22..25] max_disp_lum, min_disp_lum
        2800,  900,          // [26..29] max_cll, max_fall
    };
    if (!expect(raw[0] == 0 && raw[1] == 0 && raw[2] == 0 && raw[3] == 0,
                "metadata_type must be 0 (HDMI_STATIC_METADATA_TYPE1)")) {
        return false;
    }
    if (!expect(raw[4] == 2 && raw[5] == 0,
                "eotf must be 2 (ST2084) and descriptor id 0")) {
        return false;
    }
    for (size_t i = 0; i < 12; ++i) {
        uint16_t got = 0;
        std::memcpy(&got, raw + 6 + i * 2, sizeof(got));
        if (!expect(got == expected_u16[i],
                    "hdr_output_metadata 16-bit field mismatch at wire offset")) {
            std::fprintf(stderr, "  index=%zu offset=%zu got=%u want=%u\n", i,
                         6 + i * 2, got, expected_u16[i]);
            return false;
        }
    }
    if (!expect(raw[30] == 0 && raw[31] == 0,
                "hdr_output_metadata trailing padding must be zero")) {
        return false;
    }
    return true;
}

bool test_merge_frame_hdr_metadata() {
    KopawColorMetadata accumulated{};
    KopawColorMetadata video{};
    video.hdr.flags = KOPAW_HDR_FLAG_MASTERING_DISPLAY |
                      KOPAW_HDR_FLAG_CONTENT_LIGHT;
    video.hdr.display_primaries[0] = 70800;
    video.hdr.display_primaries[1] = 29200;
    video.hdr.display_primaries[2] = 17000;
    video.hdr.display_primaries[3] = 79700;
    video.hdr.display_primaries[4] = 13100;
    video.hdr.display_primaries[5] = 4600;
    video.hdr.white_point[0] = 31270;
    video.hdr.white_point[1] = 32900;
    video.hdr.max_luminance = 4000000;
    video.hdr.min_luminance = 5;
    video.hdr.max_cll = 2500;
    video.hdr.max_fall = 900;
    if (!expect(kopms::merge_frame_hdr_metadata(video, &accumulated),
                "video HDR metadata was not merged")) {
        return false;
    }

    // SDR overlay：即使带了脏的非零 primaries / luminance，只要 flags 未声明，
    // 就必须完全忽略且返回 false。
    KopawColorMetadata sdr_overlay{};
    sdr_overlay.hdr.flags = 0;
    sdr_overlay.hdr.display_primaries[0] = 12345;
    sdr_overlay.hdr.white_point[0] = 54321;
    sdr_overlay.hdr.max_luminance = 1234567;
    sdr_overlay.hdr.max_cll = 77;
    if (!expect(!kopms::merge_frame_hdr_metadata(sdr_overlay, &accumulated),
                "SDR overlay claimed HDR metadata")) {
        return false;
    }
    if (!expect(accumulated.hdr.display_primaries[0] == 70800 &&
                    accumulated.hdr.max_luminance == 4000000 &&
                    accumulated.hdr.max_cll == 2500,
                "SDR overlay clobbered video mastering metadata")) {
        return false;
    }

    // 只更新 CLL 的帧不应改动 mastering 原色/亮度，也不应把
    // MASTERING_DISPLAY 清掉。
    KopawColorMetadata cll_only{};
    cll_only.hdr.flags = KOPAW_HDR_FLAG_CONTENT_LIGHT;
    cll_only.hdr.max_cll = 1200;
    cll_only.hdr.max_fall = 400;
    if (!expect(kopms::merge_frame_hdr_metadata(cll_only, &accumulated),
                "CLL-only update was ignored")) {
        return false;
    }
    if (!expect((accumulated.hdr.flags &
                 (KOPAW_HDR_FLAG_MASTERING_DISPLAY |
                  KOPAW_HDR_FLAG_CONTENT_LIGHT)) ==
                    (KOPAW_HDR_FLAG_MASTERING_DISPLAY |
                     KOPAW_HDR_FLAG_CONTENT_LIGHT) &&
                    accumulated.hdr.max_cll == 1200 &&
                    accumulated.hdr.max_fall == 400 &&
                    accumulated.hdr.display_primaries[0] == 70800 &&
                    accumulated.hdr.max_luminance == 4000000,
                "CLL-only merge modified mastering block")) {
        return false;
    }

    // 只有亮度块的部分 MDCV：更新亮度但保留已累积的原色。
    KopawColorMetadata lum_only{};
    lum_only.hdr.flags = KOPAW_HDR_FLAG_MASTERING_DISPLAY;
    lum_only.hdr.max_luminance = 6000000;
    lum_only.hdr.min_luminance = 2;
    if (!expect(kopms::merge_frame_hdr_metadata(lum_only, &accumulated) &&
                    accumulated.hdr.max_luminance == 6000000 &&
                    accumulated.hdr.min_luminance == 2 &&
                    accumulated.hdr.display_primaries[0] == 70800,
                "luminance-only MDCV clobbered primaries")) {
        return false;
    }

    // MaxCLL=0（如 x265 默认占位 CLL SEI）不应覆盖已累积的 CLL。
    KopawColorMetadata zero_cll{};
    zero_cll.hdr.flags = KOPAW_HDR_FLAG_CONTENT_LIGHT;
    zero_cll.hdr.max_cll = 0;
    zero_cll.hdr.max_fall = 0;
    if (!expect(!kopms::merge_frame_hdr_metadata(zero_cll, &accumulated) &&
                    accumulated.hdr.max_cll == 1200 &&
                    accumulated.hdr.max_fall == 400,
                "zero MaxCLL placeholder clobbered valid CLL metadata")) {
        return false;
    }

    kopms::DisplayConfig display{};
    display.peak_nits = 800.0f;
    const kopms::OutputHdrMetadata out =
        kopms::build_output_hdr_metadata(&accumulated, display);
    if (!expect(out.display_primaries_x[0] == 35400 &&
                    out.max_display_mastering_luminance == 6000 &&
                    out.min_display_mastering_luminance == 20 &&
                    out.max_cll == 1200 && out.max_fall == 400,
                "accumulated metadata did not convert to expected DRM units")) {
        return false;
    }
    if (!expect(!kopms::merge_frame_hdr_metadata(video, nullptr),
                "null accumulator accepted")) {
        return false;
    }
    return true;
}

bool test_colorspace_enum_lookup() {
    // 与 i915 eDP/DP 实际枚举表一致：枚举下标（0..10）与 UAPI value 不连续，
    // BT2020_RGB 在下标 8、值 9，BT709_RGB 在下标 1、值 1，Default 值 0。
    const std::vector<std::pair<std::string, uint64_t>> table = {
        {"Default", 0},     {"BT709_YCC", 2},   {"BT2020_YCC", 10},
        {"BT709_RGB", 1},   {"BT2020_RGB", 9},  {"XVYCC_709", 5},
        {"sRGB", 7},        {"SMPTE_170M_YCC", 3}, {"SMPTE_240M_YCC", 4},
    };
    if (!expect(kopms::colorspace_enum_value_from_list(table, "BT2020_RGB", 0) == 9,
                "BT2020_RGB must resolve to enum value 9, not list index")) {
        return false;
    }
    if (!expect(kopms::colorspace_enum_value_from_list(table, "Default", 99) == 0,
                "Default must resolve to enum value 0")) {
        return false;
    }
    if (!expect(kopms::colorspace_enum_value_from_list(table, "Missing", 42) == 42,
                "missing Colorspace name must return fallback")) {
        return false;
    }
    return true;
}

}  // namespace

int main() {
    return test_edid_parser() && test_negotiation_and_metadata() &&
                   test_wire_blob_layout() && test_merge_frame_hdr_metadata() &&
                   test_colorspace_enum_lookup()
               ? 0
               : 1;
}
