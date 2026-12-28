#version 450
// 手动双平面 YUV 采样 + YUV→RGB（不依赖 VkSamplerYcbcrConversion 的回退路径）。
// 背景：Intel ANV 的 P010 格式（VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16）
// 只暴露 0x1d001 tiling features，缺少 MIDPOINT/COSITED_CHROMA_SAMPLES 与
// SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER，为它创建 YCbCr 转换视图违反
// VUID-VkImageViewCreateInfo-format-06415 系列规则；但把 PLANE_0 / PLANE_1
// 各自选成单平面视图（MUTABLE_FORMAT + VkImageFormatListCreateInfo）采样完全合法。
//
// 输入视图格式：
//   binding 0（PLANE_0）：R10X6_UNORM_PACK16（P010）或 R8_UNORM（NV12）
//   binding 1（PLANE_1）：R10X6G10X6_UNORM_2PACK16（P010）或 R8G8_UNORM（NV12）
// 平面 1 在内存中按 (Cb, Cr) 排列，对应单平面视图 .r = Cb、.g = Cr；采样值
// 是原始量化码除以 (2^n - 1)（R10X6 为 code10/1023，R8 为 code8/255）。
// 这里严格按 Vulkan YCbCr 范围扩展 + KDF 15.1 的 C'_B/C'_R（[-0.5,0.5]）逆矩阵
// 算出非线性 R'G'B'（与硬件 YCBCR_601/709/2020 转换模型在 Intel ANV 实测误差
// < 1 LSB/1023），再统一交给 color.glsl 的传递函数/原色/色调映射管线。
#extension GL_GOOGLE_include_directive : enable
#include "color.glsl"

layout(binding = 0) uniform sampler2D tex_y;
layout(binding = 1) uniform sampler2D tex_uv;
layout(push_constant) uniform Push {
    int bits10;      // 1 = P010（10bit 量化），0 = NV12（8bit 量化）
    int matrix;      // KOPAW_COLOR_MATRIX_*（1=BT601，2=BT709，3=BT2020_NCL）
    int range;       // KOPAW_COLOR_RANGE_*（1=LIMITED，2=FULL）
    int transfer;    // KOPAW_COLOR_TRANSFER_*；UNKNOWN = 直通
    float peak_in;   // 内容声明峰值 cd/m²（PQ/HLG 色调映射锚点）
    int out_mode;    // 0 = SDR sRGB；1 = HDR10 PQ
    int primaries;   // KOPAW_COLOR_PRIMARIES_*
    float sdr_ref;   // SDR 参考白 cd/m²（<=0 用 BT.2408 的 203）
    float chroma_dx; // x 色度站点相位 UV 偏移（MIDPOINT=0，COSITED_EVEN=0.5/W）
    float chroma_dy; // y 色度站点相位 UV 偏移（MIDPOINT=0，COSITED_EVEN=0.5/H）
} pc;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 out_color;

void main() {
    float y_raw = texture(tex_y, uv).r;
    // chroma_dx/dy 把亮度采样点的图像 UV 移到对应色度站点位置（已在 CPU 按
    // 源帧宽高计算，含 letterbox 的插值 uv 依然精确）。
    vec2 c = texture(tex_uv, uv + vec2(pc.chroma_dx, pc.chroma_dy)).rg;

    float q = pc.bits10 != 0 ? 1023.0 : 255.0;
    float y, u, v;
    if (pc.range == 2) {  // KOPAW_COLOR_RANGE_FULL → ITU_FULL
        // KDF/Vulkan 全范围：C'_B = Cb - 2^(n-1)/(2^n-1)。
        float cz_full = (pc.bits10 != 0 ? 512.0 : 128.0) / q;
        y = y_raw;
        u = c.r - cz_full;
        v = c.g - cz_full;
    } else {              // KOPAW_COLOR_RANGE_LIMITED → ITU_NARROW
        float yb = pc.bits10 != 0 ? 64.0 : 16.0;
        float ys = pc.bits10 != 0 ? 876.0 : 219.0;
        float cz = pc.bits10 != 0 ? 512.0 : 128.0;
        float cs = pc.bits10 != 0 ? 448.0 : 112.0;
        y = (y_raw * q - yb) / ys;
        u = (c.r * q - cz) / (2.0 * cs);
        v = (c.g * q - cz) / (2.0 * cs);
    }

    float kr = 0.299, kb = 0.114;             // BT.601
    if (pc.matrix == 2) {                     // KOPAW_COLOR_MATRIX_BT709
        kr = 0.2126; kb = 0.0722;
    } else if (pc.matrix == 3) {              // KOPAW_COLOR_MATRIX_BT2020_NCL
        kr = 0.2627; kb = 0.0593;
    }
    float kg = 1.0 - kr - kb;
    float cr_scale = 2.0 * (1.0 - kr);        // C'_R = (R'-Y')/(2(1-Kr))
    float cb_scale = 2.0 * (1.0 - kb);        // C'_B = (B'-Y')/(2(1-Kb))
    vec3 rgb = vec3(y + cr_scale * v,
                    y - (kb * cb_scale / kg) * u - (kr * cr_scale / kg) * v,
                    y + cb_scale * u);
    out_color = vec4(clamp(kopaw_apply_color_out(rgb, pc.transfer, pc.peak_in,
                                                pc.out_mode, pc.primaries,
                                                pc.sdr_ref),
                           0.0, 1.0),
                     1.0);
}
