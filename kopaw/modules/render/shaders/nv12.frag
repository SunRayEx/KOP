#version 450
// 两平面 YUV 采样 + YUV→RGB（P2 硬解零拷贝导入路径）。
// 采样器挂 VkSamplerYcbcrConversion（RGB_IDENTITY 模型）：硬件完成平面提取
// 与色度上采样，但不做 YCbCr→RGB 转换，采样返回的是格式通道的原序。
// G8_B8R8 / G10X6_B10X6R10X6 两平面格式中 R、B 取自 chroma 平面，G 取自
// luma 平面，故 texture().rgb == (Cr, Y, Cb)。range/matrix/transfer 是帧
// ABI 中的显式枚举，经 push constant 传入；分辨率从不参与色彩推断。
#extension GL_GOOGLE_include_directive : enable
#include "color.glsl"

layout(binding = 0) uniform sampler2D tex_yuv;
layout(push_constant) uniform Push {
    int bits10;
    int matrix;
    int range;
    int transfer;    // KOPAW_COLOR_TRANSFER_*；UNKNOWN = 直通
    float peak_in;   // 内容声明峰值 cd/m²（PQ/HLG 色调映射锚点）
    int out_mode;    // 0 = SDR sRGB；1 = HDR10 PQ
    int primaries;   // KOPAW_COLOR_PRIMARIES_*
    float sdr_ref;   // SDR 参考白 cd/m²（<=0 用 BT.2408 的 203）
} pc;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 out_color;

void main() {
    vec3 s = texture(tex_yuv, uv).rgb;  // (Cr, Y, Cb)

    // 通道顺序与格式通道一致：luma 在 G，chroma 的 Cb 在 B、Cr 在 R。
    float y_raw = s.g;
    float u_raw = s.b;
    float v_raw = s.r;

    float y, u, v;
    if (pc.range == 2) {  // KOPAW_COLOR_RANGE_FULL → ITU_FULL
        // Vulkan YCbCr 全范围中点为 2^(n-1)/(2^n-1)，不是精确的 0.5
        //（10bit 512/1023 ≈ 0.500488，8bit 128/255 ≈ 0.501961）。
        float q = pc.bits10 != 0 ? 1023.0 : 255.0;
        float cz_full = (pc.bits10 != 0 ? 512.0 : 128.0) / q;
        y = y_raw;
        u = u_raw - cz_full;
        v = v_raw - cz_full;
    } else {
        // Limited range: u/v 是 KDF C'_B/C'_R（范围 [-0.5,0.5]，满幅 ±0.5），
        // 因此分母带 2*ch；逆矩阵必须使用精确的 2(1-Kr)/2(1-Kb)，不能再用
        // 已含 255/224 的电视系数（否则色度会被二次放大 1.138 倍）。
        float q, yb, ys, cz, ch;
        if (pc.bits10 != 0) {
            q = 1023.0; yb = 64.0; ys = 876.0; cz = 512.0; ch = 448.0;
        } else {
            q = 255.0; yb = 16.0; ys = 219.0; cz = 128.0; ch = 112.0;
        }
        y = (y_raw * q - yb) / ys;
        u = (u_raw * q - cz) / (2.0 * ch);
        v = (v_raw * q - cz) / (2.0 * ch);
    }

    float kr = 0.299, kb = 0.114;             // KOPAW_COLOR_MATRIX_BT601
    if (pc.matrix == 3) {                     // KOPAW_COLOR_MATRIX_BT2020_NCL
        kr = 0.2627; kb = 0.0593;
    } else if (pc.matrix == 2) {              // KOPAW_COLOR_MATRIX_BT709
        kr = 0.2126; kb = 0.0722;
    }
    float kg = 1.0 - kr - kb;
    float cr_scale = 2.0 * (1.0 - kr);
    float cb_scale = 2.0 * (1.0 - kb);
    vec3 rgb = vec3(y + cr_scale * v,
                    y - (kb * cb_scale / kg) * u - (kr * cr_scale / kg) * v,
                    y + cb_scale * u);
    out_color = vec4(clamp(kopaw_apply_color_out(rgb, pc.transfer, pc.peak_in,
                                              pc.out_mode, pc.primaries,
                                              pc.sdr_ref),
                           0.0, 1.0), 1.0);
}
