// KOPMS 输出显示配置：分辨率、缩放、色域和 HDR 能力的统一接口。
#pragma once

#include <cstdint>
#include <string>

#include "drm_edid.hpp"

namespace kopms {

enum class DisplayColorSpace : uint32_t {
    SRGB = 0,
    DCI_P3,
    WGC,
    REC709,
    REC2020,
    NTSC,
    DISPLAY_P3,
    ACES,
};

enum class HdrMode : uint32_t {
    Off = 0,
    Auto,
    HDR10,
    HLG,
};

struct DisplayConfig {
    uint32_t width = 1280;
    uint32_t height = 720;
    float scale = 1.0f;
    DisplayColorSpace color_space = DisplayColorSpace::SRGB;
    HdrMode hdr = HdrMode::Off;
    float sdr_white_nits = 203.0f;
    float peak_nits = 1000.0f;
};

const char* display_color_space_name(DisplayColorSpace value) noexcept;
const char* hdr_mode_name(HdrMode value) noexcept;
bool parse_display_color_space(const std::string& value, DisplayColorSpace* out);
bool parse_hdr_mode(const std::string& value, HdrMode* out);
bool validate_display_config(const DisplayConfig& config, std::string* error);

// 按 KMS connector 的 EDID HDR 能力解析请求的 HDR 模式。当前直出后端只有
// HDR10/PQ 编码路径，因此 Auto/HDR10/HLG 仅在 sink 声明 PQ 时落到 HDR10，
// 其余安全回退 Off。
HdrMode negotiate_hdr_output(HdrMode requested,
                             const EdidHdrCapabilities& capabilities) noexcept;

}  // namespace kopms
