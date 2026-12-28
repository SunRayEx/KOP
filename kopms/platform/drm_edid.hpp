// EDID / CTA-861 HDR 静态能力解析（只依赖字节数组，便于离线测试）。
#pragma once

#include <cstddef>
#include <cstdint>

namespace kopms {

struct EdidHdrCapabilities {
    bool hdr10 = false;  // SMPTE ST 2084 (PQ) EOTF
    bool hlg = false;    // BT.2100 HLG EOTF
    bool static_metadata_type1 = false;

    bool any() const noexcept { return hdr10 || hlg; }
};

// 校验 EDID base block 头部并扫描 CTA-861 扩展中的 HDR Static Metadata
// Data Block（extended tag 0x06）。返回 false 表示输入不是有效 EDID；
// 没有 HDR block 是有效 EDID，只是能力全部为 false。
bool parse_edid_hdr_capabilities(const uint8_t* edid, size_t size,
                                 EdidHdrCapabilities* out);

}  // namespace kopms
