#include <cstdio>
#include <cstring>
#include <string>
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
    return true;
}

}  // namespace

int main() { return test_edid_parser() && test_negotiation_and_metadata() ? 0 : 1; }
